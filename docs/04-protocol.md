# 04 — Wire Protocol

Status: frozen by `docs/00-overview.md` §6. This document expands that contract; it
never overrides it. Where a detail here is not stated in the overview it is marked
`[ASSUMPTION]`, and any conflict resolves upward to `00-overview.md`.

Audience: firmware `link` module and the Python bridge (`docs/05-bridge.md`).

## 1. Transport

| Property | Value |
|---|---|
| Physical link | USB-Serial/JTAG CDC (native USB, no UART bridge chip) |
| Framing | NDJSON: one JSON object per line, UTF-8, terminated by a single `\n` |
| Direction | Full duplex, independent byte streams |
| Device RX limit | 4096 bytes per line, including the terminating `\n` |
| Device TX limit | 16384 bytes per line, including the terminating `\n` |
| Request/reply | Correlated by `id` in the reply, echoed as `reply_to` |
| Encryption | None. USB is a local wire; secrets are never sent device-to-bridge |

`serial.baud` in `config.json` is retained for host-tool compatibility. CDC-ACM
ignores the value; the bridge still opens the port at that rate so that non-ACM
adapters and terminal multiplexers behave identically `[ASSUMPTION]`.

### 1.1 Line discipline

1. A line is complete only when `\n` arrives. A frame MUST NOT contain a literal
   `\n` inside its JSON text; JSON encoders escape it as `\n` within strings.
2. A trailing `\r` before `\n` is stripped and is not part of the frame. The bridge
   therefore accepts CRLF and LF output from any host.
3. Bytes after an oversize line's overflow are discarded up to and including the
   next `\n`, so one bad line can never desynchronise the stream.
4. Invalid UTF-8 in a line is treated as an oversize/invalid frame: discarded, and
   the receiver reports `E_PROTOCOL` if it can recover an `id` from the prefix.
5. No binary passthrough exists in v1. Firmware hooks `esp_log_set_vprintf` so that
   ESP-IDF logging becomes `log` messages (overview D9); a raw log byte on the link
   would break framing and is a firmware bug.

### 1.2 Framing limits and overflow behaviour

| Condition | Receiver | Observable result |
|---|---|---|
| RX line > 4096 bytes | device | line discarded; if `id` recoverable, `command.result` `ok:false` with `E_PROTOCOL`; else `event{kind:"protocol.error"}` whose `dropped_bytes` is the line's real length |
| RX line is not valid JSON | device | same as above; `message` is `json at byte N`, naming the parse offset |
| RX envelope has `v` != 1 | device | `command.result` `ok:false` with `E_PROTOCOL` |
| RX type unknown to device | device | `command.result` `ok:false` with `E_PROTOCOL`, `detail.direction` = `bridge_to_device` |
| TX serialisation would exceed 16384 bytes | device | `agent.final` (and only that type) truncates `text`, sets `truncated:true` and `full_bytes` |
| Bridge receives > 16384 bytes | bridge | line discarded, `E_PROTOCOL` shown in Logs screen |

`serial.max_line_bytes` is the user-visible cap and defaults to 4096. Values above
4096 are clamped to 4096 at config load, because the device RX buffer is fixed by
the protocol `[ASSUMPTION]`.

Truncation is only permitted on `agent.final.text` and `agent.thinking.text`.
Every other message type MUST
fit in 16384 bytes by construction; `templates.*` and `config.get` results are sized
by the flash files they read and are validated against the cap before send, failing
with `E_STORAGE` if they do not fit.

## 2. Envelope

Every frame, both directions, is a JSON object with these members:

| Field | Type | Required | Meaning |
|---|---|---|---|
| `v` | integer | yes | Protocol version. Exactly `1` in v1. |
| `type` | string | yes | Message type from the frozen lists in §3. |
| `id` | string | yes | Frame identity, unique per sender per connection. |
| `ts` | integer | yes | Sender's Unix seconds, or `0` when the clock is unsynced. |
| `reply_to` | string | no | `id` of the frame being answered. Present on all replies. |

Rules:

- `id` is 1–32 characters from `[A-Za-z0-9._-]`. The bridge uses `b-<counter>`; the
  device uses `d-<counter>`. Counters are per boot and never reused.
- `ts` is informational. The device clock is only trustworthy when
  `hello_ack.time_synced` is `true`; a bridge MUST NOT use `ts` for ordering.
  Ordering is guaranteed by the byte stream. A device with `ts:0` is pre-NTP.
- Unknown members MUST be ignored by both sides (forward compatibility).
- Unknown `type` values MUST be rejected, not ignored, because a request whose
  semantics are unknown cannot be answered correctly.

### 2.1 Allowed directions

| Type | bridge → device | device → bridge |
|---|---|---|
| `hello` | required on connect | — |
| `hello_ack` | — | reply to `hello` |
| `prompt` | request | — |
| `cancel` | request | — |
| `command` | request | — |
| `secret.set` | request (shorthand) | — |
| `ping` | request | — |
| `pong` | — | reply |
| `ack` | optional receipt | — |
| `ask.reply` | reply to `agent.ask` | — |
| `status` | — | unsolicited periodic |
| `log` | — | unsolicited |
| `agent.start` | — | unsolicited, correlated |
| `agent.tool` | — | unsolicited |
| `agent.tool_result` | — | unsolicited |
| `agent.ask` | — | unsolicited, awaits reply |
| `agent.thinking` | — | unsolicited |
| `agent.final` | — | terminal |
| `agent.error` | — | terminal or rejection |
| `task.fired` | — | unsolicited |
| `gpio.edge` | — | unsolicited |
| `mqtt.message` | — | unsolicited |
| `event` | — | unsolicited |
| `command.result` | — | reply |

Sending a type in the wrong direction is `E_PROTOCOL`.

## 3. Message catalog

Field tables list message-specific members only; `v`, `type`, `id`, `ts` and
`reply_to` are governed by §2. All examples are complete, valid frames.

### 3.1 `hello` (bridge → device)

Opens the link. The bridge sends exactly one `hello` per port open, then waits.

| Field | Type | Required | Meaning |
|---|---|---|---|
| `client` | string | yes | Client name, `musteval-tui`. |
| `client_version` | string | yes | Bridge package version. |
| `protocol` | integer | yes | Highest protocol the bridge speaks. `1`. |
| `token` | string | when `link_token` is provisioned | Shared link token; 1..64 chars. Omitted entirely when no token is provisioned. |

If the device has `link_token` provisioned in NVS (`nvs:link_token`), `token` is
REQUIRED; it MUST be omitted otherwise. A mismatch, or a missing token when one is
provisioned, produces no `hello_ack`: the device sends `event` with
`kind:"link.rejected"` and `data:{"reason":"auth"}`, then closes the port. The bridge
shows an error and does not retry automatically. The token crosses the USB link in
cleartext, so it stops a process that opens the port naively and stops nothing
against a hostile host that already holds the user's privileges.

The example omits `token` because no `link_token` is provisioned.

```json
{"v":1,"type":"hello","id":"b-1","ts":1730563200,"client":"musteval-tui","client_version":"1.0.0","protocol":1}
```

Reply: `hello_ack`. If no `hello_ack` arrives within 5 s the bridge closes the port
and retries (`05-bridge.md` §4.1).

### 3.2 `hello_ack` (device → bridge)

| Field | Type | Required | Meaning |
|---|---|---|---|
| `device` | string | yes | `device.name` from `config.json`. |
| `fw_version` | string | yes | Firmware semantic version. |
| `protocol` | integer | yes | Negotiated protocol version. |
| `boot_id` | string | yes | Hex id of this boot, stable until reset. |
| `time_synced` | boolean | yes | Whether SNTP has completed. |
| `limits` | object | yes | `{"rx_max":4096,"tx_max":16384}`. |
| `capabilities` | object | yes | `tools` (every tool the model can call right now), `mcp` (namespaced tool names), `dangerous_tools`, `streaming` (`false`). |

```json
{"v":1,"type":"hello_ack","id":"d-1","ts":1730563201,"reply_to":"b-1","device":"xiao-s3-01","fw_version":"1.0.0","protocol":1,"boot_id":"9f2c1a7e","time_synced":true,"limits":{"rx_max":4096,"tx_max":16384},"capabilities":{"tools":["gpio.read","gpio.write","adc.read","i2c.scan","i2c.read","i2c.write","time.now","fs.list","fs.read","fs.write","fs.delete","http.get","skill.read","task.list","task.set","event.emit","todo","geo.locate","mqtt.list","mqtt.publish","memory.get","memory.set","memory.list","memory.delete","sys.diagnostics","net.ping","qr.make","ask","weather_now","web_search"],"mcp":["mcp.home.home_status"],"dangerous_tools":false,"streaming":false}}
```

A rejected `hello` produces no `hello_ack`; the device sends `event` with
`kind:"link.rejected"` and closes the port. A `hello_ack` whose `protocol` differs from the bridge's is fatal for the session:
the bridge shows a version mismatch banner and refuses to send `prompt`.

`capabilities.streaming` is always `false` in v1 (overview D8).

`capabilities.tools` is the set the model can call **at this moment**, not a
compile-time constant. It is built from the 28 built-ins
(`00-overview.md` §7) plus the declarative tools loaded from `/tools/*.json` and the
MCP tools discovered at run start, then subtracted by two runtime conditions: the name
is in `tools.disabled` (`03-config.md` §Full schema), or it is one of
`i2c.scan`/`i2c.read`/`i2c.write` and `tools.i2c_sda`/`tools.i2c_scl` are `null`.
`weather_now` and `web_search` therefore **do** appear, which is the only way a host
can discover them — no other frame carries a file list (`05-bridge.md` §7).
A gate such as `tools.allow_dangerous: false` does not remove a tool from this list;
the tool is offered and refuses the call with `E_TOOL`, so the model can explain the
refusal. `geo.locate` is a different case: the seed `config.json` names it in
`tools.disabled`, so a fresh device does not offer it at all, and enabling it with
`geo.enabled: false` makes it offered but refusing with `E_CONFIG`
(`06-security.md` §6). The list changes only on `reload`, never mid-run, so a run's
tool array stays stable across rounds. §4.29 `tools.list` reports the same predicate
with descriptions, including the names this list omits.

### 3.3 `prompt` (bridge → device)

| Field | Type | Required | Meaning |
|---|---|---|---|
| `text` | string | yes | User input, UTF-8. Capped by `agent.max_input_bytes`. |

```json
{"v":1,"type":"prompt","id":"b-2","ts":1730563210,"text":"What time is it on the device?"}
```

A prompt has no template field: templates are a scheduled-task action
(`03-config.md` §tasks, `action.kind: "template"`), rendered by the scheduler before
the run is submitted, so the loop only ever receives finished text.

Reply: `agent.start` with `reply_to` equal to this `id`. Rejection: `agent.error`
with `reply_to` equal to this `id` and one of `E_BUSY`, `E_CONFIG`, `E_PROTOCOL`
and `E_SAFE_MODE` (§4.11; the loop needs the network, which safe mode does not
start). `E_PROTOCOL` covers a frame with no `text` — §4 makes a missing required
argument malformed — and a `text` longer than `agent.max_input_bytes`; both are
refused before the run starts and neither is a tool failure.

Queueing is device-side, depth 2 (overview §1.2). A third concurrent `prompt` is
rejected with `E_BUSY`; it is never silently dropped.

### 3.4 `cancel` (bridge → device)

| Field | Type | Required | Meaning |
|---|---|---|---|
| `run_id` | string | no | Run to cancel. Omitted or `"*"` means the current run. |
| `reason` | string | no | `user` (default), `shutdown`, `timeout`. |

```json
{"v":1,"type":"cancel","id":"b-3","ts":1730563300,"run_id":"r-7","reason":"user"}
```

`cancel` has no dedicated acknowledgement type. The terminal outcome of the run is
`agent.error` with `code:"E_CANCELLED"` and the run's `run_id`. Cancelling when
nothing is in flight emits `event{kind:"cancel.noop"}`.

A run is cancellable at any point, including while it is inside a provider request:
the device aborts the in-flight HTTP exchange rather than waiting out the provider's
`llm.providers[].timeout_ms` (default 120000), so the `E_CANCELLED` frame arrives in
seconds rather than minutes. Cancellation is not a failure and is never retried.

### 3.5 `command` (bridge → device)

| Field | Type | Required | Meaning |
|---|---|---|---|
| `name` | string | yes | One of the thirty-seven names in §4. |
| `args` | object | no | Command arguments; defaults to `{}`. |

```json
{"v":1,"type":"command","id":"b-4","ts":1730563220,"name":"tasks.list","args":{}}
```

Reply: exactly one `command.result` carrying the same `name` and `reply_to`.

### 3.6 `secret.set` (bridge → device)

Top-level shorthand for the `secret.set` command. Both forms MUST be accepted and
MUST be behaviourally identical; the bridge uses the shorthand because the key and
value are the entire payload `[ASSUMPTION]`.

| Field | Type | Required | Meaning |
|---|---|---|---|
| `key` | string | yes | NVS key in namespace `secrets`: `[A-Za-z0-9_]`, 1–15 chars. |
| `value` | string | yes | Secret material. Never logged, never echoed. |

An empty `value` is rejected with `E_CONFIG`, naming the empty value in `detail`,
and is never treated as deletion.

```json
{"v":1,"type":"secret.set","id":"b-5","ts":1730563400,"key":"llm_key","value":"sk-EXAMPLE-NOT-A-REAL-KEY"}
```

Reply: `command.result` with `name:"secret.set"` and `result:{key, stored, length}`.
The `value` never appears device-to-bridge, in `log`, or in `config.get`.

### 3.7 `ping` / `pong`

```json
{"v":1,"type":"ping","id":"b-6","ts":1730563500}
```

