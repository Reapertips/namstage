#pragma once

#include "assets/CommunityClient.h"
#include "assets/PresetManager.h"
#include "assets/Tone3000Client.h"
#include "assets/UserAssetLibrary.h"
#include "dsp/LooperEngine.h"
#include "dsp/ModularTypes.h"
#include "extfx/ExternalPluginTypes.h"
#include "midi/MidiMapManager.h"
#include "plugin/rt_amp_ids.h"

#include <array>
#include <cstddef>
#include <string>
#include <unordered_map>
#include <vector>

namespace rt_amp::ui {

enum class CustomSlot : uint8_t {
  kCompNam = 0,
  kDriveNam,
  kAmpNam,
  kCabAIr,
  kCabBIr,
  kReverbIr,
};

enum class LockSlot : uint8_t {
  kInput = 0,
  kGate = 1,
  kOutput = 2,
  kTranspose = 3,
  kDoubler = 4,
};

inline constexpr int kSplitCoreGap = 999;
inline constexpr int kNumScenes = 8;

struct SceneSlotSnapshot {
  int32_t uid = 0;
  uint8_t type = 0;
  uint8_t shared_bus = 0;  // 0=chain-local, 1=Pre-Split, 2=Post-Mix
  bool enabled = true;
  int32_t mode = 0;
  int32_t seg = 0;
  int32_t asset_idx = 0;
  int32_t asset_idx_b = 0;
  uint8_t color_idx = 0;
  std::string custom_path;
  std::string ext_fx_state_b64;
  std::array<bool, dsp::kMaxSlotToggles> toggles{};
  std::array<double, dsp::kMaxSlotParams> params{};
};

struct RigScene {
  bool populated = false;
  std::string name;
  std::vector<SceneSlotSnapshot> slots;
  bool dual_enabled = false;
  int split_mode = 0;
  std::vector<SceneSlotSnapshot> slots_b;
  double mix_a_level_db = 0.0;
  double mix_a_pan = -100.0;
  double mix_a_delay_ms = 0.0;
  bool mix_a_phase = false;
  bool mix_a_mute = false;
  bool mix_a_solo = false;
  double mix_b_level_db = 0.0;
  double mix_b_pan = 100.0;
  double mix_b_delay_ms = 0.0;
  bool mix_b_phase = false;
  bool mix_b_mute = false;
  bool mix_b_solo = false;
  bool mix_fader_link = false;
  bool mix_mono_check = false;
  double mix_blend = 50.0;
  bool gate_enable = true;
  double gate_threshold_db = -56.0;
  double gate_response = 1.0;
  double gate_release_ms = 55.0;
  double gate_range_db = -85.0;
  bool doubler_on = false;
  double doubler_spread_ms = 12.0;
  int input_mode = 0;
  double input_gain_db = 0.0;
  double out_gain_db = 0.0;
  double transpose_st = 0.0;
  bool has_rig_assets = false;
  std::string custom_amp_nam_path;
  std::string custom_cab_a_ir_path;
  std::string custom_cab_b_ir_path;
  std::string custom_reverb_ir_path;
  bool amp_is_full_rig = false;
  std::string custom_b_amp_nam_path;
  std::string custom_b_cab_a_ir_path;
  std::string custom_b_cab_b_ir_path;
  std::string custom_b_reverb_ir_path;
  bool amp_b_is_full_rig = false;
};

struct MidiDeviceEntry {
  std::string name;
  bool enabled = false;
  bool active_recently = false;
};

struct StandaloneAudioState {
  bool is_standalone = false;
  std::vector<std::string> audio_drivers;
  int active_audio_driver = 0;
  bool driver_is_single_device = false;
  bool driver_has_control_panel = false;
  bool buffer_size_managed_by_driver = false;
  std::vector<std::string> input_devices;
  int active_input_device = -1;  // -1 = None (Muted); on single-device ASIO: driver index
  std::vector<std::string> input_channels;
  int active_input_channel = 0;  // On single-device ASIO: -1 = None (Muted)
  std::vector<std::string> output_devices;
  int active_output_device = -1;
  std::vector<int> sample_rates;
  int active_sample_rate = 48000;
  std::vector<int> buffer_sizes;
  int active_buffer_size = 64;
  int recommended_buffer_size = 64;
  float reported_latency_ms = 0.0f;
  std::string status_note;
  float raw_input_peak = 0.0f;
  bool input_muted = false;
  bool feedback_risk = false;
  bool auto_muted_feedback = false;
  bool needs_first_launch_setup = false;
  std::vector<MidiDeviceEntry> midi_inputs;
};

class StandaloneAudioBridge {
 public:
  virtual ~StandaloneAudioBridge() = default;
  virtual void read_state(StandaloneAudioState& out) = 0;
  virtual void select_audio_driver(int /*index*/) {}
  virtual void select_input_device(int index) = 0;
  virtual void select_input_channel(int index) = 0;
  virtual void select_output_device(int index) = 0;
  virtual void select_sample_rate(int sample_rate) = 0;
  virtual void select_buffer_size(int buffer_size) = 0;
  virtual void open_audio_control_panel() {}
  virtual void trigger_test_tone() = 0;
  virtual void set_midi_input_enabled(int index, bool enabled) = 0;
  virtual void refresh_devices() = 0;
  virtual void complete_first_launch_setup() {}
};

struct UiSnapshot {
  std::array<double, kParamCount> params{};
  int active_master_preset_idx = 0;  // -1 when user preset, blank, or modified
  std::string active_preset_id;
  uint64_t preset_load_seq = 0;
  std::string active_preset_name = "[DIST] Rhythm 1 (Massive Djent)";
  std::string active_preset_folder = "Distortion";
  std::string active_preset_tag = "high";
  bool active_preset_is_factory = true;
  bool active_preset_is_favorite = false;
  bool preset_dirty = false;

  int active_drive_preset_idx = 0;
  int active_cab_preset_idx = 0;
  int active_delay_preset_idx = 0;
  int active_reverb_preset_idx = 0;

  float in_peak_l = 0.0f;
  float in_peak_r = 0.0f;
  float gate_gr_linear = 1.0f;
  float gate_gr_db = 0.0f;
  float comp_gr_linear = 1.0f;
  float out_peak_l = 0.0f;
  float out_peak_r = 0.0f;

  bool lock_input = false;
  bool lock_gate = false;
  bool lock_output = false;
  bool lock_transpose = false;
  bool lock_doubler = false;

  bool tuner_on = false;
  bool tuner_mute = false;
  bool tuner_has_pitch = false;
  int tuner_note_index = -1;
  int tuner_octave = -1;
  float tuner_cents = 0.0f;
  float tuner_freq_hz = 0.0f;
  float tuner_ref_hz = 440.0f;
  bool tuner_live_bar_enabled = false;
  bool tuner_display_hz = false;
  bool output_mono_check = false;
  bool output_dim_12db = false;
  bool output_mute = false;
  bool feedback_muted = false;

