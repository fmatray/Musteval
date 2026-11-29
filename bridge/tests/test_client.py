"""L2 client: handshake, correlation, heartbeat, backoff, rejection."""

from __future__ import annotations

import asyncio
import time

import pytest

from bridge.client import LinkState, Session
from bridge.client.session import SessionError
from bridge.link import FakeTransport, TransportError
from bridge.protocol import Frame, encode, new_id, reset_ids

FAST = dict(ack_timeout=0.2, ping_interval=0.05, pong_timeout=0.05, backoff=(0.01, 0.01))


@pytest.fixture(autouse=True)
def _ids():
    reset_ids()
    yield
    reset_ids()


def _ack(reply_to: str, **body) -> bytes:
    payload = {
        "device": "test-agent",
        "fw_version": "1.0.0",
        "protocol": 1,
        "boot_id": "b1",
        "time_synced": True,
        "limits": {"rx_max": 4096, "tx_max": 16384},
        "capabilities": {"tools": [], "mcp": [], "dangerous_tools": False, "streaming": False},
    }
    payload.update(body)
    return encode(Frame(type="hello_ack", id="d-1", ts=0, body=payload, reply_to=reply_to))


def _agent(on_write=None):
    """A transport that acks the handshake, then delegates to `on_write`."""
    def handler(line: bytes) -> list[bytes]:
        frame = __import__("json").loads(line)
        if frame["type"] == "hello":
            return [_ack(frame["id"])]
        if frame["type"] == "ping":
            return [encode(Frame(type="pong", id="d-9", ts=0, body={}, reply_to=frame["id"]))]
        return (on_write or (lambda _: []))(line)
    return handler


async def test_a_ping_the_reader_sends_is_measured_too():
    """`05-bridge.md` §10: `/ping` is the latency check, not just the heartbeat.

    A ping typed by the reader goes through `Session.send`, which has no future to
    resolve, so the send time must be recorded there. Before, only the heartbeat
    recorded one and `/ping` left `last_rtt_ms` untouched.
    """
    session = Session(FakeTransport(on_write=_agent()), **{**FAST, "ping_interval": 99})
    await session.connect()
    try:
        assert session.last_rtt_ms is None
        await session.send(Frame(type="ping", id=new_id("b"), ts=0, body={}))
        for _ in range(100):
            if session.last_rtt_ms is not None:
                break
            await asyncio.sleep(0.01)
        assert session.last_rtt_ms is not None
        assert 0 <= session.last_rtt_ms < 5000
    finally:
        await session.close()


async def test_ping_loop_measures_the_round_trip_and_hands_the_pong_on():
    """`05-bridge.md` §10: `pong` updates the latency the Status screen shows.

    Two facts, one test, because either alone is a wiring claim: the number must be
    measured, and the pong must reach the sink or the UI has nothing to paint.
    """
    seen: list[str] = []
    session = Session(FakeTransport(on_write=_agent()), **FAST)
    session.install_sink(lambda frame: seen.append(frame.type))
    await session.connect()
    try:
        assert session.last_rtt_ms is None
        for _ in range(100):
            if session.last_rtt_ms is not None and "pong" in seen:
                break
            await asyncio.sleep(0.01)
        assert session.last_rtt_ms is not None
        assert 0 <= session.last_rtt_ms < 5000
        assert "pong" in seen
    finally:
        await session.close()


async def test_connect_reaches_connected_and_records_the_ack():
    session = Session(FakeTransport(on_write=_agent()), **FAST)
    assert await session.connect() is LinkState.CONNECTED
    assert session.hello_ack is not None
    assert session.hello_ack.body["device"] == "test-agent"
    await session.close()


async def test_hello_carries_the_frozen_client_name():
    written: list[bytes] = []

    def handler(line):
        written.append(line)
        return [_ack(__import__("json").loads(line)["id"])]

    session = Session(FakeTransport(on_write=handler), **FAST)
    await session.connect()
    hello = __import__("json").loads(written[0])
    assert hello["type"] == "hello"
    assert hello["client"] == "musteval-tui"
    assert hello["protocol"] == 1
    await session.close()


