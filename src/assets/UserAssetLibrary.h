#pragma once

#include <filesystem>
#include <string>
#include <utility>
#include <vector>

namespace rt_amp::assets {

struct UserAssetEntry {
  std::string display_name;
  std::string full_path;
  std::string folder_tag;   // "NAMs", "IRs", "TONE3000", or linked folder name
  bool is_tone3000 = false;
  bool includes_cab = false;
  bool is_cab_nam = false;
  std::string rel_folder;   // relative folder path ("", "York Audio/MES 412", "Impulse Responses/GGD...")
  std::string linked_root;  // canonical root path if from a linked external folder
  std::string gear_tag;     // normalized gear tag ("cab", "ir", "space", "amp", "amp-cab", "pedal", etc.)
  bool is_linked = false;
  bool is_space_ir = false;
};

struct UserFolderEntry {
  std::string rel_path;     // display path in tree, e.g. "York Audio/MES 412" or "Impulse Responses"
  std::string full_path;    // absolute path on disk
  bool is_linked = false;   // true if an external linked root (or inside one)
  bool is_linked_root = false;
  bool offline = false;     // true if linked folder is currently unreachable on disk
};

// Detects whether a .nam file captures an amp+cab ("Full Rig") using:
// 1) .t3kmeta sidecar ("gear"/"gear_type"), 2) .nam metadata "gear_type", 3) filename fallback.
bool detect_nam_includes_cab(const std::filesystem::path& nam_path);

// Detects whether a .nam file is specifically a standalone cabinet capture ("cab"/"cabinet")
// via .t3kmeta sidecar or embedded .nam metadata.gear_type.
bool detect_nam_is_cab(const std::filesystem::path& nam_path);

// Extracts normalized lowercase gear tag from .t3kmeta sidecar (works for .wav and .nam)
// or embedded .nam metadata.gear_type.
std::string detect_asset_gear_tag(const std::filesystem::path& asset_path);

class UserAssetLibrary {
 public:
  UserAssetLibrary();

  void set_root_dir_override(const std::filesystem::path& dir);
  const std::filesystem::path& root_dir() const noexcept { return root_dir_; }
  std::filesystem::path nams_dir() const { return root_dir_ / "NAMs"; }
  std::filesystem::path irs_dir() const { return root_dir_ / "IRs"; }
  std::filesystem::path tone3000_dir() const { return root_dir_ / "TONE3000"; }
  std::filesystem::path tone3000_cache_dir() const { return root_dir_ / "TONE3000" / "_cache"; }

  void rescan();

  // Copies an external .nam/.json/.wav file into NAMs/ or IRs/ (if not already inside the
  // library), avoids duplicate copies of identical files, rescans, and returns the stored path.
  std::string import_user_file(const std::filesystem::path& source_path, bool is_ir);

  // Imports multiple files and/or directories recursively in one batch (preserving subfolder
  // hierarchy for directories) and rescans once.
  std::vector<std::string> import_user_files(const std::vector<std::filesystem::path>& sources,
                                             int& out_nams_imported,
                                             int& out_irs_imported);

  bool is_user_asset_path(const std::filesystem::path& p) const;
  bool is_t3k_cache_path(const std::filesystem::path& p) const;
  bool is_linked_asset_path(const std::filesystem::path& p) const;
  bool rename_user_asset(const std::string& old_path, const std::string& new_stem,
                         std::string& out_new_path, std::string& out_error);
  bool cleanup_trashed_asset(const std::string& path);
  int cleanup_trashed_assets_batch(const std::vector<std::string>& paths);

  // TONE3000 audition cache management
  std::string promote_t3k_cache_file(const std::string& path);
  int prune_t3k_cache(size_t max_files, const std::vector<std::string>& protected_paths);
  int clean_unstarred_t3k_to_cache(const std::vector<std::string>& protected_paths);
  int unstarred_t3k_count(const std::vector<std::string>& protected_paths) const;

  // Linked external folders (non-copying, live-scanned)
  bool add_linked_folder(const std::filesystem::path& dir, bool is_ir);
  bool remove_linked_folder(const std::filesystem::path& dir, bool is_ir);
  const std::vector<std::string>& linked_ir_folders() const noexcept { return linked_ir_folders_; }
  const std::vector<std::string>& linked_nam_folders() const noexcept { return linked_nam_folders_; }

  // Folder management inside IRs/ and NAMs/
  bool create_folder(const std::filesystem::path& parent_dir, const std::string& folder_name,
                     bool is_ir, std::string& out_created_path, std::string& out_error);
  bool rename_folder(const std::filesystem::path& folder_path, const std::string& new_name,
                     std::string& out_new_path, std::string& out_error);
  int move_assets_to_folder(const std::vector<std::string>& asset_paths,
                            const std::filesystem::path& target_dir,
                            std::vector<std::pair<std::string, std::string>>& out_moved_pairs);

  const std::vector<UserAssetEntry>& user_nams() const noexcept { return user_nams_; }
  const std::vector<UserAssetEntry>& user_irs() const noexcept { return user_irs_; }
  const std::vector<UserFolderEntry>& user_ir_folders() const noexcept { return user_ir_folders_; }
  const std::vector<UserFolderEntry>& user_nam_folders() const noexcept { return user_nam_folders_; }
  uint64_t revision() const noexcept { return revision_; }

  bool is_favorite(const std::string& key) const;
  bool toggle_favorite(const std::string& key);
  const std::vector<std::string>& favorites() const noexcept { return asset_favorites_; }

  static std::filesystem::path default_assets_root();

 private:
  std::string import_user_file_no_rescan(const std::filesystem::path& source_path,
                                         bool is_ir,
                                         const std::filesystem::path& rel_subdir = {});
  void ensure_directories();
  void load_favorites();
  void save_favorites() const;
  void load_linked_folders();
  void save_linked_folders() const;

  std::filesystem::path root_dir_;
  std::vector<UserAssetEntry> user_nams_;
  std::vector<UserAssetEntry> user_irs_;
  std::vector<UserFolderEntry> user_ir_folders_;
  std::vector<UserFolderEntry> user_nam_folders_;
  std::vector<std::string> linked_ir_folders_;
  std::vector<std::string> linked_nam_folders_;
  std::vector<std::string> asset_favorites_;
  uint64_t revision_ = 1;
};

}  // namespace rt_amp::assets
