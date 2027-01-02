#include "plugin/rt_amp_plugin.h"
#include "standalone/MacAudioMidiEngine.h"
#include "standalone/StandaloneSession.h"
#include "ui/UiState.h"

#import <AVFoundation/AVFoundation.h>
#import <AppKit/AppKit.h>
#include <clap/clap.h>
#include <clap/ext/gui.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <memory>

namespace {

constexpr uint32_t kDefaultWinW = 1040;
constexpr uint32_t kDefaultWinH = 624;
NSString* const kDevFactoryModeDefaultsKey = @"NamStageDeveloperFactoryMode";

static BOOL is_developer_bundle() {
  id val = [[[NSBundle mainBundle] infoDictionary] objectForKey:@"NamStageDeveloperMode"];
  return ([val respondsToSelector:@selector(boolValue)] && [val boolValue]);
}

static NSString* developer_sandbox_root() {
  return [NSHomeDirectory()
      stringByAppendingPathComponent:@"Library/Application Support/Reapertips/NamStage Developer"];
}

static NSString* developer_presets_dir() {
  return [developer_sandbox_root() stringByAppendingPathComponent:@"Presets"];
}

static NSString* developer_assets_dir() {
  return [developer_sandbox_root() stringByAppendingPathComponent:@"Assets"];
}

static void seed_developer_audio_config_if_needed() {
  NSFileManager* fm = [NSFileManager defaultManager];
  NSString* assetsDir = developer_assets_dir();
  [fm createDirectoryAtPath:assetsDir withIntermediateDirectories:YES attributes:nil error:nil];
  [fm createDirectoryAtPath:developer_presets_dir()
      withIntermediateDirectories:YES
                       attributes:nil
                            error:nil];

  NSString* dstCfg = [assetsDir stringByAppendingPathComponent:@"standalone_audio.json"];
  if ([fm fileExistsAtPath:dstCfg]) return;

  NSString* srcCfg = [NSHomeDirectory()
      stringByAppendingPathComponent:
          @"Library/Application Support/Reapertips/NamStage/standalone_audio.json"];
  NSData* data = [NSData dataWithContentsOfFile:srcCfg];
  if (!data) return;
  id parsed = [NSJSONSerialization JSONObjectWithData:data
                                              options:NSJSONReadingMutableContainers
                                                error:nil];
  if ([parsed isKindOfClass:[NSMutableDictionary class]]) {
    [(NSMutableDictionary*)parsed setObject:@"" forKey:@"last_preset_id"];
    NSData* outData = [NSJSONSerialization dataWithJSONObject:parsed
                                                      options:NSJSONWritingPrettyPrinted
                                                        error:nil];
    if (outData) {
      [outData writeToFile:dstCfg atomically:YES];
    }
  }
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

}  // namespace

@interface TipRigAppDelegate : NSObject <NSApplicationDelegate, NSWindowDelegate>
@property(nonatomic, strong) NSWindow* window;
@property(nonatomic, assign) const clap_plugin_t* plugin;
@property(nonatomic, assign) const clap_plugin_gui_t* gui;
@property(nonatomic, assign) BOOL syncingResize;
@property(nonatomic, assign) BOOL developerBuild;
@property(nonatomic, assign) BOOL factoryModeEnabled;
@property(nonatomic, assign) BOOL skipSessionSaveOnTerminate;
@property(nonatomic, strong) NSMenuItem* factoryModeMenuItem;
@property(nonatomic, copy) NSString* pendingDeepLinkSlug;
- (void)resizeWindowToWidth:(uint32_t)w height:(uint32_t)h;
@end

static void on_standalone_plugin_resize(void* ctx, uint32_t w, uint32_t h) {
  TipRigAppDelegate* del = (__bridge TipRigAppDelegate*)ctx;
  if (del) {
    [del resizeWindowToWidth:w height:h];
  }
}

@implementation TipRigAppDelegate {
  std::unique_ptr<rt_amp::standalone::MacAudioMidiEngine> _engine;
}

- (void)relaunchSelf {
  NSString* bundlePath = [[NSBundle mainBundle] bundlePath];
  if (bundlePath.length > 0) {
    [NSTask launchedTaskWithLaunchPath:@"/usr/bin/open" arguments:@[@"-n", bundlePath]];
  }
  [NSApp terminate:nil];
}

- (void)toggleDeveloperFactoryMode:(id)sender {
  (void)sender;
  const BOOL nextMode = !_factoryModeEnabled;
  NSAlert* alert = [[NSAlert alloc] init];
  alert.messageText = nextMode ? @"Switch to Factory Mode?" : @"Switch to Normal Mode?";
  alert.informativeText =
      nextMode
          ? @"NamStage Developer will relaunch in a clean Day-1 Factory sandbox (no personal presets or assets)."
          : @"NamStage Developer will relaunch using your regular NamStage presets and user assets.";
  [alert addButtonWithTitle:@"Switch & Relaunch"];
  [alert addButtonWithTitle:@"Cancel"];
  if ([alert runModal] != NSAlertFirstButtonReturn) return;

  [[NSUserDefaults standardUserDefaults] setBool:nextMode forKey:kDevFactoryModeDefaultsKey];
  [[NSUserDefaults standardUserDefaults] synchronize];
  [self relaunchSelf];
}

- (void)revealFactoryEditsFolder:(id)sender {
  (void)sender;
  NSString* dir = developer_presets_dir();
  [[NSFileManager defaultManager] createDirectoryAtPath:dir
                            withIntermediateDirectories:YES
                                             attributes:nil
                                                  error:nil];
  [[NSWorkspace sharedWorkspace] openURL:[NSURL fileURLWithPath:dir]];
}

- (void)resetFactorySandbox:(id)sender {
  (void)sender;
  NSAlert* alert = [[NSAlert alloc] init];
  alert.messageText = @"Reset Factory Sandbox?";
  alert.informativeText =
      @"Moves all edited presets and hidden factory overrides in NamStage Developer to Trash and relaunches with stock factory presets.";
  alert.alertStyle = NSAlertStyleWarning;
  [alert addButtonWithTitle:@"Reset & Relaunch"];
  [alert addButtonWithTitle:@"Cancel"];
  if ([alert runModal] != NSAlertFirstButtonReturn) return;

  NSFileManager* fm = [NSFileManager defaultManager];
  NSString* presetsDir = developer_presets_dir();
  if ([fm fileExistsAtPath:presetsDir]) {
    [fm trashItemAtURL:[NSURL fileURLWithPath:presetsDir] resultingItemURL:nil error:nil];
  }
  NSString* sessionFile =
      [developer_assets_dir() stringByAppendingPathComponent:@"standalone_session.json"];
  if ([fm fileExistsAtPath:sessionFile]) {
    [fm trashItemAtURL:[NSURL fileURLWithPath:sessionFile] resultingItemURL:nil error:nil];
  }
  [fm createDirectoryAtPath:presetsDir withIntermediateDirectories:YES attributes:nil error:nil];
  _skipSessionSaveOnTerminate = YES;
  [self relaunchSelf];
}

- (void)setupMenuBar {
  NSMenu* mainMenu = [[NSMenu alloc] init];
  NSString* appName = _developerBuild ? @"NamStage Developer" : @"NamStage";

  NSMenuItem* appItem = [[NSMenuItem alloc] init];
  NSMenu* appMenu = [[NSMenu alloc] initWithTitle:appName];
  [appMenu addItemWithTitle:[NSString stringWithFormat:@"About %@", appName]
                     action:@selector(orderFrontStandardAboutPanel:)
              keyEquivalent:@""];
  [appMenu addItem:[NSMenuItem separatorItem]];
  [appMenu addItemWithTitle:[NSString stringWithFormat:@"Hide %@", appName]
                     action:@selector(hide:)
              keyEquivalent:@"h"];
  [appMenu addItem:[NSMenuItem separatorItem]];
  [appMenu addItemWithTitle:[NSString stringWithFormat:@"Quit %@", appName]
                     action:@selector(terminate:)
              keyEquivalent:@"q"];
  [appItem setSubmenu:appMenu];
  [mainMenu addItem:appItem];

  NSMenuItem* editItem = [[NSMenuItem alloc] init];
  NSMenu* editMenu = [[NSMenu alloc] initWithTitle:@"Edit"];
  [editMenu addItemWithTitle:@"Cut" action:@selector(cut:) keyEquivalent:@"x"];
  [editMenu addItemWithTitle:@"Copy" action:@selector(copy:) keyEquivalent:@"c"];
  [editMenu addItemWithTitle:@"Paste" action:@selector(paste:) keyEquivalent:@"v"];
  [editMenu addItemWithTitle:@"Select All" action:@selector(selectAll:) keyEquivalent:@"a"];
  [editItem setSubmenu:editMenu];
  [mainMenu addItem:editItem];

  if (_developerBuild) {
    NSMenuItem* devItem = [[NSMenuItem alloc] init];
    NSMenu* devMenu = [[NSMenu alloc] initWithTitle:@"Developer"];
    NSMenuItem* fmItem = [[NSMenuItem alloc]
        initWithTitle:@"Factory Mode (Clean Day-1 Presets)"
               action:@selector(toggleDeveloperFactoryMode:)
        keyEquivalent:@"f"];
    [fmItem setKeyEquivalentModifierMask:NSEventModifierFlagCommand | NSEventModifierFlagOption];
    [fmItem setTarget:self];
    [fmItem setState:_factoryModeEnabled ? NSControlStateValueOn : NSControlStateValueOff];
    _factoryModeMenuItem = fmItem;
    [devMenu addItem:fmItem];

    [devMenu addItem:[NSMenuItem separatorItem]];
    NSMenuItem* revealItem = [[NSMenuItem alloc]
        initWithTitle:@"Reveal Factory Edits Folder"
               action:@selector(revealFactoryEditsFolder:)
        keyEquivalent:@""];
    [revealItem setTarget:self];
    [devMenu addItem:revealItem];

    NSMenuItem* resetItem = [[NSMenuItem alloc]
        initWithTitle:@"Reset Factory Sandbox..."
               action:@selector(resetFactorySandbox:)
        keyEquivalent:@""];
    [resetItem setTarget:self];
    [devMenu addItem:resetItem];

    [devItem setSubmenu:devMenu];
    [mainMenu addItem:devItem];
  }

  NSMenuItem* winItem = [[NSMenuItem alloc] init];
  NSMenu* winMenu = [[NSMenu alloc] initWithTitle:@"Window"];
  [winMenu addItemWithTitle:@"Minimize" action:@selector(performMiniaturize:) keyEquivalent:@""];
  [winMenu addItemWithTitle:@"Close" action:@selector(performClose:) keyEquivalent:@"w"];
  [winItem setSubmenu:winMenu];
  [mainMenu addItem:winItem];

  [NSApp setMainMenu:mainMenu];
}

- (void)resizeWindowToWidth:(uint32_t)w height:(uint32_t)h {
  if (!_window || _syncingResize || w < 400u || h < 240u) return;
  _syncingResize = YES;
  const NSRect curFrame = [_window frame];
  const NSRect curContent = [_window contentRectForFrameRect:curFrame];
  const NSRect targetContent =
      NSMakeRect(curContent.origin.x,
                 curContent.origin.y + curContent.size.height - static_cast<CGFloat>(h),
                 static_cast<CGFloat>(w), static_cast<CGFloat>(h));
  const NSRect targetFrame = [_window frameRectForContentRect:targetContent];
  [_window setFrame:targetFrame display:YES animate:NO];
  if (_gui && _plugin) {
    const NSSize actual = [[_window contentView] bounds].size;
    uint32_t rw = static_cast<uint32_t>(std::lround(actual.width));
    uint32_t rh = static_cast<uint32_t>(std::lround(actual.height));
    if (rw >= 400u && rh >= 240u) {
      _gui->set_size(_plugin, rw, rh);
    }
  }
  _syncingResize = NO;
}

- (void)applicationDidFinishLaunching:(NSNotification*)notification {
  (void)notification;
  _developerBuild = is_developer_bundle();
  if (_developerBuild) {
    NSUserDefaults* defs = [NSUserDefaults standardUserDefaults];
    if ([defs objectForKey:kDevFactoryModeDefaultsKey] == nil) {
      [defs setBool:YES forKey:kDevFactoryModeDefaultsKey];
      [defs synchronize];
    }
    _factoryModeEnabled = [defs boolForKey:kDevFactoryModeDefaultsKey];
    if (_factoryModeEnabled) {
      seed_developer_audio_config_if_needed();
      setenv("RT_AMP_PRESETS_DIR", [developer_presets_dir() UTF8String], 1);
      setenv("RT_AMP_USER_ASSETS_DIR", [developer_assets_dir() UTF8String], 1);
    }
  }

  [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
  if (NSString* iconPath = [[NSBundle mainBundle] pathForResource:@"AppIcon" ofType:@"icns"]) {
    if (NSImage* icon = [[NSImage alloc] initWithContentsOfFile:iconPath]) {
      [NSApp setApplicationIconImage:icon];
    }
  }
  [NSApp setAppearance:[NSAppearance appearanceNamed:NSAppearanceNameDarkAqua]];
  [self setupMenuBar];

  _plugin = rt_amp::create_plugin(&gStandaloneClapHost);
  if (!_plugin || !_plugin->init(_plugin)) {
    [NSApp terminate:nil];
    return;
  }

  _engine = std::make_unique<rt_amp::standalone::MacAudioMidiEngine>(_plugin);
  rt_amp::attach_standalone_audio_bridge(_plugin, _engine.get());
  rt_amp::set_standalone_resize_callback(_plugin, &on_standalone_plugin_resize,
                                         (__bridge void*)self);

  // U22: Restore full standalone session state BEFORE starting audio engine
  if (!rt_amp::standalone::load_standalone_session(_plugin)) {
    const std::string last_pid = _engine->saved_last_preset_id();
    if (!last_pid.empty()) {
      if (auto* bridge = rt_amp::get_ui_bridge(_plugin)) {
        bridge->select_preset_by_id(last_pid);
      }
    }
  }

  _engine->start();

  _gui = static_cast<const clap_plugin_gui_t*>(_plugin->get_extension(_plugin, CLAP_EXT_GUI));
  uint32_t init_w = kDefaultWinW;
  uint32_t init_h = kDefaultWinH;
  if (_gui && _gui->create(_plugin, CLAP_WINDOW_API_COCOA, false)) {
    _gui->get_size(_plugin, &init_w, &init_h);
  }

  const NSUInteger mask = NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                          NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable;
  const NSRect rect = NSMakeRect(0.0, 0.0, static_cast<CGFloat>(init_w), static_cast<CGFloat>(init_h));
  _window = [[NSWindow alloc] initWithContentRect:rect
                                        styleMask:mask
                                          backing:NSBackingStoreBuffered
                                            defer:NO];
  if (_developerBuild) {
    [_window setTitle:_factoryModeEnabled ? @"NamStage Developer [Factory Mode]"
                                          : @"NamStage Developer [Normal Mode]"];
  } else {
    [_window setTitle:@"NamStage"];
  }
  [_window setBackgroundColor:[NSColor colorWithSRGBRed:0x1F / 255.0
                                                  green:0x1E / 255.0
                                                   blue:0x1D / 255.0
                                                  alpha:1.0]];
  [_window setTitlebarAppearsTransparent:YES];
  [_window setContentMinSize:NSMakeSize(780.0, 468.0)];
  [_window setContentMaxSize:NSMakeSize(3840.0, 2160.0)];
  [_window setDelegate:self];
  [_window center];
  [_window setFrameAutosaveName:_developerBuild ? @"NamStageDeveloperMainWindow"
                                                : @"NamStageMainWindow"];

  if (_gui) {
    clap_window_t cw{};
    cw.api = CLAP_WINDOW_API_COCOA;
    cw.cocoa = (__bridge clap_nsview)[_window contentView];
    _gui->set_parent(_plugin, &cw);
    _gui->show(_plugin);
  }

  [_window makeKeyAndOrderFront:nil];
  [NSApp activateIgnoringOtherApps:YES];

  if (_pendingDeepLinkSlug.length > 0 && _plugin) {
    NSString* slug = [_pendingDeepLinkSlug copy];
    _pendingDeepLinkSlug = nil;
    rt_amp::open_community_rig_by_slug(_plugin, [slug UTF8String]);
  }

  // Prompt microphone/audio-interface permission cleanly on first launch if undecided
  if ([AVCaptureDevice authorizationStatusForMediaType:AVMediaTypeAudio] ==
      AVAuthorizationStatusNotDetermined) {
    [AVCaptureDevice requestAccessForMediaType:AVMediaTypeAudio
                             completionHandler:^(BOOL granted) {
                               if (granted) {
                                 dispatch_async(dispatch_get_main_queue(), ^{
                                   if (_engine) _engine->restart_audio_after_permission();
                                 });
                               }
                             }];
  }
}

- (void)application:(NSApplication*)application openURLs:(NSArray<NSURL*>*)urls {
  (void)application;
  for (NSURL* url in urls) {
    const char* raw = [[url absoluteString] UTF8String];
    char slug[128]{};
    if (!rt_amp::parse_namstage_rig_deep_link(raw, slug, sizeof(slug))) continue;
    if (_plugin && _window) {
      if ([_window isMiniaturized]) [_window deminiaturize:nil];
      [_window makeKeyAndOrderFront:nil];
      [NSApp activateIgnoringOtherApps:YES];
      rt_amp::open_community_rig_by_slug(_plugin, slug);
    } else {
      _pendingDeepLinkSlug = [NSString stringWithUTF8String:slug];
    }
    break;
  }
}

- (void)windowDidResize:(NSNotification*)notification {
  (void)notification;
  if (_syncingResize || !_window || !_gui || !_plugin) return;
  const NSSize sz = [[_window contentView] bounds].size;
  if (sz.width < 400.0 || sz.height < 240.0) return;
  uint32_t rw = static_cast<uint32_t>(std::lround(sz.width));
  uint32_t rh = static_cast<uint32_t>(std::lround(sz.height));
  _gui->adjust_size(_plugin, &rw, &rh);
  _syncingResize = YES;
  _gui->set_size(_plugin, rw, rh);
  _syncingResize = NO;
}

- (BOOL)windowShouldClose:(NSWindow*)sender {
  (void)sender;
  if (_plugin) {
    if (auto* bridge = rt_amp::get_ui_bridge(_plugin)) {
      rt_amp::ui::UiSnapshot snap{};
      bridge->read_snapshot(snap);
      if (snap.looper.timeline_samples > 0u) {
        NSAlert* alert = [[NSAlert alloc] init];
        alert.messageText = @"Unsaved Looper Audio";
        alert.informativeText = @"You have recorded Looper layers that will be lost on quit.";
        [alert addButtonWithTitle:@"Cancel"];
        [alert addButtonWithTitle:@"Quit Anyway"];
        alert.alertStyle = NSAlertStyleWarning;
        if ([alert runModal] == NSAlertFirstButtonReturn) {
          return NO;
        }
      }
    }
  }
  return YES;
}

- (NSApplicationTerminateReply)applicationShouldTerminate:(NSApplication*)sender {
  (void)sender;
  if (_plugin) {
    if (auto* bridge = rt_amp::get_ui_bridge(_plugin)) {
      rt_amp::ui::UiSnapshot snap{};
      bridge->read_snapshot(snap);
      if (snap.looper.timeline_samples > 0u) {
        NSAlert* alert = [[NSAlert alloc] init];
        alert.messageText = @"Unsaved Looper Audio";
        alert.informativeText = @"You have recorded Looper layers that will be lost on quit.";
        [alert addButtonWithTitle:@"Cancel"];
        [alert addButtonWithTitle:@"Quit Anyway"];
        alert.alertStyle = NSAlertStyleWarning;
        if ([alert runModal] == NSAlertFirstButtonReturn) {
          return NSTerminateCancel;
        }
      }
    }
  }
  return NSTerminateNow;
}

- (BOOL)applicationShouldTerminateAfterLastWindowClosed:(NSApplication*)sender {
  (void)sender;
  return YES;
}

- (void)windowWillClose:(NSNotification*)notification {
  (void)notification;
  if (_plugin && !_skipSessionSaveOnTerminate) {
    rt_amp::standalone::save_standalone_session(_plugin);
  }
}

- (void)applicationWillResignActive:(NSNotification*)notification {
  (void)notification;
  if (_plugin && !_skipSessionSaveOnTerminate) {
    rt_amp::standalone::save_standalone_session(_plugin);
  }
}

- (void)applicationWillTerminate:(NSNotification*)notification {
  (void)notification;
  if (_plugin && !_skipSessionSaveOnTerminate) {
    rt_amp::standalone::save_standalone_session(_plugin);
  }
  if (_plugin && _engine && !_skipSessionSaveOnTerminate) {
    if (auto* bridge = rt_amp::get_ui_bridge(_plugin)) {
      rt_amp::ui::UiSnapshot snap{};
      bridge->read_snapshot(snap);
      if (!snap.active_preset_id.empty()) {
        _engine->save_last_preset_id(snap.active_preset_id);
      }
    }
  }
  if (_gui && _plugin) {
    _gui->destroy(_plugin);
    _gui = nullptr;
  }
  if (_engine) {
    _engine->stop();
    _engine.reset();
  }
  if (_plugin) {
    _plugin->destroy(_plugin);
    _plugin = nullptr;
  }
}

@end

int main(int argc, const char* argv[]) {
  (void)argc;
  (void)argv;
  @autoreleasepool {
    NSApplication* app = [NSApplication sharedApplication];
    TipRigAppDelegate* delegate = [[TipRigAppDelegate alloc] init];
    [app setDelegate:delegate];
    [app run];
  }
  return 0;
}
