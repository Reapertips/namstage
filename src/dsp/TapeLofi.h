#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

#include "dsp/Biquad.h"

namespace rt_amp::dsp {

// Zero-allocation, musical Lo-Fi / Tape Machine DSP inspired by Strymon Deco,
// Chase Bliss Generation Loss MKII, and Fairfield Shallow Water.
// Modes:
//   0 = Reel     (Studio 15 IPS tape glue: warm asymmetric sat, gentle wow, open top)
//   1 = Cassette (Portastudio warmth: chewy mids, rolled-off highs, wow+flutter, soft hiss)
//   2 = VHS      (Gen Loss / Shallow Water: organic random warble, micro-dropouts, crinkles)
//   3 = Radio    (Vintage AM / tube tabletop radio: 24 dB/oct bandpass, cone peak, warm broadcast glue)
class TapeLofi {
 public:
  static constexpr double kPi = 3.14159265358979323846;
  static constexpr size_t kDelayMask = 4095u;
  static constexpr size_t kDelaySize = kDelayMask + 1u;

  void prepare(double sample_rate) noexcept {
    sample_rate_ = std::max(22050.0, sample_rate);
    mix_smoother_.set_tau(0.018, sample_rate_);
    wet_smoother_.set_tau(0.018, sample_rate_);
    drive_smoother_.set_tau(0.020, sample_rate_);
    warble_smoother_.set_tau(0.025, sample_rate_);
    tone_smoother_.set_tau(0.022, sample_rate_);
    wear_smoother_.set_tau(0.025, sample_rate_);

    // Random-walk lowpass coefficients for organic non-periodic pitch drift
    rand_lp_slow_ = 1.0 - std::exp(-2.0 * kPi * 1.15 / sample_rate_);
    rand_lp_fast_ = 1.0 - std::exp(-2.0 * kPi * 6.5 / sample_rate_);
    env_atk_ = 1.0 - std::exp(-1.0 / (0.008 * sample_rate_));
    env_rel_ = 1.0 - std::exp(-1.0 / (0.280 * sample_rate_));
    drop_atk_ = 1.0 - std::exp(-1.0 / (0.012 * sample_rate_));
    drop_rel_ = 1.0 - std::exp(-1.0 / (0.085 * sample_rate_));

    hiss_hp_c_ = BiquadCoeffs::make_hp2(sample_rate_, 1400.0, 0.707);
    hiss_lp_c_ = BiquadCoeffs::make_lp2(sample_rate_, 7200.0, 0.707);
    dc_hp_c_ = BiquadCoeffs::make_hp2(sample_rate_, 22.0, 0.707);
    cassette_bump_c_ = BiquadCoeffs::make_peak(sample_rate_, 170.0, 0.75, 2.2);
    radio_cone_c_ = BiquadCoeffs::make_peak(sample_rate_, 1350.0, 1.55, 4.2);
    radio_hiss_hp_c_ = BiquadCoeffs::make_hp2(sample_rate_, 650.0, 0.707);
    radio_hiss_lp_c_ = BiquadCoeffs::make_lp2(sample_rate_, 2900.0, 0.85);

    update_filter_coeffs(mode_, tone_pct_);
    reset();
    snap_targets();
  }

  void reset() noexcept {
    for (int ch = 0; ch < 2; ++ch) {
      delay_buf_[ch].fill(0.0);
      hp_s_[ch].reset();
      lp_s_[ch].reset();
      hp2_s_[ch].reset();
      lp2_s_[ch].reset();
      bump_s_[ch].reset();
      dc_s_[ch].reset();
      hiss_hp_s_[ch].reset();
      hiss_lp_s_[ch].reset();
      drop_lp_s_[ch].reset();
      rand_drift_target_[ch] = 0.0;
      rand_drift_val_[ch] = 0.0;
      rand_flutter_val_[ch] = 0.0;
      drop_gain_[ch] = 1.0;
      drop_target_[ch] = 1.0;
      drop_hold_samples_[ch] = 0;
      radio_fade_gain_[ch] = 1.0;
    }
    write_pos_ = 0;
    wow_phase_ = 0.0;
    flutter_phase_ = 0.0;
    sig_env_ = 0.0;
    rng_state_ = 0x5EED1984u;
  }

