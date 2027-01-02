#pragma once

#include "dsp/Biquad.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <vector>

namespace rt_amp::dsp {

// Zero-allocation stereo chorus & vibrato with 120 Hz wet HPF (tight low end),
// zipper-free ZDF SVF Tone filter, optional host BPM sync, and Mix-respecting Vibrato:
// 0 = Analog BBD (MN3007 pre/de-emphasis + compander saturation + soft CE-2 LFO)
// 1 = Dimension D (4-voice cross-coupled triangle LFOs, mono-safe wide spatial image)
// 2 = Tri-Chorus (L / C / R 3-phase Dytronics shimmer with organic secondary drift LFO)
// 3 = Vibrato (100% wet pitch modulation with rate-compensated depth respecting Mix)
class Chorus {
 public:
  void prepare(double sample_rate) {
    sample_rate_ = std::max(8000.0, sample_rate);
    const size_t min_smp = static_cast<size_t>(std::ceil(0.075 * sample_rate_)) + 32u;
    size_t cap = 1024u;
    while (cap < min_smp) {
      cap <<= 1u;
    }
    buf_l_.assign(cap, 0.0);
    buf_r_.assign(cap, 0.0);
    mask_ = cap - 1u;
    max_delay_smp_ = static_cast<double>(cap - 8u);

    enable_smoother_.set_tau(0.008, sample_rate_);
    rate_smoother_.set_tau(0.015, sample_rate_);
    depth_smoother_.set_tau(0.010, sample_rate_);
    mix_smoother_.set_tau(0.008, sample_rate_);
    tone_smoother_.set_tau(0.012, sample_rate_);
    width_smoother_.set_tau(0.010, sample_rate_);
    tone_g_smooth_c_ = 1.0 - std::exp(-1.0 / std::max(1.0, 0.0015 * sample_rate_));

    wet_hp_c_ = BiquadCoeffs::make_hp2(sample_rate_, 120.0, 0.7071);
    // Authentic MN3007 BBD pre-emphasis (+3 dB @ 1.8 kHz) & complementary de-emphasis (-3 dB)
    bbd_pre_c_ = BiquadCoeffs::make_highshelf(sample_rate_, 1800.0, 0.7071, 3.0);
    bbd_de_c_ = BiquadCoeffs::make_highshelf(sample_rate_, 1800.0, 0.7071, -3.0);

    snap_targets();
    reset();
  }

  void set_enabled(bool enabled) noexcept { enabled_ = enabled; }
  void set_mode(int mode) noexcept { mode_ = std::clamp(mode, 0, 3); }
  void set_rate_hz(double hz) noexcept { rate_hz_ = std::clamp(hz, 0.1, 5.0); }
  void set_depth_pct(double pct) noexcept { depth_pct_ = std::clamp(pct, 0.0, 100.0); }
  void set_mix_pct(double pct) noexcept { mix_pct_ = std::clamp(pct, 0.0, 100.0); }
  void set_tone_pct(double pct) noexcept { tone_pct_ = std::clamp(pct, 0.0, 100.0); }
  void set_width_pct(double pct) noexcept { width_pct_ = std::clamp(pct, 0.0, 100.0); }
  void set_sync(bool sync) noexcept { sync_ = sync; }
  void set_sync_div(int div) noexcept { sync_div_ = std::clamp(div, 1, 10); }
  void set_host_bpm(double bpm) noexcept {
    if (std::isfinite(bpm) && bpm > 10.0) {
      host_bpm_ = std::clamp(bpm, 20.0, 400.0);
    }
  }

  void snap_targets() noexcept {
    enable_smoother_.snap(enabled_ ? 1.0 : 0.0);
    rate_smoother_.snap(effective_rate_hz());
    depth_smoother_.snap(depth_pct_ * 0.01);
    mix_smoother_.snap(mix_pct_ * 0.01);
    tone_smoother_.snap(tone_pct_ * 0.01);
    width_smoother_.snap(width_pct_ * 0.01);
    tone_g_cur_ = compute_tone_g(tone_pct_ * 0.01);
  }

