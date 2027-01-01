// Copyright (c) 2026 Skitzelles - part of Game Vault, https://github.com/skitzellez/xbox-game-vault
// PolyForm Noncommercial License 1.0.0: not for sale, and this notice stays in every copy.
//
// The Xbox app's start-up on Xenia Edge. Edge's own front end is a wxWidgets desktop window, which the Xbox has no
// use for (and can't run): Game Vault picks the game, so this app only sets up the emulator in the app's CoreWindow,
// starts the game Game Vault sent (gamevault-xenia: link, see App.cpp) and starts the next one when Game Vault sends
// another while a game runs. The steps follow Edge's xenia_main.cc: Setup, SetupSubsystems, the presenter on the
// window, LaunchPath; RelaunchTitle for the next game.

#include <array>
#include <cmath>
#include <algorithm>
#include <atomic>
#include <cfloat>
#include <chrono>
#include <ctime>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <future>
#include <fstream>
#include <map>
#include <set>
#include <span>
#include <vector>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "third_party/fmt/include/fmt/format.h"
#include "spartan_tracker.h"
#include "xenia/base/gv_perf.h"
#include "xenia/base/platform.h"
#include "xenia/base/platform_win.h"

#include <psapi.h>
#include <winrt/Windows.System.h>

#include "xenia/apu/nop/nop_audio_system.h"
#include "xenia/apu/xaudio2/xaudio2_audio_system.h"
#include "xenia/base/assert.h"
#include "xenia/base/cvar.h"
#include "xenia/base/filesystem.h"
#include "xenia/base/logging.h"
#include "xenia/base/profiling.h"
#include "xenia/base/threading.h"
#include "xenia/config.h"
#include "xenia/cpu/backend/backend.h"
#include "xenia/cpu/backend/code_cache.h"
#include "xenia/cpu/function.h"
#include "xenia/cpu/processor.h"
#include "xenia/emulator.h"
#include "xenia/gv_savestate.h"
#include "gv_lang.h"
#include "gv_achievements.h"
#include "xenia/kernel/xam/achievement_manager.h"
#include "xenia/memory.h"
#include "xenia/gpu/command_processor.h"
#include "xenia/gpu/shader_storage.h"
#include "xenia/gpu/d3d12/d3d12_graphics_system.h"
#include "xenia/hid/input_system.h"
#include "xenia/hid/portal/virtual_portal.h"
#include "xenia/hid/xinput/xinput_hid.h"
#include "xenia/kernel/guest_scheduler.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/vfs/device.h"
#include "xenia/vfs/devices/host_path_device.h"
#include "xenia/vfs/entry.h"
#include "xenia/vfs/file.h"
#include "xenia/kernel/xam/content_manager.h"
#include "xenia/kernel/xam/xam_module.h"
#include "xenia/kernel/xam/xam_ui.h"
#include "third_party/imgui/imgui.h"
#include "third_party/imgui/imgui_internal.h"
#include "xenia/ui/imgui_dialog.h"
#include "xenia/ui/imgui_drawer.h"
#include "xenia/ui/imgui_host_notification.h"
#include "xenia/ui/immediate_drawer.h"
#include "xenia/ui/presenter.h"
#include "xenia/ui/window.h"
#include "xenia/ui/windowed_app.h"
#include "xenia/ui/windowed_app_context.h"

#include "UWPUtil.h"
#include "WinRTKeyboard.h"
#include "xenia/base/string_util.h"
#include "xenia/kernel/XLiveAPI.h"
#include "xenia/kernel/live_relay.h"
#include "xenia/kernel/xam/friends_manager.h"
#include "xenia/kernel/xam/presence_manager.h"
#include "xenia/kernel/xam/profile_manager.h"
#include "xenia/kernel/xam/ui/disc_swap_ui.h"
#include "xenia/kernel/xam/ui/friends_ui_util.h"
#include "XeniaUWP.h"

#if XE_PLATFORM_WIN32 == 1 || defined(_WIN32)
extern "C" IMAGE_DOS_HEADER __ImageBase;  // this module (also when it is not the .exe)
#endif

DEFINE_string(apu, "any", "Audio system. Use: [any, nop, xaudio2]", "APU");
DEFINE_string(gpu, "any", "Graphics system. Use: [any, d3d12]", "GPU");
DEFINE_string(hid, "any", "Input system. Use: [any, nop, xinput]", "HID");
DEFINE_int32(gv_profile_ms, 0,
             "Game Vault testing: every this many ms, note what each emulated "
             "CPU is running, and log the top spots every 30 s (game "
             "functions, or Xenia's own code as an offset in the exe). 0 = "
             "off.",
             "Logging");

// (the in-game menu's resolution scale; Xenia's own settings)
DECLARE_int32(draw_resolution_scale_x);
DECLARE_int32(draw_resolution_scale_y);
extern std::string gv_requested_home;   // App.cpp: home= in the start link, Game Vault's folder on the games drive
extern uint32_t gv_requested_title;   // App.cpp: titleid= in the start link (Game Vault), 0 = not said
extern bool gv_started_lower;   // App.cpp
extern int gv_requested_fsr_pct;   // App.cpp: fsrs=<percent>, Game Vault's FSR strength
extern bool gv_requested_fsr;   // App.cpp: fsr=1 in the start link (Game Vault's Sharper picture option)
extern int gv_requested_scale;   // App.cpp: scale= in the start link (Game Vault), 0 = none

DEFINE_bool(gv_savestate_test, false,
            "Game Vault testing: save states by file. Put a file "
            "gv_savestate_cmd.txt holding 'save' or 'load' in the app's "
            "LocalState; the answer lands in gv_savestate_result.txt. Off for "
            "players.",
            "General");

DEFINE_bool(gv_save_states_beta, true,
            "Game Vault TEST BUILD: 'Save state (beta)' and 'Load state (beta)' in the in-game menu (View + Menu).",
            "General");

DECLARE_bool(gv_smooth_motion);
DECLARE_bool(gv_louder_voices);
DECLARE_int32(network_mode);
namespace xe::ui::d3d12 {
uint64_t gv_smooth_made_total();
}
DEFINE_bool(gv_direct_pictures, true,
            "Game Vault: the game's pictures go straight to the screen while no menu or counter is showing.",
            "Display");
DEFINE_path(storage_root, "",
            "Root path for persistent internal data storage (config, etc.), or "
            "empty for the app's LocalState folder.",
            "Storage");
DEFINE_path(content_root, "",
            "Root path for guest content storage (saves, etc.), or empty to use "
            "the content folder under the storage root.",
            "Storage");
DEFINE_path(cache_root, "",
            "Root path for files used to speed up the emulator, or empty for "
            "the cache_host folder under the storage root.",
            "Storage");
DEFINE_transient_path(target, "",
                      "Specifies the target .xex or .iso to execute.",
                      "General");

namespace xe {
namespace cpu {
extern std::filesystem::path gv_module_cache_root;   // xex_module.cc
void GvTakeFaultStats(uint64_t out[5]);  // mmio_handler.cc
}  // namespace cpu
}  // namespace xe

namespace xe {
extern std::function<uint64_t()> gv_app_memory_mb;   // emulator.cc: app memory in the teardown lines
namespace gpu {
namespace d3d12 {
void GameVaultTakeSubmitStats(uint64_t out[9]);
void GameVaultTakeGpuTiming(double secs, std::vector<std::string>* lines);
void GameVaultTakeRt16Lines(std::vector<std::string>* lines);
}  // namespace d3d12
}  // namespace gpu
namespace app {

// The frame rate and profile lines also go to gv_live.log in Xenia's own
// LocalState, which Device Portal can read while the game runs (the main log
// is in the shared folder, which only Game Vault can copy out). New each run,
// 2 MB at most.
static void GvLiveLine(const std::string& line) {
  static std::mutex mutex;
  static bool first = true;
  std::lock_guard<std::mutex> lock(mutex);
  const auto path =
      std::filesystem::path(xe::to_path(UWP::GetLocalState())) / "gv_live.log";
  std::error_code ec;
  const bool fresh =
      first || std::filesystem::file_size(path, ec) > (2u << 20);
  first = false;
  std::ofstream(path, fresh ? std::ios::trunc : std::ios::app) << line << '\n';
}
#define GV_LIVE(...)                                      \
  do {                                                    \
    const std::string gv_live = fmt::format(__VA_ARGS__); \
    XELOGI("{}", gv_live);                                \
    GvLiveLine(gv_live);                                  \
  } while (0)

namespace {
// Draw order on the window: the emulator's own UI above the game.
constexpr size_t kZOrderImGui = 0;
constexpr size_t kZOrderHidInput = 1;

// Picks a backend by name, or the first one that comes up (as xenia_main.cc).
template <typename T, typename... Args>
class Factory {
 public:
  template <typename DT>
  void Add(const std::string_view name) {
    creators_.push_back({std::string(name), [](Args... args) -> std::unique_ptr<T> {
                           if (!DT::IsAvailable()) return nullptr;
                           return std::make_unique<DT>(std::forward<Args>(args)...);
                         }});
  }
  void Add(const std::string_view name,
           std::function<std::unique_ptr<T>(Args...)> instantiate) {
    creators_.push_back({std::string(name), std::move(instantiate)});
  }
  std::unique_ptr<T> Create(const std::string_view name, Args... args) {
    for (const auto& c : creators_) {
      if (name == c.name) {
        if (auto instance = c.instantiate(args...)) return instance;
      }
    }
    for (const auto& c : creators_) {
      if (auto instance = c.instantiate(args...)) return instance;
    }
    return nullptr;
  }
  std::vector<std::unique_ptr<T>> CreateAll(const std::string_view name,
                                            Args... args) {
    std::vector<std::unique_ptr<T>> instances;
    for (const auto& c : creators_) {
      if (name == "any" || name == c.name) {
        if (auto instance = c.instantiate(args...)) {
          instances.emplace_back(std::move(instance));
        }
      }
    }
    // A name this app doesn't have (Edge's desktop default hid = "sdl" ended
    // up in the config): all of the ones it has, rather than none.
    if (instances.empty() && name != "nop") {
      for (const auto& c : creators_) {
        if (auto instance = c.instantiate(args...)) {
          instances.emplace_back(std::move(instance));
        }
      }
    }
    return instances;
  }

 private:
  struct Creator {
    std::string name;
    std::function<std::unique_ptr<T>(Args...)> instantiate;
  };
  std::vector<Creator> creators_;
};
}  // namespace

// CPU and GPU load for the frame rate counter and the log, since the last
// Sample(). CPU: the whole app's CPU time over all the cores it can use. GPU:
// how busy the thread that runs the 360's GPU (the command processor) is; near
// 100% it never waits for the game, so the GPU side holds the game back.
// Memory: the app's private bytes.
class LoadMeter {
 public:
  explicit LoadMeter(Emulator* emulator) : emulator_(emulator) {}
  // Each emulated CPU's load (the guest scheduler's dispatch threads), in %,
  // "-" for one not running; from the last Sample().
  std::string PerCpu() const { return per_cpu_; }
  void Sample(double* cpu, double* gpu, double* memory_mb) {
    const uint64_t now = Now();
    FILETIME c, e, k, u;
    uint64_t process = 0, thread = 0;
    if (GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u)) {
      process = Ticks(k) + Ticks(u);
    }
    HANDLE gpu_thread = GpuThread();
    if (gpu_thread && GetThreadTimes(gpu_thread, &c, &e, &k, &u)) {
      thread = Ticks(k) + Ticks(u);
    }
    const double wall = double(now - wall_);
    const unsigned cores = std::max(1u, std::thread::hardware_concurrency());
    *cpu = wall_ && wall > 0
               ? 100.0 * double(process - process_) / (wall * cores) : 0;
    *gpu = wall_ && wall > 0 && thread >= thread_
               ? std::min(100.0, 100.0 * double(thread - thread_) / wall) : 0;
    PROCESS_MEMORY_COUNTERS_EX memory = {sizeof(memory)};
    *memory_mb = K32GetProcessMemoryInfo(
                     GetCurrentProcess(),
                     reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&memory),
                     sizeof(memory))
                     ? memory.PrivateUsage / (1024.0 * 1024.0) : 0;
    SamplePerCpu(double(now - wall_));
    wall_ = now, process_ = process, thread_ = thread;
  }

 private:
  static uint64_t Ticks(const FILETIME& t) {  // 100 ns
    return (uint64_t(t.dwHighDateTime) << 32) | t.dwLowDateTime;
  }
  static uint64_t Now() {
    FILETIME t;
    GetSystemTimeAsFileTime(&t);
    return Ticks(t);
  }
  HANDLE GpuThread() const {
    auto* graphics = emulator_ ? emulator_->graphics_system() : nullptr;
    auto* processor = graphics ? graphics->command_processor() : nullptr;
    auto* worker = processor ? processor->worker_thread() : nullptr;
    auto* thread = worker ? worker->thread() : nullptr;
    return thread ? HANDLE(thread->native_handle()) : nullptr;
  }
  void SamplePerCpu(double wall) {
    auto* kernel = emulator_ ? emulator_->kernel_state() : nullptr;
    auto* scheduler = kernel ? kernel->guest_scheduler() : nullptr;
    per_cpu_.clear();
    for (int i = 0; i < kernel::GuestScheduler::cpu_count(); ++i) {
      auto* thread = scheduler ? scheduler->cpu_host_thread(i) : nullptr;
      FILETIME c, e, k, u;
      uint64_t now = 0;
      bool have = thread && GetThreadTimes(HANDLE(thread->native_handle()),
                                           &c, &e, &k, &u);
      if (have) now = Ticks(k) + Ticks(u);
      if (!per_cpu_.empty()) per_cpu_ += "/";
      if (have && wall_ && wall > 0 && now >= cpu_threads_[i]) {
        per_cpu_ += fmt::format(
            "{:.0f}",
            std::min(100.0, 100.0 * double(now - cpu_threads_[i]) / wall));
      } else {
        per_cpu_ += "-";
      }
      cpu_threads_[i] = now;
    }
  }
  Emulator* emulator_;
  uint64_t wall_ = 0, process_ = 0, thread_ = 0;
  uint64_t cpu_threads_[kernel::GuestScheduler::cpu_count()] = {};
  std::string per_cpu_;
};

// Game Vault testing (gv_profile_ms): where each emulated CPU spends its time.
// The CPU's dispatch thread is stopped for a moment, its instruction pointer
// noted, and it goes on; nothing is allocated while a thread is stopped (it may
// hold the heap's lock). Every 30 s the most frequent spots per CPU go to the
// log: a game function by its address, or Xenia's own code as an offset in
// xeniacanary.exe (looked up in the .pdb on the PC).
class CpuSampler {
 public:
  explicit CpuSampler(Emulator* emulator) : emulator_(emulator) {
    for (auto& samples : samples_) samples.reserve(kMaxSamples);
    HMODULE exe = reinterpret_cast<HMODULE>(&__ImageBase);
    MODULEINFO info = {};
    if (exe && K32GetModuleInformation(GetCurrentProcess(), exe, &info,
                                       sizeof(info))) {
      exe_base_ = uint64_t(info.lpBaseOfDll);
      exe_size_ = info.SizeOfImage;
    } else {
      // The top layer isn't in the system's list of modules.
      const auto* base = reinterpret_cast<const uint8_t*>(&__ImageBase);
      const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
      exe_base_ = uint64_t(base);
      exe_size_ = 64 << 20;
      if (dos->e_magic == IMAGE_DOS_SIGNATURE) {
        exe_size_ = reinterpret_cast<const IMAGE_NT_HEADERS64*>(
                        base + dos->e_lfanew)->OptionalHeader.SizeOfImage;
      }
    }
    XELOGI("Game Vault profile: own code {:X}, {:X} bytes", exe_base_,
           exe_size_);
  }
  void Run(int interval_ms) {
    XELOGI("Game Vault profile: on, every {} ms", interval_ms);
    auto next_report =
        std::chrono::steady_clock::now() + std::chrono::seconds(30);
    for (;;) {
      std::this_thread::sleep_for(std::chrono::milliseconds(interval_ms));
      Sample();
      if (std::chrono::steady_clock::now() >= next_report) {
        Report();
        next_report += std::chrono::seconds(30);
      }
    }
  }

 private:
  static constexpr size_t kMaxSamples = 65536;
  // The 6 emulated CPUs, then the GPU thread (command processor).
  static constexpr int kThreads = kernel::GuestScheduler::cpu_count() + 1;
  struct Spot {
    uint64_t pc;
    uint64_t caller;  // outside Xenia and the game: the first Xenia frame
  };
  bool InExe(uint64_t pc) const {
    return exe_size_ && pc >= exe_base_ && pc < exe_base_ + exe_size_;
  }
  bool InJit(uint64_t pc) const {
    return jit_size_ && pc >= jit_base_ && pc < jit_base_ + jit_size_;
  }
  // While the thread is stopped: its pc and, when that is in Windows or the
  // driver (waiting, mostly), the first return address in Xenia's own code.
  Spot Walk(CONTEXT context) const {
    Spot spot = {context.Rip, 0};
    if (InExe(spot.pc) || InJit(spot.pc)) return spot;
    for (int frame = 0; frame < 32; ++frame) {
      DWORD64 image_base = 0;
      auto* entry = RtlLookupFunctionEntry(context.Rip, &image_base, nullptr);
      if (!entry) {
        // a leaf function: the return address is on top of the stack
        context.Rip = *reinterpret_cast<DWORD64*>(context.Rsp);
        context.Rsp += 8;
      } else {
        void* handler_data;
        DWORD64 establisher;
        RtlVirtualUnwind(UNW_FLAG_NHANDLER, image_base, context.Rip, entry,
                         &context, &handler_data, &establisher, nullptr);
      }
      if (!context.Rip) break;
      if (InExe(context.Rip)) {
        spot.caller = context.Rip;
        break;
      }
      if (InJit(context.Rip)) {
        spot.caller = 1;  // called from the game's code
        break;
      }
    }
    return spot;
  }
  void Sample() {
    auto* kernel = emulator_->kernel_state();
    auto* scheduler = kernel ? kernel->guest_scheduler() : nullptr;
    if (!scheduler || !emulator_->is_title_open()) return;
    if (!jit_size_ && emulator_->processor() &&
        emulator_->processor()->backend()) {
      auto* cache = emulator_->processor()->backend()->code_cache();
      jit_base_ = cache->execute_base_address();
      jit_size_ = cache->total_size();
    }
    auto* gv_presenter = emulator_->graphics_system()
                             ? emulator_->graphics_system()->presenter()
                             : nullptr;
    Moment moment = {
        xe::Clock::QueryHostTickCount(),
        gv_presenter ? gv_presenter->guest_output_refresh_count() : 0,
        {}};
    for (int i = 0; i < kThreads; ++i) {
      xe::threading::Thread* thread = nullptr;
      if (i < kernel::GuestScheduler::cpu_count()) {
        thread = scheduler->cpu_host_thread(i);
      } else if (auto* graphics = emulator_->graphics_system()) {
        auto* processor = graphics->command_processor();
        auto* worker = processor ? processor->worker_thread() : nullptr;
        thread = worker ? worker->thread() : nullptr;
      }
      if (!thread || samples_[i].size() >= kMaxSamples) continue;
      HANDLE handle = HANDLE(thread->native_handle());
      if (SuspendThread(handle) == DWORD(-1)) continue;
      CONTEXT context = {};
      context.ContextFlags = CONTEXT_FULL;
      Spot spot = {0, 0};
      const bool got = GetThreadContext(handle, &context) != 0;
      if (got) spot = Walk(context);
      ResumeThread(handle);
      if (got) {
        samples_[i].push_back(spot);
        moment.sample[i] = uint32_t(samples_[i].size());
      }
    }
    moments_[moment_next_++ % kMoments] = moment;
  }
  // The exported function at or before pc in its module (e.g. ntdll's), with
  // the distance: names the system code the game's code ends up in.
  std::string NearestExport(HMODULE module, uint64_t pc) {
    auto& table = exports_[uint64_t(module)];
    if (table.empty()) {
      const auto* base = reinterpret_cast<const uint8_t*>(module);
      const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
      const auto* nt =
          reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
      const auto& dir =
          nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
      if (dir.VirtualAddress && dir.Size) {
        const auto* exp = reinterpret_cast<const IMAGE_EXPORT_DIRECTORY*>(
            base + dir.VirtualAddress);
        const auto* names =
            reinterpret_cast<const uint32_t*>(base + exp->AddressOfNames);
        const auto* ords =
            reinterpret_cast<const uint16_t*>(base + exp->AddressOfNameOrdinals);
        const auto* funcs =
            reinterpret_cast<const uint32_t*>(base + exp->AddressOfFunctions);
        for (uint32_t n = 0; n < exp->NumberOfNames; ++n) {
          table.emplace_back(funcs[ords[n]],
                             reinterpret_cast<const char*>(base + names[n]));
        }
      }
      std::sort(table.begin(), table.end());
      if (table.empty()) table.emplace_back(0u, std::string("?"));
    }
    const uint32_t rva = uint32_t(pc - uint64_t(module));
    auto it = std::upper_bound(
        table.begin(), table.end(), std::make_pair(rva, std::string("\xff")));
    if (it == table.begin()) return "?";
    --it;
    return fmt::format("{}+{:X}", it->second, rva - it->first);
  }
  std::map<uint64_t, std::vector<std::pair<uint32_t, std::string>>> exports_;
  std::string Xenia(uint64_t pc) const {
    // 16-byte steps: the line in Xenia's code, looked up in the .pdb on the PC
    return fmt::format("xenia +{:08X}", (pc - exe_base_) & ~uint64_t(15));
  }
  // The last moments side by side: a frame's work and waits of each thread.
  // '.' in the system (waiting, mostly), '#' busy, '@' in the game function the
  // CPUs were in most, '|' a new frame.
  void ReportMoments(cpu::backend::CodeCache* code_cache) {
    if (moment_next_ < kMoments) return;
    std::map<uint32_t, uint32_t> functions;
    auto function_of = [&](const Spot& spot) -> uint32_t {
      if (!InJit(spot.pc) || !code_cache) return 0;
      auto* function = code_cache->LookupFunction(spot.pc);
      return function ? function->address() : 0;
    };
    for (int i = 0; i < kThreads - 1; ++i) {
      for (const Spot& spot : samples_[i]) {
        if (uint32_t address = function_of(spot)) ++functions[address];
      }
    }
    uint32_t most = 0, most_count = 0;
    for (auto& [address, n] : functions) {
      if (n > most_count) most = address, most_count = n;
    }
    GV_LIVE("Game Vault profile time: @ = game function {:08X}", most);
    const Moment* last = nullptr;
    std::string line;
    for (size_t n = 0; n < kMoments; ++n) {
      const Moment& moment = moments_[(moment_next_ + n) % kMoments];
      if (last) {
        line += fmt::format(
            " {}{:.1f}:", moment.frame != last->frame ? "|" : "",
            double(moment.ticks - last->ticks) * 1000.0 /
                xe::Clock::QueryHostTickFrequency());
      } else {
        line += " 0:";
      }
      for (int i = 0; i < kThreads; ++i) {
        if (!moment.sample[i] || moment.sample[i] > samples_[i].size()) {
          line += '?';
          continue;
        }
        const Spot& spot = samples_[i][moment.sample[i] - 1];
        line += InJit(spot.pc) ? (function_of(spot) == most ? '@' : '#')
                : InExe(spot.pc) ? '#'
                                 : '.';
      }
      last = &moment;
      if (line.size() > 800) {
        GV_LIVE("Game Vault profile time:{}", line);
        line.clear();
      }
    }
    GV_LIVE("Game Vault profile time:{}", line);
    moment_next_ = 0;
  }
  void Report() {
    auto* backend = emulator_->processor()
                        ? emulator_->processor()->backend()
                        : nullptr;
    auto* code_cache = backend ? backend->code_cache() : nullptr;
    ReportMoments(code_cache);
    for (int i = 0; i < kThreads; ++i) {
      auto& samples = samples_[i];
      if (samples.empty()) continue;
      std::map<std::string, uint32_t> counts;
      for (const Spot& spot : samples) {
        std::string key;
        if (InExe(spot.pc)) {
          key = Xenia(spot.pc);
        } else if (InJit(spot.pc)) {
          if (auto* function =
                  code_cache ? code_cache->LookupFunction(spot.pc) : nullptr) {
            key = fmt::format("game  {:08X} {}", function->address(),
                              function->name());
            hot_[function->address()]++;
          } else {
            key = "game  (helper code)";
          }
        } else if (spot.caller == 1) {
          // Which system function the game's code called (module + offset,
          // 64-byte steps; look it up in the module's symbols on the PC).
          HMODULE module = nullptr;
          if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                     GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                 reinterpret_cast<LPCWSTR>(spot.pc), &module) &&
              module) {
            wchar_t path[MAX_PATH] = {};
            GetModuleFileNameW(module, path, MAX_PATH);
            const wchar_t* name = wcsrchr(path, L'\\');
            key = fmt::format(
                "system {}+{:X} {}, called by the game",
                xe::path_to_utf8(std::filesystem::path(name ? name + 1 : path)),
                (spot.pc - uint64_t(module)) & ~uint64_t(63),
                NearestExport(module, spot.pc));
          } else {
            key = fmt::format("system {:X} (no module), called by the game",
                              spot.pc & ~uint64_t(63));
          }
        } else if (spot.caller) {
          key = "system, called from " + Xenia(spot.caller);
        } else {
          key = "system (idle or unknown)";
        }
        ++counts[key];
      }
      std::vector<std::pair<uint32_t, std::string>> top;
      for (auto& [key, n] : counts) top.emplace_back(n, key);
      std::sort(top.rbegin(), top.rend());
      const std::string who =
          i < kernel::GuestScheduler::cpu_count() ? fmt::format("CPU {}", i)
                                                  : std::string("GPU thread");
      for (size_t j = 0;
           j < top.size() &&
           j < 12;
           ++j) {
        GV_LIVE("Game Vault profile: {} {:5.2f}% {}", who,
               100.0 * top[j].first / samples.size(), top[j].second);
      }
      if (i == kernel::GuestScheduler::cpu_count()) {
        // All of the GPU thread's samples: <offset>[s for in the system,
        // called from there]:<count>
        std::map<std::pair<uint64_t, bool>, uint32_t> all;
        for (const Spot& spot : samples) {
          const bool own = InExe(spot.pc);
          const uint64_t pc = own ? spot.pc : spot.caller;
          ++all[{pc > exe_base_ ? (pc - exe_base_) & ~uint64_t(15) : 0, !own}];
        }
        std::string line;
        for (const auto& [where, n] : all) {
          line += fmt::format(" {:X}{}:{}", where.first,
                              where.second ? "s" : "", n);
          if (line.size() > 800) {
            GV_LIVE("Game Vault profile all:{}", line);
            line.clear();
          }
        }
        GV_LIVE("Game Vault profile all:{} end", line);
      }
      samples.clear();
    }
    // The game's hottest functions, once each: their code (big-endian PowerPC
    // words) for a look on the PC.
    for (auto& [address, n] : hot_) {
      if (n < 3000 || dumped_.count(address)) continue;
      dumped_.insert(address);
      const uint32_t* code =
          emulator_->memory()->TranslateVirtual<const uint32_t*>(address);
      std::string words;
      for (int w = 0; w < 160; ++w) {
        words += fmt::format("{:08X} ", xe::byte_swap(code[w]));
      }
      GV_LIVE("Game Vault profile code {:08X}: {}", address, words);
    }
    hot_.clear();
  }
  Emulator* emulator_;
  std::map<uint32_t, uint32_t> hot_;
  std::set<uint32_t> dumped_;
  std::vector<Spot> samples_[kThreads];
  struct Moment {
    uint64_t ticks;
    uint64_t frame;
    uint32_t sample[kThreads];  // number in samples_, from 1
  };
  static constexpr size_t kMoments = 400;
  Moment moments_[kMoments] = {};
  size_t moment_next_ = 0;
  uint64_t exe_base_ = 0, exe_size_ = 0, jit_base_ = 0, jit_size_ = 0;
};

// Game Vault's "Show frame rate" (fps=1 in the link that sent the game): the
// game's frames per second (frames it sent to the screen, as in xemu's
// counter) with the CPU and GPU load (LoadMeter), measured over half a
// second, small in the top left corner. Drawn
// on the foreground list: no window, so the controller stays with the game.
class FpsOverlay final : public ui::ImGuiDialog {
 public:
  FpsOverlay(ui::ImGuiDrawer* drawer, std::function<ui::Presenter*()> presenter,
             Emulator* emulator)
      : ui::ImGuiDialog(drawer),
        presenter_(std::move(presenter)),
        load_(emulator) {}
  void set_shown(bool shown) { shown_ = shown; }
  bool GvQuiet() override { return !shown_; }