  void set_enabled(bool enabled) noexcept { enabled_ = enabled; }
  void set_mode(int mode) noexcept { mode_ = std::clamp(mode, 0, 3); }
  void set_drive_pct(double pct) noexcept { drive_pct_ = std::clamp(pct, 0.0, 100.0); }
  void set_warble_pct(double pct) noexcept { warble_pct_ = std::clamp(pct, 0.0, 100.0); }
  void set_tone_pct(double pct) noexcept { tone_pct_ = std::clamp(pct, 0.0, 100.0); }
  void set_wear_pct(double pct) noexcept { wear_pct_ = std::clamp(pct, 0.0, 100.0); }
  void set_mix_pct(double pct) noexcept { mix_pct_ = std::clamp(pct, 0.0, 100.0); }
  void set_stereo(bool stereo) noexcept { stereo_ = stereo; }

  void snap_targets() noexcept {
    mix_smoother_.snap(enabled_ ? 1.0 : 0.0);
    wet_smoother_.snap(mix_pct_ / 100.0);
    drive_smoother_.snap(drive_pct_ / 100.0);
    warble_smoother_.snap(warble_pct_ / 100.0);
    tone_smoother_.snap(tone_pct_ / 100.0);
    wear_smoother_.snap(wear_pct_ / 100.0);
    update_filter_coeffs(mode_, tone_pct_);
    last_filter_mode_ = mode_;
    last_filter_tone_ = tone_pct_;
  }

