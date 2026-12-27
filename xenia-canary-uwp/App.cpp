#define NOMINMAX

#include <windows.h>
#include <unknwn.h>

#include <atomic>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <winrt/Windows.ApplicationModel.Activation.h>
#include <winrt/Windows.ApplicationModel.DataTransfer.h>
#include <winrt/Windows.ApplicationModel.Core.h>
#include <winrt/Windows.ApplicationModel.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Storage.AccessCache.h>
#include <winrt/Windows.Storage.Pickers.h>
#include <winrt/Windows.Storage.h>
#include <winrt/Windows.System.h>
#include <winrt/Windows.UI.Composition.h>
#include <winrt/Windows.UI.Core.h>
#include <winrt/Windows.UI.Input.h>
#include <winrt/Windows.UI.ViewManagement.h>
#include <winrt/windows.graphics.display.core.h>

#include <Gamingdeviceinformation.h>

#include "NetGame.h"
#include "UWPUtil.h"
#include "WinRTKeyboard.h"
#include "XeniaUWP.h"
#include "app_launch_state.h"
#include "protocol_activation.h"
#include "uwp_file_redirect.h"
#include "xenia/base/filesystem.h"
#include "xenia/base/spartan_trace.h"
#include <mutex>

// Game Vault: the resolution scale the start link asked for (scale=1..3), 0 = Xenia's own setting (gv_main.cc)
int gv_requested_scale = 0;
// Game Vault 0.16.1.7xx+: "Sharper picture (FSR)" is on (fsr=1): the picture is scaled to the screen with AMD FSR 1
bool gv_requested_fsr = false;
// Game Vault 0.16.1.740+: the FSR strength in percent (fsrs=10..100), 0 = Xenia's own sharpness
int gv_requested_fsr_pct = 0;
uint32_t gv_requested_title = 0;
bool gv_started_lower = false;   // this start follows one that ran out of memory at a higher size
// Game Vault: home= in the start link, its folder on the games drive (gv_main.cc keeps title updates and DLC there)
std::string gv_requested_home;
#include "xenia/base/logging.h"
#include "xenia/config.h"
#include "xenia/ui/imgui_dialog.h"
#include "xenia/ui/presenter.h"

// A launcher in the package may start Xenia from this module (XeniaTopMain, beside wWinMain) and pass this table.
struct XeniaBaseApi {
  uint32_t size, version;
  void (*log)(const wchar_t* line);
  const char* (*av_version_info)();
  const wchar_t* local_folder;
  uint8_t* top_base;
  uint64_t top_size;
  const wchar_t* top_version;
  const wchar_t* top_from;
  void (*mark_good)();
  void (*set_crash_filter)(long (*filter)(void* exception_pointers));
};
static const XeniaBaseApi* g_gv_base = nullptr;

// how the last run ended (LocalState\run_state.txt): running, closed, suspended or crashed
static void GvRunState(const char* state) {
  try {
    std::wstring path = std::wstring(winrt::Windows::Storage::ApplicationData::Current().LocalFolder().Path()) +
                        L"\\run_state.txt";
    HANDLE f = CreateFile2(path.c_str(), GENERIC_WRITE, 0, CREATE_ALWAYS, nullptr);
    if (f != INVALID_HANDLE_VALUE) {
      DWORD w = 0;
      WriteFile(f, state, (DWORD)strlen(state), &w, nullptr);
      FlushFileBuffers(f);
      CloseHandle(f);
    }
  } catch (...) {
  }
}

// the crash filter Xenia installs (spartan_tracker.cc): Windows skips a filter in this module when the launcher
// loaded it, so the launcher's own filter calls it
static LONG(WINAPI* g_gv_crash_filter)(EXCEPTION_POINTERS*) = nullptr;
void GvUseCrashFilter(LONG(WINAPI* filter)(EXCEPTION_POINTERS*)) {
  g_gv_crash_filter = filter;
  if (g_gv_base && g_gv_base->version >= 2 && g_gv_base->set_crash_filter)
    g_gv_base->set_crash_filter([](void* p) -> long {
      GvRunState("crashed");
      return g_gv_crash_filter ? g_gv_crash_filter(static_cast<EXCEPTION_POINTERS*>(p)) : EXCEPTION_CONTINUE_SEARCH;
    });
}

