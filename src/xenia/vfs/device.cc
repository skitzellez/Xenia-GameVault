/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2020 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/vfs/device.h"

#include <algorithm>

#include "xenia/base/clock.h"
#include "xenia/base/cvar.h"
#include "xenia/base/logging.h"

DEFINE_bool(storage_request_timing, true,
            "Make reads from the launched title's storage take as long as a "
            "console drive would. Disable to read at host speed.",
            "Storage");
// Game Vault: players' consoles spent about a minute of every hour (Fall of Cybertron and Blur five) waiting out the
// speed of a 2005 hard disk although the data was already there. A read still takes time (the races the model is there
// for need that), just a faster drive's time.
DEFINE_double(gv_drive_speed, 8.0,
              "Game Vault: with storage_request_timing, how many times faster than the Xbox 360's own drive data is copied. "
              "Finding it always takes the drive's own time. "
              "1 = as on the console.",
              "Storage");
// Game Vault: every jump cost a full seek, also one of a few hundred bytes, and one between two files read side by side.
// nail'd reads its files half a KB at a time: 14,779 reads, 4 s of real reading, 86 s of waiting for the model (12-28).
// A real drive keeps reading ahead for several files at once, so what is near the place it read last is there already.
DEFINE_int32(gv_drive_near_kb, 512,
             "Game Vault: with storage_request_timing, a small read (up to 32 KB) this near (KB) to one of the last 8 places read is found without a seek. "
             "0 = every jump is a seek.",
             "Storage");

namespace xe {
namespace vfs {

namespace {
// Game Vault: handing over what the drive's memory holds. Only for small reads: the games that need a read to take its time
// (UEFA Champions League 2006-2007, Counter-Strike: GO) need it for the big ones they load with.
constexpr double kNearMs = 0.5;
constexpr size_t kNearLargest = 32 * 1024;
// Positioning and rotational latency, unscaled since scaling reopens the races.
constexpr double kSeekMs = 6.0;
// A 360 hard disk, which is what installed content is read from.
constexpr double kBytesPerMs = 35000.0;
// Caps the backlog so a mis-modeled title runs slow rather than compounding.
// Must stay above the cost of one large request, around a second.
constexpr double kMaxQueuedAheadMs = 4000.0;
}  // namespace

void DriveTiming::Configure() { enabled_ = true; }

uint64_t DriveTiming::Reserve(const Entry* entry, uint64_t offset,
                              size_t length) {
  if (!enabled_ || !cvars::storage_request_timing) {
    return 0;
  }

  std::lock_guard<std::mutex> lock(lock_);
  bool seek = entry != head_entry_ || offset != head_offset_;
  head_entry_ = entry;
  head_offset_ = offset + length;
  double place_ms = seek ? kSeekMs : 0.0;
  if (cvars::gv_drive_near_kb > 0) {
    const uint64_t reach = uint64_t(cvars::gv_drive_near_kb) * 1024;
    Place* place = nullptr;
    Place* oldest = &places_[0];
    for (Place& p : places_) {
      if (p.entry == entry && offset + reach >= p.offset && offset <= p.offset + reach) {
        place = &p;
        break;
      }
      if (p.used < oldest->used) oldest = &p;
    }
    if (place && seek && length <= kNearLargest) {
      seek = false;
      // reading ahead for it takes one seek for every stretch this long
      place_ms = kNearMs + kSeekMs * double(length) / double(reach);
      near_++;
    }
    if (!place) place = oldest;
    *place = {entry, offset + length, ++requests_};
  } else {
    requests_++;
  }
  seeks_ += seek;
  if (requests_ % 5000 == 0) {
    XELOGI("Game Vault: the model of the console's drive: {} reads, {} seeks, {} found near the last ones", requests_, seeks_, near_);
  }
  // The seek stays as it is (see kSeekMs): 1.1.8.730 divided it too.
  const double ms = place_ms +
                    double(length) / kBytesPerMs / std::max(cvars::gv_drive_speed, 0.1);

  const double now = double(Clock::QueryHostUptimeMillis());
  // Past the cap this moves the queue backwards, deliberately dropping what an
  // in-flight request still had reserved.
  const double start =
      std::min(std::max(now, free_at_ms_), now + kMaxQueuedAheadMs);
  free_at_ms_ = start + ms;
  // Truncated, so a request done within this millisecond does not wait.
  return uint64_t(free_at_ms_);
}

Device::Device(const std::string_view mount_path) : mount_path_(mount_path) {}
Device::~Device() = default;

}  // namespace vfs
}  // namespace xe
