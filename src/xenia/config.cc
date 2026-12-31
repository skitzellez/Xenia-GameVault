/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2020 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "config.h"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <fstream>
#include <mutex>
#include <functional>
#include <optional>
#include <sstream>
#include <string_view>

#include "third_party/fmt/include/fmt/format.h"
#include "xenia/base/assert.h"
#include "xenia/base/cvar.h"
#include "xenia/base/filesystem.h"
#include "xenia/base/logging.h"
#include "xenia/base/string.h"
#include "xenia/base/string_buffer.h"
#include "xenia/base/system.h"
#include "xenia/emulator.h"
#include "xenia/ui/config_helpers.h"
#include "xenia/vfs/iso_metadata.h"
#include "xenia/vfs/stfs_metadata.h"
#include "xenia/vfs/xbe_metadata.h"
#include "xenia/vfs/xex_metadata.h"
#include "xenia/vfs/zar_metadata.h"

toml::parse_result ParseFile(const std::filesystem::path& filename) {
  return toml::parse_file(xe::path_to_utf8(filename));
}

CmdVar(config, "", "Specifies the target config to load.");

DEFINE_uint32(
    defaults_date, 0,
    "Do not modify - internal version of the default values in the config, for "
    "seamless updates if default value of any option is changed.",
    "Config");

