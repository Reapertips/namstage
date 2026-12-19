#include "extfx/ExternalPluginCatalog.h"
#include "assets/UserDataMigration.h"
#include "extfx/AuBackend.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <unordered_map>

#if defined(__APPLE__) || defined(__linux__)
#include <dlfcn.h>
#include <fcntl.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
#elif defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <shlobj.h>
#endif

namespace fs = std::filesystem;

namespace rt_amp::extfx {
namespace {

int64_t file_mtime_epoch(const fs::path& p) {
  std::error_code ec;
  auto ft = fs::last_write_time(p, ec);
  if (ec) return 0;
  return static_cast<int64_t>(ft.time_since_epoch().count());
}

bool has_vst3_extension_ci(const fs::path& p) {
  std::string ext = p.extension().string();
  for (char& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return ext == ".vst3";
}

fs::path current_module_dir() {
#ifdef __APPLE__
  Dl_info info{};
  if (dladdr(reinterpret_cast<const void*>(&current_module_dir), &info) && info.dli_fname) {
    std::error_code ec;
    fs::path p = fs::weakly_canonical(fs::path(info.dli_fname), ec);
    return ec ? fs::path(info.dli_fname).parent_path() : p.parent_path();
  }
  uint32_t sz = 0;
  _NSGetExecutablePath(nullptr, &sz);
  if (sz > 0) {
    std::string buf(sz, '\0');
    if (_NSGetExecutablePath(buf.data(), &sz) == 0) {
      std::error_code ec;
      fs::path p = fs::weakly_canonical(fs::path(buf.c_str()), ec);
      return p.parent_path();
    }
  }
#elif defined(_WIN32)
  HMODULE mod = nullptr;
  if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                             GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                         reinterpret_cast<LPCWSTR>(&current_module_dir), &mod) &&
      mod != nullptr) {
    std::vector<wchar_t> buf(4096, L'\0');
    DWORD len = GetModuleFileNameW(mod, buf.data(), static_cast<DWORD>(buf.size()));
    if (len > 0 && len < buf.size()) {
      return fs::path(buf.data()).parent_path();
    }
  }
#elif defined(__linux__)
  Dl_info info{};
  if (dladdr(reinterpret_cast<const void*>(&current_module_dir), &info) && info.dli_fname) {
    return fs::path(info.dli_fname).parent_path();
  }
  char buf[4096]{};
  const ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
  if (n > 0) {
    buf[n] = '\0';
    return fs::path(buf).parent_path();
  }
#endif
  return {};
}

fs::path current_executable_dir() {
#ifdef __APPLE__
  uint32_t sz = 0;
  _NSGetExecutablePath(nullptr, &sz);
  if (sz > 0) {
    std::string buf(sz, '\0');
    if (_NSGetExecutablePath(buf.data(), &sz) == 0) {
      std::error_code ec;
      fs::path p = fs::weakly_canonical(fs::path(buf.c_str()), ec);
      return p.parent_path();
    }
  }
#elif defined(_WIN32)
  std::vector<wchar_t> buf(4096, L'\0');
  DWORD len = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
  if (len > 0 && len < buf.size()) {
    return fs::path(buf.data()).parent_path();
  }
#elif defined(__linux__)
  char buf[4096]{};
  const ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
  if (n > 0) {
    buf[n] = '\0';
    return fs::path(buf).parent_path();
  }
#endif
  return {};
}

std::string to_lower_copy(const std::string& s) {
  std::string out;
  out.reserve(s.size());
  for (char c : s) out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  return out;
}

std::string trim_copy(std::string s) {
  auto is_ws = [](unsigned char c) { return std::isspace(c) != 0; };
  while (!s.empty() && is_ws(static_cast<unsigned char>(s.front()))) s.erase(s.begin());
  while (!s.empty() && is_ws(static_cast<unsigned char>(s.back()))) s.pop_back();
  return s;
}

std::vector<fs::path> read_reaper_vst_dirs() {
  std::vector<fs::path> out;
  fs::path ini_path;
#ifdef _WIN32
  if (const char* appdata = std::getenv("APPDATA"); appdata && *appdata != '\0') {
    ini_path = fs::path(appdata) / "REAPER" / "reaper.ini";
  }
#elif defined(__APPLE__)
  if (const char* home = std::getenv("HOME"); home && *home != '\0') {
    ini_path = fs::path(home) / "Library" / "Application Support" / "REAPER" / "reaper.ini";
  }
#elif defined(__linux__)
  const char* xdg = std::getenv("XDG_CONFIG_HOME");
  const char* home = std::getenv("HOME");
  if (xdg && *xdg != '\0') {
    ini_path = fs::path(xdg) / "REAPER" / "reaper.ini";
  } else if (home && *home != '\0') {
    ini_path = fs::path(home) / ".config" / "REAPER" / "reaper.ini";
  }
#endif
  if (ini_path.empty()) return out;
  std::error_code ec;
  if (!fs::exists(ini_path, ec) || !fs::is_regular_file(ini_path, ec)) return out;

  std::ifstream ifs(ini_path);
  if (!ifs.is_open()) return out;

  bool in_reaper_section = false;
  std::string line;
  while (std::getline(ifs, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    const std::string trimmed = trim_copy(line);
    if (trimmed.empty() || trimmed[0] == '#' || trimmed[0] == ';') continue;
    if (trimmed.front() == '[' && trimmed.back() == ']') {
      in_reaper_section = (to_lower_copy(trimmed) == "[reaper]");
      continue;
    }
    if (!in_reaper_section) continue;
    const size_t eq = trimmed.find('=');
    if (eq == std::string::npos) continue;
    const std::string key = to_lower_copy(trim_copy(trimmed.substr(0, eq)));
    if (key != "vstpath64" && key != "vstpath") continue;
    const std::string val = trimmed.substr(eq + 1);
    size_t pos = 0;
    while (pos <= val.size()) {
      const size_t semi = val.find(';', pos);
      const std::string raw_dir =
          trim_copy(val.substr(pos, semi == std::string::npos ? std::string::npos : semi - pos));
      if (!raw_dir.empty()) {
        std::string cleaned = raw_dir;
        if (cleaned.size() >= 2 && cleaned.front() == '"' && cleaned.back() == '"') {
          cleaned = cleaned.substr(1, cleaned.size() - 2);
        }
        if (!cleaned.empty()) {
          fs::path p(cleaned);
          std::error_code dec;
          if (fs::exists(p, dec) && fs::is_directory(p, dec)) {
            out.push_back(std::move(p));
          }
        }
      }
      if (semi == std::string::npos) break;
      pos = semi + 1;
    }
  }
  return out;
}

}  // namespace

ExternalPluginCatalog::ExternalPluginCatalog() = default;

ExternalPluginCatalog::~ExternalPluginCatalog() {
  stop_requested_.store(true, std::memory_order_release);
  if (scan_thread_.joinable()) {
    scan_thread_.join();
  }
}

void ExternalPluginCatalog::set_cache_path_override(const fs::path& path) {
  std::lock_guard<std::mutex> lk(mutex_);
  cache_override_ = path;
}

void ExternalPluginCatalog::set_scanner_executable_override(const fs::path& path) {
  std::lock_guard<std::mutex> lk(mutex_);
  scanner_override_ = path;
}

fs::path ExternalPluginCatalog::cache_path() const {
  if (!cache_override_.empty()) return cache_override_;
#ifdef __APPLE__
  const char* home = std::getenv("HOME");
  fs::path base = home ? fs::path(home) : fs::current_path();
  const fs::path dst = base / "Library" / "Application Support" / "Reapertips" / "NamStage" /
                       "extfx_catalog.json";
  const fs::path legacy = base / "Library" / "Application Support" / "Reapertips" / "RT Amp" /
                          "extfx_catalog.json";
  assets::migrate_legacy_file_if_missing(dst, legacy);
  return dst;
#elif defined(_WIN32)
  const char* appdata = std::getenv("APPDATA");
  fs::path base = appdata ? fs::path(appdata) : fs::current_path();
  const fs::path dst = base / "Reapertips" / "NamStage" / "extfx_catalog.json";
  const fs::path legacy = base / "Reapertips" / "RT Amp" / "extfx_catalog.json";
  assets::migrate_legacy_file_if_missing(dst, legacy);
  return dst;
#elif defined(__linux__)
  const char* xdg = std::getenv("XDG_CONFIG_HOME");
  const char* home = std::getenv("HOME");
  fs::path base = (xdg && *xdg != '\0')
                      ? fs::path(xdg)
                      : (home ? (fs::path(home) / ".config") : fs::current_path());
  return base / "Reapertips" / "NamStage" / "extfx_catalog.json";
#else
  return fs::current_path() / "extfx_catalog.json";
#endif
}

fs::path ExternalPluginCatalog::resolve_scanner_executable() {
  const fs::path mod_dir = current_module_dir();
  const fs::path exe_dir = current_executable_dir();
  std::error_code ec;
  auto exists_file = [&](const fs::path& p) { return !p.empty() && fs::exists(p, ec); };
#ifdef __APPLE__
  const char* bin_name = "namstage_vst3_scanner";
  for (const fs::path* base : {&mod_dir, &exe_dir}) {
    if (base->empty()) continue;
    // 1) Inside bundle Contents/MacOS -> ../Helpers/namstage_vst3_scanner
    const fs::path helpers = base->parent_path() / "Helpers" / bin_name;
    if (exists_file(helpers)) return helpers;
    const fs::path sibling = *base / bin_name;
    if (exists_file(sibling)) return sibling;
    const fs::path in_artifacts = *base / "artifacts" / bin_name;
    if (exists_file(in_artifacts)) return in_artifacts;
  }
  const fs::path app_helper("/Applications/NamStage.app/Contents/Helpers/namstage_vst3_scanner");
  if (exists_file(app_helper)) return app_helper;
#elif defined(_WIN32)
  const char* bin_name = "namstage_vst3_scanner.exe";
  for (const fs::path* base : {&mod_dir, &exe_dir}) {
    if (base->empty()) continue;
    const fs::path sibling = *base / bin_name;
    if (exists_file(sibling)) return sibling;
    // Bundle layout: NamStage.vst3\Contents\x86_64-win -> ..\Helpers\namstage_vst3_scanner.exe
    const fs::path helpers = base->parent_path() / "Helpers" / bin_name;
    if (exists_file(helpers)) return helpers;
    const fs::path in_artifacts = *base / "artifacts" / bin_name;
    if (exists_file(in_artifacts)) return in_artifacts;
  }
  for (const char* env_var : {"ProgramW6432", "ProgramFiles"}) {
    if (const char* pf = std::getenv(env_var); pf && *pf != '\0') {
      const fs::path installed = fs::path(pf) / "NamStage" / bin_name;
      if (exists_file(installed)) return installed;
    }
  }
  const fs::path default_installed("C:/Program Files/NamStage/namstage_vst3_scanner.exe");
  if (exists_file(default_installed)) return default_installed;
#elif defined(__linux__)
  const char* bin_name = "namstage_vst3_scanner";
  for (const fs::path* base : {&mod_dir, &exe_dir}) {
    if (base->empty()) continue;
    const fs::path sibling = *base / bin_name;
    if (exists_file(sibling)) return sibling;
    const fs::path helpers = base->parent_path() / "Helpers" / bin_name;
    if (exists_file(helpers)) return helpers;
    const fs::path in_artifacts = *base / "artifacts" / bin_name;
    if (exists_file(in_artifacts)) return in_artifacts;
  }
  const fs::path sys_bin("/usr/local/lib/namstage/namstage_vst3_scanner");
  if (exists_file(sys_bin)) return sys_bin;
#endif
  return {};
}

std::vector<fs::path> ExternalPluginCatalog::default_vst3_search_dirs() {
  std::vector<fs::path> dirs;
#ifdef __APPLE__
  dirs.emplace_back("/Library/Audio/Plug-Ins/VST3");
  if (const char* home = std::getenv("HOME")) {
    dirs.push_back(fs::path(home) / "Library" / "Audio" / "Plug-Ins" / "VST3");
  }
#elif defined(_WIN32)
  if (const char* cp = std::getenv("CommonProgramFiles")) {
    dirs.push_back(fs::path(cp) / "VST3");
  } else {
    dirs.emplace_back("C:/Program Files/Common Files/VST3");
  }
  if (const char* cp64 = std::getenv("CommonProgramW6432")) {
    dirs.push_back(fs::path(cp64) / "VST3");
  }
  if (const char* local = std::getenv("LOCALAPPDATA")) {
    dirs.push_back(fs::path(local) / "Programs" / "Common" / "VST3");
  }
#elif defined(__linux__)
  if (const char* home = std::getenv("HOME")) {
    dirs.push_back(fs::path(home) / ".vst3");
  }
  dirs.emplace_back("/usr/local/lib/vst3");
  dirs.emplace_back("/usr/lib/vst3");
#endif

  // Also include any custom plugin paths configured in REAPER's reaper.ini (vstpath64 / vstpath).
  for (auto& rp : read_reaper_vst_dirs()) {
    dirs.push_back(std::move(rp));
  }

  // Deduplicate while preserving order.
  std::vector<fs::path> unique_dirs;
  std::vector<std::string> seen;
  for (auto& d : dirs) {
    std::string key = d.lexically_normal().string();
#ifdef _WIN32
    key = to_lower_copy(key);
#endif
    while (key.size() > 3 && (key.back() == '/' || key.back() == '\\')) key.pop_back();
    if (std::find(seen.begin(), seen.end(), key) == seen.end()) {
      seen.push_back(std::move(key));
      unique_dirs.push_back(std::move(d));
    }
  }
  return unique_dirs;
}

std::vector<fs::path> ExternalPluginCatalog::all_vst3_search_dirs() const {
  std::vector<fs::path> dirs = default_vst3_search_dirs();
  {
    std::lock_guard<std::mutex> lk(mutex_);
    for (const auto& cd : custom_dirs_) {
      if (!cd.empty()) dirs.emplace_back(cd);
    }
  }
  std::vector<fs::path> unique_dirs;
  std::vector<std::string> seen;
  for (auto& d : dirs) {
    std::string key = d.lexically_normal().string();
#ifdef _WIN32
    key = to_lower_copy(key);
#endif
    while (key.size() > 3 && (key.back() == '/' || key.back() == '\\')) key.pop_back();
    if (std::find(seen.begin(), seen.end(), key) == seen.end()) {
      seen.push_back(std::move(key));
      unique_dirs.push_back(std::move(d));
    }
  }
  return unique_dirs;
}

std::vector<fs::path> ExternalPluginCatalog::discover_vst3_bundles() const {
  std::vector<fs::path> bundles;
  for (const auto& root : all_vst3_search_dirs()) {
    std::error_code ec;
    if (!fs::exists(root, ec) || !fs::is_directory(root, ec)) continue;
    fs::recursive_directory_iterator it(
        root, fs::directory_options::skip_permission_denied, ec);
    fs::recursive_directory_iterator end;
    while (!ec && it != end) {
      std::error_code entry_ec;
      const fs::path p = it->path();
      if (has_vst3_extension_ci(p)) {
        const bool is_file = fs::is_regular_file(p, entry_ec);
        entry_ec.clear();
        const bool is_dir = fs::is_directory(p, entry_ec);
        entry_ec.clear();
        if (is_file) {
          bundles.push_back(p);
        } else if (is_dir) {
          // Only treat a .vst3 directory as a bundle if it actually contains Contents/.
          // Otherwise it is just a subfolder named *.vst3 and we keep recursing into it!
          const bool has_contents = fs::exists(p / "Contents", entry_ec);
          entry_ec.clear();
          if (has_contents) {
            bundles.push_back(p);
            it.disable_recursion_pending();
          }
        }
      }
      it.increment(ec);
      if (ec) {
        // Don't abort the entire scan tree on one unreadable subfolder/entry if recoverable.
        ec.clear();
        break;
      }
    }
  }
  std::sort(bundles.begin(), bundles.end());
  bundles.erase(std::unique(bundles.begin(), bundles.end()), bundles.end());
  return bundles;
}

bool ExternalPluginCatalog::run_scanner_subprocess(const fs::path& scanner_exe,
                                                   const fs::path& bundle_path,
                                                   std::vector<ExternalPluginEntry>& out_entries,
                                                   std::string& out_error) {
  out_entries.clear();
  out_error.clear();
  if (scanner_exe.empty() || !fs::exists(scanner_exe)) {
    out_error = "Scanner executable not found";
    return false;
  }

  std::string stdout_data;

#if defined(__APPLE__) || defined(__linux__)
  int pipefd[2]{-1, -1};
  if (pipe(pipefd) != 0) {
    out_error = "pipe() failed";
    return false;
  }
  const pid_t pid = fork();
  if (pid < 0) {
    close(pipefd[0]);
    close(pipefd[1]);
    out_error = "fork() failed";
    return false;
  }
  if (pid == 0) {
    close(pipefd[0]);
    dup2(pipefd[1], STDOUT_FILENO);
    const int devnull = open("/dev/null", O_WRONLY);
    if (devnull >= 0) {
      dup2(devnull, STDERR_FILENO);
      close(devnull);
    }
    close(pipefd[1]);
    std::string exe_s = scanner_exe.string();
    std::string path_s = bundle_path.string();
    char* const argv[] = {exe_s.data(), const_cast<char*>("--probe"), path_s.data(), nullptr};
    execv(exe_s.c_str(), argv);
    _exit(127);
  }

  close(pipefd[1]);
  fcntl(pipefd[0], F_SETFL, O_NONBLOCK);

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
  bool eof = false;
  bool timed_out = false;
  int status = 0;
  bool reaped = false;

  while (!eof || !reaped) {
    if (std::chrono::steady_clock::now() >= deadline) {
      timed_out = true;
      kill(pid, SIGKILL);
      waitpid(pid, &status, 0);
      reaped = true;
      break;
    }

    if (!eof) {
      struct pollfd pfd{};
      pfd.fd = pipefd[0];
      pfd.events = POLLIN;
      const int pr = poll(&pfd, 1, 40);
      if (pr > 0) {
        char buf[4096];
        const ssize_t n = read(pipefd[0], buf, sizeof(buf));
        if (n > 0) {
          stdout_data.append(buf, static_cast<size_t>(n));
        } else if (n == 0) {
          eof = true;
        }
      }
    }

    if (!reaped) {
      const pid_t wr = waitpid(pid, &status, WNOHANG);
      if (wr == pid) {
        reaped = true;
      } else if (eof) {
        struct pollfd dummy{};
        poll(&dummy, 0, 10);
      }
    }
  }
  close(pipefd[0]);

  if (timed_out) {
    out_error = "Scanner timeout (15s)";
    return false;
  }
  if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
    out_error = WIFSIGNALED(status) ? "Plugin crashed during scan" : "Scanner exited non-zero";
    return false;
  }

#elif defined(_WIN32)
  SECURITY_ATTRIBUTES sa{};
  sa.nLength = sizeof(sa);
  sa.bInheritHandle = TRUE;
  HANDLE read_pipe = nullptr;
  HANDLE write_pipe = nullptr;
  if (!CreatePipe(&read_pipe, &write_pipe, &sa, 0)) {
    out_error = "CreatePipe failed";
    return false;
  }
  SetHandleInformation(read_pipe, HANDLE_FLAG_INHERIT, 0);

