#pragma once

#include "dsp/Biquad.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace rt_amp::dsp {

// Zero-allocation parallel Dual Chain Mixer with:
// - Per-chain Level (-60..+12 dB), Pan (-100..+100%), Delay (0..40 ms), Phase (Ø), Mute, Solo
// - Silent Automatic Plugin Delay Compensation (Auto-PDC) between Chain A and Chain B
// - Click-free Mono Check toggle (sums L+R to mono for instant phase verification)
// - Post-fader per-chain peak meters for smooth 60fps UI ballistics
class DualChainMixer {
 public:
  // 32768 samples = ~170 ms @ 192 kHz (covers 40 ms user delay + >24k smp Auto-PDC)
  static constexpr size_t kBufSize = 32768;
  static constexpr size_t kBufMask = kBufSize - 1u;

  void prepare(double sample_rate) noexcept {
    sample_rate_ = std::max(8000.0, sample_rate);
    gain_a_sm_.set_tau(0.005, sample_rate_);
    gain_b_sm_.set_tau(0.005, sample_rate_);
    pan_a_sm_.set_tau(0.008, sample_rate_);
    pan_b_sm_.set_tau(0.008, sample_rate_);
    delay_a_sm_.set_tau(0.020, sample_rate_);
    delay_b_sm_.set_tau(0.020, sample_rate_);
    mono_sm_.set_tau(0.005, sample_rate_);
    snap_targets();
    reset();
  }

  void reset() noexcept {
    buf_a_l_.fill(0.0f);
    buf_a_r_.fill(0.0f);
    buf_b_l_.fill(0.0f);
    buf_b_r_.fill(0.0f);
    w_pos_ = 0u;
    peak_a_l_.store(0.0f, std::memory_order_relaxed);
    peak_a_r_.store(0.0f, std::memory_order_relaxed);
    peak_b_l_.store(0.0f, std::memory_order_relaxed);
    peak_b_r_.store(0.0f, std::memory_order_relaxed);
    snap_targets();
  }

  void set_level_a_db(double db) noexcept { level_a_db_ = std::clamp(db, -60.0, 12.0); }
  void set_level_b_db(double db) noexcept { level_b_db_ = std::clamp(db, -60.0, 12.0); }
  void set_pan_a(double pan_pct) noexcept { pan_a_ = std::clamp(pan_pct, -100.0, 100.0) * 0.01; }
  void set_pan_b(double pan_pct) noexcept { pan_b_ = std::clamp(pan_pct, -100.0, 100.0) * 0.01; }
  void set_delay_a_ms(double ms) noexcept { delay_a_ms_ = std::clamp(ms, 0.0, 40.0); }
  void set_delay_b_ms(double ms) noexcept { delay_b_ms_ = std::clamp(ms, 0.0, 40.0); }
  void set_phase_a_invert(bool inv) noexcept { phase_a_inv_ = inv; }
  void set_phase_b_invert(bool inv) noexcept { phase_b_inv_ = inv; }
  void set_mute_a(bool m) noexcept { mute_a_ = m; }
  void set_mute_b(bool m) noexcept { mute_b_ = m; }
  void set_solo_a(bool s) noexcept { solo_a_ = s; }
  void set_solo_b(bool s) noexcept { solo_b_ = s; }
  void set_mono_check(bool mono) noexcept { mono_check_ = mono; }
  void set_blend_pct(double pct) noexcept { blend_pct_ = std::clamp(pct, 0.0, 100.0); }

  void set_chain_latencies(uint32_t lat_a_samples, uint32_t lat_b_samples) noexcept {
    lat_a_samples_ = lat_a_samples;
    lat_b_samples_ = lat_b_samples;
  }

  uint32_t pdc_a_samples() const noexcept {
    return (lat_b_samples_ > lat_a_samples_) ? (lat_b_samples_ - lat_a_samples_) : 0u;
  }

  uint32_t pdc_b_samples() const noexcept {
    return (lat_a_samples_ > lat_b_samples_) ? (lat_a_samples_ - lat_b_samples_) : 0u;
  }

  void snap_targets() noexcept {
    gain_a_sm_.snap(target_gain_a());
    gain_b_sm_.snap(target_gain_b());
    pan_a_sm_.snap(pan_a_);
    pan_b_sm_.snap(pan_b_);
    delay_a_sm_.snap(target_delay_a_samples());
    delay_b_sm_.snap(target_delay_b_samples());
    mono_sm_.snap(mono_check_ ? 1.0 : 0.0);
  }

  float peak_a_l() const noexcept { return peak_a_l_.load(std::memory_order_relaxed); }
  float peak_a_r() const noexcept { return peak_a_r_.load(std::memory_order_relaxed); }
  float peak_b_l() const noexcept { return peak_b_l_.load(std::memory_order_relaxed); }
  float peak_b_r() const noexcept { return peak_b_r_.load(std::memory_order_relaxed); }