  // v1.4 Audio Engine Telemetry & Internal Metronome
  int active_sample_rate_hz = 48000;
  int active_buffer_size_samples = 64;
  float roundtrip_latency_ms = 1.3f;
  float dsp_cpu_pct = 0.0f;

  struct CpuModuleStat {
    int32_t uid = 0;
    uint8_t chain_idx = 0;    // 0 = Main/A (or Shared), 1 = Chain B
    uint8_t module_type = 0;  // static_cast<uint8_t>(dsp::ModuleType)
    bool enabled = true;
    float cpu_pct = 0.0f;
  };
  std::vector<CpuModuleStat> cpu_breakdown;

  // Version, Diagnostics & Release Updates
  std::string plugin_version = kPluginVersion;
  std::string plugin_format = "CLAP";
  std::string platform_arch = "macOS arm64";
  bool update_available = false;
  bool update_checking = false;
  bool update_up_to_date = false;
  bool update_auto_check = true;
  bool update_is_simulated = false;
  bool update_last_check_manual = false;
  uint64_t update_check_seq = 0;
  std::string update_latest_version;
  std::string update_dismissed_version;
  std::vector<std::string> update_release_notes;
  std::string update_info_url;
  std::string update_error;
  bool metronome_on = false;
  float metronome_bpm = 120.0f;
  bool tempo_follow_host = true;
  float metronome_volume_db = 0.0f;
  float metronome_pan = 0.0f;
  int metronome_time_sig_num = 4;
  int metronome_time_sig_den = 4;
  int metronome_rhythm = 0;
  int metronome_sound = 0;
  std::array<uint8_t, 16> metronome_beat_states{2, 1, 1, 1, 1, 1, 1, 1,
                                                1, 1, 1, 1, 1, 1, 1, 1};
  int metronome_active_beat = -1;
  float metronome_beat_flash = 0.0f;

  std::string custom_comp_nam_name;
  std::string custom_drive_nam_name;
  std::string custom_amp_nam_name;
  std::string custom_cab_a_ir_name;
  std::string custom_cab_b_ir_name;
  std::string custom_reverb_ir_name;
  std::string custom_amp_nam_path;
  std::string custom_cab_a_ir_path;
  std::string custom_cab_b_ir_path;
  std::string custom_reverb_ir_path;
  bool amp_is_full_rig = false;
  bool amp_is_a2 = false;
  dsp::NamFormat amp_nam_fmt = dsp::NamFormat::kNone;
  dsp::NamFormat cab_a_nam_fmt = dsp::NamFormat::kNone;
  dsp::NamFormat cab_b_nam_fmt = dsp::NamFormat::kNone;

  dsp::ModularChainSnapshot chain{};
  std::array<std::string, dsp::kMaxChainItems> slot_custom_paths{};
  std::array<std::string, dsp::kMaxChainItems> slot_custom_labels{};
  std::array<bool, dsp::kMaxChainItems> slot_is_a2{};
  std::array<dsp::NamFormat, dsp::kMaxChainItems> slot_nam_fmt{};

  // v1.7 Dual / Stereo Signal Chain & Dual Chain Mixer
  bool dual_enabled = false;
  int dual_split_mode = 0;    // 0=Mono->A+B, 1=Stereo L/R, 2=A Only, 3=B Only
  int active_edit_chain = 0;  // 0=Chain A, 1=Chain B, 2=Mixer
  dsp::ModularChainSnapshot chain_b{};
  std::array<std::string, dsp::kMaxChainItems> slot_b_custom_paths{};
  std::array<std::string, dsp::kMaxChainItems> slot_b_custom_labels{};
  std::array<bool, dsp::kMaxChainItems> slot_b_is_a2{};
  std::array<dsp::NamFormat, dsp::kMaxChainItems> slot_b_nam_fmt{};
  std::string custom_b_amp_nam_name;
  std::string custom_b_cab_a_ir_name;
  std::string custom_b_cab_b_ir_name;
  std::string custom_b_reverb_ir_name;
  std::string custom_b_amp_nam_path;
  std::string custom_b_cab_a_ir_path;
  std::string custom_b_cab_b_ir_path;
  std::string custom_b_reverb_ir_path;
  bool amp_b_is_full_rig = false;
  bool amp_b_is_a2 = false;
  dsp::NamFormat amp_b_nam_fmt = dsp::NamFormat::kNone;
  dsp::NamFormat cab_b_a_nam_fmt = dsp::NamFormat::kNone;
  dsp::NamFormat cab_b_b_nam_fmt = dsp::NamFormat::kNone;
  std::string missing_amp_nam_path;
  std::string missing_cab_a_ir_path;
  std::string missing_cab_b_ir_path;
  std::string missing_reverb_ir_path;
  std::array<std::string, dsp::kMaxChainItems> slot_missing_paths{};
  std::array<std::string, dsp::kMaxChainItems> slot_b_missing_paths{};
  float mix_a_peak_l = 0.0f;
  float mix_a_peak_r = 0.0f;
  float mix_b_peak_l = 0.0f;
  float mix_b_peak_r = 0.0f;
  bool mix_fader_link = false;
  bool mix_mono_check = false;
  double mix_blend = 50.0;
  std::array<float, dsp::kMaxFxSlots> comp_slot_gr_linear = []() {
    std::array<float, dsp::kMaxFxSlots> a{};
    a.fill(1.0f);
    return a;
  }();
  std::array<float, dsp::kMaxFxSlots> swell_env_norm{};
  std::array<float, dsp::kMaxFxSlots> swell_thresh_norm{};
  std::array<bool, dsp::kMaxFxSlots> swell_open{};
  std::array<float, dsp::kMaxFxSlots> wah_sweep_norm{};
  std::array<float, dsp::kMaxFxSlots> wah_sweep_hz{};

  // v1.5 External FX (VST3 / AU)
  std::array<extfx::ExternalSlotMeta, dsp::kMaxFxSlots> ext_fx_meta{};
  std::array<extfx::ExternalSlotMeta, dsp::kMaxFxSlots> ext_fx_meta_b{};
  std::vector<extfx::ExternalPluginEntry> ext_fx_catalog;
  bool ext_fx_scanning = false;
  float ext_fx_scan_progress = 0.0f;
  std::string ext_fx_scan_status;
  size_t ext_fx_skipped_count = 0;
  std::vector<std::string> ext_fx_favorites;
  std::vector<std::string> ext_fx_recents;
  std::vector<std::string> ext_fx_custom_dirs;
  std::vector<extfx::SavedExternalPedal> ext_fx_saved_pedals;

