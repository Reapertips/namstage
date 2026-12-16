#pragma once

#include "dsp/Biquad.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

namespace rt_amp::dsp {

// Zero-allocation stereo phaser & Uni-Vibe:
// Seg topologies: 0=4-Stg, 1=6-Stg, 2=12-Stg, 3=Vibe (asymmetric optical-cell pole ratios)
// Header presets (`voicing`): 0=Script 90, 1=Small Stone, 2=Studio 6-Stg, 3=Bi-Phase 12, 4=Shin-Ei Vibe
// Features per-sample smoothed allpass coefficients, analog stage pole staggering,
// JFET/OTA feedback warmth (90 Hz HPF + LPF + tanh), distinct per-voicing character,
// and sample-rate-accurate Uni-Vibe incandescent bulb LFO (25 ms rise / 65 ms fall).
class Phaser {
 public:
  static constexpr size_t kMaxStages = 12;

  void prepare(double sample_rate) noexcept {
    sample_rate_ = std::max(8000.0, sample_rate);
    enable_smoother_.set_tau(0.008, sample_rate_);
    rate_smoother_.set_tau(0.015, sample_rate_);
    depth_smoother_.set_tau(0.010, sample_rate_);
    fb_smoother_.set_tau(0.010, sample_rate_);
    center_smoother_.set_tau(0.012, sample_rate_);
    mix_smoother_.set_tau(0.008, sample_rate_);

    fb_hp_l_.set_cutoff(sample_rate_, 90.0);
    fb_hp_r_.set_cutoff(sample_rate_, 90.0);
    fb_lp_c_ = BiquadCoeffs::make_lp2(sample_rate_, 5500.0, 0.7071);
    fb_lp_bright_c_ = BiquadCoeffs::make_lp2(sample_rate_, 7200.0, 0.7071);
    coeff_smooth_c_ = 1.0 - std::exp(-1.0 / std::max(1.0, 0.0012 * sample_rate_));

    // Bulb LFO updates every 4 samples (control rate = sample_rate_ * 0.25)
    const double ctrl_sr = sample_rate_ * 0.25;
    bulb_atk_c_ = 1.0 - std::exp(-1.0 / std::max(1.0, 0.025 * ctrl_sr));
    bulb_rel_c_ = 1.0 - std::exp(-1.0 / std::max(1.0, 0.065 * ctrl_sr));

    snap_targets();
    reset();
  }

  void set_enabled(bool enabled) noexcept { enabled_ = enabled; }
  void set_stages_mode(int mode) noexcept { stages_mode_ = std::clamp(mode, 0, 3); }
  void set_voicing(int voicing) noexcept { voicing_ = std::clamp(voicing, 0, 4); }
  void set_rate_hz(double hz) noexcept { rate_hz_ = std::clamp(hz, 0.05, 6.0); }
  void set_depth_pct(double pct) noexcept { depth_pct_ = std::clamp(pct, 0.0, 100.0); }
  void set_feedback_pct(double pct) noexcept { feedback_pct_ = std::clamp(pct, 0.0, 90.0); }
  void set_center_hz(double hz) noexcept { center_hz_ = std::clamp(hz, 150.0, 3000.0); }
  void set_mix_pct(double pct) noexcept { mix_pct_ = std::clamp(pct, 0.0, 100.0); }
  void set_sync(bool sync) noexcept { sync_ = sync; }
  void set_sync_div(int div) noexcept { sync_div_ = std::clamp(div, 1, 10); }
  void set_host_bpm(double bpm) noexcept {
    if (std::isfinite(bpm) && bpm > 10.0) {
      host_bpm_ = std::clamp(bpm, 20.0, 400.0);
    }
  }

  double bulb_state_l() const noexcept { return bulb_l_; }

  void snap_targets() noexcept {
    enable_smoother_.snap(enabled_ ? 1.0 : 0.0);
    rate_smoother_.snap(effective_rate_hz());
    depth_smoother_.snap(depth_pct_ * 0.01);
    fb_smoother_.snap(feedback_pct_ * 0.01);
    center_smoother_.snap(center_hz_);
    mix_smoother_.snap(mix_pct_ * 0.01);
  }