  void clear_peaks() noexcept {
    peak_a_l_.store(0.0f, std::memory_order_relaxed);
    peak_a_r_.store(0.0f, std::memory_order_relaxed);
    peak_b_l_.store(0.0f, std::memory_order_relaxed);
    peak_b_r_.store(0.0f, std::memory_order_relaxed);
  }

  // Mixes Chain A (a_l, a_r) and Chain B (b_l, b_r) into (out_l, out_r).
  // Safe when out_l/out_r alias a_l/a_r or b_l/b_r.
  void process(const float* a_l, const float* a_r,
               const float* b_l, const float* b_r,
               float* out_l, float* out_r,
               uint32_t nframes) noexcept {
    if (!a_l || !a_r || !b_l || !b_r || !out_l || !out_r || nframes == 0u) {
      return;
    }

    const double tgt_ga = target_gain_a();
    const double tgt_gb = target_gain_b();
    const double tgt_pa = pan_a_;
    const double tgt_pb = pan_b_;
    const double tgt_da = target_delay_a_samples();
    const double tgt_db = target_delay_b_samples();
    const double tgt_mono = mono_check_ ? 1.0 : 0.0;

    float pk_a_l = 0.0f;
    float pk_a_r = 0.0f;
    float pk_b_l = 0.0f;
    float pk_b_r = 0.0f;

    for (uint32_t i = 0; i < nframes; ++i) {
      const float in_al = sanitize_sample(a_l[i]);
      const float in_ar = sanitize_sample(a_r[i]);
      const float in_bl = sanitize_sample(b_l[i]);
      const float in_br = sanitize_sample(b_r[i]);

      buf_a_l_[w_pos_] = in_al;
      buf_a_r_[w_pos_] = in_ar;
      buf_b_l_[w_pos_] = in_bl;
      buf_b_r_[w_pos_] = in_br;

      const double da = delay_a_sm_.next(tgt_da);
      const double db = delay_b_sm_.next(tgt_db);

      const double del_al = read_delayed(buf_a_l_, da);
      const double del_ar = read_delayed(buf_a_r_, da);
      const double del_bl = read_delayed(buf_b_l_, db);
      const double del_br = read_delayed(buf_b_r_, db);

      const double ga = gain_a_sm_.next(tgt_ga);
      const double gb = gain_b_sm_.next(tgt_gb);
      const double pa = pan_a_sm_.next(tgt_pa);
      const double pb = pan_b_sm_.next(tgt_pb);

      const double sa_l = del_al * ga;
      const double sa_r = del_ar * ga;
      const double sb_l = del_bl * gb;
      const double sb_r = del_br * gb;

      pk_a_l = std::max(pk_a_l, static_cast<float>(std::abs(sa_l)));
      pk_a_r = std::max(pk_a_r, static_cast<float>(std::abs(sa_r)));
      pk_b_l = std::max(pk_b_l, static_cast<float>(std::abs(sb_l)));
      pk_b_r = std::max(pk_b_r, static_cast<float>(std::abs(sb_r)));

      double pan_al = 0.0, pan_ar = 0.0;
      apply_stereo_pan(sa_l, sa_r, pa, pan_al, pan_ar);
      double pan_bl = 0.0, pan_br = 0.0;
      apply_stereo_pan(sb_l, sb_r, pb, pan_bl, pan_br);

      double mix_l = pan_al + pan_bl;
      double mix_r = pan_ar + pan_br;

      const double mono_amt = mono_sm_.next(tgt_mono);
      if (mono_amt > 1.0e-6) {
        const double mono = 0.5 * (mix_l + mix_r);
        mix_l += mono_amt * (mono - mix_l);
        mix_r += mono_amt * (mono - mix_r);
      }

      out_l[i] = sanitize_sample(static_cast<float>(mix_l));
      out_r[i] = sanitize_sample(static_cast<float>(mix_r));

      w_pos_ = (w_pos_ + 1u) & kBufMask;
    }

    // Smoothly latch block peaks for UI metering (UI reads & decays via 60fps ballistics)
    const float prev_al = peak_a_l_.load(std::memory_order_relaxed);
    const float prev_ar = peak_a_r_.load(std::memory_order_relaxed);
    const float prev_bl = peak_b_l_.load(std::memory_order_relaxed);
    const float prev_br = peak_b_r_.load(std::memory_order_relaxed);
    peak_a_l_.store(std::max(pk_a_l, prev_al * 0.85f), std::memory_order_relaxed);
    peak_a_r_.store(std::max(pk_a_r, prev_ar * 0.85f), std::memory_order_relaxed);
    peak_b_l_.store(std::max(pk_b_l, prev_bl * 0.85f), std::memory_order_relaxed);
    peak_b_r_.store(std::max(pk_b_r, prev_br * 0.85f), std::memory_order_relaxed);
  }

 private:
  // Unity-at-center balance/blend taper: at 50% both A and B are 1.0 (0 dB),
  // sweeping toward A smoothly fades B out, sweeping toward B smoothly fades A out.
  double blend_gain_a() const noexcept {
    const double t = std::clamp(blend_pct_ * 0.01, 0.0, 1.0);
    if (t <= 0.5) return 1.0;
    return std::sin((1.0 - t) * 3.14159265358979323846);
  }

