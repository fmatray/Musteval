/* The reader task for the USB-Serial/JTAG CDC endpoint (`02-firmware.md` §3.1
 * step 7, §3.3). Board-only: the host suite tests the codec, not the port, so this
 * file never enters the `linux` build. */

#include "link.h"

#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_timer.h"

#include "driver/usb_serial_jtag.h"
#include "esp_log.h"

static const char *TAG = "link";

/* The driver owns one endpoint and one reader: this task. Statics are the honest
 * shape, because a second reader would desynchronise the framing (§1.1). */
static link_reader_t s_reader;

/* `04` §3.1: after a refused handshake the port is closed. Inbound bytes stop being
 * framed here; the task keeps running so a reflash and a later `hello` need no
 * recovery path, and nothing is torn down that other tasks write through. */
static volatile bool s_closed;

static esp_err_t cdc_write(const char *buf, size_t len)
{
    /* One call per frame: the framing depends on no other task interleaving bytes,
     * which `link_emit` guarantees by calling the writer exactly once (§1.2). */
    int written = usb_serial_jtag_write_bytes(buf, len, pdMS_TO_TICKS(100));
    return written == (int)len ? ESP_OK : ESP_FAIL;
}

static link_status_source_t s_status_source;
static link_ping_gate_t s_ping_gate;

static void read_line(const char *line, size_t len, link_line_status_t status)
{
    /* `04` §3.1: a refused handshake "closes the port". Dropping inbound bytes is
     * what that means from here — `ping` is answered below, in this task, so a
     * check in the sink would still answer the keepalive and leave the port
     * observably alive. Logs keep flowing: they are already queued through the
     * console writer and are not the peer's input. */
    if (s_closed) return;

    if (status != LINK_LINE_OK) {
        /* §1.2: the answer depends on whether an `id` is still recoverable, which
         * `link_refuse_line` decides. Length is the bytes actually seen. */
        link_refuse_line(line, len, "", "malformed frame", 0);
        return;
    }

    json_doc_t *frame = NULL;
    const char *bad_field = NULL;
    esp_err_t err = link_frame_parse(line, len, &frame, &bad_field);
    if (err != ESP_OK) {
        /* Naming the member is what makes the error actionable (§4 `E_PROTOCOL`,
         * §1.2). A parse failure has no type to dispatch on. */
        link_refuse_line(line, len, NULL,
                         bad_field != NULL ? bad_field : "frame", 0);
        return;
    }

    const json_node_t *root = json_root(frame);
    const char *type = json_string(json_get(root, "type"));

    /* `ping` is answered here, not by the sink: §3.7 makes it live while a run is
     * in flight, and routing it through `app` would put a keepalive behind the
     * agent. Direction is already validated by `link_frame_parse`.
     *
     * §6: while the handshake is pending it is refused like every other type, so a
     * device that rebooted into `LINK_PENDING` cannot answer the bridge heartbeat. */
    if (type != NULL && strcmp(type, "ping") == 0) {
        if (s_ping_gate != NULL && !s_ping_gate()) {
            /* §1.2: the refusal echoes the ping's own `id`, which is what makes
             * the bridge see a non-`pong` answer as a missed pong. */
            link_refuse_line(line, len, "ping", "handshake required", 0);
        } else {
            const char *id = json_string(json_get(root, "id"));
            if (id != NULL) link_emit_pong(id, 0);
        }
    } else if (type != NULL) {
        /* `link_sink_get` is `link`'s own accessor, so the task reads the sink the
         * same way any other module would: registration stays in `link.c`. */
        const link_sink_t *sink = link_sink_get();
        if (sink != NULL && sink->on_frame != NULL) {
            sink->on_frame(root);
        } else {
            ESP_LOGW(TAG, "inbound frame of type %s dropped: no sink", type);
        }
    }

    json_free(frame);
}

