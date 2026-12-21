#include "ui/UiPlatformView.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <windowsx.h>
#include <commdlg.h>
#include <shellapi.h>
#include <shlobj.h>

#include <blend2d/blend2d.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <memory>
#include <string>

namespace rt_amp::ui {
namespace {

constexpr UINT_PTR kUiTimerId = 1;
constexpr wchar_t kWinClassName[] = L"RtAmpTipRigWinView";

HMODULE current_module() noexcept {
  HMODULE mod = nullptr;
  if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                              GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                          reinterpret_cast<LPCWSTR>(&current_module), &mod)) {
    mod = GetModuleHandleW(nullptr);
  }
  return mod;
}

std::string wide_to_utf8(const wchar_t* wstr, int wlen = -1) {
  if (!wstr || (wlen == 0) || (wlen < 0 && !*wstr)) {
    return {};
  }
  const int len = WideCharToMultiByte(CP_UTF8, 0, wstr, wlen, nullptr, 0, nullptr, nullptr);
  if (len <= 0) {
    return {};
  }
  std::string out(static_cast<size_t>(len), '\0');
  WideCharToMultiByte(CP_UTF8, 0, wstr, wlen, out.data(), len, nullptr, nullptr);
  if (wlen < 0 && !out.empty() && out.back() == '\0') {
    out.pop_back();
  }
  return out;
}

std::wstring utf8_to_wide(const std::string& str) {
  if (str.empty()) {
    return {};
  }
  const int len = MultiByteToWideChar(CP_UTF8, 0, str.c_str(), -1, nullptr, 0);
  if (len <= 1) {
    return {};
  }
  std::wstring out(static_cast<size_t>(len - 1), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, str.c_str(), -1, out.data(), len);
  return out;
}

uint32_t current_win_mods() noexcept {
  uint32_t mods = kModNone;
  if ((GetKeyState(VK_SHIFT) & 0x8000) != 0) mods |= kModShift;
  if ((GetKeyState(VK_MENU) & 0x8000) != 0) mods |= kModAlt;
  if ((GetKeyState(VK_CONTROL) & 0x8000) != 0) mods |= (kModCtrl | kModCmd);
  return mods;
}

bool set_clipboard_utf8(HWND owner, const std::string& text) {
  if (!OpenClipboard(owner)) {
    return false;
  }
  EmptyClipboard();
  const std::wstring wide = utf8_to_wide(text);
  const size_t bytes = (wide.size() + 1u) * sizeof(wchar_t);
  HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, bytes);
  if (!mem) {
    CloseClipboard();
    return false;
  }
  if (void* dst = GlobalLock(mem)) {
    std::memcpy(dst, wide.c_str(), bytes);
    GlobalUnlock(mem);
    if (!SetClipboardData(CF_UNICODETEXT, mem)) {
      GlobalFree(mem);
      CloseClipboard();
      return false;
    }
  } else {
    GlobalFree(mem);
    CloseClipboard();
    return false;
  }
  CloseClipboard();
  return true;
}

std::string get_clipboard_utf8(HWND owner) {
  if (!IsClipboardFormatAvailable(CF_UNICODETEXT) || !OpenClipboard(owner)) {
    return {};
  }
  std::string out;
  if (HANDLE h = GetClipboardData(CF_UNICODETEXT)) {
    if (const auto* wstr = static_cast<const wchar_t*>(GlobalLock(h))) {
      out = wide_to_utf8(wstr);
      GlobalUnlock(h);
    }
  }
  CloseClipboard();
  return out;
}

class WinPlatformView final : public UiPlatformView {
 public:
  ~WinPlatformView() override { destroy(); }

  bool create(UiHostBridge* bridge, double initial_scale) override {
    if (renderer_) {
      return true;
    }
    bridge_ = bridge;
    renderer_ = std::make_unique<UiRenderer>(bridge_);
    scale_ = (initial_scale > 0.5 && std::isfinite(initial_scale))
                 ? std::clamp(initial_scale, 0.75, 4.0)
                 : 1.0;
    width_px_ = static_cast<uint32_t>(std::lround(static_cast<double>(kWinWidth) * scale_));
    height_px_ = static_cast<uint32_t>(std::lround(static_cast<double>(kWinHeight) * scale_));
    return true;
  }