```json
{"v":1,"type":"pong","id":"d-2","ts":1730563500,"reply_to":"b-6"}
```

The device answers every `ping` within 1 s even while an agent run is in flight; the
link task is separate from the agent task. A device that cannot answer within 5 s is
considered wedged and the bridge reconnects. `ping` is answered only while the link is
handshake-complete: in `LINK_WAIT` it is refused with `E_PROTOCOL` like any other
type (§6), so a rebooting device cannot answer a heartbeat.

### 3.8 `ack` (bridge → device)

| Field | Type | Required | Meaning |
|---|---|---|---|
| `ack_of` | string | yes | `id` of an unsolicited device frame the user has seen. |

```json
{"v":1,"type":"ack","id":"b-7","ts":1730570401,"ack_of":"d-12"}
```

`ack` is advisory: it lets the device drop a retained frame (used for `task.fired`
and `agent.final` when the bridge is slow). Unknown `ack_of` values are ignored.

### 3.9 `status` (device → bridge)

Sent unsolicited every 30 s when idle, immediately after handshake, and as the
`result` of the `status` command. The object below is the single canonical status
shape; the `status` message body is that object inline, and
`command.result.result` is the same object.

`llm.provider`, `llm.model` and `llm.thinking` report what the device is
*configured* to call, so they are named from boot and survive a `config.set`.
`llm.available` is a statement about the last call instead and stays `false`
until one succeeds: the two answer different questions and neither derives from
the other.

| Field | Type | Meaning |
|---|---|---|
| `wifi.state` | string | `connected`, `connecting`, `failed`, `off` |
| `wifi.ssid` | string or null | Active SSID |
| `wifi.rssi` | integer or null | dBm |
| `wifi.ip` | string or null | IPv4 |
| `wifi.failovers` | integer | Networks tried since boot |
| `time.synced` | boolean | SNTP complete |
| `time.unix` | integer | Effective clock |
| `time.tz` | string | `ntp.timezone` |
| `llm.provider` | string or null | Configured provider id, `llm.providers[0].id`; `null` when none resolved |
| `llm.model` | string or null | Configured model, `llm.providers[0].model`; `null` when none resolved |
| `llm.thinking` | string or null | `llm.providers[0].extra_body.reasoning_effort`; `null` when the entry sets none |
| `llm.available` | boolean | Last call succeeded |
| `llm.last_error` | string or null | Last provider error text |
| `mcp[]` | array | `{id, enabled, state}` where state is `connected`, `idle`, `error` |
| `agent.busy` | boolean | A run is in flight |
| `agent.run_id` | string or null | Current run |
| `agent.queue_depth` | integer | 0–2 |
| `agent.max_queue` | integer | 2 |
| `mqtt[]` | array | `{id, connected}` per configured broker |
| `geo` | object or null | `{lat, lon, accuracy_m, age_s}`; `null` until a fix is cached |
| `storage.userfs.used_bytes` | integer | Bytes used in `userfs` |
| `storage.userfs.total_bytes` | integer | `userfs` partition size |
| `storage.wsfs.used_bytes` | integer | Bytes used in `wsfs` (the agent sandbox) |
| `storage.wsfs.total_bytes` | integer | `wsfs` partition size |
| `storage.workspace_quota_bytes` | integer | Constant quota enforced on `/workspace/` |
| `llm.calls_hour` | integer | LLM calls charged in the current UTC hour |
| `llm.calls_day` | integer | LLM calls charged in the current day |
| `llm.limit_hour` | integer or null | `llm.max_calls_per_hour`; `null` when the limit is disabled |
| `llm.limit_day` | integer or null | `llm.max_calls_per_day`; `null` when the limit is disabled |
| `mem.heap_free` | integer | Internal heap bytes |
| `mem.psram_free` | integer | PSRAM bytes |
| `sys.safe_mode` | boolean | Safe mode is active (`02-firmware.md` §3.2) |
| `sys.boot_failures` | integer | Consecutive failed boots recorded by the boot guard |
| `sys.tool_calls` | integer | Built-in and declarative tool calls since boot |
| `sys.tool_failures` | integer | Of those, the ones returning `ok:false` |
| `uptime_s` | integer | Seconds since boot |
| `boot_id` | string | Matches `hello_ack.boot_id` |

```json
{"v":1,"type":"status","id":"d-3","ts":1730563600,"wifi":{"state":"connected","ssid":"home-2g","rssi":-58,"ip":"192.168.1.42","failovers":0},"time":{"synced":true,"unix":1730563600,"tz":"UTC"},"llm":{"provider":"openai","model":"gpt-4o-mini","thinking":"medium","available":true,"last_error":null,"calls_hour":7,"calls_day":41,"limit_hour":100,"limit_day":1000},"mcp":[{"id":"home","enabled":true,"state":"connected"}],"agent":{"busy":false,"run_id":null,"queue_depth":0,"max_queue":2},"mqtt":[{"id":"home","connected":true},{"id":"lab","connected":false}],"geo":{"lat":52.3676,"lon":4.9041,"accuracy_m":65,"age_s":42},"storage":{"userfs":{"used_bytes":18432,"total_bytes":3932160},"wsfs":{"used_bytes":0,"total_bytes":1048576},"workspace_quota_bytes":65536},"mem":{"heap_free":182344,"psram_free":8123456},"sys":{"safe_mode":false,"boot_failures":0,"tool_calls":12,"tool_failures":1},"uptime_s":812,"boot_id":"9f2c1a7e"}
```

### 3.10 `log` (device → bridge)

| Field | Type | Required | Meaning |
|---|---|---|---|
| `level` | string | yes | `error`, `warn`, `info`, `debug`, `verbose` |
| `tag` | string | yes | Firmware module name, e.g. `llm`, `net`, `sched` |
| `msg` | string | yes | Rendered log line, UTF-8 |
| `t_ms` | integer | yes | Milliseconds since boot |

```json
{"v":1,"type":"log","id":"d-4","ts":1730563700,"level":"warn","tag":"llm","msg":"provider openai timed out after 30000 ms; falling back to openrouter","t_ms":812340}
```

Log lines are filtered device-side by `device.log_level`. Secrets never appear:
the device redacts any NVS value from log output before framing.

### 3.11 `agent.start` (device → bridge)

| Field | Type | Required | Meaning |
|---|---|---|---|
| `run_id` | string | yes | Run identity used by every subsequent event |
| `trigger` | string | yes | Frozen trigger enum value (`manual` for prompts) |
| `source` | string | yes | `prompt`, `task`, `template` |
| `provider` | string | yes | Provider id in use |
| `model` | string | yes | Model in use |
| `input_bytes` | integer | yes | Size of the assembled user input |
| `queue_depth` | integer | yes | Runs still queued behind this one |

```json
{"v":1,"type":"agent.start","id":"d-5","ts":1730563211,"reply_to":"b-2","run_id":"r-7","trigger":"manual","source":"prompt","provider":"openai","model":"gpt-4o-mini","input_bytes":37,"queue_depth":0}
```

This is the only "the run has begun" signal (overview D8): the bridge starts its
spinner here and stops it on `agent.final` or `agent.error`.

### 3.12 `agent.tool` (device → bridge)

| Field | Type | Required | Meaning |
|---|---|---|---|
| `run_id` | string | yes | Owning run |
| `round` | integer | yes | Tool round, 1-based, capped by `llm.max_tool_rounds` |
| `call_id` | string | yes | Provider tool-call id, echoed in the result |
| `tool` | string | yes | Tool name from the frozen surface |
| `args` | object | yes | Arguments as sent by the model |

```json
{"v":1,"type":"agent.tool","id":"d-6","ts":1730563213,"run_id":"r-7","round":1,"call_id":"call_a1","tool":"time.now","args":{}}
```

### 3.13 `agent.tool_result` (device → bridge)

| Field | Type | Required | Meaning |
|---|---|---|---|
| `run_id` | string | yes | Owning run |
| `round` | integer | yes | Same round as the call |
| `call_id` | string | yes | Matching call |
| `tool` | string | yes | Tool name |
| `ok` | boolean | yes | Success flag |
| `result` | any | when `ok` | Tool output, JSON-serialisable |
| `error` | object | when not `ok` | `{code, message}` |
| `duration_ms` | integer | yes | Execution time |

```json
{"v":1,"type":"agent.tool_result","id":"d-7","ts":1730563213,"run_id":"r-7","round":1,"call_id":"call_a1","tool":"time.now","ok":true,"result":{"unix":1730563213,"iso":"2026-11-02T12:00:13Z"},"duration_ms":2}
```

```json
{"v":1,"type":"agent.tool_result","id":"d-8","ts":1730563214,"run_id":"r-7","round":1,"call_id":"call_a2","tool":"fs.write","ok":false,"error":{"code":"E_TOOL","message":"fs.write refused: tools.allow_dangerous is false"},"duration_ms":1}
```

Refused tools surface as `ok:false` with `E_TOOL`; they never abort the run. The
model sees the refusal text and may choose another tool.

The same `ok:false` / `E_TOOL` shape carries two engine-level failures that are not
the tool's fault: a call whose `arguments` the provider cut off at its output limit,
and a result too large to render into its 4096-byte slot. Both are reported to the
model as a tool error naming the cause, and the run continues — the alternative, an
assistant turn referencing a `tool_call_id` that never receives a result, is a
request every provider rejects.

### 3.14 `agent.final` (device → bridge)

| Field | Type | Required | Meaning |
|---|---|---|---|
| `run_id` | string | yes | Finished run |
| `text` | string | yes | Assistant answer, plain text |
| `usage` | object | yes | `{prompt_tokens, completion_tokens, total_tokens}` |
| `rounds` | integer | yes | Tool rounds used |
| `provider` | string | yes | Provider that produced the answer |
| `model` | string | yes | Model name |
| `duration_ms` | integer | yes | Wall time of the run |
| `truncated` | boolean | yes | `true` when `text` is not the whole answer: it was shortened to fit 16384 bytes, or the provider stopped at `max_output_tokens` (`finish_reason: "length"`), in which case `text` is a prefix of what the model was writing. `full_bytes` is absent for the second case, which has no longer version to report |
| `todo_open` | boolean | yes | `true` when the close-out check failed at budget end: a task was still `pending`, `in_progress` or `blocked`, or the run took two or more tool rounds without ever opening a list. `false` otherwise |
| `full_bytes` | integer | when `truncated` and the 16384-byte cap caused it | Pre-truncation text length |

The agent loop refuses to finalize while the close-out check fails: it appends a
synthetic system message and takes another LLM round, repeating until the check
passes or `llm.max_tool_rounds` is spent. It fails when a task was left open, or when
a run of two or more tool rounds never opened a list at all. `todo_open:true`
therefore means the model still had open work, or never tracked any, when that
budget ended. The flag is advisory — it never becomes `agent.error` and does not
change `E_TOOL`. Tasks are closed with the `done` and `drop` operations of the
[todo tool](tools/todo.md).

```json
{"v":1,"type":"agent.final","id":"d-9","ts":1730563216,"run_id":"r-7","reply_to":"b-2","text":"The device clock reads 2026-11-02T12:00:13Z.","usage":{"prompt_tokens":812,"completion_tokens":34,"total_tokens":846},"rounds":1,"provider":"openai","model":"gpt-4o-mini","duration_ms":2840,"truncated":false,"todo_open":false}
```

### 3.15 `agent.error` (device → bridge)

| Field | Type | Required | Meaning |
|---|---|---|---|
| `code` | string | yes | Any code from §5 |
| `message` | string | yes | Human-readable, English, no secret material |
| `run_id` | string | when a run existed | Owning run |
| `retryable` | boolean | yes | Whether an identical retry may succeed |
| `detail` | object | no | Structured context, e.g. `{queue_depth, max_queue}` |

```json
{"v":1,"type":"agent.error","id":"d-10","ts":1730563217,"reply_to":"b-18","code":"E_BUSY","message":"agent run r-7 in flight; queue full (2), prompt rejected","retryable":true,"detail":{"queue_depth":2,"max_queue":2}}
```

This frame rejects a `prompt` (id `b-18`, not shown); it carries no `run_id` because
the run was never accepted. Contrast with a failed live run, which carries both
`run_id` and the `reply_to` of the request that started it.

`agent.error` is terminal for a run. Exactly one of `agent.final` or `agent.error`
is emitted per accepted run.

`message` for `E_LLM_UNAVAILABLE` is the provider's own rejection, not a summary:
`ollama-cloud: http 400: {"error":{"message":"model ... not found"}}` (`02-firmware.md`
§llm). The bridge prints it verbatim. A provider's 400 does not say which member of the
request it disliked, and the body is the only place that does — so a bridge that
replaced the sentence with a friendlier one would be discarding the one diagnostic that
distinguishes a wrong model name from a wrong tool array.

### 3.16 `task.fired` (device → bridge)

| Field | Type | Required | Meaning |
|---|---|---|---|
| `task_id` | string | yes | Task id from `/tasks.json` |
| `description` | string | yes | Task description, verbatim from `/tasks.json` |
| `trigger` | object | yes | The frozen trigger object that fired |
| `fire_count` | integer | yes | Times fired since the counter was set |
| `run_id` | string or null | yes | Run started by the task; `null` if the task is disabled or the run was skipped |

```json
{"v":1,"type":"task.fired","id":"d-11","ts":1730570400,"task_id":"morning","description":"Morning briefing","trigger":{"type":"schedule","kind":"every","interval_s":86400},"fire_count":4,"run_id":"r-8"}
```

A task that fires starts an agent run, so `agent.start` follows with the same
`run_id`. The bridge MAY `ack` this frame.

### 3.17 `gpio.edge` (device → bridge)

