#pragma once

#include "dsp/Biquad.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>

namespace rt_amp::dsp {

// Zero-allocation guitar auto-swell (volume pedal envelope with 4 ms lookahead):
// 0 = Violin (smooth S-curve bow swell)
// 1 = Slow Pad (long ambient concave rise)
// 2 = Rev Gate (concave rise + crisp gate cutoff governed by Release)
// Uses a 100 Hz sidechain HPF, RMS envelope detector, non-retriggering 4-state
// envelope machine, and logarithmic dB volume-pedal taper so low-note pick decays
// never trigger choppy tremolo/stutter artifacts.
class AutoSwell {
 public:
  static constexpr size_t kMaxLookahead = 1024;
  static constexpr size_t kLaMask = kMaxLookahead - 1u;

  enum class SwellState : uint8_t {
    kArmed = 0,
    kDipping = 1,
    kSwelling = 2,
    kOpen = 3,
  };

  void prepare(double sample_rate) noexcept {
    sample_rate_ = std::max(8000.0, sample_rate);
    lookahead_smp_ =
        std::clamp(static_cast<size_t>(std::llround(0.004 * sample_rate_)), size_t(1), kLaMask);

    enable_smoother_.set_tau(0.006, sample_rate_);
    rise_smoother_.set_tau(0.015, sample_rate_);
    sens_smoother_.set_tau(0.010, sample_rate_);
    release_smoother_.set_tau(0.010, sample_rate_);
    level_smoother_.set_tau(0.006, sample_rate_);

    det_hp_.set_cutoff(sample_rate_, 100.0);
    onset_hp_.set_cutoff(sample_rate_, 1400.0);

    fast_atk_c_ = 1.0 - std::exp(-1.0 / std::max(1.0, 0.005 * sample_rate_));
    fast_rel_c_ = 1.0 - std::exp(-1.0 / std::max(1.0, 0.075 * sample_rate_));
    slow_atk_c_ = 1.0 - std::exp(-1.0 / std::max(1.0, 0.140 * sample_rate_));
    slow_rel_c_ = 1.0 - std::exp(-1.0 / std::max(1.0, 0.280 * sample_rate_));
    onset_fast_atk_c_ = 1.0 - std::exp(-1.0 / std::max(1.0, 0.0012 * sample_rate_));
    onset_fast_rel_c_ = 1.0 - std::exp(-1.0 / std::max(1.0, 0.018 * sample_rate_));
    onset_slow_atk_c_ = 1.0 - std::exp(-1.0 / std::max(1.0, 0.035 * sample_rate_));
    onset_slow_rel_c_ = 1.0 - std::exp(-1.0 / std::max(1.0, 0.095 * sample_rate_));
    gain_smooth_c_ = 1.0 - std::exp(-1.0 / std::max(1.0, 0.0045 * sample_rate_));
    // Duck in ~4.5 ms so the 4 ms lookahead masks the new pick attack cleanly without clicking
    dip_dec_ = 1.0 / std::max(8.0, 0.0045 * sample_rate_);
    retrig_lockout_min_ = static_cast<uint32_t>(std::max(64.0, 0.055 * sample_rate_));
    retrig_lockout_max_ = static_cast<uint32_t>(std::max(64.0, 0.110 * sample_rate_));

    snap_targets();
    reset();
  }

  void set_enabled(bool enabled) noexcept { enabled_ = enabled; }
  void set_mode(int mode) noexcept { mode_ = std::clamp(mode, 0, 2); }
  void set_rise_ms(double ms) noexcept { rise_ms_ = std::clamp(ms, 40.0, 1200.0); }
  void set_sens_pct(double pct) noexcept { sens_pct_ = std::clamp(pct, 0.0, 100.0); }
  void set_release_ms(double ms) noexcept { release_ms_ = std::clamp(ms, 40.0, 1200.0); }
  void set_depth_pct(double pct) noexcept { set_release_ms(40.0 + std::clamp(pct, 0.0, 100.0) * 11.6); }
  void set_level_db(double db) noexcept { level_db_ = std::clamp(db, -12.0, 12.0); }

  uint32_t latency_samples() const noexcept {
    return enabled_ ? static_cast<uint32_t>(lookahead_smp_) : 0u;
  }

  float env_norm() const noexcept { return env_norm_.load(std::memory_order_relaxed); }
  float thresh_norm() const noexcept { return thresh_norm_.load(std::memory_order_relaxed); }
  bool is_open() const noexcept { return is_open_.load(std::memory_order_relaxed); }

