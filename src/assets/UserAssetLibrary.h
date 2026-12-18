#pragma once

#include <filesystem>
#include <string>
#include <vector>

namespace rt_amp::assets {

struct UserAssetEntry {
  std::string display_name;
  std::string full_path;
  std::string folder_tag;  // "NAMs", "IRs", or "TONE3000"
  bool is_tone3000 = false;
  bool includes_cab = false;
  bool is_cab_nam = false;
};

// Detects whether a .nam file captures an amp+cab ("Full Rig") using:
// 1) .t3kmeta sidecar ("gear"/"gear_type"), 2) .nam metadata "gear_type", 3) filename fallback.
bool detect_nam_includes_cab(const std::filesystem::path& nam_path);

// Detects whether a .nam file is specifically a standalone cabinet capture ("cab"/"cabinet")
// via .t3kmeta sidecar or embedded .nam metadata.gear_type.
bool detect_nam_is_cab(const std::filesystem::path& nam_path);

class UserAssetLibrary {
 public:
  UserAssetLibrary();

  void set_root_dir_override(const std::filesystem::path& dir);
  const std::filesystem::path& root_dir() const noexcept { return root_dir_; }
  std::filesystem::path nams_dir() const { return root_dir_ / "NAMs"; }
  std::filesystem::path irs_dir() const { return root_dir_ / "IRs"; }
  std::filesystem::path tone3000_dir() const { return root_dir_ / "TONE3000"; }

  void rescan();

  // Copies an external .nam/.json/.wav file into NAMs/ or IRs/ (if not already inside the
  // library), avoids duplicate copies of identical files, rescans, and returns the stored path.
  std::string import_user_file(const std::filesystem::path& source_path, bool is_ir);

  // Imports multiple files and/or directories recursively in one batch and rescans once.
  std::vector<std::string> import_user_files(const std::vector<std::filesystem::path>& sources,
                                             int& out_nams_imported,
                                             int& out_irs_imported);

  bool is_user_asset_path(const std::filesystem::path& p) const;
  bool rename_user_asset(const std::string& old_path, const std::string& new_stem,
                         std::string& out_new_path, std::string& out_error);
  bool cleanup_trashed_asset(const std::string& path);

  const std::vector<UserAssetEntry>& user_nams() const noexcept { return user_nams_; }
  const std::vector<UserAssetEntry>& user_irs() const noexcept { return user_irs_; }
  uint64_t revision() const noexcept { return revision_; }

  bool is_favorite(const std::string& key) const;
  bool toggle_favorite(const std::string& key);
  const std::vector<std::string>& favorites() const noexcept { return asset_favorites_; }

  static std::filesystem::path default_assets_root();

 private:
  std::string import_user_file_no_rescan(const std::filesystem::path& source_path, bool is_ir);
  void ensure_directories();
  void load_favorites();
  void save_favorites() const;

  std::filesystem::path root_dir_;
  std::vector<UserAssetEntry> user_nams_;
  std::vector<UserAssetEntry> user_irs_;
  std::vector<std::string> asset_favorites_;
  uint64_t revision_ = 1;
};

}  // namespace rt_amp::assets
