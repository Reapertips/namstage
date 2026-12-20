#include "plugin/rt_amp_plugin.h"
#include "standalone/LinuxAudioMidiEngine.h"
#include "standalone/StandaloneSession.h"
#include "ui/UiState.h"

#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <clap/clap.h>
#include <clap/ext/gui.h>
#include <poll.h>

#include <algorithm>
#include <atomic>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>

namespace {

constexpr uint32_t kDefaultWinW = 1040;
constexpr uint32_t kDefaultWinH = 624;

std::atomic<bool> g_quit_requested{false};

void on_sigint(int) { g_quit_requested.store(true, std::memory_order_release); }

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

struct StandaloneLinuxState {
  Display* dpy = nullptr;
  Window win = 0;
  const clap_plugin_t* plugin = nullptr;
  const clap_plugin_gui_t* gui = nullptr;
  bool syncing_resize = false;
};

void on_standalone_plugin_resize(void* ctx, uint32_t w, uint32_t h) {
  auto* app = static_cast<StandaloneLinuxState*>(ctx);
  if (!app || !app->dpy || !app->win || app->syncing_resize || w < 400u || h < 240u) return;
  app->syncing_resize = true;
  XResizeWindow(app->dpy, app->win, w, h);
  XFlush(app->dpy);
  if (app->gui && app->plugin) {
    app->gui->set_size(app->plugin, w, h);
  }
  app->syncing_resize = false;
}

}  // namespace

