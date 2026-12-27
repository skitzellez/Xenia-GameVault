/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/kernel/xam/ui/disc_swap_ui.h"

#include "third_party/imgui/imgui.h"
#include "xenia/base/filesystem.h"
#include "xenia/base/logging.h"
#include "xenia/kernel/xam/ui/friends_ui_util.h"

namespace xe {
namespace kernel {
namespace xam {
namespace ui {

DiscSwapUI::DiscSwapUI(xe::ui::ImGuiDrawer* imgui_drawer,
                       xe::hid::InputSystem* input_system,
                       const std::string& message,
                       const std::vector<DiscInfo>& discs, bool show_error,
                       std::string title, std::string list_prompt,
                       bool allow_browse)
    : XamGamepadDialog(imgui_drawer, input_system),
      title_(std::move(title)),
      list_prompt_(std::move(list_prompt)),
      show_error_(show_error),
      allow_browse_(allow_browse),
      discs_(discs) {
  // Parse error message if present
  if (show_error) {
    size_t error_pos = message.find("ERROR:");
    if (error_pos != std::string::npos) {
      error_message_ = message.substr(error_pos + 7);
      // Trim leading/trailing whitespace
      size_t start = error_message_.find_first_not_of(" \t\n\r");
      size_t end = error_message_.find_last_not_of(" \t\n\r");
      if (start != std::string::npos && end != std::string::npos) {
        error_message_ = error_message_.substr(start, end - start + 1);
      }
      message_ = message.substr(0, error_pos);
    } else {
      message_ = message;
    }
  } else {
    message_ = message;
  }
}

void DiscSwapUI::OnDraw(ImGuiIO& io) {
  if (!has_opened_) {
    ImGui::OpenPopup(title_.c_str());
    has_opened_ = true;
  }

  const ImVec4 error_red(1.0f, 0.45f, 0.45f, 1.0f);
  const xe::ui::GvBoxStyle box;
  box.Place(760.0f);
  if (ImGui::BeginPopupModal(title_.c_str(), nullptr,
                             ImGuiWindowFlags_AlwaysAutoResize |
                                 ImGuiWindowFlags_NoTitleBar)) {
    // Handle keyboard escape or gamepad B/Back to cancel
    if (ImGui::IsKeyPressed(ImGuiKey_Escape) || ShouldCloseFromGamepad()) {
      result_ = DiscSwapResult::kCancelled;
      ImGui::CloseCurrentPopup();
      Close();
    }

    box.Heading(title_.c_str());

    // Show error message if present
    if (show_error_ && !error_message_.empty()) {
      ImGui::PushStyleColor(ImGuiCol_Text, error_red);
      ImGui::TextWrapped("Error: %s", error_message_.c_str());
      ImGui::PopStyleColor();
      ImGui::Spacing();
      ImGui::Separator();
      ImGui::Spacing();
    }

    // Show instruction message
    if (!message_.empty()) {
      ImGui::TextWrapped("%s", message_.c_str());
      ImGui::Spacing();
    }

    // Show disc count info and list
    if (!discs_.empty()) {
      if (list_prompt_.empty()) {
        ImGui::TextWrapped("This game has %zu discs. Select which disc to load:",
                    discs_.size());
      } else {
        ImGui::TextWrapped("%s", list_prompt_.c_str());
      }
      ImGui::Spacing();

      // Disc list - top level selectables for proper gamepad navigation
      for (size_t i = 0; i < discs_.size(); i++) {
        const auto& disc = discs_[i];
        std::string label =
            disc.label.empty() ? fmt::format("Disc {}", i + 1) : disc.label;

        ImGui::PushID(static_cast<int>(i));
        const bool picked = box.Button(label.c_str());
        ImGui::PopID();
        if (picked) {
          // Single click or Enter key - select and close
          selected_path_ = disc.path;
          result_ = DiscSwapResult::kSelected;
          XELOGI("DiscSwapUI: Selected disc from saved paths: {}",
                 xe::strip_pii(xe::path_to_utf8(selected_path_)));
          ImGui::CloseCurrentPopup();
          Close();
        }

        // Update selection when focus changes (keyboard/gamepad navigation)
        if (ImGui::IsItemFocused()) {
          selected_index_ = static_cast<int>(i);
        }

        // Set initial focus to first item
        if (i == 0) {
          ImGui::SetItemDefaultFocus();
        }
      }

      ImGui::Spacing();
    }

    // Buttons
    if (allow_browse_) {
      if (box.Button(ui::Translated("Browse").c_str())) {
        result_ = DiscSwapResult::kBrowse;
        ImGui::CloseCurrentPopup();
        Close();
      }
    }

    // With nothing to choose, the dialog is only a message to acknowledge.
    const char* cancel_label =
        discs_.empty() && !allow_browse_ ? "OK" : "Cancel";

    if (box.Button(ui::Translated(cancel_label).c_str())) {
      result_ = DiscSwapResult::kCancelled;
      ImGui::CloseCurrentPopup();
      Close();
    }

    ImGui::EndPopup();
  } else {
    Close();
  }
}

}  // namespace ui
}  // namespace xam
}  // namespace kernel
}  // namespace xe
