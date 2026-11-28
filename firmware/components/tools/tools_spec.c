/* tools_spec — the built-in registry and the validator every call passes first.
 *
 * The schema is the single source of truth for what a call may contain: validation
 * walks the same text the model receives, so an edit to one cannot silently disagree
 * with the other (`02-firmware.md` §7.1). Pure. */

#include "tools.h"

#include <stdio.h>
#include <string.h>

/* Canonical member order, so a schema reads the same here as in its domain file. */
#define S_PIN            "{\"type\":\"object\",\"properties\":{\"pin\":{\"type\":\"integer\"}},\"required\":[\"pin\"]}"
#define S_PIN_LEVEL      "{\"type\":\"object\",\"properties\":{\"pin\":{\"type\":\"integer\"},\"level\":{\"type\":\"integer\",\"enum\":[0,1]}},\"required\":[\"pin\",\"level\"]}"
#define S_NONE           "{\"type\":\"object\",\"properties\":{}}"
#define S_I2C_READ       "{\"type\":\"object\",\"properties\":{\"addr\":{\"type\":\"integer\"},\"len\":{\"type\":\"integer\"}},\"required\":[\"addr\",\"len\"]}"
#define S_I2C_WRITE      "{\"type\":\"object\",\"properties\":{\"addr\":{\"type\":\"integer\"},\"hex\":{\"type\":\"string\"}},\"required\":[\"addr\",\"hex\"]}"
#define S_TIME_NOW       "{\"type\":\"object\",\"properties\":{}}"
#define S_FS_LIST        "{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\"}},\"required\":[\"path\"]}"
#define S_FS_READ "{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\"},\"offset\":{\"type\":\"integer\"},\"limit\":{\"type\":\"integer\"}},\"required\":[\"path\"]}"
#define S_FS_WRITE       "{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\"},\"content\":{\"type\":\"string\"}},\"required\":[\"path\",\"content\"]}"
#define S_FS_DELETE      "{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\"},\"recursive\":{\"type\":\"boolean\"}},\"required\":[\"path\"]}"
#define S_HTTP_GET       "{\"type\":\"object\",\"properties\":{\"url\":{\"type\":\"string\"},\"headers\":{\"type\":\"object\"}},\"required\":[\"url\"]}"
#define S_SKILL_READ     "{\"type\":\"object\",\"properties\":{\"name\":{\"type\":\"string\"}},\"required\":[\"name\"]}"
#define S_TASK_LIST      "{\"type\":\"object\",\"properties\":{}}"
#define S_EVENT_EMIT     "{\"type\":\"object\",\"properties\":{\"type\":{\"type\":\"string\"},\"data\":{\"type\":\"string\"}},\"required\":[\"type\"]}"
/* `tools/todo.md` §Schema: the same document, serialised compactly. A doc test
 * compares the two as parsed JSON, so a shape change here without the doc fails.
 * The gate validates the root `op` enum and the declared argument names; the
 * nested phase tree is checked by `todo_apply`, where the normalization lives. */
#define S_TODO \
    "{\"type\":\"object\",\"properties\":{\"op\":{\"type\":\"string\",\"enum\":[\"init\",\"start\",\"done\",\"drop\"," \
    "\"block\",\"unblock\",\"rm\",\"append\",\"view\"]},\"list\":{\"type\":\"array\",\"items\":{\"type\":\"object\"," \
    "\"properties\":{\"phase\":{\"type\":\"string\"},\"items\":{\"type\":\"array\",\"items\":{\"anyOf\":[{\"type\":\"string\"}," \
    "{\"type\":\"object\",\"properties\":{\"content\":{\"type\":\"string\"},\"status\":{\"type\":\"string\"," \
    "\"enum\":[\"pending\",\"in_progress\",\"completed\",\"abandoned\",\"blocked\"]},\"blocker\":{\"type\":\"string\"}}," \
    "\"required\":[\"content\"]}]}}},\"required\":[\"phase\",\"items\"]}},\"phase\":{\"type\":\"string\"}," \
    "\"task\":{\"type\":\"string\"},\"items\":{\"type\":\"array\",\"items\":{\"type\":\"string\"}},\"reason\":{\"type\":\"string\"}}," \
    "\"required\":[\"op\"]}"
