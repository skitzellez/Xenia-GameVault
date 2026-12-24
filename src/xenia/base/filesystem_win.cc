/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include <atomic>
#include <fcntl.h>
#include <io.h>
#include <shlobj.h>

#include <algorithm>
#include <cstring>
#include <mutex>
#include <string>

#undef CreateFile

#include "xenia/base/filesystem.h"
#include "third_party/fmt/include/fmt/format.h"

#include <vector>
#include "xenia/base/logging.h"
#include "xenia/base/platform_win.h"
#if XE_PLATFORM_WINRT
#include <fileapifromapp.h>
#include "xenia-canary-uwp/UWPUtil.h"
#endif
#include "xenia/base/string.h"

namespace xe {

Utf8Path path_to_utf8(const std::filesystem::path& path) {
  return Utf8Path(xe::to_utf8(path.u16string()));
}

std::u16string path_to_utf16(const std::filesystem::path& path) {
  return path.u16string();
}

std::filesystem::path to_path(const std::string_view source) {
  return xe::to_utf16(source);
}

std::filesystem::path to_path(const std::u16string_view source) {
  return source;
}

namespace filesystem {

static std::wstring FromAppPath(const std::filesystem::path& path) {
  std::wstring p = path.wstring();
  for (auto& c : p) {
    if (c == L'/') c = L'\\';
  }
  return p;
}

bool RemoveFile(const std::filesystem::path& path, std::error_code& ec) {
  ec.clear();
  const std::wstring p = FromAppPath(path);
  // A file still open somewhere (the game's own handle) is only marked for deletion and keeps its name until the
  // last handle closes, so making it again at once is refused (Disney Infinity 2.0 overwrites its save files that
  // way). std::filesystem frees the name at once (POSIX delete); FromApp has no such call: move it aside first.
  {
    static std::atomic<uint32_t> counter{0};
    const std::wstring aside = p + L".gvdel" + std::to_wstring(GetCurrentProcessId()) + L"_" +
                               std::to_wstring(++counter);
    if (MoveFileFromAppW(p.c_str(), aside.c_str())) {
      if (DeleteFileFromAppW(aside.c_str())) return true;
      const DWORD e = GetLastError();
      MoveFileFromAppW(aside.c_str(), p.c_str());  // not deletable after all: back under its own name
      SetLastError(e);
    }
  }
  if (DeleteFileFromAppW(p.c_str())) return true;
  DWORD e = GetLastError();
  if (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND) return true;
  if (e == ERROR_ACCESS_DENIED) {
    // a read-only file (as std::filesystem::remove, which clears it first)
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (GetFileAttributesExFromAppW(p.c_str(), GetFileExInfoStandard, &data) &&
        (data.dwFileAttributes & FILE_ATTRIBUTE_READONLY) &&
        SetFileAttributesFromAppW(p.c_str(), data.dwFileAttributes & ~FILE_ATTRIBUTE_READONLY) &&
        DeleteFileFromAppW(p.c_str())) {
      return true;
    }
    e = GetLastError();
  }
  ec = std::error_code(int(e), std::system_category());
  return false;
}

std::uintmax_t RemoveAll(const std::filesystem::path& path, std::error_code& ec) {
  ec.clear();
  const std::wstring p = FromAppPath(path);
  WIN32_FILE_ATTRIBUTE_DATA data{};
  if (!GetFileAttributesExFromAppW(p.c_str(), GetFileExInfoStandard, &data)) {
    const DWORD e = GetLastError();
    if (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND) return 0;
    ec = std::error_code(int(e), std::system_category());
    return static_cast<std::uintmax_t>(-1);
  }
  if (!(data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ||
      (data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
    if (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
      if (RemoveDirectoryFromAppW(p.c_str())) return 1;
      ec = std::error_code(int(GetLastError()), std::system_category());
      return static_cast<std::uintmax_t>(-1);
    }
    return RemoveFile(path, ec) ? 1 : static_cast<std::uintmax_t>(-1);
  }
  std::uintmax_t count = 0;
  std::vector<std::wstring> names;
  WIN32_FIND_DATAW fd;
  HANDLE f = FindFirstFileExFromAppW((p + L"\\*").c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, 0);
  if (f != INVALID_HANDLE_VALUE) {
    do {
      if (wcscmp(fd.cFileName, L".") && wcscmp(fd.cFileName, L"..")) names.push_back(fd.cFileName);
    } while (FindNextFileW(f, &fd));
    FindClose(f);
  }
  for (const auto& n : names) {
    const std::uintmax_t r = RemoveAll(path / n, ec);
    if (r == static_cast<std::uintmax_t>(-1)) return r;
    count += r;
  }
  if (!RemoveDirectoryFromAppW(p.c_str())) {
    ec = std::error_code(int(GetLastError()), std::system_category());
    return static_cast<std::uintmax_t>(-1);
  }
  return count + 1;
}

void Rename(const std::filesystem::path& from, const std::filesystem::path& to, std::error_code& ec) {
  ec.clear();
  const std::wstring a = FromAppPath(from), b = FromAppPath(to);
  if (MoveFileFromAppW(a.c_str(), b.c_str())) return;
  DWORD e = GetLastError();
  if (e == ERROR_ALREADY_EXISTS || e == ERROR_FILE_EXISTS) {
    // std::filesystem::rename replaces a file that is there (MoveFileFromAppW never does)
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (GetFileAttributesExFromAppW(b.c_str(), GetFileExInfoStandard, &data) &&
        !(data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && DeleteFileFromAppW(b.c_str()) &&
        MoveFileFromAppW(a.c_str(), b.c_str())) {
      return;
    }
    e = GetLastError();
  }
  ec = std::error_code(int(e), std::system_category());
}

bool MakeEmptyFile(const std::filesystem::path& path, std::string& why) {
  const std::wstring p = FromAppPath(path);
  WIN32_FILE_ATTRIBUTE_DATA data{};
  if (GetFileAttributesExFromAppW(p.c_str(), GetFileExInfoStandard, &data)) {
    why = fmt::format("there already, attributes {:X}", data.dwFileAttributes);
    if (data.dwFileAttributes & FILE_ATTRIBUTE_READONLY) {
      SetFileAttributesFromAppW(p.c_str(), data.dwFileAttributes & ~FILE_ATTRIBUTE_READONLY);
    }
  } else {
    why = fmt::format("not there (error {})", GetLastError());
  }
  CREATEFILE2_EXTENDED_PARAMETERS ext{};
  ext.dwSize = sizeof(ext);
  ext.dwFileAttributes = FILE_ATTRIBUTE_NORMAL;
  HANDLE h = CreateFile2FromAppW(p.c_str(), GENERIC_READ | GENERIC_WRITE,
                                 FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, CREATE_ALWAYS, &ext);
  if (h == INVALID_HANDLE_VALUE) {
    why += fmt::format("; FromApp create error {}", GetLastError());
    return false;
  }
  CloseHandle(h);
  return true;
}

bool DriveSpace(const std::filesystem::path& path, uint64_t& free_bytes, uint64_t& total_bytes, std::string& how,
                int skip) {
  std::error_code ec;
  const auto s = (skip & 1) ? std::filesystem::space_info{} : std::filesystem::space(path, ec);
  if (skip & 1) ec = std::make_error_code(std::errc::operation_not_permitted);
  if (!ec) {
    free_bytes = s.available;
    total_bytes = s.capacity;
    how = "space";
    return true;
  }
  how = fmt::format("space: {}", ec.message());
  // The drive's top folder ("E:\"): some drives answer there and not for a folder on them.
  if (!(skip & 2) && path.has_root_name()) {
    const std::wstring root = path.root_name().wstring() + L"\\";
    ULARGE_INTEGER avail{}, total{}, free_all{};
    if (GetDiskFreeSpaceExW(root.c_str(), &avail, &total, &free_all)) {
      free_bytes = avail.QuadPart;
      total_bytes = total.QuadPart;
      how = "drive top folder";
      return true;
    }
    how += fmt::format("; top folder error {}", GetLastError());
  }
  return false;
}

std::error_code MakeFoldersFromApp(const std::filesystem::path& path) {
  std::wstring p = path.wstring();
  for (auto& c : p) {
    if (c == L'/') c = L'\\';
  }
  while (p.size() > 3 && p.back() == L'\\') p.pop_back();
  // Game Vault: from the folder up, only to the first one that is there (console 11-27: making a folder took ~2 s,
  // every time, when the folders above the app's own were tried; making one folder whose parent is there takes
  // 0.1 ms). Folders above that the app may not look at count as there.
  std::vector<std::wstring> missing;
  std::wstring cur = p;
  while (cur.size() > 3) {
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (GetFileAttributesExFromAppW(cur.c_str(), GetFileExInfoStandard, &data)) {
      if (!(data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
        return std::error_code(int(ERROR_PATH_NOT_FOUND), std::system_category());
      }
      break;
    }
    const DWORD e = GetLastError();
    if (e == ERROR_ACCESS_DENIED) break;
    missing.push_back(cur);
    const size_t slash = cur.find_last_of(L'\\');
    if (slash == std::wstring::npos || slash < 2) break;
    cur.resize(slash);
  }
  for (auto it = missing.rbegin(); it != missing.rend(); ++it) {
    if (!CreateDirectoryFromAppW(it->c_str(), nullptr)) {
      const DWORD e = GetLastError();
      if (e != ERROR_ALREADY_EXISTS) {
        return std::error_code(int(e), std::system_category());
      }
    }
  }
  return {};
}

std::filesystem::path GetExecutablePath() {
  wchar_t buffer[MAX_PATH];
  DWORD len = GetModuleFileNameW(nullptr, buffer, MAX_PATH);
  return len > 0 ? std::filesystem::path(buffer) : std::filesystem::path();
}

std::filesystem::path GetExecutableFolder() {
#if XE_PLATFORM_WINRT
  return UWP::GetLocalState();
#else
  return GetExecutablePath().parent_path();
#endif
}

std::filesystem::path GetUserFolder() {
#if XE_PLATFORM_WINRT
  return UWP::GetLocalState();
#else
  std::filesystem::path result;
  PWSTR path;
  if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Documents, KF_FLAG_DEFAULT,
                                     nullptr, &path))) {
    result.assign(path);
    CoTaskMemFree(path);
  }
  return result;
#endif
}

bool CreateEmptyFile(const std::filesystem::path& path) {
#if XE_PLATFORM_WINRT
  auto handle = CreateFileFromAppW(path.c_str(), 0, 0, nullptr, CREATE_ALWAYS,
                                   FILE_ATTRIBUTE_NORMAL, nullptr);
#else
  auto handle = CreateFileW(path.c_str(), 0, 0, nullptr, CREATE_ALWAYS,
                            FILE_ATTRIBUTE_NORMAL, nullptr);
#endif
  if (handle == INVALID_HANDLE_VALUE) {
    return false;
  }

  CloseHandle(handle);
  return true;
}

// Game Vault: the one game file the launcher shared (see filesystem.h).
static std::mutex shared_file_lock_;
static std::filesystem::path shared_file_path_;
static HANDLE shared_file_handle_ = INVALID_HANDLE_VALUE;

static std::vector<std::pair<std::filesystem::path, HANDLE>> shared_discs_;

static bool SamePath(const std::wstring& a, const std::wstring& b) {
  return a.size() == b.size() &&
         CompareStringOrdinal(a.c_str(), int(a.size()), b.c_str(),
                              int(b.size()), TRUE) == CSTR_EQUAL;
}

// the shared game file or another disc of it that path names
static HANDLE SharedHandle(const std::filesystem::path& path) {
  std::wstring a = path.lexically_normal().wstring();
  if (shared_file_handle_ != INVALID_HANDLE_VALUE &&
      SamePath(a, shared_file_path_.wstring())) {
    return shared_file_handle_;
  }
  for (const auto& disc : shared_discs_) {
    if (SamePath(a, disc.first.wstring())) {
      return disc.second;
    }
  }
  return INVALID_HANDLE_VALUE;
}

static bool IsSharedFile(const std::filesystem::path& path) {
  return SharedHandle(path) != INVALID_HANDLE_VALUE;
}

void AddSharedDisc(const std::filesystem::path& path, void* handle) {
  std::lock_guard<std::mutex> lock(shared_file_lock_);
  if (handle) {
    shared_discs_.emplace_back(path.lexically_normal(), HANDLE(handle));
  }
}

void SetSharedFile(const std::filesystem::path& path, void* handle) {
  std::lock_guard<std::mutex> lock(shared_file_lock_);
  if (shared_file_handle_ != INVALID_HANDLE_VALUE) {
    CloseHandle(shared_file_handle_);
  }
  shared_file_path_ = path.lexically_normal();
  shared_file_handle_ = handle ? HANDLE(handle) : INVALID_HANDLE_VALUE;
}

bool IsGameVaultFile(const std::filesystem::path& path) {
  if (GetNetFile(path)) {
    return true;
  }
  std::lock_guard<std::mutex> lock(shared_file_lock_);
  return IsSharedFile(path);
}

void* DuplicateSharedFile(const std::filesystem::path& path) {
  std::lock_guard<std::mutex> lock(shared_file_lock_);
  HANDLE shared = SharedHandle(path);
  if (shared == INVALID_HANDLE_VALUE) {
    return nullptr;
  }
  HANDLE dup = nullptr;
  if (!DuplicateHandle(GetCurrentProcess(), shared,
                       GetCurrentProcess(), &dup, 0, FALSE,
                       DUPLICATE_SAME_ACCESS)) {
    return nullptr;
  }
  return dup;
}

// Game Vault: the one network game (see filesystem.h)
static std::mutex net_file_lock_;
// (one per disc of the game: a two-disc game has both open, ClearGameVaultDiscs forgets them)
static std::vector<std::pair<std::filesystem::path, std::shared_ptr<NetFile>>> net_files_;
static std::mutex gv_discs_lock_;
static std::vector<GameVaultDisc> gv_discs_;

void SetNetFile(const std::filesystem::path& path, std::shared_ptr<NetFile> file) {
  std::lock_guard<std::mutex> lock(net_file_lock_);
  const auto normal = path.lexically_normal();
  for (auto& known : net_files_) {
    if (SamePath(known.first.wstring(), normal.wstring())) {
      known.second = std::move(file);
      return;
    }
  }
  net_files_.emplace_back(normal, std::move(file));
}

static std::atomic<bool> started_from_game_vault_{false};
void SetStartedFromGameVault(bool from_game_vault) { started_from_game_vault_ = from_game_vault; }
bool StartedFromGameVault() { return started_from_game_vault_; }

void AddGameVaultDisc(int number, const std::filesystem::path& path) {
  std::lock_guard<std::mutex> lock(gv_discs_lock_);
  gv_discs_.push_back({number, path});
}

std::vector<GameVaultDisc> GameVaultDiscs() {
  std::lock_guard<std::mutex> lock(gv_discs_lock_);
  return gv_discs_;
}

void ClearGameVaultDiscs() {
  {
    std::lock_guard<std::mutex> lock(gv_discs_lock_);
    gv_discs_.clear();
  }
  {
    std::lock_guard<std::mutex> lock(net_file_lock_);
    net_files_.clear();
  }
  std::lock_guard<std::mutex> lock(shared_file_lock_);
  for (auto& disc : shared_discs_) {
    CloseHandle(disc.second);
  }
  shared_discs_.clear();
}

// Game Vault: the one network folder game (see filesystem.h), and the readers of its files opened so far
static std::mutex net_folder_lock_;
static std::wstring net_folder_root_;
static std::shared_ptr<NetFolder> net_folder_;
static std::vector<std::pair<std::wstring, std::shared_ptr<NetFile>>> net_folder_files_;

void SetNetFolder(const std::filesystem::path& root, std::shared_ptr<NetFolder> folder) {
  std::lock_guard<std::mutex> lock(net_folder_lock_);
  net_folder_root_ = root.lexically_normal().wstring();
  while (!net_folder_root_.empty() && net_folder_root_.back() == L'\\') {
    net_folder_root_.pop_back();
  }
  net_folder_ = std::move(folder);
  net_folder_files_.clear();
}

// The folder and the path in it ('\' separated, UTF-8) when path is in the network folder
static std::shared_ptr<NetFolder> NetFolderFor(const std::filesystem::path& path, std::string* rel,
                                               std::wstring* key = nullptr) {
  std::lock_guard<std::mutex> lock(net_folder_lock_);
  if (!net_folder_) {
    return nullptr;
  }
  std::wstring a = path.lexically_normal().wstring();
  for (auto& c : a) {
    if (c == L'/') c = L'\\';
  }
  while (a.size() > net_folder_root_.size() && a.back() == L'\\') {
    a.pop_back();
  }
  const std::wstring& b = net_folder_root_;
  if (a.size() < b.size() ||
      CompareStringOrdinal(a.c_str(), int(b.size()), b.c_str(), int(b.size()), TRUE) != CSTR_EQUAL ||
      (a.size() > b.size() && a[b.size()] != L'\\')) {
    return nullptr;
  }
  std::wstring w = a.size() > b.size() ? a.substr(b.size() + 1) : L"";
  *rel = xe::path_to_utf8(std::filesystem::path(w));
  if (key) {
    *key = w;
  }
  return net_folder_;
}

bool IsNetFolderPath(const std::filesystem::path& path) {
  std::string rel;
  return NetFolderFor(path, &rel) != nullptr;
}

bool PathExistsAny(const std::filesystem::path& path) {
  std::string rel;
  if (auto folder = NetFolderFor(path, &rel)) {
    bool is_dir = false;
    uint64_t size = 0;
    return folder->Stat(rel, &is_dir, &size);
  }
  if (GetNetFile(path)) {
    return true;
  }
  std::error_code error;
  return std::filesystem::exists(path, error);
}

std::shared_ptr<NetFile> GetNetFile(const std::filesystem::path& path) {
  {
    std::lock_guard<std::mutex> lock(net_file_lock_);
    std::wstring a = path.lexically_normal().wstring();
    for (const auto& known : net_files_) {
      if (SamePath(a, known.first.wstring())) {
        return known.second;
      }
    }
  }
  // a file in the network folder: its reader, opened once
  std::string rel;
  std::wstring key;
  auto folder = NetFolderFor(path, &rel, &key);
  if (!folder || rel.empty()) {
    return nullptr;
  }
  {
    std::lock_guard<std::mutex> lock(net_folder_lock_);
    for (auto& f : net_folder_files_) {
      if (CompareStringOrdinal(f.first.c_str(), int(f.first.size()), key.c_str(), int(key.size()), TRUE) ==
          CSTR_EQUAL) {
        return f.second;
      }
    }
  }
  bool is_dir = false;
  uint64_t size = 0;
  if (!folder->Stat(rel, &is_dir, &size) || is_dir) {
    return nullptr;
  }
  auto file = folder->OpenFile(rel);
  if (file) {
    std::lock_guard<std::mutex> lock(net_folder_lock_);
    net_folder_files_.emplace_back(key, file);
  }
  return file;
}

uint64_t FileSizeShared(const std::filesystem::path& path, std::error_code& error) {
  if (auto net = GetNetFile(path)) {
    error.clear();
    return net->size();
  }
  {
    std::lock_guard<std::mutex> lock(shared_file_lock_);
    LARGE_INTEGER size;
    HANDLE shared = SharedHandle(path);
    if (shared != INVALID_HANDLE_VALUE && GetFileSizeEx(shared, &size)) {
      error.clear();
      return uint64_t(size.QuadPart);
    }
  }
  return std::filesystem::file_size(path, error);
}

FILE* OpenFile(const std::filesystem::path& path, const std::string_view mode) {
  // Game Vault: the shared game file, read through a copy of its handle,
  // rewound so it starts at the beginning like a newly opened file
  if (mode.find_first_of("wa+") == std::string_view::npos) {
    if (HANDLE dup = HANDLE(DuplicateSharedFile(path))) {
      int fd = _open_osfhandle(intptr_t(dup), _O_RDONLY | _O_BINARY);
      if (fd >= 0) {
        FILE* file = _wfdopen(fd, L"rb");
        if (file) {
          _fseeki64(file, 0, SEEK_SET);
          return file;
        }
        _close(fd);
      } else {
        CloseHandle(dup);
      }
    }
  }
  // Dumb, but OK.
  const auto wmode = xe::to_utf16(mode);
  return _wfopen(path.c_str(), reinterpret_cast<const wchar_t*>(wmode.c_str()));
}

bool Seek(FILE* file, int64_t offset, int origin) {
  return _fseeki64(file, offset, origin) == 0;
}

int64_t Tell(FILE* file) { return _ftelli64(file); }

bool TruncateStdioFile(FILE* file, uint64_t length) {
  // Flush is necessary - if not flushing, stream position may be out of sync.
  if (fflush(file)) {
    return false;
  }
  int64_t position = Tell(file);
  if (position < 0) {
    return false;
  }
  if (_chsize_s(_fileno(file), int64_t(length))) {
    return false;
  }
  if (uint64_t(position) > length) {
    if (!Seek(file, 0, SEEK_END)) {
      return false;
    }
  }
  return true;
}

// Game Vault: gives every page of a guest buffer its memory (first touch, see
// GameVaultCommitOnTouch). False when some page has none: the game's buffer is
// smaller than the length it asked for, which a real 360 allows as long as the
// file ends before the buffer does.
static bool GvTouchPages(volatile uint8_t* p, size_t length) {
  __try {
    for (size_t i = 0; i < length; i += 4096) {
      (void)p[i];
    }
    (void)p[length - 1];
    return true;
  } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION
                  ? EXCEPTION_EXECUTE_HANDLER
                  : EXCEPTION_CONTINUE_SEARCH) {
    return false;
  }
}

static bool GvCopyToGuest(uint8_t* to, const uint8_t* from, size_t length) {
  __try {
    std::memcpy(to, from, length);
    return true;
  } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION
                  ? EXCEPTION_EXECUTE_HANDLER
                  : EXCEPTION_CONTINUE_SEARCH) {
    return false;
  }
}

class Win32FileHandle : public FileHandle {
 public:
  Win32FileHandle(const std::filesystem::path& path, HANDLE handle)
      : FileHandle(path), handle_(handle) {}
  ~Win32FileHandle() override {
    CloseHandle(handle_);
    handle_ = nullptr;
  }
  bool Read(size_t file_offset, void* buffer, size_t buffer_length,
            size_t* out_bytes_read) override {
    *out_bytes_read = 0;
    DWORD bytes_read = 0;
    BOOL read = ReadAt(file_offset, buffer, buffer_length, &bytes_read);
    if (!read && GetLastError() == ERROR_NOACCESS && buffer_length) {
      // Game Vault: guest memory that gets its memory at first touch
      // (physical memory, big allocations on a Series S) is refused by
      // Windows here instead of faulting. Windows also wants the whole buffer,
      // the 360 only the part the file fills (Forza 4, unpacked, asks for more
      // than its small files hold): never look past the end of the file.
      LARGE_INTEGER size = {};
      if (GetFileSizeEx(handle_, &size) &&
          file_offset < uint64_t(size.QuadPart)) {
        const size_t length = size_t(std::min<uint64_t>(
            buffer_length, uint64_t(size.QuadPart) - file_offset));
        bool touched =
            GvTouchPages(static_cast<volatile uint8_t*>(buffer), length);
        read = touched && ReadAt(file_offset, buffer, length, &bytes_read);
        if (!read && (!touched || GetLastError() == ERROR_NOACCESS)) {
          // Through memory of our own: a watched page faults (and is handled)
          // in the copy, but not in ReadFile.
          std::vector<uint8_t> own(length);
          bytes_read = 0;
          read = ReadAt(file_offset, own.data(), length, &bytes_read) &&
                 GvCopyToGuest(static_cast<uint8_t*>(buffer), own.data(),
                               bytes_read);
          if (!read) {
            SetLastError(ERROR_NOACCESS);
          }
        }
      } else {
        SetLastError(ERROR_HANDLE_EOF);
      }
    }
    if (read) {
      *out_bytes_read = bytes_read;
      return true;
    } else {
      if (GetLastError() == ERROR_NOACCESS) {
        XELOGW(
            "Win32FileHandle::Read(..., {}, 0x{:X}, ...) returned "
            "ERROR_NOACCESS. Read-only memory?",
            buffer, buffer_length);
      }
      return false;
    }
  }
  bool Write(size_t file_offset, const void* buffer, size_t buffer_length,
             size_t* out_bytes_written) override {
    *out_bytes_written = 0;
    OVERLAPPED overlapped;
    overlapped.Pointer = (PVOID)file_offset;
    overlapped.hEvent = NULL;
    DWORD bytes_written = 0;
    BOOL wrote = WriteFile(handle_, buffer, (DWORD)buffer_length,
                           &bytes_written, &overlapped);
    if (wrote) {
      *out_bytes_written = bytes_written;
      return true;
    } else {
      return false;
    }
  }
  bool SetLength(size_t length) override {
    LARGE_INTEGER position;
    position.QuadPart = length;
    if (!SetFilePointerEx(handle_, position, nullptr, SEEK_SET)) {
      return false;
    }
    if (!SetEndOfFile(handle_)) {
      return false;
    }
    return true;
  }
  void Flush() override { FlushFileBuffers(handle_); }