  std::vector<assets::UserAssetEntry> user_nams;
  std::vector<assets::UserAssetEntry> user_irs;
  std::vector<assets::UserFolderEntry> user_ir_folders;
  std::vector<assets::UserFolderEntry> user_nam_folders;
  std::string user_irs_root_dir;
  std::string user_nams_root_dir;
  int unstarred_t3k_count = 0;
  std::vector<std::string> asset_favorites;
  bool all_fx_temp_bypass = false;
  float ui_zoom = 1.0f;
  uint32_t window_w = 0;
  uint32_t window_h = 0;
  uint8_t full_rig_drop_mode = 0;  // 0=Ask, 1=BlankRig, 2=AmpOnly

  // v0.9 Additions: A/B compare, EQ Chug GR + Listen + On-Demand Fizz Spectrum, Input Auto-Calibrate
  static constexpr size_t kEqSpectrumBins = 64;
  int active_ab_slot = 0;  // 0 = A, 1 = B (compat alias for scenes 0..1)
  bool ab_has_diff = false;
  int active_scene = 0;  // 0..7
  std::array<std::string, kNumScenes> scene_names{"Scene 1", "Scene 2", "Scene 3", "Scene 4",
                                                   "Scene 5", "Scene 6", "Scene 7", "Scene 8"};
  std::array<bool, kNumScenes> scene_populated{true, false, false, false,
                                                false, false, false, false};
  float eq_chug_gr_db = 0.0f;
  int eq_listening_notch = -1;
  bool eq_fizz_spectrum_active = false;
  std::array<float, kEqSpectrumBins> eq_fizz_spectrum{};
  bool mb_spectrum_active = false;
  std::array<float, kEqSpectrumBins> mb_spectrum{};
  static constexpr size_t kWidenerScopeSamples = 256;
  bool widener_scope_active = false;
  float widener_correlation = 1.0f;
  std::array<float, kWidenerScopeSamples> widener_scope_l{};
  std::array<float, kWidenerScopeSamples> widener_scope_r{};
  uint8_t input_cal_state = 0;  // 0=Idle, 1=Armed, 2=Measuring, 3=Done, 4=TooQuiet
  float input_cal_progress = 0.0f;
  float input_cal_remaining_sec = 0.0f;
  float input_cal_result_db = 0.0f;
  uint8_t input_coach_state = 0;  // 0=None, 1=QuietNam, 2=InterfaceClip, 3=InputKnobHot
  float input_coach_peak_db = -96.0f;

  // v0.9 Phase 2: TONE3000 OAuth Select Flow status
  bool tone3000_configured = false;
  uint8_t tone3000_stage = 0;  // 0=Idle, 1=Waiting, 2=Exchanging, 3=Downloading, 4=Completed, 5=Error
  std::string tone3000_tone_name;
  std::string tone3000_error;
  float tone3000_progress = 0.0f;
  std::string pending_t3k_new_rig_path;
  std::string pending_t3k_new_rig_name;

  // Embedded TONE3000 Sidebar Browser
  bool t3k_logged_in = false;
  std::string t3k_username;
  bool t3k_auth_busy = false;
  bool t3k_auto_load = true;
  uint8_t t3k_source = 0;  // 0=Trending, 1=Downloaded, 2=My Uploads, 3=Local, 4=Newest, 5=Most Downloaded, 6=Top Favorited, 7=Hidden Gems, 8=Shuffle
  uint8_t t3k_gear = 0;    // 0=All, 1=Amp, 2=Amp+Cab, 3=Pedal, 4=IR
  bool t3k_fav_only = false;
  std::string t3k_query;
  std::string t3k_format_filter;  // "", "ir", "nam"
  bool t3k_loading = false;
  bool t3k_loading_more = false;
  bool t3k_has_more = false;
  std::string t3k_browse_error;
  std::vector<assets::Tone3000ToneItem> t3k_items;
  uint64_t t3k_items_revision = 0;
  uint64_t t3k_spotlight_pack_revision = 0;
  uint64_t ext_fx_catalog_revision = 0;
  uint64_t ext_fx_saved_pedals_revision = 0;
  uint64_t user_assets_revision = 0;
  std::string t3k_selected_tone_id;
  std::string t3k_active_model_id;
  std::string t3k_downloading_model_id;
  float t3k_download_progress = 0.0f;
  bool t3k_models_loading = false;
  uint64_t t3k_last_loaded_seq = 0;
  uint8_t t3k_last_loaded_zone = 1;  // 0=PreFx, 1=Amp, 3=Cab
  int32_t t3k_last_loaded_slot_uid = 0;

  // Isolated Spotlight "This Pack" state (never disturbs Tone3000 branch browse list/scroll)
  assets::Tone3000ToneItem t3k_spotlight_pack{};
  std::string t3k_spotlight_pack_active_model_id;
  bool t3k_spotlight_pack_loading = false;
  std::string t3k_spotlight_pack_error;

  // v1.6 Collapsible sidebar & Signal Rail height persistence
  bool sidebar_open = true;
  float sidebar_width_px = 259.0f;
  float t3k_sidebar_width_px = 356.0f;
  float rail_height_offset = 0.0f;
  int t3k_exp_grid_cols = 3;
  int t3k_sb_grid_cols = 2;
  int t3k_list_density = 2;
  bool mouse_wheel_knobs = false;

  // v1.8 Minimalist DAW-Style Looper Drawer
  bool looper_open = false;
  float looper_height_px = 186.0f;
  dsp::LooperSnapshot looper{};

  // v2.0 Community Rigs state
  bool community_open = false;
  uint8_t community_view = 0;   // 0=Feed, 1=Detail, 2=Profile
  uint8_t community_modal = 0;  // 0=None, 1=Publish, 2=SignIn, 3=Tone3000Prompt, 4=Report, 5=EditProfile, 6=DeleteConfirm
  bool community_logged_in = false;
  bool community_auth_busy = false;
  std::string community_user_id;
  bool community_is_admin = false;
  bool community_in_private_circle = false;
  bool community_private_scope = false;
  std::string community_handle;
  std::string community_display_name;
  std::string community_bio;
  std::string community_website_url;
  std::string community_youtube_url;
  std::string community_instagram_url;
  bool community_profile_saving = false;
  std::string community_profile_error;
  std::string community_avatar_url;
  std::unordered_map<std::string, std::string> community_avatar_paths;
  std::string community_auth_error;
  std::string community_query;
  std::string community_category;  // ""=all, dist, crunch, lead, clean, special
  std::string community_sort = "popular";
  bool community_native_only = false;
  bool community_fav_only = false;
  std::string community_compat;    // "", "native", "vst3", "t3k"
  std::string community_rig_type;  // "", "single", "dual", "synth"
  bool community_verified_only = false;
  bool community_featured_only = false;
  std::vector<std::string> community_tags;
  std::vector<assets::CommunityRigItem> community_profile_favorites;
  bool community_loading = false;
  bool community_loading_more = false;
  bool community_has_more = false;
  int community_page = 1;
  int community_total = 0;
  std::string community_error;
  std::string community_toast;
  std::vector<assets::CommunityRigItem> community_items;
  uint64_t community_items_revision = 0;
  assets::CommunityRigItem community_detail_rig{};
  bool community_detail_loading = false;
  bool community_sidebar_open = false;
  uint8_t community_sidebar_tab = 0;  // 0=Info & Chain, 1=Comments
  std::string community_highlight_comment_id;
  std::vector<assets::CommunityCommentItem> community_comments;
  bool community_comments_loading = false;
  bool community_comment_posting = false;
  std::string community_comments_error;
  std::vector<assets::CommunityNotificationItem> community_notifications;
  int community_unread_notifications = 0;
  bool community_notifications_loading = false;
  assets::CommunityUserProfile community_profile{};
  bool community_profile_loading = false;
  uint8_t community_profile_tab = 0;  // 0=Published, 1=Favorites
  // Live Audition state
  bool community_auditioning = false;
  std::string community_audition_rig_id;
  std::string community_audition_slug;
  std::string community_audition_title;
  std::string community_audition_author;
  bool community_resolving_t3k = false;
  std::string community_resolving_label;
  // Saved rig IDs in this session (for instant "Saved" state in grid)
  std::vector<std::string> community_saved_ids;
  // Publish inspection snapshot
  bool community_publishing = false;
  std::string community_publish_error;
  std::vector<std::string> community_publish_blocked_files;
  std::vector<assets::CommunityTone3000Ref> community_publish_t3k_refs;
  std::vector<assets::CommunityExternalPluginRef> community_publish_ext_plugins;
  std::vector<uint8_t> community_publish_preview_png;
  uint64_t community_publish_preview_rev = 0;
  // TONE3000 prompt context
  std::string community_t3k_prompt_title;

