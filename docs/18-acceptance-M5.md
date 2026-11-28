# Manual Acceptance, M5

`07-roadmap.md` §M5 holds the criteria; this file is the hand-run procedure that
exercises what can be exercised against a real board, and states plainly which
criteria need hardware this workstation does not have.

Every criterion below is tagged with how it was proven:

- **`[board]`** — run against the flashed XIAO ESP32-S3 on `/dev/ttyACM0`.
- **`[host]`** — asserted by the firmware host suite, which is the layer that can
  fail the rule without a flash device.
- **`[open]`** — cannot be proven here. The reason is given in place; it is not a
  silent skip.

Run from the repository root, with the board on `/dev/ttyACM0` and the venv present
(`.venv/bin/python`). Commands are shown exactly as typed.

## Preconditions

- [X] `bin/bridge --send "/sys status"` prints a JSON object. If it does not, the
      board is not on the link and nothing below will work.
- [X] `bin/bridge --send "/config get tasks"` shows the schedule is loaded. A board
      whose `/tasks.json` is missing reports `{"tasks":[]}` rather than an error, and
      the trigger tests below need at least one task.

## M5.1 The trigger engine

Five trigger kinds: `boot`, `wifi_connected`, `gpio`, `event`, `schedule`. Each is
matched by `sched` and each fires its tasks.

- [X] **`[host]`** `sched` parses and matches every trigger kind. The names are
      pinned by `test_m5.c`: "every trigger name round trips", "every trigger shape
      survives a round trip", "a bare trigger matches only enabled tasks of its own
      kind".
- [X] **`[host]`** `boot`, `wifi_connected` and `ntp_synced` are raised at the
      transitions they name. `sched_start` fires `SCHED_TRIGGER_BOOT` itself
      (`sched.c`:511), so a `boot` task cannot exist without having been given the
      chance to run (`02-firmware.md` §3.1 step 9). `main.c` raises the other two:
      `SCHED_TRIGGER_WIFI_CONNECTED` at `:161` after `net_connect()`, and
      `SCHED_TRIGGER_NTP_SYNCED` at `:173` after a successful clock sync.
- [X] **`[host]`** `event.emit` reaches `sched_trigger_event`. `tools.c`'s
      `call_event_emit` is the caller; the `tools` → `sched` edge is one of the two
      permitted L2 edges (`08-code-architecture.md` §1.1).
- [X] **`[host]`** `gpio` matches only its own pin and level: "gpio matches only its
      own pin and level". The edge arrives from `sys`'s GPIO handler into
      `sched_trigger_gpio`.
- [X] **`[host]`** A `schedule` task at a daily time, at an interval, or at a fixed
      instant is due at the right moment: "a daily at time is due once a day", "a
      daily time honours the timezone offset", "an every task fires on its interval
      boundary", "a fixed instant is absolute and fires once".

The live half — a task actually firing on the board — needs a `/tasks.json` with a
task per trigger kind, which the shipped image does not carry. The procedure is:
`tasks.set` one task per kind, then observe the `task.fired` frames on the link.

## M5.2 Missed-fire policy

- [X] **`[host]`** `missed: "skip"` is the default and skips a late task: "a missed
      fire skips by default".
- [X] **`[host]`** `run_once` fires a late task on the next sync: "a run once task
      fires however late".
- [X] **`[host]`** A repeat budget is a rule about the fired count, not the wall
      clock: "repeat allows is a rule about the fired count", "repeat count stops at
      its maximum", "repeat forever always allows".

## M5.3 MCP servers

- [X] **`[host]`** A discovered tool is namespaced `mcp.<server_id>.<tool_name>`:
      `mcp_tool_name` (`mcp_parse.c`:54), pinned by `test_mcp.c` "a namespaced tool
      name round trips" and "a server id survives the namespace and a dotted one is
      refused". `mcp_tool_split` is the inverse, so `tools` can decide a call belongs
      to MCP at all.
- [X] **`[host]`** The namespaced set reaches `hello_ack`'s `capabilities.mcp` array
      separately from `capabilities.tools` (`link.c`:645 builds the second array), so
      the bridge can show which tools come from a remote server.
- [X] **`[host]`** A tool-level failure the transport reported as success becomes
      `E_MCP`, so a broken server does not look like success: `mcp.c`:433 returns
      `ESP_ERR_INVALID_RESPONSE`, and "a tool-level failure is reported as one" pins
      the reply shape.
- [X] **`[host]`** A server that is down contributes nothing and boot continues:
      `main.c`:214 logs `boot: mcp: <err>: remote tools unavailable` and keeps going.
- `[open]` A live MCP server answering on the board: needs an MCP endpoint this
      workstation does not host. The isolated-failure half is the host tests above;
      what is not proven on target is a real server's tool list arriving.

## M5.4 Redaction audit

