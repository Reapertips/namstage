#include "assets/PresetManager.h"
#include "assets/UserDataMigration.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <sstream>

#include "assets/FactoryAssets.h"
#include "assets/FactoryPresets.h"

namespace rt_amp::assets {

namespace {

const char* kFactoryFolderNames[5] = {
    "Distortion",
    "Crunch",
    "Lead",
    "Clean",
    "Special",
};

const char* kFactoryFolderTags[5] = {
    "high",
    "amber",
    "lead",
    "emerald",
    "special",
};

std::string default_tag_for_folder(const std::string& folder) {
  for (size_t i = 0; i < 5; ++i) {
    if (folder == kFactoryFolderNames[i]) {
      return kFactoryFolderTags[i];
    }
  }
  return "amber";
}

bool is_reserved_view_folder(const std::string& name) {
  return name == "All" || name == "Favorites" || name == ".Trash";
}

bool is_factory_folder(const std::string& name) {
  for (const char* f : kFactoryFolderNames) {
    if (name == f) {
      return true;
    }
  }
  return false;
}

std::string trim_copy(const std::string& s) {
  size_t b = 0;
  while (b < s.size() && std::isspace(static_cast<unsigned char>(s[b]))) {
    ++b;
  }
  size_t e = s.size();
  while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) {
    --e;
  }
  return s.substr(b, e - b);
}

std::string format_amp_subtitle(const MasterPreset& p) {
  const int amp_idx = find_factory_amp_by_id(p.amp_id);
  const std::string amp_name = (amp_idx >= 0) ? factory_amp(static_cast<size_t>(amp_idx)).short_name : p.amp_id;
  std::string sub = amp_name;
  if (p.comp_enable) {
    sub += " + Comp";
  } else if (p.drive_enable) {
    sub += " + Drive";
  }
  if (p.delay_enable && p.reverb_enable) {
    sub += " + FX";
  }
  return sub;
}

}  // namespace

std::filesystem::path PresetManager::default_presets_root() {
  if (const char* env_dir = std::getenv("RT_AMP_PRESETS_DIR")) {
    if (*env_dir != '\0') {
      return std::filesystem::path(env_dir);
    }
  }
#if defined(_WIN32)
  if (const char* appdata = std::getenv("APPDATA")) {
    if (*appdata != '\0') {
      const auto base = std::filesystem::path(appdata) / "Reapertips";
      const auto dst = base / "NamStage" / "Presets";
      migrate_legacy_dir_if_new(dst, {base / "RT Amp" / "Presets"});
      return dst;
    }
  }
  if (const char* profile = std::getenv("USERPROFILE")) {
    if (*profile != '\0') {
      const auto base = std::filesystem::path(profile) / "Documents" / "Reapertips";
      const auto dst = base / "NamStage" / "Presets";
      migrate_legacy_dir_if_new(dst, {base / "RT Amp" / "Presets"});
      return dst;
    }
  }
  return std::filesystem::path("NamStage Presets");
#elif defined(__APPLE__)
  if (const char* home = std::getenv("HOME")) {
    if (*home != '\0') {
      const auto base = std::filesystem::path(home) / "Library" / "Audio" / "Presets" / "Reapertips";
      const auto dst = base / "NamStage";
      migrate_legacy_dir_if_new(dst, {base / "RT Amp"});
      return dst;
    }
  }
  return std::filesystem::path("NamStage Presets");
#else
  if (const char* xdg = std::getenv("XDG_DATA_HOME")) {
    if (*xdg != '\0') {
      const auto base = std::filesystem::path(xdg) / "Reapertips";
      const auto dst = base / "NamStage" / "Presets";
      migrate_legacy_dir_if_new(dst, {base / "RT Amp" / "Presets"});
      return dst;
    }
  }
  if (const char* home = std::getenv("HOME")) {
    if (*home != '\0') {
      const auto base = std::filesystem::path(home) / ".local" / "share" / "Reapertips";
      const auto dst = base / "NamStage" / "Presets";
      migrate_legacy_dir_if_new(dst, {base / "RT Amp" / "Presets"});
      return dst;
    }
  }
  return std::filesystem::path("NamStage Presets");
#endif
}

std::string PresetManager::sanitize_filename(const std::string& raw) {
  std::string trimmed = trim_copy(raw);
  std::string out;
  out.reserve(trimmed.size());
  for (char ch : trimmed) {
    if (ch == '/' || ch == '\\' || ch == ':' || ch == '*' || ch == '?' || ch == '"' || ch == '<' ||
        ch == '>' || ch == '|' || static_cast<unsigned char>(ch) < 0x20u) {
      out.push_back('_');
    } else {
      out.push_back(ch);
    }
  }
  while (!out.empty() && (out.back() == '.' || out.back() == ' ')) {
    out.pop_back();
  }
  if (out.empty()) {
    return "Untitled";
  }
  return out;
}

PresetManager::PresetManager() : root_dir_(default_presets_root()) {
  rescan();
}

void PresetManager::set_root_dir_override(const std::filesystem::path& dir) {
  if (!dir.empty()) {
    root_dir_ = dir;
    rescan();
  }
}

void PresetManager::ensure_directories() {
  std::error_code ec;
  std::filesystem::create_directories(root_dir_, ec);
  std::filesystem::create_directories(root_dir_ / "User", ec);
}

