#pragma once

#include "dsp/Biquad.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace rt_amp::dsp {

// Zero-allocation Low-Latency Single-Tap + Pick-Transient Reset Pitch Shifter
// (-12..+12 integer st) tuned for guitar DI (~5 ms latency).
// - True YIN CMNDF period tracking with an 18 ms correlation window (covers down to ~51 Hz /
//   Low E2, Drop C, Drop B, Low A) and fundamental octave-lock to prevent 2nd-harmonic octave
//   jumps during open-string sustain.
// - Hysteretic mono/poly switching prevents rapid mode chatter on decaying notes.
// - Polyphonic chords glide up to 36 ms with a 20 ms correlation match and 28 ms
//   correlation-compensated crossfade (~5 ms pick-attack latency via transient reset).
// - Passes audio bit-identically with 0 latency when semitones == 0 and settled.
class Transpose {
 public:
  static constexpr size_t kBufSize = 16384;
  static constexpr size_t kBufMask = kBufSize - 1u;

  void prepare(double sample_rate) noexcept {
    sample_rate_ = std::max(8000.0, sample_rate);
    update_geometry();

    wet_smoother_.set_tau(0.003, sample_rate_);
    env_fast_atk_ = 1.0 - std::exp(-1.0 / std::max(1.0, 0.0005 * sample_rate_));
    env_fast_rel_ = 1.0 - std::exp(-1.0 / std::max(1.0, 0.008 * sample_rate_));
    env_slow_atk_ = 1.0 - std::exp(-1.0 / std::max(1.0, 0.025 * sample_rate_));
    env_slow_rel_ = 1.0 - std::exp(-1.0 / std::max(1.0, 0.055 * sample_rate_));

    update_filters();
    snap_targets();
    reset();
  }

  void set_semitones(int st) noexcept {
    const int clamped = std::clamp(st, -12, 12);
    if (clamped != semitones_) {
      const int prev = semitones_;
      semitones_ = clamped;
      ratio_ = (semitones_ == 0) ? 1.0 : std::pow(2.0, static_cast<double>(semitones_) / 12.0);
      update_filters();
      if (was_active_ && semitones_ != 0 &&
          ((prev < 0 && semitones_ > 0) || (prev > 0 && semitones_ < 0))) {
        reinit_delay_state(false);
      } else if (was_active_ && semitones_ > 0) {
        const double up_floor = min_trigger_up() + 8.0;
        if (delay_a_ < up_floor) {
          xfading_ = false;
          xfade_pos_ = 0;
          delay_a_ = std::min(static_cast<double>(kBufSize - 64u),
                              min_trigger_up() + 0.012 * sample_rate_);
        }
      }
    }
  }

  int semitones() const noexcept { return semitones_; }

  void snap_targets() noexcept {
    wet_smoother_.snap((semitones_ != 0) ? 1.0 : 0.0);
    reinit_delay_state(false);
  }

  void reset() noexcept {
    buf_l_.fill(0.0f);
    buf_r_.fill(0.0f);
    w_pos_ = 0u;
    env_fast_ = 0.0;
    env_slow_ = 0.0;
    silence_count_ = 0;
    transient_cooldown_ = 0;
    est_countdown_ = 0;
    aa_lp_l_.reset();
    aa_lp_r_.reset();
    down_hp_l_.reset();
    down_hp_r_.reset();
    pres_shelf_l_.reset();
    pres_shelf_r_.reset();
    reinit_delay_state(false);
  }

  // Report 0 DAW PDC samples (matching live guitar suites like Neural DSP):
  // down-shift resets to kMinSafeDelay (6 samples = 0.12 ms) on every pick transient,
  // so reporting a fixed PDC offset forces DAWs like REAPER to pad monitoring tracks
  // by a full audio buffer block (+5..21 ms) that does not occur in Standalone.
  uint32_t latency_samples() const noexcept { return 0u; }

