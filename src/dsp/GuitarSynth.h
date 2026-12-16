#pragma once

#include "dsp/Biquad.h"
#include "dsp/PitchTracker.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

namespace rt_amp::dsp {

// Zero-allocation Guitar Synth inspired by Neural DSP Archetype: Rabea (Overlord) & Boss SY-1.
// Modes 0..4 (Monophonic): Full-rate 48 kHz Bitstream Autocorrelation (BACF) + VCA pick retrigger +
//   PolyBLEP anti-aliased oscillators (with 3-voice stereo Wide) + ZDF 24 dB/oct Moog ladder filter.
// Mode 5 (Poly Synth): Zero-latency polyphonic guitar-to-synth waveshaping engine (plays full
//   6-string chords and fast arpeggios with 0 ms latency!) + ZDF 24 dB/oct ladder + stereo ensemble.
// Modes:
//   0 = Mono Lead   (Rich dual saw + sub square, punchy analog filter sweep)
//   1 = 8-Bit       (Authentic Game Boy DMG-01 25% pulse + 50% sub-octave square + subtle chip DAC)
//   2 = Sub Bass    (Fat pulse/square + deep -12 st sub, tight resonant low-pass)
//   3 = Super Saw   (Thick detuned multi-saw stack, lush wide cinematic synth)
//   4 = Fifths      (Osc 1 Saw + Osc 2 locked +7 semitones perfect fifth for prog/synthwave leads)
//   5 = Poly Synth  (Zero-latency polyphonic chord synth with analog saw/pulse shaping + stereo chorus)
class GuitarSynth {
 public:
  static constexpr double kPi = 3.14159265358979323846;
  static constexpr size_t kPolyChorusCap = 2048u;
  static constexpr size_t kPolyChorusMask = kPolyChorusCap - 1u;

  void prepare(double sample_rate) noexcept {
    sample_rate_ = std::max(22050.0, sample_rate);
    tracker_.prepare(sample_rate_);

    en_smoother_.set_tau(0.015, sample_rate_);
    mix_smoother_.set_tau(0.015, sample_rate_);
    cutoff_smoother_.set_tau(0.014, sample_rate_);
    reso_smoother_.set_tau(0.014, sample_rate_);
    env_depth_smoother_.set_tau(0.018, sample_rate_);
    sub_smoother_.set_tau(0.018, sample_rate_);

    dc_hp_c_ = BiquadCoeffs::make_hp2(sample_rate_, 26.0, 0.707);
    poly_sub_lp_c_ = BiquadCoeffs::make_lp2(sample_rate_, 260.0, 0.85);
    poly_pre_hp_c_ = BiquadCoeffs::make_hp2(sample_rate_, 65.0, 0.707);
    fenv_atk_ = 1.0 - std::exp(-1.0 / (0.0035 * sample_rate_));
    fenv_dec_ = 1.0 - std::exp(-1.0 / (0.240 * sample_rate_));
    amp_atk_ = 1.0 - std::exp(-1.0 / (0.0022 * sample_rate_));
    amp_rel_ = 1.0 - std::exp(-1.0 / (0.065 * sample_rate_));

    poly_env_atk_ = 1.0 - std::exp(-1.0 / (0.0025 * sample_rate_));
    poly_env_rel_ = 1.0 - std::exp(-1.0 / (0.085 * sample_rate_));
    poly_fast_atk_ = 1.0 - std::exp(-1.0 / (0.0015 * sample_rate_));
    poly_fast_rel_ = 1.0 - std::exp(-1.0 / (0.020 * sample_rate_));
    poly_slow_c_ = 1.0 - std::exp(-1.0 / (0.040 * sample_rate_));
    poly_lfo_inc_ = (2.0 * kPi * 0.72) / sample_rate_;

    reset();
    snap_targets();
  }

