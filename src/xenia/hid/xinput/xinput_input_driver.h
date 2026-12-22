/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2013 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_HID_XINPUT_XINPUT_INPUT_DRIVER_H_
#define XENIA_HID_XINPUT_XINPUT_INPUT_DRIVER_H_

#include <atomic>
#include <condition_variable>
#include <mutex>
#include <thread>

#include "xenia/hid/input_driver.h"

namespace xe {
namespace hid {
namespace xinput {

class XInputInputDriver final : public InputDriver {
 public:
  explicit XInputInputDriver(xe::ui::Window* window, size_t window_z_order);
  ~XInputInputDriver() override;

  X_STATUS Setup() override;

  X_RESULT GetCapabilities(uint32_t user_index, uint32_t flags,
                           X_INPUT_CAPABILITIES* out_caps) override;
  X_RESULT GetState(uint32_t user_index, X_INPUT_STATE* out_state) override;
  X_RESULT SetState(uint32_t user_index, X_INPUT_VIBRATION* vibration) override;
  X_RESULT GetKeystroke(uint32_t user_index, uint32_t flags,
                        X_INPUT_KEYSTROKE* out_keystroke) override;
  virtual InputType GetInputType() const override;
  // Edge binds guest slots to the devices drivers list: the four XInput
  // slots, each to the same guest slot (unplugged ones read as not connected).
  std::vector<InputDeviceInfo> EnumerateDevices() override;

 private:
  void* module_;
  void* XInputGetCapabilities_;
  void* XInputGetState_;
  void* XInputGetStateEx_;
  void* XInputGetKeystroke_;
  void* XInputSetState_;
  void* XInputEnable_;

  // Game Vault: rumble and looking at empty controller slots are slow system calls on the Xbox (over 1 ms), and games
  // make them on their main thread, rumble even every frame. A thread of our own makes them, only for changes.
  void GvStartHelper();
  void GvHelper();
  void GvWake();
  void GvNote(uint32_t user_index, uint32_t result);  // what a call said about the slot
  bool GvEmptySlot(uint32_t user_index);  // true: known to be empty, the helper looks at it again
  struct GvSlot {
    std::atomic<uint32_t> wanted{0};      // rumble the game asked for: left << 16 | right
    std::atomic<uint32_t> sent{0};
    std::atomic<bool> known{false};       // the first look at a slot is made at once
    std::atomic<bool> connected{false};
    std::atomic<uint64_t> look_at{0};     // empty: when to look again (ms)
    std::atomic<bool> look{false};
  };
  GvSlot gv_slots_[4];
  std::thread gv_helper_;
  std::mutex gv_helper_lock_;
  std::condition_variable gv_helper_wake_;
  bool gv_helper_stop_ = false;
  bool gv_helper_due_ = false;
};

}  // namespace xinput
}  // namespace hid
}  // namespace xe

#endif  // XENIA_HID_XINPUT_XINPUT_INPUT_DRIVER_H_