using namespace winrt;

using namespace winrt::Windows;
using namespace winrt::Windows::ApplicationModel::Core;
using namespace winrt::Windows::Foundation::Numerics;
using namespace winrt::Windows::UI;
using namespace winrt::Windows::UI::Core;
using namespace winrt::Windows::UI::Composition;
using namespace winrt::Windows::Storage;
using namespace winrt::Windows::Storage::Pickers;

// IStorageItemHandleAccess (WindowsStorageCOM.h, which does not build for apps here): a Win32 handle to a
// StorageFile. Declared as the SDK has it.
struct __declspec(uuid("5CA296B2-2C25-4D22-B785-B885C8201E6A")) GvStorageItemHandleAccess : ::IUnknown {
  virtual HRESULT __stdcall Create(DWORD access, DWORD sharing, DWORD options, void* oplock, HANDLE* handle) = 0;
};

namespace xe::ui::d3d12 { extern int gv_start_try; }
void GvSmallerNextStart();   // surface_uwp.cpp

namespace {
UWP::AppLaunchState launch_state;

// Game Vault: the console sometimes takes the graphics device away before the first picture, mostly several starts in a
// row; the game then just did not open. Xenia starts itself again with the same link, 3 times at most.
constexpr std::wstring_view kStartAgain = L"gv-start-again ";
std::wstring gv_start_link;   // (never written to a file: it can hold the sign-in of a shared folder)
std::atomic<bool> gv_starting_again{false};
bool gv_started_again = false;   // this start came from GvStartAgain
constexpr wchar_t kStartSame = L'6';   // the game was to restart and did not stop
constexpr wchar_t kStartLower = L'5';   // in place of the try: out of memory, one size lower

// Files Game Vault shared with this start. Its tokens work once, so for another start they go through this app's own
// list of files (FutureAccessList), and out of it again as soon as they are open.
std::mutex gv_shared_files_mutex;
std::vector<std::pair<std::wstring, StorageFile>> gv_shared_files;
constexpr std::wstring_view kAgainToken = L"gv-start-again-";

void KeepSharedFilesForNextStart() {
  std::lock_guard<std::mutex> lock(gv_shared_files_mutex);
  int n = 0;
  for (const auto& f : gv_shared_files) {
    try {
      AccessCache::StorageApplicationPermissions::FutureAccessList().AddOrReplace(
          std::wstring(kAgainToken) + std::to_wstring(n++), f.second, f.first);
    } catch (const winrt::hresult_error& error) {
      XELOGW("Game Vault: a game file could not be kept for the next start ({:08X})", uint32_t(error.code().value));
    }
  }
}

StorageFile KeptSharedFile(const std::wstring& path) {   // not on the window's thread
  auto list = AccessCache::StorageApplicationPermissions::FutureAccessList();
  for (const auto& entry : list.Entries()) {
    if (std::wstring_view(entry.Token).starts_with(kAgainToken) && entry.Metadata == path) {
      auto file = list.GetFileAsync(entry.Token).get();
      list.Remove(entry.Token);
      return file;
    }
  }
  return nullptr;
}

constexpr char kNoGraphics[] =
    "The console did not give this game its graphics.\n\nClose other games and apps, wait a minute, then start the game "
    "again. (Graphics device lost)";

winrt::fire_and_forget GvStartAgain(std::wstring arguments) {
  int32_t why = -1;
  const bool lower = arguments[kStartAgain.size()] >= kStartLower;
  const auto window = CoreWindow::GetForCurrentThread().Dispatcher();
  co_await winrt::resume_background();
  KeepSharedFilesForNextStart();
  // the 2nd and 3rd try give the console more time: three tries within 10 s all failed on two consoles (12-23)
  if (!lower && arguments[kStartAgain.size()] > L'1') {
    co_await winrt::resume_after(std::chrono::milliseconds(3000 * (arguments[kStartAgain.size()] - L'1')));
  }
  // not on the window's thread first: with the graphics lost, that thread is soon stuck in the game's start for good, and
  // after the wait above the request never ran (a black screen with sound)
  try {
    why = int32_t(co_await CoreApplication::RequestRestartAsync(arguments));
  } catch (const winrt::hresult_error& error) {
    why = error.code().value;
  }
  if (why != int32_t(AppRestartFailureReason::RestartPending)) {
    XELOGW("Game Vault: starting again off the window's thread was refused ({:08X})", uint32_t(why));
    xe::FlushLog();
    co_await winrt::resume_foreground(window);
    try {
      why = int32_t(co_await CoreApplication::RequestRestartAsync(arguments));
    } catch (const winrt::hresult_error& error) {
      why = error.code().value;
    }
  }
  // only here when it was refused
  if (why != int32_t(AppRestartFailureReason::RestartPending)) NetGame::ForgetSignIns(true);
  XELOGE("Game Vault: starting again was refused ({:08X})", uint32_t(why));
  if (lower) {
    if (why != int32_t(AppRestartFailureReason::RestartPending)) xe::spartan::start_lower_refused = true;
  } else if (why != int32_t(AppRestartFailureReason::RestartPending)) {
    xe::FatalError(kNoGraphics);
  }
}

// The crash handler (spartan_tracker.cc) wrote a lower size for this game after it ran out of memory: start it again.
void GvStartLower(wchar_t how) {
  if (gv_start_link.empty() || gv_starting_again.exchange(true)) {
    xe::spartan::start_lower_refused = true;
    return;
  }
  NetGame::KeepSignInsForNextStart();
  xe::FlushLog();
  GvStartAgain(std::wstring(kStartAgain) + how + L" " + gv_start_link);
}

bool GvLostAtStart() {
  if (gv_starting_again) return true;
  const int next = xe::ui::d3d12::gv_start_try + 1;
  if (xe::logging::GetFrameNumber() > 0 || gv_start_link.empty()) return false;
  if (next > 3) {
    XELOGE("Game Vault: the console did not give this game its graphics on 4 tries");
    xe::FatalError(kNoGraphics);
    return true;
  }
  if (gv_starting_again.exchange(true)) return true;
  GvSmallerNextStart();
  XELOGW("Game Vault: the graphics device was lost before the game began, starting again (try {} of 3)", next);
  if (!NetGame::KeepSignInsForNextStart()) XELOGW("Game Vault: the network sign-in could not be kept");
  xe::FlushLog();
  std::wstring arguments = std::wstring(kStartAgain) + std::to_wstring(next) + L" " + gv_start_link;
  auto run = [arguments]() { GvStartAgain(arguments); };
  try {
    CoreApplication::MainView().CoreWindow().Dispatcher().RunAsync(CoreDispatcherPriority::High, run);
  } catch (...) {
    gv_starting_again = false;
    return false;
  }
  return true;
}

// Game Vault (Xenia for Game Vault): the launcher shares the game file through the console and sends the
// token with the link. Opened here, Xenia reads the game through that handle (xe::filesystem shared file):
// opening a USB drive's file by path can wait for good on a permission question the console never shows.
// Runs on a thread of its own: blocking on WinRT calls is not allowed on this one.
void ShareFromGameVault(const std::string& path, const winrt::hstring& token, bool other_disc = false) {
  HANDLE handle = nullptr;
  std::thread([&] {
    winrt::init_apartment();
    try {
      const std::wstring wide(winrt::to_hstring(path));
      StorageFile file{nullptr};
      if (gv_started_again) file = KeptSharedFile(wide);
      if (!file) {
        file = winrt::Windows::ApplicationModel::DataTransfer::SharedStorageAccessManager::
            RedeemTokenForFileAsync(token).get();
      }
      {
        std::lock_guard<std::mutex> lock(gv_shared_files_mutex);
        gv_shared_files.emplace_back(wide, file);
      }
      GvStorageItemHandleAccess* access = nullptr;
      if (SUCCEEDED(static_cast<::IUnknown*>(winrt::get_abi(file))
                        ->QueryInterface(__uuidof(GvStorageItemHandleAccess), (void**)&access))) {
        HANDLE h = nullptr;
        if (SUCCEEDED(access->Create(0x120089 /* read */, 0x1 | 0x2 /* share read, write */, 0, nullptr, &h))) {
          handle = h;
        }
        access->Release();
      }
    } catch (...) {
    }
    winrt::uninit_apartment();
  }).join();
  if (handle && other_disc) {
    xe::filesystem::AddSharedDisc(std::filesystem::path(winrt::to_hstring(path).c_str()), handle);
  } else if (handle) {
    xe::filesystem::SetSharedFile(std::filesystem::path(winrt::to_hstring(path).c_str()), handle);
  }
}
std::string restart_activation_arguments;
constexpr auto kRestartContext = L"TitleRestartContext";

winrt::fire_and_forget RestartTitleAsync(xe::ui::ImGuiDrawer* drawer,
                                         winrt::hstring arguments) {
  try {
    auto reason = co_await CoreApplication::RequestRestartAsync(arguments);
    if (reason == AppRestartFailureReason::RestartPending) {
      XELOGI("UWP title restart is pending");
      xe::FlushLog();
      co_return;
    }
    XELOGE("UWP title restart rejected: {}", static_cast<int>(reason));
  } catch (const winrt::hresult_error& error) {
    XELOGE("UWP title restart failed: 0x{:08X}",
           static_cast<uint32_t>(error.code().value));
  }
  xe::FlushLog();
  if (drawer) {
    xe::ui::ImGuiDialog::ShowMessageBox(
        drawer, "Unable to restart Xenia",
        "The game restart is saved, but Xbox could not restart Xenia. "
        "Close and reopen Xenia to continue.");
  }
}

winrt::fire_and_forget ReturnToFrontendAsync(xe::ui::ImGuiDrawer* drawer,
                                            std::string return_uri) {
  try {
    const bool accepted = co_await winrt::Windows::System::Launcher::LaunchUriAsync(
        winrt::Windows::Foundation::Uri{winrt::to_hstring(return_uri)});
    XELOGI("UWP in-process frontend handoff accepted: {}", accepted);
    xe::FlushLog();
    if (accepted) co_return;
  } catch (const winrt::hresult_error& error) {
    XELOGE("UWP in-process frontend handoff failed: 0x{:08X}",
           static_cast<uint32_t>(error.code().value));
    xe::FlushLog();
  }
  if (drawer) {
    xe::ui::ImGuiDialog::ShowMessageBox(drawer, "Unable to open frontend",
                                      "The game has closed. Open the frontend manually.");
  }
}

}  // namespace