  void reset() noexcept {
    s_l_.fill(0.0);
    s_r_.fill(0.0);
    a_cur_l_.fill(0.0);
    a_cur_r_.fill(0.0);
    a_tgt_l_.fill(0.0);
    a_tgt_r_.fill(0.0);
    fb_l_ = 0.0;
    fb_r_ = 0.0;
    lfo_ph_ = 0.0;
    bulb_l_ = 0.0;
    bulb_r_ = 0.0;
    fb_hp_l_.reset();
    fb_hp_r_.reset();
    fb_lp_l_.reset();
    fb_lp_r_.reset();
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
        s_l_.fill(0.0);
        s_r_.fill(0.0);
        fb_l_ = 0.0;
        fb_r_ = 0.0;
        fb_hp_l_.reset();
        fb_hp_r_.reset();
        fb_lp_l_.reset();
        fb_lp_r_.reset();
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
    const double target_fb = feedback_pct_ * 0.01;
    const double target_mix = mix_pct_ * 0.01;
    const bool is_vibe = (stages_mode_ == 3) || (voicing_ == 4);
    const size_t n_stages =
        (stages_mode_ == 0 || is_vibe) ? 4u : ((stages_mode_ == 1) ? 6u : 12u);

    static constexpr double kVibeRatios[4] = {0.42, 0.90, 2.15, 4.75};
    // Subtle per-stage mismatch emulates real matched OTA / JFET component tolerances
    static constexpr double kStagger[12] = {
        0.84, 0.93, 1.04, 1.16, 0.89, 1.11, 0.97, 1.08, 0.86, 1.19, 0.95, 1.06};
    // Wider asymmetric stagger for Bi-Phase 12 hollow sweep
    static constexpr double kBiPhaseStagger[12] = {
        0.76, 0.88, 1.02, 1.21, 0.81, 1.15, 0.93, 1.12, 0.78, 1.26, 0.91, 1.09};

    // Voicing-specific sweep span, feedback polarity/gain, and feedback brightness
    double sweep_oct = 1.70;
    double fb_scale = 0.88;
    double fb_sign = 1.0;
    const BiquadCoeffs& fb_lp_coeff = (voicing_ == 2) ? fb_lp_bright_c_ : fb_lp_c_;
    if (is_vibe) {
      sweep_oct = 1.65;
      fb_scale = 0.84;
    } else if (voicing_ == 0) {
      // Script 90: warm vintage JFET 4-stage sweep
      sweep_oct = 1.60;
      fb_scale = 0.78;
    } else if (voicing_ == 1) {
      // Small Stone: deep resonant OTA sweep
      sweep_oct = 1.85;
      fb_scale = 0.91;
    } else if (voicing_ == 2) {
      // Studio 6-Stg: wide, clear, liquid studio phaser
      sweep_oct = 1.82;
      fb_scale = 0.86;
    } else if (voicing_ == 3) {
      // Bi-Phase 12: hollow Mu-Tron negative-feedback character
      sweep_oct = 1.75;
      fb_scale = 0.85;
      fb_sign = -1.0;
    }

    for (uint32_t i = 0; i < nframes; ++i) {
      const double en = enable_smoother_.next(target_en);
      const double rate = rate_smoother_.next(target_rate);
      const double depth = depth_smoother_.next(target_depth);
      const double fb = fb_smoother_.next(target_fb);
      const double center = center_smoother_.next(center_hz_);
      const double mix = mix_smoother_.next(target_mix);

      lfo_ph_ += kTwoPi * rate / sample_rate_;
      if (lfo_ph_ >= kTwoPi) {
        lfo_ph_ -= kTwoPi;
      }

      if ((i & 3u) == 0u) {
        double lfo_l = std::sin(lfo_ph_);
        double lfo_r = std::cos(lfo_ph_);
        if (is_vibe) {
          // Authentic incandescent photocell response: true 25 ms rise / 65 ms fall
          const double raw_bl = std::pow(0.5 + 0.5 * std::sin(lfo_ph_), 1.75);
          const double raw_br = std::pow(0.5 + 0.5 * std::sin(lfo_ph_ + 0.35), 1.75);
          bulb_l_ += ((raw_bl > bulb_l_) ? bulb_atk_c_ : bulb_rel_c_) * (raw_bl - bulb_l_);
          bulb_r_ += ((raw_br > bulb_r_) ? bulb_atk_c_ : bulb_rel_c_) * (raw_br - bulb_r_);
          lfo_l = 2.0 * bulb_l_ - 1.0;
          lfo_r = 2.0 * bulb_r_ - 1.0;
        } else if (voicing_ == 1) {
          // Small Stone skewed triangle/OTA feel
          lfo_l = 0.85 * lfo_l + 0.15 * std::sin(2.0 * lfo_ph_);
          lfo_r = 0.85 * lfo_r + 0.15 * std::cos(2.0 * lfo_ph_);
        } else if (voicing_ == 3) {
          // Bi-Phase 12: counter-phase stereo sweep (120 deg offset)
          lfo_r = std::sin(lfo_ph_ + 2.0943951023931953);
        }

        const double fc_l = std::clamp(center * std::pow(2.0, sweep_oct * depth * lfo_l),
                                       95.0, std::min(4400.0, sample_rate_ * 0.42));
        const double fc_r = std::clamp(center * std::pow(2.0, sweep_oct * depth * lfo_r),
                                       95.0, std::min(4400.0, sample_rate_ * 0.42));

        for (size_t k = 0; k < n_stages; ++k) {
          const double ratio = is_vibe
                                   ? kVibeRatios[k]
                                   : ((voicing_ == 3) ? kBiPhaseStagger[k] : kStagger[k]);
          const double fl = std::clamp(fc_l * ratio, 50.0, sample_rate_ * 0.42);
          const double fr = std::clamp(fc_r * ratio, 50.0, sample_rate_ * 0.42);
          const double tl = std::tan(kPi * fl / sample_rate_);
          const double tr = std::tan(kPi * fr / sample_rate_);
          a_tgt_l_[k] = (1.0 - tl) / (1.0 + tl);
          a_tgt_r_[k] = (1.0 - tr) / (1.0 + tr);
        }
      }

      const double raw_l = static_cast<double>(sanitize_sample(in_l[i]));
      const double raw_r = static_cast<double>(sanitize_sample(in_r[i]));

      // JFET/OTA feedback path: 90 Hz HPF + LPF + warm saturation prevents harsh whistle
      const double fbf_l = fb_lp_l_.process(fb_hp_l_.process(fb_l_), fb_lp_coeff);
      const double fbf_r = fb_lp_r_.process(fb_hp_r_.process(fb_r_), fb_lp_coeff);
      const double fb_drive = (voicing_ == 0) ? 0.95 : 0.85;
      const double fb_amt = fb * fb_scale * fb_sign;
      double xl = raw_l + std::tanh(fbf_l * fb_drive) * fb_amt + kAntiDenorm;
      double xr = raw_r + std::tanh(fbf_r * fb_drive) * fb_amt + kAntiDenorm;

      for (size_t k = 0; k < n_stages; ++k) {
        a_cur_l_[k] += coeff_smooth_c_ * (a_tgt_l_[k] - a_cur_l_[k]);
        a_cur_r_[k] += coeff_smooth_c_ * (a_tgt_r_[k] - a_cur_r_[k]);
        const double al = a_cur_l_[k];
        const double ar = a_cur_r_[k];

        const double yl = -al * xl + s_l_[k];
        s_l_[k] = xl + al * yl;
        xl = yl;

        const double yr = -ar * xr + s_r_[k];
        s_r_[k] = xr + ar * yr;
        xr = yr;
      }
      fb_l_ = sanitize_double(xl);
      fb_r_ = sanitize_double(xr);

      // Standard phasers: 50/50 allpass mix at Mix=100% for maximum notch depth (>15 dB).
      // Uni-Vibe: 0..80% Mix sweeps up to classic 50/50 Chorus throb; 80..100% Mix transitions
      // smoothly into 100% wet Uni-Vibe Vibrato!
      double wet_frac = 0.5 * mix;
      if (is_vibe) {
        wet_frac = (mix <= 0.80) ? (0.5 * (mix / 0.80))
                                 : (0.5 + 0.5 * ((mix - 0.80) / 0.20));
      }
      const double wet_blend = en * wet_frac;
      out_l[i] = static_cast<float>(raw_l + wet_blend * (xl - raw_l));
      out_r[i] = static_cast<float>(raw_r + wet_blend * (xr - raw_r));
    }
  }

