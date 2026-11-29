/* Canonical JSON and path confinement, asserted through the public contract.
 * Every expectation below names the rule it pins: `AGENTS.md` canonical JSON,
 * `02-firmware.md` §store, `06-security.md` §6.1. */

#include <string.h>

#include "unity.h"

#include "store.h"

#include "test_alloc.h"

static const char *emit(const char *src)
{
    static char buf[512];
    json_doc_t *doc = NULL;
    size_t written = 0;

    TEST_ASSERT_EQUAL(ESP_OK, json_parse(src, strlen(src), &doc));
    esp_err_t err = json_emit(doc, buf, sizeof buf, &written);
    json_free(doc);
    TEST_ASSERT_EQUAL(ESP_OK, err);
    TEST_ASSERT_EQUAL(strlen(buf), written);
    return buf;
}

TEST_CASE("emit sorts object keys bytewise", "[store]")
{
    TEST_ASSERT_EQUAL_STRING("{\"a\":2,\"b\":1}",
                             emit("{\"b\":1,\"a\":2}"));
    TEST_ASSERT_EQUAL_STRING("{\"a\":[],\"z\":{}}",
                             emit("{\"z\":{},\"a\":[]}"));
}

TEST_CASE("emit keeps array order and escapes strings", "[store]")
{
    TEST_ASSERT_EQUAL_STRING("[3,1,2]", emit("[3,1,2]"));
    TEST_ASSERT_EQUAL_STRING("{\"s\":\"a\\\"b\\n\"}",
                             emit("{\"s\":\"a\\\"b\\n\"}"));
}

TEST_CASE("emit of an empty object terminates", "[store]")
{
    /* The sort must not underflow on zero keys; a regression here hangs, so this
     * test is the one that would have caught it. */
    TEST_ASSERT_EQUAL_STRING("{}", emit("{}"));
}

TEST_CASE("parse refuses trailing garbage", "[store]")
{
    json_doc_t *doc = NULL;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, json_parse("{} {}", 5, &doc));
    TEST_ASSERT_NULL(doc);
}

TEST_CASE("a write may not escape the workspace", "[store]")
{
    char out[256];

    /* `06-security.md` §6.1: `..` above the root is a refusal, never a clamp. */
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG,
                      store_resolve_write_path("/workspace/../config.json",
                                               out, sizeof out));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG,
                      store_resolve_write_path("/workspace/a/../../x",
                                               out, sizeof out));
    /* The workspace root itself has no name, so it is not a file target. */
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG,
                      store_resolve_write_path("/workspace/", out, sizeof out));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG,
                      store_resolve_write_path("/workspace", out, sizeof out));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG,
                      store_resolve_write_path("workspace/a", out, sizeof out));
    /* userfs is host-only, so the agent-facing resolver refuses it. */
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG,
                      store_resolve_write_path("/fs/tasks.json", out,
                                               sizeof out));
}

TEST_CASE("a write inside the workspace is canonicalised", "[store]")
{
    char out[256];

    TEST_ASSERT_EQUAL(ESP_OK, store_resolve_write_path("/workspace/note.txt",
                                                       out, sizeof out));
    TEST_ASSERT_EQUAL_STRING("/workspace/note.txt", out);

    /* `.` and `..` that stay inside are resolved, not refused. */
    TEST_ASSERT_EQUAL(ESP_OK, store_resolve_write_path("/workspace/a/../b.txt",
                                                       out, sizeof out));
    TEST_ASSERT_EQUAL_STRING("/workspace/b.txt", out);
}

TEST_CASE("a listing admits the workspace root, a write does not", "[store]")
{
    char out[256];

    /* `04` §4.17 defaults `sandbox.list` to the root, so the listing admission
     * returns it rather than refusing it. The write admission must keep refusing
     * it: the root has no name as a file target. */
    TEST_ASSERT_EQUAL(ESP_OK,
                      store_resolve_sandbox_path("/workspace/", out, sizeof out));
    TEST_ASSERT_EQUAL_STRING("/workspace", out);
    TEST_ASSERT_EQUAL(ESP_OK,
                      store_resolve_sandbox_path("/workspace", out, sizeof out));
    TEST_ASSERT_EQUAL_STRING("/workspace", out);
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG,
                      store_resolve_write_path("/workspace/", out, sizeof out));

    /* Everything below the root behaves identically in both admissions. */
    TEST_ASSERT_EQUAL(ESP_OK,
                      store_resolve_sandbox_path("/workspace/runs/", out, sizeof out));
    TEST_ASSERT_EQUAL_STRING("/workspace/runs", out);

    /* And the listing still refuses an escape. */
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG,
                      store_resolve_sandbox_path("/workspace/../config.json",
                                                 out, sizeof out));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG,
                      store_resolve_sandbox_path("/fs/skills/", out, sizeof out));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG,
                      store_resolve_sandbox_path("workspace/a", out, sizeof out));
}

