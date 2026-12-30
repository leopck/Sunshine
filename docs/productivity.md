# Productivity integration

This source tree adds native clipboard sharing, a combined multi-display stream,
and per-monitor streams. All features are opt-in on the Moonlight client and
require matching builds. **A complete Windows build and an end-to-end Windows
hardware test have not been performed.**

The clipboard core lives in `src/productivity/clipboard.h` and
`src/productivity/clipboard.cpp`. Its `Manager` interface and descriptor
ownership rules are the canonical native contract. Moonlight contains a
byte-identical copy so that neither application depends on the other's GUI.

## Negotiation and fallbacks

Productivity feature bits live in a private high range (`src/compat/moonlight.h`)
so they do not collide with upstream `platf::platform_caps` (`0x01`, `0x02`,
`0x04`). Host (`LI_FF_*`) and client (`ML_FF_*`) use the same bit value:

| Feature | `LI_FF_*` and `ML_FF_*` value |
|---|---:|
| `CLIPBOARD_V1` | `0x00100000` |
| `COMBINED_DISPLAY_V1` | `0x00200000` |
| `CLIPBOARD_EXT_FORMATS_V1` | `0x00400000` |
| `PRODUCTIVITY_BULK_V1` | `0x00800000` |
| `PER_MONITOR_V1` | `0x01000000` |

A stock peer ignores these flags. Normal single-display capture stays the
default. On Windows, the host advertises `LI_FF_PER_MONITOR_V1`.

The ENet clipboard control type is `0x5580` (`stream::CLIPBOARD_CONTROL_TYPE`).
It leaves upstream slots `0x5504` and `0x5505` free. Every message uses the
encrypted control V2 envelope.

## Clipboard transport

Each cleartext V2 packet has this layout, all little endian:

| Bytes | Contents |
|---:|---|
| 0–3 | V2 control type and payload length |
| 4–5 | Clipboard protocol version, exactly 1 |
| 6–7 | Flags |
| 8–11 | Transfer ID |
| 12–15 | Format ID |
| 16–23 | Total transfer bytes |
| 24–31 | Chunk offset |
| 32 onward | At most 16 KiB of chunk data |

The protocol header is 28 bytes (`2 + 2 + 4 + 4 + 8 + 8`). Full framed packets
have 32 bytes of header before their chunk data. The encrypted sender derives
its maximum size and allocation from
`ProductivityClipboard::MAX_ENVELOPED_FRAME_BYTES`;
a compile-time assertion ties it to the protocol layout.

Flags are START=1, END=2, ACK=4 and ABORT=8. Transfer IDs are even for host to
client and odd for client to host. Each side starts its ID at 2 and increments
by 2, avoiding correlation across reconnects. ACKs are sent every 256 KiB and
after a complete transfer is queued. In-flight data is limited to 1 MiB.
Controllers validate sizes, formats, versions, flags, identities, contiguous
offsets, and exact completion. Invalid input is aborted and discarded without
application.

Format 1 is a bounded clipboard snapshot. Format 2 is an Explorer file archive.
Incoming transfers are reassembled in temporary files, not unbounded memory.
The descriptor is then queued to the Windows clipboard worker. Sender offsets
and acknowledgements are protected by the sender mutex before network calls.
Shutdown stops new work before joining the worker.

The native cap is 64 MiB for a whole ordinary snapshot and 1 GiB for a complete
file archive. Only two complete transfers can wait behind the active one. Raw
control-layer archive validation allows a larger format for protocol growth, but
neither native worker promises to stage more than its documented 1 GiB limit.

## Clipboard data coverage

A clipboard capture clones the supported representations present together:

| Representation | Stored form |
|---|---|
| Unicode text | Exact UTF-16LE allocation bytes |
| HTML | Complete registered `CF_HTML` bytes |
| Rich text | Exact RTF bytes |
| Bitmap | Packed DIB, without a BMP file header |
| PNG, JPEG, JFIF | Exact registered image bytes |
| Explorer files/directories | Validated archive entries and exact file bytes |

Virtual OLE files, shell PIDLs, owner-display data, arbitrary private formats,
metafiles, and IStorage/OLE object graphs are rejected rather than advertised as
successfully transferred. Clipboard handles are not portable across PCs.

Archives preserve selected relative paths, read-only state, raw `FILETIME`, and
exact bytes with SHA-256 verification. They do not preserve ACLs, alternate
streams, EFS state, and hard-link identity are not preserved. The receiver
rejects reparse points, devices, and path escapes. It also rejects
invalid UTF-8, reserved names, and collisions are rejected. Published files are
below the user's temporary directory and can remain there until superseded.

The Windows clipboard revision is used to suppress only the exact remote echo.
Equal future user content is still a new revision. Remote data is discarded if
a newer local revision exists. `GetClipboardData()` can block indefinitely in a
faulty delayed renderer; the worker protects the streaming threads but cannot
force a hard timeout without a helper process.

## Combined display

Windows Desktop Duplication captures every attached output with a child VRAM
capture. A parent D3D11 compositor opens shared textures and copies each output
into its virtual-desktop coordinates. Every output must provide a real frame
before the first composed frame. The existing single video encoder consumes
that composition. One encoder is used, but an additional capture worker and
shared texture are retained for each output.

Moonlight spans one borderless surface across the local display bounds. Input
uses the relative mouse mode, including held-button drags across internal
monitor edges. A saved absolute-mouse preference is not changed.

Overlapping/cloned outputs, non-identity rotation, mixed or changing capture
formats, geometry changes, and failures to share a texture fail explicitly.
They are not silent omissions of an output. Single-display mode does not select
the combined backend.

## Per-monitor streams

Per-monitor mode runs one normal stream session per host monitor on Windows.

