#pragma once

#include "dsp/Biquad.h"
#include "dsp/MetronomeSamples.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>

namespace rt_amp::dsp {

// Zero-allocation audio-thread click synthesizer mixed post-Output and post-Tuner-Mute.
class Metronome {
 public:
  void prepare(double sample_rate) noexcept {
    sample_rate_ = std::max(8000.0, sample_rate);
    flash_decay_ = std::exp(-1.0 / std::max(1.0, 0.095 * sample_rate_));
    reset();
  }

  void reset() noexcept {
    sub_phase_samples_ = 0.0;
    beat_idx_ = 0;
    sub_idx_ = 0;
    voice_env_ = 0.0;
    voice_env_2_ = 0.0;
    voice_phase_ = 0.0;
    voice_phase_2_ = 0.0;
    voice_lpf_ = 0.0;
    sample_pos_ = 0.0;
    sample_active_ = false;
    flash_env_ = 0.0f;
    need_downbeat_ = true;
    active_beat_.store(enabled_.load(std::memory_order_acquire) ? 0 : -1, std::memory_order_relaxed);
    beat_flash_.store(0.0f, std::memory_order_relaxed);
  }

  void set_enabled(bool en) noexcept {
    const bool prev = enabled_.exchange(en, std::memory_order_acq_rel);
    if (en && !prev) {
      restart_pending_.store(true, std::memory_order_release);
    } else if (!en) {
      active_beat_.store(-1, std::memory_order_relaxed);
      beat_flash_.store(0.0f, std::memory_order_relaxed);
    }
  }
  bool is_enabled() const noexcept { return enabled_.load(std::memory_order_acquire); }

  void set_bpm(float bpm) noexcept {
    bpm_.store(std::clamp(bpm, 30.0f, 300.0f), std::memory_order_relaxed);
  }
  float bpm() const noexcept { return bpm_.load(std::memory_order_relaxed); }

  void set_volume_db(float db) noexcept {
    volume_db_.store(std::clamp(db, -36.0f, 6.0f), std::memory_order_relaxed);
  }
  float volume_db() const noexcept { return volume_db_.load(std::memory_order_relaxed); }

  void set_pan(float pan) noexcept {
    pan_.store(std::clamp(pan, -1.0f, 1.0f), std::memory_order_relaxed);
  }
  float pan() const noexcept { return pan_.load(std::memory_order_relaxed); }

  void set_time_sig(int num, int den) noexcept {
    const int n = std::clamp(num, 1, 16);
    const int d = (den == 2 || den == 8 || den == 16) ? den : 4;
    time_sig_num_.store(n, std::memory_order_relaxed);
    time_sig_den_.store(d, std::memory_order_relaxed);
  }
  int time_sig_num() const noexcept { return time_sig_num_.load(std::memory_order_relaxed); }
  int time_sig_den() const noexcept { return time_sig_den_.load(std::memory_order_relaxed); }

  void set_rhythm(int div) noexcept {
    rhythm_div_.store(std::clamp(div, 0, 3), std::memory_order_relaxed);
  }
  int rhythm() const noexcept { return rhythm_div_.load(std::memory_order_relaxed); }

  void set_sound(int sound) noexcept {
    sound_type_.store(std::clamp(sound, 0, 3), std::memory_order_relaxed);
  }
  int sound() const noexcept { return sound_type_.load(std::memory_order_relaxed); }

  void set_beat_state(int beat_idx, uint8_t state) noexcept {
    if (beat_idx >= 0 && beat_idx < 16) {
      beat_states_[static_cast<size_t>(beat_idx)].store(
          static_cast<uint8_t>(std::min<int>(state, 2)), std::memory_order_relaxed);
    }
  }
  void cycle_beat_state(int beat_idx) noexcept {
    if (beat_idx >= 0 && beat_idx < 16) {
      // Cycle Accent (2) -> Normal (1) -> Mute (0) -> Accent (2)
      const uint8_t cur = beat_states_[static_cast<size_t>(beat_idx)].load(std::memory_order_relaxed);
      const uint8_t next = (cur == 2u) ? 1u : ((cur == 1u) ? 0u : 2u);
      beat_states_[static_cast<size_t>(beat_idx)].store(next, std::memory_order_relaxed);
    }
  }
  uint8_t beat_state(int beat_idx) const noexcept {
    if (beat_idx < 0 || beat_idx >= 16) return 1u;
    return beat_states_[static_cast<size_t>(beat_idx)].load(std::memory_order_relaxed);
  }
  std::array<uint8_t, 16> beat_states() const noexcept {
    std::array<uint8_t, 16> out{};
    for (size_t i = 0; i < 16u; ++i) {
      out[i] = beat_states_[i].load(std::memory_order_relaxed);
    }
    return out;
  }