void PresetManager::load_favorites() {
  favorites_.clear();
  std::error_code ec;
  const auto fav_path = root_dir_ / "favorites.json";
  if (!std::filesystem::exists(fav_path, ec)) {
    return;
  }
  std::ifstream in(fav_path);
  if (!in.is_open()) {
    return;
  }
  try {
    nlohmann::json j;
    in >> j;
    if (j.is_object() && j.contains("favorites") && j["favorites"].is_array()) {
      for (const auto& item : j["favorites"]) {
        if (item.is_string()) {
          favorites_.insert(item.get<std::string>());
        }
      }
    }
  } catch (...) {
  }
}

void PresetManager::save_favorites() const {
  std::error_code ec;
  std::filesystem::create_directories(root_dir_, ec);
  nlohmann::json j;
  j["version"] = 1;
  j["favorites"] = nlohmann::json::array();
  for (const auto& id : favorites_) {
    j["favorites"].push_back(id);
  }
  const auto fav_path = root_dir_ / "favorites.json";
  std::ofstream out(fav_path, std::ios::trunc);
  if (out.is_open()) {
    out << j.dump(2) << '\n';
  }
}

void PresetManager::load_hidden_presets() {
  hidden_presets_.clear();
  std::error_code ec;
  const auto hidden_path = root_dir_ / "hidden_presets.json";
  if (!std::filesystem::exists(hidden_path, ec)) {
    return;
  }
  std::ifstream in(hidden_path);
  if (!in.is_open()) {
    return;
  }
  try {
    nlohmann::json j;
    in >> j;
    if (j.is_object() && j.contains("hidden") && j["hidden"].is_array()) {
      for (const auto& item : j["hidden"]) {
        if (item.is_string()) {
          hidden_presets_.insert(item.get<std::string>());
        }
      }
    }
  } catch (...) {
  }
}

void PresetManager::save_hidden_presets() const {
  std::error_code ec;
  std::filesystem::create_directories(root_dir_, ec);
  nlohmann::json j;
  j["version"] = 1;
  j["hidden"] = nlohmann::json::array();
  for (const auto& id : hidden_presets_) {
    j["hidden"].push_back(id);
  }
  const auto hidden_path = root_dir_ / "hidden_presets.json";
  std::ofstream out(hidden_path, std::ios::trunc);
  if (out.is_open()) {
    out << j.dump(2) << '\n';
  }
}

std::string PresetManager::make_user_id(const std::string& folder,
                                        const std::string& filename_stem) const {
  return "user:" + folder + "/" + filename_stem;
}

void PresetManager::rescan() {
  ensure_directories();
  load_favorites();
  load_hidden_presets();

  folders_.clear();
  folders_.push_back("All");
  folders_.push_back("Favorites");
  for (const char* f : kFactoryFolderNames) {
    folders_.push_back(f);
  }
  folders_.push_back("User");

  std::vector<std::string> custom_folders;
  std::error_code ec;
  if (std::filesystem::exists(root_dir_, ec)) {
    for (const auto& de : std::filesystem::directory_iterator(root_dir_, ec)) {
      if (!de.is_directory(ec)) {
        continue;
      }
      const std::string fname = de.path().filename().string();
      if (fname.empty() || fname[0] == '.' || is_reserved_view_folder(fname) ||
          is_factory_folder(fname) || fname == "User") {
        continue;
      }
      custom_folders.push_back(fname);
    }
  }
  std::sort(custom_folders.begin(), custom_folders.end());
  for (const auto& cf : custom_folders) {
    folders_.push_back(cf);
  }

  entries_.clear();

  // 1. Factory presets (skipping any hidden by user)
  for (size_t i = 0; i < kMasterPresets.size(); ++i) {
    const auto& p = kMasterPresets[i];
    const std::string fid = std::string("factory:") + p.load_key;
    if (hidden_presets_.count(fid) > 0) {
      continue;
    }
    const size_t cat_idx = std::min<size_t>(static_cast<size_t>(p.category), 4u);
    PresetEntry e;
    e.id = fid;
    e.name = p.name;
    e.folder = kFactoryFolderNames[cat_idx];
    e.tag = kFactoryFolderTags[cat_idx];
    e.subtitle = format_amp_subtitle(p);
    e.is_factory = true;
    e.factory_index = static_cast<int>(i);
    e.is_favorite = favorites_.count(e.id) > 0;
    entries_.push_back(std::move(e));
  }

  // 2. User presets (.rtamp JSON files inside every non-virtual folder in folders_)
  std::vector<std::string> scan_folders;
  for (const auto& f : folders_) {
    if (!is_reserved_view_folder(f)) {
      scan_folders.push_back(f);
    }
  }

  std::vector<PresetEntry> user_entries;
  for (const auto& folder : scan_folders) {
    const auto folder_path = root_dir_ / folder;
    if (!std::filesystem::exists(folder_path, ec)) {
      continue;
    }
    for (const auto& de : std::filesystem::directory_iterator(folder_path, ec)) {
      if (!de.is_regular_file(ec)) {
        continue;
      }
      if (de.path().extension() != ".rtamp") {
        continue;
      }
      PresetEntry e;
      const std::string stem = de.path().stem().string();
      e.id = make_user_id(folder, stem);
      e.name = stem;
      e.folder = folder;
      e.tag = default_tag_for_folder(folder);
      e.subtitle = "User Preset";
      e.is_factory = false;
      e.factory_index = -1;
      e.file_path = de.path();

      std::ifstream in(de.path());
      if (in.is_open()) {
        try {
          nlohmann::json j;
          in >> j;
          if (j.is_object()) {
            bool meta_had_name = false;
            bool meta_had_tag = false;
            bool meta_had_subtitle = false;
            if (j.contains("preset_meta") && j["preset_meta"].is_object()) {
              const auto& m = j["preset_meta"];
              if (m.contains("name") && m["name"].is_string() && !m["name"].get<std::string>().empty()) {
                e.name = m["name"].get<std::string>();
                meta_had_name = true;
              }
              if (m.contains("tag") && m["tag"].is_string() && !m["tag"].get<std::string>().empty()) {
                e.tag = m["tag"].get<std::string>();
                meta_had_tag = true;
              }
              if (m.contains("subtitle") && m["subtitle"].is_string() &&
                  !m["subtitle"].get<std::string>().empty()) {
                e.subtitle = m["subtitle"].get<std::string>();
                meta_had_subtitle = true;
              }
              if (m.contains("community_rig_id") && m["community_rig_id"].is_string() &&
                  !m["community_rig_id"].get<std::string>().empty()) {
                e.community_rig_id = m["community_rig_id"].get<std::string>();
              }
            }
            if (!meta_had_name && j.contains("active_preset_name") &&
                j["active_preset_name"].is_string() &&
                !j["active_preset_name"].get<std::string>().empty()) {
              e.name = j["active_preset_name"].get<std::string>();
            }
            if (!meta_had_tag && j.contains("active_preset_tag") &&
                j["active_preset_tag"].is_string() &&
                !j["active_preset_tag"].get<std::string>().empty()) {
              e.tag = j["active_preset_tag"].get<std::string>();
            }
            if (!meta_had_subtitle && j.contains("params") && j["params"].is_object() &&
                j["params"].contains("37") && j["params"]["37"].is_number()) {
              const int amp_i = static_cast<int>(j["params"]["37"].get<double>());
              if (amp_i >= 0 && static_cast<size_t>(amp_i) < factory_amp_count()) {
                e.subtitle = factory_amp(static_cast<size_t>(amp_i)).short_name;
              }
            }
          }
        } catch (...) {
        }
      }

      e.is_favorite = favorites_.count(e.id) > 0;
      user_entries.push_back(std::move(e));
    }
  }

  std::sort(user_entries.begin(), user_entries.end(), [](const PresetEntry& a, const PresetEntry& b) {
    if (a.folder != b.folder) {
      return a.folder < b.folder;
    }
    return a.name < b.name;
  });

  for (auto& ue : user_entries) {
    entries_.push_back(std::move(ue));
  }
}