  void snap_targets() noexcept {
    enable_smoother_.snap(enabled_ ? 1.0 : 0.0);
    rise_smoother_.snap(rise_ms_);
    sens_smoother_.snap(sens_pct_ * 0.01);
    release_smoother_.snap(release_ms_);
    level_smoother_.snap(db_to_linear(level_db_));
  }

  void reset() noexcept {
    la_l_.fill(0.0);
    la_r_.fill(0.0);
    la_w_ = 0;
    det_hp_.reset();
    onset_hp_.reset();
    env_fast_sq_ = 0.0;
    env_slow_sq_ = 0.0;
    onset_fast_ = 0.0;
    onset_slow_ = 0.0;
    state_ = SwellState::kArmed;
    swell_prog_ = 0.0;
    cur_gain_ = 0.001;  // -60 dB floor
    hold_cnt_ = 0;
    since_trig_cnt_ = 0;
    onset_armed_ = false;
    bb_armed_ = false;
    cleared_on_bypass_ = false;
    env_norm_.store(0.0f, std::memory_order_relaxed);
    thresh_norm_.store(static_cast<float>(((-24.0 - 34.0 * (sens_pct_ * 0.01)) + 64.0) / 64.0),
                       std::memory_order_relaxed);
    is_open_.store(false, std::memory_order_relaxed);
  }

