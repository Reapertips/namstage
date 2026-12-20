#pragma once

#include "dsp/Doubler.h"
#include "dsp/DualCab.h"
#include "dsp/DualChainMixer.h"
#include "dsp/Gate.h"
#include "dsp/GraphicEq.h"
#include "dsp/GuitarComp.h"
#include "dsp/LooperEngine.h"
#include "dsp/Metronome.h"
#include "dsp/ModularChain.h"
#include "dsp/NamAmp.h"
#include "dsp/SpaceVerb.h"
#include "dsp/StereoDelay.h"
#include "dsp/TightDrive.h"
#include "dsp/Transpose.h"
#include "dsp/Tuner.h"
#include "plugin/rt_amp_ids.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <filesystem>

namespace rt_amp::dsp {

// Complete RT Amp modular stereo/auto-mono DSP engine:
// Input Trim (+ Meter) -> Tuner -> Gate (detect) -> [Modular Pre/Core(Amp|Cab + 4-Cable Gate)/Post FX] -> Output Trim (+ Meter).
class DspChain {
 public:
  static constexpr uint32_t kChunkSize = 256;

  void prepare(double sample_rate, uint32_t max_block) {
    sample_rate_ = std::max(8000.0, sample_rate);
    gate_.prepare(sample_rate_);
    tuner_.prepare(sample_rate_);
    transpose_.prepare(sample_rate_);
    doubler_.prepare(sample_rate_);
    metronome_.prepare(sample_rate_);
    looper_metronome_.prepare(sample_rate_);
    chain_.prepare(sample_rate_, max_block);
    chain_b_.prepare(sample_rate_, max_block);
    dual_mixer_.prepare(sample_rate_);

    bypass_smoother_.set_tau(0.005, sample_rate_);
    in_gain_smoother_.set_tau(0.005, sample_rate_);
    out_gain_smoother_.set_tau(0.005, sample_rate_);
    tuner_mute_smoother_.set_tau(0.005, sample_rate_);
    out_mute_smoother_.set_tau(0.005, sample_rate_);
    out_dim_smoother_.set_tau(0.005, sample_rate_);
    meter_rel_ = std::exp(-1.0 / std::max(1.0, 0.100 * sample_rate_));

    snap_targets();
    reset();
    reset_input_coach();
  }

  void snap_targets() noexcept {
    bypass_smoother_.snap(bypassed_ ? 1.0 : 0.0);
    in_gain_smoother_.snap(db_to_linear(in_gain_db_));
    out_gain_smoother_.snap(db_to_linear(out_gain_db_));
    tuner_mute_smoother_.snap((tuner_.is_enabled() && tuner_.is_muted()) ? 0.0 : 1.0);
    out_mute_smoother_.snap(output_mute_.load(std::memory_order_acquire) ? 0.0 : 1.0);
    out_dim_smoother_.snap(output_dim_12db_ ? db_to_linear(-12.0) : 1.0);
    gate_.snap_targets();
    transpose_.snap_targets();
    doubler_.snap_targets();
    chain_.snap_targets();
    chain_b_.snap_targets();
    dual_mixer_.snap_targets();
  }

  void reset() noexcept {
    gate_.reset();
    tuner_.reset();
    transpose_.reset();
    doubler_.reset();
    metronome_.reset();
    if (!(looper_ != nullptr && looper_->is_running_rt())) {
      looper_metronome_.reset();
    }
    chain_.reset();
    chain_b_.reset();
    dual_mixer_.reset();
    in_peak_l_.store(0.0f, std::memory_order_relaxed);
    in_peak_r_.store(0.0f, std::memory_order_relaxed);
    out_peak_l_.store(0.0f, std::memory_order_relaxed);
    out_peak_r_.store(0.0f, std::memory_order_relaxed);
    feedback_hot_samples_ = 0u;
    feedback_ceil_samples_ = 0u;
  }

  void set_host_bpm(double bpm) noexcept {
    chain_.set_host_bpm(bpm);
    chain_b_.set_host_bpm(bpm);
  }
  void set_looper(LooperEngine* looper) noexcept {
    looper_ = looper;
    prev_looper_count_in_ = false;
  }
  void set_output_mono_check(bool mono) noexcept { output_mono_check_ = mono; }
  bool output_mono_check() const noexcept { return output_mono_check_; }
  void set_output_dim_12db(bool dim) noexcept { output_dim_12db_ = dim; }
  bool output_dim_12db() const noexcept { return output_dim_12db_; }
  void set_output_mute(bool muted) noexcept {
    output_mute_.store(muted, std::memory_order_release);
    if (!muted) {
      feedback_muted_.store(false, std::memory_order_release);
      feedback_cooldown_samples_.store(
          static_cast<uint32_t>(std::max(1.0, sample_rate_ * 1.5)), std::memory_order_release);
    }
  }
  bool output_mute() const noexcept { return output_mute_.load(std::memory_order_acquire); }
  void trigger_panic() noexcept {
    pending_panic_flush_.store(true, std::memory_order_release);
  }
  bool feedback_muted() const noexcept { return feedback_muted_.load(std::memory_order_acquire); }
  void set_feedback_risk(bool risk) noexcept {
    feedback_risk_.store(risk, std::memory_order_relaxed);
  }
  bool feedback_risk() const noexcept { return feedback_risk_.load(std::memory_order_relaxed); }
  void set_offline_render(bool offline) noexcept {
    offline_render_.store(offline, std::memory_order_relaxed);
  }
  bool offline_render() const noexcept { return offline_render_.load(std::memory_order_relaxed); }

  void publish_chain_plan(const ModularChainSnapshot& plan) { chain_.publish_plan(plan); }
  void pull_published_plan_no_xfade() noexcept { chain_.pull_published_plan_no_xfade(); }
  ModularChainSnapshot current_chain_plan() const noexcept { return chain_.current_rt_plan(); }
  ModularChain& modular_chain() noexcept { return chain_; }

  void publish_chain_b_plan(const ModularChainSnapshot& plan) { chain_b_.publish_plan(plan); }
  void pull_published_plan_b_no_xfade() noexcept { chain_b_.pull_published_plan_no_xfade(); }
  ModularChainSnapshot current_chain_b_plan() const noexcept { return chain_b_.current_rt_plan(); }
  ModularChain& modular_chain_b() noexcept { return chain_b_; }
  void set_cpu_profile_enabled(bool enabled) noexcept {
    chain_.set_cpu_profile_enabled(enabled);
    chain_b_.set_cpu_profile_enabled(enabled);
  }
  void reset_cpu_stats() noexcept {
    chain_.reset_cpu_stats();
    chain_b_.reset_cpu_stats();
  }
  float slot_cpu_pct(bool chain_b, uint8_t idx) const noexcept {
    return chain_b ? chain_b_.slot_cpu_pct(idx) : chain_.slot_cpu_pct(idx);
  }
  DualChainMixer& dual_mixer() noexcept { return dual_mixer_; }
  const DualChainMixer& dual_mixer() const noexcept { return dual_mixer_; }
  bool dual_enabled() const noexcept { return dual_enabled_; }
  int dual_split_mode() const noexcept { return dual_split_mode_; }

