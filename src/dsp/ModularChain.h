#pragma once

#include "dsp/AutoSwell.h"
#include "dsp/AutoWah.h"
#include "dsp/BassDriver.h"
#include "dsp/Chorus.h"
#include "dsp/DualCab.h"
#include "dsp/Flanger.h"
#include "dsp/Fuzz.h"
#include "dsp/Gate.h"
#include "dsp/GraphicEq.h"
#include "dsp/GuitarComp.h"
#include "dsp/GuitarSynth.h"
#include "dsp/ModularTypes.h"
#include "dsp/MultibandDrive.h"
#include "dsp/NamAmp.h"
#include "dsp/NamPedal.h"
#include "dsp/Octaver.h"
#include "dsp/Phaser.h"
#include "dsp/Rotary.h"
#include "dsp/SpaceVerb.h"
#include "dsp/StereoDelay.h"
#include "dsp/StereoWidener.h"
#include "dsp/TapeLofi.h"
#include "dsp/TightDrive.h"
#include "dsp/Transpose.h"
#include "dsp/Tremolo.h"
#include "dsp/Tuner.h"
#include "dsp/Utility.h"
#include "extfx/ExternalPluginSlot.h"
#include "plugin/rt_amp_ids.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>

namespace rt_amp::dsp {

// Zero-allocation audio-thread modular signal chain engine with lock-free plan
// swaps, 5 ms structural crossfading, lazy pool of up to 16 instances per FX
// type, an indivisible [Amp | Cab] Core unit, and auto-tracking 4-Cable Gate.
class ModularChain {
 public:
  static constexpr uint32_t kChunkSize = 256;

  ModularChain() {
    const auto canonical = make_canonical_chain(true);
    for (auto& p : plans_) {
      p = canonical;
    }
    comp_[0] = std::make_unique<GuitarComp>();
    swell_[0] = std::make_unique<AutoSwell>();
    drive_[0] = std::make_unique<TightDrive>();
    fuzz_[0] = std::make_unique<Fuzz>();
    phaser_[0] = std::make_unique<Phaser>();
    chorus_[0] = std::make_unique<Chorus>();
    flanger_[0] = std::make_unique<Flanger>();
    tremolo_[0] = std::make_unique<Tremolo>();
    octaver_[0] = std::make_unique<Octaver>();
    wah_[0] = std::make_unique<AutoWah>();
    eq_[0] = std::make_unique<GraphicEq>();
    utility_[0] = std::make_unique<Utility>();
    nam_pedal_[0] = std::make_unique<NamPedal>();
    delay_[0] = std::make_unique<StereoDelay>();
    reverb_[0] = std::make_unique<SpaceVerb>();
    prepared_.fill(0);
  }

  void prepare(double sample_rate, uint32_t max_block) {
    sample_rate_ = std::max(8000.0, sample_rate);
    max_block_ = max_block;
    xfade_total_smp_ = static_cast<uint32_t>(std::max(16.0, std::round(0.005 * sample_rate_)));

    amp_.prepare(sample_rate_, max_block_);
    cab_.prepare(sample_rate_, max_block_);

    // Re-prepare slot 0 and every already-allocated secondary FX slot off-audio-thread.
    for (size_t i = 0; i < kMaxFxSlots; ++i) {
      if (comp_[i]) comp_[i]->prepare(sample_rate_);
      if (swell_[i]) swell_[i]->prepare(sample_rate_);
      if (drive_[i]) drive_[i]->prepare(sample_rate_);
      if (fuzz_[i]) fuzz_[i]->prepare(sample_rate_);
      if (phaser_[i]) {
        phaser_[i]->prepare(sample_rate_);
        phaser_[i]->set_host_bpm(host_bpm_);
      }
      if (chorus_[i]) {
        chorus_[i]->prepare(sample_rate_);
        chorus_[i]->set_host_bpm(host_bpm_);
      }
      if (flanger_[i]) {
        flanger_[i]->prepare(sample_rate_);
        flanger_[i]->set_host_bpm(host_bpm_);
      }
      if (tremolo_[i]) {
        tremolo_[i]->prepare(sample_rate_);
        tremolo_[i]->set_host_bpm(host_bpm_);
      }
      if (octaver_[i]) octaver_[i]->prepare(sample_rate_);
      if (wah_[i]) wah_[i]->prepare(sample_rate_);
      if (eq_[i]) eq_[i]->prepare(sample_rate_);
      if (utility_[i]) utility_[i]->prepare(sample_rate_);
      if (widener_[i]) widener_[i]->prepare(sample_rate_);
      if (tape_[i]) tape_[i]->prepare(sample_rate_);
      if (synth_[i]) synth_[i]->prepare(sample_rate_);
      if (bass_driver_[i]) bass_driver_[i]->prepare(sample_rate_);
      if (mb_drive_[i]) mb_drive_[i]->prepare(sample_rate_);
      if (nam_pedal_[i]) nam_pedal_[i]->prepare(sample_rate_);
      if (delay_[i]) {
        delay_[i]->prepare(sample_rate_);
        delay_[i]->set_host_bpm(host_bpm_);
      }
      if (reverb_[i]) reverb_[i]->prepare(sample_rate_);
      if (ext_fx_[i]) {
        ext_fx_[i]->prepare(sample_rate_, max_block_);
        ext_fx_[i]->set_host_bpm(host_bpm_);
      }
    }
    prepared_.fill(1);

    has_processed_once_ = false;
    xfade_pos_ = xfade_total_smp_;
    last_out_l_ = 0.0f;
    last_out_r_ = 0.0f;
    snap_targets();
    reset();
  }

  void ensure_slot_prepared(ModuleType type, size_t idx) {
    std::lock_guard<std::mutex> lk(write_mutex_);
    ensure_slot_prepared_unlocked(type, static_cast<uint8_t>(std::min(idx, kMaxFxSlots - 1)));
  }

  // Off-audio-thread (or single-threaded test): prepares any secondary
  // pool slots referenced by `plan` and publishes it lock-free to the audio thread.
  void publish_plan(ModularChainSnapshot plan) {
    plan.ensure_valid_core_pair();
    std::lock_guard<std::mutex> lk(write_mutex_);
    for (uint8_t i = 0; i < plan.count && i < kMaxChainItems; ++i) {
      if (plan.slots[i].inst_idx >= kMaxFxSlots) {
        plan.slots[i].inst_idx = 0;
      }
      ensure_slot_prepared_unlocked(plan.slots[i].type, plan.slots[i].inst_idx);
    }

    const uint8_t rt = active_rt_idx_.load(std::memory_order_acquire);
    const uint8_t pub = published_idx_.load(std::memory_order_acquire);
    uint8_t next = 0;
    for (uint8_t k = 0; k < 4; ++k) {
      if (k != rt && k != pub) {
        next = k;
        break;
      }
    }
    plans_[next] = plan;
    published_idx_.store(next, std::memory_order_release);
  }

  // Single-threaded / offline convenience: immediately makes published plan active on RT slot.
  void pull_published_plan_no_xfade() noexcept {
    const uint8_t pub = published_idx_.load(std::memory_order_acquire);
    rt_idx_ = pub;
    active_rt_idx_.store(pub, std::memory_order_release);
    xfade_pos_ = xfade_total_smp_;
    sync_all_active_slots_to_dsp(false);
    snap_targets();
  }

  ModularChainSnapshot current_rt_plan() const noexcept {
    return plans_[rt_idx_];
  }

  void snap_targets() noexcept {
    sync_all_active_slots_to_dsp(true);
    amp_.snap_targets();
    cab_.snap_targets();
    for (size_t i = 0; i < kMaxFxSlots; ++i) {
      if (comp_[i]) comp_[i]->snap_targets();
      if (swell_[i]) swell_[i]->snap_targets();
      if (drive_[i]) drive_[i]->snap_targets();
      if (fuzz_[i]) fuzz_[i]->snap_targets();
      if (phaser_[i]) phaser_[i]->snap_targets();
      if (chorus_[i]) chorus_[i]->snap_targets();
      if (flanger_[i]) flanger_[i]->snap_targets();
      if (tremolo_[i]) tremolo_[i]->snap_targets();
      if (octaver_[i]) octaver_[i]->snap_targets();
      if (wah_[i]) wah_[i]->snap_targets();
      if (eq_[i]) eq_[i]->snap_targets();
      if (utility_[i]) utility_[i]->snap_targets();
      if (tape_[i]) tape_[i]->snap_targets();
      if (synth_[i]) synth_[i]->snap_targets();
      if (bass_driver_[i]) bass_driver_[i]->snap_targets();
      if (mb_drive_[i]) mb_drive_[i]->snap_targets();
      if (nam_pedal_[i]) nam_pedal_[i]->snap_targets();
      if (delay_[i]) delay_[i]->snap_targets();
      if (reverb_[i]) reverb_[i]->snap_targets();
      if (ext_fx_[i]) ext_fx_[i]->snap_targets();
    }
  }

  void reset() noexcept {
    amp_.reset();
    cab_.reset();
    for (size_t i = 0; i < kMaxFxSlots; ++i) {
      if (comp_[i]) comp_[i]->reset();
      if (swell_[i]) swell_[i]->reset();
      if (drive_[i]) drive_[i]->reset();
      if (fuzz_[i]) fuzz_[i]->reset();
      if (phaser_[i]) phaser_[i]->reset();
      if (chorus_[i]) chorus_[i]->reset();
      if (flanger_[i]) flanger_[i]->reset();
      if (tremolo_[i]) tremolo_[i]->reset();
      if (octaver_[i]) octaver_[i]->reset();
      if (wah_[i]) wah_[i]->reset();
      if (eq_[i]) eq_[i]->reset();
      if (utility_[i]) utility_[i]->reset();
      if (widener_[i]) widener_[i]->reset();
      if (tape_[i]) tape_[i]->reset();
      if (synth_[i]) synth_[i]->reset();
      if (bass_driver_[i]) bass_driver_[i]->reset();
      if (mb_drive_[i]) mb_drive_[i]->reset();
      if (nam_pedal_[i]) nam_pedal_[i]->reset();
      if (delay_[i]) delay_[i]->reset();
      if (reverb_[i]) reverb_[i]->reset();
      if (rotary_[i]) rotary_[i]->reset();
      if (ext_fx_[i]) ext_fx_[i]->reset();
    }
    has_processed_once_ = false;
    xfade_pos_ = xfade_total_smp_;
    last_out_l_ = 0.0f;
    last_out_r_ = 0.0f;
  }

  // Panic button: immediately flush all time-based, reverb, freeze, and modulation tails
  // without disrupting amp/cab state or causing audio dropouts.
  void panic_clear_tails() noexcept {
    for (size_t i = 0; i < kMaxFxSlots; ++i) {
      if (delay_[i]) delay_[i]->reset();
      if (reverb_[i]) {
        reverb_[i]->set_freeze(false);
        reverb_[i]->reset();
      }
      if (rotary_[i]) rotary_[i]->reset();
      if (chorus_[i]) chorus_[i]->reset();
      if (flanger_[i]) flanger_[i]->reset();
      if (phaser_[i]) phaser_[i]->reset();
      if (tape_[i]) tape_[i]->reset();
      if (widener_[i]) widener_[i]->reset();
      if (swell_[i]) swell_[i]->reset();
      if (octaver_[i]) octaver_[i]->reset();
      if (synth_[i]) synth_[i]->reset();
      if (ext_fx_[i]) ext_fx_[i]->reset();
    }
  }

