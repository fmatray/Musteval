/* qr_payload — the eight payload syntaxes `qr.make` hands to the bridge.
 *
 * Pure: it reads the parsed arguments and writes one string into the caller's
 * buffer, so every syntax is a host test rather than a phone pointed at a screen.
 * The bridge draws the code; the device owning the syntax is what keeps `vCard` and
 * `VEVENT` correct in one place (`docs/tools/qr.md`).
 *
 * Errors: ESP_ERR_INVALID_ARG, which `tools_wire_code` maps to `E_TOOL` — the
 * caller's arguments are the fix. */

#include "tools.h"

#include <stdio.h>
#include <string.h>

/* One cursor over the caller's buffer. `overflow` rather than a shorter string,
 * because a truncated payload is a code that scans to the wrong data. */
typedef struct {
    char *buf;
    size_t cap;
    size_t len;
    bool overflow;
} out_t;

static void put(out_t *o, const char *text)
{
    if (o->overflow) return;
    size_t n = strlen(text);
    if (n >= o->cap - o->len) {
        o->overflow = true;
        return;
    }
    memcpy(o->buf + o->len, text, n);
    o->buf[o->len + n] = '\0';
    o->len += n;
}

static esp_err_t fail(char *why, size_t cap, const char *field, const char *what)
{
    if (why != NULL && cap > 0) snprintf(why, cap, "qr.make: %s %s", field, what);
    return ESP_ERR_INVALID_ARG;
}

/* A required string argument, or a refusal naming it. */
static esp_err_t need(const json_node_t *args, const char *key, const char **out,
                      char *why, size_t why_cap)
{
    const json_node_t *node = json_get(args, key);
    if (node == NULL) return fail(why, why_cap, key, "is required");
    const char *text = json_string(node);
    if (text == NULL) return fail(why, why_cap, key, "must be a string");
    if (text[0] == '\0') return fail(why, why_cap, key, "is empty");
    *out = text;
    return ESP_OK;
}

/* An optional string argument: NULL when absent or empty. */
static const char *opt(const json_node_t *args, const char *key)
{
    const char *text = json_string(json_get(args, key));
    return (text != NULL && text[0] != '\0') ? text : NULL;
}

/* A field that reaches a scheme where a space or a control byte ends the value:
 * `tel:`, `mailto:` and a URL all forbid both. Fields in vCard/Event allow spaces
 * but still forbid control bytes (to prevent structure injection). */
static esp_err_t safe_arg(const char *field, const char *text, bool allow_space,
                           char *why, size_t why_cap)
{
    for (const unsigned char *c = (const unsigned char *)text; *c != '\0'; c++) {
        if (*c < 0x20 || *c == 0x7f) return fail(why, why_cap, field, "contains a control character");
        if (!allow_space && *c == ' ') return fail(why, why_cap, field, "contains a space");
    }
    return ESP_OK;
}

static esp_err_t build_url(const json_node_t *args, out_t *o, char *why, size_t cap)
{
    const char *url = NULL;
    if (need(args, "url", &url, why, cap) != ESP_OK) return ESP_ERR_INVALID_ARG;
    if (safe_arg("url", url, false, why, cap) != ESP_OK) return ESP_ERR_INVALID_ARG;
    put(o, url);
    return ESP_OK;
}

static esp_err_t build_text(const json_node_t *args, out_t *o, char *why, size_t cap)
{
    /* `build_text` deliberately skips safe_arg because a plain text QR may contain any
     * bytes; the structure is a single block with no delimiters to inject. */
    const char *text = NULL;
    if (need(args, "text", &text, why, cap) != ESP_OK) return ESP_ERR_INVALID_ARG;
    put(o, text);
    return ESP_OK;
}