 protected:
  void OnDraw(ImGuiIO& io) override {
    ui::Presenter* presenter = presenter_();
    if (!shown_ || !presenter) {
      return;
    }
    const auto now = std::chrono::steady_clock::now();
    const uint64_t frames = presenter->guest_output_refresh_count();
    const uint64_t made = ui::d3d12::gv_smooth_made_total();   // smooth motion's own pictures
    if (start_ == std::chrono::steady_clock::time_point()) {
      start_ = now, frames_ = frames, made_ = made;
      double cpu, gpu, memory_mb;
      load_.Sample(&cpu, &gpu, &memory_mb);
    } else if (now - start_ >= std::chrono::milliseconds(500)) {
      const double seconds =
          std::chrono::duration<double>(now - start_).count();
      double cpu, gpu, memory_mb;
      load_.Sample(&cpu, &gpu, &memory_mb);
      const double game = double(frames - frames_) / seconds, shown = double(made - made_) / seconds;
      if (shown >= 1.0) {
        snprintf(text_, sizeof(text_), "%.0f FPS  (%s %.0f)  CPU %.0f%%  GPU %.0f%%", game + shown, GvT("Game"), game, cpu, gpu);
      } else {
        snprintf(text_, sizeof(text_), "%.0f FPS  CPU %.0f%%  GPU %.0f%%", game, cpu, gpu);
      }
      start_ = now, frames_ = frames, made_ = made;
    }
    if (!text_[0]) {
      return;
    }
    ImDrawList* list = ImGui::GetForegroundDrawList();
    ImFont* font = ImGui::GetFont();
    const float size = ImGui::GetFontSize() * 1.6f;
    const ImVec2 text = font->CalcTextSizeA(size, FLT_MAX, 0.0f, text_);
    const ImVec2 at(io.DisplaySize.x * 0.02f, io.DisplaySize.y * 0.03f);
    const float pad = size * 0.3f;
    list->AddRectFilled(ImVec2(at.x - pad, at.y - pad * 0.5f),
                        ImVec2(at.x + text.x + pad, at.y + text.y + pad * 0.5f),
                        IM_COL32(0, 0, 0, 150), pad);
    list->AddText(font, size, at, IM_COL32(255, 255, 255, 235), text_);
  }

 private:
  std::function<ui::Presenter*()> presenter_;
  bool shown_ = false;
  std::chrono::steady_clock::time_point start_;
  uint64_t frames_ = 0, made_ = 0;
  LoadMeter load_;
  char text_[96] = {};
};

// Game Vault 1.1.8.488: "Getting Graphics Ready  412 / 1,295" at the top right after a game starts. The Xbox driver
// builds ~6 pipelines a second and keeps none between runs; a draw whose pipeline is not built yet waits (the game
// stutters) or is skipped (MW3: gun, enemies and walls missing, owner 11-24). The counter shows how far the pipelines
// the game really uses (its gvhot list) are, so the player can wait in the menu until they are all there. "Graphics
// Ready" shows for 4 s at the end, then nothing more. Draws only, no input.
class GraphicsReadyOverlay final : public ui::ImGuiDialog {
 public:
  explicit GraphicsReadyOverlay(ui::ImGuiDrawer* drawer) : ui::ImGuiDialog(drawer) {}
  void Restart() { done_ = {}, gone_ = false, started_ = std::chrono::steady_clock::now(); }
  bool GvQuiet() override {
    if (gv_perf::preparing.load(std::memory_order_relaxed)) return false;
    return gone_ || !gv_perf::hot_total.load(std::memory_order_relaxed);
  }

 protected:
  // The whole screen while the game's start waits for its shaders (emulator.cc, gv_prepare_game).
  void DrawPreparing(ImGuiIO& io) {
    gv_perf::prepare_drawn.fetch_add(1, std::memory_order_relaxed);
    if (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceDown, false)) gv_perf::prepare_skip.store(true);
    const uint64_t total = gv_perf::hot_total.load(std::memory_order_relaxed);
    const uint64_t built = std::min(gv_perf::hot_built.load(std::memory_order_relaxed), total);
    ImDrawList* list = ImGui::GetForegroundDrawList();
    ImFont* font = ImGui::GetFont();
    const float w = io.DisplaySize.x, h = io.DisplaySize.y, unit = h / 1080.0f;
    list->AddRectFilled(ImVec2(0, 0), ImVec2(w, h), IM_COL32(8, 11, 18, 255));
    const auto centred = [&](const char* text, float size, float y, ImU32 colour) {
      const ImVec2 t = font->CalcTextSizeA(size, FLT_MAX, 0.0f, text);
      list->AddText(font, size, ImVec2((w - t.x) * 0.5f, y), colour, text);
    };
    centred(GvT("Preparing Game"), 54 * unit, 430 * unit, IM_COL32(255, 255, 255, 245));
    const float bar_w = 720 * unit, bar_h = 10 * unit, x = (w - bar_w) * 0.5f, y = 530 * unit;
    const float part = total ? float(built) / float(total) : 0.0f;
    list->AddRectFilled(ImVec2(x, y), ImVec2(x + bar_w, y + bar_h), IM_COL32(255, 255, 255, 38), bar_h * 0.5f);
    if (part > 0.0f) {
      list->AddRectFilled(ImVec2(x, y), ImVec2(x + std::max(bar_w * part, bar_h), y + bar_h),
                          IM_COL32(60, 140, 255, 255), bar_h * 0.5f);
    }
    centred(GvT("Loading graphics now so the game runs smoothly"), 27 * unit, 566 * unit, IM_COL32(200, 210, 226, 220));
    // the A button and "Skip", bottom right
    const char* skip = GvT("Skip");
    const float size = 30 * unit;
    const ImVec2 t = font->CalcTextSizeA(size, FLT_MAX, 0.0f, skip);
    const float right = w - 96 * unit, middle = h - 84 * unit, r = 21 * unit;
    list->AddText(font, size, ImVec2(right - t.x, middle - t.y * 0.5f), IM_COL32(255, 255, 255, 235), skip);
    const ImVec2 at(right - t.x - 16 * unit - r, middle);
    list->AddCircleFilled(at, r, IM_COL32(16, 124, 16, 255), 32);
    const ImVec2 a = font->CalcTextSizeA(size * 0.9f, FLT_MAX, 0.0f, "A");
    list->AddText(font, size * 0.9f, ImVec2(at.x - a.x * 0.5f, at.y - a.y * 0.5f), IM_COL32(255, 255, 255, 255), "A");
  }

  void OnDraw(ImGuiIO& io) override {
    if (gv_perf::preparing.load(std::memory_order_relaxed)) {
      DrawPreparing(io);
      return;
    }
    if (gone_) {
      return;
    }
    const auto now = std::chrono::steady_clock::now();
    const uint64_t total = gv_perf::hot_total.load(std::memory_order_relaxed);
    const uint64_t built = std::min(gv_perf::hot_built.load(std::memory_order_relaxed), total);
    if (total == 0) {   // the list comes with the pipeline cache a little after the start; none: nothing shown
      if (now - started_ > std::chrono::minutes(3)) gone_ = true;
      return;
    }
    if (built >= total) {
      if (done_ == std::chrono::steady_clock::time_point()) done_ = now;
      if (now - done_ > std::chrono::seconds(4)) {
        gone_ = true;
        return;
      }
    }
    char line1[64], line2[64];
    const bool ready = built >= total;
    snprintf(line1, sizeof(line1), "%s", GvT(ready ? "Graphics Ready" : "Getting Graphics Ready"));
    snprintf(line2, sizeof(line2), "%llu / %llu   \xC2\xB7   %s",
             (unsigned long long)built, (unsigned long long)total, GvT("Wait in the menu for the smoothest game"));
    ImDrawList* list = ImGui::GetForegroundDrawList();
    ImFont* font = ImGui::GetFont();
    const float big = ImGui::GetFontSize() * 1.6f, sub_size = ImGui::GetFontSize() * 1.15f;
    const ImVec2 t1 = font->CalcTextSizeA(big, FLT_MAX, 0.0f, line1);
    const ImVec2 t2 = ready ? ImVec2(0, 0) : font->CalcTextSizeA(sub_size, FLT_MAX, 0.0f, line2);
    const float pad = big * 0.45f, w = std::max(t1.x, t2.x), barh = ready ? 0.0f : sub_size * 0.45f;
    const float h = t1.y + (ready ? 0.0f : t2.y + barh + pad * 0.8f);
    const ImVec2 at(io.DisplaySize.x * 0.98f - w, io.DisplaySize.y * 0.03f);
    list->AddRectFilled(ImVec2(at.x - pad, at.y - pad * 0.6f), ImVec2(at.x + w + pad, at.y + h + pad * 0.6f),
                        IM_COL32(0, 0, 0, 170), pad);
    list->AddText(font, big, at, ready ? IM_COL32(120, 230, 130, 255) : IM_COL32(255, 255, 255, 240), line1);
    if (!ready) {
      const float y = at.y + t1.y + pad * 0.3f;
      list->AddRectFilled(ImVec2(at.x, y), ImVec2(at.x + w, y + barh), IM_COL32(255, 255, 255, 50), barh * 0.5f);
      list->AddRectFilled(ImVec2(at.x, y), ImVec2(at.x + w * float(built) / float(total), y + barh),
                          IM_COL32(110, 200, 255, 230), barh * 0.5f);
      list->AddText(font, sub_size, ImVec2(at.x, y + barh + pad * 0.4f), IM_COL32(210, 220, 235, 230), line2);
    }
  }

 private:
  std::chrono::steady_clock::time_point started_ = std::chrono::steady_clock::now(), done_{};
  bool gone_ = false;
};

// Game Vault: Xbox 360 title updates and DLC from the player's USB drive. Game Vault finds the packages (in "Game
// Vault\xbox 360 add-ons" on the drive), copies the new ones into the shared folder and lists them in "xbox 360
// add-ons.txt" there; each start installs the ones not installed yet, the way Xenia's own "Install content" does, and writes what happened
// to "xbox 360 add-ons done.txt" there ("<size>\t<installed|failed ...>\t<path>" per package) for Game Vault to show.
// A package that failed is tried again only when its size changes (a new copy), so a broken file costs one try.
// A title update just installed replaces the ones before it for the same disc (media ID) with the same or a lower
// version: a player who swaps in another update would otherwise keep every one side by side.
static void RemoveOlderTitleUpdates(Emulator* emulator, const Emulator::ContentInstallEntry& entry,
                                    std::ofstream& trace) {
  using xe::kernel::xam::ContentManager;
  const auto folder = emulator->content_root_for(entry.content_type_) / entry.data_installation_path_;
  std::error_code ec;
  // the game's patch: default.xexp, or one per disc of a multi-disc game
  auto patch_of = [&](const std::filesystem::path& dir, uint32_t& media, uint32_t& version) {
    if (ContentManager::ReadXexExecutionInfo(dir / "default.xexp", media, version)) return true;
    for (const auto& e : std::filesystem::recursive_directory_iterator(dir, ec))
      if (e.path().extension() == ".xexp" && ContentManager::ReadXexExecutionInfo(e.path(), media, version))
        return true;
    return false;
  };
  uint32_t media = 0, version = 0;
  if (!patch_of(folder, media, version)) return;
  const auto type_folder = folder.parent_path();
  const auto headers = type_folder.parent_path() / "Headers" / type_folder.filename();
  std::vector<std::filesystem::path> older;
  for (const auto& e : std::filesystem::directory_iterator(type_folder, ec)) {
    uint32_t m = 0, v = 0;
    if (e.is_directory() && e.path().filename() != folder.filename() && patch_of(e.path(), m, v) && m == media &&
        v <= version)
      older.push_back(e.path());
  }
  for (const auto& p : older) {
    trace << "  older update " << xe::path_to_utf8(p.filename()) << " removed\n";
    XELOGI("Game Vault: older title update {} removed", xe::path_to_utf8(p.filename()));
    std::filesystem::remove_all(p, ec);
    std::filesystem::remove(headers / std::filesystem::path(p.filename()).concat(".header"), ec);
  }
}

// Game Vault: how far the add-on installs are, for the lines on screen while they run (NWOSTAR 11-03: 58 add-ons went
// in again after 1.1.8.228 and every game "started" to a black screen for minutes; the player quit each time).
static std::atomic<int> gv_addons_total{0}, gv_addons_done{0};
static std::atomic<bool> gv_addons_busy{false};
static std::mutex gv_addons_name_lock;
static std::string gv_addons_name;
static std::string gv_addons_title;   // a line of its own instead of "Installing updates and DLC: n of m"

class AddOnProgress final : public ui::ImGuiDialog {
 public:
  explicit AddOnProgress(ui::ImGuiDrawer* drawer) : ui::ImGuiDialog(drawer) {}
  bool GvQuiet() override { return gv_addons_busy && gv_addons_total <= 0; }

 protected:
  void OnDraw(ImGuiIO& io) override {
    if (!gv_addons_busy) {
      Close();  // (deletes this dialog)
      return;
    }
    const int total = gv_addons_total, done = gv_addons_done;
    if (total <= 0) return;   // nothing to install (yet): no lines
    std::string name, title;
    {
      std::lock_guard<std::mutex> lock(gv_addons_name_lock);
      name = gv_addons_name;
      title = gv_addons_title;
    }
    const std::string lines[] = {
        !title.empty() ? title
                       : fmt::format(fmt::runtime(GvT("Installing Xbox 360 updates and DLC: {} of {}")), std::min(done + 1, total), total),
        name,
        GvT("Only this once. The game starts when they are in: please don't close it.")};
    ImDrawList* list = ImGui::GetForegroundDrawList();
    ImFont* font = ImGui::GetFont();
    float y = io.DisplaySize.y * 0.42f;
    for (int i = 0; i < 3; ++i) {
      if (lines[i].empty()) continue;
      const float size = ImGui::GetFontSize() * (i ? 1.3f : 2.0f);
      const ImVec2 text = font->CalcTextSizeA(size, FLT_MAX, 0.0f, lines[i].c_str());
      list->AddText(font, size, ImVec2((io.DisplaySize.x - text.x) * 0.5f, y),
                    IM_COL32(255, 255, 255, i ? 180 : 235), lines[i].c_str());
      y += text.y * 1.5f;
    }
    // the bar: done of total
    const float w = io.DisplaySize.x * 0.4f, x = (io.DisplaySize.x - w) * 0.5f, h = ImGui::GetFontSize() * 0.5f;
    const float part = float(done) / float(total);
    y += h;
    list->AddRectFilled(ImVec2(x, y), ImVec2(x + w, y + h), IM_COL32(255, 255, 255, 50), h * 0.5f);
    list->AddRectFilled(ImVec2(x, y), ImVec2(x + w * part, y + h), IM_COL32(60, 140, 255, 230), h * 0.5f);
  }
};

// the result on file while a package installs; a second stop on the same package keeps it failed for good
static const char kAddOnStopped[] = "failed (Xenia stopped while installing it)";
static const char kAddOnStoppedTwice[] = "failed (Xenia stopped while installing it, twice)";

// Game Vault (Pitfall3D, 11-18): title updates and DLC fill the console's fixed 30 GB fast (one Forza add-on is
// 1.9 GB), while the player's games drive has room. With Game Vault's folder on that drive (home=), they are kept in
// "<home>\xbox 360 content" (same layout as Xenia's content folder: <profile>\<title>\<type>, Headers\<type>); saves
// and profiles stay in the app's own storage. The ones installed on the console before are moved over once, with the
// progress showing. Anything that goes wrong (drive not writable or not answering, no room, a copy failing) keeps
// everything on the console as before, so nothing a game had disappears.
// the games drive answered and can be written (GvUseDrivePackages): add-ons listed by their place on the drive are
// read from there; when it did not, they are reported "unreadable" and Game Vault copies them into the shared folder
static bool gv_drive_ok = false;

static void GvUseDrivePackages(Emulator* emulator) {
  emulator->set_package_root({});
  gv_drive_ok = false;
  if (gv_requested_home.empty()) {
    XELOGI("Game Vault: no games drive in the link, title updates and DLC stay on the console");
    return;
  }
  const auto root = std::filesystem::u8path(gv_requested_home) / "xbox 360 content";
  // can this app write there? A drive's file opened by path can wait on a consent the console never shows: given 10 s
  auto ok = std::make_shared<std::atomic<int>>(0);   // 0 waiting, 1 yes, 2 no
  std::thread([root, ok] {
    std::error_code ec = xe::filesystem::CreateFolder(root);
    const auto probe = root / "xenia-write-test.tmp";
    bool good = false;
    {
      std::ofstream f(probe, std::ios::binary | std::ios::trunc);
      if (f) {
        f << "ok";
        f.flush();
        good = f.good();
      }
    }
    good = good && std::filesystem::exists(probe, ec);
    std::filesystem::remove(probe, ec);
    *ok = good ? 1 : 2;
  }).detach();
  for (int i = 0; i < 100 && *ok == 0; i++) std::this_thread::sleep_for(std::chrono::milliseconds(100));
  if (*ok != 1) {
    XELOGW("Game Vault: the games drive's folder {} {}, title updates and DLC stay on the console",
           xe::path_to_utf8(root), *ok == 0 ? "did not answer" : "cannot be written");
    return;
  }
  gv_drive_ok = true;
  // what is still on the console: <content>\<16 hex>\<8 hex>\{00000002,000B0000} and the Headers of those
  const auto local = emulator->content_root();
  const char* kTypes[] = {"00000002", "000B0000"};
  auto is_hex = [](const std::string& s, size_t n) {
    return s.size() == n && s.find_first_not_of("0123456789ABCDEFabcdef") == std::string::npos;
  };
  // the part of a path under a folder of it (std::filesystem::relative reads the drive root, which an app on the Xbox
  // may not: it gave an empty path on the console)
  auto under = [](const std::filesystem::path& p, const std::filesystem::path& base) {
    const std::wstring a = p.wstring(), b = base.wstring();
    size_t cut = b.size();
    while (cut < a.size() && (a[cut] == L'\\' || a[cut] == L'/')) ++cut;
    return std::filesystem::path(a.size() > b.size() && !_wcsnicmp(a.c_str(), b.c_str(), b.size()) ? a.substr(cut) : L"");
  };
  std::vector<std::filesystem::path> moves;   // relative to the content folder
  uint64_t bytes = 0;
  std::error_code ec;
  for (const auto& profile : std::filesystem::directory_iterator(local, ec)) {
    if (!profile.is_directory(ec) || !is_hex(xe::path_to_utf8(profile.path().filename()), 16)) continue;
    for (const auto& title : std::filesystem::directory_iterator(profile.path(), ec)) {
      if (!title.is_directory(ec) || !is_hex(xe::path_to_utf8(title.path().filename()), 8)) continue;
      for (const char* type : kTypes) {
        for (const auto& dir : {title.path() / type, title.path() / "Headers" / type}) {
          if (!std::filesystem::is_directory(dir, ec)) continue;
          moves.push_back(under(dir, local));
          for (const auto& f : std::filesystem::recursive_directory_iterator(dir, ec))
            if (f.is_regular_file(ec)) bytes += f.file_size(ec);
        }
      }
    }
  }
  if (!moves.empty()) {
    uint64_t drive_free = 0, drive_total = 0;
    std::string space_how;
    const bool space_known = xe::filesystem::DriveSpace(root, drive_free, drive_total, space_how);
    if (!space_known) XELOGW("Game Vault: games drive space unknown ({})", space_how);
    if (!space_known || drive_free < bytes + (256ull << 20)) {
      XELOGW("Game Vault: no room on the games drive for the {} MB of title updates and DLC on the console; they stay there",
             bytes >> 20);
      return;
    }
    XELOGI("Game Vault: moving {} MB of title updates and DLC from the console to {}", bytes >> 20,
           xe::path_to_utf8(root));
    const uint64_t mb = 1 << 20;
    {
      std::lock_guard<std::mutex> lock(gv_addons_name_lock);
      gv_addons_title = GvT("Moving Xbox 360 updates and DLC to your games drive");
    }
    gv_addons_total = int(bytes / mb) + 1;
    gv_addons_done = 0;
    uint64_t copied = 0;
    bool failed = false;
    // copy everything first; the console's copies go only when all of it is on the drive
    for (const auto& rel : moves) {
      const auto from = local / rel;
      for (auto it = std::filesystem::recursive_directory_iterator(from, ec);
           it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
        if (ec) {
          failed = true;
          break;
        }
        const auto part = under(it->path(), from);
        if (rel.empty() || part.empty()) {
          XELOGE("Game Vault: could not work out where {} goes", xe::path_to_utf8(it->path()));
          failed = true;
          break;
        }
        const auto to = root / rel / part;
        if (it->is_directory(ec)) {
          xe::filesystem::CreateFolder(to);
          continue;
        }
        if (const auto made = xe::filesystem::CreateFolder(to.parent_path()))
          XELOGW("Game Vault: folder {} could not be made ({})", xe::path_to_utf8(to.parent_path()), made.message());
        const uint64_t size = it->file_size(ec);
        std::error_code have_ec;
        if (!(std::filesystem::exists(to, have_ec) && std::filesystem::file_size(to, have_ec) == size)) {
          {
            std::lock_guard<std::mutex> lock(gv_addons_name_lock);
            gv_addons_name = fmt::format("{:.1f} of {:.1f} GB", copied / 1073741824.0, bytes / 1073741824.0);
          }
          // read and written in pieces, with the same file calls Xenia installs with: std::filesystem::copy_file
          // (CopyFile2) cannot reach the games drive from the app ("cannot find the path", console 11-18)
          std::error_code cec;
          bool copied_ok = false;
          if (FILE* in = xe::filesystem::OpenFile(it->path(), "rb")) {
            if (FILE* out = xe::filesystem::OpenFile(to, "wb")) {
              std::vector<uint8_t> buf(4 << 20);
              copied_ok = true;
              for (size_t n; (n = fread(buf.data(), 1, buf.size(), in)) > 0;)
                if (fwrite(buf.data(), 1, n, out) != n) {
                  copied_ok = false;
                  break;
                }
              copied_ok = fclose(out) == 0 && copied_ok;
            }
            fclose(in);
          }
          if (!copied_ok || std::filesystem::file_size(to, cec) != size) {
            XELOGE("Game Vault: could not copy {} to the games drive (error {}, {})", xe::path_to_utf8(it->path()),
                   errno, xe::path_to_utf8(to));
            failed = true;
            break;
          }
        }
        copied += size;
        gv_addons_done = int(copied / mb);
      }
      if (failed) break;
    }
    gv_addons_total = 0;
    {
      std::lock_guard<std::mutex> lock(gv_addons_name_lock);
      gv_addons_title.clear();
      gv_addons_name.clear();
    }
    if (failed) {
      XELOGW("Game Vault: moving title updates and DLC failed part-way; they stay on the console");
      return;
    }
    for (const auto& rel : moves) std::filesystem::remove_all(local / rel, ec);
    XELOGI("Game Vault: {} MB of title updates and DLC moved to the games drive, console space freed", bytes >> 20);
  }
  emulator->set_package_root(root);
  XELOGI("Game Vault: title updates and DLC kept in {}", xe::path_to_utf8(root));
}

// ---- Game Vault (player ask 11-18): saves, save states and stored shaders on the games drive too ----
// Same rules as the add-ons: only when the drive answered and can be written (gv_drive_ok), everything is copied and
// checked before the console's copy goes, and anything that fails keeps that kind on the console as before. When
// the drive is missing at a start, Xenia works from the console; the next start with the drive moves what was made
// meanwhile (a save the drive also has is never written over: the console's one goes to "xbox 360 saves set aside").

// One file, with plain reads and writes (std::filesystem::copy_file cannot reach the drive from the app)
static bool GvCopyFileToDrive(const std::filesystem::path& from, const std::filesystem::path& to) {
  std::error_code ec;
  const uint64_t size = std::filesystem::file_size(from, ec);
  if (ec) return false;
  if (xe::filesystem::CreateFolder(to.parent_path())) return false;
  bool ok = false;
  if (FILE* in = xe::filesystem::OpenFile(from, "rb")) {
    if (FILE* out = xe::filesystem::OpenFile(to, "wb")) {
      std::vector<uint8_t> buf(4 << 20);
      ok = true;
      for (size_t n; (n = fread(buf.data(), 1, buf.size(), in)) > 0;)
        if (fwrite(buf.data(), 1, n, out) != n) {
          ok = false;
          break;
        }
      ok = fclose(out) == 0 && ok;
    }
    fclose(in);
  }
  ok = ok && std::filesystem::file_size(to, ec) == size && !ec;
  if (!ok) XELOGE("Game Vault: could not copy {} to {}", xe::path_to_utf8(from), xe::path_to_utf8(to));
  return ok;
}

// A folder's files (and the folders under it), by the part of the path under `from` (lexically: relative() reads the
// folders above, which the app may not). `keep_drive(rel)`: true when the drive's file stays as it is.
static bool GvCopyTreeToDrive(const std::filesystem::path& from, const std::filesystem::path& to,
                              const std::function<bool(const std::filesystem::path&)>& keep_drive = {}) {
  std::error_code ec;
  if (xe::filesystem::CreateFolder(to)) return false;
  for (auto it = std::filesystem::recursive_directory_iterator(from, ec);
       it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
    if (ec) return false;
    const auto rel = it->path().lexically_relative(from);
    if (rel.empty()) return false;
    if (it->is_directory(ec)) {
      if (xe::filesystem::CreateFolder(to / rel)) return false;
      continue;
    }
    if (keep_drive && keep_drive(rel)) continue;
    if (!GvCopyFileToDrive(it->path(), to / rel)) return false;
  }
  return !ec;
}

// Newest change of any file in a folder (or of the file itself), 0 when there is none
static std::filesystem::file_time_type::rep GvNewest(const std::filesystem::path& p) {
  std::error_code ec;
  std::filesystem::file_time_type::rep newest = 0;
  if (std::filesystem::is_regular_file(p, ec))
    return std::filesystem::last_write_time(p, ec).time_since_epoch().count();
  for (auto it = std::filesystem::recursive_directory_iterator(p, ec);
       !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec))
    if (it->is_regular_file(ec)) newest = std::max(newest, it->last_write_time(ec).time_since_epoch().count());
  return newest;
}

// Saved games: <content>\<profile>\<title>\00000001\<save> and its Headers\00000001\<save>.header. Profiles (the
// FFFE07D1 folder and the profile's own files) stay on the console: they are small and Xenia reads them before any
// game, also when the drive is missing.
static bool GvMoveSavesToDrive(Emulator* emulator, const std::filesystem::path& root) {
  const auto local = emulator->content_root();
  auto is_hex = [](const std::string& s, size_t n) {
    return s.size() == n && s.find_first_not_of("0123456789ABCDEFabcdef") == std::string::npos;
  };
  const std::string stamp = [] {
    const auto t = std::time(nullptr);
    std::tm tm{};
    localtime_s(&tm, &t);
    return fmt::format("{:04}-{:02}-{:02} {:02}.{:02}", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour,
                       tm.tm_min);
  }();
  const auto aside = root.parent_path() / "xbox 360 saves set aside" / stamp;
  int moved = 0, same = 0, set_aside = 0;
  bool failed = false;
  std::error_code ec;
  for (const auto& profile : std::filesystem::directory_iterator(local, ec)) {
    if (!profile.is_directory(ec) || !is_hex(xe::path_to_utf8(profile.path().filename()), 16)) continue;
    for (const auto& title : std::filesystem::directory_iterator(profile.path(), ec)) {
      if (!title.is_directory(ec) || !is_hex(xe::path_to_utf8(title.path().filename()), 8)) continue;
      const auto rel_title = std::filesystem::path(profile.path().filename()) / title.path().filename();
      const auto saves = title.path() / "00000001";
      if (!std::filesystem::is_directory(saves, ec)) continue;
      for (const auto& save : std::filesystem::directory_iterator(saves, ec)) {
        const auto name = save.path().filename();
        const auto header_rel = rel_title / "Headers" / "00000001" / std::filesystem::path(name).concat(".header");
        const auto save_rel = rel_title / "00000001" / name;
        const auto drive_save = root / save_rel;
        bool ok;
        if (!std::filesystem::exists(drive_save, ec)) {
          ok = save.is_directory(ec) ? GvCopyTreeToDrive(save.path(), drive_save)
                                     : GvCopyFileToDrive(save.path(), drive_save);
          if (ok && std::filesystem::exists(local / header_rel, ec))
            ok = GvCopyFileToDrive(local / header_rel, root / header_rel);
          if (ok) moved++;
        } else if (GvNewest(save.path()) <= GvNewest(drive_save)) {
          ok = true;   // the drive's one is as new or newer: the console's is an old copy (a backup that came back)
          same++;
        } else {
          // made on the console while the drive was away, and the drive has its own: both kept, the drive's in use
          ok = save.is_directory(ec) ? GvCopyTreeToDrive(save.path(), aside / save_rel)
                                     : GvCopyFileToDrive(save.path(), aside / save_rel);
          if (ok && std::filesystem::exists(local / header_rel, ec))
            ok = GvCopyFileToDrive(local / header_rel, aside / header_rel);
          if (ok) {
            set_aside++;
            XELOGW("Game Vault: save {} of {} is on the console and the games drive; the drive's is used, the "
                   "console's is kept in {}", xe::path_to_utf8(name), xe::path_to_utf8(title.path().filename()),
                   xe::path_to_utf8(aside));
          }
        }
        if (!ok) {
          failed = true;
          continue;   // this one stays on the console; the others still go
        }
        std::filesystem::remove_all(save.path(), ec);
        std::filesystem::remove(local / header_rel, ec);
      }
    }
  }
  if (moved || same || set_aside || failed)
    XELOGI("Game Vault: saves: {} moved to the games drive, {} old console copies removed, {} set aside{}", moved,
           same, set_aside, failed ? "; some could not be moved and stay on the console" : "");
  if (failed) return false;   // a save left on the console would not be seen with the drive's folder in use
  emulator->set_save_root(root);
  XELOGI("Game Vault: Xbox 360 saves kept in {}", xe::path_to_utf8(root));
  return true;
}

