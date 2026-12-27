/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2023 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include <cmath>

#include "xenia/base/logging.h"
#include "xenia/base/platform.h"
#include "xenia/ui/imgui_host_notification.h"
#include "xenia/ui/imgui_notification.h"

namespace xe {
namespace ui {

ImGuiHostNotification::ImGuiHostNotification(ui::ImGuiDrawer* imgui_drawer,
                                             std::string& title,
                                             std::string& description,
                                             uint8_t user_index,
                                             uint8_t position_id)
    : ImGuiNotification(imgui_drawer, NotificationType::Host, title,
                        description, user_index, position_id) {
  SetCreationTime(Clock::QueryHostUptimeMillis() + notification_initial_delay);
  SetTimeToClose(7000);  // Game Vault: long enough to read from the couch
  imgui_drawer->AddNotification(this);
}

ImGuiHostNotification::~ImGuiHostNotification() {}

const ImVec2 ImGuiHostNotification::CalculateNotificationSize(ImVec2 text_size,
                                                              float scale) {
  const ImVec2 result = ImVec2(text_size.x * scale, text_size.y * scale);

  return result;
}

void HostNotificationWindow::OnDraw(ImGuiIO& io) {
  if (IsNotificationClosingTime() || IsMarkedForDeletion()) {
    delete this;
    return;
  }

  // Adding 200ms of delay in case of notification spam.
  if (Clock::QueryHostUptimeMillis() < GetCreationTime()) {
    return;
  }

  // Game Vault: drawn like the in-game menu (dark blue, round corners, a clear
  // title), large enough to read from the couch.
  const ImVec2 screen_size = io.DisplaySize;
  const float window_scale =
      std::fminf(screen_size.x / default_drawing_resolution.x,
                 screen_size.y / default_drawing_resolution.y);
  ImFont* font = io.Fonts->Fonts[0];
  const std::string title(GetTitle());
  const std::string text(GetDescription());
  const float title_px = font->FontSize * 1.5f * window_scale;
  const float text_px = font->FontSize * 1.2f * window_scale;
  const ImVec2 title_size =
      font->CalcTextSizeA(title_px, FLT_MAX, -1.0f, title.c_str());
  const ImVec2 text_size =
      text.empty() ? ImVec2(0.0f, 0.0f)
                   : font->CalcTextSizeA(text_px, FLT_MAX, -1.0f, text.c_str());
  const ImVec2 pad(22.0f * window_scale, 15.0f * window_scale);
  const float gap = text.empty() ? 0.0f : 6.0f * window_scale;
  const ImVec2 size(std::fmaxf(title_size.x, text_size.x) + pad.x * 2.0f,
                    title_size.y + gap + text_size.y + pad.y * 2.0f);

  ImVec2 position =
      CalculateNotificationScreenPosition(screen_size, size, GetPositionId());
  if (std::isnan(position.x) || std::isnan(position.y)) {
    return;
  }
  // Long names stay on the screen.
  const float edge = 24.0f * window_scale;
  position.x = std::fmaxf(
      edge, std::fminf(position.x, screen_size.x - size.x - edge));
  position.y = std::fmaxf(
      edge, std::fminf(position.y, screen_size.y - size.y - edge));

  ImDrawList* list = ImGui::GetForegroundDrawList();
  const ImVec2 end(position.x + size.x, position.y + size.y);
  const float round = 12.0f * window_scale;
  list->AddRectFilled(position, end, IM_COL32(12, 18, 32, 245), round);
  list->AddRect(position, end, IM_COL32(60, 82, 126, 255), round, 0,
                std::fmaxf(1.0f, 1.5f * window_scale));
  list->AddText(font, title_px, ImVec2(position.x + pad.x, position.y + pad.y),
                IM_COL32(255, 255, 255, 255), title.c_str());
  if (!text.empty()) {
    list->AddText(font, text_px,
                  ImVec2(position.x + pad.x,
                         position.y + pad.y + title_size.y + gap),
                  IM_COL32(178, 192, 220, 255), text.c_str());
  }
}

}  // namespace ui
}  // namespace xe
