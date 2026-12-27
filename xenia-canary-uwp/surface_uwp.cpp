#include "surface_uwp.h"

#include "xenia/base/cvar.h"
#include "xenia/base/logging.h"

#include <atomic>
#include <windows.h>
#include <winrt/Windows.ApplicationModel.Core.h>
#include <winrt/Windows.ApplicationModel.h>
#include <winrt/Windows.Storage.h>
#include <winrt/Windows.Storage.Pickers.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.UI.Composition.h>
#include <winrt/Windows.UI.Core.h>
#include <winrt/Windows.UI.Input.h>
#include <winrt/windows.graphics.display.core.h>
#include <Gamingdeviceinformation.h>

DEFINE_uint32(gv_screen_max_small, 1440,
              "Game Vault: tallest picture sent to the TV on a Series S or Xbox One (the console makes it bigger on a 4K "
              "TV). 0 = as big as the TV.",
              "Display");
DEFINE_uint32(gv_screen_test, 0, "Game Vault, testing: act as if the TV had this many lines.", "Display");

// Game Vault: a start that lost the graphics before the game showed (12 in 20 days of players' logs, 2 of them on
// 1080p TVs) leaves gv_lost_start.txt with a smaller height; for a week the picture is no taller than that, so the next
// try has more graphics memory to spare: 3 tries at the same size all ended the same way.
static std::atomic<uint32_t> gv_lines_now{0};   // (the screen may only be asked on the window's own thread)
static std::wstring GvLostStartFile() {
  return std::wstring(winrt::Windows::Storage::ApplicationData::Current().LocalFolder().Path()) + L"\\gv_lost_start.txt";
}
void GvSmallerNextStart() {   // (App.cpp, before it starts the game again)
  const char* most = gv_lines_now > 1080 ? "1080" : "720";
  HANDLE f = CreateFile2(GvLostStartFile().c_str(), GENERIC_WRITE, 0, CREATE_ALWAYS, nullptr);
  if (f == INVALID_HANDLE_VALUE) return;
  DWORD wrote = 0;
  WriteFile(f, most, DWORD(strlen(most)), &wrote, nullptr);
  CloseHandle(f);
  XELOGI("Game Vault: the graphics were lost at the start; the next start draws {} lines for the TV", most);
}
static uint32_t GvLostStartMost() {   // 0 = no such start in the last 7 days
  static const uint32_t most = [] {
    uint32_t lines = 0;
    HANDLE f = CreateFile2(GvLostStartFile().c_str(), GENERIC_READ, FILE_SHARE_READ, OPEN_EXISTING, nullptr);
    if (f == INVALID_HANDLE_VALUE) return lines;
    char text[8] = {};
    DWORD got = 0;
    FILETIME then = {}, now = {};
    if (ReadFile(f, text, sizeof(text) - 1, &got, nullptr) && GetFileTime(f, nullptr, nullptr, &then)) {
      GetSystemTimeAsFileTime(&now);
      const uint64_t a = uint64_t(then.dwHighDateTime) << 32 | then.dwLowDateTime;
      const uint64_t b = uint64_t(now.dwHighDateTime) << 32 | now.dwLowDateTime;
      if (b < a + 7ull * 24 * 3600 * 10000000) lines = uint32_t(atoi(text));
    }
    CloseHandle(f);
    if (lines != 720 && lines != 1080) lines = 0;
    if (lines) XELOGI("Game Vault: a start in the last 7 days lost the graphics: {} lines for the TV", lines);
    return lines;
  }();
  return most;
}

// Game Vault: the picture the emulator draws for the TV. On a Series S with a 4K TV, 44 of 63 starts lost the graphics
// device before the first picture (players' logs, 2026-12-27): three 4K buffers and everything drawn at that size are
// too much for its 8 GB. A 360 game draws 720p, so 1440p loses nothing that can be seen.
void xe::ui::GvScreenSize(uint32_t& width_out, uint32_t& height_out) {
  width_out = 1920;
  height_out = 1080;
  GAMING_DEVICE_MODEL_INFORMATION info = {};
  GetGamingDeviceModelInformation(&info);
  if (info.vendorId != GAMING_DEVICE_VENDOR_ID_MICROSOFT) {
    return;
  }
  auto hdi = winrt::Windows::Graphics::Display::Core::HdmiDisplayInformation::
      GetForCurrentView();
  if (hdi) {
    width_out = hdi.GetCurrentDisplayMode().ResolutionWidthInRawPixels();
    height_out = hdi.GetCurrentDisplayMode().ResolutionHeightInRawPixels();
  }
  if (cvars::gv_screen_test) {
    width_out = cvars::gv_screen_test * 16 / 9;
    height_out = cvars::gv_screen_test;
  }
  const bool small = info.deviceId != GAMING_DEVICE_DEVICE_ID_XBOX_SERIES_X &&
                     info.deviceId != GAMING_DEVICE_DEVICE_ID_XBOX_SERIES_X_DEVKIT &&
                     info.deviceId != GAMING_DEVICE_DEVICE_ID_XBOX_ONE_X;
  uint32_t most = small ? cvars::gv_screen_max_small : 0;
  if (const uint32_t lost = GvLostStartMost(); lost && (!most || lost < most)) most = lost;
  if (most && height_out > most) {
    width_out = uint32_t(uint64_t(width_out) * most / height_out) & ~1u;
    height_out = most;
  }
  gv_lines_now = height_out;
}

xe::ui::UWPWindowSurface::UWPWindowSurface() { }

bool xe::ui::UWPWindowSurface::GetSizeImpl(uint32_t& width_out,
                                           uint32_t& height_out) const {
  GvScreenSize(width_out, height_out);
  return true;
}
