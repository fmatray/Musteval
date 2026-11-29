"""`qr.make` on the bridge side: the clickable line, the two-tab modal, and reopen.

The device builds the payload (`tools/qr.md`); the bridge draws it. These tests cover
the half that only the bridge can get wrong: writing a line whose link works, keeping
the payload after the modal closes, and saying so rather than drawing a code no phone
could read.
"""

from __future__ import annotations

import json

import pytest
import segno
from segno import writers

from bridge import qr
from bridge.client.session import Session
from bridge.link import FakeTransport
from bridge.protocol import Frame, encode
from bridge.ui.app import QR_RETAINED, BridgeApp
from bridge.ui.modals import ConfirmPrompt, QrModal
from bridge.ui.render import qr_result_line


def _device(overrides: dict[str, object] | None = None):
    """A device that answers the frames the app sends on connect."""

    def reply(line: bytes) -> list[bytes]:
        frame = json.loads(line)
        kind = frame.get("type")
        if kind == "hello":
            return [
                encode(
                    Frame(
                        type="hello_ack",
                        id="d-1",
                        ts=0,
                        body={"session_id": "s1", "device": {"fw": "test"}},
                    )
                )
            ]
        if kind == "command" and frame.get("name") == "status":
            return [
                encode(Frame(type="command_result", id=frame["id"], ts=0,
                             body={"name": "status", "ok": True, "result": {}}))
            ]
        return []

    return reply


def _text(app) -> str:
    return "\n".join(str(line.text) for line in app.query_one("#chat-log").lines)


async def _ready(pilot, app) -> None:
    for _ in range(120):
        if app.query_one("#chat-log"):
            await pilot.pause(0.05)
            return
        await pilot.pause(0.02)


async def _run(reply, body):
    session = Session(FakeTransport(on_write=reply), ack_timeout=1, ping_interval=99)
    app = BridgeApp(session)
    async with app.run_test() as pilot:
        await _ready(pilot, app)
        try:
            await body(app, pilot)
        finally:
            await session.close()


async def _await_screen(pilot, app, kind) -> None:
    for _ in range(120):
        if isinstance(app.screen, kind):
            await pilot.pause(0.05)
            return
        await pilot.pause(0.02)
    raise AssertionError(f"{kind.__name__} never opened; screen is {app.screen!r}")


def _result(call_id: str = "call_1", kind: str = "url", payload: str = "https://e.co",
            ok: bool = True) -> Frame:
    body: dict[str, object] = {
        "run_id": "r-1",
        "round": 1,
        "call_id": call_id,
        "tool": "qr.make",
        "ok": ok,
        "result": {"type": kind, "payload": payload, "bytes": len(payload.encode())},
        "duration_ms": 3,
    }
    if not ok:
        body.pop("result")
        body["error"] = {"code": "E_TOOL", "message": "url is missing"}
    return Frame(type="agent.tool_result", id="d-9", ts=0, body=body)


# --- the module ------------------------------------------------------------


def test_the_payload_is_drawn_as_half_blocks():
    drawn = qr.encode("https://example.com")
    assert drawn is not None
    assert "█" in drawn.plain
    # Half blocks are the point: two module rows per text row, so a 25-module code
    # with a two-module border is 29 rows and lands in 15 lines rather than 29.
    lines = drawn.plain.splitlines()
    assert {len(line) for line in lines} == {29}
    assert len(lines) == 15


def test_the_drawing_is_high_contrast_dark_on_light():
    """The symbol is dark modules on a light field. `segno`'s own terminal writer
    paints a light module as a blank, so the field takes the terminal background and a
    dark theme yields a white-on-black code — a different symbol to many decoders."""
    drawn = qr.encode("https://example.com")
    styles = {str(span.style) for span in drawn.spans}
    assert styles == {"black on white", "white on white"}
    # The quiet zone is the light field, so its cells carry the light style.
    assert str(drawn.style) == ""
    assert drawn.plain.splitlines()[0].strip() == ""