  void set_param(clap_id param_id, double value) noexcept {
    switch (param_id) {
      case kParamBypass:
        bypassed_ = (value >= 0.5);
        return;
      case kParamInputGainDb:
        in_gain_db_ = std::clamp(value, kInputGainMinDb, kInputGainMaxDb);
        return;
      case kParamOutGainDb:
        out_gain_db_ = std::clamp(value, kOutGainMinDb, kOutGainMaxDb);
        return;
      case kParamGateEnable:
        gate_.set_enabled(value >= 0.5);
        return;
      case kParamGateThresholdDb:
        gate_.set_threshold_db(value);
        return;
      case kParamGateReleaseMs:
        gate_.set_release_ms(value);
        return;
      case kParamGateRangeDb:
        gate_.set_range_db(value);
        return;
      case kParamGateResponse:
        gate_.set_tight(value >= 0.5);
        return;
      case kParamTransposeSt:
        transpose_.set_semitones(static_cast<int>(std::lround(std::clamp(value, -12.0, 12.0))));
        return;
      case kParamInputMode:
        input_mode_stereo_ = (value >= 0.5);
        gate_.set_stereo_link(input_mode_stereo_);
        return;
      case kParamDoublerOn:
        doubler_.set_enabled(value >= 0.5);
        return;
      case kParamDoublerSpreadMs:
        doubler_.set_spread_ms(value);
        return;
      case kParamDualEnable:
        dual_enabled_ = (value >= 0.5);
        if (!dual_enabled_) {
          dual_mixer_.clear_peaks();
        }
        return;
      case kParamDualSplitMode:
        dual_split_mode_ = std::clamp(static_cast<int>(std::lround(value)), 0, 3);
        return;
      case kParamMixALevelDb:
        dual_mixer_.set_level_a_db(value);
        return;
      case kParamMixAPan:
        dual_mixer_.set_pan_a(value);
        return;
      case kParamMixADelayMs:
        dual_mixer_.set_delay_a_ms(value);
        return;
      case kParamMixAPhase:
        dual_mixer_.set_phase_a_invert(value >= 0.5);
        return;
      case kParamMixAMute:
        dual_mixer_.set_mute_a(value >= 0.5);
        return;
      case kParamMixASolo:
        dual_mixer_.set_solo_a(value >= 0.5);
        return;
      case kParamMixBLevelDb:
        dual_mixer_.set_level_b_db(value);
        return;
      case kParamMixBPan:
        dual_mixer_.set_pan_b(value);
        return;
      case kParamMixBDelayMs:
        dual_mixer_.set_delay_b_ms(value);
        return;
      case kParamMixBPhase:
        dual_mixer_.set_phase_b_invert(value >= 0.5);
        return;
      case kParamMixBMute:
        dual_mixer_.set_mute_b(value >= 0.5);
        return;
      case kParamMixBSolo:
        dual_mixer_.set_solo_b(value >= 0.5);
        return;
      case kParamMixFaderLink:
        mix_fader_link_ = (value >= 0.5);
        return;
      case kParamMixMonoCheck:
        dual_mixer_.set_mono_check(value >= 0.5);
        return;
      case kParamMixBlend:
        dual_mixer_.set_blend_pct(value);
        return;
      default:
        chain_.set_legacy_param_rt(param_id, value);
        return;
    }
  }

  // Off-audio-thread asset loaders
  bool load_comp_nam_file(const std::filesystem::path& path, size_t inst = 0) {
    chain_.ensure_slot_prepared(ModuleType::kComp, inst);
    return chain_.comp(inst).load_custom_nam(path);
  }
  bool load_drive_nam_file(const std::filesystem::path& path, size_t inst = 0) {
    chain_.ensure_slot_prepared(ModuleType::kDrive, inst);
    return chain_.drive(inst).load_custom_nam(path);
  }
  bool load_drive_embedded(size_t factory_drive_idx, size_t inst = 0) {
    chain_.ensure_slot_prepared(ModuleType::kDrive, inst);
    return chain_.drive(inst).load_factory_nam(factory_drive_idx);
  }
  bool load_fuzz_nam_file(const std::filesystem::path& path, size_t inst = 0) {
    chain_.ensure_slot_prepared(ModuleType::kFuzz, inst);
    return chain_.fuzz(inst).load_custom_nam(path);
  }
  bool load_fuzz_embedded(size_t factory_fuzz_idx, size_t inst = 0) {
    chain_.ensure_slot_prepared(ModuleType::kFuzz, inst);
    return chain_.fuzz(inst).load_factory_nam(factory_fuzz_idx);
  }
  bool load_nam_pedal_file(const std::filesystem::path& path, size_t inst = 0) {
    chain_.ensure_slot_prepared(ModuleType::kNamPedal, inst);
    return chain_.nam_pedal(inst).load_custom_nam(path);
  }
  bool load_nam_file(const std::filesystem::path& path) {
    return chain_.amp().load_model_from_file(path);
  }
  bool load_nam_embedded(size_t factory_amp_idx) {
    return chain_.amp().load_model_from_embedded(factory_amp_idx);
  }
  bool load_cab_a_file(const std::filesystem::path& path) { return chain_.cab().load_ir_a_file(path); }
  bool load_cab_a_embedded(size_t factory_ir_idx) {
    return chain_.cab().load_ir_a_embedded(factory_ir_idx);
  }
  bool load_cab_b_file(const std::filesystem::path& path) { return chain_.cab().load_ir_b_file(path); }
  bool load_cab_b_embedded(size_t factory_ir_idx) {
    return chain_.cab().load_ir_b_embedded(factory_ir_idx);
  }
  bool load_cab_a_embedded_nam(uint32_t blob_nam_idx) {
    return chain_.cab().load_ir_a_embedded_nam(blob_nam_idx);
  }
  bool load_cab_b_embedded_nam(uint32_t blob_nam_idx) {
    return chain_.cab().load_ir_b_embedded_nam(blob_nam_idx);
  }
  bool load_reverb_ir_file(const std::filesystem::path& path, size_t inst = 0) {
    chain_.ensure_slot_prepared(ModuleType::kReverb, inst);
    return chain_.reverb(inst).load_custom_ir_file(path);
  }

