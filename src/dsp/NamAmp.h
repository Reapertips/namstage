#pragma once

#include "assets/FactoryAssets.h"
#include "dsp/Biquad.h"
#include "dsp/NamSlot.h"
#include "dsp/NamActivationInit.h"
#include "dsp/NamResampler.h"

#include <NAM/dsp.h>
#include <NAM/get_dsp.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>

namespace rt_amp::dsp {

// NeuralAmpModelerCore wrapper with pre-Tight HPF, post Tone Stack,
// smart mono/stereo auto-detection, lock-free atomic swap with crossfade,
// and -110 dBFS auto-sleep.
class NamAmp {
 public:
  static constexpr uint32_t kChunkSize = 256;

  ~NamAmp() {
    delete pending_model_.exchange(nullptr, std::memory_order_acquire);
    delete active_model_;
    delete fading_model_;
    retired_.drain();
  }

  void prepare(double sample_rate, uint32_t /*max_block*/) noexcept {
    sample_rate_ = std::max(8000.0, sample_rate);
    retired_.drain();

    mix_smoother_.set_tau(0.005, sample_rate_);
    gain_smoother_.set_tau(0.005, sample_rate_);
    bass_smoother_.set_tau(0.005, sample_rate_);
    mid_smoother_.set_tau(0.005, sample_rate_);
    treble_smoother_.set_tau(0.005, sample_rate_);
    tight_smoother_.set_tau(0.005, sample_rate_);
    presence_smoother_.set_tau(0.005, sample_rate_);
    master_smoother_.set_tau(0.006, sample_rate_);

    // Re-reset active & pending models if sample rate changed (off audio thread).
    auto reset_pair = [&](ModelPair* pair) {
      if (!pair) {
        return;
      }
      configure_pair(*pair, sample_rate_);
    };
    reset_pair(active_model_);
    reset_pair(pending_model_.load(std::memory_order_acquire));

    snap_targets();
    commit_pending_immediately();
    reset();
  }

  void set_enabled(bool enabled) noexcept { enabled_ = enabled; }
  void set_gain(double pct) noexcept { gain_pct_ = std::clamp(pct, 0.0, 100.0); }
  void set_bass(double val) noexcept { bass_ = std::clamp(val, 0.0, 10.0); }
  void set_mid(double val) noexcept { mid_ = std::clamp(val, 0.0, 10.0); }
  void set_treble(double val) noexcept { treble_ = std::clamp(val, 0.0, 10.0); }
  void set_tight(double pct) noexcept { tight_pct_ = std::clamp(pct, 0.0, 100.0); }
  void set_presence(double val) noexcept { presence_ = std::clamp(val, 0.0, 10.0); }
  void set_master_db(double db) noexcept { master_db_ = std::clamp(db, -12.0, 12.0); }

  void snap_targets() noexcept {
    mix_smoother_.snap(enabled_ ? 1.0 : 0.0);
    gain_smoother_.snap(gain_pct_);
    bass_smoother_.snap(bass_);
    mid_smoother_.snap(mid_);
    treble_smoother_.snap(treble_);
    tight_smoother_.snap(tight_pct_);
    presence_smoother_.snap(presence_);
    master_smoother_.snap(db_to_linear(master_db_));
    update_filters(tight_pct_, bass_, mid_, treble_, presence_);
  }

  void reset() noexcept {
    for (auto& ch : ch_) {
      ch.reset();
    }
    flush_model_pair(active_model_);
    mono_mode_ = true;
    had_mono_signal_ = false;
    stereo_warm_pos_ = 0;
    stereo_warm_len_ = 0;
    sleep_cnt_ = 0;
    is_sleeping_ = true;
    fade_pos_ = fade_len_;
    if (fading_model_) {
      retired_.retire(fading_model_);
      fading_model_ = nullptr;
    }
  }

  // Off-audio-thread: loads dual NAM instances and publishes lock-free.
  bool load_model_from_file(const std::filesystem::path& path) {
    retired_.drain();
    if (path.empty()) {
      clear_model();
      return true;
    }
    try {
      ensure_nam_fast_tanh_enabled();
      auto pair = std::make_unique<ModelPair>();
      nam::DspLoadOptions opts;
      opts.prewarm = true;
      nam::dspData cfg_l;
      pair->left = nam::get_dsp(path, cfg_l, opts);
      pair->right = nam::get_dsp(path, opts);
      if (!pair->left || !pair->right) {
        return false;
      }
      pair->cached_prewarm = supports_cached_prewarm(cfg_l);
      pair->format = NamSlot::detect_nam_format(cfg_l);
      pair->is_a2 = (pair->format == NamFormat::kA2 || pair->format == NamFormat::kA2Lite);
      pair->input_gain_comp = compute_input_level_comp(*pair->left);
      // External/Tone3000 NAM amps target -10.5 dB loudness (matching calibrated factory amps
      // while keeping clean transient peaks below 0 dBFS) with +36 dB boost headroom so quiet
      // clean captures (e.g. -45 dB metadata) still match factory loudness automatically.
      pair->output_gain_comp = compute_level_comp(*pair->left, -10.5, 36.0);
      configure_pair(*pair, sample_rate_);
      publish_model(pair.release());
      return true;
    } catch (...) {
      return false;
    }
  }

