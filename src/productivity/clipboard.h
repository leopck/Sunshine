#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

namespace productivity::clipboard {

inline constexpr std::uint32_t kSnapshotFormatId = 1;
inline constexpr std::uint32_t kFileArchiveFormatId = 2;
inline constexpr std::uint64_t kMaxSnapshotBytes = 64ull * 1024ull * 1024ull;
inline constexpr std::uint64_t kMaxFileArchiveBytes = 1024ull * 1024ull * 1024ull;

// Largest complete snapshot (format 1, wire headers included) that moves
// through RAM instead of a %TEMP% file. File archives always use a file.
inline constexpr std::size_t kInMemoryStagingMaxBytes = 4u * 1024u * 1024u;

// The callback runs on the clipboard worker. fd is a binary, seekable CRT file
// descriptor positioned at zero. The callback owns fd on every path, including
// exceptions. It must close the descriptor after consuming or queueing it.
using SendCallback =
    std::function<void(std::uint32_t formatId, std::uint64_t totalBytes, int fd)>;

// Optional in-memory send path, run on the clipboard worker. bytes holds one
// complete format-1 snapshot of at most kInMemoryStagingMaxBytes, with the
// same wire bytes the fd path would carry. Return true when the transport
// took the snapshot. False or an exception drops this snapshot; the manager
// does not retry it through SendCallback.
using SendBufferCallback =
    std::function<bool(std::uint32_t format, std::vector<std::uint8_t> &&bytes)>;

// Run on the clipboard worker before it creates its window or uses OLE.
using DesktopSyncCallback = std::function<void()>;

// Optional startup error reporting on the clipboard worker. stage is a static
// label. nativeError is a Win32 error or HRESULT; zero means no OS code.
// Reporting is best effort, and callback exceptions are ignored.
using StartDiagnosticCallback =
    std::function<void(const char *stage, std::uint32_t nativeError)>;

// Cumulative counters for the manager's lifetime, across start/stop cycles.
// Captures count transfers handed to the transport. Applies count transfers
// committed to the local clipboard. Durations are worker time in microseconds
// from steady_clock: clone, serialize and hand-off for a capture; parse,
// staging and commit for an apply (queue wait excluded).
struct Telemetry {
  std::uint64_t captureCount = 0;
  std::uint64_t applyCount = 0;
  std::uint64_t inMemoryCaptures = 0;
  std::uint64_t diskCaptures = 0;
  std::uint64_t inMemoryApplies = 0;
  std::uint64_t diskApplies = 0;
  std::uint64_t lastCaptureUs = 0;
  std::uint64_t lastApplyUs = 0;
  std::uint64_t lastPayloadBytes = 0;
  std::uint64_t bytesSent = 0;
  std::uint64_t bytesReceived = 0;
};

struct StartOptions {
  bool allowExtendedFormats = true; // false filters out kinds 8-9 (SVG, XML Spreadsheet) for RC3/RC4 compat
  bool allowLocalCapture = true;    // false disables outbound capture (ACL)
  bool allowRemoteApply = true;     // false blocks inbound clipboard writes (read-only ACL)
};

class Manager {
public:
  Manager();
  ~Manager();

  Manager(const Manager &) = delete;
  Manager &operator=(const Manager &) = delete;
  Manager(Manager &&) = delete;
  Manager &operator=(Manager &&) = delete;

  // Starts with a silent baseline. The clipboard content present at start is
  // not sent. Only later clipboard revisions are captured. onLocalChange is
  // required: file archives and snapshots above kInMemoryStagingMaxBytes
  // always use it. With onLocalBuffer, smaller snapshots skip %TEMP%.
  bool start(SendCallback onLocalChange, DesktopSyncCallback onThreadStart = {},
             StartDiagnosticCallback onStartFailure = {},
             SendBufferCallback onLocalBuffer = {}, StartOptions options = {});

  // Stops capture, discards queued input, and finishes an active callback.
  // This is a joining call unless it is invoked on the clipboard worker itself.
  // A completed remote file generation remains on disk for subsequent pastes.
  void stop() noexcept;

  bool running() const noexcept;

  // Takes ownership of fd in all cases, including false returns. fd must
  // reference a binary, seekable file containing exactly totalBytes bytes.
  // At most two complete remote transfers wait behind the active operation.
  // This only queues. Parse, staging, freshness, and clipboard work run later.
  bool applyRemote(std::uint32_t formatId, std::uint64_t totalBytes, int fd);

  // In-memory form of applyRemote for one complete format-1 snapshot of at
  // most kInMemoryStagingMaxBytes. Other formats and larger buffers return
  // false. It shares the applyRemote queue and its FIFO order and limit.
  bool applyRemoteBuffer(std::uint32_t format, std::vector<std::uint8_t> bytes);

  // Thread-safe copy of the counters. Valid while stopped and after stop().
  Telemetry telemetry() const;

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

} // namespace productivity::clipboard