  void process(float* ch_l, float* ch_r, uint32_t nframes) noexcept {
    if (!ch_l || !ch_r || nframes == 0u) {
      return;
    }
    const double target_wet = (semitones_ != 0) ? 1.0 : 0.0;
    if (semitones_ == 0 && wet_smoother_.settled(0.0)) {
      return;
    }

    const bool just_activated = !was_active_ && (semitones_ != 0);
    if (just_activated) {
      reinit_delay_state(true);
    }
    was_active_ = (semitones_ != 0);

    const double d_rate = 1.0 - ratio_;
    const bool up_shift = (semitones_ > 0);
    const bool down_shift = (semitones_ < 0);
    const double max_d = static_cast<double>(kBufSize - 64u);
    const int post_attack_clear = static_cast<int>(std::lround(0.015 * sample_rate_));

    for (uint32_t i = 0; i < nframes; ++i) {
      const float raw_l = sanitize_sample(ch_l[i]);
      const float raw_r = sanitize_sample(ch_r[i]);
      const double in_l = static_cast<double>(raw_l);
      const double in_r = static_cast<double>(raw_r);

      // Pick-transient & silence envelope detector on stereo average input
      const double abs_m = 0.5 * (std::abs(in_l) + std::abs(in_r));
      env_fast_ += (abs_m > env_fast_ ? env_fast_atk_ : env_fast_rel_) * (abs_m - env_fast_);
      env_slow_ += (abs_m > env_slow_ ? env_slow_atk_ : env_slow_rel_) * (abs_m - env_slow_);

      if (transient_cooldown_ > 0) {
        --transient_cooldown_;
      }
      bool attack_now = false;
      if (transient_cooldown_ == 0 && env_fast_ > 2.8 * env_slow_ && env_fast_ > 0.015) {
        attack_now = true;
        transient_cooldown_ = cooldown_len_;
        has_locked_period_ = false;
      }

      if (env_slow_ < kSilenceThresh) {
        if (silence_count_ < silence_hold_len_ + 64) {
          ++silence_count_;
        }
        if (silence_count_ >= silence_hold_len_) {
          has_locked_period_ = false;
          mono_mode_ = false;
          poly_miss_count_ = 0;
        }
      } else {
        silence_count_ = 0;
      }

      double write_l = in_l;
      double write_r = in_r;
      if (up_shift) {
        write_l = aa_lp_l_.process(write_l, aa_lp_c_);
        write_r = aa_lp_r_.process(write_r, aa_lp_c_);
      }
      buf_l_[w_pos_] = static_cast<float>(write_l);
      buf_r_[w_pos_] = static_cast<float>(write_r);

      if (est_countdown_ <= 0) {
        est_countdown_ = est_interval_;
        if (env_slow_ >= kSilenceThresh) {
          double cmndf_out = 1.0;
          const double cand_p =
              find_yin_period(kMinSafeDelay, +1, p_min_, p_max_, mono_corr_len_, cmndf_out);
          est_nd_ = cmndf_out;

          // Mode hysteresis: enter mono at < 0.14, leave only after 3 misses > 0.28
          if (!mono_mode_) {
            if (cmndf_out < 0.14) {
              mono_mode_ = true;
              poly_miss_count_ = 0;
            }
          } else {
            if (cmndf_out > 0.28) {
              if (++poly_miss_count_ >= 3) {
                mono_mode_ = false;
                has_locked_period_ = false;
                poly_miss_count_ = 0;
              }
            } else {
              poly_miss_count_ = 0;
            }
          }

          if (mono_mode_) {
            if (!has_locked_period_) {
              locked_period_ = cand_p;
              has_locked_period_ = true;
            } else {
              const double rel = cand_p / std::max(1.0, locked_period_);
              // Reject octave-up (rel ~ 0.5) or 3rd-harmonic (rel ~ 0.33) jumps during sustain
              if (rel >= 0.43 && rel <= 0.58) {
                // Keep fundamental locked (ignore T/2 harmonic takeover)
              } else if (rel >= 0.29 && rel <= 0.38) {
                // Ignore T/3 harmonic takeover
              } else if (rel >= 1.85 && rel <= 2.15 && cand_p <= static_cast<double>(p_max_)) {
                // Subharmonic correction: move to true fundamental if initially locked on 2nd harm
                locked_period_ = cand_p;
              } else if (rel >= 0.90 && rel <= 1.12) {
                // Smooth tracking for vibrato / bends
                locked_period_ = 0.7 * locked_period_ + 0.3 * cand_p;
              } else if (cmndf_out < 0.08) {
                // Legato note change (hammer-on / pull-off / slide) with very strong periodicity
                locked_period_ = cand_p;
              }
            }
            est_period_ = locked_period_;
          } else {
            est_period_ = cand_p;
          }
        }
      } else {
        --est_countdown_;
      }

      if (!xfading_) {
        if (silence_count_ >= silence_hold_len_) {
          delay_a_ = down_shift ? kMinSafeDelay
                                : std::min(max_d, min_trigger_up() + 0.012 * sample_rate_);
        } else if (down_shift) {
          if (attack_now && delay_a_ > 0.006 * sample_rate_) {
            // Instant pick-transient reset to near-zero latency
            delay_b_ = kMinSafeDelay;
            xfade_corr_ = 0.25;
            xfade_len_ = xfade_transient_;
            xfade_pos_ = 0;
            xfading_ = true;
            xfade_is_transient_ = true;
          } else if (mono_mode_ && has_locked_period_) {
            const double p_t = std::clamp(locked_period_, static_cast<double>(p_min_),
                                          static_cast<double>(p_max_));
            if (delay_a_ >= kMinSafeDelay + p_t + 12.0 &&
                transient_cooldown_ <= cooldown_len_ - post_attack_clear) {
              trigger_down_mono_splice(p_t);
            }
          } else {
            if (delay_a_ >= kMinSafeDelay + poly_glide_smp_) {
              trigger_down_poly_splice();
            }
          }
        } else if (up_shift) {
          if (delay_a_ <= min_trigger_up()) {
            trigger_up_splice(d_rate);
          }
        }
      }

      double wet_l = 0.0;
      double wet_r = 0.0;
      if (!xfading_) {
        wet_l = read_hermite(buf_l_, delay_a_);
        wet_r = read_hermite(buf_r_, delay_a_);
      } else {
        const double ya_l = read_hermite(buf_l_, delay_a_);
        const double ya_r = read_hermite(buf_r_, delay_a_);
        const double yb_l = read_hermite(buf_l_, delay_b_);
        const double yb_r = read_hermite(buf_r_, delay_b_);

        const double t = (static_cast<double>(xfade_pos_) + 0.5) /
                         static_cast<double>(std::max(1, xfade_len_));
        const double u = 0.5 * (1.0 - std::cos(kPi * t));
        const double a = 1.0 - u;
        const double b = u;
        const double rms_sq =
            xfade_is_transient_
                ? std::max(0.25, a * a + b * b)
                : std::max(0.25, a * a + b * b + 2.0 * xfade_corr_ * a * b);
        const double inv_rms = 1.0 / std::sqrt(rms_sq);

        wet_l = (a * ya_l + b * yb_l) * inv_rms;
        wet_r = (a * ya_r + b * yb_r) * inv_rms;
      }

      if (down_shift) {
        wet_l = pres_shelf_l_.process(down_hp_l_.process(wet_l, down_hp_c_), pres_shelf_c_);
        wet_r = pres_shelf_r_.process(down_hp_r_.process(wet_r, down_hp_c_), pres_shelf_c_);
      }

      const double wet_mix = wet_smoother_.next(target_wet);
      ch_l[i] = sanitize_sample(static_cast<float>(in_l + wet_mix * (wet_l - in_l)));
      ch_r[i] = sanitize_sample(static_cast<float>(in_r + wet_mix * (wet_r - in_r)));

      w_pos_ = (w_pos_ + 1u) & kBufMask;

      delay_a_ = std::clamp(delay_a_ + d_rate, kMinSafeDelay, max_d);
      if (xfading_) {
        delay_b_ = std::clamp(delay_b_ + d_rate, kMinSafeDelay, max_d);
        ++xfade_pos_;
        if (xfade_pos_ >= xfade_len_) {
          delay_a_ = delay_b_;
          xfading_ = false;
          xfade_pos_ = 0;
        }
      }
    }
  }

