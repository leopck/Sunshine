#include "clipboard.h"

#ifndef _WIN32
#error "productivity::clipboard requires native Windows"
#endif

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif

#include <windows.h>
#include <bcrypt.h>
#include <ole2.h>
#include <shlobj.h>
#include <shellapi.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <cwctype>
#include <deque>
#include <fcntl.h>
#include <io.h>
#include <limits>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace productivity::clipboard {
namespace {

constexpr wchar_t kWindowClassBase[] = L"ProductivityClipboardCore";
constexpr UINT kMessageRemote = WM_APP + 1;
constexpr UINT kMessageStop = WM_APP + 2;
constexpr UINT_PTR kCaptureTimer = 1;
constexpr UINT kCaptureDelayMs = 50;
constexpr UINT kOwnerReplyMs = 100;
// Retries for a clipboard that is in use: ten quick ones, then slow ones, for
// about 30 seconds in total.
constexpr unsigned kQuickCaptureRetries = 10;
constexpr unsigned kMaxCaptureRetries = 70;
constexpr std::size_t kIoChunk = 1024 * 1024;
constexpr std::size_t kMaxRepresentations = 9;
constexpr std::size_t kMaxFileEntries = 256;
constexpr std::size_t kMaxPathDepth = 32;
constexpr std::size_t kMaxRelativePathBytes = 1024;
constexpr std::size_t kMaxComponentUnits = 255;
constexpr std::size_t kMaxDropBytes = 16 * 1024 * 1024;
constexpr std::size_t kMaxQueuedRemote = 2;
constexpr std::uint16_t kWireVersion = 1;
constexpr std::uint32_t kCommonHeaderBytes = 32;
constexpr std::uint32_t kRepresentationHeaderBytes = 16;
constexpr std::uint32_t kFileRecordHeaderBytes = 64;

constexpr std::uint32_t kTextKind = 1;
constexpr std::uint32_t kHtmlKind = 2;
constexpr std::uint32_t kRtfKind = 3;
constexpr std::uint32_t kDibKind = 4;
constexpr std::uint32_t kPngKind = 5;
constexpr std::uint32_t kJpegKind = 6;
constexpr std::uint32_t kJfifKind = 7;
// Kinds 8 and 9 are RC5 additions. Older peers reject snapshots that carry
// them, so a snapshot with either kind needs RC5 on both ends.
constexpr std::uint32_t kSvgKind = 8;
constexpr std::uint32_t kXmlSpreadsheetKind = 9;

constexpr std::uint32_t kRegularFileKind = 1;
constexpr std::uint32_t kDirectoryKind = 2;
constexpr std::uint32_t kReadOnlyFlag = 1;


class UniqueFd {
public:
  explicit UniqueFd(int fd = -1) noexcept : fd_(fd) {}
  ~UniqueFd() {
    if (fd_ >= 0) {
      _close(fd_);
    }
  }
  UniqueFd(const UniqueFd &) = delete;
  UniqueFd &operator=(const UniqueFd &) = delete;
  UniqueFd(UniqueFd &&other) noexcept : fd_(other.release()) {}
  UniqueFd &operator=(UniqueFd &&other) noexcept {
    if (this != &other) {
      if (fd_ >= 0) {
        _close(fd_);
      }
      fd_ = other.release();
    }
    return *this;
  }
  int get() const noexcept { return fd_; }
  int release() noexcept {
    int value = fd_;
    fd_ = -1;
    return value;
  }
  void reset(int fd = -1) noexcept {
    if (fd_ >= 0) {
      _close(fd_);
    }
    fd_ = fd;
  }

private:
  int fd_;
};

class UniqueHandle {
public:
  explicit UniqueHandle(HANDLE value = INVALID_HANDLE_VALUE) noexcept
      : value_(value) {}
  ~UniqueHandle() { reset(); }
  UniqueHandle(const UniqueHandle &) = delete;
  UniqueHandle &operator=(const UniqueHandle &) = delete;
  UniqueHandle(UniqueHandle &&other) noexcept : value_(other.release()) {}
  UniqueHandle &operator=(UniqueHandle &&other) noexcept {
    if (this != &other) {
      reset(other.release());
    }
    return *this;
  }
  HANDLE get() const noexcept { return value_; }
  bool valid() const noexcept {
    return value_ != nullptr && value_ != INVALID_HANDLE_VALUE;
  }
  HANDLE release() noexcept {
    HANDLE value = value_;
    value_ = INVALID_HANDLE_VALUE;
    return value;
  }
  void reset(HANDLE value = INVALID_HANDLE_VALUE) noexcept {
    if (valid()) {
      CloseHandle(value_);
    }
    value_ = value;
  }

private:
  HANDLE value_;
};

class GlobalBuffer {
public:
  GlobalBuffer() = default;
  ~GlobalBuffer() {
    if (value_) {
      GlobalFree(value_);
    }
  }
  GlobalBuffer(const GlobalBuffer &) = delete;
  GlobalBuffer &operator=(const GlobalBuffer &) = delete;
  GlobalBuffer(GlobalBuffer &&other) noexcept : value_(other.release()) {}
  GlobalBuffer &operator=(GlobalBuffer &&other) noexcept {
    if (this != &other) {
      if (value_) {
        GlobalFree(value_);
      }
      value_ = other.release();
    }
    return *this;
  }
  bool allocate(SIZE_T bytes) {
    value_ = GlobalAlloc(GMEM_MOVEABLE, bytes);
    return value_ != nullptr;
  }
  HGLOBAL get() const noexcept { return value_; }
  HGLOBAL release() noexcept {
    HGLOBAL value = value_;
    value_ = nullptr;
    return value;
  }

private:
  HGLOBAL value_ = nullptr;
};

bool checkedAdd(std::uint64_t a, std::uint64_t b,
                std::uint64_t &result) noexcept {
  if (a > std::numeric_limits<std::uint64_t>::max() - b) {
    return false;
  }
  result = a + b;
  return true;
}

std::uint16_t load16(const std::uint8_t *p) noexcept {
  return static_cast<std::uint16_t>(static_cast<unsigned>(p[0]) |
                                    (static_cast<unsigned>(p[1]) << 8));
}

std::uint32_t load32(const std::uint8_t *p) noexcept {
  return static_cast<std::uint32_t>(p[0]) |
         (static_cast<std::uint32_t>(p[1]) << 8) |
         (static_cast<std::uint32_t>(p[2]) << 16) |
         (static_cast<std::uint32_t>(p[3]) << 24);
}

std::uint64_t load64(const std::uint8_t *p) noexcept {
  return static_cast<std::uint64_t>(load32(p)) |
         (static_cast<std::uint64_t>(load32(p + 4)) << 32);
}

void append16(std::vector<std::uint8_t> &out, std::uint16_t value) {
  out.push_back(static_cast<std::uint8_t>(value));
  out.push_back(static_cast<std::uint8_t>(value >> 8));
}

void append32(std::vector<std::uint8_t> &out, std::uint32_t value) {
  for (unsigned shift = 0; shift != 32; shift += 8) {
    out.push_back(static_cast<std::uint8_t>(value >> shift));
  }
}

void append64(std::vector<std::uint8_t> &out, std::uint64_t value) {
  append32(out, static_cast<std::uint32_t>(value));
  append32(out, static_cast<std::uint32_t>(value >> 32));
}


bool seekFd(int fd, std::int64_t offset, int origin) noexcept {
  return _lseeki64(fd, offset, origin) >= 0;
}

bool writeFd(int fd, const void *data, std::size_t bytes) noexcept {
  const auto *p = static_cast<const std::uint8_t *>(data);
  while (bytes != 0) {
    const unsigned part = static_cast<unsigned>(
        std::min(bytes, static_cast<std::size_t>(UINT_MAX)));
    const int written = _write(fd, p, part);
    if (written <= 0) {
      return false;
    }
    p += written;
    bytes -= static_cast<std::size_t>(written);
  }
  return true;
}

bool writeFd(int fd, const std::vector<std::uint8_t> &data) noexcept {
  return writeFd(fd, data.data(), data.size());
}

bool writeFd(int fd, const std::string &data) noexcept {
  return writeFd(fd, data.data(), data.size());
}


bool readFd(int fd, void *data, std::size_t bytes) noexcept {
  auto *p = static_cast<std::uint8_t *>(data);
  while (bytes != 0) {
    const unsigned part = static_cast<unsigned>(
        std::min(bytes, static_cast<std::size_t>(UINT_MAX)));
    const int count = _read(fd, p, part);
    if (count <= 0) {
      return false;
    }
    p += count;
    bytes -= static_cast<std::size_t>(count);
  }
  return true;
}

bool writeHandle(HANDLE file, const void *data, std::size_t bytes) noexcept {
  const auto *p = static_cast<const std::uint8_t *>(data);
  while (bytes != 0) {
    const DWORD part = static_cast<DWORD>(
        std::min(bytes, static_cast<std::size_t>(MAXDWORD)));
    DWORD done = 0;
    if (!WriteFile(file, p, part, &done, nullptr) || done == 0) {
      return false;
    }
    p += done;
    bytes -= done;
  }
  return true;
}

bool randomBytes(void *data, DWORD bytes) noexcept {
  return BCryptGenRandom(nullptr, static_cast<PUCHAR>(data), bytes,
                         BCRYPT_USE_SYSTEM_PREFERRED_RNG) >= 0;
}

class Sha256 {
public:
  Sha256() {
    DWORD objectBytes = 0;
    DWORD resultBytes = 0;
    if (BCryptOpenAlgorithmProvider(&algorithm_, BCRYPT_SHA256_ALGORITHM,
                                    nullptr, 0) < 0) {
      return;
    }
    if (BCryptGetProperty(algorithm_, BCRYPT_OBJECT_LENGTH,
                          reinterpret_cast<PUCHAR>(&objectBytes),
                          sizeof(objectBytes), &resultBytes, 0) < 0) {
      return;
    }
    object_.resize(objectBytes);
    if (BCryptCreateHash(algorithm_, &hash_, object_.data(), objectBytes,
                         nullptr, 0, 0) < 0) {
      return;
    }
    good_ = true;
  }
  ~Sha256() {
    if (hash_) {
      BCryptDestroyHash(hash_);
    }
    if (algorithm_) {
      BCryptCloseAlgorithmProvider(algorithm_, 0);
    }
  }
  Sha256(const Sha256 &) = delete;
  Sha256 &operator=(const Sha256 &) = delete;

