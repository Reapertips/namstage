#include "assets/Tone3000Client.h"

#include <windows.h>
#include <bcrypt.h>
#include <shellapi.h>
#include <winhttp.h>

#include <cctype>
#include <cstring>
#include <cwctype>
#include <vector>

namespace rt_amp::assets::detail {
namespace {

std::wstring utf8_to_wide(const std::string& s) {
  if (s.empty()) return {};
  const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
  if (n <= 0) return {};
  std::wstring out(static_cast<size_t>(n), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), out.data(), n);
  return out;
}

}  // namespace

bool platform_random_bytes(uint8_t* dst, size_t len) {
  if (!dst || len == 0) return true;
  return BCryptGenRandom(nullptr, dst, static_cast<ULONG>(len),
                         BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0;
}

bool platform_open_browser(const std::string& url) {
  if (url.rfind("https://", 0) != 0 && url.rfind("http://127.0.0.1:", 0) != 0) return false;
  const std::wstring wurl = utf8_to_wide(url);
  if (wurl.empty()) return false;
  const INT_PTR rc = reinterpret_cast<INT_PTR>(
      ShellExecuteW(nullptr, L"open", wurl.c_str(), nullptr, nullptr, SW_SHOWNORMAL));
  return rc > 32;
}

bool platform_open_file(const std::string& file_path) {
  if (file_path.empty()) return false;
  const std::wstring wpath = utf8_to_wide(file_path);
  if (wpath.empty()) return false;
  const INT_PTR rc = reinterpret_cast<INT_PTR>(
      ShellExecuteW(nullptr, L"open", wpath.c_str(), nullptr, nullptr, SW_SHOWNORMAL));
  return rc > 32;
}

std::string platform_find_user_guide_pdf() {
  std::error_code ec;
  HMODULE hmod = nullptr;
  if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                             GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                         reinterpret_cast<LPCWSTR>(&platform_find_user_guide_pdf), &hmod) &&
      hmod) {
    std::vector<wchar_t> buf(1024u, L'\0');
    const DWORD n = GetModuleFileNameW(hmod, buf.data(), static_cast<DWORD>(buf.size()));
    if (n > 0 && n < buf.size()) {
      const std::filesystem::path mod_dir = std::filesystem::path(std::wstring(buf.data(), n)).parent_path();
      const auto near_pdf = mod_dir / "NamStage User Guide.pdf";
      if (std::filesystem::exists(near_pdf, ec)) return near_pdf.string();
      const auto parent_pdf = mod_dir.parent_path() / "NamStage User Guide.pdf";
      if (std::filesystem::exists(parent_pdf, ec)) return parent_pdf.string();
    }
  }
  const std::filesystem::path pf_pdf("C:\\Program Files\\NamStage\\NamStage User Guide.pdf");
  if (std::filesystem::exists(pf_pdf, ec)) return pf_pdf.string();
  return {};
}

bool platform_copy_to_clipboard(const std::string& text) {
  const std::wstring w = utf8_to_wide(text);
  if (!OpenClipboard(nullptr)) return false;
  EmptyClipboard();
  bool ok = false;
  const size_t bytes = (w.size() + 1u) * sizeof(wchar_t);
  HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, bytes);
  if (mem) {
    void* dst = GlobalLock(mem);
    if (dst) {
      std::memcpy(dst, w.c_str(), bytes);
      GlobalUnlock(mem);
      if (SetClipboardData(CF_UNICODETEXT, mem) != nullptr) {
        ok = true;
      } else {
        GlobalFree(mem);
      }
    } else {
      GlobalFree(mem);
    }
  }
  CloseClipboard();
  return ok;
}