 private:
  static constexpr double kMinSafeDelay = 6.0;
  static constexpr double kSilenceThresh = 0.0018;
  static constexpr int kCoarseStep = 4;

  void update_geometry() noexcept {
    p_min_ = static_cast<int>(std::clamp(std::round(0.0022 * sample_rate_), 24.0, 600.0));
    // 19.5 ms max period -> down to ~51 Hz (covers Low E2, Drop D, Drop C, Drop B, Low A)
    p_max_ = static_cast<int>(std::clamp(std::round(0.0195 * sample_rate_), 128.0, 2800.0));
    poly_p_min_ = static_cast<int>(std::clamp(std::round(0.0140 * sample_rate_), 128.0, 3000.0));
    poly_p_max_ = static_cast<int>(std::clamp(std::round(0.0340 * sample_rate_), 256.0, 4800.0));
    poly_glide_smp_ = 0.0360 * sample_rate_;
    poly_xfade_smp_ =
        static_cast<int>(std::clamp(std::round(0.0280 * sample_rate_), 128.0, 3600.0));
    // 18 ms correlation window (> 1 full Low E2 / Drop B period)
    mono_corr_len_ =
        static_cast<int>(std::clamp(std::round(0.0180 * sample_rate_), 64.0, 2400.0));
    poly_corr_len_ =
        static_cast<int>(std::clamp(std::round(0.0200 * sample_rate_), 128.0, 2400.0));
    xfade_transient_ =
        static_cast<int>(std::clamp(std::round(0.0040 * sample_rate_), 32.0, 512.0));
    mono_xfade_min_ =
        static_cast<int>(std::clamp(std::round(0.0080 * sample_rate_), 64.0, 1024.0));
    mono_xfade_max_ =
        static_cast<int>(std::clamp(std::round(0.0140 * sample_rate_), 96.0, 1800.0));
    xfade_up_max_ =
        static_cast<int>(std::clamp(std::round(0.0140 * sample_rate_), 64.0, 1800.0));
    est_interval_ = static_cast<int>(std::clamp(std::round(0.008 * sample_rate_), 64.0, 768.0));
    silence_hold_len_ =
        static_cast<int>(std::clamp(std::round(0.020 * sample_rate_), 64.0, 2400.0));
    cooldown_len_ =
        static_cast<int>(std::clamp(std::round(0.060 * sample_rate_), 128.0, 6000.0));
  }

