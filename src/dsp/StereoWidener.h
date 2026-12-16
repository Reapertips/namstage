#pragma once

#include "dsp/Biquad.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace rt_amp::dsp {

// Zero-allocation, 100% mono-compatible stereo widener inspired by JST Sidewidener & Lauridsen.
// All generated spatial energy is injected exclusively into the Side channel (L = M + S, R = M - S),
// guaranteeing exact mono collapse: 0.5 * (L_out + R_out) == M == 0.5 * (L_in + R_in) with zero
// comb-filtering or level drop in mono.
//
// Modes:
//   0 = Tight (6-stage staggered all-pass cascade on Side — zero delay, crisp lead attack)
//   1 = Wide  (Lauridsen complementary micro-delay + 2-stage all-pass on Side — huge mono->stereo)
//   2 = Air   (4-tap prime short early-reflection diffuser on Side — 3D halo without reverb tail)
class StereoWidener {
 public:
  static constexpr size_t kScopeSamples = 256;
  static constexpr size_t kDelayBufSize = 4096;
  static constexpr size_t kDelayBufMask = kDelayBufSize - 1u;

  void prepare(double sample_rate) noexcept {
    sample_rate_ = std::max(8000.0, sample_rate);
    enable_smoother_.set_tau(0.005, sample_rate_);
    width_smoother_.set_tau(0.010, sample_rate_);
    tone_smoother_.set_tau(0.012, sample_rate_);

    // Automatic Mono Bass HPF on generated Side channel (~130 Hz) keeps low-end tight and centered
    mono_bass_hp_c_ = BiquadCoeffs::make_hp2(sample_rate_, 130.0, 0.7071);

    // 6 staggered 1st-order all-pass stages for Tight mode (log-spaced 210 Hz .. 5.6 kHz)
    static constexpr double kTightFreqs[6] = {210.0, 460.0, 920.0, 1750.0, 3200.0, 5600.0};
    for (size_t k = 0; k < 6u; ++k) {
      tight_ap_a_[k] = make_ap1_coeff(kTightFreqs[k]);
    }

    // 2 diffusion all-pass stages for Wide & Air modes
    wide_ap_a_[0] = make_ap1_coeff(620.0);
    wide_ap_a_[1] = make_ap1_coeff(2150.0);
    air_ap_a_[0] = make_ap1_coeff(780.0);
    air_ap_a_[1] = make_ap1_coeff(2650.0);

    // Delay tap offsets in samples (clamped to buffer size)
    auto ms_to_tap = [this](double ms) noexcept -> size_t {
      const double smp = std::round(ms * 0.001 * sample_rate_);
      return static_cast<size_t>(std::clamp(smp, 4.0, static_cast<double>(kDelayBufSize - 8u)));
    };
    wide_tap_ = ms_to_tap(10.6);
    air_taps_[0] = ms_to_tap(11.3);
    air_taps_[1] = ms_to_tap(16.7);
    air_taps_[2] = ms_to_tap(22.9);
    air_taps_[3] = ms_to_tap(29.1);

    // Scope correlation EMA (~70 ms)
    corr_alpha_ = 1.0 - std::exp(-1.0 / std::max(1.0, 0.070 * sample_rate_));
    // Click-free ~5 ms fade-in when switching Widener modes
    mode_fade_inc_ = 1.0 / std::max(1.0, 0.005 * sample_rate_);

    update_tone_filters(tone_pct_);
    snap_targets();
    reset();
  }

  void set_enabled(bool enabled) noexcept { enabled_ = enabled; }
  bool is_enabled() const noexcept { return enabled_; }

  void set_mode(int mode) noexcept { mode_ = std::clamp(mode, 0, 2); }
  int mode() const noexcept { return mode_; }

  void set_width_pct(double pct) noexcept { width_pct_ = std::clamp(pct, 0.0, 100.0); }
  double width_pct() const noexcept { return width_pct_; }

  void set_tone_pct(double pct) noexcept { tone_pct_ = std::clamp(pct, 0.0, 100.0); }
  double tone_pct() const noexcept { return tone_pct_; }

  void set_scope_enabled(bool on) noexcept {
    scope_enabled_.store(on, std::memory_order_relaxed);
  }
  bool is_scope_enabled() const noexcept {
    return scope_enabled_.load(std::memory_order_relaxed);
  }

