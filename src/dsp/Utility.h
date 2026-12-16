#pragma once

#include "dsp/Biquad.h"

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace rt_amp::dsp {

// Zero-allocation stereo utility module:
// 0 = Clean (100% transparent unity fast-path when neutral: Gain=0 dB, Width=100%, HP=20, LP=20k, !Phase, !Mono)
// 1 = Mid Boost (+4.5 dB musical 1.1 kHz mid boost)
// 2 = Bright (musical high-shelf sparkle)
// 3 = Stereo Wide (complementary all-pass on Side only -> 100% mono-compatible L+R sum!)
// (Legacy Lo-Fi / Mid Push compat preserved gracefully if mode mapped)
class Utility {
 public:
  void prepare(double sample_rate) noexcept {
    sample_rate_ = std::max(8000.0, sample_rate);
    enable_smoother_.set_tau(0.005, sample_rate_);
    gain_smoother_.set_tau(0.005, sample_rate_);
    width_smoother_.set_tau(0.008, sample_rate_);
    phase_smoother_.set_tau(0.005, sample_rate_);
    hp_hz_smoother_.set_tau(0.010, sample_rate_);
    lp_hz_smoother_.set_tau(0.010, sample_rate_);

    mid_push_c_ = BiquadCoeffs::make_peak(sample_rate_, 1100.0, 0.85, 4.5);
    bright_c_ = BiquadCoeffs::make_highshelf(sample_rate_, 3200.0, 0.7071, 4.0);

    const double w1 = std::tan(kPi * 420.0 / sample_rate_);
    const double w2 = std::tan(kPi * 1650.0 / sample_rate_);
    ap_a1_ = (1.0 - w1) / (1.0 + w1);
    ap_a2_ = (1.0 - w2) / (1.0 + w2);

    snap_targets();
    reset();
  }

  void set_enabled(bool enabled) noexcept { enabled_ = enabled; }
  void set_mode(int mode) noexcept { mode_ = std::clamp(mode, 0, 3); }
  void set_gain_db(double db) noexcept { gain_db_ = std::clamp(db, -24.0, 24.0); }
  void set_width_pct(double pct) noexcept { width_pct_ = std::clamp(pct, 0.0, 200.0); }
  void set_low_cut_hz(double hz) noexcept { low_cut_hz_ = std::clamp(hz, 20.0, 1200.0); }
  void set_hi_cut_hz(double hz) noexcept { hi_cut_hz_ = std::clamp(hz, 1200.0, 20000.0); }
  void set_phase_invert(bool inv) noexcept { phase_invert_ = inv; }
  void set_mono(bool mono) noexcept { mono_ = mono; }

  void snap_targets() noexcept {
    enable_smoother_.snap(enabled_ ? 1.0 : 0.0);
    gain_smoother_.snap(db_to_linear(gain_db_));
    width_smoother_.snap(width_pct_ * 0.01);
    phase_smoother_.snap(phase_invert_ ? -1.0 : 1.0);
    hp_hz_smoother_.snap(low_cut_hz_);
    lp_hz_smoother_.snap(hi_cut_hz_);
    update_cut_filters(low_cut_hz_, hi_cut_hz_);
  }

  void reset() noexcept {
    hp_l_.reset();
    hp_r_.reset();
    lp_l_.reset();
    lp_r_.reset();
    mode_bq_l_.reset();
    mode_bq_r_.reset();
    ap_s1_ = 0.0;
    ap_s2_ = 0.0;
    cleared_on_bypass_ = false;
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

    const double target_gain = db_to_linear(gain_db_);
    const double target_width = width_pct_ * 0.01;
    const double target_phase = phase_invert_ ? -1.0 : 1.0;

    // 100% transparent fast-path when enabled in neutral Clean defaults
    const bool neutral_clean =
        (mode_ == 0) && !mono_ && !phase_invert_ &&
        std::abs(gain_db_) < 1.0e-4 &&
        std::abs(width_pct_ - 100.0) < 1.0e-3 &&
        low_cut_hz_ <= 20.5 && hi_cut_hz_ >= 19950.0 &&
        gain_smoother_.settled(target_gain) &&
        width_smoother_.settled(target_width) &&
        phase_smoother_.settled(target_phase) &&
        hp_hz_smoother_.settled(low_cut_hz_) &&
        lp_hz_smoother_.settled(hi_cut_hz_);
    if (neutral_clean) {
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

    for (uint32_t i = 0; i < nframes; ++i) {
      const double en = enable_smoother_.next(target_en);
      const double gain = gain_smoother_.next(target_gain);
      const double width = width_smoother_.next(target_width);
      const double phase = phase_smoother_.next(target_phase);
      const double hp_hz = hp_hz_smoother_.next(low_cut_hz_);
      const double lp_hz = lp_hz_smoother_.next(hi_cut_hz_);
      if ((i & 15u) == 0u) {
        update_cut_filters(hp_hz, lp_hz);
      }

      const double raw_l = static_cast<double>(sanitize_sample(in_l[i]));
      const double raw_r = static_cast<double>(sanitize_sample(in_r[i]));

      double xl = raw_l;
      double xr = raw_r;

      if (hp_active_) {
        xl = hp_l_.process(xl + kAntiDenorm, hp_c_);
        xr = hp_r_.process(xr + kAntiDenorm, hp_c_);
      }
      if (lp_active_) {
        xl = lp_l_.process(xl + kAntiDenorm, lp_c_);
        xr = lp_r_.process(xr + kAntiDenorm, lp_c_);
      }

      if (mode_ == 1) {
        // Mid Boost
        xl = mode_bq_l_.process(xl, mid_push_c_);
        xr = mode_bq_r_.process(xr, mid_push_c_);
      } else if (mode_ == 2) {
        // Bright
        xl = mode_bq_l_.process(xl, bright_c_);
        xr = mode_bq_r_.process(xr, bright_c_);
      }

      double mid = 0.5 * (xl + xr);
      double side = 0.5 * (xl - xr);
      if (mode_ == 3) {
        // Mono-compatible Stereo Wide: complementary all-pass applied purely to L/R decorrelation
        // on the Side energy (or stereo spread when stereo, while L_out + R_out == 2 * mid).
        const double src = (std::abs(side) > 1.0e-7) ? side : mid;
        const double y1 = ap_a1_ * src + ap_s1_;
        ap_s1_ = src - ap_a1_ * y1;
        const double y2 = ap_a2_ * y1 + ap_s2_;
        ap_s2_ = y1 - ap_a2_ * y2;
        side = (std::abs(side) > 1.0e-7) ? (0.65 * side + 0.35 * y2) : (0.35 * y2);
      }

      const double eff_w = mono_ ? 0.0 : width;
      const double wet_l = (mid + side * eff_w) * gain * phase;
      const double wet_r = (mid - side * eff_w) * gain * phase;

      out_l[i] = static_cast<float>(raw_l + en * (wet_l - raw_l));
      out_r[i] = static_cast<float>(raw_r + en * (wet_r - raw_r));
    }
  }

 private:
  void update_cut_filters(double hp_hz, double lp_hz) noexcept {
    hp_active_ = (hp_hz > 20.5);
    lp_active_ = (lp_hz < 19950.0);
    if (hp_active_) {
      hp_c_ = BiquadCoeffs::make_hp2(sample_rate_, hp_hz, 0.7071);
    }
    if (lp_active_) {
      lp_c_ = BiquadCoeffs::make_lp2(sample_rate_, lp_hz, 0.7071);
    }
  }

  double sample_rate_ = 48000.0;
  bool enabled_ = false;
  int mode_ = 0;  // 0=Clean, 1=Mid Boost, 2=Bright, 3=Stereo Wide
  double gain_db_ = 0.0;
  double width_pct_ = 100.0;
  double low_cut_hz_ = 20.0;
  double hi_cut_hz_ = 20000.0;
  bool phase_invert_ = false;
  bool mono_ = false;

  OnePoleSmoother enable_smoother_;
  OnePoleSmoother gain_smoother_;
  OnePoleSmoother width_smoother_;
  OnePoleSmoother phase_smoother_;
  OnePoleSmoother hp_hz_smoother_;
  OnePoleSmoother lp_hz_smoother_;

  bool hp_active_ = false;
  bool lp_active_ = false;
  BiquadCoeffs hp_c_{};
  BiquadCoeffs lp_c_{};
  BiquadState hp_l_{};
  BiquadState hp_r_{};
  BiquadState lp_l_{};
  BiquadState lp_r_{};

  BiquadCoeffs mid_push_c_{};
  BiquadCoeffs bright_c_{};
  BiquadState mode_bq_l_{};
  BiquadState mode_bq_r_{};

  double ap_a1_ = 0.0;
  double ap_a2_ = 0.0;
  double ap_s1_ = 0.0;
  double ap_s2_ = 0.0;
  bool cleared_on_bypass_ = false;
};

}  // namespace rt_amp::dsp