TEST_CASE("map roots anything outside the workspace at userfs", "[store]")
{
    char out[256];

    TEST_ASSERT_EQUAL(ESP_OK, store_map_path("/workspace/a", out, sizeof out));
    TEST_ASSERT_EQUAL_STRING("/workspace/a", out);

    TEST_ASSERT_EQUAL(ESP_OK, store_map_path("/prompts/x.md", out, sizeof out));
    TEST_ASSERT_EQUAL_STRING("/fs/prompts/x.md", out);
}
TEST_CASE("a move canonicalises both paths before comparing them", "[store]")
{
    char from[256], to[256];
    TEST_ASSERT_EQUAL(ESP_OK, store_resolve_write_path("/workspace/x/../runs", from, sizeof from));
    TEST_ASSERT_EQUAL_STRING("/workspace/runs", from);
    TEST_ASSERT_EQUAL(ESP_OK, store_resolve_write_path("/workspace/./archive/", to, sizeof to));
    TEST_ASSERT_EQUAL_STRING("/workspace/archive", to);
    TEST_ASSERT_EQUAL(STORE_MOVE_OK, store_move_verdict(true, false, from, to));

    TEST_ASSERT_EQUAL(ESP_OK, store_resolve_write_path("/workspace/runs/./2026/..", to, sizeof to));
    TEST_ASSERT_EQUAL(STORE_MOVE_INTO_ITSELF, store_move_verdict(true, false, from, to));

    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, store_resolve_write_path("/workspace/../fs/x", to, sizeof to));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, store_resolve_write_path("/workspace/../../x", to, sizeof to));
}

TEST_CASE("path containment compares whole segments", "[store]")
{
    TEST_ASSERT_TRUE(store_path_is_under("/workspace/a", "/workspace/a"));
    TEST_ASSERT_TRUE(store_path_is_under("/workspace/a", "/workspace/a/b"));
    TEST_ASSERT_FALSE(store_path_is_under("/workspace/a", "/workspace/ab"));
    TEST_ASSERT_FALSE(store_path_is_under("/workspace/a", "/workspace"));
    TEST_ASSERT_FALSE(store_path_is_under(NULL, "/workspace/a"));
    TEST_ASSERT_FALSE(store_path_is_under("/workspace/a", NULL));
}

/* `02-firmware.md` §store: a value that overflows the caller's buffer is refused,
 * not truncated, and the buffer is emptied so a caller cannot read a half-written
 * object as a complete one. Writing into the caller's memory with a cap one byte
 * short is the reachable case: `sink_t` fills it, then `put` reports the overflow. */
TEST_CASE("emit into a too-small buffer is refused and leaves no partial text", "[store]")
{
    json_doc_t *doc = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, json_parse("{\"a\":1,\"b\":2}", 13, &doc));

    char buf[12];
    memset(buf, 'K', sizeof buf);
    size_t written = 99;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_SIZE,
                      json_emit(doc, buf, 11, &written));
    TEST_ASSERT_EQUAL_CHAR('\0', buf[0]);   /* emptied, not left half-written */
    TEST_ASSERT_EQUAL_size_t(0, written);    /* and no length to read */
    json_free(doc);

    /* `cap` counts content bytes only: the NUL lands at index `cap` (`store.h`).
     * So the exact content length fits, and one byte less is the refusal. */
    TEST_ASSERT_EQUAL(ESP_OK, json_parse("{\"a\":1}", 7, &doc));
    char exact[8];
    TEST_ASSERT_EQUAL(ESP_OK, json_emit(doc, exact, 7, &written));
    TEST_ASSERT_EQUAL_STRING("{\"a\":1}", exact);
    TEST_ASSERT_EQUAL_size_t(7, written);
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_SIZE, json_emit(doc, exact, 6, &written));
    json_free(doc);
}

static const char *emit_doc(json_doc_t *doc)
{
    static char buf[512];
    size_t written = 0;
    TEST_ASSERT_EQUAL(ESP_OK, json_emit(doc, buf, sizeof buf, &written));
    TEST_ASSERT_EQUAL(strlen(buf), written);
    return buf;
}

/* Every character cJSON can hold but JSON cannot write raw is escaped: a config
 * string or a reply body with a tab must round-trip to valid JSON or the file the
 * device writes is unreadable by its own parser. */