  // v1.3 Standalone + Visual MIDI Mapping
  bool is_standalone = false;
  StandaloneAudioState audio_state{};
  std::vector<midi::MidiMapping> midi_mappings;
  bool midi_learn_active = false;
  bool midi_learn_expects_cc = false;
  std::string midi_learn_label;
  int midi_last_note = -1;
  uint64_t midi_last_note_ms = 0;
  uint64_t midi_held_notes_lo = 0;
  uint64_t midi_held_notes_hi = 0;
  uint64_t midi_last_activity_ms = 0;
  std::string midi_toast_title;
  std::string midi_toast_desc;
  uint64_t midi_toast_until_ms = 0;
  std::string midi_active_device_name;
};

class UiHostBridge {
 public:
  virtual ~UiHostBridge() = default;

  virtual void read_snapshot(UiSnapshot& out) = 0;
  virtual void begin_param_gesture(clap_id param_id) = 0;
  virtual void set_param_from_ui(clap_id param_id, double value) = 0;
  virtual void end_param_gesture(clap_id param_id) = 0;

  virtual void select_master_preset(size_t preset_idx) = 0;
  virtual void select_preset_by_id(const std::string& preset_id) = 0;
  virtual void select_drive_preset(size_t preset_idx) = 0;
  virtual void select_cab_preset(size_t preset_idx) = 0;
  virtual void select_delay_preset(size_t preset_idx) = 0;
  virtual void select_reverb_preset(size_t preset_idx) = 0;

  virtual void set_lock(LockSlot slot, bool locked) = 0;
  virtual void set_tuner_enabled(bool enabled) = 0;
  virtual void set_tuner_mute(bool muted) = 0;
  virtual void set_tuner_ref_hz(float /*hz*/) {}
  virtual void set_tuner_live_bar(bool /*enabled*/) {}
  virtual void set_tuner_display_hz(bool /*hz*/) {}
  virtual void tap_tempo() {}
  virtual void set_metronome_enabled(bool /*enabled*/) {}
  virtual void set_metronome_bpm(float /*bpm*/) {}
  virtual void set_tempo_follow_host(bool /*follow*/) {}
  virtual void set_metronome_volume_db(float /*db*/) {}
  virtual void set_metronome_pan(float /*pan*/) {}
  virtual void set_metronome_time_sig(int /*num*/, int /*den*/) {}
  virtual void set_metronome_rhythm(int /*div*/) {}
  virtual void set_metronome_sound(int /*sound*/) {}
  virtual void cycle_metronome_beat_state(int /*beat_idx*/) {}
  virtual void set_output_mono_check(bool /*mono*/) {}
  virtual void set_output_dim_12db(bool /*dim*/) {}
  virtual void set_output_mute(bool /*muted*/) {}
  virtual void trigger_panic() {}
  virtual uint64_t preset_revision() const { return 0; }
  virtual bool toggle_preset_favorite(const std::string& preset_id) = 0;
  virtual bool save_active_user_preset(std::string& out_error) = 0;
  virtual bool save_preset_as(const std::string& folder, const std::string& name,
                              const std::string& color_tag, std::string& out_error) = 0;
  virtual bool save_scene_as_preset(int /*scene_idx*/, const std::string& folder,
                                    const std::string& name, const std::string& color_tag,
                                    std::string& out_error) {
    return save_preset_as(folder, name, color_tag, out_error);
  }
  virtual bool rename_user_preset(const std::string& preset_id, const std::string& new_name,
                                  std::string& out_error) = 0;
  virtual bool duplicate_preset(const std::string& preset_id, std::string& out_error) = 0;
  virtual bool delete_user_preset(const std::string& preset_id, std::string& out_error) = 0;
  virtual bool create_preset_folder(const std::string& folder_name) = 0;
  virtual bool rename_preset_folder(const std::string& /*old_name*/, const std::string& /*new_name*/,
                                    std::string& /*out_clean_name*/, std::string& /*out_error*/) {
    return false;
  }
  virtual bool delete_preset_folder(const std::string& /*folder_name*/, std::string& /*out_error*/) {
    return false;
  }

  virtual std::vector<std::string> preset_folders() const = 0;
  virtual std::vector<std::string> preset_user_folders() const = 0;
  virtual std::vector<assets::PresetEntry> preset_entries() const = 0;
  virtual std::string presets_root_dir() const = 0;

  virtual bool load_custom_file(CustomSlot slot, const std::string& path) = 0;
  virtual bool load_custom_file_in_place(CustomSlot slot, const std::string& path) {
    return load_custom_file(slot, path);
  }
  virtual void clear_custom_file(CustomSlot slot) = 0;

  // Modular Signal Chain (v0.7 + v0.8)
  virtual int32_t add_chain_module(dsp::ModuleType /*type*/, int /*insert_index*/) { return -1; }
  virtual bool remove_chain_module(int32_t /*uid*/) { return false; }
  virtual int32_t duplicate_chain_module(int32_t /*uid*/) { return -1; }
  virtual bool move_chain_item(int32_t /*uid*/, int /*target_rail_index*/) { return false; }
  virtual void set_slot_enabled(int32_t /*uid*/, bool /*enabled*/) {}
  virtual void set_slot_param(int32_t /*uid*/, size_t /*param_idx*/, double /*value*/) {}
  virtual void set_slot_mode(int32_t /*uid*/, int32_t /*mode*/) {}
  virtual void set_slot_seg(int32_t /*uid*/, int32_t /*seg*/) {}
  virtual void set_slot_toggle(int32_t /*uid*/, size_t /*toggle_idx*/, bool /*value*/) {}
  virtual void reset_slot_defaults(int32_t /*uid*/) {}
  virtual void select_drive_preset_for_slot(int32_t /*uid*/, size_t /*preset_idx*/) {}