  HANDLE nul_err = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_WRITE, &sa, OPEN_EXISTING,
                               FILE_ATTRIBUTE_NORMAL, nullptr);

  STARTUPINFOW si{};
  si.cb = sizeof(si);
  si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
  si.wShowWindow = SW_HIDE;
  si.hStdOutput = write_pipe;
  si.hStdError = (nul_err != INVALID_HANDLE_VALUE) ? nul_err : nullptr;

  PROCESS_INFORMATION pi{};
  std::wstring cmd = L"\"" + scanner_exe.wstring() + L"\" --probe \"" + bundle_path.wstring() + L"\"";
  std::vector<wchar_t> cmd_buf(cmd.begin(), cmd.end());
  cmd_buf.push_back(L'\0');

  if (!CreateProcessW(nullptr, cmd_buf.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW,
                      nullptr, nullptr, &si, &pi)) {
    if (nul_err != INVALID_HANDLE_VALUE) CloseHandle(nul_err);
    CloseHandle(read_pipe);
    CloseHandle(write_pipe);
    out_error = "CreateProcessW failed";
    return false;
  }
  if (nul_err != INVALID_HANDLE_VALUE) CloseHandle(nul_err);
  CloseHandle(write_pipe);

  const DWORD wait_res = WaitForSingleObject(pi.hProcess, 15000);
  if (wait_res == WAIT_TIMEOUT) {
    TerminateProcess(pi.hProcess, 1);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    CloseHandle(read_pipe);
    out_error = "Scanner timeout (15s)";
    return false;
  }

  char buf[4096];
  DWORD bytes_read = 0;
  while (ReadFile(read_pipe, buf, sizeof(buf), &bytes_read, nullptr) && bytes_read > 0) {
    stdout_data.append(buf, bytes_read);
  }
  DWORD exit_code = 1;
  GetExitCodeProcess(pi.hProcess, &exit_code);
  CloseHandle(pi.hProcess);
  CloseHandle(pi.hThread);
  CloseHandle(read_pipe);

  if (exit_code != 0) {
    out_error = "Scanner failed or plugin crashed";
    return false;
  }
