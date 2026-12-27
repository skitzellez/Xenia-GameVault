/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2025 Xenia Canary. All rights reserved.                          *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_XAM_UI_CREATE_PROFILE_UI_H_
#define XENIA_KERNEL_XAM_UI_CREATE_PROFILE_UI_H_

#include "xenia/kernel/xam/xam_ui.h"

#include <future>

namespace xe {
namespace kernel {
namespace xam {
namespace ui {

// Game Vault: the Xbox keyboard, with typed letters going to the Create
// Profile box (not the game), for as long as the box is up. Let go by itself
// when the dialog that holds it goes away.
class ProfileTyping {
 public:
  ProfileTyping() = default;
  ProfileTyping(const ProfileTyping&) = delete;
  ProfileTyping& operator=(const ProfileTyping&) = delete;
  ~ProfileTyping() { Set(false); }

  void Set(bool open);
  void ShowKeyboard();

 private:
  bool open_ = false;
};

struct CreateProfileUIArgs {
  ProfileTyping typing;
  bool dialog_open = false;
  bool migration = false;
  char gamertag[16] = {};
  bool live_enabled = true;
  bool valid_gamertag = false;
  std::shared_future<std::pair<std::vector<uint8_t>, std::vector<uint8_t>>>
      downloaded_gamerpics;
  std::unique_ptr<xe::ui::ImmediateTexture> big_gamerpic_texture;
  std::optional<GamerPictureKey> gamerpic_key;
  uint64_t created_xuid = 0;  // Game Vault: set once a profile was made
};

class CreateProfileUI final : public XamDialog {
 public:
  CreateProfileUI(xe::ui::ImGuiDrawer* imgui_drawer, Emulator* emulator,
                  bool with_migration = false)
      : XamDialog(imgui_drawer), emulator_(emulator) {
    create_profile_args_.migration = with_migration;
    Initialize();
  }

  ~CreateProfileUI() = default;

  static std::optional<GamerPictureKey> GetDefaultGamerPictureKey();

 private:
  void OnDraw(ImGuiIO& io) override;

  void Initialize();

  Emulator* emulator_;
  CreateProfileUIArgs create_profile_args_ = {};
};

void ApplyNewProfileDefaults(KernelState* kernel_state, uint64_t xuid,
                             bool signed_in, CreateProfileUIArgs& args);

void CreateProfileFromArgs(Emulator* emulator, CreateProfileUIArgs& args);

bool xeDrawCreateProfile(xe::ui::ImGuiDrawer* imgui_drawer, Emulator* emulator,
                         CreateProfileUIArgs& args);

}  // namespace ui
}  // namespace xam
}  // namespace kernel
}  // namespace xe

#endif