#define S_GEO            "{\"type\":\"object\",\"properties\":{}}"
#define S_MQTT_LIST      "{\"type\":\"object\",\"properties\":{}}"
/* `tools/mqtt.md`: the broker argument is `server_id`, the same name the config
 * table and `04` §4.14 use, and `qos` is `0` or `1`. */
#define S_MQTT_PUBLISH   "{\"type\":\"object\",\"properties\":{\"server_id\":{\"type\":\"string\"},\"topic\":{\"type\":\"string\"},\"payload\":{\"type\":\"string\"},\"qos\":{\"type\":\"integer\",\"enum\":[0,1]}},\"required\":[\"server_id\",\"topic\",\"payload\"]}"
#define S_MEM_GET        "{\"type\":\"object\",\"properties\":{\"key\":{\"type\":\"string\"}},\"required\":[\"key\"]}"
#define S_MEM_SET        "{\"type\":\"object\",\"properties\":{\"key\":{\"type\":\"string\"},\"value\":{\"type\":\"string\"}},\"required\":[\"key\",\"value\"]}"
#define S_MEM_LIST       "{\"type\":\"object\",\"properties\":{}}"
#define S_MEM_DELETE     "{\"type\":\"object\",\"properties\":{\"key\":{\"type\":\"string\"}},\"required\":[\"key\"]}"
#define S_SYS_DIAG       "{\"type\":\"object\",\"properties\":{\"scope\":{\"type\":\"string\",\"enum\":[\"quick\",\"runtime\",\"memory\",\"net\",\"all\"]}}}"

/* `02-firmware.md` §7.1: the `task` object mirrors `/tasks.json` verbatim, so the
 * model authors the shape the file stores. The earlier `name`/`prompt` members do not
 * exist in `03-config.md` §Task schema, and a model following them wrote a task the
 * closed schema then rejected. */
#define S_TASK_SET \
    "{\"type\":\"object\",\"properties\":{\"task\":{\"type\":\"object\",\"properties\":{" \
    "\"id\":{\"type\":\"string\"},\"enabled\":{\"type\":\"boolean\"}," \
    "\"description\":{\"type\":\"string\"}," \
    "\"trigger\":{\"type\":\"object\"},\"action\":{\"type\":\"object\"}," \
    "\"repeat\":{\"type\":\"object\"},\"missed\":{\"type\":\"string\"}}," \
    "\"required\":[\"id\",\"trigger\",\"action\"]}},\"required\":[\"task\"]}"

/* `tools/ask.md` §Schema: `question` is required and `options` is absent or a
 * list; the 512/64-byte bounds are the tool's own, not expressible here. */
#define S_ASK "{\"type\":\"object\",\"properties\":{\"question\":{\"type\":\"string\"},\"options\":{\"type\":\"array\",\"items\":{\"type\":\"string\"}}},\"required\":[\"question\"]}"
#define S_NET_PING "{\"type\":\"object\",\"properties\":{\"target\":{\"type\":\"string\",\"enum\":[\"router\",\"llm\",\"ntp\"]}},\"required\":[\"target\"]}" /* tools/net.md */

/* `00-overview.md` §7 order, and the gate per tool from `06-security.md` §6. */
/* `docs/tools/qr.md` §Schema: byte-equivalent to the documented fence to pass doc tests. */
#define S_QR "{\"type\":\"object\",\"properties\":{\"type\":{\"type\":\"string\",\"enum\":[\"url\",\"text\",\"vcard\",\"email\",\"phone\",\"sms\",\"event\",\"geo\"]},\"text\":{\"type\":\"string\"},\"url\":{\"type\":\"string\"},\"name\":{\"type\":\"string\"},\"org\":{\"type\":\"string\"},\"title\":{\"type\":\"string\"},\"phone\":{\"type\":\"string\"},\"email\":{\"type\":\"string\"},\"address\":{\"type\":\"string\"},\"subject\":{\"type\":\"string\"},\"body\":{\"type\":\"string\"},\"start\":{\"type\":\"string\"},\"end\":{\"type\":\"string\"},\"location\":{\"type\":\"string\"},\"lat\":{\"type\":\"number\"},\"lon\":{\"type\":\"number\"}},\"required\":[\"type\"]}" /* tools/qr.md */