  bool load_model_from_json(const nlohmann::json& j) {
    retired_.drain();
    try {
      auto pair = std::make_unique<ModelPair>();
      ensure_nam_fast_tanh_enabled();
      nam::dspData cfg_l;
      nam::dspData cfg_r;
      nam::DspLoadOptions opts;
      opts.prewarm = true;
      pair->left = nam::get_dsp(j, cfg_l, opts);
      pair->right = nam::get_dsp(j, cfg_r, opts);
      if (!pair->left || !pair->right) {
        return false;
      }
      pair->cached_prewarm = supports_cached_prewarm(cfg_l);
      pair->format = NamSlot::detect_nam_format(cfg_l);
      pair->is_a2 = (pair->format == NamFormat::kA2 || pair->format == NamFormat::kA2Lite);
      pair->input_gain_comp = compute_input_level_comp(*pair->left);
      // External/Tone3000 NAM amps target -10.5 dB loudness (matching calibrated factory amps
      // while keeping clean transient peaks below 0 dBFS) with +36 dB boost headroom so quiet
      // clean captures (e.g. -45 dB metadata) still match factory loudness automatically.
      pair->output_gain_comp = compute_level_comp(*pair->left, -10.5, 36.0);
      configure_pair(*pair, sample_rate_);
      publish_model(pair.release());
      return true;
    } catch (...) {
      return false;
    }
  }

  bool load_model_from_embedded(size_t factory_amp_index) {
    retired_.drain();
    if (factory_amp_index >= assets::factory_amp_count()) {
      return false;
    }
    const assets::FactoryAmpDesc& desc = assets::factory_amp(factory_amp_index);
    assets::EmbeddedNamView view{};
    if (!assets::get_embedded_nam(desc.blob_nam_index, view)) {
      return false;
    }
    try {
      nam::dspData data_l;
      data_l.version = "0.7.0";
      data_l.architecture = "WaveNet";
      data_l.config = assets::shared_wavenet_base_config();
      data_l.config["head_scale"] = view.head_scale;
      data_l.metadata = {{"loudness", view.loudness_db}};
      data_l.weights.assign(view.weights, view.weights + view.weights_count);
      data_l.expected_sample_rate = view.sample_rate;
      nam::dspData data_r = data_l;

      ensure_nam_fast_tanh_enabled();
      auto pair = std::make_unique<ModelPair>();
      nam::DspLoadOptions opts;
      opts.prewarm = true;
      pair->left = nam::get_dsp(data_l, opts);
      pair->right = nam::get_dsp(data_r, opts);
      if (!pair->left || !pair->right) {
        return false;
      }
      pair->cached_prewarm = true;
      pair->format = NamSlot::detect_nam_format(data_l);
      pair->is_a2 = (pair->format == NamFormat::kA2 || pair->format == NamFormat::kA2Lite);
      pair->input_gain_comp = db_to_linear(desc.input_trim_db);
      pair->output_gain_comp =
          compute_level_comp(*pair->left) * db_to_linear(desc.output_trim_db);
      configure_pair(*pair, sample_rate_);
      publish_model(pair.release());
      return true;
    } catch (...) {
      return false;
    }
  }

  // Off-audio-thread ONLY: promotes any staged model without crossfade and resets
  // WaveNet ring buffers for deterministic recall across host save/reload.
  void commit_pending_immediately() noexcept {
    if (ModelPair* next = pending_model_.exchange(nullptr, std::memory_order_acquire)) {
      delete fading_model_;
      fading_model_ = nullptr;
      delete active_model_;
      active_model_ = next;
    } else if (fading_model_) {
      delete fading_model_;
      fading_model_ = nullptr;
    }
    fade_pos_ = 0;
    fade_len_ = 0;
    if (active_model_) {
      configure_pair(*active_model_, sample_rate_);
    }
    has_active_model_.store(active_model_ && active_model_->left != nullptr,
                            std::memory_order_release);
    active_model_is_a2_.store(active_model_ && active_model_->left != nullptr && active_model_->is_a2,
                              std::memory_order_release);
    active_model_format_.store(
        (active_model_ && active_model_->left != nullptr) ? active_model_->format : NamFormat::kNone,
        std::memory_order_release);
    active_latency_.store(active_model_ ? active_model_->resampler.latency_samples() : 0u,
                          std::memory_order_relaxed);
    retired_.drain();
  }

