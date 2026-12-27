#pragma once

#include "dsp/Biquad.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace rt_amp::dsp {

// Zero-allocation natural human-feel stereo doubler (Neural DSP inspired).
// Keeps Left 100% dry and untouched for rock-solid mono/stereo tone integrity.
// Right uses a pure integer-sample delay with +1.3 dB Haas precedence balance,
// transient-triggered random human timing per note via click-free 10 ms dual-tap
// crossfades (zero pitch-bend / Doppler chirp, zero continuous chorus wobble),
// and a subtle 40 ms per-onset pick-attack velocity ramp back to unity.
// Placed post-ModularChain and pre-Output; auto-bypasses cleanly when off or <= 0.05 ms.
class Doubler {
 public:
  static constexpr size_t kBufSize = 8192;
  static constexpr size_t kBufMask = kBufSize - 1u;

  void prepare(double sample_rate) noexcept {
    sample_rate_ = std::max(8000.0, sample_rate);
    wet_smoother_.set_tau(0.004, sample_rate_);

    // High-pass (~1.2 kHz) transient detector so pick attacks stand out even on heavily
    // compressed high-gain amps, with 4 ms fast / 45 ms slow envelopes + 240 ms refractory
    det_hp_coeff_ = std::exp(-kTwoPi * 1200.0 / sample_rate_);
    env_fast_atk_ = 1.0 - std::exp(-1.0 / std::max(1.0, 0.004 * sample_rate_));
    env_fast_rel_ = 1.0 - std::exp(-1.0 / std::max(1.0, 0.020 * sample_rate_));
    env_slow_atk_ = 1.0 - std::exp(-1.0 / std::max(1.0, 0.045 * sample_rate_));
    env_slow_rel_ = 1.0 - std::exp(-1.0 / std::max(1.0, 0.160 * sample_rate_));
    refractory_len_ = static_cast<int>(std::max(1.0, std::round(0.240 * sample_rate_)));

    // 10 ms linear dual-tap crossfade (zero pitch shift) + 40 ms linear pick-attack ramp
    xfade_len_ = static_cast<int>(std::max(1.0, std::round(0.010 * sample_rate_)));
    atk_ramp_len_ = static_cast<int>(std::max(1.0, std::round(0.040 * sample_rate_)));

    snap_targets();
    reset();
  }

  void set_enabled(bool enabled) noexcept { enabled_ = enabled; }
  bool is_enabled() const noexcept { return enabled_; }

  void set_spread_ms(double ms) noexcept { spread_ms_ = std::clamp(ms, 0.0, 20.0); }
  double spread_ms() const noexcept { return spread_ms_; }

  bool is_active() const noexcept { return enabled_ && spread_ms_ > 0.05; }

  void snap_targets() noexcept {
    wet_smoother_.snap(is_active() ? 1.0 : 0.0);
    last_spread_ms_ = spread_ms_;
    const size_t init_smp = ms_to_delay_samples(default_delay_ms(spread_ms_));
    tap_cur_smp_ = init_smp;
    tap_old_smp_ = init_smp;
    tap_new_smp_ = init_smp;
    xfade_pos_ = xfade_len_;
    atk_ramp_pos_ = atk_ramp_len_;
    atk_gain_start_ = 1.0;
  }

  void reset() noexcept {
    buf_r_.fill(0.0f);
    w_pos_ = 0u;
    prng_state_ = 0x6D2B79F5u;
    det_hp_x1_ = 0.0;
    det_hp_y1_ = 0.0;
    env_fast_ = 0.0;
    env_slow_ = 0.0;
    refractory_ = 0;
    last_spread_ms_ = spread_ms_;
    const size_t init_smp = ms_to_delay_samples(default_delay_ms(spread_ms_));
    tap_cur_smp_ = init_smp;
    tap_old_smp_ = init_smp;
    tap_new_smp_ = init_smp;
    xfade_pos_ = xfade_len_;
    atk_ramp_pos_ = atk_ramp_len_;
    atk_gain_start_ = 1.0;
  }

