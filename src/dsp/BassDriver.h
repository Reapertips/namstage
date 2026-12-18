#pragma once

#include "dsp/Biquad.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

namespace rt_amp::dsp {

// Zero-latency SansAmp-style Bass Driver DI (Reapertips original Hammerstein-Wiener model):
// Mono sum -> Input trim -> Pre-emphasis (2 stages) -> Drive + odd-symmetric thresholded clipper ->
// Post-clipper cab/scoop network (8 stages) + Presence shelf -> 2-sample group-delay align ->
// Parallel conditioned Dry path (4 stages + 2-sample align) -> Nonlinear Blend ->
// Active Bass & Treble shelves -> Level/Output -> Stereo dual-mono output.
class BassDriver {
 public:
  static constexpr double kClipThreshold = 0.8083;
  static constexpr double kClipKneeSpan = 1.0 - kClipThreshold;
  static constexpr double kClipInvSpan = 1.0 / kClipKneeSpan;

  void prepare(double sample_rate) noexcept {
    sample_rate_ = std::max(8000.0, sample_rate);
    enable_smoother_.set_tau(0.005, sample_rate_);
    in_gain_smoother_.set_tau(0.005, sample_rate_);
    pre_gain_smoother_.set_tau(0.005, sample_rate_);
    wet_weight_smoother_.set_tau(0.005, sample_rate_);
    dry_weight_smoother_.set_tau(0.005, sample_rate_);
    out_gain_smoother_.set_tau(0.005, sample_rate_);
    pres_db_smoother_.set_tau(0.008, sample_rate_);
    bass_db_smoother_.set_tau(0.008, sample_rate_);
    treb_db_smoother_.set_tau(0.008, sample_rate_);

    rebuild_static_filters();
    snap_targets();
    reset();
  }

  void set_enabled(bool enabled) noexcept { enabled_ = enabled; }
  void set_input_db(double db) noexcept { input_db_ = std::clamp(db, -12.0, 12.0); }
  void set_drive_pct(double pct) noexcept { drive_pct_ = std::clamp(pct, 0.0, 100.0); }
  void set_bass_pct(double pct) noexcept { bass_pct_ = std::clamp(pct, 0.0, 100.0); }
  void set_treble_pct(double pct) noexcept { treble_pct_ = std::clamp(pct, 0.0, 100.0); }
  void set_presence_pct(double pct) noexcept { presence_pct_ = std::clamp(pct, 0.0, 100.0); }
  void set_blend_pct(double pct) noexcept { blend_pct_ = std::clamp(pct, 0.0, 100.0); }
  void set_level_pct(double pct) noexcept { level_pct_ = std::clamp(pct, 0.0, 100.0); }
  void set_output_db(double db) noexcept { output_db_ = std::clamp(db, -12.0, 12.0); }

  void snap_targets() noexcept {
    enable_smoother_.snap(enabled_ ? 1.0 : 0.0);
    in_gain_smoother_.snap(calc_in_gain());
    pre_gain_smoother_.snap(calc_pre_gain());

    double w_wet = 0.0;
    double w_dry = 1.0;
    calc_blend_weights(w_wet, w_dry);
    wet_weight_smoother_.snap(w_wet);
    dry_weight_smoother_.snap(w_dry);

    out_gain_smoother_.snap(calc_out_gain());

    const double pres_db = calc_pres_db();
    const double bass_db = calc_bass_db();
    const double treb_db = calc_treb_db();
    pres_db_smoother_.snap(pres_db);
    bass_db_smoother_.snap(bass_db);
    treb_db_smoother_.snap(treb_db);

    last_pres_db_ = pres_db;
    last_bass_db_ = bass_db;
    last_treb_db_ = treb_db;
    coeffs_[10] = make_highshelf(sample_rate_, 1350.0, 0.70, pres_db);
    coeffs_[15] = make_lowshelf(sample_rate_, 101.201, 0.683, bass_db);
    coeffs_[16] = make_highshelf(sample_rate_, 486.499, 0.419, treb_db);
  }