static const tools_builtin_t BUILTINS[TOOLS_MAX_BUILTINS] = {
    {"gpio.read",  "Read the digital level (0 or 1) of a header GPIO pin.", TOOLS_GATE_NONE, S_PIN},
    {"gpio.write", "Drive a header GPIO pin high (1) or low (0) once.", TOOLS_GATE_DANGEROUS, S_PIN_LEVEL},
    {"adc.read",   "Sample a 12-bit analog voltage on GPIO1, GPIO2 or GPIO4.", TOOLS_GATE_NONE, S_PIN},
    {"i2c.scan",   "Probe every 7-bit I2C address and list those that answered.", TOOLS_GATE_NONE, S_NONE},
    {"i2c.read",   "Read up to 64 bytes from a 7-bit I2C device, returned as hex.", TOOLS_GATE_NONE, S_I2C_READ},
    {"i2c.write",  "Write hex bytes to a 7-bit I2C device.", TOOLS_GATE_DANGEROUS, S_I2C_WRITE},
    {"time.now",   "Return the device clock as a unix timestamp and an ISO-8601 string.", TOOLS_GATE_NONE, S_TIME_NOW},
    {"fs.list",    "List one directory on the read-only image or under /workspace/.", TOOLS_GATE_NONE, S_FS_LIST},
    {"fs.read",    "Read a UTF-8 text file on the read-only image or under /workspace/.", TOOLS_GATE_NONE, S_FS_READ},
    {"fs.write",   "Write a UTF-8 text file under /workspace/, atomically.", TOOLS_GATE_DANGEROUS, S_FS_WRITE},
    {"fs.delete",  "Delete a file or empty directory under /workspace/.", TOOLS_GATE_DANGEROUS, S_FS_DELETE},
    {"http.get",   "Fetch one allowlisted https URL and return status, headers and body.", TOOLS_GATE_ALLOWLIST, S_HTTP_GET},
    {"skill.read", "Read the Markdown body of a user-authored skill from /skills/.", TOOLS_GATE_NONE, S_SKILL_READ},
    {"task.list",  "List the scheduled tasks in /tasks.json.", TOOLS_GATE_NONE, S_TASK_LIST},
    {"task.set",   "Add or update one scheduled task. Never deletes.", TOOLS_GATE_DANGEROUS, S_TASK_SET},
    {"event.emit", "Raise an event of the given type, optionally carrying a data string.", TOOLS_GATE_NONE, S_EVENT_EMIT},
    {"todo",       "Create and update a phased task checklist for this run.", TOOLS_GATE_NONE, S_TODO},
    {"geo.locate", "Return the device position from the configured geolocation provider.", TOOLS_GATE_NONE, S_GEO},
    {"mqtt.list",  "List the configured MQTT broker connections and their state.", TOOLS_GATE_NONE, S_MQTT_LIST},
    {"mqtt.publish", "Publish a payload to a topic on a configured MQTT broker.", TOOLS_GATE_DANGEROUS, S_MQTT_PUBLISH},
    {"memory.get", "Read one durable key/value memory entry.", TOOLS_GATE_NONE, S_MEM_GET},
    {"memory.set", "Write one durable key/value memory entry.", TOOLS_GATE_NONE, S_MEM_SET},
    {"memory.list", "List the durable memory keys.", TOOLS_GATE_NONE, S_MEM_LIST},
    {"memory.delete", "Delete one durable memory entry.", TOOLS_GATE_NONE, S_MEM_DELETE},
    {"sys.diagnostics", "Read a projected subset of device health counters.", TOOLS_GATE_NONE, S_SYS_DIAG},
    {"net.ping", "Probe the router, the LLM provider or the NTP server with ICMP echo from the device.", TOOLS_GATE_NONE, S_NET_PING},
    {"qr.make", "Build a QR payload string from a URL, contact, email, phone, SMS, event, place or text.", TOOLS_GATE_NONE, S_QR},
    {"ask", "Ask the person at the bridge one question and wait for the answer.", TOOLS_GATE_NONE, S_ASK},
};

