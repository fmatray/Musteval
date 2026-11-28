#include "unity.h"
#include "store.h"
#include "tools.h"

#include <string.h>

/* The builder is internal to the tools component; the registry is what a caller
 * reaches, but the exact payload text is built here, so the test binds the symbol
 * directly rather than re-deriving it through `tools_call`. */
extern esp_err_t qr_payload_build(const json_node_t *args, char *out, size_t cap,
                                  size_t *out_len, char *why, size_t why_cap);

/* Every case is "these arguments produce exactly this payload" or "these arguments
 * are refused with this message", so one helper returns the status and leaves the
 * payload and the refusal where the case can read them. */
/* Exactly the production buffer, `tools.c`'s `payload[QR_PAYLOAD_MAX + 1]`: a test
 * buffer with slack cannot reach the overflow branch that refuses an oversize payload
 * before the ceiling check runs, so the guard would look unreachable when it is not. */
static char g_out[QR_PAYLOAD_MAX + 1];
static char g_why[TOOLS_ERR_MAX];
static size_t g_len;

static esp_err_t build(const char *args_json)
{
    json_doc_t *doc = NULL;
    TEST_ASSERT_EQUAL_INT(ESP_OK, json_parse(args_json, strlen(args_json), &doc));
    memset(g_out, 0, sizeof g_out);
    g_len = 0;
    esp_err_t err = qr_payload_build(json_root(doc), g_out, sizeof g_out, &g_len,
                                     g_why, sizeof g_why);
    json_free(doc);
    return err;
}

/* The eight payload syntaxes (`docs/tools/qr.md` §Types), asserted as exact text:
 * a scanner consumes the string, not its shape, so `BEGIN:VCARD` and the CRLF
 * line ends are the contract. */
TEST_CASE("qr.make builds each of the eight payloads exactly", "[qr]")
{
    TEST_ASSERT_EQUAL_INT(ESP_OK, build("{\"type\":\"url\",\"url\":\"https://example.com\"}"));
    TEST_ASSERT_EQUAL_STRING("https://example.com", g_out);
    TEST_ASSERT_EQUAL_size_t(strlen("https://example.com"), g_len);

    TEST_ASSERT_EQUAL_INT(ESP_OK, build("{\"type\":\"text\",\"text\":\"hello there\"}"));
    TEST_ASSERT_EQUAL_STRING("hello there", g_out);

    TEST_ASSERT_EQUAL_INT(ESP_OK, build(
        "{\"type\":\"vcard\",\"name\":\"Ada Lovelace\",\"org\":\"Analytical\","
        "\"title\":\"Engineer\",\"phone\":\"+4400\",\"email\":\"ada@example.com\","
        "\"address\":\"London\"}"));
    TEST_ASSERT_EQUAL_STRING(
        "BEGIN:VCARD\r\nVERSION:3.0\r\nFN:Ada Lovelace\r\nORG:Analytical\r\n"
        "TITLE:Engineer\r\nTEL:+4400\r\nEMAIL:ada@example.com\r\nADR:London\r\n"
        "END:VCARD\r\n", g_out);

    TEST_ASSERT_EQUAL_INT(ESP_OK, build(
        "{\"type\":\"email\",\"email\":\"a@b.com\",\"subject\":\"Hi there\",\"body\":\"Text\"}"));
    TEST_ASSERT_EQUAL_STRING("mailto:a@b.com?subject=Hi there&body=Text", g_out);

    /* A subject alone starts the query with `?`; the `&` is only for the second
     * parameter, which is the arm that would break if the separator were fixed. */
    TEST_ASSERT_EQUAL_INT(ESP_OK, build("{\"type\":\"email\",\"email\":\"a@b.com\",\"subject\":\"S\"}"));
    TEST_ASSERT_EQUAL_STRING("mailto:a@b.com?subject=S", g_out);
    TEST_ASSERT_EQUAL_INT(ESP_OK, build("{\"type\":\"email\",\"email\":\"a@b.com\",\"body\":\"B\"}"));
    TEST_ASSERT_EQUAL_STRING("mailto:a@b.com?body=B", g_out);

    TEST_ASSERT_EQUAL_INT(ESP_OK, build("{\"type\":\"phone\",\"phone\":\"+15551234\"}"));
    TEST_ASSERT_EQUAL_STRING("tel:+15551234", g_out);

    TEST_ASSERT_EQUAL_INT(ESP_OK, build("{\"type\":\"sms\",\"phone\":\"+15551234\",\"body\":\"Hi\"}"));
    TEST_ASSERT_EQUAL_STRING("sms:+15551234?body=Hi", g_out);

    TEST_ASSERT_EQUAL_INT(ESP_OK, build(
        "{\"type\":\"event\",\"text\":\"Standup\",\"start\":\"20261128T090000Z\","
        "\"end\":\"20261128T091500Z\",\"location\":\"Room 1\"}"));
    TEST_ASSERT_EQUAL_STRING(
        "BEGIN:VEVENT\r\nSUMMARY:Standup\r\nDTSTART:20261128T090000Z\r\n"
        "DTEND:20261128T091500Z\r\nLOCATION:Room 1\r\nEND:VEVENT\r\n", g_out);

    TEST_ASSERT_EQUAL_INT(ESP_OK, build("{\"type\":\"geo\",\"lat\":1.23,\"lon\":4.56}"));
    TEST_ASSERT_EQUAL_STRING("geo:1.23,4.56", g_out);
}

