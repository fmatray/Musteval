#!/usr/bin/env python3
"""On-target probe for `link_token` (`04-protocol.md` §3.1, `06-security.md` §9).

Five arms:

  1. no token provisioned, `hello` omits `token`  -> `hello_ack`
  2. no token provisioned, `hello` sends `token`  -> `link.rejected`, no `hello_ack`
  3. provisioned, `hello` omits `token`           -> `link.rejected`
  4. provisioned, `hello` matches                 -> `hello_ack`
  5. provisioned, `hello` mismatches              -> `link.rejected`

Ordering avoids destroying NVS: the probe provisions `link_token` over the link,
runs 3-5, then deletes the key and runs 1-2. A refusal closes the port (§3.1), so
every arm starts with a hard reset — the same recovery a user performs.

`hello` members are top-level (§3.1), not wrapped in a body. Frames the device
emits unsolicited (`log`, `status`) are skipped while draining.

Usage: probe_link_token.py [--port /dev/ttyACM0] [--token secret123]

The image under test must be flashed. The probe provisions and deletes its own
`link_token`, so a clean NVS is not required: it authenticates with the token it
wrote. If a *different* token was provisioned by hand, pass it with `--token`, or
delete it over the link with a matching `hello` — `erase-flash` is never needed
and would take the WiFi config and secrets with it.
"""

from __future__ import annotations

import argparse
import json
import sys
import time
from pathlib import Path

import serial

#: §3.1's `client_version` says what the peer is. The probe claims to be the
#: bridge, so it reports the bridge's version rather than a literal that drifts.
_REPO = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(_REPO))
from bridge import __version__ as BRIDGE_VERSION  # noqa: E402

NOISE = {"log", "status"}


def _hello_fields(token: str | None) -> dict[str, object]:
    """Standard `hello` members (`04-protocol.md` §3.1).

    `token` is omitted entirely when it is `None` and sent when it is not — the two
    directions are both rules, not defaults: a token sent to an unprovisioned device
    and a missing one on a provisioned device are each a refusal. `client_version` is
    the bridge's own version, not a placeholder: the field says what the peer is, and
    a probe that reported `0.0.0` would be testing a client that never exists.
    """
    if token is not None and not 1 <= len(token) <= 64:
        raise ValueError(f"token must be 1..64 chars, got {len(token)}")
    fields: dict[str, object] = {
        "client": "musteval-tui",
        "client_version": BRIDGE_VERSION,
        "protocol": 1,
    }
    if token is not None:
        fields["token"] = token
    return fields


class Link:
    """One port open, one `hello` per open (§3.1)."""

    def __init__(self, port: str) -> None:
        self.ser = serial.Serial(port, 115200, timeout=0.2)
        self.n = 0

    def reset(self, token: str | None = None) -> list[dict]:
        """Hard reset over USB-Serial/JTAG, then liveness proof via handshake.

        `RTS` drives EN and `DTR` drives BOOT on this endpoint, so this is the
        sequence that reboots into the application rather than the ROM loader.
        The probe then sends the arm's `hello` repeatedly until the device
        answers; a refusal closes the port (§3.1), so the frames that proved the
        boot are the arm's own result and are returned to it.
        """
        self.ser.setDTR(False)
        self.ser.setRTS(True)
        time.sleep(0.1)
        self.ser.setDTR(True)
        self.ser.setRTS(False)
        self.ser.reset_input_buffer()
        return self._await_boot(token)

    def _await_boot(self, token: str | None = None, deadline: float = 15.0) -> list[dict]:
        """Block until the application answers, not until a fixed sleep elapses.

        A `hello` written before the task is up lands in the void and the drain
        then reports no frames, which reads exactly like an auth refusal but is a
        boot race. `ping` cannot be the probe: `04` §6 refuses it with `E_PROTOCOL`
        until the handshake completes, so a freshly booted device never answers one.
        `hello` is the frame that proves the reader is live in either state: an
        unprovisioned device answers `hello_ack`, a provisioned one answers
        `link.rejected`. Either proves `link_task` is reading.
        """
        end = time.monotonic() + deadline
        while (left := end - time.monotonic()) > 0:
            fid = self.send("hello", **_hello_fields(token))
            seen = self.drain(
                lambda f: (f.get("type") == "hello_ack" and f.get("reply_to") == fid)
                or f.get("kind") == "link.rejected",
                deadline=min(2.0, left)
            )
            if any(f.get("type") == "hello_ack" or f.get("kind") == "link.rejected" for f in seen):
                return seen
        raise RuntimeError("the application never answered a hello after reset")

    def command(self, name: str, **args: object) -> list[dict]:
        fid = self.send("command", name=name, args=args)
        return self.drain(
            lambda f: f.get("type") == "command.result" and f.get("reply_to") == fid
        )

    def close(self) -> None:
        self.ser.close()

    def send(self, type_: str, **fields: object) -> str:
        self.n += 1
        fid = f"b-{self.n}"
        frame = {"v": 1, "type": type_, "id": fid, "ts": int(time.time())}
        frame.update(fields)
        self.ser.write((json.dumps(frame) + "\n").encode())
        return fid

    def drain(self, stop, deadline: float = 6.0) -> list[dict]:
        """Frames until `stop(frame)` is true or `hello_ack`'s 5 s window passes."""
        out: list[dict] = []
        end = time.monotonic() + deadline
        while (left := end - time.monotonic()) > 0:
            self.ser.timeout = min(0.2, left)
            line = self.ser.readline()
            if not line:
                continue
            try:
                frame = json.loads(line)
            except json.JSONDecodeError:
                continue  # boot chatter, not a frame
            if not isinstance(frame, dict):
                continue  # a bare number or string during boot, not a frame
            if frame.get("type") in NOISE:
                continue
            out.append(frame)
            if stop(frame):
                break
        return out