  // Off-audio-thread lock-free reader for UI vectorscope + correlation bar
  bool copy_scope_samples(float* dst_l, float* dst_r, float& out_corr) const noexcept {
    if (!dst_l || !dst_r || !scope_enabled_.load(std::memory_order_relaxed)) {
      return false;
    }
    const uint32_t wp = scope_write_pos_.load(std::memory_order_acquire);
    for (size_t i = 0; i < kScopeSamples; ++i) {
      const uint32_t idx =
          (wp + static_cast<uint32_t>(i)) & static_cast<uint32_t>(kScopeSamples - 1u);
      dst_l[i] = scope_l_[idx];
      dst_r[i] = scope_r_[idx];
    }
    out_corr = correlation_.load(std::memory_order_relaxed);
    return true;
  }

  void snap_targets() noexcept {
    enable_smoother_.snap(enabled_ ? 1.0 : 0.0);
    width_smoother_.snap(width_pct_ * 0.01);
    tone_smoother_.snap(tone_pct_);
    update_tone_filters(tone_pct_);
  }

  void reset() noexcept {
    delay_buf_.fill(0.0f);
    w_pos_ = 0u;
    mono_bass_hp_s_.reset();
    tone_hi_s_.reset();
    tone_lo_s_.reset();
    for (auto& st : tight_ap_) st.reset();
    for (auto& st : wide_ap_) st.reset();
    for (auto& st : air_ap_) st.reset();
    active_mode_ = mode_;
    mode_fade_ = 1.0;
    corr_num_ = 0.0;
    corr_den_l_ = 0.0;
    corr_den_r_ = 0.0;
    correlation_.store(1.0f, std::memory_order_relaxed);
    scope_l_.fill(0.0f);
    scope_r_.fill(0.0f);
    scope_write_pos_.store(0u, std::memory_order_relaxed);
    cleared_on_bypass_ = false;
  }

