#include "assets/CommunityClient.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <map>
#include <set>
#include <sstream>
#include <thread>
#include <unordered_set>

#include <blend2d/blend2d.h>

#if defined(_WIN32)
  #ifndef NOMINMAX
    #define NOMINMAX
  #endif
  #ifndef WIN32_LEAN_AND_MEAN
    #define WIN32_LEAN_AND_MEAN
  #endif
  #include <winsock2.h>
  #include <ws2tcpip.h>
  using SocketHandle = SOCKET;
  constexpr SocketHandle kInvalidSock = INVALID_SOCKET;
  static void comm_close_sock(SocketHandle s) { closesocket(s); }
  static void comm_set_nonblocking(SocketHandle s, bool nb) {
    u_long mode = nb ? 1 : 0;
    ioctlsocket(s, FIONBIO, &mode);
  }
  static void comm_ensure_net_init() {
    static std::atomic<bool> inited{false};
    if (!inited.exchange(true)) {
      WSADATA wsa{};
      WSAStartup(MAKEWORD(2, 2), &wsa);
    }
  }
#else
  #include <arpa/inet.h>
  #include <fcntl.h>
  #include <netinet/in.h>
  #include <sys/select.h>
  #include <sys/socket.h>
  #include <unistd.h>
  using SocketHandle = int;
  constexpr SocketHandle kInvalidSock = -1;
  static void comm_close_sock(SocketHandle s) { ::close(s); }
  static void comm_set_nonblocking(SocketHandle s, bool nb) {
    int flags = ::fcntl(s, F_GETFL, 0);
    if (flags >= 0) {
      ::fcntl(s, F_SETFL, nb ? (flags | O_NONBLOCK) : (flags & ~O_NONBLOCK));
    }
  }
  static void comm_ensure_net_init() {}
#endif

