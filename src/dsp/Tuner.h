#pragma once

#include "dsp/Biquad.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace rt_amp::dsp {

// Lightweight zero-allocation YIN monophonic guitar pitch detector.
// Consumes 0% CPU when disabled.
class Tuner {
 public:
  static constexpr size_t kRingSize = 2048;
  static constexpr size_t kRingMask = kRingSize - 1u;
  static constexpr size_t kWin = 512;
  static constexpr size_t kHop = 128;
  static constexpr size_t kMaxLag = 512;

  void prepare(double sample_rate) noexcept {
    sample_rate_ = std::max(8000.0, sample_rate);
    decim_ = std::max(1, static_cast<int>(std::lround(sample_rate_ / 12000.0)));
    decim_sr_ = sample_rate_ / static_cast<double>(decim_);
    aa_hp_c_ = BiquadCoeffs::make_hp2(sample_rate_, 25.0);
    aa_lp_c_ = BiquadCoeffs::make_lp2(sample_rate_, 1500.0);
    tau_min_ = std::max<size_t>(4u, static_cast<size_t>(std::floor(decim_sr_ / 1400.0)));
    tau_max_ = std::min<size_t>(kMaxLag - 16u, static_cast<size_t>(std::ceil(decim_sr_ / 27.0)));
    if (tau_max_ <= tau_min_ + 2u) {
      tau_max_ = std::min<size_t>(kMaxLag - 16u, tau_min_ + 4u);
    }
    hold_frames_ = std::max<int>(
        1, static_cast<int>(std::lround(0.40 * decim_sr_ / static_cast<double>(kHop))));
    reset();
  }

  void reset() noexcept {
    reset_dsp_state();
    clear_outputs();
    reset_pending_.store(false, std::memory_order_release);
  }

  void set_enabled(bool enabled) noexcept {
    if (!enabled) {
      enabled_.store(false, std::memory_order_release);
      muted_.store(false, std::memory_order_relaxed);
      reset_pending_.store(false, std::memory_order_release);
      clear_outputs();
    } else if (!enabled_.load(std::memory_order_relaxed)) {
      reset_pending_.store(true, std::memory_order_release);
      enabled_.store(true, std::memory_order_release);
    }
  }

  bool is_enabled() const noexcept { return enabled_.load(std::memory_order_acquire); }

  void set_muted(bool muted) noexcept { muted_.store(muted, std::memory_order_relaxed); }
  bool is_muted() const noexcept { return muted_.load(std::memory_order_relaxed); }
  void set_ref_hz(float hz) noexcept {
    ref_hz_.store(std::clamp(hz, 432.0f, 446.0f), std::memory_order_relaxed);
  }
  float ref_hz() const noexcept { return ref_hz_.load(std::memory_order_relaxed); }

  bool has_pitch() const noexcept { return has_pitch_.load(std::memory_order_relaxed); }
  int note_index() const noexcept { return detected_note_index_.load(std::memory_order_relaxed); }
  int note_octave() const noexcept { return detected_octave_.load(std::memory_order_relaxed); }
  float cents() const noexcept { return detected_cents_.load(std::memory_order_relaxed); }
  float freq_hz() const noexcept { return detected_hz_.load(std::memory_order_relaxed); }

  static const char* note_name(int idx) noexcept {
    static constexpr const char* kNotes[12] = {
        "C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B",
    };
    if (idx < 0 || idx >= 12) {
      return "--";
    }
    return kNotes[idx];
  }