  // Audio-thread safe: promotes any staged model with zero crossfade and retires replaced models.
  void promote_pending_rt_instant() noexcept {
    if (ModelPair* next = pending_model_.exchange(nullptr, std::memory_order_acquire)) {
      if (fading_model_) {
        retired_.retire(fading_model_);
        fading_model_ = nullptr;
      }
      if (active_model_) {
        retired_.retire(active_model_);
      }
      active_model_ = next;
      has_active_model_.store(active_model_ && active_model_->left != nullptr,
                              std::memory_order_release);
      active_latency_.store(active_model_ ? active_model_->resampler.latency_samples() : 0u,
                            std::memory_order_relaxed);
      fade_pos_ = 0;
      fade_len_ = 0;
      is_sleeping_ = false;
      sleep_cnt_ = 0;
    } else if (fading_model_) {
      retired_.retire(fading_model_);
      fading_model_ = nullptr;
      fade_pos_ = 0;
      fade_len_ = 0;
    }
  }

  void clear_model() {
    retired_.drain();
    auto* empty_marker = new ModelPair();
    publish_model(empty_marker);
  }

  bool has_model() const noexcept { return has_active_model_.load(std::memory_order_acquire); }
  bool is_active_model_a2() const noexcept {
    return active_model_is_a2_.load(std::memory_order_acquire);
  }
  NamFormat active_model_format() const noexcept {
    return active_model_format_.load(std::memory_order_acquire);
  }
  bool is_mono_active() const noexcept { return mono_mode_; }
  bool is_sleeping() const noexcept { return is_sleeping_; }
  uint32_t latency_samples() const noexcept {
    return active_latency_.load(std::memory_order_relaxed);
  }
  double active_input_gain_comp() const noexcept {
    return active_model_ ? active_model_->input_gain_comp : 1.0;
  }

  void process(const float* in_l,
               const float* in_r,
               float* out_l,
               float* out_r,
               uint32_t nframes) noexcept {
    // Check for pending model swap (lock-free).
    if (ModelPair* next = pending_model_.exchange(nullptr, std::memory_order_acquire)) {
      if (fading_model_) {
        retired_.retire(fading_model_);
        fading_model_ = nullptr;
      }
      if (active_model_) {
        fading_model_ = active_model_;
        fade_len_ = static_cast<uint32_t>(std::max(1.0, std::round(0.010 * sample_rate_)));
        fade_pos_ = 0;
      } else {
        fade_len_ = 0;
        fade_pos_ = 0;
      }
      active_model_ = next;
      has_active_model_.store(active_model_ && active_model_->left != nullptr,
                              std::memory_order_release);
      active_latency_.store(active_model_ ? active_model_->resampler.latency_samples() : 0u,
                            std::memory_order_relaxed);
      is_sleeping_ = false;
      sleep_cnt_ = 0;
    }

    const bool fast_bypass = !enabled_ && mix_smoother_.settled(0.0);
    if (fast_bypass) {
      if (out_l != in_l) {
        for (uint32_t i = 0; i < nframes; ++i) {
          out_l[i] = sanitize_sample(in_l[i]);
        }
      }
      if (out_r != in_r) {
        for (uint32_t i = 0; i < nframes; ++i) {
          out_r[i] = sanitize_sample(in_r[i]);
        }
      }
      return;
    }

    const bool block_moved =
        !bass_smoother_.settled(bass_) || !mid_smoother_.settled(mid_) ||
        !treble_smoother_.settled(treble_) || !tight_smoother_.settled(tight_pct_) ||
        !presence_smoother_.settled(presence_);

    uint32_t offset = 0;
    while (offset < nframes) {
      const uint32_t chunk = std::min(kChunkSize, nframes - offset);
      process_chunk(in_l + offset, in_r + offset, out_l + offset, out_r + offset, chunk);
      offset += chunk;
    }

    if (block_moved && bass_smoother_.settled(bass_) && mid_smoother_.settled(mid_) &&
        treble_smoother_.settled(treble_) && tight_smoother_.settled(tight_pct_) &&
        presence_smoother_.settled(presence_)) {
      update_filters(tight_pct_, bass_, mid_, treble_, presence_);
    }
  }

 private:
  struct ModelPair {
    std::unique_ptr<nam::DSP> left;
    std::unique_ptr<nam::DSP> right;
    double input_gain_comp = 1.0;
    double output_gain_comp = 1.0;
    double dc_offset = 0.0;
    double model_sr = 48000.0;
    bool cached_prewarm = false;
    bool is_a2 = false;
    NamFormat format = NamFormat::kNone;
    bool left_dirty = false;
    bool right_dirty = false;
    NamResamplerPair resampler;
  };