namespace rt_amp::assets {

namespace {

std::string ascii_lower(std::string s) {
  for (char& c : s) {
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  return s;
}

std::string url_encode(const std::string& raw) {
  std::ostringstream oss;
  oss << std::uppercase << std::hex;
  for (unsigned char ch : raw) {
    if ((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') ||
        ch == '-' || ch == '_' || ch == '.' || ch == '~') {
      oss << static_cast<char>(ch);
    } else {
      oss << '%' << std::setw(2) << std::setfill('0') << static_cast<int>(ch);
    }
  }
  return oss.str();
}

std::string url_decode(const std::string& raw) {
  std::string out;
  out.reserve(raw.size());
  for (size_t i = 0; i < raw.size(); ++i) {
    if (raw[i] == '+') {
      out.push_back(' ');
    } else if (raw[i] == '%' && i + 2 < raw.size()) {
      const char h1 = raw[i + 1];
      const char h2 = raw[i + 2];
      auto hex = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
      };
      const int v1 = hex(h1);
      const int v2 = hex(h2);
      if (v1 >= 0 && v2 >= 0) {
        out.push_back(static_cast<char>((v1 << 4) | v2));
        i += 2;
      } else {
        out.push_back(raw[i]);
      }
    } else {
      out.push_back(raw[i]);
    }
  }
  return out;
}

std::string random_urlsafe_token(size_t byte_len) {
  std::vector<uint8_t> buf(byte_len, 0u);
  detail::platform_random_bytes(buf.data(), buf.size());
  static constexpr char kTab[] =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
  std::string out;
  out.reserve(((buf.size() + 2) / 3) * 4);
  for (size_t i = 0; i < buf.size(); i += 3) {
    const uint32_t b0 = buf[i];
    const uint32_t b1 = (i + 1 < buf.size()) ? buf[i + 1] : 0u;
    const uint32_t b2 = (i + 2 < buf.size()) ? buf[i + 2] : 0u;
    const uint32_t triple = (b0 << 16) | (b1 << 8) | b2;
    out.push_back(kTab[(triple >> 18) & 0x3F]);
    out.push_back(kTab[(triple >> 12) & 0x3F]);
    if (i + 1 < buf.size()) out.push_back(kTab[(triple >> 6) & 0x3F]);
    if (i + 2 < buf.size()) out.push_back(kTab[triple & 0x3F]);
  }
  return out;
}

std::string base64_encode(const std::vector<uint8_t>& bytes) {
  static constexpr char kTab[] =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  out.reserve(((bytes.size() + 2) / 3) * 4);
  for (size_t i = 0; i < bytes.size(); i += 3) {
    const uint32_t b0 = bytes[i];
    const uint32_t b1 = (i + 1 < bytes.size()) ? bytes[i + 1] : 0u;
    const uint32_t b2 = (i + 2 < bytes.size()) ? bytes[i + 2] : 0u;
    const uint32_t triple = (b0 << 16) | (b1 << 8) | b2;
    out.push_back(kTab[(triple >> 18) & 0x3F]);
    out.push_back(kTab[(triple >> 12) & 0x3F]);
    out.push_back((i + 1 < bytes.size()) ? kTab[(triple >> 6) & 0x3F] : '=');
    out.push_back((i + 2 < bytes.size()) ? kTab[triple & 0x3F] : '=');
  }
  return out;
}

Tone3000HttpResponse do_http(const std::string& method,
                             const std::string& url,
                             const std::string& bearer_token,
                             const std::string& content_type,
                             const std::string& body,
                             const std::atomic<bool>* cancel_flag,
                             const CommunityHttpFn& http_override) {
  if (http_override) {
    return http_override(method, url, bearer_token, content_type, body);
  }
  std::atomic<bool> local_cancel{false};
  return detail::platform_https_request(
      method, url, bearer_token, content_type, body, {}, cancel_flag ? *cancel_flag : local_cancel);
}

std::string extract_api_error(const Tone3000HttpResponse& resp, const std::string& fallback) {
  if (!resp.error.empty()) return resp.error;
  if (!resp.body.empty()) {
    const auto j = nlohmann::json::parse(resp.body.begin(), resp.body.end(), nullptr, false);
    if (j.is_object()) {
      if (j.contains("message") && j["message"].is_string() && !j["message"].get<std::string>().empty()) {
        return j["message"].get<std::string>();
      }
      if (j.contains("error") && j["error"].is_string() && !j["error"].get<std::string>().empty()) {
        return j["error"].get<std::string>();
      }
    }
  }
  return fallback + (resp.status_code > 0 ? (" (HTTP " + std::to_string(resp.status_code) + ")") : "");
}

int64_t unix_now() {
  return static_cast<int64_t>(std::chrono::duration_cast<std::chrono::seconds>(
                                  std::chrono::system_clock::now().time_since_epoch())
                                  .count());
}

void push_unique(std::vector<std::string>& vec, const std::string& val) {
  if (val.empty()) return;
  if (std::find(vec.begin(), vec.end(), val) == vec.end()) {
    vec.push_back(val);
  }
}

std::string basename_utf8(const std::string& path_str) {
  const size_t slash = path_str.find_last_of("/\\");
  const std::string base = (slash == std::string::npos) ? path_str : path_str.substr(slash + 1);
  return base.empty() ? path_str : base;
}

bool is_path_key(const std::string& key) {
  const std::string lo = ascii_lower(key);
  if (lo == "path" || lo == "custom_path" || lo == "bundle_path") return true;
  return lo.size() > 5 && lo.compare(lo.size() - 5, 5, "_path") == 0;
}

bool parse_t3k_uri(const std::string& value, std::string& out_tone_id, std::string& out_variant_id) {
  out_tone_id.clear();
  out_variant_id.clear();
  constexpr std::string_view kPrefix = "t3k://";
  if (value.rfind(kPrefix.data(), 0) != 0) return false;
  const std::string rest = value.substr(kPrefix.size());
  if (rest.empty()) return false;
  const size_t slash = rest.find('/');
  if (slash == std::string::npos) {
    out_tone_id = rest;
    return true;
  }
  out_tone_id = rest.substr(0, slash);
  out_variant_id = rest.substr(slash + 1);
  return !out_tone_id.empty();
}

bool read_t3k_sidecar(const std::filesystem::path& asset_path,
                      CommunityTone3000Ref& out_ref) {
  out_ref = CommunityTone3000Ref{};
  std::filesystem::path meta_path = asset_path;
  meta_path += ".t3kmeta";
  std::error_code ec;
  if (!std::filesystem::exists(meta_path, ec)) return false;
  std::ifstream ifs(meta_path, std::ios::binary);
  if (!ifs) return false;
  const auto j = nlohmann::json::parse(ifs, nullptr, false);
  if (!j.is_object()) return false;
  if (j.value("source", std::string()) != "tone3000") return false;
  const std::string tone_id = j.value("tone_id", std::string());
  if (tone_id.empty()) return false;
  std::string variant_id = j.value("variant_id", std::string());
  if (variant_id.empty()) {
    variant_id = j.value("model_id", std::string());
  }
  out_ref.tone_id = tone_id.substr(0, 80);
  out_ref.variant_id = variant_id.substr(0, 80);
  out_ref.title = j.value("title", tone_id).substr(0, 120);
  if (out_ref.title.empty()) out_ref.title = out_ref.tone_id;
  out_ref.creator = j.value("creator", std::string()).substr(0, 80);
  out_ref.gear = j.value("gear", std::string()).substr(0, 120);
  std::string fmt = j.value("format", std::string());
  if (fmt.empty()) {
    const std::string ext = ascii_lower(asset_path.extension().string());
    fmt = (ext == ".wav") ? "ir" : "nam";
  }
  out_ref.format = fmt.substr(0, 40);
  return true;
}

void add_t3k_ref_unique(std::vector<CommunityTone3000Ref>& refs, const CommunityTone3000Ref& ref) {
  for (const auto& existing : refs) {
    if (existing.tone_id == ref.tone_id && existing.variant_id == ref.variant_id) return;
  }
  refs.push_back(ref);
}

void add_extfx_ref_unique(std::vector<CommunityExternalPluginRef>& refs,
                          const CommunityExternalPluginRef& ref) {
  for (const auto& existing : refs) {
    if (existing.format == ref.format && existing.uid == ref.uid) return;
  }
  refs.push_back(ref);
}

void scan_preset_node(nlohmann::json& node, PublishInspectionResult& res) {
  if (node.is_array()) {
    for (auto& el : node) scan_preset_node(el, res);
    return;
  }
  if (!node.is_object()) return;

  for (auto it = node.begin(); it != node.end(); ++it) {
    const std::string& key = it.key();
    auto& val = it.value();

    if (key == "ext_fx_state_b64" && val.is_string()) {
      const std::string& s = val.get_ref<const std::string&>();
      if (s.size() > kCommunityMaxExtFxStateB64Bytes) {
        val = "";
        res.warnings.push_back("External plugin scene state exceeded 64 KB and was omitted.");
      }
      continue;
    }

    if (key == "ext_fx" && val.is_object()) {
      // Strip machine-local paths
      if (val.contains("path")) val["path"] = "";
      if (val.contains("bundle_path")) val.erase("bundle_path");
      if (val.contains("state_b64") && val["state_b64"].is_string()) {
        const std::string& s = val["state_b64"].get_ref<const std::string&>();
        if (s.size() > kCommunityMaxExtFxStateB64Bytes) {
          val["state_b64"] = "";
          res.warnings.push_back(
              "External plugin state for " + val.value("name", std::string("plugin")) +
              " exceeded 64 KB and was omitted.");
        }
      }
      const std::string fmt = ascii_lower(val.value("format", std::string()));
      const std::string name = val.value("name", std::string());
      const std::string vendor = val.value("vendor", std::string());
      const std::string uid = val.value("uid", std::string());
      if ((fmt == "vst3" || fmt == "au") && !name.empty() && !uid.empty()) {
        add_extfx_ref_unique(res.external_plugins, {fmt, name, vendor, uid});
      }
      continue;
    }

    if (is_path_key(key) && val.is_string()) {
      const std::string path_str = val.get<std::string>();
      if (path_str.empty()) continue;

      if (path_str.rfind("factory://", 0) == 0) {
        push_unique(res.factory_assets, path_str);
        continue;
      }
      std::string tid, vid;
      if (parse_t3k_uri(path_str, tid, vid)) {
        CommunityTone3000Ref ref{};
        ref.tone_id = tid;
        ref.variant_id = vid;
        ref.title = "TONE3000 " + tid;
        add_t3k_ref_unique(res.tone3000_refs, ref);
        continue;
      }
      CommunityTone3000Ref sidecar_ref{};
      if (read_t3k_sidecar(std::filesystem::path(path_str), sidecar_ref)) {
        const std::string uri = sidecar_ref.variant_id.empty()
                                    ? ("t3k://" + sidecar_ref.tone_id)
                                    : ("t3k://" + sidecar_ref.tone_id + "/" + sidecar_ref.variant_id);
        val = uri;
        add_t3k_ref_unique(res.tone3000_refs, sidecar_ref);
        continue;
      }
      // Blocked local custom .nam / .wav asset with no .t3kmeta sidecar
      push_unique(res.blocked_custom_files, basename_utf8(path_str));
      continue;
    }

    scan_preset_node(val, res);
  }
}

void collect_t3k_uris_rec(const nlohmann::json& node,
                          std::vector<CommunityTone3000Ref>& out,
                          std::set<std::string>& seen) {
  if (node.is_array()) {
    for (const auto& el : node) collect_t3k_uris_rec(el, out, seen);
    return;
  }
  if (node.is_object()) {
    for (auto it = node.begin(); it != node.end(); ++it) {
      if (is_path_key(it.key()) && it.value().is_string()) {
        std::string tid, vid;
        if (parse_t3k_uri(it.value().get<std::string>(), tid, vid)) {
          const std::string key = tid + "/" + vid;
          if (seen.insert(key).second) {
            CommunityTone3000Ref ref{};
            ref.tone_id = tid;
            ref.variant_id = vid;
            ref.title = "TONE3000 " + tid;
            out.push_back(ref);
          }
        }
      } else {
        collect_t3k_uris_rec(it.value(), out, seen);
      }
    }
  }
}

void remap_t3k_uris_rec(
    nlohmann::json& node,
    const std::function<std::string(const std::string&, const std::string&)>& resolver) {
  if (node.is_array()) {
    for (auto& el : node) remap_t3k_uris_rec(el, resolver);
    return;
  }
  if (node.is_object()) {
    for (auto it = node.begin(); it != node.end(); ++it) {
      if (is_path_key(it.key()) && it.value().is_string()) {
        std::string tid, vid;
        if (parse_t3k_uri(it.value().get<std::string>(), tid, vid)) {
          it.value() = resolver(tid, vid);
        }
      } else {
        remap_t3k_uris_rec(it.value(), resolver);
      }
    }
  }
}

CommunityRigItem parse_rig_item(const nlohmann::json& j) {
  CommunityRigItem r{};
  if (!j.is_object()) return r;
  r.id = j.value("id", std::string());
  r.slug = j.value("slug", std::string());
  r.title = j.value("title", std::string());
  r.category = j.value("category", std::string("dist"));
  r.note = j.value("note", std::string());
  r.gear_meta = j.value("gear_meta", std::string());
  if (j.contains("tags") && j["tags"].is_array()) {
    for (const auto& t : j["tags"]) {
      if (t.is_string()) {
        const std::string s = t.get<std::string>();
        if (!s.empty()) r.tags.push_back(s);
      }
    }
  }
  r.has_external_plugins = j.value("has_external_plugins", false);
  r.board_image_url = j.value("board_image_url", std::string());
  r.is_private = (j.value("visibility", std::string("public")) == "private");
  r.has_bundle = j.value("has_bundle", false);
  r.is_featured = j.value("is_featured", false);
  r.status = j.value("status", std::string("active"));
  r.downloads_count = j.value("downloads_count", 0);
  r.favorites_count = j.value("favorites_count", 0);
  r.comments_count = j.value("comments_count", 0);
  r.reports_count = j.value("reports_count", 0);
  r.namstage_min_version = j.value("namstage_min_version", std::string("2.0.0"));
  r.favorited_by_me = j.value("favorited_by_me", false);
  r.created_at = j.value("created_at", int64_t{0});
  r.updated_at = j.value("updated_at", int64_t{0});

  if (j.contains("author") && j["author"].is_object()) {
    const auto& a = j["author"];
    r.author.id = a.value("id", std::string());
    r.author.handle = a.value("handle", std::string());
    r.author.display_name = a.value("display_name", std::string());
    r.author.avatar_url = a.value("avatar_url", std::string());
    r.author.is_verified = a.value("is_verified", false);
  }
  if (j.contains("chain_summary") && j["chain_summary"].is_array()) {
    for (const auto& cs : j["chain_summary"]) {
      if (!cs.is_object()) continue;
      CommunityChainItem item{};
      item.type = cs.value("type", std::string());
      item.label = cs.value("label", item.type);
      item.enabled = cs.value("enabled", true);
      item.chain = cs.value("chain", std::string("a"));
      item.is_missing_risk = cs.value("is_missing_risk", false);
      r.chain_summary.push_back(std::move(item));
    }
  }
  if (j.contains("tone3000_refs") && j["tone3000_refs"].is_array()) {
    for (const auto& tr : j["tone3000_refs"]) {
      if (!tr.is_object()) continue;
      CommunityTone3000Ref ref{};
      ref.tone_id = tr.value("tone_id", std::string());
      ref.variant_id = tr.value("variant_id", std::string());
      ref.title = tr.value("title", ref.tone_id);
      ref.creator = tr.value("creator", std::string());
      ref.gear = tr.value("gear", std::string());
      ref.format = tr.value("format", std::string("nam"));
      r.tone3000_refs.push_back(std::move(ref));
    }
  }
  if (j.contains("external_plugins") && j["external_plugins"].is_array()) {
    for (const auto& ep : j["external_plugins"]) {
      if (!ep.is_object()) continue;
      CommunityExternalPluginRef ref{};
      ref.format = ep.value("format", std::string("vst3"));
      ref.name = ep.value("name", std::string());
      ref.vendor = ep.value("vendor", std::string());
      ref.uid = ep.value("uid", std::string());
      r.external_plugins.push_back(std::move(ref));
    }
  }
  if (j.contains("preset_json") && j["preset_json"].is_object()) {
    r.preset_json = j["preset_json"];
    r.has_preset_json = true;
  }
  return r;
}

void parse_user_fields(const nlohmann::json& u, CommunityAuthSession& out) {
  if (!u.is_object()) return;
  out.user_id = u.value("id", out.user_id);
  out.handle = u.value("handle", out.handle);
  out.display_name = u.value("display_name", out.display_name);
  out.avatar_url = u.value("avatar_url", out.avatar_url);
  out.bio = u.value("bio", out.bio);
  out.website_url = u.value("website_url", out.website_url);
  out.youtube_url = u.value("youtube_url", out.youtube_url);
  out.instagram_url = u.value("instagram_url", out.instagram_url);
  out.email = u.value("email", out.email);
  out.is_verified = u.value("is_verified", out.is_verified);
  out.is_admin = u.value("is_admin", out.is_admin);
  out.in_private_circle = u.value("in_private_circle", out.in_private_circle) || out.is_admin;
}

std::string build_loopback_reply_html(const std::string& heading, const std::string& sub) {
  std::ostringstream body;
  body << "<!DOCTYPE html><html><head><meta charset=\"utf-8\"><title>" << heading
       << "</title></head><body style=\"margin:0;background:#131316;color:#F3F1EA;"
          "font-family:-apple-system,BlinkMacSystemFont,sans-serif;display:flex;"
          "align-items:center;justify-content:center;min-height:100vh;\">"
          "<div style=\"background:#22211F;border:1px solid #363532;border-radius:11px;"
          "padding:28px 32px;max-width:380px;text-align:center;\">"
          "<h1 style=\"font-size:18px;margin:0 0 8px;\">"
       << heading << "</h1><p style=\"font-size:13px;color:#9C9A91;margin:0;\">" << sub
       << "</p></div></body></html>";
  const std::string html = body.str();
  std::ostringstream resp;
  resp << "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\nContent-Length: "
       << html.size() << "\r\nConnection: close\r\n\r\n"
       << html;
  return resp.str();
}

void parse_cb_query(const std::string& query, std::string& code, std::string& state, std::string& err) {
  size_t pos = 0;
  while (pos < query.size()) {
    const size_t amp = query.find('&', pos);
    const std::string pair =
        (amp == std::string::npos) ? query.substr(pos) : query.substr(pos, amp - pos);
    const size_t eq = pair.find('=');
    const std::string k = (eq == std::string::npos) ? pair : pair.substr(0, eq);
    const std::string v = (eq == std::string::npos) ? std::string() : url_decode(pair.substr(eq + 1));
    if (k == "code") code = v;
    else if (k == "state") state = v;
    else if (k == "error" || k == "error_description") err = v;
    if (amp == std::string::npos) break;
    pos = amp + 1;
  }
}

uint32_t module_pedal_color(const std::string& type) {
  if (type == "drive" || type == "fuzz" || type == "bass_driver" || type == "multiband_drive") {
    return 0xFF432F34u;  // muted anodized oxblood
  }
  if (type == "comp" || type == "swell") return 0xFF2E3843u;  // muted slate blue
  if (type == "chorus" || type == "phaser" || type == "flanger" || type == "tremolo") {
    return 0xFF2D3947u;  // cool cobalt slate
  }
  if (type == "delay" || type == "reverb" || type == "tape") return 0xFF293B36u;  // deep anodized teal
  if (type == "octaver" || type == "wah" || type == "synth") return 0xFF362F44u;  // muted plum
  if (type == "ext_fx") return 0xFF423724u;  // calm bronze amber
  if (type == "nam_pedal") return 0xFF353431u;
  return 0xFF32312Eu;
}

uint32_t module_accent_tint(const std::string& type) {
  if (type == "drive" || type == "fuzz" || type == "bass_driver" || type == "multiband_drive") {
    return 0xFFC96A6Eu;
  }
  if (type == "comp" || type == "swell") return 0xFF6D9BC9u;
  if (type == "chorus" || type == "phaser" || type == "flanger" || type == "tremolo") {
    return 0xFF6D8FE8u;
  }
  if (type == "delay" || type == "reverb" || type == "tape") return 0xFF5AA87Au;
  if (type == "octaver" || type == "wah" || type == "synth") return 0xFF9B85C9u;
  if (type == "ext_fx") return 0xFFD4A017u;
  return 0xFF7EA0FFu;
}

struct BoardSlot {
  std::string type;
  bool enabled = true;
};

std::vector<BoardSlot> extract_board_slots(const nlohmann::json& preset) {
  std::vector<BoardSlot> out;
  auto push_arr = [&](const nlohmann::json& arr) {
    if (!arr.is_array()) return;
    for (const auto& item : arr) {
      if (!item.is_object()) continue;
      const std::string t = item.value("type", std::string());
      if (t == "core") {
        bool amp_on = true;
        bool cab_on = true;
        if (item.contains("amp") && item["amp"].is_object()) {
          amp_on = item["amp"].value("enabled", true);
        }
        if (item.contains("cab") && item["cab"].is_object()) {
          cab_on = item["cab"].value("enabled", true);
        }
        out.push_back({"amp", amp_on});
        out.push_back({"cab", cab_on});
      } else if (!t.empty()) {
        out.push_back({t, item.value("enabled", true)});
      }
      if (out.size() >= 7) break;
    }
  };
  if (preset.contains("chain")) push_arr(preset["chain"]);
  if (out.empty()) {
    out.push_back({"drive", true});
    out.push_back({"amp", true});
    out.push_back({"cab", true});
    out.push_back({"reverb", true});
  }
  return out;
}

std::string short_slot_tag(const std::string& type) {
  if (type == "drive") return "DRV";
  if (type == "fuzz") return "FZZ";
  if (type == "comp") return "CMP";
  if (type == "swell") return "SWL";
  if (type == "amp") return "AMP";
  if (type == "cab") return "CAB";
  if (type == "delay") return "DLY";
  if (type == "reverb") return "RVB";
  if (type == "chorus") return "CHR";
  if (type == "phaser") return "PHS";
  if (type == "flanger") return "FLG";
  if (type == "tremolo") return "TRM";
  if (type == "octaver") return "OCT";
  if (type == "wah") return "WAH";
  if (type == "eq") return "EQ";
  if (type == "nam_pedal") return "NAM";
  if (type == "ext_fx") return "VST";
  if (type == "tape") return "TPE";
  if (type == "synth") return "SYN";
  if (type == "bass_driver") return "BSS";
  if (type == "multiband_drive") return "MBD";
  return "FX";
}

}  // namespace

CommunityEndpoints CommunityClient::default_endpoints() {
  return CommunityEndpoints{};
}

std::string CommunityClient::category_to_folder(const std::string& category) {
  const std::string lo = ascii_lower(category);
  if (lo == "crunch") return "Crunch";
  if (lo == "lead") return "Lead";
  if (lo == "clean") return "Clean";
  if (lo == "special") return "Special";
  return "Distortion";
}

std::string CommunityClient::folder_to_category(const std::string& folder) {
  const std::string lo = ascii_lower(folder);
  if (lo == "crunch") return "crunch";
  if (lo == "lead") return "lead";
  if (lo == "clean") return "clean";
  if (lo == "special") return "special";
  return "dist";
}

std::string CommunityClient::build_rig_web_url(const std::string& slug,
                                               const CommunityEndpoints& ep) {
  return ep.app_origin + "/rigs/" + url_encode(slug);
}

std::string CommunityClient::build_profile_web_url(const std::string& handle,
                                                   const CommunityEndpoints& ep) {
  return ep.app_origin + "/@" + url_encode(handle);
}

std::string CommunityClient::build_auth_start_url(const std::string& api_origin,
                                                  const std::string& redirect_uri,
                                                  const std::string& code_challenge,
                                                  const std::string& state) {
  std::ostringstream oss;
  oss << api_origin << "/v1/auth/start?redirect_uri=" << url_encode(redirect_uri)
      << "&code_challenge=" << url_encode(code_challenge)
      << "&code_challenge_method=S256"
      << "&state=" << url_encode(state);
  return oss.str();
}

PublishInspectionResult CommunityClient::inspect_rig_for_publish(
    const nlohmann::json& raw_preset_json) {
  PublishInspectionResult res{};
  if (!raw_preset_json.is_object()) {
    res.sanitized_preset_json = nlohmann::json::object();
    return res;
  }
  res.sanitized_preset_json = raw_preset_json;
  // Strip local-only keys that are meaningless or monitoring-only on other machines
  res.sanitized_preset_json.erase("ab_inactive_state");
  res.sanitized_preset_json.erase("output_mono_check");
  res.sanitized_preset_json.erase("output_dim_12db");
  res.sanitized_preset_json["preset_dirty"] = false;
  res.sanitized_preset_json["active_preset_id"] = "";

  // Strip inactive Chain B data ONLY when dual_enabled is explicitly false
  const bool explicit_dual_off = res.sanitized_preset_json.contains("dual_enabled") &&
                                 res.sanitized_preset_json["dual_enabled"].is_boolean() &&
                                 !res.sanitized_preset_json["dual_enabled"].get<bool>();
  if (explicit_dual_off) {
    res.sanitized_preset_json.erase("chain_b");
    res.sanitized_preset_json.erase("chain_b_initialized");
    res.sanitized_preset_json.erase("comp_b_nam_path");
    res.sanitized_preset_json.erase("drive_b_nam_path");
    res.sanitized_preset_json.erase("nam_b_model_path");
    res.sanitized_preset_json.erase("cab_b_a_ir_path");
    res.sanitized_preset_json.erase("cab_b_b_ir_path");
    res.sanitized_preset_json.erase("reverb_b_ir_path");
  }

  // Strip unpopulated scene stubs ONLY when populated is explicitly false
  if (res.sanitized_preset_json.contains("scenes") && res.sanitized_preset_json["scenes"].is_array()) {
    for (auto& sc : res.sanitized_preset_json["scenes"]) {
      if (sc.is_object() && sc.contains("populated") && sc["populated"].is_boolean() &&
          !sc["populated"].get<bool>()) {
        sc = nlohmann::json{{"populated", false}};
      }
    }
  }

  scan_preset_node(res.sanitized_preset_json, res);
  return res;
}

std::string CommunityClient::find_local_t3k_asset(
    const std::filesystem::path& user_assets_root,
    const std::string& tone_id,
    const std::string& variant_id) {
  if (tone_id.empty()) return {};
  std::error_code ec;
  if (!std::filesystem::exists(user_assets_root, ec)) return {};

  std::string fallback_match;
  for (const auto& subdir : {"TONE3000", "NAMs", "IRs"}) {
    const auto base = user_assets_root / subdir;
    if (!std::filesystem::exists(base, ec)) continue;
    for (std::filesystem::recursive_directory_iterator it(base, ec), end; it != end && !ec;
         it.increment(ec)) {
      if (!it->is_regular_file(ec)) continue;
      if (it->path().extension() != ".t3kmeta") continue;
      std::ifstream ifs(it->path(), std::ios::binary);
      if (!ifs) continue;
      const auto j = nlohmann::json::parse(ifs, nullptr, false);
      if (!j.is_object() || j.value("source", std::string()) != "tone3000") continue;
      if (j.value("tone_id", std::string()) != tone_id) continue;

      std::filesystem::path asset_path = it->path();
      asset_path.replace_extension("");  // strips ".t3kmeta"
      if (!std::filesystem::exists(asset_path, ec)) continue;

      const std::string meta_vid = j.value("variant_id", j.value("model_id", std::string()));
      if (!variant_id.empty()) {
        if (meta_vid == variant_id) {
          return asset_path.string();
        }
      } else if (fallback_match.empty()) {
        fallback_match = asset_path.string();
      }
    }
  }
  return variant_id.empty() ? fallback_match : std::string{};
}

std::vector<CommunityTone3000Ref> CommunityClient::collect_t3k_uris(
    const nlohmann::json& preset_json) {
  std::vector<CommunityTone3000Ref> out;
  std::set<std::string> seen;
  collect_t3k_uris_rec(preset_json, out, seen);
  return out;
}

nlohmann::json CommunityClient::remap_t3k_uris(
    const nlohmann::json& preset_json,
    const std::function<std::string(const std::string& tone_id, const std::string& variant_id)>&
        resolver) {
  nlohmann::json copy = preset_json;
  remap_t3k_uris_rec(copy, resolver);
  return copy;
}

bool CommunityClient::render_rig_board_png(const nlohmann::json& preset_json,
                                           const std::string& title,
                                           const std::string& category,
                                           std::vector<uint8_t>& out_png,
                                           std::string* out_error) {
  (void)title;
  (void)category;
  out_png.clear();
  const int W = static_cast<int>(kCommunityBoardPngWidth);
  const int H = static_cast<int>(kCommunityBoardPngHeight);

  BLImage img(W, H, BL_FORMAT_PRGB32);
  BLContext ctx(img);

  // Recessed studio pedalboard well background with subtle overhead lamp sheen
  BLGradient bg(BLLinearGradientValues(0, 0, 0, H));
  bg.add_stop(0.0, BLRgba32(0xFF201F1Du));
  bg.add_stop(0.55, BLRgba32(0xFF171615u));
  bg.add_stop(1.0, BLRgba32(0xFF111010u));
  ctx.fill_all(bg);

  BLGradient sheen(BLRadialGradientValues(W * 0.5, H * 0.12, W * 0.5, H * 0.12, W * 0.62));
  sheen.add_stop(0.0, BLRgba32(0x18FFFFFFu));
  sheen.add_stop(1.0, BLRgba32(0x00000000u));
  ctx.fill_all(sheen);

  // Subtle top bevel & faint studio dot matrix
  ctx.set_fill_style(BLRgba32(0xFF2B2926u));
  ctx.fill_rect(0.0, 0.0, static_cast<double>(W), 1.5);
  ctx.set_fill_style(BLRgba32(0x0EFFFFFFu));
  for (int gx = 32; gx < W; gx += 48) {
    for (int gy = 30; gy < H - 24; gy += 48) {
      ctx.fill_circle(static_cast<double>(gx), static_cast<double>(gy), 1.0);
    }
  }

  // Try loading a clean system sans font for etched chassis labels
  BLFont font;
  BLFontFace face;
  bool has_font = false;
  static const char* kFontPaths[] = {
      "/System/Library/Fonts/SFNS.ttf",
      "/System/Library/Fonts/Helvetica.ttc",
      "C:/Windows/Fonts/segoeui.ttf",
      "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf",
  };
  for (const char* fp : kFontPaths) {
    if (face.create_from_file(fp) == BL_SUCCESS) {
      if (font.create_from_face(face, 12.0f) == BL_SUCCESS) {
        has_font = true;
        break;
      }
    }
  }

  auto draw_centered_label = [&](double cx, double baseline_y, const std::string& label, uint32_t col) {
    if (!has_font || label.empty()) return;
    BLGlyphBuffer gb;
    gb.set_utf8_text(label.c_str(), label.size());
    font.shape(gb);
    BLTextMetrics tm{};
    font.get_text_metrics(gb, tm);
    ctx.set_fill_style(BLRgba32(col));
    ctx.fill_glyph_run(BLPoint(cx - tm.advance.x * 0.5, baseline_y), font, gb.glyph_run());
  };

  const auto slots = extract_board_slots(preset_json);
  bool has_amp = false;
  bool has_cab = false;
  std::vector<BoardSlot> pedals;
  for (const auto& s : slots) {
    if (s.type == "amp") has_amp = true;
    else if (s.type == "cab") has_cab = true;
    else pedals.push_back(s);
  }

  // 2-row studio layout matching views-sheet.png (Amp Head + Dual Cab on top, anodized pedals below)
  const bool two_row = (has_amp || has_cab) && !pedals.empty();
  const double top_y = two_row ? 42.0 : 96.0;
  const double head_h = 114.0;
  const double amp_w = (has_amp && has_cab) ? 286.0 : 340.0;
  const double cab_w = (has_amp && has_cab) ? 210.0 : 280.0;
  const double head_gap = 18.0;
  const double head_total_w =
      (has_amp ? amp_w : 0.0) + (has_cab ? cab_w : 0.0) + ((has_amp && has_cab) ? head_gap : 0.0);
  double hx = (W - head_total_w) * 0.5;

  if (has_amp) {
    ctx.set_fill_style(BLRgba32(0x70000000u));
    ctx.fill_round_rect(hx + 2.0, top_y + 7.0, amp_w, head_h, 8.0);
    BLGradient hg(BLLinearGradientValues(hx, top_y, hx, top_y + head_h));
    hg.add_stop(0.0, BLRgba32(0xFF2D2C29u));
    hg.add_stop(1.0, BLRgba32(0xFF1E1D1Bu));
    ctx.set_fill_style(hg);
    ctx.fill_round_rect(hx, top_y, amp_w, head_h, 8.0);
    ctx.set_stroke_style(BLRgba32(0x28FFFFFFu));
    ctx.set_stroke_width(1.0);
    ctx.stroke_round_rect(hx + 0.5, top_y + 0.5, amp_w - 1.0, head_h - 1.0, 8.0);

    // Brushed top faceplate & glowing indicator
    ctx.set_fill_style(BLRgba32(0xFF171615u));
    ctx.fill_round_rect(hx + 10.0, top_y + 10.0, amp_w - 20.0, 26.0, 4.0);
    ctx.set_fill_style(BLRgba32(0xFF344878u));
    ctx.fill_round_rect(hx + 16.0, top_y + 16.0, 74.0, 14.0, 3.0);
    ctx.set_fill_style(BLRgba32(0xFF7EA0FFu));
    ctx.fill_circle(hx + amp_w - 22.0, top_y + 23.0, 3.5);

    // Recessed knob deck
    ctx.set_fill_style(BLRgba32(0xFF242320u));
    ctx.fill_round_rect(hx + 10.0, top_y + 44.0, amp_w - 20.0, 58.0, 5.0);
    ctx.set_stroke_style(BLRgba32(0x16FFFFFFu));
    ctx.stroke_round_rect(hx + 10.5, top_y + 44.5, amp_w - 21.0, 57.0, 5.0);
    const int kcount = 6;
    for (int ki = 0; ki < kcount; ++ki) {
      const double kx = hx + 34.0 + (amp_w - 68.0) * (static_cast<double>(ki) / (kcount - 1));
      const double ky = top_y + 73.0;
      ctx.set_fill_style(BLRgba32(0x45000000u));
      ctx.fill_circle(kx, ky + 2.5, 11.5);
      ctx.set_fill_style(BLRgba32(0xFF191817u));
      ctx.fill_circle(kx, ky, 11.0);
      ctx.set_stroke_style(BLRgba32(0xFF67645Du));
      ctx.set_stroke_width(1.1);
      ctx.stroke_circle(kx, ky, 11.0);
      ctx.set_stroke_style(BLRgba32(0xFFD8D5CCu));
      ctx.set_stroke_width(1.6);
      const double ang = -2.2 + (static_cast<double>(ki % 4) * 1.15);
      ctx.stroke_line(kx, ky, kx + std::sin(ang) * 7.5, ky - std::cos(ang) * 7.5);
    }
    hx += amp_w + head_gap;
  }

  if (has_cab) {
    ctx.set_fill_style(BLRgba32(0x70000000u));
    ctx.fill_round_rect(hx + 2.0, top_y + 7.0, cab_w, head_h, 8.0);
    BLGradient cg(BLLinearGradientValues(hx, top_y, hx, top_y + head_h));
    cg.add_stop(0.0, BLRgba32(0xFF2B2A27u));
    cg.add_stop(1.0, BLRgba32(0xFF1C1B19u));
    ctx.set_fill_style(cg);
    ctx.fill_round_rect(hx, top_y, cab_w, head_h, 8.0);
    ctx.set_stroke_style(BLRgba32(0x28FFFFFFu));
    ctx.set_stroke_width(1.0);
    ctx.stroke_round_rect(hx + 0.5, top_y + 0.5, cab_w - 1.0, head_h - 1.0, 8.0);

    // Grill cloth bay + twin speakers
    ctx.set_fill_style(BLRgba32(0xFF151413u));
    ctx.fill_round_rect(hx + 9.0, top_y + 9.0, cab_w - 18.0, head_h - 18.0, 5.0);
    const double sp_r = 31.0;
    for (int si = 0; si < 2; ++si) {
      const double scx = hx + cab_w * (si == 0 ? 0.30 : 0.70);
      const double scy = top_y + head_h * 0.5;
      ctx.set_fill_style(BLRgba32(0xFF1E1D1Bu));
      ctx.fill_circle(scx, scy, sp_r);
      ctx.set_stroke_style(BLRgba32(0xFF3A3834u));
      ctx.set_stroke_width(2.0);
      ctx.stroke_circle(scx, scy, sp_r - 2.0);
      ctx.set_stroke_style(BLRgba32(0xFF2D2C28u));
      ctx.set_stroke_width(1.2);
      ctx.stroke_circle(scx, scy, sp_r * 0.62);
      ctx.set_fill_style(BLRgba32(0xFF272623u));
      ctx.fill_circle(scx, scy, sp_r * 0.28);
    }
    ctx.set_stroke_style(BLRgba32(0x10FFFFFFu));
    ctx.set_stroke_width(1.0);
    for (double ly = top_y + 15.0; ly < top_y + head_h - 12.0; ly += 6.0) {
      ctx.stroke_line(hx + 12.0, ly, hx + cab_w - 12.0, ly);
    }
  }

  // Bottom row: muted anodized matte pedals connected by subtle rail
  const auto& row_list = two_row ? pedals : slots;
  if (!row_list.empty()) {
    const size_t n = std::min<size_t>(row_list.size(), 6);
    const double py = two_row ? 186.0 : 120.0;
    const double ph = two_row ? 132.0 : 148.0;
    const double pgap = 14.0;
    const double pw = std::min(106.0, (W - 96.0 - pgap * static_cast<double>(n - 1)) /
                                          static_cast<double>(n));
    const double total_w = pw * static_cast<double>(n) + pgap * static_cast<double>(n - 1);
    double px = (W - total_w) * 0.5;

    // Horizontal aluminum rail behind pedals
    const double rail_y = py + ph * 0.5;
    ctx.set_fill_style(BLRgba32(0xFF272624u));
    ctx.fill_round_rect(std::max(34.0, px - 24.0), rail_y - 3.0,
                        std::min(W - 68.0, total_w + 48.0), 6.0, 3.0);
    ctx.set_stroke_style(BLRgba32(0x1CFFFFFFu));
    ctx.set_stroke_width(1.0);
    ctx.stroke_round_rect(std::max(34.0, px - 24.0), rail_y - 3.0,
                          std::min(W - 68.0, total_w + 48.0), 6.0, 3.0);

    for (size_t i = 0; i < n; ++i) {
      const auto& s = row_list[i];
      const uint32_t body_c = s.enabled ? module_pedal_color(s.type) : 0xFF252422u;
      const uint32_t accent_c = s.enabled ? module_accent_tint(s.type) : 0xFF52504Bu;

      ctx.set_fill_style(BLRgba32(0x66000000u));
      ctx.fill_round_rect(px + 1.5, py + 5.0, pw, ph, 8.0);

      BLGradient pg(BLLinearGradientValues(px, py, px, py + ph));
      pg.add_stop(0.0, BLRgba32(body_c));
      pg.add_stop(1.0, BLRgba32(s.enabled ? 0xFF1D1C1Au : 0xFF191817u));
      ctx.set_fill_style(pg);
      ctx.fill_round_rect(px, py, pw, ph, 8.0);

      // Subtle 1px rim + top accent pinstripe
      ctx.set_stroke_style(BLRgba32(s.enabled ? 0x30FFFFFFu : 0x1AFFFFFFu));
      ctx.set_stroke_width(1.0);
      ctx.stroke_round_rect(px + 0.5, py + 0.5, pw - 1.0, ph - 1.0, 8.0);
      if (s.enabled) {
        ctx.set_fill_style(BLRgba32(accent_c));
        ctx.fill_round_rect(px + 12.0, py + 2.0, pw - 24.0, 2.5, 1.2);
      }

      // LED status jewel
      ctx.set_fill_style(BLRgba32(s.enabled ? accent_c : 0xFF3E3C38u));
      ctx.fill_circle(px + pw * 0.5, py + 16.0, 3.0);

      // 2x2 knurled knobs
      for (int row = 0; row < 2; ++row) {
        for (int col = 0; col < 2; ++col) {
          const double kx = px + pw * (col == 0 ? 0.31 : 0.69);
          const double ky = py + 36.0 + row * 25.0;
          ctx.set_fill_style(BLRgba32(0xFF181716u));
          ctx.fill_circle(kx, ky, 7.6);
          ctx.set_stroke_style(BLRgba32(0xFF625F58u));
          ctx.set_stroke_width(1.0);
          ctx.stroke_circle(kx, ky, 7.6);
          ctx.set_stroke_style(BLRgba32(s.enabled ? 0xFFE6E3DCu : 0xFF77746Du));
          ctx.set_stroke_width(1.4);
          ctx.stroke_line(kx, ky, kx + (col == 0 ? -2.0 : 2.0), ky - 5.2);
        }
      }

      // Metallic footswitch + centered label inside bottom deck
      ctx.set_fill_style(BLRgba32(0xFFB1AEA4u));
      ctx.fill_circle(px + pw * 0.5, py + ph - 32.0, 7.2);
      ctx.set_fill_style(BLRgba32(0xFF6E6B64u));
      ctx.fill_circle(px + pw * 0.5, py + ph - 32.0, 4.0);
      draw_centered_label(px + pw * 0.5, py + ph - 10.0, short_slot_tag(s.type),
                          s.enabled ? 0xCCF3F1EAu : 0x709C9A91u);

      px += pw + pgap;
    }
  }

  ctx.end();

  BLImageCodec codec;
  if (codec.find_by_name("PNG") != BL_SUCCESS) {
    if (out_error) *out_error = "PNG codec unavailable";
    return false;
  }
  BLArray<uint8_t> encoded;
  if (img.write_to_data(encoded, codec) != BL_SUCCESS || encoded.size() == 0) {
    if (out_error) *out_error = "Could not encode board PNG";
    return false;
  }
  if (encoded.size() > kCommunityMaxBoardPngBytes) {
    if (out_error) *out_error = "Encoded board PNG exceeded 512 KB";
    return false;
  }
  out_png.assign(encoded.data(), encoded.data() + encoded.size());
  return true;
}

bool CommunityClient::save_session(const std::filesystem::path& session_file,
                                   const CommunityAuthSession& session) {
  std::error_code ec;
  if (session_file.has_parent_path()) {
    std::filesystem::create_directories(session_file.parent_path(), ec);
    if (ec) return false;
  }
  nlohmann::json j = {
      {"version", 1},
      {"access_token", session.access_token},
      {"refresh_token", session.refresh_token},
      {"expires_at_unix", session.expires_at_unix},
      {"user_id", session.user_id},
      {"handle", session.handle},
      {"display_name", session.display_name},
      {"avatar_url", session.avatar_url},
      {"bio", session.bio},
      {"website_url", session.website_url},
      {"youtube_url", session.youtube_url},
      {"instagram_url", session.instagram_url},
      {"email", session.email},
      {"is_verified", session.is_verified},
      {"is_admin", session.is_admin},
      {"in_private_circle", session.in_private_circle},
  };
  static std::atomic<uint64_t> tmp_seq{0};
  const uint64_t seq = tmp_seq.fetch_add(1u, std::memory_order_relaxed);
  std::filesystem::path tmp = session_file;
  tmp += ".tmp." + std::to_string(seq);
  const std::string payload_str = j.dump(2);
#ifndef _WIN32
  {
    const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (fd < 0) return false;
    size_t written = 0;
    bool ok = true;
    while (written < payload_str.size()) {
      const ssize_t n = ::write(fd, payload_str.data() + written, payload_str.size() - written);
      if (n <= 0) {
        ok = false;
        break;
      }
      written += static_cast<size_t>(n);
    }
    ::close(fd);
    if (!ok) {
      std::filesystem::remove(tmp, ec);
      return false;
    }
  }
#else
  {
    std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
    if (!ofs) return false;
    ofs.write(payload_str.data(), static_cast<std::streamsize>(payload_str.size()));
    ofs.close();
    if (!ofs) {
      std::filesystem::remove(tmp, ec);
      return false;
    }
  }
#endif
  std::filesystem::rename(tmp, session_file, ec);
  if (ec) {
    std::filesystem::remove(tmp, ec);
    return false;
  }
  return true;
}

bool CommunityClient::load_session(const std::filesystem::path& session_file,
                                   CommunityAuthSession& out_session) {
  out_session = CommunityAuthSession{};
  std::ifstream ifs(session_file, std::ios::binary);
  if (!ifs) return false;
  const auto j = nlohmann::json::parse(ifs, nullptr, false);
  if (!j.is_object()) return false;
  out_session.access_token = j.value("access_token", std::string());
  out_session.refresh_token = j.value("refresh_token", std::string());
  out_session.expires_at_unix = j.value("expires_at_unix", int64_t{0});
  out_session.user_id = j.value("user_id", std::string());
  out_session.handle = j.value("handle", std::string());
  out_session.display_name = j.value("display_name", std::string());
  out_session.avatar_url = j.value("avatar_url", std::string());
  out_session.bio = j.value("bio", std::string());
  out_session.website_url = j.value("website_url", std::string());
  out_session.youtube_url = j.value("youtube_url", std::string());
  out_session.instagram_url = j.value("instagram_url", std::string());
  out_session.email = j.value("email", std::string());
  out_session.is_verified = j.value("is_verified", false);
  out_session.is_admin = j.value("is_admin", false);
  out_session.in_private_circle =
      j.value("in_private_circle", false) || out_session.is_admin;
  return out_session.is_authenticated();
}

void CommunityClient::clear_session(const std::filesystem::path& session_file) {
  std::error_code ec;
  std::filesystem::remove(session_file, ec);
}

void CommunityClient::prune_board_cache_lru(const std::filesystem::path& cache_dir,
                                            uint64_t max_bytes) {
  std::error_code ec;
  if (!std::filesystem::exists(cache_dir, ec)) return;
  struct CacheEntry {
    std::filesystem::path path;
    uint64_t size = 0;
    std::filesystem::file_time_type mtime{};
  };
  std::vector<CacheEntry> entries;
  uint64_t total = 0;
  for (const auto& de : std::filesystem::directory_iterator(cache_dir, ec)) {
    if (!de.is_regular_file(ec)) continue;
    const uint64_t sz = de.file_size(ec);
    const auto mt = de.last_write_time(ec);
    if (ec) {
      ec.clear();
      continue;
    }
    total += sz;
    entries.push_back({de.path(), sz, mt});
  }
  if (total <= max_bytes) return;
  std::sort(entries.begin(), entries.end(),
            [](const CacheEntry& a, const CacheEntry& b) { return a.mtime < b.mtime; });
  for (const auto& e : entries) {
    if (total <= max_bytes) break;
    std::filesystem::remove(e.path, ec);
    if (!ec && total >= e.size) total -= e.size;
    ec.clear();
  }
}

bool CommunityClient::is_valid_rig_id(const std::string& rig_id) {
  if (rig_id.empty() || rig_id.size() > 128u) return false;
  for (unsigned char c : rig_id) {
    const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                    (c >= '0' && c <= '9') || c == '-' || c == '_';
    if (!ok) return false;
  }
  return true;
}

bool CommunityClient::download_board_png_to_cache(const std::string& board_image_url,
                                                  const std::string& rig_id,
                                                  const std::filesystem::path& cache_dir,
                                                  std::filesystem::path& out_path,
                                                  const std::atomic<bool>* cancel_flag,
                                                  const CommunityHttpFn& http_override,
                                                  const std::string& access_token) {
  out_path.clear();
  if (board_image_url.empty() || !is_valid_rig_id(rig_id)) return false;
  std::error_code ec;
  std::filesystem::create_directories(cache_dir, ec);
  if (ec) return false;

  std::string cache_stem = rig_id;
  const size_t vpos = board_image_url.find("?v=");
  if (vpos != std::string::npos) {
    std::string vsuf;
    for (size_t i = vpos + 3; i < board_image_url.size() && vsuf.size() < 16u; ++i) {
      const char ch = board_image_url[i];
      if (ch >= '0' && ch <= '9') vsuf.push_back(ch);
      else break;
    }
    if (!vsuf.empty()) cache_stem += "_" + vsuf;
  }
  const auto final_path = cache_dir / (cache_stem + ".png");
  if (std::filesystem::exists(final_path, ec) && std::filesystem::file_size(final_path, ec) > 32) {
    out_path = final_path;
    return true;
  }

  const auto resp = do_http("GET", board_image_url, access_token, {}, {}, cancel_flag, http_override);
  if (!resp.error.empty() || resp.status_code < 200 || resp.status_code >= 300 ||
      resp.body.size() < 33 || resp.body.size() > kCommunityMaxBoardPngBytes) {
    return false;
  }
  static constexpr uint8_t kPngSig[8] = {0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A};
  if (std::memcmp(resp.body.data(), kPngSig, 8) != 0) {
    return false;
  }
  static std::atomic<uint64_t> board_tmp_seq{0};
  auto tmp = final_path;
  tmp += ".tmp." + std::to_string(board_tmp_seq.fetch_add(1u, std::memory_order_relaxed));
  {
    std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
    if (!ofs) return false;
    ofs.write(reinterpret_cast<const char*>(resp.body.data()),
              static_cast<std::streamsize>(resp.body.size()));
    ofs.close();
    if (!ofs) {
      std::filesystem::remove(tmp, ec);
      return false;
    }
  }
  std::filesystem::rename(tmp, final_path, ec);
  if (ec) {
    std::filesystem::remove(tmp, ec);
    return false;
  }
  prune_board_cache_lru(cache_dir);
  out_path = final_path;
  return true;
}

bool CommunityClient::run_oauth_login(
    const CommunityEndpoints& endpoints,
    const std::filesystem::path& session_file,
    CommunityAuthSession& out_session,
    std::string* out_error,
    const std::atomic<bool>* cancel_flag,
    const std::function<bool(const std::string&)>& open_browser_override,
    int timeout_sec,
    const CommunityHttpFn& http_override) {
  out_session = CommunityAuthSession{};
  comm_ensure_net_init();
  std::atomic<bool> local_cancel{false};
  const std::atomic<bool>& cf = cancel_flag ? *cancel_flag : local_cancel;

  SocketHandle listen_sock = ::socket(AF_INET, SOCK_STREAM, 0);
  if (listen_sock == kInvalidSock) {
    if (out_error) *out_error = "Local callback blocked";
    return false;
  }
  int reuse = 1;
  ::setsockopt(listen_sock, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse),
               sizeof(reuse));
  sockaddr_in sin{};
  sin.sin_family = AF_INET;
  sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  sin.sin_port = 0;
  if (::bind(listen_sock, reinterpret_cast<const sockaddr*>(&sin), sizeof(sin)) != 0 ||
      ::listen(listen_sock, 4) != 0) {
    comm_close_sock(listen_sock);
    if (out_error) *out_error = "Local callback blocked";
    return false;
  }
  socklen_t slen = sizeof(sin);
  if (::getsockname(listen_sock, reinterpret_cast<sockaddr*>(&sin), &slen) != 0) {
    comm_close_sock(listen_sock);
    if (out_error) *out_error = "Local callback blocked";
    return false;
  }
  comm_set_nonblocking(listen_sock, true);
  const uint16_t port = ntohs(sin.sin_port);
  const std::string redirect_uri = "http://127.0.0.1:" + std::to_string(port) + "/callback";
  const std::string code_verifier = random_urlsafe_token(48);
  const std::string code_challenge = Tone3000Client::pkce_code_challenge_s256(code_verifier);
  const std::string state = random_urlsafe_token(24);
  const std::string auth_url =
      build_auth_start_url(endpoints.api_origin, redirect_uri, code_challenge, state);