  // Off-audio-thread Chain B asset loaders
  bool load_chain_b_comp_nam_file(const std::filesystem::path& path, size_t inst = 0) {
    chain_b_.ensure_slot_prepared(ModuleType::kComp, inst);
    return chain_b_.comp(inst).load_custom_nam(path);
  }
  bool load_chain_b_drive_nam_file(const std::filesystem::path& path, size_t inst = 0) {
    chain_b_.ensure_slot_prepared(ModuleType::kDrive, inst);
    return chain_b_.drive(inst).load_custom_nam(path);
  }
  bool load_chain_b_drive_embedded(size_t factory_drive_idx, size_t inst = 0) {
    chain_b_.ensure_slot_prepared(ModuleType::kDrive, inst);
    return chain_b_.drive(inst).load_factory_nam(factory_drive_idx);
  }
  bool load_chain_b_fuzz_nam_file(const std::filesystem::path& path, size_t inst = 0) {
    chain_b_.ensure_slot_prepared(ModuleType::kFuzz, inst);
    return chain_b_.fuzz(inst).load_custom_nam(path);
  }
  bool load_chain_b_fuzz_embedded(size_t factory_fuzz_idx, size_t inst = 0) {
    chain_b_.ensure_slot_prepared(ModuleType::kFuzz, inst);
    return chain_b_.fuzz(inst).load_factory_nam(factory_fuzz_idx);
  }
  bool load_chain_b_nam_pedal_file(const std::filesystem::path& path, size_t inst = 0) {
    chain_b_.ensure_slot_prepared(ModuleType::kNamPedal, inst);
    return chain_b_.nam_pedal(inst).load_custom_nam(path);
  }
  bool load_chain_b_nam_file(const std::filesystem::path& path) {
    return chain_b_.amp().load_model_from_file(path);
  }
  bool load_chain_b_nam_embedded(size_t factory_amp_idx) {
    return chain_b_.amp().load_model_from_embedded(factory_amp_idx);
  }
  bool load_chain_b_cab_a_file(const std::filesystem::path& path) {
    return chain_b_.cab().load_ir_a_file(path);
  }
  bool load_chain_b_cab_a_embedded(size_t factory_ir_idx) {
    return chain_b_.cab().load_ir_a_embedded(factory_ir_idx);
  }
  bool load_chain_b_cab_b_file(const std::filesystem::path& path) {
    return chain_b_.cab().load_ir_b_file(path);
  }
  bool load_chain_b_cab_b_embedded(size_t factory_ir_idx) {
    return chain_b_.cab().load_ir_b_embedded(factory_ir_idx);
  }
  bool load_chain_b_reverb_ir_file(const std::filesystem::path& path, size_t inst = 0) {
    chain_b_.ensure_slot_prepared(ModuleType::kReverb, inst);
    return chain_b_.reverb(inst).load_custom_ir_file(path);
  }

  void commit_pending_assets() {
    chain_.commit_pending_assets();
    chain_b_.commit_pending_assets();
  }
  void promote_pending_rt_instant() noexcept {
    chain_.promote_pending_rt_instant();
    chain_b_.promote_pending_rt_instant();
  }

  void clear_comp_nam(size_t inst = 0) { chain_.comp(inst).clear_custom_nam(); }
  void clear_drive_nam(size_t inst = 0) { chain_.drive(inst).clear_custom_nam(); }
  void clear_drive_embedded(size_t inst = 0) { chain_.drive(inst).clear_factory_nam(); }
  void clear_fuzz_nam(size_t inst = 0) { chain_.fuzz(inst).clear_custom_nam(); }
  void clear_fuzz_embedded(size_t inst = 0) { chain_.fuzz(inst).clear_factory_nam(); }
  void clear_nam_pedal(size_t inst = 0) { chain_.nam_pedal(inst).clear_custom_nam(); }
  void clear_nam() { chain_.amp().clear_model(); }
  void clear_cab_a() { chain_.cab().clear_ir_a(); }
  void clear_cab_b() { chain_.cab().clear_ir_b(); }
  void set_cab_b_enabled(bool enabled) noexcept { chain_.set_cab_b_enabled(enabled); }
  void clear_reverb_ir(size_t inst = 0) { chain_.reverb(inst).clear_custom_ir(); }

  void clear_chain_b_comp_nam(size_t inst = 0) { chain_b_.comp(inst).clear_custom_nam(); }
  void clear_chain_b_drive_nam(size_t inst = 0) { chain_b_.drive(inst).clear_custom_nam(); }
  void clear_chain_b_drive_embedded(size_t inst = 0) { chain_b_.drive(inst).clear_factory_nam(); }
  void clear_chain_b_fuzz_nam(size_t inst = 0) { chain_b_.fuzz(inst).clear_custom_nam(); }
  void clear_chain_b_fuzz_embedded(size_t inst = 0) { chain_b_.fuzz(inst).clear_factory_nam(); }
  void clear_chain_b_nam_pedal(size_t inst = 0) { chain_b_.nam_pedal(inst).clear_custom_nam(); }
  void clear_chain_b_nam() { chain_b_.amp().clear_model(); }
  void clear_chain_b_cab_a() { chain_b_.cab().clear_ir_a(); }
  void clear_chain_b_cab_b() { chain_b_.cab().clear_ir_b(); }
  void set_chain_b_cab_b_enabled(bool enabled) noexcept { chain_b_.set_cab_b_enabled(enabled); }
  void clear_chain_b_reverb_ir(size_t inst = 0) { chain_b_.reverb(inst).clear_custom_ir(); }

  float gate_gr_linear() const noexcept { return gate_.gr_meter_linear(); }
  float gate_gr_db() const noexcept {
    const float lin = std::clamp(gate_.gr_meter_linear(), 1.0e-4f, 1.0f);
    return std::clamp(-20.0f * std::log10(lin), 0.0f, 48.0f);
  }
  float swell_env_norm(size_t inst = 0) const noexcept { return chain_.swell(inst).env_norm(); }
  float swell_thresh_norm(size_t inst = 0) const noexcept { return chain_.swell(inst).thresh_norm(); }
  bool swell_is_open(size_t inst = 0) const noexcept { return chain_.swell(inst).is_open(); }
  float wah_sweep_norm(size_t inst = 0) const noexcept { return chain_.wah(inst).sweep_norm(); }
  float wah_sweep_hz(size_t inst = 0) const noexcept { return chain_.wah(inst).sweep_hz(); }
  float comp_gr_linear() const noexcept { return chain_.comp(0).gr_meter_linear(); }
  float drive_clip() const noexcept { return chain_.drive(0).clip_meter(); }
  float in_peak_l() const noexcept { return in_peak_l_.load(std::memory_order_relaxed); }
  float in_peak_r() const noexcept { return in_peak_r_.load(std::memory_order_relaxed); }
  float out_peak_l() const noexcept { return out_peak_l_.load(std::memory_order_relaxed); }
  float out_peak_r() const noexcept { return out_peak_r_.load(std::memory_order_relaxed); }
  float mix_a_peak_l() const noexcept { return dual_mixer_.peak_a_l(); }
  float mix_a_peak_r() const noexcept { return dual_mixer_.peak_a_r(); }
  float mix_b_peak_l() const noexcept { return dual_mixer_.peak_b_l(); }
  float mix_b_peak_r() const noexcept { return dual_mixer_.peak_b_r(); }
  float eq_chug_gr_db(size_t inst = 0) const noexcept { return chain_.eq_chug_gr_db(inst); }
  uint32_t latency_samples() const noexcept {
    const uint32_t chain_lat = dual_enabled_
        ? (chain_.latency_samples(1) +
           std::max(chain_.latency_samples(0), chain_b_.latency_samples(0)) +
           chain_.latency_samples(2))
        : chain_.latency_samples();
    return chain_lat + transpose_.latency_samples();
  }

