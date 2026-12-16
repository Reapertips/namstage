#include "ui/ExtFxEditorWindow.h"

#include "pluginterfaces/gui/iplugview.h"

#import <AppKit/AppKit.h>
#import <AudioToolbox/AudioToolbox.h>
#import <CoreAudioKit/CoreAudioKit.h>
#import <objc/runtime.h>

#include <algorithm>
#include <cmath>
#include <utility>

@class RtExtFxPanelDelegate;

namespace rt_amp::ui {
namespace {

class MacPlugFrame;

class MacExtFxEditorWindow final : public ExtFxEditorWindow {
 public:
  MacExtFxEditorWindow() = default;
  ~MacExtFxEditorWindow() override { close(); }

  bool init_vst3(const std::string& title, Steinberg::IPlugView* view,
                 std::function<void()> on_closed);
  bool init_au(const std::string& title, AUAudioUnit* au, std::function<void()> on_closed);

  bool is_open() const override { return open_ && panel_ != nil; }

  void bring_to_front() override {
    if (panel_) {
      [panel_ makeKeyAndOrderFront:nil];
    }
  }

  void close() override;

  void handle_user_window_close();
  void resize_content_to(int32_t w, int32_t h);
  void handle_host_live_resize(NSSize new_content_size);

 private:
  NSPanel* panel_ = nil;
  NSView* host_view_ = nil;
  NSViewController* au_vc_ = nil;
  RtExtFxPanelDelegate* delegate_ = nil;
  Steinberg::IPtr<Steinberg::IPlugView> vst3_view_;
  Steinberg::IPtr<MacPlugFrame> plug_frame_;
  std::function<void()> on_closed_;
  bool open_ = false;
  bool syncing_resize_ = false;
  bool closing_ = false;
};

class MacPlugFrame final : public Steinberg::IPlugFrame {
 public:
  explicit MacPlugFrame(MacExtFxEditorWindow* owner) : owner_(owner) { FUNKNOWN_CTOR }
  ~MacPlugFrame() noexcept { FUNKNOWN_DTOR }

  void detach_owner() noexcept { owner_ = nullptr; }

  DECLARE_FUNKNOWN_METHODS

  Steinberg::tresult PLUGIN_API resizeView(Steinberg::IPlugView* view,
                                           Steinberg::ViewRect* newSize) override {
    if (!view || !newSize || !owner_) return Steinberg::kInvalidArgument;
    const int32_t w = std::max<int32_t>(120, newSize->getWidth());
    const int32_t h = std::max<int32_t>(80, newSize->getHeight());
    if ([NSThread isMainThread]) {
      owner_->resize_content_to(w, h);
    } else {
      dispatch_sync(dispatch_get_main_queue(), ^{
        if (owner_) owner_->resize_content_to(w, h);
      });
    }
    return Steinberg::kResultOk;
  }

 private:
  MacExtFxEditorWindow* owner_ = nullptr;
};

IMPLEMENT_FUNKNOWN_METHODS(MacPlugFrame, Steinberg::IPlugFrame, Steinberg::IPlugFrame::iid)

}  // namespace
}  // namespace rt_amp::ui

@interface RtExtFxPanelDelegate : NSObject <NSWindowDelegate>
@property(nonatomic, assign) rt_amp::ui::MacExtFxEditorWindow* cppOwner;
@end

@implementation RtExtFxPanelDelegate
- (void)windowWillClose:(NSNotification*)notification {
  (void)notification;
  if (_cppOwner) {
    _cppOwner->handle_user_window_close();
  }
}

- (NSSize)windowWillResize:(NSWindow*)sender toSize:(NSSize)frameSize {
  (void)sender;
  (void)frameSize;
  return frameSize;
}

- (void)windowDidResize:(NSNotification*)notification {
  (void)notification;
  if (_cppOwner) {
    NSWindow* win = (NSWindow*)[notification object];
    if (win && [win contentView]) {
      _cppOwner->handle_host_live_resize([[win contentView] bounds].size);
    }
  }
}
@end

@interface RtAuParamSliderRow : NSObject
@property(nonatomic, strong) AUParameter* param;
@property(nonatomic, strong) NSSlider* slider;
@property(nonatomic, strong) NSTextField* valueLabel;
- (void)sliderChanged:(id)sender;
@end