#endif

  const auto j = nlohmann::json::parse(stdout_data, nullptr, false);
  if (!j.is_array()) {
    out_error = "Invalid scanner JSON";
    return false;
  }
  const int64_t mtime = file_mtime_epoch(bundle_path);
  for (const auto& item : j) {
    if (!item.is_object()) continue;
    ExternalPluginEntry e;
    e.format = format_from_string(item.value("format", "vst3"));
    e.name = item.value("name", "");
    e.vendor = item.value("vendor", "");
    e.uid = item.value("uid", "");
    e.path = item.value("path", bundle_path.string());
    e.sub_categories = item.value("sub_categories", "");
    e.version = item.value("version", "");
    e.mtime = mtime;
    if (!e.name.empty() && !e.uid.empty() && !is_self_plugin(e.name, e.uid, e.path)) {
      out_entries.push_back(std::move(e));
    }
  }
  return true;
}

void ExternalPluginCatalog::load_cache() {
  const fs::path p = cache_path();
  std::ifstream ifs(p);
  if (!ifs.is_open()) return;
  const auto j = nlohmann::json::parse(ifs, nullptr, false);
  if (!j.is_object()) return;

  std::vector<ExternalPluginEntry> loaded_entries;
  if (j.contains("entries") && j["entries"].is_array()) {
    for (const auto& item : j["entries"]) {
      if (!item.is_object()) continue;
      ExternalPluginEntry e;
      e.format = format_from_string(item.value("format", ""));
      e.name = item.value("name", "");
      e.vendor = item.value("vendor", "");
      e.uid = item.value("uid", "");
      e.path = item.value("path", "");
      e.sub_categories = item.value("sub_categories", "");
      e.version = item.value("version", "");
      e.mtime = item.value("mtime", int64_t{0});
      if (e.format != ExternalPluginFormat::kNone && !e.name.empty() &&
          !is_self_plugin(e.name, e.uid, e.path)) {
        loaded_entries.push_back(std::move(e));
      }
    }
  }

  std::vector<BlacklistRecord> loaded_bl;
  if (j.contains("blacklist") && j["blacklist"].is_array()) {
    for (const auto& item : j["blacklist"]) {
      if (!item.is_object()) continue;
      BlacklistRecord b;
      b.path = item.value("path", "");
      b.mtime = item.value("mtime", int64_t{0});
      b.reason = item.value("reason", "");
      if (!b.path.empty()) loaded_bl.push_back(std::move(b));
    }
  }

  std::vector<std::string> loaded_custom, loaded_favs, loaded_recents;
  if (j.contains("custom_dirs") && j["custom_dirs"].is_array()) {
    for (const auto& item : j["custom_dirs"]) {
      if (item.is_string() && !item.get<std::string>().empty()) {
        loaded_custom.push_back(item.get<std::string>());
      }
    }
  }
  if (j.contains("favorite_uids") && j["favorite_uids"].is_array()) {
    for (const auto& item : j["favorite_uids"]) {
      if (item.is_string() && !item.get<std::string>().empty()) {
        loaded_favs.push_back(item.get<std::string>());
      }
    }
  }
  if (j.contains("recent_uids") && j["recent_uids"].is_array()) {
    for (const auto& item : j["recent_uids"]) {
      if (item.is_string() && !item.get<std::string>().empty()) {
        loaded_recents.push_back(item.get<std::string>());
      }
    }
  }

  std::lock_guard<std::mutex> lk(mutex_);
  entries_ = std::move(loaded_entries);
  blacklist_ = std::move(loaded_bl);
  custom_dirs_ = std::move(loaded_custom);
  favorite_uids_ = std::move(loaded_favs);
  recent_uids_ = std::move(loaded_recents);
  entries_rev_.fetch_add(1, std::memory_order_release);
}

