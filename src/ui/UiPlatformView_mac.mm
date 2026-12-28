#include "ui/UiPlatformView.h"
#include "assets/UserAssetLibrary.h"

#include <blend2d/blend2d.h>
#include <pugl/pugl.h>
#include <pugl/stub.h>

#import <AppKit/AppKit.h>
#import <CoreGraphics/CoreGraphics.h>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace {

bool mac_is_nam_ext(NSString* ext) {
  return [ext isEqualToString:@"nam"] || [ext isEqualToString:@"json"];
}

bool mac_is_wav_ext(NSString* ext) {
  return [ext isEqualToString:@"wav"];
}

void mac_inspect_drop_urls(NSArray<NSURL*>* urls, rt_amp::ui::UiDragPayload& out,
                           std::vector<std::string>* out_paths, int max_scan = 512) {
  out = {};
  if (!urls) return;
  NSFileManager* fm = [NSFileManager defaultManager];
  std::string first_nam_path;
  std::string first_label;

  auto classify_file = [&](NSURL* file_url) {
    NSString* p = [file_url path];
    if (!p) return;
    NSString* fn = [p lastPathComponent];
    if (!fn || [fn hasPrefix:@"."]) return;
    NSString* ext = [[p pathExtension] lowercaseString];
    if (mac_is_nam_ext(ext)) {
      ++out.nam_count;
      ++out.total_count;
      std::string sp([p UTF8String]);
      if (first_nam_path.empty()) first_nam_path = sp;
      if (first_label.empty()) first_label = [fn UTF8String];
      if (out_paths) out_paths->push_back(std::move(sp));
    } else if (mac_is_wav_ext(ext)) {
      ++out.ir_count;
      ++out.total_count;
      if (first_label.empty()) first_label = [fn UTF8String];
      if (out_paths) out_paths->push_back([p UTF8String]);
    } else if ([ext isEqualToString:@"namrig"]) {
      ++out.total_count;
      if (first_label.empty()) first_label = [fn UTF8String];
      if (out_paths) out_paths->push_back([p UTF8String]);
    }
  };

  for (NSURL* url in urls) {
    if (![url isFileURL] || ![url path]) continue;
    BOOL is_dir = NO;
    if ([fm fileExistsAtPath:[url path] isDirectory:&is_dir] && is_dir) {
      if (out_paths) {
        out_paths->push_back([[url path] UTF8String]);
      }
      NSDirectoryEnumerator<NSURL*>* en = [fm
          enumeratorAtURL:url
          includingPropertiesForKeys:@[ NSURLIsRegularFileKey ]
                             options:NSDirectoryEnumerationSkipsHiddenFiles
                        errorHandler:nil];
      for (NSURL* child in en) {
        NSNumber* is_reg = nil;
        [child getResourceValue:&is_reg forKey:NSURLIsRegularFileKey error:nil];
        if ([is_reg boolValue]) {
          classify_file(child);
          if (!out_paths && out.total_count >= max_scan) break;
        }
      }
    } else {
      classify_file(url);
    }
    if (!out_paths && out.total_count >= max_scan) break;
  }

  if (out.total_count == 1 && out.nam_count == 1 && !first_nam_path.empty()) {
    out.single_is_full_rig = rt_amp::assets::detect_nam_includes_cab(first_nam_path);
    out.label = first_label;
  } else if (out.total_count == 1) {
    out.label = first_label;
  } else if (out.total_count > 1) {
    out.label = std::to_string(out.total_count) + " files";
  }
}

}  // namespace

@interface RtAmpDropContainerView : NSView <NSDraggingDestination>
@property(nonatomic, assign) std::function<bool(float, float, const std::vector<std::string>&)> onDropFiles;
@property(nonatomic, assign) std::function<void(float, float, const rt_amp::ui::UiDragPayload&)> onDragHover;
@property(nonatomic, assign) std::function<void()> onDragLeave;
@property(nonatomic, assign) std::function<bool(float, float, float, float, uint32_t)> onScrollFallback;
@property(nonatomic, assign) std::function<void(float, float)> onContainerResized;
@end

@implementation RtAmpDropContainerView {
  NSInteger _lastDragChangeCount;
  rt_amp::ui::UiDragPayload _cachedDragPayload;
  BOOL _hasCachedDragPayload;
}

- (BOOL)isFlipped {
  return YES;
}

- (void)setFrameSize:(NSSize)newSize {
  [super setFrameSize:newSize];
  if (_onContainerResized) {
    const NSSize b = [self bounds].size;
    _onContainerResized(static_cast<float>(b.width), static_cast<float>(b.height));
  }
}

- (void)setFrame:(NSRect)frameRect {
  [super setFrame:frameRect];
  if (_onContainerResized) {
    const NSSize b = [self bounds].size;
    _onContainerResized(static_cast<float>(b.width), static_cast<float>(b.height));
  }
}

- (void)scrollWheel:(NSEvent*)event {
  if (_onScrollFallback) {
    const NSPoint pt = [self convertPoint:[event locationInWindow] fromView:nil];
    double dx = -[event scrollingDeltaX];
    double dy = [event scrollingDeltaY];
    if ([event hasPreciseScrollingDeltas]) {
      dx /= 20.0;
      dy /= 20.0;
    }
    if ((std::abs(dx) > 1.0e-4 || std::abs(dy) > 1.0e-4) &&
        _onScrollFallback(static_cast<float>(pt.x), static_cast<float>(pt.y),
                          static_cast<float>(dx), static_cast<float>(dy),
                          static_cast<uint32_t>([event modifierFlags]))) {
      return;
    }
  }
  [super scrollWheel:event];
}

- (NSDragOperation)draggingEntered:(id<NSDraggingInfo>)sender {
  return [self draggingUpdated:sender];
}

- (NSDragOperation)draggingUpdated:(id<NSDraggingInfo>)sender {
  NSPasteboard* pb = [sender draggingPasteboard];
  const NSInteger cc = [pb changeCount];
  if (!_hasCachedDragPayload || cc != _lastDragChangeCount) {
    _lastDragChangeCount = cc;
    _hasCachedDragPayload = YES;
    _cachedDragPayload = {};
    NSArray<NSURL*>* urls =
        [pb readObjectsForClasses:@[ [NSURL class] ]
                          options:@{NSPasteboardURLReadingFileURLsOnlyKey : @YES}];
    if (urls && [urls count] > 0) {
      mac_inspect_drop_urls(urls, _cachedDragPayload, nullptr);
    }
  }
  if (_cachedDragPayload.total_count <= 0) {
    if (_onDragLeave) _onDragLeave();
    return NSDragOperationNone;
  }
  if (_onDragHover) {
    const NSPoint pt = [self convertPoint:[sender draggingLocation] fromView:nil];
    _onDragHover(static_cast<float>(pt.x), static_cast<float>(pt.y), _cachedDragPayload);
  }
  return NSDragOperationCopy;
}

- (void)draggingExited:(id<NSDraggingInfo>)sender {
  (void)sender;
  _hasCachedDragPayload = NO;
  if (_onDragLeave) _onDragLeave();
}