  // Preset Overhaul (v0.7)
  virtual bool move_preset_to_category(const std::string& /*preset_id*/,
                                       const std::string& /*target_category*/,
                                       std::string& /*out_error*/) {
    return false;
  }
  virtual bool set_preset_tag(const std::string& /*preset_id*/,
                              const std::string& /*color_tag*/,
                              std::string& /*out_error*/) {
    return false;
  }
  virtual bool restore_factory_defaults(std::string& /*out_error*/) { return false; }

  // v0.8 Extensions (+ New Blank, UserAssetLibrary, Per-slot NAM, Replace, Undo/Redo snapshot, A/B FX bypass)
  virtual void load_new_blank_rig() {}
  virtual void rescan_user_assets() {}
  virtual std::vector<assets::UserAssetEntry> user_nams() const { return {}; }
  virtual std::vector<assets::UserAssetEntry> user_irs() const { return {}; }
  virtual bool set_slot_custom_nam(int32_t /*uid*/, const std::string& /*path*/) { return false; }
  virtual void clear_slot_custom_nam(int32_t /*uid*/) {}
  virtual void set_slot_fuzz_factory_nam(int32_t /*uid*/, size_t /*fuzz_idx*/) {}
  virtual void set_slot_cab_b_enabled(bool /*enabled*/) {}
  virtual bool replace_chain_module(int32_t /*uid*/, dsp::ModuleType /*new_type*/) { return false; }
  virtual void restore_chain_snapshot(
      const dsp::ModularChainSnapshot& /*snap*/,
      const std::array<std::string, dsp::kMaxChainItems>& /*custom_paths*/) {}
  virtual void restore_chain_core_assets(
      bool /*is_chain_b*/, const std::string& /*amp_path*/, const std::string& /*cab_a_path*/,
      const std::string& /*cab_b_path*/, const std::string& /*reverb_path*/) {}
  virtual void restore_preset_meta(const std::string& /*id*/, const std::string& /*name*/,
                                   const std::string& /*folder*/, const std::string& /*tag*/,
                                   bool /*dirty*/) {}
  virtual void set_all_fx_temp_bypass(bool /*bypass*/) {}

  // v0.9 Extensions (A/B Compare, Auto-Input Calibrate, EQ Listen) + v1.5 8 Gapless Scenes
  virtual void select_ab_slot(int /*slot*/) {}
  virtual void copy_ab_active_to_inactive() {}
  virtual void select_scene(int /*scene_idx*/) {}
  virtual void copy_scene(int /*src_idx*/, int /*dst_idx*/) {}
  virtual void swap_scenes(int /*a_idx*/, int /*b_idx*/) {}
  virtual void rename_scene(int /*scene_idx*/, const std::string& /*name*/) {}
  virtual void reset_scene(int /*scene_idx*/) {}
  virtual void start_input_calibrate() {}
  virtual void cancel_input_calibrate() {}
  virtual void clear_input_calibrate_status() {}
  virtual void reset_input_gain_unity() {}
  virtual void reset_input_coach() {}
  virtual void set_input_coach_suppressed(bool /*suppressed*/) {}
  virtual void set_input_coach_disabled_permanently(bool /*disabled*/) {}
  virtual void set_eq_listening_notch(int32_t /*uid*/, int /*notch_idx*/) {}
  virtual void set_eq_analyzer_active(int32_t /*uid*/, bool /*active*/) {}
  virtual void set_mb_analyzer_active(int32_t /*uid*/, bool /*active*/) {}
  virtual void set_widener_scope_active(int32_t /*uid*/, bool /*active*/) {}

  // TONE3000 OAuth Select Flow (v0.9 Phase 2)
  virtual void start_tone3000_select(uint8_t /*target_kind*/, int32_t /*slot_uid*/) {}
  virtual void cancel_tone3000_select() {}
  virtual void dismiss_tone3000_status() {}
  virtual void open_tone3000_web(uint8_t /*target_kind*/) {}
  virtual void apply_pending_t3k_new_rig() {}
  virtual void clear_pending_t3k_new_rig() {}

  // Embedded TONE3000 Sidebar Browser
  virtual void t3k_sign_in() {}
  virtual void t3k_sign_out() {}
  virtual void t3k_set_auto_load(bool /*enabled*/) {}
  virtual void t3k_set_browse_params(uint8_t /*source*/, uint8_t /*gear*/, bool /*fav_only*/,
                                     const std::string& /*query*/) {}
  virtual void t3k_apply_branch_state(uint8_t /*source*/, uint8_t /*gear*/, bool /*fav_only*/,
                                      const std::string& /*query*/, const std::string& /*tags_csv*/,
                                      const std::string& /*format_filter*/,
                                      const std::string& /*selected_tone_id*/) {}
  virtual void t3k_fetch_spotlight_pack(const std::string& /*tone_id*/,
                                        const std::string& /*active_model_id*/,
                                        const std::string& /*title*/,
                                        const std::string& /*creator*/,
                                        const std::string& /*gear*/,
                                        const std::string& /*format*/,
                                        const std::string& /*thumbnail_url*/) {}
  virtual void t3k_set_tags(const std::string& /*tags_csv*/) {}
  virtual void t3k_set_format_filter(const std::string& /*format_filter*/) {}
  virtual void t3k_set_search_filters(const std::string& /*makes_csv*/,
                                      const std::string& /*sizes_csv*/,
                                      const std::string& /*architecture*/,
                                      bool /*calibrated*/,
                                      const std::string& /*tags_csv*/,
                                      bool /*trigger_fetch*/ = true) {}
  virtual void t3k_load_more() {}
  virtual void t3k_refresh_catalog() {}
  virtual void t3k_select_tone(const std::string& /*tone_id*/, bool /*auto_load_if_enabled*/) {}
  virtual void t3k_stack_tone(const std::string& /*tone_id*/) {}
  virtual void t3k_load_variant(const std::string& /*tone_id*/, const std::string& /*model_id*/,
                                uint8_t /*target_kind*/, int32_t /*slot_uid*/) {}
  virtual void t3k_toggle_favorite(const std::string& /*tone_id*/, bool /*favorite*/) {}
  virtual void t3k_open_full_catalog(uint8_t /*gear_filter*/) {}
  virtual void t3k_open_tone_page(const std::string& /*tone_id*/) {}
  virtual bool t3k_copy_tone_link(const std::string& /*tone_id*/) { return false; }
  virtual void t3k_open_tone_by_id(const std::string& /*tone_id*/,
                                   const std::string& /*active_model_id*/) {}
  virtual void t3k_cancel_download() {}
  virtual void t3k_clear_error() {}
  virtual void t3k_set_selected_slot_uid(int32_t /*slot_uid*/) {}
  virtual void t3k_step_slot_variation(int32_t /*slot_uid*/, int /*delta*/,
                                       uint8_t /*target_kind_override*/ = 0xFFu) {}
  virtual void set_slot_color(int32_t /*slot_uid*/, uint8_t /*color_idx*/) {}
  virtual void set_slot_custom_label(int32_t /*slot_uid*/, const std::string& /*label*/) {}