  void process(float* ch_l, float* ch_r, uint32_t nframes) noexcept {
    if (!ch_l || !ch_r || nframes == 0u) {
      return;
    }
    const bool active = is_active();
    const double target_wet = active ? 1.0 : 0.0;
    if (!active && wet_smoother_.settled(0.0)) {
      return;
    }

    // Haas precedence compensation on Right only (+1.30 dB at >= 2 ms, tapered smoothly below)
    const double haas_scale = std::clamp(spread_ms_ / 2.0, 0.0, 1.0);
    const double haas_r = db_to_linear(1.30 * haas_scale);

    // If the user moves the Spread knob appreciably while idle, crossfade cleanly to new range
    if (active && xfade_pos_ >= xfade_len_ && std::abs(spread_ms_ - last_spread_ms_) > 0.25) {
      last_spread_ms_ = spread_ms_;
      trigger_tap_change(false);
    }

    const double inv_xfade = 1.0 / static_cast<double>(std::max(1, xfade_len_));
    const double inv_atk_ramp = 1.0 / static_cast<double>(std::max(1, atk_ramp_len_));

    for (uint32_t i = 0; i < nframes; ++i) {
      const float in_l_f = sanitize_sample(ch_l[i]);
      const float in_r_f = sanitize_sample(ch_r[i]);
      const double in_r = static_cast<double>(in_r_f);

      buf_r_[w_pos_] = in_r_f;

      // High-passed transient detector -> per-note human timing + pick-attack velocity on R
      const double mono_in = 0.5 * (static_cast<double>(in_l_f) + in_r);
      const double hp_out = det_hp_coeff_ * (det_hp_y1_ + mono_in - det_hp_x1_);
      det_hp_x1_ = mono_in;
      det_hp_y1_ = hp_out;
      const double abs_hp = std::abs(hp_out);
      env_fast_ += (abs_hp > env_fast_ ? env_fast_atk_ : env_fast_rel_) * (abs_hp - env_fast_);
      env_slow_ += (abs_hp > env_slow_ ? env_slow_atk_ : env_slow_rel_) * (abs_hp - env_slow_);

      if (refractory_ > 0) {
        --refractory_;
      } else if (active && xfade_pos_ >= xfade_len_ &&
                 env_fast_ > 1.38 * env_slow_ && env_fast_ > 0.008) {
        refractory_ = refractory_len_;
        last_spread_ms_ = spread_ms_;
        trigger_tap_change(true);
      }

      // Pure integer-sample delay tap(s) with 10 ms linear crossfade (zero pitch shift)
      double del_r = 0.0;
      if (xfade_pos_ < xfade_len_) {
        const double t = static_cast<double>(xfade_pos_ + 1) * inv_xfade;
        const double s_old = static_cast<double>(buf_r_[(w_pos_ - tap_old_smp_) & kBufMask]);
        const double s_new = static_cast<double>(buf_r_[(w_pos_ - tap_new_smp_) & kBufMask]);
        del_r = s_old + t * (s_new - s_old);
        ++xfade_pos_;
        if (xfade_pos_ >= xfade_len_) {
          tap_cur_smp_ = tap_new_smp_;
        }
      } else {
        del_r = static_cast<double>(buf_r_[(w_pos_ - tap_cur_smp_) & kBufMask]);
      }

      // 40 ms linear pick-attack velocity ramp back to 1.0 once crossfade completes
      double atk_gain = 1.0;
      if (xfade_pos_ >= xfade_len_ && atk_ramp_pos_ < atk_ramp_len_) {
        const double u = static_cast<double>(atk_ramp_pos_) * inv_atk_ramp;
        atk_gain = atk_gain_start_ + u * (1.0 - atk_gain_start_);
        ++atk_ramp_pos_;
      }

      const double wet = wet_smoother_.next(target_wet);
      const double wet_r = del_r * haas_r * atk_gain;

      // Left stays 100% untouched; Right blends smoothly on enable/disable
      ch_l[i] = in_l_f;
      ch_r[i] = sanitize_sample(static_cast<float>(in_r + wet * (wet_r - in_r)));

      w_pos_ = (w_pos_ + 1u) & kBufMask;
    }
  }