  void reset() noexcept {
    for (auto& st : states_) {
      st.reset();
    }
    w_d1_ = 0.0;
    w_d2_ = 0.0;
    d_d1_ = 0.0;
    d_d2_ = 0.0;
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

    const double tgt_in_gain = calc_in_gain();
    const double tgt_pre_gain = calc_pre_gain();
    double tgt_w_wet = 0.0;
    double tgt_w_dry = 1.0;
    calc_blend_weights(tgt_w_wet, tgt_w_dry);
    const double tgt_out_gain = calc_out_gain();
    const double tgt_pres_db = calc_pres_db();
    const double tgt_bass_db = calc_bass_db();
    const double tgt_treb_db = calc_treb_db();

    for (uint32_t i = 0; i < nframes; ++i) {
      const double dry_l = static_cast<double>(sanitize_sample(in_l[i]));
      const double dry_r = static_cast<double>(sanitize_sample(in_r[i]));

      const double en = enable_smoother_.next(target_en);
      const double in_g = in_gain_smoother_.next(tgt_in_gain);
      const double pre_g = pre_gain_smoother_.next(tgt_pre_gain);
      const double w_wet = wet_weight_smoother_.next(tgt_w_wet);
      const double w_dry = dry_weight_smoother_.next(tgt_w_dry);
      const double out_g = out_gain_smoother_.next(tgt_out_gain);

      const double pres_db = pres_db_smoother_.next(tgt_pres_db);
      if (std::abs(pres_db - last_pres_db_) > 1.0e-5) {
        last_pres_db_ = pres_db;
        coeffs_[10] = make_highshelf(sample_rate_, 1350.0, 0.70, pres_db);
      }
      const double bass_db = bass_db_smoother_.next(tgt_bass_db);
      if (std::abs(bass_db - last_bass_db_) > 1.0e-5) {
        last_bass_db_ = bass_db;
        coeffs_[15] = make_lowshelf(sample_rate_, 101.201, 0.683, bass_db);
      }
      const double treb_db = treb_db_smoother_.next(tgt_treb_db);
      if (std::abs(treb_db - last_treb_db_) > 1.0e-5) {
        last_treb_db_ = treb_db;
        coeffs_[16] = make_highshelf(sample_rate_, 486.499, 0.419, treb_db);
      }

      // Mono-summed input
      const double in_m = 0.5 * (dry_l + dry_r) * in_g;

      // Wet path: pre-emphasis (0..1) -> clipper -> post network (2..10) -> 2-sample align
      double xp = states_[0].process(in_m, coeffs_[0]);
      xp = states_[1].process(xp, coeffs_[1]);
      xp *= pre_g;

      double xw = clip_sample(xp);
      for (size_t s = 2; s <= 10; ++s) {
        xw = states_[s].process(xw, coeffs_[s]);
      }
      xw *= g_post_;
      const double xw_out = w_d2_;
      w_d2_ = w_d1_;
      w_d1_ = xw;

      // Dry path conditioning (11..14) -> 2-sample align
      double xd = in_m;
      for (size_t s = 11; s <= 14; ++s) {
        xd = states_[s].process(xd, coeffs_[s]);
      }
      xd *= g_dry_;
      const double xd_out = d_d2_;
      d_d2_ = d_d1_;
      d_d1_ = xd;

      // Parallel blend -> active Bass & Treble shelves (15..16) -> Output
      double mix = w_wet * xw_out + w_dry * xd_out;
      mix = states_[15].process(mix, coeffs_[15]);
      mix = states_[16].process(mix, coeffs_[16]);
      mix *= out_g;

      const double y_l = dry_l + en * (mix - dry_l);
      const double y_r = dry_r + en * (mix - dry_r);
      out_l[i] = sanitize_sample(static_cast<float>(y_l));
      out_r[i] = sanitize_sample(static_cast<float>(y_r));
    }

    // Flush denormals in filter states at end of block
    for (auto& st : states_) {
      if (std::abs(st.z1) < 1.0e-25) st.z1 = 0.0;
      if (std::abs(st.z2) < 1.0e-25) st.z2 = 0.0;
    }
  }

 private:
  static inline double clip_sample(double x) noexcept {
    const double ax = std::abs(x);
    if (ax <= kClipThreshold) {
      return x;
    }
    const double ex = std::min((ax - kClipThreshold) * kClipInvSpan, 12.0);
    const double e = std::exp(2.0 * ex);
    const double th = (e - 1.0) / (e + 1.0);
    return (x >= 0.0 ? 1.0 : -1.0) * (kClipThreshold + kClipKneeSpan * th);
  }

  static BiquadCoeffs make_peak(double sr, double freq_hz, double q, double gain_db) noexcept {
    const double freq = std::clamp(freq_hz, 15.0, sr * 0.46);
    const double a = std::pow(10.0, gain_db / 40.0);
    const double w0 = kTwoPi * freq / sr;
    const double cosw = std::cos(w0);
    const double sinw = std::sin(w0);
    const double alpha = sinw / (2.0 * q);
    const double a0 = 1.0 + alpha / a;
    BiquadCoeffs c;
    c.b0 = (1.0 + alpha * a) / a0;
    c.b1 = (-2.0 * cosw) / a0;
    c.b2 = (1.0 - alpha * a) / a0;
    c.a1 = (-2.0 * cosw) / a0;
    c.a2 = (1.0 - alpha / a) / a0;
    return c;
  }