  void reset() noexcept {
    std::fill(buf_l_.begin(), buf_l_.end(), 0.0);
    std::fill(buf_r_.begin(), buf_r_.end(), 0.0);
    w_pos_ = 0;
    lfo_ph_ = 0.0;
    lfo_drift_ph_ = 0.0;
    wet_hp_l_.reset();
    wet_hp_r_.reset();
    bbd_pre_l_.reset();
    bbd_pre_r_.reset();
    bbd_de_l_.reset();
    bbd_de_r_.reset();
    tone_svf_l_.reset();
    tone_svf_r_.reset();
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
        std::fill(buf_l_.begin(), buf_l_.end(), 0.0);
        std::fill(buf_r_.begin(), buf_r_.end(), 0.0);
        wet_hp_l_.reset();
        wet_hp_r_.reset();
        bbd_pre_l_.reset();
        bbd_pre_r_.reset();
        bbd_de_l_.reset();
        bbd_de_r_.reset();
        tone_svf_l_.reset();
        tone_svf_r_.reset();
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
    const double target_mix = mix_pct_ * 0.01;
    const double target_tone = tone_pct_ * 0.01;
    const double target_width = width_pct_ * 0.01;

    for (uint32_t i = 0; i < nframes; ++i) {
      const double en = enable_smoother_.next(target_en);
      const double rate = rate_smoother_.next(target_rate);
      const double depth = depth_smoother_.next(target_depth);
      const double mix = mix_smoother_.next(target_mix);
      const double tone = tone_smoother_.next(target_tone);
      const double width = width_smoother_.next(target_width);

      // Smooth ZDF SVF Tone cutoff per sample (zero zipper on fast automation)
      const double tone_g_tgt = compute_tone_g(tone);
      tone_g_cur_ += tone_g_smooth_c_ * (tone_g_tgt - tone_g_cur_);

      lfo_ph_ += rate / sample_rate_;
      if (lfo_ph_ >= 1.0) lfo_ph_ -= 1.0;

      // Secondary incommensurate slow drift LFO for organic Tri-Chorus shimmer
      lfo_drift_ph_ += (rate * 0.37) / sample_rate_;
      if (lfo_drift_ph_ >= 1.0) lfo_drift_ph_ -= 1.0;

      const double raw_l = static_cast<double>(sanitize_sample(in_l[i]));
      const double raw_r = static_cast<double>(sanitize_sample(in_r[i]));

      if (mode_ == 0) {
        // Pre-emphasize before BBD line so compander warmth stays clear and lush
        buf_l_[w_pos_] = bbd_pre_l_.process(raw_l + kAntiDenorm, bbd_pre_c_);
        buf_r_[w_pos_] = bbd_pre_r_.process(raw_r + kAntiDenorm, bbd_pre_c_);
      } else {
        buf_l_[w_pos_] = raw_l + kAntiDenorm;
        buf_r_[w_pos_] = raw_r + kAntiDenorm;
      }

      double wet_l = 0.0;
      double wet_r = 0.0;
      if (mode_ == 0) {
        // Analog BBD / Classic CE-2: soft rounded triangle/sine hybrid + MN3007 warmth
        const double q = lfo_ph_ - std::floor(lfo_ph_);
        const double tri = 1.0 - 4.0 * std::abs(q - 0.5);
        const double lfo = 0.65 * std::sin(kTwoPi * lfo_ph_) + 0.35 * tri;
        const double d_l = (0.0072 + 0.0038 * depth * lfo) * sample_rate_;
        const double d_r = (0.0072 - 0.0038 * depth * lfo) * sample_rate_;
        const double sat_l = std::tanh(read_frac(buf_l_, d_l) * 1.45) / 1.45;
        const double sat_r = std::tanh(read_frac(buf_r_, d_r) * 1.45) / 1.45;
        wet_l = bbd_de_l_.process(sat_l, bbd_de_c_);
        wet_r = bbd_de_r_.process(sat_r, bbd_de_c_);
      } else if (mode_ == 1) {
        // Dimension D: 4-voice triangle LFOs with mono-safe cross-coupled spatial width
        auto tri = [](double p) noexcept {
          const double q = p - std::floor(p);
          return 1.0 - 4.0 * std::abs(q - 0.5);
        };
        const double t1 = tri(lfo_ph_);
        const double t2 = tri(lfo_ph_ + 0.5);
        const double l_a = read_frac(buf_l_, (0.0046 + 0.0022 * depth * t1) * sample_rate_);
        const double l_b = read_frac(buf_r_, (0.0086 + 0.0022 * depth * t2) * sample_rate_);
        const double r_a = read_frac(buf_r_, (0.0052 + 0.0022 * depth * t2) * sample_rate_);
        const double r_b = read_frac(buf_l_, (0.0092 + 0.0022 * depth * t1) * sample_rate_);
        wet_l = 0.78 * l_a - 0.28 * l_b;
        wet_r = 0.78 * r_a - 0.28 * r_b;
      } else if (mode_ == 2) {
        // Tri-Chorus: L / C / R panned 3-phase (0 / 120 / 240 deg) + organic slow drift
        const double d0 = std::sin(kTwoPi * lfo_drift_ph_);
        const double d1 = std::sin(kTwoPi * (lfo_drift_ph_ + 0.3333333333));
        const double d2 = std::sin(kTwoPi * (lfo_drift_ph_ + 0.6666666667));
        const double s0 = 0.84 * std::sin(kTwoPi * lfo_ph_) + 0.16 * d0;
        const double s1 = 0.84 * std::sin(kTwoPi * (lfo_ph_ + 1.0 / 3.0)) + 0.16 * d1;
        const double s2 = 0.84 * std::sin(kTwoPi * (lfo_ph_ + 2.0 / 3.0)) + 0.16 * d2;
        const double v0 = read_frac(buf_l_, (0.0085 + 0.0034 * depth * s0) * sample_rate_);
        const double v1 =
            read_frac(buf_l_, (0.0125 + 0.0034 * depth * s1) * sample_rate_) * 0.5 +
            read_frac(buf_r_, (0.0125 + 0.0034 * depth * s1) * sample_rate_) * 0.5;
        const double v2 = read_frac(buf_r_, (0.0165 + 0.0034 * depth * s2) * sample_rate_);
        wet_l = (0.85 * v0 + 0.50 * v1 + 0.15 * v2) * 0.72;
        wet_r = (0.15 * v0 + 0.50 * v1 + 0.85 * v2) * 0.72;
      } else {
        // Vibrato: rate-compensated pitch modulation so slow rates sing & fast rates stay in tune
        const double rate_comp = std::clamp(1.0 / std::sqrt(std::max(0.45, rate)), 0.55, 1.35);
        const double mod_sec = 0.0038 * depth * rate_comp;
        const double lfo_l = std::sin(kTwoPi * lfo_ph_);
        const double lfo_r = std::sin(kTwoPi * (lfo_ph_ + 0.25 * width));
        const double d_l = (0.0068 + mod_sec * lfo_l) * sample_rate_;
        const double d_r = (0.0068 + mod_sec * lfo_r) * sample_rate_;
        wet_l = read_frac(buf_l_, d_l);
        wet_r = read_frac(buf_r_, d_r);
      }

      // 120 Hz HPF on Chorus wet path keeps guitar fundamentals tight & punchy;
      // bypass HPF in Vibrato (mode 3) so 100% wet pitch vibrato preserves full low-end body.
      if (mode_ != 3) {
        wet_l = wet_hp_l_.process(wet_l, wet_hp_c_);
        wet_r = wet_hp_r_.process(wet_r, wet_hp_c_);
      }
      wet_l = run_svf_lp(tone_svf_l_, wet_l, tone_g_cur_);
      wet_r = run_svf_lp(tone_svf_r_, wet_r, tone_g_cur_);

      // Stereo width matrix on wet signal (mono-safe side scaling for Dimension D)
      const double side_scale = (mode_ == 1) ? (width * 1.25) : (width * 1.45);
      const double mid = 0.5 * (wet_l + wet_r);
      const double side = 0.5 * (wet_l - wet_r) * side_scale;
      wet_l = mid + side;
      wet_r = mid - side;

      w_pos_ = (w_pos_ + 1u) & mask_;

      double dry_g = 1.0;
      double wet_g = 0.0;
      if (mode_ == 3) {
        // Equal-power crossfade keeps Vibrato unity-loud across 0..100% Mix (no -3 dB mid-mix dip)
        const double eff_dry = std::cos(mix * kHalfPi);
        const double eff_wet = std::sin(mix * kHalfPi);
        dry_g = 1.0 - en + en * eff_dry;
        wet_g = en * eff_wet;
      } else {
        const double eff_dry = (mix <= 0.55) ? 1.0 : std::cos(((mix - 0.55) / 0.45) * kHalfPi);
        const double eff_wet = (mix <= 0.55) ? (mix / 0.55) : 1.0;
        dry_g = 1.0 - en + en * eff_dry;
        wet_g = en * eff_wet;
      }

      out_l[i] = static_cast<float>(raw_l * dry_g + wet_l * wet_g);
      out_r[i] = static_cast<float>(raw_r * dry_g + wet_r * wet_g);
    }
  }

