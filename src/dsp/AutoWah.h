#pragma once

#include "dsp/Biquad.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>

namespace rt_amp::dsp {

// Zero-allocation Cytomic ZDF SVF auto-wah / envelope filter:
// 0 = Env Up (classic funk upward envelope sweep, Mu-Tron/Q-Tron feel)
// 1 = Env Down (downward synth-weighted sweep on transients)
// 2 = Cocked Wah (focused Fasel Cry Baby resonant peak at Freq + musical Boost)
// 3 = LFO (cyclic auto-sweep with Rate via Knob 1)
// Features 180 Hz sidechain HPF, soft-knee dynamic envelope (no pinning on hot humbuckers),
// and per-sample smoothed SVF g/k coefficients for zipper-free high-Q sweeps.
class AutoWah {
 public:
  void prepare(double sample_rate) noexcept {
    sample_rate_ = std::max(8000.0, sample_rate);
    enable_smoother_.set_tau(0.006, sample_rate_);
    sens_smoother_.set_tau(0.010, sample_rate_);
    freq_smoother_.set_tau(0.012, sample_rate_);
    res_smoother_.set_tau(0.010, sample_rate_);
    mix_smoother_.set_tau(0.008, sample_rate_);

    // Sidechain 180 Hz HPF prevents low E/B strings from swamping treble-string dynamics
    sc_hp_l_.set_cutoff(sample_rate_, 180.0);
    sc_hp_r_.set_cutoff(sample_rate_, 180.0);

    env_atk_c_ = 1.0 - std::exp(-1.0 / std::max(1.0, 0.0035 * sample_rate_));
    env_rel_c_ = 1.0 - std::exp(-1.0 / std::max(1.0, 0.105 * sample_rate_));
    svf_smooth_c_ = 1.0 - std::exp(-1.0 / std::max(1.0, 0.0010 * sample_rate_));
    snap_targets();
    reset();
  }

  void set_enabled(bool enabled) noexcept { enabled_ = enabled; }
  void set_mode(int mode) noexcept { mode_ = std::clamp(mode, 0, 3); }
  void set_sens_pct(double pct) noexcept { sens_pct_ = std::clamp(pct, 0.0, 100.0); }
  void set_freq_hz(double hz) noexcept { freq_hz_ = std::clamp(hz, 120.0, 2400.0); }
  void set_resonance_pct(double pct) noexcept { resonance_pct_ = std::clamp(pct, 0.0, 100.0); }
  void set_mix_pct(double pct) noexcept { mix_pct_ = std::clamp(pct, 0.0, 100.0); }

  float sweep_norm() const noexcept { return sweep_norm_.load(std::memory_order_relaxed); }
  float sweep_hz() const noexcept { return sweep_hz_.load(std::memory_order_relaxed); }

  void snap_targets() noexcept {
    enable_smoother_.snap(enabled_ ? 1.0 : 0.0);
    sens_smoother_.snap(sens_pct_ * 0.01);
    freq_smoother_.snap(freq_hz_);
    res_smoother_.snap(resonance_pct_ * 0.01);
    mix_smoother_.snap(mix_pct_ * 0.01);
    const double q = 0.8 + 7.2 * (resonance_pct_ * 0.01);
    g_cur_ = std::tan(kPi * std::min(freq_hz_, sample_rate_ * 0.42) / sample_rate_);
    k_cur_ = 1.0 / q;
    g_tgt_ = g_cur_;
    k_tgt_ = k_cur_;
  }