- (BOOL)performDragOperation:(id<NSDraggingInfo>)sender {
  _hasCachedDragPayload = NO;
  if (_onDragLeave) _onDragLeave();
  if (!_onDropFiles) {
    return NO;
  }
  NSPasteboard* pb = [sender draggingPasteboard];
  NSArray<NSURL*>* urls =
      [pb readObjectsForClasses:@[ [NSURL class] ]
                        options:@{NSPasteboardURLReadingFileURLsOnlyKey : @YES}];
  if (!urls || [urls count] == 0) {
    return NO;
  }
  NSFileManager* fm = [NSFileManager defaultManager];
  std::vector<std::string> raw_paths;
  for (NSURL* url in urls) {
    if (![url isFileURL] || ![url path]) continue;
    BOOL is_dir = NO;
    if ([fm fileExistsAtPath:[url path] isDirectory:&is_dir] && is_dir) {
      raw_paths.push_back([[url path] UTF8String]);
    } else {
      NSString* ext = [[[url path] pathExtension] lowercaseString];
      if (mac_is_nam_ext(ext) || mac_is_wav_ext(ext) || [ext isEqualToString:@"namrig"]) {
        raw_paths.push_back([[url path] UTF8String]);
      }
    }
  }
  if (raw_paths.empty()) {
    return NO;
  }
  const NSPoint pt = [self convertPoint:[sender draggingLocation] fromView:nil];
  const float lx = static_cast<float>(pt.x);
  const float ly = static_cast<float>(pt.y);
  return _onDropFiles(lx, ly, raw_paths) ? YES : NO;
}

@end

namespace rt_amp::ui {
namespace {

constexpr uintptr_t kUiTimerId = 1;

uint32_t map_pugl_mods(uint32_t st) noexcept {
  uint32_t m = kModNone;
  if (st & PUGL_MOD_SHIFT) m |= kModShift;
  if (st & PUGL_MOD_ALT) m |= kModAlt;
  if (st & PUGL_MOD_SUPER) m |= kModCmd;
  if (st & PUGL_MOD_CTRL) m |= kModCtrl;
  return m;
}

uint32_t map_ns_mods(NSEventModifierFlags flags) noexcept {
  uint32_t m = kModNone;
  if (flags & NSEventModifierFlagShift) m |= kModShift;
  if (flags & NSEventModifierFlagOption) m |= kModAlt;
  if (flags & NSEventModifierFlagCommand) m |= kModCmd;
  if (flags & NSEventModifierFlagControl) m |= kModCtrl;
  return m;
}

uint32_t map_pugl_button(uint32_t pugl_btn, PuglMods mods) noexcept {
  if (pugl_btn == 0u) {
    if ((mods & PUGL_MOD_CTRL) != 0u) {
      return 2u;
    }
    return 1u;
  }
  if (pugl_btn == 1u) {
    return 2u;
  }
  if (pugl_btn == 2u) {
    return 3u;
  }
  return 0u;
}

class MacPlatformView final : public UiPlatformView {
 public:
  ~MacPlatformView() override { destroy(); }

  bool create(UiHostBridge* bridge, double initial_scale) override {
    if (world_) {
      return true;
    }
    bridge_ = bridge;
    renderer_ = std::make_unique<UiRenderer>(bridge_);
    user_zoom_ = (initial_scale > 0.5 && std::isfinite(initial_scale))
                     ? std::clamp(initial_scale, static_cast<double>(kUiZoomMin), static_cast<double>(kUiZoomMax))
                     : 1.0;
    logical_w_ = static_cast<uint32_t>(std::lround(static_cast<double>(kWinWidth) * user_zoom_));
    logical_h_ = static_cast<uint32_t>(std::lround(static_cast<double>(kWinHeight) * user_zoom_));

    world_ = puglNewWorld(PUGL_MODULE, 0);
    if (!world_) {
      return false;
    }
    view_ = puglNewView(world_);
    if (!view_) {
      puglFreeWorld(world_);
      world_ = nullptr;
      return false;
    }

    puglSetHandle(view_, this);
    puglSetBackend(view_, puglStubBackend());
    puglSetViewHint(view_, PUGL_RESIZABLE, PUGL_TRUE);
    puglSetEventFunc(view_, &MacPlatformView::on_pugl_event);
    return true;
  }

