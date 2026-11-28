/* cfg_doc.c — the loaded document and redaction, none of it touching storage
 * (`08-code-architecture.md` §3). Split from `cfg.c` for the same reason `store_path.c`
 * is split from `store.c`: these functions are pure, so the host suite can prove
 * them, while `cfg.c` reads `/config.json` and opens NVS and cannot. */

#include <stdio.h>
#include <string.h>

#include "cfg.h"

/* The loaded document, owned here because every accessor is here. `cfg.c` parses a
 * file and hands the result over with `cfg_adopt`, so a rejected load keeps the
 * previous document (`04` §4.9). */
static json_doc_t *s_doc;

void cfg_adopt(json_doc_t *doc)
{
    cfg_unload();
    s_doc = doc;
}

void cfg_unload(void)
{
    json_free(s_doc);
    s_doc = NULL;
}

bool cfg_loaded(void) { return s_doc != NULL; }

/* Borrowed, never owned: the same rule as `cfg_get`, and for the same reason — a
 * caller that kept this across a `cfg_load` would hold a freed document. */
json_doc_t *cfg_document(void) { return s_doc; }

json_node_t *cfg_get(const char *path)
{
    if (s_doc == NULL || path == NULL || *path == '\0') return NULL;
    return json_path_get(s_doc, path);
}

json_doc_t *cfg_clone(void)
{
    if (s_doc == NULL) return NULL;
    /* Cloned straight from the parsed tree: a round trip through `json_emit` would
     * need a second whole-config buffer (8 KiB of static RAM) to parse back, and
     * the canonical form is what `cfg_emit` is for. */
    return json_duplicate(s_doc);
}

bool cfg_set(json_doc_t *doc, const char *path, const json_node_t *value)
{
    return json_path_set(doc, path, value);
}

bool cfg_needs_reboot(const char *path)
{
    if (path == NULL) return false;
    /* `04` §4.2 names the boot-only fields. `ntp.timezone` is deliberately absent:
     * `clock_init` applies it and `reload` re-runs `clock_init`. */
    static const char *const kBoot[] = {"wifi.", "serial.", "ntp.servers"};
    for (size_t i = 0; i < sizeof kBoot / sizeof kBoot[0]; i++) {
        const size_t n = strlen(kBoot[i]);
        if (strncmp(path, kBoot[i], n) == 0) return true;
    }
    return false;
}

esp_err_t cfg_emit(json_doc_t *doc, char *buf, size_t cap, size_t *written)
{
    return json_emit(doc, buf, cap, written);
}

bool cfg_redact(char *line, size_t cap, const char *const *secrets, size_t n)
{
    if (line == NULL || cap == 0 || n == 0) return false;
    static const char kMask[] = "[redacted]";
    const size_t mask_len = sizeof kMask - 1;
    bool changed = false;

    for (size_t i = 0; i < n; i++) {
        const char *secret = (secrets != NULL) ? secrets[i] : NULL;
        /* An empty secret would match at offset 0 of every line, so it is skipped
         * rather than shredding the string. A short secret is still redacted: a
         * leaked key is leaked whatever its length. */
        if (secret == NULL || *secret == '\0') continue;
        const size_t slen = strlen(secret);

        /* Offsets, not a moving pointer: a pointer into the buffer plus its own
         * offset double-counts and writes past the match. */
        size_t from = 0;
        for (;;) {
            char *hit = strstr(line + from, secret);
            if (hit == NULL) break;
            size_t used = (size_t)(hit - line);
            size_t rest = strlen(line + used + slen);
            if (used + mask_len >= cap) {
                /* No room for even the mask: keep the buffer terminated. */
                line[cap - 1] = '\0';
                return true;
            }
            size_t keep = rest;
            if (used + mask_len + keep >= cap) {
                keep = cap - 1 - used - mask_len;
            }
            memmove(line + used + mask_len, line + used + slen, keep);
            memcpy(line + used, kMask, mask_len);
            line[used + mask_len + keep] = '\0';
            from = used + mask_len;
            changed = true;
            if (keep < rest) break;
        }
    }
    return changed;
}

bool cfg_is_live_path(const char *path)
{
    /* The one block a set cannot apply by writing the file: `llm_init` copies the
     * chain into the running module and start-up is its only other caller, so
     * `config.set` re-reads it before replying. Everything else the firmware keeps
     * in config is read when it is used. */
    return path != NULL && strncmp(path, "llm.", 4) == 0;
}

/* `04-protocol.md` §3.1: a `link_token` is 1–64 bytes. A token outside that range
 * cannot be sent in a `hello`, so it is refused at the point it is read rather than
 * making every handshake fail. Empty and absent are both "not set". */