 private:
  struct SvfLpState {
    double ic1eq = 0.0;
    double ic2eq = 0.0;
    void reset() noexcept {
      ic1eq = 0.0;
      ic2eq = 0.0;
    }
  };

  static double run_svf_lp(SvfLpState& st, double v0, double g) noexcept {
    constexpr double k = 1.4142135623730951;  // Butterworth Q=0.7071
    const double a1 = 1.0 / (1.0 + g * (g + k));
    const double a2 = g * a1;
    const double a3 = g * a2;
    const double v3 = v0 - st.ic2eq;
    const double v1 = a1 * st.ic1eq + a2 * v3;
    const double v2 = st.ic2eq + a2 * st.ic1eq + a3 * v3;
    st.ic1eq = 2.0 * v1 - st.ic1eq;
    st.ic2eq = 2.0 * v2 - st.ic2eq;
    return v2;
  }

  double compute_tone_g(double tone_norm) const noexcept {
    // Analog BBD peaks warmly around 4.8 kHz; Rack / Dim-D reach up to 14 kHz
    const double max_hz = (mode_ == 0) ? 4800.0 : 14000.0;
    const double fc = std::min(
        sample_rate_ * 0.42,
        1100.0 * std::pow(max_hz / 1100.0, std::clamp(tone_norm, 0.0, 1.0)));
    return std::tan(kPi * fc / sample_rate_);
  }