void ExternalPluginCatalog::save_cache() const {
  std::vector<ExternalPluginEntry> snap_entries;
  std::vector<BlacklistRecord> snap_bl;
  std::vector<std::string> snap_custom, snap_favs, snap_recents;
  {
    std::lock_guard<std::mutex> lk(mutex_);
    snap_entries = entries_;
    snap_bl = blacklist_;
    snap_custom = custom_dirs_;
    snap_favs = favorite_uids_;
    snap_recents = recent_uids_;
  }
  const fs::path p = cache_path();
  std::error_code ec;
  fs::create_directories(p.parent_path(), ec);

  nlohmann::json earr = nlohmann::json::array();
  for (const auto& e : snap_entries) {
    earr.push_back({
        {"format", format_to_string(e.format)},
        {"name", e.name},
        {"vendor", e.vendor},
        {"uid", e.uid},
        {"path", e.path},
        {"sub_categories", e.sub_categories},
        {"version", e.version},
        {"mtime", e.mtime},
    });
  }
  nlohmann::json barr = nlohmann::json::array();
  for (const auto& b : snap_bl) {
    barr.push_back({
        {"path", b.path},
        {"mtime", b.mtime},
        {"reason", b.reason},
    });
  }

  nlohmann::json root = {
      {"version", 1},
      {"entries", std::move(earr)},
      {"blacklist", std::move(barr)},
      {"custom_dirs", std::move(snap_custom)},
      {"favorite_uids", std::move(snap_favs)},
      {"recent_uids", std::move(snap_recents)},
  };
  std::ofstream ofs(p);
  if (ofs.is_open()) {
    ofs << root.dump(2);
  }
}