  bool set_parent(void* native_parent) override {
    if (!view_ || !native_parent) {
      return false;
    }
    if (realized_) {
      return true;
    }

    NSView* parent_ns = (__bridge NSView*)native_parent;
    const NSRect container_rect =
        NSMakeRect(0.0, 0.0, static_cast<CGFloat>(logical_w_), static_cast<CGFloat>(logical_h_));
    RtAmpDropContainerView* container =
        [[RtAmpDropContainerView alloc] initWithFrame:container_rect];
    [container setTranslatesAutoresizingMaskIntoConstraints:YES];
    [container setAutoresizingMask:NSViewWidthSizable | NSViewHeightSizable];
    [container setAutoresizesSubviews:YES];
    [container registerForDraggedTypes:@[ NSPasteboardTypeFileURL ]];
    container.onDropFiles = [this](float lx, float ly, const std::vector<std::string>& paths) -> bool {
      double vp_w = 0.0, vp_h = 0.0;
      const float z = static_cast<float>(effective_view_scale(vp_w, vp_h));
      if (renderer_) renderer_->set_viewport_size(static_cast<float>(vp_w), static_cast<float>(vp_h), z);
      if (renderer_ && renderer_->on_files_drop(lx / z, ly / z, paths)) {
        request_redraw();
        return true;
      }
      return false;
    };
    container.onDragHover = [this](float lx, float ly, const rt_amp::ui::UiDragPayload& payload) {
      double vp_w = 0.0, vp_h = 0.0;
      const float z = static_cast<float>(effective_view_scale(vp_w, vp_h));
      if (renderer_) {
        renderer_->set_viewport_size(static_cast<float>(vp_w), static_cast<float>(vp_h), z);
        renderer_->on_files_drag_hover(lx / z, ly / z, payload);
        request_redraw();
      }
    };
    container.onDragLeave = [this]() {
      if (renderer_) {
        renderer_->on_file_drag_leave();
        request_redraw();
      }
    };
    container.onScrollFallback = [this](float lx, float ly, float dx, float dy,
                                        uint32_t ns_mods) -> bool {
      double vp_w = 0.0, vp_h = 0.0;
      const float z = static_cast<float>(effective_view_scale(vp_w, vp_h));
      if (renderer_) renderer_->set_viewport_size(static_cast<float>(vp_w), static_cast<float>(vp_h), z);
      const uint32_t mods = map_ns_mods(static_cast<NSEventModifierFlags>(ns_mods));
      if (renderer_ && renderer_->on_scroll(lx / z, ly / z, dx, dy, mods)) {
        request_redraw();
        return true;
      }
      return false;
    };
    container.onContainerResized = [this](float w, float h) {
      if (syncing_frames_ || !realized_ || !view_ || w <= 100.0f || h <= 100.0f) {
        return;
      }
      if (std::abs(w - static_cast<float>(logical_w_)) < 1.0f &&
          std::abs(h - static_cast<float>(logical_h_)) < 1.0f) {
        return;
      }
      logical_w_ = static_cast<uint32_t>(std::lround(w));
      logical_h_ = static_cast<uint32_t>(std::lround(h));
      const double backing = std::max(1.0, puglGetScaleFactor(view_));
      const unsigned px_w = static_cast<unsigned>(std::lround(static_cast<double>(logical_w_) * backing));
      const unsigned px_h = static_cast<unsigned>(std::lround(static_cast<double>(logical_h_) * backing));
      syncing_frames_ = true;
      puglSetSizeHint(view_, PUGL_DEFAULT_SIZE, px_w, px_h);
      puglSetSizeHint(view_, PUGL_CURRENT_SIZE, px_w, px_h);
      sync_pugl_subview_frames();
      syncing_frames_ = false;
      if (([NSEvent pressedMouseButtons] & 1u) == 0u) {
        resize_drag_active_ = false;
        if (renderer_) renderer_->cancel_resize_drag();
      }
      if (bridge_) {
        bridge_->sync_window_size_from_view(logical_w_, logical_h_);
      }
      puglObscureView(view_);
    };
    [parent_ns addSubview:container];
    drop_container_ = (void*)container;

    const PuglNativeView p_native = reinterpret_cast<PuglNativeView>(drop_container_);
    const double scale = std::max(1.0, puglGetWorldScaleFactor(world_, p_native, {0, 0}));
    const unsigned px_w = static_cast<unsigned>(std::lround(logical_w_ * scale));
    const unsigned px_h = static_cast<unsigned>(std::lround(logical_h_ * scale));

    puglSetSizeHint(view_, PUGL_DEFAULT_SIZE, px_w, px_h);
    puglSetSizeHint(view_, PUGL_CURRENT_SIZE, px_w, px_h);
    if (puglSetParent(view_, p_native) != PUGL_SUCCESS) {
      return false;
    }
    if (puglRealize(view_) != PUGL_SUCCESS) {
      return false;
    }
    NSView* wrapper_view = (__bridge NSView*)reinterpret_cast<void*>(puglGetNativeView(view_));
    if (wrapper_view) {
      [wrapper_view removeConstraints:[wrapper_view constraints]];
      [wrapper_view setTranslatesAutoresizingMaskIntoConstraints:YES];
      [wrapper_view setAutoresizingMask:NSViewWidthSizable | NSViewHeightSizable];
      [wrapper_view setAutoresizesSubviews:YES];
      for (NSView* sub in [wrapper_view subviews]) {
        [sub setTranslatesAutoresizingMaskIntoConstraints:YES];
        [sub setAutoresizingMask:NSViewWidthSizable | NSViewHeightSizable];
      }
    }
    realized_ = true;
    sync_native_frames();
    if (!focus_observer_) {
      focus_observer_ = [[NSNotificationCenter defaultCenter]
          addObserverForName:NSApplicationDidBecomeActiveNotification
                      object:nil
                       queue:[NSOperationQueue mainQueue]
                  usingBlock:^(NSNotification* _Nonnull) {
                    if (visible_ && bridge_ && renderer_) {
                      bridge_->rescan_user_assets();
                      renderer_->sync_from_bridge();
                      request_redraw();
                    }
                  }];
    }
    if (!live_resize_start_obs_) {
      live_resize_start_obs_ = [[NSNotificationCenter defaultCenter]
          addObserverForName:NSWindowWillStartLiveResizeNotification
                      object:nil
                       queue:[NSOperationQueue mainQueue]
                  usingBlock:^(NSNotification* _Nonnull note) {
                    if (!drop_container_) return;
                    NSView* cv = (__bridge NSView*)drop_container_;
                    if ([cv window] && [note object] == [cv window]) {
                      resize_drag_active_ = false;
                      if (renderer_) renderer_->cancel_resize_drag();
                    }
                  }];
    }
    if (!live_resize_end_obs_) {
      live_resize_end_obs_ = [[NSNotificationCenter defaultCenter]
          addObserverForName:NSWindowDidEndLiveResizeNotification
                      object:nil
                       queue:[NSOperationQueue mainQueue]
                  usingBlock:^(NSNotification* _Nonnull note) {
                    if (!drop_container_) return;
                    NSView* cv = (__bridge NSView*)drop_container_;
                    if ([cv window] && [note object] == [cv window]) {
                      resize_drag_active_ = false;
                      cursor_hint_applied_ = false;
                      if (renderer_) renderer_->cancel_resize_drag();
                      if (bridge_) {
                        bridge_->request_window_size(logical_w_, logical_h_, true);
                      }
                      if (renderer_) renderer_->sync_from_bridge();
                      apply_cursor_hint();
                    }
                  }];
    }
    return true;
  }

  bool set_size(uint32_t width, uint32_t height) override {
    if (width > 0u) logical_w_ = width;
    if (height > 0u) logical_h_ = height;
    if (!view_) {
      return false;
    }
    const double scale = realized_ ? std::max(1.0, puglGetScaleFactor(view_)) : 2.0;
    const unsigned px_w = static_cast<unsigned>(std::lround(logical_w_ * scale));
    const unsigned px_h = static_cast<unsigned>(std::lround(logical_h_ * scale));
    puglSetSizeHint(view_, PUGL_DEFAULT_SIZE, px_w, px_h);
    puglSetSizeHint(view_, PUGL_CURRENT_SIZE, px_w, px_h);
    sync_native_frames();
    if (realized_) {
      puglObscureView(view_);
    }
    return true;
  }

  bool set_scale(double scale) override {
    if (scale > 0.5 && std::isfinite(scale)) {
      user_zoom_ = std::clamp(scale, static_cast<double>(kUiZoomMin), static_cast<double>(kUiZoomMax));
    }
    if (realized_) {
      puglObscureView(view_);
    }
    return true;
  }

  bool show() override {
    if (!view_ || !realized_) {
      return false;
    }
    if (drop_container_) {
      NSView* container = (__bridge NSView*)drop_container_;
      [container setHidden:NO];
    }
    NSView* wrapper_view = (__bridge NSView*)reinterpret_cast<void*>(puglGetNativeView(view_));
    if (wrapper_view) {
      [wrapper_view setHidden:NO];
      for (NSView* sub in [wrapper_view subviews]) {
        [sub setHidden:NO];
      }
    }
    sync_native_frames();
    puglShow(view_, PUGL_SHOW_PASSIVE);
    puglStartTimer(view_, kUiTimerId, 1.0 / 60.0);
    visible_ = true;
    sync_key_monitor();
    return true;
  }

  bool hide() override {
    resize_drag_active_ = false;
    if (renderer_) renderer_->cancel_resize_drag();
    if (!view_) {
      return true;
    }
    visible_ = false;
    sync_key_monitor();
    if (realized_) {
      puglStopTimer(view_, kUiTimerId);
      NSView* wrapper_view = (__bridge NSView*)reinterpret_cast<void*>(puglGetNativeView(view_));
      if (wrapper_view) {
        [wrapper_view setHidden:YES];
      }
      if (drop_container_) {
        NSView* container = (__bridge NSView*)drop_container_;
        [container setHidden:YES];
      }
      puglHide(view_);
    }
    return true;
  }

