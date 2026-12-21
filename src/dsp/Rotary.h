#pragma once

#include "dsp/Biquad.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

namespace rt_amp::dsp {

// Zero-allocation stereo Rotary Speaker (Leslie 122 / Strymon Lex style).
// 0 = Classic 122 (warm wooden cabinet, rich tube preamp drive, 800 Hz xover)
// 1 = Bright Horn (crisp horn-forward Vibratone/Lex voicing, tighter lows, 680 Hz xover)
// 2 = Stereo Wide (wide quadrature mic placement, deeper 3D Doppler shimmer, 750 Hz xover)
class Rotary {
 public:
  void prepare(double sample_rate) {
    sample_rate_ = std::max(8000.0, sample_rate);
    const size_t min_smp = static_cast<size_t>(std::ceil(0.032 * sample_rate_)) + 32u;
    size_t cap = 1024u;
    while (cap < min_smp) {
      cap <<= 1u;
    }
    horn_buf_l_.assign(cap, 0.0);
    horn_buf_r_.assign(cap, 0.0);
    drum_buf_l_.assign(cap, 0.0);
    drum_buf_r_.assign(cap, 0.0);
    mask_ = cap - 1u;
    max_delay_smp_ = static_cast<double>(cap - 8u);

    enable_smoother_.set_tau(0.008, sample_rate_);
    speed_smoother_.set_tau(0.020, sample_rate_);
    drive_smoother_.set_tau(0.012, sample_rate_);
    horn_bal_smoother_.set_tau(0.010, sample_rate_);
    mix_smoother_.set_tau(0.008, sample_rate_);

    // Physical rotor inertia time constants (seconds).
    horn_atk_c_ = 1.0 - std::exp(-1.0 / std::max(1.0, 0.65 * sample_rate_));
    horn_rel_c_ = 1.0 - std::exp(-1.0 / std::max(1.0, 0.95 * sample_rate_));
    drum_atk_c_ = 1.0 - std::exp(-1.0 / std::max(1.0, 1.60 * sample_rate_));
    drum_rel_c_ = 1.0 - std::exp(-1.0 / std::max(1.0, 2.20 * sample_rate_));

    // DC blocker after asymmetric tube preamp drive (~12 Hz).
    dc_r_ = std::exp(-kTwoPi * 12.0 / sample_rate_);

    sleep_limit_smp_ = static_cast<uint32_t>(std::round(0.45 * sample_rate_));
    configured_mode_ = -1;
    update_mode_filters();
    snap_targets();
    reset();
  }

  void set_enabled(bool enabled) noexcept { enabled_ = enabled; }
  void set_mode(int mode) noexcept {
    const int m = std::clamp(mode, 0, 2);
    if (m != mode_) {
      mode_ = m;
      update_mode_filters();
    }
  }
  void set_speed_hz(double hz) noexcept { speed_hz_ = std::clamp(hz, 0.5, 10.0); }
  void set_drive_pct(double pct) noexcept { drive_pct_ = std::clamp(pct, 0.0, 100.0); }
  void set_horn_pct(double pct) noexcept { horn_pct_ = std::clamp(pct, 0.0, 100.0); }
  void set_mix_pct(double pct) noexcept { mix_pct_ = std::clamp(pct, 0.0, 100.0); }
  void set_fast(bool fast) noexcept { fast_ = fast; }
  void set_brake(bool brake) noexcept { brake_ = brake; }

  double current_horn_hz() const noexcept { return horn_hz_; }
  double current_drum_hz() const noexcept { return drum_hz_; }

  void snap_targets() noexcept {
    enable_smoother_.snap(enabled_ ? 1.0 : 0.0);
    speed_smoother_.snap(speed_hz_);
    drive_smoother_.snap(drive_pct_ * 0.01);
    horn_bal_smoother_.snap(horn_pct_ * 0.01);
    mix_smoother_.snap(mix_pct_ * 0.01);
    horn_hz_ = target_horn_hz(speed_hz_);
    drum_hz_ = target_drum_hz(speed_hz_);
  }