void ExternalPluginCatalog::start_async_rescan(bool force_full) {
  if (scanning_.exchange(true, std::memory_order_acq_rel)) return;
  if (scan_thread_.joinable()) scan_thread_.join();
  stop_requested_.store(false, std::memory_order_release);
  scan_progress_.store(0.0f, std::memory_order_release);
  scan_thread_ = std::thread([this, force_full]() {
    run_scan(force_full);
    scanning_.store(false, std::memory_order_release);
  });
}

void ExternalPluginCatalog::rescan_sync(bool force_full) {
  if (scanning_.exchange(true, std::memory_order_acq_rel)) return;
  stop_requested_.store(false, std::memory_order_release);
  scan_progress_.store(0.0f, std::memory_order_release);
  run_scan(force_full);
  scanning_.store(false, std::memory_order_release);
}

void ExternalPluginCatalog::run_scan(bool force_full) {
  std::vector<ExternalPluginEntry> prev_entries;
  std::vector<BlacklistRecord> prev_bl;
  fs::path scanner_exe;
  {
    std::lock_guard<std::mutex> lk(mutex_);
    prev_entries = entries_;
    prev_bl = blacklist_;
    scanner_exe = scanner_override_.empty() ? resolve_scanner_executable() : scanner_override_;
    scan_status_ = "Preparing plugin scan...";
  }

  auto sort_entries = [](std::vector<ExternalPluginEntry>& list) {
    std::sort(list.begin(), list.end(),
              [](const ExternalPluginEntry& a, const ExternalPluginEntry& b) {
                const std::string an = to_lower_copy(a.name);
                const std::string bn = to_lower_copy(b.name);
                if (an != bn) return an < bn;
                return static_cast<uint8_t>(a.format) < static_cast<uint8_t>(b.format);
              });
  };

  std::unordered_map<std::string, std::vector<ExternalPluginEntry>> cached_by_path;
  for (const auto& e : prev_entries) {
    if (e.format == ExternalPluginFormat::kVst3 && !e.path.empty()) {
      cached_by_path[e.path].push_back(e);
    }
  }
  std::unordered_map<std::string, BlacklistRecord> bl_by_path;
  for (const auto& b : prev_bl) {
    bl_by_path[b.path] = b;
  }

  std::vector<ExternalPluginEntry> next_entries;
  std::vector<BlacklistRecord> next_bl;

#ifdef __APPLE__
  // Enumerate macOS Audio Units first (fast in-process query) so AU plugins appear immediately.
  if (!stop_requested_.load(std::memory_order_acquire)) {
    {
      std::lock_guard<std::mutex> lk(mutex_);
      scan_status_ = "Scanning Audio Units...";
    }
    auto au_entries = enumerate_macos_audio_units();
    for (auto& e : au_entries) {
      if (!is_self_plugin(e.name, e.uid, e.path)) {
        next_entries.push_back(std::move(e));
      }
    }
    std::vector<ExternalPluginEntry> live_snap = next_entries;
    sort_entries(live_snap);
    {
      std::lock_guard<std::mutex> lk(mutex_);
      entries_ = std::move(live_snap);
      scan_status_ = "Scanning VST3 plugins...";
      entries_rev_.fetch_add(1, std::memory_order_release);
    }
    scan_progress_.store(0.05f, std::memory_order_release);
  }
#endif

  const auto bundles = discover_vst3_bundles();
  if (scanner_exe.empty() && !bundles.empty()) {
    std::lock_guard<std::mutex> lk(mutex_);
    if (!next_entries.empty()) {
      sort_entries(next_entries);
      entries_ = std::move(next_entries);
    }
    scan_status_ = "VST3 scanner helper not found. Reinstall NamStage.";
    entries_rev_.fetch_add(1, std::memory_order_release);
    scan_progress_.store(1.0f, std::memory_order_release);
    return;
  }
  const size_t total = std::max<size_t>(1, bundles.size());
  size_t newly_added_since_publish = 0;
  auto last_publish = std::chrono::steady_clock::now();

  for (size_t i = 0; i < bundles.size(); ++i) {
    if (stop_requested_.load(std::memory_order_acquire)) break;
    const fs::path& bpath = bundles[i];
    const std::string pstr = bpath.string();
    const int64_t mtime = file_mtime_epoch(bpath);

    const float frac = static_cast<float>(i) / static_cast<float>(total);
    scan_progress_.store(0.05f + frac * 0.93f, std::memory_order_release);
    {
      std::lock_guard<std::mutex> lk(mutex_);
      scan_status_ = "Scanning VST3 (" + std::to_string(i + 1) + " / " +
                     std::to_string(bundles.size()) + ") \xC2\xB7 " + bpath.stem().string();
    }

    bool added_now = false;
    if (!force_full) {
      auto bl_it = bl_by_path.find(pstr);
      if (bl_it != bl_by_path.end() && bl_it->second.mtime == mtime) {
        next_bl.push_back(bl_it->second);
        continue;
      }
      auto ce_it = cached_by_path.find(pstr);
      if (ce_it != cached_by_path.end() && !ce_it->second.empty() &&
          ce_it->second.front().mtime == mtime) {
        for (const auto& e : ce_it->second) next_entries.push_back(e);
        added_now = true;
      }
    }

    if (!added_now) {
      std::vector<ExternalPluginEntry> probed;
      std::string err;
      if (run_scanner_subprocess(scanner_exe, bpath, probed, err)) {
        for (auto& e : probed) {
          next_entries.push_back(std::move(e));
          added_now = true;
        }
      } else if (!scanner_exe.empty()) {
        next_bl.push_back({pstr, mtime, err});
      }
    }

    if (added_now) {
      ++newly_added_since_publish;
    }
    const auto now = std::chrono::steady_clock::now();
    if (added_now &&
        (newly_added_since_publish >= 4 ||
         std::chrono::duration_cast<std::chrono::milliseconds>(now - last_publish).count() >= 250)) {
      std::vector<ExternalPluginEntry> live_snap = next_entries;
      sort_entries(live_snap);
      {
        std::lock_guard<std::mutex> lk(mutex_);
        entries_ = std::move(live_snap);
        entries_rev_.fetch_add(1, std::memory_order_release);
      }
      newly_added_since_publish = 0;
      last_publish = now;
    }
  }

  sort_entries(next_entries);

  {
    std::lock_guard<std::mutex> lk(mutex_);
    entries_ = std::move(next_entries);
    blacklist_ = std::move(next_bl);
    scan_status_ = "Ready";
    entries_rev_.fetch_add(1, std::memory_order_release);
  }
  scan_progress_.store(1.0f, std::memory_order_release);
  save_cache();
}