  // Lock-free signal-gated pre-Input-Gain peak calibration for NAM unity headroom (-12 dBFS target).
  // cal_state values: 0=Idle, 1=Armed (waiting for signal >= -42 dBFS), 2=Measuring, 3=Done, 4=TooQuiet
  static constexpr float kCalTriggerLin = 0.00794328f;  // -42 dBFS trigger gate
  static constexpr size_t kCalMaxBlocks = 128;

  void start_input_calibrate(double duration_sec = 5.0) noexcept {
    const uint32_t total = static_cast<uint32_t>(
        std::max(1.0, std::round(std::clamp(duration_sec, 0.25, 10.0) * sample_rate_)));
    const uint32_t arm_timeout = static_cast<uint32_t>(std::max(1.0, std::round(15.0 * sample_rate_)));
    cal_peak_lin_.store(0.0f, std::memory_order_relaxed);
    cal_result_gain_db_.store(0.0f, std::memory_order_relaxed);
    cal_samples_total_.store(total, std::memory_order_relaxed);
    cal_samples_remaining_.store(total, std::memory_order_relaxed);
    cal_arm_remaining_.store(arm_timeout, std::memory_order_relaxed);
    cal_session_gen_.fetch_add(1u, std::memory_order_release);
    cal_state_.store(1u, std::memory_order_release);
    reset_input_coach();
  }
  void cancel_input_calibrate() noexcept {
    cal_state_.store(0u, std::memory_order_release);
    cal_samples_remaining_.store(0u, std::memory_order_relaxed);
    cal_arm_remaining_.store(0u, std::memory_order_relaxed);
  }
  void clear_input_calibrate_result() noexcept {
    const uint8_t cur = cal_state_.load(std::memory_order_acquire);
    if (cur == 3u || cur == 4u) {
      cal_state_.store(0u, std::memory_order_release);
    }
  }
  uint8_t cal_state() const noexcept { return cal_state_.load(std::memory_order_acquire); }
  float cal_progress() const noexcept {
    if (cal_state_.load(std::memory_order_acquire) != 2u) return 0.0f;
    const uint32_t total = cal_samples_total_.load(std::memory_order_relaxed);
    const uint32_t rem = cal_samples_remaining_.load(std::memory_order_relaxed);
    if (total == 0u) return 0.0f;
    return std::clamp(1.0f - static_cast<float>(rem) / static_cast<float>(total), 0.0f, 1.0f);
  }
  float cal_remaining_sec() const noexcept {
    const uint32_t rem = cal_samples_remaining_.load(std::memory_order_relaxed);
    return static_cast<float>(rem) / static_cast<float>(std::max(1.0, sample_rate_));
  }
  float cal_result_gain_db() const noexcept {
    return cal_result_gain_db_.load(std::memory_order_relaxed);
  }

  // Lock-free Smart Input Coach detector:
  // State 0=None, 1=QuietNam, 2=InterfaceClip, 3=InputKnobHot
  void set_input_coach_suppressed(bool suppressed) noexcept {
    coach_suppressed_.store(suppressed, std::memory_order_release);
  }
  void reset_input_coach() noexcept {
    coach_state_.store(0u, std::memory_order_release);
    coach_peak_db_.store(-96.0f, std::memory_order_relaxed);
    coach_reset_gen_.fetch_add(1u, std::memory_order_release);
  }
  uint8_t input_coach_state() const noexcept {
    return coach_state_.load(std::memory_order_acquire);
  }
  float input_coach_peak_db() const noexcept {
    return coach_peak_db_.load(std::memory_order_relaxed);
  }

  Gate& gate() noexcept { return gate_; }
  GuitarComp& comp() noexcept { return chain_.comp(0); }
  TightDrive& drive() noexcept { return chain_.drive(0); }
  NamAmp& amp() noexcept { return chain_.amp(); }
  DualCab& cab() noexcept { return chain_.cab(); }
  GraphicEq& eq() noexcept { return chain_.eq(0); }
  StereoDelay& delay() noexcept { return chain_.delay(0); }
  SpaceVerb& reverb() noexcept { return chain_.reverb(0); }
  Tuner& tuner() noexcept { return tuner_; }
  const Tuner& tuner() const noexcept { return tuner_; }
  Transpose& transpose() noexcept { return transpose_; }
  const Transpose& transpose() const noexcept { return transpose_; }
  Doubler& doubler() noexcept { return doubler_; }
  const Doubler& doubler() const noexcept { return doubler_; }
  Metronome& metronome() noexcept { return metronome_; }
  const Metronome& metronome() const noexcept { return metronome_; }
  bool input_mode_stereo() const noexcept { return input_mode_stereo_; }

