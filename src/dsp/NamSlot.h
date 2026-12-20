#pragma once

#include "assets/FactoryAssets.h"
#include "dsp/Biquad.h"
#include "dsp/NamActivationInit.h"
#include "dsp/NamResampler.h"

#include <NAM/dsp.h>
#include <NAM/get_dsp.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <memory>

namespace rt_amp::dsp {

// Reusable zero-latency lock-free NeuralAmpModelerCore slot with DC offset calibration,
// loudness compensation, mono/stereo auto-detection, 10 ms swap crossfade, and -110 dBFS sleep.
class NamSlot {
 public:
  static constexpr uint32_t kChunkSize = 256;

  ~NamSlot() {
    delete pending_model_.exchange(nullptr, std::memory_order_acquire);
    delete active_model_;
    delete fading_model_;
    retired_.drain();
  }

  void prepare(double sample_rate) noexcept {
    sample_rate_ = std::max(8000.0, sample_rate);
    retired_.drain();

    auto reset_pair = [&](ModelPair* pair) {
      if (!pair) {
        return;
      }
      configure_pair(*pair, sample_rate_);
    };
    reset_pair(active_model_);
    reset_pair(pending_model_.load(std::memory_order_acquire));
    sleep_hold_ = static_cast<uint32_t>(std::max(64.0, std::floor(0.5 * sample_rate_)));
    dc_block_[0].set_cutoff(sample_rate_, 10.0);
    dc_block_[1].set_cutoff(sample_rate_, 10.0);

    commit_pending_immediately();
    reset();
  }

  void reset() noexcept {
    dc_block_[0].reset();
    dc_block_[1].reset();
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

  bool load_from_file(const std::filesystem::path& path) {
    retired_.drain();
    if (path.empty()) {
      clear();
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
      pair->input_gain_comp = compute_input_level_comp(*pair->left);
      pair->output_gain_comp = compute_level_comp(*pair->left);
      configure_pair(*pair, sample_rate_);
      publish_model(pair.release());
      return true;
    } catch (...) {
      return false;
    }
  }

  bool load_from_embedded_blob(uint32_t blob_nam_index,
                               double input_trim_db = 0.0,
                               double output_trim_db = 0.0) {
    retired_.drain();
    assets::EmbeddedNamView view{};
    if (!assets::get_embedded_nam(blob_nam_index, view)) {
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
      pair->input_gain_comp = db_to_linear(input_trim_db);
      pair->output_gain_comp =
          compute_level_comp(*pair->left) * db_to_linear(output_trim_db);
      configure_pair(*pair, sample_rate_);
      publish_model(pair.release());
      return true;
    } catch (...) {
      return false;
    }
  }

  void clear() {
    retired_.drain();
    publish_model(new ModelPair());
  }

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
    active_latency_.store(active_model_ ? active_model_->resampler.latency_samples() : 0u,
                          std::memory_order_relaxed);
    retired_.drain();
  }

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

  // Promotes any queued pending model on the audio thread with crossfade, or retires when clearing/activating from empty.
  bool poll_pending_rt() noexcept {
    if (pending_model_.load(std::memory_order_acquire) != nullptr) {
      if (ModelPair* next = pending_model_.exchange(nullptr, std::memory_order_acquire)) {
        if (fading_model_) {
          retired_.retire(fading_model_);
          fading_model_ = nullptr;
        }
        const bool had_real_active = (active_model_ && active_model_->left != nullptr);
        const bool has_real_next = (next->left != nullptr);
        if (had_real_active && has_real_next) {
          fading_model_ = active_model_;
          fade_len_ = static_cast<uint32_t>(std::max(1.0, std::round(0.010 * sample_rate_)));
          fade_pos_ = 0;
        } else {
          if (active_model_) {
            retired_.retire(active_model_);
          }
          fade_len_ = 0;
          fade_pos_ = 0;
        }
        active_model_ = next;
        has_active_model_.store(has_real_next, std::memory_order_release);
        active_latency_.store(active_model_ ? active_model_->resampler.latency_samples() : 0u,
                              std::memory_order_relaxed);
        is_sleeping_ = false;
        sleep_cnt_ = 0;
      }
    }
    return has_active_model_.load(std::memory_order_acquire);
  }

  void set_normalize_enabled(bool enabled) noexcept {
    normalize_enabled_.store(enabled, std::memory_order_relaxed);
  }
  bool normalize_enabled() const noexcept {
    return normalize_enabled_.load(std::memory_order_relaxed);
  }