  bool good() const noexcept { return good_; }
  bool update(const void *data, std::size_t bytes) noexcept {
    const auto *p = static_cast<const std::uint8_t *>(data);
    while (bytes != 0) {
      const ULONG part = static_cast<ULONG>(
          std::min(bytes, static_cast<std::size_t>(MAXDWORD)));
      if (BCryptHashData(hash_, const_cast<PUCHAR>(p), part, 0) < 0) {
        return false;
      }
      p += part;
      bytes -= part;
    }
    return true;
  }
  bool finish(std::array<std::uint8_t, 32> &digest) noexcept {
    return good_ && BCryptFinishHash(hash_, digest.data(),
                                     static_cast<ULONG>(digest.size()), 0) >= 0;
  }

private:
  BCRYPT_ALG_HANDLE algorithm_ = nullptr;
  BCRYPT_HASH_HANDLE hash_ = nullptr;
  std::vector<std::uint8_t> object_;
  bool good_ = false;
};

bool getTempRoot(std::wstring &root) {
  DWORD length = GetTempPathW(0, nullptr);
  if (length == 0) {
    return false;
  }
  std::vector<wchar_t> buffer(static_cast<std::size_t>(length) + 1);
  const DWORD written = GetTempPathW(static_cast<DWORD>(buffer.size()),
                                     buffer.data());
  if (written == 0 || written >= buffer.size()) {
    return false;
  }
  root.assign(buffer.data(), written);
  return !root.empty();
}

std::wstring joinPath(const std::wstring &base, const std::wstring &child) {
  if (base.empty()) {
    return child;
  }
  if (base.back() == L'\\') {
    return base + child;
  }
  return base + L'\\' + child;
}

bool isSlash(wchar_t c) noexcept { return c == L'\\' || c == L'/'; }

bool isAsciiLetter(wchar_t c) noexcept {
  return (c >= L'A' && c <= L'Z') || (c >= L'a' && c <= L'z');
}

bool isDriveAbsolute(const std::wstring &path) noexcept {
  return path.size() >= 3 && isAsciiLetter(path[0]) && path[1] == L':' &&
         isSlash(path[2]);
}

bool isUncAbsolute(const std::wstring &path) noexcept {
  return path.size() >= 5 && isSlash(path[0]) && isSlash(path[1]) &&
         path[0] == L'\\' && path[1] == L'\\' && path[2] != L'?' &&
         path[2] != L'.';
}

std::wstring apiPath(const std::wstring &path) {
  std::wstring native;
  if (path.rfind(L"\\\\?\\", 0) == 0) {
    native = path;
  } else if (isDriveAbsolute(path)) {
    native = L"\\\\?\\" + path;
  } else if (isUncAbsolute(path)) {
    native = L"\\\\?\\UNC\\" + path.substr(2);
  } else {
    native = path;
  }
  std::replace(native.begin(), native.end(), L'/', L'\\');
  return native;
}

std::wstring randomName(std::size_t bytes = 16) {
  std::vector<std::uint8_t> random(bytes);
  if (!randomBytes(random.data(), static_cast<DWORD>(random.size()))) {
    return {};
  }
  static constexpr wchar_t digits[] = L"0123456789abcdef";
  std::wstring result;
  result.reserve(bytes * 2);
  for (std::uint8_t value : random) {
    result.push_back(digits[value >> 4]);
    result.push_back(digits[value & 15]);
  }
  return result;
}

UniqueFd createTemporaryFd() {
  std::wstring root;
  if (!getTempRoot(root)) {
    return UniqueFd {};
  }
  for (unsigned attempt = 0; attempt != 32; ++attempt) {
    const std::wstring name = randomName();
    if (name.empty()) {
      return UniqueFd {};
    }
    const std::wstring path = joinPath(root, L"pcb-fd-" + name + L".tmp");
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE,
                              FILE_SHARE_READ | FILE_SHARE_WRITE |
                                  FILE_SHARE_DELETE,
                              nullptr, CREATE_NEW,
                              FILE_ATTRIBUTE_TEMPORARY |
                                  FILE_FLAG_DELETE_ON_CLOSE,
                              nullptr);
    if (file == INVALID_HANDLE_VALUE) {
      if (GetLastError() == ERROR_FILE_EXISTS ||
          GetLastError() == ERROR_ALREADY_EXISTS) {
        continue;
      }
      return UniqueFd {};
    }
    const int fd = _open_osfhandle(reinterpret_cast<intptr_t>(file),
                                   _O_BINARY | _O_RDWR);
    if (fd < 0) {
      CloseHandle(file);
      return UniqueFd {};
    }
    _setmode(fd, _O_BINARY);
    return UniqueFd(fd);
  }
  return UniqueFd {};
}
bool finishOutgoingFd(UniqueFd &fd, std::uint64_t &totalBytes) {
  const __int64 end = _lseeki64(fd.get(), 0, SEEK_END);
  if (end < 0 || static_cast<std::uint64_t>(end) > kMaxFileArchiveBytes ||
      !seekFd(fd.get(), 0, SEEK_SET)) {
    return false;
  }
  totalBytes = static_cast<std::uint64_t>(end);
  return true;
}

void appendCommonHeader(std::vector<std::uint8_t> &out, std::uint16_t operation,
                        std::uint32_t count, std::uint64_t archiveBytes) {
  out.insert(out.end(), {'P', 'C', 'B', 'B'});
  append16(out, kWireVersion);
  append16(out, operation);
  append32(out, kCommonHeaderBytes);
  append32(out, count);
  append64(out, archiveBytes);
  append64(out, 0);
}

std::vector<std::uint8_t> commonHeader(std::uint16_t operation,
                                       std::uint32_t count,
                                       std::uint64_t archiveBytes) {
  std::vector<std::uint8_t> out;
  out.reserve(kCommonHeaderBytes);
  appendCommonHeader(out, operation, count, archiveBytes);
  return out;
}

struct CommonHeader {
  std::uint16_t operation = 0;
  std::uint32_t count = 0;
  std::uint64_t archiveBytes = 0;
};

bool parseCommon(const std::array<std::uint8_t, kCommonHeaderBytes> &bytes,
                 CommonHeader &header) {
  if (bytes[0] != 'P' || bytes[1] != 'C' || bytes[2] != 'B' ||
      bytes[3] != 'B' || load16(bytes.data() + 4) != kWireVersion ||
      load32(bytes.data() + 8) != kCommonHeaderBytes ||
      load64(bytes.data() + 24) != 0) {
    return false;
  }
  header.operation = load16(bytes.data() + 6);
  header.count = load32(bytes.data() + 12);
  header.archiveBytes = load64(bytes.data() + 16);
  return true;
}

class ArchiveReader {
public:
  ArchiveReader(int fd, std::uint64_t totalBytes)
      : fd_(fd), remaining_(totalBytes) {
    _setmode(fd_, _O_BINARY);
  }

  bool read(void *data, std::size_t bytes) {
    if (bytes > remaining_ || !readFd(fd_, data, bytes)) {
      return false;
    }
    remaining_ -= bytes;
    offset_ += bytes;
    return true;
  }
  bool skip(std::size_t bytes) {
    if (bytes > remaining_ ||
        !seekFd(fd_, static_cast<std::int64_t>(bytes), SEEK_CUR)) {
      return false;
    }
    remaining_ -= bytes;
    offset_ += bytes;
    return true;
  }
  bool seekEndAndCheckSize() {
    const __int64 end = _lseeki64(fd_, 0, SEEK_END);
    return end >= 0 && static_cast<std::uint64_t>(end) == offset_ + remaining_ &&
           seekFd(fd_, 0, SEEK_SET);
  }
  bool begin(CommonHeader &header) {
    std::array<std::uint8_t, kCommonHeaderBytes> bytes{};
    if (!seekFd(fd_, 0, SEEK_SET) || !read(bytes.data(), bytes.size()) ||
        !parseCommon(bytes, header) || header.archiveBytes != offset_ + remaining_) {
      return false;
    }
    return true;
  }
  std::uint64_t offset() const noexcept { return offset_; }
  std::uint64_t remaining() const noexcept { return remaining_; }

private:
  int fd_;
  std::uint64_t remaining_;
  std::uint64_t offset_ = 0;
};

// Reads a complete in-memory transfer. take() returns views into the buffer,
// so payloads are not copied.
class MemoryReader {
public:
  explicit MemoryReader(const std::vector<std::uint8_t> &bytes) noexcept
      : data_(bytes.data()), size_(bytes.size()) {}

  const std::uint8_t *take(std::size_t bytes) noexcept {
    if (bytes > size_ - offset_) {
      return nullptr;
    }
    const std::uint8_t *view = data_ + offset_;
    offset_ += bytes;
    return view;
  }
  bool read(void *data, std::size_t bytes) noexcept {
    const std::uint8_t *view = take(bytes);
    if (!view) {
      return false;
    }
    std::memcpy(data, view, bytes);
    return true;
  }
  bool begin(CommonHeader &header) noexcept {
    std::array<std::uint8_t, kCommonHeaderBytes> bytes{};
    return offset_ == 0 && read(bytes.data(), bytes.size()) &&
           parseCommon(bytes, header) && header.archiveBytes == size_;
  }
  std::uint64_t remaining() const noexcept { return size_ - offset_; }

private:
  const std::uint8_t *data_;
  std::size_t size_;
  std::size_t offset_ = 0;
};

bool utf8ToWide(const std::string &input, std::wstring &output) {
  if (input.empty() || input.size() > INT_MAX) {
    return false;
  }
  const int count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
                                        input.data(),
                                        static_cast<int>(input.size()), nullptr, 0);
  if (count <= 0) {
    return false;
  }
  output.resize(static_cast<std::size_t>(count));
  return MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, input.data(),
                             static_cast<int>(input.size()), output.data(),
                             count) == count;
}

bool wideToUtf8(const std::wstring &input, std::string &output) {
  if (input.empty() || input.size() > INT_MAX) {
    return false;
  }
  const int count = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS,
                                        input.data(),
                                        static_cast<int>(input.size()), nullptr,
                                        0, nullptr, nullptr);
  if (count <= 0) {
    return false;
  }
  output.resize(static_cast<std::size_t>(count));
  return WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, input.data(),
                             static_cast<int>(input.size()), output.data(),
                             count, nullptr, nullptr) == count;
}

bool driveLetterReserved(const std::wstring &component) {
  const std::size_t dot = component.find(L'.');
  std::wstring stem = component.substr(0, dot);
  for (wchar_t &c : stem) {
    if (c >= L'a' && c <= L'z') {
      c = static_cast<wchar_t>(c - L'a' + L'A');
    }
  }
  if (stem == L"CON" || stem == L"PRN" || stem == L"AUX" || stem == L"NUL" ||
      stem == L"CONIN$" || stem == L"CONOUT$") {
    return true;
  }
  if (stem.size() == 4 && stem[3] >= L'1' && stem[3] <= L'9') {
    const std::wstring prefix = stem.substr(0, 3);
    return prefix == L"COM" || prefix == L"LPT";
  }
  return false;
}

bool validComponent(const std::wstring &component) {
  if (component.empty() || component.size() > kMaxComponentUnits ||
      component == L"." || component == L".." || component.back() == L' ' ||
      component.back() == L'.') {
    return false;
  }
  for (wchar_t c : component) {
    if (c < 32 || c == L'<' || c == L'>' || c == L':' || c == L'"' ||
        c == L'/' || c == L'\\' || c == L'|' || c == L'?' || c == L'*') {
      return false;
    }
  }
  return !driveLetterReserved(component);
}