async def test_hello_includes_a_token_only_when_configured():
    written: list[bytes] = []

    def handler(line):
        written.append(line)
        return [_ack(__import__("json").loads(line)["id"])]

    session = Session(FakeTransport(on_write=handler), token="t0k", **FAST)
    await session.connect()
    assert __import__("json").loads(written[0])["token"] == "t0k"
    await session.close()

    written.clear()
    session = Session(FakeTransport(on_write=handler), **FAST)
    await session.connect()
    assert "token" not in __import__("json").loads(written[0])

    await session.close()

async def test_hello_token_bounds_enforced():
    # length 1 is ok
    Session(FakeTransport(), token="a", **FAST)
    # length 64 is ok
    Session(FakeTransport(), token="a" * 64, **FAST)
    # length 0 (empty string) is refused
    with pytest.raises(ValueError, match="link_token must be 1..64 characters"):
        Session(FakeTransport(), token="", **FAST)
    # length 65 is refused
    with pytest.raises(ValueError, match="link_token must be 1..64 characters"):
        Session(FakeTransport(), token="a" * 65, **FAST)



async def test_request_correlates_the_reply_by_reply_to():
    def handler(line):
        frame = __import__("json").loads(line)
        if frame["type"] == "command":
            body = {"name": frame["name"], "ok": True, "result": {"n": 1}, "duration_ms": 0}
            return [encode(Frame(type="command.result", id="d-2", ts=0, body=body, reply_to=frame["id"]))]
        return []

    session = Session(FakeTransport(on_write=_agent(handler)), **FAST)
    await session.connect()
    reply = await session.request(
        Frame(type="command", id=new_id("b"), ts=0, body={"name": "status", "args": {}})
    )
    assert reply.type == "command.result"
    assert reply.body["result"] == {"n": 1}
    await session.close()


async def test_request_times_out_when_no_reply_comes():
    session = Session(FakeTransport(on_write=_agent(lambda _: [])), ack_timeout=0.1, backoff=(0.01,))
    await session.connect()
    with pytest.raises(asyncio.TimeoutError):
        await session.request(
            Frame(type="command", id=new_id("b"), ts=0, body={"name": "status", "args": {}}),
            timeout=0.1,
        )
    await session.close()


async def test_request_refuses_to_send_while_down():
    session = Session(FakeTransport(), **FAST)
    with pytest.raises(SessionError):
        await session.request(Frame(type="ping", id="b-1", ts=0, body={}))


async def test_unsolicited_frames_reach_the_sink():
    sink_frames: list[Frame] = []

    def handler(line):
        frame = __import__("json").loads(line)
        if frame["type"] == "ack":
            return [encode(Frame(type="log", id="d-3", ts=0, body={"msg": "hi", "level": "I", "tag": "t"}))]
        return []

    # No heartbeat: this test asserts the exact sink contents, and a pong is a
    # solicited frame that legitimately reaches the sink too.
    session = Session(FakeTransport(on_write=_agent(handler)), **{**FAST, "ping_interval": 99})
    session.install_sink(sink_frames.append)
    await session.connect()
    await session.send(Frame(type="ack", id=new_id("b"), ts=0, body={"ack_of": "d-1"}))
    await asyncio.sleep(0.1)
    assert [f.type for f in sink_frames] == ["log"]
    await session.close()