| Field | Type | Required | Meaning |
|---|---|---|---|
| `pin` | integer | yes | GPIO number, an input pin. The status LED is GPIO21 and never reported here |
| `level` | integer | yes | `0` or `1` after the edge |
| `edge` | string | yes | `rising` or `falling` |
| `mode` | string | yes | `input`, `input_pullup`, `input_pulldown` |

```json
{"v":1,"type":"gpio.edge","id":"d-12","ts":1730570500,"pin":3,"level":0,"edge":"falling","mode":"input_pullup"}
```

### 3.18 `mqtt.message` (device → bridge)

Unsolicited. Emitted for every inbound message on a subscribed topic, whether or
not a task matched. It may arrive while an agent run is in flight; the bridge MUST
NOT treat it as a reply, and `reply_to` is absent.

| Field | Type | Required | Meaning |
|---|---|---|---|
| `server_id` | string | yes | `mqtt.servers[].id` that received it |
| `topic` | string | yes | Full topic, as received |
| `payload` | string | yes | UTF-8 payload, capped at 1024 bytes |
| `truncated` | boolean | yes | `true` if the payload exceeded the cap |
| `qos` | integer | yes | `0` or `1` |
| `retain` | boolean | yes | Retained-flag from the broker |
| `received_ts` | integer | yes | Unix seconds; equals `ts` when the clock is synced |

```json
{"v":1,"type":"mqtt.message","id":"d-13","ts":1730570600,"server_id":"home","topic":"garage/door/state","payload":"open","truncated":false,"qos":1,"retain":true,"received_ts":1730570600}
```

Payloads are raw broker bytes. They are **not** escaped for terminal control
characters; the bridge sanitises them before rendering (`05-bridge.md` §5.5).

### 3.19 `event` (device → bridge)

Generic unsolicited notification with a stable `kind` and free-form `data`.

| `kind` | Emitted when | `data` |
|---|---|---|
| `boot` | firmware ready | `{fw_version, boot_id}` |
| `wifi.connected` | network up | `{ssid, rssi, attempt}` |
| `wifi.disconnected` | network lost | `{ssid, reason}` |
| `ntp.synced` | clock disciplined | `{unix, offset_ms}` |
| `serial.connected` | handshake completed | `{client, client_version}` |
| `serial.disconnected` | bridge gone | `{after_s}` |
| `config.reloaded` | `reload` command | `{scopes}` |
| `mcp.connected` | MCP session up | `{server_id}` |
| `mcp.error` | MCP failure | `{server_id, message}` |
| `cancel.noop` | nothing to cancel | `{reason}` |
| `protocol.error` | unrecoverable frame | `{code, message, dropped_bytes}` |
| `queue.full` | run rejected | `{queue_depth}` |
| `link.rejected` | `hello` failed token check | `{reason}` |
| `agent.event` | `event.emit` tool called | `{type, data, task_hits}` |

`event.emit` both feeds the scheduler and produces `agent.event`; the frame is
emitted even when zero tasks matched (`task_hits:0`).

```json
{"v":1,"type":"event","id":"d-13","ts":1730570600,"kind":"wifi.connected","data":{"ssid":"home-2g","rssi":-57,"attempt":1}}
```

Adding a new `kind` is a compatible change: bridges MUST render unknown kinds as a
generic notification line and MUST NOT error.

### 3.20 `command.result` (device → bridge)

| Field | Type | Required | Meaning |
|---|---|---|---|
| `name` | string | yes | Echo of `command.name` |
| `ok` | boolean | yes | Success flag |
| `result` | any | when `ok` | Command-specific result (§4) |
| `error` | object | when not `ok` | `{code, message, detail?}` |
| `duration_ms` | integer | yes | Handler time |

```json
{"v":1,"type":"command.result","id":"d-14","ts":1730563220,"reply_to":"b-4","name":"tasks.list","ok":true,"result":{"tasks":[{"id":"morning","description":"Morning briefing","enabled":true,"trigger":{"type":"schedule"},"repeat":{"mode":"forever"},"fired_count":3,"next_fire_at":1730570400}]},"duration_ms":6}
```

```json
{"v":1,"type":"command.result","id":"d-15","ts":1730563221,"reply_to":"b-4","name":"template.get","ok":false,"error":{"code":"E_STORAGE","message":"template not found: missing.md"},"duration_ms":3}
```

### 3.21 `agent.thinking` (device → bridge)

| Field | Type | Required | Meaning |
|---|---|---|---|
| `run_id` | string | yes | Owning run |
| `round` | integer | yes | 1-based loop round that produced it |
| `text` | string | yes | The model's reasoning trace, plain text |
| `truncated` | boolean | yes | `true` when `text` was shortened to fit its 2048-byte bound |
| `full_bytes` | integer | when `truncated` | Pre-truncation length |

```json
{"v":1,"type":"agent.thinking","id":"d-6","ts":1730563219,"run_id":"r-7","round":1,"text":"The clock tool returns Unix seconds; I need ISO 8601, so convert before answering.","truncated":false}
```

A model that reasons before answering separates the trace from the answer: Ollama
returns `message.thinking` beside `message.content`, OpenAI-compatible deployments
return `reasoning_content` or `reasoning`. That text is the model's working, not its
answer, so it never travels in `agent.final.text` — doing so would present private
notes as the reply, and `AGENT_TEXT_MAX` is already the whole frame budget. It arrives
on this frame instead, ahead of the round's `agent.final` or `agent.tool`.

`text` is bounded at 2048 bytes. The bound is not arbitrary: JSON escaping costs at
worst six bytes per source byte (`\u00XX`), so this is the longest trace whose frame
always fits `LINK_TX_MAX` and can never be refused. A longer trace is cut at a UTF-8
character boundary and reported through `truncated` and `full_bytes`, the same
contract as `agent.final.text` (§1.2). A reply with no reasoning emits no frame at
all — an empty frame would be indistinguishable from a model that thinks nothing.

The frame is advisory. It is never terminal, the bridge may discard it, and a run
whose trace is dropped is still a correct run.

### 3.22 `agent.ask` (device → bridge)

The `ask` tool's request to the human. The device sends it and **blocks the agent
task** until `ask.reply` arrives, `cancel` arrives, or `agent.ask_timeout_s` elapses.

| Field | Type | Required | Meaning |
|---|---|---|---|
| `run_id` | string | yes | Owning run |
| `round` | integer | yes | Tool round, 1-based |
| `call_id` | string | yes | Provider tool-call id, echoed in `agent.tool_result` |
| `ask_id` | string | yes | Correlates the reply; unique per run |
| `question` | string | yes | What to ask, plain text, 1..`TOOLS_ASK_QUESTION_MAX` bytes |
| `options` | array of string | no | Preselected answers, 0..8 entries; absent or empty means free text |
| `timeout_s` | integer | yes | Seconds the device will wait, `AGENT_ASK_TIMEOUT_MIN`..`AGENT_ASK_TIMEOUT_MAX` (10..600) |

```json
{"v":1,"type":"agent.ask","id":"d-9","ts":1730563220,"run_id":"r-7","round":1,"call_id":"call_a3","ask_id":"q-1","question":"Which branch should the reboot land on?","options":["main","release"],"timeout_s":120}
```

`ask` is the one tool whose answer cannot come from the device: it exists to put a
question to the person at the bridge. The device therefore cannot finish the call
synchronously, which is why this is a request/response pair rather than a single
`agent.tool_result`. The answer travels back as `ask.reply` (§3.23) and the call then
completes with the ordinary `agent.tool_result`.

The wait has three endings and every one of them produces an `agent.tool_result`, so
a model never waits on a result that will not arrive: an answer, a dismissal (§3.23,
`ok:false` `E_CANCELLED`), or `agent.ask_timeout_s` elapsing (`03-config.md` §Full
schema, default 120, `ok:false` `E_TIMEOUT`). `cancel` (§3.5) ends the wait early
with `ok:false` `E_CANCELLED` and the run then stops. A bridge that does not implement
this frame simply never replies and the model reads the timeout — an older bridge
remains correct, only less useful. A device that cannot put the frame on the link at
all does not wait out the timeout: the call fails at once with `ok:false` `E_TOOL`,
because a question the bridge never saw cannot be answered.

### 3.23 `ask.reply` (bridge → device)

The human's answer to `agent.ask`.

| Field | Type | Required | Meaning |
|---|---|---|---|
| `ask_id` | string | yes | `ask_id` from the request being answered |
| `answer` | string | no | The chosen option or typed text, 0..`TOOLS_ASK_ANSWER_MAX` bytes |
| `cancelled` | boolean | no | `true` means the human dismissed the question; the call fails `E_CANCELLED` |

```json
{"v":1,"type":"ask.reply","id":"b-8","ts":1730563230,"ask_id":"q-1","answer":"release"}
```

```json
{"v":1,"type":"ask.reply","id":"b-9","ts":1730563234,"ask_id":"q-1","cancelled":true}
```

Exactly one of `answer` and `cancelled:true` is meaningful: an empty `answer` with
`cancelled` absent is a valid free-text answer (the human pressed Enter on nothing),
which is why the two are separate fields rather than an empty string standing for a
cancel. An `ask_id` the device is not waiting on is ignored, the same rule `ack` uses,
because a reply that lost a race with the timeout is late, not malformed.

## 4. Command catalog

All thirty-seven names, their arguments and their `result` shapes. Unknown names are
`E_PROTOCOL`. Missing required arguments are `E_PROTOCOL`. Invalid values are
`E_CONFIG`. All commands are refused with `E_BUSY` only where the table says so;
reads are never refused.

| `name` | Args | `result` | Errors | Busy-safe |
|---|---|---|---|---|
| `status` | `{}` | status object (§3.9) | `E_INTERNAL` | yes |
| `reload` | `{}` | `{reloaded:[...], warnings:[{scope,message}]}` | `E_CONFIG`, `E_STORAGE` | yes |
| `reboot` | `{delay_ms?}` | `{rebooting:true, grace_ms}` | `E_BUSY` if a run is in flight | no |
| `tasks.list` | `{}` | `{tasks:[{id,description,enabled,trigger,repeat,fired_count,next_fire_at?}]}` | `E_STORAGE`, `E_CONFIG` | yes |
| `tasks.run` | `{id}` | `{task_id, run_id}` | `E_CONFIG` (unknown id), `E_BUSY` | no |
| `tasks.set` | `{task}` | `{id, created, count}` | `E_CONFIG` (schema violation or 16-entry cap), `E_STORAGE` | yes |
| `tasks.delete` | `{id}` | `{id, deleted, count}` | `E_CONFIG` (unknown id), `E_STORAGE` | yes |
| `config.get` | `{path?}` | `{config}` or `{path, value}` | `E_CONFIG` (bad path) | yes |
| `config.set` | `{path, value}` | `{path, applied, requires_reboot}` | `E_CONFIG`, `E_STORAGE` | yes |
| `secret.set` | `{key, value}` | `{key, stored, length}` | `E_CONFIG`, `E_STORAGE` | yes |
| `secret.delete` | `{key}` | `{key, deleted, unset}` | `E_CONFIG` (a key a config `_ref` still names), `E_STORAGE` | yes |
| `secret.list` | `{}` | `{keys:[{key, length}]}` | `E_STORAGE` | yes |
| `templates.list` | `{}` | `{"templates":["brief.md","daily.md"]}` | `E_STORAGE` | yes |
| `template.get` | `{name}` | `{name, bytes, text}` | `E_STORAGE` (missing), `E_PROTOCOL` (bad name) | yes |
| `geo.locate` | `{}` | `{lat, lon, accuracy_m, provider, age_s}` | `E_GEO`, `E_CONFIG` (geo disabled) | yes |
| `mqtt.publish` | `{server_id, topic, payload, qos?, retain?}` | `{published}` | `E_MQTT` (unknown server/topic, disconnected) | yes |
| `mqtt.status` | `{}` | `[{id, connected, subscriptions}]` | `E_CONFIG` (`mqtt.servers[]` missing or malformed) | yes |
| `fs.put` | `{path, data, offset?, final?, encoding?}` | `{path, bytes, created, requires_reboot}` | `E_CONFIG` (bad path, bad extension, or a built-in target), `E_STORAGE` (quota or entry cap), `E_PROTOCOL` (oversize, bad base64, or out-of-sequence chunk) | yes |
| `sandbox.list` | `{path?}` | `{path, entries:[{name,dir,bytes}]}` | `E_CONFIG` (path outside `/workspace/`), `E_STORAGE` (missing directory) | yes |
| `sandbox.read` | `{path}` | `{path, bytes, text, truncated}` | `E_CONFIG` (path outside `/workspace/`), `E_STORAGE` (missing file) | yes |
| `sandbox.delete` | `{path, recursive?}` | `{path, deleted, entries}` | `E_CONFIG` (path outside `/workspace/`, or a non-empty directory without `recursive`), `E_STORAGE` (missing), `E_BUSY` (recursive while a run is in flight) | yes |
| `sandbox.write` | `{path, data, offset?, final?, encoding?}` | `{path, bytes, created}` | `E_CONFIG` (path outside `/workspace/`), `E_STORAGE` (quota or entry cap), `E_PROTOCOL` (oversize, bad base64, or out-of-sequence chunk) | yes |
| `sandbox.mkdir` | `{path}` | `{path, created}` | `E_CONFIG` (path outside `/workspace/`, or a parent that is not a directory), `E_STORAGE` (quota or entry cap) | yes |
| `sandbox.move` | `{from, to}` | `{from, to, moved}` | `E_CONFIG` (either path outside `/workspace/`, or `to` exists), `E_STORAGE` (missing source, or a cross-mount move) | yes |
| `tools.list` | `{}` | `{tools:[{name,description,offered}]}` | `E_INTERNAL` | yes |
| `sys.reset_counter` | `{}` | `{reset, previous, safe_mode}` | `E_INTERNAL` | yes |
| `wifi.scan` | `{}` | `{networks:[{ssid,rssi,auth}], truncated}` | `E_WIFI` (radio unavailable), `E_BUSY` (run in flight) | no |
| `wifi.status` | `{}` | wifi object (§3.9) | `E_INTERNAL` | yes |
| `wifi.connect` | `{}` | wifi object (§3.9) | `E_WIFI` (no configured network joined), `E_BUSY` (run in flight or a connect already in flight), `E_INTERNAL` (connect task not started) | no |
| `wifi.disconnect` | `{}` | wifi object (§3.9), `state: "off"` | `E_WIFI` (radio did not leave), `E_BUSY` (run in flight or a connect already in flight) | yes |
| `wifi.reconnect` | `{}` | wifi object (§3.9) | `E_WIFI` (no configured network joined), `E_BUSY` (run in flight or a connect already in flight), `E_INTERNAL` (connect task not started) | no |
| `todo.apply` | `{op, task?, phase?, items?, list?, reason?}` | `{phases:[{name, tasks:[{content,status,blocker?}]}]}` | `E_TOOL` (schema violation, `no task matches "<target>"`, or a bound breach), `E_INTERNAL` | yes |
| `net.ping` | `{target}` | `{target, host, sent, received, loss_pct, rtt_min_ms, rtt_avg_ms, rtt_max_ms}` | `E_CONFIG` (unknown target, no provider, no ntp server, no config), `E_WIFI` (link down), `E_BUSY` (a ping already in flight), `E_INTERNAL` (ping session could not start) | yes |
| `history.clear` | `{}` | `{cleared, messages}` | `E_BUSY` (a run is in flight) | no |
| `context.budget` | `{}` | `{budget, used, free, messages, blocks:{system_prompt, skills, tools, user, assistant, thinking, tool_calls, tool_output}, counts:{skills, tools, user, assistant, thinking, tool_calls, tool_output}}` | `E_INTERNAL` (the prompt, tool array or history is not allocated) | yes |
| `context.block` | `{block}` | `{block, bytes, text, truncated}` | `E_CONFIG` (unknown block), `E_PROTOCOL` (missing or non-string `block`) | yes |
| `context.compact` | `{keep?}` | `{summarised, kept, before_bytes, after_bytes, summary}` | `E_BUSY` (a run is in flight), `E_LLM_UNAVAILABLE` (every provider failed), `E_LLM_RATE` (the budget is exhausted), `E_CONFIG` (bad `keep`), `E_TOOL` (the model answered nothing usable) | no |