  if (cf.load(std::memory_order_acquire)) {
    comm_close_sock(listen_sock);
    if (out_error) *out_error = "Sign-in canceled";
    return false;
  }

  const bool launched = open_browser_override ? open_browser_override(auth_url)
                                              : detail::platform_open_browser(auth_url);
  if (!launched) {
    comm_close_sock(listen_sock);
    if (out_error) *out_error = "Could not open browser";
    return false;
  }

  std::string cb_code, cb_state, cb_err;
  bool received = false;
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(std::max(1, timeout_sec));
  while (!cf.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline) {
    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET(listen_sock, &rfds);
    timeval tv{0, 50000};
    if (::select(static_cast<int>(listen_sock + 1), &rfds, nullptr, nullptr, &tv) <= 0) continue;

    SocketHandle client_sock = ::accept(listen_sock, nullptr, nullptr);
    if (client_sock == kInvalidSock) continue;
    comm_set_nonblocking(client_sock, true);

    // Poll client socket with bounded wait (max 3s) so speculative browser preconnects cannot hang login.
    char req_buf[4096]{};
    int nr = 0;
    const auto client_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (!cf.load(std::memory_order_acquire) &&
           std::chrono::steady_clock::now() < client_deadline) {
      fd_set crfds;
      FD_ZERO(&crfds);
      FD_SET(client_sock, &crfds);
      timeval ctv{0, 50000};
      const int sel = ::select(static_cast<int>(client_sock + 1), &crfds, nullptr, nullptr, &ctv);
      if (sel > 0) {
        nr = static_cast<int>(::recv(client_sock, req_buf, sizeof(req_buf) - 1u, 0));
        break;
      }
      if (sel < 0) break;
    }
    if (nr <= 0) {
      comm_close_sock(client_sock);
      continue;
    }
    const std::string req_str(req_buf, static_cast<size_t>(nr));
    const size_t line_end = req_str.find("\r\n");
    const std::string req_line =
        (line_end == std::string::npos) ? req_str : req_str.substr(0, line_end);
    const size_t sp1 = req_line.find(' ');
    const size_t sp2 = (sp1 == std::string::npos) ? std::string::npos : req_line.find(' ', sp1 + 1);
    const std::string target = (sp1 != std::string::npos && sp2 != std::string::npos)
                                   ? req_line.substr(sp1 + 1, sp2 - sp1 - 1)
                                   : "/";
    // Only process /callback; return 404 and keep waiting on favicon/apple-touch-icon/probe requests.
    const bool is_callback =
        (target == "/callback") || (target.rfind("/callback?", 0) == 0);
    if (!is_callback) {
      const char* nf = "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
      ::send(client_sock, nf, static_cast<int>(std::strlen(nf)), 0);
      comm_close_sock(client_sock);
      continue;
    }

    const size_t qm = target.find('?');
    if (qm != std::string::npos) {
      parse_cb_query(target.substr(qm + 1), cb_code, cb_state, cb_err);
    }
    received = true;
    std::string reply;
    if (!cb_err.empty()) {
      reply = build_loopback_reply_html("Sign-in Canceled", "Return to NamStage to retry.");
    } else if (cb_state != state || cb_code.empty()) {
      reply = build_loopback_reply_html("Security Check Failed",
                                        "Return to NamStage and try signing in again.");
    } else {
      reply = build_loopback_reply_html("Signed in to NamStage",
                                        "You can close this tab and return to NamStage.");
    }
    ::send(client_sock, reply.data(), static_cast<int>(reply.size()), 0);
    comm_close_sock(client_sock);
    if (!open_browser_override) {
      detail::platform_bring_app_to_front();
    }
    break;
  }
  comm_close_sock(listen_sock);