/* `%g` trims trailing zeros, and a whole-number coordinate must not gain a decimal
 * tail a scanner would read as precision it does not have. */
TEST_CASE("qr.make prints a geo pair without trailing zeros", "[qr]")
{
    TEST_ASSERT_EQUAL_INT(ESP_OK, build("{\"type\":\"geo\",\"lat\":52.0,\"lon\":-1.0}"));
    TEST_ASSERT_EQUAL_STRING("geo:52,-1", g_out);

    TEST_ASSERT_EQUAL_INT(ESP_OK, build("{\"type\":\"geo\",\"lat\":-90.0,\"lon\":180.0}"));
    TEST_ASSERT_EQUAL_STRING("geo:-90,180", g_out);

    TEST_ASSERT_EQUAL_INT(ESP_OK, build("{\"type\":\"geo\",\"lat\":-0.5,\"lon\":0.25}"));
    TEST_ASSERT_EQUAL_STRING("geo:-0.5,0.25", g_out);
}

/* A required field that is absent and one that is present but empty are different
 * refusals, because the model's fix differs: supply the argument, versus fill it. */
TEST_CASE("qr.make refuses a missing or empty required argument", "[qr]")
{
    TEST_ASSERT_EQUAL_INT(ESP_ERR_INVALID_ARG, build("{\"type\":\"url\"}"));
    TEST_ASSERT_NOT_NULL(strstr(g_why, "qr.make: url is required"));

    TEST_ASSERT_EQUAL_INT(ESP_ERR_INVALID_ARG, build("{\"type\":\"url\",\"url\":\"\"}"));
    TEST_ASSERT_NOT_NULL(strstr(g_why, "qr.make: url is empty"));

    TEST_ASSERT_EQUAL_INT(ESP_ERR_INVALID_ARG, build("{\"type\":\"text\",\"text\":\"\"}"));
    TEST_ASSERT_NOT_NULL(strstr(g_why, "qr.make: text is empty"));

    TEST_ASSERT_EQUAL_INT(ESP_ERR_INVALID_ARG, build("{\"type\":\"vcard\"}"));
    TEST_ASSERT_NOT_NULL(strstr(g_why, "qr.make: name is required"));

    TEST_ASSERT_EQUAL_INT(ESP_ERR_INVALID_ARG, build("{\"type\":\"event\",\"text\":\"S\"}"));
    TEST_ASSERT_NOT_NULL(strstr(g_why, "qr.make: start is required"));
}

/* Structure injection: a control byte in a field that becomes a line, or a query
 * parameter, would end the field early and let the rest be read as a new one. */
TEST_CASE("qr.make refuses a control character in every structured field", "[qr]")
{
    TEST_ASSERT_EQUAL_INT(ESP_ERR_INVALID_ARG, build("{\"type\":\"url\",\"url\":\"http://a.com\\n\"}"));
    TEST_ASSERT_NOT_NULL(strstr(g_why, "qr.make: url contains a control character"));

    TEST_ASSERT_EQUAL_INT(ESP_ERR_INVALID_ARG, build("{\"type\":\"vcard\",\"name\":\"A\\r\"}"));
    TEST_ASSERT_NOT_NULL(strstr(g_why, "qr.make: name contains a control character"));

    TEST_ASSERT_EQUAL_INT(ESP_ERR_INVALID_ARG, build("{\"type\":\"vcard\",\"name\":\"A\",\"org\":\"B\\n\"}"));
    TEST_ASSERT_NOT_NULL(strstr(g_why, "qr.make: org contains a control character"));

    TEST_ASSERT_EQUAL_INT(ESP_ERR_INVALID_ARG, build(
        "{\"type\":\"email\",\"email\":\"a@b.com\",\"subject\":\"S\\r\\nBcc: x\"}"));
    TEST_ASSERT_NOT_NULL(strstr(g_why, "qr.make: subject contains a control character"));

    TEST_ASSERT_EQUAL_INT(ESP_ERR_INVALID_ARG, build(
        "{\"type\":\"email\",\"email\":\"a@b.com\",\"body\":\"B\\n\"}"));
    TEST_ASSERT_NOT_NULL(strstr(g_why, "qr.make: body contains a control character"));

    TEST_ASSERT_EQUAL_INT(ESP_ERR_INVALID_ARG, build("{\"type\":\"sms\",\"phone\":\"1\",\"body\":\"B\\n\"}"));
    TEST_ASSERT_NOT_NULL(strstr(g_why, "qr.make: body contains a control character"));

    TEST_ASSERT_EQUAL_INT(ESP_ERR_INVALID_ARG, build(
        "{\"type\":\"event\",\"text\":\"S\",\"start\":\"T\",\"location\":\"L\\n\"}"));
    TEST_ASSERT_NOT_NULL(strstr(g_why, "qr.make: location contains a control character"));
}