def test_the_drawing_is_the_encoder_matrix_and_nothing_else():
    """A mis-drawn code looks perfectly plausible and never scans, so the drawing is
    rebuilt from its own glyphs and compared module for module with the encoder's
    matrix. Half blocks are the only thing this test does not take on trust."""
    payload = "https://example.com"
    lines = qr.encode(payload).plain.splitlines()
    code = segno.make(payload, error="m")
    size = code.symbol_size(border=0)[0]
    border = 2

    rebuilt: list[list[bool]] = []
    for line in lines:
        # A filled half block is a dark module: `▀` is the upper one, `▄` the lower.
        rebuilt.append([ch in "█▀" for ch in line])
        rebuilt.append([ch in "█▄" for ch in line])
    rebuilt = rebuilt[: size + 2 * border]

    # `matrix_iter` yields 1 for a dark module and 0 for a light one: the quiet zone
    # it fills in is light, and a finder pattern's edge row is dark.
    expected = [
        [cell == 1 for cell in row]
        for row in writers.matrix_iter(code.matrix, (size, size), scale=1, border=border)
    ]
    assert rebuilt == expected


def test_a_payload_no_code_can_hold_is_not_drawn():
    """`tools/qr.md` §Errors: the device refuses above 2 953 bytes. The bridge keeps
    the same bound so a payload from an older device does not reach `segno` at all."""
    assert qr.encode("x" * (qr.MAX_PAYLOAD_BYTES + 1)) is None
    # The ceiling itself is drawable, at the error level that holds it.
    assert qr.encode("x" * qr.MAX_PAYLOAD_BYTES) is not None


def test_a_short_payload_gets_the_stronger_error_level_and_a_long_one_the_weaker():
    """`M` holds 2 331 bytes, `L` holds the rest up to the ceiling. Both arms exist so
    that a short payload is not needlessly fragile and a long one is not refused."""
    assert qr._code("hello").error == "M"
    assert qr._code("x" * 2400).error == "L"


def test_a_payload_the_encoder_fails_on_is_not_drawn(monkeypatch):
    """`segno` raising on a payload inside its own capacity is a bug, but the renderer
    must answer with the raw-data fallback rather than an exception that blanks the
    modal. Forced here because the real condition is unreachable by construction."""
    monkeypatch.setattr(qr.segno, "make", _raiser)
    assert qr.encode("hello") is None


def _raiser(*_args, **_kwargs):
    raise ValueError("encoder refused")


def test_the_byte_count_is_what_bounds_a_payload_not_its_length():
    """A payload of 1 000 two-byte characters is 2 000 bytes, and the bound is bytes
    because that is what a code's capacity counts."""
    assert qr.MAX_PAYLOAD_BYTES == 2953
    two_byte = "é" * 1500
    assert len(two_byte) == 1500 and len(two_byte.encode()) == 3000
    assert qr.encode(two_byte) is None


# --- the chat line ---------------------------------------------------------


def test_a_qr_result_line_carries_a_clickable_span_with_its_call_id():
    line = qr_result_line(_result("call_7").body, "call_7")
    spans = [
        run for run in line.spans if run.style is not None and run.style.meta
    ]
    assert len(spans) == 1, "one clickable span, not a line of them"
    assert spans[0].style.meta["@click"] == "app.show_qr('call_7')"
    assert line.plain[spans[0].start : spans[0].end] == "show QR"
    # The reader still learns what was made and how big it is.
    assert "url" in line.plain and "bytes" in line.plain


# --- the app ---------------------------------------------------------------


async def test_a_qr_result_is_written_as_a_link_and_opens_the_modal():
    async def body(app, pilot):
        app._on_agent_tool_result(_result("call_1", "vcard", "BEGIN:VCARD\r\nEND:VCARD\r\n"))
        await pilot.pause(0.05)
        assert "show QR" in _text(app)
        # The payload is not dumped into the conversation: the modal holds it.
        assert "BEGIN:VCARD" not in _text(app)
        app.action_show_qr("call_1")
        await _await_screen(pilot, app, QrModal)
        assert app.screen.payload == "BEGIN:VCARD\r\nEND:VCARD\r\n"
        assert app.screen.kind == "vcard"

    await _run(_device(), body)


