#include "assets/FactoryAssets.h"
#include "assets/FactoryPresets.h"
#include "dsp/GraphicEq.h"
#include "assets/PresetManager.h"
#include "dsp/ModularTypes.h"
#include "midi/MidiMapManager.h"
#include "plugin/rt_amp_ids.h"
#include "ui/UiRenderer.h"
#include "ui/UiState.h"
#include "ui/UiTokens.h"

#include <blend2d/blend2d.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

#define CHECK(cond)                                                           \
  do {                                                                        \
    if (!(cond)) {                                                            \
      std::fprintf(stderr, "FAIL at %s:%d: %s\n", __FILE__, __LINE__, #cond); \
      return false;                                                           \
    }                                                                         \
  } while (0)

class MockUiBridge final : public rt_amp::ui::UiHostBridge {
 public:
  explicit MockUiBridge(const fs::path& temp_user_root) {
    pm_.set_root_dir_override(temp_user_root);
    pm_.rescan();
    for (size_t i = 0; i < rt_amp::kParamCount; ++i) {
      snap_.params[i] = rt_amp::kParamDescs[i].default_val;
    }
    user_nams_ = {
        {"5150 III Red (User)", "/Users/test/NAMs/5150_Red.nam", "NAMs", false},
        {"LoneStar Clean (User)", "/Users/test/NAMs/LoneStar.nam", "NAMs", false},
        {"Soldano SLO Crunch", "/Users/test/TONE3000/Soldano_SLO.nam", "TONE3000", true},
    };
    user_irs_ = {
        {"Zilla 212 V30 (User)", "/Users/test/IRs/Zilla212.wav", "IRs"},
    };
    load_master(0);  // Rhythm 1 (Massive Djent)
    snap_.looper.sample_rate = 48000.0;
    snap_.looper.bpm = snap_.metronome_bpm;
    snap_.looper.time_sig_num = snap_.metronome_time_sig_num;
    snap_.looper.time_sig_den = snap_.metronome_time_sig_den;
    snap_.looper.max_samples = 48000u * 60u;
    snap_.looper.layers[0].exists = true;
  }

  void rebuild_canonical_chain_from_params() {
    auto ch = rt_amp::dsp::make_canonical_chain(get_param(rt_amp::kParamEqPostFx) > 0.5);
    for (uint8_t i = 0; i < ch.count; ++i) {
      auto& s = ch.slots[i];
      switch (s.type) {
        case rt_amp::dsp::ModuleType::kComp:
          s.enabled = get_param(rt_amp::kParamCompEnable) > 0.5;
          s.params[rt_amp::dsp::slot_param::kCompAmount] = get_param(rt_amp::kParamCompAmount);
          s.params[rt_amp::dsp::slot_param::kCompMix] = get_param(rt_amp::kParamCompMix);
          s.params[rt_amp::dsp::slot_param::kCompLevelDb] = get_param(rt_amp::kParamCompLevelDb);
          s.params[rt_amp::dsp::slot_param::kCompAttack] = get_param(rt_amp::kParamCompAttack);
          s.params[rt_amp::dsp::slot_param::kCompModel] = get_param(rt_amp::kParamCompModel);
          s.seg = (static_cast<int>(std::lround(get_param(rt_amp::kParamCompModel))) == 2) ? 1 : 0;
          break;
        case rt_amp::dsp::ModuleType::kDrive: {
          s.enabled = get_param(rt_amp::kParamDriveEnable) > 0.5;
          const int dm = static_cast<int>(std::lround(get_param(rt_amp::kParamDriveMode)));
          s.seg = (dm >= 5) ? 1 : 0;
          s.mode = dm;
          s.asset_idx = (dm >= 5) ? (dm - 5) : -1;
          s.params[rt_amp::dsp::slot_param::kDriveAmount] = get_param(rt_amp::kParamDriveAmount);
          s.params[rt_amp::dsp::slot_param::kDriveTone] = get_param(rt_amp::kParamDriveTone);
          s.params[rt_amp::dsp::slot_param::kDriveLevelDb] = get_param(rt_amp::kParamDriveLevelDb);
          s.params[rt_amp::dsp::slot_param::kDriveAttack] = get_param(rt_amp::kParamDriveAttack);
          s.params[rt_amp::dsp::slot_param::kDriveBrightDb] = get_param(rt_amp::kParamDriveBrightDb);
          break;
        }
        case rt_amp::dsp::ModuleType::kAmp:
          s.enabled = get_param(rt_amp::kParamAmpEnable) > 0.5;
          s.asset_idx = static_cast<int32_t>(std::lround(get_param(rt_amp::kParamAmpModel)));
          s.params[rt_amp::dsp::slot_param::kAmpGain] = get_param(rt_amp::kParamAmpGain);
          s.params[rt_amp::dsp::slot_param::kAmpBass] = get_param(rt_amp::kParamAmpBass);
          s.params[rt_amp::dsp::slot_param::kAmpMid] = get_param(rt_amp::kParamAmpMid);
          s.params[rt_amp::dsp::slot_param::kAmpTreble] = get_param(rt_amp::kParamAmpTreble);
          s.params[rt_amp::dsp::slot_param::kAmpTight] = get_param(rt_amp::kParamAmpTight);
          s.params[rt_amp::dsp::slot_param::kAmpPresence] = get_param(rt_amp::kParamAmpPresence);
          break;
        case rt_amp::dsp::ModuleType::kCab:
          s.enabled = get_param(rt_amp::kParamCabEnable) > 0.5;
          s.asset_idx = static_cast<int32_t>(std::lround(get_param(rt_amp::kParamCabAIr)));
          s.asset_idx_b = static_cast<int32_t>(std::lround(get_param(rt_amp::kParamCabBIr)));
          s.params[rt_amp::dsp::slot_param::kCabBlend] = get_param(rt_amp::kParamCabBlend);
          s.params[rt_amp::dsp::slot_param::kCabLowCutHz] = get_param(rt_amp::kParamCabLowCutHz);
          s.params[rt_amp::dsp::slot_param::kCabHiCutHz] = get_param(rt_amp::kParamCabHiCutHz);
          s.params[rt_amp::dsp::slot_param::kCabRoom] = get_param(rt_amp::kParamCabRoom);
          s.toggles[0] = true;
          s.toggles[1] = get_param(rt_amp::kParamCabPhaseB) > 0.5;
          s.toggles[2] = (s.params[rt_amp::dsp::slot_param::kCabBlend] > 0.01);
          break;
        case rt_amp::dsp::ModuleType::kEq:
          s.enabled = get_param(rt_amp::kParamEqEnable) > 0.5;
          s.params[rt_amp::dsp::slot_param::kEqChugAmount] = get_param(rt_amp::kParamEqChugMode);
          s.params[0] = get_param(rt_amp::kParamEqBand0);
          s.params[1] = get_param(rt_amp::kParamEqBand1);
          s.params[2] = get_param(rt_amp::kParamEqBand2);
          s.params[3] = get_param(rt_amp::kParamEqBand3);
          s.params[4] = get_param(rt_amp::kParamEqBand4);
          s.params[5] = get_param(rt_amp::kParamEqBand5);
          break;
        case rt_amp::dsp::ModuleType::kDelay:
          s.enabled = get_param(rt_amp::kParamDelayEnable) > 0.5;
          s.mode = static_cast<int32_t>(std::lround(get_param(rt_amp::kParamDelayMode)));
          s.params[rt_amp::dsp::slot_param::kDelayMix] = get_param(rt_amp::kParamDelayMix);
          s.params[rt_amp::dsp::slot_param::kDelayTimeMs] = get_param(rt_amp::kParamDelayTimeMs);
          s.params[rt_amp::dsp::slot_param::kDelayFeedback] = get_param(rt_amp::kParamDelayFeedback);
          s.params[rt_amp::dsp::slot_param::kDelayMod] = get_param(rt_amp::kParamDelayMod);
          s.params[rt_amp::dsp::slot_param::kDelayLowCutHz] = get_param(rt_amp::kParamDelayLowCutHz);
          s.params[rt_amp::dsp::slot_param::kDelayHiCutHz] = get_param(rt_amp::kParamDelayHiCutHz);
          s.toggles[0] = get_param(rt_amp::kParamDelaySync) > 0.5;
          s.toggles[1] = get_param(rt_amp::kParamDelayPingPong) > 0.5;
          break;
        case rt_amp::dsp::ModuleType::kReverb:
          s.enabled = get_param(rt_amp::kParamReverbEnable) > 0.5;
          s.mode = static_cast<int32_t>(std::lround(get_param(rt_amp::kParamReverbMode)));
          s.params[rt_amp::dsp::slot_param::kReverbMix] = get_param(rt_amp::kParamReverbMix);
          s.params[rt_amp::dsp::slot_param::kReverbDecaySec] = get_param(rt_amp::kParamReverbDecaySec);
          s.params[rt_amp::dsp::slot_param::kReverbSize] = get_param(rt_amp::kParamReverbSize);
          s.params[rt_amp::dsp::slot_param::kReverbPreDelayMs] = get_param(rt_amp::kParamReverbPreDelayMs);
          s.params[rt_amp::dsp::slot_param::kReverbLowCutHz] = get_param(rt_amp::kParamReverbLowCutHz);
          s.params[rt_amp::dsp::slot_param::kReverbHiCutHz] = get_param(rt_amp::kParamReverbHiCutHz);
          s.params[rt_amp::dsp::slot_param::kReverbDamp] = get_param(rt_amp::kParamReverbDamp);
          s.toggles[0] = get_param(rt_amp::kParamReverbFreeze) > 0.5;
          break;
        default:
          break;
      }
    }
    snap_.chain = ch;
  }

  void sync_canonical_from_params() {
    for (uint8_t i = 0; i < snap_.chain.count; ++i) {
      auto& s = snap_.chain.slots[i];
      if (snap_.chain.find_first_index(s.type) != static_cast<int>(i)) continue;
      switch (s.type) {
        case rt_amp::dsp::ModuleType::kComp:
          s.enabled = get_param(rt_amp::kParamCompEnable) > 0.5;
          s.params[rt_amp::dsp::slot_param::kCompAmount] = get_param(rt_amp::kParamCompAmount);
          s.params[rt_amp::dsp::slot_param::kCompMix] = get_param(rt_amp::kParamCompMix);
          s.params[rt_amp::dsp::slot_param::kCompLevelDb] = get_param(rt_amp::kParamCompLevelDb);
          s.params[rt_amp::dsp::slot_param::kCompModel] = get_param(rt_amp::kParamCompModel);
          s.seg = (static_cast<int>(std::lround(get_param(rt_amp::kParamCompModel))) == 2) ? 1 : 0;
          break;
        case rt_amp::dsp::ModuleType::kDrive: {
          s.enabled = get_param(rt_amp::kParamDriveEnable) > 0.5;
          const int dm = static_cast<int>(std::lround(get_param(rt_amp::kParamDriveMode)));
          s.seg = (dm >= 5) ? 1 : 0;
          s.mode = dm;
          s.asset_idx = (dm >= 5) ? (dm - 5) : -1;
          s.params[rt_amp::dsp::slot_param::kDriveAmount] = get_param(rt_amp::kParamDriveAmount);
          s.params[rt_amp::dsp::slot_param::kDriveTone] = get_param(rt_amp::kParamDriveTone);
          s.params[rt_amp::dsp::slot_param::kDriveLevelDb] = get_param(rt_amp::kParamDriveLevelDb);
          s.params[rt_amp::dsp::slot_param::kDriveAttack] = get_param(rt_amp::kParamDriveAttack);
          s.params[rt_amp::dsp::slot_param::kDriveBrightDb] = get_param(rt_amp::kParamDriveBrightDb);
          break;
        }
        case rt_amp::dsp::ModuleType::kAmp:
          s.enabled = get_param(rt_amp::kParamAmpEnable) > 0.5;
          s.asset_idx = static_cast<int32_t>(std::lround(get_param(rt_amp::kParamAmpModel)));
          s.params[rt_amp::dsp::slot_param::kAmpGain] = get_param(rt_amp::kParamAmpGain);
          s.params[rt_amp::dsp::slot_param::kAmpBass] = get_param(rt_amp::kParamAmpBass);
          s.params[rt_amp::dsp::slot_param::kAmpMid] = get_param(rt_amp::kParamAmpMid);
          s.params[rt_amp::dsp::slot_param::kAmpTreble] = get_param(rt_amp::kParamAmpTreble);
          s.params[rt_amp::dsp::slot_param::kAmpTight] = get_param(rt_amp::kParamAmpTight);
          s.params[rt_amp::dsp::slot_param::kAmpPresence] = get_param(rt_amp::kParamAmpPresence);
          break;
        case rt_amp::dsp::ModuleType::kCab:
          s.enabled = get_param(rt_amp::kParamCabEnable) > 0.5;
          s.asset_idx = static_cast<int32_t>(std::lround(get_param(rt_amp::kParamCabAIr)));
          s.asset_idx_b = static_cast<int32_t>(std::lround(get_param(rt_amp::kParamCabBIr)));
          s.params[rt_amp::dsp::slot_param::kCabBlend] = get_param(rt_amp::kParamCabBlend);
          s.params[rt_amp::dsp::slot_param::kCabLowCutHz] = get_param(rt_amp::kParamCabLowCutHz);
          s.params[rt_amp::dsp::slot_param::kCabHiCutHz] = get_param(rt_amp::kParamCabHiCutHz);
          s.params[rt_amp::dsp::slot_param::kCabRoom] = get_param(rt_amp::kParamCabRoom);
          s.toggles[1] = get_param(rt_amp::kParamCabPhaseB) > 0.5;
          break;
        case rt_amp::dsp::ModuleType::kEq:
          s.enabled = get_param(rt_amp::kParamEqEnable) > 0.5;
          s.params[rt_amp::dsp::slot_param::kEqChugAmount] = get_param(rt_amp::kParamEqChugMode);
          for (size_t b = 0; b < 6; ++b) s.params[b] = get_param(rt_amp::kParamEqBand0 + static_cast<clap_id>(b));
          break;
        case rt_amp::dsp::ModuleType::kDelay:
          s.enabled = get_param(rt_amp::kParamDelayEnable) > 0.5;
          s.mode = static_cast<int32_t>(std::lround(get_param(rt_amp::kParamDelayMode)));
          s.params[rt_amp::dsp::slot_param::kDelayMix] = get_param(rt_amp::kParamDelayMix);
          s.params[rt_amp::dsp::slot_param::kDelayTimeMs] = get_param(rt_amp::kParamDelayTimeMs);
          s.params[rt_amp::dsp::slot_param::kDelayFeedback] = get_param(rt_amp::kParamDelayFeedback);
          s.toggles[0] = get_param(rt_amp::kParamDelaySync) > 0.5;
          s.toggles[1] = get_param(rt_amp::kParamDelayPingPong) > 0.5;
          break;
        case rt_amp::dsp::ModuleType::kReverb:
          s.enabled = get_param(rt_amp::kParamReverbEnable) > 0.5;
          s.mode = static_cast<int32_t>(std::lround(get_param(rt_amp::kParamReverbMode)));
          s.params[rt_amp::dsp::slot_param::kReverbMix] = get_param(rt_amp::kParamReverbMix);
          break;
        default:
          break;
      }
    }
  }

  void sync_params_from_first_slot(const rt_amp::dsp::ChainSlotState& s) {
    if (snap_.chain.find_first_index(s.type) != snap_.chain.find_index_by_uid(s.uid)) return;
    switch (s.type) {
      case rt_amp::dsp::ModuleType::kComp:
        set_param_direct(rt_amp::kParamCompEnable, s.enabled ? 1.0 : 0.0);
        set_param_direct(rt_amp::kParamCompAmount, s.params[rt_amp::dsp::slot_param::kCompAmount]);
        set_param_direct(rt_amp::kParamCompMix, s.params[rt_amp::dsp::slot_param::kCompMix]);
        set_param_direct(rt_amp::kParamCompLevelDb, s.params[rt_amp::dsp::slot_param::kCompLevelDb]);
        set_param_direct(rt_amp::kParamCompModel, s.params[rt_amp::dsp::slot_param::kCompModel]);
        break;
      case rt_amp::dsp::ModuleType::kDrive:
        set_param_direct(rt_amp::kParamDriveEnable, s.enabled ? 1.0 : 0.0);
        set_param_direct(rt_amp::kParamDriveMode, static_cast<double>(std::clamp(s.mode, 0, 8)));
        set_param_direct(rt_amp::kParamDriveAmount, s.params[rt_amp::dsp::slot_param::kDriveAmount]);
        set_param_direct(rt_amp::kParamDriveTone, s.params[rt_amp::dsp::slot_param::kDriveTone]);
        set_param_direct(rt_amp::kParamDriveLevelDb, s.params[rt_amp::dsp::slot_param::kDriveLevelDb]);
        set_param_direct(rt_amp::kParamDriveAttack, s.params[rt_amp::dsp::slot_param::kDriveAttack]);
        set_param_direct(rt_amp::kParamDriveBrightDb, s.params[rt_amp::dsp::slot_param::kDriveBrightDb]);
        break;
      case rt_amp::dsp::ModuleType::kAmp:
        set_param_direct(rt_amp::kParamAmpEnable, s.enabled ? 1.0 : 0.0);
        set_param_direct(rt_amp::kParamAmpGain, s.params[rt_amp::dsp::slot_param::kAmpGain]);
        set_param_direct(rt_amp::kParamAmpBass, s.params[rt_amp::dsp::slot_param::kAmpBass]);
        set_param_direct(rt_amp::kParamAmpMid, s.params[rt_amp::dsp::slot_param::kAmpMid]);
        set_param_direct(rt_amp::kParamAmpTreble, s.params[rt_amp::dsp::slot_param::kAmpTreble]);
        set_param_direct(rt_amp::kParamAmpTight, s.params[rt_amp::dsp::slot_param::kAmpTight]);
        set_param_direct(rt_amp::kParamAmpPresence, s.params[rt_amp::dsp::slot_param::kAmpPresence]);
        break;
      case rt_amp::dsp::ModuleType::kCab:
        set_param_direct(rt_amp::kParamCabEnable, s.enabled ? 1.0 : 0.0);
        set_param_direct(rt_amp::kParamCabBlend, s.params[rt_amp::dsp::slot_param::kCabBlend]);
        set_param_direct(rt_amp::kParamCabLowCutHz, s.params[rt_amp::dsp::slot_param::kCabLowCutHz]);
        set_param_direct(rt_amp::kParamCabHiCutHz, s.params[rt_amp::dsp::slot_param::kCabHiCutHz]);
        set_param_direct(rt_amp::kParamCabRoom, s.params[rt_amp::dsp::slot_param::kCabRoom]);
        set_param_direct(rt_amp::kParamCabPhaseB, s.toggles[1] ? 1.0 : 0.0);
        break;
      case rt_amp::dsp::ModuleType::kEq:
        set_param_direct(rt_amp::kParamEqEnable, s.enabled ? 1.0 : 0.0);
        set_param_direct(rt_amp::kParamEqChugMode, s.params[rt_amp::dsp::slot_param::kEqChugAmount]);
        for (size_t b = 0; b < 6; ++b) set_param_direct(rt_amp::kParamEqBand0 + static_cast<clap_id>(b), s.params[b]);
        break;
      case rt_amp::dsp::ModuleType::kDelay:
        set_param_direct(rt_amp::kParamDelayEnable, s.enabled ? 1.0 : 0.0);
        set_param_direct(rt_amp::kParamDelayMode, static_cast<double>(s.mode));
        set_param_direct(rt_amp::kParamDelayMix, s.params[rt_amp::dsp::slot_param::kDelayMix]);
        set_param_direct(rt_amp::kParamDelayTimeMs, s.params[rt_amp::dsp::slot_param::kDelayTimeMs]);
        set_param_direct(rt_amp::kParamDelayFeedback, s.params[rt_amp::dsp::slot_param::kDelayFeedback]);
        set_param_direct(rt_amp::kParamDelaySync, s.toggles[0] ? 1.0 : 0.0);
        set_param_direct(rt_amp::kParamDelayPingPong, s.toggles[1] ? 1.0 : 0.0);
        break;
      case rt_amp::dsp::ModuleType::kReverb:
        set_param_direct(rt_amp::kParamReverbEnable, s.enabled ? 1.0 : 0.0);
        set_param_direct(rt_amp::kParamReverbMode, static_cast<double>(s.mode));
        set_param_direct(rt_amp::kParamReverbMix, s.params[rt_amp::dsp::slot_param::kReverbMix]);
        set_param_direct(rt_amp::kParamReverbFreeze, s.toggles[0] ? 1.0 : 0.0);
        break;
      default:
        break;
    }
  }

  void set_param_direct(clap_id pid, double val) {
    const int idx = rt_amp::find_param_index(pid);
    if (idx >= 0) {
      const auto& d = rt_amp::kParamDescs[static_cast<size_t>(idx)];
      snap_.params[static_cast<size_t>(idx)] = std::clamp(val, d.min_val, d.max_val);
    }
  }

  double get_param(clap_id pid) const {
    const int idx = rt_amp::find_param_index(pid);
    return (idx >= 0) ? snap_.params[static_cast<size_t>(idx)] : 0.0;
  }

  void load_master(size_t idx) {
    if (idx >= rt_amp::assets::kMasterPresets.size()) return;
    const auto& p = rt_amp::assets::kMasterPresets[idx];
    snap_.active_master_preset_idx = static_cast<int>(idx);
    snap_.active_drive_preset_idx = rt_amp::assets::find_drive_preset_by_id(p.drive_preset_id);
    snap_.active_cab_preset_idx = rt_amp::assets::find_cab_preset_by_id(p.cab_preset_id);
    snap_.active_delay_preset_idx = rt_amp::assets::find_delay_preset_by_id(p.delay_preset_id);
    snap_.active_reverb_preset_idx = rt_amp::assets::find_reverb_preset_by_id(p.reverb_preset_id);

    set_param_direct(rt_amp::kParamBypass, 0.0);
    set_param_direct(rt_amp::kParamOutGainDb, p.out_gain_db);
    set_param_direct(rt_amp::kParamGateEnable, p.gate_enable ? 1.0 : 0.0);
    set_param_direct(rt_amp::kParamGateThresholdDb, p.gate_threshold_db);
    set_param_direct(rt_amp::kParamGateReleaseMs, p.gate_release_ms);
    set_param_direct(rt_amp::kParamGateRangeDb, p.gate_range_db);
    set_param_direct(rt_amp::kParamGateResponse, static_cast<double>(p.gate_response));

    set_param_direct(rt_amp::kParamCompEnable, p.comp_enable ? 1.0 : 0.0);
    set_param_direct(rt_amp::kParamCompModel, static_cast<double>(p.comp_model));
    set_param_direct(rt_amp::kParamCompAmount, p.comp_amount);
    set_param_direct(rt_amp::kParamCompMix, p.comp_mix);
    set_param_direct(rt_amp::kParamCompLevelDb, p.comp_level_db);
    set_param_direct(rt_amp::kParamCompAttack, static_cast<double>(p.comp_attack));

    set_param_direct(rt_amp::kParamDriveEnable, p.drive_enable ? 1.0 : 0.0);
    set_param_direct(rt_amp::kParamDriveAmount, p.drive_amount);
    set_param_direct(rt_amp::kParamDriveTone, p.drive_tone);
    set_param_direct(rt_amp::kParamDriveAttack, static_cast<double>(p.drive_attack));
    set_param_direct(rt_amp::kParamDriveLevelDb, p.drive_level_db);
    set_param_direct(rt_amp::kParamDriveBrightDb, p.drive_bright_db);
    set_param_direct(rt_amp::kParamDriveMode, static_cast<double>(p.drive_mode));

    set_param_direct(rt_amp::kParamAmpEnable, p.amp_enable ? 1.0 : 0.0);
    set_param_direct(rt_amp::kParamAmpGain, p.amp_gain);
    set_param_direct(rt_amp::kParamAmpBass, p.amp_bass);
    set_param_direct(rt_amp::kParamAmpMid, p.amp_mid);
    set_param_direct(rt_amp::kParamAmpTreble, p.amp_treble);
    set_param_direct(rt_amp::kParamAmpTight, p.amp_tight);
    set_param_direct(rt_amp::kParamAmpPresence, p.amp_presence);
    set_param_direct(rt_amp::kParamAmpModel,
                     static_cast<double>(std::max(0, rt_amp::assets::find_factory_amp_by_id(p.amp_id))));

    set_param_direct(rt_amp::kParamCabEnable, p.cab_enable ? 1.0 : 0.0);
    set_param_direct(rt_amp::kParamCabBlend, p.cab_blend);
    set_param_direct(rt_amp::kParamCabLowCutHz, p.cab_low_cut_hz);
    set_param_direct(rt_amp::kParamCabHiCutHz, p.cab_hi_cut_hz);
    set_param_direct(rt_amp::kParamCabRoom, p.cab_room_pct);
    set_param_direct(rt_amp::kParamCabPhaseB, p.cab_phase_b ? 1.0 : 0.0);
    set_param_direct(rt_amp::kParamCabAIr,
                     static_cast<double>(std::max(0, rt_amp::assets::find_factory_ir_by_id(p.cab_a_ir_id))));
    set_param_direct(rt_amp::kParamCabBIr,
                     static_cast<double>(std::max(0, rt_amp::assets::find_factory_ir_by_id(p.cab_b_ir_id))));

    set_param_direct(rt_amp::kParamEqEnable, p.eq_enable ? 1.0 : 0.0);
    set_param_direct(rt_amp::kParamEqPostFx, p.eq_post_fx ? 1.0 : 0.0);
    set_param_direct(rt_amp::kParamEqChugMode, p.eq_chug_pct);
    set_param_direct(rt_amp::kParamEqBand0, p.eq_bands[0]);
    set_param_direct(rt_amp::kParamEqBand1, p.eq_bands[1]);
    set_param_direct(rt_amp::kParamEqBand2, p.eq_bands[2]);
    set_param_direct(rt_amp::kParamEqBand3, p.eq_bands[3]);
    set_param_direct(rt_amp::kParamEqBand4, p.eq_bands[4]);
    set_param_direct(rt_amp::kParamEqBand5, p.eq_bands[5]);

    set_param_direct(rt_amp::kParamDelayEnable, p.delay_enable ? 1.0 : 0.0);
    set_param_direct(rt_amp::kParamDelayMode, static_cast<double>(p.delay_mode));
    set_param_direct(rt_amp::kParamDelaySync, static_cast<double>(p.delay_sync));
    set_param_direct(rt_amp::kParamDelayTimeMs, p.delay_time_ms);
    set_param_direct(rt_amp::kParamDelayFeedback, p.delay_feedback);
    set_param_direct(rt_amp::kParamDelayMix, p.delay_mix);
    set_param_direct(rt_amp::kParamDelayPingPong, p.delay_ping_pong ? 1.0 : 0.0);
    set_param_direct(rt_amp::kParamDelayMod, p.delay_mod);
    set_param_direct(rt_amp::kParamDelayLowCutHz, p.delay_low_cut_hz);
    set_param_direct(rt_amp::kParamDelayHiCutHz, p.delay_hi_cut_hz);

    set_param_direct(rt_amp::kParamReverbEnable, p.reverb_enable ? 1.0 : 0.0);
    set_param_direct(rt_amp::kParamReverbMode, static_cast<double>(p.reverb_mode));
    set_param_direct(rt_amp::kParamReverbMix, p.reverb_mix);
    set_param_direct(rt_amp::kParamReverbSize, p.reverb_size);
    set_param_direct(rt_amp::kParamReverbDecaySec, p.reverb_decay_s);
    set_param_direct(rt_amp::kParamReverbPreDelayMs, p.reverb_pre_delay_ms);
    set_param_direct(rt_amp::kParamReverbDamp, p.reverb_damp);
    set_param_direct(rt_amp::kParamReverbLowCutHz, p.reverb_low_cut_hz);
    set_param_direct(rt_amp::kParamReverbHiCutHz, p.reverb_hi_cut_hz);
    set_param_direct(rt_amp::kParamReverbFreeze, 0.0);

    if (!rt_amp::assets::build_special_preset_chain(idx, snap_.chain)) {
      rebuild_canonical_chain_from_params();
    }

    snap_.active_preset_is_factory = true;
    snap_.preset_dirty = false;
    for (const auto& e : pm_.entries()) {
      if (e.is_factory && e.factory_index == static_cast<int>(idx)) {
        snap_.active_preset_id = e.id;
        snap_.active_preset_name = e.name;
        snap_.active_preset_folder = e.folder;
        snap_.active_preset_tag = e.tag;
        snap_.active_preset_is_favorite = e.is_favorite;
        break;
      }
    }
    ++rev_;
  }

  nlohmann::json serialize_current_state() const {
    nlohmann::json j;
    nlohmann::json params = nlohmann::json::object();
    for (size_t i = 0; i < rt_amp::kParamCount; ++i) {
      params[rt_amp::kParamDescs[i].json_key] = snap_.params[i];
    }
    j["params"] = params;
    return j;
  }

  void read_snapshot(rt_amp::ui::UiSnapshot& out) override {
    out = snap_;
    out.active_preset_is_favorite = pm_.is_favorite(snap_.active_preset_id);
    out.user_nams = user_nams_;
    out.user_irs = user_irs_;
    if (out.in_peak_l <= 0.01f) {
      out.in_peak_l = 0.44f;
      out.in_peak_r = 0.42f;
      out.out_peak_l = 0.58f;
      out.out_peak_r = 0.56f;
      out.gate_gr_db = 14.0f;
      out.gate_gr_linear = 0.20f;
      out.swell_env_norm[0] = 0.72f;
      out.swell_thresh_norm[0] = 0.42f;
      out.swell_open[0] = true;
      out.wah_sweep_norm[0] = 0.62f;
      out.wah_sweep_hz[0] = 1140.0f;
    }
  }

  void begin_param_gesture(clap_id param_id) override {
    ++gestures_began;
    if ((param_id == rt_amp::kParamMixALevelDb || param_id == rt_amp::kParamMixBLevelDb) &&
        snap_.mix_fader_link) {
      link_gesture_active_ = true;
      link_gesture_driver_ = param_id;
      const clap_id other = (param_id == rt_amp::kParamMixALevelDb)
                                ? rt_amp::kParamMixBLevelDb
                                : rt_amp::kParamMixALevelDb;
      link_gesture_offset_db_ = get_param(other) - get_param(param_id);
    }
  }
  void set_param_from_ui(clap_id param_id, double value) override {
    set_param_direct(param_id, value);
    if (snap_.dual_enabled && snap_.active_edit_chain == 1u) {
      if (param_id == rt_amp::kParamAmpModel) {
        const int ai = snap_.chain_b.find_first_index(rt_amp::dsp::ModuleType::kAmp);
        if (ai >= 0) snap_.chain_b.slots[static_cast<size_t>(ai)].asset_idx = static_cast<int>(std::lround(value));
      } else if (param_id == rt_amp::kParamCabAIr) {
        const int ci = snap_.chain_b.find_first_index(rt_amp::dsp::ModuleType::kCab);
        if (ci >= 0) snap_.chain_b.slots[static_cast<size_t>(ci)].asset_idx = static_cast<int>(std::lround(value));
      } else if (param_id == rt_amp::kParamCabBIr) {
        const int ci = snap_.chain_b.find_first_index(rt_amp::dsp::ModuleType::kCab);
        if (ci >= 0) snap_.chain_b.slots[static_cast<size_t>(ci)].asset_idx_b = static_cast<int>(std::lround(value));
      }
    }
    if ((param_id == rt_amp::kParamMixALevelDb || param_id == rt_amp::kParamMixBLevelDb) &&
        snap_.mix_fader_link) {
      const clap_id other = (param_id == rt_amp::kParamMixALevelDb)
                                ? rt_amp::kParamMixBLevelDb
                                : rt_amp::kParamMixALevelDb;
      const double off = link_gesture_active_ ? link_gesture_offset_db_ : (get_param(other) - get_param(param_id));
      set_param_direct(other, get_param(param_id) + off);
    }
    if (param_id == rt_amp::kParamMixFaderLink) snap_.mix_fader_link = (value >= 0.5);
    if (param_id == rt_amp::kParamMixMonoCheck) snap_.mix_mono_check = (value >= 0.5);
    if (param_id == rt_amp::kParamDualSplitMode) {
      snap_.dual_split_mode = static_cast<uint8_t>(std::clamp(static_cast<int>(std::lround(value)), 0, 3));
    }
    if (!(snap_.dual_enabled && snap_.active_edit_chain == 1u)) {
      sync_canonical_from_params();
    }
    snap_.preset_dirty = true;
  }
  void end_param_gesture(clap_id param_id) override {
    ++gestures_ended;
    if (link_gesture_active_ && param_id == link_gesture_driver_) {
      link_gesture_active_ = false;
      link_gesture_driver_ = 0;
    }
  }

  void select_master_preset(size_t preset_idx) override { load_master(preset_idx); }

  void select_preset_by_id(const std::string& preset_id) override {
    for (const auto& e : pm_.entries()) {
      if (e.id != preset_id) continue;
      if (e.is_factory && e.factory_index >= 0) {
        load_master(static_cast<size_t>(e.factory_index));
        return;
      }
      nlohmann::json state;
      std::string err;
      if (pm_.load_user_preset_json(e.id, state, err) && state.contains("params")) {
        for (size_t i = 0; i < rt_amp::kParamCount; ++i) {
          const auto& key = rt_amp::kParamDescs[i].json_key;
          if (state["params"].contains(key)) {
            set_param_direct(rt_amp::kParamDescs[i].id, state["params"][key].get<double>());
          }
        }
      }
      snap_.active_master_preset_idx = -1;
      snap_.active_preset_id = e.id;
      snap_.active_preset_name = e.name;
      snap_.active_preset_folder = e.folder;
      snap_.active_preset_tag = e.tag;
      snap_.active_preset_is_factory = false;
      snap_.active_preset_is_favorite = e.is_favorite;
      snap_.preset_dirty = false;
      rebuild_canonical_chain_from_params();
      ++rev_;
      return;
    }
  }

  void select_drive_preset(size_t preset_idx) override {
    if (preset_idx >= rt_amp::assets::kDrivePresets.size()) return;
    const auto& d = rt_amp::assets::kDrivePresets[preset_idx];
    snap_.active_drive_preset_idx = static_cast<int>(preset_idx);
    set_param_direct(rt_amp::kParamDriveMode, static_cast<double>(d.mode));
    set_param_direct(rt_amp::kParamDriveAmount, d.drive_pct);
    set_param_direct(rt_amp::kParamDriveTone, d.tone_pct);
    set_param_direct(rt_amp::kParamDriveAttack, static_cast<double>(d.attack));
    set_param_direct(rt_amp::kParamDriveLevelDb, d.level_db);
    set_param_direct(rt_amp::kParamDriveBrightDb, d.bright_db);
    snap_.preset_dirty = true;
  }

  void select_cab_preset(size_t preset_idx) override {
    if (preset_idx >= rt_amp::assets::kCabPresets.size()) return;
    const auto& c = rt_amp::assets::kCabPresets[preset_idx];
    snap_.active_cab_preset_idx = static_cast<int>(preset_idx);
    set_param_direct(rt_amp::kParamCabAIr,
                     static_cast<double>(std::max(0, rt_amp::assets::find_factory_ir_by_id(c.cab_a_ir_id))));
    set_param_direct(rt_amp::kParamCabBIr,
                     static_cast<double>(std::max(0, rt_amp::assets::find_factory_ir_by_id(c.cab_b_ir_id))));
    set_param_direct(rt_amp::kParamCabBlend, c.blend_pct);
    set_param_direct(rt_amp::kParamCabLowCutHz, c.low_cut_hz);
    set_param_direct(rt_amp::kParamCabHiCutHz, c.hi_cut_hz);
    set_param_direct(rt_amp::kParamCabPhaseB, c.phase_b_invert ? 1.0 : 0.0);
    snap_.preset_dirty = true;
  }

  void select_delay_preset(size_t preset_idx) override {
    if (preset_idx >= rt_amp::assets::kDelayPresets.size()) return;
    const auto& d = rt_amp::assets::kDelayPresets[preset_idx];
    snap_.active_delay_preset_idx = static_cast<int>(preset_idx);
    set_param_direct(rt_amp::kParamDelayMode, static_cast<double>(d.mode));
    set_param_direct(rt_amp::kParamDelayMix, d.mix_pct);
    set_param_direct(rt_amp::kParamDelayTimeMs, d.time_ms);
    set_param_direct(rt_amp::kParamDelayFeedback, d.feedback_pct);
    set_param_direct(rt_amp::kParamDelaySync, static_cast<double>(d.sync));
    set_param_direct(rt_amp::kParamDelayPingPong, d.ping_pong ? 1.0 : 0.0);
    set_param_direct(rt_amp::kParamDelayMod, d.mod_pct);
    set_param_direct(rt_amp::kParamDelayLowCutHz, d.low_cut_hz);
    set_param_direct(rt_amp::kParamDelayHiCutHz, d.hi_cut_hz);
    snap_.preset_dirty = true;
  }

  void select_reverb_preset(size_t preset_idx) override {
    if (preset_idx >= rt_amp::assets::kReverbPresets.size()) return;
    const auto& rv = rt_amp::assets::kReverbPresets[preset_idx];
    snap_.active_reverb_preset_idx = static_cast<int>(preset_idx);
    set_param_direct(rt_amp::kParamReverbMode, static_cast<double>(rv.mode));
    set_param_direct(rt_amp::kParamReverbMix, rv.mix_pct);
    set_param_direct(rt_amp::kParamReverbDecaySec, rv.decay_s);
    set_param_direct(rt_amp::kParamReverbPreDelayMs, rv.pre_delay_ms);
    set_param_direct(rt_amp::kParamReverbLowCutHz, rv.low_cut_hz);
    set_param_direct(rt_amp::kParamReverbHiCutHz, rv.hi_cut_hz);
    snap_.preset_dirty = true;
  }

  void set_lock(rt_amp::ui::LockSlot slot, bool locked) override {
    switch (slot) {
      case rt_amp::ui::LockSlot::kInput: snap_.lock_input = locked; break;
      case rt_amp::ui::LockSlot::kGate: snap_.lock_gate = locked; break;
      case rt_amp::ui::LockSlot::kOutput: snap_.lock_output = locked; break;
      case rt_amp::ui::LockSlot::kTranspose: snap_.lock_transpose = locked; break;
      case rt_amp::ui::LockSlot::kDoubler: snap_.lock_doubler = locked; break;
    }
  }

  void set_tuner_enabled(bool enabled) override { snap_.tuner_on = enabled; }
  void set_tuner_mute(bool muted) override { snap_.tuner_mute = muted; }
  void set_tuner_ref_hz(float hz) override { snap_.tuner_ref_hz = std::clamp(hz, 432.0f, 446.0f); }
  void set_tuner_live_bar(bool enabled) override {
    snap_.tuner_live_bar_enabled = enabled;
    snap_.tuner_on = enabled;
  }
  void set_tuner_display_hz(bool hz) override { snap_.tuner_display_hz = hz; }
  void tap_tempo() override { ++tap_tempo_calls; }
  void set_metronome_enabled(bool enabled) override {
    snap_.metronome_on = enabled;
    snap_.metronome_active_beat = enabled ? 0 : -1;
  }
  void set_metronome_bpm(float bpm) override {
    snap_.metronome_bpm = std::clamp(bpm, 30.0f, 300.0f);
  }
  void set_metronome_volume_db(float db) override {
    snap_.metronome_volume_db = std::clamp(db, -36.0f, 6.0f);
  }
  void set_metronome_pan(float pan) override {
    snap_.metronome_pan = std::clamp(pan, -1.0f, 1.0f);
  }
  void set_metronome_time_sig(int num, int den) override {
    snap_.metronome_time_sig_num = std::clamp(num, 1, 16);
    snap_.metronome_time_sig_den = (den == 2 || den == 8 || den == 16) ? den : 4;
  }
  void set_metronome_rhythm(int div) override {
    snap_.metronome_rhythm = std::clamp(div, 0, 3);
  }
  void set_metronome_sound(int sound) override {
    snap_.metronome_sound = std::clamp(sound, 0, 3);
  }
  void cycle_metronome_beat_state(int beat_idx) override {
    if (beat_idx >= 0 && beat_idx < 16) {
      const uint8_t cur = snap_.metronome_beat_states[static_cast<size_t>(beat_idx)];
      snap_.metronome_beat_states[static_cast<size_t>(beat_idx)] =
          (cur == 2u) ? 1u : ((cur == 1u) ? 0u : 2u);
    }
  }
  int tap_tempo_calls = 0;
  uint64_t preset_revision() const override { return rev_; }

  bool toggle_preset_favorite(const std::string& preset_id) override {
    const bool fav = pm_.toggle_favorite(preset_id);
    if (preset_id == snap_.active_preset_id) snap_.active_preset_is_favorite = fav;
    ++rev_;
    return fav;
  }

  bool save_active_user_preset(std::string& out_error) override {
    std::string new_id;
    if (!pm_.save_or_override_preset(snap_.active_preset_id, serialize_current_state(), new_id,
                                     out_error)) {
      return false;
    }
    snap_.active_master_preset_idx = -1;
    snap_.active_preset_id = new_id;
    snap_.active_preset_is_factory = false;
    snap_.preset_dirty = false;
    ++rev_;
    return true;
  }

  bool save_preset_as(const std::string& folder, const std::string& name,
                      const std::string& color_tag, std::string& out_error) override {
    std::string out_id;
    if (!pm_.save_user_preset(folder, name, color_tag, serialize_current_state(), out_id,
                              out_error)) {
      return false;
    }
    snap_.active_master_preset_idx = -1;
    snap_.active_preset_id = out_id;
    snap_.active_preset_name = name;
    snap_.active_preset_folder = folder;
    snap_.active_preset_tag = color_tag;
    snap_.active_preset_is_factory = false;
    snap_.preset_dirty = false;
    ++rev_;
    return true;
  }

  bool rename_user_preset(const std::string& preset_id, const std::string& new_name,
                          std::string& out_error) override {
    std::string new_id;
    const auto st = serialize_current_state();
    if (!pm_.rename_any_preset(preset_id, new_name, &st, new_id, out_error)) return false;
    if (preset_id == snap_.active_preset_id) {
      snap_.active_preset_id = new_id;
      snap_.active_preset_name = new_name;
      snap_.active_preset_is_factory = false;
    }
    ++rev_;
    return true;
  }

  bool move_preset_to_category(const std::string& preset_id,
                               const std::string& target_category,
                               std::string& out_error) override {
    std::string new_id;
    const auto st = serialize_current_state();
    if (!pm_.move_preset_to_category(preset_id, target_category, &st, new_id, out_error)) {
      return false;
    }
    if (preset_id == snap_.active_preset_id) {
      snap_.active_preset_id = new_id;
      snap_.active_preset_folder = target_category;
      snap_.active_preset_is_factory = false;
    }
    ++rev_;
    return true;
  }

  bool restore_factory_defaults(std::string& /*out_error*/) override {
    pm_.restore_factory_defaults();
    ++rev_;
    return true;
  }

  rt_amp::dsp::ModularChainSnapshot& active_chain_mut() {
    return (snap_.dual_enabled && snap_.active_edit_chain == 1u) ? snap_.chain_b : snap_.chain;
  }

  std::array<std::string, rt_amp::dsp::kMaxChainItems>& active_paths_mut() {
    return (snap_.dual_enabled && snap_.active_edit_chain == 1u) ? snap_.slot_b_custom_paths
                                                                 : snap_.slot_custom_paths;
  }

  rt_amp::dsp::ModularChainSnapshot* chain_for_uid_mut(int32_t uid, int* out_idx = nullptr) {
    int idx = snap_.chain.find_index_by_uid(uid);
    if (idx >= 0) {
      if (out_idx) *out_idx = idx;
      return &snap_.chain;
    }
    if (snap_.dual_enabled) {
      idx = snap_.chain_b.find_index_by_uid(uid);
      if (idx >= 0) {
        if (out_idx) *out_idx = idx;
        return &snap_.chain_b;
      }
    }
    if (out_idx) *out_idx = -1;
    return nullptr;
  }

  int32_t add_chain_module(rt_amp::dsp::ModuleType type, int insert_index) override {
    if (rt_amp::dsp::is_core_module(type)) return -1;
    auto& ch = active_chain_mut();
    if (ch.fx_count() >= rt_amp::dsp::kMaxFxSlots ||
        ch.count >= rt_amp::dsp::kMaxChainItems) {
      return -1;
    }
    const int amp_idx = ch.find_first_index(rt_amp::dsp::ModuleType::kAmp);
    const int cab_idx = ch.find_first_index(rt_amp::dsp::ModuleType::kCab);
    const bool core_joined = ch.is_core_pair_joined();
    const bool split_core = (insert_index == rt_amp::ui::kSplitCoreGap && amp_idx >= 0);
    int idx = static_cast<int>(ch.count);
    if (split_core) {
      idx = amp_idx + 1;
    } else if (insert_index < 0) {
      if (rt_amp::dsp::module_desc(type).default_pre && amp_idx >= 0) {
        idx = amp_idx;
      } else if (type == rt_amp::dsp::ModuleType::kSwell && cab_idx >= 0) {
        idx = cab_idx + 1;
      } else {
        idx = static_cast<int>(ch.count);
      }
    } else if (!core_joined) {
      idx = std::clamp(insert_index, 0, static_cast<int>(ch.count));
    } else if (insert_index == 0) {
      idx = 0;
    } else {
      int g = 0;
      idx = static_cast<int>(ch.count);
      for (uint8_t i = 0; i < ch.count; ++i) {
        if (g == insert_index) {
          idx = static_cast<int>(i);
          break;
        }
        if (ch.slots[i].type == rt_amp::dsp::ModuleType::kAmp &&
            i + 1 < ch.count &&
            ch.slots[i + 1].type == rt_amp::dsp::ModuleType::kCab) {
          ++i;
        }
        ++g;
      }
    }
    idx = std::clamp(idx, 0, static_cast<int>(ch.count));
    if (!split_core && core_joined && amp_idx >= 0 && cab_idx == amp_idx + 1 && idx == cab_idx) {
      idx = cab_idx + 1;
    }
    if (ch.next_uid < (&ch == &snap_.chain_b ? 10001 : 1)) {
      ch.next_uid = (&ch == &snap_.chain_b) ? 10001 : 1;
    }
    const int32_t uid = ch.next_uid++;
    const uint8_t inst = ch.allocate_inst_idx(type);
    const auto slot = rt_amp::dsp::make_default_slot(type, uid, inst, true);
    for (int i = static_cast<int>(ch.count); i > idx; --i) {
      ch.slots[static_cast<size_t>(i)] = ch.slots[static_cast<size_t>(i - 1)];
    }
    ch.slots[static_cast<size_t>(idx)] = slot;
    ++ch.count;
    ch.ensure_valid_core_pair();
    if (&ch == &snap_.chain) sync_params_from_first_slot(slot);
    snap_.preset_dirty = true;
    return uid;
  }

  bool remove_chain_module(int32_t uid) override {
    int idx = -1;
    auto* ch = chain_for_uid_mut(uid, &idx);
    if (!ch || idx < 0 || rt_amp::dsp::is_core_module(ch->slots[static_cast<size_t>(idx)].type)) {
      return false;
    }
    for (int i = idx; i + 1 < static_cast<int>(ch->count); ++i) {
      ch->slots[static_cast<size_t>(i)] = ch->slots[static_cast<size_t>(i + 1)];
    }
    --ch->count;
    ch->ensure_valid_core_pair();
    snap_.preset_dirty = true;
    return true;
  }

  void set_rail_height_offset(float offset_px) override {
    snap_.rail_height_offset = std::clamp(std::round(offset_px), -24.0f, 28.0f);
  }
  void set_sidebar_width(float width_px) override {
    snap_.sidebar_width_px = std::clamp(std::round(width_px), rt_amp::ui::kSidebarMinW,
                                        rt_amp::ui::kT3kSidebarMaxW);
  }
  void set_t3k_sidebar_width(float width_px) override {
    snap_.t3k_sidebar_width_px = std::clamp(std::round(width_px), rt_amp::ui::kSidebarMinW,
                                            rt_amp::ui::kT3kSidebarMaxW);
  }
  void set_looper_open(bool open) override { snap_.looper_open = open; }
  void set_looper_height(float height_px) override {
    snap_.looper_height_px =
        std::clamp(std::round(height_px), rt_amp::ui::kLooperMinH, rt_amp::ui::kLooperMaxH);
  }
  void looper_toggle_record() override {
    if (snap_.looper.state == rt_amp::dsp::LooperState::Recording) {
      snap_.looper.state = rt_amp::dsp::LooperState::Playing;
      const int al = std::clamp(snap_.looper.active_layer, 0, rt_amp::dsp::LooperSnapshot::kMaxLayers - 1);
      snap_.looper.layers[static_cast<size_t>(al)].has_audio = true;
      snap_.looper.can_undo = true;
      if (snap_.looper.timeline_samples == 0u) {
        snap_.looper.timeline_samples = 384000u;
      }
    } else {
      snap_.looper.state = rt_amp::dsp::LooperState::Recording;
    }
  }
  void looper_toggle_play() override {
    snap_.looper.state = (snap_.looper.state == rt_amp::dsp::LooperState::Idle)
                             ? rt_amp::dsp::LooperState::Playing
                             : rt_amp::dsp::LooperState::Idle;
  }
  void looper_stop() override {
    snap_.looper.state = rt_amp::dsp::LooperState::Idle;
    snap_.looper.playhead_samples = snap_.looper.has_time_selection ? snap_.looper.sel_start_samples : 0u;
  }
  void looper_seek(uint64_t sample_pos) override { snap_.looper.playhead_samples = sample_pos; }
  void looper_set_loop(bool enabled) override { snap_.looper.loop_enabled = enabled; }
  void looper_set_count_in_bars(int bars) override { snap_.looper.count_in_bars = std::clamp(bars, 0, 2); }
  void looper_set_auto_layer(bool enabled) override { snap_.looper.auto_layer = enabled; }
  void looper_set_time_selection(uint64_t s0, uint64_t s1) override {
    if (s1 > s0) {
      snap_.looper.has_time_selection = true;
      snap_.looper.sel_start_samples = s0;
      snap_.looper.sel_end_samples = s1;
    }
  }
  void looper_clear_time_selection() override {
    snap_.looper.has_time_selection = false;
    snap_.looper.sel_start_samples = 0u;
    snap_.looper.sel_end_samples = 0u;
  }
  void looper_add_layer() override {
    for (int i = 0; i < rt_amp::dsp::LooperSnapshot::kMaxLayers; ++i) {
      auto& lay = snap_.looper.layers[static_cast<size_t>(i)];
      if (!lay.exists) {
        lay.exists = true;
        lay.volume = 1.0f;
        snap_.looper.active_layer = i;
        ++snap_.looper.layer_count;
        return;
      }
    }
  }
  void looper_select_layer(int li) override {
    if (li >= 0 && li < rt_amp::dsp::LooperSnapshot::kMaxLayers &&
        snap_.looper.layers[static_cast<size_t>(li)].exists) {
      snap_.looper.active_layer = li;
    }
  }
  void looper_delete_layer(int li) override {
    if (li >= 0 && li < rt_amp::dsp::LooperSnapshot::kMaxLayers && snap_.looper.layer_count > 1) {
      snap_.looper.layers[static_cast<size_t>(li)] = {};
      --snap_.looper.layer_count;
      if (snap_.looper.active_layer == li) {
        for (int j = 0; j < rt_amp::dsp::LooperSnapshot::kMaxLayers; ++j) {
          if (snap_.looper.layers[static_cast<size_t>(j)].exists) {
            snap_.looper.active_layer = j;
            break;
          }
        }
      }
    }
  }
  void looper_set_layer_muted(int li, bool m) override {
    if (li >= 0 && li < rt_amp::dsp::LooperSnapshot::kMaxLayers) {
      snap_.looper.layers[static_cast<size_t>(li)].muted = m;
    }
  }
  void looper_set_layer_solo(int li, bool s) override {
    if (li >= 0 && li < rt_amp::dsp::LooperSnapshot::kMaxLayers) {
      snap_.looper.layers[static_cast<size_t>(li)].solo = s;
    }
  }
  void looper_set_layer_volume(int li, float v) override {
    if (li >= 0 && li < rt_amp::dsp::LooperSnapshot::kMaxLayers) {
      snap_.looper.layers[static_cast<size_t>(li)].volume = std::clamp(v, 0.0f, 1.25f);
    }
  }
  void looper_undo_layer() override {
    if (snap_.looper.can_undo) {
      for (int i = rt_amp::dsp::LooperSnapshot::kMaxLayers - 1; i >= 0; --i) {
        auto& lay = snap_.looper.layers[static_cast<size_t>(i)];
        if (lay.exists && lay.has_audio) {
          lay.has_audio = false;
          lay.peaks.fill(0.0f);
          snap_.looper.can_undo = false;
          return;
        }
      }
      snap_.looper.can_undo = false;
    }
  }
  void looper_clear_all() override {
    for (int i = 0; i < rt_amp::dsp::LooperSnapshot::kMaxLayers; ++i) {
      snap_.looper.layers[static_cast<size_t>(i)] = {};
    }
    snap_.looper.layers[0].exists = true;
    snap_.looper.layer_count = 1;
    snap_.looper.active_layer = 0;
    snap_.looper.timeline_samples = 0u;
    snap_.looper.playhead_samples = 0u;
    snap_.looper.has_time_selection = false;
    snap_.looper.can_undo = false;
    snap_.looper.state = rt_amp::dsp::LooperState::Idle;
  }
  bool looper_export_wav(bool stems, std::string& out_message) override {
    out_message = stems ? "Exported 4 stems to WAV" : "Exported mix to WAV";
    return true;
  }

  int32_t duplicate_chain_module(int32_t uid) override {
    int idx = -1;
    auto* ch = chain_for_uid_mut(uid, &idx);
    if (!ch || idx < 0) return -1;
    const bool is_b = (ch == &snap_.chain_b);
    auto copy = ch->slots[static_cast<size_t>(idx)];
    if (rt_amp::dsp::is_core_module(copy.type) ||
        ch->fx_count() >= rt_amp::dsp::kMaxFxSlots ||
        ch->count >= rt_amp::dsp::kMaxChainItems) {
      return -1;
    }
    if (is_b) {
      ch->next_uid = std::max<int32_t>(10001, ch->next_uid);
    }
    copy.uid = ch->next_uid++;
    copy.inst_idx = ch->allocate_inst_idx(copy.type);
    const int insert_at = idx + 1;
    auto& paths = is_b ? snap_.slot_b_custom_paths : snap_.slot_custom_paths;
    for (int i = static_cast<int>(ch->count); i > insert_at; --i) {
      ch->slots[static_cast<size_t>(i)] = ch->slots[static_cast<size_t>(i - 1)];
      paths[static_cast<size_t>(i)] = paths[static_cast<size_t>(i - 1)];
    }
    ch->slots[static_cast<size_t>(insert_at)] = copy;
    paths[static_cast<size_t>(insert_at)] = paths[static_cast<size_t>(idx)];
    ++ch->count;
    ch->ensure_valid_core_pair();
    snap_.preset_dirty = true;
    return copy.uid;
  }

  bool move_chain_item(int32_t uid, int target_rail_index) override {
    int src_idx = -1;
    auto* ch = chain_for_uid_mut(uid, &src_idx);
    if (!ch || src_idx < 0) return false;
    const bool is_b = (ch == &snap_.chain_b);
    const bool core_joined = ch->is_core_pair_joined();
    const auto moving_type = ch->slots[static_cast<size_t>(src_idx)].type;
    if (target_rail_index == rt_amp::ui::kSplitCoreGap) {
      if (rt_amp::dsp::is_core_module(moving_type)) return false;
      const auto moved_copy = ch->slots[static_cast<size_t>(src_idx)];
      for (int i = src_idx; i + 1 < static_cast<int>(ch->count); ++i) {
        ch->slots[static_cast<size_t>(i)] = ch->slots[static_cast<size_t>(i + 1)];
      }
      --ch->count;
      const int new_amp = ch->find_first_index(rt_amp::dsp::ModuleType::kAmp);
      if (new_amp < 0) { ch->ensure_valid_core_pair(); return false; }
      const int ins_idx = std::clamp(new_amp + 1, 0, static_cast<int>(ch->count));
      for (int i = static_cast<int>(ch->count); i > ins_idx; --i) {
        ch->slots[static_cast<size_t>(i)] = ch->slots[static_cast<size_t>(i - 1)];
      }
      ch->slots[static_cast<size_t>(ins_idx)] = moved_copy;
      ++ch->count;
      ch->ensure_valid_core_pair();
      snap_.preset_dirty = true;
      return true;
    }

    const uint8_t target_bus =
        (!is_b && snap_.dual_enabled && !rt_amp::dsp::is_core_module(moving_type))
            ? ch->slots[static_cast<size_t>(src_idx)].shared_bus
            : 0u;
    const bool filter_local = (!is_b && snap_.dual_enabled && target_bus == 0u);
    std::vector<rt_amp::dsp::ChainSlotState> pre_shared;
    std::vector<rt_amp::dsp::ChainSlotState> items;
    std::vector<rt_amp::dsp::ChainSlotState> post_shared;
    rt_amp::dsp::ChainSlotState core_amp{}, core_cab{};
    int src_pre = -1;
    int cur_rail = -1;
    int src_post = -1;
    int rail_n = 0;
    for (uint8_t i = 0; i < ch->count; ++i) {
      const auto& s = ch->slots[i];
      if (!is_b && snap_.dual_enabled && !rt_amp::dsp::is_core_module(s.type) && s.shared_bus != 0u) {
        if (s.shared_bus == 1u) {
          if (static_cast<int>(i) == src_idx) src_pre = static_cast<int>(pre_shared.size());
          pre_shared.push_back(s);
        } else {
          if (static_cast<int>(i) == src_idx) src_post = static_cast<int>(post_shared.size());
          post_shared.push_back(s);
        }
        continue;
      }
      if (core_joined && s.type == rt_amp::dsp::ModuleType::kAmp &&
          i + 1 < ch->count && ch->slots[i + 1].type == rt_amp::dsp::ModuleType::kCab) {
        core_amp = s;
        core_cab = ch->slots[i + 1u];
        if (s.uid == uid || core_cab.uid == uid) cur_rail = rail_n;
        items.push_back(s);
        ++rail_n;
        ++i;
      } else {
        if (s.uid == uid) cur_rail = rail_n;
        items.push_back(s);
        ++rail_n;
      }
    }
    if (target_bus == 1u) {
      if (src_pre < 0) return false;
      const auto moved = pre_shared[static_cast<size_t>(src_pre)];
      pre_shared.erase(pre_shared.begin() + src_pre);
      int ins = target_rail_index;
      if (ins > src_pre) --ins;
      ins = std::clamp(ins, 0, static_cast<int>(pre_shared.size()));
      if (ins == src_pre) return true;
      pre_shared.insert(pre_shared.begin() + ins, moved);
    } else if (target_bus == 2u) {
      if (src_post < 0) return false;
      const auto moved = post_shared[static_cast<size_t>(src_post)];
      post_shared.erase(post_shared.begin() + src_post);
      int ins = target_rail_index;
      if (ins > src_post) --ins;
      ins = std::clamp(ins, 0, static_cast<int>(post_shared.size()));
      if (ins == src_post) return true;
      post_shared.insert(post_shared.begin() + ins, moved);
    } else {
      if (cur_rail < 0 || items.empty()) return false;
      const auto moved = items[static_cast<size_t>(cur_rail)];
      items.erase(items.begin() + cur_rail);
      int ins = target_rail_index;
      if (ins > cur_rail) --ins;
      ins = std::clamp(ins, 0, static_cast<int>(items.size()));
      if (!core_joined) {
        int amp_after = -1, cab_after = -1;
        for (int i = 0; i < static_cast<int>(items.size()); ++i) {
          if (items[static_cast<size_t>(i)].type == rt_amp::dsp::ModuleType::kAmp) amp_after = i;
          else if (items[static_cast<size_t>(i)].type == rt_amp::dsp::ModuleType::kCab) cab_after = i;
        }
        if (moving_type == rt_amp::dsp::ModuleType::kAmp && cab_after >= 0) ins = std::min(ins, cab_after);
        else if (moving_type == rt_amp::dsp::ModuleType::kCab && amp_after >= 0) ins = std::max(ins, amp_after + 1);
      }
      if (ins == cur_rail) return true;
      items.insert(items.begin() + ins, moved);
    }
    (void)filter_local;
    uint8_t n = 0;
    for (const auto& s : pre_shared) {
      ch->slots[n++] = s;
    }
    for (const auto& s : items) {
      if (core_joined && s.type == rt_amp::dsp::ModuleType::kAmp) {
        ch->slots[n++] = core_amp;
        ch->slots[n++] = core_cab;
      } else {
        ch->slots[n++] = s;
      }
    }
    for (const auto& s : post_shared) {
      ch->slots[n++] = s;
    }
    ch->count = n;
    ch->ensure_valid_core_pair();
    if (!is_b && snap_.dual_enabled) ch->normalize_shared_bus_order();
    snap_.preset_dirty = true;
    return true;
  }

  void set_slot_enabled(int32_t uid, bool enabled) override {
    int idx = -1;
    auto* ch = chain_for_uid_mut(uid, &idx);
    if (!ch || idx < 0) return;
    ch->slots[static_cast<size_t>(idx)].enabled = enabled;
    if (ch == &snap_.chain) sync_params_from_first_slot(ch->slots[static_cast<size_t>(idx)]);
    snap_.preset_dirty = true;
  }

  void set_slot_color(int32_t uid, uint8_t color_idx) override {
    int idx = -1;
    auto* ch = chain_for_uid_mut(uid, &idx);
    if (!ch || idx < 0) return;
    ch->slots[static_cast<size_t>(idx)].color_idx =
        static_cast<uint8_t>(std::min<uint8_t>(color_idx, 6u));
    snap_.preset_dirty = true;
  }

  void set_slot_param(int32_t uid, size_t param_idx, double value) override {
    int idx = -1;
    auto* ch = chain_for_uid_mut(uid, &idx);
    if (!ch || idx < 0 || param_idx >= rt_amp::dsp::kMaxSlotParams) return;
    auto& s = ch->slots[static_cast<size_t>(idx)];
    s.params[param_idx] = value;
    if (ch == &snap_.chain) sync_params_from_first_slot(s);
    snap_.preset_dirty = true;
  }

  void set_slot_mode(int32_t uid, int32_t mode) override {
    const int idx = snap_.chain.find_index_by_uid(uid);
    if (idx < 0) return;
    auto& s = snap_.chain.slots[static_cast<size_t>(idx)];
    s.mode = mode;
    if (s.type == rt_amp::dsp::ModuleType::kDrive && s.seg == 1) s.asset_idx = mode;
    if (s.type == rt_amp::dsp::ModuleType::kPhaser) {
      static constexpr int32_t kPhSeg[5] = {0, 0, 1, 2, 3};
      const size_t pi = static_cast<size_t>(std::clamp(mode, 0, 4));
      s.seg = kPhSeg[pi];
      s.toggles[0] = false;
    } else if (s.type == rt_amp::dsp::ModuleType::kChorus) {
      if (mode == 3) s.params[rt_amp::dsp::slot_param::kChorusMix] = 100.0;
    }
    sync_params_from_first_slot(s);
    snap_.preset_dirty = true;
  }

  void set_slot_seg(int32_t uid, int32_t seg) override {
    const int idx = snap_.chain.find_index_by_uid(uid);
    if (idx < 0) return;
    auto& s = snap_.chain.slots[static_cast<size_t>(idx)];
    s.seg = seg;
    if (s.type == rt_amp::dsp::ModuleType::kComp) {
      s.params[rt_amp::dsp::slot_param::kCompModel] = (seg == 1) ? 2.0 : 1.0;
    } else if (s.type == rt_amp::dsp::ModuleType::kDrive) {
      if (seg == 1) {
        s.mode = 0;
        s.asset_idx = 0;
        s.params[rt_amp::dsp::slot_param::kDriveAmount] = 12.5;
        s.params[rt_amp::dsp::slot_param::kDriveTone] = 50.0;
        s.params[rt_amp::dsp::slot_param::kDriveLevelDb] = 0.0;
      } else {
        s.mode = 0;
        s.asset_idx = -1;
      }
    }
    sync_params_from_first_slot(s);
    snap_.preset_dirty = true;
  }

  void set_slot_toggle(int32_t uid, size_t toggle_idx, bool value) override {
    const int idx = snap_.chain.find_index_by_uid(uid);
    if (idx < 0 || toggle_idx >= rt_amp::dsp::kMaxSlotToggles) return;
    auto& s = snap_.chain.slots[static_cast<size_t>(idx)];
    s.toggles[toggle_idx] = value;
    sync_params_from_first_slot(s);
    snap_.preset_dirty = true;
  }

  void reset_slot_defaults(int32_t uid) override {
    const int idx = snap_.chain.find_index_by_uid(uid);
    if (idx < 0) return;
    auto& s = snap_.chain.slots[static_cast<size_t>(idx)];
    const auto def = rt_amp::dsp::make_default_slot(s.type, s.uid, s.inst_idx, s.enabled);
    s.params = def.params;
    s.mode = def.mode;
    s.seg = def.seg;
    s.toggles = def.toggles;
    sync_params_from_first_slot(s);
    snap_.preset_dirty = true;
  }

  void select_drive_preset_for_slot(int32_t uid, size_t preset_idx) override {
    const int idx = snap_.chain.find_index_by_uid(uid);
    if (idx < 0 || preset_idx >= rt_amp::assets::kDrivePresets.size()) return;
    const auto& d = rt_amp::assets::kDrivePresets[preset_idx];
    auto& s = snap_.chain.slots[static_cast<size_t>(idx)];
    s.seg = (d.mode >= 5) ? 1 : 0;
    s.mode = d.mode;
    s.asset_idx = (d.mode >= 5) ? (d.mode - 5) : -1;
    if (d.mode < 5) {
      s.params[rt_amp::dsp::slot_param::kDriveAmount] = d.drive_pct;
      s.params[rt_amp::dsp::slot_param::kDriveTone] = d.tone_pct;
      s.params[rt_amp::dsp::slot_param::kDriveAttack] = static_cast<double>(d.attack);
      s.params[rt_amp::dsp::slot_param::kDriveLevelDb] = d.level_db;
      s.params[rt_amp::dsp::slot_param::kDriveBrightDb] = d.bright_db;
    }
    sync_params_from_first_slot(s);
    snap_.preset_dirty = true;
  }

  bool duplicate_preset(const std::string& preset_id, std::string& out_error) override {
    std::string new_id;
    if (!pm_.duplicate_preset(preset_id, serialize_current_state(), new_id, out_error)) {
      return false;
    }
    ++rev_;
    select_preset_by_id(new_id);
    return true;
  }

  bool delete_user_preset(const std::string& preset_id, std::string& out_error) override {
    if (!pm_.delete_user_preset(preset_id, out_error)) return false;
    ++rev_;
    if (preset_id == snap_.active_preset_id) {
      const auto entries = pm_.entries();
      if (!entries.empty()) {
        select_preset_by_id(entries.front().id);
      }
    }
    return true;
  }

  bool create_preset_folder(const std::string& folder_name) override {
    const bool ok = pm_.create_folder(folder_name);
    if (ok) ++rev_;
    return ok;
  }

  bool toggle_asset_favorite(const std::string& key) override {
    if (key.empty()) return false;
    auto it = std::find(snap_.asset_favorites.begin(), snap_.asset_favorites.end(), key);
    if (it != snap_.asset_favorites.end()) {
      snap_.asset_favorites.erase(it);
      return false;
    }
    snap_.asset_favorites.push_back(key);
    return true;
  }
  void set_ui_zoom(float zoom) override {
    if (zoom < 0.92f) snap_.ui_zoom = 0.85f;
    else if (zoom > 1.12f) snap_.ui_zoom = 1.25f;
    else snap_.ui_zoom = 1.0f;
  }

  std::vector<std::string> preset_folders() const override { return pm_.folders(); }
  std::vector<std::string> preset_user_folders() const override { return pm_.user_folders(); }
  std::vector<rt_amp::assets::PresetEntry> preset_entries() const override { return pm_.entries(); }
  std::string presets_root_dir() const override { return pm_.root_dir().string(); }

  bool load_custom_file(rt_amp::ui::CustomSlot slot, const std::string& path) override {
    const std::string base = fs::path(path).filename().string();
    switch (slot) {
      case rt_amp::ui::CustomSlot::kCompNam: snap_.custom_comp_nam_name = base; break;
      case rt_amp::ui::CustomSlot::kDriveNam: snap_.custom_drive_nam_name = base; break;
      case rt_amp::ui::CustomSlot::kAmpNam: snap_.custom_amp_nam_name = base; break;
      case rt_amp::ui::CustomSlot::kCabAIr: snap_.custom_cab_a_ir_name = base; break;
      case rt_amp::ui::CustomSlot::kCabBIr: snap_.custom_cab_b_ir_name = base; break;
      case rt_amp::ui::CustomSlot::kReverbIr: snap_.custom_reverb_ir_name = base; break;
    }
    return true;
  }

  void clear_custom_file(rt_amp::ui::CustomSlot slot) override {
    switch (slot) {
      case rt_amp::ui::CustomSlot::kCompNam: snap_.custom_comp_nam_name.clear(); break;
      case rt_amp::ui::CustomSlot::kDriveNam: snap_.custom_drive_nam_name.clear(); break;
      case rt_amp::ui::CustomSlot::kAmpNam: snap_.custom_amp_nam_name.clear(); break;
      case rt_amp::ui::CustomSlot::kCabAIr: snap_.custom_cab_a_ir_name.clear(); break;
      case rt_amp::ui::CustomSlot::kCabBIr: snap_.custom_cab_b_ir_name.clear(); break;
      case rt_amp::ui::CustomSlot::kReverbIr: snap_.custom_reverb_ir_name.clear(); break;
    }
  }

  void load_new_blank_rig() override {
    snap_.active_preset_id = "blank";
    snap_.active_preset_name = "New Blank";
    snap_.active_preset_folder = "All";
    snap_.active_preset_tag = "blank";
    snap_.active_preset_is_factory = false;
    snap_.preset_dirty = false;
    snap_.all_fx_temp_bypass = false;
    snap_.custom_amp_nam_name.clear();
    snap_.custom_cab_a_ir_name.clear();
    snap_.custom_cab_b_ir_name.clear();
    snap_.slot_custom_paths.fill({});
    set_param_direct(rt_amp::kParamBypass, 0.0);
    set_param_direct(rt_amp::kParamGateEnable, 1.0);
    set_param_direct(rt_amp::kParamGateThresholdDb, -56.0);
    set_param_direct(rt_amp::kParamGateResponse, 1.0);
    const int amp_i = std::max(0, rt_amp::assets::find_factory_amp_by_id("clean_01"));
    const int cab_i =
        std::max(0, rt_amp::assets::find_factory_ir_by_id("ir_39_rt_mixready_clean_open_studio"));
    set_param_direct(rt_amp::kParamAmpModel, static_cast<double>(amp_i));
    set_param_direct(rt_amp::kParamCabAIr, static_cast<double>(cab_i));
    set_param_direct(rt_amp::kParamCabBIr, static_cast<double>(cab_i));

    rt_amp::dsp::ModularChainSnapshot blank{};
    auto amp = rt_amp::dsp::make_default_slot(rt_amp::dsp::ModuleType::kAmp, 1, 0, true);
    amp.asset_idx = amp_i;
    auto cab = rt_amp::dsp::make_default_slot(rt_amp::dsp::ModuleType::kCab, 2, 0, true);
    cab.asset_idx = cab_i;
    cab.asset_idx_b = cab_i;
    cab.toggles[2] = false;
    blank.slots[0] = amp;
    blank.slots[1] = cab;
    blank.count = 2;
    blank.next_uid = 3;
    snap_.chain = blank;
    ++rev_;
  }

  std::vector<rt_amp::assets::UserAssetEntry> user_nams() const override { return user_nams_; }
  std::vector<rt_amp::assets::UserAssetEntry> user_irs() const override { return user_irs_; }

  bool set_slot_custom_nam(int32_t uid, const std::string& path) override {
    const int idx = snap_.chain.find_index_by_uid(uid);
    if (idx < 0) return false;
    snap_.slot_custom_paths[static_cast<size_t>(idx)] = path;
    auto& s = snap_.chain.slots[static_cast<size_t>(idx)];
    if (s.type == rt_amp::dsp::ModuleType::kFuzz) { s.seg = 1; s.mode = 7; }
    else if (s.type == rt_amp::dsp::ModuleType::kDrive) { s.seg = 1; }
    s.enabled = true;
    snap_.preset_dirty = true;
    return true;
  }

  void clear_slot_custom_nam(int32_t uid) override {
    const int idx = snap_.chain.find_index_by_uid(uid);
    if (idx >= 0) snap_.slot_custom_paths[static_cast<size_t>(idx)].clear();
  }

  void set_slot_fuzz_factory_nam(int32_t uid, size_t fuzz_idx) override {
    const int idx = snap_.chain.find_index_by_uid(uid);
    if (idx < 0) return;
    clear_slot_custom_nam(uid);
    auto& s = snap_.chain.slots[static_cast<size_t>(idx)];
    s.seg = 1;
    s.mode = 4 + static_cast<int32_t>(std::min<size_t>(fuzz_idx, 2u));
    s.asset_idx = static_cast<int32_t>(fuzz_idx);
    s.enabled = true;
    snap_.preset_dirty = true;
  }

  void set_slot_cab_b_enabled(bool enabled) override {
    const int idx = snap_.chain.find_first_index(rt_amp::dsp::ModuleType::kCab);
    if (idx >= 0) {
      snap_.chain.slots[static_cast<size_t>(idx)].toggles[2] = enabled;
      snap_.preset_dirty = true;
    }
  }

  bool replace_chain_module(int32_t uid, rt_amp::dsp::ModuleType new_type) override {
    if (!rt_amp::dsp::is_fx_module(new_type)) return false;
    const int idx = snap_.chain.find_index_by_uid(uid);
    if (idx < 0) return false;
    auto& old = snap_.chain.slots[static_cast<size_t>(idx)];
    if (rt_amp::dsp::is_core_module(old.type)) return false;
    snap_.slot_custom_paths[static_cast<size_t>(idx)].clear();
    old = rt_amp::dsp::make_default_slot(new_type, uid, snap_.chain.allocate_inst_idx(new_type), true);
    snap_.preset_dirty = true;
    return true;
  }

  void restore_chain_snapshot(
      const rt_amp::dsp::ModularChainSnapshot& snap,
      const std::array<std::string, rt_amp::dsp::kMaxChainItems>& custom_paths) override {
    bool is_b = (snap.next_uid >= 10001);
    for (uint8_t i = 0; i < snap.count && !is_b; ++i) {
      if (snap.slots[i].uid >= 10001) is_b = true;
    }
    if (is_b) {
      snap_.chain_b = snap;
      snap_.chain_b.ensure_valid_core_pair();
      snap_.slot_b_custom_paths = custom_paths;
    } else {
      snap_.chain = snap;
      snap_.chain.ensure_valid_core_pair();
      snap_.slot_custom_paths = custom_paths;
    }
    snap_.preset_dirty = true;
  }

  void set_all_fx_temp_bypass(bool bypass) override {
    snap_.all_fx_temp_bypass = bypass;
  }

  void select_ab_slot(int slot) override {
    select_scene((slot == 1) ? 1 : 0);
  }
  void copy_ab_active_to_inactive() override {
    copy_scene(snap_.active_scene, (snap_.active_scene == 0) ? 1 : 0);
  }
  void select_scene(int scene_idx) override {
    const int tgt = std::clamp(scene_idx, 0, rt_amp::ui::kNumScenes - 1);
    snap_.active_scene = tgt;
    snap_.active_ab_slot = (tgt == 1) ? 1 : 0;
    snap_.scene_populated[static_cast<size_t>(tgt)] = true;
  }
  void copy_scene(int /*src_idx*/, int dst_idx) override {
    if (dst_idx >= 0 && dst_idx < rt_amp::ui::kNumScenes) {
      snap_.scene_populated[static_cast<size_t>(dst_idx)] = true;
    }
  }
  void swap_scenes(int idx_a, int idx_b) override {
    if (idx_a >= 0 && idx_a < rt_amp::ui::kNumScenes && idx_b >= 0 &&
        idx_b < rt_amp::ui::kNumScenes) {
      std::swap(snap_.scene_names[static_cast<size_t>(idx_a)],
                snap_.scene_names[static_cast<size_t>(idx_b)]);
      const bool pa = snap_.scene_populated[static_cast<size_t>(idx_a)];
      snap_.scene_populated[static_cast<size_t>(idx_a)] =
          snap_.scene_populated[static_cast<size_t>(idx_b)];
      snap_.scene_populated[static_cast<size_t>(idx_b)] = pa;
    }
  }
  void rename_scene(int scene_idx, const std::string& name) override {
    if (scene_idx >= 0 && scene_idx < rt_amp::ui::kNumScenes) {
      snap_.scene_names[static_cast<size_t>(scene_idx)] =
          name.empty() ? ("Scene " + std::to_string(scene_idx + 1)) : name;
    }
  }
  void reset_scene(int scene_idx) override {
    if (scene_idx >= 0 && scene_idx < rt_amp::ui::kNumScenes) {
      snap_.scene_names[static_cast<size_t>(scene_idx)] = "Scene " + std::to_string(scene_idx + 1);
      if (scene_idx != snap_.active_scene) {
        snap_.scene_populated[static_cast<size_t>(scene_idx)] = false;
      }
    }
  }
  void start_input_calibrate() override {
    snap_.input_cal_state = 1;
    snap_.input_cal_progress = 0.0f;
    snap_.input_cal_remaining_sec = 5.0f;
  }
  void cancel_input_calibrate() override {
    snap_.input_cal_state = 0;
    snap_.input_cal_progress = 0.0f;
    snap_.input_cal_remaining_sec = 0.0f;
  }
  void clear_input_calibrate_status() override {
    if (snap_.input_cal_state == 3 || snap_.input_cal_state == 4) snap_.input_cal_state = 0;
  }
  void reset_input_gain_unity() override {
    ++reset_input_unity_calls;
    set_param_direct(rt_amp::kParamInputGainDb, 0.0);
    snap_.input_cal_state = 0;
    snap_.input_cal_progress = 0.0f;
  }
  void reset_input_coach() override {
    ++reset_input_coach_calls;
    snap_.input_coach_state = 0u;
  }
  void set_eq_listening_notch(int32_t /*uid*/, int notch_idx) override {
    snap_.eq_listening_notch = (notch_idx >= 0 && notch_idx <= 2) ? notch_idx : -1;
  }
  void set_eq_analyzer_active(int32_t uid, bool active) override {
    eq_analyzer_uid = uid;
    eq_analyzer_active = active;
    snap_.eq_fizz_spectrum_active = active;
  }

  void clear_midi_note(int midi_note) override {
    last_cleared_midi_note = midi_note;
    snap_.midi_mappings.erase(
        std::remove_if(snap_.midi_mappings.begin(), snap_.midi_mappings.end(),
                       [&](const rt_amp::midi::MidiMapping& m) {
                         return m.msg_kind == rt_amp::midi::MidiMsgKind::kNote &&
                                m.number == midi_note;
                       }),
        snap_.midi_mappings.end());
  }

  void set_full_rig_drop_mode(uint8_t mode) override { snap_.full_rig_drop_mode = mode; }

  std::vector<std::string> import_user_files_batch(const std::vector<std::string>& paths,
                                                   int& out_nams, int& out_irs) override {
    out_nams = 0;
    out_irs = 0;
    std::vector<std::string> stored;
    for (const auto& p : paths) {
      std::string ext = fs::path(p).extension().string();
      for (char& ch : ext) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
      const std::string stem = fs::path(p).stem().string();
      if (ext == ".wav") {
        user_irs_.push_back({stem, p, "IRs", false, false});
        ++out_irs;
        stored.push_back(p);
      } else if (ext == ".nam" || ext == ".json") {
        user_nams_.push_back({stem, p, "NAMs", false, rt_amp::assets::detect_nam_includes_cab(p)});
        ++out_nams;
        stored.push_back(p);
      }
    }
    return stored;
  }

  int create_presets_from_nams(const std::vector<std::string>& paths,
                               const std::string& target_folder,
                               std::string& out_first_preset_id,
                               std::string& /*out_error*/) override {
    last_presets_drop_folder = target_folder;
    int nn = 0, ni = 0;
    const auto imported = import_user_files_batch(paths, nn, ni);
    last_presets_drop_count = nn;
    out_first_preset_id = imported.empty() ? std::string() : std::string("user:batch_1");
    return nn;
  }

  bool rename_user_asset(const std::string& old_path, const std::string& new_stem,
                         std::string& out_new_path, std::string& /*out_error*/) override {
    const fs::path op(old_path);
    out_new_path = (op.parent_path() / (new_stem + op.extension().string())).string();
    for (auto& u : user_nams_) {
      if (u.full_path == old_path) {
        u.full_path = out_new_path;
        u.display_name = new_stem;
        return true;
      }
    }
    for (auto& u : user_irs_) {
      if (u.full_path == old_path) {
        u.full_path = out_new_path;
        u.display_name = new_stem;
        return true;
      }
    }
    return false;
  }

  bool trash_user_asset(const std::string& path, std::string& /*out_error*/) override {
    const size_t before = user_nams_.size() + user_irs_.size();
    user_nams_.erase(std::remove_if(user_nams_.begin(), user_nams_.end(),
                                    [&](const auto& e) { return e.full_path == path; }),
                     user_nams_.end());
    user_irs_.erase(std::remove_if(user_irs_.begin(), user_irs_.end(),
                                   [&](const auto& e) { return e.full_path == path; }),
                    user_irs_.end());
    return (user_nams_.size() + user_irs_.size()) < before;
  }

  void request_open_assets_folder(bool is_ir) override {
    last_opened_assets_folder_ir = is_ir ? 1 : 0;
  }

  void request_reveal_file_in_finder(const std::string& path) override {
    last_revealed_asset_path = path;
  }

  bool rename_preset_folder(const std::string& old_name, const std::string& new_name,
                            std::string& out_clean_name, std::string& out_error) override {
    if (!pm_.rename_folder(old_name, new_name, out_clean_name, out_error)) {
      return false;
    }
    ++rev_;
    return true;
  }

  bool delete_preset_folder(const std::string& folder_name, std::string& out_error) override {
    if (!pm_.delete_folder(folder_name, out_error)) {
      return false;
    }
    ++rev_;
    return true;
  }

  void start_tone3000_select(uint8_t target_kind, int32_t /*slot_uid*/) override {
    ++t3k_start_calls;
    last_t3k_start_target = target_kind;
  }

  void dismiss_tone3000_status() override {
    ++t3k_dismiss_calls;
    snap_.tone3000_stage = 0u;
    snap_.tone3000_error.clear();
  }

  void open_tone3000_web(uint8_t target_kind) override {
    ++t3k_web_calls;
    last_t3k_web_target = target_kind;
  }

  void apply_pending_t3k_new_rig() override {
    ++t3k_apply_new_rig_calls;
    snap_.pending_t3k_new_rig_path.clear();
    snap_.pending_t3k_new_rig_name.clear();
    snap_.active_preset_id = "blank";
    snap_.preset_dirty = false;
  }

  void clear_pending_t3k_new_rig() override {
    ++t3k_clear_new_rig_calls;
    snap_.pending_t3k_new_rig_path.clear();
    snap_.pending_t3k_new_rig_name.clear();
  }

  void set_dual_enabled(bool enabled) override {
    snap_.dual_enabled = enabled;
    set_param_direct(rt_amp::kParamDualEnable, enabled ? 1.0 : 0.0);
    if (enabled && snap_.chain_b.count == 0) {
      copy_chain_a_to_b();
    }
    snap_.preset_dirty = true;
  }

  void set_dual_split_mode(int mode) override {
    snap_.dual_split_mode = static_cast<uint8_t>(std::clamp(mode, 0, 3));
    set_param_direct(rt_amp::kParamDualSplitMode, static_cast<double>(snap_.dual_split_mode));
    snap_.preset_dirty = true;
  }

  void set_active_edit_chain(int chain_idx) override {
    snap_.active_edit_chain = (chain_idx == 1) ? 1u : 0u;
  }

  void copy_chain_a_to_b() override {
    snap_.chain_b = rt_amp::dsp::ModularChainSnapshot{};
    int next_b_uid = 10001;
    uint8_t b_cnt = 0u;
    for (uint8_t i = 0; i < snap_.chain.count && i < rt_amp::dsp::kMaxChainItems; ++i) {
      const auto& s = snap_.chain.slots[i];
      if (!rt_amp::dsp::is_core_module(s.type) && s.shared_bus != 0u) continue;
      auto dst = s;
      dst.shared_bus = 0u;
      dst.uid = next_b_uid++;
      snap_.slot_b_custom_paths[b_cnt] = snap_.slot_custom_paths[i];
      snap_.chain_b.slots[b_cnt++] = dst;
    }
    snap_.chain_b.count = b_cnt;
    snap_.chain_b.next_uid = next_b_uid;
    snap_.custom_b_amp_nam_name = snap_.custom_amp_nam_name;
    snap_.custom_b_cab_a_ir_name = snap_.custom_cab_a_ir_name;
    snap_.custom_b_cab_b_ir_name = snap_.custom_cab_b_ir_name;
    snap_.amp_b_is_full_rig = snap_.amp_is_full_rig;
    snap_.preset_dirty = true;
  }

  void enable_dual_with_setup(bool mono_blend, bool duplicate_rig,
                              bool /*keep_fx_inside*/ = false,
                              int /*split_pre_count*/ = -1) override {
    snap_.dual_enabled = true;
    set_param_direct(rt_amp::kParamDualEnable, 1.0);
    if (duplicate_rig) {
      copy_chain_a_to_b();
    } else {
      snap_.chain_b = rt_amp::dsp::ModularChainSnapshot{};
      snap_.chain_b.count = 2u;
      auto& a = snap_.chain_b.slots[0];
      a.uid = 10001;
      a.type = rt_amp::dsp::ModuleType::kAmp;
      a.enabled = true;
      a.asset_idx = 0;
      auto& c = snap_.chain_b.slots[1];
      c.uid = 10002;
      c.type = rt_amp::dsp::ModuleType::kCab;
      c.enabled = true;
      c.asset_idx = 0;
      snap_.chain_b.next_uid = 10003;
      snap_.slot_b_custom_paths = {};
      snap_.custom_b_amp_nam_name.clear();
      snap_.custom_b_cab_a_ir_name.clear();
      snap_.custom_b_cab_b_ir_name.clear();
      snap_.amp_b_is_full_rig = false;
    }
    if (mono_blend) {
      set_param_direct(rt_amp::kParamMixAPan, 0.0);
      set_param_direct(rt_amp::kParamMixBPan, 0.0);
      const int cab_idx = snap_.chain.find_first_index(rt_amp::dsp::ModuleType::kCab);
      for (uint8_t i = 0; i < snap_.chain.count; ++i) {
        auto& s = snap_.chain.slots[i];
        if (!rt_amp::dsp::is_core_module(s.type) &&
            (cab_idx < 0 || static_cast<int>(i) > cab_idx)) {
          s.shared_bus = 2u;
        }
      }
      snap_.chain.normalize_shared_bus_order();
    } else {
      set_param_direct(rt_amp::kParamMixAPan, -100.0);
      set_param_direct(rt_amp::kParamMixBPan, 100.0);
    }
    snap_.active_edit_chain = 0u;
    snap_.preset_dirty = true;
  }

  int32_t add_module_shared(rt_amp::dsp::ModuleType type, uint8_t shared_bus) override {
    if (rt_amp::dsp::is_core_module(type) || (shared_bus != 1u && shared_bus != 2u)) return -1;
    if (snap_.chain.fx_count() >= rt_amp::dsp::kMaxFxSlots ||
        snap_.chain.count >= rt_amp::dsp::kMaxChainItems) {
      return -1;
    }
    const int32_t new_uid = std::max(1, snap_.chain.next_uid++);
    rt_amp::dsp::ChainSlotState ns{};
    ns.uid = new_uid;
    ns.type = type;
    ns.enabled = true;
    ns.shared_bus = shared_bus;
    const size_t insert_at =
        (shared_bus == 1u) ? static_cast<size_t>(snap_.chain.shared_count(1u))
                           : static_cast<size_t>(snap_.chain.count);
    for (size_t i = snap_.chain.count; i > insert_at; --i) {
      snap_.chain.slots[i] = snap_.chain.slots[i - 1u];
      snap_.slot_custom_paths[i] = snap_.slot_custom_paths[i - 1u];
    }
    snap_.chain.slots[insert_at] = ns;
    snap_.slot_custom_paths[insert_at].clear();
    snap_.chain.count++;
    snap_.chain.normalize_shared_bus_order();
    snap_.preset_dirty = true;
    return new_uid;
  }

  int32_t move_slot_dual_scope(int32_t uid, int src_chain, int dst_scope) override {
    auto& src = (src_chain == 1) ? snap_.chain_b : snap_.chain;
    auto& src_paths = (src_chain == 1) ? snap_.slot_b_custom_paths : snap_.slot_custom_paths;
    const int idx = src.find_index_by_uid(uid);
    if (idx < 0 || rt_amp::dsp::is_core_module(src.slots[static_cast<size_t>(idx)].type)) {
      return -1;
    }
    if (src_chain == 0 && (dst_scope == 0 || dst_scope == 1 || dst_scope == 3)) {
      src.slots[static_cast<size_t>(idx)].shared_bus =
          (dst_scope == 0) ? 1u : ((dst_scope == 3) ? 2u : 0u);
      src.normalize_shared_bus_order();
      snap_.preset_dirty = true;
      return uid;
    }
    const auto moved = src.slots[static_cast<size_t>(idx)];
    const std::string mpath = src_paths[static_cast<size_t>(idx)];
    for (uint8_t i = static_cast<uint8_t>(idx); i + 1 < src.count; ++i) {
      src.slots[i] = src.slots[i + 1u];
      src_paths[i] = src_paths[i + 1u];
    }
    src.count--;
    auto& dst = (dst_scope == 2) ? snap_.chain_b : snap_.chain;
    auto& dst_paths = (dst_scope == 2) ? snap_.slot_b_custom_paths : snap_.slot_custom_paths;
    auto s_new = moved;
    s_new.shared_bus = (dst_scope == 0) ? 1u : ((dst_scope == 3) ? 2u : 0u);
    s_new.uid = (dst_scope == 2) ? std::max(10001, dst.next_uid++) : std::max(1, dst.next_uid++);
    const uint8_t ins = dst.count;
    dst.slots[ins] = s_new;
    dst_paths[ins] = mpath;
    dst.count++;
    if (dst_scope != 2) dst.normalize_shared_bus_order();
    snap_.preset_dirty = true;
    return s_new.uid;
  }

  void swap_chains_a_b() override {
    std::swap(snap_.chain, snap_.chain_b);
    for (uint8_t i = 0; i < snap_.chain.count && i < rt_amp::dsp::kMaxChainItems; ++i) {
      snap_.chain.slots[i].uid = 1 + static_cast<int32_t>(i);
    }
    snap_.chain.next_uid = 1 + static_cast<int32_t>(snap_.chain.count);
    for (uint8_t i = 0; i < snap_.chain_b.count && i < rt_amp::dsp::kMaxChainItems; ++i) {
      snap_.chain_b.slots[i].uid = 10001 + static_cast<int32_t>(i);
    }
    snap_.chain_b.next_uid = 10001 + static_cast<int32_t>(snap_.chain_b.count);
    std::swap(snap_.slot_custom_paths, snap_.slot_b_custom_paths);
    std::swap(snap_.custom_amp_nam_name, snap_.custom_b_amp_nam_name);
    std::swap(snap_.custom_cab_a_ir_name, snap_.custom_b_cab_a_ir_name);
    std::swap(snap_.custom_cab_b_ir_name, snap_.custom_b_cab_b_ir_name);
    std::swap(snap_.amp_is_full_rig, snap_.amp_b_is_full_rig);
    sync_canonical_from_params();
    snap_.preset_dirty = true;
  }

  void set_mix_fader_link(bool linked) override {
    snap_.mix_fader_link = linked;
    set_param_direct(rt_amp::kParamMixFaderLink, linked ? 1.0 : 0.0);
    snap_.preset_dirty = true;
  }

  void set_mix_mono_check(bool mono) override {
    snap_.mix_mono_check = mono;
    set_param_direct(rt_amp::kParamMixMonoCheck, mono ? 1.0 : 0.0);
    snap_.preset_dirty = true;
  }

  void apply_mix_pan_preset(int preset_kind) override {
    double pa = -100.0, pb = 100.0;
    if (preset_kind == 1) { pa = -75.0; pb = 75.0; }
    else if (preset_kind == 2) { pa = 0.0; pb = 0.0; }
    set_param_direct(rt_amp::kParamMixAPan, pa);
    set_param_direct(rt_amp::kParamMixBPan, pb);
    snap_.preset_dirty = true;
  }

  void swap_mix_pans() override {
    const double pa = get_param(rt_amp::kParamMixAPan);
    const double pb = get_param(rt_amp::kParamMixBPan);
    set_param_direct(rt_amp::kParamMixAPan, pb);
    set_param_direct(rt_amp::kParamMixBPan, pa);
    snap_.preset_dirty = true;
  }

  // Embedded TONE3000 Sidebar Browser mocks
  void t3k_sign_in() override { ++t3k_signin_calls; }
  void t3k_sign_out() override {
    ++t3k_signout_calls;
    snap_.t3k_logged_in = false;
    snap_.t3k_username.clear();
  }
  void t3k_set_auto_load(bool enabled) override { snap_.t3k_auto_load = enabled; }
  std::string last_t3k_makes_csv;
  std::string last_t3k_sizes_csv;
  std::string last_t3k_arch;
  std::string last_t3k_tags_csv;
  bool last_t3k_calibrated = false;
  int t3k_filter_calls = 0;

  void t3k_set_search_filters(const std::string& makes_csv, const std::string& sizes_csv,
                              const std::string& architecture, bool calibrated,
                              const std::string& tags_csv, bool trigger_fetch) override {
    last_t3k_makes_csv = makes_csv;
    last_t3k_sizes_csv = sizes_csv;
    last_t3k_arch = architecture;
    last_t3k_calibrated = calibrated;
    last_t3k_tags_csv = tags_csv;
    if (trigger_fetch) ++t3k_filter_calls;
  }

  void t3k_set_browse_params(uint8_t source, uint8_t gear, bool fav_only,
                             const std::string& query) override {
    snap_.t3k_source = source;
    snap_.t3k_gear = gear;
    snap_.t3k_fav_only = fav_only;
    snap_.t3k_query = query;
    ++t3k_browse_calls;
  }
  void t3k_apply_branch_state(uint8_t source, uint8_t gear, bool fav_only,
                              const std::string& query, const std::string& /*tags_csv*/,
                              const std::string& format_filter,
                              const std::string& selected_tone_id) override {
    snap_.t3k_source = source;
    snap_.t3k_gear = gear;
    snap_.t3k_fav_only = fav_only;
    snap_.t3k_query = query;
    snap_.t3k_format_filter = format_filter;
    snap_.t3k_selected_tone_id = selected_tone_id;
    ++t3k_browse_calls;
  }
  void t3k_fetch_spotlight_pack(const std::string& tone_id, const std::string& active_model_id,
                                const std::string& title, const std::string& creator,
                                const std::string& gear, const std::string& format,
                                const std::string& thumbnail_url) override {
    snap_.t3k_spotlight_pack_active_model_id = active_model_id;
    snap_.t3k_spotlight_pack_loading = false;
    snap_.t3k_spotlight_pack_error.clear();
    for (const auto& it : snap_.t3k_items) {
      if (it.id == tone_id) {
        snap_.t3k_spotlight_pack = it;
        return;
      }
    }
    rt_amp::assets::Tone3000ToneItem pack{};
    pack.id = tone_id;
    pack.title = title;
    pack.creator = creator;
    pack.gear = gear;
    pack.format = format;
    pack.thumbnail_url = thumbnail_url;
    snap_.t3k_spotlight_pack = std::move(pack);
  }
  void t3k_load_more() override { ++t3k_load_more_calls; }
  void t3k_refresh_catalog() override { ++t3k_refresh_calls; }
  void t3k_select_tone(const std::string& tone_id, bool auto_load_if_enabled) override {
    snap_.t3k_selected_tone_id = tone_id;
    last_t3k_selected_tone = tone_id;
    if (auto_load_if_enabled && snap_.t3k_auto_load) {
      for (const auto& it : snap_.t3k_items) {
        if (it.id == tone_id && !it.models.empty()) {
          snap_.t3k_active_model_id = it.models.front().id;
          break;
        }
      }
    }
  }
  void t3k_load_variant(const std::string& tone_id, const std::string& model_id,
                        uint8_t target_kind, int32_t slot_uid) override {
    snap_.t3k_selected_tone_id = tone_id;
    snap_.t3k_active_model_id = model_id;
    last_t3k_loaded_tone = tone_id;
    last_t3k_loaded_model = model_id;
    last_t3k_load_target = target_kind;
    last_t3k_load_slot_uid = slot_uid;
    ++t3k_load_variant_calls;
  }
  void t3k_toggle_favorite(const std::string& tone_id, bool favorite) override {
    for (auto& it : snap_.t3k_items) {
      if (it.id == tone_id) {
        it.is_favorited = favorite;
        break;
      }
    }
    ++snap_.t3k_items_revision;
  }
  void t3k_open_full_catalog(uint8_t gear_filter) override {
    ++t3k_full_catalog_calls;
    last_t3k_catalog_gear = gear_filter;
  }

  // v1.5 External FX mock methods
  void rescan_external_plugins(bool /*force_full*/) override {
    ++extfx_rescan_calls;
  }
  bool load_external_plugin(int32_t slot_uid,
                            const rt_amp::extfx::ExternalPluginEntry& entry) override {
    const int idx = snap_.chain.find_index_by_uid(slot_uid);
    if (idx < 0) return false;
    const uint8_t inst = snap_.chain.slots[static_cast<size_t>(idx)].inst_idx;
    if (inst >= snap_.ext_fx_meta.size()) return false;
    auto& m = snap_.ext_fx_meta[inst];
    m.format = entry.format;
    m.status = rt_amp::extfx::ExternalSlotStatus::kLoaded;
    m.uid = entry.uid;
    m.name = entry.name;
    m.vendor = entry.vendor;
    m.path = entry.path;
    m.latency_samples = 64u;
    snap_.preset_dirty = true;
    return true;
  }
  void clear_external_plugin(int32_t slot_uid) override {
    const int idx = snap_.chain.find_index_by_uid(slot_uid);
    if (idx < 0) return;
    const uint8_t inst = snap_.chain.slots[static_cast<size_t>(idx)].inst_idx;
    if (inst < snap_.ext_fx_meta.size()) snap_.ext_fx_meta[inst] = {};
  }
  bool open_external_plugin_ui(int32_t slot_uid) override {
    const int idx = snap_.chain.find_index_by_uid(slot_uid);
    if (idx < 0) return false;
    const uint8_t inst = snap_.chain.slots[static_cast<size_t>(idx)].inst_idx;
    if (inst < snap_.ext_fx_meta.size()) {
      snap_.ext_fx_meta[inst].editor_open = true;
      return true;
    }
    return false;
  }
  void close_external_plugin_ui(int32_t slot_uid) override {
    const int idx = snap_.chain.find_index_by_uid(slot_uid);
    if (idx < 0) return;
    const uint8_t inst = snap_.chain.slots[static_cast<size_t>(idx)].inst_idx;
    if (inst < snap_.ext_fx_meta.size()) snap_.ext_fx_meta[inst].editor_open = false;
  }
  std::vector<rt_amp::extfx::ExternalParamInfo> list_external_slot_params(
      int32_t /*slot_uid*/) const override {
    return mock_ext_params;
  }
  void bind_external_quick_knob(int32_t slot_uid, size_t knob_idx, uint32_t param_id,
                                const std::string& label) override {
    const int idx = snap_.chain.find_index_by_uid(slot_uid);
    if (idx < 0 || knob_idx >= rt_amp::extfx::kMaxQuickKnobs) return;
    const uint8_t inst = snap_.chain.slots[static_cast<size_t>(idx)].inst_idx;
    if (inst >= snap_.ext_fx_meta.size()) return;
    auto& qk = snap_.ext_fx_meta[inst].quick_knobs[knob_idx];
    qk.bound = true;
    qk.param_id = param_id;
    qk.label = label;
    qk.norm_val = 0.5;
    qk.formatted_val = "50%";
  }
  void clear_external_quick_knob(int32_t slot_uid, size_t knob_idx) override {
    const int idx = snap_.chain.find_index_by_uid(slot_uid);
    if (idx < 0 || knob_idx >= rt_amp::extfx::kMaxQuickKnobs) return;
    const uint8_t inst = snap_.chain.slots[static_cast<size_t>(idx)].inst_idx;
    if (inst < snap_.ext_fx_meta.size()) snap_.ext_fx_meta[inst].quick_knobs[knob_idx] = {};
  }

  std::vector<rt_amp::extfx::ExternalParamInfo> mock_ext_params;
  int extfx_rescan_calls = 0;

  rt_amp::ui::UiSnapshot& snap_mut() noexcept { return snap_; }

  std::vector<rt_amp::assets::UserAssetEntry> user_nams_;
  std::vector<rt_amp::assets::UserAssetEntry> user_irs_;
  rt_amp::ui::UiSnapshot snap_{};
  rt_amp::dsp::ModularChainSnapshot ab_inactive_chain_{};
  rt_amp::assets::PresetManager pm_;
  uint64_t rev_ = 1;
  int gestures_began = 0;
  int gestures_ended = 0;
  int last_cleared_midi_note = -1;
  int last_opened_assets_folder_ir = -1;
  std::string last_revealed_asset_path;
  int t3k_start_calls = 0;
  uint8_t last_t3k_start_target = 255u;
  int t3k_web_calls = 0;
  uint8_t last_t3k_web_target = 255u;
  int t3k_dismiss_calls = 0;
  int t3k_apply_new_rig_calls = 0;
  int t3k_clear_new_rig_calls = 0;
  int t3k_signin_calls = 0;
  int t3k_signout_calls = 0;
  int t3k_browse_calls = 0;
  int t3k_load_more_calls = 0;
  int t3k_refresh_calls = 0;
  int t3k_load_variant_calls = 0;
  int t3k_full_catalog_calls = 0;
  uint8_t last_t3k_catalog_gear = 255u;
  uint8_t last_t3k_load_target = 255u;
  int32_t last_t3k_load_slot_uid = -1;
  std::string last_t3k_selected_tone;
  std::string last_t3k_loaded_tone;
  std::string last_t3k_loaded_model;
  int reset_input_unity_calls = 0;
  int reset_input_coach_calls = 0;
  int32_t eq_analyzer_uid = -1;
  bool eq_analyzer_active = false;
  bool link_gesture_active_ = false;
  clap_id link_gesture_driver_ = 0;
  double link_gesture_offset_db_ = 0.0;
  std::string last_presets_drop_folder;
  int last_presets_drop_count = 0;
};


bool rects_overlap(const rt_amp::ui::UiRect& a, const rt_amp::ui::UiRect& b) {
  return (a.x < b.x + b.w - 0.5f) && (a.x + a.w > b.x + 0.5f) &&
         (a.y < b.y + b.h - 0.5f) && (a.y + a.h > b.y + 0.5f);
}

bool verify_knobs_non_overlapping(const rt_amp::ui::UiLayout& lay) {
  const bool board_scrolled =
      !lay.board_scrubber_track.empty() || !lay.board_scroll_left_btn.empty() ||
      !lay.board_scroll_right_btn.empty();
  for (size_t i = 0; i < lay.knobs.size(); ++i) {
    const auto& ki = lay.knobs[i].cell_rect;
    CHECK(ki.y >= 0.0f);
    CHECK(ki.y + ki.h <= lay.height + 0.5f);
    if (!(board_scrolled && lay.knobs[i].spec.slot_uid > 0 && lay.knobs[i].group_id != 3)) {
      CHECK(ki.x >= 0.0f);
      CHECK(ki.x + ki.w <= lay.width + 0.5f);
    }
    for (size_t j = i + 1; j < lay.knobs.size(); ++j) {
      if (lay.knobs[i].group_id != lay.knobs[j].group_id) continue;
      if (rects_overlap(ki, lay.knobs[j].cell_rect)) {
        std::fprintf(stderr, "Knob overlap: %s vs %s\n",
                     lay.knobs[i].spec.label, lay.knobs[j].spec.label);
        return false;
      }
    }
  }
  return true;
}

bool verify_layout_c_invariants(rt_amp::ui::UiRenderer& ui) {
  ui.compute_layout_only();
  const auto& lay = ui.layout();
  CHECK(lay.width == 1040.0f && lay.height == 624.0f);
  CHECK(lay.global_header.h == 34.0f);
  CHECK(lay.sidebar_rect.w == 259.0f && lay.sidebar_rect.h == 510.0f);
  CHECK(lay.signal_rail.x == 259.0f && lay.signal_rail.y == 34.0f &&
        lay.signal_rail.w == 781.0f && lay.signal_rail.h == 72.0f);
  CHECK(lay.editor_canvas.x == 259.0f && lay.editor_canvas.y == 106.0f &&
        lay.editor_canvas.w == 781.0f && lay.editor_canvas.h == 438.0f);
  CHECK(lay.bottombar.y == 544.0f && lay.bottombar.h == 80.0f);
  CHECK(lay.bottom_tier1.h == 54.0f && lay.bottom_tier2.h == 26.0f);
  CHECK(lay.hdr_midi_btn.empty() && lay.hdr_settings_btn.empty());
  CHECK(lay.gate_gr_rect.w == 4.0f && lay.gate_gr_rect.h == 24.0f);
  CHECK(!rects_overlap(lay.gate_popover_btn, lay.gate_lock_btn));
  CHECK(lay.gate_popover_btn.x + lay.gate_popover_btn.w <= lay.gate_lock_btn.x + 0.5f);
  CHECK(!lay.transpose_lock_btn.empty() && !lay.input_mode_toggle_rect.empty() &&
        !lay.doubler_pwr_btn.empty());
  CHECK(!lay.util_tuner_btn.empty() && !lay.util_tap_btn.empty() && !lay.util_bpm_btn.empty() &&
        !lay.util_metro_btn.empty() && !lay.util_metro_play_btn.empty() &&
        !lay.util_midi_btn.empty());
  CHECK(!rects_overlap(lay.util_tuner_btn, lay.util_tap_btn));
  CHECK(!rects_overlap(lay.util_bpm_btn, lay.util_metro_btn));
  CHECK(!rects_overlap(lay.util_metro_play_btn, lay.util_midi_btn));
  CHECK(!lay.preset_hdr_fav_btn.empty() && !rects_overlap(lay.preset_btn, lay.preset_hdr_fav_btn));
  const auto find_card_uid = [&](int32_t uid) -> const rt_amp::ui::PedalCardLayout* {
    for (const auto& c : lay.visible_cards) {
      if (c.slot_uid == uid) return &c;
    }
    return nullptr;
  };
  CHECK(lay.zone_tabs.empty());
  CHECK(!lay.visible_cards.empty() || !lay.empty_zone_add_btn.empty());
  if (!lay.visible_cards.empty()) {
    CHECK(!lay.board_zone_headers.empty());
    const float hdr_y0 = lay.board_zone_headers.front().y;
    for (const auto& zh : lay.board_zone_headers) {
      CHECK(std::fabs(zh.y - hdr_y0) < 0.5f);
    }
  }
  for (const auto& c : lay.visible_cards) {
    CHECK(c.rect.y >= lay.editor_canvas.y + 30.0f &&
          c.rect.y + c.rect.h <= lay.editor_canvas.y + lay.editor_canvas.h + 0.5f);
    if (!lay.tooltip_rect.empty()) {
      CHECK(c.rect.y + c.rect.h <= lay.tooltip_rect.y - 4.0f);
    }
  }
  if (const auto* sel_card = find_card_uid(ui.selected_slot_uid());
      sel_card && lay.board_scrubber_track.empty() && ui.board_max_scroll() <= 0.5f) {
    CHECK(sel_card->rect.x >= lay.editor_canvas.x &&
          sel_card->rect.x + sel_card->rect.w <= lay.editor_canvas.x + lay.editor_canvas.w + 0.5f);
  }
  CHECK(verify_knobs_non_overlapping(lay));
  CHECK(!rects_overlap(lay.in_popover_btn, lay.in_lock_btn));
  CHECK(lay.ab_bar_rect.empty());
  CHECK(lay.zone_tabs.empty());
  CHECK(!lay.tooltip_rect.empty() && lay.tooltip_rect.y + lay.tooltip_rect.h <= lay.bottombar.y);
  CHECK(!lay.resize_grip_rect.empty() && !rects_overlap(lay.resize_grip_rect, lay.out_lock_btn));

  // Joined [Amp | Cab] block check (supports 3-tier responsive compaction: 92/82/68 x 58/50/34 px)
  const rt_amp::ui::UiLayout::RailTileHit* amp_tile = nullptr;
  const rt_amp::ui::UiLayout::RailTileHit* cab_tile = nullptr;
  for (const auto& rt : lay.rail_tiles) {
    if (rt.type == rt_amp::dsp::ModuleType::kAmp) amp_tile = &rt;
    if (rt.type == rt_amp::dsp::ModuleType::kCab) cab_tile = &rt;
  }
  CHECK(amp_tile != nullptr && cab_tile != nullptr);
  CHECK(amp_tile->rect.w >= 66.0f && amp_tile->rect.w <= 93.0f);
  CHECK(cab_tile->rect.w >= 62.0f && cab_tile->rect.w <= 93.0f);
  CHECK(std::fabs((amp_tile->rect.x + amp_tile->rect.w) - cab_tile->rect.x) < 0.5f);
  CHECK(amp_tile->rect.h >= 32.0f && amp_tile->rect.h <= 60.0f);

  // Option B Collapsible Studio Tree: zero redundant horizontal category tab bar
  CHECK(lay.sidebar_cat_chips.empty());
  CHECK(lay.preset_list_rect.y <= 155.0f);
  return true;
}

void refresh_frame(rt_amp::ui::UiRenderer& ui, BLImage& scratch) {
  ui.render(scratch, 1.0f);
}

bool verify_v08_interactions(rt_amp::ui::UiRenderer& ui, MockUiBridge& bridge) {
  BLImage frame(rt_amp::ui::kWinWidth, rt_amp::ui::kWinHeight, BL_FORMAT_PRGB32);
  bridge.load_master(0);
  ui.sync_from_bridge();
  refresh_frame(ui, frame);

  // 1. Option B Studio Tree: starts collapsed by default, clicking Distortion expands its rows,
  //    header click does NOT open search, header ★ toggles fav, preset row click switches active preset
  CHECK(bridge.preset_entries().size() >= 28);
  CHECK(ui.layout().sidebar_section_headers.size() >= 5u);
  CHECK(ui.layout().sidebar_preset_rows.empty());
  {
    const auto dist_hdr = ui.layout().sidebar_section_headers[0];
    CHECK(dist_hdr.section == "Distortion");
    ui.on_pointer_down(dist_hdr.rect.x + 24.0f, dist_hdr.rect.y + 12.0f, 1u, 0u, 0.02);
    ui.on_pointer_up(dist_hdr.rect.x + 24.0f, dist_hdr.rect.y + 12.0f, 1u, 0u);
    refresh_frame(ui, frame);
    CHECK(ui.layout().sidebar_preset_rows.size() >= 8u);
  }
  {
    const auto pb = ui.layout().preset_btn;
    // Sidebar open: clicking header Preset pill focuses Presets sidebar with callout (no redundant popover)
    ui.on_pointer_down(pb.x + pb.w * 0.5f, pb.y + pb.h * 0.5f, 1u, 0u, 0.05);
    ui.on_pointer_up(pb.x + pb.w * 0.5f, pb.y + pb.h * 0.5f, 1u, 0u);
    CHECK(ui.active_overlay() == rt_amp::ui::OverlayKind::kNone);
    CHECK(ui.presets_callout_active());
    // Sidebar collapsed: clicking header Preset pill opens floating preset popover
    ui.set_sidebar_open_for_test(false);
    ui.on_pointer_down(pb.x + pb.w * 0.5f, pb.y + pb.h * 0.5f, 1u, 0u, 0.06);
    ui.on_pointer_up(pb.x + pb.w * 0.5f, pb.y + pb.h * 0.5f, 1u, 0u);
    CHECK(ui.active_overlay() == rt_amp::ui::OverlayKind::kPresetPopover);
    ui.on_key_down(27u, 0u);  // Dismiss preset popover before restoring sidebar
    CHECK(ui.active_overlay() == rt_amp::ui::OverlayKind::kNone);
    ui.set_sidebar_open_for_test(true);
    CHECK(!ui.layout().preset_search_box.empty());
    CHECK(!ui.is_text_input_active());

    const auto hfav = ui.layout().preset_hdr_fav_btn;
    const bool fav_before = ui.snapshot().active_preset_is_favorite;
    ui.on_pointer_down(hfav.x + hfav.w * 0.5f, hfav.y + hfav.h * 0.5f, 1u, 0u, 0.07);
    ui.on_pointer_up(hfav.x + hfav.w * 0.5f, hfav.y + hfav.h * 0.5f, 1u, 0u);
    CHECK(ui.snapshot().active_preset_is_favorite == !fav_before);
    ui.on_pointer_down(hfav.x + hfav.w * 0.5f, hfav.y + hfav.h * 0.5f, 1u, 0u, 0.08);
    ui.on_pointer_up(hfav.x + hfav.w * 0.5f, hfav.y + hfav.h * 0.5f, 1u, 0u);
    CHECK(ui.snapshot().active_preset_is_favorite == fav_before);

    const auto r2 = ui.layout().sidebar_preset_rows[1];
    const std::string id2 = r2.preset_id;
    ui.on_pointer_down(r2.row_rect.x + 30.0f, r2.row_rect.y + 12.0f, 1u, 0u, 0.1);
    ui.on_pointer_up(r2.row_rect.x + 30.0f, r2.row_rect.y + 12.0f, 1u, 0u);
    CHECK(ui.snapshot().active_preset_id == id2);
    CHECK(verify_layout_c_invariants(ui));
  }

  // 2. Modules tab adds FX module cleanly, Opt+Click deletes, Cmd+Z undoes!
  {
    const size_t before_fx = ui.snapshot().chain.fx_count();
    ui.set_sidebar_tab(rt_amp::ui::SidebarTab::kModules);
    refresh_frame(ui, frame);
    CHECK(!ui.layout().sidebar_mods.empty());
    // Find AutoWah (or Fuzz) module in sidebar list
    const auto& sm = ui.layout().sidebar_mods[3];  // Fuzz
    ui.on_pointer_down(sm.rect.x + 40.0f, sm.rect.y + 16.0f, 1u, 0u, 0.2);
    ui.on_pointer_up(sm.rect.x + 40.0f, sm.rect.y + 16.0f, 1u, 0u);
    CHECK(ui.snapshot().chain.fx_count() == before_fx + 1);

    refresh_frame(ui, frame);
    // Find added FX tile and Opt+Click to remove it
    const rt_amp::ui::UiLayout::RailTileHit* fx_tile = nullptr;
    for (const auto& rt : ui.layout().rail_tiles) {
      if (!rt.is_core) { fx_tile = &rt; break; }
    }
    CHECK(fx_tile != nullptr);
    const auto fx_r = fx_tile->rect;
    ui.on_pointer_down(fx_r.x + fx_r.w * 0.5f, fx_r.y + fx_r.h * 0.65f, 1u, rt_amp::ui::kModAlt, 0.3);
    ui.on_pointer_up(fx_r.x + fx_r.w * 0.5f, fx_r.y + fx_r.h * 0.65f, 1u, rt_amp::ui::kModAlt);
    CHECK(ui.snapshot().chain.fx_count() == before_fx);

    // Cmd+Z restores deleted module
    CHECK(ui.on_key_down('z', rt_amp::ui::kModCmd));
    CHECK(ui.snapshot().chain.fx_count() == before_fx + 1);
    ui.set_sidebar_tab(rt_amp::ui::SidebarTab::kPresets);
  }

  // 3. Spotlight open on Amp + audition + Esc dismiss
  {
    int32_t amp_uid = 0;
    for (uint8_t i = 0; i < ui.snapshot().chain.count; ++i) {
      if (ui.snapshot().chain.slots[i].type == rt_amp::dsp::ModuleType::kAmp) {
        amp_uid = ui.snapshot().chain.slots[i].uid;
        break;
      }
    }
    ui.select_slot_uid(amp_uid);
    refresh_frame(ui, frame);
    const rt_amp::ui::UiRect* amp_dd = nullptr;
    for (const auto& dd : ui.layout().dropdowns) {
      if (dd.kind == rt_amp::ui::UiDropdownHit::Kind::kSlotModel && dd.slot_uid == amp_uid) {
        amp_dd = &dd.rect;
        break;
      }
    }
    CHECK(amp_dd != nullptr);
    ui.on_pointer_down(amp_dd->x + 12.0f, amp_dd->y + 12.0f, 1u, 0u, 0.4);
    ui.on_pointer_up(amp_dd->x + 12.0f, amp_dd->y + 12.0f, 1u, 0u);
    CHECK(ui.spotlight_target() == rt_amp::ui::SpotlightTarget::kAmpModel);
    refresh_frame(ui, frame);
    CHECK(ui.layout().spotlight_rows.size() >= 9);
    ui.on_key_down(27u, 0u);
    CHECK(ui.spotlight_target() == rt_amp::ui::SpotlightTarget::kNone);
  }

  // 4. B-A Gate popover open & Esc dismiss + + New Blank Clean Single-IR
  {
    refresh_frame(ui, frame);
    const auto gp = ui.layout().gate_popover_btn;
    ui.on_pointer_down(gp.x + 12.0f, gp.y + 12.0f, 1u, 0u, 0.5);
    ui.on_pointer_up(gp.x + 12.0f, gp.y + 12.0f, 1u, 0u);
    CHECK(ui.active_overlay() == rt_amp::ui::OverlayKind::kGatePopover);
    CHECK(verify_layout_c_invariants(ui));
    ui.on_key_down(27u, 0u);
    CHECK(ui.active_overlay() == rt_amp::ui::OverlayKind::kNone);

    bridge.load_new_blank_rig();
    ui.sync_from_bridge();
    int32_t cab_uid = 0;
    for (uint8_t i = 0; i < ui.snapshot().chain.count; ++i) {
      if (ui.snapshot().chain.slots[i].type == rt_amp::dsp::ModuleType::kCab) {
        cab_uid = ui.snapshot().chain.slots[i].uid;
        break;
      }
    }
    ui.select_slot_uid(cab_uid);
    refresh_frame(ui, frame);
    CHECK(!ui.layout().editor_cab_b_pwr_btn.empty());
    CHECK(!ui.snapshot().chain.slots[static_cast<size_t>(ui.snapshot().chain.find_index_by_uid(cab_uid))].toggles[2]);
    const auto pwr_b = ui.layout().editor_cab_b_pwr_btn;
    ui.on_pointer_down(pwr_b.x + 10.0f, pwr_b.y + 10.0f, 1u, 0u, 0.6);
    ui.on_pointer_up(pwr_b.x + 10.0f, pwr_b.y + 10.0f, 1u, 0u);
    CHECK(ui.snapshot().chain.slots[static_cast<size_t>(ui.snapshot().chain.find_index_by_uid(cab_uid))].toggles[2]);
    ui.on_pointer_down(pwr_b.x + 10.0f, pwr_b.y + 10.0f, 1u, 0u, 0.7);
    ui.on_pointer_up(pwr_b.x + 10.0f, pwr_b.y + 10.0f, 1u, 0u);
    CHECK(!ui.snapshot().chain.slots[static_cast<size_t>(ui.snapshot().chain.find_index_by_uid(cab_uid))].toggles[2]);
  }

  // 5. Legacy user preset filtering + canonical All category sort + stripped Amp [DIST] prefix
  {
    const fs::path root = bridge.pm_.root_dir();
    auto write_legacy = [&](const std::string& rel, const nlohmann::json& j) {
      const fs::path p = root / rel;
      std::error_code ec;
      fs::create_directories(p.parent_path(), ec);
      std::ofstream out(p, std::ios::trunc);
      out << j.dump(2) << '\n';
    };
    write_legacy("Studio/Studio High Gain.rtamp",
                 {{"preset_meta", {{"name", "Studio High Gain"}, {"folder", "Studio"}, {"tag", "high"}}},
                  {"params", {{"37", 1.0}}}});
    write_legacy("Curated/Curated Grit.rtamp",
                 {{"preset_meta", {{"name", "Curated Grit"}, {"folder", "Curated"}, {"tag", "amber"}}},
                  {"params", {{"37", 8.0}}}});
    write_legacy("User/User Clean Pad.rtamp",
                 {{"preset_meta", {{"name", "User Clean Pad"}, {"folder", "User"}, {"tag", "emerald"}}},
                  {"params", {{"37", 36.0}}}});
    write_legacy("Modern Metal/MM - Distortion.rtamp",
                 {{"active_preset_name", "MM - Distortion"},
                  {"active_preset_folder", "Modern Metal"},
                  {"active_preset_tag", "high"},
                  {"params", {{"37", 3.0}}}});

    bridge.pm_.rescan();
    ++bridge.rev_;
    bridge.load_master(0);
    ui.sync_from_bridge();
    ui.set_sidebar_tab(rt_amp::ui::SidebarTab::kPresets);
    refresh_frame(ui, frame);

    // Custom sections appear after the 5 factory sections in Option B Studio Tree
    bool saw_studio_sec = false;
    bool saw_mm_sec = false;
    for (const auto& hdr : ui.layout().sidebar_section_headers) {
      if (hdr.section == "Studio") saw_studio_sec = true;
      if (hdr.section == "Modern Metal") saw_mm_sec = true;
    }
    CHECK(saw_studio_sec && saw_mm_sec);

    // Expanding Studio (with Distortion collapsed) shows Studio High Gain inside its custom section
    ui.set_sidebar_section_expanded("Distortion", false);
    ui.set_sidebar_section_expanded("Studio", true);
    refresh_frame(ui, frame);
    bool saw_studio_preset = false;
    for (const auto& row : ui.layout().sidebar_preset_rows) {
      if (row.preset_id == "user:Studio/Studio High Gain") saw_studio_preset = true;
    }
    CHECK(saw_studio_preset);

    // Dashed "+ New Section" button and old "Browse Tone3000" Presets footer removed
    CHECK(ui.layout().sidebar_new_section_btn.empty());
    CHECK(ui.layout().preset_t3k_btn.empty());
    CHECK(!ui.layout().tab_tone3000_btn.empty());

    // Creating a new custom section via right-click -> "New Section..." appends it at the end
    const auto& pl_r = ui.layout().preset_list_rect;
    ui.on_pointer_down(pl_r.x + 24.0f, pl_r.y + pl_r.h - 14.0f, 2u, 0u, 0.90);
    ui.on_pointer_up(pl_r.x + 24.0f, pl_r.y + pl_r.h - 14.0f, 2u, 0u);
    refresh_frame(ui, frame);
    CHECK(ui.active_overlay() == rt_amp::ui::OverlayKind::kSidebarSectionContextMenu);
    bool clicked_new_sec = false;
    for (const auto& mi : ui.layout().menu_items) {
      if (mi.action_kind == 19 && mi.item_index == 0) {
        ui.on_pointer_down(mi.rect.x + 12.0f, mi.rect.y + 8.0f, 1u, 0u, 0.92);
        ui.on_pointer_up(mi.rect.x + 12.0f, mi.rect.y + 8.0f, 1u, 0u);
        clicked_new_sec = true;
        break;
      }
    }
    CHECK(clicked_new_sec);
    CHECK(ui.active_overlay() == rt_amp::ui::OverlayKind::kNewSectionModal);
    CHECK(ui.text_paste("Live Set"));
    CHECK(ui.on_key_down(13u, 0u));
    refresh_frame(ui, frame);
    CHECK(!ui.sidebar_section_order().empty() && ui.sidebar_section_order().back() == "Live Set");

    // Dragging "Live Set" section header up to the top reorders sidebar_section_order_
    ui.set_sidebar_section_expanded("Distortion", false);
    ui.set_sidebar_section_expanded("Studio", false);
    ui.set_sidebar_section_expanded("Live Set", false);
    refresh_frame(ui, frame);
    rt_amp::ui::UiSectionHeaderHit live_hdr{};
    rt_amp::ui::UiSectionHeaderHit top_hdr = ui.layout().sidebar_section_headers.front();
    for (const auto& hdr : ui.layout().sidebar_section_headers) {
      if (hdr.section == "Live Set") {
        live_hdr = hdr;
        break;
      }
    }
    CHECK(!live_hdr.rect.empty());
    ui.on_pointer_down(live_hdr.rect.x + 24.0f, live_hdr.rect.y + 12.0f, 1u, 0u, 1.01);
    ui.on_pointer_move(top_hdr.rect.x + 24.0f, top_hdr.rect.y + 2.0f, 0u);
    ui.on_pointer_up(top_hdr.rect.x + 24.0f, top_hdr.rect.y + 2.0f, 1u, 0u);
    refresh_frame(ui, frame);
    CHECK(!ui.sidebar_section_order().empty() && ui.sidebar_section_order().front() == "Live Set");

    // Clean up test custom folder so subsequent checks stay clean
    std::error_code rm_ec;
    fs::remove_all(root / "Live Set", rm_ec);
    bridge.pm_.rescan();
    ++bridge.rev_;
    ui.sync_from_bridge();
    refresh_frame(ui, frame);

    // Verify Amp Spotlight strips [DIST] / [CLEAN] / [CRUNCH] / [LEAD] prefixes
    ui.open_spotlight(rt_amp::ui::SpotlightTarget::kAmpModel,
                      ui.snapshot().chain.slots[ui.snapshot().chain.find_first_index(rt_amp::dsp::ModuleType::kAmp)].uid);
    refresh_frame(ui, frame);
    for (const auto& sr : ui.layout().spotlight_rows) {
      CHECK(sr.label.rfind("[DIST]", 0) != 0);
      CHECK(sr.label.rfind("[CLEAN]", 0) != 0);
      CHECK(sr.label.rfind("[CRUNCH]", 0) != 0);
      CHECK(sr.label.rfind("[LEAD]", 0) != 0);
    }
    ui.close_spotlight();

    // Clean up temporary legacy preset folders before snapshot suite
    std::error_code ec;
    fs::remove_all(root / "Studio", ec);
    fs::remove_all(root / "Curated", ec);
    fs::remove_all(root / "User", ec);
    fs::remove_all(root / "Modern Metal", ec);
    bridge.pm_.rescan();
    ++bridge.rev_;
    ui.sync_from_bridge();
  }

  // 6. Comp DSP-only (no dropdown), Phaser 5-mode preset dropdown + 4-way seg, NAM Pedal 5 knobs + 2 toggles,
  //    Smart Insertion rules (Mod/Pitch Pre-Amp, Swell post-Cab, Delay post-Cab) & 16-FX slot limit
  {
    bridge.load_new_blank_rig();
    ui.sync_from_bridge();
    ui.set_sidebar_tab(rt_amp::ui::SidebarTab::kModules);
    refresh_frame(ui, frame);

    auto find_sidebar_mod = [&](rt_amp::dsp::ModuleType t) -> rt_amp::ui::UiRect {
      for (const auto& m : ui.layout().sidebar_mods) {
        if (m.type == t) return m.rect;
      }
      return {};
    };
    auto click_mod = [&](rt_amp::dsp::ModuleType t, double ts) -> bool {
      const auto r = find_sidebar_mod(t);
      CHECK(!r.empty());
      ui.on_pointer_down(r.x + 20.0f, r.y + 16.0f, 1u, 0u, ts);
      ui.on_pointer_up(r.x + 20.0f, r.y + 16.0f, 1u, 0u);
      refresh_frame(ui, frame);
      return true;
    };

    auto card_for = [&](int32_t uid) -> const rt_amp::ui::PedalCardLayout* {
      for (const auto& c : ui.layout().visible_cards) {
        if (c.slot_uid == uid) return &c;
      }
      return nullptr;
    };

    CHECK(click_mod(rt_amp::dsp::ModuleType::kComp, 1.2));
    {
      const auto* cc = card_for(ui.selected_slot_uid());
      CHECK(cc != nullptr);
      CHECK(!cc->model_center_btn.empty() && !cc->engine_btn.empty());  // Comp has top DSP/NAM + model bar
      CHECK(!cc->slide_toggle_rect.empty());  // Smooth / Snappy vector slide toggle
    }

    CHECK(click_mod(rt_amp::dsp::ModuleType::kPhaser, 1.3));
    {
      const auto* pc = card_for(ui.selected_slot_uid());
      CHECK(pc != nullptr);
      CHECK(!pc->model_center_btn.empty());
      CHECK(pc->model_kind == rt_amp::ui::UiDropdownHit::Kind::kSlotMode);
      CHECK(!pc->phaser_stage_btn.empty());  // Cycleable stage badge (4-Stg/6-Stg/12-Stg/Vibe)
    }
    const int ph_idx = ui.snapshot().chain.find_first_index(rt_amp::dsp::ModuleType::kPhaser);
    const int amp_idx1 = ui.snapshot().chain.find_first_index(rt_amp::dsp::ModuleType::kAmp);
    CHECK(ph_idx >= 0 && amp_idx1 >= 0 && ph_idx < amp_idx1);  // Phaser inserted PRE-Amp

    CHECK(click_mod(rt_amp::dsp::ModuleType::kDelay, 1.5));
    const int dly_idx = ui.snapshot().chain.find_first_index(rt_amp::dsp::ModuleType::kDelay);
    CHECK(dly_idx == static_cast<int>(ui.snapshot().chain.count) - 1);  // Post-Cab end

    CHECK(click_mod(rt_amp::dsp::ModuleType::kNamPedal, 1.6));
    const int32_t nam_uid = ui.selected_slot_uid();
    const auto* nc = card_for(nam_uid);
    CHECK(nc != nullptr);
    CHECK(std::fabs(nc->rect.w - 200.0f) < 1.0f);
    CHECK(std::fabs(nc->rect.h - 336.0f) < 1.0f);
    size_t nam_card_knobs = 0;
    size_t nam_card_toggles = 0;
    for (const auto& kh : ui.layout().knobs) {
      if (kh.group_id == 0 && kh.spec.slot_uid == nam_uid) ++nam_card_knobs;
    }
    for (const auto& tg : ui.layout().toggles) {
      if (tg.slot_uid == nam_uid) ++nam_card_toggles;
    }
    CHECK(nam_card_knobs == 5u);    // Input, Bass, Treble, Mix, Level
    CHECK(nam_card_toggles == 2u);  // Norm, Phase

    // Fill up to kMaxFxSlots (32 FX) cleanly
    for (int k = ui.snapshot().chain.fx_count(); k < static_cast<int>(rt_amp::dsp::kMaxFxSlots); ++k) {
      bridge.add_chain_module(rt_amp::dsp::ModuleType::kUtility, -1);
    }
    ui.sync_from_bridge();
    CHECK(ui.snapshot().chain.fx_count() == static_cast<int>(rt_amp::dsp::kMaxFxSlots));
    CHECK(verify_layout_c_invariants(ui));
    ui.set_sidebar_tab(rt_amp::ui::SidebarTab::kPresets);
  }

  return true;
}

bool render_png(rt_amp::ui::UiRenderer& ui, const fs::path& out_path) {
  constexpr float kScale = 2.0f;
  const int px_w = static_cast<int>(std::lround(ui.viewport_width() * kScale));
  const int px_h = static_cast<int>(std::lround(ui.viewport_height() * kScale));
  BLImage img(px_w, px_h, BL_FORMAT_PRGB32);
  ui.render(img, kScale);
  const BLResult res = img.write_to_file(out_path.string().c_str());
  CHECK(res == BL_SUCCESS);
  std::printf("Wrote %s (%dx%d)\n", out_path.filename().c_str(), img.width(), img.height());
  return true;
}

}  // namespace

static bool verify_full_rig_undo_redo(const fs::path& out_dir);

static bool export_website_pedals(const fs::path& out_dir) {
  std::error_code ec;
  fs::create_directories(out_dir, ec);
  if (ec) {
    std::fprintf(stderr, "FAIL: cannot create export dir %s\n", out_dir.string().c_str());
    return false;
  }

  const fs::path temp_presets = out_dir / "_tmp_presets";
  fs::remove_all(temp_presets, ec);

  MockUiBridge bridge(temp_presets);
  rt_amp::ui::UiRenderer ui(&bridge);
  ui.set_sidebar_open_for_test(false);

  constexpr float kScale = 2.0f;
  const int px_w = static_cast<int>(rt_amp::ui::kWinWidth * kScale);
  const int px_h = static_cast<int>(rt_amp::ui::kWinHeight * kScale);

  auto crop_round_rect = [&](const BLImage& full_img, const rt_amp::ui::UiRect& r,
                             float radius_logical, const fs::path& out_path) -> bool {
    const int sx = static_cast<int>(std::lround(r.x * kScale));
    const int sy = static_cast<int>(std::lround(r.y * kScale));
    const int sw = static_cast<int>(std::lround(r.w * kScale));
    const int sh = static_cast<int>(std::lround(r.h * kScale));
    CHECK(sw > 0 && sh > 0);
    CHECK(sx >= 0 && sy >= 0 && sx + sw <= px_w && sy + sh <= px_h);

    BLImage dst(sw, sh, BL_FORMAT_PRGB32);
    {
      BLContext ctx(dst);
      ctx.set_comp_op(BL_COMP_OP_CLEAR);
      ctx.fill_all();
      ctx.set_comp_op(BL_COMP_OP_SRC_OVER);
      ctx.fill_round_rect(BLRoundRect(0.0, 0.0, static_cast<double>(sw), static_cast<double>(sh),
                                      static_cast<double>(radius_logical * kScale)),
                          BLRgba32(0xFFFFFFFFu));
      ctx.set_comp_op(BL_COMP_OP_SRC_IN);
      ctx.blit_image(BLPointI(0, 0), full_img, BLRectI(sx, sy, sw, sh));
      ctx.end();
    }
    const BLResult res = dst.write_to_file(out_path.string().c_str());
    CHECK(res == BL_SUCCESS);
    std::printf("Exported %s (%dx%d)\n", out_path.filename().c_str(), sw, sh);
    return true;
  };

  auto reset_core_only = [&]() {
    bridge.load_master(0);
    auto& s = bridge.snap_mut();
    s.all_fx_temp_bypass = false;
    s.in_peak_l = 0.275f;
    s.in_peak_r = 0.275f;
    s.out_peak_l = 0.331f;
    s.out_peak_r = 0.331f;
    s.gate_gr_db = 14.0f;
    s.comp_gr_linear = 0.65f;
    s.comp_slot_gr_linear.fill(0.65f);
    s.eq_chug_gr_db = -3.2f;
    s.wah_sweep_norm.fill(0.55f);
    s.wah_sweep_hz.fill(1100.0f);
    // Keep only Amp and Cab slots so any added FX is the sole card in its zone (board_scale == 1.0)
    decltype(s.chain) core{};
    for (uint8_t i = 0; i < s.chain.count; ++i) {
      const auto& sl = s.chain.slots[i];
      if (sl.type == rt_amp::dsp::ModuleType::kAmp || sl.type == rt_amp::dsp::ModuleType::kCab) {
        core.slots[core.count++] = sl;
      }
    }
    core.next_uid = s.chain.next_uid;
    s.chain = core;
  };

  auto render_slot = [&](int32_t uid, float radius, const char* id) -> bool {
    ui.sync_from_bridge();
    ui.select_slot_uid(uid);
    ui.set_board_scroll(0.0f);
    ui.compute_layout_only();

    BLImage full_img(px_w, px_h, BL_FORMAT_PRGB32);
    ui.render(full_img, kScale);

    const rt_amp::ui::PedalCardLayout* target = nullptr;
    for (const auto& c : ui.layout().visible_cards) {
      if (c.slot_uid == uid) {
        target = &c;
        break;
      }
    }
    CHECK(target != nullptr);
    return crop_round_rect(full_img, target->rect, radius, out_dir / (std::string(id) + ".png"));
  };

  // 1. nam-amp & 2. dual-cab (from Rhythm 1 Massive Djent preset)
  {
    bridge.load_master(0);
    auto& s = bridge.snap_mut();
    s.all_fx_temp_bypass = false;
    const int amp_i = s.chain.find_first_index(rt_amp::dsp::ModuleType::kAmp);
    const int cab_i = s.chain.find_first_index(rt_amp::dsp::ModuleType::kCab);
    CHECK(amp_i >= 0 && cab_i >= 0);
    s.chain.slots[static_cast<size_t>(amp_i)].enabled = true;
    s.chain.slots[static_cast<size_t>(cab_i)].enabled = true;
    s.chain.slots[static_cast<size_t>(cab_i)].toggles[0] = true;  // Align
    s.chain.slots[static_cast<size_t>(cab_i)].toggles[2] = true;  // Cab B on
    if (!render_slot(s.chain.slots[static_cast<size_t>(amp_i)].uid, 11.0f, "nam-amp")) return false;
    if (!render_slot(s.chain.slots[static_cast<size_t>(cab_i)].uid, 11.0f, "dual-cab")) return false;

    // 3. tight-drive (staged cleanly as DSP Green 808)
    reset_core_only();
    const int32_t drv_uid = bridge.add_chain_module(rt_amp::dsp::ModuleType::kDrive, 0);
    const int new_drv_i = bridge.snap_mut().chain.find_index_by_uid(drv_uid);
    CHECK(new_drv_i >= 0);
    auto& dst_drv = bridge.snap_mut().chain.slots[static_cast<size_t>(new_drv_i)];
    dst_drv.mode = 0;  // Green 808
    dst_drv.seg = 0;   // DSP
    dst_drv.params[rt_amp::dsp::slot_param::kDriveAmount] = 16.0;
    dst_drv.params[rt_amp::dsp::slot_param::kDriveTone] = 62.0;
    dst_drv.params[rt_amp::dsp::slot_param::kDriveAttack] = 40.0;
    dst_drv.params[rt_amp::dsp::slot_param::kDriveBrightDb] = 0.0;
    dst_drv.params[rt_amp::dsp::slot_param::kDriveLevelDb] = 1.5;
    dst_drv.enabled = true;
    if (!render_slot(drv_uid, rt_amp::ui::kPedalRadius, "tight-drive")) return false;
  }

  // 4. noise-gate (4-Cable Gate popover)
  {
    bridge.load_master(0);
    bridge.set_param_direct(rt_amp::kParamGateEnable, 1.0);
    bridge.set_param_direct(rt_amp::kParamGateResponse, 1.0);  // Tight
    bridge.snap_mut().gate_gr_db = 14.0f;
    ui.sync_from_bridge();
    ui.open_gate_popover();
    ui.compute_layout_only();
    BLImage full_img(px_w, px_h, BL_FORMAT_PRGB32);
    ui.render(full_img, kScale);
    CHECK(!ui.layout().gate_popover_rect.empty());
    if (!crop_round_rect(full_img, ui.layout().gate_popover_rect, rt_amp::ui::kPopRadius,
                         out_dir / "noise-gate.png"))
      return false;
    ui.on_key_down(27u, 0u);  // close popover
  }

  // 5. external-vst (FabFilter Pro-C 2 VST3 with 3 Quick Knobs)
  {
    reset_core_only();
    auto& s = bridge.snap_mut();
    s.is_standalone = true;
    s.ext_fx_catalog = {
        {rt_amp::extfx::ExternalPluginFormat::kVst3, "FabFilter Pro-C 2", "FabFilter", "UID_FF_C2",
         "/Library/Audio/Plug-Ins/VST3/FabFilter Pro-C 2.vst3", "Dynamics", "2.18", 0},
    };
    bridge.mock_ext_params = {
        {1u, "Threshold", "dB", 0.45},
        {2u, "Ratio", ":1", 0.35},
        {3u, "Attack", "ms", 0.25},
        {4u, "Release", "ms", 0.40},
    };
    const int32_t ext_uid = bridge.add_chain_module(rt_amp::dsp::ModuleType::kExternalFx, -1);
    CHECK(ext_uid > 0);
    const int ext_idx = s.chain.find_index_by_uid(ext_uid);
    CHECK(ext_idx >= 0);
    const uint8_t inst = s.chain.slots[static_cast<size_t>(ext_idx)].inst_idx;
    CHECK(bridge.load_external_plugin(ext_uid, s.ext_fx_catalog[0]));
    auto& meta = s.ext_fx_meta[inst];
    meta.latency_samples = 62u;  // ~1.3 ms PDC at 48 kHz
    meta.quick_knobs[0] = {true, 1u, "Threshold", 0.62, "-18.0 dB"};
    meta.quick_knobs[1] = {true, 2u, "Ratio", 0.40, "4.0:1"};
    meta.quick_knobs[2] = {true, 3u, "Attack", 0.28, "2.5 ms"};
    meta.quick_knobs[3] = {};
    auto& esl = s.chain.slots[static_cast<size_t>(ext_idx)];
    esl.enabled = true;
    esl.params[rt_amp::dsp::slot_param::kExtFxQuick0] = 62.0;
    esl.params[rt_amp::dsp::slot_param::kExtFxQuick1] = 40.0;
    esl.params[rt_amp::dsp::slot_param::kExtFxQuick2] = 28.0;
    if (!render_slot(ext_uid, rt_amp::ui::kCabRadius, "external-vst")) return false;
  }

  // 6..21: Remaining 16 FX pedals
  struct FxSpec {
    const char* id;
    rt_amp::dsp::ModuleType type;
    bool pre_amp;
  };
  const FxSpec kFxSpecs[] = {
      {"auto-wah", rt_amp::dsp::ModuleType::kAutoWah, true},
      {"bass-driver", rt_amp::dsp::ModuleType::kBassDriver, true},
      {"chorus", rt_amp::dsp::ModuleType::kChorus, false},
      {"comp", rt_amp::dsp::ModuleType::kComp, true},
      {"flanger", rt_amp::dsp::ModuleType::kFlanger, false},
      {"fuzz", rt_amp::dsp::ModuleType::kFuzz, true},
      {"graphic-eq", rt_amp::dsp::ModuleType::kEq, false},
      {"guitar-synth", rt_amp::dsp::ModuleType::kSynth, true},
      {"lofi-tape", rt_amp::dsp::ModuleType::kTape, false},
      {"multiband-drive", rt_amp::dsp::ModuleType::kMultibandDrive, true},
      {"nam-pedal", rt_amp::dsp::ModuleType::kNamPedal, true},
      {"octaver", rt_amp::dsp::ModuleType::kOctaver, true},
      {"phaser", rt_amp::dsp::ModuleType::kPhaser, true},
      {"spaceverb", rt_amp::dsp::ModuleType::kReverb, false},
      {"stereo-delay", rt_amp::dsp::ModuleType::kDelay, false},
      {"stereo-widener", rt_amp::dsp::ModuleType::kWidener, false},
      {"tremolo", rt_amp::dsp::ModuleType::kTremolo, false},
      {"utility", rt_amp::dsp::ModuleType::kUtility, false},
  };

  for (const auto& fx : kFxSpecs) {
    reset_core_only();
    const int32_t uid = bridge.add_chain_module(fx.type, fx.pre_amp ? 0 : -1);
    CHECK(uid > 0);
    auto& s = bridge.snap_mut();
    const int idx = s.chain.find_index_by_uid(uid);
    CHECK(idx >= 0);
    auto& sl = s.chain.slots[static_cast<size_t>(idx)];
    sl.enabled = true;

    if (fx.type == rt_amp::dsp::ModuleType::kNamPedal) {
      bridge.set_slot_custom_nam(uid, "/Users/test/NAMs/5150_Red.nam");
    } else if (fx.type == rt_amp::dsp::ModuleType::kEq) {
      sl.params[rt_amp::dsp::slot_param::kEqChugAmount] = 58.0;
      sl.params[rt_amp::dsp::slot_param::kEqLevelDb] = 0.5;
    } else if (fx.type == rt_amp::dsp::ModuleType::kMultibandDrive) {
      sl.seg = 2;  // 3B mode
      sl.params[rt_amp::dsp::slot_param::kMbDriveXover1Hz] = 145.0;
      sl.params[rt_amp::dsp::slot_param::kMbDriveXover2Hz] = 904.0;
      sl.params[rt_amp::dsp::slot_param::kMbDriveB1Drive] = 24.0;
      sl.params[rt_amp::dsp::slot_param::kMbDriveB2Drive] = 64.0;
      sl.params[rt_amp::dsp::slot_param::kMbDriveB2Mode] = 2.0;  // Tanh
      sl.params[rt_amp::dsp::slot_param::kMbDriveB2Bias] = -0.06;
      sl.params[rt_amp::dsp::slot_param::kMbDriveB2OutDb] = 1.5;
      sl.params[rt_amp::dsp::slot_param::kMbDriveB3Drive] = 42.0;
    }

    if (!render_slot(uid, rt_amp::ui::kPedalRadius, fx.id)) return false;
  }

  fs::remove_all(temp_presets, ec);
  std::printf("Successfully exported all 23 website pedal renders to %s\n", out_dir.string().c_str());
  return true;
}

int main(int argc, char** argv) {
  if (argc >= 3 && std::string_view(argv[1]) == "--export-amp-color-audit") {
    std::error_code ec;
    const fs::path out_dir(argv[2]);
    fs::create_directories(out_dir, ec);
    const fs::path temp_presets = out_dir / "_tmp_presets";
    fs::remove_all(temp_presets, ec);
    MockUiBridge bridge(temp_presets);
    rt_amp::ui::UiRenderer ui(&bridge);
    bridge.load_master(0);
    ui.sync_from_bridge();

    const auto find_amp_slot = [&]() -> rt_amp::dsp::ChainSlotState* {
      for (uint8_t i = 0; i < bridge.snap_.chain.count; ++i) {
        if (bridge.snap_.chain.slots[i].type == rt_amp::dsp::ModuleType::kAmp) {
          return &bridge.snap_.chain.slots[i];
        }
      }
      return nullptr;
    };
    auto* amp = find_amp_slot();
    if (!amp) {
      std::fprintf(stderr, "Missing amp slot\n");
      return 1;
    }
    const int32_t amp_uid = amp->uid;

    // 1. Render all 5 Auto tone categories + Graphite Neutral + Bypassed
    struct ToneCase {
      const char* file;
      const char* preset_id;
      const char* preset_name;
      const char* folder;
      const char* tag;
      int amp_idx;
      uint8_t color_idx;
      bool enabled;
      bool custom_nam;
    };
    const ToneCase cases[] = {
        {"01_auto_dist.png", "factory:dist_5153", "5153 Natural Amp Wall", "Distortion", "high", 1, 0u, true, false},
        {"02_auto_crunch.png", "factory:crunch_citrus", "Citrus Vintage Grit", "Crunch", "amber", 8, 0u, true, false},
        {"03_auto_lead.png", "factory:lead_solo", "Liquid Singing Lead", "Lead", "lead", 12, 0u, true, false},
        {"04_auto_clean.png", "factory:clean_deluxe", "Crystal Studio Clean", "Clean", "emerald", 17, 0u, true, false},
        {"05_auto_special.png", "factory:special_cloud", "Velvet Cloud Special", "Special", "special", 19, 0u, true, false},
        {"06_blank_t3k_graphite.png", "blank", "Custom T3K Capture", "Clean", "blank", 1, 0u, true, true},
        {"07_manual_plum_on_dist.png", "factory:dist_5153", "5153 Natural Amp Wall", "Distortion", "high", 1, 5u, true, false},
        {"08_bypassed_dist.png", "factory:dist_5153", "5153 Natural Amp Wall", "Distortion", "high", 1, 0u, false, false},
    };
    for (const auto& tc : cases) {
      bridge.snap_.active_preset_id = tc.preset_id;
      bridge.snap_.active_preset_name = tc.preset_name;
      bridge.snap_.active_preset_folder = tc.folder;
      bridge.snap_.active_preset_tag = tc.tag;
      bridge.snap_.custom_amp_nam_name = tc.custom_nam ? "Boutique Tube NAM" : "";
      bridge.snap_.custom_amp_nam_path = tc.custom_nam ? "/custom/boutique.nam" : "";
      amp = find_amp_slot();
      amp->asset_idx = tc.amp_idx;
      amp->color_idx = tc.color_idx;
      amp->enabled = tc.enabled;
      ui.sync_from_bridge();
      ui.compute_layout_only();
      if (!render_png(ui, out_dir / tc.file)) return 1;
    }

    // 2. Test right-click on Amp Head -> Amp Color -> pick Emerald -> Undo restores Auto
    bridge.snap_.active_preset_id = "factory:dist_5153";
    bridge.snap_.active_preset_name = "5153 Natural Amp Wall";
    bridge.snap_.active_preset_folder = "Distortion";
    bridge.snap_.active_preset_tag = "high";
    bridge.snap_.custom_amp_nam_name.clear();
    bridge.snap_.custom_amp_nam_path.clear();
    amp = find_amp_slot();
    amp->asset_idx = 1;
    amp->color_idx = 0u;
    amp->enabled = true;
    ui.sync_from_bridge();
    ui.compute_layout_only();

    // Right-click Amp rail tile
    const rt_amp::ui::UiLayout::RailTileHit* amp_tile = nullptr;
    for (const auto& rt : ui.layout().rail_tiles) {
      if (rt.uid == amp_uid) {
        amp_tile = &rt;
        break;
      }
    }
    if (!amp_tile) {
      std::fprintf(stderr, "Amp rail tile not found\n");
      return 1;
    }
    ui.on_pointer_down(amp_tile->rect.x + amp_tile->rect.w * 0.5f,
                       amp_tile->rect.y + amp_tile->rect.h * 0.5f, 2u, 0u, 1.0);
    ui.compute_layout_only();
    if (!render_png(ui, out_dir / "09_amp_context_menu.png")) return 1;

    // Click "Amp Color ->" row (action_kind=5, item_index=16)
    const rt_amp::ui::UiMenuItemHit* color_row = nullptr;
    for (const auto& mi : ui.layout().menu_items) {
      if (mi.action_kind == 5 && mi.item_index == 16) {
        color_row = &mi;
        break;
      }
    }
    if (!color_row) {
      std::fprintf(stderr, "Amp Color -> row missing in amp context menu!\n");
      return 1;
    }
    ui.on_pointer_down(color_row->rect.x + color_row->rect.w * 0.5f,
                       color_row->rect.y + color_row->rect.h * 0.5f, 1u, 0u, 2.0);
    ui.compute_layout_only();
    if (!render_png(ui, out_dir / "10_amp_color_submenu.png")) return 1;

    // Click "Emerald (Crunch)" row (action_kind=32, item_index=4)
    const rt_amp::ui::UiMenuItemHit* emerald_row = nullptr;
    for (const auto& mi : ui.layout().menu_items) {
      if (mi.action_kind == 32 && mi.item_index == 4) {
        emerald_row = &mi;
        break;
      }
    }
    if (!emerald_row) {
      std::fprintf(stderr, "Emerald (Crunch) row missing in amp color submenu!\n");
      return 1;
    }
    ui.on_pointer_down(emerald_row->rect.x + emerald_row->rect.w * 0.5f,
                       emerald_row->rect.y + emerald_row->rect.h * 0.5f, 1u, 0u, 3.0);
    if (find_amp_slot()->color_idx != 4u) {
      std::fprintf(stderr, "Expected amp color_idx=4 after clicking Emerald, got %u\n",
                   static_cast<unsigned>(find_amp_slot()->color_idx));
      return 1;
    }
    // Cmd+Z undo should restore color_idx back to 0 (Auto)
    if (!ui.on_key_down('z', rt_amp::ui::kModCmd) || find_amp_slot()->color_idx != 0u) {
      std::fprintf(stderr, "Expected Cmd+Z to restore amp color_idx=0, got %u\n",
                   static_cast<unsigned>(find_amp_slot()->color_idx));
      return 1;
    }
    fs::remove_all(temp_presets, ec);
    std::printf("[PASS] Amp Tone Color Option A audit + interaction + undo!\n");
    return 0;
  }
  if (argc >= 3 && std::string_view(argv[1]) == "--export-website-pedals") {
    return export_website_pedals(fs::path(argv[2])) ? 0 : 1;
  }
  if (argc >= 3 && std::string_view(argv[1]) == "--export-v111-stress-audit") {
    std::error_code ec;
    const fs::path out_dir(argv[2]);
    fs::create_directories(out_dir, ec);
    const fs::path temp_presets = fs::temp_directory_path() / "rt_amp_v111_stress_audit";
    fs::remove_all(temp_presets, ec);
    MockUiBridge bridge(temp_presets);
    rt_amp::ui::UiRenderer ui(&bridge);
    bridge.load_master(0);
    bridge.add_chain_module(rt_amp::dsp::ModuleType::kRotary, -1);

    bridge.snap_.t3k_logged_in = true;
    bridge.snap_.t3k_username = "Alejandro";
    bridge.snap_.t3k_items.clear();
    for (int i = 0; i < 30; ++i) {
      rt_amp::assets::Tone3000ToneItem it{};
      it.id = "t3k-s-" + std::to_string(i + 1);
      it.title = "Boutique Tube Amp Capture #" + std::to_string(i + 1);
      it.creator = (i % 2 == 0) ? "amalgamaudio" : "ampspedalspickups";
      it.gear = (i % 4 == 0) ? "amp-cab" : ((i % 4 == 3) ? "pedal" : "amp");
      it.format = "nam";
      it.is_a2 = (i % 3 == 0);
      it.is_favorited = (i == 0 || i == 4);
      it.downloads_count = 1800 + i * 412;
      it.models_count = (i == 2) ? 3 : ((i % 3 == 0) ? 5 : 1);
      if (i == 2) {
        it.models = {
            {"m1", "Clean Channel Bright", "", "nam", "1", "standard", 0},
            {"m2", "Edge of Breakup", "", "nam", "1", "standard", 0},
            {"m3", "Cranked Vintage Lead", "", "nam", "1", "standard", 0},
        };
        it.tags = {"Clean", "Vintage", "Boutique", "70s"};
      }
      bridge.snap_.t3k_items.push_back(std::move(it));
    }
    bridge.snap_.t3k_items_revision = 77u;
    bridge.snap_.t3k_selected_tone_id = "t3k-s-3";
    bridge.snap_.t3k_active_model_id = "m2";
    bridge.snap_.community_logged_in = true;
    bridge.snap_.community_handle = "alejandro";
    bridge.snap_.community_items.clear();
    for (int i = 0; i < 12; ++i) {
      rt_amp::assets::CommunityRigItem cr{};
      cr.id = "cr-" + std::to_string(i + 1);
      cr.slug = "cr-" + std::to_string(i + 1);
      cr.title = "Studio Clean & Ambient Rig #" + std::to_string(i + 1);
      cr.category = (i % 5 == 0) ? "clean" : ((i % 5 == 1) ? "dist" : "crunch");
      cr.author.id = "u1";
      cr.author.handle = "alejandro";
      cr.author.display_name = "Alejandro";
      cr.downloads_count = 300 + i * 45;
      cr.favorites_count = 60 + i * 9;
      bridge.snap_.community_items.push_back(std::move(cr));
    }
    bridge.snap_.community_items_revision = 5u;
    bridge.snap_.community_total = 12;
    ui.sync_from_bridge();

    bool ok = true;
    // s01: Minimum logical window 1040x624 (equivalent to 780x468 physical at 75% auto-fit!)
    // plus raw 860x540 narrow logical edge test
    ui.set_viewport_size(1040.0f, 624.0f);
    ui.set_sidebar_open_for_test(true);
    ui.set_sidebar_width_for_test(259.0f);
    ui.set_sidebar_tab(rt_amp::ui::SidebarTab::kTone3000);
    ui.set_t3k_list_density_for_test(0);
    ui.compute_layout_only();
    ok = ok && render_png(ui, out_dir / "s01_default_1040x624_t3k_d0_selected_multi.png");

    // s02: Tight narrow logical 860x540 with sidebar open (stress test header/bottom/rail)
    ui.set_viewport_size(860.0f, 540.0f);
    ui.set_sidebar_tab(rt_amp::ui::SidebarTab::kPresets);
    ui.compute_layout_only();
    ok = ok && render_png(ui, out_dir / "s02_narrow_860x540_sidebar_open.png");

    // s03: Narrow 860x540 with Tone3000 Expanded!
    ui.set_sidebar_tab(rt_amp::ui::SidebarTab::kTone3000);
    ui.set_t3k_expanded_for_test(true);
    ui.set_t3k_grid_view_for_test(true);
    ui.compute_layout_only();
    ok = ok && render_png(ui, out_dir / "s03_narrow_860x540_t3k_expanded.png");

    // s04: Narrow 860x540 with Community Open!
    ui.set_t3k_expanded_for_test(false);
    bridge.snap_.community_open = true;
    bridge.snap_.community_view = 0;
    ui.sync_from_bridge();
    ui.set_community_ui_state_for_test(false, false, false);
    ui.compute_layout_only();
    ok = ok && render_png(ui, out_dir / "s04_narrow_860x540_community.png");

    // s05: Narrow 860x540 with Looper Open!
    bridge.snap_.community_open = false;
    bridge.snap_.looper_open = true;
    ui.sync_from_bridge();
    ui.set_sidebar_open_for_test(false);
    ui.compute_layout_only();
    ok = ok && render_png(ui, out_dir / "s05_narrow_860x540_looper.png");

    // s06: Tall 1040x940 Amp & Pedals vertical balance + scrubber
    bridge.snap_.looper_open = false;
    ui.sync_from_bridge();
    ui.set_viewport_size(1040.0f, 940.0f);
    ui.set_sidebar_open_for_test(true);
    ui.set_sidebar_tab(rt_amp::ui::SidebarTab::kPresets);
    ui.set_active_zone(rt_amp::ui::StageZone::kAmp);
    ui.compute_layout_only();
    ok = ok && render_png(ui, out_dir / "s06_tall_1040x940_amp.png");

    // s07: Ultrawide 2200x1050 full continuous chain (sidebar closed, entire chain fits!)
    ui.set_viewport_size(2200.0f, 1050.0f);
    ui.set_sidebar_open_for_test(false);
    ui.set_active_zone(rt_amp::ui::StageZone::kAmp);
    ui.compute_layout_only();
    ok = ok && render_png(ui, out_dir / "s07_ultrawide_2200x1050_full_chain.png");

    // s08: Ultrawide 2200x1050 max sidebar 480px on Modules tab
    ui.set_sidebar_open_for_test(true);
    ui.set_sidebar_width_for_test(480.0f);
    ui.set_sidebar_tab(rt_amp::ui::SidebarTab::kModules);
    ui.compute_layout_only();
    ok = ok && render_png(ui, out_dir / "s08_ultrawide_sidebar_480_modules.png");

    // s09: Ultrawide 2200x1050 max sidebar 480px on Tone3000 Standard List (d=2) + Tags expanded!
    ui.set_sidebar_tab(rt_amp::ui::SidebarTab::kTone3000);
    ui.set_t3k_grid_view_for_test(false);
    ui.set_t3k_list_density_for_test(2);
    ui.compute_layout_only();
    if (!ui.layout().t3k_tags_toggle_btn.empty()) {
      const auto tb = ui.layout().t3k_tags_toggle_btn;
      ui.on_pointer_down(tb.x + tb.w * 0.5f, tb.y + tb.h * 0.5f, 1u, 0u, 2.0);
      ui.on_pointer_up(tb.x + tb.w * 0.5f, tb.y + tb.h * 0.5f, 1u, 0u);
    }
    ui.compute_layout_only();
    ok = ok && render_png(ui, out_dir / "s09_ultrawide_sidebar_480_t3k_d2_tags_exp.png");
    // collapse tags back
    if (!ui.layout().t3k_tags_toggle_btn.empty()) {
      const auto tb = ui.layout().t3k_tags_toggle_btn;
      ui.on_pointer_down(tb.x + tb.w * 0.5f, tb.y + tb.h * 0.5f, 1u, 0u, 3.0);
      ui.on_pointer_up(tb.x + tb.w * 0.5f, tb.y + tb.h * 0.5f, 1u, 0u);
    }

    // s10: Ultrawide 2200x1050 Tone3000 Expanded 8-col Grid
    ui.set_t3k_expanded_for_test(true);
    ui.set_t3k_grid_view_for_test(true);
    ui.set_t3k_exp_grid_cols_for_test(8);
    ui.compute_layout_only();
    ok = ok && render_png(ui, out_dir / "s10_ultrawide_t3k_exp_8col.png");

    // s11: Wide 1600x880 Dual Rig Mixer + Dual Rail
    ui.set_t3k_expanded_for_test(false);
    ui.set_viewport_size(1600.0f, 880.0f);
    ui.set_sidebar_width_for_test(259.0f);
    bridge.set_dual_enabled(true);
    ui.sync_from_bridge();
    ui.set_active_zone(rt_amp::ui::StageZone::kMix);
    ui.compute_layout_only();
    ok = ok && render_png(ui, out_dir / "s11_wide_1600x880_dual_mixer.png");

    // s12: Wide 1600x880 Tuner Popover anchored cleanly
    bridge.set_dual_enabled(false);
    ui.sync_from_bridge();
    ui.set_active_zone(rt_amp::ui::StageZone::kAmp);
    ui.compute_layout_only();
    const auto tbtn = ui.layout().util_tuner_btn;
    ui.on_pointer_down(tbtn.x + tbtn.w * 0.5f, tbtn.y + tbtn.h * 0.5f, 1u, 0u, 4.0);
    ui.on_pointer_up(tbtn.x + tbtn.w * 0.5f, tbtn.y + tbtn.h * 0.5f, 1u, 0u);
    ui.compute_layout_only();
    ok = ok && render_png(ui, out_dir / "s12_wide_1600x880_tuner_popover.png");

    fs::remove_all(temp_presets, ec);
    return ok ? 0 : 1;
  }
  if (argc >= 3 && std::string_view(argv[1]) == "--export-t3k-density-audit") {
    std::error_code ec;
    const fs::path out_dir(argv[2]);
    fs::create_directories(out_dir, ec);
    const fs::path temp_presets = fs::temp_directory_path() / "rt_amp_t3k_density_audit";
    fs::remove_all(temp_presets, ec);
    MockUiBridge bridge(temp_presets);
    rt_amp::ui::UiRenderer ui(&bridge);
    bridge.load_master(0);
    bridge.snap_.t3k_logged_in = true;
    bridge.snap_.t3k_username = "Alejandro";
    bridge.snap_.t3k_items.clear();
    static constexpr const char* kSampleTitles[8] = {
        "Marshall JTM-100 Black Flag 1967 - Crunch",
        "Fender Tweed Bassman 5F6A 1957 - Edge",
        "Marshall Silver Jubilee 2555 1987 - Drive",
        "Fender Super Reverb 1965 - Edge of Breakup",
        "Mesa Boogie Dual Rectifier Rev F - High Gain",
        "Friedman BE-100 Deluxe - BE Channel Drive",
        "Peavey 5150 Block Letter - Boosted High Gain",
        "Matchless HC-30 EF86 - Edge of Breakup",
    };
    for (int i = 0; i < 30; ++i) {
      rt_amp::assets::Tone3000ToneItem it{};
      it.id = "t3k-dens-" + std::to_string(i + 1);
      it.title = std::string(kSampleTitles[i % 8]) + " #" + std::to_string(i + 1);
      it.creator = (i % 2 == 0) ? "amalgamaudio" : "ampspedalspickups";
      it.gear = (i % 5 == 3) ? "pedal" : ((i % 3 == 0) ? "amp-cab" : "amp");
      it.format = "nam";
      it.is_a2 = (i % 4 == 0);
      it.is_favorited = (i == 1 || i == 6);
      it.downloads_count = 2400 + i * 731;
      it.favorites_count = 140 + i * 29;
      it.models_count = (i % 3 == 0) ? 9 : 1;
      bridge.snap_.t3k_items.push_back(std::move(it));
    }
    bridge.snap_.t3k_items_revision = 42u;
    bridge.snap_.t3k_selected_tone_id = "t3k-dens-3";
    ui.sync_from_bridge();

    bool ok = true;
    // 1. Wide sidebar (420px) on Presets tab - verify zero empty gap
    ui.set_viewport_size(1520.0f, 820.0f);
    ui.set_sidebar_open_for_test(true);
    ui.set_sidebar_width_for_test(420.0f);
    ui.set_sidebar_tab(rt_amp::ui::SidebarTab::kPresets);
    ui.compute_layout_only();
    ok = ok && render_png(ui, out_dir / "01_wide_sidebar_420_presets.png");

    // 2. Tone3000 Sidebar Ultra-Compact List (density=0) on tall window (1280x880) -> 20+ items!
    ui.set_viewport_size(1280.0f, 880.0f);
    ui.set_sidebar_width_for_test(280.0f);
    ui.set_sidebar_tab(rt_amp::ui::SidebarTab::kTone3000);
    ui.set_t3k_expanded_for_test(false);
    ui.set_t3k_grid_view_for_test(false);
    ui.set_t3k_list_density_for_test(0);
    ui.compute_layout_only();
    ok = ok && render_png(ui, out_dir / "02_t3k_sidebar_ultra_compact_20plus.png");

    // 3. Tone3000 Sidebar Compact Mini-Thumb List (density=1)
    ui.set_t3k_list_density_for_test(1);
    ui.compute_layout_only();
    ok = ok && render_png(ui, out_dir / "03_t3k_sidebar_compact_thumb.png");

    // 4. Tone3000 Wide Sidebar (420px) in 4-col Grid mode
    ui.set_viewport_size(1520.0f, 840.0f);
    ui.set_sidebar_width_for_test(420.0f);
    ui.set_t3k_grid_view_for_test(true);
    ui.set_t3k_sb_grid_cols_for_test(4);
    ui.compute_layout_only();
    ok = ok && render_png(ui, out_dir / "04_t3k_sidebar_wide_grid_4col.png");

    // 5. Tone3000 Expanded Grid at 7 columns on wide window (1520x860)
    ui.set_viewport_size(1520.0f, 860.0f);
    ui.set_t3k_expanded_for_test(true);
    ui.set_t3k_grid_view_for_test(true);
    ui.set_t3k_exp_grid_cols_for_test(7);
    ui.compute_layout_only();
    ok = ok && render_png(ui, out_dir / "05_t3k_expanded_grid_7col.png");

    // 6. Tone3000 Expanded Ultra-Compact List (density=0) with List Density Slider
    ui.set_t3k_grid_view_for_test(false);
    ui.set_t3k_list_density_for_test(0);
    ui.compute_layout_only();
    ok = ok && render_png(ui, out_dir / "06_t3k_expanded_list_ultra_compact.png");

    // 7. Right-click canvas menu ("Wheel Adjusts Knobs" not truncated)
    ui.set_t3k_expanded_for_test(false);
    ui.set_viewport_size(1280.0f, 780.0f);
    ui.set_sidebar_width_for_test(259.0f);
    ui.compute_layout_only();
    ui.on_pointer_down(640.0f, 360.0f, 3u, 0u, 10.0);
    ui.on_pointer_up(640.0f, 360.0f, 3u, 0u);
    ui.compute_layout_only();
    ok = ok && render_png(ui, out_dir / "07_board_context_menu.png");

    fs::remove_all(temp_presets, ec);
    return ok ? 0 : 1;
  }
  if (argc >= 3 && std::string_view(argv[1]) == "--export-reverb-overhaul") {
    std::error_code ec;
    const fs::path out_dir(argv[2]);
    fs::create_directories(out_dir, ec);
    const fs::path temp_presets = fs::temp_directory_path() / "rt_amp_reverb_snap_presets";
    fs::remove_all(temp_presets, ec);
    MockUiBridge bridge(temp_presets);
    rt_amp::ui::UiRenderer ui(&bridge);
    bridge.load_master(0);
    int32_t rev_uid = 0;
    for (uint8_t i = 0; i < bridge.snap_.chain.count; ++i) {
      if (bridge.snap_.chain.slots[i].type == rt_amp::dsp::ModuleType::kReverb) {
        rev_uid = bridge.snap_.chain.slots[i].uid;
        break;
      }
    }
    if (rev_uid == 0) {
      rev_uid = bridge.add_chain_module(rt_amp::dsp::ModuleType::kReverb, -1);
    }
    bridge.set_slot_enabled(rev_uid, true);
    bridge.set_slot_seg(rev_uid, 0);
    bridge.set_slot_mode(rev_uid, 4);  // Shimmer
    bridge.set_slot_param(rev_uid, rt_amp::dsp::slot_param::kReverbCharacter, 68.0);
    bridge.set_slot_param(rev_uid, rt_amp::dsp::slot_param::kReverbHiCutHz, 9500.0);
    ui.sync_from_bridge();
    ui.select_slot_uid(rev_uid);
    ui.set_active_zone(rt_amp::ui::StageZone::kPostFx);
    ui.set_sidebar_open_for_test(false);
    ui.compute_layout_only();
    bool ok = render_png(ui, out_dir / "reverb_dsp_shimmer_2x.png");

    // Spring (Drip knob)
    bridge.set_slot_mode(rev_uid, 3);
    bridge.set_slot_param(rev_uid, rt_amp::dsp::slot_param::kReverbCharacter, 75.0);
    ui.sync_from_bridge();
    ui.compute_layout_only();
    ok = ok && render_png(ui, out_dir / "reverb_dsp_spring_2x.png");

    // IR mode (4 knobs, IR pill, Freeze hidden)
    bridge.set_slot_seg(rev_uid, 1);
    bridge.snap_.custom_reverb_ir_name = "Large_Hall_Stereo.wav";
    ui.sync_from_bridge();
    ui.compute_layout_only();
    ok = ok && render_png(ui, out_dir / "reverb_ir_mode_2x.png");

    fs::remove_all(temp_presets, ec);
    return ok ? 0 : 1;
  }
  if (argc >= 3 && std::string_view(argv[1]) == "--export-delay-overhaul") {
    std::error_code ec;
    const fs::path out_dir(argv[2]);
    fs::create_directories(out_dir, ec);
    const fs::path temp_presets = fs::temp_directory_path() / "rt_amp_delay_snap_presets";
    fs::remove_all(temp_presets, ec);
    MockUiBridge bridge(temp_presets);
    rt_amp::ui::UiRenderer ui(&bridge);
    bridge.load_master(0);
    int32_t dly_uid = 0;
    int32_t rev_uid = 0;
    for (uint8_t i = 0; i < bridge.snap_.chain.count; ++i) {
      if (bridge.snap_.chain.slots[i].type == rt_amp::dsp::ModuleType::kDelay) {
        dly_uid = bridge.snap_.chain.slots[i].uid;
      } else if (bridge.snap_.chain.slots[i].type == rt_amp::dsp::ModuleType::kReverb) {
        rev_uid = bridge.snap_.chain.slots[i].uid;
      }
    }
    if (dly_uid == 0) dly_uid = bridge.add_chain_module(rt_amp::dsp::ModuleType::kDelay, -1);
    if (rev_uid == 0) rev_uid = bridge.add_chain_module(rt_amp::dsp::ModuleType::kReverb, -1);
    bridge.set_slot_enabled(dly_uid, true);
    bridge.set_slot_mode(dly_uid, 1);  // Tape (Wow knob)
    bridge.set_slot_param(dly_uid, rt_amp::dsp::slot_param::kDelayMod, 42.0);
    bridge.set_slot_toggle(dly_uid, 0, true);   // Sync
    bridge.set_slot_toggle(dly_uid, 1, true);   // Ping-Pong
    bridge.set_slot_toggle(dly_uid, 2, false);  // Duck OFF
    bridge.set_slot_enabled(rev_uid, true);
    ui.sync_from_bridge();
    ui.select_slot_uid(dly_uid);
    ui.set_active_zone(rt_amp::ui::StageZone::kPostFx);
    ui.set_sidebar_open_for_test(false);
    ui.compute_layout_only();
    bool ok = render_png(ui, out_dir / "delay_tape_2x.png");

    // Dual Tap mode + Duck toggle ON + Reverb IR card next to it
    bridge.set_slot_mode(dly_uid, 3);  // Dual Tap
    bridge.set_slot_param(dly_uid, rt_amp::dsp::slot_param::kDelayMod, 75.0);
    bridge.set_slot_toggle(dly_uid, 2, true);  // Duck ON
    bridge.set_slot_seg(rev_uid, 1);           // Reverb IR mode
    bridge.snap_.custom_reverb_ir_name = "Large_Hall_Stereo.wav";
    ui.sync_from_bridge();
    ui.compute_layout_only();
    ok = ok && render_png(ui, out_dir / "delay_dualtap_duck_2x.png");

    fs::remove_all(temp_presets, ec);
    return ok ? 0 : 1;
  }
  if (argc >= 3 && std::string_view(argv[1]) == "--export-responsive-audit") {
    std::error_code ec;
    const fs::path out_dir(argv[2]);
    fs::create_directories(out_dir, ec);
    const fs::path temp_presets = fs::temp_directory_path() / "rt_amp_responsive_audit_presets";
    fs::remove_all(temp_presets, ec);
    MockUiBridge bridge(temp_presets);
    rt_amp::ui::UiRenderer ui(&bridge);
    bridge.load_master(0);

    // Populate mock Tone3000 tones & Community items so lists/grids are genuinely full
    bridge.snap_.t3k_logged_in = true;
    bridge.snap_.t3k_username = "Alejandro";
    bridge.snap_.t3k_items.clear();
    for (int i = 0; i < 18; ++i) {
      rt_amp::assets::Tone3000ToneItem it{};
      it.id = "t3k-" + std::to_string(i + 1);
      it.title = "Boutique Tube Amp Capture #" + std::to_string(i + 1);
      it.creator = (i % 2 == 0) ? "VoLum" : "ToneLab";
      it.gear = "amp";
      it.format = "nam";
      it.downloads_count = 1200 + i * 137;
      it.favorites_count = 140 + i * 19;
      it.models_count = 3;
      bridge.snap_.t3k_items.push_back(std::move(it));
    }
    bridge.snap_.t3k_items_revision = 1;
    bridge.snap_.community_logged_in = true;
    bridge.snap_.community_handle = "alejandro";
    bridge.snap_.community_items.clear();
    for (int i = 0; i < 12; ++i) {
      rt_amp::assets::CommunityRigItem cr{};
      cr.id = "rig-" + std::to_string(i + 1);
      cr.slug = "rig-" + std::to_string(i + 1);
      cr.title = "Studio Clean & Ambient Rig #" + std::to_string(i + 1);
      cr.category = (i % 5 == 0) ? "clean" : ((i % 5 == 1) ? "dist" : ((i % 5 == 2) ? "crunch" : ((i % 5 == 3) ? "lead" : "special")));
      cr.author.id = "u1";
      cr.author.handle = "alejandro";
      cr.author.display_name = "Alejandro";
      cr.downloads_count = 420 + i * 53;
      cr.favorites_count = 88 + i * 11;
      bridge.snap_.community_items.push_back(std::move(cr));
    }
    bridge.snap_.community_items_revision = 1;
    bridge.snap_.community_total = 12;

    // 1. Wide 1520x780: 5 Post-FX pedals side-by-side + signal chain + responsive bottom bar
    bridge.add_chain_module(rt_amp::dsp::ModuleType::kRotary, -1);
    bridge.add_chain_module(rt_amp::dsp::ModuleType::kChorus, -1);
    ui.sync_from_bridge();
    ui.set_sidebar_open_for_test(true);
    ui.set_sidebar_tab(rt_amp::ui::SidebarTab::kPresets);
    ui.set_active_zone(rt_amp::ui::StageZone::kPostFx);
    ui.set_viewport_size(1520.0f, 780.0f);
    ui.compute_layout_only();
    bool ok = render_png(ui, out_dir / "01_wide_pedalboard_1520x780.png");
    // Verify Output panic button anchored near right edge (1520)
    ok = ok && (ui.layout().out_panic_btn.x > 1480.0f);
    ok = ok && (ui.layout().out_panic_btn.x + ui.layout().out_panic_btn.w <= 1520.0f);
    // Verify wide canvas fits all 5 Post-FX cards with NO overflow scroll arrows
    ok = ok && ui.layout().board_scroll_right_btn.empty();

    // 2. Tall 1080x880: Tone3000 sidebar shows way more than 5 amps vertically
    ui.set_sidebar_tab(rt_amp::ui::SidebarTab::kTone3000);
    ui.set_viewport_size(1080.0f, 880.0f);
    ui.compute_layout_only();
    ok = ok && render_png(ui, out_dir / "02_tall_t3k_sidebar_1080x880.png");
    const size_t tall_t3k_cards = ui.layout().t3k_cards.size();
    ok = ok && (tall_t3k_cards >= 8u);

    // 3. Wide 1540x840: Dual Chain + Amp Head
    bridge.set_dual_enabled(true);
    ui.sync_from_bridge();
    ui.set_sidebar_tab(rt_amp::ui::SidebarTab::kPresets);
    ui.set_active_zone(rt_amp::ui::StageZone::kAmp);
    ui.set_viewport_size(1540.0f, 840.0f);
    ui.compute_layout_only();
    ok = ok && render_png(ui, out_dir / "03_wide_dual_amp_1540x840.png");

    // 4. Wide 1540x840: Community Feed Grid (should dynamically expand to 5-6 columns!)
    bridge.set_dual_enabled(false);
    bridge.snap_.community_open = true;
    bridge.snap_.community_view = 0;
    ui.sync_from_bridge();
    ui.set_community_ui_state_for_test(false, false, false);
    ui.set_viewport_size(1540.0f, 840.0f);
    ui.compute_layout_only();
    ok = ok && render_png(ui, out_dir / "04_wide_community_grid_1540x840.png");

    // 5. Wide 1480x820: Looper Compact + Post FX
    bridge.snap_.community_open = false;
    bridge.snap_.looper_open = true;
    ui.sync_from_bridge();
    ui.set_active_zone(rt_amp::ui::StageZone::kPostFx);
    ui.set_viewport_size(1480.0f, 820.0f);
    ui.compute_layout_only();
    ok = ok && render_png(ui, out_dir / "05_wide_looper_1480x820.png");

    // 6. Wide 1440x780: Save Preset glass modal centered cleanly
    bridge.snap_.looper_open = false;
    ui.sync_from_bridge();
    ui.set_viewport_size(1440.0f, 780.0f);
    ui.compute_layout_only();
    const auto& sb = ui.layout().preset_save_btn;
    ui.on_pointer_down(sb.x + 12.0f, sb.y + 12.0f, 1u, 0u, 1.0);
    ui.on_pointer_up(sb.x + 12.0f, sb.y + 12.0f, 1u, 0u);
    ok = ok && render_png(ui, out_dir / "06_wide_save_modal_1440x780.png");

    // 7. Wide 1400x760: Brand menu -> UI Scale submenu
    ui.on_key_down(27u, 0u);
    ui.set_viewport_size(1400.0f, 760.0f);
    ui.compute_layout_only();
    const auto& bb = ui.layout().hdr_brand_btn;
    ui.on_pointer_down(bb.x + 12.0f, bb.y + 12.0f, 1u, 0u, 2.0);
    ui.on_pointer_up(bb.x + 12.0f, bb.y + 12.0f, 1u, 0u);
    ok = ok && render_png(ui, out_dir / "07_wide_brand_menu_1400x760.png");

    std::printf("Responsive audit %s (tall_t3k_cards=%zu, out_panic_x=%.1f)\n",
                ok ? "PASS" : "FAIL", tall_t3k_cards, ui.layout().out_panic_btn.x);
    fs::remove_all(temp_presets, ec);
    return ok ? 0 : 1;
  }
  if (argc >= 3 && std::string_view(argv[1]) == "--export-rotary-overhaul") {
    std::error_code ec;
    const fs::path out_dir(argv[2]);
    fs::create_directories(out_dir, ec);
    const fs::path temp_presets = fs::temp_directory_path() / "rt_amp_rotary_snap_presets";
    fs::remove_all(temp_presets, ec);
    MockUiBridge bridge(temp_presets);
    rt_amp::ui::UiRenderer ui(&bridge);
    bridge.load_master(0);

    // Build a clean Post-FX chain showcasing Rotary + Delay (Dual Tap) + Reverb (Cloud).
    int32_t rot_uid = bridge.add_chain_module(rt_amp::dsp::ModuleType::kRotary, -1);
    int32_t dly_uid = 0;
    int32_t rev_uid = 0;
    for (uint8_t i = 0; i < bridge.snap_.chain.count; ++i) {
      if (bridge.snap_.chain.slots[i].type == rt_amp::dsp::ModuleType::kDelay) {
        dly_uid = bridge.snap_.chain.slots[i].uid;
      } else if (bridge.snap_.chain.slots[i].type == rt_amp::dsp::ModuleType::kReverb) {
        rev_uid = bridge.snap_.chain.slots[i].uid;
      }
    }
    if (dly_uid == 0) dly_uid = bridge.add_chain_module(rt_amp::dsp::ModuleType::kDelay, -1);
    if (rev_uid == 0) rev_uid = bridge.add_chain_module(rt_amp::dsp::ModuleType::kReverb, -1);

    bridge.set_slot_enabled(rot_uid, true);
    bridge.set_slot_mode(rot_uid, 2);  // Stereo Wide
    bridge.set_slot_param(rot_uid, rt_amp::dsp::slot_param::kRotarySpeedHz, 6.0);
    bridge.set_slot_param(rot_uid, rt_amp::dsp::slot_param::kRotaryDrive, 24.0);
    bridge.set_slot_param(rot_uid, rt_amp::dsp::slot_param::kRotaryHorn, 58.0);
    bridge.set_slot_param(rot_uid, rt_amp::dsp::slot_param::kRotaryMix, 88.0);
    bridge.set_slot_toggle(rot_uid, 0, true);   // Fast ON for dramatic active look
    bridge.set_slot_toggle(rot_uid, 1, false);  // Brake OFF

    bridge.set_slot_enabled(dly_uid, true);
    bridge.set_slot_mode(dly_uid, 3);  // Dual Tap
    bridge.set_slot_param(dly_uid, rt_amp::dsp::slot_param::kDelayMix, 32.0);

    bridge.set_slot_enabled(rev_uid, true);
    bridge.set_slot_seg(rev_uid, 0);
    bridge.set_slot_mode(rev_uid, 2);  // Cloud
    bridge.set_slot_param(rev_uid, rt_amp::dsp::slot_param::kReverbMix, 42.0);
    bridge.set_slot_param(rev_uid, rt_amp::dsp::slot_param::kReverbCharacter, 68.0);

    ui.sync_from_bridge();
    ui.select_slot_uid(rot_uid);
    ui.set_active_zone(rt_amp::ui::StageZone::kPostFx);
    ui.set_sidebar_open_for_test(false);
    ui.compute_layout_only();
    bool ok = render_png(ui, out_dir / "rotary_stage_2x.png");

    // Sidebar open on Modules tab showing Rotary under Modulation.
    ui.set_sidebar_open_for_test(true);
    ui.set_sidebar_tab(rt_amp::ui::SidebarTab::kModules);
    ui.sync_from_bridge();
    ui.compute_layout_only();
    ok = ok && render_png(ui, out_dir / "rotary_modules_sidebar_2x.png");

    fs::remove_all(temp_presets, ec);
    return ok ? 0 : 1;
  }
  if (argc >= 3 && std::string_view(argv[1]) == "--export-bass-pedals") {
    std::error_code ec;
    const fs::path out_png(argv[2]);
    if (out_png.has_parent_path()) fs::create_directories(out_png.parent_path(), ec);
    const fs::path temp_presets = fs::temp_directory_path() / "rt_amp_bass_snap_presets";
    fs::remove_all(temp_presets, ec);
    MockUiBridge bridge(temp_presets);
    rt_amp::ui::UiRenderer ui(&bridge);
    bridge.load_master(0);
    // Remove existing pre-FX so Bass Driver and Multiband Drive sit side-by-side cleanly in Pre-FX
    while (true) {
      int pre_uid = 0;
      for (uint8_t i = 0; i < bridge.snap_.chain.count; ++i) {
        if (bridge.snap_.chain.slots[i].type == rt_amp::dsp::ModuleType::kAmp) break;
        pre_uid = bridge.snap_.chain.slots[i].uid;
      }
      if (pre_uid == 0) break;
      bridge.remove_chain_module(pre_uid);
    }
    const int32_t bd_uid = bridge.add_chain_module(rt_amp::dsp::ModuleType::kBassDriver, 0);
    const int32_t mb_uid = bridge.add_chain_module(rt_amp::dsp::ModuleType::kMultibandDrive, 1);
    bridge.set_slot_seg(mb_uid, 2);  // 3B mode
    bridge.set_slot_param(mb_uid, rt_amp::dsp::slot_param::kMbDriveXover1Hz, 145.0);
    bridge.set_slot_param(mb_uid, rt_amp::dsp::slot_param::kMbDriveXover2Hz, 904.0);
    bridge.set_slot_param(mb_uid, rt_amp::dsp::slot_param::kMbDriveB1Drive, 24.0);
    bridge.set_slot_param(mb_uid, rt_amp::dsp::slot_param::kMbDriveB2Drive, 64.0);
    bridge.set_slot_param(mb_uid, rt_amp::dsp::slot_param::kMbDriveB2Mode, 2.0);  // Tanh
    bridge.set_slot_param(mb_uid, rt_amp::dsp::slot_param::kMbDriveB2Bias, -0.06);
    bridge.set_slot_param(mb_uid, rt_amp::dsp::slot_param::kMbDriveB2OutDb, 1.5);
    bridge.set_slot_param(mb_uid, rt_amp::dsp::slot_param::kMbDriveB3Drive, 42.0);
    ui.sync_from_bridge();
    ui.set_sidebar_tab(rt_amp::ui::SidebarTab::kModules);
    ui.select_slot_uid(bd_uid);
    // Click Mid tab on Multiband Drive so Mid band is active in the snapshot
    ui.compute_layout_only();
    for (const auto& c : ui.layout().visible_cards) {
      if (c.slot_uid == mb_uid) {
        const auto& mid_tab = c.mb_band_tab_rects[1];
        ui.on_pointer_down(mid_tab.x + mid_tab.w * 0.5f, mid_tab.y + mid_tab.h * 0.5f, 1u, 0u, 1.0);
        ui.on_pointer_up(mid_tab.x + mid_tab.w * 0.5f, mid_tab.y + mid_tab.h * 0.5f, 1u, 0u);
        break;
      }
    }
    const bool ok = render_png(ui, out_png);
    fs::remove_all(temp_presets, ec);
    return ok ? 0 : 1;
  }
  const char* env_dir = std::getenv("RT_AMP_SNAPSHOT_DIR");
  if (const char* undo_only = std::getenv("RT_AMP_UNDO_ONLY"); undo_only && *undo_only) {
    const fs::path base = (env_dir && *env_dir) ? fs::path(env_dir) : (fs::temp_directory_path() / "rt_amp_undo_test");
    std::error_code ec;
    fs::create_directories(base, ec);
    return verify_full_rig_undo_redo(base) ? 0 : 1;
  }
  const fs::path out_dir =
      (env_dir && *env_dir)
          ? fs::path(env_dir)
          : fs::path("/Volumes/OTIS/Claude Outputs/Reapertips/RT Amp/ui_snapshots_v09");

  std::error_code ec;
  fs::create_directories(out_dir, ec);
  if (ec) {
    std::fprintf(stderr, "FAIL: cannot create snapshot dir %s\n", out_dir.string().c_str());
    return 1;
  }

  const fs::path temp_presets = fs::temp_directory_path() / "rt_amp_v08_ui_snap_presets";
  fs::remove_all(temp_presets, ec);

  MockUiBridge bridge(temp_presets);
  rt_amp::ui::UiRenderer ui(&bridge);

  if (!verify_layout_c_invariants(ui)) return 1;
  if (!verify_v08_interactions(ui, bridge)) return 1;

  auto find_uid = [&](rt_amp::dsp::ModuleType t) -> int32_t {
    for (uint8_t i = 0; i < ui.snapshot().chain.count; ++i) {
      if (ui.snapshot().chain.slots[i].type == t) return ui.snapshot().chain.slots[i].uid;
    }
    return 0;
  };

  // Populate realistic meter + gate telemetry for clear visual verification
  auto set_preview_meters = [&](float in_pk, float out_pk, float gate_gr) {
    bridge.snap_.in_peak_l = in_pk;
    bridge.snap_.in_peak_r = in_pk;
    bridge.snap_.out_peak_l = out_pk;
    bridge.snap_.out_peak_r = out_pk;
    bridge.snap_.gate_gr_db = gate_gr;
  };

  // 1. v08_layout_c_amp_2x.png — Core Layout C shell with Amp selected
  bridge.load_master(0);
  set_preview_meters(0.275f, 0.331f, 0.0f);
  ui.sync_from_bridge();
  ui.set_sidebar_tab(rt_amp::ui::SidebarTab::kPresets);
  ui.select_slot_uid(find_uid(rt_amp::dsp::ModuleType::kAmp));
  if (!render_png(ui, out_dir / "v08_layout_c_amp_2x.png")) return 1;

  // 2. v08_sidebar_spotlight_amp_2x.png — Amp Spotlight + scrim over canvas
  ui.open_spotlight(rt_amp::ui::SpotlightTarget::kAmpModel, find_uid(rt_amp::dsp::ModuleType::kAmp));
  ui.finish_spotlight_anim_for_test();
  if (!render_png(ui, out_dir / "v08_sidebar_spotlight_amp_2x.png")) return 1;
  ui.close_spotlight();

  // 3. v08_sidebar_modules_2x.png — Modules tab active showing 2-col grid + N / 8 FX footer
  ui.set_sidebar_tab(rt_amp::ui::SidebarTab::kModules);
  if (!render_png(ui, out_dir / "v08_sidebar_modules_2x.png")) return 1;
  ui.set_sidebar_tab(rt_amp::ui::SidebarTab::kPresets);

  // 4. v08_rail_overflow_carousel_2x.png — 8 FX slots + Core overflowing rail (< > + fades)
  bridge.load_master(16);  // Special preset starts with 5 FX, add 3 more to hit 8 FX
  bridge.add_chain_module(rt_amp::dsp::ModuleType::kFuzz, 0);
  bridge.add_chain_module(rt_amp::dsp::ModuleType::kAutoWah, 1);
  bridge.add_chain_module(rt_amp::dsp::ModuleType::kEq, 8);
  ui.sync_from_bridge();
  ui.select_slot_uid(find_uid(rt_amp::dsp::ModuleType::kAmp));
  ui.set_rail_scroll(84.0f);
  if (!render_png(ui, out_dir / "v08_rail_overflow_carousel_2x.png")) return 1;
  ui.set_rail_scroll(0.0f);

  // 5. v08_eq_b_2x.png — Approved EQ-B 6-Band EQ + 7th Level + square fills + light beveled caps
  const int32_t eq_uid = find_uid(rt_amp::dsp::ModuleType::kEq);
  for (size_t b = 0; b < 6; ++b) {
    bridge.set_slot_param(eq_uid, b, rt_amp::dsp::GraphicEq::kCurveGainsDb[1][b]);
  }
  bridge.set_slot_param(eq_uid, rt_amp::dsp::slot_param::kEqLevelDb, 0.5);
  ui.sync_from_bridge();
  ui.select_slot_uid(eq_uid);
  if (!render_png(ui, out_dir / "v08_eq_b_2x.png")) return 1;

  // 6. v08_gate_popover_2x.png — Upward 4-Cable Gate popover + simulated -18 dB calm blue GR meter
  bridge.load_master(0);
  set_preview_meters(0.275f, 0.331f, 18.0f);
  ui.sync_from_bridge();
  ui.select_slot_uid(find_uid(rt_amp::dsp::ModuleType::kAmp));
  ui.open_gate_popover();
  if (!render_png(ui, out_dir / "v08_gate_popover_2x.png")) return 1;
  ui.on_key_down(27u, 0u);

  // 7. v08_modules_creative_2x.png — AutoSwell studio card with live TRIG meter
  bridge.load_master(16);  // [SPECIAL] Shimmer Tape Cloud
  set_preview_meters(0.275f, 0.331f, 0.0f);
  bridge.snap_.swell_env_norm.fill(0.68f);
  bridge.snap_.swell_thresh_norm.fill(0.58f);
  bridge.snap_.swell_open.fill(true);
  ui.sync_from_bridge();
  ui.select_slot_uid(find_uid(rt_amp::dsp::ModuleType::kChorus));
  if (!render_png(ui, out_dir / "v08_modules_creative_2x.png")) return 1;

  // 8. v08_cab_single_ir_2x.png — + New Blank clean Single-IR DualCab view
  bridge.load_new_blank_rig();
  set_preview_meters(0.275f, 0.331f, 0.0f);
  ui.sync_from_bridge();
  ui.select_slot_uid(find_uid(rt_amp::dsp::ModuleType::kCab));
  if (!render_png(ui, out_dir / "v08_cab_single_ir_2x.png")) return 1;

  // 9. v08_drive_5knob_2x.png — 5-in-a-row boutique DSP Drive card (68px knobs)
  bridge.load_master(0);
  ui.sync_from_bridge();
  ui.select_slot_uid(find_uid(rt_amp::dsp::ModuleType::kDrive));
  if (!render_png(ui, out_dir / "v08_drive_5knob_2x.png")) return 1;

  // 10. v08_comp_gr_2x.png — Comp studio card with DSP badge + Smooth/Snappy + inverted GR meter
  bridge.snap_.comp_slot_gr_linear.fill(0.616f);  // -4.2 dB
  ui.sync_from_bridge();
  ui.select_slot_uid(find_uid(rt_amp::dsp::ModuleType::kComp));
  if (!render_png(ui, out_dir / "v08_comp_gr_2x.png")) return 1;

  // 11. v08_filter_dist_legacy_2x.png — Dist filter active showing factory + legacy Studio & Modern Metal presets
  {
    const fs::path root = bridge.pm_.root_dir();
    auto write_leg = [&](const std::string& rel, const nlohmann::json& j) {
      const fs::path p = root / rel;
      fs::create_directories(p.parent_path(), ec);
      std::ofstream out(p, std::ios::trunc);
      out << j.dump(2) << '\n';
    };
    write_leg("Studio/Studio High Gain.rtamp",
              {{"preset_meta", {{"name", "Studio High Gain"}, {"folder", "Studio"}, {"tag", "high"}}},
               {"params", {{"37", 1.0}}}});
    write_leg("Modern Metal/MM - Distortion.rtamp",
              {{"active_preset_name", "MM - Distortion"},
               {"active_preset_folder", "Modern Metal"},
               {"active_preset_tag", "high"},
               {"params", {{"37", 3.0}}}});
    write_leg("Curated/Curated Grit.rtamp",
              {{"preset_meta", {{"name", "Curated Grit"}, {"folder", "Curated"}, {"tag", "amber"}}},
               {"params", {{"37", 8.0}}}});
    bridge.pm_.rescan();
    ++bridge.rev_;
    bridge.load_master(0);
    ui.sync_from_bridge();
    ui.select_slot_uid(find_uid(rt_amp::dsp::ModuleType::kAmp));
    ui.set_sidebar_section_expanded("Distortion", true);
    ui.set_sidebar_section_expanded("Studio", true);
    ui.compute_layout_only();
    if (!render_png(ui, out_dir / "v08_filter_dist_legacy_2x.png")) return 1;
    ui.set_sidebar_section_expanded("Distortion", false);
    ui.set_sidebar_section_expanded("Studio", false);
    fs::remove_all(root / "Studio", ec);
    fs::remove_all(root / "Modern Metal", ec);
    fs::remove_all(root / "Curated", ec);
    bridge.pm_.rescan();
    ++bridge.rev_;
    ui.sync_from_bridge();
  }

  // 12 & 13. Full 2x QA contact sheets covering all remaining 12 module card views
  auto render_card_crop = [&](rt_amp::ui::UiRenderer& r, BLImage& dst_sheet, int col, int row) {
    BLImage full(rt_amp::ui::kWinWidth * 2, rt_amp::ui::kWinHeight * 2, BL_FORMAT_PRGB32);
    r.render(full, 2.0f);
    // Crop strictly inside editor card band (y=86+38..86+428) so top-right TipRig mark stays excluded
    const BLRectI src_area(static_cast<int>((rt_amp::ui::kSidebarDefaultW + 40.0f) * 2.0f),
                           static_cast<int>((86.0f + 38.0f) * 2.0f),
                           1328, 780);
    BLContext sctx(dst_sheet);
    sctx.blit_image(BLPointI(col * 1328, row * 780), full, src_area);
    sctx.end();
  };

  {
    BLImage sheet1(1328 * 2, 780 * 3, BL_FORMAT_PRGB32);
    {
      BLContext c(sheet1);
      c.fill_all(BLRgba32(0xFF1C1B1Au));
      c.end();
    }
    // Delay, Reverb, Chorus (on preset 16) + fresh Phaser, Flanger, Tremolo
    bridge.load_master(16);
    set_preview_meters(0.275f, 0.331f, 0.0f);
    ui.sync_from_bridge();
    ui.select_slot_uid(find_uid(rt_amp::dsp::ModuleType::kDelay));
    render_card_crop(ui, sheet1, 0, 0);
    ui.select_slot_uid(find_uid(rt_amp::dsp::ModuleType::kReverb));
    render_card_crop(ui, sheet1, 1, 0);
    ui.select_slot_uid(find_uid(rt_amp::dsp::ModuleType::kChorus));
    render_card_crop(ui, sheet1, 0, 1);

    bridge.load_new_blank_rig();
    const int32_t ph_uid = bridge.add_chain_module(rt_amp::dsp::ModuleType::kPhaser, 2);
    const int32_t fl_uid = bridge.add_chain_module(rt_amp::dsp::ModuleType::kFlanger, 3);
    const int32_t tr_uid = bridge.add_chain_module(rt_amp::dsp::ModuleType::kTremolo, 4);
    ui.sync_from_bridge();
    ui.select_slot_uid(ph_uid);
    render_card_crop(ui, sheet1, 1, 1);
    ui.select_slot_uid(fl_uid);
    render_card_crop(ui, sheet1, 0, 2);
    ui.select_slot_uid(tr_uid);
    render_card_crop(ui, sheet1, 1, 2);
    if (sheet1.write_to_file((out_dir / "v08_cards_time_mod_2x.png").string().c_str()) != BL_SUCCESS) {
      return 1;
    }
    std::printf("Wrote v08_cards_time_mod_2x.png (%dx%d)\n", sheet1.width(), sheet1.height());
  }

  {
    BLImage sheet2(1328 * 2, 780 * 3, BL_FORMAT_PRGB32);
    {
      BLContext c(sheet2);
      c.fill_all(BLRgba32(0xFF1C1B1Au));
      c.end();
    }
    bridge.load_new_blank_rig();
    const int32_t wah_uid = bridge.add_chain_module(rt_amp::dsp::ModuleType::kAutoWah, 0);
    const int32_t fz_dsp_uid = bridge.add_chain_module(rt_amp::dsp::ModuleType::kFuzz, 0);
    const int32_t oct_uid = bridge.add_chain_module(rt_amp::dsp::ModuleType::kOctaver, 0);
    const int32_t fz_nam_uid = bridge.add_chain_module(rt_amp::dsp::ModuleType::kFuzz, 0);
    bridge.set_slot_fuzz_factory_nam(fz_nam_uid, 0);
    const int32_t nam_uid = bridge.add_chain_module(rt_amp::dsp::ModuleType::kNamPedal, 0);
    bridge.set_slot_custom_nam(nam_uid, "/Users/test/NAMs/5150_Red.nam");
    const int32_t util_uid = bridge.add_chain_module(rt_amp::dsp::ModuleType::kUtility, 7);
    bridge.snap_.wah_sweep_norm.fill(0.62f);
    bridge.snap_.wah_sweep_hz.fill(1200.0f);
    ui.sync_from_bridge();
    ui.select_slot_uid(wah_uid);
    render_card_crop(ui, sheet2, 0, 0);
    ui.select_slot_uid(fz_dsp_uid);
    render_card_crop(ui, sheet2, 1, 0);
    ui.select_slot_uid(oct_uid);
    render_card_crop(ui, sheet2, 0, 1);
    ui.select_slot_uid(fz_nam_uid);
    render_card_crop(ui, sheet2, 1, 1);
    ui.select_slot_uid(nam_uid);
    render_card_crop(ui, sheet2, 0, 2);
    ui.select_slot_uid(util_uid);
    render_card_crop(ui, sheet2, 1, 2);
    if (sheet2.write_to_file((out_dir / "v08_cards_fx_extra_2x.png").string().c_str()) != BL_SUCCESS) {
      return 1;
    }
    std::printf("Wrote v08_cards_fx_extra_2x.png (%dx%d)\n", sheet2.width(), sheet2.height());
  }

  fs::remove_all(temp_presets, ec);

  auto verify_v09_phase1_snapshots = [&]() -> bool {
    // 14..20: TipRig v0.9 Phase 1 verification 2x PNGs & strict geometry checks
    bridge.load_master(0);
    set_preview_meters(0.275f, 0.331f, 0.0f);
    bridge.snap_.eq_chug_gr_db = -3.2f;
    ui.sync_from_bridge();
    const int32_t eq_uid_v09 = find_uid(rt_amp::dsp::ModuleType::kEq);
    CHECK(eq_uid_v09 > 0);
    bridge.set_slot_param(eq_uid_v09, 0, -3.5);
    bridge.set_slot_param(eq_uid_v09, 3, 2.5);
    bridge.set_slot_param(eq_uid_v09, rt_amp::dsp::slot_param::kEqChugAmount, 58.0);
    ui.sync_from_bridge();
    ui.select_slot_uid(eq_uid_v09);
    ui.set_eq_tab_for_test(0);
    ui.compute_layout_only();
    CHECK(!ui.layout().editor_eq_chug_slider_hit.empty());
    // Drag Chug Tamer slider continuously + double-click reset check
    {
      const auto trk = ui.layout().editor_eq_chug_slider_track;
      const auto hit = ui.layout().editor_eq_chug_slider_hit;
      ui.on_pointer_down(trk.x + trk.w * 0.70f, trk.y + 2.0f, 1u, 0u, 1.0);
      ui.on_pointer_up(trk.x + trk.w * 0.70f, trk.y + 2.0f, 1u, 0u);
      CHECK(ui.snapshot().chain.slots[static_cast<size_t>(ui.snapshot().chain.find_index_by_uid(eq_uid_v09))]
                .params[rt_amp::dsp::slot_param::kEqChugAmount] > 60.0);
      ui.on_pointer_down(hit.x + hit.w * 0.5f, hit.y + hit.h * 0.5f, 1u, 0u, 1.5);
      ui.on_pointer_up(hit.x + hit.w * 0.5f, hit.y + hit.h * 0.5f, 1u, 0u);
      ui.on_pointer_down(hit.x + hit.w * 0.5f, hit.y + hit.h * 0.5f, 1u, 0u, 1.6);
      ui.on_pointer_up(hit.x + hit.w * 0.5f, hit.y + hit.h * 0.5f, 1u, 0u);
      CHECK(ui.snapshot().chain.slots[static_cast<size_t>(ui.snapshot().chain.find_index_by_uid(eq_uid_v09))]
                .params[rt_amp::dsp::slot_param::kEqChugAmount] < 0.5);
      bridge.set_slot_param(eq_uid_v09, rt_amp::dsp::slot_param::kEqChugAmount, 58.0);
      ui.sync_from_bridge();
      ui.compute_layout_only();
    }
    CHECK(ui.layout().ab_bar_rect.empty());
    CHECK(ui.layout().zone_tabs.empty());
    CHECK(!ui.layout().board_zone_headers.empty());
    const float zt_y_eq = ui.layout().board_zone_headers[0].y;
    CHECK(zt_y_eq >= ui.layout().editor_canvas.y);

    // Populate simulated fizz spectrum for Option B analyzer visualization
    for (size_t b = 0; b < rt_amp::ui::UiSnapshot::kEqSpectrumBins; ++b) {
      const double t = static_cast<double>(b) /
                       static_cast<double>(rt_amp::ui::UiSnapshot::kEqSpectrumBins - 1u);
      const double base = 0.56 - 0.36 * t;
      const double peak1 = 0.14 * std::exp(-std::pow((t - 0.36) / 0.08, 2.0));
      const double peak2 = 0.24 * std::exp(-std::pow((t - 0.56) / 0.055, 2.0));
      const double ripple = 0.03 * std::sin(t * 26.0);
      bridge.snap_.eq_fizz_spectrum[b] =
          std::clamp(static_cast<float>(base + peak1 + peak2 + ripple), 0.05f, 0.92f);
    }

    // Ensure zero-commit Notch defaults first (all enabled, 0.0 dB) & test Option B interactions
    ui.set_eq_tab_for_test(1);
    ui.set_eq_selected_notch_for_test(0);
    ui.sync_from_bridge();
    CHECK(bridge.eq_analyzer_active);
    CHECK(ui.snapshot().eq_fizz_spectrum_active);
    CHECK(!ui.layout().editor_eq_graph_rect.empty());
    CHECK(!ui.layout().editor_eq_strip_rect.empty());
    CHECK(verify_knobs_non_overlapping(ui.layout()));
    if (!render_png(ui, out_dir / "v09_eq_notches_idle_2x.png")) return false;

    // Click pill [2] -> Listen at 0.0 dB (zero commit) -> drag node -> scroll Q -> double-click reset
    {
      const auto p2 = ui.layout().editor_eq_notch_pills[1];
      ui.on_pointer_down(p2.x + p2.w * 0.5f, p2.y + p2.h * 0.5f, 1u, 0u, 2.0);
      ui.on_pointer_up(p2.x + p2.w * 0.5f, p2.y + p2.h * 0.5f, 1u, 0u);
      const auto lbtn = ui.layout().editor_eq_notch_listen_btn;
      ui.on_pointer_down(lbtn.x + lbtn.w * 0.5f, lbtn.y + lbtn.h * 0.5f, 1u, 0u, 2.2);
      ui.on_pointer_up(lbtn.x + lbtn.w * 0.5f, lbtn.y + lbtn.h * 0.5f, 1u, 0u);
      CHECK(ui.snapshot().eq_listening_notch == 1);

      const float nx = ui.layout().editor_eq_notch_node_x[1];
      const float ny = ui.layout().editor_eq_notch_node_y[1];
      const auto pl = ui.layout().editor_eq_plot_rect;
      ui.on_pointer_down(nx, ny, 1u, 0u, 2.5);
      ui.on_pointer_move(pl.x + pl.w * 0.62f, pl.y + pl.h * 0.58f, 0u);
      ui.on_pointer_up(pl.x + pl.w * 0.62f, pl.y + pl.h * 0.58f, 1u, 0u);
      const auto& eq_sl =
          ui.snapshot().chain.slots[static_cast<size_t>(ui.snapshot().chain.find_index_by_uid(eq_uid_v09))];
      CHECK(eq_sl.params[rt_amp::dsp::slot_param::kEqNotch1Cut] < -4.0);
      CHECK(eq_sl.params[rt_amp::dsp::slot_param::kEqNotch1Freq] > 4200.0);

      const double q_before = eq_sl.params[rt_amp::dsp::slot_param::kEqNotch1Q];
      ui.set_mouse_wheel_knobs_for_test(true);
      ui.on_scroll(pl.x + pl.w * 0.5f, pl.y + pl.h * 0.5f, 0.0f, 2.0f);
      ui.set_mouse_wheel_knobs_for_test(false);
      const double q_after =
          ui.snapshot().chain.slots[static_cast<size_t>(ui.snapshot().chain.find_index_by_uid(eq_uid_v09))]
              .params[rt_amp::dsp::slot_param::kEqNotch1Q];
      CHECK(q_after > q_before + 0.5);

      const float nx2 = ui.layout().editor_eq_notch_node_x[1];
      const float ny2 = ui.layout().editor_eq_notch_node_y[1];
      ui.on_pointer_down(nx2, ny2, 1u, 0u, 3.0);
      ui.on_pointer_up(nx2, ny2, 1u, 0u);
      ui.on_pointer_down(nx2, ny2, 1u, 0u, 3.1);
      ui.on_pointer_up(nx2, ny2, 1u, 0u);
      CHECK(std::fabs(
                ui.snapshot().chain.slots[static_cast<size_t>(ui.snapshot().chain.find_index_by_uid(eq_uid_v09))]
                    .params[rt_amp::dsp::slot_param::kEqNotch1Cut]) < 0.05);
    }

    // Active Option B Notches Listen snapshot (Notch 1 cut -3.5 dB, Notch 2 Listen @ 3.95k / -6.5 dB, Notch 3 @ 0.0 dB)
    bridge.set_slot_param(eq_uid_v09, rt_amp::dsp::slot_param::kEqNotch0Freq, 2800.0);
    bridge.set_slot_param(eq_uid_v09, rt_amp::dsp::slot_param::kEqNotch0Cut, -3.5);
    bridge.set_slot_param(eq_uid_v09, rt_amp::dsp::slot_param::kEqNotch0Q, 12.0);
    bridge.set_slot_param(eq_uid_v09, rt_amp::dsp::slot_param::kEqNotch1Freq, 3950.0);
    bridge.set_slot_param(eq_uid_v09, rt_amp::dsp::slot_param::kEqNotch1Cut, -6.5);
    bridge.set_slot_param(eq_uid_v09, rt_amp::dsp::slot_param::kEqNotch1Q, 10.0);
    bridge.set_slot_param(eq_uid_v09, rt_amp::dsp::slot_param::kEqNotch2Freq, 5800.0);
    bridge.set_slot_param(eq_uid_v09, rt_amp::dsp::slot_param::kEqNotch2Cut, 0.0);
    bridge.set_slot_param(eq_uid_v09, rt_amp::dsp::slot_param::kEqNotch2Q, 10.0);
    bridge.snap_.eq_listening_notch = 1;
    ui.sync_from_bridge();
    ui.set_eq_selected_notch_for_test(1);
    ui.set_eq_tab_for_test(1);

    // Check Bands tab screenshot also reflects active Notch dot when Notches tab is closed
    ui.set_eq_tab_for_test(0);
    CHECK(!bridge.eq_analyzer_active);
    bridge.snap_.eq_listening_notch = -1;
    if (!render_png(ui, out_dir / "v09_eq_bands_chug_2x.png")) return false;

    // Render Notches Listen snapshot cleanly with analyzer active
    bridge.snap_.eq_listening_notch = 1;
    ui.set_eq_tab_for_test(1);
    ui.sync_from_bridge();
    CHECK(ui.snapshot().eq_fizz_spectrum_active);
    if (!render_png(ui, out_dir / "v09_eq_notches_listen_2x.png")) return false;
    bridge.snap_.eq_listening_notch = -1;
    ui.set_eq_tab_for_test(0);
    CHECK(!bridge.eq_analyzer_active);

    // Cab 4 knobs (Mix A/B, Low Cut, Hi Cut, Room) + borderless A | B | ->B + clearance check
    const int32_t cab_uid_v09 = find_uid(rt_amp::dsp::ModuleType::kCab);
    ui.select_slot_uid(cab_uid_v09);
    ui.compute_layout_only();
    CHECK(verify_knobs_non_overlapping(ui.layout()));
    CHECK(!ui.layout().board_zone_headers.empty());
    CHECK(std::fabs(ui.layout().board_zone_headers[0].y - zt_y_eq) < 0.5f);
    if (!render_png(ui, out_dir / "v09_cab_room_ab_2x.png")) return false;

    // Drive NAM 4-knob card (Input, Tight, Tone, Level) + fixed A/B Y check + favorite star lit
    const int32_t drv_uid_v09 = find_uid(rt_amp::dsp::ModuleType::kDrive);
    bridge.set_slot_seg(drv_uid_v09, 1);
    bridge.set_slot_mode(drv_uid_v09, 5);
    bridge.set_slot_param(drv_uid_v09, rt_amp::dsp::slot_param::kDriveAmount, 64.0);
    bridge.set_slot_param(drv_uid_v09, rt_amp::dsp::slot_param::kDriveNamTightHz, 110.0);
    bridge.snap_.active_preset_is_favorite = true;
    ui.sync_from_bridge();
    ui.select_slot_uid(drv_uid_v09);
    ui.compute_layout_only();
    CHECK(verify_knobs_non_overlapping(ui.layout()));
    CHECK(!ui.layout().board_zone_headers.empty());
    CHECK(std::fabs(ui.layout().board_zone_headers[0].y - zt_y_eq) < 0.5f);
    if (!render_png(ui, out_dir / "v09_drive_nam_4knob_2x.png")) return false;
    bridge.snap_.active_preset_is_favorite = false;

    // Gate v popover + Dimmed always-expanded Tuner OFF + Gate power ON check
    {
      bridge.load_master(0);
      bridge.snap_.tuner_on = false;
      set_preview_meters(0.24f, 0.28f, 12.0f);
      ui.sync_from_bridge();
      ui.select_slot_uid(find_uid(rt_amp::dsp::ModuleType::kCab));
      ui.open_gate_popover();
      ui.compute_layout_only();
      CHECK(!rects_overlap(ui.layout().gate_popover_btn, ui.layout().gate_lock_btn));
      CHECK(!ui.layout().util_tuner_btn.empty());
      if (!render_png(ui, out_dir / "v09_gate_popover_tuner_off_2x.png")) return false;
      ui.on_key_down(27u, 0u);
    }

    // Input v upward popover (idle + measuring calibrate 5s) & Horizontal Bar Tuner ON
    bridge.load_master(0);
    set_preview_meters(0.275f, 0.331f, 12.0f);
    bridge.snap_.tuner_on = true;
    bridge.snap_.tuner_has_pitch = true;
    bridge.snap_.tuner_note_index = 4;  // E2
    bridge.snap_.tuner_cents = 1.0f;    // In-tune green center
    ui.sync_from_bridge();
    ui.select_slot_uid(find_uid(rt_amp::dsp::ModuleType::kAmp));
    ui.open_input_popover();
    ui.compute_layout_only();
    CHECK(!rects_overlap(ui.layout().in_popover_btn, ui.layout().in_lock_btn));
    if (!render_png(ui, out_dir / "v09_input_popover_tuner_2x.png")) return false;

    bridge.start_input_calibrate();
    // Simulate signal-triggered Measuring state mid-sweep (5s total -> 2.9s left)
    bridge.snap_.input_cal_state = 2;
    bridge.snap_.input_cal_progress = 0.42f;
    bridge.snap_.input_cal_remaining_sec = 2.9f;
    bridge.snap_.tuner_cents = 16.0f;   // Slightly sharp off-center pip
    ui.sync_from_bridge();
    if (!render_png(ui, out_dir / "v09_input_cal_running_2x.png")) return false;
    bridge.cancel_input_calibrate();
    ui.on_key_down(27u, 0u);
    return true;
  };
  if (!verify_v09_phase1_snapshots()) return 1;

  auto verify_v09_phase2_t3k_snapshots = [&]() -> bool {
    // 21..22: Spotlight T3K-A dual footer, T3K user row badge & non-blocking Waiting banner
    bridge.load_master(0);
    ui.sync_from_bridge();
    const int32_t amp_uid = find_uid(rt_amp::dsp::ModuleType::kAmp);
    CHECK(amp_uid > 0);
    ui.select_slot_uid(amp_uid);
    ui.compute_layout_only();

    const rt_amp::ui::UiRect* amp_dd = nullptr;
    for (const auto& dd : ui.layout().dropdowns) {
      if (dd.kind == rt_amp::ui::UiDropdownHit::Kind::kSlotModel && dd.slot_uid == amp_uid) {
        amp_dd = &dd.rect;
        break;
      }
    }
    CHECK(amp_dd != nullptr);
    ui.on_pointer_down(amp_dd->x + 12.0f, amp_dd->y + 12.0f, 1u, 0u, 0.4);
    ui.on_pointer_up(amp_dd->x + 12.0f, amp_dd->y + 12.0f, 1u, 0u);
    CHECK(ui.spotlight_target() == rt_amp::ui::SpotlightTarget::kAmpModel);
    ui.finish_spotlight_anim_for_test();
    ui.compute_layout_only();
    for (const auto& sc : ui.layout().spotlight_scopes) {
      if (sc.folder == "My NAMs") {
        ui.on_pointer_down(sc.rect.x + sc.rect.w * 0.5f, sc.rect.y + sc.rect.h * 0.5f, 1u, 0u, 0.1);
        ui.on_pointer_up(sc.rect.x + sc.rect.w * 0.5f, sc.rect.y + sc.rect.h * 0.5f, 1u, 0u);
        break;
      }
    }
    ui.compute_layout_only();
    CHECK(ui.layout().spotlight_t3k_btn.empty());
    bool has_t3k_scope = false;
    for (const auto& sc : ui.layout().spotlight_scopes) {
      if (sc.folder == "Tone3000") has_t3k_scope = true;
    }
    CHECK(has_t3k_scope);
    CHECK(ui.layout().spotlight_import_btn.x + ui.layout().spotlight_import_btn.w <=
          ui.layout().sidebar_rect.w);
    CHECK(ui.layout().spotlight_list_rect.y + ui.layout().spotlight_list_rect.h <=
          ui.layout().spotlight_import_btn.y);
    if (!render_png(ui, out_dir / "v09_spotlight_t3k_footer_2x.png")) return false;

    // Waiting for TONE3000... non-blocking banner active
    bridge.snap_.tone3000_configured = true;
    bridge.snap_.tone3000_stage = 1u;  // Waiting for TONE3000...
    bridge.user_nams_.push_back(
        {"Mesa Dual Rec FULL RIG", "TONE3000/Mesa Dual Rec FULL RIG.nam", "TONE3000", true, true});
    ui.sync_from_bridge();
    ui.compute_layout_only();
    CHECK(!ui.layout().spotlight_t3k_banner_rect.empty());
    CHECK(ui.layout().spotlight_t3k_banner_rect.y + ui.layout().spotlight_t3k_banner_rect.h <
          ui.layout().spotlight_list_rect.y);
    if (!render_png(ui, out_dir / "v09_spotlight_t3k_waiting_2x.png")) return false;
    CHECK(ui.layout().spotlight_rows.size() > 0 &&
          ui.layout().spotlight_rows[0].rect.y >= ui.layout().spotlight_list_rect.y);

    // Actionable 2-line TONE3000 error banner
    bridge.snap_.tone3000_stage = 5u;
    bridge.snap_.tone3000_error = "TONE3000 sign-in error\nSign in at tone3000.com";
    ui.sync_from_bridge();
    ui.compute_layout_only();
    CHECK(!ui.layout().spotlight_t3k_banner_rect.empty());
    CHECK(!ui.layout().spotlight_t3k_retry_btn.empty());
    CHECK(!ui.layout().spotlight_t3k_web_btn.empty());
    CHECK(!ui.layout().spotlight_t3k_cancel_btn.empty());
    CHECK(!rects_overlap(ui.layout().spotlight_t3k_retry_btn, ui.layout().spotlight_t3k_web_btn));
    CHECK(!rects_overlap(ui.layout().spotlight_t3k_web_btn, ui.layout().spotlight_t3k_cancel_btn));
    CHECK(!rects_overlap(ui.layout().spotlight_t3k_retry_btn, ui.layout().spotlight_t3k_cancel_btn));
    CHECK(ui.layout().spotlight_t3k_banner_rect.y + ui.layout().spotlight_t3k_banner_rect.h <
          ui.layout().spotlight_list_rect.y);
    if (!render_png(ui, out_dir / "v09_spotlight_t3k_error_2x.png")) return false;
    CHECK(ui.layout().spotlight_rows.size() > 0 &&
          ui.layout().spotlight_rows[0].rect.y >= ui.layout().spotlight_list_rect.y);

    bridge.snap_.tone3000_stage = 0u;
    bridge.snap_.tone3000_error.clear();
    ui.on_key_down(27u, 0u);

    // Full Rig NAM loaded on Amp card (Full Rig badge + Cab auto-bypassed in rail)
    bridge.snap_.custom_amp_nam_name = "Mesa Dual Rec FULL RIG.nam";
    bridge.snap_.amp_is_full_rig = true;
    const int cab_idx = bridge.snap_.chain.find_first_index(rt_amp::dsp::ModuleType::kCab);
    if (cab_idx >= 0) bridge.set_slot_enabled(bridge.snap_.chain.slots[static_cast<size_t>(cab_idx)].uid, false);
    ui.sync_from_bridge();
    ui.select_slot_uid(amp_uid);
    ui.compute_layout_only();
    if (!render_png(ui, out_dir / "v09_amp_full_rig_2x.png")) return false;
    bridge.snap_.custom_amp_nam_name.clear();
    bridge.snap_.amp_is_full_rig = false;
    bridge.user_nams_.pop_back();
    if (cab_idx >= 0) bridge.set_slot_enabled(bridge.snap_.chain.slots[static_cast<size_t>(cab_idx)].uid, true);
    return true;
  };
  if (!verify_v09_phase2_t3k_snapshots()) return 1;

  auto verify_v10_snapshots = [&]() -> bool {
    const std::filesystem::path v10_dir =
        "/Volumes/OTIS/Claude Outputs/Reapertips/RT Amp/ui_snapshots_v10";
    std::error_code ec_v10;
    std::filesystem::create_directories(v10_dir, ec_v10);
    if (ec_v10) {
      std::fprintf(stderr, "Failed to create %s: %s\n", v10_dir.c_str(), ec_v10.message().c_str());
      return false;
    }

    // 1. Amp Option B (Row 1: Gain, Tight, Master | Row 2: Bass, Mid, Treble, Presence)
    bridge.load_master(0);
    ui.sync_from_bridge();
    const int32_t amp_uid = find_uid(rt_amp::dsp::ModuleType::kAmp);
    CHECK(amp_uid > 0);
    ui.select_slot_uid(amp_uid);
    ui.compute_layout_only();
    size_t amp_card_knobs = 0;
    for (const auto& k : ui.layout().knobs) {
      if (k.group_id == 0 && k.spec.slot_uid == amp_uid) ++amp_card_knobs;
    }
    CHECK(amp_card_knobs == 7u);
    CHECK(verify_knobs_non_overlapping(ui.layout()));
    if (!render_png(ui, v10_dir / "v10_amp_option_b_2x.png")) return false;

    // 2. Cab Bipolar Mix A/B + Align + Dual IR bars
    const int32_t cab_uid = find_uid(rt_amp::dsp::ModuleType::kCab);
    CHECK(cab_uid > 0);
    ui.select_slot_uid(cab_uid);
    ui.compute_layout_only();
    CHECK(verify_knobs_non_overlapping(ui.layout()));
    if (!render_png(ui, v10_dir / "v10_cab_bipolar_align_2x.png")) return false;

    // 3. Drive reordered with Level far-right
    const int32_t drv_uid = find_uid(rt_amp::dsp::ModuleType::kDrive);
    CHECK(drv_uid > 0);
    bridge.set_slot_seg(drv_uid, 0);
    bridge.set_slot_mode(drv_uid, 0);
    ui.sync_from_bridge();
    ui.select_slot_uid(drv_uid);
    ui.compute_layout_only();
    CHECK(verify_knobs_non_overlapping(ui.layout()));
    if (!render_png(ui, v10_dir / "v10_drive_reordered_2x.png")) return false;

    // 4. EQ 6-Band +-12 dB + Level far-right
    const int32_t eq_uid_v10 = find_uid(rt_amp::dsp::ModuleType::kEq);
    CHECK(eq_uid_v10 > 0);
    for (size_t b = 0; b < 6; ++b) {
      bridge.set_slot_param(eq_uid_v10, b, (b % 2 == 0) ? 4.5 : -3.5);
    }
    bridge.set_slot_param(eq_uid_v10, rt_amp::dsp::slot_param::kEqLevelDb, 1.5);
    ui.sync_from_bridge();
    ui.select_slot_uid(eq_uid_v10);
    ui.set_eq_tab_for_test(0);
    ui.compute_layout_only();
    CHECK(verify_knobs_non_overlapping(ui.layout()));
    if (!render_png(ui, v10_dir / "v10_eq_12db_notches_2x.png")) return false;

    // 5. Spotlight Search + inline Favs toggle + Star lit + Active bright Amp card
    ui.select_slot_uid(amp_uid);
    bridge.toggle_asset_favorite("factory:amp:1");
    ui.sync_from_bridge();
    ui.open_spotlight(rt_amp::ui::SpotlightTarget::kAmpModel, amp_uid);
    ui.finish_spotlight_anim_for_test();
    ui.set_spotlight_query_for_test("51");
    ui.compute_layout_only();
    CHECK(!ui.layout().spotlight_fav_btn.empty());
    CHECK(!ui.layout().spotlight_scopes.empty());
    CHECK(!ui.layout().spotlight_search_box.empty());
    if (!render_png(ui, v10_dir / "v10_spotlight_search_active_2x.png")) return false;
    ui.close_spotlight();
    bridge.toggle_asset_favorite("factory:amp:1");

    // 6. Magnetic [Amp | Cab] intentionally split into FX Loop with Delay inserted between
    const int32_t loop_dly_uid = bridge.add_chain_module(rt_amp::dsp::ModuleType::kDelay,
                                                         rt_amp::ui::kSplitCoreGap);
    CHECK(loop_dly_uid > 0);
    ui.sync_from_bridge();
    ui.select_slot_uid(loop_dly_uid);
    ui.compute_layout_only();
    CHECK(!ui.snapshot().chain.is_core_pair_joined());
    CHECK(verify_knobs_non_overlapping(ui.layout()));
    if (!render_png(ui, v10_dir / "v10_magnetic_fx_loop_split_2x.png")) return false;
    bridge.remove_chain_module(loop_dly_uid);

    // 7. Bottom Bar + Output Popover + Tuner ON (E2 / 440 Hz) + Gate Range
    bridge.load_master(0);
    set_preview_meters(0.24f, 0.28f, 12.0f);
    bridge.snap_.tuner_on = true;
    bridge.snap_.tuner_has_pitch = true;
    bridge.snap_.tuner_note_index = 4;  // E2
    bridge.snap_.tuner_octave = 2;
    bridge.snap_.tuner_cents = 0.5f;
    ui.sync_from_bridge();
    ui.select_slot_uid(amp_uid);
    ui.open_output_popover();
    ui.compute_layout_only();
    CHECK(!rects_overlap(ui.layout().out_popover_btn, ui.layout().out_lock_btn));
    if (!render_png(ui, v10_dir / "v10_bottom_bar_output_popover_2x.png")) return false;
    ui.on_key_down(27u, 0u);  // close Output popover
    bridge.snap_.tuner_on = false;

    // 8. Bypassed FX Card dimmed + "Bypassed" pill
    const int32_t ph_uid = bridge.add_chain_module(rt_amp::dsp::ModuleType::kPhaser, 2);
    CHECK(ph_uid > 0);
    bridge.set_slot_enabled(ph_uid, false);
    ui.sync_from_bridge();
    ui.select_slot_uid(ph_uid);
    ui.compute_layout_only();
    CHECK(verify_knobs_non_overlapping(ui.layout()));
    if (!render_png(ui, v10_dir / "v10_bypassed_card_dim_2x.png")) return false;

    return true;
  };
  if (!verify_v10_snapshots()) return 1;

  auto verify_v11_snapshots = [&]() -> bool {
    const std::filesystem::path v11_dir =
        "/Volumes/OTIS/Claude Outputs/Reapertips/RT Amp/ui_snapshots_v11";
    std::error_code ec_v11;
    std::filesystem::create_directories(v11_dir, ec_v11);
    if (ec_v11) {
      std::fprintf(stderr, "Failed to create %s: %s\n", v11_dir.c_str(), ec_v11.message().c_str());
      return false;
    }

    auto find_card = [&](int32_t uid) -> const rt_amp::ui::PedalCardLayout* {
      for (const auto& c : ui.layout().visible_cards) {
        if (c.slot_uid == uid) return &c;
      }
      return nullptr;
    };
    auto find_knob = [&](int32_t uid, size_t pidx) -> const rt_amp::ui::UiKnobHit* {
      for (const auto& kh : ui.layout().knobs) {
        if (kh.group_id == 0 && kh.spec.slot_uid == uid && kh.spec.slot_param_idx == pidx) {
          return &kh;
        }
      }
      return nullptr;
    };

    // 1. Pre FX 2 Pedals (Comp + Drive): direct multi-pedal knob drags, Smooth/Snappy, DSP/NAM, zero overflow
    bridge.load_new_blank_rig();
    set_preview_meters(0.275f, 0.331f, 8.0f);
    const int32_t comp_uid = bridge.add_chain_module(rt_amp::dsp::ModuleType::kComp, 0);
    const int32_t drv_uid = bridge.add_chain_module(rt_amp::dsp::ModuleType::kDrive, 1);
    CHECK(comp_uid > 0 && drv_uid > 0);
    bridge.set_slot_param(comp_uid, 0, 48.0);
    bridge.set_slot_param(comp_uid, 1, 65.0);
    bridge.set_slot_param(drv_uid, 0, 58.0);
    bridge.set_slot_param(drv_uid, 1, 62.0);
    bridge.snap_.comp_gr_linear = 0.65f;
    ui.sync_from_bridge();
    ui.select_slot_uid(comp_uid);
    ui.set_active_zone(rt_amp::ui::StageZone::kPreFx);
    ui.compute_layout_only();
    // Continuous stage renders ALL chain modules (Comp + Drive + Amp + Cab) on one track
    CHECK(ui.layout().visible_cards.size() == 4u);
    CHECK(!ui.layout().board_zone_divider_x.empty());
    CHECK(!ui.layout().board_scrubber_track.empty());
    CHECK(ui.layout().board_scroll_left_btn.empty() && ui.layout().board_scroll_right_btn.empty());
    CHECK(verify_knobs_non_overlapping(ui.layout()));
    CHECK(verify_layout_c_invariants(ui));

    // Direct simultaneous interaction test on BOTH pedals in Pre FX without switching selection first
    {
      const int g_before_b = bridge.gestures_began;
      const int g_before_e = bridge.gestures_ended;
      const auto* k_comp = find_knob(comp_uid, 0);
      const auto* k_drv = find_knob(drv_uid, 0);
      CHECK(k_comp != nullptr && k_drv != nullptr);
      const double comp_before =
          ui.snapshot().chain.slots[static_cast<size_t>(ui.snapshot().chain.find_index_by_uid(comp_uid))]
              .params[0];
      const double drv_before =
          ui.snapshot().chain.slots[static_cast<size_t>(ui.snapshot().chain.find_index_by_uid(drv_uid))]
              .params[0];

      ui.on_pointer_down(k_comp->cell_rect.x + k_comp->cell_rect.w * 0.5f,
                         k_comp->cell_rect.y + 24.0f, 1u, 0u, 1.0);
      ui.on_pointer_move(k_comp->cell_rect.x + k_comp->cell_rect.w * 0.5f,
                         k_comp->cell_rect.y - 20.0f, 0u);
      ui.on_pointer_up(k_comp->cell_rect.x + k_comp->cell_rect.w * 0.5f,
                       k_comp->cell_rect.y - 20.0f, 1u, 0u);

      ui.on_pointer_down(k_drv->cell_rect.x + k_drv->cell_rect.w * 0.5f,
                         k_drv->cell_rect.y + 24.0f, 1u, 0u, 1.5);
      ui.on_pointer_move(k_drv->cell_rect.x + k_drv->cell_rect.w * 0.5f,
                         k_drv->cell_rect.y - 20.0f, 0u);
      ui.on_pointer_up(k_drv->cell_rect.x + k_drv->cell_rect.w * 0.5f,
                       k_drv->cell_rect.y - 20.0f, 1u, 0u);

      const double comp_after =
          ui.snapshot().chain.slots[static_cast<size_t>(ui.snapshot().chain.find_index_by_uid(comp_uid))]
              .params[0];
      const double drv_after =
          ui.snapshot().chain.slots[static_cast<size_t>(ui.snapshot().chain.find_index_by_uid(drv_uid))]
              .params[0];
      CHECK(comp_after > comp_before + 1.0);
      CHECK(drv_after > drv_before + 1.0);
      CHECK(bridge.gestures_began == g_before_b + 2);
      CHECK(bridge.gestures_ended == g_before_e + 2);

      // Test Comp Smooth/Snappy vector slide toggle & Drive DSP/NAM flush button
      const auto* cc = find_card(comp_uid);
      const auto* dc = find_card(drv_uid);
      CHECK(cc != nullptr && dc != nullptr);
      CHECK(!cc->slide_toggle_rect.empty() && !dc->engine_btn.empty());
      ui.on_pointer_down(cc->slide_toggle_rect.x + cc->slide_toggle_rect.w * 0.85f,
                         cc->slide_toggle_rect.y + cc->slide_toggle_rect.h * 0.5f, 1u, 0u, 2.0);
      ui.on_pointer_up(cc->slide_toggle_rect.x + cc->slide_toggle_rect.w * 0.85f,
                       cc->slide_toggle_rect.y + cc->slide_toggle_rect.h * 0.5f, 1u, 0u);
      CHECK(ui.snapshot().chain.slots[static_cast<size_t>(ui.snapshot().chain.find_index_by_uid(comp_uid))].seg == 1);
      ui.on_pointer_down(dc->engine_btn.x + dc->engine_btn.w * 0.5f,
                         dc->engine_btn.y + dc->engine_btn.h * 0.5f, 1u, 0u, 2.2);
      ui.on_pointer_up(dc->engine_btn.x + dc->engine_btn.w * 0.5f,
                       dc->engine_btn.y + dc->engine_btn.h * 0.5f, 1u, 0u);
      CHECK(ui.snapshot().chain.slots[static_cast<size_t>(ui.snapshot().chain.find_index_by_uid(drv_uid))].seg == 1);
      // Restore DSP mode for Drive clean screenshot & keep Comp Snappy (1) to show active slide state
      bridge.set_slot_seg(drv_uid, 0);
      ui.sync_from_bridge();
      ui.compute_layout_only();
    }
    if (!render_png(ui, v11_dir / "v11_pre_fx_2pedals_2x.png")) return false;

    // 2. Pre FX 4+ Pedals Overflow (Comp + Drive + Phaser + Fuzz + AutoWah -> scroll fades, arrows, Shift+Wheel, dx)
    const int32_t ph_v11 = bridge.add_chain_module(rt_amp::dsp::ModuleType::kPhaser, 2);
    const int32_t fz_v11 = bridge.add_chain_module(rt_amp::dsp::ModuleType::kFuzz, 3);
    const int32_t aw_v11 = bridge.add_chain_module(rt_amp::dsp::ModuleType::kAutoWah, 4);
    CHECK(ph_v11 > 0 && fz_v11 > 0 && aw_v11 > 0);
    ui.sync_from_bridge();
    ui.set_active_zone(rt_amp::ui::StageZone::kPreFx);
    ui.set_board_scroll(0.0f);
    ui.compute_layout_only();
    CHECK(ui.board_max_scroll() > 120.0f);
    CHECK(!ui.layout().board_scrubber_track.empty());
    CHECK(!ui.layout().board_scrubber_thumb.empty());
    // Test vertical mouse-wheel module-to-module snap over stage background
    ui.select_slot_uid(ui.layout().visible_cards.front().slot_uid);
    ui.set_board_scroll(0.0f);
    const int32_t pre_snap_uid = ui.selected_slot_uid();
    CHECK(ui.on_scroll(ui.layout().editor_canvas.x + 20.0f,
                       ui.layout().editor_canvas.y + 42.0f, 0.0f, -2.0f, 0u));
    const float snapped_right = ui.board_scroll_target();
    CHECK(snapped_right > 20.0f);
    CHECK(ui.selected_slot_uid() != pre_snap_uid);
    // Reversing wheel direction immediately snaps back left without waiting for cooldown
    CHECK(ui.on_scroll(ui.layout().editor_canvas.x + 20.0f,
                       ui.layout().editor_canvas.y + 42.0f, 0.0f, 2.0f, 0u));
    CHECK(ui.board_scroll_target() < snapped_right - 10.0f);
    // Test Slim Neutral Scrubber click & drag
    ui.set_board_scroll(0.0f);
    {
      const auto tr = ui.layout().board_scrubber_track;
      const float tx = tr.x + tr.w * 0.72f;
      const float ty = tr.y + tr.h * 0.5f;
      ui.on_pointer_down(tx, ty, 1u, 0u, 3.0);
      ui.on_pointer_up(tx, ty, 1u, 0u);
      CHECK(ui.board_scroll_target() > 100.0f);
    }
    // Test horizontal trackpad swipe dx
    ui.set_board_scroll(0.0f);
    CHECK(ui.on_scroll(ui.layout().editor_canvas.x + 200.0f,
                       ui.layout().editor_canvas.y + 200.0f, 3.5f, 0.0f, 0u));
    CHECK(ui.board_scroll_target() > 40.0f);
    // Test left-drag hand-pan on empty stage canvas
    ui.set_board_scroll(200.0f);
    {
      const float px0 = ui.layout().editor_canvas.x + 18.0f;
      const float py0 = ui.layout().editor_canvas.y + 28.0f;
      ui.on_pointer_down(px0, py0, 1u, 0u, 3.5);
      ui.on_pointer_move(px0 - 90.0f, py0, 0u);
      ui.on_pointer_up(px0 - 90.0f, py0, 1u, 0u);
      CHECK(ui.board_scroll() > 250.0f);
    }
    // Position mid-scroll so both left and right edge fades & scrubber thumb mid-position appear cleanly
    ui.set_board_scroll(84.0f);
    if (!render_png(ui, v11_dir / "v11_pre_fx_4plus_overflow_2x.png")) return false;

    // 3. Sculpted Amp Head centered on Continuous Stage
    bridge.load_master(0);
    set_preview_meters(0.275f, 0.331f, 0.0f);
    ui.sync_from_bridge();
    ui.set_active_zone(rt_amp::ui::StageZone::kAmp);
    ui.compute_layout_only();
    const auto* amp_c_v11 = find_card(find_uid(rt_amp::dsp::ModuleType::kAmp));
    CHECK(amp_c_v11 != nullptr);
    CHECK(std::fabs(amp_c_v11->rect.w - 676.0f) < 1.0f);
    CHECK(std::fabs(amp_c_v11->rect.h - 248.0f) < 1.0f);
    CHECK(std::fabs((amp_c_v11->rect.x + amp_c_v11->rect.w * 0.5f) - ui.layout().board_pivot_x) < 2.0f);
    CHECK(verify_knobs_non_overlapping(ui.layout()));
    // Hover Amp Tight knob so we visually verify the Option A bottom-center tooltip + text-only TipRig + top-left A/B
    for (const auto& kh : ui.layout().knobs) {
      if (kh.group_id == 0 && kh.spec.label && std::string_view(kh.spec.label) == "Tight") {
        ui.on_pointer_move(kh.cell_rect.x + kh.cell_rect.w * 0.5f,
                           kh.cell_rect.y + kh.cell_rect.h * 0.5f, 0u);
        break;
      }
    }
    if (!render_png(ui, v11_dir / "v11_amp_sculpted_2x.png")) return false;
    ui.on_pointer_move(-100.0f, -100.0f, 0u);

    // 4. Geometric Dual IR Cab centered on Continuous Stage
    ui.set_active_zone(rt_amp::ui::StageZone::kCab);
    ui.compute_layout_only();
    const auto* cab_c_v11 = find_card(find_uid(rt_amp::dsp::ModuleType::kCab));
    CHECK(cab_c_v11 != nullptr);
    CHECK(std::fabs(cab_c_v11->rect.w - 480.0f) < 1.0f);
    CHECK(std::fabs(cab_c_v11->rect.h - 344.0f) < 1.0f);
    CHECK(std::fabs((cab_c_v11->rect.x + cab_c_v11->rect.w * 0.5f) - ui.layout().board_pivot_x) < 2.0f);
    CHECK(verify_knobs_non_overlapping(ui.layout()));
    if (!render_png(ui, v11_dir / "v11_cab_geometric_2x.png")) return false;

    // 5. Post FX 3 Pedals (Delay + Reverb + 6-Band EQ Bands on continuous stage, EQ centered)
    bridge.load_new_blank_rig();
    const int32_t dly_post = bridge.add_chain_module(rt_amp::dsp::ModuleType::kDelay, 2);
    const int32_t rev_post = bridge.add_chain_module(rt_amp::dsp::ModuleType::kReverb, 3);
    const int32_t eq_post = bridge.add_chain_module(rt_amp::dsp::ModuleType::kEq, 4);
    CHECK(dly_post > 0 && rev_post > 0 && eq_post > 0);
    bridge.set_slot_param(eq_post, 0, -2.5);
    bridge.set_slot_param(eq_post, 1, 2.0);
    bridge.set_slot_param(eq_post, 2, -3.0);
    bridge.set_slot_param(eq_post, 3, 3.5);
    bridge.set_slot_param(eq_post, 4, 2.0);
    bridge.set_slot_param(eq_post, 5, -1.5);
    bridge.set_slot_param(eq_post, rt_amp::dsp::slot_param::kEqLevelDb, 1.0);
    bridge.set_slot_param(eq_post, rt_amp::dsp::slot_param::kEqChugAmount, 58.0);
    bridge.snap_.eq_chug_gr_db = -3.2f;
    ui.sync_from_bridge();
    ui.select_slot_uid(eq_post);
    ui.set_eq_tab_for_test(0);
    ui.set_active_zone(rt_amp::ui::StageZone::kPostFx);
    ui.compute_layout_only();
    CHECK(ui.layout().visible_cards.size() == 5u);
    CHECK(std::fabs(find_card(eq_post)->rect.w - 248.0f) < 1.0f);
    CHECK(verify_knobs_non_overlapping(ui.layout()));
    if (!render_png(ui, v11_dir / "v11_post_fx_3pedals_2x.png")) return false;

    // 6. Post FX EQ Notches Expandable (~440px, auto-centers EQ into view with fizz spectrum)
    for (size_t b = 0; b < rt_amp::ui::UiSnapshot::kEqSpectrumBins; ++b) {
      const double t = static_cast<double>(b) /
                       static_cast<double>(rt_amp::ui::UiSnapshot::kEqSpectrumBins - 1u);
      const double base = 0.56 - 0.36 * t;
      const double peak1 = 0.14 * std::exp(-std::pow((t - 0.36) / 0.08, 2.0));
      const double peak2 = 0.24 * std::exp(-std::pow((t - 0.56) / 0.055, 2.0));
      bridge.snap_.eq_fizz_spectrum[b] =
          std::clamp(static_cast<float>(base + peak1 + peak2), 0.05f, 0.92f);
    }
    bridge.set_slot_param(eq_post, rt_amp::dsp::slot_param::kEqNotch0Freq, 2800.0);
    bridge.set_slot_param(eq_post, rt_amp::dsp::slot_param::kEqNotch0Cut, -3.5);
    bridge.set_slot_param(eq_post, rt_amp::dsp::slot_param::kEqNotch1Freq, 3950.0);
    bridge.set_slot_param(eq_post, rt_amp::dsp::slot_param::kEqNotch1Cut, -6.5);
    bridge.set_slot_param(eq_post, rt_amp::dsp::slot_param::kEqNotch2Freq, 5800.0);
    bridge.set_slot_param(eq_post, rt_amp::dsp::slot_param::kEqNotch2Cut, 0.0);
    bridge.snap_.eq_listening_notch = 1;
    ui.sync_from_bridge();
    {
      const auto* eqc = find_card(eq_post);
      CHECK(eqc != nullptr);
      ui.on_pointer_down(eqc->eq_notches_tab.x + eqc->eq_notches_tab.w * 0.5f,
                         eqc->eq_notches_tab.y + eqc->eq_notches_tab.h * 0.5f, 1u, 0u, 4.0);
      ui.on_pointer_up(eqc->eq_notches_tab.x + eqc->eq_notches_tab.w * 0.5f,
                       eqc->eq_notches_tab.y + eqc->eq_notches_tab.h * 0.5f, 1u, 0u);
    }
    const auto* eq_wide = find_card(eq_post);
    CHECK(eq_wide != nullptr && std::fabs(eq_wide->rect.w - 440.0f) < 1.0f);
    CHECK(eq_wide->rect.x >= 304.0f && eq_wide->rect.x + eq_wide->rect.w <= 1044.0f);
    CHECK(!eq_wide->eq_notch_active_btn.empty());
    CHECK(eq_wide->eq_notch_active_btn.y >= eq_wide->eq_notch_listen_btn.y + eq_wide->eq_notch_listen_btn.h);
    if (!render_png(ui, v11_dir / "v11_post_fx_eq_notches_2x.png")) return false;
    // Toggle selected notch (#2) off and back on via clickable Active button
    {
      const float ax = eq_wide->eq_notch_active_btn.x + eq_wide->eq_notch_active_btn.w * 0.5f;
      const float ay = eq_wide->eq_notch_active_btn.y + eq_wide->eq_notch_active_btn.h * 0.5f;
      ui.on_pointer_down(ax, ay, 1u, 0u, 4.2);
      ui.on_pointer_up(ax, ay, 1u, 0u);
      const int eq_idx = bridge.snap_.chain.find_index_by_uid(eq_post);
      CHECK(eq_idx >= 0 && !bridge.snap_.chain.slots[static_cast<size_t>(eq_idx)].toggles[1]);
      ui.on_pointer_down(ax, ay, 1u, 0u, 4.4);
      ui.on_pointer_up(ax, ay, 1u, 0u);
      CHECK(bridge.snap_.chain.slots[static_cast<size_t>(eq_idx)].toggles[1]);
    }
    bridge.snap_.eq_listening_notch = -1;

    // 7. Dynamic FX Loop Section Header (only appears when [Amp | Cab] split via kSplitCoreGap)
    bridge.load_master(0);
    ui.sync_from_bridge();
    ui.compute_layout_only();
    auto has_fx_loop_hdr = [&]() -> bool {
      for (const auto& zh : ui.layout().board_zone_headers) {
        if (zh.zone == rt_amp::ui::StageZone::kFxLoop) return true;
      }
      return false;
    };
    CHECK(!has_fx_loop_hdr());
    const int32_t loop_mod_uid =
        bridge.add_chain_module(rt_amp::dsp::ModuleType::kChorus, rt_amp::ui::kSplitCoreGap);
    CHECK(loop_mod_uid > 0);
    ui.sync_from_bridge();
    ui.compute_layout_only();
    CHECK(has_fx_loop_hdr());
    ui.set_active_zone(rt_amp::ui::StageZone::kFxLoop);
    ui.compute_layout_only();
    CHECK(ui.active_zone() == rt_amp::ui::StageZone::kFxLoop);
    const auto* loop_card = find_card(loop_mod_uid);
    CHECK(loop_card != nullptr);
    CHECK(std::fabs((loop_card->rect.x + loop_card->rect.w * 0.5f) - ui.layout().board_pivot_x) < 2.0f);
    if (!render_png(ui, v11_dir / "v11_fx_loop_split_2x.png")) return false;
    bridge.remove_chain_module(loop_mod_uid);
    ui.sync_from_bridge();
    ui.compute_layout_only();
    CHECK(!has_fx_loop_hdr());

    // 8. Bypassed vs Active Pedals (3PDT stomp press & toggle, opaque dimmed matte, LED off, no arcs)
    bridge.load_new_blank_rig();
    const int32_t act_comp = bridge.add_chain_module(rt_amp::dsp::ModuleType::kComp, 0);
    const int32_t byp_drv = bridge.add_chain_module(rt_amp::dsp::ModuleType::kDrive, 1);
    const int32_t byp_rev = bridge.add_chain_module(rt_amp::dsp::ModuleType::kReverb, 2);
    CHECK(act_comp > 0 && byp_drv > 0 && byp_rev > 0);
    ui.sync_from_bridge();
    ui.set_active_zone(rt_amp::ui::StageZone::kPreFx);
    ui.compute_layout_only();
    {
      const auto* d_card = find_card(byp_drv);
      const auto* r_card = find_card(byp_rev);
      CHECK(d_card != nullptr && r_card != nullptr);
      CHECK(d_card->is_stomp_3pdt && r_card->is_stomp_3pdt);
      ui.on_pointer_down(d_card->power_btn.x + d_card->power_btn.w * 0.5f,
                         d_card->power_btn.y + d_card->power_btn.h * 0.5f, 1u, 0u, 6.0);
      ui.on_pointer_up(d_card->power_btn.x + d_card->power_btn.w * 0.5f,
                       d_card->power_btn.y + d_card->power_btn.h * 0.5f, 1u, 0u);
      CHECK(!find_card(byp_drv)->enabled);
      CHECK(find_card(act_comp)->enabled);
    }
    if (!render_png(ui, v11_dir / "v11_bypassed_pedals_2x.png")) return false;

    // 9. Extra Pedals QA (Phaser + Fuzz NAM + NAM Pedal side by side in Pre FX)
    bridge.load_new_blank_rig();
    const int32_t qa_ph = bridge.add_chain_module(rt_amp::dsp::ModuleType::kPhaser, 0);
    const int32_t qa_fz = bridge.add_chain_module(rt_amp::dsp::ModuleType::kFuzz, 1);
    const int32_t qa_nam = bridge.add_chain_module(rt_amp::dsp::ModuleType::kNamPedal, 2);
    CHECK(qa_ph > 0 && qa_fz > 0 && qa_nam > 0);
    bridge.set_slot_fuzz_factory_nam(qa_fz, 0);
    bridge.set_slot_custom_nam(qa_nam, "/Users/test/NAMs/5150_Red.nam");
    ui.sync_from_bridge();
    ui.set_active_zone(rt_amp::ui::StageZone::kPreFx);
    ui.compute_layout_only();
    CHECK(ui.board_max_scroll() > 0.5f);  // Continuous stage includes Amp + Cab after Pre FX pedals
    CHECK(!ui.layout().board_scrubber_track.empty());
    if (!render_png(ui, v11_dir / "v11_extra_pedals_qa_2x.png")) return false;

    // 10. TipRig v1.1 Polish Invariants + Modules + Cab A-Z Spotlight Snapshots
    // 10a. Amp stationary < > arrows across different amp model name lengths
    bridge.load_master(0);
    ui.sync_from_bridge();
    const int32_t v11_amp_uid = find_uid(rt_amp::dsp::ModuleType::kAmp);
    CHECK(v11_amp_uid > 0);
    ui.select_slot_uid(v11_amp_uid);
    ui.set_active_zone(rt_amp::ui::StageZone::kAmp);
    ui.compute_layout_only();
    {
      const auto* amp_c0 = find_card(v11_amp_uid);
      CHECK(amp_c0 != nullptr);
      const auto prev0 = amp_c0->model_prev_btn;
      const auto next0 = amp_c0->model_next_btn;
      CHECK(!prev0.empty() && !next0.empty());
      for (int step = 0; step < 2; ++step) {
        const auto* amp_cs = find_card(v11_amp_uid);
        CHECK(amp_cs != nullptr);
        ui.on_pointer_down(amp_cs->model_next_btn.x + amp_cs->model_next_btn.w * 0.5f,
                           amp_cs->model_next_btn.y + amp_cs->model_next_btn.h * 0.5f,
                           1u, 0u, 7.0 + step * 0.2);
        ui.on_pointer_up(amp_cs->model_next_btn.x + amp_cs->model_next_btn.w * 0.5f,
                         amp_cs->model_next_btn.y + amp_cs->model_next_btn.h * 0.5f, 1u, 0u);
        ui.compute_layout_only();
        const auto* amp_after = find_card(v11_amp_uid);
        CHECK(amp_after != nullptr);
        CHECK(std::fabs(amp_after->model_prev_btn.x - prev0.x) < 0.01f);
        CHECK(std::fabs(amp_after->model_prev_btn.w - prev0.w) < 0.01f);
        CHECK(std::fabs(amp_after->model_next_btn.x - next0.x) < 0.01f);
        CHECK(std::fabs(amp_after->model_next_btn.w - next0.w) < 0.01f);
      }
    }

    // 10b. Clean continuous stage: zero floating top zone tabs, straight zone headers + cancel_resize_drag
    {
      CHECK(ui.layout().zone_tabs.empty());
      CHECK(ui.layout().ab_bar_rect.empty());
      CHECK(!ui.layout().board_zone_headers.empty());
      ui.cancel_resize_drag();
      CHECK(!ui.is_dragging_resize());
    }

    // 10c. Modules tab 2-column grid renders all 21 FX modules cleanly (includes Rotary, Bass Driver & Multiband Drive)
    ui.set_sidebar_tab(rt_amp::ui::SidebarTab::kModules);
    ui.compute_layout_only();
    CHECK(ui.layout().sidebar_mods.size() == 21u);
    CHECK(ui.layout().sidebar_mods.back().rect.y > ui.layout().sidebar_mods.front().rect.y);
    if (!render_png(ui, v11_dir / "v11_modules_tab_2x.png")) return false;
    ui.set_sidebar_tab(rt_amp::ui::SidebarTab::kPresets);

    // 10d. Cab A-Z Spotlight without category chips (All | Factory | My IRs | Tone3000 scope)
    const int32_t v11_cab_uid = find_uid(rt_amp::dsp::ModuleType::kCab);
    CHECK(v11_cab_uid > 0);
    ui.open_spotlight(rt_amp::ui::SpotlightTarget::kCabAIr, v11_cab_uid);
    ui.finish_spotlight_anim_for_test();
    ui.compute_layout_only();
    CHECK(ui.layout().spotlight_chips.empty());
    CHECK(ui.layout().spotlight_scopes.size() == 4u);
    if (!render_png(ui, v11_dir / "v11_spotlight_cab_2x.png")) return false;
    {
      auto low_ascii = [](const std::string& s) {
        std::string r = s;
        for (char& ch : r) {
          if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch + 32);
        }
        return r;
      };
      std::string prev_ir;
      bool has_factory_ir = false;
      for (const auto& sr : ui.layout().spotlight_rows) {
        if (!sr.is_user && !sr.is_clear) {
          const std::string cur_ir = low_ascii(sr.label);
          if (has_factory_ir) CHECK(prev_ir <= cur_ir);
          prev_ir = cur_ir;
          has_factory_ir = true;
        }
      }
      CHECK(has_factory_ir);
    }
    ui.close_spotlight();

    // 10e. Right-click pedal menu opens below cursor & Delete stays in Pre FX when empty
    bridge.load_new_blank_rig();
    const int32_t solo_comp = bridge.add_chain_module(rt_amp::dsp::ModuleType::kComp, 0);
    CHECK(solo_comp > 0);
    ui.sync_from_bridge();
    ui.set_active_zone(rt_amp::ui::StageZone::kPreFx);
    ui.compute_layout_only();
    {
      const auto* scard = find_card(solo_comp);
      CHECK(scard != nullptr);
      const float click_x = scard->rect.x + 25.0f;
      const float click_y = scard->rect.y + 20.0f;
      ui.on_pointer_down(click_x, click_y, 2u, 0u, 8.0);
      ui.on_pointer_up(click_x, click_y, 2u, 0u);
      BLImage tmp;
      ui.render(tmp, 1.0f);
      CHECK(ui.layout().menu_popup_rect.y >= click_y - 1.0f);
      bool clicked_delete = false;
      for (const auto& mi : ui.layout().menu_items) {
        if (mi.action_kind == 5 && mi.item_index == 3) {
          ui.on_pointer_down(mi.rect.x + mi.rect.w * 0.5f, mi.rect.y + mi.rect.h * 0.5f, 1u, 0u, 8.2);
          ui.on_pointer_up(mi.rect.x + mi.rect.w * 0.5f, mi.rect.y + mi.rect.h * 0.5f, 1u, 0u);
          clicked_delete = true;
          break;
        }
      }
      CHECK(clicked_delete);
      CHECK(ui.active_zone() == rt_amp::ui::StageZone::kPreFx);
    }

    // 10f. Knob drag hover lock exercise across adjacent knobs
    const int32_t kdrag_comp = bridge.add_chain_module(rt_amp::dsp::ModuleType::kComp, 0);
    const int32_t kdrag_drv = bridge.add_chain_module(rt_amp::dsp::ModuleType::kDrive, 1);
    CHECK(kdrag_comp > 0 && kdrag_drv > 0);
    ui.sync_from_bridge();
    ui.set_active_zone(rt_amp::ui::StageZone::kPreFx);
    ui.compute_layout_only();
    {
      const auto* kcard = find_card(kdrag_comp);
      CHECK(kcard != nullptr);
      std::vector<rt_amp::ui::UiRect> ed_knobs;
      for (const auto& kh : ui.layout().knobs) {
        if (kh.group_id == 0 &&
            kcard->rect.contains(kh.cell_rect.x + kh.cell_rect.w * 0.5f,
                                 kh.cell_rect.y + kh.cell_rect.h * 0.5f)) {
          ed_knobs.push_back(kh.cell_rect);
        }
      }
      CHECK(ed_knobs.size() >= 2u);
      const auto k0 = ed_knobs[0];
      const auto k1 = ed_knobs[1];
      ui.on_pointer_down(k0.x + k0.w * 0.5f, k0.y + k0.h * 0.5f, 1u, 0u, 9.0);
      ui.on_pointer_move(k1.x + k1.w * 0.5f, k1.y + k1.h * 0.5f, 0u);
      BLImage tmp;
      ui.render(tmp, 1.0f);
      ui.on_pointer_up(k1.x + k1.w * 0.5f, k1.y + k1.h * 0.5f, 1u, 0u);
    }

    return true;
  };
  if (!verify_v11_snapshots()) return 1;

  auto verify_v13_snapshots = [&]() -> bool {
    const fs::path v11_dir = "/Volumes/OTIS/Claude Outputs/Reapertips/RT Amp/ui_snapshots_v11";
    const fs::path temp_root = fs::temp_directory_path() / "rt_amp_ui_snap_v13";
    fs::remove_all(temp_root);
    fs::create_directories(temp_root);

    MockUiBridge bridge(temp_root);
    auto& s = bridge.snap_mut();
    s.is_standalone = true;
    s.midi_active_device_name = "K-Board";
    s.audio_state.is_standalone = true;
    s.audio_state.input_devices = {"EVO 8", "MacBook Pro Microphone"};
    s.audio_state.active_input_device = 0;
    s.audio_state.input_channels = {"Input 1 (Inst · Mono)", "Input 2 (Mono)", "Input 1-2 (Stereo)"};
    s.audio_state.active_input_channel = 0;
    s.audio_state.output_devices = {"EVO 8", "Mac Studio Speakers"};
    s.audio_state.active_output_device = 0;
    s.audio_state.sample_rates = {44100, 48000, 96000};
    s.audio_state.active_sample_rate = 44100;
    s.audio_state.buffer_sizes = {32, 64, 128, 256};
    s.audio_state.active_buffer_size = 64;
    s.audio_state.raw_input_peak = 0.42f;
    s.audio_state.midi_inputs = {{"K-Board", true, true}, {"IAC Driver Bus 1", false, false}};
    s.midi_mappings = {
        {rt_amp::midi::MidiMsgKind::kNote, 0, 60, rt_amp::midi::MidiTargetKind::kPreset,
         "factory:clean_blackface_spring_deluxe", "Blackface Spring Deluxe", "Clean", 0, {}},
        {rt_amp::midi::MidiMsgKind::kNote, 0, 61, rt_amp::midi::MidiTargetKind::kPreset,
         "factory:clean_chic_studio_funk", "Chic Studio Funk", "Clean", 0, {}},
        {rt_amp::midi::MidiMsgKind::kNote, 0, 62, rt_amp::midi::MidiTargetKind::kPreset,
         "factory:crunch_chime_ac10_breakup", "Chime AC10 Breakup", "Crunch", 0, {}},
        {rt_amp::midi::MidiMsgKind::kNote, 0, 63, rt_amp::midi::MidiTargetKind::kPreset,
         "factory:crunch_classic_orange_rock", "Classic Orange Rock", "Crunch", 0, {}},
        {rt_amp::midi::MidiMsgKind::kNote, 0, 64, rt_amp::midi::MidiTargetKind::kPreset,
         s.active_preset_id, "5153 Natural Amp Wall", "Distortion", 0, {}},
        {rt_amp::midi::MidiMsgKind::kNote, 0, 65, rt_amp::midi::MidiTargetKind::kPreset,
         "factory:dist_herbert_djent_cut", "Herbert Djent Cut", "Distortion", 0, {}},
        {rt_amp::midi::MidiMsgKind::kNote, 0, 66, rt_amp::midi::MidiTargetKind::kPreset,
         "factory:dist_modern_metalcore_5153", "Modern Metalcore 5153", "Distortion", 0, {}},
        {rt_amp::midi::MidiMsgKind::kNote, 0, 67, rt_amp::midi::MidiTargetKind::kPreset,
         "factory:lead_creamy_5153_solo", "Creamy 5153 Solo", "Lead", 0, {}},
        {rt_amp::midi::MidiMsgKind::kNote, 0, 69, rt_amp::midi::MidiTargetKind::kPreset,
         "factory:lead_liquid_singing_slo", "Liquid Singing SLO", "Lead", 0, {}},
        {rt_amp::midi::MidiMsgKind::kNote, 0, 80, rt_amp::midi::MidiTargetKind::kPrevPreset, {},
         {}, {}, 0, "Previous Preset"},
        {rt_amp::midi::MidiMsgKind::kNote, 0, 82, rt_amp::midi::MidiTargetKind::kNextPreset, {},
         {}, {}, 0, "Next Preset"},
        {rt_amp::midi::MidiMsgKind::kCc, 0, 64, rt_amp::midi::MidiTargetKind::kSlotBypass, {},
         {}, {}, 2, "Drive"},
        {rt_amp::midi::MidiMsgKind::kCc, 0, 74, rt_amp::midi::MidiTargetKind::kParamControl, {},
         {}, {}, 0, "Gate Threshold", 0xFFu, rt_amp::kParamGateThresholdDb, -1, -92.0, -15.0},
        {rt_amp::midi::MidiMsgKind::kNote, 0, 84, rt_amp::midi::MidiTargetKind::kGateToggle, {},
         {}, {}, 0, "Gate Toggle"},
    };

    rt_amp::ui::UiRenderer ui(&bridge);
    ui.sync_from_bridge();

    // 1. 296 px Slide-up MIDI Keyboard Dock + Right-click key menu + Alt+Click clear
    ui.open_midi_dock(false);
    if (!render_png(ui, v11_dir / "v13_midi_keyboard_dock_2x.png")) return false;
    CHECK(ui.layout().midi_dock_rect.h == 296.0f);
    CHECK(ui.layout().midi_keys.size() == 25u);
    CHECK(ui.layout().hdr_midi_btn.empty() && ui.layout().hdr_settings_btn.empty());
    CHECK(!ui.layout().util_midi_btn.empty() && !ui.layout().util_settings_btn.empty());

    // Find mapped key E4 (note 64) and verify right-click opens kMidiKeyMenu (not editor_canvas!)
    rt_amp::ui::UiRect e4_rect{};
    for (const auto& mk : ui.layout().midi_keys) {
      if (mk.note == 64) {
        e4_rect = mk.rect;
        break;
      }
    }
    CHECK(!e4_rect.empty());
    ui.on_pointer_down(e4_rect.x + e4_rect.w * 0.5f, e4_rect.y + e4_rect.h * 0.8f, 2u, 0u, 1.0);
    ui.on_pointer_up(e4_rect.x + e4_rect.w * 0.5f, e4_rect.y + e4_rect.h * 0.8f, 2u, 0u);
    {
      BLImage tmp;
      ui.render(tmp, 1.0f);
      CHECK(!ui.layout().menu_popup_rect.empty());
      bool has_next = false, has_clear = false;
      for (const auto& mi : ui.layout().menu_items) {
        if (mi.action_kind == 15 && mi.item_index == 1) has_next = true;
        if (mi.action_kind == 15 && mi.item_index == 6) has_clear = true;
      }
      CHECK(has_next && has_clear);
      // Dismiss popup outside before Alt+Click check
      ui.on_pointer_down(10.0f, 10.0f, 1u, 0u, 1.1);
      ui.on_pointer_up(10.0f, 10.0f, 1u, 0u);
    }

    // Alt+Click clears mapped E4 directly
    ui.on_pointer_down(e4_rect.x + e4_rect.w * 0.5f, e4_rect.y + e4_rect.h * 0.8f, 1u,
                       rt_amp::ui::kModAlt, 1.2);
    ui.on_pointer_up(e4_rect.x + e4_rect.w * 0.5f, e4_rect.y + e4_rect.h * 0.8f, 1u,
                     rt_amp::ui::kModAlt);
    CHECK(bridge.last_cleared_midi_note == 64);

    // 2. 296 px Slide-up MIDI List View (6 full rows visible + "+ Add" button & menu)
    ui.open_midi_dock(true);
    if (!render_png(ui, v11_dir / "v13_midi_list_dock_2x.png")) return false;
    CHECK(ui.layout().midi_list_rows.size() >= 6u);
    CHECK(!ui.layout().midi_dock_add_btn.empty());
    ui.on_pointer_down(ui.layout().midi_dock_add_btn.x + 12.0f,
                       ui.layout().midi_dock_add_btn.y + 10.0f, 1u, 0u, 1.4);
    ui.on_pointer_up(ui.layout().midi_dock_add_btn.x + 12.0f,
                     ui.layout().midi_dock_add_btn.y + 10.0f, 1u, 0u);
    {
      BLImage tmp;
      ui.render(tmp, 1.0f);
      CHECK(!ui.layout().menu_popup_rect.empty());
      bool has_gate_toggle = false, has_gate_cc = false;
      for (const auto& mi : ui.layout().menu_items) {
        if (mi.action_kind == 16 && mi.item_index == 3) has_gate_toggle = true;
        if (mi.action_kind == 16 && mi.item_index == 6) has_gate_cc = true;
      }
      CHECK(has_gate_toggle && has_gate_cc);
      ui.on_key_down(27u, 0u);
    }

    // 3. Audio & MIDI Settings Sheet
    ui.close_midi_dock();
    // Right-click Gate Threshold knob opens kKnobContextMenu with Learn MIDI CC
    for (const auto& kh : ui.layout().knobs) {
      if (kh.group_id == 1 && kh.spec.param_id == rt_amp::kParamGateThresholdDb) {
        ui.on_pointer_down(kh.cell_rect.x + kh.cell_rect.w * 0.5f,
                           kh.cell_rect.y + kh.cell_rect.h * 0.5f, 2u, 0u, 1.6);
        ui.on_pointer_up(kh.cell_rect.x + kh.cell_rect.w * 0.5f,
                         kh.cell_rect.y + kh.cell_rect.h * 0.5f, 2u, 0u);
        BLImage tmp;
        ui.render(tmp, 1.0f);
        bool has_learn_cc = false;
        for (const auto& mi : ui.layout().menu_items) {
          if (mi.action_kind == 18 && mi.item_index == 0) has_learn_cc = true;
        }
        CHECK(has_learn_cc);
        ui.on_key_down(27u, 0u);
        break;
      }
    }
    ui.open_audio_settings_modal();
    if (!render_png(ui, v11_dir / "v13_audio_settings_sheet_2x.png")) return false;
    CHECK(ui.layout().audio_sheet_rect.h > 280.0f);
    CHECK(ui.layout().audio_midi_devs.size() == 2u);

    // 3b. Windows ASIO Audio & MIDI Settings sheet (Driver + Audio Device + Control Panel)
    {
      const auto saved_audio = s.audio_state;
      s.audio_state.audio_drivers = {"ASIO", "WASAPI (Exclusive)", "WASAPI (Shared)"};
      s.audio_state.active_audio_driver = 0;
      s.audio_state.driver_is_single_device = true;
      s.audio_state.driver_has_control_panel = true;
      s.audio_state.buffer_size_managed_by_driver = true;
      s.audio_state.input_devices = {"Tandem ASIO", "Audient USB Audio ASIO Driver"};
      s.audio_state.active_input_device = 0;
      s.audio_state.input_channels = {"GX MAIN (Mono)", "GX DRY (Mono)", "GX DRY / GX DRY(R) (Stereo)"};
      s.audio_state.active_input_channel = 1;
      s.audio_state.output_devices = {"EVO Main Output 1 / 2", "EVO Line 3 / 4"};
      s.audio_state.active_output_device = 0;
      s.audio_state.sample_rates = {44100, 48000, 96000};
      s.audio_state.active_sample_rate = 48000;
      s.audio_state.buffer_sizes = {64};
      s.audio_state.active_buffer_size = 64;
      s.audio_state.input_muted = false;
      s.audio_state.raw_input_peak = 0.42f;
      ui.sync_from_bridge();
      if (!render_png(ui, v11_dir / "v14_audio_settings_win_asio_2x.png")) return false;
      CHECK(!ui.layout().audio_driver_dd.empty());
      CHECK(!ui.layout().audio_ctrl_panel_btn.empty());
      s.audio_state = saved_audio;
      ui.sync_from_bridge();
    }

    // 4. MIDI Learn Listening Banner
    ui.on_key_down(27u, 0u);  // Esc closes Audio modal
    s.midi_learn_active = true;
    s.midi_learn_label = "5153 Natural Amp Wall";
    ui.sync_from_bridge();
    if (!render_png(ui, v11_dir / "v13_midi_learn_banner_2x.png")) return false;
    CHECK(!ui.layout().midi_learn_banner_rect.empty());

    // 5. Header geometry alignment (clean Stage Horizon logo only) + Utility Strip MIDI/Settings
    s.midi_learn_active = false;
    s.ui_zoom = 1.08f;
    ui.sync_from_bridge();
    {
      const auto& br = ui.layout().hdr_brand_btn;
      CHECK(!br.empty());
      CHECK(ui.layout().hdr_midi_btn.empty() && ui.layout().hdr_settings_btn.empty());
      CHECK(!ui.layout().util_midi_btn.empty() && !ui.layout().util_settings_btn.empty());
      CHECK(br.w >= 120.0f && br.w <= 150.0f);  // 1.2x Stage Horizon vector logo
      ui.on_pointer_move(br.x + br.w * 0.5f, br.y + br.h * 0.5f, 0u);
      if (!render_png(ui, v11_dir / "v13_header_brand_hover_2x.png")) return false;
    }
    s.ui_zoom = 1.0f;
    ui.sync_from_bridge();

    // 6. Option B Collapsible Studio Tree QA snapshots (13.2px/27px, no +New Section, Calm Tone3000 footer)
    bridge.create_preset_folder("Live Set");
    ui.sync_from_bridge();
    ui.set_sidebar_section_expanded("Distortion", false);
    ui.set_sidebar_section_expanded("Live Set", false);
    if (!render_png(ui, v11_dir / "v13_sidebar_tree_collapsed_2x.png")) return false;
    ui.set_sidebar_section_expanded("Distortion", true);
    if (!render_png(ui, v11_dir / "v13_sidebar_tree_expanded_2x.png")) return false;

    // 7. Spotlight Header Folder Icon + User Asset Right-Click Menu + Rename & Trash
    const int amp_idx = s.chain.find_first_index(rt_amp::dsp::ModuleType::kAmp);
    CHECK(amp_idx >= 0);
    const int32_t amp_uid = s.chain.slots[static_cast<size_t>(amp_idx)].uid;
    ui.open_spotlight(rt_amp::ui::SpotlightTarget::kAmpModel, amp_uid);
    ui.finish_spotlight_anim_for_test();
    {
      BLImage tmp;
      ui.render(tmp, 1.0f);
    }
    CHECK(!ui.layout().spotlight_folder_btn.empty());
    ui.on_pointer_down(ui.layout().spotlight_folder_btn.x + 8.0f,
                       ui.layout().spotlight_folder_btn.y + 8.0f, 1u, 0u, 2.0);
    ui.on_pointer_up(ui.layout().spotlight_folder_btn.x + 8.0f,
                     ui.layout().spotlight_folder_btn.y + 8.0f, 1u, 0u);
    CHECK(bridge.last_opened_assets_folder_ir == 0);

    std::string first_user_path;
    rt_amp::ui::UiRect first_user_rect{};
    for (const auto& sr : ui.layout().spotlight_rows) {
      if (sr.is_user) {
        first_user_path = sr.path;
        first_user_rect = sr.rect;
        break;
      }
    }
    CHECK(!first_user_path.empty());
    ui.on_pointer_down(first_user_rect.x + 24.0f, first_user_rect.y + 12.0f, 2u, 0u, 2.1);
    ui.on_pointer_up(first_user_rect.x + 24.0f, first_user_rect.y + 12.0f, 2u, 0u);
    CHECK(ui.active_overlay() == rt_amp::ui::OverlayKind::kAssetContextMenu);
    if (!render_png(ui, v11_dir / "v13_spotlight_asset_menu_2x.png")) return false;

    // Rename via context menu item 4 -> modal
    bool triggered_rename = false;
    for (const auto& mi : ui.layout().menu_items) {
      if (mi.action_kind == 20 && mi.item_index == 4) {
        ui.on_pointer_down(mi.rect.x + 12.0f, mi.rect.y + 8.0f, 1u, 0u, 2.2);
        ui.on_pointer_up(mi.rect.x + 12.0f, mi.rect.y + 8.0f, 1u, 0u);
        triggered_rename = true;
        break;
      }
    }
    CHECK(triggered_rename);
    CHECK(ui.active_overlay() == rt_amp::ui::OverlayKind::kRenameAssetModal);
    ui.text_select_all();
    CHECK(ui.text_paste("5150_Renamed"));
    CHECK(ui.on_key_down(13u, 0u));
    CHECK(ui.active_overlay() == rt_amp::ui::OverlayKind::kNone);
    CHECK(bridge.user_nams_[0].display_name == "5150_Renamed");
    {
      BLImage tmp;
      ui.render(tmp, 1.0f);
    }

    // Trash via right-click -> item 6
    ui.on_pointer_down(first_user_rect.x + 24.0f, first_user_rect.y + 12.0f, 2u, 0u, 2.3);
    ui.on_pointer_up(first_user_rect.x + 24.0f, first_user_rect.y + 12.0f, 2u, 0u);
    {
      BLImage tmp;
      ui.render(tmp, 1.0f);
    }
    const size_t nams_before_trash = bridge.user_nams_.size();
    bool triggered_trash = false;
    for (const auto& mi : ui.layout().menu_items) {
      if (mi.action_kind == 20 && mi.item_index == 6) {
        ui.on_pointer_down(mi.rect.x + 12.0f, mi.rect.y + 8.0f, 1u, 0u, 2.4);
        ui.on_pointer_up(mi.rect.x + 12.0f, mi.rect.y + 8.0f, 1u, 0u);
        triggered_trash = true;
        break;
      }
    }
    CHECK(triggered_trash);
    CHECK(bridge.user_nams_.size() == nams_before_trash - 1u);
    ui.close_spotlight();

    // 8. Full Rig NAM Drop Modal on active FX chain -> Start Blank Rig clears FX & loads NAM
    bridge.load_master(0);  // Rhythm 1 has Pre/Post FX
    ui.set_active_zone(rt_amp::ui::StageZone::kAmp);
    ui.sync_from_bridge();
    ui.compute_layout_only();
    CHECK(ui.snapshot().chain.fx_count() > 0);
    const fs::path full_rig_file = temp_root / "Friedman_BE100_FullRig.nam";
    {
      std::ofstream ofs(full_rig_file);
      ofs << "{}";
    }
    CHECK(ui.on_file_drop(ui.layout().editor_canvas.x + ui.layout().editor_canvas.w * 0.5f,
                          260.0f, full_rig_file.string()));
    CHECK(ui.active_overlay() == rt_amp::ui::OverlayKind::kFullRigDropModal);
    if (!render_png(ui, v11_dir / "v13_full_rig_drop_modal_2x.png")) return false;
    ui.on_pointer_down(ui.layout().modal_confirm_btn.x + 20.0f,
                       ui.layout().modal_confirm_btn.y + 12.0f, 1u, 0u, 2.6);
    ui.on_pointer_up(ui.layout().modal_confirm_btn.x + 20.0f,
                     ui.layout().modal_confirm_btn.y + 12.0f, 1u, 0u);
    CHECK(ui.active_overlay() == rt_amp::ui::OverlayKind::kNone);
    CHECK(ui.snapshot().chain.fx_count() == 0);
    CHECK(ui.snapshot().custom_amp_nam_name == "Friedman_BE100_FullRig.nam");

    // 9. Cab A / Cab B Hover Drop Zones + Batch .wav Import
    ui.set_active_zone(rt_amp::ui::StageZone::kCab);
    {
      BLImage tmp;
      ui.render(tmp, 1.0f);
    }
    CHECK(!ui.layout().editor_cab_b_dd.empty());
    ui.on_file_drag_hover(ui.layout().editor_cab_b_dd.x + 40.0f,
                          ui.layout().editor_cab_b_dd.y + 10.0f, true);
    if (!render_png(ui, v11_dir / "v13_cab_ab_drop_zones_2x.png")) return false;
    ui.on_file_drag_leave();

    const fs::path ir1 = temp_root / "Batch_IR_1.wav";
    const fs::path ir2 = temp_root / "Batch_IR_2.wav";
    {
      std::ofstream(ir1) << "RIFF";
      std::ofstream(ir2) << "RIFF";
    }
    CHECK(ui.on_files_drop(120.0f, 260.0f, {ir1.string(), ir2.string()}));
    CHECK(ui.spotlight_target() == rt_amp::ui::SpotlightTarget::kCabAIr);
    CHECK(ui.snapshot().custom_cab_a_ir_name == "Batch_IR_1.wav");
    ui.close_spotlight();

    // 10. Tone3000 2-line Wrapped Actionable Error Banner + Unconfigured Fallback in Presets Sidebar
    s.tone3000_configured = true;
    s.tone3000_stage = 5u;
    s.tone3000_error = "Cannot connect to TONE3000 right now. Check your internet connection.";
    ui.sync_from_bridge();
    ui.compute_layout_only();
    {
      const auto& br = ui.layout().preset_t3k_banner_rect;
      const auto& rb = ui.layout().preset_t3k_retry_btn;
      const auto& wb = ui.layout().preset_t3k_web_btn;
      const auto& cb = ui.layout().preset_t3k_cancel_btn;
      CHECK(!br.empty() && !rb.empty() && !wb.empty() && !cb.empty());
      auto inside = [&](const rt_amp::ui::UiRect& r) {
        return r.x >= br.x && r.y >= br.y && (r.x + r.w <= br.x + br.w + 0.5f) &&
               (r.y + r.h <= br.y + br.h + 0.5f);
      };
      CHECK(inside(rb) && inside(wb) && inside(cb));
      CHECK(!rects_overlap(rb, wb) && !rects_overlap(wb, cb) && !rects_overlap(rb, cb));
      if (!render_png(ui, v11_dir / "v13_preset_t3k_error_2x.png")) return false;

      const int prev_start = bridge.t3k_start_calls;
      ui.on_pointer_down(rb.x + 8.0f, rb.y + 8.0f, 1u, 0u, 3.0);
      ui.on_pointer_up(rb.x + 8.0f, rb.y + 8.0f, 1u, 0u);
      CHECK(bridge.t3k_start_calls == prev_start + 1);

      const int prev_web = bridge.t3k_web_calls;
      const int prev_dismiss = bridge.t3k_dismiss_calls;
      ui.on_pointer_down(wb.x + 8.0f, wb.y + 8.0f, 1u, 0u, 3.1);
      ui.on_pointer_up(wb.x + 8.0f, wb.y + 8.0f, 1u, 0u);
      CHECK(bridge.t3k_web_calls == prev_web + 1);
      CHECK(bridge.t3k_dismiss_calls == prev_dismiss + 1);
    }
    // Re-show error and test Dismiss
    s.tone3000_stage = 5u;
    s.tone3000_error = "Temporary error";
    ui.sync_from_bridge();
    ui.compute_layout_only();
    {
      const auto& cb = ui.layout().preset_t3k_cancel_btn;
      const int prev_dismiss = bridge.t3k_dismiss_calls;
      ui.on_pointer_down(cb.x + 8.0f, cb.y + 8.0f, 1u, 0u, 3.2);
      ui.on_pointer_up(cb.x + 8.0f, cb.y + 8.0f, 1u, 0u);
      CHECK(bridge.t3k_dismiss_calls == prev_dismiss + 1);
      CHECK(ui.snapshot().tone3000_stage == 0u);
    }
    // Tone3000 tab footer removed; Open tone3000.com lives inside @username Account Menu
    ui.set_sidebar_tab(rt_amp::ui::SidebarTab::kTone3000);
    s.tone3000_configured = false;
    s.t3k_logged_in = true;
    s.t3k_username = "alejandrohf95";
    s.t3k_gear = 1u;
    ui.sync_from_bridge();
    ui.compute_layout_only();
    {
      CHECK(ui.layout().t3k_explore_btn.empty());
      const auto& ab = ui.layout().t3k_account_btn;
      CHECK(!ab.empty());
      ui.on_pointer_down(ab.x + ab.w * 0.5f, ab.y + ab.h * 0.5f, 1u, 0u, 3.3);
      ui.on_pointer_up(ab.x + ab.w * 0.5f, ab.y + ab.h * 0.5f, 1u, 0u);
      CHECK(ui.active_overlay() == rt_amp::ui::OverlayKind::kT3kAccountMenu);
      BLImage tmp_cat(rt_amp::ui::kWinWidth, rt_amp::ui::kWinHeight, BL_FORMAT_PRGB32);
      ui.render(tmp_cat, 1.0f);
      const int prev_cat = bridge.t3k_full_catalog_calls;
      bool clicked_web = false;
      for (const auto& mi : ui.layout().menu_items) {
        if (mi.action_kind == 26 && mi.item_index == 2) {
          ui.on_pointer_down(mi.rect.x + 12.0f, mi.rect.y + 10.0f, 1u, 0u, 3.4);
          clicked_web = true;
          break;
        }
      }
      CHECK(clicked_web);
      CHECK(bridge.t3k_full_catalog_calls == prev_cat + 1);
      CHECK(bridge.last_t3k_catalog_gear == 1u);
    }
    s.tone3000_configured = true;
    ui.set_sidebar_tab(rt_amp::ui::SidebarTab::kPresets);

    // 11. Pending T3K New Rig prompts when current preset is dirty
    bridge.load_master(0);
    s.preset_dirty = true;
    s.pending_t3k_new_rig_path = "/tmp/Soldano_SLO_Custom.nam";
    s.pending_t3k_new_rig_name = "Soldano SLO 100";
    ui.sync_from_bridge();
    CHECK(ui.active_overlay() == rt_amp::ui::OverlayKind::kT3kNewRigConfirmModal);
    if (!render_png(ui, v11_dir / "v13_t3k_new_rig_confirm_2x.png")) return false;
    {
      const auto& mb = ui.layout().modal_box_rect;
      const auto& cb = ui.layout().modal_cancel_btn;
      const auto& db = ui.layout().modal_discard_btn;
      const auto& sb = ui.layout().modal_confirm_btn;
      CHECK(!cb.empty() && !db.empty() && !sb.empty());
      CHECK(!rects_overlap(cb, db) && !rects_overlap(db, sb) && !rects_overlap(cb, sb));
      CHECK(cb.x >= mb.x && sb.x + sb.w <= mb.x + mb.w + 0.5f);

      // Save & Load on a blank rig opens Save As, and saving triggers apply_pending_t3k_new_rig
      s.active_preset_id = "blank";
      ui.sync_from_bridge();
      ui.on_pointer_down(sb.x + 12.0f, sb.y + 12.0f, 1u, 0u, 3.5);
      ui.on_pointer_up(sb.x + 12.0f, sb.y + 12.0f, 1u, 0u);
      CHECK(ui.active_overlay() == rt_amp::ui::OverlayKind::kSaveAsModal);
      ui.text_select_all();
      CHECK(ui.text_paste("My Saved Before T3K"));
      const int prev_apply = bridge.t3k_apply_new_rig_calls;
      CHECK(ui.on_key_down(13u, 0u));
      CHECK(bridge.t3k_apply_new_rig_calls == prev_apply + 1);
      CHECK(ui.active_overlay() == rt_amp::ui::OverlayKind::kNone);
    }

    // 12. Right-click Custom Preset Section -> Rename Section & Delete Section (with non-empty Trash confirm)
    ui.set_sidebar_tab(rt_amp::ui::SidebarTab::kPresets);
    ui.set_sidebar_section_expanded("Distortion", false);
    ui.sync_from_bridge();
    {
      BLImage tmp;
      ui.render(tmp, 1.0f);
    }
    rt_amp::ui::UiRect live_hdr{};
    rt_amp::ui::UiRect dist_hdr{};
    for (const auto& h : ui.layout().sidebar_section_headers) {
      if (h.section == "Live Set") live_hdr = h.rect;
      if (h.section == "Distortion") dist_hdr = h.rect;
    }
    CHECK(!live_hdr.empty() && !dist_hdr.empty());
    // Factory section has NO Rename/Delete items
    ui.on_pointer_down(dist_hdr.x + 24.0f, dist_hdr.y + 12.0f, 2u, 0u, 3.6);
    ui.on_pointer_up(dist_hdr.x + 24.0f, dist_hdr.y + 12.0f, 2u, 0u);
    {
      BLImage tmp;
      ui.render(tmp, 1.0f);
      bool has_ren_or_del = false;
      for (const auto& mi : ui.layout().menu_items) {
        if (mi.action_kind == 19 && (mi.item_index == 2 || mi.item_index == 3)) has_ren_or_del = true;
      }
      CHECK(!has_ren_or_del);
    }
    ui.on_key_down(27u, 0u);

    // Custom section shows Rename Section... & Delete Section
    ui.on_pointer_down(live_hdr.x + 24.0f, live_hdr.y + 12.0f, 2u, 0u, 3.7);
    ui.on_pointer_up(live_hdr.x + 24.0f, live_hdr.y + 12.0f, 2u, 0u);
    if (!render_png(ui, v11_dir / "v13_section_context_menu_2x.png")) return false;
    {
      bool clicked_rename = false;
      for (const auto& mi : ui.layout().menu_items) {
        if (mi.action_kind == 19 && mi.item_index == 2) {
          ui.on_pointer_down(mi.rect.x + 12.0f, mi.rect.y + 8.0f, 1u, 0u, 3.8);
          ui.on_pointer_up(mi.rect.x + 12.0f, mi.rect.y + 8.0f, 1u, 0u);
          clicked_rename = true;
          break;
        }
      }
      CHECK(clicked_rename);
      CHECK(ui.active_overlay() == rt_amp::ui::OverlayKind::kRenameSectionModal);
      ui.text_select_all();
      CHECK(ui.text_paste("Tour Set"));
      CHECK(ui.on_key_down(13u, 0u));
      CHECK(ui.active_overlay() == rt_amp::ui::OverlayKind::kNone);
    }
    // Add a preset into "Tour Set", then right-click -> Delete Section -> confirm Move to Trash
    {
      std::string err;
      CHECK(bridge.save_preset_as("Tour Set", "Tour Opener", "", err));
      ui.sync_from_bridge();
      {
        BLImage tmp;
        ui.render(tmp, 1.0f);
      }
      rt_amp::ui::UiRect tour_hdr{};
      for (const auto& h : ui.layout().sidebar_section_headers) {
        if (h.section == "Tour Set") { tour_hdr = h.rect; break; }
      }
      CHECK(!tour_hdr.empty());
      ui.on_pointer_down(tour_hdr.x + 24.0f, tour_hdr.y + 12.0f, 2u, 0u, 3.9);
      ui.on_pointer_up(tour_hdr.x + 24.0f, tour_hdr.y + 12.0f, 2u, 0u);
      {
        BLImage tmp;
        ui.render(tmp, 1.0f);
      }
      bool clicked_del = false;
      for (const auto& mi : ui.layout().menu_items) {
        if (mi.action_kind == 19 && mi.item_index == 3) {
          ui.on_pointer_down(mi.rect.x + 12.0f, mi.rect.y + 8.0f, 1u, 0u, 4.0);
          ui.on_pointer_up(mi.rect.x + 12.0f, mi.rect.y + 8.0f, 1u, 0u);
          clicked_del = true;
          break;
        }
      }
      CHECK(clicked_del);
      CHECK(ui.active_overlay() == rt_amp::ui::OverlayKind::kDeleteSectionConfirmModal);
      if (!render_png(ui, v11_dir / "v13_delete_section_confirm_2x.png")) return false;
      const auto& db = ui.layout().modal_discard_btn;
      ui.on_pointer_down(db.x + 12.0f, db.y + 12.0f, 1u, 0u, 4.1);
      ui.on_pointer_up(db.x + 12.0f, db.y + 12.0f, 1u, 0u);
      CHECK(ui.active_overlay() == rt_amp::ui::OverlayKind::kNone);
      const auto folders = bridge.preset_folders();
      CHECK(std::find(folders.begin(), folders.end(), "Tour Set") == folders.end());
    }

    // 13. Smart Input Coach Callout (Quiet NAM removed in v1.7.1; Clipping + Hot remain)
    bridge.load_master(0);
    s.input_cal_state = 0u;
    s.input_coach_state = 1u;  // QuietNam intentionally hidden
    s.input_coach_peak_db = -31.4f;
    ui.sync_from_bridge();
    ui.compute_layout_only();
    CHECK(ui.layout().input_coach_rect.empty());

    // Interface Clipping (state 2) -> dismiss via "Got it" stays dismissed for session
    s.input_coach_state = 2u;
    s.input_coach_peak_db = -0.1f;
    ui.sync_from_bridge();
    ui.compute_layout_only();
    CHECK(!ui.layout().input_coach_rect.empty());
    CHECK(!rects_overlap(ui.layout().input_coach_primary_btn, ui.layout().input_coach_secondary_btn));
    if (!render_png(ui, v11_dir / "v13_input_coach_clip_2x.png")) return false;
    {
      const auto& pb = ui.layout().input_coach_primary_btn;
      ui.on_pointer_down(pb.x + 12.0f, pb.y + 10.0f, 1u, 0u, 4.3);
      ui.on_pointer_up(pb.x + 12.0f, pb.y + 10.0f, 1u, 0u);
    }
    s.input_coach_state = 2u;
    ui.sync_from_bridge();
    ui.compute_layout_only();
    CHECK(ui.layout().input_coach_rect.empty());  // dismissed for session

    // Input Knob Hot (state 3) -> Reset 0 dB calls reset_input_gain_unity()
    bridge.set_param_direct(rt_amp::kParamInputGainDb, 14.5);
    s.input_coach_state = 3u;
    s.input_coach_peak_db = -11.2f;
    ui.sync_from_bridge();
    ui.compute_layout_only();
    CHECK(!ui.layout().input_coach_rect.empty());
    CHECK(!rects_overlap(ui.layout().input_coach_primary_btn, ui.layout().input_coach_secondary_btn));
    if (!render_png(ui, v11_dir / "v13_input_coach_hot_2x.png")) return false;
    {
      const auto& sb = ui.layout().input_coach_secondary_btn;
      const int prev_reset = bridge.reset_input_unity_calls;
      ui.on_pointer_down(sb.x + 12.0f, sb.y + 10.0f, 1u, 0u, 4.4);
      ui.on_pointer_up(sb.x + 12.0f, sb.y + 10.0f, 1u, 0u);
      CHECK(bridge.reset_input_unity_calls == prev_reset + 1);
      CHECK(ui.layout().input_coach_rect.empty());
    }

    // 14. NamStage v1.4 Two-Tier Bottom Footer, Stage Horizon Logo, Tuner & Metronome Popovers
    {
      bridge.load_master(0);
      s.is_standalone = true;
      s.active_sample_rate_hz = 48000;
      s.active_buffer_size_samples = 64;
      s.roundtrip_latency_ms = 1.3f;
      s.in_peak_l = 0.25f;
      s.in_peak_r = 0.25f;
      s.out_peak_l = 0.30f;
      s.out_peak_r = 0.30f;
      s.gate_gr_db = 18.0f;
      s.tuner_on = false;
      s.tuner_live_bar_enabled = false;
      s.tuner_has_pitch = true;
      s.tuner_note_index = 2;  // D
      s.tuner_octave = 3;
      s.tuner_cents = 0.0f;
      s.tuner_freq_hz = 146.83f;
      s.tuner_ref_hz = 440.0f;
      s.metronome_on = false;
      s.metronome_bpm = 120.0f;
      s.metronome_time_sig_num = 4;
      s.metronome_time_sig_den = 4;
      s.metronome_sound = 3;  // Marimba
      s.metronome_rhythm = 0;
      s.metronome_volume_db = 0.0f;
      s.metronome_pan = 0.0f;
      s.metronome_beat_states = {2u, 1u, 1u, 1u, 1u, 1u, 1u, 1u,
                                 1u, 1u, 1u, 1u, 1u, 1u, 1u, 1u};
      bridge.set_param_direct(rt_amp::kParamTransposeSt, -2.0);
      bridge.set_param_direct(rt_amp::kParamInputMode, 0.0);  // Mono
      bridge.set_param_direct(rt_amp::kParamDoublerOn, 1.0);
      bridge.set_param_direct(rt_amp::kParamDoublerSpreadMs, 6.0);
      bridge.set_param_direct(rt_amp::kParamOutGainDb, 0.1);
      ui.set_active_zone(rt_amp::ui::StageZone::kPreFx);
      ui.sync_from_bridge();
      ui.compute_layout_only();

      const auto& lay = ui.layout();
      CHECK(lay.bottom_tier1.h == 54.0f && lay.bottom_tier2.h == 26.0f);
      CHECK(!rects_overlap(lay.util_settings_btn, lay.util_audio_info_btn));
      CHECK(!rects_overlap(lay.util_audio_info_btn, lay.resize_grip_rect));
      CHECK(verify_knobs_non_overlapping(lay));
      if (!render_png(ui, v11_dir / "v14_bottom_bar_default_2x.png")) return false;

      // Tuner Popover in-tune (Pre-Transpose badge visible, D +0 ct emerald ring, Mute + auto-unmute safety)
      ui.open_tuner_popover();
      ui.snap_tuner_visual_for_test();
      CHECK(ui.active_overlay() == rt_amp::ui::OverlayKind::kTunerPopover);
      CHECK(!ui.layout().tuner_popover_rect.empty());
      if (!render_png(ui, v11_dir / "v14_tuner_popover_2x.png")) return false;

      // Out-of-tune neutral gray-white needle right next to circle (zero blind zone)
      s.tuner_cents = -14.0f;
      ui.sync_from_bridge();
      ui.snap_tuner_visual_for_test();
      if (!render_png(ui, v11_dir / "v14_tuner_popover_offtune_2x.png")) return false;

      const auto& mb = ui.layout().tuner_pop_mute_btn;
      ui.on_pointer_down(mb.x + 10.0f, mb.y + 10.0f, 1u, 0u, 5.0);
      ui.on_pointer_up(mb.x + 10.0f, mb.y + 10.0f, 1u, 0u);
      CHECK(ui.snapshot().tuner_mute == true);

      // Closing Tuner popover via Esc must auto-unmute
      ui.on_key_down(27u, 0u);
      CHECK(ui.active_overlay() == rt_amp::ui::OverlayKind::kNone);
      CHECK(ui.snapshot().tuner_mute == false);

      // Metronome Popover (active beat 0 accented, Volume/Pan, 120 BPM integer, Marimba, TAP, Play)
      s.metronome_on = true;
      s.metronome_active_beat = 0;
      ui.sync_from_bridge();
      ui.open_metronome_popover();
      CHECK(ui.active_overlay() == rt_amp::ui::OverlayKind::kMetronomePopover);
      CHECK(!ui.layout().metro_popover_rect.empty());
      if (!render_png(ui, v11_dir / "v14_metronome_popover_2x.png")) return false;

      // Clicking beat dot cycles state: beat 0 (2 -> 1)
      const auto& b0 = ui.layout().metro_beat_dots[0];
      ui.on_pointer_down(b0.x + 8.0f, b0.y + 8.0f, 1u, 0u, 5.1);
      ui.on_pointer_up(b0.x + 8.0f, b0.y + 8.0f, 1u, 0u);
      CHECK(ui.snapshot().metronome_beat_states[0] == 1u);

      // Clicking Time Sig box focuses inline editor, typing "7/8" + Enter applies 7/8
      const auto& tsd = ui.layout().metro_pop_timesig_dd;
      ui.on_pointer_down(tsd.x + 12.0f, tsd.y + 10.0f, 1u, 0u, 5.2);
      ui.on_pointer_up(tsd.x + 12.0f, tsd.y + 10.0f, 1u, 0u);
      CHECK(ui.is_text_input_active());
      ui.on_text_input("7/8");
      ui.on_key_down(13u, 0u);
      CHECK(!ui.is_text_input_active());
      CHECK(ui.snapshot().metronome_time_sig_num == 7);
      CHECK(ui.snapshot().metronome_time_sig_den == 8);
      ui.on_key_down(27u, 0u);
      CHECK(ui.active_overlay() == rt_amp::ui::OverlayKind::kNone);

      // Batch Full Rig .nam drop onto a Presets folder creates presets in that folder
      CHECK(!ui.layout().sidebar_section_headers.empty());
      const auto& target_hdr = ui.layout().sidebar_section_headers[0];
      const fs::path p_nam1 = temp_root / "Nolly_Clean.nam";
      const fs::path p_nam2 = temp_root / "Plini_Lead.nam";
      {
        std::ofstream(p_nam1) << R"({"metadata":{"gear_type":"amp_cab"}})";
        std::ofstream(p_nam2) << R"({"metadata":{"gear_type":"amp_cab"}})";
      }
      CHECK(ui.on_files_drop(target_hdr.rect.x + 20.0f, target_hdr.rect.y + 8.0f,
                             {p_nam1.string(), p_nam2.string()}));
      CHECK(bridge.last_presets_drop_folder == target_hdr.section);
      CHECK(bridge.last_presets_drop_count == 2);
    }

    fs::remove_all(temp_root);
    return true;
  };
  if (!verify_v13_snapshots()) return 1;

  auto verify_v15_extfx_snapshots = [&]() -> bool {
    const std::filesystem::path v15_dir =
        "/Volumes/OTIS/Claude Outputs/Reapertips/RT Amp/ui_snapshots_v15";
    std::error_code ec15;
    fs::create_directories(v15_dir, ec15);
    if (ec15) {
      std::fprintf(stderr, "Failed to create %s: %s\n", v15_dir.c_str(), ec15.message().c_str());
      return false;
    }

    const fs::path temp_root = fs::temp_directory_path() / "rt_amp_ui_snap_v15_extfx";
    std::error_code ec_t;
    fs::remove_all(temp_root, ec_t);
    MockUiBridge bridge(temp_root);
    rt_amp::ui::UiRenderer ui(&bridge);
    bridge.select_master_preset(0);
    auto& s = bridge.snap_mut();
    s.is_standalone = true;
    s.ext_fx_catalog = {
        {rt_amp::extfx::ExternalPluginFormat::kVst3, "FabFilter Pro-C 2", "FabFilter", "UID_FF_C2",
         "/Library/Audio/Plug-Ins/VST3/FabFilter Pro-C 2.vst3", "Dynamics", "2.18", 0},
        {rt_amp::extfx::ExternalPluginFormat::kVst3, "Valhalla VintageVerb", "Valhalla DSP",
         "UID_VAL_VV", "/Library/Audio/Plug-Ins/VST3/ValhallaVintageVerb.vst3", "Reverb", "4.0", 0},
        {rt_amp::extfx::ExternalPluginFormat::kAu, "AUDelay", "Apple", "aufx:dely:appl",
         "aufx:dely:appl", "Delay", "1.0", 0},
    };
    bridge.mock_ext_params = {
        {1u, "Threshold", "dB", 0.45},
        {2u, "Ratio", ":1", 0.35},
        {3u, "Attack", "ms", 0.25},
        {4u, "Release", "ms", 0.40},
    };

    const int32_t ext_uid = bridge.add_chain_module(rt_amp::dsp::ModuleType::kExternalFx, -1);
    CHECK(ext_uid > 0);
    const int ext_idx = s.chain.find_index_by_uid(ext_uid);
    CHECK(ext_idx >= 0);
    const uint8_t inst = s.chain.slots[static_cast<size_t>(ext_idx)].inst_idx;
    ui.sync_from_bridge();
    ui.select_slot_uid(ext_uid);
    ui.set_board_scroll(999.0f);
    ui.compute_layout_only();
    CHECK(verify_knobs_non_overlapping(ui.layout()));

    // 1. Empty state
    if (!render_png(ui, v15_dir / "v15_extfx_empty_2x.png")) return false;

    // 2. Plugin Picker Popover open
    const rt_amp::ui::PedalCardLayout* ext_card = nullptr;
    for (const auto& c : ui.layout().visible_cards) {
      if (c.slot_uid == ext_uid) { ext_card = &c; break; }
    }
    CHECK(ext_card != nullptr);
    ui.open_extfx_picker(ext_uid, ext_card->extfx_picker_btn);
    CHECK(ui.active_overlay() == rt_amp::ui::OverlayKind::kExtFxPickerPopover);
    if (!render_png(ui, v15_dir / "v15_extfx_picker_2x.png")) return false;

    // 2b. Plugin Picker Popover while scanning (with live progress banner)
    s.ext_fx_scanning = true;
    s.ext_fx_scan_progress = 0.34f;
    s.ext_fx_scan_status = "Scanning VST3 (65 / 193) \xC2\xB7 FabFilter Pro-Q 3";
    ui.sync_from_bridge();
    if (!render_png(ui, v15_dir / "v15_extfx_picker_scanning_2x.png")) return false;
    s.ext_fx_scanning = false;
    s.ext_fx_scan_progress = 1.0f;
    s.ext_fx_scan_status = "Ready";
    ui.sync_from_bridge();
    ui.on_key_down(27u, 0u);
    CHECK(ui.active_overlay() == rt_amp::ui::OverlayKind::kNone);

    // 2c. Categorized Add Module menu (scroll rail right first if overflowing)
    if (!ui.layout().rail_scroll_right_btn.empty()) {
      const auto& srb = ui.layout().rail_scroll_right_btn;
      ui.on_pointer_down(srb.x + srb.w * 0.5f, srb.y + srb.h * 0.5f, 1u, 0u, 0.45);
    }
    const auto& add_btn = ui.layout().rail_add_btn;
    CHECK(!add_btn.empty());
    ui.on_pointer_down(add_btn.x + add_btn.w * 0.5f, add_btn.y + add_btn.h * 0.5f, 1u, 0u, 0.5);
    CHECK(ui.active_overlay() == rt_amp::ui::OverlayKind::kRailAddMenu);
    if (!render_png(ui, v15_dir / "v15_add_module_menu_2x.png")) return false;
    ui.on_key_down(27u, 0u);
    CHECK(ui.active_overlay() == rt_amp::ui::OverlayKind::kNone);

    // 3. Loaded VST3 state with 3 bound Quick Knobs + 1 '+ Assign'
    CHECK(bridge.load_external_plugin(ext_uid, s.ext_fx_catalog[0]));
    auto& meta = s.ext_fx_meta[inst];
    meta.quick_knobs[0] = {true, 1u, "Threshold", 0.62, "-18.0 dB"};
    meta.quick_knobs[1] = {true, 2u, "Ratio", 0.40, "4.0:1"};
    meta.quick_knobs[2] = {true, 3u, "Attack", 0.28, "2.5 ms"};
    meta.quick_knobs[3] = {};
    s.chain.slots[static_cast<size_t>(ext_idx)].params[rt_amp::dsp::slot_param::kExtFxQuick0] = 62.0;
    s.chain.slots[static_cast<size_t>(ext_idx)].params[rt_amp::dsp::slot_param::kExtFxQuick1] = 40.0;
    s.chain.slots[static_cast<size_t>(ext_idx)].params[rt_amp::dsp::slot_param::kExtFxQuick2] = 28.0;
    ui.sync_from_bridge();
    ui.select_slot_uid(ext_uid);
    ui.set_board_scroll(999.0f);
    ui.compute_layout_only();
    CHECK(verify_knobs_non_overlapping(ui.layout()));
    if (!render_png(ui, v15_dir / "v15_extfx_loaded_2x.png")) return false;

    // 4. Missing plugin state with preserved bytes
    meta.status = rt_amp::extfx::ExternalSlotStatus::kMissing;
    meta.state_b64 = "U09NRV9QUkVTRVJfU1RBVEVfREFUQV9GT1JfVEVTVA==";
    ui.sync_from_bridge();
    ui.select_slot_uid(ext_uid);
    ui.set_board_scroll(999.0f);
    ui.compute_layout_only();
    if (!render_png(ui, v15_dir / "v15_extfx_missing_2x.png")) return false;

    // 5. Loaded macOS Audio Unit state (Gate B)
    CHECK(bridge.load_external_plugin(ext_uid, s.ext_fx_catalog[2]));
    meta.latency_samples = 0u;
    meta.quick_knobs[0] = {true, 0u, "Wet/Dry Mix", 0.35, "35%"};
    meta.quick_knobs[1] = {true, 1u, "Delay Time", 0.25, "0.32 s"};
    meta.quick_knobs[2] = {true, 2u, "Feedback", 0.45, "25%"};
    meta.quick_knobs[3] = {true, 3u, "Lowpass", 0.72, "12.0 kHz"};
    s.chain.slots[static_cast<size_t>(ext_idx)].params[rt_amp::dsp::slot_param::kExtFxQuick0] = 35.0;
    s.chain.slots[static_cast<size_t>(ext_idx)].params[rt_amp::dsp::slot_param::kExtFxQuick1] = 25.0;
    s.chain.slots[static_cast<size_t>(ext_idx)].params[rt_amp::dsp::slot_param::kExtFxQuick2] = 45.0;
    s.chain.slots[static_cast<size_t>(ext_idx)].params[rt_amp::dsp::slot_param::kExtFxQuick3] = 72.0;
    ui.sync_from_bridge();
    ui.select_slot_uid(ext_uid);
    ui.set_board_scroll(999.0f);
    ui.compute_layout_only();
    CHECK(verify_knobs_non_overlapping(ui.layout()));
    if (!render_png(ui, v15_dir / "v15_extfx_au_loaded_2x.png")) return false;

    fs::remove_all(temp_root, ec_t);
    return true;
  };
  if (!verify_v15_extfx_snapshots()) return 1;

  auto verify_v15_scenes_snapshots = [&]() -> bool {
    const fs::path temp_root = fs::temp_directory_path() / "rt_amp_v15_scenes_ui";
    std::error_code ec_t;
    fs::remove_all(temp_root, ec_t);
    fs::create_directories(temp_root, ec_t);

    MockUiBridge bridge(temp_root);
    rt_amp::ui::UiRenderer ui(&bridge);
    bridge.select_master_preset(0);

    auto& s = bridge.snap_mut();
    s.is_standalone = true;
    s.active_sample_rate_hz = 48000;
    s.active_buffer_size_samples = 64;
    s.roundtrip_latency_ms = 1.3f;
    s.active_scene = 1;  // Scene 2 active
    s.scene_names[1] = "Lead";
    s.scene_names[3] = "Ambient";
    s.scene_populated = {true, true, false, true, false, false, false, false};

    ui.sync_from_bridge();
    ui.set_active_zone(rt_amp::ui::StageZone::kAmp);
    ui.compute_layout_only();

    const auto& lay = ui.layout();
    CHECK(lay.ab_bar_rect.empty());
    CHECK(lay.zone_tabs.empty());
    CHECK(!lay.board_zone_headers.empty());
    CHECK(!lay.util_settings_btn.empty());
    CHECK(lay.util_scene_btns[0].x > lay.util_settings_btn.x + lay.util_settings_btn.w + 4.0f);
    for (int i = 0; i < rt_amp::ui::kNumScenes; ++i) {
      CHECK(!lay.util_scene_btns[static_cast<size_t>(i)].empty());
      CHECK(!rects_overlap(lay.util_scene_btns[static_cast<size_t>(i)], lay.util_audio_info_btn));
      if (i + 1 < rt_amp::ui::kNumScenes) {
        CHECK(lay.util_scene_btns[static_cast<size_t>(i + 1)].x >
              lay.util_scene_btns[static_cast<size_t>(i)].x +
                  lay.util_scene_btns[static_cast<size_t>(i)].w);
      }
    }

    const fs::path v15_dir =
        fs::path("/Volumes/OTIS/Claude Outputs/Reapertips/RT Amp/ui_snapshots_v15");
    fs::create_directories(v15_dir, ec_t);
    if (!render_png(ui, v15_dir / "v15_scenes_bar_2x.png")) return false;

    // Right-click on Scene 4 via real pointer event -> upward context menu without clipping
    const auto& s4 = ui.layout().util_scene_btns[3];
    ui.on_pointer_down(s4.x + s4.w * 0.5f, s4.y + s4.h * 0.5f, 2u, 0u, 1.0);
    CHECK(ui.active_overlay() == rt_amp::ui::OverlayKind::kSceneContextMenu);
    if (!render_png(ui, v15_dir / "v15_scenes_context_menu_2x.png")) return false;
    CHECK(ui.layout().menu_popup_rect.y + ui.layout().menu_popup_rect.h <=
          ui.layout().util_scene_btns[3].y);
    CHECK(ui.layout().menu_popup_rect.y >= 8.0f);
    CHECK(!ui.layout().menu_items.empty());

    // Clicking away dismisses kSceneContextMenu
    ui.on_pointer_down(100.0f, 100.0f, 1u, 0u, 1.2);
    CHECK(ui.active_overlay() == rt_amp::ui::OverlayKind::kNone);

    // Re-open and click Rename Scene... -> opens kRenameSceneModal
    ui.on_pointer_down(s4.x + s4.w * 0.5f, s4.y + s4.h * 0.5f, 2u, 0u, 1.4);
    CHECK(ui.active_overlay() == rt_amp::ui::OverlayKind::kSceneContextMenu);
    BLImage scratch_img(rt_amp::ui::kWinWidth, rt_amp::ui::kWinHeight, BL_FORMAT_PRGB32);
    ui.render(scratch_img, 1.0f);
    bool clicked_rename = false;
    for (const auto& mi : ui.layout().menu_items) {
      if (mi.action_kind == 24 && mi.item_index == 2) {
        ui.on_pointer_down(mi.rect.x + mi.rect.w * 0.5f, mi.rect.y + mi.rect.h * 0.5f, 1u, 0u, 1.6);
        clicked_rename = true;
        break;
      }
    }
    CHECK(clicked_rename);
    CHECK(ui.active_overlay() == rt_amp::ui::OverlayKind::kRenameSceneModal);
    ui.on_key_down(27u, 0u);
    CHECK(ui.active_overlay() == rt_amp::ui::OverlayKind::kNone);

    fs::remove_all(temp_root, ec_t);
    return true;
  };
  if (!verify_v15_scenes_snapshots()) return 1;

  auto verify_v16_tone3000_sidebar_snapshots = [&]() -> bool {
    namespace fs = std::filesystem;
    std::error_code ec_t;
    const fs::path otis_outputs = "/Volumes/OTIS/Claude Outputs/Reapertips/RT Amp";
    const fs::path scratch_root =
        fs::exists(otis_outputs, ec_t) ? (otis_outputs / "test_scratch") : fs::temp_directory_path(ec_t);
    const fs::path temp_root = scratch_root / "ui_snapshots_v16_t3k";
    fs::remove_all(temp_root, ec_t);
    fs::create_directories(temp_root, ec_t);

    MockUiBridge bridge(temp_root);
    auto& s = bridge.snap_mut();
    s.tone3000_configured = true;
    s.t3k_logged_in = true;
    s.t3k_username = "alejandrohf95";
    s.t3k_auto_load = true;
    s.t3k_source = 0;  // Trending
    s.t3k_gear = 1;    // Amp
    s.t3k_fav_only = false;
    s.t3k_selected_tone_id = "t_fender";
    s.t3k_active_model_id = "m_clean";
    s.active_scene = 0;
    s.active_sample_rate_hz = 48000;
    s.active_buffer_size_samples = 32;
    s.roundtrip_latency_ms = 0.7f;

    auto make_thumb = [&](const std::string& name, uint32_t c0, uint32_t c1) -> std::string {
      BLImage img(76, 76, BL_FORMAT_PRGB32);
      BLContext ctx(img);
      BLGradient g(BLLinearGradientValues(0.0, 0.0, 76.0, 76.0));
      g.add_stop(0.0, BLRgba32(c0));
      g.add_stop(1.0, BLRgba32(c1));
      ctx.fill_all(g);
      ctx.fill_rect(BLRect(10.0, 12.0, 56.0, 18.0), BLRgba32(0xFF181715u));
      ctx.fill_rect(BLRect(10.0, 34.0, 56.0, 28.0), BLRgba32(0xFF2C2A27u));
      ctx.fill_circle(BLCircle(60.0, 21.0, 2.5), BLRgba32(0xFFF0A134u));
      ctx.end();
      const fs::path p = temp_root / (name + ".png");
      img.write_to_file(p.c_str());
      return p.string();
    };

    using namespace rt_amp::assets;
    s.t3k_items = {
        {"t_fender", "Fender Deluxe Reverb 65", "alejandrohf95", "amp-cab", "nam", "",
         make_thumb("fender", 0xFF3E3A33u, 0xFF1F1D19u), "", true, true, false, false, 3, 1240, 210,
         "", "", {},
         {{"m_clean", "Clean", "https://t.com/1.nam", "nam", "2", "standard", 0},
          {"m_edge", "Edge", "https://t.com/2.nam", "nam", "2", "standard", 0},
          {"m_drive", "Drive", "https://t.com/3.nam", "nam", "2", "standard", 0}},
         "CC-BY-4.0"},
        {"t_jcm800", "Marshall JCM800 2203", "jacksound", "amp", "nam", "",
         make_thumb("jcm800", 0xFF4B3D24u, 0xFF1B1813u), "", false, true, false, false, 1, 980, 140,
         "", "", {}, {}, "CC0"},
        {"t_be100", "Friedman BE-100 Drive", "toneguru", "amp", "nam", "",
         make_thumb("be100", 0xFF302E2Bu, 0xFF151413u), "", false, true, false, false, 1, 860, 110,
         "", "", {}, {}, "CC-BY-SA-4.0"},
        {"t_recto", "Mesa Dual Rectifier Rev F", "rectofreq", "amp-cab", "nam", "",
         make_thumb("recto", 0xFF2D3138u, 0xFF16181Cu), "", false, true, false, false, 1, 790, 95,
         "", "", {}, {}, ""},
        {"t_ac30", "Vox AC30 Top Boost", "chime_master", "amp-cab", "nam", "",
         make_thumb("ac30", 0xFF51382Bu, 0xFF211712u), "", false, true, false, false, 1, 640, 88,
         "", "", {}, {}, "CC-BY-4.0"},
        {"t_5150", "Peavey 5150 Block Letter", "highgain91", "amp", "nam", "",
         make_thumb("5150", 0xFF282B30u, 0xFF121316u), "", false, true, false, false, 1, 610, 72,
         "", "", {}, {}, ""},
    };
    s.t3k_has_more = true;

    rt_amp::ui::UiRenderer ui(&bridge);
    ui.sync_from_bridge();
    // Verify independent default sidebar widths: Presets = 259px (original), Tone3000 = 356px
    ui.set_sidebar_tab(rt_amp::ui::SidebarTab::kPresets);
    CHECK(std::abs(ui.layout().sidebar_rect.w - s.sidebar_width_px) < 1.5f);
    ui.set_sidebar_tab(rt_amp::ui::SidebarTab::kTone3000);
    CHECK(std::abs(ui.layout().sidebar_rect.w - rt_amp::ui::kT3kSidebarDefaultW) < 1.5f);
    ui.set_active_zone(rt_amp::ui::StageZone::kAmp);
    ui.compute_layout_only();

    const auto& lay = ui.layout();
    // Verify 3-tab header, Option C persistent vertical gear rail & zero hover '+' stack button
    CHECK(!lay.tab_presets_btn.empty() && !lay.tab_modules_btn.empty() && !lay.tab_tone3000_btn.empty());
    CHECK(!rects_overlap(lay.tab_presets_btn, lay.tab_modules_btn));
    CHECK(!rects_overlap(lay.tab_modules_btn, lay.tab_tone3000_btn));
    CHECK(lay.preset_t3k_btn.empty());
    CHECK(!lay.t3k_account_btn.empty() && lay.t3k_signin_btn.empty());
    CHECK(lay.t3k_account_btn.x <= 12.0f);  // Left-aligned in clean top bar
    CHECK(lay.t3k_util_strip.empty() && lay.t3k_load_more_btn.empty());
    CHECK(!rects_overlap(lay.t3k_account_btn, lay.t3k_autoload_btn));
    CHECK(!rects_overlap(lay.t3k_search_box, lay.t3k_source_dd));
    CHECK(!lay.t3k_rail_rect.empty());
    CHECK(lay.t3k_rail_btns.size() == 8u);
    CHECK(!rects_overlap(lay.t3k_rail_rect, lay.t3k_search_box));
    CHECK(!rects_overlap(lay.t3k_rail_rect, lay.t3k_list_rect));
    CHECK(!rects_overlap(lay.t3k_rail_rect, lay.t3k_footer_rect));
    for (size_t ri = 0; ri < lay.t3k_rail_btns.size(); ++ri) {
      CHECK(!rects_overlap(lay.t3k_rail_btns[ri].rect, lay.t3k_search_box));
      if (ri + 1u < lay.t3k_rail_btns.size()) {
        CHECK(!rects_overlap(lay.t3k_rail_btns[ri].rect, lay.t3k_rail_btns[ri + 1u].rect));
      }
    }
    CHECK(lay.t3k_cards.size() == 6u);
    CHECK(lay.t3k_cards[0].chips.size() == 3u);
    for (size_t i = 0; i < lay.t3k_cards.size(); ++i) {
      CHECK(lay.t3k_cards[i].stack_rect.empty());
      if (i + 1u < lay.t3k_cards.size()) {
        CHECK(!rects_overlap(lay.t3k_cards[i].rect, lay.t3k_cards[i + 1u].rect));
      }
    }
    CHECK(lay.t3k_blank_rig_btn.empty() && lay.t3k_explore_btn.empty());
    CHECK(!lay.preset_new_blank_btn.empty() && lay.preset_new_blank_btn.y < 34.0f);
    CHECK(lay.preset_search_box.w >= 235.0f);
    CHECK(!lay.doubler_lock_btn.empty());
    CHECK(!rects_overlap(lay.doubler_lock_btn, lay.out_meter_rect));
    CHECK(!rects_overlap(lay.doubler_pwr_btn, lay.doubler_lock_btn));

    const fs::path v15_dir =
        fs::path("/Volumes/OTIS/Claude Outputs/Reapertips/RT Amp/ui_snapshots_v15");
    fs::create_directories(v15_dir, ec_t);
    // Default is now List View (v1.0.6) + Option C Vertical Gear Rail at 356px default width
    if (!render_png(ui, v15_dir / "v106_t3k_sidebar_list_2x.png")) return false;

    // Option C Audit: Independent 356px width + Persistent Vertical Rail + Target Replacement Halo + Spotlight "This Pack"
    {
      const auto cab_btn = ui.layout().t3k_rail_btns[3].rect;
      ui.on_pointer_down(cab_btn.x + cab_btn.w * 0.5f, cab_btn.y + cab_btn.h * 0.5f, 1u, 0u, 1.01);
      ui.on_pointer_up(cab_btn.x + cab_btn.w * 0.5f, cab_btn.y + cab_btn.h * 0.5f, 1u, 0u);
      CHECK(s.t3k_gear == 4u);

      const fs::path mock_nam = temp_root / "_mock_fender_optc.nam";
      const fs::path mock_meta = temp_root / "_mock_fender_optc.nam.t3kmeta";
      {
        std::ofstream mf(mock_meta, std::ios::binary);
        mf << R"({"tone_id":"t_fender","model_id":"m_clean","title":"Fender Twin Reverb 65","creator":"tone3000","gear":"amp","format":"nam","models_count":3})";
      }
      s.custom_amp_nam_path = mock_nam.string();
      s.custom_amp_nam_name = "Fender Twin Reverb 65 - Clean";
      s.amp_nam_fmt = rt_amp::dsp::NamFormat::kA2Lite;
      s.amp_is_a2 = true;
      s.cab_a_nam_fmt = rt_amp::dsp::NamFormat::kA2;
      s.custom_cab_a_ir_name = "Mesa 4x12 V30 NAM.nam";
      ui.sync_from_bridge();
      const auto amp_btn = ui.layout().t3k_rail_btns[1].rect;
      ui.on_pointer_down(amp_btn.x + amp_btn.w * 0.5f, amp_btn.y + amp_btn.h * 0.5f, 1u, 0u, 1.02);
      ui.on_pointer_up(amp_btn.x + amp_btn.w * 0.5f, amp_btn.y + amp_btn.h * 0.5f, 1u, 0u);
      CHECK(s.t3k_gear == 1u);
      CHECK(ui.layout().t3k_expand_tab_btn.w > 60.0f);
      // Capture 356px default Tone3000 width with Amp blue target-replacement halo + NAM A2 Lite badge
      if (!render_png(ui, v15_dir / "v112_option_c_rail_356_2x.png")) return false;

      // Test new Tone3000 Filters popover: Instrument (All|Guitar|Bass), Architecture (All|NAM A2|A2 Lite|NAM A1),
      // Quality (Calibrated only), and contextual Make (Amp -> Bass -> Pedal) + real API parameter wiring!
      {
        const auto fbtn = ui.layout().t3k_filters_btn;
        CHECK(!fbtn.empty());
        ui.on_pointer_down(fbtn.x + fbtn.w * 0.5f, fbtn.y + fbtn.h * 0.5f, 1u, 0u, 1.021);
        ui.on_pointer_up(fbtn.x + fbtn.w * 0.5f, fbtn.y + fbtn.h * 0.5f, 1u, 0u);
        const auto flay = ui.layout();
        CHECK(!flay.t3k_filters_drawer_rect.empty());
        CHECK(flay.t3k_inst_chips.size() == 3u);
        CHECK(flay.t3k_arch_chips.size() == 4u);
        CHECK(!flay.t3k_qual_cal_btn.empty());
        CHECK(flay.t3k_make_section_label == "MAKE");
        CHECK(flay.t3k_make_chips.size() == 15u);  // Guitar Amp makes incl. EVH, ENGL, Soldano, Bogner
        if (!render_png(ui, v15_dir / "v112_t3k_filters_amp_2x.png")) return false;

        // Click "Bass" in Instrument -> switches makes to Bass brands ("MAKE · BASS") & sends tags=bass
        const auto bass_ic = flay.t3k_inst_chips[2].rect;
        ui.on_pointer_down(bass_ic.x + bass_ic.w * 0.5f, bass_ic.y + bass_ic.h * 0.5f, 1u, 0u, 1.022);
        ui.on_pointer_up(bass_ic.x + bass_ic.w * 0.5f, bass_ic.y + bass_ic.h * 0.5f, 1u, 0u);
        CHECK(bridge.last_t3k_tags_csv == "bass");
        const auto flay_bass = ui.layout();
        CHECK(flay_bass.t3k_make_section_label == "MAKE · BASS");
        CHECK(flay_bass.t3k_make_chips.size() == 10u);
        CHECK(flay_bass.t3k_make_chips[1].folder == "Ampeg");

        // Click "A2 Lite", "Calibrated", and "Ampeg" -> verify exact API parameters
        const auto a2l_c = flay_bass.t3k_arch_chips[2].rect;
        ui.on_pointer_down(a2l_c.x + a2l_c.w * 0.5f, a2l_c.y + a2l_c.h * 0.5f, 1u, 0u, 1.023);
        ui.on_pointer_up(a2l_c.x + a2l_c.w * 0.5f, a2l_c.y + a2l_c.h * 0.5f, 1u, 0u);
        const auto cal_c = ui.layout().t3k_qual_cal_btn;
        ui.on_pointer_down(cal_c.x + cal_c.w * 0.5f, cal_c.y + cal_c.h * 0.5f, 1u, 0u, 1.0235);
        ui.on_pointer_up(cal_c.x + cal_c.w * 0.5f, cal_c.y + cal_c.h * 0.5f, 1u, 0u);
        const auto ampeg_c = ui.layout().t3k_make_chips[1].rect;
        ui.on_pointer_down(ampeg_c.x + ampeg_c.w * 0.5f, ampeg_c.y + ampeg_c.h * 0.5f, 1u, 0u, 1.024);
        ui.on_pointer_up(ampeg_c.x + ampeg_c.w * 0.5f, ampeg_c.y + ampeg_c.h * 0.5f, 1u, 0u);
        CHECK(bridge.last_t3k_arch == "2");
        CHECK(bridge.last_t3k_sizes_csv == "lite");
        CHECK(bridge.last_t3k_calibrated == true);
        CHECK(bridge.last_t3k_makes_csv == "Ampeg");
        CHECK(bridge.last_t3k_tags_csv == "bass");
        if (!render_png(ui, v15_dir / "v112_t3k_filters_bass_2x.png")) return false;

        // Reset all + close popover
        const auto rbtn = ui.layout().t3k_filters_reset_btn;
        CHECK(!rbtn.empty());
        ui.on_pointer_down(rbtn.x + rbtn.w * 0.5f, rbtn.y + rbtn.h * 0.5f, 1u, 0u, 1.0245);
        ui.on_pointer_up(rbtn.x + rbtn.w * 0.5f, rbtn.y + rbtn.h * 0.5f, 1u, 0u);
        CHECK(bridge.last_t3k_arch.empty());
        CHECK(bridge.last_t3k_sizes_csv.empty());
        CHECK(bridge.last_t3k_calibrated == false);
        CHECK(bridge.last_t3k_makes_csv.empty());
        CHECK(bridge.last_t3k_tags_csv.empty());
        ui.on_pointer_down(fbtn.x + fbtn.w * 0.5f, fbtn.y + fbtn.h * 0.5f, 1u, 0u, 1.0248);
        ui.on_pointer_up(fbtn.x + fbtn.w * 0.5f, fbtn.y + fbtn.h * 0.5f, 1u, 0u);
        CHECK(ui.layout().t3k_filters_drawer_rect.empty());
      }

      // Add & select a NAM Pedal, switch rail to Pedal (index 4), capture blue replacement halo on NAM Pedal!
      const int32_t np_uid = bridge.add_chain_module(rt_amp::dsp::ModuleType::kNamPedal, 1);
      CHECK(np_uid > 0);
      const int np_idx = s.chain.find_index_by_uid(np_uid);
      if (np_idx >= 0) {
        s.slot_custom_paths[static_cast<size_t>(np_idx)] = "/Users/test/Centaur.nam";
        s.slot_custom_labels[static_cast<size_t>(np_idx)] = "Centaur Overdrive";
        s.slot_nam_fmt[static_cast<size_t>(np_idx)] = rt_amp::dsp::NamFormat::kA2;
        s.slot_is_a2[static_cast<size_t>(np_idx)] = true;
      }
      const std::string prev_sel_tid = s.t3k_selected_tone_id;
      s.t3k_selected_tone_id.clear();
      ui.sync_from_bridge();
      ui.set_active_zone(rt_amp::ui::StageZone::kPreFx);
      // Click NAM Pedal tile on Signal Rail to select it
      for (const auto& rt : ui.layout().rail_tiles) {
        if (rt.uid == np_uid) {
          ui.on_pointer_down(rt.rect.x + rt.rect.w * 0.5f, rt.rect.y + rt.rect.h * 0.5f, 1u, 0u, 1.025);
          ui.on_pointer_up(rt.rect.x + rt.rect.w * 0.5f, rt.rect.y + rt.rect.h * 0.5f, 1u, 0u);
          break;
        }
      }
      const auto pedal_btn = ui.layout().t3k_rail_btns[4].rect;
      ui.on_pointer_down(pedal_btn.x + pedal_btn.w * 0.5f, pedal_btn.y + pedal_btn.h * 0.5f, 1u, 0u, 1.028);
      ui.on_pointer_up(pedal_btn.x + pedal_btn.w * 0.5f, pedal_btn.y + pedal_btn.h * 0.5f, 1u, 0u);
      CHECK(s.t3k_gear == 3u);
      if (!render_png(ui, v15_dir / "v112_t3k_replace_pedal_halo_2x.png")) return false;
      bridge.remove_chain_module(np_uid);
      s.t3k_selected_tone_id = prev_sel_tid;
      ui.sync_from_bridge();
      ui.set_active_zone(rt_amp::ui::StageZone::kAmp);

      // Switch to Cab branch, then open Amp Spotlight -> opens "This Pack" without losing Cab gear!
      ui.on_pointer_down(cab_btn.x + cab_btn.w * 0.5f, cab_btn.y + cab_btn.h * 0.5f, 1u, 0u, 1.03);
      ui.on_pointer_up(cab_btn.x + cab_btn.w * 0.5f, cab_btn.y + cab_btn.h * 0.5f, 1u, 0u);
      CHECK(s.t3k_gear == 4u);
      ui.open_spotlight(rt_amp::ui::SpotlightTarget::kAmpModel, 2);
      std::this_thread::sleep_for(std::chrono::milliseconds(210));
      const auto lay_pack = ui.layout();
      CHECK(!lay_pack.spotlight_pack_hero_rect.empty());
      CHECK(lay_pack.spotlight_pack_rows.size() == 3u);
      CHECK(!lay_pack.spotlight_pack_show_t3k_btn.empty());
      CHECK(s.t3k_gear == 4u);
      if (!render_png(ui, v15_dir / "v112_option_c_this_pack_2x.png")) return false;

      ui.close_spotlight();
      CHECK(s.t3k_gear == 4u);
      s.custom_amp_nam_path.clear();
      s.custom_amp_nam_name.clear();
      s.amp_nam_fmt = rt_amp::dsp::NamFormat::kA2;
      s.cab_a_nam_fmt = rt_amp::dsp::NamFormat::kNone;
      s.custom_cab_a_ir_name.clear();
      std::filesystem::remove(mock_meta, ec_t);
      ui.on_pointer_down(amp_btn.x + amp_btn.w * 0.5f, amp_btn.y + amp_btn.h * 0.5f, 1u, 0u, 1.04);
      ui.on_pointer_up(amp_btn.x + amp_btn.w * 0.5f, amp_btn.y + amp_btn.h * 0.5f, 1u, 0u);
      s.t3k_selected_tone_id = prev_sel_tid;
      ui.sync_from_bridge();
      ui.compute_layout_only();
    }

    // v1.0.6 Audit: Expanded List (168px thumb + Clean Top Bar with 8 inline gear tabs)
    ui.on_pointer_down(lay.t3k_expand_tab_btn.x + 14.0f, lay.t3k_expand_tab_btn.y + 10.0f, 1u, 0u, 1.05);
    ui.on_pointer_up(lay.t3k_expand_tab_btn.x + 14.0f, lay.t3k_expand_tab_btn.y + 10.0f, 1u, 0u);
    const auto lay_exp = ui.layout();
    CHECK(lay_exp.t3k_gear_tabs.size() == 8u);
    for (size_t i = 0; i + 1u < lay_exp.t3k_gear_tabs.size(); ++i) {
      CHECK(!rects_overlap(lay_exp.t3k_gear_tabs[i].rect, lay_exp.t3k_gear_tabs[i + 1u].rect));
    }
    if (!render_png(ui, v15_dir / "v106_t3k_expanded_list_2x.png")) return false;

    // Collapse back to Sidebar and switch to Grid View for Grid snapshot & remaining checks
    ui.on_pointer_down(lay_exp.t3k_collapse_btn.x + 14.0f, lay_exp.t3k_collapse_btn.y + 10.0f, 1u, 0u, 1.08);
    ui.on_pointer_up(lay_exp.t3k_collapse_btn.x + 14.0f, lay_exp.t3k_collapse_btn.y + 10.0f, 1u, 0u);
    const auto lay_sb = ui.layout();
    ui.on_pointer_down(lay_sb.t3k_view_grid_btn.x + 10.0f, lay_sb.t3k_view_grid_btn.y + 10.0f, 1u, 0u, 1.1);
    ui.on_pointer_up(lay_sb.t3k_view_grid_btn.x + 10.0f, lay_sb.t3k_view_grid_btn.y + 10.0f, 1u, 0u);
    if (!render_png(ui, v15_dir / "v16_tone3000_sidebar_2x.png")) return false;

    // Click variant chip "Edge"
    const auto& edge_chip = ui.layout().t3k_cards[0].chips[1];
    ui.on_pointer_down(edge_chip.rect.x + 8.0f, edge_chip.rect.y + 8.0f, 1u, 0u, 1.2);
    ui.on_pointer_up(edge_chip.rect.x + 8.0f, edge_chip.rect.y + 8.0f, 1u, 0u);
    CHECK(bridge.last_t3k_loaded_model == "m_edge");

    // Click Source dropdown -> opens kT3kSourceMenu -> click "My Uploads" (index 2)
    ui.on_pointer_down(lay.t3k_source_dd.x + 12.0f, lay.t3k_source_dd.y + 12.0f, 1u, 0u, 1.3);
    ui.on_pointer_up(lay.t3k_source_dd.x + 12.0f, lay.t3k_source_dd.y + 12.0f, 1u, 0u);
    CHECK(ui.active_overlay() == rt_amp::ui::OverlayKind::kT3kSourceMenu);
    BLImage tmp_img(rt_amp::ui::kWinWidth, rt_amp::ui::kWinHeight, BL_FORMAT_PRGB32);
    ui.render(tmp_img, 1.0f);
    bool picked_uploads = false;
    for (const auto& mi : ui.layout().menu_items) {
      if (mi.action_kind == 25 && mi.item_index == 2) {
        ui.on_pointer_down(mi.rect.x + 12.0f, mi.rect.y + 10.0f, 1u, 0u, 1.4);
        picked_uploads = true;
        break;
      }
    }
    CHECK(picked_uploads);
    CHECK(ui.snapshot().t3k_source == 2u);

    // Drag & Drop Tone3000 card onto Amp Pedalboard card
    const auto& card1 = ui.layout().t3k_cards[1];
    const rt_amp::ui::PedalCardLayout* amp_card_ptr = nullptr;
    for (const auto& vc : ui.layout().visible_cards) {
      if (vc.type == rt_amp::dsp::ModuleType::kAmp) {
        amp_card_ptr = &vc;
        break;
      }
    }
    CHECK(amp_card_ptr != nullptr);
    const auto amp_card = *amp_card_ptr;
    const int prev_loads = bridge.t3k_load_variant_calls;
    ui.on_pointer_down(card1.rect.x + 40.0f, card1.rect.y + 20.0f, 1u, 0u, 2.0);
    ui.on_pointer_move(amp_card.rect.x + amp_card.rect.w * 0.5f,
                       amp_card.rect.y + amp_card.rect.h * 0.5f, 0u);
    if (!render_png(ui, v15_dir / "v16_tone3000_drag_drop_2x.png")) return false;
    ui.on_pointer_up(amp_card.rect.x + amp_card.rect.w * 0.5f,
                     amp_card.rect.y + amp_card.rect.h * 0.5f, 1u, 0u);
    CHECK(bridge.t3k_load_variant_calls == prev_loads + 1);
    CHECK(bridge.last_t3k_loaded_tone == "t_jcm800");
    CHECK(bridge.last_t3k_load_target == 0u);

    // Logged out snapshot: left-aligned Sign In beside [Auto-Load] switch + inline Sign in CTA on expanded row
    s.t3k_logged_in = false;
    s.t3k_username.clear();
    s.t3k_auto_load = true;
    s.t3k_source = 0;
    s.t3k_gear = 0;
    s.t3k_selected_tone_id = "t_fender";
    s.t3k_items[0].is_favorited = false;
    s.t3k_has_more = false;
    ui.sync_from_bridge();
    ui.compute_layout_only();
    CHECK(!ui.layout().t3k_signin_btn.empty() && ui.layout().t3k_account_btn.empty());
    CHECK(ui.layout().t3k_signin_btn.x <= 12.0f);
    CHECK(!rects_overlap(ui.layout().t3k_signin_btn, ui.layout().t3k_autoload_btn));
    CHECK(!ui.layout().t3k_inline_signin_btn.empty());
    if (!render_png(ui, v15_dir / "v16_tone3000_logged_out_2x.png")) return false;
    const int prev_si = bridge.t3k_signin_calls;
    const auto& ib = ui.layout().t3k_inline_signin_btn;
    ui.on_pointer_down(ib.x + 16.0f, ib.y + 10.0f, 1u, 0u, 2.5);
    ui.on_pointer_up(ib.x + 16.0f, ib.y + 10.0f, 1u, 0u);
    CHECK(bridge.t3k_signin_calls == prev_si + 1);

    fs::remove_all(temp_root, ec_t);
    return true;
  };
  if (!verify_v16_tone3000_sidebar_snapshots()) return 1;

  auto verify_v16_ux_polish_snapshots = [&]() -> bool {
    namespace fs = std::filesystem;
    std::error_code ec_t;
    const fs::path v15_dir =
        fs::path("/Volumes/OTIS/Claude Outputs/Reapertips/RT Amp/ui_snapshots_v15");
    fs::create_directories(v15_dir, ec_t);

    const fs::path otis_outputs = "/Volumes/OTIS/Claude Outputs/Reapertips/RT Amp";
    const fs::path scratch_root =
        fs::exists(otis_outputs, ec_t) ? (otis_outputs / "test_scratch") : fs::temp_directory_path(ec_t);
    const fs::path temp_root = scratch_root / "ui_snapshots_v16_ux";
    fs::remove_all(temp_root, ec_t);
    fs::create_directories(temp_root, ec_t);

    MockUiBridge bridge(temp_root);
    auto& s = bridge.snap_mut();
    s.is_standalone = true;
    s.active_sample_rate_hz = 48000;
    bridge.add_chain_module(rt_amp::dsp::ModuleType::kDrive, 0);
    bridge.add_chain_module(rt_amp::dsp::ModuleType::kComp, 0);
    s.t3k_logged_in = true;
    s.t3k_username = "alejandrohf95";
    s.t3k_auto_load = true;
    s.t3k_selected_tone_id = "t_fender";
    s.t3k_items = {
        {"t_fender", "Fender Deluxe Reverb 65", "alejandrohf95", "amp-cab", "nam", "", "", "", true,
         true, false, false, 3, 1240, 210, "", "", {},
         {{"m_clean", "Clean", "https://t.com/1.nam", "nam", "2", "standard", 0},
          {"m_edge", "Edge", "https://t.com/2.nam", "nam", "2", "standard", 0}},
         "CC-BY-4.0"},
        {"t_jcm800", "Marshall JCM800 2203", "jacksound", "amp", "nam", "", "", "", false, true,
         false, false, 1, 980, 140, "", "", {}, {}, "CC0"},
        {"t_ts9", "Ibanez TS9 Tube Screamer", "pedalcraft", "pedal", "nam", "", "", "", false, true,
         false, false, 1, 710, 95, "", "", {}, {}, "CC-BY-4.0"},
    };

    rt_amp::ui::UiRenderer ui(&bridge);
    ui.sync_from_bridge();
    ui.set_sidebar_open_for_test(true);
    ui.set_sidebar_tab(rt_amp::ui::SidebarTab::kPresets);
    ui.set_active_zone(rt_amp::ui::StageZone::kAmp);
    ui.set_sidebar_section_expanded("Clean", true);
    ui.compute_layout_only();

    // 1. Sidebar Open (fixed 34 px global header, clean Presets tab, centered zone tabs, full tooltip clearance)
    CHECK(ui.layout().global_header.h == 34.0f);
    CHECK(!ui.layout().hdr_sidebar_toggle_btn.empty() && !ui.layout().hdr_brand_btn.empty());
    CHECK(ui.layout().hdr_brand_btn.w < 130.0f);
    CHECK(ui.layout().preset_save_btn.w >= 50.0f && ui.layout().preset_new_blank_btn.w >= 90.0f);
    CHECK(ui.layout().preset_new_blank_btn.x + ui.layout().preset_new_blank_btn.w <
          ui.layout().preset_prev_btn.x);
    CHECK(!ui.layout().hdr_undo_btn.empty() && !ui.layout().hdr_redo_btn.empty());
    CHECK(ui.layout().canvas_brand_btn.empty());
    CHECK(ui.layout().sidebar_rect.y == 34.0f && ui.layout().sidebar_rect.h == 510.0f);
    if (!render_png(ui, v15_dir / "v16_sidebar_open_2x.png")) return false;

    // 1b. Polish Fixes Verification (tight logo hover pill, Presets sidebar focus callout, Signal Rail drag line)
    {
      const auto& br = ui.layout().hdr_brand_btn;
      ui.on_pointer_move(br.x + br.w * 0.5f, br.y + br.h * 0.5f, 0u);
      ui.trigger_presets_callout_for_test();
      ui.set_rail_drag_preview_for_test(2);
      if (!render_png(ui, v15_dir / "v16_polish_fixes_2x.png")) return false;
      ui.set_rail_drag_preview_for_test(-1);
      ui.on_pointer_move(0.0f, 0.0f, 0u);
    }

    // 2. Sidebar Collapsed (same 1040x624 outer frame, full-width rail & Pre FX board)
    ui.set_active_zone(rt_amp::ui::StageZone::kPreFx);
    ui.set_sidebar_open_for_test(false);
    ui.compute_layout_only();
    CHECK(ui.layout().width == 1040.0f && ui.layout().height == 624.0f);
    CHECK(ui.layout().signal_rail.x == 0.0f && ui.layout().signal_rail.w == 1040.0f);
    CHECK(ui.layout().editor_canvas.x == 0.0f && ui.layout().editor_canvas.w == 1040.0f);
    CHECK(!ui.layout().board_add_right_btn.empty());
    if (!render_png(ui, v15_dir / "v16_sidebar_collapsed_2x.png")) return false;

    // 3a. Floating Preset Popover (collapsed sidebar)
    ui.open_preset_popover_for_test();
    CHECK(ui.active_overlay() == rt_amp::ui::OverlayKind::kPresetPopover);
    CHECK(!ui.layout().preset_popover_rect.empty());
    CHECK(ui.layout().preset_popover_rect.y + ui.layout().preset_popover_rect.h <=
          ui.layout().bottom_tier1.y - 8.0f);
    if (!render_png(ui, v15_dir / "v16_popovers_2x.png")) return false;

    // 3b. Add Pedal Popover from right circular + with smart vertical clamping above bottom_tier1
    ui.on_key_down(27u, 0u);  // Esc closes preset popover
    ui.set_board_scroll(ui.board_max_scroll());
    const auto& add_r = ui.layout().board_add_right_btn;
    ui.on_pointer_down(add_r.x + add_r.w * 0.5f, add_r.y + add_r.h * 0.5f, 1u, 0u, 0.2);
    ui.on_pointer_up(add_r.x + add_r.w * 0.5f, add_r.y + add_r.h * 0.5f, 1u, 0u);
    CHECK(ui.active_overlay() == rt_amp::ui::OverlayKind::kRailAddMenu);
    if (!render_png(ui, v15_dir / "v16_add_pedal_popover_2x.png")) return false;
    CHECK(ui.layout().menu_popup_rect.y >= ui.layout().editor_canvas.y + 2.0f);
    CHECK(ui.layout().menu_popup_rect.y + ui.layout().menu_popup_rect.h <=
          ui.layout().bottom_tier1.y - 8.0f);

    // 4a. Hover over removable pedal shows NO distracting outline or top-right icons; right-click opens context menu
    ui.on_key_down(27u, 0u);
    ui.set_sidebar_open_for_test(true);
    ui.set_active_zone(rt_amp::ui::StageZone::kPreFx);
    ui.compute_layout_only();
    CHECK(!ui.layout().visible_cards.empty());
    const auto& fc = ui.layout().visible_cards.front();
    CHECK(fc.hover_menu_btn.empty() && fc.hover_remove_btn.empty());
    ui.on_pointer_move(fc.rect.x + fc.rect.w - 18.0f, fc.rect.y + 16.0f, 0u);
    if (!render_png(ui, v15_dir / "v16_pedal_hover_2x.png")) return false;
    ui.on_pointer_down(fc.rect.x + fc.rect.w * 0.5f, fc.rect.y + 16.0f, 2u, 0u, 0.3);
    ui.on_pointer_up(fc.rect.x + fc.rect.w * 0.5f, fc.rect.y + 16.0f, 2u, 0u);
    CHECK(ui.active_overlay() == rt_amp::ui::OverlayKind::kRailTileMenu);
    ui.on_key_down(27u, 0u);

    // 4b. Save dropdown menu + left hover +
    ui.on_pointer_move(fc.rect.x - 10.0f, fc.rect.y + fc.rect.h * 0.5f, 0u);
    const auto& sc = ui.layout().preset_save_caret_btn;
    ui.on_pointer_down(sc.x + sc.w * 0.5f, sc.y + sc.h * 0.5f, 1u, 0u, 0.4);
    ui.on_pointer_up(sc.x + sc.w * 0.5f, sc.y + sc.h * 0.5f, 1u, 0u);
    CHECK(ui.active_overlay() == rt_amp::ui::OverlayKind::kSaveMenu);
    if (!render_png(ui, v15_dir / "v16_hover_and_save_menu_2x.png")) return false;

    // 4c. Between-module Signal Rail hover + static Option C (ZERO tile movement)
    ui.on_key_down(27u, 0u);
    ui.compute_layout_only();
    CHECK(ui.layout().rail_tiles.size() >= 2u);
    const float tile0_x_before = ui.layout().rail_tiles[0].rect.x;
    const float tile1_x_before = ui.layout().rail_tiles[1].rect.x;
    ui.set_rail_hover_gap_for_test(1);
    CHECK(!ui.layout().rail_gap_add_btn.empty());
    CHECK(std::fabs(ui.layout().rail_tiles[0].rect.x - tile0_x_before) < 0.01f);
    CHECK(std::fabs(ui.layout().rail_tiles[1].rect.x - tile1_x_before) < 0.01f);
    if (!render_png(ui, v15_dir / "v16_rail_hover_2x.png")) return false;

    // 5. Spotlight with integrated Tone3000 scope tab (even while collapsed, zero footer)
    ui.set_rail_hover_gap_for_test(-1);
    ui.set_sidebar_open_for_test(false);
    ui.set_active_zone(rt_amp::ui::StageZone::kAmp);
    const int amp_i = s.chain.find_first_index(rt_amp::dsp::ModuleType::kAmp);
    CHECK(amp_i >= 0);
    ui.open_spotlight(rt_amp::ui::SpotlightTarget::kAmpModel,
                      s.chain.slots[static_cast<size_t>(amp_i)].uid);
    ui.finish_spotlight_anim_for_test();
    ui.compute_layout_only();
    const rt_amp::ui::UiRect* t3k_scope_rect = nullptr;
    for (const auto& sc_tab : ui.layout().spotlight_scopes) {
      if (sc_tab.folder == "Tone3000") {
        t3k_scope_rect = &sc_tab.rect;
        break;
      }
    }
    CHECK(t3k_scope_rect != nullptr);
    ui.on_pointer_down(t3k_scope_rect->x + t3k_scope_rect->w * 0.5f,
                       t3k_scope_rect->y + t3k_scope_rect->h * 0.5f, 1u, 0u, 0.8);
    ui.on_pointer_up(t3k_scope_rect->x + t3k_scope_rect->w * 0.5f,
                     t3k_scope_rect->y + t3k_scope_rect->h * 0.5f, 1u, 0u);
    ui.compute_layout_only();
    CHECK(ui.layout().spotlight_t3k_cards.size() >= 2u);
    CHECK(ui.layout().spotlight_t3k_explore_btn.empty());
    if (!render_png(ui, v15_dir / "v16_spotlight_tone3000_2x.png")) return false;

    fs::remove_all(temp_root, ec_t);
    return true;
  };
  if (!verify_v16_ux_polish_snapshots()) return 1;

  auto verify_v17_dual_chain_snapshots = [&]() -> bool {
    namespace fs = std::filesystem;
    std::error_code ec_t;
    const fs::path v17_dir =
        fs::path("/Volumes/OTIS/Claude Outputs/Reapertips/RT Amp/ui_snapshots_v17");
    fs::create_directories(v17_dir, ec_t);

    const fs::path otis_outputs = "/Volumes/OTIS/Claude Outputs/Reapertips/RT Amp";
    const fs::path scratch_root =
        fs::exists(otis_outputs, ec_t) ? (otis_outputs / "test_scratch") : fs::temp_directory_path(ec_t);
    const fs::path temp_root = scratch_root / "ui_snapshots_v17";
    fs::remove_all(temp_root, ec_t);
    fs::create_directories(temp_root, ec_t);

    MockUiBridge bridge(temp_root);
    bridge.add_chain_module(rt_amp::dsp::ModuleType::kDrive, 0);
    bridge.add_chain_module(rt_amp::dsp::ModuleType::kReverb, -1);
    rt_amp::ui::UiRenderer ui(&bridge);
    ui.set_sidebar_open_for_test(true);

    // 1. Single Mode (v1.8: standalone left split square removed; Dual Split lives at top of '+' menu)
    ui.compute_layout_only();
    CHECK(ui.layout().width == 1040.0f && ui.layout().height == 624.0f);
    CHECK(ui.layout().signal_rail.h == 72.0f);
    CHECK(ui.layout().rail_split_slot_btn.empty());
    CHECK(!ui.layout().rail_add_btn.empty());
    if (!render_png(ui, v17_dir / "v17_single_split_slot_2x.png")) return false;

    if (!ui.layout().rail_tiles.empty() && ui.layout().rail_gap_count > 0) {
      const float g0x = ui.layout().rail_gap_x[0];
      ui.on_pointer_move(g0x, ui.layout().rail_tiles[0].rect.y + 28.0f, 0u);
      ui.compute_layout_only();
      CHECK(!ui.layout().rail_gap_add_btn.empty());
      if (!render_png(ui, v17_dir / "v172_single_hover_gap0_2x.png")) return false;
    }

    // 2. Click '+' menu -> Dual Split -> opens compact native Split Menu (216x172)
    const auto add_b = !ui.layout().rail_gap_add_btn.empty() ? ui.layout().rail_gap_add_btn
                                                             : ui.layout().rail_add_btn;
    ui.on_pointer_down(add_b.x + add_b.w * 0.5f, add_b.y + add_b.h * 0.5f, 1u, 0u, 0.15);
    ui.on_pointer_up(add_b.x + add_b.w * 0.5f, add_b.y + add_b.h * 0.5f, 1u, 0u);
    CHECK(ui.active_overlay() == rt_amp::ui::OverlayKind::kRailAddMenu);
    {
      BLImage tmp_menu(static_cast<int>(ui.layout().width), static_cast<int>(ui.layout().height),
                       BL_FORMAT_PRGB32);
      ui.render(tmp_menu, 1.0f);
    }
    rt_amp::ui::UiRect dual_row{};
    for (const auto& mi : ui.layout().menu_items) {
      if (mi.action_kind == 29) {
        dual_row = mi.rect;
        break;
      }
    }
    CHECK(!dual_row.empty());
    ui.on_pointer_down(dual_row.x + dual_row.w * 0.5f, dual_row.y + dual_row.h * 0.5f, 1u, 0u, 0.2);
    ui.on_pointer_up(dual_row.x + dual_row.w * 0.5f, dual_row.y + dual_row.h * 0.5f, 1u, 0u);
    CHECK(!ui.snapshot().dual_enabled);
    CHECK(ui.active_overlay() == rt_amp::ui::OverlayKind::kDualSplitPopover);
    CHECK(!ui.layout().dual_split_popover_panel.empty());
    CHECK(std::fabs(ui.layout().dual_split_popover_panel.w - 264.0f) < 0.1f);
    CHECK(std::fabs(ui.layout().dual_split_popover_panel.h - 186.0f) < 0.1f);
    CHECK(!ui.layout().dual_split_route_stereo_btn.empty());
    CHECK(!ui.layout().dual_split_route_mono_btn.empty());
    CHECK(!ui.layout().dual_split_dup_btn.empty());
    CHECK(!ui.layout().dual_split_fresh_btn.empty());
    if (!render_png(ui, v17_dir / "v171_single_split_popover_2x.png")) return false;

    // Select 'Duplicate' toggle + Stereo card -> enters Dual Mode (98px Dual Rail, window still 1040x624)
    const auto dup_btn = ui.layout().dual_split_dup_btn;
    ui.on_pointer_down(dup_btn.x + dup_btn.w * 0.5f, dup_btn.y + dup_btn.h * 0.5f, 1u, 0u, 0.25);
    ui.on_pointer_up(dup_btn.x + dup_btn.w * 0.5f, dup_btn.y + dup_btn.h * 0.5f, 1u, 0u);
    const auto st_btn = ui.layout().dual_split_route_stereo_btn;
    ui.on_pointer_down(st_btn.x + st_btn.w * 0.5f, st_btn.y + st_btn.h * 0.5f, 1u, 0u, 0.27);
    ui.on_pointer_up(st_btn.x + st_btn.w * 0.5f, st_btn.y + st_btn.h * 0.5f, 1u, 0u);
    CHECK(ui.snapshot().dual_enabled);
    ui.compute_layout_only();
    CHECK(ui.layout().width == 1040.0f && ui.layout().height == 624.0f);
    CHECK(ui.layout().signal_rail.h == 98.0f);
    CHECK(!ui.layout().rail_split_node.empty() &&
          ui.layout().rail_split_node.w >= 25.0f &&
          ui.layout().rail_split_node.w <= rt_amp::ui::kDualSplitW + 0.1f);
    CHECK(!ui.layout().rail_mix_node.empty() &&
          ui.layout().rail_mix_node.w >= 25.0f &&
          ui.layout().rail_mix_node.w <= rt_amp::ui::kDualMixW + 0.1f);
    CHECK(ui.layout().chain_sw_pill.empty());
    CHECK(ui.layout().chain_sw_a_btn.empty() && ui.layout().chain_sw_b_btn.empty());
    ui.set_active_zone(rt_amp::ui::StageZone::kAmp);
    ui.compute_layout_only();
    if (!render_png(ui, v17_dir / "v17_dual_rail_chain_a_2x.png")) return false;

    // 2b. v1.7.1 Shared Pre-Split & Post-Mix + No Pre-Split '+' + Module Icon + ⏻ Power Circle
    {
      const int32_t pre_comp = bridge.add_module_shared(rt_amp::dsp::ModuleType::kComp, 1u);
      const int32_t post_del = bridge.add_module_shared(rt_amp::dsp::ModuleType::kDelay, 2u);
      CHECK(pre_comp > 0 && post_del > 0);
      ui.sync_from_bridge();
      ui.set_active_zone(rt_amp::ui::StageZone::kPreSplit);
      ui.compute_layout_only();
      CHECK(!ui.layout().rail_presplit_drop_rect.empty());
      CHECK(!ui.layout().rail_postmix_add_btn.empty());
      int shared_pre_hits = 0;
      int shared_post_hits = 0;
      for (const auto& rt : ui.layout().rail_tiles) {
        if (rt.shared_bus == 1u) ++shared_pre_hits;
        if (rt.shared_bus == 2u) ++shared_post_hits;
      }
      CHECK(shared_pre_hits >= 1 && shared_post_hits >= 1);
      CHECK(!ui.layout().visible_cards.empty());
      CHECK(ui.layout().visible_cards[0].dual_scope_btn.empty());
      if (!render_png(ui, v17_dir / "v171_dual_shared_pre_post_2x.png")) return false;

      // Also verify Post-Mix zone brings Mix + Post-Mix tile + trailing '+' into view when selected
      ui.set_active_zone(rt_amp::ui::StageZone::kPostMix);
      ui.compute_layout_only();
      if (!render_png(ui, v17_dir / "v171_dual_postmix_visible_2x.png")) return false;

      // Clean back up before Chain B & Mixer checks
      bridge.remove_chain_module(pre_comp);
      bridge.remove_chain_module(post_del);
      ui.sync_from_bridge();
      ui.set_active_zone(rt_amp::ui::StageZone::kAmp);
      ui.compute_layout_only();
    }

    // 3. Switch to Chain B by clicking Chain B's Amp tile, pick different amp model + add Delay in Post FX
    rt_amp::ui::UiRect chain_b_amp{};
    for (const auto& rt : ui.layout().rail_tiles) {
      if (rt.chain_idx == 1u && rt.shared_bus == 0u && rt.type == rt_amp::dsp::ModuleType::kAmp) {
        chain_b_amp = rt.rect;
        break;
      }
    }
    CHECK(!chain_b_amp.empty());
    ui.on_pointer_down(chain_b_amp.x + chain_b_amp.w * 0.5f, chain_b_amp.y + chain_b_amp.h * 0.5f,
                       1u, 0u, 0.3);
    ui.on_pointer_up(chain_b_amp.x + chain_b_amp.w * 0.5f, chain_b_amp.y + chain_b_amp.h * 0.5f,
                     1u, 0u);
    CHECK(ui.snapshot().active_edit_chain == 1u);
    bridge.set_param_from_ui(rt_amp::kParamAmpModel, 2.0);
    bridge.add_chain_module(rt_amp::dsp::ModuleType::kDelay, -1);
    ui.sync_from_bridge();
    ui.compute_layout_only();
    if (!render_png(ui, v17_dir / "v17_dual_rail_chain_b_2x.png")) return false;

    // 4. Open Input Splitter Mode Popover from Split node
    for (int s = 0; s < 4; ++s) {
      const auto& rv = ui.layout().rail_viewport;
      const auto& sr = ui.layout().rail_split_node;
      if (sr.x >= rv.x && sr.x + sr.w <= rv.x + rv.w) break;
      const auto& lb = ui.layout().rail_scroll_left_btn;
      if (lb.empty()) break;
      ui.on_pointer_down(lb.x + lb.w * 0.5f, lb.y + lb.h * 0.5f, 1u, 0u, 0.35 + s * 0.01);
      ui.on_pointer_up(lb.x + lb.w * 0.5f, lb.y + lb.h * 0.5f, 1u, 0u);
    }
    const auto& spn = ui.layout().rail_split_node;
    ui.on_pointer_down(spn.x + spn.w * 0.5f, spn.y + spn.h * 0.5f, 1u, 0u, 0.4);
    ui.on_pointer_up(spn.x + spn.w * 0.5f, spn.y + spn.h * 0.5f, 1u, 0u);
    CHECK(ui.active_overlay() == rt_amp::ui::OverlayKind::kDualSplitPopover);
    CHECK(!ui.layout().dual_split_popover_panel.empty());
    if (!render_png(ui, v17_dir / "v17_dual_split_popover_2x.png")) return false;

    // Select Stereo L/R mode and open Dual Chain Mixer (576px, fixed 52px dB readout)
    const auto& lr_item = ui.layout().dual_split_mode_items[1];
    ui.on_pointer_down(lr_item.x + 20.0f, lr_item.y + 12.0f, 1u, 0u, 0.5);
    ui.on_pointer_up(lr_item.x + 20.0f, lr_item.y + 12.0f, 1u, 0u);
    CHECK(ui.snapshot().dual_split_mode == 1u);

    for (int s = 0; s < 4; ++s) {
      const auto& rv = ui.layout().rail_viewport;
      const auto& mr = ui.layout().rail_mix_node;
      if (mr.x + mr.w <= rv.x + rv.w && mr.x >= rv.x) break;
      const auto& rb = ui.layout().rail_scroll_right_btn;
      if (rb.empty()) break;
      ui.on_pointer_down(rb.x + rb.w * 0.5f, rb.y + rb.h * 0.5f, 1u, 0u, 0.55 + s * 0.01);
      ui.on_pointer_up(rb.x + rb.w * 0.5f, rb.y + rb.h * 0.5f, 1u, 0u);
    }
    const auto& mxn = ui.layout().rail_mix_node;
    ui.on_pointer_down(mxn.x + mxn.w * 0.5f, mxn.y + mxn.h * 0.5f, 1u, 0u, 0.6);
    ui.on_pointer_up(mxn.x + mxn.w * 0.5f, mxn.y + mxn.h * 0.5f, 1u, 0u);
    ui.compute_layout_only();
    const float exp_mw =
        std::min(rt_amp::ui::kDualMixerPanelW + 76.0f, ui.layout().editor_canvas.w - 28.0f);
    CHECK(std::fabs(ui.layout().dual_mixer_card.w - exp_mw) < 0.5f);

    // Verify fixed 52px dB readout width invariance across +0.0 dB / -48.5 dB / -inf
    const float db_a_w0 = ui.layout().dual_mixer_strips[0].db_readout.w;
    const float db_a_x0 = ui.layout().dual_mixer_strips[0].db_readout.x;
    CHECK(std::fabs(db_a_w0 - 52.0f) < 0.1f);
    bridge.set_param_from_ui(rt_amp::kParamMixALevelDb, -48.5);
    ui.sync_from_bridge();
    ui.compute_layout_only();
    CHECK(std::fabs(ui.layout().dual_mixer_strips[0].db_readout.w - 52.0f) < 0.1f);
    CHECK(std::fabs(ui.layout().dual_mixer_strips[0].db_readout.x - db_a_x0) < 0.1f);
    bridge.set_param_from_ui(rt_amp::kParamMixALevelDb, -60.0);
    ui.sync_from_bridge();
    ui.compute_layout_only();
    CHECK(std::fabs(ui.layout().dual_mixer_strips[0].db_readout.w - 52.0f) < 0.1f);
    CHECK(std::fabs(ui.layout().dual_mixer_strips[0].db_readout.x - db_a_x0) < 0.1f);

    // Stage realistic mixer values & meters for screenshot inspection
    bridge.set_param_from_ui(rt_amp::kParamMixALevelDb, 0.0);
    bridge.set_param_from_ui(rt_amp::kParamMixBLevelDb, -3.5);
    bridge.set_param_from_ui(rt_amp::kParamMixAPan, -75.0);
    bridge.set_param_from_ui(rt_amp::kParamMixBPan, 75.0);
    bridge.set_param_from_ui(rt_amp::kParamMixBDelayMs, 11.4);
    bridge.set_mix_fader_link(true);
    ui.sync_from_bridge();
    ui.set_mix_meters_for_test(0.66f, 0.64f, 0.54f, 0.52f);
    ui.compute_layout_only();
    if (!render_png(ui, v17_dir / "v17_dual_mixer_2x.png")) return false;

    fs::remove_all(temp_root, ec_t);
    return true;
  };
  if (!verify_v17_dual_chain_snapshots()) return 1;

  auto verify_v172_rail_polish_snapshots = [&]() -> bool {
    const fs::path temp_root = out_dir / "_v172_tmp";
    std::error_code ec_t;
    fs::remove_all(temp_root, ec_t);
    fs::create_directories(temp_root, ec_t);

    MockUiBridge bridge(temp_root);
    auto bsnap = [&]() -> rt_amp::ui::UiSnapshot {
      rt_amp::ui::UiSnapshot s{};
      bridge.read_snapshot(s);
      return s;
    };
    const auto init_snap = bsnap();
    for (uint8_t i = 0; i < init_snap.chain.count; ++i) {
      const auto& s = init_snap.chain.slots[i];
      if (!rt_amp::dsp::is_core_module(s.type)) {
        bridge.remove_chain_module(s.uid);
      }
    }
    bridge.add_chain_module(rt_amp::dsp::ModuleType::kComp, 0);
    bridge.add_chain_module(rt_amp::dsp::ModuleType::kDrive, 1);
    bridge.add_chain_module(rt_amp::dsp::ModuleType::kDelay, -1);
    bridge.add_chain_module(rt_amp::dsp::ModuleType::kReverb, -1);
    rt_amp::ui::UiRenderer ui(&bridge);
    ui.sync_from_bridge();
    ui.compute_layout_only();

    const fs::path v172_dir = out_dir / "ui_snapshots_v17";
    fs::create_directories(v172_dir, ec_t);

    // 1. Resizable Signal Rail Height (-12 to +28 px), cursor hint kResizeNs, double-click reset & Dual clearance
    CHECK(!ui.layout().rail_resize_handle.empty());
    {
      const auto h0 = ui.layout().rail_resize_handle;
      const float hx = h0.x + h0.w * 0.5f;
      const float hy = h0.y + h0.h * 0.5f;
      ui.on_pointer_move(hx, hy, 0u);
      CHECK(ui.cursor_hint() == rt_amp::ui::UiCursorHint::kResizeNs);

      // Drag down +50 px -> clamps cleanly at 0 px (default max rail height)
      ui.on_pointer_down(hx, hy, 1u, 0u, 1.0);
      ui.on_pointer_move(hx, hy + 50.0f, 0u);
      ui.on_pointer_up(hx, hy + 50.0f, 1u, 0u);
      ui.compute_layout_only();
      CHECK(std::fabs(ui.layout().signal_rail.h - rt_amp::ui::kRailH) < 0.1f);
      CHECK(std::fabs(bsnap().rail_height_offset - 0.0f) < 0.1f);
      if (!render_png(ui, v172_dir / "v172_rail_resize_plus28_2x.png")) return false;

      // Drag up -60 px -> clamps cleanly at -24 px (compact collapse)
      const auto h1 = ui.layout().rail_resize_handle;
      ui.on_pointer_down(h1.x + h1.w * 0.5f, h1.y + h1.h * 0.5f, 1u, 0u, 2.0);
      ui.on_pointer_move(h1.x + h1.w * 0.5f, h1.y + h1.h * 0.5f - 60.0f, 0u);
      ui.on_pointer_up(h1.x + h1.w * 0.5f, h1.y + h1.h * 0.5f - 60.0f, 1u, 0u);
      ui.compute_layout_only();
      CHECK(std::fabs(ui.layout().signal_rail.h - (rt_amp::ui::kRailH - 24.0f)) < 0.1f);
      CHECK(std::fabs(bsnap().rail_height_offset - (-24.0f)) < 0.1f);

      // Double-click divider -> resets back to 0 px
      const auto h2 = ui.layout().rail_resize_handle;
      const float rcx = h2.x + h2.w * 0.5f;
      const float rcy = h2.y + h2.h * 0.5f;
      ui.on_pointer_down(rcx, rcy, 1u, 0u, 3.0);
      ui.on_pointer_up(rcx, rcy, 1u, 0u);
      ui.compute_layout_only();
      const auto h2b = ui.layout().rail_resize_handle;
      ui.on_pointer_down(h2b.x + h2b.w * 0.5f, h2b.y + h2b.h * 0.5f, 1u, 0u, 3.15);
      ui.on_pointer_up(h2b.x + h2b.w * 0.5f, h2b.y + h2b.h * 0.5f, 1u, 0u);
      ui.compute_layout_only();
      CHECK(std::fabs(ui.layout().signal_rail.h - rt_amp::ui::kRailH) < 0.1f);
      CHECK(std::fabs(bsnap().rail_height_offset) < 0.1f);
    }

    // 2. Single-mode Multi-Select (Cmd+Click, Shift+Click), native bar, group drag, Option+Drag & 1-step Undo
    {
      int32_t comp_uid = 0, drv_uid = 0, dly_uid = 0, rev_uid = 0, amp_uid = 0;
      auto find_tile_center = [&](int32_t uid, float& cx, float& cy) -> bool {
        for (const auto& rt : ui.layout().rail_tiles) {
          if (rt.uid == uid) {
            cx = rt.rect.x + rt.rect.w * 0.5f;
            cy = rt.rect.y + rt.rect.h * 0.5f;
            return true;
          }
        }
        return false;
      };
      for (const auto& rt : ui.layout().rail_tiles) {
        if (rt.type == rt_amp::dsp::ModuleType::kComp) comp_uid = rt.uid;
        else if (rt.type == rt_amp::dsp::ModuleType::kDrive) drv_uid = rt.uid;
        else if (rt.type == rt_amp::dsp::ModuleType::kDelay) dly_uid = rt.uid;
        else if (rt.type == rt_amp::dsp::ModuleType::kReverb) rev_uid = rt.uid;
        else if (rt.type == rt_amp::dsp::ModuleType::kAmp) amp_uid = rt.uid;
      }
      CHECK(comp_uid > 0 && drv_uid > 0 && dly_uid > 0 && rev_uid > 0 && amp_uid > 0);

      float x = 0.0f, y = 0.0f;
      CHECK(find_tile_center(comp_uid, x, y));
      ui.on_pointer_down(x, y, 1u, 0u, 4.0);
      ui.on_pointer_up(x, y, 1u, 0u);
      // Cmd+Click Drive -> 2 selected
      CHECK(find_tile_center(drv_uid, x, y));
      ui.on_pointer_down(x, y, 1u, rt_amp::ui::kModCmd, 4.1);
      ui.on_pointer_up(x, y, 1u, rt_amp::ui::kModCmd);
      ui.compute_layout_only();
      CHECK(!ui.layout().multi_bar_rect.empty());
      CHECK(ui.layout().zone_tabs.empty());
      CHECK(!ui.layout().multi_bar_bypass_btn.empty() && !ui.layout().multi_bar_dup_btn.empty() &&
            !ui.layout().multi_bar_remove_btn.empty() && !ui.layout().multi_bar_clear_btn.empty());

      // Shift+Click Reverb from Drive anchor -> selects Drive, Delay, Reverb (core Amp/Cab stay excluded)
      CHECK(find_tile_center(rev_uid, x, y));
      ui.on_pointer_down(x, y, 1u, rt_amp::ui::kModShift, 4.2);
      ui.on_pointer_up(x, y, 1u, rt_amp::ui::kModShift);
      ui.compute_layout_only();
      int multi_count = 0;
      bool amp_marked_multi = false;
      for (const auto& rt : ui.layout().rail_tiles) {
        if (rt.multi_selected) ++multi_count;
        if (rt.uid == amp_uid && rt.multi_selected) amp_marked_multi = true;
      }
      CHECK(multi_count == 3 && !amp_marked_multi);
      if (!render_png(ui, v172_dir / "v172_single_multiselect_2x.png")) return false;

      // Contextual Bypass button + 1-step Undo
      const auto bbtn = ui.layout().multi_bar_bypass_btn;
      ui.on_pointer_down(bbtn.x + bbtn.w * 0.5f, bbtn.y + bbtn.h * 0.5f, 1u, 0u, 4.3);
      ui.on_pointer_up(bbtn.x + bbtn.w * 0.5f, bbtn.y + bbtn.h * 0.5f, 1u, 0u);
      const auto b0 = bsnap();
      CHECK(!b0.chain.slots[static_cast<size_t>(b0.chain.find_index_by_uid(drv_uid))].enabled);
      CHECK(!b0.chain.slots[static_cast<size_t>(b0.chain.find_index_by_uid(rev_uid))].enabled);
      CHECK(ui.on_key_down('z', rt_amp::ui::kModCmd));
      const auto b1 = bsnap();
      CHECK(b1.chain.slots[static_cast<size_t>(b1.chain.find_index_by_uid(drv_uid))].enabled);
      CHECK(b1.chain.slots[static_cast<size_t>(b1.chain.find_index_by_uid(rev_uid))].enabled);

      // Zero-jump initial drag pickup: crossing 4px threshold keeps neighbors stationary (<0.5px)
      {
        float drv_before_x = 0.0f, drv_y_d = 0.0f;
        CHECK(find_tile_center(drv_uid, drv_before_x, drv_y_d));
        CHECK(find_tile_center(comp_uid, x, y));
        ui.on_pointer_down(x, y, 1u, 0u, 4.55);
        ui.on_pointer_move(x + 6.0f, y, 0u);
        ui.compute_layout_only();
        float drv_after_x = 0.0f;
        CHECK(find_tile_center(drv_uid, drv_after_x, drv_y_d));
        CHECK(std::fabs(drv_after_x - drv_before_x) < 0.5f);
        ui.on_pointer_up(x + 6.0f, y, 1u, 0u);
        ui.compute_layout_only();
      }

      // Re-select Comp + Drive, verify Live Reorder 'Drop' slot & group move, then Undo
      CHECK(find_tile_center(comp_uid, x, y));
      ui.on_pointer_down(x, y, 1u, 0u, 4.4);
      ui.on_pointer_up(x, y, 1u, 0u);
      CHECK(find_tile_center(drv_uid, x, y));
      ui.on_pointer_down(x, y, 1u, rt_amp::ui::kModCmd, 4.5);
      ui.on_pointer_up(x, y, 1u, rt_amp::ui::kModCmd);
      ui.compute_layout_only();

      float target_x = 0.0f, target_y = 0.0f;
      CHECK(find_tile_center(rev_uid, target_x, target_y));
      CHECK(find_tile_center(comp_uid, x, y));
      ui.on_pointer_down(x, y, 1u, 0u, 4.6);
      ui.on_pointer_move(target_x + 30.0f, y, 0u);
      ui.compute_layout_only();
      CHECK(!ui.layout().rail_drop_slot_rect.empty());
      if (!render_png(ui, v172_dir / "v172_single_live_drag_2x.png")) return false;
      ui.on_pointer_up(target_x + 30.0f, y, 1u, 0u);
      ui.compute_layout_only();
      const auto ch_moved_snap = bsnap();
      const auto& ch_moved = ch_moved_snap.chain;
      CHECK(ch_moved.find_index_by_uid(comp_uid) > ch_moved.find_first_index(rt_amp::dsp::ModuleType::kCab));
      CHECK(ch_moved.find_index_by_uid(drv_uid) == ch_moved.find_index_by_uid(comp_uid) + 1);
      CHECK(ui.on_key_down('z', rt_amp::ui::kModCmd));

      // Re-select Comp + Drive, Option+Drag duplicate, then 1-step Undo removes both duplicates
      const size_t fx_before = bsnap().chain.fx_count();
      CHECK(find_tile_center(comp_uid, x, y));
      ui.on_pointer_down(x, y, 1u, 0u, 4.7);
      ui.on_pointer_up(x, y, 1u, 0u);
      CHECK(find_tile_center(drv_uid, x, y));
      ui.on_pointer_down(x, y, 1u, rt_amp::ui::kModCmd, 4.8);
      ui.on_pointer_up(x, y, 1u, rt_amp::ui::kModCmd);
      ui.compute_layout_only();
      CHECK(find_tile_center(rev_uid, target_x, target_y));
      CHECK(find_tile_center(comp_uid, x, y));
      ui.on_pointer_down(x, y, 1u, rt_amp::ui::kModAlt, 4.9);
      ui.on_pointer_move(target_x + 30.0f, y, rt_amp::ui::kModAlt);
      ui.on_pointer_up(target_x + 30.0f, y, 1u, rt_amp::ui::kModAlt);
      CHECK(bsnap().chain.fx_count() == fx_before + 2u);
      CHECK(ui.on_key_down('z', rt_amp::ui::kModCmd));
      CHECK(bsnap().chain.fx_count() == fx_before);

      // Esc clears multi-select
      CHECK(find_tile_center(comp_uid, x, y));
      ui.on_pointer_down(x, y, 1u, 0u, 5.0);
      ui.on_pointer_up(x, y, 1u, 0u);
      CHECK(find_tile_center(drv_uid, x, y));
      ui.on_pointer_down(x, y, 1u, rt_amp::ui::kModCmd, 5.1);
      ui.on_pointer_up(x, y, 1u, rt_amp::ui::kModCmd);
      ui.compute_layout_only();
      CHECK(!ui.layout().multi_bar_rect.empty());
      CHECK(ui.on_key_down(27u, 0u));
      CHECK(ui.layout().multi_bar_rect.empty());

      // Click empty editor_canvas area clears multi-select; Backspace removes in 1-step Undo
      CHECK(find_tile_center(comp_uid, x, y));
      ui.on_pointer_down(x, y, 1u, 0u, 5.2);
      ui.on_pointer_up(x, y, 1u, 0u);
      CHECK(find_tile_center(drv_uid, x, y));
      ui.on_pointer_down(x, y, 1u, rt_amp::ui::kModCmd, 5.3);
      ui.on_pointer_up(x, y, 1u, rt_amp::ui::kModCmd);
      ui.compute_layout_only();
      CHECK(!ui.layout().multi_bar_rect.empty());
      const auto& ec_r = ui.layout().editor_canvas;
      ui.on_pointer_down(ec_r.x + ec_r.w - 8.0f, ec_r.y + ec_r.h - 8.0f, 1u, 0u, 5.4);
      ui.on_pointer_up(ec_r.x + ec_r.w - 8.0f, ec_r.y + ec_r.h - 8.0f, 1u, 0u);
      CHECK(ui.layout().multi_bar_rect.empty());

      CHECK(find_tile_center(comp_uid, x, y));
      ui.on_pointer_down(x, y, 1u, 0u, 5.5);
      ui.on_pointer_up(x, y, 1u, 0u);
      CHECK(find_tile_center(drv_uid, x, y));
      ui.on_pointer_down(x, y, 1u, rt_amp::ui::kModCmd, 5.6);
      ui.on_pointer_up(x, y, 1u, rt_amp::ui::kModCmd);
      ui.compute_layout_only();
      const size_t fx_pre_del = bsnap().chain.fx_count();
      // R3: Backspace/Delete removes selected non-core rig modules (with Undo); explicit Batch Remove also works.
      CHECK(ui.on_key_down(8u, 0u));
      CHECK(bsnap().chain.fx_count() == fx_pre_del - 2u);
      CHECK(ui.on_key_down('z', rt_amp::ui::kModCmd));
      CHECK(bsnap().chain.fx_count() == fx_pre_del);
      // Re-select both to verify explicit Batch Remove button still works.
      CHECK(find_tile_center(comp_uid, x, y));
      ui.on_pointer_down(x, y, 1u, 0u, 5.65);
      ui.on_pointer_up(x, y, 1u, 0u);
      CHECK(find_tile_center(drv_uid, x, y));
      ui.on_pointer_down(x, y, 1u, rt_amp::ui::kModCmd, 5.68);
      ui.on_pointer_up(x, y, 1u, rt_amp::ui::kModCmd);
      ui.compute_layout_only();
      const auto rm_btn = ui.layout().multi_bar_remove_btn;
      CHECK(!rm_btn.empty());
      ui.on_pointer_down(rm_btn.x + rm_btn.w * 0.5f, rm_btn.y + rm_btn.h * 0.5f, 1u, 0u, 5.7);
      ui.on_pointer_up(rm_btn.x + rm_btn.w * 0.5f, rm_btn.y + rm_btn.h * 0.5f, 1u, 0u);
      CHECK(bsnap().chain.fx_count() == fx_pre_del - 2u);
      CHECK(ui.on_key_down('z', rt_amp::ui::kModCmd));
      CHECK(bsnap().chain.fx_count() == fx_pre_del);
    }

    // 3. Dual Mode: Hover '+' in Chain A & B, Multi-Select, Live Reorder Drop Slot & +28px Clearance
    {
      CHECK(ui.layout().rail_gap_count > 0 && !ui.layout().rail_tiles.empty());
      ui.on_pointer_move(ui.layout().rail_gap_x[0],
                         ui.layout().rail_tiles[0].rect.y + ui.layout().rail_tiles[0].rect.h * 0.5f,
                         0u);
      ui.compute_layout_only();
      const auto add_slot = ui.layout().rail_gap_add_btn;
      CHECK(!add_slot.empty());
      ui.on_pointer_down(add_slot.x + add_slot.w * 0.5f, add_slot.y + add_slot.h * 0.5f, 1u, 0u, 5.45);
      ui.on_pointer_up(add_slot.x + add_slot.w * 0.5f, add_slot.y + add_slot.h * 0.5f, 1u, 0u);
      {
        BLImage tmp_menu(static_cast<int>(ui.layout().width), static_cast<int>(ui.layout().height),
                         BL_FORMAT_PRGB32);
        ui.render(tmp_menu, 1.0f);
      }
      rt_amp::ui::UiRect dual_row{};
      for (const auto& mi : ui.layout().menu_items) {
        if (mi.action_kind == 29) {
          dual_row = mi.rect;
          break;
        }
      }
      CHECK(!dual_row.empty());
      ui.on_pointer_down(dual_row.x + dual_row.w * 0.5f, dual_row.y + dual_row.h * 0.5f, 1u, 0u, 5.5);
      ui.on_pointer_up(dual_row.x + dual_row.w * 0.5f, dual_row.y + dual_row.h * 0.5f, 1u, 0u);
      const auto dup_split = ui.layout().dual_split_dup_btn;
      CHECK(!dup_split.empty());
      ui.on_pointer_down(dup_split.x + dup_split.w * 0.5f, dup_split.y + dup_split.h * 0.5f, 1u, 0u, 5.6);
      ui.on_pointer_up(dup_split.x + dup_split.w * 0.5f, dup_split.y + dup_split.h * 0.5f, 1u, 0u);
      const auto st_split = ui.layout().dual_split_route_stereo_btn;
      CHECK(!st_split.empty());
      ui.on_pointer_down(st_split.x + st_split.w * 0.5f, st_split.y + st_split.h * 0.5f, 1u, 0u, 5.65);
      ui.on_pointer_up(st_split.x + st_split.w * 0.5f, st_split.y + st_split.h * 0.5f, 1u, 0u);
      CHECK(ui.snapshot().dual_enabled);
      bridge.set_active_edit_chain(1u);
      bridge.add_chain_module(rt_amp::dsp::ModuleType::kComp, 0);
      bridge.set_active_edit_chain(0u);
      ui.sync_from_bridge();
      ui.set_active_zone(rt_amp::ui::StageZone::kAmp);
      ui.compute_layout_only();

      // At rest, rail_gap_add_btn is empty
      ui.on_pointer_move(10.0f, 10.0f, 0u);
      CHECK(ui.layout().rail_gap_add_btn.empty());

      // Hover Chain A internal gap
      const float ay = ui.layout().rail_chain_a_row.y + ui.layout().rail_chain_a_row.h * 0.5f;
      CHECK(ui.layout().rail_gap_count > 1);
      const float ax = ui.layout().rail_gap_x[1];
      ui.on_pointer_move(ax, ay, 0u);
      ui.compute_layout_only();
      CHECK(!ui.layout().rail_gap_add_btn.empty());
      if (!render_png(ui, v172_dir / "v172_dual_hover_plus_a_2x.png")) return false;

      // Click Chain A hover '+' -> opens Add menu and targets Chain A
      const auto gbtn_a = ui.layout().rail_gap_add_btn;
      ui.on_pointer_down(gbtn_a.x + gbtn_a.w * 0.5f, gbtn_a.y + gbtn_a.h * 0.5f, 1u, 0u, 6.0);
      ui.on_pointer_up(gbtn_a.x + gbtn_a.w * 0.5f, gbtn_a.y + gbtn_a.h * 0.5f, 1u, 0u);
      CHECK(ui.active_overlay() == rt_amp::ui::OverlayKind::kRailAddMenu);
      CHECK(ui.snapshot().active_edit_chain == 0u);
      CHECK(ui.on_key_down(27u, 0u));

      // Hover Chain B internal gap
      const float by = ui.layout().rail_chain_b_row.y + ui.layout().rail_chain_b_row.h * 0.5f;
      CHECK(ui.layout().rail_b_gap_count > 1);
      const float bx = ui.layout().rail_b_gap_x[1];
      ui.on_pointer_move(bx, by, 0u);
      ui.compute_layout_only();
      CHECK(!ui.layout().rail_gap_add_btn.empty());
      if (!render_png(ui, v172_dir / "v172_dual_hover_plus_b_2x.png")) return false;
      const auto gbtn_b = ui.layout().rail_gap_add_btn;
      ui.on_pointer_down(gbtn_b.x + gbtn_b.w * 0.5f, gbtn_b.y + gbtn_b.h * 0.5f, 1u, 0u, 6.1);
      ui.on_pointer_up(gbtn_b.x + gbtn_b.w * 0.5f, gbtn_b.y + gbtn_b.h * 0.5f, 1u, 0u);
      CHECK(ui.active_overlay() == rt_amp::ui::OverlayKind::kRailAddMenu);
      CHECK(ui.snapshot().active_edit_chain == 1u);
      CHECK(ui.on_key_down(27u, 0u));
      ui.on_pointer_move(10.0f, 10.0f, 0u);

      // Dual Live Reorder preview (dragging Chain A Comp into Chain B row)
      int32_t a_comp = 0, a_drv = 0;
      rt_amp::ui::UiRect a_comp_r{}, a_drv_r{};
      for (const auto& rt : ui.layout().rail_tiles) {
        if (rt.chain_idx == 0u && rt.shared_bus == 0u && rt.type == rt_amp::dsp::ModuleType::kComp) {
          a_comp = rt.uid;
          a_comp_r = rt.rect;
        } else if (rt.chain_idx == 0u && rt.shared_bus == 0u && rt.type == rt_amp::dsp::ModuleType::kDrive) {
          a_drv = rt.uid;
          a_drv_r = rt.rect;
        }
      }
      CHECK(a_comp > 0 && a_drv > 0);
      ui.on_pointer_down(a_comp_r.x + a_comp_r.w * 0.5f, a_comp_r.y + a_comp_r.h * 0.5f, 1u, 0u, 6.2);
      ui.on_pointer_move(ui.layout().rail_chain_b_row.x + 120.0f, by, 0u);
      ui.compute_layout_only();
      CHECK(!ui.layout().rail_drop_slot_rect.empty());
      if (!render_png(ui, v172_dir / "v172_dual_live_drag_2x.png")) return false;
      ui.on_pointer_up(ui.layout().rail_chain_b_row.x + 120.0f, by, 1u, 0u);
      CHECK(bsnap().chain_b.find_index_by_uid(ui.selected_slot_uid()) >= 0);
      CHECK(ui.on_key_down('z', rt_amp::ui::kModCmd));
      CHECK(bsnap().chain.find_index_by_uid(a_comp) >= 0);

      // Dual Multi-Select +28px resize clearance check (both Pedal cards & Mixer)
      ui.compute_layout_only();
      for (const auto& rt : ui.layout().rail_tiles) {
        if (rt.uid == a_comp) a_comp_r = rt.rect;
        if (rt.uid == a_drv) a_drv_r = rt.rect;
      }
      ui.on_pointer_down(a_comp_r.x + a_comp_r.w * 0.5f, a_comp_r.y + a_comp_r.h * 0.5f, 1u, 0u, 6.3);
      ui.on_pointer_up(a_comp_r.x + a_comp_r.w * 0.5f, a_comp_r.y + a_comp_r.h * 0.5f, 1u, 0u);
      ui.on_pointer_down(a_drv_r.x + a_drv_r.w * 0.5f, a_drv_r.y + a_drv_r.h * 0.5f, 1u, rt_amp::ui::kModCmd, 6.4);
      ui.on_pointer_up(a_drv_r.x + a_drv_r.w * 0.5f, a_drv_r.y + a_drv_r.h * 0.5f, 1u, rt_amp::ui::kModCmd);
      ui.compute_layout_only();
      CHECK(!ui.layout().multi_bar_rect.empty());
      if (!render_png(ui, v172_dir / "v172_dual_multiselect_2x.png")) return false;

      // Resize Dual Rail to +28 px and verify Pedal & Mixer cards scale cleanly above bottom tooltip
      const auto dh = ui.layout().rail_resize_handle;
      ui.on_pointer_down(dh.x + dh.w * 0.5f, dh.y + dh.h * 0.5f, 1u, 0u, 6.5);
      ui.on_pointer_move(dh.x + dh.w * 0.5f, dh.y + dh.h * 0.5f + 28.0f, 0u);
      ui.on_pointer_up(dh.x + dh.w * 0.5f, dh.y + dh.h * 0.5f + 28.0f, 1u, 0u);
      ui.compute_layout_only();
      CHECK(std::fabs(ui.layout().signal_rail.h - rt_amp::ui::kDualRailH) < 0.1f);
      CHECK(ui.layout().board_scale >= 0.80f && ui.layout().board_scale <= 1.001f);
      for (const auto& vc : ui.layout().visible_cards) {
        const auto sr = ui.board_rect_to_screen(vc.rect);
        CHECK(sr.y + sr.h <= ui.layout().tooltip_rect.y - 2.0f);
      }
      if (!render_png(ui, v172_dir / "v172_dual_rail_resize_plus28_2x.png")) return false;
      ui.set_active_zone(rt_amp::ui::StageZone::kMix);
      ui.compute_layout_only();
      if (!ui.layout().dual_mixer_card.empty()) {
        const auto msr = ui.board_rect_to_screen(ui.layout().dual_mixer_card);
        CHECK(msr.y + msr.h <= ui.layout().tooltip_rect.y - 2.0f);
      }

      // Reset rail height to default and verify Pre-Split between-module reorder + live Drop slot
      const auto dhr = ui.layout().rail_resize_handle;
      const float drx = dhr.x + dhr.w * 0.5f;
      const float dry = dhr.y + dhr.h * 0.5f;
      ui.on_pointer_down(drx, dry, 1u, 0u, 6.7);
      ui.on_pointer_up(drx, dry, 1u, 0u);
      ui.compute_layout_only();
      const auto dhr2 = ui.layout().rail_resize_handle;
      ui.on_pointer_down(dhr2.x + dhr2.w * 0.5f, dhr2.y + dhr2.h * 0.5f, 1u, 0u, 6.85);
      ui.on_pointer_up(dhr2.x + dhr2.w * 0.5f, dhr2.y + dhr2.h * 0.5f, 1u, 0u);
      ui.compute_layout_only();
      CHECK(std::fabs(ui.layout().signal_rail.h - rt_amp::ui::kDualRailH) < 0.1f);

      const int32_t pre1 = bridge.add_module_shared(rt_amp::dsp::ModuleType::kComp, 1u);
      const int32_t pre2 = bridge.add_module_shared(rt_amp::dsp::ModuleType::kDrive, 1u);
      CHECK(pre1 > 0 && pre2 > 0);
      ui.sync_from_bridge();
      ui.set_active_zone(rt_amp::ui::StageZone::kPreSplit);
      ui.compute_layout_only();
      rt_amp::ui::UiRect p1r{}, p2r{};
      for (const auto& rt : ui.layout().rail_tiles) {
        if (rt.uid == pre1) p1r = rt.rect;
        if (rt.uid == pre2) p2r = rt.rect;
      }
      CHECK(!p1r.empty() && !p2r.empty());
      ui.on_pointer_down(p1r.x + p1r.w * 0.5f, p1r.y + p1r.h * 0.5f, 1u, 0u, 7.0);
      ui.on_pointer_move(p2r.x + p2r.w * 0.5f, p1r.y + p1r.h * 0.5f, 0u);
      ui.compute_layout_only();
      CHECK(!ui.layout().rail_drop_slot_rect.empty());
      CHECK(ui.layout().rail_drop_slot_shared_bus == 1u);
      if (!render_png(ui, v172_dir / "v172_dual_presplit_reorder_2x.png")) return false;
      ui.on_pointer_up(p2r.x + p2r.w * 0.5f, p1r.y + p1r.h * 0.5f, 1u, 0u);
      const auto pre_after = bsnap();
      CHECK(pre_after.chain.find_index_by_uid(pre1) > pre_after.chain.find_index_by_uid(pre2));
      CHECK(ui.on_key_down('z', rt_amp::ui::kModCmd));
      const auto pre_undone = bsnap();
      CHECK(pre_undone.chain.find_index_by_uid(pre1) < pre_undone.chain.find_index_by_uid(pre2));
    }

    fs::remove_all(temp_root, ec_t);
    return true;
  };
  if (!verify_v172_rail_polish_snapshots()) return 1;

  auto verify_v18_polish_and_looper_snapshots = [&]() -> bool {
    const fs::path temp_root = out_dir / "_v18_tmp";
    std::error_code ec_t;
    fs::remove_all(temp_root, ec_t);
    fs::create_directories(temp_root, ec_t);

    MockUiBridge bridge(temp_root);
    auto bsnap = [&]() -> rt_amp::ui::UiSnapshot {
      rt_amp::ui::UiSnapshot s{};
      bridge.read_snapshot(s);
      return s;
    };

    rt_amp::ui::UiRenderer ui(&bridge);
    ui.sync_from_bridge();
    ui.compute_layout_only();

    const fs::path v18_dir("/Volumes/OTIS/Claude Outputs/Reapertips/RT Amp/ui_snapshots_v18");
    fs::create_directories(v18_dir, ec_t);

    // --- Wave 2: Resizable Sidebar, Typography, Collapse-All, Modules Fluid Grid, Dual-Chain Solo ---
    CHECK(std::fabs(ui.layout().sidebar_rect.w - 259.0f) < 0.1f);
    CHECK(std::fabs(ui.sidebar_width_for_test() - 259.0f) < 0.1f);
    CHECK(!ui.layout().sidebar_resize_handle.empty());
    CHECK(!ui.layout().preset_collapse_all_btn.empty());
    CHECK(!ui.layout().preset_save_btn.empty());
    CHECK(!ui.layout().in_lock_btn.empty() && !ui.layout().out_lock_btn.empty());

    // Hover divider shows kResizeEw, drag to min 205 and max 360
    const float sh_y = ui.layout().sidebar_resize_handle.y + 80.0f;
    ui.on_pointer_move(ui.layout().sidebar_resize_handle.x + 2.0f, sh_y, 0u);
    CHECK(ui.cursor_hint() == rt_amp::ui::UiCursorHint::kResizeEw);
    ui.on_pointer_down(ui.layout().sidebar_resize_handle.x + 2.0f, sh_y, 1u, 0u, 1.0);
    ui.on_pointer_move(180.0f, sh_y, 0u);
    CHECK(std::fabs(ui.sidebar_width_for_test() - 205.0f) < 0.1f);
    ui.on_pointer_move(340.0f, sh_y, 0u);
    CHECK(std::fabs(ui.sidebar_width_for_test() - 340.0f) < 0.1f);
    ui.on_pointer_move(400.0f, sh_y, 0u);
    CHECK(std::fabs(ui.sidebar_width_for_test() - 360.0f) < 0.1f);
    ui.on_pointer_move(310.0f, sh_y, 0u);
    ui.on_pointer_up(310.0f, sh_y, 1u, 0u);
    CHECK(std::fabs(ui.sidebar_width_for_test() - 310.0f) < 0.1f);

    // Drag < 150 px snaps closed on pointer up, then top-left toggle restores last width (310 px)
    ui.on_pointer_down(ui.layout().sidebar_resize_handle.x + 2.0f, sh_y, 1u, 0u, 2.0);
    ui.on_pointer_move(120.0f, sh_y, 0u);
    ui.on_pointer_up(120.0f, sh_y, 1u, 0u);
    ui.compute_layout_only();
    CHECK(ui.layout().sidebar_rect.empty());
    const auto tog = ui.layout().hdr_sidebar_toggle_btn;
    ui.on_pointer_down(tog.x + tog.w * 0.5f, tog.y + tog.h * 0.5f, 1u, 0u, 2.5);
    ui.on_pointer_up(tog.x + tog.w * 0.5f, tog.y + tog.h * 0.5f, 1u, 0u);
    CHECK(ui.sidebar_open_for_test());
    CHECK(std::fabs(ui.sidebar_width_for_test() - 310.0f) < 0.1f);
    ui.set_sidebar_open_for_test(true);
    CHECK(std::fabs(ui.layout().sidebar_rect.w - 310.0f) < 0.1f);

    // Double-click divider resets to default 263 px
    ui.on_pointer_down(ui.layout().sidebar_resize_handle.x + 2.0f, sh_y, 1u, 0u, 3.0);
    ui.on_pointer_up(ui.layout().sidebar_resize_handle.x + 2.0f, sh_y, 1u, 0u);
    ui.on_pointer_down(ui.layout().sidebar_resize_handle.x + 2.0f, sh_y, 1u, 0u, 3.15);
    ui.on_pointer_up(ui.layout().sidebar_resize_handle.x + 2.0f, sh_y, 1u, 0u);
    ui.compute_layout_only();
    CHECK(std::fabs(ui.layout().sidebar_rect.w - 263.0f) < 0.1f);

    // Collapse / Expand All toggle button & Option/Alt + Click on category header
    BLImage scratch_v18(rt_amp::ui::kWinWidth * 2, rt_amp::ui::kWinHeight * 2, BL_FORMAT_PRGB32);
    refresh_frame(ui, scratch_v18);
    const auto ca = ui.layout().preset_collapse_all_btn;
    CHECK(ui.layout().sidebar_preset_rows.empty());
    ui.on_pointer_down(ca.x + ca.w * 0.5f, ca.y + ca.h * 0.5f, 1u, 0u, 3.5);
    ui.on_pointer_up(ca.x + ca.w * 0.5f, ca.y + ca.h * 0.5f, 1u, 0u);
    refresh_frame(ui, scratch_v18);
    CHECK(ui.layout().sidebar_preset_rows.size() >= 10u);
    ui.on_pointer_down(ca.x + ca.w * 0.5f, ca.y + ca.h * 0.5f, 1u, 0u, 3.7);
    ui.on_pointer_up(ca.x + ca.w * 0.5f, ca.y + ca.h * 0.5f, 1u, 0u);
    refresh_frame(ui, scratch_v18);
    CHECK(ui.layout().sidebar_preset_rows.empty());
    const auto h0 = ui.layout().sidebar_section_headers[0].rect;
    ui.on_pointer_down(h0.x + 24.0f, h0.y + 10.0f, 1u, rt_amp::ui::kModAlt, 3.9);
    ui.on_pointer_up(h0.x + 24.0f, h0.y + 10.0f, 1u, rt_amp::ui::kModAlt);
    refresh_frame(ui, scratch_v18);
    CHECK(ui.layout().sidebar_preset_rows.size() >= 10u);

    // Modules compact fluid grid (30 px tile height)
    const auto mt = ui.layout().tab_modules_btn;
    ui.on_pointer_down(mt.x + mt.w * 0.5f, mt.y + mt.h * 0.5f, 1u, 0u, 4.1);
    ui.on_pointer_up(mt.x + mt.w * 0.5f, mt.y + mt.h * 0.5f, 1u, 0u);
    refresh_frame(ui, scratch_v18);
    CHECK(!ui.layout().sidebar_mods.empty());
    CHECK(std::fabs(ui.layout().sidebar_mods[0].rect.h - 30.0f) < 0.1f);

    // Switch back to Presets tab and render v18 UX Polish snapshot
    const auto pt = ui.layout().tab_presets_btn;
    ui.on_pointer_down(pt.x + pt.w * 0.5f, pt.y + pt.h * 0.5f, 1u, 0u, 4.2);
    ui.on_pointer_up(pt.x + pt.w * 0.5f, pt.y + pt.h * 0.5f, 1u, 0u);
    bridge.set_dual_enabled(true);
    ui.sync_from_bridge();
    ui.compute_layout_only();
    CHECK(!ui.layout().rail_chain_a_badge_btn.empty() && !ui.layout().rail_chain_b_badge_btn.empty());
    // Verify wider Dual-Chain Amp/Cab mini-blocks
    for (const auto& rt : ui.layout().rail_tiles) {
      if (rt.type == rt_amp::dsp::ModuleType::kAmp && rt.shared_bus == 0u) CHECK(rt.rect.w >= 73.0f);
      if (rt.type == rt_amp::dsp::ModuleType::kCab && rt.shared_bus == 0u) CHECK(rt.rect.w >= 69.0f);
    }
    // 1-click Solo on B badge, then Alt+Click Mute on A badge
    const auto bb = ui.layout().rail_chain_b_badge_btn;
    ui.on_pointer_down(bb.x + bb.w * 0.5f, bb.y + bb.h * 0.5f, 1u, 0u, 4.4);
    ui.on_pointer_up(bb.x + bb.w * 0.5f, bb.y + bb.h * 0.5f, 1u, 0u);
    CHECK(bridge.get_param(rt_amp::kParamMixBSolo) > 0.5);
    const auto ab = ui.layout().rail_chain_a_badge_btn;
    ui.on_pointer_down(ab.x + ab.w * 0.5f, ab.y + ab.h * 0.5f, 1u, rt_amp::ui::kModAlt, 4.5);
    ui.on_pointer_up(ab.x + ab.w * 0.5f, ab.y + ab.h * 0.5f, 1u, rt_amp::ui::kModAlt);
    CHECK(bridge.get_param(rt_amp::kParamMixAMute) > 0.5);
    // Clear solo/mute before UX screenshot so rail shows clean bright cards
    ui.on_pointer_down(bb.x + bb.w * 0.5f, bb.y + bb.h * 0.5f, 1u, 0u, 4.6);
    ui.on_pointer_up(bb.x + bb.w * 0.5f, bb.y + bb.h * 0.5f, 1u, 0u);
    ui.on_pointer_down(ab.x + ab.w * 0.5f, ab.y + ab.h * 0.5f, 1u, rt_amp::ui::kModAlt, 4.7);
    ui.on_pointer_up(ab.x + ab.w * 0.5f, ab.y + ab.h * 0.5f, 1u, rt_amp::ui::kModAlt);
    CHECK(bridge.get_param(rt_amp::kParamMixBSolo) < 0.5 &&
          bridge.get_param(rt_amp::kParamMixAMute) < 0.5);
    ui.compute_layout_only();
    if (!render_png(ui, v18_dir / "v18_ux_polish_sidebar_2x.png")) return false;

    // --- Wave 3: Minimalist DAW-Style Looper Drawer ---
    CHECK(!ui.layout().util_looper_btn.empty());
    CHECK(ui.layout().util_looper_btn.x > ui.layout().util_midi_btn.x);
    if (!ui.layout().util_settings_btn.empty()) {
      CHECK(ui.layout().util_looper_btn.x + ui.layout().util_looper_btn.w <=
            ui.layout().util_settings_btn.x);
    }

    bridge.set_dual_enabled(false);
    // Populate 4 realistic recorded layers + Time Selection + Playhead
    bridge.snap_.looper.loop_enabled = true;
    bridge.snap_.looper.count_in_bars = 1;
    bridge.snap_.looper.auto_layer = true;
    bridge.snap_.looper.state = rt_amp::dsp::LooperState::Playing;
    bridge.snap_.looper.timeline_samples = 384000u;  // 4 bars @ 120 BPM, 48 kHz
    bridge.snap_.looper.playhead_samples = 228000u;
    bridge.snap_.looper.has_time_selection = true;
    bridge.snap_.looper.sel_start_samples = 96000u;   // Bar 2
    bridge.snap_.looper.sel_end_samples = 288000u;    // Bar 4
    bridge.snap_.looper.can_undo = true;
    bridge.snap_.looper.layer_count = 4;
    bridge.snap_.looper.active_layer = 3;
    for (int li = 0; li < 4; ++li) {
      auto& lay = bridge.snap_.looper.layers[static_cast<size_t>(li)];
      lay.exists = true;
      lay.has_audio = true;
      lay.length_samples = 384000u;
      lay.volume = (li == 2) ? 0.85f : 1.0f;
      lay.muted = (li == 2);
      for (size_t bi = 0; bi < rt_amp::dsp::LooperSnapshot::kWaveformBins; ++bi) {
        const float ph = static_cast<float>(bi) * 0.14f + static_cast<float>(li) * 1.1f;
        const float env = 0.25f + 0.65f * std::abs(std::sin(ph)) * (0.65f + 0.35f * std::cos(ph * 0.37f));
        lay.peaks[bi] = std::clamp(env, 0.05f, 0.96f);
      }
    }

    const auto lpb = ui.layout().util_looper_btn;
    ui.on_pointer_down(lpb.x + lpb.w * 0.5f, lpb.y + lpb.h * 0.5f, 1u, 0u, 5.0);
    ui.on_pointer_up(lpb.x + lpb.w * 0.5f, lpb.y + lpb.h * 0.5f, 1u, 0u);
    ui.compute_layout_only();
    CHECK(bsnap().looper_open);
    CHECK(std::fabs(ui.layout().looper_drawer_rect.x - ui.layout().sidebar_rect.w) < 0.1f);
    CHECK(std::fabs(ui.layout().looper_drawer_rect.h - rt_amp::ui::kLooperCompactH) < 0.1f);
    CHECK(ui.layout().editor_canvas.y + ui.layout().editor_canvas.h <=
          ui.layout().looper_drawer_rect.y + 0.1f);
    if (!render_png(ui, v18_dir / "v18_looper_compact_2x.png")) return false;

    // Expand to 320 px via looper_expand_btn -> shows all 4 lanes + Add Layer
    const auto exb = ui.layout().looper_expand_btn;
    ui.on_pointer_down(exb.x + exb.w * 0.5f, exb.y + exb.h * 0.5f, 1u, 0u, 5.2);
    ui.on_pointer_up(exb.x + exb.w * 0.5f, exb.y + exb.h * 0.5f, 1u, 0u);
    ui.compute_layout_only();
    CHECK(std::fabs(ui.layout().looper_drawer_rect.h - rt_amp::ui::kLooperExpandedH) < 0.1f);
    CHECK(ui.layout().looper_lanes.size() == 4u);
    CHECK(!ui.layout().looper_add_layer_btn.empty());
    if (!render_png(ui, v18_dir / "v18_looper_expanded_2x.png")) return false;

    // Open & test Export popover
    const auto epb = ui.layout().looper_export_btn;
    ui.on_pointer_down(epb.x + epb.w * 0.5f, epb.y + epb.h * 0.5f, 1u, 0u, 5.4);
    ui.on_pointer_up(epb.x + epb.w * 0.5f, epb.y + epb.h * 0.5f, 1u, 0u);
    ui.compute_layout_only();
    CHECK(ui.active_overlay() == rt_amp::ui::OverlayKind::kLooperExportPopover);
    CHECK(!ui.layout().looper_export_mix_btn.empty() && !ui.layout().looper_export_stems_btn.empty());
    CHECK(ui.on_key_down(27u, 0u));  // Esc closes export popover
    CHECK(ui.active_overlay() == rt_amp::ui::OverlayKind::kNone);

    // --- Wave 4: Unified Keyboard Shortcut Precedence ---
    // Looper R, Space, L, context Cmd+Z
    CHECK(ui.on_key_down('r', 0u));
    CHECK(bsnap().looper.state == rt_amp::dsp::LooperState::Recording);
    CHECK(ui.on_key_down('r', 0u));
    CHECK(bsnap().looper.state == rt_amp::dsp::LooperState::Playing);
    CHECK(ui.on_key_down(' ', 0u));
    CHECK(bsnap().looper.state == rt_amp::dsp::LooperState::Idle);
    CHECK(ui.on_key_down(' ', 0u));
    CHECK(bsnap().looper.state == rt_amp::dsp::LooperState::Playing);
    const bool prev_loop = bsnap().looper.loop_enabled;
    CHECK(ui.on_key_down('l', 0u));
    CHECK(bsnap().looper.loop_enabled == !prev_loop);
    CHECK(ui.on_key_down('z', rt_amp::ui::kModCmd));  // Context-aware Looper undo
    CHECK(!bsnap().looper.can_undo);

    // Esc while Looper active: clears time selection first (if set), then stops playback/rec
    if (bsnap().looper.has_time_selection) {
      CHECK(ui.on_key_down(27u, 0u));
      CHECK(!bsnap().looper.has_time_selection);
    }
    CHECK(ui.on_key_down(27u, 0u));
    CHECK(bsnap().looper.state == rt_amp::dsp::LooperState::Idle);
    bridge.set_looper_open(false);
    ui.sync_from_bridge();

    // T toggles Tuner popover open and closed
    CHECK(ui.on_key_down('t', 0u));
    CHECK(ui.active_overlay() == rt_amp::ui::OverlayKind::kTunerPopover);
    CHECK(ui.on_key_down('t', 0u));
    CHECK(ui.active_overlay() == rt_amp::ui::OverlayKind::kNone);

    // 1..8 select Scenes
    CHECK(ui.on_key_down('3', 0u));
    CHECK(bsnap().active_scene == 2);
    CHECK(ui.on_key_down('1', 0u));
    CHECK(bsnap().active_scene == 0);

    // Cmd+B collapses sidebar -> Cmd+F opens Floating Preset Popover with search focus -> Up/Down -> 2-step Esc
    CHECK(ui.on_key_down('b', rt_amp::ui::kModCmd));
    CHECK(!ui.sidebar_open_for_test());
    ui.set_sidebar_open_for_test(false);
    CHECK(ui.layout().sidebar_rect.empty());
    CHECK(ui.on_key_down('f', rt_amp::ui::kModCmd));
    CHECK(ui.active_overlay() == rt_amp::ui::OverlayKind::kPresetPopover);
    CHECK(ui.is_text_input_active());
    const std::string pre_before = bsnap().active_preset_id;
    if (bsnap().preset_dirty) {
      // Q1=2: Arrow switch on dirty preset triggers confirmation modal rather than losing edits.
      CHECK(ui.on_key_down(0xE038u, 0u));
      CHECK(ui.active_overlay() == rt_amp::ui::OverlayKind::kDirtyPresetSwitchModal);
      CHECK(bsnap().active_preset_id == pre_before);
      CHECK(ui.on_key_down(27u, 0u));  // Cancel dirty switch
      CHECK(ui.on_key_down('f', rt_amp::ui::kModCmd));  // Reopen popover for search/Esc test
      CHECK(ui.active_overlay() == rt_amp::ui::OverlayKind::kPresetPopover);
    } else {
      CHECK(ui.on_key_down(0xE038u, 0u));
      CHECK(bsnap().active_preset_id != pre_before);
    }
    CHECK(ui.on_text_input("crunch"));
    CHECK(ui.on_key_down(27u, 0u));  // Step 1: clear query, keep popover open
    CHECK(ui.active_overlay() == rt_amp::ui::OverlayKind::kPresetPopover);
    CHECK(ui.on_key_down(27u, 0u));  // Step 2: close popover
    CHECK(ui.active_overlay() == rt_amp::ui::OverlayKind::kNone);
    CHECK(ui.on_key_down('b', rt_amp::ui::kModCmd));  // Reopen sidebar
    CHECK(ui.sidebar_open_for_test());
    ui.set_sidebar_open_for_test(true);

    // Backspace deletes single non-core selected FX + Cmd+Z restores; refuses core Amp/Cab
    const auto ch_cur = bsnap().chain;
    int32_t fx_uid = -1;
    int32_t amp_uid = -1;
    for (uint8_t i = 0; i < ch_cur.count; ++i) {
      if (ch_cur.slots[i].type == rt_amp::dsp::ModuleType::kAmp) amp_uid = ch_cur.slots[i].uid;
      else if (!rt_amp::dsp::is_core_module(ch_cur.slots[i].type) && fx_uid < 0) {
        fx_uid = ch_cur.slots[i].uid;
      }
    }
    if (fx_uid > 0) {
      ui.compute_layout_only();
      for (const auto& rt : ui.layout().rail_tiles) {
        if (rt.uid == fx_uid) {
          ui.on_pointer_down(rt.rect.x + rt.rect.w * 0.5f, rt.rect.y + rt.rect.h * 0.5f, 1u, 0u, 6.0);
          ui.on_pointer_up(rt.rect.x + rt.rect.w * 0.5f, rt.rect.y + rt.rect.h * 0.5f, 1u, 0u);
          break;
        }
      }
      // R3: Backspace/Delete deletes selected non-core FX module (Undo restores it)
      CHECK(ui.on_key_down(8u, 0u));
      CHECK(bsnap().chain.find_index_by_uid(fx_uid) < 0);
      CHECK(ui.on_key_down('z', rt_amp::ui::kModCmd));
      CHECK(bsnap().chain.find_index_by_uid(fx_uid) >= 0);
    }
    if (amp_uid > 0) {
      ui.compute_layout_only();
      for (const auto& rt : ui.layout().rail_tiles) {
        if (rt.uid == amp_uid) {
          ui.on_pointer_down(rt.rect.x + rt.rect.w * 0.5f, rt.rect.y + rt.rect.h * 0.5f, 1u, 0u, 6.2);
          ui.on_pointer_up(rt.rect.x + rt.rect.w * 0.5f, rt.rect.y + rt.rect.h * 0.5f, 1u, 0u);
          break;
        }
      }
      CHECK(!ui.on_key_down(8u, 0u));
      CHECK(bsnap().chain.find_index_by_uid(amp_uid) >= 0);
    }

    fs::remove_all(temp_root, ec_t);
    return true;
  };
  if (!verify_v18_polish_and_looper_snapshots()) return 1;
  if (!verify_full_rig_undo_redo(out_dir)) return 1;

  auto verify_v10_release_ui_snapshots = [&]() -> bool {
    const fs::path v10_dir =
        fs::path("/Volumes/OTIS/Claude Outputs/Reapertips/RT Amp/ui_snapshots_v10");
    std::error_code ec_t;
    fs::create_directories(v10_dir, ec_t);
    const fs::path temp_root = out_dir / "_v10_release_tmp";
    fs::remove_all(temp_root, ec_t);
    fs::create_directories(temp_root, ec_t);

    MockUiBridge bridge(temp_root);
    auto& s = bridge.snap_mut();
    s.plugin_version = "1.0.0";
    s.plugin_format = "Standalone";
    s.platform_arch = "macOS arm64";
    s.dsp_cpu_pct = 9.4f;
    s.update_available = true;
    s.update_latest_version = "1.1.0";
    s.update_info_url = "https://namstage.com/download";
    s.update_release_notes = {
        "Faster NAM WaveNet DSP with lower idle CPU.",
        "Updated TONE3000 search and license attribution.",
        "Unified Reapertips/NamStage preset and asset library.",
    };
    s.t3k_logged_in = true;
    s.t3k_username = "alejandrohf95";
    s.t3k_items = {
        {"t_fender", "Fender Deluxe Reverb 65", "alejandrohf95", "amp-cab", "nam", "", "", "",
         true, true, false, false, 2, 1240, 210, "", "", {},
         {{"m_clean", "Clean", "https://t.com/1.nam", "nam", "2", "standard", 0},
          {"m_edge", "Edge", "https://t.com/2.nam", "nam", "2", "standard", 0}},
         "CC-BY-4.0"},
        {"t_jcm800", "Marshall JCM800 2203", "jacksound", "amp", "nam", "", "", "", false, true,
         false, false, 1, 980, 140, "", "", {}, {}, "CC0"},
        {"t_be100", "Friedman BE-100 Drive", "toneguru", "amp", "nam", "", "", "", false, true,
         false, false, 1, 860, 110, "", "", {}, {}, "CC-BY-SA-4.0"},
    };
    // Populate 14 CPU breakdown entries to exercise the 12-row cap + "+2 more" overflow line
    s.cpu_breakdown.clear();
    const rt_amp::dsp::ModuleType cpu_mods[14] = {
        rt_amp::dsp::ModuleType::kAmp,      rt_amp::dsp::ModuleType::kCab,
        rt_amp::dsp::ModuleType::kReverb,   rt_amp::dsp::ModuleType::kDelay,
        rt_amp::dsp::ModuleType::kDrive,    rt_amp::dsp::ModuleType::kFuzz,
        rt_amp::dsp::ModuleType::kChorus,   rt_amp::dsp::ModuleType::kFlanger,
        rt_amp::dsp::ModuleType::kPhaser,   rt_amp::dsp::ModuleType::kEq,
        rt_amp::dsp::ModuleType::kComp,     rt_amp::dsp::ModuleType::kTape,
        rt_amp::dsp::ModuleType::kWidener,  rt_amp::dsp::ModuleType::kTremolo,
    };
    for (int i = 0; i < 14; ++i) {
      rt_amp::ui::UiSnapshot::CpuModuleStat st{};
      st.uid = 100 + i;
      st.chain_idx = 0;
      st.module_type = static_cast<uint8_t>(cpu_mods[i]);
      st.enabled = (i < 12);
      st.cpu_pct = (i < 12) ? (3.8f - static_cast<float>(i) * 0.25f) : 0.0f;
      s.cpu_breakdown.push_back(st);
    }

    rt_amp::ui::UiRenderer ui(&bridge);
    ui.sync_from_bridge();
    // Auto-opens Update Available popup once on startup when a new version hasn't been dismissed
    CHECK(ui.active_overlay() == rt_amp::ui::OverlayKind::kUpdateAvailableModal);
    ui.on_key_down(0x1Bu, 0u);  // Esc dismisses and persists dismissed_update_version
    CHECK(ui.active_overlay() == rt_amp::ui::OverlayKind::kNone);
    ui.sync_from_bridge();
    CHECK(ui.active_overlay() == rt_amp::ui::OverlayKind::kNone);  // Must NOT re-open once dismissed

    ui.set_sidebar_open_for_test(true);
    ui.set_sidebar_tab(rt_amp::ui::SidebarTab::kTone3000);
    ui.set_active_zone(rt_amp::ui::StageZone::kAmp);
    ui.compute_layout_only();

    // 1. TONE3000 Sidebar with @creator · license + Powered by TONE3000 footer
    CHECK(!ui.layout().t3k_powered_by_btn.empty());
    if (!render_png(ui, v10_dir / "v10_t3k_sidebar_attribution_2x.png")) return false;

    // 2. Brand Menu with v1.0.0 + Update Available: v1.1.0 + About & Licenses...
    const auto& br = ui.layout().hdr_brand_btn;
    CHECK(!br.empty());
    ui.on_pointer_down(br.x + br.w * 0.5f, br.y + br.h * 0.5f, 1u, 0u, 1.0);
    ui.on_pointer_up(br.x + br.w * 0.5f, br.y + br.h * 0.5f, 1u, 0u);
    CHECK(ui.active_overlay() == rt_amp::ui::OverlayKind::kUiZoomMenu);
    if (!render_png(ui, v10_dir / "v10_brand_menu_update_2x.png")) return false;
    rt_amp::ui::UiRect upd_item{}, about_item{};
    for (const auto& mi : ui.layout().menu_items) {
      if (mi.action_kind == 30 && mi.item_index == 0) upd_item = mi.rect;
      if (mi.action_kind == 30 && mi.item_index == 7) about_item = mi.rect;
    }
    CHECK(!upd_item.empty() && !about_item.empty());

    // 3. Click "Update Available: v1.1.0" -> opens kUpdateAvailableModal
    ui.on_pointer_down(upd_item.x + upd_item.w * 0.5f, upd_item.y + upd_item.h * 0.5f, 1u, 0u, 1.5);
    ui.on_pointer_up(upd_item.x + upd_item.w * 0.5f, upd_item.y + upd_item.h * 0.5f, 1u, 0u);
    CHECK(ui.active_overlay() == rt_amp::ui::OverlayKind::kUpdateAvailableModal);
    if (!render_png(ui, v10_dir / "v10_update_modal_2x.png")) return false;
    CHECK(!ui.layout().modal_box_rect.empty());
    CHECK(!ui.layout().modal_confirm_btn.empty());

    // 4. Close modal -> reopen Brand Menu -> click "About & Licenses..." -> opens kAboutModal
    ui.on_key_down(27u, 0u);
    ui.compute_layout_only();
    ui.on_pointer_down(br.x + br.w * 0.5f, br.y + br.h * 0.5f, 1u, 0u, 2.0);
    ui.on_pointer_up(br.x + br.w * 0.5f, br.y + br.h * 0.5f, 1u, 0u);
    {
      BLImage tmp_menu(static_cast<int>(ui.layout().width), static_cast<int>(ui.layout().height),
                       BL_FORMAT_PRGB32);
      ui.render(tmp_menu, 1.0f);
    }
    about_item = {};
    for (const auto& mi : ui.layout().menu_items) {
      if (mi.action_kind == 30 && mi.item_index == 7) about_item = mi.rect;
    }
    CHECK(!about_item.empty());
    ui.on_pointer_down(about_item.x + about_item.w * 0.5f, about_item.y + about_item.h * 0.5f, 1u,
                       0u, 2.5);
    ui.on_pointer_up(about_item.x + about_item.w * 0.5f, about_item.y + about_item.h * 0.5f, 1u,
                     0u);
    CHECK(ui.active_overlay() == rt_amp::ui::OverlayKind::kAboutModal);
    if (!render_png(ui, v10_dir / "v10_about_modal_2x.png")) return false;
    CHECK(!ui.layout().modal_box_rect.empty());
    CHECK(!ui.layout().modal_confirm_btn.empty());

    // 5. Close About -> click CPU pill -> verify kCpuBreakdownPopover with 12 rows + "+2 more"
    ui.on_key_down(27u, 0u);
    ui.compute_layout_only();
    const auto& cpu_btn = ui.layout().util_cpu_btn;
    CHECK(!cpu_btn.empty());
    ui.on_pointer_down(cpu_btn.x + cpu_btn.w * 0.5f, cpu_btn.y + cpu_btn.h * 0.5f, 1u, 0u, 3.0);
    ui.on_pointer_up(cpu_btn.x + cpu_btn.w * 0.5f, cpu_btn.y + cpu_btn.h * 0.5f, 1u, 0u);
    CHECK(ui.active_overlay() == rt_amp::ui::OverlayKind::kCpuBreakdownPopover);
    if (!render_png(ui, v10_dir / "v10_cpu_popover_2x.png")) return false;
    CHECK(!ui.layout().cpu_popover_rect.empty());
    CHECK(ui.layout().cpu_popover_rows.size() == 12u);

    // 6. Spotlight TONE3000 scope with "Powered by TONE3000" footer
    ui.on_key_down(27u, 0u);
    ui.set_sidebar_open_for_test(false);
    const int amp_i = s.chain.find_first_index(rt_amp::dsp::ModuleType::kAmp);
    CHECK(amp_i >= 0);
    ui.open_spotlight(rt_amp::ui::SpotlightTarget::kAmpModel,
                      s.chain.slots[static_cast<size_t>(amp_i)].uid);
    ui.finish_spotlight_anim_for_test();
    ui.compute_layout_only();
    for (const auto& sc_tab : ui.layout().spotlight_scopes) {
      if (sc_tab.folder == "Tone3000") {
        ui.on_pointer_down(sc_tab.rect.x + sc_tab.rect.w * 0.5f,
                           sc_tab.rect.y + sc_tab.rect.h * 0.5f, 1u, 0u, 4.0);
        ui.on_pointer_up(sc_tab.rect.x + sc_tab.rect.w * 0.5f,
                         sc_tab.rect.y + sc_tab.rect.h * 0.5f, 1u, 0u);
        break;
      }
    }
    ui.compute_layout_only();
    CHECK(!ui.layout().spotlight_t3k_powered_by_btn.empty());
    if (!render_png(ui, v10_dir / "v10_spotlight_t3k_attribution_2x.png")) return false;

    fs::remove_all(temp_root, ec_t);
    std::printf("[PASS] v1.0.0 Release UI Snapshots (Brand menu, Update modal, About modal, CPU popover, TONE3000 attribution)\n");
    return true;
  };
  if (!verify_v10_release_ui_snapshots()) return 1;

  auto verify_t3k_density_and_wide_sidebar = [&]() -> bool {
    const fs::path temp_root = out_dir / "_t3k_density_tmp";
    std::error_code ec_t;
    fs::remove_all(temp_root, ec_t);
    fs::create_directories(temp_root, ec_t);
    MockUiBridge bridge(temp_root);
    rt_amp::ui::UiRenderer ui(&bridge);
    bridge.load_master(0);
    bridge.snap_.t3k_logged_in = true;
    bridge.snap_.t3k_items.clear();
    for (int i = 0; i < 30; ++i) {
      rt_amp::assets::Tone3000ToneItem it{};
      it.id = "t3k-test-" + std::to_string(i + 1);
      it.title = "Boutique Tube Amp #" + std::to_string(i + 1);
      it.creator = "amalgamaudio";
      it.gear = "amp-cab";
      it.format = "nam";
      it.downloads_count = 1500 + i * 97;
      it.models_count = 3;
      bridge.snap_.t3k_items.push_back(std::move(it));
    }
    bridge.snap_.t3k_items_revision = 99u;
    ui.sync_from_bridge();

    // 1. Wide sidebar stretch (420px on 1520x820): inner list & tabs must match 420px (zero empty gap)
    ui.set_viewport_size(1520.0f, 820.0f);
    ui.set_sidebar_open_for_test(true);
    ui.set_sidebar_width_for_test(420.0f);
    ui.set_sidebar_tab(rt_amp::ui::SidebarTab::kTone3000);
    ui.compute_layout_only();
    CHECK(std::abs(ui.layout().sidebar_rect.w - 420.0f) < 1.5f);
    CHECK(std::abs((ui.layout().t3k_rail_rect.w + ui.layout().t3k_list_rect.w) - 420.0f) < 1.5f);

    // 2. Sidebar [- | +] density stepper: 2 -> 1 -> 0 fits >= 20 items simultaneously on 1280x880!
    ui.set_viewport_size(1280.0f, 880.0f);
    ui.set_sidebar_width_for_test(280.0f);
    ui.set_t3k_grid_view_for_test(false);
    ui.set_t3k_list_density_for_test(2);
    ui.compute_layout_only();
    CHECK(!ui.layout().t3k_density_dec_btn.empty());
    CHECK(!ui.layout().t3k_density_inc_btn.empty());
    const auto click_rect = [&](const rt_amp::ui::UiRect& r) {
      ui.on_pointer_down(r.x + r.w * 0.5f, r.y + r.h * 0.5f, 1u, 0u, 1.0);
      ui.on_pointer_up(r.x + r.w * 0.5f, r.y + r.h * 0.5f, 1u, 0u);
    };
    click_rect(ui.layout().t3k_density_dec_btn);
    CHECK(ui.t3k_list_density_for_test() == 1);
    click_rect(ui.layout().t3k_density_dec_btn);
    CHECK(ui.t3k_list_density_for_test() == 0);
    int visible_rows = 0;
    const auto lr = ui.layout().t3k_list_rect;
    for (const auto& c : ui.layout().t3k_cards) {
      if (c.rect.y >= lr.y - 1.0f && (c.rect.y + c.rect.h) <= (lr.y + lr.h + 1.0f)) {
        ++visible_rows;
      }
    }
    CHECK(visible_rows >= 20);

    // 3. Sidebar Grid mode supports 1..4 columns when wide
    ui.set_viewport_size(1520.0f, 840.0f);
    ui.set_sidebar_width_for_test(470.0f);
    ui.set_t3k_grid_view_for_test(true);
    ui.set_t3k_sb_grid_cols_for_test(2);
    ui.compute_layout_only();
    click_rect(ui.layout().t3k_density_dec_btn);
    CHECK(ui.t3k_sb_grid_cols_for_test() == 3);
    click_rect(ui.layout().t3k_density_dec_btn);
    CHECK(ui.t3k_sb_grid_cols_for_test() == 4);
    click_rect(ui.layout().t3k_density_inc_btn);
    CHECK(ui.t3k_sb_grid_cols_for_test() == 3);

    // 4. Expanded mode: Grid supports up to 8 cols on wide viewport AND List exposes density slider
    ui.set_viewport_size(1600.0f, 880.0f);
    ui.set_t3k_expanded_for_test(true);
    ui.set_t3k_grid_view_for_test(true);
    ui.set_t3k_exp_grid_cols_for_test(8);
    ui.compute_layout_only();
    CHECK(!ui.layout().t3k_grid_size_slider.empty());
    CHECK(ui.layout().t3k_cards.size() >= 8u);
    CHECK(std::abs(ui.layout().t3k_cards[0].rect.y - ui.layout().t3k_cards[7].rect.y) < 1.0f);

    ui.set_t3k_grid_view_for_test(false);
    ui.set_t3k_list_density_for_test(3);
    ui.compute_layout_only();
    CHECK(!ui.layout().t3k_grid_size_slider.empty());
    const auto sl = ui.layout().t3k_grid_size_slider;
    ui.on_pointer_down(sl.x + 21.0f, sl.y + sl.h * 0.5f, 1u, 0u, 2.0);
    ui.on_pointer_up(sl.x + 21.0f, sl.y + sl.h * 0.5f, 1u, 0u);
    CHECK(ui.t3k_list_density_for_test() == 0);

    // 5. Perf benchmark: 100-item Tone3000 layout + 2x render latency
    {
      ui.set_t3k_expanded_for_test(false);
      ui.set_sidebar_width_for_test(356.0f);
      ui.set_t3k_grid_view_for_test(false);
      ui.set_t3k_list_density_for_test(2);
      auto t0 = std::chrono::steady_clock::now();
      for (int it = 0; it < 20; ++it) ui.compute_layout_only();
      auto t1 = std::chrono::steady_clock::now();
      BLImage bench_img;
      auto t2 = std::chrono::steady_clock::now();
      for (int it = 0; it < 5; ++it) ui.render(bench_img, 2.0f);
      auto t3 = std::chrono::steady_clock::now();
      const double layout_ms =
          std::chrono::duration<double, std::milli>(t1 - t0).count() / 20.0;
      const double render_ms =
          std::chrono::duration<double, std::milli>(t3 - t2).count() / 5.0;
      std::printf("[PERF] 100-item T3K build_layout=%.2f ms, 2x full render=%.2f ms\n",
                  layout_ms, render_ms);
    }

    fs::remove_all(temp_root, ec_t);
    std::printf("[PASS] Wide sidebar stretch + Tone3000 List Density (20+ visible) & Expanded/Sidebar Grid levels\n");
    return true;
  };
  if (!verify_t3k_density_and_wide_sidebar()) return 1;

  std::printf("ALL V1.1 TACTILE 4-ZONE PEDALBOARD UI SNAPSHOTS + INVARIANT TESTS PASSED!\n");
  return 0;
}

static bool verify_full_rig_undo_redo(const fs::path& out_dir) {
  const fs::path temp_root = out_dir / "_undo_tmp";
  std::error_code ec_t;
  fs::remove_all(temp_root, ec_t);
  fs::create_directories(temp_root, ec_t);

  MockUiBridge bridge(temp_root);
  rt_amp::ui::UiRenderer ui(&bridge);
  ui.sync_from_bridge();
  ui.compute_layout_only();

  auto bsnap = [&]() -> rt_amp::ui::UiSnapshot {
    rt_amp::ui::UiSnapshot s{};
    bridge.read_snapshot(s);
    return s;
  };

  // Center Pre FX on the continuous stage so Drive / Comp cards are centered in view
  ui.set_active_zone(rt_amp::ui::StageZone::kPreFx);
  ui.compute_layout_only();

  // Find a visible pedal knob (slot_uid > 0)
  const rt_amp::ui::UiKnobHit* pedal_kh = nullptr;
  for (const auto& kh : ui.layout().knobs) {
    if ((kh.group_id == 0 || kh.group_id == 3) && kh.spec.slot_uid > 0 && !kh.spec.is_dimmed) {
      pedal_kh = &kh;
      break;
    }
  }
  CHECK(pedal_kh != nullptr);
  const int32_t k_uid = pedal_kh->spec.slot_uid;
  const size_t k_param = pedal_kh->spec.slot_param_idx;
  const double k_default = pedal_kh->spec.slot_default;
  const float kx = pedal_kh->cell_rect.x + pedal_kh->cell_rect.w * 0.5f;
  const float ky = pedal_kh->cell_rect.y + pedal_kh->cell_rect.h * 0.5f;

  auto read_slot_param = [&](int32_t uid, size_t pidx) -> double {
    const auto s = bsnap();
    const int idx = s.chain.find_index_by_uid(uid);
    return (idx >= 0) ? s.chain.slots[static_cast<size_t>(idx)].params[pidx] : -9999.0;
  };

  // 1. Click without dragging must NOT pollute undo stack
  const size_t depth0 = ui.undo_depth();
  const double val0 = read_slot_param(k_uid, k_param);
  ui.on_pointer_down(kx, ky, 1u, 0u, 10.0);
  ui.on_pointer_up(kx, ky, 1u, 0u);
  CHECK(ui.undo_depth() == depth0);

  // 2. Dragging a pedal knob records 1 undo step; Cmd+Z restores; Cmd+Shift+Z redoes
  ui.on_pointer_down(kx, ky, 1u, 0u, 11.0);
  ui.on_pointer_move(kx, ky - 40.0f, 0u);
  ui.on_pointer_move(kx, ky - 75.0f, 0u);
  ui.on_pointer_up(kx, ky - 75.0f, 1u, 0u);
  const double val_dragged = read_slot_param(k_uid, k_param);
  CHECK(std::abs(val_dragged - val0) > 1.0e-3);
  CHECK(ui.undo_depth() == depth0 + 1u);

  CHECK(ui.on_key_down('z', rt_amp::ui::kModCmd));
  CHECK(std::abs(read_slot_param(k_uid, k_param) - val0) < 1.0e-4);
  CHECK(ui.redo_depth() >= 1u);

  CHECK(ui.on_key_down('z', rt_amp::ui::kModCmd | rt_amp::ui::kModShift));
  CHECK(std::abs(read_slot_param(k_uid, k_param) - val_dragged) < 1.0e-4);

  // 3a. By default (mouse_wheel_knobs == false), scrolling over a knob scrolls the stage without changing the knob
  {
    CHECK(!ui.mouse_wheel_knobs());
    const double val_before_off = read_slot_param(k_uid, k_param);
    ui.set_board_scroll(0.0f);
    CHECK(ui.on_scroll(kx, ky, 0.0f, -2.0f, 0u));
    CHECK(std::abs(read_slot_param(k_uid, k_param) - val_before_off) < 1.0e-6);
    CHECK(ui.board_scroll_target() > 20.0f);
    ui.set_board_scroll(0.0f);
  }

  // 3b. When Mouse Wheel Controls Knobs is enabled, 3 rapid ticks adjust knob and coalesce into 1 undo step
  ui.set_mouse_wheel_knobs_for_test(true);
  const size_t depth_pre_scroll = ui.undo_depth();
  const double val_pre_scroll = read_slot_param(k_uid, k_param);
  ui.on_scroll(kx, ky, 0.0f, 1.0f, 0u);
  ui.on_scroll(kx, ky, 0.0f, 1.0f, 0u);
  ui.on_scroll(kx, ky, 0.0f, 1.0f, 0u);
  const double val_scrolled = read_slot_param(k_uid, k_param);
  CHECK(std::abs(val_scrolled - val_pre_scroll) > 1.0e-3);
  CHECK(ui.undo_depth() == depth_pre_scroll + 1u);
  CHECK(ui.on_key_down('z', rt_amp::ui::kModCmd));
  CHECK(std::abs(read_slot_param(k_uid, k_param) - val_pre_scroll) < 1.0e-4);
  ui.set_mouse_wheel_knobs_for_test(false);

  // 4. Double-click reset records undo and Cmd+Z restores
  const size_t depth_pre_dbl = ui.undo_depth();
  ui.on_pointer_down(kx, ky, 1u, 0u, 20.0);
  ui.on_pointer_up(kx, ky, 1u, 0u);
  ui.on_pointer_down(kx, ky, 1u, 0u, 20.1);
  ui.on_pointer_up(kx, ky, 1u, 0u);
  if (std::abs(val_pre_scroll - k_default) > 1.0e-4) {
    CHECK(ui.undo_depth() == depth_pre_dbl + 1u);
    CHECK(std::abs(read_slot_param(k_uid, k_param) - k_default) < 1.0e-4);
    CHECK(ui.on_key_down('z', rt_amp::ui::kModCmd));
    CHECK(std::abs(read_slot_param(k_uid, k_param) - val_pre_scroll) < 1.0e-4);
  }

  // 5. Bottom-bar toggle (Gate power) + bottom-bar knob (Output Gain) undo/redo
  ui.compute_layout_only();
  const int gate_idx = rt_amp::find_param_index(rt_amp::kParamGateEnable);
  const int out_idx = rt_amp::find_param_index(rt_amp::kParamOutGainDb);
  CHECK(gate_idx >= 0 && out_idx >= 0);
  const double gate0 = bsnap().params[static_cast<size_t>(gate_idx)];
  const auto gbtn = ui.layout().gate_pwr_btn;
  ui.on_pointer_down(gbtn.x + gbtn.w * 0.5f, gbtn.y + gbtn.h * 0.5f, 1u, 0u, 25.0);
  ui.on_pointer_up(gbtn.x + gbtn.w * 0.5f, gbtn.y + gbtn.h * 0.5f, 1u, 0u);
  const double gate1 = bsnap().params[static_cast<size_t>(gate_idx)];
  CHECK(std::abs(gate1 - gate0) > 0.5);
  CHECK(ui.on_key_down('z', rt_amp::ui::kModCmd));
  CHECK(std::abs(bsnap().params[static_cast<size_t>(gate_idx)] - gate0) < 1.0e-4);
  CHECK(ui.on_key_down('z', rt_amp::ui::kModCmd | rt_amp::ui::kModShift));
  CHECK(std::abs(bsnap().params[static_cast<size_t>(gate_idx)] - gate1) < 1.0e-4);

  // Output gain knob drag
  ui.compute_layout_only();
  const rt_amp::ui::UiKnobHit* out_kh = nullptr;
  for (const auto& kh : ui.layout().knobs) {
    if (kh.group_id == 1 && kh.spec.param_id == rt_amp::kParamOutGainDb) {
      out_kh = &kh;
      break;
    }
  }
  CHECK(out_kh != nullptr);
  const double out0 = bsnap().params[static_cast<size_t>(out_idx)];
  const float ox = out_kh->cell_rect.x + out_kh->cell_rect.w * 0.5f;
  const float oy = out_kh->cell_rect.y + out_kh->cell_rect.h * 0.5f;
  ui.on_pointer_down(ox, oy, 1u, 0u, 26.0);
  ui.on_pointer_move(ox, oy - 50.0f, 0u);
  ui.on_pointer_up(ox, oy - 50.0f, 1u, 0u);
  const double out1 = bsnap().params[static_cast<size_t>(out_idx)];
  CHECK(std::abs(out1 - out0) > 0.5);
  CHECK(ui.on_key_down('z', rt_amp::ui::kModCmd));
  CHECK(std::abs(bsnap().params[static_cast<size_t>(out_idx)] - out0) < 1.0e-4);

  fs::remove_all(temp_root, ec_t);
  std::printf("[PASS] Full Rig Undo/Redo (knobs, no-op click, scroll coalesce, dbl-click, bottom bar)\n");
  return true;
}