  static bool is_nam_a2_data(const nam::dspData& data) noexcept {
    if (data.architecture == "SlimmableContainer") {
      return true;
    }
    int major = 0;
    int minor = 0;
    size_t pos = 0;
    while (pos < data.version.size() && data.version[pos] >= '0' && data.version[pos] <= '9') {
      major = major * 10 + (data.version[pos++] - '0');
    }
    if (pos < data.version.size() && data.version[pos] == '.') {
      ++pos;
      while (pos < data.version.size() && data.version[pos] >= '0' && data.version[pos] <= '9') {
        minor = minor * 10 + (data.version[pos++] - '0');
      }
      if (major > 0 || minor >= 6) {
        return true;
      }
    }
    if (data.config.is_object()) {
      const auto layers_it = data.config.find("layers");
      if (layers_it != data.config.end() && layers_it->is_array() && !layers_it->empty() &&
          (*layers_it)[0].is_object()) {
        const auto& l0 = (*layers_it)[0];
        if (l0.contains("slimmable") || l0.contains("head1x1") || l0.contains("gating_mode")) {
          return true;
        }
      }
    }
    return false;
  }

  static bool supports_cached_prewarm(const nam::dspData& data) noexcept {
    if (data.architecture != "WaveNet") {
      return false;
    }
    if (data.config.is_object()) {
      const auto cond_it = data.config.find("condition_dsp");
      if (cond_it != data.config.end() && !cond_it->is_null()) {
        return false;
      }
    }
    return true;
  }

  struct ChannelState {
    BiquadState pre_hp;
    TptHpf1 dc_block;
    BiquadState bass;
    BiquadState mid;
    BiquadState treble;
    BiquadState presence;

    void reset() noexcept {
      pre_hp.reset();
      dc_block.reset();
      bass.reset();
      mid.reset();
      treble.reset();
      presence.reset();
    }
  };

  static void configure_pair(ModelPair& pair, double host_sr) {
    const double esr = pair.left ? pair.left->GetExpectedSampleRate() : -1.0;
    pair.model_sr = (esr > 1000.0) ? esr : host_sr;
    if (pair.left) {
      pair.left->SetPrewarmOnReset(true);
      pair.left->Reset(pair.model_sr, static_cast<int>(kChunkSize));
    }
    if (pair.right) {
      pair.right->SetPrewarmOnReset(true);
      pair.right->Reset(pair.model_sr, static_cast<int>(kChunkSize));
    }
    pair.resampler.configure(host_sr, pair.model_sr);
    calibrate_dc_offset(pair);
    pair.left_dirty = false;
    pair.right_dirty = false;
  }

  // Allocation-free reset clearing WaveNet/NAM state only for channels that processed audio.
  // For WaveNet/A2Fast models (all factory models and most user .nam files), prewarm() restores
  // the cached steady-state ring buffers in O(ring_size) with zero inference and zero allocations.
  static void flush_model_pair(ModelPair* pair) noexcept {
    if (!pair || (!pair->left && !pair->right)) {
      return;
    }
    pair->resampler.reset();
    const bool need_l = (pair->left != nullptr) && pair->left_dirty;
    const bool need_r = (pair->right != nullptr) && pair->right_dirty;
    if (!need_l && !need_r) {
      return;
    }
    if (pair->cached_prewarm) {
      if (need_l) {
        pair->left->prewarm();
        pair->left_dirty = false;
      }
      if (need_r) {
        pair->right->prewarm();
        pair->right_dirty = false;
      }
      return;
    }
    std::array<NAM_SAMPLE, kChunkSize> zero_in{};
    std::array<NAM_SAMPLE, kChunkSize> tmp_out{};
    NAM_SAMPLE* in_ptrs[1] = {zero_in.data()};
    NAM_SAMPLE* out_ptrs[1] = {tmp_out.data()};
    const int req_samples = std::max(
        need_l ? pair->left->GetPrewarmSamples() : 0,
        need_r ? pair->right->GetPrewarmSamples() : 0);
    const int flush_chunks = std::clamp(
        (req_samples > 0)
            ? ((req_samples + static_cast<int>(kChunkSize) - 1) / static_cast<int>(kChunkSize))
            : 32,
        1, 32);
    for (int iter = 0; iter < flush_chunks; ++iter) {
      if (need_l) {
        pair->left->process(in_ptrs, out_ptrs, static_cast<int>(kChunkSize));
      }
      if (need_r) {
        pair->right->process(in_ptrs, out_ptrs, static_cast<int>(kChunkSize));
      }
    }
    pair->left_dirty = false;
    pair->right_dirty = false;
  }