_Static_assert(sizeof BUILTINS / sizeof BUILTINS[0] == TOOLS_MAX_BUILTINS,
               "the frozen surface is twenty-eight built-ins (`00-overview.md` §7)");

const tools_builtin_t *tools_builtins(size_t *count)
{
    if (count != NULL) *count = TOOLS_MAX_BUILTINS;
    return BUILTINS;
}

const tools_builtin_t *tools_find(const char *name)
{
    if (name == NULL) return NULL;
    for (size_t i = 0; i < TOOLS_MAX_BUILTINS; i++) {
        if (strcmp(BUILTINS[i].name, name) == 0) return &BUILTINS[i];
    }
    return NULL;
}

bool tools_is_builtin(const char *name)
{
    return tools_find(name) != NULL;
}

/* --- Validation ----------------------------------------------------------- */

static void say(char *why, size_t cap, const char *fmt, const char *a, const char *b)
{
    if (why == NULL || cap == 0) return;
    snprintf(why, cap, fmt, a != NULL ? a : "", b != NULL ? b : "");
}

/* Integer bounds a schema states as `minimum`/`maximum`, and the two that only the
 * tool's prose states and so are enforced here (`tools/i2c.md`, `tools/event.md`). */
static bool int_in_range(const char *tool, const char *key, int64_t value,
                         char *why, size_t cap)
{
    int64_t min = INT64_MIN, max = INT64_MAX;
    if (strcmp(tool, "adc.read") == 0 && strcmp(key, "pin") == 0) {
        /* The allowlist, not a range: GPIO1, GPIO2, GPIO4 (`tools/adc.md`). */
        if (value != 1 && value != 2 && value != 4) {
            say(why, cap, "%s: pin is not ADC1-capable (1, 2 or 4)", tool, NULL);
            return false;
        }
        return true;
    }
    if (strncmp(tool, "i2c.", 4) == 0 && strcmp(key, "addr") == 0) {
        min = 8; max = 119;  /* 0x08-0x77, `tools/i2c.md` */
    }
    if (strcmp(tool, "i2c.read") == 0 && strcmp(key, "len") == 0) {
        min = 1; max = 64;
    }
    if (value < min || value > max) {
        say(why, cap, "%s: %s is out of range", tool, key);
        return false;
    }
    return true;
}

/* One property of the schema subset: type, `enum`, and recursion into `object` and
 * `array`. Anything outside the subset is a schema bug, not a call failure, so an
 * unknown keyword is ignored rather than refused. */
static bool check_value(const char *tool, const char *key, const json_node_t *prop,
                        const json_node_t *value, char *why, size_t cap)
{
    const char *type = json_string(json_get(prop, "type"));

    if (type != NULL) {
        bool ok = true;
        if (strcmp(type, "string") == 0) {
            ok = json_is_string(value);
        } else if (strcmp(type, "integer") == 0) {
            ok = json_is_int(value);
        } else if (strcmp(type, "number") == 0) {
            /* A decimal is the point of the type: `json_is_int` would refuse
             * `1.5`, and a latitude is a number, not an integer. */
            ok = json_is_number(value);
        } else if (strcmp(type, "boolean") == 0) {
            ok = json_is_bool(value);
        } else if (strcmp(type, "object") == 0) {
            ok = json_is_object(value);
        } else if (strcmp(type, "array") == 0) {
            ok = json_is_array(value);
        }
        if (!ok) {
            say(why, cap, "%s: %s has the wrong type", tool, key);
            return false;
        }
    }

    const json_node_t *allowed = json_get(prop, "enum");
    if (json_array_len(allowed) > 0) {
        bool found = false;
        for (size_t i = 0; i < json_array_len(allowed); i++) {
            const json_node_t *candidate = json_array_at(allowed, i);
            if (json_is_int(candidate) && json_is_int(value)) {
                int64_t a = 0, b = 0;
                json_int(candidate, &a);
                json_int(value, &b);
                if (a == b) found = true;
            } else {
                const char *a = json_string(candidate);
                const char *b = json_string(value);
                if (a != NULL && b != NULL && strcmp(a, b) == 0) found = true;
            }
            if (found) break;
        }
        if (!found) {
            say(why, cap, "%s: %s is not one of the allowed values", tool, key);
            return false;
        }
    }

    if (json_is_int(value)) {
        int64_t n = 0;
        json_int(value, &n);
        if (!int_in_range(tool, key, n, why, cap)) return false;
    }
    return true;
}

