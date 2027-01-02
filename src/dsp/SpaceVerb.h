#pragma once

#include "dsp/Biquad.h"

#include <TwoStageFFTConvolver.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <vector>

namespace rt_amp::dsp {

// C++20 stereo reverb with 7 distinct musical algorithmic modes (16-channel Hadamard FDN,
// 4-stage stereo prime input diffusers, 8 quadrature LFOs, mode-voiced in-loop damping,
// classic Hall, input-bypassed dispersive Spring, dual-voice Shimmer +1 oct / +5th,
// golden-ratio Bloom, and pitch-stable Cloud) plus dedicated Custom Stereo WAV IR mode (up to 4s).
class SpaceVerb {
 public:
  static constexpr uint32_t kChunkSize = 256;
  static constexpr size_t kHeadBlockSize = 64;
  static constexpr size_t kTailBlockSize = 1024;
  static constexpr size_t kMaxReverbIrFrames = 192000;  // 4.0 s @ 48 kHz
  static constexpr size_t kFdnChannels = 16;
  static constexpr size_t kInputDiffStages = 4;
  static constexpr size_t kBloomDiffStages = 4;
  static constexpr size_t kLoopDiffStages = 8;
  static constexpr size_t kLfoPairs = 8;
  static constexpr size_t kSpringChannels = 4;
  static constexpr size_t kSpringStages = 12;
  static constexpr size_t kSpringBufSize = 32;
  static constexpr size_t kSpringMask = kSpringBufSize - 1u;
  static constexpr double kSpringDispA = 0.65;
  static constexpr size_t kShimApBuf = 2048;
  static constexpr size_t kShimApMask = kShimApBuf - 1u;

  ~SpaceVerb() {
    delete pending_ir_.exchange(nullptr, std::memory_order_acquire);
    delete active_ir_;
    delete fading_ir_;
    retired_.drain();
  }

  void prepare(double sample_rate) {
    const bool sr_changed = std::abs(sample_rate - sample_rate_) > 1.0;
    sample_rate_ = std::max(8000.0, sample_rate);
    retired_.drain();
    const double sr_scale = std::max(1.0, sample_rate_ / 48000.0);

    size_t ap_sz = 16384u;
    while (static_cast<double>(ap_sz) < 16384.0 * sr_scale) {
      ap_sz <<= 1u;
    }
    ap_mask_ = ap_sz - 1u;
    for (auto& buf : ap_in_l_) {
      buf.assign(ap_sz, 0.0);
    }
    for (auto& buf : ap_in_r_) {
      buf.assign(ap_sz, 0.0);
    }
    for (auto& buf : ap_bloom_l_) {
      buf.assign(ap_sz, 0.0);
    }
    for (auto& buf : ap_bloom_r_) {
      buf.assign(ap_sz, 0.0);
    }
    for (auto& buf : ap_loop_) {
      buf.assign(ap_sz, 0.0);
    }

    size_t pd_sz = 16384u;
    while (static_cast<double>(pd_sz) < 0.35 * sample_rate_ + 256.0) {
      pd_sz <<= 1u;
    }
    pd_mask_ = pd_sz - 1u;
    pd_l_.assign(pd_sz, 0.0);
    pd_r_.assign(pd_sz, 0.0);

    size_t fdn_sz = 16384u;
    while (static_cast<double>(fdn_sz) < 0.55 * sample_rate_ + 512.0) {
      fdn_sz <<= 1u;
    }
    fdn_mask_ = fdn_sz - 1u;
    for (auto& buf : fdn_buf_) {
      buf.assign(fdn_sz, 0.0);
    }

    size_t shim_sz = 16384u;
    while (static_cast<double>(shim_sz) < 4.0 * 0.115 * sample_rate_ + 256.0) {
      shim_sz <<= 1u;
    }
    shim_mask_ = shim_sz - 1u;
    shim_buf_l_.assign(shim_sz, 0.0);
    shim_buf_r_.assign(shim_sz, 0.0);

    shim_win_l_ = std::clamp(std::round(0.112 * sample_rate_), 2048.0, 12288.0);
    shim_win_r_ = std::clamp(std::round(0.123 * sample_rate_), 2304.0, 13824.0);
    shim_hp_c_ = std::exp(-kTwoPi * std::min(240.0, sample_rate_ * 0.4) / sample_rate_);
    shim_lp_c_ = 1.0 - std::exp(-kTwoPi * std::min(8800.0, sample_rate_ * 0.42) / sample_rate_);
    shim_env_atk_c_ = 1.0 - std::exp(-1.0 / std::max(1.0, 0.045 * sample_rate_));
    shim_env_rel_c_ = 1.0 - std::exp(-1.0 / std::max(1.0, 0.320 * sample_rate_));
    shim_in_atk_c_ = 1.0 - std::exp(-1.0 / std::max(1.0, 0.005 * sample_rate_));
    shim_in_rel_c_ = 1.0 - std::exp(-1.0 / std::max(1.0, 0.180 * sample_rate_));

    // Post-FDN stereo chorus buffer for pitch-stable Cloud modulation (zero loop detune!)
    size_t cld_sz = 1024u;
    while (static_cast<double>(cld_sz) < 0.024 * sample_rate_ + 64.0) {
      cld_sz <<= 1u;
    }
    cloud_mask_ = cld_sz - 1u;
    cloud_buf_l_.assign(cld_sz, 0.0);
    cloud_buf_r_.assign(cld_sz, 0.0);
    cloud_lfo_inc_ = kTwoPi * 0.42 / sample_rate_;
    spring_m_ = std::clamp<size_t>(
        static_cast<size_t>(std::llround(sample_rate_ / 8000.0)), 1u, kSpringBufSize - 2u);
    shim_ap_d_[0][0] = std::clamp<size_t>(
        static_cast<size_t>(std::llround(211.0 * sr_scale)), 17u, kShimApBuf - 8u);
    shim_ap_d_[0][1] = std::clamp<size_t>(
        static_cast<size_t>(std::llround(353.0 * sr_scale)), 17u, kShimApBuf - 8u);
    shim_ap_d_[1][0] = std::clamp<size_t>(
        static_cast<size_t>(std::llround(229.0 * sr_scale)), 17u, kShimApBuf - 8u);
    shim_ap_d_[1][1] = std::clamp<size_t>(
        static_cast<size_t>(std::llround(379.0 * sr_scale)), 17u, kShimApBuf - 8u);

    enable_smoother_.set_tau(0.008, sample_rate_);
    mix_smoother_.set_tau(0.008, sample_rate_);
    size_smoother_.set_tau(0.025, sample_rate_);
    decay_smoother_.set_tau(0.015, sample_rate_);
    predelay_smoother_.set_tau(0.020, sample_rate_);
    damp_smoother_.set_tau(0.015, sample_rate_);
    low_cut_smoother_.set_tau(0.015, sample_rate_);
    hi_cut_smoother_.set_tau(0.015, sample_rate_);
    character_smoother_.set_tau(0.015, sample_rate_);
    freeze_smoother_.set_tau(0.015, sample_rate_);

    er_lp_c_ = 1.0 - std::exp(-kTwoPi * std::min(5800.0, sample_rate_ * 0.40) / sample_rate_);
    duck_atk_c_ = 1.0 - std::exp(-1.0 / std::max(1.0, 0.008 * sample_rate_));
    duck_rel_c_ = 1.0 - std::exp(-1.0 / std::max(1.0, 0.160 * sample_rate_));
    wet_mud_c_ = BiquadCoeffs::make_peak(sample_rate_, 380.0, 1.1, -1.8);
    spring_res_c_ = BiquadCoeffs::make_peak(sample_rate_, 1350.0, 1.8, 3.0);

    if (sr_changed && raw_ir_.valid) {
      rebuild_ir_from_raw(raw_ir_);
    }

    snap_targets();
    commit_pending_immediately();
    reset();
  }

  void set_enabled(bool enabled) noexcept { enabled_ = enabled; }
  void set_trails(bool trails) noexcept { trails_ = trails; }
  void set_mix_pct(double pct) noexcept { mix_pct_ = std::clamp(pct, 0.0, 100.0); }
  void set_size_pct(double pct) noexcept { size_pct_ = std::clamp(pct, 0.0, 100.0); }
  void set_decay_sec(double sec) noexcept { decay_sec_ = std::clamp(sec, 0.2, 16.0); }
  void set_predelay_ms(double ms) noexcept { predelay_ms_ = std::clamp(ms, 0.0, 250.0); }
  void set_damp_pct(double pct) noexcept { damp_pct_ = std::clamp(pct, 0.0, 100.0); }
  void set_low_cut_hz(double hz) noexcept { low_cut_hz_ = std::clamp(hz, 20.0, 1000.0); }
  void set_hi_cut_hz(double hz) noexcept { hi_cut_hz_ = std::clamp(hz, 1000.0, 20000.0); }
  void set_character_pct(double pct) noexcept { character_pct_ = std::clamp(pct, 0.0, 100.0); }
  void set_use_custom_ir(bool use_ir) noexcept { use_ir_ = use_ir; }
  bool is_using_custom_ir() const noexcept { return use_ir_; }
  void set_mode(int mode) noexcept { mode_ = std::clamp(mode, 0, 6); }
  void set_freeze(bool freeze) noexcept { freeze_ = freeze; }
  void set_shimmer_dark(bool dark) noexcept { shimmer_dark_ = dark; }
  void set_duck(bool duck) noexcept { duck_ = duck; }
  bool is_frozen() const noexcept { return freeze_; }

  bool load_custom_ir_file(const std::filesystem::path& path) {
    retired_.drain();
    if (path.empty()) {
      clear_custom_ir();
      return true;
    }
    RawIrData raw;
    if (!parse_wav(path, raw)) {
      return false;
    }
    raw_ir_ = std::move(raw);
    return rebuild_ir_from_raw(raw_ir_);
  }

  bool load_custom_ir_samples(const float* samples_interleaved,
                              size_t num_frames,
                              uint32_t channels,
                              double src_sr) {
    retired_.drain();
    if (!samples_interleaved || num_frames == 0 || (channels != 1 && channels != 2) ||
        !(src_sr > 0.0)) {
      return false;
    }
    RawIrData raw;
    raw.valid = true;
    raw.channels = channels;
    raw.src_sr = src_sr;
    const size_t clamped = std::min(num_frames, size_t(524288));
    raw.samples.assign(samples_interleaved, samples_interleaved + clamped * channels);
    raw_ir_ = std::move(raw);
    return rebuild_ir_from_raw(raw_ir_);
  }

  void clear_custom_ir() {
    retired_.drain();
    raw_ir_ = {};
    delete pending_ir_.exchange(new IrSlot(), std::memory_order_acq_rel);
  }

  void commit_pending_immediately() {
    if (IrSlot* next = pending_ir_.exchange(nullptr, std::memory_order_acquire)) {
      delete fading_ir_;
      fading_ir_ = nullptr;
      delete active_ir_;
      active_ir_ = next;
    } else {
      delete fading_ir_;
      fading_ir_ = nullptr;
      if (raw_ir_.valid) {
        if (rebuild_ir_from_raw(raw_ir_)) {
          if (IrSlot* rebuilt = pending_ir_.exchange(nullptr, std::memory_order_acquire)) {
            delete active_ir_;
            active_ir_ = rebuilt;
          }
        }
      }
    }
    ir_fade_pos_ = 0;
    ir_fade_len_ = 0;
    has_ir_.store(active_ir_ && active_ir_->valid, std::memory_order_release);
    retired_.drain();
  }