  bool set_parent(void* native_parent) override {
    if (!renderer_ || !native_parent) {
      return false;
    }
    if (hwnd_) {
      return true;
    }

    HMODULE mod = current_module();
    if (!ensure_window_class(mod)) {
      return false;
    }

    HWND parent_hwnd = reinterpret_cast<HWND>(native_parent);
    const int w = static_cast<int>(std::max<uint32_t>(1u, width_px_));
    const int h = static_cast<int>(std::max<uint32_t>(1u, height_px_));

    hwnd_ = CreateWindowExW(
        WS_EX_NOINHERITLAYOUT,
        kWinClassName,
        L"NamStage",
        WS_CHILD | WS_CLIPCHILDREN | WS_CLIPSIBLINGS,
        0,
        0,
        w,
        h,
        parent_hwnd,
        nullptr,
        mod,
        this);
    if (!hwnd_) {
      return false;
    }

    DragAcceptFiles(hwnd_, TRUE);
    realized_ = true;
    return true;
  }

  bool set_size(uint32_t width_px, uint32_t height_px) override {
    width_px_ = std::max<uint32_t>(1u, width_px);
    height_px_ = std::max<uint32_t>(1u, height_px);
    if (hwnd_) {
      SetWindowPos(hwnd_, nullptr, 0, 0, static_cast<int>(width_px_),
                   static_cast<int>(height_px_),
                   SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
      InvalidateRect(hwnd_, nullptr, FALSE);
    }
    return true;
  }

  bool set_scale(double scale) override {
    scale_ = (scale > 0.5 && std::isfinite(scale)) ? std::clamp(scale, 0.75, 4.0) : 1.0;
    if (hwnd_) {
      InvalidateRect(hwnd_, nullptr, FALSE);
    }
    return true;
  }

  bool show() override {
    if (!hwnd_ || !realized_) {
      return false;
    }
    ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
    SetTimer(hwnd_, kUiTimerId, 33, nullptr);
    visible_ = true;
    InvalidateRect(hwnd_, nullptr, FALSE);
    UpdateWindow(hwnd_);
    return true;
  }

  bool hide() override {
    visible_ = false;
    if (hwnd_) {
      KillTimer(hwnd_, kUiTimerId);
      ShowWindow(hwnd_, SW_HIDE);
    }
    return true;
  }

  void destroy() override {
    visible_ = false;
    if (hwnd_) {
      KillTimer(hwnd_, kUiTimerId);
      SetWindowLongPtrW(hwnd_, GWLP_USERDATA, 0);
      DestroyWindow(hwnd_);
      hwnd_ = nullptr;
    }
    realized_ = false;
    renderer_.reset();
  }

  void request_redraw() override {
    if (hwnd_ && realized_ && visible_) {
      InvalidateRect(hwnd_, nullptr, FALSE);
    }
  }

  bool open_file_dialog(CustomSlot slot, std::string& out_path) override {
    out_path.clear();
    wchar_t file_buf[4096] = {};
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = hwnd_;
    ofn.lpstrFile = file_buf;
    ofn.nMaxFile = static_cast<DWORD>(sizeof(file_buf) / sizeof(file_buf[0]));
    const bool is_cab = (slot == CustomSlot::kCabAIr || slot == CustomSlot::kCabBIr);
    const bool is_reverb_ir = (slot == CustomSlot::kReverbIr);
    ofn.lpstrFilter =
        is_cab ? L"Cabinet IR or NAM (*.wav;*.nam;*.json)\0*.wav;*.nam;*.json\0All Files (*.*)\0*.*\0"
               : (is_reverb_ir ? L"WAV Impulse Response (*.wav)\0*.wav\0All Files (*.*)\0*.*\0"
                               : L"NAM Profile (*.nam;*.json)\0*.nam;*.json\0All Files (*.*)\0*.*\0");
    ofn.nFilterIndex = 1;
    ofn.Flags = OFN_PATHMUSTEXIST | OFN_FILEMUSTEXIST | OFN_NOCHANGEDIR;
    if (GetOpenFileNameW(&ofn)) {
      out_path = wide_to_utf8(file_buf);
      return !out_path.empty();
    }
    return false;
  }

  bool open_files_dialog(CustomSlot slot, std::vector<std::string>& out_paths) override {
    out_paths.clear();
    if (!hwnd_) {
      return false;
    }
    wchar_t file_buf[32768] = {};
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = hwnd_;
    ofn.lpstrFile = file_buf;
    ofn.nMaxFile = static_cast<DWORD>(sizeof(file_buf) / sizeof(file_buf[0]));
    const bool is_cab = (slot == CustomSlot::kCabAIr || slot == CustomSlot::kCabBIr);
    const bool is_reverb_ir = (slot == CustomSlot::kReverbIr);
    ofn.lpstrFilter =
        is_cab ? L"Cabinet IR or NAM (*.wav;*.nam;*.json)\0*.wav;*.nam;*.json\0All Files (*.*)\0*.*\0"
               : (is_reverb_ir ? L"WAV Impulse Response (*.wav)\0*.wav\0All Files (*.*)\0*.*\0"
                               : L"NAM Profile (*.nam;*.json)\0*.nam;*.json\0All Files (*.*)\0*.*\0");
    ofn.nFilterIndex = 1;
    ofn.Flags = OFN_PATHMUSTEXIST | OFN_FILEMUSTEXIST | OFN_ALLOWMULTISELECT | OFN_EXPLORER |
                OFN_NOCHANGEDIR;
    if (!GetOpenFileNameW(&ofn)) {
      return false;
    }
    const wchar_t* p = file_buf;
    const std::string dir = wide_to_utf8(p);
    p += std::wcslen(p) + 1;
    if (*p == L'\0') {
      if (!dir.empty()) out_paths.push_back(dir);
    } else {
      while (*p != L'\0') {
        const std::string name = wide_to_utf8(p);
        if (!name.empty()) out_paths.push_back(dir + "\\" + name);
        p += std::wcslen(p) + 1;
      }
    }
    return !out_paths.empty();
  }

  bool open_slot_vst3_dialog(int32_t /*uid*/, std::string& out_path) override {
    out_path.clear();
    wchar_t file_buf[4096] = {};
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = hwnd_;
    ofn.lpstrFile = file_buf;
    ofn.nMaxFile = static_cast<DWORD>(sizeof(file_buf) / sizeof(file_buf[0]));
    ofn.lpstrFilter = L"VST3 Plugin (*.vst3)\0*.vst3\0All Files (*.*)\0*.*\0";
    ofn.nFilterIndex = 1;
    ofn.Flags = OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (GetOpenFileNameW(&ofn)) {
      out_path = wide_to_utf8(file_buf);
      return !out_path.empty();
    }
    return false;
  }

  bool save_bundle_dialog(const std::string& default_name, std::string& out_path) override {
    out_path.clear();
    wchar_t file_buf[4096] = {};
    const std::wstring wdef =
        utf8_to_wide(default_name.empty() ? std::string("NamStageRig") : default_name);
    if (!wdef.empty()) {
      const size_t n = std::min<size_t>(wdef.size(), 4000u);
      std::wmemcpy(file_buf, wdef.c_str(), n);
      file_buf[n] = L'\0';
    }
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = hwnd_;
    ofn.lpstrFile = file_buf;
    ofn.nMaxFile = static_cast<DWORD>(sizeof(file_buf) / sizeof(file_buf[0]));
    ofn.lpstrFilter = L"NamStage Rig Bundle (*.namrig)\0*.namrig\0All Files (*.*)\0*.*\0";
    ofn.lpstrDefExt = L"namrig";
    ofn.nFilterIndex = 1;
    ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (GetSaveFileNameW(&ofn)) {
      out_path = wide_to_utf8(file_buf);
      return !out_path.empty();
    }
    return false;
  }

  bool open_bundle_dialog(std::string& out_path) override {
    out_path.clear();
    wchar_t file_buf[4096] = {};
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = hwnd_;
    ofn.lpstrFile = file_buf;
    ofn.nMaxFile = static_cast<DWORD>(sizeof(file_buf) / sizeof(file_buf[0]));
    ofn.lpstrFilter = L"NamStage Rig Bundle (*.namrig)\0*.namrig\0All Files (*.*)\0*.*\0";
    ofn.nFilterIndex = 1;
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (GetOpenFileNameW(&ofn)) {
      out_path = wide_to_utf8(file_buf);
      return !out_path.empty();
    }
    return false;
  }

  bool save_wav_dialog(const std::string& default_name, std::string& out_path) override {
    out_path.clear();
    wchar_t file_buf[4096] = {};
    const std::wstring wdef =
        utf8_to_wide(default_name.empty() ? std::string("NamStage_LoopMix.wav") : default_name);
    if (!wdef.empty()) {
      const size_t n = std::min<size_t>(wdef.size(), 4000u);
      std::wmemcpy(file_buf, wdef.c_str(), n);
      file_buf[n] = L'\0';
    }
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = hwnd_;
    ofn.lpstrFile = file_buf;
    ofn.nMaxFile = static_cast<DWORD>(sizeof(file_buf) / sizeof(file_buf[0]));
    ofn.lpstrFilter = L"WAV Audio (*.wav)\0*.wav\0All Files (*.*)\0*.*\0";
    ofn.lpstrDefExt = L"wav";
    ofn.nFilterIndex = 1;
    ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (GetSaveFileNameW(&ofn)) {
      out_path = wide_to_utf8(file_buf);
      return !out_path.empty();
    }
    return false;
  }

  bool open_directory_dialog(const std::string& title, std::string& out_dir) override {
    out_dir.clear();
    const std::wstring wtitle = utf8_to_wide(title.empty() ? std::string("Choose Export Folder") : title);
    BROWSEINFOW bi{};
    bi.hwndOwner = hwnd_;
    bi.lpszTitle = wtitle.c_str();
    bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
    PIDLIST_ABSOLUTE pidl = SHBrowseForFolderW(&bi);
    if (!pidl) {
      return false;
    }
    wchar_t path_buf[4096] = {};
    const bool ok = (SHGetPathFromIDListW(pidl, path_buf) != FALSE);
    CoTaskMemFree(pidl);
    if (ok) {
      out_dir = wide_to_utf8(path_buf);
      return !out_dir.empty();
    }
    return false;
  }

  bool open_folder(const std::string& dir_path) override {
    const std::wstring wdir = utf8_to_wide(dir_path);
    if (wdir.empty()) {
      return false;
    }
    const HINSTANCE res = ShellExecuteW(nullptr, L"explore", wdir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    return reinterpret_cast<intptr_t>(res) > 32;
  }

  bool reveal_in_finder(const std::string& file_path) override {
    const std::wstring wpath = utf8_to_wide(file_path);
    if (wpath.empty()) return false;
    const std::wstring args = L"/select,\"" + wpath + L"\"";
    const HINSTANCE res =
        ShellExecuteW(nullptr, L"open", L"explorer.exe", args.c_str(), nullptr, SW_SHOWNORMAL);
    return reinterpret_cast<intptr_t>(res) > 32;
  }

  bool move_file_to_trash(const std::string& file_path) override {
    std::wstring wpath = utf8_to_wide(file_path);
    if (wpath.empty()) return false;
    wpath.push_back(L'\0');
    SHFILEOPSTRUCTW op{};
    op.wFunc = FO_DELETE;
    op.pFrom = wpath.c_str();
    op.fFlags = FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_SILENT;
    return SHFileOperationW(&op) == 0;
  }

 private:
  static bool ensure_window_class(HMODULE mod) noexcept {
    WNDCLASSEXW wc{};
    if (GetClassInfoExW(mod, kWinClassName, &wc)) {
      return true;
    }
    wc.cbSize = sizeof(wc);
    wc.style = 0;  // Keep CS_OWNDC and CS_DBLCLKS off for DWM/GDI and UiRenderer click timing
    wc.lpfnWndProc = &WinPlatformView::wnd_proc;
    wc.hInstance = mod;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.lpszClassName = kWinClassName;
    if (!RegisterClassExW(&wc)) {
      return GetLastError() == ERROR_CLASS_ALREADY_EXISTS;
    }
    return true;
  }

  static LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    if (msg == WM_NCCREATE) {
      const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lparam);
      if (cs && cs->lpCreateParams) {
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
      }
      return DefWindowProcW(hwnd, msg, wparam, lparam);
    }

    auto* self = reinterpret_cast<WinPlatformView*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCDESTROY) {
      SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
      if (self) {
        self->hwnd_ = nullptr;
        self->realized_ = false;
      }
      return DefWindowProcW(hwnd, msg, wparam, lparam);
    }