std::vector<ExternalPluginEntry> ExternalPluginCatalog::probe_single_vst3(
    const fs::path& vst3_path) {
  fs::path scanner_exe;
  {
    std::lock_guard<std::mutex> lk(mutex_);
    scanner_exe = scanner_override_.empty() ? resolve_scanner_executable() : scanner_override_;
  }
  std::vector<ExternalPluginEntry> probed;
  std::string err;
  if (!run_scanner_subprocess(scanner_exe, vst3_path, probed, err)) {
    return {};
  }
  if (!probed.empty()) {
    std::lock_guard<std::mutex> lk(mutex_);
    for (const auto& ne : probed) {
      bool replaced = false;
      for (auto& existing : entries_) {
        if (existing.format == ne.format && existing.uid == ne.uid && existing.path == ne.path) {
          existing = ne;
          replaced = true;
          break;
        }
      }
      if (!replaced) entries_.push_back(ne);
    }
    entries_rev_.fetch_add(1, std::memory_order_release);
  }
  save_cache();
  return probed;
}

std::vector<ExternalPluginEntry> ExternalPluginCatalog::entries() const {
  std::lock_guard<std::mutex> lk(mutex_);
  return entries_;
}

bool ExternalPluginCatalog::find_by_uid_or_path(
    const std::string& uid, const std::string& path, ExternalPluginFormat fmt,
    ExternalPluginEntry& out) const {
  std::lock_guard<std::mutex> lk(mutex_);
  for (const auto& e : entries_) {
    if (fmt != ExternalPluginFormat::kNone && e.format != fmt) continue;
    if (!uid.empty() && e.uid == uid) {
      out = e;
      return true;
    }
  }
  for (const auto& e : entries_) {
    if (fmt != ExternalPluginFormat::kNone && e.format != fmt) continue;
    if (!path.empty() && e.path == path) {
      out = e;
      return true;
    }
  }
  return false;
}