static esp_err_t build_vcard(const json_node_t *args, out_t *o, char *why, size_t cap)
{
    const char *name = NULL;
    if (need(args, "name", &name, why, cap) != ESP_OK) return ESP_ERR_INVALID_ARG;
    if (safe_arg("name", name, true, why, cap) != ESP_OK) return ESP_ERR_INVALID_ARG;
    static const char *const LINES[] = {"org", "title", "phone", "email", "address"};
    static const char *const NAMES[] = {"ORG:", "TITLE:", "TEL:", "EMAIL:", "ADR:"};
    put(o, "BEGIN:VCARD\r\nVERSION:3.0\r\nFN:");
    put(o, name);
    put(o, "\r\n");
    for (size_t i = 0; i < 5; i++) {
        const char *value = opt(args, LINES[i]);
        if (value == NULL) continue;
        if (safe_arg(LINES[i], value, true, why, cap) != ESP_OK) return ESP_ERR_INVALID_ARG;
        put(o, NAMES[i]);
        put(o, value);
        put(o, "\r\n");
    }
    put(o, "END:VCARD\r\n");
    return ESP_OK;
}
static esp_err_t build_email(const json_node_t *args, out_t *o, char *why, size_t cap)
{
    const char *email = NULL;
    if (need(args, "email", &email, why, cap) != ESP_OK) return ESP_ERR_INVALID_ARG;
    if (safe_arg("email", email, false, why, cap) != ESP_OK) return ESP_ERR_INVALID_ARG;
    put(o, "mailto:");
    put(o, email);
    const char *subject = opt(args, "subject");
    const char *body = opt(args, "body");
    if (subject != NULL) {
        if (safe_arg("subject", subject, true, why, cap) != ESP_OK) return ESP_ERR_INVALID_ARG;
        put(o, "?subject=");
        put(o, subject);
    }
    if (body != NULL) {
        if (safe_arg("body", body, true, why, cap) != ESP_OK) return ESP_ERR_INVALID_ARG;
        put(o, subject != NULL ? "&body=" : "?body=");
        put(o, body);
    }
    /* shortcut: query parameters like ? and & are not percent-encoded, as the design doc
     * does not request it. Upgrade if a scanner treats these as delimiters. */
    return ESP_OK;
}

static esp_err_t build_phone(const json_node_t *args, out_t *o, char *why, size_t cap)
{
    const char *phone = NULL;
    if (need(args, "phone", &phone, why, cap) != ESP_OK) return ESP_ERR_INVALID_ARG;
    if (safe_arg("phone", phone, false, why, cap) != ESP_OK) return ESP_ERR_INVALID_ARG;
    put(o, "tel:");
    put(o, phone);
    return ESP_OK;
}

static esp_err_t build_sms(const json_node_t *args, out_t *o, char *why, size_t cap)
{
    const char *phone = NULL;
    if (need(args, "phone", &phone, why, cap) != ESP_OK) return ESP_ERR_INVALID_ARG;
    if (safe_arg("phone", phone, false, why, cap) != ESP_OK) return ESP_ERR_INVALID_ARG;
    put(o, "sms:");
    put(o, phone);
    const char *body = opt(args, "body");
    if (body != NULL) {
        if (safe_arg("body", body, true, why, cap) != ESP_OK) return ESP_ERR_INVALID_ARG;
        put(o, "?body=");
        put(o, body);
    }
    /* shortcut: query parameters like ? and & are not percent-encoded, as the design doc
     * does not request it. Upgrade if a scanner treats these as delimiters. */
    return ESP_OK;
}