### 4.1 `status`

```json
{"v":1,"type":"command","id":"b-8","ts":1730563222,"name":"status","args":{}}
```

```json
{"v":1,"type":"command.result","id":"d-16","ts":1730563222,"reply_to":"b-8","name":"status","ok":true,"result":{"wifi":{"state":"connected","ssid":"home-2g","rssi":-58,"ip":"192.168.1.42","failovers":0},"time":{"synced":true,"unix":1730563222,"tz":"UTC"},"llm":{"provider":"openai","model":"gpt-4o-mini","thinking":"medium","available":true,"last_error":null,"calls_hour":7,"calls_day":41,"limit_hour":100,"limit_day":1000},"mcp":[],"agent":{"busy":true,"run_id":"r-7","queue_depth":0,"max_queue":2},"mqtt":[{"id":"home","connected":true},{"id":"lab","connected":false}],"geo":{"lat":52.3676,"lon":4.9041,"accuracy_m":65,"age_s":42},"storage":{"userfs":{"used_bytes":18432,"total_bytes":3932160},"wsfs":{"used_bytes":0,"total_bytes":1048576},"workspace_quota_bytes":65536},"mem":{"heap_free":181004,"psram_free":8123456},"sys":{"safe_mode":false,"boot_failures":0,"tool_calls":12,"tool_failures":1},"uptime_s":834,"boot_id":"9f2c1a7e"},"duration_ms":9}
```

### 4.2 `reload`

Re-reads `/config.json`, `/tasks.json`, `/prompts/*.md`, `/skills/*/SKILL.md` and
`/tools/*.json` from flash without rebooting, and re-runs the service start-up that
follows a boot when it can clear `boot_failures` — so `wifi.*` and `ntp.timezone` are
re-applied, not merely re-read. `serial.*` still takes effect at the next boot and is
reported in `warnings`.

Because the handler reruns `net_connect` before it replies, the reply can arrive after
one `wifi.connect_timeout_ms` per configured `wifi.networks[]` entry, plus a clock sync.
A caller MUST size its timeout for that rather than for a command that answers at once;
this is the one command whose reply is bounded by the network.

```json
{"v":1,"type":"command","id":"b-9","ts":1730571200,"name":"reload","args":{}}
```

```json
{"v":1,"type":"command.result","id":"d-17","ts":1730571203,"reply_to":"b-9","name":"reload","ok":true,"result":{"reloaded":["config","tasks","skills","tools"],"warnings":[{"scope":"tasks","message":"task nightly disabled: gpio trigger pin not configured"}]},"duration_ms":214}
```

### 4.3 `reboot`

Requires an idle agent. The device sends `command.result` first, then schedules the
reset after `grace_ms` so the frame leaves the CDC buffer.

```json
{"v":1,"type":"command","id":"b-10","ts":1730571300,"name":"reboot","args":{"delay_ms":250}}
```

```json
{"v":1,"type":"command.result","id":"d-18","ts":1730571300,"reply_to":"b-10","name":"reboot","ok":true,"result":{"rebooting":true,"grace_ms":250},"duration_ms":2}
```

### 4.4 `tasks.list`

`next_fire_at` is present only for enabled `schedule` triggers with a known clock.

```json
{"v":1,"type":"command","id":"b-11","ts":1730571400,"name":"tasks.list","args":{}}
```


### 4.5 `tasks.run`

Starts the task immediately, regardless of its trigger, and returns before the run
completes. The run streams `agent.start`, `agent.tool*`, then `agent.final` or
`agent.error` with the returned `run_id`.

```json
{"v":1,"type":"command","id":"b-12","ts":1730571500,"name":"tasks.run","args":{"id":"morning"}}
```

```json
{"v":1,"type":"command.result","id":"d-20","ts":1730571500,"reply_to":"b-12","name":"tasks.run","ok":true,"result":{"task_id":"morning","run_id":"r-9"},"duration_ms":5}
```

### 4.6 `tasks.set`

Creates or replaces one task and writes `/tasks.json`. `args.task` obeys the schema in
`docs/03-config.md` §tasks; `args.task.id` selects the entry, so an existing id is
replaced wholesale and a new id appends. Replacement is total, not a field patch:
`enabled` omitted means `true`, so `tasks.set` without `enabled` re-enables a
disabled task. Use `"enabled": false` to keep it off. The write is the same atomic
temp-file-plus-rename path as the `task.set` tool, under the same mutex, and is
refused during `reload`.

The command is the host's authoring path and is not gated by
`tools.allow_dangerous`; that gate constrains the model, not the person at the
terminal. Nor is it capped by `tools.task_max`, which is the agent's ceiling: a host
write is bounded only by the schema's 16-entry array limit, so raising
`tools.task_max` for the model does not silently raise it for the user, and lowering
it does not lock the user out of their own file.

```json
{"v":1,"type":"command","id":"b-13","ts":1730571600,"name":"tasks.set","args":{"task":{"id":"morning","enabled":true,"description":"Morning briefing","trigger":{"type":"schedule","kind":"every","interval_s":86400},"action":{"kind":"prompt","prompt":"Brief me."},"repeat":{"mode":"forever","count":0}}}}
```

```json
{"v":1,"type":"command.result","id":"d-21","ts":1730571600,"reply_to":"b-13","name":"tasks.set","ok":true,"result":{"id":"morning","created":false,"count":3},"duration_ms":9}
```

`created` is `true` when the id was absent. `count` is the task total after the
write.

### 4.7 `tasks.delete`

Removes one task by id and rewrites `/tasks.json`. This is the only way to remove a
task; it has no tool equivalent, so the model cannot do it (`06-security.md` §6.3).
Deleting an unknown id is `E_CONFIG` and leaves the file untouched. Runtime state
for the id is dropped from NVS namespace `runtime` in the same operation, so
re-adding the id starts from `fired_count: 0`.

```json
{"v":1,"type":"command","id":"b-14","ts":1730571650,"name":"tasks.delete","args":{"id":"nightly"}}
```

```json
{"v":1,"type":"command.result","id":"d-22","ts":1730571650,"reply_to":"b-14","name":"tasks.delete","ok":true,"result":{"id":"nightly","deleted":true,"count":2},"duration_ms":7}
```

### 4.8 `config.get`

With no `path`, returns the whole effective config with every `secret_ref` still a
reference string. With a `path`, returns a dotted path resolved against the frozen
key tree of `00-overview.md` §4. Array members use numeric indexes.

```json
{"v":1,"type":"command","id":"b-13","ts":1730571600,"name":"config.get","args":{"path":"llm.providers.0.model"}}
```

### 4.9 `config.set`

Validates, writes `/config.json`, and applies what can be applied live. `false` for
`requires_reboot` means the new value is active immediately. Setting a path to a
`secret_ref` whose NVS key is missing fails with `E_CONFIG`; the old value is kept
(no partial write).

**A set creates a missing object parent; it never creates a missing array or array
index.** `{"path":"ntp.timezone","value":"CET-1CEST,M3.5.0,M10.5.0/3"}` succeeds on a
device with no `ntp` object at all, creating that object and the one key in it. This
is what makes `/onboard`'s timezone write possible on a device configured before
`ntp` existed (`05-bridge.md` §7.1). The array rule is the opposite — a path whose
parent chain includes an index at or past the array's length is `E_CONFIG` — because
the value that would fill it is not known: `wifi.networks.3.ssid` on a one-entry
list says nothing about entries 1 and 2, and `03-config.md` requires each to be
complete. A whole-array set (`{"path":"wifi.networks","value":[...]}`) replaces the
array and is the way to add one.

`applied` is `true` only when the running firmware took the value. A set to
`llm.*` re-reads the provider chain before replying (`02-firmware.md` §Request body),
so the reply reflects the chain the next prompt will use rather than the document
that was just written; if that re-read fails, `applied` is `false` and
`requires_reboot` is `true`.

`requires_reboot` is `true` when the key is not applied by the running firmware until
the next boot *unless* a `reload` intervenes — `wifi.*`, `serial.*` and `ntp.servers`
— and `false` otherwise. `ntp.timezone` is `false`: `clock_init` applies it, and
`reload` re-runs `clock_init`. `true` is therefore not a demand to reboot: `reload`
re-applies `wifi.*` and `ntp.servers` by rerunning the service start-up (§4.2), and
`serial.*` is the only family that genuinely needs a reboot. Say `reload`, not
`reboot`, when a caller asks what to do next.

```json
{"v":1,"type":"command","id":"b-14","ts":1730571700,"name":"config.set","args":{"path":"device.log_level","value":"debug"}}
```

```json
{"v":1,"type":"command.result","id":"d-22","ts":1730571701,"reply_to":"b-14","name":"config.set","ok":true,"result":{"path":"device.log_level","applied":true,"requires_reboot":false},"duration_ms":38}
```

### 4.10 `secret.set`

Writes NVS namespace `secrets`. Key rules: `[A-Za-z0-9_]`, 1–15 characters. The
value is stored verbatim and never returned. `length` is the byte length, which is
enough for the bridge to confirm the paste and useless to an attacker without the
device.

```json
{"v":1,"type":"command","id":"b-15","ts":1730571800,"name":"secret.set","args":{"key":"llm_key","value":"sk-EXAMPLE-NOT-A-REAL-KEY"}}
```

```json
{"v":1,"type":"command.result","id":"d-23","ts":1730571801,"reply_to":"b-15","name":"secret.set","ok":true,"result":{"key":"llm_key","stored":true,"length":24},"duration_ms":11}
```

To erase a key rather than overwrite it, see §4.31.

### 4.11 `templates.list`

Lists `/prompts/*.md`, excluding `system.md`. Frontmatter metadata is not returned
by this command; `template.get` returns the body.

```json
{"v":1,"type":"command","id":"b-16","ts":1730571900,"name":"templates.list","args":{}}
```

```json
{"v":1,"type":"command.result","id":"d-24","ts":1730571900,"reply_to":"b-16","name":"templates.list","ok":true,"result":{"templates":["brief.md","daily.md"]},"duration_ms":5}
```

### 4.12 `template.get`

`name` MUST match `[A-Za-z0-9._-]+\.md` and MUST NOT contain `/`. Anything else is
`E_PROTOCOL`.

```json
{"v":1,"type":"command","id":"b-17","ts":1730572000,"name":"template.get","args":{"name":"brief.md"}}
```

```json
{"v":1,"type":"command.result","id":"d-25","ts":1730572000,"reply_to":"b-17","name":"template.get","ok":true,"result":{"name":"brief.md","bytes":24,"text":"Summarise /data today."},"duration_ms":4}
```

### 4.13 `geo.locate`

Forces a geolocation lookup via the `geo.providers[]` fallback chain. Returns a
cached fix if one is younger than `geo.cache_ttl_s`.

```json
{"v":1,"type":"command","id":"b-18","ts":1730572000,"name":"geo.locate","args":{}}
```

