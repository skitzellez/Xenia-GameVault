/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/base/gv_perf.h"
#include "xenia/gpu/d3d12/d3d12_command_processor.h"
#include "xenia/gpu/gv_shader_constants.h"

#include "xenia/base/gv_display.h"
#include <optional>
#include "xenia/base/spartan_trace.h"
#include <fstream>
#include <cstdlib>
#include <cstdio>
#include <algorithm>
#include <set>
#include <vector>
#include <atomic>
#include <chrono>
#include <cstring>
#include <intrin.h>
#include <map>
#include <unordered_map>
#include <mutex>
#include <string>
#include "xenia/apu/audio_system.h"
#include "xenia/base/assert.h"
#include "xenia/base/byte_order.h"
#include "xenia/base/cvar.h"
#include "xenia/base/filesystem.h"
#include "xenia/base/logging.h"
#include "xenia/base/math.h"
#include "xenia/base/profiling.h"
#include "xenia/emulator.h"
#include "xenia/gpu/d3d12/d3d12_graphics_system.h"
#include "xenia/gpu/d3d12/d3d12_shader.h"
#include "xenia/gpu/draw_util.h"
#include "xenia/gpu/gpu_flags.h"
#include "xenia/gpu/packet_disassembler.h"
#include "xenia/gpu/registers.h"
#include "xenia/gpu/xenos.h"
#include "xenia/gpu/xenos_zpd_report.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/ui/d3d12/d3d12_presenter.h"
#include "xenia/ui/d3d12/d3d12_util.h"

DEFINE_bool(gv_vertex_read_range, true,
            "Game Vault: a draw asks only for the vertex data it can read, not for the whole buffer.", "GPU");
DEFINE_bool(d3d12_bindless, true,
            "Use bindless resources where available - may improve performance, "
            "but may make debugging more complicated.",
            "D3D12");

// Game Vault: finds the draw that hangs or crashes the GPU (GTA IV lost the device on the console's AMD GPU at the
// end of its opening cutscene, 2026-10-24). Off by default; very slow while active.
DEFINE_int32(d3d12_hang_locator, 0,
             "Game Vault debugging: after this many seconds, every draw and copy is sent to the GPU and waited for on "
             "its own, and the one the GPU did not finish (or that took over 500 ms) is named in the log. 0 = off.",
             "D3D12");

// Game Vault: skips every draw that uses this vertex shader (hex ucode hash from the hang locator), to see whether the
// game goes on without it (GTA IV: VS D4DD2464AB7D672C hung the console's GPU, 2026-10-24). Empty = off.
DEFINE_string(d3d12_skip_vertex_shader, "",
              "Game Vault debugging: hex hashes (comma-separated) of vertex shaders whose draws are skipped (from the hang locator). "
              "Empty = off.",
              "D3D12");
// Game Vault: the same for pixel shaders, and a once-per-pair draw log, to find which draws break a picture
// (Naughty Bear's island ground, 2026-11-01). Both read from the per-game config, so one build serves a bisect.
DEFINE_string(gv_log_draw_vs, "",
              "Game Vault debugging: hex hashes (comma-separated) of vertex shaders whose draw state is logged "
              "(the first 4 draws of each, then every 2000th): depth range, depth test, clip planes. Empty = off.",
              "D3D12");
DEFINE_string(d3d12_skip_pixel_shader, "",
              "Game Vault debugging: hex hashes (comma-separated) of pixel shaders whose draws are skipped. "
              "Empty = off.",
              "D3D12");
DEFINE_string(gv_dump_resolve, "",
              "Game Vault debugging: \"<hex guest address>,<bytes>,<n>\": after the n-th resolve to that address, "
              "write that much guest memory there to gv_resolve_dump.bin in LocalState. Empty = off.",
              "D3D12");
DEFINE_string(gv_seq_ps, "",
              "Game Vault debugging: \"<hex pixel shader hash>,<n>\": at the n-th draw with that pixel shader, start a "
              "3000-event draw/resolve trace (gv_sequence.txt in LocalState). Empty = off.",
              "D3D12");
DEFINE_string(gv_skip_resolve_after_ps, "",
              "Game Vault debugging: hex pixel shader hash; full-screen color resolves after a draw with it in the same "
              "frame are skipped. Empty = off.",
              "D3D12");
DEFINE_uint32(gv_probe_fetch, 0, "Game Vault debugging: texture fetch slot the gv_seq_ps probe saves.", "D3D12");
DEFINE_string(gv_clear_on_ps, "", "Game Vault debugging: hex pixel shader hash; after its render targets are bound, really clear them (depth 0). Empty = off.", "D3D12");
DEFINE_bool(gv_readback_ignore_protect, false, "Game Vault debugging: read resolves back into committed guest memory even if it is not marked writable.", "D3D12");
DEFINE_bool(gv_skip_depth_only_draws, false, "Game Vault debugging: skip depth-only (EDRAM mode depth) draws.", "D3D12");
DEFINE_bool(gv_probe_memory, true, "Game Vault debugging: with the gv_seq_ps trigger, also save GPU memory probes.", "D3D12");
DEFINE_string(gv_probe_after_ps, "",
              "Game Vault debugging: \"<hex pixel shader hash>,<n>\": snapshot the bound colour target after the n-th "
              "and (n+1)-th draws with that pixel shader (probe_after_ps_<k>.bin in LocalState). Empty = off.",
              "D3D12");
DEFINE_int32(gv_probe_draw_every, 0, "Game Vault debugging: during a sequence trace, snapshot the bound color target after every N-th colour draw (0 = off).", "D3D12");
DEFINE_int32(gv_command_list_split_kb, 4096, "Game Vault: the recorded commands are submitted when they pass this many KB (of 8192) without a swap.", "D3D12");
DEFINE_int32(gv_readback_full_max_kb, 512, "Game Vault: with readback_resolve = \"full\", only copies up to this size (KB) wait for the GPU; bigger ones take the fast path. 0 = all full.", "D3D12");
DEFINE_int32(gv_readback_max_kb, 0, "Game Vault: resolves bigger than this many KB are not read back (a game that only needs small ones, for its brightness). 0 = no limit.", "D3D12");
DEFINE_int32(gv_readback_settle_frames, 0,
             "Game Vault: a screen-shaped resolve above 64 KB to the same place is read back only in its first this many "
             "frames, so screen effects redrawn every frame stop costing. Textures always arrive. 0 = always.",
             "D3D12");
DEFINE_bool(gv_readback_settle_all, false,
            "Game Vault: gv_readback_settle_frames for every size, textures and shadow maps too. A place left alone for 120 "
            "frames counts as new again. Only for games that never use such a picture on the CPU later (not FIFA 13).",
            "D3D12");
DEFINE_bool(gv_readback_resolve_at_fence, false,
            "Game Vault: with readback_resolve = fast and deferred, the data is in memory before the game is told how far "
            "the GPU got (exact, one wait), instead of some time later.",
            "D3D12");
DEFINE_int32(gv_readback_memexport_mode, 0,
             "Game Vault: with readback_memexport, 0 = wait for the GPU after each draw, 1 = never wait, the data "
             "arrives once the GPU is done, 2 = wait once, when the game is told how far the GPU got, 3 = the same, for the batch before the last.",
             "D3D12");
DEFINE_bool(gv_drop_superseded_readbacks, false, "Game Vault: drop pending deferred read-backs fully covered by a newer one (did not matter for Naughty Bear; off).", "D3D12");
DEFINE_bool(d3d12_log_draw_pairs, false,
            "Game Vault debugging: log each new vertex/pixel shader pair once, with its primitive, vertex count, "
            "depth state and render target.",
            "D3D12");

// Off on the Xbox: there each ExecuteCommandLists blocks for ~5 ms, so the
// extra submissions cost more than the latency they save (GTA IV: 24 -> 30
// fps, Game Vault 2026-10-27).
DEFINE_bool(d3d12_submit_on_primary_buffer_end, !XE_PLATFORM_WINRT,
            "Submit the command list when a PM4 primary buffer ends if it's "
            "possible to submit immediately to try to reduce frame latency. "
            "Off by default on UWP, where each submission is costly.",
            "D3D12");
UPDATE_from_bool(d3d12_submit_on_primary_buffer_end, 2026, 10, 27, 15, true);
DEFINE_bool(gv_static_texture_setup, true,
            "Game Vault: build each pixel shader for the texture signedness / gamma it is used with (up to 3 setups "
            "per shader) instead of checking it in the shader for every texture fetch. Much smaller shaders, which "
            "the Xbox driver compiles faster.",
            "D3D12");
DEFINE_bool(gv_pipeline_look_ahead, true,
            "Game Vault: when a draw has to wait for a new pipeline, read ahead in the game's queued commands and "
            "build the pipelines the coming draws need at the same time on the other processors (shorter loads and "
            "fewer stalls the first time a game shows something).",
            "D3D12");

DEFINE_bool(gv_gpu_timing, false,
            "Game Vault testing: time every draw and copy on the GPU, and log "
            "every 30 s how busy the GPU was and the shaders that took the "
            "most GPU time.",
            "D3D12");

DEFINE_bool(readback_resolve_deferred, true,
            "With readback_resolve = fast: copy each resolve's data into guest "
            "memory once the GPU has finished it, instead of reading the "
            "previous copy (and waiting for the GPU when there is none).",
            "GPU");

DECLARE_bool(gv_compact_textures);
DECLARE_bool(gv_compact_output);
DECLARE_bool(use_fuzzy_alpha_epsilon);
DECLARE_bool(clear_memory_page_state);
DECLARE_bool(readback_resolve_half_pixel_offset);

DEFINE_bool(gv_gpu_crumbs, false,
            "Game Vault testing: the GPU marks the start and end of every draw and dispatch in memory the CPU can "
            "read, and after a GPU hang the log names the one that never finished (with its shaders).",
            "GPU.Debug");
DEFINE_string(gv_log_pixel_shader, "",
              "Game Vault testing: hex hash of a pixel shader; its draws log the loop and bool constants and the "
              "scissor each time they change (up to 60 lines).",
              "GPU.Debug");
DEFINE_bool(gv_fixed16_dual_source_alpha, true,
            "Game Vault: when a 16_16 / 16_16_16_16 render target (divided by 32 on host render "
            "targets) is blended with SRC_ALPHA / ONE_MINUS_SRC_ALPHA, blend with the real alpha "
            "through dual-source blending. Off: the alpha is divided by 32 too (32 times off, "
            "scenes fade to black).",
            "GPU");

#if XE_PLATFORM_WIN32 == 1 || defined(_WIN32)
extern "C" IMAGE_DOS_HEADER __ImageBase;  // this module (also when it is not the .exe)
#endif

DEFINE_bool(gv_replay_thread, true,
            "Game Vault: a second thread gives the recorded commands to Direct3D while the GPU thread still records "
            "the frame.",
            "D3D12");

namespace xe {
namespace gpu {
namespace d3d12 {

// Game Vault: whether a render target's blending reads the pixel shader's alpha
// (SRC_ALPHA, ONE_MINUS_SRC_ALPHA, SRC_ALPHA_SATURATE in the color or alpha
// factors). For 16_16 / 16_16_16_16 on host render targets, that alpha must not
// be divided by 32 with the color (UpdateSystemConstantValues).
bool GameVaultBlendReadsSourceAlpha(reg::RB_BLENDCONTROL blend) {
  if (!cvars::gv_fixed16_dual_source_alpha) return false;
  auto reads = [](xenos::BlendFactor f) {
    return f == xenos::BlendFactor::kSrcAlpha ||
           f == xenos::BlendFactor::kOneMinusSrcAlpha;
  };
  auto sat = [](xenos::BlendFactor f) {
    return f == xenos::BlendFactor::kSrcAlphaSaturate;
  };
  // SRC_ALPHA_SATURATE has no SRC1 form: such blends stay as they were.
  if (sat(blend.color_srcblend) || sat(blend.color_destblend) ||
      sat(blend.alpha_srcblend) || sat(blend.alpha_destblend)) {
    return false;
  }
  return reads(blend.color_srcblend) || reads(blend.color_destblend) ||
         reads(blend.alpha_srcblend) || reads(blend.alpha_destblend);
}

// Generated with `xb buildshaders`.
namespace shaders {
#include "xenia/gpu/shaders/bytecode/d3d12_5_1/apply_gamma_pwl_cs.h"
#include "xenia/gpu/shaders/bytecode/d3d12_5_1/apply_gamma_pwl_fxaa_luma_cs.h"
#include "xenia/gpu/shaders/bytecode/d3d12_5_1/apply_gamma_table_cs.h"
#include "xenia/gpu/shaders/bytecode/d3d12_5_1/apply_gamma_table_fxaa_luma_cs.h"
#include "xenia/gpu/shaders/bytecode/d3d12_5_1/fxaa_cs.h"
#include "xenia/gpu/shaders/bytecode/d3d12_5_1/fxaa_extreme_cs.h"
#include "xenia/gpu/shaders/bytecode/d3d12_5_1/resolve_downscale_cs.h"

}  // namespace shaders

// Game Vault testing (gv_gpu_timing): a GPU timestamp before and after every
// draw and copy, read back once the submission is done, summed per shader pair;
// and who made the GPU thread wait for the GPU. Logged every 30 s (gv_main.cc).
namespace gv_timing {
constexpr uint32_t kSlots = 16;         // submissions in flight
constexpr uint32_t kMaxPerSlot = 32768;  // timed steps per submission
constexpr uint64_t kCopyKey = 0xC0C0C0C0C0C0C0C0ull;
// The steps of a draw before the draw itself: render target setup (moves
// between render targets, clears), texture loads, vertex data uploads, and the
// barriers right before the draw.
constexpr uint64_t kRtKey = 0xA0A0A0A0A0A0A0A0ull;
constexpr uint64_t kTexKey = 0xA1A1A1A1A1A1A1A1ull;
constexpr uint64_t kVtxKey = 0xA2A2A2A2A2A2A2A2ull;
constexpr uint64_t kBarrierKey = 0xA3A3A3A3A3A3A3A3ull;
constexpr uint64_t kXferKey = 0xA4A4A4A4A4A4A4A4ull;
inline const char* StageName(uint64_t vs) {
  switch (vs) {
    case kRtKey: return "render target setup";
    case kTexKey: return "texture loads";
    case kVtxKey: return "vertex uploads";
    case kBarrierKey: return "barriers before draws";
    case kXferKey: return "render target moves (inside setup)";
    default: return nullptr;
  }
}
// A whole submission, first command to last: everything the GPU ran for it,
// also what is not a draw or a copy (texture loads, render target moves).
constexpr uint64_t kSubmissionKey = 0x5B5B5B5B5B5B5B5Bull;
struct Key {
  uint64_t vs, ps;
  bool operator<(const Key& o) const {
    return vs != o.vs ? vs < o.vs : ps < o.ps;
  }
};
struct Slot {
  uint64_t submission = 0;
  uint32_t count = 0;
  bool pending = false;
  std::vector<Key> keys;
};
Microsoft::WRL::ComPtr<ID3D12QueryHeap> heap;
Microsoft::WRL::ComPtr<ID3D12Resource> readback;
std::vector<Slot> slots;
uint32_t current = 0;
bool failed = false;
double ns_per_tick = 0.0;
std::mutex mutex;  // the sums below (the GPU thread adds, the log thread takes)
std::map<Key, std::pair<uint64_t, uint64_t>> sums;  // ns, count
uint64_t busy_ns = 0, draw_ns = 0, copy_ns = 0, untimed = 0, submission_ns = 0;
uint32_t submission_handle = UINT32_MAX;
std::map<uintptr_t, uint64_t> wait_callers;
// Resolve read-backs, and those that had to wait for the GPU (no earlier copy
// of that picture to read yet). Counted always (cheap).
std::atomic<uint64_t> readbacks{0}, readback_waits{0};

bool Ensure(const ui::d3d12::D3D12Provider& provider) {
  if (heap) return true;
  if (failed) return false;
  failed = true;
  ID3D12Device* device = provider.GetDevice();
  D3D12_QUERY_HEAP_DESC desc = {};
  desc.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
  desc.Count = kSlots * kMaxPerSlot * 2;
  if (FAILED(device->CreateQueryHeap(&desc, IID_PPV_ARGS(&heap)))) {
    XELOGE("Game Vault GPU time: no timestamp query heap");
    return false;
  }
  D3D12_RESOURCE_DESC buffer_desc;
  ui::d3d12::util::FillBufferResourceDesc(
      buffer_desc, uint64_t(desc.Count) * sizeof(uint64_t),
      D3D12_RESOURCE_FLAG_NONE);
  if (FAILED(device->CreateCommittedResource(
          &ui::d3d12::util::kHeapPropertiesReadback, D3D12_HEAP_FLAG_NONE,
          &buffer_desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
          IID_PPV_ARGS(&readback)))) {
    XELOGE("Game Vault GPU time: no readback buffer");
    heap.Reset();
    return false;
  }
  UINT64 frequency = 0;
  if (FAILED(provider.GetDirectQueue()->GetTimestampFrequency(&frequency)) ||
      !frequency) {
    XELOGE("Game Vault GPU time: no timestamp frequency");
    heap.Reset();
    readback.Reset();
    return false;
  }
  ns_per_tick = 1e9 / double(frequency);
  slots.resize(kSlots);
  for (Slot& slot : slots) slot.keys.resize(kMaxPerSlot);
  failed = false;
  XELOGI("Game Vault GPU time: on, timestamps at {} Hz", frequency);
  return true;
}

// Returns a handle for End, or UINT32_MAX when this one is not timed.
uint32_t Begin(const ui::d3d12::D3D12Provider& provider,
               DeferredCommandList& list, Key key) {
  if (!Ensure(provider)) return UINT32_MAX;
  Slot& slot = slots[current];
  if (slot.pending || slot.count >= kMaxPerSlot) {
    ++untimed;
    return UINT32_MAX;
  }
  const uint32_t i = slot.count++;
  slot.keys[i] = key;
  const uint32_t handle = current * kMaxPerSlot + i;
  list.D3DEndQuery(heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, handle * 2);
  return handle;
}

void End(DeferredCommandList& list, uint32_t handle) {
  if (handle == UINT32_MAX) return;
  // A copy that ended the submission on the way: its slot is already sent.
  if (handle / kMaxPerSlot != current || slots[current].pending) return;
  list.D3DEndQuery(heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, handle * 2 + 1);
}

// Before the submission's command list is replayed.
void Submit(DeferredCommandList& list, uint64_t submission) {
  if (!heap) return;
  Slot& slot = slots[current];
  if (slot.pending || !slot.count) return;
  const UINT first = current * kMaxPerSlot * 2;
  list.D3DResolveQueryData(heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, first,
                           slot.count * 2, readback.Get(),
                           uint64_t(first) * sizeof(uint64_t));
  slot.pending = true;
  slot.submission = submission;
  current = (current + 1) % kSlots;
}

void Harvest(uint64_t completed_submission) {
  if (!heap) return;
  for (uint32_t s = 0; s < kSlots; ++s) {
    Slot& slot = slots[s];
    if (!slot.pending || slot.submission > completed_submission) continue;
    const size_t first = size_t(s) * kMaxPerSlot * 2;
    D3D12_RANGE range = {first * sizeof(uint64_t),
                         (first + slot.count * 2) * sizeof(uint64_t)};
    void* mapping;
    if (SUCCEEDED(readback->Map(0, &range, &mapping))) {
      const uint64_t* ts = reinterpret_cast<const uint64_t*>(mapping) + first;
      uint64_t lo = UINT64_MAX, hi = 0;
      std::lock_guard<std::mutex> lock(mutex);
      for (uint32_t i = 0; i < slot.count; ++i) {
        const uint64_t t0 = ts[i * 2], t1 = ts[i * 2 + 1];
        if (!t0 || t1 < t0) continue;  // end not written (see End)
        lo = std::min(lo, t0);
        hi = std::max(hi, t1);
        const uint64_t ns = uint64_t(double(t1 - t0) * ns_per_tick);
        if (slot.keys[i].vs == kSubmissionKey) {
          submission_ns += ns;
          continue;
        }
        auto& sum = sums[slot.keys[i]];
        sum.first += ns;
        ++sum.second;
        if (slot.keys[i].vs == kCopyKey) {
          copy_ns += ns;
        } else if (!StageName(slot.keys[i].vs)) {
          draw_ns += ns;
        }
      }
      if (hi > lo) busy_ns += uint64_t(double(hi - lo) * ns_per_tick);
      D3D12_RANGE written = {};
      readback->Unmap(0, &written);
    }
    slot.pending = false;
    slot.count = 0;
  }
}
}  // namespace gv_timing

}  // namespace d3d12
}  // namespace gpu
namespace ui {
namespace d3d12 {
extern std::atomic<uint64_t> gv_present_count, gv_present_ns, gv_ready_count, gv_ready_us;
std::string gv_smooth_status(double seconds);
}  // namespace d3d12
}  // namespace ui
namespace gpu {
namespace d3d12 {

// Render target moves (d3d12_render_target_cache.cc): updates that moved
// anything, pieces moved, and render target binding changes.
extern std::mutex gv_frame_mutex;
extern std::vector<std::string> gv_frame_lines;
extern std::atomic<int> gv_frame_state;
extern std::atomic<uint64_t> gv_rt_moves_cleared;
extern std::atomic<uint64_t> gv_rt_stencil_passes, gv_rt_stencil_passes_saved;
extern std::atomic<uint64_t> gv_rt_updates, gv_rt_moving_updates, gv_rt_moves,
    gv_rt_binds;
extern std::mutex gv_rt_kinds_mutex;
extern std::map<std::string, std::pair<uint64_t, uint64_t>> gv_rt_kinds;
uint32_t GvTimingBegin(const ui::d3d12::D3D12Provider& provider,
                       DeferredCommandList& list, uint64_t key) {
  return cvars::gv_gpu_timing ? gv_timing::Begin(provider, list, {key, 0})
                              : UINT32_MAX;
}
void GvTimingEnd(DeferredCommandList& list, uint32_t handle) {
  gv_timing::End(list, handle);
}
uint64_t GvXferKey() { return gv_timing::kXferKey; }

void GameVaultTakeGpuTiming(double secs, std::vector<std::string>* lines) {
  if (cvars::gv_gpu_timing) {
    const uint64_t updates = gv_rt_updates.exchange(0),
                   moving = gv_rt_moving_updates.exchange(0),
                   moves = gv_rt_moves.exchange(0),
                   binds = gv_rt_binds.exchange(0);
    lines->push_back(fmt::format(
        "Game Vault GPU time: render targets: {:.0f} updates/s, {:.0f} with "
        "moves ({:.0f} pieces/s), {:.0f} binding changes/s",
        updates / secs, moving / secs, moves / secs, binds / secs));
    lines->push_back(fmt::format(
        "Game Vault GPU time: moves left out: {:.0f}/s ({:.0f} tiles/s), "
        "only clears {:.0f}/s, stencil passes {:.0f}/s, left out {:.0f}/s",
        gv_moves_skipped.exchange(0) / secs,
        gv_move_tiles_skipped.exchange(0) / secs,
        gv_rt_moves_cleared.exchange(0) / secs,
        gv_rt_stencil_passes.exchange(0) / secs,
        gv_rt_stencil_passes_saved.exchange(0) / secs));
    {
      std::lock_guard<std::mutex> lock(gv_frame_mutex);
      for (const std::string& line : gv_frame_lines) {
        lines->push_back("Game Vault frame: " + line);
      }
      gv_frame_lines.clear();
      gv_frame_state = 1;
    }
    std::vector<std::pair<uint64_t, std::string>> kinds;
    {
      std::lock_guard<std::mutex> lock(gv_rt_kinds_mutex);
      for (auto& [name, v] : gv_rt_kinds) {
        kinds.emplace_back(v.first, fmt::format("{} ({:.0f} tiles each)", name,
                                                double(v.second) / v.first));
      }
      gv_rt_kinds.clear();
    }
    std::sort(kinds.rbegin(), kinds.rend());
    for (size_t i = 0; i < kinds.size() && i < 12; ++i) {
      lines->push_back(fmt::format("Game Vault GPU time: move {:.0f}/s {}",
                                   kinds[i].first / secs, kinds[i].second));
    }
  }
  {
    const uint64_t presents = ui::d3d12::gv_present_count.exchange(0);
    const uint64_t present_ns = ui::d3d12::gv_present_ns.exchange(0);
    const uint64_t ready = ui::d3d12::gv_ready_count.exchange(0), ready_us = ui::d3d12::gv_ready_us.exchange(0);
    if (presents) {
      lines->push_back(fmt::format(
          "Game Vault: screen presents {:.0f}/s, {:.2f} ms each on the CPU, a finished picture waits {:.2f} ms for it",
          presents / secs, present_ns / 1e6 / presents, ready_us / 1e3 / double(std::max<uint64_t>(ready, 1))));
    }
    if (std::string smooth = ui::d3d12::gv_smooth_status(secs); !smooth.empty()) lines->push_back(smooth);
  }
  std::lock_guard<std::mutex> lock(gv_timing::mutex);
  const auto pct = [secs](uint64_t ns) {
    return 100.0 * double(ns) / (secs * 1e9);
  };
  if (gv_timing::heap) {
    lines->push_back(fmt::format(
        "Game Vault GPU time: busy {:.0f}%, whole submissions {:.0f}%, draws "
        "{:.0f}%, copies {:.0f}%, {} not timed",
        pct(gv_timing::busy_ns), pct(gv_timing::submission_ns),
        pct(gv_timing::draw_ns), pct(gv_timing::copy_ns), gv_timing::untimed));
    std::vector<std::pair<uint64_t, gv_timing::Key>> top;
    for (auto& [key, sum] : gv_timing::sums) top.emplace_back(sum.first, key);
    std::sort(top.begin(), top.end(), [](const auto& a, const auto& b) {
      return a.first > b.first;
    });
    for (size_t i = 0; i < top.size() && i < 15; ++i) {
      const auto& sum = gv_timing::sums[top[i].second];
      if (const char* stage = gv_timing::StageName(top[i].second.vs)) {
        lines->push_back(
            fmt::format("Game Vault GPU time: {} {:5.1f}% ({:.0f}/s)", stage,
                        pct(sum.first), sum.second / secs));
      } else if (top[i].second.vs == gv_timing::kCopyKey) {
        lines->push_back(
            fmt::format("Game Vault GPU time: copies {:5.1f}% ({:.0f}/s)",
                        pct(sum.first), sum.second / secs));
      } else {
        lines->push_back(fmt::format(
            "Game Vault GPU time: VS {:016X} PS {:016X} {:5.1f}% ({:.0f} "
            "draws/s)",
            top[i].second.vs, top[i].second.ps, pct(sum.first),
            sum.second / secs));
      }
    }
  }
  const uint64_t readbacks = gv_timing::readbacks.exchange(0);
  const uint64_t readback_waits = gv_timing::readback_waits.exchange(0);
  if (readbacks) {
    lines->push_back(fmt::format(
        "Game Vault: resolve read-backs {:.0f}/s, {:.0f}/s waited for the GPU",
        readbacks / secs, readback_waits / secs));
  }
  if (const uint64_t gave_way = xe::xe_global_mutex::gv_gave_way.exchange(0)) {
    lines->push_back(fmt::format(
        "Game Vault: shared lock: {:.0f}/s let a longer waiter go first, the longest wait {} us", gave_way / secs,
        xe::xe_global_mutex::gv_longest_wait.exchange(0) * 1000000 / Clock::host_tick_frequency_platform()));
  }
  const uintptr_t base = uintptr_t(&__ImageBase);
  for (auto& [caller, n] : gv_timing::wait_callers) {
    lines->push_back(fmt::format(
        "Game Vault profile: GPU thread waits for the GPU {:.0f}/s, from "
        "xenia +{:08X}",
        n / secs, uint32_t(caller - base)));
  }
  gv_timing::sums.clear();
  gv_timing::wait_callers.clear();
  gv_timing::busy_ns = gv_timing::draw_ns = gv_timing::copy_ns = 0;
  gv_timing::submission_ns = 0;
  gv_timing::untimed = 0;
}

D3D12CommandProcessor::D3D12CommandProcessor(
    D3D12GraphicsSystem* graphics_system, kernel::KernelState* kernel_state)
    : CommandProcessor(graphics_system, kernel_state),
      deferred_command_list_(*this) {}
D3D12CommandProcessor::~D3D12CommandProcessor() = default;

void D3D12CommandProcessor::ClearCaches() {
  CommandProcessor::ClearCaches();
  cache_clear_requested_ = true;
}

void D3D12CommandProcessor::InitializeShaderStorage(
    const std::filesystem::path& cache_root, uint32_t title_id, bool blocking,
    std::function<void()> completion_callback) {
  CommandProcessor::InitializeShaderStorage(cache_root, title_id, blocking,
                                            nullptr);
  pipeline_cache_->InitializeShaderStorage(cache_root, title_id, blocking,
                                           std::move(completion_callback));
}

void D3D12CommandProcessor::RequestFrameTrace(
    const std::filesystem::path& root_path) {
  // Capture with PIX if attached.
  if (GetD3D12Provider().GetGraphicsAnalysis() != nullptr) {
    pix_capture_requested_.store(true, std::memory_order_relaxed);
    return;
  }
  CommandProcessor::RequestFrameTrace(root_path);
}

void D3D12CommandProcessor::TracePlaybackWroteMemory(uint32_t base_ptr,
                                                     uint32_t length) {
  shared_memory_->MemoryInvalidationCallback(base_ptr, length, true);
  primitive_processor_->MemoryInvalidationCallback(base_ptr, length, true);
}

void D3D12CommandProcessor::RestoreEdramSnapshot(const void* snapshot) {
  // Starting a new frame because descriptors may be needed.
  if (!BeginSubmission(true)) {
    return;
  }
  render_target_cache_->RestoreEdramSnapshot(snapshot);
}

void D3D12CommandProcessor::PollCompletedSubmission() {
  // Strict ZPD just needs the completion timeline updated and any ready query
  // resolves drained here.
  completion_timeline_->AwaitSubmissionAndUpdateCompleted(0);
  PumpQueryResolves();
}

bool D3D12CommandProcessor::PushTransitionBarrier(
    ID3D12Resource* resource, D3D12_RESOURCE_STATES old_state,
    D3D12_RESOURCE_STATES new_state, UINT subresource) {
  if (old_state == new_state) {
    return false;
  }
  D3D12_RESOURCE_BARRIER barrier;
  barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
  barrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
  barrier.Transition.pResource = resource;
  barrier.Transition.Subresource = subresource;
  barrier.Transition.StateBefore = old_state;
  barrier.Transition.StateAfter = new_state;
  barriers_.push_back(barrier);
  return true;
}

void D3D12CommandProcessor::PushAliasingBarrier(ID3D12Resource* old_resource,
                                                ID3D12Resource* new_resource) {
  D3D12_RESOURCE_BARRIER barrier;
  barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
  barrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
  barrier.Aliasing.pResourceBefore = old_resource;
  barrier.Aliasing.pResourceAfter = new_resource;
  barriers_.push_back(barrier);
}

void D3D12CommandProcessor::PushUAVBarrier(ID3D12Resource* resource) {
  D3D12_RESOURCE_BARRIER barrier;
  barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
  barrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
  barrier.UAV.pResource = resource;
  barriers_.push_back(barrier);
}

void D3D12CommandProcessor::SubmitBarriers() {
  UINT barrier_count = UINT(barriers_.size());
  if (barrier_count != 0) {
    deferred_command_list_.D3DResourceBarrier(barrier_count, barriers_.data());
    barriers_.clear();
  }
}

ID3D12RootSignature* D3D12CommandProcessor::GetRootSignature(
    const DxbcShader* vertex_shader, const DxbcShader* pixel_shader,
    bool tessellated) {
  if (bindless_resources_used_) {
    return tessellated ? root_signature_bindless_ds_
                       : root_signature_bindless_vs_;
  }

  D3D12_SHADER_VISIBILITY vertex_visibility =
      tessellated ? D3D12_SHADER_VISIBILITY_DOMAIN
                  : D3D12_SHADER_VISIBILITY_VERTEX;

  uint32_t texture_count_vertex =
      uint32_t(vertex_shader->GetTextureBindingsAfterTranslation().size());
  uint32_t sampler_count_vertex =
      uint32_t(vertex_shader->GetSamplerBindingsAfterTranslation().size());
  uint32_t texture_count_pixel =
      pixel_shader
          ? uint32_t(pixel_shader->GetTextureBindingsAfterTranslation().size())
          : 0;
  uint32_t sampler_count_pixel =
      pixel_shader
          ? uint32_t(pixel_shader->GetSamplerBindingsAfterTranslation().size())
          : 0;

  // Better put the pixel texture/sampler in the lower bits probably because it
  // changes often.
  uint32_t index = 0;
  uint32_t index_offset = 0;
  index |= texture_count_pixel << index_offset;
  index_offset += D3D12Shader::kMaxTextureBindingIndexBits;
  index |= sampler_count_pixel << index_offset;
  index_offset += D3D12Shader::kMaxSamplerBindingIndexBits;
  index |= texture_count_vertex << index_offset;
  index_offset += D3D12Shader::kMaxTextureBindingIndexBits;
  index |= sampler_count_vertex << index_offset;
  index_offset += D3D12Shader::kMaxSamplerBindingIndexBits;
  index |= uint32_t(vertex_visibility == D3D12_SHADER_VISIBILITY_DOMAIN)
           << index_offset;
  ++index_offset;
  assert_true(index_offset <= 32);

  // Try an existing root signature.
  auto it = root_signatures_bindful_.find(index);
  if (it != root_signatures_bindful_.end()) {
    return it->second;
  }

  // Create a new one.
  D3D12_ROOT_SIGNATURE_DESC desc;
  D3D12_ROOT_PARAMETER parameters[kRootParameter_Bindful_Count_Max];
  desc.NumParameters = kRootParameter_Bindful_Count_Base;
  desc.pParameters = parameters;
  desc.NumStaticSamplers = 0;
  desc.pStaticSamplers = nullptr;
  desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;

  // Base parameters.

  // Fetch constants.
  {
    auto& parameter = parameters[kRootParameter_Bindful_FetchConstants];
    parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    parameter.Descriptor.ShaderRegister =
        uint32_t(DxbcShaderTranslator::CbufferRegister::kFetchConstants);
    parameter.Descriptor.RegisterSpace = 0;
    parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
  }

  // Vertex float constants.
  {
    auto& parameter = parameters[kRootParameter_Bindful_FloatConstantsVertex];
    parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    parameter.Descriptor.ShaderRegister =
        uint32_t(DxbcShaderTranslator::CbufferRegister::kFloatConstants);
    parameter.Descriptor.RegisterSpace = 0;
    parameter.ShaderVisibility = vertex_visibility;
  }

  // Pixel float constants.
  {
    auto& parameter = parameters[kRootParameter_Bindful_FloatConstantsPixel];
    parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    parameter.Descriptor.ShaderRegister =
        uint32_t(DxbcShaderTranslator::CbufferRegister::kFloatConstants);
    parameter.Descriptor.RegisterSpace = 0;
    parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
  }

  // System constants.
  {
    auto& parameter = parameters[kRootParameter_Bindful_SystemConstants];
    parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    parameter.Descriptor.ShaderRegister =
        uint32_t(DxbcShaderTranslator::CbufferRegister::kSystemConstants);
    parameter.Descriptor.RegisterSpace = 0;
    parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
  }

  // Bool and loop constants.
  {
    auto& parameter = parameters[kRootParameter_Bindful_BoolLoopConstants];
    parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    parameter.Descriptor.ShaderRegister =
        uint32_t(DxbcShaderTranslator::CbufferRegister::kBoolLoopConstants);
    parameter.Descriptor.RegisterSpace = 0;
    parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
  }

  // Shared memory and, if ROVs are used, EDRAM and the ZPD counter.
  D3D12_DESCRIPTOR_RANGE shared_memory_and_edram_ranges[4];
  {
    auto& parameter = parameters[kRootParameter_Bindful_SharedMemoryAndEdram];
    parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    parameter.DescriptorTable.NumDescriptorRanges = 2;
    parameter.DescriptorTable.pDescriptorRanges =
        shared_memory_and_edram_ranges;
    parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    shared_memory_and_edram_ranges[0].RangeType =
        D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    shared_memory_and_edram_ranges[0].NumDescriptors = 1;
    shared_memory_and_edram_ranges[0].BaseShaderRegister =
        uint32_t(DxbcShaderTranslator::SRVMainRegister::kSharedMemory);
    shared_memory_and_edram_ranges[0].RegisterSpace =
        uint32_t(DxbcShaderTranslator::SRVSpace::kMain);
    shared_memory_and_edram_ranges[0].OffsetInDescriptorsFromTableStart = 0;
    shared_memory_and_edram_ranges[1].RangeType =
        D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    shared_memory_and_edram_ranges[1].NumDescriptors = 1;
    shared_memory_and_edram_ranges[1].BaseShaderRegister =
        UINT(DxbcShaderTranslator::UAVRegister::kSharedMemory);
    shared_memory_and_edram_ranges[1].RegisterSpace = 0;
    shared_memory_and_edram_ranges[1].OffsetInDescriptorsFromTableStart = 1;
    if (render_target_cache_->GetPath() ==
        RenderTargetCache::Path::kPixelShaderInterlock) {
      ++parameter.DescriptorTable.NumDescriptorRanges;
      shared_memory_and_edram_ranges[2].RangeType =
          D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
      shared_memory_and_edram_ranges[2].NumDescriptors = 1;
      shared_memory_and_edram_ranges[2].BaseShaderRegister =
          UINT(DxbcShaderTranslator::UAVRegister::kEdram);
      shared_memory_and_edram_ranges[2].RegisterSpace = 0;
      shared_memory_and_edram_ranges[2].OffsetInDescriptorsFromTableStart = 2;
      ++parameter.DescriptorTable.NumDescriptorRanges;
      shared_memory_and_edram_ranges[3].RangeType =
          D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
      shared_memory_and_edram_ranges[3].NumDescriptors = 1;
      shared_memory_and_edram_ranges[3].BaseShaderRegister =
          UINT(DxbcShaderTranslator::UAVRegister::kZpdRovCounter);
      shared_memory_and_edram_ranges[3].RegisterSpace = 0;
      shared_memory_and_edram_ranges[3].OffsetInDescriptorsFromTableStart = 3;
    }
  }

  // Extra parameters.

  // Pixel textures.
  D3D12_DESCRIPTOR_RANGE range_textures_pixel;
  if (texture_count_pixel > 0) {
    auto& parameter = parameters[desc.NumParameters];
    parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    parameter.DescriptorTable.NumDescriptorRanges = 1;
    parameter.DescriptorTable.pDescriptorRanges = &range_textures_pixel;
    parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    range_textures_pixel.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    range_textures_pixel.NumDescriptors = texture_count_pixel;
    range_textures_pixel.BaseShaderRegister =
        uint32_t(DxbcShaderTranslator::SRVMainRegister::kBindfulTexturesStart);
    range_textures_pixel.RegisterSpace =
        uint32_t(DxbcShaderTranslator::SRVSpace::kMain);
    range_textures_pixel.OffsetInDescriptorsFromTableStart = 0;
    ++desc.NumParameters;
  }

  // Pixel samplers.
  D3D12_DESCRIPTOR_RANGE range_samplers_pixel;
  if (sampler_count_pixel > 0) {
    auto& parameter = parameters[desc.NumParameters];
    parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    parameter.DescriptorTable.NumDescriptorRanges = 1;
    parameter.DescriptorTable.pDescriptorRanges = &range_samplers_pixel;
    parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    range_samplers_pixel.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
    range_samplers_pixel.NumDescriptors = sampler_count_pixel;
    range_samplers_pixel.BaseShaderRegister = 0;
    range_samplers_pixel.RegisterSpace = 0;
    range_samplers_pixel.OffsetInDescriptorsFromTableStart = 0;
    ++desc.NumParameters;
  }

  // Vertex textures.
  D3D12_DESCRIPTOR_RANGE range_textures_vertex;
  if (texture_count_vertex > 0) {
    auto& parameter = parameters[desc.NumParameters];
    parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    parameter.DescriptorTable.NumDescriptorRanges = 1;
    parameter.DescriptorTable.pDescriptorRanges = &range_textures_vertex;
    parameter.ShaderVisibility = vertex_visibility;
    range_textures_vertex.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    range_textures_vertex.NumDescriptors = texture_count_vertex;
    range_textures_vertex.BaseShaderRegister =
        uint32_t(DxbcShaderTranslator::SRVMainRegister::kBindfulTexturesStart);
    range_textures_vertex.RegisterSpace =
        uint32_t(DxbcShaderTranslator::SRVSpace::kMain);
    range_textures_vertex.OffsetInDescriptorsFromTableStart = 0;
    ++desc.NumParameters;
  }

  // Vertex samplers.
  D3D12_DESCRIPTOR_RANGE range_samplers_vertex;
  if (sampler_count_vertex > 0) {
    auto& parameter = parameters[desc.NumParameters];
    parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    parameter.DescriptorTable.NumDescriptorRanges = 1;
    parameter.DescriptorTable.pDescriptorRanges = &range_samplers_vertex;
    parameter.ShaderVisibility = vertex_visibility;
    range_samplers_vertex.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
    range_samplers_vertex.NumDescriptors = sampler_count_vertex;
    range_samplers_vertex.BaseShaderRegister = 0;
    range_samplers_vertex.RegisterSpace = 0;
    range_samplers_vertex.OffsetInDescriptorsFromTableStart = 0;
    ++desc.NumParameters;
  }

  ID3D12RootSignature* root_signature =
      ui::d3d12::util::CreateRootSignature(GetD3D12Provider(), desc);
  if (root_signature == nullptr) {
    XELOGE(
        "Failed to create a root signature with {} pixel textures, {} pixel "
        "samplers, {} vertex textures and {} vertex samplers",
        texture_count_pixel, sampler_count_pixel, texture_count_vertex,
        sampler_count_vertex);
    return nullptr;
  }
  root_signatures_bindful_.emplace(index, root_signature);
  return root_signature;
}
XE_NOINLINE
XE_COLD
uint32_t D3D12CommandProcessor::GetRootBindfulExtraParameterIndices(
    const DxbcShader* vertex_shader, const DxbcShader* pixel_shader,
    RootBindfulExtraParameterIndices& indices_out) {
  uint32_t index = kRootParameter_Bindful_Count_Base;
  if (pixel_shader &&
      !pixel_shader->GetTextureBindingsAfterTranslation().empty()) {
    indices_out.textures_pixel = index++;
  } else {
    indices_out.textures_pixel = RootBindfulExtraParameterIndices::kUnavailable;
  }
  if (pixel_shader &&
      !pixel_shader->GetSamplerBindingsAfterTranslation().empty()) {
    indices_out.samplers_pixel = index++;
  } else {
    indices_out.samplers_pixel = RootBindfulExtraParameterIndices::kUnavailable;
  }
  if (!vertex_shader->GetTextureBindingsAfterTranslation().empty()) {
    indices_out.textures_vertex = index++;
  } else {
    indices_out.textures_vertex =
        RootBindfulExtraParameterIndices::kUnavailable;
  }
  if (!vertex_shader->GetSamplerBindingsAfterTranslation().empty()) {
    indices_out.samplers_vertex = index++;
  } else {
    indices_out.samplers_vertex =
        RootBindfulExtraParameterIndices::kUnavailable;
  }
  return index;
}

uint64_t D3D12CommandProcessor::RequestViewBindfulDescriptors(
    uint64_t previous_heap_index, uint32_t count_for_partial_update,
    uint32_t count_for_full_update, D3D12_CPU_DESCRIPTOR_HANDLE& cpu_handle_out,
    D3D12_GPU_DESCRIPTOR_HANDLE& gpu_handle_out) {
  assert_false(bindless_resources_used_);
  assert_true(submission_open_);
  uint32_t descriptor_index;
  uint64_t current_heap_index = view_bindful_heap_pool_->Request(
      frame_current_, previous_heap_index, count_for_partial_update,
      count_for_full_update, descriptor_index);
  if (current_heap_index ==
      ui::d3d12::D3D12DescriptorHeapPool::kHeapIndexInvalid) {
    // There was an error.
    return ui::d3d12::D3D12DescriptorHeapPool::kHeapIndexInvalid;
  }
  ID3D12DescriptorHeap* heap = view_bindful_heap_pool_->GetLastRequestHeap();
  if (view_bindful_heap_current_ != heap) {
    view_bindful_heap_current_ = heap;
    deferred_command_list_.SetDescriptorHeaps(view_bindful_heap_current_,
                                              sampler_bindful_heap_current_);
  }
  const ui::d3d12::D3D12Provider& provider = GetD3D12Provider();
  cpu_handle_out = provider.OffsetViewDescriptor(
      view_bindful_heap_pool_->GetLastRequestHeapCPUStart(), descriptor_index);
  gpu_handle_out = provider.OffsetViewDescriptor(
      view_bindful_heap_pool_->GetLastRequestHeapGPUStart(), descriptor_index);
  return current_heap_index;
}

uint32_t D3D12CommandProcessor::RequestPersistentViewBindlessDescriptor() {
  assert_true(bindless_resources_used_);
  if (!view_bindless_heap_free_.empty()) {
    uint32_t descriptor_index = view_bindless_heap_free_.back();
    view_bindless_heap_free_.pop_back();
    return descriptor_index;
  }
  if (view_bindless_heap_allocated_ >= kViewBindlessHeapSize) {
    return UINT32_MAX;
  }
  return view_bindless_heap_allocated_++;
}

void D3D12CommandProcessor::ReleaseViewBindlessDescriptorImmediately(
    uint32_t descriptor_index) {
  assert_true(bindless_resources_used_);
  view_bindless_heap_free_.push_back(descriptor_index);
}

bool D3D12CommandProcessor::RequestOneUseSingleViewDescriptors(
    uint32_t count, ui::d3d12::util::DescriptorCpuGpuHandlePair* handles_out) {
  assert_true(submission_open_);
  if (!count) {
    return true;
  }
  assert_not_null(handles_out);
  const ui::d3d12::D3D12Provider& provider = GetD3D12Provider();
  if (bindless_resources_used_) {
    // Request separate bindless descriptors that will be freed when this
    // submission is completed by the GPU.
    if (count > kViewBindlessHeapSize - view_bindless_heap_allocated_ +
                    view_bindless_heap_free_.size()) {
      return false;
    }
    for (uint32_t i = 0; i < count; ++i) {
      uint32_t descriptor_index;
      if (!view_bindless_heap_free_.empty()) {
        descriptor_index = view_bindless_heap_free_.back();
        view_bindless_heap_free_.pop_back();
      } else {
        descriptor_index = view_bindless_heap_allocated_++;
      }
      view_bindless_one_use_descriptors_.emplace_back(descriptor_index,
                                                      GetCurrentSubmission());
      handles_out[i] =
          std::make_pair(provider.OffsetViewDescriptor(
                             view_bindless_heap_cpu_start_, descriptor_index),
                         provider.OffsetViewDescriptor(
                             view_bindless_heap_gpu_start_, descriptor_index));
    }
  } else {
    // Request a range within the current heap for bindful resources path.
    D3D12_CPU_DESCRIPTOR_HANDLE cpu_handle_start;
    D3D12_GPU_DESCRIPTOR_HANDLE gpu_handle_start;
    if (RequestViewBindfulDescriptors(
            ui::d3d12::D3D12DescriptorHeapPool::kHeapIndexInvalid, count, count,
            cpu_handle_start, gpu_handle_start) ==
        ui::d3d12::D3D12DescriptorHeapPool::kHeapIndexInvalid) {
      return false;
    }
    for (uint32_t i = 0; i < count; ++i) {
      handles_out[i] =
          std::make_pair(provider.OffsetViewDescriptor(cpu_handle_start, i),
                         provider.OffsetViewDescriptor(gpu_handle_start, i));
    }
  }
  return true;
}

ui::d3d12::util::DescriptorCpuGpuHandlePair
D3D12CommandProcessor::GetSystemBindlessViewHandlePair(
    SystemBindlessView view) const {
  assert_true(bindless_resources_used_);
  const ui::d3d12::D3D12Provider& provider = GetD3D12Provider();
  return std::make_pair(provider.OffsetViewDescriptor(
                            view_bindless_heap_cpu_start_, uint32_t(view)),
                        provider.OffsetViewDescriptor(
                            view_bindless_heap_gpu_start_, uint32_t(view)));
}

ui::d3d12::util::DescriptorCpuGpuHandlePair
D3D12CommandProcessor::GetEdramUintPow2BindlessSRVHandlePair(
    uint32_t element_size_bytes_pow2) const {
  SystemBindlessView view;
  switch (element_size_bytes_pow2) {
    case 2:
      view = SystemBindlessView::kEdramR32UintSRV;
      break;
    case 3:
      view = SystemBindlessView::kEdramR32G32UintSRV;
      break;
    case 4:
      view = SystemBindlessView::kEdramR32G32B32A32UintSRV;
      break;
    default:
      assert_unhandled_case(element_size_bytes_pow2);
      view = SystemBindlessView::kEdramR32UintSRV;
  }
  return GetSystemBindlessViewHandlePair(view);
}

ui::d3d12::util::DescriptorCpuGpuHandlePair
D3D12CommandProcessor::GetEdramUintPow2BindlessUAVHandlePair(
    uint32_t element_size_bytes_pow2) const {
  SystemBindlessView view;
  switch (element_size_bytes_pow2) {
    case 2:
      view = SystemBindlessView::kEdramR32UintUAV;
      break;
    case 3:
      view = SystemBindlessView::kEdramR32G32UintUAV;
      break;
    case 4:
      view = SystemBindlessView::kEdramR32G32B32A32UintUAV;
      break;
    default:
      assert_unhandled_case(element_size_bytes_pow2);
      view = SystemBindlessView::kEdramR32UintUAV;
  }
  return GetSystemBindlessViewHandlePair(view);
}

uint64_t D3D12CommandProcessor::RequestSamplerBindfulDescriptors(
    uint64_t previous_heap_index, uint32_t count_for_partial_update,
    uint32_t count_for_full_update, D3D12_CPU_DESCRIPTOR_HANDLE& cpu_handle_out,
    D3D12_GPU_DESCRIPTOR_HANDLE& gpu_handle_out) {
  assert_false(bindless_resources_used_);
  assert_true(submission_open_);
  uint32_t descriptor_index;
  uint64_t current_heap_index = sampler_bindful_heap_pool_->Request(
      frame_current_, previous_heap_index, count_for_partial_update,
      count_for_full_update, descriptor_index);
  if (current_heap_index ==
      ui::d3d12::D3D12DescriptorHeapPool::kHeapIndexInvalid) {
    // There was an error.
    return ui::d3d12::D3D12DescriptorHeapPool::kHeapIndexInvalid;
  }
  ID3D12DescriptorHeap* heap = sampler_bindful_heap_pool_->GetLastRequestHeap();
  if (sampler_bindful_heap_current_ != heap) {
    sampler_bindful_heap_current_ = heap;
    deferred_command_list_.SetDescriptorHeaps(view_bindful_heap_current_,
                                              sampler_bindful_heap_current_);
  }
  const ui::d3d12::D3D12Provider& provider = GetD3D12Provider();
  cpu_handle_out = provider.OffsetSamplerDescriptor(
      sampler_bindful_heap_pool_->GetLastRequestHeapCPUStart(),
      descriptor_index);
  gpu_handle_out = provider.OffsetSamplerDescriptor(
      sampler_bindful_heap_pool_->GetLastRequestHeapGPUStart(),
      descriptor_index);
  return current_heap_index;
}

ID3D12Resource* D3D12CommandProcessor::RequestScratchGPUBuffer(
    uint32_t size, D3D12_RESOURCE_STATES state) {
  assert_true(submission_open_);
  assert_false(scratch_buffer_used_);
  if (!submission_open_ || scratch_buffer_used_ || size == 0) {
    return nullptr;
  }

  if (size <= scratch_buffer_size_) {
    PushTransitionBarrier(scratch_buffer_, scratch_buffer_state_, state);
    scratch_buffer_state_ = state;
    scratch_buffer_used_ = true;
    return scratch_buffer_;
  }

  size = xe::align(size, kScratchBufferSizeIncrement);

  const ui::d3d12::D3D12Provider& provider = GetD3D12Provider();
  ID3D12Device* device = provider.GetDevice();
  D3D12_RESOURCE_DESC buffer_desc;
  ui::d3d12::util::FillBufferResourceDesc(
      buffer_desc, size, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  ID3D12Resource* buffer;
  if (FAILED(device->CreateCommittedResource(
          &ui::d3d12::util::kHeapPropertiesDefault,
          provider.GetHeapFlagCreateNotZeroed(), &buffer_desc, state, nullptr,
          IID_PPV_ARGS(&buffer)))) {
    XELOGE("Failed to create a {} MB scratch GPU buffer", size >> 20);
    return nullptr;
  }
  if (scratch_buffer_ != nullptr) {
    resources_for_deletion_.emplace_back(GetCurrentSubmission(),
                                         scratch_buffer_);
  }
  scratch_buffer_ = buffer;
  scratch_buffer_size_ = size;
  scratch_buffer_state_ = state;
  scratch_buffer_used_ = true;
  return scratch_buffer_;
}

void D3D12CommandProcessor::ReleaseScratchGPUBuffer(
    ID3D12Resource* buffer, D3D12_RESOURCE_STATES new_state) {
  assert_true(submission_open_);
  assert_true(scratch_buffer_used_);
  scratch_buffer_used_ = false;
  if (buffer == scratch_buffer_) {
    scratch_buffer_state_ = new_state;
  }
}

void D3D12CommandProcessor::SetExternalPipeline(ID3D12PipelineState* pipeline) {
  if (current_external_pipeline_ != pipeline) {
    current_external_pipeline_ = pipeline;
    current_guest_pipeline_ = nullptr;
    deferred_command_list_.D3DSetPipelineState(pipeline);
  }
}

void D3D12CommandProcessor::SetExternalGraphicsRootSignature(
    ID3D12RootSignature* root_signature) {
  if (current_graphics_root_signature_ != root_signature) {
    current_graphics_root_signature_ = root_signature;
    deferred_command_list_.D3DSetGraphicsRootSignature(root_signature);
  }
  // Force-invalidate because setting a non-guest root signature.
  current_graphics_root_up_to_date_ = 0;
}

void D3D12CommandProcessor::SetViewport(const D3D12_VIEWPORT& viewport) {
#if XE_ARCH_AMD64 == 1
  __m128 zero_register = _mm_setzero_ps();
  __m128 ff_viewport_low4 = _mm_loadu_ps(&ff_viewport_.TopLeftX);
  __m128 ff_viewport_high2 =
      _mm_loadl_pi(zero_register, (const __m64*)&ff_viewport_.MinDepth);

  __m128 viewport_low4 = _mm_loadu_ps(&viewport.TopLeftX);
  __m128 viewport_high2 =
      _mm_loadl_pi(zero_register, (const __m64*)&viewport.MinDepth);

  __m128 first_four_cmp = _mm_cmpeq_ps(ff_viewport_low4, viewport_low4);
  __m128 last_two_cmp = _mm_cmpeq_ps(ff_viewport_high2, viewport_high2);

  __m128 combined_condition = _mm_and_ps(first_four_cmp, last_two_cmp);

  int movmask = _mm_movemask_ps(combined_condition);

  XE_UNLIKELY_IF(ff_viewport_update_needed_ || movmask != 0b1111)
#else
  ff_viewport_update_needed_ |= ff_viewport_.TopLeftX != viewport.TopLeftX;
  ff_viewport_update_needed_ |= ff_viewport_.TopLeftY != viewport.TopLeftY;
  ff_viewport_update_needed_ |= ff_viewport_.Width != viewport.Width;
  ff_viewport_update_needed_ |= ff_viewport_.Height != viewport.Height;
  ff_viewport_update_needed_ |= ff_viewport_.MinDepth != viewport.MinDepth;
  ff_viewport_update_needed_ |= ff_viewport_.MaxDepth != viewport.MaxDepth;
  if (XE_UNLIKELY(ff_viewport_update_needed_))
#endif
  {
    ff_viewport_ = viewport;
    deferred_command_list_.RSSetViewport(ff_viewport_);
    ff_viewport_update_needed_ = false;
  }
}

void D3D12CommandProcessor::SetScissorRect(const D3D12_RECT& scissor_rect) {
#if XE_ARCH_AMD64 == 1
  // vtune suggested that this and SetViewport be vectorized, high retiring
  // figure
  __m128i scissor_m128 = _mm_loadu_si128((const __m128i*)&scissor_rect);
  __m128i ff_scissor_m128 = _mm_loadu_si128((const __m128i*)&ff_scissor_);
  __m128i comparison_result = _mm_cmpeq_epi32(scissor_m128, ff_scissor_m128);
  if (ff_scissor_update_needed_ ||
      _mm_movemask_epi8(comparison_result) != 0xFFFF)
#else
  ff_scissor_update_needed_ |= ff_scissor_.left != scissor_rect.left;
  ff_scissor_update_needed_ |= ff_scissor_.top != scissor_rect.top;
  ff_scissor_update_needed_ |= ff_scissor_.right != scissor_rect.right;
  ff_scissor_update_needed_ |= ff_scissor_.bottom != scissor_rect.bottom;

  if (ff_scissor_update_needed_)
#endif
  {
    ff_scissor_ = scissor_rect;
    deferred_command_list_.RSSetScissorRect(ff_scissor_);
    ff_scissor_update_needed_ = false;
  }
}

void D3D12CommandProcessor::SetStencilReference(uint32_t stencil_ref) {
  ff_stencil_ref_update_needed_ |= ff_stencil_ref_ != stencil_ref;
  if (ff_stencil_ref_update_needed_) {
    ff_stencil_ref_ = stencil_ref;
    deferred_command_list_.D3DOMSetStencilRef(stencil_ref);
    ff_stencil_ref_update_needed_ = false;
  }
}

void D3D12CommandProcessor::SetPrimitiveTopology(
    D3D12_PRIMITIVE_TOPOLOGY primitive_topology) {
  if (primitive_topology_ != primitive_topology) {
    primitive_topology_ = primitive_topology;
    deferred_command_list_.D3DIASetPrimitiveTopology(primitive_topology);
  }
}

std::string D3D12CommandProcessor::GetWindowTitleText() const {
  std::ostringstream title;
  title << "Direct3D 12";
  if (render_target_cache_) {
    // Rasterizer-ordered views are a feature very rarely used as of 2020 and
    // that faces adoption complications (outside of Direct3D - on Vulkan - at
    // least), but crucial to Xenia - raise awareness of its usage.
    // https://github.com/KhronosGroup/Vulkan-Ecosystem/issues/27#issuecomment-455712319
    // "In Xenia's title bar "D3D12 ROV" can be seen, which was a surprise, as I
    //  wasn't aware that Xenia D3D12 backend was using Raster Order Views
    //  feature" - oscarbg in that issue.
    switch (render_target_cache_->GetPath()) {
      case RenderTargetCache::Path::kHostRenderTargets:
        title << " - RTV/DSV";
        break;
      case RenderTargetCache::Path::kPixelShaderInterlock:
        title << " - ROV";
        break;
      default:
        break;
    }
    uint32_t draw_resolution_scale_x =
        texture_cache_ ? texture_cache_->draw_resolution_scale_x() : 1;
    uint32_t draw_resolution_scale_y =
        texture_cache_ ? texture_cache_->draw_resolution_scale_y() : 1;
    if (draw_resolution_scale_x > 1 || draw_resolution_scale_y > 1) {
      title << ' ' << draw_resolution_scale_x << 'x' << draw_resolution_scale_y;
    }
  }
  auto* audio_system = kernel_state_->emulator()->audio_system();
  if (audio_system) {
    title << " - " << audio_system->name();
  }
  return title.str();
}

bool D3D12CommandProcessor::SetupContext() {
  // Game Vault 1.1.8.518: how long each graphics setup step takes (start-up black screen).
  auto gv_setup_last = std::chrono::steady_clock::now();
  XELOGI("Game Vault: graphics setup began {} ms after Xenia started",
         std::chrono::duration_cast<std::chrono::milliseconds>(gv_setup_last - gv_perf::process_start).count());
  auto gv_setup_mark = [&gv_setup_last](const char* step) {
    const auto now = std::chrono::steady_clock::now();
    XELOGI("Game Vault: graphics setup: {} took {} ms", step,
           std::chrono::duration_cast<std::chrono::milliseconds>(now - gv_setup_last).count());
    gv_setup_last = now;
  };
  if (!CommandProcessor::SetupContext()) {
    XELOGE("Failed to initialize base command processor context");
    return false;
  }

  const ui::d3d12::D3D12Provider& provider = GetD3D12Provider();
  ID3D12Device* device = provider.GetDevice();
  ID3D12CommandQueue* direct_queue = provider.GetDirectQueue();

  completion_timeline_ = ui::d3d12::D3D12GPUCompletionTimeline::Create(device);
  queue_operations_since_submission_completion_timeline_ =
      ui::d3d12::D3D12GPUCompletionTimeline::Create(device);
  if (!completion_timeline_ ||
      !queue_operations_since_submission_completion_timeline_) {
    return false;
  }

  // Create the command list and one allocator because it's needed for a command
  // list.
  ID3D12CommandAllocator* command_allocator;
  if (FAILED(device->CreateCommandAllocator(
          D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&command_allocator)))) {
    XELOGE("Failed to create a command allocator");
    return false;
  }
  command_allocator_writable_first_ = new CommandAllocator;
  command_allocator_writable_first_->command_allocator = command_allocator;
  command_allocator_writable_first_->last_usage_submission = 0;
  command_allocator_writable_first_->next = nullptr;
  command_allocator_writable_last_ = command_allocator_writable_first_;
  if (FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                       command_allocator, nullptr,
                                       IID_PPV_ARGS(&command_list_)))) {
    XELOGE("Failed to create the graphics command list");
    return false;
  }
  // Initially in open state, wait until a deferred command list submission.
  command_list_->Close();
  command_list_->QueryInterface(IID_PPV_ARGS(&command_list_1_));
  command_list_->QueryInterface(IID_PPV_ARGS(&command_list_2_));

  bindless_resources_used_ =
      cvars::d3d12_bindless &&
      provider.GetResourceBindingTier() >= D3D12_RESOURCE_BINDING_TIER_2;

  // Get the draw resolution scale for the render target cache and the texture
  // cache.
  uint32_t draw_resolution_scale_x, draw_resolution_scale_y;
  bool draw_resolution_scale_not_clamped =
      TextureCache::GetConfigDrawResolutionScale(draw_resolution_scale_x,
                                                 draw_resolution_scale_y);

  // Without tiled resources, the texture cache commits scaled resolve memory
  // per resolved range, so only the virtual address space limits the scale.
  if (!TextureCache::ClampDrawResolutionScaleToMaxSupported(
          draw_resolution_scale_x, draw_resolution_scale_y, true,
          provider.GetVirtualAddressBitsPerResource())) {
    draw_resolution_scale_not_clamped = false;
  }
  if (!draw_resolution_scale_not_clamped) {
    XELOGW(
        "The requested draw resolution scale is not supported by the device or "
        "the emulator, reducing to {}x{}",
        draw_resolution_scale_x, draw_resolution_scale_y);
  }
  // Game Vault: the scale the game really draws at, also after a restart (in-game menu, 11-02)
  XELOGI("Game Vault: graphics drawing at {}x{} resolution scale", draw_resolution_scale_x,
         draw_resolution_scale_y);

  if (cvars::gv_gpu_crumbs && !gv_crumbs.address) {
    // a read-back buffer stays readable by the CPU after the device is lost; kept for the whole run
    static ID3D12Resource* gv_crumb_buffer = nullptr;
    D3D12_HEAP_PROPERTIES heap = {};
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC desc;
    ui::d3d12::util::FillBufferResourceDesc(desc, 256, D3D12_RESOURCE_FLAG_NONE);
    void* mapped = nullptr;
    if (SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                                                  D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                  IID_PPV_ARGS(&gv_crumb_buffer))) &&
        SUCCEEDED(gv_crumb_buffer->Map(0, nullptr, &mapped))) {
      std::memset(mapped, 0, 256);
      gv_crumbs.cpu = static_cast<const volatile uint32_t*>(mapped);
      gv_crumbs.address = gv_crumb_buffer->GetGPUVirtualAddress();
      ui::d3d12::gv_device_lost_hook = [](const char* why) { GvCrumbsDump(why); };
      XELOGI("Game Vault: GPU crumbs on");
    } else {
      XELOGW("Game Vault: GPU crumbs could not be set up");
    }
  }

  shared_memory_ =
      std::make_unique<D3D12SharedMemory>(*this, *memory_, trace_writer_);
  gv_setup_mark("base + device objects");
  if (!shared_memory_->Initialize()) {
    XELOGE("Failed to initialize shared memory");
    return false;
  }
  gv_setup_mark("shared memory");

  // Initialize the render target cache before configuring binding - need to
  // know if using rasterizer-ordered views for the bindless root signature.
  render_target_cache_ = std::make_unique<D3D12RenderTargetCache>(
      *register_file_, *memory_, trace_writer_, draw_resolution_scale_x,
      draw_resolution_scale_y, *this, bindless_resources_used_);
  if (!render_target_cache_->Initialize()) {
    XELOGE("Failed to initialize the render target cache");
    return false;
  }
  gv_setup_mark("render target cache");

  // Initialize resource binding.
  constant_buffer_pool_ = std::make_unique<ui::d3d12::D3D12UploadBufferPool>(
      provider,
      std::max(ui::d3d12::D3D12UploadBufferPool::kDefaultPageSize,
               sizeof(float) * 4 * D3D12_REQ_CONSTANT_BUFFER_ELEMENT_COUNT));
  if (bindless_resources_used_) {
    D3D12_DESCRIPTOR_HEAP_DESC view_bindless_heap_desc;
    view_bindless_heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    view_bindless_heap_desc.NumDescriptors = kViewBindlessHeapSize;
    view_bindless_heap_desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    view_bindless_heap_desc.NodeMask = 0;
    if (FAILED(device->CreateDescriptorHeap(
            &view_bindless_heap_desc, IID_PPV_ARGS(&view_bindless_heap_)))) {
      XELOGE("Failed to create the bindless CBV/SRV/UAV descriptor heap");
      return false;
    }
    view_bindless_heap_cpu_start_ =
        view_bindless_heap_->GetCPUDescriptorHandleForHeapStart();
    view_bindless_heap_gpu_start_ =
        view_bindless_heap_->GetGPUDescriptorHandleForHeapStart();
    view_bindless_heap_allocated_ = uint32_t(SystemBindlessView::kCount);

    D3D12_DESCRIPTOR_HEAP_DESC sampler_bindless_heap_desc;
    sampler_bindless_heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
    sampler_bindless_heap_desc.NumDescriptors = kSamplerHeapSize;
    sampler_bindless_heap_desc.Flags =
        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    sampler_bindless_heap_desc.NodeMask = 0;
    if (FAILED(device->CreateDescriptorHeap(
            &sampler_bindless_heap_desc,
            IID_PPV_ARGS(&sampler_bindless_heap_current_)))) {
      XELOGE("Failed to create the bindless sampler descriptor heap");
      return false;
    }
    sampler_bindless_heap_cpu_start_ =
        sampler_bindless_heap_current_->GetCPUDescriptorHandleForHeapStart();
    sampler_bindless_heap_gpu_start_ =
        sampler_bindless_heap_current_->GetGPUDescriptorHandleForHeapStart();
    sampler_bindless_heap_allocated_ = 0;
  } else {
    view_bindful_heap_pool_ =
        std::make_unique<ui::d3d12::D3D12DescriptorHeapPool>(
            device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
            kViewBindfulHeapSize);
    sampler_bindful_heap_pool_ =
        std::make_unique<ui::d3d12::D3D12DescriptorHeapPool>(
            device, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, kSamplerHeapSize);
  }

  if (bindless_resources_used_) {
    // Global bindless resource root signatures.
    // No CBV or UAV descriptor ranges with any descriptors to be allocated
    // dynamically (via RequestPersistentViewBindlessDescriptor or
    // RequestOneUseSingleViewDescriptors) should be here, because they would
    // overlap the unbounded SRV range, which is not allowed on Nvidia Fermi!
    D3D12_ROOT_SIGNATURE_DESC root_signature_bindless_desc;
    D3D12_ROOT_PARAMETER
    root_parameters_bindless[kRootParameter_Bindless_Count];
    root_signature_bindless_desc.NumParameters = kRootParameter_Bindless_Count;
    root_signature_bindless_desc.pParameters = root_parameters_bindless;
    root_signature_bindless_desc.NumStaticSamplers = 0;
    root_signature_bindless_desc.pStaticSamplers = nullptr;
    root_signature_bindless_desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;
    // Fetch constants.
    {
      auto& parameter =
          root_parameters_bindless[kRootParameter_Bindless_FetchConstants];
      parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
      parameter.Descriptor.ShaderRegister =
          uint32_t(DxbcShaderTranslator::CbufferRegister::kFetchConstants);
      parameter.Descriptor.RegisterSpace = 0;
      parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    }
    // Vertex float constants.
    {
      auto& parameter = root_parameters_bindless
          [kRootParameter_Bindless_FloatConstantsVertex];
      parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
      parameter.Descriptor.ShaderRegister =
          uint32_t(DxbcShaderTranslator::CbufferRegister::kFloatConstants);
      parameter.Descriptor.RegisterSpace = 0;
      parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
    }
    // Pixel float constants.
    {
      auto& parameter =
          root_parameters_bindless[kRootParameter_Bindless_FloatConstantsPixel];
      parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
      parameter.Descriptor.ShaderRegister =
          uint32_t(DxbcShaderTranslator::CbufferRegister::kFloatConstants);
      parameter.Descriptor.RegisterSpace = 0;
      parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    }
    // Pixel shader descriptor indices.
    {
      auto& parameter = root_parameters_bindless
          [kRootParameter_Bindless_DescriptorIndicesPixel];
      parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
      parameter.Descriptor.ShaderRegister =
          uint32_t(DxbcShaderTranslator::CbufferRegister::kDescriptorIndices);
      parameter.Descriptor.RegisterSpace = 0;
      parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    }
    // Vertex shader descriptor indices.
    {
      auto& parameter = root_parameters_bindless
          [kRootParameter_Bindless_DescriptorIndicesVertex];
      parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
      parameter.Descriptor.ShaderRegister =
          uint32_t(DxbcShaderTranslator::CbufferRegister::kDescriptorIndices);
      parameter.Descriptor.RegisterSpace = 0;
      parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
    }
    // System constants.
    {
      auto& parameter =
          root_parameters_bindless[kRootParameter_Bindless_SystemConstants];
      parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
      parameter.Descriptor.ShaderRegister =
          uint32_t(DxbcShaderTranslator::CbufferRegister::kSystemConstants);
      parameter.Descriptor.RegisterSpace = 0;
      parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    }
    // Bool and loop constants.
    {
      auto& parameter =
          root_parameters_bindless[kRootParameter_Bindless_BoolLoopConstants];
      parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
      parameter.Descriptor.ShaderRegister =
          uint32_t(DxbcShaderTranslator::CbufferRegister::kBoolLoopConstants);
      parameter.Descriptor.RegisterSpace = 0;
      parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    }
    // Shared memory SRV and UAV.
    D3D12_DESCRIPTOR_RANGE root_shared_memory_view_ranges[2];
    {
      auto& parameter =
          root_parameters_bindless[kRootParameter_Bindless_SharedMemory];
      parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
      parameter.DescriptorTable.NumDescriptorRanges =
          uint32_t(xe::countof(root_shared_memory_view_ranges));
      parameter.DescriptorTable.pDescriptorRanges =
          root_shared_memory_view_ranges;
      parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
      {
        auto& range = root_shared_memory_view_ranges[0];
        range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        range.NumDescriptors = 1;
        range.BaseShaderRegister =
            UINT(DxbcShaderTranslator::SRVMainRegister::kSharedMemory);
        range.RegisterSpace = UINT(DxbcShaderTranslator::SRVSpace::kMain);
        range.OffsetInDescriptorsFromTableStart = 0;
      }
      {
        auto& range = root_shared_memory_view_ranges[1];
        range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        range.NumDescriptors = 1;
        range.BaseShaderRegister =
            UINT(DxbcShaderTranslator::UAVRegister::kSharedMemory);
        range.RegisterSpace = 0;
        range.OffsetInDescriptorsFromTableStart = 1;
      }
    }
    // Sampler heap.
    D3D12_DESCRIPTOR_RANGE root_bindless_sampler_range;
    {
      auto& parameter =
          root_parameters_bindless[kRootParameter_Bindless_SamplerHeap];
      parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
      // Will be appending.
      parameter.DescriptorTable.NumDescriptorRanges = 1;
      parameter.DescriptorTable.pDescriptorRanges =
          &root_bindless_sampler_range;
      parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
      root_bindless_sampler_range.RangeType =
          D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
      root_bindless_sampler_range.NumDescriptors = UINT_MAX;
      root_bindless_sampler_range.BaseShaderRegister = 0;
      root_bindless_sampler_range.RegisterSpace = 0;
      root_bindless_sampler_range.OffsetInDescriptorsFromTableStart = 0;
    }
    // View heap.
    D3D12_DESCRIPTOR_RANGE root_bindless_view_ranges[5];
    {
      auto& parameter =
          root_parameters_bindless[kRootParameter_Bindless_ViewHeap];
      parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
      // Will be appending.
      parameter.DescriptorTable.NumDescriptorRanges = 0;
      parameter.DescriptorTable.pDescriptorRanges = root_bindless_view_ranges;
      parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
      // EDRAM.
      if (render_target_cache_->GetPath() ==
          RenderTargetCache::Path::kPixelShaderInterlock) {
        assert_true(parameter.DescriptorTable.NumDescriptorRanges <
                    xe::countof(root_bindless_view_ranges));
        auto& range = root_bindless_view_ranges[parameter.DescriptorTable
                                                    .NumDescriptorRanges++];
        range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        range.NumDescriptors = 1;
        range.BaseShaderRegister =
            UINT(DxbcShaderTranslator::UAVRegister::kEdram);
        // ROV ZPD counter.
        range.RegisterSpace = 0;
        range.OffsetInDescriptorsFromTableStart =
            UINT(SystemBindlessView::kEdramR32UintUAV);
        assert_true(parameter.DescriptorTable.NumDescriptorRanges <
                    xe::countof(root_bindless_view_ranges));
        auto& counter_range =
            root_bindless_view_ranges[parameter.DescriptorTable
                                          .NumDescriptorRanges++];
        counter_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        counter_range.NumDescriptors = 1;
        counter_range.BaseShaderRegister =
            UINT(DxbcShaderTranslator::UAVRegister::kZpdRovCounter);
        counter_range.RegisterSpace = 0;
        counter_range.OffsetInDescriptorsFromTableStart =
            UINT(SystemBindlessView::kZpdROVCounterRawUAV);
      }
      // Used UAV and SRV ranges must not overlap on Nvidia Fermi, so textures
      // have OffsetInDescriptorsFromTableStart after all static descriptors of
      // other types.
      // 2D array textures.
      {
        assert_true(parameter.DescriptorTable.NumDescriptorRanges <
                    xe::countof(root_bindless_view_ranges));
        auto& range = root_bindless_view_ranges[parameter.DescriptorTable
                                                    .NumDescriptorRanges++];
        range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        range.NumDescriptors = UINT_MAX;
        range.BaseShaderRegister = 0;
        range.RegisterSpace =
            UINT(DxbcShaderTranslator::SRVSpace::kBindlessTextures2DArray);
        range.OffsetInDescriptorsFromTableStart =
            UINT(SystemBindlessView::kUnboundedSRVsStart);
      }
      // 3D textures.
      {
        assert_true(parameter.DescriptorTable.NumDescriptorRanges <
                    xe::countof(root_bindless_view_ranges));
        auto& range = root_bindless_view_ranges[parameter.DescriptorTable
                                                    .NumDescriptorRanges++];
        range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        range.NumDescriptors = UINT_MAX;
        range.BaseShaderRegister = 0;
        range.RegisterSpace =
            UINT(DxbcShaderTranslator::SRVSpace::kBindlessTextures3D);
        range.OffsetInDescriptorsFromTableStart =
            UINT(SystemBindlessView::kUnboundedSRVsStart);
      }
      // Cube textures.
      {
        assert_true(parameter.DescriptorTable.NumDescriptorRanges <
                    xe::countof(root_bindless_view_ranges));
        auto& range = root_bindless_view_ranges[parameter.DescriptorTable
                                                    .NumDescriptorRanges++];
        range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        range.NumDescriptors = UINT_MAX;
        range.BaseShaderRegister = 0;
        range.RegisterSpace =
            UINT(DxbcShaderTranslator::SRVSpace::kBindlessTexturesCube);
        range.OffsetInDescriptorsFromTableStart =
            UINT(SystemBindlessView::kUnboundedSRVsStart);
      }
    }
    root_signature_bindless_vs_ = ui::d3d12::util::CreateRootSignature(
        provider, root_signature_bindless_desc);
    if (!root_signature_bindless_vs_) {
      XELOGE(
          "Failed to create the global root signature for bindless resources, "
          "the version for use without tessellation");
      return false;
    }
    root_parameters_bindless[kRootParameter_Bindless_FloatConstantsVertex]
        .ShaderVisibility = D3D12_SHADER_VISIBILITY_DOMAIN;
    root_parameters_bindless[kRootParameter_Bindless_DescriptorIndicesVertex]
        .ShaderVisibility = D3D12_SHADER_VISIBILITY_DOMAIN;
    root_signature_bindless_ds_ = ui::d3d12::util::CreateRootSignature(
        provider, root_signature_bindless_desc);
    if (!root_signature_bindless_ds_) {
      XELOGE(
          "Failed to create the global root signature for bindless resources, "
          "the version for use with tessellation");
      return false;
    }
  }

  gv_setup_mark("root signatures + views");
  primitive_processor_ = std::make_unique<D3D12PrimitiveProcessor>(
      *register_file_, *memory_, trace_writer_, *shared_memory_, *this);
  if (!primitive_processor_->Initialize()) {
    XELOGE("Failed to initialize the geometric primitive processor");
    return false;
  }

  texture_cache_ = D3D12TextureCache::Create(
      *register_file_, *shared_memory_, draw_resolution_scale_x,
      draw_resolution_scale_y, *this, bindless_resources_used_);
  if (!texture_cache_) {
    XELOGE("Failed to initialize the texture cache");
    return false;
  }
  gv_setup_mark("primitive processor + texture cache");

  // Fallback for query segment normalization when no draw pinned a scale.
  zpd_draw_resolution_scale_x_ = draw_resolution_scale_x;
  zpd_draw_resolution_scale_y_ = draw_resolution_scale_y;

  pipeline_cache_ = std::make_unique<PipelineCache>(*this, *register_file_,
                                                    *render_target_cache_.get(),
                                                    bindless_resources_used_);
  if (!pipeline_cache_->Initialize()) {
    XELOGE("Failed to initialize the graphics pipeline cache");
    return false;
  }
  gv_setup_mark("pipeline cache");

  D3D12_HEAP_FLAGS heap_flag_create_not_zeroed =
      provider.GetHeapFlagCreateNotZeroed();

  // Create gamma ramp resources.
  gamma_ramp_256_entry_table_up_to_date_ = false;
  gamma_ramp_pwl_up_to_date_ = false;
  D3D12_RESOURCE_DESC gamma_ramp_buffer_desc;
  ui::d3d12::util::FillBufferResourceDesc(
      gamma_ramp_buffer_desc, (256 + 128 * 3) * 4, D3D12_RESOURCE_FLAG_NONE);
  // The first action will be uploading.
  gamma_ramp_buffer_state_ = D3D12_RESOURCE_STATE_COPY_DEST;
  if (FAILED(device->CreateCommittedResource(
          &ui::d3d12::util::kHeapPropertiesDefault, heap_flag_create_not_zeroed,
          &gamma_ramp_buffer_desc, gamma_ramp_buffer_state_, nullptr,
          IID_PPV_ARGS(&gamma_ramp_buffer_)))) {
    XELOGE("Failed to create the gamma ramp buffer");
    return false;
  }
  // The upload buffer is frame-buffered.
  gamma_ramp_buffer_desc.Width *= kQueueFrames;

  if (!GetD3D12Provider().CreateUploadResource(
          heap_flag_create_not_zeroed, &gamma_ramp_buffer_desc,
          D3D12_RESOURCE_STATE_GENERIC_READ,
          IID_PPV_ARGS(&gamma_ramp_upload_buffer_))) {
    XELOGE("Failed to create the gamma ramp upload buffer");
    return false;
  }

  if (FAILED(gamma_ramp_upload_buffer_->Map(
          0, nullptr,
          reinterpret_cast<void**>(&gamma_ramp_upload_buffer_mapping_)))) {
    XELOGE("Failed to map the gamma ramp upload buffer");
    gamma_ramp_upload_buffer_mapping_ = nullptr;
    return false;
  }

  // Initialize compute pipelines for output with gamma ramp.
  D3D12_ROOT_PARAMETER
  apply_gamma_root_parameters[UINT(ApplyGammaRootParameter::kCount)];
  {
    D3D12_ROOT_PARAMETER& apply_gamma_root_parameter_constants =
        apply_gamma_root_parameters[UINT(ApplyGammaRootParameter::kConstants)];
    apply_gamma_root_parameter_constants.ParameterType =
        D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    apply_gamma_root_parameter_constants.Constants.ShaderRegister = 0;
    apply_gamma_root_parameter_constants.Constants.RegisterSpace = 0;
    apply_gamma_root_parameter_constants.Constants.Num32BitValues =
        sizeof(ApplyGammaConstants) / sizeof(uint32_t);
    apply_gamma_root_parameter_constants.ShaderVisibility =
        D3D12_SHADER_VISIBILITY_ALL;
  }
  D3D12_DESCRIPTOR_RANGE apply_gamma_root_descriptor_range_dest;
  apply_gamma_root_descriptor_range_dest.RangeType =
      D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
  apply_gamma_root_descriptor_range_dest.NumDescriptors = 1;
  apply_gamma_root_descriptor_range_dest.BaseShaderRegister = 0;
  apply_gamma_root_descriptor_range_dest.RegisterSpace = 0;
  apply_gamma_root_descriptor_range_dest.OffsetInDescriptorsFromTableStart = 0;
  {
    D3D12_ROOT_PARAMETER& apply_gamma_root_parameter_dest =
        apply_gamma_root_parameters[UINT(
            ApplyGammaRootParameter::kDestination)];
    apply_gamma_root_parameter_dest.ParameterType =
        D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    apply_gamma_root_parameter_dest.DescriptorTable.NumDescriptorRanges = 1;
    apply_gamma_root_parameter_dest.DescriptorTable.pDescriptorRanges =
        &apply_gamma_root_descriptor_range_dest;
    apply_gamma_root_parameter_dest.ShaderVisibility =
        D3D12_SHADER_VISIBILITY_ALL;
  }
  D3D12_DESCRIPTOR_RANGE apply_gamma_root_descriptor_range_source;
  apply_gamma_root_descriptor_range_source.RangeType =
      D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
  apply_gamma_root_descriptor_range_source.NumDescriptors = 1;
  apply_gamma_root_descriptor_range_source.BaseShaderRegister = 1;
  apply_gamma_root_descriptor_range_source.RegisterSpace = 0;
  apply_gamma_root_descriptor_range_source.OffsetInDescriptorsFromTableStart =
      0;
  {
    D3D12_ROOT_PARAMETER& apply_gamma_root_parameter_source =
        apply_gamma_root_parameters[UINT(ApplyGammaRootParameter::kSource)];
    apply_gamma_root_parameter_source.ParameterType =
        D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    apply_gamma_root_parameter_source.DescriptorTable.NumDescriptorRanges = 1;
    apply_gamma_root_parameter_source.DescriptorTable.pDescriptorRanges =
        &apply_gamma_root_descriptor_range_source;
    apply_gamma_root_parameter_source.ShaderVisibility =
        D3D12_SHADER_VISIBILITY_ALL;
  }
  D3D12_DESCRIPTOR_RANGE apply_gamma_root_descriptor_range_ramp;
  apply_gamma_root_descriptor_range_ramp.RangeType =
      D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
  apply_gamma_root_descriptor_range_ramp.NumDescriptors = 1;
  apply_gamma_root_descriptor_range_ramp.BaseShaderRegister = 0;
  apply_gamma_root_descriptor_range_ramp.RegisterSpace = 0;
  apply_gamma_root_descriptor_range_ramp.OffsetInDescriptorsFromTableStart = 0;
  {
    D3D12_ROOT_PARAMETER& apply_gamma_root_parameter_gamma_ramp =
        apply_gamma_root_parameters[UINT(ApplyGammaRootParameter::kRamp)];
    apply_gamma_root_parameter_gamma_ramp.ParameterType =
        D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    apply_gamma_root_parameter_gamma_ramp.DescriptorTable.NumDescriptorRanges =
        1;
    apply_gamma_root_parameter_gamma_ramp.DescriptorTable.pDescriptorRanges =
        &apply_gamma_root_descriptor_range_ramp;
    apply_gamma_root_parameter_gamma_ramp.ShaderVisibility =
        D3D12_SHADER_VISIBILITY_ALL;
  }
  D3D12_ROOT_SIGNATURE_DESC apply_gamma_root_signature_desc;
  apply_gamma_root_signature_desc.NumParameters =
      UINT(ApplyGammaRootParameter::kCount);
  apply_gamma_root_signature_desc.pParameters = apply_gamma_root_parameters;
  apply_gamma_root_signature_desc.NumStaticSamplers = 0;
  apply_gamma_root_signature_desc.pStaticSamplers = nullptr;
  apply_gamma_root_signature_desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;
  *(apply_gamma_root_signature_.ReleaseAndGetAddressOf()) =
      ui::d3d12::util::CreateRootSignature(provider,
                                           apply_gamma_root_signature_desc);
  if (!apply_gamma_root_signature_) {
    XELOGE("Failed to create the gamma ramp application root signature");
    return false;
  }
  *(apply_gamma_table_pipeline_.ReleaseAndGetAddressOf()) =
      ui::d3d12::util::CreateComputePipeline(
          device, shaders::apply_gamma_table_cs,
          sizeof(shaders::apply_gamma_table_cs),
          apply_gamma_root_signature_.Get());
  if (!apply_gamma_table_pipeline_) {
    XELOGE(
        "Failed to create the 256-entry table gamma ramp application compute "
        "pipeline");
    return false;
  }
  *(apply_gamma_table_fxaa_luma_pipeline_.ReleaseAndGetAddressOf()) =
      ui::d3d12::util::CreateComputePipeline(
          device, shaders::apply_gamma_table_fxaa_luma_cs,
          sizeof(shaders::apply_gamma_table_fxaa_luma_cs),
          apply_gamma_root_signature_.Get());
  if (!apply_gamma_table_fxaa_luma_pipeline_) {
    XELOGE(
        "Failed to create the 256-entry table gamma ramp application compute "
        "pipeline with perceptual luma output");
    return false;
  }
  *(apply_gamma_pwl_pipeline_.ReleaseAndGetAddressOf()) =
      ui::d3d12::util::CreateComputePipeline(
          device, shaders::apply_gamma_pwl_cs,
          sizeof(shaders::apply_gamma_pwl_cs),
          apply_gamma_root_signature_.Get());
  if (!apply_gamma_pwl_pipeline_) {
    XELOGE("Failed to create the PWL gamma ramp application compute pipeline");
    return false;
  }
  *(apply_gamma_pwl_fxaa_luma_pipeline_.ReleaseAndGetAddressOf()) =
      ui::d3d12::util::CreateComputePipeline(
          device, shaders::apply_gamma_pwl_fxaa_luma_cs,
          sizeof(shaders::apply_gamma_pwl_fxaa_luma_cs),
          apply_gamma_root_signature_.Get());
  if (!apply_gamma_pwl_fxaa_luma_pipeline_) {
    XELOGE(
        "Failed to create the PWL gamma ramp application compute pipeline with "
        "perceptual luma output");
    return false;
  }

  // Initialize compute pipelines for post-processing anti-aliasing.
  D3D12_ROOT_PARAMETER fxaa_root_parameters[UINT(FxaaRootParameter::kCount)];
  {
    D3D12_ROOT_PARAMETER& fxaa_root_parameter_constants =
        fxaa_root_parameters[UINT(ApplyGammaRootParameter::kConstants)];
    fxaa_root_parameter_constants.ParameterType =
        D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    fxaa_root_parameter_constants.Constants.ShaderRegister = 0;
    fxaa_root_parameter_constants.Constants.RegisterSpace = 0;
    fxaa_root_parameter_constants.Constants.Num32BitValues =
        sizeof(FxaaConstants) / sizeof(uint32_t);
    fxaa_root_parameter_constants.ShaderVisibility =
        D3D12_SHADER_VISIBILITY_ALL;
  }
  D3D12_DESCRIPTOR_RANGE fxaa_root_descriptor_range_dest;
  fxaa_root_descriptor_range_dest.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
  fxaa_root_descriptor_range_dest.NumDescriptors = 1;
  fxaa_root_descriptor_range_dest.BaseShaderRegister = 0;
  fxaa_root_descriptor_range_dest.RegisterSpace = 0;
  fxaa_root_descriptor_range_dest.OffsetInDescriptorsFromTableStart = 0;
  {
    D3D12_ROOT_PARAMETER& fxaa_root_parameter_dest =
        fxaa_root_parameters[UINT(FxaaRootParameter::kDestination)];
    fxaa_root_parameter_dest.ParameterType =
        D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    fxaa_root_parameter_dest.DescriptorTable.NumDescriptorRanges = 1;
    fxaa_root_parameter_dest.DescriptorTable.pDescriptorRanges =
        &fxaa_root_descriptor_range_dest;
    fxaa_root_parameter_dest.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
  }
  D3D12_DESCRIPTOR_RANGE fxaa_root_descriptor_range_source;
  fxaa_root_descriptor_range_source.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
  fxaa_root_descriptor_range_source.NumDescriptors = 1;
  fxaa_root_descriptor_range_source.BaseShaderRegister = 0;
  fxaa_root_descriptor_range_source.RegisterSpace = 0;
  fxaa_root_descriptor_range_source.OffsetInDescriptorsFromTableStart = 0;
  {
    D3D12_ROOT_PARAMETER& fxaa_root_parameter_source =
        fxaa_root_parameters[UINT(FxaaRootParameter::kSource)];
    fxaa_root_parameter_source.ParameterType =
        D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    fxaa_root_parameter_source.DescriptorTable.NumDescriptorRanges = 1;
    fxaa_root_parameter_source.DescriptorTable.pDescriptorRanges =
        &fxaa_root_descriptor_range_source;
    fxaa_root_parameter_source.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
  }
  D3D12_STATIC_SAMPLER_DESC fxaa_root_sampler;
  fxaa_root_sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
  fxaa_root_sampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
  fxaa_root_sampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
  fxaa_root_sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
  fxaa_root_sampler.MipLODBias = 0.0f;
  fxaa_root_sampler.MaxAnisotropy = 1;
  fxaa_root_sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
  fxaa_root_sampler.BorderColor = D3D12_STATIC_BORDER_COLOR_OPAQUE_BLACK;
  fxaa_root_sampler.MinLOD = 0.0f;
  fxaa_root_sampler.MaxLOD = 0.0f;
  fxaa_root_sampler.ShaderRegister = 0;
  fxaa_root_sampler.RegisterSpace = 0;
  fxaa_root_sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
  D3D12_ROOT_SIGNATURE_DESC fxaa_root_signature_desc;
  fxaa_root_signature_desc.NumParameters = UINT(FxaaRootParameter::kCount);
  fxaa_root_signature_desc.pParameters = fxaa_root_parameters;
  fxaa_root_signature_desc.NumStaticSamplers = 1;
  fxaa_root_signature_desc.pStaticSamplers = &fxaa_root_sampler;
  fxaa_root_signature_desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;
  *(fxaa_root_signature_.ReleaseAndGetAddressOf()) =
      ui::d3d12::util::CreateRootSignature(provider, fxaa_root_signature_desc);
  if (!fxaa_root_signature_) {
    XELOGE("Failed to create the FXAA root signature");
    return false;
  }
  *(fxaa_pipeline_.ReleaseAndGetAddressOf()) =
      ui::d3d12::util::CreateComputePipeline(device, shaders::fxaa_cs,
                                             sizeof(shaders::fxaa_cs),
                                             fxaa_root_signature_.Get());
  if (!fxaa_pipeline_) {
    XELOGE("Failed to create the FXAA compute pipeline");
    return false;
  }
  *(fxaa_extreme_pipeline_.ReleaseAndGetAddressOf()) =
      ui::d3d12::util::CreateComputePipeline(device, shaders::fxaa_extreme_cs,
                                             sizeof(shaders::fxaa_extreme_cs),
                                             fxaa_root_signature_.Get());
  if (!fxaa_pipeline_) {
    XELOGE("Failed to create the extreme-quality FXAA compute pipeline");
    return false;
  }

  // Initialize the resolve downscale compute pipeline for scaled resolution
  // readback.
  {
    D3D12_ROOT_PARAMETER resolve_downscale_root_parameters[UINT(
        ResolveDownscaleRootParameter::kCount)];
    {
      D3D12_ROOT_PARAMETER& resolve_downscale_root_parameter_constants =
          resolve_downscale_root_parameters[UINT(
              ResolveDownscaleRootParameter::kConstants)];
      resolve_downscale_root_parameter_constants.ParameterType =
          D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
      resolve_downscale_root_parameter_constants.Constants.ShaderRegister = 0;
      resolve_downscale_root_parameter_constants.Constants.RegisterSpace = 0;
      resolve_downscale_root_parameter_constants.Constants.Num32BitValues =
          sizeof(ResolveDownscaleConstants) / sizeof(uint32_t);
      resolve_downscale_root_parameter_constants.ShaderVisibility =
          D3D12_SHADER_VISIBILITY_ALL;
    }
    D3D12_DESCRIPTOR_RANGE resolve_downscale_root_descriptor_range_source;
    resolve_downscale_root_descriptor_range_source.RangeType =
        D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    resolve_downscale_root_descriptor_range_source.NumDescriptors = 1;
    resolve_downscale_root_descriptor_range_source.BaseShaderRegister = 0;
    resolve_downscale_root_descriptor_range_source.RegisterSpace = 0;
    resolve_downscale_root_descriptor_range_source
        .OffsetInDescriptorsFromTableStart = 0;
    {
      D3D12_ROOT_PARAMETER& resolve_downscale_root_parameter_source =
          resolve_downscale_root_parameters[UINT(
              ResolveDownscaleRootParameter::kSource)];
      resolve_downscale_root_parameter_source.ParameterType =
          D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
      resolve_downscale_root_parameter_source.DescriptorTable
          .NumDescriptorRanges = 1;
      resolve_downscale_root_parameter_source.DescriptorTable
          .pDescriptorRanges = &resolve_downscale_root_descriptor_range_source;
      resolve_downscale_root_parameter_source.ShaderVisibility =
          D3D12_SHADER_VISIBILITY_ALL;
    }
    D3D12_DESCRIPTOR_RANGE resolve_downscale_root_descriptor_range_dest;
    resolve_downscale_root_descriptor_range_dest.RangeType =
        D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    resolve_downscale_root_descriptor_range_dest.NumDescriptors = 1;
    resolve_downscale_root_descriptor_range_dest.BaseShaderRegister = 0;
    resolve_downscale_root_descriptor_range_dest.RegisterSpace = 0;
    resolve_downscale_root_descriptor_range_dest
        .OffsetInDescriptorsFromTableStart = 0;
    {
      D3D12_ROOT_PARAMETER& resolve_downscale_root_parameter_dest =
          resolve_downscale_root_parameters[UINT(
              ResolveDownscaleRootParameter::kDestination)];
      resolve_downscale_root_parameter_dest.ParameterType =
          D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
      resolve_downscale_root_parameter_dest.DescriptorTable
          .NumDescriptorRanges = 1;
      resolve_downscale_root_parameter_dest.DescriptorTable.pDescriptorRanges =
          &resolve_downscale_root_descriptor_range_dest;
      resolve_downscale_root_parameter_dest.ShaderVisibility =
          D3D12_SHADER_VISIBILITY_ALL;
    }
    D3D12_ROOT_SIGNATURE_DESC resolve_downscale_root_signature_desc;
    resolve_downscale_root_signature_desc.NumParameters =
        UINT(ResolveDownscaleRootParameter::kCount);
    resolve_downscale_root_signature_desc.pParameters =
        resolve_downscale_root_parameters;
    resolve_downscale_root_signature_desc.NumStaticSamplers = 0;
    resolve_downscale_root_signature_desc.pStaticSamplers = nullptr;
    resolve_downscale_root_signature_desc.Flags =
        D3D12_ROOT_SIGNATURE_FLAG_NONE;
    *(resolve_downscale_root_signature_.ReleaseAndGetAddressOf()) =
        ui::d3d12::util::CreateRootSignature(
            provider, resolve_downscale_root_signature_desc);
    if (!resolve_downscale_root_signature_) {
      XELOGE("Failed to create the resolve downscale root signature");
      return false;
    }
    *(resolve_downscale_pipeline_.ReleaseAndGetAddressOf()) =
        ui::d3d12::util::CreateComputePipeline(
            device, shaders::resolve_downscale_cs,
            sizeof(shaders::resolve_downscale_cs),
            resolve_downscale_root_signature_.Get());
    if (!resolve_downscale_pipeline_) {
      XELOGE("Failed to create the resolve downscale compute pipeline");
      return false;
    }
  }

  if (bindless_resources_used_) {
    // Create the system bindless descriptors once all resources are
    // initialized.
    // kNullRawSRV.
    ui::d3d12::util::CreateBufferRawSRV(
        device,
        provider.OffsetViewDescriptor(
            view_bindless_heap_cpu_start_,
            uint32_t(SystemBindlessView::kNullRawSRV)),
        nullptr, 0);
    // kNullRawUAV.
    ui::d3d12::util::CreateBufferRawUAV(
        device,
        provider.OffsetViewDescriptor(
            view_bindless_heap_cpu_start_,
            uint32_t(SystemBindlessView::kNullRawUAV)),
        nullptr, 0);
    // kNullTexture2DArray.
    D3D12_SHADER_RESOURCE_VIEW_DESC null_srv_desc;
    null_srv_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    null_srv_desc.Shader4ComponentMapping =
        D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(
            D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0,
            D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0,
            D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0,
            D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0);
    null_srv_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
    null_srv_desc.Texture2DArray.MostDetailedMip = 0;
    null_srv_desc.Texture2DArray.MipLevels = 1;
    null_srv_desc.Texture2DArray.FirstArraySlice = 0;
    null_srv_desc.Texture2DArray.ArraySize = 1;
    null_srv_desc.Texture2DArray.PlaneSlice = 0;
    null_srv_desc.Texture2DArray.ResourceMinLODClamp = 0.0f;
    device->CreateShaderResourceView(
        nullptr, &null_srv_desc,
        provider.OffsetViewDescriptor(
            view_bindless_heap_cpu_start_,
            uint32_t(SystemBindlessView::kNullTexture2DArray)));
    // kNullTexture3D.
    null_srv_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
    null_srv_desc.Texture3D.MostDetailedMip = 0;
    null_srv_desc.Texture3D.MipLevels = 1;
    null_srv_desc.Texture3D.ResourceMinLODClamp = 0.0f;
    device->CreateShaderResourceView(
        nullptr, &null_srv_desc,
        provider.OffsetViewDescriptor(
            view_bindless_heap_cpu_start_,
            uint32_t(SystemBindlessView::kNullTexture3D)));
    // kNullTextureCube.
    null_srv_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
    null_srv_desc.TextureCube.MostDetailedMip = 0;
    null_srv_desc.TextureCube.MipLevels = 1;
    null_srv_desc.TextureCube.ResourceMinLODClamp = 0.0f;
    device->CreateShaderResourceView(
        nullptr, &null_srv_desc,
        provider.OffsetViewDescriptor(
            view_bindless_heap_cpu_start_,
            uint32_t(SystemBindlessView::kNullTextureCube)));
    // kSharedMemoryRawSRV.
    shared_memory_->WriteRawSRVDescriptor(provider.OffsetViewDescriptor(
        view_bindless_heap_cpu_start_,
        uint32_t(SystemBindlessView::kSharedMemoryRawSRV)));
    // kSharedMemoryRawUAV.
    shared_memory_->WriteRawUAVDescriptor(provider.OffsetViewDescriptor(
        view_bindless_heap_cpu_start_,
        uint32_t(SystemBindlessView::kSharedMemoryRawUAV)));
    // kEdramRawSRV.
    render_target_cache_->WriteEdramRawSRVDescriptor(
        provider.OffsetViewDescriptor(
            view_bindless_heap_cpu_start_,
            uint32_t(SystemBindlessView::kEdramRawSRV)));
    // kEdramR32UintSRV.
    render_target_cache_->WriteEdramUintPow2SRVDescriptor(
        provider.OffsetViewDescriptor(
            view_bindless_heap_cpu_start_,
            uint32_t(SystemBindlessView::kEdramR32UintSRV)),
        2);
    // kEdramR32G32UintSRV.
    render_target_cache_->WriteEdramUintPow2SRVDescriptor(
        provider.OffsetViewDescriptor(
            view_bindless_heap_cpu_start_,
            uint32_t(SystemBindlessView::kEdramR32G32UintSRV)),
        3);
    // kEdramR32G32B32A32UintSRV.
    render_target_cache_->WriteEdramUintPow2SRVDescriptor(
        provider.OffsetViewDescriptor(
            view_bindless_heap_cpu_start_,
            uint32_t(SystemBindlessView::kEdramR32G32B32A32UintSRV)),
        4);
    // kEdramRawUAV.
    render_target_cache_->WriteEdramRawUAVDescriptor(
        provider.OffsetViewDescriptor(
            view_bindless_heap_cpu_start_,
            uint32_t(SystemBindlessView::kEdramRawUAV)));
    // kEdramR32UintUAV.
    render_target_cache_->WriteEdramUintPow2UAVDescriptor(
        provider.OffsetViewDescriptor(
            view_bindless_heap_cpu_start_,
            uint32_t(SystemBindlessView::kEdramR32UintUAV)),
        2);
    // kEdramR32G32UintUAV.
    render_target_cache_->WriteEdramUintPow2UAVDescriptor(
        provider.OffsetViewDescriptor(
            view_bindless_heap_cpu_start_,
            uint32_t(SystemBindlessView::kEdramR32G32UintUAV)),
        3);
    // kEdramR32G32B32A32UintUAV.
    render_target_cache_->WriteEdramUintPow2UAVDescriptor(
        provider.OffsetViewDescriptor(
            view_bindless_heap_cpu_start_,
            uint32_t(SystemBindlessView::kEdramR32G32B32A32UintUAV)),
        4);
    // kZpdROVCounterRawUAV.
    WriteZPDROVCounterRawUAVDescriptor(provider.OffsetViewDescriptor(
        view_bindless_heap_cpu_start_,
        uint32_t(SystemBindlessView::kZpdROVCounterRawUAV)));
    // kGammaRampTableSRV.
    WriteGammaRampSRV(false,
                      provider.OffsetViewDescriptor(
                          view_bindless_heap_cpu_start_,
                          uint32_t(SystemBindlessView::kGammaRampTableSRV)));
    // kGammaRampPWLSRV.
    WriteGammaRampSRV(true,
                      provider.OffsetViewDescriptor(
                          view_bindless_heap_cpu_start_,
                          uint32_t(SystemBindlessView::kGammaRampPWLSRV)));
  }

  // Initialize the ZPD occlusion query pool and resources.
  zpd_host_query_pool_ = std::make_unique<D3D12ZPDQueryPool>();
  EnsureZPDQueryResources();

  pix_capture_requested_.store(false, std::memory_order_relaxed);
  pix_capturing_ = false;

  // Just not to expose uninitialized memory.
  std::memset(&system_constants_, 0, sizeof(system_constants_));
  std::memset(gv_texture_inputs_, 0xFF, sizeof(gv_texture_inputs_));
  std::memset(gv_output_input_, 0xFF, sizeof(gv_output_input_));
  gv_system_textures_uploaded_ = 0;

  gv_setup_mark("the rest");
  return true;
}

void D3D12CommandProcessor::ShutdownContext() {
  AwaitAllQueueOperationsCompletion();

  gv_readback_pending_.clear();
  gv_exports_pending_ = 0;
  if (gv_readback_ring_mapping_) {
    D3D12_RANGE written = {};
    gv_readback_ring_->Unmap(0, &written);
    gv_readback_ring_mapping_ = nullptr;
  }
  gv_readback_ring_.Reset();

  for (auto& pair : readback_buffers_) {
    ui::d3d12::util::ReleaseAndNull(pair.second.buffers[0]);
    ui::d3d12::util::ReleaseAndNull(pair.second.buffers[1]);
  }
  readback_buffers_.clear();

  ui::d3d12::util::ReleaseAndNull(memexport_readback_buffer_);
  memexport_readback_buffer_size_ = 0;

  ShutdownZPDQueryResources();
  zpd_host_query_pool_.reset();

  ui::d3d12::util::ReleaseAndNull(scratch_buffer_);
  scratch_buffer_size_ = 0;

  for (const std::pair<uint64_t, ID3D12Resource*>& resource_for_deletion :
       resources_for_deletion_) {
    resource_for_deletion.second->Release();
  }
  resources_for_deletion_.clear();

  fxaa_source_texture_submission_ = 0;
  fxaa_source_texture_.Reset();

  resolve_downscale_buffer_.Reset();
  resolve_downscale_buffer_size_ = 0;
  resolve_downscale_pipeline_.Reset();
  resolve_downscale_root_signature_.Reset();

  fxaa_extreme_pipeline_.Reset();
  fxaa_pipeline_.Reset();
  fxaa_root_signature_.Reset();

  apply_gamma_pwl_fxaa_luma_pipeline_.Reset();
  apply_gamma_pwl_pipeline_.Reset();
  apply_gamma_table_fxaa_luma_pipeline_.Reset();
  apply_gamma_table_pipeline_.Reset();
  apply_gamma_root_signature_.Reset();

  // Unmapping will be done implicitly by the destruction.
  gamma_ramp_upload_buffer_mapping_ = nullptr;
  gamma_ramp_upload_buffer_.Reset();
  gamma_ramp_buffer_.Reset();

  texture_cache_.reset();

  pipeline_cache_.reset();

  primitive_processor_.reset();

  // Shut down binding - bindless descriptors may be owned by subsystems like
  // the texture cache.

  // Root signatures are used by pipelines, thus freed after the pipelines.
  ui::d3d12::util::ReleaseAndNull(root_signature_bindless_ds_);
  ui::d3d12::util::ReleaseAndNull(root_signature_bindless_vs_);
  for (auto it : root_signatures_bindful_) {
    it.second->Release();
  }
  root_signatures_bindful_.clear();

  if (bindless_resources_used_) {
    texture_cache_bindless_sampler_map_.clear();
    for (const auto& sampler_bindless_heap_overflowed :
         sampler_bindless_heaps_overflowed_) {
      sampler_bindless_heap_overflowed.first->Release();
    }
    sampler_bindless_heaps_overflowed_.clear();
    sampler_bindless_heap_allocated_ = 0;
    ui::d3d12::util::ReleaseAndNull(sampler_bindless_heap_current_);
    view_bindless_one_use_descriptors_.clear();
    view_bindless_heap_free_.clear();
    ui::d3d12::util::ReleaseAndNull(view_bindless_heap_);
  } else {
    sampler_bindful_heap_pool_.reset();
    view_bindful_heap_pool_.reset();
  }
  constant_buffer_pool_.reset();

  render_target_cache_.reset();

  shared_memory_.reset();

  deferred_command_list_.Reset();
  ui::d3d12::util::ReleaseAndNull(command_list_1_);
  ui::d3d12::util::ReleaseAndNull(command_list_2_);
  ui::d3d12::util::ReleaseAndNull(command_list_);
  ClearCommandAllocatorCache();

  frame_open_ = false;
  frame_current_ = 1;
  frame_completed_ = 0;
  std::memset(closed_frame_submissions_, 0, sizeof(closed_frame_submissions_));

  queue_operations_since_submission_completion_timeline_.reset();

  submission_open_ = false;
  completion_timeline_.reset();

  device_removed_ = false;

  CommandProcessor::ShutdownContext();
}

XE_FORCEINLINE
void D3D12CommandProcessor::WriteRegisterForceinline(uint32_t index,
                                                     uint32_t value) {
  // Parallel range check: is index within any of these GPU register ranges?
  // Each range maps to a bit in movmask (by byte pair position).
  // Game Vault: packets reach up to 0x7FFF, the registers end at 0x5002. A game
  // that writes 0x7F00 first thing closed Xenia at every start (12-27).
  XE_UNLIKELY_IF(index >= RegisterFile::kRegisterCount) { return; }
  register_file_->values[index] = value;
#if XE_ARCH_AMD64
  __m128i to_rangecheck = _mm_set1_epi16(static_cast<short>(index));
  __m128i lower_bounds = _mm_setr_epi16(
      XE_GPU_REG_SHADER_CONSTANT_FETCH_00_0 - 1,
      XE_GPU_REG_SHADER_CONSTANT_000_X - 1,
      XE_GPU_REG_SHADER_CONSTANT_BOOL_000_031 - 1, XE_GPU_REG_SCRATCH_REG0 - 1,
      XE_GPU_REG_COHER_STATUS_HOST - 1, XE_GPU_REG_DC_LUT_RW_INDEX - 1, 0, 0);
  __m128i upper_bounds = _mm_setr_epi16(
      XE_GPU_REG_SHADER_CONSTANT_FETCH_31_5 + 1,
      XE_GPU_REG_SHADER_CONSTANT_511_W + 1,
      XE_GPU_REG_SHADER_CONSTANT_LOOP_31 + 1, XE_GPU_REG_SCRATCH_REG7 + 1,
      XE_GPU_REG_COHER_STATUS_HOST + 1, XE_GPU_REG_DC_LUT_30_COLOR + 1, 0, 0);
  __m128i is_above_lower = _mm_cmpgt_epi16(to_rangecheck, lower_bounds);
  __m128i is_below_upper = _mm_cmplt_epi16(to_rangecheck, upper_bounds);
  __m128i is_within_range = _mm_and_si128(is_above_lower, is_below_upper);
  uint32_t movmask = static_cast<uint32_t>(_mm_movemask_epi8(is_within_range));
#else
  auto in_range = [index](uint32_t lo, uint32_t hi) -> uint32_t {
    return (index > lo && index < hi) ? 0x3 : 0;
  };
  uint32_t movmask = 0;
  movmask |= in_range(XE_GPU_REG_SHADER_CONSTANT_FETCH_00_0 - 1,
                      XE_GPU_REG_SHADER_CONSTANT_FETCH_31_5 + 1)
             << 0;
  movmask |= in_range(XE_GPU_REG_SHADER_CONSTANT_000_X - 1,
                      XE_GPU_REG_SHADER_CONSTANT_511_W + 1)
             << 2;
  movmask |= in_range(XE_GPU_REG_SHADER_CONSTANT_BOOL_000_031 - 1,
                      XE_GPU_REG_SHADER_CONSTANT_LOOP_31 + 1)
             << 4;
  movmask |= in_range(XE_GPU_REG_SCRATCH_REG0 - 1, XE_GPU_REG_SCRATCH_REG7 + 1)
             << 6;
  movmask |= in_range(XE_GPU_REG_COHER_STATUS_HOST - 1,
                      XE_GPU_REG_COHER_STATUS_HOST + 1)
             << 8;
  movmask |=
      in_range(XE_GPU_REG_DC_LUT_RW_INDEX - 1, XE_GPU_REG_DC_LUT_30_COLOR + 1)
      << 10;
#endif

  if (movmask) {
    if (movmask & (1 << 3)) {
      if (frame_open_) {
        uint32_t float_constant_index =
            (index - XE_GPU_REG_SHADER_CONSTANT_000_X) >> 2;
        uint64_t float_constant_mask = 1ULL << float_constant_index;

        if (float_constant_index >= 256) {
          float_constant_index =
              static_cast<unsigned char>(float_constant_index);
          if (current_float_constant_map_pixel_[float_constant_index >> 6] &
              float_constant_mask) {  // take advantage of x86
                                      // modulus shift
            cbuffer_binding_float_pixel_.up_to_date = false;
          }
        } else {
          if (current_float_constant_map_vertex_[float_constant_index >> 6] &
              float_constant_mask) {
            cbuffer_binding_float_vertex_.up_to_date = false;
          }
        }
      }
    } else if (movmask & (1 << 5)) {
      cbuffer_binding_bool_loop_.up_to_date = false;
    } else if (movmask & (1 << 1)) {
      cbuffer_binding_fetch_.up_to_date = false;

      texture_cache_->TextureFetchConstantWritten(
          (index - XE_GPU_REG_SHADER_CONSTANT_FETCH_00_0) / 6);
    } else {
      HandleSpecialRegisterWrite(index, value);
    }
  } else {
    _ReadWriteBarrier();
    return;
  }
}
// todo: bit-pack the bools and use bitarith to reduce branches
void D3D12CommandProcessor::WriteRegister(uint32_t index, uint32_t value) {
  LogRegisterSet(index, value);
  WriteRegisterForceinline(index, value);
}

void D3D12CommandProcessor::WriteRegistersFromMem(uint32_t start_index,
                                                  uint32_t* base,
                                                  uint32_t num_registers) {
  WriteRegisterRangeFromMem_WithKnownBound<0, 0xFFFF>(start_index, base,
                                                      num_registers);
}

void D3D12CommandProcessor::WriteALURangeFromRing(xe::RingBuffer* ring,
                                                  uint32_t base,
                                                  uint32_t num_times) {
  WriteRegisterRangeFromRing_WithKnownBound<
      XE_GPU_REG_SHADER_CONSTANT_000_X, XE_GPU_REG_SHADER_CONSTANT_FETCH_00_0>(
      ring, base + XE_GPU_REG_SHADER_CONSTANT_000_X, num_times);
}

void D3D12CommandProcessor::WriteFetchRangeFromRing(xe::RingBuffer* ring,
                                                    uint32_t base,
                                                    uint32_t num_times) {
  WriteRegisterRangeFromRing_WithKnownBound<0x4800, 0x5002>(ring, base + 0x4800,
                                                            num_times);
}

XE_FORCEINLINE
void D3D12CommandProcessor::WriteBoolRangeFromRing(xe::RingBuffer* ring,
                                                   uint32_t base,
                                                   uint32_t num_times) {
  // D3D12CommandProcessor::WriteRegisterRangeFromRing(ring, base + 0x4900,
  //                                                   num_times);

  WriteRegisterRangeFromRing_WithKnownBound<0x4900, 0x5002>(ring, base + 0x4900,
                                                            num_times);
}

XE_FORCEINLINE
void D3D12CommandProcessor::WriteLoopRangeFromRing(xe::RingBuffer* ring,
                                                   uint32_t base,
                                                   uint32_t num_times) {
  // D3D12CommandProcessor::WriteRegisterRangeFromRing(ring, base + 0x4908,
  //                                                   num_times);

  WriteRegisterRangeFromRing_WithKnownBound<0x4908, 0x5002>(ring, base + 0x4908,
                                                            num_times);
}

XE_FORCEINLINE
void D3D12CommandProcessor::WriteREGISTERSRangeFromRing(xe::RingBuffer* ring,
                                                        uint32_t base,
                                                        uint32_t num_times) {
  // D3D12CommandProcessor::WriteRegisterRangeFromRing(ring, base + 0x2000,
  //                                                  num_times);

  WriteRegisterRangeFromRing_WithKnownBound<0x2000, 0x2000 + 0x800>(
      ring, base + 0x2000, num_times);
}

XE_FORCEINLINE
void D3D12CommandProcessor::WriteALURangeFromMem(uint32_t start_index,
                                                 uint32_t* base,
                                                 uint32_t num_registers) {
  WriteRegisterRangeFromMem_WithKnownBound<
      XE_GPU_REG_SHADER_CONSTANT_000_X, XE_GPU_REG_SHADER_CONSTANT_FETCH_00_0>(
      start_index + 0x4000, base, num_registers);
}

XE_FORCEINLINE
void D3D12CommandProcessor::WriteFetchRangeFromMem(uint32_t start_index,
                                                   uint32_t* base,
                                                   uint32_t num_registers) {
  WriteRegisterRangeFromMem_WithKnownBound<0x4800, 0x5002>(start_index + 0x4800,
                                                           base, num_registers);
}

XE_FORCEINLINE
void D3D12CommandProcessor::WriteBoolRangeFromMem(uint32_t start_index,
                                                  uint32_t* base,
                                                  uint32_t num_registers) {
  WriteRegisterRangeFromMem_WithKnownBound<0x4900, 0x5002>(start_index + 0x4900,
                                                           base, num_registers);
}

XE_FORCEINLINE
void D3D12CommandProcessor::WriteLoopRangeFromMem(uint32_t start_index,
                                                  uint32_t* base,
                                                  uint32_t num_registers) {
  WriteRegisterRangeFromMem_WithKnownBound<0x4908, 0x5002>(start_index + 0x4908,
                                                           base, num_registers);
}

XE_FORCEINLINE
void D3D12CommandProcessor::WriteREGISTERSRangeFromMem(uint32_t start_index,
                                                       uint32_t* base,
                                                       uint32_t num_registers) {
  WriteRegisterRangeFromMem_WithKnownBound<0x2000, 0x2000 + 0x800>(
      start_index + 0x2000, base, num_registers);
}
/*
wraparound rarely happens, so its best to hoist this out of
writeregisterrangefromring, and structure the two functions so that this can be
tail called
*/
XE_NOINLINE
void D3D12CommandProcessor::WriteRegisterRangeFromRing_WraparoundCase(
    xe::RingBuffer* ring, uint32_t base, uint32_t num_registers) {
  // we already brought it into L2 earlier
  RingBuffer::ReadRange range =
      ring->BeginPrefetchedRead<swcache::PrefetchTag::Level1>(num_registers *
                                                              sizeof(uint32_t));

  uint32_t num_regs_firstrange =
      static_cast<uint32_t>(range.first_length / sizeof(uint32_t));

  D3D12CommandProcessor::WriteRegistersFromMem(
      base, reinterpret_cast<uint32_t*>(const_cast<uint8_t*>(range.first)),
      num_regs_firstrange);

  D3D12CommandProcessor::WriteRegistersFromMem(
      base + num_regs_firstrange,
      reinterpret_cast<uint32_t*>(const_cast<uint8_t*>(range.second)),
      num_registers - num_regs_firstrange);

  ring->EndRead(range);
}
void D3D12CommandProcessor::WriteRegisterRangeFromRing(xe::RingBuffer* ring,
                                                       uint32_t base,
                                                       uint32_t num_registers) {
  RingBuffer::ReadRange range =
      ring->BeginRead(num_registers * sizeof(uint32_t));

  XE_LIKELY_IF(!range.second) {
    WriteRegistersFromMem(
        base, reinterpret_cast<uint32_t*>(const_cast<uint8_t*>(range.first)),
        num_registers);

    ring->EndRead(range);
  }
  else {
    return WriteRegisterRangeFromRing_WraparoundCase(ring, base, num_registers);
  }
}

template <uint32_t register_lower_bound, uint32_t register_upper_bound>
constexpr bool bounds_may_have_reg(uint32_t reg) {
  return reg >= register_lower_bound && reg < register_upper_bound;
}

template <uint32_t register_lower_bound, uint32_t register_upper_bound>
constexpr bool bounds_may_have_bounds(uint32_t reg, uint32_t last_reg) {
  return bounds_may_have_reg<register_lower_bound, register_upper_bound>(reg) ||
         bounds_may_have_reg<register_lower_bound, register_upper_bound>(
             last_reg);
}
XE_FORCEINLINE
void D3D12CommandProcessor::WriteShaderConstantsFromMem(
    uint32_t start_index, uint32_t* base, uint32_t num_registers) {
  if (frame_open_) {
    bool cbuffer_pixel_uptodate = cbuffer_binding_float_pixel_.up_to_date;
    bool cbuffer_vertex_uptodate = cbuffer_binding_float_vertex_.up_to_date;
    if (cbuffer_pixel_uptodate || cbuffer_vertex_uptodate) {
      // super naive, could just do some bit magic and interval checking,
      // but we just need this hoisted out of the copy so we do a bulk copy
      // because its the actual load/swap/store we're getting murdered by
      // this precheck followed by copy_and_swap_32_unaligned reduced the cpu
      // usage from packettype0/writeregistersfrommem from 10-11% of cpu time
      // spent on xenia to like 1%
      // chrispy: todo, this can be reduced even further, should be split into
      // two loops and should skip whole words, this could net us even bigger
      // gains
      uint32_t map_index = (start_index - XE_GPU_REG_SHADER_CONSTANT_000_X) / 4;
      uint32_t end_map_index =
          (start_index + num_registers - XE_GPU_REG_SHADER_CONSTANT_000_X) / 4;

      if (map_index < 256 && cbuffer_vertex_uptodate) {
        for (; map_index < end_map_index; ++map_index) {
          if (current_float_constant_map_vertex_[map_index >> 6] &
              (1ull << map_index)) {
            cbuffer_vertex_uptodate = false;
            break;
          }
        }
      }
      if (end_map_index > 256 && cbuffer_pixel_uptodate) {
        for (; map_index < end_map_index; ++map_index) {
          uint32_t float_constant_index = map_index;
          float_constant_index -= 256;
          if (current_float_constant_map_pixel_[float_constant_index >> 6] &
              (1ull << float_constant_index)) {
            cbuffer_pixel_uptodate = false;
            break;
          }
        }
      }
    }
    cbuffer_binding_float_pixel_.up_to_date = cbuffer_pixel_uptodate;
    cbuffer_binding_float_vertex_.up_to_date = cbuffer_vertex_uptodate;
  }

  // maybe use non-temporal copy if possible...
  copy_and_swap_32_unaligned(&register_file_->values[start_index], base,
                             num_registers);
}
XE_FORCEINLINE
void D3D12CommandProcessor::WriteBoolLoopFromMem(uint32_t start_index,
                                                 uint32_t* base,
                                                 uint32_t num_registers) {
  cbuffer_binding_bool_loop_.up_to_date = false;
  copy_and_swap_32_unaligned(&register_file_->values[start_index], base,
                             num_registers);
}
XE_FORCEINLINE
void D3D12CommandProcessor::WriteFetchFromMem(uint32_t start_index,
                                              uint32_t* base,
                                              uint32_t num_registers) {
  // Game Vault: many writes don't change anything.
  uint32_t gv_values[XE_GPU_REG_SHADER_CONSTANT_FETCH_31_5 + 1 -
                     XE_GPU_REG_SHADER_CONSTANT_FETCH_00_0];
  if (num_registers <= xe::countof(gv_values)) {
    copy_and_swap_32_unaligned(gv_values, base, num_registers);
    const uint32_t first = start_index - XE_GPU_REG_SHADER_CONSTANT_FETCH_00_0;
    uint32_t* const registers = &register_file_->values[start_index];
    for (uint32_t i = 0; i < num_registers;) {
      const uint32_t fetch = (first + i) / 6;
      const uint32_t end = std::min(num_registers, (fetch + 1) * 6 - first);
      uint32_t different = 0;
      for (uint32_t j = i; j < end; ++j) {
        different |= registers[j] ^ gv_values[j];
        registers[j] = gv_values[j];
      }
      if (different) {
        cbuffer_binding_fetch_.up_to_date = false;
        texture_cache_->TextureFetchConstantWritten(fetch);
      }
      i = end;
    }
    return;
  }
  cbuffer_binding_fetch_.up_to_date = false;

  uint32_t first_fetch =
      ((start_index - XE_GPU_REG_SHADER_CONSTANT_FETCH_00_0) / 6);
  uint32_t last_fetch =  // i think last_fetch should be inclusive if its modulo
                         // is nz...
      (((start_index + num_registers - 1) -
        XE_GPU_REG_SHADER_CONSTANT_FETCH_00_0) /
       6);
  texture_cache_->TextureFetchConstantsWritten(first_fetch, last_fetch);

  copy_and_swap_32_unaligned(&register_file_->values[start_index], base,
                             num_registers);
}

void D3D12CommandProcessor::WritePossiblySpecialRegistersFromMem(
    uint32_t start_index, uint32_t* base, uint32_t numregs) {
  uint32_t end = numregs + start_index;
  for (uint32_t index = start_index; index < end; ++index, ++base) {
    uint32_t value = xe::load_and_swap<uint32_t>(base);

    register_file_->values[index] = value;

    unsigned expr = 0;

    expr |= (index - XE_GPU_REG_SCRATCH_REG0 < 8);

    expr |= (index == XE_GPU_REG_COHER_STATUS_HOST);

    expr |= ((index - XE_GPU_REG_DC_LUT_RW_INDEX) <=
             (XE_GPU_REG_DC_LUT_30_COLOR - XE_GPU_REG_DC_LUT_RW_INDEX));

    if (expr == 0) {
    } else {
      HandleSpecialRegisterWrite(index, value);
    }
  }
}
template <uint32_t register_lower_bound, uint32_t register_upper_bound>
XE_FORCEINLINE void
D3D12CommandProcessor::WriteRegisterRangeFromMem_WithKnownBound(
    uint32_t start_index, uint32_t* base, uint32_t num_registers) {
  // Game Vault: nothing behind the last register (see WriteRegisterForceinline).
  XE_UNLIKELY_IF(start_index >= RegisterFile::kRegisterCount) { return; }
  num_registers =
      std::min(num_registers,
               uint32_t(RegisterFile::kRegisterCount) - start_index);
  uint32_t end = start_index + num_registers;
  LogRegisterSets(start_index, base, num_registers);
  uint32_t current_index = start_index;

  // (current_index by reference: a write over two of the ranges below counted
  // the first one again in the second)
  auto get_end_before_qty = [&end, &current_index](uint32_t regnum) {
    return std::min<uint32_t>(regnum, end) - current_index;
  };
#define REGULAR_WRITE_CALLBACK(s, e, i, b, n) \
  copy_and_swap_32_unaligned(&register_file_->values[i], b, n)
#define WRITE_FETCH_CONSTANTS_CALLBACK(str, er, ind, b, n) \
  WriteFetchFromMem(ind, b, n)
#define SPECIAL_REG_RANGE_CALLBACK(str, edr, ind, bs, n) \
  WritePossiblySpecialRegistersFromMem(ind, bs, n)
#define WRITE_SHADER_CONSTANTS_CALLBACK(start_range, end_range, index, base, \
                                        n)                                   \
  WriteShaderConstantsFromMem(index, base, n)
#define WRITE_BOOL_LOOP_CALLBACK(s, e, i, b, n) WriteBoolLoopFromMem(i, b, n)

#define DO_A_RANGE(start_range, end_range, cb)                       \
  if constexpr (start_range >= register_lower_bound ||               \
                end_range > register_lower_bound) {                  \
    if (current_index < (end_range)) {                               \
      uint32_t ntowrite = get_end_before_qty(end_range);             \
      cb((start_range), (end_range), current_index, base, ntowrite); \
      current_index += ntowrite;                                     \
      base += ntowrite;                                              \
    }                                                                \
    if (current_index >= end) {                                      \
      return;                                                        \
    }                                                                \
  }

#define REFRESH_MSVC_RANGE()                              \
  XE_MSVC_ASSUME(current_index >= register_lower_bound && \
                 current_index < register_upper_bound)

  REFRESH_MSVC_RANGE();

  DO_A_RANGE(0, XE_GPU_REG_SCRATCH_REG0, REGULAR_WRITE_CALLBACK);
  REFRESH_MSVC_RANGE();
  DO_A_RANGE(XE_GPU_REG_SCRATCH_REG0, XE_GPU_REG_DC_LUT_30_COLOR + 1,
             SPECIAL_REG_RANGE_CALLBACK);
  REFRESH_MSVC_RANGE();
  DO_A_RANGE(XE_GPU_REG_DC_LUT_30_COLOR + 1, XE_GPU_REG_SHADER_CONSTANT_000_X,
             REGULAR_WRITE_CALLBACK);
  REFRESH_MSVC_RANGE();
  DO_A_RANGE(XE_GPU_REG_SHADER_CONSTANT_000_X,
             XE_GPU_REG_SHADER_CONSTANT_FETCH_00_0,
             WRITE_SHADER_CONSTANTS_CALLBACK);
  REFRESH_MSVC_RANGE();
  DO_A_RANGE(XE_GPU_REG_SHADER_CONSTANT_FETCH_00_0,
             XE_GPU_REG_SHADER_CONSTANT_FETCH_31_5 + 1,
             WRITE_FETCH_CONSTANTS_CALLBACK);
  REFRESH_MSVC_RANGE();
  DO_A_RANGE(XE_GPU_REG_SHADER_CONSTANT_BOOL_000_031,
             XE_GPU_REG_SHADER_CONSTANT_LOOP_31 + 1, WRITE_BOOL_LOOP_CALLBACK);
  REFRESH_MSVC_RANGE();
  DO_A_RANGE(XE_GPU_REG_SHADER_CONSTANT_LOOP_31 + 1, 65536,
             REGULAR_WRITE_CALLBACK);
}
template <uint32_t register_lower_bound, uint32_t register_upper_bound>
XE_FORCEINLINE void
D3D12CommandProcessor::WriteRegisterRangeFromRing_WithKnownBound(
    xe::RingBuffer* ring, uint32_t base, uint32_t num_registers) {
  RingBuffer::ReadRange range =
      ring->BeginRead(num_registers * sizeof(uint32_t));

  XE_LIKELY_IF(!range.second) {
    WriteRegisterRangeFromMem_WithKnownBound<register_lower_bound,
                                             register_upper_bound>(
        base, reinterpret_cast<uint32_t*>(const_cast<uint8_t*>(range.first)),
        num_registers);

    ring->EndRead(range);
  }
  else {
    return WriteRegisterRangeFromRing_WraparoundCase(ring, base, num_registers);
  }
}
XE_NOINLINE
void D3D12CommandProcessor::WriteOneRegisterFromRing(uint32_t base,
                                                     uint32_t num_times) {
  auto read = reader_.BeginPrefetchedRead<swcache::PrefetchTag::Level1>(
      num_times * sizeof(uint32_t));

  uint32_t first_length = read.first_length / sizeof(uint32_t);

  for (uint32_t i = 0; i < first_length; ++i) {
    D3D12CommandProcessor::WriteRegister(
        base, xe::load_and_swap<uint32_t>(read.first + (sizeof(uint32_t) * i)));
  }

  XE_UNLIKELY_IF(read.second) {
    uint32_t second_length = read.second_length / sizeof(uint32_t);

    for (uint32_t i = 0; i < second_length; ++i) {
      D3D12CommandProcessor::WriteRegister(
          base,
          xe::load_and_swap<uint32_t>(read.second + (sizeof(uint32_t) * i)));
    }
  }
  reader_.EndRead(read);
}
void D3D12CommandProcessor::OnGammaRamp256EntryTableValueWritten() {
  gamma_ramp_256_entry_table_up_to_date_ = false;
}

void D3D12CommandProcessor::OnGammaRampPWLValueWritten() {
  gamma_ramp_pwl_up_to_date_ = false;
}

void D3D12CommandProcessor::IssueSwap(uint32_t frontbuffer_ptr,
                                      uint32_t frontbuffer_width,
                                      uint32_t frontbuffer_height) {
  SCOPE_profile_cpu_f("gpu");
  if (int gv_state = gv_frame_state.load(std::memory_order_relaxed)) {
    gv_frame_state = gv_state == 1 ? 2 : 0;
  }

  ui::Presenter* presenter = graphics_system_->presenter();
  if (!presenter) {
    return;
  }

  // In case the swap command is the only one in the frame.
  if (!BeginSubmission(true)) {
    return;
  }

  // Obtain the actual front buffer size to pass to RefreshGuestOutput,
  // resolution-scaled if it's a resolve destination, or not otherwise.
  D3D12_SHADER_RESOURCE_VIEW_DESC swap_texture_srv_desc;
  xenos::TextureFormat frontbuffer_format;
  ID3D12Resource* swap_texture_resource = texture_cache_->RequestSwapTexture(
      swap_texture_srv_desc, frontbuffer_format);
  if (!swap_texture_resource) {
    return;
  }
  D3D12_RESOURCE_DESC swap_texture_desc = swap_texture_resource->GetDesc();

  auto aspect = graphics_system_->GetScaledAspectRatio();

  presenter->RefreshGuestOutput(
      uint32_t(swap_texture_desc.Width), uint32_t(swap_texture_desc.Height),
      aspect.first, aspect.second,
      [this, &swap_texture_srv_desc, frontbuffer_format, swap_texture_resource,
       &swap_texture_desc](
          ui::Presenter::GuestOutputRefreshContext& context) -> bool {
        const ui::d3d12::D3D12Provider& provider = GetD3D12Provider();
        ID3D12Device* device = provider.GetDevice();

        SwapPostEffect swap_post_effect = GetActualSwapPostEffect();
        bool use_fxaa = swap_post_effect == SwapPostEffect::kFxaa ||
                        swap_post_effect == SwapPostEffect::kFxaaExtreme;
        if (use_fxaa) {
          // Make sure the texture of the correct size is available for FXAA.
          if (fxaa_source_texture_) {
            D3D12_RESOURCE_DESC fxaa_source_texture_desc =
                fxaa_source_texture_->GetDesc();
            if (fxaa_source_texture_desc.Width != swap_texture_desc.Width ||
                fxaa_source_texture_desc.Height != swap_texture_desc.Height) {
              if (GetCompletedSubmission() < fxaa_source_texture_submission_) {
                fxaa_source_texture_->AddRef();
                resources_for_deletion_.emplace_back(
                    fxaa_source_texture_submission_,
                    fxaa_source_texture_.Get());
              }
              fxaa_source_texture_.Reset();
              fxaa_source_texture_submission_ = 0;
            }
          }
          if (!fxaa_source_texture_) {
            D3D12_RESOURCE_DESC fxaa_source_texture_desc;
            fxaa_source_texture_desc.Dimension =
                D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            fxaa_source_texture_desc.Alignment = 0;
            fxaa_source_texture_desc.Width = swap_texture_desc.Width;
            fxaa_source_texture_desc.Height = swap_texture_desc.Height;
            fxaa_source_texture_desc.DepthOrArraySize = 1;
            fxaa_source_texture_desc.MipLevels = 1;
            fxaa_source_texture_desc.Format = kFxaaSourceTextureFormat;
            fxaa_source_texture_desc.SampleDesc.Count = 1;
            fxaa_source_texture_desc.SampleDesc.Quality = 0;
            fxaa_source_texture_desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
            fxaa_source_texture_desc.Flags =
                D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            if (FAILED(device->CreateCommittedResource(
                    &ui::d3d12::util::kHeapPropertiesDefault,
                    provider.GetHeapFlagCreateNotZeroed(),
                    &fxaa_source_texture_desc,
                    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, nullptr,
                    IID_PPV_ARGS(&fxaa_source_texture_)))) {
              XELOGE("Failed to create the FXAA input texture");
              swap_post_effect = SwapPostEffect::kNone;
              use_fxaa = false;
            }
          }
        }

        // This is according to D3D::InitializePresentationParameters from a
        // game executable, which initializes the 256-entry table gamma ramp for
        // 8_8_8_8 output and the PWL gamma ramp for 2_10_10_10.
        // TODO(Triang3l): Choose between the table and PWL based on
        // DC_LUTA_CONTROL, support both for all formats (and also different
        // increments for PWL).
        bool use_pwl_gamma_ramp =
            frontbuffer_format == xenos::TextureFormat::k_2_10_10_10 ||
            frontbuffer_format ==
                xenos::TextureFormat::k_2_10_10_10_AS_16_16_16_16;

        context.SetIs8bpc(!use_pwl_gamma_ramp && !use_fxaa);

        // Upload the new gamma ramp, using the upload buffer for the current
        // frame (will close the frame after this anyway, so can't write
        // multiple times per frame).
        if (!(use_pwl_gamma_ramp ? gamma_ramp_pwl_up_to_date_
                                 : gamma_ramp_256_entry_table_up_to_date_)) {
          uint32_t gamma_ramp_offset_bytes = use_pwl_gamma_ramp ? 256 * 4 : 0;
          uint32_t gamma_ramp_upload_offset_bytes =
              uint32_t(frame_current_ % kQueueFrames) * ((256 + 128 * 3) * 4) +
              gamma_ramp_offset_bytes;
          uint32_t gamma_ramp_size_bytes =
              (use_pwl_gamma_ramp ? 128 * 3 : 256) * 4;
          if (std::endian::native != std::endian::little &&
              use_pwl_gamma_ramp) {
            // R16G16 is first R16, where the shader expects the base, and
            // second G16, where the delta should be, but gamma_ramp_pwl_rgb()
            // is an array of 32-bit DC_LUT_PWL_DATA registers - swap 16 bits in
            // each 32.
            auto gamma_ramp_pwl_upload_buffer =
                reinterpret_cast<reg::DC_LUT_PWL_DATA*>(
                    gamma_ramp_upload_buffer_mapping_ +
                    gamma_ramp_upload_offset_bytes);
            const reg::DC_LUT_PWL_DATA* gamma_ramp_pwl = gamma_ramp_pwl_rgb();
            for (size_t i = 0; i < 128 * 3; ++i) {
              reg::DC_LUT_PWL_DATA& gamma_ramp_pwl_upload_buffer_entry =
                  gamma_ramp_pwl_upload_buffer[i];
              reg::DC_LUT_PWL_DATA gamma_ramp_pwl_entry = gamma_ramp_pwl[i];
              gamma_ramp_pwl_upload_buffer_entry.base =
                  gamma_ramp_pwl_entry.delta;
              gamma_ramp_pwl_upload_buffer_entry.delta =
                  gamma_ramp_pwl_entry.base;
            }
          } else {
            std::memcpy(
                gamma_ramp_upload_buffer_mapping_ +
                    gamma_ramp_upload_offset_bytes,
                use_pwl_gamma_ramp
                    ? static_cast<const void*>(gamma_ramp_pwl_rgb())
                    : static_cast<const void*>(gamma_ramp_256_entry_table()),
                gamma_ramp_size_bytes);
          }
          PushTransitionBarrier(gamma_ramp_buffer_.Get(),
                                gamma_ramp_buffer_state_,
                                D3D12_RESOURCE_STATE_COPY_DEST);
          gamma_ramp_buffer_state_ = D3D12_RESOURCE_STATE_COPY_DEST;
          SubmitBarriers();
          deferred_command_list_.D3DCopyBufferRegion(
              gamma_ramp_buffer_.Get(), gamma_ramp_offset_bytes,
              gamma_ramp_upload_buffer_.Get(), gamma_ramp_upload_offset_bytes,
              gamma_ramp_size_bytes);
          (use_pwl_gamma_ramp ? gamma_ramp_pwl_up_to_date_
                              : gamma_ramp_256_entry_table_up_to_date_) = true;
        }

        // Destination, source, and if bindful, gamma ramp.
        ui::d3d12::util::DescriptorCpuGpuHandlePair apply_gamma_descriptors[3];
        ui::d3d12::util::DescriptorCpuGpuHandlePair
            apply_gamma_descriptor_gamma_ramp;
        if (!RequestOneUseSingleViewDescriptors(
                bindless_resources_used_ ? 2 : 3, apply_gamma_descriptors)) {
          return false;
        }
        // Must not call anything that can change the descriptor heap from now
        // on!
        if (bindless_resources_used_) {
          apply_gamma_descriptor_gamma_ramp = GetSystemBindlessViewHandlePair(
              use_pwl_gamma_ramp ? SystemBindlessView::kGammaRampPWLSRV
                                 : SystemBindlessView::kGammaRampTableSRV);
        } else {
          apply_gamma_descriptor_gamma_ramp = apply_gamma_descriptors[2];
          WriteGammaRampSRV(use_pwl_gamma_ramp,
                            apply_gamma_descriptor_gamma_ramp.first);
        }

        ID3D12Resource* guest_output_resource =
            static_cast<
                ui::d3d12::D3D12Presenter::D3D12GuestOutputRefreshContext&>(
                context)
                .resource_uav_capable();

        if (use_fxaa) {
          fxaa_source_texture_submission_ = GetCurrentSubmission();
        }

        ID3D12Resource* apply_gamma_dest =
            use_fxaa ? fxaa_source_texture_.Get() : guest_output_resource;
        D3D12_RESOURCE_STATES apply_gamma_dest_initial_state =
            use_fxaa ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE
                     : ui::d3d12::D3D12Presenter::kGuestOutputInternalState;
        static_cast<ui::d3d12::D3D12Presenter::D3D12GuestOutputRefreshContext&>(
            context)
            .resource_uav_capable();
        PushTransitionBarrier(apply_gamma_dest, apply_gamma_dest_initial_state,
                              D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        // From now on, even in case of failure, apply_gamma_dest must be
        // transitioned back to apply_gamma_dest_initial_state!
        D3D12_UNORDERED_ACCESS_VIEW_DESC apply_gamma_dest_uav_desc;
        apply_gamma_dest_uav_desc.Format =
            use_fxaa ? kFxaaSourceTextureFormat
                     : ui::d3d12::D3D12Presenter::kGuestOutputFormat;
        apply_gamma_dest_uav_desc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        apply_gamma_dest_uav_desc.Texture2D.MipSlice = 0;
        apply_gamma_dest_uav_desc.Texture2D.PlaneSlice = 0;
        device->CreateUnorderedAccessView(apply_gamma_dest, nullptr,
                                          &apply_gamma_dest_uav_desc,
                                          apply_gamma_descriptors[0].first);

        device->CreateShaderResourceView(swap_texture_resource,
                                         &swap_texture_srv_desc,
                                         apply_gamma_descriptors[1].first);

        PushTransitionBarrier(gamma_ramp_buffer_.Get(),
                              gamma_ramp_buffer_state_,
                              D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        gamma_ramp_buffer_state_ =
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;

        deferred_command_list_.D3DSetComputeRootSignature(
            apply_gamma_root_signature_.Get());
        ApplyGammaConstants apply_gamma_constants;
        apply_gamma_constants.size[0] = uint32_t(swap_texture_desc.Width);
        apply_gamma_constants.size[1] = uint32_t(swap_texture_desc.Height);
        deferred_command_list_.D3DSetComputeRoot32BitConstants(
            UINT(ApplyGammaRootParameter::kConstants),
            sizeof(apply_gamma_constants) / sizeof(uint32_t),
            &apply_gamma_constants, 0);
        deferred_command_list_.D3DSetComputeRootDescriptorTable(
            UINT(ApplyGammaRootParameter::kDestination),
            apply_gamma_descriptors[0].second);
        deferred_command_list_.D3DSetComputeRootDescriptorTable(
            UINT(ApplyGammaRootParameter::kSource),
            apply_gamma_descriptors[1].second);
        deferred_command_list_.D3DSetComputeRootDescriptorTable(
            UINT(ApplyGammaRootParameter::kRamp),
            apply_gamma_descriptor_gamma_ramp.second);
        ID3D12PipelineState* apply_gamma_pipeline;
        if (use_pwl_gamma_ramp) {
          apply_gamma_pipeline = use_fxaa
                                     ? apply_gamma_pwl_fxaa_luma_pipeline_.Get()
                                     : apply_gamma_pwl_pipeline_.Get();
        } else {
          apply_gamma_pipeline =
              use_fxaa ? apply_gamma_table_fxaa_luma_pipeline_.Get()
                       : apply_gamma_table_pipeline_.Get();
        }
        SetExternalPipeline(apply_gamma_pipeline);
        SubmitBarriers();
        uint32_t group_count_x = (uint32_t(swap_texture_desc.Width) + 15) / 16;
        uint32_t group_count_y = (uint32_t(swap_texture_desc.Height) + 7) / 8;
        deferred_command_list_.D3DDispatch(group_count_x, group_count_y, 1);

        // Apply FXAA.
        if (use_fxaa) {
          // Destination and source.
          ui::d3d12::util::DescriptorCpuGpuHandlePair fxaa_descriptors[2];
          if (!RequestOneUseSingleViewDescriptors(
                  uint32_t(xe::countof(fxaa_descriptors)), fxaa_descriptors)) {
            // Failed to obtain descriptors for FXAA - just copy after gamma
            // ramp application without applying FXAA.
            PushTransitionBarrier(apply_gamma_dest,
                                  D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                  D3D12_RESOURCE_STATE_COPY_SOURCE);
            PushTransitionBarrier(
                guest_output_resource,
                ui::d3d12::D3D12Presenter::kGuestOutputInternalState,
                D3D12_RESOURCE_STATE_COPY_DEST);
            SubmitBarriers();
            deferred_command_list_.D3DCopyResource(guest_output_resource,
                                                   apply_gamma_dest);
            PushTransitionBarrier(apply_gamma_dest,
                                  D3D12_RESOURCE_STATE_COPY_SOURCE,
                                  apply_gamma_dest_initial_state);
            PushTransitionBarrier(
                guest_output_resource, D3D12_RESOURCE_STATE_COPY_DEST,
                ui::d3d12::D3D12Presenter::kGuestOutputInternalState);
            return false;
          } else {
            assert_true(apply_gamma_dest_initial_state ==
                        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            PushTransitionBarrier(apply_gamma_dest,
                                  D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                  apply_gamma_dest_initial_state);
            PushTransitionBarrier(
                guest_output_resource,
                ui::d3d12::D3D12Presenter::kGuestOutputInternalState,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            // From now on, even in case of failure, guest_output_resource must
            // be transitioned back to kGuestOutputInternalState!
            deferred_command_list_.D3DSetComputeRootSignature(
                fxaa_root_signature_.Get());
            FxaaConstants fxaa_constants;
            fxaa_constants.size[0] = uint32_t(swap_texture_desc.Width);
            fxaa_constants.size[1] = uint32_t(swap_texture_desc.Height);
            fxaa_constants.size_inv[0] = 1.0f / float(fxaa_constants.size[0]);
            fxaa_constants.size_inv[1] = 1.0f / float(fxaa_constants.size[1]);
            deferred_command_list_.D3DSetComputeRoot32BitConstants(
                UINT(FxaaRootParameter::kConstants),
                sizeof(fxaa_constants) / sizeof(uint32_t), &fxaa_constants, 0);
            D3D12_UNORDERED_ACCESS_VIEW_DESC fxaa_dest_uav_desc;
            fxaa_dest_uav_desc.Format =
                ui::d3d12::D3D12Presenter::kGuestOutputFormat;
            fxaa_dest_uav_desc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            fxaa_dest_uav_desc.Texture2D.MipSlice = 0;
            fxaa_dest_uav_desc.Texture2D.PlaneSlice = 0;
            device->CreateUnorderedAccessView(guest_output_resource, nullptr,
                                              &fxaa_dest_uav_desc,
                                              fxaa_descriptors[0].first);
            deferred_command_list_.D3DSetComputeRootDescriptorTable(
                UINT(FxaaRootParameter::kDestination),
                fxaa_descriptors[0].second);
            D3D12_SHADER_RESOURCE_VIEW_DESC fxaa_source_srv_desc;
            fxaa_source_srv_desc.Format = kFxaaSourceTextureFormat;
            fxaa_source_srv_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            fxaa_source_srv_desc.Shader4ComponentMapping =
                D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            fxaa_source_srv_desc.Texture2D.MostDetailedMip = 0;
            fxaa_source_srv_desc.Texture2D.MipLevels = 1;
            fxaa_source_srv_desc.Texture2D.PlaneSlice = 0;
            fxaa_source_srv_desc.Texture2D.ResourceMinLODClamp = 0.0f;
            device->CreateShaderResourceView(fxaa_source_texture_.Get(),
                                             &fxaa_source_srv_desc,
                                             fxaa_descriptors[1].first);
            deferred_command_list_.D3DSetComputeRootDescriptorTable(
                UINT(FxaaRootParameter::kSource), fxaa_descriptors[1].second);
            SetExternalPipeline(swap_post_effect == SwapPostEffect::kFxaaExtreme
                                    ? fxaa_extreme_pipeline_.Get()
                                    : fxaa_pipeline_.Get());
            SubmitBarriers();
            deferred_command_list_.D3DDispatch(group_count_x, group_count_y, 1);
            PushTransitionBarrier(
                guest_output_resource, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                ui::d3d12::D3D12Presenter::kGuestOutputInternalState);
          }
        } else {
          assert_true(apply_gamma_dest_initial_state ==
                      ui::d3d12::D3D12Presenter::kGuestOutputInternalState);
          PushTransitionBarrier(apply_gamma_dest,
                                D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                apply_gamma_dest_initial_state);
        }

        // Need to submit all the commands before giving the image back to the
        // presenter so it can submit its own commands for displaying it to the
        // queue.
        SubmitBarriers();
        EndSubmission(true);
        return true;
      });

  // End the frame even if did not present for any reason (the image refresher
  // was not called), to prevent leaking per-frame resources.
  EndSubmission(true);
}

void D3D12CommandProcessor::GvBeforeGuestFence() {
  GvBeforeGuestWrite();
  if (cvars::gv_readback_resolve_at_fence && !gv_readback_pending_.empty()) {
    const uint64_t last = gv_readback_pending_.back().submission;
    if (last < GetCurrentSubmission()) {
      CheckSubmissionCompletion(last);
      GvPumpReadbacks();
    } else if (AwaitAllQueueOperationsCompletion()) {
      GvPumpReadbacks();
    }
    return;
  }
  if (!gv_exports_pending_ || cvars::gv_readback_memexport_mode < 2) {
    return;
  }
  if (cvars::gv_readback_memexport_mode == 3) {
    if (gv_fenced_export_submission_ < GetCurrentSubmission()) {
      CheckSubmissionCompletion(gv_fenced_export_submission_);
    }
    GvPumpReadbacks();
    gv_fenced_export_submission_ = gv_last_export_submission_;
    return;
  }
  if (gv_last_export_submission_ < GetCurrentSubmission()) {
    CheckSubmissionCompletion(gv_last_export_submission_);
    GvPumpReadbacks();
  } else if (AwaitAllQueueOperationsCompletion()) {
    GvPumpReadbacks();
  }
}

void D3D12CommandProcessor::OnPrimaryBufferEnd() {
  if (!gv_readback_pending_.empty()) {
    completion_timeline_->UpdateCompletedSubmission();
    GvPumpReadbacks();
  }
  // Pump any completed resolves now since the guest is likely about to poll.
  PumpQueryResolves();
  PumpPendingRetire();

  if (cvars::d3d12_submit_on_primary_buffer_end && submission_open_ &&
      CanEndSubmissionImmediately()) {
    EndSubmission(false);
  }
}

Shader* D3D12CommandProcessor::LoadShader(xenos::ShaderType shader_type,
                                          uint32_t guest_address,
                                          const uint32_t* host_address,
                                          uint32_t dword_count) {
  return pipeline_cache_->LoadShader(shader_type, host_address, dword_count);
}

namespace {
// "A1B2...,C3D4..." -> hashes (spaces and 0x allowed); bad words are skipped.
std::mutex gv_resolves_mutex;
std::map<std::string, uint64_t> gv_resolves;  // description -> count

// Sequence trace: once the gv_dump_resolve trigger fires, the next draws and resolves in order.
std::vector<std::string> gv_seq;
uint32_t gv_seq_left = 0;
void GvSeqAdd(std::string line) {
  if (!gv_seq_left) return;
  gv_seq.push_back(std::move(line));
  if (--gv_seq_left == 0) {
    std::string text;
    for (const auto& l : gv_seq) text += l + "\n";
    FILE* f = xe::filesystem::OpenFile(xe::filesystem::GetUserFolder() / "gv_sequence.txt", "wb");
    if (f) {
      std::fwrite(text.data(), 1, text.size(), f);
      std::fclose(f);
    }
    gv_seq.clear();
  }
}

bool gv_after_marker_ps = false;
// GPU-side probe: shared memory of the trigger draw's texture 0, copied on the GPU and saved once it is done.
ID3D12Resource* gv_probe_buffer = nullptr;
uint64_t gv_probe_submission = 0;
uint32_t gv_probe_size = 0;
bool gv_probe_pending = false;
struct GvProbe {
  ID3D12Resource* buffer;
  uint32_t size;
  uint64_t submission;
  std::string name;
};
std::vector<GvProbe> gv_probes;
uint32_t gv_probe_resolves_left = 0;
uint32_t gv_probe_watch[2] = {};
uint32_t gv_probe_counter = 0;

std::string GvFetchText(const RegisterFile& regs) {
  std::string t;
  for (uint32_t i = 0; i < 4; ++i) {
    xenos::xe_gpu_texture_fetch_t f = regs.GetTextureFetch(i);
    t += fmt::format(" | tf{} type {} fmt {} base {:08X} {}x{} pitch {} tiled {} endian {} swz {:03X} sign {}{}{}{} "
                     "exp {}",
                     i, uint32_t(f.type), uint32_t(f.format), uint32_t(f.base_address) << 12,
                     uint32_t(f.size_2d.width) + 1, uint32_t(f.size_2d.height) + 1, uint32_t(f.pitch) << 5,
                     uint32_t(f.tiled), uint32_t(f.endianness), uint32_t(f.swizzle), uint32_t(f.sign_x),
                     uint32_t(f.sign_y), uint32_t(f.sign_z), uint32_t(f.sign_w), int32_t(f.exp_adjust));
  }
  return t;
}

std::vector<uint64_t> GvParseHashList(const std::string& text) {
  std::vector<uint64_t> out;
  size_t i = 0;
  while (i < text.size()) {
    size_t j = text.find(',', i);
    if (j == std::string::npos) j = text.size();
    std::string w = text.substr(i, j - i);
    w.erase(std::remove_if(w.begin(), w.end(), [](char c) { return c == ' ' || c == '	'; }), w.end());
    if (!w.empty()) {
      char* end = nullptr;
      uint64_t v = std::strtoull(w.c_str(), &end, 16);
      if (end && *end == 0) out.push_back(v);
    }
    i = j + 1;
  }
  if (!out.empty()) XELOGI("Game Vault: skipping draws of {} shader(s) (d3d12_skip_*_shader)", out.size());
  return out;
}
}  // namespace

// Called by the render target cache for the Game Vault sequence trace.
bool GvSeqActive() { return gv_seq_left != 0; }
void GvSeqAddPublic(std::string line) { GvSeqAdd(std::move(line)); }
std::string GvRtKeyText(uint32_t k) {
  if (!k) return "none";
  return fmt::format("[base {} pitch {} {} fmt {} msaa {}]", k & 0x7FF, (k >> 11) & 0xFF,
                     ((k >> 21) & 1) ? "depth" : "color", (k >> 22) & 0xF, (k >> 19) & 3);
}

bool GvProbeArmed() { return gv_probe_resolves_left != 0; }
void GvProbeAddPending(ID3D12Resource* buffer, uint32_t size, uint64_t submission, std::string name) {
  gv_probes.push_back({buffer, size, submission, std::move(name)});
}
uint32_t GvProbeNextIndex() { return gv_probe_counter++; }

void D3D12CommandProcessor::GvProbeQueue(const std::string& name, uint32_t base, uint32_t size) {
  D3D12_RESOURCE_DESC desc;
  ui::d3d12::util::FillBufferResourceDesc(desc, size, D3D12_RESOURCE_FLAG_NONE);
  ID3D12Resource* buffer = nullptr;
  if (FAILED(GetD3D12Provider().GetDevice()->CreateCommittedResource(
          &ui::d3d12::util::kHeapPropertiesReadback, D3D12_HEAP_FLAG_NONE, &desc,
          D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&buffer)))) {
    return;
  }
  if (!BeginSubmission(true)) {
    buffer->Release();
    return;
  }
  shared_memory_->UseAsCopySource();
  SubmitBarriers();
  deferred_command_list_.D3DCopyBufferRegion(buffer, 0, shared_memory_->GetBuffer(), base, size);
  gv_probes.push_back({buffer, size, GetCurrentSubmission(), name});
}

// Game Vault: the pixel shader translated for the texture setup of this draw (Modification::pixel.gv_texture_setup).
static void GvApplyTextureSetup(const D3D12Shader* pixel_shader, TextureCache& texture_cache,
                                DxbcShaderTranslator::Modification& modification, bool guessed = false) {
  if (!pixel_shader || !cvars::gv_static_texture_setup || pixel_shader->texture_bindings().empty()) {
    return;
  }
  // The same shader and nothing it reads has changed: the same setup.
  static const D3D12Shader* gv_last_shader = nullptr;
  static uint32_t gv_last_mask = 0, gv_last_slot = 0;
  static uint64_t gv_last_hash = 0;
  uint32_t& gv_changed = texture_cache.gv_fetch_changed_[TextureCache::kGvSetup];
  if (!guessed && pixel_shader == gv_last_shader && pixel_shader->ucode_data_hash() == gv_last_hash &&
      !(gv_changed & gv_last_mask)) {
    modification.pixel.gv_texture_setup = gv_last_slot;
    return;
  }
  DxbcShaderTranslator::GvTextureSetup gv_setup;
  for (const Shader::TextureBinding& binding : pixel_shader->texture_bindings()) {
    uint32_t index = binding.fetch_constant;
    if (index >= 32 || (gv_setup.mask & (uint32_t(1) << index))) {
      continue;
    }
    gv_setup.mask |= uint32_t(1) << index;
    texture_cache.GvSignsAndScaleFromFetchConstant(index, gv_setup.signs[index], gv_setup.integer_scale_bits[index]);
  }
  // The last setup and slot per shader (GPU thread only), so the shared list is looked at only on a change.
  struct GvLastSetup {
    DxbcShaderTranslator::GvTextureSetup setup;
    uint32_t slot = 0;
  };
  static std::unordered_map<uint64_t, GvLastSetup> gv_last_setups;
  if (guessed) {
    // Look-ahead: the fetch constants may not be the draw's yet - never take a slot for a new setup.
    modification.pixel.gv_texture_setup =
        DxbcShaderTranslator::GvTextureSetupSlot(pixel_shader->ucode_data_hash(), gv_setup, false);
    return;
  }
  GvLastSetup& last = gv_last_setups[pixel_shader->ucode_data_hash()];
  if (last.setup.mask == 0 || !(last.setup == gv_setup)) {
    last.setup = gv_setup;
    last.slot = DxbcShaderTranslator::GvTextureSetupSlot(pixel_shader->ucode_data_hash(), gv_setup);
  }
  modification.pixel.gv_texture_setup = last.slot;
  gv_last_shader = pixel_shader;
  gv_last_hash = pixel_shader->ucode_data_hash();
  gv_last_mask = gv_setup.mask;
  gv_last_slot = last.slot;
  gv_changed = 0;
}

bool D3D12CommandProcessor::GvDryDraw(xenos::PrimitiveType primitive_type, uint32_t index_count) {
  // The parts of IssueDraw that decide the pipeline, and nothing else: no render target update (no transfers), no
  // binding, no drawing. Ends with ConfigurePipeline in look-ahead mode, which only queues a new pipeline.
  const RegisterFile& regs = *register_file_;
  if (++gv_dry_draws_ > 20000 || std::chrono::steady_clock::now() > gv_dry_deadline_ ||
      pipeline_cache_->GvLookAheadFound() >= 96) {
    gv_dry_stop_ = true;
    return true;
  }
  xenos::EdramMode edram_mode = regs.Get<reg::RB_MODECONTROL>().edram_mode;
  if (edram_mode == xenos::EdramMode::kCopy) {
    return true;
  }
  if (cvars::gv_skip_depth_only_draws && edram_mode == xenos::EdramMode::kDepthOnly) {
    return true;
  }
  if (regs.Get<reg::RB_SURFACE_INFO>().surface_pitch == 0) {
    return true;
  }
  auto vertex_shader = static_cast<D3D12Shader*>(active_vertex_shader());
  if (!vertex_shader) {
    return true;
  }
  static const std::vector<uint64_t> gv_skip_vs = GvParseHashList(cvars::d3d12_skip_vertex_shader);
  static const std::vector<uint64_t> gv_skip_ps = GvParseHashList(cvars::d3d12_skip_pixel_shader);
  if (!gv_skip_vs.empty() &&
      std::find(gv_skip_vs.begin(), gv_skip_vs.end(), vertex_shader->ucode_data_hash()) != gv_skip_vs.end()) {
    return true;
  }
  pipeline_cache_->AnalyzeShaderUcode(*vertex_shader);
  const bool memexport_used_vertex = vertex_shader->memexport_eM_written() != 0;
  bool primitive_polygonal = draw_util::IsPrimitivePolygonal(regs);
  bool is_rasterization_done = draw_util::IsRasterizationPotentiallyDone(regs, primitive_polygonal);
  D3D12Shader* pixel_shader = nullptr;
  if (is_rasterization_done) {
    if (edram_mode == xenos::EdramMode::kColorDepth) {
      pixel_shader = static_cast<D3D12Shader*>(active_pixel_shader());
      if (pixel_shader) {
        pipeline_cache_->AnalyzeShaderUcode(*pixel_shader);
        if (!draw_util::IsPixelShaderNeededWithRasterization(*pixel_shader, regs)) {
          pixel_shader = nullptr;
        }
      }
    }
  } else if (!memexport_used_vertex) {
    return true;
  }
  if (pixel_shader && !gv_skip_ps.empty() &&
      std::find(gv_skip_ps.begin(), gv_skip_ps.end(), pixel_shader->ucode_data_hash()) != gv_skip_ps.end()) {
    return true;
  }
  PrimitiveProcessor::ProcessingResult primitive_processing_result;
  if (!primitive_processor_->Process(primitive_processing_result) ||
      !primitive_processing_result.host_draw_vertex_count) {
    return true;
  }
  reg::RB_DEPTHCONTROL normalized_depth_control = draw_util::GetNormalizedDepthControl(regs);
  uint32_t normalized_color_mask =
      pixel_shader ? draw_util::GetNormalizedColorMask(regs, pixel_shader->writes_color_targets()) : 0;
  draw_util::HostDepthPolygonOffset host_depth_polygon_offset;
  bool apply_host_depth_polygon_offset =
      pixel_shader && !pixel_shader->writes_depth() &&
      render_target_cache_->GetPath() == RenderTargetCache::Path::kHostRenderTargets &&
      draw_util::GetHostDepthPolygonOffsetIfNeeded(regs, primitive_polygonal, normalized_depth_control,
                                                   normalized_color_mask, host_depth_polygon_offset);
  uint32_t ps_param_gen_pos = UINT32_MAX;
  uint32_t interpolator_mask =
      pixel_shader ? (vertex_shader->writes_interpolators() &
                      pixel_shader->GetInterpolatorInputMask(regs.Get<reg::SQ_PROGRAM_CNTL>(),
                                                             regs.Get<reg::SQ_CONTEXT_MISC>(), ps_param_gen_pos))
                   : 0;
  DxbcShaderTranslator::Modification vertex_shader_modification =
      pipeline_cache_->GetCurrentVertexShaderModification(
          *vertex_shader, primitive_processing_result.host_vertex_shader_type, interpolator_mask);
  DxbcShaderTranslator::Modification pixel_shader_modification =
      pixel_shader ? pipeline_cache_->GetCurrentPixelShaderModification(*pixel_shader, interpolator_mask,
                                                                         ps_param_gen_pos, normalized_depth_control,
                                                                         apply_host_depth_polygon_offset)
                   : DxbcShaderTranslator::Modification(0);
  vertex_shader_modification.vertex.gv_shared_memory_uav =
      pixel_shader && pixel_shader->memexport_eM_written() && !vertex_shader->memexport_eM_written();
  GvApplyTextureSetup(pixel_shader, *texture_cache_, pixel_shader_modification, true);
  uint32_t formats[1 + xenos::kMaxColorRenderTargets];
  uint32_t bits = render_target_cache_->GvDryPredict(is_rasterization_done, normalized_depth_control,
                                                     normalized_color_mask, formats);
  auto* vertex_shader_translation = static_cast<D3D12Shader::D3D12Translation*>(
      vertex_shader->GetOrCreateTranslation(vertex_shader_modification.value));
  auto* pixel_shader_translation =
      pixel_shader ? static_cast<D3D12Shader::D3D12Translation*>(
                         pixel_shader->GetOrCreateTranslation(pixel_shader_modification.value))
                   : nullptr;
  void* pipeline_handle;
  ID3D12RootSignature* root_signature;
  pipeline_cache_->ConfigurePipeline(vertex_shader_translation, pixel_shader_translation, primitive_processing_result,
                                     normalized_depth_control, normalized_color_mask,
                                     apply_host_depth_polygon_offset, bits, formats, &pipeline_handle,
                                     &root_signature);
  return true;
}

void D3D12CommandProcessor::GvLookAhead() {
  const auto t0 = std::chrono::steady_clock::now();
  // What the look-ahead changes, put back after it.
  static std::vector<uint32_t> saved_registers;
  saved_registers.assign(std::begin(register_file_->values), std::end(register_file_->values));
  const RingBuffer saved_reader = reader_;
  Shader* const saved_vertex_shader = active_vertex_shader_;
  Shader* const saved_pixel_shader = active_pixel_shader_;
  const uint64_t saved_bin_select = bin_select_, saved_bin_mask = bin_mask_;
  // This buffer first, then the ones it was called from, down to the main ring (as far as the game has written).
  std::vector<RingBuffer> levels;
  levels.push_back(reader_);
  for (size_t i = gv_reader_stack_.size(); i-- > 0;) {
    levels.push_back(*gv_reader_stack_[i]);
  }
  const uint32_t write_index = write_ptr_index_.load();
  if (write_index != 0xBAADF00D && write_index * sizeof(uint32_t) < levels.back().capacity()) {
    levels.back().set_write_offset(write_index * sizeof(uint32_t));
  }
  const size_t stack_size = gv_reader_stack_.size();

  render_target_cache_->GvDryBegin();
  pipeline_cache_->GvLookAheadBegin();
  gv_dry_ = true;
  gv_dry_stop_ = false;
  gv_dry_draws_ = 0;
  gv_dry_deadline_ = t0 + std::chrono::milliseconds(25);
  uint32_t packets = 0;
  for (RingBuffer& level : levels) {
    reader_ = level;
    while (!gv_dry_stop_ && reader_.read_count()) {
      if (!ExecutePacket() || ++packets > 400000) {
        gv_dry_stop_ = true;
      }
    }
    if (gv_dry_stop_) {
      break;
    }
  }
  gv_dry_ = false;
  gv_dry_stop_ = false;
  const uint32_t found = pipeline_cache_->GvLookAheadEnd();

  gv_reader_stack_.resize(stack_size);
  reader_ = saved_reader;
  std::memcpy(register_file_->values, saved_registers.data(), sizeof(register_file_->values));
  active_vertex_shader_ = saved_vertex_shader;
  active_pixel_shader_ = saved_pixel_shader;
  bin_select_ = saved_bin_select;
  bin_mask_ = saved_bin_mask;
  // Everything taken from the registers is looked at again.
  cbuffer_binding_system_.up_to_date = false;
  cbuffer_binding_float_vertex_.up_to_date = false;
  cbuffer_binding_float_pixel_.up_to_date = false;
  cbuffer_binding_bool_loop_.up_to_date = false;
  cbuffer_binding_fetch_.up_to_date = false;
  texture_cache_->TextureFetchConstantsWritten(0, 31);

  gv_lookahead_runs_++;
  gv_lookahead_total_ += found;
  static uint32_t logged = 0;
  if (logged < 300) {
    ++logged;
    XELOGI("Game Vault: look-ahead {}: {} new pipelines for the coming draws ({} draws, {} packets read, {} us)",
           gv_lookahead_runs_, found, gv_dry_draws_, packets,
           std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count());
  }
}

bool D3D12CommandProcessor::IssueDraw(xenos::PrimitiveType primitive_type,
                                      uint32_t index_count,
                                      IndexBufferInfo* index_buffer_info,
                                      bool major_mode_explicit) {
  if (gv_dry_) {
    return GvDryDraw(primitive_type, index_count);
  }
  uint64_t gv_t = xe::gv_perf::DrawStart();
  // Game Vault: a game that draws on and on without a swap (Forza Horizon while
  // it loads) filled the 8 MB of the command list, and the next command was
  // written behind it (two crashes of one player looked up, 12-27). Submitted between
  // two draws when half full.
  if (submission_open_ &&
      deferred_command_list_.GvRecordedBytes() >=
          size_t(std::clamp(cvars::gv_command_list_split_kb, 16, 6144)) * 1024) {
    static uint32_t gv_splits = 0;
    if (++gv_splits <= 5 || !(gv_splits % 1000)) {
      XELOGI("Game Vault: command list at {} KB without a swap: submitted early ({} times so far)",
             deferred_command_list_.GvRecordedBytes() >> 10, gv_splits);
    }
    EndSubmission(false);
  }
  if (cvars::gv_replay_thread && cvars::async_shader_compilation &&
      submission_open_) {
    // Everything recorded so far is complete.
    if (deferred_command_list_.GvReplayActive()) {
      deferred_command_list_.GvReplayPublish();
    } else if (command_allocator_writable_first_) {
      ID3D12CommandAllocator* gv_allocator =
          command_allocator_writable_first_->command_allocator;
      gv_allocator->Reset();
      command_list_->Reset(gv_allocator, nullptr);
      deferred_command_list_.GvReplayBegin(command_list_, command_list_1_,
                                           command_list_2_);
    }
  }
#if XE_GPU_FINE_GRAINED_DRAW_SCOPES
  SCOPE_profile_cpu_f("gpu");
#endif  // XE_GPU_FINE_GRAINED_DRAW_SCOPES

  ID3D12Device* device = GetD3D12Provider().GetDevice();
  const RegisterFile& regs = *register_file_;

  xenos::EdramMode edram_mode = regs.Get<reg::RB_MODECONTROL>().edram_mode;
  if (edram_mode == xenos::EdramMode::kCopy) {
    // Special copy handling.
    bool copied = IssueCopy();
    HangLocatorStep("copy", 0, 0, 0, 0);
    return copied;
  }

  if (cvars::gv_skip_depth_only_draws && edram_mode == xenos::EdramMode::kDepthOnly) {
    return true;
  }
  if (regs.Get<reg::RB_SURFACE_INFO>().surface_pitch == 0) {
    // Doesn't actually draw.
    // TODO(Triang3l): Do something so memexport still works in this case maybe?
    // Unlikely that zero would even really be legal though.
    return true;
  }

  // Vertex shader analysis.
  auto vertex_shader = static_cast<D3D12Shader*>(active_vertex_shader());
  if (!vertex_shader) {
    // Always need a vertex shader.
    return false;
  }
  static const std::vector<uint64_t> gv_skip_vs = GvParseHashList(cvars::d3d12_skip_vertex_shader);
  static const std::vector<uint64_t> gv_skip_ps = GvParseHashList(cvars::d3d12_skip_pixel_shader);
  if (!gv_skip_vs.empty() &&
      std::find(gv_skip_vs.begin(), gv_skip_vs.end(), vertex_shader->ucode_data_hash()) != gv_skip_vs.end()) {
    return true;
  }
  static const std::vector<uint64_t> gv_log_vs = GvParseHashList(cvars::gv_log_draw_vs);
  if (!gv_log_vs.empty()) {
    auto it = std::find(gv_log_vs.begin(), gv_log_vs.end(), vertex_shader->ucode_data_hash());
    if (it != gv_log_vs.end()) {
      static uint32_t gv_log_counts[64] = {};
      uint32_t& n = gv_log_counts[(it - gv_log_vs.begin()) & 63];
      if (n < 4 || n % 2000 == 0) {
        auto f = [&](uint32_t reg) { return xe::memory::Reinterpret<float>(regs[reg]); };
        XELOGI(
            "GVDRAW vs={:016X} n={} vport xs={} xo={} ys={} yo={} zs={} zo={} vte={:08X} depthctl={:08X} "
            "clipcntl={:08X} sumode={:08X} depthinfo={:08X} surf={:08X} modectl={:08X} "
            "scissor={:08X}/{:08X} winoff={:08X}",
            vertex_shader->ucode_data_hash(), n, f(XE_GPU_REG_PA_CL_VPORT_XSCALE), f(XE_GPU_REG_PA_CL_VPORT_XOFFSET),
            f(XE_GPU_REG_PA_CL_VPORT_YSCALE), f(XE_GPU_REG_PA_CL_VPORT_YOFFSET), f(XE_GPU_REG_PA_CL_VPORT_ZSCALE),
            f(XE_GPU_REG_PA_CL_VPORT_ZOFFSET), regs[XE_GPU_REG_PA_CL_VTE_CNTL], regs[XE_GPU_REG_RB_DEPTHCONTROL],
            regs[XE_GPU_REG_PA_CL_CLIP_CNTL], regs[XE_GPU_REG_PA_SU_SC_MODE_CNTL], regs[XE_GPU_REG_RB_DEPTH_INFO],
            regs[XE_GPU_REG_RB_SURFACE_INFO], regs[XE_GPU_REG_RB_MODECONTROL],
            regs[XE_GPU_REG_PA_SC_WINDOW_SCISSOR_TL], regs[XE_GPU_REG_PA_SC_WINDOW_SCISSOR_BR],
            regs[XE_GPU_REG_PA_SC_WINDOW_OFFSET]);
      }
      ++n;
    }
  }
  pipeline_cache_->AnalyzeShaderUcode(*vertex_shader);

  const bool memexport_used_vertex = vertex_shader->memexport_eM_written() != 0;

  // Pixel shader analysis.
  bool primitive_polygonal = draw_util::IsPrimitivePolygonal(regs);
  bool is_rasterization_done =
      draw_util::IsRasterizationPotentiallyDone(regs, primitive_polygonal);
  D3D12Shader* pixel_shader = nullptr;
  if (is_rasterization_done) {
    // See xenos::EdramMode for explanation why the pixel shader is only used
    // when it's kColorDepth here.
    if (edram_mode == xenos::EdramMode::kColorDepth) {
      pixel_shader = static_cast<D3D12Shader*>(active_pixel_shader());
      if (pixel_shader) {
        pipeline_cache_->AnalyzeShaderUcode(*pixel_shader);
        if (!draw_util::IsPixelShaderNeededWithRasterization(*pixel_shader,
                                                             regs)) {
          pixel_shader = nullptr;
        }
      }
    }
  } else {
    // Disabling pixel shader for this case is also required by the pipeline
    // cache.
    if (!memexport_used_vertex) {
      // This draw has no effect.
      return true;
    }
  }

  if (pixel_shader && !gv_skip_ps.empty() &&
      std::find(gv_skip_ps.begin(), gv_skip_ps.end(), pixel_shader->ucode_data_hash()) != gv_skip_ps.end()) {
    return true;
  }
  if (cvars::d3d12_log_draw_pairs) {
    // Every pair once with its first draw's state, plus how many draws used it; LocalState\gv_draw_pairs.txt is
    // rewritten every 5 s (the main log loses its tail when the app is stopped).
    struct GvPair {
      std::string first;
      uint64_t draws = 0, vertices = 0;
      uint32_t order = 0;
    };
    static std::mutex gv_pairs_mutex;
    static std::map<std::pair<uint64_t, uint64_t>, GvPair> gv_pairs;
    static auto gv_pairs_written = std::chrono::steady_clock::now();
    uint64_t ps_hash = pixel_shader ? pixel_shader->ucode_data_hash() : 0;
    std::lock_guard<std::mutex> lock(gv_pairs_mutex);
    GvPair& pair = gv_pairs[{vertex_shader->ucode_data_hash(), ps_hash}];
    if (pair.draws++ == 0) {
      auto depth = regs.Get<reg::RB_DEPTHCONTROL>();
      auto color_info = regs.Get<reg::RB_COLOR_INFO>();
      auto depth_info = regs.Get<reg::RB_DEPTH_INFO>();
      pair.order = uint32_t(gv_pairs.size());
      pair.first = fmt::format(
          "prim {} count {} z_enable {} z_write {} zfunc {} stencil {} blend {:08X} cmask {:08X} rt0 base {} fmt {} "
          "depth base {} fmt {} pitch {} msaa {} cull {:08X}",
          uint32_t(primitive_type), index_count, uint32_t(depth.z_enable), uint32_t(depth.z_write_enable),
          uint32_t(depth.zfunc), uint32_t(depth.stencil_enable), regs[XE_GPU_REG_RB_BLENDCONTROL0],
          regs[XE_GPU_REG_RB_COLOR_MASK], uint32_t(color_info.color_base), uint32_t(color_info.color_format),
          uint32_t(depth_info.depth_base), uint32_t(depth_info.depth_format),
          uint32_t(regs.Get<reg::RB_SURFACE_INFO>().surface_pitch),
          uint32_t(regs.Get<reg::RB_SURFACE_INFO>().msaa_samples), regs[XE_GPU_REG_PA_SU_SC_MODE_CNTL]) + GvFetchText(regs);
    }
    pair.vertices += index_count;
    auto now = std::chrono::steady_clock::now();
    if (now - gv_pairs_written > std::chrono::seconds(5)) {
      gv_pairs_written = now;
      std::string text;
      for (const auto& [key, value] : gv_pairs) {
        text += fmt::format("#{:03} VS {:016X} PS {:016X} draws {} vertices {} | {}\n", value.order, key.first,
                            key.second, value.draws, value.vertices, value.first);
      }
      text += GvTextureLoadsText();
      {
        std::lock_guard<std::mutex> rlock(gv_resolves_mutex);
        for (const auto& [desc, count] : gv_resolves) {
          text += fmt::format("resolve x{} | {}\n", count, desc);
        }
      }
      FILE* f = xe::filesystem::OpenFile(xe::filesystem::GetUserFolder() / "gv_draw_pairs.txt", "wb");
      if (f) {
        std::fwrite(text.data(), 1, text.size(), f);
        std::fclose(f);
      }
    }
  }

  if (!cvars::gv_seq_ps.empty() && pixel_shader) {
    static uint64_t seq_ps = 0;
    static uint32_t seq_at = 0, seq_seen = 0;
    static bool seq_parsed = false;
    if (!seq_parsed) {
      seq_parsed = true;
      unsigned long long h = 0;
      std::sscanf(cvars::gv_seq_ps.c_str(), "%llx,%u", &h, &seq_at);
      seq_ps = h;
    }
    bool gv_fire = false;
    if (pixel_shader->ucode_data_hash() == seq_ps) {
      ++seq_seen;
      if (seq_seen == seq_at) gv_fire = true;
      if ((seq_seen & 15) == 0) {
        std::error_code ec;
        auto trigger = xe::filesystem::GetUserFolder() / "gv_probe_now.txt";
        if (std::filesystem::exists(trigger, ec)) {
          std::filesystem::remove(trigger, ec);
          gv_fire = true;
        }
      }
    }
    if (gv_fire) {
      gv_seq_left = 9000;
      {
        xenos::xe_gpu_texture_fetch_t f0 = regs.GetTextureFetch(0);
        xenos::xe_gpu_texture_fetch_t f1 = regs.GetTextureFetch(1);
        uint32_t w = (uint32_t(f0.size_2d.width) + 32) & ~31u, h = (uint32_t(f0.size_2d.height) + 32) & ~31u;
        uint32_t one = w * h * 4;
        gv_probe_watch[0] = uint32_t(f0.base_address) << 12;
        gv_probe_watch[1] = uint32_t(f1.base_address) << 12;
        if (cvars::gv_probe_memory) {
          GvProbeQueue(fmt::format("p{:02}_composite_tf0", gv_probe_counter++), gv_probe_watch[0], one);
          GvProbeQueue(fmt::format("p{:02}_composite_tf1", gv_probe_counter++), gv_probe_watch[1], one);
          gv_probe_resolves_left = 6;
        }
      }
      // Also save what this draw's textures 0..2 hold in guest memory right now (tiled, as the game stored them).
      for (uint32_t i = 0; i < 3; ++i) {
        xenos::xe_gpu_texture_fetch_t f = regs.GetTextureFetch(i);
        uint32_t base = uint32_t(f.base_address) << 12;
        uint32_t w = (uint32_t(f.size_2d.width) + 32) & ~31u, h = (uint32_t(f.size_2d.height) + 32) & ~31u;
        const uint8_t* src = memory_->TranslatePhysical<const uint8_t*>(base);
        FILE* df = xe::filesystem::OpenFile(xe::filesystem::GetUserFolder() / fmt::format("gv_tex{}.bin", i), "wb");
        if (df && src) std::fwrite(src, 1, size_t(w) * h * 4, df);
        if (df) std::fclose(df);
      }
    }
  }
  if (!cvars::gv_skip_resolve_after_ps.empty() && pixel_shader) {
    static const uint64_t marker = std::strtoull(cvars::gv_skip_resolve_after_ps.c_str(), nullptr, 16);
    if (pixel_shader->ucode_data_hash() == marker) gv_after_marker_ps = true;
  }
  if (gv_seq_left) {
    auto depth = regs.Get<reg::RB_DEPTHCONTROL>();
    GvSeqAdd(fmt::format("DRAW VS {:016X} PS {:016X} prim {} count {} z {}{} f{} cmask {:08X} rt0 {} fmt {} surf {:08X} "
                         "modectl {:08X}",
                         vertex_shader->ucode_data_hash(), pixel_shader ? pixel_shader->ucode_data_hash() : 0,
                         uint32_t(primitive_type), index_count, uint32_t(depth.z_enable),
                         uint32_t(depth.z_write_enable), uint32_t(depth.zfunc), regs[XE_GPU_REG_RB_COLOR_MASK],
                         uint32_t(regs.Get<reg::RB_COLOR_INFO>().color_base),
                         uint32_t(regs.Get<reg::RB_COLOR_INFO>().color_format), regs[XE_GPU_REG_RB_SURFACE_INFO],
                         regs[XE_GPU_REG_RB_MODECONTROL]) +
             fmt::format(" colorctl {:08X} aref {}", regs[XE_GPU_REG_RB_COLORCONTROL],
                         regs.Get<float>(XE_GPU_REG_RB_ALPHA_REF)) +
             fmt::format(" tf0 {:08X} tf1 {:08X} tf2 {:08X}", uint32_t(regs.GetTextureFetch(0).base_address) << 12,
                         uint32_t(regs.GetTextureFetch(1).base_address) << 12,
                         uint32_t(regs.GetTextureFetch(2).base_address) << 12));
  }
  const bool memexport_used_pixel =
      pixel_shader && (pixel_shader->memexport_eM_written() != 0);
  const bool memexport_used = memexport_used_vertex || memexport_used_pixel;

  // Game Vault: memory export draws start on the GPU as soon as the last of them is recorded, so the wait for their
  // data is short and doesn't cover the rest of the frame.
  if (gv_exports_pending_ && !memexport_used_vertex && submission_open_ &&
      cvars::gv_readback_memexport_mode >= 2 && gv_last_export_submission_ == GetCurrentSubmission() &&
      CanEndSubmissionImmediately()) {
    EndSubmission(false);
  }
  if (!BeginSubmission(true)) {
    return false;
  }

  // Process primitives.
  PrimitiveProcessor::ProcessingResult primitive_processing_result;
  xe::gv_perf::DrawStage(0, gv_t);
  if (!primitive_processor_->Process(primitive_processing_result)) {
    return false;
  }
  if (!primitive_processing_result.host_draw_vertex_count) {
    // Nothing to draw.
    if (gv_seq_left) GvSeqAdd("   EXIT: no host vertices");
    return true;
  }

  reg::RB_DEPTHCONTROL normalized_depth_control =
      draw_util::GetNormalizedDepthControl(regs);
  uint32_t normalized_color_mask =
      pixel_shader ? draw_util::GetNormalizedColorMask(
                         regs, pixel_shader->writes_color_targets())
                   : 0;
  draw_util::HostDepthPolygonOffset host_depth_polygon_offset;
  bool apply_host_depth_polygon_offset =
      pixel_shader && !pixel_shader->writes_depth() &&
      render_target_cache_->GetPath() ==
          RenderTargetCache::Path::kHostRenderTargets &&
      draw_util::GetHostDepthPolygonOffsetIfNeeded(
          regs, primitive_polygonal, normalized_depth_control,
          normalized_color_mask, host_depth_polygon_offset);

  // Shader modifications.
  uint32_t ps_param_gen_pos = UINT32_MAX;
  uint32_t interpolator_mask =
      pixel_shader ? (vertex_shader->writes_interpolators() &
                      pixel_shader->GetInterpolatorInputMask(
                          regs.Get<reg::SQ_PROGRAM_CNTL>(),
                          regs.Get<reg::SQ_CONTEXT_MISC>(), ps_param_gen_pos))
                   : 0;
  DxbcShaderTranslator::Modification vertex_shader_modification =
      pipeline_cache_->GetCurrentVertexShaderModification(
          *vertex_shader, primitive_processing_result.host_vertex_shader_type,
          interpolator_mask);
  DxbcShaderTranslator::Modification pixel_shader_modification =
      pixel_shader
          ? pipeline_cache_->GetCurrentPixelShaderModification(
                *pixel_shader, interpolator_mask, ps_param_gen_pos,
                normalized_depth_control, apply_host_depth_polygon_offset)
          : DxbcShaderTranslator::Modification(0);
  vertex_shader_modification.vertex.gv_shared_memory_uav =
      memexport_used_pixel && !memexport_used_vertex;
  GvApplyTextureSetup(pixel_shader, *texture_cache_, pixel_shader_modification);

  // Set up the render targets - this may perform dispatches and draws.
  xe::gv_perf::DrawStage(1, gv_t);
  {
    const uint32_t gv_rt_timed =
        cvars::gv_gpu_timing
            ? gv_timing::Begin(GetD3D12Provider(), deferred_command_list_,
                               {gv_timing::kRtKey, 0})
            : UINT32_MAX;
    render_target_cache_->gv_pixel_shader_ = pixel_shader;
    const bool gv_rt_ok = render_target_cache_->Update(
        is_rasterization_done, normalized_depth_control, normalized_color_mask,
        *vertex_shader);
    if (cvars::gv_gpu_timing) {
      SubmitBarriers();  // their cost counts here
    }
    gv_timing::End(deferred_command_list_, gv_rt_timed);
    if (!gv_rt_ok) {
      return false;
    }
  }
  if (gv_seq_left && render_target_cache_->GetPath() == RenderTargetCache::Path::kHostRenderTargets) {
    GvSeqAdd("   " + render_target_cache_->GvDebugBoundText());
  }
  if (!cvars::gv_clear_on_ps.empty() && pixel_shader &&
      render_target_cache_->GetPath() == RenderTargetCache::Path::kHostRenderTargets) {
    static const uint64_t clear_ps = std::strtoull(cvars::gv_clear_on_ps.c_str(), nullptr, 16);
    if (pixel_shader->ucode_data_hash() == clear_ps) {
      render_target_cache_->GvClearBound(0.0f);
      if (!render_target_cache_->Update(is_rasterization_done, normalized_depth_control, normalized_color_mask,
                                        *vertex_shader)) {
        return false;
      }
    }
  }

  // Create the pipeline (for this, need the actually used render target formats
  // from the render target cache), translating the shaders - doing this now to
  // obtain the used textures.
  D3D12Shader::D3D12Translation* vertex_shader_translation =
      static_cast<D3D12Shader::D3D12Translation*>(
          vertex_shader->GetOrCreateTranslation(
              vertex_shader_modification.value));
  D3D12Shader::D3D12Translation* pixel_shader_translation =
      pixel_shader ? static_cast<D3D12Shader::D3D12Translation*>(
                         pixel_shader->GetOrCreateTranslation(
                             pixel_shader_modification.value))
                   : nullptr;
  uint32_t bound_depth_and_color_render_target_bits;
  uint32_t bound_depth_and_color_render_target_formats
      [1 + xenos::kMaxColorRenderTargets];
  bool host_render_targets_used = render_target_cache_->GetPath() ==
                                  RenderTargetCache::Path::kHostRenderTargets;
  if (host_render_targets_used) {
    bound_depth_and_color_render_target_bits =
        render_target_cache_->GetLastUpdateBoundRenderTargets(
            bound_depth_and_color_render_target_formats);
  } else {
    bound_depth_and_color_render_target_bits = 0;
  }
  void* pipeline_handle;
  ID3D12RootSignature* root_signature;
  xe::gv_perf::DrawStage(2, gv_t);
  if (!pipeline_cache_->ConfigurePipeline(
          vertex_shader_translation, pixel_shader_translation,
          primitive_processing_result, normalized_depth_control,
          normalized_color_mask, apply_host_depth_polygon_offset,
          bound_depth_and_color_render_target_bits,
          bound_depth_and_color_render_target_formats, &pipeline_handle,
          &root_signature)) {
    if (gv_seq_left) GvSeqAdd("   EXIT: ConfigurePipeline failed");
    return false;
  }

  xe::gv_perf::draws.fetch_add(1, std::memory_order_relaxed);
  xe::gv_perf::draws_total.fetch_add(1, std::memory_order_relaxed);
  if (cvars::async_shader_compilation) {
    if (pipeline_cache_->GetD3D12PipelineByHandle(pipeline_handle) == nullptr && cvars::gv_pipeline_look_ahead &&
        gv_in_primary_ && !pipeline_cache_->GvFoundByLookAhead(pipeline_handle)) {
      // About to wait for this one: find the ones after it first, so they are built meanwhile.
      pipeline_cache_->GvMarkLookedAhead(pipeline_handle);
      GvLookAhead();
    }
    if (pipeline_cache_->GetD3D12PipelineByHandle(pipeline_handle) == nullptr) {
      // Game Vault: built for this texture setup but not ready yet - the generic one draws the same.
      if (void* generic = pipeline_cache_->GvReadyGenericSibling(pipeline_handle)) {
        xe::gv_perf::draws_generic.fetch_add(1, std::memory_order_relaxed);
        pipeline_handle = generic;
      }
    }
    // Game Vault (from upstream Xenia f9431eb95): a skipped draw with memexport, or to a surface at most 2 EDRAM tiles
    // wide (data kept past the frame, like 1x1 eye adaptation), may never be redone, so it always waits.
    bool gv_must_wait = memexport_used;
    if (!gv_must_wait) {
      const auto gv_surface = regs.Get<reg::RB_SURFACE_INFO>();
      const uint32_t gv_pitch = gv_surface.surface_pitch;
      const uint32_t gv_msaa_x_log2 = uint32_t(gv_surface.msaa_samples >= xenos::MsaaSamples::k4X);
      gv_must_wait = gv_pitch != 0 &&
                     ((gv_pitch << gv_msaa_x_log2) + (xenos::kEdramTileWidthSamples - 1)) /
                             xenos::kEdramTileWidthSamples <=
                         2;
    }
    if (pipeline_cache_->GetD3D12PipelineByHandle(pipeline_handle) == nullptr &&
        !pipeline_cache_->GvBuildPipelineNow(pipeline_handle, gv_must_wait)) {
      xe::gv_perf::draws_skipped.fetch_add(1, std::memory_order_relaxed);
      XELOGGPU(
          "Skipping draw - pipeline not ready: VS {:016X} mod {:016X}, PS "
          "{:016X} mod {:016X}",
          vertex_shader->ucode_data_hash(), vertex_shader_modification.value,
          pixel_shader ? pixel_shader->ucode_data_hash() : 0,
          pixel_shader_modification.value);
      if (gv_seq_left) GvSeqAdd("   EXIT: pipeline not ready (async)");
      return true;
    }
    // Re-fetch root signature now that pipeline is ready.
    root_signature = pipeline_cache_->GetRootSignatureByHandle(pipeline_handle);
  }

  // Update the textures - this may bind pipelines.
  uint32_t used_texture_mask =
      vertex_shader->GetUsedTextureMaskAfterTranslation() |
      (pixel_shader != nullptr
           ? pixel_shader->GetUsedTextureMaskAfterTranslation()
           : 0);
  xe::gv_perf::DrawStage(3, gv_t);
  {
    const uint32_t gv_tex_timed =
        cvars::gv_gpu_timing
            ? gv_timing::Begin(GetD3D12Provider(), deferred_command_list_,
                               {gv_timing::kTexKey, 0})
            : UINT32_MAX;
    texture_cache_->RequestTextures(used_texture_mask);
    if (cvars::gv_gpu_timing) {
      SubmitBarriers();  // their cost counts here
    }
    gv_timing::End(deferred_command_list_, gv_tex_timed);
  }

  // Bind the pipeline after configuring it and doing everything that may bind
  // other pipelines.
  if (current_guest_pipeline_ != pipeline_handle) {
    deferred_command_list_.SetPipelineStateHandle(
        reinterpret_cast<void*>(pipeline_handle));
    current_guest_pipeline_ = pipeline_handle;
    current_external_pipeline_ = nullptr;
  }

  // Get dynamic rasterizer state. Using the resolution scale of this draw,
  // which may be 1x1 because of draw_resolution_scale_threshold.
  uint32_t draw_resolution_scale_x = render_target_cache_->GetDrawScaleX();
  uint32_t draw_resolution_scale_y = render_target_cache_->GetDrawScaleY();
  // ZPD segments can't mix scales. The resolved sample count is divided by
  // one scale area per segment. Split before the ROV counter index goes
  // into system constants.
  UpdateZPDScale(draw_resolution_scale_x * draw_resolution_scale_y);
  draw_util::ViewportInfo viewport_info;
  draw_util::GetViewportInfoArgs gviargs{};

  gviargs.Setup(
      draw_resolution_scale_x, draw_resolution_scale_y,
      draw_resolution_scale_x > 1
          ? texture_cache_->draw_resolution_scale_x_divisor()
          : divisors::MagicDiv(1),
      draw_resolution_scale_y > 1
          ? texture_cache_->draw_resolution_scale_y_divisor()
          : divisors::MagicDiv(1),
      true, D3D12_VIEWPORT_BOUNDS_MAX, D3D12_VIEWPORT_BOUNDS_MAX, false,
      normalized_depth_control,
      host_render_targets_used &&
          render_target_cache_->depth_float24_convert_in_pixel_shader(),
      host_render_targets_used, pixel_shader && pixel_shader->writes_depth());
  gviargs.SetupRegisterValues(regs);

  if (gviargs == previous_viewport_info_args_) {
    viewport_info = previous_viewport_info_;
  } else {
    draw_util::GetHostViewportInfo(&gviargs, viewport_info);
    previous_viewport_info_args_ = gviargs;
    previous_viewport_info_ = viewport_info;
  }
  if (gv_seq_left) {
    GvSeqAdd(fmt::format("   VIEWPORT z {:.6f}..{:.6f} writes_depth {} ndc_z {:.4f}*z+{:.4f} vport zscale {} zoffset {} vte {:08X} clip {:08X}",
                         viewport_info.z_min, viewport_info.z_max, uint32_t(gviargs.pixel_shader_writes_depth),
                         viewport_info.ndc_scale[2], viewport_info.ndc_offset[2],
                         regs.Get<float>(XE_GPU_REG_PA_CL_VPORT_ZSCALE), regs.Get<float>(XE_GPU_REG_PA_CL_VPORT_ZOFFSET),
                         regs[XE_GPU_REG_PA_CL_VTE_CNTL], regs[XE_GPU_REG_PA_CL_CLIP_CNTL]));
  }
  // todo: use SIMD for getscissor + scaling here, should reduce code size more
  draw_util::Scissor scissor;
  draw_util::GetScissor(regs, scissor);
#if XE_ARCH_AMD64 == 1
  __m128i* scisp = (__m128i*)&scissor;
  *scisp = _mm_mullo_epi32(
      *scisp, _mm_setr_epi32(draw_resolution_scale_x, draw_resolution_scale_y,
                             draw_resolution_scale_x, draw_resolution_scale_y));
#else
  scissor.offset[0] *= draw_resolution_scale_x;
  scissor.offset[1] *= draw_resolution_scale_y;
  scissor.extent[0] *= draw_resolution_scale_x;
  scissor.extent[1] *= draw_resolution_scale_y;
#endif
  // Update viewport, scissor, blend factor and stencil reference.
  xe::gv_perf::DrawStage(4, gv_t);
  UpdateFixedFunctionState(viewport_info, scissor, primitive_polygonal,
                           normalized_depth_control, normalized_color_mask,
                           bound_depth_and_color_render_target_bits);

  // Update system constants before uploading them.
  // TODO(Triang3l): With ROV, pass the disabled render target mask for safety.
  UpdateSystemConstantValues(
      memexport_used, primitive_polygonal,
      primitive_processing_result.line_loop_closing_index,
      primitive_processing_result.host_shader_index_endian, viewport_info,
      used_texture_mask, normalized_depth_control, normalized_color_mask,
      apply_host_depth_polygon_offset ? &host_depth_polygon_offset : nullptr);

  // Update constant buffers, descriptors and root parameters.
  xe::gv_perf::DrawStage(5, gv_t);
  if (!UpdateBindings(vertex_shader, pixel_shader, root_signature,
                      memexport_used)) {
    return false;
  }
  // Must not call anything that can change the descriptor heap from now on!

  // Ensure vertex buffers are resident.
  // TODO(Triang3l): Cache residency for ranges in a way similar to how texture
  // validity is tracked.
  const Shader::ConstantRegisterMap& constant_map_vertex =
      vertex_shader->constant_register_map();
  {
    uint32_t vfetch_addresses[96];
    uint32_t vfetch_sizes[96];
    uint32_t vfetch_current_queued = 0;
    for (uint32_t i = 0;
         i < xe::countof(constant_map_vertex.vertex_fetch_bitmap); ++i) {
      uint32_t vfetch_bits_remaining =
          constant_map_vertex.vertex_fetch_bitmap[i];
      uint32_t j;
      while (xe::bit_scan_forward(vfetch_bits_remaining, &j)) {
        vfetch_bits_remaining = xe::clear_lowest_bit(vfetch_bits_remaining);
        uint32_t vfetch_index = i * 32 + j;
        xenos::xe_gpu_vertex_fetch_t vfetch_constant =
            regs.GetVertexFetch(vfetch_index);
        switch (vfetch_constant.type) {
          case xenos::FetchConstantType::kVertex:
            break;
          case xenos::FetchConstantType::kInvalidVertex:
            if (cvars::gpu_allow_invalid_fetch_constants) {
              break;
            }
            XELOGW(
                "Vertex fetch constant {} ({:08X} {:08X}) has \"invalid\" "
                "type! "
                "This is incorrect behavior, but you can try bypassing this by "
                "launching Xenia with "
                "--gpu_allow_invalid_fetch_constants=true.",
                vfetch_index, vfetch_constant.dword_0, vfetch_constant.dword_1);
            return false;
          default:
            XELOGW(
                "Vertex fetch constant {} ({:08X} {:08X}) is completely "
                "invalid!",
                vfetch_index, vfetch_constant.dword_0, vfetch_constant.dword_1);
            return false;
        }
        // Mask to physical like the shader - the guest may use a mirror window.
        uint32_t vfetch_start = (vfetch_constant.address & 0x07FFFFFF) << 2;
        // Game Vault: Disney Infinity 3.0 gives the largest size there is (64 MB) to buffers near the end of
        // memory. The GPU reads only what the draw uses, so the part past the end doesn't stop the draw.
        uint32_t vfetch_length =
            std::min(uint32_t(vfetch_constant.size), (SharedMemory::kBufferSize - vfetch_start) >> 2) << 2;
        if (cvars::gv_vertex_read_range) {
          draw_util::GetVertexFetchReadRange(
              regs, *vertex_shader,
              primitive_processing_result.host_vertex_shader_type, vfetch_index,
              vfetch_start, vfetch_length);
          if (!vfetch_length) continue;
        }
        vfetch_addresses[vfetch_current_queued] = vfetch_start >> 2;
        vfetch_sizes[vfetch_current_queued++] = vfetch_length >> 2;
      }
    }

    // Game Vault: nearly always the vertex data is in the shared memory already, and that takes no lock to see. MW3
    // has about 300,000 draws a second, each taking the global lock the game's threads need too. A page invalidated
    // right after this check is the same as one invalidated right after the locked check.
    for (uint32_t gv_i = 0; gv_i < vfetch_current_queued; ++gv_i) {
      if (!shared_memory_->IsRangeValid(vfetch_addresses[gv_i] << 2, vfetch_sizes[gv_i] << 2)) {
        break;
      }
      if (gv_i + 1 == vfetch_current_queued) {
        vfetch_current_queued = 0;
      }
    }
    if (vfetch_current_queued) {
      // so far, i have never seen vfetch_current_queued > 4. 1 is most common,
      // 2 happens occasionally. did not test many games though pre-acquire the
      // critical region so we're not repeatedly re-acquiring it in requestrange
      auto shared_memory_request_range_hoisted =
          global_critical_region::Acquire();
      const uint32_t gv_vtx_timed =
          cvars::gv_gpu_timing
              ? gv_timing::Begin(GetD3D12Provider(), deferred_command_list_,
                                 {gv_timing::kVtxKey, 0})
              : UINT32_MAX;
      struct GvEnd {
        DeferredCommandList& list;
        uint32_t handle;
        ~GvEnd() { gv_timing::End(list, handle); }
      } gv_vtx_end{deferred_command_list_, gv_vtx_timed};

      for (uint32_t i = 0; i < vfetch_current_queued; ++i) {
        if (!shared_memory_->RequestRange(vfetch_addresses[i] << 2,
                                          vfetch_sizes[i] << 2)) {
          XELOGE(
              "Failed to request vertex buffer at 0x{:08X} (size {}) in the "
              "shared memory",
              vfetch_addresses[i] << 2, vfetch_sizes[i] << 2);
          return false;
        }
      }
    }
  }
  xe::gv_perf::DrawStage(6, gv_t);
  // Gather memexport ranges and ensure the heaps for them are resident, and
  // also load the data surrounding the export and to fill the regions that
  // won't be modified by the shaders.
  memexport_ranges_.clear();
  if (memexport_used_vertex) {
    draw_util::AddMemExportRanges(regs, *vertex_shader, memexport_ranges_);
  }
  if (memexport_used_pixel) {
    draw_util::AddMemExportRanges(regs, *pixel_shader, memexport_ranges_);
  }
  for (const draw_util::MemExportRange& memexport_range : memexport_ranges_) {
    if (!shared_memory_->RequestRange(memexport_range.base_address_dwords << 2,
                                      memexport_range.size_bytes)) {
      XELOGE(
          "Failed to request memexport stream at 0x{:08X} (size {}) in the "
          "shared memory",
          memexport_range.base_address_dwords << 2, memexport_range.size_bytes);
      return false;
    }
  }
  // Snapshot the export ranges before the draw so the readback after it only
  // copies the bytes the shaders actually changed. Copying the whole range
  // back would overwrite anything the CPU wrote there while the draw was in
  // flight, since the ranges are usually much larger than what gets exported.
  // The first half of the readback buffer holds the snapshot, the second half
  // the result.
  uint32_t memexport_total_size = 0;
  bool memexport_snapshot_taken = false;
  bool gv_export_ring = false;
  uint64_t gv_export_start = 0;
  if (memexport_used && GetGPUSetting(GPUSetting::ReadbackMemexport)) {
    for (const draw_util::MemExportRange& memexport_range : memexport_ranges_) {
      memexport_total_size += memexport_range.size_bytes;
    }
    if (memexport_total_size != 0) {
      gv_export_ring = cvars::gv_readback_memexport_mode > 0 &&
                       GvReadbackRingAllocate(memexport_total_size * 2, &gv_export_start);
      ID3D12Resource* readback_buffer =
          gv_export_ring ? gv_readback_ring_.Get()
                         : RequestReadbackBuffer(memexport_total_size * 2);
      if (readback_buffer != nullptr) {
        shared_memory_->UseAsCopySource();
        SubmitBarriers();
        ID3D12Resource* shared_memory_buffer = shared_memory_->GetBuffer();
        uint64_t readback_buffer_offset =
            gv_export_ring ? gv_export_start % gv_readback_ring_->GetDesc().Width : 0;
        for (const draw_util::MemExportRange& memexport_range :
             memexport_ranges_) {
          deferred_command_list_.D3DCopyBufferRegion(
              readback_buffer, readback_buffer_offset, shared_memory_buffer,
              memexport_range.base_address_dwords << 2,
              memexport_range.size_bytes);
          readback_buffer_offset += memexport_range.size_bytes;
        }
        memexport_snapshot_taken = true;
      }
    }
  }
  // Primitive topology.
  D3D_PRIMITIVE_TOPOLOGY primitive_topology;
  if (primitive_processing_result.IsTessellated()) {
    switch (primitive_processing_result.host_primitive_type) {
      // TODO(Triang3l): Support all primitive types.
      case xenos::PrimitiveType::kTriangleList:
        primitive_topology = D3D_PRIMITIVE_TOPOLOGY_3_CONTROL_POINT_PATCHLIST;
        break;
      case xenos::PrimitiveType::kQuadList:
        primitive_topology = D3D_PRIMITIVE_TOPOLOGY_4_CONTROL_POINT_PATCHLIST;
        break;
      case xenos::PrimitiveType::kTrianglePatch:
        primitive_topology =
            (regs.Get<reg::VGT_HOS_CNTL>().tess_mode ==
             xenos::TessellationMode::kAdaptive)
                ? D3D_PRIMITIVE_TOPOLOGY_3_CONTROL_POINT_PATCHLIST
                : D3D_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST;
        break;
      case xenos::PrimitiveType::kQuadPatch:
        primitive_topology =
            (regs.Get<reg::VGT_HOS_CNTL>().tess_mode ==
             xenos::TessellationMode::kAdaptive)
                ? D3D_PRIMITIVE_TOPOLOGY_4_CONTROL_POINT_PATCHLIST
                : D3D_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST;
        break;
      default:
        XELOGE(
            "Host tessellated primitive type {} returned by the primitive "
            "processor is not supported by the Direct3D 12 command processor",
            uint32_t(primitive_processing_result.host_primitive_type));
        assert_unhandled_case(primitive_processing_result.host_primitive_type);
        return false;
    }
  } else {
    switch (primitive_processing_result.host_primitive_type) {
      case xenos::PrimitiveType::kPointList:
        primitive_topology = D3D_PRIMITIVE_TOPOLOGY_POINTLIST;
        break;
      case xenos::PrimitiveType::kLineList:
        primitive_topology = D3D_PRIMITIVE_TOPOLOGY_LINELIST;
        break;
      case xenos::PrimitiveType::kLineStrip:
        primitive_topology = D3D_PRIMITIVE_TOPOLOGY_LINESTRIP;
        break;
      case xenos::PrimitiveType::kTriangleList:
      case xenos::PrimitiveType::kRectangleList:
        primitive_topology = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
        break;
      case xenos::PrimitiveType::kTriangleStrip:
        primitive_topology = D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP;
        break;
      case xenos::PrimitiveType::kQuadList:
        primitive_topology = D3D_PRIMITIVE_TOPOLOGY_LINELIST_ADJ;
        break;
      default:
        XELOGE(
            "Host primitive type {} returned by the primitive processor is not "
            "supported by the Direct3D 12 command processor",
            uint32_t(primitive_processing_result.host_primitive_type));
        assert_unhandled_case(primitive_processing_result.host_primitive_type);
        return false;
    }
  }
  SetPrimitiveTopology(primitive_topology);
  // Must not call anything that may change the primitive topology from now on!

  if (gv_seq_left && pixel_shader && pixel_shader->ucode_data_hash() == 0x65649D1575EBDC5Cull &&
      render_target_cache_->GetPath() == RenderTargetCache::Path::kHostRenderTargets) {
    GvSeqAdd(fmt::format("   FF viewport {} {} {}x{} depth {}..{} update_needed {}", ff_viewport_.TopLeftX,
                         ff_viewport_.TopLeftY, ff_viewport_.Width, ff_viewport_.Height, ff_viewport_.MinDepth,
                         ff_viewport_.MaxDepth, uint32_t(ff_viewport_update_needed_)));
    static int gv_before_probes = 0;
    if (gv_before_probes++ < 1) {
      texture_cache_->GvProbeBinding(1, "tf1_composite");
      texture_cache_->GvProbeBinding(0, "tf0_composite");
      render_target_cache_->GvProbeBoundColor(fmt::format("depth_before_composite_vp{:.3f}_{:.3f}_{:.0f}x{:.0f}_upd{}",
                                                          ff_viewport_.MinDepth, ff_viewport_.MaxDepth,
                                                          ff_viewport_.Width, ff_viewport_.Height,
                                                          uint32_t(ff_viewport_update_needed_)));
      render_target_cache_->GvProbeBoundColor("color_before_composite");
    }
  }
  // Draw.
  xe::gv_perf::DrawStage(7, gv_t);
  if (!cvars::gv_log_pixel_shader.empty() && pixel_shader) {
    static const uint64_t gv_log_ps = std::strtoull(cvars::gv_log_pixel_shader.c_str(), nullptr, 16);
    static uint32_t gv_log_lines = 0;
    static uint64_t gv_log_last = 0;
    if (pixel_shader->ucode_data_hash() == gv_log_ps && gv_log_lines < 60) {
      uint32_t loops[4], bools[8];
      for (uint32_t i = 0; i < 4; ++i) loops[i] = regs[XE_GPU_REG_SHADER_CONSTANT_LOOP_00 + 16 + i];
      for (uint32_t i = 0; i < 8; ++i) bools[i] = regs[XE_GPU_REG_SHADER_CONSTANT_BOOL_000_031 + i];
      const uint32_t br = regs[XE_GPU_REG_PA_SC_WINDOW_SCISSOR_BR], tl = regs[XE_GPU_REG_PA_SC_WINDOW_SCISSOR_TL];
      const uint64_t key = (uint64_t(loops[0]) << 32) ^ br ^ (uint64_t(bools[4]) << 16) ^ bools[5];
      if (key != gv_log_last) {
        gv_log_last = key;
        ++gv_log_lines;
        XELOGI("Game Vault: shader {:016X}: loop16-19 {:08X} {:08X} {:08X} {:08X}, bools {:08X} {:08X} {:08X} {:08X} "
               "{:08X} {:08X} {:08X} {:08X}, scissor {}x{}..{}x{}, {} indices",
               gv_log_ps, loops[0], loops[1], loops[2], loops[3], bools[0], bools[1], bools[2], bools[3], bools[4],
               bools[5], bools[6], bools[7], tl & 0x7FFF, (tl >> 16) & 0x7FFF, br & 0x7FFF, (br >> 16) & 0x7FFF,
               primitive_processing_result.host_draw_vertex_count);
      }
    }
  }
  if (gv_crumbs.address) {
    gv_crumbs.label_kind = memexport_used ? 1 : 0;
    gv_crumbs.label_a = vertex_shader->ucode_data_hash();
    gv_crumbs.label_b = pixel_shader ? pixel_shader->ucode_data_hash() : 0;
  }
  if (primitive_processing_result.index_buffer_type ==
      PrimitiveProcessor::ProcessedIndexBufferType::kNone) {
    if (!memexport_used) {
      shared_memory_->UseForReading();

    } else {
      shared_memory_->UseForWriting();
    }
    SubmitBarriers();
    const uint32_t gv_timed =
        cvars::gv_gpu_timing
            ? gv_timing::Begin(GetD3D12Provider(), deferred_command_list_,
                               {vertex_shader->ucode_data_hash(),
                                pixel_shader ? pixel_shader->ucode_data_hash()
                                             : 0})
            : UINT32_MAX;
    deferred_command_list_.D3DDrawInstanced(
        primitive_processing_result.host_draw_vertex_count, 1, 0, 0);
    gv_timing::End(deferred_command_list_, gv_timed);
  } else {
    D3D12_INDEX_BUFFER_VIEW index_buffer_view;
    index_buffer_view.SizeInBytes =
        primitive_processing_result.host_draw_vertex_count;
    if (primitive_processing_result.host_index_format ==
        xenos::IndexFormat::kInt16) {
      index_buffer_view.SizeInBytes *= sizeof(uint16_t);
      index_buffer_view.Format = DXGI_FORMAT_R16_UINT;
    } else {
      index_buffer_view.SizeInBytes *= sizeof(uint32_t);
      index_buffer_view.Format = DXGI_FORMAT_R32_UINT;
    }
    ID3D12Resource* scratch_index_buffer = nullptr;
    switch (primitive_processing_result.index_buffer_type) {
      case PrimitiveProcessor::ProcessedIndexBufferType::kGuestDMA: {
        if (memexport_used) {
          // If the shared memory is a UAV, it can't be used as an index buffer
          // (UAV is a read/write state, index buffer is a read-only state).
          // Need to copy the indices to a buffer in the index buffer state.
          scratch_index_buffer = RequestScratchGPUBuffer(
              index_buffer_view.SizeInBytes, D3D12_RESOURCE_STATE_COPY_DEST);
          if (scratch_index_buffer == nullptr) {
            return false;
          }
          shared_memory_->UseAsCopySource();
          SubmitBarriers();
          deferred_command_list_.D3DCopyBufferRegion(
              scratch_index_buffer, 0, shared_memory_->GetBuffer(),
              primitive_processing_result.guest_index_base,
              index_buffer_view.SizeInBytes);
          PushTransitionBarrier(scratch_index_buffer,
                                D3D12_RESOURCE_STATE_COPY_DEST,
                                D3D12_RESOURCE_STATE_INDEX_BUFFER);
          index_buffer_view.BufferLocation =
              scratch_index_buffer->GetGPUVirtualAddress();
        } else {
          index_buffer_view.BufferLocation =
              shared_memory_->GetGPUAddress() +
              primitive_processing_result.guest_index_base;
        }
      } break;
      case PrimitiveProcessor::ProcessedIndexBufferType::kHostConverted:
        index_buffer_view.BufferLocation =
            primitive_processor_->GetConvertedIndexBufferGpuAddress(
                primitive_processing_result.host_index_buffer_handle);
        break;
      case PrimitiveProcessor::ProcessedIndexBufferType::kHostBuiltinForAuto:
      case PrimitiveProcessor::ProcessedIndexBufferType::kHostBuiltinForDMA:
        index_buffer_view.BufferLocation =
            primitive_processor_->GetBuiltinIndexBufferGpuAddress(
                primitive_processing_result.host_index_buffer_handle);
        break;
      default:
        assert_unhandled_case(primitive_processing_result.index_buffer_type);
        return false;
    }
    deferred_command_list_.D3DIASetIndexBuffer(&index_buffer_view);
    if (memexport_used) {
      shared_memory_->UseForWriting();
    } else {
      shared_memory_->UseForReading();
    }
    SubmitBarriers();
    const uint32_t gv_timed =
        cvars::gv_gpu_timing
            ? gv_timing::Begin(GetD3D12Provider(), deferred_command_list_,
                               {vertex_shader->ucode_data_hash(),
                                pixel_shader ? pixel_shader->ucode_data_hash()
                                             : 0})
            : UINT32_MAX;
    deferred_command_list_.D3DDrawIndexedInstanced(
        primitive_processing_result.host_draw_vertex_count, 1, 0, 0, 0);
    gv_timing::End(deferred_command_list_, gv_timed);
    if (scratch_index_buffer != nullptr) {
      ReleaseScratchGPUBuffer(scratch_index_buffer,
                              D3D12_RESOURCE_STATE_INDEX_BUFFER);
    }
  }

  if (memexport_used) {
    // Make sure this memexporting draw is ordered with other work using shared
    // memory as a UAV.
    // TODO(Triang3l): Find some PM4 command that can be used for indication of
    // when memexports should be awaited?
    shared_memory_->MarkUAVWritesCommitNeeded();
    // Invalidate textures in memexported memory and watch for changes.
    for (const draw_util::MemExportRange& memexport_range : memexport_ranges_) {
      shared_memory_->RangeWrittenByGpu(
          memexport_range.base_address_dwords << 2, memexport_range.size_bytes);
    }
    if (memexport_snapshot_taken) {
      // Read the exported data on the CPU.
      ID3D12Resource* readback_buffer =
          gv_export_ring ? gv_readback_ring_.Get()
                         : RequestReadbackBuffer(memexport_total_size * 2);
      if (readback_buffer != nullptr) {
        shared_memory_->UseAsCopySource();
        SubmitBarriers();
        ID3D12Resource* shared_memory_buffer = shared_memory_->GetBuffer();
        uint64_t readback_buffer_offset =
            memexport_total_size +
            (gv_export_ring ? gv_export_start % gv_readback_ring_->GetDesc().Width : 0);
        for (const draw_util::MemExportRange& memexport_range :
             memexport_ranges_) {
          uint32_t memexport_range_size = memexport_range.size_bytes;
          deferred_command_list_.D3DCopyBufferRegion(
              readback_buffer, readback_buffer_offset, shared_memory_buffer,
              memexport_range.base_address_dwords << 2, memexport_range_size);
          readback_buffer_offset += memexport_range_size;
        }
        if (gv_export_ring) {
          GvPendingReadback pending{gv_export_start, memexport_total_size, 0, GetCurrentSubmission(), {}};
          for (const draw_util::MemExportRange& memexport_range : memexport_ranges_) {
            pending.exports.emplace_back(memexport_range.base_address_dwords << 2, memexport_range.size_bytes);
          }
          gv_readback_pending_.push_back(std::move(pending));
          ++gv_exports_pending_;
          gv_last_export_submission_ = GetCurrentSubmission();
        } else if (AwaitAllQueueOperationsCompletion()) {
          D3D12_RANGE readback_range;
          readback_range.Begin = 0;
          readback_range.End = memexport_total_size * 2;
          void* readback_mapping;
          if (SUCCEEDED(readback_buffer->Map(0, &readback_range,
                                             &readback_mapping))) {
            // Compared per byte as exports of 8 and 16 bit formats give
            // ranges that aren't a multiple of 4 bytes.
            const uint8_t* before_bytes =
                reinterpret_cast<const uint8_t*>(readback_mapping);
            const uint8_t* after_bytes = before_bytes + memexport_total_size;
            for (const draw_util::MemExportRange& memexport_range :
                 memexport_ranges_) {
              uint8_t* guest_bytes = memory_->TranslatePhysical(
                  memexport_range.base_address_dwords << 2);
              for (uint32_t i = 0; i < memexport_range.size_bytes; ++i) {
                if (after_bytes[i] != before_bytes[i]) {
                  guest_bytes[i] = after_bytes[i];
                }
              }
              before_bytes += memexport_range.size_bytes;
              after_bytes += memexport_range.size_bytes;
            }
            D3D12_RANGE readback_write_range = {};
            readback_buffer->Unmap(0, &readback_write_range);
          }
        }
      }
    }
  }

  HangLocatorStep("draw", vertex_shader->ucode_data_hash(), pixel_shader ? pixel_shader->ucode_data_hash() : 0,
                  index_count, uint32_t(primitive_type));
  if (gv_seq_left && pixel_shader && pixel_shader->ucode_data_hash() == 0x65649D1575EBDC5Cull) {
    xenos::xe_gpu_vertex_fetch_t vf = regs.GetVertexFetch(0);
    const uint8_t* vb = memory_->TranslatePhysical<const uint8_t*>(uint32_t(vf.address) << 2);
    std::string t = fmt::format("   QUAD vf0 {:08X} endian {} size {} c0 {} {} {} {} | ", uint32_t(vf.address) << 2,
                                uint32_t(vf.endian), uint32_t(vf.size), regs.Get<float>(XE_GPU_REG_SHADER_CONSTANT_000_X),
                                regs.Get<float>(XE_GPU_REG_SHADER_CONSTANT_000_Y),
                                regs.Get<float>(XE_GPU_REG_SHADER_CONSTANT_000_Z),
                                regs.Get<float>(XE_GPU_REG_SHADER_CONSTANT_000_W));
    for (uint32_t v = 0; vb && v < 4; ++v) {
      t += "(";
      for (uint32_t c = 0; c < 5; ++c) {
        uint32_t raw = xe::byte_swap(*reinterpret_cast<const uint32_t*>(vb + (v * 6 + c) * 4));
        float f;
        std::memcpy(&f, &raw, 4);
        t += fmt::format("{} ", f);
      }
      t += ") ";
    }
    GvSeqAdd(t);
  }
  if (gv_seq_left && pixel_shader && pixel_shader->ucode_data_hash() == 0x65649D1575EBDC5Cull &&
      render_target_cache_->GetPath() == RenderTargetCache::Path::kHostRenderTargets) {
    static int gv_composite_probes = 0;
    if (gv_composite_probes++ < 2) {
      render_target_cache_->GvProbeBoundColor("depth_after_composite");
      render_target_cache_->GvProbeBoundColor("color_after_composite");
    }
  }
  if (!cvars::gv_probe_after_ps.empty() && pixel_shader &&
      render_target_cache_->GetPath() == RenderTargetCache::Path::kHostRenderTargets) {
    static uint64_t pa_hash = 0;
    static uint32_t pa_at = 0, pa_seen = 0;
    static bool pa_parsed = false;
    if (!pa_parsed) {
      pa_parsed = true;
      unsigned long long h = 0;
      std::sscanf(cvars::gv_probe_after_ps.c_str(), "%llx,%u", &h, &pa_at);
      pa_hash = h;
    }
    if (pixel_shader->ucode_data_hash() == pa_hash) {
      ++pa_seen;
      if (pa_seen == pa_at || pa_seen == pa_at + 1) {
        render_target_cache_->GvProbeBoundColor(fmt::format("probe_after_ps_{}", pa_seen - pa_at));
        XELOGI("Game Vault: probed the colour target after draw {} with PS {:016X}", pa_seen, pa_hash);
      }
    }
  }
  if (gv_seq_left && cvars::gv_probe_draw_every > 0 && pixel_shader &&
      render_target_cache_->GetPath() == RenderTargetCache::Path::kHostRenderTargets) {
    static uint32_t gv_draw_n = 0;
    if (++gv_draw_n % uint32_t(cvars::gv_probe_draw_every) == 0) {
      render_target_cache_->GvProbeBoundColor(fmt::format("draw{}_ps{:016X}", gv_draw_n, pixel_shader->ucode_data_hash()));
      GvSeqAdd(fmt::format("   PROBED after draw {}", gv_draw_n));
    }
  }
  return true;
}

void D3D12CommandProcessor::HangLocatorStep(const char* what, uint64_t vs, uint64_t ps, uint32_t count,
                                            uint32_t primitive) {
  if (cvars::d3d12_hang_locator <= 0 || device_removed_) {
    return;
  }
  uint64_t now = GetTickCount64();
  if (!hang_locator_start_) {
    hang_locator_start_ = now;
  }
  if (now - hang_locator_start_ < uint64_t(cvars::d3d12_hang_locator) * 1000) {
    return;
  }
  if (!hang_locator_active_) {
    hang_locator_active_ = true;
    XELOGI("Game Vault hang locator: on (every draw waited for)");
  }
  ++hang_locator_steps_;
  AwaitAllQueueOperationsCompletion();
  uint64_t took = GetTickCount64() - now;
  HRESULT removed = GetD3D12Provider().GetDevice()->GetDeviceRemovedReason();
  if (FAILED(removed) || took > 500) {
    XELOGE("Game Vault hang locator: {} #{} {} after {} ms (device {:08X}): VS {:016X} PS {:016X}, {} indices, "
           "primitive {}",
           what, hang_locator_steps_, FAILED(removed) ? "LOST THE DEVICE" : "was slow", took, uint32_t(removed), vs,
           ps, count, primitive);
  }
}

void D3D12CommandProcessor::InitializeTrace() {
  CommandProcessor::InitializeTrace();

  if (!BeginSubmission(false)) {
    return;
  }
  bool render_target_cache_submitted =
      render_target_cache_->InitializeTraceSubmitDownloads();
  bool shared_memory_submitted =
      shared_memory_->InitializeTraceSubmitDownloads();
  if (!render_target_cache_submitted && !shared_memory_submitted) {
    return;
  }
  AwaitAllQueueOperationsCompletion();
  if (render_target_cache_submitted) {
    render_target_cache_->InitializeTraceCompleteDownloads();
  }
  if (shared_memory_submitted) {
    shared_memory_->InitializeTraceCompleteDownloads();
  }
}

bool D3D12CommandProcessor::IssueCopy() {
#if XE_GPU_FINE_GRAINED_DRAW_SCOPES
  SCOPE_profile_cpu_f("gpu");
#endif  // XE_GPU_FINE_GRAINED_DRAW_SCOPES
  if (!BeginSubmission(true)) {
    return false;
  }
  const uint32_t gv_timed =
      cvars::gv_gpu_timing
          ? gv_timing::Begin(GetD3D12Provider(), deferred_command_list_,
                             {gv_timing::kCopyKey, 0})
          : UINT32_MAX;
  if (cvars::d3d12_log_draw_pairs) {
    const RegisterFile& cregs = *register_file_;
    auto cc = cregs.Get<reg::RB_COPY_CONTROL>();
    auto di = cregs.Get<reg::RB_COPY_DEST_INFO>();
    auto ci = cregs.Get<reg::RB_COLOR_INFO>();
    auto dpi = cregs.Get<reg::RB_DEPTH_INFO>();
    std::string desc = fmt::format(
        "src {} cmd {} depth_clear {} dest base {:08X} pitch {:08X} fmt {} num {} exp {} endian {} swap {} | "
        "rt0 base {} fmt {} depth base {} fmt {} surf {:08X} window {:08X} scissor {:08X}/{:08X}",
        uint32_t(cc.copy_src_select), uint32_t(cc.copy_command), uint32_t(cc.depth_clear_enable),
        cregs[XE_GPU_REG_RB_COPY_DEST_BASE], cregs[XE_GPU_REG_RB_COPY_DEST_PITCH], uint32_t(di.copy_dest_format),
        uint32_t(di.copy_dest_number), int32_t(di.copy_dest_exp_bias), uint32_t(di.copy_dest_endian),
        uint32_t(di.copy_dest_swap), uint32_t(ci.color_base), uint32_t(ci.color_format), uint32_t(dpi.depth_base),
        uint32_t(dpi.depth_format), cregs[XE_GPU_REG_RB_SURFACE_INFO], cregs[XE_GPU_REG_PA_SC_WINDOW_OFFSET],
        cregs[XE_GPU_REG_PA_SC_WINDOW_SCISSOR_TL], cregs[XE_GPU_REG_PA_SC_WINDOW_SCISSOR_BR]);
    std::lock_guard<std::mutex> rlock(gv_resolves_mutex);
    ++gv_resolves[desc];
  }
  if (!cvars::gv_dump_resolve.empty()) {
    static uint32_t dump_address = 0, dump_bytes = 0, dump_at = 0, dump_seen = 0;
    static bool dump_parsed = false;
    if (!dump_parsed) {
      dump_parsed = true;
      std::sscanf(cvars::gv_dump_resolve.c_str(), "%x,%u,%u", &dump_address, &dump_bytes, &dump_at);
    }
    if (dump_bytes && (*register_file_)[XE_GPU_REG_RB_COPY_DEST_BASE] == dump_address && ++dump_seen == dump_at) {
      // The earlier resolves to this address have landed in guest memory by now.
      const uint8_t* src = memory_->TranslatePhysical<const uint8_t*>(dump_address);
      FILE* f = xe::filesystem::OpenFile(xe::filesystem::GetUserFolder() / "gv_resolve_dump.bin", "wb");
      if (f && src) {
        std::fwrite(src, 1, dump_bytes, f);
      }
      if (f) std::fclose(f);
      XELOGI("Game Vault: dumped {} bytes at {:08X} after resolve {}", dump_bytes, dump_address, dump_seen);
      gv_seq_left = 9000;
    }
  }
  if (gv_seq_left) {
    const RegisterFile& sregs = *register_file_;
    auto sc = sregs.Get<reg::RB_COPY_CONTROL>();
    GvSeqAdd(fmt::format("RESOLVE src {} cmd {} dest {:08X} fmt {} | rt0 base {} fmt {} depth base {} surf {:08X}",
                         uint32_t(sc.copy_src_select), uint32_t(sc.copy_command),
                         sregs[XE_GPU_REG_RB_COPY_DEST_BASE],
                         uint32_t(sregs.Get<reg::RB_COPY_DEST_INFO>().copy_dest_format),
                         uint32_t(sregs.Get<reg::RB_COLOR_INFO>().color_base),
                         uint32_t(sregs.Get<reg::RB_COLOR_INFO>().color_format),
                         uint32_t(sregs.Get<reg::RB_DEPTH_INFO>().depth_base), sregs[XE_GPU_REG_RB_SURFACE_INFO]));
  }
  if (gv_after_marker_ps) {
    const RegisterFile& kregs = *register_file_;
    if (kregs.Get<reg::RB_COPY_CONTROL>().copy_src_select < 4 &&
        kregs.Get<reg::RB_SURFACE_INFO>().surface_pitch >= 1280) {
      gv_after_marker_ps = false;
      gv_timing::End(deferred_command_list_, gv_timed);
      return true;
    }
  }
  bool result;
  ReadbackResolveMode readback_mode = GetReadbackResolveMode();
  if (readback_mode == ReadbackResolveMode::kDisabled) {
    uint32_t written_address, written_length;
    result = render_target_cache_->Resolve(*memory_, *shared_memory_,
                                           *texture_cache_, written_address,
                                           written_length);
  } else {
    result = IssueCopy_ReadbackResolvePath();
  }
  if (gv_probe_resolves_left) {
    uint32_t dest = (*register_file_)[XE_GPU_REG_RB_COPY_DEST_BASE];
    if (dest == gv_probe_watch[0] || dest == gv_probe_watch[1]) {
      --gv_probe_resolves_left;
      GvProbeQueue(fmt::format("p{:02}_after_resolve_{:08X}", gv_probe_counter++, dest), dest, 1280 * 736 * 4);
    }
  }
  gv_timing::End(deferred_command_list_, gv_timed);
  return result;
}
XE_NOINLINE
bool D3D12CommandProcessor::IssueCopy_ReadbackResolvePath() {
  uint32_t written_address, written_length;
  reg::RB_COPY_DEST_INFO copy_dest_info;
  bool is_scaled;
  if (!render_target_cache_->Resolve(*memory_, *shared_memory_, *texture_cache_,
                                     written_address, written_length,
                                     &copy_dest_info, &is_scaled)) {
    return false;
  }
  if (!written_length) {
    return true;
  }

  // Skip all the GPU readback work if the destination memory isn't writable.
  VirtualHeap* physical_heap = memory_->GetPhysicalHeap();
  bool memory_accessible = false;
  if (physical_heap) {
    HeapAllocationInfo alloc_info;
    if (physical_heap->QueryRegionInfo(written_address, &alloc_info) &&
        (alloc_info.state & kMemoryAllocationCommit) &&
        ((alloc_info.protect & kMemoryProtectWrite) || cvars::gv_readback_ignore_protect)) {
      uint32_t end_address = written_address + written_length;
      uint32_t region_end = alloc_info.base_address + alloc_info.region_size;
      if (end_address <= region_end) {
        memory_accessible = true;
      }
    }
  }
  if (!memory_accessible) {
    return true;
  }

  // With resolution scaling, the resolve went to the scaled resolve buffer,
  // and a compute downscale back to 1x is needed before readback. If any
  // prerequisite fails, skip the readback - that was previously the behavior
  // for every scaled resolve. If applicable, native resolves due to a scale
  // threshold went to shared memory and are read back directly.
  uint32_t readback_length = written_length;
  uint32_t downscale_pixel_size_log2 = 0;
  uint32_t downscale_tile_count = 0;
  uint64_t downscale_source_offset = 0;
  ID3D12Resource* downscale_source_buffer = nullptr;
  if (is_scaled) {
    // The same destination format and texel size derivation that
    // GetResolveInfo calculated the written extent with.
    downscale_pixel_size_log2 =
        draw_util::GetResolveDownscalePixelSizeLog2(copy_dest_info);
    if (downscale_pixel_size_log2 > 3) {
      // 128bpp - not supported by the tiled scaled addressing reversal in the
      // downscale shader.
      XELOGGPU(
          "Skipping readback of a resolution-scaled resolve to a 128bpp "
          "destination - not supported by the downscale shader");
      return true;
    }
    // The scaled addressing is periodic per guest group - the written extent
    // must be group-aligned for the reversal to be valid (tiled destinations
    // are 32x32-tile-aligned, so this normally holds).
    uint32_t group_bytes_log2 = downscale_pixel_size_log2 <= 2 ? 7 : 6;
    if (written_address & ((UINT32_C(1) << group_bytes_log2) - 1)) {
      XELOGGPU(
          "Skipping readback of a resolution-scaled resolve to 0x{:08X} - the "
          "destination is not aligned to the scaled addressing group size",
          written_address);
      return true;
    }
    uint32_t tile_bytes = (32 * 32) << downscale_pixel_size_log2;
    downscale_tile_count = written_length / tile_bytes;
    if (!downscale_tile_count) {
      return true;
    }
    if (written_length % tile_bytes) {
      // Only whole 32x32-texel tiles are downscaled - don't copy a garbage
      // tail to the guest.
      readback_length = downscale_tile_count * tile_bytes;
      XELOGGPU(
          "Readback of a resolution-scaled resolve to 0x{:08X}: length {} is "
          "not a multiple of the {}-byte tile, truncating to {}",
          written_address, written_length, tile_bytes, readback_length);
    }
    // The scaled resolve range made current by the render target cache during
    // the resolve must contain the written extent.
    uint32_t scale_area = texture_cache_->draw_resolution_scale_x() *
                          texture_cache_->draw_resolution_scale_y();
    uint64_t scaled_start = uint64_t(written_address) * scale_area;
    uint64_t scaled_length = uint64_t(readback_length) * scale_area;
    uint64_t range_start_scaled =
        texture_cache_->GetCurrentScaledResolveRangeStartScaled();
    uint64_t range_length_scaled =
        texture_cache_->GetCurrentScaledResolveRangeLengthScaled();
    if (!range_length_scaled || scaled_start < range_start_scaled ||
        scaled_start + scaled_length >
            range_start_scaled + range_length_scaled) {
      XELOGGPU(
          "Skipping readback of a resolution-scaled resolve to 0x{:08X} - the "
          "written extent is not within the current scaled resolve range",
          written_address);
      return true;
    }
    downscale_source_buffer =
        texture_cache_->GetCurrentScaledResolveBufferResource();
    if (!downscale_source_buffer) {
      return true;
    }
    downscale_source_offset =
        scaled_start -
        texture_cache_->GetCurrentScaledResolveBufferBaseOffset();
  }

  {
    static std::set<uint32_t> gv_sizes;  // each size once, to choose the limit for a game
    if (gv_sizes.size() < 64 && gv_sizes.insert(readback_length).second) {
      XELOGI("Game Vault: resolve read-back of {} bytes (first at 0x{:08X})", readback_length, written_address);
    }
  }
  if (cvars::gv_readback_max_kb > 0 && readback_length > uint32_t(cvars::gv_readback_max_kb) * 1024u) {
    return true;
  }
  // Game Vault: NHL Legacy needs the jerseys it paints while loading, but its whole screen went back every frame too
  // (60 -> 36-50 fps on the Series X, 2026-12-30). A place that rested for 600 frames counts as new again.
  // Only screen-shaped sizes (an odd part of 9 and up: 1280x720 and its halves). Textures and shadow maps are powers of
  // two and always come back: FIFA 13 paints its stadium's shade from a shadow map that is redrawn every frame.
  if (cvars::gv_readback_settle_frames > 0 &&
      (cvars::gv_readback_settle_all ||
       (readback_length > 64u * 1024u && (readback_length >> xe::tzcnt(readback_length)) >= 9))) {
    struct GvSettle {
      uint64_t last_frame = 0;
      uint32_t frames = 0;
    };
    static std::unordered_map<uint64_t, GvSettle> gv_settle;  // only the GPU thread gets here
    if (gv_settle.size() > 4096) {
      gv_settle.clear();
    }
    GvSettle& settle = gv_settle[(uint64_t(written_address) << 32) | readback_length];
    if (frame_current_ > settle.last_frame + (cvars::gv_readback_settle_all ? 120 : 600)) {
      settle.frames = 0;
    }
    if (settle.frames == 0 || frame_current_ != settle.last_frame) {
      ++settle.frames;
      settle.last_frame = frame_current_;
    }
    if (settle.frames > uint32_t(cvars::gv_readback_settle_frames)) {
      return true;
    }
  }
  ReadbackResolveMode readback_mode = GetReadbackResolveMode();
  // Game Vault: "full" waits for the GPU on every read-back. Source engine games need it for their letters (small
  // copies), but waiting on the big ones (whole frames) too made Left 4 Dead 2 play badly with stutters (2026-11-10).
  // Copies above the limit take the fast path. 0 = every copy full, as upstream.
  if (readback_mode == ReadbackResolveMode::kFull && cvars::gv_readback_full_max_kb > 0 &&
      readback_length > uint32_t(cvars::gv_readback_full_max_kb) * 1024u) {
    readback_mode = ReadbackResolveMode::kFast;
    gv_full_stats_.big++;
  }
  uint64_t ring_start = 0;
  const bool deferred = readback_mode == ReadbackResolveMode::kFast &&
                        cvars::readback_resolve_deferred &&
                        GvReadbackRingAllocate(readback_length, &ring_start);
  ReadbackBuffer deferred_rb;  // not used when deferred
  ReadbackBuffer& rb =
      deferred ? deferred_rb
               : readback_buffers_[MakeReadbackResolveKey(written_address,
                                                          written_length)];
  rb.last_used_frame = frame_current_;

  uint32_t write_index = rb.current_index;
  uint32_t size = AlignReadbackBufferSize(readback_length);

  // Allocate/resize write buffer if needed
  if (!deferred && size > rb.sizes[write_index]) {
    const ui::d3d12::D3D12Provider& provider = GetD3D12Provider();
    ID3D12Device* device = provider.GetDevice();
    D3D12_RESOURCE_DESC buffer_desc;
    ui::d3d12::util::FillBufferResourceDesc(buffer_desc, size,
                                            D3D12_RESOURCE_FLAG_NONE);
    ID3D12Resource* buffer;
    if (SUCCEEDED(device->CreateCommittedResource(
            &ui::d3d12::util::kHeapPropertiesReadback,
            provider.GetHeapFlagCreateNotZeroed(), &buffer_desc,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&buffer)))) {
      if (rb.buffers[write_index] != nullptr) {
        rb.buffers[write_index]->Release();
      }
      rb.buffers[write_index] = buffer;
      rb.sizes[write_index] = size;
    } else {
      xe::spartan::gpu_memory_short = true;  // Game Vault (spartan_trace.h)
      XELOGE("Failed to create a {} MB readback buffer", size >> 20);
      return true;
    }
  }

  uint32_t read_index = readback_mode == ReadbackResolveMode::kFast
                            ? 1 - write_index
                            : write_index;
  bool read_cache_miss = !deferred &&
                         readback_mode == ReadbackResolveMode::kFast &&
                         (rb.buffers[read_index] == nullptr ||
                          readback_length > rb.sizes[read_index]);
  // The next use of this read-back writes the other buffer and reads this one.
  rb.current_index = 1 - write_index;
  ++gv_timing::readbacks;
  if (readback_mode != ReadbackResolveMode::kFast || read_cache_miss) {
    ++gv_timing::readback_waits;
  }
  ID3D12Resource* copy_dest =
      deferred ? gv_readback_ring_.Get() : rb.buffers[write_index];
  const UINT64 copy_dest_offset =
      deferred ? ring_start % gv_readback_ring_->GetDesc().Width : 0;

  if (is_scaled) {
    // Scaled path: downscale on the GPU, then copy the 1x data to the
    // readback buffer.
    if (size > resolve_downscale_buffer_size_) {
      const ui::d3d12::D3D12Provider& provider = GetD3D12Provider();
      ID3D12Device* device = provider.GetDevice();
      D3D12_RESOURCE_DESC buffer_desc;
      ui::d3d12::util::FillBufferResourceDesc(
          buffer_desc, size, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
      ID3D12Resource* buffer;
      if (SUCCEEDED(device->CreateCommittedResource(
              &ui::d3d12::util::kHeapPropertiesDefault,
              provider.GetHeapFlagCreateNotZeroed(), &buffer_desc,
              D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
              IID_PPV_ARGS(&buffer)))) {
        // Defer the release of the old buffer - it may still be referenced
        // by commands recorded for previous resolves.
        if (resolve_downscale_buffer_) {
          resources_for_deletion_.emplace_back(
              GetCurrentSubmission(), resolve_downscale_buffer_.Detach());
        }
        resolve_downscale_buffer_.Attach(buffer);
        resolve_downscale_buffer_size_ = size;
      } else {
        XELOGE("Failed to create a {} MB resolve downscale buffer", size >> 20);
        return true;
      }
    }

    ui::d3d12::util::DescriptorCpuGpuHandlePair downscale_descriptors[2];
    if (!RequestOneUseSingleViewDescriptors(2, downscale_descriptors)) {
      XELOGE("Failed to allocate descriptors for the resolve downscale");
      return true;
    }

    const ui::d3d12::D3D12Provider& provider = GetD3D12Provider();
    ID3D12Device* device = provider.GetDevice();
    uint32_t scale_area = texture_cache_->draw_resolution_scale_x() *
                          texture_cache_->draw_resolution_scale_y();
    // Both offsets are group-aligned, so they also satisfy the 16-byte raw
    // view alignment.
    uint32_t aligned_scaled_length =
        uint32_t(xe::align<uint64_t>(uint64_t(readback_length) * scale_area,
                                     D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT));
    ui::d3d12::util::CreateBufferRawSRV(
        device, downscale_descriptors[0].first, downscale_source_buffer,
        aligned_scaled_length, downscale_source_offset);
    uint32_t aligned_readback_length =
        xe::align(readback_length, uint32_t(D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT));
    ui::d3d12::util::CreateBufferRawUAV(device, downscale_descriptors[1].first,
                                        resolve_downscale_buffer_.Get(),
                                        aligned_readback_length, 0);

    // The resolve wrote to the scaled resolve buffer via a UAV - transition
    // it to a shader resource for the downscale.
    texture_cache_->TransitionCurrentScaledResolveRange(
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    SubmitBarriers();

    SetExternalPipeline(resolve_downscale_pipeline_.Get());
    deferred_command_list_.D3DSetComputeRootSignature(
        resolve_downscale_root_signature_.Get());
    ResolveDownscaleConstants downscale_constants;
    downscale_constants.scale_x = texture_cache_->draw_resolution_scale_x();
    downscale_constants.scale_y = texture_cache_->draw_resolution_scale_y();
    downscale_constants.pixel_size_log2 = downscale_pixel_size_log2;
    downscale_constants.tile_count = downscale_tile_count;
    // The source SRV is created at the offset of the written extent, so the
    // shader reads from the start of the bound range.
    downscale_constants.source_offset_bytes = 0;
    downscale_constants.half_pixel_offset =
        uint32_t(cvars::readback_resolve_half_pixel_offset);
    deferred_command_list_.D3DSetComputeRoot32BitConstants(
        UINT(ResolveDownscaleRootParameter::kConstants),
        sizeof(downscale_constants) / sizeof(uint32_t), &downscale_constants,
        0);
    deferred_command_list_.D3DSetComputeRootDescriptorTable(
        UINT(ResolveDownscaleRootParameter::kSource),
        downscale_descriptors[0].second);
    deferred_command_list_.D3DSetComputeRootDescriptorTable(
        UINT(ResolveDownscaleRootParameter::kDestination),
        downscale_descriptors[1].second);
    // One thread group per 32x32 tile.
    deferred_command_list_.D3DDispatch(downscale_tile_count, 1, 1);

    // Copy the downscaled data to the readback buffer.
    PushTransitionBarrier(resolve_downscale_buffer_.Get(),
                          D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                          D3D12_RESOURCE_STATE_COPY_SOURCE);
    SubmitBarriers();
    deferred_command_list_.D3DCopyBufferRegion(copy_dest, copy_dest_offset,
                                               resolve_downscale_buffer_.Get(),
                                               0, readback_length);
    // Return the buffers to their steady states.
    PushTransitionBarrier(resolve_downscale_buffer_.Get(),
                          D3D12_RESOURCE_STATE_COPY_SOURCE,
                          D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    texture_cache_->TransitionCurrentScaledResolveRange(
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    SubmitBarriers();
  } else {
    // Non-scaled path: copy resolved data from the shared memory to the
    // current frame's buffer.
    shared_memory_->UseAsCopySource();
    SubmitBarriers();
    ID3D12Resource* shared_memory_buffer = shared_memory_->GetBuffer();
    deferred_command_list_.D3DCopyBufferRegion(
        copy_dest, copy_dest_offset, shared_memory_buffer, written_address,
        readback_length);
  }

  if (deferred) {
    // Game Vault: an older read-back of the same memory that hasn't landed yet
    // is obsolete now - and harmful: copying it into guest memory later marks
    // those pages as changed by the CPU, so the next texture load re-uploads
    // that older picture over the newer resolve the GPU already wrote there.
    // Naughty Bear resolves its scene to one address twice a frame and pastes
    // it back in between, so last frame's final image kept replacing the
    // island (only sea was left, 2026-11-01). Drop such entries; partially
    // overlapping ones stay, so no other guest bytes are lost.
    for (auto it = gv_readback_pending_.begin();
         cvars::gv_drop_superseded_readbacks && it != gv_readback_pending_.end();) {
      if (it->address >= written_address &&
          uint64_t(it->address) + it->length <=
              uint64_t(written_address) + readback_length) {
        it = gv_readback_pending_.erase(it);
      } else {
        ++it;
      }
    }
    gv_readback_pending_.push_back(
        {ring_start, readback_length, written_address, GetCurrentSubmission()});
    return true;
  }

  if (readback_mode != ReadbackResolveMode::kFast) {
    // Wait for GPU to finish (accurate but slow)
    auto gv_t0 = std::chrono::steady_clock::now();
    bool gv_ok = AwaitAllQueueOperationsCompletion();
    auto gv_now = std::chrono::steady_clock::now();
    gv_full_stats_.count++;
    gv_full_stats_.bytes += readback_length;
    gv_full_stats_.max_bytes = std::max(gv_full_stats_.max_bytes, readback_length);
    gv_full_stats_.wait_us += uint64_t(
        std::chrono::duration_cast<std::chrono::microseconds>(gv_now - gv_t0).count());
    if (gv_now - gv_full_stats_.since >= std::chrono::seconds(1)) {   // once a second, for reports
      XELOGI("Game Vault: full read-backs last second: {} ({} KB, biggest {} KB), waited {} ms; {} big ones fast",
             gv_full_stats_.count, gv_full_stats_.bytes / 1024, gv_full_stats_.max_bytes / 1024,
             gv_full_stats_.wait_us / 1000, gv_full_stats_.big);
      gv_full_stats_ = GvFullStats{};
      gv_full_stats_.since = gv_now;
    }
    if (!gv_ok) {
      return true;
    }
  } else if (read_cache_miss) {
    // Delayed sync, but the previous buffer doesn't exist - use the current
    // buffer with a sync as a fallback.
    read_index = write_index;
    if (!AwaitAllQueueOperationsCompletion()) {
      return true;
    }
  }

  ID3D12Resource* read_source = rb.buffers[read_index];
  if (read_source != nullptr && readback_length <= rb.sizes[read_index]) {
    D3D12_RANGE readback_range;
    readback_range.Begin = 0;
    readback_range.End = readback_length;
    void* readback_mapping;
    if (SUCCEEDED(read_source->Map(0, &readback_range, &readback_mapping))) {
      // Memory accessibility already checked at the start of this function
      // chrispy: this memcpy needs to be optimized as much as possible
      auto physaddr = memory_->TranslatePhysical(written_address);
      memory::vastcpy(physaddr, (uint8_t*)readback_mapping, readback_length);
      D3D12_RANGE readback_write_range = {};
      read_source->Unmap(0, &readback_write_range);
    }
  }
  return true;
}

bool D3D12CommandProcessor::GvReadbackRingAllocate(uint32_t length,
                                                   uint64_t* start_out) {
  constexpr uint64_t kRingSize = uint64_t(64) << 20;
  if (length > kRingSize / 4 || gv_readback_ring_failed_) {
    return false;
  }
  if (!gv_readback_ring_) {
    const ui::d3d12::D3D12Provider& provider = GetD3D12Provider();
    D3D12_RESOURCE_DESC desc;
    ui::d3d12::util::FillBufferResourceDesc(desc, kRingSize,
                                            D3D12_RESOURCE_FLAG_NONE);
    void* mapping = nullptr;
    if (FAILED(provider.GetDevice()->CreateCommittedResource(
            &ui::d3d12::util::kHeapPropertiesReadback,
            provider.GetHeapFlagCreateNotZeroed(), &desc,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
            IID_PPV_ARGS(&gv_readback_ring_))) ||
        FAILED(gv_readback_ring_->Map(0, nullptr, &mapping))) {
      XELOGE("Game Vault: no resolve read-back ring, reading back as before");
      gv_readback_ring_.Reset();
      gv_readback_ring_failed_ = true;
      return false;
    }
    gv_readback_ring_mapping_ = static_cast<uint8_t*>(mapping);
  }
  const uint64_t aligned = xe::align(uint64_t(length), uint64_t(256));
  uint64_t start = gv_readback_ring_head_;
  const uint64_t position = start % kRingSize;
  if (position + aligned > kRingSize) {
    start += kRingSize - position;  // no read-back wraps around the end
  }
  // The space must not hold a read-back that is still on its way. Older
  // submissions can be awaited; one in the open submission cannot (the copy is
  // not submitted yet): then this one is read back as before.
  while (!gv_readback_pending_.empty() &&
         gv_readback_pending_.front().start + kRingSize < start + aligned) {
    const uint64_t submission = gv_readback_pending_.front().submission;
    if (submission >= GetCurrentSubmission()) {
      return false;
    }
    CheckSubmissionCompletion(submission);  // copies what has completed
    if (!gv_readback_pending_.empty() &&
        gv_readback_pending_.front().submission == submission &&
        GetCompletedSubmission() < submission) {
      return false;  // could not await it
    }
  }
  gv_readback_ring_head_ = start + aligned;
  *start_out = start;
  return true;
}

void D3D12CommandProcessor::GvPumpReadbacks() {
  for (auto it = gv_probes.begin(); it != gv_probes.end();) {
    if (GetCompletedSubmission() < it->submission) {
      ++it;
      continue;
    }
    void* mapping = nullptr;
    D3D12_RANGE range = {0, it->size};
    if (SUCCEEDED(it->buffer->Map(0, &range, &mapping))) {
      FILE* f = xe::filesystem::OpenFile(xe::filesystem::GetUserFolder() / (it->name + ".bin"), "wb");
      if (f) {
        std::fwrite(mapping, 1, it->size, f);
        std::fclose(f);
      }
      D3D12_RANGE none = {0, 0};
      it->buffer->Unmap(0, &none);
    }
    it->buffer->Release();
    it = gv_probes.erase(it);
  }
  if (gv_probe_pending && GetCompletedSubmission() >= gv_probe_submission) {
    gv_probe_pending = false;
    void* mapping = nullptr;
    D3D12_RANGE range = {0, gv_probe_size};
    if (SUCCEEDED(gv_probe_buffer->Map(0, &range, &mapping))) {
      FILE* f = xe::filesystem::OpenFile(xe::filesystem::GetUserFolder() / "gv_probe.bin", "wb");
      if (f) {
        std::fwrite(mapping, 1, gv_probe_size, f);
        std::fclose(f);
      }
      D3D12_RANGE none = {0, 0};
      gv_probe_buffer->Unmap(0, &none);
    }
  }
  if (gv_readback_pending_.empty() || !gv_readback_ring_mapping_) {
    return;
  }
  const uint64_t ring_size = gv_readback_ring_->GetDesc().Width;
  const uint64_t completed = GetCompletedSubmission();
  while (!gv_readback_pending_.empty() &&
         gv_readback_pending_.front().submission <= completed) {
    const GvPendingReadback& readback = gv_readback_pending_.front();
    if (!readback.exports.empty()) {
      // Only the bytes the draw changed, as the game may write around them.
      const uint8_t* before = gv_readback_ring_mapping_ + readback.start % ring_size;
      const uint8_t* after = before + readback.length;
      for (const auto& range : readback.exports) {
        uint8_t* guest = memory_->TranslatePhysical(range.first);
        uint32_t i = 0;
        for (; i + 8 <= range.second; i += 8) {
          uint64_t a, b;
          std::memcpy(&a, after + i, 8);
          std::memcpy(&b, before + i, 8);
          if (a == b) continue;
          for (uint32_t j = i; j < i + 8; ++j) {
            if (after[j] != before[j]) guest[j] = after[j];
          }
        }
        for (; i < range.second; ++i) {
          if (after[i] != before[i]) guest[i] = after[i];
        }
        before += range.second;
        after += range.second;
      }
      --gv_exports_pending_;
      gv_readback_pending_.pop_front();
      continue;
    }
    memory::vastcpy(memory_->TranslatePhysical(readback.address),
                    gv_readback_ring_mapping_ + readback.start % ring_size,
                    readback.length);
    gv_readback_pending_.pop_front();
  }
}

// Game Vault: where the GPU thread's submissions spend their time (for the
// frame rate log line): submissions, then ns in the replay of the recorded
// commands, Close, ExecuteCommandLists and the fence signal, and waits for the
// GPU to finish (count, ns), and the occlusion query waits (count, ns).
static std::atomic<uint64_t> gv_submit_stats[9];
static uint64_t GvNowNs() {
  return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                      std::chrono::steady_clock::now().time_since_epoch())
                      .count());
}
void GameVaultTakeSubmitStats(uint64_t out[9]) {
  for (int i = 0; i < 9; ++i) out[i] = gv_submit_stats[i].exchange(0);
}

void D3D12CommandProcessor::CheckSubmissionCompletion(
    uint64_t await_submission) {
  if (await_submission >= GetCurrentSubmission()) {
    if (submission_open_) {
      EndSubmission(false);
    }
    // Ending an open submission should result in queue operations done directly
    // (like UpdateTileMappings) to be tracked within the scope of that
    // submission, but just in case of a failure, or queue operations being done
    // outside of a submission, await explicitly.
    if (queue_operations_done_since_submission_signal_) {
      ID3D12CommandQueue* direct_queue = GetD3D12Provider().GetDirectQueue();
      if (SUCCEEDED(queue_operations_since_submission_completion_timeline_
                        ->SignalAndAdvance(direct_queue)) &&
          queue_operations_since_submission_completion_timeline_
              ->AwaitAllSubmissions()) {
        queue_operations_done_since_submission_signal_ = false;
      } else {
        XELOGE(
            "Failed to await the completion of an out-of-submission "
            "Direct3D 12 queue operation");
      }
    }
    // A submission won't be ended if it hasn't been started, or if ending
    // has failed - clamp the index.
    await_submission = GetCurrentSubmission() - 1;
  }

  const uint64_t gv_w0 = GvNowNs();
  const uint64_t gv_done_before = GetCompletedSubmission();
  {
    std::optional<xe::spartan::GpuPhaseScope> spartan_await;
    if (await_submission > gv_done_before) spartan_await.emplace(xe::spartan::GpuPhase::kAwaitGpu);
    completion_timeline_->AwaitSubmissionAndUpdateCompleted(await_submission);
  }
  if (await_submission > gv_done_before) {
    gv_submit_stats[5]++;
    gv_submit_stats[6] += GvNowNs() - gv_w0;
    if (cvars::gv_gpu_timing) {
      std::lock_guard<std::mutex> lock(gv_timing::mutex);
      ++gv_timing::wait_callers[uintptr_t(_ReturnAddress())];
    }
  }
  gv_timing::Harvest(GetCompletedSubmission());
  GvPumpReadbacks();

  const uint64_t completed_submission = GetCompletedSubmission();

  // Reclaim command allocators.
  while (command_allocator_submitted_first_) {
    if (command_allocator_submitted_first_->last_usage_submission >
        completed_submission) {
      break;
    }
    if (command_allocator_writable_last_) {
      command_allocator_writable_last_->next =
          command_allocator_submitted_first_;
    } else {
      command_allocator_writable_first_ = command_allocator_submitted_first_;
    }
    command_allocator_writable_last_ = command_allocator_submitted_first_;
    command_allocator_submitted_first_ =
        command_allocator_submitted_first_->next;
    command_allocator_writable_last_->next = nullptr;
  }
  if (!command_allocator_submitted_first_) {
    command_allocator_submitted_last_ = nullptr;
  }

  // Release single-use bindless descriptors.
  while (!view_bindless_one_use_descriptors_.empty()) {
    if (view_bindless_one_use_descriptors_.front().second >
        completed_submission) {
      break;
    }
    ReleaseViewBindlessDescriptorImmediately(
        view_bindless_one_use_descriptors_.front().first);
    view_bindless_one_use_descriptors_.pop_front();
  }

  // Delete transient resources marked for deletion.
  while (!resources_for_deletion_.empty()) {
    if (resources_for_deletion_.front().first > completed_submission) {
      break;
    }
    resources_for_deletion_.front().second->Release();
    resources_for_deletion_.pop_front();
  }

  shared_memory_->CompletedSubmissionUpdated();

  render_target_cache_->CompletedSubmissionUpdated();

  primitive_processor_->CompletedSubmissionUpdated();

  texture_cache_->CompletedSubmissionUpdated(completed_submission);

  // Pull completed query resolves so logical ZPD reports can retire.
  PumpQueryResolves();
}

bool D3D12CommandProcessor::BeginSubmission(bool is_guest_command) {
#if XE_GPU_FINE_GRAINED_DRAW_SCOPES
  SCOPE_profile_cpu_f("gpu");
#endif  // XE_GPU_FINE_GRAINED_DRAW_SCOPES

  if (device_removed_) {
    return false;
  }

  bool is_opening_frame = is_guest_command && !frame_open_;
  if (submission_open_ && !is_opening_frame) {
    return true;
  }

  // Check if the device is still available.
  ID3D12Device* device = GetD3D12Provider().GetDevice();
  HRESULT device_removed_reason = device->GetDeviceRemovedReason();
  if (FAILED(device_removed_reason)) {
    device_removed_ = true;
    XELOGE("Game Vault: graphics device lost, reason {:08X}",
           uint32_t(device_removed_reason));
    GetD3D12Provider().LogDeviceRemovedData();
    graphics_system_->OnHostGpuLossFromAnyThread(device_removed_reason !=
                                                 DXGI_ERROR_DEVICE_REMOVED);
    return false;
  }

  // Check the fence - needed for all kinds of submissions (to reclaim transient
  // resources early) and specifically for frames (not to queue too many), and
  // await the availability of the current frame.
  CheckSubmissionCompletion(
      is_opening_frame
          ? closed_frame_submissions_[frame_current_ % kQueueFrames]
          : 0);
  // TODO(Triang3l): If failed to await (completed submission < awaited frame
  // submission), do something like dropping the draw command that wanted to
  // open the frame.
  if (is_opening_frame) {
    // Update the completed frame index, also obtaining the actual completed
    // frame number (since the CPU may be actually less than 3 frames behind)
    // before reclaiming resources tracked with the frame number.
    frame_completed_ =
        std::max(frame_current_, uint64_t(kQueueFrames)) - kQueueFrames;
    for (uint64_t frame = frame_completed_ + 1; frame < frame_current_;
         ++frame) {
      if (closed_frame_submissions_[frame % kQueueFrames] >
          GetCompletedSubmission()) {
        break;
      }
      frame_completed_ = frame;
    }
  }

  if (!submission_open_) {
    submission_open_ = true;

    // Start a new deferred command list - will submit it to the real one in the
    // end of the submission (when async pipeline creation requests are
    // fulfilled).
    deferred_command_list_.Reset();
    if (cvars::gv_gpu_timing) {
      gv_timing::submission_handle = gv_timing::Begin(
          GetD3D12Provider(), deferred_command_list_,
          {gv_timing::kSubmissionKey, 0});
    }

    // Resume the active query segment.
    if (GetZPDMode() != ZPDMode::kFake && zpd_active_segment_.logical_active) {
      OpenQuerySegment(false);
    }

    // Reset cached state of the command list.
    ff_viewport_update_needed_ = true;
    ff_scissor_update_needed_ = true;
    ff_blend_factor_update_needed_ = true;
    ff_stencil_ref_update_needed_ = true;
    current_guest_pipeline_ = nullptr;
    current_external_pipeline_ = nullptr;
    current_graphics_root_signature_ = nullptr;
    current_graphics_root_up_to_date_ = 0;
    if (bindless_resources_used_) {
      deferred_command_list_.SetDescriptorHeaps(view_bindless_heap_,
                                                sampler_bindless_heap_current_);
    } else {
      view_bindful_heap_current_ = nullptr;
      sampler_bindful_heap_current_ = nullptr;
    }
    primitive_topology_ = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;

    render_target_cache_->BeginSubmission();

    primitive_processor_->BeginSubmission();

    texture_cache_->BeginSubmission(GetCurrentSubmission());
  }

  if (is_opening_frame) {
    frame_open_ = true;

    // Game Vault: the two buffers of a read-back swap at each use of it (end of
    // IssueCopy_ReadbackResolvePath), not at each frame: a game that resolves
    // every other frame (30 fps on a 60 Hz screen, GTA IV's streets) always found
    // the other buffer empty and waited for the GPU each time (2026-10-27).

    // Evict old readback buffers only when map gets too large to prevent
    // unbounded memory growth. Don't do this every frame as it's expensive.
    if (readback_buffers_.size() > kMaxReadbackBuffers) {
      for (auto it = readback_buffers_.begin();
           it != readback_buffers_.end();) {
        // Evict if not used recently
        if (frame_current_ > kReadbackBufferEvictionAgeFrames &&
            it->second.last_used_frame <
                frame_current_ - kReadbackBufferEvictionAgeFrames) {
          // Release both buffers
          if (it->second.buffers[0] != nullptr) {
            it->second.buffers[0]->Release();
          }
          if (it->second.buffers[1] != nullptr) {
            it->second.buffers[1]->Release();
          }
          it = readback_buffers_.erase(it);
        } else {
          ++it;
        }
      }
    }

    // Reset bindings that depend on the data stored in the pools.
    std::memset(current_float_constant_map_vertex_, 0,
                sizeof(current_float_constant_map_vertex_));
    std::memset(current_float_constant_map_pixel_, 0,
                sizeof(current_float_constant_map_pixel_));
    cbuffer_binding_system_.up_to_date = false;
    cbuffer_binding_float_vertex_.up_to_date = false;
    cbuffer_binding_float_pixel_.up_to_date = false;
    cbuffer_binding_bool_loop_.up_to_date = false;
    cbuffer_binding_fetch_.up_to_date = false;
    current_shared_memory_binding_is_uav_.reset();
    if (bindless_resources_used_) {
      cbuffer_binding_descriptor_indices_vertex_.up_to_date = false;
      cbuffer_binding_descriptor_indices_pixel_.up_to_date = false;
    } else {
      draw_view_bindful_heap_index_ =
          ui::d3d12::D3D12DescriptorHeapPool::kHeapIndexInvalid;
      draw_sampler_bindful_heap_index_ =
          ui::d3d12::D3D12DescriptorHeapPool::kHeapIndexInvalid;
      bindful_textures_written_vertex_ = false;
      bindful_textures_written_pixel_ = false;
      bindful_samplers_written_vertex_ = false;
      bindful_samplers_written_pixel_ = false;
    }

    // Reclaim pool pages - no need to do this every small submission since some
    // may be reused.
    constant_buffer_pool_->Reclaim(frame_completed_);
    if (!bindless_resources_used_) {
      view_bindful_heap_pool_->Reclaim(frame_completed_);
      sampler_bindful_heap_pool_->Reclaim(frame_completed_);
    }

    pix_capturing_ =
        pix_capture_requested_.exchange(false, std::memory_order_relaxed);
    if (pix_capturing_) {
      IDXGraphicsAnalysis* graphics_analysis =
          GetD3D12Provider().GetGraphicsAnalysis();
      if (graphics_analysis != nullptr) {
        graphics_analysis->BeginCapture();
      }
    }

    primitive_processor_->BeginFrame();

    texture_cache_->BeginFrame();
  }

  return true;
}

bool D3D12CommandProcessor::EndSubmission(bool is_swap) {
  const ui::d3d12::D3D12Provider& provider = GetD3D12Provider();

  // Make sure there is a command allocator to write commands to.
  if (submission_open_ && !command_allocator_writable_first_) {
    ID3D12CommandAllocator* command_allocator;
    if (FAILED(provider.GetDevice()->CreateCommandAllocator(
            D3D12_COMMAND_LIST_TYPE_DIRECT,
            IID_PPV_ARGS(&command_allocator)))) {
      XELOGE("Failed to create a command allocator");
      // Try to submit later. Completely dropping the submission is not
      // permitted because resources would be left in an undefined state.
      return false;
    }
    command_allocator_writable_first_ = new CommandAllocator;
    command_allocator_writable_first_->command_allocator = command_allocator;
    command_allocator_writable_first_->last_usage_submission = 0;
    command_allocator_writable_first_->next = nullptr;
    command_allocator_writable_last_ = command_allocator_writable_first_;
  }

  bool is_closing_frame = is_swap && frame_open_;

  if (is_closing_frame) {
    texture_cache_->EndFrame();

    primitive_processor_->EndFrame();
  }

  if (submission_open_) {
    assert_false(scratch_buffer_used_);

    // We can't close the command list with an active query - D3D12 requirement.
    // Close the active segment and emit ResolveQueryData before executing.
    if (GetZPDMode() != ZPDMode::kFake) {
      CloseQuerySegment();
      RecordZPDResolveBatch();
    }

    pipeline_cache_->EndSubmission();

    // Submit barriers now because resources with the queued barriers may be
    // destroyed between frames.
    SubmitBarriers();
    gv_timing::End(deferred_command_list_, gv_timing::submission_handle);
    gv_timing::submission_handle = UINT32_MAX;
    gv_timing::Submit(deferred_command_list_, GetCurrentSubmission());

    // TODO(Triang3l): Error checking.

    ID3D12CommandQueue* direct_queue = provider.GetDirectQueue();

    // Submit the deferred command list.
    // Only one deferred command list must be executed in the same
    // ExecuteCommandLists - the boundaries of ExecuteCommandLists are a full
    // UAV and aliasing barrier, and subsystems of the emulator assume it
    // happens between Xenia submissions.
    ID3D12CommandAllocator* command_allocator =
        command_allocator_writable_first_->command_allocator;
    const uint64_t gv_t0 = GvNowNs();
    if (deferred_command_list_.GvReplayActive()) {
      deferred_command_list_.GvReplayFinish();
    } else {
      command_allocator->Reset();
      command_list_->Reset(command_allocator, nullptr);
      deferred_command_list_.Execute(command_list_, command_list_1_,
                                     command_list_2_);
    }
    const uint64_t gv_t1 = GvNowNs();
    command_list_->Close();
    const uint64_t gv_t2 = GvNowNs();
    ID3D12CommandList* execute_command_lists[] = {command_list_};
    direct_queue->ExecuteCommandLists(1, execute_command_lists);
    const uint64_t gv_t3 = GvNowNs();
    gv_submit_stats[0]++;
    gv_submit_stats[1] += gv_t1 - gv_t0;
    gv_submit_stats[2] += gv_t2 - gv_t1;
    gv_submit_stats[3] += gv_t3 - gv_t2;
    command_allocator_writable_first_->last_usage_submission =
        GetCurrentSubmission();
    if (command_allocator_submitted_last_) {
      command_allocator_submitted_last_->next =
          command_allocator_writable_first_;
    } else {
      command_allocator_submitted_first_ = command_allocator_writable_first_;
    }
    command_allocator_submitted_last_ = command_allocator_writable_first_;
    command_allocator_writable_first_ = command_allocator_writable_first_->next;
    command_allocator_submitted_last_->next = nullptr;
    if (!command_allocator_writable_first_) {
      command_allocator_writable_last_ = nullptr;
    }
    const uint64_t gv_t4 = GvNowNs();
    completion_timeline_->SignalAndAdvance(direct_queue);
    gv_submit_stats[4] += GvNowNs() - gv_t4;

    submission_open_ = false;

    // Pump ZPD query process. This drains any resolves that became readable
    // from completed work and retires reports unblocked by those resolves.
    // Strict mode may block here before any guest visible progress continues.
    PumpQueryResolves();
    PumpPendingRetire();

    // Queue operations done directly (like UpdateTileMappings) will be awaited
    // alongside the last submission if needed.
    queue_operations_done_since_submission_signal_ = false;
  }

  if (is_closing_frame) {
    if (cvars::clear_memory_page_state) {
      shared_memory_->SetSystemPageBlocksValidWithGpuDataWritten();
    }
    // Close the capture after submitting.
    if (pix_capturing_) {
      IDXGraphicsAnalysis* graphics_analysis = provider.GetGraphicsAnalysis();
      if (graphics_analysis != nullptr) {
        graphics_analysis->EndCapture();
      }
      pix_capturing_ = false;
    }
    frame_open_ = false;
    // Submission already closed now, so minus 1.
    closed_frame_submissions_[(frame_current_++) % kQueueFrames] =
        GetCurrentSubmission() - 1;

    // Game Vault: nearly out of memory (the Xbox driver writes to a null pointer
    // when it cannot get more): render targets unused for 5 s go.
    if (cvars::gv_memory_trim_percent > 0 &&
        int32_t(xe::gv_perf::app_memory_percent.load(std::memory_order_relaxed)) >=
            cvars::gv_memory_trim_percent) {
      static uint64_t gv_last_trim = 0;
      const uint64_t gv_now = xe::Clock::QueryHostUptimeMillis();
      if (gv_now - gv_last_trim >= 2000) {
        gv_last_trim = gv_now;
        if (render_target_cache_->GvTrimUnused(5000, true) &&
            AwaitAllQueueOperationsCompletion()) {
          render_target_cache_->GvTrimUnused(5000, false);
        }
      }
    }

    if (cache_clear_requested_ && AwaitAllQueueOperationsCompletion()) {
      cache_clear_requested_ = false;

      ClearCommandAllocatorCache();

      ui::d3d12::util::ReleaseAndNull(scratch_buffer_);
      scratch_buffer_size_ = 0;

      if (bindless_resources_used_) {
        texture_cache_bindless_sampler_map_.clear();
        for (const auto& sampler_bindless_heap_overflowed :
             sampler_bindless_heaps_overflowed_) {
          sampler_bindless_heap_overflowed.first->Release();
        }
        sampler_bindless_heaps_overflowed_.clear();
        sampler_bindless_heap_allocated_ = 0;
      } else {
        sampler_bindful_heap_pool_->ClearCache();
        view_bindful_heap_pool_->ClearCache();
      }
      constant_buffer_pool_->ClearCache();

      texture_cache_->ClearCache();

      // Not clearing the root signatures as they're referenced by pipelines,
      // which are not destroyed.

      primitive_processor_->ClearCache();

      render_target_cache_->ClearCache();

      shared_memory_->ClearCache();
    }
  }

  return true;
}

bool D3D12CommandProcessor::CanEndSubmissionImmediately() const {
  return !submission_open_ || !pipeline_cache_->IsCreatingPipelines();
}

void D3D12CommandProcessor::ClearCommandAllocatorCache() {
  while (command_allocator_submitted_first_) {
    auto next = command_allocator_submitted_first_->next;
    command_allocator_submitted_first_->command_allocator->Release();
    delete command_allocator_submitted_first_;
    command_allocator_submitted_first_ = next;
  }
  command_allocator_submitted_last_ = nullptr;
  while (command_allocator_writable_first_) {
    auto next = command_allocator_writable_first_->next;
    command_allocator_writable_first_->command_allocator->Release();
    delete command_allocator_writable_first_;
    command_allocator_writable_first_ = next;
  }
  command_allocator_writable_last_ = nullptr;
}

void D3D12CommandProcessor::UpdateFixedFunctionState(
    const draw_util::ViewportInfo& viewport_info,
    const draw_util::Scissor& scissor, bool primitive_polygonal,
    reg::RB_DEPTHCONTROL normalized_depth_control,
    uint32_t normalized_color_mask,
    uint32_t bound_depth_and_color_render_target_bits) {
#if XE_GPU_FINE_GRAINED_DRAW_SCOPES
  SCOPE_profile_cpu_f("gpu");
#endif  // XE_GPU_FINE_GRAINED_DRAW_SCOPES

  // Viewport.
  D3D12_VIEWPORT viewport;
  viewport.TopLeftX = float(viewport_info.xy_offset[0]);
  viewport.TopLeftY = float(viewport_info.xy_offset[1]);
  viewport.Width = float(viewport_info.xy_extent[0]);
  viewport.Height = float(viewport_info.xy_extent[1]);
  viewport.MinDepth = viewport_info.z_min;
  viewport.MaxDepth = viewport_info.z_max;
  SetViewport(viewport);

  // Scissor.
  D3D12_RECT scissor_rect;
  scissor_rect.left = LONG(scissor.offset[0]);
  scissor_rect.top = LONG(scissor.offset[1]);
  scissor_rect.right = LONG(scissor.offset[0] + scissor.extent[0]);
  scissor_rect.bottom = LONG(scissor.offset[1] + scissor.extent[1]);
  SetScissorRect(scissor_rect);

  if (render_target_cache_->GetPath() ==
      RenderTargetCache::Path::kHostRenderTargets) {
    const RegisterFile& regs = *register_file_;

    // Blend factor.
    float blend_factor[] = {
        regs.Get<float>(XE_GPU_REG_RB_BLEND_RED),
        regs.Get<float>(XE_GPU_REG_RB_BLEND_GREEN),
        regs.Get<float>(XE_GPU_REG_RB_BLEND_BLUE),
        regs.Get<float>(XE_GPU_REG_RB_BLEND_ALPHA),
    };
    if (!GetD3D12Provider().IsAlphaBlendFactorSupported()) {
      bool color_uses_constant_color = false;
      bool color_uses_constant_alpha = false;
      for (uint32_t i = 0; i < xenos::kMaxColorRenderTargets; ++i) {
        // Ignore unbound targets and targets that don't write RGB, since their
        // color blend factors don't affect the host output merger.
        if (!(bound_depth_and_color_render_target_bits &
              (uint32_t(1) << (1 + i))) ||
            !((normalized_color_mask >> (i * 4)) & 0b0111)) {
          continue;
        }
        auto blend_control = regs.Get<reg::RB_BLENDCONTROL>(
            reg::RB_BLENDCONTROL::rt_register_indices[i]);
        // Direct3D 12 ignores blend factors for MIN and MAX.
        if (blend_control.color_comb_fcn == xenos::BlendOp::kMin ||
            blend_control.color_comb_fcn == xenos::BlendOp::kMax) {
          continue;
        }
        const xenos::BlendFactor color_blend_factors[] = {
            blend_control.color_srcblend, blend_control.color_destblend};
        for (xenos::BlendFactor color_blend_factor : color_blend_factors) {
          switch (color_blend_factor) {
            case xenos::BlendFactor::kConstantColor:
            case xenos::BlendFactor::kOneMinusConstantColor:
              color_uses_constant_color = true;
              break;
            case xenos::BlendFactor::kConstantAlpha:
            case xenos::BlendFactor::kOneMinusConstantAlpha:
              color_uses_constant_alpha = true;
              break;
            default:
              break;
          }
        }
      }
      // Legacy D3D12 has only a four-component constant-color factor. If the
      // draw needs only the scalar constant-alpha factor, emulate it by
      // replicating A. Mixed constant-color and constant-alpha use can't be
      // represented exactly, so preserve the color factor in that case.
      if (color_uses_constant_alpha && !color_uses_constant_color) {
        blend_factor[0] = blend_factor[3];
        blend_factor[1] = blend_factor[3];
        blend_factor[2] = blend_factor[3];
      }
    }
    // std::memcmp instead of != so in case of NaN, every draw won't be
    // invalidating it.
    ff_blend_factor_update_needed_ |=
        std::memcmp(ff_blend_factor_, blend_factor, sizeof(float) * 4) != 0;
    if (ff_blend_factor_update_needed_) {
      std::memcpy(ff_blend_factor_, blend_factor, sizeof(float) * 4);
      deferred_command_list_.D3DOMSetBlendFactor(ff_blend_factor_);
      ff_blend_factor_update_needed_ = false;
    }

    // Stencil reference value. Per-face reference not supported by Direct3D 12,
    // choose the back face one only if drawing only back faces.
    Register stencil_ref_mask_reg;
    auto pa_su_sc_mode_cntl = regs.Get<reg::PA_SU_SC_MODE_CNTL>();
    if (primitive_polygonal && normalized_depth_control.backface_enable &&
        pa_su_sc_mode_cntl.cull_front && !pa_su_sc_mode_cntl.cull_back) {
      stencil_ref_mask_reg = XE_GPU_REG_RB_STENCILREFMASK_BF;
    } else {
      stencil_ref_mask_reg = XE_GPU_REG_RB_STENCILREFMASK;
    }
    uint32_t stencil_ref =
        regs.Get<reg::RB_STENCILREFMASK>(stencil_ref_mask_reg).stencilref;
    ff_stencil_ref_update_needed_ |= ff_stencil_ref_ != stencil_ref;
    if (ff_stencil_ref_update_needed_) {
      ff_stencil_ref_ = stencil_ref;
      deferred_command_list_.D3DOMSetStencilRef(ff_stencil_ref_);
      ff_stencil_ref_update_needed_ = false;
    }
  }
}

template <bool primitive_polygonal, bool edram_rov_used>
XE_NOINLINE void D3D12CommandProcessor::UpdateSystemConstantValues_Impl(
    bool shared_memory_is_uav, uint32_t line_loop_closing_index,
    xenos::Endian index_endian, const draw_util::ViewportInfo& viewport_info,
    uint32_t used_texture_mask, reg::RB_DEPTHCONTROL normalized_depth_control,
    uint32_t normalized_color_mask,
    const draw_util::HostDepthPolygonOffset* host_depth_polygon_offset) {
  const RegisterFile& regs = *register_file_;
  auto pa_cl_clip_cntl = regs.Get<reg::PA_CL_CLIP_CNTL>();
  auto pa_cl_vte_cntl = regs.Get<reg::PA_CL_VTE_CNTL>();
  auto pa_su_sc_mode_cntl = regs.Get<reg::PA_SU_SC_MODE_CNTL>();
  auto rb_alpha_ref = regs.Get<float>(XE_GPU_REG_RB_ALPHA_REF);
  auto rb_colorcontrol = regs.Get<reg::RB_COLORCONTROL>();
  auto rb_depth_info = regs.Get<reg::RB_DEPTH_INFO>();
  auto rb_stencilrefmask = regs.Get<reg::RB_STENCILREFMASK>();
  auto rb_stencilrefmask_bf =
      regs.Get<reg::RB_STENCILREFMASK>(XE_GPU_REG_RB_STENCILREFMASK_BF);
  auto rb_surface_info = regs.Get<reg::RB_SURFACE_INFO>();
  auto sq_context_misc = regs.Get<reg::SQ_CONTEXT_MISC>();
  auto sq_program_cntl = regs.Get<reg::SQ_PROGRAM_CNTL>();
  auto vgt_draw_initiator = regs.Get<reg::VGT_DRAW_INITIATOR>();
  uint32_t vgt_indx_offset = regs.Get<reg::VGT_INDX_OFFSET>().indx_offset;
  uint32_t vgt_max_vtx_indx = regs.Get<reg::VGT_MAX_VTX_INDX>().max_indx;
  uint32_t vgt_min_vtx_indx = regs.Get<reg::VGT_MIN_VTX_INDX>().min_indx;

  // Resolution scale of this draw.
  // 1x1 with draw_resolution_scale_threshold (RTV only)
  uint32_t draw_resolution_scale_x = render_target_cache_->GetDrawScaleX();
  uint32_t draw_resolution_scale_y = render_target_cache_->GetDrawScaleY();

  // Get the color info register values for each render target. Also, for ROV,
  // exclude components that don't exist in the format from the write mask.
  // Don't exclude fully overlapping render targets, however - two render
  // targets with the same base address are used in the lighting pass of
  // 4D5307E6, for example, with the needed one picked with dynamic control
  // flow.
  reg::RB_COLOR_INFO color_infos[4];
  float rt_clamp[4][4];
  // Two UINT32_MAX if no components actually existing in the RT are written.
  uint32_t rt_keep_masks[4][2];
  for (uint32_t i = 0; i < 4; ++i) {
    auto color_info = regs.Get<reg::RB_COLOR_INFO>(
        reg::RB_COLOR_INFO::rt_register_indices[i]);
    color_infos[i] = color_info;
    if (edram_rov_used) {
      RenderTargetCache::GetPSIColorFormatInfo(
          color_info.color_format, (normalized_color_mask >> (i * 4)) & 0b1111,
          rt_clamp[i][0], rt_clamp[i][1], rt_clamp[i][2], rt_clamp[i][3],
          rt_keep_masks[i][0], rt_keep_masks[i][1]);
    }
  }

  // Disable depth and stencil if it aliases a color render target (for
  // instance, during the XBLA logo in 58410954, though depth writing is already
  // disabled there).
  bool depth_stencil_enabled = normalized_depth_control.stencil_enable ||
                               normalized_depth_control.z_enable;
  if (edram_rov_used && depth_stencil_enabled) {
    for (uint32_t i = 0; i < 4; ++i) {
      if (rb_depth_info.depth_base == color_infos[i].color_base &&
          (rt_keep_masks[i][0] != UINT32_MAX ||
           rt_keep_masks[i][1] != UINT32_MAX)) {
        depth_stencil_enabled = false;
        break;
      }
    }
  }

  uint32_t dirty = 0u;
  ArchFloatMask dirty_float_mask = floatmask_zero;

  auto update_dirty_floatmask = [&dirty_float_mask](float x, float y) {
    dirty_float_mask =
        ArchORFloatMask(dirty_float_mask, ArchCmpneqFloatMask(x, y));
  };
  /*
        chrispy: instead of (cmp x, y; setnz lobyte; or mask, lobyte;
        we can do (xor z, x, y; or mask, z)
        this ought to have much better throughput on all processors
  */
  auto update_dirty_uint32_cmp = [&dirty](uint32_t x, uint32_t y) {
    dirty |= (x ^ y);
  };

  // Flags.
  uint32_t flags = 0;
  // Whether shared memory is an SRV or a UAV. Because a resource can't be in a
  // read-write (UAV) and a read-only (SRV, IBV) state at once, if any shader in
  // the pipeline uses memexport, the shared memory buffer must be a UAV.
  if (shared_memory_is_uav) {
    flags |= DxbcShaderTranslator::kSysFlag_SharedMemoryIsUAV;
  }
  // W0 division control.
  // http://www.x.org/docs/AMD/old/evergreen_3D_registers_v2.pdf
  // 8: VTX_XY_FMT = true: the incoming XY have already been multiplied by 1/W0.
  //               = false: multiply the X, Y coordinates by 1/W0.
  // 9: VTX_Z_FMT = true: the incoming Z has already been multiplied by 1/W0.
  //              = false: multiply the Z coordinate by 1/W0.
  // 10: VTX_W0_FMT = true: the incoming W0 is not 1/W0. Perform the reciprocal
  //                        to get 1/W0.
  if (pa_cl_vte_cntl.vtx_xy_fmt) {
    flags |= DxbcShaderTranslator::kSysFlag_XYDividedByW;
  }
  if (pa_cl_vte_cntl.vtx_z_fmt) {
    flags |= DxbcShaderTranslator::kSysFlag_ZDividedByW;
  }
  if (pa_cl_vte_cntl.vtx_w0_fmt) {
    flags |= DxbcShaderTranslator::kSysFlag_WNotReciprocal;
  }
  // Whether the primitive is polygonal and SV_IsFrontFace matters.
  if constexpr (primitive_polygonal) {
    flags |= DxbcShaderTranslator::kSysFlag_PrimitivePolygonal;
  }
  // Primitive type.
  if (draw_util::IsPrimitiveLine(regs)) {
    flags |= DxbcShaderTranslator::kSysFlag_PrimitiveLine;
  }
  // Depth format.
  if (rb_depth_info.depth_format == xenos::DepthRenderTargetFormat::kD24FS8) {
    flags |= DxbcShaderTranslator::kSysFlag_DepthFloat24;
  }
  // Alpha test.
  xenos::CompareFunction alpha_test_function =
      rb_colorcontrol.alpha_test_enable ? rb_colorcontrol.alpha_func
                                        : xenos::CompareFunction::kAlways;
  flags |= uint32_t(alpha_test_function)
           << DxbcShaderTranslator::kSysFlag_AlphaPassIfLess_Shift;
  // Gamma writing.
  if (!(edram_rov_used ||
        render_target_cache_->gamma_render_target_as_unorm16())) {
    for (uint32_t i = 0; i < 4; ++i) {
      if (color_infos[i].color_format ==
          xenos::ColorRenderTargetFormat::k_8_8_8_8_GAMMA) {
        flags |= DxbcShaderTranslator::kSysFlag_ConvertColor0ToGamma << i;
      }
    }
  }
  if constexpr (edram_rov_used) {
    if (depth_stencil_enabled) {
      flags |= DxbcShaderTranslator::kSysFlag_ROVDepthStencil;
      if (normalized_depth_control.z_enable) {
        flags |= uint32_t(normalized_depth_control.zfunc)
                 << DxbcShaderTranslator::kSysFlag_ROVDepthPassIfLess_Shift;
        if (normalized_depth_control.z_write_enable) {
          flags |= DxbcShaderTranslator::kSysFlag_ROVDepthWrite;
        }
      } else {
        // In case stencil is used without depth testing - always pass, and
        // don't modify the stored depth.
        flags |= DxbcShaderTranslator::kSysFlag_ROVDepthPassIfLess |
                 DxbcShaderTranslator::kSysFlag_ROVDepthPassIfEqual |
                 DxbcShaderTranslator::kSysFlag_ROVDepthPassIfGreater;
      }
      if (normalized_depth_control.stencil_enable) {
        flags |= DxbcShaderTranslator::kSysFlag_ROVStencilTest;
      }
      // Hint - if not applicable to the shader, will not have effect.
      if (alpha_test_function == xenos::CompareFunction::kAlways &&
          !rb_colorcontrol.alpha_to_mask_enable) {
        flags |= DxbcShaderTranslator::kSysFlag_ROVDepthStencilEarlyWrite;
      }
    }
  }
  update_dirty_uint32_cmp(system_constants_.flags, flags);
  system_constants_.flags = flags;

  // Tessellation factor range, plus 1.0 according to the images in
  // https://www.slideshare.net/blackdevilvikas/next-generation-graphics-programming-on-xbox-360
  auto tessellation_factor_min =
      regs.Get<float>(XE_GPU_REG_VGT_HOS_MIN_TESS_LEVEL) + 1.0f;
  auto tessellation_factor_max =
      regs.Get<float>(XE_GPU_REG_VGT_HOS_MAX_TESS_LEVEL) + 1.0f;

  update_dirty_floatmask(system_constants_.tessellation_factor_range_min,
                         tessellation_factor_min);

  system_constants_.tessellation_factor_range_min = tessellation_factor_min;
  update_dirty_floatmask(system_constants_.tessellation_factor_range_max,
                         tessellation_factor_max);
  system_constants_.tessellation_factor_range_max = tessellation_factor_max;

  // Line loop closing index (or 0 when drawing other primitives or using an
  // index buffer).

  update_dirty_uint32_cmp(system_constants_.line_loop_closing_index,
                          line_loop_closing_index);
  system_constants_.line_loop_closing_index = line_loop_closing_index;

  // Index or tessellation edge factor buffer endianness.
  update_dirty_uint32_cmp(
      static_cast<uint32_t>(system_constants_.vertex_index_endian),
      static_cast<uint32_t>(index_endian));
  system_constants_.vertex_index_endian = index_endian;

  // Vertex index offset.

  update_dirty_uint32_cmp(system_constants_.vertex_index_offset,
                          vgt_indx_offset);
  system_constants_.vertex_index_offset = vgt_indx_offset;

  // Vertex index range.

  update_dirty_uint32_cmp(system_constants_.vertex_index_min, vgt_min_vtx_indx);
  update_dirty_uint32_cmp(system_constants_.vertex_index_max, vgt_max_vtx_indx);

  system_constants_.vertex_index_min = vgt_min_vtx_indx;
  system_constants_.vertex_index_max = vgt_max_vtx_indx;

  // User clip planes (UCP_ENA_#), when not CLIP_DISABLE.
  // The shader knows only the total count - tightly packing the user clip
  // planes that are actually used.
  if (!pa_cl_clip_cntl.clip_disable) {
    float* user_clip_plane_write_ptr = system_constants_.user_clip_planes[0];
    uint32_t user_clip_planes_remaining = pa_cl_clip_cntl.ucp_ena;
    uint32_t user_clip_plane_index;
    while (xe::bit_scan_forward(user_clip_planes_remaining,
                                &user_clip_plane_index)) {
      user_clip_planes_remaining =
          xe::clear_lowest_bit(user_clip_planes_remaining);
      const void* user_clip_plane_regs =
          &regs[XE_GPU_REG_PA_CL_UCP_0_X + user_clip_plane_index * 4];
      if (std::memcmp(user_clip_plane_write_ptr, user_clip_plane_regs,
                      4 * sizeof(float))) {
        dirty = true;
        std::memcpy(user_clip_plane_write_ptr, user_clip_plane_regs,
                    4 * sizeof(float));
      }
      user_clip_plane_write_ptr += 4;
    }
  }

  // Conversion to Direct3D 12 normalized device coordinates.
  for (uint32_t i = 0; i < 3; ++i) {
    update_dirty_floatmask(system_constants_.ndc_scale[i],
                           viewport_info.ndc_scale[i]);

    update_dirty_floatmask(system_constants_.ndc_offset[i],
                           viewport_info.ndc_offset[i]);

    system_constants_.ndc_scale[i] = viewport_info.ndc_scale[i];
    system_constants_.ndc_offset[i] = viewport_info.ndc_offset[i];
  }

  // Point size.
  if (vgt_draw_initiator.prim_type == xenos::PrimitiveType::kPointList) {
    auto pa_su_point_minmax = regs.Get<reg::PA_SU_POINT_MINMAX>();
    auto pa_su_point_size = regs.Get<reg::PA_SU_POINT_SIZE>();
    float point_vertex_diameter_min =
        float(pa_su_point_minmax.min_size) * (2.0f / 16.0f);
    float point_vertex_diameter_max =
        float(pa_su_point_minmax.max_size) * (2.0f / 16.0f);
    float point_constant_diameter_x =
        float(pa_su_point_size.width) * (2.0f / 16.0f);
    float point_constant_diameter_y =
        float(pa_su_point_size.height) * (2.0f / 16.0f);

    update_dirty_floatmask(system_constants_.point_vertex_diameter_min,
                           point_vertex_diameter_min);

    update_dirty_floatmask(system_constants_.point_vertex_diameter_max,
                           point_vertex_diameter_max);

    update_dirty_floatmask(system_constants_.point_constant_diameter[0],
                           point_constant_diameter_x);
    update_dirty_floatmask(system_constants_.point_constant_diameter[1],
                           point_constant_diameter_y);

    system_constants_.point_vertex_diameter_min = point_vertex_diameter_min;
    system_constants_.point_vertex_diameter_max = point_vertex_diameter_max;
    system_constants_.point_constant_diameter[0] = point_constant_diameter_x;
    system_constants_.point_constant_diameter[1] = point_constant_diameter_y;
    // 2 because 1 in the NDC is half of the viewport's axis, 0.5 for diameter
    // to radius conversion to avoid multiplying the per-vertex diameter by an
    // additional constant in the shader.
    float point_screen_diameter_to_ndc_radius_x =
        (/* 0.5f * 2.0f * */ float(draw_resolution_scale_x)) /
        std::max(viewport_info.xy_extent[0], uint32_t(1));
    float point_screen_diameter_to_ndc_radius_y =
        (/* 0.5f * 2.0f * */ float(draw_resolution_scale_y)) /
        std::max(viewport_info.xy_extent[1], uint32_t(1));

    update_dirty_floatmask(
        system_constants_.point_screen_diameter_to_ndc_radius[0],
        point_screen_diameter_to_ndc_radius_x);

    update_dirty_floatmask(
        system_constants_.point_screen_diameter_to_ndc_radius[1],
        point_screen_diameter_to_ndc_radius_y);

    system_constants_.point_screen_diameter_to_ndc_radius[0] =
        point_screen_diameter_to_ndc_radius_x;
    system_constants_.point_screen_diameter_to_ndc_radius[1] =
        point_screen_diameter_to_ndc_radius_y;
  }

  // Texture signedness / gamma.
  uint32_t textures_resolution_scaled = 0;
  uint32_t textures_remaining = used_texture_mask;
  uint32_t texture_index;
  while (xe::bit_scan_forward(textures_remaining, &texture_index)) {
    textures_remaining = xe::clear_lowest_bit(textures_remaining);
    uint32_t& texture_signs_uint =
        system_constants_.texture_swizzled_signs[texture_index >> 2];
    uint32_t texture_signs_shift = (texture_index & 3) * 8;
    uint8_t texture_signs =
        texture_cache_->GetActiveTextureSwizzledSigns(texture_index);
    uint32_t texture_signs_shifted = uint32_t(texture_signs)
                                     << texture_signs_shift;
    uint32_t texture_signs_mask = uint32_t(0b11111111) << texture_signs_shift;

    update_dirty_uint32_cmp((texture_signs_uint & texture_signs_mask),
                            texture_signs_shifted);

    texture_signs_uint =
        (texture_signs_uint & ~texture_signs_mask) | texture_signs_shifted;
    // cache misses here, we're accessing the texture bindings out of order
    uint32_t texture_integer_scale_bits =
        texture_cache_->GetActiveIntegerScaleBits(texture_index);
    update_dirty_uint32_cmp(
        system_constants_.texture_integer_scale_bits[texture_index],
        texture_integer_scale_bits);
    system_constants_.texture_integer_scale_bits[texture_index] =
        texture_integer_scale_bits;
    textures_resolution_scaled |=
        uint32_t(texture_cache_->IsActiveTextureResolutionScaled(texture_index))
        << texture_index;
    if (cvars::gv_compact_textures) {
      // Usually the same as for the previous draw.
      const xenos::xe_gpu_texture_fetch_t gv_fetch =
          regs.GetTextureFetch(texture_index);
      const GvTextureInput gv_input = {
          {gv_fetch.dword_2, gv_fetch.dword_3, gv_fetch.dword_4,
           gv_fetch.dword_5},
          texture_signs,
          texture_integer_scale_bits};
      if (std::memcmp(&gv_texture_inputs_[texture_index], &gv_input,
                      sizeof(gv_input))) {
        gv_texture_inputs_[texture_index] = gv_input;
        dirty |= (uint32_t)GvUpdateTextureConstants(
            system_constants_, texture_index, gv_fetch, texture_signs,
            texture_integer_scale_bits);
      }
    }
  }

  update_dirty_uint32_cmp(system_constants_.textures_resolution_scaled,
                          textures_resolution_scaled);
  system_constants_.textures_resolution_scaled = textures_resolution_scaled;

  // Log2 of sample count, for alpha to mask and with ROV, for EDRAM address
  // calculation with MSAA.
  uint32_t sample_count_log2_x =
      rb_surface_info.msaa_samples >= xenos::MsaaSamples::k4X ? 1 : 0;
  uint32_t sample_count_log2_y =
      rb_surface_info.msaa_samples >= xenos::MsaaSamples::k2X ? 1 : 0;

  update_dirty_uint32_cmp(system_constants_.sample_count_log2[0],
                          sample_count_log2_x);
  update_dirty_uint32_cmp(system_constants_.sample_count_log2[1],
                          sample_count_log2_y);
  system_constants_.sample_count_log2[0] = sample_count_log2_x;
  system_constants_.sample_count_log2[1] = sample_count_log2_y;

  // Alpha test and alpha to coverage.
  update_dirty_floatmask(system_constants_.alpha_test_reference, rb_alpha_ref);
  system_constants_.alpha_test_reference = rb_alpha_ref;
  uint32_t alpha_to_mask = rb_colorcontrol.alpha_to_mask_enable
                               ? (rb_colorcontrol.value >> 24) | (1 << 8)
                               : 0;

  update_dirty_uint32_cmp(system_constants_.alpha_to_mask, alpha_to_mask);
  system_constants_.alpha_to_mask = alpha_to_mask;
  if (cvars::gv_compact_output && !edram_rov_used) {
    const uint32_t gv_function =
        (flags >> DxbcShaderTranslator::kSysFlag_AlphaPassIfLess_Shift) & 0b111;
    const uint32_t gv_samples_log2 = sample_count_log2_x + sample_count_log2_y;
    const uint32_t gv_input[2] = {gv_function | (gv_samples_log2 << 3),
                                  regs[XE_GPU_REG_RB_ALPHA_REF]};
    if (std::memcmp(gv_output_input_, gv_input, sizeof(gv_input))) {
      std::memcpy(gv_output_input_, gv_input, sizeof(gv_input));
      dirty |= (uint32_t)GvUpdateOutputConstants(
          system_constants_, gv_function, rb_alpha_ref, gv_samples_log2,
          render_target_cache_->msaa_2x_supported());
    }
  }

  uint32_t edram_tile_dwords_scaled =
      xenos::kEdramTileWidthSamples * xenos::kEdramTileHeightSamples *
      (draw_resolution_scale_x * draw_resolution_scale_y);

  // EDRAM pitch for ROV writing.
  if constexpr (edram_rov_used) {
    // Align, then multiply by 32bpp tile size in dwords.
    uint32_t edram_32bpp_tile_pitch_dwords_scaled =
        ((rb_surface_info.surface_pitch *
          (rb_surface_info.msaa_samples >= xenos::MsaaSamples::k4X ? 2 : 1)) +
         (xenos::kEdramTileWidthSamples - 1)) /
        xenos::kEdramTileWidthSamples * edram_tile_dwords_scaled;
    update_dirty_uint32_cmp(
        system_constants_.edram_32bpp_tile_pitch_dwords_scaled,
        edram_32bpp_tile_pitch_dwords_scaled);
    system_constants_.edram_32bpp_tile_pitch_dwords_scaled =
        edram_32bpp_tile_pitch_dwords_scaled;
  }

#if XE_ARCH_AMD64 == 1
  __m128i rt_clamp_dirty = _mm_set1_epi8((char)0xff);
#endif
  // Color exponent bias and ROV render target writing.
  for (uint32_t i = 0; i < 4; ++i) {
    reg::RB_COLOR_INFO color_info = color_infos[i];
    // Exponent bias is in bits 20:25 of RB_COLOR_INFO.
    int32_t color_exp_bias = color_info.color_exp_bias;
    if (color_info.color_format == xenos::ColorRenderTargetFormat::k_16_16 ||
        color_info.color_format ==
            xenos::ColorRenderTargetFormat::k_16_16_16_16) {
      if (render_target_cache_->GetPath() ==
              RenderTargetCache::Path::kHostRenderTargets &&
          !render_target_cache_->IsFixed16TruncatedToMinus1To1()) {
        // Remap from -32...32 to -1...1 by dividing the output values by 32,
        // losing blending correctness, but getting the full range.
        color_exp_bias -= 5;
      }
    }
    auto color_exp_bias_scale = xe::memory::Reinterpret<float>(
        int32_t(0x3F800000 + (color_exp_bias << 23)));

    update_dirty_floatmask(system_constants_.color_exp_bias[i],
                           color_exp_bias_scale);

    system_constants_.color_exp_bias[i] = color_exp_bias_scale;
    if constexpr (edram_rov_used) {
      update_dirty_uint32_cmp(system_constants_.edram_rt_keep_mask[i][0],
                              rt_keep_masks[i][0]);

      system_constants_.edram_rt_keep_mask[i][0] = rt_keep_masks[i][0];

      update_dirty_uint32_cmp(system_constants_.edram_rt_keep_mask[i][1],
                              rt_keep_masks[i][1]);

      system_constants_.edram_rt_keep_mask[i][1] = rt_keep_masks[i][1];
      if (rt_keep_masks[i][0] != UINT32_MAX ||
          rt_keep_masks[i][1] != UINT32_MAX) {
        uint32_t rt_base_dwords_scaled =
            color_info.color_base * edram_tile_dwords_scaled;
        update_dirty_uint32_cmp(
            system_constants_.edram_rt_base_dwords_scaled[i],
            rt_base_dwords_scaled);
        system_constants_.edram_rt_base_dwords_scaled[i] =
            rt_base_dwords_scaled;
        uint32_t format_flags =
            RenderTargetCache::AddPSIColorFormatFlags(color_info.color_format);
        update_dirty_uint32_cmp(system_constants_.edram_rt_format_flags[i],
                                format_flags);
        system_constants_.edram_rt_format_flags[i] = format_flags;
        // Can't do float comparisons here because NaNs would result in always
        // setting the dirty flag.

#if XE_ARCH_AMD64 == 1

        __m128i edram_rt_clamp_loaded = _mm_loadu_si128(
            (const __m128i*)&system_constants_.edram_rt_clamp[i]);
        __m128i rt_clamp_loaded = _mm_loadu_si128((const __m128i*)&rt_clamp[i]);

        rt_clamp_dirty = _mm_and_si128(
            rt_clamp_dirty,
            _mm_cmpeq_epi8(edram_rt_clamp_loaded, rt_clamp_loaded));
        _mm_storeu_si128((__m128i*)&system_constants_.edram_rt_clamp[i],
                         rt_clamp_loaded);
#else
        dirty |= std::memcmp(system_constants_.edram_rt_clamp[i], rt_clamp[i],
                             4 * sizeof(float)) != 0;
        std::memcpy(system_constants_.edram_rt_clamp[i], rt_clamp[i],
                    4 * sizeof(float));

#endif
        uint32_t blend_factors_ops =
            regs[reg::RB_BLENDCONTROL::rt_register_indices[i]] & 0x1FFF1FFF;

        update_dirty_uint32_cmp(system_constants_.edram_rt_blend_factors_ops[i],
                                blend_factors_ops);

        system_constants_.edram_rt_blend_factors_ops[i] = blend_factors_ops;
      }
    }
  }
#if XE_ARCH_AMD64 == 1
  if constexpr (edram_rov_used) {
    update_dirty_uint32_cmp(
        static_cast<uint32_t>(_mm_movemask_epi8(rt_clamp_dirty)), 0xFFFFU);
  }

#endif
  if constexpr (!edram_rov_used) {
    if (host_depth_polygon_offset) {
      draw_util::HostDepthPolygonOffset polygon_offset =
          *host_depth_polygon_offset;
      float scale_factor =
          float(std::max(draw_resolution_scale_x, draw_resolution_scale_y));
      polygon_offset.front_scale *= scale_factor;
      polygon_offset.back_scale *= scale_factor;
      update_dirty_floatmask(system_constants_.edram_poly_offset_front_scale,
                             polygon_offset.front_scale);
      system_constants_.edram_poly_offset_front_scale =
          polygon_offset.front_scale;
      update_dirty_floatmask(system_constants_.edram_poly_offset_front_offset,
                             polygon_offset.front_offset);
      system_constants_.edram_poly_offset_front_offset =
          polygon_offset.front_offset;
      update_dirty_floatmask(system_constants_.edram_poly_offset_back_scale,
                             polygon_offset.back_scale);
      system_constants_.edram_poly_offset_back_scale =
          polygon_offset.back_scale;
      update_dirty_floatmask(system_constants_.edram_poly_offset_back_offset,
                             polygon_offset.back_offset);
      system_constants_.edram_poly_offset_back_offset =
          polygon_offset.back_offset;
    }
  }
  if constexpr (edram_rov_used) {
    uint32_t depth_base_dwords_scaled =
        rb_depth_info.depth_base * edram_tile_dwords_scaled;
    update_dirty_uint32_cmp(system_constants_.edram_depth_base_dwords_scaled,
                            depth_base_dwords_scaled);

    system_constants_.edram_depth_base_dwords_scaled = depth_base_dwords_scaled;

    uint32_t zpd_rov_counter_index = UINT32_MAX;
    if (zpd_active_query_is_rov_ && zpd_active_query_index_ != UINT32_MAX &&
        zpd_host_query_pool_->rov_initialized()) {
      zpd_rov_counter_index = zpd_active_query_index_;
    }
    update_dirty_uint32_cmp(system_constants_.zpd_rov_counter_index,
                            zpd_rov_counter_index);
    system_constants_.zpd_rov_counter_index = zpd_rov_counter_index;

    // For non-polygons, front polygon offset is used, and it's enabled if
    // POLY_OFFSET_PARA_ENABLED is set, for polygons, separate front and back
    // are used.
    float poly_offset_front_scale = 0.0f, poly_offset_front_offset = 0.0f;
    float poly_offset_back_scale = 0.0f, poly_offset_back_offset = 0.0f;
    if (primitive_polygonal) {
      if (pa_su_sc_mode_cntl.poly_offset_front_enable) {
        poly_offset_front_scale =
            regs.Get<float>(XE_GPU_REG_PA_SU_POLY_OFFSET_FRONT_SCALE);
        poly_offset_front_offset =
            regs.Get<float>(XE_GPU_REG_PA_SU_POLY_OFFSET_FRONT_OFFSET);
      }
      if (pa_su_sc_mode_cntl.poly_offset_back_enable) {
        poly_offset_back_scale =
            regs.Get<float>(XE_GPU_REG_PA_SU_POLY_OFFSET_BACK_SCALE);
        poly_offset_back_offset =
            regs.Get<float>(XE_GPU_REG_PA_SU_POLY_OFFSET_BACK_OFFSET);
      }
    } else {
      if (pa_su_sc_mode_cntl.poly_offset_para_enable) {
        poly_offset_front_scale =
            regs.Get<float>(XE_GPU_REG_PA_SU_POLY_OFFSET_FRONT_SCALE);
        poly_offset_front_offset =
            regs.Get<float>(XE_GPU_REG_PA_SU_POLY_OFFSET_FRONT_OFFSET);
        poly_offset_back_scale = poly_offset_front_scale;
        poly_offset_back_offset = poly_offset_front_offset;
      }
    }
    // With non-square resolution scaling, make sure the worst-case impact is
    // reverted (slope only along the scaled axis), thus max. More bias is
    // better than less bias, because less bias means Z fighting with the
    // background is more likely.
    float poly_offset_scale_factor =
        xenos::kPolygonOffsetScaleSubpixelUnit *
        std::max(draw_resolution_scale_x, draw_resolution_scale_y);
    poly_offset_front_scale *= poly_offset_scale_factor;
    poly_offset_back_scale *= poly_offset_scale_factor;
    update_dirty_floatmask(system_constants_.edram_poly_offset_front_scale,
                           poly_offset_front_scale);

    system_constants_.edram_poly_offset_front_scale = poly_offset_front_scale;

    update_dirty_floatmask(system_constants_.edram_poly_offset_front_offset,
                           poly_offset_front_offset);

    system_constants_.edram_poly_offset_front_offset = poly_offset_front_offset;
    update_dirty_floatmask(system_constants_.edram_poly_offset_back_scale,
                           poly_offset_back_scale);
    system_constants_.edram_poly_offset_back_scale = poly_offset_back_scale;
    update_dirty_floatmask(system_constants_.edram_poly_offset_back_offset,
                           poly_offset_back_offset);
    system_constants_.edram_poly_offset_back_offset = poly_offset_back_offset;

    if (depth_stencil_enabled && normalized_depth_control.stencil_enable) {
      update_dirty_uint32_cmp(system_constants_.edram_stencil_front_reference,
                              rb_stencilrefmask.stencilref);

      system_constants_.edram_stencil_front_reference =
          rb_stencilrefmask.stencilref;
      update_dirty_uint32_cmp(system_constants_.edram_stencil_front_read_mask,
                              rb_stencilrefmask.stencilmask);
      system_constants_.edram_stencil_front_read_mask =
          rb_stencilrefmask.stencilmask;
      update_dirty_uint32_cmp(system_constants_.edram_stencil_front_write_mask,
                              rb_stencilrefmask.stencilwritemask);
      system_constants_.edram_stencil_front_write_mask =
          rb_stencilrefmask.stencilwritemask;
      uint32_t stencil_func_ops =
          (normalized_depth_control.value >> 8) & ((1 << 12) - 1);
      update_dirty_uint32_cmp(system_constants_.edram_stencil_front_func_ops,
                              stencil_func_ops);
      system_constants_.edram_stencil_front_func_ops = stencil_func_ops;

      if (primitive_polygonal && normalized_depth_control.backface_enable) {
        update_dirty_uint32_cmp(system_constants_.edram_stencil_back_reference,
                                rb_stencilrefmask_bf.stencilref);
        system_constants_.edram_stencil_back_reference =
            rb_stencilrefmask_bf.stencilref;
        update_dirty_uint32_cmp(system_constants_.edram_stencil_back_read_mask,
                                rb_stencilrefmask_bf.stencilmask);
        system_constants_.edram_stencil_back_read_mask =
            rb_stencilrefmask_bf.stencilmask;
        update_dirty_uint32_cmp(system_constants_.edram_stencil_back_write_mask,
                                rb_stencilrefmask_bf.stencilwritemask);
        system_constants_.edram_stencil_back_write_mask =
            rb_stencilrefmask_bf.stencilwritemask;
        uint32_t stencil_func_ops_bf =
            (normalized_depth_control.value >> 20) & ((1 << 12) - 1);
        update_dirty_uint32_cmp(system_constants_.edram_stencil_back_func_ops,
                                stencil_func_ops_bf);
        system_constants_.edram_stencil_back_func_ops = stencil_func_ops_bf;
      } else {
        dirty |= std::memcmp(system_constants_.edram_stencil_back,
                             system_constants_.edram_stencil_front,
                             4 * sizeof(uint32_t)) != 0;
        std::memcpy(system_constants_.edram_stencil_back,
                    system_constants_.edram_stencil_front,
                    4 * sizeof(uint32_t));
      }
    }
    update_dirty_floatmask(system_constants_.edram_blend_constant[0],
                           regs.Get<float>(XE_GPU_REG_RB_BLEND_RED));

    system_constants_.edram_blend_constant[0] =
        regs.Get<float>(XE_GPU_REG_RB_BLEND_RED);

    update_dirty_floatmask(system_constants_.edram_blend_constant[1],
                           regs.Get<float>(XE_GPU_REG_RB_BLEND_GREEN));

    system_constants_.edram_blend_constant[1] =
        regs.Get<float>(XE_GPU_REG_RB_BLEND_GREEN);
    update_dirty_floatmask(system_constants_.edram_blend_constant[2],
                           regs.Get<float>(XE_GPU_REG_RB_BLEND_BLUE));

    system_constants_.edram_blend_constant[2] =
        regs.Get<float>(XE_GPU_REG_RB_BLEND_BLUE);
    update_dirty_floatmask(system_constants_.edram_blend_constant[3],
                           regs.Get<float>(XE_GPU_REG_RB_BLEND_ALPHA));

    system_constants_.edram_blend_constant[3] =
        regs.Get<float>(XE_GPU_REG_RB_BLEND_ALPHA);
  }
  dirty |= ArchFloatMaskSignbit(dirty_float_mask);

  cbuffer_binding_system_.up_to_date &= !dirty;
}

void D3D12CommandProcessor::UpdateSystemConstantValues(
    bool shared_memory_is_uav, bool primitive_polygonal,
    uint32_t line_loop_closing_index, xenos::Endian index_endian,
    const draw_util::ViewportInfo& viewport_info, uint32_t used_texture_mask,
    reg::RB_DEPTHCONTROL normalized_depth_control,
    uint32_t normalized_color_mask,
    const draw_util::HostDepthPolygonOffset* host_depth_polygon_offset) {
  bool edram_rov_used = render_target_cache_->GetPath() ==
                        RenderTargetCache::Path::kPixelShaderInterlock;

  if (!edram_rov_used) {
    if (primitive_polygonal) {
      UpdateSystemConstantValues_Impl<true, false>(
          shared_memory_is_uav, line_loop_closing_index, index_endian,
          viewport_info, used_texture_mask, normalized_depth_control,
          normalized_color_mask, host_depth_polygon_offset);
    } else {
      UpdateSystemConstantValues_Impl<false, false>(
          shared_memory_is_uav, line_loop_closing_index, index_endian,
          viewport_info, used_texture_mask, normalized_depth_control,
          normalized_color_mask, host_depth_polygon_offset);
    }
  } else {
    if (primitive_polygonal) {
      UpdateSystemConstantValues_Impl<true, true>(
          shared_memory_is_uav, line_loop_closing_index, index_endian,
          viewport_info, used_texture_mask, normalized_depth_control,
          normalized_color_mask, nullptr);
    } else {
      UpdateSystemConstantValues_Impl<false, true>(
          shared_memory_is_uav, line_loop_closing_index, index_endian,
          viewport_info, used_texture_mask, normalized_depth_control,
          normalized_color_mask, nullptr);
    }
  }
}

// Game Vault: pixel shaders are translated as if float constants were finite
// (gv_smart_multiply), so that 0 * constant is 0 like on the Xbox 360. Games do
// upload 1 / 0 for lights and fogs they turn off by a zero factor.
static void GvCopyFiniteConstant(void* target, const void* source) {
  __m128i value = _mm_loadu_si128(reinterpret_cast<const __m128i*>(source));
  const __m128i exponent = _mm_set1_epi32(0x7F800000);
  __m128i special =
      _mm_cmpeq_epi32(_mm_and_si128(value, exponent), exponent);
  if (_mm_movemask_epi8(special)) {
    uint32_t components[4];
    _mm_storeu_si128(reinterpret_cast<__m128i*>(components), value);
    for (uint32_t& component : components) {
      if ((component & 0x7FFFFFFF) == 0x7F800000) {
        // +-1e18: large, but its square and products still are finite.
        component = (component & 0x80000000) | 0x5D5E0B6B;
      } else if ((component & 0x7FFFFFFF) > 0x7F800000) {
        component = 0;
      }
    }
    value = _mm_loadu_si128(reinterpret_cast<const __m128i*>(components));
  }
  _mm_storeu_si128(reinterpret_cast<__m128i*>(target), value);
}

bool D3D12CommandProcessor::UpdateBindings(const D3D12Shader* vertex_shader,
                                           const D3D12Shader* pixel_shader,
                                           ID3D12RootSignature* root_signature,
                                           bool shared_memory_is_uav) {
  const ui::d3d12::D3D12Provider& provider = GetD3D12Provider();
  ID3D12Device* device = provider.GetDevice();
  const RegisterFile& regs = *register_file_;

#if XE_GPU_FINE_GRAINED_DRAW_SCOPES
  SCOPE_profile_cpu_f("gpu");
#endif  // XE_GPU_FINE_GRAINED_DRAW_SCOPES

  // Set the new root signature.
  if (current_graphics_root_signature_ != root_signature) {
    current_graphics_root_signature_ = root_signature;
    if (!bindless_resources_used_) {
      GetRootBindfulExtraParameterIndices(
          vertex_shader, pixel_shader, current_graphics_root_bindful_extras_);
    }
    // Changing the root signature invalidates all bindings.
    current_graphics_root_up_to_date_ = 0;
    deferred_command_list_.D3DSetGraphicsRootSignature(root_signature);
  }

  // Select the root parameter indices depending on the used binding model.
  uint32_t root_parameter_fetch_constants =
      bindless_resources_used_ ? kRootParameter_Bindless_FetchConstants
                               : kRootParameter_Bindful_FetchConstants;
  uint32_t root_parameter_float_constants_vertex =
      bindless_resources_used_ ? kRootParameter_Bindless_FloatConstantsVertex
                               : kRootParameter_Bindful_FloatConstantsVertex;
  uint32_t root_parameter_float_constants_pixel =
      bindless_resources_used_ ? kRootParameter_Bindless_FloatConstantsPixel
                               : kRootParameter_Bindful_FloatConstantsPixel;
  uint32_t root_parameter_system_constants =
      bindless_resources_used_ ? kRootParameter_Bindless_SystemConstants
                               : kRootParameter_Bindful_SystemConstants;
  uint32_t root_parameter_bool_loop_constants =
      bindless_resources_used_ ? kRootParameter_Bindless_BoolLoopConstants
                               : kRootParameter_Bindful_BoolLoopConstants;
  uint32_t root_parameter_shared_memory_and_bindful_edram =
      bindless_resources_used_ ? kRootParameter_Bindless_SharedMemory
                               : kRootParameter_Bindful_SharedMemoryAndEdram;

  //
  // Update root constant buffers that are common for bindful and bindless.
  //

  // These are the constant base addresses/ranges for shaders.
  // We have these hardcoded right now cause nothing seems to differ on the Xbox
  // 360 (however, OpenGL ES on Adreno 200 on Android has different ranges).
  assert_true(regs[XE_GPU_REG_SQ_VS_CONST] == 0x000FF000 ||
              regs[XE_GPU_REG_SQ_VS_CONST] == 0x00000000);
  assert_true(regs[XE_GPU_REG_SQ_PS_CONST] == 0x000FF100 ||
              regs[XE_GPU_REG_SQ_PS_CONST] == 0x00000000);
  // Check if the float constant layout is still the same and get the counts.
  const Shader::ConstantRegisterMap& float_constant_map_vertex =
      vertex_shader->constant_register_map();
  uint32_t float_constant_count_vertex = float_constant_map_vertex.float_count;
  for (uint32_t i = 0; i < 4; ++i) {
    if (current_float_constant_map_vertex_[i] !=
        float_constant_map_vertex.float_bitmap[i]) {
      current_float_constant_map_vertex_[i] =
          float_constant_map_vertex.float_bitmap[i];
      // If no float constants at all, we can reuse any buffer for them, so not
      // invalidating.
      if (float_constant_count_vertex) {
        cbuffer_binding_float_vertex_.up_to_date = false;
      }
    }
  }
  uint32_t float_constant_count_pixel = 0;
  if (pixel_shader != nullptr) {
    const Shader::ConstantRegisterMap& float_constant_map_pixel =
        pixel_shader->constant_register_map();
    float_constant_count_pixel = float_constant_map_pixel.float_count;
    for (uint32_t i = 0; i < 4; ++i) {
      if (current_float_constant_map_pixel_[i] !=
          float_constant_map_pixel.float_bitmap[i]) {
        current_float_constant_map_pixel_[i] =
            float_constant_map_pixel.float_bitmap[i];
        if (float_constant_count_pixel) {
          cbuffer_binding_float_pixel_.up_to_date = false;
        }
      }
    }
  } else {
    std::memset(current_float_constant_map_pixel_, 0,
                sizeof(current_float_constant_map_pixel_));
  }

  // Write the constant buffer data.
  // Game Vault: the prepared texture constants only up to the last one used.
  uint32_t gv_textures_used =
      cvars::gv_compact_textures
          ? 32 - xe::lzcnt(
                     vertex_shader->GetUsedTextureMaskAfterTranslation() |
                     (pixel_shader
                          ? pixel_shader->GetUsedTextureMaskAfterTranslation()
                          : 0))
          : 0;
  if (!cbuffer_binding_system_.up_to_date ||
      gv_textures_used > gv_system_textures_uploaded_) {
    const size_t gv_system_size =
        offsetof(DxbcShaderTranslator::SystemConstants, gv_textures) +
        sizeof(DxbcShaderTranslator::SystemConstants::GvTexture) *
            gv_textures_used;
    gv_system_textures_uploaded_ = gv_textures_used;
    uint8_t* system_constants = constant_buffer_pool_->Request(
        frame_current_, gv_system_size,
        D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT, nullptr, nullptr,
        &cbuffer_binding_system_.address);
    if (system_constants == nullptr) {
      return false;
    }
    std::memcpy(system_constants, &system_constants_, gv_system_size);
    cbuffer_binding_system_.up_to_date = true;
    current_graphics_root_up_to_date_ &=
        ~(1u << root_parameter_system_constants);
  }
  if (!cbuffer_binding_float_vertex_.up_to_date) {
    // Even if the shader doesn't need any float constants, a valid binding must
    // still be provided, so if the first draw in the frame with the current
    // root signature doesn't have float constants at all, still allocate an
    // empty buffer.
    uint8_t* float_constants = constant_buffer_pool_->Request(
        frame_current_,
        sizeof(float) * 4 * std::max(float_constant_count_vertex, uint32_t(1)),
        D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT, nullptr, nullptr,
        &cbuffer_binding_float_vertex_.address);
    if (float_constants == nullptr) {
      return false;
    }
    for (uint32_t i = 0; i < 4; ++i) {
      uint64_t float_constant_map_entry =
          float_constant_map_vertex.float_bitmap[i];
      uint32_t float_constant_index;
      while (xe::bit_scan_forward(float_constant_map_entry,
                                  &float_constant_index)) {
        float_constant_map_entry =
            xe::clear_lowest_bit(float_constant_map_entry);
        GvCopyFiniteConstant(
            float_constants, &regs[XE_GPU_REG_SHADER_CONSTANT_000_X + (i << 8) +
                                   (float_constant_index << 2)]);
        float_constants += 4 * sizeof(float);
      }
    }
    cbuffer_binding_float_vertex_.up_to_date = true;
    current_graphics_root_up_to_date_ &=
        ~(1u << root_parameter_float_constants_vertex);
  }
  if (!cbuffer_binding_float_pixel_.up_to_date) {
    uint8_t* float_constants = constant_buffer_pool_->Request(
        frame_current_,
        sizeof(float) * 4 * std::max(float_constant_count_pixel, uint32_t(1)),
        D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT, nullptr, nullptr,
        &cbuffer_binding_float_pixel_.address);
    if (float_constants == nullptr) {
      return false;
    }
    if (pixel_shader != nullptr) {
      const Shader::ConstantRegisterMap& float_constant_map_pixel =
          pixel_shader->constant_register_map();
      for (uint32_t i = 0; i < 4; ++i) {
        uint64_t float_constant_map_entry =
            float_constant_map_pixel.float_bitmap[i];
        uint32_t float_constant_index;
        while (xe::bit_scan_forward(float_constant_map_entry,
                                    &float_constant_index)) {
          float_constant_map_entry =
              xe::clear_lowest_bit(float_constant_map_entry);
          GvCopyFiniteConstant(
              float_constants,
              &regs[XE_GPU_REG_SHADER_CONSTANT_256_X + (i << 8) +
                    (float_constant_index << 2)]);
          float_constants += 4 * sizeof(float);
        }
      }
    }
    cbuffer_binding_float_pixel_.up_to_date = true;
    current_graphics_root_up_to_date_ &=
        ~(1u << root_parameter_float_constants_pixel);
  }
  if (!cbuffer_binding_bool_loop_.up_to_date) {
    constexpr uint32_t kBoolLoopConstantsSize = (8 + 32) * sizeof(uint32_t);
    uint8_t* bool_loop_constants = constant_buffer_pool_->Request(
        frame_current_, kBoolLoopConstantsSize,
        D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT, nullptr, nullptr,
        &cbuffer_binding_bool_loop_.address);
    if (bool_loop_constants == nullptr) {
      return false;
    }
    xe::smallcpy_const<kBoolLoopConstantsSize>(
        bool_loop_constants, &regs[XE_GPU_REG_SHADER_CONSTANT_BOOL_000_031]);

    cbuffer_binding_bool_loop_.up_to_date = true;
    current_graphics_root_up_to_date_ &=
        ~(1u << root_parameter_bool_loop_constants);
  }
  if (!cbuffer_binding_fetch_.up_to_date) {
    constexpr uint32_t kFetchConstantsSize = 32 * 6 * sizeof(uint32_t);
    uint8_t* fetch_constants = constant_buffer_pool_->Request(
        frame_current_, kFetchConstantsSize,
        D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT, nullptr, nullptr,
        &cbuffer_binding_fetch_.address);
    if (fetch_constants == nullptr) {
      return false;
    }
    xe::smallcpy_const<kFetchConstantsSize>(
        fetch_constants, &regs[XE_GPU_REG_SHADER_CONSTANT_FETCH_00_0]);

    cbuffer_binding_fetch_.up_to_date = true;
    current_graphics_root_up_to_date_ &=
        ~(1u << root_parameter_fetch_constants);
  }

  //
  // Update descriptors.
  //

  if (!current_shared_memory_binding_is_uav_.has_value() ||
      current_shared_memory_binding_is_uav_.value() != shared_memory_is_uav) {
    current_shared_memory_binding_is_uav_ = shared_memory_is_uav;
    current_graphics_root_up_to_date_ &=
        ~(1u << root_parameter_shared_memory_and_bindful_edram);
  }

  // Get textures and samplers used by the vertex shader, check if the last used
  // samplers are compatible and update them.
  size_t texture_layout_uid_vertex =
      vertex_shader->GetTextureBindingLayoutUserUID();
  size_t sampler_layout_uid_vertex =
      vertex_shader->GetSamplerBindingLayoutUserUID();
  const std::vector<D3D12Shader::TextureBinding>& textures_vertex =
      vertex_shader->GetTextureBindingsAfterTranslation();
  const std::vector<D3D12Shader::SamplerBinding>& samplers_vertex =
      vertex_shader->GetSamplerBindingsAfterTranslation();
  size_t texture_count_vertex = textures_vertex.size();
  size_t sampler_count_vertex = samplers_vertex.size();
  if (sampler_count_vertex) {
    uint32_t& gv_changed = texture_cache_->gv_fetch_changed_[TextureCache::kGvSamplersVertex];
    uint32_t gv_used = 0;
    for (size_t i = 0; i < sampler_count_vertex; ++i) {
      gv_used |= UINT32_C(1) << samplers_vertex[i].fetch_constant;
    }
    const bool gv_same = current_sampler_layout_uid_vertex_ == sampler_layout_uid_vertex && !(gv_changed & gv_used);
    gv_changed &= ~gv_used;
    if (current_sampler_layout_uid_vertex_ != sampler_layout_uid_vertex) {
      gv_changed = 0;
      current_sampler_layout_uid_vertex_ = sampler_layout_uid_vertex;
      cbuffer_binding_descriptor_indices_vertex_.up_to_date = false;
      bindful_samplers_written_vertex_ = false;
    }
    current_samplers_vertex_.resize(
        std::max(current_samplers_vertex_.size(), sampler_count_vertex));
    for (size_t i = gv_same ? sampler_count_vertex : 0; i < sampler_count_vertex; ++i) {
      if (i + 2 < sampler_count_vertex) {
        texture_cache_->PrefetchSamplerParameters(samplers_vertex[i + 2]);
      }
      D3D12TextureCache::SamplerParameters parameters =
          texture_cache_->GetSamplerParameters(samplers_vertex[i]);
      if (current_samplers_vertex_[i] != parameters) {
        cbuffer_binding_descriptor_indices_vertex_.up_to_date = false;
        bindful_samplers_written_vertex_ = false;
        current_samplers_vertex_[i] = parameters;
      }
    }
  }

  // Get textures and samplers used by the pixel shader, check if the last used
  // samplers are compatible and update them.
  size_t texture_layout_uid_pixel, sampler_layout_uid_pixel;
  const std::vector<D3D12Shader::TextureBinding>* textures_pixel;
  const std::vector<D3D12Shader::SamplerBinding>* samplers_pixel;
  size_t texture_count_pixel, sampler_count_pixel;
  if (pixel_shader != nullptr) {
    texture_layout_uid_pixel = pixel_shader->GetTextureBindingLayoutUserUID();
    sampler_layout_uid_pixel = pixel_shader->GetSamplerBindingLayoutUserUID();
    textures_pixel = &pixel_shader->GetTextureBindingsAfterTranslation();
    texture_count_pixel = textures_pixel->size();
    samplers_pixel = &pixel_shader->GetSamplerBindingsAfterTranslation();
    sampler_count_pixel = samplers_pixel->size();
    if (sampler_count_pixel) {
      uint32_t& gv_changed = texture_cache_->gv_fetch_changed_[TextureCache::kGvSamplersPixel];
      uint32_t gv_used = 0;
      for (const D3D12Shader::SamplerBinding& sampler : *samplers_pixel) {
        gv_used |= UINT32_C(1) << sampler.fetch_constant;
      }
      const bool gv_same = current_sampler_layout_uid_pixel_ == sampler_layout_uid_pixel && !(gv_changed & gv_used);
      gv_changed &= ~gv_used;
      if (current_sampler_layout_uid_pixel_ != sampler_layout_uid_pixel) {
        gv_changed = 0;
        current_sampler_layout_uid_pixel_ = sampler_layout_uid_pixel;
        cbuffer_binding_descriptor_indices_pixel_.up_to_date = false;
        bindful_samplers_written_pixel_ = false;
      }
      current_samplers_pixel_.resize(std::max(current_samplers_pixel_.size(),
                                              size_t(sampler_count_pixel)));
      const auto samplers_pixel_derefed = samplers_pixel->data();

      for (uint32_t i = gv_same ? uint32_t(sampler_count_pixel) : 0; i < sampler_count_pixel; ++i) {
        if (i + 2 < sampler_count_pixel) {
          texture_cache_->PrefetchSamplerParameters(
              samplers_pixel_derefed[i + 2]);
        }
        D3D12TextureCache::SamplerParameters parameters =
            texture_cache_->GetSamplerParameters(samplers_pixel_derefed[i]);
        if (current_samplers_pixel_[i] != parameters) {
          current_samplers_pixel_[i] = parameters;
          cbuffer_binding_descriptor_indices_pixel_.up_to_date = false;
          bindful_samplers_written_pixel_ = false;
        }
      }
    }
  } else {
    texture_layout_uid_pixel = PipelineCache::kLayoutUIDEmpty;
    sampler_layout_uid_pixel = PipelineCache::kLayoutUIDEmpty;
    textures_pixel = nullptr;
    texture_count_pixel = 0;
    samplers_pixel = nullptr;
    sampler_count_pixel = 0;
  }

  assert_true(sampler_count_vertex + sampler_count_pixel <= kSamplerHeapSize);

  if (bindless_resources_used_) {
    //
    // Bindless descriptors path.
    //

    // Check if need to write new descriptor indices.
    // Samplers have already been checked.
    if (texture_count_vertex &&
        cbuffer_binding_descriptor_indices_vertex_.up_to_date &&
        (current_texture_layout_uid_vertex_ != texture_layout_uid_vertex ||
         !texture_cache_->AreActiveTextureSRVKeysUpToDate(
             current_texture_srv_keys_vertex_.data(), textures_vertex.data(),
             texture_count_vertex))) {
      cbuffer_binding_descriptor_indices_vertex_.up_to_date = false;
    }
    if (texture_count_pixel &&
        cbuffer_binding_descriptor_indices_pixel_.up_to_date &&
        (current_texture_layout_uid_pixel_ != texture_layout_uid_pixel ||
         !texture_cache_->AreActiveTextureSRVKeysUpToDate(
             current_texture_srv_keys_pixel_.data(), textures_pixel->data(),
             texture_count_pixel))) {
      cbuffer_binding_descriptor_indices_pixel_.up_to_date = false;
    }

    // Get sampler descriptor indices, write new samplers, and handle sampler
    // heap overflow if it happens.
    if ((sampler_count_vertex &&
         !cbuffer_binding_descriptor_indices_vertex_.up_to_date) ||
        (sampler_count_pixel &&
         !cbuffer_binding_descriptor_indices_pixel_.up_to_date)) {
      for (uint32_t i = 0; i < 2; ++i) {
        if (i) {
          // Overflow happened - invalidate sampler bindings because their
          // descriptor indices can't be used anymore (and even if heap creation
          // fails, because current_sampler_bindless_indices_#_ are in an
          // undefined state now) and switch to a new sampler heap.
          cbuffer_binding_descriptor_indices_vertex_.up_to_date = false;
          cbuffer_binding_descriptor_indices_pixel_.up_to_date = false;
          ID3D12DescriptorHeap* sampler_heap_new;
          if (!sampler_bindless_heaps_overflowed_.empty() &&
              sampler_bindless_heaps_overflowed_.front().second <=
                  GetCompletedSubmission()) {
            sampler_heap_new = sampler_bindless_heaps_overflowed_.front().first;
            sampler_bindless_heaps_overflowed_.pop_front();
          } else {
            D3D12_DESCRIPTOR_HEAP_DESC sampler_heap_new_desc;
            sampler_heap_new_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
            sampler_heap_new_desc.NumDescriptors = kSamplerHeapSize;
            sampler_heap_new_desc.Flags =
                D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
            sampler_heap_new_desc.NodeMask = 0;
            if (FAILED(device->CreateDescriptorHeap(
                    &sampler_heap_new_desc, IID_PPV_ARGS(&sampler_heap_new)))) {
              XELOGE(
                  "Failed to create a new bindless sampler descriptor heap "
                  "after an overflow of the previous one");
              return false;
            }
          }
          // Only change the heap if a new heap was created successfully, not to
          // leave the values in an undefined state in case CreateDescriptorHeap
          // has failed.
          sampler_bindless_heaps_overflowed_.push_back(std::make_pair(
              sampler_bindless_heap_current_, GetCurrentSubmission()));
          sampler_bindless_heap_current_ = sampler_heap_new;
          sampler_bindless_heap_cpu_start_ =
              sampler_bindless_heap_current_
                  ->GetCPUDescriptorHandleForHeapStart();
          sampler_bindless_heap_gpu_start_ =
              sampler_bindless_heap_current_
                  ->GetGPUDescriptorHandleForHeapStart();
          sampler_bindless_heap_allocated_ = 0;
          // The only thing the heap is used for now is texture cache samplers -
          // invalidate all of them.
          texture_cache_bindless_sampler_map_.clear();
          deferred_command_list_.SetDescriptorHeaps(
              view_bindless_heap_, sampler_bindless_heap_current_);
          current_graphics_root_up_to_date_ &=
              ~(1u << kRootParameter_Bindless_SamplerHeap);
        }
        bool samplers_overflowed = false;
        if (sampler_count_vertex &&
            !cbuffer_binding_descriptor_indices_vertex_.up_to_date) {
          current_sampler_bindless_indices_vertex_.resize(
              std::max(current_sampler_bindless_indices_vertex_.size(),
                       size_t(sampler_count_vertex)));
          for (uint32_t j = 0; j < sampler_count_vertex; ++j) {
            D3D12TextureCache::SamplerParameters sampler_parameters =
                current_samplers_vertex_[j];
            uint32_t sampler_index;
            auto it = texture_cache_bindless_sampler_map_.find(
                sampler_parameters.value);
            if (it != texture_cache_bindless_sampler_map_.end()) {
              sampler_index = it->second;
            } else {
              if (sampler_bindless_heap_allocated_ >= kSamplerHeapSize) {
                samplers_overflowed = true;
                break;
              }
              sampler_index = sampler_bindless_heap_allocated_++;
              texture_cache_->WriteSampler(
                  sampler_parameters,
                  provider.OffsetSamplerDescriptor(
                      sampler_bindless_heap_cpu_start_, sampler_index));
              texture_cache_bindless_sampler_map_.emplace(
                  sampler_parameters.value, sampler_index);
            }
            current_sampler_bindless_indices_vertex_[j] = sampler_index;
          }
        }
        if (samplers_overflowed) {
          continue;
        }
        if (sampler_count_pixel &&
            !cbuffer_binding_descriptor_indices_pixel_.up_to_date) {
          current_sampler_bindless_indices_pixel_.resize(
              std::max(current_sampler_bindless_indices_pixel_.size(),
                       size_t(sampler_count_pixel)));
          for (uint32_t j = 0; j < sampler_count_pixel; ++j) {
            D3D12TextureCache::SamplerParameters sampler_parameters =
                current_samplers_pixel_[j];
            uint32_t sampler_index;
            auto it = texture_cache_bindless_sampler_map_.find(
                sampler_parameters.value);
            if (it != texture_cache_bindless_sampler_map_.end()) {
              sampler_index = it->second;
            } else {
              if (sampler_bindless_heap_allocated_ >= kSamplerHeapSize) {
                samplers_overflowed = true;
                break;
              }
              sampler_index = sampler_bindless_heap_allocated_++;
              texture_cache_->WriteSampler(
                  sampler_parameters,
                  provider.OffsetSamplerDescriptor(
                      sampler_bindless_heap_cpu_start_, sampler_index));
              texture_cache_bindless_sampler_map_.emplace(
                  sampler_parameters.value, sampler_index);
            }
            current_sampler_bindless_indices_pixel_[j] = sampler_index;
          }
        }
        if (!samplers_overflowed) {
          break;
        }
      }
    }

    if (!cbuffer_binding_descriptor_indices_vertex_.up_to_date) {
      uint32_t* descriptor_indices =
          reinterpret_cast<uint32_t*>(constant_buffer_pool_->Request(
              frame_current_,
              std::max(texture_count_vertex + sampler_count_vertex, size_t(1)) *
                  sizeof(uint32_t),
              D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT, nullptr, nullptr,
              &cbuffer_binding_descriptor_indices_vertex_.address));
      if (!descriptor_indices) {
        return false;
      }
      for (size_t i = 0; i < texture_count_vertex; ++i) {
        if (i + 8 < texture_count_vertex) {
          texture_cache_->PrefetchTextureBinding<swcache::PrefetchTag::Level2>(
              textures_vertex[i + 8].fetch_constant);
        }
        const D3D12Shader::TextureBinding& texture = textures_vertex[i];
        descriptor_indices[texture.bindless_descriptor_index] =
            texture_cache_->GetActiveTextureBindlessSRVIndex(texture) -
            uint32_t(SystemBindlessView::kUnboundedSRVsStart);
      }
      current_texture_layout_uid_vertex_ = texture_layout_uid_vertex;
      if (texture_count_vertex) {
        current_texture_srv_keys_vertex_.resize(
            std::max(current_texture_srv_keys_vertex_.size(),
                     size_t(texture_count_vertex)));
        texture_cache_->WriteActiveTextureSRVKeys(
            current_texture_srv_keys_vertex_.data(), textures_vertex.data(),
            texture_count_vertex);
      }
      // Current samplers have already been updated.
      for (size_t i = 0; i < sampler_count_vertex; ++i) {
        descriptor_indices[samplers_vertex[i].bindless_descriptor_index] =
            current_sampler_bindless_indices_vertex_[i];
      }
      cbuffer_binding_descriptor_indices_vertex_.up_to_date = true;
      current_graphics_root_up_to_date_ &=
          ~(1u << kRootParameter_Bindless_DescriptorIndicesVertex);
    }

    if (!cbuffer_binding_descriptor_indices_pixel_.up_to_date) {
      uint32_t* descriptor_indices =
          reinterpret_cast<uint32_t*>(constant_buffer_pool_->Request(
              frame_current_,
              std::max(texture_count_pixel + sampler_count_pixel, size_t(1)) *
                  sizeof(uint32_t),
              D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT, nullptr, nullptr,
              &cbuffer_binding_descriptor_indices_pixel_.address));
      if (!descriptor_indices) {
        return false;
      }
      for (size_t i = 0; i < texture_count_pixel; ++i) {
        const D3D12Shader::TextureBinding& texture = (*textures_pixel)[i];
        descriptor_indices[texture.bindless_descriptor_index] =
            texture_cache_->GetActiveTextureBindlessSRVIndex(texture) -
            uint32_t(SystemBindlessView::kUnboundedSRVsStart);
      }
      current_texture_layout_uid_pixel_ = texture_layout_uid_pixel;
      if (texture_count_pixel) {
        current_texture_srv_keys_pixel_.resize(
            std::max(current_texture_srv_keys_pixel_.size(),
                     size_t(texture_count_pixel)));
        texture_cache_->WriteActiveTextureSRVKeys(
            current_texture_srv_keys_pixel_.data(), textures_pixel->data(),
            texture_count_pixel);
      }
      // Current samplers have already been updated.
      for (size_t i = 0; i < sampler_count_pixel; ++i) {
        descriptor_indices[(*samplers_pixel)[i].bindless_descriptor_index] =
            current_sampler_bindless_indices_pixel_[i];
      }
      cbuffer_binding_descriptor_indices_pixel_.up_to_date = true;
      current_graphics_root_up_to_date_ &=
          ~(1u << kRootParameter_Bindless_DescriptorIndicesPixel);
    }
  } else {
    bool retflag;
    bool retval = UpdateBindings_BindfulPath(
        texture_layout_uid_vertex, textures_vertex, texture_layout_uid_pixel,
        textures_pixel, sampler_count_vertex, sampler_count_pixel, retflag);
    if (retflag) {
      return retval;
    }
  }

  // Update the root parameters.
  if (!(current_graphics_root_up_to_date_ &
        (1u << root_parameter_fetch_constants))) {
    deferred_command_list_.D3DSetGraphicsRootConstantBufferView(
        root_parameter_fetch_constants, cbuffer_binding_fetch_.address);
    current_graphics_root_up_to_date_ |= 1u << root_parameter_fetch_constants;
  }
  if (!(current_graphics_root_up_to_date_ &
        (1u << root_parameter_float_constants_vertex))) {
    deferred_command_list_.D3DSetGraphicsRootConstantBufferView(
        root_parameter_float_constants_vertex,
        cbuffer_binding_float_vertex_.address);
    current_graphics_root_up_to_date_ |=
        1u << root_parameter_float_constants_vertex;
  }
  if (!(current_graphics_root_up_to_date_ &
        (1u << root_parameter_float_constants_pixel))) {
    deferred_command_list_.D3DSetGraphicsRootConstantBufferView(
        root_parameter_float_constants_pixel,
        cbuffer_binding_float_pixel_.address);
    current_graphics_root_up_to_date_ |=
        1u << root_parameter_float_constants_pixel;
  }
  if (!(current_graphics_root_up_to_date_ &
        (1u << root_parameter_system_constants))) {
    deferred_command_list_.D3DSetGraphicsRootConstantBufferView(
        root_parameter_system_constants, cbuffer_binding_system_.address);
    current_graphics_root_up_to_date_ |= 1u << root_parameter_system_constants;
  }
  if (!(current_graphics_root_up_to_date_ &
        (1u << root_parameter_bool_loop_constants))) {
    deferred_command_list_.D3DSetGraphicsRootConstantBufferView(
        root_parameter_bool_loop_constants, cbuffer_binding_bool_loop_.address);
    current_graphics_root_up_to_date_ |= 1u
                                         << root_parameter_bool_loop_constants;
  }
  if (!(current_graphics_root_up_to_date_ &
        (1u << root_parameter_shared_memory_and_bindful_edram))) {
    assert_true(current_shared_memory_binding_is_uav_.has_value());
    D3D12_GPU_DESCRIPTOR_HANDLE gpu_handle_shared_memory_and_bindful_edram;
    if (bindless_resources_used_) {
      gpu_handle_shared_memory_and_bindful_edram =
          provider.OffsetViewDescriptor(
              view_bindless_heap_gpu_start_,
              uint32_t(current_shared_memory_binding_is_uav_.value()
                           ? SystemBindlessView ::
                                 kNullRawSRVAndSharedMemoryRawUAVStart
                           : SystemBindlessView ::
                                 kSharedMemoryRawSRVAndNullRawUAVStart));
    } else {
      gpu_handle_shared_memory_and_bindful_edram =
          current_shared_memory_binding_is_uav_.value()
              ? gpu_handle_shared_memory_uav_and_edram_
              : gpu_handle_shared_memory_srv_and_edram_;
    }
    deferred_command_list_.D3DSetGraphicsRootDescriptorTable(
        root_parameter_shared_memory_and_bindful_edram,
        gpu_handle_shared_memory_and_bindful_edram);
    current_graphics_root_up_to_date_ |=
        1u << root_parameter_shared_memory_and_bindful_edram;
  }
  if (bindless_resources_used_) {
    if (!(current_graphics_root_up_to_date_ &
          (1u << kRootParameter_Bindless_DescriptorIndicesPixel))) {
      deferred_command_list_.D3DSetGraphicsRootConstantBufferView(
          kRootParameter_Bindless_DescriptorIndicesPixel,
          cbuffer_binding_descriptor_indices_pixel_.address);
      current_graphics_root_up_to_date_ |=
          1u << kRootParameter_Bindless_DescriptorIndicesPixel;
    }
    if (!(current_graphics_root_up_to_date_ &
          (1u << kRootParameter_Bindless_DescriptorIndicesVertex))) {
      deferred_command_list_.D3DSetGraphicsRootConstantBufferView(
          kRootParameter_Bindless_DescriptorIndicesVertex,
          cbuffer_binding_descriptor_indices_vertex_.address);
      current_graphics_root_up_to_date_ |=
          1u << kRootParameter_Bindless_DescriptorIndicesVertex;
    }
    if (!(current_graphics_root_up_to_date_ &
          (1u << kRootParameter_Bindless_SamplerHeap))) {
      deferred_command_list_.D3DSetGraphicsRootDescriptorTable(
          kRootParameter_Bindless_SamplerHeap,
          sampler_bindless_heap_gpu_start_);
      current_graphics_root_up_to_date_ |=
          1u << kRootParameter_Bindless_SamplerHeap;
    }
    if (!(current_graphics_root_up_to_date_ &
          (1u << kRootParameter_Bindless_ViewHeap))) {
      deferred_command_list_.D3DSetGraphicsRootDescriptorTable(
          kRootParameter_Bindless_ViewHeap, view_bindless_heap_gpu_start_);
      current_graphics_root_up_to_date_ |= 1u
                                           << kRootParameter_Bindless_ViewHeap;
    }
  } else {
    UpdateBindings_UpdateRootBindful();
  }

  return true;
}
XE_COLD
XE_NOINLINE
void D3D12CommandProcessor::UpdateBindings_UpdateRootBindful() {
  uint32_t extra_index;
  extra_index = current_graphics_root_bindful_extras_.textures_pixel;
  if (extra_index != RootBindfulExtraParameterIndices::kUnavailable &&
      !(current_graphics_root_up_to_date_ & (1u << extra_index))) {
    deferred_command_list_.D3DSetGraphicsRootDescriptorTable(
        extra_index, gpu_handle_textures_pixel_);
    current_graphics_root_up_to_date_ |= 1u << extra_index;
  }
  extra_index = current_graphics_root_bindful_extras_.samplers_pixel;
  if (extra_index != RootBindfulExtraParameterIndices::kUnavailable &&
      !(current_graphics_root_up_to_date_ & (1u << extra_index))) {
    deferred_command_list_.D3DSetGraphicsRootDescriptorTable(
        extra_index, gpu_handle_samplers_pixel_);
    current_graphics_root_up_to_date_ |= 1u << extra_index;
  }
  extra_index = current_graphics_root_bindful_extras_.textures_vertex;
  if (extra_index != RootBindfulExtraParameterIndices::kUnavailable &&
      !(current_graphics_root_up_to_date_ & (1u << extra_index))) {
    deferred_command_list_.D3DSetGraphicsRootDescriptorTable(
        extra_index, gpu_handle_textures_vertex_);
    current_graphics_root_up_to_date_ |= 1u << extra_index;
  }
  extra_index = current_graphics_root_bindful_extras_.samplers_vertex;
  if (extra_index != RootBindfulExtraParameterIndices::kUnavailable &&
      !(current_graphics_root_up_to_date_ & (1u << extra_index))) {
    deferred_command_list_.D3DSetGraphicsRootDescriptorTable(
        extra_index, gpu_handle_samplers_vertex_);
    current_graphics_root_up_to_date_ |= 1u << extra_index;
  }
}
XE_NOINLINE
XE_COLD
bool D3D12CommandProcessor::UpdateBindings_BindfulPath(
    const size_t texture_layout_uid_vertex,
    const std::vector<xe::gpu::DxbcShader::TextureBinding>& textures_vertex,
    const size_t texture_layout_uid_pixel,
    const std::vector<xe::gpu::DxbcShader::TextureBinding>* textures_pixel,
    const size_t sampler_count_vertex, const size_t sampler_count_pixel,
    bool& retflag) {
  retflag = true;
  auto& provider = this->GetD3D12Provider();
  size_t texture_count_pixel = textures_pixel ? textures_pixel->size() : 0;
  size_t texture_count_vertex = textures_vertex.size();
  //
  // Bindful descriptors path.
  //

  // See what descriptors need to be updated.
  // Samplers have already been checked.
  bool write_textures_vertex =
      texture_count_vertex &&
      (!bindful_textures_written_vertex_ ||
       current_texture_layout_uid_vertex_ != texture_layout_uid_vertex ||
       !texture_cache_->AreActiveTextureSRVKeysUpToDate(
           current_texture_srv_keys_vertex_.data(), textures_vertex.data(),
           texture_count_vertex));
  bool write_textures_pixel =
      texture_count_pixel &&
      (!bindful_textures_written_pixel_ ||
       current_texture_layout_uid_pixel_ != texture_layout_uid_pixel ||
       !texture_cache_->AreActiveTextureSRVKeysUpToDate(
           current_texture_srv_keys_pixel_.data(), textures_pixel->data(),
           texture_count_pixel));
  bool write_samplers_vertex =
      sampler_count_vertex && !bindful_samplers_written_vertex_;
  bool write_samplers_pixel =
      sampler_count_pixel && !bindful_samplers_written_pixel_;
  bool edram_rov_used = render_target_cache_->GetPath() ==
                        RenderTargetCache::Path::kPixelShaderInterlock;

  // Allocate the descriptors.
  size_t view_count_partial_update = 0;
  if (write_textures_vertex) {
    view_count_partial_update += texture_count_vertex;
  }
  if (write_textures_pixel) {
    view_count_partial_update += texture_count_pixel;
  }
  // Shared memory SRV and null UAV + null SRV and shared memory UAV +
  // textures.
  size_t view_count_full_update =
      4 + texture_count_vertex + texture_count_pixel;
  if (edram_rov_used) {
    // + EDRAM UAV and ZPD counter UAV in two tables (with the shared memory
    // SRV and with the shared memory UAV).
    view_count_full_update += 4;
  }
  D3D12_CPU_DESCRIPTOR_HANDLE view_cpu_handle;
  D3D12_GPU_DESCRIPTOR_HANDLE view_gpu_handle;
  uint32_t descriptor_size_view = provider.GetViewDescriptorSize();
  uint64_t view_heap_index = RequestViewBindfulDescriptors(
      draw_view_bindful_heap_index_, uint32_t(view_count_partial_update),
      uint32_t(view_count_full_update), view_cpu_handle, view_gpu_handle);
  if (view_heap_index ==
      ui::d3d12::D3D12DescriptorHeapPool::kHeapIndexInvalid) {
    XELOGE("Failed to allocate view descriptors");
    return false;
  }
  size_t sampler_count_partial_update = 0;
  if (write_samplers_vertex) {
    sampler_count_partial_update += sampler_count_vertex;
  }
  if (write_samplers_pixel) {
    sampler_count_partial_update += sampler_count_pixel;
  }
  D3D12_CPU_DESCRIPTOR_HANDLE sampler_cpu_handle = {};
  D3D12_GPU_DESCRIPTOR_HANDLE sampler_gpu_handle = {};
  uint32_t descriptor_size_sampler = provider.GetSamplerDescriptorSize();
  uint64_t sampler_heap_index =
      ui::d3d12::D3D12DescriptorHeapPool::kHeapIndexInvalid;
  if (sampler_count_vertex != 0 || sampler_count_pixel != 0) {
    sampler_heap_index = RequestSamplerBindfulDescriptors(
        draw_sampler_bindful_heap_index_,
        uint32_t(sampler_count_partial_update),
        uint32_t(sampler_count_vertex + sampler_count_pixel),
        sampler_cpu_handle, sampler_gpu_handle);
    if (sampler_heap_index ==
        ui::d3d12::D3D12DescriptorHeapPool::kHeapIndexInvalid) {
      XELOGE("Failed to allocate sampler descriptors");
      return false;
    }
  }
  if (draw_view_bindful_heap_index_ != view_heap_index) {
    // Need to update all view descriptors.
    write_textures_vertex = texture_count_vertex != 0;
    write_textures_pixel = texture_count_pixel != 0;
    bindful_textures_written_vertex_ = false;
    bindful_textures_written_pixel_ = false;
    // If updating fully, write the shared memory SRV and UAV descriptors and,
    // if needed, the EDRAM and ZPD counter descriptors.
    // SRV + null UAV + EDRAM + ZPD counter.
    gpu_handle_shared_memory_srv_and_edram_ = view_gpu_handle;
    shared_memory_->WriteRawSRVDescriptor(view_cpu_handle);
    view_cpu_handle.ptr += descriptor_size_view;
    view_gpu_handle.ptr += descriptor_size_view;
    ui::d3d12::util::CreateBufferRawUAV(provider.GetDevice(), view_cpu_handle,
                                        nullptr, 0);
    view_cpu_handle.ptr += descriptor_size_view;
    view_gpu_handle.ptr += descriptor_size_view;
    if (edram_rov_used) {
      render_target_cache_->WriteEdramUintPow2UAVDescriptor(view_cpu_handle, 2);
      view_cpu_handle.ptr += descriptor_size_view;
      view_gpu_handle.ptr += descriptor_size_view;
      WriteZPDROVCounterRawUAVDescriptor(view_cpu_handle);
      view_cpu_handle.ptr += descriptor_size_view;
      view_gpu_handle.ptr += descriptor_size_view;
    }
    // Null SRV + UAV + EDRAM + ZPD counter.
    gpu_handle_shared_memory_uav_and_edram_ = view_gpu_handle;
    ui::d3d12::util::CreateBufferRawSRV(provider.GetDevice(), view_cpu_handle,
                                        nullptr, 0);
    view_cpu_handle.ptr += descriptor_size_view;
    view_gpu_handle.ptr += descriptor_size_view;
    shared_memory_->WriteRawUAVDescriptor(view_cpu_handle);
    view_cpu_handle.ptr += descriptor_size_view;
    view_gpu_handle.ptr += descriptor_size_view;
    if (edram_rov_used) {
      render_target_cache_->WriteEdramUintPow2UAVDescriptor(view_cpu_handle, 2);
      view_cpu_handle.ptr += descriptor_size_view;
      view_gpu_handle.ptr += descriptor_size_view;
      WriteZPDROVCounterRawUAVDescriptor(view_cpu_handle);
      view_cpu_handle.ptr += descriptor_size_view;
      view_gpu_handle.ptr += descriptor_size_view;
    }
    current_graphics_root_up_to_date_ &=
        ~(1u << kRootParameter_Bindful_SharedMemoryAndEdram);
  }
  if (sampler_heap_index !=
          ui::d3d12::D3D12DescriptorHeapPool::kHeapIndexInvalid &&
      draw_sampler_bindful_heap_index_ != sampler_heap_index) {
    write_samplers_vertex = sampler_count_vertex != 0;
    write_samplers_pixel = sampler_count_pixel != 0;
    bindful_samplers_written_vertex_ = false;
    bindful_samplers_written_pixel_ = false;
  }

  // Write the descriptors.
  if (write_textures_vertex) {
    assert_true(current_graphics_root_bindful_extras_.textures_vertex !=
                RootBindfulExtraParameterIndices::kUnavailable);
    gpu_handle_textures_vertex_ = view_gpu_handle;
    for (size_t i = 0; i < texture_count_vertex; ++i) {
      texture_cache_->WriteActiveTextureBindfulSRV(textures_vertex[i],
                                                   view_cpu_handle);
      view_cpu_handle.ptr += descriptor_size_view;
      view_gpu_handle.ptr += descriptor_size_view;
    }
    current_texture_layout_uid_vertex_ = texture_layout_uid_vertex;
    current_texture_srv_keys_vertex_.resize(std::max(
        current_texture_srv_keys_vertex_.size(), size_t(texture_count_vertex)));
    texture_cache_->WriteActiveTextureSRVKeys(
        current_texture_srv_keys_vertex_.data(), textures_vertex.data(),
        texture_count_vertex);
    bindful_textures_written_vertex_ = true;
    current_graphics_root_up_to_date_ &=
        ~(1u << current_graphics_root_bindful_extras_.textures_vertex);
  }
  if (write_textures_pixel) {
    assert_true(current_graphics_root_bindful_extras_.textures_pixel !=
                RootBindfulExtraParameterIndices::kUnavailable);
    gpu_handle_textures_pixel_ = view_gpu_handle;
    for (size_t i = 0; i < texture_count_pixel; ++i) {
      texture_cache_->WriteActiveTextureBindfulSRV((*textures_pixel)[i],
                                                   view_cpu_handle);
      view_cpu_handle.ptr += descriptor_size_view;
      view_gpu_handle.ptr += descriptor_size_view;
    }
    current_texture_layout_uid_pixel_ = texture_layout_uid_pixel;
    current_texture_srv_keys_pixel_.resize(std::max(
        current_texture_srv_keys_pixel_.size(), size_t(texture_count_pixel)));
    texture_cache_->WriteActiveTextureSRVKeys(
        current_texture_srv_keys_pixel_.data(), textures_pixel->data(),
        texture_count_pixel);
    bindful_textures_written_pixel_ = true;
    current_graphics_root_up_to_date_ &=
        ~(1u << current_graphics_root_bindful_extras_.textures_pixel);
  }
  if (write_samplers_vertex) {
    assert_true(current_graphics_root_bindful_extras_.samplers_vertex !=
                RootBindfulExtraParameterIndices::kUnavailable);
    gpu_handle_samplers_vertex_ = sampler_gpu_handle;
    for (size_t i = 0; i < sampler_count_vertex; ++i) {
      texture_cache_->WriteSampler(current_samplers_vertex_[i],
                                   sampler_cpu_handle);
      sampler_cpu_handle.ptr += descriptor_size_sampler;
      sampler_gpu_handle.ptr += descriptor_size_sampler;
    }
    // Current samplers have already been updated.
    bindful_samplers_written_vertex_ = true;
    current_graphics_root_up_to_date_ &=
        ~(1u << current_graphics_root_bindful_extras_.samplers_vertex);
  }
  if (write_samplers_pixel) {
    assert_true(current_graphics_root_bindful_extras_.samplers_pixel !=
                RootBindfulExtraParameterIndices::kUnavailable);
    gpu_handle_samplers_pixel_ = sampler_gpu_handle;
    for (size_t i = 0; i < sampler_count_pixel; ++i) {
      texture_cache_->WriteSampler(current_samplers_pixel_[i],
                                   sampler_cpu_handle);
      sampler_cpu_handle.ptr += descriptor_size_sampler;
      sampler_gpu_handle.ptr += descriptor_size_sampler;
    }
    // Current samplers have already been updated.
    bindful_samplers_written_pixel_ = true;
    current_graphics_root_up_to_date_ &=
        ~(1u << current_graphics_root_bindful_extras_.samplers_pixel);
  }

  // Wrote new descriptors on the current page.
  draw_view_bindful_heap_index_ = view_heap_index;
  if (sampler_heap_index !=
      ui::d3d12::D3D12DescriptorHeapPool::kHeapIndexInvalid) {
    draw_sampler_bindful_heap_index_ = sampler_heap_index;
  }
  retflag = false;
  return {};
}

ID3D12Resource* D3D12CommandProcessor::RequestReadbackBuffer(uint32_t size) {
  if (size == 0) {
    return nullptr;
  }

  size = AlignReadbackBufferSize(size);

  if (size > memexport_readback_buffer_size_) {
    const ui::d3d12::D3D12Provider& provider = GetD3D12Provider();
    ID3D12Device* device = provider.GetDevice();
    D3D12_RESOURCE_DESC buffer_desc;
    ui::d3d12::util::FillBufferResourceDesc(buffer_desc, size,
                                            D3D12_RESOURCE_FLAG_NONE);
    ID3D12Resource* buffer;
    if (FAILED(device->CreateCommittedResource(
            &ui::d3d12::util::kHeapPropertiesReadback,
            provider.GetHeapFlagCreateNotZeroed(), &buffer_desc,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&buffer)))) {
      xe::spartan::gpu_memory_short = true;  // Game Vault (spartan_trace.h)
      XELOGE("Failed to create a {} MB readback buffer", size >> 20);
      return nullptr;
    }
    if (memexport_readback_buffer_ != nullptr) {
      memexport_readback_buffer_->Release();
    }
    memexport_readback_buffer_ = buffer;
    memexport_readback_buffer_size_ = size;
  }
  return memexport_readback_buffer_;
}

void D3D12CommandProcessor::EnsureZPDQueryResources() {
  if (GetZPDMode() == ZPDMode::kFake || !zpd_host_query_pool_) {
    return;
  }

  bool can_recreate = !zpd_active_segment_.logical_active &&
                      !zpd_active_segment_.segment_active &&
                      zpd_active_query_index_ == UINT32_MAX &&
                      !zpd_active_query_is_rov_ &&
                      !zpd_host_query_pool_->has_pending_resolve_batch() &&
                      zpd_resolves_in_flight_.empty();
  bool needs_rov_counter = render_target_cache_ &&
                           render_target_cache_->GetPath() ==
                               RenderTargetCache::Path::kPixelShaderInterlock;
  zpd_query_pool_needs_rov_counter_ = needs_rov_counter;
  // The ROV counter clear uses WriteBufferImmediate, so only initialize when
  // CommandList2 is available.
  bool can_initialize_rov_counter = needs_rov_counter && command_list_2_;

  bool resources_initialized = zpd_host_query_pool_->EnsureInitialized(
      GetD3D12Provider(), kZPDQueryPoolCapacity, can_recreate,
      can_initialize_rov_counter);
  ID3D12Resource* rov_counter_buffer = nullptr;
  uint32_t rov_counter_capacity = 0;
  if (resources_initialized && zpd_host_query_pool_->rov_initialized()) {
    rov_counter_buffer = zpd_host_query_pool_->rov_counter_buffer();
    rov_counter_capacity = zpd_host_query_pool_->capacity();
  }
  if (bindless_resources_used_) {
    WriteZPDROVCounterRawUAVDescriptor(GetD3D12Provider().OffsetViewDescriptor(
        view_bindless_heap_cpu_start_,
        uint32_t(SystemBindlessView::kZpdROVCounterRawUAV)));
  } else if (bindful_zpd_rov_counter_buffer_ != rov_counter_buffer ||
             bindful_zpd_rov_counter_capacity_ != rov_counter_capacity) {
    // If the ROV counter appears or changes after a bindful page was built,
    // then an old page can end up counting into a null/stale UAV. So invalidate
    // it and let the normal bindful rebuild pick up the current counter.
    bindful_zpd_rov_counter_buffer_ = rov_counter_buffer;
    bindful_zpd_rov_counter_capacity_ = rov_counter_capacity;
    draw_view_bindful_heap_index_ =
        ui::d3d12::D3D12DescriptorHeapPool::kHeapIndexInvalid;
  }
  if (zpd_query_pool_needs_rov_counter_ && !IsZPDQueryPoolReady()) {
    if (!command_list_2_) {
      XELOGW(
          "ZPD/D3D12: ROV counter unavailable because CommandList2 is not "
          "available; keeping counter index sentinel active");
    } else {
      XELOGW(
          "ZPD/D3D12: ROV counter resources unavailable; keeping counter index "
          "sentinel active");
    }
  }
}

bool D3D12CommandProcessor::IsZPDQueryPoolReady() const {
  if (!zpd_host_query_pool_ || !zpd_host_query_pool_->rtv_initialized()) {
    return false;
  }
  if (!zpd_query_pool_needs_rov_counter_) {
    return true;
  }
  return zpd_host_query_pool_->rov_initialized();
}

bool D3D12CommandProcessor::CanOpenZPDQuery() const { return submission_open_; }

CommandProcessor::QueryOpenResult D3D12CommandProcessor::OpenZPDQuery(
    ReportHandle report_handle, bool can_close_submission) {
  bool use_rov_counter_path = zpd_query_pool_needs_rov_counter_ &&
                              zpd_host_query_pool_->rov_initialized();
  bool is_pool_exhausted = !zpd_host_query_pool_->has_free_indices();

  if (is_pool_exhausted) {
    PumpQueryResolves();
    is_pool_exhausted = !zpd_host_query_pool_->has_free_indices();
  }

  bool waited_for_submission = false;

  if (is_pool_exhausted) {
    if (GetZPDMode() == ZPDMode::kFast || GetZPDMode() == ZPDMode::kFastAlt) {
      return QueryOpenResult::kPoolExhausted;
    }

    uint64_t wait_for = 0;
    if (!zpd_resolves_in_flight_.empty()) {
      wait_for = zpd_resolves_in_flight_.front().submission;
    }

    uint64_t completed_submission = GetCompletedSubmission();
    if (wait_for > completed_submission) {
      if (wait_for >= GetCurrentSubmission()) {
        if (can_close_submission) {
          if (!EndSubmission(false)) {
            return QueryOpenResult::kFailed;
          }
        }
        return QueryOpenResult::kDeferred;
      }

      const uint64_t gv_w0 = GvNowNs();
      xe::spartan::GpuPhaseScope spartan_query(xe::spartan::GpuPhase::kQueryWait);
      completion_timeline_->AwaitSubmissionAndUpdateCompleted(wait_for);
      gv_submit_stats[7]++;
      gv_submit_stats[8] += GvNowNs() - gv_w0;
      waited_for_submission = true;
      PumpQueryResolves();
      is_pool_exhausted = !zpd_host_query_pool_->has_free_indices();
    }
  }

  if (is_pool_exhausted) {
    return waited_for_submission ? QueryOpenResult::kPoolExhausted
                                 : QueryOpenResult::kDeferred;
  }

  if (!zpd_host_query_pool_->AcquireQueryIndex(zpd_active_query_index_,
                                               zpd_active_query_generation_)) {
    return QueryOpenResult::kFailed;
  }

  zpd_active_query_is_rov_ = use_rov_counter_path;

  // ROV queries don't use D3D12 occlusion queries at all.
  // While the segment is open, the translated pixel shader accumulates passed
  // MSAA samples into one counter slot selected via zpd_rov_counter_index.
  // Clear the slot here so a recycled index never inherits old counts.
  if (zpd_active_query_is_rov_) {
    zpd_host_query_pool_->ClearROVCounter(deferred_command_list_,
                                          zpd_active_query_index_);
    return QueryOpenResult::kOpened;
  }

  zpd_host_query_pool_->BeginQuery(deferred_command_list_,
                                   zpd_active_query_index_);
  return QueryOpenResult::kOpened;
}

bool D3D12CommandProcessor::CloseZPDQuery(ReportHandle report_handle,
                                          uint64_t& out_submission) {
  if (zpd_active_query_is_rov_) {
    zpd_host_query_pool_->QueueQueryResolve(zpd_active_query_index_, true);
  } else {
    zpd_host_query_pool_->EndQuery(deferred_command_list_,
                                   zpd_active_query_index_);
    zpd_host_query_pool_->QueueQueryResolve(zpd_active_query_index_, false);
  }

  PendingQueryResolve resolve;
  resolve.submission = GetCurrentSubmission();
  resolve.query_index = zpd_active_query_index_;
  resolve.query_generation = zpd_active_query_generation_;
  resolve.scale_area = GetZPDScaleArea();
  resolve.uses_rov_counter = zpd_active_query_is_rov_;
  resolve.report_handle = report_handle;
  zpd_resolves_in_flight_.push_back(resolve);

  out_submission = resolve.submission;

  zpd_active_query_index_ = UINT32_MAX;
  zpd_active_query_generation_ = 0;
  zpd_active_query_is_rov_ = false;
  return true;
}

bool D3D12CommandProcessor::DiscardZPDQuery() {
  if (zpd_active_query_is_rov_) {
    // The slot counter may be dirty if draws ran between OpenZPDQuery and here,
    // but the next OpenZPDQuery will zero it before any new shader accumulates.
    zpd_host_query_pool_->ReleaseQueryIndex(zpd_active_query_index_,
                                            zpd_active_query_generation_);
    zpd_active_query_index_ = UINT32_MAX;
    zpd_active_query_generation_ = 0;
    zpd_active_query_is_rov_ = false;
    return true;
  }

  // D3D12 requires a paired EndQuery before the slot can be released.
  // EndSubmission flushes it so the slot can be freed without a resolve.
  zpd_host_query_pool_->EndQuery(deferred_command_list_,
                                 zpd_active_query_index_);
  if (!EndSubmission(false)) {
    return false;
  }
  zpd_host_query_pool_->ReleaseQueryIndex(zpd_active_query_index_,
                                          zpd_active_query_generation_);
  zpd_active_query_index_ = UINT32_MAX;
  zpd_active_query_generation_ = 0;
  zpd_active_query_is_rov_ = false;
  return true;
}

void D3D12CommandProcessor::PumpQueryResolves() {
  if (GetZPDMode() == ZPDMode::kFake || !zpd_host_query_pool_) {
    return;
  }

  uint64_t completed = GetCompletedSubmission();
  if (completed == 0) {
    return;
  }

  while (!zpd_resolves_in_flight_.empty()) {
    if (zpd_resolves_in_flight_.front().submission > completed) {
      break;
    }
    PendingQueryResolve resolve = zpd_resolves_in_flight_.front();
    zpd_resolves_in_flight_.pop_front();

    if (zpd_host_query_pool_->GenerationMatches(resolve.query_index,
                                                resolve.query_generation)) {
      uint64_t raw_samples = zpd_host_query_pool_->GetQueryReadbackValue(
          resolve.query_index, resolve.uses_rov_counter);
      zpd_host_query_pool_->ReleaseQueryIndex(resolve.query_index,
                                              resolve.query_generation);
      OnZPDQueryResolved(resolve.report_handle, raw_samples,
                         resolve.scale_area);
    }
  }
}

bool D3D12CommandProcessor::AwaitQueryResolve(ReportHandle report_handle,
                                              uint64_t wait_for_submission) {
  if (GetZPDMode() == ZPDMode::kFake) {
    return false;
  }

  PumpQueryResolves();

  auto it = logical_zpd_reports_.find(report_handle);
  if (it == logical_zpd_reports_.end()) {
    return true;
  }
  if (it->second.pending_segments == 0 && it->second.ended) {
    return true;
  }
  if (wait_for_submission == 0) {
    return false;
  }

  // Ensure the submission is flushed.
  if (wait_for_submission >= GetCurrentSubmission()) {
    if (!submission_open_) {
      return false;
    }
    if (!CanEndSubmissionImmediately()) {
      pipeline_cache_->AwaitPipelineCompletion();
    }
    if (!CanEndSubmissionImmediately() || !EndSubmission(false)) {
      return false;
    }
  }

  if (wait_for_submission > GetCompletedSubmission()) {
    const uint64_t gv_w0 = GvNowNs();
    xe::spartan::GpuPhaseScope spartan_query(xe::spartan::GpuPhase::kQueryWait);
    completion_timeline_->AwaitSubmissionAndUpdateCompleted(
        wait_for_submission);
    gv_submit_stats[7]++;
    gv_submit_stats[8] += GvNowNs() - gv_w0;
  }

  PumpQueryResolves();

  it = logical_zpd_reports_.find(report_handle);
  return it == logical_zpd_reports_.end() ||
         (it->second.pending_segments == 0 && it->second.ended);
}

void D3D12CommandProcessor::RecordZPDResolveBatch() {
  zpd_host_query_pool_->FlushResolveBatch(deferred_command_list_,
                                          submission_open_);
}

void D3D12CommandProcessor::WriteGammaRampSRV(
    bool is_pwl, D3D12_CPU_DESCRIPTOR_HANDLE handle) const {
  ID3D12Device* device = GetD3D12Provider().GetDevice();
  D3D12_SHADER_RESOURCE_VIEW_DESC desc;
  desc.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
  desc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
  desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
  desc.Buffer.StructureByteStride = 0;
  desc.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_NONE;
  if (is_pwl) {
    desc.Format = DXGI_FORMAT_R16G16_UINT;
    desc.Buffer.FirstElement = 256 * 4 / 4;
    desc.Buffer.NumElements = 128 * 3;
  } else {
    desc.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
    desc.Buffer.FirstElement = 0;
    desc.Buffer.NumElements = 256;
  }
  device->CreateShaderResourceView(gamma_ramp_buffer_.Get(), &desc, handle);
}

void D3D12CommandProcessor::WriteZPDROVCounterRawUAVDescriptor(
    D3D12_CPU_DESCRIPTOR_HANDLE handle) const {
  ID3D12Device* device = GetD3D12Provider().GetDevice();
  if (zpd_host_query_pool_ && zpd_host_query_pool_->rov_initialized()) {
    ui::d3d12::util::CreateBufferRawUAV(
        device, handle, zpd_host_query_pool_->rov_counter_buffer(),
        sizeof(uint32_t) * zpd_host_query_pool_->capacity());
    return;
  }

  ui::d3d12::util::CreateBufferRawUAV(device, handle, nullptr, 0);
}

#define COMMAND_PROCESSOR D3D12CommandProcessor

#include "../pm4_command_processor_implement.h"
#undef COMMAND_PROCESSOR
}  // namespace d3d12
}  // namespace gpu
}  // namespace xe
