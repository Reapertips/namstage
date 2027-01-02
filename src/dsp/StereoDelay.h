#pragma once

#include "dsp/Biquad.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

namespace rt_amp::dsp {

// Zero-allocation stereo / ping-pong delay with 14 host BPM tempo sync divisions
// and 5 distinct physical delay modes: Digital, Tape (wow+flutter+head bump+saturation),
// Analog BBD, Dual Tap (1.0x L / 0.75x R), and Reverse (-1.0x).
class StereoDelay {
 public:
  void prepare(double sample_rate) {
    sample_rate_ = std::max(8000.0, sample_rate);

    const size_t min_samples = static_cast<size_t>(std::ceil(4.5 * sample_rate_)) + 64u;
    size_t cap = 4096u;
    while (cap < min_samples) {
      cap <<= 1u;
    }
    buf_l_.assign(cap, 0.0);
    buf_r_.assign(cap, 0.0);
    mask_ = cap - 1u;
    max_delay_samples_ = static_cast<double>(cap - 8u);

    enable_smoother_.set_tau(0.008, sample_rate_);
    mix_smoother_.set_tau(0.008, sample_rate_);
    time_smoother_.set_tau(0.025, sample_rate_);
    time_r_smoother_.set_tau(0.025, sample_rate_);
    fb_smoother_.set_tau(0.008, sample_rate_);
    pp_smoother_.set_tau(0.010, sample_rate_);
    mod_smoother_.set_tau(0.015, sample_rate_);
    hp_c_smoother_.set_tau(0.010, sample_rate_);
    lp_c_smoother_.set_tau(0.010, sample_rate_);

    fb_hp_c_ = std::exp(-kTwoPi * std::min(70.0, sample_rate_ * 0.40) / sample_rate_);
    fb_hp_1mc_ = 1.0 - fb_hp_c_;
    dc_out_l_.set_cutoff(sample_rate_, 15.0);
    dc_out_r_.set_cutoff(sample_rate_, 15.0);
    duck_atk_c_ = 1.0 - std::exp(-1.0 / std::max(1.0, 0.006 * sample_rate_));
    duck_rel_c_ = 1.0 - std::exp(-1.0 / std::max(1.0, 0.110 * sample_rate_));
    dual_air_c_ = BiquadCoeffs::make_highshelf(sample_rate_, 2400.0, 0.7071, 1.8);

    update_mode_filters();
    sleep_hold_ = static_cast<uint32_t>(std::max(64.0, std::floor(3.0 * sample_rate_)));

    snap_targets();
    reset();
  }

  void set_enabled(bool enabled) noexcept { enabled_ = enabled; }
  void set_trails(bool trails) noexcept { trails_ = trails; }
  void set_mix_pct(double pct) noexcept { mix_pct_ = std::clamp(pct, 0.0, 100.0); }
  void set_time_ms(double ms) noexcept { time_ms_ = std::clamp(ms, 40.0, 2000.0); }
  void set_time_r_ms(double ms) noexcept {
    time_r_ms_ = std::clamp(ms, 40.0, 2000.0);
    has_explicit_time_r_ = true;
  }
  void set_feedback_pct(double pct) noexcept { feedback_pct_ = std::clamp(pct, 0.0, 95.0); }
  void set_sync(int sync_mode) noexcept { sync_mode_ = std::clamp(sync_mode, 0, 14); }
  void set_sync_r(int sync_mode_r) noexcept { sync_mode_r_ = std::clamp(sync_mode_r, 0, 14); }
  void set_ping_pong(bool pp) noexcept { ping_pong_ = pp; }
  void set_duck(bool duck) noexcept { duck_ = duck; }
  void set_mod_pct(double pct) noexcept {
    const double c = std::clamp(pct, 0.0, 100.0);
    if (c != mod_pct_) {
      mod_pct_ = c;
      update_mode_filters();
    }
  }
  void set_low_cut_hz(double hz) noexcept {
    const double c = std::clamp(hz, 20.0, 1000.0);
    if (c != low_cut_hz_) {
      low_cut_hz_ = c;
      update_mode_filters();
    }
  }
  void set_hi_cut_hz(double hz) noexcept {
    const double c = std::clamp(hz, 1000.0, 20000.0);
    if (c != hi_cut_hz_) {
      hi_cut_hz_ = c;
      update_mode_filters();
    }
  }
  void set_mode(int mode) noexcept {
    // Legacy mode 5 (removed Crystal) maps cleanly to 0 (Digital).
    const int m = (mode >= 0 && mode <= 4) ? mode : 0;
    if (m != mode_) {
      mode_ = m;
      clear_mode_filter_state();
      update_mode_filters();
    }
  }
  void set_host_bpm(double bpm) noexcept {
    if (std::isfinite(bpm) && bpm > 10.0) {
      host_bpm_ = std::clamp(bpm, 20.0, 400.0);
    }
  }
  bool is_sleeping() const noexcept { return is_sleeping_; }

