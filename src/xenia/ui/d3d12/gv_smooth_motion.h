// Copyright (c) 2026 Skitzelles - part of Game Vault, https://github.com/skitzellez/xbox-game-vault
// PolyForm Noncommercial License 1.0.0: not for sale, and this notice stays in every copy.
// Game Vault smooth motion: a made picture between two of the game's, for games that run at half (or less) of the TV's
// refresh rate. The made picture is shown at once, the game's own one a refresh later. gv_smooth.hlsl has the method.
#ifndef XENIA_UI_D3D12_GV_SMOOTH_MOTION_H_
#define XENIA_UI_D3D12_GV_SMOOTH_MOTION_H_

#include <atomic>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

#include "third_party/fmt/include/fmt/format.h"

#include "xenia/base/cvar.h"
#include "xenia/base/gv_display.h"
#include "xenia/base/logging.h"
#include "xenia/ui/d3d12/d3d12_provider.h"
#include "xenia/ui/d3d12/d3d12_util.h"

DECLARE_bool(gv_smooth_motion_any_speed);

namespace xe {
namespace ui {
namespace d3d12 {
namespace gv_smooth_shaders {
#include "xenia/ui/d3d12/gv_smooth_shaders.h"
}

class GvSmoothMotion {
 public:
  // For the live log: what it did since the last call ("" = never used).
  static std::string TakeStatus(double seconds) {
    const int pictures = said_pictures_.exchange(0), made = said_made_.exchange(0), other = said_other_.exchange(0);
    if (!pictures && !other) return "";
    return fmt::format(
        "Game Vault: smooth motion: {:.0f} game pictures + {:.0f} made a second ({:.0f}/s only for a menu), {:.2f} ms "
        "between pictures, TV {:.2f} Hz, {:.2f} ms of graphics work each, stepped back {} times{}; any speed: {:.0f} game pictures shown as {:.0f} a second, {:.1f} not needed; of {:.0f} refreshes {:.0f} got a new picture",
        pictures / seconds, made / seconds, other / seconds, said_average_ / 1000.0, said_rate_ / 1000.0,
        said_chip_ / 1000.0, said_rests_.load(), said_failed_ ? ", FAILED" : "",
        said_any_pictures_.exchange(0) / seconds, said_any_.exchange(0) / seconds, said_nothing_.exchange(0) / seconds,
        said_refreshes_.exchange(0) / seconds, said_shown_.exchange(0) / seconds);
  }
  static void NoteOther() { ++said_other_; }
  static uint64_t made_total() { return made_total_; }

  // The TV's refresh, from the frame statistics of the swap chain.
  void OnStatistics(const DXGI_FRAME_STATISTICS& s, UINT last_present) {
    waiting_ = int(last_present - s.PresentCount);
    if (seen_refresh_ && s.SyncRefreshCount > seen_refresh_ && s.SyncRefreshCount - seen_refresh_ < 60 &&
        s.PresentCount >= seen_present_) {
      said_refreshes_ += int(s.SyncRefreshCount - seen_refresh_);
      said_shown_ += int(s.PresentCount - seen_present_);
    }
    seen_refresh_ = s.SyncRefreshCount;
    seen_present_ = s.PresentCount;
    if (stats_.SyncQPCTime.QuadPart && s.SyncRefreshCount > stats_.SyncRefreshCount &&
        s.SyncRefreshCount - stats_.SyncRefreshCount < 30) {
      const double p = double(s.SyncQPCTime.QuadPart - stats_.SyncQPCTime.QuadPart) /
                       double(s.SyncRefreshCount - stats_.SyncRefreshCount) / double(gv_display::QpcFrequency());
      if (p > 1.0 / 250 && p < 1.0 / 20) period_ = period_ ? period_ + (p - period_) * 0.1 : p;
    }
    stats_ = s;
  }

  // The next picture is not a continuation of the last (paused, menu open, ...).
  void Reset() {
    have_older_ = false;
    last_time_ = 0;
  }