std::vector<std::string> PresetManager::user_folders() const {
  std::vector<std::string> out;
  for (const auto& f : folders_) {
    if (!is_reserved_view_folder(f) && !is_factory_folder(f)) {
      out.push_back(f);
    }
  }
  if (out.empty()) {
    out.push_back("User");
  }
  return out;
}

const PresetEntry* PresetManager::find_by_id(const std::string& id) const {
  for (const auto& e : entries_) {
    if (e.id == id) {
      return &e;
    }
  }
  return nullptr;
}

const PresetEntry* PresetManager::find_by_name_and_folder(const std::string& name,
                                                          const std::string& folder) const {
  for (const auto& e : entries_) {
    if (e.name == name && e.folder == folder) {
      return &e;
    }
  }
  return nullptr;
}

namespace {

nlohmann::json normalize_preset_state_for_dedup(const nlohmann::json& raw) {
  if (!raw.is_object()) return raw;
  nlohmann::json out = raw;
  static constexpr const char* kVolatileKeys[] = {
      "preset_meta",
      "active_preset_id",
      "active_preset_name",
      "active_preset_folder",
      "active_preset_tag",
      "preset_dirty",
      "ab_slot",
      "ab_b_state",
      "ab_b_populated",
      "ui_zoom",
      "window_w",
      "window_h",
      "looper",
      "metronome",
      "saved_at",
      "exported_at",
  };
  for (const char* k : kVolatileKeys) {
    out.erase(k);
  }
  return out;
}

}  // namespace

const PresetEntry* PresetManager::find_by_community_rig_id(const std::string& rig_id) const {
  if (rig_id.empty()) return nullptr;
  for (const auto& e : entries_) {
    if (!e.is_factory && !e.community_rig_id.empty() && e.community_rig_id == rig_id) {
      return &e;
    }
  }
  return nullptr;
}

std::vector<std::string> PresetManager::saved_community_rig_ids() const {
  std::vector<std::string> ids;
  for (const auto& e : entries_) {
    if (!e.is_factory && !e.community_rig_id.empty()) {
      if (std::find(ids.begin(), ids.end(), e.community_rig_id) == ids.end()) {
        ids.push_back(e.community_rig_id);
      }
    }
  }
  return ids;
}

const PresetEntry* PresetManager::find_identical_user_preset(
    const nlohmann::json& state_json, const std::string& community_rig_id) const {
  if (!community_rig_id.empty()) {
    if (const PresetEntry* by_rig = find_by_community_rig_id(community_rig_id)) {
      return by_rig;
    }
  }
  const nlohmann::json target = normalize_preset_state_for_dedup(state_json);
  if (!target.is_object() || target.empty()) return nullptr;
  for (const auto& e : entries_) {
    if (e.is_factory || e.file_path.empty()) continue;
    nlohmann::json existing;
    std::string err;
    if (!load_user_preset_json(e.id, existing, err)) continue;
    if (normalize_preset_state_for_dedup(existing) == target) {
      return &e;
    }
  }
  return nullptr;
}