  void update_filters() noexcept {
    if (semitones_ > 0) {
      const double cutoff = std::min(0.45 * sample_rate_ / ratio_, 0.45 * sample_rate_);
      aa_lp_c_ = BiquadCoeffs::make_lp2(sample_rate_, cutoff);
    } else {
      aa_lp_c_ = BiquadCoeffs::identity();
    }
    if (semitones_ < 0) {
      down_hp_c_ = BiquadCoeffs::make_hp2(sample_rate_, 30.0);
      const double shelf_db = std::min(1.2, 0.28 * static_cast<double>(std::abs(semitones_)));
      pres_shelf_c_ = BiquadCoeffs::make_highshelf(sample_rate_, 3500.0, 0.707, shelf_db);
    } else {
      down_hp_c_ = BiquadCoeffs::identity();
      pres_shelf_c_ = BiquadCoeffs::identity();
    }
  }

  double min_trigger_up() const noexcept {
    const double rate_down = std::max(0.0, ratio_ - 1.0);
    return kMinSafeDelay + static_cast<double>(xfade_up_max_) * rate_down + 8.0;
  }

  void reinit_delay_state(bool clear_recent_buf) noexcept {
    if (clear_recent_buf) {
      constexpr size_t kClearLen = 4096u;
      for (size_t k = 0; k < kClearLen; ++k) {
        const size_t idx = (w_pos_ - k) & kBufMask;
        buf_l_[idx] = 0.0f;
        buf_r_[idx] = 0.0f;
      }
    }
    const double max_d = static_cast<double>(kBufSize - 64u);
    if (semitones_ <= 0) {
      delay_a_ = kMinSafeDelay;
    } else {
      delay_a_ = std::min(max_d, min_trigger_up() + 0.012 * sample_rate_);
    }
    delay_b_ = delay_a_;
    xfading_ = false;
    xfade_pos_ = 0;
    xfade_len_ = mono_xfade_min_;
    xfade_corr_ = 1.0;
    xfade_is_transient_ = false;
    est_period_ = std::round(0.010 * sample_rate_);
    locked_period_ = est_period_;
    has_locked_period_ = false;
    mono_mode_ = false;
    poly_miss_count_ = 0;
    est_nd_ = 0.5;
    est_countdown_ = est_interval_;
    was_active_ = (semitones_ != 0);
  }

