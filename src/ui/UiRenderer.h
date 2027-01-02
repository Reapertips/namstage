#pragma once

#include "dsp/ModularTypes.h"
#include "plugin/rt_amp_ids.h"
#include "ui/UiState.h"
#include "ui/UiTokens.h"

#include <blend2d/blend2d.h>

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <list>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace rt_amp::ui {

enum ModMask : uint32_t {
  kModNone = 0u,
  kModShift = 1u << 0,
  kModAlt = 1u << 1,
  kModCmd = 1u << 2,
  kModCtrl = 1u << 3,
};

enum class UiCursorHint {
  kDefault,
  kPointer,
  kCopy,
  kDelete,
  kDrag,
  kResizeNwSe,
  kResizeNs,
  kResizeEw,
};

struct UiDragPayload {
  int total_count = 0;
  int nam_count = 0;
  int ir_count = 0;
  bool single_is_full_rig = false;
  std::string label;
};

struct UiRect {
  float x = 0.0f;
  float y = 0.0f;
  float w = 0.0f;
  float h = 0.0f;

  bool empty() const noexcept { return w <= 0.0f || h <= 0.0f; }
  bool contains(float px, float py) const noexcept {
    return px >= x && px <= (x + w) && py >= y && py <= (y + h);
  }
};

struct UiKnobSpec {
  clap_id param_id = 0;
  int32_t slot_uid = 0;
  size_t slot_param_idx = 0;
  double slot_min = 0.0;
  double slot_max = 100.0;
  double slot_default = 0.0;
  bool slot_bipolar = false;
  bool slot_log = false;
  bool slot_inverted = false;
  uint8_t slot_decimals = 0;
  const char* slot_unit = "";
  double neutral_tick_norm = -1.0;
  bool is_delay_synced = false;
  bool fx_zero_means_off = false;
  bool fill_from_top = false;
  bool is_dimmed = false;
  bool is_sky = false;
  const char* label = "";
  float center_x = 0.0f;
  float center_y = 0.0f;
  float diameter = kHeroKnobPx;
  dsp::ModuleType family_type = dsp::ModuleType::kAmp;
  bool is_pedal_knob = false;
  bool horizontal_label = false;
  uint32_t arc_override_col = 0;
  uint32_t val_override_col = 0;
};

struct UiKnobHit {
  UiKnobSpec spec;
  UiRect cell_rect;
  UiRect meter_bar_rect;
  int group_id = 0;  // 0=editor, 1=bottom bar, 2=gate popover, 3=eq notch strip
};

struct UiToggleHit {
  clap_id param_id = 0;
  int32_t slot_uid = 0;
  size_t toggle_idx = 0;  // 0..2 slot toggle, 100 = cab_b enable, 200 = cab_b remove
  bool is_power = false;
  bool is_seg_switch = false;
  bool active = false;
  const char* label = "";
  UiRect rect;
};

struct UiDropdownHit {
  enum class Kind {
    kPresetRow,
    kSlotModel,
    kSlotCabA,
    kSlotCabB,
    kSlotMode,
    kSlotPreset,
    kEqCurve,
    kSlotCustomImport,
    kSlotCustomClear,
  };
  Kind kind = Kind::kSlotModel;
  int32_t slot_uid = 0;
  UiRect rect;
};

struct UiEqFaderHit {
  clap_id param_id = 0;
  int32_t slot_uid = 0;
  size_t band = 0;  // 0..5 bands, 6 = level
  UiRect track_rect;
  UiRect cell_rect;
};

struct UiMenuItemHit {
  UiRect rect;
  int action_kind = 0;  // 0=header, 1=preset/model/ir, 2=import, 3=folder/sub, 4=preset menu, 5=tile menu, 6=curve
  int item_index = -1;
  bool selected = false;
  bool destructive = false;
  std::string str_arg;
};

struct UiBrowserRowHit {
  UiRect row_rect;
  UiRect star_rect;
  std::string preset_id;
  bool has_star = false;
};

struct UiBrowserChipHit {
  UiRect rect;
  std::string folder;
  bool selected = false;
};

struct UiSectionHeaderHit {
  UiRect rect;
  std::string section;
  bool is_custom = false;
  bool expanded = false;
  float group_top_y = 0.0f;
  float group_bot_y = 0.0f;
};

enum class OverlayKind {
  kNone,
  kGatePopover,
  kCpuBreakdownPopover,
  kInputPopover,
  kOutputPopover,
  kTunerPopover,
  kMetronomePopover,
  kMetronomeSoundMenu,
  kMetronomeRhythmMenu,
  kTunerRefMenu,
  kUiZoomMenu,
  kUiZoomSubmenu,
  kRailAddMenu,
  kSaveMenu,
  kSlotModeMenu,
  kSlotPresetMenu,
  kEqCurveMenu,
  kPresetContextMenu,
  kPresetMoveSubmenu,
  kPresetToneSubmenu,
  kSidebarSectionContextMenu,
  kAssetContextMenu,
  kAssetFolderContextMenu,
  kAssetMoveFolderSubmenu,
  kRailTileMenu,
  kRailReplaceSubmenu,
  kExtFxColorSubmenu,
  kSavedPedalContextMenu,
  kNewBlankConfirmModal,
  kRestoreFactoryConfirmModal,
  kT3kNewRigConfirmModal,
  kUpdateAvailableModal,
  kAboutModal,
  kSaveAsModal,
  kRenameModal,
  kNewSectionModal,
  kRenameSectionModal,
  kDeleteSectionConfirmModal,
  kRenameAssetModal,
  kNewAssetFolderModal,
  kRenameAssetFolderModal,
  kFullRigDropModal,
  kAudioSettingsModal,
  kAudioDriverMenu,
  kAudioInputMenu,
  kAudioChannelMenu,
  kAudioOutputMenu,
  kAudioSampleRateMenu,
  kAudioBufferMenu,
  kMidiKeyMenu,
  kMidiAddMenu,
  kMidiListRowMenu,
  kMidiDeviceMenu,
  kKnobContextMenu,
  kExtFxPickerPopover,
  kExtFxParamPickerPopover,
  kSceneContextMenu,
  kRenameSceneModal,
  kSaveExtFxPedalModal,
  kRenameSavedPedalModal,
  kRenameSlotLabelModal,
  kDirtyPresetSwitchModal,
  kConfirmDeleteSavedPedalModal,
  kConfirmResetSceneModal,
  kT3kSourceMenu,
  kT3kGearMenu,
  kT3kAccountMenu,
  kT3kToneContextMenu,
  kPresetPopover,
  kPedalCardMenu,
  kDualSplitPopover,
  kDualScopeMenu,
  kLooperExportPopover,
  kLooperTimeSigPopover,
  kLooperCountInPopover,
  kLooperLoopLenPopover,
  kLooperMorePopover,
  kLooperTakePopover,
  kLooperClipContextMenu,
  kLooperBpmPopover,
  kLooperLayerContextMenu,
  kConfirmClearLooperModal,
  kKnobValueModal,
  kBoardCanvasMenu,
};

enum class SidebarTab {
  kPresets = 0,
  kModules = 1,
  kTone3000 = 2,
};

enum class SpotlightTarget {
  kNone = 0,
  kAmpModel,
  kCabAIr,
  kCabBIr,
  kFuzzNam,
  kDriveNam,
  kCompNam,
  kNamPedal,
  kReverbIr,
};

enum class StageZone : uint8_t {
  kPreFx = 0,
  kAmp = 1,
  kFxLoop = 2,
  kCab = 3,
  kPostFx = 4,
  kMix = 5,
  kPreSplit = 6,
  kPostMix = 7,
};

struct PedalCardLayout {
  int32_t slot_uid = 0;
  dsp::ModuleType type = dsp::ModuleType::kComp;
  bool enabled = true;
  bool is_stomp_3pdt = true;
  UiRect rect{};
  UiRect power_btn{};

  UiRect model_prev_btn{};
  UiRect model_center_btn{};
  UiRect model_next_btn{};
  UiDropdownHit::Kind model_kind = UiDropdownHit::Kind::kSlotModel;
  bool has_model_chip = false;

  UiRect engine_btn{};
  bool engine_is_nam = false;

  UiRect slide_toggle_rect{};
  UiRect slide_track_rect{};

  std::array<UiRect, 4> seg_btns{};
  int seg_count = 0;
  UiRect phaser_stage_btn{};

  UiRect cab_a_prev_btn{};
  UiRect cab_a_dd{};
  UiRect cab_a_next_btn{};
  UiRect cab_b_pwr_btn{};
  UiRect cab_b_prev_btn{};
  UiRect cab_b_dd{};
  UiRect cab_b_next_btn{};

  UiRect eq_bands_tab{};
  UiRect eq_notches_tab{};
  UiRect eq_prev_btn{};
  UiRect eq_curve_btn{};
  UiRect eq_next_btn{};
  UiRect eq_flat_btn{};
  UiRect eq_graph_rect{};
  UiRect eq_plot_rect{};
  UiRect eq_strip_rect{};
  std::array<UiRect, 3> eq_notch_pills{};
  UiRect eq_notch_listen_btn{};
  UiRect eq_notch_active_btn{};
  std::array<float, 3> eq_notch_node_x{};
  std::array<float, 3> eq_notch_node_y{};
  UiRect eq_chug_slider_track{};
  UiRect eq_chug_slider_hit{};

  UiRect meter_row_rect{};
  UiRect hover_menu_btn{};
  UiRect hover_remove_btn{};
  UiRect dual_scope_btn{};
  uint8_t dual_scope_kind = 0;  // 0=none, 1=Pre-Split, 2=Chain A, 3=Chain B, 4=Post-Mix

  // v1.5 External FX card hit rects
  UiRect extfx_picker_btn{};
  UiRect extfx_open_ui_btn{};
  UiRect extfx_browse_btn{};
  UiRect extfx_choose_btn{};
  UiRect extfx_quick_add_btn{};
  UiRect extfx_quick_bind_btn{};
  std::array<UiRect, 6> extfx_quick_assign_btns{};
  std::array<UiRect, 6> extfx_quick_hit_rects{};
  std::array<UiRect, 6> extfx_quick_toggle_rects{};
  std::array<UiRect, 3> extfx_util_rects{};  // 0=In, 1=Mix, 2=Out quiet bar
  UiRect extfx_phase_btn{};

  // Multiband Drive card hit rects
  UiRect mb_spectrum_rect{};
  std::array<UiRect, 3> mb_band_zone_rects{};
  std::array<UiRect, 2> mb_xover_pill_rects{};
  std::array<UiRect, 3> mb_band_tab_rects{};
  UiRect mb_mode_prev_btn{};
  UiRect mb_mode_center_btn{};
  UiRect mb_mode_next_btn{};
  UiRect mb_bias_btn{};
};

struct UiLayout {
  float width = static_cast<float>(kWinWidth);
  float height = static_cast<float>(kWinHeight);

  // Primary Layout C + v1.6 Global Header regions
  UiRect global_header;
  UiRect hdr_sidebar_toggle_btn;
  UiRect hdr_brand_btn;
  UiRect hdr_community_btn;
  UiRect hdr_notif_btn;
  UiRect hdr_undo_btn;
  UiRect hdr_redo_btn;
  UiRect sidebar_rect;
  UiRect sidebar_resize_handle;
  UiRect signal_rail;
  UiRect editor_canvas;
  UiRect bottombar;

  // Backward-compatible aliases queried by host/tests
  UiRect topbar;
  UiRect modules_sidebar;

  // Top Signal Rail
  UiRect rail_viewport;
  UiRect rail_scroll_left_btn;
  UiRect rail_scroll_right_btn;
  UiRect rail_split_slot_btn;
  UiRect rail_split_node;
  UiRect rail_mix_node;
  UiRect rail_add_btn;
  UiRect rail_chain_b_add_btn;
  UiRect rail_presplit_add_btn;
  UiRect rail_postmix_add_btn;
  UiRect rail_presplit_drop_rect;
  UiRect rail_postmix_drop_rect;
  UiRect rail_gap_add_btn;
  UiRect rail_overflow_badge_rect;
  UiRect rail_chain_a_row;
  UiRect rail_chain_b_row;
  UiRect rail_chain_a_badge_btn;
  UiRect rail_chain_b_badge_btn;
  UiRect rail_resize_handle;
  UiRect rail_drop_slot_rect;
  int rail_drop_slot_chain = 0;
  uint8_t rail_drop_slot_shared_bus = 0;
  struct RailTileHit {
    int32_t uid = 0;
    uint8_t chain_idx = 0;
    uint8_t shared_bus = 0;  // 0=chain-local, 1=Pre-Split, 2=Post-Mix
    dsp::ModuleType type = dsp::ModuleType::kAmp;
    uint8_t inst_idx = 0;
    bool enabled = true;
    bool is_core = false;
    bool selected = false;
    bool multi_selected = false;
    bool in_active_zone = false;
    UiRect rect;
    UiRect power_rect;
  };
  std::vector<RailTileHit> rail_tiles;
  std::array<float, dsp::kMaxChainItems + 1> rail_gap_x{};
  std::array<int, dsp::kMaxChainItems + 1> rail_gap_chain_idx{};
  int rail_gap_count = 0;
  std::array<float, dsp::kMaxChainItems + 1> rail_b_gap_x{};
  std::array<int, dsp::kMaxChainItems + 1> rail_b_gap_chain_idx{};
  int rail_b_gap_count = 0;
  std::array<float, dsp::kMaxChainItems + 1> rail_pre_gap_x{};
  int rail_pre_gap_count = 0;
  std::array<float, dsp::kMaxChainItems + 1> rail_post_gap_x{};
  int rail_post_gap_count = 0;
  uint8_t rail_density = 0;  // 0 = Comfortable (with subtitle), 1 = Compact Snug (no subtitle)

  // Left Sidebar: Segmented Header
  UiRect tab_presets_btn;
  UiRect tab_modules_btn;
  UiRect tab_tone3000_btn;

  // Presets Sidebar Controls
  UiRect preset_prev_btn;
  UiRect preset_btn;
  UiRect preset_hdr_fav_btn;
  UiRect preset_next_btn;
  UiRect preset_new_blank_btn;
  UiRect preset_save_btn;
  UiRect preset_save_caret_btn;
  UiRect preset_search_btn;
  UiRect preset_fav_filter_btn;
  UiRect preset_collapse_all_btn;
  UiRect preset_search_box;
  UiRect preset_search_clear_btn;
  UiRect preset_error_close_btn;
  UiRect preset_list_rect;
  std::vector<UiBrowserChipHit> sidebar_cat_chips;
  std::vector<UiSectionHeaderHit> sidebar_section_headers;
  std::vector<UiBrowserRowHit> sidebar_preset_rows;
  UiRect sidebar_new_section_btn;
  UiRect preset_t3k_btn;
  UiRect preset_t3k_banner_rect;
  UiRect preset_t3k_retry_btn;
  UiRect preset_t3k_web_btn;
  UiRect preset_t3k_cancel_btn;

  // Modules Sidebar Controls
  UiRect modules_list_rect;
  struct SidebarModHit {
    dsp::ModuleType type = dsp::ModuleType::kComp;
    UiRect rect;
    std::string saved_pedal_id;
    std::string label;
    uint8_t color_idx = 0;
  };
  std::vector<SidebarModHit> sidebar_mods;

  // TONE3000 Sidebar Controls
  UiRect t3k_signin_btn;
  UiRect t3k_account_btn;
  UiRect t3k_util_strip;
  UiRect t3k_random_btn;
  UiRect t3k_autoload_btn;
  UiRect t3k_search_box;
  UiRect t3k_search_clear_btn;
  UiRect t3k_fav_filter_btn;
  UiRect t3k_source_dd;
  UiRect t3k_gear_dd;
  std::vector<UiBrowserChipHit> t3k_gear_tabs;
  UiRect t3k_rail_rect;
  std::vector<UiBrowserChipHit> t3k_rail_btns;
  std::vector<uint8_t> t3k_rail_gears;
  UiRect t3k_filters_btn;
  UiRect t3k_view_grid_btn;
  UiRect t3k_view_list_btn;
  UiRect t3k_expand_tab_btn;
  UiRect t3k_collapse_btn;
  UiRect t3k_grid_size_slider;
  UiRect t3k_density_dec_btn;
  UiRect t3k_density_inc_btn;
  UiRect t3k_expanded_panel_rect;
  UiRect t3k_inspector_rect;
  UiRect t3k_insp_primary_btn;
  UiRect t3k_insp_secondary_btn;
  UiRect t3k_insp_open_web_btn;
  UiRect t3k_insp_captures_rect;
  UiRect t3k_insp_scrollbar_track;
  UiRect t3k_insp_scrollbar_thumb;
  float t3k_insp_captures_max_scroll = 0.0f;
  std::vector<UiBrowserChipHit> t3k_format_chips;
  UiRect t3k_tags_bar_rect;
  UiRect t3k_tags_toggle_btn;
  UiRect t3k_tags_clear_btn;
  std::vector<UiBrowserChipHit> t3k_tag_chips;
  UiRect t3k_filters_drawer_rect;
  UiRect t3k_filters_reset_btn;
  std::vector<UiBrowserChipHit> t3k_inst_chips;
  std::vector<UiBrowserChipHit> t3k_arch_chips;
  UiRect t3k_qual_cal_btn;
  std::vector<UiBrowserChipHit> t3k_make_chips;
  std::string t3k_make_section_label;
  UiRect t3k_creator_bar_rect;
  UiRect t3k_creator_clear_btn;
  UiRect t3k_list_rect;
  UiRect t3k_retry_btn;
  UiRect t3k_inline_signin_btn;
  UiRect t3k_load_more_btn;
  UiRect t3k_blank_rig_btn;
  UiRect t3k_explore_btn;
  UiRect t3k_footer_rect;
  UiRect t3k_powered_by_btn;
  struct T3kChipHit {
    std::string model_id;
    std::string label;
    UiRect rect;
    bool active = false;
  };
  struct T3kCardHit {
    size_t item_idx = 0;
    std::string tone_id;
    std::string title;
    std::string gear;
    std::string format;
    UiRect rect;
    UiRect star_rect;
    UiRect stack_rect;
    UiRect creator_rect;
    std::vector<T3kChipHit> chips;
    std::vector<T3kChipHit> tag_chips;
    bool is_grid = false;
    UiRect tray_rect;
    float tray_caret_x = 0.0f;
  };
  std::vector<T3kCardHit> t3k_cards;
  std::vector<T3kChipHit> t3k_insp_variant_rows;

  // Contextual Spotlight (over Sidebar + scrim over Canvas/Rail)
  UiRect spotlight_back_btn;
  UiRect spotlight_folder_btn;
  UiRect spotlight_import_btn;
  UiRect spotlight_t3k_btn;
  UiRect spotlight_t3k_banner_rect;
  UiRect spotlight_t3k_retry_btn;
  UiRect spotlight_t3k_web_btn;
  UiRect spotlight_t3k_cancel_btn;
  UiRect spotlight_rescan_btn;
  UiRect spotlight_search_box;
  UiRect spotlight_search_clear_btn;
  UiRect spotlight_fav_btn;
  UiRect spotlight_new_folder_btn;
  UiRect spotlight_link_folder_btn;
  UiRect spotlight_active_folder_pin_btn;
  std::string spotlight_active_folder_dir;
  UiRect spotlight_root_drop_hdr_rect;
  UiRect spotlight_batch_bar;
  UiRect spotlight_batch_move_btn;
  UiRect spotlight_batch_trash_btn;
  UiRect spotlight_batch_clear_btn;
  UiRect spotlight_t3k_acct_btn;
  UiRect spotlight_t3k_signin_btn;
  UiRect spotlight_t3k_source_dd;
  UiRect spotlight_t3k_explore_btn;
  std::vector<UiBrowserChipHit> spotlight_t3k_amp_chips;
  UiRect spotlight_list_rect;
  std::vector<UiBrowserChipHit> spotlight_scopes;
  std::vector<UiBrowserChipHit> spotlight_chips;
  std::vector<T3kCardHit> spotlight_t3k_cards;
  UiRect spotlight_t3k_inline_signin_btn;
  UiRect spotlight_t3k_retry_btn_in_list;
  UiRect spotlight_t3k_powered_by_btn;
  UiRect spotlight_pack_hero_rect;
  UiRect spotlight_pack_list_rect;
  UiRect spotlight_pack_footer_rect;
  UiRect spotlight_pack_show_t3k_btn;
  std::vector<T3kChipHit> spotlight_pack_rows;
  struct SpotlightRowHit {
    int item_index = -1;     // factory index or -1 for user asset / clear / folder
    bool is_user = false;
    bool is_analog = false;  // Fuzz analog modes 0..3
    bool is_clear = false;
    bool is_full_rig = false;
    bool is_folder = false;
    bool is_linked = false;
    bool is_linked_root = false;
    std::string path;
    std::string label;
    std::string fav_key;
    std::string folder_key;  // expand/collapse key when is_folder == true
    UiRect rect;
    UiRect star_rect;
  };
  std::vector<SpotlightRowHit> spotlight_rows;

  // Editor Canvas Stage (4-Zone Multi-Pedalboard)
  UiRect canvas_brand_btn;
  UiRect hdr_midi_btn;
  UiRect hdr_settings_btn;
  struct ZoneTabHit {
    StageZone zone = StageZone::kAmp;
    UiRect rect{};
    const char* label = "";
    int count = 0;
    bool active = false;
  };
  std::vector<ZoneTabHit> zone_tabs;
  struct BoardZoneHeader {
    StageZone zone = StageZone::kAmp;
    const char* label = "";
    float x = 0.0f;
    float y = 0.0f;
    float w = 0.0f;
    bool active = false;
  };
  std::vector<BoardZoneHeader> board_zone_headers;
  std::vector<float> board_zone_divider_x;
  UiRect board_scrubber_track;
  UiRect board_scrubber_thumb;
  UiRect board_scrubber_hit;
  UiRect multi_bar_rect;
  UiRect multi_bar_count_rect;
  UiRect multi_bar_bypass_btn;
  UiRect multi_bar_dup_btn;
  UiRect multi_bar_remove_btn;
  UiRect multi_bar_clear_btn;
  std::vector<PedalCardLayout> visible_cards;
  UiRect board_scroll_left_btn;
  UiRect board_scroll_right_btn;
  UiRect board_add_right_btn;
  UiRect board_add_left_btn;
  std::array<float, dsp::kMaxChainItems + 1> board_gap_x{};
  std::array<float, dsp::kMaxChainItems + 1> board_gap_half_w{};
  int board_gap_count = 0;
  UiRect board_gap_add_btn;
  UiRect board_drop_slot_rect;
  UiRect empty_zone_add_btn;
  float board_scale = 1.0f;
  float board_pivot_x = 0.0f;
  float board_pivot_y = 0.0f;

  // Dual Chain Switcher & Mixer & Split Popover (v1.7)
  UiRect chain_sw_pill;
  UiRect chain_sw_a_btn;
  UiRect chain_sw_b_btn;
  struct DualMixerStripLayout {
    UiRect card;
    UiRect badge_rect;
    UiRect meter_well;
    UiRect fader_zone;
    UiRect fader_track;
    UiRect fader_cap;
    UiRect db_readout;
    UiKnobSpec pan_knob;
    UiKnobSpec delay_knob;
    UiRect phase_btn;
    UiRect mute_btn;
    UiRect solo_btn;
  };
  UiRect dual_mixer_card;
  UiRect dual_mixer_link_btn;
  UiRect dual_mixer_mono_btn;
  std::array<DualMixerStripLayout, 2> dual_mixer_strips{};
  UiRect dual_mixer_blend_col;
  UiKnobSpec dual_mixer_blend_knob{};
  UiRect dual_mixer_pan_hard_btn;
  UiRect dual_mixer_pan_wide_btn;
  UiRect dual_mixer_pan_center_btn;
  UiRect dual_mixer_pan_swap_btn;
  UiRect dual_mixer_copy_ab_btn;
  UiRect dual_mixer_swap_ab_btn;
  UiRect dual_split_popover_panel;
  UiRect dual_split_route_stereo_btn;
  UiRect dual_split_route_mono_btn;
  UiRect dual_split_dup_btn;
  UiRect dual_split_fresh_btn;
  UiRect dual_split_keep_fx_chk;
  UiRect dual_split_apply_btn;
  std::array<UiRect, 4> dual_split_mode_items{};
  UiRect dual_split_exit_a_item;
  UiRect dual_split_exit_b_item;

  // Floating Header Preset Popover (v1.6)
  UiRect preset_popover_rect;
  UiRect preset_popover_search_box;
  UiRect preset_popover_search_clear_btn;
  UiRect preset_popover_fav_btn;
  UiRect preset_popover_list_rect;
  UiRect preset_popover_new_btn;
  UiRect preset_popover_save_as_btn;
  UiRect preset_popover_delete_btn;
  std::vector<UiSectionHeaderHit> popover_section_headers;
  std::vector<UiBrowserRowHit> popover_preset_rows;

  // Legacy / focused-card aliases kept synced for existing shell/popover checks
  UiRect editor_card;
  UiRect editor_power_btn;
  UiRect editor_stepper_prev_btn;
  UiRect editor_stepper_next_btn;
  UiRect editor_cab_a_prev_btn;
  UiRect editor_cab_a_dd;
  UiRect editor_cab_a_next_btn;
  UiRect editor_cab_b_pwr_btn;
  UiRect editor_cab_b_prev_btn;
  UiRect editor_cab_b_dd;
  UiRect editor_cab_b_next_btn;
  UiRect editor_eq_prev_btn;
  UiRect editor_eq_curve_btn;
  UiRect editor_eq_next_btn;
  UiRect editor_eq_flat_btn;
  UiRect editor_eq_bands_tab;
  UiRect editor_eq_notches_tab;
  UiRect editor_eq_graph_rect;
  UiRect editor_eq_plot_rect;
  UiRect editor_eq_strip_rect;
  std::array<UiRect, 3> editor_eq_notch_pills{};
  UiRect editor_eq_notch_listen_btn;
  UiRect editor_eq_notch_active_btn;
  std::array<float, 3> editor_eq_notch_node_x{};
  std::array<float, 3> editor_eq_notch_node_y{};
  UiRect editor_eq_chug_slider_track;
  UiRect editor_eq_chug_slider_hit;
  UiRect ab_bar_rect;
  UiRect ab_a_btn;
  UiRect ab_b_btn;
  UiRect ab_copy_btn;
  UiRect tooltip_rect;
  UiRect resize_grip_rect;
  std::array<UiRect, 4> editor_seg_btns{};
  int editor_seg_count = 0;

  // Bottom Two-Tier Footer (v1.4)
  UiRect bottom_tier1;
  UiRect bottom_tier2;
  std::array<float, 5> tier1_dividers{226.0f, 396.0f, 548.0f, 636.0f, 790.0f};
  UiRect in_meter_rect;
  UiRect in_popover_btn;
  UiRect in_lock_btn;
  UiRect gate_pwr_btn;
  UiRect gate_lock_btn;
  UiRect gate_gr_rect;
  UiRect gate_popover_btn;
  UiRect transpose_lock_btn;
  UiRect input_mode_toggle_rect;
  UiRect doubler_pwr_btn;
  UiRect doubler_lock_btn;
  UiRect tuner_rect;
  UiRect tuner_pwr_btn;
  UiRect tuner_mute_btn;
  UiRect out_meter_rect;
  UiRect out_popover_btn;
  UiRect out_lock_btn;
  UiRect out_mute_btn;
  UiRect out_panic_btn;

  // Tier 2 Utility Strip
  UiRect util_tuner_btn;
  UiRect util_tap_btn;
  UiRect util_bpm_btn;
  UiRect util_bpm_lock_btn;
  UiRect util_metro_btn;
  UiRect util_metro_play_btn;
  UiRect util_midi_btn;
  UiRect util_looper_btn;
  UiRect util_settings_btn;
  UiRect util_help_btn;
  std::array<UiRect, kNumScenes> util_scene_btns{};
  UiRect util_cpu_btn;
  UiRect util_audio_info_btn;

  // Dynamic widget hit lists
  std::vector<UiKnobHit> knobs;
  std::vector<UiToggleHit> toggles;
  std::vector<UiDropdownHit> dropdowns;
  std::vector<UiEqFaderHit> eq_faders;

  // Popovers & Modals
  struct UiCpuRowHit {
    UiRect row_rect;
    UiRect pwr_btn;
    int32_t uid = 0;
    bool enabled = true;
  };
  UiRect cpu_popover_rect;
  std::vector<UiCpuRowHit> cpu_popover_rows;
  UiRect gate_popover_rect;
  UiRect gate_nat_btn;
  UiRect gate_tight_btn;
  UiRect input_popover_rect;
  UiRect input_cal_btn;
  UiRect input_unity_btn;
  UiRect input_pop_lock_btn;
  UiRect input_coach_rect;
  UiRect feedback_banner_rect;
  UiRect feedback_unmute_btn;
  UiRect feedback_settings_btn;
  UiRect input_coach_close_btn;
  UiRect input_coach_primary_btn;
  UiRect input_coach_secondary_btn;
  UiRect input_coach_never_btn;
  UiRect output_popover_rect;
  UiRect output_mono_btn;
  UiRect output_dim_btn;
  UiRect output_mute_pop_btn;
  UiRect output_reset_btn;

  // v1.4 Tuner & Metronome Popovers
  UiRect tuner_popover_rect;
  UiRect tuner_pop_mute_btn;
  UiRect tuner_pop_close_btn;
  UiRect tuner_pop_cents_btn;
  UiRect tuner_pop_hz_btn;
  UiRect tuner_pop_live_btn;
  UiRect tuner_pop_ref_btn;
  UiRect tuner_pop_ref_up_btn;
  UiRect tuner_pop_ref_down_btn;

  UiRect metro_popover_rect;
  UiRect metro_pop_close_btn;
  UiRect metro_pop_timesig_dd;
  UiRect metro_pop_sound_dd;
  UiRect metro_pop_rhythm_dd;
  UiRect metro_pop_bpm_hit;
  UiRect metro_pop_bpm_up_btn;
  UiRect metro_pop_bpm_down_btn;
  UiRect metro_pop_tap_btn;
  UiRect metro_pop_play_btn;
  std::array<UiRect, 16> metro_beat_dots{};
  UiRect menu_popup_rect;
  std::vector<UiMenuItemHit> menu_items;
  UiRect modal_box_rect;
  UiRect modal_input_rect;
  UiRect modal_confirm_btn;
  UiRect modal_cancel_btn;
  UiRect modal_discard_btn;
  UiRect modal_remember_chk_btn;
  UiRect modal_close_btn;
  std::vector<UiBrowserChipHit> modal_cat_chips;
  std::vector<UiBrowserChipHit> modal_tone_chips;
  UiRect modal_new_folder_btn{};

  // v1.3 MIDI Keyboard/List Dock & Audio Settings Sheet
  UiRect midi_learn_banner_rect;
  UiRect midi_learn_cancel_btn;
  UiRect midi_dock_rect;
  UiRect midi_dock_device_btn;
  UiRect midi_dock_live_badge;
  UiRect midi_dock_oct_down_btn;
  UiRect midi_dock_oct_up_btn;
  UiRect midi_dock_tab_kb_btn;
  UiRect midi_dock_tab_list_btn;
  UiRect midi_dock_learn_btn;
  UiRect midi_dock_close_btn;
  UiRect midi_dock_clear_btn;
  UiRect midi_dock_add_btn;
  UiRect midi_dock_list_rect;
  struct MidiKeyHit {
    int note = 60;
    bool is_black = false;
    UiRect rect;
  };
  std::vector<MidiKeyHit> midi_keys;
  struct MidiListRowHit {
    size_t mapping_idx = 0;
    int note = -1;
    UiRect row_rect;
    UiRect del_rect;
  };
  std::vector<MidiListRowHit> midi_list_rows;

  // v1.8.1 Minimalist DAW-Style Looper Drawer (flat hairline toolbar + DAW timeline)
  UiRect looper_drawer_rect;
  UiRect looper_resize_handle;
  UiRect looper_header_rect;
  UiRect looper_title_collapse_btn;
  UiRect looper_goto_start_btn;
  UiRect looper_rec_btn;
  UiRect looper_play_btn;
  UiRect looper_stop_btn;
  UiRect looper_loop_btn;
  UiRect looper_tap_btn;
  UiRect looper_bpm_btn;
  UiRect looper_bpm_lock_btn;
  UiRect looper_timesig_btn;
  UiRect looper_metro_btn;
  UiRect looper_count_in_btn;
  UiRect looper_snap_btn;
  UiRect looper_takes_btn;
  UiRect looper_auto_layer_btn;
  UiRect looper_undo_btn;
  UiRect looper_clear_btn;
  UiRect looper_export_btn;
  UiRect looper_more_btn;
  UiRect looper_expand_btn;
  UiRect looper_loop_len_btn;
  UiRect looper_ruler_rect;
  UiRect looper_lanes_rect;
  UiRect looper_add_layer_btn;
  UiRect looper_export_popover_rect;
  UiRect looper_export_mix_btn;
  UiRect looper_export_stems_btn;
  UiRect looper_popover_rect;
  struct LooperPopItem {
    UiRect rect;
    int value = 0;
    int value2 = 0;
    std::string label;
    std::string shortcut;
    bool checked = false;
    bool danger = false;
    bool divider_before = false;
  };
  std::vector<LooperPopItem> looper_pop_items;
  struct LooperClipHit {
    int clip_idx = 0;
    UiRect clip_rect;
    UiRect trim_left_rect;
    UiRect trim_right_rect;
    UiRect fade_in_handle;
    UiRect fade_out_handle;
    UiRect take_badge_rect;
  };
  struct LooperLaneHit {
    int layer_idx = 0;
    UiRect row_rect;
    UiRect header_rect;
    UiRect wave_rect;
    UiRect mute_btn;
    UiRect solo_btn;
    UiRect vol_track;
    UiRect del_btn;
    UiRect preset_btn;
    std::array<LooperClipHit, dsp::LooperLayerSnapshot::kMaxClipsPerLayer> clips{};
    int clip_count = 0;
    UiRect live_rec_rect;
  };
  std::vector<LooperLaneHit> looper_lanes;

  UiRect audio_sheet_rect;
  UiRect audio_close_btn;
  UiRect audio_driver_dd;
  UiRect audio_in_dd;
  UiRect audio_ch_dd;
  UiRect audio_out_dd;
  UiRect audio_test_btn;
  UiRect audio_sr_dd;
  UiRect audio_buf_dd;
  UiRect audio_ctrl_panel_btn;
  struct AudioMidiDevHit {
    int index = 0;
    bool enabled = false;
    UiRect rect;
  };
  std::vector<AudioMidiDevHit> audio_midi_devs;
  UiRect audio_extfx_rescan_btn;
  UiRect audio_extfx_add_folder_btn;
  UiRect audio_setup_mute_btn;
  UiRect audio_setup_continue_btn;

  // v1.5 External FX Plugin & Param Pickers
  UiRect extfx_popover_rect;
  UiRect extfx_search_box;
  UiRect extfx_search_clear_btn;
  UiRect extfx_tab_all_btn;
  UiRect extfx_tab_vst3_btn;
  UiRect extfx_tab_au_btn;
  UiRect extfx_rescan_btn;
  UiRect extfx_browse_footer_btn;
  UiRect extfx_scan_banner_rect;
  UiRect extfx_picker_list_rect;
  int extfx_filtered_count = 0;
  struct ExtFxPickerRowHit {
    int catalog_index = -1;
    UiRect rect;
    UiRect star_rect;
    uint8_t tag = 0;  // 0=normal, 1=favorite, 2=recent
  };
  std::vector<ExtFxPickerRowHit> extfx_picker_rows;

  UiRect extfx_param_learn_btn;
  UiRect extfx_param_clear_btn;
  struct ExtFxParamRowHit {
    uint32_t param_id = 0;
    std::string title;
    UiRect rect;
  };
  std::vector<ExtFxParamRowHit> extfx_param_rows;
};

struct CommCardHits {
  std::string id;
  std::string slug;
  std::string author_handle;
  UiRect card_rect;
  UiRect author_rect;
  UiRect star_btn;
  UiRect audition_btn;
  UiRect save_btn;
  UiRect link_btn;
};

class UiRenderer {
 public:
  explicit UiRenderer(UiHostBridge* bridge);
  ~UiRenderer();

  void sync_from_bridge();
  void set_viewport_size(float w, float h, float effective_zoom = -1.0f);
  float viewport_width() const noexcept { return viewport_w_; }
  float viewport_height() const noexcept { return viewport_h_; }
  void render(BLImage& target, float scale, int exact_px_w = 0, int exact_px_h = 0);
  bool render_community_board_png(std::vector<uint8_t>& out_png,
                                  const std::string& category = {});
  bool needs_continuous_redraw() const noexcept;
  bool consume_async_redraw() noexcept;
  void set_sync_thumb_decode_for_test(bool sync) noexcept { sync_thumb_decode_ = sync; }
  void set_community_ui_state_for_test(bool list_view, bool filters_open, bool tags_expanded,
                                       uint8_t prof_tab = 0, const std::string& selected_id = {}) {
    comm_list_view_ = list_view;
    comm_filters_open_ = filters_open;
    comm_tags_expanded_ = tags_expanded;
    comm_prof_tab_ = prof_tab;
    comm_selected_id_ = selected_id;
  }
  void set_community_notif_pop_for_test(bool open) noexcept { comm_notif_pop_open_ = open; }
  void compute_layout_only() {
    rail_tile_anim_last_ms_ = 0u;
    rail_tile_anim_x_.clear();
    rail_hover_gap_t_ = (rail_hover_gap_ >= 0) ? 1.0f : 0.0f;
    rail_gap_anim_last_ms_ = 0u;
    rail_end_add_hover_t_ = (rail_end_add_hover_target_ >= 0) ? 1.0f : 0.0f;
    rail_end_add_anim_last_ms_ = 0u;
    board_card_anim_last_ms_ = 0u;
    board_card_anim_x_.clear();
    board_hover_gap_t_ = (board_hover_gap_ >= 0) ? 1.0f : 0.0f;
    board_gap_anim_last_ms_ = 0u;
    build_layout();
  }

  bool on_pointer_down(float x, float y, uint32_t button, uint32_t mods, double time_sec);
  bool on_pointer_move(float x, float y, uint32_t mods = 0u);
  bool on_pointer_up(float x, float y, uint32_t button, uint32_t mods = 0u);
  bool on_scroll(float x, float y, float dx, float dy, uint32_t mods = 0xFFFFFFFFu);
  bool on_scroll(float x, float y, float dy) { return on_scroll(x, y, 0.0f, dy, 0xFFFFFFFFu); }
  bool on_key_down(uint32_t key, uint32_t mods = 0u);
  bool on_text_input(const char* utf8);
  bool on_file_drop(float x, float y, const std::string& path);
  bool on_files_drop(float x, float y, const std::vector<std::string>& paths);
  void on_file_drag_hover(float x, float y, bool is_wav);
  void on_files_drag_hover(float x, float y, const UiDragPayload& payload);
  void on_file_drag_leave();

  bool is_text_input_active() const noexcept;
  void text_select_all();
  std::string text_copy_selection() const;
  std::string text_cut_selection();
  bool text_paste(const char* utf8);
  bool text_delete_word_backward();
  UiCursorHint cursor_hint() const noexcept { return cursor_hint_; }

  OverlayKind active_overlay() const noexcept { return active_overlay_; }
  const UiLayout& layout() const noexcept { return layout_; }
  const UiSnapshot& snapshot() const noexcept { return snap_; }

  // Deterministic inspection helpers (for UI snapshot tests & automation)
  SidebarTab sidebar_tab() const noexcept { return sidebar_tab_; }
  void set_sidebar_tab(SidebarTab tab) {
    sidebar_tab_ = tab;
    spotlight_target_ = SpotlightTarget::kNone;
    sidebar_rendered_w_ = active_sidebar_target_w();
    sidebar_width_anim_last_ms_ = 0u;
    build_layout();
  }
  void set_t3k_query_for_test(const std::string& q) {
    t3k_query_ = q;
    t3k_search_focused_ = true;
    text_cursor_ = q.size();
    text_sel_anchor_ = q.size();
    t3k_scroll_ = 0.0f;
    build_layout();
  }
  SpotlightTarget spotlight_target() const noexcept { return spotlight_target_; }
  void open_spotlight(SpotlightTarget target, int32_t slot_uid = 0);
  void close_spotlight();
  void open_extfx_picker(int32_t slot_uid, const UiRect& anchor);
  void finish_spotlight_anim_for_test() {
    spotlight_open_ms_ = 0;
    build_layout();
  }
  bool spotlight_supports_tone3000() const noexcept;
  void open_gate_popover() {
    active_overlay_ = OverlayKind::kGatePopover;
    build_layout();
  }
  void open_input_popover() {
    active_overlay_ = OverlayKind::kInputPopover;
    if (bridge_) {
      bridge_->set_input_coach_suppressed(true);
    }
    build_layout();
  }
  void open_output_popover() {
    active_overlay_ = OverlayKind::kOutputPopover;
    build_layout();
  }
  void open_tuner_popover() {
    active_overlay_ = OverlayKind::kTunerPopover;
    if (bridge_) {
      bridge_->set_input_coach_suppressed(true);
      if (!snap_.tuner_on) {
        bridge_->set_tuner_enabled(true);
        sync_from_bridge();
      }
    }
    build_layout();
  }
  void snap_tuner_visual_for_test() {
    tuner_vis_cents_ = snap_.tuner_cents;
    tuner_vis_note_ = snap_.tuner_note_index;
    tuner_vis_last_ms_ = 0;
  }
  void open_metronome_popover() {
    active_overlay_ = OverlayKind::kMetronomePopover;
    build_layout();
  }
  void set_spotlight_query_for_test(const std::string& q) {
    spotlight_query_ = q;
    spotlight_search_focused_ = true;
    text_cursor_ = q.size();
    text_sel_anchor_ = q.size();
    spotlight_scroll_ = 0.0f;
    build_layout();
  }
  void set_eq_tab_for_test(int tab);
  void set_eq_selected_notch_for_test(int notch_idx) {
    eq_selected_notch_ = std::clamp(notch_idx, 0, 2);
    build_layout();
  }
  int32_t selected_slot_uid() const noexcept { return selected_slot_uid_; }
  void select_slot_uid(int32_t uid);
  void set_rail_scroll(float px) {
    rail_scroll_ = std::max(0.0f, px);
    build_layout();
  }
  StageZone active_zone() const noexcept { return active_zone_; }
  void set_active_zone(StageZone z);
  void set_board_scroll(float px) {
    board_scroll_x_ = std::max(0.0f, px);
    board_scroll_target_x_ = board_scroll_x_;
    board_scroll_vel_x_ = 0.0f;
    board_scroll_gliding_ = false;
    board_center_pending_ = false;
    board_wheel_accum_ = 0.0f;
    board_wheel_last_step_ms_ = 0u;
    board_wheel_last_ev_ms_ = 0u;
    board_wheel_last_dir_ = 0;
    build_layout();
  }
  float board_scroll() const noexcept { return board_scroll_x_; }
  float board_scroll_target() const noexcept { return board_scroll_target_x_; }
  float board_max_scroll() const noexcept { return board_max_scroll_; }
  bool is_dragging_resize() const noexcept { return dragging_resize_; }
  void cancel_resize_drag() noexcept { dragging_resize_ = false; }
  bool mouse_wheel_knobs() const noexcept { return mouse_wheel_knobs_; }
  void set_mouse_wheel_knobs_for_test(bool enabled) noexcept {
    mouse_wheel_knobs_ = enabled;
    mouse_wheel_knobs_pref_synced_ = true;
  }

  // v1.3 MIDI Dock & Audio Settings test helpers
  void open_midi_dock(bool list_tab = false) {
    midi_dock_open_ = true;
    midi_dock_tab_ = list_tab ? 1 : 0;
    active_overlay_ = OverlayKind::kNone;
    build_layout();
  }
  void close_midi_dock() {
    midi_dock_open_ = false;
    build_layout();
  }
  void open_audio_settings_modal() {
    audio_setup_first_launch_mode_ = false;
    active_overlay_ = OverlayKind::kAudioSettingsModal;
    build_layout();
  }
  void open_scene_context_menu_for_test(int scene_idx) {
    build_layout();
    context_scene_idx_ = std::clamp(scene_idx, 0, kNumScenes - 1);
    menu_anchor_ = layout_.util_scene_btns[static_cast<size_t>(context_scene_idx_)];
    menu_scroll_ = 0.0f;
    active_overlay_ = OverlayKind::kSceneContextMenu;
    build_layout();
  }
  void set_sidebar_open_for_test(bool open) {
    sidebar_open_ = open;
    sidebar_pref_synced_ = true;
    sidebar_anim_t_ = open ? 1.0f : 0.0f;
    sidebar_anim_last_ms_ = 0u;
    build_layout();
  }
  bool sidebar_open_for_test() const noexcept { return sidebar_open_; }
  void set_sidebar_width_for_test(float w) {
    const float clamped = std::clamp(std::round(w), kSidebarMinW, kSidebarWideMaxW);
    sidebar_width_ = clamped;
    t3k_sidebar_width_ = clamped;
    sidebar_rendered_w_ = clamped;
    last_open_sidebar_w_ = clamped;
    sidebar_width_pref_synced_ = true;
    t3k_sidebar_width_pref_synced_ = true;
    sidebar_width_anim_last_ms_ = 0u;
    build_layout();
  }
  float sidebar_width_for_test() const noexcept { return active_sidebar_target_w(); }
  void set_t3k_list_density_for_test(int density) {
    t3k_list_density_ = std::clamp(density, 0, 3);
    t3k_list_density_pref_synced_ = true;
    build_layout();
  }
  int t3k_list_density_for_test() const noexcept { return t3k_list_density_; }
  void set_t3k_sb_grid_cols_for_test(int cols) {
    t3k_sb_grid_cols_ = std::clamp(cols, 1, 4);
    t3k_sb_grid_cols_pref_synced_ = true;
    build_layout();
  }
  int t3k_sb_grid_cols_for_test() const noexcept { return t3k_sb_grid_cols_; }
  void set_t3k_exp_grid_cols_for_test(int cols) {
    t3k_exp_grid_cols_ = std::clamp(cols, 2, 8);
    t3k_exp_grid_cols_pref_synced_ = true;
    build_layout();
  }
  int t3k_exp_grid_cols_for_test() const noexcept { return t3k_exp_grid_cols_; }
  void set_t3k_grid_view_for_test(bool grid) {
    t3k_grid_view_ = grid;
    build_layout();
  }
  void set_t3k_expanded_for_test(bool expanded) {
    t3k_expanded_ = expanded;
    build_layout();
  }
  void set_looper_height_for_test(float h) {
    looper_height_ = std::clamp(std::round(h), kLooperMinH, kLooperMaxH);
    looper_height_pref_synced_ = true;
    build_layout();
  }
  void open_looper_export_popover_for_test() {
    active_overlay_ = OverlayKind::kLooperExportPopover;
    build_layout();
  }
  void open_preset_popover_for_test() {
    popover_preset_scroll_ = 0.0f;
    active_overlay_ = OverlayKind::kPresetPopover;
    build_layout();
  }
  void set_rail_hover_gap_for_test(int gap_idx, int chain_idx = 0) {
    rail_hover_gap_ = gap_idx;
    rail_hover_gap_chain_ = chain_idx;
    rail_hover_gap_t_ = (gap_idx >= 0) ? 1.0f : 0.0f;
    rail_gap_anim_last_ms_ = 0u;
    build_layout();
  }
  bool presets_callout_active() const noexcept { return presets_callout_start_ms_ != 0u; }
  void trigger_presets_callout_for_test();
  void set_rail_drag_preview_for_test(int gap_idx, int dual_target = -1, int32_t drag_uid = 0,
                                      bool is_copy = false) noexcept;
  void set_rail_height_offset_for_test(float px) {
    rail_height_offset_ = std::clamp(std::round(px), -24.0f, 28.0f);
    rail_height_pref_synced_ = true;
    build_layout();
  }
  void set_multi_select_for_test(const std::vector<int32_t>& uids) {
    selected_uids_.clear();
    for (int32_t u : uids) {
      if (u > 0 && std::find(selected_uids_.begin(), selected_uids_.end(), u) == selected_uids_.end()) {
        selected_uids_.push_back(u);
      }
    }
    if (!selected_uids_.empty()) {
      selected_slot_uid_ = selected_uids_.front();
      last_anchor_uid_ = selected_uids_.front();
    }
    build_layout();
  }
  void open_dual_split_popover_for_test(bool hover_split = false) noexcept {
    active_overlay_ = OverlayKind::kDualSplitPopover;
    if (hover_split) {
      split_slot_hover_t_ = 1.0f;
      split_slot_anim_last_ms_ = 0u;
    }
    build_layout();
  }
  void set_mix_meters_for_test(float al, float ar, float bl, float br) noexcept {
    mix_meter_disp_ = {al, ar, bl, br};
    mix_meter_peak_ = {al, ar, bl, br};
  }
  UiRect board_rect_to_screen(const UiRect& r) const noexcept {
    if (layout_.board_scale >= 0.999f || r.empty()) return r;
    const float s = layout_.board_scale;
    return {layout_.board_pivot_x + (r.x - layout_.board_pivot_x) * s,
            layout_.board_pivot_y + (r.y - layout_.board_pivot_y) * s, r.w * s, r.h * s};
  }
  void set_sidebar_section_expanded(const std::string& section, bool expanded);
  void toggle_sidebar_section(const std::string& section);
  bool any_sidebar_section_expanded() const noexcept;
  void toggle_all_sidebar_sections();
  void open_new_section_modal();
  const std::vector<std::string>& sidebar_section_order() const noexcept {
    return sidebar_section_order_;
  }
  size_t undo_depth() const noexcept { return undo_stack_.size(); }
  size_t redo_depth() const noexcept { return redo_stack_.size(); }

 private:
  static constexpr size_t kMaxUndoDepth = 64u;

  struct ChainUndoEntry {
    dsp::ModularChainSnapshot chain{};
    std::array<std::string, dsp::kMaxChainItems> custom_paths{};
    std::array<std::string, dsp::kMaxChainItems> custom_labels{};
    std::string custom_amp_nam_path{};
    std::string custom_cab_a_ir_path{};
    std::string custom_cab_b_ir_path{};
    std::string custom_reverb_ir_path{};
    bool has_dual = false;
    dsp::ModularChainSnapshot chain_b{};
    std::array<std::string, dsp::kMaxChainItems> custom_paths_b{};
    std::array<std::string, dsp::kMaxChainItems> custom_labels_b{};
    std::string custom_b_amp_nam_path{};
    std::string custom_b_cab_a_ir_path{};
    std::string custom_b_cab_b_ir_path{};
    std::string custom_b_reverb_ir_path{};
    int active_edit_chain = 0;
    int active_scene = 0;
    std::string active_preset_id{};
    std::string active_preset_name{};
    std::string active_preset_folder{};
    std::string active_preset_tag{};
    bool preset_dirty = false;
    StageZone active_zone = StageZone::kAmp;
    std::array<double, kParamCount> params{};
    bool has_params = false;
    int32_t selected_uid = 0;
    std::vector<int32_t> selected_uids{};
  };

  ChainUndoEntry capture_chain_undo_entry() const;
  void apply_chain_undo_entry(const ChainUndoEntry& entry);
  void push_chain_undo();
  void begin_pending_undo();
  void mark_pending_undo_dirty();
  void commit_pending_undo();
  void push_coalesced_scroll_undo(uint64_t target_key);
  bool undo_chain();
  bool redo_chain();
  void set_preset_error(const std::string& err);
  clap_id resolve_slot_clap_param(const dsp::ChainSlotState& s, size_t slot_param_idx) const noexcept;
  void emit_slot_gesture(const dsp::ChainSlotState* s, size_t slot_param_idx, bool begin);

  void ensure_fonts();
  void ensure_powder_coat_texture();
  void draw_powder_coat_overlay(BLContext& ctx, float x, float y, float w, float h, float radius);
  float measure_text(const char* text, float size_px, int weight);
  float measure_micro_text(const char* text, float size_px, int weight);
  void draw_text_line(BLContext& ctx, float x, float center_y, const char* text, float size_px,
                      int weight, uint32_t color, int align = -1, float max_w = -1.0f);
  void draw_vertical_text_line(BLContext& ctx, float cx, float bottom_y, const char* text,
                               float size_px, int weight, uint32_t color, float max_len);
  void draw_micro_text_line(BLContext& ctx, float x, float center_y, const char* text, float size_px,
                            int weight, uint32_t color, int align = -1, float max_w = -1.0f);
  void draw_module_icon(BLContext& ctx, dsp::ModuleType type, float cx, float cy, float sz,
                        uint32_t color);

  void build_layout();
  void ensure_valid_selection();
  const dsp::ChainSlotState* find_slot_by_uid(int32_t uid) const noexcept;
  dsp::ChainSlotState* find_slot_by_uid_mut(int32_t uid) noexcept;
  dsp::ModuleType selected_slot_type() const noexcept;
  StageZone zone_of_chain_index(int idx) const noexcept;
  StageZone zone_of_slot(int32_t uid) const noexcept;
  int eq_tab_for_slot(int32_t uid) const noexcept;
  void set_eq_tab_for_slot(int32_t uid, int tab);
  int mb_band_for_slot(int32_t uid, int seg) const noexcept;
  void set_mb_band_for_slot(int32_t uid, int band);
  void apply_bass_driver_preset(int32_t uid, int mode);
  const PedalCardLayout* find_visible_card(int32_t uid) const noexcept;
  void ensure_selected_tile_visible();
  void ensure_card_visible_in_board(int32_t uid, bool center_card = true, bool animate = true);
  float compute_board_center_scroll(int32_t uid) const noexcept;
  void glide_board_to(float target_x, bool animate = true) noexcept;
  bool step_board_module_snap(int dir);

  // v2.0 Community Rigs view & modal methods (implemented in UiCommunityView.cpp)
  void draw_community_header_controls(BLContext& ctx);
  void draw_community_workspace(BLContext& ctx);
  void draw_community_detail_sidebar(BLContext& ctx, const UiRect& sb_rect);
  void draw_community_notifications_popover(BLContext& ctx);
  void draw_community_modals(BLContext& ctx);
  bool handle_community_pointer_down(float x, float y, uint32_t button, uint32_t mods);
  bool handle_community_scroll(float x, float y, float dy);
  bool handle_community_key_down(uint32_t key, uint32_t mods);
  bool handle_community_text_input(const char* utf8);
  bool update_community_cursor_hint(float x, float y);
  std::string* active_community_text_field(size_t* out_max_len = nullptr) noexcept;
  const std::string* active_community_text_field_const() const noexcept;
  bool is_community_text_focused() const noexcept {
    if (comm_focus_field_ == 0) return false;
    if (comm_focus_field_ == 1) {
      return snap_.community_open && snap_.community_view == 0u && snap_.community_modal == 0u;
    }
    if (comm_focus_field_ == 2 || comm_focus_field_ == 3 || comm_focus_field_ == 10) {
      return snap_.community_modal == 1u || snap_.community_modal == 7u;
    }
    if (comm_focus_field_ == 4) return snap_.community_modal == 4u;
    if (comm_focus_field_ >= 5 && comm_focus_field_ <= 9) return snap_.community_modal == 5u;
    if (comm_focus_field_ == 11) {
      return snap_.community_open && snap_.community_sidebar_open && snap_.community_modal == 0u;
    }
    return false;
  }

  // v2.0 Community Rigs UI state
  float comm_scroll_y_ = 0.0f;
  float comm_max_scroll_y_ = 0.0f;
  float comm_prof_scroll_y_ = 0.0f;
  float comm_prof_max_scroll_y_ = 0.0f;
  float comm_feed_area_y_ = 0.0f;
  float comm_prof_grid_y_ = 0.0f;
  uint64_t comm_search_dirty_ms_ = 0u;
  uint8_t comm_last_modal_ = 0u;
  int comm_focus_field_ = 0;  // 0=none, 1=search, 2=pub_title, 3=pub_note, 4=report_reason, 5..9=edit_profile
  bool comm_sort_menu_open_ = false;
  bool comm_filters_open_ = false;
  bool comm_account_menu_open_ = false;
  bool comm_list_view_ = false;
  bool comm_tags_expanded_ = false;
  uint8_t comm_prof_tab_ = 0;  // 0=Published, 1=Favorites
  std::string comm_selected_id_;
  std::vector<std::string> comm_pub_tags_;
  std::string comm_search_query_;
  std::string comm_pub_title_;
  std::string comm_pub_category_ = "dist";
  std::string comm_pub_note_;
  std::string comm_report_reason_;
  bool comm_pub_initialized_ = false;
  std::unordered_map<std::string, BLImage> comm_board_cache_;
  std::unordered_map<std::string, BLImage> comm_avatar_cache_;
  uint64_t comm_pub_preview_decoded_rev_ = 0;
  BLImage comm_pub_preview_img_{};
  std::vector<CommCardHits> comm_card_hits_;
  UiRect comm_search_rect_{};
  UiRect comm_search_clear_btn_{};
  UiRect comm_fav_filter_btn_{};
  std::array<UiRect, 6> comm_cat_pills_{};
  UiRect comm_sort_btn_{};
  UiRect comm_sort_menu_rect_{};
  std::array<UiRect, 4> comm_sort_items_{};
  UiRect comm_filters_btn_{};
  UiRect comm_filters_pop_rect_{};
  UiRect comm_filters_reset_btn_{};
  std::array<UiRect, 4> comm_fp_compat_{};
  std::array<UiRect, 4> comm_fp_type_{};
  std::array<UiRect, 2> comm_fp_creator_{};
  UiRect comm_fp_featured_{};
  UiRect comm_view_grid_btn_{};
  UiRect comm_view_list_btn_{};
  UiRect comm_tags_toggle_btn_{};
  std::vector<std::pair<UiRect, std::string>> comm_tag_chips_;
  UiRect comm_clear_all_btn_{};
  UiRect comm_insp_aud_btn_{};
  UiRect comm_insp_save_btn_{};
  UiRect comm_insp_detail_btn_{};
  UiRect comm_insp_author_btn_{};
  UiRect comm_native_toggle_{};
  UiRect comm_private_btn_{};
  UiRect comm_invite_btn_{};
  UiRect comm_pub_vis_public_{};
  UiRect comm_pub_vis_private_{};
  bool comm_pub_is_private_ = false;
  std::string comm_pub_gear_;
  UiRect comm_pub_gear_rect_{};
  UiRect comm_pub_upload_cover_btn_{};
  UiRect comm_pub_reset_cover_btn_{};
  bool comm_pub_has_custom_cover_ = false;
  // Edit Rig modal state (modal == 7)
  bool comm_edit_rig_initialized_ = false;
  std::string comm_edit_rig_id_;
  std::string comm_edit_rig_title_;
  std::string comm_edit_rig_category_;
  std::string comm_edit_rig_note_;
  std::string comm_edit_rig_gear_;
  std::vector<std::string> comm_edit_rig_tags_;
  std::vector<uint8_t> comm_edit_rig_cover_png_;
  BLImage comm_edit_rig_preview_img_{};
  // Right-click context menu on Community rig cards
  bool comm_ctx_open_ = false;
  float comm_ctx_x_ = 0.0f;
  float comm_ctx_y_ = 0.0f;
  assets::CommunityRigItem comm_ctx_rig_{};
  UiRect comm_ctx_menu_rect_{};
  struct CommCtxAction {
    UiRect rect{};
    std::string label;
    int action_id = 0;  // 1=Audition, 2=Save, 3=Details, 4=Star, 5=Profile, 6=CopyLink, 7=OpenWeb, 8=Edit, 9=Delete
    bool danger = false;
  };
  std::vector<CommCtxAction> comm_ctx_actions_;
  UiRect comm_share_btn_{};
  UiRect comm_account_btn_{};
  UiRect comm_account_menu_rect_{};
  std::array<UiRect, 2> comm_account_menu_items_{};
  UiRect comm_load_more_btn_{};
  UiRect comm_retry_btn_{};
  UiRect comm_back_btn_{};
  UiRect comm_detail_copy_btn_{};
  UiRect comm_detail_star_btn_{};
  UiRect comm_detail_edit_btn_{};
  UiRect comm_detail_report_btn_{};
  UiRect comm_detail_web_btn_{};
  UiRect comm_detail_author_btn_{};
  UiRect comm_detail_audition_btn_{};
  UiRect comm_detail_save_btn_{};

  // Option B: Tabbed Right Detail Sidebar, Comments & Notifications Popover
  struct CommNotifHit {
    UiRect rect{};
    std::string id;
    std::string rig_id;
    std::string comment_id;
    bool is_private = false;
  };
  struct CommCommentHit {
    UiRect reply_btn{};
    UiRect delete_btn{};
    std::string comment_id;
    std::string author_handle;
  };
  bool comm_notif_pop_open_ = false;
  float comm_notif_scroll_y_ = 0.0f;
  float comm_notif_max_scroll_y_ = 0.0f;
  UiRect comm_notif_pop_rect_{};
  UiRect comm_notif_mark_all_btn_{};
  std::vector<CommNotifHit> comm_notif_hits_;

  float comm_sidebar_w_ = 384.0f;
  float comm_sidebar_scroll_y_ = 0.0f;
  float comm_sidebar_max_scroll_y_ = 0.0f;
  std::string comm_sidebar_last_rig_id_;
  std::string comm_sidebar_last_hl_cid_;
  bool comm_sidebar_scroll_to_comments_ = false;
  uint8_t comm_sidebar_last_tab_ = 0u;
  UiRect comm_sidebar_rect_{};
  UiRect comm_sidebar_close_btn_{};
  UiRect comm_sidebar_tab_info_{};
  UiRect comm_sidebar_tab_comments_{};
  UiRect comm_sidebar_assets_toggle_{};
  bool comm_sidebar_assets_expanded_ = false;
  UiRect comm_comment_input_rect_{};
  UiRect comm_comment_post_btn_{};
  UiRect comm_comment_cancel_reply_btn_{};
  std::string comm_comment_draft_;
  std::string comm_reply_parent_id_;
  std::string comm_reply_target_handle_;
  std::vector<CommCommentHit> comm_comment_hits_;
  UiRect comm_prof_copy_btn_{};
  UiRect comm_prof_edit_btn_{};
  UiRect comm_prof_signout_btn_{};
  UiRect comm_prof_avatar_rect_{};
  UiRect comm_prof_name_rect_{};
  UiRect comm_prof_bio_rect_{};
  UiRect comm_prof_web_btn_{};
  UiRect comm_prof_yt_btn_{};
  UiRect comm_prof_ig_btn_{};
  UiRect comm_prof_tab_pub_{};
  UiRect comm_prof_tab_fav_{};
  bool comm_edit_initialized_ = false;
  std::string comm_edit_name_;
  std::string comm_edit_bio_;
  std::string comm_edit_web_;
  std::string comm_edit_yt_;
  std::string comm_edit_ig_;
  std::array<UiRect, 5> comm_edit_inputs_{};
  UiRect comm_aud_pill_rect_{};
  UiRect comm_aud_save_btn_{};
  UiRect comm_aud_exit_btn_{};
  UiRect comm_modal_rect_{};
  UiRect comm_modal_close_btn_{};
  UiRect comm_modal_primary_btn_{};
  UiRect comm_modal_secondary_btn_{};
  UiRect comm_pub_title_rect_{};
  UiRect comm_pub_note_rect_{};
  std::array<UiRect, 5> comm_pub_cat_pills_{};
  std::vector<std::pair<UiRect, std::string>> comm_pub_tag_chips_;
  UiRect comm_report_input_rect_{};
  std::string comm_local_toast_{};
  uint64_t comm_local_toast_until_ms_ = 0;
  std::string comm_last_snap_toast_{};
  uint64_t comm_snap_toast_until_ms_ = 0;

  void draw_global_header(BLContext& ctx);
  void draw_preset_popover(BLContext& ctx);
  void draw_sidebar(BLContext& ctx);
  void draw_sidebar_presets(BLContext& ctx);
  void draw_sidebar_modules(BLContext& ctx);
  void draw_sidebar_tone3000(BLContext& ctx);
  void draw_expanded_tone3000(BLContext& ctx);
  void draw_t3k_inspector(BLContext& ctx, bool show_footer);
  void draw_t3k_edge_expand_tab(BLContext& ctx);
  int t3k_active_filter_count() const noexcept;
  std::string t3k_effective_query() const;
  std::string t3k_effective_tags_csv() const;
  float t3k_list_thumb_w(bool in_exp) const noexcept;
  void t3k_sync_browse_query();
  void t3k_sync_search_filters(bool trigger_fetch = true);
  void scroll_t3k_to_selected();
  bool t3k_item_matches_local_filters(const assets::Tone3000ToneItem& item) const;
  bool t3k_chain_has_nam_pedal() const noexcept;
  int32_t t3k_replace_target_uid() const noexcept;
  void draw_t3k_list_rows(BLContext& ctx, const UiRect& list_rect,
                          const std::vector<UiLayout::T3kCardHit>& cards,
                          const UiRect& inline_signin_btn, const UiRect& retry_btn,
                          float scroll_px, float max_scroll_px, uint64_t scroll_ms,
                          float panel_w);
  void draw_t3k_drag_overlays(BLContext& ctx);
  void load_sidebar_sections_state();
  void save_sidebar_sections_state() const;
  void sync_sidebar_section_order();
  int compute_section_drop_index(float y) const;
  std::string section_at_sidebar_y(float y) const;
  void draw_spotlight(BLContext& ctx);
  void draw_signal_rail(BLContext& ctx);
  void draw_canvas_brand(BLContext& ctx);
  void draw_zone_tabs(BLContext& ctx);
  void draw_patch_cable(BLContext& ctx, float x0, float x1, float cy);
  void draw_pedal_shell(BLContext& ctx, const UiRect& r, const ModuleFamilyPalette& pal,
                        bool eff_on, bool spotlight_highlight,
                        dsp::ModuleType type = dsp::ModuleType::kUtility,
                        uint8_t color_override = 0);
  void draw_pedal_surface_mark(BLContext& ctx, const UiRect& r, float rad,
                               dsp::ModuleType type, bool eff_on);
  void draw_top_jewel_led(BLContext& ctx, float cx, float cy, const ModuleFamilyPalette& pal,
                          bool eff_on);
  void draw_pedal_3pdt_button(BLContext& ctx, const UiRect& r, bool pressed);
  void draw_flush_dig_btn(BLContext& ctx, const UiRect& r, const char* label, bool active,
                          bool eff_on, const ModuleFamilyPalette& pal, bool show_dot = true);
  void draw_slide_toggle(BLContext& ctx, const PedalCardLayout& card, int seg, bool eff_on,
                         const ModuleFamilyPalette& pal);
  void draw_model_chip(BLContext& ctx, const PedalCardLayout& card, const char* label,
                       bool eff_on, bool spotlight_open, const ModuleFamilyPalette& pal);
  void draw_pedal_card(BLContext& ctx, const PedalCardLayout& card, float scale,
                       bool spotlight_highlight);
  void draw_amp_card(BLContext& ctx, const PedalCardLayout& card, const dsp::ChainSlotState& slot,
                     bool eff_on, bool spotlight_highlight);
  void draw_cab_card(BLContext& ctx, const PedalCardLayout& card, const dsp::ChainSlotState& slot,
                     bool eff_on, bool spotlight_highlight);
  void draw_eq_card(BLContext& ctx, const PedalCardLayout& card, const dsp::ChainSlotState& slot,
                    bool eff_on, bool spotlight_highlight);
  void draw_extfx_card(BLContext& ctx, const PedalCardLayout& card,
                       const dsp::ChainSlotState& slot, bool eff_on, float scale,
                       bool spotlight_highlight);
  void draw_multiband_drive_card(BLContext& ctx, const PedalCardLayout& card,
                                 const dsp::ChainSlotState& slot, bool eff_on, float scale,
                                 bool spotlight_highlight);
  void draw_extfx_picker_popover(BLContext& ctx);
  void draw_extfx_param_picker_popover(BLContext& ctx);
  void draw_editor_canvas(BLContext& ctx, float scale);
  std::vector<const assets::PresetEntry*> collect_filtered_presets() const;
  void ensure_active_preset_visible();
  void draw_bottom_bar(BLContext& ctx, float scale);
  void draw_overlay(BLContext& ctx);
  void draw_ab_compare(BLContext& ctx);
  void compute_hover_tooltip(std::string& out_title, std::string& out_desc) const;
  void draw_tooltip_bar(BLContext& ctx);
  void draw_resize_grip(BLContext& ctx);
  void draw_gate_popover(BLContext& ctx);
  void draw_cpu_breakdown_popover(BLContext& ctx);
  void sync_cpu_profiler_state();
  void draw_input_popover(BLContext& ctx);
  void draw_output_popover(BLContext& ctx);
  void draw_tuner_popover(BLContext& ctx);
  void draw_metronome_popover(BLContext& ctx);
  void close_tuner_popover();
  void commit_timesig_edit();
  void draw_menu_popup(BLContext& ctx);
  void draw_modal(BLContext& ctx);
  void draw_midi_dock(BLContext& ctx);
  void draw_midi_learn_banner(BLContext& ctx);
  void draw_looper_drawer(BLContext& ctx);
  void draw_looper_export_popover(BLContext& ctx);
  void draw_looper_popover(BLContext& ctx);
  bool is_looper_overlay(OverlayKind k) const noexcept;
  double looper_bar_samples() const noexcept;
  double looper_beat_samples() const noexcept;
  double looper_content_bars() const noexcept;
  double looper_max_view_bars() const noexcept;
  uint64_t looper_view_start_sample() const noexcept;
  uint64_t looper_view_end_sample() const noexcept;
  uint64_t looper_display_samples() const noexcept;
  void looper_sync_viewport();
  void looper_fit_view_to_content();
  uint64_t looper_x_to_sample(float x, uint32_t mods, bool snap_beat = false) const noexcept;
  float looper_sample_to_x(uint64_t sample_pos) const noexcept;
  void draw_audio_settings_modal(BLContext& ctx);

  void sync_eq_analyzer_state();
  void sync_widener_scope_state();
  void draw_knob(BLContext& ctx, const UiKnobHit& kh, bool enabled, float scale);
  void draw_utility_meters(BLContext& ctx, const UiRect& r, float l_lin, float r_lin);

  double param_val(clap_id id) const noexcept;
  void set_param(clap_id id, double val);
  std::string format_param_value(clap_id id, double val) const;
  double eq_band_value(const dsp::ChainSlotState& s, size_t band) const noexcept;
  int find_matching_eq_curve(const dsp::ChainSlotState& s) const noexcept;
  std::string current_spotlight_label(const dsp::ChainSlotState& s) const;

  void update_cursor_hint(float x, float y, uint32_t mods);
  void open_save_as_modal();
  void open_knob_value_modal();
  void copy_slot_settings(int32_t uid);
  void paste_slot_settings(int32_t uid);
  void move_slot_single_zone(int32_t uid, bool to_post);
  void execute_duplicate_selection();
  void open_rename_modal(const std::string& preset_id);
  void open_rename_section_modal(const std::string& section_name);
  void trigger_delete_section(const std::string& section_name);
  void open_rename_asset_modal(const std::string& asset_path, const std::string& current_label);
  void open_full_rig_drop_modal(const std::string& nam_path);
  void draw_drag_drop_overlays(BLContext& ctx);
  void draw_t3k_status_banner(BLContext& ctx, const UiRect& br, const UiRect& retry_btn,
                              const UiRect& web_btn, const UiRect& cancel_btn);
  void draw_input_coach_callout(BLContext& ctx);
  void show_import_toast(const std::string& msg);
  void submit_modal();
  void apply_new_blank_rig();
  void execute_menu_action(const UiMenuItemHit& item);
  void toggle_slot_multi_select(int32_t uid, bool shift, bool cmd);
  bool is_multi_select_active() const noexcept { return selected_uids_.size() > 1u; }
  void clear_multi_selection();
  void execute_multi_bypass();
  void execute_multi_duplicate();
  void execute_multi_remove();
  void draw_multi_select_bar(BLContext& ctx);
  void draw_rail_resize_handle(BLContext& ctx);
  void draw_rail_drop_slot(BLContext& ctx, const UiRect& r, float radius, bool is_b,
                           bool is_shared, bool is_dup, const char* label);
  void smart_insert_module(dsp::ModuleType type, int gap_idx = -1);
  int nearest_rail_gap(float x) const noexcept;
  bool step_unified_asset(SpotlightTarget target, int32_t slot_uid, int dir);
  float board_unscale_x(float sx) const noexcept {
    return (layout_.board_scale < 0.999f)
               ? ((sx - layout_.board_pivot_x) / layout_.board_scale + layout_.board_pivot_x)
               : sx;
  }
  float board_unscale_y(float sy) const noexcept {
    return (layout_.board_scale < 0.999f)
               ? ((sy - layout_.board_pivot_y) / layout_.board_scale + layout_.board_pivot_y)
               : sy;
  }

  std::string active_text_ref_value() const;
  std::pair<size_t, size_t> ordered_text_selection() const noexcept;
  void replace_text_selection(std::string& s, const std::string& repl);

  UiHostBridge* bridge_ = nullptr;
  UiSnapshot snap_{};
  UiLayout layout_{};
  bool fonts_loaded_ = false;
  BLFontFace face_regular_{};
  BLFontFace face_medium_{};
  BLFontFace face_semibold_{};
  BLFontFace face_bold_{};
  std::unordered_map<uint32_t, BLFont> font_cache_{};
  BLGlyphBuffer glyph_buf_{};
  const BLFont& get_cached_font(float size_px, int weight);
  float measure_text_with_font(const BLFont& font, const char* text, size_t len);
  std::string truncate_text_with_font(const BLFont& font, const char* text, float max_w);
  BLImage powder_coat_img_{};
  bool powder_coat_loaded_ = false;
  BLImage pedal_mark_buf_{};

  // Offscreen static backdrop & shell caches (100% pixel-identical to live rendering)
  struct ShellCacheEntry {
    BLImage img{};
    float pad_x = 0.0f;
    float pad_top = 0.0f;
    float pad_bot = 0.0f;
    uint64_t last_use = 0;
  };
  static constexpr size_t kMaxPedalShellCache = 48u;
  static constexpr size_t kMaxCoreShellCache = 12u;
  uint64_t shell_cache_tick_ = 0;
  std::unordered_map<uint64_t, ShellCacheEntry> pedal_shell_cache_{};
  std::unordered_map<uint64_t, ShellCacheEntry> core_shell_cache_{};
  BLImage* get_cached_pedal_shell(dsp::ModuleType type, float w, float h, bool eff_on,
                                  bool spotlight_highlight, double dpr,
                                  float& out_pad_x, float& out_pad_top, float& out_pad_bot,
                                  uint8_t color_override = 0);
  uint8_t resolve_amp_auto_finish_idx(const dsp::ChainSlotState& slot) const noexcept;
  uint8_t resolve_amp_finish_idx(const dsp::ChainSlotState& slot) const noexcept;
  BLImage* get_cached_core_shell(bool is_amp, float w, float h, bool eff_on,
                                 bool spotlight_highlight, double dpr,
                                 float& out_pad_x, float& out_pad_top, float& out_pad_bot,
                                 uint8_t finish_idx = kAmpFinishGraphite);
  BLImage fx_backdrop_cache_{};
  int fx_bd_w_px_ = 0;
  int fx_bd_h_px_ = 0;
  int fx_bd_dpr_q_ = 0;
  BLImage studio_backdrop_cache_{};
  uint64_t studio_bd_key_ = 0;
  uint64_t last_hover_sig_ = 0;
  bool has_hover_sig_ = false;
  uint64_t compute_hover_sig(float x, float y) const noexcept;
  void start_thumb_workers();
  void stop_thumb_workers();
  void drain_decoded_thumbs();
  void request_thumb_decode(const std::string& path);
  void touch_thumb_lru(const std::string& path);

  // Cached preset lists from bridge
  uint64_t last_preset_rev_ = 0;
  std::vector<std::string> cached_folders_{};
  std::vector<std::string> cached_user_folders_{};
  std::vector<assets::PresetEntry> cached_entries_{};

  // Layout C + v1.6 + v1.8 persistent UI state
  bool sidebar_open_ = true;
  bool sidebar_pref_synced_ = false;
  bool audio_setup_first_launch_mode_ = false;
  bool first_launch_audio_checked_ = false;
  float sidebar_width_ = kSidebarDefaultW;
  float t3k_sidebar_width_ = kT3kSidebarDefaultW;
  float sidebar_rendered_w_ = kSidebarDefaultW;
  uint64_t sidebar_width_anim_last_ms_ = 0;
  float last_open_sidebar_w_ = kSidebarDefaultW;
  bool sidebar_width_pref_synced_ = false;
  bool t3k_sidebar_width_pref_synced_ = false;
  bool sidebar_dragging_ = false;
  bool sidebar_snap_closing_ = false;
  bool sidebar_snap_expanding_ = false;
  float sidebar_drag_preview_w_ = kSidebarDefaultW;
  double last_click_sidebar_divider_time_ = -10.0;
  float sidebar_anim_t_ = 1.0f;
  uint64_t sidebar_anim_last_ms_ = 0;
  bool layout_anim_step_ = false;
  bool board_card_settling_ = false;
  bool rail_tile_settling_ = false;
  uint64_t drag_edge_scroll_last_ms_ = 0;

  float active_sidebar_target_w() const noexcept {
    return (sidebar_tab_ == SidebarTab::kTone3000) ? t3k_sidebar_width_ : sidebar_width_;
  }

  float current_sidebar_layout_w() const noexcept {
    const float max_w = current_sidebar_max_w();
    if (sidebar_dragging_) {
      return std::clamp(sidebar_drag_preview_w_, kSidebarMinW, max_w);
    }
    if (!sidebar_open_ && spotlight_target_ != SpotlightTarget::kNone) {
      return std::clamp(last_open_sidebar_w_, kSidebarMinW, max_w);
    }
    const float w = (sidebar_width_anim_last_ms_ != 0u) ? sidebar_rendered_w_
                                                        : active_sidebar_target_w();
    return std::clamp(w, kSidebarMinW, max_w);
  }
  uint64_t presets_callout_start_ms_ = 0;
  uint64_t last_seen_t3k_load_seq_ = 0;
  uint8_t saved_t3k_sidebar_gear_ = 0;
  bool spotlight_t3k_gear_overridden_ = false;
  uint8_t spotlight_t3k_amp_subfilter_ = 0;  // 0=All Amps, 1=Amp, 2=Amp+Cab

  // Option B: Persistent per-gear Tone3000 branch sessions + Chain Sync + Spotlight "This Pack"
  struct T3kBranchSession {
    bool visited = false;
    uint8_t source = 0u;
    bool fav_only = false;
    std::string query;
    std::vector<std::string> selected_tags;
    std::string format_filter;
    std::string filter_make;
    uint8_t filter_arch = 0u;  // 0=All, 1=NAM A2, 2=A2 Lite, 3=NAM A1
    std::string creator_filter;
    bool filter_calibrated = false;
    std::string selected_tone_id;
    float scroll_px = 0.0f;
  };
  std::array<T3kBranchSession, 8> t3k_branch_sessions_{};
  uint8_t t3k_active_branch_gear_ = 0u;
  float t3k_pending_restore_scroll_ = -1.0f;
  uint64_t t3k_pending_restore_rev_ = 0u;
  bool t3k_gear_menu_more_only_ = false;
  bool spotlight_has_t3k_pack_ = false;
  std::string spotlight_pack_tone_id_;
  std::string spotlight_pack_model_id_;
  std::string spotlight_pack_title_;
  std::string spotlight_pack_creator_;
  std::string spotlight_pack_gear_;
  std::string spotlight_pack_format_;
  std::string spotlight_pack_thumb_url_;
  int spotlight_pack_meta_count_ = 0;

  void save_active_t3k_branch_session() noexcept;
  void switch_t3k_branch(uint8_t next_gear, bool force_sync = false);
  bool branch_has_saved_session(uint8_t gear) const noexcept;
  bool read_slot_t3k_meta(SpotlightTarget target, int32_t slot_uid,
                          std::string& out_tone_id, std::string& out_model_id,
                          std::string& out_title, std::string& out_creator,
                          std::string& out_gear, std::string& out_format,
                          std::string& out_thumb_url, int& out_models_count) const;
  bool read_path_t3k_meta(const std::string& asset_path,
                          std::string& out_tone_id, std::string& out_model_id,
                          std::string& out_title, std::string& out_creator,
                          std::string& out_gear, std::string& out_format,
                          std::string& out_thumb_url, int& out_models_count) const;
  static uint8_t gear_index_from_t3k_string(const std::string& gear,
                                            const std::string& format) noexcept;
  static uint8_t gear_index_from_module_type(dsp::ModuleType type) noexcept;
  float popover_preset_scroll_ = 0.0f;
  float popover_preset_max_scroll_ = 0.0f;
  uint64_t popover_preset_scroll_ms_ = 0;
  std::string popover_query_{};
  bool popover_search_focused_ = false;
  bool popover_fav_only_ = false;
  int rail_hover_gap_ = -1;
  int rail_hover_gap_chain_ = 0;
  float rail_hover_gap_t_ = 0.0f;
  uint64_t rail_gap_anim_last_ms_ = 0;
  int rail_end_add_hover_target_ = -1;
  float rail_end_add_hover_t_ = 0.0f;
  uint64_t rail_end_add_anim_last_ms_ = 0;
  int insert_target_gap_idx_ = -1;
  bool board_left_hover_zone_ = false;
  int board_hover_gap_ = -1;
  float board_hover_gap_t_ = 0.0f;
  uint64_t board_gap_anim_last_ms_ = 0;
  float rail_height_offset_ = 0.0f;
  bool rail_height_pref_synced_ = false;
  bool dragging_rail_height_ = false;
  float drag_rail_height_start_y_ = 0.0f;
  float drag_rail_height_start_off_ = 0.0f;
  uint64_t rail_height_badge_until_ms_ = 0u;
  double last_click_rail_divider_time_ = -10.0;

  SidebarTab sidebar_tab_ = SidebarTab::kPresets;
  SpotlightTarget spotlight_target_ = SpotlightTarget::kNone;
  int32_t spotlight_slot_uid_ = 0;
  std::string spotlight_scope_ = "All";
  std::string spotlight_chip_ = "All";
  bool spotlight_fav_only_ = false;
  std::string spotlight_query_{};
  bool spotlight_search_focused_ = false;
  uint64_t spotlight_open_ms_ = 0;
  float spotlight_scroll_ = 0.0f;
  float spotlight_max_scroll_ = 0.0f;
  std::unordered_set<std::string> spotlight_expanded_folders_;
  std::string spotlight_last_auto_expanded_path_;
  std::vector<std::string> spotlight_all_user_paths_;
  std::vector<std::string> spotlight_selected_paths_;
  std::string spotlight_last_clicked_path_;
  bool spot_drag_pending_ = false;
  bool spot_drag_active_ = false;
  float spot_drag_start_x_ = 0.0f;
  float spot_drag_start_y_ = 0.0f;
  float spot_drag_x_ = 0.0f;
  float spot_drag_y_ = 0.0f;
  UiLayout::SpotlightRowHit spot_drag_row_{};
  std::vector<std::string> spot_drag_paths_;
  std::string spot_drag_hover_dir_;
  std::string spot_drag_hover_label_;
  std::string context_folder_path_;
  std::string context_folder_label_;
  bool context_folder_is_linked_ = false;
  bool context_folder_is_linked_root_ = false;
  bool context_folder_is_ir_ = true;
  std::vector<std::string> asset_move_paths_;
  bool asset_move_is_ir_ = true;
  std::string new_folder_parent_dir_;
  bool new_folder_is_ir_ = true;

  // Presets sidebar browser state
  bool sidebar_search_open_ = false;
  bool sidebar_search_focused_ = false;
  std::string sidebar_query_{};
  std::string sidebar_folder_ = "All";
  bool sidebar_fav_only_ = false;
  float sidebar_preset_scroll_ = 0.0f;
  float sidebar_preset_max_scroll_ = 0.0f;
  uint64_t sidebar_preset_scroll_ms_ = 0;
  float sidebar_mod_scroll_ = 0.0f;
  float sidebar_mod_max_scroll_ = 0.0f;
  uint64_t sidebar_mod_scroll_ms_ = 0;

  // Embedded TONE3000 Sidebar Browser state
  bool t3k_grid_view_ = false;
  bool t3k_expanded_ = false;
  int t3k_exp_grid_cols_ = 3;
  bool t3k_exp_grid_cols_pref_synced_ = false;
  int t3k_sb_grid_cols_ = 2;
  bool t3k_sb_grid_cols_pref_synced_ = false;
  int t3k_list_density_ = 2;
  bool t3k_list_density_pref_synced_ = false;
  int t3k_max_exp_grid_cols() const noexcept {
    const float lw = !layout_.t3k_list_rect.empty() ? layout_.t3k_list_rect.w
                                                    : std::max(400.0f, viewport_w_ - 288.0f);
    return std::clamp(static_cast<int>(std::floor(lw / 128.0f)), 5, 8);
  }
  int t3k_max_sb_grid_cols() const noexcept {
    const float sw = current_sidebar_layout_w();
    const float rail_w = (sw < 245.0f) ? 44.0f : 50.0f;
    const float content_w = std::max(120.0f, sw - rail_w);
    const float list_w = (sw >= 760.0f) ? (content_w - ((sw >= 860.0f) ? 288.0f : 272.0f)) : content_w;
    return std::clamp(static_cast<int>(std::floor((list_w - 8.0f) / 102.0f)), 2, 8);
  }
  bool dragging_t3k_grid_size_ = false;
  float t3k_insp_scroll_ = 0.0f;
  std::string t3k_insp_scroll_tone_id_;
  bool t3k_undo_armed_ = false;
  uint64_t t3k_last_seen_loaded_seq_ = 0;
  uint64_t last_seen_preset_load_seq_ = 0;
  ChainUndoEntry t3k_pre_load_undo_{};
  int32_t last_t3k_synced_sel_uid_ = -1;
  int32_t photo_pop_uid_ = 0;
  uint64_t photo_pop_hover_start_ms_ = 0;
  UiRect photo_pop_anchor_{};
  bool t3k_search_focused_ = false;
  std::string t3k_query_{};
  uint64_t t3k_search_dirty_ms_ = 0;
  bool t3k_initial_fetched_ = false;
  float t3k_scroll_ = 0.0f;
  float t3k_max_scroll_ = 0.0f;
  uint64_t t3k_scroll_ms_ = 0;
  bool t3k_tags_expanded_ = false;
  std::vector<std::string> t3k_selected_tags_{};
  bool t3k_filters_open_ = false;
  uint8_t t3k_filter_instrument_ = 0u;  // 0=All, 1=Guitar, 2=Bass (shared across gear rails)
  uint8_t t3k_filter_arch_ = 0u;        // 0=All, 1=NAM A2, 2=A2 Lite, 3=NAM A1
  std::string t3k_filter_make_{};
  int t3k_auto_load_more_pages_ = 0;
  bool t3k_filter_calibrated_ = false;
  std::string t3k_creator_filter_{};
  std::unordered_set<std::string> t3k_auditioned_ids_{};
  uint32_t t3k_rng_state_ = 0x5A17C3D1u;
  std::string t3k_context_tone_id_{};
  std::string t3k_context_model_id_{};
  static constexpr size_t kMaxThumbCacheEntries = 160u;
  std::unordered_map<std::string, BLImage> t3k_thumb_cache_;
  std::list<std::string> t3k_thumb_lru_{};
  std::unordered_map<std::string, std::list<std::string>::iterator> t3k_thumb_lru_it_{};
  std::mutex thumb_mutex_{};
  std::condition_variable thumb_cv_{};
  std::deque<std::string> thumb_queue_{};
  std::unordered_set<std::string> thumb_in_flight_{};
  std::unordered_set<std::string> thumb_failed_{};
  std::vector<std::pair<std::string, BLImage>> thumb_ready_{};
  std::vector<std::thread> thumb_workers_{};
  bool thumb_stop_ = false;
  bool sync_thumb_decode_ = false;
  std::atomic<bool> thumb_async_redraw_{false};
  bool dragging_t3k_tone_ = false;
  std::string drag_t3k_tone_id_{};
  std::string drag_t3k_model_id_{};
  std::string drag_t3k_title_{};
  std::string drag_t3k_gear_{};
  std::string drag_t3k_format_{};
  int drag_t3k_drop_gap_ = -1;
  float drag_t3k_start_x_ = -100.0f;
  float drag_t3k_start_y_ = -100.0f;
  std::vector<std::string> sidebar_section_order_{};
  std::unordered_set<std::string> sidebar_expanded_sections_{};
  bool sidebar_sections_loaded_ = false;
  std::string drag_section_key_{};
  bool dragging_section_ = false;
  float drag_section_start_y_ = -100.0f;
  int drag_section_drop_idx_ = -1;
  std::string drag_preset_drop_section_{};

  // Signal rail selection & paging
  int32_t selected_slot_uid_ = 0;
  std::vector<int32_t> selected_uids_{};
  int32_t last_anchor_uid_ = 0;
  float rail_scroll_ = 0.0f;
  float rail_max_scroll_ = 0.0f;
  float rail_content_w_ = 0.0f;
  float rail_scroll_alpha_ = 0.0f;
  uint64_t rail_scroll_last_ms_ = 0;
  float split_slot_hover_t_ = 0.0f;
  uint64_t split_slot_anim_last_ms_ = 0;
  bool split_create_mono_blend_ = true;
  bool split_create_clone_a_ = false;
  bool split_create_keep_fx_inside_ = false;
  int split_create_pre_count_ = -1;
  int insert_target_scope_ = -1;   // -1=active chain, 1=Pre-Split, 2=Post-Mix
  int drag_dual_drop_target_ = -1; // -1=none, 0=Pre-Split, 1=ChainA, 2=ChainB, 3=Post-Mix

  void touch_rail_scroll_activity() noexcept;

  // Continuous Signal Chain stage state
  StageZone active_zone_ = StageZone::kAmp;
  float board_scroll_x_ = 0.0f;
  float board_scroll_target_x_ = 0.0f;
  float board_scroll_vel_x_ = 0.0f;
  bool board_scroll_gliding_ = false;
  uint64_t board_scroll_anim_last_ms_ = 0u;
  float board_wheel_accum_ = 0.0f;
  uint64_t board_wheel_last_step_ms_ = 0u;
  uint64_t board_wheel_last_ev_ms_ = 0u;
  int board_wheel_last_dir_ = 0;
  bool board_center_pending_ = true;
  bool board_center_animate_ = false;
  bool dragging_board_scrubber_ = false;
  float drag_scrubber_start_x_ = 0.0f;
  float drag_scrubber_start_scroll_ = 0.0f;
  bool board_pan_active_ = false;
  uint32_t board_pan_button_ = 0u;
  float board_pan_start_x_ = 0.0f;
  float board_pan_start_scroll_ = 0.0f;
  float board_pan_last_x_ = 0.0f;
  uint64_t board_pan_last_ms_ = 0u;
  bool board_pan_moved_ = false;
  float board_max_scroll_ = 0.0f;
  float board_content_w_ = 0.0f;
  float board_world_total_w_ = 0.0f;
  float board_left_pad_ = 0.0f;
  int32_t pressed_stomp_uid_ = 0;
  std::unordered_map<int32_t, int> eq_tabs_{};
  std::unordered_map<int32_t, int> mb_active_bands_{};

  // CPU meter smoothing/throttle & update notification tracking
  float displayed_cpu_pct_ = 0.0f;
  uint64_t last_cpu_display_ms_ = 0u;
  bool cpu_display_initialized_ = false;
  bool cpu_profiler_active_ = false;
  std::unordered_map<uint64_t, float> cpu_mod_ema_{};
  std::vector<UiSnapshot::CpuModuleStat> displayed_cpu_breakdown_{};
  uint64_t last_cpu_breakdown_ms_ = 0u;
  uint64_t last_handled_update_seq_ = 0u;
  std::string local_update_popup_shown_version_;

  // Overlays & modals
  OverlayKind active_overlay_ = OverlayKind::kNone;
  int32_t menu_slot_uid_ = 0;
  UiRect menu_anchor_{};
  float menu_scroll_ = 0.0f;
  float menu_max_scroll_ = 0.0f;
  std::string context_preset_id_{};
  int context_scene_idx_ = 0;
  int save_scene_idx_ = -1;
  std::string context_section_name_{};
  std::string context_saved_pedal_id_{};
  std::string context_saved_pedal_name_{};
  bool color_menu_for_saved_pedal_ = false;
  std::string pending_delete_section_{};
  int pending_delete_section_count_ = 0;
  std::string pending_preset_switch_id_{};
  int pending_reset_scene_idx_ = -1;
  bool apply_t3k_after_save_as_ = false;
  std::string context_asset_path_{};
  std::string context_asset_label_{};
  std::string context_asset_fav_key_{};
  bool context_asset_is_user_ = false;
  bool context_asset_is_ir_ = false;
  bool context_asset_is_full_rig_ = false;
  std::string pending_full_rig_drop_path_{};
  bool full_rig_remember_checked_ = false;
  std::string modal_text_{};
  std::string modal_category_ = "Distortion";
  std::string modal_tone_tag_ = "high";
  float save_as_folder_scroll_ = 0.0f;
  float save_as_folder_max_scroll_ = 0.0f;
  UiRect save_as_folder_clip_{};
  std::string modal_target_id_{};
  bool save_as_new_folder_return_ = false;
  std::string saved_save_as_text_{};
  std::string saved_save_as_tone_ = "high";
  int saved_save_as_scene_idx_ = -1;
  struct CopiedModuleSettings {
    bool valid = false;
    dsp::ModuleType type = dsp::ModuleType::kAmp;
    std::array<double, dsp::kMaxSlotParams> params{};
    std::array<bool, dsp::kMaxSlotToggles> toggles{};
    int32_t mode = 0;
    int32_t seg = 0;
    int32_t asset_idx = -1;
    int32_t asset_idx_b = -1;
    uint8_t color_idx = 0;
    std::string nam_model_path{};
  } copied_module_{};
  size_t text_cursor_ = 0;
  size_t text_sel_anchor_ = 0;

  // Drag / interaction state
  clap_id drag_param_id_ = UINT32_MAX;
  int32_t drag_knob_slot_uid_ = 0;
  size_t drag_knob_slot_param_ = 0;
  double drag_knob_min_ = 0.0;
  double drag_knob_max_ = 100.0;
  bool drag_knob_bipolar_ = false;
  bool drag_knob_log_ = false;
  bool drag_knob_inverted_ = false;
  bool drag_fx_zero_off_ = false;
  float drag_start_y_ = 0.0f;
  float drag_last_y_ = 0.0f;
  float drag_last_x_ = 0.0f;
  double drag_cur_norm_ = 0.0;
  double drag_start_val_ = 0.0;
  bool dragging_knob_ = false;
  clap_id drag_gesture_param_id_ = UINT32_MAX;

  bool dragging_eq_fader_ = false;
  int32_t drag_eq_slot_uid_ = 0;
  size_t drag_eq_band_ = 0;
  UiRect drag_eq_track_{};
  double drag_eq_cur_val_ = 0.0;

  bool dragging_eq_chug_ = false;
  int32_t drag_eq_chug_slot_uid_ = 0;
  double drag_eq_chug_cur_val_ = 0.0;

  bool dragging_eq_notch_node_ = false;
  int drag_eq_notch_idx_ = -1;
  int32_t drag_eq_notch_slot_uid_ = 0;
  double drag_eq_notch_cur_f_ = 2800.0;
  double drag_eq_notch_cur_c_ = 0.0;

  int eq_selected_notch_ = 0;
  int32_t eq_analyzer_uid_ = -1;
  int32_t mb_analyzer_uid_ = -1;

  bool dragging_mb_xover_ = false;
  int drag_mb_xover_idx_ = -1;
  int32_t drag_mb_xover_slot_uid_ = 0;
  double drag_mb_xover_cur_hz_ = 145.0;

  bool dragging_mb_bias_ = false;
  int32_t drag_mb_bias_slot_uid_ = 0;
  int drag_mb_bias_band_ = 0;
  double drag_mb_bias_start_val_ = 0.0;
  double drag_mb_bias_cur_val_ = 0.0;
  bool drag_mb_bias_moved_ = false;

  // v1.5 External FX UI picker state
  int32_t extfx_picker_slot_uid_ = 0;
  size_t extfx_param_knob_idx_ = 0;
  int extfx_format_filter_ = 0;  // 0=All, 1=VST3, 2=AU
  std::string extfx_search_query_{};
  bool extfx_search_focused_ = false;
  float extfx_picker_scroll_ = 0.0f;
  float extfx_picker_max_scroll_ = 0.0f;
  std::string extfx_param_query_{};
  bool extfx_param_focused_ = false;
  float extfx_param_scroll_ = 0.0f;
  float extfx_param_max_scroll_ = 0.0f;
  int dragging_extfx_scrollbar_kind_ = 0;  // 0=none, 1=plugin picker, 2=param picker
  float extfx_scrollbar_grab_offset_y_ = 0.0f;
  int dragging_extfx_util_idx_ = -1;  // -1=none, 0=In, 1=Mix, 2=Out
  int32_t drag_extfx_util_slot_uid_ = 0;
  float drag_extfx_util_start_y_ = 0.0f;
  double drag_extfx_util_start_val_ = 0.0;
  int drag_extfx_qk_src_ = -1;
  int drag_extfx_qk_dst_ = -1;
  int32_t drag_extfx_qk_slot_uid_ = 0;
  float drag_extfx_qk_start_x_ = 0.0f;
  float drag_extfx_qk_start_y_ = 0.0f;
  bool drag_extfx_qk_moved_ = false;
  std::vector<extfx::ExternalParamInfo> cached_extfx_params_{};
  int32_t extfx_context_slot_uid_ = 0;
  int extfx_context_knob_idx_ = -1;
  bool eq_analyzer_active_ = false;
  bool mb_analyzer_active_ = false;
  bool widener_scope_active_ = false;
  int32_t widener_scope_uid_ = -1;
  bool widener_scope_lissajous_ = false;

  bool dragging_rail_tile_ = false;
  bool drag_rail_copy_ = false;
  bool drag_rail_defer_single_click_ = false;
  int32_t drag_rail_uid_ = 0;
  std::vector<int32_t> drag_rail_uids_{};
  int32_t pending_alt_delete_uid_ = 0;
  int32_t pending_rail_power_uid_ = 0;
  bool pending_rail_power_alt_ = false;
  float drag_rail_start_x_ = 0.0f;
  float drag_rail_start_y_ = 0.0f;
  int drag_drop_gap_ = -1;
  std::array<float, dsp::kMaxChainItems> rail_live_mid_x_{};
  std::array<int32_t, dsp::kMaxChainItems> rail_live_unit_uids_{};
  int rail_live_unit_count_ = 0;
  std::array<float, dsp::kMaxChainItems> rail_b_live_mid_x_{};
  std::array<int32_t, dsp::kMaxChainItems> rail_b_live_unit_uids_{};
  int rail_b_live_unit_count_ = 0;
  std::array<float, dsp::kMaxChainItems> rail_pre_live_mid_x_{};
  std::array<int32_t, dsp::kMaxChainItems> rail_pre_live_unit_uids_{};
  int rail_pre_live_unit_count_ = 0;
  std::array<float, dsp::kMaxChainItems> rail_post_live_mid_x_{};
  std::array<int32_t, dsp::kMaxChainItems> rail_post_live_unit_uids_{};
  int rail_post_live_unit_count_ = 0;
  std::unordered_map<int32_t, float> rail_tile_anim_x_{};
  uint64_t rail_tile_anim_last_ms_ = 0u;
  int32_t drag_board_uid_ = 0;
  std::vector<int32_t> drag_board_uids_{};
  bool dragging_board_card_ = false;
  bool drag_board_delete_ = false;
  bool drag_board_defer_single_click_ = false;
  float drag_board_start_x_ = 0.0f;
  float drag_board_start_y_ = 0.0f;
  int drag_board_drop_gap_ = -1;
  UiRect drag_board_screen_rect_{};
  float drag_board_grab_dx_ = 0.0f;
  float drag_board_grab_dy_ = 0.0f;
  bool drag_board_capture_pending_ = false;
  BLImage drag_board_card_img_{};
  std::array<float, dsp::kMaxChainItems> board_live_mid_x_{};
  int board_live_unit_count_ = 0;
  std::unordered_map<int32_t, float> board_card_anim_x_{};
  uint64_t board_card_anim_last_ms_ = 0u;

  // Middle-mouse handscroll (pan) state: 0=None, 1=Rail, 2=Pedalboard, 3=Looper Grid
  uint8_t handscroll_zone_ = 0u;
  float handscroll_start_x_ = 0.0f;
  float handscroll_start_y_ = 0.0f;
  float handscroll_start_scroll_x_ = 0.0f;
  float handscroll_start_scroll_y_ = 0.0f;
  double handscroll_start_looper_bar_ = 0.0;

  bool dragging_sidebar_mod_ = false;
  dsp::ModuleType drag_sidebar_mod_type_ = dsp::ModuleType::kComp;
  std::string drag_sidebar_saved_pedal_id_;
  std::string drag_sidebar_saved_pedal_label_;
  uint8_t drag_sidebar_saved_pedal_color_ = 0;

  // v1.3 MIDI Keyboard/List Dock & Preset Drag-to-Key State
  bool midi_dock_open_ = false;
  int midi_dock_tab_ = 0;  // 0 = Keyboard, 1 = List
  int midi_dock_base_octave_ = 4;
  float midi_list_scroll_ = 0.0f;
  float midi_list_max_scroll_ = 0.0f;
  int midi_selected_note_ = 64;  // E4
  int midi_ctx_note_ = 60;
  size_t midi_ctx_row_idx_ = 0;
  struct KnobCtxTarget {
    bool is_gate_toggle = false;
    uint32_t param_id = 0xFFFFFFFFu;
    int32_t slot_uid = 0;
    uint8_t module_type = 0xFFu;
    int slot_param_idx = -1;
    double min_val = 0.0;
    double max_val = 1.0;
    double default_val = 0.0;
    std::string label;
    OverlayKind popover_overlay = OverlayKind::kNone;
  } knob_ctx_;
  bool dragging_preset_midi_ = false;
  std::string drag_preset_id_{};
  std::string drag_preset_name_{};
  std::string drag_preset_cat_{};
  float drag_preset_start_x_ = -100.0f;
  float drag_preset_start_y_ = -100.0f;

  double panic_flash_until_ms_ = 0.0;
  float viewport_w_ = static_cast<float>(kWinWidth);
  float viewport_h_ = static_cast<float>(kWinHeight);
  float effective_ui_zoom_ = -1.0f;
  float current_sidebar_max_w() const noexcept {
    if (sidebar_tab_ == SidebarTab::kTone3000 && spotlight_target_ == SpotlightTarget::kNone) {
      return std::clamp(viewport_w_ - 240.0f, kSidebarMaxW, kT3kSidebarMaxW);
    }
    return std::clamp(viewport_w_ - 680.0f, kSidebarMaxW, kSidebarWideMaxW);
  }
  bool dragging_resize_ = false;
  float resize_anchor_dx_ = 0.0f;
  float resize_anchor_dy_ = 0.0f;
  uint64_t last_resize_req_ms_ = 0;

  float hover_x_ = -1000.0f;
  float hover_y_ = -1000.0f;
  uint32_t hover_mods_ = 0u;
  bool file_drag_active_ = false;
  bool file_drag_is_wav_ = false;
  UiDragPayload file_drag_payload_{};
  float file_drag_x_ = -1000.0f;
  float file_drag_y_ = -1000.0f;
  std::string import_toast_msg_{};
  uint64_t import_toast_until_ms_ = 0;
  uint8_t last_t3k_target_kind_ = 0u;
  int32_t last_t3k_slot_uid_ = -1;
  uint8_t coach_dismissed_mask_ = 0u;
  UiCursorHint cursor_hint_ = UiCursorHint::kDefault;

  clap_id last_click_param_ = UINT32_MAX;
  int32_t last_click_slot_uid_ = 0;
  size_t last_click_slot_param_ = 0;
  double last_click_time_ = -10.0;

  // 64-step rig undo / redo stacks
  std::vector<ChainUndoEntry> undo_stack_{};
  std::vector<ChainUndoEntry> redo_stack_{};
  bool pending_undo_active_ = false;
  bool pending_undo_dirty_ = false;
  ChainUndoEntry pending_undo_entry_{};
  uint64_t last_scroll_undo_key_ = 0u;
  uint64_t last_scroll_undo_ms_ = 0u;

  // Phase 1 UI state (EQ tab, A/B hover, smoothed bottom-bar readouts)
  int eq_tab_ = 0;  // 0 = Bands, 1 = Notches
  bool hover_ab_a_ = false;
  bool hover_ab_b_ = false;
  bool hover_ab_copy_ = false;
  double disp_in_db_ = -60.0;
  double disp_out_db_ = -60.0;
  uint64_t last_meter_txt_ms_ = 0;
  uint64_t in_peak_hold_ms_ = 0;
  uint64_t out_peak_hold_ms_ = 0;
  uint64_t in_clip_until_ms_ = 0;
  uint64_t out_clip_until_ms_ = 0;
  bool meter_disp_initialized_ = false;
  uint64_t ab_copied_until_ms_ = 0;
  std::string preset_error_msg_{};
  uint64_t preset_error_until_ms_ = 0;
  uint8_t last_cal_state_ = 0;
  uint64_t cal_auto_clear_at_ms_ = 0;
  float scroll_accum_ = 0.0f;

  // v1.4 Utility Strip & Popover interaction state
  uint64_t tap_flash_until_ms_ = 0;
  bool dragging_bpm_ = false;
  float drag_bpm_last_y_ = 0.0f;
  double drag_bpm_val_ = 120.0;
  bool drag_bpm_moved_ = false;
  int dragging_metro_knob_ = -1;  // -1=none, 0=Volume, 1=Pan
  float drag_metro_last_y_ = 0.0f;
  double drag_metro_cur_norm_ = 0.0;
  int last_click_metro_knob_ = -1;
  double last_click_metro_time_ = -10.0;
  float tuner_vis_cents_ = 0.0f;
  int tuner_vis_note_ = -1;
  uint64_t tuner_vis_last_ms_ = 0;
  bool metro_timesig_focused_ = false;
  std::string metro_timesig_text_{};
  bool dragging_timesig_ = false;
  bool drag_timesig_moved_ = false;
  int drag_timesig_part_ = 0;
  float drag_timesig_last_y_ = 0.0f;
  double drag_timesig_accum_ = 0.0;

  // Dual / Stereo Signal Chain UI state (v1.7)
  bool is_editing_chain_b() const noexcept;
  bool is_dual_chain_audible(uint8_t chain_idx) const noexcept;
  const dsp::ModularChainSnapshot& active_chain() const noexcept;
  const std::array<std::string, dsp::kMaxChainItems>& active_custom_paths() const noexcept;
  void draw_dual_signal_rail(BLContext& ctx);
  void draw_dual_mixer_panel(BLContext& ctx);
  void draw_dual_split_popover(BLContext& ctx);
  void update_dual_mixer_meters(uint64_t now_ms);

  std::array<float, 4> mix_meter_disp_{};
  std::array<float, 4> mix_meter_peak_{};
  std::array<uint64_t, 4> mix_meter_hold_ms_{};
  uint64_t mix_meter_last_ms_ = 0;
  bool dragging_mix_fader_ = false;
  uint8_t drag_mix_chain_ = 0;
  float drag_mix_fader_start_y_ = 0.0f;
  double drag_mix_fader_start_db_ = 0.0;
  uint64_t drag_mix_fader_last_ms_ = 0;
  bool drag_mix_fader_moved_ = false;
  bool hovered_split_slot_ = false;
  bool hovered_split_node_ = false;
  bool hovered_mix_node_ = false;

  // v1.8.1 Minimalist DAW-Style Looper Drawer UI state
  bool is_looper_expanded() const noexcept { return looper_height_ > 260.0f; }
  float looper_height_ = kLooperCompactH;
  bool looper_height_pref_synced_ = false;
  bool looper_snap_enabled_ = true;
  int looper_clip_selected_layer_ = -1;
  int looper_clip_selected_clip_ = -1;
  float looper_scroll_ = 0.0f;
  float looper_max_scroll_ = 0.0f;
  uint64_t looper_scroll_ms_ = 0u;
  double looper_view_start_bar_ = 0.0;
  double looper_view_bars_ = 8.0;
  bool looper_zoom_user_override_ = false;
  uint64_t looper_last_sent_v0_ = 0u;
  uint64_t looper_last_sent_v1_ = 0u;
  bool dragging_looper_height_ = false;
  double last_click_looper_handle_time_ = -10.0;
  float drag_looper_start_y_ = 0.0f;
  float drag_looper_start_h_ = kLooperCompactH;
  bool dragging_looper_bpm_ = false;
  float drag_looper_bpm_start_y_ = 0.0f;
  float drag_looper_bpm_start_val_ = 120.0f;
  int sweeping_looper_ms_mode_ = 0;  // 0=none, 1=mute, 2=solo
  bool sweeping_looper_ms_target_ = false;
  int sweeping_looper_ms_last_layer_ = -1;
  int dragging_looper_ruler_mode_ = 0;  // 0=none, 1=create, 2=left_edge, 3=right_edge, 4=scrub
  uint64_t drag_looper_sel_anchor_ = 0u;
  uint64_t drag_looper_sel_start_ = 0u;
  uint64_t drag_looper_sel_end_ = 0u;
  float drag_looper_ruler_start_x_ = 0.0f;
  bool drag_looper_ruler_moved_ = false;
  double last_click_looper_ruler_time_ = -10.0;
  double last_click_looper_lane_time_ = -10.0;
  double last_click_looper_empty_time_ = -10.0;
  int dragging_looper_vol_layer_ = -1;
  double last_click_looper_vol_time_ = -10.0;
  int last_click_looper_vol_layer_ = -1;
  // Clip interactive editing (move / trim / fade / duplicate)
  int looper_clip_drag_mode_ = 0;  // 0=none, 1=move, 2=trim_l, 3=trim_r, 4=fade_in, 5=fade_out, 6=dup
  int looper_clip_drag_layer_ = -1;
  int looper_clip_drag_clip_ = -1;
  int looper_clip_drag_target_layer_ = -1;
  float looper_clip_drag_start_x_ = 0.0f;
  uint64_t looper_clip_orig_start_ = 0u;
  uint64_t looper_clip_orig_offset_ = 0u;
  uint64_t looper_clip_orig_len_ = 0u;
  uint64_t looper_clip_orig_fade_in_ = 0u;
  uint64_t looper_clip_orig_fade_out_ = 0u;
  uint64_t looper_clip_preview_start_ = 0u;
  uint64_t looper_clip_preview_offset_ = 0u;
  uint64_t looper_clip_preview_len_ = 0u;
  uint64_t looper_clip_preview_fade_in_ = 0u;
  uint64_t looper_clip_preview_fade_out_ = 0u;
  bool looper_clip_snap_guide_active_ = false;
  uint64_t looper_clip_snap_guide_sample_ = 0u;
  int looper_ctx_layer_ = -1;
  int looper_ctx_clip_ = -1;
  float looper_ctx_x_ = 0.0f;
  float looper_ctx_y_ = 0.0f;
  bool last_action_was_looper_ = false;
  // Subtle monochrome reactive stage backdrop (toggleable in NamStage menu)
  bool reactive_backdrop_enabled_ = true;
  bool mouse_wheel_knobs_ = false;
  bool mouse_wheel_knobs_pref_synced_ = false;
  float reactive_env_ = 0.0f;
  float reactive_slow_ = 0.0f;
  std::string last_seen_preset_id_;
};

}  // namespace rt_amp::ui