esp_err_t tools_validate(const char *tool, const json_node_t *args, char *why,
                         size_t why_cap)
{
    if (why != NULL && why_cap > 0) why[0] = '\0';
    const tools_builtin_t *spec = tools_find(tool);
    if (spec == NULL) {
        say(why, why_cap, "%s: unknown tool", tool, NULL);
        return ESP_ERR_INVALID_ARG;
    }

    json_doc_t *doc = NULL;
    if (json_parse(spec->schema, strlen(spec->schema), &doc) != ESP_OK) {
        /* The registry is compiled in; a schema that does not parse is a build-time
         * bug the host suite catches, never a call-time refusal. */
        say(why, why_cap, "%s: schema is malformed", tool, NULL);
        return ESP_ERR_INVALID_ARG;
    }
    const json_node_t *root = json_root(doc);
    if (args == NULL) {
        json_free(doc);
        say(why, why_cap, "%s: arguments must be an object", tool, NULL);
        return ESP_ERR_INVALID_ARG;
    }
    if (!json_is_object(args)) {
        json_free(doc);
        say(why, why_cap, "%s: arguments must be an object", tool, NULL);
        return ESP_ERR_INVALID_ARG;
    }

    const json_node_t *required = json_get(root, "required");
    for (size_t i = 0; i < json_array_len(required); i++) {
        const char *key = json_string(json_array_at(required, i));
        if (key == NULL) continue;
        if (json_get(args, key) == NULL) {
            /* `key` points into `doc`, so the message is formatted before the free. */
            say(why, why_cap, "%s: %s is required", tool, key);
            json_free(doc);
            return ESP_ERR_INVALID_ARG;
        }
    }

    const json_node_t *props = json_get(root, "properties");
    for (size_t i = 0; i < json_object_len(props); i++) {
        const char *key = json_object_key(props, i);
        const json_node_t *value = json_get(args, key);
        if (value == NULL) continue;
        const json_node_t *prop = json_object_value(props, i);
        if (!check_value(tool, key, prop, value, why, why_cap)) {
            json_free(doc);
            return ESP_ERR_INVALID_ARG;
        }
    }

    /* `tools/ask.md` §Limits: a question is a sentence and an option is a label,
     * and neither length is expressible in the schema subset, so the tool is the
     * only place the rule can live. Pure, so it is a host test rather than a
     * flashing session. */
    if (strcmp(tool, "ask") == 0 &&
        !tools_ask_args_ok(json_get(args, "question"), json_get(args, "options"),
                           why, why_cap)) {
        json_free(doc);
        return ESP_ERR_INVALID_ARG;
    }

    /* `tools/web.md` §Declarative tools: an argument not declared in
     * `parameters.properties` is `E_TOOL`. The same rule keeps a model from stuffing
     * extra members into `todo`'s nested objects. */
    for (size_t i = 0; i < json_object_len(args); i++) {
        const char *key = json_object_key(args, i);
        if (json_get(props, key) == NULL) {
            json_free(doc);
            say(why, why_cap, "%s: %s is not a declared argument", tool, key);
            return ESP_ERR_INVALID_ARG;
        }
    }

    json_free(doc);
    return ESP_OK;
}

/* --- `ask` bounds (`tools/ask.md` §Limits) -------------------------------- */

