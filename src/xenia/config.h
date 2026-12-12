/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2020 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_CONFIG_H_
#define XENIA_CONFIG_H_

#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include "third_party/tomlplusplus/toml.hpp"

namespace xe {
class Emulator;
}  // namespace xe

toml::parse_result ParseFile(const std::filesystem::path& filename);

namespace config {
extern std::filesystem::path config_folder;
extern std::string game_config_suffix;

void SetupConfig(const std::filesystem::path& config_folder);
toml::table LoadGameConfig(uint32_t title_id);
std::filesystem::path GetBundledDataPath(const std::string& subdirectory);

// Extract title_id from a game file and load its config overrides.
// Returns the title_id if successful, 0 otherwise.
uint32_t LoadGameConfigForFile(const std::filesystem::path& game_path);
// Game Vault (Xbox app): a title's config file, else its built-in settings, at title load; then the player's
// choices from Game Vault's 360 game settings page. |arcade|: an Xbox Live Arcade package, which plays as the full
// game unless a setting says otherwise.
void LoadGameConfig(const std::string_view title_id, bool arcade = false);
// Game Vault: the "xenia-config" folder in Game Vault's shared folder, where its 360 game settings page writes
// <title id>.config.toml for a game the player changed. Empty: not used.
extern std::filesystem::path gamevault_settings_folder;
// Game Vault: Game Vault's language (vault\language.txt: en, pt, es, fr, de, it). A game whose language is left on
// Xenia's (English, no game setting) is told this one instead, so its text and achievements match Game Vault.
extern std::string gamevault_language;
// Game Vault: per-game fixes from Game Vault's server (cdn.gamevault.fyi/fixes/x360/fixes.toml): settings and the
// patches switched on for games that need them, so a fix reaches players without a new Xenia. The Xbox app sets the
// fetch hook; the file is fetched at most every 6 hours and kept as <config folder>/gvfixes.toml (used offline).
// GameVaultFix: the [games.<TITLE ID>] table, nullptr when the server has nothing for that game.
extern std::function<std::string()> gamevault_fixes_fetch;
const toml::table* GameVaultFix(std::string_view title_id);
// Every game's "patches = [names]" from the fixes file: (title ID, patch names to switch on).
std::vector<std::pair<uint32_t, std::vector<std::string>>> GameVaultFixPatches();
void SaveConfig();
void SaveGameConfig(uint32_t title_id, const toml::table& config_table);
// Resolves a possibly dotted category ("GPU.Debug") to a nested table.
toml::table* ResolveSectionTable(toml::table& root, std::string_view section);
void SaveGameConfigSetting(xe::Emulator* emulator, const char* section,
                           const char* cvar_name, const std::string& value);
void SaveGameConfigSetting(xe::Emulator* emulator, const char* section,
                           const char* cvar_name, bool value);
void SaveGameConfigSetting(xe::Emulator* emulator, const char* section,
                           const char* cvar_name, int32_t value);
void SaveGameConfigSetting(xe::Emulator* emulator, const char* section,
                           const char* cvar_name, uint32_t value);
void SaveGameConfigSetting(xe::Emulator* emulator, const char* section,
                           const char* cvar_name, double value);
void ReloadConfig();
void SetConfigSavedCallback(std::function<void()> callback);
}  // namespace config

#endif  // XENIA_CONFIG_H_
