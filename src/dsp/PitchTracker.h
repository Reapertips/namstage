#pragma once

#include "dsp/Biquad.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace rt_amp::dsp {

// Zero-allocation, low-latency monophonic guitar pitch + onset tracker.
// Powered by the McLeod Pitch Method (MPM / Normalized Square Difference Function)
// at 12 kHz decimated rate (3.3 ms hop, 16.7 ms window) with a real-guitar state machine:
//   - Full-amplitude NSDF (no 1-bit comparator glitches on harmonic-rich guitar pickups)
//   - Key-maximum relative peak picking (0.88 * n_max) eliminates octave & overtone jumps
//   - Fast-mute / staccato release pitch freeze prevents downward pitch drops on finger lift
//   - Sustain lock ignores brief fret buzz / harmonic blips while tracking bends & vibrato cleanly
//   - Instant snap on fresh pick attacks (zero laggy glide into new notes)
class PitchTracker {
 public:
  static constexpr double kMinFreqHz = 36.0;
  static constexpr double kMaxFreqHz = 1350.0;
  static constexpr size_t kRingSize = 1024u;
  static constexpr size_t kRingMask = kRingSize - 1u;
  static constexpr size_t kWin = 200u;     // 16.7 ms @ 12 kHz (fast riffs + solid down to 36 Hz)
  static constexpr size_t kHop = 40u;      // 3.33 ms @ 12 kHz
  static constexpr size_t kMaxLag = 360u;  // down to 33 Hz @ 12 kHz

  struct Output {
    double freq_hz = 110.0;
    double midi_note = 45.0;
    double clarity = 0.0;
    double envelope = 0.0;
    bool gate_open = false;
    bool onset_trigger = false;
    bool pitch_valid = false;
    bool new_note_snapped = false;
  };

  void prepare(double sample_rate) noexcept {
    sample_rate_ = std::max(22050.0, sample_rate);
    decim_ = std::max<uint8_t>(1u, static_cast<uint8_t>(std::lround(sample_rate_ / 12000.0)));
    decim_sr_ = sample_rate_ / static_cast<double>(decim_);

    tau_min_ = std::max<size_t>(6u, static_cast<size_t>(std::floor(decim_sr_ / kMaxFreqHz)));
    tau_max_ = std::min<size_t>(kMaxLag - 2u, static_cast<size_t>(std::ceil(decim_sr_ / kMinFreqHz)));

    // Anti-aliasing bandpass before 12 kHz decimation: removes rumble & pick-scrape hash
    pre_hp_c_ = BiquadCoeffs::make_hp2(sample_rate_, 35.0, 0.707);
    pre_lp_c_ = BiquadCoeffs::make_lp2(sample_rate_, 1150.0, 0.707);

    // Dual-envelope pick onset detector + smooth sustain amplitude follower
    fast_atk_ = 1.0 - std::exp(-1.0 / (0.0012 * sample_rate_));
    fast_rel_ = 1.0 - std::exp(-1.0 / (0.020 * sample_rate_));
    slow_c_ = 1.0 - std::exp(-1.0 / (0.036 * sample_rate_));
    env_atk_ = 1.0 - std::exp(-1.0 / (0.0020 * sample_rate_));
    env_rel_ = 1.0 - std::exp(-1.0 / (0.045 * sample_rate_));
    onset_cooldown_samples_ = static_cast<uint32_t>(std::lround(0.045 * sample_rate_));

    reset();
  }

  void reset() noexcept {
    pre_hp_.reset();
    pre_lp_.reset();
    ring_.fill(0.0f);
    work_.fill(0.0f);
    nsdf_.fill(0.0f);
    w_pos_ = 0;
    ds_acc_ = 0.0;
    ds_phase_ = 0;
    hop_cnt_ = 0;
    filled_ = 0;

    fast_env_ = 0.0;
    slow_env_ = 0.0;
    amp_env_ = 0.0;
    prev_hop_env_ = 0.0;
    mute_freeze_hops_ = 0;
    onset_cooldown_ = 0;
    recent_onset_hops_ = 0;
    gate_open_ = false;
    pitch_valid_ = false;
    tracked_freq_ = 110.0;
    smoothed_midi_ = 45.0;
    clarity_ = 0.0;
    pending_midi_ = 45.0;
    pending_confirm_ = 0;
  }