  void restart_on_downbeat() noexcept {
    restart_pending_.store(true, std::memory_order_release);
  }

  int active_beat() const noexcept { return active_beat_.load(std::memory_order_relaxed); }
  float beat_flash() const noexcept { return beat_flash_.load(std::memory_order_relaxed); }

  void process_add(float* out_l, float* out_r, uint32_t nframes,
                   bool force_active = false) noexcept {
    if (!out_l || !out_r || nframes == 0u) {
      return;
    }
    const bool en = force_active || enabled_.load(std::memory_order_acquire);
    if (!en) {
      if (voice_env_ <= 1.0e-6 && voice_env_2_ <= 1.0e-6 && !sample_active_) {
        active_beat_.store(-1, std::memory_order_relaxed);
        beat_flash_.store(0.0f, std::memory_order_relaxed);
        return;
      }
    }

    if (restart_pending_.exchange(false, std::memory_order_acquire)) {
      sub_phase_samples_ = 0.0;
      beat_idx_ = 0;
      sub_idx_ = 0;
      need_downbeat_ = true;
    }

    const double cur_bpm = static_cast<double>(bpm_.load(std::memory_order_relaxed));
    const int num = std::clamp(time_sig_num_.load(std::memory_order_relaxed), 1, 16);
    const int raw_den = time_sig_den_.load(std::memory_order_relaxed);
    const int den = (raw_den == 2 || raw_den == 8 || raw_den == 16) ? raw_den : 4;
    const int r_div = std::clamp(rhythm_div_.load(std::memory_order_relaxed), 0, 3);
    const int snd = std::clamp(sound_type_.load(std::memory_order_relaxed), 0, 3);

    static constexpr int kSubDivCounts[4] = {1, 2, 3, 4};
    const int sub_count = kSubDivCounts[r_div];
    const double beat_sec = (60.0 / std::max(30.0, cur_bpm)) * (4.0 / static_cast<double>(den));
    const double sub_period_smp = std::max(32.0, (beat_sec * sample_rate_) / static_cast<double>(sub_count));

    const double vol_lin = db_to_linear(static_cast<double>(volume_db_.load(std::memory_order_relaxed)));
    const double pan_v = static_cast<double>(pan_.load(std::memory_order_relaxed));
    const double theta = (pan_v + 1.0) * 0.25 * kPi;
    const double pan_l = kSqrt2 * std::cos(theta) * vol_lin;
    const double pan_r = kSqrt2 * std::sin(theta) * vol_lin;

    for (uint32_t i = 0; i < nframes; ++i) {
      if (en) {
        if (need_downbeat_) {
          need_downbeat_ = false;
          trigger_step(num, snd);
          sub_phase_samples_ = 0.0;
        } else {
          sub_phase_samples_ += 1.0;
          if (sub_phase_samples_ >= sub_period_smp) {
            sub_phase_samples_ -= sub_period_smp;
            ++sub_idx_;
            if (sub_idx_ >= sub_count) {
              sub_idx_ = 0;
              beat_idx_ = (beat_idx_ + 1) % num;
            }
            trigger_step(num, snd);
          }
        }
      }

      const double click_s = render_voice_sample(snd);
      if (click_s != 0.0) {
        out_l[i] = sanitize_sample(out_l[i] + static_cast<float>(click_s * pan_l));
        out_r[i] = sanitize_sample(out_r[i] + static_cast<float>(click_s * pan_r));
      }

      flash_env_ *= static_cast<float>(flash_decay_);
    }

    if (en) {
      active_beat_.store(beat_idx_ % num, std::memory_order_relaxed);
      beat_flash_.store(std::clamp(flash_env_, 0.0f, 1.0f), std::memory_order_relaxed);
    }
  }

