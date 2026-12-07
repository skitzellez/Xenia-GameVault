/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */
#include "xenia/patcher/patch_db.h"

#include <algorithm>
#include <regex>
#include <unordered_map>

#include "xenia/base/cvar.h"
#include "xenia/base/embedded_bundle.h"
#include "xenia/base/filesystem.h"
#include "xenia/base/logging.h"
#include "xenia/config.h"
#include "xenia/memory.h"

#include "embedded_bundle_patches.h"

DEFINE_bool(apply_patches, true, "Enables custom patching functionality",
            "General");

namespace xe {
namespace patcher {

namespace {

const std::regex kPatchFilenameRegex("^[A-Fa-f0-9]{8}.*\\.patch\\.toml$");

// Hands every readable .patch.toml in dir to visit as (filename, contents).
template <typename Fn>
void ForEachPatchFileInDir(const std::filesystem::path& dir, Fn&& visit) {
  if (!std::filesystem::exists(dir) || !std::filesystem::is_directory(dir)) {
    return;
  }
  for (const auto& fi : xe::filesystem::ListFiles(dir)) {
    std::string filename = xe::path_to_utf8(fi.name);
    if (!std::regex_match(filename, kPatchFilenameRegex)) {
      continue;
    }
    std::string contents = xe::filesystem::ReadAllText(fi.path / fi.name);
    if (contents.empty()) {
      continue;
    }
    visit(std::move(filename), std::move(contents));
  }
}

}  // namespace

PatchDB::PatchDB(std::filesystem::path patches_dir)
    : patches_dir_(std::move(patches_dir)) {}

PatchDB::~PatchDB() {}

void PatchDB::LoadPatches() {
  loaded_patches_.clear();
  if (!cvars::apply_patches) {
    return;
  }

  ForEachPatchFileInDir(
      patches_dir_, [this](std::string filename, std::string contents) {
        PatchFileEntry loaded = ReadPatchFromString(filename, contents);
        if (loaded.title_id != -1) {
          loaded.filename = std::move(filename);
          loaded_patches_.push_back(std::move(loaded));
        }
      });
  // Game Vault: patches switched on by default (from the patch set built into
  // Xenia) for games that play badly without them. A patch file of the
  // player's own for that game (patches folder) replaces these.
  // Gears of War: 60 FPS; Black Shading Fix (no predicated tiling - the
  // characters were see-through).
  struct DefaultOn {
    uint32_t title_id;
    std::vector<std::string> names;
  };
  std::vector<DefaultOn> kGameVaultDefaultOn = {
      {0x4D5307D5, {"60 FPS", "Black Shading Fix"}},
  };
  // Game Vault fixes from the server (config.h): "patches = [...]" for a game replaces the built-in choice above.
  // The player's own picks below still replace both.
  for (const auto& [id, picked] : config::GameVaultFixPatches()) {
    std::erase_if(kGameVaultDefaultOn, [&](const DefaultOn& d) { return d.title_id == id; });
    XELOGI("PatchDB: {:08X}: {} patch(es) switched on by Game Vault fixes", id, picked.size());
    kGameVaultDefaultOn.push_back({id, picked});
  }
  // Game Vault 2026-11-16 (a player: "Is there a way to apply patches to 360
  // games? Like 60fps"): the patches the player picked in Game Vault's 360
  // game settings, "<title id>.patches.txt" in its xenia-config folder, one
  // patch name per line. The file replaces the built-in choice for that game
  // (an empty file: none, Gears of War too).
  if (!config::gamevault_settings_folder.empty()) {
    static const std::regex kPicked("^([A-Fa-f0-9]{8})\\.patches\\.txt$");
    for (const auto& fi :
         xe::filesystem::ListFiles(config::gamevault_settings_folder)) {
      std::string filename = xe::path_to_utf8(fi.name);
      std::smatch m;
      if (!std::regex_match(filename, m, kPicked)) {
        continue;
      }
      uint32_t title_id =
          static_cast<uint32_t>(std::stoul(m[1].str(), nullptr, 16));
      DefaultOn picked{title_id, {}};
      std::string text = xe::filesystem::ReadAllText(fi.path / fi.name);
      size_t pos = 0;
      while (pos < text.size()) {
        size_t end = text.find('\n', pos);
        if (end == std::string::npos) end = text.size();
        std::string name = text.substr(pos, end - pos);
        pos = end + 1;
        while (!name.empty() && (name.back() == '\r' || name.back() == ' '))
          name.pop_back();
        if (!name.empty()) picked.names.push_back(std::move(name));
      }
      std::erase_if(kGameVaultDefaultOn, [&](const DefaultOn& d) {
        return d.title_id == title_id;
      });
      XELOGI("PatchDB: {:08X}: {} patch(es) picked in Game Vault", title_id,
             picked.names.size());
      kGameVaultDefaultOn.push_back(std::move(picked));
    }
  }
  for (const auto& defaults : kGameVaultDefaultOn) {
    if (std::any_of(loaded_patches_.cbegin(), loaded_patches_.cend(),
                    [&](const PatchFileEntry& e) {
                      return e.title_id == defaults.title_id;
                    })) {
      continue;
    }
    for (PatchSourceFile& file :
         EnumerateBundledPatchesForTitle(defaults.title_id)) {
      bool any = false;
      for (PatchInfoEntry& info : file.entry.patch_info) {
        info.is_enabled =
            std::find(defaults.names.cbegin(), defaults.names.cend(),
                      info.patch_name) != defaults.names.cend();
        any |= info.is_enabled;
      }
      if (any) {
        file.entry.filename = file.filename;
        loaded_patches_.push_back(std::move(file.entry));
      }
    }
  }
  // Game Vault 2026-12-07 (a player: "Are cheats supported for these games?
  // Like Xbox 360 games"): the player's own patch files (cheats) that Game
  // Vault copied from "<games drive>\Game Vault\xbox 360 cheats" into
  // "<xenia-config>\cheats". The ones picked in Game Vault's 360 game settings
  // are on (same patches.txt as above); a game with no pick there keeps each
  // file's own is_enabled. They come after the built-in choice, so a game's
  // fixes stay on next to its cheats.
  if (!config::gamevault_settings_folder.empty()) {
    size_t cheats = 0;
    ForEachPatchFileInDir(
        config::gamevault_settings_folder / "cheats",
        [&](std::string filename, std::string contents) {
          PatchFileEntry loaded = ReadPatchFromString(filename, contents);
          if (loaded.title_id == static_cast<uint32_t>(-1)) return;
          auto picked = std::find_if(
              kGameVaultDefaultOn.cbegin(), kGameVaultDefaultOn.cend(),
              [&](const DefaultOn& d) { return d.title_id == loaded.title_id; });
          if (picked != kGameVaultDefaultOn.cend())
            for (PatchInfoEntry& info : loaded.patch_info)
              info.is_enabled =
                  std::find(picked->names.cbegin(), picked->names.cend(),
                            info.patch_name) != picked->names.cend();
          loaded.filename = std::move(filename);
          loaded_patches_.push_back(std::move(loaded));
          cheats++;
        });
    if (cheats) XELOGI("PatchDB: {} cheat file(s) from Game Vault", cheats);
  }
  XELOGI("PatchDB: Loaded patches for {} titles", loaded_patches_.size());
}

PatchFileEntry PatchDB::ReadPatchFromString(
    const std::string& filename, std::string_view toml_content) const {
  PatchFileEntry patch_file;
  toml::parse_result patch_toml_fields;

  try {
    patch_toml_fields = toml::parse(toml_content);
  } catch (...) {
    XELOGE("PatchDB: Cannot parse patch file: {}", filename);
    patch_file.title_id = -1;
    return patch_file;
  };

  auto title_name = patch_toml_fields.get_as<std::string>("title_name");
  auto title_id = patch_toml_fields.get_as<std::string>("title_id");
  auto hashes_node = patch_toml_fields.get("hash");

  if (!title_name || !title_id || !hashes_node) {
    XELOGE("PatchDB: Cannot load patch file: {}", filename);
    patch_file.title_id = -1;
    return patch_file;
  }

  patch_file.title_id = strtoul(title_id->get().c_str(), NULL, 16);
  patch_file.title_name = title_name->get();
  ReadHashes(patch_file, hashes_node);

  auto patch_array = patch_toml_fields.get("patch");
  if (!patch_array->is_array()) {
    return patch_file;
  }

  for (const auto& patch_entry : *patch_array->as_array()) {
    if (!patch_entry.is_table()) {
      continue;
    }

    PatchInfoEntry patch = PatchInfoEntry();
    ReadPatchHeader(patch, patch_entry.as_table());
    patch_file.patch_info.push_back(patch);
  }
  return patch_file;
}

bool PatchDB::ReadPatchData(std::vector<PatchDataEntry>& patch_data,
                            const std::pair<std::string, PatchData> data_type,
                            const toml::table* patch_fields) const {
  auto patch_data_fields = patch_fields->get_as<toml::array>(data_type.first);
  if (!patch_data_fields) {
    return true;
  }

  for (const auto& patch_data_table : *patch_data_fields) {
    if (!patch_data_table.is_table()) {
      continue;
    }

    auto table = patch_data_table.as_table();
    auto address =
        static_cast<uint32_t>(table->get_as<int64_t>("address")->get());
    size_t alloc_size = (size_t)data_type.second.size;

    switch (data_type.second.type) {
      case PatchDataType::kBE8: {
        uint16_t value =
            static_cast<uint16_t>(table->get_as<int64_t>("value")->get());
        patch_data.push_back({address, PatchDataValue(alloc_size, value)});
        break;
      }
      case PatchDataType::kBE16: {
        uint16_t value =
            static_cast<uint16_t>(table->get_as<int64_t>("value")->get());
        patch_data.push_back(
            {address, PatchDataValue(alloc_size, xe::byte_swap(value))});
        break;
      }
      case PatchDataType::kBE32: {
        uint32_t value =
            static_cast<uint32_t>(table->get_as<int64_t>("value")->get());
        patch_data.push_back(
            {address, PatchDataValue(alloc_size, xe::byte_swap(value))});
        break;
      }
      case PatchDataType::kBE64: {
        uint64_t value = table->get_as<int64_t>("value")->get();
        patch_data.push_back(
            {address, PatchDataValue(alloc_size, xe::byte_swap(value))});
        break;
      }
      case PatchDataType::kF64: {
        const auto value_field = table->get("value");
        double value = 0.0;
        if (value_field->is_floating_point()) {
          value = value_field->as_floating_point()->get();
        }
        if (value_field->is_integer()) {
          value = static_cast<double>(value_field->as_integer()->get());
        }

        patch_data.push_back(
            {address, PatchDataValue(alloc_size, xe::byte_swap(value))});
        break;
      }
      case PatchDataType::kF32: {
        const auto value_field = table->get("value");
        float value = 0.0f;
        if (value_field->is_floating_point()) {
          value = static_cast<float>(value_field->as_floating_point()->get());
        }
        if (value_field->is_integer()) {
          value = static_cast<float>(value_field->as_integer()->get());
        }

        patch_data.push_back(
            {address, PatchDataValue(alloc_size, xe::byte_swap(value))});
        break;
      }
      case PatchDataType::kString: {
        std::string value = table->get_as<std::string>("value")->get();
        patch_data.push_back({address, PatchDataValue(value)});
        break;
      }
      case PatchDataType::kU16String: {
        std::u16string value =
            xe::to_utf16(table->get_as<std::string>("value")->get());
        patch_data.push_back({address, PatchDataValue(value)});
        break;
      }
      case PatchDataType::kByteArray: {
        std::vector<uint8_t> data;
        const std::string value = table->get_as<std::string>("value")->get();

        bool success = string_util::hex_string_to_array(data, value);
        if (!success) {
          XELOGW("PatchDB: Cannot convert hex string to byte array! Skipping",
                 address);
          return false;
        }
        patch_data.push_back({address, PatchDataValue(data)});
        break;
      }
      default: {
        XELOGW("PatchDB: Unknown patch data type for address {:08X}! Skipping",
               address);
        return false;
      }
    }
  }
  return true;
}

std::vector<PatchFileEntry> PatchDB::GetTitlePatches(
    const uint32_t title_id, const std::optional<uint64_t> hash) {
  std::vector<PatchFileEntry> title_patches;

  std::ranges::copy_if(
      std::as_const(loaded_patches_), std::back_inserter(title_patches),
      [=](const PatchFileEntry entry) {
        bool hash_exist =
            std::ranges::find(entry.hashes, hash) != entry.hashes.cend();

        return entry.title_id == title_id && hash_exist;
      });

  return title_patches;
}

void PatchDB::ReadHashes(PatchFileEntry& patch_entry,
                         const toml::node* hashes_node) const {
  auto add_hash = [&patch_entry](const toml::node* hash_node) {
    if (!hash_node->is_string()) {
      return;
    }

    const auto string_hash = hash_node->as_string()->get();
    if (string_hash.empty()) {
      return;
    }

    patch_entry.hashes.push_back(
        xe::string_util::from_string<uint64_t>(string_hash, true));
  };

  if (hashes_node->is_value()) {
    add_hash(hashes_node);
  }

  if (hashes_node->is_array()) {
    for (const auto& hash_entry : *hashes_node->as_array()) {
      add_hash(&hash_entry);
    }
  }
}

void PatchDB::ReadPatchHeader(PatchInfoEntry& patch_info,
                              const toml::table* patch_fields) const {
  std::string patch_name = {};
  std::string patch_desc = {};
  std::string patch_author = {};
  bool is_enabled = false;

  if (patch_fields->contains("name")) {
    patch_name = patch_fields->get_as<std::string>("name")->get();
  }
  if (patch_fields->contains("desc")) {
    patch_desc = patch_fields->get_as<std::string>("desc")->get();
  }
  if (patch_fields->contains("author")) {
    patch_author = patch_fields->get_as<std::string>("author")->get();
  }
  if (patch_fields->contains("is_enabled")) {
    is_enabled = patch_fields->get_as<bool>("is_enabled")->get();
  }

  patch_info.id = 0;  // Todo(Gliniak): Implement id for future GUI stuff
  patch_info.patch_name = patch_name;
  patch_info.patch_desc = patch_desc;
  patch_info.patch_author = patch_author;
  patch_info.is_enabled = is_enabled;

  // Iterate through all available data sizes
  for (const auto& patch_data_type : patch_data_types_size_) {
    bool success =
        ReadPatchData(patch_info.patch_data, patch_data_type, patch_fields);

    if (!success) {
      XELOGE("PatchDB: Cannot read patch {}", patch_name);
      break;
    }
  }
}

namespace {

// Decompresses + parses the embedded bundle once and indexes by title_id.
// The bundle is compiled in and immutable, so the cache lives forever.
struct BundledIndex {
  std::vector<PatchSourceFile> all;
  std::unordered_map<uint32_t, std::vector<size_t>> by_title;
};

const BundledIndex& GetBundledIndex() {
  static const BundledIndex index = []() {
    BundledIndex idx;
    EmbeddedBundle bundle(xe::embedded_bundle_patches::kBundleData,
                          xe::embedded_bundle_patches::kBundleSize);
    if (!bundle.ok()) {
      XELOGE("BundledIndex: bundle decompress failed");
      return idx;
    }
    PatchDB scratch{std::filesystem::path()};
    bundle.ForEach([&](std::string_view name, std::string_view data) {
      std::string filename(name);
      if (!filename.ends_with(".patch.toml")) {
        return;
      }
      PatchFileEntry entry = scratch.ReadPatchFromString(filename, data);
      if (entry.title_id == static_cast<uint32_t>(-1)) {
        return;
      }
      PatchSourceFile file;
      file.filename = std::move(filename);
      file.toml_content = std::string(data);
      file.entry = std::move(entry);
      idx.all.push_back(std::move(file));
    });
    std::sort(idx.all.begin(), idx.all.end(),
              [](const PatchSourceFile& a, const PatchSourceFile& b) {
                return a.filename < b.filename;
              });
    for (size_t i = 0; i < idx.all.size(); ++i) {
      idx.by_title[idx.all[i].entry.title_id].push_back(i);
    }
    return idx;
  }();
  return index;
}

}  // namespace

std::vector<PatchSourceFile> EnumerateBundledPatchesForTitle(
    uint32_t title_id) {
  std::vector<PatchSourceFile> out;
  if (title_id == 0) {
    return out;
  }
  const auto& idx = GetBundledIndex();
  auto it = idx.by_title.find(title_id);
  if (it == idx.by_title.end()) {
    return out;
  }
  out.reserve(it->second.size());
  for (size_t i : it->second) {
    out.push_back(idx.all[i]);
  }
  return out;
}

std::vector<PatchSourceFile> EnumerateLocalPatchesForTitle(
    const std::filesystem::path& patches_dir, uint32_t title_id) {
  std::vector<PatchSourceFile> out;
  if (title_id == 0) {
    return out;
  }
  // The title id inside the file decides ownership, not the filename prefix.
  PatchDB scratch{std::filesystem::path()};
  ForEachPatchFileInDir(
      patches_dir, [&](std::string filename, std::string contents) {
        PatchFileEntry entry = scratch.ReadPatchFromString(filename, contents);
        if (entry.title_id != title_id) {
          return;
        }
        PatchSourceFile file;
        file.filename = std::move(filename);
        file.toml_content = std::move(contents);
        file.entry = std::move(entry);
        out.push_back(std::move(file));
      });
  std::sort(out.begin(), out.end(),
            [](const PatchSourceFile& a, const PatchSourceFile& b) {
              return a.filename < b.filename;
            });
  return out;
}

std::string PatchDisplayName(const PatchSourceFile& file) {
  std::string display = file.filename;
  if (auto dash = display.find(" - "); dash != std::string::npos) {
    display = display.substr(dash + 3);
  }
  if (auto suffix = display.rfind(".patch.toml"); suffix != std::string::npos) {
    display = display.substr(0, suffix);
  }
  return display;
}

}  // namespace patcher
}  // namespace xe