std::string platform_detect_plugin_format() {
  HMODULE hmod = nullptr;
  if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                             GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                         reinterpret_cast<LPCWSTR>(&platform_detect_plugin_format), &hmod) &&
      hmod) {
    std::vector<wchar_t> buf(1024u, L'\0');
    const DWORD n = GetModuleFileNameW(hmod, buf.data(), static_cast<DWORD>(buf.size()));
    if (n > 0 && n < buf.size()) {
      std::wstring p(buf.data(), n);
      for (wchar_t& c : p) c = static_cast<wchar_t>(std::towlower(c));
      if (p.find(L".vst3\\") != std::wstring::npos || p.find(L".vst3/") != std::wstring::npos ||
          (p.size() >= 5u && p.compare(p.size() - 5u, 5u, L".vst3") == 0)) {
        return "VST3";
      }
      if (p.find(L".clap\\") != std::wstring::npos || p.find(L".clap/") != std::wstring::npos ||
          (p.size() >= 5u && p.compare(p.size() - 5u, 5u, L".clap") == 0)) {
        return "CLAP";
      }
    }
  }
  return "CLAP";
}

void platform_bring_app_to_front() {
  HWND hwnd = GetActiveWindow();
  if (!hwnd) {
    DWORD pid = GetCurrentProcessId();
    HWND cur = GetTopWindow(nullptr);
    while (cur) {
      DWORD wp = 0;
      GetWindowThreadProcessId(cur, &wp);
      if (wp == pid && IsWindowVisible(cur)) {
        hwnd = cur;
        break;
      }
      cur = GetNextWindow(cur, GW_HWNDNEXT);
    }
  }
  if (hwnd) {
    if (IsIconic(hwnd)) ShowWindow(hwnd, SW_RESTORE);
    SetForegroundWindow(hwnd);
  }
}

bool platform_open_webview_modal(const std::string& url,
                                 const std::string& /*title*/,
                                 const std::string& /*callback_prefix*/,
                                 const std::function<void()>& /*on_user_closed*/) {
  // Check if WebView2 runtime loader is present; fall back cleanly to default browser
  // so no unvendored WebView2 SDK headers are required for MSVC builds.
  HMODULE wv2 = LoadLibraryW(L"WebView2Loader.dll");
  if (wv2) {
    FreeLibrary(wv2);
  }
  return platform_open_browser(url);
}

void platform_close_webview_modal() {}

