# QR tools

One tool, `qr.make`, which constructs the canonical payload string for a set of common data types. The bridge renders this payload as a terminal-based QR code in a modal, enabling the agent to hand a person a scannable link, contact, or event.

## `qr.make`

Returns the canonical payload string for the requested type. The device enforces the specific syntax for each type; the bridge renders the resulting string as a QR code.

The bridge draws the symbol as dark modules on a light field, in fixed colours rather than
theme colours: a QR code is defined that way, and an inverted drawing is a different
symbol to many decoders. Two module rows share one terminal row through half blocks, so a
25-module code with its quiet zone is 15 rows of 29 columns. The drawing is the encoder's
matrix and nothing else, module for module.

| `type` | Required fields | Payload |
|---|---|---|
| `url` | `url` | the URL, unchanged |
| `text` | `text` | the text, unchanged |
| `vcard` | `name` | `BEGIN:VCARD` / `VERSION:3.0` / `FN`, `ORG`, `TITLE`, `TEL`, `EMAIL`, `ADR` when present / `END:VCARD`, CRLF line ends |
| `email` | `email` | `mailto:<email>` plus `?subject=…&body=…` when present |
| `phone` | `phone` | `tel:<phone>` |
| `sms` | `phone` | `sms:<phone>` plus `?body=…` when present |
| `event` | `start`, `text` | `BEGIN:VEVENT` / `SUMMARY` (`text`), `DTSTART`, `DTEND`, `LOCATION` when present / `END:VEVENT`, CRLF |
| `geo` | `lat`, `lon` | `geo:<lat>,<lon>` |

**Schema sent to the model**

```json
{"type":"object","properties":{"type":{"type":"string","enum":["url","text","vcard","email","phone","sms","event","geo"]},"text":{"type":"string"},"url":{"type":"string"},"name":{"type":"string"},"org":{"type":"string"},"title":{"type":"string"},"phone":{"type":"string"},"email":{"type":"string"},"address":{"type":"string"},"subject":{"type":"string"},"body":{"type":"string"},"start":{"type":"string"},"end":{"type":"string"},"location":{"type":"string"},"lat":{"type":"number"},"lon":{"type":"number"}},"required":["type"]}
```

**Result**

```json
{"type": "url", "payload": "https://example.com", "bytes": 19}
```

The `bytes` member is the payload's UTF-8 length. QR capacity is measured in bytes, not characters.

Fields that may legitimately contain a space (`name`, `org`, `title`, `address`, `subject`, `body`, `text`, `end`, `location`) accept one. A control byte is refused in every field except `text`, because those fields become a line of `vCard`/`VEVENT` or a query parameter, and a line break inside one ends the field early and lets the remainder be read as a new field. `text` is the one payload whose content is the caller's, character for character.

A space is refused in `url`, `email`, and `phone`, where the scheme cannot carry one.

## Errors

- `E_TOOL` - `type` is absent, is not a string, or is not one of the eight types.
- `E_TOOL` - a required field for the chosen `type` is absent, is not a string, or is empty.
- `E_TOOL` - a field other than `text` contains a control byte (U+0000–U+001F or U+007F).
- `E_TOOL` - `url`, `email`, or `phone` contains a space.
- `E_TOOL` - `lat` or `lon` is absent or is not a number.
- `E_TOOL` - `lat` is outside −90..90 or `lon` is outside −180..180.
- `E_TOOL` - the produced payload exceeds 2 953 bytes (the maximum capacity for a version-40 code with error correction `L`). The payload is refused, never truncated: a shortened string scans to the wrong data.

## See also

- `../02-firmware.md` §7.1 - the built-in tool registry and the 6.4 KiB buffer limit.
- `../06-security.md` §6 - the tool gate matrix.
- `../00-overview.md` §7 - the frozen set of tool names.
- `../05-bridge.md` §5.10 - the QR modal and its tabs.