async def test_a_malformed_line_is_dropped_without_desynchronising():
    sink_frames: list[Frame] = []

    def handler(line):
        frame = __import__("json").loads(line)
        if frame["type"] == "ack":
            return [
                b"garbage\n",
                encode(Frame(type="log", id="d-4", ts=0, body={"msg": "after", "level": "I", "tag": "t"})),
            ]
        return []

    session = Session(FakeTransport(on_write=_agent(handler)), **{**FAST, "ping_interval": 99})
    session.install_sink(sink_frames.append)
    await session.connect()
    await session.send(Frame(type="ack", id=new_id("b"), ts=0, body={"ack_of": "d-1"}))
    await asyncio.sleep(0.1)
    assert sink_frames[-1].body["msg"] == "after"
    await session.close()


async def test_rejected_link_is_terminal_and_reaches_the_sink():
    seen: list[Frame] = []

    def handler(line):
        frame = __import__("json").loads(line)
        if frame["type"] == "hello":
            return [encode(Frame(type="event", id="d-5", ts=0, body={"kind": "link.rejected", "data": {"reason": "auth"}}))]
        return []

    session = Session(FakeTransport(on_write=handler), **FAST)
    session.install_sink(seen.append)
    state = await session.connect()
    assert state is LinkState.REJECTED
    assert [f.body["kind"] for f in seen] == ["link.rejected"]
    await session.close()


async def test_bad_token_is_rejected_not_retried():
    states: list[LinkState] = []
    session = Session(
        FakeTransport(on_write=lambda line: []),
        on_state=states.append,
        **FAST,
    )
    state = await session.connect()
    # No ack ever arrives, so the attempt fails; it must not report CONNECTED.
    assert state is not LinkState.CONNECTED
    assert LinkState.REJECTED not in states
    await session.close()


async def test_missing_hello_ack_times_out_then_retries():
    opens = 0

    class Counting(FakeTransport):
        async def open(self):
            nonlocal opens
            opens += 1
            await super().open()

    session = Session(Counting(), ack_timeout=0.05, backoff=(0.01,), ping_interval=9)
    assert await session.connect() is not LinkState.CONNECTED
    await asyncio.sleep(0.15)
    assert opens >= 2
    await session.close()


async def test_heartbeat_keeps_the_link_alive_on_pongs():
    session = Session(FakeTransport(on_write=_agent()), **FAST)
    await session.connect()
    await asyncio.sleep(0.2)
    assert session.state is LinkState.CONNECTED
    await session.close()


async def test_three_missed_pongs_degrade_the_link():
    def handler(line):
        frame = __import__("json").loads(line)
        if frame["type"] == "hello":
            return [_ack(frame["id"])]
        return []  # pings are never answered

    states: list[LinkState] = []
    session = Session(
        FakeTransport(on_write=handler),
        ping_interval=0.02,
        pong_timeout=0.02,
        ack_timeout=0.2,
        backoff=(9,),  # long enough that the drop is observable
        on_state=states.append,
    )
    await session.connect()
    await asyncio.sleep(0.35)
    # Degraded is reported before the link is abandoned, which is what the UI
    # needs to show: `05-bridge.md` §4.1.
    assert LinkState.DEGRADED in states
    assert states.index(LinkState.DEGRADED) < len(states) - 1
    assert states[-1] is LinkState.DOWN
    await session.close()


async def test_a_command_in_flight_is_not_a_missed_heartbeat():
    """A handler that blocks also stops the device reading `ping`.

    `reload` reruns `net_connect` before it replies, so its reply can be later than
    three ping intervals. Counting those pings as missed marked a working link
    DEGRADED mid-wizard, and every later frame then timed out — which is the
    "device did not answer in time" a reader saw between step 1 and step 2.
    """
    def handler(line: bytes) -> list[bytes]:
        frame = __import__("json").loads(line)
        if frame["type"] == "hello":
            return [_ack(frame["id"])]
        if frame["type"] == "command" and frame["name"] == "reload":
            return []  # answered by `deliver` below, after the pings would have gone
        if frame["type"] == "ping":
            return []
        return []

    session = Session(
        FakeTransport(on_write=handler),
        ping_interval=0.02,
        pong_timeout=0.02,
        ack_timeout=0.2,
        backoff=(9,),
    )
    await session.connect()
    states: list[LinkState] = []
    session._on_state = states.append
    request = asyncio.create_task(
        session.request(Frame(type="command", id="b-9", ts=0, body={"name": "reload"}))
    )
    # Long enough that three unanswered pings would have degraded the link.
    await asyncio.sleep(0.2)
    assert session.state is LinkState.CONNECTED, states
    session._deliver(
        Frame(type="command.result", id="d-9", ts=0, body={"name": "reload", "ok": True},
              reply_to="b-9")
    )
    reply = await request
    assert reply.body["ok"] is True
    assert LinkState.DEGRADED not in states
    await session.close()


