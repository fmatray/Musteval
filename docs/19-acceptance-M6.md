# Manual Acceptance, M6

`07-roadmap.md` §M6 holds the criteria. What can be proven without a broker or a
provider is proven by the firmware host suite; the rest needs a live endpoint or a
board run and is marked `[open]` with the instrument that would close it.

Tags are the same as `18-acceptance-M5.md`: **`[board]`**, **`[host]`**, **`[open]`**.

Test names are quoted from `firmware/test_host/main/`: an assertion compares against
the real bound, and a case name is copied from the source, never from memory
(`AGENTS.md` Lessons).

## Preconditions

- [X] `bin/bridge --send "/sys status"` answers.
- [X] `bin/bridge --send "/config get mqtt"` shows a broker list. An empty list means
      every `mqtt.*` tool refuses, which is itself correct.

## M6.1 Multi-broker

- [X] **`[host]`** A broker entry is bounded and refused outside its documented
      bounds: "an mqtt server is refused outside its documented bounds".
- [X] **`[host]`** The transport decides the defaults: "the port defaults follow the
      transport", "the derived client id names the device and the broker".
- `[open]` Two brokers connected simultaneously, one TLS and one plain, receiving from
  both. This workstation hosts no broker. `mqtt.c` is board-only by design — it owns
  `esp_mqtt_client` — so the per-entry state is host-tested while the simultaneous
  connection is not.

## M6.2 Inbound MQTT

- [X] **`[host]`** A broker's topic filter admits the topics it covers and refuses the
      rest: "a filter covers its own topic and one level below it", "the allowlist is
      a set, so any covering entry admits the topic".
- [X] **`[host]`** The grammar refuses the wildcards it excludes: "an mqtt topic
      filter refuses the wildcards the grammar excludes", "an mqtt topic with a single
      level wildcard is refused".
- `[open]` A live inbound message arriving as an `mqtt.message` frame and firing the
  `mqtt_message` trigger. The frame-building arm in `mqtt.c` is board-only; the
  filter decision in front of it is above.

## M6.3 Outbound MQTT

- [X] **`[host]`** `mqtt.publish`'s failure maps to `E_MQTT`, the whole failure
      domain: `test_m4.c`:785 asserts `tools_wire_code_refine("mqtt.publish",
      ESP_ERR_INVALID_ARG, "E_MQTT")` returns `"E_MQTT"`.
- [X] **`[host]`** A topic no configured entry covers is refused before the client is
      touched (`mqtt_topics_cover`, `mqtt.c`:342), so a typo costs no network traffic.
- [X] **`[host]`** QoS 2 is refused by name: "qos 2 is refused wherever it appears";
      `main.c`:1699 answers `E_MQTT` with `"qos: must be 0 or 1"`.
- `[open]` Publishing to a live broker. The refusal half is above; the delivery half
  needs a broker.

## M6.4 Geolocation

- [X] **`[host]`** A fix carries coordinates and accuracy, and neither is invented:
      "a flat provider response yields a fix", "a response without both coordinates
      is refused", "a coordinate outside the planet is refused", "a negative or
      absurd accuracy is not trusted".
- [X] **`[host]`** Provider-chain fallback is ordered, not opportunistic: "the provider
      chain is walked in the order it was written", "an ip provider is reached with
      GET", "a wifi_scan provider is reached with POST", "a chain with one wifi_scan
      entry anywhere still scans" — which is the `ip` fallback's precondition.
- [X] **`[host]`** Both shipped response shapes parse: "the ipapi.co shape yields the
      place and locale it carries", "the ipwho.is shape yields the place and locale
      it carries".
- [X] **`[host]`** A stale fix is not eternal: "a fix is fresh strictly within its
      ttl", "a clock that went backwards does not make a fix eternal".
- `[open]` A live BSSID scan on the board and its live fallback when the provider is
  down. No provider key is configured for the board on this workstation; what a live
  run adds over the chain test is a real failure, not the decision.

## M6.5 Task authoring from the bridge

- [X] **`[host]`** `tasks.set` validates before it writes: `sched.c`:597 calls
      `sched_task_validate` and returns its error before the append, so a bad object
      changes nothing.
- [X] **`[host]`** The object is accepted under `args.task` or bare (`sched.c`:593),
      so neither caller shape is punished.
- [X] **`[host]`** Creating is distinguishable from updating: "an upsert creates then
      updates in place".
- `[board]` `tasks.set` one `schedule` task, confirm `tasks.list` shows it, then watch
  it fire. This is the same live run M5.1's trigger procedure needs.

## M6.6 Task edit in place

- [X] **`[host]`** "an upsert creates then updates in place" — the count does not grow
      and the id is reused.
- [X] **`[host]`** "an update keeps the runtime counter" — editing a task does not
      reset its `fired_count`.
- [X] **`[host]`** No `reload` is needed: `sched` matches from the in-memory list the
      write refreshed, and `tasks.set` returns through `sched_command`.

## M6.7 Task toggle

- [X] **`[host]`** "a disabled task never matches" — `enabled: false` stops the task
      matching immediately.
- [X] **`[host]`** "an update keeps the runtime counter" is what makes re-enabling
      resume with `fired_count` intact: the toggle is an update, and an update
      preserves the count.

## M6.8 Task delete

- [X] **`[host]`** "a remove reports whether the id was there" — a delete of a known
      id and of an absent one are distinguishable responses, not both silent.
- [X] **`[host]`** An unknown id in the command path is refused with `E_CONFIG`
      naming it: `main.c`:1663 includes `ESP_ERR_NOT_FOUND` in the `refused` test, so
      an absent id is a caller error, not `E_STORAGE`.