@implementation RtAuParamSliderRow
- (void)sliderChanged:(id)sender {
  NSSlider* s = (NSSlider*)sender;
  if (_param && s) {
    [_param setValue:static_cast<AUValue>([s doubleValue])];
    if (_valueLabel) {
      AUValue v = static_cast<AUValue>([s doubleValue]);
      NSString* str = [_param stringFromValue:&v];
      _valueLabel.stringValue = str ? str : [NSString stringWithFormat:@"%.2f", v];
    }
  }
}
@end

namespace rt_amp::ui {
namespace {

NSView* build_generic_au_param_view(AUAudioUnit* au, CGFloat width, CGFloat height) {
  NSScrollView* scroll = [[NSScrollView alloc] initWithFrame:NSMakeRect(0, 0, width, height)];
  scroll.hasVerticalScroller = YES;
  scroll.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
  scroll.drawsBackground = YES;
  scroll.backgroundColor = [NSColor colorWithSRGBRed:0.09 green:0.10 blue:0.12 alpha:1.0];

  NSArray<AUParameter*>* params = au.parameterTree ? au.parameterTree.allParameters : @[];
  const CGFloat rowH = 34.0;
  const CGFloat pad = 14.0;
  const CGFloat docH = std::max(height, static_cast<CGFloat>(params.count) * rowH + pad * 2.0);
  NSView* doc = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, width - 16.0, docH)];

  CGFloat y = docH - pad - 24.0;
  for (AUParameter* p in params) {
    NSTextField* lbl =
        [NSTextField labelWithString:(p.displayName ? p.displayName : @"Parameter")];
    lbl.frame = NSMakeRect(pad, y, 160.0, 20.0);
    lbl.textColor = [NSColor colorWithWhite:0.88 alpha:1.0];
    lbl.font = [NSFont systemFontOfSize:12.0 weight:NSFontWeightMedium];
    [doc addSubview:lbl];

    NSSlider* sld = [[NSSlider alloc] initWithFrame:NSMakeRect(pad + 168.0, y, width - 290.0, 20.0)];
    sld.minValue = p.minValue;
    sld.maxValue = (p.maxValue > p.minValue) ? p.maxValue : (p.minValue + 1.0);
    sld.doubleValue = p.value;

    AUValue v = p.value;
    NSString* vstr = [p stringFromValue:&v];
    NSTextField* val =
        [NSTextField labelWithString:(vstr ? vstr : [NSString stringWithFormat:@"%.2f", v])];
    val.frame = NSMakeRect(width - 112.0, y, 86.0, 20.0);
    val.alignment = NSTextAlignmentRight;
    val.textColor = [NSColor colorWithSRGBRed:0.45 green:0.68 blue:1.0 alpha:1.0];
    val.font = [NSFont monospacedDigitSystemFontOfSize:11.5 weight:NSFontWeightSemibold];

    RtAuParamSliderRow* row = [[RtAuParamSliderRow alloc] init];
    row.param = p;
    row.slider = sld;
    row.valueLabel = val;
    sld.target = row;
    sld.action = @selector(sliderChanged:);
    objc_setAssociatedObject(sld, "rtAuRow", row, OBJC_ASSOCIATION_RETAIN_NONATOMIC);

    [doc addSubview:sld];
    [doc addSubview:val];
    y -= rowH;
  }
  scroll.documentView = doc;
  return scroll;
}