bool PresetManager::is_favorite(const std::string& id) const {
  return favorites_.count(id) > 0;
}

bool PresetManager::toggle_favorite(const std::string& id) {
  if (id.empty()) {
    return false;
  }
  bool now_fav = false;
  if (favorites_.count(id) > 0) {
    favorites_.erase(id);
    now_fav = false;
  } else {
    favorites_.insert(id);
    now_fav = true;
  }
  save_favorites();
  for (auto& e : entries_) {
    if (e.id == id) {
      e.is_favorite = now_fav;
    }
  }
  return now_fav;
}

bool PresetManager::is_custom_user_folder(const std::string& folder_name) const {
  return !folder_name.empty() && !is_reserved_view_folder(folder_name) &&
         !is_factory_folder(folder_name) && folder_name != "User";
}

bool PresetManager::create_folder(const std::string& folder_name) {
  const std::string clean = sanitize_filename(folder_name);
  if (clean.empty() || is_reserved_view_folder(clean) || is_factory_folder(clean)) {
    return false;
  }
  std::error_code ec;
  std::filesystem::create_directories(root_dir_ / clean, ec);
  if (ec) {
    return false;
  }
  rescan();
  return true;
}

bool PresetManager::rename_folder(const std::string& old_name, const std::string& new_name,
                                  std::string& out_clean_new_name, std::string& out_error) {
  if (!is_custom_user_folder(old_name)) {
    out_error = "Built-in sections cannot be renamed.";
    return false;
  }
  const std::string clean_new = sanitize_filename(new_name);
  if (!is_custom_user_folder(clean_new)) {
    out_error = "Section name is invalid or reserved.";
    return false;
  }
  std::error_code ec;
  const auto old_dir = root_dir_ / old_name;
  if (!std::filesystem::exists(old_dir, ec) || !std::filesystem::is_directory(old_dir, ec)) {
    out_error = "Section folder not found.";
    return false;
  }
  if (clean_new == old_name) {
    out_clean_new_name = old_name;
    return true;
  }
  const auto new_dir = root_dir_ / clean_new;
  const bool target_exists = std::filesystem::exists(new_dir, ec);
  const bool same_inode = target_exists && std::filesystem::equivalent(old_dir, new_dir, ec);
  if (target_exists && !same_inode) {
    out_error = "A section with that name already exists.";
    return false;
  }
  if (same_inode) {
    const auto tmp_dir = root_dir_ / (old_name + ".__renaming_tmp");
    std::filesystem::rename(old_dir, tmp_dir, ec);
    if (ec) {
      out_error = "Could not rename section folder.";
      return false;
    }
    std::filesystem::rename(tmp_dir, new_dir, ec);
    if (ec) {
      std::error_code rollback_ec;
      std::filesystem::rename(tmp_dir, old_dir, rollback_ec);
      out_error = "Could not finalize section rename.";
      return false;
    }
  } else {
    std::filesystem::rename(old_dir, new_dir, ec);
    if (ec) {
      out_error = "Could not rename section folder.";
      return false;
    }
  }

  for (const auto& de : std::filesystem::directory_iterator(new_dir, ec)) {
    if (!de.is_regular_file(ec) || de.path().extension() != ".rtamp") {
      continue;
    }
    nlohmann::json payload;
    try {
      std::ifstream in(de.path());
      if (!in.is_open()) continue;
      in >> payload;
    } catch (...) {
      continue;
    }
    if (!payload.is_object()) continue;
    if (!payload.contains("preset_meta") || !payload["preset_meta"].is_object()) {
      payload["preset_meta"] = nlohmann::json::object();
    }
    payload["preset_meta"]["folder"] = clean_new;
    if (payload.contains("active_preset_folder")) {
      payload["active_preset_folder"] = clean_new;
    }
    std::ofstream out(de.path(), std::ios::trunc);
    if (out.is_open()) {
      out << payload.dump(2) << '\n';
    }
  }

  const std::string old_prefix = "user:" + old_name + "/";
  const std::string new_prefix = "user:" + clean_new + "/";
  std::set<std::string> updated_favs;
  bool fav_changed = false;
  for (const auto& fid : favorites_) {
    if (fid.rfind(old_prefix, 0) == 0) {
      updated_favs.insert(new_prefix + fid.substr(old_prefix.size()));
      fav_changed = true;
    } else {
      updated_favs.insert(fid);
    }
  }
  if (fav_changed) {
    favorites_ = std::move(updated_favs);
    save_favorites();
  }

  rescan();
  out_clean_new_name = clean_new;
  return true;
}

void PresetManager::cleanup_deleted_folder(const std::string& folder_name) {
  const std::string prefix = "user:" + folder_name + "/";
  bool fav_changed = false;
  for (auto it = favorites_.begin(); it != favorites_.end();) {
    if (it->rfind(prefix, 0) == 0) {
      it = favorites_.erase(it);
      fav_changed = true;
    } else {
      ++it;
    }
  }
  if (fav_changed) {
    save_favorites();
  }
  rescan();
}