  static BiquadCoeffs make_lowshelf(double sr, double freq_hz, double q, double gain_db) noexcept {
    const double freq = std::clamp(freq_hz, 15.0, sr * 0.46);
    const double a = std::pow(10.0, gain_db / 40.0);
    const double w0 = kTwoPi * freq / sr;
    const double cosw = std::cos(w0);
    const double sinw = std::sin(w0);
    const double alpha = sinw / (2.0 * q);
    const double sq_a = 2.0 * std::sqrt(a) * alpha;
    const double a0 = (a + 1.0) + (a - 1.0) * cosw + sq_a;
    BiquadCoeffs c;
    c.b0 = (a * ((a + 1.0) - (a - 1.0) * cosw + sq_a)) / a0;
    c.b1 = (2.0 * a * ((a - 1.0) - (a + 1.0) * cosw)) / a0;
    c.b2 = (a * ((a + 1.0) - (a - 1.0) * cosw - sq_a)) / a0;
    c.a1 = (-2.0 * ((a - 1.0) + (a + 1.0) * cosw)) / a0;
    c.a2 = ((a + 1.0) + (a - 1.0) * cosw - sq_a) / a0;
    return c;
  }

  static BiquadCoeffs make_highshelf(double sr, double freq_hz, double q, double gain_db) noexcept {
    const double freq = std::clamp(freq_hz, 15.0, sr * 0.46);
    const double a = std::pow(10.0, gain_db / 40.0);
    const double w0 = kTwoPi * freq / sr;
    const double cosw = std::cos(w0);
    const double sinw = std::sin(w0);
    const double alpha = sinw / (2.0 * q);
    const double sq_a = 2.0 * std::sqrt(a) * alpha;
    const double a0 = (a + 1.0) - (a - 1.0) * cosw + sq_a;
    BiquadCoeffs c;
    c.b0 = (a * ((a + 1.0) + (a - 1.0) * cosw + sq_a)) / a0;
    c.b1 = (-2.0 * a * ((a - 1.0) + (a + 1.0) * cosw)) / a0;
    c.b2 = (a * ((a + 1.0) + (a - 1.0) * cosw - sq_a)) / a0;
    c.a1 = (2.0 * ((a - 1.0) - (a + 1.0) * cosw)) / a0;
    c.a2 = ((a + 1.0) - (a - 1.0) * cosw - sq_a) / a0;
    return c;
  }

  static BiquadCoeffs make_lp(double sr, double freq_hz, double q) noexcept {
    const double freq = std::clamp(freq_hz, 15.0, sr * 0.46);
    const double w0 = kTwoPi * freq / sr;
    const double cosw = std::cos(w0);
    const double sinw = std::sin(w0);
    const double alpha = sinw / (2.0 * q);
    const double a0 = 1.0 + alpha;
    BiquadCoeffs c;
    c.b0 = ((1.0 - cosw) * 0.5) / a0;
    c.b1 = (1.0 - cosw) / a0;
    c.b2 = c.b0;
    c.a1 = (-2.0 * cosw) / a0;
    c.a2 = (1.0 - alpha) / a0;
    return c;
  }

  static BiquadCoeffs make_hp(double sr, double freq_hz, double q) noexcept {
    const double freq = std::clamp(freq_hz, 15.0, sr * 0.46);
    const double w0 = kTwoPi * freq / sr;
    const double cosw = std::cos(w0);
    const double sinw = std::sin(w0);
    const double alpha = sinw / (2.0 * q);
    const double a0 = 1.0 + alpha;
    BiquadCoeffs c;
    c.b0 = ((1.0 + cosw) * 0.5) / a0;
    c.b1 = -(1.0 + cosw) / a0;
    c.b2 = c.b0;
    c.a1 = (-2.0 * cosw) / a0;
    c.a2 = (1.0 - alpha) / a0;
    return c;
  }

  static BiquadCoeffs make_hp1(double sr, double freq_hz) noexcept {
    const double freq = std::clamp(freq_hz, 10.0, sr * 0.46);
    const double t = std::tan(kPi * freq / sr);
    const double a0 = 1.0 + t;
    BiquadCoeffs c;
    c.b0 = 1.0 / a0;
    c.b1 = -1.0 / a0;
    c.b2 = 0.0;
    c.a1 = (t - 1.0) / a0;
    c.a2 = 0.0;
    return c;
  }

