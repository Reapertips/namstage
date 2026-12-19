#pragma once

#include "dsp/Biquad.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

namespace rt_amp::dsp {

// Zero-latency, zero-allocation 1/2/3-band stereo saturator & waveshaper.
// Uses 4th-order Linkwitz-Riley (cascaded 2nd-order Butterworth) crossover filters,
// 9 standard transfer functions, DC-gated asymmetric bias, and a stereo-linked
// peak-guarded Safe Mode drive limiter.
class MultibandDrive {
 public:
  static constexpr size_t kMaxBands = 3;
  static constexpr size_t kAnalyzerFftSize = 1024;

  void set_analyzer_enabled(bool on) noexcept {
    analyzer_enabled_.store(on, std::memory_order_relaxed);
  }
  bool is_analyzer_enabled() const noexcept {
    return analyzer_enabled_.load(std::memory_order_relaxed);
  }
  bool copy_analyzer_samples(float* dst_1024, double& out_sr) const noexcept {
    if (!dst_1024 || !analyzer_enabled_.load(std::memory_order_relaxed)) {
      return false;
    }
    const uint32_t wp = analyzer_write_pos_.load(std::memory_order_acquire);
    for (size_t i = 0; i < kAnalyzerFftSize; ++i) {
      const uint32_t idx = (wp + static_cast<uint32_t>(i)) &
                           static_cast<uint32_t>(kAnalyzerFftSize - 1u);
      dst_1024[i] = analyzer_ring_[idx];
    }
    out_sr = sample_rate_;
    return true;
  }

  enum class ShaperMode : int {
    kArctan = 0,
    kExp = 1,
    kTanh = 2,
    kCubic = 3,
    kHardClip = 4,
    kSoftKnee = 5,
    kSinFold = 6,
    kLinFold = 7,
    kLimitClip = 8,
    kCount = 9,
  };

  void prepare(double sample_rate) noexcept {
    sample_rate_ = std::max(8000.0, sample_rate);
    enable_smoother_.set_tau(0.005, sample_rate_);
    master_out_smoother_.set_tau(0.005, sample_rate_);
    master_mix_smoother_.set_tau(0.005, sample_rate_);

    safe_window_samples_ = std::max<uint32_t>(64u, static_cast<uint32_t>(std::floor(0.005 * sample_rate_)));
    safe_ramp_samples_ = std::max(1.0, std::floor(0.050 * sample_rate_));
    bias_ramp_samples_ = std::max(1.0, std::floor(0.001 * sample_rate_));

    update_crossovers();
    snap_targets();
    reset();
  }

  void set_enabled(bool enabled) noexcept { enabled_ = enabled; }
  void set_num_bands(int bands) noexcept { num_bands_ = std::clamp(bands, 1, 3); }

  void set_xover1_hz(double hz) noexcept {
    const double clamped = std::clamp(hz, 20.0, 16000.0);
    if (std::abs(clamped - xover1_hz_) > 1.0e-4) {
      xover1_hz_ = clamped;
      xover_dirty_ = true;
    }
  }

  void set_xover2_hz(double hz) noexcept {
    const double clamped = std::clamp(hz, 20.0, 16000.0);
    if (std::abs(clamped - xover2_hz_) > 1.0e-4) {
      xover2_hz_ = clamped;
      xover_dirty_ = true;
    }
  }

  void set_band_drive(size_t band, double drive_pct) noexcept {
    if (band >= kMaxBands) return;
    const double clamped = std::clamp(drive_pct, 0.0, 100.0);
    auto& b = bands_[band];
    if (std::abs(clamped - b.drive_pct) > 1.0e-6) {
      b.drive_pct = clamped;
      b.drive_exp = clamped * 0.065;
      b.drive_gain = std::exp2(b.drive_exp);
      b.drive_dirty = true;
    }
  }

  void set_band_mode(size_t band, int mode) noexcept {
    if (band >= kMaxBands) return;
    bands_[band].mode = std::clamp(mode, 0, static_cast<int>(ShaperMode::kCount) - 1);
  }

  void set_band_bias(size_t band, double bias) noexcept {
    if (band >= kMaxBands) return;
    bands_[band].bias = std::clamp(bias, -1.0, 1.0);
  }

  void set_band_output_db(size_t band, double db) noexcept {
    if (band >= kMaxBands) return;
    const double clamped = std::clamp(db, -24.0, 24.0);
    auto& b = bands_[band];
    if (std::abs(clamped - b.out_db) > 1.0e-6) {
      b.out_db = clamped;
      b.out_gain = db_to_linear(clamped);
    }
  }