  void process(const float* in_l,
               const float* in_r,
               float* out_l,
               float* out_r,
               uint32_t nframes) noexcept {
    if (nframes == 0) {
      return;
    }

    // Pre-input-gain signal-gated Auto-Calibrate detector (works even when bypassed).
    // State 1 = Armed (waits for signal >= -42 dBFS, 15s idle timeout), State 2 = Measuring (5.0s).
    uint8_t cal_st = cal_state_.load(std::memory_order_acquire);
    if (cal_st == 1u || cal_st == 2u) {
      const uint64_t gen = cal_session_gen_.load(std::memory_order_acquire);
      if (cal_audio_gen_ != gen) {
        cal_audio_gen_ = gen;
        cal_block_count_ = 0u;
        cal_block_pos_ = 0u;
        cal_cur_block_peak_ = 0.0f;
        cal_block_len_ =
            static_cast<uint32_t>(std::max(64.0, std::round(0.05 * sample_rate_)));
      }

      float blk_peak = cal_peak_lin_.load(std::memory_order_relaxed);
      uint32_t rem = cal_samples_remaining_.load(std::memory_order_relaxed);
      uint32_t arm_rem = cal_arm_remaining_.load(std::memory_order_relaxed);

      for (uint32_t i = 0; i < nframes; ++i) {
        const float al = std::abs(sanitize_sample(in_l[i]));
        const float ar = std::abs(sanitize_sample(in_r[i]));
        const float pk = std::max(al, ar);

        if (cal_st == 1u) {
          if (pk >= kCalTriggerLin) {
            cal_st = 2u;
            cal_state_.store(2u, std::memory_order_release);
          } else {
            arm_rem = (arm_rem > 0u) ? (arm_rem - 1u) : 0u;
            if (arm_rem == 0u) {
              cal_st = 4u;
              cal_state_.store(4u, std::memory_order_release);  // TooQuiet / arm timeout
              break;
            }
            continue;
          }
        }

        if (cal_st == 2u) {
          blk_peak = std::max(blk_peak, pk);
          cal_cur_block_peak_ = std::max(cal_cur_block_peak_, pk);
          ++cal_block_pos_;
          if (cal_block_pos_ >= cal_block_len_) {
            if (cal_cur_block_peak_ >= kCalTriggerLin * 0.5f && cal_block_count_ < kCalMaxBlocks) {
              cal_block_peaks_[cal_block_count_++] = cal_cur_block_peak_;
            }
            cal_cur_block_peak_ = 0.0f;
            cal_block_pos_ = 0u;
          }
          rem = (rem > 0u) ? (rem - 1u) : 0u;
          if (rem == 0u) {
            if (cal_block_pos_ > 0u && cal_cur_block_peak_ >= kCalTriggerLin * 0.5f &&
                cal_block_count_ < kCalMaxBlocks) {
              cal_block_peaks_[cal_block_count_++] = cal_cur_block_peak_;
              cal_cur_block_peak_ = 0.0f;
              cal_block_pos_ = 0u;
            }
            if (blk_peak < 2.5e-4f) {
              cal_st = 4u;
              cal_state_.store(4u, std::memory_order_release);  // TooQuiet (-72 dBFS)
            } else {
              float ref_peak = blk_peak;
              if (cal_block_count_ >= 4u) {
                std::sort(cal_block_peaks_.begin(),
                          cal_block_peaks_.begin() + static_cast<std::ptrdiff_t>(cal_block_count_));
                const size_t p_idx = std::min(
                    cal_block_count_ - 1u,
                    static_cast<size_t>(std::floor(0.95 * static_cast<double>(cal_block_count_ - 1u))));
                ref_peak = std::max(cal_block_peaks_[p_idx], 2.5e-4f);
              }
              const double peak_dbfs = 20.0 * std::log10(static_cast<double>(ref_peak));
              double target_db = std::clamp(-12.0 - peak_dbfs, -24.0, 24.0);
              target_db = std::round(target_db * 10.0) / 10.0;
              cal_result_gain_db_.store(static_cast<float>(target_db), std::memory_order_relaxed);
              cal_st = 3u;
              cal_state_.store(3u, std::memory_order_release);  // Done
            }
            break;
          }
        }
      }
      cal_peak_lin_.store(blk_peak, std::memory_order_relaxed);
      cal_samples_remaining_.store(rem, std::memory_order_relaxed);
      cal_arm_remaining_.store(arm_rem, std::memory_order_relaxed);
    }

    if (pending_panic_flush_.exchange(false, std::memory_order_acq_rel)) {
      chain_.panic_clear_tails();
      chain_b_.panic_clear_tails();
      doubler_.reset();
      panic_fade_total_ = static_cast<uint32_t>(std::max(64.0, 0.008 * sample_rate_));
      panic_fade_rem_ = panic_fade_total_;
    }

    const double target_byp = bypassed_ ? 1.0 : 0.0;
    const double target_in_gain = db_to_linear(in_gain_db_);
    const double target_out_gain = db_to_linear(out_gain_db_);
    const bool is_out_muted = output_mute_.load(std::memory_order_acquire);
    const double target_tuner_gain = (tuner_.is_enabled() && tuner_.is_muted()) ? 0.0 : 1.0;
    const double target_out_mute = is_out_muted ? 0.0 : 1.0;
    const double target_out_dim = output_dim_12db_ ? db_to_linear(-12.0) : 1.0;
    const bool is_offline = offline_render_.load(std::memory_order_relaxed);

    double in_pk_l = static_cast<double>(in_peak_l_.load(std::memory_order_relaxed));
    double in_pk_r = static_cast<double>(in_peak_r_.load(std::memory_order_relaxed));

    // Fast bit-identical bypass when settled in bypassed state.
    if (bypassed_ && bypass_smoother_.settled(1.0)) {
      if (tuner_.is_enabled()) {
        tuner_.push_block(in_l, in_r, nframes);
      }
      for (uint32_t i = 0; i < nframes; ++i) {
        in_gain_smoother_.next(target_in_gain);
        out_gain_smoother_.next(target_out_gain);
        const double tm = tuner_mute_smoother_.next(target_tuner_gain);
        const float sl = in_l[i];
        const float sr = in_r[i];
        float yl = (!std::isfinite(sl) || std::abs(sl) < 1.0e-30f) ? 0.0f : sl;
        float yr = (!std::isfinite(sr) || std::abs(sr) < 1.0e-30f) ? 0.0f : sr;
        if (tm < 0.999999) {
          yl = static_cast<float>(static_cast<double>(yl) * tm);
          yr = static_cast<float>(static_cast<double>(yr) * tm);
          if (std::abs(yl) < 1.0e-30f) yl = 0.0f;
          if (std::abs(yr) < 1.0e-30f) yr = 0.0f;
        }
        out_l[i] = yl;
        out_r[i] = yr;
        const double al = std::abs(static_cast<double>(yl));
        const double ar = std::abs(static_cast<double>(yr));
        in_pk_l = (al > in_pk_l) ? al : (in_pk_l * meter_rel_);
        in_pk_r = (ar > in_pk_r) ? ar : (in_pk_r * meter_rel_);
      }
      if (looper_ != nullptr) {
        uint32_t off = 0u;
        while (off < nframes) {
          const uint32_t chunk = std::min<uint32_t>(kChunkSize, nframes - off);
          int8_t click_trig[kChunkSize]{};
          looper_->process_post_fx(out_l + off, out_r + off, chunk, click_trig);
          if (!is_offline) {
            process_looper_metronome_rt(out_l + off, out_r + off, chunk, click_trig);
          }
          off += chunk;
        }
      }
      // Post-Looper Output Mute/Dim/Mono (skip global metronome in bypass).
      for (uint32_t i = 0; i < nframes; ++i) {
        const double om = out_mute_smoother_.next(target_out_mute);
        const double od = out_dim_smoother_.next(target_out_dim);
        double yl = static_cast<double>(out_l[i]);
        double yr = static_cast<double>(out_r[i]);
        if (output_mono_check_) {
          const double mm = 0.5 * (yl + yr);
          yl = mm;
          yr = mm;
        }
        out_l[i] = static_cast<float>(yl * om * od);
        out_r[i] = static_cast<float>(yr * om * od);
      }
      in_peak_l_.store(static_cast<float>(in_pk_l), std::memory_order_relaxed);
      in_peak_r_.store(static_cast<float>(in_pk_r), std::memory_order_relaxed);
      out_peak_l_.store(static_cast<float>(in_pk_l), std::memory_order_relaxed);
      out_peak_r_.store(static_cast<float>(in_pk_r), std::memory_order_relaxed);
      return;
    }

    double pk_l = static_cast<double>(out_peak_l_.load(std::memory_order_relaxed));
    double pk_r = static_cast<double>(out_peak_r_.load(std::memory_order_relaxed));
    float coach_blk_raw_pk = 0.0f;
    float coach_blk_post_pk = 0.0f;

    uint32_t offset = 0;
    while (offset < nframes) {
      const uint32_t chunk = std::min(kChunkSize, nframes - offset);
      const float* src_l = in_l + offset;
      const float* src_r = in_r + offset;
      float* dst_l = out_l + offset;
      float* dst_r = out_r + offset;

      for (uint32_t i = 0; i < chunk; ++i) {
        const double in_g = in_gain_smoother_.next(target_in_gain);
        const float sl = sanitize_sample(src_l[i]);
        const float sr_raw = sanitize_sample(src_r[i]);
        dry_l_[i] = sl;
        dry_r_[i] = sr_raw;
        const bool stereo_in = input_mode_stereo_ || (dual_enabled_ && dual_split_mode_ == 1);
        const float sr = stereo_in ? sr_raw : sl;
        const float tl = static_cast<float>(static_cast<double>(sl) * in_g);
        const float tr = static_cast<float>(static_cast<double>(sr) * in_g);
        wet_l_[i] = tl;
        wet_r_[i] = tr;

        const float raw_s = stereo_in ? std::max(std::abs(sl), std::abs(sr_raw))
                                      : std::abs(sl);
        const float post_s = std::max(std::abs(tl), std::abs(tr));
        if (raw_s > coach_blk_raw_pk) coach_blk_raw_pk = raw_s;
        if (post_s > coach_blk_post_pk) coach_blk_post_pk = post_s;

        const double al = std::abs(static_cast<double>(tl));
        const double ar = std::abs(static_cast<double>(tr));
        in_pk_l = (al > in_pk_l) ? al : (in_pk_l * meter_rel_);
        in_pk_r = (ar > in_pk_r) ? ar : (in_pk_r * meter_rel_);
      }

      if (!dual_enabled_) {
        chain_.process_chunk(wet_l_.data(), wet_r_.data(), chunk, gate_, tuner_, &transpose_);
      } else {
        tuner_.push_block(wet_l_.data(), wet_r_.data(), chunk);
        gate_.process(wet_l_.data(), wet_r_.data(), wet_l_.data(), wet_r_.data(), chunk);
        transpose_.process(wet_l_.data(), wet_r_.data(), chunk);
        chain_.sync_published_plan_rt();
        chain_.process_shared_bus_chunk(wet_l_.data(), wet_r_.data(), chunk, 1u);

        if (dual_split_mode_ == 1) {
          // Stereo L/R split: Left feeds Chain A, Right feeds Chain B
          for (uint32_t i = 0; i < chunk; ++i) {
            const float l = wet_l_[i];
            const float r = wet_r_[i];
            wet_l_[i] = l;
            wet_r_[i] = l;
            wet_b_l_[i] = r;
            wet_b_r_[i] = r;
          }
        } else if (dual_split_mode_ == 2) {
          // A Only
          for (uint32_t i = 0; i < chunk; ++i) {
            wet_b_l_[i] = 0.0f;
            wet_b_r_[i] = 0.0f;
          }
        } else if (dual_split_mode_ == 3) {
          // B Only
          for (uint32_t i = 0; i < chunk; ++i) {
            wet_b_l_[i] = wet_l_[i];
            wet_b_r_[i] = wet_r_[i];
            wet_l_[i] = 0.0f;
            wet_r_[i] = 0.0f;
          }
        } else {
          // 0: Mono -> A+B
          for (uint32_t i = 0; i < chunk; ++i) {
            wet_b_l_[i] = wet_l_[i];
            wet_b_r_[i] = wet_r_[i];
          }
        }

        chain_.process_slots_chunk(wet_l_.data(), wet_r_.data(), chunk, &gate_, true, true);
        chain_b_.process_slots_chunk(wet_b_l_.data(), wet_b_r_.data(), chunk, &gate_, true, false);

        dual_mixer_.set_chain_latencies(chain_.latency_samples(0), chain_b_.latency_samples(0));
        dual_mixer_.process(wet_l_.data(), wet_r_.data(),
                            wet_b_l_.data(), wet_b_r_.data(),
                            wet_l_.data(), wet_r_.data(), chunk);
        chain_.process_shared_bus_chunk(wet_l_.data(), wet_r_.data(), chunk, 2u);
      }
      doubler_.process(wet_l_.data(), wet_r_.data(), chunk);

      for (uint32_t i = 0; i < chunk; ++i) {
        const double byp = bypass_smoother_.next(target_byp);
        const double out_g = out_gain_smoother_.next(target_out_gain);
        const double tm = tuner_mute_smoother_.next(target_tuner_gain);
        const double wl = static_cast<double>(sanitize_sample(wet_l_[i])) * out_g;
        const double wr = static_cast<double>(sanitize_sample(wet_r_[i])) * out_g;

        const double dl = static_cast<double>(dry_l_[i]);
        const double dr = static_cast<double>(dry_r_[i]);
        float yl = static_cast<float>(((byp <= 0.0) ? wl : (wl + byp * (dl - wl))) * tm);
        float yr = static_cast<float>(((byp <= 0.0) ? wr : (wr + byp * (dr - wr))) * tm);
        if (!std::isfinite(yl) || std::abs(yl) < 1.0e-30f) yl = 0.0f;
        if (!std::isfinite(yr) || std::abs(yr) < 1.0e-30f) yr = 0.0f;

        dst_l[i] = yl;
        dst_r[i] = yr;
      }

      int8_t click_trig[kChunkSize]{};
      if (looper_ != nullptr) {
        looper_->process_post_fx(dst_l, dst_r, chunk, click_trig);
      }
      const bool looper_owns_click = (looper_ != nullptr && looper_->should_sound_metronome_rt());
      if (!is_offline) {
        process_looper_metronome_rt(dst_l, dst_r, chunk, click_trig);
        if (!looper_owns_click) {
          metronome_.process_add(dst_l, dst_r, chunk, false);
        }
      }
      // Post-Looper / post-Metronome Output Mute, Dim -12 dB, and Mono check.
      for (uint32_t i = 0; i < chunk; ++i) {
        const double om = out_mute_smoother_.next(target_out_mute);
        const double od = out_dim_smoother_.next(target_out_dim);
        double yl = static_cast<double>(dst_l[i]);
        double yr = static_cast<double>(dst_r[i]);
        if (output_mono_check_) {
          const double mm = 0.5 * (yl + yr);
          yl = mm;
          yr = mm;
        }
        double pfade = 1.0;
        if (panic_fade_rem_ > 0u) {
          const double u = 1.0 - static_cast<double>(panic_fade_rem_) /
                                     static_cast<double>(std::max<uint32_t>(1u, panic_fade_total_));
          pfade = 0.5 - 0.5 * std::cos(kPi * u);
          --panic_fade_rem_;
        }
        float fl = static_cast<float>(yl * om * od * pfade);
        float fr = static_cast<float>(yr * om * od * pfade);
        if (!std::isfinite(fl) || std::abs(fl) < 1.0e-30f) fl = 0.0f;
        if (!std::isfinite(fr) || std::abs(fr) < 1.0e-30f) fr = 0.0f;
        dst_l[i] = fl;
        dst_r[i] = fr;
        const double al = std::abs(static_cast<double>(fl));
        const double ar = std::abs(static_cast<double>(fr));
        pk_l = (al > pk_l) ? al : (pk_l * meter_rel_);
        pk_r = (ar > pk_r) ? ar : (pk_r * meter_rel_);
      }

      offset += chunk;
    }

    in_peak_l_.store(static_cast<float>(in_pk_l), std::memory_order_relaxed);
    in_peak_r_.store(static_cast<float>(in_pk_r), std::memory_order_relaxed);
    out_peak_l_.store(static_cast<float>(pk_l), std::memory_order_relaxed);
    out_peak_r_.store(static_cast<float>(pk_r), std::memory_order_relaxed);

    // Acoustic feedback & runaway oscillation guard: auto-mutes output and raises alert banner
    if (!bypassed_ && !is_out_muted && !(tuner_.is_enabled() && tuner_.is_muted())) {
      uint32_t cd = feedback_cooldown_samples_.load(std::memory_order_acquire);
      if (cd > 0u) {
        cd = (nframes >= cd) ? 0u : (cd - nframes);
        feedback_cooldown_samples_.store(cd, std::memory_order_release);
        feedback_hot_samples_ = 0u;
        feedback_ceil_samples_ = 0u;
      } else {
        float blk_in_pk = 0.0f;
        float blk_out_pk = 0.0f;
        for (uint32_t i = 0; i < nframes; ++i) {
          const float il = std::abs(in_l[i]);
          const float ir = in_r ? std::abs(in_r[i]) : il;
          const float ol = std::abs(out_l[i]);
          const float or_v = out_r ? std::abs(out_r[i]) : ol;
          if (il > blk_in_pk) blk_in_pk = il;
          if (ir > blk_in_pk) blk_in_pk = ir;
          if (ol > blk_out_pk) blk_out_pk = ol;
          if (or_v > blk_out_pk) blk_out_pk = or_v;
        }
        const bool risk = feedback_risk_.load(std::memory_order_relaxed);
        if (risk && blk_in_pk >= 0.25f && blk_out_pk >= 0.85f) {
          feedback_hot_samples_ += nframes;
        } else {
          feedback_hot_samples_ = 0u;
        }
        // Unconditional runaway oscillation ceiling well above normal 0 dBFS peaks.
        if (blk_out_pk > 1.5f) {
          feedback_ceil_samples_ += nframes;
        } else {
          feedback_ceil_samples_ = 0u;
        }
        const uint32_t hot_thresh = static_cast<uint32_t>(std::max(1.0, sample_rate_ * 0.50));
        const uint32_t ceil_thresh = static_cast<uint32_t>(std::max(1.0, sample_rate_ * 0.50));
        if (feedback_hot_samples_ >= hot_thresh || feedback_ceil_samples_ >= ceil_thresh) {
          output_mute_.store(true, std::memory_order_release);
          feedback_muted_.store(true, std::memory_order_release);
          feedback_hot_samples_ = 0u;
          feedback_ceil_samples_ = 0u;
        }
      }
    } else {
      feedback_hot_samples_ = 0u;
      feedback_ceil_samples_ = 0u;
    }

    // Smart Input Coach detector (pre/post Input Gain & NAM input trim headroom)
    const bool suppressed_or_tuner_mute =
        coach_suppressed_.load(std::memory_order_acquire) || tuner_.is_muted();
    if (suppressed_or_tuner_mute) {
      coach_playing_samples_ = 0u;
      coach_healthy_samples_ = 0u;
      coach_raw_clip_samples_ = 0u;
      coach_post_clip_samples_ = 0u;
      coach_raw_max_ = 0.0f;
      coach_eff_max_ = 0.0f;
      coach_onset_count_ = 0u;
      coach_onset_cooldown_ = 0u;
    } else if (!bypassed_ && cal_st == 0u) {
      const uint64_t rgen = coach_reset_gen_.load(std::memory_order_acquire);
      if (coach_audio_gen_ != rgen) {
        coach_audio_gen_ = rgen;
        coach_playing_samples_ = 0u;
        coach_silent_samples_ = 0u;
        coach_healthy_samples_ = 0u;
        coach_raw_clip_samples_ = 0u;
        coach_post_clip_samples_ = 0u;
        coach_raw_max_ = 0.0f;
        coach_eff_max_ = 0.0f;
        coach_env_slow_ = 0.0f;
        coach_onset_count_ = 0u;
        coach_onset_cooldown_ = 0u;
      }
      const float eff_pk =
          static_cast<float>(static_cast<double>(coach_blk_post_pk) *
                             chain_.amp().active_input_gain_comp());
      const uint32_t sr_u = static_cast<uint32_t>(std::max(8000.0, sample_rate_));
      coach_onset_cooldown_ =
          (coach_onset_cooldown_ > nframes) ? (coach_onset_cooldown_ - nframes) : 0u;
      if (coach_blk_raw_pk >= 0.004f &&
          coach_blk_raw_pk > 2.2f * std::max(coach_env_slow_, 0.001f) &&
          coach_onset_cooldown_ == 0u) {
        ++coach_onset_count_;
        coach_onset_cooldown_ = std::max(64u, static_cast<uint32_t>(0.18 * sr_u));
      }
      const float env_atk = (coach_blk_raw_pk > coach_env_slow_) ? 0.12f : 0.03f;
      coach_env_slow_ += env_atk * (coach_blk_raw_pk - coach_env_slow_);

      if (coach_blk_raw_pk >= 0.0025f) {  // >= -52 dBFS (actively playing)
        coach_playing_samples_ += nframes;
        coach_silent_samples_ = 0u;
        coach_raw_max_ = std::max(coach_raw_max_, coach_blk_raw_pk);
        coach_eff_max_ = std::max(coach_eff_max_, eff_pk);

        if (coach_blk_raw_pk >= 0.990f) {  // >= -0.09 dBFS pre-gain (sustained interface clipping)
          coach_raw_clip_samples_ += nframes;
        } else if (in_gain_db_ >= 3.0 && coach_blk_raw_pk < 0.85f &&
                   coach_blk_post_pk >= 0.985f) {  // Input knob hard-clipping clean DI
          coach_post_clip_samples_ += nframes;
        }

        if (coach_blk_raw_pk < 0.85f && eff_pk >= 0.10f && eff_pk <= 0.794f) {
          coach_healthy_samples_ += nframes;
          if (coach_healthy_samples_ >= static_cast<uint32_t>(1.5 * sample_rate_)) {
            coach_state_.store(0u, std::memory_order_release);
          }
        } else {
          coach_healthy_samples_ = 0u;
        }

        const uint32_t clip_thresh = std::max(256u, static_cast<uint32_t>(0.20 * sr_u));
        if (coach_raw_clip_samples_ >= clip_thresh &&
            coach_playing_samples_ >= static_cast<uint32_t>(4.0 * sr_u)) {
          const float db = static_cast<float>(20.0 * std::log10(std::max(coach_raw_max_, 1.0e-6f)));
          coach_peak_db_.store(db, std::memory_order_relaxed);
          coach_state_.store(2u, std::memory_order_release);
        } else if (coach_post_clip_samples_ >= clip_thresh && in_gain_db_ >= 3.0 &&
                   coach_playing_samples_ >= static_cast<uint32_t>(4.0 * sr_u)) {
          const float db = static_cast<float>(20.0 * std::log10(std::max(coach_raw_max_, 1.0e-6f)));
          coach_peak_db_.store(db, std::memory_order_relaxed);
          coach_state_.store(3u, std::memory_order_release);
        } else if (coach_playing_samples_ >= static_cast<uint32_t>(10.0 * sr_u) &&
                   coach_onset_count_ >= 6u && coach_eff_max_ < 0.0355f &&
                   in_gain_db_ < 23.0) {
          const float db = static_cast<float>(20.0 * std::log10(std::max(coach_eff_max_, 1.0e-6f)));
          coach_peak_db_.store(db, std::memory_order_relaxed);
          coach_state_.store(1u, std::memory_order_release);
        }
      } else {
        coach_silent_samples_ += nframes;
        if (coach_silent_samples_ >= static_cast<uint32_t>(3.0 * sr_u)) {
          coach_playing_samples_ = 0u;
          coach_healthy_samples_ = 0u;
          coach_raw_clip_samples_ = 0u;
          coach_post_clip_samples_ = 0u;
          coach_raw_max_ = 0.0f;
          coach_eff_max_ = 0.0f;
          coach_onset_count_ = 0u;
          coach_onset_cooldown_ = 0u;
        }
      }
    }
  }