bool PresetManager::delete_folder(const std::string& folder_name, std::string& out_error) {
  if (!is_custom_user_folder(folder_name)) {
    out_error = "Built-in sections cannot be deleted.";
    return false;
  }
  std::error_code ec;
  const auto dir = root_dir_ / folder_name;
  if (std::filesystem::exists(dir, ec)) {
    std::filesystem::remove_all(dir, ec);
    if (ec) {
      out_error = "Could not delete section folder.";
      return false;
    }
  }
  cleanup_deleted_folder(folder_name);
  return true;
}

bool PresetManager::preset_exists_at(const std::string& folder, const std::string& name) const {
  const std::string clean_folder =
      (folder.empty() || is_reserved_view_folder(folder))
          ? std::string("Distortion")
          : sanitize_filename(folder);
  const std::string clean_name = sanitize_filename(name);
  if (clean_name.empty()) return false;
  std::error_code ec;
  return std::filesystem::exists(root_dir_ / clean_folder / (clean_name + ".rtamp"), ec);
}

std::string PresetManager::unique_preset_name(const std::string& folder,
                                              const std::string& base_name) const {
  const std::string trimmed = trim_copy(base_name);
  const std::string root = trimmed.empty() ? std::string("Imported Rig") : trimmed;
  if (!preset_exists_at(folder, root)) return root;
  for (int i = 2; i < 1000; ++i) {
    const std::string cand = root + " " + std::to_string(i);
    if (!preset_exists_at(folder, cand)) return cand;
  }
  return root + " Copy";
}

bool PresetManager::save_user_preset(const std::string& folder, const std::string& name,
                                     const std::string& color_tag,
                                     const nlohmann::json& state_json,
                                     std::string& out_id, std::string& out_error,
                                     bool allow_overwrite) {
  const std::string clean_folder =
      (folder.empty() || is_reserved_view_folder(folder))
          ? std::string("Distortion")
          : sanitize_filename(folder);
  const std::string clean_name = sanitize_filename(name);
  if (clean_name.empty()) {
    out_error = "Preset name cannot be empty.";
    return false;
  }

  std::error_code ec;
  const auto target_dir = root_dir_ / clean_folder;
  std::filesystem::create_directories(target_dir, ec);
  if (ec) {
    out_error = "Could not create folder: " + ec.message();
    return false;
  }

  const auto target_path = target_dir / (clean_name + ".rtamp");
  if (!allow_overwrite && std::filesystem::exists(target_path, ec)) {
    out_error = "A preset with that name already exists in " + clean_folder + ".";
    return false;
  }
  const std::string resolved_tag =
      color_tag.empty() ? default_tag_for_folder(clean_folder) : color_tag;
  nlohmann::json payload = state_json;
  nlohmann::json meta = {
      {"name", trim_copy(name).empty() ? clean_name : trim_copy(name)},
      {"folder", clean_folder},
      {"tag", resolved_tag},
  };
  if (state_json.contains("preset_meta") && state_json["preset_meta"].is_object()) {
    const auto& src_meta = state_json["preset_meta"];
    if (src_meta.contains("overrides_factory_id")) {
      meta["overrides_factory_id"] = src_meta["overrides_factory_id"];
    }
    if (src_meta.contains("community_rig_id") && src_meta["community_rig_id"].is_string() &&
        !src_meta["community_rig_id"].get<std::string>().empty()) {
      meta["community_rig_id"] = src_meta["community_rig_id"];
    }
  }
  payload["preset_meta"] = std::move(meta);

  std::ofstream out(target_path, std::ios::trunc);
  if (!out.is_open()) {
    out_error = "Failed to open preset file for writing.";
    return false;
  }
  out << payload.dump(2) << '\n';
  out.close();
  if (!out) {
    out_error = "Failed to write preset file.";
    return false;
  }

  out_id = make_user_id(clean_folder, clean_name);
  rescan();
  return true;
}

bool PresetManager::overwrite_user_preset(const std::string& id,
                                          const nlohmann::json& state_json,
                                          std::string& out_error) {
  const PresetEntry* e = find_by_id(id);
  if (!e || e->is_factory || e->file_path.empty()) {
    out_error = "Factory presets are read-only. Use Save As.";
    return false;
  }
  nlohmann::json payload = state_json;
  std::string existing_override;
  {
    nlohmann::json old_j;
    std::string dummy_err;
    if (load_user_preset_json(id, old_j, dummy_err) && old_j.contains("preset_meta") &&
        old_j["preset_meta"].is_object()) {
      existing_override = old_j["preset_meta"].value("overrides_factory_id", std::string());
    }
  }
  if (existing_override.empty() && state_json.contains("preset_meta") &&
      state_json["preset_meta"].is_object()) {
    existing_override = state_json["preset_meta"].value("overrides_factory_id", std::string());
  }
  nlohmann::json meta = {
      {"name", e->name},
      {"folder", e->folder},
      {"tag", e->tag.empty() ? std::string("amber") : e->tag},
  };
  if (!existing_override.empty()) {
    meta["overrides_factory_id"] = existing_override;
  }
  payload["preset_meta"] = std::move(meta);
  std::ofstream out(e->file_path, std::ios::trunc);
  if (!out.is_open()) {
    out_error = "Failed to open preset file for writing.";
    return false;
  }
  out << payload.dump(2) << '\n';
  out.close();
  rescan();
  return true;
}