  void destroy() override {
    resize_drag_active_ = false;
    if (renderer_) renderer_->cancel_resize_drag();
    visible_ = false;
    sync_key_monitor();
    if (view_) {
      if (realized_) {
        puglStopTimer(view_, kUiTimerId);
      }
      puglFreeView(view_);
      view_ = nullptr;
    }
    if (focus_observer_) {
      [[NSNotificationCenter defaultCenter] removeObserver:focus_observer_];
      focus_observer_ = nil;
    }
    if (live_resize_start_obs_) {
      [[NSNotificationCenter defaultCenter] removeObserver:live_resize_start_obs_];
      live_resize_start_obs_ = nil;
    }
    if (live_resize_end_obs_) {
      [[NSNotificationCenter defaultCenter] removeObserver:live_resize_end_obs_];
      live_resize_end_obs_ = nil;
    }
    if (drop_container_) {
      RtAmpDropContainerView* container = (RtAmpDropContainerView*)drop_container_;
      container.onDropFiles = nullptr;
      container.onDragHover = nullptr;
      container.onDragLeave = nullptr;
      container.onScrollFallback = nullptr;
      container.onContainerResized = nullptr;
      [container removeFromSuperview];
      [container release];
      drop_container_ = nullptr;
    }
    if (world_) {
      puglFreeWorld(world_);
      world_ = nullptr;
    }
    if (color_space_) {
      CGColorSpaceRelease(color_space_);
      color_space_ = nullptr;
    }
    realized_ = false;
    visible_ = false;
    renderer_.reset();
  }

  void request_redraw() override {
    if (view_ && realized_ && visible_) {
      puglObscureView(view_);
    }
  }

  bool open_file_dialog(CustomSlot slot, std::string& out_path) override {
    out_path.clear();
    NSOpenPanel* panel = [NSOpenPanel openPanel];
    [panel setCanChooseFiles:YES];
    [panel setCanChooseDirectories:NO];
    [panel setAllowsMultipleSelection:NO];

    const bool is_cab = (slot == CustomSlot::kCabAIr || slot == CustomSlot::kCabBIr);
    const bool is_reverb_ir = (slot == CustomSlot::kReverbIr);
    [panel setTitle:is_cab ? @"Load Cabinet IR (.wav) or NAM (.nam)"
                           : (is_reverb_ir ? @"Load Impulse Response (.wav)"
                                           : @"Load NAM Profile (.nam)")];

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    [panel setAllowedFileTypes:is_cab ? @[ @"wav", @"WAV", @"nam", @"NAM", @"json" ]
                                      : (is_reverb_ir ? @[ @"wav", @"WAV" ]
                                                      : @[ @"nam", @"NAM", @"json" ])];
#pragma clang diagnostic pop

    if ([panel runModal] == NSModalResponseOK) {
      NSURL* url = [[panel URLs] firstObject];
      if (url && [url path]) {
        out_path = std::string([[url path] UTF8String]);
        return !out_path.empty();
      }
    }
    return false;
  }

  bool open_files_dialog(CustomSlot slot, std::vector<std::string>& out_paths) override {
    out_paths.clear();
    NSOpenPanel* panel = [NSOpenPanel openPanel];
    [panel setCanChooseFiles:YES];
    [panel setCanChooseDirectories:YES];
    [panel setAllowsMultipleSelection:YES];

    const bool is_cab = (slot == CustomSlot::kCabAIr || slot == CustomSlot::kCabBIr);
    const bool is_reverb_ir = (slot == CustomSlot::kReverbIr);
    [panel setTitle:is_cab ? @"Load Cabinet IR (.wav), NAM (.nam), or folder"
                           : (is_reverb_ir ? @"Load Impulse Response (.wav or folder)"
                                           : @"Load NAM Profile (.nam or folder)")];

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    [panel setAllowedFileTypes:is_cab ? @[ @"wav", @"WAV", @"nam", @"NAM", @"json" ]
                                      : (is_reverb_ir ? @[ @"wav", @"WAV" ]
                                                      : @[ @"nam", @"NAM", @"json" ])];
#pragma clang diagnostic pop

    if ([panel runModal] == NSModalResponseOK) {
      for (NSURL* url in [panel URLs]) {
        if (url && [url path]) {
          out_paths.emplace_back([[url path] UTF8String]);
        }
      }
      return !out_paths.empty();
    }
    return false;
  }

  bool open_slot_nam_dialog(int32_t /*uid*/, std::string& out_path) override {
    return open_file_dialog(CustomSlot::kDriveNam, out_path);
  }

  bool open_slot_vst3_dialog(int32_t /*uid*/, std::string& out_path) override {
    out_path.clear();
    NSOpenPanel* panel = [NSOpenPanel openPanel];
    [panel setCanChooseFiles:YES];
    [panel setCanChooseDirectories:NO];
    [panel setAllowsMultipleSelection:NO];
    [panel setTreatsFilePackagesAsDirectories:NO];
    [panel setTitle:@"Load External VST3 Effect (.vst3)"];
    [panel setDirectoryURL:[NSURL fileURLWithPath:@"/Library/Audio/Plug-Ins/VST3" isDirectory:YES]];

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    [panel setAllowedFileTypes:@[ @"vst3", @"VST3" ]];
#pragma clang diagnostic pop

    if ([panel runModal] == NSModalResponseOK) {
      NSURL* url = [[panel URLs] firstObject];
      if (url && [url path]) {
        out_path = std::string([[url path] UTF8String]);
        return !out_path.empty();
      }
    }
    return false;
  }

  bool save_bundle_dialog(const std::string& default_name, std::string& out_path) override {
    out_path.clear();
    NSSavePanel* panel = [NSSavePanel savePanel];
    [panel setTitle:@"Export NamStage Rig Bundle (.namrig)"];
    std::string fname = default_name.empty() ? std::string("NamStageRig") : default_name;
    if (fname.size() < 7 || fname.compare(fname.size() - 7, 7, ".namrig") != 0) {
      fname += ".namrig";
    }
    if (NSString* ns_name = [NSString stringWithUTF8String:fname.c_str()]) {
      [panel setNameFieldStringValue:ns_name];
    }
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    [panel setAllowedFileTypes:@[ @"namrig" ]];
#pragma clang diagnostic pop
    if ([panel runModal] == NSModalResponseOK) {
      NSURL* url = [panel URL];
      if (url && [url path]) {
        out_path = std::string([[url path] UTF8String]);
        return !out_path.empty();
      }
    }
    return false;
  }

  bool save_wav_dialog(const std::string& default_name, std::string& out_path) override {
    out_path.clear();
    NSSavePanel* panel = [NSSavePanel savePanel];
    [panel setTitle:@"Export Looper Audio (24-bit WAV)"];
    std::string fname = default_name.empty() ? std::string("NamStage_LoopMix.wav") : default_name;
    if (fname.size() < 4 || fname.compare(fname.size() - 4, 4, ".wav") != 0) {
      fname += ".wav";
    }
    if (NSString* ns_name = [NSString stringWithUTF8String:fname.c_str()]) {
      [panel setNameFieldStringValue:ns_name];
    }
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    [panel setAllowedFileTypes:@[ @"wav", @"WAV" ]];
#pragma clang diagnostic pop
    if ([panel runModal] == NSModalResponseOK) {
      NSURL* url = [panel URL];
      if (url && [url path]) {
        out_path = std::string([[url path] UTF8String]);
        return !out_path.empty();
      }
    }
    return false;
  }