  void process(const float* in_l,
               const float* in_r,
               float* out_l,
               float* out_r,
               uint32_t nframes) noexcept {
    const double target_en = enabled_ ? 1.0 : 0.0;
    if (!enabled_ && enable_smoother_.settled(0.0)) {
      if (!cleared_on_bypass_) {
        reset();
        cleared_on_bypass_ = true;
      }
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
    cleared_on_bypass_ = false;

    const double target_sens = sens_pct_ * 0.01;
    const double target_lvl = db_to_linear(level_db_);
    double last_env_db = -64.0;
    double last_thresh_db = -24.0 - 34.0 * target_sens;

    for (uint32_t i = 0; i < nframes; ++i) {
      const double en = enable_smoother_.next(target_en);
      const double rise = rise_smoother_.next(rise_ms_);
      const double sens = sens_smoother_.next(target_sens);
      const double rel_ms = release_smoother_.next(release_ms_);
      const double lvl = level_smoother_.next(target_lvl);

      const double raw_l = static_cast<double>(sanitize_sample(in_l[i]));
      const double raw_r = static_cast<double>(sanitize_sample(in_r[i]));

      la_l_[la_w_] = raw_l;
      la_r_[la_w_] = raw_r;
      const size_t r_pos = (la_w_ - lookahead_smp_) & kLaMask;
      const double del_l = la_l_[r_pos];
      const double del_r = la_r_[r_pos];
      la_w_ = (la_w_ + 1u) & kLaMask;

      // Sidechain 100 Hz HPF + true RMS envelope eliminates low-note beat ripple
      const double mono_in = 0.5 * (raw_l + raw_r) + kAntiDenorm;
      const double sc_mono = det_hp_.process(mono_in);
      const double sq = sc_mono * sc_mono;
      env_fast_sq_ += ((sq > env_fast_sq_) ? fast_atk_c_ : fast_rel_c_) * (sq - env_fast_sq_);
      env_slow_sq_ += ((sq > env_slow_sq_) ? slow_atk_c_ : slow_rel_c_) * (sq - env_slow_sq_);

      const double env_fast = std::sqrt(std::max(0.0, env_fast_sq_));
      const double env_slow = std::sqrt(std::max(0.0, env_slow_sq_));

      // Dedicated High-Frequency Pick-Onset Detector (1400 Hz HPF):
      // catches consecutive pick attacks even while previous notes/chords ring out,
      // while remaining immune to low-string fundamental beat ripple.
      const double hf_abs = std::abs(onset_hp_.process(mono_in));
      onset_fast_ += ((hf_abs > onset_fast_) ? onset_fast_atk_c_ : onset_fast_rel_c_) *
                     (hf_abs - onset_fast_);
      onset_slow_ += ((hf_abs > onset_slow_) ? onset_slow_atk_c_ : onset_slow_rel_c_) *
                     (hf_abs - onset_slow_);

      // Threshold window calibrated cleanly for guitar RMS (-26..-58 dB)
      const double env_db = (env_fast > 1.0e-5) ? (20.0 * std::log10(env_fast)) : -96.0;
      const double open_db = -26.0 - 32.0 * sens;
      const double rearm_db = open_db - 9.0;
      const double open_lin = db_to_linear(open_db);
      last_env_db = env_db;
      last_thresh_db = open_db;

      const uint32_t hold_samples =
          static_cast<uint32_t>(std::max(64.0, (rel_ms * 0.25) * 0.001 * sample_rate_));
      const uint32_t retrig_lockout = static_cast<uint32_t>(
          static_cast<double>(retrig_lockout_max_) -
          sens * static_cast<double>(retrig_lockout_max_ - retrig_lockout_min_));

      // Wait for each detector to settle past the previous attack before re-arming,
      // preventing the initial note step from falsely re-triggering itself.
      if (since_trig_cnt_ >= retrig_lockout) {
        if (!onset_armed_ && onset_fast_ <= onset_slow_ * 1.15) {
          onset_armed_ = true;
        }
        if (!bb_armed_ && env_fast <= env_slow * 1.15) {
          bb_armed_ = true;
        }
      }

      // Sensitivity scales both HF pick-onset ratio (2.15..1.45) and broadband jump (1.95..1.45)
      const double hf_ratio = 2.15 - 0.70 * sens;
      const double bb_ratio = 1.95 - 0.50 * sens;
      const double hf_floor = open_lin * 0.35;
      const bool hf_onset =
          onset_armed_ && (onset_fast_ > hf_floor) && (onset_fast_ > onset_slow_ * hf_ratio);
      const bool bb_onset =
          bb_armed_ && (env_fast > open_lin * 1.15) && (env_fast > env_slow * bb_ratio);
      const bool fresh_onset =
          (since_trig_cnt_ >= retrig_lockout) && (env_db >= open_db) && (hf_onset || bb_onset);

      double eff_rise_ms = rise;
      if (mode_ == 1) {
        eff_rise_ms *= 1.65;
      }
      const double atk_inc = 1.0 / std::max(16.0, eff_rise_ms * 0.001 * sample_rate_);
      const double rel_dec = 1.0 / std::max(16.0, rel_ms * 0.001 * sample_rate_);

      double target_gain = 0.001;
      switch (state_) {
        case SwellState::kArmed: {
          swell_prog_ = 0.0;
          if (env_db >= open_db) {
            hold_cnt_ = 0;
            since_trig_cnt_ = 0;
            onset_armed_ = false;
            bb_armed_ = false;
            if (cur_gain_ > 0.015) {
              state_ = SwellState::kDipping;
            } else {
              cur_gain_ = 0.001;
              state_ = SwellState::kSwelling;
            }
          } else {
            cur_gain_ = std::max(0.001, cur_gain_ - rel_dec * cur_gain_);
          }
          break;
        }
        case SwellState::kDipping: {
          swell_prog_ = 0.0;
          ++since_trig_cnt_;
          cur_gain_ = std::max(0.001, cur_gain_ - dip_dec_);
          if (cur_gain_ <= 0.003) {
            cur_gain_ = 0.001;
            state_ = SwellState::kSwelling;
          }
          break;
        }
        case SwellState::kSwelling: {
          ++since_trig_cnt_;
          // Allow re-triggering on a distinct new pick onset once past the initial attack window
          if (swell_prog_ >= 0.14 && fresh_onset) {
            state_ = SwellState::kDipping;
            since_trig_cnt_ = 0;
            hold_cnt_ = 0;
            onset_armed_ = false;
            bb_armed_ = false;
            break;
          }
          if (mode_ == 2 && env_db < open_db - 4.0) {
            swell_prog_ = std::max(0.0, swell_prog_ - rel_dec * 1.5);
            if (swell_prog_ <= 0.001 && env_db < rearm_db) {
              state_ = SwellState::kArmed;
            }
          } else {
            swell_prog_ = std::min(1.0, swell_prog_ + atk_inc);
            if (swell_prog_ >= 1.0) {
              state_ = SwellState::kOpen;
              hold_cnt_ = 0;
            }
          }
          const double shaped =
              (mode_ == 0) ? (swell_prog_ * swell_prog_ * (3.0 - 2.0 * swell_prog_))
                           : (swell_prog_ * swell_prog_);
          target_gain = db_to_linear(-60.0 * (1.0 - shaped));
          cur_gain_ += gain_smooth_c_ * (target_gain - cur_gain_);
          break;
        }
        case SwellState::kOpen: {
          ++since_trig_cnt_;
          if (mode_ == 2 && env_db < open_db - 4.0) {
            swell_prog_ = std::max(0.0, swell_prog_ - rel_dec * 1.5);
            const double shaped = swell_prog_ * swell_prog_;
            target_gain = db_to_linear(-60.0 * (1.0 - shaped));
            cur_gain_ += gain_smooth_c_ * (target_gain - cur_gain_);
            if (swell_prog_ <= 0.001) {
              state_ = SwellState::kArmed;
            }
          } else if (env_db < rearm_db) {
            cur_gain_ += gain_smooth_c_ * (1.0 - cur_gain_);
            if (++hold_cnt_ >= hold_samples) {
              state_ = SwellState::kArmed;
              hold_cnt_ = 0;
            }
          } else {
            hold_cnt_ = 0;
            cur_gain_ += gain_smooth_c_ * (1.0 - cur_gain_);
            if (fresh_onset) {
              state_ = SwellState::kDipping;
              since_trig_cnt_ = 0;
              onset_armed_ = false;
              bb_armed_ = false;
            }
          }
          break;
        }
      }

      const double wet_l = del_l * cur_gain_ * lvl;
      const double wet_r = del_r * cur_gain_ * lvl;
      const double base_l = raw_l + en * (del_l - raw_l);
      const double base_r = raw_r + en * (del_r - raw_r);
      out_l[i] = static_cast<float>(base_l + en * (wet_l - base_l));
      out_r[i] = static_cast<float>(base_r + en * (wet_r - base_r));
    }

    env_norm_.store(static_cast<float>(std::clamp((last_env_db + 64.0) / 64.0, 0.0, 1.0)),
                    std::memory_order_relaxed);
    thresh_norm_.store(static_cast<float>(std::clamp((last_thresh_db + 64.0) / 64.0, 0.0, 1.0)),
                       std::memory_order_relaxed);
    is_open_.store(state_ == SwellState::kSwelling || state_ == SwellState::kOpen,
                   std::memory_order_relaxed);
  }

 private:
  double sample_rate_ = 48000.0;
  size_t lookahead_smp_ = 192;
  bool enabled_ = false;
  int mode_ = 0;  // 0=Violin, 1=Slow Pad, 2=Rev Gate
  double rise_ms_ = 420.0;
  double sens_pct_ = 58.0;
  double release_ms_ = 320.0;
  double level_db_ = 0.0;

  OnePoleSmoother enable_smoother_;
  OnePoleSmoother rise_smoother_;
  OnePoleSmoother sens_smoother_;
  OnePoleSmoother release_smoother_;
  OnePoleSmoother level_smoother_;

  TptHpf1 det_hp_{};
  TptHpf1 onset_hp_{};
  double fast_atk_c_ = 0.01;
  double fast_rel_c_ = 0.001;
  double slow_atk_c_ = 0.001;
  double slow_rel_c_ = 0.0005;
  double onset_fast_atk_c_ = 0.02;
  double onset_fast_rel_c_ = 0.001;
  double onset_slow_atk_c_ = 0.001;
  double onset_slow_rel_c_ = 0.0003;
  double gain_smooth_c_ = 0.01;
  double dip_dec_ = 0.005;
  uint32_t retrig_lockout_min_ = 2640;
  uint32_t retrig_lockout_max_ = 5280;

  std::array<double, kMaxLookahead> la_l_{};
  std::array<double, kMaxLookahead> la_r_{};
  size_t la_w_ = 0;

  double env_fast_sq_ = 0.0;
  double env_slow_sq_ = 0.0;
  double onset_fast_ = 0.0;
  double onset_slow_ = 0.0;
  SwellState state_ = SwellState::kArmed;
  uint32_t hold_cnt_ = 0;
  uint32_t since_trig_cnt_ = 0;
  bool onset_armed_ = false;
  bool bb_armed_ = false;
  double swell_prog_ = 0.0;
  double cur_gain_ = 0.001;
  bool cleared_on_bypass_ = false;

  std::atomic<float> env_norm_{0.0f};
  std::atomic<float> thresh_norm_{0.35f};
  std::atomic<bool> is_open_{false};
};

}  // namespace rt_amp::dsp
