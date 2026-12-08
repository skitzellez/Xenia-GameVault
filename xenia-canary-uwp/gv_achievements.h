// Game Vault: 360 achievements players can see.
//  - GvAchievementsList: the running game's list for the in-game menu's Achievements page.
//  - GvAchievementsExport: the list as a file Game Vault reads (shared folder games\xenia-achievements),
//    so the game's page in Game Vault shows "12 of 50" and the list with pictures without starting the game.
#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace xe {
class Emulator;
namespace app {

struct GvAchievement {
  uint32_t id = 0;
  uint32_t image_id = 0;
  uint32_t gamerscore = 0;
  bool unlocked = false;
  bool secret = false;           // the game hides it until it unlocks
  int64_t unlocked_at = 0;       // Unix seconds, 0 when not known
  std::string name;
  std::string description;       // what it was for (shown once unlocked)
  std::string locked_description;  // what to do (shown while locked)
};

struct GvAchievementList {
  uint32_t title_id = 0;
  std::string title_name;
  std::string gamertag;
  std::vector<GvAchievement> items;
  int unlocked = 0;
  uint32_t score = 0;
  uint32_t max_score = 0;
};

// The running game's achievements for the signed-in player (player 1). Empty items: none, or no profile.
GvAchievementList GvAchievementsList(Emulator* emulator);

// The PNG picture of one achievement (from the running game), empty when it has none.
std::vector<uint8_t> GvAchievementIcon(Emulator* emulator, uint32_t image_id);

// Writes <shared games>\xenia-achievements\<TITLEID>.txt (+ pictures once in <TITLEID>\<image>.png).
// Quiet when there is no game, no profile or no shared folder.
void GvAchievementsExport(Emulator* emulator);

// For a test only (LocalState gv_ach_test.txt "unlock"): unlocks the first locked achievement of the running game.
bool GvAchievementsUnlockOneForTest(Emulator* emulator);

}  // namespace app
}  // namespace xe