// The in-game menu's save states (GvStateFile): "<home>\xenia-states" once the console's are moved there
static std::filesystem::path gv_state_drive_folder;

static void GvMoveStatesToDrive(const std::filesystem::path& home) {
  if (config::gamevault_settings_folder.empty()) return;
  const auto from = config::gamevault_settings_folder.parent_path() / "xenia-states";
  const auto to = home / "xenia-states";
  std::error_code ec;
  if (std::filesystem::is_directory(from, ec)) {
    // the drive's state stays when it is the newer one (it was saved there last)
    if (!GvCopyTreeToDrive(from, to, [&](const std::filesystem::path& rel) {
          std::error_code e;
          return std::filesystem::exists(to / rel, e) && GvNewest(to / rel) >= GvNewest(from / rel);
        })) {
      XELOGW("Game Vault: save states could not all be copied to the games drive; they stay on the console");
      return;
    }
    uint64_t freed = 0;
    for (auto it = std::filesystem::recursive_directory_iterator(from, ec);
         !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec))
      if (it->is_regular_file(ec)) freed += it->file_size(ec);
    std::filesystem::remove_all(from, ec);
    if (freed) XELOGI("Game Vault: {} MB of save states moved to the games drive", freed >> 20);
  } else if (xe::filesystem::CreateFolder(to)) {
    return;
  }
  gv_state_drive_folder = to;
  XELOGI("Game Vault: save states kept in {}", xe::path_to_utf8(to));
}

// Stored shaders and pipelines (<cache_host>\shaders, *.gvhot): "<home>\xenia cache". Storage files only grow, so
// the bigger of two copies is the one with more in it.
static void GvMoveShadersToDrive(Emulator* emulator, const std::filesystem::path& home) {
  const auto cache = emulator->cache_root();
  const auto to = home / "xenia cache";
  std::error_code ec;
  auto keep_bigger = [&](const std::filesystem::path& from_file, const std::filesystem::path& to_file) {
    std::error_code e;
    return std::filesystem::exists(to_file, e) &&
           std::filesystem::file_size(to_file, e) >= std::filesystem::file_size(from_file, e);
  };
  bool ok = !xe::filesystem::CreateFolder(to);
  if (ok && std::filesystem::is_directory(cache / "shaders", ec))
    ok = GvCopyTreeToDrive(cache / "shaders", to / "shaders", [&](const std::filesystem::path& rel) {
      return keep_bigger(cache / "shaders" / rel, to / "shaders" / rel);
    });
  std::vector<std::filesystem::path> hot;
  for (const auto& f : std::filesystem::directory_iterator(cache, ec))
    if (ok && f.is_regular_file(ec) && f.path().extension() == ".gvhot") {
      hot.push_back(f.path());
      if (!keep_bigger(f.path(), to / f.path().filename())) ok = GvCopyFileToDrive(f.path(), to / f.path().filename());
    }
  if (!ok) {
    XELOGW("Game Vault: stored shaders could not all be copied to the games drive; they stay on the console");
    return;
  }
  std::filesystem::remove_all(cache / "shaders", ec);
  for (const auto& f : hot) std::filesystem::remove(f, ec);
  emulator->set_shader_root(to);
  XELOGI("Game Vault: stored shaders kept in {}", xe::path_to_utf8(to));
}

// The drives a game's cache is on, put on |to|'s folders.
static void GvMountGameCache(Emulator* emulator, const std::filesystem::path& to) {
  auto* fs = emulator->file_system();
  for (const auto& [device, name] : {std::pair<const char*, const char*>{"\\SCRATCH", "scratch"},
                                     {"\\CACHE0", "cache0"},
                                     {"\\CACHE1", "cache1"},
                                     {"\\CACHE", "cache"}}) {
    if (!fs->RetireDevice(device)) continue;   // not mounted (mount_cache / mount_scratch off)
    auto moved = std::make_unique<xe::vfs::HostPathDevice>(device, to / name, false);
    if (!moved->Initialize() || !fs->RegisterDevice(std::move(moved)))
      XELOGE("Game Vault: {} could not be mounted on {}", device, xe::path_to_utf8(to));
  }
}

// The games' cache has to stay on the console (1.6 GB on a Series S with a full Dev storage): what no game wrote for two
// weeks goes when less than 10 GB is free. A game remakes its own.
static void GvTrimConsoleGameCache(const std::filesystem::path& root) {
  uint64_t free_bytes = 0, total = 0;
  std::string how;
  if (!xe::filesystem::DriveSpace(root, free_bytes, total, how) || free_bytes >= (10ull << 30)) return;
  const auto oldest = std::filesystem::file_time_type::clock::now() - std::chrono::hours(14 * 24);
  uint64_t freed = 0;
  std::error_code ec;
  for (const char* name : {"cache", "cache0", "cache1", "scratch"}) {
    std::vector<std::pair<std::filesystem::path, uint64_t>> old;
    for (auto it = std::filesystem::recursive_directory_iterator(root / name, ec);
         !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
      std::error_code e;
      if (it->is_regular_file(e) && it->last_write_time(e) < oldest && !e) old.push_back({it->path(), it->file_size(e)});
    }
    for (const auto& [file, size] : old)
      if (std::filesystem::remove(file, ec)) freed += size;
  }
  if (freed) XELOGI("Game Vault: {} MB of games' cache not used for two weeks removed from the console", freed >> 20);
}

// The games' cache partitions and scratch (cache, cache0, cache1, scratch): only scratch data the games remake, so
// the console's are removed, not copied, once the drive's folder is in use (12-06, player Pitfall3D: the 30 GB filled)
static void GvUseDriveGameCache(Emulator* emulator, const std::filesystem::path& home) {
  static bool on_drive = false;   // the drives were moved to the games drive by an earlier game of this run
  const auto to = home / "xenia game cache";
  // A games drive that is nearly full: the game's cache writes fail and the game reports a disc read error (Halo 3
  // on a full Dev storage, 12-27). The console's own space is used then, when it has more.
  constexpr uint64_t kCacheRoom = 3ull << 30;
  uint64_t drive_free = 0, console_free = 0, total = 0;
  std::string how;
  if (xe::filesystem::DriveSpace(home, drive_free, total, how) && drive_free < kCacheRoom &&
      xe::filesystem::DriveSpace(emulator->storage_root(), console_free, total, how) && console_free > drive_free) {
    XELOGW("Game Vault: games drive has {} MB free, the console {} MB: the games' cache stays on the console",
           drive_free >> 20, console_free >> 20);
    if (on_drive) GvMountGameCache(emulator, emulator->storage_root());
    on_drive = false;
    GvTrimConsoleGameCache(emulator->storage_root());
    return;
  }
  if (xe::filesystem::CreateFolder(to)) {
    XELOGW("Game Vault: no game cache folder on the games drive; the games' cache stays on the console");
    return;
  }
  emulator->set_game_cache_root(to);
  // The drives were mounted on the console's folders at start (MountStandardDrives): mount them on the drive's
  // folder now, BEFORE the console's are removed. Before 1.1.8.580 they stayed on the removed folders, so every new
  // file a game made there was refused (player VINI 12-09: Forza Horizon 1 + 2 crashed making their race replay
  // file; same refusal in GTA IV, FIFA, Forza Motorsport 4, Halo 3, SHIFT, WWE logs since 1.1.8.572).
  GvMountGameCache(emulator, to);
  on_drive = true;
  std::error_code ec;
  uint64_t freed = 0;
  for (const char* name : {"cache", "cache0", "cache1", "scratch"}) {
    const auto from = emulator->storage_root() / name;
    if (!std::filesystem::is_directory(from, ec)) continue;
    for (auto it = std::filesystem::recursive_directory_iterator(from, ec);
         !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec))
      if (it->is_regular_file(ec)) freed += it->file_size(ec);
    std::filesystem::remove_all(from, ec);
  }
  XELOGI("Game Vault: games' cache kept in {}{}", xe::path_to_utf8(to),
         freed ? fmt::format(" ({} MB removed from the console)", freed >> 20) : std::string());
}

// What Xenia learned about each game's program (<cache_host>\modules, 6 to 22 MB a program, 494 MB on the test
// console): on Dev storage when Game Vault's folder is there. Not on a USB drive: the files stay mapped into memory while
// a game runs, and a drive that drops out for a moment would end the game.
static void GvMoveModulesToDevStorage(Emulator* emulator, const std::filesystem::path& home) {
  cpu::gv_module_cache_root.clear();
  const std::string drive = xe::path_to_utf8(home).substr(0, 2);
  if (drive != "D:" && drive != "d:") return;
  // D: is a USB drive on a console without Dev storage: only a fixed one counts
  if (GetDriveTypeW(L"D:\\") == DRIVE_REMOVABLE) return;
  const auto from = emulator->cache_root() / "modules", to = home / "xenia cache" / "modules";
  std::error_code ec;
  uint64_t bytes = 0;
  for (auto it = std::filesystem::recursive_directory_iterator(from, ec);
       !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec))
    if (it->is_regular_file(ec)) bytes += it->file_size(ec);
  // Most consoles have 5 GB of Dev storage, which app updates need (the test Series S: 0.3 GB free). Once moved they
  // stay there while there is 1 GB for new ones.
  uint64_t free_bytes = 0, total = 0;
  std::string how;
  const bool moved = !std::filesystem::is_directory(from, ec) && std::filesystem::is_directory(to, ec);
  if (!xe::filesystem::DriveSpace(home, free_bytes, total, how) ||
      free_bytes < (moved ? 1ull << 30 : bytes + (8ull << 30))) {
    XELOGI("Game Vault: module cache stays on the console, Dev storage has {} MB free", free_bytes >> 20);
    return;
  }
  if (std::filesystem::is_directory(from, ec)) {
    // (one already there was used later: it knows more)
    if (!GvCopyTreeToDrive(from, to, [&](const std::filesystem::path& rel) {
          std::error_code e;
          return std::filesystem::exists(to / rel, e);
        })) {
      XELOGW("Game Vault: the module cache could not be copied to Dev storage; it stays on the console");
      return;
    }
    std::filesystem::remove_all(from, ec);
    XELOGI("Game Vault: module cache of {} MB moved to Dev storage", bytes >> 20);
  } else if (xe::filesystem::CreateFolder(to)) {
    return;
  }
  cpu::gv_module_cache_root = to.parent_path();
}

static void GvUseDriveForSavesAndShaders(Emulator* emulator) {
  cpu::gv_module_cache_root.clear();
  emulator->set_save_root({});
  emulator->set_shader_root({});
  emulator->set_game_cache_root({});
  gv_state_drive_folder.clear();
  if (!gv_drive_ok || gv_requested_home.empty()) {
    if (!gv_requested_home.empty())
      XELOGW("Game Vault: games drive not usable now: saves, save states and shaders stay on the console");
    return;
  }
  const auto home = std::filesystem::u8path(gv_requested_home);
  GvMoveSavesToDrive(emulator, home / "xbox 360 content");
  GvMoveStatesToDrive(home);
  GvMoveShadersToDrive(emulator, home);
  GvMoveModulesToDevStorage(emulator, home);
  GvUseDriveGameCache(emulator, home);
}

static void InstallGameVaultAddOns(Emulator* emulator) {
  // what happened, also in Xenia's own LocalState (Device Portal can read that one; the shared folder's log it cannot)
  std::ofstream trace(std::filesystem::path(xe::to_path(UWP::GetLocalState())) / "gv_addons.txt", std::ios::trunc);
  const std::string games = UWP::GetPublisherGames();
  trace << "shared folder: " << games << "\n";
  if (games.empty()) return;
  const auto shared = std::filesystem::path(xe::to_path(games));
  const auto list = shared / "xbox 360 add-ons.txt", done = shared / "xbox 360 add-ons done.txt";
  std::ifstream in(list);
  trace << "list " << (in ? "read" : "not there") << "\n";
  if (!in) return;
  std::map<std::string, std::pair<uint64_t, std::string>> before;   // path -> size, result
  if (std::ifstream d(done); d) {
    std::string line;
    while (std::getline(d, line)) {
      const size_t a = line.find('\t'), b = a == std::string::npos ? a : line.find('\t', a + 1);
      if (b == std::string::npos) continue;
      before[line.substr(b + 1)] = {std::strtoull(line.substr(0, a).c_str(), nullptr, 10), line.substr(a + 1, b - a - 1)};
    }
  }
  // A package Xenia was installing when it stopped (the player closed the black screen, or the console closed
  // Xenia) is tried once more: its result is forgotten now, so Game Vault copies it again for the next start. One
  // that stops Xenia a second time stays failed (a package that brings Xenia down must not do it at every start).
  const auto retry_file = std::filesystem::path(xe::to_path(UWP::GetLocalState())) / "gv_addons_retry.txt";
  std::set<std::string> retried;
  if (std::ifstream r(retry_file); r) {
    for (std::string l; std::getline(r, l);)
      if (!l.empty()) retried.insert(l);
  }
  {
    bool changed = false;
    for (auto it = before.begin(); it != before.end();) {
      if (it->second.second == kAddOnStopped && !retried.count(it->first)) {
        trace << "stopped before, tried again: " << it->first << "\n";
        XELOGI("Game Vault: add-on {} was cut short last time: it is tried once more", it->first);
        retried.insert(it->first);
        it = before.erase(it);
        changed = true;
      } else {
        ++it;
      }
    }
    if (changed) {
      std::ofstream w(retry_file, std::ios::trunc);
      for (const auto& l : retried) w << l << '\n';
    }
  }
  // Up to 1.1.8.122 the header was not read first, so every add-on was unpacked loose into the content folder (a
  // ".header" there gives it away) and still reported "installed". Those files go and those results are forgotten:
  // Game Vault copies the packages again and the next start installs them where games look.
  {
    const auto root = emulator->content_root();
    std::error_code ec;
    if (std::filesystem::exists(root / ".header", ec)) {
      for (const auto& e : std::filesystem::directory_iterator(root, ec)) {
        const std::string name = xe::path_to_utf8(e.path().filename());
        // a profile's content (or the shared 0000000000000000): where packages belong
        if (name.size() == 16 && name.find_first_not_of("0123456789ABCDEFabcdef") == std::string::npos) continue;
        std::filesystem::remove_all(e.path(), ec);
        trace << "loose " << name << " removed\n";
      }
      for (auto it = before.begin(); it != before.end();)
        it = it->second.second == "installed" ? before.erase(it) : std::next(it);
      XELOGI("Game Vault: add-ons: loose files from the old install removed; installed add-ons go in again");
    }
  }
  std::map<std::string, std::pair<uint64_t, std::string>> after;
  // the results so far plus `extra`, written at once: a package that brings Xenia down is on file as failed before
  // it is tried, so the next start skips it instead of going down again
  auto write_done = [&](const std::string* extra, uint64_t extra_size) {
    std::map<std::string, std::pair<uint64_t, std::string>> all = after;
    for (auto& [path, v] : before) all.emplace(path, v);   // packages on a drive not plugged in now keep theirs
    if (extra) all[*extra] = {extra_size, retried.count(*extra) ? kAddOnStoppedTwice : kAddOnStopped};
    std::ofstream out(done, std::ios::trunc);
    for (auto& [path, v] : all) out << v.first << '\t' << v.second << '\t' << path << '\n';
  };
  std::vector<std::string> lines;
  for (std::string l; std::getline(in, l);) lines.push_back(l);
  // Game Vault names the game starting (0.16.1.412+): only that game's add-ons go in now, the others wait for their
  // own game. A package's header says whose it is: its place is <profile>\<title ID>\<type>\<name>. Without a name,
  // or a header that cannot be read, a package goes in as before (and a broken one is reported as failed).
  auto for_other_game = [&](const std::filesystem::path& package) {
    if (!gv_requested_title) return false;
    try {
      Emulator::ContentInstallEntry entry(package);
      if (emulator->ProcessContentPackageHeader(package, entry) != X_STATUS_SUCCESS) return false;
      auto part = entry.data_installation_path_.begin();
      if (part == entry.data_installation_path_.end() || ++part == entry.data_installation_path_.end()) return false;
      const uint32_t title = uint32_t(std::strtoul(xe::path_to_utf8(*part).c_str(), nullptr, 16));
      // a game's title ID starts with its publisher's two letters; anything else (themes, gamer pictures, ID 0) is no
      // one game's: it would wait for good, so it goes in as before
      const char a = char(title >> 24), b = char(title >> 16);
      if (a < 'A' || a > 'Z' || b < 'A' || b > 'Z') return false;
      return title != gv_requested_title;
    } catch (...) {
      return false;
    }
  };
  {
    int pending = 0;
    for (std::string l : lines) {
      while (!l.empty() && (l.back() == '\r' || l.back() == ' ')) l.pop_back();
      const size_t t1 = l.find('\t'), t2 = t1 == std::string::npos ? t1 : l.find('\t', t1 + 1);
      if (t2 == std::string::npos) continue;
      auto was = before.find(l.substr(t1 + 1, t2 - t1 - 1));
      if (l.substr(0, t1) == l.substr(t1 + 1, t2 - t1 - 1) && !gv_drive_ok) continue;   // on a drive that did not answer
      std::error_code ec;
      const auto package = std::filesystem::path(xe::to_path(l.substr(0, t1)));
      if ((was == before.end() || was->second.first != std::strtoull(l.substr(t2 + 1).c_str(), nullptr, 10)) &&
          std::filesystem::exists(package, ec) && !for_other_game(package))
        pending++;
    }
    gv_addons_done = 0;
    gv_addons_total = pending;
    if (pending) XELOGI("Game Vault: add-ons: {} to install before the game starts", pending);
  }
  int installed = 0, failed = 0;
  for (std::string line : lines) {
    while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
    if (line.empty()) continue;
    // "<copy in the shared folder>\t<the file on the USB drive>\t<size>": Xenia cannot open the drive's file by its
    // path, so Game Vault copies it here first; results are kept under the drive's path
    const size_t t1 = line.find('\t'), t2 = t1 == std::string::npos ? t1 : line.find('\t', t1 + 1);
    if (t2 == std::string::npos) continue;
    const std::string copy = line.substr(0, t1), original = line.substr(t1 + 1, t2 - t1 - 1);
    const uint64_t size = std::strtoull(line.substr(t2 + 1).c_str(), nullptr, 10);
    const auto path = std::filesystem::path(xe::to_path(copy));
    // Game Vault 0.16.1.801+ with Xenia 1.1.8.461+: a package on the games drive is listed by its own place there
    // (no copy on the console's 30 GB). That file is the player's: never removed.
    const bool on_drive = copy == original;
    std::error_code ec;
    auto was = before.find(original);
    trace << "line [" << line << "]\n";
    if (was != before.end() && was->second.first == size && was->second.second != "unreadable") {
      trace << "  done before: " << was->second.second << "\n";
      after[original] = was->second;   // installed before, or failed with this very file
      if (!on_drive) std::filesystem::remove(path, ec);
      continue;
    }
    if (on_drive && !gv_drive_ok) {   // the drive did not answer: Game Vault copies it in for the next start
      trace << "  on the drive, which did not answer: unreadable\n";
      after[original] = {size, "unreadable"};
      continue;
    }
    trace << "package " << original << " (copy " << copy << ", " << size << " bytes)\n";
    if (!std::filesystem::exists(path, ec)) {   // Game Vault has not copied it yet
      trace << "  copy not there\n";
      continue;
    }
    if (for_other_game(path)) {
      trace << "  for another game: waits for that game\n";
      continue;
    }
    std::string result;
    write_done(&original, size);
    XELOGI("Game Vault: installing add-on {}", original);
    {
      // the folder it came from, the game's name as the player put it there: in "xbox 360 add-ons", else the one
      // the title ID's folder is in ("E:\\Games\\WWE\\54510866\\00000002\\..." = WWE; it said "E:" before 12-28)
      auto is_id = [](const std::string& s) {
        return s.size() == 8 && s.find_first_not_of("0123456789abcdefABCDEF") == std::string::npos;
      };
      std::vector<std::string> parts(1);
      const size_t at = original.find("xbox 360 add-ons");
      for (char c : at != std::string::npos ? original.substr(std::min(at + 17, original.size())) : original) {
        if (c == '\\' || c == '/') {
          parts.emplace_back();
        } else {
          parts.back() += c;
        }
      }
      std::string name;
      if (at != std::string::npos) {
        if (parts.size() > 1) name = parts[0];
      } else {
        for (size_t i = 1; i + 1 < parts.size() && name.empty(); i++) {
          if (is_id(parts[i])) name = parts[i - 1];
        }
      }
      if (is_id(name) || (!name.empty() && name.back() == ':')) name.clear();   // a code or a drive is no name
      std::lock_guard<std::mutex> lock(gv_addons_name_lock);
      gv_addons_name = name;
    }
    try {
      Emulator::ContentInstallEntry entry(path);
      // where it goes (<profile>\<title ID>\<type>\<name>) comes from its header; without it the package was
      // unpacked loose into the content folder, where no game looks
      X_STATUS status = emulator->ProcessContentPackageHeader(path, entry);
      if (status == X_STATUS_SUCCESS) status = emulator->InstallContentPackage(path, entry);
      if (status == X_STATUS_SUCCESS) {
        result = "installed";
        installed++;
        trace << "  into " << xe::path_to_utf8(entry.data_installation_path_) << "\n";
        if (entry.content_type_ == XContentType::kInstaller) RemoveOlderTitleUpdates(emulator, entry, trace);
      } else {
        result = fmt::format("failed {:08X}{}{}", status, entry.installation_error_message_.empty() ? "" : " ",
                             entry.installation_error_message_);
        failed++;
      }
    } catch (const std::exception& e) {
      result = std::string("failed ") + e.what();
      failed++;
    } catch (...) {
      result = "failed";
      failed++;
    }
    XELOGI("Game Vault: add-on {}: {}", original, result);
    gv_addons_done++;
    trace << "  " << result << "\n";
    after[original] = {size, result};
    if (!on_drive) std::filesystem::remove(path, ec);   // the copy has done its job (the installed content is in Xenia now)
  }
  write_done(nullptr, 0);
  if (installed || failed) XELOGI("Game Vault: add-ons: {} installed, {} failed", installed, failed);
}

// Game Vault 0.16.1.2036+ (rivitril, The Primadonna, GypsyCrusaderV2): DLC and title updates can be switched off per
// game (Game Settings). Game Vault lists the switched-off ones in "xbox 360 add-ons off.txt" in the shared folder,
// "<title ID>\t<dlc|update>" per line. When that game starts, its installed folder of that kind (and its Headers) is
// renamed "<type>.gvoff", where no game looks; switched on again, it gets its name back. Nothing is ever deleted.
static void GvApplyAddOnSwitches(Emulator* emulator) {
  if (!gv_requested_title) return;
  bool off_dlc = false, off_update = false;
  const std::string games = UWP::GetPublisherGames();
  if (!games.empty()) {
    std::ifstream in(std::filesystem::path(xe::to_path(games)) / "xbox 360 add-ons off.txt");
    for (std::string l; in && std::getline(in, l);) {
      while (!l.empty() && (l.back() == '\r' || l.back() == ' ')) l.pop_back();
      const size_t t = l.find('\t');
      if (t == std::string::npos || uint32_t(std::strtoul(l.substr(0, t).c_str(), nullptr, 16)) != gv_requested_title)
        continue;
      if (l.substr(t + 1) == "dlc") off_dlc = true;
      if (l.substr(t + 1) == "update") off_update = true;
    }
  }
  const std::string title = fmt::format("{:08X}", gv_requested_title);
  std::vector<std::filesystem::path> roots = {emulator->content_root()};
  for (auto type : {XContentType::kMarketplaceContent, XContentType::kInstaller})
    if (std::find(roots.begin(), roots.end(), emulator->content_root_for(type)) == roots.end())
      roots.push_back(emulator->content_root_for(type));
  std::error_code ec;
  for (const auto& root : roots) {
    for (const auto& profile : std::filesystem::directory_iterator(root, ec)) {
      if (!profile.is_directory(ec)) continue;
      const auto game = profile.path() / title;
      if (!std::filesystem::is_directory(game, ec)) continue;
      for (const auto& [type, off] : {std::pair<const char*, bool>{"00000002", off_dlc}, {"000B0000", off_update}}) {
        for (const auto& on_path : {game / type, game / "Headers" / type}) {
          auto off_path = on_path;
          off_path += ".gvoff";
          const auto& from = off ? on_path : off_path;
          const auto& to = off ? off_path : on_path;
          if (!std::filesystem::is_directory(from, ec)) continue;
          if (!std::filesystem::exists(to, ec)) {
            std::filesystem::rename(from, to, ec);
          } else {   // both there (an add-on installed while switched off): its packages join the others
            for (const auto& e : std::filesystem::directory_iterator(from, ec)) {
              std::error_code ec2;
              if (!std::filesystem::exists(to / e.path().filename(), ec2))
                std::filesystem::rename(e.path(), to / e.path().filename(), ec2);
            }
            std::filesystem::remove_all(from, ec);
          }
          XELOGI("Game Vault: {} of {:08X} switched {}{}", type[3] == '0' ? "DLC" : "title update", gv_requested_title,
                 off ? "off" : "on", ec ? fmt::format(" (could not: {})", ec.message()) : "");
          ec.clear();
        }
      }
    }
    ec.clear();
  }
}

// Xenia opened without a game (from the Xbox's app list): a line saying where
// games are started, rather than a black screen. Gone once a game runs.
class NoGameMessage final : public ui::ImGuiDialog {
 public:
  NoGameMessage(ui::ImGuiDrawer* drawer, Emulator* emulator)
      : ui::ImGuiDialog(drawer), emulator_(emulator) {}

 protected:
  void OnDraw(ImGuiIO& io) override {
    if (emulator_->is_title_open()) {
      Close();  // (deletes this dialog)
      return;
    }
    const char* lines[] = {GvT("Start an Xbox 360 game from Game Vault."),
                           GvT("Xenia opens with it.")};
    ImDrawList* list = ImGui::GetForegroundDrawList();
    ImFont* font = ImGui::GetFont();
    float y = io.DisplaySize.y * 0.45f;
    for (int i = 0; i < 2; ++i) {
      const float size = ImGui::GetFontSize() * (i ? 1.4f : 2.0f);
      const ImVec2 text = font->CalcTextSizeA(size, FLT_MAX, 0.0f, lines[i]);
      list->AddText(font, size,
                    ImVec2((io.DisplaySize.x - text.x) * 0.5f, y),
                    IM_COL32(255, 255, 255, i ? 180 : 235), lines[i]);
      y += text.y * 1.5f;
    }
  }

 private:
  Emulator* emulator_;
};

// Save states (beta): one line over the game for a few seconds ("State saved"). Set from any thread; drawn by a
// dialog that lives as long as the app and shows nothing in between.
static std::mutex gv_state_note_lock;
static std::string gv_state_note;
static std::chrono::steady_clock::time_point gv_state_note_until;
static void GvStateNote(const std::string& text, int seconds = 4) {
  std::lock_guard<std::mutex> lock(gv_state_note_lock);
  gv_state_note = GvT(text);
  gv_state_note_until = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
}