  void promote_pending_rt_instant() noexcept {
    if (IrSlot* next = pending_ir_.exchange(nullptr, std::memory_order_acquire)) {
      if (fading_ir_) {
        retired_.retire(fading_ir_);
        fading_ir_ = nullptr;
      }
      if (active_ir_) {
        retired_.retire(active_ir_);
      }
      active_ir_ = next;
      has_ir_.store(active_ir_ && active_ir_->valid, std::memory_order_release);
      ir_fade_pos_ = 0;
      ir_fade_len_ = 0;
      is_sleeping_ = false;
      sleep_cnt_ = 0;
    } else if (fading_ir_) {
      retired_.retire(fading_ir_);
      fading_ir_ = nullptr;
      ir_fade_pos_ = 0;
      ir_fade_len_ = 0;
    }
  }

  bool has_custom_ir() const noexcept { return has_ir_.load(std::memory_order_acquire); }

  void snap_targets() noexcept {
    enable_smoother_.snap(enabled_ ? 1.0 : 0.0);
    mix_smoother_.snap(mix_pct_ * 0.01);
    size_smoother_.snap(size_pct_ * 0.01);
    decay_smoother_.snap(decay_sec_);
    predelay_smoother_.snap(predelay_ms_);
    damp_smoother_.snap(damp_pct_ * 0.01);
    low_cut_smoother_.snap(low_cut_hz_);
    hi_cut_smoother_.snap(hi_cut_hz_);
    character_smoother_.snap(character_pct_ * 0.01);
    freeze_smoother_.snap(freeze_ ? 1.0 : 0.0);
    last_mode_ = mode_;
    update_coeffs(size_pct_ * 0.01, decay_sec_, predelay_ms_, damp_pct_ * 0.01,
                  character_pct_ * 0.01, hi_cut_hz_, mode_);
    update_wet_eq_coeffs(low_cut_hz_, hi_cut_hz_);
  }

  void reset() noexcept {
    clear_algo_tail_state();
    w_ap_ = 0;
    w_pd_ = 0;
    w_fdn_ = 0;
    lfo_cnt_ = 0;
    for (size_t k = 0; k < kLfoPairs; ++k) {
      lfo_ph_[k] = static_cast<double>(k) * 0.81;
      m_sin_[k] = 0.0;
      dm_sin_[k] = 0.0;
      m_cos_[k] = 0.0;
      dm_cos_[k] = 0.0;
      rot_c_[k] = 1.0;
      drot_c_[k] = 0.0;
      rot_s_[k] = 0.0;
      drot_s_[k] = 0.0;
    }
    duck_env_ = 0.0;
    shim_w_ = 0;
    shim_phase_l_ = 0.0;
    shim_phase_r_ = 0.125;
    ir_lp_l_ = 0.0;
    ir_lp_r_ = 0.0;
    flush_ir_slot(active_ir_);
    cleared_on_bypass_ = false;
    is_sleeping_ = true;
    ir_fade_pos_ = ir_fade_len_;
    if (fading_ir_) {
      retired_.retire(fading_ir_);
      fading_ir_ = nullptr;
    }
  }