bool PresetManager::rename_user_preset(const std::string& id, const std::string& new_name,
                                       std::string& out_new_id, std::string& out_error) {
  const PresetEntry* e = find_by_id(id);
  if (!e || e->is_factory || e->file_path.empty()) {
    out_error = "Only user presets can be renamed.";
    return false;
  }
  const std::string clean_stem = sanitize_filename(new_name);
  if (clean_stem.empty()) {
    out_error = "Preset name cannot be empty.";
    return false;
  }
  const auto new_path = e->file_path.parent_path() / (clean_stem + ".rtamp");
  std::error_code ec;
  const bool same_inode =
      (new_path != e->file_path) && std::filesystem::exists(new_path, ec) &&
      std::filesystem::equivalent(e->file_path, new_path, ec);
  if (new_path != e->file_path && !same_inode && std::filesystem::exists(new_path, ec)) {
    out_error = "A preset with that name already exists in this folder.";
    return false;
  }

  nlohmann::json payload;
  if (!load_user_preset_json(id, payload, out_error)) {
    return false;
  }
  nlohmann::json meta = {
      {"name", trim_copy(new_name).empty() ? clean_stem : trim_copy(new_name)},
      {"folder", e->folder},
      {"tag", e->tag.empty() ? std::string("amber") : e->tag},
  };
  if (payload.contains("preset_meta") && payload["preset_meta"].is_object() &&
      payload["preset_meta"].contains("overrides_factory_id")) {
    meta["overrides_factory_id"] = payload["preset_meta"]["overrides_factory_id"];
  }
  payload["preset_meta"] = std::move(meta);
  if (payload.contains("active_preset_name")) {
    payload["active_preset_name"] = trim_copy(new_name).empty() ? clean_stem : trim_copy(new_name);
  }
  if (payload.contains("active_preset_tag")) {
    payload["active_preset_tag"] = e->tag.empty() ? std::string("amber") : e->tag;
  }

  if (new_path != e->file_path) {
    if (same_inode) {
      // APFS case-only rename: two-step via unique temporary filename
      const auto tmp_path =
          e->file_path.parent_path() / (clean_stem + ".__case_tmp__.rtamp");
      std::filesystem::rename(e->file_path, tmp_path, ec);
      if (!ec) {
        std::filesystem::rename(tmp_path, new_path, ec);
        if (ec) {
          std::error_code rec;
          std::filesystem::rename(tmp_path, e->file_path, rec);
        }
      }
    } else {
      std::filesystem::rename(e->file_path, new_path, ec);
    }
    if (ec) {
      out_error = "Rename failed: " + ec.message();
      return false;
    }
  }
  {
    std::ofstream out(new_path, std::ios::trunc);
    if (!out.is_open()) {
      out_error = "Failed to open preset file for writing.";
      return false;
    }
    out << payload.dump(2) << '\n';
    out.close();
    if (!out) {
      out_error = "Failed to write preset file.";
      return false;
    }
  }

  out_new_id = make_user_id(e->folder, clean_stem);
  if (favorites_.count(id) > 0) {
    favorites_.erase(id);
    favorites_.insert(out_new_id);
    save_favorites();
  }
  rescan();
  return true;
}

bool PresetManager::save_or_override_preset(const std::string& id,
                                            const nlohmann::json& state_json,
                                            std::string& out_new_id, std::string& out_error) {
  const PresetEntry* e = find_by_id(id);
  if (!e) {
    out_error = "Preset not found.";
    return false;
  }
  if (!e->is_factory) {
    if (!overwrite_user_preset(id, state_json, out_error)) {
      return false;
    }
    out_new_id = id;
    return true;
  }

  const std::string folder = e->folder;
  const std::string name = e->name;
  const std::string tag = e->tag;
  const bool was_fav = (favorites_.count(id) > 0);
  nlohmann::json payload = state_json;
  payload["preset_meta"] = {
      {"name", name},
      {"folder", folder},
      {"tag", tag},
      {"overrides_factory_id", id},
  };

  if (!save_user_preset(folder, name, tag, payload, out_new_id, out_error, true)) {
    return false;
  }
  hidden_presets_.insert(id);
  save_hidden_presets();
  if (was_fav) {
    favorites_.erase(id);
    favorites_.insert(out_new_id);
    save_favorites();
  }
  rescan();
  return true;
}

bool PresetManager::rename_any_preset(const std::string& id, const std::string& new_name,
                                      const nlohmann::json* factory_state_json,
                                      std::string& out_new_id, std::string& out_error) {
  const PresetEntry* e = find_by_id(id);
  if (!e) {
    out_error = "Preset not found.";
    return false;
  }
  if (!e->is_factory) {
    return rename_user_preset(id, new_name, out_new_id, out_error);
  }
  const std::string clean_stem = sanitize_filename(new_name);
  if (clean_stem.empty()) {
    out_error = "Preset name cannot be empty.";
    return false;
  }
  std::error_code ec;
  if (std::filesystem::exists(root_dir_ / e->folder / (clean_stem + ".rtamp"), ec)) {
    out_error = "A preset with that name already exists in this folder.";
    return false;
  }
  if (!factory_state_json) {
    out_error = "Missing preset state for factory rename.";
    return false;
  }
  const std::string folder = e->folder;
  const std::string tag = e->tag;
  const bool was_fav = (favorites_.count(id) > 0);

  nlohmann::json payload = *factory_state_json;
  payload["preset_meta"] = {
      {"name", trim_copy(new_name).empty() ? clean_stem : trim_copy(new_name)},
      {"folder", folder},
      {"tag", tag},
      {"overrides_factory_id", id},
  };
  if (!save_user_preset(folder, new_name, tag, payload, out_new_id, out_error)) {
    return false;
  }
  hidden_presets_.insert(id);
  save_hidden_presets();
  if (was_fav) {
    favorites_.erase(id);
    favorites_.insert(out_new_id);
    save_favorites();
  }
  rescan();
  return true;
}