  static BiquadCoeffs make_ap1(double sr, double freq_hz) noexcept {
    const double freq = std::clamp(freq_hz, 15.0, sr * 0.48);
    const double t = std::tan(kPi * freq / sr);
    const double k = (t - 1.0) / (t + 1.0);
    BiquadCoeffs c;
    c.b0 = k;
    c.b1 = 1.0;
    c.b2 = 0.0;
    c.a1 = k;
    c.a2 = 0.0;
    return c;
  }

  void rebuild_static_filters() noexcept {
    // Pre-clipper emphasis (0..1)
    coeffs_[0] = make_hp1(sample_rate_, 138.6334);
    coeffs_[1] = make_lowshelf(sample_rate_, 1230.4185, 1.3130, -6.7439);

    // Post-clipper cab/scoop network (2..9); stage 10 is dynamic Presence shelf
    g_post_ = db_to_linear(1.8869);
    coeffs_[2] = make_hp(sample_rate_, 13.9788, 0.2593);
    coeffs_[3] = make_lp(sample_rate_, 2183.7535, 0.7671);
    coeffs_[4] = make_lp(sample_rate_, 4191.4867, 1.1898);
    coeffs_[5] = make_peak(sample_rate_, 724.8494, 1.0957, -40.0859);
    coeffs_[6] = make_peak(sample_rate_, 906.3340, 1.1062, 9.8518);
    coeffs_[7] = make_peak(sample_rate_, 48.6310, 0.8076, 2.1831);
    coeffs_[8] = make_peak(sample_rate_, 310.6389, 1.0700, -1.7085);
    coeffs_[9] = make_ap1(sample_rate_, 21107.9188);

    // Dry path conditioning (11..14)
    g_dry_ = db_to_linear(0.995);
    coeffs_[11] = make_hp1(sample_rate_, 31.82);
    coeffs_[12] = make_lowshelf(sample_rate_, 702.28, 0.534, -1.586);
    coeffs_[13] = make_peak(sample_rate_, 10927.0, 0.961, 0.966);
    coeffs_[14] = make_ap1(sample_rate_, 20701.4);
  }

  double calc_in_gain() const noexcept { return db_to_linear(input_db_); }

  double calc_pre_gain() const noexcept {
    const double n = drive_pct_ * 0.01;
    const double db = 12.8155 + (38.31 * n - 18.80 * n * n + 7.52 * n * n * n);
    return db_to_linear(db);
  }

  void calc_blend_weights(double& w_wet, double& w_dry) const noexcept {
    const double m_wet = blend_pct_ * 0.01;
    const double m_eff = (m_wet > 0.0001) ? std::pow(m_wet, 0.918) : 0.0;
    const double blend_sum = 1.0 - 0.623 * m_wet * (1.0 - m_wet);
    w_wet = m_eff * blend_sum;
    w_dry = (1.0 - m_eff) * blend_sum;
  }

  double calc_out_gain() const noexcept {
    const double lvl_db = (level_pct_ * 0.01 - 0.81375) * 33.14;
    return db_to_linear(output_db_ + lvl_db);
  }

  double calc_pres_db() const noexcept { return (presence_pct_ * 0.01 - 0.36421) * 26.0; }
  double calc_bass_db() const noexcept { return (bass_pct_ * 0.01 - 0.5) * 18.278; }
  double calc_treb_db() const noexcept { return (treble_pct_ * 0.01 - 0.5) * 12.573; }

  double sample_rate_ = 48000.0;
  bool enabled_ = true;
  bool cleared_on_bypass_ = false;

  double input_db_ = 0.0;
  double drive_pct_ = 37.4;
  double bass_pct_ = 63.3;
  double treble_pct_ = 64.1;
  double presence_pct_ = 36.4;
  double blend_pct_ = 57.2;
  double level_pct_ = 81.4;
  double output_db_ = 0.0;

  double g_post_ = 1.0;
  double g_dry_ = 1.0;

  double last_pres_db_ = 0.0;
  double last_bass_db_ = 0.0;
  double last_treb_db_ = 0.0;

  std::array<BiquadCoeffs, 17> coeffs_{};
  std::array<BiquadState, 17> states_{};

  // 2-sample group-delay alignment registers
  double w_d1_ = 0.0;
  double w_d2_ = 0.0;
  double d_d1_ = 0.0;
  double d_d2_ = 0.0;

  OnePoleSmoother enable_smoother_{};
  OnePoleSmoother in_gain_smoother_{};
  OnePoleSmoother pre_gain_smoother_{};
  OnePoleSmoother wet_weight_smoother_{};
  OnePoleSmoother dry_weight_smoother_{};
  OnePoleSmoother out_gain_smoother_{};
  OnePoleSmoother pres_db_smoother_{};
  OnePoleSmoother bass_db_smoother_{};
  OnePoleSmoother treb_db_smoother_{};
};

}  // namespace rt_amp::dsp