  bool open_directory_dialog(const std::string& title, std::string& out_dir) override {
    out_dir.clear();
    NSOpenPanel* panel = [NSOpenPanel openPanel];
    [panel setCanChooseFiles:NO];
    [panel setCanChooseDirectories:YES];
    [panel setCanCreateDirectories:YES];
    [panel setAllowsMultipleSelection:NO];
    NSString* ns_title = title.empty() ? @"Choose Export Folder"
                                       : [NSString stringWithUTF8String:title.c_str()];
    [panel setTitle:ns_title ? ns_title : @"Choose Export Folder"];
    if ([panel runModal] == NSModalResponseOK) {
      NSURL* url = [[panel URLs] firstObject];
      if (url && [url path]) {
        out_dir = std::string([[url path] UTF8String]);
        return !out_dir.empty();
      }
    }
    return false;
  }

  bool open_bundle_dialog(std::string& out_path) override {
    out_path.clear();
    NSOpenPanel* panel = [NSOpenPanel openPanel];
    [panel setCanChooseFiles:YES];
    [panel setCanChooseDirectories:NO];
    [panel setAllowsMultipleSelection:NO];
    [panel setTitle:@"Import NamStage Rig Bundle (.namrig)"];
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    [panel setAllowedFileTypes:@[ @"namrig", @"NAMRIG" ]];
#pragma clang diagnostic pop
    if ([panel runModal] == NSModalResponseOK) {
      NSURL* url = [[panel URLs] firstObject];
      if (url && [url path]) {
        out_path = std::string([[url path] UTF8String]);
        return !out_path.empty();
      }
    }
    return false;
  }

  bool open_image_dialog(std::string& out_path) override {
    out_path.clear();
    NSOpenPanel* panel = [NSOpenPanel openPanel];
    [panel setCanChooseFiles:YES];
    [panel setCanChooseDirectories:NO];
    [panel setAllowsMultipleSelection:NO];
    [panel setTitle:@"Choose Profile Photo"];
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    [panel setAllowedFileTypes:@[ @"png", @"PNG", @"jpg", @"JPG", @"jpeg", @"JPEG", @"webp", @"WEBP" ]];
#pragma clang diagnostic pop
    if ([panel runModal] == NSModalResponseOK) {
      NSURL* url = [[panel URLs] firstObject];
      if (url && [url path]) {
        out_path = std::string([[url path] UTF8String]);
        return !out_path.empty();
      }
    }
    return false;
  }

  bool open_folder(const std::string& dir_path) override {
    if (dir_path.empty()) {
      return false;
    }
    NSString* ns_path = [NSString stringWithUTF8String:dir_path.c_str()];
    if (!ns_path) {
      return false;
    }
    return [[NSWorkspace sharedWorkspace] openURL:[NSURL fileURLWithPath:ns_path isDirectory:YES]]
               ? true
               : false;
  }

  bool reveal_in_finder(const std::string& file_path) override {
    if (file_path.empty()) return false;
    NSString* ns_path = [NSString stringWithUTF8String:file_path.c_str()];
    if (!ns_path) return false;
    NSURL* url = [NSURL fileURLWithPath:ns_path];
    if (!url) return false;
    [[NSWorkspace sharedWorkspace] activateFileViewerSelectingURLs:@[ url ]];
    return true;
  }

  bool move_file_to_trash(const std::string& file_path) override {
    if (file_path.empty()) return false;
    NSString* ns_path = [NSString stringWithUTF8String:file_path.c_str()];
    if (!ns_path) return false;
    NSURL* url = [NSURL fileURLWithPath:ns_path];
    if (!url) return false;
    NSError* err = nil;
    BOOL ok = [[NSFileManager defaultManager] trashItemAtURL:url
                                            resultingItemURL:nil
                                                       error:&err];
    if (ok) {
      NSString* meta_path = [ns_path stringByAppendingString:@".t3kmeta"];
      if ([[NSFileManager defaultManager] fileExistsAtPath:meta_path]) {
        [[NSFileManager defaultManager] trashItemAtURL:[NSURL fileURLWithPath:meta_path]
                                      resultingItemURL:nil
                                                 error:nil];
      }
    }
    return ok ? true : false;
  }

 private:
  void current_bounds_pt(double& out_w, double& out_h) const {
    if (realized_ && view_) {
      NSView* wrapper_view = (__bridge NSView*)reinterpret_cast<void*>(puglGetNativeView(view_));
      if (wrapper_view) {
        const NSSize sz = [wrapper_view bounds].size;
        if (sz.width > 100.0 && sz.height > 100.0) {
          out_w = static_cast<double>(sz.width);
          out_h = static_cast<double>(sz.height);
          return;
        }
      }
    }
    out_w = static_cast<double>(std::max<uint32_t>(kMinWindowW, logical_w_));
    out_h = static_cast<double>(std::max<uint32_t>(kMinWindowH, logical_h_));
  }

  double effective_view_scale(double& out_vp_w, double& out_vp_h) const {
    double w_pt = 0.0, h_pt = 0.0;
    current_bounds_pt(w_pt, h_pt);
    const double fit_z = std::min(w_pt / static_cast<double>(kMinViewportW),
                                  h_pt / static_cast<double>(kMinViewportH));
    const double eff_z = std::clamp(std::min(user_zoom_, fit_z), 0.5,
                                    static_cast<double>(kUiZoomMax));
    out_vp_w = w_pt / eff_z;
    out_vp_h = h_pt / eff_z;
    return eff_z;
  }

  void sync_pugl_subview_frames() {
    if (!realized_ || !view_) {
      return;
    }
    const NSRect frame_pt = NSMakeRect(0.0, 0.0, static_cast<CGFloat>(logical_w_),
                                       static_cast<CGFloat>(logical_h_));
    NSView* wrapper_view = (__bridge NSView*)reinterpret_cast<void*>(puglGetNativeView(view_));
    if (wrapper_view) {
      [wrapper_view setTranslatesAutoresizingMaskIntoConstraints:YES];
      [wrapper_view invalidateIntrinsicContentSize];
      [wrapper_view setFrame:frame_pt];
      for (NSView* sub in [wrapper_view subviews]) {
        [sub setTranslatesAutoresizingMaskIntoConstraints:YES];
        [sub setFrame:frame_pt];
        [sub setNeedsDisplay:YES];
      }
      [wrapper_view updateTrackingAreas];
      [wrapper_view setNeedsDisplay:YES];
    }
  }

  void sync_native_frames() {
    syncing_frames_ = true;
    const NSRect frame_pt = NSMakeRect(0.0, 0.0, static_cast<CGFloat>(logical_w_),
                                       static_cast<CGFloat>(logical_h_));
    if (drop_container_) {
      NSView* container = (__bridge NSView*)drop_container_;
      [container setFrame:frame_pt];
    }
    sync_pugl_subview_frames();
    syncing_frames_ = false;
  }

  static PuglStatus on_pugl_event(PuglView* view, const PuglEvent* ev) {
    auto* self = static_cast<MacPlatformView*>(puglGetHandle(view));
    return self ? self->handle_event(ev) : PUGL_SUCCESS;
  }

