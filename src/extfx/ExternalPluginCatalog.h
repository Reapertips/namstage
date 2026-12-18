#pragma once

#include "extfx/ExternalPluginTypes.h"

#include <atomic>
#include <filesystem>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace rt_amp::extfx {

class ExternalPluginCatalog {
 public:
  ExternalPluginCatalog();
  ~ExternalPluginCatalog();

  ExternalPluginCatalog(const ExternalPluginCatalog&) = delete;
  ExternalPluginCatalog& operator=(const ExternalPluginCatalog&) = delete;

  void set_cache_path_override(const std::filesystem::path& path);
  std::filesystem::path cache_path() const;

  void set_scanner_executable_override(const std::filesystem::path& path);
  static std::filesystem::path resolve_scanner_executable();

  void load_cache();
  void save_cache() const;

  // Starts an async scan (VST3 out-of-process + AU on macOS) if not already scanning.
  void start_async_rescan(bool force_full = false);
  // Synchronous scan (used by tests / CLI verification).
  void rescan_sync(bool force_full = false);

  // Synchronous single-bundle probe (e.g. Browse VST3...)
  std::vector<ExternalPluginEntry> probe_single_vst3(const std::filesystem::path& vst3_path);

  std::vector<ExternalPluginEntry> entries() const;
  uint64_t revision() const noexcept { return entries_rev_.load(std::memory_order_acquire); }
  bool find_by_uid_or_path(const std::string& uid,
                           const std::string& path,
                           ExternalPluginFormat fmt,
                           ExternalPluginEntry& out) const;
  std::vector<std::string> blacklisted_paths() const;

  bool is_scanning() const noexcept { return scanning_.load(std::memory_order_acquire); }
  float scan_progress() const noexcept { return scan_progress_.load(std::memory_order_acquire); }
  std::string scan_status_label() const;

  static std::vector<std::filesystem::path> default_vst3_search_dirs();

 private:
  struct BlacklistRecord {
    std::string path;
    int64_t mtime = 0;
    std::string reason;
  };

  void run_scan(bool force_full);
  static std::vector<std::filesystem::path> discover_vst3_bundles();
  static bool run_scanner_subprocess(const std::filesystem::path& scanner_exe,
                                     const std::filesystem::path& bundle_path,
                                     std::vector<ExternalPluginEntry>& out_entries,
                                     std::string& out_error);

  mutable std::mutex mutex_;
  std::filesystem::path cache_override_;
  std::filesystem::path scanner_override_;
  std::vector<ExternalPluginEntry> entries_;
  std::vector<BlacklistRecord> blacklist_;
  std::string scan_status_;

  std::atomic<bool> scanning_{false};
  std::atomic<bool> stop_requested_{false};
  std::atomic<float> scan_progress_{0.0f};
  std::atomic<uint64_t> entries_rev_{1};
  std::thread scan_thread_;
};

#ifdef __APPLE__
// Implemented in AuCatalog_mac.mm (Wave 3)
std::vector<ExternalPluginEntry> enumerate_macos_audio_units();
#endif

}  // namespace rt_amp::extfx