  void set_band_mix_pct(size_t band, double mix_pct) noexcept {
    if (band >= kMaxBands) return;
    bands_[band].mix = std::clamp(mix_pct, 0.0, 100.0) * 0.01;
  }

  void set_safe_mode(bool safe) noexcept { safe_mode_ = safe; }
  void set_master_output_db(double db) noexcept { master_out_db_ = std::clamp(db, -24.0, 24.0); }
  void set_master_mix_pct(double pct) noexcept { master_mix_pct_ = std::clamp(pct, 0.0, 100.0); }

  void snap_targets() noexcept {
    enable_smoother_.snap(enabled_ ? 1.0 : 0.0);
    master_out_smoother_.snap(db_to_linear(master_out_db_));
    master_mix_smoother_.snap(master_mix_pct_ * 0.01);
    if (xover_dirty_) {
      update_crossovers();
    }
    for (auto& b : bands_) {
      b.cur_drive = b.drive_gain;
      b.tgt_drive = b.drive_gain;
      b.drive_step = 0.0;
      b.cur_bias = b.bias;
      b.drive_dirty = false;
    }
  }

  void reset() noexcept {
    lr_low_.reset();
    lr_hp1_.reset();
    lr_mid_lp_.reset();
    lr_high_.reset();
    for (auto& b : bands_) {
      b.window_peak = 0.0;
      b.window_count = 0u;
      b.cur_drive = b.drive_gain;
      b.tgt_drive = b.drive_gain;
      b.drive_step = 0.0;
      b.cur_bias = b.bias;
      b.drive_dirty = false;
    }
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
      push_analyzer_block(out_l, out_r, nframes);
      return;
    }
    cleared_on_bypass_ = false;

    if (xover_dirty_) {
      update_crossovers();
    }

    const double tgt_master_out = db_to_linear(master_out_db_);
    const double tgt_master_mix = master_mix_pct_ * 0.01;

    for (uint32_t i = 0; i < nframes; ++i) {
      const double dry_l = static_cast<double>(sanitize_sample(in_l[i]));
      const double dry_r = static_cast<double>(sanitize_sample(in_r[i]));

      const double en = enable_smoother_.next(target_en);
      const double m_out = master_out_smoother_.next(tgt_master_out);
      const double m_mix = master_mix_smoother_.next(tgt_master_mix);

      double wet_l = 0.0;
      double wet_r = 0.0;

      if (num_bands_ == 1) {
        process_band(bands_[0], dry_l, dry_r, wet_l, wet_r);
      } else if (num_bands_ == 2) {
        double lo_l = 0.0, lo_r = 0.0;
        double hi_l = 0.0, hi_r = 0.0;
        lr_low_.process_stereo(dry_l, dry_r, lo_l, lo_r);
        lr_hp1_.process_stereo(dry_l, dry_r, hi_l, hi_r);

        double b0_l = 0.0, b0_r = 0.0;
        double b1_l = 0.0, b1_r = 0.0;
        process_band(bands_[0], lo_l, lo_r, b0_l, b0_r);
        process_band(bands_[1], hi_l, hi_r, b1_l, b1_r);
        wet_l = b0_l + b1_l;
        wet_r = b0_r + b1_r;
      } else {
        double lo_l = 0.0, lo_r = 0.0;
        double hp1_l = 0.0, hp1_r = 0.0;
        double mid_l = 0.0, mid_r = 0.0;
        double hi_l = 0.0, hi_r = 0.0;
        lr_low_.process_stereo(dry_l, dry_r, lo_l, lo_r);
        lr_hp1_.process_stereo(dry_l, dry_r, hp1_l, hp1_r);
        lr_mid_lp_.process_stereo(hp1_l, hp1_r, mid_l, mid_r);
        lr_high_.process_stereo(dry_l, dry_r, hi_l, hi_r);

        double b0_l = 0.0, b0_r = 0.0;
        double b1_l = 0.0, b1_r = 0.0;
        double b2_l = 0.0, b2_r = 0.0;
        process_band(bands_[0], lo_l, lo_r, b0_l, b0_r);
        process_band(bands_[1], mid_l, mid_r, b1_l, b1_r);
        process_band(bands_[2], hi_l, hi_r, b2_l, b2_r);
        wet_l = b0_l + b1_l + b2_l;
        wet_r = b0_r + b1_r + b2_r;
      }

      wet_l *= m_out;
      wet_r *= m_out;

      const double mixed_l = dry_l + m_mix * (wet_l - dry_l);
      const double mixed_r = dry_r + m_mix * (wet_r - dry_r);

      const double y_l = dry_l + en * (mixed_l - dry_l);
      const double y_r = dry_r + en * (mixed_r - dry_r);
      out_l[i] = sanitize_sample(static_cast<float>(y_l));
      out_r[i] = sanitize_sample(static_cast<float>(y_r));
    }