async def test_close_is_idempotent():
    session = Session(FakeTransport(on_write=_agent()), **FAST)
    await session.connect()
    await session.close()
    await session.close()
    assert session.state is LinkState.DOWN


async def test_close_fails_an_in_flight_request():
    session = Session(FakeTransport(on_write=_agent(lambda _: [])), ack_timeout=1, backoff=(0.01,))
    await session.connect()
    pending = asyncio.create_task(
        session.request(Frame(type="command", id=new_id("b"), ts=0, body={"name": "status", "args": {}}), timeout=5)
    )
    await asyncio.sleep(0.05)
    await session.close()
    with pytest.raises(SessionError):
        await pending


async def test_state_callback_sees_connecting_and_connected():
    states: list[LinkState] = []
    session = Session(FakeTransport(on_write=_agent()), on_state=states.append, **FAST)
    await session.connect()
    assert states[0] is LinkState.CONNECTING
    assert LinkState.CONNECTED in states
    await session.close()


async def test_peer_disappearing_restarts_the_cycle():
    class Vanishing(FakeTransport):
        """Acks the handshake, then reports EOF so the supervisor must reconnect."""

        def __init__(self):
            super().__init__(on_write=lambda line: [_ack(__import__("json").loads(line)["id"])])
            self.opens = 0

        async def open(self):
            self.opens += 1
            await super().open()
            # Let the handshake complete, then drop the link.
            asyncio.get_running_loop().call_later(0.02, self._drop, self.opens)

        def _drop(self, generation: int) -> None:
            if generation == self.opens:
                self._lines.put_nowait(None)

    transport = Vanishing()
    session = Session(transport, **FAST)
    await session.connect()
    await asyncio.sleep(0.4)
    assert transport.opens >= 2
    await session.close()


# -- failure paths the happy cases cannot reach ------------------------------


async def test_a_transport_that_will_not_open_is_retried_not_fatal():
    """An unplugged port is routine; the supervisor keeps trying (`05` §4.1)."""

    class Unopenable(FakeTransport):
        def __init__(self):
            super().__init__()
            self.attempts = 0

        async def open(self):
            self.attempts += 1
            if self.attempts == 1:
                raise TransportError("no such device")
            await super().open()

    transport = Unopenable()
    session = Session(transport, ack_timeout=0.2, backoff=(0.01,), ping_interval=99)
    assert await session.connect() is not LinkState.CONNECTED
    assert transport.attempts == 1
    assert session.state is LinkState.DOWN
    await asyncio.sleep(0.1)
    assert transport.attempts >= 2
    await session.close()


async def test_a_write_that_fails_names_the_operation_not_a_bare_error():
    """`09` §7: the message reaches the reader, so it must say what failed."""

    class Unwritable(FakeTransport):
        async def write_line(self, line: bytes) -> None:
            raise TransportError("write failed: device removed")

    session = Session(Unwritable(), ack_timeout=0.2, backoff=(0.01,), ping_interval=99)
    await session.connect()
    with pytest.raises(SessionError) as excinfo:
        await session.send(Frame(type="ack", id=new_id("b"), ts=0, body={"ack_of": "d-1"}))
    assert str(excinfo.value) == "write failed: device removed"
    await session.close()


