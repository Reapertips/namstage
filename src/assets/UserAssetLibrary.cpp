#include "assets/UserAssetLibrary.h"
#include "assets/UserDataMigration.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <set>
#include <string_view>
#include <unordered_set>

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

bool is_space_gear_tag(std::string_view tag_raw) {
  const std::string t = ascii_lower(std::string(tag_raw));
  return t == "space" || t == "spaces" || t == "reverb" || t == "delay" || t == "experimental";
}

bool has_skip_dir_component(const std::filesystem::path& rel, bool skip_cache) {
  for (const auto& part : rel) {
    const std::string s = part.string();
    if (s.empty()) continue;
    if (s[0] == '.') return true;
    if (skip_cache && s == "_cache") return true;
  }
  return false;
}

std::string normalize_rel_folder(const std::filesystem::path& p) {
  std::string s = p.generic_string();
  if (s == "." || s == "./") return {};
  while (!s.empty() && s.front() == '/') s.erase(s.begin());
  while (!s.empty() && s.back() == '/') s.pop_back();
  return s;
}

bool validate_folder_name(const std::string& raw, std::string& trimmed, std::string& out_error) {
  trimmed = raw;
  while (!trimmed.empty() && (trimmed.front() == ' ' || trimmed.front() == '\t')) {
    trimmed.erase(trimmed.begin());
  }
  while (!trimmed.empty() && (trimmed.back() == ' ' || trimmed.back() == '\t')) {
    trimmed.pop_back();
  }
  if (trimmed.empty()) {
    out_error = "Folder name cannot be empty";
    return false;
  }
  if (trimmed.find('/') != std::string::npos || trimmed.find('\\') != std::string::npos ||
      trimmed.find(':') != std::string::npos || trimmed.find("..") != std::string::npos ||
      trimmed == "." || trimmed == "_cache") {
    out_error = "Invalid characters in folder name";
    return false;
  }
  return true;
}