void UWP::RequestTitleRestart(xe::ui::ImGuiDrawer* drawer,
                              bool launch_data_saved) {
  if (launch_state.restarting()) {
    return;
  }
  if (launch_data_saved) {
    try {
      auto arguments = winrt::to_hstring(launch_state.RestartArguments());
      ApplicationData::Current().LocalSettings().Values().Insert(
          kRestartContext, winrt::box_value(arguments));
      config::SaveConfig();
      launch_state.BeginTitleRestart();
      XELOGI("UWP requesting app restart for saved title; frontend return: {}",
             !launch_state.return_uri().empty());
      xe::FlushLog();
      RestartTitleAsync(drawer, std::move(arguments));
      return;
    } catch (const winrt::hresult_error& error) {
      XELOGE("UWP could not save restart context: 0x{:08X}",
             static_cast<uint32_t>(error.code().value));
    }
  }
  if (drawer) {
    xe::ui::ImGuiDialog::ShowMessageBox(
        drawer, "Unable to save game restart",
        "The restart request could not be saved. Check that Xenia's storage "
        "location is writable, then reopen the game.");
  }
}

void UWP::RestoreTitleRestart(bool has_title) {
  std::string arguments = std::move(restart_activation_arguments);
  try {
    auto values = ApplicationData::Current().LocalSettings().Values();
    if (values.HasKey(kRestartContext)) {
      arguments = winrt::to_string(
          winrt::unbox_value<winrt::hstring>(values.Lookup(kRestartContext)));
      values.Remove(kRestartContext);
    }
  } catch (const winrt::hresult_error& error) {
    XELOGW("UWP could not read restart context: 0x{:08X}",
           static_cast<uint32_t>(error.code().value));
  }
  if (launch_state.RestoreTitleRestart(has_title, arguments)) {
    XELOGI("UWP restored title restart context; frontend return: {}",
           !launch_state.return_uri().empty());
  }
}