  static void calibrate_dc_offset(ModelPair& pair) noexcept {
    if (!pair.left || !pair.right) {
      return;
    }
    std::array<NAM_SAMPLE, kChunkSize> zero_in{};
    std::array<NAM_SAMPLE, kChunkSize> tmp_out_l{};
    std::array<NAM_SAMPLE, kChunkSize> tmp_out_r{};
    NAM_SAMPLE* in_ptrs[1] = {zero_in.data()};
    NAM_SAMPLE* out_ptrs_l[1] = {tmp_out_l.data()};
    NAM_SAMPLE* out_ptrs_r[1] = {tmp_out_r.data()};

    for (int iter = 0; iter < 32; ++iter) {
      pair.left->process(in_ptrs, out_ptrs_l, static_cast<int>(kChunkSize));
      pair.right->process(in_ptrs, out_ptrs_r, static_cast<int>(kChunkSize));
    }
    double sum = 0.0;
    for (uint32_t i = 0; i < kChunkSize; ++i) {
      sum += static_cast<double>(tmp_out_l[i]);
    }
    pair.dc_offset = sanitize_double(sum / static_cast<double>(kChunkSize));
  }

  static double compute_input_level_comp(nam::DSP& dsp) noexcept {
    if (dsp.HasInputLevel()) {
      const double in_dbu = dsp.GetInputLevel();
      if (std::isfinite(in_dbu)) {
        static constexpr double kRefInterfaceDbu = 12.0;
        return db_to_linear(std::clamp(kRefInterfaceDbu - in_dbu, -18.0, 18.0));
      }
    }
    return 1.0;
  }

  static double compute_level_comp(nam::DSP& dsp,
                                   double target_db = -18.0,
                                   double max_boost_db = 24.0) noexcept {
    if (dsp.HasLoudness()) {
      const double l_db = dsp.GetLoudness();
      if (std::isfinite(l_db)) {
        return db_to_linear(std::clamp(target_db - l_db, -24.0, max_boost_db));
      }
    }
    return 1.0;
  }

  void publish_model(ModelPair* next) noexcept {
    active_model_is_a2_.store(next && next->left != nullptr && next->is_a2,
                              std::memory_order_release);
    active_model_format_.store(
        (next && next->left != nullptr) ? next->format : NamFormat::kNone,
        std::memory_order_release);
    ModelPair* prev = pending_model_.exchange(next, std::memory_order_acq_rel);
    if (prev) {
      delete prev;
    }
  }

