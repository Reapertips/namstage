#include "assets/Tone3000Client.h"

#import <AppKit/AppKit.h>
#import <Foundation/Foundation.h>
#import <ImageIO/ImageIO.h>
#import <WebKit/WebKit.h>

#include <cctype>
#include <chrono>
#include <condition_variable>
#include <dlfcn.h>
#include <memory>
#include <mutex>
#include <stdlib.h>

@interface RtT3kSessionDelegate : NSObject <NSURLSessionTaskDelegate>
@end

@implementation RtT3kSessionDelegate
- (void)URLSession:(NSURLSession*)session
                          task:(NSURLSessionTask*)task
    willPerformHTTPRedirection:(NSHTTPURLResponse*)response
                    newRequest:(NSURLRequest*)request
             completionHandler:(void (^)(NSURLRequest*))completionHandler {
  (void)session;
  (void)response;
  NSString* host = [[[request URL] host] lowercaseString];
  const BOOL same_t3k =
      host && ([host isEqualToString:@"tone3000.com"] || [host hasSuffix:@".tone3000.com"]);
  NSString* orig_auth = [[task originalRequest] valueForHTTPHeaderField:@"Authorization"];
  NSMutableURLRequest* next = [request mutableCopy];
#if !__has_feature(objc_arc)
  [next autorelease];
#endif
  if (same_t3k && orig_auth && [orig_auth length] > 0) {
    [next setValue:orig_auth forHTTPHeaderField:@"Authorization"];
  } else {
    [next setValue:nil forHTTPHeaderField:@"Authorization"];
  }
  completionHandler(next);
}
@end

@interface RtT3kWebModalController
    : NSObject <NSWindowDelegate, WKNavigationDelegate, WKUIDelegate>
@property(nonatomic, retain) NSWindow* window;
@property(nonatomic, retain) WKWebView* webView;
@property(nonatomic, copy) NSString* callbackPrefix;
@property(nonatomic, assign) BOOL programmaticClose;
@end

namespace {
std::mutex g_t3k_web_mu;
RtT3kWebModalController* g_t3k_web_ctrl = nil;
std::function<void()> g_t3k_user_closed_cb;
}  // namespace

@implementation RtT3kWebModalController
- (void)dealloc {
  [_window setDelegate:nil];
  [_webView setNavigationDelegate:nil];
  [_webView setUIDelegate:nil];
  [_window release];
  [_webView release];
  [_callbackPrefix release];
  [super dealloc];
}

- (WKWebView*)webView:(WKWebView*)webView
    createWebViewWithConfiguration:(WKWebViewConfiguration*)configuration
               forNavigationAction:(WKNavigationAction*)navigationAction
                    windowFeatures:(WKWindowFeatures*)windowFeatures {
  (void)configuration;
  (void)windowFeatures;
  if (!navigationAction.targetFrame || !navigationAction.targetFrame.isMainFrame) {
    if (navigationAction.request) {
      [webView loadRequest:navigationAction.request];
    }
  }
  return nil;
}

- (void)windowWillClose:(NSNotification*)notification {
  (void)notification;
  std::function<void()> cb;
  {
    std::lock_guard<std::mutex> lk(g_t3k_web_mu);
    if (!self.programmaticClose) {
      cb = std::move(g_t3k_user_closed_cb);
    }
    g_t3k_user_closed_cb = {};
    if (g_t3k_web_ctrl == self) {
      [g_t3k_web_ctrl autorelease];
      g_t3k_web_ctrl = nil;
    }
  }
  if (cb) cb();
}
@end

