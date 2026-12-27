/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_UI_IMGUI_DIALOG_H_
#define XENIA_UI_IMGUI_DIALOG_H_

#include <functional>
#include <memory>

#include "xenia/base/threading.h"
#include "xenia/ui/imgui_drawer.h"
#include "xenia/ui/window_listener.h"

namespace xe {
namespace ui {

// Game Vault: letters of our menus and boxes. ImGuiDrawer already makes text
// grow with the screen; times the screen once more it was double size on 4K.
constexpr float kGvTextScale = 1.25f;

// Game Vault: the first button of a box or page is highlighted at once, not
// only after a direction is pressed (and A works on it).
void GvShowHighlight();

// Game Vault: the look of the in-game menu for a box: dark blue, round corners,
// wide buttons, a size to read from the couch. Around Begin and End.
class GvBoxStyle {
 public:
  GvBoxStyle();
  ~GvBoxStyle();
  float scale() const { return scale_; }  // 1 at 1080p

  // For ImGui::Begin or BeginPopupModal: in the middle, this wide at 1080p.
  // |middle|: how far down its middle is (0.5 = the middle of the screen).
  void Place(float width, float middle = 0.5f) const;
  // Inside: the title, then the text size for what follows.
  void Heading(const char* text) const;
  bool Button(const char* label) const;

 private:
  float scale_;
};

// Game Vault: shows the "The Game Has Stopped" box instead of the technical one (that text goes to the log only).
// Called on the UI thread; empty = no such box.
extern std::function<void()> gv_game_stopped;

class ImGuiDialog {
 public:
  virtual ~ImGuiDialog();

  // Shows a simple message box containing a text message.
  // Callers can want for the dialog to close with Wait().
  // Dialogs retain themselves and will delete themselves when closed.
  static ImGuiDialog* ShowMessageBox(ImGuiDrawer* imgui_drawer,
                                     std::string title, std::string body);

  // A fence to signal when the dialog is closed.
  void Then(xe::threading::Fence* fence);

  void Draw();
  // Closes and deletes the dialog now rather than on its next draw.
  void Destroy();

  bool IsClosing() const { return has_close_pending_; }

  // Game Vault: true while this has nothing to draw and wants no drawing. When all are quiet the drawer leaves the
  // presenter, and the game's pictures go to the screen straight from the thread that makes them (see GvUpdateQuiet).
  virtual bool GvQuiet() { return false; }

 protected:
  ImGuiDialog(ImGuiDrawer* imgui_drawer);

  ImGuiDrawer* imgui_drawer() const { return imgui_drawer_; }
  ImGuiIO& GetIO();

  uint64_t GetWindowId() const { return next_window_id_; }
  // Closes the dialog and returns to any waiters.
  void Close();

  // Returns true if B button or Back button was pressed (for closing dialogs)
  bool ShouldCloseFromGamepad() const;

  virtual void OnShow() {}
  virtual void OnClose() {}
  virtual void OnDraw(ImGuiIO& io) {}

 private:
  static std::atomic<uint64_t> next_window_id_;

  ImGuiDrawer* imgui_drawer_ = nullptr;
  bool has_close_pending_ = false;
  std::vector<xe::threading::Fence*> waiting_fences_;
};

}  // namespace ui
}  // namespace xe

#endif  // XENIA_UI_IMGUI_DIALOG_H_
