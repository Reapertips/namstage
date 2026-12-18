#include "assets/UserAssetLibrary.h"
#include "assets/UserDataMigration.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string_view>

namespace rt_amp::assets {
namespace {

std::string ascii_lower(std::string s) {
  for (char& ch : s) {
    ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
  }
  return s;
}

bool has_nam_extension(const std::filesystem::path& p) {
  const std::string ext = ascii_lower(p.extension().string());
  return ext == ".nam" || ext == ".json";
}

bool has_ir_extension(const std::filesystem::path& p) {
  const std::string ext = ascii_lower(p.extension().string());
  return ext == ".wav";
}

bool has_t3k_sidecar(const std::filesystem::path& p) {
  std::error_code ec;
  std::filesystem::path meta = p;
  meta += ".t3kmeta";
  return std::filesystem::exists(meta, ec);
}

// Returns 1 if tag indicates baked-in cabinet, 0 if explicitly non-cab, -1 if unrecognized/empty.
int classify_gear_tag(std::string_view tag_raw) {
  const std::string t = ascii_lower(std::string(tag_raw));
  if (t.empty()) return -1;
  if (t == "amp-cab" || t == "amp_cab" || t == "full-rig" || t == "full_rig" ||
      t == "fullrig" || t == "amp_pedal_cab" || t == "amp-pedal-cab" || t == "combo") {
    return 1;
  }
  if (t == "amp" || t == "amp-head" || t == "amp_head" || t == "preamp" ||
      t == "pedal" || t == "pedal_amp" || t == "pedal-amp") {
    return 0;
  }
  return -1;
}

std::string read_small_text_file(const std::filesystem::path& p, size_t max_bytes) {
  std::error_code ec;
  const auto sz = std::filesystem::file_size(p, ec);
  if (ec || sz == 0 || sz > max_bytes) return {};
  std::ifstream ifs(p, std::ios::binary);
  if (!ifs) return {};
  std::string out(static_cast<size_t>(sz), '\0');
  ifs.read(out.data(), static_cast<std::streamsize>(sz));
  out.resize(static_cast<size_t>(ifs.gcount()));
  return out;
}

bool files_have_identical_bytes(const std::filesystem::path& a, const std::filesystem::path& b) {
  std::error_code ec;
  const auto sz_a = std::filesystem::file_size(a, ec);
  if (ec) return false;
  const auto sz_b = std::filesystem::file_size(b, ec);
  if (ec || sz_a != sz_b) return false;
  std::ifstream fa(a, std::ios::binary);
  std::ifstream fb(b, std::ios::binary);
  if (!fa || !fb) return false;
  std::array<char, 8192> buf_a{};
  std::array<char, 8192> buf_b{};
  while (fa && fb) {
    fa.read(buf_a.data(), static_cast<std::streamsize>(buf_a.size()));
    fb.read(buf_b.data(), static_cast<std::streamsize>(buf_b.size()));
    const std::streamsize ga = fa.gcount();
    const std::streamsize gb = fb.gcount();
    if (ga != gb) return false;
    if (ga > 0 && std::memcmp(buf_a.data(), buf_b.data(), static_cast<size_t>(ga)) != 0) {
      return false;
    }
  }
  return fa.eof() && fb.eof();
}

bool path_is_inside_dir(const std::filesystem::path& child, const std::filesystem::path& dir) {
  std::error_code ec;
  const auto c_child = std::filesystem::weakly_canonical(child, ec);
  if (ec) return false;
  const auto c_dir = std::filesystem::weakly_canonical(dir, ec);
  if (ec) return false;
  auto it_d = c_dir.begin();
  auto it_c = c_child.begin();
  for (; it_d != c_dir.end() && it_c != c_child.end(); ++it_d, ++it_c) {
    if (*it_d != *it_c) return false;
  }
  return it_d == c_dir.end();
}

std::string extract_nam_gear_type_fast(const std::filesystem::path& nam_path) {
  const std::string text = read_small_text_file(nam_path, 16u * 1024u * 1024u);
  if (text.empty()) return {};
  const size_t key_pos = text.find("\"gear_type\"");
  if (key_pos == std::string::npos) return {};
  size_t i = key_pos + 11u;
  while (i < text.size() && (text[i] == ' ' || text[i] == '\t' || text[i] == '\r' || text[i] == '\n')) ++i;
  if (i >= text.size() || text[i] != ':') return {};
  ++i;
  while (i < text.size() && (text[i] == ' ' || text[i] == '\t' || text[i] == '\r' || text[i] == '\n')) ++i;
  if (i >= text.size() || text[i] != '"') return {};
  ++i;
  const size_t start = i;
  while (i < text.size() && text[i] != '"' && (i - start) < 64u) {
    if (text[i] == '\\') break;
    ++i;
  }
  if (i >= text.size() || text[i] != '"') return {};
  return text.substr(start, i - start);
}

void scan_dir_recursive(const std::filesystem::path& dir,
                        const char* folder_tag,
                        bool force_tone3000,
                        bool check_full_rig,
                        bool (*ext_pred)(const std::filesystem::path&),
                        std::vector<UserAssetEntry>& out) {
  std::error_code ec;
  if (!std::filesystem::exists(dir, ec) || !std::filesystem::is_directory(dir, ec)) {
    return;
  }
  for (const auto& de : std::filesystem::recursive_directory_iterator(
           dir, std::filesystem::directory_options::skip_permission_denied, ec)) {
    if (ec || !de.is_regular_file(ec)) {
      continue;
    }
    const auto& p = de.path();
    const std::string fn = p.filename().string();
    if (fn.empty() || fn[0] == '.' || !ext_pred(p)) {
      continue;
    }
    UserAssetEntry e;
    e.display_name = p.stem().string();
    e.full_path = p.string();
    e.folder_tag = folder_tag;
    e.is_tone3000 = force_tone3000 || has_t3k_sidecar(p);
    e.includes_cab = check_full_rig ? detect_nam_includes_cab(p) : false;
    e.is_cab_nam = check_full_rig ? detect_nam_is_cab(p) : false;
    out.push_back(std::move(e));
  }
}

void sort_entries(std::vector<UserAssetEntry>& out) {
  std::sort(out.begin(), out.end(), [](const UserAssetEntry& a, const UserAssetEntry& b) {
    const std::string la = ascii_lower(a.display_name);
    const std::string lb = ascii_lower(b.display_name);
    if (la != lb) {
      return la < lb;
    }
    return a.full_path < b.full_path;
  });
}

}  // namespace

std::filesystem::path UserAssetLibrary::default_assets_root() {
  if (const char* env_dir = std::getenv("RT_AMP_USER_ASSETS_DIR")) {
    if (*env_dir != '\0') {
      return std::filesystem::path(env_dir);
    }
  }
#if defined(_WIN32)
  if (const char* appdata = std::getenv("APPDATA")) {
    if (*appdata != '\0') {
      const auto base = std::filesystem::path(appdata) / "Reapertips";
      const auto dst = base / "NamStage";
      migrate_legacy_dir_if_new(dst, {base / "TipRig", base / "RT Amp"});
      return dst;
    }
  }
  if (const char* profile = std::getenv("USERPROFILE")) {
    if (*profile != '\0') {
      const auto base = std::filesystem::path(profile) / "Documents" / "Reapertips";
      const auto dst = base / "NamStage";
      migrate_legacy_dir_if_new(dst, {base / "TipRig", base / "RT Amp"});
      return dst;
    }
  }
  return std::filesystem::path("NamStageAssets");
#elif defined(__APPLE__)
  if (const char* home = std::getenv("HOME")) {
    if (*home != '\0') {
      const auto base =
          std::filesystem::path(home) / "Library" / "Application Support" / "Reapertips";
      const auto dst = base / "NamStage";
      migrate_legacy_dir_if_new(dst, {base / "TipRig", base / "RT Amp"});
      return dst;
    }
  }
  return std::filesystem::path("NamStageAssets");
#else
  if (const char* xdg = std::getenv("XDG_DATA_HOME")) {
    if (*xdg != '\0') {
      const auto base = std::filesystem::path(xdg) / "Reapertips";
      const auto dst = base / "NamStage";
      migrate_legacy_dir_if_new(dst, {base / "TipRig", base / "RT Amp"});
      return dst;
    }
  }
  if (const char* home = std::getenv("HOME")) {
    if (*home != '\0') {
      const auto base = std::filesystem::path(home) / ".local" / "share" / "Reapertips";
      const auto dst = base / "NamStage";
      migrate_legacy_dir_if_new(dst, {base / "TipRig", base / "RT Amp"});
      return dst;
    }
  }
  return std::filesystem::path("NamStageAssets");
#endif
}

UserAssetLibrary::UserAssetLibrary() : root_dir_(default_assets_root()) {
  rescan();
}

void UserAssetLibrary::set_root_dir_override(const std::filesystem::path& dir) {
  if (!dir.empty()) {
    root_dir_ = dir;
    rescan();
  }
}

void UserAssetLibrary::ensure_directories() {
  std::error_code ec;
  std::filesystem::create_directories(nams_dir(), ec);
  std::filesystem::create_directories(irs_dir(), ec);
  std::filesystem::create_directories(tone3000_dir(), ec);
}

void UserAssetLibrary::rescan() {
  ensure_directories();
  user_nams_.clear();
  user_irs_.clear();
  scan_dir_recursive(nams_dir(), "NAMs", false, true, &has_nam_extension, user_nams_);
  scan_dir_recursive(tone3000_dir(), "TONE3000", true, true, &has_nam_extension, user_nams_);
  scan_dir_recursive(irs_dir(), "IRs", false, false, &has_ir_extension, user_irs_);
  scan_dir_recursive(tone3000_dir(), "TONE3000", true, false, &has_ir_extension, user_irs_);
  sort_entries(user_nams_);
  sort_entries(user_irs_);
  load_favorites();
  ++revision_;
}

bool UserAssetLibrary::is_user_asset_path(const std::filesystem::path& p) const {
  return path_is_inside_dir(p, nams_dir()) || path_is_inside_dir(p, irs_dir()) ||
         path_is_inside_dir(p, tone3000_dir());
}

std::string UserAssetLibrary::import_user_file_no_rescan(const std::filesystem::path& source_path,
                                                         bool is_ir) {
  std::error_code ec;
  if (source_path.empty() || !std::filesystem::exists(source_path, ec) ||
      !std::filesystem::is_regular_file(source_path, ec)) {
    return {};
  }
  ensure_directories();

  if (is_user_asset_path(source_path)) {
    return source_path.string();
  }

  const std::filesystem::path target_dir = is_ir ? irs_dir() : nams_dir();
  const std::string stem = source_path.stem().string();
  const std::string ext = source_path.extension().string();
  std::filesystem::path dest = target_dir / source_path.filename();

  if (std::filesystem::exists(dest, ec)) {
    if (files_have_identical_bytes(source_path, dest)) {
      return dest.string();
    }
    for (int n = 2; n < 1000; ++n) {
      std::filesystem::path candidate = target_dir / (stem + " (" + std::to_string(n) + ")" + ext);
      if (!std::filesystem::exists(candidate, ec)) {
        dest = std::move(candidate);
        break;
      }
      if (files_have_identical_bytes(source_path, candidate)) {
        return candidate.string();
      }
    }
  }

  if (!std::filesystem::copy_file(source_path, dest, std::filesystem::copy_options::overwrite_existing,
                                  ec) ||
      ec) {
    return {};
  }
  return dest.string();
}

std::string UserAssetLibrary::import_user_file(const std::filesystem::path& source_path, bool is_ir) {
  const std::string stored = import_user_file_no_rescan(source_path, is_ir);
  if (!stored.empty()) {
    rescan();
  }
  return stored;
}

std::vector<std::string> UserAssetLibrary::import_user_files(
    const std::vector<std::filesystem::path>& sources,
    int& out_nams_imported,
    int& out_irs_imported) {
  out_nams_imported = 0;
  out_irs_imported = 0;
  std::vector<std::string> stored_paths;
  std::vector<std::filesystem::path> expanded;
  std::error_code ec;

  for (const auto& src : sources) {
    if (src.empty() || !std::filesystem::exists(src, ec)) continue;
    if (std::filesystem::is_directory(src, ec)) {
      std::vector<std::filesystem::path> dir_files;
      for (const auto& de : std::filesystem::recursive_directory_iterator(
               src, std::filesystem::directory_options::skip_permission_denied, ec)) {
        if (ec || !de.is_regular_file(ec)) continue;
        const auto& p = de.path();
        const std::string fn = p.filename().string();
        if (fn.empty() || fn[0] == '.') continue;
        if (has_nam_extension(p) || has_ir_extension(p)) {
          dir_files.push_back(p);
        }
      }
      std::sort(dir_files.begin(), dir_files.end(),
                [](const std::filesystem::path& a, const std::filesystem::path& b) {
                  return ascii_lower(a.string()) < ascii_lower(b.string());
                });
      expanded.insert(expanded.end(), dir_files.begin(), dir_files.end());
    } else if (std::filesystem::is_regular_file(src, ec)) {
      expanded.push_back(src);
    }
  }

  for (const auto& p : expanded) {
    const bool is_nam = has_nam_extension(p);
    const bool is_ir = has_ir_extension(p);
    if (!is_nam && !is_ir) continue;
    const std::string stored = import_user_file_no_rescan(p, is_ir);
    if (!stored.empty()) {
      stored_paths.push_back(stored);
      if (is_ir) ++out_irs_imported;
      else ++out_nams_imported;
    }
  }

  if (!stored_paths.empty()) {
    rescan();
  }
  return stored_paths;
}

bool UserAssetLibrary::rename_user_asset(const std::string& old_path, const std::string& new_stem,
                                         std::string& out_new_path, std::string& out_error) {
  out_new_path.clear();
  out_error.clear();
  std::string trimmed = new_stem;
  while (!trimmed.empty() && (trimmed.front() == ' ' || trimmed.front() == '\t')) {
    trimmed.erase(trimmed.begin());
  }
  while (!trimmed.empty() && (trimmed.back() == ' ' || trimmed.back() == '\t')) {
    trimmed.pop_back();
  }
  if (trimmed.empty()) {
    out_error = "Name cannot be empty";
    return false;
  }
  if (trimmed.find('/') != std::string::npos || trimmed.find('\\') != std::string::npos ||
      trimmed.find(':') != std::string::npos || trimmed.find("..") != std::string::npos) {
    out_error = "Invalid characters in name";
    return false;
  }

  std::error_code ec;
  const std::filesystem::path old_p(old_path);
  if (!std::filesystem::exists(old_p, ec) || !std::filesystem::is_regular_file(old_p, ec) ||
      !is_user_asset_path(old_p)) {
    out_error = "File not found in user library";
    return false;
  }

  const std::filesystem::path dest = old_p.parent_path() / (trimmed + old_p.extension().string());
  if (dest == old_p) {
    out_new_path = dest.string();
    return true;
  }
  if (std::filesystem::exists(dest, ec) && !std::filesystem::equivalent(old_p, dest, ec)) {
    out_error = "A file with that name already exists";
    return false;
  }

  std::filesystem::rename(old_p, dest, ec);
  if (ec) {
    out_error = "Could not rename file";
    return false;
  }

  std::filesystem::path old_meta = old_p;
  old_meta += ".t3kmeta";
  if (std::filesystem::exists(old_meta, ec)) {
    std::filesystem::path new_meta = dest;
    new_meta += ".t3kmeta";
    std::filesystem::rename(old_meta, new_meta, ec);
  }

  const std::string old_fk = "user:" + old_p.string();
  const std::string new_fk = "user:" + dest.string();
  bool fav_changed = false;
  for (auto& fk : asset_favorites_) {
    if (fk == old_fk) {
      fk = new_fk;
      fav_changed = true;
    }
  }
  if (fav_changed) {
    save_favorites();
  }

  rescan();
  out_new_path = dest.string();
  return true;
}

bool UserAssetLibrary::cleanup_trashed_asset(const std::string& path) {
  if (path.empty()) return false;
  std::error_code ec;
  std::filesystem::path meta(path);
  meta += ".t3kmeta";
  if (std::filesystem::exists(meta, ec)) {
    std::filesystem::remove(meta, ec);
  }
  const std::string fk = "user:" + path;
  const auto it = std::remove(asset_favorites_.begin(), asset_favorites_.end(), fk);
  if (it != asset_favorites_.end()) {
    asset_favorites_.erase(it, asset_favorites_.end());
    save_favorites();
  }
  rescan();
  return true;
}

void UserAssetLibrary::load_favorites() {
  asset_favorites_.clear();
  std::error_code ec;
  const auto p = root_dir_ / "asset_favorites.json";
  if (!std::filesystem::exists(p, ec)) return;
  const std::string txt = read_small_text_file(p, 512u * 1024u);
  if (txt.empty()) return;
  const auto j = nlohmann::json::parse(txt, nullptr, false);
  if (!j.is_object() || !j.contains("favorites") || !j["favorites"].is_array()) return;
  for (const auto& item : j["favorites"]) {
    if (item.is_string()) {
      const std::string key = item.get<std::string>();
      if (!key.empty() &&
          std::find(asset_favorites_.begin(), asset_favorites_.end(), key) == asset_favorites_.end()) {
        asset_favorites_.push_back(key);
      }
    }
  }
}

void UserAssetLibrary::save_favorites() const {
  std::error_code ec;
  std::filesystem::create_directories(root_dir_, ec);
  nlohmann::json j;
  j["favorites"] = asset_favorites_;
  const auto p = root_dir_ / "asset_favorites.json";
  const auto tmp = root_dir_ / "asset_favorites.json.tmp";
  {
    std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
    if (!ofs) return;
    ofs << j.dump(2) << '\n';
  }
  std::filesystem::rename(tmp, p, ec);
  if (ec) {
    std::filesystem::copy_file(tmp, p, std::filesystem::copy_options::overwrite_existing, ec);
    std::filesystem::remove(tmp, ec);
  }
}

bool UserAssetLibrary::is_favorite(const std::string& key) const {
  return !key.empty() &&
         std::find(asset_favorites_.begin(), asset_favorites_.end(), key) != asset_favorites_.end();
}

bool UserAssetLibrary::toggle_favorite(const std::string& key) {
  if (key.empty()) return false;
  auto it = std::find(asset_favorites_.begin(), asset_favorites_.end(), key);
  bool added = false;
  if (it != asset_favorites_.end()) {
    asset_favorites_.erase(it);
  } else {
    asset_favorites_.push_back(key);
    added = true;
  }
  save_favorites();
  ++revision_;
  return added;
}

bool detect_nam_includes_cab(const std::filesystem::path& nam_path) {
  if (nam_path.empty()) return false;

  // Level 1: .t3kmeta sidecar ("gear" or "gear_type")
  std::filesystem::path meta_path = nam_path;
  meta_path += ".t3kmeta";
  const std::string meta_txt = read_small_text_file(meta_path, 64u * 1024u);
  if (!meta_txt.empty()) {
    const auto mj = nlohmann::json::parse(meta_txt, nullptr, false);
    if (mj.is_object()) {
      for (const char* k : {"gear", "gear_type"}) {
        if (mj.contains(k) && mj[k].is_string()) {
          const int cls = classify_gear_tag(mj[k].get<std::string>());
          if (cls >= 0) return cls == 1;
        }
      }
    }
  }

  // Level 2: Embedded .nam JSON metadata.gear_type
  const std::string nam_gear = extract_nam_gear_type_fast(nam_path);
  if (!nam_gear.empty()) {
    const int cls = classify_gear_tag(nam_gear);
    if (cls >= 0) return cls == 1;
  }

  // Level 3: Filename stem fallback
  const std::string stem = ascii_lower(nam_path.stem().string());
  static constexpr std::array<const char*, 8> kFullRigHints = {
      "full rig", "full-rig", "full_rig", "fullrig",
      "amp+cab", "amp + cab", "amp_cab", "amp-cab"};
  for (const char* hint : kFullRigHints) {
    if (stem.find(hint) != std::string::npos) {
      return true;
    }
  }
  return false;
}

bool detect_nam_is_cab(const std::filesystem::path& nam_path) {
  if (nam_path.empty()) return false;

  auto is_cab_tag = [](std::string_view raw) -> bool {
    const std::string t = ascii_lower(std::string(raw));
    return t == "cab" || t == "cabinet" || t == "speaker" || t == "ir";
  };

  // Level 1: .t3kmeta sidecar ("gear" or "gear_type")
  std::filesystem::path meta_path = nam_path;
  meta_path += ".t3kmeta";
  const std::string meta_txt = read_small_text_file(meta_path, 64u * 1024u);
  if (!meta_txt.empty()) {
    const auto mj = nlohmann::json::parse(meta_txt, nullptr, false);
    if (mj.is_object()) {
      for (const char* k : {"gear", "gear_type"}) {
        if (mj.contains(k) && mj[k].is_string()) {
          return is_cab_tag(mj[k].get<std::string>());
        }
      }
    }
  }

  // Level 2: Embedded .nam JSON metadata.gear_type
  const std::string nam_gear = extract_nam_gear_type_fast(nam_path);
  if (!nam_gear.empty()) {
    return is_cab_tag(nam_gear);
  }
  return false;
}

}  // namespace rt_amp::assets