  // Wave 3: Spotlight favorites & UI Zoom
  virtual bool toggle_asset_favorite(const std::string& /*key*/) { return false; }
  // Asset folder & batch management + TONE3000 cache cleanup
  virtual bool request_import_folder(bool /*is_ir*/) { return false; }
  virtual int import_folder_path(const std::string& /*dir*/, bool /*is_ir*/) { return 0; }
  virtual bool request_add_linked_folder(bool /*is_ir*/) { return false; }
  virtual bool add_linked_folder_path(const std::string& /*dir*/, bool /*is_ir*/) { return false; }
  virtual bool remove_linked_folder(const std::string& /*dir*/, bool /*is_ir*/) { return false; }
  virtual bool create_user_asset_folder(const std::string& /*parent_dir*/,
                                        const std::string& /*name*/,
                                        bool /*is_ir*/,
                                        std::string& /*out_error*/) { return false; }
  virtual bool rename_user_asset_folder(const std::string& /*folder_path*/,
                                        const std::string& /*new_name*/,
                                        std::string& /*out_error*/) { return false; }
  virtual int move_user_assets_to_folder(const std::vector<std::string>& /*paths*/,
                                         const std::string& /*target_dir*/) { return 0; }
  virtual int trash_user_assets_batch(const std::vector<std::string>& /*paths*/) { return 0; }
  virtual bool trash_user_asset_folder(const std::string& /*folder_path*/,
                                       std::string& /*out_error*/) { return false; }
  virtual int clean_unstarred_t3k_to_cache() { return 0; }
  virtual void set_ui_zoom(float /*zoom*/) {}
  virtual void set_ui_zoom(float zoom, bool /*persist*/) { set_ui_zoom(zoom); }
  virtual void sync_ui_zoom_from_view(float /*zoom*/) {}
  virtual void request_window_size(uint32_t /*w_pt*/, uint32_t /*h_pt*/, bool /*persist*/) {}
  virtual void sync_window_size_from_view(uint32_t /*w_pt*/, uint32_t /*h_pt*/) {}
  virtual void reset_window_size() {}
  virtual void set_sidebar_open(bool /*open*/) {}
  virtual void set_sidebar_width(float /*width_px*/) {}
  virtual void set_t3k_sidebar_width(float /*width_px*/) {}
  virtual void set_rail_height_offset(float /*offset_px*/) {}
  virtual void set_t3k_exp_grid_cols(int /*cols*/) {}
  virtual void set_t3k_sb_grid_cols(int /*cols*/) {}
  virtual void set_t3k_list_density(int /*density*/) {}
  virtual void set_mouse_wheel_knobs(bool /*enabled*/) {}

  // v1.8 / v1.8.1 Looper Drawer & Audio Engine controls
  virtual void set_looper_open(bool /*open*/) {}
  virtual void set_looper_height(float /*height_px*/) {}
  virtual void looper_toggle_record() {}
  virtual void looper_toggle_play() {}
  virtual void looper_stop() {}
  virtual void looper_go_to_start() {}
  virtual void looper_seek(uint64_t /*sample_pos*/) {}
  virtual void looper_set_loop(bool /*enabled*/) {}
  virtual void looper_set_metronome(bool /*enabled*/) {}
  virtual void looper_set_count_in_bars(int /*bars*/) {}
  virtual void looper_set_count_in_mode(int /*mode*/) {}
  virtual void looper_set_click_mode(int /*mode*/) {}
  virtual void looper_set_bpm(float /*bpm*/) {}
  virtual void looper_tap_tempo() {}
  virtual void looper_set_time_sig(int /*num*/, int /*den*/) {}
  virtual void looper_set_sync_bpm(bool /*sync*/) {}
  virtual void looper_set_auto_layer(bool /*enabled*/) {}
  virtual void looper_set_time_selection(uint64_t /*start_sample*/, uint64_t /*end_sample*/) {}
  virtual void looper_clear_time_selection() {}
  virtual void looper_add_layer() {}
  virtual void looper_select_layer(int /*layer_idx*/) {}
  virtual void looper_select_clip(int /*layer_idx*/, int /*clip_idx*/) {}
  virtual void looper_delete_layer(int /*layer_idx*/) {}
  virtual void looper_set_layer_muted(int /*layer_idx*/, bool /*muted*/) {}
  virtual void looper_set_layer_solo(int /*layer_idx*/, bool /*solo*/) {}
  virtual void looper_set_layer_volume(int /*layer_idx*/, float /*volume*/) {}
  virtual void looper_undo_layer() {}
  virtual void looper_scrap() {}
  virtual void looper_clear_all() {}
  virtual void looper_set_active_take(int /*layer_idx*/, int /*take_idx*/) {}
  virtual void looper_move_clip(int /*layer_idx*/,
                                uint64_t /*new_start_sample*/,
                                int /*target_layer_idx*/) {}
  virtual void looper_trim_clip(int /*layer_idx*/,
                                uint64_t /*new_start_sample*/,
                                uint64_t /*new_src_offset*/,
                                uint64_t /*new_clip_length*/) {}
  virtual void looper_set_clip_fades(int /*layer_idx*/,
                                     uint64_t /*fade_in_samples*/,
                                     uint64_t /*fade_out_samples*/) {}
  virtual void looper_toggle_clip_reverse(int /*layer_idx*/) {}
  virtual void looper_split_clip_at_playhead(int /*layer_idx*/) {}
  virtual void looper_duplicate_clip(int /*layer_idx*/,
                                     uint64_t /*target_start_sample*/,
                                     int /*target_layer_idx*/) {}
  virtual void looper_delete_clip(int /*layer_idx*/) {}
  virtual void looper_clear_layer(int /*layer_idx*/) {}
  virtual void looper_crop_to_active_take(int /*layer_idx*/) {}
  virtual void looper_set_viewport(uint64_t /*start_sample*/, uint64_t /*end_sample*/) {}
  virtual bool looper_export_wav(bool /*stems*/, std::string& /*out_message*/) { return false; }
  virtual void looper_export_wav(bool stems) {
    std::string msg;
    looper_export_wav(stems, msg);
  }