- **`GET /displaylist`** (HTTPS only, paired client with a running stream, else
  `403`) returns the live capturable monitors in upstream PR #6302 XML format:
  `<Display>` elements with `<Name>`, `<Active>`, optional `<FriendlyName>`,
  `<X>`, `<Y>`, `<Width>`, `<Height>`, `<Primary>`, and optional `<Rotation>`,
  `<RefreshX100>`, and `<Hdr>`. Status `503` means capture is starting or
  reinitializing.
- **`/launch` and `/resume`** accept `display=<Name>` (exact, case-sensitive,
  percent-encoded) or empty `display=` (pin to the default capture display).
  Unknown or invalid names return `404` and start no session. Pinned sessions
  skip `display_device::configure_display()` and return `<ProductivityDisplay>`
  with the display rectangle and virtual-desktop bounding box.
- **Overlapping launches:** if another launch is still pending RTSP setup,
  `/launch` and `/resume` return `503` (`Another stream is starting`) before
  changing display modes or starting an app.
- **Capture isolation:** capture workers are keyed by `(encoder, pinned_display)`
  in `src/video_capture_groups.h`. Pinned workers ignore global switch-display
  hotkeys and never fall back to another monitor. If a pinned display disappears,
  its worker retries for 30 s and then ends only that session.
- **Secondary sessions:** `productivitySecondary=1` skips audio capture, skips
  clipboard startup, and isolates input state so secondary windows do not steal
  the primary session's active input mailbox.
- **Absolute mouse:** sessions launched with `display` map absolute mouse
  coordinates across the full virtual desktop (`[0, env_width] x [0, env_height]`).
  Sessions without `display` keep single-monitor mapping.

## Authenticated bulk transport

A primary launch or resume returns a 256-bit random credential in
`productivityBulkToken`. Each credential belongs to only that stream session.
Secondary monitor sessions do not receive a credential. The client uses it
only when it negotiated `ML_FF_PRODUCTIVITY_BULK_V1`.

The client upgrades `GET /productivity/bulk` on the existing GameStream HTTPS
port with `Upgrade: productivity-bulk/1`. The host checks the credential in
constant time. The TLS peer certificate must equal the certificate in the
same stream session. Only one connection can be active: a new valid one replaces
the old one, because a dropped network leaves the old one looking alive. The host
also closes a connection that sends nothing for 45 seconds; clients ping every
15 seconds. A token used after the session ends is rejected. Request logging
never writes this credential.

The HTTP 101 response lists ready relay services in
`X-Productivity-Services`. Drive and print enter the list only after their
listeners bind. Microphone relay enters only when enabled. Disabled and
busy-port services are absent. After HTTP 101, the same TLS connection carries
the little-endian Mux frames in `src/productivity/mux.h`.
The shared protocol adapter is
`src/productivity/bulk_link.h`. One worker owns each connection. HTTP,
control, audio, and video threads only queue clipboard data. Loss of the bulk
connection stops no audio or video stream. Queued clipboard sends return to
ENet, and the client can attach again.

After the upgrade the host moves TLS records itself (`src/productivity_tls.h`)
instead of using `boost::asio::ssl::stream`. The stream's synchronous writes drop
encrypted bytes when a nonblocking socket fills in the middle of a record.

Each clipboard transfer uses exactly one transport. A new copy supersedes an
unfinished bulk copy with RESET. The existing clipboard ACL and format size
limits apply before a bulk OPEN is accepted. Service streams use flow control
and bounded queues. The Mux gives high-priority streams and control frames
priority over normal copies.

### Loopback services

Drive, print, and microphone relay settings are disabled by default. The
host never exposes these helpers on a LAN interface.

| Service | Host loopback endpoint | Default port |
|---|---|---:|
| `drive/1` | Listener while attached | 8090 |
| `print/1` | Listener while attached | 9100 |
| `mic/1` | Connection after client OPEN | 9200 |

One accepted drive or print socket opens one host stream. A client `mic/1`
OPEN makes the host connect to its local helper. Disabled services are
rejected. A busy listener disables only that service. EOF becomes FIN, and a
socket error becomes RESET. Socket reads stop when a Mux queue is full.
Credit is returned only after bytes reach the loopback socket.

## What has been checked

- The Moonlight common-c clipboard transport passed its Windows-target syntax
  check as well. Only existing unused thread-parameter warnings were emitted.
- Two focused protocol tests passed. One round-trips a 600 KiB plus 37-byte
  payload over 38 chunks, verifies exact bytes, ACKs and identifiers, and checks
  the complete frame length. The other rejects an oversized snapshot,
  discontinuous offsets, an unknown version, and a 27-byte truncated header.
- The native clipboard manager on both repositories compiled with LLVM-MinGW,
  `-Wall -Wextra -Werror`. Their source and header files are byte-identical.
- The client clipboard adapter and Sunshine clipboard transport passed
  LLVM-MinGW syntax checks with only the logging dependency substituted.
- A static review checked descriptor handoff, sender acknowledgement locking,
  callback teardown, and the combined-display initialization path.

These computations and compile checks do not establish Windows UI behavior,
codec compatibility, D3D11 texture sharing, clipboard application compatibility,
latency, or throughput. The complete Moonlight Qt translation unit and the
combined-display translation unit were not built on this Linux workstation.
The available Qt development headers were absent, and the compatible
LLVM-MinGW 18 binary requires a newer libstdc++ and GLIBC than available here.

Use the normal Windows toolchains in Moonlight's `README.md` and Sunshine's
`docs/building.md` to produce the paired builds. Validate both directions of
clipboard sync, multiple monitors, encrypted/unmodified-peer fallback, a
disconnect during transfer, and unsupported monitor arrangements before
regarding the implementation as deployment-ready.
