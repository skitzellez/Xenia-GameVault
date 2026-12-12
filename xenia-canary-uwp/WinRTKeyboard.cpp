#include "WinRTKeyboard.h"

#include <winrt/Windows.UI.ViewManagement.Core.h>

namespace UWP {
std::vector<uint32_t> g_char_buffer;
std::vector<std::pair<uint32_t, bool>> g_key_buffer;
std::mutex g_buffer_mutex;

void ShowKeyboard() {
  winrt::Windows::UI::ViewManagement::Core::CoreInputView::GetForCurrentView()
      .TryShowPrimaryView();
}

// Game Vault: the text box closed (OK, B or the game's own answer): put the Xbox keyboard away too. It stayed on
// screen over the game after Disney Infinity 2.0 asked for a save name (console 2026-12-12).
void HideKeyboard() {
  try {
    winrt::Windows::UI::ViewManagement::Core::CoreInputView::GetForCurrentView()
        .TryHidePrimaryView();
  } catch (...) {
  }
}

void HandleCharacter(uint32_t keycode) {
  std::unique_lock lk(g_buffer_mutex);
  g_char_buffer.push_back(keycode);
}

void HandleKey(uint32_t virtual_key, bool is_down) {
  std::unique_lock lk(g_buffer_mutex);
  g_key_buffer.emplace_back(virtual_key, is_down);
}
}  // namespace UWP