  Output process_sample(double x) noexcept {
    Output out{};
    const double bp = pre_lp_.process(pre_hp_.process(x + kAntiDenorm, pre_hp_c_), pre_lp_c_);
    const double ax = std::abs(x);

    amp_env_ += ((ax > amp_env_) ? env_atk_ : env_rel_) * (ax - amp_env_);
    fast_env_ += ((ax > fast_env_) ? fast_atk_ : fast_rel_) * (ax - fast_env_);
    slow_env_ += slow_c_ * (ax - slow_env_);

    // Wide-hysteresis sustain gate (-57 dB open, -69 dB close) so held notes never cut out
    if (!gate_open_ && amp_env_ > 0.0014) {
      gate_open_ = true;
    } else if (gate_open_ && amp_env_ < 0.00035) {
      gate_open_ = false;
      pitch_valid_ = false;
      pending_confirm_ = 0;
      recent_onset_hops_ = 0;
      mute_freeze_hops_ = 0;
      clarity_ = 0.0;
    }

    // Pick-transient detector (requires clear jump over slow envelope so vibrato never false-triggers)
    bool fired_onset = false;
    if (onset_cooldown_ > 0) {
      --onset_cooldown_;
    } else if (gate_open_ && fast_env_ > 0.0075 && fast_env_ > slow_env_ * 2.15 + 0.004) {
      fired_onset = true;
      recent_onset_hops_ = 10;
      mute_freeze_hops_ = 0;
      onset_cooldown_ = onset_cooldown_samples_;
      pending_confirm_ = 0;
    }

    bool snapped = false;

    // Decimate to ~12 kHz and run MPM every kHop (3.33 ms)
    ds_acc_ += bp;
    if (++ds_phase_ >= decim_) {
      const float s = static_cast<float>(ds_acc_ / static_cast<double>(decim_));
      ds_acc_ = 0.0;
      ds_phase_ = 0;

      ring_[w_pos_] = s;
      w_pos_ = (w_pos_ + 1u) & kRingMask;
      if (filled_ < kRingSize) ++filled_;

      if (++hop_cnt_ >= kHop) {
        hop_cnt_ = 0;
        const bool fast_decay = (prev_hop_env_ > 0.0015 && amp_env_ < prev_hop_env_ * 0.945);
        prev_hop_env_ = amp_env_;

        if (fast_decay && recent_onset_hops_ == 0) {
          mute_freeze_hops_ = 6;  // freeze pitch for ~20 ms on staccato finger-lift / palm mute
        } else if (mute_freeze_hops_ > 0) {
          --mute_freeze_hops_;
        }

        if (recent_onset_hops_ > 0) --recent_onset_hops_;

        if (gate_open_ && filled_ >= (kWin + tau_min_ + 4u) && mute_freeze_hops_ == 0) {
          snapped = run_mpm();
        }
      }
    }

    out.freq_hz = tracked_freq_;
    out.midi_note = smoothed_midi_;
    out.clarity = clarity_;
    out.envelope = amp_env_;
    out.gate_open = gate_open_;
    out.onset_trigger = fired_onset;
    out.pitch_valid = pitch_valid_;
    out.new_note_snapped = snapped;
    return out;
  }

 private:
  void commit_midi(double m) noexcept {
    smoothed_midi_ = m;
    tracked_freq_ = std::clamp(440.0 * std::pow(2.0, (smoothed_midi_ - 69.0) / 12.0),
                               kMinFreqHz, kMaxFreqHz);
    pitch_valid_ = true;
  }

