/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/ui/imgui_dialog.h"

#include "third_party/imgui/imgui.h"
#include "third_party/imgui/imgui_internal.h"
#include "xenia/base/assert.h"
#include "xenia/ui/imgui_drawer.h"

namespace xe {
namespace ui {

std::atomic<uint64_t> ImGuiDialog::next_window_id_ = 0;

ImGuiDialog::ImGuiDialog(ImGuiDrawer* imgui_drawer)
    : imgui_drawer_(imgui_drawer) {
  imgui_drawer_->AddDialog(this);
  next_window_id_++;
}

ImGuiDialog::~ImGuiDialog() {
  imgui_drawer_->RemoveDialog(this);
  for (auto fence : waiting_fences_) {
    fence->Signal();
  }
}

void ImGuiDialog::Then(xe::threading::Fence* fence) {
  waiting_fences_.push_back(fence);
}

void ImGuiDialog::Close() { has_close_pending_ = true; }

ImGuiIO& ImGuiDialog::GetIO() { return imgui_drawer()->GetIO(); }

bool ImGuiDialog::ShouldCloseFromGamepad() const {
  return ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight) ||  // B button
         ImGui::IsKeyPressed(ImGuiKey_GamepadBack);         // Back button
}

void ImGuiDialog::Draw() {
  // Delete on the frame after closing, so resources owned by the dialog, such
  // as immediate textures, outlive the draw list of the last frame it drew.
  if (has_close_pending_) {
    Destroy();  // deletes this
    return;
  }

  OnDraw(GetIO());
}

void ImGuiDialog::Destroy() {
  OnClose();
  delete this;
}

GvBoxStyle::GvBoxStyle() : scale_(ImGui::GetIO().DisplaySize.y / 1080.0f) {
  ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 14.0f * scale_);
  ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, 14.0f * scale_);
  ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 10.0f * scale_);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,
                      ImVec2(28.0f * scale_, 24.0f * scale_));
  ImGui::PushStyleVar(ImGuiStyleVar_FramePadding,
                      ImVec2(14.0f * scale_, 12.0f * scale_));
  ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing,
                      ImVec2(10.0f * scale_, 10.0f * scale_));
  ImGui::PushStyleColor(ImGuiCol_WindowBg, IM_COL32(12, 18, 32, 245));
  ImGui::PushStyleColor(ImGuiCol_PopupBg, IM_COL32(12, 18, 32, 245));
  ImGui::PushStyleColor(ImGuiCol_Border, IM_COL32(60, 82, 126, 255));
  ImGui::PushStyleColor(ImGuiCol_Text, IM_COL32(236, 240, 248, 255));
  ImGui::PushStyleColor(ImGuiCol_Button, IM_COL32(32, 44, 70, 255));
  ImGui::PushStyleColor(ImGuiCol_ButtonHovered, IM_COL32(40, 110, 220, 255));
  ImGui::PushStyleColor(ImGuiCol_ButtonActive, IM_COL32(60, 140, 255, 255));
  ImGui::PushStyleColor(ImGuiCol_NavCursor, IM_COL32(120, 180, 255, 255));
  ImGui::PushStyleColor(ImGuiCol_FrameBg, IM_COL32(26, 36, 58, 255));
  ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, IM_COL32(34, 48, 78, 255));
  ImGui::PushStyleColor(ImGuiCol_FrameBgActive, IM_COL32(34, 48, 78, 255));
}

std::function<void()> gv_game_stopped;

GvBoxStyle::~GvBoxStyle() {
  ImGui::PopStyleColor(11);
  ImGui::PopStyleVar(6);
}

void GvShowHighlight() {
  ImGui::SetNavCursorVisible(true);
  ImGui::GetCurrentContext()->NavHighlightItemUnderNav = true;
}

void GvBoxStyle::Place(float width, float middle) const {
  const ImVec2 screen = ImGui::GetIO().DisplaySize;
  ImGui::SetNextWindowPos(ImVec2(screen.x * 0.5f, screen.y * middle),
                          ImGuiCond_Always, ImVec2(0.5f, 0.5f));
  ImGui::SetNextWindowSizeConstraints(ImVec2(width * scale_, 0.0f),
                                      ImVec2(width * scale_, screen.y * 0.9f));
}

void GvBoxStyle::Heading(const char* text) const {
  if (ImGui::IsWindowAppearing()) {
    GvShowHighlight();
  }
  if (text && *text) {
    ImGui::SetWindowFontScale(1.6f * kGvTextScale);
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextUnformatted(text);
    ImGui::PopTextWrapPos();
    ImGui::Spacing();
  }
  ImGui::SetWindowFontScale(1.2f * kGvTextScale);
}

bool GvBoxStyle::Button(const char* label) const {
  return ImGui::Button(label, ImVec2(-FLT_MIN, 58.0f * scale_));
}

class MessageBoxDialog final : public ImGuiDialog {
 public:
  MessageBoxDialog(ImGuiDrawer* imgui_drawer, std::string title,
                   std::string body)
      : ImGuiDialog(imgui_drawer),
        title_(std::move(title)),
        body_(std::move(body)) {}

  void OnDraw(ImGuiIO& io) override {
    if (!has_opened_) {
      ImGui::OpenPopup(title_.c_str());
      has_opened_ = true;
    }
    const GvBoxStyle box;
    box.Place(680.0f);
    if (ImGui::BeginPopupModal(title_.c_str(), nullptr,
                               ImGuiWindowFlags_AlwaysAutoResize |
                                   ImGuiWindowFlags_NoTitleBar)) {
      box.Heading(title_.c_str());
      ImGui::TextWrapped("%s", body_.c_str());
      ImGui::Spacing();
      const bool ok = box.Button("OK");
      ImGui::SetItemDefaultFocus();
      if (ok || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight)) {
        ImGui::CloseCurrentPopup();
        Close();
      }
      ImGui::EndPopup();
    } else {
      Close();
    }
  }

 private:
  bool has_opened_ = false;
  std::string title_;
  std::string body_;
};

ImGuiDialog* ImGuiDialog::ShowMessageBox(ImGuiDrawer* imgui_drawer,
                                         std::string title, std::string body) {
  return new MessageBoxDialog(imgui_drawer, std::move(title), std::move(body));
}

}  // namespace ui
}  // namespace xe