  void reset() noexcept {
    tracker_.reset();
    osc_phase_.fill(0.0);
    osc2_phase_.fill(0.0);
    for (int ch = 0; ch < 2; ++ch) {
      ladder_s_[ch].fill(0.0);
      dc_s_[ch].reset();
      poly_chorus_buf_[ch].fill(0.0f);
    }
    poly_pre_hp_.reset();
    poly_sub_lp_.reset();
    poly_chorus_w_ = 0;
    poly_lfo_phase_ = 0.0;
    poly_env_ = 0.0;
    poly_fast_env_ = 0.0;
    poly_slow_env_ = 0.0;
    poly_retrig_cd_ = 0;

    glide_midi_ = 45.0;
    glide_initialized_ = false;
    filter_env_ = 0.0;
    filter_env_stage_ = 0;
    synth_amp_ = 0.0;
  }

  void set_enabled(bool enabled) noexcept { enabled_ = enabled; }
  void set_mode(int mode) noexcept { mode_ = std::clamp(mode, 0, 5); }
  void set_cutoff_hz(double hz) noexcept { cutoff_hz_ = std::clamp(hz, 80.0, 14000.0); }
  void set_reso_pct(double pct) noexcept { reso_pct_ = std::clamp(pct, 0.0, 100.0); }
  void set_env_pct(double pct) noexcept { env_pct_ = std::clamp(pct, 0.0, 100.0); }
  void set_glide_pct(double pct) noexcept { glide_pct_ = std::clamp(pct, 0.0, 100.0); }
  void set_sub_pct(double pct) noexcept { sub_pct_ = std::clamp(pct, 0.0, 100.0); }
  void set_mix_pct(double pct) noexcept { mix_pct_ = std::clamp(pct, 0.0, 100.0); }
  void set_unison(bool wide) noexcept { unison_ = wide; }

  void snap_targets() noexcept {
    en_smoother_.snap(enabled_ ? 1.0 : 0.0);
    mix_smoother_.snap(mix_pct_ / 100.0);
    cutoff_smoother_.snap(cutoff_hz_);
    reso_smoother_.snap(reso_pct_ / 100.0);
    env_depth_smoother_.snap(env_pct_ / 100.0);
    sub_smoother_.snap(sub_pct_ / 100.0);
  }