  void reset() noexcept {
    svf_[0].reset();
    svf_[1].reset();
    sc_hp_l_.reset();
    sc_hp_r_.reset();
    env_ = 0.0;
    lfo_ph_ = 0.0;
    cleared_on_bypass_ = false;
    last_fc_ = freq_hz_;
    const double q = 0.8 + 7.2 * (resonance_pct_ * 0.01);
    g_cur_ = std::tan(kPi * std::min(last_fc_, sample_rate_ * 0.42) / sample_rate_);
    k_cur_ = 1.0 / q;
    g_tgt_ = g_cur_;
    k_tgt_ = k_cur_;
    sweep_hz_.store(static_cast<float>(last_fc_), std::memory_order_relaxed);
    sweep_norm_.store(static_cast<float>(freq_to_norm(last_fc_)), std::memory_order_relaxed);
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

    const double target_sens = sens_pct_ * 0.01;
    const double target_res = resonance_pct_ * 0.01;
    const double target_mix = mix_pct_ * 0.01;

    // Mode-tailored BP/LP voicing weights
    double bp_w = 0.72;
    double lp_w = 0.36;
    if (mode_ == 1) {
      bp_w = 0.46;
      lp_w = 0.64;
    } else if (mode_ == 2) {
      bp_w = 0.84;
      lp_w = 0.22;
    } else if (mode_ == 3) {
      bp_w = 0.68;
      lp_w = 0.40;
    }

    for (uint32_t i = 0; i < nframes; ++i) {
      const double en = enable_smoother_.next(target_en);
      const double sens = sens_smoother_.next(target_sens);
      const double base_freq = freq_smoother_.next(freq_hz_);
      const double res = res_smoother_.next(target_res);
      const double mix = mix_smoother_.next(target_mix);

      const double raw_l = static_cast<double>(sanitize_sample(in_l[i]));
      const double raw_r = static_cast<double>(sanitize_sample(in_r[i]));

      // Sidechain pre-HPF detector balances wound and plain strings
      const double sc_l = sc_hp_l_.process(raw_l + kAntiDenorm);
      const double sc_r = sc_hp_r_.process(raw_r + kAntiDenorm);
      const double det = std::max(std::abs(sc_l), std::abs(sc_r));
      const double ec = (det > env_) ? env_atk_c_ : env_rel_c_;
      env_ += ec * (det - env_);

      if (mode_ == 3) {
        const double lfo_hz = 0.2 + 5.3 * sens;
        lfo_ph_ += lfo_hz / sample_rate_;
        if (lfo_ph_ >= 1.0) lfo_ph_ -= 1.0;
      }

      if ((i & 3u) == 0u) {
        double fc = base_freq;
        // Soft-knee logarithmic compression preserves pick dynamics on hot humbuckers
        const double driven = env_ * (1.4 + 14.0 * sens * sens);
        const double env_norm = driven / (1.0 + 0.65 * driven);
        if (mode_ == 0) {
          // Env Up
          fc = std::clamp(base_freq * std::pow(2.0, 3.2 * env_norm), 100.0, 5200.0);
        } else if (mode_ == 1) {
          // Env Down
          const double hi_start = std::clamp(base_freq * 4.5, 450.0, 4800.0);
          fc = std::clamp(hi_start * std::pow(2.0, -3.2 * env_norm), 110.0, 5200.0);
        } else if (mode_ == 2) {
          // Cocked Wah: fixed resonant peak + Knob 1 controls musical Boost (0..+6 dB)
          fc = std::clamp(base_freq, 120.0, 4200.0);
        } else {
          // LFO: cyclic sweep + Knob 1 controls Rate (0.2..5.5 Hz)
          const double s = 0.5 + 0.5 * std::sin(kTwoPi * lfo_ph_);
          fc = std::clamp(base_freq * std::pow(2.0, 2.8 * s), 120.0, 5000.0);
        }

        last_fc_ = fc;
        const double q = 0.8 + 7.2 * res;
        g_tgt_ = std::tan(kPi * std::min(fc, sample_rate_ * 0.42) / sample_rate_);
        k_tgt_ = 1.0 / q;
        const double mode_boost = (mode_ == 2) ? db_to_linear(6.0 * sens) : 1.0;
        makeup_ = (1.10 + 0.38 * (q / 8.0)) * mode_boost;
      }

      // Per-sample smoothed SVF g & k eliminate zipper noise at high Q
      g_cur_ += svf_smooth_c_ * (g_tgt_ - g_cur_);
      k_cur_ += svf_smooth_c_ * (k_tgt_ - k_cur_);
      const double a1 = 1.0 / (1.0 + g_cur_ * (g_cur_ + k_cur_));
      const double a2 = g_cur_ * a1;
      const double a3 = g_cur_ * a2;

      const double wet_l = run_svf(svf_[0], raw_l + kAntiDenorm, a1, a2, a3, k_cur_, bp_w, lp_w) * makeup_;
      const double wet_r = run_svf(svf_[1], raw_r + kAntiDenorm, a1, a2, a3, k_cur_, bp_w, lp_w) * makeup_;

      out_l[i] = static_cast<float>(raw_l + (en * mix) * (wet_l - raw_l));
      out_r[i] = static_cast<float>(raw_r + (en * mix) * (wet_r - raw_r));
    }

    sweep_hz_.store(static_cast<float>(last_fc_), std::memory_order_relaxed);
    sweep_norm_.store(static_cast<float>(freq_to_norm(last_fc_)), std::memory_order_relaxed);
  }