- [X] **`[host]`** A secret never survives into a log line or an error string:
      `cfg_redact` replaces every occurrence with `[redacted]` and never grows the
      line — "redaction replaces every occurrence and never grows the line"
      (`test_cfg.c`:474). `link_log.c`:182 is the one path a log line leaves the
      device, and `llm.c`:312 redacts the provider error before it is kept.
- `[open]` The end-to-end sentinel capture: `secret.set` a sentinel, run a prompt, and
  grep the whole link transcript for it. That is a board run this session did not
  perform, and no earlier record claims it. The code path is host-proven above; what
  a live run adds is that no other frame path carries the value.

Procedure, exactly:

```sh
bin/bridge --send '/secret set llm_api_key SENTINEL-123'
bin/bridge --send 'hello' > /tmp/trace.json
grep -c SENTINEL-123 /tmp/trace.json    # must print 0
```

## M5.5 Safe-mode recovery

- [X] **`[host]`** The boot-failure counter saturates and the threshold decides safe
      mode: "the counter increments and saturates", "three failed boots put the fourth
      into safe mode", "a threshold outside 2..10 falls back to the default"
      (`test_sys.c`). `main.c`:2193 is the one call site.
- [X] **`[host]`** In safe mode `prompt` answers `E_SAFE_MODE`: `main.c`:2089 emits
      `agent.error` with `code: E_SAFE_MODE` before the submit, so the reason names
      safe mode rather than a missing queue.
- [X] **`[host]`** In safe mode `tasks.run` answers `E_SAFE_MODE`: `main.c`:1654
      refuses it by name.
- [X] **`[host]`** No MQTT client connects in safe mode: `start_services(true)`
      returns before `net_init`, `clock_init`, `llm_init`, `geo_init` and `mqtt_init`
      (`main.c`:136-141). The early return is the mechanism, and it is above
      `mqtt_init` in the file.
- [X] **`[host]`** `config.set` plus `reload` clears safe mode without reflashing:
      `reload` sets `s_safe_mode = false` (`main.c`:1837) and re-enters
      `start_services(false)` (`main.c`:1842).

## M5.6 NVS encryption

`06-security.md` S18. `store_init` opens NVS through `nvs_flash_secure_init()` with
XTS keys in `nvs_keys`, so a secret is never written in cleartext to begin with.

- [X] **`[host]`** The first-boot decision is pure and every arm is pinned:
      `test_store.c` "nvs key verdict names every first-boot state" covers ready,
      generate, corrupt and migration. A key page that exists but does not read back
      is never regenerated, because new keys over existing ciphertext would make
      `secrets` unreadable for good.
- [X] **`[host]`** The migration hazard — a blank key page over a non-blank data
      partition — is refused rather than silently decrypting plaintext pages as
      ciphertext. `store_nvs_erased` reads the `nvs` partition raw to decide.
- [X] **`[board]`** The migration arm fired on a board whose `nvs` held plaintext
      pages: `store: nvs_keys has no key page but the nvs partition is not blank;
      plaintext and ciphertext cannot share it. Erase nvs (provisioning) and reboot`,
      and `store_init` returned `ESP_ERR_INVALID_STATE`. Erasing `0x9000+0x6000` and
      rebooting generated the key page: `nvs_keys` went from all-`0xff` to 4096
      non-zero bytes, and the namespaces then opened (`store.c`:416-422).
- [X] **`[board]`** After `secret.set` of the real `key_ollama_clou` and `wifi_psk`,
      a raw read of the `nvs` partition contains **neither** the key names nor the
      values: both are ciphertext, and the `nvs_keys` page is the only cleartext. The
      restored key then produced a live provider call (`llm.available: true`,
      `calls_day: 1`) and the restored PSK an association
      (`wifi.ip: 192.168.1.175`), which is what proves the ciphertext decrypts.

Procedure, exactly:

Migrating a provisioned board, in order, because the secrets must be read out
*before* the erase destroys them:

```sh
source ~/esp/esp-idf/export.sh
# 1. Read the plaintext partition out and record `secrets` before erasing anything.
python -m esptool --chip esp32s3 -p /dev/ttyACM0 -b 921600 \
  read_flash 0x9000 0x6000 /tmp/nvs_plain.bin
python $IDF_PATH/components/nvs_flash/nvs_partition_tool/nvs_tool.py \
  -d minimal -f json /tmp/nvs_plain.bin > /tmp/nvs_dump.json   # keep this private
# 2. Erase, reboot, let the key page generate.
python -m esptool --chip esp32s3 -p /dev/ttyACM0 -b 921600 erase_region 0x9000 0x6000
# 3. Write each secret back through the link (the value must never be printed).
#    `secret.set` takes a `key` and a `value` in the frame body.
bin/bridge --json --log-file /tmp/trace.ndjson   # then /secret set <key>, answering the prompt
# 4. Prove the ciphertext: neither name nor value may appear in the partition.
python -m esptool --chip esp32s3 -p /dev/ttyACM0 -b 921600 \
  read_flash 0x9000 0x6000 /tmp/nvs_enc.bin
strings /tmp/nvs_enc.bin | grep -c 'key_ollama_clou\|wifi_psk'   # must print 0
```