  void process(const float* in_l,
               const float* in_r,
               float* out_l,
               float* out_r,
               uint32_t nframes) noexcept {
    const double target_en = enabled_ ? 1.0 : 0.0;
    const double target_mix = mix_pct_ / 100.0;
    const double target_cut = cutoff_hz_;
    const double target_res = reso_pct_ / 100.0;
    const double target_env = env_pct_ / 100.0;
    const double target_sub = sub_pct_ / 100.0;

    if (!enabled_ && en_smoother_.settled(0.0)) {
      if (out_l != in_l) {
        for (uint32_t i = 0; i < nframes; ++i) out_l[i] = sanitize_sample(in_l[i]);
      }
      if (out_r != in_r) {
        for (uint32_t i = 0; i < nframes; ++i) out_r[i] = sanitize_sample(in_r[i]);
      }
      return;
    }

    const int m = mode_;
    const bool is_poly = (m == 5);
    const bool is_8bit = (m == 1);
    const bool wide = unison_;

    // Glide time in MIDI space: 0% = instant snap (0.5 ms), 100% = lush 220 ms portamento
    const double g_norm = glide_pct_ / 100.0;
    const double glide_sec = (g_norm < 0.01) ? 0.0005 : (0.002 + g_norm * g_norm * 0.22);
    const double glide_c = 1.0 - std::exp(-1.0 / (glide_sec * sample_rate_));

    // Mode-specific Osc 2 interval ratio for monophonic modes
    const double osc2_ratio = (m == 4) ? 1.4983070768766815 : ((m == 3) ? 2.0 : 0.5);

    // 3-voice stereo Wide detune multipliers
    const double detune_cents = (m == 3) ? 11.0 : (is_8bit ? 5.5 : 7.0);
    const double det_up = std::pow(2.0, detune_cents / 1200.0);
    const double det_dn = std::pow(2.0, -detune_cents / 1200.0);
    const double voice_ratios[3] = {1.0, det_dn, det_up};

    for (uint32_t i = 0; i < nframes; ++i) {
      const double en = en_smoother_.next(target_en);
      const double wet_amt = mix_smoother_.next(target_mix);
      const double base_cut = cutoff_smoother_.next(target_cut);
      const double res_norm = reso_smoother_.next(target_res);
      const double env_depth = env_depth_smoother_.next(target_env);
      const double sub_lvl = sub_smoother_.next(target_sub);

      const double raw_l = static_cast<double>(sanitize_sample(in_l[i]));
      const double raw_r = static_cast<double>(sanitize_sample(in_r[i]));
      const double mono_in = 0.5 * (raw_l + raw_r);

      double syn_l = 0.0;
      double syn_r = 0.0;

      if (is_poly) {
        // =========================================================================
        // MODE 5: ZERO-LATENCY POLY SYNTH (Boss SY-1 / Roland GR-300 style)
        // Direct polyphonic guitar-to-synth harmonic waveshaping + ZDF Moog ladder
        // =========================================================================
        const double hp_in = poly_pre_hp_.process(mono_in + kAntiDenorm, poly_pre_hp_c_);
        const double ax = std::abs(hp_in);
        poly_env_ += ((ax > poly_env_) ? poly_env_atk_ : poly_env_rel_) * (ax - poly_env_);
        poly_fast_env_ += ((ax > poly_fast_env_) ? poly_fast_atk_ : poly_fast_rel_) * (ax - poly_fast_env_);
        poly_slow_env_ += poly_slow_c_ * (ax - poly_slow_env_);

        if (poly_retrig_cd_ > 0) {
          --poly_retrig_cd_;
        } else if (poly_fast_env_ > 0.006 && poly_fast_env_ > poly_slow_env_ * 1.85 + 0.003) {
          filter_env_stage_ = 1;
          poly_retrig_cd_ = static_cast<uint32_t>(0.035 * sample_rate_);
        }
        if (filter_env_stage_ == 1) {
          filter_env_ += fenv_atk_ * (1.0 - filter_env_);
          if (filter_env_ >= 0.96) filter_env_stage_ = 2;
        } else {
          filter_env_ += fenv_dec_ * (0.0 - filter_env_);
        }

        // Smooth noise gate so dead silence stays completely clean
        const double gate_w = std::clamp((poly_env_ - 0.0008) / 0.0018, 0.0, 1.0);
        if (gate_w > 1.0e-5) {
          // Fast auto-leveler turns decaying guitar chords into sustained analog synth keys
          const double norm_g = 1.0 / (poly_env_ + 0.018);
          const double leveled = std::clamp(hp_in * norm_g * 0.42, -3.0, 3.0);

          // Asymmetric saw/pulse harmonic waveshaper (preserves all chord intervals cleanly!)
          const double saw_shape = std::tanh(leveled * 4.5 + 0.32) - std::tanh(0.32);
          const double pulse_shape = std::tanh(leveled * 10.5) * 0.72;
          // Glide knob morphs poly synth timbre from smooth Analog Saw (0%) to biting Brass/Pulse (100%)
          double poly_core = saw_shape * (1.0 - 0.55 * g_norm) + pulse_shape * (0.35 + 0.55 * g_norm);

          // Warm polyphonic Sub/Body harmonic layer (rectified low-passed synth weight)
          const double sub_rect = poly_sub_lp_.process(std::abs(leveled) * 1.6 - 0.45 + kAntiDenorm,
                                                       poly_sub_lp_c_);
          poly_core += sub_lvl * 0.55 * sub_rect;

          const double env_oct = env_depth * 3.6 * filter_env_;
          const double eff_cut = std::clamp(base_cut * 1.35 * std::pow(2.0, env_oct),
                                            75.0, std::min(15500.0, 0.40 * sample_rate_));
          const double k_res = res_norm * 3.35;
          const double amp_follow = std::clamp(std::pow(poly_env_ * 4.2, 0.55) * 0.58, 0.0, 0.92) * gate_w;
          const double filt = process_zdf_ladder(0, poly_core * 0.62, eff_cut, k_res) * amp_follow;

          if (wide) {
            // Lush Juno-style quadrature stereo chorus for huge polyphonic pads
            poly_chorus_buf_[0][poly_chorus_w_] = static_cast<float>(filt);
            poly_lfo_phase_ += poly_lfo_inc_;
            if (poly_lfo_phase_ >= 2.0 * kPi) poly_lfo_phase_ -= 2.0 * kPi;
            const double d_l = (0.0085 + 0.0038 * std::sin(poly_lfo_phase_)) * sample_rate_;
            const double d_r = (0.0095 + 0.0038 * std::cos(poly_lfo_phase_)) * sample_rate_;
            const double ch_l = read_poly_chorus(d_l);
            const double ch_r = read_poly_chorus(d_r);
            poly_chorus_w_ = (poly_chorus_w_ + 1u) & kPolyChorusMask;
            syn_l = dc_s_[0].process(0.58 * filt + 0.58 * ch_l + kAntiDenorm, dc_hp_c_);
            syn_r = dc_s_[1].process(0.58 * filt + 0.58 * ch_r + kAntiDenorm, dc_hp_c_);
          } else {
            syn_l = dc_s_[0].process(filt + kAntiDenorm, dc_hp_c_);
            syn_r = syn_l;
          }
        } else {
          for (int ch = 0; ch < 2; ++ch) {
            for (double& st : ladder_s_[ch]) st *= 0.985;
          }
        }
      } else {
        // =========================================================================
        // MODES 0..4: MONOPHONIC MPM SYNTH (Overlord / 8-Bit Game Boy)
        // =========================================================================
        const auto tr = tracker_.process_sample(mono_in);

        if (tr.pitch_valid) {
          double target_midi = tr.midi_note;
          if (is_8bit) {
            const double nearest = std::round(target_midi);
            const double dev = target_midi - nearest;
            const double adev = std::abs(dev);
            if (adev < 0.18) {
              target_midi = nearest + dev * 0.20;
            } else if (adev < 0.32) {
              const double t = (adev - 0.18) / 0.14;
              target_midi = nearest + dev * (0.20 + 0.80 * t);
            }
          }

          if (!glide_initialized_ || (g_norm < 0.02 && tr.new_note_snapped)) {
            glide_midi_ = target_midi;
            glide_initialized_ = true;
          } else {
            glide_midi_ += glide_c * (target_midi - glide_midi_);
          }
        } else if (!tr.gate_open) {
          glide_initialized_ = false;
        }

        const double play_freq = std::clamp(
            440.0 * std::pow(2.0, (glide_midi_ - 69.0) / 12.0), 28.0, 0.42 * sample_rate_);

        // Only retrigger filter envelope on real pick attacks so held notes never chop/stutter
        if (tr.onset_trigger) {
          filter_env_stage_ = 1;
        }
        if (filter_env_stage_ == 1) {
          filter_env_ += fenv_atk_ * (1.0 - filter_env_);
          if (filter_env_ >= 0.96) filter_env_stage_ = 2;
        } else {
          filter_env_ += fenv_dec_ * (0.0 - filter_env_);
        }

        const double target_amp =
            (tr.gate_open && tr.pitch_valid)
                ? std::clamp(std::pow(tr.envelope * 4.5, 0.56) * 0.60, 0.0, 0.95)
                : 0.0;
        const double ac = (target_amp > synth_amp_) ? amp_atk_ : amp_rel_;
        synth_amp_ += ac * (target_amp - synth_amp_);

        if (synth_amp_ > 1.0e-5) {
          const int num_voices = wide ? 3 : 1;
          const double v_scale = wide ? 0.52 : 1.0;

          for (int v = 0; v < num_voices; ++v) {
            const double f1 = std::clamp(play_freq * voice_ratios[v], 28.0, 0.42 * sample_rate_);
            const double dt1 = f1 / sample_rate_;
            osc_phase_[v] += dt1;
            if (osc_phase_[v] >= 1.0) osc_phase_[v] -= 1.0;

            const double f2 = std::clamp(f1 * osc2_ratio, 22.0, 0.42 * sample_rate_);
            const double dt2 = f2 / sample_rate_;
            osc2_phase_[v] += dt2;
            if (osc2_phase_[v] >= 1.0) osc2_phase_[v] -= 1.0;

            double o1 = 0.0;
            double o2 = 0.0;
            if (m == 1) {
              // 8-Bit (Game Boy DMG-01): iconic 25% pulse lead + 50% sub-octave square
              o1 = poly_blep_pulse(osc_phase_[v], dt1, 0.25);
              o2 = poly_blep_pulse(osc2_phase_[v], dt2, 0.50);
            } else if (m == 2) {
              // Sub Bass: fat Pulse (42% duty) + warm Sub Sine/Saw
              o1 = poly_blep_pulse(osc_phase_[v], dt1, 0.42);
              o2 = std::sin(2.0 * kPi * osc2_phase_[v]) * 0.70 +
                   poly_blep_saw(osc2_phase_[v], dt2) * 0.35;
            } else if (m == 3) {
              // Super Saw: lush bright saws
              o1 = poly_blep_saw(osc_phase_[v], dt1);
              o2 = poly_blep_saw(osc2_phase_[v], dt2) * 0.65;
            } else if (m == 4) {
              // Fifths: Saw + +7st Saw/Pulse blend
              o1 = poly_blep_saw(osc_phase_[v], dt1);
              o2 = 0.60 * poly_blep_saw(osc2_phase_[v], dt2) +
                   0.40 * poly_blep_pulse(osc2_phase_[v], dt2, 0.50);
            } else {
              // Mono Lead: classic Rabea Saw + punchy Sub Square
              o1 = poly_blep_saw(osc_phase_[v], dt1);
              o2 = poly_blep_pulse(osc2_phase_[v], dt2, 0.50);
            }

            double sig = (o1 + sub_lvl * 0.85 * o2) * v_scale;
            if (is_8bit) {
              constexpr double kSteps = 12.0;
              const double q = std::round(sig * kSteps) / kSteps;
              sig = 0.45 * sig + 0.55 * q;
            }
            if (!wide || v == 0) {
              syn_l += sig;
              syn_r += sig;
            } else if (v == 1) {
              syn_l += sig * 1.15;
              syn_r += sig * 0.45;
            } else {
              syn_l += sig * 0.45;
              syn_r += sig * 1.15;
            }
          }

          const double mode_cut_mult = is_8bit ? 2.4 : 1.0;
          const double env_oct = env_depth * 3.8 * filter_env_;
          const double eff_cut = std::clamp(base_cut * mode_cut_mult * std::pow(2.0, env_oct),
                                            65.0, std::min(16000.0, 0.40 * sample_rate_));
          const double k_res = res_norm * 3.55;
          syn_l = process_zdf_ladder(0, syn_l * 0.68, eff_cut, k_res) * synth_amp_;
          syn_r = wide ? (process_zdf_ladder(1, syn_r * 0.68, eff_cut, k_res) * synth_amp_) : syn_l;

          syn_l = dc_s_[0].process(syn_l + kAntiDenorm, dc_hp_c_);
          syn_r = dc_s_[1].process(syn_r + kAntiDenorm, dc_hp_c_);
        } else {
          for (int ch = 0; ch < 2; ++ch) {
            for (double& st : ladder_s_[ch]) st *= 0.985;
          }
        }
      }

      const double wet = wet_amt * en;
      const double y_l = raw_l * (1.0 - wet) + syn_l * wet;
      const double y_r = raw_r * (1.0 - wet) + syn_r * wet;
      out_l[i] = static_cast<float>(sanitize_double(y_l));
      out_r[i] = static_cast<float>(sanitize_double(y_r));
    }
  }