  // What to show for a new game picture. count 0: the picture itself, right away; or nothing at all when `nothing`
  // (the refreshes up to the next one have their pictures already).
  struct Plan {
    int count = 0;
    bool nothing = false;
    struct {
      ID3D12Resource* made;   // null: the game's picture
      UINT interval;          // refreshes after the one before it; 0: right away, in place of anything still waiting
    } show[3];
  };
  void OnPicture(const D3D12Provider& provider, ID3D12Resource* picture, D3D12_RESOURCE_STATES state, Plan& plan) {
    const int64_t now = gv_display::Qpc();
    const double took = last_time_ ? double(now - last_time_) / double(gv_display::QpcFrequency()) : 0.0;
    last_time_ = now;
    if (took <= 0.0 || took > 0.15) {
      steady_ = 0;
      average_ = 0;
      have_older_ = have_older_ && took > 0.0;
    } else {
      average_ = average_ ? average_ + (took - average_) * 0.12 : took;
      ++steady_;
    }
    const double period = period_ ? period_ : 1.0 / 60.0;
    const double ratio = average_ / period;
    const int whole = int(ratio + 0.5);
    // on: close to a whole number of refreshes for a while; off: clearly not any more
    const double off_by = std::abs(ratio - whole);
    const int64_t second = gv_display::QpcFrequency();
    if (!on_ && steady_ > 24 && whole >= 2 && whole <= 4 && off_by < 0.12 && now >= rest_until_) {
      on_ = true;
      on_since_ = now;
    }
    if (on_ && now - on_since_ > 30 * second) rest_ = 0;
    if (on_ && (steady_ == 0 || whole < 2 || whole > 4 || off_by > 0.3)) {
      on_ = false;
      // The game lost its pace soon after this came on: the made pictures may be what it could not afford. Longer and
      // longer rests (5 s up to 2 minutes), so a game that has no room for them is left alone.
      if (steady_ && now - on_since_ < 10 * second) {
        rest_ = rest_ ? (rest_ * 2 > 120 ? 120 : rest_ * 2) : 5;
        rest_until_ = now + rest_ * second;
        ++said_rests_;
      }
    }
    ++said_pictures_;
    said_average_ = int(average_ * 1e6);
    said_rate_ = period_ ? int(1e3 / period_) : 0;
    if (failed_ || !picture || !Prepare(provider, picture)) return;
    float at[3];
    int made = 0;
    const bool any = !on_ && cvars::gv_smooth_motion_any_speed && have_older_ && PlanAnySpeed(now, took, period, plan, at, made);
    if (!any) next_refresh_ = 0;
    if (on_ && have_older_) {
      // the common case, half (or less) of the refresh rate exactly: one made picture, then the game's own
      const UINT interval = UINT(whole / 2 > 0 ? whole / 2 : 1);
      at[made++] = 1.0f - float(interval) / float(whole > 1 ? whole : 2);
      plan.count = 2;
      plan.show[0] = {out_[0].resource.Get(), 0};
      plan.show[1] = {nullptr, interval};
    }
    if (!on_ && !any && average_ && average_ < period * 1.08) {   // as fast as the TV: nothing to prepare
      have_older_ = false;
      return;
    }
    if (!Record(provider, picture, state, made, at)) {
      plan = {};
      return;
    }
    have_older_ = true;
    said_made_ += made;
    made_total_ += made;
    if (any) said_any_ += plan.count, ++said_any_pictures_;
    if (plan.nothing) ++said_nothing_;
  }

  void Shutdown() { WaitIdle(); }
  ~GvSmoothMotion() { WaitIdle(); }

 private:
  // Any other speed: each refresh of the TV gets the picture of its own moment, a little behind the game. A refresh at V
  // shows the game as it was at V - delay_, between the last two pictures (which came at `now - took` and `now`).
  bool PlanAnySpeed(int64_t now_ticks, double took, double period, Plan& plan, float* at, int& made) {
    const double frequency = double(gv_display::QpcFrequency());
    const double now = double(now_ticks) / frequency, sync = double(stats_.SyncQPCTime.QuadPart) / frequency;
    spread_ += (std::abs(took - average_) - spread_) * 0.1;
    const bool fits = period_ && steady_ > 8 && average_ > period * 1.12 && average_ < period * 3.2 &&
                      took < average_ * 2.5 && now - sync < 0.25 && now > sync;
    if (!fits) return false;
    // Long enough that the refreshes up to the next game picture are always covered; it changes slowly, as a change
    // makes everything move a little faster or slower.
    double want = average_ + 1.5 * spread_ + 0.003;
    if (want < 0.004) want = 0.004;
    if (want > 0.060) want = 0.060;
    delay_ = delay_ && next_refresh_ ? delay_ + (want - delay_) * 0.02 : want;
    const auto time_of = [&](int64_t n) { return sync + double(n - int64_t(stats_.SyncRefreshCount)) * period; };
    int64_t n = int64_t(stats_.SyncRefreshCount) + int64_t(std::floor((now + 0.002 - sync) / period)) + 1;
    const int64_t last = n + 1;           // two may wait while one is on the screen: the display queue holds three
    const bool behind = waiting_ > 2;   // more waits than planned (the chip was late): start over with what is due
    if (next_refresh_ > n && next_refresh_ < n + 4 && !behind) n = next_refresh_;
    for (; plan.count < 3 && n <= last; ++n) {
      double t = (time_of(n) - delay_ - (now - took)) / took;
      if (t > 1.0 + 0.02 && plan.count) break;
      if (t > 1.02) break;
      if (t < 0.0) t = 0.0;
      auto& show = plan.show[plan.count];
      show.interval = plan.count || !behind ? 1 : 0;
      if (t > 0.96) {
        show.made = nullptr;
      } else {
        show.made = out_[made].resource.Get();
        at[made++] = float(t);
      }
      ++plan.count;
    }
    next_refresh_ = n;
    plan.nothing = !plan.count;
    return true;
  }