bool MacExtFxEditorWindow::init_vst3(const std::string& title, Steinberg::IPlugView* view,
                                     std::function<void()> on_closed) {
  if (!view) return false;
  if (view->isPlatformTypeSupported(Steinberg::kPlatformTypeNSView) != Steinberg::kResultTrue) {
    return false;
  }
  on_closed_ = std::move(on_closed);
  vst3_view_ = Steinberg::owned(view);

  Steinberg::ViewRect vr{0, 0, 800, 520};
  vst3_view_->getSize(&vr);
  const int32_t init_w = std::clamp<int32_t>(vr.getWidth(), 180, 1920);
  const int32_t init_h = std::clamp<int32_t>(vr.getHeight(), 120, 1200);

  const bool resizable = (vst3_view_->canResize() == Steinberg::kResultTrue);
  NSUInteger mask = NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                    NSWindowStyleMaskUtilityWindow;
  if (resizable) {
    mask |= NSWindowStyleMaskResizable;
  }

  const NSRect rect = NSMakeRect(0.0, 0.0, static_cast<CGFloat>(init_w),
                                 static_cast<CGFloat>(init_h));
  panel_ = [[NSPanel alloc] initWithContentRect:rect
                                      styleMask:mask
                                        backing:NSBackingStoreBuffered
                                          defer:NO];
  NSString* nsTitle = [NSString stringWithUTF8String:title.c_str()];
  [panel_ setTitle:(nsTitle ? nsTitle : @"NamStage · External FX")];
  [panel_ setFloatingPanel:NO];
  [panel_ setHidesOnDeactivate:NO];
  [panel_ setReleasedWhenClosed:NO];
  [panel_ setAppearance:[NSAppearance appearanceNamed:NSAppearanceNameDarkAqua]];

  host_view_ = [[NSView alloc] initWithFrame:rect];
  [host_view_ setAutoresizingMask:(NSViewWidthSizable | NSViewHeightSizable)];
  [host_view_ setAutoresizesSubviews:YES];
  [panel_ setContentView:host_view_];

  delegate_ = [[RtExtFxPanelDelegate alloc] init];
  delegate_.cppOwner = this;
  [panel_ setDelegate:delegate_];

  plug_frame_ = Steinberg::owned(new MacPlugFrame(this));
  vst3_view_->setFrame(plug_frame_.get());

  if (vst3_view_->attached((__bridge void*)host_view_, Steinberg::kPlatformTypeNSView) !=
      Steinberg::kResultOk) {
    close();
    return false;
  }

  // Query size again after attached() in case plugin resized
  Steinberg::ViewRect post_vr{0, 0, init_w, init_h};
  if (vst3_view_->getSize(&post_vr) == Steinberg::kResultOk &&
      post_vr.getWidth() >= 120 && post_vr.getHeight() >= 80) {
    resize_content_to(post_vr.getWidth(), post_vr.getHeight());
  }

  [panel_ center];
  [panel_ makeKeyAndOrderFront:nil];
  open_ = true;
  return true;
}

bool MacExtFxEditorWindow::init_au(const std::string& title, AUAudioUnit* au,
                                   std::function<void()> on_closed) {
  if (!au) return false;
  on_closed_ = std::move(on_closed);

  const CGFloat init_w = 560.0;
  const CGFloat init_h = 360.0;
  const NSRect rect = NSMakeRect(0.0, 0.0, init_w, init_h);
  NSUInteger mask = NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                    NSWindowStyleMaskUtilityWindow | NSWindowStyleMaskResizable;
  panel_ = [[NSPanel alloc] initWithContentRect:rect
                                      styleMask:mask
                                        backing:NSBackingStoreBuffered
                                          defer:NO];
  NSString* nsTitle = [NSString stringWithUTF8String:title.c_str()];
  [panel_ setTitle:(nsTitle ? nsTitle : @"NamStage · Audio Unit")];
  [panel_ setFloatingPanel:NO];
  [panel_ setHidesOnDeactivate:NO];
  [panel_ setReleasedWhenClosed:NO];
  [panel_ setAppearance:[NSAppearance appearanceNamed:NSAppearanceNameDarkAqua]];

  host_view_ = [[NSView alloc] initWithFrame:rect];
  [host_view_ setAutoresizingMask:(NSViewWidthSizable | NSViewHeightSizable)];
  [host_view_ setAutoresizesSubviews:YES];
  [panel_ setContentView:host_view_];

  delegate_ = [[RtExtFxPanelDelegate alloc] init];
  delegate_.cppOwner = this;
  [panel_ setDelegate:delegate_];

  // Start with generic AU parameter UI, then upgrade seamlessly if custom AUViewController arrives
  NSView* fallback = build_generic_au_param_view(au, init_w, init_h);
  if (fallback) {
    fallback.frame = host_view_.bounds;
    fallback.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
    [host_view_ addSubview:fallback];
  }

  [panel_ center];
  [panel_ makeKeyAndOrderFront:nil];
  open_ = true;

  __weak NSPanel* weak_panel = panel_;
  __weak NSView* weak_host = host_view_;
  [au requestViewControllerWithCompletionHandler:^(AUViewControllerBase* vc) {
    if (!vc || !vc.view) return;
    dispatch_async(dispatch_get_main_queue(), ^{
      NSPanel* p = weak_panel;
      NSView* hv = weak_host;
      if (!p || !hv || !p.visible) return;
      for (NSView* sub in [hv.subviews copy]) {
        [sub removeFromSuperview];
      }
      NSSize pref = vc.preferredContentSize;
      CGFloat tw = (pref.width >= 180.0 && pref.width <= 1920.0) ? pref.width : hv.bounds.size.width;
      CGFloat th = (pref.height >= 120.0 && pref.height <= 1200.0) ? pref.height : hv.bounds.size.height;
      NSRect cur_frame = [p frame];
      NSRect cur_c = [p contentRectForFrameRect:cur_frame];
      NSRect next_c = NSMakeRect(cur_c.origin.x, cur_c.origin.y + cur_c.size.height - th, tw, th);
      [p setFrame:[p frameRectForContentRect:next_c] display:YES animate:NO];
      vc.view.frame = NSMakeRect(0, 0, tw, th);
      vc.view.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
      [hv addSubview:vc.view];
      this->au_vc_ = vc;
    });
  }];

  return true;
}

