#pragma once

#include <filesystem>
#include <mutex>
#include <string>
#include <unordered_set>
#include <vector>

#ifndef _WIN32
#include <sys/stat.h>
#endif

namespace rt_amp::assets {

// Non-destructive one-time copy migration from legacy pre-release directories
// ("TipRig" / "RT Amp") into the unified "NamStage" user data/presets directory.
// Runs only when the destination directory does not yet exist, so later user
// deletions inside NamStage are never resurrected.
inline void migrate_legacy_dir_if_new(const std::filesystem::path& new_dir,
                                      const std::vector<std::filesystem::path>& legacy_dirs) {
  if (new_dir.empty() || legacy_dirs.empty()) return;

  static std::mutex g_mu;
  static std::unordered_set<std::string> g_checked;
  const std::string key = new_dir.string();
  std::lock_guard<std::mutex> lk(g_mu);
  if (g_checked.count(key) > 0) return;
  g_checked.insert(key);

  std::error_code ec;
  if (std::filesystem::exists(new_dir, ec)) return;

  bool any_legacy = false;
  for (const auto& src : legacy_dirs) {
    if (!src.empty() && std::filesystem::exists(src, ec) &&
        std::filesystem::is_directory(src, ec)) {
      any_legacy = true;
      break;
    }
  }
  if (!any_legacy) return;

  std::filesystem::create_directories(new_dir, ec);
  if (ec) return;

  for (const auto& src : legacy_dirs) {
    ec.clear();
    if (src.empty() || !std::filesystem::exists(src, ec) ||
        !std::filesystem::is_directory(src, ec)) {
      continue;
    }
    for (auto it = std::filesystem::directory_iterator(
             src, std::filesystem::directory_options::skip_permission_denied, ec);
         !ec && it != std::filesystem::directory_iterator(); it.increment(ec)) {
      const auto name = it->path().filename().string();
      if (name == ".DS_Store" || name == "simulate_update.json") continue;
      const auto dst = new_dir / it->path().filename();
      std::error_code cp_ec;
      if (it->is_directory(cp_ec)) {
        std::filesystem::copy(it->path(), dst,
                              std::filesystem::copy_options::recursive |
                                  std::filesystem::copy_options::skip_existing,
                              cp_ec);
      } else if (it->is_regular_file(cp_ec)) {
        std::filesystem::copy_file(it->path(), dst,
                                   std::filesystem::copy_options::skip_existing, cp_ec);
#ifndef _WIN32
        if (!cp_ec && name == "tone3000_session.json") {
          ::chmod(dst.c_str(), S_IRUSR | S_IWUSR);
        }
#endif
      }
    }
  }
}

inline void migrate_legacy_file_if_missing(const std::filesystem::path& new_file,
                                           const std::filesystem::path& legacy_file) {
  if (new_file.empty() || legacy_file.empty()) return;
  std::error_code ec;
  if (std::filesystem::exists(new_file, ec)) return;
  if (!std::filesystem::exists(legacy_file, ec) || !std::filesystem::is_regular_file(legacy_file, ec)) {
    return;
  }
  std::filesystem::create_directories(new_file.parent_path(), ec);
  std::filesystem::copy_file(legacy_file, new_file, std::filesystem::copy_options::skip_existing, ec);
}

}  // namespace rt_amp::assets