  void process(const float* in_l,
               const float* in_r,
               float* out_l,
               float* out_r,
               uint32_t nframes) noexcept {
    const double target_en = enabled_ ? 1.0 : 0.0;
    const double target_wet = mix_pct_ / 100.0;
    const double target_drv = drive_pct_ / 100.0;
    const double target_wrb = warble_pct_ / 100.0;
    const double target_ton = tone_pct_ / 100.0;
    const double target_wer = wear_pct_ / 100.0;

    if (!enabled_ && mix_smoother_.settled(0.0)) {
      if (out_l != in_l) {
        for (uint32_t i = 0; i < nframes; ++i) out_l[i] = sanitize_sample(in_l[i]);
      }
      if (out_r != in_r) {
        for (uint32_t i = 0; i < nframes; ++i) out_r[i] = sanitize_sample(in_r[i]);
      }
      return;
    }

    const int m = mode_;
    // Base wow & flutter rates per tape machine character
    double wow_hz = 0.48;
    double flut_hz = 4.6;
    double max_mod_ms = 2.4;
    double base_delay_ms = 3.5;
    if (m == 1) {  // Cassette
      wow_hz = 0.68;
      flut_hz = 6.2;
      max_mod_ms = 4.2;
      base_delay_ms = 5.5;
    } else if (m == 2) {  // VHS
      wow_hz = 0.52;
      flut_hz = 7.4;
      max_mod_ms = 6.2;
      base_delay_ms = 7.5;
    } else if (m == 3) {  // Radio
      wow_hz = 0.38;
      flut_hz = 5.0;
      max_mod_ms = 1.8;
      base_delay_ms = 2.8;
    }

    const double wow_inc = 2.0 * kPi * wow_hz / sample_rate_;
    const double flut_inc = 2.0 * kPi * flut_hz / sample_rate_;
    const double base_delay_smp = base_delay_ms * 0.001 * sample_rate_;
    const double max_mod_smp = max_mod_ms * 0.001 * sample_rate_;
    const bool stereo_mod = stereo_;

    for (uint32_t i = 0; i < nframes; ++i) {
      const double en = mix_smoother_.next(target_en);
      const double wet_amt = wet_smoother_.next(target_wet);
      const double drv = drive_smoother_.next(target_drv);
      const double wrb = warble_smoother_.next(target_wrb);
      const double ton = tone_smoother_.next(target_ton);
      const double wer = wear_smoother_.next(target_wer);

      if ((i & 15u) == 0u) {
        const double ton_pct = ton * 100.0;
        if (m != last_filter_mode_ || std::abs(ton_pct - last_filter_tone_) > 0.15) {
          update_filter_coeffs(m, ton_pct);
          last_filter_mode_ = m;
          last_filter_tone_ = ton_pct;
        }
      }

      const double raw_l = static_cast<double>(sanitize_sample(in_l[i]));
      const double raw_r = static_cast<double>(sanitize_sample(in_r[i]));

      // Track input envelope so hiss/crinkle breathes with playing and stays quiet in silence
      const double pk = std::max(std::abs(raw_l), std::abs(raw_r));
      sig_env_ += ((pk > sig_env_) ? env_atk_ : env_rel_) * (pk - sig_env_);
      const double noise_gate = std::clamp((sig_env_ - 0.0008) / 0.012, 0.0, 1.0);

      // Advance organic wow/flutter oscillators + random-walk drift
      wow_phase_ += wow_inc;
      if (wow_phase_ >= 2.0 * kPi) wow_phase_ -= 2.0 * kPi;
      flutter_phase_ += flut_inc;
      if (flutter_phase_ >= 2.0 * kPi) flutter_phase_ -= 2.0 * kPi;

      if ((i & 31u) == 0u) {
        // Slowly evolving random drift target (gives Shallow Water / Gen Loss alive feel)
        if (next_rand_01() < 0.08) {
          rand_drift_target_[0] = next_rand_bipolar();
        }
        if (stereo_mod) {
          if (next_rand_01() < 0.08) {
            rand_drift_target_[1] = next_rand_bipolar();
          }
        } else {
          rand_drift_target_[1] = rand_drift_target_[0];
        }
      }

      double ch_in[2] = {raw_l, raw_r};
      double ch_out[2] = {raw_l, raw_r};

      for (int ch = 0; ch < 2; ++ch) {
        // 1) Write input into fractional delay line for pitch warble
        delay_buf_[ch][write_pos_] = ch_in[ch];

        // Smooth random drift + fast micro-flutter
        if (ch == 0 || stereo_mod) {
          rand_drift_val_[ch] += rand_lp_slow_ * (rand_drift_target_[ch] - rand_drift_val_[ch]);
          const double fast_n = next_rand_bipolar();
          rand_flutter_val_[ch] += rand_lp_fast_ * (fast_n - rand_flutter_val_[ch]);
        } else {
          rand_drift_val_[1] = rand_drift_val_[0];
          rand_flutter_val_[1] = rand_flutter_val_[0];
        }

        const double ph_off = (ch == 1 && stereo_mod) ? 1.45 : 0.0;
        const double wow_sin = std::sin(wow_phase_ + ph_off);
        const double flut_sin = std::sin(flutter_phase_ + ph_off * 1.7);

        // Combine periodic wow + organic random walk + flutter according to mode
        double mod_sig = 0.0;
        if (m == 0) {  // Reel: smooth gentle wow
          mod_sig = 0.65 * wow_sin + 0.25 * rand_drift_val_[ch] + 0.10 * flut_sin;
        } else if (m == 1) {  // Cassette: classic wow + flutter + touch of drift
          mod_sig = 0.45 * wow_sin + 0.35 * rand_drift_val_[ch] + 0.20 * flut_sin;
        } else if (m == 2) {  // VHS: heavily organic random warble + flutter
          mod_sig = 0.20 * wow_sin + 0.55 * rand_drift_val_[ch] + 0.25 * rand_flutter_val_[ch];
        } else {  // Radio: subtle tuning drift
          mod_sig = 0.50 * rand_drift_val_[ch] + 0.50 * wow_sin;
        }

        // Wear also nudges instability slightly in VHS/Cassette
        const double eff_wrb = std::clamp(wrb + ((m == 2) ? 0.22 * wer : 0.0), 0.0, 1.15);
        const double mod_depth = eff_wrb * eff_wrb * max_mod_smp;
        const double delay_smp = std::clamp(base_delay_smp + mod_sig * mod_depth, 1.0,
                                            static_cast<double>(kDelaySize - 4u));
        double y = read_delay_cubic(ch, delay_smp);

        // 2) Warm Saturation / Broadcast Tube Limiter (asymmetric even + odd harmonics)
        if (m == 3) {
          // Gentle AM broadcast AGC leveling before warm speaker tube saturation
          const double agc_gain = 1.0 / (1.0 + 1.8 * sig_env_);
          y *= agc_gain * (1.15 + 0.45 * drv);
          const double pre_gain = 1.0 + drv * 3.0;
          const double bias = 0.07 * (0.35 + drv);
          const double shaped = std::tanh((y * pre_gain) + bias) - std::tanh(bias);
          y = shaped / (1.0 + drv * 1.05);
          y = dc_s_[ch].process(y + kAntiDenorm, dc_hp_c_);
        } else {
          const double sat_amt = drv * ((m == 1) ? 1.15 : 1.0);
          if (sat_amt > 0.002) {
            const double pre_gain = 1.0 + sat_amt * 4.2;
            const double bias = 0.09 * sat_amt;
            const double shaped = std::tanh((y * pre_gain) + bias) - std::tanh(bias);
            const double norm = 1.0 / (1.0 + sat_amt * 1.35);
            y = shaped * norm;
            y = dc_s_[ch].process(y + kAntiDenorm, dc_hp_c_);
          }
        }

        // 3) Mode-specific bandwidth & speaker/tape voicing
        if (m == 1) {
          y = bump_s_[ch].process(y + kAntiDenorm, cassette_bump_c_);
        } else if (m == 3) {
          // Small tabletop radio paper-cone resonance
          y = bump_s_[ch].process(y + kAntiDenorm, radio_cone_c_);
        }
        y = hp_s_[ch].process(y + kAntiDenorm, hp_c_);
        y = lp_s_[ch].process(y + kAntiDenorm, lp_c_);
        if (m == 3) {
          // Cascaded 24 dB/oct AM broadcast bandpass for authentic warm cabinet focus
          y = hp2_s_[ch].process(y + kAntiDenorm, hp_c_);
          y = lp2_s_[ch].process(y + kAntiDenorm, lp_c_);
        }

        // 4) Mode-specific Wear: AM reception static/breakup (Radio), Dropouts (VHS), Hiss/Dust (Reel/Cassette)
        if (m == 3 && wer > 0.02) {
          // Vintage AM pocket-radio speaker breakup + organic reception drift as Wear increases
          const double spk_drive = 1.0 + 3.2 * wer * wer;
          const double spk_bias = 0.12 * wer;
          y = (std::tanh(y * spk_drive + spk_bias) - std::tanh(spk_bias)) / (1.0 + 1.35 * wer * wer);
          const double fade_target = 1.0 - 0.42 * wer * (0.5 + 0.5 * rand_drift_val_[ch]);
          radio_fade_gain_[ch] += rand_lp_slow_ * 3.5 * (fade_target - radio_fade_gain_[ch]);
          y *= std::clamp(radio_fade_gain_[ch], 0.45, 1.05);
        } else if (m == 2 && wer > 0.02) {
          // VHS micro-dropouts: occasional brief smooth volume dip + momentary HF dulling
          if (ch == 0 || stereo_mod) {
            if (drop_hold_samples_[ch] > 0) {
              --drop_hold_samples_[ch];
              if (drop_hold_samples_[ch] == 0) {
                drop_target_[ch] = 1.0;
              }
            } else {
              // Probability scales smoothly with Wear^2 (~0.3 to ~3.5 dropouts/sec at high Wear)
              const double p_drop = (wer * wer * 3.2) / sample_rate_;
              if (next_rand_01() < p_drop) {
                const double depth = 0.22 + 0.55 * wer * next_rand_01();
                drop_target_[ch] = std::clamp(1.0 - depth, 0.18, 0.92);
                drop_hold_samples_[ch] =
                    static_cast<int>((0.018 + 0.075 * next_rand_01()) * sample_rate_);
              }
            }
            const double dc = (drop_target_[ch] < drop_gain_[ch]) ? drop_atk_ : drop_rel_;
            drop_gain_[ch] += dc * (drop_target_[ch] - drop_gain_[ch]);
          } else {
            drop_gain_[1] = drop_gain_[0];
          }
          const double dull = drop_lp_s_[ch].process(y + kAntiDenorm, drop_lp_c_);
          const double dull_mix = std::clamp((1.0 - drop_gain_[ch]) * 1.6, 0.0, 1.0);
          y = (y + dull_mix * (dull - y)) * drop_gain_[ch];
        }

        // Musical tape hiss / authentic AM radio static + crackle (gated softly so silence stays clean)
        if (wer > 0.02 && noise_gate > 0.001) {
          const double wn = next_rand_bipolar();
          double hiss = 0.0;
          if (m == 3) {
            // Warm band-limited AM static inside the radio speaker bandwidth + crackle bursts
            double radio_src = wn;
            const double p_burst = (wer * wer * 14.0) / sample_rate_;
            if (next_rand_01() < p_burst) {
              radio_src += next_rand_bipolar() * (2.5 + 3.5 * wer);
            }
            hiss = hiss_lp_s_[ch].process(
                hiss_hp_s_[ch].process(radio_src + kAntiDenorm, radio_hiss_hp_c_), radio_hiss_lp_c_);
            const double am_amt = (0.008 + 0.024 * wer) * wer;
            y += hiss * am_amt * noise_gate;
          } else {
            hiss = hiss_lp_s_[ch].process(
                hiss_hp_s_[ch].process(wn + kAntiDenorm, hiss_hp_c_), hiss_lp_c_);
            const double hiss_base = (m == 0) ? 0.0012 : ((m == 1) ? 0.0038 : 0.0045);
            double noise_add = hiss * hiss_base * wer * noise_gate;
            if ((m == 1 || m == 2) && wer > 0.25) {
              const double p_pop = (wer * wer * 4.5) / sample_rate_;
              if (next_rand_01() < p_pop) {
                noise_add += next_rand_bipolar() * 0.028 * wer * noise_gate;
              }
            }
            y += noise_add;
          }
        }

        ch_out[ch] = y;
      }

      write_pos_ = (write_pos_ + 1u) & kDelayMask;

      // Blend: Mix 0% = dry, 50% = 1:1 (Deco-style lush tape double/chorus), 100% = full wet
      const double dry_g = (wet_amt <= 0.5) ? 1.0 : (1.0 - 2.0 * (wet_amt - 0.5));
      const double wet_g = (wet_amt <= 0.5) ? (2.0 * wet_amt) : 1.0;
      // Gentle compensation at 50% so 1:1 blend doesn't jump +6 dB
      const double comp = 1.0 - 0.26 * (1.0 - std::abs(2.0 * wet_amt - 1.0));
      const double mixed_l = (raw_l * dry_g + ch_out[0] * wet_g) * comp;
      const double mixed_r = (raw_r * dry_g + ch_out[1] * wet_g) * comp;

      const double fl = raw_l + en * (mixed_l - raw_l);
      const double fr = raw_r + en * (mixed_r - raw_r);
      out_l[i] = static_cast<float>(sanitize_double(fl));
      out_r[i] = static_cast<float>(sanitize_double(fr));
    }
  }