 private:
  inline double read_poly_chorus(double delay_smp) const noexcept {
    const double d = std::clamp(delay_smp, 2.0, static_cast<double>(kPolyChorusCap - 4u));
    const double rp = static_cast<double>(poly_chorus_w_) - d;
    const int i0 = static_cast<int>(std::floor(rp));
    const double frac = rp - static_cast<double>(i0);
    const size_t idx0 = static_cast<size_t>(i0) & kPolyChorusMask;
    const size_t idx1 = (idx0 + 1u) & kPolyChorusMask;
    return static_cast<double>(poly_chorus_buf_[0][idx0]) * (1.0 - frac) +
           static_cast<double>(poly_chorus_buf_[0][idx1]) * frac;
  }

  static double poly_blep(double t, double dt) noexcept {
    if (dt <= 0.0) return 0.0;
    if (t < dt) {
      const double x = t / dt;
      return x + x - x * x - 1.0;
    }
    if (t > 1.0 - dt) {
      const double x = (t - 1.0) / dt;
      return x * x + x + x + 1.0;
    }
    return 0.0;
  }

  static double poly_blep_saw(double phase, double dt) noexcept {
    double s = 2.0 * phase - 1.0;
    s -= poly_blep(phase, dt);
    return s;
  }

  static double poly_blep_pulse(double phase, double dt, double pw) noexcept {
    double s = (phase < pw) ? 1.0 : -1.0;
    s += poly_blep(phase, dt);
    double p2 = phase - pw;
    if (p2 < 0.0) p2 += 1.0;
    s -= poly_blep(p2, dt);
    return s;
  }