  // Sample-accurate grid-synced click renderer: triggers beats only on samples where triggers[i] >= 0.
  void process_add_triggered(float* out_l, float* out_r, uint32_t nframes,
                             const int8_t* triggers, bool active) noexcept {
    if (!out_l || !out_r || nframes == 0u) {
      return;
    }
    const bool has_tail = (voice_env_ > 1.0e-6 || voice_env_2_ > 1.0e-6 || sample_active_);
    if (!active && !has_tail) {
      active_beat_.store(-1, std::memory_order_relaxed);
      beat_flash_.store(0.0f, std::memory_order_relaxed);
      return;
    }

    const int num = std::clamp(time_sig_num_.load(std::memory_order_relaxed), 1, 16);
    const int snd = std::clamp(sound_type_.load(std::memory_order_relaxed), 0, 3);
    const double vol_lin = db_to_linear(static_cast<double>(volume_db_.load(std::memory_order_relaxed)));
    const double pan_v = static_cast<double>(pan_.load(std::memory_order_relaxed));
    const double theta = (pan_v + 1.0) * 0.25 * kPi;
    const double pan_l = kSqrt2 * std::cos(theta) * vol_lin;
    const double pan_r = kSqrt2 * std::sin(theta) * vol_lin;

    for (uint32_t i = 0; i < nframes; ++i) {
      if (active && triggers != nullptr && triggers[i] >= 0) {
        beat_idx_ = static_cast<int>(triggers[i]) % num;
        sub_idx_ = 0;
        trigger_step(num, snd);
      }

      const double click_s = render_voice_sample(snd);
      if (click_s != 0.0) {
        out_l[i] = sanitize_sample(out_l[i] + static_cast<float>(click_s * pan_l));
        out_r[i] = sanitize_sample(out_r[i] + static_cast<float>(click_s * pan_r));
      }

      flash_env_ *= static_cast<float>(flash_decay_);
    }

    if (active) {
      active_beat_.store(beat_idx_ % num, std::memory_order_relaxed);
      beat_flash_.store(std::clamp(flash_env_, 0.0f, 1.0f), std::memory_order_relaxed);
    } else {
      active_beat_.store(-1, std::memory_order_relaxed);
      beat_flash_.store(0.0f, std::memory_order_relaxed);
    }
  }