  void set_host_bpm(double bpm) noexcept {
    host_bpm_ = (std::isfinite(bpm) && bpm > 10.0) ? std::clamp(bpm, 20.0, 400.0) : 120.0;
    for (size_t i = 0; i < kMaxFxSlots; ++i) {
      if (phaser_[i]) phaser_[i]->set_host_bpm(host_bpm_);
      if (chorus_[i]) chorus_[i]->set_host_bpm(host_bpm_);
      if (flanger_[i]) flanger_[i]->set_host_bpm(host_bpm_);
      if (tremolo_[i]) tremolo_[i]->set_host_bpm(host_bpm_);
      if (delay_[i]) delay_[i]->set_host_bpm(host_bpm_);
      if (ext_fx_[i]) ext_fx_[i]->set_host_bpm(host_bpm_);
    }
  }

  void set_cab_b_enabled(bool enabled) noexcept {
    ModularChainSnapshot& plan = plans_[rt_idx_];
    const int idx = plan.find_first_index(ModuleType::kCab);
    if (idx >= 0) {
      plan.slots[static_cast<size_t>(idx)].toggles[2] = enabled;
    }
    cab_.set_cab_b_enabled(enabled);
  }

  // Audio-thread or single-threaded legacy CLAP parameter update:
  // updates the first matching slot in the current active plan cleanly.
  void set_legacy_param_rt(clap_id param_id, double value) noexcept {
    ModularChainSnapshot& plan = plans_[rt_idx_];
    auto find_first = [&](ModuleType t) -> ChainSlotState* {
      const int idx = plan.find_first_index(t);
      return (idx >= 0) ? &plan.slots[static_cast<size_t>(idx)] : nullptr;
    };

    switch (param_id) {
      case kParamCompEnable:
        if (auto* s = find_first(ModuleType::kComp)) {
          s->enabled = (value >= 0.5);
          if (comp_[slot_inst(*s)]) comp_[slot_inst(*s)]->set_enabled(s->enabled);
        }
        break;
      case kParamCompAmount:
        if (auto* s = find_first(ModuleType::kComp)) {
          s->params[slot_param::kCompAmount] = value;
          if (comp_[slot_inst(*s)]) comp_[slot_inst(*s)]->set_amount(value);
        }
        break;
      case kParamCompMix:
        if (auto* s = find_first(ModuleType::kComp)) {
          s->params[slot_param::kCompMix] = value;
          if (comp_[slot_inst(*s)]) comp_[slot_inst(*s)]->set_mix_pct(value);
        }
        break;
      case kParamCompLevelDb:
        if (auto* s = find_first(ModuleType::kComp)) {
          s->params[slot_param::kCompLevelDb] = value;
          if (comp_[slot_inst(*s)]) comp_[slot_inst(*s)]->set_level_db(value);
        }
        break;
      case kParamCompAttack:
        if (auto* s = find_first(ModuleType::kComp)) {
          s->params[slot_param::kCompAttack] = value;
          if (comp_[slot_inst(*s)]) comp_[slot_inst(*s)]->set_attack_mode(static_cast<int>(std::floor(value + 0.5)));
        }
        break;
      case kParamCompModel:
        if (auto* s = find_first(ModuleType::kComp)) {
          const int m = static_cast<int>(std::floor(value + 0.5));
          s->params[slot_param::kCompModel] = value;
          s->seg = (m >= 2) ? 1 : 0;
          if (comp_[slot_inst(*s)]) comp_[slot_inst(*s)]->set_model(m);
        }
        break;

      case kParamDriveEnable:
        if (auto* s = find_first(ModuleType::kDrive)) {
          s->enabled = (value >= 0.5);
          if (drive_[slot_inst(*s)]) drive_[slot_inst(*s)]->set_enabled(s->enabled);
        }
        break;
      case kParamDriveAmount:
        if (auto* s = find_first(ModuleType::kDrive)) {
          s->params[slot_param::kDriveAmount] = value;
          if (drive_[slot_inst(*s)]) drive_[slot_inst(*s)]->set_drive(value);
        }
        break;
      case kParamDriveTone:
        if (auto* s = find_first(ModuleType::kDrive)) {
          s->params[slot_param::kDriveTone] = value;
          if (drive_[slot_inst(*s)]) drive_[slot_inst(*s)]->set_tone(value);
        }
        break;
      case kParamDriveAttack:
        if (auto* s = find_first(ModuleType::kDrive)) {
          s->params[slot_param::kDriveAttack] = value;
          if (drive_[slot_inst(*s)]) drive_[slot_inst(*s)]->set_attack(static_cast<int>(std::floor(value + 0.5)));
        }
        break;
      case kParamDriveLevelDb:
        if (auto* s = find_first(ModuleType::kDrive)) {
          s->params[slot_param::kDriveLevelDb] = value;
          if (drive_[slot_inst(*s)]) drive_[slot_inst(*s)]->set_level_db(value);
        }
        break;
      case kParamDriveBrightDb:
        if (auto* s = find_first(ModuleType::kDrive)) {
          s->params[slot_param::kDriveBrightDb] = value;
          if (drive_[slot_inst(*s)]) drive_[slot_inst(*s)]->set_bright_db(value);
        }
        break;
      case kParamDriveMode:
        if (auto* s = find_first(ModuleType::kDrive)) {
          const int m = static_cast<int>(std::floor(value + 0.5));
          s->mode = m;
          s->seg = (m >= 5) ? 1 : 0;
          if (drive_[slot_inst(*s)]) drive_[slot_inst(*s)]->set_mode(m);
        }
        break;

      case kParamAmpEnable:
        if (auto* s = find_first(ModuleType::kAmp)) s->enabled = (value >= 0.5);
        amp_.set_enabled(value >= 0.5);
        break;
      case kParamAmpGain:
        if (auto* s = find_first(ModuleType::kAmp)) s->params[slot_param::kAmpGain] = value;
        amp_.set_gain(value);
        break;
      case kParamAmpBass:
        if (auto* s = find_first(ModuleType::kAmp)) s->params[slot_param::kAmpBass] = value;
        amp_.set_bass(value);
        break;
      case kParamAmpMid:
        if (auto* s = find_first(ModuleType::kAmp)) s->params[slot_param::kAmpMid] = value;
        amp_.set_mid(value);
        break;
      case kParamAmpTreble:
        if (auto* s = find_first(ModuleType::kAmp)) s->params[slot_param::kAmpTreble] = value;
        amp_.set_treble(value);
        break;
      case kParamAmpTight:
        if (auto* s = find_first(ModuleType::kAmp)) s->params[slot_param::kAmpTight] = value;
        amp_.set_tight(value);
        break;
      case kParamAmpPresence:
        if (auto* s = find_first(ModuleType::kAmp)) s->params[slot_param::kAmpPresence] = value;
        amp_.set_presence(value);
        break;
      case kParamAmpMasterDb:
        if (auto* s = find_first(ModuleType::kAmp)) s->params[slot_param::kAmpMasterDb] = value;
        amp_.set_master_db(value);
        break;

      case kParamCabEnable:
        if (auto* s = find_first(ModuleType::kCab)) s->enabled = (value >= 0.5);
        cab_.set_enabled(value >= 0.5);
        break;
      case kParamCabBlend:
        if (auto* s = find_first(ModuleType::kCab)) s->params[slot_param::kCabBlend] = value;
        cab_.set_blend_pct(value);
        break;
      case kParamCabLowCutHz:
        if (auto* s = find_first(ModuleType::kCab)) s->params[slot_param::kCabLowCutHz] = value;
        cab_.set_low_cut_hz(value);
        break;
      case kParamCabHiCutHz:
        if (auto* s = find_first(ModuleType::kCab)) s->params[slot_param::kCabHiCutHz] = value;
        cab_.set_hi_cut_hz(value);
        break;
      case kParamCabPhaseB:
        if (auto* s = find_first(ModuleType::kCab)) s->toggles[1] = (value >= 0.5);
        cab_.set_phase_b_invert(value >= 0.5);
        break;
      case kParamCabAlign:
        if (auto* s = find_first(ModuleType::kCab)) s->toggles[0] = (value >= 0.5);
        cab_.set_align_enabled(value >= 0.5);
        break;
      case kParamCabRoom:
        if (auto* s = find_first(ModuleType::kCab)) s->params[slot_param::kCabRoom] = value;
        cab_.set_room_pct(value);
        break;

      case kParamEqChugMode:
        if (auto* s = find_first(ModuleType::kEq)) {
          const double amt = std::clamp(value, 0.0, 100.0);
          s->params[slot_param::kEqChugAmount] = amt;
          if (eq_[slot_inst(*s)]) eq_[slot_inst(*s)]->set_chug_amount(amt);
        } else {
          if (eq_[0]) eq_[0]->set_chug_amount(value);
        }
        break;

      case kParamEqEnable:
        if (auto* s = find_first(ModuleType::kEq)) {
          s->enabled = (value >= 0.5);
          if (eq_[slot_inst(*s)]) eq_[slot_inst(*s)]->set_enabled(s->enabled);
        } else {
          if (eq_[0]) eq_[0]->set_enabled(value >= 0.5);
        }
        break;
      case kParamEqPostFx: {
        const bool post_fx = (value >= 0.5);
        const bool prev_post_fx = eq_[0] ? eq_[0]->is_post_fx() : false;
        if (eq_[0]) eq_[0]->set_post_fx(post_fx);
        if (post_fx != prev_post_fx) {
          const int eq_idx = plan.find_first_index(ModuleType::kEq);
          if (eq_idx >= 0) {
            const int cab_idx = plan.find_first_index(ModuleType::kCab);
            const int target_idx = post_fx ? static_cast<int>(plan.count) - 1 : (cab_idx + 1);
            if (cab_idx >= 0 && eq_idx != target_idx) {
              move_plan_slot_local(plan, static_cast<size_t>(eq_idx), static_cast<size_t>(target_idx));
            }
          }
        }
        break;
      }
      case kParamEqBand0:
      case kParamEqBand1:
      case kParamEqBand2:
      case kParamEqBand3:
      case kParamEqBand4:
      case kParamEqBand5: {
        const size_t b = static_cast<size_t>(param_id - kParamEqBand0);
        if (auto* s = find_first(ModuleType::kEq)) {
          s->params[b] = value;
          if (eq_[slot_inst(*s)]) eq_[slot_inst(*s)]->set_band_db(b, value);
        } else {
          if (eq_[0]) eq_[0]->set_band_db(b, value);
        }
        break;
      }

      case kParamDelayEnable:
        if (auto* s = find_first(ModuleType::kDelay)) {
          s->enabled = (value >= 0.5);
          if (delay_[slot_inst(*s)]) delay_[slot_inst(*s)]->set_enabled(s->enabled);
        }
        break;
      case kParamDelayMix:
        if (auto* s = find_first(ModuleType::kDelay)) {
          s->params[slot_param::kDelayMix] = value;
          if (delay_[slot_inst(*s)]) delay_[slot_inst(*s)]->set_mix_pct(value);
        }
        break;
      case kParamDelayTimeMs:
        if (auto* s = find_first(ModuleType::kDelay)) {
          s->params[slot_param::kDelayTimeMs] = value;
          if (delay_[slot_inst(*s)]) delay_[slot_inst(*s)]->set_time_ms(value);
        }
        break;
      case kParamDelayFeedback:
        if (auto* s = find_first(ModuleType::kDelay)) {
          s->params[slot_param::kDelayFeedback] = value;
          if (delay_[slot_inst(*s)]) delay_[slot_inst(*s)]->set_feedback_pct(value);
        }
        break;
      case kParamDelaySync:
        if (auto* s = find_first(ModuleType::kDelay)) {
          const int sv = static_cast<int>(std::floor(value + 0.5));
          s->toggles[0] = (sv > 0);
          if (sv > 0) s->params[slot_param::kDelaySyncDiv] = static_cast<double>(sv);
          if (delay_[slot_inst(*s)]) delay_[slot_inst(*s)]->set_sync(sv);
        }
        break;
      case kParamDelayPingPong:
        if (auto* s = find_first(ModuleType::kDelay)) {
          s->toggles[1] = (value >= 0.5);
          if (delay_[slot_inst(*s)]) delay_[slot_inst(*s)]->set_ping_pong(s->toggles[1]);
        }
        break;
      case kParamDelayMode:
        if (auto* s = find_first(ModuleType::kDelay)) {
          const int m = static_cast<int>(std::floor(value + 0.5));
          s->mode = m;
          if (delay_[slot_inst(*s)]) delay_[slot_inst(*s)]->set_mode(m);
        }
        break;
      case kParamDelayMod:
        if (auto* s = find_first(ModuleType::kDelay)) {
          s->params[slot_param::kDelayMod] = value;
          if (delay_[slot_inst(*s)]) delay_[slot_inst(*s)]->set_mod_pct(value);
        }
        break;
      case kParamDelayLowCutHz:
        if (auto* s = find_first(ModuleType::kDelay)) {
          s->params[slot_param::kDelayLowCutHz] = value;
          if (delay_[slot_inst(*s)]) delay_[slot_inst(*s)]->set_low_cut_hz(value);
        }
        break;
      case kParamDelayHiCutHz:
        if (auto* s = find_first(ModuleType::kDelay)) {
          s->params[slot_param::kDelayHiCutHz] = value;
          if (delay_[slot_inst(*s)]) delay_[slot_inst(*s)]->set_hi_cut_hz(value);
        }
        break;

      case kParamReverbEnable:
        if (auto* s = find_first(ModuleType::kReverb)) {
          s->enabled = (value >= 0.5);
          if (reverb_[slot_inst(*s)]) reverb_[slot_inst(*s)]->set_enabled(s->enabled);
        }
        break;
      case kParamReverbMix:
        if (auto* s = find_first(ModuleType::kReverb)) {
          s->params[slot_param::kReverbMix] = value;
          if (reverb_[slot_inst(*s)]) reverb_[slot_inst(*s)]->set_mix_pct(value);
        }
        break;
      case kParamReverbSize:
        if (auto* s = find_first(ModuleType::kReverb)) {
          s->params[slot_param::kReverbSize] = value;
          if (reverb_[slot_inst(*s)]) reverb_[slot_inst(*s)]->set_size_pct(value);
        }
        break;
      case kParamReverbDecaySec:
        if (auto* s = find_first(ModuleType::kReverb)) {
          s->params[slot_param::kReverbDecaySec] = value;
          if (reverb_[slot_inst(*s)]) reverb_[slot_inst(*s)]->set_decay_sec(value);
        }
        break;
      case kParamReverbPreDelayMs:
        if (auto* s = find_first(ModuleType::kReverb)) {
          s->params[slot_param::kReverbPreDelayMs] = value;
          if (reverb_[slot_inst(*s)]) reverb_[slot_inst(*s)]->set_predelay_ms(value);
        }
        break;
      case kParamReverbDamp:
        if (auto* s = find_first(ModuleType::kReverb)) {
          s->params[slot_param::kReverbDamp] = value;
          if (reverb_[slot_inst(*s)]) reverb_[slot_inst(*s)]->set_damp_pct(value);
        }
        break;
      case kParamReverbMode:
        if (auto* s = find_first(ModuleType::kReverb)) {
          const int raw_m = static_cast<int>(std::floor(value + 0.5));
          s->mode = raw_m;
          migrate_legacy_reverb_slot(*s);
          if (auto& rv = reverb_[slot_inst(*s)]) {
            rv->set_use_custom_ir(s->seg == 1);
            rv->set_mode(s->mode);
          }
        }
        break;
      case kParamReverbLowCutHz:
        if (auto* s = find_first(ModuleType::kReverb)) {
          s->params[slot_param::kReverbLowCutHz] = value;
          if (reverb_[slot_inst(*s)]) reverb_[slot_inst(*s)]->set_low_cut_hz(value);
        }
        break;
      case kParamReverbHiCutHz:
        if (auto* s = find_first(ModuleType::kReverb)) {
          s->params[slot_param::kReverbHiCutHz] = value;
          if (reverb_[slot_inst(*s)]) reverb_[slot_inst(*s)]->set_hi_cut_hz(value);
        }
        break;
      case kParamReverbFreeze:
        if (auto* s = find_first(ModuleType::kReverb)) {
          s->toggles[0] = (value >= 0.5);
          if (reverb_[slot_inst(*s)]) reverb_[slot_inst(*s)]->set_freeze(s->toggles[0]);
        }
        break;
      case kParamEqLevelDb:
        if (auto* s = find_first(ModuleType::kEq)) {
          s->params[slot_param::kEqLevelDb] = value;
          if (eq_[slot_inst(*s)]) eq_[slot_inst(*s)]->set_level_db(value);
        }
        break;

      // Modular Fuzz (100..105)
      case kParamFuzzEnable:
        if (auto* s = find_first(ModuleType::kFuzz)) { s->enabled = (value >= 0.5); sync_slot_to_dsp(*s); }
        break;
      case kParamFuzzSustain:
      case kParamFuzzTone:
      case kParamFuzzBias:
      case kParamFuzzLevelDb:
        if (auto* s = find_first(ModuleType::kFuzz)) {
          s->params[static_cast<size_t>(param_id - kParamFuzzSustain)] = value;
          sync_slot_to_dsp(*s);
        }
        break;
      case kParamFuzzMode:
        if (auto* s = find_first(ModuleType::kFuzz)) {
          s->mode = static_cast<int>(std::floor(value + 0.5));
          s->seg = (s->mode >= 4) ? 1 : 0;
          sync_slot_to_dsp(*s);
        }
        break;

      // Modular Octaver (110..115)
      case kParamOctaverEnable:
        if (auto* s = find_first(ModuleType::kOctaver)) { s->enabled = (value >= 0.5); sync_slot_to_dsp(*s); }
        break;
      case kParamOctaverP0:
      case kParamOctaverP1:
      case kParamOctaverP2:
      case kParamOctaverP3:
        if (auto* s = find_first(ModuleType::kOctaver)) {
          s->params[static_cast<size_t>(param_id - kParamOctaverP0)] = value;
          sync_slot_to_dsp(*s);
        }
        break;
      case kParamOctaverMode:
        if (auto* s = find_first(ModuleType::kOctaver)) {
          s->seg = std::clamp(static_cast<int>(std::floor(value + 0.5)), 0, 2);
          sync_slot_to_dsp(*s);
        }
        break;

      // Modular Auto-Wah (120..125)
      case kParamWahEnable:
        if (auto* s = find_first(ModuleType::kAutoWah)) { s->enabled = (value >= 0.5); sync_slot_to_dsp(*s); }
        break;
      case kParamWahSens:
      case kParamWahFreqHz:
      case kParamWahPeak:
      case kParamWahMix:
        if (auto* s = find_first(ModuleType::kAutoWah)) {
          s->params[static_cast<size_t>(param_id - kParamWahSens)] = value;
          sync_slot_to_dsp(*s);
        }
        break;
      case kParamWahMode:
        if (auto* s = find_first(ModuleType::kAutoWah)) {
          s->mode = std::clamp(static_cast<int>(std::floor(value + 0.5)), 0, 3);
          sync_slot_to_dsp(*s);
        }
        break;

      // Modular Phaser (130..136)
      case kParamPhaserEnable:
        if (auto* s = find_first(ModuleType::kPhaser)) { s->enabled = (value >= 0.5); sync_slot_to_dsp(*s); }
        break;
      case kParamPhaserRateHz:
      case kParamPhaserDepth:
      case kParamPhaserFeedback:
      case kParamPhaserCenterHz:
      case kParamPhaserMix:
        if (auto* s = find_first(ModuleType::kPhaser)) {
          s->params[static_cast<size_t>(param_id - kParamPhaserRateHz)] = value;
          sync_slot_to_dsp(*s);
        }
        break;
      case kParamPhaserMode:
        if (auto* s = find_first(ModuleType::kPhaser)) {
          s->mode = std::clamp(static_cast<int>(std::floor(value + 0.5)), 0, 4);
          sync_slot_to_dsp(*s);
        }
        break;

      // Modular Chorus (140..146)
      case kParamChorusEnable:
        if (auto* s = find_first(ModuleType::kChorus)) { s->enabled = (value >= 0.5); sync_slot_to_dsp(*s); }
        break;
      case kParamChorusRateHz:
      case kParamChorusDepth:
      case kParamChorusMix:
      case kParamChorusTone:
      case kParamChorusWidth:
        if (auto* s = find_first(ModuleType::kChorus)) {
          s->params[static_cast<size_t>(param_id - kParamChorusRateHz)] = value;
          sync_slot_to_dsp(*s);
        }
        break;
      case kParamChorusMode:
        if (auto* s = find_first(ModuleType::kChorus)) {
          s->mode = std::clamp(static_cast<int>(std::floor(value + 0.5)), 0, 3);
          sync_slot_to_dsp(*s);
        }
        break;

      // Modular Flanger (150..156)
      case kParamFlangerEnable:
        if (auto* s = find_first(ModuleType::kFlanger)) { s->enabled = (value >= 0.5); sync_slot_to_dsp(*s); }
        break;
      case kParamFlangerRateHz:
      case kParamFlangerDepth:
      case kParamFlangerFeedback:
      case kParamFlangerManualMs:
      case kParamFlangerMix:
        if (auto* s = find_first(ModuleType::kFlanger)) {
          size_t sp = 0;
          if (param_id == kParamFlangerRateHz) sp = slot_param::kFlangerRateHz;
          else if (param_id == kParamFlangerDepth) sp = slot_param::kFlangerDepth;
          else if (param_id == kParamFlangerFeedback) sp = slot_param::kFlangerRegen;
          else if (param_id == kParamFlangerManualMs) sp = slot_param::kFlangerManual;
          else sp = slot_param::kFlangerMix;
          s->params[sp] = value;
          sync_slot_to_dsp(*s);
        }
        break;
      case kParamFlangerMode:
        if (auto* s = find_first(ModuleType::kFlanger)) {
          s->mode = std::clamp(static_cast<int>(std::floor(value + 0.5)), 0, 3);
          sync_slot_to_dsp(*s);
        }
        break;

      // Modular Tremolo (160..165)
      case kParamTremoloEnable:
        if (auto* s = find_first(ModuleType::kTremolo)) { s->enabled = (value >= 0.5); sync_slot_to_dsp(*s); }
        break;
      case kParamTremoloRateHz:
      case kParamTremoloDepth:
      case kParamTremoloShape:
      case kParamTremoloLevelDb:
        if (auto* s = find_first(ModuleType::kTremolo)) {
          s->params[static_cast<size_t>(param_id - kParamTremoloRateHz)] = value;
          sync_slot_to_dsp(*s);
        }
        break;
      case kParamTremoloMode:
        if (auto* s = find_first(ModuleType::kTremolo)) {
          s->mode = std::clamp(static_cast<int>(std::floor(value + 0.5)), 0, 3);
          sync_slot_to_dsp(*s);
        }
        break;

      // Modular Auto-Swell (170..175)
      case kParamSwellEnable:
        if (auto* s = find_first(ModuleType::kSwell)) { s->enabled = (value >= 0.5); sync_slot_to_dsp(*s); }
        break;
      case kParamSwellRiseMs:
      case kParamSwellSens:
      case kParamSwellReleaseMs:
      case kParamSwellLevelDb:
        if (auto* s = find_first(ModuleType::kSwell)) {
          s->params[static_cast<size_t>(param_id - kParamSwellRiseMs)] = value;
          sync_slot_to_dsp(*s);
        }
        break;
      case kParamSwellMode:
        if (auto* s = find_first(ModuleType::kSwell)) {
          s->mode = std::clamp(static_cast<int>(std::floor(value + 0.5)), 0, 2);
          sync_slot_to_dsp(*s);
        }
        break;

      // Modular NAM Pedal (180..185)
      case kParamNamPedalEnable:
        if (auto* s = find_first(ModuleType::kNamPedal)) { s->enabled = (value >= 0.5); sync_slot_to_dsp(*s); }
        break;
      case kParamNamPedalInput:
      case kParamNamPedalBassDb:
      case kParamNamPedalTrebleDb:
      case kParamNamPedalMix:
      case kParamNamPedalLevelDb:
        if (auto* s = find_first(ModuleType::kNamPedal)) {
          s->params[static_cast<size_t>(param_id - kParamNamPedalInput)] = value;
          sync_slot_to_dsp(*s);
        }
        break;

      // Modular Utility (190..192)
      case kParamUtilEnable:
        if (auto* s = find_first(ModuleType::kUtility)) { s->enabled = (value >= 0.5); sync_slot_to_dsp(*s); }
        break;
      case kParamUtilGainDb:
      case kParamUtilWidthPct:
        if (auto* s = find_first(ModuleType::kUtility)) {
          s->params[static_cast<size_t>(param_id - kParamUtilGainDb)] = value;
          sync_slot_to_dsp(*s);
        }
        break;

      // External FX (230..237)
      case kParamExtFxEnable:
        if (auto* s = find_first(ModuleType::kExternalFx)) {
          s->enabled = (value >= 0.5);
          sync_slot_to_dsp(*s);
        }
        break;
      case kParamExtFxInputDb:
      case kParamExtFxMixPct:
      case kParamExtFxOutputDb:
      case kParamExtFxQuick0:
      case kParamExtFxQuick1:
      case kParamExtFxQuick2:
      case kParamExtFxQuick3:
        if (auto* s = find_first(ModuleType::kExternalFx)) {
          s->params[static_cast<size_t>(param_id - kParamExtFxInputDb)] = value;
          sync_slot_to_dsp(*s);
        }
        break;

      // 2nd Instance FX #2 Generic Normalized Bank (210..216)
      case kParamFx2Enable:
      case kParamFx2Param0:
      case kParamFx2Param1:
      case kParamFx2Param2:
      case kParamFx2Param3:
      case kParamFx2Param4:
      case kParamFx2Param5: {
        ChainSlotState* fx2 = nullptr;
        for (uint8_t i = 0; i < plan.count && i < kMaxChainItems; ++i) {
          if (plan.find_first_index(plan.slots[i].type) != static_cast<int>(i)) {
            fx2 = &plan.slots[i];
            break;
          }
        }
        if (fx2) {
          if (param_id == kParamFx2Enable) {
            fx2->enabled = (value >= 0.5);
          } else {
            const size_t pi = static_cast<size_t>(param_id - kParamFx2Param0);
            const auto& desc = module_desc(fx2->type);
            if (pi < desc.total_param_count) {
              const auto& kd = desc.params[pi];
              const double t = std::clamp(value / 100.0, 0.0, 1.0);
              fx2->params[pi] = kd.min_val + t * (kd.max_val - kd.min_val);
            }
          }
          sync_slot_to_dsp(*fx2);
        }
        break;
      }

      default:
        break;
    }
  }