  void reset() noexcept {
    std::fill(horn_buf_l_.begin(), horn_buf_l_.end(), 0.0);
    std::fill(horn_buf_r_.begin(), horn_buf_r_.end(), 0.0);
    std::fill(drum_buf_l_.begin(), drum_buf_l_.end(), 0.0);
    std::fill(drum_buf_r_.begin(), drum_buf_r_.end(), 0.0);
    w_pos_ = 0;
    horn_ph_ = 0.0;
    drum_ph_ = 0.25;
    horn_hz_ = target_horn_hz(speed_hz_);
    drum_hz_ = target_drum_hz(speed_hz_);
    dc_x_l_ = dc_y_l_ = dc_x_r_ = dc_y_r_ = 0.0;
    lp_horn_l_ = lp_horn_r_ = 0.0;
    lp_drum_l_ = lp_drum_r_ = 0.0;
    reset_filters();
    sleep_counter_ = 0;
    sleeping_ = false;
    cleared_on_bypass_ = false;
  }

  void process(const float* in_l,
               const float* in_r,
               float* out_l,
               float* out_r,
               uint32_t nframes) noexcept {
    if (mask_ == 0 || nframes == 0) {
      return;
    }

    const double target_en = enabled_ ? 1.0 : 0.0;
    if (!enabled_ && enable_smoother_.settled(0.0)) {
      if (!cleared_on_bypass_) {
        clear_audio_state();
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

    if (sleeping_) {
      bool woke = false;
      for (uint32_t i = 0; i < nframes; ++i) {
        if (std::abs(in_l[i]) > static_cast<float>(kSleepThreshold) ||
            std::abs(in_r[i]) > static_cast<float>(kSleepThreshold)) {
          woke = true;
          break;
        }
      }
      if (!woke && enable_smoother_.settled(target_en)) {
        for (uint32_t i = 0; i < nframes; ++i) {
          out_l[i] = 0.0f;
          out_r[i] = 0.0f;
        }
        return;
      }
      sleeping_ = false;
      sleep_counter_ = 0;
    }

    // Mode-specific physical cabinet & stereo microphone parameters.
    const bool is_bright = (mode_ == 1);
    const bool is_wide = (mode_ == 2);

    const double mic_angle_rad = is_wide ? (kPi * 0.50) : (is_bright ? (kPi * 0.42) : (kPi * 0.34));
    const double horn_base_s = 0.0036;
    const double drum_base_s = 0.0046;
    // Physically authentic Leslie 122 rotor radii (~17 cm horn -> ~0.49 ms max Doppler).
    // Keeps Fast mode (~5.8-6.2 Hz) silky and musical (+/-25..40 ct) instead of cartoon pitch vibrato.
    const double horn_doppler_s = is_wide ? 0.00062 : (is_bright ? 0.00046 : 0.00042);
    const double drum_doppler_s = is_wide ? 0.00034 : (is_bright ? 0.00018 : 0.00024);
    const double horn_am_depth = is_wide ? 0.48 : (is_bright ? 0.54 : 0.46);
    const double drum_am_depth = is_wide ? 0.32 : (is_bright ? 0.22 : 0.28);
    const double horn_min_fc = is_bright ? 1950.0 : (is_wide ? 1650.0 : 1350.0);
    const double horn_max_fc = is_bright ? 11200.0 : (is_wide ? 9200.0 : 5800.0);
    const double drum_min_fc = is_bright ? 460.0 : 340.0;
    const double drum_max_fc = is_bright ? 1400.0 : 1100.0;
    const double pre_drive_scale = is_bright ? 3.8 : (is_wide ? 3.2 : 5.2);
    const double side_width = is_wide ? 1.56 : (is_bright ? 1.22 : 1.04);
    const double cab_refl_amt = is_wide ? 0.16 : (is_bright ? 0.09 : 0.22);
    const double r_tap1 = 0.0017 * sample_rate_;
    const double r_tap2 = 0.0029 * sample_rate_;
    const double r_tap3 = 0.0043 * sample_rate_;

    const double target_speed = speed_hz_;
    const double target_drive = drive_pct_ * 0.01;
    const double target_horn_bal = horn_pct_ * 0.01;
    const double target_mix = mix_pct_ * 0.01;

    uint32_t quiet_run = sleep_counter_;

    for (uint32_t i = 0; i < nframes; ++i) {
      const double en = enable_smoother_.next(target_en);
      const double speed = speed_smoother_.next(target_speed);
      const double drive = drive_smoother_.next(target_drive);
      const double horn_bal = horn_bal_smoother_.next(target_horn_bal);
      const double mix = mix_smoother_.next(target_mix);

      const double horn_tgt = target_horn_hz(speed);
      const double drum_tgt = target_drum_hz(speed);
      const double horn_ic = (horn_tgt > horn_hz_) ? horn_atk_c_ : horn_rel_c_;
      const double drum_ic = (drum_tgt > drum_hz_) ? drum_atk_c_ : drum_rel_c_;
      horn_hz_ += horn_ic * (horn_tgt - horn_hz_);
      drum_hz_ += drum_ic * (drum_tgt - drum_hz_);

      horn_ph_ += horn_hz_ / sample_rate_;
      if (horn_ph_ >= 1.0) horn_ph_ -= 1.0;
      drum_ph_ += drum_hz_ / sample_rate_;
      if (drum_ph_ >= 1.0) drum_ph_ -= 1.0;

      const double raw_l = static_cast<double>(sanitize_sample(in_l[i]));
      const double raw_r = static_cast<double>(sanitize_sample(in_r[i]));

      // 1. Leslie 122 tube preamp drive (warm asymmetric soft-clipping + DC block).
      double drv_l = raw_l;
      double drv_r = raw_r;
      if (is_bright) {
        drv_l = pre_hp_l_.process(drv_l, pre_hp_c_);
        drv_r = pre_hp_r_.process(drv_r, pre_hp_c_);
      }
      if (drive > 1.0e-4) {
        const double k = 1.0 + pre_drive_scale * std::pow(drive, 1.35);
        const double asym = 0.14 * drive;
        const double comp = 1.0 / std::sqrt(1.0 + 0.52 * (k - 1.0));
        const double bias_off = std::tanh(asym);
        const double sl = (std::tanh(drv_l * k + asym) - bias_off) * comp;
        const double sr = (std::tanh(drv_r * k + asym) - bias_off) * comp;
        // 1-pole DC blocker
        dc_y_l_ = sl - dc_x_l_ + dc_r_ * dc_y_l_;
        dc_x_l_ = sl;
        dc_y_r_ = sr - dc_x_r_ + dc_r_ * dc_y_r_;
        dc_x_r_ = sr;
        drv_l = dc_y_l_;
        drv_r = dc_y_r_;
      }

      // 2. 2-way Linkwitz-Riley (LR4) crossover splitting Horn (highs) and Drum (lows).
      const double lo_l = xo_lp2_l_.process(xo_lp1_l_.process(drv_l + kAntiDenorm, xo_lp_c_), xo_lp_c_);
      const double hi_l = xo_hp2_l_.process(xo_hp1_l_.process(drv_l + kAntiDenorm, xo_hp_c_), xo_hp_c_);
      const double lo_r = xo_lp2_r_.process(xo_lp1_r_.process(drv_r + kAntiDenorm, xo_lp_c_), xo_lp_c_);
      const double hi_r = xo_hp2_r_.process(xo_hp1_r_.process(drv_r + kAntiDenorm, xo_hp_c_), xo_hp_c_);

      horn_buf_l_[w_pos_] = hi_l;
      horn_buf_r_[w_pos_] = hi_r;
      drum_buf_l_[w_pos_] = lo_l;
      drum_buf_r_[w_pos_] = lo_r;

      // 3. Stereo Doppler + directional mic angles.
      const double h_ang = kTwoPi * horn_ph_;
      const double d_ang = kTwoPi * drum_ph_;

      // Horn moves toward L mic when cos(h_ang - mic_angle) peaks -> shorter delay & brighter.
      const double h_cos_l = std::cos(h_ang - mic_angle_rad);
      const double h_cos_r = std::cos(h_ang + mic_angle_rad);
      const double d_cos_l = std::cos(d_ang - mic_angle_rad * 0.85);
      const double d_cos_r = std::cos(d_ang + mic_angle_rad * 0.85);

      const double h_del_l = (horn_base_s - horn_doppler_s * h_cos_l) * sample_rate_;
      const double h_del_r = (horn_base_s - horn_doppler_s * h_cos_r) * sample_rate_;
      const double d_del_l = (drum_base_s - drum_doppler_s * d_cos_l) * sample_rate_;
      const double d_del_r = (drum_base_s - drum_doppler_s * d_cos_r) * sample_rate_;

      double h_wet_l = read_frac(horn_buf_l_, h_del_l);
      double h_wet_r = read_frac(horn_buf_r_, h_del_r);
      double d_wet_l = read_frac(drum_buf_l_, d_del_l);
      double d_wet_r = read_frac(drum_buf_r_, d_del_r);

      // Subtle wooden Leslie cabinet early reflections (3 short micro-taps, opposite-wall cross-scatter)
      if (cab_refl_amt > 0.0) {
        const double h_er_l = 0.55 * read_frac(horn_buf_r_, h_del_r + r_tap1) -
                              0.32 * read_frac(horn_buf_l_, h_del_l + r_tap2) +
                              0.20 * read_frac(horn_buf_r_, h_del_r + r_tap3);
        const double h_er_r = 0.55 * read_frac(horn_buf_l_, h_del_l + r_tap1 * 1.08) -
                              0.32 * read_frac(horn_buf_r_, h_del_r + r_tap2 * 1.05) +
                              0.20 * read_frac(horn_buf_l_, h_del_l + r_tap3 * 0.96);
        const double d_er_l = 0.40 * read_frac(drum_buf_r_, d_del_r + r_tap2);
        const double d_er_r = 0.40 * read_frac(drum_buf_l_, d_del_l + r_tap2 * 1.07);
        h_wet_l += cab_refl_amt * h_er_l;
        h_wet_r += cab_refl_amt * h_er_r;
        d_wet_l += (cab_refl_amt * 0.65) * d_er_l;
        d_wet_r += (cab_refl_amt * 0.65) * d_er_r;
      }

      // Directional off-axis tone (1-pole LPF) and amplitude sweep.
      const double h_dir_l = 0.5 + 0.5 * h_cos_l;
      const double h_dir_r = 0.5 + 0.5 * h_cos_r;
      const double d_dir_l = 0.5 + 0.5 * d_cos_l;
      const double d_dir_r = 0.5 + 0.5 * d_cos_r;

      const double h_fc_l = horn_min_fc + (horn_max_fc - horn_min_fc) * h_dir_l;
      const double h_fc_r = horn_min_fc + (horn_max_fc - horn_min_fc) * h_dir_r;
      const double d_fc_l = drum_min_fc + (drum_max_fc - drum_min_fc) * d_dir_l;
      const double d_fc_r = drum_min_fc + (drum_max_fc - drum_min_fc) * d_dir_r;

      lp_horn_l_ += lp_coeff(h_fc_l) * (h_wet_l - lp_horn_l_);
      lp_horn_r_ += lp_coeff(h_fc_r) * (h_wet_r - lp_horn_r_);
      lp_drum_l_ += lp_coeff(d_fc_l) * (d_wet_l - lp_drum_l_);
      lp_drum_r_ += lp_coeff(d_fc_r) * (d_wet_r - lp_drum_r_);

      const double h_amp_l = (1.0 - horn_am_depth) + horn_am_depth * h_dir_l;
      const double h_amp_r = (1.0 - horn_am_depth) + horn_am_depth * h_dir_r;
      const double d_amp_l = (1.0 - drum_am_depth) + drum_am_depth * d_dir_l;
      const double d_amp_r = (1.0 - drum_am_depth) + drum_am_depth * d_dir_r;

      h_wet_l = lp_horn_l_ * h_amp_l;
      h_wet_r = lp_horn_r_ * h_amp_r;
      d_wet_l = lp_drum_l_ * d_amp_l;
      d_wet_r = lp_drum_r_ * d_amp_r;

      // Cross-balance drum & horn (50% = balanced ~1.0x both).
      const double horn_g = 1.41421356 * std::sin(kHalfPi * horn_bal);
      const double drum_g = 1.41421356 * std::cos(kHalfPi * horn_bal);
      const double norm_comp = 1.18;  // compensates off-axis AM dip for unity perceived loudness
      double wet_l = (h_wet_l * horn_g + d_wet_l * drum_g) * norm_comp;
      double wet_r = (h_wet_r * horn_g + d_wet_r * drum_g) * norm_comp;

      // 4. Mode cabinet voicing filter.
      wet_l = cab_eq_l_.process(wet_l, cab_eq_c_);
      wet_r = cab_eq_r_.process(wet_r, cab_eq_c_);
      wet_l = cab_lp_l_.process(wet_l, cab_lp_c_);
      wet_r = cab_lp_r_.process(wet_r, cab_lp_c_);

      // Stereo image scaling for Stereo Wide mode.
      const double mid = 0.5 * (wet_l + wet_r);
      const double side = 0.5 * (wet_l - wet_r) * side_width;
      wet_l = mid + side;
      wet_r = mid - side;

      w_pos_ = (w_pos_ + 1u) & mask_;

      const double wet_amt = en * mix;
      const double ol = raw_l * (1.0 - wet_amt) + wet_l * wet_amt;
      const double or_ = raw_r * (1.0 - wet_amt) + wet_r * wet_amt;
      out_l[i] = static_cast<float>(sanitize_double(ol));
      out_r[i] = static_cast<float>(sanitize_double(or_));

      if (std::abs(raw_l) < kSleepThreshold && std::abs(raw_r) < kSleepThreshold &&
          std::abs(ol) < kSleepThreshold && std::abs(or_) < kSleepThreshold) {
        if (++quiet_run >= sleep_limit_smp_) {
          sleeping_ = true;
        }
      } else {
        quiet_run = 0;
      }
    }
    sleep_counter_ = quiet_run;
  }

 private:
  double target_horn_hz(double speed_hz) const noexcept {
    if (brake_) return 0.0;
    return fast_ ? speed_hz : (speed_hz * 0.15);
  }

  double target_drum_hz(double speed_hz) const noexcept {
    if (brake_) return 0.0;
    // Authentic Leslie 122 drum-to-horn ratio (~0.86 fast, ~0.80 slow).
    return fast_ ? (speed_hz * 0.86) : (speed_hz * 0.12);
  }

  double lp_coeff(double fc_hz) const noexcept {
    const double fc = std::clamp(fc_hz, 60.0, sample_rate_ * 0.44);
    return 1.0 - std::exp(-kTwoPi * fc / sample_rate_);
  }

  void update_mode_filters() noexcept {
    if (configured_mode_ == mode_) return;
    configured_mode_ = mode_;
    const double xo_hz = (mode_ == 1) ? 680.0 : ((mode_ == 2) ? 750.0 : 800.0);
    xo_lp_c_ = BiquadCoeffs::make_lp2(sample_rate_, xo_hz, 0.70710678);
    xo_hp_c_ = BiquadCoeffs::make_hp2(sample_rate_, xo_hz, 0.70710678);
    pre_hp_c_ = BiquadCoeffs::make_hp2(sample_rate_, 95.0, 0.70710678);
    if (mode_ == 0) {
      // Classic 122: warm wooden cabinet, rich horn midrange body, smooth vintage top.
      cab_eq_c_ = BiquadCoeffs::make_peak(sample_rate_, 1050.0, 0.85, 2.2);
      cab_lp_c_ = BiquadCoeffs::make_lp2(sample_rate_, 5400.0, 0.65);
    } else if (mode_ == 1) {
      // Bright Horn: crisp Vibratone/Lex presence & airy top end.
      cab_eq_c_ = BiquadCoeffs::make_peak(sample_rate_, 2600.0, 0.85, 3.2);
      cab_lp_c_ = BiquadCoeffs::make_lp2(sample_rate_, 11800.0, 0.7071);
    } else {
      // Stereo Wide: silky shimmering high shelf for ambient cleans.
      cab_eq_c_ = BiquadCoeffs::make_highshelf(sample_rate_, 4000.0, 0.7071, 2.2);
      cab_lp_c_ = BiquadCoeffs::make_lp2(sample_rate_, 10800.0, 0.65);
    }
  }

  void reset_filters() noexcept {
    pre_hp_l_.reset();
    pre_hp_r_.reset();
    xo_lp1_l_.reset();
    xo_lp2_l_.reset();
    xo_hp1_l_.reset();
    xo_hp2_l_.reset();
    xo_lp1_r_.reset();
    xo_lp2_r_.reset();
    xo_hp1_r_.reset();
    xo_hp2_r_.reset();
    cab_eq_l_.reset();
    cab_eq_r_.reset();
    cab_lp_l_.reset();
    cab_lp_r_.reset();
  }

  void clear_audio_state() noexcept {
    std::fill(horn_buf_l_.begin(), horn_buf_l_.end(), 0.0);
    std::fill(horn_buf_r_.begin(), horn_buf_r_.end(), 0.0);
    std::fill(drum_buf_l_.begin(), drum_buf_l_.end(), 0.0);
    std::fill(drum_buf_r_.begin(), drum_buf_r_.end(), 0.0);
    dc_x_l_ = dc_y_l_ = dc_x_r_ = dc_y_r_ = 0.0;
    lp_horn_l_ = lp_horn_r_ = 0.0;
    lp_drum_l_ = lp_drum_r_ = 0.0;
    reset_filters();
    sleep_counter_ = 0;
    sleeping_ = false;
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
  int mode_ = 0;
  int configured_mode_ = -1;
  double speed_hz_ = 5.8;
  double drive_pct_ = 22.0;
  double horn_pct_ = 55.0;
  double mix_pct_ = 85.0;
  bool fast_ = false;
  bool brake_ = false;

  OnePoleSmoother enable_smoother_;
  OnePoleSmoother speed_smoother_;
  OnePoleSmoother drive_smoother_;
  OnePoleSmoother horn_bal_smoother_;
  OnePoleSmoother mix_smoother_;

  std::vector<double> horn_buf_l_;
  std::vector<double> horn_buf_r_;
  std::vector<double> drum_buf_l_;
  std::vector<double> drum_buf_r_;
  size_t mask_ = 0;
  size_t w_pos_ = 0;
  double max_delay_smp_ = 1024.0;

  double horn_ph_ = 0.0;
  double drum_ph_ = 0.25;
  double horn_hz_ = 0.87;
  double drum_hz_ = 0.70;
  double horn_atk_c_ = 0.0001;
  double horn_rel_c_ = 0.00005;
  double drum_atk_c_ = 0.00005;
  double drum_rel_c_ = 0.00002;

  double dc_r_ = 0.998;
  double dc_x_l_ = 0.0;
  double dc_y_l_ = 0.0;
  double dc_x_r_ = 0.0;
  double dc_y_r_ = 0.0;

  double lp_horn_l_ = 0.0;
  double lp_horn_r_ = 0.0;
  double lp_drum_l_ = 0.0;
  double lp_drum_r_ = 0.0;

  BiquadCoeffs xo_lp_c_{};
  BiquadCoeffs xo_hp_c_{};
  BiquadCoeffs pre_hp_c_{};
  BiquadCoeffs cab_eq_c_{};
  BiquadCoeffs cab_lp_c_{};

  BiquadState pre_hp_l_{};
  BiquadState pre_hp_r_{};
  BiquadState xo_lp1_l_{};
  BiquadState xo_lp2_l_{};
  BiquadState xo_hp1_l_{};
  BiquadState xo_hp2_l_{};
  BiquadState xo_lp1_r_{};
  BiquadState xo_lp2_r_{};
  BiquadState xo_hp1_r_{};
  BiquadState xo_hp2_r_{};
  BiquadState cab_eq_l_{};
  BiquadState cab_eq_r_{};
  BiquadState cab_lp_l_{};
  BiquadState cab_lp_r_{};

  uint32_t sleep_limit_smp_ = 21600;
  uint32_t sleep_counter_ = 0;
  bool sleeping_ = false;
  bool cleared_on_bypass_ = false;
};

}  // namespace rt_amp::dsp
