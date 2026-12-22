/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2013 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/hid/xinput/xinput_input_driver.h"

#include "third_party/fmt/include/fmt/format.h"

// Must be included before xinput.h to avoid windows.h conflicts:
#include "xenia/base/platform_win.h"

#include <xinput.h>  // NOLINT(build/include_order)

#include <chrono>

#include "xenia/base/clock.h"
#include "xenia/base/logging.h"
#include "xenia/hid/hid_flags.h"

#if XE_PLATFORM_WINRT
#include "xenia-canary-uwp/window_uwp.h"
#endif

DEFINE_bool(gv_rumble_thread, true,
            "Game Vault: rumble and the check for new controllers run on a thread of their own, not on the game's.",
            "HID");

namespace xe {
namespace hid {
namespace xinput {

XInputInputDriver::XInputInputDriver(xe::ui::Window* window,
                                     size_t window_z_order)
    : InputDriver(window, window_z_order),
      module_(nullptr),
      XInputGetCapabilities_(nullptr),
      XInputGetState_(nullptr),
      XInputGetStateEx_(nullptr),
      XInputGetKeystroke_(nullptr),
      XInputSetState_(nullptr),
      XInputEnable_(nullptr) {}

XInputInputDriver::~XInputInputDriver() {
  if (gv_helper_.joinable()) {
    {
      std::lock_guard<std::mutex> lock(gv_helper_lock_);
      gv_helper_stop_ = true;
    }
    gv_helper_wake_.notify_all();
    gv_helper_.join();
  }
  if (module_) {
    FreeLibrary((HMODULE)module_);
    module_ = nullptr;
    XInputGetCapabilities_ = nullptr;
    XInputGetState_ = nullptr;
    XInputGetStateEx_ = nullptr;
    XInputGetKeystroke_ = nullptr;
    XInputSetState_ = nullptr;
    XInputEnable_ = nullptr;
  }

#if XE_PLATFORM_WINRT
  if (window()) {
    static_cast<xe::ui::UWPWindow*>(window())->ClearXInputDriver();
  }
#endif
}

X_STATUS XInputInputDriver::Setup() {
  HMODULE module = LoadLibraryW(L"xinput1_4.dll");
  if (!module) {
    return X_STATUS_DLL_NOT_FOUND;
  }

  // Support guide button with XInput using XInputGetStateEx
  // https://source.winehq.org/git/wine.git/?a=commit;h=de3591ca9803add117fbacb8abe9b335e2e44977
  auto const XInputGetStateEx = (LPCSTR)100;

  // Required.
  auto xigc = GetProcAddress(module, "XInputGetCapabilities");
  auto xigs = GetProcAddress(module, "XInputGetState");
  auto xigsEx = GetProcAddress(module, XInputGetStateEx);
  auto xigk = GetProcAddress(module, "XInputGetKeystroke");
  auto xiss = GetProcAddress(module, "XInputSetState");

  // Not required.
  auto xie = GetProcAddress(module, "XInputEnable");

  // Only fail when we don't have the bare essentials;
  if (!xigc || !xigs || !xigk || !xiss) {
    FreeLibrary(module);
    return X_STATUS_PROCEDURE_NOT_FOUND;
  }

  module_ = module;
  XInputGetCapabilities_ = xigc;
  XInputGetState_ = xigs;
  XInputGetStateEx_ = xigsEx;
  XInputGetKeystroke_ = xigk;
  XInputSetState_ = xiss;
  XInputEnable_ = xie;
  if (cvars::gv_rumble_thread) {
    GvStartHelper();
  }

#if XE_PLATFORM_WINRT
  if (window()) {
    static_cast<xe::ui::UWPWindow*>(window())->SetXInputDriver(this);
  }
#endif

  return X_STATUS_SUCCESS;
}

constexpr uint64_t SKIP_INVALID_CONTROLLER_TIME = 1100;
static uint64_t last_invalid_time[4];

static DWORD should_skip(uint32_t user_index) {
  uint64_t time = last_invalid_time[user_index];
  if (time) {
    uint64_t deltatime = xe::Clock::QueryHostUptimeMillis() - time;

    if (deltatime < SKIP_INVALID_CONTROLLER_TIME) {
      return ERROR_DEVICE_NOT_CONNECTED;
    }
    last_invalid_time[user_index] = 0;
  }
  return 0;
}

static void set_skip(uint32_t user_index) {
  last_invalid_time[user_index] = xe::Clock::QueryHostUptimeMillis();
}

void XInputInputDriver::GvStartHelper() {
  gv_helper_ = std::thread([this] { GvHelper(); });
}

void XInputInputDriver::GvWake() {
  {
    std::lock_guard<std::mutex> lock(gv_helper_lock_);
    gv_helper_due_ = true;
  }
  gv_helper_wake_.notify_one();
}

void XInputInputDriver::GvNote(uint32_t user_index, uint32_t result) {
  GvSlot& slot = gv_slots_[user_index];
  if (result == ERROR_DEVICE_NOT_CONNECTED) {
    slot.look_at.store(xe::Clock::QueryHostUptimeMillis() + SKIP_INVALID_CONTROLLER_TIME, std::memory_order_relaxed);
    slot.sent.store(0, std::memory_order_relaxed);
    slot.connected.store(false, std::memory_order_release);
    slot.known.store(true, std::memory_order_release);
  } else if (!result) {
    slot.connected.store(true, std::memory_order_release);
    slot.known.store(true, std::memory_order_release);
  }
}

bool XInputInputDriver::GvEmptySlot(uint32_t user_index) {
  GvSlot& slot = gv_slots_[user_index];
  if (!slot.known.load(std::memory_order_acquire) || slot.connected.load(std::memory_order_acquire)) {
    return false;
  }
  if (xe::Clock::QueryHostUptimeMillis() >= slot.look_at.load(std::memory_order_relaxed) &&
      !slot.look.exchange(true, std::memory_order_acq_rel)) {
    GvWake();
  }
  return true;
}

void XInputInputDriver::GvHelper() {
  auto xiss = (decltype(&XInputSetState))XInputSetState_;
  auto xigs = (decltype(&XInputGetState))XInputGetState_;
  uint64_t sent_at[4] = {};
  std::unique_lock<std::mutex> lock(gv_helper_lock_);
  while (!gv_helper_stop_) {
    gv_helper_wake_.wait_for(lock, std::chrono::milliseconds(1000), [this] { return gv_helper_stop_ || gv_helper_due_; });
    if (gv_helper_stop_) break;
    gv_helper_due_ = false;
    lock.unlock();
    for (uint32_t i = 0; i < 4; ++i) {
      GvSlot& slot = gv_slots_[i];
      if (slot.look.load(std::memory_order_acquire)) {
        XINPUT_STATE state = {};
        GvNote(i, xigs(i, &state));
        slot.look.store(false, std::memory_order_release);
      }
      if (!slot.connected.load(std::memory_order_acquire)) continue;
      const uint32_t wanted = slot.wanted.load(std::memory_order_acquire);
      const uint64_t now = xe::Clock::QueryHostUptimeMillis();
      // Rumble that stays on is sent again each second, in case the system switched it off meanwhile.
      if (wanted == slot.sent.load(std::memory_order_relaxed) && !(wanted && now - sent_at[i] >= 1000)) continue;
      XINPUT_VIBRATION vibration;
      vibration.wLeftMotorSpeed = WORD(wanted >> 16);
      vibration.wRightMotorSpeed = WORD(wanted & 0xFFFF);
      const DWORD result = xiss(i, &vibration);
      sent_at[i] = now;
      if (result == ERROR_DEVICE_NOT_CONNECTED) {
        GvNote(i, result);
      } else {
        slot.sent.store(wanted, std::memory_order_release);
      }
    }
    lock.lock();
  }
}

X_RESULT XInputInputDriver::GetCapabilities(uint32_t user_index, uint32_t flags,
                                            X_INPUT_CAPABILITIES* out_caps) {
  if (gv_helper_.joinable() && GvEmptySlot(user_index)) {
    return ERROR_DEVICE_NOT_CONNECTED;
  }
  DWORD skipper = gv_helper_.joinable() ? 0 : should_skip(user_index);
  if (skipper) {
    return skipper;
  }
  XINPUT_CAPABILITIES native_caps;
  auto xigc = (decltype(&XInputGetCapabilities))XInputGetCapabilities_;
  DWORD result =
      xigc(user_index, flags & ~X_INPUT_DEVTYPE::XINPUT_DEVTYPE_KEYBOARD,
           &native_caps);
  if (result) {
    if (result == ERROR_DEVICE_NOT_CONNECTED) {
      set_skip(user_index);
      GvNote(user_index, result);
    }
    return result;
  }

  out_caps->type = native_caps.Type;
  out_caps->sub_type = native_caps.SubType;
  out_caps->flags = native_caps.Flags;
  out_caps->gamepad.buttons = native_caps.Gamepad.wButtons;
  out_caps->gamepad.left_trigger = native_caps.Gamepad.bLeftTrigger;
  out_caps->gamepad.right_trigger = native_caps.Gamepad.bRightTrigger;
  out_caps->gamepad.thumb_lx = native_caps.Gamepad.sThumbLX;
  out_caps->gamepad.thumb_ly = native_caps.Gamepad.sThumbLY;
  out_caps->gamepad.thumb_rx = native_caps.Gamepad.sThumbRX;
  out_caps->gamepad.thumb_ry = native_caps.Gamepad.sThumbRY;
  out_caps->vibration.left_motor_speed = native_caps.Vibration.wLeftMotorSpeed;
  out_caps->vibration.right_motor_speed =
      native_caps.Vibration.wRightMotorSpeed;

  return result;
}

X_RESULT XInputInputDriver::GetState(uint32_t user_index,
                                     X_INPUT_STATE* out_state) {
  if (gv_helper_.joinable() && GvEmptySlot(user_index)) {
    return ERROR_DEVICE_NOT_CONNECTED;
  }
  DWORD skipper = gv_helper_.joinable() ? 0 : should_skip(user_index);
  if (skipper) {
    return skipper;
  }

  // Added padding in case we are using XInputGetStateEx
  struct {
    XINPUT_STATE state;
    unsigned int dwPaddingReserved;
  } native_state;

  // If the guide button is enabled use XInputGetStateEx, otherwise use the
  // default XInputGetState.
  auto xigs = cvars::guide_button ? (decltype(&XInputGetState))XInputGetStateEx_
                                  : (decltype(&XInputGetState))XInputGetState_;

  DWORD result = xigs(user_index, &native_state.state);
  if (result) {
    if (result == ERROR_DEVICE_NOT_CONNECTED) {
      set_skip(user_index);
      GvNote(user_index, result);
    }
    return result;
  }

  GvNote(user_index, result);

  out_state->packet_number = native_state.state.dwPacketNumber;
  out_state->gamepad.buttons = native_state.state.Gamepad.wButtons;
  out_state->gamepad.left_trigger = native_state.state.Gamepad.bLeftTrigger;
  out_state->gamepad.right_trigger = native_state.state.Gamepad.bRightTrigger;
  out_state->gamepad.thumb_lx = native_state.state.Gamepad.sThumbLX;
  out_state->gamepad.thumb_ly = native_state.state.Gamepad.sThumbLY;
  out_state->gamepad.thumb_rx = native_state.state.Gamepad.sThumbRX;
  out_state->gamepad.thumb_ry = native_state.state.Gamepad.sThumbRY;

  return result;
}

X_RESULT XInputInputDriver::SetState(uint32_t user_index,
                                     X_INPUT_VIBRATION* vibration) {
  if (gv_helper_.joinable() && GvEmptySlot(user_index)) {
    return ERROR_DEVICE_NOT_CONNECTED;
  }
  DWORD skipper = gv_helper_.joinable() ? 0 : should_skip(user_index);
  if (skipper) {
    return skipper;
  }
  if (gv_helper_.joinable() && gv_slots_[user_index].known.load(std::memory_order_acquire)) {
    GvSlot& slot = gv_slots_[user_index];
    const uint32_t wanted = uint32_t(uint16_t(vibration->left_motor_speed)) << 16 | uint16_t(vibration->right_motor_speed);
    if (slot.wanted.exchange(wanted, std::memory_order_acq_rel) != wanted) {
      GvWake();
    }
    return ERROR_SUCCESS;
  }
  XINPUT_VIBRATION native_vibration;
  native_vibration.wLeftMotorSpeed = vibration->left_motor_speed;
  native_vibration.wRightMotorSpeed = vibration->right_motor_speed;
  auto xiss = (decltype(&XInputSetState))XInputSetState_;
  DWORD result = xiss(user_index, &native_vibration);
  if (result == ERROR_DEVICE_NOT_CONNECTED) {
    set_skip(user_index);
  }
  GvNote(user_index, result);
  return result;
}

X_RESULT XInputInputDriver::GetKeystroke(uint32_t user_index, uint32_t flags,
                                         X_INPUT_KEYSTROKE* out_keystroke) {
  // We may want to filter flags/user_index before sending to native.
  // flags is reserved on desktop.
  DWORD result;

  // XInputGetKeystroke on Windows has a bug where it will return
  // ERROR_SUCCESS (0) even if the device is not connected:
  // https://stackoverflow.com/questions/23669238/xinputgetkeystroke-returning-error-success-while-controller-is-unplugged
  //
  // So we first check if the device is connected via XInputGetCapabilities, so
  // we are not passing back an uninitialized X_INPUT_KEYSTROKE structure.
  // If any user (0xFF) is polled this bug does not occur but GetCapabilities
  // would fail so we need to skip it.
  const bool gv_slot = gv_helper_.joinable() && user_index < 4;
  if (gv_slot && GvEmptySlot(user_index)) {
    return ERROR_DEVICE_NOT_CONNECTED;
  }
  const bool gv_connected = gv_slot && gv_slots_[user_index].connected.load(std::memory_order_acquire);
  if (user_index != XUserIndexAny && !gv_connected) {
    XINPUT_CAPABILITIES caps;
    auto xigc = (decltype(&XInputGetCapabilities))XInputGetCapabilities_;
    result = xigc(user_index, 0, &caps);
    if (result) {
      return result;
    }
  }

  XINPUT_KEYSTROKE native_keystroke = {};
  auto xigk = (decltype(&XInputGetKeystroke))XInputGetKeystroke_;
  result = xigk(user_index, 0, &native_keystroke);
  if (result) {
    return result;
  }

  if (gv_connected && !native_keystroke.VirtualKey) {
    return ERROR_EMPTY;  // unplugged a moment ago (see above)
  }

  out_keystroke->virtual_key = native_keystroke.VirtualKey;
  out_keystroke->unicode = native_keystroke.Unicode;
  out_keystroke->flags = native_keystroke.Flags;
  out_keystroke->user_index = native_keystroke.UserIndex;
  out_keystroke->hid_code = native_keystroke.HidCode;
  // X_ERROR_EMPTY if no new keys
  // X_ERROR_DEVICE_NOT_CONNECTED if no device
  // X_ERROR_SUCCESS if key
  return result;
}

InputType XInputInputDriver::GetInputType() const {
  return InputType::Controller;
}

std::vector<InputDeviceInfo> XInputInputDriver::EnumerateDevices() {
  std::vector<InputDeviceInfo> out;
  for (uint8_t i = 0; i < 4; ++i) {
    InputDeviceInfo info{};
    info.driver_slot = i;
    info.stable_id = fmt::format("xinput{}", i);
    info.display_name = fmt::format("Controller {}", i + 1);
    info.preferred_slot = int8_t(i);
    out.push_back(std::move(info));
  }
  return out;
}

}  // namespace xinput
}  // namespace hid
}  // namespace xe