 private:
  double render_voice_sample(int snd) noexcept {
    double click_s = 0.0;
    if (snd == 3 && sample_active_) {
      const size_t idx0 = static_cast<size_t>(sample_pos_);
      if (idx0 + 1u < kMarimbaSampleLen) {
        const double frac = sample_pos_ - static_cast<double>(idx0);
        const int16_t* tbl = sample_hi_ ? kMarimbaHi : kMarimbaLo;
        const double s0 = static_cast<double>(tbl[idx0]) / 32768.0;
        const double s1 = static_cast<double>(tbl[idx0 + 1u]) / 32768.0;
        click_s = (s0 + frac * (s1 - s0)) * voice_amp_;
        sample_pos_ += sample_inc_;
      } else {
        sample_active_ = false;
      }
    } else if (voice_env_ > 1.0e-7 || voice_env_2_ > 1.0e-7) {
      if (snd == 0) {
        // Blip: clean sine burst
        voice_phase_ += voice_inc_;
        if (voice_phase_ >= 1.0) voice_phase_ -= 1.0;
        click_s = std::sin(kTwoPi * voice_phase_) * voice_env_ * voice_amp_;
        voice_env_ *= voice_decay_;
      } else if (snd == 1) {
        // Wood: dual-mode resonant woodblock
        voice_phase_ += voice_inc_;
        if (voice_phase_ >= 1.0) voice_phase_ -= 1.0;
        voice_phase_2_ += voice_inc_2_;
        if (voice_phase_2_ >= 1.0) voice_phase_2_ -= 1.0;
        const double body = 0.72 * std::sin(kTwoPi * voice_phase_) * voice_env_ +
                            0.28 * std::sin(kTwoPi * voice_phase_2_) * voice_env_2_;
        click_s = body * voice_amp_;
        voice_env_ *= voice_decay_;
        voice_env_2_ *= voice_decay_2_;
      } else if (snd == 2) {
        // Click: crisp transient tick + resonant ping
        voice_phase_ += voice_inc_;
        if (voice_phase_ >= 1.0) voice_phase_ -= 1.0;
        const double raw_tick =
            (0.65 * std::sin(kTwoPi * voice_phase_) + 0.35 * ((voice_env_ > 0.75) ? 1.0 : 0.0)) *
            voice_env_;
        voice_lpf_ += 0.45 * (raw_tick - voice_lpf_);
        click_s = voice_lpf_ * voice_amp_;
        voice_env_ *= voice_decay_;
      }
    }
    return click_s;
  }
  void trigger_step(int num_beats, int snd) noexcept {
    const int b = beat_idx_ % std::clamp(num_beats, 1, 16);
    const uint8_t st = beat_states_[static_cast<size_t>(b)].load(std::memory_order_relaxed);
    if (sub_idx_ == 0) {
      flash_env_ = (st == 0u) ? 0.2f : 1.0f;
    }
    if (st == 0u) {
      return;  // Muted beat (and its subdivisions)
    }

    const bool is_sub = (sub_idx_ > 0);
    const bool is_accent = (!is_sub && st == 2u);
    voice_amp_ = is_accent ? 0.56 : (is_sub ? 0.20 : 0.36);

    if (snd == 3) {
      // Pro Tools Marimba (PCM 44.1 kHz HI / LO)
      sample_pos_ = 0.0;
      sample_inc_ = kMarimbaSampleRate / sample_rate_;
      sample_hi_ = is_accent;
      sample_active_ = true;
      voice_amp_ = is_accent ? 0.72 : (is_sub ? 0.28 : 0.50);
      voice_env_ = 0.0;
      voice_env_2_ = 0.0;
    } else if (snd == 0) {
      sample_active_ = false;
      // Blip
      const double f = is_accent ? 1560.0 : (is_sub ? 820.0 : 1040.0);
      voice_inc_ = f / sample_rate_;
      voice_decay_ = std::exp(-1.0 / std::max(1.0, (is_sub ? 0.011 : 0.016) * sample_rate_));
      voice_env_ = 1.0;
      voice_env_2_ = 0.0;
      voice_phase_ = 0.0;
    } else if (snd == 1) {
      sample_active_ = false;
      // Wood
      const double f1 = is_accent ? 1120.0 : (is_sub ? 680.0 : 840.0);
      const double f2 = f1 * 2.15;
      voice_inc_ = f1 / sample_rate_;
      voice_inc_2_ = f2 / sample_rate_;
      voice_decay_ = std::exp(-1.0 / std::max(1.0, 0.014 * sample_rate_));
      voice_decay_2_ = std::exp(-1.0 / std::max(1.0, 0.006 * sample_rate_));
      voice_env_ = 1.0;
      voice_env_2_ = 1.0;
      voice_phase_ = 0.0;
      voice_phase_2_ = 0.0;
    } else {
      sample_active_ = false;
      // Click
      const double f = is_accent ? 2600.0 : (is_sub ? 1400.0 : 1900.0);
      voice_inc_ = f / sample_rate_;
      voice_decay_ = std::exp(-1.0 / std::max(1.0, 0.0055 * sample_rate_));
      voice_env_ = 1.0;
      voice_env_2_ = 0.0;
      voice_phase_ = 0.0;
      voice_lpf_ = 0.0;
    }
  }

  double sample_rate_ = 48000.0;
  double flash_decay_ = 0.999;

  std::atomic<bool> enabled_{false};
  std::atomic<bool> restart_pending_{false};
  std::atomic<float> bpm_{120.0f};
  std::atomic<float> volume_db_{0.0f};
  std::atomic<float> pan_{0.0f};
  std::atomic<int> time_sig_num_{4};
  std::atomic<int> time_sig_den_{4};
  std::atomic<int> rhythm_div_{0};
  std::atomic<int> sound_type_{0};
  std::array<std::atomic<uint8_t>, 16> beat_states_{2u, 1u, 1u, 1u, 1u, 1u, 1u, 1u,
                                                    1u, 1u, 1u, 1u, 1u, 1u, 1u, 1u};

  std::atomic<int> active_beat_{-1};
  std::atomic<float> beat_flash_{0.0f};

  double sub_phase_samples_ = 0.0;
  int beat_idx_ = 0;
  int sub_idx_ = 0;
  bool need_downbeat_ = true;

  double voice_env_ = 0.0;
  double voice_env_2_ = 0.0;
  double voice_phase_ = 0.0;
  double voice_phase_2_ = 0.0;
  double voice_inc_ = 0.0;
  double voice_inc_2_ = 0.0;
  double voice_decay_ = 0.99;
  double voice_decay_2_ = 0.98;
  double voice_amp_ = 0.36;
  double voice_lpf_ = 0.0;
  double sample_pos_ = 0.0;
  double sample_inc_ = 1.0;
  bool sample_active_ = false;
  bool sample_hi_ = false;
  float flash_env_ = 0.0f;
};

}  // namespace rt_amp::dsp
