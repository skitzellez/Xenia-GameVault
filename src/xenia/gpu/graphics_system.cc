/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/gpu/graphics_system.h"

#include "xenia/base/byte_stream.h"
#include "xenia/base/clock.h"
#include "xenia/base/gv_display.h"
#include "xenia/base/logging.h"
#include "xenia/base/math.h"
#include "xenia/base/profiling.h"
#include "xenia/base/threading.h"
#include "xenia/config.h"
#include "xenia/gpu/command_processor.h"
#include "xenia/gpu/gpu_flags.h"
#include "xenia/kernel/XLiveAPI.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/ui/graphics_provider.h"
#include "xenia/ui/presenter.h"
#include "xenia/ui/window.h"
#include "xenia/ui/windowed_app_context.h"

// Edge's kernel (xconfig.cc) reads these; this renderer reports the default.
DEFINE_uint32(internal_display_resolution, 8,
              "Allow games that support different resolutions to render "
              "in a specific resolution.\n"
              "This is not guaranteed to work with all games or improve "
              "performance.\n"
              "   0=640x480\n"
              "   1=640x576\n"
              "   2=720x480\n"
              "   3=720x576\n"
              "   4=800x600\n"
              "   5=848x480\n"
              "   6=1024x768\n"
              "   7=1152x864\n"
              "   8=1280x720 (Default)\n"
              "   9=1280x768\n"
              "   10=1280x960\n"
              "   11=1280x1024\n"
              "   12=1360x768\n"
              "   13=1440x900\n"
              "   14=1680x1050\n"
              "   15=1920x540\n"
              "   16=1920x1080\n"
              "   17=internal_display_resolution_x/y",
              "Console");
DEFINE_bool(gv_vblank_steady, true,
            "Game Vault: the emulated vertical blank runs on a steady clock (a late one doesn't push the next ones "
            "back) and its thread runs before the pipeline builders. It runs the game's own interrupt code; at the "
            "lowest priority, next to builders taking every core, it came up to 100 ms late (Spec Ops - The Line "
            "~20 fps with constant hitches while its shaders were built; 29 fps and smooth with this).",
            "GPU");
DECLARE_bool(gv_vblank_display_lock);
DEFINE_int32(gv_vblank_phase_us, 1500,
             "Game Vault: with gv_vblank_display_lock, how long after a refresh of the TV the emulated one comes.",
             "GPU");
DEFINE_bool(use_50Hz_mode, false, "Enables usage of PAL-50 mode.", "Console");

DEFINE_uint32(custom_internal_display_resolution_x, 0,
              "Custom width. See internal_display_resolution. Range 1-1920.",
              "Video");
DEFINE_uint32(custom_internal_display_resolution_y, 0,
              "Custom height. See internal_display_resolution. Range 1-1080.\n",
              "Video");

DEFINE_bool(
    store_shaders, true,
    "Store shaders persistently and load them when loading games to avoid "
    "runtime spikes and freezes when playing the game not for the first time.",
    "GPU.Debug");

namespace xe {
namespace gpu {

namespace {
constexpr uint32_t kInterruptCallbacksStopped = UINT32_C(0x80000000);

class InterruptCallbackScope {
 public:
  explicit InterruptCallbackScope(std::atomic<uint32_t>& state) : state_(state) {
    auto value = state_.load(std::memory_order_relaxed);
    while (!(value & kInterruptCallbacksStopped)) {
      if (state_.compare_exchange_weak(value, value + 1,
                                      std::memory_order_acquire,
                                      std::memory_order_relaxed)) {
        entered_ = true;
        return;
      }
    }
  }

  InterruptCallbackScope(const InterruptCallbackScope&) = delete;
  InterruptCallbackScope& operator=(const InterruptCallbackScope&) = delete;

  ~InterruptCallbackScope() {
    if (entered_ &&
        state_.fetch_sub(1, std::memory_order_release) ==
            (kInterruptCallbacksStopped | 1)) {
      state_.notify_all();
    }
  }

  explicit operator bool() const { return entered_; }