namespace rt_amp::assets::detail {

bool platform_random_bytes(uint8_t* dst, size_t len) {
  if (!dst || len == 0) return true;
  arc4random_buf(dst, len);
  return true;
}

bool is_safe_browser_url(const std::string& url) {
  return url.rfind("https://", 0) == 0 || url.rfind("http://127.0.0.1:", 0) == 0;
}

bool platform_open_browser(const std::string& url) {
  if (!is_safe_browser_url(url)) return false;
  @autoreleasepool {
    NSString* str = [NSString stringWithUTF8String:url.c_str()];
    NSURL* nsurl = str ? [NSURL URLWithString:str] : nil;
    if (!nsurl) return false;
    if ([NSThread isMainThread]) {
      return [[NSWorkspace sharedWorkspace] openURL:nsurl] == YES;
    }
    // Use dispatch_async so background OAuth/community workers can never AB-BA deadlock
    // with the main thread joining workers during plugin/app shutdown.
#if !__has_feature(objc_arc)
    [nsurl retain];
#endif
    dispatch_async(dispatch_get_main_queue(), ^{
      @autoreleasepool {
        [[NSWorkspace sharedWorkspace] openURL:nsurl];
#if !__has_feature(objc_arc)
        [nsurl release];
#endif
      }
    });
    return true;
  }
}

bool platform_open_file(const std::string& file_path) {
  if (file_path.empty()) return false;
  __block bool opened = false;
  @autoreleasepool {
    NSString* str = [NSString stringWithUTF8String:file_path.c_str()];
    NSURL* nsurl = str ? [NSURL fileURLWithPath:str] : nil;
    if (!nsurl) return false;
    if ([NSThread isMainThread]) {
      opened = [[NSWorkspace sharedWorkspace] openURL:nsurl] == YES;
    } else {
      dispatch_sync(dispatch_get_main_queue(), ^{
        @autoreleasepool {
          opened = [[NSWorkspace sharedWorkspace] openURL:nsurl] == YES;
        }
      });
    }
  }
  return opened;
}

std::string platform_find_user_guide_pdf() {
  std::error_code ec;
  Dl_info dli{};
  if (dladdr(reinterpret_cast<const void*>(&platform_find_user_guide_pdf), &dli) != 0 &&
      dli.dli_fname) {
    std::filesystem::path bin_path(dli.dli_fname);
    // Inside .app / .vst3 / .clap: Contents/MacOS/<bin> -> Contents/Resources/NamStage User Guide.pdf
    const auto res_pdf = bin_path.parent_path().parent_path() / "Resources" / "NamStage User Guide.pdf";
    if (std::filesystem::exists(res_pdf, ec)) {
      return res_pdf.string();
    }
  }
  const std::filesystem::path app_pdf("/Applications/NamStage.app/Contents/Resources/NamStage User Guide.pdf");
  if (std::filesystem::exists(app_pdf, ec)) {
    return app_pdf.string();
  }
  return {};
}

bool platform_copy_to_clipboard(const std::string& text) {
  __block bool ok = false;
  auto copy_block = ^{
    @autoreleasepool {
      NSString* str = [NSString stringWithUTF8String:text.c_str()];
      if (!str) return;
      NSPasteboard* pb = [NSPasteboard generalPasteboard];
      if (!pb) return;
      [pb clearContents];
      ok = [pb setString:str forType:NSPasteboardTypeString] == YES;
    }
  };
  if ([NSThread isMainThread]) {
    copy_block();
  } else {
    dispatch_sync(dispatch_get_main_queue(), copy_block);
  }
  return ok;
}

std::string platform_detect_plugin_format() {
  Dl_info dli{};
  if (dladdr(reinterpret_cast<const void*>(&platform_detect_plugin_format), &dli) != 0 &&
      dli.dli_fname) {
    std::string p(dli.dli_fname);
    for (char& c : p) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (p.find(".vst3/") != std::string::npos || p.ends_with(".vst3")) return "VST3";
    if (p.find(".clap/") != std::string::npos || p.ends_with(".clap")) return "CLAP";
    if (p.find(".component/") != std::string::npos || p.ends_with(".component")) return "AU";
  }
  return "CLAP";
}

void platform_bring_app_to_front() {
  dispatch_async(dispatch_get_main_queue(), ^{
    @autoreleasepool {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
      [[NSRunningApplication currentApplication]
          activateWithOptions:NSApplicationActivateIgnoringOtherApps];
      [NSApp activateIgnoringOtherApps:YES];
#pragma clang diagnostic pop
      if (NSWindow* kw = [NSApp keyWindow]) {
        [kw orderFrontRegardless];
      } else {
        for (NSWindow* w in [NSApp windows]) {
          if ([w isVisible] && ![w isMiniaturized]) {
            [w makeKeyAndOrderFront:nil];
            break;
          }
        }
      }
    }
  });
}

void platform_close_webview_modal() {
  auto close_block = ^{
    @autoreleasepool {
      RtT3kWebModalController* ctrl = nil;
      {
        std::lock_guard<std::mutex> lk(g_t3k_web_mu);
        ctrl = g_t3k_web_ctrl;
        g_t3k_user_closed_cb = {};
        if (ctrl) {
          ctrl.programmaticClose = YES;
          [ctrl retain];
        }
      }
      if (ctrl && ctrl.window) {
        [ctrl.window close];
      }
      if (ctrl) {
        [ctrl release];
      }
    }
  };
  if ([NSThread isMainThread]) {
    close_block();
  } else {
    dispatch_async(dispatch_get_main_queue(), close_block);
  }
}

bool platform_open_webview_modal(const std::string& url,
                                 const std::string& title,
                                 const std::string& callback_prefix,
                                 const std::function<void()>& on_user_closed) {
  if (!is_safe_browser_url(url) || !NSApp) return false;
  __block bool ok = false;
  auto open_block = ^{
    @autoreleasepool {
      NSString* ns_url_s = [NSString stringWithUTF8String:url.c_str()];
      NSURL* ns_url = ns_url_s ? [NSURL URLWithString:ns_url_s] : nil;
      if (!ns_url) return;

      RtT3kWebModalController* prev = nil;
      {
        std::lock_guard<std::mutex> lk(g_t3k_web_mu);
        prev = g_t3k_web_ctrl;
        g_t3k_web_ctrl = nil;
        g_t3k_user_closed_cb = {};
        if (prev) prev.programmaticClose = YES;
      }
      if (prev) {
        if (prev.window) [prev.window close];
        [prev release];
      }

      NSRect screen_frame = [[NSScreen mainScreen] visibleFrame];
      if (NSIsEmptyRect(screen_frame)) {
        screen_frame = NSMakeRect(0, 0, 1280, 800);
      }
      const CGFloat win_w = std::min<CGFloat>(1040.0, screen_frame.size.width - 40.0);
      const CGFloat win_h = std::min<CGFloat>(720.0, screen_frame.size.height - 40.0);
      const CGFloat win_x = screen_frame.origin.x + (screen_frame.size.width - win_w) * 0.5;
      const CGFloat win_y = screen_frame.origin.y + (screen_frame.size.height - win_h) * 0.5;
      NSRect win_rect = NSMakeRect(win_x, win_y, win_w, win_h);

      NSWindowStyleMask mask =
          NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskResizable;
      NSWindow* win = [[NSWindow alloc] initWithContentRect:win_rect
                                                  styleMask:mask
                                                    backing:NSBackingStoreBuffered
                                                      defer:NO];
      if (!win) return;
      [win setReleasedWhenClosed:NO];
      [win setAppearance:[NSAppearance appearanceNamed:NSAppearanceNameDarkAqua]];
      NSString* ns_title = [NSString stringWithUTF8String:(title.empty() ? "TONE3000" : title.c_str())];
      if (ns_title) [win setTitle:ns_title];
      [win setMinSize:NSMakeSize(640.0, 480.0)];

      WKWebViewConfiguration* cfg = [[WKWebViewConfiguration alloc] init];
      [cfg setWebsiteDataStore:[WKWebsiteDataStore defaultDataStore]];
      WKWebView* web =
          [[WKWebView alloc] initWithFrame:[[win contentView] bounds] configuration:cfg];
      [cfg release];
      if (!web) {
        [win release];
        return;
      }
      [web setAutoresizingMask:(NSViewWidthSizable | NSViewHeightSizable)];
      [web setValue:@NO forKey:@"drawsBackground"];

      RtT3kWebModalController* ctrl = [[RtT3kWebModalController alloc] init];
      ctrl.window = win;
      ctrl.webView = web;
      ctrl.callbackPrefix = callback_prefix.empty()
                                ? @""
                                : [NSString stringWithUTF8String:callback_prefix.c_str()];
      ctrl.programmaticClose = NO;

      [win setDelegate:ctrl];
      [web setNavigationDelegate:ctrl];
      [web setUIDelegate:ctrl];
      [[win contentView] addSubview:web];

      {
        std::lock_guard<std::mutex> lk(g_t3k_web_mu);
        g_t3k_web_ctrl = [ctrl retain];
        g_t3k_user_closed_cb = on_user_closed;
      }
      [ctrl release];
      [win release];
      [web release];

      NSURLRequest* req = [NSURLRequest requestWithURL:ns_url];
      [web loadRequest:req];
      [win makeKeyAndOrderFront:nil];
      ok = true;
    }
  };

  if ([NSThread isMainThread]) {
    open_block();
  } else {
    dispatch_sync(dispatch_get_main_queue(), open_block);
  }
  return ok;
}

bool platform_transcode_image_to_png(const std::vector<uint8_t>& raw_bytes,
                                     std::vector<uint8_t>& out_png) {
  out_png.clear();
  if (raw_bytes.empty()) return false;
  @autoreleasepool {
    CFDataRef src_data = CFDataCreate(kCFAllocatorDefault, raw_bytes.data(),
                                      static_cast<CFIndex>(raw_bytes.size()));
    if (!src_data) return false;
    CGImageSourceRef src = CGImageSourceCreateWithData(src_data, nil);
    CFRelease(src_data);
    if (!src) return false;
    CGImageRef cg_img = CGImageSourceCreateImageAtIndex(src, 0, nil);
    CFRelease(src);
    if (!cg_img) return false;

    CFMutableDataRef dst_data = CFDataCreateMutable(kCFAllocatorDefault, 0);
    if (!dst_data) {
      CGImageRelease(cg_img);
      return false;
    }
    CGImageDestinationRef dst =
        CGImageDestinationCreateWithData(dst_data, CFSTR("public.png"), 1, nil);
    bool success = false;
    if (dst) {
      CGImageDestinationAddImage(dst, cg_img, nil);
      success = CGImageDestinationFinalize(dst);
      CFRelease(dst);
    }
    CGImageRelease(cg_img);
    if (success && CFDataGetLength(dst_data) > 0) {
      const auto* ptr = CFDataGetBytePtr(dst_data);
      out_png.assign(ptr, ptr + CFDataGetLength(dst_data));
    } else {
      success = false;
    }
    CFRelease(dst_data);
    return success;
  }
}

Tone3000HttpResponse platform_https_request(
    const std::string& method,
    const std::string& url,
    const std::string& bearer_token,
    const std::string& content_type,
    const std::string& body,
    const std::function<void(size_t received, int64_t total)>& on_progress,
    const std::atomic<bool>& cancel_flag) {
  Tone3000HttpResponse resp{};
  if (url.empty()) {
    resp.error = "Empty URL";
    return resp;
  }

  struct SharedWait {
    std::mutex mu;
    std::condition_variable cv;
    bool done = false;
    Tone3000HttpResponse result;
  };
  auto wait = std::make_shared<SharedWait>();

  @autoreleasepool {
    NSString* ns_url_str = [NSString stringWithUTF8String:url.c_str()];
    NSURL* ns_url = ns_url_str ? [NSURL URLWithString:ns_url_str] : nil;
    if (!ns_url) {
      resp.error = "Invalid URL";
      return resp;
    }

    NSMutableURLRequest* req =
        [NSMutableURLRequest requestWithURL:ns_url
                                cachePolicy:NSURLRequestReloadIgnoringLocalCacheData
                            timeoutInterval:45.0];
    NSString* ns_method = [NSString stringWithUTF8String:method.c_str()];
    [req setHTTPMethod:(ns_method ? ns_method : @"GET")];
#ifndef RT_AMP_VERSION_STRING
#define RT_AMP_VERSION_STRING "1.0.0"
#endif
    [req setValue:@"NamStage/" RT_AMP_VERSION_STRING forHTTPHeaderField:@"User-Agent"];
    [req setValue:@"*/*" forHTTPHeaderField:@"Accept"];
    if (!bearer_token.empty()) {
      NSString* auth = [NSString stringWithFormat:@"Bearer %s", bearer_token.c_str()];
      [req setValue:auth forHTTPHeaderField:@"Authorization"];
    }
    if (!content_type.empty()) {
      NSString* ct = [NSString stringWithUTF8String:content_type.c_str()];
      if (ct) [req setValue:ct forHTTPHeaderField:@"Content-Type"];
    }
    if (!body.empty()) {
      NSData* post_data = [NSData dataWithBytes:body.data() length:body.size()];
      [req setHTTPBody:post_data];
    }

    NSURLSessionConfiguration* cfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];
    RtT3kSessionDelegate* del = [[RtT3kSessionDelegate alloc] init];
#if !__has_feature(objc_arc)
    [del autorelease];
#endif
    NSURLSession* session = [NSURLSession sessionWithConfiguration:cfg
                                                          delegate:del
                                                     delegateQueue:nil];

    NSURLSessionDataTask* task = [session
        dataTaskWithRequest:req
          completionHandler:^(NSData* data, NSURLResponse* response, NSError* error) {
            Tone3000HttpResponse r{};
            if ([response isKindOfClass:[NSHTTPURLResponse class]]) {
              NSHTTPURLResponse* http = (NSHTTPURLResponse*)response;
              r.status_code = static_cast<int>([http statusCode]);
              NSString* ct = [http valueForHTTPHeaderField:@"Content-Type"];
              if (ct) r.content_type = std::string([ct UTF8String]);
            }
            NSString* final_s = [[response URL] absoluteString];
            if (final_s) r.final_url = std::string([final_s UTF8String]);
            if (error) {
              NSString* desc = [error localizedDescription];
              r.error = desc ? std::string([desc UTF8String]) : "HTTPS request failed";
            } else if (data && [data length] > 0) {
              const auto* ptr = static_cast<const uint8_t*>([data bytes]);
              r.body.assign(ptr, ptr + [data length]);
            }
            {
              std::lock_guard<std::mutex> lk(wait->mu);
              wait->result = std::move(r);
              wait->done = true;
            }
            wait->cv.notify_all();
          }];

    [task resume];

    while (true) {
      if (cancel_flag.load(std::memory_order_acquire)) {
        [task cancel];
      }
      if (on_progress) {
        const int64_t exp = static_cast<int64_t>([task countOfBytesExpectedToReceive]);
        const int64_t rec = static_cast<int64_t>([task countOfBytesReceived]);
        if (rec > 0) {
          on_progress(static_cast<size_t>(rec), exp > 0 ? exp : -1);
        }
      }
      std::unique_lock<std::mutex> lk(wait->mu);
      if (wait->cv.wait_for(lk, std::chrono::milliseconds(50), [&]() { return wait->done; })) {
        resp = std::move(wait->result);
        break;
      }
    }

    [session finishTasksAndInvalidate];
  }
  return resp;
}

}  // namespace rt_amp::assets::detail