  void process(const float* in_l,
               const float* in_r,
               float* out_l,
               float* out_r,
               uint32_t nframes,
               bool parallel_add = false) noexcept {
    if (IrSlot* next = pending_ir_.exchange(nullptr, std::memory_order_acquire)) {
      if (fading_ir_) {
        retired_.retire(fading_ir_);
        fading_ir_ = nullptr;
      }
      if (active_ir_) {
        fading_ir_ = active_ir_;
        ir_fade_len_ = static_cast<uint32_t>(std::max(1.0, std::round(0.010 * sample_rate_)));
        ir_fade_pos_ = 0;
      } else {
        ir_fade_len_ = 0;
        ir_fade_pos_ = 0;
      }
      active_ir_ = next;
      has_ir_.store(active_ir_ && active_ir_->valid, std::memory_order_release);
      is_sleeping_ = false;
      sleep_cnt_ = 0;
    }

    const double target_enable = enabled_ ? 1.0 : 0.0;
    if (!enabled_ && enable_smoother_.settled(0.0) && (!trails_ || is_sleeping_)) {
      if (!trails_ && !cleared_on_bypass_) {
        clear_algo_tail_state();
        is_sleeping_ = true;
        cleared_on_bypass_ = true;
      }
      if (!parallel_add) {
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
      }
      return;
    }
    cleared_on_bypass_ = false;

    const bool use_custom_ir = (use_ir_ && active_ir_ && active_ir_->valid);
    if (use_custom_ir) {
      uint32_t offset = 0;
      while (offset < nframes) {
        const uint32_t chunk = std::min(kChunkSize, nframes - offset);
        process_custom_ir_chunk(in_l + offset, in_r + offset, out_l + offset, out_r + offset,
                                chunk, parallel_add);
        offset += chunk;
      }
      return;
    }

    const double target_mix = mix_pct_ * 0.01;
    const double target_size = size_pct_ * 0.01;
    const double target_damp = damp_pct_ * 0.01;
    const double target_char = character_pct_ * 0.01;
    const int eff_mode = std::clamp(mode_, 0, 6);

    const bool dry_wet_fixed =
        enable_smoother_.settled(target_enable) && mix_smoother_.settled(target_mix);
    double fixed_dry_g = 1.0;
    double fixed_wet_g = 0.0;
    if (dry_wet_fixed) {
      compute_mix_gains(target_enable, target_mix, fixed_dry_g, fixed_wet_g);
      if (trails_ && !enabled_) {
        double dummy_d = 1.0;
        compute_mix_gains(1.0, target_mix, dummy_d, fixed_wet_g);
      }
    }
    const bool block_params_moving =
        (eff_mode != last_mode_) || (shimmer_dark_ != last_shimmer_dark_) ||
        !size_smoother_.settled(target_size) ||
        !decay_smoother_.settled(decay_sec_) || !predelay_smoother_.settled(predelay_ms_) ||
        !damp_smoother_.settled(target_damp) || !character_smoother_.settled(target_char) ||
        !hi_cut_smoother_.settled(hi_cut_hz_);
    const bool eq_moving =
        !low_cut_smoother_.settled(low_cut_hz_) || !hi_cut_smoother_.settled(hi_cut_hz_);

    for (uint32_t i = 0; i < nframes; ++i) {
      const bool mode_changed = (eff_mode != last_mode_) || (shimmer_dark_ != last_shimmer_dark_);
      const bool params_moving = mode_changed || !size_smoother_.settled(target_size) ||
                                 !decay_smoother_.settled(decay_sec_) ||
                                 !predelay_smoother_.settled(predelay_ms_) ||
                                 !damp_smoother_.settled(target_damp) ||
                                 !character_smoother_.settled(target_char) ||
                                 !hi_cut_smoother_.settled(hi_cut_hz_);

      const double en = enable_smoother_.next(target_enable);
      const double mix = mix_smoother_.next(target_mix);
      const double sz = size_smoother_.next(target_size);
      const double dec = decay_smoother_.next(decay_sec_);
      const double pd = predelay_smoother_.next(predelay_ms_);
      const double dmp = damp_smoother_.next(target_damp);
      const double ch = character_smoother_.next(target_char);
      const double lc_hz = low_cut_smoother_.next(low_cut_hz_);
      const double hc_hz = hi_cut_smoother_.next(hi_cut_hz_);
      const double frz = freeze_smoother_.next(freeze_ ? 1.0 : 0.0);
      if (mode_changed || (params_moving && (i & 15u) == 0u)) {
        last_mode_ = eff_mode;
        last_shimmer_dark_ = shimmer_dark_;
        update_coeffs(sz, dec, pd, dmp, ch, hc_hz, eff_mode);
      }
      if (eq_moving && (i & 15u) == 0u) {
        update_wet_eq_coeffs(lc_hz, hc_hz);
      }

      const double raw_l = static_cast<double>(sanitize_sample(in_l[i]));
      const double raw_r = static_cast<double>(sanitize_sample(in_r[i]));
      const bool sending = (en > 1.0e-6);

      if (sending && (freeze_ || std::abs(raw_l) >= kSleepThreshold || std::abs(raw_r) >= kSleepThreshold)) {
        is_sleeping_ = false;
        algo_dirty_ = true;
        sleep_cnt_ = 0;
      }

      if (is_sleeping_) {
        if (!parallel_add) {
          out_l[i] = static_cast<float>(raw_l);
          out_r[i] = static_cast<float>(raw_r);
        }
        continue;
      }

      if (lfo_cnt_ == 0u) {
        for (size_t k = 0; k < kLfoPairs; ++k) {
          lfo_ph_[k] += lfo_inc16_[k];
          if (lfo_ph_[k] >= kTwoPi) {
            lfo_ph_[k] -= kTwoPi;
          }
          const double t_sin = std::sin(lfo_ph_[k]) * mod_smp_;
          const double t_cos = std::cos(lfo_ph_[k]) * mod_smp_;
          dm_sin_[k] = (t_sin - m_sin_[k]) * 0.0625;
          dm_cos_[k] = (t_cos - m_cos_[k]) * 0.0625;
          // Time-varying orthogonal Givens rotation angles (movement without pitch wobble)
          const double theta = std::sin(lfo_ph_[k]) * rot_depth_;
          const double tc = std::cos(theta);
          const double ts = std::sin(theta);
          drot_c_[k] = (tc - rot_c_[k]) * 0.0625;
          drot_s_[k] = (ts - rot_s_[k]) * 0.0625;
        }
      }
      lfo_cnt_ = (lfo_cnt_ + 1u) & 15u;
      for (size_t k = 0; k < kLfoPairs; ++k) {
        m_sin_[k] += dm_sin_[k];
        m_cos_[k] += dm_cos_[k];
        rot_c_[k] += drot_c_[k];
        rot_s_[k] += drot_s_[k];
      }

      pd_l_[w_pd_] = raw_l * en + kAntiDenorm;
      pd_r_[w_pd_] = raw_r * en + kAntiDenorm;
      const double p_l = pd_l_[(w_pd_ - pd_smp_l_) & pd_mask_];
      const double p_r = pd_r_[(w_pd_ - pd_smp_r_) & pd_mask_];

      // Spring (mode 3): bypass all 4 smooth input diffusers so pick attacks hit the tank
      // directly for authentic percussive surf drip.
      double s_l_feed = p_l;
      double s_r = p_r;
      double er_l = 0.0;
      double er_r = 0.0;
      if (eff_mode != 3) {
        // 4-stage stereo prime input diffusers (smooths guitar pick transient without combiness)
        const double dl0 = run_allpass(ap_in_l_[0], ap_in_d_l_[0], diff_g1_, p_l);
        const double dl1 = run_allpass(ap_in_l_[1], ap_in_d_l_[1], diff_g1_, dl0);
        const double dl2 = run_allpass(ap_in_l_[2], ap_in_d_l_[2], diff_g2_, dl1);
        s_l_feed = run_allpass(ap_in_l_[3], ap_in_d_l_[3], diff_g2_, dl2);

        const double dr0 = run_allpass(ap_in_r_[0], ap_in_d_r_[0], diff_g1_, p_r);
        const double dr1 = run_allpass(ap_in_r_[1], ap_in_d_r_[1], diff_g1_, dr0);
        const double dr2 = run_allpass(ap_in_r_[2], ap_in_d_r_[2], diff_g2_, dr1);
        s_r = run_allpass(ap_in_r_[3], ap_in_d_r_[3], diff_g2_, dr2);

        // Discrete stereo Early Reflections (prime-spaced room taps + subtle diffuser blend)
        if (er_level_ > 0.001) {
          const double er_tap_l =
              0.42 * pd_l_[(w_pd_ - er_tap_l_[0]) & pd_mask_] -
              0.34 * pd_r_[(w_pd_ - er_tap_l_[1]) & pd_mask_] +
              0.26 * pd_l_[(w_pd_ - er_tap_l_[2]) & pd_mask_] -
              0.20 * pd_r_[(w_pd_ - er_tap_l_[3]) & pd_mask_] +
              0.22 * dl1;
          const double er_tap_r =
              0.42 * pd_r_[(w_pd_ - er_tap_r_[0]) & pd_mask_] -
              0.34 * pd_l_[(w_pd_ - er_tap_r_[1]) & pd_mask_] +
              0.26 * pd_r_[(w_pd_ - er_tap_r_[2]) & pd_mask_] -
              0.20 * pd_l_[(w_pd_ - er_tap_r_[3]) & pd_mask_] +
              0.22 * dr1;
          er_lp_l_ += er_lp_c_ * (er_tap_l - er_lp_l_);
          er_lp_r_ += er_lp_c_ * (er_tap_r - er_lp_r_);
          er_l = er_level_ * (1.0 - frz) * er_lp_l_ * en;
          er_r = er_level_ * (1.0 - frz) * er_lp_r_ * en;
        }
      }

      // Long bloom allpass cascades (Cloud, Shimmer & Bloom slow-bloom smearing)
      if (bloom_diff_g_ > 0.0) {
        for (size_t k = 0; k < kBloomDiffStages; ++k) {
          s_l_feed = run_allpass(ap_bloom_l_[k], ap_bloom_d_l_[k], bloom_diff_g_, s_l_feed);
          s_r = run_allpass(ap_bloom_r_[k], ap_bloom_d_r_[k], bloom_diff_g_, s_r);
        }
      }

      // Shimmer (mode 4): fast 5 ms pre-FDN soft-knee input leveller so an accidental loud note
      // or hard strum NEVER slams into the shimmer tank or causes a noisy volume surge.
      if (eff_mode == 4 && frz < 0.01) {
        const double in_pk = std::max(std::abs(s_l_feed), std::abs(s_r));
        const double ic = (in_pk > shim_in_env_) ? shim_in_atk_c_ : shim_in_rel_c_;
        shim_in_env_ += ic * (in_pk - shim_in_env_);
        constexpr double kInThresh = 0.13;
        double in_lev = 1.0;
        if (shim_in_env_ > kInThresh) {
          in_lev = std::pow(shim_in_env_ / kInThresh, -0.72);  // ~3.6:1 soft optical levelling
        }
        s_l_feed = 0.58 * std::tanh((s_l_feed * in_lev) / 0.58);
        s_r = 0.58 * std::tanh((s_r * in_lev) / 0.58);
      } else {
        shim_in_env_ = 0.0;
      }

      // Read 16 FDN delay lines with 8 independent quadrature LFO modulations
      std::array<double, kFdnChannels> raw_t{};
      for (size_t k = 0; k < kLfoPairs; ++k) {
        raw_t[2 * k] = read_fdn_frac(2 * k, dlen_[2 * k] + m_sin_[k]);
        raw_t[2 * k + 1] = read_fdn_frac(2 * k + 1, dlen_[2 * k + 1] + m_cos_[k]);
      }

      // Guitar-voiced in-loop sub-bass guard + proportional per-line high-frequency damping
      const double eff_hp_cut = hp_cut_amt_ * (1.0 - frz);
      const double frz_keep = 1.0 - frz;
      std::array<double, kFdnChannels> u{};
      for (size_t c = 0; c < kFdnChannels; ++c) {
        hp_fdn_[c] = hp_fdn_[c] * lc_c_ + raw_t[c] * lc_1mc_;
        const double x = raw_t[c] - eff_hp_cut * hp_fdn_[c];
        lp_fdn_[c] += hc_c_ * (x - lp_fdn_[c]);
        u[c] = x + (damp_mix_ch_[c] * frz_keep) * (lp_fdn_[c] - x);
      }

      // 8 in-loop diffusion allpasses across channels 0..7 (bypassed in Spring for crisp drip)
      if (eff_mode != 3) {
        for (size_t k = 0; k < kLoopDiffStages; ++k) {
          u[k] = run_allpass(ap_loop_[k], ap_loop_d_[k], loop_diff_g_, u[k]);
        }
      } else {
        // Spring mode: pronounced in-loop Parker-Valimaki dispersive allpass chirp (12 stages x 4 ch)
        for (size_t s = 0; s < kSpringChannels; ++s) {
          u[s * 4] = run_spring_dispersion(spring_ap_[s], u[s * 4]);
        }
        spring_w_ = (spring_w_ + 1u) & kSpringMask;
      }

      // Unitary 16-point Walsh-Hadamard mixing matrix + slow orthogonal Givens rotations
      // (time-varying lossless feedback matrix: lush organic motion with zero pitch wobble)
      std::array<double, kFdnChannels> h = fwht16(u);
      if (rot_depth_ > 1.0e-5) {
        for (size_t k = 0; k < kLfoPairs; ++k) {
          const double a = h[2 * k];
          const double b = h[2 * k + 1];
          const double c = rot_c_[k];
          const double s = rot_s_[k];
          h[2 * k] = c * a - s * b;
          h[2 * k + 1] = s * a + c * b;
        }
      }

      double shim_l = 0.0;
      double shim_r = 0.0;
      if (shimmer_amt_ > 0.0) {
        // Pure +1 octave stereo choir forward 2-tap sine-window shimmer (Eventide / Valhalla Shimmer style):
        // in-tune +12 st with subtle +-1.8 cent stereo spread, fed strictly into the diffused FDN loop.
        shim_buf_l_[shim_w_] =
            0.35355339 * (h[0] + h[2] - h[4] + h[6] - h[8] + h[10] + h[12] - h[14]);
        shim_buf_r_[shim_w_] =
            0.35355339 * (h[1] - h[3] + h[5] + h[7] - h[9] + h[11] - h[13] + h[15]);
        static constexpr double kShimOctL = 2.0020;  // +1.7 cents
        static constexpr double kShimOctR = 1.9980;  // -1.7 cents
        const double p0_l = shim_phase_l_;
        double p1_l = p0_l + 0.5;
        if (p1_l >= 1.0) p1_l -= 1.0;
        const double p0_r = shim_phase_r_;
        double p1_r = p0_r + 0.5;
        if (p1_r >= 1.0) p1_r -= 1.0;

        const double w0_l = std::sin(kPi * p0_l);
        const double w1_l = std::sin(kPi * p1_l);
        const double w0_r = std::sin(kPi * p0_r);
        const double w1_r = std::sin(kPi * p1_r);

        // Forward pitch-up reads sweep toward write head: d(rp)/dt = 1 + (R - 1) = +R (+1 octave in tune!)
        const double d0_l = 16.0 + (1.0 - p0_l) * (kShimOctL - 1.0) * shim_win_l_;
        const double d1_l = 16.0 + (1.0 - p1_l) * (kShimOctL - 1.0) * shim_win_l_;
        const double d0_r = 23.0 + (1.0 - p0_r) * (kShimOctR - 1.0) * shim_win_r_;
        const double d1_r = 23.0 + (1.0 - p1_r) * (kShimOctR - 1.0) * shim_win_r_;

        const double raw_sl = w0_l * read_shim_frac(shim_buf_l_, d0_l) +
                              w1_l * read_shim_frac(shim_buf_l_, d1_l);
        const double raw_sr = w0_r * read_shim_frac(shim_buf_r_, d0_r) +
                              w1_r * read_shim_frac(shim_buf_r_, d1_r);

        shim_hp_l_ = shim_hp_l_ * shim_hp_c_ + raw_sl * (1.0 - shim_hp_c_);
        shim_hp_r_ = shim_hp_r_ * shim_hp_c_ + raw_sr * (1.0 - shim_hp_c_);
        const double hp_sl = raw_sl - shim_hp_l_;
        const double hp_sr = raw_sr - shim_hp_r_;

        // 2-pole Butterworth lowpass inside the shimmer loop: keeps +1 oct glowing in 1.2-3.8 kHz
        // while preventing recursive +2/+3 oct passes from building piercing 5-10 kHz needles.
        const double lp_sl = shim_lp2_l_.process(hp_sl, shim_lp2_c_);
        const double lp_sr = shim_lp2_r_.process(hp_sr, shim_lp2_c_);

        shim_l = run_shim_allpass(0, 0, 0.68, lp_sl);
        shim_l = run_shim_allpass(0, 1, 0.68, shim_l);
        shim_r = run_shim_allpass(1, 0, 0.68, lp_sr);
        shim_r = run_shim_allpass(1, 1, 0.68, shim_r);

        shim_ap_w_ = (shim_ap_w_ + 1u) & kShimApMask;
        shim_w_ = (shim_w_ + 1u) & shim_mask_;
        shim_phase_l_ += 1.0 / shim_win_l_;
        if (shim_phase_l_ >= 1.0) {
          shim_phase_l_ -= 1.0;
        }
        shim_phase_r_ += 1.0 / shim_win_r_;
        if (shim_phase_r_ >= 1.0) {
          shim_phase_r_ -= 1.0;
        }
      }

      // Valhalla-style optical dynamic leveller inside Shimmer loop so playing hard blooms
      // gracefully instead of surging or saturating out of control.
      double shim_dyn = 1.0;
      double shim_in_trim = 1.0;
      if (shimmer_amt_ > 0.0 && frz < 0.01) {
        const double loop_lvl = 0.5 * (std::abs(shim_buf_l_[(shim_w_ - 1u) & shim_mask_]) +
                                       std::abs(shim_buf_r_[(shim_w_ - 1u) & shim_mask_]));
        const double ec = (loop_lvl > shim_env_) ? shim_env_atk_c_ : shim_env_rel_c_;
        shim_env_ += ec * (loop_lvl - shim_env_);
        constexpr double kShimThresh = 0.14;
        if (shim_env_ > kShimThresh) {
          const double over = shim_env_ / kShimThresh;
          // Smooth 3:1 optical compression on shimmer loop energy, plus gentle input trim on hard strums
          shim_dyn = std::pow(over, -0.62);
          shim_in_trim = std::pow(over, -0.35);
        }
      } else {
        shim_env_ = 0.0;
    shim_in_env_ = 0.0;
      }

      // Balanced stereo injection across all 16 lines with decay-compensated gain + Shimmer + Freeze
      const double in_ev = 0.36 * decay_comp_ * shim_in_trim * (1.0 - frz) * (0.85 * s_l_feed + 0.15 * s_r);
      const double in_od = 0.36 * decay_comp_ * shim_in_trim * (1.0 - frz) * (0.85 * s_r + 0.15 * s_l_feed);
      static constexpr std::array<double, kFdnChannels> kInSign = {
          1.0, -1.0, 1.0, -1.0, -1.0, 1.0, -1.0, 1.0,
          1.0,  1.0, -1.0, -1.0, 1.0, -1.0, -1.0, 1.0};
      static constexpr std::array<double, kFdnChannels> kShimSign = {
          1.0,  1.0, -1.0,  1.0,  1.0, -1.0, -1.0, -1.0,
         -1.0,  1.0,  1.0, -1.0, -1.0, -1.0,  1.0,  1.0};
      // Strict constant-power (unitary) crossfade between unshifted and pitched feedback paths:
      // dry_fb^2 + sh_fb^2 <= 1.0 ALWAYS -> mathematically impossible for Shimmer to run away,
      // while keeping dry_fb >= 0.94 so long 16s cathedral decays truly hold their tail!
      const double sh_fb = shimmer_amt_ * 0.66 * shim_dyn;
      const double dry_fb = (sh_fb > 0.0) ? std::sqrt(std::max(0.25, 1.0 - sh_fb * sh_fb)) : 1.0;
      for (size_t c = 0; c < kFdnChannels; ++c) {
        const double in_sig = ((c & 1u) == 0u) ? in_ev : in_od;
        const double sh_sig = ((c & 1u) == 0u) ? shim_l : shim_r;
        const double eff_g = fdn_g_[c] + frz * (1.0 - fdn_g_[c]);
        double fb_val = (dry_fb * h[c] + sh_fb * kShimSign[c] * sh_sig) * eff_g;
        if ((shimmer_amt_ > 0.0 || frz > 0.01) && std::abs(fb_val) > 1.10) {
          fb_val = 1.55 * std::tanh(fb_val / 1.55);
        }
        fdn_buf_[c][w_fdn_] = in_sig * kInSign[c] + fb_val;
      }

      w_ap_ = (w_ap_ + 1u) & ap_mask_;
      w_pd_ = (w_pd_ + 1u) & pd_mask_;
      w_fdn_ = (w_fdn_ + 1u) & fdn_mask_;

      // 100% of the pitched shimmer blooms out of the diffused 16-ch FDN tank (zero raw grain bypass)
      double tail_l =
          ((u[0] + u[2] - u[4] + u[6] - u[8] + u[10] + u[12] - u[14]) +
           0.22 * (u[1] - u[5] + u[9] - u[13])) *
          wet_out_scale_;
      double tail_r =
          ((u[1] - u[3] + u[5] + u[7] - u[9] + u[11] - u[13] + u[15]) +
           0.22 * (u[0] - u[4] - u[8] + u[12])) *
          wet_out_scale_;

      // Cloud mode (mode 6): post-FDN gentle stereo chorus scaled strictly by Mod (ch).
      // At Mod=0% this is 100% bypassed -> rock-solid pitch stability with zero tail detuning.
      if (eff_mode == 6 && !cloud_buf_l_.empty()) {
        cloud_buf_l_[cloud_w_] = tail_l + kAntiDenorm;
        cloud_buf_r_[cloud_w_] = tail_r + kAntiDenorm;
        if (ch > 0.005) {
          cloud_lfo_ph_ += cloud_lfo_inc_;
          if (cloud_lfo_ph_ >= kTwoPi) cloud_lfo_ph_ -= kTwoPi;
          const double base_d = 0.0032 * sample_rate_;
          const double depth_d = (0.0014 * ch) * sample_rate_;
          const double dl = base_d + depth_d * std::sin(cloud_lfo_ph_);
          const double dr = base_d + depth_d * std::cos(cloud_lfo_ph_);
          auto read_cloud = [&](const std::vector<double>& b, double d) noexcept -> double {
            const double rp = static_cast<double>(cloud_w_) - d;
            const double fl = std::floor(rp);
            const double t = rp - fl;
            const int64_t idx = static_cast<int64_t>(fl);
            return b[static_cast<size_t>(idx) & cloud_mask_] +
                   t * (b[static_cast<size_t>(idx + 1) & cloud_mask_] -
                        b[static_cast<size_t>(idx) & cloud_mask_]);
          };
          const double cmix = 0.42 * ch;
          tail_l = tail_l * (1.0 - cmix) + read_cloud(cloud_buf_l_, dl) * cmix;
          tail_r = tail_r * (1.0 - cmix) + read_cloud(cloud_buf_r_, dr) * cmix;
        }
        cloud_w_ = (cloud_w_ + 1u) & cloud_mask_;
      }

      // Tail-only soft-knee ducker: ducks late reverb tail under playing while keeping Early Reflections intact
      double tail_duck = 1.0;
      if (duck_ && frz < 0.01) {
        const double dry_pk = std::max(std::abs(raw_l), std::abs(raw_r));
        const double dc = (dry_pk > duck_env_) ? duck_atk_c_ : duck_rel_c_;
        duck_env_ += dc * (dry_pk - duck_env_);
        const double env_db = 20.0 * std::log10(duck_env_ + 1.0e-7);
        const double over_db = env_db - (-26.0);
        constexpr double kHalfKnee = 5.0;
        double duck_db = 0.0;
        if (over_db > -kHalfKnee) {
          if (over_db >= kHalfKnee) {
            duck_db = over_db * 0.62;
          } else {
            const double uk = over_db + kHalfKnee;
            duck_db = 0.62 * (uk * uk) / (4.0 * kHalfKnee);
          }
        }
        tail_duck = db_to_linear(-std::min(11.0, duck_db));
      } else {
        duck_env_ = 0.0;
      }

      double wet_l = er_l + tail_l * tail_duck;
      double wet_r = er_r + tail_r * tail_duck;

      if (eff_mode == 3) {
        wet_l = spring_res_l_.process(wet_l, spring_res_c_);
        wet_r = spring_res_r_.process(wet_r, spring_res_c_);
      }
      wet_l = wet_lp_l_.process(wet_hp_l_.process(wet_l, wet_hp_c_), wet_lp_c_);
      wet_r = wet_lp_r_.process(wet_hp_r_.process(wet_r, wet_hp_c_), wet_lp_c_);
      if (eff_mode == 0 || eff_mode == 1 || eff_mode == 2) {
        wet_l = wet_mud_l_.process(wet_l, wet_mud_c_);
        wet_r = wet_mud_r_.process(wet_r, wet_mud_c_);
      }

      // Studio Center Pocket: gently clear Mid and widen Sides so the dry guitar stays upfront and alive
      if (mix < 0.95) {
        const double w_mid = 0.5 * (wet_l + wet_r) * 0.84;
        const double w_side = 0.5 * (wet_l - wet_r) * 1.18;
        wet_l = w_mid + w_side;
        wet_r = w_mid - w_side;
      }

      double dry_g = fixed_dry_g;
      double wet_g = fixed_wet_g;
      if (!dry_wet_fixed) {
        compute_mix_gains(en, mix, dry_g, wet_g);
        if (trails_ && !enabled_) {
          double dummy_d = 1.0;
          compute_mix_gains(1.0, mix, dummy_d, wet_g);
        }
      }

      const double base_l = parallel_add ? static_cast<double>(sanitize_sample(out_l[i])) : raw_l;
      const double base_r = parallel_add ? static_cast<double>(sanitize_sample(out_r[i])) : raw_r;
      const double y_l = base_l * dry_g + wet_l * wet_g;
      const double y_r = base_r * dry_g + wet_r * wet_g;

      const bool input_quiet = !sending ||
          (std::abs(raw_l) < kSleepThreshold && std::abs(raw_r) < kSleepThreshold);
      if (input_quiet &&
          std::abs(wet_l) < kSleepThreshold && std::abs(wet_r) < kSleepThreshold) {
        ++sleep_cnt_;
        if (sleep_cnt_ >= sleep_hold_) {
          clear_algo_tail_state();
          is_sleeping_ = true;
        }
      } else {
        sleep_cnt_ = 0;
      }

      out_l[i] = static_cast<float>(y_l);
      out_r[i] = static_cast<float>(y_r);
    }

    if (eq_moving && low_cut_smoother_.settled(low_cut_hz_) &&
        hi_cut_smoother_.settled(hi_cut_hz_)) {
      update_wet_eq_coeffs(low_cut_hz_, hi_cut_hz_);
    }

    if (!enabled_ && !trails_ && enable_smoother_.settled(0.0) && !cleared_on_bypass_) {
      clear_algo_tail_state();
      cleared_on_bypass_ = true;
    }

    if (block_params_moving && size_smoother_.settled(target_size) &&
        decay_smoother_.settled(decay_sec_) && predelay_smoother_.settled(predelay_ms_) &&
        damp_smoother_.settled(target_damp) && character_smoother_.settled(target_char) &&
        hi_cut_smoother_.settled(hi_cut_hz_)) {
      last_mode_ = eff_mode;
      update_coeffs(target_size, decay_sec_, predelay_ms_, target_damp, target_char, hi_cut_hz_,
                    eff_mode);
    }
  }