  double read_hermite(const std::array<float, kBufSize>& buf, double delay_smp) const noexcept {
    const double max_d = static_cast<double>(kBufSize - 8u);
    const double d = std::clamp(delay_smp, 2.0, max_d);
    const double rpos = static_cast<double>(w_pos_) - d;
    const double rfloor = std::floor(rpos);
    const double frac = rpos - rfloor;
    const size_t i0 = static_cast<size_t>(static_cast<int64_t>(rfloor)) & kBufMask;
    const size_t im1 = (i0 - 1u) & kBufMask;
    const size_t i1 = (i0 + 1u) & kBufMask;
    const size_t i2 = (i0 + 2u) & kBufMask;
    return hermite4(static_cast<double>(buf[im1]), static_cast<double>(buf[i0]),
                    static_cast<double>(buf[i1]), static_cast<double>(buf[i2]), frac);
  }

  double eval_sq_diff(int ref_i, int sign, int lag_p, int clen, int step) const noexcept {
    const int cand_i = ref_i + sign * lag_p;
    double diff = 0.0;
    for (int j = 0; j < clen; j += step) {
      const size_t ia = (w_pos_ - static_cast<size_t>(cand_i + j)) & kBufMask;
      const size_t ib = (w_pos_ - static_cast<size_t>(ref_i + j)) & kBufMask;
      const double dl = static_cast<double>(buf_l_[ia]) - static_cast<double>(buf_l_[ib]);
      const double dr = static_cast<double>(buf_r_[ia]) - static_cast<double>(buf_r_[ib]);
      diff += dl * dl + dr * dr;
    }
    return diff;
  }

  double eval_nd(int ref_i, int sign, int lag_p, int clen, int step) const noexcept {
    const int cand_i = ref_i + sign * lag_p;
    double diff = 0.0;
    double energy = 0.0;
    for (int j = 0; j < clen; j += step) {
      const size_t ia = (w_pos_ - static_cast<size_t>(cand_i + j)) & kBufMask;
      const size_t ib = (w_pos_ - static_cast<size_t>(ref_i + j)) & kBufMask;
      const double la = static_cast<double>(buf_l_[ia]);
      const double lb = static_cast<double>(buf_l_[ib]);
      const double ra = static_cast<double>(buf_r_[ia]);
      const double rb = static_cast<double>(buf_r_[ib]);
      const double dl = la - lb;
      const double dr = ra - rb;
      diff += dl * dl + dr * dr;
      energy += la * la + lb * lb + ra * ra + rb * rb;
    }
    return (energy < 1.0e-12) ? 1.0 : (diff / energy);
  }