  bool run_mpm() noexcept {
    const size_t avail_lag = std::min(tau_max_, filled_ - kWin - 1u);
    if (avail_lag <= tau_min_ + 2u) {
      return false;
    }

    // Copy contiguous slice ending at w_pos_ - 1:
    // work_[0 .. total-1] where work_[total-1] is the newest sample.
    // We correlate the newest window [avail_lag .. avail_lag + kWin - 1]
    // against shifted window [avail_lag - tau .. avail_lag - tau + kWin - 1]
    // so the newest audio ALWAYS drives the estimate with minimal latency!
    const size_t total = kWin + avail_lag;
    const size_t base = (w_pos_ - total) & kRingMask;
    for (size_t i = 0; i < total; ++i) {
      work_[i] = ring_[(base + i) & kRingMask];
    }

    const float* ref = work_.data() + avail_lag;
    double e_ref = 0.0;
    for (size_t j = 0; j < kWin; ++j) {
      const double v = static_cast<double>(ref[j]);
      e_ref += v * v;
    }
    if (e_ref < 1.0e-9) {
      return false;
    }

    // Compute Normalized Square Difference Function (NSDF):
    // nsdf[tau] = 2 * sum(ref[j] * sh[j]) / (sum(ref[j]^2) + sum(sh[j]^2)) in [-1, 1]
    nsdf_[0] = 1.0f;
    double e_sh = e_ref;
    for (size_t tau = 1u; tau <= avail_lag; ++tau) {
      // Incremental sliding energy update: O(1) per lag!
      const double add_v = static_cast<double>(work_[avail_lag - tau]);
      const double rem_v = static_cast<double>(work_[avail_lag + kWin - tau]);
      e_sh += add_v * add_v - rem_v * rem_v;
      if (e_sh < 0.0) e_sh = 0.0;

      const float* sh = work_.data() + (avail_lag - tau);
      double acf = 0.0;
      for (size_t j = 0; j < kWin; ++j) {
        acf += static_cast<double>(ref[j]) * static_cast<double>(sh[j]);
      }
      const double denom = e_ref + e_sh;
      nsdf_[tau] = (denom > 1.0e-12) ? static_cast<float>((2.0 * acf) / denom) : 0.0f;
    }

    // McLeod Key-Maximum Peak Picking:
    // 1. Skip past the first negative zero-crossing to exit the tau=0 main lobe.
    size_t tau = 1u;
    while (tau <= avail_lag && nsdf_[tau] > 0.0f) {
      ++tau;
    }

    // 2. Collect the highest peak (key maximum) of each positive lobe.
    struct KeyMax {
      size_t lag;
      double val;
    };
    std::array<KeyMax, 64> peaks{};
    size_t n_peaks = 0;
    double n_max = 0.0;

    while (tau <= avail_lag) {
      while (tau <= avail_lag && nsdf_[tau] <= 0.0f) {
        ++tau;
      }
      if (tau > avail_lag) break;

      size_t p_lag = tau;
      double p_val = static_cast<double>(nsdf_[tau]);
      while (tau <= avail_lag && nsdf_[tau] > 0.0f) {
        const double v = static_cast<double>(nsdf_[tau]);
        if (v > p_val) {
          p_val = v;
          p_lag = tau;
        }
        ++tau;
      }

      if (p_lag >= tau_min_ && p_lag < avail_lag && n_peaks < peaks.size()) {
        peaks[n_peaks++] = {p_lag, p_val};
        if (p_val > n_max) n_max = p_val;
      }
    }

    // Reject unvoiced / pick-scrape / chaotic noise frames cleanly
    if (n_peaks == 0 || n_max < 0.72) {
      return false;
    }

    // 3. Select the FIRST key maximum >= 0.88 * n_max (prevents octave/sub-octave errors)
    const double thresh = 0.88 * n_max;
    size_t best_lag = 0;
    double best_val = 0.0;
    for (size_t k = 0; k < n_peaks; ++k) {
      if (peaks[k].val >= thresh) {
        best_lag = peaks[k].lag;
        best_val = peaks[k].val;
        break;
      }
    }
    if (best_lag == 0) {
      return false;
    }

    // 4. Parabolic sub-sample interpolation around best_lag
    double exact_period = static_cast<double>(best_lag);
    if (best_lag > 1u && best_lag + 1u <= avail_lag) {
      const double y0 = static_cast<double>(nsdf_[best_lag - 1u]);
      const double y1 = static_cast<double>(nsdf_[best_lag]);
      const double y2 = static_cast<double>(nsdf_[best_lag + 1u]);
      const double denom = 2.0 * (y0 - 2.0 * y1 + y2);
      if (std::abs(denom) > 1.0e-12) {
        exact_period += std::clamp((y0 - y2) / denom, -0.5, 0.5);
      }
    }

    const double cand_freq = std::clamp(decim_sr_ / std::max(2.0, exact_period), kMinFreqHz, kMaxFreqHz);
    const double cand_midi = 69.0 + 12.0 * std::log2(cand_freq / 440.0);
    clarity_ = std::clamp(best_val, 0.0, 1.0);

    // 5. Real-guitar pitch state machine
    if (!pitch_valid_) {
      // First note from silence: snap immediately if crystal clear, else confirm in 2 hops (6.6 ms)
      if (best_val > 0.90 || (pending_confirm_ > 0 && std::abs(cand_midi - pending_midi_) < 0.50)) {
        const double lock_m = (pending_confirm_ > 0) ? 0.5 * (cand_midi + pending_midi_) : cand_midi;
        pending_confirm_ = 0;
        commit_midi(lock_m);
        return true;
      }
      pending_midi_ = cand_midi;
      pending_confirm_ = 1;
      return false;
    }

    const double diff_st = std::abs(cand_midi - smoothed_midi_);

    // Steady note, vibrato, or string bend (<= 1.35 semitones): smooth continuous tracking
    if (diff_st <= 1.35) {
      pending_confirm_ = 0;
      commit_midi(smoothed_midi_ + 0.45 * (cand_midi - smoothed_midi_));
      return false;
    }

    // Large pitch jump (> 1.35 semitones):
    // - After a fresh pick onset: snap fast (1 ultra-clean hop > 0.92, or 2 agreeing hops = 6.6 ms)
    // - During sustain (no pick onset): require high clarity (> 0.84) + 4 agreeing hops (~13 ms)
    //   so harmonic evolution / fret buzz NEVER causes random glitches on held notes!
    if (recent_onset_hops_ > 0) {
      if (best_val > 0.92) {
        pending_confirm_ = 0;
        commit_midi(cand_midi);
        return true;
      }
      if (pending_confirm_ > 0 && std::abs(cand_midi - pending_midi_) < 0.55) {
        pending_midi_ = 0.5 * (pending_midi_ + cand_midi);
        if (++pending_confirm_ >= 2u) {
          pending_confirm_ = 0;
          commit_midi(pending_midi_);
          return true;
        }
      } else {
        pending_midi_ = cand_midi;
        pending_confirm_ = 1;
      }
      return false;
    }

    // Mid-sustain legato / slide / hammer-on (no pick onset): strict guard against spurious jumps
    if (best_val < 0.84) {
      pending_confirm_ = 0;
      return false;
    }
    const bool is_harmonic_jump =
        (std::abs(diff_st - 12.0) < 1.3 || std::abs(diff_st - 19.0) < 1.3 ||
         std::abs(diff_st - 24.0) < 1.3);
    const uint8_t needed = is_harmonic_jump ? 5u : 4u;
    if (pending_confirm_ > 0 && std::abs(cand_midi - pending_midi_) < 0.55) {
      pending_midi_ = 0.5 * (pending_midi_ + cand_midi);
      if (++pending_confirm_ >= needed) {
        pending_confirm_ = 0;
        commit_midi(pending_midi_);
        return true;
      }
    } else {
      pending_midi_ = cand_midi;
      pending_confirm_ = 1;
    }
    return false;
  }