  template <typename T>
  using ComPtr = Microsoft::WRL::ComPtr<T>;
  static constexpr uint32_t kLevels = 5, kInFlight = 4, kViews = 6;
  static constexpr D3D12_RESOURCE_STATES kRest = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
  enum Shader { kLuma0, kDown, kCoarse, kFine, kSmooth, kCamera, kHud, kWiden, kMid, kShaderCount };
  struct Texture {
    ComPtr<ID3D12Resource> resource;
    DXGI_FORMAT format;
    UINT width, height;
  };
  struct Pass {
    Shader shader;
    Texture* in[5];
    Texture* out;
    float c[8];
  };

  void WaitIdle() {
    if (!fence_ || !event_) return;
    if (fence_->GetCompletedValue() < fence_value_ && SUCCEEDED(fence_->SetEventOnCompletion(fence_value_, event_))) {
      WaitForSingleObject(event_, 2000);
    }
  }

  bool Fail(const char* what) {
    XELOGE("Game Vault: smooth motion is off: {}", what);
    failed_ = said_failed_ = true;
    return false;
  }

  bool Make(ID3D12Device* device, Texture& t, UINT w, UINT h, DXGI_FORMAT format, bool writable,
            D3D12_RESOURCE_STATES state = kRest) {
    D3D12_HEAP_PROPERTIES heap = {};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC desc = {};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = w;
    desc.Height = h;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = format;
    desc.SampleDesc.Count = 1;
    desc.Flags = writable ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;
    t.format = format;
    t.width = w;
    t.height = h;
    t.resource.Reset();
    return SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr,
                                                     IID_PPV_ARGS(&t.resource)));
  }