  void process(const float* in_l,
               const float* in_r,
               float* out_l,
               float* out_r,
               uint32_t nframes) noexcept {
    if (!in_l || !in_r || !out_l || !out_r || nframes == 0u) {
      return;
    }

    const double target_en = enabled_ ? 1.0 : 0.0;
    if (!enabled_ && enable_smoother_.settled(0.0)) {
      if (!cleared_on_bypass_) {
        delay_buf_.fill(0.0f);
        mono_bass_hp_s_.reset();
        tone_hi_s_.reset();
        tone_lo_s_.reset();
        for (auto& st : tight_ap_) st.reset();
        for (auto& st : wide_ap_) st.reset();
        for (auto& st : air_ap_) st.reset();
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
      push_scope_block(out_l, out_r, nframes);
      return;
    }
    cleared_on_bypass_ = false;

    const double target_w = width_pct_ * 0.01;
    const double target_t = tone_pct_;

    // Fast path when Width is 0% and settled (100% bit-clean passthrough)
    if (width_pct_ <= 0.05 && width_smoother_.settled(0.0)) {
      enable_smoother_.snap(target_en);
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
      push_scope_block(out_l, out_r, nframes);
      return;
    }

    const bool scope_on = scope_enabled_.load(std::memory_order_relaxed);
    uint32_t swp = scope_on ? scope_write_pos_.load(std::memory_order_relaxed) : 0u;
    const int m = mode_;
    if (m != active_mode_) {
      active_mode_ = m;
      if (m == 0) {
        for (auto& st : tight_ap_) st.reset();
      } else if (m == 1) {
        for (auto& st : wide_ap_) st.reset();
      } else {
        for (auto& st : air_ap_) st.reset();
      }
      mode_fade_ = 0.0;
    }

    for (uint32_t i = 0; i < nframes; ++i) {
      const double en = enable_smoother_.next(target_en);
      const double w = width_smoother_.next(target_w);
      if (!tone_smoother_.settled(target_t)) {
        const double t_now = tone_smoother_.next(target_t);
        if ((i & 15u) == 0u || tone_smoother_.settled(target_t)) {
          update_tone_filters(t_now);
        }
      }

      const double raw_l = static_cast<double>(sanitize_sample(in_l[i]));
      const double raw_r = static_cast<double>(sanitize_sample(in_r[i]));

      const double mid = 0.5 * (raw_l + raw_r);
      const double side_orig = 0.5 * (raw_l - raw_r);

      // Mono-bass HPF on Mid source before generating Side decorrelation
      double src = mono_bass_hp_s_.process(mid + kAntiDenorm, mono_bass_hp_c_);

      // Write filtered Mid to shared short delay ring buffer (used by Wide & Air modes)
      delay_buf_[w_pos_] = static_cast<float>(src);

      double s_gen = 0.0;
      if (m == 0) {
        // Mode 0: Tight — 6-stage all-pass cascade on Side (zero delay, surgical lead attack)
        double ap = src;
        for (size_t k = 0; k < 6u; ++k) {
          ap = tight_ap_[k].process(ap, tight_ap_a_[k]);
        }
        s_gen = ap * 0.62;
      } else if (m == 1) {
        // Mode 1: Wide — Lauridsen micro-delay (~10.6 ms) + 2-stage all-pass on Side
        const double del = static_cast<double>(delay_buf_[(w_pos_ - wide_tap_) & kDelayBufMask]);
        double ap = wide_ap_[0].process(del, wide_ap_a_[0]);
        ap = wide_ap_[1].process(ap, wide_ap_a_[1]);
        s_gen = ap * 0.72;
      } else {
        // Mode 2: Air — 4-tap prime short early-reflection diffuser on Side
        const double t0 = static_cast<double>(delay_buf_[(w_pos_ - air_taps_[0]) & kDelayBufMask]);
        const double t1 = static_cast<double>(delay_buf_[(w_pos_ - air_taps_[1]) & kDelayBufMask]);
        const double t2 = static_cast<double>(delay_buf_[(w_pos_ - air_taps_[2]) & kDelayBufMask]);
        const double t3 = static_cast<double>(delay_buf_[(w_pos_ - air_taps_[3]) & kDelayBufMask]);
        double er = 0.44 * t0 - 0.35 * t1 + 0.28 * t2 - 0.22 * t3;
        er = air_ap_[0].process(er, air_ap_a_[0]);
        er = air_ap_[1].process(er, air_ap_a_[1]);
        s_gen = er * 0.88;
      }

      // Apply musical Tone tilt to the generated Side signal
      if (tone_active_) {
        s_gen = tone_lo_s_.process(s_gen, tone_lo_c_);
        s_gen = tone_hi_s_.process(s_gen, tone_hi_c_);
      }

      if (mode_fade_ < 1.0) {
        mode_fade_ = std::min(1.0, mode_fade_ + mode_fade_inc_);
      }
      const double s_amt = en * w * mode_fade_;
      const double side_out = side_orig + s_gen * s_amt;

      // Exact M/S recombination: 0.5 * (wet_l + wet_r) == mid (100% mono-compatible)
      const float fl = static_cast<float>(sanitize_double(mid + side_out));
      const float fr = static_cast<float>(sanitize_double(mid - side_out));
      out_l[i] = fl;
      out_r[i] = fr;

      if (scope_on) {
        const uint32_t idx = swp & static_cast<uint32_t>(kScopeSamples - 1u);
        scope_l_[idx] = fl;
        scope_r_[idx] = fr;
        ++swp;
        const double dl = static_cast<double>(fl);
        const double dr = static_cast<double>(fr);
        corr_num_ += corr_alpha_ * (dl * dr - corr_num_);
        corr_den_l_ += corr_alpha_ * (dl * dl - corr_den_l_);
        corr_den_r_ += corr_alpha_ * (dr * dr - corr_den_r_);
      }

      w_pos_ = (w_pos_ + 1u) & kDelayBufMask;
    }

    if (scope_on) {
      scope_write_pos_.store(swp, std::memory_order_release);
      const double denom = std::sqrt(std::max(0.0, corr_den_l_ * corr_den_r_));
      const float c =
          (denom > 1.0e-9) ? static_cast<float>(std::clamp(corr_num_ / denom, -1.0, 1.0)) : 1.0f;
      correlation_.store(c, std::memory_order_relaxed);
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

  double make_ap1_coeff(double freq_hz) const noexcept {
    const double f = std::clamp(freq_hz, 40.0, sample_rate_ * 0.42);
    const double t = std::tan(kPi * f / sample_rate_);
    return (t - 1.0) / (t + 1.0);
  }

  void update_tone_filters(double tone_pct) noexcept {
    const double norm = std::clamp((tone_pct - 50.0) / 50.0, -1.0, 1.0);  // -1..+1
    tone_active_ = (std::abs(norm) > 0.015);
    if (!tone_active_) {
      tone_hi_c_ = BiquadCoeffs::identity();
      tone_lo_c_ = BiquadCoeffs::identity();
      return;
    }
    // Warm (<50%) gently tames fizz on high-gain leads; Bright (>50%) adds stereo air
    const double hi_db = (norm < 0.0) ? (norm * 6.5) : (norm * 5.0);
    const double lo_db = -norm * 2.0;
    tone_hi_c_ = BiquadCoeffs::make_highshelf(sample_rate_, 2600.0, 0.7071, hi_db);
    tone_lo_c_ = BiquadCoeffs::make_lowshelf(sample_rate_, 380.0, 0.7071, lo_db);
  }

  void push_scope_block(const float* l, const float* r, uint32_t nframes) noexcept {
    if (!scope_enabled_.load(std::memory_order_relaxed)) {
      return;
    }
    uint32_t swp = scope_write_pos_.load(std::memory_order_relaxed);
    for (uint32_t i = 0; i < nframes; ++i) {
      const uint32_t idx = swp & static_cast<uint32_t>(kScopeSamples - 1u);
      scope_l_[idx] = l[i];
      scope_r_[idx] = r[i];
      ++swp;
      const double dl = static_cast<double>(l[i]);
      const double dr = static_cast<double>(r[i]);
      corr_num_ += corr_alpha_ * (dl * dr - corr_num_);
      corr_den_l_ += corr_alpha_ * (dl * dl - corr_den_l_);
      corr_den_r_ += corr_alpha_ * (dr * dr - corr_den_r_);
    }
    scope_write_pos_.store(swp, std::memory_order_release);
    const double denom = std::sqrt(std::max(0.0, corr_den_l_ * corr_den_r_));
    const float c =
        (denom > 1.0e-9) ? static_cast<float>(std::clamp(corr_num_ / denom, -1.0, 1.0)) : 1.0f;
    correlation_.store(c, std::memory_order_relaxed);
  }

  double sample_rate_ = 48000.0;
  bool enabled_ = true;
  int mode_ = 1;  // 0=Tight, 1=Wide, 2=Air
  int active_mode_ = 1;
  double mode_fade_ = 1.0;
  double mode_fade_inc_ = 1.0 / 240.0;
  double width_pct_ = 65.0;
  double tone_pct_ = 50.0;
  bool cleared_on_bypass_ = false;

  OnePoleSmoother enable_smoother_;
  OnePoleSmoother width_smoother_;
  OnePoleSmoother tone_smoother_;

  BiquadCoeffs mono_bass_hp_c_{};
  BiquadState mono_bass_hp_s_{};

  bool tone_active_ = false;
  BiquadCoeffs tone_hi_c_{};
  BiquadCoeffs tone_lo_c_{};
  BiquadState tone_hi_s_{};
  BiquadState tone_lo_s_{};

  std::array<double, 6> tight_ap_a_{};
  std::array<AllPass1, 6> tight_ap_{};

  std::array<double, 2> wide_ap_a_{};
  std::array<AllPass1, 2> wide_ap_{};

  std::array<double, 2> air_ap_a_{};
  std::array<AllPass1, 2> air_ap_{};

  std::array<float, kDelayBufSize> delay_buf_{};
  size_t w_pos_ = 0u;
  size_t wide_tap_ = 509u;
  std::array<size_t, 4> air_taps_{542u, 802u, 1099u, 1397u};

  double corr_alpha_ = 0.0003;
  double corr_num_ = 0.0;
  double corr_den_l_ = 0.0;
  double corr_den_r_ = 0.0;

  std::atomic<bool> scope_enabled_{false};
  std::atomic<uint32_t> scope_write_pos_{0u};
  std::atomic<float> correlation_{1.0f};
  std::array<float, kScopeSamples> scope_l_{};
  std::array<float, kScopeSamples> scope_r_{};
};

}  // namespace rt_amp::dsp