```json
{"v":1,"type":"command.result","id":"d-26","ts":1730572000,"reply_to":"b-18","name":"geo.locate","ok":true,"result":{"lat":52.3676,"lon":4.9041,"accuracy_m":65,"provider":"home_wifi","age_s":42,"city":"Amsterdam","region":"North Holland","region_code":"NH","country":"Netherlands","country_code":"NL","country_code_iso3":"NLD","country_capital":"Amsterdam","country_tld":".nl","continent_code":"EU","in_eu":true,"postal":"1012","country_calling_code":"+31","timezone":"Europe/Amsterdam","utc_offset":"+01:00","currency":"EUR","currency_name":"Euro","languages":"nl-NL,fy-NL"},"duration_ms":120}
```

`lat`, `lon`, `accuracy_m`, `provider` and `age_s` are always present. Every member
after them is the place the provider reported, and each is **absent** when that
provider did not report it — never `""` and never `null`, because an empty city reads
as "there is no city" and a `null` is a hole the bridge would have to special-case.
The `ip` provider configured in `03-config.md` §geo does not send `currency`,
`currency_name` or `languages` at all, so a frame from it simply lacks those three.

| Field | Type | Meaning |
|---|---|---|
| `city` | string | City or locality |
| `region` | string | Administrative division name |
| `region_code` | string | Administrative division code |
| `country` | string | Country **name**, not its code |
| `country_code` | string | ISO 3166-1 alpha-2 |
| `country_code_iso3` | string | ISO 3166-1 alpha-3 |
| `country_capital` | string | Capital city |
| `country_tld` | string | Country top-level domain |
| `continent_code` | string | Continent code, e.g. `EU` |
| `in_eu` | boolean | Country is an EU member |
| `postal` | string | Postal or ZIP code |
| `country_calling_code` | string | Normalized to a leading `+`, e.g. `+33` |
| `timezone` | string | IANA zone, e.g. `Europe/Paris` |
| `utc_offset` | string | Normalized `+HH:MM`, the offset **in effect** for this fix, DST included |
| `currency` | string | ISO 4217 code |
| `currency_name` | string | Currency name |
| `languages` | string | Comma-separated language tags, as the provider sent them |

Two providers answer in different shapes and neither is under our control, so the
device normalizes before it emits: a provider that reports the country code under
`country` and the name under `country_name` yields the same frame as one that reports
the name under `country`. `country_calling_code` gains the `+` a provider may omit and
`utc_offset` is `+HH:MM` whichever of `+0100`, `+01:00` or `Z` arrived. A field whose
value cannot be brought into that form is dropped rather than passed through, so the
reader never sees `+1:00`.

Disabled `geo.enabled` returns `E_CONFIG`; provider chain failure returns `E_GEO`.

### 4.14 `mqtt.publish`

Publishes a message to a specified broker and topic. Both `server_id` and `topic`
MUST already exist in the configured `mqtt.servers[]` list; otherwise returns
`E_MQTT` (not `E_CONFIG`, as this validates broker state).

```json
{"v":1,"type":"command","id":"b-19","ts":1730572100,"name":"mqtt.publish","args":{"server_id":"home","topic":"sensors/temp","payload":"{\"t\":21.5}","qos":1}}
```

```json
{"v":1,"type":"command.result","id":"d-27","ts":1730572100,"reply_to":"b-19","name":"mqtt.publish","ok":true,"result":{"published":true},"duration_ms":45}
```

Broker unreachable or PUBACK failure returns `E_MQTT`.

### 4.15 `mqtt.status`

Lists the connection state and subscription count for all configured MQTT brokers.

```json
{"v":1,"type":"command","id":"b-20","ts":1730572200,"name":"mqtt.status","args":{}}
```

```json
{"v":1,"type":"command.result","id":"d-28","ts":1730572200,"reply_to":"b-20","name":"mqtt.status","ok":true,"result":[{"id":"home","connected":true,"subscriptions":["sensors/temp","sensors/rh"]},{"id":"lab","connected":false,"subscriptions":["lab/telemetry"]}],"duration_ms":12}
```

Only returns `E_CONFIG` if `mqtt.servers[]` is completely missing or malformed.
Individual broker disconnection is reported as `connected:false`.

### 4.16 `fs.put`

Writes one file into `userfs` (`/fs`), the only way user content reaches the device
without a reflash. It exists so the bridge can import skills, prompts and
declarative tool definitions. It is **host-only**: no tool wraps it, so the model
cannot call it. Built-in content ships in the `userfs` image built at flash time;
this command adds or replaces user-imported files next to it.