bool validateRelativePath(const std::string &name, std::wstring &wide,
                          std::size_t *depthOut = nullptr) {
  if (name.empty() || name.size() > kMaxRelativePathBytes ||
      name.front() == L'/' || name.back() == L'/' ||
      name.find('\\') != std::string::npos ||
      !utf8ToWide(name, wide) || wide.size() > kMaxRelativePathBytes) {
    return false;
  }
  std::size_t depth = 0;
  std::size_t start = 0;
  while (start <= wide.size()) {
    const std::size_t slash = wide.find(L'/', start);
    const std::size_t end = slash == std::wstring::npos ? wide.size() : slash;
    if (!validComponent(wide.substr(start, end - start)) || ++depth > kMaxPathDepth) {
      return false;
    }
    if (slash == std::wstring::npos) {
      break;
    }
    start = slash + 1;
  }
  if (depthOut) {
    *depthOut = depth;
  }
  return true;
}

struct FileEntry {
  std::uint32_t kind = 0;
  std::uint32_t flags = 0;
  std::int32_t parent = -1;
  std::uint64_t size = 0;
  std::uint64_t lastWrite = 0;
  std::array<std::uint8_t, 32> hash{};
  std::string name;
  std::wstring wideName;
  std::wstring sourcePath;
};

bool equalInsensitive(const std::wstring &a, const std::wstring &b,
                      bool &comparisonFailed) {
  comparisonFailed = false;
  if (a.size() > INT_MAX || b.size() > INT_MAX) {
    comparisonFailed = true;
    return false;
  }
  const int result = CompareStringOrdinal(a.data(), static_cast<int>(a.size()),
                                          b.data(), static_cast<int>(b.size()),
                                          TRUE);
  if (result == 0) {
    comparisonFailed = true;
    return false;
  }
  return result == CSTR_EQUAL;
}

bool duplicatePath(const std::vector<FileEntry> &entries,
                   const std::wstring &candidate) {
  for (const FileEntry &entry : entries) {
    bool failed = false;
    const bool equal = equalInsensitive(entry.wideName, candidate, failed);
    if (failed || equal) {
      return true;
    }
  }
  return false;
}

bool validateEntryRelationship(const std::vector<FileEntry> &entries,
                               const FileEntry &entry) {
  std::size_t depth = 0;
  std::wstring scratch;
  if (!validateRelativePath(entry.name, scratch, &depth)) {
    return false;
  }
  if (entry.parent == -1) {
    return depth == 1;
  }
  if (entry.parent < 0 || static_cast<std::size_t>(entry.parent) >= entries.size()) {
    return false;
  }
  const FileEntry &parent = entries[static_cast<std::size_t>(entry.parent)];
  if (parent.kind != kDirectoryKind) {
    return false;
  }
  std::size_t parentDepth = 0;
  if (!validateRelativePath(parent.name, scratch, &parentDepth)) {
    return false;
  }
  return depth == parentDepth + 1 &&
         entry.wideName.size() > parent.wideName.size() + 1 &&
         entry.wideName.compare(0, parent.wideName.size(), parent.wideName) == 0 &&
         entry.wideName[parent.wideName.size()] == L'/';
}

bool validateSourcePath(const std::wstring &path) {
  std::wstring checked = path;
  if (checked.rfind(L"\\\\?\\UNC\\", 0) == 0) {
    checked = L"\\\\" + checked.substr(8);
  } else if (checked.rfind(L"\\\\?\\", 0) == 0) {
    checked.erase(0, 4);
  }
  if (!isDriveAbsolute(checked) && !isUncAbsolute(checked)) {
    return false;
  }
  const std::size_t colonStart = isDriveAbsolute(checked) ? 2 : 0;
  if (checked.find(L':', colonStart) != std::wstring::npos) {
    return false;
  }
  return checked.find(L'\0') == std::wstring::npos;
}

bool sourceLeaf(const std::wstring &source, std::wstring &leaf) {
  std::wstring trimmed = source;
  while (trimmed.size() > 1 && isSlash(trimmed.back())) {
    trimmed.pop_back();
  }
  const std::size_t slash = trimmed.find_last_of(L"\\/");
  if (slash == std::wstring::npos || slash + 1 >= trimmed.size()) {
    return false;
  }
  leaf = trimmed.substr(slash + 1);
  return validComponent(leaf);
}

std::uint64_t fileTimeValue(const FILETIME &value) noexcept {
  return static_cast<std::uint64_t>(value.dwLowDateTime) |
         (static_cast<std::uint64_t>(value.dwHighDateTime) << 32);
}

FILETIME toFileTime(std::uint64_t value) noexcept {
  FILETIME result{};
  result.dwLowDateTime = static_cast<DWORD>(value);
  result.dwHighDateTime = static_cast<DWORD>(value >> 32);
  return result;
}

struct SourceInfo {
  BY_HANDLE_FILE_INFORMATION info{};
  bool directory = false;
};

