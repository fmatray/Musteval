"""The `bridge/ui/app.py` arms the rest of the UI suite never reaches.

`09-bridge.md` §6 keeps `textual` out of the tests, so every case here drives the
real app through `_run` and asserts what a reader would see: a chat line, a frame
on the wire, or a pane that did not change. Each docstring says which caller in
the running bridge reaches the arm, because a branch no caller can reach is a
branch the gate should not be paying for.
"""

from __future__ import annotations

import asyncio
import json

import pytest

from bridge.protocol import reset_ids
from bridge.tests.test_ui_app import (
    _await_chat,
    _await_screen,
    _device,
    _result,
    _run,
    _text,
)
from bridge.client.session import SessionError
from bridge.ui import modals
from bridge.ui.app import ChatScreen, FilesScreen


@pytest.fixture(autouse=True)
def _ids():
    reset_ids()
    yield
    reset_ids()


def _frames(app) -> list[dict]:
    return [json.loads(line) for line in app.session._transport.written]  # type: ignore[attr-defined]

# -- the transcript cap ------------------------------------------------------


async def test_the_transcript_drops_its_oldest_line_past_the_cap():
    """`ChatScreen._record`'s `del self.transcript[:overflow]`: `/export` writes the
    transcript, and `RichLog.max_lines` is the cap it tracks. A session longer than
    the cap must not grow the bridge without limit."""

    from bridge.ui.app import EXPORT_MAX_LINES

    async def body(app, pilot):
        chat = app.query_one("#chat", ChatScreen)
        for index in range(EXPORT_MAX_LINES + 3):
            chat._record(f"line {index}")
        assert len(chat.transcript) == EXPORT_MAX_LINES
        assert chat.transcript[0] == f"line 3"
        assert chat.transcript[-1] == f"line {EXPORT_MAX_LINES + 2}"

    await _run(_device(), body)


# -- Tab with a ghost suggestion and no candidate list ----------------------


async def test_accepting_a_suggestion_with_no_candidates_advances_the_cursor():
    """`action_accept_completion`'s `if field._suggestion and field.cursor_at_end`:
    the candidate list can be dismissed while the input's own history suggestion
    survives, and Tab then takes that suggestion rather than moving focus (which
    would drop the next keystroke into the log)."""

    async def body(app, pilot):
        chat = app.query_one("#chat", ChatScreen)
        field = chat._input()
        field.value = "/he"
        field.cursor_position = 2
        await pilot.pause(0.05)
        # Esc closes the list and leaves the ghost suggestion in place.
        await pilot.press("escape")
        await pilot.pause(0.05)
        assert chat._candidates == []
        field.action_end()
        await pilot.pause(0.02)
        assert field._suggestion is not None, "the ghost must be there to accept"
        chat.action_accept_completion()
        await pilot.pause(0.05)
        assert field.value == "/help"

    await _run(_device(), body)

async def test_ctrl_r_on_mqtt_refetches_the_status():
    """`MqttScreen.action_refetch` sends `mqtt.status` without going through the
    command parser: `/mqtt` has no verb for "again"."""

    async def body(app, pilot):
        app.action_show("mqtt")
        await pilot.pause(0.05)
        before = len(_frames(app))
        app.query_one("#mqtt").action_refetch()  # type: ignore[attr-defined]
        for _ in range(60):
            if any(f.get("name") == "mqtt.status" for f in _frames(app)[before:]):
                break
            await pilot.pause(0.02)
        assert any(f.get("name") == "mqtt.status" for f in _frames(app)[before:])

    await _run(_device(), body)


# -- Ctrl+E on the Files cursor is a file, not a directory ------------------


async def test_ctrl_e_on_a_directory_does_not_read_it():
    """`edit_file`'s `if chosen is None or chosen[1] != "file": return`: a directory
    has no text to edit, and `sandbox.read` on one is a refusal the reader did not
    ask for. The cursor's kind decides, not the key."""

    async def body(app, pilot):
        from bridge.tests.test_ui_files import _open_files, _select

        app.action_show("files")
        await _open_files(pilot, app)
        from bridge.tests.test_ui_files import _select
        _select(app.query_one(FilesScreen), "runs")
        before = len(_frames(app))
        await app.edit_file()
        await pilot.pause(0.05)
        assert not [
            f for f in _frames(app)[before:] if f.get("name") == "sandbox.read"
        ]

    await _run(_device(), body)

async def _none_reply(*args, **kwargs):
    return None

async def _refuse(name, *args, **kwargs):
    from bridge.protocol import Frame
    from bridge.link.frames import failure

    raise SessionError("the link went away")


# -- a refused `context.compact` -------------------------------------------


async def test_a_compact_refusal_that_is_not_busy_says_the_history_is_unchanged():
    """`_compact`'s `else` under `if note == "refused (E_BUSY)"`: a refusal leaves
    the history untouched, and saying so stops a reader assuming the conversation
    is already shorter."""

    async def body(app, pilot):
        async def confirm(_screen):
            return True

        app.push_screen_wait = confirm  # type: ignore[method-assign]
        await app._compact([])
        assert "the conversation is unchanged" in _text(app)
        # A refusal must not also print a summary line.
        assert "summarised" not in _text(app)

    def reply(line: bytes) -> list[bytes]:
        # The shared double answers `context.compact` successfully, which is the one
        # path that never reaches this branch; refuse it with a non-`E_BUSY` code.
        frame = json.loads(line)
        if frame.get("name") == "context.compact":
            return [_result(frame, "context.compact",
                            {"code": "E_IO", "message": "storage refused"}, ok=False)]
        return _device()(line)

    await _run(reply, body)


# -- the second `/wifi edit` picker, dismissed ------------------------------


async def test_cancelling_the_second_wifi_picker_says_so():
    """`_wifi_edit_one`'s `if choice is None`: Esc on the verb picker writes nothing,
    and the reader needs to know the network was not touched."""

    async def body(app, pilot):
        app.submit("/wifi edit")
        await _await_screen(pilot, app, modals._PickBox)
        # Row 0 is "add a network"; the configured `home` is next. Enter on row 0
        # would take the add path and test a different branch.
        await pilot.press("down")
        await pilot.press("enter")
        await _await_screen(pilot, app, modals._PickBox)
        # The title is the network the first question answered, so this asserts the
        # *second* picker opened rather than that some picker did.
        assert app.screen.title_text == "home", app.screen.title_text
        assert app.screen.rows[0][0] == "change the passphrase"
        await pilot.press("escape")
        await _await_chat(pilot, app, "wifi edit cancelled")
        assert "wifi edit cancelled" in _text(app)

    await _run(_device(), body)

# -- `sys.reset_counter` carrying `safe_mode` ------------------------------


async def test_a_reset_that_lifts_safe_mode_says_so():
    """`_on_command_result`'s `if result.get("safe_mode")`: the counter reset is the
    only command that can lift safe mode, and the reply names the mode it is
    leaving, so the reader is told the next boot is a normal one."""

    async def body(app, pilot):
        app.submit("/sys reset-counter")
        await _await_chat(pilot, app, "safe mode lifts on the next boot")
        text = _text(app)
        assert "safe mode lifts on the next boot" in text
        # The count is the other half of the reply; both lines are the answer.
        assert "boot failures: 2 -> 0" in text

    await _run(_device({"sys.reset_counter": {"previous": 2, "safe_mode": True}}), body)