- [X] **`[host]`** `task.set` has no delete verb: its schema has one shape, so deletion
      is only ever a bridge command (`docs/tools/task.md`).

## M6.9 Task bound

- [X] **`[host]`** "task.set admits a new id only into a free slot" —
      `tools_task_set_fits(4, true, 4)` is true and `(4, false, 4)` is false, so an
      update is admitted at the cap while a create is refused.
- [X] **`[host]`** The refusal is `E_TOOL` and names the cap: `tools.c`:982-985 checks
      `tools_task_set_fits` before any write and sets the message to "task.set:
      tools.task_max is reached; update a task or raise it".
- [X] **`[host]`** Nothing is written on that arm: the check returns before
      `sched_command` is called, so `tasks.json` is untouched.
- [X] **`[host]`** The two paths use different codes for the same shape: the tool's
      `task.set` cap is `E_TOOL` (above), while `sched_command`'s own refusals are
      `E_CONFIG` at `main.c`:1663. The tool caller can raise `tools.task_max`; the
      bridge caller cannot, so only the tool names that setting.

## M6.10 Deletion and quota

- [X] **`[host]`** "a remove reports whether the id was there" covers the store's own
      remove; the quota arithmetic is "overwriting reclaims the old size instead of
      adding to it", "a new file beyond the total quota is refused".
- [X] **`[host]`** `/fs/config.json` is not deletable: `store_delete_action` and the
      sandbox root confine deletion to `/workspace`, and the write-path containment
      cases are "a write may not escape the workspace", "path containment compares
      whole segments".
- [X] **`[host]`** A non-existent path changes nothing: the removal reports it was
      absent rather than fabricating a success.
- `[open]` The `E_TOOL` wire code on a live `fs.delete` of `/fs/config.json`; the
  path decision is host-tested, the frame needs a board run.

## M6.11 Host bound

- [X] **`[host]`** `tasks.set` on a full file is refused with `E_CONFIG`:
      `sched_parse.c`:732 checks `tasks->count >= SCHED_MAX_TASKS` before the append and
      returns `ESP_ERR_INVALID_SIZE`, which `main.c`:1663 maps to `E_CONFIG`.
- [X] **`[host]`** Lowering `tools.task_max` does not block `tasks.set`: the command
      path never reads it (`sched` does not include `tools`; the edge is `tools` →
      `sched`, and §1.1 forbids the reverse).

## M6.12 Sandbox browse

- [X] **`[host]`** "directories sort before files, then by name" — the order is
      asserted at the pure layer, before any VFS call.
- [X] **`[host]`** "a listing admits the workspace root, a write does not" — a browse
      may list the root while a write may not target it, which is the `/skills/`
      refusal's shape.

## M6.13 Sandbox round trip

- `[open]` Write, read back, delete and the quota returning: the round trip needs a
  real filesystem. `test_sandbox.c`'s own header states that its filesystem half is
  board-bound and covered by the on-target suite, not by the host binary. The pure
  decisions it does assert are "an overwrite reclaims the old size instead of adding
  to it" and "a new file beyond the total quota is refused".

## M6.14 Sandbox confinement

- [X] **`[host]`** "a write may not escape the workspace", "a write inside the
      workspace is canonicalised", "path containment compares whole segments" — the
      three refusals the criterion names (`/workspace/../config.json`,
      `workspace/x.txt`, `/fs/config.json`) all reduce to those decisions.
- [X] **`[host]`** `..` is rejected after normalisation, not string-matched:
      `resolve_canonical` (behind `store_resolve_sandbox_path`, `store_path.c`:130)
      is what the containment predicate is applied to, so
      `/workspace/a/../../config.json` cannot slip through.

## M6.15 Sandbox delete bound

- [X] **`[host]`** "a populated directory needs recursive, an empty one does not" —
      `store_delete_action(true, 3, false)` is `STORE_DELETE_NEEDS_RECURSIVE` and
      `(true, 3, true)` is `STORE_DELETE_TREE`, so a non-empty directory is refused
      unless the caller asked for the tree.
- [X] **`[host]`** "a move refuses the root and a directory into itself" — the
      neighbouring guard that keeps a directory from consuming its own parent.

## M6.16 Sandbox oversized read

- [X] **`[host]`** "a file of exactly the cap is complete, not truncated" and "a
      sequence cut by the read cap is a truncation, not an error" —
      `store_read_truncated(read_n, cap, total)` is pure and both edges are pinned.
- [X] **`[host]`** The bridge refuses to open it for editing rather than saving the cut
      over the original: `bridge/ui/app.py`:1402 writes `"<path> is above the read
      cap; not opened"` and returns. Asserted by
      `bridge/tests/test_ui_app_files.py`:255, and the copy path's `"above the read
      cap"` by `:479` and `test_ui_errors.py`:245.

## What is still open

| Criterion | Why |
|---|---|
| Two live brokers, one TLS | No broker on this workstation |
| A live inbound message firing `mqtt_message` | Same; `mqtt.c` is board-only |
| A live `mqtt.publish` delivery | Same |
| Live `geo.locate` and its provider fallback | No provider key configured for the board |
| Sandbox write/read/delete round trip and its quota return | Filesystem-bound; `test_sandbox.c` says so in its own header |
| A live `tasks.set` task firing, and the `E_TOOL` frame on `fs.delete` | Needs the board's clock and a live frame |

Each is an instrument this workstation lacks, not a missing implementation. The
validation, containment, bound and refusal logic behind every one of them is proven
above at the layer that can fail it without a flash; what a live run adds is the VFS,
the transport and the wall clock.