  double process_zdf_ladder(int ch, double x, double cutoff_hz, double k_res) noexcept {
    auto& s = ladder_s_[ch];
    const double g = std::tan(kPi * cutoff_hz / sample_rate_);
    const double G = g / (1.0 + g);
    const double G2 = G * G;
    const double G3 = G2 * G;
    const double G4 = G2 * G2;

    const double S = G3 * s[0] + G2 * s[1] + G * s[2] + s[3];
    const double u = (x - k_res * S) / (1.0 + k_res * G4);
    double v = std::tanh(u * 1.15);

    for (int st = 0; st < 4; ++st) {
      const double y = (v - s[st]) * G + s[st];
      s[st] = y + (v - s[st]) * G;
      v = std::tanh(y);
    }
    return v * (1.0 + 0.35 * k_res * 0.25);
  }

  double sample_rate_ = 48000.0;
  bool enabled_ = false;
  int mode_ = 0;
  double cutoff_hz_ = 1600.0;
  double reso_pct_ = 32.0;
  double env_pct_ = 55.0;
  double glide_pct_ = 0.0;
  double sub_pct_ = 45.0;
  double mix_pct_ = 100.0;
  bool unison_ = false;

  PitchTracker tracker_{};
  std::array<double, 3> osc_phase_{};
  std::array<double, 3> osc2_phase_{};
  std::array<std::array<double, 4>, 2> ladder_s_{};
  std::array<BiquadState, 2> dc_s_{};
  BiquadCoeffs dc_hp_c_{};