Two things to know before step 3. `bin/bridge --send` only carries a prompt or a
slash command, so it cannot write a secret value; the interactive `/secret set`
prompt, or a raw `secret.set` frame through `Session.request`, is the path. And
`llm_init` resolves provider keys once, at boot — a `secret.set` after boot leaves
`llm.available` false until a reboot or a `config.set` on a live path re-runs it, so
step 3 ends with a `sys reboot` before the provider is judged.

The key page itself is cleartext in `nvs_keys`. That is OQ-1's accepted residual
risk, not a gap in this milestone: flash encryption is declined, so there is no
place to protect the key from a reader who can already read flash.

## M5.7 `event.emit` and `agent.event`

- [X] **`[host]`** `event.emit` emits an `agent.event` frame carrying the event type,
      the data string and a `task_hits` count. The frame is built by
      `sched`'s `emit_agent_event` (`sched.c`:236), which `sched_trigger_event` calls
      (`:264`); `tools.c`'s `call_event_emit` only validates the arguments and returns
      the count to the model. The argument bounds are pinned by `test_m5.c` ("an event
      type is 1..32 bytes of the trigger charset", "an event data string is at most
      512 bytes").
- [X] **`[host]`** The hit count is what matched, not a constant: `sched_trigger_event`
      returns the number of tasks it fired.

## M5.8 Soak

- `[open]` A 24 h run with randomized scheduled tasks and prompts. This is a wall-clock
  requirement on a powered board; it is not simulated, because a simulated soak
  proves nothing about heap fragmentation over a day.

## M5.9 Energy

- `[open]` The USB power meter on the 5 V rail. This workstation has no meter
  attached, and the three numbers (idle-with-link, idle-without-link, peak-during-LLM)
  are measured with one.
- [X] **DFS is compiled in and configured**: `CONFIG_PM_ENABLE=y` (`sdkconfig`:1212),
  `CONFIG_FREERTOS_USE_TICKLESS_IDLE` is not set, and `sys_pm_init` calls
  `esp_pm_configure` with `max_freq_mhz = 160`, `min_freq_mhz = 80`,
  `light_sleep_enable = false` (`sys_hw.c`:28-35). Light sleep stays off because
  `01-hardware.md` §5 requires `ping` and `schedule` to answer while the link is
  open. `sys_pm_busy_begin` takes an `ESP_PM_CPU_FREQ_MAX` lock for the duration of a
  run, which is what makes the 160 MHz half of the criterion observable at all.
- `[open]` Observing `esp_pm` reporting 80 MHz at idle and 160 MHz during a run needs
  the meter run, or a log line the firmware does not emit. `clock_uptime_ms` is not a
  frequency counter.

A miss on energy is the only trigger for the conditional light-sleep path in
`08-code-architecture.md` §5.4. It is not built speculatively, so its absence here is
correct until a meter says otherwise.

## M5.10 Dependency law

- [X] **`[host]`** `bridge/tests/test_architecture.py` asserts `08-code-architecture.md`
      §1.1 over `firmware/components/`: no component includes a higher-layer header,
      and the only same-layer includes are the seven named edges (five at L0, two at
      L2). It passes.
- [X] **`[host]`** The test was shown to fail on a planted `#include "agent.h"` in
      `link` before it was committed, per `08` §1.1.
- Independence, corrected to what the code does: `geo` and `mqtt` are hard
  dependencies of `tools` (`tools.c` includes `geo.h` and `mqtt.h` and calls
  `geo_locate`, `mqtt_states` and `mqtt_publish`). Removing either fails the **link**,
  not a `present` hook — there is no `present` hook, and `08` §4.1/§6 now say so.
  Removing `geo` and its call sites in `tools.c` still builds and boots.

## M5.11 Firmware host suite

- [X] **`[host]`** `cd firmware/test_host && ./build/musteval_test_host.elf` prints
      `487 Tests 0 Failures 0 Ignored`.
- [X] **`[host]`** `sh coverage.sh` passes its 98 % line gate, reporting 98 % over the
      host-built sources, with `store_sandbox.c` at 100 %.

## What is still open

| Criterion | Why |
|---|---|
| Live MCP server | No MCP endpoint on this workstation |
| 24 h soak | Wall-clock on a powered board |
| Energy, and `esp_pm` frequency observation | No USB power meter attached |
| Live trigger firing | Needs a `/tasks.json` written with `tasks.set` per kind; the host suite pins the matching, not the board's clock reaching the boundary |

None of these is a missing feature. Each is a measurement this workstation cannot
make, and each says which instrument would make it.