  PuglStatus handle_event(const PuglEvent* ev) {
    if (!ev || !renderer_ || !view_) {
      return PUGL_SUCCESS;
    }
    const double backing = std::max(1.0, puglGetScaleFactor(view_));
    double vp_w = static_cast<double>(kWinWidth);
    double vp_h = static_cast<double>(kWinHeight);
    const double view_zoom = effective_view_scale(vp_w, vp_h);
    const double scale = backing * view_zoom;
    renderer_->set_viewport_size(static_cast<float>(vp_w), static_cast<float>(vp_h),
                                 static_cast<float>(view_zoom));

    switch (ev->type) {
      case PUGL_CONFIGURE: {
        if (([NSEvent pressedMouseButtons] & 1u) == 0u) {
          resize_drag_active_ = false;
          renderer_->cancel_resize_drag();
        }
        const double w_pt = ev->configure.width / backing;
        const double h_pt = ev->configure.height / backing;
        if (w_pt > 100.0 && h_pt > 100.0 &&
            (std::abs(w_pt - static_cast<double>(logical_w_)) >= 1.0 ||
             std::abs(h_pt - static_cast<double>(logical_h_)) >= 1.0)) {
          logical_w_ = static_cast<uint32_t>(std::lround(w_pt));
          logical_h_ = static_cast<uint32_t>(std::lround(h_pt));
          if (bridge_) {
            bridge_->sync_window_size_from_view(logical_w_, logical_h_);
          }
          puglObscureView(view_);
        }
        return PUGL_SUCCESS;
      }

      case PUGL_EXPOSE: {
        renderer_->sync_from_bridge();
        double w_pt = 0.0, h_pt = 0.0;
        current_bounds_pt(w_pt, h_pt);
        renderer_->set_viewport_size(static_cast<float>(vp_w), static_cast<float>(vp_h),
                                     static_cast<float>(view_zoom));
        const int px_w = std::max(1, static_cast<int>(std::lround(w_pt * backing)));
        const int px_h = std::max(1, static_cast<int>(std::lround(h_pt * backing)));
        renderer_->render(backbuffer_, static_cast<float>(scale), px_w, px_h);

        BLImageData data{};
        if (backbuffer_.get_data(&data) != BL_SUCCESS || !data.pixel_data) {
          return PUGL_SUCCESS;
        }
        NSGraphicsContext* ns_ctx = [NSGraphicsContext currentContext];
        CGContextRef cg = ns_ctx ? [ns_ctx CGContext] : nullptr;
        if (!cg) {
          return PUGL_SUCCESS;
        }
        NSView* wrapper_view = (__bridge NSView*)reinterpret_cast<void*>(puglGetNativeView(view_));
        if (!wrapper_view) {
          return PUGL_SUCCESS;
        }
        if (!color_space_) {
          color_space_ = CGColorSpaceCreateDeviceRGB();
        }
        CGDataProviderRef provider = CGDataProviderCreateWithData(
            nullptr, data.pixel_data,
            static_cast<size_t>(data.stride) * static_cast<size_t>(data.size.h), nullptr);
        const CGBitmapInfo info =
            static_cast<CGBitmapInfo>(kCGImageAlphaPremultipliedFirst) |
            static_cast<CGBitmapInfo>(kCGBitmapByteOrder32Little);
        CGImageRef img = CGImageCreate(static_cast<size_t>(data.size.w),
                                       static_cast<size_t>(data.size.h), 8, 32,
                                       static_cast<size_t>(data.stride), color_space_, info, provider,
                                       nullptr, false, kCGRenderingIntentDefault);
        if (img) {
          const CGRect bounds = NSRectToCGRect([wrapper_view bounds]);
          CGContextSaveGState(cg);
          if ([ns_ctx isFlipped]) {
            CGContextTranslateCTM(cg, 0.0, bounds.size.height);
            CGContextScaleCTM(cg, 1.0, -1.0);
          }
          CGContextDrawImage(cg, bounds, img);
          CGContextRestoreGState(cg);
          CGImageRelease(img);
        }
        if (provider) {
          CGDataProviderRelease(provider);
        }
        return PUGL_SUCCESS;
      }

      case PUGL_BUTTON_PRESS: {
        resize_drag_active_ = false;
        renderer_->cancel_resize_drag();
        puglGrabFocus(view_);
        const uint32_t btn = map_pugl_button(ev->button.button, ev->button.state);
        const uint32_t mods = map_pugl_mods(ev->button.state);
        const float lx = static_cast<float>(ev->button.x / scale);
        const float ly = static_cast<float>(ev->button.y / scale);
        if (renderer_->on_pointer_down(lx, ly, btn, mods, ev->button.time)) {
          puglObscureView(view_);
        }
        if (renderer_->is_dragging_resize()) {
          resize_drag_active_ = true;
          resize_drag_xroot_ = ev->button.xRoot;
          resize_drag_yroot_ = ev->button.yRoot;
          resize_drag_start_w_ = static_cast<double>(logical_w_);
          resize_drag_start_h_ = static_cast<double>(logical_h_);
          resize_last_req_time_ = ev->button.time;
        }
        apply_cursor_hint();
        sync_key_monitor();
        return PUGL_SUCCESS;
      }

      case PUGL_BUTTON_RELEASE: {
        const bool was_resize_drag = resize_drag_active_;
        resize_drag_active_ = false;
        if (was_resize_drag) {
          if (bridge_) {
            bridge_->request_window_size(logical_w_, logical_h_, true);
          }
          renderer_->sync_from_bridge();
        }
        const uint32_t btn = map_pugl_button(ev->button.button, ev->button.state);
        const uint32_t mods = map_pugl_mods(ev->button.state);
        const float lx = static_cast<float>(ev->button.x / scale);
        const float ly = static_cast<float>(ev->button.y / scale);
        if (renderer_->on_pointer_up(lx, ly, btn, mods)) {
          puglObscureView(view_);
        }
        apply_cursor_hint();
        sync_key_monitor();
        return PUGL_SUCCESS;
      }

      case PUGL_MOTION: {
        if ((resize_drag_active_ || renderer_->is_dragging_resize()) &&
            (([NSEvent pressedMouseButtons] & 1u) == 0u)) {
          const bool was_resize = resize_drag_active_;
          resize_drag_active_ = false;
          renderer_->cancel_resize_drag();
          if (was_resize && bridge_) {
            bridge_->request_window_size(logical_w_, logical_h_, true);
            renderer_->sync_from_bridge();
          }
        }
        if (resize_drag_active_ && bridge_) {
          const double dx = ev->motion.xRoot - resize_drag_xroot_;
          const double dy = ev->motion.yRoot - resize_drag_yroot_;
          const uint32_t target_w = static_cast<uint32_t>(std::clamp(
              std::lround(resize_drag_start_w_ + dx),
              static_cast<long>(kMinWindowW), static_cast<long>(kMaxWindowW)));
          const uint32_t target_h = static_cast<uint32_t>(std::clamp(
              std::lround(resize_drag_start_h_ + dy),
              static_cast<long>(kMinWindowH), static_cast<long>(kMaxWindowH)));
          if ((ev->motion.time - resize_last_req_time_) >= 0.012 &&
              (target_w != logical_w_ || target_h != logical_h_)) {
            resize_last_req_time_ = ev->motion.time;
            bridge_->request_window_size(target_w, target_h, false);
            renderer_->sync_from_bridge();
          }
          apply_cursor_hint();
          return PUGL_SUCCESS;
        }
        const uint32_t mods = map_pugl_mods(ev->motion.state);
        const float lx = static_cast<float>(ev->motion.x / scale);
        const float ly = static_cast<float>(ev->motion.y / scale);
        if (renderer_->on_pointer_move(lx, ly, mods)) {
          puglObscureView(view_);
        }
        apply_cursor_hint();
        return PUGL_SUCCESS;
      }

      case PUGL_SCROLL: {
        const float lx = static_cast<float>(ev->scroll.x / scale);
        const float ly = static_cast<float>(ev->scroll.y / scale);
        const uint32_t mods = map_pugl_mods(ev->scroll.state);
        if (renderer_->on_scroll(lx, ly, static_cast<float>(ev->scroll.dx),
                                 static_cast<float>(ev->scroll.dy), mods)) {
          puglObscureView(view_);
        }
        return PUGL_SUCCESS;
      }

      case PUGL_TEXT:
        if (renderer_->on_text_input(ev->text.string)) {
          puglObscureView(view_);
        }
        sync_key_monitor();
        return PUGL_SUCCESS;

      case PUGL_KEY_PRESS: {
        const uint32_t mods = map_pugl_mods(ev->key.state);
        if (renderer_->on_key_down(ev->key.key, mods)) {
          puglObscureView(view_);
        }
        apply_cursor_hint();
        sync_key_monitor();
        return PUGL_SUCCESS;
      }

      case PUGL_TIMER:
        if (visible_) {
          if ((resize_drag_active_ || renderer_->is_dragging_resize()) &&
              (([NSEvent pressedMouseButtons] & 1u) == 0u)) {
            const bool was_resize = resize_drag_active_;
            resize_drag_active_ = false;
            cursor_hint_applied_ = false;
            renderer_->cancel_resize_drag();
            if (was_resize && bridge_) {
              bridge_->request_window_size(logical_w_, logical_h_, true);
              renderer_->sync_from_bridge();
            }
            apply_cursor_hint();
          }
          sync_key_monitor();
          const bool async_rd = renderer_->consume_async_redraw();
          if (!async_rd) {
            renderer_->sync_from_bridge();
          }
          const bool active = renderer_->needs_continuous_redraw();
          if (async_rd || active) {
            idle_timer_ticks_ = 0u;
            puglObscureView(view_);
          } else {
            ++idle_timer_ticks_;
            // Gentle 2 Hz heartbeat while completely idle (sync_from_bridge stays live so audio meters wake in <=16ms)
            if (idle_timer_ticks_ >= 30u) {
              idle_timer_ticks_ = 0u;
              puglObscureView(view_);
            }
          }
        }
        return PUGL_SUCCESS;

      default:
        return PUGL_SUCCESS;
    }
  }