namespace config {
std::string config_name = "xenia-canary-netplay.config.toml";  // Game Vault writes this one
std::filesystem::path config_folder;
std::filesystem::path config_path;
std::string game_config_suffix = ".config.toml";
std::function<void()> config_saved_callback;

// Empty for none, and for XeFu's, which every original Xbox game would
// otherwise share.
std::filesystem::path GetGameConfigPath(uint32_t title_id) {
  if (!title_id || title_id == xe::kXeFuTitleId) {
    return {};
  }
  return config_folder / "config" /
         (fmt::format("{:08X}", title_id) + game_config_suffix);
}

std::filesystem::path GetBundledDataPath(const std::string& subdirectory) {
  return xe::filesystem::GetExecutablePath().parent_path() / subdirectory;
}

bool sortCvar(cvar::IConfigVar* a, cvar::IConfigVar* b) {
  if (a->category() < b->category()) {
    return true;
  }
  if (a->category() > b->category()) {
    return false;
  }
  if (a->name() < b->name()) {
    return true;
  }
  return false;
}

// Game Vault: Xenia 1.1.8.501 saved its gv_fixes setting under "[Game Vault]".
// A bare TOML table name can't have a space, so the next start could not read
// the file. Rename that header to "[GameVault]" before parsing.
static void GvRepairConfigHeaders(const std::filesystem::path& config_path) {
  std::string text;
  {
    std::ifstream in(config_path, std::ios::binary);
    if (!in.is_open()) {
      return;
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    text = ss.str();
  }
  const std::string bad = "[Game Vault]";
  size_t pos = text.find(bad);
  if (pos == std::string::npos) {
    return;
  }
  while (pos != std::string::npos) {
    text.replace(pos, bad.size(), "[GameVault]");
    pos = text.find(bad, pos);
  }
  std::ofstream out(config_path, std::ios::binary | std::ios::trunc);
  if (out.is_open()) {
    out << text;
    XELOGI("Game Vault: repaired a [Game Vault] header in {}", config_path);
  }
}

toml::parse_result ParseConfig(const std::filesystem::path& config_path) {
  GvRepairConfigHeaders(config_path);
  try {
    return ParseFile(config_path);
  } catch (toml::parse_error& e) {
    xe::FatalError(fmt::format("Failed to parse config file '{}':\n\n{}",
                               config_path, e.what()));
    return toml::parse_result();
  }
}

void PrintConfigToLog(const std::filesystem::path& file_path) {
  std::ifstream file(file_path);
  if (!file.is_open()) {
    return;
  }

  std::string config_dump = "----------- CONFIG DUMP -----------\n";
  std::string config_line = "";
  while (std::getline(file, config_line)) {
    if (config_line.empty()) {
      continue;
    }

    // Find place where comment begins and cut that part.
    const size_t comment_mark_position = config_line.find_first_of("#");
    if (comment_mark_position != std::string::npos) {
      config_line.erase(comment_mark_position, config_line.length());
    }

    // Check if remaining part of line is empty.
    if (std::ranges::all_of(std::as_const(config_line), isspace)) {
      continue;
    }
    // Check if line is a category mark. If it is add new line on start for
    // improved visibility.
    const bool category_mark = config_line.at(0) == '[';
    config_dump += (category_mark ? "\n" : "") + config_line + "\n";
  }
  config_dump += "----------- END OF CONFIG DUMP ----";
  XELOGI("{}", xe::strip_pii(config_dump));

  file.close();
}

// Loads an old value a same-name alias maps to one of the cvar's new type into
// a game config. True if an alias applied.
static bool LoadAliasedGameConfigValue(cvar::IConfigVar* config_var,
                                       const toml::node& node) {
  std::optional<std::string_view> value = node.value<std::string_view>();
  if (!value) {
    return false;
  }
  for (const auto& alias : xe::ui::GetCvarAliases()) {
    if (alias.old_name != config_var->name() ||
        alias.new_name != alias.old_name || alias.old_value != *value) {
      continue;
    }
    if (dynamic_cast<cvar::ConfigVar<bool>*>(config_var)) {
      toml::value new_value(alias.new_value == "true");
      config_var->LoadGameConfigValue(&new_value);
    } else {
      toml::value new_value(alias.new_value);
      config_var->LoadGameConfigValue(&new_value);
    }
    return true;
  }
  return false;
}

void MigrateLegacyCvars(const toml::table& config) {
  if (!cvar::ConfigVars) {
    return;
  }

  for (const auto& [category_name, category_table] : config) {
    if (!category_table.is_table()) {
      continue;
    }

    for (const auto& [key, value] : *category_table.as_table()) {
      std::string var_name = std::string(key);
      std::string var_value = value.value_or("");

      if (var_value.length() >= 2 && var_value.front() == '"' &&
          var_value.back() == '"') {
        var_value = var_value.substr(1, var_value.length() - 2);
      }

      // Legacy: the removed "mute" bool now just means volume = 0.
      if (var_name == "mute") {
        if (value.value<bool>().value_or(var_value == "true")) {
          auto volume_var = cvar::ConfigVars->find("volume");
          if (volume_var != cvar::ConfigVars->end()) {
            toml::value<int64_t> zero(0);
            static_cast<cvar::IConfigVar*>(volume_var->second)
                ->LoadConfigValue(&zero);
          }
        }
        continue;
      }

      // String values for integer cvars presented as UI dropdowns
      // (user_language, user_country, video_standard,
      // internal_display_resolution) -> integer ids.
      if (const auto* options = xe::ui::FindIntCvarEnumOptions(var_name)) {
        for (const auto& option : *options) {
          if (option.name == var_value) {
            auto config_var = (*cvar::ConfigVars).find(var_name);
            if (config_var != (*cvar::ConfigVars).end()) {
              toml::value<int64_t> int_value(option.value);
              static_cast<cvar::IConfigVar*>(config_var->second)
                  ->LoadConfigValue(&int_value);
            }
            break;
          }
        }
      }

      for (const auto& alias : xe::ui::GetCvarAliases()) {
        // Support wildcard "*" to match any value and copy it as-is
        bool name_matches = (var_name == alias.old_name);
        bool value_matches =
            (alias.old_value == "*") || (var_value == alias.old_value);

        if (name_matches && value_matches) {
          auto new_cvar = (*cvar::ConfigVars).find(alias.new_name);
          if (new_cvar != (*cvar::ConfigVars).end()) {
            auto config_var = static_cast<cvar::IConfigVar*>(new_cvar->second);
            // If new_value is "*", copy the original value as-is
            std::string final_value =
                (alias.new_value == "*") ? var_value : alias.new_value;
            // A bool doesn't load from a string node.
            if (dynamic_cast<cvar::ConfigVar<bool>*>(config_var)) {
              toml::value new_value(final_value == "true");
              config_var->LoadConfigValue(&new_value);
            } else {
              toml::value new_value(final_value);
              config_var->LoadConfigValue(&new_value);
            }
            // Loading the old value under the same name, now of another type,
            // failed before this migrated it.
            if (alias.old_name == alias.new_name &&
                cvar::config_type_mismatch_warnings) {
              std::erase(*cvar::config_type_mismatch_warnings, alias.new_name);
            }
          }
          break;
        }
      }
    }
  }
}

void ReadConfig(const std::filesystem::path& file_path,
                bool update_if_no_version_stored) {
  if (!cvar::ConfigVars) {
    return;
  }

  const auto config = ParseConfig(file_path);

  PrintConfigToLog(file_path);

  // Loading an actual global config file that exists - if there's no
  // defaults_date in it, it's very old (before updating was added at all, thus
  // all defaults need to be updated).
  auto defaults_date_cvar =
      dynamic_cast<cvar::ConfigVar<uint32_t>*>(cv::cv_defaults_date);
  assert_not_null(defaults_date_cvar);
  defaults_date_cvar->SetConfigValue(0);
  for (auto& it : *cvar::ConfigVars) {
    auto config_var = static_cast<cvar::IConfigVar*>(it.second);
    toml::path config_key =
        toml::path(config_var->category() + "." + config_var->name());

    const auto config_key_node = config.at_path(config_key);
    if (config_key_node) {
      config_var->LoadConfigValue(config_key_node.node());
    }
  }

  // Log command line overrides (after config values are loaded)
  bool has_overrides = false;
  for (const auto& it : *cvar::ConfigVars) {
    auto config_var = static_cast<cvar::IConfigVar*>(it.second);
    if (config_var->commandline_value() != config_var->config_value()) {
      if (!has_overrides) {
        XELOGI("Command line overrides:");
        has_overrides = true;
      }
      XELOGI("  {} = {}", config_var->name(),
             xe::strip_pii(config_var->commandline_value()));
    }
  }

  MigrateLegacyCvars(config);
  uint32_t config_defaults_date = defaults_date_cvar->GetTypedConfigValue();
  if (update_if_no_version_stored || config_defaults_date) {
    cvar::IConfigVarUpdate::ApplyUpdates(config_defaults_date);
  }

  // Check for type mismatch warnings
  if (cvar::config_type_mismatch_warnings &&
      !cvar::config_type_mismatch_warnings->empty()) {
    std::string warning_message =
        "The following config values had invalid types and have been reset to "
        "defaults:\n\n";
    for (const auto& name : *cvar::config_type_mismatch_warnings) {
      warning_message += "  - " + name + "\n";
    }
    warning_message +=
        "\nPlease check your config file. The config will be saved with the "
        "correct types.";

    xe::ShowSimpleMessageBox(xe::SimpleMessageBoxType::Warning,
                             warning_message);

    // Clear warnings
    cvar::config_type_mismatch_warnings->clear();
  }

  XELOGI("Loaded config: {}", xe::strip_pii(xe::path_to_utf8(file_path)));
}

uint32_t LoadGameConfigForFile(const std::filesystem::path& game_path) {
  if (game_path.empty() || !std::filesystem::exists(game_path)) {
    return 0;
  }

  std::string ext = xe::path_to_utf8(game_path.extension());
  std::transform(ext.begin(), ext.end(), ext.begin(),
                 [](unsigned char c) { return std::tolower(c); });

  uint32_t title_id = 0;

  if (ext == ".iso") {
    if (auto metadata = xe::vfs::ExtractIsoMetadata(game_path)) {
      title_id = metadata->title_id;
    } else if (auto xbe = xe::vfs::ExtractXbeMetadata(game_path)) {
      // An original Xbox disc.
      title_id = xbe->title_id;
    }
  } else if (ext == ".xbe") {
    if (auto metadata = xe::vfs::ExtractXbeMetadata(game_path)) {
      title_id = metadata->title_id;
    }
  } else if (ext == ".zar") {
    if (auto metadata = xe::vfs::ExtractZarMetadata(game_path)) {
      title_id = metadata->title_id;
    }
  } else if (ext == ".xex") {
    if (auto metadata = xe::vfs::ExtractXexMetadata(game_path)) {
      title_id = metadata->title_id;
    }
  } else {
    // Unknown extension - try all formats.
    if (auto metadata = xe::vfs::ExtractStfsMetadata(game_path)) {
      title_id = metadata->title_id;
      // An Xbox Original package is configured as the game its executable
      // names, as the library lists it, or not at all.
      if (metadata->content_type == uint32_t(xe::XContentType::kXboxTitle)) {
        const auto xbe = xe::vfs::ExtractXbeMetadata(game_path);
        title_id = xbe ? xbe->title_id : 0;
      }
    } else if (auto metadata = xe::vfs::ExtractXexMetadata(game_path)) {
      title_id = metadata->title_id;
    } else if (auto metadata = xe::vfs::ExtractZarMetadata(game_path)) {
      title_id = metadata->title_id;
    } else if (auto metadata = xe::vfs::ExtractIsoMetadata(game_path)) {
      title_id = metadata->title_id;
    } else if (auto metadata = xe::vfs::ExtractXbeMetadata(game_path)) {
      // An original Xbox disc, which launches whatever its extension.
      title_id = metadata->title_id;
    }
  }

  if (!cvar::ConfigVars) {
    return title_id;
  }

  // Drop the previous title's overrides so cvars revert to base config + the
  // new title's overrides only.
  for (auto& it : *cvar::ConfigVars) {
    static_cast<cvar::IConfigVar*>(it.second)->ClearGameConfigValue();
  }

  if (title_id == 0) {
    XELOGI("Could not extract title_id from: {}",
           xe::strip_pii(xe::path_to_utf8(game_path)));
    return 0;
  }

  XELOGI("Extracted title_id {:08X} from: {}", title_id,
         xe::strip_pii(xe::path_to_utf8(game_path)));

  // Load the game config directly into cvars.
  const auto game_config_path = GetGameConfigPath(title_id);
  if (game_config_path.empty() || !std::filesystem::exists(game_config_path)) {
    return title_id;
  }

  try {
    const auto config = ParseConfig(game_config_path);
    XELOGI("Loading game config: {}",
           xe::strip_pii(xe::path_to_utf8(game_config_path)));

    size_t override_count = 0;
    for (auto& it : *cvar::ConfigVars) {
      auto config_var = static_cast<cvar::IConfigVar*>(it.second);
      toml::path config_key =
          toml::path(config_var->category() + "." + config_var->name());

      const auto config_key_node = config.at_path(config_key);
      if (config_key_node) {
        if (!LoadAliasedGameConfigValue(config_var, *config_key_node.node())) {
          config_var->LoadGameConfigValue(config_key_node.node());
        }
        override_count++;

        std::stringstream ss;
        ss << config_key_node;
        XELOGI("  {} = {}", config_var->name(), ss.str());
      }
    }

    XELOGI("Applied {} game config override(s)", override_count);
  } catch (const std::exception& e) {
    XELOGE("Failed to parse game config {}: {}",
           xe::strip_pii(xe::path_to_utf8(game_config_path)),
           xe::strip_pii(e.what()));
  }

  return title_id;
}

void SaveGameConfig(uint32_t title_id, const toml::table& config_table) {
  const auto game_config_path = GetGameConfigPath(title_id);
  if (game_config_path.empty()) {
    XELOGW("Not saving a game config for title {:08X}", title_id);
    return;
  }

  try {
    xe::filesystem::CreateParentFolder(game_config_path);
    std::ofstream file(game_config_path);
    if (!file.is_open()) {
      throw std::runtime_error("Failed to open file for writing");
    }

    file << "# Game-specific config overrides\n";
    file << "# Title ID: " << fmt::format("{:08X}", title_id) << "\n\n";
    file << config_table << "\n";
    file.close();

    XELOGI("Saved game config for title {:08X}", title_id);
  } catch (const std::exception& e) {
    XELOGE("Failed to save game config {}: {}",
           xe::strip_pii(xe::path_to_utf8(game_config_path)),
           xe::strip_pii(e.what()));
    throw;
  }
}

// Resolves a possibly dotted category ("GPU.Debug") to a nested table, creating
// intermediates. toml::path splits on '.', so a table stored under the literal
// key "GPU.Debug" would never be found on load.
toml::table* ResolveSectionTable(toml::table& root, std::string_view section) {
  toml::table* table = &root;
  size_t start = 0;
  while (true) {
    size_t dot = section.find('.', start);
    std::string key(section.substr(
        start, dot == std::string_view::npos ? dot : dot - start));
    if (key.empty()) {
      return nullptr;
    }
    if (!table->contains(key)) {
      table->insert(key, toml::table{});
    }
    table = (*table)[key].as_table();
    if (!table || dot == std::string_view::npos) {
      return table;
    }
    start = dot + 1;
  }
}

void SaveGameConfigSetting(xe::Emulator* emulator, const char* section,
                           const char* cvar_name, const std::string& value) {
  const uint32_t title_id = emulator ? emulator->game_config_title_id() : 0;
  if (!title_id) {
    return;
  }

  toml::table config_table = LoadGameConfig(title_id);

  auto* section_table = ResolveSectionTable(config_table, section);
  if (section_table) {
    section_table->insert_or_assign(cvar_name, value);
  }

  SaveGameConfig(title_id, config_table);
}

void SaveGameConfigSetting(xe::Emulator* emulator, const char* section,
                           const char* cvar_name, bool value) {
  const uint32_t title_id = emulator ? emulator->game_config_title_id() : 0;
  if (!title_id) {
    return;
  }

  toml::table config_table = LoadGameConfig(title_id);

  auto* section_table = ResolveSectionTable(config_table, section);
  if (section_table) {
    section_table->insert_or_assign(cvar_name, value);
  }

  SaveGameConfig(title_id, config_table);
}

void SaveGameConfigSetting(xe::Emulator* emulator, const char* section,
                           const char* cvar_name, int32_t value) {
  const uint32_t title_id = emulator ? emulator->game_config_title_id() : 0;
  if (!title_id) {
    return;
  }

  toml::table config_table = LoadGameConfig(title_id);

  auto* section_table = ResolveSectionTable(config_table, section);
  if (section_table) {
    section_table->insert_or_assign(cvar_name, value);
  }

  SaveGameConfig(title_id, config_table);
}

void SaveGameConfigSetting(xe::Emulator* emulator, const char* section,
                           const char* cvar_name, uint32_t value) {
  const uint32_t title_id = emulator ? emulator->game_config_title_id() : 0;
  if (!title_id) {
    return;
  }

  toml::table config_table = LoadGameConfig(title_id);

  auto* section_table = ResolveSectionTable(config_table, section);
  if (section_table) {
    section_table->insert_or_assign(cvar_name, value);
  }

  SaveGameConfig(title_id, config_table);
}

void SaveGameConfigSetting(xe::Emulator* emulator, const char* section,
                           const char* cvar_name, double value) {
  const uint32_t title_id = emulator ? emulator->game_config_title_id() : 0;
  if (!title_id) {
    return;
  }

  toml::table config_table = LoadGameConfig(title_id);

  auto* section_table = ResolveSectionTable(config_table, section);
  if (section_table) {
    section_table->insert_or_assign(cvar_name, value);
  }

  SaveGameConfig(title_id, config_table);
}

toml::table LoadGameConfig(uint32_t title_id) {
  const auto game_config_path = GetGameConfigPath(title_id);

  toml::table config_table;
  if (!game_config_path.empty() && std::filesystem::exists(game_config_path)) {
    try {
      config_table = toml::parse_file(xe::path_to_utf8(game_config_path));
    } catch (const std::exception& e) {
      XELOGE("Failed to parse game config {}: {}",
             xe::strip_pii(xe::path_to_utf8(game_config_path)),
             xe::strip_pii(e.what()));
    }
  }
  return config_table;
}

void ReloadConfig() {
  if (config_path.empty()) {
    return;
  }

  if (std::filesystem::exists(config_path)) {
    ReadConfig(config_path, false);
    XELOGI("Reloaded config from: {}",
           xe::strip_pii(xe::path_to_utf8(config_path)));
  }
}

void SaveConfig() {
  if (config_path.empty()) {
    return;
  }

  // All cvar defaults have been updated on loading - store the current date.
  auto defaults_date_cvar =
      dynamic_cast<cvar::ConfigVar<uint32_t>*>(cv::cv_defaults_date);
  assert_not_null(defaults_date_cvar);
  defaults_date_cvar->SetConfigValue(
      cvar::IConfigVarUpdate::GetLastUpdateDate());

  std::vector<cvar::IConfigVar*> vars;
  if (cvar::ConfigVars) {
    for (const auto& s : *cvar::ConfigVars) {
      vars.push_back(s.second);
    }
  }
  std::ranges::sort(vars, [](auto a, auto b) {
    if (a->category() < b->category()) {
      return true;
    }
    if (a->category() > b->category()) {
      return false;
    }
    if (a->name() < b->name()) {
      return true;
    }
    return false;
  });

  // we use our own write logic because cpptoml doesn't
  // allow us to specify comments :(
  std::string last_category;
  bool last_multiline_description = false;
  xe::StringBuffer sb;
  for (auto config_var : vars) {
    if (config_var->is_transient()) {
      continue;
    }

    if (last_category != config_var->category()) {
      if (!last_category.empty()) {
        sb.Append('\n', 2);
      }
      last_category = config_var->category();
      last_multiline_description = false;
      sb.AppendFormat("[{}]\n", last_category);
    } else if (last_multiline_description) {
      last_multiline_description = false;
      sb.Append('\n');
    }

    auto value = config_var->config_value();
    size_t line_count;
    if (xe::utf8::find_any_of(value, "\n") == std::string_view::npos) {
      auto line = fmt::format("{} = {}", config_var->name(),
                              config_var->config_value());
      sb.Append(line);
      line_count = xe::utf8::count(line);
    } else {
      auto lines = xe::utf8::split(value, "\n");
      auto first = lines.cbegin();
      sb.AppendFormat("{} = {}\n", config_var->name(), *first);
      auto last = std::prev(lines.cend());
      for (auto it = std::next(first); it != last; ++it) {
        sb.Append(*it);
        sb.Append('\n');
      }
      sb.Append(*last);
      line_count = xe::utf8::count(*last);
    }

    constexpr size_t value_alignment = 50;
    const auto& description = config_var->description();
    if (!description.empty()) {
      if (line_count < value_alignment) {
        sb.Append(' ', value_alignment - line_count);
      }
      if (xe::utf8::find_any_of(description, "\n") == std::string_view::npos) {
        sb.AppendFormat("\t# {}\n", config_var->description());
      } else {
        auto lines = xe::utf8::split(description, "\n");
        auto first = lines.cbegin();
        sb.Append("\t# ");
        sb.Append(*first);
        sb.Append('\n');
        for (auto it = std::next(first); it != lines.cend(); ++it) {
          sb.Append(' ', value_alignment);
          sb.Append("\t# ");
          sb.Append(*it);
          sb.Append('\n');
        }
        last_multiline_description = true;
      }
    }
  }

  // save the config file
  xe::filesystem::CreateParentFolder(config_path);

  auto handle = xe::filesystem::OpenFile(config_path, "wb");
  if (!handle) {
    XELOGE("Failed to open '{}' for writing.",
           xe::strip_pii(xe::path_to_utf8(config_path)));
  } else {
    fwrite(sb.buffer(), 1, sb.length(), handle);
    fclose(handle);
  }

  // Notify that config was saved
  if (config_saved_callback) {
    config_saved_callback();
  }
}

void SetConfigSavedCallback(std::function<void()> callback) {
  config_saved_callback = callback;
}

void SetupConfig(const std::filesystem::path& config_folder) {
  config::config_folder = config_folder;
  // check if the user specified a specific config to load
  if (!cvars::config.empty()) {
    config_path = xe::to_path(cvars::config);
    if (std::filesystem::exists(config_path)) {
      // An external config file may contain only explicit overrides - in this
      // case, it will likely not contain the defaults version; don't update
      // from the version 0 in this case. Or, it may be a full config - in this
      // case, if it's recent enough (created at least in 2021), it will contain
      // the version number - updates the defaults in it.
      ReadConfig(config_path, false);
      return;
    }
  }
  // if the user specified a --config argument, but the file doesn't exist,
  // let's also load the default config
  if (!config_folder.empty()) {
    config_path = config_folder / config_name;
    if (std::filesystem::exists(config_path)) {
      ReadConfig(config_path, true);
    }
    // Re-save the loaded config to present the most up-to-date list of
    // parameters to the user, if new options were added, descriptions were
    // updated, or default values were changed.
    SaveConfig();
  }
}

// Game Vault: settings a game needs that are off by default, so the player does not have to find them. Applied
// only when the player has no <title id>.config.toml of their own. Kept as game values: never written to the
// player's main config file.
struct BuiltInGameConfig {
  const char* title_id;
  const char* toml;
};
const BuiltInGameConfig kBuiltInGameConfigs[] = {
    // WWE 2K17: freezes when a match starts (xenia-canary issue 235); custom wrestlers' pictures (drawn by the
    // game, then read back) are garbled without resolve read-back (same engine: game-compatibility issue 32).
    // Wrestlers lost clothes, hair and lower legs (heads floating, referee invisible) with forward-only shaders
    // translated without the main loop (user check, 2026-10-27: whole bodies with it off for this game).
    {"545408BA",
     "[Memory]\nignore_offset_for_ranged_allocations = true\n"
     "[GPU]\nreadback_resolve = \"fast\"\n"
     "[GPU.Debug]\ndxbc_forward_jumps_without_loop = false\ndxbc_switch = false\n"},
    // dxbc_switch off as well (2026-12-31): the bodies were whole with the "if" form of the main loop, the default until
    // 1.1.8.504 (11-26). With the "switch" form WWE '12's wrestlers lost legs, boots, shirts and heads again and the
    // referee was gone; off = whole (Series X, demo match and own match). The other WWE games: same engine, not seen yet.
    // The other WWE games crash when a match starts without it, like WWE 2K17 (xenia-canary game-compatibility
    // 72 WWE '12, 32 WWE 2K14, 85 SvR 2011: "ignore_offset_for_ranged_allocations = true to prevent crashes at the
    // start of matches"; a player asked 11-02 "whenever I start a match the game crashes").
    // They also get the two picture settings WWE 2K14-2K17 have (same Yuke's engine): WWE '12's attract-mode match
    // showed only shadows and floating pieces of the wrestlers; with all three the bodies are whole (owner check on
    // the console, 2026-11-11: "its fixed"). Owner: "floating characters like all the other ones", so the whole
    // series gets them.
#define GV_WWE_SETTINGS                                       \
  "[Memory]\nignore_offset_for_ranged_allocations = true\n" \
  "[GPU]\nreadback_resolve = \"fast\"\n"                    \
  "[GPU.Debug]\ndxbc_forward_jumps_without_loop = false\ndxbc_switch = false\n"
    {"545107E0", GV_WWE_SETTINGS},   // SmackDown vs. Raw 2007
    {"5451080B", GV_WWE_SETTINGS},   // SmackDown vs. Raw 2008
    {"54510826", GV_WWE_SETTINGS},   // SmackDown vs. Raw 2009
    {"54510844", GV_WWE_SETTINGS},   // SmackDown vs. Raw 2010
    {"5451085D", GV_WWE_SETTINGS},   // SmackDown vs. Raw 2011
    {"54510890", GV_WWE_SETTINGS},   // WWE '12
    {"545108B4", GV_WWE_SETTINGS},   // WWE 13
    // WWE 2K14, 2K15 and 2K16: the same engine as WWE 2K17, so the same three settings. 2K14 checked 2026-11-09 on
    // the owner console (attract-mode match): without the shader setting the wrestlers lose legs, arms and heads,
    // with it every body is whole (a player's photo showed the same: Undertaker's hat and coat, no head or hands).
    // Need for Speed Most Wanted (2012): after the opening cutscene the main thread waits for data its shaders
    // export to memory; without reading it back the screen stays black for good (owner console 2026-11-13,
    // upstream game-compatibility #1054). With the read-back (and Edge's "only write back the bytes the draw
    // changed") it drives at ~30 fps.
    {"45410961",
     "[GPU]\nreadback_memexport = true\nreadback_resolve = \"fast\"\n"},
    // Need for Speed The Run: the first stage never finished loading (main thread waits for exported data, 2 of 2 on the
    // Series X 2026-12-31); with the read-back it loads and drives. Upstream game-compatibility #116 says the same.
    {"4541094A",
     "[GPU]\nreadback_memexport = true\nreadback_resolve = \"fast\"\n"},
    {"545408B2",   // WWE 2K14
     "[Memory]\nignore_offset_for_ranged_allocations = true\n"
     "[GPU]\nreadback_resolve = \"fast\"\n"
     "[GPU.Debug]\ndxbc_forward_jumps_without_loop = false\ndxbc_switch = false\n"},
    {"545408B6",   // WWE 2K15
     "[Memory]\nignore_offset_for_ranged_allocations = true\n"
     "[GPU]\nreadback_resolve = \"fast\"\n"
     "[GPU.Debug]\ndxbc_forward_jumps_without_loop = false\ndxbc_switch = false\n"},
    {"315A07D2",   // WWE 2K16 (a 2K title ID)
     "[Memory]\nignore_offset_for_ranged_allocations = true\n"
     "[GPU]\nreadback_resolve = \"fast\"\n"
     "[GPU.Debug]\ndxbc_forward_jumps_without_loop = false\ndxbc_switch = false\n"},
    // Naruto: The Broken Bond (+ demo): black, stretched textures
    // (xenia-canary game-compatibility issue 87, xenia-canary issue 906).
    {"55530825",
     "[GPU]\nclear_memory_page_state = true\n"
     "gpu_allow_invalid_upload_range = true\n"},
    {"5553882E",
     "[GPU]\nclear_memory_page_state = true\n"
     "gpu_allow_invalid_upload_range = true\n"},
    // Blur: 3D far too bright without resolve read-back (its brightness adaptation reads the picture back; xenia-canary
    // game-compatibility issue 549, label gpu-readback). A player's Blur also lost the graphics device (2026-10-19).
    {"41560845", "[GPU]\nreadback_resolve = \"fast\"\n"},
    // James Bond 007: Blood Stone (same studio as Blur): gameplay pure white without resolve read-back, menus and
    // cutscenes fine (xenia-canary game-compatibility issue 587, label gpu-readback; console check 2026-11-05).
    {"4156081F", "[GPU]\nreadback_resolve = \"fast\"\n"},
    // Forza Motorsport 3: the road streaky and white without resolve read-back (xenia-canary game-compatibility
    // issue 409, label gpu-readback). "full" drew it right but the race stuttered; our deferred copies under "fast"
    // garbled the GPU commands while a race loaded (Xenia closed). Plain "fast": right road, smooth (2026-11-09).
    {"4D53084D", "[GPU]\nreadback_resolve = \"fast\"\nreadback_resolve_deferred = false\n"},
    // GTA IV (+ Episodes from Liberty City, same title ID): its resolves stay on the GPU (not labelled gpu-readback
    // on xenia-canary game-compatibility issue 14); reading ~1,700 of them back per second held the streets at ~20 fps
    // on the console. No visible change without it (user check, 2026-10-27).
    {"545407F2", "[GPU]\nreadback_resolve = \"none\"\n"},
    // Disney Infinity 3.0: without read-back the picture turns black (its brightness), without memory export
    // read-back the whole scene is missing. Read once per GPU mark; disc reads at host speed (console 2026-11-30).
    {"42560832",
     "[GPU]\nreadback_resolve = \"fast\"\nreadback_memexport = true\ngv_invalidate_pages = 8\ngpu_allow_invalid_upload_range = true\n"
     "[D3D12]\ngv_readback_memexport_mode = 2\ngv_readback_max_kb = 64\ngv_decompress_cubes = true\n"
     "[Storage]\nstorage_request_timing = false\n"},
    // Disney Infinity 2.0 (Marvel Super Heroes), same engine: black after the title screen without the same read-backs.
    // Unlike 3.0 it needs the big resolves read back too (with 3.0's 64 KB limit the 3D stayed at 1/255). Console
    // check 2026-12-06 on the Series X: title, Toy Box intro and the desert at 30 fps, brightness right.
    {"4256082C",
     "[GPU]\nreadback_resolve = \"fast\"\nreadback_memexport = true\ngv_invalidate_pages = 8\ngpu_allow_invalid_upload_range = true\n"
     "[D3D12]\ngv_readback_memexport_mode = 2\ngv_decompress_cubes = true\n"
     "[Storage]\nstorage_request_timing = false\n"},
    // Disney Infinity (1.0), same engine: after the title screen only the "move your spark" hint, the 3D all black.
    // 2.0's read-backs draw it (console check 2026-12-12 on the Series X: the spark intro, the garden and the gate,
    // 30 fps once its shaders are built).
    {"4256081E",
     "[GPU]\nreadback_resolve = \"fast\"\nreadback_memexport = true\ngv_invalidate_pages = 8\ngpu_allow_invalid_upload_range = true\n"
     "[D3D12]\ngv_readback_memexport_mode = 2\ngv_decompress_cubes = true\n"
     "[Storage]\nstorage_request_timing = false\n"},
    // The Orange Box (Half-Life 2, Episodes One and Two, Portal, Team Fortress 2): every text garbled or dots. The
    // Source engine draws its letters, resolves them and reads them back at once; "fast" hands it the previous
    // frame's copy (xenia-canary game-compatibility issue 235). Console check 2026-11-02: all text readable, 30 fps.
    {"4541080F", "[GPU]\nreadback_resolve = \"full\"\n"},
    // The other Source engine games, same garbled text (labels tech-engine-source + gpu-readback on xenia-canary
    // game-compatibility): Left 4 Dead 2 menu unreadable on the console (2026-11-10).
    {"45410830", "[GPU]\nreadback_resolve = \"full\"\n"},   // Left 4 Dead
    {"454108D4", "[GPU]\nreadback_resolve = \"full\"\n"},   // Left 4 Dead 2
    {"45410912", "[GPU]\nreadback_resolve = \"full\"\n"},   // Portal 2
    {"58410960", "[GPU]\nreadback_resolve = \"full\"\n"},   // Portal: Still Alive
    // Counter-Strike: GO: read through broken pointers while loading its menu map in every start on 1.1.8.730 (15 of 15 on
    // one player's console, 0 of 17 on .679). What .730 changed about when things happen is as before for it.
    {"5841125A", "[GPU]\nreadback_resolve = \"full\"\n"
                 "[CPU]\ngv_precompile_used_functions = 0\n"
                 "[Storage]\ngv_drive_speed = 1.0\ngv_drive_near_kb = 0\n[D3D12]\ngv_upload_thread = false\ngv_replay_thread = false\n"},
    {"55530804", "[GPU]\nreadback_resolve = \"full\"\n"},   // Dark Messiah: Might and Magic Elements
    // Call of Duty: Modern Warfare 3: blood pools drawn as solid red squares with gv_depth_no_alpha_kill (made for
    // Naughty Bear, which needs it); without it the splatter shape is right (console check 2026-11-24).
    {"415608CB", "[D3D12]\ngv_depth_no_alpha_kill = false\n"},
    // Spider-Man 4 (Radical's 2010 prototype, Prototype engine, title ID 565507EF): the whole city covered in dark
    // diagonal stripes; its shadows compare 24-bit float depth, so the depth must be converted exactly
    // (console check 2026-11-16: stripes gone, city, Spider-Man, cars and people drawn).
    // Its far city (low-detail buildings drawn at the far limit with an EQUAL depth test, vertex shaders
    // 8600CF524724E6AA and 868447C81D52EDC2) then covered the near city as a raised "slab" (the same engine's
    // "corrupted draw distance", xenia-project game-compatibility 472); skipping its draws leaves the near city
    // whole (console check 2026-11-17). The far skyline is missing until the EQUAL / far-depth emulation is fixed.
    {"565507EF", "[GPU]\ndepth_float24_convert_in_pixel_shader = true\ndepth_float24_round = true\n"
                 "[D3D12]\nd3d12_skip_vertex_shader = \"8600CF524724E6AA,868447C81D52EDC2\"\n"},
    // From upstream game-compatibility reports (issue numbers below, read 2026-12-01). Not tested here: we do not
    // own these games. Only these title IDs are touched.
    // Battle: Los Angeles #788: does not boot with protect_zero; brightness needs read-back.
    {"58410B42", "[Memory]\nprotect_zero = false\n[GPU]\nreadback_resolve = \"fast\"\n"},
    // Saints Row #20, Saints Row 2 #242, Saints Row: The Third #161: writes to address 0x40 / stops when loading.
    {"545107D1", "[Memory]\nprotect_zero = false\n"},
    {"545107FC", "[Memory]\nprotect_zero = false\n"},
    {"5451086D", "[Memory]\nprotect_zero = false\n[GPU]\nreadback_resolve = \"fast\"\n"},
    // Saints Row IV #757: black without read-back.
    {"4B4D07F6", "[Memory]\nprotect_zero = false\n[GPU]\nreadback_resolve = \"fast\"\n"},
    // Sacred 2 #868 (title screen), Blackwater #682, Civilization Revolution #569 (boot), Bass Pro Shops: The Strike
    // #271, Project Sylpheed #928 (menu, with mount_cache, which is on by default).
    {"4B4D07D1", "[Memory]\nprotect_zero = false\n"},
    {"464F07F2", "[Memory]\nprotect_zero = false\n"},
    {"545407E5", "[Memory]\nprotect_zero = false\n"},
    {"474907D1", "[Memory]\nprotect_zero = false\n"},
    {"535107D4", "[Memory]\nprotect_zero = false\n"},
    // Dead or Alive Xtreme 2 #619, N3 #611, Devil May Cry HD #146: stale picture memory.
    {"544307D2", "[GPU]\nclear_memory_page_state = true\n"},
    {"4D5307DB", "[GPU]\nclear_memory_page_state = true\n"},
    {"4343081E", "[GPU]\nclear_memory_page_state = true\n"},
    // From players' reports on Discord and upstream game-compatibility, 2026-12-26. Not tested here (we do not own
    // these games). LEGO games: models burst into spikes without memory export read-back (#236 Star Wars III, #1022
    // Harry Potter 1-4, #1040 Batman 2, #1141 Marvel's Avengers, #1166 Marvel Super Heroes). Read once per GPU mark,
    // as for Disney Infinity: waiting after every draw is far too slow on the Xbox.
#define GV_LEGO_SETTINGS "[GPU]\nreadback_memexport = true\n[D3D12]\ngv_readback_memexport_mode = 2\n"
    {"4C4107F3", GV_LEGO_SETTINGS},   // LEGO Star Wars III: The Clone Wars
    {"42560802", GV_LEGO_SETTINGS},   // LEGO Pirates of the Caribbean (same engine and same picture, no upstream report)
    {"575207E6", GV_LEGO_SETTINGS},   // LEGO Harry Potter: Years 1-4
    {"57520817", GV_LEGO_SETTINGS},   // LEGO Batman 2: DC Super Heroes
    {"57520835", GV_LEGO_SETTINGS},   // LEGO Marvel Super Heroes
    {"5752084F", GV_LEGO_SETTINGS},   // LEGO Marvel's Avengers
    // Resident Evil 5 #337: far too dark, and flickering, without resolve read-back.
    {"434307D4", "[GPU]\nreadback_resolve = \"fast\"\n"},
    // Fight Night Round 4: blotchy skin and gloves (compressed cube maps, as Disney Infinity 3.0) and scrambled shorts and
    // robes. The game draws each boxer's clothes once while loading, then compresses that picture on the CPU as soon as the
    // GPU says it is done, so the read-back has to be in memory before that. Plain "fast" lands too late (shorts still
    // scrambled), readback_resolve_deferred = false gives a second fight the clothes of the first. Two settings found by
    // PSYCHO; console check 2026-12-29 on the Series S: gym, two fights in a row, entrances, 60 fps.
    {"45410894", "[GPU]\nreadback_resolve = \"fast\"\n"
                 "[D3D12]\ngv_decompress_cubes = true\ngv_readback_resolve_at_fence = true\n"},
    // NCAA Football 10 and 12: black field and jerseys (12), black sideline uniforms (10). The game paints them while
    // loading and compresses the pictures on the CPU. Whole-screen pictures stop coming back after 300 frames: always
    // reading them took NCAA 12 from 60 to 33-48 fps in play (Series X, 2026-12-30).
    {"454108A4", "[GPU]\nreadback_resolve = \"fast\"\n"
                 "[D3D12]\ngv_readback_resolve_at_fence = true\ngv_readback_settle_frames = 300\ngv_readback_settle_all = true\n"},
    {"4541094E", "[GPU]\nreadback_resolve = \"fast\"\n"
                 "[D3D12]\ngv_readback_resolve_at_fence = true\ngv_readback_settle_frames = 300\ngv_readback_settle_all = true\n"},
};

void ApplyBuiltInGameConfig(const std::string_view title_id) {
  for (const auto& game : kBuiltInGameConfigs) {
    if (title_id == game.title_id) {
      const auto config = toml::parse(game.toml);
      for (auto& it : *cvar::ConfigVars) {
        auto config_var = static_cast<cvar::IConfigVar*>(it.second);
        const auto node = config.at_path(
            toml::path(config_var->category() + "." + config_var->name()));
        if (node) {
          config_var->LoadGameConfigValue(node.node());
        }
      }
      XELOGI("Loaded built-in game config: {}", title_id);
    }
  }
}


std::filesystem::path gamevault_settings_folder;

static cvar::IConfigVar* FindConfigVar(std::string_view category, std::string_view name) {
  for (auto& it : *cvar::ConfigVars) {
    auto config_var = static_cast<cvar::IConfigVar*>(it.second);
    if (config_var->category() == category && config_var->name() == name) {
      return config_var;
    }
  }
  return nullptr;
}

// A home-network or this-device IPv4 address (10/8, 172.16/12, 192.168/16, 127/8): where an XLink Kai engine may be.
static bool PrivateIPv4(std::string_view s) {
  int part[4], n = 0;
  size_t i = 0;
  while (n < 4) {
    int v = 0, digits = 0;
    while (i < s.size() && s[i] >= '0' && s[i] <= '9' && digits < 3) {
      v = v * 10 + (s[i++] - '0');
      digits++;
    }
    if (!digits || v > 255) return false;
    part[n++] = v;
    if (n < 4) {
      if (i >= s.size() || s[i] != '.') return false;
      i++;
    }
  }
  if (i != s.size()) return false;
  return part[0] == 10 || part[0] == 127 || (part[0] == 172 && part[1] >= 16 && part[1] <= 31) ||
         (part[0] == 192 && part[1] == 168);
}

// The player's choices for one game from Game Vault's 360 game settings page (x360_game.inc in Game Vault). Only
// the settings that page offers are taken, each only with a value it offers: the file sits in a folder other apps
// of the same publisher can write, so nothing else in it may change Xenia.
static void ApplyGameVaultSettings(const std::string_view title_id) {
  if (gamevault_settings_folder.empty()) return;
  const auto path = gamevault_settings_folder / (std::string(title_id) + game_config_suffix);
  std::error_code ec;
  if (!std::filesystem::exists(path, ec)) return;
  toml::table table;
  try {
    table = ParseFile(path);
  } catch (const std::exception& e) {
    XELOGE("Game Vault: 360 game settings for {} could not be read: {}", title_id, e.what());
    return;
  }
  auto int_in = [](const toml::node* n, std::initializer_list<int64_t> ok) {
    auto v = n->value<int64_t>();
    return v && std::find(ok.begin(), ok.end(), *v) != ok.end();
  };
  auto text_in = [](const toml::node* n, std::initializer_list<std::string_view> ok) {
    auto v = n->value<std::string>();
    return v && std::find(ok.begin(), ok.end(), std::string_view(*v)) != ok.end();
  };
  struct Allowed {
    const char* category;
    const char* name;
    std::function<bool(const toml::node*)> valid;
  };
  const Allowed allowed[] = {
      {"GPU", "draw_resolution_scale_x", [&](const toml::node* n) { return int_in(n, {1, 2, 3}); }},
      {"GPU", "draw_resolution_scale_y", [&](const toml::node* n) { return int_in(n, {1, 2, 3}); }},
      {"GPU", "framerate_limit", [&](const toml::node* n) { return int_in(n, {0, 30, 60}); }},
      {"GPU", "vsync", [](const toml::node* n) { return n->is_boolean(); }},
      {"GPU", "readback_resolve", [&](const toml::node* n) { return text_in(n, {"fast", "full", "none"}); }},
      {"Content", "license_mask", [&](const toml::node* n) { return int_in(n, {0, 1}); }},
      {"Console", "user_language",
       [&](const toml::node* n) { return int_in(n, {1, 2, 3, 4, 5, 6, 7, 8, 9, 11, 12, 16}); }},
      // Online (Xbox Live through Xenia Web Services): 0 off, 2 on
      {"Live", "network_mode", [&](const toml::node* n) { return int_in(n, {0, 1, 2}); }},
      {"Network", "systemlink_transport",
       [&](const toml::node* n) { return text_in(n, {"tunnel", "kai", "linkplay", "off"}); }},
      // Private Link Play room: letters and digits only, at most 16 (the relay address itself is never taken from here)
      {"Network", "systemlink_linkplay_room",
       [](const toml::node* n) {
         auto v = n->value<std::string>();
         return v && v->size() <= 16 &&
                std::all_of(v->begin(), v->end(), [](char c) {
                  return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
                });
       }},
      {"Network", "systemlink_kai_engine",
       [](const toml::node* n) {
         auto v = n->value<std::string>();
         return v && PrivateIPv4(*v);
       }},
  };
  int taken = 0, dropped = 0;
  for (const auto& a : allowed) {
    const auto node = table.at_path(toml::path(std::string(a.category) + "." + a.name));
    if (!node) continue;
    auto* config_var = FindConfigVar(a.category, a.name);
    if (config_var && a.valid(node.node())) {
      config_var->LoadGameConfigValue(node.node());
      taken++;
    } else {
      XELOGW("Game Vault: 360 game settings for {}: {}.{} left out (not a value the page offers)", title_id,
             a.category, a.name);
      dropped++;
    }
  }
  XELOGI("Game Vault: 360 game settings for {}: {} taken, {} left out", title_id, taken, dropped);
}

// Game Vault (Xbox app): at title load, the game's own config file, or the
// built-in settings for games known to need them, then the player's choices from Game Vault.

std::function<std::string()> gamevault_fixes_fetch;

// The server's fixes file, fetched once per run when the kept copy is missing or over 6 hours old
static const toml::table& GameVaultFixes() {
  static toml::table fixes;
  static std::once_flag once;
  std::call_once(once, [] {
    if (config_folder.empty()) return;
    const auto path = config_folder / "gvfixes.toml";
    std::error_code ec;
    bool fresh = false;
    if (std::filesystem::exists(path, ec)) {
      auto age = std::filesystem::file_time_type::clock::now() - std::filesystem::last_write_time(path, ec);
      fresh = !ec && age < std::chrono::hours(6) && age > -std::chrono::hours(1);
    }
    if (!fresh && gamevault_fixes_fetch) {
      std::string text = gamevault_fixes_fetch();
      if (!text.empty()) {
        try {
          (void)toml::parse(text);   // only a file that reads replaces the kept one
          const auto tmp = config_folder / "gvfixes.toml.new";
          {
            std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
            out.write(text.data(), std::streamsize(text.size()));
          }
          std::filesystem::rename(tmp, path, ec);
          XELOGI("Game Vault fixes: new list from the server ({} bytes)", text.size());
        } catch (const std::exception& e) {
          XELOGE("Game Vault fixes: the server's list could not be read: {}", e.what());
        }
      } else {
        XELOGI("Game Vault fixes: server not reached, using the kept list");
      }
    }
    if (std::filesystem::exists(path, ec)) {
      try {
        fixes = ParseFile(path);
      } catch (const std::exception& e) {
        XELOGE("Game Vault fixes: kept list could not be read: {}", e.what());
      }
    }
  });
  return fixes;
}

const toml::table* GameVaultFix(std::string_view title_id) {
  const auto* games = GameVaultFixes()["games"].as_table();
  if (!games) return nullptr;
  std::string id(title_id);
  std::transform(id.begin(), id.end(), id.begin(), [](unsigned char c) { return char(std::toupper(c)); });
  return (*games)[id].as_table();
}

std::vector<std::pair<uint32_t, std::vector<std::string>>> GameVaultFixPatches() {
  std::vector<std::pair<uint32_t, std::vector<std::string>>> out;
  const auto* games = GameVaultFixes()["games"].as_table();
  if (!games) return out;
  for (const auto& [key, node] : *games) {
    const auto* game = node.as_table();
    const auto* list = game ? (*game)["patches"].as_array() : nullptr;
    if (!list) continue;
    uint32_t id = 0;
    const std::string_view k = key.str();
    if (k.size() != 8 || std::from_chars(k.data(), k.data() + k.size(), id, 16).ec != std::errc() || !id) continue;
    std::vector<std::string> names;
    for (const auto& n : *list) {
      if (auto v = n.value<std::string>()) names.push_back(*v);
    }
    out.emplace_back(id, std::move(names));
  }
  return out;
}

// The server's settings for one game, over the built-in ones. Never a storage path, address or URL.
static void ApplyServerGameConfig(const std::string_view title_id) {
  const toml::table* fix = GameVaultFix(title_id);
  const toml::table* config = fix ? (*fix)["config"].as_table() : nullptr;
  if (!config) return;
  size_t applied = 0;
  for (auto& it : *cvar::ConfigVars) {
    auto config_var = static_cast<cvar::IConfigVar*>(it.second);
    const auto node = config->at_path(toml::path(config_var->category() + "." + config_var->name()));
    if (!node) continue;
    std::string name = config_var->name();
    std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) { return char(std::tolower(c)); });
    if (config_var->category() == "Storage" || name.find("path") != std::string::npos ||
        name.find("root") != std::string::npos || name.find("url") != std::string::npos ||
        name.find("address") != std::string::npos) {
      XELOGW("Game Vault fixes: {} skipped (not allowed from the server)", config_var->name());
      continue;
    }
    if (!LoadAliasedGameConfigValue(config_var, *node.node())) {
      config_var->LoadGameConfigValue(node.node());
    }
    std::stringstream ss;
    ss << node;
    XELOGI("Game Vault fixes: {} = {}", config_var->name(), ss.str());
    applied++;
  }
  XELOGI("Game Vault fixes: {} setting(s) for {} from the server", applied, title_id);
}