TEST_CASE("emit escapes backslash, quote and every control character", "[store]")
{
    /* The parsed value holds a literal backslash, quote, \b, \f, \n, \r and \t, so
     * the emitted text must be the same escapes it came in as. */
    const char *escaped = "{\"s\":\"\\\\\\\"\\b\\f\\n\\r\\t\"}";
    TEST_ASSERT_EQUAL_STRING(escaped, emit(escaped));

    /* A `\u0001` escape is legal JSON but the raw byte is not, so emit has to write
     * the escape back rather than the control character. */
    TEST_ASSERT_EQUAL_STRING("{\"s\":\"\\u0001\"}", emit("{\"s\":\"\\u0001\"}"));

    /* `null` is a value every config file uses; it is written as itself. */
    TEST_ASSERT_EQUAL_STRING("{\"a\":null}", emit("{\"a\":null}"));
}

/* `03-config.md` orders provider lists, so a builder must not sort: the emit sorts
 * object keys only, and array order is the caller's. */
TEST_CASE("the array builders append in insertion order", "[store]")
{
    json_doc_t *doc = json_new_object();
    TEST_ASSERT_NOT_NULL(doc);
    json_node_t *root = json_root(doc);
    json_node_t *arr = json_new_array(root, "a");
    TEST_ASSERT_NOT_NULL(arr);

    TEST_ASSERT_NOT_NULL(json_array_push_string(arr, "z"));
    TEST_ASSERT_NOT_NULL(json_array_push_int(arr, -7));
    TEST_ASSERT_NOT_NULL(json_array_push_string(arr, "y"));
    TEST_ASSERT_EQUAL_STRING("{\"a\":[\"z\",-7,\"y\"]}", emit_doc(doc));

    /* Appending to something that is not an array, or a null string, is refused and
     * leaves the document as it was. */
    TEST_ASSERT_NULL(json_array_push_string(root, "x"));
    TEST_ASSERT_NULL(json_array_push_int(root, 1));
    TEST_ASSERT_NULL(json_array_push_string(arr, NULL));
    TEST_ASSERT_EQUAL_STRING("{\"a\":[\"z\",-7,\"y\"]}", emit_doc(doc));
    json_free(doc);
}

/* `json_add_node` deep-copies, because the source document may be freed first: this
 * test frees it and then reads the copy back. */
TEST_CASE("json_add_node copies the subtree it is given", "[store]")
{
    static const char *SRC_TREE = "{\"v\":{\"k\":[1,2]}}";
    json_doc_t *src = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, json_parse(SRC_TREE, strlen(SRC_TREE), &src));
    json_doc_t *dst = json_new_object();
    TEST_ASSERT_NOT_NULL(dst);

    TEST_ASSERT_NOT_NULL(json_add_node(json_root(dst), "v", json_get(json_root(src), "v")));
    json_free(src);
    TEST_ASSERT_EQUAL_STRING("{\"v\":{\"k\":[1,2]}}", emit_doc(dst));

    /* A missing key, a missing node and a parent that is not an object are refusals,
     * not silent inserts. */
    TEST_ASSERT_NULL(json_add_node(json_root(dst), NULL, json_get(json_root(dst), "v")));
    TEST_ASSERT_NULL(json_add_node(json_root(dst), "k", NULL));
    TEST_ASSERT_NULL(json_add_node(NULL, "k", json_get(json_root(dst), "v")));
    json_node_t *arr = json_new_array(json_root(dst), "arr");
    TEST_ASSERT_NULL(json_add_node(arr, "k", json_get(json_root(dst), "v")));
    TEST_ASSERT_EQUAL_STRING("{\"arr\":[],\"v\":{\"k\":[1,2]}}", emit_doc(dst));
    json_free(dst);
}

/* `04-protocol.md` §4.9: an index that exists is replaced, one that does not is
 * `E_CONFIG`. The distinction is what stops `wifi.networks.3.ssid` from inventing a
 * network with every other field empty. */