  void process_chunk(float* wet_l,
                     float* wet_r,
                     uint32_t chunk,
                     Gate& gate,
                     Tuner& tuner,
                     Transpose* transpose = nullptr) noexcept {
    tuner.push_block(wet_l, wet_r, chunk);
    gate.process(wet_l, wet_r, wet_l, wet_r, chunk);
    if (transpose) {
      transpose->process(wet_l, wet_r, chunk);
    }
    process_slots_chunk(wet_l, wet_r, chunk, &gate);
  }

  void sync_published_plan_rt() noexcept {
    const uint8_t pub = published_idx_.load(std::memory_order_acquire);
    if (pub != rt_idx_) {
      const bool structural =
          has_processed_once_ && plan_structure_changed(plans_[rt_idx_], plans_[pub]);
      active_rt_idx_.store(pub, std::memory_order_release);
      rt_idx_ = pub;
      if (structural) {
        xfade_hold_l_ = last_out_l_;
        xfade_hold_r_ = last_out_r_;
        xfade_pos_ = 0;
      }
      sync_all_active_slots_to_dsp(false);
    }
  }

  void set_cpu_profile_enabled(bool enabled) noexcept {
    const bool prev = cpu_profile_enabled_.exchange(enabled, std::memory_order_acq_rel);
    if (prev != enabled) {
      reset_cpu_stats();
    }
  }

