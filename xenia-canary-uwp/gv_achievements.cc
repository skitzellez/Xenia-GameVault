// Game Vault: 360 achievements players can see (see gv_achievements.h).
#include "gv_achievements.h"

#include <algorithm>
#include <chrono>
#include <fstream>
#include <system_error>

#include "third_party/fmt/include/fmt/format.h"
#include "UWPUtil.h"
#include "xenia/base/logging.h"
#include "xenia/base/string.h"
#include "xenia/emulator.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/xconfig.h"
#include "xenia/kernel/xam/achievement_manager.h"
#include "xenia/kernel/xam/user_profile.h"
#include "xenia/kernel/xam/xam_state.h"
#include "xenia/kernel/xam/xdbf/spa_info.h"

namespace xe {
namespace app {

namespace {

using kernel::xam::AchievementFlags;

kernel::xam::XamState* Xam(Emulator* emulator) {
  if (!emulator || !emulator->is_title_open()) return nullptr;
  auto* ks = emulator->kernel_state();
  return ks ? ks->xam_state() : nullptr;
}

std::string Clean(const std::u16string& text) {
  std::string out = xe::to_utf8(text);
  // GPD strings can end in NULs; tabs and line breaks would break the file's columns
  out.erase(std::remove(out.begin(), out.end(), '\0'), out.end());
  for (char& c : out) {
    if (c == '\t' || c == '\r' || c == '\n') c = ' ';
  }
  return out;
}

}  // namespace

GvAchievementList GvAchievementsList(Emulator* emulator) {
  GvAchievementList list;
  auto* xam = Xam(emulator);
  if (!xam) return list;
  const auto* user = xam->GetUserProfile(uint32_t(0));
  if (!user) return list;
  list.title_id = emulator->title_id();
  list.title_name = emulator->title_name();
  list.gamertag = user->name();
  const auto achievements = xam->achievement_manager()->GetTitleAchievements(user->xuid(), list.title_id);
  auto* spa = xam->spa_info();
  bool lang_known = false;
  XLanguage lang = XLanguage::kEnglish;
  if (spa && spa->title_id() == list.title_id) {
    lang = spa->GetExistingLanguage(static_cast<XLanguage>(
        emulator->kernel_state()->xconfig()->ReadSetting<uint32_t>(kernel::XCONFIG_USER_CATEGORY,
                                                                   kernel::XCONFIG_USER_LANGUAGE)));
    lang_known = true;
  }
  for (const auto& a : achievements) {
    GvAchievement g;
    g.id = a.achievement_id;
    g.image_id = a.image_id;
    g.gamerscore = a.gamerscore;
    g.unlocked = a.IsUnlocked();
    g.secret = !(a.flags & static_cast<uint32_t>(AchievementFlags::kShowUnachieved));
    if (g.unlocked && a.unlock_time.is_valid()) {
      g.unlocked_at = int64_t(std::chrono::system_clock::to_time_t(
          chrono::WinSystemClock::to_sys(a.unlock_time.to_time_point())));
    }
    g.name = Clean(a.achievement_name);
    g.description = Clean(a.unlocked_description);
    g.locked_description = Clean(a.locked_description);
    // The profile keeps the words of the language the game was first played in: take them from the game in the
    // language it is told now (Game Vault's, config.cc), when the game has it
    if (spa && lang_known) {
      if (const auto* e = spa->GetAchievement(g.id)) {
        if (auto s = spa->GetStringTableEntry(lang, e->label_id); !s.empty()) g.name = Clean(xe::to_utf16(s));
        if (auto s = spa->GetStringTableEntry(lang, e->description_id); !s.empty())
          g.description = Clean(xe::to_utf16(s));
        if (auto s = spa->GetStringTableEntry(lang, e->unachieved_id); !s.empty())
          g.locked_description = Clean(xe::to_utf16(s));
      }
    }
    list.max_score += g.gamerscore;
    if (g.unlocked) {
      ++list.unlocked;
      list.score += g.gamerscore;
    }
    list.items.push_back(std::move(g));
  }
  return list;
}

std::vector<uint8_t> GvAchievementIcon(Emulator* emulator, uint32_t image_id) {
  auto* xam = Xam(emulator);
  if (!xam || !xam->spa_info()) return {};
  // The running game's SPA has every picture (the profile keeps only the unlocked ones)
  const auto icon = xam->spa_info()->GetIcon(image_id);
  return std::vector<uint8_t>(icon.begin(), icon.end());
}

void GvAchievementsExport(Emulator* emulator) {
  const std::string shared = UWP::GetPublisherGames();
  if (shared.empty()) return;
  const GvAchievementList list = GvAchievementsList(emulator);
  if (list.items.empty() || !list.title_id) return;

  std::error_code ec;
  const auto folder = std::filesystem::u8path(shared) / "xenia-achievements";
  const std::string tid = fmt::format("{:08X}", list.title_id);
  const auto pictures = folder / tid;
  std::filesystem::create_directories(pictures, ec);
  if (ec) {
    XELOGW("Game Vault: achievements: can't make {} ({})", xe::path_to_utf8(pictures), ec.message());
    return;
  }

  // Pictures once per game (they never change); a missing one is written again
  int new_pictures = 0;
  for (const auto& a : list.items) {
    if (!a.image_id) continue;
    const auto file = pictures / fmt::format("{}.png", a.image_id);
    if (std::filesystem::exists(file, ec)) continue;
    const auto png = GvAchievementIcon(emulator, a.image_id);
    if (png.empty()) continue;
    std::ofstream out(file, std::ios::binary);
    out.write(reinterpret_cast<const char*>(png.data()), std::streamsize(png.size()));
    if (out) ++new_pictures;
  }

  // One line per field, tab separated, UTF-8:
  //   gv-achievements 1
  //   title  <TITLEID>  <name>
  //   player <gamertag>
  //   total  <unlocked> <count> <score> <max score> <written at, Unix s>
  //   a      <id> <1 unlocked/0> <gamerscore> <unlocked at, Unix s/0> <1 secret/0> <image id> <name> <description> <locked description>
  std::string text = "gv-achievements\t1\n";
  text += fmt::format("title\t{}\t{}\n", tid, list.title_name);
  text += fmt::format("player\t{}\n", list.gamertag);
  const int64_t now = int64_t(std::chrono::system_clock::to_time_t(std::chrono::system_clock::now()));
  text += fmt::format("total\t{}\t{}\t{}\t{}\t{}\n", list.unlocked, list.items.size(), list.score, list.max_score, now);
  for (const auto& a : list.items) {
    text += fmt::format("a\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\n", a.id, a.unlocked ? 1 : 0, a.gamerscore,
                        a.unlocked_at, a.secret ? 1 : 0, a.image_id, a.name, a.description, a.locked_description);
  }
  const auto file = folder / (tid + ".txt");
  const auto temp = folder / (tid + ".txt.tmp");
  {
    std::ofstream out(temp, std::ios::binary | std::ios::trunc);
    out << text;
    if (!out) {
      XELOGW("Game Vault: achievements: can't write {}", xe::path_to_utf8(temp));
      return;
    }
  }
  std::filesystem::rename(temp, file, ec);
  if (ec) {
    std::filesystem::remove(file, ec);
    std::filesystem::rename(temp, file, ec);
  }
  XELOGI("Game Vault: achievements for Game Vault: {} {} of {} ({} of {} G), {} new picture(s){}", tid, list.unlocked,
         list.items.size(), list.score, list.max_score, new_pictures, ec ? " - FILE NOT REPLACED" : "");
}

bool GvAchievementsUnlockOneForTest(Emulator* emulator) {
  auto* xam = Xam(emulator);
  if (!xam) return false;
  const GvAchievementList list = GvAchievementsList(emulator);
  for (const auto& a : list.items) {
    if (a.unlocked) continue;
    XELOGI("Game Vault: gv_ach_test.txt: unlocking achievement {} \"{}\" for the test", a.id, a.name);
    xam->achievement_manager()->EarnAchievement(uint32_t(0), list.title_id, a.id);
    return true;
  }
  return false;
}

}  // namespace app
}  // namespace xe