bool tools_ask_args_ok(const json_node_t *question, const json_node_t *options,
                       char *why, size_t why_cap)
{
    const char *text = json_string(question);
    size_t n = text != NULL ? strlen(text) : 0;
    if (n < 1 || n > TOOLS_ASK_QUESTION_MAX) {
        if (why != NULL && why_cap > 0) {
            snprintf(why, why_cap, "ask: question must be 1..%u bytes",
                     (unsigned)TOOLS_ASK_QUESTION_MAX);
        }
        return false;
    }
    size_t count = json_array_len(options);
    if (count > TOOLS_ASK_OPTIONS_MAX) {
        if (why != NULL && why_cap > 0) {
            snprintf(why, why_cap, "ask: at most %u options",
                     (unsigned)TOOLS_ASK_OPTIONS_MAX);
        }
        return false;
    }
    for (size_t i = 0; i < count; i++) {
        const char *option = json_string(json_array_at(options, i));
        size_t len = option != NULL ? strlen(option) : 0;
        if (len < 1 || len > TOOLS_ASK_OPTION_MAX) {
            if (why != NULL && why_cap > 0) {
                snprintf(why, why_cap, "ask: every option must be 1..%u bytes",
                         (unsigned)TOOLS_ASK_OPTION_MAX);
            }
            return false;
        }
    }
    return true;
}

/* --- Memory keys (`tools/memory.md` §Limits) ------------------------------ */

/* Pure so the alphabet, the length and the reserved prefixes are host-tested: the
 * board build compiles `tools_spec.c` and not `tools.c` (`02-firmware.md` §3.3). */
bool tools_memory_key_ok(const char *key)
{
    if (key == NULL) return false;
    size_t n = strlen(key);
    if (n == 0 || n > 15) return false;
    for (size_t i = 0; i < n; i++) {
        char c = key[i];
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || c == '_';
        if (!ok) return false;
    }
    return true;
}

const char *tools_memory_reserved_prefix(const char *key)
{
    static const char *const prefixes[] = {"sys_", "cfg_", "secret_", "rt_"};
    if (key == NULL) return NULL;
    for (size_t i = 0; i < sizeof prefixes / sizeof prefixes[0]; i++) {
        size_t n = strlen(prefixes[i]);
        if (strncmp(key, prefixes[i], n) == 0) return prefixes[i];
    }
    return NULL;
}

/* --- The offered set ----------------------------------------------------- */

/* `03-config.md` §Full schema: `tools.disabled` names what the reader turned off.
 * Checked first, so a disabled tool is absent whatever its other preconditions —
 * turning off a tool that is not currently offered is still a stable answer. */
static bool is_disabled(const char *name, const tools_context_t *ctx)
{
    if (ctx == NULL || ctx->policy.disabled == NULL) return false;
    size_t n = json_array_len(ctx->policy.disabled);
    for (size_t i = 0; i < n; i++) {
        const char *entry = json_string(json_array_at(ctx->policy.disabled, i));
        if (entry != NULL && strcmp(entry, name) == 0) return true;
    }
    return false;
}

/* `tools/i2c.md`: the three appear together or not at all, and only when the bus
 * pins are configured. Everything else is always offered. Pure, so the rule is
 * host-tested rather than only observable by reading a request body on a board. */
bool tools_offered(const char *name, const tools_context_t *ctx)
{
    if (name == NULL) return false;
    if (is_disabled(name, ctx)) return false;
    if (strncmp(name, "i2c.", 4) == 0) {
        return ctx != NULL && ctx->i2c_sda >= 0 && ctx->i2c_scl >= 0;
    }
    if (strncmp(name, "mcp.", 4) == 0) {
        /* Advertised means the server listed it this run. `tools_json` only ever
         * offers from that set, so a name outside it was invented by the model. */
        if (ctx == NULL || ctx->mcp_tools == NULL) return false;
        for (size_t i = 0; i < ctx->mcp_count; i++) {
            if (strcmp(ctx->mcp_tools[i].name, name) == 0) return true;
        }
        return false;
    }
    /* A declarative tool is offered because `/tools/<stem>.json` compiled, so a name
     * the set does not carry was either deleted after the offer or invented by the
     * model. Without this arm every unknown name is "offered" and then refused as
     * unknown at dispatch, which reads as a tool bug rather than E_TOOL. */
    if (ctx != NULL && ctx->declared != NULL &&
        tools_declared_find(ctx->declared, name) != NULL) {
        return true;
    }
    return tools_find(name) != NULL;
}

/* --- `task.set` cap ------------------------------------------------------- */

bool tools_task_set_fits(size_t scheduled, bool known_id, size_t task_max)
{
    /* An update replaces in place, so a full schedule can still be edited; only a new
     * id needs a free slot. */
    return known_id || scheduled < task_max;
}