    lr_low_.flush_denormals();
    lr_hp1_.flush_denormals();
    lr_mid_lp_.flush_denormals();
    lr_high_.flush_denormals();
    push_analyzer_block(out_l, out_r, nframes);
  }

 private:
  struct Lr4StereoFilter {
    BiquadCoeffs c{};
    BiquadState l1{};
    BiquadState l2{};
    BiquadState r1{};
    BiquadState r2{};

    void set_lowpass(double sr, double freq_hz) noexcept {
      const double clamped = std::clamp(freq_hz, 20.0, sr * 0.45);
      c = BiquadCoeffs::make_lp2(sr, clamped, 1.0 / kSqrt2);
    }

    void set_highpass(double sr, double freq_hz) noexcept {
      const double clamped = std::clamp(freq_hz, 20.0, sr * 0.45);
      c = BiquadCoeffs::make_hp2(sr, clamped, 1.0 / kSqrt2);
    }

    void reset() noexcept {
      l1.reset();
      l2.reset();
      r1.reset();
      r2.reset();
    }

    void process_stereo(double in_l, double in_r, double& out_l, double& out_r) noexcept {
      out_l = l2.process(l1.process(in_l, c), c);
      out_r = r2.process(r1.process(in_r, c), c);
    }

    void flush_denormals() noexcept {
      auto flush = [](BiquadState& st) noexcept {
        if (std::abs(st.z1) < 1.0e-25) st.z1 = 0.0;
        if (std::abs(st.z2) < 1.0e-25) st.z2 = 0.0;
      };
      flush(l1);
      flush(l2);
      flush(r1);
      flush(r2);
    }
  };

  struct BandState {
    double drive_pct = 0.0;
    double drive_exp = 0.0;
    double drive_gain = 1.0;
    int mode = 0;
    double bias = 0.0;
    double out_db = 0.0;
    double out_gain = 1.0;
    double mix = 1.0;

    // Runtime state for peak-guarded Safe Mode and DC-gated bias
    double window_peak = 0.0;
    uint32_t window_count = 0u;
    double cur_drive = 1.0;
    double tgt_drive = 1.0;
    double drive_step = 0.0;
    double cur_bias = 0.0;
    bool drive_dirty = false;
  };

  static inline double apply_shaper(double x, int mode) noexcept {
    switch (static_cast<ShaperMode>(mode)) {
      case ShaperMode::kArctan:
        return 0.5 * std::atan(x);
      case ShaperMode::kExp:
        return (x >= 0.0) ? (1.0 - std::exp(-x)) : (-1.0 + std::exp(x));
      case ShaperMode::kTanh:
        return std::tanh(std::clamp(x, -20.0, 20.0));
      case ShaperMode::kCubic: {
        if (x >= 1.0) return 1.0;
        if (x <= -1.0) return -1.0;
        return 1.5 * (x - (x * x * x) * (1.0 / 3.0));
      }
      case ShaperMode::kHardClip:
        return std::clamp(x, -1.0, 1.0);
      case ShaperMode::kSoftKnee: {
        const double s = x * 1.1;
        if (s >= 1.1) return 1.0;
        if (s <= -1.1) return -1.0;
        if (s > 0.9) return -2.5 * s * s + 5.5 * s - 2.025;
        if (s < -0.9) return 2.5 * s * s + 5.5 * s + 2.025;
        return s;
      }
      case ShaperMode::kSinFold:
        return std::sin(x);
      case ShaperMode::kLinFold: {
        if (x <= 1.0 && x >= -1.0) return x;
        const double wrapped = (x - 1.0) - 4.0 * std::floor((x - 1.0) * 0.25);
        return std::abs(std::abs(wrapped) - 2.0) - 1.0;
      }
      case ShaperMode::kLimitClip:
        return std::clamp(x, -0.1, 0.1);
      default:
        return 0.5 * std::atan(x);
    }
  }