 private:
  double sample_rate_ = 48000.0;
  bool bypassed_ = false;
  bool input_mode_stereo_ = false;
  bool output_mono_check_ = false;
  bool output_dim_12db_ = false;
  std::atomic<bool> output_mute_{false};
  std::atomic<bool> pending_panic_flush_{false};
  uint32_t panic_fade_rem_ = 0u;
  uint32_t panic_fade_total_ = 384u;
  std::atomic<bool> feedback_muted_{false};
  std::atomic<uint32_t> feedback_cooldown_samples_{0u};
  uint32_t feedback_hot_samples_ = 0u;
  uint32_t feedback_ceil_samples_ = 0u;
  bool dual_enabled_ = false;
  int dual_split_mode_ = 0;
  bool mix_fader_link_ = false;
  double in_gain_db_ = kInputGainDefaultDb;
  double out_gain_db_ = kOutGainDefaultDb;

  OnePoleSmoother bypass_smoother_;
  OnePoleSmoother in_gain_smoother_;
  OnePoleSmoother out_gain_smoother_;
  OnePoleSmoother tuner_mute_smoother_;
  OnePoleSmoother out_mute_smoother_;
  OnePoleSmoother out_dim_smoother_;
  std::atomic<bool> feedback_risk_{false};
  std::atomic<bool> offline_render_{false};
  double meter_rel_ = 0.999;