 private:
  void clear_algo_tail_state() noexcept {
    if (!algo_dirty_) {
      sleep_cnt_ = 0;
      is_sleeping_ = false;
      return;
    }
    for (auto& buf : ap_in_l_) {
      std::fill(buf.begin(), buf.end(), 0.0);
    }
    for (auto& buf : ap_in_r_) {
      std::fill(buf.begin(), buf.end(), 0.0);
    }
    for (auto& buf : ap_bloom_l_) {
      std::fill(buf.begin(), buf.end(), 0.0);
    }
    for (auto& buf : ap_bloom_r_) {
      std::fill(buf.begin(), buf.end(), 0.0);
    }
    for (auto& buf : ap_loop_) {
      std::fill(buf.begin(), buf.end(), 0.0);
    }
    std::fill(pd_l_.begin(), pd_l_.end(), 0.0);
    std::fill(pd_r_.begin(), pd_r_.end(), 0.0);
    for (auto& buf : fdn_buf_) {
      std::fill(buf.begin(), buf.end(), 0.0);
    }
    std::fill(shim_buf_l_.begin(), shim_buf_l_.end(), 0.0);
    std::fill(shim_buf_r_.begin(), shim_buf_r_.end(), 0.0);
    shim_hp_l_ = 0.0;
    shim_hp_r_ = 0.0;
    shim_lp_l_ = 0.0;
    shim_lp_r_ = 0.0;
    shim_lp2_l_.reset();
    shim_lp2_r_.reset();
    for (auto& ch : shim_ap_buf_) {
      for (auto& st : ch) {
        st.fill(0.0);
      }
    }
    shim_ap_w_ = 0;
    for (auto& ch : spring_ap_) {
      for (auto& st : ch) {
        st.fill(0.0);
      }
    }
    spring_w_ = 0;
    hp_fdn_.fill(0.0);
    lp_fdn_.fill(0.0);
    er_lp_l_ = 0.0;
    er_lp_r_ = 0.0;
    shim_env_ = 0.0;
    shim_in_env_ = 0.0;
    duck_env_ = 0.0;
    std::fill(cloud_buf_l_.begin(), cloud_buf_l_.end(), 0.0);
    std::fill(cloud_buf_r_.begin(), cloud_buf_r_.end(), 0.0);
    cloud_w_ = 0;
    cloud_lfo_ph_ = 0.0;
    wet_hp_l_.reset();
    wet_hp_r_.reset();
    wet_lp_l_.reset();
    wet_lp_r_.reset();
    wet_mud_l_.reset();
    wet_mud_r_.reset();
    spring_res_l_.reset();
    spring_res_r_.reset();
    sleep_cnt_ = 0;
    is_sleeping_ = false;
    algo_dirty_ = false;
  }

  static std::array<double, kFdnChannels> fwht16(
      const std::array<double, kFdnChannels>& in) noexcept {
    std::array<double, kFdnChannels> x = in;
    for (size_t h = 1; h < kFdnChannels; h <<= 1u) {
      for (size_t i = 0; i < kFdnChannels; i += (h << 1u)) {
        for (size_t j = i; j < i + h; ++j) {
          const double a = x[j];
          const double b = x[j + h];
          x[j] = a + b;
          x[j + h] = a - b;
        }
      }
    }
    for (double& v : x) {
      v *= 0.25;
    }
    return x;
  }

  struct RawIrData {
    bool valid = false;
    uint32_t channels = 1;
    double src_sr = 48000.0;
    std::vector<float> samples;
  };

  struct IrSlot {
    bool valid = false;
    size_t ir_len = 0;
    fftconvolver::TwoStageFFTConvolver conv_l;
    fftconvolver::TwoStageFFTConvolver conv_r;
  };