 private:
  void update_filter_coeffs(int mode, double tone_pct) noexcept {
    const double t = std::clamp(tone_pct / 100.0, 0.0, 1.0);
    double hp_hz = 28.0;
    double lp_hz = 18000.0;
    double hp_q = 0.707;
    double lp_q = 0.707;

    if (mode == 0) {  // Reel: wide studio bandwidth
      hp_hz = 55.0 - 27.0 * t;  // 55 Hz -> 28 Hz
      lp_hz = 6500.0 * std::pow(19000.0 / 6500.0, t);
    } else if (mode == 1) {  // Cassette: warm rolled-off highs
      hp_hz = 140.0 * std::pow(45.0 / 140.0, t);
      lp_hz = 2800.0 * std::pow(12500.0 / 2800.0, t);
      lp_q = 0.78;
    } else if (mode == 2) {  // VHS: nostalgic mid-focused bandwidth
      hp_hz = 230.0 * std::pow(65.0 / 230.0, t);
      lp_hz = 2100.0 * std::pow(9200.0 / 2100.0, t);
      lp_q = 0.85;
    } else {  // Radio: warm vintage AM tabletop broadcast bandpass (24 dB/oct cascaded)
      hp_hz = 460.0 * std::pow(260.0 / 460.0, t);    // 460 Hz (dark) -> 260 Hz (open)
      lp_hz = 2100.0 * std::pow(4600.0 / 2100.0, t); // 2.1 kHz (pocket AM) -> 4.6 kHz (hi-fi AM)
      hp_q = 0.78;
      lp_q = 0.82;
    }

    hp_c_ = BiquadCoeffs::make_hp2(sample_rate_, std::clamp(hp_hz, 20.0, 1200.0), hp_q);
    lp_c_ = BiquadCoeffs::make_lp2(sample_rate_, std::clamp(lp_hz, 1000.0, 0.45 * sample_rate_), lp_q);
    drop_lp_c_ = BiquadCoeffs::make_lp2(sample_rate_, 1100.0, 0.707);
  }

