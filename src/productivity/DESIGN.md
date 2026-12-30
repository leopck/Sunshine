# Native clipboard core

`clipboard.h` is the complete public interface. The core has no Qt or
Sunshine types. It uses the Windows desktop directly and runs on a dedicated
STA worker.

```cpp
productivity::clipboard::Manager clipboard;
productivity::clipboard::StartOptions options;

bool started = clipboard.start(
    [](std::uint32_t formatId, std::uint64_t totalBytes, int fd) {
      // Queue the fd to the transport without blocking this worker.
      transportSend(formatId, totalBytes, fd);
    },
    [] {
      // Optional. For example, attach this thread to the input desktop.
      syncThreadDesktop();
    },
    [](const char *stage, std::uint32_t nativeError) {
      // Optional. Report startup failure without Qt or Sunshine types.
      fprintf(stderr, "Clipboard startup %s: %x\n", stage, nativeError);
    },
    [](std::uint32_t formatId, std::vector<std::uint8_t> &&bytes) {
      // Optional. Snapshots up to 4 MiB arrive here instead, without %TEMP%.
      return transportSendBuffer(formatId, std::move(bytes));
    },
    options);

// The transport callback transfers the fd here, without closing it.
bool queued = clipboard.applyRemote(formatId, totalBytes, fd);
// A complete format-1 snapshot of at most 4 MiB can skip %TEMP% too.
bool queuedInMemory = clipboard.applyRemoteBuffer(formatId, std::move(bytes));

productivity::clipboard::Telemetry counters = clipboard.telemetry();
clipboard.stop();
```

The optional third callback reports startup failure on the worker before
`start()` returns. `stage` is a static label and `nativeError` is a Win32
error or HRESULT, or zero if no OS code is available. The core catches callback
exceptions, so reporting cannot change startup or cleanup behavior.

A `SendCallback` invocation owns `fd` on every path. `applyRemote` also takes
ownership on every path. Its `false` result means the manager already closed
the descriptor. Its `true` result only means the complete transfer was queued.
The descriptor is binary, seekable, and positioned at zero. `totalBytes` is its
exact length. The receiving integration must not close the fd after passing it
to either function.

Use `start()` only after the transport is ready. Stop it before tearing down
the transport callback's captured state. `stop()` is idempotent. A completed
SendCallback returns before an ordinary joining `stop()` returns.

## RC6 invariants

The fifth `start()` argument controls compatibility and clipboard access. All
three fields default to `true`, so existing one through four-argument callers
keep the RC5 behavior.

- `allowExtendedFormats = false` excludes kind 8 (`image/svg+xml`) and kind 9
  (`XML Spreadsheet`) during capture. Other valid representations still move,
  and the snapshot stays compatible with RC3/RC4 peers.
- `allowLocalCapture = false` disables outbound capture scheduling and local
  clipboard cloning. It does not block remote applies.
- `allowRemoteApply = false` makes `applyRemote` and `applyRemoteBuffer`
  return `false` without changing the Windows clipboard. `applyRemote` still
  owns and closes the supplied descriptor.
- The receiver skips each well-formed unknown representation kind above 9 and
  continues with the next entry. It does not copy that payload to Windows.
- The receiver still rejects kind zero, nonzero reserved fields, zero or
  oversized lengths, truncation, trailing bytes, and duplicate known kinds.
  It also rejects a snapshot when no known valid representation remains after
  skipping unknown kinds. Unknown entries use the same snapshot size limits
  and exact-length checks as known entries.

The public format IDs and size limits are namespace constants:

| Item | Limit |
|---|---:|
| Ordinary snapshot, including wire headers | 64 MiB |
| File archive, including wire headers | 1 GiB |
| Aggregate source file bytes | 1 GiB |
| Single file | 1 GiB, subject to the archive cap |
| File records, including directories | 256 |
| Relative path depth | 32 components |
| Relative UTF-8 path | 1,024 bytes |
| Filename component | 255 UTF-16 units |
| Remote transfers waiting behind the active one | 2 |
| Cloned CF_HDROP path list | 16 MiB |
| In-memory snapshot, including wire headers | 4 MiB |

## In-memory fast path

Most clipboard snapshots are small. For them a `%TEMP%` file, its handle, and
its writes and reads cost more than the data. Snapshots up to
`kInMemoryStagingMaxBytes` (4 MiB, wire headers included) therefore stay in
RAM when the integration opts in. The wire bytes do not change.