  void reset_cpu_stats() noexcept {
    for (auto& v : slot_cpu_pct_) v.store(0.0f, std::memory_order_relaxed);
  }

  float slot_cpu_pct(uint8_t idx) const noexcept {
    return (idx < kMaxChainItems) ? slot_cpu_pct_[idx].load(std::memory_order_relaxed) : 0.0f;
  }

  // Processes ONLY shared Pre-Split (target_bus=1) or Post-Mix (target_bus=2) slots
  // on the unified signal before Split or after Mix in Dual mode.
  void process_shared_bus_chunk(float* wet_l,
                                float* wet_r,
                                uint32_t chunk,
                                uint8_t target_bus) noexcept {
    const ModularChainSnapshot& plan = plans_[rt_idx_];
    const bool prof = cpu_profile_enabled_.load(std::memory_order_relaxed);
    const double chunk_sec = static_cast<double>(chunk) / std::max(8000.0, sample_rate_);
    const float alpha = prof ? static_cast<float>(std::clamp(chunk_sec / (0.65 + chunk_sec), 0.008, 0.35)) : 0.0f;
    bool have_parallel_pre = false;
    for (uint8_t i = 0; i < plan.count && i < kMaxChainItems; ++i) {
      const ChainSlotState& s = plan.slots[i];
      if (!is_core_module(s.type) && s.shared_bus == target_bus) {
        if (prof) {
          const auto t0 = std::chrono::steady_clock::now();
          process_slot_with_parallel(s, wet_l, wet_r, chunk, have_parallel_pre);
          const auto t1 = std::chrono::steady_clock::now();
          const double el = std::chrono::duration<double>(t1 - t0).count();
          const float pct = static_cast<float>(std::clamp((el / chunk_sec) * 100.0, 0.0, 999.0));
          const float prev = slot_cpu_pct_[i].load(std::memory_order_relaxed);
          slot_cpu_pct_[i].store(prev + alpha * (pct - prev), std::memory_order_relaxed);
        } else {
          process_slot_with_parallel(s, wet_l, wet_r, chunk, have_parallel_pre);
        }
      }
    }
  }

  // Processes modular slots + 4-cable post-gate clamp (if gate_post_only != nullptr)
  // + structural crossfade. In Dual mode, Chain A passes skip_shared=true, skip_plan_pull=true
  // because shared Pre-Split (1) runs before Split and Post-Mix (2) runs after DualChainMixer.
  void process_slots_chunk(float* wet_l,
                           float* wet_r,
                           uint32_t chunk,
                           const Gate* gate_post_only,
                           bool skip_shared = false,
                           bool skip_plan_pull = false) noexcept {
    if (!skip_plan_pull) {
      sync_published_plan_rt();
    }

    const ModularChainSnapshot& plan = plans_[rt_idx_];
    const bool core_joined = plan.is_core_pair_joined();
    bool amp_enabled = false;
    bool has_pre_amp_time_fx = false;
    bool seen_amp = false;
    for (uint8_t i = 0; i < plan.count && i < kMaxChainItems; ++i) {
      const ChainSlotState& s = plan.slots[i];
      if (s.type == ModuleType::kAmp) {
        amp_enabled = s.enabled;
        seen_amp = true;
      } else if (!seen_amp && s.enabled &&
                 (s.type == ModuleType::kDelay || s.type == ModuleType::kReverb)) {
        has_pre_amp_time_fx = true;
      }
    }
    const bool allow_post_gate = (gate_post_only != nullptr) && amp_enabled && !has_pre_amp_time_fx;
    bool post_gate_applied = false;
    bool eq_processed = false;
    bool have_parallel_pre = false;
    const bool need_fallback_eq =
        (plan.find_first_index(ModuleType::kEq) < 0) && eq_[0] && eq_[0]->is_enabled();
    const bool prof = cpu_profile_enabled_.load(std::memory_order_relaxed);
    const double chunk_sec = static_cast<double>(chunk) / std::max(8000.0, sample_rate_);
    const float alpha = prof ? static_cast<float>(std::clamp(chunk_sec / (0.65 + chunk_sec), 0.008, 0.35)) : 0.0f;
    for (uint8_t i = 0; i < plan.count && i < kMaxChainItems; ++i) {
      const ChainSlotState& s = plan.slots[i];
      if (skip_shared && s.shared_bus != 0u && !is_core_module(s.type)) {
        continue;
      }
      if (s.type == ModuleType::kEq) eq_processed = true;
      if (prof) {
        const auto t0 = std::chrono::steady_clock::now();
        process_slot_with_parallel(s, wet_l, wet_r, chunk, have_parallel_pre);
        const auto t1 = std::chrono::steady_clock::now();
        const double el = std::chrono::duration<double>(t1 - t0).count();
        const float pct = static_cast<float>(std::clamp((el / chunk_sec) * 100.0, 0.0, 999.0));
        const float prev = slot_cpu_pct_[i].load(std::memory_order_relaxed);
        slot_cpu_pct_[i].store(prev + alpha * (pct - prev), std::memory_order_relaxed);
      } else {
        process_slot_with_parallel(s, wet_l, wet_r, chunk, have_parallel_pre);
      }
      if (allow_post_gate && !core_joined && s.type == ModuleType::kAmp && !post_gate_applied) {
        // 4-Cable Gate: when FX loop is split between Amp and Cab, gate right after Amp
        // so FX-loop Delay/Reverb tails are never chopped.
        gate_post_only->apply_post(wet_l, wet_r, chunk);
        post_gate_applied = true;
        have_parallel_pre = false;
      }
      if (s.type == ModuleType::kCab) {
        if (allow_post_gate && core_joined && !post_gate_applied) {
          // Joined [Amp | Cab]: post clamp auto-tracks right after Cab, before post-FX.
          gate_post_only->apply_post(wet_l, wet_r, chunk);
          post_gate_applied = true;
          have_parallel_pre = false;
        }
        if (need_fallback_eq && eq_[0] && !eq_[0]->is_post_fx()) {
          eq_[0]->process(wet_l, wet_r, wet_l, wet_r, chunk);
          eq_processed = true;
        }
      }
    }
    if (allow_post_gate && !post_gate_applied) {
      gate_post_only->apply_post(wet_l, wet_r, chunk);
    }
    if (need_fallback_eq && !eq_processed && eq_[0]) {
      eq_[0]->process(wet_l, wet_r, wet_l, wet_r, chunk);
    }

    if (xfade_pos_ < xfade_total_smp_) {
      for (uint32_t i = 0; i < chunk; ++i) {
        if (xfade_pos_ < xfade_total_smp_) {
          const float a = static_cast<float>(xfade_pos_) / static_cast<float>(xfade_total_smp_);
          wet_l[i] = xfade_hold_l_ * (1.0f - a) + wet_l[i] * a;
          wet_r[i] = xfade_hold_r_ * (1.0f - a) + wet_r[i] * a;
          ++xfade_pos_;
        }
      }
    }

    if (chunk > 0) {
      last_out_l_ = wet_l[chunk - 1];
      last_out_r_ = wet_r[chunk - 1];
      has_processed_once_ = true;
    }
  }