bool ExternalPluginCatalog::find_smart_fallback(
    const std::string& uid, const std::string& path,
    const std::string& name, const std::string& vendor,
    ExternalPluginFormat fmt, ExternalPluginEntry& out) const {
  if (find_by_uid_or_path(uid, path, fmt, out)) return true;
  if (name.empty()) return false;
  std::lock_guard<std::mutex> lk(mutex_);
  const std::string ln = to_lower_copy(name);
  const std::string lv = to_lower_copy(vendor);
  if (!lv.empty()) {
    for (const auto& e : entries_) {
      if (fmt != ExternalPluginFormat::kNone && e.format != fmt) continue;
      if (to_lower_copy(e.name) == ln && to_lower_copy(e.vendor) == lv) {
        out = e;
        return true;
      }
    }
  }
  for (const auto& e : entries_) {
    if (fmt != ExternalPluginFormat::kNone && e.format != fmt) continue;
    if (to_lower_copy(e.name) == ln) {
      out = e;
      return true;
    }
  }
  return false;
}

std::vector<std::string> ExternalPluginCatalog::blacklisted_paths() const {
  std::lock_guard<std::mutex> lk(mutex_);
  std::vector<std::string> out;
  out.reserve(blacklist_.size());
  for (const auto& b : blacklist_) out.push_back(b.path);
  return out;
}

