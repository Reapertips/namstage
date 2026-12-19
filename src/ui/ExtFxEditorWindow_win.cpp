#include "ui/ExtFxEditorWindow.h"

#include "pluginterfaces/gui/iplugview.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <algorithm>
#include <utility>

namespace rt_amp::ui {
namespace {

constexpr wchar_t kExtFxWinClass[] = L"NamStageExtFxHostWindow";

std::wstring utf8_to_wide_extfx(const std::string& s) {
  if (s.empty()) return L"NamStage · External FX";
  const int len = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
  if (len <= 1) return L"NamStage · External FX";
  std::wstring out(static_cast<size_t>(len - 1), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, out.data(), len);
  return out;
}

class WinPlugFrame;

class WinExtFxEditorWindow final : public ExtFxEditorWindow {
 public:
  WinExtFxEditorWindow() = default;
  ~WinExtFxEditorWindow() override { close(); }

  bool init_vst3(const std::string& title, Steinberg::IPlugView* view,
                 std::function<void()> on_closed);

  bool is_open() const override { return open_ && hwnd_ != nullptr && IsWindow(hwnd_); }
  void bring_to_front() override {
    if (hwnd_ && IsWindow(hwnd_)) {
      ShowWindow(hwnd_, SW_SHOWNORMAL);
      SetForegroundWindow(hwnd_);
    }
  }
  void close() override;

  void resize_content_to(int32_t w, int32_t h);
  LRESULT handle_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);

 private:
  HWND hwnd_ = nullptr;
  Steinberg::IPtr<Steinberg::IPlugView> vst3_view_;
  Steinberg::IPtr<WinPlugFrame> plug_frame_;
  std::function<void()> on_closed_;
  bool open_ = false;
  bool attached_ = false;
  bool syncing_resize_ = false;
  bool closing_ = false;
};

class WinPlugFrame final : public Steinberg::IPlugFrame {
 public:
  explicit WinPlugFrame(WinExtFxEditorWindow* owner) : owner_(owner) { FUNKNOWN_CTOR }
  ~WinPlugFrame() noexcept { FUNKNOWN_DTOR }
  void detach_owner() noexcept { owner_ = nullptr; }

  DECLARE_FUNKNOWN_METHODS

  Steinberg::tresult PLUGIN_API resizeView(Steinberg::IPlugView* view,
                                           Steinberg::ViewRect* newSize) override {
    if (!view || !newSize || !owner_) return Steinberg::kInvalidArgument;
    owner_->resize_content_to(std::max<int32_t>(120, newSize->getWidth()),
                              std::max<int32_t>(80, newSize->getHeight()));
    return Steinberg::kResultOk;
  }

 private:
  WinExtFxEditorWindow* owner_ = nullptr;
};

IMPLEMENT_FUNKNOWN_METHODS(WinPlugFrame, Steinberg::IPlugFrame, Steinberg::IPlugFrame::iid)

LRESULT CALLBACK extfx_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
  auto* self = reinterpret_cast<WinExtFxEditorWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
  if (msg == WM_NCCREATE) {
    auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
    self = reinterpret_cast<WinExtFxEditorWindow*>(cs ? cs->lpCreateParams : nullptr);
    SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
  }
  if (self) {
    return self->handle_wnd_proc(hwnd, msg, wp, lp);
  }
  return DefWindowProcW(hwnd, msg, wp, lp);
}

void ensure_win_class() {
  static bool registered = false;
  if (registered) return;
  WNDCLASSEXW wc{};
  wc.cbSize = sizeof(wc);
  wc.style = CS_HREDRAW | CS_VREDRAW;
  wc.lpfnWndProc = extfx_wnd_proc;
  wc.hInstance = GetModuleHandleW(nullptr);
  wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
  wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
  wc.lpszClassName = kExtFxWinClass;
  RegisterClassExW(&wc);
  registered = true;
}