| Transfer | Capture sends | Apply accepts |
|---|---|---|
| Snapshot <= 4 MiB, `onLocalBuffer` set | RAM buffer | buffer or fd |
| Snapshot <= 4 MiB, no `onLocalBuffer` | `%TEMP%` fd | buffer or fd |
| Snapshot > 4 MiB | `%TEMP%` fd | fd only |
| File archive, any size | `%TEMP%` fd | fd only |

RAM buffers use `SendBufferCallback` and `applyRemoteBuffer`. Files use
`SendCallback` and `applyRemote`.

- Capture plans the snapshot first (exact size and the 64 MiB DIB drop), then
  picks the path. Both paths write identical bytes.
- `SendBufferCallback` returns `true` when the transport took the bytes.
  `false` or an exception drops that snapshot; the manager does not resend it
  through the fd path.
- `applyRemoteBuffer` accepts only format 1 with 32 bytes to 4 MiB. Anything
  else returns `false` and frees the buffer.
- Memory and fd transfers share one queue. They keep arrival (FIFO) order and
  the limit of two waiting transfers.
- The worker parses a memory snapshot in place. It does not copy payloads
  before the `HGLOBAL` allocation, and it creates no file.
- Applied remote content carries a private marker format. A capture that has the
  marker and equals the last sent content is an echo and is dropped. Without
  this, two PCs connected to each other would pass one copy around forever. A
  copy by the user has no marker and is always sent.
- Freshness checks, the commit, and echo suppression are the same code for
  both paths.
- File archives (up to 1 GiB) and large snapshots keep `%TEMP%` staging and
  SHA-256 checks.

## Telemetry

`telemetry()` returns a copy of cumulative counters under a mutex. It is valid
from any thread, also after `stop()`. Counters cover the manager's lifetime
across start and stop cycles.

| Field | Meaning |
|---|---|
| `captureCount` | Local snapshots and archives handed to the transport |
| `inMemoryCaptures`, `diskCaptures` | The same, split by path |
| `applyCount` | Remote transfers committed to the clipboard |
| `inMemoryApplies`, `diskApplies` | The same, split by path |
| `lastCaptureUs` | Worker time of the last capture: clone, serialize, hand-off |
| `lastApplyUs` | Worker time of the last apply: parse, stage, commit |
| `lastPayloadBytes` | Wire size of the last capture or apply |
| `bytesSent`, `bytesReceived` | Wire bytes summed over captures and applies |

Durations use `std::chrono::steady_clock` in microseconds. They exclude the
50 ms debounce and queue wait. A buffer the transport refused, a stale
capture, and a rejected or superseded remote transfer are not counted.

## Portable wire format

All integers are little endian. There is no padding between fields or records.
Do not write a native struct to the fd. Every parser checks that the fd length,
the declared archive length, and the sum of record lengths agree exactly.

Both format IDs start with this 32-byte header:

| Size | Field |
|---:|---|
| 4 | ASCII magic `PCBB` |
| 2 | Version, exactly 1 |
| 2 | Operation: 1 for snapshot, 2 for files |
| 4 | Common header size, exactly 32 |
| 4 | Entry count |
| 8 | Exact complete archive byte count |
| 8 | Reserved, exactly zero |

The operation must equal the transport format ID. Unknown versions,
operations, reserved values, counts, and trailing bytes are rejected.

### Format ID 1: ordinary snapshot

Each entry has a 16-byte header followed immediately by its data:

| Size | Field |
|---:|---|
| 4 | Representation kind |
| 4 | Reserved, exactly zero |
| 8 | Data byte count |
| variable | Exact representation bytes |

Kinds are:

| Kind | Windows representation | Wire data |
|---:|---|---|
| 1 | `CF_UNICODETEXT` | UTF-16LE bytes up to and including the first NUL |
| 2 | Registered `HTML Format` | Full original CF_HTML bytes, not just the fragment |
| 3 | Registered `Rich Text Format` | Exact RTF bytes |
| 4 | `CF_DIB` | Packed DIB bytes, with no BMP file header |
| 5 | Registered `PNG` | Exact PNG bytes |
| 6 | Registered `JPEG` | Exact JPEG bytes |
| 7 | Registered `JFIF` | Exact JFIF bytes |
| 8 | Registered `image/svg+xml` | Exact SVG bytes (RC5) |
| 9 | Registered `XML Spreadsheet` | Exact SpreadsheetML bytes (RC5) |