void MacExtFxEditorWindow::resize_content_to(int32_t w, int32_t h) {
  if (!panel_ || syncing_resize_ || closing_) return;
  syncing_resize_ = true;
  const NSRect cur_frame = [panel_ frame];
  const NSRect cur_content = [panel_ contentRectForFrameRect:cur_frame];
  const NSRect target_content = NSMakeRect(
      cur_content.origin.x,
      cur_content.origin.y + cur_content.size.height - static_cast<CGFloat>(h),
      static_cast<CGFloat>(w), static_cast<CGFloat>(h));
  const NSRect target_frame = [panel_ frameRectForContentRect:target_content];
  [panel_ setFrame:target_frame display:YES animate:NO];
  if (host_view_) {
    [host_view_ setFrame:NSMakeRect(0, 0, static_cast<CGFloat>(w), static_cast<CGFloat>(h))];
  }
  if (vst3_view_) {
    Steinberg::ViewRect vr{0, 0, w, h};
    vst3_view_->onSize(&vr);
  }
  syncing_resize_ = false;
}

void MacExtFxEditorWindow::handle_host_live_resize(NSSize new_content_size) {
  if (syncing_resize_ || closing_ || !vst3_view_) return;
  Steinberg::ViewRect vr{0, 0, static_cast<Steinberg::int32>(std::lround(new_content_size.width)),
                         static_cast<Steinberg::int32>(std::lround(new_content_size.height))};
  vst3_view_->checkSizeConstraint(&vr);
  syncing_resize_ = true;
  if (host_view_) {
    [host_view_ setFrame:NSMakeRect(0, 0, vr.getWidth(), vr.getHeight())];
  }
  vst3_view_->onSize(&vr);
  syncing_resize_ = false;
}

void MacExtFxEditorWindow::handle_user_window_close() {
  if (closing_) return;
  open_ = false;
  auto cb = std::move(on_closed_);
  close();
  if (cb) cb();
}

void MacExtFxEditorWindow::close() {
  if (closing_) return;
  closing_ = true;
  open_ = false;
  if (plug_frame_) {
    plug_frame_->detach_owner();
  }
  if (vst3_view_) {
    vst3_view_->removed();
    vst3_view_->setFrame(nullptr);
    vst3_view_ = nullptr;
  }
  plug_frame_ = nullptr;
  if (au_vc_) {
    [au_vc_.view removeFromSuperview];
    au_vc_ = nil;
  }
  if (delegate_) {
    delegate_.cppOwner = nullptr;
  }
  if (panel_) {
    [panel_ setDelegate:nil];
    [panel_ orderOut:nil];
    [panel_ close];
    panel_ = nil;
  }
  host_view_ = nil;
  delegate_ = nil;
  closing_ = false;
}

}  // namespace

std::unique_ptr<ExtFxEditorWindow> ExtFxEditorWindow::open_vst3(
    const std::string& title, void* vst3_plug_view, std::function<void()> on_closed) {
  auto win = std::make_unique<MacExtFxEditorWindow>();
  if (!win->init_vst3(title, static_cast<Steinberg::IPlugView*>(vst3_plug_view),
                      std::move(on_closed))) {
    return nullptr;
  }
  return win;
}

std::unique_ptr<ExtFxEditorWindow> ExtFxEditorWindow::open_au(
    const std::string& title, void* au_audio_unit, std::function<void()> on_closed) {
  if (!au_audio_unit) return nullptr;
  AUAudioUnit* au = (__bridge AUAudioUnit*)au_audio_unit;
  auto win = std::make_unique<MacExtFxEditorWindow>();
  if (!win->init_au(title, au, std::move(on_closed))) {
    return nullptr;
  }
  return win;
}

}  // namespace rt_amp::ui