  // True YIN Cumulative Mean Normalized Difference Function (CMNDF) + Octave check
  double find_yin_period(double ref_delay, int sign, int p_lo, int p_hi,
                         int clen, double& out_cmndf) const noexcept {
    if (p_hi <= p_lo) {
      out_cmndf = 1.0;
      return static_cast<double>(p_lo);
    }
    const int ref_i = static_cast<int>(std::lround(ref_delay));
    double running_sum = 0.0;
    int count = 0;
    int best_p = p_lo;
    double best_cmndf = 2.0;

    int first_p = -1;
    double first_cmndf = 2.0;
    bool in_dip = false;

    for (int p = p_lo; p <= p_hi; p += kCoarseStep) {
      const double d = eval_sq_diff(ref_i, sign, p, clen, 6);
      running_sum += d;
      ++count;
      const double mean_d = running_sum / static_cast<double>(count);
      const double cmndf = (mean_d > 1.0e-12) ? (d / mean_d) : 1.0;

      if (cmndf < best_cmndf) {
        best_cmndf = cmndf;
        best_p = p;
      }
      if (first_p < 0) {
        if (!in_dip && cmndf < 0.14) {
          in_dip = true;
          first_cmndf = cmndf;
          first_p = p;
        }
      } else if (in_dip) {
        if (cmndf < first_cmndf) {
          first_cmndf = cmndf;
          first_p = p;
        } else if (cmndf > first_cmndf + 0.03) {
          in_dip = false;
        }
      }
    }

    int cp = (first_p >= p_lo) ? first_p : best_p;
    // Octave-error check: if 2 * cp is within range, check if true fundamental is at 2 * cp
    if (cp * 2 <= p_hi) {
      const double nd_1 = eval_nd(ref_i, sign, cp, clen, 4);
      const double nd_2 = eval_nd(ref_i, sign, cp * 2, clen, 4);
      if (nd_2 <= nd_1 + 0.04 || (nd_2 < 0.12 && nd_1 > 0.03)) {
        cp = cp * 2;
      }
    }

    const int f_lo = std::max(p_lo, cp - kCoarseStep - 2);
    const int f_hi = std::min(p_hi, cp + kCoarseStep + 2);
    int p0 = cp;
    double nd0 = 2.5;
    for (int p = f_lo; p <= f_hi; ++p) {
      const double nd = eval_nd(ref_i, sign, p, clen, 3);
      if (nd < nd0) {
        nd0 = nd;
        p0 = p;
      }
    }

    double p_exact = static_cast<double>(p0);
    if (p0 > p_lo && p0 < p_hi) {
      const double nd_m1 = eval_nd(ref_i, sign, p0 - 1, clen, 3);
      const double nd_p1 = eval_nd(ref_i, sign, p0 + 1, clen, 3);
      const double denom = nd_m1 - 2.0 * nd0 + nd_p1;
      if (denom > 1.0e-12) {
        p_exact += std::clamp(0.5 * (nd_m1 - nd_p1) / denom, -0.5, 0.5);
      }
    }
    out_cmndf = std::clamp(std::min(best_cmndf, nd0 * 1.5), 0.0, 2.0);
    return std::clamp(p_exact, static_cast<double>(p_lo), static_cast<double>(p_hi));
  }

  double find_best_poly_period(double ref_delay, int sign, int p_lo, int p_hi,
                               int clen, double& out_nd) const noexcept {
    if (p_hi <= p_lo) {
      out_nd = 0.5;
      return static_cast<double>(p_lo);
    }
    const int ref_i = static_cast<int>(std::lround(ref_delay));
    int best_p = p_lo;
    double best_nd = 2.5;
    for (int p = p_lo; p <= p_hi; p += kCoarseStep) {
      const double nd = eval_nd(ref_i, sign, p, clen, 4);
      if (nd < best_nd) {
        best_nd = nd;
        best_p = p;
      }
    }
    const int f_lo = std::max(p_lo, best_p - kCoarseStep);
    const int f_hi = std::min(p_hi, best_p + kCoarseStep);
    int p0 = best_p;
    double nd0 = 2.5;
    for (int p = f_lo; p <= f_hi; ++p) {
      const double nd = eval_nd(ref_i, sign, p, clen, 2);
      if (nd < nd0) {
        nd0 = nd;
        p0 = p;
      }
    }
    out_nd = std::clamp(nd0, 0.0, 2.0);
    return static_cast<double>(p0);
  }