  double sample_rate_ = 48000.0;
  uint8_t decim_ = 4;
  double decim_sr_ = 12000.0;
  size_t tau_min_ = 8;
  size_t tau_max_ = 334;

  BiquadCoeffs pre_hp_c_{};
  BiquadCoeffs pre_lp_c_{};
  BiquadState pre_hp_{};
  BiquadState pre_lp_{};

  std::array<float, kRingSize> ring_{};
  std::array<float, kWin + kMaxLag + 4> work_{};
  std::array<float, kMaxLag + 4> nsdf_{};
  size_t w_pos_ = 0;
  double ds_acc_ = 0.0;
  uint8_t ds_phase_ = 0;
  size_t hop_cnt_ = 0;
  size_t filled_ = 0;

  double fast_atk_ = 0.01;
  double fast_rel_ = 0.001;
  double slow_c_ = 0.001;
  double env_atk_ = 0.01;
  double env_rel_ = 0.001;
  double fast_env_ = 0.0;
  double slow_env_ = 0.0;
  double amp_env_ = 0.0;
  double prev_hop_env_ = 0.0;
  uint8_t mute_freeze_hops_ = 0;

  uint32_t onset_cooldown_samples_ = 2160;
  uint32_t onset_cooldown_ = 0;
  uint8_t recent_onset_hops_ = 0;
  bool gate_open_ = false;
  bool pitch_valid_ = false;
  double tracked_freq_ = 110.0;
  double smoothed_midi_ = 45.0;
  double clarity_ = 0.0;
  double pending_midi_ = 45.0;
  uint8_t pending_confirm_ = 0;
};

}  // namespace rt_amp::dsp