std::string gamevault_language;

// A game left on Xenia's language (no setting for this game, Xenia's own still English) is told Game Vault's
// language, so its text and its achievements match Game Vault. A language the player picked for the game wins.
static void ApplyGameVaultLanguage() {
  if (gamevault_language.empty() || gamevault_language == "en") return;
  static const std::pair<const char*, int32_t> kIds[] = {{"pt", 9}, {"es", 5}, {"fr", 4}, {"de", 3}, {"it", 6}};
  int32_t id = 0;
  for (const auto& [code, value] : kIds) {
    if (gamevault_language == code) id = value;
  }
  if (!id) return;
  auto* var = dynamic_cast<cvar::ConfigVar<int32_t>*>(FindConfigVar("Console", "user_language"));
  if (!var) return;
  if (var->has_game_config_value()) {
    XELOGI("Game Vault: game language from this game's settings ({})", *var->current_value());
    return;
  }
  if (var->GetTypedConfigValue() != 1) {
    XELOGI("Game Vault: game language from Xenia's settings ({})", var->GetTypedConfigValue());
    return;
  }
  var->SetGameConfigValue(id);
  XELOGI("Game Vault: game language follows Game Vault ({} = {})", gamevault_language, id);
}

void LoadGameConfig(const std::string_view title_id, bool arcade) {
  if (!cvar::ConfigVars) {
    return;
  }
  for (auto& it : *cvar::ConfigVars) {
    static_cast<cvar::IConfigVar*>(it.second)->ClearGameConfigValue();
  }
  if (arcade) {
    // An Arcade package the player has is the full game: without a licence it plays as its trial
    if (auto* license = FindConfigVar("Content", "license_mask")) {
      const auto full = toml::parse("[Content]\nlicense_mask = 1\n");
      license->LoadGameConfigValue(full.at_path("Content.license_mask").node());
      XELOGI("Game Vault: Xbox Live Arcade game, played as the full game");
    }
  }
  uint32_t id = 0;
  std::from_chars(title_id.data(), title_id.data() + title_id.size(), id, 16);
  const auto game_config_path = GetGameConfigPath(id);
  if (!game_config_path.empty() && std::filesystem::exists(game_config_path)) {
    const auto config = ParseConfig(game_config_path);
    for (auto& it : *cvar::ConfigVars) {
      auto config_var = static_cast<cvar::IConfigVar*>(it.second);
      const auto node = config.at_path(
          toml::path(config_var->category() + "." + config_var->name()));
      if (node && !LoadAliasedGameConfigValue(config_var, *node.node())) {
        config_var->LoadGameConfigValue(node.node());
      }
    }
    XELOGI("Loaded game config: {}", title_id);
  } else {
    ApplyBuiltInGameConfig(title_id);
    ApplyServerGameConfig(title_id);
  }
  ApplyGameVaultSettings(title_id);
  ApplyGameVaultLanguage();
}

}  // namespace config