bool PresetManager::move_preset_to_category(const std::string& id, const std::string& target_category,
                                            const nlohmann::json* factory_state_json,
                                            std::string& out_new_id, std::string& out_error) {
  const std::string clean_folder = sanitize_filename(target_category);
  if (clean_folder.empty() || is_reserved_view_folder(clean_folder)) {
    out_error = "Invalid target category.";
    return false;
  }
  const PresetEntry* e = find_by_id(id);
  if (!e) {
    out_error = "Preset not found.";
    return false;
  }
  const std::string new_tag =
      is_factory_folder(clean_folder) ? default_tag_for_folder(clean_folder) : e->tag;
  if (e->folder == clean_folder && e->tag == new_tag) {
    out_new_id = id;
    return true;
  }
  if (e->folder == clean_folder && !e->is_factory && !e->file_path.empty()) {
    nlohmann::json payload;
    if (!load_user_preset_json(id, payload, out_error)) {
      return false;
    }
    nlohmann::json meta = {
        {"name", e->name},
        {"folder", clean_folder},
        {"tag", new_tag},
    };
    if (payload.contains("preset_meta") && payload["preset_meta"].is_object() &&
        payload["preset_meta"].contains("overrides_factory_id")) {
      meta["overrides_factory_id"] = payload["preset_meta"]["overrides_factory_id"];
    }
    payload["preset_meta"] = std::move(meta);
    if (payload.contains("active_preset_tag")) {
      payload["active_preset_tag"] = new_tag;
    }
    if (payload.contains("active_preset_folder")) {
      payload["active_preset_folder"] = clean_folder;
    }
    std::ofstream out(e->file_path, std::ios::trunc);
    if (!out.is_open()) {
      out_error = "Could not open preset file for writing.";
      return false;
    }
    out << payload.dump(2) << '\n';
    out.close();
    if (!out) {
      out_error = "Failed to write preset file.";
      return false;
    }
    out_new_id = id;
    rescan();
    return true;
  }
  const bool was_fav = (favorites_.count(id) > 0);
  const std::string name = e->name;
  const std::string stem = sanitize_filename(name);
  const auto target_dir = root_dir_ / clean_folder;
  const auto target_path = target_dir / (stem + ".rtamp");
  std::error_code ec;
  if (std::filesystem::exists(target_path, ec)) {
    out_error = "A preset with that name already exists in " + clean_folder + ".";
    return false;
  }

  if (e->is_factory) {
    if (!factory_state_json) {
      out_error = "Missing preset state for factory move.";
      return false;
    }
    nlohmann::json payload = *factory_state_json;
    payload["preset_meta"] = {
        {"name", name},
        {"folder", clean_folder},
        {"tag", new_tag},
        {"overrides_factory_id", id},
    };
    if (!save_user_preset(clean_folder, name, new_tag, payload, out_new_id, out_error)) {
      return false;
    }
    hidden_presets_.insert(id);
    save_hidden_presets();
  } else {
    if (e->file_path.empty()) {
      out_error = "Invalid preset file path.";
      return false;
    }
    nlohmann::json payload;
    if (!load_user_preset_json(id, payload, out_error)) {
      return false;
    }
    std::filesystem::create_directories(target_dir, ec);
    if (ec) {
      out_error = "Could not create category folder: " + ec.message();
      return false;
    }
    const auto old_path = e->file_path;
    const std::string orig_stem = old_path.stem().string();
    const auto dest_path = target_dir / (orig_stem + ".rtamp");
    if (std::filesystem::exists(dest_path, ec)) {
      out_error = "A preset with that filename already exists in " + clean_folder + ".";
      return false;
    }
    nlohmann::json meta = {
        {"name", name},
        {"folder", clean_folder},
        {"tag", new_tag},
    };
    if (payload.contains("preset_meta") && payload["preset_meta"].is_object() &&
        payload["preset_meta"].contains("overrides_factory_id")) {
      meta["overrides_factory_id"] = payload["preset_meta"]["overrides_factory_id"];
    }
    payload["preset_meta"] = std::move(meta);
    if (payload.contains("active_preset_tag")) {
      payload["active_preset_tag"] = new_tag;
    }
    if (payload.contains("active_preset_folder")) {
      payload["active_preset_folder"] = clean_folder;
    }
    std::filesystem::rename(old_path, dest_path, ec);
    if (ec) {
      out_error = "Move failed: " + ec.message();
      return false;
    }
    {
      std::ofstream out(dest_path, std::ios::trunc);
      if (!out.is_open()) {
        out_error = "Failed to open moved preset file for writing.";
        return false;
      }
      out << payload.dump(2) << '\n';
      out.close();
      if (!out) {
        out_error = "Failed to write moved preset file.";
        return false;
      }
    }
    out_new_id = make_user_id(clean_folder, orig_stem);
  }

  if (was_fav) {
    favorites_.erase(id);
    favorites_.insert(out_new_id);
    save_favorites();
  }
  rescan();
  return true;
}