  bool Prepare(const D3D12Provider& provider, ID3D12Resource* picture) {
    const D3D12_RESOURCE_DESC desc = picture->GetDesc();
    if (width_ == desc.Width && height_ == desc.Height && format_ == desc.Format) return true;
    ID3D12Device* device = provider.GetDevice();
    WaitIdle();
    have_older_ = false;
    width_ = UINT(desc.Width);
    height_ = desc.Height;
    format_ = desc.Format;
    if (width_ < 320 || height_ < 200) return Fail("the picture is too small");
    if (!root_ && !MakePipelines(provider)) return Fail("the shaders were refused");
    bool ok = true;
    const DXGI_FORMAT one = DXGI_FORMAT_R16_FLOAT, four = DXGI_FORMAT_R16G16B16A16_FLOAT;
    UINT lw[kLevels], lh[kLevels];
    for (uint32_t i = 0; i < kLevels; ++i) {
      lw[i] = width_ >> (i + 1);
      lh[i] = height_ >> (i + 1);
      for (auto& l : luma_) ok &= Make(device, l[i], lw[i], lh[i], one, true);
      ok &= Make(device, step_[i], (lw[i] + 3) / 4, (lh[i] + 3) / 4, four, true);
      ok &= Make(device, raw_[i], (lw[i] + 3) / 4, (lh[i] + 3) / 4, four, true);
    }
    for (auto& h : history_) ok &= Make(device, h, width_, height_, format_, false);
    for (auto& h : hud_) ok &= Make(device, h, lw[0], lh[0], one, true);
    ok &= Make(device, wide_, lw[0], lh[0], one, true);
    ok &= Make(device, camera_, 1, 1, four, true);
    for (auto& o : out_) ok &= Make(device, o, width_, height_, format_, true, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    if (!ok) return Fail("no memory");

    // The same passes for each picture; what is older and newer swaps every time.
    for (uint32_t p = 0; p < 2; ++p) {
      auto& list = passes_[p];
      list.clear();
      auto add = [&list](Shader s, Texture* a, Texture* b, Texture* c, Texture* d, Texture* e, Texture* out, UINT w, UINT h,
                         float c0 = 0, float c1 = 0, float c3 = 0) {
        list.push_back({s, {a, b, c, d, e}, out, {float(w), float(h), 1.0f / w, 1.0f / h, c0, c1, 0.0f, c3}});
      };
      Texture *ln = luma_[p], *lo = luma_[p ^ 1];
      add(kLuma0, &history_[p], nullptr, nullptr, nullptr, nullptr, &ln[0], width_, height_);
      for (uint32_t i = 1; i < kLevels; ++i) {
        add(kDown, &ln[i - 1], nullptr, nullptr, nullptr, nullptr, &ln[i], lw[i - 1], lh[i - 1]);
      }
      const uint32_t top = kLevels - 1;
      add(kCoarse, &lo[top], &ln[top], nullptr, &camera_, nullptr, &raw_[top], lw[top], lh[top], float(2 << top), 7);
      add(kSmooth, &raw_[top], nullptr, nullptr, nullptr, nullptr, &step_[top], lw[top], lh[top]);
      add(kCamera, &lo[top], &ln[top], &step_[top], nullptr, nullptr, &camera_, lw[top], lh[top], float(2 << top));
      static const float reach[kLevels] = {1, 2, 3, 3, 0};
      for (int i = int(top) - 1; i >= 0; --i) {
        add(kFine, &lo[i], &ln[i], &step_[i + 1], &camera_, nullptr, &raw_[i], lw[i], lh[i], float(2 << i), reach[i],
            i == 0 ? 1.0f : 0.0f);
        add(kSmooth, &raw_[i], nullptr, nullptr, nullptr, nullptr, &step_[i], lw[i], lh[i]);
        if (i == 3) add(kCamera, &lo[i], &ln[i], &step_[i], nullptr, nullptr, &camera_, lw[i], lh[i], float(2 << i));
      }
      add(kHud, &lo[0], &ln[0], &hud_[p ^ 1], &camera_, nullptr, &hud_[p], lw[0], lh[0]);
      add(kWiden, &hud_[p], nullptr, nullptr, nullptr, nullptr, &wide_, lw[0], lh[0]);
      for (auto& o : out_) add(kMid, &history_[p ^ 1], &history_[p], &step_[0], &camera_, &wide_, &o, width_, height_);
    }
    D3D12_DESCRIPTOR_HEAP_DESC heap_desc = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
                                            UINT(passes_[0].size() * 2 * kViews),
                                            D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    views_.Reset();
    if (FAILED(device->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(&views_)))) return Fail("no view heap");
    D3D12_CPU_DESCRIPTOR_HANDLE at = views_->GetCPUDescriptorHandleForHeapStart();
    const UINT step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    for (auto& list : passes_) {
      for (Pass& pass : list) {
        for (Texture* t : pass.in) {
          D3D12_SHADER_RESOURCE_VIEW_DESC srv = {};
          srv.Format = t ? t->format : DXGI_FORMAT_R16_FLOAT;
          srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
          srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
          srv.Texture2D.MipLevels = 1;
          device->CreateShaderResourceView(t ? t->resource.Get() : nullptr, &srv, at);
          at.ptr += step;
        }
        D3D12_UNORDERED_ACCESS_VIEW_DESC uav = {};
        uav.Format = pass.out->format;
        uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        device->CreateUnorderedAccessView(pass.out->resource.Get(), nullptr, &uav, at);
        at.ptr += step;
      }
    }
    XELOGI("Game Vault: smooth motion ready for {}x{} pictures", width_, height_);
    return true;
  }