A skill is a directory holding `SKILL.md` ([agentskills.io](https://agentskills.io/specification)),
so the only legal skill path is `/skills/<name>/SKILL.md` and the importer creates
that `<name>` directory itself. There is no `sandbox.mkdir` for `/skills/`: that
command is confined to `/workspace/`, and a skill that needed one could never be
imported at all.

Files are written in chunks because the RX line cap is 4 KiB and a skill may be
8 KiB. Each frame carries one chunk; the bridge splits, the device assembles.

```json
{"v":1,"type":"command","id":"b-21","ts":1730572300,"name":"fs.put","args":{"path":"/skills/led-control/SKILL.md","data":"LS0tCm5hbWU6IGxlZC1jb250cm9sCmRlc2NyaXB0aW9uOiBkCi0tLQo=","encoding":"base64","offset":0,"final":true}}
```

```json
{"v":1,"type":"command.result","id":"d-29","ts":1730572300,"reply_to":"b-21","name":"fs.put","ok":true,"result":{"path":"/skills/led-control/SKILL.md","bytes":41,"created":true,"requires_reboot":false},"duration_ms":48}
```

| Arg | Type | Required | Notes |
|---|---|---|---|
| `path` | string | yes | Absolute, under one of `/config.json`, `/tasks.json`, `/prompts/`, `/tools/*.json`, or `/skills/<name>/SKILL.md`. The importer creates the one directory above a skill file; nothing else is a legal skill path |
| `data` | string | yes | One chunk. Raw bytes must not exceed 2048, so a base64 chunk encodes to at most 2732 and the whole line stays under the 4 KiB cap |
| `encoding` | string | no | `base64` or `utf8`; default `utf8` |
| `offset` | int | no | Byte offset this chunk starts at; default `0`. A chunk whose offset is not the current staged size is `E_PROTOCOL` |
| `final` | bool | no | `true` on the last chunk; default `false`. Only `final:true` commits |

Staging: offset `0` truncates the target to `<path>.new` and starts a new
transfer. Each later chunk is appended after checking its offset matches the staged
length. On `final:true` the staged file is flushed and renamed over the target, so a
failed or abandoned transfer leaves the previous file intact and never exposes a
partial file. A transfer left unfinished for longer than the `secret.set` idle
timeout is discarded on the next `fs.put` to the same path.

`/config.json` writes are **not** applied to the running configuration until
`reload`; the command returns `requires_reboot: true` when the changed file is
`/config.json`.

An imported file is held to exactly the caps its directory already carries
(`03-config.md` §Storage limits): 8 KiB per skill, 4 KiB per prompt, 2 KiB per
declarative tool, and 16 entries per directory. `E_STORAGE` is returned before the
final chunk commits when the assembled file or the resulting entry count would
exceed either. Imports are not an exception carve-out and get no larger budget than
a baked-in file.

Built-in and imported files share one directory, so a name collision has to be
decided rather than left to whichever write ran last. **A baked-in file wins.** An
import that targets a path already shipped in the `userfs` image is refused with
`E_CONFIG`, the `error.detail` field naming the built-in it collided with; the bridge
offers to save it under a different name instead. This keeps the shipped
`config.json`, the two declarative tools and the built-in skills and prompts
impossible to shadow or corrupt through
`fs.put`, which is the same reasoning that keeps `config.json` out of the tool
surface. Deleting a built-in is likewise not expressible: `fs.put` writes, it does
not remove, and no command deletes from `userfs`.

To change a built-in anyway, edit it in the image and reflash; `fs.put` is for
adding content, not for overriding what shipped.

Errors: `E_CONFIG` for a path outside the allowlist or a disallowed extension,
`E_STORAGE` when the assembled file would exceed the per-file or partition limit,
`E_PROTOCOL` for an out-of-sequence offset, a chunk over 2048 raw bytes, malformed
base64, or `final:true` on a path with no staged transfer. `E_BUSY` never applies:
command dispatch is single-threaded (`link_task` via `link_reader_feed`), so one
transfer is in flight at a time by construction, and two interleaved transfers to
one path still fail the offset check rather than corrupting the file.

### 4.17 `sandbox.list`

Lists one directory of the agent sandbox, `/workspace/`, which is the `wsfs`
partition. This is the browse half of the file manager in `05-bridge.md` §5.8. It
is **host-only** like `fs.put`: no tool wraps it, so the model cannot widen its own
reach with it, and `fs.list` remains the model's only listing tool.

`path` is absolute and defaults to `/workspace/`. It MUST resolve inside
`/workspace/` by the same canonicalisation `docs/06-security.md` §6.1 defines for
`fs.*`, and a path that resolves elsewhere is `E_CONFIG`, never a silent fallback
to the root.

```json
{"v":1,"type":"command","id":"b-31","ts":1730572400,"name":"sandbox.list","args":{"path":"/workspace/"}}
```

```json
{"v":1,"type":"command.result","id":"d-41","ts":1730572400,"reply_to":"b-31","name":"sandbox.list","ok":true,"result":{"path":"/workspace/","entries":[{"name":"notes.md","dir":false,"bytes":412},{"name":"runs","dir":true,"bytes":0}]},"duration_ms":9}
```

| Arg | Type | Required | Notes |
|---|---|---|---|
| `path` | string | no | Absolute, resolved under `/workspace/`; default `/workspace/` |

Entries are sorted by `dir` first, then `name`, both ascending, and are not
recursive. `bytes` is the file length, and `0` for a directory. A directory
holding more entries than the listing cap is `E_STORAGE` rather than a truncated
list, because a browser that silently hides files is worse than one that says the
directory is too large.

### 4.18 `sandbox.read`

Returns one file from the sandbox as UTF-8 text for viewing and editing.

```json
{"v":1,"type":"command","id":"b-32","ts":1730572410,"name":"sandbox.read","args":{"path":"/workspace/notes.md"}}
```

```json
{"v":1,"type":"command.result","id":"d-42","ts":1730572410,"reply_to":"b-32","name":"sandbox.read","ok":true,"result":{"path":"/workspace/notes.md","bytes":412,"text":"# Notes\n","truncated":false},"duration_ms":6}
```

| Arg | Type | Required | Notes |
|---|---|---|---|
| `path` | string | yes | Absolute file path under `/workspace/` |

`bytes` is the **whole file length**, not the number of bytes returned: it stays
the file's true size when `truncated` is `true`, so the bridge can report what it
did not fetch.

The read cap is fixed at 8192 raw bytes, chosen so ordinary UTF-8 text leaves the
whole `command.result` inside the 16384-byte TX limit (§1) once the envelope and
JSON escaping are added. A file above the cap returns its first 8192 bytes with
`truncated:true`; it MUST NOT be continued in a second frame. `truncated:true` is
what the bridge renders as a banner, and it refuses to open the file for editing,
so a partial file is never saved back (`05-bridge.md` §5.8).

Truncation alone cannot guarantee a fitting frame: pathological content (dense
control characters, each escaping to six bytes) can blow 16384 even at 8192 raw
bytes. There the device answers `E_STORAGE` naming the cause instead of emitting a
frame that does not fit — a dropped frame would leave the bridge waiting on a reply
that never arrives. A file that is not valid UTF-8 is likewise `E_STORAGE`, so the
bridge never shows mojibake, and so is a path that names nothing: the distinction is
between a bad request (`E_PROTOCOL`, `E_CONFIG`) and a filesystem that refused, which
keeps the bridge from suggesting the user fix arguments that were already valid.

### 4.19 `sandbox.delete`

Deletes one sandbox file, or one **empty** directory.

```json
{"v":1,"type":"command","id":"b-33","ts":1730572420,"name":"sandbox.delete","args":{"path":"/workspace/notes.md"}}
```

```json
{"v":1,"type":"command.result","id":"d-43","ts":1730572420,"reply_to":"b-33","name":"sandbox.delete","ok":true,"result":{"path":"/workspace/notes.md","deleted":true,"entries":0},"duration_ms":11}
```

A recursive delete of a populated directory:

```json
{"v":1,"type":"command","id":"b-35","ts":1730572440,"name":"sandbox.delete","args":{"path":"/workspace/runs","recursive":true}}
```

```json
{"v":1,"type":"command.result","id":"d-45","ts":1730572440,"reply_to":"b-35","name":"sandbox.delete","ok":true,"result":{"path":"/workspace/runs","deleted":true,"entries":3},"duration_ms":47}
```

| Arg | Type | Required | Notes |
|---|---|---|---|
| `path` | string | yes | Absolute path under `/workspace/` |
| `recursive` | bool | no | `true` removes a populated directory and everything under it; default `false` |

A directory that still holds entries and no `recursive:true` is `E_CONFIG` with
`detail` naming the path and `entries` its immediate child count, so a caller can
say what it is about to take before it takes it. `recursive` defaults to `false`
because the destructive form must be asked for: a mis-keyed confirmation cannot
take a subtree by accident. With `recursive:true` the subtree is removed post-order,
and the response reports how many entries went, so a caller can tell an empty
directory from a full one.

A path that names nothing is `E_STORAGE`, not a success: reporting `deleted:true`
for a file that was never there would hide a typo. `tools.allow_dangerous` does not
gate this command: it is host-only, and the gate exists to stop the model, which
cannot reach it.

### 4.20 `sandbox.write`

Replaces one sandbox file, or creates it. The chunking, staging and commit rules
are exactly `fs.put` §4.16's, and the only differences are the target mount and
that no extension allowlist applies.

```json
{"v":1,"type":"command","id":"b-34","ts":1730572430,"name":"sandbox.write","args":{"path":"/workspace/notes.md","data":"IyBOb3Rlcwo=","encoding":"base64","offset":0,"final":true}}
```

```json
{"v":1,"type":"command.result","id":"d-44","ts":1730572430,"reply_to":"b-34","name":"sandbox.write","ok":true,"result":{"path":"/workspace/notes.md","bytes":9,"created":false},"duration_ms":22}
```

| Arg | Type | Required | Notes |
|---|---|---|---|
| `path` | string | yes | Absolute file path under `/workspace/` |
| `data` | string | yes | One chunk, at most 2048 raw bytes |
| `encoding` | string | no | `base64` or `utf8`; default `utf8` |
| `offset` | int | no | Byte offset; default `0`. A mismatch is `E_PROTOCOL` |
| `final` | bool | no | `true` commits the staged file; default `false` |

A write that would exceed the workspace quota is `E_STORAGE` and leaves the
previous file intact, because the staged file is renamed only on `final:true`.

### 4.21 `sandbox.mkdir`

Creates one directory. A parent that does not exist is `E_CONFIG` with `detail`:
mkdir does not create intermediates, because a typo in the middle of a path would
otherwise silently build a tree the user did not ask for.

```json
{"v":1,"type":"command","id":"b-36","ts":1730572450,"name":"sandbox.mkdir","args":{"path":"/workspace/runs/2026-11-05"}}
```

```json
{"v":1,"type":"command.result","id":"d-46","ts":1730572450,"reply_to":"b-36","name":"sandbox.mkdir","ok":true,"result":{"path":"/workspace/runs/2026-11-05","created":true},"duration_ms":8}
```

`created:false` means the directory already existed and nothing changed. The
workspace quota and the 64-entry cap apply as they do for `sandbox.write`.

### 4.22 `sandbox.move`

Renames or relocates a file or directory. This is one command rather than two
because the device implements it with one `rename`; a separate copy-and-unlink
would double the flash writes and could leave both halves on a failed second step.

```json
{"v":1,"type":"command","id":"b-37","ts":1730572460,"name":"sandbox.move","args":{"from":"/workspace/notes.md","to":"/workspace/archive/notes.md"}}
```

```json
{"v":1,"type":"command.result","id":"d-47","ts":1730572460,"reply_to":"b-37","name":"sandbox.move","ok":true,"result":{"from":"/workspace/notes.md","to":"/workspace/archive/notes.md","moved":true},"duration_ms":14}
```

Both paths are canonicalised by the rule in §4.19, so `to` is refused if it leaves
`/workspace/`. An existing `to` is `E_CONFIG` and is never overwritten: a rename is
not a write, and silently replacing the target is how a mistaken destination
destroys a file. Moving a directory carries its subtree, since the rename is the
filesystem's, not a walk. `/workspace` itself cannot be moved or overwritten.

### 4.23 `sys.reset_counter`

Clears the boot-guard counter, `sys.boot_failures` (`02-firmware.md` §3.2). It
touches that counter and nothing else: it does not reload config, restart the
scheduler, or leave safe mode by itself. Safe mode is decided at boot from the
counter, so the effect is visible on the next boot; the response reports the state
in force when the call returns.

```json
{"v":1,"type":"command","id":"b-38","ts":1730572470,"name":"sys.reset_counter","args":{}}
```

```json
{"v":1,"type":"command.result","id":"d-48","ts":1730572470,"reply_to":"b-38","name":"sys.reset_counter","ok":true,"result":{"reset":"boot_failures","previous":182,"safe_mode":true},"duration_ms":5}
```

`previous` is the value before the reset, so a caller can confirm it changed what
it meant to change. The counter is written to NVS before the reply, so a device
that reboots immediately after still sees `0`.

### 4.24 `wifi.scan`

Lists the access points the radio can hear, so a bridge can offer them instead of
asking a reader to type an SSID from memory. This is what `/onboard`'s SSID dropdown
is fed by (`05-bridge.md` §7).

```json
{"v":1,"type":"command","id":"b-39","ts":1730572500,"name":"wifi.scan","args":{}}
```

```json
{"v":1,"type":"command.result","id":"d-49","ts":1730572503,"reply_to":"b-39","name":"wifi.scan","ok":true,"result":{"networks":[{"ssid":"HomeLab","rssi":-47,"auth":"wpa2"},{"ssid":"Cafe-FREE","rssi":-71,"auth":"open"},{"ssid":"OldRouter","rssi":-83,"auth":"wep"}],"truncated":false},"duration_ms":2870}
```

`auth` is one of `open`, `wep`, `wpa`, `wpa2`, `wpa3`, `wpa2_enterprise`,
`wpa3_enterprise`, or `unknown`. It is the AP's advertised security, reported so the
reader can tell a protected network from an open one; it is not a promise the device
can join it. The station is configured with `WIFI_AUTH_WPA2_PSK` as its threshold
(`02-firmware.md` §Net), so `wep` and `wpa` entries are listed and will fail to
associate, and `wpa3` entries associate in WPA2-compatible mode when the AP offers
it.

Three rules bound the result:

1. **A network with a hidden SSID is omitted.** An entry with no name cannot be
   selected, and an empty string is not a usable `wifi.networks[].ssid` under
   `03-config.md`'s 1..32 char bound.
2. **Duplicates are collapsed by SSID, keeping the strongest RSSI.** The radio
   reports one record per BSSID, so a router with a 2.4 GHz and a 5 GHz radio appears
   twice with one name. Two rows the reader cannot tell apart is worse than one row
   with the better signal.
3. **The list is capped at 20 entries, strongest first, and `truncated` says whether
   the cap bit.** A reader scanning in a dense block gets the networks they can
   actually reach instead of a 60-row list, and the flag keeps the omission visible.

The scan blocks the dispatch path for up to `wifi.connect_timeout_ms`
(`03-config.md`, default 15 s; observed 2.9 s in the example above), because a
scan's dwell time per channel is fixed by the radio rather than by this call. It is
therefore `no` in the busy-safe column: a `wifi.scan` sent while an agent run is in
flight is refused with `E_BUSY`, since a scan and a connection attempt cannot use
the radio at the same time. A scan does not disturb a live connection's credentials;
the station resumes its configured network afterwards.

`E_WIFI` is returned when the radio cannot be started at all. A scan does not need a
configured network: the station interface is brought up by the scan itself, because
the device `/onboard` is pointed at is exactly the device whose `wifi.networks[]` is
not right yet. (A config with an empty `wifi.networks[]` fails validation at boot
anyway — `03-config.md` requires 1..8 entries — so refusing to scan for that reason
would refuse on the only device that needs it.) The bridge treats `E_WIFI` as
"nothing to scan" and leaves the manual SSID field as the only route, rather than
reporting a device fault.


### 4.25 `net.ping`

Probes one host with ICMP echo from the device and reports the round-trip statistics.
It answers a different question from `ping`/`pong` (§3.7), which measures the link
between the bridge and the device, and from `wifi.scan` (§4.24), which reports the
radio: this one reaches the host the question is actually about.

```json
{"v":1,"type":"command","id":"b-40","ts":1730572530,"name":"net.ping","args":{"target":"router"}}
```

```json
{"v":1,"type":"command.result","id":"d-50","ts":1730572531,"reply_to":"b-40","name":"net.ping","ok":true,"result":{"target":"router","host":"192.168.1.1","sent":4,"received":4,"loss_pct":0,"rtt_min_ms":1,"rtt_avg_ms":2,"rtt_max_ms":3},"duration_ms":812}
```

`target` selects the host, and nothing else:

| `target` | Host |
|---|---|
| `router` | The default gateway the station received over DHCP |
| `llm` | The host of the first provider in `llm.providers[]`; the key is never read |
| `ntp` | The first entry of `ntp.servers[]` |

`host` is the probed name or address, so the reader can see what was measured rather
than trusting that `router` resolved to the gateway they expected. `sent` is always
`NET_PING_COUNT` (4) on a successful result; `received` is how many echo replies
came back, and `loss_pct` is `100 * (sent - received) / sent`. `rtt_min_ms`,
`rtt_avg_ms` and `rtt_max_ms` are the round trips of the replies, in milliseconds.

A 100 % loss is a result, not an error: `received: 0, loss_pct: 100` says the host did
not answer, which is exactly what the reader asked. The command fails only when the
probe could not be attempted: `E_CONFIG` for an unknown `target`, a missing provider,
a missing NTP server or no loaded config; `E_WIFI` when the link is down;
`E_BUSY` when another `net.ping` is already in flight (the command keeps one task
slot and one `s_ping_busy` flag, so a second probe is refused rather than queued);
`E_INTERNAL` when the probe task could not be started.

The four probes are sent `NET_PING_INTERVAL_MS` (200 ms) apart with a
`NET_PING_TIMEOUT_MS` (500 ms) wait each, so the command answers in under 3 s even
when every probe times out, and it runs on its own task so `pong` keeps its 1 s
bound (§3.7).
The same probe backs the model's `net.ping` tool (`tools/net.md`), so the two never disagree about what a reachability answer means.


### 4.26 `wifi.status`, `wifi.connect`, `wifi.disconnect`, `wifi.reconnect`

The station's own state, and the three ways to steer it. `wifi.scan` (§4.24) asks the
radio what it can hear; these ask what it is doing, and change it. All four answer
with the §3.9 wifi object, which is the object `status` carries — so a bridge renders
one shape whether the reading came from a poll or from a command.

```json
{"v":1,"type":"command","id":"b-41","ts":1730572600,"name":"wifi.disconnect","args":{}}
```

```json
{"v":1,"type":"command.result","id":"d-51","ts":1730572601,"reply_to":"b-41","name":"wifi.disconnect","ok":true,"result":{"state":"off","ssid":null,"rssi":null,"ip":null,"failovers":0},"duration_ms":12}
```

| Name | Effect | `state` on success |
|---|---|---|
| `wifi.status` | Reads the state. Touches nothing. | whatever it already was |
| `wifi.connect` | Joins the best visible AP from `wifi.networks[]`, exactly as the boot sequence does | `connected`, or the frame fails |
| `wifi.disconnect` | Leaves the network and stays down | `off` |
| `wifi.reconnect` | Leaves first, then joins: the deliberate-rejoin form of `connect` | `connected`, or the frame fails |

**`wifi.disconnect` is a latch, not a drop.** A link taken down by command is not a
link that dropped, so `02-firmware.md` §4.2's "WiFi Lost" auto-reconnect does not fire
behind it; the station stays `off` until a `wifi.connect` or `wifi.reconnect` clears
the latch. Without that distinction the disconnect event would reconnect within
milliseconds and the command would report a lie. A `reload` that restarts the services
and a reboot both clear it, because both run the boot sequence again.

`wifi.status` and `wifi.disconnect` are answered inline. `wifi.connect` and
`wifi.reconnect` are not: the attempt loop waits up to one `wifi.connect_timeout_ms`
per configured network with a backoff between attempts, so the join runs on its own
task — the same treatment `net.ping` (§4.25) gets, and for the same reason, to keep
§3.7's 1 s `pong` bound. `duration_ms` covers the whole act, including the leave that
`wifi.reconnect` issues first.

The three that steer are refused with `E_BUSY` while an agent run is in flight, because
a run's provider call is on the link a join would re-point. `wifi.status` is not: it
reads the object `status` already reports mid-run and touches no radio state, so a
poll is busy-safe like every other read. `wifi.connect` and `wifi.reconnect` are
additionally refused while another join is already in flight; `wifi.disconnect` is
refused in that case too, since leaving during an attempt would be undone by the
attempt loop's next round.

`E_WIFI` on a join means every configured network refused, which is the same code
§4.2 reports for the same event at boot. The frame still carries the wifi object, so
the caller sees `state: "failed"` and the `failovers` count that says how many were
tried — the error is not the only information in the reply.

### 4.27 `todo.apply`

The run's todo tree, read and steered. `args` is the `todo` tool's own arguments
object, unchanged: this command is the tool's apply path reached over the link, not a
second implementation of it, so `{"op":"done","task":"3"}` means the same thing to
`/todo done 3` and to the model. Operation names, bounds, targeting and the
all-or-nothing rule are owned by `docs/tools/todo.md` and are not restated here.

```json
{"v":1,"type":"command","id":"b-42","ts":1730572610,"name":"todo.apply","args":{"op":"view"}}
```

```json
{"v":1,"type":"command.result","id":"d-52","ts":1730572610,"reply_to":"b-42","name":"todo.apply","ok":true,"result":{"phases":[{"name":"Task 1","tasks":[{"content":"wire jwt","status":"completed"},{"content":"rotate key","status":"in_progress"}]}]},"duration_ms":3}
```

`result` is `docs/tools/todo.md` §Result verbatim: one `phases` entry per phase, one
`tasks` entry per task in it. A `blocked` task carries `blocker`, the reason it stopped.

**The list is device-resident and dies with the boot.** It lives in `agent` RAM, is
cleared by `reload` and by every reboot, and is not written to flash — so `todo.apply`
reads a live run's plan, never a record of a past one. Asking after a reboot returns
an empty `phases`, which is the truth, not a loss.

**A mutation is refused while the list is being changed by someone else**, and that
refusal is not visible as `E_BUSY`: the command and the model share one lock, so a
`/todo` sent mid-run waits for the model's op to finish and then applies. The lock is
what makes a concurrent `start` and `done` land in some order instead of tearing an
8 KiB copy. `todo.apply` is therefore busy-safe in the table above, which is the
`wifi.status` (§4.26) precedent: a read of state that a run also writes, serialized
rather than refused.

`E_TOOL` carries the tool's own refusal text in `message`, because it is the sentence
the model would have been given and the user should read the same one.

### 4.28 `history.clear`

Forgets the conversation the next prompt would carry. The history is device state —
`agent`'s PSRAM buffer, bounded by `llm.max_history_messages` (`02-firmware.md` §4.2)
— so a client cannot clear it by forgetting its own scrollback: the next prompt would
still arrive with every earlier turn attached, and the model would answer a question
about a conversation the reader believes they ended. This is the only command that
writes that buffer from outside a run.

```json
{"v":1,"type":"command","id":"b-43","ts":1730572620,"name":"history.clear","args":{}}
```

```json
{"v":1,"type":"command.result","id":"d-53","ts":1730572620,"reply_to":"b-43","name":"history.clear","ok":true,"result":{"cleared":true,"messages":6},"duration_ms":2}
```

`messages` is how many messages were dropped, so the reader can tell a real clear
from a no-op on an already-empty buffer; both answer `cleared: true`.

**Refused with `E_BUSY` while a run is in flight.** A run appends to and trims the
same buffer between rounds (`02-firmware.md` §4.1), and a tool call whose result was
dropped mid-run is a message the provider refuses, so the clear waits rather than
tearing the conversation the run is paying for. This is the `reboot` rule, not the
`wifi.status` one: the command mutates state a run owns.

The clear does not touch the todo tree, the task list, `/prompts`, `/skills` or the
counters `status` reports. It forgets the conversation and nothing else.

### 4.29 `tools.list`

The tool catalogue: every tool this build carries, with its one-line description and
whether it is currently offered. `/tools` and `/tool list` both render it
(`05-bridge.md` §7.4), which is why it exists as a frame rather than as a bridge-side
table: the descriptions live in the firmware registry (`tools_spec.c`) and the
declarative and MCP descriptions arrive over the network at run start, so no host
copy could stay true.

```json
{"v":1,"type":"command","id":"b-44","ts":1730572626,"name":"tools.list","args":{}}
```

```json
{"v":1,"type":"command.result","id":"d-54","ts":1730572626,"reply_to":"b-44","name":"tools.list","ok":true,"result":{"tools":[{"name":"adc.read","description":"Sample a 12-bit analog voltage on GPIO1, GPIO2 or GPIO4.","offered":true},{"name":"geo.locate","description":"Return the device position from the configured geolocation provider.","offered":false}]},"duration_ms":3}
```

**`offered` is the same predicate `hello_ack.capabilities.tools` uses** (`tools_offered`),
so a row marked `false` is one the model's next request will not carry. A row can be
absent from the offer for two different reasons and this frame does not distinguish
them: the reader turned it off (`tools.disabled`, `03-config.md` §Full schema) or a
subsystem it needs is unconfigured — `i2c.scan`, `i2c.read` and `i2c.write` with no
bus pins, and `geo.locate` with `geo.enabled: false`. Which one it is comes from the
config the client already holds, not from here.

**Every tool is listed, offered or not.** The rows a reader needs most are the ones
the model cannot call, because that is the list they are looking at in order to turn
one back on. A response that carried only the offer would be
`hello_ack.capabilities.tools` with descriptions attached and no way to discover a
disabled name at all.

**A run in flight does not hide a tool.** `offered` is computed from the config and
the loaded sets, not from the run's own snapshot, so a mid-run toggle shows in the
next `tools.list` while the run continues with the array it started with.

### 4.30 `context.budget`

The eight blocks of the next request, measured in bytes against `LLM_BODY_MAX`
(32768), so `/context` (`05-bridge.md` §7.5) can show where the budget went without
a second frame and without the host guessing. The same figure is what
`agent.autocompact_pct` is a percentage of (`03-config.md` §Full schema).

```json
{"v":1,"type":"command","id":"b-45","ts":1730572630,"name":"context.budget","args":{}}
```

```json
{"v":1,"type":"command.result","id":"d-55","ts":1730572630,"reply_to":"b-45","name":"context.budget","ok":true,"result":{"budget":16384,"used":1304,"free":15080,"messages":3,"blocks":{"system_prompt":900,"skills":200,"tools":300,"user":40,"assistant":30,"thinking":0,"tool_calls":20,"tool_output":10},"counts":{"skills":2,"tools":18,"user":2,"assistant":1,"thinking":0,"tool_calls":1,"tool_output":1}},"duration_ms":2}
```

| Block | What is counted |
|---|---|
| `system_prompt` | `agent.system_prompt` as read from `/prompts/system.md`, whole |
| `skills` | the skill index appended to that prompt — a **suffix of `system_prompt`**, not an eighth region of its own |
| `tools` | the tool array spliced into `tools`, after `tools_offered` dropped the disabled ones |
| `user` | every `role:"user"` message in the history |
| `assistant` | `role:"assistant"` messages, their `tool_calls` excluded |
| `thinking` | **always 0** |
| `tool_calls` | the `tool_calls` arrays on assistant turns |
| `tool_output` | every `role:"tool"` message |

**`thinking` is honestly zero.** The model's reasoning trace arrives on
`agent.thinking` (`§3.21`) and is never appended to the history, so it consumes no
part of the request body. A block that reported the trace's length would be a number
that can never be acted on, because nothing about it makes the next request larger.
The field exists so a client can render the row without a special case for "this one
is never measurable", and so a future trace-in-history change has a name to fill in.

**Every number is measured, never estimated.** The prompt, the tool array and the
history are device state, and the whole point of the frame is a number the reader may
act on — "clear the conversation, you are at 90 %" is only honest if `used` is the
count the loop will send. This is why the frame exists rather than the bridge reading
`agent.start.input_bytes`: that field is one round's *input*, not the assembled body.

**`used` includes the history's own syntax**: its `[`, `]` and the commas between
messages. Those bytes ship, so a budget that ignored them would be optimistic exactly
where the margin is thin. `free` is `budget - used`, floored at 0; a device over the
cap reports 0 rather than a negative number.

**`counts` is how many items each block holds**, beside the byte count, because a
reader asking "what is in my context" wants `18 tools` and `2 skills` and a byte
count cannot answer it. `skills` is the number of skills whose index made it into the
prompt, which is the skills the index had room for and not the skills on disk.
`tools` is the length of the array `tools_json` actually built, so `tools.disabled`
entries and the tools an unconfigured subsystem removes are already absent — the
number the model is offered, never the registry size. `user`, `assistant`,
`tool_calls` and `tool_output` count history messages and calls, so
`counts.assistant` and `counts.user` add up with `counts.tool_output` to `messages`
on a history whose tool calls all resolved. `thinking` is 0 for the reason its byte
count is: a trace never enters the history. There is no `counts.system_prompt`: it is
one document, and "1" answers nothing.

**`skills` overlaps `system_prompt`.** The index is appended into the same buffer
(`02-firmware.md` §`skills`), so the two fields are a whole and a part. Adding all eight
blocks would double-count it; a client that wants the non-skill prompt subtracts.

**Busy-safe.** A run in flight appends to the history between rounds, so the numbers
are a snapshot of the moment the frame was built, not a claim about the whole run.
It writes nothing, so it does not take `history.clear`'s `E_BUSY` refusal. The
prompt, tool array and history are rebuilt per run, and `agent_start` builds the first
two once before the loop starts, so the frame answers on a device that has run nothing
yet — a boot-time `/context` reports the persona and the tools, not two zeros. A
`context.budget` after `/clear` reports the shrunken history; one after `/tool disable`
reports the new array only once the next run has rebuilt it.

### 4.31 `secret.delete`

Erases one key from NVS namespace `secrets`. The deliberate counterpart to
`secret.set`: erasure is never a side effect of writing, so a mistyped blank value
cannot remove a working credential (`06-security.md` OQ-5), and a reader who wants a
key gone says so.

```json
{"v":1,"type":"command","id":"b-16","ts":1730571810,"name":"secret.delete","args":{"key":"llm_key"}}
```

```json
{"v":1,"type":"command.result","id":"d-24","ts":1730571811,"reply_to":"b-16","name":"secret.delete","ok":true,"result":{"key":"llm_key","deleted":true,"unset":true},"duration_ms":14}
```

| Field | Means |
|---|---|
| `key` | The key that was asked for, echoed |
| `deleted` | The key existed and is now gone. `false` means it was already unset, which is not an error: the caller's intent holds |
| `unset` | No value is readable under that key now. `true` on both paths above, so a caller need not branch on `deleted` to know the outcome |

**A key a live config reference still names is refused with `E_CONFIG`.** Every
`*_ref` in the loaded document is a promise that its secret resolves, and rule 3
makes an unresolved reference a refusal at `config.set` and a degraded boot at
`cfg_load`. Deleting one behind the document's back turns a working device into one
that cannot accept its own config, so the frame names the reference instead: remove
the provider or network first, then delete the key. The rule is a walk of the loaded
document, not a second key table, so a new `*_ref` anywhere is covered without an
edit here.

**Not a `type`.** `secret.set` is both a command name and a shorthand frame type
(§2.1); erasure has no shorthand, so `secret.delete` is a command name only and the
frame type list is unchanged. A frame of `type: "secret.delete"` is `E_PROTOCOL`, the
same as any other name that is not a type.

### 4.32 `context.block`

The text of one block of the next request, so a reader can see *what* the budget is
being spent on rather than only how much. Where `§4.30` answers "where did the bytes
go", this answers "what are they".

```json
{"v":1,"type":"command","id":"b-46","ts":1730572632,"name":"context.block","args":{"block":"system_prompt"}}
```

```json
{"v":1,"type":"command.result","id":"d-56","ts":1730572633,"reply_to":"b-46","name":"context.block","ok":true,"result":{"block":"system_prompt","bytes":900,"text":"You are Musteval.\n","truncated":false},"duration_ms":4}
```

| Arg | Type | Required | Notes |
|---|---|---|---|
| `block` | string | yes | One of the eight names `blocks` carries in `§4.30` |

| Field | Means |
|---|---|
| `block` | The name asked for, echoed |
| `bytes` | The block's **whole** length, so it stays truthful when `truncated` is `true` |
| `text` | The block's content as UTF-8 text, cut to the cap below |
| `truncated` | `text` is a prefix and the block is longer |

**The cap is 8192 raw bytes**, the same as `sandbox.read` (§4.18) and for the same
reason: ordinary UTF-8 leaves the whole `command.result` inside the 16384-byte TX
limit once the envelope and escaping are added. A block above the cap returns its
first 8192 bytes and MUST NOT be continued in a second frame. Pathological content
that still overflows after escaping is answered with `E_STORAGE` naming the cause,
like the read.

**`system_prompt` includes the skill index.** The index is appended into the same
buffer (`§4.30`), so the whole prompt is what a reader asking for the persona should
get, and `skills` returns the index alone. That is the one pair where the two blocks
overlap, and it is why `§4.30` calls `skills` a suffix rather than an eighth region.

**`tools` is the array's JSON text**, exactly as it ships — the model's own view, not
a description of the registry. `skills` is the index, likewise verbatim, so a reader
can see which skills the prompt had room for.

**`user`, `assistant`, `thinking`, `tool_calls` and `tool_output` return the history's
messages of that kind**, one per line as the JSON text each message already is, in
history order. Returning the array verbatim instead would hand a reader the wrapper
and its commas, which are not a block. `thinking` is always empty for the reason
`§4.30` gives.

**An unknown block is `E_CONFIG`, not an empty answer.** A client that mistypes a
name has a bug, and an empty string would render as a block that is genuinely empty —
the same reading a zero row avoids in `§4.30`.

**Busy-safe**, like `§4.30`: it reads the same buffers and writes none.

### 4.33 `context.compact`

Replaces the conversation with a model-written summary of it. This is the one command
that spends the LLM budget on the conversation rather than on the user's question, and
the one that rewrites the history without discarding it.

```json
{"v":1,"type":"command","id":"b-47","ts":1730572640,"name":"context.compact","args":{"keep":2}}
```

```json
{"v":1,"type":"command.result","id":"d-57","ts":1730572651,"reply_to":"b-47","name":"context.compact","ok":true,"result":{"summarised":14,"kept":2,"before_bytes":12040,"after_bytes":1830,"summary":"## Goal\n..."},"duration_ms":11043}
```

| Arg | Type | Required | Notes |
|---|---|---|---|
| `keep` | int | no | How many of the newest messages to keep verbatim after the summary. Default 0, ceiling 8 |

| Field | Means |
|---|---|
| `summarised` | How many messages the summary replaced |
| `kept` | How many of the newest messages were kept verbatim |
| `before_bytes` | `used` before the compaction, so a caller can show the saving |
| `after_bytes` | `used` after it |
| `summary` | The summary text that now opens the history |

**The summary becomes the first message, as `role:"user"`.** A provider rejects a
history whose first message is `assistant`, and a `system` message would be a second
persona beside the prompt the device already sends. The shape is
`{"role":"user","content":"<summary>\n\nThe conversation above was compacted into
this summary. Continue from it."}`: it is a user turn because it is what the user's
conversation has become, and the trailing sentence is what stops the model reading the
summary as a fresh request and answering it.

**`keep` is applied before summarising, not after.** The messages to keep are the
newest `keep`, and they are excluded from the text sent for summarising, so the model
is never asked to summarise text that will also be present verbatim. The kept
messages follow the summary in history order.

**Refused with `E_BUSY` while a run is in flight**, like `history.clear` (§4.28): the
run appends to and trims the same buffer between rounds, and a history rewritten
under it is one whose tool results no longer answer its calls. The run's own trim is
the mechanism that keeps a long run bounded (`02-firmware.md` §4.2); this is the
operator's.

**The summarisation call is one `llm_query`**, with a fixed system prompt that tells
the model it is summarising rather than continuing, and the serialised conversation
as the user prompt. It carries no tools, so the model cannot act on the conversation
it is reading. A reply that exceeds the output cap is refused with `E_TOOL` rather
than stored: a summary cut mid-sentence is a checkpoint that silently lost its
ending, which is worse than having compacted nothing.

**A failed compaction changes nothing.** The buffer is rewritten only after a usable
summary is in hand, so a provider failure, a budget refusal or an empty answer leaves
the conversation exactly as it was and the error names the cause. This is why the
command is safe to send on a device whose radio is marginal.

**The summarisation call runs on its own task**, so the provider's timeout does not
hold the command loop; that task's stack is internal RAM because the call writes NVS
while the flash cache is off, for the reason `02-firmware.md` §4.3 gives.

**On success the buffer is replaced, not appended.** The old messages are gone: the
summary is the only record of them on the device, so a caller that wants the
transcript must have exported it first. `05-bridge.md` §7.5's `/compact` says so in
chat before it sends.

**The device also compacts without being asked.** When a run ends with the body at
or above `agent.autocompact_pct` percent of `LLM_BODY_MAX`, the firmware makes this
same call with `keep: 0`, between runs rather than inside one, and reports it on its
own `log` line (`02-firmware.md` §Request body). No `command.result` is emitted
for it — nothing asked — so a bridge sees it in the Logs screen and in the next
`context.budget`, not as a reply. `100` disables it.

### 4.34 `secret.list`

Names the keys in NVS namespace `secrets`, never their values. The counterpart to
`secret.set` (§4.10) for a reader who cannot remember which credential it stored
under which name — the same question `memory.list` answers for the `memory`
namespace.

```json
{"v":1,"type":"command","id":"b-48","ts":1730572700,"name":"secret.list","args":{}}
```

```json
{"v":1,"type":"command.result","id":"d-58","ts":1730572701,"reply_to":"b-48","name":"secret.list","ok":true,"result":{"keys":[{"key":"key_ollama_clou","length":57},{"key":"wifi_psk","length":40}]},"duration_ms":9}
```

| Field | Means |
|---|---|
| `keys` | One object per stored key, oldest first. An empty namespace is `[]`, not an error |
| `key` | The key name, which `06-security.md` §7 allows in diagnostics |
| `length` | The value's byte length. Enough to tell two credentials apart, useless to a reader without the device |

**The values never leave the device, and this command does not read them.** It sizes
each value through `store_nvs_get_str` into a buffer it then discards, so the only
thing that crosses the link is the length. A key whose value cannot be read — removed
between the iteration and the read — is skipped rather than reported at a length it
does not have.

**This is the one secret verb that is unambiguously safe for a model**, because a
key name is not a credential: `secret.set` and `secret.delete` both mutate, while
this only reports names. It is still not offered as a built-in tool; the bridge is
the caller (`05-bridge.md` §8).

## 5. Error codes

| Code | Meaning | Retryable | Typical source |
|---|---|---|---|
| `E_CONFIG` | Config invalid, missing key, unresolved `secret_ref` | no (user fixes file) | boot, `reload`, `config.*`, `tasks.*` |
| `E_WIFI` | No network; provider unreachable at the link layer | yes (after backoff) | agent run |
| `E_LLM_UNAVAILABLE` | All providers in the fallback chain failed | yes | agent run |
| `E_LLM_RATE` | A configured LLM call cap (hour or day) is exhausted; no request was sent | yes (after the window rolls over) | `prompt`, agent run |
| `E_TOOL` | Tool refused or failed (missing tool, dangerous tool blocked, host not allowlisted) | no | `agent.tool_result` |
| `E_MCP` | MCP server handshake or call failed | yes | agent run, tool call |
| `E_BUSY` | Agent run active and queue full, or command requires idle | yes (after run ends) | `prompt`, `tasks.run`, `reboot` |
| `E_SAFE_MODE` | Safe mode is active and the request needs the network, the scheduler or the agent loop. `reload` is never refused; it is the exit | no (repair config, then `reload`) | `prompt`, `tasks.run` |
| `E_TIMEOUT` | Operation exceeded its configured timeout | yes | agent run, `config.set` flash write |
| `E_PROTOCOL` | Malformed frame, bad envelope, unknown type, oversize line | no (fix client) | link |
| `E_AUTH` | Provider or MCP rejected credentials | no (rotate secret) | agent run, `mcp.error` |
| `E_MQTT` | Broker config, allowlist or publish failure; the whole `mqtt.publish` failure domain | yes (after reconnect) / no (bad args) | tool call |
| `E_GEO` | Every provider in the geo chain failed | yes | tool call |
| `E_STORAGE` | LittleFS read/write/mount failure | yes (transient) / no (full) | `reload`, `template.*`, `config.set` |
| `E_CANCELLED` | Run cancelled by `cancel` or shutdown | no | agent run |
| `E_INTERNAL` | Unclassified firmware fault | yes | any |

Codes are stable identifiers and MUST NOT be renamed. Human text lives in
`message` and MAY change. A bridge maps unknown codes to `E_INTERNAL` rendering and
shows the raw string.

## 6. Link state machine

```mermaid
stateDiagram-v2
  [*] --> LINK_DOWN
  LINK_DOWN --> LINK_WAIT: host opens CDC
  LINK_WAIT --> LINK_UP: hello / hello_ack
  LINK_WAIT --> LINK_DOWN: 5 s no hello
  LINK_UP --> LINK_UP: prompt / command / events
  LINK_UP --> LINK_WAIT: 90 s silence
  LINK_UP --> LINK_DOWN: host closes CDC
  LINK_WAIT --> LINK_DOWN: host closes CDC
```

| State | Device behaviour |
|---|---|
| `LINK_DOWN` | No host. Agent still runs for scheduled and GPIO triggers; nothing is framed to a dead port. |
| `LINK_WAIT` | CDC open, port configured, awaiting `hello`. All other types are answered with `E_PROTOCOL`. No unsolicited traffic, so a half-open terminal is not spammed. |
| `LINK_UP` | Full duplex. Unsolicited events, `status` heartbeat and logs flow. |

Rules:

- The `serial_connected` trigger fires on the `LINK_WAIT → LINK_UP` transition, so a
  task that reports on connection has a live terminal to report to.
- `serial.disconnected` is emitted on `LINK_UP → LINK_DOWN` and best-effort on the
  90 s silence transition.
- Handshake resets on every new `hello`. A reconnecting bridge re-handshakes; it does
  not resume a prior session id.
- Agent state is independent of link state. `cancel` on a stale `run_id` is
  `E_CANCELLED` if the run is still live, otherwise `event{kind:"cancel.noop"}`.

### 6.1 Run lifecycle

```mermaid
sequenceDiagram
  participant B as Bridge
  participant D as Device
  B->>D: prompt (id b-2)
  D-->>B: agent.start (reply_to b-2, run_id r-7)
  loop tool rounds, max llm.max_tool_rounds
    D-->>B: agent.tool (run_id r-7, round n)
    D-->>B: agent.tool_result (run_id r-7, round n)
  end
  alt success
    D-->>B: agent.final (run_id r-7, reply_to b-2)
  else failure or cancel
    D-->>B: agent.error (run_id r-7, code E_*)
  end
```

Exactly one terminal frame per run. A bridge MUST treat a second terminal frame for
the same `run_id` as `E_PROTOCOL`.

## 7. Versioning

| Change | Allowed in v1 |
|---|---|
| New optional envelope field | yes |
| New `event.kind` | yes |
| New optional member in an existing message | yes |
| New required member | no — needs `v:2` |
| New `type` | no — needs `v:2` |
| New error code | no — codes are frozen |
| New `command.name` | no — needs `v:2` |

Three amendments have been applied while `v` stayed `1`, and they are recorded here
rather than left implicit. The first: the error catalog gained `E_LLM_RATE` and `E_SAFE_MODE`, and
`status` gained the `llm.calls_*`, `llm.limit_*` and `sys.*` members. It is
admissible because no firmware has shipped and therefore no receiver exists that
could be surprised; the freeze binds published versions, not a contract still being
written. The rule above applies unchanged from the first tagged release, at which
point these paragraphs stop being true and a further change of this kind does need
`v:2`. The two new codes are additive in practice: a bridge that does not know them
still renders `error.code` as an opaque string.

The second amendment adds four `command.name` values, `sandbox.list`,
`sandbox.read`, `sandbox.delete` and `sandbox.write` (§4.17 to §4.20), which the
table above otherwise forbids. The third adds four more: `sandbox.mkdir`,
`sandbox.move` (§4.21, §4.22), `sys.reset_counter` (§4.23) and the `recursive`
argument `sandbox.delete` gained in §4.19. Both are admissible on the same ground
as the first: the firmware does not exist, so no receiver can be surprised by a
name it does not know, and an older bridge that meets one renders it as an unknown
command exactly as §4 already requires. These are the last such amendments the
`v:1` paragraph can carry: once a build is published, another name is `v:2`.

`v` is a single integer. A receiver that sees a higher `v` MUST refuse the session
with `E_PROTOCOL` rather than guess. The bridge surfaces that as a hard banner, not
a retry loop.

## 8. Reference transcript

```json
{"v":1,"type":"hello","id":"b-1","ts":1730563200,"client":"musteval-tui","client_version":"1.0.0","protocol":1}
{"v":1,"type":"hello_ack","id":"d-1","ts":1730563201,"reply_to":"b-1","device":"xiao-s3-01","fw_version":"1.0.0","protocol":1,"boot_id":"9f2c1a7e","time_synced":true,"limits":{"rx_max":4096,"tx_max":16384},"capabilities":{"tools":["gpio.read","gpio.write","adc.read","i2c.scan","i2c.read","i2c.write","time.now","fs.list","fs.read","fs.write","fs.delete","http.get","skill.read","task.list","task.set","event.emit","todo","geo.locate","mqtt.list","mqtt.publish","memory.get","memory.set","memory.list","memory.delete","sys.diagnostics","net.ping","qr.make","ask","weather_now","web_search"],"mcp":[],"dangerous_tools":false,"streaming":false}}
{"v":1,"type":"ping","id":"b-2","ts":1730563215}
{"v":1,"type":"pong","id":"d-2","ts":1730563215,"reply_to":"b-2"}
{"v":1,"type":"prompt","id":"b-3","ts":1730563220,"text":"What time is it on the device?"}
{"v":1,"type":"agent.start","id":"d-3","ts":1730563221,"reply_to":"b-3","run_id":"r-1","trigger":"manual","source":"prompt","provider":"openai","model":"gpt-4o-mini","input_bytes":31,"queue_depth":0}
{"v":1,"type":"agent.tool","id":"d-4","ts":1730563222,"run_id":"r-1","round":1,"call_id":"call_a1","tool":"time.now","args":{}}
{"v":1,"type":"agent.tool_result","id":"d-5","ts":1730563222,"run_id":"r-1","round":1,"call_id":"call_a1","tool":"time.now","ok":true,"result":{"unix":1730563222,"iso":"2026-11-02T12:00:22Z"},"duration_ms":2}
{"v":1,"type":"agent.final","id":"d-6","ts":1730563224,"run_id":"r-1","reply_to":"b-3","text":"The device clock reads 2026-11-02T12:00:22Z.","usage":{"prompt_tokens":780,"completion_tokens":22,"total_tokens":802},"rounds":1,"provider":"openai","model":"gpt-4o-mini","duration_ms":2610,"truncated":false,"todo_open":false}
{"v":1,"type":"ack","id":"b-4","ts":1730563225,"ack_of":"d-6"}
```

## 9. Relationship to known protocols

Framing is [NDJSON](http://ndjson.org): one JSON object per line, UTF-8, `\n`
terminated. That is the only external standard in play. The message vocabulary
(`hello`, `prompt`, `agent.start`, ...) is project-defined by this document.

**Deliberately not JSON-RPC 2.0.** There is no `method`, `params`, or `error`
object, no `jsonrpc` member, and no batch array. Correlation is `id` echoed as
`reply_to`, and failures carry our own `E_*` codes. Do not "regularise" `command`
into JSON-RPC; the device-side parser is a fixed-size line reader, not a general
dispatcher.

Comparison with omp's headless modes, the nearest existing shapes:

| Aspect | This link | `omp --mode=json` | `omp --mode=rpc` |
|---|---|---|---|
| Framing | NDJSON over USB CDC | JSONL on stdout | JSONL over stdio, custom (not JSON-RPC 2.0) |
| Direction | full duplex, correlated | server to client events only | full duplex, correlated by `id` |
| Lifetime | persistent; spans many runs | one shot; exits after the prompt | process lifetime |
| Startup | `hello` / `hello_ack` | session header | `ready` frame, then `negotiate_protocol` |
| Frame cap | 4 KiB RX, 16 KiB TX, truncate `agent.final` only | not applicable | 1 MiB v1; v2 `rpc_chunk` reassembly to 64 MiB |
| Unprompted device frames | `status`, `log`, `task.fired`, `gpio.edge`, `event` | `message_update`, `message_end` | `agent_start`, `message_update`, queue and session events |
| Out of scope here | none | none | sessions, model switching, queue modes, compaction, subagents, extension UI, host tools, voice |

`--mode=rpc` is the closest analogue, and the shapes (correlated commands plus
unsolicited events) were chosen to feel familiar to anyone who has written against
it. Compatibility is **not** a goal: no omp frame name, command name, or payload
shape is reused, and the bridge must not try to speak omp.

## 10. Cross-references

| Topic | Document |
|---|---|
| Why NDJSON, why USB | `00-overview.md` §2 (D3, D5, D9) |
| Config keys used here (`serial.*`, `agent.max_input_bytes`) | `03-config.md` |
| Log redaction and secret handling | `06-security.md` |
| TUI behaviour per message | `05-bridge.md` |
| Non-streaming decision | `00-overview.md` (D8), `07-roadmap.md` |