  void commit_pending_assets() {
    for (auto& c : comp_) { if (c) c->commit_pending_immediately(); }
    for (auto& d : drive_) { if (d) d->commit_pending_immediately(); }
    for (auto& f : fuzz_) { if (f) f->commit_pending_immediately(); }
    for (auto& np : nam_pedal_) { if (np) np->commit_pending_immediately(); }
    amp_.commit_pending_immediately();
    cab_.commit_pending_immediately();
    for (auto& r : reverb_) { if (r) r->commit_pending_immediately(); }
  }

  void promote_pending_rt_instant() noexcept {
    for (auto& c : comp_) { if (c) c->promote_pending_rt_instant(); }
    for (auto& d : drive_) { if (d) d->promote_pending_rt_instant(); }
    for (auto& f : fuzz_) { if (f) f->promote_pending_rt_instant(); }
    for (auto& np : nam_pedal_) { if (np) np->promote_pending_rt_instant(); }
    amp_.promote_pending_rt_instant();
    cab_.promote_pending_rt_instant();
    for (auto& r : reverb_) { if (r) r->promote_pending_rt_instant(); }
  }

  uint32_t latency_samples(int bus_filter = -1) const noexcept {
    uint32_t total = 0;
    const ModularChainSnapshot& plan = plans_[rt_idx_];
    for (uint8_t i = 0; i < plan.count && i < kMaxChainItems; ++i) {
      const ChainSlotState& s = plan.slots[i];
      if (bus_filter >= 0) {
        const uint8_t effective_bus = is_core_module(s.type) ? 0u : s.shared_bus;
        if (static_cast<int>(effective_bus) != bus_filter) continue;
      }
      const uint8_t inst = slot_inst(s);
      if (s.type == ModuleType::kComp && comp_[inst]) {
        total += comp_[inst]->latency_samples();
      } else if (s.type == ModuleType::kDrive && drive_[inst]) {
        total += drive_[inst]->latency_samples();
      } else if (s.type == ModuleType::kFuzz && fuzz_[inst]) {
        total += fuzz_[inst]->latency_samples();
      } else if (s.type == ModuleType::kNamPedal && nam_pedal_[inst]) {
        total += nam_pedal_[inst]->latency_samples();
      } else if (s.type == ModuleType::kFlanger && flanger_[inst]) {
        total += flanger_[inst]->latency_samples();
      } else if (s.type == ModuleType::kOctaver && octaver_[inst]) {
        total += octaver_[inst]->latency_samples();
      } else if (s.type == ModuleType::kSwell && swell_[inst]) {
        total += swell_[inst]->latency_samples();
      } else if (s.type == ModuleType::kExternalFx && ext_fx_[inst]) {
        total += ext_fx_[inst]->latency_samples();
      } else if (s.type == ModuleType::kAmp) {
        total += amp_.latency_samples();
      } else if (s.type == ModuleType::kCab) {
        total += cab_.latency_samples();
      }
    }
    return total;
  }

  void set_eq_listening_notch(size_t inst, int notch_idx) noexcept {
    const size_t idx = std::min(inst, kMaxFxSlots - 1);
    if (eq_[idx]) {
      eq_[idx]->set_listening_notch(notch_idx);
    }
  }

  void set_eq_analyzer_enabled(size_t inst, bool on) noexcept {
    const size_t idx = std::min(inst, kMaxFxSlots - 1);
    if (eq_[idx]) {
      eq_[idx]->set_analyzer_enabled(on);
    }
  }

  bool read_eq_analyzer_samples(size_t inst, float* dst_1024, double& out_sr) const noexcept {
    const size_t idx = std::min(inst, kMaxFxSlots - 1);
    return eq_[idx] ? eq_[idx]->copy_analyzer_samples(dst_1024, out_sr) : false;
  }

  void set_mb_analyzer_enabled(size_t inst, bool on) noexcept {
    const size_t idx = std::min(inst, kMaxFxSlots - 1);
    if (mb_drive_[idx]) {
      mb_drive_[idx]->set_analyzer_enabled(on);
    }
  }

  bool read_mb_analyzer_samples(size_t inst, float* dst_1024, double& out_sr) const noexcept {
    const size_t idx = std::min(inst, kMaxFxSlots - 1);
    return mb_drive_[idx] ? mb_drive_[idx]->copy_analyzer_samples(dst_1024, out_sr) : false;
  }

  void set_widener_scope_enabled(size_t inst, bool on) noexcept {
    const size_t idx = std::min(inst, kMaxFxSlots - 1);
    if (widener_[idx]) {
      widener_[idx]->set_scope_enabled(on);
    }
  }

  bool read_widener_scope_samples(size_t inst, float* dst_l, float* dst_r, float& out_corr) const noexcept {
    const size_t idx = std::min(inst, kMaxFxSlots - 1);
    return widener_[idx] ? widener_[idx]->copy_scope_samples(dst_l, dst_r, out_corr) : false;
  }

  float eq_chug_gr_db(size_t inst = 0) const noexcept {
    const size_t idx = std::min(inst, kMaxFxSlots - 1);
    return eq_[idx] ? eq_[idx]->chug_gr_db() : 0.0f;
  }

  float comp_gr_linear(size_t inst = 0) const noexcept {
    const size_t idx = std::min(inst, kMaxFxSlots - 1);
    return comp_[idx] ? comp_[idx]->gr_meter_linear() : 1.0f;
  }

  GuitarComp& comp(size_t inst = 0) noexcept {
    const size_t idx = std::min(inst, kMaxFxSlots - 1);
    return comp_[idx] ? *comp_[idx] : *comp_[0];
  }
  const GuitarComp& comp(size_t inst = 0) const noexcept {
    const size_t idx = std::min(inst, kMaxFxSlots - 1);
    return comp_[idx] ? *comp_[idx] : *comp_[0];
  }
  AutoSwell& swell(size_t inst = 0) noexcept {
    const size_t idx = std::min(inst, kMaxFxSlots - 1);
    return swell_[idx] ? *swell_[idx] : *swell_[0];
  }
  TightDrive& drive(size_t inst = 0) noexcept {
    const size_t idx = std::min(inst, kMaxFxSlots - 1);
    return drive_[idx] ? *drive_[idx] : *drive_[0];
  }
  const TightDrive& drive(size_t inst = 0) const noexcept {
    const size_t idx = std::min(inst, kMaxFxSlots - 1);
    return drive_[idx] ? *drive_[idx] : *drive_[0];
  }
  Fuzz& fuzz(size_t inst = 0) noexcept {
    const size_t idx = std::min(inst, kMaxFxSlots - 1);
    return fuzz_[idx] ? *fuzz_[idx] : *fuzz_[0];
  }
  NamAmp& amp() noexcept { return amp_; }
  const NamAmp& amp() const noexcept { return amp_; }
  bool is_slot_nam_a2(ModuleType type, size_t inst_idx) const noexcept {
    const NamFormat fmt = slot_nam_format(type, inst_idx);
    return fmt == NamFormat::kA2 || fmt == NamFormat::kA2Lite;
  }
  NamFormat slot_nam_format(ModuleType type, size_t inst_idx) const noexcept {
    const size_t idx = std::min(inst_idx, kMaxFxSlots - 1);
    switch (type) {
      case ModuleType::kAmp:
        return amp_.active_model_format();
      case ModuleType::kNamPedal:
        return (nam_pedal_[idx]) ? nam_pedal_[idx]->active_nam_format() : NamFormat::kNone;
      case ModuleType::kDrive:
        return (drive_[idx]) ? drive_[idx]->active_nam_format() : NamFormat::kNone;
      case ModuleType::kFuzz:
        return (fuzz_[idx]) ? fuzz_[idx]->active_nam_format() : NamFormat::kNone;
      case ModuleType::kComp:
        return (comp_[idx]) ? comp_[idx]->active_nam_format() : NamFormat::kNone;
      default:
        return NamFormat::kNone;
    }
  }
  DualCab& cab() noexcept { return cab_; }
  Phaser& phaser(size_t inst = 0) noexcept {
    const size_t idx = std::min(inst, kMaxFxSlots - 1);
    return phaser_[idx] ? *phaser_[idx] : *phaser_[0];
  }
  Chorus& chorus(size_t inst = 0) noexcept {
    const size_t idx = std::min(inst, kMaxFxSlots - 1);
    return chorus_[idx] ? *chorus_[idx] : *chorus_[0];
  }
  Flanger& flanger(size_t inst = 0) noexcept {
    const size_t idx = std::min(inst, kMaxFxSlots - 1);
    return flanger_[idx] ? *flanger_[idx] : *flanger_[0];
  }
  Tremolo& tremolo(size_t inst = 0) noexcept {
    const size_t idx = std::min(inst, kMaxFxSlots - 1);
    return tremolo_[idx] ? *tremolo_[idx] : *tremolo_[0];
  }
  Octaver& octaver(size_t inst = 0) noexcept {
    const size_t idx = std::min(inst, kMaxFxSlots - 1);
    return octaver_[idx] ? *octaver_[idx] : *octaver_[0];
  }
  AutoWah& wah(size_t inst = 0) noexcept {
    const size_t idx = std::min(inst, kMaxFxSlots - 1);
    return wah_[idx] ? *wah_[idx] : *wah_[0];
  }
  GraphicEq& eq(size_t inst = 0) noexcept {
    const size_t idx = std::min(inst, kMaxFxSlots - 1);
    return eq_[idx] ? *eq_[idx] : *eq_[0];
  }
  Utility& utility(size_t inst = 0) noexcept {
    const size_t idx = std::min(inst, kMaxFxSlots - 1);
    return utility_[idx] ? *utility_[idx] : *utility_[0];
  }
  NamPedal& nam_pedal(size_t inst = 0) noexcept {
    const size_t idx = std::min(inst, kMaxFxSlots - 1);
    return nam_pedal_[idx] ? *nam_pedal_[idx] : *nam_pedal_[0];
  }
  const AutoSwell& swell(size_t inst = 0) const noexcept {
    const size_t idx = std::min(inst, kMaxFxSlots - 1);
    return swell_[idx] ? *swell_[idx] : *swell_[0];
  }
  const AutoWah& wah(size_t inst = 0) const noexcept {
    const size_t idx = std::min(inst, kMaxFxSlots - 1);
    return wah_[idx] ? *wah_[idx] : *wah_[0];
  }
  StereoDelay& delay(size_t inst = 0) noexcept {
    const size_t idx = std::min(inst, kMaxFxSlots - 1);
    return delay_[idx] ? *delay_[idx] : *delay_[0];
  }
  SpaceVerb& reverb(size_t inst = 0) noexcept {
    const size_t idx = std::min(inst, kMaxFxSlots - 1);
    return reverb_[idx] ? *reverb_[idx] : *reverb_[0];
  }
  extfx::ExternalPluginSlot* ext_fx_slot(size_t inst = 0) noexcept {
    const size_t idx = std::min(inst, kMaxFxSlots - 1);
    return ext_fx_[idx].get();
  }
  const extfx::ExternalPluginSlot* ext_fx_slot(size_t inst = 0) const noexcept {
    const size_t idx = std::min(inst, kMaxFxSlots - 1);
    return ext_fx_[idx].get();
  }

 private:
  static uint8_t slot_inst(const ChainSlotState& s) noexcept {
    return (s.inst_idx < kMaxFxSlots) ? s.inst_idx : 0;
  }