A snapshot has one through nine entries. Known kinds must be unique, and at
least one known kind must remain. Both JPEG names can coexist.

Kinds 8 and 9 came in RC5, borrowed from RustDesk's clipboard format list.
SVG keeps vector art from browsers and design tools. `XML Spreadsheet` keeps
cell structure and formulas from Excel and LibreOffice beyond the HTML and
RTF views. Compatibility:

- A snapshot with only kinds 1-7 is byte-identical to RC3/RC4 and stays fully
  compatible with RC3/RC4 peers.
- A snapshot that carries kind 8 or 9 needs RC5 on both ends. An RC3/RC4
  receiver rejects the unknown kind and drops the whole snapshot, so text
  copied from Excel (which also offers `XML Spreadsheet`) does not reach it.
  Set `allowExtendedFormats = false` when sending to those peers.
- An RC6 receiver skips a well-formed unknown kind, such as 42, and applies
  the other known representations. An RC6 sender can therefore add future
  kinds without hiding text from another RC6 receiver.

With `allowExtendedFormats` enabled, capture clones every supported
representation that is present. Disabling it skips only kinds 8 and 9.
Capture does not drop images or rich text when text is also present. If one
secondary representation fails to clone or exceeds 64 MiB, it is skipped while valid
representations still transfer. If combined snapshot size exceeds 64 MiB and a
compressed image (PNG/JPEG/JFIF) is present, uncompressed `CF_DIB` is dropped
first so the snapshot can still fit. SVG is not a compressed raster image and
does not trigger this drop.

`CF_HDROP` has priority. If it is present but invalid or cannot be staged, the
module does not send the other representations as a fallback.

### Format ID 2: staged file archive

Every entry has this 64-byte record header. The relative UTF-8 name follows
immediately. Regular file bytes follow the name. Directories have no file data.

| Size | Field |
|---:|---|
| 4 | Kind: 1 regular file, 2 directory |
| 4 | Flags; only bit 0, read-only, is defined |
| 4 | UTF-8 name byte count |
| 4 | Signed parent index; -1 for a selected top-level entry |
| 8 | Exact file size; zero for directories |
| 8 | `lastWrite` time as a raw 64-bit Windows `FILETIME` value |
| 32 | SHA-256 of exact file bytes; all zero for directories |
| variable | Normalized UTF-8 relative name |
| variable | Exact file bytes for kind 1 |

Parents precede children and must be directories. A child's name starts with
its parent's name and one `/`. Top-level names have one component. This makes
parent relationships and top-level publication unambiguous without absolute
paths. Empty files are valid and use the standard empty SHA-256 digest.

Source absolute paths never enter the archive. Only the normalized relative
name, type, read-only bit, size, modification time, digest, and bytes cross the
transport. ACLs, owners, EFS state, alternate streams, and hard-link identity
are not preserved. Hard-linked inputs are copied as independent files.

## Clipboard and staging invariants

Only the worker calls `OpenClipboard`, `GetClipboardData`, `EmptyClipboard`,
`SetClipboardData`, OLE, and sequence-number APIs. The desktop callback also
runs there before OLE and window creation. The integration can throw from that
void callback to make `start()` fail.

The caller must provide a desktop in a window station where it has
`WINSTA_ACCESSCLIPBOARD` access. A zero clipboard sequence is not itself a
failure; `OpenClipboard()` checks the real opening precondition.
`GetLastError()` has no documented contract for sequence-number calls.

All messages forwarded to `DefWindowProcW` retain their original `WPARAM`
and `LPARAM`. Creation and non-client messages use these parameters; replacing
them with zero violates the Windows callback contract.

`start()` installs its listener and records a silent sequence baseline. It
never sends the content already present. Later notifications are coalesced
for 50 ms. `OpenClipboard` has ten attempts with 5 ms sleeps between attempts.
A failed local capture receives one deferred retry. A later clipboard
notification resets that retry state.

Clipboard global memory is cloned before `CloseClipboard`. File paths are
cloned before `CloseClipboard`, but file contents are read afterward. No
transport or queue mutex is held while the clipboard is open or during file
I/O.

Before applying a remote transfer, the worker stages and validates everything.
It also checks that no newer local sequence exists. It checks the sequence
again while the clipboard is open, immediately before `EmptyClipboard`.
All receiving `HGLOBAL` objects are allocated before that point.