    if (self && self->hwnd_ == hwnd) {
      return self->handle_message(hwnd, msg, wparam, lparam);
    }
    return DefWindowProcW(hwnd, msg, wparam, lparam);
  }

  void client_scale(double& out_sx, double& out_sy) const noexcept {
    double cw = static_cast<double>(width_px_);
    double ch = static_cast<double>(height_px_);
    if (hwnd_) {
      RECT rc{};
      if (GetClientRect(hwnd_, &rc)) {
        const LONG w = rc.right - rc.left;
        const LONG h = rc.bottom - rc.top;
        if (w > 0 && h > 0) {
          cw = static_cast<double>(w);
          ch = static_cast<double>(h);
        }
      }
    }
    const double fit = std::min(cw / static_cast<double>(kMinViewportW),
                                ch / static_cast<double>(kMinViewportH));
    const double eff = std::clamp(std::min(scale_, fit), 0.5, 4.0);
    out_sx = eff;
    out_sy = eff;
  }

  void sync_renderer_viewport(double& out_scale) {
    double cw = static_cast<double>(width_px_);
    double ch = static_cast<double>(height_px_);
    if (hwnd_) {
      RECT rc{};
      if (GetClientRect(hwnd_, &rc)) {
        const LONG w = rc.right - rc.left;
        const LONG h = rc.bottom - rc.top;
        if (w > 0 && h > 0) {
          cw = static_cast<double>(w);
          ch = static_cast<double>(h);
        }
      }
    }
    double sx = 1.0, sy = 1.0;
    client_scale(sx, sy);
    out_scale = std::clamp(sx, 0.5, 4.0);
    if (renderer_) {
      const double dpi = std::max(1.0, current_win_dpi_scale());
      renderer_->set_viewport_size(static_cast<float>(cw / out_scale),
                                   static_cast<float>(ch / out_scale),
                                   static_cast<float>(out_scale / dpi));
    }
  }

  double current_win_dpi_scale() const noexcept {
    if (!hwnd_) return 1.0;
    if (HMODULE u32 = GetModuleHandleW(L"user32.dll")) {
      using GetDpiForWindowFn = UINT(WINAPI*)(HWND);
      auto fn = reinterpret_cast<GetDpiForWindowFn>(GetProcAddress(u32, "GetDpiForWindow"));
      if (fn) {
        const UINT d = fn(hwnd_);
        if (d >= 72u && d <= 480u) return std::clamp(static_cast<double>(d) / 96.0, 1.0, 4.0);
      }
    }
    return 1.0;
  }

  void paint_to_dc(HDC hdc) {
    if (!hdc || !hwnd_ || !renderer_) {
      return;
    }
    RECT rc{};
    GetClientRect(hwnd_, &rc);
    const int cw = static_cast<int>(std::max<LONG>(1L, rc.right - rc.left));
    const int ch = static_cast<int>(std::max<LONG>(1L, rc.bottom - rc.top));
    double sx = 1.0, sy = 1.0;
    client_scale(sx, sy);
    const double render_scale = std::clamp(sx, 0.5, 4.0);

    const double dpi = std::max(1.0, current_win_dpi_scale());
    renderer_->sync_from_bridge();
    renderer_->set_viewport_size(static_cast<float>(static_cast<double>(cw) / render_scale),
                                 static_cast<float>(static_cast<double>(ch) / render_scale),
                                 static_cast<float>(render_scale / dpi));
    renderer_->render(backbuffer_, static_cast<float>(render_scale), cw, ch);

    BLImageData data{};
    if (backbuffer_.get_data(&data) != BL_SUCCESS || !data.pixel_data || data.size.w <= 0 ||
        data.size.h <= 0) {
      return;
    }

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = static_cast<LONG>(data.stride / 4);
    bmi.bmiHeader.biHeight = -static_cast<LONG>(data.size.h);  // top-down
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    if (cw != data.size.w || ch != data.size.h) {
      SetStretchBltMode(hdc, HALFTONE);
      SetBrushOrgEx(hdc, 0, 0, nullptr);
    }
    StretchDIBits(hdc, 0, 0, cw, ch, 0, 0, data.size.w, data.size.h,
                  data.pixel_data, &bmi, DIB_RGB_COLORS, SRCCOPY);
  }

  void apply_cursor_hint() const noexcept {
    LPCTSTR cur_id = IDC_ARROW;
    if (renderer_) {
      switch (renderer_->cursor_hint()) {
        case UiCursorHint::kPointer:
          cur_id = IDC_HAND;
          break;
        case UiCursorHint::kCopy:
          cur_id = IDC_CROSS;
          break;
        case UiCursorHint::kDelete:
          cur_id = IDC_NO;
          break;
        case UiCursorHint::kDrag:
          cur_id = IDC_SIZEALL;
          break;
        case UiCursorHint::kResizeNwSe:
          cur_id = IDC_SIZENWSE;
          break;
        case UiCursorHint::kResizeNs:
          cur_id = IDC_SIZENS;
          break;
        case UiCursorHint::kResizeEw:
          cur_id = IDC_SIZEWE;
          break;
        case UiCursorHint::kDefault:
        default:
          cur_id = IDC_ARROW;
          break;
      }
    }
    SetCursor(LoadCursor(nullptr, cur_id));
  }

  LRESULT handle_message(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    if (!renderer_) {
      return DefWindowProcW(hwnd, msg, wparam, lparam);
    }

    switch (msg) {
      case WM_ERASEBKGND:
        return 1;

      case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC hdc = BeginPaint(hwnd, &ps);
        if (hdc) {
          paint_to_dc(hdc);
          EndPaint(hwnd, &ps);
        }
        return 0;
      }

      case WM_PRINTCLIENT: {
        HDC hdc = reinterpret_cast<HDC>(wparam);
        if (hdc) {
          paint_to_dc(hdc);
        }
        return 0;
      }

      case WM_SETCURSOR:
        if (LOWORD(lparam) == HTCLIENT) {
          apply_cursor_hint();
          return TRUE;
        }
        return DefWindowProcW(hwnd, msg, wparam, lparam);

      case WM_TIMER:
        if (wparam == kUiTimerId && visible_) {
          InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;

      case WM_LBUTTONDOWN:
      case WM_RBUTTONDOWN:
      case WM_MBUTTONDOWN: {
        SetFocus(hwnd);
        SetCapture(hwnd);
        double sx = 1.0;
        sync_renderer_viewport(sx);
        const float lx = static_cast<float>(static_cast<double>(GET_X_LPARAM(lparam)) / sx);
        const float ly = static_cast<float>(static_cast<double>(GET_Y_LPARAM(lparam)) / sx);
        const uint32_t btn = (msg == WM_LBUTTONDOWN) ? 1u : ((msg == WM_RBUTTONDOWN) ? 2u : 3u);
        const double t_sec = static_cast<double>(GetMessageTime()) * 0.001;
        if (renderer_->on_pointer_down(lx, ly, btn, current_win_mods(), t_sec)) {
          InvalidateRect(hwnd, nullptr, FALSE);
        }
        if (renderer_->is_dragging_resize()) {
          POINT sp{};
          GetCursorPos(&sp);
          RECT cr{};
          GetClientRect(hwnd, &cr);
          const double dpi = current_win_dpi_scale();
          resize_drag_active_ = true;
          resize_drag_start_x_ = sp.x;
          resize_drag_start_y_ = sp.y;
          resize_drag_start_w_pt_ = static_cast<double>(std::max<LONG>(400, cr.right - cr.left)) / dpi;
          resize_drag_start_h_pt_ = static_cast<double>(std::max<LONG>(240, cr.bottom - cr.top)) / dpi;
          resize_last_tick_ = GetTickCount64();
        }
        apply_cursor_hint();
        return 0;
      }

      case WM_LBUTTONUP:
      case WM_RBUTTONUP:
      case WM_MBUTTONUP: {
        if (GetCapture() == hwnd) {
          ReleaseCapture();
        }
        const bool was_resize = resize_drag_active_;
        resize_drag_active_ = false;
        if (was_resize && bridge_) {
          RECT cr{};
          GetClientRect(hwnd, &cr);
          const double dpi = current_win_dpi_scale();
          const uint32_t cur_w = static_cast<uint32_t>(std::lround(static_cast<double>(std::max<LONG>(400, cr.right - cr.left)) / dpi));
          const uint32_t cur_h = static_cast<uint32_t>(std::lround(static_cast<double>(std::max<LONG>(240, cr.bottom - cr.top)) / dpi));
          bridge_->request_window_size(cur_w, cur_h, true);
          renderer_->sync_from_bridge();
        }
        double sx = 1.0;
        sync_renderer_viewport(sx);
        const float lx = static_cast<float>(static_cast<double>(GET_X_LPARAM(lparam)) / sx);
        const float ly = static_cast<float>(static_cast<double>(GET_Y_LPARAM(lparam)) / sx);
        const uint32_t btn = (msg == WM_LBUTTONUP) ? 1u : ((msg == WM_RBUTTONUP) ? 2u : 3u);
        if (renderer_->on_pointer_up(lx, ly, btn, current_win_mods())) {
          InvalidateRect(hwnd, nullptr, FALSE);
        }
        apply_cursor_hint();
        return 0;
      }

      case WM_MOUSEMOVE: {
        if (resize_drag_active_ && bridge_) {
          const ULONGLONG now = GetTickCount64();
          if (now - resize_last_tick_ >= 12u) {
            resize_last_tick_ = now;
            POINT sp{};
            GetCursorPos(&sp);
            const double dpi = current_win_dpi_scale();
            const double dx_pt = static_cast<double>(sp.x - resize_drag_start_x_) / dpi;
            const double dy_pt = static_cast<double>(sp.y - resize_drag_start_y_) / dpi;
            const uint32_t tw = static_cast<uint32_t>(std::clamp(
                std::lround(resize_drag_start_w_pt_ + dx_pt),
                static_cast<long>(kMinWindowW), static_cast<long>(kMaxWindowW)));
            const uint32_t th = static_cast<uint32_t>(std::clamp(
                std::lround(resize_drag_start_h_pt_ + dy_pt),
                static_cast<long>(kMinWindowH), static_cast<long>(kMaxWindowH)));
            bridge_->request_window_size(tw, th, false);
            renderer_->sync_from_bridge();
          }
          apply_cursor_hint();
          return 0;
        }
        double sx = 1.0;
        sync_renderer_viewport(sx);
        const float lx = static_cast<float>(static_cast<double>(GET_X_LPARAM(lparam)) / sx);
        const float ly = static_cast<float>(static_cast<double>(GET_Y_LPARAM(lparam)) / sx);
        if (renderer_->on_pointer_move(lx, ly, current_win_mods())) {
          InvalidateRect(hwnd, nullptr, FALSE);
        }
        apply_cursor_hint();
        return 0;
      }

      case WM_MOUSEWHEEL:
      case WM_MOUSEHWHEEL: {
        POINT pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
        ScreenToClient(hwnd, &pt);
        double sx = 1.0;
        sync_renderer_viewport(sx);
        const float lx = static_cast<float>(static_cast<double>(pt.x) / sx);
        const float ly = static_cast<float>(static_cast<double>(pt.y) / sx);
        const float delta =
            static_cast<float>(GET_WHEEL_DELTA_WPARAM(wparam)) / static_cast<float>(WHEEL_DELTA);
        const float dx = (msg == WM_MOUSEHWHEEL) ? delta : 0.0f;
        const float dy = (msg == WM_MOUSEWHEEL) ? delta : 0.0f;
        if (renderer_->on_scroll(lx, ly, dx, dy, current_win_mods())) {
          InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
      }

      case WM_GETDLGCODE: {
        if (renderer_ && renderer_->is_text_input_active()) {
          return DLGC_WANTALLKEYS | DLGC_WANTCHARS;
        }
        return DLGC_WANTARROWS;
      }

      case WM_KEYDOWN: {
        const uint32_t mods = current_win_mods();
        const bool ctrl = (mods & kModCtrl) != 0u;
        const bool text_active = renderer_->is_text_input_active();

        if (text_active && ctrl) {
          if (wparam == 'A') {
            renderer_->text_select_all();
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
          }
          if (wparam == 'C') {
            set_clipboard_utf8(hwnd, renderer_->text_copy_selection());
            return 0;
          }
          if (wparam == 'X') {
            set_clipboard_utf8(hwnd, renderer_->text_cut_selection());
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
          }
          if (wparam == 'V') {
            const std::string clip = get_clipboard_utf8(hwnd);
            if (!clip.empty() && renderer_->text_paste(clip.c_str())) {
              InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
          }
          if (wparam == VK_BACK) {
            if (renderer_->text_delete_word_backward()) {
              InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
          }
        }

        uint32_t mapped = 0u;
        switch (wparam) {
          case VK_ESCAPE: mapped = 27u; break;
          case VK_BACK: mapped = 8u; break;
          case VK_DELETE: mapped = 127u; break;
          case VK_RETURN: mapped = 13u; break;
          case VK_HOME: mapped = 0xE034u; break;
          case VK_END: mapped = 0xE033u; break;
          case VK_LEFT: mapped = 0xE035u; break;
          case VK_UP: mapped = 0xE036u; break;
          case VK_RIGHT: mapped = 0xE037u; break;
          case VK_DOWN: mapped = 0xE038u; break;
          case VK_SPACE:
            if (!text_active && renderer_->snapshot().looper_open) {
              mapped = static_cast<uint32_t>(' ');
            }
            break;
          case VK_OEM_COMMA: mapped = static_cast<uint32_t>(','); break;
          default:
            if (wparam >= 'A' && wparam <= 'Z') {
              mapped = static_cast<uint32_t>(wparam + ('a' - 'A'));
            } else if (wparam >= '1' && wparam <= '8') {
              mapped = static_cast<uint32_t>(wparam);
            }
            break;
        }

        if (mapped != 0u && renderer_->on_key_down(mapped, mods)) {
          InvalidateRect(hwnd, nullptr, FALSE);
          return 0;
        }
        if (text_active) {
          return 0;
        }
        return DefWindowProcW(hwnd, msg, wparam, lparam);
      }

      case WM_CHAR: {
        const wchar_t ch = static_cast<wchar_t>(wparam);
        if (ch >= 32 && ch != 127 && renderer_->is_text_input_active()) {
          if (ch >= 0xD800 && ch <= 0xDBFF) {
            pending_high_surrogate_ = ch;
            return 0;
          }
          wchar_t buf[2] = {ch, 0};
          int buf_len = 1;
          if (ch >= 0xDC00 && ch <= 0xDFFF) {
            if (pending_high_surrogate_ == 0) {
              return 0;
            }
            buf[0] = pending_high_surrogate_;
            buf[1] = ch;
            buf_len = 2;
          }
          pending_high_surrogate_ = 0;
          const std::string utf8 = wide_to_utf8(buf, buf_len);
          if (!utf8.empty() && renderer_->on_text_input(utf8.c_str())) {
            InvalidateRect(hwnd, nullptr, FALSE);
          }
          return 0;
        }
        pending_high_surrogate_ = 0;
        return DefWindowProcW(hwnd, msg, wparam, lparam);
      }

      case WM_DROPFILES: {
        HDROP drop = reinterpret_cast<HDROP>(wparam);
        POINT pt{0, 0};
        DragQueryPoint(drop, &pt);
        const UINT count = DragQueryFileW(drop, 0xFFFFFFFFu, nullptr, 0);
        std::vector<std::string> paths;
        paths.reserve(count);
        for (UINT i = 0; i < count; ++i) {
          wchar_t path_buf[4096] = {};
          const UINT copied = DragQueryFileW(
              drop, i, path_buf, static_cast<UINT>(sizeof(path_buf) / sizeof(path_buf[0])));
          if (copied > 0) {
            const std::string utf8_path = wide_to_utf8(path_buf);
            if (!utf8_path.empty()) paths.push_back(utf8_path);
          }
        }
        DragFinish(drop);
        if (!paths.empty()) {
          double sx = 1.0, sy = 1.0;
          client_scale(sx, sy);
          const float lx = static_cast<float>(static_cast<double>(pt.x) / sx);
          const float ly = static_cast<float>(static_cast<double>(pt.y) / sy);
          if (renderer_->on_files_drop(lx, ly, paths)) {
            InvalidateRect(hwnd, nullptr, FALSE);
          }
        }
        return 0;
      }

      default:
        return DefWindowProcW(hwnd, msg, wparam, lparam);
    }
  }

  UiHostBridge* bridge_ = nullptr;
  std::unique_ptr<UiRenderer> renderer_;
  HWND hwnd_ = nullptr;
  BLImage backbuffer_;
  double scale_ = 1.0;
  uint32_t width_px_ = kWinWidth;
  uint32_t height_px_ = kWinHeight;
  bool realized_ = false;
  bool visible_ = false;
  bool resize_drag_active_ = false;
  LONG resize_drag_start_x_ = 0;
  LONG resize_drag_start_y_ = 0;
  double resize_drag_start_w_pt_ = 0.0;
  double resize_drag_start_h_pt_ = 0.0;
  ULONGLONG resize_last_tick_ = 0;
  wchar_t pending_high_surrogate_ = 0;
};

}  // namespace

std::unique_ptr<UiPlatformView> UiPlatformView::create_native() {
  return std::make_unique<WinPlatformView>();
}

}  // namespace rt_amp::ui