  static uint16_t read_u16_le(const uint8_t* p) noexcept {
    return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
  }

  static uint32_t read_u32_le(const uint8_t* p) noexcept {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
  }

  static bool parse_wav(const std::filesystem::path& path, RawIrData& out) {
    std::ifstream ifs(path, std::ios::binary | std::ios::ate);
    if (!ifs.is_open()) {
      return false;
    }
    const std::streamsize size = ifs.tellg();
    if (size < 44 || size > 64 * 1024 * 1024) {
      return false;
    }
    ifs.seekg(0, std::ios::beg);
    std::vector<uint8_t> bytes(static_cast<size_t>(size));
    if (!ifs.read(reinterpret_cast<char*>(bytes.data()), size)) {
      return false;
    }
    if (std::memcmp(bytes.data(), "RIFF", 4) != 0 ||
        std::memcmp(bytes.data() + 8, "WAVE", 4) != 0) {
      return false;
    }

    uint16_t audio_fmt = 0;
    uint16_t channels = 0;
    uint32_t sample_rate = 0;
    uint16_t bits_per_sample = 0;
    uint16_t block_align = 0;
    const uint8_t* data_ptr = nullptr;
    uint32_t data_bytes = 0;

    size_t pos = 12;
    while (pos + 8 <= bytes.size()) {
      const uint8_t* hdr = bytes.data() + pos;
      const uint32_t chunk_sz = read_u32_le(hdr + 4);
      const size_t payload_pos = pos + 8;
      if (payload_pos + chunk_sz > bytes.size()) {
        break;
      }
      if (std::memcmp(hdr, "fmt ", 4) == 0 && chunk_sz >= 16) {
        const uint8_t* fmt = bytes.data() + payload_pos;
        audio_fmt = read_u16_le(fmt + 0);
        channels = read_u16_le(fmt + 2);
        sample_rate = read_u32_le(fmt + 4);
        block_align = read_u16_le(fmt + 12);
        bits_per_sample = read_u16_le(fmt + 14);
        if (audio_fmt == 0xFFFE && chunk_sz >= 40) {
          audio_fmt = read_u16_le(fmt + 24);
        }
      } else if (std::memcmp(hdr, "data", 4) == 0) {
        data_ptr = bytes.data() + payload_pos;
        data_bytes = chunk_sz;
        break;
      }
      pos = payload_pos + chunk_sz + (chunk_sz & 1u);
    }

    if (!data_ptr || data_bytes == 0 || (channels != 1 && channels != 2) || sample_rate == 0 ||
        block_align == 0) {
      return false;
    }
    const size_t total_frames = data_bytes / block_align;
    if (total_frames == 0) {
      return false;
    }
    const size_t max_raw_frames = std::min(total_frames, size_t(524288));
    out.samples.resize(max_raw_frames * channels);
    out.channels = channels;
    out.src_sr = static_cast<double>(sample_rate);

    if (audio_fmt == 1 && bits_per_sample == 16 && block_align >= channels * 2) {
      for (size_t f = 0; f < max_raw_frames; ++f) {
        for (uint16_t c = 0; c < channels; ++c) {
          const int16_t v = static_cast<int16_t>(read_u16_le(data_ptr + f * block_align + c * 2));
          out.samples[f * channels + c] = static_cast<float>(v) / 32768.0f;
        }
      }
    } else if (audio_fmt == 1 && bits_per_sample == 24 && block_align >= channels * 3) {
      for (size_t f = 0; f < max_raw_frames; ++f) {
        for (uint16_t c = 0; c < channels; ++c) {
          const uint8_t* p = data_ptr + f * block_align + c * 3;
          int32_t v = static_cast<int32_t>(p[0]) | (static_cast<int32_t>(p[1]) << 8) |
                      (static_cast<int32_t>(p[2]) << 16);
          if (v & 0x800000) {
            v |= static_cast<int32_t>(0xFF000000u);
          }
          out.samples[f * channels + c] = static_cast<float>(v) / 8388608.0f;
        }
      }
    } else if (audio_fmt == 1 && bits_per_sample == 32 && block_align >= channels * 4) {
      for (size_t f = 0; f < max_raw_frames; ++f) {
        for (uint16_t c = 0; c < channels; ++c) {
          const int32_t v = static_cast<int32_t>(read_u32_le(data_ptr + f * block_align + c * 4));
          out.samples[f * channels + c] = static_cast<float>(static_cast<double>(v) / 2147483648.0);
        }
      }
    } else if (audio_fmt == 3 && bits_per_sample == 32 && block_align >= channels * 4) {
      for (size_t f = 0; f < max_raw_frames; ++f) {
        for (uint16_t c = 0; c < channels; ++c) {
          uint32_t u = read_u32_le(data_ptr + f * block_align + c * 4);
          float fv = 0.0f;
          std::memcpy(&fv, &u, sizeof(float));
          out.samples[f * channels + c] = std::isfinite(fv) ? fv : 0.0f;
        }
      }
    } else {
      return false;
    }

    out.valid = true;
    return true;
  }

  static void resample_ir(const RawIrData& raw,
                          double dst_sr,
                          std::vector<float>& out_l,
                          std::vector<float>& out_r) {
    const size_t n_smp = raw.samples.size() / raw.channels;
    const bool mono_flag = (raw.channels == 1);
    const double src_sr = (raw.src_sr > 0.0) ? raw.src_sr : dst_sr;
    const size_t max_dst =
        std::min(kMaxReverbIrFrames, static_cast<size_t>(std::ceil(4.0 * dst_sr)));

    // 16-tap Blackman-windowed sinc resampler (matches DualCab.h quality, avoids linear HF loss)
    constexpr double kCD = 0.9135454576426009;
    constexpr double kSD = 0.40673664307580015;

    if (std::abs(src_sr - dst_sr) > 1.0) {
      const double rs_ratio = src_sr / dst_sr;
      const size_t rs_len =
          std::min(max_dst, static_cast<size_t>(std::floor(static_cast<double>(n_smp) / rs_ratio + 0.5)));
      out_l.resize(rs_len);
      out_r.resize(rs_len);
      for (size_t k = 0; k < rs_len; ++k) {
        const double pos_s = static_cast<double>(k) * rs_ratio;
        const double idx_d = std::floor(pos_s);
        const int64_t idx_s = static_cast<int64_t>(idx_d);
        const double f = pos_s - idx_d;
        const double s_pif = std::sin(kPi * f);
        const double th0 = (kTwoPi * (0.5 - f)) / 15.0;
        double cw = std::cos(th0);
        double sw_r = std::sin(th0);
        double sgn = 1.0;
        double acc_l = 0.0;
        double acc_r = 0.0;
        double w_sum = 0.0;

        for (int m = -7; m <= 8; ++m) {
          const int64_t si = idx_s + m;
          const double d = static_cast<double>(m) - f;
          const double u = d + 7.5;
          if (u > 0.0 && u < 15.0) {
            const double win = 0.34 - 0.5 * cw + 0.16 * cw * cw;
            const double sw = (std::abs(d) < 1.0e-6) ? win : win * (sgn * s_pif) / (kPi * d);
            w_sum += sw;
            if (si >= 0 && static_cast<size_t>(si) < n_smp) {
              const size_t base = static_cast<size_t>(si) * raw.channels;
              acc_l += static_cast<double>(raw.samples[base]) * sw;
              if (!mono_flag) {
                acc_r += static_cast<double>(raw.samples[base + 1]) * sw;
              }
            }
          }
          const double cw_n = cw * kCD - sw_r * kSD;
          sw_r = sw_r * kCD + cw * kSD;
          cw = cw_n;
          sgn = -sgn;
        }

        const double g_sc = (w_sum != 0.0) ? (rs_ratio / w_sum) : 0.0;
        out_l[k] = static_cast<float>(acc_l * g_sc);
        out_r[k] = mono_flag ? out_l[k] : static_cast<float>(acc_r * g_sc);
      }
    } else {
      const size_t rs_len = std::min(max_dst, n_smp);
      out_l.resize(rs_len);
      out_r.resize(rs_len);
      for (size_t k = 0; k < rs_len; ++k) {
        out_l[k] = raw.samples[k * raw.channels];
        out_r[k] = mono_flag ? out_l[k] : raw.samples[k * raw.channels + 1];
      }
    }
  }

  bool rebuild_ir_from_raw(const RawIrData& raw) {
    std::vector<float> ir_l;
    std::vector<float> ir_r;
    resample_ir(raw, sample_rate_, ir_l, ir_r);
    if (ir_l.empty()) {
      return false;
    }

    // Automatic L2 (RMS energy) normalization so dense/long reverb IRs (e.g. plates & halls)
    // sit at a consistent, clip-free level matching algorithmic modes while preserving L/R balance.
    double sum_sq_l = 0.0;
    double sum_sq_r = 0.0;
    for (size_t k = 0; k < ir_l.size(); ++k) {
      const double l = static_cast<double>(ir_l[k]);
      const double r = static_cast<double>(ir_r[k]);
      sum_sq_l += l * l;
      sum_sq_r += r * r;
    }
    const double ref_l2 = std::max(std::sqrt(sum_sq_l), std::sqrt(sum_sq_r));
    if (ref_l2 > 1.0e-7) {
      constexpr double kTargetIrL2 = 0.45;  // ~-7 dB broadband wet headroom (safe for modal peaks)
      const float norm_gain =
          static_cast<float>(std::clamp(kTargetIrL2 / ref_l2, 1.0e-4, 4.0));
      for (size_t k = 0; k < ir_l.size(); ++k) {
        ir_l[k] *= norm_gain;
        ir_r[k] *= norm_gain;
      }
    }

    auto slot = std::make_unique<IrSlot>();
    slot->ir_len = ir_l.size();
    if (!slot->conv_l.init(kHeadBlockSize, kTailBlockSize, ir_l.data(), ir_l.size()) ||
        !slot->conv_r.init(kHeadBlockSize, kTailBlockSize, ir_r.data(), ir_r.size())) {
      return false;
    }
    slot->valid = true;
    delete pending_ir_.exchange(slot.release(), std::memory_order_acq_rel);
    return true;
  }

  static void flush_ir_slot(IrSlot* slot) noexcept {
    if (!slot || !slot->valid) {
      return;
    }
    std::array<float, kChunkSize> zero_in{};
    std::array<float, kChunkSize> sink{};
    const size_t flush_samples = std::min(slot->ir_len, size_t(65536)) + 3u * kTailBlockSize;
    size_t chunks = (flush_samples + kChunkSize - 1u) / kChunkSize;
    chunks = (chunks + 3u) & ~size_t(3u);
    for (size_t i = 0; i < chunks; ++i) {
      slot->conv_l.process(zero_in.data(), sink.data(), kChunkSize);
      slot->conv_r.process(zero_in.data(), sink.data(), kChunkSize);
    }
  }