 private:
  double default_delay_ms(double spread) const noexcept {
    const double scale = std::clamp(spread / 3.0, 0.0, 1.0);
    return std::max(0.5, spread + 4.5 * scale);
  }

  double pick_random_delay_ms() noexcept {
    // Matches Neural DSP spread distribution: base spread + [-2.0 .. +11.5] ms human timing window
    const double scale = std::clamp(spread_ms_ / 3.0, 0.0, 1.0);
    const double offset_ms = (-2.0 + 13.5 * next_unit_random()) * scale;
    const double min_ms = std::min(1.0, std::max(0.25, spread_ms_ * 0.5));
    return std::clamp(spread_ms_ + offset_ms, min_ms, 36.0);
  }

  size_t ms_to_delay_samples(double ms) const noexcept {
    const double max_d = static_cast<double>(kBufSize - 8u);
    const double smp = std::clamp(std::round(ms * sample_rate_ * 0.001), 1.0, max_d);
    return static_cast<size_t>(smp);
  }

  void trigger_tap_change(bool with_pick_variation) noexcept {
    size_t next_smp = ms_to_delay_samples(pick_random_delay_ms());
    // Avoid picking nearly the exact same tap twice in a row on consecutive notes
    const size_t min_delta = static_cast<size_t>(std::max(1.0, std::round(0.0012 * sample_rate_)));
    if (next_smp + min_delta > tap_cur_smp_ && tap_cur_smp_ + min_delta > next_smp) {
      next_smp = ms_to_delay_samples(pick_random_delay_ms());
    }
    tap_old_smp_ = tap_cur_smp_;
    tap_new_smp_ = next_smp;
    xfade_pos_ = 0;

    if (with_pick_variation) {
      const double scale = std::clamp(spread_ms_ / 3.0, 0.0, 1.0);
      // Random +/-22% (~+/-1.9 dB) pick-attack variation, linearly decaying back to 1.0 over 40 ms
      atk_gain_start_ = 1.0 + (next_unit_random() * 2.0 - 1.0) * 0.22 * scale;
      atk_ramp_pos_ = 0;
    } else {
      atk_gain_start_ = 1.0;
      atk_ramp_pos_ = atk_ramp_len_;
    }
  }

  double next_unit_random() noexcept {
    uint32_t x = prng_state_;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    prng_state_ = (x != 0u) ? x : 0x6D2B79F5u;
    return static_cast<double>(prng_state_ & 0x00FFFFFFu) / 16777215.0;
  }

  double sample_rate_ = 48000.0;
  bool enabled_ = false;
  double spread_ms_ = 6.0;
  double last_spread_ms_ = 6.0;

  OnePoleSmoother wet_smoother_;
  std::array<float, kBufSize> buf_r_{};
  size_t w_pos_ = 0u;

  size_t tap_cur_smp_ = 504u;
  size_t tap_old_smp_ = 504u;
  size_t tap_new_smp_ = 504u;
  int xfade_pos_ = 480;
  int xfade_len_ = 480;

  double atk_gain_start_ = 1.0;
  int atk_ramp_pos_ = 1920;
  int atk_ramp_len_ = 1920;

  uint32_t prng_state_ = 0x6D2B79F5u;
  double det_hp_coeff_ = 0.85;
  double det_hp_x1_ = 0.0;
  double det_hp_y1_ = 0.0;
  double env_fast_ = 0.0;
  double env_slow_ = 0.0;
  double env_fast_atk_ = 0.02;
  double env_fast_rel_ = 0.002;
  double env_slow_atk_ = 0.001;
  double env_slow_rel_ = 0.0004;
  int refractory_ = 0;
  int refractory_len_ = 8640;
};

}  // namespace rt_amp::dsp