  // v1.3 NAM/IR Batch Import, Full Rig Policy & Asset Management
  virtual void set_full_rig_drop_mode(uint8_t /*mode*/) {}
  virtual std::vector<std::string> import_user_files_batch(const std::vector<std::string>& /*paths*/,
                                                           int& out_nams, int& out_irs) {
    out_nams = 0;
    out_irs = 0;
    return {};
  }
  virtual int create_presets_from_nams(const std::vector<std::string>& /*paths*/,
                                       const std::string& /*target_folder*/,
                                       std::string& /*out_first_preset_id*/,
                                       std::string& /*out_error*/) {
    return 0;
  }
  virtual bool rename_user_asset(const std::string& /*old_path*/, const std::string& /*new_stem*/,
                                 std::string& /*out_new_path*/, std::string& /*out_error*/) {
    return false;
  }
  virtual bool trash_user_asset(const std::string& /*path*/, std::string& /*out_error*/) {
    return false;
  }
  virtual void request_open_assets_folder(bool /*is_ir*/) {}
  virtual void request_reveal_file_in_finder(const std::string& /*path*/) {}

  // Platform UI hooks
  virtual void request_open_file_dialog(CustomSlot /*slot*/) {}
  virtual void request_open_slot_nam_dialog(int32_t /*uid*/) {}
  virtual void request_open_slot_vst3_dialog(int32_t /*uid*/) {}
  virtual void request_open_presets_folder() {}
  virtual void request_open_user_data_folder() {}
  virtual void request_open_help_url() {}
  virtual void request_open_user_guide() {}
  virtual void request_open_feedback_url() {}
  virtual bool request_copy_system_info() { return false; }
  virtual void request_check_for_updates() {}
  virtual void set_update_auto_check(bool /*enabled*/) {}
  virtual void dismiss_update_version(const std::string& /*version*/) {}
  virtual void request_open_update_page() {}
  virtual void set_cpu_profile_enabled(bool /*enabled*/) {}
  virtual bool export_rig_bundle(const std::string& /*bundle_path*/, std::string& /*out_error*/) {
    return false;
  }
  virtual bool export_rig_bundle_for_preset(const std::string& /*preset_id*/,
                                            const std::string& /*bundle_path*/,
                                            std::string& /*out_error*/) {
    return false;
  }
  virtual bool import_rig_bundle(const std::string& /*bundle_path*/,
                                 std::vector<std::string>& /*out_missing_plugins*/,
                                 std::string& /*out_preset_name*/,
                                 std::string& /*out_error*/) {
    return false;
  }
  virtual bool request_export_rig_bundle_dialog(std::string& /*out_bundle_name*/,
                                                std::string& /*out_error*/) {
    return false;
  }
  virtual bool request_export_rig_bundle_dialog_for_preset(const std::string& /*preset_id*/,
                                                           std::string& /*out_bundle_name*/,
                                                           std::string& /*out_error*/) {
    return false;
  }
  virtual bool request_import_rig_bundle_dialog(std::vector<std::string>& /*out_missing_plugins*/,
                                                std::string& /*out_preset_name*/,
                                                std::string& /*out_error*/) {
    return false;
  }

  // v1.5 External FX (VST3 / AU)
  virtual void rescan_external_plugins(bool /*force_full*/ = false) {}
  virtual bool load_external_plugin(int32_t /*slot_uid*/,
                                    const extfx::ExternalPluginEntry& /*entry*/) {
    return false;
  }
  virtual bool load_vst3_path_for_slot(int32_t /*slot_uid*/, const std::string& /*path*/) {
    return false;
  }
  virtual void clear_external_plugin(int32_t /*slot_uid*/) {}
  virtual bool open_external_plugin_ui(int32_t /*slot_uid*/) { return false; }
  virtual void close_external_plugin_ui(int32_t /*slot_uid*/) {}
  virtual std::vector<extfx::ExternalParamInfo> list_external_slot_params(int32_t /*slot_uid*/) const {
    return {};
  }
  virtual void bind_external_quick_knob(int32_t /*slot_uid*/, size_t /*knob_idx*/,
                                        uint32_t /*param_id*/, const std::string& /*label*/) {}
  virtual void clear_external_quick_knob(int32_t /*slot_uid*/, size_t /*knob_idx*/) {}
  virtual void swap_external_quick_knobs(int32_t /*slot_uid*/, size_t /*a*/, size_t /*b*/) {}
  virtual void set_external_pedal_color(int32_t /*slot_uid*/, uint8_t /*color_idx*/) {}
  virtual void toggle_external_plugin_favorite(const std::string& /*uid*/) {}
  virtual bool save_external_as_pedal(int32_t /*slot_uid*/, const std::string& /*name*/) {
    return false;
  }
  virtual bool load_saved_external_pedal(const std::string& /*pedal_id*/,
                                         int /*insert_gap_idx*/ = -1) {
    return false;
  }
  virtual bool rename_saved_external_pedal(const std::string& /*pedal_id*/,
                                           const std::string& /*new_name*/) {
    return false;
  }
  virtual bool duplicate_saved_external_pedal(const std::string& /*pedal_id*/) { return false; }
  virtual void set_saved_external_pedal_color(const std::string& /*pedal_id*/,
                                              uint8_t /*color_idx*/) {}
  virtual void delete_saved_external_pedal(const std::string& /*pedal_id*/) {}
  virtual bool request_add_custom_vst3_dir() { return false; }

  // MIDI Mapping (Standalone + Plugin)
  virtual void start_midi_learn_preset(const std::string& /*preset_id*/,
                                       const std::string& /*preset_name*/,
                                       const std::string& /*preset_category*/) {}
  virtual void start_midi_learn_action(midi::MidiTargetKind /*kind*/,
                                       const std::string& /*label*/) {}
  virtual void start_midi_learn_slot(int32_t /*slot_uid*/, const std::string& /*slot_label*/) {}
  virtual void start_midi_learn_slot_typed(int32_t /*slot_uid*/, uint8_t /*module_type*/,
                                           const std::string& /*slot_label*/) {}
  virtual void start_midi_learn_param(uint32_t /*param_id*/, int32_t /*slot_uid*/,
                                      uint8_t /*module_type*/, int /*slot_param_idx*/,
                                      double /*min_val*/, double /*max_val*/,
                                      const std::string& /*label*/) {}
  virtual void cancel_midi_learn() {}
  virtual void bind_preset_to_midi_note(int /*midi_note*/, const std::string& /*preset_id*/,
                                        const std::string& /*preset_name*/,
                                        const std::string& /*preset_category*/) {}
  virtual void bind_action_to_midi_note(int /*midi_note*/, midi::MidiTargetKind /*kind*/,
                                        const std::string& /*label*/) {}
  virtual void clear_midi_note(int /*midi_note*/) {}
  virtual void clear_preset_midi(const std::string& /*preset_id*/) {}
  virtual void clear_slot_midi(int32_t /*slot_uid*/) {}
  virtual void clear_action_midi(midi::MidiTargetKind /*kind*/) {}
  virtual void clear_param_midi(uint32_t /*param_id*/, int32_t /*slot_uid*/,
                                int /*slot_param_idx*/) {}
  virtual void remove_midi_mapping(size_t /*index*/) {}
  virtual void trigger_midi_note_from_ui(int /*midi_note*/) {}