  void push_block(const float* in_l, const float* in_r, uint32_t nframes) noexcept {
    if (!enabled_.load(std::memory_order_acquire) || !in_l || nframes == 0) {
      return;
    }
    if (reset_pending_.exchange(false, std::memory_order_acquire)) {
      reset_dsp_state();
      clear_outputs();
    }
    const float* r_ptr = in_r ? in_r : in_l;
    for (uint32_t i = 0; i < nframes; ++i) {
      const double mono = 0.5 * (static_cast<double>(sanitize_sample(in_l[i])) +
                                 static_cast<double>(sanitize_sample(r_ptr[i])));
      const double hp = aa_hp_s_.process(mono, aa_hp_c_);
      const double lp = aa_lp_s_.process(hp, aa_lp_c_);
      if (++decim_cnt_ >= decim_) {
        decim_cnt_ = 0;
        ring_[w_pos_] = static_cast<float>(lp);
        w_pos_ = (w_pos_ + 1u) & kRingMask;
        if (filled_ < kRingSize) {
          ++filled_;
        }
        if (++hop_cnt_ >= kHop) {
          hop_cnt_ = 0;
          if (filled_ >= (kWin + tau_max_ + 2u)) {
            analyze_window();
          }
        }
      }
    }
  }

 private:
  void clear_outputs() noexcept {
    has_pitch_.store(false, std::memory_order_relaxed);
    detected_note_index_.store(-1, std::memory_order_relaxed);
    detected_cents_.store(0.0f, std::memory_order_relaxed);
    detected_hz_.store(0.0f, std::memory_order_relaxed);
  }

  void reset_dsp_state() noexcept {
    aa_hp_s_.reset();
    aa_lp_s_.reset();
    ring_.fill(0.0f);
    work_.fill(0.0f);
    w_pos_ = 0;
    decim_cnt_ = 0;
    hop_cnt_ = 0;
    filled_ = 0;
    silent_hops_ = 0;
    last_midi_ = -1;
    smoothed_midi_f_ = -1000.0;
    smoothed_cents_ = 0.0f;
  }