class StateNote final : public ui::ImGuiDialog {
 public:
  explicit StateNote(ui::ImGuiDrawer* drawer) : ui::ImGuiDialog(drawer) {}
  bool GvQuiet() override {
    std::lock_guard<std::mutex> lock(gv_state_note_lock);
    return gv_state_note.empty() || std::chrono::steady_clock::now() >= gv_state_note_until;
  }

 protected:
  void OnDraw(ImGuiIO& io) override {
    std::string text;
    {
      std::lock_guard<std::mutex> lock(gv_state_note_lock);
      if (gv_state_note.empty() || std::chrono::steady_clock::now() >= gv_state_note_until) return;
      text = gv_state_note;
    }
    ImDrawList* list = ImGui::GetForegroundDrawList();
    ImFont* font = ImGui::GetFont();
    const float size = ImGui::GetFontSize() * 2.6f;
    const ImVec2 box = font->CalcTextSizeA(size, FLT_MAX, 0.0f, text.c_str());
    const float pad = size * 0.6f;
    const ImVec2 at((io.DisplaySize.x - box.x) * 0.5f, io.DisplaySize.y * 0.08f);
    list->AddRectFilled(ImVec2(at.x - pad, at.y - pad * 0.6f), ImVec2(at.x + box.x + pad, at.y + box.y + pad * 0.6f),
                        IM_COL32(12, 18, 32, 235), size * 0.4f);
    list->AddText(font, size, at, IM_COL32(255, 255, 255, 245), text.c_str());
  }
};

// Where a game's state file lives: Game Vault's shared games folder (beside xenia-config), so an update of Xenia
// keeps it; Xenia's own LocalState when that folder is not known.
static std::filesystem::path GvStateFile(uint32_t title_id) {
  std::filesystem::path folder;
  if (!gv_state_drive_folder.empty()) {
    folder = gv_state_drive_folder;   // on the games drive (GvMoveStatesToDrive)
  } else if (!config::gamevault_settings_folder.empty()) {
    folder = config::gamevault_settings_folder.parent_path() / "xenia-states";
  } else {
    folder = std::filesystem::path(xe::to_path(UWP::GetLocalState())) / "savestate";
  }
  return folder / fmt::format("{:08X}.gvstate", title_id);
}

// A load that broke off half-way leaves the game held and unfit to go on: the player is told, then it is back to
// Game Vault (and Xenia closes by itself if that does not happen).
static std::function<void()> gv_state_leave;
static void GvStateGiveUp() {
  XELOGE("Game Vault: load state: the game can't go on after a broken load: back to Game Vault");
  xe::FlushLog();
  GvStateNote("The saved state is damaged. Closing the game...", 30);
  std::this_thread::sleep_for(std::chrono::seconds(4));
  if (gv_state_leave) gv_state_leave();
  std::this_thread::sleep_for(std::chrono::seconds(8));
  std::quick_exit(5);
}

// Saves or loads the running game's state, with the line for the player. Not on the window's thread.
static bool GvStateAction(Emulator* emulator, bool save, const char* from) {
  if (!emulator || !emulator->is_title_open()) return false;
  // One at a time: a second save or load asked for while one is going is dropped.
  static std::mutex busy;
  std::unique_lock<std::mutex> one(busy, std::try_to_lock);
  if (!one.owns_lock()) {
    XELOGW("Game Vault: {}: {} state asked for while another save or load is going: dropped", from,
           save ? "save" : "load");
    return false;
  }
  const auto state_file = GvStateFile(emulator->title_id());
  std::string message;
  if (save) GvStateNote("Saving state...", 20);
  const bool ok = save ? GvSaveState(emulator, state_file, &message) : GvLoadState(emulator, state_file, &message);
  XELOGI("Game Vault: {}: {} state -> {} ({}), file {}", from, save ? "save" : "load", ok ? "ok" : "FAILED", message,
         std::string(xe::path_to_utf8(state_file)));
  std::string note = message;
  if (!ok && !save && message.rfind("No saved state", 0) != 0 && message.rfind("Load refused: this state is from", 0) != 0) {
    note = "Can't load in this game yet";
  } else if (!ok && !save && message.rfind("Load refused: this state is from", 0) == 0) {
    note = "This state is from another version of Xenia";
  } else if (!ok && save && message.rfind("Save failed: not enough", 0) == 0) {
    note = "Not enough free storage for a state";
  } else if (!ok && save) {
    note = "Can't save right now";
  }
  GvStateNote(note);
  const bool broken = !ok && !save && message.rfind("Load failed part-way", 0) == 0;
  std::ofstream(std::filesystem::path(xe::to_path(UWP::GetLocalState())) / "gv_savestate_result.txt", std::ios::trunc)
      << (save ? "save" : "load") << (ok ? " ok: " : " FAILED: ") << message << std::endl;
  if (broken) GvStateGiveUp();
  return ok;
}

// View + Menu during a game: the game stops and a menu comes up over it. The
// controller then only moves through the menu; B goes back a page or resumes.
static int GvDrawingScale();

// Game Vault: the Xbox app's Skylanders portal (always the virtual one here).
static hid::VirtualPortal* GvPortal(Emulator* emulator) {
  auto* input = emulator ? emulator->input_system() : nullptr;
  return input ? static_cast<hid::VirtualPortal*>(input->GetPortal()) : nullptr;
}

// The characters "Make a New Figure" offers: Assets\skylanders-figures.txt, lines of "<id> TAB <variant hex> TAB
// <name>", shown sorted by name.
struct GvFigureEntry {
  uint16_t id;
  uint16_t variant;
  std::string name;
};
static const std::vector<GvFigureEntry>& GvFigureList() {
  static const std::vector<GvFigureEntry> list = []() {
    std::vector<GvFigureEntry> out;
    std::ifstream file(xe::to_path(UWP::GetInstallFolder()) / "Assets" / "skylanders-figures.txt");
    std::string line;
    while (std::getline(file, line)) {
      if (line.empty() || line[0] == '#') continue;
      const size_t a = line.find('\t');
      const size_t b = a == std::string::npos ? a : line.find('\t', a + 1);
      if (b == std::string::npos) continue;
      GvFigureEntry e;
      e.id = uint16_t(std::strtoul(line.substr(0, a).c_str(), nullptr, 10));
      e.variant = uint16_t(std::strtoul(line.substr(a + 1, b - a - 1).c_str(), nullptr, 16));
      e.name = line.substr(b + 1);
      while (!e.name.empty() && (e.name.back() == '\r' || e.name.back() == ' ')) e.name.pop_back();
      out.push_back(std::move(e));
    }
    std::sort(out.begin(), out.end(), [](const auto& x, const auto& y) { return x.name < y.name; });
    XELOGI("Game Vault portal: {} figures in the new-figure list", out.size());
    return out;
  }();
  return list;
}

// The figures "Make a New Figure" offers for a Disney Infinity game: Assets\infinity-figures.txt, lines of
// "<number> TAB <series> TAB <name>".
struct GvInfinityEntry {
  uint32_t id;
  int series;
  std::string name;
};
static const std::vector<GvInfinityEntry>& GvInfinityList() {
  static const std::vector<GvInfinityEntry> list = []() {
    std::vector<GvInfinityEntry> out;
    std::ifstream file(xe::to_path(UWP::GetInstallFolder()) / "Assets" / "infinity-figures.txt");
    std::string line;
    while (std::getline(file, line)) {
      if (line.empty() || line[0] == '#') continue;
      const size_t a = line.find('\t');
      const size_t b = a == std::string::npos ? a : line.find('\t', a + 1);
      if (b == std::string::npos) continue;
      GvInfinityEntry e;
      e.id = uint32_t(std::strtoul(line.substr(0, a).c_str(), nullptr, 10));
      e.series = std::atoi(line.substr(a + 1, b - a - 1).c_str());
      e.name = line.substr(b + 1);
      while (!e.name.empty() && (e.name.back() == '\r' || e.name.back() == ' ')) e.name.pop_back();
      out.push_back(std::move(e));
    }
    std::sort(out.begin(), out.end(), [](const auto& x, const auto& y) { return x.name < y.name; });
    XELOGI("Game Vault portal: {} Infinity figures in the new-figure list", out.size());
    return out;
  }();
  return list;
}

struct GameMenuActions {
  std::function<void()> fps_changed;    // the counter was turned on or off
  std::function<void(bool)> set_smooth;   // smooth motion, for every game
  std::function<void(bool)> set_voices;   // louder voices, for every game
  std::function<void()> restart;        // the game starts again
  std::function<void()> leave;          // back to Game Vault
  std::function<void()> clear_shaders;  // stored shaders go, then restart
  std::function<void(int, bool)> set_scale;   // resolution scale; true: the game starts again now
  std::function<void(bool)> save_state;       // test only: true saves the state, false loads it
};

// A part of the game ended itself. The rest may go on (a lost sound thread, say), so the player decides.
class GameStoppedBox final : public ui::ImGuiDialog {
 public:
  GameStoppedBox(ui::ImGuiDrawer* drawer, std::function<void()> restart, std::function<void()> leave)
      : ui::ImGuiDialog(drawer), restart_(std::move(restart)), leave_(std::move(leave)) {
    shown_ = true;
  }
  ~GameStoppedBox() override { shown_ = false; }
  static bool shown() { return shown_; }

 protected:
  void OnDraw(ImGuiIO& io) override {
    if (!opened_) {
      ImGui::OpenPopup("##GvGameStopped");
      opened_ = true;
    }
    const ui::GvBoxStyle box;
    box.Place(760.0f);
    if (!ImGui::BeginPopupModal("##GvGameStopped", nullptr,
                                ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar)) {
      Close();
      return;
    }
    box.Heading(GvT("The Game Has Stopped"));
    ImGui::TextWrapped("%s", GvT("The game ran into a problem. Starting it again often helps."));
    ImGui::Spacing();
    std::function<void()> action;
    bool done = false;
    if (box.Button(GvT("Restart Game"))) {
      action = restart_;
      done = true;
    }
    ImGui::SetItemDefaultFocus();
    if (box.Button(GvT("Back to Game Vault"))) {
      action = leave_;
      done = true;
    }
    if (box.Button(GvT("Try to Keep Playing"))) done = true;
    if (done) {
      ImGui::CloseCurrentPopup();
      Close();
    }
    ImGui::EndPopup();
    if (action) action();
  }

 private:
  static inline std::atomic<bool> shown_{false};
  bool opened_ = false;
  std::function<void()> restart_, leave_;
};

class GameMenu final : public ui::ImGuiDialog {
 public:
  GameMenu(ui::ImGuiDrawer* drawer, Emulator* emulator,
           GameMenuActions actions, GameMenu** open_menu)
      : ui::ImGuiDialog(drawer),
        emulator_(emulator),
        actions_(std::move(actions)),
        open_menu_(open_menu) {
    *open_menu_ = this;
    if (auto* input = emulator_->input_system()) {
      input->AddUIInputBlocker();
    }
    auto* scheduler = emulator_->kernel_state()
                          ? emulator_->kernel_state()->guest_scheduler()
                          : nullptr;
    if (WithOthers()) {
      // Playing with other people: a paused game stops answering them, and they lose the match.
      keeps_running_ = true;
    } else if (scheduler && kernel::GuestScheduler::enabled()) {
      // Only the game's threads are held: with them stopped no new sound or
      // drawing comes, so both go quiet by themselves. (Xenia's own sound
      // pause waits for its worker to notice, which a worker running late,
      // as in GTA IV, never does: the menu froze the app.)
      scheduler_ = scheduler;
      scheduler_->SetPaused(true);
    } else {
      emulator_->Pause();
    }
    XELOGI("Game Vault: in-game menu open, game {}", keeps_running_ ? "goes on (others are in the match)" : "paused");
    achievements_ = GvAchievementsList(emulator_);
  }

  // The game asked for its friends or players screen: straight to our page, and B goes back to the game.
  void ShowForGame(kernel::xam::GvPage page, std::function<void()> closed) {
    from_game_ = true;
    closed_ = std::move(closed);
    if (!keeps_running_) {   // as on the console: the game goes on behind it (friends can come into the lobby)
      keeps_running_ = true;
      if (scheduler_) {
        scheduler_->SetPaused(false);
      } else {
        emulator_->Resume();
      }
    }
    Show(page == kernel::xam::GvPage::kPlayers && OnlineReady() ? Page::kPlayersHere : Page::kOnline);
  }

  // Straight to the Achievements page (test hook gv_ach_test.txt "menu").
  void ShowAchievements() {
    list_page_ = 0;
    // The pictures, once per game: kept between menus. Like Xenia's own list (GameAchievementsUI) they are never
    // freed while drawing may still use them, only let go of when another game runs.
    auto& achievement_icons_ = AchievementIcons();
    static uint32_t icons_title = 0;
    if (icons_title != achievements_.title_id) {
      for (auto& entry : achievement_icons_) entry.second.release();
      achievement_icons_.clear();
      icons_title = achievements_.title_id;
    }
    if (achievement_icons_.empty() && !achievements_.items.empty()) {
      std::vector<std::vector<uint8_t>> pngs;
      ui::IconsData data;
      pngs.reserve(achievements_.items.size());
      for (const auto& a : achievements_.items) {
        if (!a.image_id || data.count(a.image_id)) continue;
        pngs.push_back(GvAchievementIcon(emulator_, a.image_id));
        if (!pngs.back().empty()) data.insert({a.image_id, std::span<const uint8_t>(pngs.back())});
      }
      achievement_icons_ = imgui_drawer()->LoadIcons(data);
      XELOGI("Game Vault: in-game menu: achievements {} of {}, {} picture(s)", achievements_.unlocked,
             achievements_.items.size(), achievement_icons_.size());
    }
    Show(Page::kAchievements);
  }
  ~GameMenu() override {
    OpenTyping(false);
    if (keeps_running_) {
    } else if (scheduler_) {
      scheduler_->SetPaused(false);
    } else {
      emulator_->Resume();
    }
    if (auto* input = emulator_->input_system()) {
      input->RemoveUIInputBlocker();
    }
    *open_menu_ = nullptr;
    XELOGI("Game Vault: in-game menu closed");
    if (closed_) {
      closed_();
    }
    if (after_close_) {
      after_close_();
    }
  }

 protected:
  enum class Page { kMain, kStates, kStateReplace, kPicture, kScale, kScaleApply, kControllers, kPortal, kPortalPlace, kPortalCreate,
                    kBase, kBasePlace, kBaseKind, kBaseCreate, kAchievements, kGamertag,
                    kOnline, kOnlineApply, kFriends, kFriend, kPlayersHere, kAddFriend,
                    kAccounts, kAccountApply };