  void process_custom_ir_chunk(const float* in_l,
                               const float* in_r,
                               float* out_l,
                               float* out_r,
                               uint32_t chunk,
                               bool parallel_add = false) noexcept {
    const double target_en = enabled_ ? 1.0 : 0.0;
    bool any_non_silent = false;
    for (uint32_t i = 0; i < chunk; ++i) {
      const double en = enable_smoother_.next(target_en);
      ir_en_buf_[i] = en;
      const float sl = sanitize_sample(in_l[i]);
      const float sr = sanitize_sample(in_r[i]);
      ir_raw_l_[i] = sl;
      ir_raw_r_[i] = sr;
      if ((std::abs(sl) >= kSleepThreshold || std::abs(sr) >= kSleepThreshold) && en > 1.0e-6) {
        any_non_silent = true;
      }
      pd_l_[w_pd_] = static_cast<double>(sl) * en + kAntiDenorm;
      pd_r_[w_pd_] = static_cast<double>(sr) * en + kAntiDenorm;
      ir_pd_l_[i] = static_cast<float>(pd_l_[(w_pd_ - pd_smp_l_) & pd_mask_]);
      ir_pd_r_[i] = static_cast<float>(pd_r_[(w_pd_ - pd_smp_r_) & pd_mask_]);
      w_pd_ = (w_pd_ + 1u) & pd_mask_;
    }

    if (any_non_silent) {
      is_sleeping_ = false;
      sleep_cnt_ = 0;
    }

    if (is_sleeping_) {
      const bool eq_wake_move =
          !low_cut_smoother_.settled(low_cut_hz_) || !hi_cut_smoother_.settled(hi_cut_hz_);
      for (uint32_t i = 0; i < chunk; ++i) {
        mix_smoother_.next(mix_pct_ * 0.01);
        size_smoother_.next(size_pct_ * 0.01);
        decay_smoother_.next(decay_sec_);
        predelay_smoother_.next(predelay_ms_);
        damp_smoother_.next(damp_pct_ * 0.01);
        low_cut_smoother_.next(low_cut_hz_);
        hi_cut_smoother_.next(hi_cut_hz_);
        if (!parallel_add) {
          out_l[i] = ir_raw_l_[i];
          out_r[i] = ir_raw_r_[i];
        }
      }
      if (eq_wake_move) {
        update_wet_eq_coeffs(low_cut_smoother_.value, hi_cut_smoother_.value);
      }
      return;
    }

    active_ir_->conv_l.process(ir_pd_l_.data(), ir_wet_l_.data(), chunk);
    active_ir_->conv_r.process(ir_pd_r_.data(), ir_wet_r_.data(), chunk);
    if (fading_ir_ && fading_ir_->valid && ir_fade_pos_ < ir_fade_len_) {
      fading_ir_->conv_l.process(ir_pd_l_.data(), ir_fade_l_.data(), chunk);
      fading_ir_->conv_r.process(ir_pd_r_.data(), ir_fade_r_.data(), chunk);
      const double inv_len = 1.0 / static_cast<double>(std::max(1u, ir_fade_len_));
      for (uint32_t i = 0; i < chunk; ++i) {
        const float alpha = static_cast<float>(
            std::min(1.0, static_cast<double>(ir_fade_pos_ + i + 1) * inv_len));
        ir_wet_l_[i] = ir_fade_l_[i] + alpha * (ir_wet_l_[i] - ir_fade_l_[i]);
        ir_wet_r_[i] = ir_fade_r_[i] + alpha * (ir_wet_r_[i] - ir_fade_r_[i]);
      }
      ir_fade_pos_ += chunk;
      if (ir_fade_pos_ >= ir_fade_len_) {
        retired_.retire(fading_ir_);
        fading_ir_ = nullptr;
      }
    }

    const double target_mix = mix_pct_ * 0.01;
    const double target_size = size_pct_ * 0.01;
    const double target_damp = damp_pct_ * 0.01;
    const bool eq_moving =
        !low_cut_smoother_.settled(low_cut_hz_) || !hi_cut_smoother_.settled(hi_cut_hz_);
    bool chunk_quiet = !any_non_silent;

    for (uint32_t i = 0; i < chunk; ++i) {
      const double en = ir_en_buf_[i];
      const double mix = mix_smoother_.next(target_mix);
      const double sz = size_smoother_.next(target_size);
      const double dec = decay_smoother_.next(decay_sec_);
      const double pd = predelay_smoother_.next(predelay_ms_);
      const double dmp = damp_smoother_.next(target_damp);
      const double lc_hz = low_cut_smoother_.next(low_cut_hz_);
      const double hc_hz = hi_cut_smoother_.next(hi_cut_hz_);
      if ((i & 15u) == 0u) {
        update_coeffs(sz, dec, pd, dmp, character_pct_ * 0.01, hc_hz, 0);
        if (eq_moving) {
          update_wet_eq_coeffs(lc_hz, hc_hz);
        }
      }

      double wl = static_cast<double>(sanitize_sample(ir_wet_l_[i]));
      double wr = static_cast<double>(sanitize_sample(ir_wet_r_[i]));
      ir_lp_l_ += hc_c_ * (wl - ir_lp_l_);
      ir_lp_r_ += hc_c_ * (wr - ir_lp_r_);
      wl = wl + dmp * (ir_lp_l_ - wl);
      wr = wr + dmp * (ir_lp_r_ - wr);
      wl = wet_lp_l_.process(wet_hp_l_.process(wl, wet_hp_c_), wet_lp_c_);
      wr = wet_lp_r_.process(wet_hp_r_.process(wr, wet_hp_c_), wet_lp_c_);

      if (duck_) {
        const double dry_pk = std::max(std::abs(static_cast<double>(ir_raw_l_[i])),
                                       std::abs(static_cast<double>(ir_raw_r_[i])));
        const double dc = (dry_pk > duck_env_) ? duck_atk_c_ : duck_rel_c_;
        duck_env_ += dc * (dry_pk - duck_env_);
        const double env_db = 20.0 * std::log10(duck_env_ + 1.0e-7);
        const double over_db = env_db - (-26.0);
        constexpr double kHalfKnee = 5.0;
        double duck_db = 0.0;
        if (over_db > -kHalfKnee) {
          if (over_db >= kHalfKnee) {
            duck_db = over_db * 0.62;
          } else {
            const double uk = over_db + kHalfKnee;
            duck_db = 0.62 * (uk * uk) / (4.0 * kHalfKnee);
          }
        }
        const double ir_duck = db_to_linear(-std::min(11.0, duck_db));
        wl *= ir_duck;
        wr *= ir_duck;
      } else {
        duck_env_ = 0.0;
      }

      if (std::abs(wl) >= kSleepThreshold || std::abs(wr) >= kSleepThreshold) {
        chunk_quiet = false;
      }

      double dry_g = 1.0;
      double wet_g = 0.0;
      compute_mix_gains(en, mix, dry_g, wet_g);
      if (trails_ && !enabled_) {
        double dummy_d = 1.0;
        compute_mix_gains(1.0, mix, dummy_d, wet_g);
      }
      const double base_l = parallel_add ? static_cast<double>(sanitize_sample(out_l[i]))
                                         : static_cast<double>(ir_raw_l_[i]);
      const double base_r = parallel_add ? static_cast<double>(sanitize_sample(out_r[i]))
                                         : static_cast<double>(ir_raw_r_[i]);
      out_l[i] = static_cast<float>(base_l * dry_g + wl * wet_g);
      out_r[i] = static_cast<float>(base_r * dry_g + wr * wet_g);
    }

    if (eq_moving && low_cut_smoother_.settled(low_cut_hz_) &&
        hi_cut_smoother_.settled(hi_cut_hz_)) {
      update_wet_eq_coeffs(low_cut_hz_, hi_cut_hz_);
    }

    if (chunk_quiet) {
      sleep_cnt_ += chunk;
      if (sleep_cnt_ >= sleep_hold_) {
        is_sleeping_ = true;
        std::fill(pd_l_.begin(), pd_l_.end(), 0.0);
        std::fill(pd_r_.begin(), pd_r_.end(), 0.0);
        ir_lp_l_ = 0.0;
        ir_lp_r_ = 0.0;
        wet_hp_l_.reset();
        wet_hp_r_.reset();
        wet_lp_l_.reset();
        wet_lp_r_.reset();
      }
    } else {
      sleep_cnt_ = 0;
    }
  }

  double run_allpass(std::vector<double>& buf, size_t delay_i, double g, double x) noexcept {
    const double r = buf[(w_ap_ - delay_i) & ap_mask_];
    const double v = x + r * g;
    buf[w_ap_] = v;
    return r - v * g;
  }

  static double hermite4(double xm1, double x0, double x1, double x2, double t) noexcept {
    const double c0 = x0;
    const double c1 = 0.5 * (x1 - xm1);
    const double c2 = xm1 - 2.5 * x0 + 2.0 * x1 - 0.5 * x2;
    const double c3 = 0.5 * (x2 - xm1) + 1.5 * (x0 - x1);
    return ((c3 * t + c2) * t + c1) * t + c0;
  }

  double run_spring_dispersion(
      std::array<std::array<double, kSpringBufSize>, kSpringStages>& stages,
      double x) noexcept {
    const size_t r_idx = (spring_w_ - spring_m_) & kSpringMask;
    const double a = spring_a_;
    for (size_t s = 0; s < kSpringStages; ++s) {
      auto& buf = stages[s];
      const double d = buf[r_idx];
      const double v = x - a * d;
      buf[spring_w_] = v;
      x = d + a * v;
    }
    return x;
  }

  double run_shim_allpass(size_t ch, size_t stage, double g, double x) noexcept {
    auto& buf = shim_ap_buf_[ch][stage];
    const double r = buf[(shim_ap_w_ - shim_ap_d_[ch][stage]) & kShimApMask];
    const double v = x + r * g;
    buf[shim_ap_w_] = v;
    return r - v * g;
  }

  double read_fdn_frac(size_t ch, double delay_smp) const noexcept {
    const auto& buf = fdn_buf_[ch];
    const double clamped = std::clamp(delay_smp, 4.0, static_cast<double>(fdn_mask_ - 4u));
    const double rp = static_cast<double>(w_fdn_) - clamped;
    const double fl = std::floor(rp);
    const double frac = rp - fl;
    const int64_t base = static_cast<int64_t>(fl);
    const size_t im1 = static_cast<size_t>(base - 1) & fdn_mask_;
    const size_t i0 = static_cast<size_t>(base) & fdn_mask_;
    const size_t i1 = static_cast<size_t>(base + 1) & fdn_mask_;
    const size_t i2 = static_cast<size_t>(base + 2) & fdn_mask_;
    return hermite4(buf[im1], buf[i0], buf[i1], buf[i2], frac);
  }

  double read_shim_frac(const std::vector<double>& buf, double delay_smp) const noexcept {
    const double clamped = std::clamp(delay_smp, 4.0, static_cast<double>(shim_mask_ - 4u));
    const double rp = static_cast<double>(shim_w_) - clamped;
    const double fl = std::floor(rp);
    const double frac = rp - fl;
    const int64_t base = static_cast<int64_t>(fl);
    const size_t i0 = static_cast<size_t>(base) & shim_mask_;
    const size_t i1 = static_cast<size_t>(base + 1) & shim_mask_;
    const size_t im1 = static_cast<size_t>(base - 1) & shim_mask_;
    const size_t i2 = static_cast<size_t>(base + 2) & shim_mask_;
    return hermite4(buf[im1], buf[i0], buf[i1], buf[i2], frac);
  }

  static void compute_mix_gains(double en, double mix, double& dry_g, double& wet_g) noexcept {
    // Keep 100% dry integrity up to 65% mix with a musical guitar taper so 20-45% breathes without washing out.
    const double eff_dry = (mix <= 0.50) ? 1.0 : std::cos(((mix - 0.50) / 0.50) * kHalfPi);
    const double eff_wet = (mix <= 0.50) ? std::pow(std::max(0.0, mix / 0.50), 1.45) : 1.0;
    dry_g = 1.0 - en + en * eff_dry;
    wet_g = en * eff_wet;
  }