  double blend_gain_b() const noexcept {
    const double t = std::clamp(blend_pct_ * 0.01, 0.0, 1.0);
    if (t >= 0.5) return 1.0;
    return std::sin(t * 3.14159265358979323846);
  }

  double target_gain_a() const noexcept {
    const bool audible = (!mute_a_) && (!solo_b_ || solo_a_);
    if (!audible || level_a_db_ <= -59.5) {
      return 0.0;
    }
    const double lin = db_to_linear(level_a_db_) * blend_gain_a();
    return phase_a_inv_ ? -lin : lin;
  }

  double target_gain_b() const noexcept {
    const bool audible = (!mute_b_) && (!solo_a_ || solo_b_);
    if (!audible || level_b_db_ <= -59.5) {
      return 0.0;
    }
    const double lin = db_to_linear(level_b_db_) * blend_gain_b();
    return phase_b_inv_ ? -lin : lin;
  }

  double target_delay_a_samples() const noexcept {
    const double max_d = static_cast<double>(kBufSize - 8u);
    const double total = static_cast<double>(pdc_a_samples()) + delay_a_ms_ * sample_rate_ * 0.001;
    return std::clamp(total, 0.0, max_d);
  }

  double target_delay_b_samples() const noexcept {
    const double max_d = static_cast<double>(kBufSize - 8u);
    const double total = static_cast<double>(pdc_b_samples()) + delay_b_ms_ * sample_rate_ * 0.001;
    return std::clamp(total, 0.0, max_d);
  }

  double read_delayed(const std::array<float, kBufSize>& buf, double delay_smp) const noexcept {
    if (delay_smp <= 1.0e-4) {
      return static_cast<double>(buf[w_pos_]);
    }
    const double rpos = static_cast<double>(w_pos_) - delay_smp;
    const double rfloor = std::floor(rpos);
    const double frac = rpos - rfloor;
    const size_t i0 = static_cast<size_t>(static_cast<int64_t>(rfloor)) & kBufMask;
    if (frac <= 1.0e-5) {
      return static_cast<double>(buf[i0]);
    }
    const size_t im1 = (i0 - 1u) & kBufMask;
    const size_t i1 = (i0 + 1u) & kBufMask;
    const size_t i2 = (i0 + 2u) & kBufMask;
    return hermite4(static_cast<double>(buf[im1]),
                    static_cast<double>(buf[i0]),
                    static_cast<double>(buf[i1]),
                    static_cast<double>(buf[i2]), frac);
  }

  // Unity-safe stereo panner: preserves stereo FX content when panning toward L or R
  // while maintaining exact 0 dB unity peak for mono-duplicated amp/cab signals.
  static void apply_stereo_pan(double in_l, double in_r, double pan,
                               double& out_l, double& out_r) noexcept {
    if (pan < 0.0) {
      const double t = -pan;
      out_l = (1.0 - 0.5 * t) * in_l + (0.5 * t) * in_r;
      out_r = (1.0 - t) * in_r;
    } else if (pan > 0.0) {
      const double t = pan;
      out_l = (1.0 - t) * in_l;
      out_r = (1.0 - 0.5 * t) * in_r + (0.5 * t) * in_l;
    } else {
      out_l = in_l;
      out_r = in_r;
    }
  }

  double sample_rate_ = 48000.0;
  double level_a_db_ = 0.0;
  double level_b_db_ = 0.0;
  double pan_a_ = -1.0;
  double pan_b_ = 1.0;
  double delay_a_ms_ = 0.0;
  double delay_b_ms_ = 0.0;
  bool phase_a_inv_ = false;
  bool phase_b_inv_ = false;
  bool mute_a_ = false;
  bool mute_b_ = false;
  bool solo_a_ = false;
  bool solo_b_ = false;
  bool mono_check_ = false;
  double blend_pct_ = 50.0;
  uint32_t lat_a_samples_ = 0u;
  uint32_t lat_b_samples_ = 0u;

  OnePoleSmoother gain_a_sm_;
  OnePoleSmoother gain_b_sm_;
  OnePoleSmoother pan_a_sm_;
  OnePoleSmoother pan_b_sm_;
  OnePoleSmoother delay_a_sm_;
  OnePoleSmoother delay_b_sm_;
  OnePoleSmoother mono_sm_;

  std::array<float, kBufSize> buf_a_l_{};
  std::array<float, kBufSize> buf_a_r_{};
  std::array<float, kBufSize> buf_b_l_{};
  std::array<float, kBufSize> buf_b_r_{};
  size_t w_pos_ = 0u;

  std::atomic<float> peak_a_l_{0.0f};
  std::atomic<float> peak_a_r_{0.0f};
  std::atomic<float> peak_b_l_{0.0f};
  std::atomic<float> peak_b_r_{0.0f};
};

}  // namespace rt_amp::dsp