  void snap_targets() noexcept {
    update_mode_filters();
    enable_smoother_.snap(enabled_ ? 1.0 : 0.0);
    mix_smoother_.snap(mix_pct_ * 0.01);
    time_smoother_.snap(compute_target_delay_samples());
    time_r_smoother_.snap(compute_target_delay_r_samples());
    fb_smoother_.snap(feedback_pct_ * 0.01);
    pp_smoother_.snap(ping_pong_ ? 1.0 : 0.0);
    mod_smoother_.snap(target_mod_smp_);
    hp_c_smoother_.snap(target_hp_c_);
    lp_c_smoother_.snap(target_lp_c_);
  }

  void reset() noexcept {
    clear_tail_state();
    w_pos_ = 0;
    lfo_ph_ = 0.0;
    flt_ph_ = 0.0;
    drf_ph_ = 0.0;
    cleared_on_bypass_ = false;
  }

  void process(const float* in_l,
               const float* in_r,
               float* out_l,
               float* out_r,
               uint32_t nframes) noexcept {
    const double target_enable = enabled_ ? 1.0 : 0.0;
    if (!enabled_ && enable_smoother_.settled(0.0) && (!trails_ || is_sleeping_)) {
      if (!trails_ && !cleared_on_bypass_) {
        clear_tail_state();
        is_sleeping_ = true;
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

    const double target_mix = mix_pct_ * 0.01;
    const double target_delay_smp = compute_target_delay_samples();
    const double target_delay_r_smp = compute_target_delay_r_samples();
    const double target_fb = feedback_pct_ * 0.01;
    const double target_pp = ping_pong_ ? 1.0 : 0.0;

    sleep_hold_ = static_cast<uint32_t>(
        std::max(3.0 * sample_rate_, std::max(target_delay_smp, target_delay_r_smp) * 1.5 + sample_rate_));

    const bool dry_wet_fixed =
        enable_smoother_.settled(target_enable) && mix_smoother_.settled(target_mix);
    double fixed_dry_g = 1.0;
    double fixed_wet_g = 0.0;
    if (dry_wet_fixed) {
      compute_mix_gains(target_enable, target_mix, fixed_dry_g, fixed_wet_g);
      if (trails_ && !enabled_) {
        double dummy_d = 1.0;
        compute_mix_gains(1.0, target_mix, dummy_d, fixed_wet_g);
      }
    }

    for (uint32_t i = 0; i < nframes; ++i) {
      const double en = enable_smoother_.next(target_enable);
      const double mix = mix_smoother_.next(target_mix);
      const double d_smp = time_smoother_.next(target_delay_smp);
      const double d_r_smp = time_r_smoother_.next(target_delay_r_smp);
      const double fb = fb_smoother_.next(target_fb);
      const double pp = pp_smoother_.next(target_pp);
      const double cur_mod_smp = mod_smoother_.next(target_mod_smp_);
      const double cur_hp_c = hp_c_smoother_.next(target_hp_c_);
      const double cur_hp_1mc = 1.0 - cur_hp_c;
      const double cur_lp_c = lp_c_smoother_.next(target_lp_c_);

      const double raw_l = static_cast<double>(sanitize_sample(in_l[i]));
      const double raw_r = static_cast<double>(sanitize_sample(in_r[i]));
      const bool sending = (en > 1.0e-6);

      if (sending && (std::abs(raw_l) >= kSleepThreshold || std::abs(raw_r) >= kSleepThreshold)) {
        is_sleeping_ = false;
        tail_dirty_ = true;
        sleep_cnt_ = 0;
      }

      if (is_sleeping_) {
        out_l[i] = static_cast<float>(raw_l);
        out_r[i] = static_cast<float>(raw_r);
        continue;
      }

      if (cur_mod_smp > 0.0) {
        if (lfo_cnt_ == 0u) {
          lfo_ph_ += lfo_inc16_;
          if (lfo_ph_ >= kTwoPi) {
            lfo_ph_ -= kTwoPi;
          }
          double t_sin = std::sin(lfo_ph_) * cur_mod_smp;
          double t_cos = std::cos(lfo_ph_) * cur_mod_smp;
          if (mode_ == 1) {
            // Tape wow + flutter + slow motor drift
            flt_ph_ += flt_inc16_;
            if (flt_ph_ >= kTwoPi) {
              flt_ph_ -= kTwoPi;
            }
            drf_ph_ += drf_inc16_;
            if (drf_ph_ >= kTwoPi) {
              drf_ph_ -= kTwoPi;
            }
            t_sin = (std::sin(lfo_ph_) + 0.085 * std::sin(flt_ph_) +
                     0.22 * std::sin(drf_ph_)) *
                    cur_mod_smp;
            t_cos = (std::cos(lfo_ph_) + 0.085 * std::cos(flt_ph_ + 0.7) +
                     0.22 * std::cos(drf_ph_ + 1.1)) *
                    cur_mod_smp;
          }
          dm_sin_ = (t_sin - m_sin_) * 0.0625;
          dm_cos_ = (t_cos - m_cos_) * 0.0625;
        }
        lfo_cnt_ = (lfo_cnt_ + 1u) & 15u;
        m_sin_ += dm_sin_;
        m_cos_ += dm_cos_;
      } else {
        lfo_cnt_ = 0;
        m_sin_ = 0.0;
        dm_sin_ = 0.0;
        m_cos_ = 0.0;
        dm_cos_ = 0.0;
      }

      const double d_l = std::clamp(d_smp + m_sin_, 8.0, max_delay_samples_);
      const double r_base = (mode_ == 3) ? d_r_smp : d_smp;
      const double d_r = std::clamp(r_base + m_cos_, 8.0, max_delay_samples_);

      double tap_l = 0.0;
      double tap_r = 0.0;
      if (mode_ == 4) {
        // Reverse: overlapping Hann-windowed reverse readers at -1.0x speed with L/R phase stagger and RMS makeup
        const double rev_len = std::clamp(d_smp, 64.0, max_delay_samples_ * 0.45);
        rev_ph_ += 1.0 / rev_len;
        if (rev_ph_ >= 1.0) {
          rev_ph_ -= 1.0;
        }
        const double p0_l = rev_ph_;
        double p1_l = rev_ph_ + 0.5;
        if (p1_l >= 1.0) p1_l -= 1.0;
        double p0_r = rev_ph_ + 0.25;
        if (p0_r >= 1.0) p0_r -= 1.0;
        double p1_r = p0_r + 0.5;
        if (p1_r >= 1.0) p1_r -= 1.0;

        const double w0_l = 0.5 - 0.5 * std::cos(kTwoPi * p0_l);
        const double w1_l = 0.5 - 0.5 * std::cos(kTwoPi * p1_l);
        const double w0_r = 0.5 - 0.5 * std::cos(kTwoPi * p0_r);
        const double w1_r = 0.5 - 0.5 * std::cos(kTwoPi * p1_r);
        const double d0_l = std::clamp(8.0 + 2.0 * p0_l * rev_len + m_sin_, 8.0, max_delay_samples_);
        const double d1_l = std::clamp(8.0 + 2.0 * p1_l * rev_len + m_sin_, 8.0, max_delay_samples_);
        const double d0_r = std::clamp(8.0 + 2.0 * p0_r * rev_len + m_cos_, 8.0, max_delay_samples_);
        const double d1_r = std::clamp(8.0 + 2.0 * p1_r * rev_len + m_cos_, 8.0, max_delay_samples_);
        // Unity Hann overlap inside feedback loop (prevents high-feedback runaway);
        // exact 1.155x (1/sqrt(0.75)) RMS makeup is applied strictly to the wet output tap below.
        tap_l = w0_l * read_frac(buf_l_, d0_l) + w1_l * read_frac(buf_l_, d1_l);
        tap_r = w0_r * read_frac(buf_r_, d0_r) + w1_r * read_frac(buf_r_, d1_r);
      } else {
        tap_l = read_frac(buf_l_, d_l);
        tap_r = read_frac(buf_r_, d_r);
      }

      // Input-side Low Cut so bass doesn't progressively vanish across repeats
      in_hp_l_ = in_hp_l_ * cur_hp_c + raw_l * cur_hp_1mc;
      in_hp_r_ = in_hp_r_ * cur_hp_c + raw_r * cur_hp_1mc;
      const double lc_in_l = raw_l - in_hp_l_;
      const double lc_in_r = raw_r - in_hp_r_;

      // Gentle 70 Hz sub/DC guard inside feedback loop
      fb_hp_l_ = fb_hp_l_ * fb_hp_c_ + tap_l * fb_hp_1mc_;
      fb_hp_r_ = fb_hp_r_ * fb_hp_c_ + tap_r * fb_hp_1mc_;
      const double vh_l = tap_l - fb_hp_l_;
      const double vh_r = tap_r - fb_hp_r_;

      // Mode voicing (filtering + calibrated musical saturation on repeat & feedback)
      double voiced_l = vh_l;
      double voiced_r = vh_r;
      double filt_l = vh_l;
      double filt_r = vh_r;

      if (mode_ == 1) {
        // Tape: progressive 1-pole head rolloff + calibrated asymmetric saturation + DC block + feedback darkening
        lp_l_ += cur_lp_c * (vh_l - lp_l_);
        const double sat_l = dc_out_l_.process(shape_tape(lp_l_));
        tape_fb_lp_l_ += tape_fb_lp_c_ * (sat_l - tape_fb_lp_l_);
        filt_l = tape_fb_lp_l_;
        voiced_l = tape_bump_l_.process(sat_l, tape_bump_c_) * 1.04;

        lp_r_ += cur_lp_c * (vh_r - lp_r_);
        const double sat_r = dc_out_r_.process(shape_tape(lp_r_));
        tape_fb_lp_r_ += tape_fb_lp_c_ * (sat_r - tape_fb_lp_r_);
        filt_r = tape_fb_lp_r_;
        voiced_r = tape_bump_r_.process(sat_r, tape_bump_c_) * 1.04;
      } else if (mode_ == 2) {
        // Analog BBD: subtle pre-emphasis -> classic 2-pole BBD LPF + compander rounding -> de-emphasis
        // Warm mid body EQ sits on the wet output tap only so it never builds resonance in the loop.
        const double pre_l = bbd_pre_l_.process(vh_l, bbd_pre_c_);
        const double pre_r = bbd_pre_r_.process(vh_r, bbd_pre_c_);
        const double bbd_l = bbd_lp_l_.process(pre_l, bbd_lp_c_);
        const double bbd_r = bbd_lp_r_.process(pre_r, bbd_lp_c_);
        filt_l = bbd_de_l_.process(shape_bbd(bbd_l), bbd_de_c_);
        filt_r = bbd_de_r_.process(shape_bbd(bbd_r), bbd_de_c_);
        voiced_l = bbd_warm_l_.process(filt_l, bbd_warm_c_) * 1.06;
        voiced_r = bbd_warm_r_.process(filt_r, bbd_warm_c_) * 1.06;
      } else if (mode_ == 3) {
        // Dual Tap: crisp rhythmic 1.0x L (warm quarter) + 0.75x R (brighter dotted-eighth)
        lp_l_ += cur_lp_c * (vh_l - lp_l_);
        lp_r_ += cur_lp_c * (vh_r - lp_r_);
        voiced_l = lp_l_;
        voiced_r = dual_air_r_.process(lp_r_, dual_air_c_);
        filt_l = soft_limit(lp_l_);
        filt_r = soft_limit(lp_r_);
      } else {
        // Digital / Reverse: transparent 1-pole Hi Cut (Reverse gets output-only 1.155x Hann RMS makeup)
        lp_l_ += cur_lp_c * (vh_l - lp_l_);
        lp_r_ += cur_lp_c * (vh_r - lp_r_);
        const double rev_out_gain = (mode_ == 4) ? 1.155 : 1.0;
        voiced_l = lp_l_ * rev_out_gain;
        voiced_r = lp_r_ * rev_out_gain;
        filt_l = soft_limit(lp_l_);
        filt_r = soft_limit(lp_r_);
      }

      const double mono_in = 0.5 * (lc_in_l + lc_in_r);
      // Slight (+0.8 dB) loudness makeup on single-channel Ping-Pong feed so Repeat 1 sits cleanly
      const double pp_in_gain = 1.0 + 0.10 * pp;
      double in_feed_l = (lc_in_l + pp * (mono_in - lc_in_l)) * en * pp_in_gain;
      double in_feed_r = (lc_in_r * (1.0 - pp)) * en;
      if (mode_ == 3) {
        // Dual Tap always fires BOTH L and R taps immediately on input,
        // even when Ping-Pong is enabled (Ping-Pong adds subtle 15% stereo cross-bleed).
        // 0.80x (-1.9 dB) keeps dual-tap stereo sum loudness-matched to single-feed modes.
        in_feed_l = lc_in_l * en * 0.80;
        in_feed_r = lc_in_r * en * 0.80;
      }

      // Balanced stereo Ping-Pong cross-bounce: compensates single-ear L->R step so right ear stays
      // audible and balanced at guitarist feedback settings (15-35%) without runaway at high feedback.
      // Dual Tap (mode 3) keeps L and R independent with subtle 15% stereo cross-bleed when PP is ON.
      const double xfeed = (mode_ == 3) ? (0.15 * pp) : pp;
      const double pp_hop =
          (fb > 1.0e-6) ? std::min(0.95, 0.30 * fb + 0.70 * std::sqrt(fb)) : 0.0;
      const double eff_fb = (mode_ == 3) ? fb : (fb + pp * (pp_hop - fb));
      const double fb_to_l = (1.0 - xfeed) * filt_l + xfeed * filt_r;
      const double fb_to_r = (1.0 - xfeed) * filt_r + xfeed * filt_l;

      buf_l_[w_pos_] = in_feed_l + fb_to_l * eff_fb + kAntiDenorm;
      buf_r_[w_pos_] = in_feed_r + fb_to_r * eff_fb + kAntiDenorm;
      w_pos_ = (w_pos_ + 1u) & mask_;

      // Explicit global Duck toggle: studio soft-knee sidechain ducking calibrated for -16 LUFS guitar rigs
      // (threshold -26 dBFS, max -10.5 dB cut, snappy 110 ms release so tails bloom cleanly between notes)
      double wet_duck = 1.0;
      if (duck_) {
        const double dry_pk = std::max(std::abs(raw_l), std::abs(raw_r));
        const double dc = (dry_pk > duck_env_) ? duck_atk_c_ : duck_rel_c_;
        duck_env_ += dc * (dry_pk - duck_env_);
        const double env_db = 20.0 * std::log10(duck_env_ + 1.0e-7);
        const double over_db = env_db - (-26.0);
        constexpr double kHalfKnee = 5.0;
        double duck_db = 0.0;
        if (over_db > -kHalfKnee) {
          if (over_db >= kHalfKnee) {
            duck_db = over_db * 0.62;
          } else {
            const double u = over_db + kHalfKnee;
            duck_db = 0.62 * (u * u) / (4.0 * kHalfKnee);
          }
        }
        wet_duck = db_to_linear(-std::min(10.5, duck_db));
      } else {
        duck_env_ = 0.0;
      }

      double dry_g = fixed_dry_g;
      double wet_g = fixed_wet_g;
      if (!dry_wet_fixed) {
        compute_mix_gains(en, mix, dry_g, wet_g);
        if (trails_ && !enabled_) {
          double dummy_d = 1.0;
          compute_mix_gains(1.0, mix, dummy_d, wet_g);
        }
      }

      double wet_out_l = voiced_l * wet_duck;
      double wet_out_r = voiced_r * wet_duck;
      if (mix < 0.95 && pp < 0.5 && (mode_ == 1 || mode_ == 2)) {
        // Gentle Mid/Side center pocket only on correlated stereo Tape/Analog (never on hard-panned
        // Ping-Pong or Dual Tap, where M/S matrixing would inject inverted-phase opposite-ear bleed).
        const double w_mid = 0.5 * (wet_out_l + wet_out_r) * 0.94;
        const double w_side = 0.5 * (wet_out_l - wet_out_r) * 1.06;
        wet_out_l = w_mid + w_side;
        wet_out_r = w_mid - w_side;
      }
      const double y_l = raw_l * dry_g + wet_out_l * wet_g;
      const double y_r = raw_r * dry_g + wet_out_r * wet_g;

      const bool input_quiet = !sending ||
          (std::abs(raw_l) < kSleepThreshold && std::abs(raw_r) < kSleepThreshold);
      if (input_quiet &&
          std::abs(wet_out_l) < kSleepThreshold && std::abs(wet_out_r) < kSleepThreshold &&
          std::abs(tap_l) < kSleepThreshold && std::abs(tap_r) < kSleepThreshold) {
        ++sleep_cnt_;
        if (sleep_cnt_ >= sleep_hold_) {
          clear_tail_state();
          is_sleeping_ = true;
        }
      } else {
        sleep_cnt_ = 0;
      }

      out_l[i] = static_cast<float>(y_l);
      out_r[i] = static_cast<float>(y_r);
    }

    if (!enabled_ && !trails_ && enable_smoother_.settled(0.0) && !cleared_on_bypass_) {
      clear_tail_state();
      cleared_on_bypass_ = true;
    }
  }

 private:
  void clear_mode_filter_state() noexcept {
    lp_l_ = 0.0;
    lp_r_ = 0.0;
    tape_fb_lp_l_ = 0.0;
    tape_fb_lp_r_ = 0.0;
    bbd_lp_l_.reset();
    bbd_lp_r_.reset();
    bbd_pre_l_.reset();
    bbd_pre_r_.reset();
    bbd_de_l_.reset();
    bbd_de_r_.reset();
    bbd_warm_l_.reset();
    bbd_warm_r_.reset();
    tape_bump_l_.reset();
    tape_bump_r_.reset();
    dc_out_l_.reset();
    dc_out_r_.reset();
    dual_air_r_.reset();
    duck_env_ = 0.0;
  }

  void clear_tail_state() noexcept {
    if (!tail_dirty_) {
      sleep_cnt_ = 0;
      is_sleeping_ = true;
      return;
    }
    std::fill(buf_l_.begin(), buf_l_.end(), 0.0);
    std::fill(buf_r_.begin(), buf_r_.end(), 0.0);
    in_hp_l_ = 0.0;
    in_hp_r_ = 0.0;
    fb_hp_l_ = 0.0;
    fb_hp_r_ = 0.0;
    clear_mode_filter_state();
    rev_ph_ = 0.0;
    lfo_cnt_ = 0;
    m_sin_ = 0.0;
    dm_sin_ = 0.0;
    m_cos_ = 0.0;
    dm_cos_ = 0.0;
    sleep_cnt_ = 0;
    is_sleeping_ = true;
    tail_dirty_ = false;
  }

  static void compute_mix_gains(double en, double mix, double& dry_g, double& wet_g) noexcept {
    // Preserve full dry signal up to 50% mix (50% = 1:1 dry/wet), then fade dry smoothly to 100% wet.
    const double eff_dry = (mix <= 0.50) ? 1.0 : std::cos(((mix - 0.50) / 0.50) * kHalfPi);
    const double u = std::clamp(mix / 0.50, 0.0, 1.0);
    const double eff_wet = (mix <= 0.50) ? (u * u * (2.05 - 1.05 * u)) : 1.0;
    dry_g = 1.0 - en + en * eff_dry;
    wet_g = en * eff_wet;
  }

  void update_mode_filters() noexcept {
    double mod_hz = 0.48;
    double mod_depth_s = 0.0022;
    switch (mode_) {
      case 0: mod_hz = 0.45; mod_depth_s = 0.0022; break;  // Digital
      case 1: mod_hz = 0.42; mod_depth_s = 0.0038; break;  // Tape (vintage wow + subtle flutter + drift)
      case 2: mod_hz = 0.58; mod_depth_s = 0.0042; break;  // Analog BBD (lush Memory Man chorus)
      case 3: mod_hz = 0.42; mod_depth_s = 0.0022; break;  // Dual Tap
      default: mod_hz = 0.42; mod_depth_s = 0.0022; break; // Reverse
    }
    const double hp_hz = std::clamp(low_cut_hz_, 20.0, 1000.0);
    double lp_hz = std::clamp(hi_cut_hz_, 1000.0, 20000.0);
    if (mode_ == 1) {
      lp_hz = std::min(lp_hz, 5200.0);
    } else if (mode_ == 2) {
      lp_hz = std::min(lp_hz, 2350.0);
    } else if (mode_ == 4) {
      lp_hz = std::min(lp_hz, 8500.0);
    }
    target_hp_c_ = std::exp(-kTwoPi * std::min(hp_hz, sample_rate_ * 0.4) / sample_rate_);
    target_lp_c_ = 1.0 - std::exp(-kTwoPi * std::min(lp_hz, sample_rate_ * 0.42) / sample_rate_);
    tape_fb_lp_c_ = 1.0 - std::exp(-kTwoPi * std::min(2900.0, sample_rate_ * 0.42) / sample_rate_);
    target_mod_smp_ = (mod_pct_ * 0.01) * mod_depth_s * sample_rate_;
    lfo_inc16_ = 16.0 * kTwoPi * mod_hz / sample_rate_;
    flt_inc16_ = 16.0 * kTwoPi * 5.30 / sample_rate_;
    drf_inc16_ = 16.0 * kTwoPi * 0.17 / sample_rate_;

    bbd_lp_c_ = BiquadCoeffs::make_lp2(sample_rate_, lp_hz, 0.78);
    bbd_pre_c_ = BiquadCoeffs::make_highshelf(sample_rate_, 2200.0, 0.7071, 2.2);
    bbd_de_c_ = BiquadCoeffs::make_highshelf(sample_rate_, 2200.0, 0.7071, -2.2);
    bbd_warm_c_ = BiquadCoeffs::make_peak(sample_rate_, 680.0, 0.85, 1.2);
    tape_bump_c_ = BiquadCoeffs::make_peak(sample_rate_, 210.0, 0.75, 2.2);
  }

  static double shape_tape(double x) noexcept {
    // Musical oxide warmth (even-harmonic grit that thickens repeats without squashing Repeat 1).
    static constexpr double kBias = 0.16;
    static constexpr double kTanhBias = 0.158648504698;  // std::tanh(0.16)
    return ((std::tanh(x * 1.85 + kBias) - kTanhBias) / 1.85) * 1.015;
  }

  static double shape_bbd(double x) noexcept {
    // Classic BBD compander soft-rounding (warm dark analog repeats without hard clipping).
    return std::tanh(x * 1.95) / 1.95;
  }

  double compute_sync_delay_samples(int sync_id, double free_ms) const noexcept {
    double eff_ms = free_ms;
    if (sync_id > 0) {
      static constexpr double kMults[15] = {
          0.0,         0.25,        0.5,         1.0 / 3.0,   0.75,        1.0,  1.5,
          2.0,         1.0 / 6.0,   0.375,       2.0 / 3.0,   4.0 / 3.0,   3.0,
          0.125,       0.0625};
      const double mult = kMults[std::clamp(sync_id, 0, 14)];
      eff_ms = (60000.0 / host_bpm_) * mult;
    }
    const double smp = eff_ms * 0.001 * sample_rate_;
    return std::clamp(smp, 8.0, max_delay_samples_);
  }

  double compute_target_delay_samples() const noexcept {
    return compute_sync_delay_samples(sync_mode_, time_ms_);
  }

  double compute_target_delay_r_samples() const noexcept {
    if (mode_ != 3) {
      return compute_target_delay_samples();
    }
    if (sync_mode_ > 0) {
      if (sync_mode_r_ > 0) {
        return compute_sync_delay_samples(sync_mode_r_, time_r_ms_);
      }
      // Fallback when caller enabled Sync without setting an explicit R division:
      // pair straight divisions with 0.75x and dotted divisions with 2/3x.
      const bool dotted_sync =
          (sync_mode_ == 4 || sync_mode_ == 6 || sync_mode_ == 9 || sync_mode_ == 12);
      return std::clamp(compute_target_delay_samples() * (dotted_sync ? (2.0 / 3.0) : 0.75),
                        8.0, max_delay_samples_);
    }
    if (has_explicit_time_r_) {
      return compute_sync_delay_samples(0, time_r_ms_);
    }
    return std::clamp(compute_target_delay_samples() * 0.75, 8.0, max_delay_samples_);
  }

  double read_frac(const std::vector<double>& buf, double delay_smp) const noexcept {
    const double clamped = std::clamp(delay_smp, 4.0, max_delay_samples_ - 4.0);
    const double rp = static_cast<double>(w_pos_) - clamped;
    const double fl = std::floor(rp);
    const double t = rp - fl;
    const int64_t base = static_cast<int64_t>(fl);
    const size_t im1 = static_cast<size_t>(base - 1) & mask_;
    const size_t i0 = static_cast<size_t>(base) & mask_;
    const size_t i1 = static_cast<size_t>(base + 1) & mask_;
    const size_t i2 = static_cast<size_t>(base + 2) & mask_;
    const double xm1 = buf[im1];
    const double x0 = buf[i0];
    const double x1 = buf[i1];
    const double x2 = buf[i2];
    const double c1 = 0.5 * (x1 - xm1);
    const double c2 = xm1 - 2.5 * x0 + 2.0 * x1 - 0.5 * x2;
    const double c3 = 0.5 * (x2 - xm1) + 1.5 * (x0 - x1);
    return ((c3 * t + c2) * t + c1) * t + x0;
  }

  static double soft_limit(double x) noexcept {
    if (std::abs(x) <= 2.0) {
      return x;
    }
    return 2.5 * std::tanh(x * 0.4);
  }

  double sample_rate_ = 48000.0;
  bool enabled_ = false;
  double mix_pct_ = 25.0;
  double time_ms_ = 350.0;
  double time_r_ms_ = 262.5;
  bool has_explicit_time_r_ = false;
  double feedback_pct_ = 35.0;
  int sync_mode_ = 0;    // 0=Free, 1..7 legacy, 8=1/16T, 9=1/16D, 10=1/4T, 11=1/2T, 12=1/2D
  int sync_mode_r_ = 0;  // Independent R sync division for Dual Tap (0 = auto partner fallback)
  bool ping_pong_ = false;
  bool duck_ = false;
  int mode_ = 0;       // 0=Digital, 1=Tape, 2=Analog, 3=Dual Tap, 4=Reverse
  double mod_pct_ = 0.0;
  double low_cut_hz_ = 160.0;
  double hi_cut_hz_ = 12000.0;
  double host_bpm_ = 120.0;

  OnePoleSmoother enable_smoother_;
  OnePoleSmoother mix_smoother_;
  OnePoleSmoother time_smoother_;
  OnePoleSmoother time_r_smoother_;
  OnePoleSmoother fb_smoother_;
  OnePoleSmoother pp_smoother_;
  OnePoleSmoother mod_smoother_;
  OnePoleSmoother hp_c_smoother_;
  OnePoleSmoother lp_c_smoother_;

  std::vector<double> buf_l_;
  std::vector<double> buf_r_;
  size_t mask_ = 0;
  size_t w_pos_ = 0;
  double max_delay_samples_ = 48000.0;

  double target_hp_c_ = 0.0;
  double target_lp_c_ = 1.0;
  double target_mod_smp_ = 0.0;
  double fb_hp_c_ = 0.99;
  double fb_hp_1mc_ = 0.01;
  double in_hp_l_ = 0.0;
  double in_hp_r_ = 0.0;
  double fb_hp_l_ = 0.0;
  double fb_hp_r_ = 0.0;
  double lp_l_ = 0.0;
  double lp_r_ = 0.0;
  double tape_fb_lp_c_ = 0.35;
  double tape_fb_lp_l_ = 0.0;
  double tape_fb_lp_r_ = 0.0;

  BiquadCoeffs bbd_lp_c_{};
  BiquadCoeffs bbd_pre_c_{};
  BiquadCoeffs bbd_de_c_{};
  BiquadCoeffs bbd_warm_c_{};
  BiquadCoeffs tape_bump_c_{};
  BiquadState bbd_lp_l_{};
  BiquadState bbd_lp_r_{};
  BiquadState bbd_pre_l_{};
  BiquadState bbd_pre_r_{};
  BiquadState bbd_de_l_{};
  BiquadState bbd_de_r_{};
  BiquadState bbd_warm_l_{};
  BiquadState bbd_warm_r_{};
  BiquadState tape_bump_l_{};
  BiquadState tape_bump_r_{};
  TptHpf1 dc_out_l_{};
  TptHpf1 dc_out_r_{};

  double duck_atk_c_ = 0.004;
  double duck_rel_c_ = 0.0001;
  double duck_env_ = 0.0;
  double rev_ph_ = 0.0;

  BiquadCoeffs dual_air_c_{};
  BiquadState dual_air_r_{};

  double lfo_ph_ = 0.0;
  double flt_ph_ = 0.0;
  double drf_ph_ = 0.0;
  uint32_t lfo_cnt_ = 0;
  double lfo_inc16_ = 0.0;
  double flt_inc16_ = 0.0;
  double drf_inc16_ = 0.0;
  double m_sin_ = 0.0;
  double dm_sin_ = 0.0;
  double m_cos_ = 0.0;
  double dm_cos_ = 0.0;

  uint32_t sleep_cnt_ = 0;
  uint32_t sleep_hold_ = 120000;
  bool is_sleeping_ = false;
  bool tail_dirty_ = true;
  bool cleared_on_bypass_ = false;
  bool trails_ = false;
};

}  // namespace rt_amp::dsp