  double read_delay_cubic(int ch, double delay_smp) const noexcept {
    const double rp = static_cast<double>(write_pos_) - delay_smp;
    const double fl = std::floor(rp);
    const double f = rp - fl;
    const int64_t i1 = static_cast<int64_t>(fl);
    const auto& buf = delay_buf_[ch];
    const double y0 = buf[static_cast<size_t>(i1 - 1) & kDelayMask];
    const double y1 = buf[static_cast<size_t>(i1) & kDelayMask];
    const double y2 = buf[static_cast<size_t>(i1 + 1) & kDelayMask];
    const double y3 = buf[static_cast<size_t>(i1 + 2) & kDelayMask];
    const double c0 = y1;
    const double c1 = 0.5 * (y2 - y0);
    const double c2 = y0 - 2.5 * y1 + 2.0 * y2 - 0.5 * y3;
    const double c3 = 0.5 * (y3 - y0) + 1.5 * (y1 - y2);
    return ((c3 * f + c2) * f + c1) * f + c0;
  }

  uint32_t next_u32() noexcept {
    uint32_t x = rng_state_;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    rng_state_ = x;
    return x;
  }

  double next_rand_01() noexcept {
    return static_cast<double>(next_u32() & 0x00FFFFFFu) * (1.0 / 16777216.0);
  }