TEST_CASE("a set replaces an array element and refuses a missing index", "[store]")
{
    static const char *ARR_DOC = "{\"a\":[1,2],\"o\":{\"k\":1}}";
    json_doc_t *doc = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, json_parse(ARR_DOC, strlen(ARR_DOC), &doc));
    json_doc_t *val = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, json_parse("{\"v\":9}", 7, &val));
    json_node_t *nine = json_get(json_root(val), "v");

    TEST_ASSERT_TRUE(json_path_set(doc, "a.0", nine));
    TEST_ASSERT_EQUAL_STRING("{\"a\":[9,2],\"o\":{\"k\":1}}", emit_doc(doc));

    /* Past the end, and a numeric key under an object, are both refusals that leave
     * the document exactly as it was. */
    TEST_ASSERT_FALSE(json_path_set(doc, "a.2", nine));
    TEST_ASSERT_FALSE(json_path_set(doc, "a.9", nine));
    TEST_ASSERT_FALSE(json_path_set(doc, "o.0", nine));
    TEST_ASSERT_EQUAL_STRING("{\"a\":[9,2],\"o\":{\"k\":1}}", emit_doc(doc));

    /* An existing key is replaced in place, which is the case the set exists for. */
    TEST_ASSERT_TRUE(json_path_set(doc, "o.k", nine));
    TEST_ASSERT_EQUAL_STRING("{\"a\":[9,2],\"o\":{\"k\":9}}", emit_doc(doc));

    json_free(val);
    json_free(doc);
}

TEST_CASE("a directory resolves to one VFS path, not two mappings", "[store]")
{
    char out[256];

    /* `02-firmware.md` §store: `store_list_dir` hands `opendir` a path, so its
     * resolver must return a mount path and nothing may map it again. The defect this
     * pins mapped `/skills/` twice, to `/fs/fs/skills`, and `opendir` answered
     * `ESP_ERR_NOT_FOUND`; `skills_scan` reads that as "no tree yet", so every skill
     * silently vanished from the prompt with no log line. */
    TEST_ASSERT_EQUAL(ESP_OK, store_resolve_dir_path("/skills/", out, sizeof out));
    TEST_ASSERT_EQUAL_STRING("/fs/skills", out);

    TEST_ASSERT_EQUAL(ESP_OK, store_resolve_dir_path("/prompts", out, sizeof out));
    TEST_ASSERT_EQUAL_STRING("/fs/prompts", out);

    /* The userfs root: `/` canonicalises to the empty path, which the map refuses, so
     * it is named `/` and maps with the mount's own separator. */
    TEST_ASSERT_EQUAL(ESP_OK, store_resolve_dir_path("/", out, sizeof out));
    TEST_ASSERT_EQUAL_STRING("/fs/", out);

    /* Both workspace spellings are the mount itself, not `/fs/workspace`. The
     * separator is the one `STORE_ROOT_WORKSPACE` carries, and `opendir` accepts it. */
    TEST_ASSERT_EQUAL(ESP_OK, store_resolve_dir_path("/workspace", out, sizeof out));
    TEST_ASSERT_EQUAL_STRING("/workspace/", out);
    TEST_ASSERT_EQUAL(ESP_OK, store_resolve_dir_path("/workspace/", out, sizeof out));
    TEST_ASSERT_EQUAL_STRING("/workspace/", out);
    TEST_ASSERT_EQUAL(ESP_OK, store_resolve_dir_path("/workspace/runs", out, sizeof out));
    TEST_ASSERT_EQUAL_STRING("/workspace/runs", out);

    /* An escape is refused here, not canonicalised into the image root. */
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG,
                      store_resolve_dir_path("/../../etc", out, sizeof out));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG,
                      store_resolve_dir_path("skills", out, sizeof out));
}

/* `02-firmware.md` §2 `store`: the key page is what decides whether a boot can
 * proceed, and every arm is decided before a flash device exists. */
TEST_CASE("nvs key verdict names every first-boot state", "[store]")
{
    /* A readable key page is the steady state; the data partition is irrelevant. */
    TEST_ASSERT_EQUAL(STORE_NVS_KEY_READY, store_nvs_key_verdict(STORE_NVS_READ_OK, true));
    TEST_ASSERT_EQUAL(STORE_NVS_KEY_READY, store_nvs_key_verdict(STORE_NVS_READ_OK, false));

    /* No key page and no data: generate. This is the first boot of a fresh board. */
    TEST_ASSERT_EQUAL(STORE_NVS_KEY_GENERATE,
                      store_nvs_key_verdict(STORE_NVS_READ_BLANK, true));

    /* No key page but plaintext already on the partition: the encrypted wrapper
     * would read those pages as ciphertext and every namespace would come back
     * empty. Refuse instead of losing `secrets` silently. */
    TEST_ASSERT_EQUAL(STORE_NVS_KEY_MIGRATION,
                      store_nvs_key_verdict(STORE_NVS_READ_BLANK, false));

    /* A key page that exists but does not read back is never regenerated: new keys
     * over the existing ciphertext would make `secrets` unreadable for good. */
    TEST_ASSERT_EQUAL(STORE_NVS_KEY_CORRUPT,
                      store_nvs_key_verdict(STORE_NVS_READ_ERROR, true));
    TEST_ASSERT_EQUAL(STORE_NVS_KEY_CORRUPT,
                      store_nvs_key_verdict(STORE_NVS_READ_ERROR, false));
}

