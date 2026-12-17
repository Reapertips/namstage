#include "ui/ExtFxEditorWindow.h"

#include "pluginterfaces/gui/iplugview.h"

#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <poll.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>
#include <thread>
#include <utility>

namespace rt_amp::ui {
namespace {

class LinuxPlugFrame;

class LinuxExtFxEditorWindow final : public ExtFxEditorWindow {
 public:
  LinuxExtFxEditorWindow() = default;
  ~LinuxExtFxEditorWindow() override { close(); }

  bool init_vst3(const std::string& title, Steinberg::IPlugView* view,
                 std::function<void()> on_closed);

  bool is_open() const override { return open_.load(std::memory_order_acquire); }

  void bring_to_front() override {
    std::lock_guard<std::mutex> lk(mu_);
    if (dpy_ && win_) {
      XRaiseWindow(dpy_, win_);
      XFlush(dpy_);
    }
  }

  void close() override;
  void resize_content_to(int32_t w, int32_t h);

 private:
  Display* dpy_ = nullptr;
  Window win_ = 0;
  Atom wm_delete_ = 0;
  Steinberg::IPtr<Steinberg::IPlugView> vst3_view_;
  Steinberg::IPtr<LinuxPlugFrame> plug_frame_;
  std::function<void()> on_closed_;
  std::mutex mu_;
  std::thread event_thread_;
  std::atomic<bool> open_{false};
  std::atomic<bool> stop_{false};
  bool syncing_resize_ = false;
  bool closing_ = false;
};

class LinuxPlugFrame final : public Steinberg::IPlugFrame {
 public:
  explicit LinuxPlugFrame(LinuxExtFxEditorWindow* owner) : owner_(owner) { FUNKNOWN_CTOR }
  ~LinuxPlugFrame() noexcept { FUNKNOWN_DTOR }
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
  LinuxExtFxEditorWindow* owner_ = nullptr;
};

IMPLEMENT_FUNKNOWN_METHODS(LinuxPlugFrame, Steinberg::IPlugFrame, Steinberg::IPlugFrame::iid)

bool LinuxExtFxEditorWindow::init_vst3(const std::string& title, Steinberg::IPlugView* view,
                                       std::function<void()> on_closed) {
  if (!view) return false;
  if (view->isPlatformTypeSupported(Steinberg::kPlatformTypeX11EmbedWindowID) !=
      Steinberg::kResultTrue) {
    return false;
  }

  dpy_ = XOpenDisplay(nullptr);
  if (!dpy_) return false;

  on_closed_ = std::move(on_closed);
  vst3_view_ = Steinberg::owned(view);

  Steinberg::ViewRect vr{0, 0, 800, 520};
  vst3_view_->getSize(&vr);
  const int32_t init_w = std::clamp<int32_t>(vr.getWidth(), 180, 1920);
  const int32_t init_h = std::clamp<int32_t>(vr.getHeight(), 120, 1200);

  const int screen = DefaultScreen(dpy_);
  win_ = XCreateSimpleWindow(dpy_, RootWindow(dpy_, screen), 80, 80,
                             static_cast<unsigned int>(init_w),
                             static_cast<unsigned int>(init_h), 0,
                             BlackPixel(dpy_, screen), BlackPixel(dpy_, screen));
  if (!win_) {
    close();
    return false;
  }

  const std::string win_title = title.empty() ? "NamStage · External FX" : title;
  XStoreName(dpy_, win_, win_title.c_str());
  wm_delete_ = XInternAtom(dpy_, "WM_DELETE_WINDOW", False);
  XSetWMProtocols(dpy_, win_, &wm_delete_, 1);
  XSelectInput(dpy_, win_, StructureNotifyMask);

  plug_frame_ = Steinberg::owned(new LinuxPlugFrame(this));
  vst3_view_->setFrame(plug_frame_.get());
  if (vst3_view_->attached(reinterpret_cast<void*>(static_cast<uintptr_t>(win_)),
                           Steinberg::kPlatformTypeX11EmbedWindowID) != Steinberg::kResultOk) {
    close();
    return false;
  }

  XMapWindow(dpy_, win_);
  XFlush(dpy_);
  open_.store(true, std::memory_order_release);

  event_thread_ = std::thread([this]() {
    const int xfd = ConnectionNumber(dpy_);
    while (!stop_.load(std::memory_order_acquire)) {
      struct pollfd pfd{};
      pfd.fd = xfd;
      pfd.events = POLLIN;
      if (::poll(&pfd, 1, 50) <= 0) continue;
      bool user_closed = false;
      {
        std::lock_guard<std::mutex> lk(mu_);
        while (dpy_ && XPending(dpy_) > 0) {
          XEvent ev{};
          XNextEvent(dpy_, &ev);
          if (ev.type == ClientMessage &&
              static_cast<Atom>(ev.xclient.data.l[0]) == wm_delete_) {
            user_closed = true;
            break;
          }
          if (ev.type == ConfigureNotify && !syncing_resize_ && vst3_view_) {
            const int32_t w = ev.xconfigure.width;
            const int32_t h = ev.xconfigure.height;
            if (w > 0 && h > 0) {
              Steinberg::ViewRect nvr{0, 0, w, h};
              vst3_view_->onSize(&nvr);
            }
          }
        }
      }
      if (user_closed) {
        open_.store(false, std::memory_order_release);
        stop_.store(true, std::memory_order_release);
        if (on_closed_) on_closed_();
        break;
      }
    }
  });
  return true;
}

void LinuxExtFxEditorWindow::resize_content_to(int32_t w, int32_t h) {
  std::lock_guard<std::mutex> lk(mu_);
  if (!dpy_ || !win_ || syncing_resize_ || closing_) return;
  syncing_resize_ = true;
  XResizeWindow(dpy_, win_, static_cast<unsigned int>(w), static_cast<unsigned int>(h));
  XFlush(dpy_);
  if (vst3_view_) {
    Steinberg::ViewRect vr{0, 0, w, h};
    vst3_view_->onSize(&vr);
  }
  syncing_resize_ = false;
}

void LinuxExtFxEditorWindow::close() {
  if (closing_) return;
  closing_ = true;
  open_.store(false, std::memory_order_release);
  stop_.store(true, std::memory_order_release);
  if (event_thread_.joinable() && event_thread_.get_id() != std::this_thread::get_id()) {
    event_thread_.join();
  }
  if (plug_frame_) plug_frame_->detach_owner();
  if (vst3_view_) {
    vst3_view_->removed();
    vst3_view_->setFrame(nullptr);
    vst3_view_ = nullptr;
  }
  plug_frame_ = nullptr;
  if (dpy_) {
    if (win_) {
      XDestroyWindow(dpy_, win_);
      win_ = 0;
    }
    XCloseDisplay(dpy_);
    dpy_ = nullptr;
  }
  closing_ = false;
}

}  // namespace

std::unique_ptr<ExtFxEditorWindow> ExtFxEditorWindow::open_vst3(
    const std::string& title, void* vst3_plug_view, std::function<void()> on_closed) {
  auto win = std::make_unique<LinuxExtFxEditorWindow>();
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