  void OnDraw(ImGuiIO& io) override {
    ++frames_;
    const float scale = io.DisplaySize.y / 1080.0f;
    ImGui::SetNextWindowPos(
        ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f),
        ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2((page_ == Page::kAchievements ? 900.0f : 560.0f) * scale, 0.0f),
                             ImGuiCond_Always);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 14.0f * scale);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,
                        ImVec2(28.0f * scale, 24.0f * scale));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 10.0f * scale);
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing,
                        ImVec2(10.0f * scale, 10.0f * scale));
    ImGui::PushStyleColor(ImGuiCol_WindowBg, IM_COL32(12, 18, 32, 245));
    ImGui::PushStyleColor(ImGuiCol_Button, IM_COL32(32, 44, 70, 255));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, IM_COL32(40, 110, 220, 255));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, IM_COL32(60, 140, 255, 255));
    ImGui::PushStyleColor(ImGuiCol_NavCursor, IM_COL32(120, 180, 255, 255));
    ImGui::PushStyleColor(ImGuiCol_Border, IM_COL32(60, 82, 126, 255));
    ImGui::Begin("##gamevault_menu", nullptr,
                 ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                     ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoCollapse |
                     ImGuiWindowFlags_NoSavedSettings |
                     ImGuiWindowFlags_AlwaysAutoResize);
    // ImGui hides the highlight until a direction is pressed, and A does nothing without it.
    if (frames_ <= page_frame_ + 3) {
      xe::ui::GvShowHighlight();
    }
    button_ = ImVec2(-FLT_MIN, 58.0f * scale);
    if (hold_guard_ && frames_ > page_frame_ + 2 && !AcceptKeyDown()) {
      hold_guard_ = false;
    }
    // While waiting the held keys belong to the menu itself, so no button or text box takes them (buttons stay
    // focusable, unlike disabled ones).
    if (hold_guard_) {
      const ImGuiID owner = ImGui::GetID("##gv_hold_guard");
      for (ImGuiKey key : {ImGuiKey_GamepadFaceDown, ImGuiKey_Enter, ImGuiKey_KeypadEnter, ImGuiKey_Space}) {
        ImGui::SetKeyOwner(key, owner, ImGuiInputFlags_LockThisFrame);
      }
    }
    switch (page_) {
      case Page::kMain:
        DrawMain(scale);
        break;
      case Page::kStates:
        DrawStates(scale);
        break;
      case Page::kStateReplace:
        DrawStateReplace(scale);
        break;
      case Page::kPicture:
        DrawPicture(scale);
        break;
      case Page::kScale:
        DrawScale(scale);
        break;
      case Page::kScaleApply:
        DrawScaleApply(scale);
        break;
      case Page::kControllers:
        DrawControllers(scale);
        break;
      case Page::kPortal:
        DrawPortal(scale);
        break;
      case Page::kPortalPlace:
        DrawPortalPlace(scale);
        break;
      case Page::kPortalCreate:
        DrawPortalCreate(scale);
        break;
      case Page::kBase:
        DrawBase(scale);
        break;
      case Page::kBasePlace:
        DrawBasePlace(scale);
        break;
      case Page::kBaseKind:
        DrawBaseKind(scale);
        break;
      case Page::kBaseCreate:
        DrawBaseCreate(scale);
        break;
      case Page::kAchievements:
        DrawAchievements(scale);
        break;
      case Page::kGamertag:
        DrawGamertag(scale);
        break;
      case Page::kOnline:
        DrawOnline(scale);
        break;
      case Page::kOnlineApply:
        DrawOnlineApply(scale);
        break;
      case Page::kFriends:
        DrawFriends(scale);
        break;
      case Page::kFriend:
        DrawFriend(scale);
        break;
      case Page::kPlayersHere:
        DrawPlayersHere(scale);
        break;
      case Page::kAddFriend:
        DrawAddFriend(scale);
        break;
      case Page::kAccounts:
        DrawAccounts(scale);
        break;
      case Page::kAccountApply:
        DrawAccountApply(scale);
        break;
    }
    ImGui::End();
    ImGui::PopStyleColor(6);
    ImGui::PopStyleVar(4);
    // B: back a page, or resume (the View button that opened the menu is
    // still down for a moment, so the first frames don't count)
    if (!done_ && frames_ > 10 &&
        ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight)) {
      if (page_ == Page::kMain || (from_game_ && page_ == Page::kOnline)) {
        done_ = true;
      } else if (page_ == Page::kStateReplace) {
        Show(Page::kStates);
      } else if (page_ == Page::kScale || page_ == Page::kScaleApply) {
        Show(Page::kPicture);
      } else if (page_ == Page::kPortalPlace || page_ == Page::kPortalCreate) {
        Show(Page::kPortal);
      } else if (page_ == Page::kBasePlace || page_ == Page::kBaseKind) {
        Show(Page::kBase);
      } else if (page_ == Page::kBaseCreate) {
        Show(Page::kBaseKind);
      } else if (page_ == Page::kFriend) {
        Show(Page::kFriends);
      } else if (page_ == Page::kAccountApply) {
        Show(Page::kAccounts);
      } else if (page_ == Page::kGamertag || page_ == Page::kOnlineApply || page_ == Page::kFriends ||
                 page_ == Page::kAccounts || page_ == Page::kPlayersHere || page_ == Page::kAddFriend) {
        OpenTyping(false);
        Show(Page::kOnline);
      } else {
        OpenTyping(false);
        Show(Page::kMain);
      }
    }
    if (done_) {
      Close();
    }
  }

 private:
  void Show(Page page) {
    page_ = page;
    page_frame_ = frames_ + 1;
    hold_guard_ = true;
  }
  // Game Vault: the A (or Enter) that picked a page item is still down when the next page shows; held a moment
  // longer it pressed the new page's first button too (Gamertag: Save, then the main page's Resume, back in the
  // game; owner 2026-12-16 "you have to press it very softly"). A page takes A only after A is let go.
  static bool AcceptKeyDown() {
    return ImGui::IsKeyDown(ImGuiKey_GamepadFaceDown) || ImGui::IsKeyDown(ImGuiKey_Enter) ||
           ImGui::IsKeyDown(ImGuiKey_KeypadEnter) || ImGui::IsKeyDown(ImGuiKey_Space);
  }
  void Title(const char* text, float scale) {
    ImGui::SetWindowFontScale(1.6f * xe::ui::kGvTextScale);
    ImGui::TextUnformatted(GvT(text));
    ImGui::SetWindowFontScale(1.2f * xe::ui::kGvTextScale);
    ImGui::Spacing();
    if (frames_ == page_frame_) {
      ImGui::SetKeyboardFocusHere();
    }
  }
  void Hint(const char* text, float scale) {
    ImGui::SetWindowFontScale(0.95f * xe::ui::kGvTextScale);
    ImGui::PushTextWrapPos(0.0f);  // long lines (German, French) go on the next line
    ImGui::TextDisabled("%s", GvT(text));
    ImGui::PopTextWrapPos();
  }
  // Closes the menu (the game goes on) and then runs |action|.
  void CloseThen(std::function<void()> action) {
    after_close_ = std::move(action);
    done_ = true;
  }

  // In a match over Xbox Live or System Link, and not alone in it.
  bool WithOthers() const {
    auto* user = GvPlayerOne();
    if (!user) return false;
    for (const auto& session : user->GetOwnedSessions()) {
      if (!session->IsCreated() || !(session->IsXboxLiveSession() || session->IsSystemlinkSession())) continue;
      if (session->GetMembersCount() > 1) return true;
    }
    return false;
  }

  // Game Vault: player 1's profile (signed in), whose gamertag the Gamertag page changes.
  kernel::xam::UserProfile* GvPlayerOne() const {
    auto* ks = emulator_->kernel_state();
    if (!ks || !ks->xam_state() || !ks->xam_state()->profile_manager()) return nullptr;
    return ks->xam_state()->profile_manager()->GetProfile(uint8_t(0));
  }
  // The Xbox keyboard, and typed letters going to the menu (not the game), while the Gamertag box is up.
  void OpenTyping(bool open) {
    if (open == typing_) return;
    typing_ = open;
    UWP::SetUIOpen(open);
    if (open) {
      UWP::ShowKeyboard();
    } else {
      UWP::HideKeyboard();
    }
  }

  // B on the Xbox keyboard closes it: this brings it back, with the cursor in the text again.
  void KeyboardButton() {
    if (ImGui::Button(GvT("Keyboard"), button_)) {
      page_frame_ = frames_;  // the text gets the focus on the next picture
      UWP::ShowKeyboard();
    }
  }

  // Game Vault: the player's name in games and online (System Link lobbies showed "hh", the name typed once
  // when the profile was made, with no way to change it). Saved in the profile's Account file, like a real 360.
  void DrawGamertag(float scale) {
    Title("Gamertag", scale);
    ImGui::PushItemWidth(-FLT_MIN);
    if (frames_ == page_frame_ + 1) {
      ImGui::SetKeyboardFocusHere();
    }
    const bool entered = ImGui::InputText("##gv_gamertag_text", gamertag_buf_.data(), 16,
                                          ImGuiInputTextFlags_EnterReturnsTrue);
    ImGui::PopItemWidth();
    ImGui::Spacing();
    if (ImGui::Button(GvT("Save"), button_) || entered) {
      std::string name(gamertag_buf_.data());
      while (!name.empty() && name.back() == ' ') name.pop_back();
      while (!name.empty() && name.front() == ' ') name.erase(name.begin());
      auto* profiles = emulator_->kernel_state()->xam_state()->profile_manager();
      kernel::xam::UserProfile* user = GvPlayerOne();
      const kernel::xam::X_XAMACCOUNTINFO* old = user ? profiles->GetAccount(user->xuid()) : nullptr;
      if (!kernel::xam::ProfileManager::IsGamertagValid(name)) {
        gamertag_message_ = GvT("Use 1 to 15 letters, numbers or spaces, starting with a letter");
      } else if (!old) {
        gamertag_message_ = GvT("No profile is signed in");
      } else {
        kernel::xam::X_XAMACCOUNTINFO changed = *old;
        std::fill(std::begin(changed.gamertag), std::end(changed.gamertag), char16_t(0));
        xe::string_util::copy_and_swap_truncating(changed.gamertag, xe::to_utf16(name),
                                                  xe::countof(changed.gamertag));
        if (profiles->UpdateAccount(user->xuid(), &changed)) {
          XELOGI("Game Vault: gamertag changed ({} letters)", name.size());
          kernel::live_relay::SetMe(user->GetOnlineXUID(), name);
          OpenTyping(false);
          Show(Page::kOnline);
        } else {
          gamertag_message_ = GvT("Could not save it. Try again");
        }
      }
    }
    KeyboardButton();
    if (ImGui::Button(GvT("Back"), button_)) {
      OpenTyping(false);
      Show(Page::kOnline);
    }
    if (!gamertag_message_.empty()) {
      ImGui::TextColored(ImVec4(1.0f, 0.55f, 0.45f, 1.0f), "%s", gamertag_message_.c_str());
    }
    Hint("Your name in games and online. Some games show it after a restart.", scale);
  }

  // ---- Friends & Online -------------------------------------------------------------------------------------
  // Game Vault: everything for playing with other people in one place, with buttons only. Players had to find
  // Online in Game Vault's settings, make a Live profile, and type a friend's 16-digit XUID: in a month nobody
  // added one friend.
  static bool OnlineOn() { return cvars::network_mode == 2; }
  bool OnlineReady() const {
    return OnlineOn() && emulator_->kernel_state()->GetXboxLiveAPI()->GetInitState() == kernel::XLiveAPI::InitState::Success;
  }

  // The game's own settings file, the one Game Vault's Xbox 360 Settings page writes: only its [Live] network_mode
  // line changes.
  bool SaveOnline(bool on) {
    if (config::gamevault_settings_folder.empty()) return false;
    std::error_code ec;
    std::filesystem::create_directories(config::gamevault_settings_folder, ec);
    const auto path = config::gamevault_settings_folder /
                      fmt::format("{:08X}.config.toml", emulator_->game_config_title_id());
    std::vector<std::string> lines;
    {
      std::ifstream in(path);
      for (std::string line; std::getline(in, line);) {
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        lines.push_back(line);
      }
    }
    const std::string value = fmt::format("network_mode = {}", on ? 2 : 0);
    size_t section = lines.size(), found = lines.size();
    bool inside = false;
    for (size_t i = 0; i < lines.size(); ++i) {
      if (!lines[i].empty() && lines[i][0] == '[') {
        inside = lines[i] == "[Live]";
        if (inside) section = i;
      } else if (inside && lines[i].rfind("network_mode", 0) == 0) {
        found = i;
      }
    }
    if (found < lines.size()) {
      lines[found] = value;
    } else if (section < lines.size()) {
      lines.insert(lines.begin() + section + 1, value);
    } else {
      lines.push_back("[Live]");
      lines.push_back(value);
    }
    std::ofstream out(path, std::ios::trunc);
    for (const auto& line : lines) out << line << "\n";
    out.flush();
    XELOGI("Game Vault: Online turned {} in the menu{}", on ? "on" : "off", out.good() ? "" : ", not saved");
    return out.good();
  }

  void DrawOnline(float scale) {
    Title("Friends & Online", scale);
    kernel::xam::UserProfile* user = GvPlayerOne();
    if (!user) {
      Show(Page::kMain);
      return;
    }
    if (!OnlineOn()) {
      Hint("Play online with friends. Nothing to set up on your router.", scale);
      ImGui::SetWindowFontScale(1.2f * xe::ui::kGvTextScale);
      if (ImGui::Button(GvT("Turn On Online"), button_)) {
        Show(Page::kOnlineApply);
      }
    } else if (!OnlineReady()) {
      ImGui::TextColored(ImVec4(1.0f, 0.70f, 0.40f, 1.0f), "%s", GvT("The online server did not answer."));
      if (ImGui::Button(GvT("Try Again"), button_)) {
        Show(Page::kOnlineApply);
      }
    } else {
      RefreshFriends(user);
      const std::string code = kernel::live_relay::FriendCode(user->GetOnlineXUID());
      if (!code.empty()) {
        ImGui::SetWindowFontScale(0.95f * xe::ui::kGvTextScale);
        ImGui::TextDisabled("%s", GvT("Your Friend Code"));
        ImGui::SetWindowFontScale(1.9f * xe::ui::kGvTextScale);
        ImGui::TextColored(ImVec4(0.45f, 0.75f, 1.0f, 1.0f), "%s", code.c_str());
        ImGui::SetWindowFontScale(1.2f * xe::ui::kGvTextScale);
        ImGui::Spacing();
      }
      const auto invites = kernel::live_relay::Invites();
      for (size_t i = 0; i < std::min(invites.size(), size_t(3)); ++i) {
        ImGui::PushStyleColor(ImGuiCol_Button, kJoinGreen);
        const std::string label = fmt::format(fmt::runtime(GvT("Join {}")), invites[i].gamertag);
        const bool join = ImGui::Button(fmt::format("{}###gv_invite{:016X}", label, invites[i].xuid).c_str(), button_);
        ImGui::PopStyleColor();
        if (join) {
          JoinGame(user, invites[i].xuid);
          return;
        }
      }
      int online = 0;
      for (const auto& f : friends_) {
        online += kernel::xam::ui::GetFriendStatus(f.state.get()).online ? 1 : 0;
      }
      if (ImGui::Button(fmt::format(fmt::runtime(GvT("Friends  ({} online)###gv_friends")), online).c_str(), button_)) {
        list_page_ = 0;
        Show(Page::kFriends);
      }
      const size_t here = OthersHere(user).size();
      if (ImGui::Button(fmt::format(fmt::runtime(GvT("Players in This Game  ({})###gv_here")), here).c_str(), button_)) {
        list_page_ = 0;
        Show(Page::kPlayersHere);
      }
      if (ImGui::Button(GvT("Add a Friend"), button_)) {
        friend_buf_.fill(0);
        online_message_.clear();
        OpenTyping(true);
        Show(Page::kAddFriend);
      }
    }
    if (ImGui::Button(fmt::format(fmt::runtime(GvT("Gamertag: {}###gv_gamertag")), user->name()).c_str(), button_)) {
      gamertag_buf_.fill(0);
      const std::string now = user->name();
      std::memcpy(gamertag_buf_.data(), now.data(), std::min(now.size(), size_t(15)));
      gamertag_message_.clear();
      OpenTyping(true);
      Show(Page::kGamertag);
    }
    if (ImGui::Button(GvT("Switch Account"), button_)) {
      list_page_ = 0;
      online_message_.clear();
      Show(Page::kAccounts);
    }
    if (OnlineOn() && ImGui::Button(GvT("Turn Off Online"), button_)) {
      turn_off_ = true;
      Show(Page::kOnlineApply);
      return;
    }
    if (ImGui::Button(GvT(from_game_ ? "Resume" : "Back"), button_)) {
      if (from_game_) {
        done_ = true;
      } else {
        Show(Page::kMain);
      }
    }
    OnlineMessage();
  }

  void OnlineMessage() {
    if (!online_message_.empty()) {
      ImGui::TextColored(online_good_ ? ImVec4(0.40f, 0.85f, 0.45f, 1.0f) : ImVec4(1.0f, 0.55f, 0.45f, 1.0f), "%s",
                         online_message_.c_str());
    }
  }

  void DrawOnlineApply(float scale) {
    const bool on = !turn_off_;
    Title(on ? "Turn On Online" : "Turn Off Online", scale);
    ImGui::SetWindowFontScale(1.0f * xe::ui::kGvTextScale);
    ImGui::TextWrapped("%s", GvT("The game has to start again. Save your game first."));
    ImGui::SetWindowFontScale(1.2f * xe::ui::kGvTextScale);
    ImGui::Spacing();
    const bool now = ImGui::Button(GvT("Restart the Game Now"), button_);
    if (now || ImGui::Button(GvT("Next Time the Game Starts"), button_)) {
      turn_off_ = false;
      online_good_ = SaveOnline(on);
      if (!online_good_) {
        online_message_ = GvT("Could not save it. Try again");
        Show(Page::kOnline);
      } else if (now) {
        CloseThen([this]() {
          emulator_->kernel_state()->GetXboxLiveAPI()->ConnectAtNextTitle();
          actions_.restart();
        });
      } else {
        online_message_ = GvT("Saved for the next start");
        Show(Page::kOnline);
      }
    }
    if (ImGui::Button(GvT("Back"), button_)) {
      turn_off_ = false;
      Show(Page::kOnline);
    }
  }

  // ---- Switch Account ----------------------------------------------------------------------------------------
  // Game Vault: with several accounts on the console, the one signed in could only be changed in a game that opens
  // the Sign In box itself. The choice counts from the next start, so one game never runs on two accounts.
  void DrawAccounts(float scale) {
    Title("Switch Account", scale);
    kernel::xam::UserProfile* user = GvPlayerOne();
    if (!user) {
      Show(Page::kMain);
      return;
    }
    auto* profiles = emulator_->kernel_state()->xam_state()->profile_manager();
    std::vector<std::pair<uint64_t, std::string>> rows;
    for (const auto& [xuid, account] : *profiles->GetAccounts()) {
      rows.emplace_back(xuid, account.GetGamertagString());
    }
    const uint64_t next = profiles->PlayerOneAtNextStart();
    constexpr size_t kPerPage = 7;
    const size_t first = ListPage(rows.size(), kPerPage);
    for (size_t i = first; i < std::min(first + kPerPage, rows.size()); ++i) {
      const uint64_t xuid = rows[i].first;
      std::string name = rows[i].second;
      // no name, or two accounts with one name ("Player"): a short number from the ID tells them apart
      const bool no_name = name.find_first_not_of(' ') == std::string::npos;
      if (no_name) name = GvT("No Name");
      if (no_name ||
          std::count_if(rows.begin(), rows.end(), [&](const auto& r) { return r.second == rows[i].second; }) > 1) {
        name += fmt::format("  ({:04X})", (xuid ^ (xuid >> 32)) & 0xFFFF);
      }
      const bool now = xuid == user->xuid();
      std::string label = name;
      if (now) {
        label += fmt::format("   \xC2\xB7   {}", GvT("Signed In"));
      } else if (xuid == next) {
        label += fmt::format("   \xC2\xB7   {}", GvT("Next Start"));
      }
      if (ImGui::Button(fmt::format("{}###gv_account{:016X}", label, xuid).c_str(), button_)) {
        if (now) {
          // also takes back another one picked for the next start
          if (next != xuid) profiles->SetPlayerOneAtNextStart(xuid);
          Show(Page::kOnline);
        } else {
          account_pick_ = xuid;
          account_name_ = name;
          Show(Page::kAccountApply);
        }
      }
    }
    if (ImGui::Button(GvT("Back"), button_)) {
      Show(Page::kOnline);
    }
    Hint(rows.size() > 1 ? "Each account has its own saved games and achievements."
                         : "This is the only account on this Xbox.", scale);
  }

  void DrawAccountApply(float scale) {
    Title("Switch Account", scale);
    ImGui::TextColored(ImVec4(0.45f, 0.75f, 1.0f, 1.0f), "%s", account_name_.c_str());
    ImGui::SetWindowFontScale(1.0f * xe::ui::kGvTextScale);
    ImGui::TextWrapped("%s", GvT("The game has to start again. Save your game first."));
    ImGui::SetWindowFontScale(1.2f * xe::ui::kGvTextScale);
    ImGui::Spacing();
    const bool now = ImGui::Button(GvT("Restart the Game Now"), button_);
    if (now || ImGui::Button(GvT("Next Time the Game Starts"), button_)) {
      online_good_ = emulator_->kernel_state()->xam_state()->profile_manager()->SetPlayerOneAtNextStart(account_pick_);
      XELOGI("Game Vault: switch account to {:016X}, {}: {}", account_pick_, now ? "now" : "at the next start",
             online_good_ ? "saved" : "not found");
      if (!online_good_) {
        online_message_ = GvT("Could not save it. Try again");
        Show(Page::kOnline);
      } else if (now) {
        CloseThen([this]() {
          // online, the new account has to be signed in at the server too
          if (OnlineOn()) emulator_->kernel_state()->GetXboxLiveAPI()->ConnectAtNextTitle();
          actions_.restart();
        });
      } else {
        online_message_ = GvT("Saved for the next start");
        Show(Page::kOnline);
      }
    }
    if (ImGui::Button(GvT("Back"), button_)) {
      Show(Page::kAccounts);
    }
  }

  // The list as the server has it, asked for again every 6 seconds while a page shows it.
  void RefreshFriends(kernel::xam::UserProfile* user) {
    auto* presence = emulator_->kernel_state()->presence_manager();
    const auto now = std::chrono::steady_clock::now();
    const bool busy = friends_sync_.valid() &&
                      friends_sync_.wait_for(std::chrono::seconds(0)) != std::future_status::ready;
    if (!busy && (friends_at_ == std::chrono::steady_clock::time_point{} || now - friends_at_ > std::chrono::seconds(6))) {
      friends_at_ = now;
      friends_sync_ = presence->SyncPresenceAsync(user->xuid());
    }
    if (now - friends_read_ > std::chrono::milliseconds(500)) {
      friends_read_ = now;
      friends_ = presence->GetFriendsPresenceSorted(user->xuid());
      // seen in this very game right now (live_relay): online, also when the online service has not heard of it yet
      const auto here = OthersHere(user);
      for (auto& f : friends_) {
        const bool seen = std::any_of(here.begin(), here.end(), [&f](const auto& p) { return p.xuid == f.xuid.get(); });
        if (seen && !kernel::xam::ui::GetFriendStatus(f.state.get()).online) {
          f.state = f.state.get() | 1u;   // X_ONLINE_FRIENDSTATE_FLAG_ONLINE
          f.title_id = emulator_->kernel_state()->title_id();
        }
      }
      std::stable_partition(friends_.begin(), friends_.end(),
                            [](const auto& f) { return kernel::xam::ui::GetFriendStatus(f.state.get()).online; });
    }
  }
  static std::string FriendName(const kernel::X_ONLINE_FRIEND& f) {
    return kernel::live_relay::FriendName(f.xuid.get());
  }
  static constexpr ImU32 kJoinGreen = IM_COL32(28, 104, 58, 255);
  bool CanJoin(const kernel::X_ONLINE_FRIEND& f) const {
    return f.session_id.as_uint64() && f.title_id.get() == emulator_->kernel_state()->title_id();
  }
  static std::vector<kernel::live_relay::PlayerHere> OthersHere(kernel::xam::UserProfile* user) {
    auto here = kernel::live_relay::PlayersHere();
    const uint64_t me = user->GetOnlineXUID();
    std::erase_if(here, [me](const auto& p) { return p.xuid == me; });
    return here;
  }

  void DrawFriends(float scale) {
    Title("Friends", scale);
    kernel::xam::UserProfile* user = GvPlayerOne();
    if (!user || !OnlineReady()) {
      Show(Page::kOnline);
      return;
    }
    RefreshFriends(user);
    constexpr size_t kPerPage = 8;
    if (friends_.empty()) {
      ImGui::SetWindowFontScale(1.0f * xe::ui::kGvTextScale);
      ImGui::TextWrapped("%s", GvT("No friends yet. Add one with their friend code, or pick a player in this game."));
      ImGui::SetWindowFontScale(1.2f * xe::ui::kGvTextScale);
      ImGui::Spacing();
    }
    const size_t first = ListPage(friends_.size(), kPerPage);
    for (size_t i = first; i < std::min(first + kPerPage, friends_.size()); ++i) {
      const auto& f = friends_[i];
      const bool on = kernel::xam::ui::GetFriendStatus(f.state.get()).online;
      const bool same = f.title_id.get() == emulator_->kernel_state()->title_id();
      const char* what = CanJoin(f) ? "You can join" : on && same ? "Playing this game" : on ? "Online" : "Offline";
      ImGui::PushStyleColor(ImGuiCol_Button, CanJoin(f) ? kJoinGreen : ImGui::GetColorU32(ImGuiCol_Button));
      ImGui::PushStyleColor(ImGuiCol_Text, on ? IM_COL32(255, 255, 255, 255) : IM_COL32(205, 212, 226, 255));
      const bool pick = ImGui::Button(
          fmt::format("{}   \xC2\xB7   {}###gv_friend{:016X}", FriendName(f), GvT(what), f.xuid.get()).c_str(), button_);
      ImGui::PopStyleColor(2);
      if (pick) {
        friend_ = f;
        online_message_.clear();
        Show(Page::kFriend);
      }
    }
    if (ImGui::Button(GvT("Back"), button_)) {
      Show(Page::kOnline);
    }
    if (friends_.size() > kPerPage) {
      ImGui::TextDisabled(GvT("Page %d of %d"), int(list_page_ + 1), int((friends_.size() + kPerPage - 1) / kPerPage));
      Hint("LB / RB: page.  B: Back", scale);
    }
  }

  // The game takes it from here, as with an invite taken on the console.
  void JoinGame(kernel::xam::UserProfile* user, uint64_t xuid) {
    kernel::live_relay::DropInvite(xuid);
    const uint64_t me = user->xuid();
    CloseThen([this, me, xuid]() {   // the game takes it from here, as with an invite on the console
      auto* ks = emulator_->kernel_state();
      auto* profile = ks->xam_state()->GetUserProfile(me);
      if (!profile) return;
      kernel::X_INVITE_INFO invite = {};
      invite.xuid_invitee = profile->GetOnlineXUID();
      invite.xuid_inviter = xuid;
      invite.title_id = ks->title_id();
      invite.from_game_invite = true;
      profile->SetSelfInvite(invite);
      ks->BroadcastNotification(kXNotificationLiveInviteAccepted,
                                ks->xam_state()->GetUserIndexAssignedToProfileFromXUID(me));
      XELOGI("Game Vault: joining a friend's game from the menu");
    });
  }

  void DrawFriend(float scale) {
    kernel::xam::UserProfile* user = GvPlayerOne();
    if (!user || !OnlineReady()) {
      Show(Page::kOnline);
      return;
    }
    RefreshFriends(user);
    const uint64_t xuid = friend_.xuid.get();
    for (const auto& f : friends_) {
      if (f.xuid.get() == xuid) friend_ = f;   // a game may have opened meanwhile
    }
    Title(FriendName(friend_).c_str(), scale);
    if (CanJoin(friend_)) {
      if (ImGui::Button(GvT("Join Game"), button_)) {
        JoinGame(user, xuid);
      }
    } else {
      ImGui::SetWindowFontScale(1.0f * xe::ui::kGvTextScale);
      ImGui::TextWrapped("%s", GvT("You can join when they host a match in this same game."));
      ImGui::SetWindowFontScale(1.2f * xe::ui::kGvTextScale);
      ImGui::Spacing();
    }
    const auto here = OthersHere(user);
    if (std::any_of(here.begin(), here.end(), [xuid](const auto& p) { return p.xuid == xuid; }) &&
        ImGui::Button(GvT("Invite to My Game"), button_)) {
      online_good_ = false;
      if (!user->FindValidInviteSession()) {
        online_message_ = GvT("Host a match in the game first");
      } else if (kernel::live_relay::TellInvite(xuid)) {
        online_good_ = true;
        online_message_ = GvT("Invite Sent");
      } else {
        online_message_ = GvT("Not in This Game Right Now");
      }
    }
    if (ImGui::Button(GvT("Back"), button_)) {
      online_message_.clear();
      Show(Page::kFriends);
    }
    if (ImGui::Button(GvT("Remove Friend"), button_)) {
      emulator_->kernel_state()->friends_manager()->RemoveFriend(user->xuid(), xuid);
      friends_read_ = {};
      Show(Page::kFriends);
    }
    OnlineMessage();
  }

  void AddFriend(kernel::xam::UserProfile* user, uint64_t xuid, const std::string& name) {
    auto* friends = emulator_->kernel_state()->friends_manager();
    online_good_ = false;
    if (xuid == user->GetOnlineXUID()) {
      online_message_ = GvT("That is your own code");
    } else if (friends->IsFriend(user->xuid(), xuid)) {
      online_message_ = GvT("Already on your friends list");
    } else if (kernel::live_relay::SawName(xuid, name, true); !friends->AddFriend(user->xuid(), xuid)) {
      online_message_ = GvT("Could not add them. Your list may be full");
    } else {
      kernel::live_relay::TellAdded(xuid);
      online_good_ = true;
      online_message_ = fmt::format(fmt::runtime(GvT("Added {}")), name);
      friends_at_ = {}, friends_read_ = {};
      XELOGI("Game Vault: friend added in the menu");
    }
  }

  void DrawPlayersHere(float scale) {
    Title("Players in This Game", scale);
    kernel::xam::UserProfile* user = GvPlayerOne();
    if (!user || !OnlineReady()) {
      Show(Page::kOnline);
      return;
    }
    const auto here = OthersHere(user);
    constexpr size_t kPerPage = 8;
    if (here.empty()) {
      ImGui::SetWindowFontScale(1.0f * xe::ui::kGvTextScale);
      ImGui::TextWrapped("%s", GvT("Nobody else is in this game online right now."));
      ImGui::SetWindowFontScale(1.2f * xe::ui::kGvTextScale);
      ImGui::Spacing();
    }
    const size_t first = ListPage(here.size(), kPerPage);
    for (size_t i = first; i < std::min(first + kPerPage, here.size()); ++i) {
      const auto& p = here[i];
      const bool already = emulator_->kernel_state()->friends_manager()->IsFriend(user->xuid(), p.xuid);
      if (ImGui::Button(fmt::format("{}   \xC2\xB7   {}###gv_here{:016X}", p.gamertag,
                                    GvT(already ? "Your friend" : "Add Friend"), p.xuid).c_str(), button_)) {
        AddFriend(user, p.xuid, p.gamertag);
      }
    }
    if (ImGui::Button(GvT("Back"), button_)) {
      online_message_.clear();
      Show(Page::kOnline);
    }
    if (here.size() > kPerPage) Hint("LB / RB: page.  B: Back", scale);
    OnlineMessage();
  }

  void DrawAddFriend(float scale) {
    Title("Add a Friend", scale);
    kernel::xam::UserProfile* user = GvPlayerOne();
    if (!user || !OnlineReady()) {
      OpenTyping(false);
      Show(Page::kOnline);
      return;
    }
    ImGui::PushItemWidth(-FLT_MIN);
    if (frames_ == page_frame_ + 1) {
      ImGui::SetKeyboardFocusHere();
    }
    const bool entered = ImGui::InputTextWithHint("##gv_friend_code", "ABCDE-12345", friend_buf_.data(), friend_buf_.size(),
                                                  ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_CharsUppercase);
    ImGui::PopItemWidth();
    ImGui::Spacing();
    if (ImGui::Button(GvT("Add Friend"), button_) || entered) {
      const std::string text(friend_buf_.data());
      if (const auto xuid = kernel::live_relay::ParseFriendCode(text)) {
        AddFriend(user, *xuid, kernel::live_relay::FriendCode(*xuid));
        if (online_good_) {
          OpenTyping(false);
          Show(Page::kOnline);
        }
      } else {
        online_good_ = false;
        online_message_ = GvT("That code is not right. Check each letter");
      }
    }
    KeyboardButton();
    if (ImGui::Button(GvT("Back"), button_)) {
      OpenTyping(false);
      online_message_.clear();
      Show(Page::kOnline);
    }
    OnlineMessage();
    Hint("Your friend finds the code in this menu, under Friends & Online. You can leave out the dash.", scale);
  }

  void DrawMain(float scale) {
    Title("Paused", scale);
    if (ImGui::Button(GvT("Resume"), button_)) {
      done_ = true;
    }
    DrawSharpness(scale);
    if (ImGui::Button(GvT("Restart Game"), button_)) {
      CloseThen(actions_.restart);
    }
    if ((cvars::gv_save_states_beta || cvars::gv_savestate_test) && actions_.save_state &&
        ImGui::Button(GvT("Save States  (beta)"), button_)) {
      state_saved_ = StateSavedAt();
      Show(Page::kStates);
    }
    if (ImGui::Button(GvT("Picture & Sound"), button_)) {
      Show(Page::kPicture);
    }
    if (ImGui::Button(GvT("Controllers"), button_)) {
      Show(Page::kControllers);
    }
    if (GvPlayerOne() && ImGui::Button(GvT("Friends & Online"), button_)) {
      online_message_.clear();
      Show(Page::kOnline);
    }
    if (!achievements_.items.empty()) {
      const std::string label = fmt::format(fmt::runtime(GvT("Achievements  ({} of {})###gv_achievements")),
                                            achievements_.unlocked, achievements_.items.size());
      if (ImGui::Button(label.c_str(), button_)) {
        ShowAchievements();
      }
    }
    if (hid::VirtualPortal* portal = GvPortal(emulator_); portal && portal->enabled()) {
      int on = 0;
      for (int i = 0; i < hid::VirtualPortal::kSlots; ++i) on += portal->GetSlot(i).present ? 1 : 0;
      const std::string label = on ? fmt::format(fmt::runtime(GvT("Portal of Power  ({} on it)")), on) : std::string(GvT("Portal of Power"));
      if (ImGui::Button(label.c_str(), button_)) {
        portal_message_.clear();
        Show(Page::kPortal);
      }
    }
    if (hid::VirtualPortal* portal = GvPortal(emulator_); portal && portal->infinity()) {
      int on = 0;
      for (int i = 0; i < hid::InfinityBase::kSlots; ++i) on += portal->infinity_base().GetSlot(i).present ? 1 : 0;
      const std::string label = on ? fmt::format(fmt::runtime(GvT("Infinity Base  ({} on it)")), on) : std::string(GvT("Infinity Base"));
      if (ImGui::Button(label.c_str(), button_)) {
        portal_message_.clear();
        Show(Page::kBase);
      }
    }
    if (ImGui::Button(GvT("Back to Game Vault"), button_)) {
      CloseThen(actions_.leave);
    }
    Hint("B: Resume", scale);
  }

  // When this game's state was saved ("" = none), in the console's own time.
  std::string StateSavedAt() {
    std::error_code ec;
    const auto written = std::filesystem::last_write_time(GvStateFile(emulator_->title_id()), ec);
    if (ec) return "";
    const std::time_t at = std::chrono::system_clock::to_time_t(
        std::chrono::time_point_cast<std::chrono::system_clock::duration>(std::chrono::clock_cast<std::chrono::system_clock>(written)));
    std::tm local = {};
    if (localtime_s(&local, &at)) return "";
    char text[32] = {};
    std::strftime(text, sizeof(text), "%Y-%m-%d  %H:%M", &local);
    return text;
  }

  // One state per game: a save over an older one asks first (one wrong press lost it before).
  void DrawStates(float scale) {
    Title("Save States  (beta)", scale);
    ImGui::SetWindowFontScale(1.0f * xe::ui::kGvTextScale);
    if (state_saved_.empty()) {
      ImGui::TextWrapped("%s", GvT("Nothing saved for this game yet."));
    } else {
      ImGui::TextWrapped("%s", fmt::format(fmt::runtime(GvT("Saved: {}")), state_saved_).c_str());
    }
    ImGui::SetWindowFontScale(1.2f * xe::ui::kGvTextScale);
    ImGui::Spacing();
    if (ImGui::Button(GvT("Save Now"), button_)) {
      if (state_saved_.empty()) {
        CloseThen([this]() { actions_.save_state(true); });
      } else {
        Show(Page::kStateReplace);
      }
    }
    if (!state_saved_.empty() && ImGui::Button(GvT("Load"), button_)) {
      CloseThen([this]() { actions_.save_state(false); });
    }
    if (ImGui::Button(GvT("Back"), button_)) {
      Show(Page::kMain);
    }
  }

  void DrawStateReplace(float scale) {
    Title("Replace the Saved State?", scale);
    ImGui::SetWindowFontScale(1.0f * xe::ui::kGvTextScale);
    ImGui::TextWrapped("%s", fmt::format(fmt::runtime(GvT("Saved: {}")), state_saved_).c_str());
    ImGui::SetWindowFontScale(1.2f * xe::ui::kGvTextScale);
    ImGui::Spacing();
    if (ImGui::Button(GvT("Keep the Old One"), button_)) {
      Show(Page::kStates);
    }
    if (ImGui::Button(GvT("Replace It"), button_)) {
      CloseThen([this]() { actions_.save_state(true); });
    }
  }
  std::string state_saved_;

  // Everything about how the game looks and sounds, off the first page (12 buttons were too many to find one in).
  void DrawPicture(float scale) {
    Title("Picture & Sound", scale);
    const int chosen = std::max(1, int(cvars::draw_resolution_scale_x));
    const std::string scale_label =
        chosen == GvDrawingScale() ? fmt::format(fmt::runtime(GvT("Resolution: {}x")), chosen)
                                   : fmt::format(fmt::runtime(GvT("Resolution: {}x  ({}x next start)")), GvDrawingScale(), chosen);
    if (ImGui::Button(scale_label.c_str(), button_)) {
      Show(Page::kScale);
    }
    const bool fps = UWP::GetShowFps();
    if (ImGui::Button(GvT(fps ? "Show Frame Rate: On" : "Show Frame Rate: Off"),
                      button_)) {
      UWP::SetShowFps(!fps);
      if (actions_.fps_changed) actions_.fps_changed();
    }
    const bool smooth = cvars::gv_smooth_motion;
    if (ImGui::Button(GvT(smooth ? "Smooth Motion (30 to 60 FPS): On" : "Smooth Motion (30 to 60 FPS): Off"), button_)) {
      if (actions_.set_smooth) actions_.set_smooth(!smooth);
    }
    const bool voices = cvars::gv_louder_voices;
    if (ImGui::Button(GvT(voices ? "Louder Voices: On" : "Louder Voices: Off"), button_)) {
      if (actions_.set_voices) actions_.set_voices(!voices);
    }
    if (ImGui::Button(GvT("Clear Shader Cache"), button_)) {
      CloseThen(actions_.clear_shaders);
    }
    if (ImGui::Button(GvT("Back"), button_)) {
      Show(Page::kMain);
    }
    Hint("For every Xbox 360 game.  Clearing the shader cache restarts the game.", scale);
  }

  // Game Vault: the FSR picture's sharpness (Game Vault's "Sharper picture" strength), changed live with
  // left/right while the paused game shows around the menu. Only while FSR is on. For this session; Game
  // Vault's own setting gives the start value.
  void DrawSharpness(float scale) {
    auto* graphics = emulator_->graphics_system();
    ui::Presenter* presenter = graphics ? graphics->presenter() : nullptr;
    if (!presenter) return;
    ui::Presenter::GuestOutputPaintConfig paint = presenter->GetGuestOutputPaintConfigFromUIThread();
    if (paint.GetEffect() != ui::Presenter::GuestOutputPaintConfig::Effect::kFsr) return;
    int pct = int(std::lround(100.0f - paint.GetFsrSharpnessReduction() * 50.0f));
    pct = std::min(100, std::max(0, pct));
    const std::string label = fmt::format(fmt::runtime(GvT("Sharpness (FSR):  {}%     <  >###gv_sharpness")), pct);
    ImGui::Button(label.c_str(), button_);
    if (ImGui::IsItemFocused() && frames_ > 10) {
      // left/right belong to this row while it is selected (ImGui's own navigation would move away)
      for (ImGuiKey k : {ImGuiKey_GamepadDpadLeft, ImGuiKey_GamepadDpadRight, ImGuiKey_GamepadLStickLeft,
                         ImGuiKey_GamepadLStickRight}) {
        ImGui::SetKeyOwner(k, ImGui::GetItemID());
      }
      int step = 0;
      if (ImGui::IsKeyPressed(ImGuiKey_GamepadDpadLeft) || ImGui::IsKeyPressed(ImGuiKey_GamepadLStickLeft)) step = -5;
      if (ImGui::IsKeyPressed(ImGuiKey_GamepadDpadRight) || ImGui::IsKeyPressed(ImGuiKey_GamepadLStickRight)) step = 5;
      if (step) {
        pct = std::min(100, std::max(0, (pct / 5) * 5 + step));
        paint.SetFsrSharpnessReduction((100 - pct) / 50.0f);
        presenter->SetGuestOutputPaintConfigFromUIThread(paint);
        XELOGI("Game Vault: sharpness changed in the menu to {}%", pct);
      }
      Hint("Left / right: change it and watch the game around the menu.", scale);
    }
  }

  static std::map<uint32_t, std::unique_ptr<ui::ImmediateTexture>>& AchievementIcons() {
    static std::map<uint32_t, std::unique_ptr<ui::ImmediateTexture>> icons;
    return icons;
  }

  // Game Vault: the running game's achievements, like the Xbox 360 guide's list. Locked secret ones stay hidden.
  void DrawAchievements(float scale) {
    Title("Achievements", scale);
    const auto& list = achievements_;
    ImGui::SetWindowFontScale(1.0f * xe::ui::kGvTextScale);
    const std::string summary =
        fmt::format(fmt::runtime(GvT("{} of {} unlocked     {} of {} G")), list.unlocked, list.items.size(), list.score,
                    list.max_score);
    if (!list.gamertag.empty()) {
      ImGui::TextColored(ImVec4(0.45f, 0.75f, 1.0f, 1.0f), "%s", list.gamertag.c_str());
      ImGui::SameLine(0.0f, 24.0f * scale);
    }
    ImGui::TextUnformatted(summary.c_str());
    // the bar: how much of the game's gamerscore is earned
    const float bar_w = ImGui::GetContentRegionAvail().x;
    const ImVec2 bar_at = ImGui::GetCursorScreenPos();
    auto* draw = ImGui::GetWindowDrawList();
    draw->AddRectFilled(bar_at, ImVec2(bar_at.x + bar_w, bar_at.y + 6.0f * scale), IM_COL32(40, 52, 80, 255),
                        3.0f * scale);
    const float done = list.max_score ? float(list.score) / float(list.max_score)
                                      : (list.items.empty() ? 0.0f : float(list.unlocked) / float(list.items.size()));
    if (done > 0.0f) {
      draw->AddRectFilled(bar_at, ImVec2(bar_at.x + bar_w * done, bar_at.y + 6.0f * scale),
                          IM_COL32(60, 140, 255, 255), 3.0f * scale);
    }
    ImGui::Dummy(ImVec2(bar_w, 14.0f * scale));

    constexpr size_t kPerPage = 5;
    const size_t pages = std::max<size_t>(1, (list.items.size() + kPerPage - 1) / kPerPage);
    if (frames_ > page_frame_ + 5) {
      // Left/right and LB/RB turn the pages (only the Back button takes focus here)
      if (ImGui::IsKeyPressed(ImGuiKey_GamepadDpadRight) || ImGui::IsKeyPressed(ImGuiKey_GamepadR1) ||
          ImGui::IsKeyPressed(ImGuiKey_GamepadLStickRight)) {
        list_page_ = (list_page_ + 1) % pages;
      }
      if (ImGui::IsKeyPressed(ImGuiKey_GamepadDpadLeft) || ImGui::IsKeyPressed(ImGuiKey_GamepadL1) ||
          ImGui::IsKeyPressed(ImGuiKey_GamepadLStickLeft)) {
        list_page_ = (list_page_ + pages - 1) % pages;
      }
    }
    list_page_ = std::min(list_page_, pages - 1);

    const float icon = 64.0f * scale;
    const float right = ImGui::GetContentRegionAvail().x;
    auto& icons = AchievementIcons();
    for (size_t i = list_page_ * kPerPage; i < std::min(list.items.size(), (list_page_ + 1) * kPerPage); ++i) {
      const GvAchievement& a = list.items[i];
      const bool hidden = !a.unlocked && a.secret;
      const float row_y = ImGui::GetCursorPosY();
      const float row_right = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x;
      ui::ImmediateTexture* picture = nullptr;
      if (!hidden) {
        auto it = icons.find(a.image_id);
        if (it != icons.end()) picture = it->second.get();
      }
      if (!picture) picture = imgui_drawer()->GetLockedAchievementIcon();
      if (picture) {
        // locked ones dimmed, as on the console
        ImGui::ImageWithBg(reinterpret_cast<ImTextureID>(picture), ImVec2(icon, icon), ImVec2(0, 0), ImVec2(1, 1),
                           ImVec4(0, 0, 0, 0),
                           a.unlocked ? ImVec4(1, 1, 1, 1) : ImVec4(0.55f, 0.55f, 0.6f, 0.8f));
      } else {
        ImGui::Dummy(ImVec2(icon, icon));
      }
      ImGui::SameLine(0.0f, 16.0f * scale);
      ImGui::BeginGroup();
      ImGui::SetWindowFontScale(1.1f * xe::ui::kGvTextScale);
      const std::string name = hidden ? std::string(GvT("Secret Achievement")) : a.name;
      if (a.unlocked) {
        ImGui::TextUnformatted(name.c_str());
      } else {
        ImGui::TextColored(ImVec4(0.72f, 0.75f, 0.82f, 1.0f), "%s", name.c_str());
      }
      ImGui::SetWindowFontScale(0.9f * xe::ui::kGvTextScale);
      const std::string& about = hidden ? std::string(GvT("Keep playing to unlock it."))
                                        : (a.unlocked || a.locked_description.empty() ? a.description
                                                                                      : a.locked_description);
      ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + right - icon - 120.0f * scale);
      ImGui::TextDisabled("%s", about.c_str());
      ImGui::PopTextWrapPos();
      if (a.unlocked) {
        std::string when = GvT("Unlocked");
        if (a.unlocked_at > 0) {
          const std::time_t t = std::time_t(a.unlocked_at);
          std::tm local = {};
          localtime_s(&local, &t);
          when = fmt::format(fmt::runtime(GvT("Unlocked {}")), fmt::format("{:%Y-%m-%d}", local));
        }
        ImGui::TextColored(ImVec4(0.40f, 0.85f, 0.45f, 1.0f), "%s", when.c_str());
      }
      ImGui::EndGroup();
      // gamerscore on the right, level with the name
      const float after_y = ImGui::GetCursorPosY();
      ImGui::SetWindowFontScale(1.1f * xe::ui::kGvTextScale);
      const std::string g = fmt::format("{} G", a.gamerscore);
      ImGui::SetCursorPos(ImVec2(row_right - ImGui::CalcTextSize(g.c_str()).x, row_y));
      if (a.unlocked) {
        ImGui::TextUnformatted(g.c_str());
      } else {
        ImGui::TextDisabled("%s", g.c_str());
      }
      ImGui::SetCursorPosY(std::max(after_y, row_y + icon) + 8.0f * scale);
    }
    ImGui::SetWindowFontScale(1.2f * xe::ui::kGvTextScale);
    ImGui::Spacing();
    if (ImGui::Button(GvT("Back"), button_)) {
      Show(Page::kMain);
    }
    if (pages > 1) {
      ImGui::SetWindowFontScale(0.95f * xe::ui::kGvTextScale);
      ImGui::TextDisabled(GvT("Page %d of %d"), int(list_page_ + 1), int(pages));
      ImGui::SameLine();
    }
    Hint("Left / right: more.  B: Back", scale);
  }

  void DrawScale(float scale) {
    Title("Resolution", scale);
    const int drawing = GvDrawingScale();
    const int chosen = std::max(1, int(cvars::draw_resolution_scale_x));
    static const char* kNames[] = {"1x  (720p, fastest)", "2x  (1440p)",
                                   "3x  (4K, sharpest)"};
    for (int i = 1; i <= 3; ++i) {
      const char* note = i == drawing ? "   (now)" : i == chosen ? "   (next start)" : "";
      const std::string label = fmt::format("{}{}", GvT(kNames[i - 1]), GvT(note));
      if (ImGui::Button(label.c_str(), button_)) {
        if (i == drawing) {
          // Back to what is on screen: nothing to start again for.
          if (i != chosen) CloseThen([this, i]() { actions_.set_scale(i, false); });
        } else {
          scale_pick_ = i;
          Show(Page::kScaleApply);
        }
      }
    }
    Hint("For every Xbox 360 game. B: Back", scale);
  }

  void DrawScaleApply(float scale) {
    Title(fmt::format(fmt::runtime(GvT("Change to {}x")), scale_pick_).c_str(), scale);
    const int pick = scale_pick_;
    if (ImGui::Button(GvT("Next Time the Game Starts"), button_)) {
      CloseThen([this, pick]() { actions_.set_scale(pick, false); });
    }
    if (ImGui::Button(GvT("Restart the Game Now"), button_)) {
      CloseThen([this, pick]() { actions_.set_scale(pick, true); });
    }
    Hint("Restarting loses anything not saved in the game. B: Back", scale);
  }

  void DrawControllers(float scale) {
    Title("Controllers", scale);
    auto* input = emulator_->input_system();
    for (uint32_t slot = 0; slot < 4; ++slot) {
      hid::X_INPUT_CAPABILITIES caps = {};
      hid::X_INPUT_STATE state = {};
      const bool connected =
          input && input->GetCapabilities(slot, 1, &caps) == X_ERROR_SUCCESS;
      const bool pressed =
          connected &&
          input->GetStateForUI(slot, 1, &state) == X_ERROR_SUCCESS &&
          (state.gamepad.buttons || state.gamepad.left_trigger > 30 ||
           state.gamepad.right_trigger > 30);
      const std::string line =
          fmt::format(fmt::runtime(GvT("Player {}:  {}")), slot + 1,
                      !connected ? "-"
                      : pressed  ? GvT("connected  (pressing)")
                                 : GvT("connected"));
      if (pressed) {
        ImGui::TextColored(ImVec4(0.45f, 0.75f, 1.0f, 1.0f), "%s",
                           line.c_str());
      } else if (connected) {
        ImGui::TextUnformatted(line.c_str());
      } else {
        ImGui::TextDisabled("%s", line.c_str());
      }
    }
    ImGui::Spacing();
    if (ImGui::Button(GvT("Back"), button_)) {
      Show(Page::kMain);
    }
    Hint("Hold a button on a controller to see which player it is.", scale);
  }

  // Game Vault: the Skylanders portal without the toy. Figures are files in the shared figures folder; the game
  // sees them arrive when the menu closes.
  void DrawPortal(float scale) {
    Title("Portal of Power", scale);
    hid::VirtualPortal* portal = GvPortal(emulator_);
    if (!portal) {
      Show(Page::kMain);
      return;
    }
    bool any = false;
    for (int i = 0; i < hid::VirtualPortal::kSlots; ++i) {
      const auto slot = portal->GetSlot(i);
      if (!slot.present) continue;
      any = true;
      const std::string label = fmt::format(fmt::runtime(GvT("Take Off:  {}###gv_portal_slot{}")), slot.name, i);
      if (ImGui::Button(label.c_str(), button_)) {
        portal->Remove(i);
        portal_message_ = fmt::format(fmt::runtime(GvT("{} is off the portal.")), slot.name);
      }
    }
    if (!any) {
      ImGui::TextDisabled("%s", GvT("No figures on the portal."));
    }
    ImGui::Spacing();
    if (ImGui::Button(GvT("Put a Figure on the Portal"), button_)) {
      portal_files_ = portal->ListFigureFiles();
      list_page_ = 0;
      portal_message_.clear();
      Show(Page::kPortalPlace);
    }
    if (ImGui::Button(GvT("Make a New Figure"), button_)) {
      list_page_ = 0;
      portal_message_.clear();
      Show(Page::kPortalCreate);
    }
    if (ImGui::Button(GvT("Back"), button_)) {
      Show(Page::kMain);
    }
    if (!portal_message_.empty()) {
      ImGui::TextColored(ImVec4(0.45f, 0.75f, 1.0f, 1.0f), "%s", portal_message_.c_str());
    }
    Hint("Up to 8 figures at once. B: Back", scale);
  }

  // A page of a long list: LB / RB turn the page. Returns the first index on the page.
  size_t ListPage(size_t count, size_t per_page) {
    const size_t pages = std::max<size_t>(1, (count + per_page - 1) / per_page);
    if (frames_ > page_frame_ + 2) {
      if (ImGui::IsKeyPressed(ImGuiKey_GamepadR1)) {
        list_page_ = (list_page_ + 1) % pages;
        page_frame_ = frames_ + 1;  // focus the page's first row
      } else if (ImGui::IsKeyPressed(ImGuiKey_GamepadL1)) {
        list_page_ = (list_page_ + pages - 1) % pages;
        page_frame_ = frames_ + 1;
      }
    }
    list_page_ = std::min(list_page_, pages - 1);
    return list_page_ * per_page;
  }

  void DrawPortalPlace(float scale) {
    Title("Put a Figure On", scale);
    hid::VirtualPortal* portal = GvPortal(emulator_);
    if (!portal) {
      Show(Page::kMain);
      return;
    }
    constexpr size_t kPerPage = 10;
    if (portal_files_.empty()) {
      ImGui::TextWrapped("%s", GvT("No figure files yet. Use \"Make a New Figure\", or copy your figure files "
                         "(.sky, .bin or .dmp) into the Skylanders folder."));
    } else {
      const size_t first = ListPage(portal_files_.size(), kPerPage);
      for (size_t i = first; i < std::min(first + kPerPage, portal_files_.size()); ++i) {
        const auto& file = portal_files_[i];
        const bool placed = portal->IsPlaced(file);
        const std::string label = fmt::format("{}{}###gv_portal_file{}", xe::path_to_utf8(file.stem()),
                                              placed ? GvT("   (on the portal)") : "", i);
        if (ImGui::Button(label.c_str(), button_) && !placed) {
          std::string error;
          if (portal->Place(file, error) >= 0) {
            portal_message_ = fmt::format(fmt::runtime(GvT("{} is on the portal.")), xe::path_to_utf8(file.stem()));
          } else {
            portal_message_ = error;
          }
          Show(Page::kPortal);
        }
      }
      if (portal_files_.size() > kPerPage) {
        ImGui::TextDisabled(GvT("Page %d of %d"), int(list_page_ + 1),
                            int((portal_files_.size() + kPerPage - 1) / kPerPage));
      }
    }
    Hint("LB / RB: page.  B: Back", scale);
  }

  void DrawPortalCreate(float scale) {
    Title("Make a New Figure", scale);
    hid::VirtualPortal* portal = GvPortal(emulator_);
    const auto& list = GvFigureList();
    if (!portal || list.empty()) {
      ImGui::TextDisabled("%s", GvT("The list of figures is missing."));
      Hint("B: Back", scale);
      return;
    }
    constexpr size_t kPerPage = 10;
    const size_t first = ListPage(list.size(), kPerPage);
    for (size_t i = first; i < std::min(first + kPerPage, list.size()); ++i) {
      const auto& entry = list[i];
      const std::string label = fmt::format("{}###gv_portal_new{}", entry.name, i);
      if (ImGui::Button(label.c_str(), button_)) {
        std::string error;
        const auto file = portal->CreateFigure(entry.id, entry.variant, entry.name, error);
        if (file.empty()) {
          portal_message_ = error;
        } else if (portal->Place(file, error) >= 0) {
          portal_message_ = fmt::format(fmt::runtime(GvT("{} is made and on the portal.")), xe::path_to_utf8(file.stem()));
        } else {
          portal_message_ = fmt::format(fmt::runtime(GvT("{} is made. {}")), xe::path_to_utf8(file.stem()), error);
        }
        Show(Page::kPortal);
      }
    }
    ImGui::TextDisabled(GvT("Page %d of %d"), int(list_page_ + 1), int((list.size() + kPerPage - 1) / kPerPage));
    Hint("A new figure starts at level 1, like a new toy.  LB / RB: page.  B: Back", scale);
  }

  // Game Vault: the Disney Infinity Base without the toy. Characters and power discs go on the player picked here,
  // play sets and hexagonal discs on the hexagon.
  void DrawBase(float scale) {
    Title("Infinity Base", scale);
    hid::VirtualPortal* portal = GvPortal(emulator_);
    if (!portal) {
      Show(Page::kMain);
      return;
    }
    auto& base = portal->infinity_base();
    bool any = false;
    for (int i = 0; i < hid::InfinityBase::kSlots; ++i) {
      const auto slot = base.GetSlot(i);
      if (!slot.present) continue;
      any = true;
      const std::string label = fmt::format(fmt::runtime(GvT("{}:  Take Off {}###gv_base_slot{}")), GvT(hid::InfinityBase::PadName(slot.pad)),
                                            slot.name, i);
      if (ImGui::Button(label.c_str(), button_)) {
        base.Remove(i);
        portal_message_ = fmt::format(fmt::runtime(GvT("{} is off the base.")), slot.name);
      }
    }
    if (!any) {
      ImGui::TextDisabled("%s", GvT("Nothing on the base."));
    }
    ImGui::Spacing();
    const std::string player = fmt::format(fmt::runtime(GvT("Place for: Player {}###gv_base_player")), base_player_ + 1);
    if (ImGui::Button(player.c_str(), button_)) {
      base_player_ ^= 1;
    }
    if (ImGui::Button(GvT("Put a Figure on the Base"), button_)) {
      portal_files_ = base.ListFigureFiles();
      list_page_ = 0;
      portal_message_.clear();
      Show(Page::kBasePlace);
    }
    if (ImGui::Button(GvT("Make a New Figure"), button_)) {
      list_page_ = 0;
      portal_message_.clear();
      Show(Page::kBaseKind);
    }
    if (ImGui::Button(GvT("Back"), button_)) {
      Show(Page::kMain);
    }
    if (!portal_message_.empty()) {
      ImGui::TextColored(ImVec4(0.45f, 0.75f, 1.0f, 1.0f), "%s", portal_message_.c_str());
    }
    Hint("Play sets go on the hexagon by themselves. B: Back", scale);
  }

  void DrawBasePlace(float scale) {
    Title("Put a Figure On", scale);
    hid::VirtualPortal* portal = GvPortal(emulator_);
    if (!portal) {
      Show(Page::kMain);
      return;
    }
    auto& base = portal->infinity_base();
    constexpr size_t kPerPage = 10;
    if (portal_files_.empty()) {
      ImGui::TextWrapped("%s", GvT("No figure files yet. Use \"Make a New Figure\" first."));
    } else {
      const size_t first = ListPage(portal_files_.size(), kPerPage);
      for (size_t i = first; i < std::min(first + kPerPage, portal_files_.size()); ++i) {
        const auto& file = portal_files_[i];
        const bool placed = base.IsPlaced(file);
        const std::string label = fmt::format("{}{}###gv_base_file{}", xe::path_to_utf8(file.stem()),
                                              placed ? "   (on the base)" : "", i);
        if (ImGui::Button(label.c_str(), button_) && !placed) {
          std::string error;
          portal_message_ = base.Place(file, base_player_, error) >= 0
                                ? fmt::format(fmt::runtime(GvT("{} is on the base.")), xe::path_to_utf8(file.stem()))
                                : error;
          Show(Page::kBase);
        }
      }
      if (portal_files_.size() > kPerPage) {
        ImGui::TextDisabled(GvT("Page %d of %d"), int(list_page_ + 1),
                            int((portal_files_.size() + kPerPage - 1) / kPerPage));
      }
    }
    Hint("LB / RB: page.  B: Back", scale);
  }

  void DrawBaseKind(float scale) {
    Title("Make a New Figure", scale);
    static constexpr struct {
      const char* name;
      hid::InfinityBase::Kind kind;
    } kKinds[] = {{"Characters", hid::InfinityBase::Kind::kCharacter},
                  {"Play Sets", hid::InfinityBase::Kind::kPlaySet},
                  {"Power Discs", hid::InfinityBase::Kind::kPowerDisc},
                  {"Hexagonal Discs", hid::InfinityBase::Kind::kHexDisc}};
    for (const auto& k : kKinds) {
      if (ImGui::Button(GvT(k.name), button_)) {
        base_list_.clear();
        for (const auto& e : GvInfinityList()) {
          if (hid::InfinityBase::KindOf(e.id) == k.kind) base_list_.push_back(e);
        }
        list_page_ = 0;
        Show(Page::kBaseCreate);
      }
    }
    Hint("B: Back", scale);
  }

  void DrawBaseCreate(float scale) {
    Title("Make a New Figure", scale);
    hid::VirtualPortal* portal = GvPortal(emulator_);
    const auto& list = base_list_;
    if (!portal || list.empty()) {
      ImGui::TextDisabled("%s", GvT("The list of figures is missing."));
      Hint("B: Back", scale);
      return;
    }
    auto& base = portal->infinity_base();
    constexpr size_t kPerPage = 10;
    const size_t first = ListPage(list.size(), kPerPage);
    for (size_t i = first; i < std::min(first + kPerPage, list.size()); ++i) {
      const auto& entry = list[i];
      const std::string label = fmt::format("{}###gv_base_new{}", entry.name, i);
      if (ImGui::Button(label.c_str(), button_)) {
        std::string error;
        const auto file = base.CreateFigure(entry.id, entry.series, entry.name, error);
        if (file.empty()) {
          portal_message_ = error;
        } else if (base.Place(file, base_player_, error) >= 0) {
          portal_message_ = fmt::format(fmt::runtime(GvT("{} is made and on the base.")), xe::path_to_utf8(file.stem()));
        } else {
          portal_message_ = fmt::format(fmt::runtime(GvT("{} is made. {}")), xe::path_to_utf8(file.stem()), error);
        }
        Show(Page::kBase);
      }
    }
    ImGui::TextDisabled(GvT("Page %d of %d"), int(list_page_ + 1), int((list.size() + kPerPage - 1) / kPerPage));
    Hint("A new figure starts at level 1, like a new toy.  LB / RB: page.  B: Back", scale);
  }

  Emulator* emulator_;
  GameMenuActions actions_;
  GameMenu** open_menu_;
  kernel::GuestScheduler* scheduler_ = nullptr;
  bool keeps_running_ = false;
  Page page_ = Page::kMain;
  int scale_pick_ = 1;
  std::vector<std::filesystem::path> portal_files_;
  std::string portal_message_;
  std::array<char, 16> gamertag_buf_{};
  std::string gamertag_message_;
  uint64_t account_pick_ = 0;
  std::string account_name_;
  std::array<char, 24> friend_buf_{};
  std::string online_message_;
  bool online_good_ = false, turn_off_ = false;
  std::vector<kernel::X_ONLINE_FRIEND> friends_;
  kernel::X_ONLINE_FRIEND friend_{};
  std::future<void> friends_sync_;
  std::chrono::steady_clock::time_point friends_at_{}, friends_read_{};
  bool typing_ = false;
  bool hold_guard_ = true;
  int base_player_ = 0;
  std::vector<GvInfinityEntry> base_list_;
  GvAchievementList achievements_;   // the running game's, read when the menu opens
  size_t list_page_ = 0;
  uint64_t frames_ = 0;
  uint64_t page_frame_ = 1;
  ImVec2 button_;
  bool done_ = false;
  std::function<void()> after_close_;
  bool from_game_ = false;   // opened by the game's own Friends button
  std::function<void()> closed_;
};