  Gate gate_;
  Tuner tuner_;
  Transpose transpose_;
  Doubler doubler_;
  void process_looper_metronome_rt(float* out_l, float* out_r, uint32_t nframes,
                                   const int8_t* triggers) noexcept {
    const bool looper_click = (looper_ != nullptr) && looper_->should_sound_metronome_rt();
    if (looper_ != nullptr) {
      looper_metronome_.set_bpm(looper_->bpm());
      looper_metronome_.set_time_sig(looper_->time_sig_num(), looper_->time_sig_den());
      looper_metronome_.set_volume_db(metronome_.volume_db());
      looper_metronome_.set_pan(metronome_.pan());
      looper_metronome_.set_sound(metronome_.sound());
      const auto bs = metronome_.beat_states();
      for (int bi = 0; bi < 16; ++bi) {
        looper_metronome_.set_beat_state(bi, bs[static_cast<size_t>(bi)]);
      }
    }
    looper_metronome_.process_add_triggered(out_l, out_r, nframes, triggers, looper_click);
  }

  Metronome metronome_;
  Metronome looper_metronome_;
  LooperEngine* looper_ = nullptr;
  bool prev_looper_count_in_ = false;
  ModularChain chain_;
  ModularChain chain_b_;
  DualChainMixer dual_mixer_;