  double effective_rate_hz() const noexcept {
    return sync_ ? sync_div_to_hz(sync_div_, host_bpm_, rate_hz_) : rate_hz_;
  }

  double read_frac(const std::vector<double>& buf, double delay_smp) const noexcept {
    const double clamped = std::clamp(delay_smp, 4.0, max_delay_smp_);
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
  int mode_ = 0;  // 0=Analog BBD, 1=Dimension D, 2=Tri-Chorus, 3=Vibrato
  double rate_hz_ = 0.8;
  double depth_pct_ = 52.0;
  double mix_pct_ = 45.0;
  double tone_pct_ = 64.0;
  double width_pct_ = 85.0;
  bool sync_ = false;
  int sync_div_ = 5;
  double host_bpm_ = 120.0;

  OnePoleSmoother enable_smoother_;
  OnePoleSmoother rate_smoother_;
  OnePoleSmoother depth_smoother_;
  OnePoleSmoother mix_smoother_;
  OnePoleSmoother tone_smoother_;
  OnePoleSmoother width_smoother_;

  std::vector<double> buf_l_;
  std::vector<double> buf_r_;
  size_t mask_ = 0;
  size_t w_pos_ = 0;
  double max_delay_smp_ = 2048.0;
  double lfo_ph_ = 0.0;
  double lfo_drift_ph_ = 0.0;

  double tone_g_cur_ = 0.5;
  double tone_g_smooth_c_ = 0.02;

  BiquadCoeffs wet_hp_c_{};
  BiquadState wet_hp_l_{};
  BiquadState wet_hp_r_{};
  BiquadCoeffs bbd_pre_c_{};
  BiquadCoeffs bbd_de_c_{};
  BiquadState bbd_pre_l_{};
  BiquadState bbd_pre_r_{};
  BiquadState bbd_de_l_{};
  BiquadState bbd_de_r_{};
  SvfLpState tone_svf_l_{};
  SvfLpState tone_svf_r_{};
  bool cleared_on_bypass_ = false;
};

}  // namespace rt_amp::dsp