  void apply_cursor_hint() {
    if (!renderer_ || !visible_) return;
    const UiCursorHint next = renderer_->cursor_hint();
    if (cursor_hint_applied_ && next == last_cursor_hint_) return;
    cursor_hint_applied_ = true;
    last_cursor_hint_ = next;
    NSCursor* c = [NSCursor arrowCursor];
    switch (next) {
      case UiCursorHint::kPointer:
        c = [NSCursor pointingHandCursor];
        break;
      case UiCursorHint::kCopy:
        c = [NSCursor dragCopyCursor];
        break;
      case UiCursorHint::kDelete:
        c = [NSCursor disappearingItemCursor];
        break;
      case UiCursorHint::kDrag:
        c = [NSCursor closedHandCursor];
        break;
      case UiCursorHint::kResizeNwSe:
        if ([NSCursor respondsToSelector:@selector(crosshairCursor)]) {
          c = [NSCursor crosshairCursor];
        }
        break;
      case UiCursorHint::kResizeNs:
        c = [NSCursor resizeUpDownCursor];
        break;
      case UiCursorHint::kResizeEw:
        c = [NSCursor resizeLeftRightCursor];
        break;
      case UiCursorHint::kDefault:
      default:
        c = [NSCursor arrowCursor];
        break;
    }
    [c set];
  }