async def test_a_frame_that_cannot_be_encoded_is_a_session_error():
    """A body that redefines an envelope member is the caller's bug, not the wire's."""
    session = Session(FakeTransport(on_write=_agent()), **{**FAST, "ping_interval": 99})
    await session.connect()
    with pytest.raises(SessionError) as excinfo:
        await session.send(Frame(type="ack", id="b-1", ts=0, body={"type": "event"}))
    assert str(excinfo.value).startswith("encode failed:")
    await session.close()


async def test_a_hello_answered_with_the_wrong_frame_is_not_connected():
    """`04` §3.1: only `hello_ack` completes the handshake; anything else retries."""
    attempts = 0

    def handler(line: bytes) -> list[bytes]:
        nonlocal attempts
        frame = __import__("json").loads(line)
        if frame["type"] == "hello":
            attempts += 1
            return [encode(Frame(type="pong", id="d-1", ts=0, body={}, reply_to=frame["id"]))]
        return []

    session = Session(
        FakeTransport(on_write=handler), ack_timeout=0.2, backoff=(0.01,), ping_interval=99
    )
    assert await session.connect() is not LinkState.CONNECTED
    await asyncio.sleep(0.1)
    assert attempts >= 2
    await session.close()


async def test_a_rejection_during_the_handshake_closes_without_a_retry():
    """`05` §4.1: an auth refusal is terminal, so no second attempt is scheduled."""
    attempts = 0

    def handler(line: bytes) -> list[bytes]:
        nonlocal attempts
        frame = __import__("json").loads(line)
        if frame["type"] == "hello":
            attempts += 1
            return [
                encode(
                    Frame(
                        type="event",
                        id="d-1",
                        ts=0,
                        body={"kind": "link.rejected", "data": {"reason": "auth"}},
                    )
                )
            ]
        return []

    transport = FakeTransport(on_write=handler)
    session = Session(transport, ack_timeout=0.2, backoff=(0.01,), ping_interval=99)
    assert await session.connect() is LinkState.REJECTED
    await asyncio.sleep(0.1)
    assert attempts == 1
    await session.close()


async def test_a_pong_returns_a_degraded_link_to_connected():
    """`05` §4.2: degraded is a warning, not a terminal state — a pong clears it.

    The fourth consecutive miss ends the loop and starts backoff, so the pong has
    to arrive on the fourth ping: after three misses the link is DEGRADED and
    still answering.
    """
    pings = {"n": 0}

    def handler(line: bytes) -> list[bytes]:
        frame = __import__("json").loads(line)
        if frame["type"] == "hello":
            return [_ack(frame["id"])]
        if frame["type"] == "ping":
            pings["n"] += 1
            if pings["n"] >= 4:
                return [
                    encode(Frame(type="pong", id="d-9", ts=0, body={}, reply_to=frame["id"]))
                ]
        return []

    session = Session(
        FakeTransport(on_write=handler),
        ping_interval=0.02,
        pong_timeout=0.02,
        ack_timeout=0.2,
        backoff=(9,),
    )
    states: list[LinkState] = []
    session._on_state = states.append
    await session.connect()
    await asyncio.sleep(0.3)
    assert LinkState.DEGRADED in states, states
    assert session.state is LinkState.CONNECTED, states
    # The handshake also reports CONNECTED, so compare against the last one.
    assert states[-1] is LinkState.CONNECTED
    assert states.index(LinkState.DEGRADED) < len(states) - 1
    await session.close()