bool platform_transcode_image_to_png(const std::vector<uint8_t>& /*raw_bytes*/,
                                     std::vector<uint8_t>& out_png) {
  out_png.clear();
  return false;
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
  const std::wstring wurl = utf8_to_wide(url);
  URL_COMPONENTS uc{};
  uc.dwStructSize = sizeof(uc);
  wchar_t host[256]{};
  wchar_t path[2048]{};
  uc.lpszHostName = host;
  uc.dwHostNameLength = static_cast<DWORD>(std::size(host));
  uc.lpszUrlPath = path;
  uc.dwUrlPathLength = static_cast<DWORD>(std::size(path));
  if (!WinHttpCrackUrl(wurl.c_str(), static_cast<DWORD>(wurl.size()), 0, &uc)) {
    resp.error = "Invalid URL";
    return resp;
  }

#ifndef RT_AMP_VERSION_STRING
#define RT_AMP_VERSION_STRING "1.0.0"
#endif
  if (cancel_flag.load(std::memory_order_acquire)) {
    resp.error = "Canceled";
    return resp;
  }
  const std::wstring wua = utf8_to_wide(std::string("NamStage/") + RT_AMP_VERSION_STRING);
  HINTERNET hSession =
      WinHttpOpen(wua.c_str(), WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, nullptr, nullptr, 0);
  if (!hSession) {
    resp.error = "WinHttpOpen failed";
    return resp;
  }
  // Prevent blocking DAW teardown for 60s when offline/firewalled
  WinHttpSetTimeouts(hSession, 5000, 5000, 8000, 15000);
  if (cancel_flag.load(std::memory_order_acquire)) {
    WinHttpCloseHandle(hSession);
    resp.error = "Canceled";
    return resp;
  }
  HINTERNET hConnect = WinHttpConnect(hSession, host, uc.nPort, 0);
  if (!hConnect) {
    WinHttpCloseHandle(hSession);
    resp.error = "WinHttpConnect failed";
    return resp;
  }

  const DWORD flags = (uc.nScheme == INTERNET_SCHEME_HTTPS) ? WINHTTP_FLAG_SECURE : 0;
  const std::wstring wmethod = utf8_to_wide(method);
  HINTERNET hReq = WinHttpOpenRequest(hConnect, wmethod.c_str(), path, nullptr, WINHTTP_NO_REFERER,
                                      WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
  if (!hReq) {
    WinHttpCloseHandle(hConnect);
    WinHttpCloseHandle(hSession);
    resp.error = "WinHttpOpenRequest failed";
    return resp;
  }

  std::wstring headers;
  if (!bearer_token.empty()) {
    headers += L"Authorization: Bearer " + utf8_to_wide(bearer_token) + L"\r\n";
  }
  if (!content_type.empty()) {
    headers += L"Content-Type: " + utf8_to_wide(content_type) + L"\r\n";
  }
  if (!headers.empty()) {
    WinHttpAddRequestHeaders(hReq, headers.c_str(), static_cast<DWORD>(headers.size()),
                             WINHTTP_ADDREQ_FLAG_ADD);
  }

  if (cancel_flag.load(std::memory_order_acquire)) {
    WinHttpCloseHandle(hReq);
    WinHttpCloseHandle(hConnect);
    WinHttpCloseHandle(hSession);
    resp.error = "Canceled";
    return resp;
  }

  const BOOL sent = WinHttpSendRequest(
      hReq, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
      body.empty() ? WINHTTP_NO_REQUEST_DATA : const_cast<char*>(body.data()),
      static_cast<DWORD>(body.size()), static_cast<DWORD>(body.size()), 0);
  if (cancel_flag.load(std::memory_order_acquire)) {
    WinHttpCloseHandle(hReq);
    WinHttpCloseHandle(hConnect);
    WinHttpCloseHandle(hSession);
    resp.error = "Canceled";
    return resp;
  }
  if (!sent || !WinHttpReceiveResponse(hReq, nullptr)) {
    WinHttpCloseHandle(hReq);
    WinHttpCloseHandle(hConnect);
    WinHttpCloseHandle(hSession);
    resp.error = "HTTPS request failed";
    return resp;
  }

  DWORD status = 0;
  DWORD sz = sizeof(status);
  WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, nullptr,
                      &status, &sz, nullptr);
  resp.status_code = static_cast<int>(status);

  DWORD cl_val = 0;
  sz = sizeof(cl_val);
  int64_t total_len = -1;
  if (WinHttpQueryHeaders(hReq, WINHTTP_QUERY_CONTENT_LENGTH | WINHTTP_QUERY_FLAG_NUMBER, nullptr,
                          &cl_val, &sz, nullptr)) {
    total_len = static_cast<int64_t>(cl_val);
  }

  constexpr size_t kMaxResponseBytes = 64u * 1024u * 1024u;
  for (;;) {
    if (cancel_flag.load(std::memory_order_acquire)) {
      resp.error = "Canceled";
      break;
    }
    DWORD avail = 0;
    if (!WinHttpQueryDataAvailable(hReq, &avail) || avail == 0) break;
    if (resp.body.size() + static_cast<size_t>(avail) > kMaxResponseBytes) {
      resp.error = "Response exceeds size limit";
      resp.body.clear();
      break;
    }
    std::vector<uint8_t> chunk(avail);
    DWORD read = 0;
    if (!WinHttpReadData(hReq, chunk.data(), avail, &read) || read == 0) break;
    resp.body.insert(resp.body.end(), chunk.begin(), chunk.begin() + read);
    if (on_progress) on_progress(resp.body.size(), total_len);
  }

  WinHttpCloseHandle(hReq);
  WinHttpCloseHandle(hConnect);
  WinHttpCloseHandle(hSession);
  return resp;
}

}  // namespace rt_amp::assets::detail