void scan_dir_recursive(const std::filesystem::path& dir,
                        const char* folder_tag,
                        bool force_tone3000,
                        bool check_full_rig,
                        bool skip_cache,
                        bool is_linked,
                        const std::string& rel_prefix,
                        const std::string& linked_root,
                        bool (*ext_pred)(const std::filesystem::path&),
                        std::vector<UserAssetEntry>& out,
                        std::vector<UserFolderEntry>* out_folders = nullptr) {
  std::error_code ec;
  if (!std::filesystem::exists(dir, ec) || !std::filesystem::is_directory(dir, ec)) {
    return;
  }
  std::unordered_set<std::string> seen_folders;
  if (out_folders) {
    for (const auto& f : *out_folders) seen_folders.insert(f.rel_path);
  }
  for (auto it = std::filesystem::recursive_directory_iterator(
           dir, std::filesystem::directory_options::skip_permission_denied, ec);
       !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
    const auto& p = it->path();
    const std::string fn = p.filename().string();
    if (fn.empty() || fn[0] == '.' || (skip_cache && fn == "_cache")) {
      if (it->is_directory(ec)) {
        it.disable_recursion_pending();
      }
      continue;
    }
    if (it->is_directory(ec)) {
      if (out_folders) {
        std::filesystem::path rel = std::filesystem::relative(p, dir, ec);
        if (!ec && !has_skip_dir_component(rel, skip_cache)) {
          std::string rf = normalize_rel_folder(rel);
          if (!rel_prefix.empty()) {
            rf = rf.empty() ? rel_prefix : (rel_prefix + "/" + rf);
          }
          if (!rf.empty() && seen_folders.insert(rf).second) {
            UserFolderEntry fe;
            fe.rel_path = rf;
            fe.full_path = p.string();
            fe.is_linked = is_linked;
            fe.is_linked_root = false;
            fe.offline = false;
            out_folders->push_back(std::move(fe));
          }
        }
      }
      continue;
    }
    if (!it->is_regular_file(ec) || !ext_pred(p)) {
      continue;
    }
    std::filesystem::path rel_parent = std::filesystem::relative(p.parent_path(), dir, ec);
    std::string rf = ec ? std::string() : normalize_rel_folder(rel_parent);
    if (!rel_prefix.empty()) {
      rf = rf.empty() ? rel_prefix : (rel_prefix + "/" + rf);
    }
    UserAssetEntry e;
    e.display_name = p.stem().string();
    e.full_path = p.string();
    e.folder_tag = folder_tag;
    e.rel_folder = rf;
    e.linked_root = linked_root;
    e.gear_tag = detect_asset_gear_tag(p);
    e.is_tone3000 = force_tone3000 || has_t3k_sidecar(p);
    e.is_linked = is_linked;
    e.includes_cab = check_full_rig ? detect_nam_includes_cab(p) : false;
    e.is_cab_nam = check_full_rig ? detect_nam_is_cab(p) : false;
    e.is_space_ir = !check_full_rig && is_space_gear_tag(e.gear_tag);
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
  std::filesystem::create_directories(tone3000_cache_dir(), ec);
}

void UserAssetLibrary::rescan() {
  ensure_directories();
  load_linked_folders();
  user_nams_.clear();
  user_irs_.clear();
  user_ir_folders_.clear();
  user_nam_folders_.clear();

  scan_dir_recursive(nams_dir(), "NAMs", false, true, false, false, {}, {}, &has_nam_extension,
                     user_nams_, &user_nam_folders_);
  scan_dir_recursive(tone3000_dir(), "TONE3000", true, true, true, false, {}, {}, &has_nam_extension,
                     user_nams_, nullptr);
  scan_dir_recursive(irs_dir(), "IRs", false, false, false, false, {}, {}, &has_ir_extension,
                     user_irs_, &user_ir_folders_);
  scan_dir_recursive(tone3000_dir(), "TONE3000", true, false, true, false, {}, {}, &has_ir_extension,
                     user_irs_, nullptr);

  // Scan linked external IR folders (also pick up .nam cabs if any live inside)
  std::error_code ec;
  for (const auto& lf : linked_ir_folders_) {
    const std::filesystem::path lpath(lf);
    std::string root_name = lpath.filename().string();
    if (root_name.empty()) root_name = lf;
    const bool exists = std::filesystem::exists(lpath, ec) && std::filesystem::is_directory(lpath, ec);
    UserFolderEntry root_fe;
    root_fe.rel_path = root_name;
    root_fe.full_path = lf;
    root_fe.is_linked = true;
    root_fe.is_linked_root = true;
    root_fe.offline = !exists;
    user_ir_folders_.push_back(std::move(root_fe));
    if (exists) {
      scan_dir_recursive(lpath, root_name.c_str(), false, false, false, true, root_name, lf,
                         &has_ir_extension, user_irs_, &user_ir_folders_);
    }
  }

  // Scan linked external NAM folders
  for (const auto& lf : linked_nam_folders_) {
    const std::filesystem::path lpath(lf);
    std::string root_name = lpath.filename().string();
    if (root_name.empty()) root_name = lf;
    const bool exists = std::filesystem::exists(lpath, ec) && std::filesystem::is_directory(lpath, ec);
    UserFolderEntry root_fe;
    root_fe.rel_path = root_name;
    root_fe.full_path = lf;
    root_fe.is_linked = true;
    root_fe.is_linked_root = true;
    root_fe.offline = !exists;
    user_nam_folders_.push_back(std::move(root_fe));
    if (exists) {
      scan_dir_recursive(lpath, root_name.c_str(), false, true, false, true, root_name, lf,
                         &has_nam_extension, user_nams_, &user_nam_folders_);
    }
  }

  auto sort_folders = [](std::vector<UserFolderEntry>& folders) {
    std::sort(folders.begin(), folders.end(), [](const UserFolderEntry& a, const UserFolderEntry& b) {
      return ascii_lower(a.rel_path) < ascii_lower(b.rel_path);
    });
  };
  sort_folders(user_ir_folders_);
  sort_folders(user_nam_folders_);
  sort_entries(user_nams_);
  sort_entries(user_irs_);
  load_favorites();
  ++revision_;
}

bool UserAssetLibrary::is_user_asset_path(const std::filesystem::path& p) const {
  return path_is_inside_dir(p, nams_dir()) || path_is_inside_dir(p, irs_dir()) ||
         path_is_inside_dir(p, tone3000_dir());
}

bool UserAssetLibrary::is_t3k_cache_path(const std::filesystem::path& p) const {
  return path_is_inside_dir(p, tone3000_cache_dir());
}

bool UserAssetLibrary::is_linked_asset_path(const std::filesystem::path& p) const {
  for (const auto& lf : linked_ir_folders_) {
    if (path_is_inside_dir(p, std::filesystem::path(lf))) return true;
  }
  for (const auto& lf : linked_nam_folders_) {
    if (path_is_inside_dir(p, std::filesystem::path(lf))) return true;
  }
  return false;
}

std::string UserAssetLibrary::import_user_file_no_rescan(const std::filesystem::path& source_path,
                                                         bool is_ir,
                                                         const std::filesystem::path& rel_subdir) {
  std::error_code ec;
  if (source_path.empty() || !std::filesystem::exists(source_path, ec) ||
      !std::filesystem::is_regular_file(source_path, ec)) {
    return {};
  }
  ensure_directories();

  if (is_user_asset_path(source_path)) {
    return source_path.string();
  }

  std::filesystem::path target_dir = is_ir ? irs_dir() : nams_dir();
  if (!rel_subdir.empty()) {
    target_dir /= rel_subdir;
    std::filesystem::create_directories(target_dir, ec);
  }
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
  struct PendingImport {
    std::filesystem::path src;
    std::filesystem::path rel_subdir;
  };
  std::vector<PendingImport> expanded;
  std::error_code ec;

  for (const auto& src : sources) {
    if (src.empty() || !std::filesystem::exists(src, ec)) continue;
    if (std::filesystem::is_directory(src, ec)) {
      const std::filesystem::path root_name = src.filename();
      std::vector<PendingImport> dir_files;
      for (const auto& de : std::filesystem::recursive_directory_iterator(
               src, std::filesystem::directory_options::skip_permission_denied, ec)) {
        if (ec || !de.is_regular_file(ec)) continue;
        const auto& p = de.path();
        const std::string fn = p.filename().string();
        if (fn.empty() || fn[0] == '.') continue;
        if (has_nam_extension(p) || has_ir_extension(p)) {
          std::filesystem::path rel = std::filesystem::relative(p.parent_path(), src, ec);
          std::filesystem::path sub = root_name;
          if (!ec && !rel.empty() && rel != ".") {
            sub /= rel;
          }
          dir_files.push_back({p, sub});
        }
      }
      std::sort(dir_files.begin(), dir_files.end(),
                [](const PendingImport& a, const PendingImport& b) {
                  return ascii_lower(a.src.string()) < ascii_lower(b.src.string());
                });
      expanded.insert(expanded.end(), dir_files.begin(), dir_files.end());
    } else if (std::filesystem::is_regular_file(src, ec)) {
      expanded.push_back({src, {}});
    }
  }

  for (const auto& item : expanded) {
    const bool is_nam = has_nam_extension(item.src);
    const bool is_ir = has_ir_extension(item.src);
    if (!is_nam && !is_ir) continue;
    const std::string stored = import_user_file_no_rescan(item.src, is_ir, item.rel_subdir);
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
  return cleanup_trashed_assets_batch({path}) > 0;
}

int UserAssetLibrary::cleanup_trashed_assets_batch(const std::vector<std::string>& paths) {
  if (paths.empty()) return 0;
  std::error_code ec;
  bool fav_changed = false;
  int cleaned = 0;
  for (const auto& path : paths) {
    if (path.empty()) continue;
    std::filesystem::path meta(path);
    meta += ".t3kmeta";
    if (std::filesystem::exists(meta, ec)) {
      std::filesystem::remove(meta, ec);
    }
    const std::string fk = "user:" + path;
    const auto it = std::remove(asset_favorites_.begin(), asset_favorites_.end(), fk);
    if (it != asset_favorites_.end()) {
      asset_favorites_.erase(it, asset_favorites_.end());
      fav_changed = true;
    }
    ++cleaned;
  }
  if (fav_changed) {
    save_favorites();
  }
  if (cleaned > 0) {
    rescan();
  }
  return cleaned;
}

std::string UserAssetLibrary::promote_t3k_cache_file(const std::string& path) {
  if (path.empty()) return path;
  std::error_code ec;
  const std::filesystem::path src(path);
  if (!std::filesystem::exists(src, ec) || !is_t3k_cache_path(src)) {
    return path;
  }
  ensure_directories();
  std::filesystem::path dst = tone3000_dir() / src.filename();
  if (std::filesystem::exists(dst, ec) && !files_have_identical_bytes(src, dst)) {
    const std::string stem = src.stem().string();
    const std::string ext = src.extension().string();
    for (int n = 2; n < 1000; ++n) {
      std::filesystem::path cand = tone3000_dir() / (stem + " (" + std::to_string(n) + ")" + ext);
      if (!std::filesystem::exists(cand, ec) || files_have_identical_bytes(src, cand)) {
        dst = std::move(cand);
        break;
      }
    }
  }
  if (std::filesystem::exists(dst, ec) && files_have_identical_bytes(src, dst)) {
    std::filesystem::remove(src, ec);
  } else {
    std::filesystem::rename(src, dst, ec);
    if (ec) {
      ec.clear();
      std::filesystem::copy_file(src, dst, std::filesystem::copy_options::overwrite_existing, ec);
      if (ec) return path;
      std::filesystem::remove(src, ec);
    }
  }
  std::filesystem::path src_meta = src;
  src_meta += ".t3kmeta";
  if (std::filesystem::exists(src_meta, ec)) {
    std::filesystem::path dst_meta = dst;
    dst_meta += ".t3kmeta";
    std::filesystem::rename(src_meta, dst_meta, ec);
    if (ec) {
      ec.clear();
      std::filesystem::copy_file(src_meta, dst_meta,
                                 std::filesystem::copy_options::overwrite_existing, ec);
      std::filesystem::remove(src_meta, ec);
    }
  }
  const std::string old_fk = "user:" + src.string();
  const std::string new_fk = "user:" + dst.string();
  bool fav_changed = false;
  for (auto& fk : asset_favorites_) {
    if (fk == old_fk) {
      fk = new_fk;
      fav_changed = true;
    }
  }
  if (fav_changed) save_favorites();
  rescan();
  return dst.string();
}

int UserAssetLibrary::prune_t3k_cache(size_t max_files,
                                      const std::vector<std::string>& protected_paths) {
  std::error_code ec;
  const auto cdir = tone3000_cache_dir();
  if (!std::filesystem::exists(cdir, ec) || !std::filesystem::is_directory(cdir, ec)) return 0;

  std::unordered_set<std::string> prot;
  for (const auto& pp : protected_paths) {
    if (!pp.empty()) {
      auto c = std::filesystem::weakly_canonical(std::filesystem::path(pp), ec);
      prot.insert(ec ? pp : c.string());
    }
  }

  struct CacheEntry {
    std::filesystem::path path;
    std::filesystem::file_time_type mtime;
  };
  std::vector<CacheEntry> entries;
  for (const auto& de : std::filesystem::directory_iterator(cdir, ec)) {
    if (ec || !de.is_regular_file(ec)) continue;
    const auto& p = de.path();
    if (!has_nam_extension(p) && !has_ir_extension(p)) continue;
    auto c = std::filesystem::weakly_canonical(p, ec);
    if (prot.count(ec ? p.string() : c.string())) continue;
    auto mt = de.last_write_time(ec);
    entries.push_back({p, mt});
  }
  if (entries.size() <= max_files) return 0;
  std::sort(entries.begin(), entries.end(),
            [](const CacheEntry& a, const CacheEntry& b) { return a.mtime > b.mtime; });
  int removed = 0;
  for (size_t i = max_files; i < entries.size(); ++i) {
    std::filesystem::remove(entries[i].path, ec);
    std::filesystem::path mp = entries[i].path;
    mp += ".t3kmeta";
    std::filesystem::remove(mp, ec);
    ++removed;
  }
  return removed;
}

int UserAssetLibrary::unstarred_t3k_count(const std::vector<std::string>& protected_paths) const {
  std::error_code ec;
  const auto tdir = tone3000_dir();
  if (!std::filesystem::exists(tdir, ec) || !std::filesystem::is_directory(tdir, ec)) return 0;
  std::unordered_set<std::string> prot;
  for (const auto& pp : protected_paths) {
    if (!pp.empty()) {
      auto c = std::filesystem::weakly_canonical(std::filesystem::path(pp), ec);
      prot.insert(ec ? pp : c.string());
    }
  }
  int count = 0;
  for (const auto& de : std::filesystem::directory_iterator(tdir, ec)) {
    if (ec || !de.is_regular_file(ec)) continue;
    const auto& p = de.path();
    if (!has_nam_extension(p) && !has_ir_extension(p)) continue;
    if (is_favorite("user:" + p.string())) continue;
    auto c = std::filesystem::weakly_canonical(p, ec);
    if (prot.count(ec ? p.string() : c.string())) continue;
    ++count;
  }
  return count;
}

int UserAssetLibrary::clean_unstarred_t3k_to_cache(
    const std::vector<std::string>& protected_paths) {
  std::error_code ec;
  ensure_directories();
  const auto tdir = tone3000_dir();
  const auto cdir = tone3000_cache_dir();
  if (!std::filesystem::exists(tdir, ec) || !std::filesystem::is_directory(tdir, ec)) return 0;

  std::unordered_set<std::string> prot;
  for (const auto& pp : protected_paths) {
    if (!pp.empty()) {
      auto c = std::filesystem::weakly_canonical(std::filesystem::path(pp), ec);
      prot.insert(ec ? pp : c.string());
    }
  }

  int moved = 0;
  std::vector<std::filesystem::path> to_move;
  for (const auto& de : std::filesystem::directory_iterator(tdir, ec)) {
    if (ec || !de.is_regular_file(ec)) continue;
    const auto& p = de.path();
    if (!has_nam_extension(p) && !has_ir_extension(p)) continue;
    if (is_favorite("user:" + p.string())) continue;
    auto c = std::filesystem::weakly_canonical(p, ec);
    if (prot.count(ec ? p.string() : c.string())) continue;
    to_move.push_back(p);
  }
  for (const auto& src : to_move) {
    std::filesystem::path dst = cdir / src.filename();
    std::filesystem::rename(src, dst, ec);
    if (ec) {
      ec.clear();
      std::filesystem::copy_file(src, dst, std::filesystem::copy_options::overwrite_existing, ec);
      if (!ec) std::filesystem::remove(src, ec);
    }
    if (!ec) {
      ++moved;
      std::filesystem::path sm = src;
      sm += ".t3kmeta";
      if (std::filesystem::exists(sm, ec)) {
        std::filesystem::path dm = dst;
        dm += ".t3kmeta";
        std::filesystem::rename(sm, dm, ec);
        if (ec) {
          ec.clear();
          std::filesystem::copy_file(sm, dm, std::filesystem::copy_options::overwrite_existing, ec);
          std::filesystem::remove(sm, ec);
        }
      }
    }
  }
  if (moved > 0) {
    rescan();
  }
  return moved;
}

void UserAssetLibrary::load_linked_folders() {
  linked_ir_folders_.clear();
  linked_nam_folders_.clear();
  std::error_code ec;
  const auto p = root_dir_ / "linked_folders.json";
  if (!std::filesystem::exists(p, ec)) return;
  const std::string txt = read_small_text_file(p, 512u * 1024u);
  if (txt.empty()) return;
  const auto j = nlohmann::json::parse(txt, nullptr, false);
  if (!j.is_object()) return;
  auto read_arr = [&](const char* key, std::vector<std::string>& dst) {
    if (!j.contains(key) || !j[key].is_array()) return;
    for (const auto& it : j[key]) {
      if (it.is_string()) {
        const std::string s = it.get<std::string>();
        if (!s.empty() && std::find(dst.begin(), dst.end(), s) == dst.end()) {
          dst.push_back(s);
        }
      }
    }
  };
  read_arr("ir_folders", linked_ir_folders_);
  read_arr("nam_folders", linked_nam_folders_);
}

void UserAssetLibrary::save_linked_folders() const {
  std::error_code ec;
  std::filesystem::create_directories(root_dir_, ec);
  nlohmann::json j;
  j["ir_folders"] = linked_ir_folders_;
  j["nam_folders"] = linked_nam_folders_;
  const auto p = root_dir_ / "linked_folders.json";
  const auto tmp = root_dir_ / "linked_folders.json.tmp";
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

bool UserAssetLibrary::add_linked_folder(const std::filesystem::path& dir, bool is_ir) {
  std::error_code ec;
  if (dir.empty() || !std::filesystem::exists(dir, ec) || !std::filesystem::is_directory(dir, ec)) {
    return false;
  }
  const auto canon = std::filesystem::weakly_canonical(dir, ec);
  const std::string path_str = ec ? dir.string() : canon.string();
  if (is_user_asset_path(std::filesystem::path(path_str))) {
    return false;
  }
  auto& vec = is_ir ? linked_ir_folders_ : linked_nam_folders_;
  if (std::find(vec.begin(), vec.end(), path_str) == vec.end()) {
    vec.push_back(path_str);
    save_linked_folders();
    rescan();
  }
  return true;
}

bool UserAssetLibrary::remove_linked_folder(const std::filesystem::path& dir, bool is_ir) {
  std::error_code ec;
  const auto canon = std::filesystem::weakly_canonical(dir, ec);
  const std::string path_str = ec ? dir.string() : canon.string();
  auto& vec = is_ir ? linked_ir_folders_ : linked_nam_folders_;
  const auto it = std::remove_if(vec.begin(), vec.end(), [&](const std::string& s) {
    return s == dir.string() || s == path_str;
  });
  if (it == vec.end()) return false;
  vec.erase(it, vec.end());
  save_linked_folders();
  rescan();
  return true;
}

bool UserAssetLibrary::create_folder(const std::filesystem::path& parent_dir,
                                     const std::string& folder_name,
                                     bool is_ir,
                                     std::string& out_created_path,
                                     std::string& out_error) {
  out_created_path.clear();
  out_error.clear();
  std::string trimmed;
  if (!validate_folder_name(folder_name, trimmed, out_error)) return false;
  ensure_directories();
  std::filesystem::path base = parent_dir.empty() ? (is_ir ? irs_dir() : nams_dir()) : parent_dir;
  std::error_code ec;
  if (!std::filesystem::exists(base, ec) || !std::filesystem::is_directory(base, ec)) {
    base = is_ir ? irs_dir() : nams_dir();
  }
  const std::filesystem::path target = base / trimmed;
  if (std::filesystem::exists(target, ec)) {
    out_error = "A folder with that name already exists";
    return false;
  }
  std::filesystem::create_directories(target, ec);
  if (ec) {
    out_error = "Could not create folder";
    return false;
  }
  out_created_path = target.string();
  rescan();
  return true;
}

bool UserAssetLibrary::rename_folder(const std::filesystem::path& folder_path,
                                     const std::string& new_name,
                                     std::string& out_new_path,
                                     std::string& out_error) {
  out_new_path.clear();
  out_error.clear();
  std::string trimmed;
  if (!validate_folder_name(new_name, trimmed, out_error)) return false;
  std::error_code ec;
  if (folder_path.empty() || !std::filesystem::exists(folder_path, ec) ||
      !std::filesystem::is_directory(folder_path, ec)) {
    out_error = "Folder not found";
    return false;
  }
  const std::filesystem::path dest = folder_path.parent_path() / trimmed;
  if (dest == folder_path) {
    out_new_path = dest.string();
    return true;
  }
  if (std::filesystem::exists(dest, ec)) {
    out_error = "A folder with that name already exists";
    return false;
  }
  std::filesystem::rename(folder_path, dest, ec);
  if (ec) {
    out_error = "Could not rename folder";
    return false;
  }
  // Update favorites inside renamed folder
  const std::string old_prefix = "user:" + folder_path.string();
  const std::string new_prefix = "user:" + dest.string();
  bool fav_changed = false;
  for (auto& fk : asset_favorites_) {
    if (fk.rfind(old_prefix, 0) == 0 &&
        (fk.size() == old_prefix.size() || fk[old_prefix.size()] == '/' ||
         fk[old_prefix.size()] == '\\')) {
      fk = new_prefix + fk.substr(old_prefix.size());
      fav_changed = true;
    }
  }
  if (fav_changed) save_favorites();
  rescan();
  out_new_path = dest.string();
  return true;
}

int UserAssetLibrary::move_assets_to_folder(
    const std::vector<std::string>& asset_paths,
    const std::filesystem::path& target_dir,
    std::vector<std::pair<std::string, std::string>>& out_moved_pairs) {
  out_moved_pairs.clear();
  if (asset_paths.empty() || target_dir.empty()) return 0;
  std::error_code ec;
  std::filesystem::create_directories(target_dir, ec);
  if (!std::filesystem::exists(target_dir, ec) || !std::filesystem::is_directory(target_dir, ec)) {
    return 0;
  }
  bool fav_changed = false;
  int moved = 0;
  for (const auto& ap : asset_paths) {
    if (ap.empty()) continue;
    const std::filesystem::path src(ap);
    if (!std::filesystem::exists(src, ec) || !std::filesystem::is_regular_file(src, ec)) continue;
    if (std::filesystem::weakly_canonical(src.parent_path(), ec) ==
        std::filesystem::weakly_canonical(target_dir, ec)) {
      continue;
    }
    std::filesystem::path dst = target_dir / src.filename();
    if (std::filesystem::exists(dst, ec)) {
      const std::string stem = src.stem().string();
      const std::string ext = src.extension().string();
      for (int n = 2; n < 1000; ++n) {
        std::filesystem::path cand = target_dir / (stem + " (" + std::to_string(n) + ")" + ext);
        if (!std::filesystem::exists(cand, ec)) {
          dst = std::move(cand);
          break;
        }
      }
    }
    std::filesystem::rename(src, dst, ec);
    if (ec) {
      ec.clear();
      std::filesystem::copy_file(src, dst, std::filesystem::copy_options::overwrite_existing, ec);
      if (ec) continue;
      std::filesystem::remove(src, ec);
    }
    std::filesystem::path sm = src;
    sm += ".t3kmeta";
    if (std::filesystem::exists(sm, ec)) {
      std::filesystem::path dm = dst;
      dm += ".t3kmeta";
      std::filesystem::rename(sm, dm, ec);
      if (ec) {
        ec.clear();
        std::filesystem::copy_file(sm, dm, std::filesystem::copy_options::overwrite_existing, ec);
        std::filesystem::remove(sm, ec);
      }
    }
    const std::string old_fk = "user:" + src.string();
    const std::string new_fk = "user:" + dst.string();
    for (auto& fk : asset_favorites_) {
      if (fk == old_fk) {
        fk = new_fk;
        fav_changed = true;
      }
    }
    out_moved_pairs.emplace_back(src.string(), dst.string());
    ++moved;
  }
  if (fav_changed) save_favorites();
  if (moved > 0) rescan();
  return moved;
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

std::string detect_asset_gear_tag(const std::filesystem::path& asset_path) {
  if (asset_path.empty()) return {};
  std::filesystem::path meta_path = asset_path;
  meta_path += ".t3kmeta";
  const std::string meta_txt = read_small_text_file(meta_path, 64u * 1024u);
  if (!meta_txt.empty()) {
    const auto mj = nlohmann::json::parse(meta_txt, nullptr, false);
    if (mj.is_object()) {
      for (const char* k : {"gear", "gear_type"}) {
        if (mj.contains(k) && mj[k].is_string()) {
          return ascii_lower(mj[k].get<std::string>());
        }
      }
    }
  }
  if (has_nam_extension(asset_path)) {
    return ascii_lower(extract_nam_gear_type_fast(asset_path));
  }
  return {};
}

}  // namespace rt_amp::assets