  // Standalone Audio & MIDI Device Settings
  virtual void set_audio_driver(int /*index*/) {}
  virtual void set_audio_input_device(int /*index*/) {}
  virtual void set_audio_input_channel(int /*index*/) {}
  virtual void set_audio_output_device(int /*index*/) {}
  virtual void set_audio_sample_rate(int /*sample_rate*/) {}
  virtual void set_audio_buffer_size(int /*buffer_size*/) {}
  virtual void open_audio_driver_control_panel() {}
  virtual void trigger_audio_test_tone() {}
  virtual void set_midi_input_enabled(int /*index*/, bool /*enabled*/) {}
  virtual void refresh_audio_midi_devices() {}
  virtual void complete_audio_first_launch_setup() {}

  // v1.7 Dual / Stereo Signal Chain & Dual Chain Mixer
  virtual void set_dual_enabled(bool /*enabled*/) {}
  virtual void set_dual_split_mode(int /*mode*/) {}
  virtual void set_active_edit_chain(int /*chain_idx*/) {}  // 0=A, 1=B, 2=Mixer
  virtual void copy_chain_a_to_b() {}
  virtual void swap_chains_a_b() {}
  virtual void set_mix_fader_link(bool /*linked*/) {}
  virtual void set_mix_mono_check(bool /*mono*/) {}
  virtual void apply_mix_pan_preset(int /*preset_idx*/) {}  // 0=Hard L/R, 1=Wide 75%, 2=Center
  virtual void swap_mix_pans() {}
  virtual void enable_dual_with_setup(bool /*mono_blend*/, bool /*duplicate_rig*/,
                                      bool /*keep_fx_inside*/ = false,
                                      int /*split_pre_count*/ = -1) {}
  virtual int32_t move_slot_dual_scope(int32_t uid, int /*src_chain*/, int /*dst_scope*/) {
    return uid;
  }  // dst_scope: 0=PreSplit, 1=ChainA, 2=ChainB, 3=PostMix
  virtual int32_t add_module_shared(dsp::ModuleType /*type*/, uint8_t /*shared_bus*/) { return 0; }

  // v2.0 Community Rigs
  virtual void community_set_open(bool /*open*/) {}
  virtual void community_set_view(uint8_t /*view*/) {}
  virtual void community_set_modal(uint8_t /*modal*/) {}
  virtual void community_sign_in() {}
  virtual void community_cancel_sign_in() {}
  virtual void community_sign_out() {}
  virtual void community_set_filters(const std::string& /*query*/, const std::string& /*category*/,
                                     const std::string& /*sort*/, bool /*native_only*/) {}
  virtual void community_set_extended_filters(
      const std::string& /*query*/, const std::string& /*category*/, const std::string& /*sort*/,
      bool /*fav_only*/, const std::string& /*compat*/, const std::string& /*rig_type*/,
      bool /*verified_only*/, bool /*featured_only*/,
      const std::vector<std::string>& /*tags*/) {}
  virtual void community_set_publish_tags(const std::vector<std::string>& /*tags*/) {}
  virtual void community_fetch_profile_favorites() {}
  virtual void community_refresh_feed() {}
  virtual void community_load_more() {}
  virtual void community_open_detail(const std::string& /*id_or_slug*/) {}
  virtual void community_open_detail_tab(const std::string& /*id_or_slug*/,
                                         uint8_t /*tab*/,
                                         const std::string& /*highlight_comment_id*/ = {},
                                         int /*scope_hint*/ = -1) {}
  virtual void community_close_detail() {}
  virtual void community_set_sidebar_tab(uint8_t /*tab*/) {}
  virtual void community_post_comment(const std::string& /*rig_id*/,
                                      const std::string& /*body*/,
                                      const std::string& /*parent_id*/ = {}) {}
  virtual void community_delete_comment(const std::string& /*rig_id*/,
                                        const std::string& /*comment_id*/) {}
  virtual void community_refresh_notifications() {}
  virtual void community_mark_notification_read(const std::string& /*notification_id*/) {}
  virtual void community_mark_all_notifications_read() {}
  virtual void community_open_profile(const std::string& /*handle*/) {}
  virtual void community_audition_rig(const std::string& /*id_or_slug*/,
                                      bool /*allow_without_t3k*/ = false) {}
  virtual void community_exit_audition() {}
  virtual void community_save_rig_to_presets(const std::string& /*id_or_slug*/,
                                             bool /*allow_without_t3k*/ = false) {}
  virtual void community_toggle_favorite(const std::string& /*rig_id*/, bool /*favorite*/) {}
  virtual void community_report_rig(const std::string& /*rig_id*/, const std::string& /*reason*/) {}
  virtual void community_delete_rig(const std::string& /*rig_id*/) {}
  virtual void community_open_publish_modal() {}
  virtual void community_set_private_scope(bool /*is_private*/) {}
  virtual void community_create_circle_invite() {}
  virtual void community_publish_current_rig(const std::string& /*title*/,
                                             const std::string& /*category*/,
                                             const std::string& /*note*/,
                                             const std::string& /*gear_meta*/,
                                             bool /*is_private*/ = false) {}
  virtual void community_update_rig(const std::string& /*rig_id*/,
                                    const std::string& /*title*/,
                                    const std::string& /*category*/,
                                    const std::string& /*note*/,
                                    const std::string& /*gear_meta*/,
                                    const std::vector<std::string>& /*tags*/,
                                    const std::vector<uint8_t>& /*custom_cover_png*/) {}
  virtual bool community_pick_cover_image(std::vector<uint8_t>& /*out_png_640x360*/) {
    return false;
  }
  virtual void community_resume_pending_t3k(bool /*load_without_amp*/) {}
  virtual bool community_copy_rig_link(const std::string& /*slug*/) { return false; }
  virtual bool community_copy_profile_link(const std::string& /*handle*/) { return false; }
  virtual void community_open_rig_in_browser(const std::string& /*slug*/) {}
  virtual void community_set_toast(const std::string& /*msg*/) {}
  virtual void community_set_publish_board_png(const std::vector<uint8_t>& /*png_bytes*/) {}
  virtual void community_upload_avatar() {}
  virtual void community_update_profile(const std::string& /*display_name*/,
                                        const std::string& /*bio*/,
                                        const std::string& /*website_url*/,
                                        const std::string& /*youtube_url*/,
                                        const std::string& /*instagram_url*/) {}
  virtual void community_open_external_url(const std::string& /*url*/) {}
};

}  // namespace rt_amp::ui
