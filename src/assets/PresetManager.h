#pragma once

#include <filesystem>
#include <set>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace rt_amp::assets {

struct PresetEntry {
  std::string id;
  std::string name;
  std::string folder;
  std::string tag;
  std::string subtitle;
  std::string community_rig_id;
  bool is_factory = false;
  bool is_favorite = false;
  int factory_index = -1;
  std::filesystem::path file_path;
};

class PresetManager {
 public:
  PresetManager();

  void set_root_dir_override(const std::filesystem::path& dir);
  const std::filesystem::path& root_dir() const { return root_dir_; }

  void rescan();

  const std::vector<std::string>& folders() const { return folders_; }
  std::vector<std::string> user_folders() const;
  const std::vector<PresetEntry>& entries() const { return entries_; }

  const PresetEntry* find_by_id(const std::string& id) const;
  const PresetEntry* find_by_name_and_folder(const std::string& name, const std::string& folder) const;
  const PresetEntry* find_by_community_rig_id(const std::string& rig_id) const;
  const PresetEntry* find_identical_user_preset(const nlohmann::json& state_json,
                                                const std::string& community_rig_id = {}) const;
  std::vector<std::string> saved_community_rig_ids() const;

  bool is_favorite(const std::string& id) const;
  bool toggle_favorite(const std::string& id);

  bool create_folder(const std::string& folder_name);
  bool rename_folder(const std::string& old_name, const std::string& new_name,
                     std::string& out_clean_new_name, std::string& out_error);
  bool delete_folder(const std::string& folder_name, std::string& out_error);
  void cleanup_deleted_folder(const std::string& folder_name);
  bool is_custom_user_folder(const std::string& folder_name) const;

  bool preset_exists_at(const std::string& folder, const std::string& name) const;
  std::string unique_preset_name(const std::string& folder, const std::string& base_name) const;
  bool save_user_preset(const std::string& folder, const std::string& name,
                        const std::string& color_tag, const nlohmann::json& state_json,
                        std::string& out_id, std::string& out_error,
                        bool allow_overwrite = false);

  bool overwrite_user_preset(const std::string& id, const nlohmann::json& state_json,
                             std::string& out_error);

  bool rename_user_preset(const std::string& id, const std::string& new_name,
                          std::string& out_new_id, std::string& out_error);

  bool save_or_override_preset(const std::string& id, const nlohmann::json& state_json,
                               std::string& out_new_id, std::string& out_error);

  bool rename_any_preset(const std::string& id, const std::string& new_name,
                         const nlohmann::json* factory_state_json,
                         std::string& out_new_id, std::string& out_error);

  bool move_preset_to_category(const std::string& id, const std::string& target_category,
                               const nlohmann::json* factory_state_json,
                               std::string& out_new_id, std::string& out_error);

  bool set_user_preset_tag(const std::string& id, const std::string& new_tag,
                           std::string& out_error);

  void restore_factory_defaults();

  bool duplicate_preset(const std::string& source_id, const nlohmann::json& current_state_json,
                        std::string& out_new_id, std::string& out_error);

  bool delete_user_preset(const std::string& id, std::string& out_error);

  bool load_user_preset_json(const std::string& id, nlohmann::json& out_json,
                             std::string& out_error) const;

  static std::string sanitize_filename(const std::string& raw);
  static std::filesystem::path default_presets_root();

 private:
  void ensure_directories();
  void load_favorites();
  void save_favorites() const;
  void load_hidden_presets();
  void save_hidden_presets() const;
  std::string make_user_id(const std::string& folder, const std::string& filename_stem) const;

  std::filesystem::path root_dir_;
  std::set<std::string> favorites_;
  std::set<std::string> hidden_presets_;
  std::vector<std::string> folders_;
  std::vector<PresetEntry> entries_;
};

}  // namespace rt_amp::assets