 private:
  std::atomic<uint32_t>& state_;
  bool entered_ = false;
};
}  // namespace

// Nvidia Optimus/AMD PowerXpress support.
// These exports force the process to trigger the discrete GPU in multi-GPU
// systems.
// https://developer.download.nvidia.com/devzone/devcenter/gamegraphics/files/OptimusRenderingPolicies.pdf
// https://stackoverflow.com/questions/17458803/amd-equivalent-to-nvoptimusenablement
#if XE_PLATFORM_WIN32
extern "C" {
__declspec(dllexport) uint32_t NvOptimusEnablement = 0x00000001;
__declspec(dllexport) uint32_t AmdPowerXpressRequestHighPerformance = 1;
}  // extern "C"
#endif  // XE_PLATFORM_WIN32

GraphicsSystem::GraphicsSystem() : frame_limiter_worker_running_(false) {
  register_file_ = reinterpret_cast<RegisterFile*>(memory::AllocFixed(
      nullptr, sizeof(RegisterFile), memory::AllocationType::kReserveCommit,
      memory::PageAccess::kReadWrite));
}

GraphicsSystem::~GraphicsSystem() = default;

X_STATUS GraphicsSystem::Setup(cpu::Processor* processor,
                               kernel::KernelState* kernel_state,
                               ui::WindowedAppContext* app_context,
                               bool with_presentation) {
  memory_ = processor->memory();
  processor_ = processor;
  kernel_state_ = kernel_state;
  app_context_ = app_context;

  scaled_aspect_x_ = 16;
  scaled_aspect_y_ = 9;

  if (with_presentation && provider_ && !presenter_) {
    // Safe if either the UI thread call or the presenter creation fails.
    if (app_context_) {
      app_context_->CallInUIThreadSynchronous([this]() {
        presenter_ = provider_->CreatePresenter(
            [this](bool is_responsible, bool statically_from_ui_thread) {
              OnHostGpuLossFromAnyThread(is_responsible);
            });
      });
    } else {
      // May be needed for offscreen use, such as capturing the guest output
      // image.
      presenter_ = provider_->CreatePresenter(
          [this](bool is_responsible, bool statically_from_ui_thread) {
            OnHostGpuLossFromAnyThread(is_responsible);
          });
    }
  }

  // Create command processor. This will spin up a thread to process all
  // incoming ringbuffer packets.
  command_processor_ = CreateCommandProcessor();
  if (!command_processor_->Initialize()) {
    XELOGE("Unable to initialize command processor");
    return X_STATUS_UNSUCCESSFUL;
  }

  // Let the processor know we want register access callbacks.
  memory_->AddVirtualMappedRange(
      0x7FC80000, 0xFFFF0000, 0x0000FFFF, this,
      reinterpret_cast<cpu::MMIOReadCallback>(ReadRegisterThunk),
      reinterpret_cast<cpu::MMIOWriteCallback>(WriteRegisterThunk));

  // Frame limiter thread.
  frame_limiter_worker_running_ = true;
  frame_limiter_worker_thread_ =
      kernel::object_ref<kernel::XHostThread>(new kernel::XHostThread(
          kernel_state_, 128 * 1024, 0,
          [this]() {
            uint64_t normalized_framerate_limit =
                std::max<uint64_t>(0, cvars::framerate_limit);

            // If VSYNC is enabled, but frames are not limited,
            // lock framerate at default value of 60
            if (normalized_framerate_limit == 0 && cvars::vsync) {
              normalized_framerate_limit = 60;
            }

            const double vsync_duration_d =
                cvars::vsync
                    ? std::max<double>(5.0,
                                       1000.0 / static_cast<double>(
                                                    normalized_framerate_limit))
                    : 1.0;
            uint64_t last_frame_time = Clock::QueryGuestTickCount();
            bool gv_raised = false;
    // Sleep for 90% of the vblank duration on Windows, spin for 10%
    // Linux uses full sleep duration due to scheduler quantum issues
#if XE_PLATFORM_WIN32
            constexpr double duration_scalar = 0.90;
#endif
#if XE_PLATFORM_LINUX
            constexpr double duration_scalar = 1.0;
#endif

            while (frame_limiter_worker_running_) {
              // If there is no title running then there is no need for guest
              // frame limiter thread.
              if (!kernel_state_->is_title_open()) {
                xe::threading::Sleep(std::chrono::milliseconds(100));
                continue;
              }

              register_file()->values[XE_GPU_REG_D1MODE_V_COUNTER] +=
                  GetResolution().second;

#if XE_PLATFORM_WIN32
              if (cvars::vsync) {
                const uint64_t current_time = Clock::QueryGuestTickCount();
                const uint64_t tick_freq = Clock::guest_tick_frequency();
                const uint64_t time_delta = current_time - last_frame_time;
                const double elapsed_d =
                    static_cast<double>(time_delta) /
                    (static_cast<double>(tick_freq) / 1000.0);
                if (cvars::gv_vblank_steady) {
                  if (!gv_raised) {
                    gv_raised = true;
                    if (auto* self = threading::Thread::GetCurrentThread()) {
                      self->set_priority(threading::ThreadPriority::kHighest);
                    }
                  }
                  double wait_for_ms = vsync_duration_d;
                  if (cvars::gv_vblank_display_lock && normalized_framerate_limit == 60 &&
                      Clock::guest_time_scalar() == 1.0) {
                    // The next one goes to the TV refresh nearest to when it is due, at most 0.3 ms a time.
                    const double tv_period = gv_display::period.load(std::memory_order_relaxed);
                    const int64_t now_qpc = gv_display::Qpc();
                    const double to_ms = 1000.0 / double(gv_display::QpcFrequency());
                    if (tv_period > 0.0 &&
                        double(now_qpc - gv_display::seen.load(std::memory_order_acquire)) * to_ms < 1000.0) {
                      const double due_qpc = double(now_qpc) + (vsync_duration_d - elapsed_d) / to_ms;
                      const double base =
                          double(gv_display::sync_time.load(std::memory_order_relaxed)) +
                          double(cvars::gv_vblank_phase_us) / 1000.0 / to_ms;
                      const double at = (due_qpc - base) / tv_period;
                      const double off_ms = (std::floor(at + 0.5) - at) * tv_period * to_ms;
                      wait_for_ms += std::clamp(off_ms, -0.3, 0.3);
                    }
                  }
                  if (elapsed_d < wait_for_ms) {
                    const double left_ms = wait_for_ms - elapsed_d;
                    if (left_ms > 1.0) {
                      gv_display::WaitUs(int64_t((left_ms - 0.7) * 1000.0));
                    } else {
                      threading::MaybeYield();
                    }
                    continue;
                  }
                  // On the steady clock; after more than two missed ones, start over from now.
                  const uint64_t step = uint64_t(
                      wait_for_ms * static_cast<double>(tick_freq) / 1000.0);
                  last_frame_time = elapsed_d > vsync_duration_d * 3.0
                                        ? current_time
                                        : last_frame_time + step;
                  MarkVblank();
                  continue;
                }
                if (elapsed_d >= vsync_duration_d) {
                  last_frame_time = current_time;

                  MarkVblank();
                  const uint64_t estimated_nanoseconds = static_cast<uint64_t>(
                      (vsync_duration_d * 1000000.0) *
                      duration_scalar);  // 1000 microseconds = 1 ms

                  threading::NanoSleep(estimated_nanoseconds);
                }
              }

              if (!cvars::vsync) {
                MarkVblank();
                if (normalized_framerate_limit > 0) {
                  // framerate_limit is over 0, vsync disabled
                  //  - No VSYNC + limited frames defined by user
                  uint64_t framerate_limited_sleep_time =
                      1000000000 / normalized_framerate_limit;
                  xe::threading::NanoSleep(framerate_limited_sleep_time);
                } else {
                  // framerate_limit is 0, vsync disabled
                  //  - No VSYNC + unlimited frames
                  xe::threading::Sleep(std::chrono::milliseconds(1));
                }
              }
#endif
#if XE_PLATFORM_LINUX
              // Linux: Use simplified timing logic to avoid oversleeping
              MarkVblank();

              if (cvars::vsync || normalized_framerate_limit > 0) {
                uint64_t sleep_duration_ns =
                    static_cast<uint64_t>(vsync_duration_d * 1000000.0);
                if (!cvars::vsync && normalized_framerate_limit > 0) {
                  sleep_duration_ns = 1000000000 / normalized_framerate_limit;
                }
                threading::NanoSleep(sleep_duration_ns);
              } else {
                xe::threading::Sleep(std::chrono::milliseconds(1));
              }
#endif
            }
            return 0;
          },
          kernel_state->GetIdleProcess()));
  // As we run vblank interrupts the debugger must be able to suspend us.
  frame_limiter_worker_thread_->set_can_debugger_suspend(true);
  frame_limiter_worker_thread_->set_name("GPU Frame limiter");
  frame_limiter_worker_thread_->Create();
  frame_limiter_worker_thread_->thread()->set_priority(
      threading::ThreadPriority::kLowest);
  if (cvars::trace_gpu_stream) {
    BeginTracing();
  }

  return X_STATUS_SUCCESS;
}

void GraphicsSystem::Shutdown() {
  ShutdownGuestState();

  if (presenter_) {
    if (app_context_) {
      app_context_->CallInUIThreadSynchronous([this]() { presenter_.reset(); });
    }
    // If there's no app context (thus the presenter is owned by the thread that
    // initialized the GraphicsSystem) or can't be queueing UI thread calls
    // anymore, shutdown anyway.
    presenter_.reset();
  }

  provider_.reset();
}

void GraphicsSystem::StopGuestCallbacks() {
  auto state = interrupt_callbacks_state_.fetch_or(
                   kInterruptCallbacksStopped, std::memory_order_acq_rel) |
               kInterruptCallbacksStopped;
  while (state != kInterruptCallbacksStopped) {
    interrupt_callbacks_state_.wait(state, std::memory_order_acquire);
    state = interrupt_callbacks_state_.load(std::memory_order_acquire);
  }
  interrupt_callback_.store(0, std::memory_order_relaxed);
}

void GraphicsSystem::ShutdownGuestState() {
  if (paused_ && command_processor_) {
    Resume();
  }
  StopGuestCallbacks();
  if (frame_limiter_worker_thread_) {
    frame_limiter_worker_running_ = false;
    frame_limiter_worker_thread_->Wait(0, 0, 0, nullptr);
    frame_limiter_worker_thread_.reset();
  }
  if (command_processor_) {
    EndTracing();
    command_processor_->Shutdown();
    command_processor_.reset();
  }
  memory_ = nullptr;
  processor_ = nullptr;
  kernel_state_ = nullptr;
}

X_STATUS GraphicsSystem::ReinitializeGuestState(
    cpu::Processor* processor, kernel::KernelState* kernel_state) {
  assert_null(command_processor_);
  assert_null(frame_limiter_worker_thread_);
  std::memset(register_file_, 0, sizeof(*register_file_));
  interrupt_callback_.store(0, std::memory_order_relaxed);
  interrupt_callbacks_state_.store(0, std::memory_order_release);
  paused_ = false;
  return GraphicsSystem::Setup(processor, kernel_state, app_context_,
                               presenter_ != nullptr);
}

void GraphicsSystem::OnHostGpuLossFromAnyThread(
    [[maybe_unused]] bool is_responsible) {
  // TODO(Triang3l): Somehow gain exclusive ownership of the Provider (may be
  // used by the command processor, the presenter, and possibly anything else,
  // it's considered free-threaded, except for lifetime management which will be
  // involved in this case) and reset it so a new host GPU API device is
  // created. Then ask the command processor to reset itself in its thread, and
  // ask the UI thread to reset the Presenter (the UI thread manages its
  // lifetime - but if there's no WindowedAppContext, either don't reset it as
  // in this case there's no user who needs uninterrupted gameplay, or somehow
  // protect it with a mutex so any thread can be considered a UI thread and
  // reset).
  if (host_gpu_loss_reported_.test_and_set(std::memory_order_relaxed)) {
    return;
  }

  if (ui::gv_lost_at_start_hook && ui::gv_lost_at_start_hook()) return;

  config::SaveConfig();

  // Game Vault: leave the online sessions before Xenia ends (Xenia Netplay does the same).
  if (kernel_state() && kernel_state()->GetXboxLiveAPI()) {
    kernel_state()->GetXboxLiveAPI()->DeleteAllSessionsByMac();
    kernel_state()->xam_state()->StopPeriodicMaintenance();
  }
  // Game Vault: what to do about it, in plain words.
  xe::FatalError(
      xe::logging::GetFrameNumber() > 0
          ? "The console's graphics stopped, so this game has to close.\n\n"
            "Please start the game again. (Graphics device lost)"
          : "The console did not give this game its graphics.\n\n"
            "Close other games and apps, wait a minute, then start the game "
            "again. (Graphics device lost)");
}

uint32_t GraphicsSystem::ReadRegisterThunk(void* ppc_context,
                                           GraphicsSystem* gs, uint32_t addr) {
  return gs->ReadRegister(addr);
}

void GraphicsSystem::WriteRegisterThunk(void* ppc_context, GraphicsSystem* gs,
                                        uint32_t addr, uint32_t value) {
  gs->WriteRegister(addr, value);
}

uint32_t GraphicsSystem::ReadRegister(uint32_t addr) {
  uint32_t r = (addr & 0xFFFF) / 4;

  switch (r) {
    case 0x0F00:  // RB_EDRAM_TIMING
      return 0x08100748;
    case 0x0F01:  // RB_BC_CONTROL
      return 0x0000200E;
    case 0x1951:  // interrupt status
      return 1;   // vblank
    case 0x1961:  // AVIVO_D1MODE_VIEWPORT_SIZE
                  // Screen res - 1280x720
                  // maximum [width(0x0FFF), height(0x0FFF)]
      return 0x050002D0;
    default:
      if (!register_file()->IsValidRegister(r)) {
        XELOGE("GPU: Read from unknown register ({:04X})", r);
      }
  }

  assert_true(r < RegisterFile::kRegisterCount);
  return register_file()->values[r];
}

void GraphicsSystem::WriteRegister(uint32_t addr, uint32_t value) {
  uint32_t r = (addr & 0xFFFF) / 4;

  switch (r) {
    case 0x01C5:  // CP_RB_WPTR
      command_processor_->UpdateWritePointer(value);
      break;
    case 0x1844:  // AVIVO_D1GRPH_PRIMARY_SURFACE_ADDRESS
      break;
    default:
      XELOGW("Unknown GPU register {:04X} write: {:08X}", r, value);
      break;
  }

  assert_true(r < RegisterFile::kRegisterCount);
  this->register_file()->values[r] = value;
}

void GraphicsSystem::InitializeRingBuffer(uint32_t ptr, uint32_t size_log2) {
  command_processor_->InitializeRingBuffer(ptr, size_log2);
}

void GraphicsSystem::EnableReadPointerWriteBack(uint32_t ptr,
                                                uint32_t block_size_log2) {
  command_processor_->EnableReadPointerWriteBack(ptr, block_size_log2);
}

void GraphicsSystem::SetInterruptCallback(uint32_t callback,
                                          uint32_t user_data) {
  const InterruptCallbackScope registration(interrupt_callbacks_state_);
  if (!registration) {
    return;
  }
  interrupt_callback_.store(uint64_t(callback) | (uint64_t(user_data) << 32),
                             std::memory_order_release);
  XELOGGPU("SetInterruptCallback({:08X}, {:08X})", callback, user_data);
}

void GraphicsSystem::GvHoldGuestCallbacks(bool hold) {
  if (!hold) {
    gv_callbacks_held_.store(false, std::memory_order_release);
    gv_callbacks_held_.notify_all();
    return;
  }
  gv_callbacks_held_.store(true, std::memory_order_seq_cst);
  // One already inside the game's callback finishes first.
  while (interrupt_callbacks_state_.load(std::memory_order_seq_cst) &
         ~kInterruptCallbacksStopped) {
    xe::threading::Sleep(std::chrono::milliseconds(1));
  }
}

void GraphicsSystem::DispatchInterruptCallback(uint32_t source, uint32_t cpu) {
  for (;;) {
    // (Game Vault: held during a state load: wait, then deliver it)
    while (gv_callbacks_held_.load(std::memory_order_acquire)) {
      gv_callbacks_held_.wait(true, std::memory_order_acquire);
    }
    const InterruptCallbackScope dispatch(interrupt_callbacks_state_);
    if (!dispatch) {
      return;
    }
    if (gv_callbacks_held_.load(std::memory_order_seq_cst)) {
      continue;  // held just after the check above: leave the scope, wait
    }
    const auto callback = interrupt_callback_.load(std::memory_order_acquire);
    kernel_state()->EmulateCPInterruptDPC(uint32_t(callback),
                                         uint32_t(callback >> 32), source, cpu);
    return;
  }
}

void GraphicsSystem::MarkVblank() {
  SCOPE_profile_cpu_f("gpu");

  // Increment vblank counter (so the game sees us making progress).
  command_processor_->increment_counter();

  // TODO(benvanik): we shouldn't need to do the dispatch here, but there's
  //     something wrong and the CP will block waiting for code that
  //     needs to be run in the interrupt.
  DispatchInterruptCallback(0, 2);
}

void GraphicsSystem::ClearCaches() {
  command_processor_->CallInThread(
      [&]() { command_processor_->ClearCaches(); });
}

void GraphicsSystem::InitializeShaderStorage(
    const std::filesystem::path& cache_root, uint32_t title_id, bool blocking,
    std::function<void()> completion_callback) {
  if (!cvars::store_shaders) {
    if (completion_callback) {
      completion_callback();
    }
    return;
  }
  if (blocking) {
    if (command_processor_->is_paused()) {
      // Safe to run on any thread while the command processor is paused, no
      // race condition.
      command_processor_->InitializeShaderStorage(
          cache_root, title_id, true, std::move(completion_callback));
    } else {
      xe::threading::Fence fence;
      command_processor_->CallInThread(
          [this, cache_root, title_id, &fence,
           completion_callback = std::move(completion_callback)]() mutable {
            command_processor_->InitializeShaderStorage(
                cache_root, title_id, true, std::move(completion_callback));
            fence.Signal();
          });
      fence.Wait();
    }
  } else {
    command_processor_->CallInThread(
        [this, cache_root, title_id,
         completion_callback = std::move(completion_callback)]() mutable {
          command_processor_->InitializeShaderStorage(
              cache_root, title_id, false, std::move(completion_callback));
        });
  }
}

void GraphicsSystem::RequestFrameTrace() {
  command_processor_->RequestFrameTrace(cvars::trace_gpu_prefix);
}

void GraphicsSystem::BeginTracing() {
  command_processor_->BeginTracing(cvars::trace_gpu_prefix);
}

void GraphicsSystem::EndTracing() { command_processor_->EndTracing(); }

void GraphicsSystem::Pause() {
  paused_ = true;

  command_processor_->Pause();
}

void GraphicsSystem::Resume() {
  paused_ = false;

  command_processor_->Resume();
}

bool GraphicsSystem::Save(ByteStream* stream) {
  const auto callback = interrupt_callback_.load(std::memory_order_acquire);
  stream->Write<uint32_t>(uint32_t(callback));
  stream->Write<uint32_t>(uint32_t(callback >> 32));

  return command_processor_->Save(stream);
}

bool GraphicsSystem::Restore(ByteStream* stream) {
  const auto callback = stream->Read<uint32_t>();
  const auto user_data = stream->Read<uint32_t>();
  SetInterruptCallback(callback, user_data);

  return command_processor_->Restore(stream);
}

void GraphicsSystem::StopFrameLimiter() {
  if (frame_limiter_worker_thread_) {
    frame_limiter_worker_running_ = false;
    frame_limiter_worker_thread_->Wait(0, 0, 0, nullptr);
    frame_limiter_worker_thread_.reset();
  }
}

std::pair<uint16_t, uint16_t> GraphicsSystem::GetInternalDisplayResolution() {
  if (cvars::custom_internal_display_resolution_x != 0 &&
      cvars::custom_internal_display_resolution_y != 0) {
    return {uint16_t(cvars::custom_internal_display_resolution_x),
            uint16_t(cvars::custom_internal_display_resolution_y)};
  }
  return {1280, 720};
}

std::pair<uint32_t, uint32_t> GraphicsSystem::GetResolution() const {
  if (!kernel_state_) {
    return {1280, 720};
  }

  if (cvars::custom_internal_display_resolution_x != 0 &&
      cvars::custom_internal_display_resolution_y != 0) {
    return {cvars::custom_internal_display_resolution_x,
            cvars::custom_internal_display_resolution_y};
  }

  // (Edge's kernel has no xconfig screen-size table: its default, as the
  // kernel's video calls report it)
  const auto resolution = GetInternalDisplayResolution();
  return {resolution.first, resolution.second};
}

}  // namespace gpu
}  // namespace xe
