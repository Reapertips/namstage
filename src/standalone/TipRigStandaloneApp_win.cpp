#include "plugin/rt_amp_plugin.h"
#include "standalone/StandaloneSession.h"
#include "standalone/WinAudioMidiEngine.h"
#include "ui/UiState.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif

#include <windows.h>
#include <dwmapi.h>
#include <objbase.h>
#include <shellapi.h>

#include <clap/clap.h>
#include <clap/ext/gui.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <memory>
#include <string>

#ifndef WM_DPICHANGED
#define WM_DPICHANGED 0x02E0
#endif

namespace {

constexpr uint32_t kDefaultWinW = 1040;
constexpr uint32_t kDefaultWinH = 624;
constexpr UINT_PTR kMidiDrainTimerId = 101u;
constexpr int kAppIconResId = 101;
constexpr ULONG_PTR kDeepLinkCopyDataMagic = 0x4E535447u;  // 'NSTG'
constexpr wchar_t kStandaloneWindowClass[] = L"NamStageStandaloneWindow";

std::string wide_to_utf8(const wchar_t* ws) {
  if (!ws || !*ws) return {};
  const int needed = WideCharToMultiByte(CP_UTF8, 0, ws, -1, nullptr, 0, nullptr, nullptr);
  if (needed <= 1) return {};
  std::string out(static_cast<size_t>(needed - 1), '\0');
  WideCharToMultiByte(CP_UTF8, 0, ws, -1, out.data(), needed, nullptr, nullptr);
  return out;
}

std::string extract_deep_link_slug_from_cmdline() {
  int argc = 0;
  LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
  if (!argv) return {};
  std::string found;
  for (int i = 1; i < argc; ++i) {
    const std::string utf8 = wide_to_utf8(argv[i]);
    char slug[128]{};
    if (rt_amp::parse_namstage_rig_deep_link(utf8.c_str(), slug, sizeof(slug))) {
      found = slug;
      break;
    }
  }
  LocalFree(argv);
  return found;
}

static void CLAP_ABI host_request_restart(const clap_host_t*) {}
static void CLAP_ABI host_request_process(const clap_host_t*) {}
static void CLAP_ABI host_request_callback(const clap_host_t*) {}
static const void* CLAP_ABI host_get_extension(const clap_host_t*, const char*) { return nullptr; }

clap_host_t gStandaloneClapHost = {
    CLAP_VERSION_INIT,
    nullptr,
    "NamStage Standalone",
    "Reapertips",
    "https://namstage.com",
    RT_AMP_VERSION_STRING,
    &host_get_extension,
    &host_request_restart,
    &host_request_process,
    &host_request_callback,
};

struct StandaloneWinAppState {
  HWND hwnd = nullptr;
  const clap_plugin_t* plugin = nullptr;
  const clap_plugin_gui_t* gui = nullptr;
  std::unique_ptr<rt_amp::standalone::WinAudioMidiEngine> engine;
  bool syncing_resize = false;
};

void enable_per_monitor_dpi_v2() {
  HMODULE user32 = GetModuleHandleW(L"user32.dll");
  if (!user32) return;
  using SetCtxFn = BOOL(WINAPI*)(DPI_AWARENESS_CONTEXT);
  auto fn = reinterpret_cast<SetCtxFn>(GetProcAddress(user32, "SetProcessDpiAwarenessContext"));
  if (fn) {
    fn(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  }
}

UINT query_system_dpi() {
  HMODULE user32 = GetModuleHandleW(L"user32.dll");
  if (user32) {
    using GetSysDpiFn = UINT(WINAPI*)();
    auto fn = reinterpret_cast<GetSysDpiFn>(GetProcAddress(user32, "GetDpiForSystem"));
    if (fn) {
      const UINT dpi = fn();
      if (dpi >= 96u) return dpi;
    }
  }
  HDC hdc = GetDC(nullptr);
  if (hdc) {
    const int px = GetDeviceCaps(hdc, LOGPIXELSX);
    ReleaseDC(nullptr, hdc);
    if (px >= 96) return static_cast<UINT>(px);
  }
  return 96u;
}

UINT query_window_dpi(HWND hwnd) {
  if (hwnd) {
    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    if (user32) {
      using GetWinDpiFn = UINT(WINAPI*)(HWND);
      auto fn = reinterpret_cast<GetWinDpiFn>(GetProcAddress(user32, "GetDpiForWindow"));
      if (fn) {
        const UINT dpi = fn(hwnd);
        if (dpi >= 96u) return dpi;
      }
    }
  }
  return query_system_dpi();
}

void adjust_rect_for_dpi(RECT* r, DWORD style, DWORD ex_style, UINT dpi) {
  HMODULE user32 = GetModuleHandleW(L"user32.dll");
  if (user32) {
    using AdjustDpiFn = BOOL(WINAPI*)(LPRECT, DWORD, BOOL, DWORD, UINT);
    auto fn = reinterpret_cast<AdjustDpiFn>(GetProcAddress(user32, "AdjustWindowRectExForDpi"));
    if (fn && fn(r, style, FALSE, ex_style, dpi)) {
      return;
    }
  }
  AdjustWindowRectEx(r, style, FALSE, ex_style);
}

void position_child_view(HWND parent, uint32_t view_w, uint32_t view_h) {
  HWND child = GetWindow(parent, GW_CHILD);
  if (!child) return;
  RECT cr{};
  if (!GetClientRect(parent, &cr)) return;
  const LONG cw = cr.right - cr.left;
  const LONG ch = cr.bottom - cr.top;
  const int vw = static_cast<int>(view_w);
  const int vh = static_cast<int>(view_h);
  const int x = std::max(0, static_cast<int>((cw - vw) / 2));
  const int y = std::max(0, static_cast<int>((ch - vh) / 2));
  SetWindowPos(child, nullptr, x, y, vw, vh, SWP_NOZORDER | SWP_NOACTIVATE);
}

void enable_dark_titlebar(HWND hwnd) {
  HMODULE dwm = LoadLibraryW(L"dwmapi.dll");
  if (!dwm) return;
  using DwmSetAttrFn = HRESULT(WINAPI*)(HWND, DWORD, LPCVOID, DWORD);
  auto fn = reinterpret_cast<DwmSetAttrFn>(GetProcAddress(dwm, "DwmSetWindowAttribute"));
  if (fn) {
    const BOOL dark = TRUE;
    constexpr DWORD kDwmwaUseImmersiveDarkMode = 20u;
    fn(hwnd, kDwmwaUseImmersiveDarkMode, &dark, sizeof(dark));
  }
  FreeLibrary(dwm);
}

void on_standalone_plugin_resize(void* ctx, uint32_t w, uint32_t h) {
  auto* app = static_cast<StandaloneWinAppState*>(ctx);
  if (!app || !app->hwnd || app->syncing_resize || w < 400u || h < 240u) return;
  app->syncing_resize = true;
  RECT wr{0, 0, static_cast<LONG>(w), static_cast<LONG>(h)};
  const DWORD style = static_cast<DWORD>(GetWindowLongPtrW(app->hwnd, GWL_STYLE));
  const DWORD ex_style = static_cast<DWORD>(GetWindowLongPtrW(app->hwnd, GWL_EXSTYLE));
  adjust_rect_for_dpi(&wr, style, ex_style, query_window_dpi(app->hwnd));
  SetWindowPos(app->hwnd, nullptr, 0, 0, wr.right - wr.left, wr.bottom - wr.top,
               SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
  if (app->gui && app->plugin) {
    RECT cr{};
    GetClientRect(app->hwnd, &cr);
    const uint32_t cw = static_cast<uint32_t>(std::max<LONG>(400, cr.right - cr.left));
    const uint32_t ch = static_cast<uint32_t>(std::max<LONG>(240, cr.bottom - cr.top));
    app->gui->set_size(app->plugin, cw, ch);
    position_child_view(app->hwnd, cw, ch);
  }
  app->syncing_resize = false;
}

LRESULT CALLBACK standalone_wnd_proc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
  auto* app = reinterpret_cast<StandaloneWinAppState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
  switch (msg) {
    case WM_TIMER:
      if (wparam == kMidiDrainTimerId && app && app->plugin) {
        rt_amp::drain_external_midi_on_main_thread(app->plugin);
      }
      return 0;

    case WM_GETMINMAXINFO: {
      auto* mmi = reinterpret_cast<MINMAXINFO*>(lparam);
      const UINT dpi = query_window_dpi(hwnd);
      const double dpi_scale = std::clamp(static_cast<double>(dpi) / 96.0, 1.0, 4.0);
      const LONG min_cw = static_cast<LONG>(std::lround(static_cast<double>(kDefaultWinW) * dpi_scale * 0.75));
      const LONG min_ch = static_cast<LONG>(std::lround(static_cast<double>(kDefaultWinH) * dpi_scale * 0.75));
      RECT r{0, 0, min_cw, min_ch};
      const DWORD style = static_cast<DWORD>(GetWindowLongPtrW(hwnd, GWL_STYLE));
      const DWORD ex_style = static_cast<DWORD>(GetWindowLongPtrW(hwnd, GWL_EXSTYLE));
      adjust_rect_for_dpi(&r, style ? style : (WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN),
                          ex_style ? ex_style : WS_EX_ACCEPTFILES, dpi);
      mmi->ptMinTrackSize.x = r.right - r.left;
      mmi->ptMinTrackSize.y = r.bottom - r.top;
      return 0;
    }

    case WM_SIZING: {
      if (!app || !app->gui || !app->plugin) break;
      RECT* r = reinterpret_cast<RECT*>(lparam);
      const DWORD style = static_cast<DWORD>(GetWindowLongPtrW(hwnd, GWL_STYLE));
      const DWORD ex_style = static_cast<DWORD>(GetWindowLongPtrW(hwnd, GWL_EXSTYLE));
      RECT empty_r{0, 0, 0, 0};
      adjust_rect_for_dpi(&empty_r, style, ex_style, query_window_dpi(hwnd));
      const LONG frame_w = empty_r.right - empty_r.left;
      const LONG frame_h = empty_r.bottom - empty_r.top;
      uint32_t cw = static_cast<uint32_t>(std::max<LONG>(400, (r->right - r->left) - frame_w));
      uint32_t ch = static_cast<uint32_t>(std::max<LONG>(240, (r->bottom - r->top) - frame_h));
      if (wparam == WMSZ_TOP || wparam == WMSZ_BOTTOM) {
        cw = static_cast<uint32_t>(
            std::lround(static_cast<double>(ch) * static_cast<double>(kDefaultWinW) /
                        static_cast<double>(kDefaultWinH)));
      }
      app->gui->adjust_size(app->plugin, &cw, &ch);
      const LONG tw = static_cast<LONG>(cw) + frame_w;
      const LONG th = static_cast<LONG>(ch) + frame_h;
      if (wparam == WMSZ_LEFT || wparam == WMSZ_TOPLEFT || wparam == WMSZ_BOTTOMLEFT) {
        r->left = r->right - tw;
      } else {
        r->right = r->left + tw;
      }
      if (wparam == WMSZ_TOP || wparam == WMSZ_TOPLEFT || wparam == WMSZ_TOPRIGHT) {
        r->top = r->bottom - th;
      } else {
        r->bottom = r->top + th;
      }
      return TRUE;
    }

    case WM_SIZE: {
      if (!app || app->syncing_resize || !app->gui || !app->plugin) break;
      if (wparam == SIZE_MINIMIZED) return 0;
      const uint32_t cw = static_cast<uint32_t>(LOWORD(lparam));
      const uint32_t ch = static_cast<uint32_t>(HIWORD(lparam));
      if (cw >= 400u && ch >= 240u) {
        const double aspect = static_cast<double>(kDefaultWinW) / static_cast<double>(kDefaultWinH);
        uint32_t fit_w = cw;
        uint32_t fit_h = ch;
        if (static_cast<double>(cw) / static_cast<double>(ch) > aspect) {
          fit_w = static_cast<uint32_t>(std::lround(static_cast<double>(ch) * aspect));
        } else {
          fit_h = static_cast<uint32_t>(std::lround(static_cast<double>(cw) / aspect));
        }
        app->gui->adjust_size(app->plugin, &fit_w, &fit_h);
        if (fit_w > cw || fit_h > ch) {
          const double dpi_scale =
              std::clamp(static_cast<double>(query_window_dpi(hwnd)) / 96.0, 1.0, 4.0);
          const double max_fit = std::min(
              static_cast<double>(cw) / (static_cast<double>(kDefaultWinW) * dpi_scale),
              static_cast<double>(ch) / (static_cast<double>(kDefaultWinH) * dpi_scale));
          const double clamped_fit = std::clamp(max_fit, 0.75, 1.60);
          fit_w = static_cast<uint32_t>(
              std::floor(static_cast<double>(kDefaultWinW) * dpi_scale * clamped_fit));
          fit_h = static_cast<uint32_t>(
              std::floor(static_cast<double>(kDefaultWinH) * dpi_scale * clamped_fit));
        }
        app->syncing_resize = true;
        app->gui->set_size(app->plugin, fit_w, fit_h);
        position_child_view(hwnd, fit_w, fit_h);
        app->syncing_resize = false;
      }
      return 0;
    }

    case WM_DPICHANGED: {
      if (!app || !app->gui || !app->plugin) break;
      const UINT new_dpi = HIWORD(wparam);
      const double dpi_scale = std::clamp(static_cast<double>(new_dpi) / 96.0, 1.0, 4.0);
      app->syncing_resize = true;
      app->gui->set_scale(app->plugin, dpi_scale);
      uint32_t target_w = kDefaultWinW;
      uint32_t target_h = kDefaultWinH;
      app->gui->get_size(app->plugin, &target_w, &target_h);
      const auto* suggested = reinterpret_cast<const RECT*>(lparam);
      const DWORD style = static_cast<DWORD>(GetWindowLongPtrW(hwnd, GWL_STYLE));
      const DWORD ex_style = static_cast<DWORD>(GetWindowLongPtrW(hwnd, GWL_EXSTYLE));
      RECT wr{0, 0, static_cast<LONG>(target_w), static_cast<LONG>(target_h)};
      adjust_rect_for_dpi(&wr, style, ex_style, new_dpi);
      const int x = suggested ? suggested->left : 0;
      const int y = suggested ? suggested->top : 0;
      SetWindowPos(hwnd, nullptr, x, y, wr.right - wr.left, wr.bottom - wr.top,
                   SWP_NOZORDER | SWP_NOACTIVATE | (suggested ? 0u : SWP_NOMOVE));
      app->gui->set_size(app->plugin, target_w, target_h);
      position_child_view(hwnd, target_w, target_h);
      app->syncing_resize = false;
      return 0;
    }

    case WM_COPYDATA: {
      if (app && app->plugin && lparam) {
        const auto* cds = reinterpret_cast<const COPYDATASTRUCT*>(lparam);
        if (cds->dwData == kDeepLinkCopyDataMagic && cds->lpData && cds->cbData > 1u &&
            cds->cbData <= 128u) {
          std::string slug(static_cast<const char*>(cds->lpData),
                           strnlen(static_cast<const char*>(cds->lpData), cds->cbData));
          if (IsIconic(hwnd)) ShowWindow(hwnd, SW_RESTORE);
          SetForegroundWindow(hwnd);
          rt_amp::open_community_rig_by_slug(app->plugin, slug.c_str());
          return TRUE;
        }
      }
      break;
    }

    case WM_DROPFILES: {
      // Forward top-level drops if cursor dropped over chrome to child GUI view
      HWND child = GetWindow(hwnd, GW_CHILD);
      if (child) {
        return SendMessageW(child, WM_DROPFILES, wparam, lparam);
      }
      DragFinish(reinterpret_cast<HDROP>(wparam));
      return 0;
    }

    case WM_CLOSE:
      KillTimer(hwnd, kMidiDrainTimerId);
      if (app && app->plugin) {
        rt_amp::standalone::save_standalone_session(app->plugin);
      }
      if (app && app->plugin && app->engine) {
        if (auto* bridge = rt_amp::get_ui_bridge(app->plugin)) {
          rt_amp::ui::UiSnapshot snap{};
          bridge->read_snapshot(snap);
          if (!snap.active_preset_id.empty()) {
            app->engine->save_last_preset_id(snap.active_preset_id);
          }
        }
      }
      if (app && app->gui && app->plugin) {
        app->gui->destroy(app->plugin);
        app->gui = nullptr;
      }
      if (app && app->engine) {
        app->engine->stop();
        app->engine.reset();
      }
      if (app && app->plugin) {
        app->plugin->destroy(app->plugin);
        app->plugin = nullptr;
      }
      DestroyWindow(hwnd);
      return 0;

    case WM_DESTROY:
      PostQuitMessage(0);
      return 0;

    default:
      break;
  }
  return DefWindowProcW(hwnd, msg, wparam, lparam);
}

}  // namespace

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE /*hPrevInstance*/, PWSTR /*pCmdLine*/, int nCmdShow) {
  enable_per_monitor_dpi_v2();
  const std::string startup_slug = extract_deep_link_slug_from_cmdline();
  if (!startup_slug.empty()) {
    if (HWND existing = FindWindowW(kStandaloneWindowClass, nullptr)) {
      DWORD existing_pid = 0;
      GetWindowThreadProcessId(existing, &existing_pid);
      if (existing_pid != 0) {
        AllowSetForegroundWindow(existing_pid);
      }
      if (IsIconic(existing)) ShowWindow(existing, SW_RESTORE);
      SetForegroundWindow(existing);
      COPYDATASTRUCT cds{};
      cds.dwData = kDeepLinkCopyDataMagic;
      cds.cbData = static_cast<DWORD>(startup_slug.size() + 1u);
      cds.lpData = const_cast<char*>(startup_slug.c_str());
      SendMessageW(existing, WM_COPYDATA, 0, reinterpret_cast<LPARAM>(&cds));
      return 0;
    }
  }
  CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);

  StandaloneWinAppState app;
  app.plugin = rt_amp::create_plugin(&gStandaloneClapHost);
  if (!app.plugin || !app.plugin->init(app.plugin)) {
    if (app.plugin) app.plugin->destroy(app.plugin);
    CoUninitialize();
    return 1;
  }

  app.engine = std::make_unique<rt_amp::standalone::WinAudioMidiEngine>(app.plugin);
  rt_amp::attach_standalone_audio_bridge(app.plugin, app.engine.get());
  rt_amp::set_standalone_resize_callback(app.plugin, &on_standalone_plugin_resize, &app);

  if (!rt_amp::standalone::load_standalone_session(app.plugin)) {
    const std::string last_pid = app.engine->saved_last_preset_id();
    if (!last_pid.empty()) {
      if (auto* bridge = rt_amp::get_ui_bridge(app.plugin)) {
        bridge->select_preset_by_id(last_pid);
      }
    }
  }

  app.gui = static_cast<const clap_plugin_gui_t*>(
      app.plugin->get_extension(app.plugin, CLAP_EXT_GUI));
  const UINT sys_dpi = query_system_dpi();
  const double sys_dpi_scale = std::clamp(static_cast<double>(sys_dpi) / 96.0, 1.0, 4.0);
  uint32_t init_w = static_cast<uint32_t>(std::lround(static_cast<double>(kDefaultWinW) * sys_dpi_scale));
  uint32_t init_h = static_cast<uint32_t>(std::lround(static_cast<double>(kDefaultWinH) * sys_dpi_scale));
  if (app.gui && app.gui->create(app.plugin, CLAP_WINDOW_API_WIN32, false)) {
    app.gui->set_scale(app.plugin, sys_dpi_scale);
    app.gui->get_size(app.plugin, &init_w, &init_h);
  }

  WNDCLASSEXW wc{};
  wc.cbSize = sizeof(wc);
  wc.style = CS_HREDRAW | CS_VREDRAW;
  wc.lpfnWndProc = &standalone_wnd_proc;
  wc.hInstance = hInstance;
  wc.hIcon = LoadIconW(hInstance, MAKEINTRESOURCEW(kAppIconResId));
  wc.hIconSm = wc.hIcon;
  wc.hCursor = LoadCursorW(nullptr, reinterpret_cast<LPCWSTR>(IDC_ARROW));
  wc.hbrBackground = CreateSolidBrush(RGB(0x1F, 0x1E, 0x1D));
  wc.lpszClassName = kStandaloneWindowClass;
  RegisterClassExW(&wc);

  const DWORD style = WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN;
  RECT frame_only{0, 0, 0, 0};
  adjust_rect_for_dpi(&frame_only, style, WS_EX_ACCEPTFILES, sys_dpi);
  const LONG frame_w = frame_only.right - frame_only.left;
  const LONG frame_h = frame_only.bottom - frame_only.top;

  RECT work_rc{0, 0, 1920, 1080};
  SystemParametersInfoW(SPI_GETWORKAREA, 0, &work_rc, 0);
  const LONG max_cw = std::max<LONG>(
      400, static_cast<LONG>(std::floor(static_cast<double>((work_rc.right - work_rc.left) - frame_w) * 0.94)));
  const LONG max_ch = std::max<LONG>(
      240, static_cast<LONG>(std::floor(static_cast<double>((work_rc.bottom - work_rc.top) - frame_h) * 0.94)));
  if (static_cast<LONG>(init_w) > max_cw || static_cast<LONG>(init_h) > max_ch) {
    const double ratio = std::min(static_cast<double>(max_cw) / static_cast<double>(init_w),
                                  static_cast<double>(max_ch) / static_cast<double>(init_h));
    init_w = static_cast<uint32_t>(std::floor(static_cast<double>(init_w) * ratio));
    init_h = static_cast<uint32_t>(std::floor(static_cast<double>(init_h) * ratio));
    if (app.gui) {
      app.gui->adjust_size(app.plugin, &init_w, &init_h);
      app.gui->set_size(app.plugin, init_w, init_h);
    }
  }

  const int total_w = static_cast<int>(init_w) + static_cast<int>(frame_w);
  const int total_h = static_cast<int>(init_h) + static_cast<int>(frame_h);
  const int pos_x = work_rc.left + std::max(0, static_cast<int>((work_rc.right - work_rc.left) - total_w) / 2);
  const int pos_y = work_rc.top + std::max(0, static_cast<int>((work_rc.bottom - work_rc.top) - total_h) / 2);

  app.hwnd = CreateWindowExW(
      WS_EX_ACCEPTFILES, wc.lpszClassName, L"NamStage", style, pos_x, pos_y,
      total_w, total_h, nullptr, nullptr, hInstance, nullptr);
  if (!app.hwnd) {
    if (app.gui) app.gui->destroy(app.plugin);
    app.engine->stop();
    app.plugin->destroy(app.plugin);
    CoUninitialize();
    return 1;
  }

  SetWindowLongPtrW(app.hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(&app));
  if (app.engine) {
    app.engine->set_parent_window(app.hwnd);
    app.engine->start();
  }
  enable_dark_titlebar(app.hwnd);
  DragAcceptFiles(app.hwnd, TRUE);
  ChangeWindowMessageFilterEx(app.hwnd, WM_COPYDATA, MSGFLT_ALLOW, nullptr);

  const UINT win_dpi = query_window_dpi(app.hwnd);
  if (win_dpi != sys_dpi && app.gui) {
    const double win_scale = std::clamp(static_cast<double>(win_dpi) / 96.0, 1.0, 4.0);
    app.gui->set_scale(app.plugin, win_scale);
    app.gui->get_size(app.plugin, &init_w, &init_h);
    RECT wr{0, 0, static_cast<LONG>(init_w), static_cast<LONG>(init_h)};
    adjust_rect_for_dpi(&wr, style, WS_EX_ACCEPTFILES, win_dpi);
    SetWindowPos(app.hwnd, nullptr, 0, 0, wr.right - wr.left, wr.bottom - wr.top,
                 SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
  }

  if (app.gui) {
    clap_window_t cw{};
    cw.api = CLAP_WINDOW_API_WIN32;
    cw.win32 = app.hwnd;
    app.gui->set_parent(app.plugin, &cw);
    app.gui->show(app.plugin);
    RECT cr{};
    GetClientRect(app.hwnd, &cr);
    const uint32_t actual_w = static_cast<uint32_t>(std::max<LONG>(400, cr.right - cr.left));
    const uint32_t actual_h = static_cast<uint32_t>(std::max<LONG>(240, cr.bottom - cr.top));
    app.gui->set_size(app.plugin, actual_w, actual_h);
    position_child_view(app.hwnd, actual_w, actual_h);
  }

  SetTimer(app.hwnd, kMidiDrainTimerId, 30u, nullptr);
  ShowWindow(app.hwnd, nCmdShow);
  UpdateWindow(app.hwnd);

  if (!startup_slug.empty() && app.plugin) {
    rt_amp::open_community_rig_by_slug(app.plugin, startup_slug.c_str());
  }

  MSG msg{};
  while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
    TranslateMessage(&msg);
    DispatchMessageW(&msg);
  }

  CoUninitialize();
  return static_cast<int>(msg.wParam);
}