  void process_chunk(const float* in_l,
                     const float* in_r,
                     float* out_l,
                     float* out_r,
                     uint32_t chunk) noexcept {
    // Wake check & mono/stereo detection.
    bool any_non_silent = false;
    bool chunk_stereo = false;
    for (uint32_t i = 0; i < chunk; ++i) {
      const float sl = sanitize_sample(in_l[i]);
      const float sr = sanitize_sample(in_r[i]);
      raw_l_[i] = static_cast<double>(sl);
      raw_r_[i] = static_cast<double>(sr);
      if (std::abs(raw_l_[i]) >= kSleepThreshold || std::abs(raw_r_[i]) >= kSleepThreshold) {
        any_non_silent = true;
      }
      if (std::abs(raw_l_[i] - raw_r_[i]) > 1.0e-7) {
        chunk_stereo = true;
      }
    }

    if (any_non_silent) {
      is_sleeping_ = false;
      sleep_cnt_ = 0;
    }

    if (chunk_stereo && mono_mode_) {
      mono_mode_ = false;
      if (had_mono_signal_) {
        ch_[1] = ch_[0];
        if (active_model_ && active_model_->resampler.is_active()) {
          active_model_->resampler.copy_left_to_right();
        }
        if (fading_model_ && fading_model_->resampler.is_active()) {
          fading_model_->resampler.copy_left_to_right();
        }
        stereo_warm_len_ = static_cast<uint32_t>(std::max(1.0, std::round(0.010 * sample_rate_)));
        stereo_warm_pos_ = 0;
      } else {
        stereo_warm_len_ = 0;
        stereo_warm_pos_ = 0;
      }
    }

    if (is_sleeping_) {
      const double target_master = db_to_linear(master_db_);
      for (uint32_t i = 0; i < chunk; ++i) {
        const double wet_mix = mix_smoother_.next(enabled_ ? 1.0 : 0.0);
        gain_smoother_.next(gain_pct_);
        bass_smoother_.next(bass_);
        mid_smoother_.next(mid_);
        treble_smoother_.next(treble_);
        tight_smoother_.next(tight_pct_);
        presence_smoother_.next(presence_);
        master_smoother_.next(target_master);
        out_l[i] = static_cast<float>(raw_l_[i] * (1.0 - wet_mix));
        out_r[i] = static_cast<float>(raw_r_[i] * (1.0 - wet_mix));
      }
      if (fade_pos_ < fade_len_) {
        fade_pos_ = fade_len_;
        if (fading_model_) {
          retired_.retire(fading_model_);
          fading_model_ = nullptr;
        }
      }
      return;
    }

    if (any_non_silent && mono_mode_) {
      had_mono_signal_ = true;
    }

    // 1. Pre-NAM Tight HPF + Gain trim (using smoothed curves)
    const bool gain_moving = !gain_smoother_.settled(gain_pct_);
    const double fixed_pre_gain = db_to_linear((gain_pct_ - 50.0) * 0.24);
    for (uint32_t i = 0; i < chunk; ++i) {
      const bool filters_moving = !tight_smoother_.settled(tight_pct_) ||
                                  !bass_smoother_.settled(bass_) ||
                                  !mid_smoother_.settled(mid_) ||
                                  !treble_smoother_.settled(treble_) ||
                                  !presence_smoother_.settled(presence_);
      const double g_pct = gain_smoother_.next(gain_pct_);
      const double t_pct = tight_smoother_.next(tight_pct_);
      const double b_val = bass_smoother_.next(bass_);
      const double m_val = mid_smoother_.next(mid_);
      const double tr_val = treble_smoother_.next(treble_);
      const double p_val = presence_smoother_.next(presence_);

      if (filters_moving && (i & 31u) == 0u) {
        update_filters(t_pct, b_val, m_val, tr_val, p_val);
      }

      // Gain 0..100% -> -12..+12 dB (0 dB at 50%)
      const double pre_gain = gain_moving ? db_to_linear((g_pct - 50.0) * 0.24) : fixed_pre_gain;

      double x_l = raw_l_[i];
      if (tight_on_) {
        x_l = ch_[0].pre_hp.process(x_l + kAntiDenorm, pre_hp_coeffs_);
      }
      pre_l_[i] = x_l * pre_gain;

      if (!mono_mode_) {
        double x_r = raw_r_[i];
        if (tight_on_) {
          x_r = ch_[1].pre_hp.process(x_r + kAntiDenorm, pre_hp_coeffs_);
        }
        pre_r_[i] = x_r * pre_gain;
      }
    }

    // 2. NeuralAmpModelerCore processing (with optional crossfade during model swap)
    auto run_pair = [&](ModelPair* pair, double* dst_l, double* dst_r) noexcept {
      if (!pair || !pair->left) {
        for (uint32_t i = 0; i < chunk; ++i) {
          dst_l[i] = pre_l_[i];
          if (!mono_mode_) {
            dst_r[i] = pre_r_[i];
          }
        }
        return;
      }
      if (pair->resampler.is_active()) {
        const double in_comp = pair->input_gain_comp;
        pair->resampler.process_channel(
            0u, pre_l_.data(), dst_l, chunk, kChunkSize,
            [&](const double* sub_in, double* sub_out, uint32_t sub_frames) noexcept {
              for (uint32_t i = 0; i < sub_frames; ++i) {
                const double s = sub_in[i] * in_comp;
                model_in_l_[i] = std::isfinite(s) ? std::clamp(s, -64.0, 64.0) : 0.0;
              }
              NAM_SAMPLE* in_ptrs[1] = {model_in_l_.data()};
              NAM_SAMPLE* out_ptrs[1] = {sub_out};
              pair->left_dirty = true;
              pair->left->process(in_ptrs, out_ptrs, static_cast<int>(sub_frames));
              for (uint32_t i = 0; i < sub_frames; ++i) {
                sub_out[i] = (sub_out[i] - pair->dc_offset) * pair->output_gain_comp;
              }
            });
        if (!mono_mode_ && pair->right) {
          pair->resampler.process_channel(
              1u, pre_r_.data(), dst_r, chunk, kChunkSize,
              [&](const double* sub_in, double* sub_out, uint32_t sub_frames) noexcept {
                for (uint32_t i = 0; i < sub_frames; ++i) {
                  const double s = sub_in[i] * in_comp;
                  model_in_r_[i] = std::isfinite(s) ? std::clamp(s, -64.0, 64.0) : 0.0;
                }
                NAM_SAMPLE* in_ptrs[1] = {model_in_r_.data()};
                NAM_SAMPLE* out_ptrs[1] = {sub_out};
                pair->right_dirty = true;
                pair->right->process(in_ptrs, out_ptrs, static_cast<int>(sub_frames));
                for (uint32_t i = 0; i < sub_frames; ++i) {
                  sub_out[i] = (sub_out[i] - pair->dc_offset) * pair->output_gain_comp;
                }
              });
        }
      } else {
        for (uint32_t i = 0; i < chunk; ++i) {
          const double s = pre_l_[i] * pair->input_gain_comp;
          model_in_l_[i] = std::isfinite(s) ? std::clamp(s, -64.0, 64.0) : 0.0;
        }
        NAM_SAMPLE* in_ptrs_l[1] = {model_in_l_.data()};
        NAM_SAMPLE* out_ptrs_l[1] = {dst_l};
        pair->left_dirty = true;
        pair->left->process(in_ptrs_l, out_ptrs_l, static_cast<int>(chunk));
        for (uint32_t i = 0; i < chunk; ++i) {
          dst_l[i] = (dst_l[i] - pair->dc_offset) * pair->output_gain_comp;
        }

        if (!mono_mode_ && pair->right) {
          for (uint32_t i = 0; i < chunk; ++i) {
            const double s = pre_r_[i] * pair->input_gain_comp;
            model_in_r_[i] = std::isfinite(s) ? std::clamp(s, -64.0, 64.0) : 0.0;
          }
          NAM_SAMPLE* in_ptrs_r[1] = {model_in_r_.data()};
          NAM_SAMPLE* out_ptrs_r[1] = {dst_r};
          pair->right_dirty = true;
          pair->right->process(in_ptrs_r, out_ptrs_r, static_cast<int>(chunk));
          for (uint32_t i = 0; i < chunk; ++i) {
            dst_r[i] = (dst_r[i] - pair->dc_offset) * pair->output_gain_comp;
          }
        }
      }
    };

    run_pair(active_model_, amp_l_.data(), amp_r_.data());

    if (fading_model_ && fade_pos_ < fade_len_) {
      run_pair(fading_model_, fade_l_.data(), fade_r_.data());
      const double inv_len = 1.0 / static_cast<double>(std::max(1u, fade_len_));
      for (uint32_t i = 0; i < chunk; ++i) {
        const double alpha =
            std::min(1.0, static_cast<double>(fade_pos_ + i + 1) * inv_len);
        amp_l_[i] = fade_l_[i] + alpha * (amp_l_[i] - fade_l_[i]);
        if (!mono_mode_) {
          amp_r_[i] = fade_r_[i] + alpha * (amp_r_[i] - fade_r_[i]);
        }
      }
      fade_pos_ += chunk;
      if (fade_pos_ >= fade_len_) {
        retired_.retire(fading_model_);
        fading_model_ = nullptr;
      }
    }

    // 3. Post-NAM Tone Stack + Enable/Bypass mix + NaN/Inf guard + Auto-sleep
    bool chunk_quiet = !any_non_silent;
    const double target_mix = enabled_ ? 1.0 : 0.0;
    const double target_master = db_to_linear(master_db_);
    const bool master_active =
        (std::abs(master_db_) > 1.0e-5) || !master_smoother_.settled(target_master);

    for (uint32_t i = 0; i < chunk; ++i) {
      const double wet_mix = mix_smoother_.next(target_mix);
      const double master_g = master_smoother_.next(target_master);
      double y_l = ch_[0].dc_block.process(sanitize_double(amp_l_[i]));
      if (bass_on_) {
        y_l = ch_[0].bass.process(y_l, bass_coeffs_);
      }
      if (mid_on_) {
        y_l = ch_[0].mid.process(y_l, mid_coeffs_);
      }
      if (treble_on_) {
        y_l = ch_[0].treble.process(y_l, treble_coeffs_);
      }
      if (presence_on_) {
        y_l = ch_[0].presence.process(y_l, presence_coeffs_);
      }

      double y_r = y_l;
      if (!mono_mode_) {
        y_r = ch_[1].dc_block.process(sanitize_double(amp_r_[i]));
        if (bass_on_) {
          y_r = ch_[1].bass.process(y_r, bass_coeffs_);
        }
        if (mid_on_) {
          y_r = ch_[1].mid.process(y_r, mid_coeffs_);
        }
        if (treble_on_) {
          y_r = ch_[1].treble.process(y_r, treble_coeffs_);
        }
        if (presence_on_) {
          y_r = ch_[1].presence.process(y_r, presence_coeffs_);
        }
        if (stereo_warm_pos_ < stereo_warm_len_) {
          const double alpha = std::min(
              1.0, static_cast<double>(stereo_warm_pos_ + i + 1) /
                       static_cast<double>(std::max(1u, stereo_warm_len_)));
          y_r = y_l + alpha * (y_r - y_l);
        }
      }
      if (master_active) {
        y_l *= master_g;
        y_r *= master_g;
      }

      if (std::abs(y_l) >= kSleepThreshold || std::abs(y_r) >= kSleepThreshold) {
        chunk_quiet = false;
      }

      out_l[i] = static_cast<float>(raw_l_[i] + wet_mix * (y_l - raw_l_[i]));
      out_r[i] = static_cast<float>(raw_r_[i] + wet_mix * (y_r - raw_r_[i]));
    }
    if (!mono_mode_ && stereo_warm_pos_ < stereo_warm_len_) {
      stereo_warm_pos_ = std::min(stereo_warm_len_, stereo_warm_pos_ + chunk);
    }

    if (chunk_quiet) {
      sleep_cnt_ += chunk;
      if (sleep_cnt_ >= sleep_hold_) {
        is_sleeping_ = true;
        mono_mode_ = true;
        had_mono_signal_ = false;
        ch_[0].reset();
        ch_[1].reset();
        if (active_model_) {
          active_model_->resampler.reset();
        }
      }
    } else {
      sleep_cnt_ = 0;
    }
  }

