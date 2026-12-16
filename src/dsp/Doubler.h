#pragma once

#include "dsp/Biquad.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace rt_amp::dsp {

// Zero-allocation natural human-feel stereo doubler (Neural DSP + TC Mimiq inspired).
// Combines transient-triggered human timing randomization, Ornstein-Uhlenbeck organic
// random-walk drift, Haas precedence stereo balance compensation, complementary micro-EQ
// tilt, and 2-stage cascaded staggered all-pass dispersion for mono-safe width.
// Placed post-ModularChain and pre-Output; auto-bypasses cleanly when off or <= 0.05 ms.
class Doubler {
 public:
  static constexpr size_t kBufSize = 8192;
  static constexpr size_t kBufMask = kBufSize - 1u;

  void prepare(double sample_rate) noexcept {
    sample_rate_ = std::max(8000.0, sample_rate);
    wet_smoother_.set_tau(0.004, sample_rate_);
    delay_smoother_.set_tau(0.045, sample_rate_);

    // Transient detector (1 ms fast / 25 ms slow) + 85 ms refractory cooldown + 7 ms attack dip
    env_fast_atk_ = 1.0 - std::exp(-1.0 / std::max(1.0, 0.001 * sample_rate_));
    env_fast_rel_ = 1.0 - std::exp(-1.0 / std::max(1.0, 0.012 * sample_rate_));
    env_slow_atk_ = 1.0 - std::exp(-1.0 / std::max(1.0, 0.025 * sample_rate_));
    env_slow_rel_ = 1.0 - std::exp(-1.0 / std::max(1.0, 0.060 * sample_rate_));
    refractory_len_ = static_cast<int>(std::max(1.0, std::round(0.085 * sample_rate_)));
    dip_decay_ = std::exp(-1.0 / std::max(1.0, 0.007 * sample_rate_));

    // Ornstein-Uhlenbeck 2nd-order LP random walk (~0.8 Hz)
    ou_coeff_ = 1.0 - std::exp(-kTwoPi * 0.8 / sample_rate_);

    // Complementary two-guitar micro-EQ tilt (+0.7 dB L / -0.7 dB R @ 2600 Hz) + 6.5 kHz R air LP
    tilt_l_c_ = BiquadCoeffs::make_peak(sample_rate_, 2600.0, 0.8, 0.7);
    tilt_r_c_ = BiquadCoeffs::make_peak(sample_rate_, 2600.0, 0.8, -0.7);
    air_lp_c_ = BiquadCoeffs::make_lp1(sample_rate_, std::min(6500.0, sample_rate_ * 0.42));

    // Staggered 2-stage 1st-order all-pass coefficients (L: 320 & 1450 Hz, R: 580 & 2600 Hz)
    auto make_ap1 = [this](double freq_hz) noexcept -> double {
      const double f = std::min(freq_hz, sample_rate_ * 0.40);
      const double t = std::tan(kPi * f / sample_rate_);
      return (t - 1.0) / (t + 1.0);
    };
    ap_l1_a_ = make_ap1(320.0);
    ap_l2_a_ = make_ap1(1450.0);
    ap_r1_a_ = make_ap1(580.0);
    ap_r2_a_ = make_ap1(2600.0);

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
    human_factor_ = 0.86;
    delay_smoother_.snap(spread_ms_ * human_factor_);
  }

