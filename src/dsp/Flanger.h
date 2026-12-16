#pragma once

#include "dsp/Biquad.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

namespace rt_amp::dsp {

// Zero-allocation stereo flanger:
// 0 = Classic Jet (log-shaped triangle LFO 0.22..9.5 ms sweep, warm BBD feedback)
// 1 = Electric Mistress (tight airy 0.55..4.2 ms matrix shimmer, crystalline highs)
// 2 = Tape Zero (symmetric through-zero flanging around 3.5 ms reference delay, PDC reported)
// 3 = Liquid Mist (negative-feedback quadrature stereo swirl)
// Supports Invert toggle (flips comb & feedback polarity) + optional host BPM sync.
class Flanger {
 public:
  void prepare(double sample_rate) {
    sample_rate_ = std::max(8000.0, sample_rate);
    const size_t min_smp = static_cast<size_t>(std::ceil(0.035 * sample_rate_)) + 32u;
    size_t cap = 1024u;
    while (cap < min_smp) {
      cap <<= 1u;
    }
    buf_l_.assign(cap, 0.0);
    buf_r_.assign(cap, 0.0);
    ref_l_.assign(cap, 0.0);
    ref_r_.assign(cap, 0.0);
    mask_ = cap - 1u;
    max_delay_smp_ = static_cast<double>(cap - 8u);

    enable_smoother_.set_tau(0.008, sample_rate_);
    rate_smoother_.set_tau(0.015, sample_rate_);
    depth_smoother_.set_tau(0.010, sample_rate_);
    regen_smoother_.set_tau(0.010, sample_rate_);
    manual_smoother_.set_tau(0.012, sample_rate_);
    mix_smoother_.set_tau(0.008, sample_rate_);

    mist_hp_c_ = BiquadCoeffs::make_hp2(sample_rate_, 120.0, 0.7071);
    last_fb_mode_ = -1;
    update_fb_filters(mode_);
    snap_targets();
    reset();
  }

  void set_enabled(bool enabled) noexcept { enabled_ = enabled; }
  void set_mode(int mode) noexcept { mode_ = std::clamp(mode, 0, 3); }
  void set_rate_hz(double hz) noexcept { rate_hz_ = std::clamp(hz, 0.05, 4.0); }
  void set_depth_pct(double pct) noexcept { depth_pct_ = std::clamp(pct, 0.0, 100.0); }
  void set_regen_pct(double pct) noexcept { regen_pct_ = std::clamp(pct, 0.0, 95.0); }
  // Supports both 0.15..5.0 ms range and legacy 0..100% values cleanly
  void set_manual_ms(double ms) noexcept { manual_ms_ = std::clamp(ms, 0.15, 5.0); }
  void set_manual_pct(double pct) noexcept {
    if (pct <= 5.0) {
      set_manual_ms(pct);
    } else {
      manual_ms_ = 0.15 * std::pow(5.0 / 0.15, std::clamp(pct, 0.0, 100.0) * 0.01);
    }
  }
  void set_mix_pct(double pct) noexcept { mix_pct_ = std::clamp(pct, 0.0, 100.0); }
  void set_sync(bool sync) noexcept { sync_ = sync; }
  void set_invert(bool inv) noexcept { invert_ = inv; }
  void set_sync_div(int div) noexcept { sync_div_ = std::clamp(div, 1, 10); }
  void set_host_bpm(double bpm) noexcept {
    if (std::isfinite(bpm) && bpm > 10.0) {
      host_bpm_ = std::clamp(bpm, 20.0, 400.0);
    }
  }

  // Tape Zero delays the dry reference by 3.5 ms for true through-zero cancellation
  uint32_t latency_samples() const noexcept {
    return (enabled_ && mode_ == 2)
               ? static_cast<uint32_t>(std::lround(0.0035 * sample_rate_))
               : 0u;
  }

  void snap_targets() noexcept {
    enable_smoother_.snap(enabled_ ? 1.0 : 0.0);
    rate_smoother_.snap(effective_rate_hz());
    depth_smoother_.snap(depth_pct_ * 0.01);
    regen_smoother_.snap(regen_pct_ * 0.01);
    manual_smoother_.snap(manual_ms_);
    mix_smoother_.snap(mix_pct_ * 0.01);
  }