async def test_a_successful_qr_result_opens_the_modal_by_itself():
    """`05` §5.10: the code is the answer, so the reader should not have to click for
    it. The chat line is still written, because it is the way back after a close."""
    async def body(app, pilot):
        app._on_agent_tool_result(_result("call_1", "url", "https://example.com/abc"))
        await _await_screen(pilot, app, QrModal)
        assert app.screen.payload == "https://example.com/abc"
        assert app.screen.kind == "url"
        assert any("show QR" in strip.text for strip in app.query_one("#chat-log").lines)

    await _run(_device(), body)


async def test_a_qr_result_does_not_open_over_another_modal():
    """`05` §5.10: a reader mid-answer keeps the keys. The line is still written, so
    the code is one click away rather than lost."""
    async def body(app, pilot):
        app.push_screen(ConfirmPrompt("Delete task 1?"))
        await _await_screen(pilot, app, ConfirmPrompt)
        app._on_agent_tool_result(_result("call_1", "url", "https://example.com/abc"))
        await pilot.pause(0.1)
        assert isinstance(app.screen, ConfirmPrompt)
        assert any("show QR" in strip.text for strip in app.query_one("#chat-log").lines)

    await _run(_device(), body)


async def test_clicking_the_span_opens_the_modal():
    """The span's `@click` meta has to survive `RichLog`'s render and reach the app
    action. Every other test here calls `action_show_qr` directly, so a link that
    rendered but could not be clicked would pass all of them."""
    async def body(app, pilot):
        app._on_agent_tool_result(_result("call_1", "url", "https://example.com/abc"))
        # The success above opened the modal by itself; close it so the click is what
        # opens the next one, and the click is then the only thing under test.
        await _await_screen(pilot, app, QrModal)
        app.screen.action_cancel()
        await pilot.pause(0.05)
        log = app.query_one("#chat-log")
        strip = log.lines[-1]
        col = 0
        for seg in strip:
            if getattr(getattr(seg, "style", None), "meta", None):
                break
            col += len(seg.text)
        else:
            pytest.fail("no clickable span on the result line")
        log.scroll_end(animate=False)
        await pilot.pause(0.05)
        # Fewer lines than rows leaves the log top-aligned, so the row is the line's
        # index minus where the view is scrolled, not the pane's bottom edge.
        row = log.region.y + len(log.lines) - 1 - log.scroll_offset.y
        await pilot.click(offset=(log.region.x + col + 2, row))
        await _await_screen(pilot, app, QrModal)

    await _run(_device(), body)


async def test_the_code_is_drawn_at_its_full_width_inside_the_box():
    """`17` §4: a code that is clipped does not scan, and `TabbedContent` reports no
    intrinsic width — so the box has to be sized from the drawing. It was not, and
    the modal opened as a one-column sliver with the code invisible."""
    async def body(app, pilot):
        app._on_agent_tool_result(_result("call_1", "url", "https://example.com/abc"))
        app.action_show_qr("call_1")
        await _await_screen(pilot, app, QrModal)
        code = app.screen.query_one("#qr-code")
        drawn = app.screen._code
        width = drawn.plain.index("\n")
        # The drawing is not wrapped and not clipped: the widget is as wide as it.
        assert code.size.width >= width
        assert code.size.height >= drawn.plain.count("\n")
        # And the tabs holding it are visible, not a zero-width bar.
        assert app.screen.query_one("#qr-tabs").size.width >= width

    await _run(_device(), body)


async def test_the_modal_opens_again_after_it_is_closed():
    """`05` §5.10: the chat line stays and its payload is retained, so closing the
    modal is not the end of the code."""
    async def body(app, pilot):
        app._on_agent_tool_result(_result("call_1"))
        await _await_screen(pilot, app, QrModal)
        app.screen.action_cancel()
        await pilot.pause(0.05)
        assert not isinstance(app.screen, QrModal)
        app.action_show_qr("call_1")
        await _await_screen(pilot, app, QrModal)

    await _run(_device(), body)