  void reset() noexcept {
    buf_r_.fill(0.0f);
    w_pos_ = 0u;
    prng_state_ = 0x6D2B79F5u;
    env_fast_ = 0.0;
    env_slow_ = 0.0;
    refractory_ = 0;
    human_factor_ = 0.86;
    dip_env_ = 0.0;
    ou_s1_ = 0.0;
    ou_s2_ = 0.0;
    tilt_l_s_.reset();
    tilt_r_s_.reset();
    air_lp_s_.reset();
    ap_l1_.reset();
    ap_l2_.reset();
    ap_r1_.reset();
    ap_r2_.reset();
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

    const double ms_to_smp = sample_rate_ * 0.001;
    const double max_d = static_cast<double>(kBufSize - 8u);
    const double spread_norm = std::clamp(spread_ms_ / 20.0, 0.0, 1.0);
    const double makeup_db = 1.6 * std::clamp(spread_ms_ / 6.0, 0.35, 1.0);
    const double haas_l = db_to_linear(makeup_db - 0.55 * spread_norm);
    const double haas_r = db_to_linear(makeup_db + 0.55 * spread_norm);
    const double drift_amp_ms = 0.30 * std::clamp(spread_ms_ / 10.0, 0.15, 1.0);
    const double dip_scale = db_to_linear(-1.5) - 1.0;

    for (uint32_t i = 0; i < nframes; ++i) {
      const float in_l_f = sanitize_sample(ch_l[i]);
      const float in_r_f = sanitize_sample(ch_r[i]);
      const double in_l = static_cast<double>(in_l_f);
      const double in_r = static_cast<double>(in_r_f);

      buf_r_[w_pos_] = in_r_f;

      // Transient detector -> micro-timing humanization + subtle pick-click dip on R
      const double abs_in = 0.5 * (std::abs(in_l) + std::abs(in_r));
      env_fast_ += (abs_in > env_fast_ ? env_fast_atk_ : env_fast_rel_) * (abs_in - env_fast_);
      env_slow_ += (abs_in > env_slow_ ? env_slow_atk_ : env_slow_rel_) * (abs_in - env_slow_);
      if (refractory_ > 0) {
        --refractory_;
      } else if (env_fast_ > 2.3 * env_slow_ && env_fast_ > 0.012) {
        refractory_ = refractory_len_;
        human_factor_ = 0.58 + 0.42 * next_unit_random();
        dip_env_ = 1.0;
      }

      // Ornstein-Uhlenbeck organic random walk (~0.8 Hz)
      const double white = next_unit_random() * 2.0 - 1.0;
      ou_s1_ += ou_coeff_ * (white * 3.8 - ou_s1_);
      ou_s2_ += ou_coeff_ * (ou_s1_ - ou_s2_);
      const double drift_ms = std::clamp(ou_s2_, -1.0, 1.0) * drift_amp_ms;

      const double wet = wet_smoother_.next(target_wet);
      const double base_ms = delay_smoother_.next(spread_ms_ * human_factor_);
      const double total_ms = std::max(0.25, base_ms + drift_ms);
      const double delay_smp = std::clamp(total_ms * ms_to_smp, 2.0, max_d);

      const double rpos = static_cast<double>(w_pos_) - delay_smp;
      const double rfloor = std::floor(rpos);
      const double frac = rpos - rfloor;
      const size_t i0 = static_cast<size_t>(static_cast<int64_t>(rfloor)) & kBufMask;
      const size_t im1 = (i0 - 1u) & kBufMask;
      const size_t i1 = (i0 + 1u) & kBufMask;
      const size_t i2 = (i0 + 2u) & kBufMask;
      const double del_r = hermite4(static_cast<double>(buf_r_[im1]),
                                    static_cast<double>(buf_r_[i0]),
                                    static_cast<double>(buf_r_[i1]),
                                    static_cast<double>(buf_r_[i2]), frac);

      // Complementary micro-EQ + 6.5 kHz air blend + 100% in-series 2-stage all-pass + Haas makeup
      const double l_tilted = tilt_l_s_.process(in_l, tilt_l_c_);
      const double l_ap = ap_l2_.process(ap_l1_.process(l_tilted, ap_l1_a_), ap_l2_a_);
      const double wet_l = l_ap * haas_l;

      const double r_dip = del_r * (1.0 + dip_scale * dip_env_);
      dip_env_ *= dip_decay_;
      const double r_air = air_lp_s_.process(r_dip, air_lp_c_);
      const double r_toned = r_dip * 0.85 + r_air * 0.15;
      const double r_tilted = tilt_r_s_.process(r_toned, tilt_r_c_);
      const double r_ap = ap_r2_.process(ap_r1_.process(r_tilted, ap_r1_a_), ap_r2_a_);
      const double wet_r = r_ap * haas_r;

      ch_l[i] = sanitize_sample(static_cast<float>(in_l + wet * (wet_l - in_l)));
      ch_r[i] = sanitize_sample(static_cast<float>(in_r + wet * (wet_r - in_r)));

      w_pos_ = (w_pos_ + 1u) & kBufMask;
    }
  }

 private:
  struct AllPass1 {
    double x1 = 0.0;
    double y1 = 0.0;
    void reset() noexcept {
      x1 = 0.0;
      y1 = 0.0;
    }
    double process(double x, double a) noexcept {
      const double y = a * x + x1 - a * y1;
      x1 = x;
      y1 = y;
      return y;
    }
  };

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

  OnePoleSmoother wet_smoother_;
  OnePoleSmoother delay_smoother_;
  std::array<float, kBufSize> buf_r_{};
  size_t w_pos_ = 0u;

  uint32_t prng_state_ = 0x6D2B79F5u;
  double env_fast_ = 0.0;
  double env_slow_ = 0.0;
  double env_fast_atk_ = 0.02;
  double env_fast_rel_ = 0.002;
  double env_slow_atk_ = 0.001;
  double env_slow_rel_ = 0.0004;
  int refractory_ = 0;
  int refractory_len_ = 4080;
  double human_factor_ = 0.86;
  double dip_env_ = 0.0;
  double dip_decay_ = 0.997;

  double ou_coeff_ = 0.0001;
  double ou_s1_ = 0.0;
  double ou_s2_ = 0.0;

  BiquadCoeffs tilt_l_c_{};
  BiquadCoeffs tilt_r_c_{};
  BiquadCoeffs air_lp_c_{};
  BiquadState tilt_l_s_{};
  BiquadState tilt_r_s_{};
  BiquadState air_lp_s_{};

  double ap_l1_a_ = 0.0;
  double ap_l2_a_ = 0.0;
  double ap_r1_a_ = 0.0;
  double ap_r2_a_ = 0.0;
  AllPass1 ap_l1_{};
  AllPass1 ap_l2_{};
  AllPass1 ap_r1_{};
  AllPass1 ap_r2_{};
};

}  // namespace rt_amp::dsp
