/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2020 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/kernel/xam/content_manager.h"

#include <chrono>

#include <algorithm>
#include <atomic>
#include <fstream>
#include <cstring>
#include <thread>

#include "third_party/fmt/include/fmt/format.h"
#include "xenia/base/filesystem.h"
#include "xenia/base/logging.h"
#include "xenia/base/string.h"
#include "xenia/emulator.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/xam/user_profile.h"
#include "xenia/kernel/xfile.h"
#include "xenia/kernel/xobject.h"
#include "xenia/vfs/devices/host_path_device.h"
#include "xenia/vfs/devices/xcontent_container_device.h"

DECLARE_int32(license_mask);

namespace xe {
namespace kernel {
namespace xam {

static const char* kGameContentHeaderDirName = "Headers";
static const char* kSpaFilename = "spa.bin";

static int content_device_id_ = 0;

ContentPackage::ContentPackage(KernelState* kernel_state,
                               const std::string_view root_name,
                               const XCONTENT_AGGREGATE_DATA& data,
                               const std::filesystem::path& package_path,
                               const std::string_view root_path)
    : kernel_state_(kernel_state),
      root_name_(root_name),
      package_path_(package_path),
      license_(cvars::license_mask) {
  device_path_ = fmt::format("\\Device\\Content\\{0}\\", ++content_device_id_);
  content_data_ = data;

  auto fs = kernel_state_->file_system();
  if (std::filesystem::is_directory(package_path)) {
    host_folder_ = true;
    auto device = std::make_unique<vfs::HostPathDevice>(
        device_path_, package_path, false, false, "STFS");
    mounted_ = device->Initialize();
    fs->RegisterDevice(std::move(device));
  } else {
    // A title can install content by copying the package file itself, so a
    // package is either an extracted directory or a container.
    auto device = vfs::XContentContainerDevice::CreateContentDevice(
        device_path_, package_path);
    if (device && device->Initialize()) {
      license_ = device->license_mask();
      mounted_ = true;
      fs->RegisterDevice(std::move(device));
    } else {
      XELOGE("{}: Cannot mount content container {}", __func__,
             xe::strip_pii(xe::path_to_utf8(package_path)));
    }
  }
  fs->RegisterSymbolicLink(root_name_ + ":",
                           xe::utf8::join_guest_paths(device_path_, root_path));
}

ContentPackage::~ContentPackage() {
  auto fs = kernel_state_->file_system();
  fs->UnregisterSymbolicLink(root_name_ + ":");
  // Game Vault: a game thread can still be reading or writing a file of a
  // package another thread just closed (XFile reads its entry and device on
  // every read and write), so a folder package's device is kept like a
  // swapped-out disc's. Found by PSYCHOsmurf / Spartan Test (Fall of
  // Cybertron checkpoint saves).
  if (host_folder_) {
    fs->RetireDevice(device_path_);
  } else {
    fs->UnregisterDevice(device_path_);
  }
}

void ContentPackage::LoadPackageLicenseMask(
    const std::filesystem::path header_path) {
  auto header = vfs::XContentContainerDevice::ReadContainerHeader(header_path);
  if (header && header->content_header.is_magic_valid()) {
    license_ = vfs::XContentContainerDevice::LicenseMaskFromHeader(*header);
    return;
  }

  if (!std::filesystem::exists(header_path)) {
    return;
  }

  auto file = xe::filesystem::OpenFile(header_path, "rb");
  auto file_size = std::filesystem::file_size(header_path);
  if (file_size < sizeof(XCONTENT_AGGREGATE_DATA) + sizeof(license_)) {
    fclose(file);
    return;
  }

  fseek(file, sizeof(XCONTENT_AGGREGATE_DATA), SEEK_SET);
  size_t result = fread(&license_, 1, sizeof(license_), file);
  fclose(file);
}


// Game Vault: how long a save call waited for the save lock (the kernel's global lock until 2026-12-31) (Spec Ops: opening a
// save took 3.9 s at an autosave; is it the lock or the disk?).
namespace {
struct GvLockWait {
  const char* where;
  std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
  void Done() {
    const long long ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - t0).count();
    if (ms >= 50) XELOGW("Game Vault: saves: {} waited {} ms for the save lock", where, ms);
  }
};
}  // namespace

// Game Vault: names any save disk step that takes 100 ms or more (Kameo: a save's folder
// work took 1.7 s per step on the Xbox).
struct GvStep {
  const char* what;
  std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
  ~GvStep() {
    const long long ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - t0).count();
    if (ms >= 100) XELOGW("Game Vault: saves: step '{}' took {} ms", what, ms);
  }
};

ContentManager::ContentManager(KernelState* kernel_state,
                               const std::filesystem::path& root_path)
    : kernel_state_(kernel_state), root_path_(root_path) {}

ContentManager::~ContentManager() = default;

std::filesystem::path ContentManager::ResolvePackageRoot(
    uint64_t xuid, uint32_t title_id, XContentType content_type) const {
  if (title_id == kCurrentlyRunningTitleId) {
    title_id = kernel_state_->title_id();
  }

  auto xuid_str = fmt::format("{:016X}", xuid);
  auto title_id_str = fmt::format("{:08X}", title_id);
  auto content_type_str =
      fmt::format("{:08X}", static_cast<uint32_t>(content_type));

  // Package root path:
  // content_root/title_id/content_type/
  // Game Vault: title updates and DLC on the player's drive when there is one (Emulator::content_root_for)
  const std::filesystem::path root =
      kernel_state_ && kernel_state_->emulator()
          ? kernel_state_->emulator()->content_root_for(content_type)
          : root_path_;
  return root / xuid_str / title_id_str / content_type_str;
}

// FATX is case-insensitive, so on a case-sensitive host filesystem (Linux)
// fall back to a package directory that differs only in case.
static std::filesystem::path ResolveNameInsensitive(
    const std::filesystem::path& parent, const std::string_view name) {
  std::error_code ec;
  for (const auto& child : std::filesystem::directory_iterator(parent, ec)) {
    if (xe::utf8::equal_case(xe::path_to_utf8(child.path().filename()), name)) {
      return child.path();
    }
  }
  return {};
}

// The error a package's file name fails with in FATX, if any.
static X_RESULT CheckFileName(const std::string_view name) {
  // FATX refuses "." and ".." and these characters in any component.
  constexpr std::string_view kInvalidCharacters = "\"*+,/:;<=>?|";
  size_t component_start = 0;
  for (size_t i = 0; i <= name.size(); ++i) {
    if (i < name.size() && name[i] != '\\') {
      if (uint8_t(name[i]) < 0x20 ||
          kInvalidCharacters.find(name[i]) != std::string_view::npos) {
        return X_ERROR_INVALID_NAME;
      }
      continue;
    }
    const std::string_view component =
        name.substr(component_start, i - component_start);
    if (component == "." || component == "..") {
      return X_ERROR_INVALID_NAME;
    }
    component_start = i + 1;
  }
  // A package is a file in FATX so a name with a separator in it names none.
  // Only the first byte may be non-ASCII so a name with any other doesn't
  // either.
  if (name.empty() || name.find('\\') != std::string_view::npos ||
      std::any_of(name.begin(), name.end(),
                  [](const char c) { return uint8_t(c) >= 0x80; })) {
    return X_ERROR_PATH_NOT_FOUND;
  }
  return X_ERROR_SUCCESS;
}

X_RESULT ContentManager::ResolvePackagePath(const uint64_t xuid,
                                            const XCONTENT_AGGREGATE_DATA& data,
                                            std::filesystem::path& path) {
  std::string file_name = data.file_name();
  const bool shared =
      !file_name.empty() && (uint8_t(file_name[0]) & kSharedContentFileNameBit);
  if (shared) {
    file_name[0] = char(uint8_t(file_name[0]) & ~kSharedContentFileNameBit);
  }
  file_name = xe::string_util::trim(file_name);
  if (const X_RESULT result = CheckFileName(file_name)) {
    return result;
  }
  // The host has to keep the name as it is, which Windows doesn't for one
  // ending in a dot.
  const std::filesystem::path folder_name = xe::to_path(file_name);
  std::error_code ec;
  if (std::filesystem::absolute(root_path_ / folder_name, ec) !=
      std::filesystem::absolute(root_path_, ec) / folder_name) {
    return X_ERROR_INVALID_NAME;
  }

  // Content path:
  // content_root/title_id/content_type/data_file_name/
  auto get_package_path = [&, data](const uint32_t title_id) {
    uint64_t used_xuid =
        (data.xuid != -1 && data.xuid != 0) ? data.xuid.get() : xuid;

    // All DLCs are stored in common directory, so we need to override xuid for
    // them and probably some other types.
    if (shared || data.content_type == XContentType::kMarketplaceContent) {
      used_xuid = 0;
    }

    auto package_root =
        ResolvePackageRoot(used_xuid, title_id, data.content_type);
    std::filesystem::path package_path = package_root / folder_name;

    if (!std::filesystem::exists(package_path)) {
      auto existing = ResolveNameInsensitive(package_root, file_name);
      if (!existing.empty()) {
        package_path = existing;
      }
    }

    return package_path;
  };

  if (data.content_type == XContentType::kPublisher) {
    const std::unordered_set<uint32_t> title_ids =
        FindPublisherTitleIds(xuid, data.title_id);

    for (const auto& title_id : title_ids) {
      auto package_path = get_package_path(title_id);

      if (!std::filesystem::exists(package_path)) {
        continue;
      }
      path = package_path;
      return X_ERROR_SUCCESS;
    }
  }

  // Default handling for current title
  path = get_package_path(data.title_id);
  return X_ERROR_SUCCESS;
}

X_RESULT ContentManager::CheckPackageName(const uint64_t xuid,
                                          const XCONTENT_AGGREGATE_DATA& data) {
  std::filesystem::path path;
  return ResolvePackagePath(xuid, data, path);
}

static std::filesystem::path PackageHeaderPath(
    const std::filesystem::path& package_path) {
  // Header path:
  // content_root/xuid/title_id/Headers/content_type/package_name.header
  const auto content_type_path = package_path.parent_path();
  return content_type_path.parent_path() / kGameContentHeaderDirName /
         content_type_path.filename() /
         package_path.filename().concat(".header");
}

std::unordered_set<uint32_t> ContentManager::FindPublisherTitleIds(
    const uint64_t xuid, uint32_t base_title_id) const {
  if (base_title_id == kCurrentlyRunningTitleId) {
    base_title_id = kernel_state_->title_id();
  }
  std::unordered_set<uint32_t> title_ids = {};

  std::string publisher_id_regex =
      fmt::format("^{:04X}.*", static_cast<uint16_t>(base_title_id >> 16));
  // Get all publisher entries
  auto publisher_entries = xe::filesystem::FilterByName(
      xe::filesystem::ListDirectories(root_path_ /
                                      fmt::format("{:016X}", xuid)),
      std::regex(publisher_id_regex));

  for (const auto& entry : publisher_entries) {
    std::filesystem::path path_to_publisher_dir =
        entry.path / entry.name /
        fmt::format("{:08X}", static_cast<uint32_t>(XContentType::kPublisher));

    if (!std::filesystem::exists(path_to_publisher_dir)) {
      continue;
    }

    title_ids.insert(xe::string_util::from_string<uint32_t>(
        xe::path_to_utf8(entry.name), true));
  }

  // Always remove current title. It will be handled differently
  if (title_ids.count(base_title_id)) {
    title_ids.erase(base_title_id);
  }
  return title_ids;
}

std::vector<XCONTENT_AGGREGATE_DATA> ContentManager::ListContent(
    const uint32_t device_id, const uint64_t xuid, const uint32_t title_id,
    const XContentType content_type) const {
  std::vector<XCONTENT_AGGREGATE_DATA> result;

  std::unordered_set<uint32_t> title_ids = {title_id};

  if (content_type == XContentType::kPublisher) {
    title_ids = FindPublisherTitleIds(xuid, title_id);
  }

  for (const uint32_t& title_id : title_ids) {
    // Search path:
    // content_root/xuid/title_id/type_name/*
    auto package_root = ResolvePackageRoot(xuid, title_id, content_type);
    auto file_infos = xe::filesystem::ListFiles(package_root);

    for (const auto& file_info : file_infos) {
      XCONTENT_AGGREGATE_DATA content_data;
      if (XSUCCEEDED(ReadContentHeaderFile(file_info.path / file_info.name,
                                           xuid, title_id, content_type,
                                           content_data))) {
        result.emplace_back(std::move(content_data));
        continue;
      }

      std::u16string display_name = xe::path_to_utf16(file_info.name);
      if (file_info.type != xe::filesystem::FileInfo::Type::kDirectory) {
        // A title can install content by copying the package file itself, so
        // take the name a container carries instead of the extracted layout's
        // directory name.
        auto header = vfs::XContentContainerDevice::ReadContainerHeader(
            file_info.path / file_info.name);
        if (!header || !header->content_header.is_magic_valid()) {
          continue;
        }
        auto container_name =
            vfs::XContentContainerDevice::ContentDataFromHeader(*header)
                .display_name();
        if (!container_name.empty()) {
          display_name = container_name;
        }
      }

      content_data.device_id = device_id;
      content_data.content_type = content_type;
      content_data.set_display_name(display_name);
      content_data.set_file_name(xe::path_to_utf8(file_info.name));
      content_data.title_id = title_id;
      content_data.xuid = xuid;
      result.emplace_back(std::move(content_data));
    }
  }
  // Game Vault: say once per title and kind when a game finds its title updates / DLC on the games drive
  if (!result.empty() && kernel_state_ && kernel_state_->emulator() &&
      !kernel_state_->emulator()->package_root().empty() &&
      Emulator::IsDrivePackageType(content_type)) {
    static std::mutex said_lock;
    static std::unordered_set<uint64_t> said;
    std::lock_guard<std::mutex> lock(said_lock);
    if (said.insert(uint64_t(title_id) << 32 | uint32_t(content_type)).second)
      XELOGI("Game Vault: {} {} package(s) of {:08X} found on the games drive", result.size(),
             content_type == XContentType::kInstaller ? "title update" : "DLC", title_id);
  }
  return result;
}

std::vector<XCONTENT_AGGREGATE_DATA> ContentManager::ListContentODD(
    const uint32_t device_id, const uint64_t xuid, const uint32_t title_id,
    const XContentType content_type) const {
  std::vector<XCONTENT_AGGREGATE_DATA> result;

  auto xuid_str = fmt::format("{:016X}", xuid);
  auto title_id_str = fmt::format("{:08X}", title_id);
  auto content_type_str =
      fmt::format("{:08X}", static_cast<uint32_t>(content_type));

  const std::string game_content_path =
      fmt::format("{}\\content\\{}\\{}\\{}", kernel_state_->title_mount_path_,
                  xuid_str, title_id_str, content_type_str);

  auto entry = kernel_state_->file_system()->ResolvePath(game_content_path);

  if (!entry) {
    return {};
  }

  for (const auto& child : entry->children()) {
    XCONTENT_AGGREGATE_DATA content_data;

    content_data.device_id = device_id;
    content_data.content_type = content_type;
    content_data.set_display_name(xe::path_to_utf16(child->name()));
    content_data.set_file_name(xe::path_to_utf8(child->name()));
    content_data.title_id = title_id;
    content_data.xuid = xuid;
    result.emplace_back(std::move(content_data));
  }

  return result;
}

std::unique_ptr<ContentPackage> ContentManager::ResolvePackage(
    const std::string_view root_name, const uint64_t xuid,
    const XCONTENT_AGGREGATE_DATA& data, const uint32_t disc_number) {
  std::filesystem::path package_path;
  if (ResolvePackagePath(xuid, data, package_path) ||
      !std::filesystem::exists(package_path)) {
    return nullptr;
  }

  std::lock_guard<std::recursive_mutex> content_lock(content_lock_);

  // A multi-disc title's update ships as one package holding a discNNN
  // directory per disc; mount the one this disc needs.
  const std::string root_path =
      disc_number != -1 ? fmt::format("disc{:03}", disc_number) : "";

  auto package = std::make_unique<ContentPackage>(
      kernel_state_, root_name, data, package_path, root_path);
  if (!package->is_mounted()) {
    return nullptr;
  }
  return package;
}

bool ContentManager::ContentExists(const uint64_t xuid,
                                   const XCONTENT_AGGREGATE_DATA& data) {
  GvStep gv_s{"ContentExists"};
  std::filesystem::path path;
  if (ResolvePackagePath(xuid, data, path)) {
    return false;
  }
  if (data.content_type == XContentType::kSavedGame) {
    RecoverLeftSave(path);
  }
  return std::filesystem::exists(path);
}

X_RESULT ContentManager::WriteContentHeaderFile(const uint64_t xuid,
                                                XCONTENT_AGGREGATE_DATA data) {
  GvStep gv_s{"WriteHeader"};
  if (data.title_id == -1) {
    data.title_id = kernel_state_->title_id();
  }
  if (data.xuid == -1) {
    data.xuid = xuid;
  }

  std::filesystem::path package_path;
  if (ResolvePackagePath(xuid, data, package_path)) {
    return X_STATUS_NO_SUCH_FILE;
  }
  // The header names the package as it's stored.
  data.file_name_raw[0] =
      char(uint8_t(data.file_name_raw[0]) & ~kSharedContentFileNameBit);
  auto header_path = PackageHeaderPath(package_path);
  auto parent_path = header_path.parent_path();

  if (!std::filesystem::exists(parent_path)) {
    if (xe::filesystem::CreateFolder(parent_path)) {
      return X_STATUS_ACCESS_DENIED;
    }
  }

  xe::filesystem::CreateEmptyFile(header_path);

  if (std::filesystem::exists(header_path)) {
    auto file = xe::filesystem::OpenFile(header_path, "wb");
    fwrite(&data, 1, sizeof(XCONTENT_AGGREGATE_DATA), file);
    fclose(file);
    return X_STATUS_SUCCESS;
  }
  return X_STATUS_NO_SUCH_FILE;
}

bool ContentManager::ReadPackageExecutionInfo(
    const uint64_t xuid, const XCONTENT_AGGREGATE_DATA& data,
    const std::string& relative_file, uint32_t& media_id, uint32_t& version) {
  std::filesystem::path package_path;
  if (ResolvePackagePath(xuid, data, package_path)) {
    return false;
  }
  return ReadXexExecutionInfo(package_path / xe::to_path(relative_file),
                              media_id, version);
}

bool ContentManager::ReadXexExecutionInfo(const std::filesystem::path& path,
                                          uint32_t& media_id,
                                          uint32_t& version) {
  auto file = xe::filesystem::OpenFile(path, "rb");
  if (!file) {
    return false;
  }
  // XEX2 header: optional header count at 0x14, then (key, value) pairs; the
  // execution info (0x00040006) value is the offset of its 0x18 bytes.
  std::vector<uint8_t> head(0x10000);
  head.resize(fread(head.data(), 1, head.size(), file));
  fclose(file);
  auto be32 = [&](size_t at) {
    return uint32_t(head[at]) << 24 | uint32_t(head[at + 1]) << 16 |
           uint32_t(head[at + 2]) << 8 | uint32_t(head[at + 3]);
  };
  if (head.size() < 0x18 || std::memcmp(head.data(), "XEX2", 4)) {
    return false;
  }
  const uint32_t count = be32(0x14);
  for (uint32_t i = 0; i < count && 0x18 + i * 8 + 8 <= head.size(); i++) {
    if (be32(0x18 + i * 8) != 0x00040006) {
      continue;
    }
    const uint32_t at = be32(0x18 + i * 8 + 4);
    if (size_t(at) + 8 > head.size()) {
      return false;
    }
    media_id = be32(at);
    version = be32(at + 4);
    return true;
  }
  return false;
}

X_RESULT ContentManager::ReadContentHeaderFile(
    const std::filesystem::path& package_path, const uint64_t xuid,
    const uint32_t title_id, XContentType content_type,
    XCONTENT_AGGREGATE_DATA& data) const {
  auto header_file_path = PackageHeaderPath(package_path);
  constexpr uint32_t header_size = sizeof(XCONTENT_AGGREGATE_DATA);

  if (std::filesystem::exists(header_file_path)) {
    auto file = xe::filesystem::OpenFile(header_file_path, "rb");
    if (!file) {
      return X_STATUS_NO_SUCH_FILE;
    }

    // Upstream canary rewrites the header file as the whole container header,
    // followed by the file name the save was created with.
    auto header = vfs::XContentContainerDevice::ReadContainerHeader(file);
    if (header && header->content_header.is_magic_valid()) {
      char saved_name[sizeof(XCONTENT_DATA::file_name_raw)] = {};
      fread(saved_name, 1, sizeof(saved_name), file);
      fclose(file);
      data = vfs::XContentContainerDevice::ContentDataFromHeader(*header);
      // Identify the package by its location, as listing without a header does.
      data.content_type = content_type;
      data.title_id = title_id;
      data.xuid = xuid;
      const std::string file_name = xe::path_to_utf8(package_path.filename());
      // Only a save has its name there, an extracted package has other data.
      data.set_file_name(
          content_type == XContentType::kSavedGame && saved_name[0]
              ? std::string_view(saved_name,
                                 strnlen(saved_name, sizeof(saved_name)))
              : std::string_view(file_name));
      return X_STATUS_SUCCESS;
    }
    fseek(file, 0, SEEK_SET);

    std::array<uint8_t, header_size> buffer;

    auto file_size = std::filesystem::file_size(header_file_path);
    if (file_size < header_size) {
      fclose(file);
      return X_STATUS_END_OF_FILE;
    }

    size_t result = fread(buffer.data(), 1, header_size, file);
    if (result != header_size) {
      fclose(file);
      return X_STATUS_END_OF_FILE;
    }

    fclose(file);
    std::memcpy(&data, buffer.data(), buffer.size());
    return X_STATUS_SUCCESS;
  }
  return X_STATUS_NO_SUCH_FILE;
}

X_RESULT ContentManager::CreatePackage(const uint64_t xuid,
                                       const XCONTENT_AGGREGATE_DATA& data) {
  GvLockWait gv_lw{"CreatePackage"};
  std::lock_guard<std::recursive_mutex> content_lock(content_lock_);
  gv_lw.Done();

  std::filesystem::path package_path;
  if (const X_RESULT result = ResolvePackagePath(xuid, data, package_path)) {
    return result;
  }
  if (std::filesystem::exists(package_path)) {
    // Exists, must not!
    return X_ERROR_ALREADY_EXISTS;
  }

  if (std::error_code ec = xe::filesystem::CreateFolder(package_path)) {
    // Game Vault: say where and why, so a save that can't be made is found from the player's log. A USB drive
    // waking up failed the first save of Disney Infinity 1.0 once (the game then calls the save "corrupted"), the
    // next try worked: one more try after a moment.
    XELOGW("Game Vault: saves: the folder for '{}' can't be made: {} ({}): {}; trying again", data.file_name(),
           xe::path_to_utf8(package_path), ec.value(), ec.message());
    std::this_thread::sleep_for(std::chrono::milliseconds(250));
    ec = xe::filesystem::CreateFolder(package_path);
    if (ec) {
      XELOGW("Game Vault: saves: again not made ({}): {}", ec.value(), ec.message());
      return X_ERROR_ACCESS_DENIED;
    }
  }
  return X_ERROR_SUCCESS;
}

X_RESULT ContentManager::CreateContent(const std::string_view root_name,
                                       const uint64_t xuid,
                                       const XCONTENT_AGGREGATE_DATA& data) {
  GvLockWait gv_lw{"CreateContent"};
  std::lock_guard<std::recursive_mutex> content_lock(content_lock_);
  gv_lw.Done();

  if (open_packages_.count(string_key_insensitive(root_name))) {
    // Already content open with this root name.
    return X_ERROR_ALREADY_EXISTS;
  }

  {
    GvStep gv_s{"Create:CreatePackage"};
    if (const X_RESULT result = CreatePackage(xuid, data)) {
      return result;
    }
  }
  GvStep gv_s2{"Create:mount"};
  auto package = ResolvePackage(root_name, xuid, data);
  if (!package) {
    XELOGW("Game Vault: saves: '{}' was made but can't be mounted as '{}:'", data.file_name(), root_name);
    return X_ERROR_ACCESS_DENIED;
  }

  open_packages_.insert(
      {string_key_insensitive::create(root_name), package.release()});

  return X_ERROR_SUCCESS;
}

X_RESULT ContentManager::OpenContent(const std::string_view root_name,
                                     const uint64_t xuid,
                                     const XCONTENT_AGGREGATE_DATA& data,
                                     uint32_t& content_license,
                                     const uint32_t disc_number) {
  GvLockWait gv_lw{"OpenContent"};
  std::lock_guard<std::recursive_mutex> content_lock(content_lock_);
  gv_lw.Done();

  if (open_packages_.count(string_key_insensitive(root_name))) {
    // Already content open with this root name.
    return X_ERROR_ALREADY_EXISTS;
  }

  std::filesystem::path package_path;
  if (const X_RESULT result = ResolvePackagePath(xuid, data, package_path)) {
    return result;
  }
  if (!std::filesystem::exists(package_path)) {
    // Does not exist, must be created.
    return X_ERROR_FILE_NOT_FOUND;
  }

  // Open package.
  auto package = ResolvePackage(root_name, xuid, data, disc_number);
  if (!package) {
    return X_ERROR_FILE_NOT_FOUND;
  }

  package->LoadPackageLicenseMask(PackageHeaderPath(package_path));

  content_license = package->GetPackageLicense();
  if (static_cast<uint32_t>(cvars::license_mask) > 0) {
    content_license |= cvars::license_mask;
  }

  // Check for SPA file in package. Check it only for DLCs
  if (data.content_type == XContentType::kMarketplaceContent) {
    std::string spa_path = fmt::format("{}:\\{}", root_name, kSpaFilename);
    auto spa_update = kernel_state_->file_system()->ResolvePath(spa_path);
    if (spa_update) {
      UpdateSpaData(spa_update);
    }
  }

  open_packages_.insert(
      {string_key_insensitive::create(root_name), package.release()});

  return X_ERROR_SUCCESS;
}

bool ContentManager::IsSavedGameRoot(const std::string_view root_name) {
  std::lock_guard<std::recursive_mutex> content_lock(content_lock_);
  auto it = open_packages_.find(string_key_insensitive(root_name));
  return it != open_packages_.end() &&
         it->second->GetPackageContentData().content_type ==
             XContentType::kSavedGame;
}

X_RESULT ContentManager::CloseContent(const std::string_view root_name) {
  GvStep gv_s{"CloseContent"};
  GvLockWait gv_lw{"CloseContent"};
  std::lock_guard<std::recursive_mutex> content_lock(content_lock_);
  gv_lw.Done();

  // 415607D6 - Uses XamContentCreate with name "save", but XamContentClose with
  // "SAVE".
  auto it = open_packages_.find(string_key_insensitive(root_name));
  if (it == open_packages_.end()) {
    return X_ERROR_FILE_NOT_FOUND;
  }
  auto package = it->second;
  CloseOpenedFilesFromContent(*package);
  const std::filesystem::path package_path = package->package_path();

  open_packages_.erase(it);
  delete package;
  RestoreSaveIfEmpty(package_path);

  return X_ERROR_SUCCESS;
}

X_RESULT ContentManager::GetContentThumbnail(
    const uint64_t xuid, const XCONTENT_AGGREGATE_DATA& data,
    std::vector<uint8_t>* buffer) {
  std::lock_guard<std::recursive_mutex> content_lock(content_lock_);

  std::filesystem::path package_path;
  if (const X_RESULT result = ResolvePackagePath(xuid, data, package_path)) {
    return result;
  }
  auto thumb_path = package_path / vfs::kPackageThumbnailFileName;
  if (std::filesystem::exists(thumb_path)) {
    auto file = xe::filesystem::OpenFile(thumb_path, "rb");
    size_t file_len = std::filesystem::file_size(thumb_path);
    buffer->resize(file_len);
    fread(const_cast<uint8_t*>(buffer->data()), 1, buffer->size(), file);
    fclose(file);
    return X_ERROR_SUCCESS;
  }

  // A deleted package leaves its header behind.
  if (!std::filesystem::exists(package_path)) {
    return X_ERROR_PATH_NOT_FOUND;
  }

  // Upstream canary moves the thumbnail into the header file.
  auto header = vfs::XContentContainerDevice::ReadContainerHeader(
      PackageHeaderPath(package_path));
  if (!header || !header->content_header.is_magic_valid()) {
    return X_ERROR_FILE_NOT_FOUND;
  }
  const auto& metadata = header->content_metadata;
  const uint32_t max_thumbnail_size =
      metadata.metadata_version >= 2 ? vfs::XContentMetadata::kThumbLengthV2
                                     : vfs::XContentMetadata::kThumbLengthV1;
  if (metadata.thumbnail_size == 0 ||
      metadata.thumbnail_size > max_thumbnail_size) {
    return X_ERROR_FILE_NOT_FOUND;
  }
  buffer->assign(metadata.thumbnail,
                 metadata.thumbnail + metadata.thumbnail_size);
  return X_ERROR_SUCCESS;
}

X_RESULT ContentManager::SetContentThumbnail(
    const uint64_t xuid, const XCONTENT_AGGREGATE_DATA& data,
    std::vector<uint8_t> buffer) {
  std::lock_guard<std::recursive_mutex> content_lock(content_lock_);
  std::filesystem::path package_path;
  if (const X_RESULT result = ResolvePackagePath(xuid, data, package_path)) {
    return result;
  }
  if (!std::filesystem::exists(package_path)) {
    return X_ERROR_PATH_NOT_FOUND;
  }
  auto file = xe::filesystem::OpenFile(
      package_path / vfs::kPackageThumbnailFileName, "wb");
  if (!file) {
    return X_ERROR_ACCESS_DENIED;
  }
  fwrite(buffer.data(), 1, buffer.size(), file);
  fclose(file);
  return X_ERROR_SUCCESS;
}

X_RESULT ContentManager::TruncateContent(const uint64_t xuid,
                                         const XCONTENT_AGGREGATE_DATA& data) {
  std::lock_guard<std::recursive_mutex> content_lock(content_lock_);

  std::filesystem::path package_path;
  if (const X_RESULT result = ResolvePackagePath(xuid, data, package_path)) {
    return result;
  }
  if (IsContentOpen(package_path)) {
    return X_ERROR_SHARING_VIOLATION;
  }
  std::error_code ec;
  // A package stored as a container file becomes an empty directory.
  if (!std::filesystem::is_directory(package_path, ec)) {
    if (!xe::filesystem::RemoveFile(package_path, ec) ||
        xe::filesystem::CreateFolder(package_path)) {
      return X_ERROR_ACCESS_DENIED;
    }
    return X_ERROR_SUCCESS;
  }
  std::vector<std::filesystem::path> entries;
  for (const auto& entry :
       std::filesystem::directory_iterator(package_path, ec)) {
    if (entry.path().filename() != vfs::kPackageThumbnailFileName) {
      entries.push_back(entry.path());
    }
  }
  if (ec) {
    return X_ERROR_ACCESS_DENIED;
  }
  for (const auto& entry : entries) {
    if (xe::filesystem::RemoveAll(entry, ec) == static_cast<uintmax_t>(-1)) {
      return X_ERROR_ACCESS_DENIED;
    }
  }
  return X_ERROR_SUCCESS;
}

// Game Vault: a saved game replaced with "create always" is moved to
// <title>\.gvold\<type>\<name> instead of deleted. When the new package is
// closed with nothing written in it (the game's write failed), the old one
// comes back; otherwise the old one stays there as one older copy until the
// next replace. Found by PSYCHOsmurf / Spartan Test: Fall of Cybertron lost a
// save when another thread closed the shared "save" root between the delete
// and the write.
static std::string SaveKey(const std::filesystem::path& p) {
  return xe::utf8::lower_ascii(xe::path_to_utf8(p.lexically_normal()));
}

static std::filesystem::path SaveBackupPath(const std::filesystem::path& p) {
  // <root>\<xuid>\<title>\<type>\<name>
  return p.parent_path().parent_path() / ".gvold" /
         p.parent_path().filename() / p.filename();
}

static bool PackageHasData(const std::filesystem::path& p) {
  std::error_code ec;
  if (!std::filesystem::exists(p, ec)) {
    return false;
  }
  if (!std::filesystem::is_directory(p, ec)) {
    return std::filesystem::file_size(p, ec) > 0 && !ec;
  }
  for (auto it = std::filesystem::recursive_directory_iterator(p, ec);
       !ec && it != std::filesystem::recursive_directory_iterator();
       it.increment(ec)) {
    if (it->is_regular_file(ec) &&
        it->path().filename() != vfs::kPackageThumbnailFileName &&
        it->file_size(ec) > 0) {
      return true;
    }
  }
  return false;
}

bool ContentManager::MoveSaveAside(const std::filesystem::path& package_path) {
  GvStep gv_s{"MoveSaveAside"};
  std::error_code ec;
  if (!PackageHasData(package_path)) {
    return false;
  }
  const std::filesystem::path backup = SaveBackupPath(package_path);
  xe::filesystem::RemoveAll(backup, ec);
  ec.clear();
  ec = xe::filesystem::CreateFolder(backup.parent_path());
  ec.clear();
  xe::filesystem::Rename(package_path, backup, ec);
  if (ec) {
    XELOGW("Game Vault: saves: could not keep the old copy of {} ({}), "
           "replacing it",
           xe::path_to_utf8(package_path.filename()), ec.message());
    return false;
  }
  replaced_saves_[SaveKey(package_path)] = backup;
  XELOGI("Game Vault: saves: old copy of {} kept until the new one is written",
         xe::path_to_utf8(package_path.filename()));
  return true;
}

void ContentManager::RestoreSaveIfEmpty(
    const std::filesystem::path& package_path) {
  GvStep gv_s{"RestoreSaveIfEmpty"};
  auto it = replaced_saves_.find(SaveKey(package_path));
  if (it == replaced_saves_.end()) {
    return;
  }
  const std::filesystem::path backup = it->second;
  replaced_saves_.erase(it);
  if (PackageHasData(package_path)) {
    XELOGI("Game Vault: saves: new {} written",
           xe::path_to_utf8(package_path.filename()));
    return;
  }
  std::error_code ec;
  xe::filesystem::RemoveAll(package_path, ec);
  ec.clear();
  xe::filesystem::Rename(backup, package_path, ec);
  if (ec) {
    XELOGE("Game Vault: saves: new {} closed empty and the old copy could not "
           "be put back ({}); it is in {}",
           xe::path_to_utf8(package_path.filename()), ec.message(),
           xe::path_to_utf8(backup));
  } else {
    XELOGW("Game Vault: saves: new {} closed with nothing written, old copy "
           "put back",
           xe::path_to_utf8(package_path.filename()));
  }
}

// Game Vault: the game was closed after a replace moved the old save aside
// and before the new one was written: put the old one back the next time the
// game looks for it.
void ContentManager::RecoverLeftSave(const std::filesystem::path& package_path) {
  GvStep gv_s{"RecoverLeftSave"};
  std::lock_guard<std::recursive_mutex> content_lock(content_lock_);
  std::error_code ec;
  if (replaced_saves_.count(SaveKey(package_path)) ||
      !std::filesystem::exists(package_path, ec) ||
      IsContentOpen(package_path) || PackageHasData(package_path)) {
    return;
  }
  const std::filesystem::path backup = SaveBackupPath(package_path);
  if (!PackageHasData(backup)) {
    return;
  }
  xe::filesystem::RemoveAll(package_path, ec);
  ec.clear();
  xe::filesystem::Rename(backup, package_path, ec);
  if (!ec) {
    XELOGW("Game Vault: saves: {} was left empty last time, old copy put back",
           xe::path_to_utf8(package_path.filename()));
  }
}

X_RESULT ContentManager::DeleteContent(const uint64_t xuid,
                                       const XCONTENT_AGGREGATE_DATA& data,
                                       bool keep_old) {
  GvLockWait gv_lw{"DeleteContent"};
  std::lock_guard<std::recursive_mutex> content_lock(content_lock_);
  gv_lw.Done();

  std::filesystem::path package_path;
  {
    GvStep gv_s{"Delete:resolve"};
    if (const X_RESULT result = ResolvePackagePath(xuid, data, package_path)) {
      return result;
    }
  }
  bool gv_open;
  {
    GvStep gv_s{"Delete:isopen"};
    gv_open = IsContentOpen(package_path);
  }
  if (gv_open) {
    return X_ERROR_SHARING_VIOLATION;
  }
  if (keep_old && data.content_type == XContentType::kSavedGame &&
      MoveSaveAside(package_path)) {
    return X_ERROR_SUCCESS;
  }
  if (data.content_type == XContentType::kSavedGame) {
    // A real delete takes the older copy with it.
    std::error_code ec;
    xe::filesystem::RemoveAll(SaveBackupPath(package_path), ec);
    replaced_saves_.erase(SaveKey(package_path));
  }
  std::error_code remove_ec;
  const std::uintmax_t removed = xe::filesystem::RemoveAll(package_path, remove_ec);
  if (removed > 0 && removed != static_cast<std::uintmax_t>(-1)) {
    return X_ERROR_SUCCESS;
  } else {
    return X_ERROR_PATH_NOT_FOUND;
  }
}

std::filesystem::path ContentManager::ResolveGameUserContentPath(
    const uint64_t xuid) {
  auto xuid_str = fmt::format("{:016X}", xuid);
  auto title_id = fmt::format("{:08X}", kernel_state_->title_id());

  return root_path_ / xuid_str / kDashboardStringID / "00010000" / xuid_str /
         title_id;
}

bool ContentManager::IsContentOpen(
    const std::filesystem::path& package_path) const {
  // A name in another case, with the shared bit or for another user can reach
  // the same package so open ones are matched by their host files.
  return std::ranges::any_of(open_packages_, [&](const auto& content) {
    std::error_code ec;
    return std::filesystem::equivalent(package_path,
                                       content.second->package_path(), ec);
  });
}

void ContentManager::CloseOpenedFilesFromContent(
    const ContentPackage& package) {
  // TODO(Gliniak): Cleanup this code to care only about handles
  // related to provided content
  const std::vector<object_ref<XFile>> all_files_handles =
      kernel_state_->object_table()->GetObjectsByType<XFile>(
          XObject::Type::File);

  for (const object_ref<XFile>& file : all_files_handles) {
    std::string file_path = file->entry()->absolute_path();
    bool is_file_inside_content =
        utf8::starts_with(file_path, package.device_path());

    if (is_file_inside_content) {
      file->ReleaseHandle();
    }
  }
}

// Game Vault: free and total bytes of the drive the saves go to (the games drive once they were moved there).
// When no way of asking answers (the games drive of some consoles refuses it: "Access is denied"), games are told
// a fixed amount instead of 0, which made them say "not enough space" with a nearly empty drive (2026-12-13).
// Both numbers stay under 2 GB so a game that reads only 32 bits, signed or not, still sees room.
static constexpr uint64_t kGvUnknownFreeBytes = 0x70000000ull;   // 1792 MB
static constexpr uint64_t kGvUnknownTotalBytes = 0x7FF00000ull;  // 2047 MB

void ContentManager::GvSaveDriveSpace(uint64_t& free_bytes, uint64_t& total_bytes) const {
  const std::filesystem::path root =
      kernel_state_ && kernel_state_->emulator()
          ? kernel_state_->emulator()->content_root_for(XContentType::kSavedGame)
          : root_path_;
  static std::atomic<int> logged{0};  // 1 = answered, 2 = not answered: each logged once per run
  // Testing: gv_test_space.txt in LocalState. A line "fail" acts as if the drive would not say; any other line is a
  // folder that each way of asking is tried on once, with the answers logged.
  static const bool test_fail = []() {
    std::ifstream file(xe::filesystem::GetUserFolder() / "gv_test_space.txt");
    bool fail = false;
    for (std::string line; std::getline(file, line);) {
      while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
      if (line.empty()) continue;
      if (line == "fail") {
        fail = true;
        continue;
      }
      for (const int skip : {2, 1}) {
        uint64_t f = 0, t = 0;
        std::string h;
        const bool ok = xe::filesystem::DriveSpace(xe::to_path(line), f, t, h, skip);
        XELOGI("Game Vault: space test {} way {}: {} ({} MB free of {} MB)", line, skip, ok ? "ANSWERED" : "refused", f >> 20,
               t >> 20);
        if (!ok) XELOGI("Game Vault: space test {} way {}: {}", line, skip, h);
      }
    }
    return fail;
  }();
  // A drive that would not say once is not asked again this run: games ask often, and the answer does not change.
  static std::atomic<bool> unknown{false};
  std::string how;
  if (!test_fail && !unknown && xe::filesystem::DriveSpace(root, free_bytes, total_bytes, how)) {
    if (how != "space" && logged.exchange(1) != 1) {
      XELOGI("Game Vault: save drive space from the {}: {} MB free of {} MB", how, free_bytes >> 20,
             total_bytes >> 20);
    }
    return;
  }
  if (test_fail) how = "test: gv_test_space.txt says fail";
  unknown = true;
  free_bytes = kGvUnknownFreeBytes;
  total_bytes = kGvUnknownTotalBytes;
  if (logged.exchange(2) != 2) {
    XELOGW("Game Vault: save drive space unknown for {} ({}); games are told {} MB free", xe::path_to_utf8(root),
           how, kGvUnknownFreeBytes >> 20);
  }
}

uint64_t ContentManager::GetContentTotalSpace() const {
  uint64_t free_bytes = 0, total_bytes = 0;
  GvSaveDriveSpace(free_bytes, total_bytes);
  return total_bytes;
}

uint64_t ContentManager::GetContentFreeSpace() const {
  uint64_t free_bytes = 0, total_bytes = 0;
  GvSaveDriveSpace(free_bytes, total_bytes);
  return free_bytes;
}

bool ContentManager::UpdateSpaData(vfs::Entry* spa_file_update) {
  vfs::File* file;
  if (spa_file_update->Open(vfs::FileAccess::kFileReadData, &file) !=
      X_STATUS_SUCCESS) {
    return false;
  }

  std::vector<uint8_t> data(spa_file_update->size());

  size_t read_bytes = 0;
  if (file->ReadSync(std::span<uint8_t>(data.data(), spa_file_update->size()),
                     0, &read_bytes) != X_STATUS_SUCCESS) {
    return false;
  }

  xam::SpaInfo new_spa_data(std::span<uint8_t>(data.data(), data.size()));
  kernel_state_->xam_state()->LoadSpaInfo(&new_spa_data);
  kernel_state_->emulator()->game_info_database()->Update(&new_spa_data);
  return true;
}

}  // namespace xam
}  // namespace kernel
}  // namespace xe