  void process_band(BandState& b,
                    double in_l,
                    double in_r,
                    double& out_l,
                    double& out_r) const noexcept {
    if (b.drive_dirty) {
      b.tgt_drive = b.drive_gain;
      b.drive_step = (b.tgt_drive - b.cur_drive) / safe_ramp_samples_;
      b.drive_dirty = false;
    }

    const double pk = std::max(std::abs(in_l), std::abs(in_r));
    if (pk > b.window_peak) {
      b.window_peak = pk;
    }
    ++b.window_count;

    if (b.window_count >= safe_window_samples_) {
      const bool over_ceiling = safe_mode_ && (b.window_peak * b.drive_gain > 2.0);
      b.tgt_drive = over_ceiling ? (2.0 / b.window_peak + 0.1 * b.drive_exp) : b.drive_gain;
      b.drive_step = (b.tgt_drive - b.cur_drive) / safe_ramp_samples_;
      b.window_peak = 0.0;
      b.window_count = 0u;
    }

    // Immediate guard against sudden transients exceeding the pre-shaper ceiling
    if (safe_mode_ && pk * b.cur_drive > 2.0) {
      const double safe_drv = 2.0 / pk + 0.1 * b.drive_exp;
      if (safe_drv < b.tgt_drive) {
        b.tgt_drive = safe_drv;
        b.drive_step = (b.tgt_drive - b.cur_drive) / safe_ramp_samples_;
      }
    }

    if (std::abs(b.tgt_drive - b.cur_drive) > std::abs(b.drive_step)) {
      b.cur_drive += b.drive_step;
    } else {
      b.cur_drive = b.tgt_drive;
    }

    // DC-gated bias: smoothly gates to zero on silence so no DC leaks out
    const double tgt_bias = (pk < 1.0e-5) ? 0.0 : b.bias;
    const double bias_step = (tgt_bias - b.cur_bias) / bias_ramp_samples_;
    if (std::abs(tgt_bias - b.cur_bias) > std::abs(bias_step)) {
      b.cur_bias += bias_step;
    } else {
      b.cur_bias = tgt_bias;
    }

    const double w_l = (apply_shaper(in_l * b.cur_drive + b.cur_bias, b.mode) - b.cur_bias) * b.out_gain;
    const double w_r = (apply_shaper(in_r * b.cur_drive + b.cur_bias, b.mode) - b.cur_bias) * b.out_gain;

    out_l = in_l + b.mix * (w_l - in_l);
    out_r = in_r + b.mix * (w_r - in_r);
  }

  void update_crossovers() noexcept {
    const double f1 = std::clamp(xover1_hz_, 20.0, sample_rate_ * 0.45);
    const double f2 = std::clamp(std::max(xover2_hz_, f1 + 10.0), 20.0, sample_rate_ * 0.45);
    lr_low_.set_lowpass(sample_rate_, f1);
    lr_hp1_.set_highpass(sample_rate_, f1);
    lr_mid_lp_.set_lowpass(sample_rate_, f2);
    lr_high_.set_highpass(sample_rate_, f2);
    xover_dirty_ = false;
  }

  double sample_rate_ = 48000.0;
  bool enabled_ = true;
  bool cleared_on_bypass_ = false;
  bool xover_dirty_ = true;

  int num_bands_ = 3;
  double xover1_hz_ = 145.0;
  double xover2_hz_ = 904.0;
  bool safe_mode_ = true;
  double master_out_db_ = 0.0;
  double master_mix_pct_ = 100.0;

  uint32_t safe_window_samples_ = 240u;
  double safe_ramp_samples_ = 2400.0;
  double bias_ramp_samples_ = 48.0;

  Lr4StereoFilter lr_low_{};
  Lr4StereoFilter lr_hp1_{};
  Lr4StereoFilter lr_mid_lp_{};
  Lr4StereoFilter lr_high_{};

  void push_analyzer_block(const float* l, const float* r, uint32_t nframes) noexcept {
    if (!analyzer_enabled_.load(std::memory_order_relaxed)) {
      return;
    }
    uint32_t wp = analyzer_write_pos_.load(std::memory_order_relaxed);
    constexpr uint32_t kMask = static_cast<uint32_t>(kAnalyzerFftSize - 1u);
    for (uint32_t i = 0; i < nframes; ++i) {
      analyzer_ring_[wp] = 0.5f * (l[i] + r[i]);
      wp = (wp + 1u) & kMask;
    }
    analyzer_write_pos_.store(wp, std::memory_order_release);
  }

  std::atomic<bool> analyzer_enabled_{false};
  std::atomic<uint32_t> analyzer_write_pos_{0u};
  std::array<float, kAnalyzerFftSize> analyzer_ring_{};

  std::array<BandState, kMaxBands> bands_{};

  OnePoleSmoother enable_smoother_{};
  OnePoleSmoother master_out_smoother_{};
  OnePoleSmoother master_mix_smoother_{};
};

}  // namespace rt_amp::dsp