bool UWP::ShouldReturnToFrontend() {
  return launch_state.ShouldReturnToFrontend();
}

void UWP::ReturnToFrontend(xe::ui::ImGuiDrawer* drawer) {
  auto return_uri = launch_state.TakeFrontendReturnUri();
  if (!return_uri.empty()) {
    ReturnToFrontendAsync(drawer, std::move(return_uri));
  }
}

struct App : implements<App, IFrameworkViewSource, IFrameworkView> {
  CompositionTarget m_target{nullptr};
  VisualCollection m_visuals{nullptr};
  Visual m_selected{nullptr};
  float2 m_offset{};

  IFrameworkView CreateView() { return *this; }

  void Initialize(CoreApplicationView const& v) {
    // Game Vault: games on any USB drive (FAT32, exFAT, an NTFS drive no PC prepared), whole folders too
    // (Xbox 360 Games on Demand and unpacked games with default.xex): file calls go through the *FromApp
    // versions, which honour broadFileSystemAccess (uwp_file_redirect.cc)
    UwpRedirectFileApis();
    v.Activated({this, &App::OnActivate});
    CoreApplication::Suspending([](auto const&, auto const&) { GvRunState("suspended"); });
    CoreApplication::Resuming([](auto const&, auto const&) { GvRunState("running"); });
  }