  BiquadCoeffs poly_pre_hp_c_{};
  BiquadCoeffs poly_sub_lp_c_{};
  BiquadState poly_pre_hp_{};
  BiquadState poly_sub_lp_{};
  std::array<std::array<float, kPolyChorusCap>, 2> poly_chorus_buf_{};
  size_t poly_chorus_w_ = 0;
  double poly_lfo_phase_ = 0.0;
  double poly_lfo_inc_ = 0.0;
  double poly_env_ = 0.0;
  double poly_fast_env_ = 0.0;
  double poly_slow_env_ = 0.0;
  double poly_env_atk_ = 0.01;
  double poly_env_rel_ = 0.001;
  double poly_fast_atk_ = 0.01;
  double poly_fast_rel_ = 0.001;
  double poly_slow_c_ = 0.001;
  uint32_t poly_retrig_cd_ = 0;

  double glide_midi_ = 45.0;
  bool glide_initialized_ = false;
  double filter_env_ = 0.0;
  int filter_env_stage_ = 0;
  double synth_amp_ = 0.0;
  double fenv_atk_ = 0.01;
  double fenv_dec_ = 0.001;
  double amp_atk_ = 0.01;
  double amp_rel_ = 0.001;

  OnePoleSmoother en_smoother_;
  OnePoleSmoother mix_smoother_;
  OnePoleSmoother cutoff_smoother_;
  OnePoleSmoother reso_smoother_;
  OnePoleSmoother env_depth_smoother_;
  OnePoleSmoother sub_smoother_;
};

}  // namespace rt_amp::dsp