  void update_filters(double tight_pct,
                      double bass,
                      double mid,
                      double treble,
                      double presence) noexcept {
    tight_on_ = tight_pct > 0.5;
    const double tight_hz = 20.0 + (tight_pct * 0.01) * 240.0;  // 20..260 Hz
    pre_hp_coeffs_ = BiquadCoeffs::make_hp2(sample_rate_, tight_hz);

    const double bass_db = (bass - 5.0) * 1.6;        // -8..+8 dB
    const double mid_db = (mid - 5.0) * 1.6;          // -8..+8 dB
    const double treble_db = (treble - 5.0) * 1.6;    // -8..+8 dB
    const double pres_db = (presence - 5.0) * 1.2;    // -6..+6 dB

    bass_on_ = std::abs(bass_db) > 0.02;
    mid_on_ = std::abs(mid_db) > 0.02;
    treble_on_ = std::abs(treble_db) > 0.02;
    presence_on_ = std::abs(pres_db) > 0.02;

    bass_coeffs_ = BiquadCoeffs::make_lowshelf(sample_rate_, 120.0, 0.7071, bass_db);
    mid_coeffs_ = BiquadCoeffs::make_peak(sample_rate_, 800.0, 0.85, mid_db);
    treble_coeffs_ = BiquadCoeffs::make_highshelf(sample_rate_, 2800.0, 0.7071, treble_db);
    presence_coeffs_ = BiquadCoeffs::make_peak(sample_rate_, 4200.0, 0.85, pres_db);

    ch_[0].dc_block.set_cutoff(sample_rate_, 10.0);
    ch_[1].dc_block.set_cutoff(sample_rate_, 10.0);
    sleep_hold_ = static_cast<uint32_t>(std::max(64.0, std::floor(0.5 * sample_rate_)));
  }