  if (cf.load(std::memory_order_acquire)) {
    if (out_error) *out_error = "Sign-in canceled";
    return false;
  }
  if (!received) {
    if (out_error) *out_error = "Sign-in timed out";
    return false;
  }
  if (!cb_err.empty()) {
    if (out_error) *out_error = cb_err;
    return false;
  }
  if (cb_state != state || cb_code.empty()) {
    if (out_error) *out_error = "Security check failed";
    return false;
  }

  const nlohmann::json body_j = {
      {"code", cb_code},
      {"code_verifier", code_verifier},
      {"redirect_uri", redirect_uri},
  };
  const auto tok_resp = do_http("POST", endpoints.api_origin + "/v1/auth/token", {},
                                "application/json", body_j.dump(), &cf, http_override);
  if (!tok_resp.error.empty() || tok_resp.status_code < 200 || tok_resp.status_code >= 300) {
    if (out_error) *out_error = extract_api_error(tok_resp, "Token exchange failed");
    return false;
  }
  const auto tj = nlohmann::json::parse(tok_resp.body.begin(), tok_resp.body.end(), nullptr, false);
  if (!tj.is_object() || !tj.contains("access_token") || !tj["access_token"].is_string()) {
    if (out_error) *out_error = "Missing access token";
    return false;
  }
  out_session.access_token = tj.value("access_token", std::string());
  out_session.refresh_token = tj.value("refresh_token", std::string());
  out_session.expires_at_unix = unix_now() + std::max<int64_t>(60, tj.value("expires_in", int64_t{900}));
  if (tj.contains("user") && tj["user"].is_object()) {
    parse_user_fields(tj["user"], out_session);
  }
  if (!session_file.empty()) {
    save_session(session_file, out_session);
  }
  return true;
}

bool CommunityClient::refresh_access_token(const CommunityEndpoints& endpoints,
                                           CommunityAuthSession& session,
                                           std::string* out_error,
                                           const std::atomic<bool>* cancel_flag,
                                           const CommunityHttpFn& http_override,
                                           int* out_status_code) {
  if (out_status_code) *out_status_code = 0;
  if (session.refresh_token.empty()) {
    if (out_error) *out_error = "No refresh token available";
    return false;
  }
  const nlohmann::json body = {{"refresh_token", session.refresh_token}};
  const auto resp = do_http("POST", endpoints.api_origin + "/v1/auth/refresh", {},
                            "application/json", body.dump(), cancel_flag, http_override);
  if (out_status_code) *out_status_code = resp.status_code;
  if (!resp.error.empty() || resp.status_code < 200 || resp.status_code >= 300) {
    if (out_error) *out_error = extract_api_error(resp, "Session expired");
    return false;
  }
  const auto j = nlohmann::json::parse(resp.body.begin(), resp.body.end(), nullptr, false);
  if (!j.is_object() || !j.contains("access_token") || !j["access_token"].is_string()) {
    if (out_error) *out_error = "Invalid refresh response";
    return false;
  }
  session.access_token = j.value("access_token", std::string());
  session.refresh_token = j.value("refresh_token", session.refresh_token);
  session.expires_at_unix = unix_now() + std::max<int64_t>(60, j.value("expires_in", int64_t{900}));
  if (j.contains("user") && j["user"].is_object()) {
    parse_user_fields(j["user"], session);
  }
  return true;
}

bool CommunityClient::logout(const CommunityEndpoints& endpoints,
                             const std::string& refresh_token,
                             const std::atomic<bool>* cancel_flag,
                             const CommunityHttpFn& http_override) {
  if (refresh_token.empty()) return true;
  const nlohmann::json body = {{"refresh_token", refresh_token}};
  const auto resp = do_http("POST", endpoints.api_origin + "/v1/auth/logout", {},
                            "application/json", body.dump(), cancel_flag, http_override);
  return resp.status_code >= 200 && resp.status_code < 300;
}

bool CommunityClient::fetch_me(const CommunityEndpoints& endpoints,
                               CommunityAuthSession& session,
                               std::string* out_error,
                               const std::atomic<bool>* cancel_flag,
                               const CommunityHttpFn& http_override,
                               int* out_status_code) {
  if (out_status_code) *out_status_code = 0;
  const auto resp = do_http("GET", endpoints.api_origin + "/v1/me", session.access_token, {}, {},
                            cancel_flag, http_override);
  if (out_status_code) *out_status_code = resp.status_code;
  if (!resp.error.empty() || resp.status_code < 200 || resp.status_code >= 300) {
    if (out_error) *out_error = extract_api_error(resp, "Could not fetch profile");
    return false;
  }
  const auto j = nlohmann::json::parse(resp.body.begin(), resp.body.end(), nullptr, false);
  if (!j.is_object() || !j.contains("user")) {
    if (out_error) *out_error = "Invalid profile response";
    return false;
  }
  parse_user_fields(j["user"], session);
  return true;
}

CommunityFeedPage CommunityClient::fetch_rigs(const CommunityEndpoints& endpoints,
                                              const std::string& access_token,
                                              const CommunityFeedQuery& query,
                                              const std::atomic<bool>* cancel_flag,
                                              const CommunityHttpFn& http_override) {
  CommunityFeedPage out{};
  out.page = std::max(1, query.page);
  out.page_size = std::clamp(query.page_size, 1, 60);
  std::ostringstream url;
  url << endpoints.api_origin << "/v1/rigs?page=" << out.page << "&page_size=" << out.page_size
      << "&sort=" << url_encode(query.sort.empty() ? "popular" : query.sort)
      << "&native_only=" << (query.native_only ? "1" : "0");
  if (!query.category.empty()) url << "&cat=" << url_encode(query.category);
  if (!query.query.empty()) url << "&q=" << url_encode(query.query);
  if (!query.author.empty()) url << "&author=" << url_encode(query.author);
  if (query.fav_only) url << "&fav=1";
  if (!query.compat.empty()) url << "&compat=" << url_encode(query.compat);
  if (!query.rig_type.empty()) url << "&type=" << url_encode(query.rig_type);
  if (query.verified_only) url << "&verified=1";
  if (query.featured_only) url << "&featured=1";
  if (query.private_scope) url << "&scope=private";
  if (!query.tags.empty()) {
    std::string joined;
    for (size_t i = 0; i < query.tags.size(); ++i) {
      if (i > 0) joined += ",";
      joined += query.tags[i];
    }
    url << "&tag=" << url_encode(joined);
  }

  const auto resp = do_http("GET", url.str(), access_token, {}, {}, cancel_flag, http_override);
  out.status_code = resp.status_code;
  if (!resp.error.empty() || resp.status_code < 200 || resp.status_code >= 300) {
    out.error = extract_api_error(resp, "Could not load Community rigs");
    return out;
  }
  const auto j = nlohmann::json::parse(resp.body.begin(), resp.body.end(), nullptr, false);
  if (!j.is_object()) {
    out.error = "Invalid Community feed response";
    return out;
  }
  out.page = j.value("page", out.page);
  out.page_size = j.value("page_size", out.page_size);
  out.total = j.value("total", 0);
  out.has_more = j.value("has_more", false);
  if (j.contains("items") && j["items"].is_array()) {
    for (const auto& el : j["items"]) {
      out.items.push_back(parse_rig_item(el));
    }
  }
  return out;
}

bool CommunityClient::fetch_rig_detail(const CommunityEndpoints& endpoints,
                                       const std::string& access_token,
                                       const std::string& id_or_slug,
                                       CommunityRigItem& out_rig,
                                       std::string* out_error,
                                       const std::atomic<bool>* cancel_flag,
                                       const CommunityHttpFn& http_override,
                                       int* out_status_code) {
  if (out_status_code) *out_status_code = 0;
  out_rig = CommunityRigItem{};
  const auto resp = do_http("GET", endpoints.api_origin + "/v1/rigs/" + url_encode(id_or_slug),
                            access_token, {}, {}, cancel_flag, http_override);
  if (out_status_code) *out_status_code = resp.status_code;
  if (!resp.error.empty() || resp.status_code < 200 || resp.status_code >= 300) {
    if (out_error) *out_error = extract_api_error(resp, "Rig not found");
    return false;
  }
  const auto j = nlohmann::json::parse(resp.body.begin(), resp.body.end(), nullptr, false);
  if (!j.is_object() || !j.contains("rig")) {
    if (out_error) *out_error = "Invalid rig response";
    return false;
  }
  out_rig = parse_rig_item(j["rig"]);
  return !out_rig.id.empty();
}

bool CommunityClient::publish_rig(const CommunityEndpoints& endpoints,
                                  const std::string& access_token,
                                  const CommunityPublishRequest& req,
                                  CommunityRigItem& out_rig,
                                  std::string* out_error,
                                  const std::atomic<bool>* cancel_flag,
                                  const CommunityHttpFn& http_override,
                                  int* out_status_code) {
  if (out_status_code) *out_status_code = 0;
  out_rig = CommunityRigItem{};
  if (req.title.size() < 3u || req.title.size() > 60u) {
    if (out_error) *out_error = "Title must be 3 to 60 characters.";
    return false;
  }
  if (!req.inspection.sanitized_preset_json.is_object() ||
      req.inspection.sanitized_preset_json.empty()) {
    if (out_error) *out_error = "Preset state is empty.";
    return false;
  }
  if (!req.is_private && !req.inspection.can_publish()) {
    if (out_error) {
      *out_error =
          "For safety and copyright, Community rigs only allow NamStage factory assets and "
          "TONE3000 captures. Replace or remove " +
          req.inspection.blocked_custom_files.front() + " to publish.";
    }
    return false;
  }
  nlohmann::json preset_payload = req.inspection.sanitized_preset_json;
  preset_payload["active_preset_name"] = req.title;
  preset_payload["active_preset_folder"] = category_to_folder(req.category);
  nlohmann::json t3k_arr = nlohmann::json::array();
  for (const auto& r : req.inspection.tone3000_refs) {
    t3k_arr.push_back({
        {"tone_id", r.tone_id.substr(0, 80)},
        {"variant_id", r.variant_id.substr(0, 80)},
        {"title", r.title.substr(0, 120)},
        {"creator", r.creator.substr(0, 80)},
        {"gear", r.gear.substr(0, 120)},
        {"format", r.format.substr(0, 40)},
    });
  }
  nlohmann::json ext_arr = nlohmann::json::array();
  for (const auto& e : req.inspection.external_plugins) {
    ext_arr.push_back({
        {"format", e.format},
        {"name", e.name.substr(0, 100)},
        {"vendor", e.vendor.substr(0, 100)},
        {"uid", e.uid.substr(0, 120)},
    });
  }
  nlohmann::json tags_arr = nlohmann::json::array();
  for (const auto& t : req.tags) {
    if (!t.empty()) tags_arr.push_back(t);
    if (tags_arr.size() >= 3u) break;
  }

  Tone3000HttpResponse resp{};
  if (req.is_private) {
    const std::string boundary = "----NamStagePrivateRigBoundary9f3a7c2e";
    std::string mp;
    mp.reserve(req.board_png_bytes.size() + req.rig_bundle_bytes.size() + 32768u);
    auto add_field = [&](const std::string& name, const std::string& value) {
      mp += "--" + boundary + "\r\n";
      mp += "Content-Disposition: form-data; name=\"" + name + "\"\r\n\r\n";
      mp += value + "\r\n";
    };
    auto add_file = [&](const std::string& name, const std::string& filename,
                        const std::string& mime, const std::vector<uint8_t>& bytes) {
      mp += "--" + boundary + "\r\n";
      mp += "Content-Disposition: form-data; name=\"" + name + "\"; filename=\"" + filename +
            "\"\r\n";
      mp += "Content-Type: " + mime + "\r\n\r\n";
      mp.append(reinterpret_cast<const char*>(bytes.data()), bytes.size());
      mp += "\r\n";
    };
    add_field("title", req.title);
    add_field("category", req.category);
    add_field("note", req.note);
    add_field("gear_meta", req.gear_meta);
    add_field("visibility", "private");
    add_field("tags", tags_arr.dump());
    add_field("namstage_min_version", req.namstage_min_version);
    add_field("preset_json", preset_payload.dump());
    add_field("tone3000_refs", t3k_arr.dump());
    add_field("external_plugins", ext_arr.dump());
    if (!req.board_png_bytes.empty()) {
      add_file("board_image", "board.png", "image/png", req.board_png_bytes);
    }
    if (!req.rig_bundle_bytes.empty()) {
      add_file("rig_bundle", "rig.namrig", "application/zip", req.rig_bundle_bytes);
    }
    mp += "--" + boundary + "--\r\n";
    resp = do_http("POST", endpoints.api_origin + "/v1/rigs", access_token,
                   "multipart/form-data; boundary=" + boundary, mp, cancel_flag, http_override);
  } else {
    nlohmann::json payload = {
        {"title", req.title},
        {"category", req.category},
        {"note", req.note},
        {"gear_meta", req.gear_meta},
        {"tags", std::move(tags_arr)},
        {"namstage_min_version", req.namstage_min_version},
        {"preset_json", std::move(preset_payload)},
        {"tone3000_refs", std::move(t3k_arr)},
        {"external_plugins", std::move(ext_arr)},
    };
    if (!req.board_png_bytes.empty()) {
      payload["board_image_png_b64"] = base64_encode(req.board_png_bytes);
    }
    resp = do_http("POST", endpoints.api_origin + "/v1/rigs", access_token,
                   "application/json", payload.dump(), cancel_flag, http_override);
  }
  if (out_status_code) *out_status_code = resp.status_code;
  if (!resp.error.empty() || resp.status_code < 200 || resp.status_code >= 300) {
    if (out_error) *out_error = extract_api_error(resp, "Could not publish rig");
    return false;
  }
  const auto j = nlohmann::json::parse(resp.body.begin(), resp.body.end(), nullptr, false);
  if (!j.is_object() || !j.contains("rig")) {
    if (out_error) *out_error = "Invalid publish response";
    return false;
  }
  out_rig = parse_rig_item(j["rig"]);
  return !out_rig.id.empty();
}

bool CommunityClient::update_rig(const CommunityEndpoints& endpoints,
                                 const std::string& access_token,
                                 const std::string& rig_id,
                                 const std::string& title,
                                 const std::string& category,
                                 const std::string& note,
                                 const std::string& gear_meta,
                                 const std::vector<std::string>& tags,
                                 const std::vector<uint8_t>& board_png_bytes,
                                 CommunityRigItem& out_rig,
                                 std::string* out_error,
                                 const std::atomic<bool>* cancel_flag,
                                 const CommunityHttpFn& http_override,
                                 int* out_status_code) {
  if (out_status_code) *out_status_code = 0;
  if (!is_valid_rig_id(rig_id) || access_token.empty()) {
    if (out_error) *out_error = "Invalid rig update request.";
    return false;
  }
  if (title.size() < 3u || title.size() > 60u) {
    if (out_error) *out_error = "Title must be 3 to 60 characters.";
    return false;
  }
  nlohmann::json tags_arr = nlohmann::json::array();
  for (const auto& t : tags) {
    if (!t.empty()) tags_arr.push_back(t);
    if (tags_arr.size() >= 3u) break;
  }
  nlohmann::json payload = {
      {"title", title},
      {"category", category.empty() ? "dist" : category},
      {"note", note},
      {"gear_meta", gear_meta},
      {"tags", std::move(tags_arr)},
  };
  if (!board_png_bytes.empty()) {
    payload["board_image_png_b64"] = base64_encode(board_png_bytes);
  }
  const auto resp = do_http("PATCH", endpoints.api_origin + "/v1/rigs/" + url_encode(rig_id),
                            access_token, "application/json", payload.dump(), cancel_flag,
                            http_override);
  if (out_status_code) *out_status_code = resp.status_code;
  if (!resp.error.empty() || resp.status_code < 200 || resp.status_code >= 300) {
    if (out_error) *out_error = extract_api_error(resp, "Could not update rig");
    return false;
  }
  const auto j = nlohmann::json::parse(resp.body.begin(), resp.body.end(), nullptr, false);
  if (!j.is_object() || !j.contains("rig")) {
    if (out_error) *out_error = "Invalid update response";
    return false;
  }
  out_rig = parse_rig_item(j["rig"]);
  return !out_rig.id.empty();
}

bool CommunityClient::download_rig_bundle(const CommunityEndpoints& endpoints,
                                          const std::string& access_token,
                                          const std::string& rig_id,
                                          const std::filesystem::path& dest_path,
                                          std::string* out_error,
                                          const std::atomic<bool>* cancel_flag,
                                          const CommunityHttpFn& http_override,
                                          int* out_status_code) {
  if (out_status_code) *out_status_code = 0;
  if (!is_valid_rig_id(rig_id) || access_token.empty()) {
    if (out_error) *out_error = "Invalid private rig request.";
    return false;
  }
  const auto resp = do_http("GET",
                            endpoints.api_origin + "/v1/rigs/" + url_encode(rig_id) + "/bundle",
                            access_token, {}, {}, cancel_flag, http_override);
  if (out_status_code) *out_status_code = resp.status_code;
  if (!resp.error.empty() || resp.status_code < 200 || resp.status_code >= 300) {
    if (out_error) *out_error = extract_api_error(resp, "Could not download private rig bundle");
    return false;
  }
  if (resp.body.size() < 22u || resp.body[0] != 'P' || resp.body[1] != 'K') {
    if (out_error) *out_error = "Downloaded rig bundle is invalid.";
    return false;
  }
  std::error_code ec;
  if (dest_path.has_parent_path()) {
    std::filesystem::create_directories(dest_path.parent_path(), ec);
  }
  std::ofstream ofs(dest_path, std::ios::binary | std::ios::trunc);
  if (!ofs) {
    if (out_error) *out_error = "Could not write rig bundle file.";
    return false;
  }
  ofs.write(reinterpret_cast<const char*>(resp.body.data()),
            static_cast<std::streamsize>(resp.body.size()));
  ofs.close();
  if (!ofs) {
    std::filesystem::remove(dest_path, ec);
    if (out_error) *out_error = "Failed writing rig bundle file.";
    return false;
  }
  return true;
}

bool CommunityClient::create_circle_invite(const CommunityEndpoints& endpoints,
                                           const std::string& access_token,
                                           const std::string& note,
                                           int max_uses,
                                           int expires_days,
                                           std::string& out_invite_url,
                                           std::string* out_error,
                                           const std::atomic<bool>* cancel_flag,
                                           const CommunityHttpFn& http_override,
                                           int* out_status_code) {
  out_invite_url.clear();
  if (out_status_code) *out_status_code = 0;
  const nlohmann::json body = {
      {"note", note},
      {"max_uses", std::clamp(max_uses, 1, 20)},
      {"expires_days", std::clamp(expires_days, 1, 30)},
  };
  const auto resp = do_http("POST", endpoints.api_origin + "/v1/admin/circle/invites", access_token,
                            "application/json", body.dump(), cancel_flag, http_override);
  if (out_status_code) *out_status_code = resp.status_code;
  if (!resp.error.empty() || resp.status_code < 200 || resp.status_code >= 300) {
    if (out_error) *out_error = extract_api_error(resp, "Could not create invite link");
    return false;
  }
  const auto j = nlohmann::json::parse(resp.body.begin(), resp.body.end(), nullptr, false);
  if (!j.is_object()) {
    if (out_error) *out_error = "Invalid invite response";
    return false;
  }
  out_invite_url = j.value("invite_url", std::string());
  return !out_invite_url.empty();
}

bool CommunityClient::delete_rig(const CommunityEndpoints& endpoints,
                                 const std::string& access_token,
                                 const std::string& rig_id,
                                 std::string* out_error,
                                 const std::atomic<bool>* cancel_flag,
                                 const CommunityHttpFn& http_override,
                                 int* out_status_code) {
  if (out_status_code) *out_status_code = 0;
  const auto resp = do_http("DELETE", endpoints.api_origin + "/v1/rigs/" + url_encode(rig_id),
                            access_token, {}, {}, cancel_flag, http_override);
  if (out_status_code) *out_status_code = resp.status_code;
  if (!resp.error.empty() || resp.status_code < 200 || resp.status_code >= 300) {
    if (out_error) *out_error = extract_api_error(resp, "Could not delete rig");
    return false;
  }
  return true;
}

bool CommunityClient::record_download(const CommunityEndpoints& endpoints,
                                      const std::string& access_token,
                                      const std::string& rig_id,
                                      int* out_downloads_count,
                                      const std::atomic<bool>* cancel_flag,
                                      const CommunityHttpFn& http_override) {
  const auto resp =
      do_http("POST", endpoints.api_origin + "/v1/rigs/" + url_encode(rig_id) + "/download",
              access_token, "application/json", "{}", cancel_flag, http_override);
  if (resp.status_code < 200 || resp.status_code >= 300) return false;
  if (out_downloads_count) {
    const auto j = nlohmann::json::parse(resp.body.begin(), resp.body.end(), nullptr, false);
    if (j.is_object() && j.contains("downloads_count")) {
      *out_downloads_count = j.value("downloads_count", *out_downloads_count);
    }
  }
  return true;
}

bool CommunityClient::set_favorite(const CommunityEndpoints& endpoints,
                                   const std::string& access_token,
                                   const std::string& rig_id,
                                   bool favorite,
                                   int* out_favorites_count,
                                   std::string* out_error,
                                   const std::atomic<bool>* cancel_flag,
                                   const CommunityHttpFn& http_override,
                                   int* out_status_code) {
  if (out_status_code) *out_status_code = 0;
  const auto resp = do_http(favorite ? "PUT" : "DELETE",
                            endpoints.api_origin + "/v1/rigs/" + url_encode(rig_id) + "/favorite",
                            access_token, {}, {}, cancel_flag, http_override);
  if (out_status_code) *out_status_code = resp.status_code;
  if (!resp.error.empty() || resp.status_code < 200 || resp.status_code >= 300) {
    if (out_error) *out_error = extract_api_error(resp, "Could not update favorite");
    return false;
  }
  if (out_favorites_count) {
    const auto j = nlohmann::json::parse(resp.body.begin(), resp.body.end(), nullptr, false);
    if (j.is_object() && j.contains("favorites_count")) {
      *out_favorites_count = j.value("favorites_count", *out_favorites_count);
    }
  }
  return true;
}

bool CommunityClient::report_rig(const CommunityEndpoints& endpoints,
                                 const std::string& access_token,
                                 const std::string& rig_id,
                                 const std::string& reason,
                                 std::string* out_error,
                                 const std::atomic<bool>* cancel_flag,
                                 const CommunityHttpFn& http_override,
                                 int* out_status_code) {
  if (out_status_code) *out_status_code = 0;
  const nlohmann::json body = {{"reason", reason}};
  const auto resp =
      do_http("POST", endpoints.api_origin + "/v1/rigs/" + url_encode(rig_id) + "/report",
              access_token, "application/json", body.dump(), cancel_flag, http_override);
  if (out_status_code) *out_status_code = resp.status_code;
  if (!resp.error.empty() || resp.status_code < 200 || resp.status_code >= 300) {
    if (out_error) *out_error = extract_api_error(resp, "Could not submit report");
    return false;
  }
  return true;
}

bool CommunityClient::fetch_user_profile(const CommunityEndpoints& endpoints,
                                         const std::string& access_token,
                                         const std::string& handle,
                                         int page,
                                         int page_size,
                                         CommunityUserProfile& out_profile,
                                         std::string* out_error,
                                         const std::atomic<bool>* cancel_flag,
                                         const CommunityHttpFn& http_override,
                                         int* out_status_code) {
  if (out_status_code) *out_status_code = 0;
  out_profile = CommunityUserProfile{};
  std::ostringstream url;
  url << endpoints.api_origin << "/v1/users/" << url_encode(handle) << "?page=" << std::max(1, page)
      << "&page_size=" << std::clamp(page_size, 1, 60);
  const auto resp = do_http("GET", url.str(), access_token, {}, {}, cancel_flag, http_override);
  if (out_status_code) *out_status_code = resp.status_code;
  if (!resp.error.empty() || resp.status_code < 200 || resp.status_code >= 300) {
    if (out_error) *out_error = extract_api_error(resp, "Profile not found");
    return false;
  }
  const auto j = nlohmann::json::parse(resp.body.begin(), resp.body.end(), nullptr, false);
  if (!j.is_object() || !j.contains("user") || !j["user"].is_object()) {
    if (out_error) *out_error = "Invalid profile response";
    return false;
  }
  const auto& u = j["user"];
  out_profile.id = u.value("id", std::string());
  out_profile.handle = u.value("handle", std::string());
  out_profile.display_name = u.value("display_name", std::string());
  out_profile.avatar_url = u.value("avatar_url", std::string());
  out_profile.bio = u.value("bio", std::string());
  out_profile.website_url = u.value("website_url", std::string());
  out_profile.youtube_url = u.value("youtube_url", std::string());
  out_profile.instagram_url = u.value("instagram_url", std::string());
  out_profile.is_verified = u.value("is_verified", false);
  if (j.contains("stats") && j["stats"].is_object()) {
    out_profile.rigs_count = j["stats"].value("rigs_count", 0);
    out_profile.total_downloads = j["stats"].value("total_downloads", 0);
    out_profile.total_favorites = j["stats"].value("total_favorites", 0);
  }
  if (j.contains("rigs") && j["rigs"].is_object()) {
    const auto& rj = j["rigs"];
    out_profile.rigs.page = rj.value("page", page);
    out_profile.rigs.page_size = rj.value("page_size", page_size);
    out_profile.rigs.total = rj.value("total", 0);
    out_profile.rigs.has_more = rj.value("has_more", false);
    if (rj.contains("items") && rj["items"].is_array()) {
      for (const auto& el : rj["items"]) {
        out_profile.rigs.items.push_back(parse_rig_item(el));
      }
    }
  }
  return true;
}

bool CommunityClient::download_avatar_to_cache(const std::string& avatar_url,
                                               const std::filesystem::path& cache_dir,
                                               std::filesystem::path& out_path,
                                               const std::atomic<bool>* cancel_flag,
                                               const CommunityHttpFn& http_override) {
  out_path.clear();
  if (avatar_url.empty()) return false;
  const bool is_local_test = (avatar_url.rfind("http://127.0.0.1:", 0) == 0) ||
                             (avatar_url.rfind("http://127.0.0.1/", 0) == 0);
  bool is_trusted_host = is_local_test;
  if (!is_trusted_host && avatar_url.rfind("https://", 0) == 0) {
    const size_t host_start = 8;
    const size_t host_end = avatar_url.find_first_of("/?#", host_start);
    std::string authority = ascii_lower(
        avatar_url.substr(host_start, host_end == std::string::npos ? std::string::npos
                                                                     : host_end - host_start));
    // Reject userinfo (@) to prevent https://api.namstage.com@evil.com spoofing
    if (authority.find('@') == std::string::npos) {
      const size_t colon = authority.find(':');
      const std::string host = (colon == std::string::npos) ? authority : authority.substr(0, colon);
      if (host == "api.namstage.com" || host == "lh3.googleusercontent.com" ||
          (host.size() > 22 &&
           host.compare(host.size() - 22, 22, ".googleusercontent.com") == 0)) {
        is_trusted_host = true;
      }
    }
  }
  if (!is_trusted_host) return false;
  uint64_t h = 14695981039346656037ull;
  for (unsigned char c : avatar_url) {
    h ^= c;
    h *= 1099511628211ull;
  }
  char fname[32];
  std::snprintf(fname, sizeof(fname), "%016llx.png", static_cast<unsigned long long>(h));
  std::error_code ec;
  std::filesystem::create_directories(cache_dir, ec);
  const auto target = cache_dir / fname;
  if (std::filesystem::exists(target, ec) && std::filesystem::file_size(target, ec) > 45u) {
    out_path = target;
    return true;
  }
  const auto resp = do_http("GET", avatar_url, {}, {}, {}, cancel_flag, http_override);
  if (!resp.error.empty() || resp.status_code < 200 || resp.status_code >= 300 ||
      resp.body.empty() || resp.body.size() > 1024u * 1024u) {
    return false;
  }
  std::vector<uint8_t> final_png;
  std::vector<uint8_t> raw_bytes(resp.body.begin(), resp.body.end());
  const bool is_png = raw_bytes.size() >= 45 && raw_bytes[0] == 0x89 && raw_bytes[1] == 0x50 &&
                      raw_bytes[2] == 0x4E && raw_bytes[3] == 0x47 && raw_bytes[4] == 0x0D &&
                      raw_bytes[5] == 0x0A && raw_bytes[6] == 0x1A && raw_bytes[7] == 0x0A;
  if (is_png) {
    final_png = std::move(raw_bytes);
  } else if (detail::platform_transcode_image_to_png(raw_bytes, final_png) &&
             final_png.size() >= 45 && final_png[0] == 0x89 && final_png[1] == 0x50 &&
             final_png[2] == 0x4E && final_png[3] == 0x47) {
    // transcoded cleanly via native platform codec
  } else {
    return false;
  }
  static std::atomic<uint64_t> av_tmp_seq{0};
  const auto tmp =
      target.string() + ".tmp." + std::to_string(av_tmp_seq.fetch_add(1u, std::memory_order_relaxed));
  {
    std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
    if (!ofs) return false;
    ofs.write(reinterpret_cast<const char*>(final_png.data()),
              static_cast<std::streamsize>(final_png.size()));
    ofs.close();
    if (!ofs) {
      std::filesystem::remove(tmp, ec);
      return false;
    }
  }
  std::filesystem::rename(tmp, target, ec);
  if (ec) {
    std::filesystem::remove(tmp, ec);
    return false;
  }
  out_path = target;
  return true;
}

bool CommunityClient::upload_avatar_png(const CommunityEndpoints& endpoints,
                                        const std::string& access_token,
                                        const std::vector<uint8_t>& png_bytes,
                                        std::string& out_avatar_url,
                                        std::string* out_error,
                                        const std::atomic<bool>* cancel_flag,
                                        const CommunityHttpFn& http_override,
                                        int* out_status_code) {
  if (out_status_code) *out_status_code = 0;
  out_avatar_url.clear();
  if (access_token.empty()) {
    if (out_error) *out_error = "Sign in required.";
    return false;
  }
  if (png_bytes.size() < 45 || png_bytes.size() > 256u * 1024u) {
    if (out_error) *out_error = "Avatar PNG must be under 256 KB.";
    return false;
  }
  const nlohmann::json body = {{"avatar_png_base64", base64_encode(png_bytes)}};
  const auto resp = do_http("POST", endpoints.api_origin + "/v1/me/avatar", access_token,
                            "application/json", body.dump(), cancel_flag, http_override);
  if (out_status_code) *out_status_code = resp.status_code;
  if (!resp.error.empty() || resp.status_code < 200 || resp.status_code >= 300) {
    if (out_error) *out_error = extract_api_error(resp, "Could not upload avatar.");
    return false;
  }
  const auto j = nlohmann::json::parse(resp.body.begin(), resp.body.end(), nullptr, false);
  if (j.is_object() && j.contains("avatar_url") && j["avatar_url"].is_string()) {
    out_avatar_url = j["avatar_url"].get<std::string>();
    return true;
  }
  if (out_error) *out_error = "Invalid avatar upload response.";
  return false;
}

bool CommunityClient::update_profile(const CommunityEndpoints& endpoints,
                                     const std::string& access_token,
                                     const std::string& display_name,
                                     const std::string& bio,
                                     const std::string& website_url,
                                     const std::string& youtube_url,
                                     const std::string& instagram_url,
                                     CommunityAuthSession& in_out_session,
                                     std::string* out_error,
                                     const std::atomic<bool>* cancel_flag,
                                     const CommunityHttpFn& http_override,
                                     int* out_status_code) {
  if (out_status_code) *out_status_code = 0;
  if (access_token.empty()) {
    if (out_error) *out_error = "Sign in required.";
    return false;
  }
  const nlohmann::json body = {
      {"display_name", display_name},
      {"bio", bio},
      {"website_url", website_url},
      {"youtube_url", youtube_url},
      {"instagram_url", instagram_url},
  };
  const auto resp = do_http("PATCH", endpoints.api_origin + "/v1/me", access_token,
                            "application/json", body.dump(), cancel_flag, http_override);
  if (out_status_code) *out_status_code = resp.status_code;
  if (!resp.error.empty() || resp.status_code < 200 || resp.status_code >= 300) {
    if (out_error) *out_error = extract_api_error(resp, "Could not save profile.");
    return false;
  }
  const auto j = nlohmann::json::parse(resp.body.begin(), resp.body.end(), nullptr, false);
  if (j.is_object() && j.contains("user") && j["user"].is_object()) {
    parse_user_fields(j["user"], in_out_session);
    return true;
  }
  in_out_session.display_name = display_name;
  in_out_session.bio = bio;
  in_out_session.website_url = website_url;
  in_out_session.youtube_url = youtube_url;
  in_out_session.instagram_url = instagram_url;
  return true;
}

namespace {

CommunityAuthor parse_author_obj(const nlohmann::json& j) {
  CommunityAuthor a{};
  if (!j.is_object()) return a;
  a.id = j.value("id", std::string());
  a.handle = j.value("handle", std::string());
  a.display_name = j.value("display_name", std::string());
  a.avatar_url = j.value("avatar_url", std::string());
  a.is_verified = j.value("is_verified", false);
  return a;
}

CommunityCommentItem parse_comment_obj(const nlohmann::json& j) {
  CommunityCommentItem c{};
  if (!j.is_object()) return c;
  c.id = j.value("id", std::string());
  c.rig_id = j.value("rig_id", std::string());
  if (j.contains("parent_id") && j["parent_id"].is_string()) {
    c.parent_id = j["parent_id"].get<std::string>();
  }
  c.body = j.value("body", std::string());
  c.created_at = j.value("created_at", int64_t{0});
  if (j.contains("author") && j["author"].is_object()) {
    c.author = parse_author_obj(j["author"]);
  }
  if (j.contains("replies") && j["replies"].is_array()) {
    for (const auto& rep : j["replies"]) {
      if (rep.is_object()) c.replies.push_back(parse_comment_obj(rep));
    }
  }
  return c;
}

CommunityNotificationItem parse_notification_obj(const nlohmann::json& j) {
  CommunityNotificationItem n{};
  if (!j.is_object()) return n;
  n.id = j.value("id", std::string());
  n.type = j.value("type", std::string("comment"));
  n.rig_id = j.value("rig_id", std::string());
  n.rig_slug = j.value("rig_slug", std::string());
  n.rig_title = j.value("rig_title", std::string());
  n.rig_category = j.value("rig_category", std::string("dist"));
  n.rig_is_private = (j.value("rig_visibility", std::string("public")) == "private");
  n.comment_id = j.value("comment_id", std::string());
  n.comment_snippet = j.value("comment_snippet", std::string());
  n.is_read = j.value("is_read", false);
  n.created_at = j.value("created_at", int64_t{0});
  if (j.contains("actor") && j["actor"].is_object()) {
    n.actor = parse_author_obj(j["actor"]);
  }
  return n;
}

}  // namespace

bool CommunityClient::fetch_rig_comments(const CommunityEndpoints& endpoints,
                                         const std::string& access_token,
                                         const std::string& id_or_slug,
                                         std::vector<CommunityCommentItem>& out_comments,
                                         int* out_total,
                                         std::string* out_error,
                                         const std::atomic<bool>* cancel_flag,
                                         const CommunityHttpFn& http_override,
                                         int* out_status_code) {
  if (out_status_code) *out_status_code = 0;
  out_comments.clear();
  if (id_or_slug.empty()) {
    if (out_error) *out_error = "Invalid rig ID.";
    return false;
  }
  const std::string url =
      endpoints.api_origin + "/v1/rigs/" + url_encode(id_or_slug) + "/comments";
  const auto resp = do_http("GET", url, access_token, {}, {}, cancel_flag, http_override);
  if (out_status_code) *out_status_code = resp.status_code;
  if (!resp.error.empty() || resp.status_code < 200 || resp.status_code >= 300) {
    if (out_error) *out_error = extract_api_error(resp, "Could not load comments.");
    return false;
  }
  const auto j = nlohmann::json::parse(resp.body.begin(), resp.body.end(), nullptr, false);
  if (!j.is_object()) {
    if (out_error) *out_error = "Invalid comments response.";
    return false;
  }
  if (j.contains("items") && j["items"].is_array()) {
    for (const auto& item : j["items"]) {
      if (item.is_object()) out_comments.push_back(parse_comment_obj(item));
    }
  }
  if (out_total) {
    *out_total = j.value("total", static_cast<int>(out_comments.size()));
  }
  return true;
}

bool CommunityClient::post_rig_comment(const CommunityEndpoints& endpoints,
                                       const std::string& access_token,
                                       const std::string& id_or_slug,
                                       const std::string& body,
                                       const std::string& parent_id,
                                       CommunityCommentItem& out_comment,
                                       int* out_comments_count,
                                       std::string* out_error,
                                       const std::atomic<bool>* cancel_flag,
                                       const CommunityHttpFn& http_override,
                                       int* out_status_code) {
  if (out_status_code) *out_status_code = 0;
  out_comment = CommunityCommentItem{};
  if (access_token.empty()) {
    if (out_error) *out_error = "Sign in to comment.";
    return false;
  }
  nlohmann::json payload = {{"body", body}};
  if (!parent_id.empty()) {
    payload["parent_id"] = parent_id;
  }
  const std::string url =
      endpoints.api_origin + "/v1/rigs/" + url_encode(id_or_slug) + "/comments";
  const auto resp = do_http("POST", url, access_token, "application/json", payload.dump(),
                            cancel_flag, http_override);
  if (out_status_code) *out_status_code = resp.status_code;
  if (!resp.error.empty() || resp.status_code < 200 || resp.status_code >= 300) {
    if (out_error) *out_error = extract_api_error(resp, "Could not post comment.");
    return false;
  }
  const auto j = nlohmann::json::parse(resp.body.begin(), resp.body.end(), nullptr, false);
  if (!j.is_object() || !j.contains("comment") || !j["comment"].is_object()) {
    if (out_error) *out_error = "Invalid comment response.";
    return false;
  }
  out_comment = parse_comment_obj(j["comment"]);
  if (out_comments_count && j.contains("comments_count")) {
    *out_comments_count = j.value("comments_count", *out_comments_count);
  }
  return true;
}

bool CommunityClient::delete_rig_comment(const CommunityEndpoints& endpoints,
                                         const std::string& access_token,
                                         const std::string& id_or_slug,
                                         const std::string& comment_id,
                                         int* out_comments_count,
                                         std::string* out_error,
                                         const std::atomic<bool>* cancel_flag,
                                         const CommunityHttpFn& http_override,
                                         int* out_status_code) {
  if (out_status_code) *out_status_code = 0;
  if (access_token.empty()) {
    if (out_error) *out_error = "Sign in required.";
    return false;
  }
  const std::string url = endpoints.api_origin + "/v1/rigs/" + url_encode(id_or_slug) +
                          "/comments/" + url_encode(comment_id);
  const auto resp = do_http("DELETE", url, access_token, {}, {}, cancel_flag, http_override);
  if (out_status_code) *out_status_code = resp.status_code;
  if (!resp.error.empty() || resp.status_code < 200 || resp.status_code >= 300) {
    if (out_error) *out_error = extract_api_error(resp, "Could not delete comment.");
    return false;
  }
  const auto j = nlohmann::json::parse(resp.body.begin(), resp.body.end(), nullptr, false);
  if (out_comments_count && j.is_object() && j.contains("comments_count")) {
    *out_comments_count = j.value("comments_count", *out_comments_count);
  }
  return true;
}

bool CommunityClient::fetch_notifications(const CommunityEndpoints& endpoints,
                                          const std::string& access_token,
                                          std::vector<CommunityNotificationItem>& out_items,
                                          int* out_unread_count,
                                          std::string* out_error,
                                          const std::atomic<bool>* cancel_flag,
                                          const CommunityHttpFn& http_override,
                                          int* out_status_code) {
  if (out_status_code) *out_status_code = 0;
  out_items.clear();
  if (access_token.empty()) {
    if (out_unread_count) *out_unread_count = 0;
    return true;
  }
  const std::string url = endpoints.api_origin + "/v1/notifications?limit=30";
  const auto resp = do_http("GET", url, access_token, {}, {}, cancel_flag, http_override);
  if (out_status_code) *out_status_code = resp.status_code;
  if (!resp.error.empty() || resp.status_code < 200 || resp.status_code >= 300) {
    if (out_error) *out_error = extract_api_error(resp, "Could not load notifications.");
    return false;
  }
  const auto j = nlohmann::json::parse(resp.body.begin(), resp.body.end(), nullptr, false);
  if (!j.is_object()) {
    if (out_error) *out_error = "Invalid notifications response.";
    return false;
  }
  if (j.contains("items") && j["items"].is_array()) {
    for (const auto& item : j["items"]) {
      if (item.is_object()) out_items.push_back(parse_notification_obj(item));
    }
  }
  if (out_unread_count) {
    *out_unread_count = j.value("unread_count", 0);
  }
  return true;
}

bool CommunityClient::mark_notifications_read(const CommunityEndpoints& endpoints,
                                              const std::string& access_token,
                                              const std::string& notification_id,
                                              bool mark_all,
                                              int* out_unread_count,
                                              std::string* out_error,
                                              const std::atomic<bool>* cancel_flag,
                                              const CommunityHttpFn& http_override,
                                              int* out_status_code) {
  if (out_status_code) *out_status_code = 0;
  if (access_token.empty()) return false;
  nlohmann::json payload = mark_all ? nlohmann::json{{"all", true}}
                                    : nlohmann::json{{"id", notification_id}};
  const std::string url = endpoints.api_origin + "/v1/notifications/read";
  const auto resp = do_http("POST", url, access_token, "application/json", payload.dump(),
                            cancel_flag, http_override);
  if (out_status_code) *out_status_code = resp.status_code;
  if (!resp.error.empty() || resp.status_code < 200 || resp.status_code >= 300) {
    if (out_error) *out_error = extract_api_error(resp, "Could not update notifications.");
    return false;
  }
  const auto j = nlohmann::json::parse(resp.body.begin(), resp.body.end(), nullptr, false);
  if (out_unread_count && j.is_object() && j.contains("unread_count")) {
    *out_unread_count = j.value("unread_count", *out_unread_count);
  }
  return true;
}

}  // namespace rt_amp::assets