class GameVaultXeniaApp final : public ui::WindowedApp {
 public:
  static std::unique_ptr<ui::WindowedApp> Create(
      ui::WindowedAppContext& app_context) {
    return std::unique_ptr<ui::WindowedApp>(
        new GameVaultXeniaApp(app_context));
  }

  bool OnInitialize() override;

 protected:
  void OnDestroy() override;

 private:
  explicit GameVaultXeniaApp(ui::WindowedAppContext& app_context)
      : ui::WindowedApp(app_context, "xenia") {}

  static std::unique_ptr<apu::AudioSystem> CreateAudioSystem(
      cpu::Processor* processor);
  static std::unique_ptr<gpu::GraphicsSystem> CreateGraphicsSystem();
  static std::vector<std::unique_ptr<hid::InputDriver>> CreateInputDrivers(
      ui::Window* window);

  void EmulatorThread();
  // UI thread: the graphics system's frames go to the window (again after a
  // relaunch, which makes a new graphics system).
  void SetupPresenter();
  void ShutdownPresenter();
  // UI thread, every pass: Game Vault sent another game while one runs.
  void CompanionTick();
  // Game Vault: write the running game's achievements for Game Vault after |delay| (the window's thread does it).
  void GvAchievementsExportIn(std::chrono::steady_clock::duration delay) {
    ach_export_due_ = (std::chrono::steady_clock::now() + delay).time_since_epoch().count();
  }
  void GvAchievementsTick();
  void StartTitle(const std::filesystem::path& path);
  // The running game starts again (in-game menu), on its own thread.
  void RestartTitle(const char* why);

  std::unique_ptr<Emulator> emulator_;
  std::unique_ptr<ui::Window> window_;
  std::unique_ptr<ui::ImGuiDrawer> imgui_drawer_;
  std::unique_ptr<ui::ImmediateDrawer> immediate_drawer_;
  ui::Presenter* presenter_painting_ = nullptr;
  FpsOverlay* fps_overlay_ = nullptr;  // owned by the ImGui drawer
  GraphicsReadyOverlay* graphics_ready_ = nullptr;   // owned by the ImGui drawer (1.1.8.488)
  GameMenu* game_menu_ = nullptr;      // owned by the ImGui drawer, when open
  std::atomic<bool> emulator_ready_{false};
  std::atomic<bool> switching_{false};
  std::atomic<int64_t> ach_export_due_{0};   // steady clock count; 0: nothing to write
  std::filesystem::path current_path_;  // the game started last
  std::thread emulator_thread_;
};

std::unique_ptr<apu::AudioSystem> GameVaultXeniaApp::CreateAudioSystem(
    cpu::Processor* processor) {
  Factory<apu::AudioSystem, cpu::Processor*> factory;
  factory.Add<apu::xaudio2::XAudio2AudioSystem>("xaudio2");
  factory.Add<apu::nop::NopAudioSystem>("nop");
  return factory.Create(cvars::apu, processor);
}

// A game on several discs can have an install disc that cannot be played, only installed from (GTA V's):
// packages in \content\0000000000000000\<title>\00000002. They are copied once to where Xenia keeps
// DLC, and the game then starts from a disc with no packages, the one that is played. False when it cannot start.
static bool InstallDiscPackages(Emulator* emulator, std::filesystem::path& start) {
  const auto discs = xe::filesystem::GameVaultDiscs();
  if (discs.size() < 2) return true;
  auto* manager = emulator->kernel_state()->content_manager();
  struct Package {
    vfs::Entry* entry;
    std::filesystem::path dest;
  };
  std::vector<std::unique_ptr<vfs::Device>> devices;   // (the entries live in these)
  std::vector<Package> packages;
  std::vector<xe::filesystem::GameVaultDisc> no_packages;
  bool start_has_packages = false;
  for (const auto& disc : discs) {
    auto device = emulator->CreateVfsDevice(disc.path, fmt::format("\\Device\\GvDisc{}", disc.number));
    if (!device || !device->Initialize()) {
      XELOGE("Game Vault: disc {} could not be read", disc.number);
      continue;
    }
    size_t found = 0;
    if (auto* root = device->ResolvePath("\\content\\0000000000000000")) {
      for (const auto& title : root->children()) {
        const uint32_t title_id = uint32_t(std::strtoul(title->name().c_str(), nullptr, 16));
        for (const auto& type : title->children()) {
          if (std::strtoul(type->name().c_str(), nullptr, 16) != uint32_t(XContentType::kMarketplaceContent)) continue;
          const auto dir = manager->SharedPackageRoot(title_id, XContentType::kMarketplaceContent);
          for (const auto& package : type->children()) {
            if (package->attributes() & vfs::kFileAttributeDirectory) continue;
            packages.push_back({package.get(), dir / xe::to_path(package->name())});
            ++found;
          }
        }
      }
    }
    XELOGI("Game Vault: disc {} has {} packages to install", disc.number, found);
    if (found == 0) {
      no_packages.push_back(disc);
    } else if (disc.path == start) {
      start_has_packages = true;
    }
    devices.push_back(std::move(device));
  }
  // Started from a disc that is played: left alone. Its own menu installs the other disc when the player asks
  // (Forza's "Install Disc 2"), through the disc swap.
  if (!start_has_packages || no_packages.empty()) return true;
  uint64_t needed = 0;
  std::vector<Package> to_copy;
  for (const auto& p : packages) {
    std::error_code ec;
    const uint64_t have = std::filesystem::file_size(p.dest, ec);
    if (!ec && have == p.entry->size()) continue;   // in already
    to_copy.push_back(p);
    needed += p.entry->size();
  }
  if (!to_copy.empty()) {
    std::error_code ec;
    ec = xe::filesystem::CreateFolder(to_copy.front().dest.parent_path());
    const auto space = std::filesystem::space(to_copy.front().dest.parent_path(), ec);
    if (!ec && space.available < needed + (uint64_t(256) << 20)) {
      XELOGE("Game Vault: disc data needs {} bytes, {} free", needed, space.available);
      const std::string text =
          fmt::format("This game installs {:.1f} GB from its disc.\nThe console has {:.1f} GB free.\n"
                      "Free some space, then start it again.",
                      needed / 1073741824.0, space.available / 1073741824.0);
      if (auto* drawer = emulator->imgui_drawer()) {
        emulator->display_window()->app_context().CallInUIThread(
            [drawer, text]() { ui::ImGuiDialog::ShowMessageBox(drawer, "Not enough space", text); });
      }
      return false;
    }
    {
      std::lock_guard<std::mutex> lock(gv_addons_name_lock);
      gv_addons_title = GvT("Installing this game's data from its disc");
    }
    const uint64_t mb = 1 << 20;
    gv_addons_total = int(needed / mb) + 1;
    gv_addons_done = 0;
    uint64_t copied = 0;
    std::vector<uint8_t> buffer(4 << 20);
    for (const auto& p : to_copy) {
      XELOGI("Game Vault: installing {} from the disc, {} bytes", p.entry->name(), p.entry->size());
      // under another folder until it is whole: a package cut short must not count as installed
      const auto part = p.dest.parent_path().parent_path() / (p.dest.filename().string() + ".part");
      ec = xe::filesystem::CreateFolder(p.dest.parent_path());
      vfs::File* in = nullptr;
      bool ok = p.entry->Open(vfs::FileAccess::kFileReadData, &in) == X_STATUS_SUCCESS;
      FILE* out = ok ? xe::filesystem::OpenFile(part, "wb") : nullptr;
      ok = out != nullptr;
      for (size_t offset = 0; ok && offset < p.entry->size();) {
        const size_t want = std::min(buffer.size(), p.entry->size() - offset);
        size_t got = 0;
        ok = in->ReadSync(std::span<uint8_t>(buffer.data(), want), offset, &got) == X_STATUS_SUCCESS && got > 0 &&
             fwrite(buffer.data(), 1, got, out) == got;
        offset += got;
        copied += got;
        gv_addons_done = int(copied / mb);
        std::lock_guard<std::mutex> lock(gv_addons_name_lock);
        gv_addons_name = fmt::format("{:.1f} of {:.1f} GB", copied / 1073741824.0, needed / 1073741824.0);
      }
      if (out) ok = fclose(out) == 0 && ok;
      if (in) in->Destroy();
      if (ok) {
        std::filesystem::rename(part, p.dest, ec);
        ok = !ec;
      }
      if (!ok) {
        // the game's own message then says a disc read failed; this says why in the report
        XELOGE("Game Vault: {} could not be installed", p.entry->name());
        std::filesystem::remove(part, ec);
        break;
      }
    }
    gv_addons_total = 0;
    std::lock_guard<std::mutex> lock(gv_addons_name_lock);
    gv_addons_title.clear();
    gv_addons_name.clear();
  }
  start = no_packages.front().path;
  XELOGI("Game Vault: starting from disc {}, the disc that is played", no_packages.front().number);
  return true;
}