After `EmptyClipboard`, Windows owns each handle passed successfully to
`SetClipboardData`. If a later set fails, the worker empties the partial remote
set. The old clipboard cannot be restored after emptying it. Failure therefore
leaves an empty clipboard, never a mixed or partial remote snapshot.

The worker records the exact sequence produced by a remote application. It
suppresses only that sequence. It does not deduplicate equal external content.
A different sequence is always a new local revision.

For incoming files, each operation gets a random directory below the user's
temporary directory:

```text
ProductivityClipboard-<random>/
  payload/              Selected relative entries
  parts/<index>.part    Incomplete regular files
```

The receiver validates names before creating entries. It rejects absolute,
drive, UNC, empty, `.` and `..` paths. It rejects backslashes, colons and ADS,
invalid UTF-8, oversized paths, reserved device names, and case-insensitive
duplicates. The same checks apply to source leaf names during capture.

Files stream through `.part` files under a hard size cap. Exact length and
SHA-256 must match. A completed file is closed and renamed to its final path
on the same volume. Directories are created from validated parent records.
File metadata is applied after rename. Directory metadata is applied in
reverse order after all children exist. The worker publishes only top-level
absolute paths below `payload` in a UTF-16, double-NUL `DROPFILES` list.
`Preferred DropEffect` is set to `DROPEFFECT_COPY` when registration succeeds.

A published generation remains available for later local pastes. It is removed
only after another clipboard revision supersedes it. Failed or stopped
incomplete staging is removed without touching source paths. A completed
published generation remains on disk across `stop()` so existing clipboard
paths stay valid. It becomes eligible for removal on a later superseding
revision. This intentional lifetime can leave a valid published generation in
the temporary directory after process exit.

File capture opens final entries without following reparse points. It rejects
reparse points, symbolic links, junctions, devices, and non-disk handles.
Recursive enumeration rejects reparse entries before descending. Exact reads,
one-byte EOF checks, and before/after size and modification checks detect
truncation and growth. Such a change rejects the snapshot instead of sending a
short or inconsistent archive.

## Deliberate omissions and operating limits

The following data is ignored rather than cloned as an opaque handle:

- `CFSTR_FILEDESCRIPTORW` and `CFSTR_FILECONTENTS` virtual OLE files;
- `IStorage` content and OLE object graphs;
- shell PIDLs and Shell ID-list arrays;
- arbitrary registered or private formats;
- `CF_BITMAP`, palettes, owner-display formats, and metafiles.

A clipboard containing only virtual OLE files therefore produces no file
transfer. The core never reports those files as successfully staged. Complete
bounded indexed `IStream`/`HGLOBAL` support would require a separate OLE data
object implementation.

`GetClipboardData` can invoke a faulty delayed renderer and block the worker
indefinitely. The worker protects the transport and UI threads, but an
in-process module cannot impose a hard timeout on such a renderer. A helper
process is required if that hard timeout becomes a requirement.

The desktop callback is a start-time synchronization point, not an automatic
desktop-change monitor. On a desktop migration, stop and recreate the manager
with the callback supplied by the hosting application.

The file uses Win32 and CNG. Link `user32`, `ole32`, `shell32`, and `bcrypt`
with the normal Microsoft CRT. No OpenSSL, Qt, Sunshine, archive library, or
image codec is needed.

## Verification

The protocol tests use an isolated clipboard-manager fake. The real Win32
implementation lives in a separate `test_sunshine_native_clipboard` executable
to avoid linking both manager implementations into one test binary. Moonlight
builds the same core into `native_clipboard_smoke.exe` with MSVC `/W4`. Those
smoke tests exercise actual clipboard operations and file staging, not fake
callbacks.

Run the executable only in an isolated, unlocked Windows test session, with
explicit consent to modify and empty that session's clipboard:

```sh
SUNSHINE_NATIVE_WINDOWS_CLIPBOARD_TEST=1 ./test_sunshine_native_clipboard.exe
```

Without this opt-in, the tests skip before changing clipboard contents. They
compare captured bytes, represented image/rich formats, and staged file data,
and check that received content does not produce an outbound echo. The
in-memory cases point `TMP` and `TEMP` at a missing directory, so any `%TEMP%`
use would fail. They then check exact wire bytes, the 4 MiB cut-over, FIFO
order across both paths, and the telemetry counters. They do not
prove an encrypted live stream, GPU/display arrangement, application-specific
clipboard behavior, or an end-to-end latency target.