  bool has_model() const noexcept { return has_active_model_.load(std::memory_order_acquire); }
  uint32_t latency_samples() const noexcept {
    return active_latency_.load(std::memory_order_relaxed);
  }

  void process(const float* in_l,
               const float* in_r,
               float* out_l,
               float* out_r,
               uint32_t nframes,
               double input_gain = 1.0,
               double output_gain = 1.0) noexcept {
    poll_pending_rt();

    uint32_t offset = 0;
    while (offset < nframes) {
      const uint32_t chunk = std::min(kChunkSize, nframes - offset);
      process_chunk(in_l + offset, in_r + offset, out_l + offset, out_r + offset, chunk,
                    input_gain, output_gain);
      offset += chunk;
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
    bool left_dirty = false;
    bool right_dirty = false;
    NamResamplerPair resampler;
  };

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
    std::array<NAM_SAMPLE, kChunkSize> tmp_l{};
    std::array<NAM_SAMPLE, kChunkSize> tmp_r{};
    NAM_SAMPLE* in_ptrs[1] = {zero_in.data()};
    NAM_SAMPLE* out_l[1] = {tmp_l.data()};
    NAM_SAMPLE* out_r[1] = {tmp_r.data()};
    for (int iter = 0; iter < 32; ++iter) {
      pair.left->process(in_ptrs, out_l, static_cast<int>(kChunkSize));
      pair.right->process(in_ptrs, out_r, static_cast<int>(kChunkSize));
    }
    double sum = 0.0;
    for (uint32_t i = 0; i < kChunkSize; ++i) {
      sum += static_cast<double>(tmp_l[i]);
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

  static double compute_level_comp(nam::DSP& dsp) noexcept {
    if (dsp.HasLoudness()) {
      const double l_db = dsp.GetLoudness();
      if (std::isfinite(l_db)) {
        return db_to_linear(std::clamp(-18.0 - l_db, -24.0, 24.0));
      }
    }
    return 1.0;
  }

  void publish_model(ModelPair* next) noexcept {
    delete pending_model_.exchange(next, std::memory_order_acq_rel);
  }

  void process_chunk(const float* in_l,
                     const float* in_r,
                     float* out_l,
                     float* out_r,
                     uint32_t chunk,
                     double input_gain,
                     double output_gain) noexcept {
    bool any_non_silent = false;
    bool chunk_stereo = false;
    for (uint32_t i = 0; i < chunk; ++i) {
      const double sl = static_cast<double>(sanitize_sample(in_l[i]));
      const double sr = static_cast<double>(sanitize_sample(in_r[i]));
      pre_l_[i] = sl * input_gain;
      pre_r_[i] = sr * input_gain;
      if (std::abs(sl) >= kSleepThreshold || std::abs(sr) >= kSleepThreshold) {
        any_non_silent = true;
      }
      if (std::abs(sl - sr) > 1.0e-7) {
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
        dc_block_[1] = dc_block_[0];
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
      for (uint32_t i = 0; i < chunk; ++i) {
        out_l[i] = 0.0f;
        out_r[i] = 0.0f;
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
      const bool norm_on = normalize_enabled_.load(std::memory_order_relaxed);
      const double in_comp = norm_on ? pair->input_gain_comp : 1.0;
      const double out_comp = norm_on ? pair->output_gain_comp : 1.0;
      for (uint32_t i = 0; i < chunk; ++i) {
        const double sl = pre_l_[i] * in_comp;
        pair_in_l_[i] = std::isfinite(sl) ? std::clamp(sl, -64.0, 64.0) : 0.0;
        if (!mono_mode_) {
          const double sr = pre_r_[i] * in_comp;
          pair_in_r_[i] = std::isfinite(sr) ? std::clamp(sr, -64.0, 64.0) : 0.0;
        }
      }
      double* src_l = pair_in_l_.data();
      double* src_r = pair_in_r_.data();
      if (pair->resampler.is_active()) {
        pair->resampler.process_channel(
            0u, src_l, dst_l, chunk, kChunkSize,
            [&](const double* sub_in, double* sub_out, uint32_t sub_frames) noexcept {
              std::array<NAM_SAMPLE, kChunkSize> safe_in{};
              const uint32_t n = std::min(sub_frames, kChunkSize);
              for (uint32_t i = 0; i < n; ++i) {
                safe_in[i] = std::isfinite(sub_in[i]) ? std::clamp(sub_in[i], -64.0, 64.0) : 0.0;
              }
              NAM_SAMPLE* in_ptrs[1] = {safe_in.data()};
              NAM_SAMPLE* out_ptrs[1] = {sub_out};
              pair->left_dirty = true;
              pair->left->process(in_ptrs, out_ptrs, static_cast<int>(n));
              for (uint32_t i = 0; i < n; ++i) {
                sub_out[i] = (sub_out[i] - pair->dc_offset) * out_comp;
              }
            });
        if (!mono_mode_ && pair->right) {
          pair->resampler.process_channel(
              1u, src_r, dst_r, chunk, kChunkSize,
              [&](const double* sub_in, double* sub_out, uint32_t sub_frames) noexcept {
                std::array<NAM_SAMPLE, kChunkSize> safe_in{};
                const uint32_t n = std::min(sub_frames, kChunkSize);
                for (uint32_t i = 0; i < n; ++i) {
                  safe_in[i] = std::isfinite(sub_in[i]) ? std::clamp(sub_in[i], -64.0, 64.0) : 0.0;
                }
                NAM_SAMPLE* in_ptrs[1] = {safe_in.data()};
                NAM_SAMPLE* out_ptrs[1] = {sub_out};
                pair->right_dirty = true;
                pair->right->process(in_ptrs, out_ptrs, static_cast<int>(n));
                for (uint32_t i = 0; i < n; ++i) {
                  sub_out[i] = (sub_out[i] - pair->dc_offset) * out_comp;
                }
              });
        }
      } else {
        NAM_SAMPLE* in_ptrs_l[1] = {src_l};
        NAM_SAMPLE* out_ptrs_l[1] = {dst_l};
        pair->left_dirty = true;
        pair->left->process(in_ptrs_l, out_ptrs_l, static_cast<int>(chunk));
        for (uint32_t i = 0; i < chunk; ++i) {
          dst_l[i] = (dst_l[i] - pair->dc_offset) * out_comp;
        }
        if (!mono_mode_ && pair->right) {
          NAM_SAMPLE* in_ptrs_r[1] = {src_r};
          NAM_SAMPLE* out_ptrs_r[1] = {dst_r};
          pair->right_dirty = true;
          pair->right->process(in_ptrs_r, out_ptrs_r, static_cast<int>(chunk));
          for (uint32_t i = 0; i < chunk; ++i) {
            dst_r[i] = (dst_r[i] - pair->dc_offset) * out_comp;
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

    bool chunk_quiet = !any_non_silent;
    for (uint32_t i = 0; i < chunk; ++i) {
      double y_l = dc_block_[0].process(sanitize_double(amp_l_[i])) * output_gain;
      double y_r = y_l;
      if (!mono_mode_) {
        y_r = dc_block_[1].process(sanitize_double(amp_r_[i])) * output_gain;
        if (stereo_warm_pos_ < stereo_warm_len_) {
          const double alpha = std::min(
              1.0, static_cast<double>(stereo_warm_pos_ + i + 1) /
                       static_cast<double>(std::max(1u, stereo_warm_len_)));
          y_r = y_l + alpha * (y_r - y_l);
        }
      }
      if (std::abs(y_l) >= kSleepThreshold || std::abs(y_r) >= kSleepThreshold) {
        chunk_quiet = false;
      }
      out_l[i] = static_cast<float>(y_l);
      out_r[i] = static_cast<float>(y_r);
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
        dc_block_[0].reset();
        dc_block_[1].reset();
        if (active_model_) {
          active_model_->resampler.reset();
        }
      }
    } else {
      sleep_cnt_ = 0;
    }
  }

  double sample_rate_ = 48000.0;
  std::array<double, kChunkSize> pre_l_{};
  std::array<double, kChunkSize> pre_r_{};
  std::array<double, kChunkSize> pair_in_l_{};
  std::array<double, kChunkSize> pair_in_r_{};
  std::array<double, kChunkSize> amp_l_{};
  std::array<double, kChunkSize> amp_r_{};
  std::array<double, kChunkSize> fade_l_{};
  std::array<double, kChunkSize> fade_r_{};

  TptHpf1 dc_block_[2]{};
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
  std::atomic<bool> normalize_enabled_{true};
  std::atomic<bool> has_active_model_{false};
  std::atomic<uint32_t> active_latency_{0};
  RetireRing<ModelPair, 64> retired_;
};

}  // namespace rt_amp::dsp