 private:
  double effective_rate_hz() const noexcept {
    return sync_ ? sync_div_to_hz(sync_div_, host_bpm_, rate_hz_) : rate_hz_;
  }

  double sample_rate_ = 48000.0;
  bool enabled_ = false;
  int stages_mode_ = 0;  // 0=4-Stg, 1=6-Stg, 2=12-Stg, 3=Vibe
  int voicing_ = 0;      // 0=Script 90, 1=Small Stone, 2=Studio 6-Stg, 3=Bi-Phase 12, 4=Shin-Ei Vibe
  double rate_hz_ = 0.45;
  double depth_pct_ = 65.0;
  double feedback_pct_ = 40.0;
  double center_hz_ = 720.0;
  double mix_pct_ = 85.0;
  bool sync_ = false;
  int sync_div_ = 5;
  double host_bpm_ = 120.0;

  OnePoleSmoother enable_smoother_;
  OnePoleSmoother rate_smoother_;
  OnePoleSmoother depth_smoother_;
  OnePoleSmoother fb_smoother_;
  OnePoleSmoother center_smoother_;
  OnePoleSmoother mix_smoother_;

  std::array<double, kMaxStages> s_l_{};
  std::array<double, kMaxStages> s_r_{};
  std::array<double, kMaxStages> a_cur_l_{};
  std::array<double, kMaxStages> a_cur_r_{};
  std::array<double, kMaxStages> a_tgt_l_{};
  std::array<double, kMaxStages> a_tgt_r_{};
  double fb_l_ = 0.0;
  double fb_r_ = 0.0;
  double lfo_ph_ = 0.0;
  double bulb_l_ = 0.0;
  double bulb_r_ = 0.0;
  double bulb_atk_c_ = 0.02;
  double bulb_rel_c_ = 0.008;
  double coeff_smooth_c_ = 0.02;

  TptHpf1 fb_hp_l_{};
  TptHpf1 fb_hp_r_{};
  BiquadCoeffs fb_lp_c_{};
  BiquadCoeffs fb_lp_bright_c_{};
  BiquadState fb_lp_l_{};
  BiquadState fb_lp_r_{};
  bool cleared_on_bypass_ = false;
};

}  // namespace rt_amp::dsp