bool WinExtFxEditorWindow::init_vst3(const std::string& title, Steinberg::IPlugView* view,
                                     std::function<void()> on_closed) {
  if (!view) return false;
  vst3_view_ = Steinberg::owned(view);
  if (vst3_view_->isPlatformTypeSupported(Steinberg::kPlatformTypeHWND) != Steinberg::kResultTrue) {
    vst3_view_ = nullptr;
    return false;
  }
  ensure_win_class();
  on_closed_ = std::move(on_closed);

  Steinberg::ViewRect vr{0, 0, 800, 520};
  vst3_view_->getSize(&vr);
  const int32_t init_w = std::clamp<int32_t>(vr.getWidth(), 180, 1920);
  const int32_t init_h = std::clamp<int32_t>(vr.getHeight(), 120, 1200);

  const bool resizable = (vst3_view_->canResize() == Steinberg::kResultTrue);
  DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
  if (resizable) style |= WS_THICKFRAME | WS_MAXIMIZEBOX;

  RECT rc{0, 0, init_w, init_h};
  AdjustWindowRectEx(&rc, style, FALSE, 0);
  const std::wstring wtitle = utf8_to_wide_extfx(title);
  hwnd_ = CreateWindowExW(0, kExtFxWinClass, wtitle.c_str(), style, CW_USEDEFAULT, CW_USEDEFAULT,
                          rc.right - rc.left, rc.bottom - rc.top, nullptr, nullptr,
                          GetModuleHandleW(nullptr), this);
  if (!hwnd_) {
    close();
    return false;
  }

  plug_frame_ = Steinberg::owned(new WinPlugFrame(this));
  vst3_view_->setFrame(plug_frame_.get());
  if (vst3_view_->attached(hwnd_, Steinberg::kPlatformTypeHWND) != Steinberg::kResultOk) {
    close();
    return false;
  }
  attached_ = true;

  Steinberg::ViewRect post_vr{0, 0, init_w, init_h};
  if (vst3_view_->getSize(&post_vr) == Steinberg::kResultOk &&
      post_vr.getWidth() >= 120 && post_vr.getHeight() >= 80) {
    resize_content_to(post_vr.getWidth(), post_vr.getHeight());
  }

  ShowWindow(hwnd_, SW_SHOWNORMAL);
  UpdateWindow(hwnd_);
  open_ = true;
  return true;
}

void WinExtFxEditorWindow::resize_content_to(int32_t w, int32_t h) {
  if (!hwnd_ || syncing_resize_ || closing_) return;
  syncing_resize_ = true;
  DWORD style = static_cast<DWORD>(GetWindowLongPtrW(hwnd_, GWL_STYLE));
  RECT rc{0, 0, w, h};
  AdjustWindowRectEx(&rc, style, FALSE, 0);
  SetWindowPos(hwnd_, nullptr, 0, 0, rc.right - rc.left, rc.bottom - rc.top,
               SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
  if (vst3_view_) {
    Steinberg::ViewRect vr{0, 0, w, h};
    vst3_view_->onSize(&vr);
  }
  syncing_resize_ = false;
}

LRESULT WinExtFxEditorWindow::handle_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
  switch (msg) {
    case WM_NCCREATE:
      hwnd_ = hwnd;
      break;
    case WM_SIZE:
      if (!syncing_resize_ && !closing_ && vst3_view_ && wp != SIZE_MINIMIZED) {
        const int32_t w = LOWORD(lp);
        const int32_t h = HIWORD(lp);
        if (w > 0 && h > 0) {
          Steinberg::ViewRect vr{0, 0, w, h};
          vst3_view_->onSize(&vr);
        }
      }
      break;
    case WM_CLOSE: {
      open_ = false;
      auto cb = std::move(on_closed_);
      close();
      if (cb) cb();
      return 0;
    }
    default:
      break;
  }
  return DefWindowProcW(hwnd, msg, wp, lp);
}

void WinExtFxEditorWindow::close() {
  if (closing_) return;
  closing_ = true;
  open_ = false;
  if (plug_frame_) plug_frame_->detach_owner();
  if (vst3_view_) {
    if (attached_) {
      vst3_view_->removed();
      attached_ = false;
    }
    vst3_view_->setFrame(nullptr);
    vst3_view_ = nullptr;
  }
  plug_frame_ = nullptr;
  if (hwnd_) {
    HWND h = hwnd_;
    hwnd_ = nullptr;
    SetWindowLongPtrW(h, GWLP_USERDATA, 0);
    DestroyWindow(h);
  }
  closing_ = false;
}

}  // namespace

std::unique_ptr<ExtFxEditorWindow> ExtFxEditorWindow::open_vst3(
    const std::string& title, void* vst3_plug_view, std::function<void()> on_closed) {
  auto win = std::make_unique<WinExtFxEditorWindow>();
  if (!win->init_vst3(title, static_cast<Steinberg::IPlugView*>(vst3_plug_view),
                      std::move(on_closed))) {
    return nullptr;
  }
  return win;
}

std::unique_ptr<ExtFxEditorWindow> ExtFxEditorWindow::open_au(
    const std::string&, void*, std::function<void()>) {
  return nullptr;
}

}  // namespace rt_amp::ui