def rejected(frames: list[dict]) -> bool:
    """§3.1: one `event` with `kind:"link.rejected"` and `data.reason == "auth"`."""
    return any(
        f.get("type") == "event"
        and f.get("kind") == "link.rejected"
        and f.get("data", {}).get("reason") == "auth"
        for f in frames
    )


def acked(frames: list[dict]) -> bool:
    return any(f.get("type") == "hello_ack" for f in frames)


def run_arm(label: str, port: str, token: str | None, want_ack: bool) -> bool:
    link = Link(port)
    try:
        frames = link.reset(token)
    finally:
        link.close()
    got_ack = acked(frames)
    got_rej = rejected(frames)
    ok = got_ack and not got_rej if want_ack else got_rej and not got_ack
    seen = sorted({f.get("type", "?") for f in frames})
    print(f"{'PASS' if ok else 'FAIL'}  {label}: ack={got_ack} "
          f"rejected={got_rej} frames={seen}")
    return ok

def run_command(label: str, port: str, token: str | None, name: str,
                **args: object) -> bool:
    link = Link(port)
    try:
        frames = link.reset(token)
        if not acked(frames):
            print(f"FAIL  {label}: handshake refused, cannot run {name} "
                  f"(frames={frames})")
            return False
        frames = link.command(name, **args)
    finally:
        link.close()
    for f in frames:
        if f.get("type") == "command.result":
            print(f"{'PASS' if f.get('ok') else 'FAIL'}  {label}: {f.get('result')}")
            return bool(f.get("ok"))
    print(f"FAIL  {label}: no command.result (frames={frames})")
    return False


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", default="/dev/ttyACM0")
    ap.add_argument("--token", default="secret123")
    args = ap.parse_args()
    port, token = args.port, args.token

    results = []

    print(f"{port}: provision {token!r}, then the provisioned arms")
    if not run_command("provision", port, None, "secret.set",
                       key="link_token", value=token):
        return 1
    results += [
        run_arm("4. provisioned, matching token", port, token, True),
        run_arm("5. provisioned, wrong token", port, "wrong", False),
        run_arm("3. provisioned, no token", port, None, False),
    ]

    print(f"{port}: delete the token, then the unprovisioned arms")
    if not run_command("unprovision", port, token, "secret.delete",
                       key="link_token"):
        return 1
    results += [
        run_arm("1. unprovisioned, no token", port, None, True),
        run_arm("2. unprovisioned, token sent", port, "hack", False),
    ]

    passed = sum(results)
    print(f"\n{passed}/{len(results)} arms passed")
    return 0 if passed == len(results) else 1


if __name__ == "__main__":
    sys.exit(main())