std::unique_ptr<gpu::GraphicsSystem> GameVaultXeniaApp::CreateGraphicsSystem() {
  // Direct3D 12 is the only graphics API of the Xbox's app runtime.
  Factory<gpu::GraphicsSystem> factory;
  factory.Add<gpu::d3d12::D3D12GraphicsSystem>("d3d12");
  return factory.Create(cvars::gpu);
}

std::vector<std::unique_ptr<hid::InputDriver>>
GameVaultXeniaApp::CreateInputDrivers(ui::Window* window) {
  std::vector<std::unique_ptr<hid::InputDriver>> drivers;
  Factory<hid::InputDriver, ui::Window*, size_t> factory;
  factory.Add("xinput", xe::hid::xinput::Create);
  for (auto& driver :
       factory.CreateAll(cvars::hid, window, kZOrderHidInput)) {
    if (XSUCCEEDED(driver->Setup())) {
      drivers.emplace_back(std::move(driver));
    }
  }
  return drivers;
}

}  // namespace app
}  // namespace xe
void GvShaderShareInstall();   // gv_shader_share.cc (global)
namespace xe {
namespace app {

// 12-30: what Xenia keeps in the console's 30 GB for every app when all else is on the games drive (GvUseDriveFor...).

// Windows' own cache of compiled shaders (AC\<guid>.dxcache, one file, 1.5 GB on the test console) only grows. It goes
// only on a console that gets full (over 1 GB with less than 10 GB free, over 300 MB with less than 3 GB): the next start
// of a game takes some seconds longer after it, which nobody should have for nothing. BEFORE the first Direct3D device.
// Xenia's own stored shaders stay, so the next start of a game builds the console's versions once more.
static void GvTrimWindowsShaderCache(const std::filesystem::path& storage_root) {
  std::error_code ec;
  uint64_t free_bytes = 0, total = 0;
  std::string how;
  if (!xe::filesystem::DriveSpace(storage_root, free_bytes, total, how)) return;
  const bool low = free_bytes < (3ull << 30);
  std::vector<std::filesystem::path> files;
  uint64_t bytes = 0;
  for (const auto& f : std::filesystem::directory_iterator(storage_root.parent_path() / "AC", ec)) {
    if (!f.is_regular_file(ec) || xe::path_to_utf8(f.path().filename()).find(".dxcache") == std::string::npos) continue;
    files.push_back(f.path());
    bytes += f.file_size(ec);
  }
  if (bytes < (low ? 300ull << 20 : 1ull << 30) || free_bytes >= (10ull << 30)) {
    if (bytes) XELOGI("Game Vault: Windows shader cache {} MB", bytes >> 20);
    return;
  }
  int gone = 0;
  for (const auto& f : files) gone += std::filesystem::remove(f, ec) ? 1 : 0;
  XELOGI("Game Vault: Windows shader cache of {} MB cleared ({} of {} files), {} MB were free", bytes >> 20, gone,
         files.size(), free_bytes >> 20);
}


bool GameVaultXeniaApp::OnInitialize() {
  Profiler::Initialize();
  Profiler::ThreadEnter("Main");

  // The app's LocalState (filesystem_win.cc: GetUserFolder on the Xbox).
  std::filesystem::path storage_root = cvars::storage_root;
  if (storage_root.empty()) {
    storage_root = xe::filesystem::GetUserFolder();
  }
  storage_root = std::filesystem::absolute(storage_root);
  config::SetupConfig(storage_root);
  XELOGI("Storage root: {}", storage_root);
  // the 360 game settings Game Vault writes for a game the player changed (read at title load, config.cc)
  if (const std::string games = UWP::GetPublisherGames(); !games.empty()) {
    config::gamevault_settings_folder = std::filesystem::path(xe::to_path(games)) / "xenia-config";
    // the in-game menu in Game Vault's language (vault\language.txt: en, pt, es, fr, de, it)
    std::ifstream lang_file(std::filesystem::path(xe::to_path(games)) / "vault" / "language.txt");
    std::string lang;
    if (lang_file >> lang) GvLangSetCode(lang);
    config::gamevault_language = lang;   // games left on Xenia's language follow it (config.cc)
    XELOGI("Game Vault: menu language {}", lang.empty() ? "en (Game Vault has not set one)" : lang);
  }
  // The unlock popup says where to see them all (the in-game menu, View + Menu)
  kernel::xam::ui::gv_translate = [](const char* english) { return GvT(english); };
  kernel::xam::gv_achievement_popup_title = GvT("Achievement unlocked  -  View + Menu: see all");

  std::filesystem::path content_root = cvars::content_root;
  if (content_root.empty()) {
    content_root = storage_root / "content";
  } else if (!content_root.is_absolute()) {
    content_root = storage_root / content_root;
  }
  XELOGI("Content root: {}", content_root);
  // Game Vault: saves come back after a reinstall, and are copied out while
  // Xenia runs
  UWP::SavesAtStart(content_root);

  std::filesystem::path cache_root = cvars::cache_root;
  if (cache_root.empty()) {
    cache_root = storage_root / "cache_host";
  } else if (!cache_root.is_absolute()) {
    cache_root = storage_root / cache_root;
  }
  XELOGI("Host cache root: {}", cache_root);
  XELOGI("Game Vault: Xenia Edge build {}", UWP::GetPackageVersion());
  GvTrimWindowsShaderCache(storage_root);
  ::GvShaderShareInstall();   // (gv_shader_share.cc) shared shader records from cdn.gamevault.fyi

  emulator_ =
      std::make_unique<Emulator>("", storage_root, content_root, cache_root);

  window_ = ui::Window::Create(app_context(), "Xenia", 1920, 1080);
  if (!window_ || !window_->Open()) {
    XELOGE("Failed to open the window");
    return false;
  }
  UWP::RegisterXeniaWindow(window_.get());
  imgui_drawer_ =
      std::make_unique<ui::ImGuiDrawer>(window_.get(), kZOrderImGui);

  emulator_thread_ = std::thread(&GameVaultXeniaApp::EmulatorThread, this);
  GvSetStateBuildTag(fmt::format("{}", UWP::GetPackageVersion()));
  new StateNote(imgui_drawer_.get());   // (owned by the drawer) the "State saved" line
  gv_state_leave = [this]() {
    app_context().CallInUIThread([this]() { UWP::ReturnToFrontend(imgui_drawer_.get()); });
  };
  xe::gv_app_memory_mb = []() -> uint64_t {
    return winrt::Windows::System::MemoryManager::AppMemoryUsage() >> 20;
  };
  if (cvars::gv_savestate_test) {
    // Test only: save and load states on a word in a file (no controller).
    XELOGI("Game Vault: save state test trigger is on");
    std::thread([this]() {
      const auto folder = std::filesystem::path(xe::to_path(UWP::GetLocalState()));
      const auto cmd_file = folder / "gv_savestate_cmd.txt";
      for (;;) {
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        std::error_code ec;
        if (!std::filesystem::exists(cmd_file, ec)) continue;
        std::string word;
        { std::ifstream in(cmd_file); in >> word; }
        std::filesystem::remove(cmd_file, ec);
        if (!emulator_ || !emulator_->is_title_open()) continue;
        if (word == "save" || word == "load") GvStateAction(emulator_.get(), word == "save", "test file");
        if (word == "giveup") GvStateGiveUp();   // the way out after a broken load, tried without one
        if (word == "restart") RestartTitle("test file");   // the in-process restart a game makes itself
      }
    }).detach();
  }
  return true;
}

void GameVaultXeniaApp::SetupPresenter() {
  auto* graphics = emulator_ ? emulator_->graphics_system() : nullptr;
  ui::Presenter* presenter = graphics ? graphics->presenter() : nullptr;
  if (presenter && presenter_painting_ == presenter) {
    return;
  }
  ShutdownPresenter();
  if (!presenter) {
    return;
  }
  window_->SetPresenter(presenter);
  presenter_painting_ = presenter;
  if (gv_requested_fsr) {
    // Game Vault's "Sharper picture (FSR)": AMD FSR 1 scales the game's picture to the screen (Xenia's own
    // postprocess_scaling_and_sharpening = "fsr", which only the desktop settings window sets)
    ui::Presenter::GuestOutputPaintConfig paint =
        presenter->GetGuestOutputPaintConfigFromUIThread();
    paint.SetEffect(ui::Presenter::GuestOutputPaintConfig::Effect::kFsr);
    if (gv_requested_fsr_pct > 0 && gv_requested_fsr_pct <= 100) {
      // strength: 100% = no sharpness reduction (sharpest), 10% = 1.8 stops (Xenia's default 0.2 = 90%)
      paint.SetFsrSharpnessReduction((100 - gv_requested_fsr_pct) / 50.0f);
      XELOGI("Game Vault: FSR strength {}%", gv_requested_fsr_pct);
    }
    presenter->SetGuestOutputPaintConfigFromUIThread(paint);
    XELOGI("Game Vault: Sharper picture (FSR) on");
  }
  immediate_drawer_ = graphics->provider()->CreateImmediateDrawer();
  if (immediate_drawer_) {
    immediate_drawer_->SetPresenter(presenter);
    imgui_drawer_->SetPresenterAndImmediateDrawer(presenter,
                                                  immediate_drawer_.get());
  }
}

void GameVaultXeniaApp::ShutdownPresenter() {
  imgui_drawer_->SetPresenterAndImmediateDrawer(nullptr, nullptr);
  immediate_drawer_.reset();
  if (window_) {
    window_->SetPresenter(nullptr);
  }
  presenter_painting_ = nullptr;
}

void GameVaultXeniaApp::StartTitle(const std::filesystem::path& path) {
  current_path_ = path;
  // The game Game Vault shared or a network game is there without a look at
  // the drive (a network game's stand-in path is on no drive at all).
  std::error_code ec;
  if (path.empty() || !(xe::filesystem::IsGameVaultFile(path) ||
                        std::filesystem::exists(path, ec))) {
    XELOGE("Game Vault: no game at {} (network game here: {}, shared or "
           "network file: {})",
           path, xe::filesystem::GetNetFile(path) != nullptr,
           xe::filesystem::IsGameVaultFile(path));
    app_context().CallInUIThread([this, path]() {
      ui::ImGuiDialog::ShowMessageBox(
          imgui_drawer_.get(), "Game not found",
          fmt::format("Xenia could not open {}", xe::path_to_utf8(path)));
    });
    return;
  }
  if (auto xam = emulator_->kernel_state()
                      ->GetKernelModule<kernel::xam::XamModule>("xam.xex")) {
    xam->loader_data().host_path = xe::path_to_utf8(path);
  }
  app_context().CallInUIThread([this]() {
    if (!fps_overlay_ && UWP::GetShowFps()) {
      fps_overlay_ = new FpsOverlay(imgui_drawer_.get(),
                                    [this]() { return presenter_painting_; },
                                    emulator_.get());
    }
    if (fps_overlay_) {
      fps_overlay_->set_shown(UWP::GetShowFps());
    }
    // 1.1.8.488: the graphics counter, for every game start
    if (!graphics_ready_) graphics_ready_ = new GraphicsReadyOverlay(imgui_drawer_.get());
    else graphics_ready_->Restart();
  });
  XELOGI("Game Vault: starting {} (frame rate shown: {})", path,
         UWP::GetShowFps());
  // signed in, as on a real console (games otherwise stop at "You are not
  // signed in" and can't save)
  UWP::EnsureProfile(emulator_.get());
  const X_STATUS result = emulator_->LaunchPath(path);
  if (XFAILED(result)) {
    XELOGE("Game Vault: starting {} failed: {:08X}", path, result);
    // said on screen, not a black screen the player can only wonder about
    app_context().CallInUIThread([this, path]() {
      ui::ImGuiDialog::ShowMessageBox(
          imgui_drawer_.get(), "This game could not be started",
          fmt::format("Xenia could not read {}.\nHold View + Menu to go back to Game Vault.",
                      xe::path_to_utf8(path.filename())));
    });
  }
}

// Game Vault: the game's "Resolution scale" from the start link (App.cpp, scale=), set where the graphics are made:
// at the first start and at each relaunch. Xenia reads the scale only then, before the game's own settings file is
// read, so a per-game scale in that file did nothing (stevejames 2026-11-01). Without one: Xenia's own setting.
// Xenia's own scale (its config), for a game Game Vault sends no scale with. The in-game menu changes it too
// (krauser985 11-02: a scale picked there went back to the old one at the next game).
static int gv_base_scale_x = -1, gv_base_scale_y = -1;
// What the graphics were made with. Xenia reads the setting only then, so a new choice waits for the next start.
static int gv_drawing_scale = 1;
static int GvDrawingScale() { return gv_drawing_scale; }
void GvSetBaseScale(int scale) {
  gv_base_scale_x = gv_base_scale_y = scale;
}
// The in-game menu's choice for a game Game Vault gives a scale of its own: the link would otherwise win and take it
// back at the next start ("the resolution resets"). LocalState\\gv_menu_scale.txt, lines of "<title hex> <link's scale>
// <menu's scale>"; a line counts only while the link still asks for that scale, so changing the game's setting in Game
// Vault afterwards wins over it.
static std::filesystem::path GvMenuScaleFile() {
  return std::filesystem::path(xe::to_path(UWP::GetLocalState())) / "gv_menu_scale.txt";
}
static int GvMenuScaleFor(uint32_t title, int link_scale) {
  std::ifstream file(GvMenuScaleFile());
  uint32_t t;
  int link, pick;
  while (file >> std::hex >> t >> std::dec >> link >> pick) {
    if (t == title && link == link_scale && pick >= 1 && pick <= 3) return pick;
  }
  return 0;
}
static void GvRememberMenuScale(uint32_t title, int link_scale, int pick) {
  std::vector<std::array<uint32_t, 3>> lines;
  {
    std::ifstream file(GvMenuScaleFile());
    uint32_t t;
    int link, old;
    while (file >> std::hex >> t >> std::dec >> link >> old) {
      if (t != title) lines.push_back({t, uint32_t(link), uint32_t(old)});
    }
  }
  lines.push_back({title, uint32_t(link_scale), uint32_t(pick)});
  std::ofstream file(GvMenuScaleFile(), std::ios::trunc);
  for (const auto& l : lines) {
    file << fmt::format("{:08X} {} {}\n", l[0], l[1], l[2]);
  }
  // The player chose: an out-of-memory cap for this game (gv_scale_cap.txt) no longer applies
  const auto caps_path = std::filesystem::path(xe::to_path(UWP::GetLocalState())) / "gv_scale_cap.txt";
  std::vector<std::pair<uint32_t, int>> caps;
  {
    std::ifstream caps_in(caps_path);
    uint32_t t;
    int cap;
    while (caps_in >> std::hex >> t >> std::dec >> cap) {
      if (t != title) caps.push_back({t, cap});
    }
  }
  std::ofstream caps_out(caps_path, std::ios::trunc);
  for (const auto& c : caps) {
    caps_out << fmt::format("{:08X} {}\n", c.first, c.second);
  }
}
void GvApplyGameScale() {
  // The game was at the memory limit and Xenia was gone without a normal leave: one size lower, as after a crash.
  static bool gv_risk_read = false;
  if (!std::exchange(gv_risk_read, true)) {
    const auto local = std::filesystem::path(xe::to_path(UWP::GetLocalState()));
    std::ifstream risk(local / "gv_scale_risk.txt");
    std::string line;
    if (risk && std::getline(risk, line) && !line.empty()) {
      std::ofstream(local / "gv_scale_cap.txt", std::ios::app) << line << "\n";
      XELOGI("Game Vault: the last game was closed at the memory limit, it draws one size lower from now on");
    }
    risk.close();
    std::error_code ec;
    std::filesystem::remove(local / "gv_scale_risk.txt", ec);
  }
  int& base_x = gv_base_scale_x;
  int& base_y = gv_base_scale_y;
  if (base_x < 0) {
    base_x = cvars::draw_resolution_scale_x;
    base_y = cvars::draw_resolution_scale_y;
  }
  int want = gv_requested_scale;
  const int menu = want ? GvMenuScaleFor(gv_requested_title, want) : 0;
  if (menu) want = menu;
  cvars::draw_resolution_scale_x = want ? want : base_x;
  cvars::draw_resolution_scale_y = want ? want : base_y;
  // Games that cannot draw above a scale: the highest one they work at is used instead. WWE 2K14 at 3x (owner
  // console 2026-11-09): its loading screen asks for render targets the GPU cannot make (280x2344 4xMSAA depth and
  // more, "Failed to create ... render target"), stays on that screen, memory climbs to ~5 GB and Xenia closes;
  // at 2x it plays (53-58 fps).
  static const struct {
    uint32_t title;
    int max_scale;
  } kMaxScale[] = {
      {0x545408B2, 2},   // WWE 2K14
      {0x4D53084D, 2},   // Forza Motorsport 3: 4.8 GB and locked up at 3x (2026-11-09)
      {0x42560832, 1},   // Disney Infinity 3.0: 5.1 of 5.1 GB at 2x when the 3D starts, black picture (2026-11-30)
  };
  for (const auto& m : kMaxScale) {
    if (gv_requested_title == m.title && int(cvars::draw_resolution_scale_x) > m.max_scale) {
      XELOGI("Game Vault: resolution scale {}x is too high for this game, {}x instead",
             cvars::draw_resolution_scale_x, m.max_scale);
      cvars::draw_resolution_scale_x = std::min(int(cvars::draw_resolution_scale_x), m.max_scale);
      cvars::draw_resolution_scale_y = std::min(int(cvars::draw_resolution_scale_y), m.max_scale);
    }
  }
  // Game Vault: a game that crashed out of GPU memory above 1x before (spartan_trace.h, gv_scale_cap.txt)
  if (gv_requested_title && int(cvars::draw_resolution_scale_x) > 1) {
    std::ifstream caps(std::filesystem::path(xe::to_path(UWP::GetLocalState())) / "gv_scale_cap.txt");
    uint32_t t;
    int cap, lowest = 0;
    while (caps >> std::hex >> t >> std::dec >> cap) {
      if (t == gv_requested_title && cap >= 1 && cap <= 3 && (!lowest || cap < lowest)) lowest = cap;
    }
    if (lowest && int(cvars::draw_resolution_scale_x) > lowest) {
      XELOGI("Game Vault: this game ran out of graphics memory at a higher scale before, {}x instead of {}x "
             "(gv_scale_cap.txt; picking a scale in the in-game menu clears it)",
             lowest, cvars::draw_resolution_scale_x);
      cvars::draw_resolution_scale_x = std::min(int(cvars::draw_resolution_scale_x), lowest);
      cvars::draw_resolution_scale_y = std::min(int(cvars::draw_resolution_scale_y), lowest);
    }
  }
  gv_drawing_scale = std::max(1, int(cvars::draw_resolution_scale_x));
  spartan::SetDrawingScale(gv_requested_title, gv_drawing_scale);
  XELOGI("Game Vault: resolution scale {}x{}{}", cvars::draw_resolution_scale_x, cvars::draw_resolution_scale_y,
         menu ? " (picked in the in-game menu)" : want ? " (the game's setting in Game Vault)" : "");
}

void GameVaultXeniaApp::EmulatorThread() {
  xe::threading::set_name("Emulator");
  Profiler::ThreadEnter("Emulator");

  // Game Vault: the game's own settings (its file in Game Vault's folder, else the built-in ones) are loaded
  // again when its program loads, but some are read only once, while the graphics start (the depth settings
  // Spider-Man 4's shadows need, 2026-11-16): Game Vault names the game in the link, so they are loaded now too.
  if (gv_requested_title) {
    config::LoadGameConfig(fmt::format("{:08X}", gv_requested_title), false);
    XELOGI("Game Vault: settings for {:08X} loaded before the graphics start", gv_requested_title);
  }
  GvApplyGameScale();
  X_STATUS result =
      emulator_->Setup(window_.get(), imgui_drawer_.get(), true,
                       CreateAudioSystem, CreateGraphicsSystem,
                       CreateInputDrivers);
  if (XSUCCEEDED(result)) {
    result = emulator_->SetupSubsystems();
  }
  if (XFAILED(result)) {
    XELOGE("Failed to set up the emulator: {:08X}", result);
    app_context().RequestDeferredQuit();
    return;
  }
  // The hard drive's cache partitions and the other standard drives, as
  // Edge's xenia_main.cc does (GTA IV streams the city through cache:).
  emulator_->MountStandardDrives();
  // Spartan trackers (PSYCHOsmurf / Spartan Test): start line, crash handler, memory and audio watch
  spartan::StartTrackers(emulator_.get());
  app_context().CallInUIThread([]() { spartan::WatchAppLeaving(); });
  if (gv_started_lower) {
    gv_started_lower = false;
    app_context().CallInUIThread([this]() {
      new ui::HostNotificationWindow(imgui_drawer_.get(), "Picture Size Lowered",
                                     fmt::format("This game ran out of memory, so it now runs at {}x", gv_drawing_scale), 0);
    });
  }

  // A relaunch makes a new graphics system: its frames go to the window again.
  // Edge binds controllers to the game's player slots only when a driver
  // reports devices (SDL does on hotplug); XInput doesn't, so ask for it now
  // and after each relaunch (new input drivers). Without it the game asks to
  // reconnect the controller.
  emulator_->input_system()->NotifyDevicesChanged();
  {
    // What the controllers look like to the game (a game that sees none asks
    // to reconnect the controller).
    auto* input = emulator_->input_system();
    auto lock = input->lock();
    for (uint32_t slot = 0; slot < 4; ++slot) {
      hid::X_INPUT_CAPABILITIES caps = {};
      const X_RESULT r = input->GetCapabilities(slot, 1, &caps);
      XELOGI("Game Vault: controllers: {} driver(s), player {}: {} device(s) "
             "bound, capabilities {:08X}",
             input->driver_count(), slot + 1,
             input->GetSlotBindings(slot).size(), r);
    }
  }
  // Game Vault: the toy-free Skylanders portal, only while a Skylanders game runs. Figures live in the shared
  // folder all Game Vault apps can reach (games\skylanders), else in this app's LocalState.
  if (hid::VirtualPortal* portal = GvPortal(emulator_.get())) {
    const std::string shared = UWP::GetPublisherGames();
    portal->SetFigureFolder(!shared.empty() ? xe::to_path(shared) / "skylanders"
                                            : xe::to_path(UWP::GetLocalState()) / "skylanders");
    portal->infinity_base().SetFigureFolder(!shared.empty() ? xe::to_path(shared) / "infinity"
                                                            : xe::to_path(UWP::GetLocalState()) / "infinity");
    portal->SetLogFile(xe::to_path(UWP::GetLocalState()) / "gv_portal.log");
  }
  emulator_->on_launch.AddListener([this](auto, const std::string_view title_name) {
    if (hid::VirtualPortal* portal = GvPortal(emulator_.get())) {
      std::string name(title_name);
      std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) { return char(std::tolower(c)); });
      const bool skylanders = name.find("skylander") != std::string::npos;
      if (!skylanders) portal->RemoveAll();
      portal->SetEnabled(skylanders);
      const bool infinity = name.find("disney infinity") != std::string::npos;
      if (!infinity) portal->infinity_base().RemoveAll();
      portal->SetInfinity(infinity);
    }
    spartan::TakeAdapter(emulator_.get());
    // Game Vault's game page shows this game's achievements: the list is written once the profile has the game
    GvAchievementsExportIn(std::chrono::seconds(20));
    app_context().CallInUIThread([this]() { SetupPresenter(); });
    emulator_->input_system()->NotifyDevicesChanged();
  });
  // An unlock (game thread): the file is written a moment later on the window's thread
  kernel::xam::gv_on_achievement_unlocked = [this](uint64_t, uint32_t) {
    GvAchievementsExportIn(std::chrono::seconds(2));
  };
  emulator_->on_before_shutdown.AddListener([this]() {
    spartan::DropAdapter();
    app_context().CallInUIThreadSynchronous([this]() { ShutdownPresenter(); });
  });
  // The game quit to the dashboard: back to Game Vault.
  emulator_->set_on_exit_to_dashboard([this]() {
    app_context().CallInUIThread([]() { UWP::RequestQuit(); });
    // true: the game thread parks. Going on to TerminateTitle ended Xenia before the link back was sent (Dev Home).
    return true;
  });