size_t ExternalPluginCatalog::skipped_count() const {
  std::lock_guard<std::mutex> lk(mutex_);
  return blacklist_.size();
}

std::vector<std::string> ExternalPluginCatalog::custom_vst3_dirs() const {
  std::lock_guard<std::mutex> lk(mutex_);
  return custom_dirs_;
}

void ExternalPluginCatalog::add_custom_vst3_dir(const fs::path& dir) {
  const std::string s = dir.lexically_normal().string();
  if (s.empty()) return;
  {
    std::lock_guard<std::mutex> lk(mutex_);
    if (std::find(custom_dirs_.begin(), custom_dirs_.end(), s) == custom_dirs_.end()) {
      custom_dirs_.push_back(s);
    }
  }
  save_cache();
}

void ExternalPluginCatalog::remove_custom_vst3_dir(const fs::path& dir) {
  const std::string s = dir.lexically_normal().string();
  {
    std::lock_guard<std::mutex> lk(mutex_);
    custom_dirs_.erase(std::remove(custom_dirs_.begin(), custom_dirs_.end(), s), custom_dirs_.end());
  }
  save_cache();
}

std::vector<std::string> ExternalPluginCatalog::favorite_uids() const {
  std::lock_guard<std::mutex> lk(mutex_);
  return favorite_uids_;
}

void ExternalPluginCatalog::toggle_favorite_uid(const std::string& uid) {
  if (uid.empty()) return;
  {
    std::lock_guard<std::mutex> lk(mutex_);
    auto it = std::find(favorite_uids_.begin(), favorite_uids_.end(), uid);
    if (it != favorite_uids_.end()) {
      favorite_uids_.erase(it);
    } else {
      favorite_uids_.push_back(uid);
    }
    entries_rev_.fetch_add(1, std::memory_order_release);
  }
  save_cache();
}

std::vector<std::string> ExternalPluginCatalog::recent_uids() const {
  std::lock_guard<std::mutex> lk(mutex_);
  return recent_uids_;
}

void ExternalPluginCatalog::record_recent_uid(const std::string& uid) {
  if (uid.empty()) return;
  {
    std::lock_guard<std::mutex> lk(mutex_);
    recent_uids_.erase(std::remove(recent_uids_.begin(), recent_uids_.end(), uid),
                       recent_uids_.end());
    recent_uids_.insert(recent_uids_.begin(), uid);
    if (recent_uids_.size() > 6u) recent_uids_.resize(6u);
    entries_rev_.fetch_add(1, std::memory_order_release);
  }
  save_cache();
}

std::string ExternalPluginCatalog::scan_status_label() const {
  std::lock_guard<std::mutex> lk(mutex_);
  return scan_status_;
}

}  // namespace rt_amp::extfx