  static bool plan_structure_changed(const ModularChainSnapshot& a,
                                     const ModularChainSnapshot& b) noexcept {
    if (a.count != b.count) return true;
    for (uint8_t i = 0; i < a.count; ++i) {
      if (a.slots[i].uid != b.slots[i].uid || a.slots[i].type != b.slots[i].type ||
          a.slots[i].inst_idx != b.slots[i].inst_idx) {
        return true;
      }
    }
    return false;
  }

  static void move_plan_slot_local(ModularChainSnapshot& p, size_t from, size_t to) noexcept {
    if (from >= p.count || to >= p.count || from == to) return;
    ChainSlotState item = p.slots[from];
    if (from < to) {
      for (size_t i = from; i < to; ++i) p.slots[i] = p.slots[i + 1];
    } else {
      for (size_t i = from; i > to; --i) p.slots[i] = p.slots[i - 1];
    }
    p.slots[to] = item;
  }

  void ensure_slot_prepared_unlocked(ModuleType type, uint8_t idx) {
    if (idx >= kMaxFxSlots) idx = 0;
    auto init_fx = [this](auto& ptr) {
      if (!ptr) {
        using Elem = typename std::decay_t<decltype(ptr)>::element_type;
        ptr = std::make_unique<Elem>();
        ptr->prepare(sample_rate_);
      }
    };
    switch (type) {
      case ModuleType::kComp: init_fx(comp_[idx]); break;
      case ModuleType::kSwell: init_fx(swell_[idx]); break;
      case ModuleType::kDrive: init_fx(drive_[idx]); break;
      case ModuleType::kFuzz: init_fx(fuzz_[idx]); break;
      case ModuleType::kPhaser:
        init_fx(phaser_[idx]);
        phaser_[idx]->set_host_bpm(host_bpm_);
        break;
      case ModuleType::kChorus:
        init_fx(chorus_[idx]);
        chorus_[idx]->set_host_bpm(host_bpm_);
        break;
      case ModuleType::kFlanger:
        init_fx(flanger_[idx]);
        flanger_[idx]->set_host_bpm(host_bpm_);
        break;
      case ModuleType::kTremolo:
        init_fx(tremolo_[idx]);
        tremolo_[idx]->set_host_bpm(host_bpm_);
        break;
      case ModuleType::kRotary: init_fx(rotary_[idx]); break;
      case ModuleType::kOctaver: init_fx(octaver_[idx]); break;
      case ModuleType::kAutoWah: init_fx(wah_[idx]); break;
      case ModuleType::kDelay:
        init_fx(delay_[idx]);
        delay_[idx]->set_host_bpm(host_bpm_);
        break;
      case ModuleType::kReverb: init_fx(reverb_[idx]); break;
      case ModuleType::kEq: init_fx(eq_[idx]); break;
      case ModuleType::kUtility: init_fx(utility_[idx]); break;
      case ModuleType::kWidener: init_fx(widener_[idx]); break;
      case ModuleType::kTape: init_fx(tape_[idx]); break;
      case ModuleType::kSynth: init_fx(synth_[idx]); break;
      case ModuleType::kBassDriver: init_fx(bass_driver_[idx]); break;
      case ModuleType::kMultibandDrive: init_fx(mb_drive_[idx]); break;
      case ModuleType::kNamPedal: init_fx(nam_pedal_[idx]); break;
      case ModuleType::kExternalFx:
        if (!ext_fx_[idx]) {
          ext_fx_[idx] = std::make_unique<extfx::ExternalPluginSlot>();
          ext_fx_[idx]->prepare(sample_rate_, max_block_);
          ext_fx_[idx]->set_host_bpm(host_bpm_);
        }
        break;
      default: break;
    }
  }