  void reset() noexcept {
    std::fill(buf_l_.begin(), buf_l_.end(), 0.0);
    std::fill(buf_r_.begin(), buf_r_.end(), 0.0);
    std::fill(ref_l_.begin(), ref_l_.end(), 0.0);
    std::fill(ref_r_.begin(), ref_r_.end(), 0.0);
    w_pos_ = 0;
    lfo_ph_ = 0.0;
    mist_hp_l_.reset();
    mist_hp_r_.reset();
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

    const double target_rate = effective_rate_hz();
    const double target_depth = depth_pct_ * 0.01;
    const double target_regen = regen_pct_ * 0.01;
    const double target_mix = mix_pct_ * 0.01;
    const double tz_ref_smp = 0.0035 * sample_rate_;  // 3.5 ms symmetric Tape Zero reference delay

    // Only recalculate feedback filter coefficients when mode changes
    if (mode_ != last_fb_mode_) {
      update_fb_filters(mode_);
    }

    for (uint32_t i = 0; i < nframes; ++i) {
      const double en = enable_smoother_.next(target_en);
      const double rate = rate_smoother_.next(target_rate);
      const double depth = depth_smoother_.next(target_depth);
      const double regen = regen_smoother_.next(target_regen);
      const double manual = manual_smoother_.next(manual_ms_);
      const double mix = mix_smoother_.next(target_mix);

      lfo_ph_ += rate / sample_rate_;
      if (lfo_ph_ >= 1.0) lfo_ph_ -= 1.0;

      // Soft-corner triangle LFO (0..1) gives exponential time feel across zero
      auto tri_unipolar = [](double p) noexcept {
        const double q = p - std::floor(p);
        return 1.0 - 2.0 * std::abs(q - 0.5);
      };
      const double u_l = tri_unipolar(lfo_ph_);
      const double u_r = tri_unipolar(lfo_ph_ + 0.25);

      const double raw_l = static_cast<double>(sanitize_sample(in_l[i]));
      const double raw_r = static_cast<double>(sanitize_sample(in_r[i]));

      ref_l_[w_pos_] = raw_l + kAntiDenorm;
      ref_r_[w_pos_] = raw_r + kAntiDenorm;

      double d_l = 0.0;
      double d_r = 0.0;
      if (mode_ == 2) {
        // Tape Zero: symmetric through-zero flanging across 3.5 ms reference delay.
        // Cubic S-curve slows gently near the zero crossing for dramatic tape flange hang.
        const double center_ms = 2.6 + 0.35 * manual;  // 2.65..4.35 ms near 3.5 ms ref
        const double swing_ms = 2.8 * depth;
        const double tri_l = 2.0 * u_l - 1.0;
        const double tri_r = 2.0 * u_r - 1.0;
        const double s_l = 0.65 * tri_l + 0.35 * tri_l * tri_l * tri_l;
        const double s_r = 0.65 * tri_r + 0.35 * tri_r * tri_r * tri_r;
        d_l = std::clamp((center_ms + swing_ms * s_l) * 0.001 * sample_rate_, 1.0, max_delay_smp_);
        d_r = std::clamp((center_ms + swing_ms * (0.25 * s_r + 0.75 * s_l)) * 0.001 * sample_rate_,
                         1.0, max_delay_smp_);
      } else if (mode_ == 1) {
        // Electric Mistress: nimble airy 0.55..4.2 ms sweep with gentle stereo spread
        const double min_ms = std::clamp(0.4 + 0.35 * manual, 0.45, 2.15);
        const double max_ms = 4.2;
        const double ratio = std::max(1.08, max_ms / min_ms);
        const double d_ms_l = min_ms * std::pow(ratio, depth * u_l);
        const double d_ms_r = min_ms * std::pow(ratio, depth * (0.82 * u_l + 0.18 * u_r));
        d_l = std::clamp(d_ms_l * 0.001 * sample_rate_, 1.0, max_delay_smp_);
        d_r = std::clamp(d_ms_r * 0.001 * sample_rate_, 1.0, max_delay_smp_);
      } else {
        // Classic Jet (0) / Liquid Mist (3): rich exponential 0.22..9.5 ms BBD sweep
        const double base_ms = std::clamp(manual, 0.22, 5.0);
        const double max_ms = (mode_ == 3) ? 6.5 : 9.5;
        const double ratio = std::max(1.10, max_ms / base_ms);
        const double r_mod = (mode_ == 3) ? u_r : (0.86 * u_l + 0.14 * u_r);
        const double d_ms_l = base_ms * std::pow(ratio, depth * u_l);
        const double d_ms_r = base_ms * std::pow(ratio, depth * r_mod);
        d_l = std::clamp(d_ms_l * 0.001 * sample_rate_, 1.0, max_delay_smp_);
        d_r = std::clamp(d_ms_r * 0.001 * sample_rate_, 1.0, max_delay_smp_);
      }

      const double tap_l = read_frac(buf_l_, d_l);
      const double tap_r = read_frac(buf_r_, d_r);

      const double pol = invert_ ? -1.0 : 1.0;
      const double base_sign = (mode_ == 3) ? -0.78 : ((mode_ == 1) ? 0.72 : 0.88);
      const double fb_gain = regen * base_sign * pol;

      // Warm BBD feedback: HPF removes sub thump, LPF softens jet whistles, tanh saturates peaks
      const double fb_filt_l = fb_lp_l_.process(fb_hp_l_.process(tap_l), fb_lp_c_);
      const double fb_filt_r = fb_lp_r_.process(fb_hp_r_.process(tap_r), fb_lp_c_);
      const double fb_l = std::tanh(fb_filt_l * 0.82) * fb_gain;
      const double fb_r = std::tanh(fb_filt_r * 0.82) * fb_gain;

      buf_l_[w_pos_] = raw_l + fb_l + kAntiDenorm;
      buf_r_[w_pos_] = raw_r + fb_r + kAntiDenorm;

      double dry_sig_l = raw_l;
      double dry_sig_r = raw_r;
      double wet_l = tap_l * pol;
      double wet_r = tap_r * pol;

      if (mode_ == 2) {
        dry_sig_l = read_frac(ref_l_, tz_ref_smp);
        dry_sig_r = read_frac(ref_r_, tz_ref_smp);
        wet_l = -tap_l * pol;
        wet_r = -tap_r * pol;
      } else if (mode_ == 3 || mode_ == 1) {
        wet_l = mist_hp_l_.process(tap_l, mist_hp_c_) * pol;
        wet_r = mist_hp_r_.process(tap_r, mist_hp_c_) * pol;
      }

      w_pos_ = (w_pos_ + 1u) & mask_;

      const double wet_scale = 0.5 * mix;
      const double dry_scale = 1.0 - wet_scale;
      const double fl_l = dry_sig_l * dry_scale + wet_l * wet_scale;
      const double fl_r = dry_sig_r * dry_scale + wet_r * wet_scale;

      const double base_l = (mode_ == 2) ? (raw_l + en * (dry_sig_l - raw_l)) : raw_l;
      const double base_r = (mode_ == 2) ? (raw_r + en * (dry_sig_r - raw_r)) : raw_r;

      out_l[i] = static_cast<float>(base_l + en * (fl_l - base_l));
      out_r[i] = static_cast<float>(base_r + en * (fl_r - base_r));
    }
  }