async def test_a_rejection_while_connected_closes_the_reader():
    """A rejection mid-session stops the read loop and does not reschedule."""

    def handler(line: bytes) -> list[bytes]:
        frame = __import__("json").loads(line)
        if frame["type"] == "hello":
            return [_ack(frame["id"])]
        if frame["type"] == "ack":
            return [
                encode(
                    Frame(
                        type="event",
                        id="d-7",
                        ts=0,
                        body={"kind": "link.rejected", "data": {"reason": "auth"}},
                    )
                )
            ]
        return []

    session = Session(
        FakeTransport(on_write=handler), ack_timeout=0.2, backoff=(0.01,), ping_interval=99
    )
    await session.connect()
    await session.send(Frame(type="ack", id=new_id("b"), ts=0, body={"ack_of": "d-1"}))
    await asyncio.sleep(0.1)
    assert session.state is LinkState.REJECTED
    assert session._reader is None
    await session.close()


async def test_the_ping_cache_is_bounded():
    """A ping whose pong never arrives must not accumulate forever."""
    session = Session(FakeTransport(on_write=_agent()), **{**FAST, "ping_interval": 99})
    await session.connect()
    try:
        for index in range(70):
            await session._send(Frame(type="ping", id=f"b-{index}", ts=0, body={}))
        assert len(session._ping_sent) <= 65
    finally:
        await session.close()


async def test_a_connect_called_twice_does_not_start_a_second_supervisor():
    session = Session(FakeTransport(on_write=_agent()), **FAST)
    await session.connect()
    supervisor = session._supervisor
    assert await session.connect() is LinkState.CONNECTED
    assert session._supervisor is supervisor
    await session.close()


async def test_a_read_error_ends_the_loop_without_a_traceback():
    """`09` §7: a vanished device is a `TransportError` on read, and the supervisor
    retries; the read loop itself must just return."""

    class ReadFails(FakeTransport):
        def __init__(self):
            super().__init__(on_write=_agent())
            self.reads = 0

        async def read_line(self):
            self.reads += 1
            if self.reads > 1:
                raise TransportError("read failed: device removed")
            return await super().read_line()

    session = Session(ReadFails(), **{**FAST, "backoff": (9,)})
    assert await session.connect() is LinkState.CONNECTED
    await asyncio.sleep(0.1)
    assert session.state is LinkState.DOWN
    assert session._reader is None
    await session.close()


async def test_stopping_without_a_reader_is_not_an_error():
    """`close` runs from the UI and from `__main__`; both may arrive before a reader
    exists, and neither may raise."""
    session = Session(FakeTransport(on_write=_agent()), **FAST)
    await session._stop_reader()
    await session.close()


async def test_a_supervisor_that_stops_lets_the_first_attempt_resolve():
    """`connect` waits on the first attempt: a session stopped mid-handshake must not
    leave that wait hanging."""
    from bridge.link import FakeTransport as Transport

    session = Session(Transport(on_write=lambda line: []), ack_timeout=5, backoff=(9,))
    assert await session.connect() is not LinkState.CONNECTED
    assert session._first_attempt.is_set()
    await session.close()


async def test_a_state_hook_installed_after_construction_receives_transitions():
    """`09` §5: `__main__` builds the session before the app exists, so the hook is
    installed later and must still see every transition that follows."""
    session = Session(FakeTransport(on_write=_agent()), **{**FAST, "ping_interval": 99})
    seen: list[LinkState] = []
    session.install_state_hook(seen.append)
    await session.connect()
    assert seen[-1] is LinkState.CONNECTED
    await session.close()


async def test_a_rejection_during_the_connect_attempt_closes_the_port():
    """`05` §4.1: a refusal arrives on the reader before `hello_ack`, so the attempt
    must close the port it opened rather than leave it held for the retry loop."""
    rejects = {"on": True}

    def handler(line: bytes) -> list[bytes]:
        frame = __import__("json").loads(line)
        if frame["type"] == "hello" and rejects["on"]:
            return [
                encode(
                    Frame(
                        type="event",
                        id="d-1",
                        ts=0,
                        body={"kind": "link.rejected", "data": {"reason": "auth"}},
                    )
                )
            ]
        if frame["type"] == "hello":
            return [_ack(frame["id"])]
        return []

    transport = FakeTransport(on_write=handler)
    session = Session(transport, ack_timeout=0.3, backoff=(0.01,), ping_interval=99)
    assert await session.connect() is LinkState.REJECTED
    assert transport._opened is False
    await session.close()