  void sync_slot_to_dsp(const ChainSlotState& s) noexcept {
    const uint8_t inst = slot_inst(s);
    switch (s.type) {
      case ModuleType::kComp: {
        if (!comp_[inst]) break;
        auto& c = *comp_[inst];
        c.set_enabled(s.enabled);
        c.set_amount(s.params[slot_param::kCompAmount]);
        c.set_mix_pct(s.params[slot_param::kCompMix]);
        c.set_level_db(s.params[slot_param::kCompLevelDb]);
        c.set_attack_mode(static_cast<int>(std::floor(s.params[slot_param::kCompAttack] + 0.5)));
        c.set_model(static_cast<int>(std::floor(s.params[slot_param::kCompModel] + 0.5)));
        break;
      }
      case ModuleType::kSwell: {
        if (!swell_[inst]) break;
        auto& sw = *swell_[inst];
        sw.set_enabled(s.enabled);
        sw.set_mode(s.mode);
        sw.set_rise_ms(s.params[slot_param::kSwellRiseMs]);
        sw.set_sens_pct(s.params[slot_param::kSwellSens]);
        sw.set_release_ms(s.params[slot_param::kSwellReleaseMs]);
        sw.set_level_db(s.params[slot_param::kSwellLevelDb]);
        break;
      }
      case ModuleType::kDrive: {
        if (!drive_[inst]) break;
        auto& d = *drive_[inst];
        d.set_enabled(s.enabled);
        d.set_drive(s.params[slot_param::kDriveAmount]);
        d.set_tone(s.params[slot_param::kDriveTone]);
        d.set_level_db(s.params[slot_param::kDriveLevelDb]);
        d.set_attack(static_cast<int>(std::floor(s.params[slot_param::kDriveAttack] + 0.5)));
        d.set_bright_db(s.params[slot_param::kDriveBrightDb]);
        d.set_nam_tight_hz(s.params[slot_param::kDriveNamTightHz]);
        d.set_mode(s.mode);
        break;
      }
      case ModuleType::kFuzz: {
        if (!fuzz_[inst]) break;
        auto& f = *fuzz_[inst];
        f.set_enabled(s.enabled);
        f.set_mode(s.mode);
        f.set_sustain_pct(s.params[slot_param::kFuzzSustain]);
        f.set_tone_pct(s.params[slot_param::kFuzzTone]);
        f.set_bias_pct(s.params[slot_param::kFuzzBias]);
        f.set_level_db(s.params[slot_param::kFuzzLevelDb]);
        f.set_nam_mix_pct(s.params[slot_param::kFuzzNamMix]);
        f.set_mid_push(s.toggles[0]);
        break;
      }
      case ModuleType::kAmp: {
        amp_.set_enabled(s.enabled);
        amp_.set_gain(s.params[slot_param::kAmpGain]);
        amp_.set_bass(s.params[slot_param::kAmpBass]);
        amp_.set_mid(s.params[slot_param::kAmpMid]);
        amp_.set_treble(s.params[slot_param::kAmpTreble]);
        amp_.set_tight(s.params[slot_param::kAmpTight]);
        amp_.set_presence(s.params[slot_param::kAmpPresence]);
        amp_.set_master_db(s.params[slot_param::kAmpMasterDb]);
        break;
      }
      case ModuleType::kCab: {
        cab_.set_enabled(s.enabled);
        cab_.set_blend_pct(s.params[slot_param::kCabBlend]);
        cab_.set_low_cut_hz(s.params[slot_param::kCabLowCutHz]);
        cab_.set_hi_cut_hz(s.params[slot_param::kCabHiCutHz]);
        cab_.set_room_pct(s.params[slot_param::kCabRoom]);
        cab_.set_level_db(s.params[slot_param::kCabLevelDb]);
        cab_.set_align_enabled(s.toggles[0]);
        cab_.set_phase_b_invert(s.toggles[1]);
        cab_.set_cab_b_enabled(s.toggles[2]);
        break;
      }
      case ModuleType::kPhaser: {
        if (!phaser_[inst]) break;
        auto& p = *phaser_[inst];
        p.set_enabled(s.enabled);
        p.set_voicing(s.mode);
        p.set_stages_mode(s.seg);
        p.set_rate_hz(s.params[slot_param::kPhaserRateHz]);
        p.set_depth_pct(s.params[slot_param::kPhaserDepth]);
        p.set_feedback_pct(s.params[slot_param::kPhaserFeedback]);
        p.set_center_hz(s.params[slot_param::kPhaserCenterHz]);
        p.set_mix_pct(s.params[slot_param::kPhaserMix]);
        p.set_sync(s.toggles[0]);
        p.set_sync_div(static_cast<int>(std::floor(s.params[slot_param::kPhaserSyncDiv] + 0.5)));
        p.set_host_bpm(host_bpm_);
        break;
      }
      case ModuleType::kChorus: {
        if (!chorus_[inst]) break;
        auto& ch = *chorus_[inst];
        ch.set_enabled(s.enabled);
        ch.set_mode(s.mode);
        ch.set_rate_hz(s.params[slot_param::kChorusRateHz]);
        ch.set_depth_pct(s.params[slot_param::kChorusDepth]);
        ch.set_mix_pct(s.params[slot_param::kChorusMix]);
        ch.set_tone_pct(s.params[slot_param::kChorusTone]);
        ch.set_width_pct(s.params[slot_param::kChorusWidth]);
        ch.set_sync(s.toggles[0]);
        ch.set_sync_div(static_cast<int>(std::floor(s.params[slot_param::kChorusSyncDiv] + 0.5)));
        ch.set_host_bpm(host_bpm_);
        break;
      }
      case ModuleType::kFlanger: {
        if (!flanger_[inst]) break;
        auto& fl = *flanger_[inst];
        fl.set_enabled(s.enabled);
        fl.set_mode(s.mode);
        fl.set_rate_hz(s.params[slot_param::kFlangerRateHz]);
        fl.set_depth_pct(s.params[slot_param::kFlangerDepth]);
        fl.set_regen_pct(s.params[slot_param::kFlangerRegen]);
        fl.set_manual_ms(s.params[slot_param::kFlangerManual]);
        fl.set_mix_pct(s.params[slot_param::kFlangerMix]);
        fl.set_sync(s.toggles[0]);
        fl.set_invert(s.toggles[1]);
        fl.set_sync_div(static_cast<int>(std::floor(s.params[slot_param::kFlangerSyncDiv] + 0.5)));
        fl.set_host_bpm(host_bpm_);
        break;
      }
      case ModuleType::kTremolo: {
        if (!tremolo_[inst]) break;
        auto& tr = *tremolo_[inst];
        tr.set_enabled(s.enabled);
        tr.set_mode(s.mode);
        tr.set_rate_hz(s.params[slot_param::kTremoloRateHz]);
        tr.set_depth_pct(s.params[slot_param::kTremoloDepth]);
        tr.set_shape_pct(s.params[slot_param::kTremoloShape]);
        tr.set_level_db(s.params[slot_param::kTremoloLevelDb]);
        tr.set_sync(s.toggles[0]);
        tr.set_sync_div(static_cast<int>(std::floor(s.params[slot_param::kTremoloSyncDiv] + 0.5)));
        tr.set_host_bpm(host_bpm_);
        break;
      }
      case ModuleType::kRotary: {
        if (!rotary_[inst]) break;
        auto& rt = *rotary_[inst];
        rt.set_enabled(s.enabled);
        rt.set_mode(s.mode);
        rt.set_speed_hz(s.params[slot_param::kRotarySpeedHz]);
        rt.set_drive_pct(s.params[slot_param::kRotaryDrive]);
        rt.set_horn_pct(s.params[slot_param::kRotaryHorn]);
        rt.set_mix_pct(s.params[slot_param::kRotaryMix]);
        rt.set_fast(s.toggles[0]);
        rt.set_brake(s.toggles[1]);
        break;
      }
      case ModuleType::kOctaver: {
        if (!octaver_[inst]) break;
        auto& oc = *octaver_[inst];
        oc.set_enabled(s.enabled);
        oc.set_mode(s.seg);
        if (s.seg == 2) {
          oc.set_detune_cents(s.params[slot_param::kOctaverDry] * 0.30);
          oc.set_detune_spread_pct(s.params[slot_param::kOctaverSub1]);
          oc.set_tone_pct(s.params[slot_param::kOctaverTone]);
          oc.set_mix_pct(s.params[slot_param::kOctaverMix]);
        } else {
          oc.set_dry_pct(s.params[slot_param::kOctaverDry]);
          oc.set_sub1_pct(s.params[slot_param::kOctaverSub1]);
          oc.set_oct1_pct(s.params[slot_param::kOctaverOct1]);
          oc.set_tone_pct(s.params[slot_param::kOctaverTone]);
          oc.set_mix_pct(s.params[slot_param::kOctaverMix]);
        }
        break;
      }
      case ModuleType::kAutoWah: {
        if (!wah_[inst]) break;
        auto& w = *wah_[inst];
        w.set_enabled(s.enabled);
        w.set_mode(s.mode);
        w.set_sens_pct(s.params[slot_param::kWahSens]);
        w.set_freq_hz(s.params[slot_param::kWahFreqHz]);
        w.set_resonance_pct(s.params[slot_param::kWahResonance]);
        w.set_mix_pct(s.params[slot_param::kWahMix]);
        break;
      }
      case ModuleType::kDelay: {
        if (!delay_[inst]) break;
        auto& dl = *delay_[inst];
        dl.set_enabled(s.enabled);
        dl.set_mode(s.mode);
        dl.set_mix_pct(s.params[slot_param::kDelayMix]);
        dl.set_time_ms(s.params[slot_param::kDelayTimeMs]);
        dl.set_time_r_ms(s.params[slot_param::kDelayTimeRMs]);
        dl.set_feedback_pct(s.params[slot_param::kDelayFeedback]);
        dl.set_mod_pct(s.params[slot_param::kDelayMod]);
        dl.set_low_cut_hz(s.params[slot_param::kDelayLowCutHz]);
        dl.set_hi_cut_hz(s.params[slot_param::kDelayHiCutHz]);
        const int sync_div =
            s.toggles[0]
                ? std::clamp(static_cast<int>(std::floor(s.params[slot_param::kDelaySyncDiv] + 0.5)),
                             1, 14)
                : 0;
        const int sync_div_r =
            s.toggles[0]
                ? std::clamp(static_cast<int>(std::floor(s.params[slot_param::kDelaySyncDivR] + 0.5)),
                             1, 14)
                : 0;
        dl.set_sync(sync_div);
        dl.set_sync_r(sync_div_r);
        dl.set_ping_pong(s.toggles[1]);
        dl.set_duck(s.toggles[2]);
        dl.set_trails(true);
        dl.set_host_bpm(host_bpm_);
        break;
      }
      case ModuleType::kReverb: {
        if (!reverb_[inst]) break;
        auto& rv = *reverb_[inst];
        rv.set_enabled(s.enabled);
        rv.set_use_custom_ir(s.seg == 1);
        rv.set_mode(s.mode);
        rv.set_mix_pct(s.params[slot_param::kReverbMix]);
        rv.set_decay_sec(s.params[slot_param::kReverbDecaySec]);
        rv.set_size_pct(s.params[slot_param::kReverbSize]);
        rv.set_predelay_ms(s.params[slot_param::kReverbPreDelayMs]);
        rv.set_low_cut_hz(s.params[slot_param::kReverbLowCutHz]);
        rv.set_hi_cut_hz(s.params[slot_param::kReverbHiCutHz]);
        rv.set_damp_pct(s.params[slot_param::kReverbDamp]);
        rv.set_character_pct(s.params[slot_param::kReverbCharacter]);
        rv.set_freeze(s.toggles[0]);
        rv.set_duck(s.toggles[2]);
        rv.set_trails(true);
        break;
      }
      case ModuleType::kEq: {
        if (!eq_[inst]) break;
        auto& eq = *eq_[inst];
        eq.set_enabled(s.enabled);
        eq.set_channel_mode(s.seg);
        for (size_t b = 0; b < GraphicEq::kNumBands; ++b) {
          eq.set_band_db(b, s.params[b]);
          eq.set_mid_band_db(b, s.params[slot_param::kEqMidBand0 + b]);
          eq.set_side_band_db(b, s.params[slot_param::kEqSideBand0 + b]);
        }
        eq.set_level_db(s.params[slot_param::kEqLevelDb]);
        eq.set_chug_amount(s.params[slot_param::kEqChugAmount]);
        eq.set_notch(0, s.toggles[0], s.params[slot_param::kEqNotch0Freq], s.params[slot_param::kEqNotch0Cut], s.params[slot_param::kEqNotch0Q]);
        eq.set_notch(1, s.toggles[1], s.params[slot_param::kEqNotch1Freq], s.params[slot_param::kEqNotch1Cut], s.params[slot_param::kEqNotch1Q]);
        eq.set_notch(2, s.toggles[2], s.params[slot_param::kEqNotch2Freq], s.params[slot_param::kEqNotch2Cut], s.params[slot_param::kEqNotch2Q]);
        break;
      }
      case ModuleType::kUtility: {
        if (!utility_[inst]) break;
        auto& u = *utility_[inst];
        u.set_enabled(s.enabled);
        u.set_mode(s.mode);
        u.set_gain_db(s.params[slot_param::kUtilGainDb]);
        u.set_width_pct(s.params[slot_param::kUtilWidth]);
        u.set_low_cut_hz(s.params[slot_param::kUtilLowCutHz]);
        u.set_hi_cut_hz(s.params[slot_param::kUtilHiCutHz]);
        u.set_phase_invert(s.toggles[0]);
        u.set_mono(s.toggles[1]);
        break;
      }
      case ModuleType::kWidener: {
        if (!widener_[inst]) break;
        auto& wd = *widener_[inst];
        wd.set_enabled(s.enabled);
        wd.set_mode(s.mode);
        wd.set_width_pct(s.params[slot_param::kWidenerWidth]);
        wd.set_tone_pct(s.params[slot_param::kWidenerTone]);
        break;
      }
      case ModuleType::kTape: {
        if (!tape_[inst]) break;
        auto& tp = *tape_[inst];
        tp.set_enabled(s.enabled);
        tp.set_mode(s.mode);
        tp.set_drive_pct(s.params[slot_param::kTapeDrive]);
        tp.set_warble_pct(s.params[slot_param::kTapeWarble]);
        tp.set_tone_pct(s.params[slot_param::kTapeTone]);
        tp.set_wear_pct(s.params[slot_param::kTapeWear]);
        tp.set_mix_pct(s.params[slot_param::kTapeMix]);
        tp.set_stereo(s.toggles[0]);
        break;
      }
      case ModuleType::kSynth: {
        if (!synth_[inst]) break;
        auto& sy = *synth_[inst];
        sy.set_enabled(s.enabled);
        sy.set_mode(s.mode);
        sy.set_cutoff_hz(s.params[slot_param::kSynthCutoff]);
        sy.set_reso_pct(s.params[slot_param::kSynthReso]);
        sy.set_env_pct(s.params[slot_param::kSynthEnv]);
        sy.set_glide_pct(s.params[slot_param::kSynthGlide]);
        sy.set_sub_pct(s.params[slot_param::kSynthSub]);
        sy.set_mix_pct(s.params[slot_param::kSynthMix]);
        sy.set_unison(s.toggles[0]);
        break;
      }
      case ModuleType::kBassDriver: {
        if (!bass_driver_[inst]) break;
        auto& bd = *bass_driver_[inst];
        bd.set_enabled(s.enabled);
        bd.set_drive_pct(s.params[slot_param::kBassDriverDrive]);
        bd.set_bass_pct(s.params[slot_param::kBassDriverBass]);
        bd.set_treble_pct(s.params[slot_param::kBassDriverTreble]);
        bd.set_presence_pct(s.params[slot_param::kBassDriverPresence]);
        bd.set_blend_pct(s.params[slot_param::kBassDriverBlend]);
        bd.set_level_pct(s.params[slot_param::kBassDriverLevel]);
        bd.set_input_db(s.params[slot_param::kBassDriverInputDb]);
        bd.set_output_db(s.params[slot_param::kBassDriverOutputDb]);
        break;
      }
      case ModuleType::kMultibandDrive: {
        if (!mb_drive_[inst]) break;
        auto& mb = *mb_drive_[inst];
        mb.set_enabled(s.enabled);
        mb.set_num_bands(std::clamp(s.seg, 0, 2) + 1);
        mb.set_xover1_hz(s.params[slot_param::kMbDriveXover1Hz]);
        mb.set_xover2_hz(s.params[slot_param::kMbDriveXover2Hz]);
        mb.set_band_drive(0, s.params[slot_param::kMbDriveB1Drive]);
        mb.set_band_mode(0, static_cast<int>(std::floor(s.params[slot_param::kMbDriveB1Mode] + 0.5)));
        mb.set_band_bias(0, s.params[slot_param::kMbDriveB1Bias]);
        mb.set_band_output_db(0, s.params[slot_param::kMbDriveB1OutDb]);
        mb.set_band_mix_pct(0, s.params[slot_param::kMbDriveB1Mix]);
        mb.set_band_drive(1, s.params[slot_param::kMbDriveB2Drive]);
        mb.set_band_mode(1, static_cast<int>(std::floor(s.params[slot_param::kMbDriveB2Mode] + 0.5)));
        mb.set_band_bias(1, s.params[slot_param::kMbDriveB2Bias]);
        mb.set_band_output_db(1, s.params[slot_param::kMbDriveB2OutDb]);
        mb.set_band_mix_pct(1, s.params[slot_param::kMbDriveB2Mix]);
        mb.set_band_drive(2, s.params[slot_param::kMbDriveB3Drive]);
        mb.set_band_mode(2, static_cast<int>(std::floor(s.params[slot_param::kMbDriveB3Mode] + 0.5)));
        mb.set_band_bias(2, s.params[slot_param::kMbDriveB3Bias]);
        mb.set_band_output_db(2, s.params[slot_param::kMbDriveB3OutDb]);
        mb.set_band_mix_pct(2, s.params[slot_param::kMbDriveB3Mix]);
        mb.set_safe_mode(s.toggles[0]);
        mb.set_master_output_db(s.params[slot_param::kMbDriveMasterOutDb]);
        mb.set_master_mix_pct(s.params[slot_param::kMbDriveMasterMix]);
        break;
      }
      case ModuleType::kNamPedal: {
        if (!nam_pedal_[inst]) break;
        auto& np = *nam_pedal_[inst];
        np.set_enabled(s.enabled);
        np.set_input_db(s.params[slot_param::kNamPedalInputDb]);
        np.set_bass_db(s.params[slot_param::kNamPedalBassDb]);
        np.set_treble_db(s.params[slot_param::kNamPedalTrebleDb]);
        np.set_mix_pct(s.params[slot_param::kNamPedalMixPct]);
        np.set_level_db(s.params[slot_param::kNamPedalLevelDb]);
        np.set_normalize(s.toggles[0]);
        np.set_phase_invert(s.toggles[1]);
        break;
      }
      case ModuleType::kExternalFx: {
        if (!ext_fx_[inst]) break;
        auto& ef = *ext_fx_[inst];
        ef.set_enabled(s.enabled);
        ef.set_input_db(s.params[slot_param::kExtFxInputDb]);
        ef.set_mix_pct(s.params[slot_param::kExtFxMixPct]);
        ef.set_output_db(s.params[slot_param::kExtFxOutputDb]);
        ef.set_phase_invert(s.toggles[0]);
        ef.set_host_bpm(host_bpm_);
        break;
      }
      default:
        break;
    }
  }