bool cfg_link_token_bounded(const char *token)
{
    if (token == NULL) return true;
    size_t n = strlen(token);
    return n >= 1 && n <= 64;
}

/* --- Secret snapshot for redaction (`06-security.md` §7 T2) ----------------
 * `cfg_redact` is pure and takes the values it should scrub; this is the storage
 * that lets the log hook call it without opening NVS per line. The values are
 * filled once by `cfg_secrets_reload` (board half, `cfg.c`) and never leave RAM.
 *
 * One arena, not eight `CFG_SECRET_MAX` arrays: 8 x 512 would be 4 KiB of static
 * RAM for a device whose largest realistic secret is a 100-byte API key. The arena
 * holds `CFG_SECRETS_MAX_BYTES` of values, which is eight 256-byte keys, and a
 * value that does not fit whole is refused rather than truncated — a truncated
 * secret would redact its prefix and leave the tail on the wire, which is worse
 * than not arming that one entry. */
#define CFG_SECRETS_MAX_BYTES 2048
#define CFG_SECRET_SLOTS 8

static char s_secret_arena[CFG_SECRETS_MAX_BYTES];
static const char *s_secret_ptrs[CFG_SECRET_SLOTS];
static size_t s_secret_used;
static size_t s_secret_count;

void cfg_secrets_clear(void)
{
    if (s_secret_used > 0) s_secret_arena[0] = '\0';
    s_secret_used = 0;
    s_secret_count = 0;
}

bool cfg_secrets_add(const char *value)
{
    if (value == NULL || *value == '\0') return false;
    if (s_secret_count >= CFG_SECRET_SLOTS) return false;
    size_t n = strlen(value) + 1;
    if (n > sizeof s_secret_arena - s_secret_used) return false;
    memcpy(s_secret_arena + s_secret_used, value, n);
    s_secret_ptrs[s_secret_count] = s_secret_arena + s_secret_used;
    s_secret_used += n;
    s_secret_count++;
    return true;
}

bool cfg_link_token_matches(const char *provisioned, const char *sent)
{
    /* `04-protocol.md` §3.1: REQUIRED when provisioned, MUST be omitted otherwise,
     * so both directions are refusals, not defaults. */
    if (provisioned == NULL || *provisioned == '\0') {
        return sent == NULL || *sent == '\0';
    }
    return sent != NULL && strcmp(provisioned, sent) == 0;
}

bool cfg_redact_line(char *line, size_t cap)
{
    return cfg_redact(line, cap, s_secret_ptrs, s_secret_count);
}

/* --- Does the document still name this key? -------------------------------
 * `secret.delete`'s refusal (`04-protocol.md` §4.31). Rule 9 (`03-config.md`) makes
 * an unresolved `*_ref` a document `cfg_load` will not accept, so erasing a key a
 * live reference names would leave the device unable to load its own config.
 *
 * The rule is the same `_ref` suffix test `cfg_validate.c` applies, walked here
 * rather than restated as a key table: a new reference anywhere in the schema is
 * covered without an edit to this file. Pure, so the host suite proves it.
 */
static bool names_key(const json_node_t *node, const char *key, char *where,
                      size_t cap)
{
    if (node == NULL) return false;
    if (json_is_array(node)) {
        size_t items = json_array_len(node);
        for (size_t i = 0; i < items; i++) {
            if (names_key(json_array_at(node, i), key, where, cap)) return true;
        }
        return false;
    }
    if (!json_is_object(node)) return false;

    size_t members = json_object_len(node);
    for (size_t i = 0; i < members; i++) {
        const char *name = json_object_key(node, i);
        const json_node_t *value = json_object_value(node, i);
        if (value == NULL) continue;
        size_t n = strlen(name);
        if (n > 4 && strcmp(name + n - 4, "_ref") == 0 &&
            json_is_string(value)) {
            const char *ref = json_string(value);
            /* A malformed ref cannot name a key, and refusing to delete over one
             * would blame the caller for a defect `cfg_validate` already reports. */
            if (ref != NULL && cfg_ref_is_valid(ref) &&
                strcmp(ref + 4, key) == 0) {
                if (cap > 0) snprintf(where, cap, "%s", name);
                return true;
            }
            continue;
        }
        if (names_key(value, key, where, cap)) return true;
    }
    return false;
}

bool cfg_ref_names_key(json_doc_t *doc, const char *key, char *where,
                       size_t cap)
{
    if (doc == NULL || key == NULL || *key == '\0') return false;
    if (where == NULL) cap = 0;
    if (cap > 0) where[0] = '\0';
    return names_key(json_root(doc), key, where, cap);
}