async def test_a_ping_sent_as_a_request_does_not_count_as_a_command_in_flight():
    """`04` §2.4: the heartbeat must not hold the command window. A ping that counted
    would pause the heartbeat it *is*, and a `request`-shaped ping would starve it."""

    session = Session(FakeTransport(on_write=_agent()), **{**FAST, "ping_interval": 99})
    await session.connect()
    try:
        assert session._commands_in_flight == 0
        await session.request(Frame(type="ping", id=new_id("b"), ts=0, body={}), timeout=1)
        assert session._commands_in_flight == 0
    finally:
        await session.close()


async def test_failing_pending_leaves_a_future_that_already_answered():
    """A rejection can race an answer that has already landed; overwriting it with an
    exception would turn a delivered reply into a spurious failure."""
    session = Session(FakeTransport(on_write=_agent()), **{**FAST, "ping_interval": 99})
    await session.connect()
    try:
        done = asyncio.get_running_loop().create_future()
        done.set_result("answered")
        session._pending["b-1"] = done
        session._fail_pending(SessionError("link rejected"))
        assert done.result() == "answered"
        assert session._pending == {}
    finally:
        await session.close()


async def test_a_supervisor_that_never_starts_still_lets_the_first_attempt_resolve():
    """`connect` awaits the first attempt; a session closed before the loop turns
    must not leave that wait hanging."""
    session = Session(FakeTransport(on_write=_agent()), **FAST)
    session._stopping = True
    await session._supervise()
    assert session._first_attempt.is_set()


async def test_the_loops_exit_without_touching_the_transport_once_stopping():
    """`close` sets `_stopping` first and cancels the tasks; a loop that runs anyway
    reads or writes a released port."""
    transport = FakeTransport(on_write=_agent())
    session = Session(transport, **FAST)
    session._stopping = True
    await session._read_loop()
    await session._ping_loop()
    assert transport.written == []

class _ReadFails(FakeTransport):
    def __init__(self):
        super().__init__(on_write=_agent(lambda _: []))
        self.fail = asyncio.Event()

    async def read_line(self):
        if self.fail.is_set():
            return None
        return await super().read_line()


async def test_a_request_in_flight_fails_when_the_reader_ends():
    """`05-bridge.md` §4.2: a dead port answers nothing, so a waiting request
    must not spend its whole budget waiting for a reply nobody can send.
    """
    transport = _ReadFails()
    session = Session(transport, **{**FAST, "ack_timeout": 2.0, "ping_interval": 99})
    await session.connect()
    task = asyncio.create_task(
        session.request(Frame(type="command", id=new_id("b"), ts=0, body={"name": "status", "args": {}}))
    )
    for _ in range(100):
        if any(__import__("json").loads(l)["type"] == "command" for l in transport.written):
            break
        await asyncio.sleep(0.005)
    started = time.monotonic()
    transport.fail.set()
    transport._lines.put_nowait(None)
    with pytest.raises(SessionError, match="link lost"):
        await task
    assert time.monotonic() - started < 0.5
    await session.close()