static int64_t s_last_push_us;
static void link_task(void *arg)
{
    (void)arg;
    uint8_t buf[256];

    for (;;) {
        /* A blocking read with a long timeout, not a poll: the task sleeps until
         * bytes arrive, which is the power rule `08-code-architecture.md` §5.2
         * requires. A timeout is simply "no frame yet". */
        int n = usb_serial_jtag_read_bytes(buf, sizeof(buf), pdMS_TO_TICKS(100));
        if (n <= 0) {
            /* `04-protocol.md` §3.9: idle is the only time to push, and the 100 ms
             * timeout is how this task notices it. Emitting from here rather than a
             * timer callback keeps the CDC write off the timer task (§5.2: no
             * blocking work outside a task). A pending or closed port is still
             * idle: the timestamp advances either way so the attempt is not retried
             * every timeout. */
            int64_t now = esp_timer_get_time();
            if (s_status_source != NULL && now - s_last_push_us >= LINK_STATUS_PERIOD_US) {
                if (!s_closed) {
                    char id[LINK_ID_MAX + 1];
                    link_next_id(id, sizeof id);
                    (void)s_status_source(id);
                }
                s_last_push_us = now;
            }
            continue;
        }

        for (int i = 0; i < n; i++) {
            size_t line_len = 0;
            link_line_status_t status = LINK_LINE_OK;
            if (link_reader_feed(&s_reader, (char)buf[i], &line_len, &status)) {
                read_line(link_reader_line(&s_reader), line_len, status);
            }
        }
    }
}

esp_err_t link_start(void)
{
    static bool started = false;
    if (started) return ESP_OK;

    /* The secondary console writes through this same driver's buffer, so installing
     * it does not create a second owner of the endpoint (`02-firmware.md` §3.1).
     *
     * The buffers are the protocol limits, not IDF's 256-byte default: `link_emit`
     * makes exactly one writer call per frame so two tasks cannot interleave halves
     * of a line, and a ring smaller than `LINK_TX_MAX` would refuse that single call
     * for any frame over 256 bytes and drop it. */
    usb_serial_jtag_driver_config_t config = {
        .tx_buffer_size = LINK_TX_MAX + 2,
        .rx_buffer_size = LINK_RX_MAX + 2,
    };
    esp_err_t err = usb_serial_jtag_driver_install(&config);
    if (err != ESP_OK) {
        /* Reported, not fatal: `app` decides whether a device without a link boots
         * to a halt or keeps going (`02-firmware.md` §3.1 step 7). */
        ESP_LOGE(TAG, "cdc driver install failed: %s", esp_err_to_name(err));
        return err;
    }

    link_reader_reset(&s_reader);
    link_set_writer(cdc_write);

    /* High priority: a frame must be answered while the agent is busy (§3.3). The
     * task blocks on the read, so it costs nothing when idle.
     *
     * 8 KiB, not 4: `hello` is dispatched on this stack and builds the tool context
     * there, which walks the declarative set and parses every file under `/tools`
     * through cJSON. At 4 KiB that chain overflowed the task and panicked the board
     * on the first `hello` — the device booted, answered `ping` (which never leaves
     * this task), and then reset instead of answering the handshake. */
    BaseType_t created = xTaskCreate(link_task, "link_task", LINK_TASK_STACK, NULL,
                                     configMAX_PRIORITIES - 3, NULL);
    if (created != pdPASS) {
        ESP_LOGE(TAG, "link task could not start");
        return ESP_ERR_NO_MEM;
    }

    started = true;
    return ESP_OK;
}


void link_set_status_source(link_status_source_t fn)
{
    s_status_source = fn;
}

/* `04` §6: `link` does not know the auth state, so the sink owner supplies it. */
void link_set_ping_gate(link_ping_gate_t fn)
{
    s_ping_gate = fn;
}

/* `04` §3.9's post-handshake push is emitted by `app`, which cannot reach the
 * idle deadline. Without this stamp the next 100 ms timeout would push again. */
void link_status_mark_pushed(void)
{
    s_last_push_us = esp_timer_get_time();
}
void link_close(void)
{
    s_closed = true;
}