 private:
  void update_fb_filters(int mode) noexcept {
    last_fb_mode_ = mode;
    if (mode == 1) {
      fb_hp_l_.set_cutoff(sample_rate_, 220.0);
      fb_hp_r_.set_cutoff(sample_rate_, 220.0);
      fb_lp_c_ = BiquadCoeffs::make_lp2(sample_rate_, 6800.0, 0.7071);
    } else {
      fb_hp_l_.set_cutoff(sample_rate_, 130.0);
      fb_hp_r_.set_cutoff(sample_rate_, 130.0);
      fb_lp_c_ = BiquadCoeffs::make_lp2(sample_rate_, 5500.0, 0.7071);
    }
  }

  double effective_rate_hz() const noexcept {
    return sync_ ? sync_div_to_hz(sync_div_, host_bpm_, rate_hz_) : rate_hz_;
  }

  double read_frac(const std::vector<double>& buf, double delay_smp) const noexcept {
    const double clamped = std::clamp(delay_smp, 1.0, max_delay_smp_);
    const double rp = static_cast<double>(w_pos_) - clamped;
    const double fl = std::floor(rp);
    const double t = rp - fl;
    const int64_t base = static_cast<int64_t>(fl);
    return hermite4(buf[static_cast<size_t>(base - 1) & mask_],
                    buf[static_cast<size_t>(base) & mask_],
                    buf[static_cast<size_t>(base + 1) & mask_],
                    buf[static_cast<size_t>(base + 2) & mask_], t);
  }

  double sample_rate_ = 48000.0;
  bool enabled_ = false;
  int mode_ = 0;  // 0=Classic Jet, 1=Electric Mistress, 2=Tape Zero, 3=Liquid Mist
  int last_fb_mode_ = -1;
  double rate_hz_ = 0.35;
  double depth_pct_ = 62.0;
  double regen_pct_ = 45.0;
  double manual_ms_ = 1.4;
  double mix_pct_ = 85.0;
  bool sync_ = false;
  bool invert_ = false;
  int sync_div_ = 5;
  double host_bpm_ = 120.0;

  OnePoleSmoother enable_smoother_;
  OnePoleSmoother rate_smoother_;
  OnePoleSmoother depth_smoother_;
  OnePoleSmoother regen_smoother_;
  OnePoleSmoother manual_smoother_;
  OnePoleSmoother mix_smoother_;

  std::vector<double> buf_l_;
  std::vector<double> buf_r_;
  std::vector<double> ref_l_;
  std::vector<double> ref_r_;
  size_t mask_ = 0;
  size_t w_pos_ = 0;
  double max_delay_smp_ = 1024.0;
  double lfo_ph_ = 0.0;

  BiquadCoeffs mist_hp_c_{};
  BiquadState mist_hp_l_{};
  BiquadState mist_hp_r_{};
  TptHpf1 fb_hp_l_{};
  TptHpf1 fb_hp_r_{};
  BiquadCoeffs fb_lp_c_{};
  BiquadState fb_lp_l_{};
  BiquadState fb_lp_r_{};
  bool cleared_on_bypass_ = false;
};

}  // namespace rt_amp::dsp