bool PresetManager::set_user_preset_tag(const std::string& id, const std::string& new_tag,
                                        std::string& out_error) {
  const PresetEntry* e = find_by_id(id);
  if (!e || e->is_factory || e->file_path.empty()) {
    out_error = "Only user presets can change tone tag.";
    return false;
  }
  const std::string clean_tag = new_tag.empty() ? default_tag_for_folder(e->folder) : new_tag;
  if (e->tag == clean_tag) {
    return true;
  }
  nlohmann::json payload;
  if (!load_user_preset_json(id, payload, out_error)) {
    return false;
  }
  if (!payload.contains("preset_meta") || !payload["preset_meta"].is_object()) {
    payload["preset_meta"] = nlohmann::json::object();
  }
  payload["preset_meta"]["name"] = e->name;
  payload["preset_meta"]["folder"] = e->folder;
  payload["preset_meta"]["tag"] = clean_tag;
  payload["active_preset_tag"] = clean_tag;
  std::ofstream out(e->file_path, std::ios::trunc);
  if (!out.is_open()) {
    out_error = "Could not open preset file for writing.";
    return false;
  }
  out << payload.dump(2) << '\n';
  out.close();
  if (!out) {
    out_error = "Failed to write preset file.";
    return false;
  }
  rescan();
  return true;
}

void PresetManager::restore_factory_defaults() {
  hidden_presets_.clear();
  save_hidden_presets();
  rescan();
  // Disambiguate user overrides whose folder+name now collides with a restored factory preset
  std::set<std::string> factory_keys;
  for (const auto& e : entries_) {
    if (e.is_factory) factory_keys.insert(e.folder + "\n" + e.name);
  }
  bool changed = false;
  for (auto& e : entries_) {
    if (!e.is_factory && factory_keys.count(e.folder + "\n" + e.name) > 0) {
      if (e.name.size() < 7u || e.name.compare(e.name.size() - 7u, 7u, " (User)") != 0) {
        e.name += " (User)";
        changed = true;
      }
    }
  }
  (void)changed;
}

bool PresetManager::duplicate_preset(const std::string& source_id,
                                     const nlohmann::json& current_state_json,
                                     std::string& out_new_id, std::string& out_error) {
  const PresetEntry* e = find_by_id(source_id);
  const std::string base_name = e ? (e->name + " Copy") : "Preset Copy";
  const std::string target_folder = e ? e->folder : std::string("Distortion");
  const std::string tag = e ? e->tag : std::string("high");

  nlohmann::json state_to_write = current_state_json;
  if (e && !e->is_factory) {
    nlohmann::json file_json;
    std::string dummy_err;
    if (load_user_preset_json(source_id, file_json, dummy_err)) {
      state_to_write = std::move(file_json);
    }
  }

  std::string candidate = base_name;
  for (int suffix = 2; suffix < 100; ++suffix) {
    const std::string stem = sanitize_filename(candidate);
    std::error_code ec;
    if (!std::filesystem::exists(root_dir_ / target_folder / (stem + ".rtamp"), ec)) {
      break;
    }
    candidate = base_name + " " + std::to_string(suffix);
  }
  return save_user_preset(target_folder, candidate, tag, state_to_write, out_new_id, out_error);
}

bool PresetManager::delete_user_preset(const std::string& id, std::string& out_error) {
  const PresetEntry* e = find_by_id(id);
  if (!e) {
    out_error = "Preset not found.";
    return false;
  }
  if (e->is_factory) {
    hidden_presets_.insert(id);
    save_hidden_presets();
    if (favorites_.erase(id) > 0) {
      save_favorites();
    }
    rescan();
    return true;
  }
  if (e->file_path.empty()) {
    out_error = "Preset path is invalid.";
    return false;
  }

  std::error_code ec;
  bool moved = false;

#if defined(__APPLE__)
  if (const char* home = std::getenv("HOME")) {
    const auto mac_trash = std::filesystem::path(home) / ".Trash";
    if (std::filesystem::exists(mac_trash, ec)) {
      const auto stamp = std::to_string(
          std::chrono::duration_cast<std::chrono::milliseconds>(
              std::chrono::system_clock::now().time_since_epoch())
              .count());
      const auto dest =
          mac_trash / (e->file_path.stem().string() + "_" + stamp + ".rtamp");
      std::filesystem::rename(e->file_path, dest, ec);
      moved = !ec;
    }
  }
#endif

  if (!moved) {
    const auto local_trash = root_dir_ / ".Trash";
    std::filesystem::create_directories(local_trash, ec);
    const auto stamp = std::to_string(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count());
    const auto dest =
        local_trash / (e->file_path.stem().string() + "_" + stamp + ".rtamp");
    std::filesystem::rename(e->file_path, dest, ec);
    if (ec) {
      out_error = "Failed to move preset to Trash: " + ec.message();
      return false;
    }
  }

  if (favorites_.erase(id) > 0) {
    save_favorites();
  }
  rescan();
  return true;
}

bool PresetManager::load_user_preset_json(const std::string& id, nlohmann::json& out_json,
                                          std::string& out_error) const {
  const PresetEntry* e = find_by_id(id);
  if (!e || e->is_factory || e->file_path.empty()) {
    out_error = "User preset not found.";
    return false;
  }
  std::ifstream in(e->file_path);
  if (!in.is_open()) {
    out_error = "Could not open preset file.";
    return false;
  }
  try {
    in >> out_json;
    return out_json.is_object();
  } catch (const std::exception& ex) {
    out_error = ex.what();
    return false;
  }
}

}  // namespace rt_amp::assets