  bool MakePipelines(const D3D12Provider& provider) {
    ID3D12Device* device = provider.GetDevice();
    D3D12_DESCRIPTOR_RANGE ranges[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 5, 0, 0, 0},
                                        {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 5}};
    D3D12_ROOT_PARAMETER parameters[2] = {};
    parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    parameters[0].DescriptorTable = {2, ranges};
    parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    parameters[1].Constants = {0, 0, 8};
    D3D12_STATIC_SAMPLER_DESC sampler = {};
    sampler.Filter = D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT;
    sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
    sampler.MaxAnisotropy = 1;
    D3D12_ROOT_SIGNATURE_DESC root_desc = {2, parameters, 1, &sampler, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    root_.Attach(util::CreateRootSignature(provider, root_desc));
    if (!root_) return false;
    using namespace gv_smooth_shaders;
#define GV_CS(n) D3D12_SHADER_BYTECODE{gv_##n, sizeof(gv_##n)}
    const D3D12_SHADER_BYTECODE code[kShaderCount] = {GV_CS(cs_luma0),  GV_CS(cs_down), GV_CS(cs_coarse),
                                                      GV_CS(cs_fine),   GV_CS(cs_smooth), GV_CS(cs_camera),
                                                      GV_CS(cs_hud),    GV_CS(cs_widen), GV_CS(cs_mid)};
#undef GV_CS
    for (int i = 0; i < kShaderCount; ++i) {
      D3D12_COMPUTE_PIPELINE_STATE_DESC desc = {};
      desc.pRootSignature = root_.Get();
      desc.CS = code[i];
      if (FAILED(device->CreateComputePipelineState(&desc, IID_PPV_ARGS(&pipelines_[i])))) return false;
    }
    for (auto& a : allocators_) {
      if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a)))) return false;
    }
    if (FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocators_[0].Get(), nullptr,
                                         IID_PPV_ARGS(&list_))) ||
        FAILED(list_->Close()) || FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence_)))) {
      return false;
    }
    event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    // how long the chip works on it (for the log)
    D3D12_QUERY_HEAP_DESC queries = {D3D12_QUERY_HEAP_TYPE_TIMESTAMP, kInFlight * 2, 0};
    D3D12_HEAP_PROPERTIES heap = {};
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC buffer = {};
    buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer.Width = kInFlight * 2 * sizeof(uint64_t);
    buffer.Height = buffer.DepthOrArraySize = buffer.MipLevels = 1;
    buffer.SampleDesc.Count = 1;
    buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    provider.GetDirectQueue()->GetTimestampFrequency(&chip_frequency_);
    return event_ && SUCCEEDED(device->CreateQueryHeap(&queries, IID_PPV_ARGS(&queries_))) &&
           SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer,
                                                     D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&times_)));
  }

  void Change(ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
    if (from == to) return;
    D3D12_RESOURCE_BARRIER b = {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition = {r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to};
    list_->ResourceBarrier(1, &b);
  }

  bool Record(const D3D12Provider& provider, ID3D12Resource* picture, D3D12_RESOURCE_STATES state, int make, const float* t) {
    const uint64_t turn = fence_value_ + 1;
    const uint32_t slot = uint32_t(turn % kInFlight);
    if (turn > kInFlight && fence_->GetCompletedValue() < turn - kInFlight) {
      if (FAILED(fence_->SetEventOnCompletion(turn - kInFlight, event_))) return false;
      if (WaitForSingleObject(event_, 2000) != WAIT_OBJECT_0) return false;
    }
    if (slot_made_[slot]) {
      uint64_t* got = nullptr;
      const D3D12_RANGE read = {slot * 16, slot * 16 + 16}, none = {0, 0};
      if (chip_frequency_ && SUCCEEDED(times_->Map(0, &read, reinterpret_cast<void**>(&got)))) {
        const double ms = double(got[slot * 2 + 1] - got[slot * 2]) * 1000.0 / double(chip_frequency_);
        if (ms >= 0 && ms < 100) {
          chip_ms_ = chip_ms_ ? chip_ms_ + (ms - chip_ms_) * 0.05 : ms;
          said_chip_ = int(chip_ms_ * 1000);
        }
        times_->Unmap(0, &none);
      }
      slot_made_[slot] = false;
    }
    if (FAILED(allocators_[slot]->Reset()) || FAILED(list_->Reset(allocators_[slot].Get(), nullptr))) {
      return Fail("command list");
    }
    copied_[slot] = picture;   // the presenter lets go of it as soon as the game changes its picture size
    parity_ ^= 1;
    if (make) list_->EndQuery(queries_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * 2);
    Change(picture, state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    Change(history_[parity_].resource.Get(), kRest, D3D12_RESOURCE_STATE_COPY_DEST);
    list_->CopyResource(history_[parity_].resource.Get(), picture);
    Change(history_[parity_].resource.Get(), D3D12_RESOURCE_STATE_COPY_DEST, kRest);
    Change(picture, D3D12_RESOURCE_STATE_COPY_SOURCE, state);
    ID3D12DescriptorHeap* heap = views_.Get();
    list_->SetDescriptorHeaps(1, &heap);
    list_->SetComputeRootSignature(root_.Get());
    const auto& passes = passes_[parity_];
    const UINT step = provider.GetDevice()->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_GPU_DESCRIPTOR_HANDLE at = views_->GetGPUDescriptorHandleForHeapStart();
    at.ptr += UINT64(parity_) * passes.size() * kViews * step;
    const size_t count = make ? passes.size() - 3 + make : kLevels;   // the brightness levels are always kept up to date
    for (size_t i = 0; i < count; ++i, at.ptr += UINT64(kViews) * step) {
      const Pass& pass = passes[i];
      float c[8];
      std::memcpy(c, pass.c, sizeof(c));
      if (pass.shader == kMid) c[6] = t[pass.out - out_];
      const D3D12_RESOURCE_STATES rest = pass.shader == kMid ? D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE : kRest;
      Change(pass.out->resource.Get(), rest, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      list_->SetPipelineState(pipelines_[pass.shader].Get());
      list_->SetComputeRootDescriptorTable(0, at);
      list_->SetComputeRoot32BitConstants(1, 8, c, 0);
      if (pass.shader == kCamera) {
        list_->Dispatch(1, 1, 1);
      } else {
        list_->Dispatch((pass.out->width + 7) / 8, (pass.out->height + 7) / 8, 1);
      }
      Change(pass.out->resource.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, rest);
    }
    if (make) {
      list_->EndQuery(queries_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * 2 + 1);
      list_->ResolveQueryData(queries_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * 2, 2, times_.Get(), slot * 16);
      slot_made_[slot] = true;
    }
    if (FAILED(list_->Close())) return Fail("command list end");
    ID3D12CommandList* run = list_.Get();
    provider.GetDirectQueue()->ExecuteCommandLists(1, &run);
    fence_value_ = turn;
    provider.GetDirectQueue()->Signal(fence_.Get(), turn);
    return true;
  }

  ComPtr<ID3D12RootSignature> root_;
  ComPtr<ID3D12PipelineState> pipelines_[kShaderCount];
  ComPtr<ID3D12DescriptorHeap> views_;
  ComPtr<ID3D12CommandAllocator> allocators_[kInFlight];
  ComPtr<ID3D12GraphicsCommandList> list_;
  ComPtr<ID3D12Resource> copied_[kInFlight];
  ComPtr<ID3D12Fence> fence_;
  ComPtr<ID3D12QueryHeap> queries_;
  ComPtr<ID3D12Resource> times_;
  HANDLE event_ = nullptr;
  uint64_t fence_value_ = 0, chip_frequency_ = 0;
  Texture history_[2], luma_[2][kLevels], step_[kLevels], raw_[kLevels], hud_[2], wide_, camera_, out_[3];
  std::vector<Pass> passes_[2];
  UINT width_ = 0, height_ = 0;
  DXGI_FORMAT format_ = DXGI_FORMAT_UNKNOWN;
  uint32_t parity_ = 0;
  bool have_older_ = false, failed_ = false, on_ = false, slot_made_[kInFlight] = {};
  DXGI_FRAME_STATISTICS stats_ = {};
  double period_ = 0, average_ = 0, chip_ms_ = 0, spread_ = 0.002, delay_ = 0;
  int64_t next_refresh_ = 0;
  int waiting_ = 0;
  UINT seen_refresh_ = 0, seen_present_ = 0;
  int64_t last_time_ = 0, on_since_ = 0, rest_until_ = 0, rest_ = 0;
  int steady_ = 0;
  static inline std::atomic<int> said_pictures_{0}, said_made_{0}, said_other_{0}, said_average_{0}, said_rate_{0},
      said_chip_{0}, said_rests_{0}, said_any_{0}, said_any_pictures_{0}, said_nothing_{0}, said_refreshes_{0}, said_shown_{0};
  static inline std::atomic<bool> said_failed_{false};
  static inline std::atomic<uint64_t> made_total_{0};
};

}  // namespace d3d12
}  // namespace ui
}  // namespace xe

#endif  // XENIA_UI_D3D12_GV_SMOOTH_MOTION_H_