  std::array<float, kChunkSize> dry_l_{};
  std::array<float, kChunkSize> dry_r_{};
  std::array<float, kChunkSize> wet_l_{};
  std::array<float, kChunkSize> wet_r_{};
  std::array<float, kChunkSize> wet_b_l_{};
  std::array<float, kChunkSize> wet_b_r_{};

  std::atomic<float> in_peak_l_{0.0f};
  std::atomic<float> in_peak_r_{0.0f};
  std::atomic<float> out_peak_l_{0.0f};
  std::atomic<float> out_peak_r_{0.0f};

  std::atomic<uint8_t> cal_state_{0};
  std::atomic<uint32_t> cal_samples_total_{240000};
  std::atomic<uint32_t> cal_samples_remaining_{0};
  std::atomic<uint32_t> cal_arm_remaining_{0};
  std::atomic<float> cal_peak_lin_{0.0f};
  std::atomic<float> cal_result_gain_db_{0.0f};
  std::atomic<uint64_t> cal_session_gen_{0};
  uint64_t cal_audio_gen_ = 0;
  std::array<float, kCalMaxBlocks> cal_block_peaks_{};
  size_t cal_block_count_ = 0;
  uint32_t cal_block_len_ = 2400;
  uint32_t cal_block_pos_ = 0;
  float cal_cur_block_peak_ = 0.0f;

  std::atomic<bool> coach_suppressed_{false};
  std::atomic<uint8_t> coach_state_{0};
  std::atomic<float> coach_peak_db_{-96.0f};
  std::atomic<uint64_t> coach_reset_gen_{0};
  uint64_t coach_audio_gen_ = 0;
  uint32_t coach_playing_samples_ = 0;
  uint32_t coach_silent_samples_ = 0;
  uint32_t coach_healthy_samples_ = 0;
  uint32_t coach_raw_clip_samples_ = 0;
  uint32_t coach_post_clip_samples_ = 0;
  float coach_raw_max_ = 0.0f;
  float coach_eff_max_ = 0.0f;
  float coach_env_slow_ = 0.0f;
  uint32_t coach_onset_count_ = 0;
  uint32_t coach_onset_cooldown_ = 0;
};

}  // namespace rt_amp::dsp