int main(int argc, char** argv) {
  std::string startup_slug;
  for (int i = 1; i < argc; ++i) {
    char slug[128]{};
    if (rt_amp::parse_namstage_rig_deep_link(argv[i], slug, sizeof(slug))) {
      startup_slug = slug;
      break;
    }
  }
  std::signal(SIGINT, on_sigint);
  std::signal(SIGTERM, on_sigint);

  Display* dpy = XOpenDisplay(nullptr);
  if (!dpy) {
    std::fprintf(stderr, "NamStage: failed to open X11 display (is DISPLAY set?)\n");
    return 1;
  }

  const clap_plugin_t* plugin = rt_amp::create_plugin(&gStandaloneClapHost);
  if (!plugin || !plugin->init || !plugin->init(plugin)) {
    std::fprintf(stderr, "NamStage: failed to initialize plugin\n");
    XCloseDisplay(dpy);
    return 1;
  }

  auto engine = std::make_unique<rt_amp::standalone::LinuxAudioMidiEngine>(plugin);
  rt_amp::attach_standalone_audio_bridge(plugin, engine.get());

  if (!rt_amp::standalone::load_standalone_session(plugin)) {
    const std::string saved_id = engine->saved_last_preset_id();
    if (!saved_id.empty()) {
      if (auto* bridge = rt_amp::get_ui_bridge(plugin)) {
        bridge->select_preset_by_id(saved_id);
      }
    }
  }

  const auto* gui =
      static_cast<const clap_plugin_gui_t*>(plugin->get_extension(plugin, CLAP_EXT_GUI));
  if (!gui || !gui->create(plugin, CLAP_WINDOW_API_X11, false)) {
    std::fprintf(stderr, "NamStage: failed to create X11 GUI\n");
    plugin->destroy(plugin);
    XCloseDisplay(dpy);
    return 1;
  }

  uint32_t win_w = kDefaultWinW;
  uint32_t win_h = kDefaultWinH;
  gui->get_size(plugin, &win_w, &win_h);
  win_w = std::max(win_w, 640u);
  win_h = std::max(win_h, 384u);

  const int screen = DefaultScreen(dpy);
  Window win = XCreateSimpleWindow(dpy, RootWindow(dpy, screen), 80, 60, win_w, win_h, 0,
                                   BlackPixel(dpy, screen), BlackPixel(dpy, screen));
  if (!win) {
    gui->destroy(plugin);
    plugin->destroy(plugin);
    XCloseDisplay(dpy);
    return 1;
  }

  XStoreName(dpy, win, "NamStage");
  XClassHint* ch = XAllocClassHint();
  if (ch) {
    ch->res_name = const_cast<char*>("namstage");
    ch->res_class = const_cast<char*>("NamStage");
    XSetClassHint(dpy, win, ch);
    XFree(ch);
  }

  XSizeHints* sh = XAllocSizeHints();
  if (sh) {
    sh->flags = PMinSize | PAspect;
    sh->min_width = 780;
    sh->min_height = 468;
    sh->min_aspect.x = static_cast<int>(kDefaultWinW);
    sh->min_aspect.y = static_cast<int>(kDefaultWinH);
    sh->max_aspect.x = static_cast<int>(kDefaultWinW);
    sh->max_aspect.y = static_cast<int>(kDefaultWinH);
    XSetWMNormalHints(dpy, win, sh);
    XFree(sh);
  }

  Atom wm_delete = XInternAtom(dpy, "WM_DELETE_WINDOW", False);
  XSetWMProtocols(dpy, win, &wm_delete, 1);
  XSelectInput(dpy, win, StructureNotifyMask);

  StandaloneLinuxState app{};
  app.dpy = dpy;
  app.win = win;
  app.plugin = plugin;
  app.gui = gui;
  rt_amp::set_standalone_resize_callback(plugin, &on_standalone_plugin_resize, &app);

  clap_window_t cw{};
  cw.api = CLAP_WINDOW_API_X11;
  cw.x11 = static_cast<clap_xwnd>(win);
  if (!gui->set_parent(plugin, &cw)) {
    std::fprintf(stderr, "NamStage: failed to attach X11 GUI\n");
    XDestroyWindow(dpy, win);
    gui->destroy(plugin);
    plugin->destroy(plugin);
    XCloseDisplay(dpy);
    return 1;
  }

  XMapWindow(dpy, win);
  gui->show(plugin);
  XFlush(dpy);

  if (!startup_slug.empty()) {
    rt_amp::open_community_rig_by_slug(plugin, startup_slug.c_str());
  }

  engine->start();

  const int xfd = ConnectionNumber(dpy);
  while (!g_quit_requested.load(std::memory_order_acquire)) {
    struct pollfd pfd{};
    pfd.fd = xfd;
    pfd.events = POLLIN;
    if (::poll(&pfd, 1, 25) > 0) {
      while (XPending(dpy) > 0) {
        XEvent ev{};
        XNextEvent(dpy, &ev);
        if (ev.type == ClientMessage &&
            static_cast<Atom>(ev.xclient.data.l[0]) == wm_delete) {
          g_quit_requested.store(true, std::memory_order_release);
          break;
        }
        if (ev.type == ConfigureNotify && !app.syncing_resize) {
          const uint32_t nw = static_cast<uint32_t>(std::max(1, ev.xconfigure.width));
          const uint32_t nh = static_cast<uint32_t>(std::max(1, ev.xconfigure.height));
          if (nw != win_w || nh != win_h) {
            win_w = nw;
            win_h = nh;
            gui->set_size(plugin, win_w, win_h);
          }
        }
      }
    }
    rt_amp::drain_external_midi_on_main_thread(plugin);
  }

  rt_amp::standalone::save_standalone_session(plugin);
  if (auto* bridge = rt_amp::get_ui_bridge(plugin)) {
    rt_amp::ui::UiSnapshot snap{};
    bridge->read_snapshot(snap);
    if (!snap.active_preset_id.empty()) {
      engine->save_last_preset_id(snap.active_preset_id);
    }
  }

  engine->stop();
  rt_amp::set_standalone_resize_callback(plugin, nullptr, nullptr);
  rt_amp::attach_standalone_audio_bridge(plugin, nullptr);
  gui->hide(plugin);
  gui->destroy(plugin);
  XDestroyWindow(dpy, win);
  plugin->destroy(plugin);
  XCloseDisplay(dpy);
  return 0;
}