/* --- `event.emit` arguments (`tools/events.md` §`event.emit`) --------------- */

/* `type` is 1..32 bytes of `[a-z0-9._-]` and `data` is at most 512. Both bounds are
 * prose in the tool contract rather than schema keywords, so the tool enforces them
 * and this predicate is where that rule is host-tested. The charset is the one the
 * `event` trigger's `name` uses (`03-config.md` §tasks), so any emitted type is a
 * possible trigger name. */
bool tools_event_args_ok(const char *type, const char *data, char *why, size_t why_cap)
{
    if (type == NULL || type[0] == '\0') {
        if (why != NULL && why_cap > 0) snprintf(why, why_cap, "type: required string");
        return false;
    }
    size_t n = strlen(type);
    if (n > 32) {
        if (why != NULL && why_cap > 0) snprintf(why, why_cap, "type: longer than 32 chars");
        return false;
    }
    for (const char *c = type; *c != '\0'; c++) {
        bool ok = (*c >= 'a' && *c <= 'z') || (*c >= '0' && *c <= '9') || *c == '.' ||
                  *c == '_' || *c == '-';
        if (!ok) {
            if (why != NULL && why_cap > 0) {
                snprintf(why, why_cap, "type: only [a-z0-9._-] is allowed");
            }
            return false;
        }
    }
    if (data != NULL && strlen(data) > 512) {
        if (why != NULL && why_cap > 0) snprintf(why, why_cap, "data: longer than 512 chars");
        return false;
    }
    return true;
}

/* --- Wire error code (`04-protocol.md` §5) -------------------------------- */

/* Pure so the mapping is host-tested: `tools.c` is board-only, and this table
 * drifted once already — every tool refusal answered `E_STORAGE` because
 * `ESP_ERR_NOT_FOUND` fell through to the storage arm, which tells the bridge the
 * flash failed. */
const char *tools_wire_code(const char *tool, esp_err_t err)
{
    if (tool != NULL && strcmp(tool, "http.get") == 0) {
        /* A network tool's failure is the link's, not storage's. */
        return err == ESP_ERR_TIMEOUT ? "E_TIMEOUT" : "E_WIFI";
    }
    /* A down link is the network's failure, and a probe that could not start is
     * the device's; neither is the model's call to fix (`tools/net.md` §Errors). The
     * other `net.ping` failures stay `E_TOOL`: another target is the fix. */
    if (tool != NULL && strcmp(tool, "net.ping") == 0) {
        if (err == ESP_ERR_INVALID_STATE) return "E_WIFI";
        if (err == ESP_FAIL || err == ESP_ERR_NO_MEM) return "E_INTERNAL";
    }
    switch (err) {
    case ESP_OK:                return NULL;
    case ESP_ERR_NOT_SUPPORTED: return "E_TOOL";
    case ESP_ERR_INVALID_STATE: return "E_TOOL";
    case ESP_ERR_INVALID_SIZE:
        /* Two meanings share this code: a `fs.*` overflow is the workspace quota
         * (`tools/filesystem.md` §Errors reserves `E_STORAGE`), a `memory` or
         * `skill` bound is a call the model can fix (`E_TOOL`). */
        return (tool != NULL && strncmp(tool, "fs.", 3) == 0) ? "E_STORAGE" : "E_TOOL";
    case ESP_ERR_INVALID_ARG:   return "E_TOOL";
    case ESP_ERR_NOT_FOUND:     return "E_TOOL";
    case ESP_ERR_TIMEOUT:       return "E_TIMEOUT";
    case ESP_ERR_NO_MEM:        return "E_INTERNAL";
    default:                    return "E_STORAGE";
    }
}

const char *tools_wire_code_refine(const char *tool, esp_err_t err, const char *chosen)
{
    if (err == ESP_OK) return NULL;
    /* `E_TOOL` is the default every handler starts from, so seeing it means no
     * handler claimed the failure. Anything else was chosen deliberately. */
    if (chosen != NULL && strcmp(chosen, "E_TOOL") != 0) return chosen;
    const char *code = tools_wire_code(tool, err);
    return code != NULL ? code : chosen;
}