  void analyze_window() noexcept {
    // Copy contiguous slice [kWin + tau_max_ + 1] ending at w_pos_ - 1 so inner YIN loop vectorizes.
    const size_t total = kWin + tau_max_ + 1u;
    const size_t base = (w_pos_ - total) & kRingMask;
    for (size_t i = 0; i < total; ++i) {
      work_[i] = ring_[(base + i) & kRingMask];
    }

    double sq_sum = 0.0;
    for (size_t i = 0; i < kWin; ++i) {
      const double s = static_cast<double>(work_[i]);
      sq_sum += s * s;
    }
    const double rms = std::sqrt(sq_sum / static_cast<double>(kWin));
    if (rms < 0.0010) {
      if (++silent_hops_ >= hold_frames_) {
        clear_outputs();
        last_midi_ = -1;
      }
      return;
    }
    silent_hops_ = 0;

    std::array<double, kMaxLag> cmnd{};
    cmnd[0] = 1.0;
    double running_sum = 0.0;
    for (size_t tau = 1; tau <= tau_max_; ++tau) {
      double d = 0.0;
      const float* w0 = work_.data();
      const float* w1 = work_.data() + tau;
      for (size_t i = 0; i < kWin; ++i) {
        const double diff = static_cast<double>(w0[i]) - static_cast<double>(w1[i]);
        d += diff * diff;
      }
      running_sum += d;
      cmnd[tau] = (running_sum > 1.0e-18) ? (d * static_cast<double>(tau) / running_sum) : 1.0;
    }

    size_t best_tau = 0;
    for (size_t tau = tau_min_; tau <= tau_max_; ++tau) {
      if (cmnd[tau] < 0.10) {
        while (tau + 1u <= tau_max_ && cmnd[tau + 1u] < cmnd[tau]) {
          ++tau;
        }
        best_tau = tau;
        break;
      }
    }
    if (best_tau == 0) {
      double min_val = 1.0;
      size_t min_tau = 0;
      for (size_t tau = tau_min_; tau <= tau_max_; ++tau) {
        if (cmnd[tau] < min_val) {
          min_val = cmnd[tau];
          min_tau = tau;
        }
      }
      if (min_val < 0.25) {
        best_tau = min_tau;
      } else {
        return;
      }
    }

    double better_tau = static_cast<double>(best_tau);
    if (best_tau > 1u && best_tau + 1u <= tau_max_) {
      const double s0 = cmnd[best_tau - 1u];
      const double s1 = cmnd[best_tau];
      const double s2 = cmnd[best_tau + 1u];
      const double denom = 2.0 * (s0 + s2 - 2.0 * s1);
      if (denom > 1.0e-12) {
        const double delta = (s0 - s2) / denom;
        better_tau += std::clamp(delta, -0.5, 0.5);
      }
    }
    if (!(better_tau > 1.0)) {
      return;
    }

    const double hz = decim_sr_ / better_tau;
    if (!std::isfinite(hz) || hz < 25.0 || hz > 1500.0) {
      return;
    }

    const double ref = static_cast<double>(ref_hz_.load(std::memory_order_relaxed));
    const double midi_f = 69.0 + 12.0 * std::log2(hz / ref);

    if (last_midi_ < 0 || smoothed_midi_f_ < -500.0 ||
        std::abs(midi_f - smoothed_midi_f_) > 0.85) {
      smoothed_midi_f_ = midi_f;
    } else {
      smoothed_midi_f_ = smoothed_midi_f_ * 0.62 + midi_f * 0.38;
    }

    // Hysteresis at ±4 cents around semitone midpoint prevents boundary jitter while sweeping linearly.
    int midi_i = static_cast<int>(std::lround(smoothed_midi_f_));
    if (last_midi_ >= 0 && std::abs(smoothed_midi_f_ - static_cast<double>(last_midi_)) < 0.54) {
      midi_i = last_midi_;
    }
    const double cents =
        std::clamp((smoothed_midi_f_ - static_cast<double>(midi_i)) * 100.0, -50.0, 50.0);
    const int note_idx = ((midi_i % 12) + 12) % 12;
    const int octave = (midi_i / 12) - 1;
    const double smoothed_hz = ref * std::pow(2.0, (smoothed_midi_f_ - 69.0) / 12.0);

    last_midi_ = midi_i;
    smoothed_cents_ = static_cast<float>(cents);

    detected_hz_.store(static_cast<float>(smoothed_hz), std::memory_order_relaxed);
    detected_cents_.store(smoothed_cents_, std::memory_order_relaxed);
    detected_note_index_.store(note_idx, std::memory_order_relaxed);
    detected_octave_.store(octave, std::memory_order_relaxed);
    has_pitch_.store(true, std::memory_order_relaxed);
  }

  double sample_rate_ = 48000.0;
  int decim_ = 4;
  double decim_sr_ = 12000.0;
  size_t tau_min_ = 8;
  size_t tau_max_ = 300;
  int hold_frames_ = 18;

  BiquadCoeffs aa_hp_c_{};
  BiquadState aa_hp_s_{};
  BiquadCoeffs aa_lp_c_{};
  BiquadState aa_lp_s_{};
  std::array<float, kRingSize> ring_{};
  std::array<float, kWin + kMaxLag + 2> work_{};
  size_t w_pos_ = 0;
  int decim_cnt_ = 0;
  size_t hop_cnt_ = 0;
  size_t filled_ = 0;
  int silent_hops_ = 0;
  int last_midi_ = -1;
  double smoothed_midi_f_ = -1000.0;
  float smoothed_cents_ = 0.0f;

  std::atomic<bool> enabled_{false};
  std::atomic<bool> reset_pending_{false};
  std::atomic<bool> muted_{false};
  std::atomic<float> detected_hz_{0.0f};
  std::atomic<float> detected_cents_{0.0f};
  std::atomic<int> detected_note_index_{-1};
  std::atomic<int> detected_octave_{-1};
  std::atomic<bool> has_pitch_{false};
  std::atomic<float> ref_hz_{440.0f};
};

}  // namespace rt_amp::dsp