async def test_a_forgotten_code_is_reported_rather_than_silently_ignored():
    """The line still looks like a link after the map has dropped its payload, so a
    click that did nothing would read as a broken terminal."""
    async def body(app, pilot):
        app.action_show_qr("never-seen")
        await pilot.pause(0.05)
        assert "no longer held" in _text(app)
        assert not isinstance(app.screen, QrModal)

    await _run(_device(), body)


async def test_only_the_newest_codes_are_retained():
    async def body(app, pilot):
        for index in range(QR_RETAINED + 3):
            app._on_agent_tool_result(_result(f"call_{index}"))
        assert len(app._qr) == QR_RETAINED
        assert "call_0" not in app._qr
        assert f"call_{QR_RETAINED + 2}" in app._qr
        # The surviving ones still open, so eviction dropped the right end.
        app.action_show_qr(f"call_{QR_RETAINED + 2}")
        await _await_screen(pilot, app, QrModal)

    await _run(_device(), body)


async def test_a_refused_qr_call_stays_an_error_line():
    """`04` §3.13: a failed call carries `error` and no `result`. A link to a payload
    that does not exist would be worse than the sentence naming the refusal."""
    async def body(app, pilot):
        app._on_agent_tool_result(_result(ok=False))
        await pilot.pause(0.05)
        assert "show QR" not in _text(app)
        assert "E_TOOL" in _text(app)
        assert app._qr == {}

    await _run(_device(), body)


async def test_a_successful_result_without_a_payload_is_not_a_link():
    """A device that answered `ok` with a shape this bridge does not know must not
    produce a link to `None`; the generic result line is the honest fallback."""
    async def body(app, pilot):
        frame = _result("call_1")
        frame.body["result"] = {"type": "url", "bytes": 4}
        app._on_agent_tool_result(frame)
        await pilot.pause(0.05)
        assert "show QR" not in _text(app)
        assert app._qr == {}

    await _run(_device(), body)


# --- the modal -------------------------------------------------------------


async def test_the_modal_shows_the_code_and_the_raw_text_in_two_tabs():
    async def body(app, pilot):
        app.push_screen(QrModal("tel:+15551234567", "phone"))
        await _await_screen(pilot, app, QrModal)
        modal = app.screen
        assert str(modal.query_one("#qr-raw").content) == "tel:+15551234567"
        drawn = str(modal.query_one("#qr-code").content)
        assert "█" in str(drawn)
        # The code is the default tab: a reader who clicked `show QR` asked for it.
        assert modal.query_one("#qr-tabs").active == "qr-tab-code"

    await _run(_device(), body)


async def test_a_payload_too_wide_for_the_pane_is_explained_not_drawn():
    """A code wider than the terminal wraps, its finder patterns stop lining up, and
    it never scans. Saying so beats a drawing that looks correct."""
    async def body(app, pilot):
        # A payload that is drawable but wide: 1 200 bytes is well past a 60-column
        # terminal's capacity, and still inside the 2 953-byte ceiling.
        payload = "https://example.com/" + "a" * 1200
        assert qr.encode(payload) is not None
        modal = QrModal(payload, "url")
        app.push_screen(modal)
        await _await_screen(pilot, app, QrModal)
        shown = str(modal.query_one("#qr-code").content)
        assert "does not scan" in shown
        assert "█" not in shown
        assert str(modal.query_one("#qr-raw").content) == payload

    await _run(_device(), body)


async def test_a_payload_the_encoder_refuses_is_explained_not_drawn(monkeypatch):
    """A device that did not enforce the ceiling can still send a payload past it
    (`tools/qr.md` §Errors), so the modal must answer for a `None` code as firmly as
    for one that is merely too wide: the explanation, and the raw text beside it."""
    monkeypatch.setattr(qr, "encode", lambda payload, **_: None)

    async def body(app, pilot):
        modal = QrModal("x" * 4000, "text")
        app.push_screen(modal)
        await _await_screen(pilot, app, QrModal)
        shown = str(modal.query_one("#qr-code").content)
        assert "too large to draw" in shown
        assert str(modal.query_one("#qr-raw").content) == "x" * 4000

    await _run(_device(), body)