 private:
  static double freq_to_norm(double fc) noexcept {
    const double c = std::clamp(fc, 120.0, 3600.0);
    return std::clamp(std::log2(c / 120.0) / std::log2(3600.0 / 120.0), 0.0, 1.0);
  }

  struct SvfState {
    double ic1eq = 0.0;
    double ic2eq = 0.0;
    void reset() noexcept {
      ic1eq = 0.0;
      ic2eq = 0.0;
    }
  };

  static double run_svf(SvfState& st,
                        double v0,
                        double a1,
                        double a2,
                        double a3,
                        double k,
                        double bp_w,
                        double lp_w) noexcept {
    // Subtle inductor saturation inside SVF path + mode-tailored BP/LP blend
    const double drive_v0 = 1.2 * std::tanh(v0 * 0.85);
    const double v3 = drive_v0 - st.ic2eq;
    const double v1 = a1 * st.ic1eq + a2 * v3;
    const double v2 = st.ic2eq + a2 * st.ic1eq + a3 * v3;
    st.ic1eq = std::tanh((2.0 * v1 - st.ic1eq) * 0.55) / 0.55;
    st.ic2eq = 2.0 * v2 - st.ic2eq;
    const double bp = v1 * k;
    return bp_w * bp + lp_w * v2;
  }

  double sample_rate_ = 48000.0;
  bool enabled_ = false;
  int mode_ = 0;  // 0=Env Up, 1=Env Down, 2=Cocked Wah, 3=LFO
  double sens_pct_ = 62.0;
  double freq_hz_ = 480.0;
  double resonance_pct_ = 55.0;
  double mix_pct_ = 85.0;

  OnePoleSmoother enable_smoother_;
  OnePoleSmoother sens_smoother_;
  OnePoleSmoother freq_smoother_;
  OnePoleSmoother res_smoother_;
  OnePoleSmoother mix_smoother_;

  TptHpf1 sc_hp_l_{};
  TptHpf1 sc_hp_r_{};

  double env_atk_c_ = 0.01;
  double env_rel_c_ = 0.001;
  double svf_smooth_c_ = 0.02;
  double env_ = 0.0;
  double lfo_ph_ = 0.0;
  double last_fc_ = 480.0;

  double g_cur_ = 0.05;
  double k_cur_ = 0.5;
  double g_tgt_ = 0.05;
  double k_tgt_ = 0.5;
  double makeup_ = 1.2;
  SvfState svf_[2]{};
  bool cleared_on_bypass_ = false;

  std::atomic<float> sweep_norm_{0.35f};
  std::atomic<float> sweep_hz_{480.0f};
};

}  // namespace rt_amp::dsp