  double sample_rate_ = 48000.0;
  bool enabled_ = true;
  double gain_pct_ = 50.0;
  double bass_ = 5.0;
  double mid_ = 5.0;
  double treble_ = 5.0;
  double tight_pct_ = 0.0;
  double presence_ = 5.0;
  double master_db_ = 0.0;

  OnePoleSmoother mix_smoother_;
  OnePoleSmoother gain_smoother_;
  OnePoleSmoother bass_smoother_;
  OnePoleSmoother mid_smoother_;
  OnePoleSmoother treble_smoother_;
  OnePoleSmoother tight_smoother_;
  OnePoleSmoother presence_smoother_;
  OnePoleSmoother master_smoother_;

  bool tight_on_ = false;
  bool bass_on_ = false;
  bool mid_on_ = false;
  bool treble_on_ = false;
  bool presence_on_ = false;
  BiquadCoeffs pre_hp_coeffs_;
  BiquadCoeffs bass_coeffs_;
  BiquadCoeffs mid_coeffs_;
  BiquadCoeffs treble_coeffs_;
  BiquadCoeffs presence_coeffs_;

  std::array<double, kChunkSize> raw_l_{};
  std::array<double, kChunkSize> raw_r_{};
  std::array<double, kChunkSize> pre_l_{};
  std::array<double, kChunkSize> pre_r_{};
  std::array<double, kChunkSize> model_in_l_{};
  std::array<double, kChunkSize> model_in_r_{};
  std::array<double, kChunkSize> amp_l_{};
  std::array<double, kChunkSize> amp_r_{};
  std::array<double, kChunkSize> fade_l_{};
  std::array<double, kChunkSize> fade_r_{};

  ChannelState ch_[2];
  bool mono_mode_ = true;
  bool had_mono_signal_ = false;
  uint32_t stereo_warm_pos_ = 0;
  uint32_t stereo_warm_len_ = 0;
  uint32_t sleep_cnt_ = 0;
  uint32_t sleep_hold_ = 24000;
  bool is_sleeping_ = false;

  std::atomic<ModelPair*> pending_model_{nullptr};
  ModelPair* active_model_ = nullptr;
  ModelPair* fading_model_ = nullptr;
  uint32_t fade_pos_ = 0;
  uint32_t fade_len_ = 0;
  std::atomic<bool> has_active_model_{false};
  std::atomic<bool> active_model_is_a2_{false};
  std::atomic<NamFormat> active_model_format_{NamFormat::kNone};
  std::atomic<uint32_t> active_latency_{0};
  RetireRing<ModelPair, 64> retired_;
};

}  // namespace rt_amp::dsp