/* A space inside a phone number or an address is not a scanner's space to break on,
 * so those fields refuse it. `text` is the one payload that may hold anything. */
TEST_CASE("qr.make refuses a space where the scheme cannot carry one", "[qr]")
{
    TEST_ASSERT_EQUAL_INT(ESP_ERR_INVALID_ARG, build("{\"type\":\"phone\",\"phone\":\"1 2\"}"));
    TEST_ASSERT_NOT_NULL(strstr(g_why, "qr.make: phone contains a space"));

    TEST_ASSERT_EQUAL_INT(ESP_ERR_INVALID_ARG, build("{\"type\":\"email\",\"email\":\"a b@c.com\"}"));
    TEST_ASSERT_NOT_NULL(strstr(g_why, "qr.make: email contains a space"));

    TEST_ASSERT_EQUAL_INT(ESP_OK, build("{\"type\":\"text\",\"text\":\"spaces and\\ttabs are text\"}"));
    TEST_ASSERT_EQUAL_STRING("spaces and\ttabs are text", g_out);
}

TEST_CASE("qr.make refuses a coordinate outside its range", "[qr]")
{
    TEST_ASSERT_EQUAL_INT(ESP_ERR_INVALID_ARG, build("{\"type\":\"geo\",\"lat\":90.5,\"lon\":0.0}"));
    TEST_ASSERT_NOT_NULL(strstr(g_why, "qr.make: lat is outside -90..90"));

    TEST_ASSERT_EQUAL_INT(ESP_ERR_INVALID_ARG, build("{\"type\":\"geo\",\"lat\":0.0,\"lon\":-180.5}"));
    TEST_ASSERT_NOT_NULL(strstr(g_why, "qr.make: lon is outside -180..180"));

    TEST_ASSERT_EQUAL_INT(ESP_ERR_INVALID_ARG, build("{\"type\":\"geo\",\"lon\":0.0}"));
    TEST_ASSERT_NOT_NULL(strstr(g_why, "qr.make: lat is required"));

    TEST_ASSERT_EQUAL_INT(ESP_ERR_INVALID_ARG, build("{\"type\":\"geo\",\"lat\":0.0}"));
    TEST_ASSERT_NOT_NULL(strstr(g_why, "qr.make: lon is required"));

    TEST_ASSERT_EQUAL_INT(ESP_ERR_INVALID_ARG, build("{\"type\":\"geo\",\"lat\":\"1\",\"lon\":\"2\"}"));
    TEST_ASSERT_NOT_NULL(strstr(g_why, "qr.make: lat must be a number"));
}

TEST_CASE("qr.make refuses an unknown type", "[qr]")
{
    TEST_ASSERT_EQUAL_INT(ESP_ERR_INVALID_ARG, build("{\"type\":\"wifi\",\"text\":\"x\"}"));
    TEST_ASSERT_NOT_NULL(strstr(g_why, "qr.make: type is not one of the eight types"));

    TEST_ASSERT_EQUAL_INT(ESP_ERR_INVALID_ARG, build("{\"text\":\"x\"}"));
    TEST_ASSERT_NOT_NULL(strstr(g_why, "qr.make: type is required"));

    TEST_ASSERT_EQUAL_INT(ESP_ERR_INVALID_ARG, build("{\"type\":7}"));
    TEST_ASSERT_NOT_NULL(strstr(g_why, "qr.make: type must be a string"));
}

/* The ceiling is inclusive: a payload of exactly QR_PAYLOAD_MAX is buildable, and one
 * byte more is refused rather than truncated — a shortened payload scans to the wrong
 * data, which is worse than no code at all. */
TEST_CASE("qr.make accepts the byte ceiling and refuses one more", "[qr]")
{
    static char json[QR_PAYLOAD_MAX + 64];
    static char text[QR_PAYLOAD_MAX + 2];

    memset(text, 'x', QR_PAYLOAD_MAX);
    text[QR_PAYLOAD_MAX] = '\0';
    snprintf(json, sizeof json, "{\"type\":\"text\",\"text\":\"%s\"}", text);
    TEST_ASSERT_EQUAL_INT(ESP_OK, build(json));
    TEST_ASSERT_EQUAL_size_t(QR_PAYLOAD_MAX, g_len);
    TEST_ASSERT_EQUAL_size_t(QR_PAYLOAD_MAX, strlen(g_out));

    text[QR_PAYLOAD_MAX] = 'x';
    text[QR_PAYLOAD_MAX + 1] = '\0';
    snprintf(json, sizeof json, "{\"type\":\"text\",\"text\":\"%s\"}", text);
    TEST_ASSERT_EQUAL_INT(ESP_ERR_INVALID_SIZE, build(json));
    TEST_ASSERT_NOT_NULL(strstr(g_why, "qr.make: payload is longer than"));
    TEST_ASSERT_EQUAL_STRING("", g_out);
    TEST_ASSERT_EQUAL_size_t(0, g_len);
}

void setUp(void) {}
void tearDown(void) {}
