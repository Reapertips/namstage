#include "assets/Tone3000Client.h"

#include <curl/curl.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <sys/random.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace rt_amp::assets::detail {
namespace {

bool spawn_detached(const std::vector<std::string>& args) {
  if (args.empty()) return false;
  const pid_t pid = ::fork();
  if (pid < 0) return false;
  if (pid == 0) {
    // Double-fork so the child is reparented to init and never becomes a zombie.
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

bool pipe_stdin_to_cmd(const std::vector<std::string>& args, const std::string& data) {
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

struct CurlWriteCtx {
  std::vector<uint8_t>* body = nullptr;
  const std::function<void(size_t, int64_t)>* on_progress = nullptr;
  const std::atomic<bool>* cancel_flag = nullptr;
  int64_t total_len = -1;
  bool too_large = false;
};

size_t curl_write_cb(char* ptr, size_t size, size_t nmemb, void* userdata) {
  auto* ctx = static_cast<CurlWriteCtx*>(userdata);
  const size_t n = size * nmemb;
  if (!ctx || !ctx->body) return 0;
  if (ctx->cancel_flag && ctx->cancel_flag->load(std::memory_order_acquire)) return 0;
  constexpr size_t kMaxResponseBytes = 64u * 1024u * 1024u;
  if (ctx->body->size() + n > kMaxResponseBytes) {
    ctx->too_large = true;
    ctx->body->clear();
    return 0;
  }
  const auto* u8 = reinterpret_cast<const uint8_t*>(ptr);
  ctx->body->insert(ctx->body->end(), u8, u8 + n);
  if (ctx->on_progress && *ctx->on_progress) {
    (*ctx->on_progress)(ctx->body->size(), ctx->total_len);
  }
  return n;
}

int curl_xferinfo_cb(void* userdata, curl_off_t dltotal, curl_off_t /*dlnow*/,
                     curl_off_t /*ultotal*/, curl_off_t /*ulnow*/) {
  auto* ctx = static_cast<CurlWriteCtx*>(userdata);
  if (!ctx) return 0;
  if (dltotal > 0) ctx->total_len = static_cast<int64_t>(dltotal);
  if (ctx->cancel_flag && ctx->cancel_flag->load(std::memory_order_acquire)) return 1;
  return 0;
}

std::filesystem::path current_module_dir() {
  Dl_info info{};
  if (dladdr(reinterpret_cast<const void*>(&current_module_dir), &info) && info.dli_fname) {
    std::error_code ec;
    auto p = std::filesystem::weakly_canonical(std::filesystem::path(info.dli_fname), ec);
    if (!ec) return p.parent_path();
    return std::filesystem::path(info.dli_fname).parent_path();
  }
  return {};
}

}  // namespace

bool platform_random_bytes(uint8_t* dst, size_t len) {
  if (!dst || len == 0) return true;
  size_t off = 0;
  while (off < len) {
    const ssize_t n = ::getrandom(dst + off, len - off, 0);
    if (n > 0) {
      off += static_cast<size_t>(n);
      continue;
    }
    std::ifstream urand("/dev/urandom", std::ios::binary);
    if (!urand) return false;
    urand.read(reinterpret_cast<char*>(dst + off), static_cast<std::streamsize>(len - off));
    return urand.good() || static_cast<size_t>(urand.gcount()) == (len - off);
  }
  return true;
}

bool platform_open_browser(const std::string& url) {
  if (url.rfind("https://", 0) != 0 && url.rfind("http://127.0.0.1:", 0) != 0) return false;
  return spawn_detached({"xdg-open", url});
}

bool platform_open_file(const std::string& file_path) {
  if (file_path.empty()) return false;
  return spawn_detached({"xdg-open", file_path});
}

std::string platform_find_user_guide_pdf() {
  std::error_code ec;
  const auto mod_dir = current_module_dir();
  if (!mod_dir.empty()) {
    const auto near_pdf = mod_dir / "NamStage User Guide.pdf";
    if (std::filesystem::exists(near_pdf, ec)) return near_pdf.string();
    const auto parent_pdf = mod_dir.parent_path() / "NamStage User Guide.pdf";
    if (std::filesystem::exists(parent_pdf, ec)) return parent_pdf.string();
  }
  const std::filesystem::path usr_pdf("/usr/local/share/namstage/NamStage User Guide.pdf");
  if (std::filesystem::exists(usr_pdf, ec)) return usr_pdf.string();
  if (const char* home = std::getenv("HOME")) {
    const auto local_pdf =
        std::filesystem::path(home) / ".local" / "share" / "namstage" / "NamStage User Guide.pdf";
    if (std::filesystem::exists(local_pdf, ec)) return local_pdf.string();
  }
  return {};
}

bool platform_copy_to_clipboard(const std::string& text) {
  if (std::getenv("WAYLAND_DISPLAY") != nullptr) {
    if (pipe_stdin_to_cmd({"wl-copy"}, text)) return true;
  }
  if (pipe_stdin_to_cmd({"xclip", "-selection", "clipboard"}, text)) return true;
  if (pipe_stdin_to_cmd({"xsel", "--clipboard", "--input"}, text)) return true;
  return false;
}

std::string platform_detect_plugin_format() {
  Dl_info info{};
  if (dladdr(reinterpret_cast<const void*>(&platform_detect_plugin_format), &info) &&
      info.dli_fname) {
    std::string p(info.dli_fname);
    for (char& c : p) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (p.find(".vst3/") != std::string::npos ||
        (p.size() >= 5u && p.compare(p.size() - 5u, 5u, ".vst3") == 0)) {
      return "VST3";
    }
    if (p.find(".clap/") != std::string::npos ||
        (p.size() >= 5u && p.compare(p.size() - 5u, 5u, ".clap") == 0)) {
      return "CLAP";
    }
  }
  return "CLAP";
}

void platform_bring_app_to_front() {}

bool platform_open_webview_modal(const std::string& url,
                                 const std::string& /*title*/,
                                 const std::string& /*callback_prefix*/,
                                 const std::function<void()>& /*on_user_closed*/) {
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
  if (cancel_flag.load(std::memory_order_acquire)) {
    resp.error = "Canceled";
    return resp;
  }

  static const bool kCurlReady = (curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK);
  if (!kCurlReady) {
    resp.error = "curl_global_init failed";
    return resp;
  }

  CURL* curl = curl_easy_init();
  if (!curl) {
    resp.error = "curl_easy_init failed";
    return resp;
  }

#ifndef RT_AMP_VERSION_STRING
#define RT_AMP_VERSION_STRING "1.0.0"
#endif
  const std::string ua = std::string("NamStage/") + RT_AMP_VERSION_STRING;

  struct curl_slist* headers = nullptr;
  if (!bearer_token.empty()) {
    const std::string h = "Authorization: Bearer " + bearer_token;
    headers = curl_slist_append(headers, h.c_str());
  }
  if (!content_type.empty()) {
    const std::string h = "Content-Type: " + content_type;
    headers = curl_slist_append(headers, h.c_str());
  }

  CurlWriteCtx wctx{};
  wctx.body = &resp.body;
  wctx.on_progress = &on_progress;
  wctx.cancel_flag = &cancel_flag;

  curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
  curl_easy_setopt(curl, CURLOPT_USERAGENT, ua.c_str());
  curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
  curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 8L);
  curl_easy_setopt(curl, CURLOPT_TIMEOUT, 30L);
  curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
  curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, &curl_write_cb);
  curl_easy_setopt(curl, CURLOPT_WRITEDATA, &wctx);
  curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
  curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, &curl_xferinfo_cb);
  curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &wctx);
  if (headers) curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);

  if (method == "POST") {
    curl_easy_setopt(curl, CURLOPT_POST, 1L);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body.data());
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(body.size()));
  } else if (method != "GET") {
    curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, method.c_str());
    if (!body.empty()) {
      curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body.data());
      curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(body.size()));
    }
  }

  const CURLcode rc = curl_easy_perform(curl);
  if (rc == CURLE_OK) {
    long http_code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
    resp.status_code = static_cast<int>(http_code);
  } else if (cancel_flag.load(std::memory_order_acquire)) {
    resp.error = "Canceled";
  } else if (wctx.too_large) {
    resp.error = "Response exceeds size limit";
  } else {
    resp.error = curl_easy_strerror(rc);
  }

  if (headers) curl_slist_free_all(headers);
  curl_easy_cleanup(curl);
  return resp;
}

}  // namespace rt_amp::assets::detail