  void update_wet_eq_coeffs(double lc_hz, double hc_hz) noexcept {
    wet_hp_c_ = BiquadCoeffs::make_hp2(sample_rate_, std::clamp(lc_hz, 20.0, 1000.0));
    wet_lp_c_ = BiquadCoeffs::make_lp2(sample_rate_, std::clamp(hc_hz, 1000.0, 20000.0));
  }

  void update_coeffs(double size_norm,
                     double decay_sec,
                     double pd_ms,
                     double damp_norm,
                     double char_norm,
                     double hi_cut_hz,
                     int mode) noexcept {
    static constexpr std::array<size_t, kInputDiffStages> kApInL = {149, 239, 389, 563};
    static constexpr std::array<size_t, kInputDiffStages> kApInR = {167, 263, 419, 601};
    static constexpr std::array<size_t, kBloomDiffStages> kApBloomL = {719, 1031, 1453, 1997};
    static constexpr std::array<size_t, kBloomDiffStages> kApBloomR = {757, 1087, 1511, 2063};
    static constexpr std::array<size_t, kBloomDiffStages> kApGoldenBloomL = {1123, 1811, 2927, 4729};
    static constexpr std::array<size_t, kBloomDiffStages> kApGoldenBloomR = {1181, 1901, 3067, 4951};
    static constexpr std::array<size_t, kLoopDiffStages> kLoopApBase = {
        73, 97, 127, 157, 191, 227, 263, 307};
    static constexpr std::array<double, kFdnChannels> kFdnBaseMs = {
        19.3, 21.7, 24.3, 27.1, 30.2, 33.7, 37.4, 41.3,
        45.7, 50.3, 55.1, 60.4, 66.1, 71.9, 78.2, 84.7};
    static constexpr std::array<double, kLfoPairs> kLfoRates = {
        0.31, 0.43, 0.59, 0.71, 0.83, 0.97, 1.13, 1.29};

    const double ch = std::clamp(char_norm, 0.0, 1.0);
    double size_scale = 1.0;
    double decay_scale = 1.0;
    double mod_ms = 0.0;
    double mod_speed = 0.45;
    double rot_depth = 0.30;
    double damp_hi_hz = 10000.0;
    double damp_lo_hz = 2800.0;
    double lc_hz = 65.0;
    diff_g1_ = 0.60;
    diff_g2_ = 0.52;
    bloom_diff_g_ = 0.0;
    loop_diff_g_ = 0.36;
    hp_cut_amt_ = 0.08;
    shimmer_amt_ = 0.0;
    spring_a_ = 0.65;
    er_level_ = 0.32;
    wet_out_scale_ = 0.48;

    switch (std::clamp(mode, 0, 6)) {
      case 0:  // Room: crisp, organic short studio room with balanced early reflections
        size_scale = 0.70;
        decay_scale = 0.88;
        mod_ms = 0.0;
        mod_speed = 0.36;
        rot_depth = 0.28;
        diff_g1_ = 0.64;
        diff_g2_ = 0.56;
        loop_diff_g_ = 0.38;
        hp_cut_amt_ = 0.08;
        damp_hi_hz = 9000.0;
        damp_lo_hz = 2600.0;
        er_level_ = 0.30;
        wet_out_scale_ = 0.40;
        break;
      case 1:  // Plate: dense, fast-onset studio silk plate (EMT 140 / Lexicon feel)
        size_scale = 0.86;
        decay_scale = 1.00;
        mod_ms = 0.0;
        mod_speed = 0.50;
        rot_depth = 0.42;
        diff_g1_ = 0.74;
        diff_g2_ = 0.66;
        loop_diff_g_ = 0.52;
        hp_cut_amt_ = 0.20;
        lc_hz = 135.0;
        damp_hi_hz = 12800.0;
        damp_lo_hz = 3400.0;
        er_level_ = 0.14;
        wet_out_scale_ = 0.45;
        break;
      case 2:  // Hall: classic warm, spacious concert/studio hall (natural open acoustic tail)
        size_scale = 1.28;
        decay_scale = 1.04;
        mod_ms = 0.0;
        mod_speed = 0.38;
        rot_depth = 0.34;
        diff_g1_ = 0.70;
        diff_g2_ = 0.62;
        bloom_diff_g_ = 0.0;
        loop_diff_g_ = 0.48;
        hp_cut_amt_ = 0.10;
        lc_hz = 75.0;
        damp_hi_hz = 10500.0;
        damp_lo_hz = 2600.0;
        er_level_ = 0.18;
        wet_out_scale_ = 0.50;
        break;
      case 3:  // Spring: Fender '63 / SurfyBear tank, bypassed input diffusers + dispersive chirp
        size_scale = 0.58;
        decay_scale = 1.08;
        mod_ms = 0.0;
        mod_speed = 0.30;
        rot_depth = 0.0;
        diff_g1_ = 0.0;
        diff_g2_ = 0.0;
        loop_diff_g_ = 0.0;
        spring_a_ = 0.56 + 0.19 * ch;  // Drip controls dispersion strength (0.56..0.75)
        hp_cut_amt_ = 0.34;
        lc_hz = 160.0;
        damp_hi_hz = 6200.0;
        damp_lo_hz = 2400.0;
        er_level_ = 0.0;
        wet_out_scale_ = 0.34;
        break;
      case 4:  // Shimmer: Valhalla Shimmer Bright inspired diffused +1 oct loop; Hi Cut smoothly morphs Bright -> Dark
        size_scale = 1.72;
        decay_scale = 1.15;
        mod_ms = 0.0;
        mod_speed = 0.34;
        rot_depth = 0.48;
        diff_g1_ = 0.74;
        diff_g2_ = 0.70;
        bloom_diff_g_ = 0.74;
        loop_diff_g_ = 0.64;
        hp_cut_amt_ = 0.14;
        lc_hz = 115.0;
        damp_hi_hz = 5600.0;
        damp_lo_hz = 1900.0;
        shimmer_amt_ = (ch > 0.0) ? (0.48 * std::pow(ch, 0.78)) : 0.0;  // 0% = pure cathedral; 55% = ~0.30
        er_level_ = 0.01;
        wet_out_scale_ = 0.86;
        break;
      case 5:  // Bloom: Golden-ratio (0.618) cascaded allpass Gaussian swell (ZERO volume ducking)
        size_scale = 1.56;
        decay_scale = 1.12;
        mod_ms = 0.0;
        mod_speed = 0.30;
        rot_depth = 0.30 + 0.28 * ch;
        diff_g1_ = 0.618 + 0.10 * ch;
        diff_g2_ = 0.618 + 0.08 * ch;
        bloom_diff_g_ = (ch > 0.005) ? (0.42 + 0.24 * ch) : 0.0;  // Golden-ratio bell-curve build-up
        loop_diff_g_ = 0.618;
        hp_cut_amt_ = 0.10;
        damp_hi_hz = 12400.0;
        damp_lo_hz = 3400.0;
        er_level_ = 0.0;
        wet_out_scale_ = 0.41;
        break;
      default:  // Cloud (mode 6): BigSky Cloud / Neunaber Wet, pitch-stable matrix motion + post-FDN chorus
        size_scale = 1.50;
        decay_scale = 1.12;
        mod_ms = 0.0;
        mod_speed = 0.28 + 0.18 * ch;
        rot_depth = 0.32 + 0.34 * ch;
        diff_g1_ = 0.76;
        diff_g2_ = 0.70;
        bloom_diff_g_ = 0.70;
        loop_diff_g_ = 0.60;
        hp_cut_amt_ = 0.10;
        damp_hi_hz = 13200.0;
        damp_lo_hz = 3600.0;
        er_level_ = 0.03;
        wet_out_scale_ = 0.60;
        break;
    }

    lc_c_ = std::exp(-kTwoPi * std::min(lc_hz, sample_rate_ * 0.4) / sample_rate_);
    lc_1mc_ = 1.0 - lc_c_;
    const double spring_div = 8000.0 - 1400.0 * ch;
    spring_m_ = std::clamp<size_t>(
        static_cast<size_t>(std::llround(sample_rate_ / spring_div)), 1u, kSpringBufSize - 2u);
    if (mode == 3) {
      spring_res_c_ = BiquadCoeffs::make_peak(sample_rate_, 1260.0 + 340.0 * ch, 1.8, 1.4 + 2.2 * ch);
    }
    // Hi Cut directly shapes the 2-pole Butterworth shimmer loop filter:
    // Hi Cut 9-20 kHz -> silky Valhalla Shimmer Bright (<= 3.3 kHz in-loop ceiling, zero 4.5-10 kHz needles);
    // Hi Cut 2.5-4.5 kHz -> lush vintage Dark Shimmer.
    const double shim_lp_hz = std::clamp(hi_cut_hz * 0.36, 1200.0, 3300.0);
    shim_lp2_c_ = BiquadCoeffs::make_lp2(sample_rate_, std::min(shim_lp_hz, sample_rate_ * 0.40));
    shim_lp_c_ = 1.0 - std::exp(-kTwoPi * std::min(shim_lp_hz, sample_rate_ * 0.42) / sample_rate_);

    for (size_t k = 0; k < kLfoPairs; ++k) {
      lfo_inc16_[k] = 16.0 * kTwoPi * (kLfoRates[k] * mod_speed) / sample_rate_;
    }
    mod_smp_ = (mod_ms * 0.001) * sample_rate_;
    rot_depth_ = rot_depth;

    const double sr_scale = sample_rate_ / 48000.0;
    const double ap_scale = (0.72 + 0.56 * size_norm) * std::min(size_scale, 1.12) * sr_scale;
    const double bloom_ap_scale =
        (mode == 5)
            ? ((0.38 + 0.82 * ch) * (0.72 + 0.48 * size_norm) * sr_scale)
            : ((0.72 + 0.56 * size_norm) * std::min(size_scale, 1.35) * sr_scale);
    const double ap_max = static_cast<double>(ap_mask_ - 32u);
    for (size_t k = 0; k < kInputDiffStages; ++k) {
      ap_in_d_l_[k] = static_cast<size_t>(
          std::floor(std::clamp(static_cast<double>(kApInL[k]) * ap_scale, 23.0, ap_max) + 0.5));
      ap_in_d_r_[k] = static_cast<size_t>(
          std::floor(std::clamp(static_cast<double>(kApInR[k]) * ap_scale, 23.0, ap_max) + 0.5));
    }
    for (size_t k = 0; k < kBloomDiffStages; ++k) {
      const double base_l = static_cast<double>((mode == 5) ? kApGoldenBloomL[k] : kApBloomL[k]);
      const double base_r = static_cast<double>((mode == 5) ? kApGoldenBloomR[k] : kApBloomR[k]);
      ap_bloom_d_l_[k] = static_cast<size_t>(
          std::floor(std::clamp(base_l * bloom_ap_scale, 23.0, ap_max) + 0.5));
      ap_bloom_d_r_[k] = static_cast<size_t>(
          std::floor(std::clamp(base_r * bloom_ap_scale, 23.0, ap_max) + 0.5));
    }
    for (size_t k = 0; k < kLoopDiffStages; ++k) {
      ap_loop_d_[k] = static_cast<size_t>(std::floor(
          std::clamp(static_cast<double>(kLoopApBase[k]) * ap_scale, 23.0, ap_max) + 0.5));
    }

    const double fdn_scale = (0.58 + 0.62 * size_norm) * size_scale;
    const double fdn_max = static_cast<double>(fdn_mask_ - 256u);
    const double dec_safe = std::max(0.2, decay_sec * decay_scale);
    decay_comp_ = std::clamp(std::pow(1.6 / dec_safe, 0.28), 0.52, 1.18);
    for (size_t k = 0; k < kFdnChannels; ++k) {
      const double len_smp =
          std::clamp(kFdnBaseMs[k] * fdn_scale * 0.001 * sample_rate_, 96.0, fdn_max);
      dlen_[k] = len_smp;
      const double delay_s = len_smp / sample_rate_;
      fdn_g_[k] = std::min(0.996, std::pow(10.0, (-3.0 * delay_s) / dec_safe));
    }

    const size_t pd_max = pd_mask_ - 64u;
    const double pd_base = std::max(1.0, pd_ms * 0.001 * sample_rate_);
    pd_smp_l_ = std::min(pd_max, static_cast<size_t>(std::floor(pd_base + 0.5)));
    const size_t pd_stereo_off = (pd_ms >= 2.0) ? static_cast<size_t>(std::llround(0.0017 * sample_rate_)) : 0u;
    pd_smp_r_ = std::min(pd_max, pd_smp_l_ + pd_stereo_off);

    // Discrete stereo Early Reflection tap offsets anchored after Pre-Delay
    static constexpr std::array<double, 4> kErMsL = {4.7, 11.3, 19.1, 28.9};
    static constexpr std::array<double, 4> kErMsR = {6.1, 13.7, 22.3, 31.7};
    const double er_scale = 0.72 + 0.56 * size_norm;
    for (size_t k = 0; k < 4; ++k) {
      const size_t off_l = static_cast<size_t>(std::llround(kErMsL[k] * er_scale * 0.001 * sample_rate_));
      const size_t off_r = static_cast<size_t>(std::llround(kErMsR[k] * er_scale * 0.001 * sample_rate_));
      er_tap_l_[k] = std::min(pd_max, pd_smp_l_ + std::max<size_t>(16u, off_l));
      er_tap_r_[k] = std::min(pd_max, pd_smp_r_ + std::max<size_t>(16u, off_r));
    }

    // Mode-voiced internal loop damping scaled proportionally per FDN delay line so all 16 lines
    // share the same high-frequency decay rate in dB/sec (eliminates bright long-line ringing).
    // Gently couples Hi Cut into in-loop damping so turning Hi Cut down naturally darkens decay over time.
    const double mode_lp_hz = damp_hi_hz * std::pow(damp_lo_hz / damp_hi_hz, damp_norm);
    const double eff_lp_hz = std::min(mode_lp_hz, std::max(1400.0, hi_cut_hz * 0.95));
    hc_c_ = 1.0 - std::exp(-kTwoPi * std::min(eff_lp_hz, sample_rate_ * 0.42) / sample_rate_);
    damp_mix_ = 0.26 + 0.58 * damp_norm;
    double dlen_sum = 0.0;
    for (size_t k = 0; k < kFdnChannels; ++k) {
      dlen_sum += dlen_[k];
    }
    const double dlen_avg = std::max(1.0, dlen_sum / static_cast<double>(kFdnChannels));
    const double base_keep = std::clamp(1.0 - damp_mix_, 0.08, 1.0);
    for (size_t k = 0; k < kFdnChannels; ++k) {
      const double keep_c = std::pow(base_keep, dlen_[k] / dlen_avg);
      damp_mix_ch_[k] = std::clamp(1.0 - keep_c, 0.0, 0.92);
    }

    sleep_hold_ = static_cast<uint32_t>(
        std::max(std::floor(1.5 * sample_rate_), std::floor(std::min(6.0, dec_safe) * sample_rate_)));
  }