 private:
  BOOL ReadAt(size_t file_offset, void* buffer, size_t length,
              DWORD* out_read) {
    // Game Vault: a handle the console's broker made (a shared game file) can
    // be asynchronous; such a read is waited for here, with an event of this
    // thread's own, before the OVERLAPPED on the stack goes away
    thread_local HANDLE read_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    ResetEvent(read_event);
    OVERLAPPED overlapped = {};
    overlapped.Pointer = (PVOID)file_offset;
    overlapped.hEvent = read_event;
    *out_read = 0;
    BOOL read = ReadFile(handle_, buffer, (DWORD)length, out_read, &overlapped);
    if (!read && GetLastError() == ERROR_IO_PENDING) {
      read = GetOverlappedResult(handle_, &overlapped, out_read, TRUE);
    }
    return read;
  }

  HANDLE handle_ = nullptr;
};

// Game Vault: the network game, read through its reader (see filesystem.h)
class NetFileHandle : public FileHandle {
 public:
  NetFileHandle(const std::filesystem::path& path, std::shared_ptr<NetFile> file)
      : FileHandle(path), file_(std::move(file)) {}
  bool Read(size_t file_offset, void* buffer, size_t buffer_length,
            size_t* out_bytes_read) override {
    *out_bytes_read = 0;
    // as ReadFile does: at or past the end, false (end of file); a read that runs past the end gives the bytes
    // that are there and true (a game's files are read in whole sectors: the unpacked Ice Age 3 waited forever)
    if (file_offset >= file_->size()) {
      return false;
    }
    size_t length = size_t(std::min<uint64_t>(buffer_length,
                                               file_->size() - file_offset));
    if (!file_->Read(file_offset, buffer, length)) {
      return false;
    }
    *out_bytes_read = length;
    return true;
  }
  bool Write(size_t, const void*, size_t, size_t*) override { return false; }
  bool SetLength(size_t) override { return false; }
  void Flush() override {}