  app_context().CallInUIThreadSynchronous([this]() {
    SetupPresenter();
    UWP::RegisterInputSystem(emulator_->input_system());
    UWP::SetCompanionTick([this]() { CompanionTick(); });
    // ImGui reads the controller for the in-game menu
    imgui_drawer_->LoadInputSystem(emulator_->input_system());
    // Menu + LB + RB held 2 s: back to Game Vault, as the in-game menu's Back to Game Vault
    UWP::SetHostLeaveAction([this]() { UWP::ReturnToFrontend(imgui_drawer_.get()); });
    // View + Menu held: the in-game menu (Game Vault when no game runs).
    auto open_menu = [this]() {
      if (game_menu_) {
        return;
      }
      if (!emulator_->is_title_open() || switching_) {
        UWP::ReturnToFrontend(imgui_drawer_.get());
        return;
      }
      GameMenuActions actions;
      actions.fps_changed = [this]() {
        if (!fps_overlay_ && UWP::GetShowFps()) {
          fps_overlay_ = new FpsOverlay(
              imgui_drawer_.get(), [this]() { return presenter_painting_; },
              emulator_.get());
        }
        if (fps_overlay_) {
          fps_overlay_->set_shown(UWP::GetShowFps());
        }
      };
      actions.restart = [this]() { RestartTitle("restart"); };
      actions.leave = [this]() { UWP::ReturnToFrontend(imgui_drawer_.get()); };
      actions.clear_shaders = [this]() {
        gpu::RequestShaderStorageClear(emulator_->game_config_title_id());
        RestartTitle("shader cache cleared");
      };
      actions.set_smooth = [](bool on) {
        if (!cvar::ConfigVars) return;
        auto it = cvar::ConfigVars->find("gv_smooth_motion");
        if (it == cvar::ConfigVars->end()) return;
        if (auto* var = dynamic_cast<cvar::ConfigVar<bool>*>(it->second)) var->OverrideConfigValue(on);
        config::SaveConfig();
        XELOGI("Game Vault: in-game menu: smooth motion {}", on ? "on" : "off");
      };
      actions.set_voices = [](bool on) {
        if (!cvar::ConfigVars) return;
        auto it = cvar::ConfigVars->find("gv_louder_voices");
        if (it == cvar::ConfigVars->end()) return;
        if (auto* var = dynamic_cast<cvar::ConfigVar<bool>*>(it->second)) var->OverrideConfigValue(on);
        config::SaveConfig();
        XELOGI("Game Vault: in-game menu: louder voices {}", on ? "on" : "off");
      };
      actions.set_scale = [this](int scale, bool restart_now) {
        // Saved as Xenia's own setting: a plain assignment changed only the live value, and SaveConfig wrote the
        // old one back, so the choice was gone at Xenia's next start (krauser985 11-02: "it fails again").
        for (const char* name : {"draw_resolution_scale_x", "draw_resolution_scale_y"}) {
          if (!cvar::ConfigVars) break;
          auto it = cvar::ConfigVars->find(name);
          if (it == cvar::ConfigVars->end()) continue;
          if (auto* var = dynamic_cast<cvar::ConfigVar<int32_t>*>(it->second)) {
            var->OverrideConfigValue(scale);
          }
        }
        cvars::draw_resolution_scale_x = scale;
        cvars::draw_resolution_scale_y = scale;
        GvSetBaseScale(scale);
        config::SaveConfig();
        if (gv_requested_scale) {
          GvRememberMenuScale(gv_requested_title, gv_requested_scale, scale);
        }
        XELOGI("Game Vault: in-game menu: resolution scale {}x (Xenia's own, for every game)", scale);
        // The game no longer starts over by itself (PSYCHOsmurfZA 11-06). Changing it live was tried: the game goes on,
        // but images it made on the GPU at loading are lost and the picture stays corrupted (MW3).
        if (restart_now) {
          RestartTitle("resolution scale");
        }
      };
      actions.save_state = [this](bool save) {
        // Off the window's thread: a save takes a couple of seconds.
        std::thread([this, save]() { GvStateAction(emulator_.get(), save, "in-game menu"); }).detach();
      };
      new GameMenu(imgui_drawer_.get(), emulator_.get(), std::move(actions),
                   &game_menu_);
    };
    UWP::SetHostGuideAction(open_menu);
    ui::gv_game_stopped = [this]() {
      if (GameStoppedBox::shown() || switching_) return;
      new GameStoppedBox(
          imgui_drawer_.get(),
          [this]() { app_context().CallInUIThreadDeferred([this]() { RestartTitle("restart after the game stopped"); }); },
          [this]() { UWP::ReturnToFrontend(imgui_drawer_.get()); });
    };
    kernel::xam::gv_open_page = [this, open_menu](kernel::xam::GvPage page, std::function<void()> closed) {
      return app_context().CallInUIThread([this, open_menu, page, closed]() {
        if (game_menu_ || !emulator_->is_title_open() || switching_) {
          closed();
          return;
        }
        open_menu();
        if (game_menu_) {
          game_menu_->ShowForGame(page, closed);
        } else {
          closed();
        }
      });
    };
  });
  // Title updates and DLC Game Vault found on the USB drive: after the presenter is up, so the progress shows
  // instead of a black screen
  gv_addons_busy = true;
  app_context().CallInUIThread([this]() { new AddOnProgress(imgui_drawer_.get()); });
  // Opened with no game (a new install has to be opened once from Dev Home before Game Vault can see it): nothing is
  // installed now, or the player waits for every game's add-ons on a screen meant to say "open it once".
  if (!cvars::target.empty() || UWP::HasGamePath()) {
    GvUseDrivePackages(emulator_.get());
    GvUseDriveForSavesAndShaders(emulator_.get());
    InstallGameVaultAddOns(emulator_.get());
  }
  std::filesystem::path game_vault_start;
  bool disc_data_ok = true;
  if (cvars::target.empty() && UWP::HasGamePath()) {
    game_vault_start = std::filesystem::u8path(UWP::ConsumeGamePath());
    disc_data_ok = InstallDiscPackages(emulator_.get(), game_vault_start);
  }
  if (!cvars::target.empty() || UWP::HasGamePath() || !game_vault_start.empty()) GvApplyAddOnSwitches(emulator_.get());
  gv_addons_busy = false;
  emulator_ready_ = true;

  if (!cvars::target.empty()) {
    UWP::ConsumeGamePath();
    StartTitle(cvars::target);
  } else if (!game_vault_start.empty()) {
    if (disc_data_ok) StartTitle(game_vault_start);
  } else {
    app_context().CallInUIThread([this]() {
      new NoGameMessage(imgui_drawer_.get(), emulator_.get());
    });
  }

  if (cvars::gv_profile_ms > 0) {
    std::thread([this]() {
      CpuSampler(emulator_.get()).Run(cvars::gv_profile_ms);
    }).detach();
  }

  // Game Vault: gv_dips.log. Each second under 52 fps gets a line saying what the emulator was doing then, and every
  // 30 s a line with the same numbers averaged over the good seconds to compare with.
  std::thread([this]() {
    namespace gp = xe::gv_perf;
    LoadMeter load(emulator_.get());
    uint64_t last = 0, seconds = 0;
    auto last_time = std::chrono::steady_clock::now();
    struct Row {
      double fps = 0, cpu = 0, gpu = 0, net_ms = 0, net_max = 0, tex_ms = 0, tex_max = 0, up_ms = 0, up_mb = 0;
      double drive_ms = 0, drive_max = 0;
      uint64_t drive = 0;
      double frame_max = 0;
      uint64_t frames25 = 0, frames50 = 0;
      uint64_t net = 0, tex = 0, draws = 0, skipped = 0, queued = 0, tex_made = 0, tex_gone = 0, up_count = 0;
      double stage[8] = {};
      uint64_t now_count = 0;
      double now_ms = 0;
      uint64_t jit = 0;
      double jit_ms = 0;
    } good;
    uint64_t jit_count_seen = 0, jit_us_seen = 0;
    uint64_t good_seconds = 0, last_tsc = __rdtsc();
    const auto path = std::filesystem::path(xe::to_path(UWP::GetLocalState())) / "gv_dips.log";
    std::ofstream(path, std::ios::trunc) << "Game Vault dip log: each second under 52 fps, then the average of the good seconds\n";
    const auto write = [&path](const char* what, uint64_t second, const Row& r, const std::string& cpus) {
      std::error_code ec;
      if (std::filesystem::file_size(path, ec) > (1u << 20)) return;
      std::ofstream(path, std::ios::app) << fmt::format(
          "{} {:5}s fps {:4.1f} frame longest {:3.0f} ms, over 25 ms {}, over 50 ms {} | cpu {:3.0f}% gpu-thread {:3.0f}% | disc {} reads {:.0f} ms, longest {:.0f} | drive {} reads {:.0f} ms, longest {:.0f} | textures {} "
          "{:.0f} ms, longest {:.0f} | uploads {:.1f} MB {:.1f} ms | draws {} skipped {} generic {} | new pipelines {} built now {} {:.0f} ms, not waited for {}, built in background {}, left {} | cpus {} | "
          "draw ms: setup {:.0f} prim {:.0f} rt {:.0f} pipe {:.0f} tex {:.0f} state {:.0f} bind+vfetch {:.0f} memexport+rest {:.0f} | "
          "texcache {} held {} MB, made {} (reused {}) destroyed {}, waits for the upload thread {} {:.0f} ms | memory: faults {} locked requests {} uploads {} | "
          "network pieces: on demand {} ahead {} used {} waited {} | code translated {} {:.0f} ms\n",
          what, second, r.fps, r.frame_max, r.frames25, r.frames50, r.cpu, r.gpu, r.net, r.net_ms, r.net_max, r.drive, r.drive_ms, r.drive_max, r.tex, r.tex_ms, r.tex_max, r.up_mb, r.up_ms,
          r.draws, r.skipped, gp::draws_generic.exchange(0), r.queued, r.now_count, r.now_ms, gp::pipelines_not_waited.exchange(0), gp::pipelines_built.exchange(0), gp::pipelines_left.load(), cpus, r.stage[0], r.stage[1], r.stage[2], r.stage[3], r.stage[4], r.stage[5],
          r.stage[6], r.stage[7], gp::tex_count.load(), gp::tex_mb.load(), r.tex_made, gp::tex_reused.exchange(0), r.tex_gone, gp::upload_wait.count.exchange(0), gp::upload_wait.us.exchange(0) / 1000.0, gp::mem_faults.exchange(0), gp::mem_slow_requests.exchange(0), r.up_count,
          gp::net_demand.exchange(0), gp::net_ahead.exchange(0), gp::net_ahead_used.exchange(0), gp::net_ahead_waits.exchange(0), r.jit, r.jit_ms);
    };
    const auto hitch_path = std::filesystem::path(xe::to_path(UWP::GetLocalState())) / "gv_hitches.log";
    std::ofstream(hitch_path, std::ios::trunc)
        << "at_ms long_ms | idle commands waitregmem awaitgpu query pipeline texture upload swap (ms) | built n ms "
           "waited n ms | files n ms | code n ms | gpu thread on a core ms\n";
    uint64_t hitches_seen = 0;
    for (;;) {
      std::this_thread::sleep_for(std::chrono::seconds(1));
      if (const uint64_t n = gp::hitches_written.load(std::memory_order_acquire); n != hitches_seen) {
        std::error_code ec;
        if (std::filesystem::file_size(hitch_path, ec) < (1u << 20)) {
          std::ofstream out(hitch_path, std::ios::app);
          for (uint64_t i = std::max(hitches_seen, n > 200 ? n - 200 : 0); i < n; ++i) {
            const gp::Hitch& h = gp::hitches[i & 255];
            out << fmt::format("{} {} |", h.at_ms, h.us / 1000);
            for (int p = 1; p < 10; ++p) out << ' ' << h.phase_us[p] / 1000;
            out << fmt::format(" | {} {} {} {} | {} {} | {} {} | {}\n", h.built_now, h.built_now_us / 1000, h.waited,
                               h.waited_us / 1000, h.files, h.files_us / 1000, h.jit, h.jit_us / 1000, h.cpu_us / 1000);
          }
        }
        hitches_seen = n;
      }
      auto* presenter = presenter_painting_;
      if (!presenter || !emulator_->is_title_open()) {
        last = 0;
        continue;
      }
      const uint64_t frames = presenter->guest_output_refresh_count();
      const auto now = std::chrono::steady_clock::now();
      const double secs = std::chrono::duration<double>(now - last_time).count();
      Row r;
      double memory_mb;
      load.Sample(&r.cpu, &r.gpu, &memory_mb);
      r.net = gp::net_read.count.exchange(0);
      r.net_ms = gp::net_read.us.exchange(0) / 1000.0;
      r.net_max = gp::net_read.max_us.exchange(0) / 1000.0;
      r.frame_max = gp::frame_max_us.exchange(0) / 1000.0;
      r.frames25 = gp::frames_over_25.exchange(0);
      r.frames50 = gp::frames_over_50.exchange(0);
      r.drive = gp::drive_read.count.exchange(0);
      r.drive_ms = gp::drive_read.us.exchange(0) / 1000.0;
      r.drive_max = gp::drive_read.max_us.exchange(0) / 1000.0;
      r.tex = gp::texture_load.count.exchange(0);
      r.tex_ms = gp::texture_load.us.exchange(0) / 1000.0;
      r.tex_max = gp::texture_load.max_us.exchange(0) / 1000.0;
      r.up_count = gp::memory_upload.count.exchange(0);
      gp::memory_upload.max_us.exchange(0);
      r.up_ms = gp::memory_upload.us.exchange(0) / 1000.0;
      r.up_mb = gp::upload_bytes.exchange(0) / 1048576.0;
      r.draws = gp::draws.exchange(0);
      r.tex_made = gp::tex_created.exchange(0);
      r.tex_gone = gp::tex_destroyed.exchange(0);
      r.skipped = gp::draws_skipped.exchange(0);
      r.queued = gp::pipelines_queued.exchange(0);
      r.now_count = gp::pipeline_now.count.exchange(0);
      r.now_ms = gp::pipeline_now.us.exchange(0) / 1000.0;
      gp::pipeline_now.max_us.exchange(0);
      {
        const uint64_t jit_count = gp::jit_compile.count.load(), jit_us = gp::jit_compile.us.load();
        r.jit = jit_count - jit_count_seen, r.jit_ms = (jit_us - jit_us_seen) / 1000.0;
        jit_count_seen = jit_count, jit_us_seen = jit_us;
      }
      const uint64_t tsc = __rdtsc();
      const double ticks_per_ms = secs > 0 ? double(tsc - last_tsc) / (secs * 1000.0) : 1.0;
      last_tsc = tsc;
      for (int i = 0; i < 8; ++i) {
        r.stage[i] = gp::draw_stage[i].exchange(0) / ticks_per_ms;
      }
      if (last && frames >= last && secs > 0) {
        ++seconds;
        r.fps = double(frames - last) / secs;
        if (r.fps < 52 || r.frame_max > 50) {
          write(r.fps < 52 ? "DIP " : "HITCH", seconds, r, load.PerCpu());
        } else {
          ++good_seconds;
          good.fps += r.fps, good.cpu += r.cpu, good.gpu += r.gpu, good.net_ms += r.net_ms, good.tex_ms += r.tex_ms;
          good.frames25 += r.frames25, good.frames50 += r.frames50, good.frame_max = std::max(good.frame_max, r.frame_max);
          good.drive += r.drive, good.drive_ms += r.drive_ms, good.drive_max = std::max(good.drive_max, r.drive_max);
          good.up_ms += r.up_ms, good.up_mb += r.up_mb, good.net += r.net, good.tex += r.tex, good.draws += r.draws;
          good.skipped += r.skipped, good.queued += r.queued;
          good.now_count += r.now_count, good.now_ms += r.now_ms;
          good.jit += r.jit, good.jit_ms += r.jit_ms;
          good.net_max = std::max(good.net_max, r.net_max), good.tex_max = std::max(good.tex_max, r.tex_max);
          for (int i = 0; i < 8; ++i) good.stage[i] += r.stage[i];
        }
        if (seconds % 30 == 0 && good_seconds) {
          Row a = good;
          const double n = double(good_seconds);
          a.drive = uint64_t(a.drive / n), a.drive_ms /= n;
          a.fps /= n, a.cpu /= n, a.gpu /= n, a.net_ms /= n, a.tex_ms /= n, a.up_ms /= n, a.up_mb /= n;
          a.net = uint64_t(a.net / n), a.tex = uint64_t(a.tex / n), a.draws = uint64_t(a.draws / n);
          a.skipped = uint64_t(a.skipped / n), a.queued = uint64_t(a.queued / n);
          a.now_count = uint64_t(a.now_count / n), a.now_ms /= n;
          a.jit = uint64_t(a.jit / n), a.jit_ms /= n;
          for (int i = 0; i < 8; ++i) a.stage[i] /= n;
          write("good", seconds, a, std::to_string(good_seconds) + " seconds");
          good = Row{};
          good_seconds = 0;
        }
      }
      last = frames;
      last_time = now;
    }
  }).detach();

  // Game Vault test: disk speed of the save folder (LocalState\content), only when LocalState\gv_fs_test.txt is there
  // (MW3 autosave: making a save folder took 1.6 s, moving one 1.9 s). Each step's time goes to the log.
  std::thread([]() {
    namespace fs = std::filesystem;
    const fs::path local = fs::path(xe::to_path(UWP::GetLocalState()));
    std::error_code ec;
    if (!fs::exists(local / "gv_fs_test.txt", ec)) return;
    fs::remove(local / "gv_fs_test.txt", ec);
    for (const fs::path& base : {local / "content" / "gv_fs_test", local / "gv_fs_test", fs::path(xe::to_path(UWP::GetLocalCache())) / "gv_fs_test"}) {
      fs::remove_all(base, ec);
      std::string line;
      auto step = [&](const char* name, auto fn) {
        const auto t0 = std::chrono::steady_clock::now();
        std::error_code e;
        fn(e);
        line += fmt::format(" {} {:.1f}{}", name,
                            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count(),
                            e ? "!" : "");
      };
      step("mkdir", [&](std::error_code& e) { fs::create_directories(base / "a", e); });
      step("mkdir2", [&](std::error_code& e) { fs::create_directory(base / "b", e); });
      step("mkdirFast", [&](std::error_code& e) { e = xe::filesystem::CreateFolder(base / "d" / "e" / "f"); });
      step("write", [&](std::error_code& e) {
        FILE* f = xe::filesystem::OpenFile(base / "a" / "save.dat", "wb");
        if (!f) { e = std::make_error_code(std::errc::io_error); return; }
        std::vector<uint8_t> data(256 * 1024, 7);
        fwrite(data.data(), 1, data.size(), f);
        fclose(f);
      });
      step("exists", [&](std::error_code& e) { fs::exists(base / "a" / "save.dat", e); });
      step("list", [&](std::error_code& e) { for (auto& x : fs::directory_iterator(base / "a", e)) (void)x; });
      step("renamefile", [&](std::error_code& e) { fs::rename(base / "a" / "save.dat", base / "b" / "save.dat", e); });
      step("renamedir", [&](std::error_code& e) { fs::rename(base / "a", base / "c", e); });
      step("equivalent", [&](std::error_code& e) { fs::equivalent(base / "b", base / "c", e); });
      step("rmfile", [&](std::error_code& e) { fs::remove(base / "b" / "save.dat", e); });
      step("rmdir", [&](std::error_code& e) { fs::remove(base / "c", e); });
      step("removeall", [&](std::error_code& e) { fs::remove_all(base, e); });
      XELOGW("Game Vault: disk test {} (ms):{}", xe::path_to_utf8(base.parent_path().filename()), line);
    }
  }).detach();

  // Game Vault: how long the black screen at a game's start lasts (owner 11-26: "games
  // take a very long time on that black screen"): when the game opened and when its
  // first picture came, counted from Xenia's start.
  std::thread([this]() {
    static const auto gv_start = std::chrono::steady_clock::now();
    double opened = -1;
    for (int i = 0; i < 6000; ++i) {   // 10 minutes at most
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
      const double t =
          std::chrono::duration<double>(std::chrono::steady_clock::now() - gv_start).count();
      if (opened < 0 && emulator_->is_title_open()) opened = t;
      auto* presenter = presenter_painting_;
      const bool pictured = opened >= 0 && presenter && presenter->guest_output_refresh_count() > 0;
      // 1.1.8.517: every second until the first picture, what the start-up spent its time on (game code
      // translated, file reads, GPU draws), to find where the black screen goes.
      if (pictured || (i % 10) == 9) {
        namespace gp = xe::gv_perf;
        XELOGI("Game Vault: start step {:.1f} s: code translated {} ({} ms, slowest {} ms), file reads {} ({} ms, "
               "{} KB, slowest {} ms), disc reads {} ({} ms), draws {}, pipelines built now {} ({} ms)",
               t, gp::jit_compile.count.load(), gp::jit_compile.us.load() / 1000,
               gp::jit_compile.max_us.load() / 1000, gp::file_read.count.load(), gp::file_read.us.load() / 1000,
               gp::file_read_bytes.load() / 1024, gp::file_read.max_us.load() / 1000,
               gp::drive_read.count.load() + gp::net_read.count.load(),
               (gp::drive_read.us.load() + gp::net_read.us.load()) / 1000, gp::draws_total.load(),
               gp::pipeline_now.count.load(), gp::pipeline_now.us.load() / 1000);
      }
      if (pictured) {
        XELOGI("Game Vault: start timing: game opened {:.1f} s, first picture {:.1f} s after "
               "this thread began",
               opened, t);
        return;
      }
    }
  }).detach();

  // While the frame rate, graphics counter and notes above have nothing to show they stay out of the way of the game's
  // pictures; a tenth of a second is soon enough to bring them back.
  if (cvars::gv_direct_pictures) {
    std::thread([this]() {
      for (;;) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        app_context().CallInUIThread([this]() {
          if (imgui_drawer_) imgui_drawer_->GvUpdateQuiet();
        });
      }
    }).detach();
  }

  // The game's frame rate, CPU and GPU load and memory in the log every 30 s
  // (test runs and player reports show the speed without a screenshot).
  std::thread([this]() {
    LoadMeter load(emulator_.get());
    uint64_t last = 0, last_sound_frames = 0;
    auto last_time = std::chrono::steady_clock::now();
    for (;;) {
      std::this_thread::sleep_for(std::chrono::seconds(30));
      auto* presenter = presenter_painting_;
      if (!presenter || !emulator_->is_title_open()) {
        continue;
      }
      const uint64_t frames = presenter->guest_output_refresh_count();
      const auto now = std::chrono::steady_clock::now();
      double cpu, gpu, memory_mb;
      load.Sample(&cpu, &gpu, &memory_mb);
      if (last && frames >= last) {
        GV_LIVE("Game Vault: frame rate {:.1f}, CPU {:.0f}%, GPU {:.0f}%, "
               "memory {:.0f} MB, emulated CPUs {}%",
               double(frames - last) /
                   std::chrono::duration<double>(now - last_time).count(),
               cpu, gpu, memory_mb, load.PerCpu());
        uint64_t st[9];
        gpu::d3d12::GameVaultTakeSubmitStats(st);
        const double secs =
            std::chrono::duration<double>(now - last_time).count();
        if (auto* audio = emulator_->audio_system()) {
          // Is the game making sound (a silent game shows here without anyone listening).
          uint64_t sound_frames = 0;
          float sound_peak = 0.0f;
          audio->GvSoundStats(0, &sound_frames, &sound_peak);
          GV_LIVE("Game Vault: sound {:.0f} frames/s, loudest {:.2f}",
                  double(sound_frames - last_sound_frames) / secs, sound_peak);
          last_sound_frames = sound_frames;
        }
        {
          uint64_t av[5];
          cpu::GvTakeFaultStats(av);
          LARGE_INTEGER qpf;
          QueryPerformanceFrequency(&qpf);
          if (av[0]) {
            GV_LIVE("Game Vault: memory faults {:.0f}/s (watched pages {:.0f}, "
                    "MMIO {:.0f}, first touch {:.0f}), {:.1f} us each in Xenia",
                    av[0] / secs, av[1] / secs, av[2] / secs, av[3] / secs,
                    1e6 * double(av[4]) / double(qpf.QuadPart) / double(av[0]));
          }
        }
        const auto pct = [secs](uint64_t ns) {
          return 100.0 * double(ns) / (secs * 1e9);
        };
        GV_LIVE("Game Vault: GPU submits {:.0f}/s; time in replay {:.0f}%, "
                "close {:.0f}%, execute {:.0f}%, signal {:.0f}%; waits for the "
                "GPU {:.0f}/s, {:.0f}% of the time; occlusion query waits "
                "{:.0f}/s, {:.0f}%",
                st[0] / secs, pct(st[1]), pct(st[2]), pct(st[3]), pct(st[4]),
                st[5] / secs, pct(st[6]), st[7] / secs, pct(st[8]));
        std::vector<std::string> gpu_lines;
        gpu::d3d12::GameVaultTakeGpuTiming(secs, &gpu_lines);
        for (const std::string& gpu_line : gpu_lines) GV_LIVE("{}", gpu_line);
        std::vector<std::string> rt16_lines;
        gpu::d3d12::GameVaultTakeRt16Lines(&rt16_lines);
        for (const std::string& rt16_line : rt16_lines) GV_LIVE("{}", rt16_line);
      }
      last = frames, last_time = now;
    }
  }).detach();

  emulator_->WaitUntilExit();
}

void GameVaultXeniaApp::GvAchievementsTick() {
  if (!emulator_ready_ || switching_ || !emulator_->is_title_open()) return;
  const int64_t now = std::chrono::steady_clock::now().time_since_epoch().count();
  const int64_t due = ach_export_due_;
  if (due && now >= due) {
    ach_export_due_ = 0;
    GvAchievementsExport(emulator_.get());
  }
  // Test hook: LocalState\gv_ach_test.txt (deleted when read) - "unlock": the first locked achievement unlocks;
  // "menu": the in-game menu opens on Achievements; "export": the file for Game Vault is written now.
  static int64_t checked = 0;
  if (now - checked < std::chrono::steady_clock::duration(std::chrono::seconds(1)).count()) return;
  checked = now;
  const auto file = std::filesystem::u8path(UWP::GetLocalState()) / "gv_ach_test.txt";
  std::error_code ec;
  if (!std::filesystem::exists(file, ec)) return;
  std::string what;
  {
    std::ifstream in(file);
    in >> what;
  }
  std::filesystem::remove(file, ec);
  XELOGI("Game Vault: gv_ach_test.txt: {}", what);
  if (what == "unlock") {
    std::thread([this]() { GvAchievementsUnlockOneForTest(emulator_.get()); }).detach();
  } else if (what == "export") {
    GvAchievementsExport(emulator_.get());
  } else if (what == "box") {  // the three boxes games open, to look at them
    std::vector<std::string> answers{"Yes, Delete It", "No"};
    new kernel::xam::MessageBoxDialog(imgui_drawer_.get(), emulator_->input_system(), "Delete This Save?",
                                      "The save will be gone for good. This cannot be undone.", answers, 1);
  } else if (what == "keys") {
    std::string title = "Enter a Name", text = "Up to 15 letters.", start = "Spartan";
    new kernel::xam::KeyboardInputDialog(imgui_drawer_.get(), emulator_->input_system(), title, text, start, 16);
  } else if (what == "disc") {
    std::vector<kernel::xam::ui::DiscSwapUI::DiscInfo> discs{{"Disc 1", "x"}, {"Disc 2", "y"}};
    new kernel::xam::ui::DiscSwapUI(imgui_drawer_.get(), emulator_->input_system(), "Please insert disc 2.", discs, false);
  } else if (what == "menu") {
    // the menu must be open already (gv_menu.txt opens it)
    if (game_menu_) {
      game_menu_->ShowAchievements();
    } else {
      XELOGW("Game Vault: gv_ach_test.txt menu: open the in-game menu first (gv_menu.txt)");
    }
  }
}

void GameVaultXeniaApp::CompanionTick() {
  GvAchievementsTick();
  if (!emulator_ready_ || switching_ || !UWP::HasGamePath()) {
    return;
  }
  const auto path = std::filesystem::u8path(UWP::ConsumeGamePath());
  if (!emulator_->is_title_open()) {
    switching_ = true;
    std::thread([this, path]() {
      StartTitle(path);
      switching_ = false;
    }).detach();
    return;
  }
  // Game Vault: the player opened Game Vault from the guide while a game ran
  // here and picked another game. Edge restarts the emulator in this process
  // with the new one (on its own thread, as Edge's front end does).
  XELOGI("Game Vault: another game was sent while a game runs: {}", path);
  current_path_ = path;
  switching_ = true;
  GvApplyGameScale();   // the relaunch makes new graphics: the new game's scale
  std::thread([this, path]() {
    emulator_->RelaunchTitle(xe::path_to_utf8(path), "", 0, {}, false);
    switching_ = false;
  }).detach();
}

void GameVaultXeniaApp::RestartTitle(const char* why) {
  if (switching_ || current_path_.empty()) {
    return;
  }
  XELOGI("Game Vault: in-game menu: the game starts again ({})", why);
  GvApplyGameScale();   // the graphics are made again: what the menu shows follows
  switching_ = true;
  const std::filesystem::path path = current_path_;
  std::thread([this, path]() {
    emulator_->RelaunchTitle(xe::path_to_utf8(path), "", 0, {}, false);
    switching_ = false;
  }).detach();
}

void GameVaultXeniaApp::OnDestroy() {
  UWP::SetCompanionTick({});
  UWP::SetHostGuideAction({});
  UWP::SetHostLeaveAction({});
  UWP::RegisterInputSystem(nullptr);
  config::SaveConfig();
  spartan::FinalReport();
  XELOGI("Game Vault: Xenia closing");
  xe::FlushLog();
  // Like Edge and Canary: no orderly teardown of a running title.
  std::quick_exit(EXIT_SUCCESS);
}

}  // namespace app
}  // namespace xe

XE_DEFINE_WINDOWED_APP(xenia, xe::app::GameVaultXeniaApp::Create);
