#include "assets/CommunityClient.h"
#include "ui/UiRenderer.h"
#include "ui/UiState.h"

#include <blend2d/blend2d.h>
#include <nlohmann/json.hpp>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

using rt_amp::assets::CommunityClient;
using rt_amp::assets::CommunityExternalPluginRef;
using rt_amp::assets::CommunityRigItem;
using rt_amp::assets::CommunityTone3000Ref;
using rt_amp::ui::UiHostBridge;
using rt_amp::ui::UiRenderer;
using rt_amp::ui::UiSnapshot;

namespace {

class MockCommunityBridge : public UiHostBridge {
 public:
  UiSnapshot state{};

  void read_snapshot(UiSnapshot& out) override { out = state; }
  void begin_param_gesture(clap_id) override {}
  void set_param_from_ui(clap_id, double) override {}
  void end_param_gesture(clap_id) override {}
  void select_master_preset(size_t) override {}
  void select_preset_by_id(const std::string&) override {}
  void select_drive_preset(size_t) override {}
  void select_cab_preset(size_t) override {}
  void select_delay_preset(size_t) override {}
  void select_reverb_preset(size_t) override {}
  void set_lock(rt_amp::ui::LockSlot, bool) override {}
  void set_tuner_enabled(bool) override {}
  void set_tuner_mute(bool) override {}
  bool toggle_preset_favorite(const std::string&) override { return false; }
  bool save_active_user_preset(std::string&) override { return false; }
  bool save_preset_as(const std::string&, const std::string&, const std::string&,
                      std::string&) override {
    return false;
  }
  bool rename_user_preset(const std::string&, const std::string&, std::string&) override {
    return false;
  }
  bool duplicate_preset(const std::string&, std::string&) override { return false; }
  bool delete_user_preset(const std::string&, std::string&) override { return false; }
  bool create_preset_folder(const std::string&) override { return false; }
  std::vector<std::string> preset_folders() const override { return {}; }
  std::vector<std::string> preset_user_folders() const override { return {}; }
  std::vector<rt_amp::assets::PresetEntry> preset_entries() const override { return {}; }
  std::string presets_root_dir() const override { return {}; }
  bool load_custom_file(rt_amp::ui::CustomSlot, const std::string&) override { return false; }
  void clear_custom_file(rt_amp::ui::CustomSlot) override {}
};

CommunityRigItem make_rig(const std::string& id, const std::string& title, const std::string& cat,
                          const std::string& handle, int dl, int fav, bool pick, bool ext_fx,
                          const std::string& png_path,
                          const std::vector<rt_amp::assets::CommunityChainItem>& chain) {
  CommunityRigItem r{};
  r.id = id;
  r.slug = id;
  r.title = title;
  r.category = cat;
  r.author.id = "u-" + handle;
  r.author.handle = handle;
  r.author.display_name = handle == "alejandro" ? "Alejandro" : handle;
  r.author.is_verified = (handle == "alejandro");
  r.downloads_count = dl;
  r.favorites_count = fav;
  r.is_featured = pick;
  r.has_external_plugins = ext_fx;
  r.local_board_png_path = png_path;
  r.chain_summary = chain;
  r.note = "Tight drop-C rhythm tone with stereo ambient delay.";
  r.gear_meta = "Drop C  |  Humbucker  |  Stereo";
  return r;
}

std::string write_board_png(const std::filesystem::path& dir, const std::string& name,
                            const nlohmann::json& preset, const std::string& title,
                            const std::string& cat, std::vector<uint8_t>* out_bytes = nullptr) {
  std::vector<uint8_t> bytes;
  CommunityClient::render_rig_board_png(preset, title, cat, bytes);
  if (out_bytes) *out_bytes = bytes;
  const auto p = dir / (name + ".png");
  std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
  ofs.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
  return p.string();
}

void save_view(UiRenderer& ui, const std::filesystem::path& out_path) {
  BLImage img;
  ui.render(img, 2.0f);
  img.write_to_file(out_path.string().c_str());
  std::cout << "Wrote " << out_path << " (" << img.width() << "x" << img.height() << ")\n";
}

}  // namespace