static esp_err_t build_event(const json_node_t *args, out_t *o, char *why, size_t cap)
{
    const char *start = NULL, *text = NULL;
    if (need(args, "start", &start, why, cap) != ESP_OK) return ESP_ERR_INVALID_ARG;
    if (need(args, "text", &text, why, cap) != ESP_OK) return ESP_ERR_INVALID_ARG;
    if (safe_arg("start", start, true, why, cap) != ESP_OK) return ESP_ERR_INVALID_ARG;
    if (safe_arg("text", text, true, why, cap) != ESP_OK) return ESP_ERR_INVALID_ARG;
    put(o, "BEGIN:VEVENT\r\nSUMMARY:");
    put(o, text);
    put(o, "\r\nDTSTART:");
    put(o, start);
    put(o, "\r\n");
    static const char *const LINES[] = {"end", "location"};
    static const char *const NAMES[] = {"DTEND:", "LOCATION:"};
    for (size_t i = 0; i < 2; i++) {
        const char *value = opt(args, LINES[i]);
        if (value == NULL) continue;
        if (safe_arg(LINES[i], value, true, why, cap) != ESP_OK) return ESP_ERR_INVALID_ARG;
        put(o, NAMES[i]);
        put(o, value);
        put(o, "\r\n");
    }
    put(o, "END:VEVENT\r\n");
    return ESP_OK;
}

static esp_err_t build_geo(const json_node_t *args, out_t *o, char *why, size_t cap)
{
    double lat = 0, lon = 0;
    const json_node_t *lat_node = json_get(args, "lat");
    if (lat_node == NULL) return fail(why, cap, "lat", "is required");
    if (!json_double(lat_node, &lat)) return fail(why, cap, "lat", "must be a number");
    if (lat < -90.0 || lat > 90.0) return fail(why, cap, "lat", "is outside -90..90");

    const json_node_t *lon_node = json_get(args, "lon");
    if (lon_node == NULL) return fail(why, cap, "lon", "is required");
    if (!json_double(lon_node, &lon)) return fail(why, cap, "lon", "must be a number");
    if (lon < -180.0 || lon > 180.0) return fail(why, cap, "lon", "is outside -180..180");

    char pair[64];
    snprintf(pair, sizeof pair, "geo:%.15g,%.15g", lat, lon);
    put(o, pair);
    return ESP_OK;
}

esp_err_t qr_payload_build(const json_node_t *args, char *out, size_t cap,
                           size_t *out_len, char *why, size_t why_cap)
{
    if (why != NULL && why_cap > 0) why[0] = '\0';
    if (args == NULL || out == NULL || cap == 0) return ESP_ERR_INVALID_ARG;
    out[0] = '\0';

    const json_node_t *type_node = json_get(args, "type");
    const char *type = json_string(type_node);
    if (type_node == NULL) return fail(why, why_cap, "type", "is required");
    if (type == NULL) return fail(why, why_cap, "type", "must be a string");

    out_t o = {.buf = out, .cap = cap};
    esp_err_t err;
    if (strcmp(type, "url") == 0) err = build_url(args, &o, why, why_cap);
    else if (strcmp(type, "text") == 0) err = build_text(args, &o, why, why_cap);
    else if (strcmp(type, "vcard") == 0) err = build_vcard(args, &o, why, why_cap);
    else if (strcmp(type, "email") == 0) err = build_email(args, &o, why, why_cap);
    else if (strcmp(type, "phone") == 0) err = build_phone(args, &o, why, why_cap);
    else if (strcmp(type, "sms") == 0) err = build_sms(args, &o, why, why_cap);
    else if (strcmp(type, "event") == 0) err = build_event(args, &o, why, why_cap);
    else if (strcmp(type, "geo") == 0) err = build_geo(args, &o, why, why_cap);
    else err = fail(why, why_cap, "type", "is not one of the eight types");

    if (err != ESP_OK) {
        out[0] = '\0';
        if (out_len != NULL) *out_len = 0;
        return err;
    }

    if (o.overflow || o.len > QR_PAYLOAD_MAX) {
        out[0] = '\0';
        if (out_len != NULL) *out_len = 0;
        if (why != NULL && why_cap > 0) {
            snprintf(why, why_cap, "qr.make: payload is longer than %d bytes", QR_PAYLOAD_MAX);
        }
        return ESP_ERR_INVALID_SIZE;
    }

    if (out_len != NULL) *out_len = o.len;
    return ESP_OK;
}
