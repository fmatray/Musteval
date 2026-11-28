"""QR codes drawn as terminal half blocks.

The device builds the payload (`tools/qr.md`); this module only draws it. `segno` is
the encoder because a hand-rolled Reed-Solomon pass is a thousand lines whose only
real proof is a scanner pointed at a terminal, and that is not a thing the bridge can
test.

Half blocks are the whole rendering strategy: two module rows per text row, so a
21-module code is twelve rows tall instead of twenty-one. A terminal cell is about
twice as tall as it is wide, which is also why the drawing comes out square rather
than stretched.
"""

from __future__ import annotations

import segno
from rich.text import Text
from segno import writers

#: The largest payload a version-40 code carries in byte mode, at the lowest error
#: correction level. This is the device's refusal ceiling (`tools/qr.md` §Errors), and
#: it is repeated here because a drawn code that silently dropped text would be worse
#: than no code: the encoder must never be the thing that decides a payload is too big.
MAX_PAYLOAD_BYTES = 2953


def _code(payload: str) -> segno.QRCode | None:
    """The strongest code that holds the payload, or `None` above the ceiling."""
    if len(payload.encode("utf-8")) > MAX_PAYLOAD_BYTES:
        return None
    # `M` still reads through a fingerprint or a reflection, which is the realistic
    # case for a code on a laptop screen held up to a phone; `L` holds the payloads
    # past `M`'s 2 331 bytes. Drawing everything at `L` would throw away robustness on
    # the short payloads that are the common case, and drawing everything at `M` would
    # refuse payloads the device accepted. `L` cannot fail for a payload that got past
    # the check above — it *is* the ceiling — so there is no third attempt.
    try:
        return segno.make(payload, error="m")
    except ValueError:
        return segno.make(payload, error="l")


#: The symbol's definition is dark modules on a light field. Drawn the other way it is
#: a different symbol to many decoders, and `segno`'s own terminal writer does exactly
#: that: it paints a light module as a blank cell, so the field takes the terminal
#: background and a dark theme yields a white-on-black code. Both colours are pinned
#: here instead — the one place in the bridge where a literal colour is the right
#: answer, because a QR code is black on white whatever the terminal theme is. `17`
#: §2 still holds: the shapes alone carry the drawing in a monochrome terminal.
_DARK = "black on white"
_LIGHT = "white on white"
#: A cell whose upper and lower modules differ is one glyph painted twice, and the
#: half that is dark has to be the one that shows. Full blocks are used throughout
#: rather than the half-block pair for that reason.
_UPPER = "\u2580"
_LOWER = "\u2584"
_FULL = "\u2588"


def encode(payload: str, *, border: int = 2) -> "Text | None":
    """The payload as a high-contrast drawing, or `None` when it cannot be drawn.

    A `Text` rather than a string because the two module colours are two styles on one
    line: a plain string has one foreground, so it cannot paint a light field under a
    dark module and takes whatever the terminal theme gives it. `None` rather than an
    exception because the caller's only sane response is to show the raw data, and
    every failure has that answer.
    """
    try:
        code = _code(payload)
        if code is None:
            return None
        # `matrix_iter` takes the *core* size and draws the quiet zone around it, so
        # this is the matrix itself, not `symbol_size`, which already includes it.
        # A cell is `1` for a dark module and `0` for a light one: the border it fills
        # in is light and a finder pattern's edge row is dark.
        rows = list(
            writers.matrix_iter(
                code.matrix, (len(code.matrix), len(code.matrix[0])),
                scale=1, border=border,
            )
        )
        # A QR symbol is `17 + 4k` modules square, so with any even border it is an odd
        # number of rows and the last text row has no lower module. A light one under
        # it keeps the bottom half of the quiet zone, which `segno`'s own writer also
        # leaves; without it the drawing loses two module rows of the border.
        rows.append([0] * len(rows[0]))
        drawn = Text()
        for index, (top, bottom) in enumerate(zip(rows[0::2], rows[1::2])):
            if index:
                drawn.append("\n")
            for upper, lower in zip(top, bottom):
                drawn.append(*_cell(upper, lower))
        return drawn
    except ValueError:
        # `segno` failing on a payload inside its own documented capacity is a bug,
        # but the UI's answer is the one above, not an exception inside the renderer:
        # a crash here blanks the modal, and the raw data was always the fallback.
        return None


def _cell(upper: int, lower: int) -> "tuple[str, str]":
    """The glyph and style for one text cell: an upper module over a lower one.

    Each glyph is painted dark and shows only the half it covers; the light half is
    the field showing through the same cell. That is why the light style is spelled
    `white on white` — the background carries it — and it is also why a terminal
    without colour still draws the right shapes.
    """
    if upper and lower:
        return _FULL, _DARK
    if upper:
        return _UPPER, _DARK
    if lower:
        return _LOWER, _DARK
    return " ", _LIGHT