  void sync_all_active_slots_to_dsp(bool snap) noexcept {
    const ModularChainSnapshot& plan = plans_[rt_idx_];
    for (uint8_t i = 0; i < plan.count && i < kMaxChainItems; ++i) {
      sync_slot_to_dsp(plan.slots[i]);
      if (snap) {
        snap_slot(plan.slots[i]);
      }
    }
    if (eq_[0]) {
      const int eq_idx = plan.find_first_index(ModuleType::kEq);
      const int cab_idx = plan.find_first_index(ModuleType::kCab);
      if (eq_idx >= 0 && cab_idx >= 0) {
        eq_[0]->set_post_fx(eq_idx > cab_idx);
      }
    }
  }

  void snap_slot(const ChainSlotState& s) noexcept {
    const uint8_t inst = slot_inst(s);
    switch (s.type) {
      case ModuleType::kComp: if (comp_[inst]) comp_[inst]->snap_targets(); break;
      case ModuleType::kSwell: if (swell_[inst]) swell_[inst]->snap_targets(); break;
      case ModuleType::kDrive: if (drive_[inst]) drive_[inst]->snap_targets(); break;
      case ModuleType::kFuzz: if (fuzz_[inst]) fuzz_[inst]->snap_targets(); break;
      case ModuleType::kAmp: amp_.snap_targets(); break;
      case ModuleType::kCab: cab_.snap_targets(); break;
      case ModuleType::kPhaser: if (phaser_[inst]) phaser_[inst]->snap_targets(); break;
      case ModuleType::kChorus: if (chorus_[inst]) chorus_[inst]->snap_targets(); break;
      case ModuleType::kFlanger: if (flanger_[inst]) flanger_[inst]->snap_targets(); break;
      case ModuleType::kTremolo: if (tremolo_[inst]) tremolo_[inst]->snap_targets(); break;
      case ModuleType::kRotary: if (rotary_[inst]) rotary_[inst]->snap_targets(); break;
      case ModuleType::kOctaver: if (octaver_[inst]) octaver_[inst]->snap_targets(); break;
      case ModuleType::kAutoWah: if (wah_[inst]) wah_[inst]->snap_targets(); break;
      case ModuleType::kDelay: if (delay_[inst]) delay_[inst]->snap_targets(); break;
      case ModuleType::kReverb: if (reverb_[inst]) reverb_[inst]->snap_targets(); break;
      case ModuleType::kEq: if (eq_[inst]) eq_[inst]->snap_targets(); break;
      case ModuleType::kUtility: if (utility_[inst]) utility_[inst]->snap_targets(); break;
      case ModuleType::kWidener: if (widener_[inst]) widener_[inst]->snap_targets(); break;
      case ModuleType::kTape: if (tape_[inst]) tape_[inst]->snap_targets(); break;
      case ModuleType::kSynth: if (synth_[inst]) synth_[inst]->snap_targets(); break;
      case ModuleType::kBassDriver: if (bass_driver_[inst]) bass_driver_[inst]->snap_targets(); break;
      case ModuleType::kMultibandDrive: if (mb_drive_[inst]) mb_drive_[inst]->snap_targets(); break;
      case ModuleType::kNamPedal: if (nam_pedal_[inst]) nam_pedal_[inst]->snap_targets(); break;
      case ModuleType::kExternalFx: if (ext_fx_[inst]) ext_fx_[inst]->snap_targets(); break;
      default: break;
    }
  }

  void process_slot_with_parallel(const ChainSlotState& s,
                                  float* wet_l,
                                  float* wet_r,
                                  uint32_t chunk,
                                  bool& have_parallel_pre) noexcept {
    if (s.type == ModuleType::kDelay) {
      const uint8_t inst = slot_inst(s);
      const bool delay_active = s.enabled || (delay_[inst] && !delay_[inst]->is_sleeping());
      if (delay_active) {
        std::memcpy(parallel_pre_l_.data(), wet_l, chunk * sizeof(float));
        std::memcpy(parallel_pre_r_.data(), wet_r, chunk * sizeof(float));
        have_parallel_pre = true;
      }
      process_slot(s, wet_l, wet_r, chunk);
      return;
    }
    if (s.type == ModuleType::kReverb && s.toggles[1] && have_parallel_pre) {
      sync_slot_to_dsp(s);
      const uint8_t inst = slot_inst(s);
      if (reverb_[inst]) {
        reverb_[inst]->process(parallel_pre_l_.data(), parallel_pre_r_.data(), wet_l, wet_r,
                               chunk, /*parallel_add=*/true);
      }
      return;
    }
    if (s.enabled) {
      have_parallel_pre = false;
    }
    process_slot(s, wet_l, wet_r, chunk);
  }

  void process_slot(const ChainSlotState& s, float* wet_l, float* wet_r, uint32_t chunk) noexcept {
    sync_slot_to_dsp(s);
    const uint8_t inst = slot_inst(s);
    switch (s.type) {
      case ModuleType::kComp: if (comp_[inst]) comp_[inst]->process(wet_l, wet_r, wet_l, wet_r, chunk); break;
      case ModuleType::kSwell: if (swell_[inst]) swell_[inst]->process(wet_l, wet_r, wet_l, wet_r, chunk); break;
      case ModuleType::kDrive: if (drive_[inst]) drive_[inst]->process(wet_l, wet_r, wet_l, wet_r, chunk); break;
      case ModuleType::kFuzz: if (fuzz_[inst]) fuzz_[inst]->process(wet_l, wet_r, wet_l, wet_r, chunk); break;
      case ModuleType::kAmp: amp_.process(wet_l, wet_r, wet_l, wet_r, chunk); break;
      case ModuleType::kCab: cab_.process(wet_l, wet_r, wet_l, wet_r, chunk); break;
      case ModuleType::kPhaser: if (phaser_[inst]) phaser_[inst]->process(wet_l, wet_r, wet_l, wet_r, chunk); break;
      case ModuleType::kChorus: if (chorus_[inst]) chorus_[inst]->process(wet_l, wet_r, wet_l, wet_r, chunk); break;
      case ModuleType::kFlanger: if (flanger_[inst]) flanger_[inst]->process(wet_l, wet_r, wet_l, wet_r, chunk); break;
      case ModuleType::kTremolo: if (tremolo_[inst]) tremolo_[inst]->process(wet_l, wet_r, wet_l, wet_r, chunk); break;
      case ModuleType::kRotary: if (rotary_[inst]) rotary_[inst]->process(wet_l, wet_r, wet_l, wet_r, chunk); break;
      case ModuleType::kOctaver: if (octaver_[inst]) octaver_[inst]->process(wet_l, wet_r, wet_l, wet_r, chunk); break;
      case ModuleType::kAutoWah: if (wah_[inst]) wah_[inst]->process(wet_l, wet_r, wet_l, wet_r, chunk); break;
      case ModuleType::kDelay:
        if (delay_[inst]) delay_[inst]->process(wet_l, wet_r, wet_l, wet_r, chunk);
        break;
      case ModuleType::kReverb:
        if (reverb_[inst]) reverb_[inst]->process(wet_l, wet_r, wet_l, wet_r, chunk);
        break;
      case ModuleType::kEq: if (eq_[inst]) eq_[inst]->process(wet_l, wet_r, wet_l, wet_r, chunk); break;
      case ModuleType::kUtility: if (utility_[inst]) utility_[inst]->process(wet_l, wet_r, wet_l, wet_r, chunk); break;
      case ModuleType::kWidener: if (widener_[inst]) widener_[inst]->process(wet_l, wet_r, wet_l, wet_r, chunk); break;
      case ModuleType::kTape: if (tape_[inst]) tape_[inst]->process(wet_l, wet_r, wet_l, wet_r, chunk); break;
      case ModuleType::kSynth: if (synth_[inst]) synth_[inst]->process(wet_l, wet_r, wet_l, wet_r, chunk); break;
      case ModuleType::kBassDriver: if (bass_driver_[inst]) bass_driver_[inst]->process(wet_l, wet_r, wet_l, wet_r, chunk); break;
      case ModuleType::kMultibandDrive: if (mb_drive_[inst]) mb_drive_[inst]->process(wet_l, wet_r, wet_l, wet_r, chunk); break;
      case ModuleType::kNamPedal: if (nam_pedal_[inst]) nam_pedal_[inst]->process(wet_l, wet_r, wet_l, wet_r, chunk); break;
      case ModuleType::kExternalFx: if (ext_fx_[inst]) ext_fx_[inst]->process(wet_l, wet_r, chunk); break;
      default: break;
    }
  }

  double sample_rate_ = 48000.0;
  uint32_t max_block_ = 512;
  double host_bpm_ = 120.0;

  std::mutex write_mutex_;
  std::array<ModularChainSnapshot, 4> plans_{};
  std::atomic<uint8_t> published_idx_{0};
  std::atomic<uint8_t> active_rt_idx_{0};
  std::atomic<bool> cpu_profile_enabled_{false};
  std::array<std::atomic<float>, kMaxChainItems> slot_cpu_pct_{};
  uint8_t rt_idx_ = 0;

  uint32_t xfade_total_smp_ = 240;
  uint32_t xfade_pos_ = 240;
  float xfade_hold_l_ = 0.0f;
  float xfade_hold_r_ = 0.0f;
  float last_out_l_ = 0.0f;
  float last_out_r_ = 0.0f;
  bool has_processed_once_ = false;
  std::array<float, kChunkSize> parallel_pre_l_{};
  std::array<float, kChunkSize> parallel_pre_r_{};

  std::array<uint8_t, 4> prepared_{};

  NamAmp amp_;
  DualCab cab_;
  std::array<std::unique_ptr<GuitarComp>, kMaxFxSlots> comp_{};
  std::array<std::unique_ptr<AutoSwell>, kMaxFxSlots> swell_{};
  std::array<std::unique_ptr<TightDrive>, kMaxFxSlots> drive_{};
  std::array<std::unique_ptr<Fuzz>, kMaxFxSlots> fuzz_{};
  std::array<std::unique_ptr<Phaser>, kMaxFxSlots> phaser_{};
  std::array<std::unique_ptr<Chorus>, kMaxFxSlots> chorus_{};
  std::array<std::unique_ptr<Flanger>, kMaxFxSlots> flanger_{};
  std::array<std::unique_ptr<Tremolo>, kMaxFxSlots> tremolo_{};
  std::array<std::unique_ptr<Rotary>, kMaxFxSlots> rotary_{};
  std::array<std::unique_ptr<Octaver>, kMaxFxSlots> octaver_{};
  std::array<std::unique_ptr<AutoWah>, kMaxFxSlots> wah_{};
  std::array<std::unique_ptr<GraphicEq>, kMaxFxSlots> eq_{};
  std::array<std::unique_ptr<Utility>, kMaxFxSlots> utility_{};
  std::array<std::unique_ptr<StereoWidener>, kMaxFxSlots> widener_{};
  std::array<std::unique_ptr<TapeLofi>, kMaxFxSlots> tape_{};
  std::array<std::unique_ptr<GuitarSynth>, kMaxFxSlots> synth_{};
  std::array<std::unique_ptr<BassDriver>, kMaxFxSlots> bass_driver_{};
  std::array<std::unique_ptr<MultibandDrive>, kMaxFxSlots> mb_drive_{};
  std::array<std::unique_ptr<NamPedal>, kMaxFxSlots> nam_pedal_{};
  std::array<std::unique_ptr<StereoDelay>, kMaxFxSlots> delay_{};
  std::array<std::unique_ptr<SpaceVerb>, kMaxFxSlots> reverb_{};
  std::array<std::unique_ptr<extfx::ExternalPluginSlot>, kMaxFxSlots> ext_fx_{};
};

}  // namespace rt_amp::dsp