/* --- allocation failure: hooks live in `test_alloc.h` ---------------------- */

/* cJSON's own allocation order is its business, not this suite's: count it. */
static int count_allocs_for_parse(const char *json)
{
    hooks_reset();
    hooks_install();
    s_allocs = 0;
    json_doc_t *doc = NULL;
    if (json_parse(json, strlen(json), &doc) == ESP_OK) json_free(doc);
    int n = s_allocs;
    hooks_reset();
    return n;
}

TEST_CASE("no single cJSON allocation failure during a parse crashes", "[store]")
{
    const char *src = "{\"a\":{\"b\":[1,2]}}";
    int allocs = count_allocs_for_parse(src);
    TEST_ASSERT_GREATER_THAN_INT(0, allocs);

    /* cJSON's allocation order is its business, so sweep every index instead of
     * predicting which one matters. cJSON folds its own allocation failure into
     * a parse error, so the refusal surfaces as INVALID_ARG; what this asserts is
     * that no index produces a crash or a non-NULL out-parameter.
     *
     * The `json_doc` wrapper itself is plain `malloc`, not `cJSON_malloc`, so its
     * NO_MEM arm (store_json.c:175) is out of this hook's reach by construction. */
    for (int i = 0; i < allocs; i++) {
        hooks_install();
        s_allocs = 0;
        s_fail_at = i;
        json_doc_t *doc = NULL;
        esp_err_t err = json_parse(src, strlen(src), &doc);
        hooks_reset(); /* before any assertion: they may longjmp */
        TEST_ASSERT_NULL(doc);
        TEST_ASSERT_TRUE(err == ESP_ERR_NO_MEM || err == ESP_ERR_INVALID_ARG);
    }

    /* And the text parses once the heap recovers. */
    json_doc_t *doc = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, json_parse(src, strlen(src), &doc));
    TEST_ASSERT_NOT_NULL(doc);
    json_free(doc);
}

TEST_CASE("a builder that cannot allocate is NULL, and its member add fails", "[store]")
{
    hooks_install();
    s_fail_all = true;
    json_doc_t *starved = json_new_object();
    hooks_reset();
    TEST_ASSERT_NULL(starved);

    json_doc_t *doc = json_new_object();
    TEST_ASSERT_NOT_NULL(doc);
    /* A value node that cannot be created is reported, never left as a
     * half-added member holding a NULL. */
    hooks_install();
    s_fail_all = true;
    bool added_string = json_add_string(json_root(doc), "k", "v");
    bool added_int = json_add_int(json_root(doc), "n", 1);
    bool added_bool = json_add_bool(json_root(doc), "b", true);
    json_node_t *added_obj = json_add_object(json_root(doc), "o");
    json_node_t *added_arr = json_new_array(json_root(doc), "a");
    hooks_reset();

    TEST_ASSERT_FALSE(added_string);
    TEST_ASSERT_FALSE(added_int);
    TEST_ASSERT_FALSE(added_bool);
    TEST_ASSERT_NULL(added_obj);
    TEST_ASSERT_NULL(added_arr);

    /* The document is unchanged by every refused add (`store.h`). */
    char buf[32];
    size_t written = 0;
    TEST_ASSERT_EQUAL(ESP_OK, json_emit(doc, buf, sizeof buf, &written));
    TEST_ASSERT_EQUAL_STRING("{}", buf);
    json_free(doc);
}

TEST_CASE("no single allocation failure during a duplicate crashes", "[store]")
{
    json_doc_t *doc = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, json_parse("{\"a\":{\"b\":1}}", 13, &doc));

    hooks_reset();
    hooks_install();
    s_allocs = 0;
    json_doc_t *probe = json_duplicate(doc);
    int allocs = s_allocs;
    hooks_reset();
    TEST_ASSERT_NOT_NULL(probe);
    json_free(probe);
    TEST_ASSERT_GREATER_THAN_INT(0, allocs);

    for (int i = 0; i < allocs; i++) {
        hooks_install();
        s_allocs = 0;
        s_fail_at = i;
        json_doc_t *copy = json_duplicate(doc);
        hooks_reset();
        TEST_ASSERT_NULL(copy);
    }
    json_free(doc);
}
