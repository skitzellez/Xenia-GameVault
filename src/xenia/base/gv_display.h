// Copyright (c) 2026 Skitzelles - part of Game Vault, https://github.com/skitzellez/xbox-game-vault
// PolyForm Noncommercial License 1.0.0: not for sale, and this notice stays in every copy.
// Game Vault: the TV's refresh clock (from the swap chain's frame statistics), so the emulated vertical blank can
// follow it, and a wait shorter than Sleep(1) (which takes 2 ms on the Xbox).
#ifndef XENIA_BASE_GV_DISPLAY_H_
#define XENIA_BASE_GV_DISPLAY_H_

#include <atomic>
#include <cmath>
#include <cstdint>

#include "xenia/base/platform_win.h"

namespace xe {
namespace gv_display {

inline int64_t Qpc() {
  LARGE_INTEGER q;
  QueryPerformanceCounter(&q);
  return q.QuadPart;
}
inline int64_t QpcFrequency() {
  static const int64_t frequency = [] {
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    return int64_t(f.QuadPart);
  }();
  return frequency;
}

// Waits about this long; a waitable timer is good to about half a millisecond, Sleep(1) to two.
inline void WaitUs(int64_t us) {
  thread_local HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, 0x00000002 /* HIGH_RESOLUTION */,
                                                     TIMER_ALL_ACCESS);
  if (timer) {
    LARGE_INTEGER due;
    due.QuadPart = -10 * us;
    if (SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) {
      WaitForSingleObject(timer, 100);
      return;
    }
  }
  ::Sleep(DWORD((us + 999) / 1000));
}

// Written by whoever presents (one thread at a time), read by the vertical blank thread. The time of a refresh and the
// length of one in performance counter ticks; `seen` = when the last good pair came in.
inline std::atomic<int64_t> sync_time{0}, seen{0};
inline std::atomic<double> period{0.0};

// A refresh's time from the frame statistics. Only near-60 Hz displays (or a whole multiple) are followed; anything
// irregular (variable refresh, 50 Hz) never reaches `good` and the emulated clock stays on its own.
inline void OnSync(int64_t qpc_time) {
  static int64_t last = 0;
  static double estimate = 0.0;
  static int good = 0;
  if (qpc_time <= 0 || qpc_time == last) return;
  const double f = double(QpcFrequency());
  if (last) {
    const double d = double(qpc_time - last);
    if (estimate == 0.0) estimate = f / 59.94;
    const double n = std::floor(d / estimate + 0.5);
    if (n >= 1.0 && n <= 8.0 && std::abs(d - n * estimate) < 0.04 * estimate) {
      estimate += (d / n - estimate) * 0.02;
      const double hz = f / estimate;
      if (hz > 59.0 && hz < 61.0) {
        if (good < 60) ++good;
      } else {
        good = 0;
      }
    } else if (n > 8.0) {
      good = 0;
    } else if (good > 0) {
      good -= 2;
    }
  }
  last = qpc_time;
  if (good >= 30) {
    period.store(estimate, std::memory_order_relaxed);
    sync_time.store(qpc_time, std::memory_order_relaxed);
    seen.store(Qpc(), std::memory_order_release);
  }
}

}  // namespace gv_display
}  // namespace xe

#endif  // XENIA_BASE_GV_DISPLAY_H_
