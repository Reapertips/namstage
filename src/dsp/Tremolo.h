#pragma once

#include "dsp/Biquad.h"

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace rt_amp::dsp {

// Zero-allocation stereo tremolo & panner with 4 modes:
// 0 = Optical (asymmetric incandescent bulb lag + warm soft-clip trough)
// 1 = Harmonic/Bias (1st-order 6 dB/oct Brownface complementary crossover with organic phase throb)
// 2 = Chopper (crisp rhythmic gate/slicer with duty-cycle-accurate RMS comp & 1.5 ms anti-click)
// 3 = Auto-Pan (opposite-phase stereo L/R modulation)
// Includes bounded depth-proportional RMS loudness compensation so Level = 0.0 dB stays unity loudness.
class Tremolo {
 public:
  void prepare(double sample_rate) noexcept {
    sample_rate_ = std::max(8000.0, sample_rate);
    enable_smoother_.set_tau(0.008, sample_rate_);
    rate_smoother_.set_tau(0.015, sample_rate_);
    depth_smoother_.set_tau(0.008, sample_rate_);
    shape_smoother_.set_tau(0.010, sample_rate_);
    level_smoother_.set_tau(0.008, sample_rate_);

    chop_smooth_c_ = 1.0 - std::exp(-1.0 / std::max(1.0, 0.0015 * sample_rate_));
    // Asymmetric vactrol/optocoupler lag for Optical mode (~2.0 ms rise, ~5.5 ms fall)
    opt_atk_c_ = 1.0 - std::exp(-1.0 / std::max(1.0, 0.0020 * sample_rate_));
    opt_rel_c_ = 1.0 - std::exp(-1.0 / std::max(1.0, 0.0055 * sample_rate_));

    // Authentic 1st-order (6 dB/oct) complementary Brownface crossover @ 720 Hz
    xover_g_ = std::tan(kPi * std::min(720.0, sample_rate_ * 0.42) / sample_rate_);
    snap_targets();
    reset();
  }

  void set_enabled(bool enabled) noexcept { enabled_ = enabled; }
  void set_mode(int mode) noexcept { mode_ = std::clamp(mode, 0, 3); }
  void set_rate_hz(double hz) noexcept { rate_hz_ = std::clamp(hz, 0.5, 14.0); }
  void set_depth_pct(double pct) noexcept { depth_pct_ = std::clamp(pct, 0.0, 100.0); }
  void set_shape_pct(double pct) noexcept { shape_pct_ = std::clamp(pct, 0.0, 100.0); }
  void set_level_db(double db) noexcept { level_db_ = std::clamp(db, -6.0, 6.0); }
  void set_sync(bool sync) noexcept { sync_ = sync; }
  void set_sync_div(int div) noexcept { sync_div_ = std::clamp(div, 1, 12); }
  void set_host_bpm(double bpm) noexcept {
    if (std::isfinite(bpm) && bpm > 10.0) {
      host_bpm_ = std::clamp(bpm, 20.0, 400.0);
    }
  }

  void snap_targets() noexcept {
    enable_smoother_.snap(enabled_ ? 1.0 : 0.0);
    rate_smoother_.snap(effective_rate_hz());
    depth_smoother_.snap(depth_pct_ * 0.01);
    shape_smoother_.snap(shape_pct_ * 0.01);
    level_smoother_.snap(db_to_linear(level_db_));
  }

  void reset() noexcept {
    lfo_ph_ = 0.0;
    chop_gain_ = 1.0;
    opt_bulb_ = 1.0;
    xover_s_l_ = 0.0;
    xover_s_r_ = 0.0;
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
        xover_s_l_ = 0.0;
        xover_s_r_ = 0.0;
        chop_gain_ = 1.0;
        opt_bulb_ = 1.0;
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

    const double target_rate = effective_rate_hz();
    const double target_depth = depth_pct_ * 0.01;
    const double target_shape = shape_pct_ * 0.01;
    const double target_lvl = db_to_linear(level_db_);
    const double x_g = xover_g_ / (1.0 + xover_g_);

    for (uint32_t i = 0; i < nframes; ++i) {
      const double en = enable_smoother_.next(target_en);
      const double rate = rate_smoother_.next(target_rate);
      const double depth = depth_smoother_.next(target_depth);
      const double shape = shape_smoother_.next(target_shape);
      const double lvl = level_smoother_.next(target_lvl);

      lfo_ph_ += rate / sample_rate_;
      if (lfo_ph_ >= 1.0) {
        lfo_ph_ -= 1.0;
      }

      const double raw_l = static_cast<double>(sanitize_sample(in_l[i]));
      const double raw_r = static_cast<double>(sanitize_sample(in_r[i]));

      const double u_main = eval_lfo(lfo_ph_, shape);
      const double u_opp = eval_lfo(lfo_ph_ + 0.5, shape);

      // Bounded depth-proportional RMS loudness compensation (capped at +3.2 dB so
      // Pre-Amp placement doesn't slam the amp with excessive transient spikes)
      const double depth_rms = std::sqrt(std::max(0.25, 1.0 - depth + 0.375 * depth * depth));
      const double unity_comp = lvl * std::min(1.45, 1.0 / depth_rms);

      double wet_l = raw_l;
      double wet_r = raw_r;

      if (mode_ == 0) {
        // Optical: asymmetric vactrol filament lag + soft LDR bulb curve
        opt_bulb_ += ((u_main > opt_bulb_) ? opt_atk_c_ : opt_rel_c_) * (u_main - opt_bulb_);
        const double bulb = std::pow(std::clamp(opt_bulb_, 0.0, 1.0), 0.72);
        const double g = 1.0 - depth * (1.0 - bulb);
        wet_l = raw_l * g * unity_comp;
        wet_r = raw_r * g * unity_comp;
      } else if (mode_ == 1) {
        // Harmonic / Bias: 1st-order (6 dB/oct) complementary Brownface crossover
        // Smooth overlapping crossover produces organic chewy phasey throb
        const double vl = (raw_l + kAntiDenorm - xover_s_l_) * x_g;
        const double lo_l = vl + xover_s_l_;
        xover_s_l_ = lo_l + vl;
        const double hi_l = (raw_l + kAntiDenorm) - lo_l;

        const double vr = (raw_r + kAntiDenorm - xover_s_r_) * x_g;
        const double lo_r = vr + xover_s_r_;
        xover_s_r_ = lo_r + vr;
        const double hi_r = (raw_r + kAntiDenorm) - lo_r;

        const double u_hi = eval_lfo(lfo_ph_ + 0.45, shape);
        const double g_lo = 1.0 - depth * (1.0 - u_main);
        const double g_hi = 1.0 - depth * (1.0 - u_hi);
        const double harm_comp =
            lvl * std::min(1.40, 1.0 / std::sqrt(std::max(0.35, 1.0 - depth + 0.5 * depth * depth)));
        wet_l = (lo_l * g_lo + hi_l * g_hi) * harm_comp;
        wet_r = (lo_r * g_lo + hi_r * g_hi) * harm_comp;
      } else if (mode_ == 2) {
        // Chopper: hard duty-cycle gate slicer with duty-accurate RMS compensation
        const double duty = 0.35 + 0.30 * shape;
        const double hard = (lfo_ph_ < duty) ? 1.0 : 0.0;
        const double g_tgt = 1.0 - depth * (1.0 - hard);
        chop_gain_ += chop_smooth_c_ * (g_tgt - chop_gain_);
        const double off_g = 1.0 - depth;
        const double chop_rms = std::sqrt(std::max(0.25, duty + (1.0 - duty) * off_g * off_g));
        const double chop_comp = lvl * std::min(1.45, 1.0 / chop_rms);
        wet_l = raw_l * chop_gain_ * chop_comp;
        wet_r = raw_r * chop_gain_ * chop_comp;
      } else {
        // Auto-Pan: opposite-phase stereo L/R modulation
        const double gl = 1.0 - depth * (1.0 - u_main);
        const double gr = 1.0 - depth * (1.0 - u_opp);
        wet_l = raw_l * gl * unity_comp;
        wet_r = raw_r * gr * unity_comp;
      }

      out_l[i] = static_cast<float>(raw_l + en * (wet_l - raw_l));
      out_r[i] = static_cast<float>(raw_r + en * (wet_r - raw_r));
    }
  }

 private:
  static double eval_lfo(double phase, double shape) noexcept {
    const double p = phase - std::floor(phase);
    const double s = 0.5 + 0.5 * std::sin(kTwoPi * p);
    const double tri = 1.0 - 2.0 * std::abs(p - 0.5);
    const double sq = 0.5 + 0.5 * std::tanh(14.0 * std::sin(kTwoPi * p));
    if (shape < 0.5) {
      const double u = shape * 2.0;
      return s + u * (tri - s);
    }
    const double u = (shape - 0.5) * 2.0;
    return tri + u * (sq - tri);
  }

  double effective_rate_hz() const noexcept {
    return sync_ ? sync_div_to_hz(sync_div_, host_bpm_, rate_hz_) : rate_hz_;
  }

  double sample_rate_ = 48000.0;
  bool enabled_ = false;
  int mode_ = 0;  // 0=Optical, 1=Harmonic/Bias, 2=Chopper, 3=Auto-Pan
  double rate_hz_ = 3.6;
  double depth_pct_ = 65.0;
  double shape_pct_ = 35.0;
  double level_db_ = 0.0;
  bool sync_ = false;
  int sync_div_ = 8;  // 1/8
  double host_bpm_ = 120.0;

  OnePoleSmoother enable_smoother_;
  OnePoleSmoother rate_smoother_;
  OnePoleSmoother depth_smoother_;
  OnePoleSmoother shape_smoother_;
  OnePoleSmoother level_smoother_;

  double lfo_ph_ = 0.0;
  double chop_gain_ = 1.0;
  double chop_smooth_c_ = 0.02;
  double opt_bulb_ = 1.0;
  double opt_atk_c_ = 0.01;
  double opt_rel_c_ = 0.003;
  double xover_g_ = 0.05;
  double xover_s_l_ = 0.0;
  double xover_s_r_ = 0.0;
  bool cleared_on_bypass_ = false;
};

}  // namespace rt_amp::dsp