 private:
  std::shared_ptr<NetFile> file_;
};

// Game Vault: a folder of the network folder game, opened (it has no data of its own)
class NetFolderHandle : public FileHandle {
 public:
  explicit NetFolderHandle(const std::filesystem::path& path) : FileHandle(path) {}
  bool Read(size_t, void*, size_t, size_t* out_bytes_read) override {
    *out_bytes_read = 0;
    return false;
  }
  bool Write(size_t, const void*, size_t, size_t*) override { return false; }
  bool SetLength(size_t) override { return false; }
  void Flush() override {}
};

std::unique_ptr<FileHandle> FileHandle::OpenExisting(
    const std::filesystem::path& path, uint32_t desired_access) {
  DWORD open_access = 0;
  if (desired_access & FileAccess::kGenericRead) {
    open_access |= GENERIC_READ;
  }
  if (desired_access & FileAccess::kGenericWrite) {
    open_access |= GENERIC_WRITE;
  }
  if (desired_access & FileAccess::kGenericExecute) {
    open_access |= GENERIC_EXECUTE;
  }
  if (desired_access & FileAccess::kGenericAll) {
    open_access |= GENERIC_READ | GENERIC_WRITE;
  }
  if (desired_access & FileAccess::kFileReadData) {
    open_access |= FILE_READ_DATA;
  }
  if (desired_access & FileAccess::kFileWriteData) {
    open_access |= FILE_WRITE_DATA;
  }
  if (desired_access & FileAccess::kFileAppendData) {
    open_access |= FILE_APPEND_DATA;
  }
  // Game Vault: a path in the network folder game. A folder opens too (a game opens game:\ before it reads
  // anything: the unpacked Ice Age 3 asked for it over and over, on a black screen); reads only
  {
    std::string rel;
    if (auto folder = NetFolderFor(path, &rel)) {
      if (auto net = GetNetFile(path)) {
        return std::make_unique<NetFileHandle>(path, std::move(net));
      }
      bool is_dir = false;
      uint64_t size = 0;
      if (folder->Stat(rel, &is_dir, &size) && is_dir) {
        return std::make_unique<NetFolderHandle>(path);
      }
      return nullptr;
    }
  }
  // Game Vault: the shared game file (reads only)
  if (!(open_access & ~(GENERIC_READ | FILE_READ_DATA))) {
    if (auto net = GetNetFile(path)) {
      return std::make_unique<NetFileHandle>(path, std::move(net));
    }
    if (HANDLE dup = HANDLE(DuplicateSharedFile(path))) {
      return std::make_unique<Win32FileHandle>(path, dup);
    }
  }
  // A guest renames a file through a handle it has open on it.
  DWORD share_mode = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
  // We assume we've already created the file in the caller.
  DWORD creation_disposition = OPEN_EXISTING;
#if XE_PLATFORM_WINRT
  HANDLE handle = CreateFileFromAppW(
#else
  HANDLE handle = CreateFileW(
#endif
      path.c_str(), open_access, share_mode, nullptr, creation_disposition,
      FILE_ATTRIBUTE_NORMAL | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
#if XE_PLATFORM_WINRT
  if (handle == INVALID_HANDLE_VALUE) {
    // Game Vault: the file broker refuses some flags on a FAT32/exFAT games drive (uwp_file_redirect.cc does the
    // same retry for the C runtime): a save file there opened, then the next open for writing failed and Disney
    // Infinity 2.0 said "Save failed." (console 2026-12-12). A file needs no backup semantics; a folder does.
    const DWORD first = GetLastError();
    WIN32_FILE_ATTRIBUTE_DATA data{};
    const bool is_dir = GetFileAttributesExFromAppW(path.c_str(), GetFileExInfoStandard, &data) &&
                        (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY);
    if (!is_dir) {
      handle = CreateFileFromAppW(path.c_str(), open_access, share_mode, nullptr, creation_disposition,
                                  FILE_ATTRIBUTE_NORMAL, nullptr);
    }
    if (handle == INVALID_HANDLE_VALUE) {
      const DWORD second = GetLastError();
      static std::atomic<int> told{0};
      if (told.fetch_add(1) < 20) {
        XELOGW("Game Vault: files: {} can't be opened (access {:X}): error {}, then {}", xe::path_to_utf8(path),
               open_access, first, second);
      }
    }
  }
#endif
  if (handle == INVALID_HANDLE_VALUE) {
    // TODO(benvanik): pick correct response.
    return nullptr;
  }
  return std::make_unique<Win32FileHandle>(path, handle);
}

#define COMBINE_TIME(t) (((uint64_t)t.dwHighDateTime << 32) | t.dwLowDateTime)

std::optional<FileInfo> GetInfo(const std::filesystem::path& path) {
  std::string rel;
  if (auto folder = NetFolderFor(path, &rel)) {   // Game Vault: the network folder game
    bool is_dir = false;
    uint64_t size = 0;
    if (!folder->Stat(rel, &is_dir, &size)) {
      return {};
    }
    FileInfo info{};
    info.type = is_dir ? FileInfo::Type::kDirectory : FileInfo::Type::kFile;
    info.total_size = is_dir ? 0 : size;
    info.path = path.parent_path();
    info.name = path.filename();
    return info;
  }
  WIN32_FILE_ATTRIBUTE_DATA data = {0};
  if (!GetFileAttributesEx(path.c_str(), GetFileExInfoStandard, &data)) {
    return {};
  }

  FileInfo out_info{};

  if (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
    out_info.type = FileInfo::Type::kDirectory;
    out_info.total_size = 0;
  } else {
    out_info.type = FileInfo::Type::kFile;
    out_info.total_size =
        (data.nFileSizeHigh * (size_t(MAXDWORD) + 1)) + data.nFileSizeLow;
  }
  out_info.path = path.parent_path();
  out_info.name = path.filename();
  out_info.create_timestamp = COMBINE_TIME(data.ftCreationTime);
  out_info.access_timestamp = COMBINE_TIME(data.ftLastAccessTime);
  out_info.write_timestamp = COMBINE_TIME(data.ftLastWriteTime);
  return std::move(out_info);
}

namespace internal {

std::vector<FileInfo> ListFilesUnsorted(const std::filesystem::path& path) {
  std::vector<FileInfo> result;

  std::string rel;
  if (auto folder = NetFolderFor(path, &rel)) {   // Game Vault: the network folder game
    std::vector<NetFolderEntry> entries;
    folder->List(rel, entries);
    for (auto& e : entries) {
      FileInfo info{};
      info.type = e.is_dir ? FileInfo::Type::kDirectory : FileInfo::Type::kFile;
      info.total_size = e.is_dir ? 0 : e.size;
      info.path = path;
      info.name = xe::to_path(e.name);
      result.push_back(info);
    }
    return result;
  }

  WIN32_FIND_DATA ffd;
  HANDLE handle = FindFirstFileW((path / "*").c_str(), &ffd);
  if (handle == INVALID_HANDLE_VALUE) {
    return result;
  }
  do {
    if (std::wcscmp(ffd.cFileName, L".") == 0 ||
        std::wcscmp(ffd.cFileName, L"..") == 0) {
      continue;
    }
    FileInfo info;
    if (ffd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
      info.type = FileInfo::Type::kDirectory;
      info.total_size = 0;
    } else {
      info.type = FileInfo::Type::kFile;
      info.total_size =
          (ffd.nFileSizeHigh * (size_t(MAXDWORD) + 1)) + ffd.nFileSizeLow;
    }
    info.path = path;
    info.name = ffd.cFileName;
    info.create_timestamp = COMBINE_TIME(ffd.ftCreationTime);
    info.access_timestamp = COMBINE_TIME(ffd.ftLastAccessTime);
    info.write_timestamp = COMBINE_TIME(ffd.ftLastWriteTime);
    result.push_back(info);
  } while (FindNextFile(handle, &ffd) != 0);
  FindClose(handle);

  return result;
}

}  // namespace internal

bool SetAttributes(const std::filesystem::path& path, uint64_t attributes) {
  return SetFileAttributes(path.c_str(), static_cast<DWORD>(attributes));
}

}  // namespace filesystem
}  // namespace xe