  void trigger_down_mono_splice(double locked_p) noexcept {
    const int p_avail =
        std::min(p_max_ + 16, static_cast<int>(std::floor(delay_a_ - kMinSafeDelay)));
    if (p_avail < p_min_) {
      return;
    }

    // Fine-refine around locked_p (+/-8%) instead of re-searching from p_min_ (prevents T/2 jump)
    const int search_lo = std::max(p_min_, static_cast<int>(std::floor(locked_p * 0.92)));
    const int search_hi = std::min(p_avail, static_cast<int>(std::ceil(locked_p * 1.08)));
    double nd = 0.5;
    double p_ex = locked_p;
    if (search_hi >= search_lo) {
      const int ref_i = static_cast<int>(std::lround(delay_a_));
      int best_p = std::clamp(static_cast<int>(std::lround(locked_p)), search_lo, search_hi);
      double best_nd = 2.5;
      for (int p = search_lo; p <= search_hi; ++p) {
        const double v = eval_nd(ref_i, -1, p, mono_corr_len_, 3);
        if (v < best_nd) {
          best_nd = v;
          best_p = p;
        }
      }
      nd = std::clamp(best_nd, 0.0, 2.0);
      p_ex = static_cast<double>(best_p);
      if (best_p > search_lo && best_p < search_hi) {
        const double vm = eval_nd(ref_i, -1, best_p - 1, mono_corr_len_, 3);
        const double vp = eval_nd(ref_i, -1, best_p + 1, mono_corr_len_, 3);
        const double denom = vm - 2.0 * best_nd + vp;
        if (denom > 1.0e-12) {
          p_ex += std::clamp(0.5 * (vm - vp) / denom, -0.5, 0.5);
        }
      }
    }
    p_ex = std::clamp(p_ex, static_cast<double>(p_min_), static_cast<double>(p_avail));
    delay_b_ = std::max(kMinSafeDelay, delay_a_ - p_ex);
    xfade_corr_ = std::clamp(1.0 - nd, 0.0, 1.0);
    xfade_len_ = std::clamp(static_cast<int>(std::lround(0.65 * p_ex)), mono_xfade_min_,
                            mono_xfade_max_);
    xfade_pos_ = 0;
    xfading_ = true;
    xfade_is_transient_ = false;
  }

  void trigger_down_poly_splice() noexcept {
    const int hi =
        std::min(poly_p_max_, static_cast<int>(std::floor(delay_a_ - kMinSafeDelay)));
    if (hi < 32) {
      return;
    }
    const int lo = std::min(poly_p_min_, hi);
    double nd = 0.5;
    double p_ex = find_best_poly_period(delay_a_, -1, lo, hi, poly_corr_len_, nd);
    p_ex = std::clamp(p_ex, static_cast<double>(lo), static_cast<double>(hi));

    delay_b_ = std::max(kMinSafeDelay, delay_a_ - p_ex);
    xfade_corr_ = std::clamp(1.0 - nd, 0.0, 1.0);
    xfade_len_ =
        std::min(poly_xfade_smp_, std::max(64, static_cast<int>(std::lround(0.95 * p_ex))));
    xfade_pos_ = 0;
    xfading_ = true;
    xfade_is_transient_ = false;
  }