  double sample_rate_ = 48000.0;
  bool enabled_ = false;
  double mix_pct_ = 25.0;
  double size_pct_ = 50.0;
  double decay_sec_ = 1.8;
  double predelay_ms_ = 15.0;
  double damp_pct_ = 40.0;
  double low_cut_hz_ = 150.0;
  double hi_cut_hz_ = 9500.0;
  double character_pct_ = 55.0;
  bool use_ir_ = false;
  int mode_ = 0;  // 0=Room, 1=Plate, 2=Hall, 3=Spring, 4=Shimmer, 5=Bloom, 6=Cloud
  int last_mode_ = 0;
  bool freeze_ = false;
  bool shimmer_dark_ = false;
  bool last_shimmer_dark_ = false;
  bool duck_ = false;

  OnePoleSmoother enable_smoother_;
  OnePoleSmoother mix_smoother_;
  OnePoleSmoother size_smoother_;
  OnePoleSmoother decay_smoother_;
  OnePoleSmoother predelay_smoother_;
  OnePoleSmoother damp_smoother_;
  OnePoleSmoother low_cut_smoother_;
  OnePoleSmoother hi_cut_smoother_;
  OnePoleSmoother character_smoother_;
  OnePoleSmoother freeze_smoother_;

  std::array<std::vector<double>, kInputDiffStages> ap_in_l_{};
  std::array<std::vector<double>, kInputDiffStages> ap_in_r_{};
  std::array<std::vector<double>, kBloomDiffStages> ap_bloom_l_{};
  std::array<std::vector<double>, kBloomDiffStages> ap_bloom_r_{};
  std::array<std::vector<double>, kLoopDiffStages> ap_loop_{};
  std::vector<double> pd_l_;
  std::vector<double> pd_r_;
  std::array<std::vector<double>, kFdnChannels> fdn_buf_{};
  std::vector<double> shim_buf_l_;
  std::vector<double> shim_buf_r_;
  size_t shim_mask_ = 0;
  double shim_win_l_ = 4608.0;
  double shim_win_r_ = 5136.0;
  double shim_hp_c_ = 0.97;
  double shim_lp_c_ = 0.64;
  double shim_hp_l_ = 0.0;
  double shim_hp_r_ = 0.0;
  double shim_lp_l_ = 0.0;
  double shim_lp_r_ = 0.0;
  std::array<std::array<std::array<double, kShimApBuf>, 2>, 2> shim_ap_buf_{};
  std::array<std::array<size_t, 2>, 2> shim_ap_d_{{{211, 353}, {229, 379}}};
  size_t shim_ap_w_ = 0;
  std::array<std::array<std::array<double, kSpringBufSize>, kSpringStages>, kSpringChannels>
      spring_ap_{};
  size_t spring_w_ = 0;
  size_t spring_m_ = 6;
  size_t shim_w_ = 0;
  double shim_phase_l_ = 0.0;
  double shim_phase_r_ = 0.125;

  size_t ap_mask_ = 0;
  size_t pd_mask_ = 0;
  size_t fdn_mask_ = 0;

  std::array<size_t, kInputDiffStages> ap_in_d_l_{};
  std::array<size_t, kInputDiffStages> ap_in_d_r_{};
  std::array<size_t, kBloomDiffStages> ap_bloom_d_l_{};
  std::array<size_t, kBloomDiffStages> ap_bloom_d_r_{};
  std::array<size_t, kLoopDiffStages> ap_loop_d_{};
  std::array<double, kFdnChannels> dlen_{};
  std::array<double, kFdnChannels> fdn_g_{};
  size_t pd_smp_l_ = 64;
  size_t pd_smp_r_ = 64;
  std::array<size_t, 4> er_tap_l_{64, 128, 256, 384};
  std::array<size_t, 4> er_tap_r_{80, 160, 288, 416};
  double er_level_ = 0.30;
  double er_lp_l_ = 0.0;
  double er_lp_r_ = 0.0;
  double er_lp_c_ = 0.45;
  double decay_comp_ = 1.0;
  double shim_env_atk_c_ = 0.0005;
  double shim_env_rel_c_ = 0.00007;
  double shim_env_ = 0.0;
  double shim_in_atk_c_ = 0.004;
  double shim_in_rel_c_ = 0.00012;
  double shim_in_env_ = 0.0;
  std::vector<double> cloud_buf_l_;
  std::vector<double> cloud_buf_r_;
  size_t cloud_mask_ = 0;
  size_t cloud_w_ = 0;
  double cloud_lfo_ph_ = 0.0;
  double cloud_lfo_inc_ = 0.00005;
  double spring_a_ = 0.65;

  size_t w_ap_ = 0;
  size_t w_pd_ = 0;
  size_t w_fdn_ = 0;
  std::array<double, kLfoPairs> lfo_ph_{};
  uint32_t lfo_cnt_ = 0;
  std::array<double, kLfoPairs> lfo_inc16_{};
  double mod_smp_ = 0.0;
  double rot_depth_ = 0.0;
  std::array<double, kLfoPairs> m_sin_{};
  std::array<double, kLfoPairs> dm_sin_{};
  std::array<double, kLfoPairs> m_cos_{};
  std::array<double, kLfoPairs> dm_cos_{};
  std::array<double, kLfoPairs> rot_c_{1.0, 1.0, 1.0, 1.0, 1.0, 1.0, 1.0, 1.0};
  std::array<double, kLfoPairs> drot_c_{};
  std::array<double, kLfoPairs> rot_s_{};
  std::array<double, kLfoPairs> drot_s_{};
  double duck_atk_c_ = 0.003;
  double duck_rel_c_ = 0.00013;
  double duck_env_ = 0.0;

  double diff_g1_ = 0.62;
  double diff_g2_ = 0.54;
  double bloom_diff_g_ = 0.0;
  double loop_diff_g_ = 0.36;
  double hp_cut_amt_ = 0.08;
  double shimmer_amt_ = 0.0;
  double wet_out_scale_ = 0.60;

  double lc_c_ = 0.0;
  double lc_1mc_ = 1.0;
  double hc_c_ = 0.5;
  double damp_mix_ = 0.5;
  std::array<double, kFdnChannels> damp_mix_ch_{};
  std::array<double, kFdnChannels> hp_fdn_{};
  std::array<double, kFdnChannels> lp_fdn_{};
  double ir_lp_l_ = 0.0;
  double ir_lp_r_ = 0.0;
  BiquadCoeffs wet_hp_c_{};
  BiquadCoeffs wet_lp_c_{};
  BiquadCoeffs wet_mud_c_{};
  BiquadCoeffs spring_res_c_{};
  BiquadCoeffs shim_lp2_c_{};
  BiquadState wet_hp_l_{};
  BiquadState wet_hp_r_{};
  BiquadState wet_lp_l_{};
  BiquadState wet_lp_r_{};
  BiquadState wet_mud_l_{};
  BiquadState wet_mud_r_{};
  BiquadState spring_res_l_{};
  BiquadState spring_res_r_{};
  BiquadState shim_lp2_l_{};
  BiquadState shim_lp2_r_{};

  uint32_t sleep_cnt_ = 0;
  uint32_t sleep_hold_ = 72000;
  bool is_sleeping_ = false;
  bool algo_dirty_ = true;
  bool cleared_on_bypass_ = false;
  bool trails_ = false;

  RawIrData raw_ir_;
  std::atomic<IrSlot*> pending_ir_{nullptr};
  IrSlot* active_ir_ = nullptr;
  IrSlot* fading_ir_ = nullptr;
  uint32_t ir_fade_pos_ = 0;
  uint32_t ir_fade_len_ = 0;
  std::atomic<bool> has_ir_{false};
  RetireRing<IrSlot, 32> retired_;

  std::array<float, kChunkSize> ir_raw_l_{};
  std::array<float, kChunkSize> ir_raw_r_{};
  std::array<float, kChunkSize> ir_pd_l_{};
  std::array<float, kChunkSize> ir_pd_r_{};
  std::array<float, kChunkSize> ir_wet_l_{};
  std::array<float, kChunkSize> ir_wet_r_{};
  std::array<float, kChunkSize> ir_fade_l_{};
  std::array<float, kChunkSize> ir_fade_r_{};
  std::array<double, kChunkSize> ir_en_buf_{};
};

}  // namespace rt_amp::dsp
