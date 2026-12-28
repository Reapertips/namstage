#include "assets/CommunityClient.h"
#include "plugin/rt_amp_plugin.h"
#include "ui/UiState.h"

#include <nlohmann/json.hpp>

#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

using rt_amp::assets::CommunityAuthSession;
using rt_amp::assets::CommunityClient;
using rt_amp::assets::CommunityEndpoints;
using rt_amp::assets::CommunityFeedQuery;
using rt_amp::assets::CommunityHttpFn;
using rt_amp::assets::CommunityPublishRequest;
using rt_amp::assets::CommunityRigItem;
using rt_amp::assets::CommunityUserProfile;
using rt_amp::assets::Tone3000HttpResponse;

namespace {

int g_failures = 0;

#define CHECK(cond, msg)                                                                   \
  do {                                                                                     \
    if (!(cond)) {                                                                         \
      std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << " " << (msg) << "\n";       \
      ++g_failures;                                                                        \
    }                                                                                      \
  } while (0)

std::filesystem::path make_temp_dir(const std::string& tag) {
  const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
  const auto dir = std::filesystem::current_path() / ("_comm_test_" + tag + "_" + std::to_string(now));
  std::error_code ec;
  std::filesystem::create_directories(dir, ec);
  return dir;
}

void write_text_file(const std::filesystem::path& p, const std::string& text) {
  std::error_code ec;
  std::filesystem::create_directories(p.parent_path(), ec);
  std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
  ofs << text;
}

uint32_t read_be32(const uint8_t* p) {
  return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
         (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}

void test_publish_scanner_blocks_custom_and_rewrites_t3k() {
  const auto root = make_temp_dir("scanner");
  const auto t3k_nam = root / "TONE3000" / "Plexi68.nam";
  const auto t3k_meta = root / "TONE3000" / "Plexi68.nam.t3kmeta";
  const auto custom_nam = root / "NAMs" / "PaidCapture.nam";
  const auto custom_wav = root / "IRs" / "OwnhammerV30.wav";

  write_text_file(t3k_nam, "{}");
  write_text_file(t3k_meta,
                  R"({"source":"tone3000","tone_id":"42069","variant_id":"v2","title":"68 Plexi","creator":"toneguy","gear":"Marshall","format":"nam"})");
  write_text_file(custom_nam, "{}");
  write_text_file(custom_wav, "RIFF");

  // 1. Blocked custom files (.nam + .wav + chain_b + scene)
  nlohmann::json blocked = {
      {"nam_model_path", custom_nam.string()},
      {"cab_a_ir_path", custom_wav.string()},
      {"chain", nlohmann::json::array({{{"type", "nam_pedal"}, {"custom_path", "/Users/x/Fuzz.nam"}}})},
      {"chain_b", nlohmann::json::array({{{"type", "cab"}, {"custom_path", "/Users/x/SecretIR.wav"}}})},
      {"scenes", nlohmann::json::array({{{"custom_amp_nam_path", "/Users/x/SceneAmp.nam"}}})},
  };
  const auto res_bad = CommunityClient::inspect_rig_for_publish(blocked);
  CHECK(!res_bad.can_publish(), "Custom local files must block publishing");
  CHECK(res_bad.blocked_custom_files.size() == 5, "Expected 5 unique blocked custom filenames");

  // 2. Clean factory + TONE3000 + optional VST3 (with local path stripped + oversized state cleared)
  nlohmann::json good = {
      {"active_preset_id", "user:Distortion/Test"},
      {"preset_dirty", true},
      {"nam_model_path", t3k_nam.string()},
      {"cab_a_ir_path", "factory://irs/rt-v30-sm57"},
      {"chain",
       nlohmann::json::array({
           {{"type", "core"},
            {"amp", {{"type", "amp"}, {"enabled", true}, {"custom_path", t3k_nam.string()}}},
            {"cab", {{"type", "cab"}, {"enabled", true}, {"custom_path", "factory://irs/rt-v30-sm57"}}}},
           {{"type", "ext_fx"},
            {"enabled", true},
            {"ext_fx",
             {{"format", "vst3"},
              {"name", "Valhalla VintageVerb"},
              {"vendor", "Valhalla DSP"},
              {"uid", "VVV-123"},
              {"path", "/Library/Audio/Plug-Ins/VST3/ValhallaVintageVerb.vst3"},
              {"bundle_path", "/Library/Audio/Plug-Ins/VST3/ValhallaVintageVerb.vst3"},
              {"state_b64", std::string(70 * 1024, 'A')}}}},
       })},
  };
  const auto res_ok = CommunityClient::inspect_rig_for_publish(good);
  CHECK(res_ok.can_publish(), "Factory + TONE3000 + VST3 rig should be allowed");
  CHECK(res_ok.sanitized_preset_json["nam_model_path"] == "t3k://42069/v2",
        "TONE3000 file must rewrite to t3k://<tone_id>/<variant_id>");
  CHECK(res_ok.tone3000_refs.size() == 1, "Deduplicated TONE3000 ref count should be 1");
  CHECK(res_ok.tone3000_refs[0].title == "68 Plexi", "TONE3000 title should come from .t3kmeta");
  CHECK(res_ok.factory_assets.size() == 1, "Factory asset should be recorded");
  CHECK(res_ok.external_plugins.size() == 1, "External VST3 plugin metadata should be recorded");
  const auto& ef = res_ok.sanitized_preset_json["chain"][1]["ext_fx"];
  CHECK(ef["path"].get<std::string>().empty(), "ext_fx.path must be stripped");
  CHECK(!ef.contains("bundle_path"), "ext_fx.bundle_path must be erased");
  CHECK(ef["state_b64"].get<std::string>().empty(), "Oversized state_b64 >64KB must be cleared");
  CHECK(!res_ok.warnings.empty(), "Warning should explain cleared state_b64");

  // 3. Reverse lookup & URI remapping
  const std::string found = CommunityClient::find_local_t3k_asset(root, "42069", "v2");
  CHECK(found == t3k_nam.string(), "find_local_t3k_asset should resolve matching .t3kmeta");
  const auto uris = CommunityClient::collect_t3k_uris(res_ok.sanitized_preset_json);
  CHECK(uris.size() == 1 && uris[0].tone_id == "42069" && uris[0].variant_id == "v2",
        "collect_t3k_uris should find unique t3k:// reference");

  const auto remapped = CommunityClient::remap_t3k_uris(
      res_ok.sanitized_preset_json,
      [&](const std::string& tid, const std::string& vid) {
        return CommunityClient::find_local_t3k_asset(root, tid, vid);
      });
  CHECK(remapped["nam_model_path"] == t3k_nam.string(), "remap_t3k_uris must restore local path");

  const auto stripped = CommunityClient::remap_t3k_uris(
      res_ok.sanitized_preset_json,
      [](const std::string&, const std::string&) { return std::string(); });
  CHECK(stripped["nam_model_path"] == "", "Load-without-amp remap should clear missing t3k:// URI");

  std::error_code ec;
  std::filesystem::remove_all(root, ec);
}

void test_legacy_t3kmeta_model_id_fallback() {
  const auto root = make_temp_dir("legacy_meta");
  const auto nam = root / "TONE3000" / "LegacyAmp.nam";
  write_text_file(nam, "{}");
  write_text_file(root / "TONE3000" / "LegacyAmp.nam.t3kmeta",
                  R"({"source":"tone3000","tone_id":"777","model_id":"m9","title":"Legacy Amp"})");

  const auto res = CommunityClient::inspect_rig_for_publish({{"nam_model_path", nam.string()}});
  CHECK(res.can_publish(), "Legacy .t3kmeta with model_id must still be allowed");
  CHECK(res.sanitized_preset_json["nam_model_path"] == "t3k://777/m9",
        "model_id should act as variant_id fallback");
  CHECK(CommunityClient::find_local_t3k_asset(root, "777", "m9") == nam.string(),
        "Lookup should match legacy model_id");

  std::error_code ec;
  std::filesystem::remove_all(root, ec);
}

void test_board_png_renderer() {
  nlohmann::json preset = {
      {"chain",
       nlohmann::json::array({
           {{"type", "comp"}, {"enabled", true}},
           {{"type", "drive"}, {"enabled", true}},
           {{"type", "core"},
            {"amp", {{"type", "amp"}, {"enabled", true}}},
            {"cab", {{"type", "cab"}, {"enabled", true}}}},
           {{"type", "delay"}, {"enabled", false}},
           {{"type", "reverb"}, {"enabled", true}},
       })},
  };
  std::vector<uint8_t> png;
  std::string err;
  const bool ok =
      CommunityClient::render_rig_board_png(preset, "Tight 5150 Lead", "lead", png, &err);
  CHECK(ok, "render_rig_board_png should succeed: " + err);
  CHECK(png.size() >= 45 && png.size() <= rt_amp::assets::kCommunityMaxBoardPngBytes,
        "Rendered PNG size must be between 45 bytes and 512 KB");
  const uint8_t sig[8] = {0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A};
  CHECK(std::memcmp(png.data(), sig, 8) == 0, "PNG signature mismatch");
  CHECK(read_be32(png.data() + 16) == 640u, "PNG width must be 640");
  CHECK(read_be32(png.data() + 20) == 360u, "PNG height must be 360");
  const size_t iend = png.size() - 12;
  CHECK(read_be32(png.data() + iend) == 0u &&
            std::memcmp(png.data() + iend + 4, "IEND", 4) == 0,
        "PNG must end with IEND chunk");
}

void test_session_persistence_and_lru_cache() {
  const auto root = make_temp_dir("session");
  const auto sess_file = root / "community_session.json";

  CommunityAuthSession s{};
  s.access_token = "jwt-abc";
  s.refresh_token = "ref-xyz";
  s.handle = "alejandro";
  s.display_name = "Alejandro";
  s.is_verified = true;
  CHECK(CommunityClient::save_session(sess_file, s), "save_session should succeed");

  CommunityAuthSession loaded{};
  CHECK(CommunityClient::load_session(sess_file, loaded), "load_session should succeed");
  CHECK(loaded.access_token == "jwt-abc" && loaded.handle == "alejandro" && loaded.is_verified,
        "Loaded session fields mismatch");

#ifndef _WIN32
  const auto perms = std::filesystem::status(sess_file).permissions();
  CHECK((perms & std::filesystem::perms::group_read) == std::filesystem::perms::none &&
            (perms & std::filesystem::perms::others_read) == std::filesystem::perms::none,
        "Session file must be 0600 (not readable by group/others)");
#endif

  CommunityClient::clear_session(sess_file);
  CHECK(!std::filesystem::exists(sess_file), "clear_session should remove file");

  // LRU cache pruning
  const auto cache = root / "boards";
  std::filesystem::create_directories(cache);
  write_text_file(cache / "a.png", std::string(100, 'a'));
  std::filesystem::last_write_time(
      cache / "a.png",
      std::filesystem::file_time_type::clock::now() - std::chrono::seconds(60));
  write_text_file(cache / "b.png", std::string(100, 'b'));
  std::filesystem::last_write_time(
      cache / "b.png",
      std::filesystem::file_time_type::clock::now() - std::chrono::seconds(10));
  CommunityClient::prune_board_cache_lru(cache, 150);
  CHECK(!std::filesystem::exists(cache / "a.png"), "Oldest cache file should be evicted");
  CHECK(std::filesystem::exists(cache / "b.png"), "Newest cache file should stay");

  std::error_code ec;
  std::filesystem::remove_all(root, ec);
}

void test_http_api_client_guards_and_parsing() {
  int http_calls = 0;
  CommunityHttpFn mock = [&](const std::string& method, const std::string& url,
                             const std::string&, const std::string&,
                             const std::string&) -> Tone3000HttpResponse {
    ++http_calls;
    Tone3000HttpResponse r{};
    r.status_code = 200;
    std::string body = "{}";
    if (method == "GET" && url.find("/v1/rigs?") != std::string::npos) {
      body = R"({"items":[{"id":"rig-1","slug":"recto-tight","title":"Recto Tight","category":"dist","has_external_plugins":false,"downloads_count":12,"favorites_count":4,"author":{"id":"u1","handle":"alejandro","display_name":"Alejandro","is_verified":true}}],"page":1,"page_size":24,"total":1,"has_more":false})";
    } else if (method == "GET" && url.find("/v1/users/alejandro") != std::string::npos) {
      body = R"({"user":{"id":"u1","handle":"alejandro","display_name":"Alejandro","is_verified":true},"stats":{"rigs_count":1,"total_downloads":12,"total_favorites":4},"rigs":{"items":[],"page":1,"page_size":24,"total":0,"has_more":false}})";
    }
    r.body.assign(body.begin(), body.end());
    return r;
  };

  CommunityPublishRequest bad_req{};
  bad_req.title = "Blocked Rig";
  bad_req.inspection = CommunityClient::inspect_rig_for_publish(
      {{"nam_model_path", "/Users/me/PrivateAmp.nam"}});
  CommunityRigItem out_rig{};
  std::string err;
  CHECK(!CommunityClient::publish_rig(CommunityClient::default_endpoints(), "tok", bad_req,
                                      out_rig, &err, nullptr, mock),
        "publish_rig must refuse locally blocked custom assets before HTTP");
  CHECK(http_calls == 0, "Blocked publish must make 0 HTTP calls");
  CHECK(err.find("PrivateAmp.nam") != std::string::npos, "Error must name blocked file");

  const auto page = CommunityClient::fetch_rigs(CommunityClient::default_endpoints(), "",
                                                CommunityFeedQuery{}, nullptr, mock);
  CHECK(page.items.size() == 1 && page.items[0].slug == "recto-tight" &&
            page.items[0].author.is_verified,
        "fetch_rigs should parse Community rig feed");

  CommunityUserProfile prof{};
  CHECK(CommunityClient::fetch_user_profile(CommunityClient::default_endpoints(), "", "alejandro",
                                            1, 24, prof, &err, nullptr, mock),
        "fetch_user_profile should succeed");
  CHECK(prof.handle == "alejandro" && prof.total_downloads == 12,
        "fetch_user_profile should parse stats");
}

void test_plugin_audition_snapshot_restore_and_missing_vst3() {
  static const clap_host_t kHost = {
      CLAP_VERSION,
      nullptr,
      "TestHost",
      "Reapertips",
      "https://namstage.com",
      "1.0.0",
      [](const clap_host_t*, const char*) -> const void* { return nullptr; },
      [](const clap_host_t*) {},
      [](const clap_host_t*) {},
      [](const clap_host_t*) {},
  };
  const clap_plugin_t* plug = rt_amp::create_plugin(&kHost);
  CHECK(plug != nullptr, "create_plugin returned null");
  if (!plug) return;
  CHECK(plug->init(plug), "plugin init failed");
  auto* bridge = rt_amp::get_ui_bridge_for_test(plug);
  CHECK(bridge != nullptr, "get_ui_bridge_for_test returned null");
  if (!bridge) {
    plug->destroy(plug);
    return;
  }

  rt_amp::ui::UiSnapshot before{};
  bridge->read_snapshot(before);
  const std::string orig_name = before.active_preset_name;
  const std::string orig_id = before.active_preset_id;

  // Exit audition when not auditioning must be a safe no-op
  bridge->community_exit_audition();
  rt_amp::ui::UiSnapshot after_noop{};
  bridge->read_snapshot(after_noop);
  CHECK(!after_noop.community_auditioning, "Should not be auditioning");
  CHECK(after_noop.active_preset_name == orig_name && after_noop.active_preset_id == orig_id,
        "No-op exit must preserve active preset");

  // Trigger publish modal inspection on current clean factory rig -> must pass
  bridge->community_open_publish_modal();
  rt_amp::ui::UiSnapshot pub_snap{};
  bridge->read_snapshot(pub_snap);
  CHECK(pub_snap.community_publish_blocked_files.empty(),
        "Default factory rig should have zero blocked custom files");
  CHECK(pub_snap.community_publish_preview_png.size() > 45,
        "Opening publish modal should render a 640x360 PNG preview");

  // Dismiss modal
  bridge->community_set_modal(0);
  rt_amp::ui::UiSnapshot closed_snap{};
  bridge->read_snapshot(closed_snap);
  CHECK(closed_snap.community_modal == 0, "Closing modal should reset community_modal");

  // Deep link parser validation
  char slug[128]{};
  CHECK(rt_amp::parse_namstage_rig_deep_link("namstage://rig/5153-modern-djent", slug, sizeof(slug)) &&
            std::string(slug) == "5153-modern-djent",
        "Deep link should parse standard slug");
  CHECK(rt_amp::parse_namstage_rig_deep_link("NAMSTAGE://RIG/British-Plexi_74/?utm=web#top", slug,
                                             sizeof(slug)) &&
            std::string(slug) == "british-plexi_74",
        "Deep link should normalize case and strip query/fragment");
  CHECK(rt_amp::parse_namstage_rig_deep_link("namstage://rig/clean-ambient/", slug, sizeof(slug)) &&
            std::string(slug) == "clean-ambient",
        "Deep link should allow single trailing slash");
  CHECK(!rt_amp::parse_namstage_rig_deep_link("https://namstage.com/rigs/5153", slug, sizeof(slug)),
        "Deep link must reject non-namstage scheme");
  CHECK(!rt_amp::parse_namstage_rig_deep_link("namstage://user/alejandro", slug, sizeof(slug)),
        "Deep link must reject non-rig host");
  CHECK(!rt_amp::parse_namstage_rig_deep_link("namstage://rig/../admin", slug, sizeof(slug)),
        "Deep link must reject path traversal");
  CHECK(!rt_amp::parse_namstage_rig_deep_link("namstage://rig/a/b", slug, sizeof(slug)),
        "Deep link must reject nested path segments");
  CHECK(!rt_amp::parse_namstage_rig_deep_link("namstage://rig/", slug, sizeof(slug)),
        "Deep link must reject empty slug");

  // open_community_rig_by_slug opens Community detail view safely and ignores bad input
  rt_amp::open_community_rig_by_slug(plug, "../bad");
  rt_amp::ui::UiSnapshot bad_dl{};
  bridge->read_snapshot(bad_dl);
  CHECK(!bad_dl.community_open, "Invalid deep link slug must be ignored");

  rt_amp::open_community_rig_by_slug(plug, "5153-modern-djent");
  rt_amp::ui::UiSnapshot good_dl{};
  bridge->read_snapshot(good_dl);
  CHECK(good_dl.community_open && good_dl.community_sidebar_open && good_dl.community_view == 0u,
        "Valid deep link slug should open Community detail sidebar");

  plug->destroy(plug);
}

void test_community_audit_hardening() {
  using namespace rt_amp::assets;
  const auto tmp = make_temp_dir("comm_hardening");

  // 1. inspect_rig_for_publish strips output monitor flags, inactive chain_b, unpopulated scenes,
  //    and caps scenes[*].ext_fx_state_b64 at 64 KB.
  nlohmann::json raw = {
      {"version", 4},
      {"dual_enabled", false},
      {"output_mono_check", true},
      {"output_dim_12db", true},
      {"nam_b_model_path", "/Users/secret/private_chain_b.nam"},
      {"chain_b", {{{"type", "amp"}, {"custom_path", "/Users/secret/chain_b_amp.nam"}}}},
      {"scenes",
       {
           {{"populated", false}, {"custom_amp_nam_path", "/Users/secret/stale_scene.nam"}},
           {{"populated", true},
            {"slots", {{{"type", "ext_fx"}, {"ext_fx_state_b64", std::string(70000, 'A')}}}}},
       }},
  };
  const auto insp = CommunityClient::inspect_rig_for_publish(raw);
  CHECK(insp.can_publish(), "Inactive chain_b & unpopulated scenes should not block publish");
  CHECK(!insp.sanitized_preset_json.contains("output_mono_check"),
        "output_mono_check should be stripped before publish");
  CHECK(!insp.sanitized_preset_json.contains("output_dim_12db"),
        "output_dim_12db should be stripped before publish");
  CHECK(!insp.sanitized_preset_json.contains("chain_b"),
        "Inactive chain_b should be stripped when dual_enabled is false");
  CHECK(insp.sanitized_preset_json["scenes"][1]["slots"][0]["ext_fx_state_b64"]
            .get<std::string>()
            .empty(),
        "Oversized scene ext_fx_state_b64 should be stripped");

  // 2. rig_id path traversal validation + avatar host spoofing rejection
  CHECK(CommunityClient::is_valid_rig_id("abc-123_XYZ"), "Valid rig_id accepted");
  CHECK(!CommunityClient::is_valid_rig_id("../escape"), "Traversal rig_id rejected");
  CHECK(!CommunityClient::is_valid_rig_id("a/b"), "Slash rig_id rejected");
  CHECK(!CommunityClient::is_valid_rig_id(""), "Empty rig_id rejected");

  std::filesystem::path out_p;
  bool http_called = false;
  auto spy_http = [&](const std::string&, const std::string&, const std::string&,
                      const std::string&, const std::string&) {
    http_called = true;
    Tone3000HttpResponse r{};
    r.status_code = 200;
    return r;
  };
  CHECK(!CommunityClient::download_board_png_to_cache("https://api.namstage.com/media/boards/x.png",
                                                      "../evil", tmp / "boards", out_p, nullptr,
                                                      spy_http),
        "Board download must reject traversal rig_id");
  CHECK(!http_called, "HTTP should not be invoked for invalid rig_id");

  CHECK(!CommunityClient::download_avatar_to_cache("http://127.0.0.1.evil.com/a.png",
                                                   tmp / "avatars", out_p, nullptr, spy_http),
        "Avatar download must reject 127.0.0.1.evil.com spoof");
  CHECK(!CommunityClient::download_avatar_to_cache("https://api.namstage.com@evil.com/a.png",
                                                   tmp / "avatars", out_p, nullptr, spy_http),
        "Avatar download must reject userinfo @ spoof");
  CHECK(!http_called, "HTTP should not be invoked for spoofed avatar hosts");

  // 3. find_local_t3k_asset must NOT return wrong variant when variant_id is explicitly specified
  const auto t3k_dir = tmp / "TONE3000";
  std::filesystem::create_directories(t3k_dir);
  const auto cap_path = t3k_dir / "pack_v1.nam";
  {
    std::ofstream ofs(cap_path, std::ios::binary);
    ofs << "{}";
  }
  {
    std::ofstream mfs(cap_path.string() + ".t3kmeta", std::ios::binary);
    mfs << nlohmann::json{{"source", "tone3000"}, {"tone_id", "999"}, {"variant_id", "v1"}}.dump();
  }
  CHECK(CommunityClient::find_local_t3k_asset(tmp, "999", "v1") == cap_path.string(),
        "Exact T3K variant_id should resolve");
  CHECK(CommunityClient::find_local_t3k_asset(tmp, "999", "v2").empty(),
        "Mismatched T3K variant_id must not fall back to v1");
  CHECK(CommunityClient::find_local_t3k_asset(tmp, "999", "") == cap_path.string(),
        "Empty T3K variant_id should fall back to matching tone_id");

  std::error_code ec;
  std::filesystem::remove_all(tmp, ec);
}

void test_private_circle_client_flow() {
  const auto tmp = make_temp_dir("priv_circle");

  // 1. Session persistence for in_private_circle
  CommunityAuthSession s{};
  s.access_token = "tok_priv_123";
  s.refresh_token = "ref_priv_123";
  s.user_id = "u_priv";
  s.handle = "friend";
  s.in_private_circle = true;
  const auto sfile = tmp / "session.json";
  CHECK(CommunityClient::save_session(sfile, s), "save_session should succeed");
  CommunityAuthSession loaded{};
  CHECK(CommunityClient::load_session(sfile, loaded), "load_session should succeed");
  CHECK(loaded.in_private_circle, "in_private_circle should roundtrip through session file");

  // 2. Private publish multipart upload (skips local custom file gate, sends visibility=private + rig_bundle)
  std::string captured_ct;
  std::string captured_body;
  std::string captured_url;
  std::string captured_bearer;
  const std::vector<uint8_t> fake_zip = {0x50, 0x4b, 0x03, 0x04, 0x14, 0x00, 0x00, 0x00,
                                         0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                                         0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xaa, 0xbb};
  auto mock_http = [&](const std::string& method, const std::string& url,
                       const std::string& bearer, const std::string& ct, const std::string& body) {
    captured_url = url;
    captured_bearer = bearer;
    captured_ct = ct;
    captured_body = body;
    Tone3000HttpResponse r{};
    r.status_code = 200;
    if (method == "POST" && url.find("/v1/rigs") != std::string::npos) {
      r.status_code = 201;
      const std::string resp_str = nlohmann::json{
          {"rig",
           {{"id", "11111111-2222-3333-4444-555555555555"},
            {"slug", "p-secret123"},
            {"title", "Custom Rig"},
            {"category", "dist"},
            {"visibility", "private"},
            {"has_bundle", true},
            {"board_image_url", "https://api.namstage.com/v1/rigs/11111111-2222-3333-4444-555555555555/board"}}}}
                                       .dump();
      r.body.assign(resp_str.begin(), resp_str.end());
    } else if (method == "GET" && url.find("/bundle") != std::string::npos) {
      r.body = fake_zip;
    } else if (method == "POST" && url.find("/v1/admin/circle/invites") != std::string::npos) {
      r.status_code = 201;
      const std::string resp_str =
          nlohmann::json{{"invite_url", "https://namstage.com/invite/TESTCODE1234567890"}}.dump();
      r.body.assign(resp_str.begin(), resp_str.end());
    } else if (method == "GET" && url.find("/v1/rigs?") != std::string::npos) {
      const std::string resp_str =
          nlohmann::json{{"items", nlohmann::json::array()}, {"page", 1}, {"page_size", 24},
                         {"total", 0}, {"has_more", false}}
              .dump();
      r.body.assign(resp_str.begin(), resp_str.end());
    }
    return r;
  };

  CommunityPublishRequest req{};
  req.title = "Custom Rig";
  req.category = "dist";
  req.is_private = true;
  req.inspection.sanitized_preset_json = nlohmann::json{
      {"version", 2},
      {"nam_model_path", "/Users/friend/MyCustom5150.nam"},
      {"chain", nlohmann::json::array()},
  };
  req.inspection.blocked_custom_files = {"MyCustom5150.nam"};
  req.rig_bundle_bytes = fake_zip;

  CommunityRigItem out_rig{};
  std::string err;
  CHECK(CommunityClient::publish_rig(CommunityClient::default_endpoints(), "tok_priv_123", req,
                                     out_rig, &err, nullptr, mock_http),
        "Private publish_rig should succeed even with local custom files");
  CHECK(captured_ct.find("multipart/form-data") != std::string::npos,
        "Private publish must use multipart/form-data");
  CHECK(captured_body.find("name=\"visibility\"\r\n\r\nprivate") != std::string::npos,
        "Private publish multipart must send visibility=private");
  CHECK(captured_body.find("name=\"rig_bundle\"") != std::string::npos,
        "Private publish multipart must include rig_bundle");
  CHECK(out_rig.is_private && out_rig.has_bundle,
        "Parsed private rig must have is_private=true and has_bundle=true");

  // 3. Private feed query appends scope=private
  CommunityFeedQuery fq{};
  fq.private_scope = true;
  (void)CommunityClient::fetch_rigs(CommunityClient::default_endpoints(), "tok_priv_123", fq,
                                    nullptr, mock_http);
  CHECK(captured_url.find("scope=private") != std::string::npos,
        "fetch_rigs with private_scope must pass scope=private");

  // 4. Download private rig bundle with bearer token
  const auto dl_path = tmp / "downloaded.namrig";
  CHECK(CommunityClient::download_rig_bundle(CommunityClient::default_endpoints(), "tok_priv_123",
                                             "11111111-2222-3333-4444-555555555555", dl_path, &err,
                                             nullptr, mock_http),
        "download_rig_bundle should succeed for valid ZIP");
  CHECK(captured_bearer == "tok_priv_123", "download_rig_bundle must send bearer token");
  CHECK(std::filesystem::exists(dl_path) &&
            std::filesystem::file_size(dl_path) == fake_zip.size(),
        "Downloaded .namrig file size should match");

  // 5. Admin create circle invite
  std::string invite_url;
  CHECK(CommunityClient::create_circle_invite(CommunityClient::default_endpoints(), "tok_admin",
                                              "friend", 1, 7, invite_url, &err, nullptr,
                                              mock_http),
        "create_circle_invite should succeed");
  CHECK(invite_url == "https://namstage.com/invite/TESTCODE1234567890",
        "create_circle_invite should return invite_url");

  std::error_code ec;
  std::filesystem::remove_all(tmp, ec);
}

void test_comments_and_notifications_client() {
  std::string last_method;
  std::string last_url;
  std::string last_body;
  auto mock_http = [&](const std::string& method, const std::string& url,
                       const std::string& bearer, const std::string&,
                       const std::string& body) -> Tone3000HttpResponse {
    last_method = method;
    last_url = url;
    last_body = body;
    Tone3000HttpResponse resp{};
    resp.status_code = 200;
    auto set_json = [&](const std::string& s) {
      resp.body.assign(s.begin(), s.end());
    };
    if (method == "GET" && url.find("/comments") != std::string::npos) {
      set_json(R"({
        "rig_id": "rig-1",
        "total": 2,
        "items": [{
          "id": "c-1",
          "rig_id": "rig-1",
          "parent_id": null,
          "body": "Super tight chug!",
          "created_at": 1700000000,
          "author": {"id": "u-2", "handle": "fernandoguerra", "display_name": "Fernando", "avatar_url": "", "is_verified": false},
          "replies": [{
            "id": "c-2",
            "rig_id": "rig-1",
            "parent_id": "c-1",
            "body": "Thanks man!",
            "created_at": 1700000060,
            "author": {"id": "u-1", "handle": "alejandro", "display_name": "Alejandro", "avatar_url": "", "is_verified": true},
            "replies": []
          }]
        }]
      })");
    } else if (method == "POST" && url.find("/comments") != std::string::npos) {
      resp.status_code = 201;
      set_json(R"({
        "comments_count": 3,
        "comment": {
          "id": "c-3",
          "rig_id": "rig-1",
          "parent_id": "c-1",
          "body": "Works great on Drop C",
          "created_at": 1700000120,
          "author": {"id": "u-1", "handle": "alejandro", "display_name": "Alejandro", "avatar_url": "", "is_verified": true},
          "replies": []
        }
      })");
    } else if (method == "DELETE" && url.find("/comments/") != std::string::npos) {
      set_json(R"({"ok": true, "comments_count": 2})");
    } else if (method == "GET" && url.find("/v1/notifications") != std::string::npos) {
      CHECK(bearer == "tok_abc", "fetch_notifications must send bearer token");
      set_json(R"({
        "unread_count": 1,
        "items": [{
          "id": "n-1",
          "type": "comment",
          "rig_id": "rig-1",
          "rig_slug": "nolly-savage",
          "rig_title": "Nolly Savage",
          "rig_category": "dist",
          "rig_visibility": "private",
          "comment_id": "c-1",
          "comment_snippet": "Super tight chug!",
          "is_read": false,
          "created_at": 1700000000,
          "actor": {"id": "u-2", "handle": "fernandoguerra", "display_name": "Fernando", "avatar_url": "", "is_verified": false}
        }]
      })");
    } else if (method == "POST" && url.find("/v1/notifications/read") != std::string::npos) {
      set_json(R"({"ok": true, "unread_count": 0})");
    }
    return resp;
  };

  std::vector<rt_amp::assets::CommunityCommentItem> comments;
  int total = 0;
  std::string err;
  CHECK(CommunityClient::fetch_rig_comments(CommunityClient::default_endpoints(), "tok_abc", "rig-1",
                                            comments, &total, &err, nullptr, mock_http),
        "fetch_rig_comments should parse threaded replies");
  CHECK(total == 2 && comments.size() == 1 && comments[0].replies.size() == 1,
        "Parsed comments should have 1 root and 1 reply");

  rt_amp::assets::CommunityCommentItem posted{};
  int new_cnt = 0;
  CHECK(CommunityClient::post_rig_comment(CommunityClient::default_endpoints(), "tok_abc", "rig-1",
                                          "Works great on Drop C", "c-1", posted, &new_cnt, &err,
                                          nullptr, mock_http),
        "post_rig_comment should succeed");
  CHECK(new_cnt == 3 && posted.parent_id == "c-1", "post_rig_comment should return updated count");

  CHECK(CommunityClient::delete_rig_comment(CommunityClient::default_endpoints(), "tok_abc", "rig-1",
                                            "c-3", &new_cnt, &err, nullptr, mock_http),
        "delete_rig_comment should succeed");
  CHECK(new_cnt == 2, "delete_rig_comment should decrement comments_count");

  std::vector<rt_amp::assets::CommunityNotificationItem> notifs;
  int unread = 0;
  CHECK(CommunityClient::fetch_notifications(CommunityClient::default_endpoints(), "tok_abc",
                                             notifs, &unread, &err, nullptr, mock_http),
        "fetch_notifications should parse unread notifications");
  CHECK(unread == 1 && notifs.size() == 1 && notifs[0].rig_is_private && !notifs[0].is_read,
        "Parsed notification should preserve private flag and unread state");

  CHECK(CommunityClient::mark_notifications_read(CommunityClient::default_endpoints(), "tok_abc",
                                                 {}, true, &unread, &err, nullptr, mock_http),
        "mark_notifications_read(all=true) should succeed");
  CHECK(unread == 0 && last_body.find("\"all\":true") != std::string::npos,
        "mark_notifications_read should send all=true and return 0 unread");
}

}  // namespace

int main() {
  test_publish_scanner_blocks_custom_and_rewrites_t3k();
  test_legacy_t3kmeta_model_id_fallback();
  test_board_png_renderer();
  test_session_persistence_and_lru_cache();
  test_http_api_client_guards_and_parsing();
  test_plugin_audition_snapshot_restore_and_missing_vst3();
  test_community_audit_hardening();
  test_private_circle_client_flow();
  test_comments_and_notifications_client();

  if (g_failures > 0) {
    std::cerr << "rt_amp_community_tests FAILED (" << g_failures << " failures)\n";
    return 1;
  }
  std::cout << "rt_amp_community_tests: ALL TESTS PASSED\n";
  return 0;
}