int main(int argc, char** argv) {
  const std::filesystem::path out_dir =
      (argc > 1) ? std::filesystem::path(argv[1]) : std::filesystem::current_path() / "comm_snaps";
  std::error_code ec;
  std::filesystem::create_directories(out_dir, ec);
  const auto thumb_dir = out_dir / "_thumbs";
  std::filesystem::create_directories(thumb_dir, ec);

  std::vector<uint8_t> pub_preview_bytes;
  const std::string p_djent = write_board_png(
      thumb_dir, "djent",
      {{"chain", {{{"type", "drive"}}, {{"type", "core"}}, {{"type", "delay"}}, {{"type", "reverb"}}}}},
      "5153 Modern Djent", "dist", &pub_preview_bytes);
  const std::string p_edge = write_board_png(
      thumb_dir, "edge",
      {{"chain", {{{"type", "comp"}}, {{"type", "core"}}, {{"type", "reverb"}}}}},
      "Edge of Breakup", "crunch");
  const std::string p_lead = write_board_png(
      thumb_dir, "lead",
      {{"chain", {{{"type", "drive"}}, {{"type", "core"}}, {{"type", "delay"}}, {{"type", "ext_fx"}}}}},
      "Studio Lead Wall", "lead");
  const std::string p_clean = write_board_png(
      thumb_dir, "clean",
      {{"chain", {{{"type", "comp"}}, {{"type", "chorus"}}, {{"type", "core"}}, {{"type", "reverb"}}}}},
      "Shimmer Ambient", "clean");

  std::vector<rt_amp::assets::CommunityChainItem> lead_chain = {
      {"drive", "Drive", true, "a", false},
      {"amp", "Amp", true, "a", false},
      {"cab", "Cab", true, "a", false},
      {"delay", "Delay", true, "a", false},
      {"reverb", "Reverb", true, "a", false},
      {"ext_fx", "Pro-C 2", true, "a", true},
  };
  std::vector<rt_amp::assets::CommunityChainItem> core_chain = {
      {"drive", "Drive", true, "a", false},
      {"amp", "Amp", true, "a", false},
      {"cab", "Cab", true, "a", false},
      {"delay", "Delay", true, "a", false},
  };

  std::vector<CommunityRigItem> rigs = {
      make_rig("r1", "5153 Natural Amp Wall", "dist", "alejandro", 420, 85, true, false, p_djent, core_chain),
      make_rig("r2", "90s Britpop 2204", "crunch", "alejandro", 510, 97, true, false, p_edge, core_chain),
      make_rig("r3", "Herb 180 Djent Cut", "dist", "alejandro", 290, 51, false, true, p_lead, lead_chain),
      make_rig("r4", "US Spring Deluxe", "clean", "alejandro", 465, 89, true, false, p_clean, core_chain),
      make_rig("r5", "80s LA Studio Rack", "clean", "alejandro", 295, 64, false, false, p_clean, core_chain),
      make_rig("r6", "Dual-Drive Blues & Klon", "crunch", "alejandro", 240, 49, false, false, p_edge, core_chain),
      make_rig("r7", "5153 Ambient Solo", "lead", "alejandro", 360, 72, true, false, p_lead, core_chain),
      make_rig("r8", "Post-Rock Sparkling Clean", "clean", "alejandro", 210, 44, false, false, p_clean, core_chain),
  };
  rigs[0].tags = {"High-Gain", "Modern"};
  rigs[0].favorited_by_me = true;
  rigs[1].tags = {"90s", "Crunch"};
  rigs[1].favorited_by_me = true;
  rigs[2].tags = {"Djent", "Metal"};
  rigs[2].tone3000_refs.push_back({"42069", "v2", "5153 Lead Channel", "jacksound", "5150 III", "nam"});
  rigs[2].external_plugins.push_back({"vst3", "FabFilter Pro-C 2", "FabFilter", "FF-PC2"});
  rigs[3].tags = {"Vintage", "Clean"};
  rigs[4].tags = {"80s", "Clean"};
  rigs[5].tags = {"Blues", "Breakup"};
  rigs[5].tone3000_refs.push_back({"12345", "v1", "Blues Combo", "amalgamaudio", "Deluxe", "nam"});
  rigs[6].tags = {"Lead", "Ambient"};
  rigs[7].tags = {"Ambient", "Clean"};

  // If real untinted hardware PNGs exist in scratch, use them for faithful visual audit!
  const std::filesystem::path real_dir =
      "/Users/alejandrohernandez/.gemini/antigravity/brain/bc9f20f0-1e09-47fa-89d3-88f39bfccbe5/scratch/seed_boards_real";
  const std::vector<std::string> real_ids = {
      "7501f66a-1b99-5e23-9b97-329d31563f03.png",
      "8585afb1-5b75-5b17-8799-5ae44a91e500.png",
      "206e22ba-81c0-52c6-bf93-c0bd5c1df821.png",
      "b6ce438f-7a43-5abd-a2c3-a9a99194f50c.png",
      "aec7d4b8-cb8f-56d3-b2f2-c385a3eb30bc.png",
      "6bc56e1d-caf4-51eb-aa65-319b2648d448.png",
      "f7f73cf3-7a55-5bdf-9cd2-396133a28649.png",
      "3eb8cab6-0da9-55ab-bc4e-ca80a747e4c3.png",
  };
  for (size_t i = 0; i < rigs.size() && i < real_ids.size(); ++i) {
    const auto cand = real_dir / real_ids[i];
    if (std::filesystem::exists(cand, ec)) {
      rigs[i].local_board_png_path = cand.string();
    }
  }

  MockCommunityBridge bridge;
  bridge.state.active_preset_name = "5153 Natural Amp Wall";
  bridge.state.active_preset_folder = "Distortion";
  bridge.state.community_open = true;
  bridge.state.community_logged_in = true;
  bridge.state.community_handle = "alejandroh";
  bridge.state.community_display_name = "alejandrohf95";
  bridge.state.community_sort = "popular";
  bridge.state.community_items = rigs;
  bridge.state.community_items_revision = 1;
  bridge.state.community_total = 14;
  bridge.state.community_saved_ids = {"r2"};
  bridge.state.community_auditioning = true;
  bridge.state.community_audition_rig_id = "r1";
  bridge.state.community_audition_title = "5153 Natural Amp Wall";
  bridge.state.community_audition_author = "alejandro";
  bridge.state.community_has_more = true;

  UiRenderer ui(&bridge);

  // 1. Option A 4-Col Full Grid (with Live pinned cobalt overlay + stars + PEDAL tags)
  bridge.state.community_view = 0;
  bridge.state.community_modal = 0;
  ui.set_community_ui_state_for_test(false, false, false, 0, "r1");
  ui.sync_from_bridge();
  save_view(ui, out_dir / "comm_01_grid_default.png");

  // 2. Filters Popover Open + Expanded Tag Drawer
  bridge.state.community_compat = "native";
  ui.set_community_ui_state_for_test(false, true, true, 0, "r1");
  ui.sync_from_bridge();
  save_view(ui, out_dir / "comm_02_filters_expanded.png");
  bridge.state.community_compat.clear();

  // 3. List + Inspector (warm Tone3000 gray backdrop)
  ui.set_community_ui_state_for_test(true, false, false, 0, "r1");
  ui.sync_from_bridge();
  save_view(ui, out_dir / "comm_03_list_inspector.png");

  // 4. Creator Profile (proportional 15px regular initial + social icons + Favorites tab)
  bridge.state.community_view = 2;
  bridge.state.community_profile.handle = "alejandroh";
  bridge.state.community_profile.display_name = "alejandrohf95";
  bridge.state.community_profile.bio = "Guitar tones and studio rigs for NamStage.";
  bridge.state.community_profile.website_url = "https://reapertips.com";
  bridge.state.community_profile.youtube_url = "https://www.youtube.com/@reapertips";
  bridge.state.community_profile.instagram_url = "https://www.instagram.com/reapertips";
  bridge.state.community_display_name = "alejandrohf95";
  bridge.state.community_bio = "Guitar tones and studio rigs for NamStage.";
  bridge.state.community_website_url = "https://reapertips.com";
  bridge.state.community_youtube_url = "https://www.youtube.com/@reapertips";
  bridge.state.community_instagram_url = "https://www.instagram.com/reapertips";
  bridge.state.community_profile.is_verified = false;
  bridge.state.community_profile.rigs_count = 0;
  bridge.state.community_profile.total_downloads = 0;
  bridge.state.community_profile.total_favorites = 0;
  bridge.state.community_profile_favorites = {rigs[0], rigs[1]};
  ui.set_community_ui_state_for_test(false, false, false, 1, "r1");
  ui.sync_from_bridge();
  save_view(ui, out_dir / "comm_04_profile.png");
  ui.on_pointer_move(140.0f, 112.0f);
  save_view(ui, out_dir / "comm_04_profile_hover_name.png");
  ui.on_pointer_move(140.0f, 134.0f);
  save_view(ui, out_dir / "comm_04_profile_hover_bio.png");
  ui.on_pointer_move(0.0f, 0.0f);

  // 4b. Edit Profile modal
  bridge.state.community_modal = 5;
  ui.sync_from_bridge();
  save_view(ui, out_dir / "comm_07_edit_profile.png");
  bridge.state.community_modal = 0;

  // 5. Publish Rig modal (tags picker + blocked custom file warning)
  bridge.state.community_view = 0;
  bridge.state.community_modal = 1;
  bridge.state.community_publish_blocked_files = {"OwnHammer_V30.wav"};
  bridge.state.community_publish_t3k_refs = {{"42069", "v2", "5153 High Gain", "jacksound", "5150", "nam"}};
  bridge.state.community_publish_ext_plugins = {{"vst3", "FabFilter Pro-C 2", "FabFilter", "FF-PC2"}};
  bridge.state.community_publish_preview_png = pub_preview_bytes;
  bridge.state.community_publish_preview_rev = 1;
  ui.set_community_ui_state_for_test(false, false, false, 0, "r1");
  ui.sync_from_bridge();
  save_view(ui, out_dir / "comm_05_publish_modal.png");

  // 6. Rig Detail view (legacy view=1)
  bridge.state.community_modal = 0;
  bridge.state.community_view = 1;
  bridge.state.community_detail_rig = rigs[2];
  ui.sync_from_bridge();
  save_view(ui, out_dir / "comm_06_detail.png");

  // 7. Option B: Tabbed Right Detail Sidebar (Comments tab + Bell unread rose dot)
  const int64_t now_sec = static_cast<int64_t>(
      std::chrono::duration_cast<std::chrono::seconds>(
          std::chrono::system_clock::now().time_since_epoch())
          .count());
  rigs[0].comments_count = 3;
  rigs[1].comments_count = 2;
  rigs[2].comments_count = 3;
  rigs[2].is_private = true;
  rigs[2].has_bundle = true;
  bridge.state.community_items = rigs;
  bridge.state.community_items_revision = 2;
  bridge.state.community_view = 0;
  bridge.state.community_sidebar_open = true;
  bridge.state.community_sidebar_tab = 1;
  bridge.state.community_detail_rig = rigs[2];
  bridge.state.community_user_id = "u-alejandro";
  bridge.state.community_unread_notifications = 3;
  bridge.state.community_auditioning = false;

  rt_amp::assets::CommunityCommentItem c1{};
  c1.id = "c1";
  c1.rig_id = "r3";
  c1.body = "That TS9 into the Nolly amp cuts right through drums. Super tight low end on Drop C.";
  c1.author = {"u-fernando", "fernandoguerra", "Fernando Guerra", "", false};
  c1.created_at = now_sec - 840;
  rt_amp::assets::CommunityCommentItem rep1{};
  rep1.id = "r1";
  rep1.rig_id = "r3";
  rep1.parent_id = "c1";
  rep1.body = "Thanks man! Try kicking on the Delay for leads, I left it dialed at 1/8.";
  rep1.author = {"u-alejandro", "alejandro", "Alejandro", "", true};
  rep1.created_at = now_sec - 540;
  c1.replies.push_back(rep1);

  rt_amp::assets::CommunityCommentItem c2{};
  c2.id = "c2";
  c2.rig_id = "r3";
  c2.body = "Just saved this one. Pulling 200Hz down 1.5dB on the 6-Band EQ sits crazy clean.";
  c2.author = {"u-andres", "andrescampos", "Andres Campos", "", false};
  c2.created_at = now_sec - 240;

  bridge.state.community_comments = {c1, c2};
  bridge.state.community_highlight_comment_id = "c1";

  rt_amp::assets::CommunityNotificationItem n1{};
  n1.id = "n1";
  n1.type = "comment";
  n1.rig_id = "r1";
  n1.rig_title = "5153 Natural Amp Wall";
  n1.comment_id = "c1";
  n1.comment_snippet = "Best rhythm tone on here so far. Instant chug with zero fizz.";
  n1.actor = {"u-fernando", "fernandoguerra", "Fernando", "", false};
  n1.is_read = false;
  n1.created_at = now_sec - 1320;
  rt_amp::assets::CommunityNotificationItem n2{};
  n2.id = "n2";
  n2.type = "reply";
  n2.rig_id = "r3";
  n2.rig_title = "Herb 180 Djent Cut";
  n2.rig_is_private = true;
  n2.comment_id = "r1";
  n2.comment_snippet = "Thanks man! Try kicking on the Delay for leads.";
  n2.actor = {"u-andres", "andrescampos", "Andres", "", false};
  n2.is_read = false;
  n2.created_at = now_sec - 540;
  bridge.state.community_notifications = {n1, n2};

  ui.set_community_ui_state_for_test(false, false, false, 0, "r3");
  ui.set_community_notif_pop_for_test(false);
  ui.sync_from_bridge();
  save_view(ui, out_dir / "comm_08_option_b_comments.png");

  // 8. Option B: Active Audition Live state (solid cobalt Stop Audition + Live card border)
  bridge.state.community_auditioning = true;
  bridge.state.community_audition_rig_id = "r3";
  bridge.state.community_audition_title = "Herb 180 Djent Cut";
  bridge.state.community_audition_author = "alejandro";
  ui.sync_from_bridge();
  save_view(ui, out_dir / "comm_09_option_b_info.png");

  // 9. Option B: Top-Bar Bell Notifications Popover Open
  ui.set_community_notif_pop_for_test(true);
  ui.sync_from_bridge();
  save_view(ui, out_dir / "comm_10_notifications_popover.png");

  return 0;
}