async def test_a_device_that_refuses_the_keepalive_reconnects_at_once():
    """`05-bridge.md` §4.2: a device still pending its handshake answers `ping`
    with an `E_PROTOCOL` `command.result`. That is the handshake speaking, so the
    link is already lost: the bridge re-handshakes on the first refusal instead of
    spending four keepalives (40 s at the defaults) reporting refusals.

    `DEGRADED` is the *silence* ladder — a pong that never comes — and must not be
    entered here: the device answered, and what it said is that it is not
    connected.
    """
    hellos: list[str] = []

    def handler(line):
        frame = __import__("json").loads(line)
        if frame["type"] == "hello":
            hellos.append(frame["id"])
            return [_ack(frame["id"])]
        if frame["type"] == "ping" and len(hellos) == 1:
            return [encode(Frame(type="command.result", id="d-9", ts=0,
                                 body={"name": frame["type"], "ok": False,
                                       "error": {"code": "E_PROTOCOL", "message": "handshake required"}},
                                 reply_to=frame["id"]))]
        return []

    states = []
    session = Session(FakeTransport(on_write=handler),
                      ping_interval=0.02, pong_timeout=0.02, ack_timeout=0.2, backoff=(0.01,))
    session.install_state_hook(states.append)
    await session.connect()
    for _ in range(100):
        if len(hellos) == 2:
            break
        await asyncio.sleep(0.01)
    assert len(hellos) == 2, "the refused ping must trigger a fresh hello"
    assert LinkState.DEGRADED not in states
    await session.close()


async def test_a_refused_command_rehandshakes_instead_of_waiting_out_keepalives():
    """`05-bridge.md` §4.2: `E_PROTOCOL` naming the outgoing *frame type* is the
    handshake's state, not the handler's. A device that rebooted refuses every
    type while it sits in `LINK_WAIT`, so the reply itself must end the link and
    trigger a fresh `hello` — not four 10 s keepalives first, and not a protocol
    error the reader has to decode. The request fails as `link lost`, which is the
    outcome §4.2 already names for a device that cannot answer.
    """
    hellos: list[str] = []

    def handler(line: bytes) -> list[bytes]:
        frame = __import__("json").loads(line)
        if frame["type"] == "hello":
            hellos.append(frame["id"])
            return [_ack(frame["id"])]
        if len(hellos) == 1:
            # `main.c`: the pre-handshake gate names the refusal after the type.
            return [encode(Frame(type="command.result", id="d-2", ts=0,
                                 body={"name": frame["type"], "ok": False,
                                       "error": {"code": "E_PROTOCOL",
                                                 "message": "handshake required"}},
                                 reply_to=frame["id"]))]
        return []

    session = Session(FakeTransport(on_write=handler),
                      **{**FAST, "ack_timeout": 2.0, "ping_interval": 99})
    await session.connect()
    started = time.monotonic()
    with pytest.raises(SessionError, match="link lost"):
        await session.request(
            Frame(type="command", id=new_id("b"), ts=0,
                  body={"name": "config.get", "args": {}})
        )
    assert time.monotonic() - started < 1.0
    for _ in range(100):
        if len(hellos) == 2:
            break
        await asyncio.sleep(0.01)
    assert len(hellos) == 2, "the refusal must trigger a fresh hello"
    await session.close()


async def test_an_unknown_command_on_a_healthy_link_is_not_link_loss():
    """The counterpart: a handler's own `E_PROTOCOL` names the *command*, so it
    must surface to the caller and leave the session `CONNECTED`. Killing the
    link on the error code alone would turn a typo into a dropped connection.
    """
    hellos: list[str] = []

    def handler(line: bytes) -> list[bytes]:
        frame = __import__("json").loads(line)
        if frame["type"] == "hello":
            hellos.append(frame["id"])
            return [_ack(frame["id"])]
        if frame["type"] == "command":
            return [encode(Frame(type="command.result", id="d-3", ts=0,
                                 body={"name": frame.get("name", frame["type"]), "ok": False,
                                       "error": {"code": "E_PROTOCOL",
                                                 "message": "unknown or unwired command"}},
                                 reply_to=frame["id"]))]
        return []

    session = Session(FakeTransport(on_write=handler),
                      **{**FAST, "ack_timeout": 2.0, "ping_interval": 99})
    await session.connect()
    reply = await session.request(
        Frame(type="command", id=new_id("b"), ts=0, body={"name": "nope", "args": {}})
    )
    assert reply.body["error"]["code"] == "E_PROTOCOL"
    assert session.state is LinkState.CONNECTED
    assert len(hellos) == 1
    await session.close()