  void Load(hstring const&) {}

  void Uninitialize() {}

  void Run() {
    auto navigation =
        winrt::Windows::UI::Core::SystemNavigationManager::GetForCurrentView();

    // UWP on Xbox One triggers a back request whenever the B button is
    // pressed which can result in the app being suspended if unhandled
    navigation.BackRequested(
        [](const winrt::Windows::Foundation::IInspectable&,
           const BackRequestedEventArgs& args) { args.Handled(true); });

    winrt::Windows::Graphics::Display::DisplayInformation displayInfo =
        winrt::Windows::Graphics::Display::DisplayInformation::
            GetForCurrentView();
    if (displayInfo) {
      UWP::SetDPI(displayInfo.LogicalDpi());
    }

    // Game Vault: is the window really in front while the graphics start? (a device lost at the first picture)
    static std::atomic<int> changes{0};
    auto core_window = CoreWindow::GetForCurrentThread();
    core_window.VisibilityChanged([](CoreWindow const&, VisibilityChangedEventArgs const& e) {
      if (++changes < 20) XELOGI("Game Vault: window {}", e.Visible() ? "visible" : "hidden");
    });
    core_window.Activated([](CoreWindow const&, WindowActivatedEventArgs const& e) {
      if (++changes < 20) XELOGI("Game Vault: window activation {}", int(e.WindowActivationState()));
    });

    UWP::StartXenia();
    XELOGI("Game Vault: try {} of this start, window visible {}, activation mode {}", xe::ui::d3d12::gv_start_try + 1,
           core_window.Visible(), int(core_window.ActivationMode()));

    try {
      XELOGI(
          "UWP app memory usage: {} MiB; limit: {} MiB",
          winrt::Windows::System::MemoryManager::AppMemoryUsage() >> 20,
          winrt::Windows::System::MemoryManager::AppMemoryUsageLimit() >> 20);
    } catch (const winrt::hresult_error& error) {
      XELOGW("Unable to query UWP app memory limit: 0x{:08X}",
             static_cast<uint32_t>(error.code().value));
    }

    bool start_lower_seen = false;
    while (!UWP::HasQuit()) {
      if (!start_lower_seen && (xe::spartan::start_lower.load() || xe::spartan::start_again.load())) {
        start_lower_seen = true;
        GvStartLower(xe::spartan::start_lower.load() ? kStartLower : kStartSame);
      }
      CoreWindow::GetForCurrentThread().Dispatcher().ProcessEvents(
          CoreProcessEventsOption::ProcessAllIfPresent);

      if (start_lower_seen && !xe::spartan::start_lower_refused.load()) {   // nothing of the old game is asked any more
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        continue;
      }
      UWP::ExecutePendingFunctionsFromUIThread();

      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    // A normal end: being near the memory limit did not close the game (spartan_tracker.cc).
    DeleteFileW((std::wstring(winrt::to_hstring(UWP::GetLocalState())) + L"\\gv_scale_risk.txt").c_str());
    if (UWP::ShouldReturnToFrontend()) {
      try {
        XELOGI("UWP returning to launch frontend");
        auto operation = winrt::Windows::System::Launcher::LaunchUriAsync(
            winrt::Windows::Foundation::Uri{
                winrt::to_hstring(launch_state.return_uri())});
        // Keep the UI apartment responsive until the frontend handoff
        // completes, rather than exiting before Windows handles the URI.
        while (operation.Status() ==
               winrt::Windows::Foundation::AsyncStatus::Started) {
          CoreWindow::GetForCurrentThread().Dispatcher().ProcessEvents(
              CoreProcessEventsOption::ProcessAllIfPresent);
          std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        XELOGI("UWP launch frontend handoff accepted: {}", operation.GetResults());
      } catch (const winrt::hresult_error& error) {
        XELOGE("UWP launch frontend handoff failed: 0x{:08X}",
               static_cast<uint32_t>(error.code().value));
      }
    }
    // The upstream application teardown ends the process, so complete any
    // requested frontend handoff before invoking it.
    UWP::ShutdownXenia();
    GvRunState("closed");
    CoreApplication::Exit();
  }

  void OnActivate(
      const winrt::Windows::ApplicationModel::Core::CoreApplicationView& v,
      const winrt::Windows::ApplicationModel::Activation::IActivatedEventArgs&
          args) {
    using winrt::Windows::ApplicationModel::Activation::ActivationKind;
    winrt::Windows::Foundation::Uri link{nullptr};
    if (args.Kind() == ActivationKind::Protocol) {
      link = args.as<winrt::Windows::ApplicationModel::Activation::ProtocolActivatedEventArgs>().Uri();
      xe::ui::d3d12::gv_start_try = 0;
      gv_started_again = false;
    } else if (args.Kind() == ActivationKind::Launch) {
      const std::wstring text{
          args.as<winrt::Windows::ApplicationModel::Activation::LaunchActivatedEventArgs>().Arguments()};
      if (text.starts_with(kStartAgain) && text.size() > kStartAgain.size() + 2) {
        try {
          link = winrt::Windows::Foundation::Uri(text.substr(kStartAgain.size() + 2));
          gv_started_again = true;
          gv_started_lower = text[kStartAgain.size()] == kStartLower;
          xe::ui::d3d12::gv_start_try = text[kStartAgain.size()] >= kStartLower ? 0 : text[kStartAgain.size()] - L'0';
        } catch (const winrt::hresult_error&) {
        }
      }
    }
    if (link) {
      gv_start_link = link.RawUri();
      xe::ui::gv_lost_at_start_hook = &GvLostAtStart;
      xe::spartan::can_start_lower = true;
      auto query = link.QueryParsed();
      std::vector<std::pair<std::string, std::string>> arguments;
      arguments.reserve(query.Size());
      winrt::hstring disctoken, netcred;
      // Game Vault 0.16.1.399+: the game's other discs, and this disc's number
      struct OtherDisc {
        std::string path;
        winrt::hstring token, cred;
        int number = 0;
      };
      std::vector<OtherDisc> other_discs;
      int disc_number = 0;
      bool show_fps = false;
      int scale = 0;
      gv_requested_fsr = false;
      gv_requested_fsr_pct = 0;
      gv_requested_title = 0;
      gv_requested_home.clear();
      for (const auto& argument : query) {
        arguments.emplace_back(winrt::to_string(argument.Name()),
                               winrt::to_string(argument.Value()));
        if (argument.Name() == L"disctoken") {
          // Game Vault: the game file, shared through the console
          disctoken = argument.Value();
        } else if (argument.Name() == L"discno") {
          disc_number = _wtoi(argument.Value().c_str());
        } else if (argument.Name() == L"otherdisc") {
          other_discs.push_back({winrt::to_string(argument.Value())});
        } else if (argument.Name() == L"otherdiscno" && !other_discs.empty()) {
          other_discs.back().number = _wtoi(argument.Value().c_str());
        } else if (argument.Name() == L"otherdisctoken" && !other_discs.empty()) {
          other_discs.back().token = argument.Value();
        } else if (argument.Name() == L"otherdisccred" && !other_discs.empty()) {
          other_discs.back().cred = argument.Value();
        } else if (argument.Name() == L"netcred") {
          // Game Vault: the sign-in for a game played from the network
          netcred = argument.Value();
        } else if (argument.Name() == L"fps") {
          // Game Vault: its "Show frame rate" option is on
          show_fps = argument.Value() == L"1";
        } else if (argument.Name() == L"fsr") {
          gv_requested_fsr = argument.Value() == L"1";
        } else if (argument.Name() == L"fsrs") {
          gv_requested_fsr_pct = _wtoi(argument.Value().c_str());
        } else if (argument.Name() == L"scale") {
          // Game Vault 0.16.1.369+: the game's "Resolution scale" (Xbox 360 game settings)
          scale = _wtoi(argument.Value().c_str());
        } else if (argument.Name() == L"home") {
          // Game Vault: its folder on the games drive (USB drive or Dev storage)
          gv_requested_home = winrt::to_string(argument.Value());
        } else if (argument.Name() == L"titleid") {
          // Game Vault 0.16.1.412+: the game starting, so only its own add-ons are installed now (gv_main.cc)
          gv_requested_title = uint32_t(wcstoul(argument.Value().c_str(), nullptr, 16));
        }
      }
      // Game Vault: applied by gv_main.cc (GvApplyGameScale) when the graphics start, after the settings file
      gv_requested_scale = scale >= 1 && scale <= 3 ? scale : 0;
      // Game Vault testing: gv_test_nofps.txt in LocalState keeps the counter off
      if (show_fps && std::filesystem::exists(
                          xe::filesystem::GetUserFolder() /
                          "gv_test_nofps.txt")) {
        show_fps = false;
      }
      UWP::SetShowFps(show_fps);
      auto activation = UWP::ParseProtocolActivation(arguments);
      std::string game_path = activation.game_path.value_or(std::string{});
      // Game Vault: on App type "App" (Dev Home) Xenia gets only 1 GB, and a game stops at once ("Couldn't
      // allocate context", "Failed to create the EDRAM buffer"; an update can set it back to App). Back to Game
      // Vault, which says on the TV what to change, instead of a crash.
      // "apptype-test.txt" in LocalState: acts as App type "App" on a console set to Game (a test)
      std::wstring test_file =
          std::wstring(ApplicationData::Current().LocalFolder().Path()) + L"\\apptype-test.txt";
      bool low_test = GetFileAttributesW(test_file.c_str()) != INVALID_FILE_ATTRIBUTES;
      if (!game_path.empty() && activation.launch_on_exit.rfind("gamevault:", 0) == 0 &&
          (low_test || winrt::Windows::System::MemoryManager::AppMemoryUsageLimit() < (2048ull << 20))) {
        winrt::Windows::System::Launcher::LaunchUriAsync(
            winrt::Windows::Foundation::Uri(L"gamevault:?from=lowmem-xenia"))
            .Completed([](auto const&, auto) { GvRunState("closed"); CoreApplication::Exit(); });
        return;
      }
      if (!game_path.empty()) {
        xe::filesystem::ClearGameVaultDiscs();
        xe::filesystem::SetStartedFromGameVault(activation.launch_on_exit.rfind("gamevault:", 0) == 0);
      }
      if (!game_path.empty() && !disctoken.empty()) {
        ShareFromGameVault(game_path, disctoken);
      }
      if (game_path.rfind("smb://", 0) == 0) {
        // Game Vault: a game on a PC's shared folder or a NAS, read over the network (NetGame.cpp)
        game_path = NetGame::Open(game_path, winrt::to_string(netcred));
      }
      if (!game_path.empty() && !other_discs.empty()) {
        xe::filesystem::AddGameVaultDisc(disc_number, std::filesystem::u8path(game_path));
        for (auto& disc : other_discs) {
          std::string path = disc.path;
          if (path.rfind("smb://", 0) == 0) {
            path = NetGame::Open(path, winrt::to_string(disc.cred));
          } else if (!disc.token.empty()) {
            ShareFromGameVault(path, disc.token, true);
          }
          if (!path.empty()) {
            xe::filesystem::AddGameVaultDisc(disc.number, std::filesystem::u8path(path));
          }
        }
      }
      launch_state.ActivateProtocol(std::move(activation.launch_on_exit));
      UWP::SetAutomaticLaunch(game_path);
    } else if (args.Kind() == winrt::Windows::ApplicationModel::Activation::
                                  ActivationKind::Launch) {
      restart_activation_arguments =
          winrt::to_string(args.as<winrt::Windows::ApplicationModel::
                                       Activation::LaunchActivatedEventArgs>()
                               .Arguments());
    }

    auto appView = winrt::Windows::UI::ViewManagement::ApplicationView::
        GetForCurrentView();
    appView.PreferredLaunchWindowingMode(
        winrt::Windows::UI::ViewManagement::ApplicationViewWindowingMode::
            FullScreen);

    CoreWindow window = CoreWindow::GetForCurrentThread();
    window.Activate();
    appView.TryEnterFullScreenMode();
  }

  void OnCharacterReceived(
      winrt::Windows::UI::Core::CoreWindow const& /* sender */,
      winrt::Windows::UI::Core::CharacterReceivedEventArgs const&
          e /* args */) {
    UWP::HandleCharacter(e.KeyCode());
  }

  void SetWindow(CoreWindow const& window) {
    // Game Vault: the whole screen, not the Xbox's TV-safe area (by default an app is drawn with a border
    // round it, which left the picture smaller than the screen; xemu and Game Vault ask the same)
    winrt::Windows::UI::ViewManagement::ApplicationView::GetForCurrentView().SetDesiredBoundsMode(
        winrt::Windows::UI::ViewManagement::ApplicationViewBoundsMode::UseCoreWindow);
    window.CharacterReceived({this, &App::OnCharacterReceived});
    // Key events feed the caret keys of the ImGui text input.
    window.KeyDown([](CoreWindow const&,
                      winrt::Windows::UI::Core::KeyEventArgs const& e) {
      UWP::HandleKey(static_cast<uint32_t>(e.VirtualKey()), true);
    });
    window.KeyUp([](CoreWindow const&,
                    winrt::Windows::UI::Core::KeyEventArgs const& e) {
      UWP::HandleKey(static_cast<uint32_t>(e.VirtualKey()), false);
    });
    window.Closed([](auto const&, auto const&) { UWP::RequestQuit(); });
  }
};

int __stdcall wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
  winrt::init_apartment();
  GvRunState("running");
  if (g_gv_base && g_gv_base->version >= 2 && g_gv_base->mark_good)
    std::thread([] {
      std::this_thread::sleep_for(std::chrono::seconds(45));
      g_gv_base->mark_good();
    }).detach();
  CoreApplication::Run(make<App>());
  winrt::uninit_apartment();
  return 0;
}

extern "C" __declspec(dllexport) int XeniaTopMain(const XeniaBaseApi* api) {
  g_gv_base = api;
  return wWinMain(nullptr, nullptr, nullptr, 0);
}
