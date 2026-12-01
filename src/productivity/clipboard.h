#pragma once

#include <cstdint>
#include <functional>
#include <memory>

namespace productivity::clipboard {

inline constexpr std::uint32_t kSnapshotFormatId = 1;
inline constexpr std::uint32_t kFileArchiveFormatId = 2;
inline constexpr std::uint64_t kMaxSnapshotBytes = 64ull * 1024ull * 1024ull;
inline constexpr std::uint64_t kMaxFileArchiveBytes = 1024ull * 1024ull * 1024ull;

// The callback runs on the clipboard worker. fd is a binary, seekable CRT file
// descriptor positioned at zero. The callback owns fd on every path, including
// exceptions. It must close the descriptor after consuming or queueing it.
using SendCallback =
    std::function<void(std::uint32_t formatId, std::uint64_t totalBytes, int fd)>;

// Run on the clipboard worker before it creates its window or uses OLE.
using DesktopSyncCallback = std::function<void()>;

// Optional startup error reporting on the clipboard worker. stage is a static
// label. nativeError is a Win32 error or HRESULT; zero means no OS code.
// Reporting is best effort, and callback exceptions are ignored.
using StartDiagnosticCallback =
    std::function<void(const char *stage, std::uint32_t nativeError)>;

class Manager {
public:
  Manager();
  ~Manager();

  Manager(const Manager &) = delete;
  Manager &operator=(const Manager &) = delete;
  Manager(Manager &&) = delete;
  Manager &operator=(Manager &&) = delete;

  // Starts with a silent baseline. The clipboard content present at start is
  // not sent. Only later clipboard revisions are captured.
  bool start(SendCallback send, DesktopSyncCallback desktopSync = {},
             StartDiagnosticCallback diagnostic = {});

  // Stops capture, closes queued input fds, and finishes an active callback.
  // This is a joining call unless it is invoked on the clipboard worker itself.
  // A completed remote file generation remains on disk for subsequent pastes.
  void stop() noexcept;

  bool running() const noexcept;

  // Takes ownership of fd in all cases, including false returns. fd must
  // reference a binary, seekable file containing exactly totalBytes bytes.
  // At most two complete remote transfers wait behind the active operation.
  // This only queues. Parse, staging, freshness, and clipboard work run later.
  bool applyRemote(std::uint32_t formatId, std::uint64_t totalBytes, int fd);

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

} // namespace productivity::clipboard
