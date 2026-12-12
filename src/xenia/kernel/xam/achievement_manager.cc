/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2024 Xenia Canary. All rights reserved.                          *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/kernel/xam/achievement_manager.h"
#include "xenia/emulator.h"
#include "xenia/gpu/graphics_system.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/util/shim_utils.h"
#include "xenia/kernel/xam/achievement_backends/gpd_achievement_backend.h"
#include "xenia/kernel/xam/xdbf/gpd_info.h"
#include "xenia/ui/audio_helper.h"
#include "xenia/ui/imgui_guest_notification.h"

DEFINE_bool(show_achievement_notification, true,
            "Show achievement notification on screen.", "UI");

DEFINE_bool(achievement_notification_position_by_game, false,
            "Use game-specified notification position for achievements. "
            "When disabled, achievements always appear at center-bottom.",
            "UI");

DEFINE_string(
    default_achievements_backend, "GPD",
    "Defines which achievements backend should be used as an default. "
    "Possible options: GPD.",
    "Kernel");

DECLARE_int32(user_language);

namespace xe {
namespace kernel {
namespace xam {

std::function<void(uint64_t, uint32_t)> gv_on_achievement_unlocked;
std::string gv_achievement_popup_title;

AchievementManager::AchievementManager() {
  default_achievements_backend_ = std::make_unique<GpdAchievementBackend>();

  // Add any optional backend here.
};
void AchievementManager::EarnAchievement(const uint32_t user_index,
                                         const uint32_t title_id,
                                         const uint32_t achievement_id) const {
  const auto user = kernel_state()->xam_state()->GetUserProfile(user_index);
  if (!user) {
    return;
  }

  EarnAchievement(user->xuid(), title_id, achievement_id);
};

void AchievementManager::EarnAchievement(const uint64_t xuid,
                                         const uint32_t title_id,
                                         const uint32_t achievement_id) const {
  if (!DoesAchievementExist(achievement_id)) {
    XELOGW(
        "{}: Achievement with ID: {} for title: {:08X} doesn't exist in "
        "database!",
        __func__, achievement_id, title_id);
    return;
  }
  // Always send request to unlock in 3PP backends. It's up to them to check if
  // achievement was unlocked
  for (auto& backend : achievement_backends_) {
    backend->EarnAchievement(xuid, title_id, achievement_id);
  }

  if (default_achievements_backend_->IsAchievementUnlocked(xuid, title_id,
                                                           achievement_id)) {
    return;
  }

  default_achievements_backend_->EarnAchievement(xuid, title_id,
                                                 achievement_id);
  if (auto on_unlocked = gv_on_achievement_unlocked) {
    on_unlocked(xuid, title_id);
  }

  if (!cvars::show_achievement_notification) {
    return;
  }

  const auto achievement = default_achievements_backend_->GetAchievementInfo(
      xuid, title_id, achievement_id);

  if (!achievement) {
    // Something went really wrong!
    return;
  }
  ShowAchievementEarnedNotification(&achievement.value());
}

void AchievementManager::LoadTitleAchievements(const uint64_t xuid) const {
  default_achievements_backend_->LoadAchievementsData(xuid);
}

const std::optional<Achievement> AchievementManager::GetAchievementInfo(
    const uint64_t xuid, const uint32_t title_id,
    const uint32_t achievement_id) const {
  return default_achievements_backend_->GetAchievementInfo(xuid, title_id,
                                                           achievement_id);
}

const std::vector<Achievement> AchievementManager::GetTitleAchievements(
    const uint64_t xuid, const uint32_t title_id) const {
  return default_achievements_backend_->GetTitleAchievements(xuid, title_id);
}

const std::span<const uint8_t> AchievementManager::GetAchievementIcon(
    const uint64_t xuid, const uint32_t title_id,
    const uint32_t achievement_id) const {
  return default_achievements_backend_->GetAchievementIcon(xuid, title_id,
                                                           achievement_id);
}

const std::optional<TitleAchievementsProfileInfo>
AchievementManager::GetTitleAchievementsInfo(const uint64_t xuid,
                                             const uint32_t title_id) const {
  TitleAchievementsProfileInfo info = {};

  const auto achievements = GetTitleAchievements(xuid, title_id);

  if (achievements.empty()) {
    return std::nullopt;
  }

  info.achievements_count = static_cast<uint32_t>(achievements.size());

  for (const auto& entry : achievements) {
    if (!entry.IsUnlocked()) {
      continue;
    }

    info.unlocked_achievements_count++;
    info.gamerscore += entry.gamerscore;
  }

  return info;
}

bool AchievementManager::DoesAchievementExist(
    const uint32_t achievement_id) const {
  return kernel_state()->xam_state()->spa_info()->GetAchievement(
      achievement_id);
}

void AchievementManager::ShowAchievementEarnedNotification(
    const Achievement* achievement) const {
  // Game Vault: the name in the language the game is told now (the profile keeps the first-played one)
  std::string name = xe::to_utf8(achievement->achievement_name);
  if (auto* spa = kernel_state()->xam_state()->spa_info()) {
    if (const auto* entry = spa->GetAchievement(achievement->achievement_id)) {
      const auto lang = spa->GetExistingLanguage(static_cast<XLanguage>(
          kernel_state()->xconfig()->ReadSetting<uint32_t>(XCONFIG_USER_CATEGORY, XCONFIG_USER_LANGUAGE)));
      if (auto s = spa->GetStringTableEntry(lang, entry->label_id); !s.empty()) name = s;
    }
  }
  const std::string description =
      fmt::format("{}G - {}", achievement->gamerscore, name);

  const Emulator* emulator = kernel_state()->emulator();
  ui::WindowedAppContext& app_context =
      emulator->display_window()->app_context();
  ui::ImGuiDrawer* imgui_drawer = emulator->imgui_drawer();

  // Use game-specified position if enabled, otherwise default to center-bottom
  const uint8_t position = cvars::achievement_notification_position_by_game
                               ? kernel_state()->notification_position_
                               : 2;

  // Game Vault: the popup also says where the list is (the app sets the text, in the player's language)
  const std::string title = gv_achievement_popup_title.empty() ? std::string("Achievement unlocked")
                                                                : gv_achievement_popup_title;
  app_context.CallInUIThread([imgui_drawer, title, description, position]() {
    // Play achievement sound
    ui::AudioHelper::Instance().PlayAchievementSound();

    // Show notification
    new ui::AchievementNotificationWindow(imgui_drawer, title,
                                          description, 0, position);
  });
}

}  // namespace xam
}  // namespace kernel
}  // namespace xe