  void sync_key_monitor() {
    const bool want = visible_ && renderer_;
    if (want && !key_monitor_) {
      key_monitor_ = [NSEvent
          addLocalMonitorForEventsMatchingMask:NSEventMaskKeyDown
                                       handler:^NSEvent*(NSEvent* event) {
                                         if (!visible_ || !renderer_ || !drop_container_) {
                                           return event;
                                         }
                                         NSView* container = (__bridge NSView*)drop_container_;
                                         if ([event window] != [container window]) {
                                           return event;
                                         }
                                         const NSEventModifierFlags flags = [event modifierFlags];
                                         const bool cmd = (flags & NSEventModifierFlagCommand) != 0;
                                         const bool opt = (flags & NSEventModifierFlagOption) != 0;
                                         const bool ctrl = (flags & NSEventModifierFlagControl) != 0;
                                         const uint32_t mmods = map_ns_mods(flags);
                                         const unsigned short kc = [event keyCode];
                                         NSString* ch_nomod =
                                             [[event charactersIgnoringModifiers] lowercaseString];

                                         bool consumed = false;
                                         bool redraw = false;

                                         if (renderer_->is_text_input_active()) {
                                           if (cmd && ch_nomod && [ch_nomod isEqualToString:@"a"]) {
                                             renderer_->text_select_all();
                                             consumed = true;
                                             redraw = true;
                                           } else if (cmd && ch_nomod &&
                                                      [ch_nomod isEqualToString:@"c"]) {
                                             const std::string txt = renderer_->text_copy_selection();
                                             if (!txt.empty()) {
                                               NSPasteboard* pb = [NSPasteboard generalPasteboard];
                                               [pb clearContents];
                                               [pb setString:[NSString
                                                                 stringWithUTF8String:txt.c_str()]
                                                     forType:NSPasteboardTypeString];
                                             }
                                             consumed = true;
                                           } else if (cmd && ch_nomod &&
                                                      [ch_nomod isEqualToString:@"x"]) {
                                             const std::string txt = renderer_->text_cut_selection();
                                             if (!txt.empty()) {
                                               NSPasteboard* pb = [NSPasteboard generalPasteboard];
                                               [pb clearContents];
                                               [pb setString:[NSString
                                                                 stringWithUTF8String:txt.c_str()]
                                                     forType:NSPasteboardTypeString];
                                             }
                                             consumed = true;
                                             redraw = true;
                                           } else if (cmd && ch_nomod &&
                                                      [ch_nomod isEqualToString:@"v"]) {
                                             NSPasteboard* pb = [NSPasteboard generalPasteboard];
                                             NSString* paste =
                                                 [pb stringForType:NSPasteboardTypeString];
                                             if (paste) {
                                               redraw = renderer_->text_paste([paste UTF8String]);
                                             }
                                             consumed = true;
                                           } else if (cmd && !opt && !ctrl && ch_nomod &&
                                                      ([ch_nomod isEqualToString:@"b"] ||
                                                       [ch_nomod isEqualToString:@"f"])) {
                                             const uint32_t ch = static_cast<uint32_t>(
                                                 [ch_nomod characterAtIndex:0]);
                                             redraw = renderer_->on_key_down(ch, mmods);
                                             consumed = redraw;
                                           } else if (kc == 48) {
                                             redraw = renderer_->on_key_down(PUGL_KEY_TAB, mmods);
                                             consumed = true;
                                           } else if (kc == 51) {
                                             if (opt) {
                                               redraw = renderer_->text_delete_word_backward();
                                             } else {
                                               redraw = renderer_->on_key_down(PUGL_KEY_BACKSPACE, mmods);
                                             }
                                             consumed = true;
                                           } else if (kc == 117) {
                                             redraw = renderer_->on_key_down(PUGL_KEY_DELETE, mmods);
                                             consumed = true;
                                           } else if (kc == 36 || kc == 76) {
                                             redraw = renderer_->on_key_down(PUGL_KEY_ENTER, mmods);
                                             consumed = true;
                                           } else if (kc == 53) {
                                             redraw = renderer_->on_key_down(PUGL_KEY_ESCAPE, mmods);
                                             consumed = true;
                                           } else if (kc == 123) {
                                             redraw = renderer_->on_key_down(PUGL_KEY_LEFT, mmods);
                                             consumed = true;
                                           } else if (kc == 124) {
                                             redraw = renderer_->on_key_down(PUGL_KEY_RIGHT, mmods);
                                             consumed = true;
                                           } else if (kc == 115) {
                                             redraw = renderer_->on_key_down(PUGL_KEY_HOME, mmods);
                                             consumed = true;
                                           } else if (kc == 119) {
                                             redraw = renderer_->on_key_down(PUGL_KEY_END, mmods);
                                             consumed = true;
                                           } else if (!cmd && !ctrl && (kc == 126 || kc == 125)) {
                                             redraw = renderer_->on_key_down(
                                                 (kc == 126) ? PUGL_KEY_UP : PUGL_KEY_DOWN, mmods);
                                             consumed = true;
                                           } else if (!cmd && !ctrl) {
                                             NSString* chars = [event characters];
                                             if (chars && [chars length] > 0) {
                                               const unichar u0 = [chars characterAtIndex:0];
                                               if (u0 >= 0x20u && (u0 < 0xF700u || u0 > 0xF8FFu)) {
                                                 redraw =
                                                     renderer_->on_text_input([chars UTF8String]);
                                                 consumed = true;
                                               }
                                             }
                                           }
                                         } else {
                                           // Non-text TipRig shortcuts:
                                           // NEVER swallow Cmd+S (bare), Space, or unmodified Backspace/Delete.
                                           const bool shift = (flags & NSEventModifierFlagShift) != 0;
                                           if (kc == 53) {
                                             redraw = renderer_->on_key_down(PUGL_KEY_ESCAPE, mmods);
                                             consumed = redraw;
                                           } else if (cmd && ch_nomod &&
                                                      ([ch_nomod isEqualToString:@"z"] ||
                                                       [ch_nomod isEqualToString:@"b"] ||
                                                       [ch_nomod isEqualToString:@"f"] ||
                                                        [ch_nomod isEqualToString:@"d"] ||
                                                        [ch_nomod isEqualToString:@"m"] ||
                                                        [ch_nomod isEqualToString:@"e"] ||
                                                        (renderer_->snapshot().is_standalone &&
                                                         ([ch_nomod isEqualToString:@"s"] ||
                                                          [ch_nomod isEqualToString:@","])) ||
                                                       (shift && [ch_nomod isEqualToString:@"s"]))) {
                                             const uint32_t ch = static_cast<uint32_t>(
                                                 [ch_nomod characterAtIndex:0]);
                                             redraw = renderer_->on_key_down(ch, mmods);
                                             consumed = redraw;
                                           } else if (!cmd && !ctrl && !opt && (kc == 126 || kc == 125)) {
                                             redraw = renderer_->on_key_down(
                                                 (kc == 126) ? PUGL_KEY_UP : PUGL_KEY_DOWN, mmods);
                                             consumed = redraw;
                                           } else if (!cmd && !ctrl && !opt && (kc == 51 || kc == 117)) {
                                             redraw = renderer_->on_key_down(
                                                 (kc == 51) ? PUGL_KEY_BACKSPACE : PUGL_KEY_DELETE,
                                                 mmods);
                                             consumed = redraw;
                                           } else if (!cmd && !ctrl && !opt && kc == 49 &&
                                                      renderer_->snapshot().looper_open) {
                                             redraw = renderer_->on_key_down(' ', mmods);
                                             consumed = redraw;
                                           } else if (!cmd && !ctrl && !opt && kc == 115 &&
                                                      renderer_->snapshot().looper_open) {
                                             redraw = renderer_->on_key_down(PUGL_KEY_HOME, mmods);
                                             consumed = redraw;
                                           } else if (!cmd && !ctrl && !opt && ch_nomod &&
                                                      ([ch_nomod isEqualToString:@"b"] ||
                                                       [ch_nomod isEqualToString:@"t"] ||
                                                       [ch_nomod isEqualToString:@"r"] ||
                                                       [ch_nomod isEqualToString:@"l"] ||
                                                       (renderer_->snapshot().looper_open &&
                                                        ([ch_nomod isEqualToString:@"w"] ||
                                                         [ch_nomod isEqualToString:@"m"] ||
                                                         [ch_nomod isEqualToString:@"s"] ||
                                                         [ch_nomod isEqualToString:@"0"])) ||
                                                       ([ch_nomod length] == 1 &&
                                                        [ch_nomod characterAtIndex:0] >= '1' &&
                                                        [ch_nomod characterAtIndex:0] <= '8'))) {
                                             const uint32_t ch = static_cast<uint32_t>(
                                                 [ch_nomod characterAtIndex:0]);
                                             redraw = renderer_->on_key_down(ch, mmods);
                                             consumed = redraw;
                                           }
                                         }

                                         if (consumed) {
                                           if (redraw && view_) {
                                             puglObscureView(view_);
                                           }
                                           return nil;
                                         }
                                         return event;
                                       }];
    } else if (!want && key_monitor_) {
      [NSEvent removeMonitor:key_monitor_];
      key_monitor_ = nil;
    }
  }

  UiHostBridge* bridge_ = nullptr;
  std::unique_ptr<UiRenderer> renderer_;
  PuglWorld* world_ = nullptr;
  PuglView* view_ = nullptr;
  void* drop_container_ = nullptr;
  id key_monitor_ = nil;
  id focus_observer_ = nil;
  id live_resize_start_obs_ = nil;
  id live_resize_end_obs_ = nil;
  CGColorSpaceRef color_space_ = nullptr;
  UiCursorHint last_cursor_hint_ = UiCursorHint::kDefault;
  bool cursor_hint_applied_ = false;
  uint32_t idle_timer_ticks_ = 0u;
  BLImage backbuffer_;
  uint32_t logical_w_ = kWinWidth;
  uint32_t logical_h_ = kWinHeight;
  double user_zoom_ = 1.0;
  bool realized_ = false;
  bool visible_ = false;
  bool syncing_frames_ = false;
  bool resize_drag_active_ = false;
  double resize_drag_xroot_ = 0.0;
  double resize_drag_yroot_ = 0.0;
  double resize_drag_start_w_ = 0.0;
  double resize_drag_start_h_ = 0.0;
  double resize_last_req_time_ = 0.0;
};

}  // namespace

std::unique_ptr<UiPlatformView> UiPlatformView::create_native() {
  return std::make_unique<MacPlatformView>();
}

}  // namespace rt_amp::ui