  void trigger_up_splice(double d_rate) noexcept {
    const double rate_down = std::max(1.0e-6, -d_rate);
    const int min_jump = std::max(
        p_min_,
        static_cast<int>(std::ceil(static_cast<double>(xfade_up_max_) * rate_down +
                                   0.003 * sample_rate_)));
    const double max_room = static_cast<double>(kBufSize - 64u) - delay_a_;
    if (max_room < 64.0) {
      return;
    }

    double nd = 0.5;
    double p_ex = 0.0;
    int xf_target = xfade_up_max_;

    if (mono_mode_ && has_locked_period_) {
      p_ex = locked_period_;
      nd = est_nd_;
      if (p_ex < static_cast<double>(min_jump) && p_ex > 1.0) {
        const int k = std::max(2, static_cast<int>(std::ceil(static_cast<double>(min_jump) / p_ex)));
        if (p_ex * static_cast<double>(k) <= max_room) {
          p_ex *= static_cast<double>(k);
        } else {
          p_ex = std::min(max_room, static_cast<double>(min_jump));
        }
      }
      xf_target =
          std::clamp(static_cast<int>(std::lround(0.65 * p_ex)), mono_xfade_min_, mono_xfade_max_);
    } else {
      const int poly_lo = std::min(std::max(min_jump, poly_p_min_), poly_p_max_);
      p_ex = find_best_poly_period(delay_a_, +1, poly_lo, poly_p_max_, poly_corr_len_, nd);
      xf_target = xfade_up_max_;
    }

    p_ex = std::min(p_ex, max_room);
    if (p_ex < 32.0) {
      return;
    }

    delay_b_ = delay_a_ + p_ex;
    xfade_corr_ = std::clamp(1.0 - nd, 0.0, 1.0);
    const int safe_xf = std::max(
        16, static_cast<int>(std::floor((delay_a_ - kMinSafeDelay) / rate_down)));
    const int cap_period = std::max(16, static_cast<int>(std::lround(0.8 * p_ex)));
    xfade_len_ = std::min({xf_target, safe_xf, cap_period});
    xfade_pos_ = 0;
    xfading_ = true;
    xfade_is_transient_ = false;
  }

  double sample_rate_ = 48000.0;
  int semitones_ = 0;
  double ratio_ = 1.0;

  int p_min_ = 106;
  int p_max_ = 936;
  int poly_p_min_ = 672;
  int poly_p_max_ = 1632;
  double poly_glide_smp_ = 1728.0;
  int poly_xfade_smp_ = 1344;
  int mono_corr_len_ = 864;
  int poly_corr_len_ = 960;
  int xfade_transient_ = 192;
  int mono_xfade_min_ = 384;
  int mono_xfade_max_ = 672;
  int xfade_up_max_ = 672;
  int est_interval_ = 384;
  int silence_hold_len_ = 960;
  int cooldown_len_ = 2880;
  bool was_active_ = false;

  double env_fast_ = 0.0;
  double env_slow_ = 0.0;
  double env_fast_atk_ = 0.04;
  double env_fast_rel_ = 0.002;
  double env_slow_atk_ = 0.001;
  double env_slow_rel_ = 0.0004;
  int silence_count_ = 0;
  int transient_cooldown_ = 0;

  BiquadCoeffs aa_lp_c_{};
  BiquadCoeffs down_hp_c_{};
  BiquadCoeffs pres_shelf_c_{};
  BiquadState aa_lp_l_{};
  BiquadState aa_lp_r_{};
  BiquadState down_hp_l_{};
  BiquadState down_hp_r_{};
  BiquadState pres_shelf_l_{};
  BiquadState pres_shelf_r_{};

  OnePoleSmoother wet_smoother_;
  std::array<float, kBufSize> buf_l_{};
  std::array<float, kBufSize> buf_r_{};
  size_t w_pos_ = 0u;

  double delay_a_ = kMinSafeDelay;
  double delay_b_ = kMinSafeDelay;
  bool xfading_ = false;
  bool xfade_is_transient_ = false;
  int xfade_pos_ = 0;
  int xfade_len_ = 384;
  double xfade_corr_ = 1.0;

  double est_period_ = 480.0;
  double locked_period_ = 480.0;
  bool has_locked_period_ = false;
  bool mono_mode_ = false;
  int poly_miss_count_ = 0;
  double est_nd_ = 0.5;
  int est_countdown_ = 0;
};

}  // namespace rt_amp::dsp