  double next_rand_bipolar() noexcept {
    return next_rand_01() * 2.0 - 1.0;
  }

  double sample_rate_ = 48000.0;
  bool enabled_ = true;
  int mode_ = 1;  // Cassette default
  double drive_pct_ = 35.0;
  double warble_pct_ = 32.0;
  double tone_pct_ = 60.0;
  double wear_pct_ = 25.0;
  double mix_pct_ = 100.0;
  bool stereo_ = true;

  OnePoleSmoother mix_smoother_{};
  OnePoleSmoother wet_smoother_{};
  OnePoleSmoother drive_smoother_{};
  OnePoleSmoother warble_smoother_{};
  OnePoleSmoother tone_smoother_{};
  OnePoleSmoother wear_smoother_{};

  double rand_lp_slow_ = 0.00015;
  double rand_lp_fast_ = 0.00085;
  double env_atk_ = 0.0026;
  double env_rel_ = 0.000074;
  double drop_atk_ = 0.0017;
  double drop_rel_ = 0.00024;

  BiquadCoeffs hp_c_{};
  BiquadCoeffs lp_c_{};
  BiquadCoeffs dc_hp_c_{};
  BiquadCoeffs cassette_bump_c_{};
  BiquadCoeffs radio_cone_c_{};
  BiquadCoeffs hiss_hp_c_{};
  BiquadCoeffs hiss_lp_c_{};
  BiquadCoeffs radio_hiss_hp_c_{};
  BiquadCoeffs radio_hiss_lp_c_{};
  BiquadCoeffs drop_lp_c_{};
  int last_filter_mode_ = -1;
  double last_filter_tone_ = -1.0;

  std::array<std::array<double, kDelaySize>, 2> delay_buf_{};
  size_t write_pos_ = 0;

  std::array<BiquadState, 2> hp_s_{};
  std::array<BiquadState, 2> lp_s_{};
  std::array<BiquadState, 2> hp2_s_{};
  std::array<BiquadState, 2> lp2_s_{};
  std::array<BiquadState, 2> bump_s_{};
  std::array<BiquadState, 2> dc_s_{};
  std::array<BiquadState, 2> hiss_hp_s_{};
  std::array<BiquadState, 2> hiss_lp_s_{};
  std::array<BiquadState, 2> drop_lp_s_{};

  double wow_phase_ = 0.0;
  double flutter_phase_ = 0.0;
  double sig_env_ = 0.0;
  uint32_t rng_state_ = 0x5EED1984u;

  std::array<double, 2> rand_drift_target_{0.0, 0.0};
  std::array<double, 2> rand_drift_val_{0.0, 0.0};
  std::array<double, 2> rand_flutter_val_{0.0, 0.0};
  std::array<double, 2> drop_gain_{1.0, 1.0};
  std::array<double, 2> drop_target_{1.0, 1.0};
  std::array<int, 2> drop_hold_samples_{0, 0};
  std::array<double, 2> radio_fade_gain_{1.0, 1.0};
};

}  // namespace rt_amp::dsp