UniqueHandle openSource(const std::wstring &path, SourceInfo &source) {
  const std::wstring nativePath = apiPath(path);
  UniqueHandle handle(CreateFileW(nativePath.c_str(), GENERIC_READ,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE |
                                      FILE_SHARE_DELETE,
                                  nullptr, OPEN_EXISTING,
                                  FILE_FLAG_BACKUP_SEMANTICS |
                                      FILE_FLAG_OPEN_REPARSE_POINT,
                                  nullptr));
  if (!handle.valid() ||
      !GetFileInformationByHandle(handle.get(), &source.info)) {
    return UniqueHandle {};
  }
  const DWORD attributes = source.info.dwFileAttributes;
  if ((attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0 ||
      (attributes & FILE_ATTRIBUTE_DEVICE) != 0 ||
      GetFileType(handle.get()) != FILE_TYPE_DISK) {
    return UniqueHandle {};
  }
  source.directory = (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
  return handle;
}

std::uint64_t sourceSize(const SourceInfo &source) noexcept {
  return static_cast<std::uint64_t>(source.info.nFileSizeLow) |
         (static_cast<std::uint64_t>(source.info.nFileSizeHigh) << 32);
}

bool addSourceEntry(const std::wstring &sourcePath,
                    const std::wstring &relativeWide, std::int32_t parent,
                    std::vector<FileEntry> &entries,
                    std::uint64_t &totalFileBytes) {
  if (entries.size() >= kMaxFileEntries) {
    return false;
  }
  FileEntry entry;
  entry.parent = parent;
  entry.sourcePath = sourcePath;
  if (!wideToUtf8(relativeWide, entry.name) ||
      !validateRelativePath(entry.name, entry.wideName) ||
      duplicatePath(entries, entry.wideName)) {
    return false;
  }
  SourceInfo source;
  UniqueHandle handle = openSource(sourcePath, source);
  if (!handle.valid()) {
    return false;
  }
  entry.kind = source.directory ? kDirectoryKind : kRegularFileKind;
  entry.flags = (source.info.dwFileAttributes & FILE_ATTRIBUTE_READONLY)
                    ? kReadOnlyFlag
                    : 0;
  entry.lastWrite = fileTimeValue(source.info.ftLastWriteTime);
  if (!source.directory) {
    entry.size = sourceSize(source);
    if (entry.size > kMaxFileArchiveBytes ||
        !checkedAdd(totalFileBytes, entry.size, totalFileBytes) ||
        totalFileBytes > kMaxFileArchiveBytes) {
      return false;
    }
  }
  entries.push_back(std::move(entry));
  if (source.directory) {
    const std::size_t ownIndex = entries.size() - 1;
    const std::wstring pattern = apiPath(joinPath(sourcePath, L"*"));
    WIN32_FIND_DATAW data{};
    HANDLE rawFind = FindFirstFileW(pattern.c_str(), &data);
    if (rawFind == INVALID_HANDLE_VALUE) {
      return GetLastError() == ERROR_NO_MORE_FILES;
    }

    do {
      if ((data.cFileName[0] == L'.' && data.cFileName[1] == L'\0') ||
          (data.cFileName[0] == L'.' && data.cFileName[1] == L'.' &&
           data.cFileName[2] == L'\0')) {
        continue;
      }
      const std::wstring childSource = joinPath(sourcePath, data.cFileName);
      const std::wstring childRelative = relativeWide + L'/' + data.cFileName;
      if (!addSourceEntry(childSource, childRelative,
                          static_cast<std::int32_t>(ownIndex), entries,
                          totalFileBytes)) {
        FindClose(rawFind);
        return false;
      }
    } while (FindNextFileW(rawFind, &data));
    const DWORD error = GetLastError();
    FindClose(rawFind);
    if (error != ERROR_NO_MORE_FILES) {
      return false;
    }
  }
  return true;
}

bool expandSources(const std::vector<std::wstring> &sources,
                   std::vector<FileEntry> &entries,
                   std::uint64_t &totalFileBytes) {
  totalFileBytes = 0;
  for (const std::wstring &source : sources) {
    if (!validateSourcePath(source)) {
      return false;
    }
    std::wstring leaf;
    if (!sourceLeaf(source, leaf)) {
      return false;
    }
    if (!addSourceEntry(source, leaf, -1, entries, totalFileBytes)) {
      return false;
    }
  }
  return !entries.empty();
}

bool readWholeSource(const FileEntry &entry, int archiveFd,
                     std::array<std::uint8_t, 32> &digest) {
  SourceInfo source;
  UniqueHandle file = openSource(entry.sourcePath, source);
  if (!file.valid() || source.directory || sourceSize(source) != entry.size ||
      fileTimeValue(source.info.ftLastWriteTime) != entry.lastWrite) {
    return false;
  }
  Sha256 hash;
  if (!hash.good()) {
    return false;
  }
  std::vector<std::uint8_t> buffer(
      static_cast<std::size_t>(std::min<std::uint64_t>(entry.size, kIoChunk)));
  std::uint64_t remaining = entry.size;
  while (remaining != 0) {
    const DWORD requested = static_cast<DWORD>(
        std::min<std::uint64_t>(remaining, buffer.size()));
    DWORD done = 0;
    if (!ReadFile(file.get(), buffer.data(), requested, &done, nullptr) ||
        done == 0 || !hash.update(buffer.data(), done) ||
        !writeFd(archiveFd, buffer.data(), done)) {
      return false;
    }
    remaining -= done;
  }
  std::uint8_t extra = 0;
  DWORD extraBytes = 0;
  if (!ReadFile(file.get(), &extra, 1, &extraBytes, nullptr) || extraBytes != 0) {
    return false;
  }
  BY_HANDLE_FILE_INFORMATION after{};
  if (!GetFileInformationByHandle(file.get(), &after)) {
    return false;
  }
  const std::uint64_t afterSize =
      static_cast<std::uint64_t>(after.nFileSizeLow) |
      (static_cast<std::uint64_t>(after.nFileSizeHigh) << 32);
  if (afterSize != entry.size ||
      fileTimeValue(after.ftLastWriteTime) != entry.lastWrite ||
      (after.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0 ||
      !hash.finish(digest)) {
    return false;
  }
  return true;
}

bool serializeFiles(std::vector<FileEntry> &entries,
                    std::uint64_t totalFileBytes, UniqueFd &output,
                    std::uint64_t &totalBytes) {
  totalBytes = kCommonHeaderBytes;
  for (const FileEntry &entry : entries) {
    const std::uint64_t recordBytes =
        static_cast<std::uint64_t>(kFileRecordHeaderBytes) + entry.name.size() +
        (entry.kind == kRegularFileKind ? entry.size : 0);
    if (!checkedAdd(totalBytes, recordBytes, totalBytes)) {
      return false;
    }
  }
  if (totalBytes > kMaxFileArchiveBytes || totalFileBytes > kMaxFileArchiveBytes) {
    return false;
  }
  output = createTemporaryFd();
  if (output.get() < 0 ||
      !writeFd(output.get(), commonHeader(kFileArchiveFormatId,
                                         static_cast<std::uint32_t>(entries.size()),
                                         totalBytes))) {
    return false;
  }
  for (FileEntry &entry : entries) {
    const __int64 recordOffset = _lseeki64(output.get(), 0, SEEK_CUR);
    if (recordOffset < 0) {
      return false;
    }
    std::vector<std::uint8_t> header;
    header.reserve(kFileRecordHeaderBytes);
    append32(header, entry.kind);
    append32(header, entry.flags);
    append32(header, static_cast<std::uint32_t>(entry.name.size()));
    append32(header, static_cast<std::uint32_t>(entry.parent));
    append64(header, entry.size);
    append64(header, entry.lastWrite);
    header.insert(header.end(), 32, 0);
    if (!writeFd(output.get(), header) || !writeFd(output.get(), entry.name)) {
      return false;
    }
    if (entry.kind == kRegularFileKind) {
      std::array<std::uint8_t, 32> digest{};
      if (!readWholeSource(entry, output.get(), digest)) {
        return false;
      }
      entry.hash = digest;
      if (!seekFd(output.get(), recordOffset + 32, SEEK_SET) ||
          !writeFd(output.get(), digest.data(), digest.size()) ||
          !seekFd(output.get(), 0, SEEK_END)) {
        return false;
      }
    }
  }
  return finishOutgoingFd(output, totalBytes) && totalBytes <= kMaxFileArchiveBytes;
}

struct Representation {
  std::uint32_t kind = 0;
  std::vector<std::uint8_t> bytes;
};

// A validated representation inside storage owned by the caller.
struct RepresentationView {
  std::uint32_t kind = 0;
  const std::uint8_t *data = nullptr;
  std::size_t size = 0;
};

void appendRepresentationHeader(std::vector<std::uint8_t> &out,
                                const Representation &format) {
  append32(out, format.kind);
  append32(out, 0);
  append64(out, format.bytes.size());
}

// Sets totalBytes to the exact snapshot size. Over 64 MiB, uncompressed
// CF_DIB is dropped first when a compressed image is present.
bool planSnapshot(std::vector<Representation> &formats,
                  std::uint64_t &totalBytes) {
  auto computeTotal = [](const std::vector<Representation> &items,
                          std::uint64_t &bytesOut) -> bool {
    bytesOut = kCommonHeaderBytes;
    for (const Representation &format : items) {
      if (!checkedAdd(bytesOut, kRepresentationHeaderBytes + format.bytes.size(),
                      bytesOut)) {
        return false;
      }
    }
    return true;
  };
  if (!computeTotal(formats, totalBytes)) {
    return false;
  }
  if (totalBytes > kMaxSnapshotBytes) {
    const bool hasCompressedImage = std::any_of(
        formats.begin(), formats.end(), [](const Representation &item) {
          return item.kind == kPngKind || item.kind == kJpegKind ||
                 item.kind == kJfifKind;
        });
    if (hasCompressedImage) {
      formats.erase(std::remove_if(formats.begin(), formats.end(),
                                   [](const Representation &item) {
                                     return item.kind == kDibKind;
                                   }),
                    formats.end());
      if (!computeTotal(formats, totalBytes)) {
        return false;
      }
    }
  }
  return !formats.empty() && formats.size() <= kMaxRepresentations &&
         totalBytes <= kMaxSnapshotBytes;
}

// %TEMP% path. totalBytes enters as the planned size and leaves as the
// file's exact length.
bool serializeRepresentations(const std::vector<Representation> &formats,
                              UniqueFd &output, std::uint64_t &totalBytes) {
  output = createTemporaryFd();
  if (output.get() < 0 ||
      !writeFd(output.get(), commonHeader(kSnapshotFormatId,
                                          static_cast<std::uint32_t>(formats.size()),
                                          totalBytes))) {
    return false;
  }
  for (const Representation &format : formats) {
    std::vector<std::uint8_t> header;
    header.reserve(kRepresentationHeaderBytes);
    appendRepresentationHeader(header, format);
    if (!writeFd(output.get(), header) || !writeFd(output.get(), format.bytes)) {
      return false;
    }
  }
  return finishOutgoingFd(output, totalBytes) && totalBytes <= kMaxSnapshotBytes;
}

// In-memory path for a planned snapshot of at most kInMemoryStagingMaxBytes.
// It produces the same bytes as serializeRepresentations and no file.
bool serializeRepresentationsToBytes(const std::vector<Representation> &formats,
                                     std::uint64_t totalBytes,
                                     std::vector<std::uint8_t> &out) {
  if (totalBytes > kInMemoryStagingMaxBytes) {
    return false;
  }
  out.clear();
  out.reserve(static_cast<std::size_t>(totalBytes));
  appendCommonHeader(out, kSnapshotFormatId,
                     static_cast<std::uint32_t>(formats.size()), totalBytes);
  for (const Representation &format : formats) {
    appendRepresentationHeader(out, format);
    out.insert(out.end(), format.bytes.begin(), format.bytes.end());
  }
  return out.size() == totalBytes;
}

// Representation parsing follows. The fd and memory readers share the same
// record checks.

bool snapshotCommonValid(const CommonHeader &common) noexcept {
  return common.operation == kSnapshotFormatId && common.count != 0 &&
         common.count <= kMaxRepresentations;
}

bool parseRepresentationHeader(
    const std::array<std::uint8_t, kRepresentationHeaderBytes> &header,
    std::uint64_t remaining, const std::vector<RepresentationView> &prior,
    std::uint32_t &kind, std::size_t &size) {
  kind = load32(header.data());
  const std::uint64_t declared = load64(header.data() + 8);
  if (load32(header.data() + 4) != 0 || kind < kTextKind ||
      declared == 0 || declared > remaining || declared > SIZE_MAX) {
    return false;
  }
  for (const RepresentationView &view : prior) {
    if (view.kind == kind) {
      return false;
    }
  }
  if (kind == kTextKind && (declared < 2 || (declared & 1) != 0)) {
    return false;
  }
  size = static_cast<std::size_t>(declared);
  return true;
}

bool representationPayloadValid(std::uint32_t kind, const std::uint8_t *data,
                                std::size_t size) noexcept {
  return kind != kTextKind || (data[size - 2] == 0 && data[size - 1] == 0);
}

// Parses an fd transfer. views point into storage.
bool parseRepresentations(int fd, std::uint64_t totalBytes,
                          std::vector<Representation> &storage,
                          std::vector<RepresentationView> &views) {
  ArchiveReader reader(fd, totalBytes);
  CommonHeader common;
  if (!reader.seekEndAndCheckSize() || !reader.begin(common) ||
      !snapshotCommonValid(common)) {
    return false;
  }
  storage.reserve(common.count);
  views.reserve(common.count);
  for (std::uint32_t index = 0; index != common.count; ++index) {
    std::array<std::uint8_t, kRepresentationHeaderBytes> header{};
    Representation format;
    std::size_t size = 0;
    if (!reader.read(header.data(), header.size()) ||
        !parseRepresentationHeader(header, reader.remaining(), views,
                                   format.kind, size)) {
      return false;
    }
    if (format.kind > kXmlSpreadsheetKind) {
      if (!reader.skip(size)) {
        return false;
      }
      continue;
    }
    format.bytes.resize(size);
    if (!reader.read(format.bytes.data(), size) ||
        !representationPayloadValid(format.kind, format.bytes.data(), size)) {
      return false;
    }
    views.push_back(RepresentationView{format.kind, format.bytes.data(), size});
    storage.push_back(std::move(format));
  }
  return reader.remaining() == 0 && !views.empty();
}

// Parses an in-memory transfer. views point into bytes.
bool parseRepresentations(const std::vector<std::uint8_t> &bytes,
                          std::vector<RepresentationView> &views) {
  MemoryReader reader(bytes);
  CommonHeader common;
  if (!reader.begin(common) || !snapshotCommonValid(common)) {
    return false;
  }
  views.reserve(common.count);
  for (std::uint32_t index = 0; index != common.count; ++index) {
    std::array<std::uint8_t, kRepresentationHeaderBytes> header{};
    std::uint32_t kind = 0;
    std::size_t size = 0;
    if (!reader.read(header.data(), header.size()) ||
        !parseRepresentationHeader(header, reader.remaining(), views, kind,
                                   size)) {
      return false;
    }
    const std::uint8_t *data = reader.take(size);
    if (!data) {
      return false;
    }
    if (kind > kXmlSpreadsheetKind) {
      continue;
    }
    if (!representationPayloadValid(kind, data, size)) {
      return false;
    }
    views.push_back(RepresentationView{kind, data, size});
  }
  return reader.remaining() == 0 && !views.empty();
}

class ScopedClipboard {
public:
  ScopedClipboard() = default;
  ~ScopedClipboard() {
    if (open_) {
      CloseClipboard();
    }
  }
  bool open(HWND owner) {
    for (unsigned attempt = 0; attempt != 10; ++attempt) {
      if (OpenClipboard(owner)) {
        open_ = true;
        return true;
      }
      if (attempt != 9) {
        Sleep(5);
      }
    }
    return false;
  }
  void close() {
    if (open_) {
      CloseClipboard();
      open_ = false;
    }
  }

private:
  bool open_ = false;
};

bool cloneGlobal(HGLOBAL global, std::size_t maximum,
                 std::vector<std::uint8_t> &bytes) {
  if (!global) {
    return false;
  }
  const SIZE_T size = GlobalSize(global);
  if (size == 0 || size > maximum) {
    return false;
  }
  const void *locked = GlobalLock(global);
  if (!locked) {
    return false;
  }
  try {
    bytes.resize(size);
    std::memcpy(bytes.data(), locked, size);
  } catch (...) {
    GlobalUnlock(global);
    return false;
  }
  GlobalUnlock(global);
  return true;
}

bool parseDropFiles(const std::vector<std::uint8_t> &bytes,
                    std::vector<std::wstring> &sources) {
  if (bytes.size() < sizeof(DROPFILES) + 4) {
    return false;
  }
  DROPFILES drop{};
  std::memcpy(&drop, bytes.data(), sizeof(drop));
  if (!drop.fWide || drop.pFiles < sizeof(DROPFILES) ||
      drop.pFiles >= bytes.size() || (drop.pFiles & 1) != 0) {
    return false;
  }
  const auto *p = reinterpret_cast<const wchar_t *>(bytes.data() + drop.pFiles);
  const std::size_t availableUnits = (bytes.size() - drop.pFiles) / sizeof(wchar_t);
  std::size_t unit = 0;
  bool doubleNull = false;
  while (unit < availableUnits) {
    if (p[unit] == L'\0') {
      doubleNull = true;
      break;
    }
    const std::size_t start = unit;
    while (unit < availableUnits && p[unit] != L'\0') {
      ++unit;
    }
    if (unit >= availableUnits || unit == start || unit - start > 32767 ||
        sources.size() >= kMaxFileEntries) {
      return false;
    }
    sources.emplace_back(p + start, unit - start);
    ++unit;
    if (unit >= availableUnits) {
      return false;
    }
  }
  if (!doubleNull) {
    return false;
  }
  return !sources.empty();
}

struct FormatMap {
  UINT clipboardFormat = 0;
  std::uint32_t kind = 0;
};

enum class CloneResult { Success, OpenFailed, Stale, NoContent, Invalid };

// Many programs announce a copy first and add the content a moment later (all
// .NET programs do). GetClipboardData() then waits for the owner, while the owner
// waits for the clipboard that we hold open, and the user's copy fails. So never
// open the clipboard while its owner is busy.
bool clipboardOwnerAnswers() {
  const HWND owner = GetClipboardOwner();
  if (!owner) {
    return true;  // The content is complete and needs no owner.
  }
  DWORD_PTR ignored = 0;
  if (SendMessageTimeoutW(owner, WM_NULL, 0, 0, SMTO_ABORTIFHUNG, kOwnerReplyMs,
                          &ignored) != 0) {
    return true;
  }
  const DWORD error = GetLastError();
  return error == ERROR_INVALID_WINDOW_HANDLE || error == ERROR_ACCESS_DENIED;
}

CloneResult cloneClipboard(HWND owner, DWORD expectedSequence,
                           bool allowExtendedFormats,
                           const std::array<FormatMap, kMaxRepresentations> &maps,
                           std::vector<Representation> &formats,
                           std::vector<std::wstring> &sources,
                           std::uint32_t &outgoingFormat,
                           UINT remoteMarker, bool &fromRemote) {
  if (GetClipboardSequenceNumber() != expectedSequence) {
    return CloneResult::Stale;
  }
  if (!clipboardOwnerAnswers()) {
    return CloneResult::OpenFailed;
  }
  ScopedClipboard clipboard;
  if (!clipboard.open(owner)) {
    return CloneResult::OpenFailed;
  }
  if (GetClipboardSequenceNumber() != expectedSequence) {
    return CloneResult::Stale;
  }
  fromRemote = remoteMarker != 0 && IsClipboardFormatAvailable(remoteMarker);
  if (IsClipboardFormatAvailable(CF_HDROP)) {
    std::vector<std::uint8_t> bytes;
    if (!cloneGlobal(static_cast<HGLOBAL>(GetClipboardData(CF_HDROP)),
                     kMaxDropBytes, bytes) ||
        !parseDropFiles(bytes, sources)) {
      return CloneResult::Invalid;
    }
    clipboard.close();
    outgoingFormat = kFileArchiveFormatId;
    return CloneResult::Success;
  }
  for (const FormatMap &map : maps) {
    if ((!allowExtendedFormats &&
         (map.kind == kSvgKind || map.kind == kXmlSpreadsheetKind)) ||
        !IsClipboardFormatAvailable(map.clipboardFormat)) {
      continue;
    }
    Representation format;
    format.kind = map.kind;
    if (!cloneGlobal(
            static_cast<HGLOBAL>(GetClipboardData(map.clipboardFormat)),
            kMaxSnapshotBytes, format.bytes)) {
      if (GetClipboardSequenceNumber() != expectedSequence) {
        return CloneResult::Stale;
      }
      continue;
    }
    if (map.kind == kTextKind) {
      const std::size_t units = format.bytes.size() / sizeof(wchar_t);
      std::size_t nulUnit = units;
      for (std::size_t unit = 0; unit != units; ++unit) {
        if (format.bytes[unit * 2] == 0 && format.bytes[unit * 2 + 1] == 0) {
          nulUnit = unit;
          break;
        }
      }
      if (nulUnit == units) {
        continue;
      }
      format.bytes.resize((nulUnit + 1) * sizeof(wchar_t));
    }
    formats.push_back(std::move(format));
  }
  clipboard.close();
  outgoingFormat = kSnapshotFormatId;
  return formats.empty() ? CloneResult::NoContent : CloneResult::Success;
}

using ContentKey = std::array<std::uint8_t, 32>;

// Identifies clipboard content, so that a copy that comes back can be recognized.
bool contentKey(const std::vector<Representation> &formats,
                const std::vector<FileEntry> &files, ContentKey &key) {
  Sha256 hash;
  for (const Representation &format : formats) {
    const std::uint64_t size = format.bytes.size();
    if (!hash.update(&format.kind, sizeof(format.kind)) ||
        !hash.update(&size, sizeof(size)) ||
        !hash.update(format.bytes.data(), format.bytes.size())) {
      return false;
    }
  }
  for (const FileEntry &file : files) {
    if (!hash.update(&file.kind, sizeof(file.kind)) ||
        !hash.update(&file.parent, sizeof(file.parent)) ||
        !hash.update(&file.size, sizeof(file.size)) ||
        !hash.update(file.hash.data(), file.hash.size()) ||
        !hash.update(file.name.c_str(), file.name.size() + 1)) {
      return false;
    }
  }
  return hash.finish(key);
}

enum class CommitResult { Applied, Stale, Failed };

CommitResult commitClipboard(HWND owner, DWORD expectedSequence,
                             std::vector<GlobalBuffer> &buffers,
                             const std::vector<UINT> &formats,
                             UINT remoteMarker, bool &clipboardChanged) {
  clipboardChanged = false;
  if (buffers.empty() || buffers.size() != formats.size()) {
    return CommitResult::Failed;
  }
  ScopedClipboard clipboard;
  if (!clipboard.open(owner)) {
    return CommitResult::Failed;
  }
  if (GetClipboardSequenceNumber() != expectedSequence) {
    return CommitResult::Stale;
  }
  if (!EmptyClipboard()) {
    return CommitResult::Failed;
  }
  clipboardChanged = true;
  for (std::size_t index = 0; index != buffers.size(); ++index) {
    if (!SetClipboardData(formats[index], buffers[index].get())) {
      // Do not expose a partial remote snapshot. The old clipboard cannot be
      // restored after EmptyClipboard, so rollback leaves an empty clipboard.
      EmptyClipboard();
      clipboard.close();
      return CommitResult::Failed;
    }
    buffers[index].release();
  }
  // Other copies of this program see that the content came from a remote PC.
  // Any later copy by the user empties the clipboard and removes the marker.
  GlobalBuffer marker;
  if (remoteMarker != 0 && marker.allocate(1) &&
      SetClipboardData(remoteMarker, marker.get())) {
    marker.release();
  }
  clipboard.close();
  return CommitResult::Applied;
}

bool makeGlobal(const void *data, std::size_t bytes, GlobalBuffer &buffer) {
  if (bytes == 0 || !buffer.allocate(bytes)) {
    return false;
  }
  void *locked = GlobalLock(buffer.get());
  if (!locked) {
    return false;
  }
  std::memcpy(locked, data, bytes);
  GlobalUnlock(buffer.get());
  return true;
}

bool prepareRepresentations(const std::vector<RepresentationView> &formats,
                            const std::array<FormatMap, kMaxRepresentations> &maps,
                            std::vector<GlobalBuffer> &buffers,
                            std::vector<UINT> &nativeFormats) {
  for (const RepresentationView &format : formats) {
    const auto found = std::find_if(
        maps.begin(), maps.end(), [&](const FormatMap &map) {
          return map.kind == format.kind;
        });
    if (found == maps.end()) {
      return false;
    }
    GlobalBuffer buffer;
    if (!makeGlobal(format.data, format.size, buffer)) {
      return false;
    }
    nativeFormats.push_back(found->clipboardFormat);
    buffers.push_back(std::move(buffer));
  }
  return true;
}

bool removeTree(const std::wstring &root);

bool removeChildren(const std::wstring &root) {
  const std::wstring pattern = apiPath(joinPath(root, L"*"));
  WIN32_FIND_DATAW data{};
  HANDLE find = FindFirstFileW(pattern.c_str(), &data);
  if (find == INVALID_HANDLE_VALUE) {
    return GetLastError() == ERROR_NO_MORE_FILES;
  }
  bool good = true;
  do {
    if ((data.cFileName[0] == L'.' && data.cFileName[1] == L'\0') ||
        (data.cFileName[0] == L'.' && data.cFileName[1] == L'.' &&
         data.cFileName[2] == L'\0')) {
      continue;
    }
    const std::wstring path = joinPath(root, data.cFileName);
    const std::wstring nativePath = apiPath(path);
    SetFileAttributesW(nativePath.c_str(), FILE_ATTRIBUTE_NORMAL);
    if ((data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 &&
        (data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0) {
      good = removeTree(path) && good;
    } else if ((data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
      good = RemoveDirectoryW(nativePath.c_str()) != 0 && good;
    } else {
      good = DeleteFileW(nativePath.c_str()) != 0 && good;
    }
  } while (FindNextFileW(find, &data));
  const DWORD error = GetLastError();
  FindClose(find);
  return good && error == ERROR_NO_MORE_FILES;
}

bool removeTree(const std::wstring &root) {
  if (!removeChildren(root)) {
    return false;
  }
  const std::wstring nativePath = apiPath(root);
  SetFileAttributesW(nativePath.c_str(), FILE_ATTRIBUTE_NORMAL);
  return RemoveDirectoryW(nativePath.c_str()) != 0;
}

bool setEntryMetadata(const std::wstring &path, const FileEntry &entry) {
  const std::wstring nativePath = apiPath(path);
  UniqueHandle handle(CreateFileW(nativePath.c_str(), FILE_WRITE_ATTRIBUTES,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE |
                                      FILE_SHARE_DELETE,
                                  nullptr, OPEN_EXISTING,
                                  FILE_FLAG_BACKUP_SEMANTICS |
                                      FILE_FLAG_OPEN_REPARSE_POINT,
                                  nullptr));
  if (!handle.valid()) {
    return false;
  }
  const FILETIME modified = toFileTime(entry.lastWrite);
  if (!SetFileTime(handle.get(), nullptr, nullptr, &modified)) {
    return false;
  }
  handle.reset();
  DWORD attributes = GetFileAttributesW(nativePath.c_str());
  if (attributes == INVALID_FILE_ATTRIBUTES) {
    return false;
  }
  if (entry.flags & kReadOnlyFlag) {
    attributes |= FILE_ATTRIBUTE_READONLY;
  } else {
    attributes &= ~static_cast<DWORD>(FILE_ATTRIBUTE_READONLY);
  }
  return SetFileAttributesW(nativePath.c_str(), attributes) != 0;
}

struct StagingArea {
  ~StagingArea() {
    if (!committed && !root.empty()) {
      removeTree(root);
    }
  }
  std::wstring root;
  std::wstring payload;
  std::wstring parts;
  bool committed = false;
};

bool createStagingArea(StagingArea &stage) {
  std::wstring temp;
  if (!getTempRoot(temp)) {
    return false;
  }
  for (unsigned attempt = 0; attempt != 32; ++attempt) {
    const std::wstring name = randomName();
    if (name.empty()) {
      return false;
    }
    const std::wstring root = joinPath(temp, L"ProductivityClipboard-" + name);
    if (!CreateDirectoryW(apiPath(root).c_str(), nullptr)) {
      if (GetLastError() == ERROR_ALREADY_EXISTS) {
        continue;
      }
      return false;
    }
    stage.root = root;
    stage.payload = joinPath(root, L"payload");
    stage.parts = joinPath(root, L"parts");
    return CreateDirectoryW(apiPath(stage.payload).c_str(), nullptr) &&
           CreateDirectoryW(apiPath(stage.parts).c_str(), nullptr);
  }
  return false;
}

std::wstring nativeEntryName(const std::wstring &name) {
  std::wstring native = name;
  std::replace(native.begin(), native.end(), L'/', L'\\');
  return native;
}

std::wstring entryParentPath(const StagingArea &stage,
                             const std::vector<FileEntry> &entries,
                             const FileEntry &entry) {
  if (entry.parent == -1) {
    return stage.payload;
  }
  const FileEntry &parent = entries[static_cast<std::size_t>(entry.parent)];
  return joinPath(stage.payload, nativeEntryName(parent.wideName));
}

std::wstring entryOutputPath(const StagingArea &stage,
                             const FileEntry &entry) {
  return joinPath(stage.payload, nativeEntryName(entry.wideName));
}

bool extractFileArchive(int fd, std::uint64_t totalBytes,
                        const std::atomic<bool> &stopping, StagingArea &stage,
                        std::vector<FileEntry> &entries) {
  ArchiveReader reader(fd, totalBytes);
  CommonHeader common;
  if (!reader.seekEndAndCheckSize() || !reader.begin(common) ||
      common.operation != kFileArchiveFormatId || common.count == 0 ||
      common.count > kMaxFileEntries || !createStagingArea(stage)) {
    return false;
  }
  std::uint64_t totalFileBytes = 0;
  std::vector<std::uint8_t> buffer;
  for (std::uint32_t index = 0; index != common.count; ++index) {
    if (stopping.load()) {
      return false;
    }
    std::array<std::uint8_t, kFileRecordHeaderBytes> header{};
    if (!reader.read(header.data(), header.size())) {
      return false;
    }
    FileEntry entry;
    entry.kind = load32(header.data());
    entry.flags = load32(header.data() + 4);
    const std::uint32_t nameBytes = load32(header.data() + 8);
    entry.parent = static_cast<std::int32_t>(load32(header.data() + 12));
    entry.size = load64(header.data() + 16);
    entry.lastWrite = load64(header.data() + 24);
    std::copy_n(header.data() + 32, entry.hash.size(), entry.hash.begin());
    if ((entry.kind != kRegularFileKind && entry.kind != kDirectoryKind) ||
        (entry.flags & ~kReadOnlyFlag) != 0 || nameBytes == 0 ||
        nameBytes > kMaxRelativePathBytes || nameBytes > reader.remaining()) {
      return false;
    }
    entry.name.resize(nameBytes);
    if (!reader.read(entry.name.data(), entry.name.size())) {
      return false;
    }
    if (!validateRelativePath(entry.name, entry.wideName)) {
      return false;
    }
    if (!validateEntryRelationship(entries, entry) ||
        duplicatePath(entries, entry.wideName)) {
      return false;
    }
    if (entry.kind == kDirectoryKind) {
      if (entry.size != 0 ||
          std::any_of(entry.hash.begin(), entry.hash.end(),
                      [](std::uint8_t value) { return value != 0; })) {
        return false;
      }
    } else if (entry.size > reader.remaining() ||
               !checkedAdd(totalFileBytes, entry.size, totalFileBytes) ||
               totalFileBytes > kMaxFileArchiveBytes) {
      return false;
    }
    const std::wstring parentPath = entryParentPath(stage, entries, entry);
    const std::wstring outputPath = entryOutputPath(stage, entry);
    if (entry.kind == kDirectoryKind) {
      if (!CreateDirectoryW(apiPath(outputPath).c_str(), nullptr)) {
        return false;
      }
    } else {
      if (GetFileAttributesW(apiPath(parentPath).c_str()) == INVALID_FILE_ATTRIBUTES) {
        return false;
      }
      const std::wstring partPath =
          joinPath(stage.parts, std::to_wstring(index) + L".part");
      UniqueHandle part(CreateFileW(apiPath(partPath).c_str(), GENERIC_WRITE,
                                    0, nullptr, CREATE_NEW,
                                    FILE_ATTRIBUTE_TEMPORARY, nullptr));
      if (!part.valid()) {
        return false;
      }
      Sha256 hash;
      if (!hash.good()) {
        return false;
      }
      const std::size_t bufferBytes = static_cast<std::size_t>(
          std::min<std::uint64_t>(entry.size, kIoChunk));
      if (buffer.size() < bufferBytes) {
        buffer.resize(bufferBytes);
      }
      std::uint64_t remaining = entry.size;
      while (remaining != 0) {
        const std::size_t requested = static_cast<std::size_t>(
            std::min<std::uint64_t>(remaining, buffer.size()));
        if (stopping.load() ||
            !reader.read(buffer.data(), requested) ||
            !hash.update(buffer.data(), requested) ||
            !writeHandle(part.get(), buffer.data(), requested)) {
          return false;
        }
        remaining -= requested;
        // flush() makes size and hash checks refer to complete disk reads.
        if (remaining == 0 && !FlushFileBuffers(part.get())) {
          return false;
        }
      }
      std::array<std::uint8_t, 32> actual{};
      if (!hash.finish(actual) || actual != entry.hash) {
        return false;
      }
      part.reset();
      if (!MoveFileW(apiPath(partPath).c_str(), apiPath(outputPath).c_str())) {
        return false;
      }
      if (!setEntryMetadata(outputPath, entry)) {
        return false;
      }
    }
    entries.push_back(std::move(entry));
  }
  if (reader.remaining() != 0 || stopping.load()) {
    return false;
  }
  for (auto it = entries.rbegin(); it != entries.rend(); ++it) {
    if (it->kind == kDirectoryKind &&
        !setEntryMetadata(entryOutputPath(stage, *it), *it)) {
      return false;
    }
  }
  if (!RemoveDirectoryW(apiPath(stage.parts).c_str())) {
    return false;
  }
  return true;
}

bool prepareDropFiles(const StagingArea &stage,
                      const std::vector<FileEntry> &entries,
                      UINT preferredDropEffect,
                      std::vector<GlobalBuffer> &buffers,
                      std::vector<UINT> &formats) {
  std::vector<wchar_t> list;
  for (const FileEntry &entry : entries) {
    if (entry.parent != -1) {
      continue;
    }
    const std::wstring absolute = entryOutputPath(stage, entry);
    list.insert(list.end(), absolute.begin(), absolute.end());
    list.push_back(L'\0');
  }
  list.push_back(L'\0');
  if (list.empty() || list.size() == 1) {
    return false;
  }
  const std::uint64_t bytes64 =
      static_cast<std::uint64_t>(sizeof(DROPFILES)) + list.size() * sizeof(wchar_t);
  if (bytes64 > SIZE_MAX) {
    return false;
  }
  GlobalBuffer drop;
  if (!drop.allocate(static_cast<SIZE_T>(bytes64))) {
    return false;
  }
  auto *memory = static_cast<std::uint8_t *>(GlobalLock(drop.get()));
  if (!memory) {
    return false;
  }
  std::memset(memory, 0, static_cast<std::size_t>(bytes64));
  DROPFILES header{};
  header.pFiles = sizeof(DROPFILES);
  header.fWide = TRUE;
  std::memcpy(memory, &header, sizeof(header));
  std::memcpy(memory + sizeof(header), list.data(), list.size() * sizeof(wchar_t));
  GlobalUnlock(drop.get());
  formats.push_back(CF_HDROP);
  buffers.push_back(std::move(drop));
  if (preferredDropEffect != 0) {
    const DWORD effect = DROPEFFECT_COPY;
    GlobalBuffer dropEffect;
    if (!makeGlobal(&effect, sizeof(effect), dropEffect)) {
      return false;
    }
    formats.push_back(preferredDropEffect);
    buffers.push_back(std::move(dropEffect));
  }
  return true;
}

std::uint64_t elapsedMicroseconds(
    std::chrono::steady_clock::time_point started) noexcept {
  const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
                           std::chrono::steady_clock::now() - started)
                           .count();
  return elapsed > 0 ? static_cast<std::uint64_t>(elapsed) : 0;
}

} // namespace

struct Manager::Impl {
  Impl() = default;

  // One queued remote transfer. A disk transfer owns fd. A memory snapshot
  // has fd -1 and owns bytes. Both kinds share one FIFO queue.
  struct Incoming {
    std::uint32_t formatId = 0;
    std::uint64_t totalBytes = 0;
    int fd = -1;
    std::vector<std::uint8_t> bytes;
  };

  bool start(SendCallback callback, DesktopSyncCallback sync,
             StartDiagnosticCallback diagnostic,
             SendBufferCallback bufferCallback, StartOptions startOptions) {
    std::lock_guard<std::mutex> lifecycleLock(lifecycleMutex);
    {
      std::lock_guard<std::mutex> lock(stateMutex);
      if (running) {
        return false;
      }
    }
    if (!callback) {
      return false;
    }
    if (worker.joinable()) {
      worker.join();
    }
    send = std::move(callback);
    sendBuffer = std::move(bufferCallback);
    desktopSync = std::move(sync);
    diagnostics = std::move(diagnostic);
    options = startOptions;
    localPending = false;
    captureRetries = 0;
    suppressedSequence = 0;
    stopping = false;
    initDone = false;
    try {
      worker = std::thread([this] { threadMain(); });
    } catch (...) {
      reportStartFailure("thread-create", 0);
      send = {};
      sendBuffer = {};
      desktopSync = {};
      diagnostics = {};
      return false;
    }
    std::unique_lock<std::mutex> initLock(initMutex);
    initCondition.wait(initLock, [this] { return initDone; });
    const bool initialized = initResult;
    initLock.unlock();
    if (!initialized || stopping) {
      worker.join();
      send = {};
      sendBuffer = {};
      desktopSync = {};
      diagnostics = {};
      return false;
    }
    {
      std::lock_guard<std::mutex> lock(stateMutex);
      running = true;
    }
    return true;
  }

  void stop() noexcept {
    const DWORD currentThread = GetCurrentThreadId();
    if (currentThread != 0 && workerThreadId == currentThread) {
      running = false;
      stopping = true;
      if (hwnd) {
        PostMessageW(hwnd, kMessageStop, 0, 0);
      } else {
        PostThreadMessageW(currentThread, WM_QUIT, 0, 0);
      }
      return;
    }
    std::unique_lock<std::mutex> lifecycleLock(lifecycleMutex, std::defer_lock);
    try {
      lifecycleLock.lock();
    } catch (...) {
      return;
    }
    HWND window = nullptr;
    DWORD threadId = 0;
    {
      std::lock_guard<std::mutex> lock(stateMutex);
      window = hwnd;
      threadId = workerThreadId;
      running = false;
      stopping = true;
    }
    if (window) {
      PostMessageW(window, kMessageStop, 0, 0);
    } else if (threadId != 0) {
      PostThreadMessageW(threadId, WM_QUIT, 0, 0);
    }
    if (worker.joinable()) {
      worker.join();
    }
    {
      std::lock_guard<std::mutex> lock(stateMutex);
      hwnd = nullptr;
      workerThreadId = 0;
    }
    send = {};
    sendBuffer = {};
    diagnostics = {};
  }

  bool applyRemote(std::uint32_t formatId, std::uint64_t totalBytes,
                   int fd) noexcept {
    UniqueFd owned(fd);
    if (!options.allowRemoteApply || fd < 0 ||
        totalBytes < kCommonHeaderBytes) {
      return false;
    }
    if (formatId != kSnapshotFormatId && formatId != kFileArchiveFormatId) {
      return false;
    }
    const std::uint64_t maximum = formatId == kSnapshotFormatId
                                      ? kMaxSnapshotBytes
                                      : kMaxFileArchiveBytes;
    if (totalBytes > maximum) {
      return false;
    }
    bool posted = false;
    try {
      std::lock_guard<std::mutex> lock(stateMutex);
      if (!running || !hwnd) {
        return false;
      }
      std::lock_guard<std::mutex> queueLock(queueMutex);
      if (queue.size() >= kMaxQueuedRemote) {
        return false;
      }
      const int raw = owned.get();
      Incoming transfer;
      transfer.formatId = formatId;
      transfer.totalBytes = totalBytes;
      transfer.fd = raw;
      queue.push_back(std::move(transfer));
      owned.release();
      posted = PostMessageW(hwnd, kMessageRemote, 0, 0) != 0;
      if (!posted) {
        const auto found = std::find_if(
            queue.begin(), queue.end(), [&](const Incoming &item) {
              return item.fd == raw;
            });
        if (found != queue.end()) {
          _close(found->fd);
          queue.erase(found);
        }
      }
    } catch (...) {
      return false;
    }
    return posted;
  }

  bool applyRemoteBuffer(std::uint32_t formatId,
                         std::vector<std::uint8_t> bytes) noexcept {
    if (!options.allowRemoteApply || formatId != kSnapshotFormatId ||
        bytes.size() < kCommonHeaderBytes ||
        bytes.size() > kInMemoryStagingMaxBytes ||
        bytes.size() > kMaxSnapshotBytes) {
      return false;
    }
    bool posted = false;
    try {
      std::lock_guard<std::mutex> lock(stateMutex);
      if (!running || !hwnd) {
        return false;
      }
      std::lock_guard<std::mutex> queueLock(queueMutex);
      if (queue.size() >= kMaxQueuedRemote) {
        return false;
      }
      Incoming transfer;
      transfer.formatId = formatId;
      transfer.totalBytes = bytes.size();
      transfer.bytes = std::move(bytes);
      queue.push_back(std::move(transfer));
      posted = PostMessageW(hwnd, kMessageRemote, 0, 0) != 0;
      if (!posted) {
        // queueMutex is still held, so the new item is the last one.
        queue.pop_back();
      }
    } catch (...) {
      return false;
    }
    return posted;
  }

  Telemetry telemetry() const {
    std::lock_guard<std::mutex> lock(telemetryMutex);
    return stats;
  }

  void recordCapture(bool inMemory, std::uint64_t payloadBytes,
                     std::chrono::steady_clock::time_point started) noexcept {
    const std::uint64_t elapsed = elapsedMicroseconds(started);
    try {
      std::lock_guard<std::mutex> lock(telemetryMutex);
      ++stats.captureCount;
      ++(inMemory ? stats.inMemoryCaptures : stats.diskCaptures);
      stats.lastCaptureUs = elapsed;
      stats.lastPayloadBytes = payloadBytes;
      stats.bytesSent += payloadBytes;
    } catch (...) {
      // Telemetry must not change clipboard behavior.
    }
  }

  void recordApply(bool inMemory, std::uint64_t payloadBytes,
                   std::chrono::steady_clock::time_point started) noexcept {
    const std::uint64_t elapsed = elapsedMicroseconds(started);
    try {
      std::lock_guard<std::mutex> lock(telemetryMutex);
      ++stats.applyCount;
      ++(inMemory ? stats.inMemoryApplies : stats.diskApplies);
      stats.lastApplyUs = elapsed;
      stats.lastPayloadBytes = payloadBytes;
      stats.bytesReceived += payloadBytes;
    } catch (...) {
      // Telemetry must not change clipboard behavior.
    }
  }

  void signalInit(bool success) {
    std::lock_guard<std::mutex> lock(initMutex);
    initResult = success;
    initDone = true;
    initCondition.notify_one();
  }

  static LRESULT CALLBACK windowProc(HWND window, UINT message, WPARAM wparam,
                                     LPARAM lparam) {
    if (message == WM_NCCREATE) {
      const auto *create = reinterpret_cast<CREATESTRUCTW *>(lparam);
      SetWindowLongPtrW(window, GWLP_USERDATA,
                        reinterpret_cast<LONG_PTR>(create->lpCreateParams));
    }
    Impl *self = reinterpret_cast<Impl *>(
        GetWindowLongPtrW(window, GWLP_USERDATA));
    if (self) {
      return self->handleMessage(window, message, wparam, lparam);
    }
    return DefWindowProcW(window, message, wparam, lparam);
  }

  LRESULT handleMessage(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    switch (message) {
    case kMessageStop:
      stopping = true;
      running = false;
      PostQuitMessage(0);
      return 0;
    case kMessageRemote:
      drainRemote();
      return 0;
    case WM_CLIPBOARDUPDATE:
      onClipboardUpdate(window);
      return 0;
    case WM_TIMER:
      if (!stopping) {
        captureLocal(window);
      }
      return 0;
    default:
      return DefWindowProcW(window, message, wparam, lparam);
    }
  }

  void noteRemoteSequence(HWND window) {
    const DWORD sequence = GetClipboardSequenceNumber();
    observedSequence = sequence;
    suppressedSequence = sequence;
    localPending = false;
    captureRetries = 0;
    KillTimer(window, kCaptureTimer);
  }

  void retirePublished() {
    if (!publishedRoot.empty()) {
      removeTree(publishedRoot);
      publishedRoot.clear();
      publishedSequence = 0;
    }
  }

  void onClipboardUpdate(HWND window) {
    if (stopping) {
      return;
    }
    const DWORD sequence = GetClipboardSequenceNumber();
    if (sequence == 0 || sequence == observedSequence) {
      return;
    }
    if (!publishedRoot.empty() && sequence != publishedSequence) {
      retirePublished();
    }
    observedSequence = sequence;
    if (sequence == suppressedSequence) {
      suppressedSequence = 0;
      localPending = false;
      captureRetries = 0;
      KillTimer(window, kCaptureTimer);
      return;
    }
    suppressedSequence = 0;
    if (!options.allowLocalCapture) {
      localPending = false;
      captureRetries = 0;
      KillTimer(window, kCaptureTimer);
      return;
    }
    localPending = true;
    captureRetries = 0;
    SetTimer(window, kCaptureTimer, kCaptureDelayMs, nullptr);
  }

  void scheduleLatest(HWND window, UINT delay = 0) {
    if (!stopping && options.allowLocalCapture) {
      localPending = true;
      SetTimer(window, kCaptureTimer, delay, nullptr);
    }
  }

  void captureLocal(HWND window) {
    KillTimer(window, kCaptureTimer);
    if (stopping || !options.allowLocalCapture) {
      return;
    }
    const auto started = std::chrono::steady_clock::now();
    localPending = false;
    const DWORD sequence = observedSequence;
    std::vector<Representation> formats;
    std::vector<std::wstring> sources;
    std::vector<FileEntry> entries;
    std::uint32_t outgoingFormat = 0;
    bool fromRemote = false;
    const CloneResult cloned =
        cloneClipboard(window, sequence, options.allowExtendedFormats, formatMaps,
                       formats, sources, outgoingFormat, remoteMarker, fromRemote);
    if (cloned == CloneResult::OpenFailed) {
      if (captureRetries < kMaxCaptureRetries) {
        scheduleLatest(window, captureRetries < kQuickCaptureRetries ? 100 : 500);
        ++captureRetries;
      }
      return;
    }
    if (cloned == CloneResult::Stale) {
      observedSequence = GetClipboardSequenceNumber();
      if (!publishedRoot.empty() && observedSequence != publishedSequence) {
        retirePublished();
      }
      scheduleLatest(window);
      return;
    }
    if (cloned != CloneResult::Success) {
      return;
    }
    UniqueFd archive;
    std::vector<std::uint8_t> buffer;
    std::uint64_t totalBytes = 0;
    bool inMemory = false;
    bool serialized = false;
    ContentKey key{};
    try {
      if (outgoingFormat == kFileArchiveFormatId) {
        std::uint64_t fileBytes = 0;
        serialized = expandSources(sources, entries, fileBytes) &&
                     serializeFiles(entries, fileBytes, archive, totalBytes);
      } else if (planSnapshot(formats, totalBytes)) {
        inMemory = static_cast<bool>(sendBuffer) &&
                   totalBytes <= kInMemoryStagingMaxBytes;
        serialized =
            inMemory ? serializeRepresentationsToBytes(formats, totalBytes, buffer)
                     : serializeRepresentations(formats, archive, totalBytes);
      }
    } catch (...) {
      serialized = false;
    }
    if (!serialized || stopping || !contentKey(formats, entries, key)) {
      return;
    }
    // Two PCs that are connected to each other, or two sessions on one PC, pass
    // remote content on. Stop when our own copy comes back, or it circles forever.
    // A copy by the user has no marker and is always sent, even when it is equal.
    if (fromRemote && sentAnything && key == lastSentKey) {
      return;
    }
    const DWORD current = GetClipboardSequenceNumber();
    if (current != sequence) {
      observedSequence = current;
      if (!publishedRoot.empty() && observedSequence != publishedSequence) {
        retirePublished();
      }
      scheduleLatest(window);
      return;
    }
    if (inMemory) {
      bool accepted = false;
      try {
        accepted = sendBuffer(kSnapshotFormatId, std::move(buffer));
      } catch (...) {
        // A throwing transport drops this snapshot, as a false return does.
      }
      if (accepted) {
        lastSentKey = key;
        sentAnything = true;
        recordCapture(true, totalBytes, started);
      }
      return;
    }
    lastSentKey = key;
    sentAnything = true;
    try {
      // send() always owns archive.get(), including status errors and throws.
      const int raw = archive.release();
      send(outgoingFormat, totalBytes, raw);
    } catch (...) {
      // The callback contract still consumes the fd when it throws.
    }
    recordCapture(false, totalBytes, started);
  }

  bool freshBeforeRemote() const {
    if (localPending || stopping) {
      return false;
    }
    const DWORD sequence = GetClipboardSequenceNumber();
    return sequence == observedSequence;
  }

  void drainRemote() {
    while (!stopping) {
      Incoming incoming;
      {
        std::lock_guard<std::mutex> lock(queueMutex);
        if (queue.empty()) {
          return;
        }
        incoming = std::move(queue.front());
        queue.pop_front();
      }
      UniqueFd owned(incoming.fd);
      processRemote(incoming, owned);
    }
  }

  void processRemote(const Incoming &incoming, UniqueFd &owned) {
    const auto started = std::chrono::steady_clock::now();
    if (!freshBeforeRemote()) {
      return;
    }
    const DWORD expectedSequence = observedSequence;
    if (incoming.formatId == kSnapshotFormatId) {
      const bool inMemory = owned.get() < 0;
      std::vector<Representation> storage;
      std::vector<RepresentationView> formats;
      try {
        const bool parsed =
            inMemory ? parseRepresentations(incoming.bytes, formats)
                     : parseRepresentations(owned.get(), incoming.totalBytes,
                                            storage, formats);
        if (!parsed || GetClipboardSequenceNumber() != expectedSequence ||
            stopping) {
          return;
        }
        std::vector<GlobalBuffer> buffers;
        std::vector<UINT> nativeFormats;
        if (!prepareRepresentations(formats, formatMaps, buffers, nativeFormats)) {
          return;
        }
        bool changed = false;
        const CommitResult result = commitClipboard(
            hwnd, expectedSequence, buffers, nativeFormats, remoteMarker, changed);
        if (result == CommitResult::Applied || changed) {
          noteRemoteSequence(hwnd);
          retirePublished();
        }
        if (result == CommitResult::Applied) {
          recordApply(inMemory, incoming.totalBytes, started);
        }
      } catch (...) {
        return;
      }
      return;
    }

    StagingArea stage;
    std::vector<FileEntry> entries;
    try {
      if (!extractFileArchive(owned.get(), incoming.totalBytes, stopping, stage,
                              entries) ||
          GetClipboardSequenceNumber() != expectedSequence || stopping) {
        return;
      }
      std::vector<GlobalBuffer> buffers;
      std::vector<UINT> nativeFormats;
      if (!prepareDropFiles(stage, entries, preferredDropEffect, buffers,
                            nativeFormats)) {
        return;
      }
      bool changed = false;
      const CommitResult result = commitClipboard(
          hwnd, expectedSequence, buffers, nativeFormats, remoteMarker, changed);
      if (result == CommitResult::Applied) {
        noteRemoteSequence(hwnd);
        std::wstring oldRoot = std::move(publishedRoot);
        publishedSequence = 0;
        publishedRoot = std::move(stage.root);
        stage.committed = true;
        publishedSequence = observedSequence;
        if (!oldRoot.empty()) {
          removeTree(oldRoot);
        }
        recordApply(false, incoming.totalBytes, started);
      } else if (changed) {
        noteRemoteSequence(hwnd);
        retirePublished();
      }
    } catch (...) {
      return;
    }
  }

  void drainQueueOnStop() {
    std::deque<Incoming> pending;
    {
      std::lock_guard<std::mutex> lock(queueMutex);
      pending.swap(queue);
    }
    for (const Incoming &item : pending) {
      if (item.fd >= 0) {
        _close(item.fd);
      }
    }
  }

  void reportStartFailure(const char *stage,
                          std::uint32_t nativeError) noexcept {
    if (!diagnostics) {
      return;
    }
    try {
      diagnostics(stage, nativeError);
    } catch (...) {
      // Observability must not change startup or cleanup behavior.
    }
  }

  void threadMain() {
    workerThreadId = GetCurrentThreadId();
    bool oleInitialized = false;
    bool classRegistered = false;
    bool listenerAdded = false;
    wchar_t className[128]{};
    try {
      if (desktopSync) {
        desktopSync();
      }
    } catch (...) {
      reportStartFailure("desktop-synchronization", 0);
      signalInit(false);
      return;
    }
    const HRESULT oleResult = OleInitialize(nullptr);
    if (SUCCEEDED(oleResult)) {
      oleInitialized = true;
    }
    if (!oleInitialized) {
      reportStartFailure("ole-initialize",
                         static_cast<std::uint32_t>(oleResult));
      signalInit(false);
      return;
    }
    _snwprintf_s(className, _countof(className), _TRUNCATE, L"%s-%p",
                 kWindowClassBase, static_cast<void *>(this));
    WNDCLASSEXW windowClass{};
    windowClass.cbSize = sizeof(windowClass);
    windowClass.lpfnWndProc = &windowProc;
    windowClass.hInstance = GetModuleHandleW(nullptr);
    windowClass.lpszClassName = className;
    if (RegisterClassExW(&windowClass)) {
      classRegistered = true;
    }
    if (!classRegistered) {
      reportStartFailure("register-window-class", GetLastError());
      OleUninitialize();
      signalInit(false);
      return;
    }
    hwnd = CreateWindowExW(0, className, L"", 0, 0, 0, 0, 0,
                           HWND_MESSAGE, nullptr, windowClass.hInstance, this);
    if (!hwnd) {
      reportStartFailure("create-window", GetLastError());
      UnregisterClassW(className, windowClass.hInstance);
      OleUninitialize();
      signalInit(false);
      return;
    }
    formatMaps = {{{CF_UNICODETEXT, kTextKind},
                   {RegisterClipboardFormatW(L"HTML Format"), kHtmlKind},
                   {RegisterClipboardFormatW(L"Rich Text Format"), kRtfKind},
                   {CF_DIB, kDibKind},
                   {RegisterClipboardFormatW(L"PNG"), kPngKind},
                   {RegisterClipboardFormatW(L"JPEG"), kJpegKind},
                   {RegisterClipboardFormatW(L"JFIF"), kJfifKind},
                   {RegisterClipboardFormatW(L"image/svg+xml"), kSvgKind},
                   {RegisterClipboardFormatW(L"XML Spreadsheet"),
                    kXmlSpreadsheetKind}}};
    for (const FormatMap &map : formatMaps) {
      if (map.clipboardFormat == 0) {
        reportStartFailure("register-clipboard-format", GetLastError());
        DestroyWindow(hwnd);
        hwnd = nullptr;
        UnregisterClassW(className, windowClass.hInstance);
        OleUninitialize();
        signalInit(false);
        return;
      }
    }
    preferredDropEffect = RegisterClipboardFormatW(L"Preferred DropEffect");
    remoteMarker = RegisterClipboardFormatW(L"Productivity Remote Content");
    if (!AddClipboardFormatListener(hwnd)) {
      reportStartFailure("add-clipboard-format-listener", GetLastError());
      DestroyWindow(hwnd);
      hwnd = nullptr;
      UnregisterClassW(className, windowClass.hInstance);
      OleUninitialize();
      signalInit(false);
      return;
    }
    listenerAdded = true;
    {
      ScopedClipboard access;
      if (!access.open(hwnd)) {
        const DWORD error = GetLastError();
        RemoveClipboardFormatListener(hwnd);
        DestroyWindow(hwnd);
        hwnd = nullptr;
        UnregisterClassW(className, windowClass.hInstance);
        OleUninitialize();
        reportStartFailure("open-clipboard", error);
        signalInit(false);
        return;
      }
    }
    observedSequence = GetClipboardSequenceNumber();
    signalInit(true);

    MSG message{};
    int result = 0;
    while (!stopping && (result = GetMessageW(&message, nullptr, 0, 0)) > 0) {
      TranslateMessage(&message);
      DispatchMessageW(&message);
    }
    stopping = true;
    running = false;
    if (!publishedRoot.empty() && publishedSequence != 0 &&
        GetClipboardSequenceNumber() != publishedSequence) {
      retirePublished();
    }
    KillTimer(hwnd, kCaptureTimer);
    if (listenerAdded) {
      RemoveClipboardFormatListener(hwnd);
    }
    drainQueueOnStop();
    DestroyWindow(hwnd);
    hwnd = nullptr;
    UnregisterClassW(className, windowClass.hInstance);
    OleUninitialize();
  }

  DesktopSyncCallback desktopSync;
  SendCallback send;
  SendBufferCallback sendBuffer;
  StartDiagnosticCallback diagnostics;
  StartOptions options;
  std::thread worker;
  std::mutex lifecycleMutex;
  mutable std::mutex stateMutex;
  std::atomic<bool> running{false};
  std::atomic<bool> stopping{false};
  std::mutex initMutex;
  std::condition_variable initCondition;
  bool initDone = false;
  bool initResult = false;
  std::mutex queueMutex;
  std::deque<Incoming> queue;
  HWND hwnd = nullptr;
  std::atomic<DWORD> workerThreadId{0};

  std::array<FormatMap, kMaxRepresentations> formatMaps{};
  UINT preferredDropEffect = 0;
  UINT remoteMarker = 0;
  ContentKey lastSentKey{};
  bool sentAnything = false;
  DWORD observedSequence = 0;
  DWORD suppressedSequence = 0;
  DWORD publishedSequence = 0;
  bool localPending = false;
  unsigned captureRetries = 0;
  std::wstring publishedRoot;

  mutable std::mutex telemetryMutex;
  Telemetry stats;
};

Manager::Manager()
    : impl_(std::make_unique<Impl>()) {}
Manager::~Manager() {
  if (impl_) {
    impl_->stop();
  }
}

bool Manager::start(SendCallback onLocalChange,
                    DesktopSyncCallback onThreadStart,
                    StartDiagnosticCallback onStartFailure,
                    SendBufferCallback onLocalBuffer, StartOptions options) {
  return impl_->start(std::move(onLocalChange), std::move(onThreadStart),
                      std::move(onStartFailure), std::move(onLocalBuffer),
                      options);
}
void Manager::stop() noexcept { impl_->stop(); }
bool Manager::running() const noexcept {
  std::lock_guard<std::mutex> lock(impl_->stateMutex);
  return impl_->running;
}
bool Manager::applyRemote(std::uint32_t formatId, std::uint64_t totalBytes,
                          int fd) {
  return impl_->applyRemote(formatId, totalBytes, fd);
}
bool Manager::applyRemoteBuffer(std::uint32_t format,
                                std::vector<std::uint8_t> bytes) {
  return impl_->applyRemoteBuffer(format, std::move(bytes));
}
Telemetry Manager::telemetry() const { return impl_->telemetry(); }

} // namespace productivity::clipboard
