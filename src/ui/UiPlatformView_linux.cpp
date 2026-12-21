#include "ui/UiPlatformView.h"

#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/cursorfont.h>
#include <X11/keysym.h>
#include <blend2d/blend2d.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace rt_amp::ui {
namespace {

uint32_t x11_mods(unsigned int state) noexcept {
  uint32_t mods = kModNone;
  if ((state & ShiftMask) != 0u) mods |= kModShift;
  if ((state & Mod1Mask) != 0u) mods |= kModAlt;
  if ((state & ControlMask) != 0u) mods |= (kModCtrl | kModCmd);
  return mods;
}

double steady_seconds_now() noexcept {
  return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

bool spawn_detached_cmd(const std::vector<std::string>& args) {
  if (args.empty()) return false;
  const pid_t pid = ::fork();
  if (pid < 0) return false;
  if (pid == 0) {
    const pid_t pid2 = ::fork();
    if (pid2 == 0) {
      const int devnull = ::open("/dev/null", O_RDWR);
      if (devnull >= 0) {
        ::dup2(devnull, STDIN_FILENO);
        ::dup2(devnull, STDOUT_FILENO);
        ::dup2(devnull, STDERR_FILENO);
        if (devnull > STDERR_FILENO) ::close(devnull);
      }
      std::vector<char*> argv;
      argv.reserve(args.size() + 1u);
      for (const auto& a : args) argv.push_back(const_cast<char*>(a.c_str()));
      argv.push_back(nullptr);
      ::execvp(argv[0], argv.data());
      ::_exit(127);
    }
    ::_exit(0);
  }
  int status = 0;
  ::waitpid(pid, &status, 0);
  return true;
}

bool run_cmd_capture_stdout(const std::vector<std::string>& args, std::string& out) {
  out.clear();
  if (args.empty()) return false;
  int pipefd[2]{-1, -1};
  if (::pipe(pipefd) != 0) return false;
  const pid_t pid = ::fork();
  if (pid < 0) {
    ::close(pipefd[0]);
    ::close(pipefd[1]);
    return false;
  }
  if (pid == 0) {
    ::close(pipefd[0]);
    ::dup2(pipefd[1], STDOUT_FILENO);
    ::close(pipefd[1]);
    const int devnull = ::open("/dev/null", O_WRONLY);
    if (devnull >= 0) {
      ::dup2(devnull, STDERR_FILENO);
      if (devnull > STDERR_FILENO) ::close(devnull);
    }
    std::vector<char*> argv;
    argv.reserve(args.size() + 1u);
    for (const auto& a : args) argv.push_back(const_cast<char*>(a.c_str()));
    argv.push_back(nullptr);
    ::execvp(argv[0], argv.data());
    ::_exit(127);
  }
  ::close(pipefd[1]);
  char buf[4096];
  for (;;) {
    const ssize_t n = ::read(pipefd[0], buf, sizeof(buf));
    if (n <= 0) break;
    out.append(buf, static_cast<size_t>(n));
  }
  ::close(pipefd[0]);
  int status = 0;
  ::waitpid(pid, &status, 0);
  while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) out.pop_back();
  return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

bool pipe_stdin_to_cmd_ui(const std::vector<std::string>& args, const std::string& data) {
  if (args.empty()) return false;
  int pipefd[2]{-1, -1};
  if (::pipe(pipefd) != 0) return false;
  const pid_t pid = ::fork();
  if (pid < 0) {
    ::close(pipefd[0]);
    ::close(pipefd[1]);
    return false;
  }
  if (pid == 0) {
    ::close(pipefd[1]);
    ::dup2(pipefd[0], STDIN_FILENO);
    ::close(pipefd[0]);
    const int devnull = ::open("/dev/null", O_WRONLY);
    if (devnull >= 0) {
      ::dup2(devnull, STDOUT_FILENO);
      ::dup2(devnull, STDERR_FILENO);
      if (devnull > STDERR_FILENO) ::close(devnull);
    }
    std::vector<char*> argv;
    argv.reserve(args.size() + 1u);
    for (const auto& a : args) argv.push_back(const_cast<char*>(a.c_str()));
    argv.push_back(nullptr);
    ::execvp(argv[0], argv.data());
    ::_exit(127);
  }
  ::close(pipefd[0]);
  size_t off = 0;
  while (off < data.size()) {
    const ssize_t n = ::write(pipefd[1], data.data() + off, data.size() - off);
    if (n <= 0) break;
    off += static_cast<size_t>(n);
  }
  ::close(pipefd[1]);
  int status = 0;
  ::waitpid(pid, &status, 0);
  return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

bool set_clipboard_utf8(const std::string& text) {
  if (std::getenv("WAYLAND_DISPLAY") != nullptr) {
    if (pipe_stdin_to_cmd_ui({"wl-copy"}, text)) return true;
  }
  if (pipe_stdin_to_cmd_ui({"xclip", "-selection", "clipboard"}, text)) return true;
  if (pipe_stdin_to_cmd_ui({"xsel", "--clipboard", "--input"}, text)) return true;
  return false;
}

std::string get_clipboard_utf8() {
  std::string out;
  if (std::getenv("WAYLAND_DISPLAY") != nullptr) {
    if (run_cmd_capture_stdout({"wl-paste", "--no-newline"}, out)) return out;
  }
  if (run_cmd_capture_stdout({"xclip", "-selection", "clipboard", "-o"}, out)) return out;
  if (run_cmd_capture_stdout({"xsel", "--clipboard", "--output"}, out)) return out;
  return {};
}

class LinuxPlatformView final : public UiPlatformView {
 public:
  ~LinuxPlatformView() override { destroy(); }

  bool create(UiHostBridge* bridge, double initial_scale) override {
    if (renderer_) return true;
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
    if (!renderer_ || !native_parent) return false;
    if (realized_.load(std::memory_order_acquire)) return true;

    parent_win_ = static_cast<Window>(reinterpret_cast<uintptr_t>(native_parent));
    if (parent_win_ == 0) return false;

    if (::pipe(wake_pipe_) != 0) {
      wake_pipe_[0] = wake_pipe_[1] = -1;
      return false;
    }
    ::fcntl(wake_pipe_[0], F_SETFL, O_NONBLOCK);
    ::fcntl(wake_pipe_[1], F_SETFL, O_NONBLOCK);

    stop_.store(false, std::memory_order_release);
    init_done_ = false;
    init_ok_ = false;

    ui_thread_ = std::thread([this]() { run_x11_loop(); });

    std::unique_lock<std::mutex> lk(mu_);
    cv_.wait(lk, [this]() { return init_done_; });
    const bool ok = init_ok_;
    lk.unlock();

    if (!ok) {
      if (ui_thread_.joinable()) ui_thread_.join();
      close_wake_pipe();
      return false;
    }
    realized_.store(true, std::memory_order_release);
    return true;
  }

  bool set_size(uint32_t width_px, uint32_t height_px) override {
    {
      std::lock_guard<std::mutex> lk(mu_);
      width_px_ = std::max<uint32_t>(1u, width_px);
      height_px_ = std::max<uint32_t>(1u, height_px);
      size_dirty_ = true;
      redraw_dirty_ = true;
    }
    wake();
    return true;
  }

  bool set_scale(double scale) override {
    {
      std::lock_guard<std::mutex> lk(mu_);
      scale_ = (scale > 0.5 && std::isfinite(scale)) ? std::clamp(scale, 0.75, 4.0) : 1.0;
      redraw_dirty_ = true;
    }
    wake();
    return true;
  }

  bool show() override {
    if (!realized_.load(std::memory_order_acquire)) return false;
    {
      std::lock_guard<std::mutex> lk(mu_);
      visible_ = true;
      visibility_dirty_ = true;
      redraw_dirty_ = true;
    }
    wake();
    return true;
  }

  bool hide() override {
    {
      std::lock_guard<std::mutex> lk(mu_);
      visible_ = false;
      visibility_dirty_ = true;
    }
    wake();
    return true;
  }

  void destroy() override {
    stop_.store(true, std::memory_order_release);
    wake();
    if (ui_thread_.joinable()) {
      if (ui_thread_.get_id() != std::this_thread::get_id()) {
        ui_thread_.join();
      } else {
        ui_thread_.detach();
      }
    }
    close_wake_pipe();
    realized_.store(false, std::memory_order_release);
    renderer_.reset();
  }

  void request_redraw() override {
    if (!realized_.load(std::memory_order_acquire)) return;
    {
      std::lock_guard<std::mutex> lk(mu_);
      redraw_dirty_ = true;
    }
    wake();
  }

  bool open_file_dialog(CustomSlot slot, std::string& out_path) override {
    const bool is_cab = (slot == CustomSlot::kCabAIr || slot == CustomSlot::kCabBIr);
    const bool is_reverb_ir = (slot == CustomSlot::kReverbIr);
    const std::string title = is_cab ? "Select Cabinet IR or NAM"
                                     : (is_reverb_ir ? "Select WAV Impulse Response" : "Select NAM Profile");
    const std::string filter = is_cab ? "Cabinet IR or NAM | *.wav *.WAV *.nam *.json"
                                      : (is_reverb_ir ? "WAV Impulse Response | *.wav *.WAV"
                                                      : "NAM Profile | *.nam *.json");
    return run_cmd_capture_stdout(
        {"zenity", "--file-selection", "--title=" + title, "--file-filter=" + filter,
         "--file-filter=All Files | *"},
        out_path) &&
           !out_path.empty();
  }

  bool open_files_dialog(CustomSlot slot, std::vector<std::string>& out_paths) override {
    out_paths.clear();
    const bool is_cab = (slot == CustomSlot::kCabAIr || slot == CustomSlot::kCabBIr);
    const bool is_reverb_ir = (slot == CustomSlot::kReverbIr);
    const std::string title = is_cab ? "Select Cabinet IRs or NAMs"
                                     : (is_reverb_ir ? "Select WAV Impulse Responses" : "Select NAM Profiles");
    const std::string filter = is_cab ? "Cabinet IR or NAM | *.wav *.WAV *.nam *.json"
                                      : (is_reverb_ir ? "WAV Impulse Response | *.wav *.WAV"
                                                      : "NAM Profile | *.nam *.json");
    std::string raw;
    if (!run_cmd_capture_stdout({"zenity", "--file-selection", "--multiple", "--separator=\n",
                                 "--title=" + title, "--file-filter=" + filter,
                                 "--file-filter=All Files | *"},
                                raw) ||
        raw.empty()) {
      return false;
    }
    size_t start = 0;
    while (start < raw.size()) {
      const size_t nl = raw.find('\n', start);
      const std::string item =
          (nl == std::string::npos) ? raw.substr(start) : raw.substr(start, nl - start);
      if (!item.empty()) out_paths.push_back(item);
      if (nl == std::string::npos) break;
      start = nl + 1u;
    }
    return !out_paths.empty();
  }

  bool open_slot_vst3_dialog(int32_t /*uid*/, std::string& out_path) override {
    return run_cmd_capture_stdout(
        {"zenity", "--file-selection", "--directory", "--title=Select VST3 Bundle (.vst3)"},
        out_path) &&
           !out_path.empty();
  }

  bool save_bundle_dialog(const std::string& default_name, std::string& out_path) override {
    const std::string fname = default_name.empty() ? "Preset.namrig" : default_name;
    return run_cmd_capture_stdout(
        {"zenity", "--file-selection", "--save", "--confirm-overwrite",
         "--title=Export NamStage Rig Bundle", "--filename=" + fname,
         "--file-filter=NamStage Rig Bundle | *.namrig"},
        out_path) &&
           !out_path.empty();
  }

  bool open_bundle_dialog(std::string& out_path) override {
    return run_cmd_capture_stdout(
        {"zenity", "--file-selection", "--title=Import NamStage Rig Bundle",
         "--file-filter=NamStage Rig Bundle | *.namrig", "--file-filter=All Files | *"},
        out_path) &&
           !out_path.empty();
  }

  bool save_wav_dialog(const std::string& default_name, std::string& out_path) override {
    const std::string fname = default_name.empty() ? "Loop.wav" : default_name;
    return run_cmd_capture_stdout(
        {"zenity", "--file-selection", "--save", "--confirm-overwrite",
         "--title=Export Looper WAV", "--filename=" + fname,
         "--file-filter=WAV Audio | *.wav"},
        out_path) &&
           !out_path.empty();
  }

  bool open_directory_dialog(const std::string& title, std::string& out_dir) override {
    const std::string t = title.empty() ? "Select Folder" : title;
    return run_cmd_capture_stdout(
        {"zenity", "--file-selection", "--directory", "--title=" + t}, out_dir) &&
           !out_dir.empty();
  }

  bool open_folder(const std::string& dir_path) override {
    if (dir_path.empty()) return false;
    return spawn_detached_cmd({"xdg-open", dir_path});
  }

  bool reveal_in_finder(const std::string& file_path) override {
    if (file_path.empty()) return false;
    const std::filesystem::path p(file_path);
    const std::string dir = p.has_parent_path() ? p.parent_path().string() : file_path;
    return spawn_detached_cmd({"xdg-open", dir});
  }

  bool move_file_to_trash(const std::string& file_path) override {
    if (file_path.empty()) return false;
    std::string out;
    if (run_cmd_capture_stdout({"gio", "trash", file_path}, out)) return true;
    std::error_code ec;
    return std::filesystem::remove(std::filesystem::path(file_path), ec);
  }

 private:
  void wake() noexcept {
    if (wake_pipe_[1] >= 0) {
      const char b = 1;
      const ssize_t r = ::write(wake_pipe_[1], &b, 1);
      (void)r;
    }
  }

  void drain_wake() noexcept {
    if (wake_pipe_[0] >= 0) {
      char buf[64];
      while (::read(wake_pipe_[0], buf, sizeof(buf)) > 0) {}
    }
  }

  void close_wake_pipe() noexcept {
    if (wake_pipe_[0] >= 0) {
      ::close(wake_pipe_[0]);
      wake_pipe_[0] = -1;
    }
    if (wake_pipe_[1] >= 0) {
      ::close(wake_pipe_[1]);
      wake_pipe_[1] = -1;
    }
  }

  void apply_cursor_hint(Display* dpy, Window win) {
    if (!dpy || !win || !renderer_) return;
    const UiCursorHint hint = renderer_->cursor_hint();
    if (hint == last_cursor_hint_) return;
    last_cursor_hint_ = hint;
    unsigned int shape = XC_left_ptr;
    switch (hint) {
      case UiCursorHint::kPointer: shape = XC_hand2; break;
      case UiCursorHint::kCopy: shape = XC_crosshair; break;
      case UiCursorHint::kDelete: shape = XC_X_cursor; break;
      case UiCursorHint::kDrag: shape = XC_fleur; break;
      case UiCursorHint::kResizeNwSe: shape = XC_bottom_right_corner; break;
      case UiCursorHint::kResizeNs: shape = XC_sb_v_double_arrow; break;
      case UiCursorHint::kResizeEw: shape = XC_sb_h_double_arrow; break;
      case UiCursorHint::kDefault:
      default: shape = XC_left_ptr; break;
    }
    Cursor c = XCreateFontCursor(dpy, shape);
    if (c) {
      XDefineCursor(dpy, win, c);
      XFreeCursor(dpy, c);
    }
  }

  double effective_scale_for(uint32_t w, uint32_t h) const noexcept {
    const double fit = std::min(static_cast<double>(w) / static_cast<double>(kMinViewportW),
                                static_cast<double>(h) / static_cast<double>(kMinViewportH));
    return std::clamp(std::min(scale_, fit), 0.5, 4.0);
  }

  void paint_frame(Display* dpy, Window win, GC gc, Visual* visual, int depth,
                   uint32_t w, uint32_t h) {
    if (!dpy || !win || !gc || !renderer_ || w == 0 || h == 0) return;

    const double render_scale = effective_scale_for(w, h);
    renderer_->sync_from_bridge();
    renderer_->set_viewport_size(static_cast<float>(static_cast<double>(w) / render_scale),
                                 static_cast<float>(static_cast<double>(h) / render_scale),
                                 static_cast<float>(render_scale));
    renderer_->render(backbuffer_, static_cast<float>(render_scale),
                      static_cast<int>(w), static_cast<int>(h));

    BLImageData data{};
    if (backbuffer_.get_data(&data) != BL_SUCCESS || !data.pixel_data) return;

    XImage ximg{};
    ximg.width = static_cast<int>(w);
    ximg.height = static_cast<int>(h);
    ximg.xoffset = 0;
    ximg.format = ZPixmap;
    ximg.data = reinterpret_cast<char*>(data.pixel_data);
    ximg.byte_order = LSBFirst;
    ximg.bitmap_unit = 32;
    ximg.bitmap_bit_order = LSBFirst;
    ximg.bitmap_pad = 32;
    ximg.depth = depth;
    ximg.bytes_per_line = static_cast<int>(data.stride);
    ximg.bits_per_pixel = 32;
    ximg.red_mask = visual ? visual->red_mask : 0x00FF0000UL;
    ximg.green_mask = visual ? visual->green_mask : 0x0000FF00UL;
    ximg.blue_mask = visual ? visual->blue_mask : 0x000000FFUL;
    XInitImage(&ximg);

    XPutImage(dpy, win, gc, &ximg, 0, 0, 0, 0, w, h);
    XFlush(dpy);
  }

  void run_x11_loop() {
    Display* dpy = XOpenDisplay(nullptr);
    if (!dpy) {
      std::lock_guard<std::mutex> lk(mu_);
      init_ok_ = false;
      init_done_ = true;
      cv_.notify_all();
      return;
    }

    XWindowAttributes parent_attrs{};
    int depth = DefaultDepth(dpy, DefaultScreen(dpy));
    Visual* visual = DefaultVisual(dpy, DefaultScreen(dpy));
    Colormap cmap = DefaultColormap(dpy, DefaultScreen(dpy));
    if (XGetWindowAttributes(dpy, parent_win_, &parent_attrs) != 0 && parent_attrs.visual) {
      depth = parent_attrs.depth;
      visual = parent_attrs.visual;
      cmap = parent_attrs.colormap;
    }

    uint32_t cur_w = 1;
    uint32_t cur_h = 1;
    {
      std::lock_guard<std::mutex> lk(mu_);
      cur_w = std::max<uint32_t>(1u, width_px_);
      cur_h = std::max<uint32_t>(1u, height_px_);
    }

    XSetWindowAttributes swa{};
    swa.background_pixmap = None;
    swa.border_pixel = 0;
    swa.colormap = cmap;
    swa.event_mask = ExposureMask | StructureNotifyMask | PointerMotionMask | ButtonPressMask |
                     ButtonReleaseMask | KeyPressMask | KeyReleaseMask | EnterWindowMask |
                     LeaveWindowMask | FocusChangeMask;

    Window win = XCreateWindow(dpy, parent_win_, 0, 0, cur_w, cur_h, 0, depth, InputOutput, visual,
                               CWBackPixmap | CWBorderPixel | CWColormap | CWEventMask, &swa);
    if (!win) {
      XCloseDisplay(dpy);
      std::lock_guard<std::mutex> lk(mu_);
      init_ok_ = false;
      init_done_ = true;
      cv_.notify_all();
      return;
    }

    GC gc = XCreateGC(dpy, win, 0, nullptr);
    XFlush(dpy);

    {
      std::lock_guard<std::mutex> lk(mu_);
      init_ok_ = true;
      init_done_ = true;
      cv_.notify_all();
    }

    const int xfd = ConnectionNumber(dpy);
    bool is_mapped = false;
    auto last_paint = std::chrono::steady_clock::now() - std::chrono::milliseconds(50);

    while (!stop_.load(std::memory_order_acquire)) {
      bool need_resize = false;
      bool need_vis = false;
      bool want_vis = false;
      bool need_redraw = false;
      {
        std::lock_guard<std::mutex> lk(mu_);
        if (size_dirty_) {
          cur_w = std::max<uint32_t>(1u, width_px_);
          cur_h = std::max<uint32_t>(1u, height_px_);
          size_dirty_ = false;
          need_resize = true;
        }
        if (visibility_dirty_) {
          want_vis = visible_;
          visibility_dirty_ = false;
          need_vis = true;
        }
        if (redraw_dirty_) {
          redraw_dirty_ = false;
          need_redraw = true;
        }
      }

      if (need_resize) {
        XResizeWindow(dpy, win, cur_w, cur_h);
        XFlush(dpy);
        need_redraw = true;
      }
      if (need_vis) {
        if (want_vis) {
          XMapWindow(dpy, win);
          is_mapped = true;
          need_redraw = true;
        } else {
          XUnmapWindow(dpy, win);
          is_mapped = false;
        }
        XFlush(dpy);
      }

      while (XPending(dpy) > 0) {
        XEvent ev{};
        XNextEvent(dpy, &ev);
        const double sx = effective_scale_for(cur_w, cur_h);
        const double sy = sx;

        switch (ev.type) {
          case Expose:
            if (ev.xexpose.count == 0) need_redraw = true;
            break;

          case ConfigureNotify:
            if (ev.xconfigure.width > 0 && ev.xconfigure.height > 0) {
              cur_w = static_cast<uint32_t>(ev.xconfigure.width);
              cur_h = static_cast<uint32_t>(ev.xconfigure.height);
              need_redraw = true;
            }
            break;

          case ButtonPress: {
            const float lx = static_cast<float>(static_cast<double>(ev.xbutton.x) / sx);
            const float ly = static_cast<float>(static_cast<double>(ev.xbutton.y) / sy);
            const uint32_t mods = x11_mods(ev.xbutton.state);
            if (ev.xbutton.button == 4 || ev.xbutton.button == 5 ||
                ev.xbutton.button == 6 || ev.xbutton.button == 7) {
              const float dy = (ev.xbutton.button == 4) ? 1.0f : ((ev.xbutton.button == 5) ? -1.0f : 0.0f);
              const float dx = (ev.xbutton.button == 6) ? 1.0f : ((ev.xbutton.button == 7) ? -1.0f : 0.0f);
              if (renderer_->on_scroll(lx, ly, dx, dy, mods)) need_redraw = true;
            } else {
              XSetInputFocus(dpy, win, RevertToParent, CurrentTime);
              const uint32_t btn =
                  (ev.xbutton.button == Button1) ? 1u : ((ev.xbutton.button == Button3) ? 2u : 3u);
              if (renderer_->on_pointer_down(lx, ly, btn, mods, steady_seconds_now())) {
                need_redraw = true;
              }
              apply_cursor_hint(dpy, win);
            }
            break;
          }

          case ButtonRelease: {
            if (ev.xbutton.button >= 4 && ev.xbutton.button <= 7) break;
            const float lx = static_cast<float>(static_cast<double>(ev.xbutton.x) / sx);
            const float ly = static_cast<float>(static_cast<double>(ev.xbutton.y) / sy);
            const uint32_t mods = x11_mods(ev.xbutton.state);
            const uint32_t btn =
                (ev.xbutton.button == Button1) ? 1u : ((ev.xbutton.button == Button3) ? 2u : 3u);
            if (renderer_->on_pointer_up(lx, ly, btn, mods)) need_redraw = true;
            apply_cursor_hint(dpy, win);
            break;
          }

          case MotionNotify: {
            const float lx = static_cast<float>(static_cast<double>(ev.xmotion.x) / sx);
            const float ly = static_cast<float>(static_cast<double>(ev.xmotion.y) / sy);
            if (renderer_->on_pointer_move(lx, ly, x11_mods(ev.xmotion.state))) {
              need_redraw = true;
            }
            apply_cursor_hint(dpy, win);
            break;
          }

          case KeyPress: {
            const uint32_t mods = x11_mods(ev.xkey.state);
            const bool ctrl = (mods & kModCtrl) != 0u;
            const bool text_active = renderer_->is_text_input_active();
            char text_buf[32]{};
            KeySym sym = NoSymbol;
            const int nchars = XLookupString(&ev.xkey, text_buf, sizeof(text_buf) - 1, &sym, nullptr);

            if (text_active && ctrl) {
              if (sym == XK_a || sym == XK_A) {
                renderer_->text_select_all();
                need_redraw = true;
                break;
              }
              if (sym == XK_c || sym == XK_C) {
                set_clipboard_utf8(renderer_->text_copy_selection());
                break;
              }
              if (sym == XK_x || sym == XK_X) {
                set_clipboard_utf8(renderer_->text_cut_selection());
                need_redraw = true;
                break;
              }
              if (sym == XK_v || sym == XK_V) {
                const std::string clip = get_clipboard_utf8();
                if (!clip.empty() && renderer_->text_paste(clip.c_str())) need_redraw = true;
                break;
              }
              if (sym == XK_BackSpace) {
                if (renderer_->text_delete_word_backward()) need_redraw = true;
                break;
              }
            }

            uint32_t mapped = 0u;
            switch (sym) {
              case XK_Escape: mapped = 27u; break;
              case XK_BackSpace: mapped = 8u; break;
              case XK_Delete: mapped = 127u; break;
              case XK_Return:
              case XK_KP_Enter: mapped = 13u; break;
              case XK_Home: mapped = 0xE034u; break;
              case XK_End: mapped = 0xE033u; break;
              case XK_Left: mapped = 0xE035u; break;
              case XK_Up: mapped = 0xE036u; break;
              case XK_Right: mapped = 0xE037u; break;
              case XK_Down: mapped = 0xE038u; break;
              case XK_space:
                if (!text_active && renderer_->snapshot().looper_open) {
                  mapped = static_cast<uint32_t>(' ');
                }
                break;
              case XK_comma: mapped = static_cast<uint32_t>(','); break;
              default:
                if (!text_active && sym >= XK_a && sym <= XK_z) {
                  mapped = static_cast<uint32_t>(sym);
                } else if (!text_active && sym >= XK_A && sym <= XK_Z) {
                  mapped = static_cast<uint32_t>(sym + ('a' - 'A'));
                } else if (!text_active && sym >= XK_1 && sym <= XK_8) {
                  mapped = static_cast<uint32_t>(sym);
                }
                break;
            }

            if (mapped != 0u && renderer_->on_key_down(mapped, mods)) {
              need_redraw = true;
            } else if (text_active && !ctrl && nchars > 0 &&
                       static_cast<unsigned char>(text_buf[0]) >= 32u &&
                       static_cast<unsigned char>(text_buf[0]) != 127u) {
              text_buf[nchars] = '\0';
              if (renderer_->on_text_input(text_buf)) need_redraw = true;
            }
            break;
          }

          default:
            break;
        }
      }

      const auto now = std::chrono::steady_clock::now();
      const auto elapsed_ms =
          std::chrono::duration_cast<std::chrono::milliseconds>(now - last_paint).count();
      if (is_mapped && (need_redraw || elapsed_ms >= 33)) {
        paint_frame(dpy, win, gc, visual, depth, cur_w, cur_h);
        last_paint = std::chrono::steady_clock::now();
      }

      struct pollfd pfds[2]{};
      pfds[0].fd = xfd;
      pfds[0].events = POLLIN;
      pfds[1].fd = wake_pipe_[0];
      pfds[1].events = POLLIN;
      ::poll(pfds, 2, is_mapped ? 30 : 100);
      if (pfds[1].revents & POLLIN) drain_wake();
    }

    if (gc) XFreeGC(dpy, gc);
    if (win) XDestroyWindow(dpy, win);
    XCloseDisplay(dpy);
  }

  UiHostBridge* bridge_ = nullptr;
  std::unique_ptr<UiRenderer> renderer_;
  Window parent_win_ = 0;
  BLImage backbuffer_;
  double scale_ = 1.0;
  uint32_t width_px_ = kWinWidth;
  uint32_t height_px_ = kWinHeight;
  bool visible_ = false;
  bool size_dirty_ = false;
  bool visibility_dirty_ = false;
  bool redraw_dirty_ = false;
  bool init_done_ = false;
  bool init_ok_ = false;
  UiCursorHint last_cursor_hint_ = UiCursorHint::kDefault;
  std::atomic<bool> realized_{false};
  std::atomic<bool> stop_{false};
  int wake_pipe_[2]{-1, -1};
  std::mutex mu_;
  std::condition_variable cv_;
  std::thread ui_thread_;
};

}  // namespace

std::unique_ptr<UiPlatformView> UiPlatformView::create_native() {
  return std::make_unique<LinuxPlatformView>();
}

}  // namespace rt_amp::ui
