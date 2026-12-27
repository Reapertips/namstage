#pragma once

#include "dsp/Biquad.h"
#include "dsp/NamSlot.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>

namespace rt_amp::dsp {

// 8x polyphase oversampled analog-modeled Drive engine (5 distinct circuits + NAM Drive host).
// Mode 0 (Tight 808) preserves exact sample parity with RT_Tight_Drive.jsfx mode 0.
class TightDrive {
 public:
  static constexpr uint32_t kChunkSize = 256;

  static double nam_input_pct_to_db(double pct) noexcept {
    const double p = std::clamp(pct, 0.0, 100.0);
    if (p <= 50.0) {
      return (p / 50.0 - 1.0) * 12.0;  // 0% -> -12 dB, 50% -> 0 dB
    }
    return ((p - 50.0) / 50.0) * 18.0;  // 50% -> 0 dB, 100% -> +18 dB
  }

  static double nam_input_db_to_pct(double db) noexcept {
    const double c = std::clamp(db, -12.0, 18.0);
    if (c <= 0.0) {
      return 50.0 * (1.0 + c / 12.0);
    }
    return 50.0 + 50.0 * (c / 18.0);
  }

  void prepare(double sample_rate) noexcept {
    sample_rate_ = std::max(8000.0, sample_rate);
    mix_smoother_.set_tau(0.005, sample_rate_);
    drive_smoother_.set_tau(0.005, sample_rate_);
    tone_smoother_.set_tau(0.005, sample_rate_);
    level_smoother_.set_tau(0.005, sample_rate_);
    bright_smoother_.set_tau(0.005, sample_rate_);
    nam_tight_smoother_.set_tau(0.005, sample_rate_);
    custom_nam_.prepare(sample_rate_);
    factory_nam_.prepare(sample_rate_);
    snap_targets();
    reset();
  }

  void set_enabled(bool enabled) noexcept { enabled_ = enabled; }
  void set_drive(double pct) noexcept { drive_pct_ = std::clamp(pct, 0.0, 100.0); }
  void set_tone(double pct) noexcept { tone_pct_ = std::clamp(pct, 0.0, 100.0); }
  void set_attack(int atk) noexcept { attack_ = std::clamp(atk, 0, 5); }
  void set_level_db(double db) noexcept { level_db_ = std::clamp(db, -12.0, 18.0); }
  void set_bright_db(double db) noexcept { bright_db_ = std::clamp(db, -6.0, 6.0); }
  void set_nam_tight_hz(double hz) noexcept { nam_tight_hz_ = std::clamp(hz, 0.0, 300.0); }
  void set_mode(int mode) noexcept { mode_ = std::clamp(mode, 0, 8); }
  bool is_nam_mode() const noexcept {
    return custom_nam_.has_model() || (mode_ >= 5 && factory_nam_.has_model());
  }

  bool load_custom_nam(const std::filesystem::path& path) {
    return custom_nam_.load_from_file(path);
  }
  void clear_custom_nam() { custom_nam_.clear(); }
  bool load_factory_nam(size_t factory_drive_index) {
    if (factory_drive_index >= assets::factory_drive_count()) {
      return false;
    }
    const auto& desc = assets::factory_drive(factory_drive_index);
    return factory_nam_.load_from_embedded_blob(desc.blob_nam_index, desc.input_trim_db,
                                                desc.output_trim_db);
  }
  void clear_factory_nam() { factory_nam_.clear(); }
  bool has_factory_nam() const noexcept { return factory_nam_.has_model(); }
  void commit_pending_immediately() noexcept {
    custom_nam_.commit_pending_immediately();
    factory_nam_.commit_pending_immediately();
  }
  void promote_pending_rt_instant() noexcept {
    custom_nam_.promote_pending_rt_instant();
    factory_nam_.promote_pending_rt_instant();
  }
  bool has_custom_nam() const noexcept { return custom_nam_.has_model(); }
  bool is_active_nam_a2() const noexcept {
    if (custom_nam_.has_model()) return custom_nam_.is_active_model_a2();
    if (mode_ >= 5 && factory_nam_.has_model()) return factory_nam_.is_active_model_a2();
    return false;
  }
  NamFormat active_nam_format() const noexcept {
    if (custom_nam_.has_model()) return custom_nam_.active_model_format();
    if (mode_ >= 5 && factory_nam_.has_model()) return factory_nam_.active_model_format();
    return NamFormat::kNone;
  }

  void snap_targets() noexcept {
    mix_smoother_.snap(enabled_ ? 1.0 : 0.0);
    drive_smoother_.snap(drive_pct_);
    tone_smoother_.snap(tone_pct_);
    level_smoother_.snap(level_db_);
    bright_smoother_.snap(bright_db_);
    nam_tight_smoother_.snap(nam_tight_hz_);
    last_attack_ = attack_;
    last_mode_ = mode_;
    update_params(drive_pct_, tone_pct_, attack_, level_db_, bright_db_, nam_tight_hz_, mode_);
  }

  void reset() noexcept {
    ch_[0].reset();
    ch_[1].reset();
    custom_nam_.reset();
    factory_nam_.reset();
    sleep_cnt_ = 0;
    is_sleeping_ = true;
    mono_mode_ = true;
    clip_meter_.store(0.0f, std::memory_order_relaxed);
  }

  float clip_meter() const noexcept { return clip_meter_.load(std::memory_order_relaxed); }
  uint32_t latency_samples() const noexcept {
    if (custom_nam_.has_model()) {
      return custom_nam_.latency_samples();
    }
    if (mode_ >= 5 && factory_nam_.has_model()) {
      return factory_nam_.latency_samples();
    }
    return 0u;
  }

  void process(const float* in_l,
               const float* in_r,
               float* out_l,
               float* out_r,
               uint32_t nframes) noexcept {
    custom_nam_.poll_pending_rt();
    factory_nam_.poll_pending_rt();
    const double target_mix = enabled_ ? 1.0 : 0.0;
    const bool fast_bypass = !enabled_ && mix_smoother_.settled(0.0);
    if (fast_bypass) {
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
      clip_meter_.store(0.0f, std::memory_order_relaxed);
      return;
    }

    if (custom_nam_.has_model()) {
      uint32_t offset = 0;
      while (offset < nframes) {
        const uint32_t chunk = std::min(kChunkSize, nframes - offset);
        process_nam_chunk(custom_nam_, in_l + offset, in_r + offset, out_l + offset,
                          out_r + offset, chunk);
        offset += chunk;
      }
      clip_meter_.store(0.0f, std::memory_order_relaxed);
      return;
    }
    if (mode_ >= 5 && factory_nam_.has_model()) {
      uint32_t offset = 0;
      while (offset < nframes) {
        const uint32_t chunk = std::min(kChunkSize, nframes - offset);
        process_nam_chunk(factory_nam_, in_l + offset, in_r + offset, out_l + offset,
                          out_r + offset, chunk);
        offset += chunk;
      }
      clip_meter_.store(0.0f, std::memory_order_relaxed);
      return;
    }

    bool chunk_stereo = false;
    if (mono_mode_) {
      for (uint32_t i = 0; i < nframes; ++i) {
        if (std::abs(in_l[i] - in_r[i]) > 1.0e-7f) {
          chunk_stereo = true;
          break;
        }
      }
      if (chunk_stereo) {
        mono_mode_ = false;
        ch_[1] = ch_[0];
      }
    }

    double cur_meter = static_cast<double>(clip_meter_.load(std::memory_order_relaxed));
    const bool block_moved =
        (attack_ != last_attack_) || (mode_ != last_mode_) ||
        !drive_smoother_.settled(drive_pct_) || !tone_smoother_.settled(tone_pct_) ||
        !level_smoother_.settled(level_db_) || !bright_smoother_.settled(bright_db_);

    for (uint32_t i = 0; i < nframes; ++i) {
      const bool discrete_changed = (attack_ != last_attack_) || (mode_ != last_mode_);
      const bool cont_moving = !drive_smoother_.settled(drive_pct_) ||
                               !tone_smoother_.settled(tone_pct_) ||
                               !level_smoother_.settled(level_db_) ||
                               !bright_smoother_.settled(bright_db_);

      const double d_cur = drive_smoother_.next(drive_pct_);
      const double t_cur = tone_smoother_.next(tone_pct_);
      const double l_cur = level_smoother_.next(level_db_);
      const double b_cur = bright_smoother_.next(bright_db_);
      const double nt_cur = nam_tight_smoother_.next(nam_tight_hz_);

      if (discrete_changed || (cont_moving && (i & 31u) == 0u)) {
        if (mode_ != last_mode_) {
          ch_[0].mem[76] = 0.0;
          ch_[1].mem[76] = 0.0;
        }
        last_attack_ = attack_;
        last_mode_ = mode_;
        update_params(d_cur, t_cur, attack_, l_cur, b_cur, nt_cur, mode_);
      } else if (cont_moving) {
        out_gain_ = db_to_linear(l_cur + kBaseTrimDb + level_offset_db_);
        const double d = std::clamp(d_cur * 0.01, 0.0, 1.0);
        if (circuit_mode_ == 1) {
          klon_clean_blend_ = 0.68 - 0.50 * d;
          klon_dirt_blend_ = 0.45 + 0.55 * d;
          klon_drive_gain_ = 1.6 + d * 11.5;
        } else if (circuit_mode_ == 2) {
          rat_pre_gain_ = 1.0 + d * 1.4;
          rat_gain_mul_ = 2.2 + d * 24.0;
          rat_max_dv_ = (0.45 + (1.0 - d) * 0.65) * (48000.0 / std::max(8000.0, sample_rate_));
        } else if (circuit_mode_ == 3) {
          blues_gain_mul_ = 1.45 + d * 8.5;
        } else if (circuit_mode_ == 4) {
          boost33_gain_ = db_to_linear(2.0 + d * 16.0);
        }
      }

      const double wet_mix = mix_smoother_.next(target_mix);
      const double raw_l = static_cast<double>(sanitize_sample(in_l[i]));
      const double raw_r = static_cast<double>(sanitize_sample(in_r[i]));

      if (std::abs(raw_l) >= kSleepThreshold || std::abs(raw_r) >= kSleepThreshold) {
        is_sleeping_ = false;
        sleep_cnt_ = 0;
      }

      double wet_l = 0.0;
      double wet_r = 0.0;
      if (is_sleeping_) {
        cur_meter *= meter_rel_;
      } else {
        double max_vf = 0.0;
        wet_l = process_channel(ch_[0], raw_l, max_vf);
        wet_r = mono_mode_ ? wet_l : process_channel(ch_[1], raw_r, max_vf);

        if (max_vf > cur_meter) {
          cur_meter = max_vf;
        } else {
          cur_meter *= meter_rel_;
        }

        if (std::abs(raw_l) < kSleepThreshold && std::abs(raw_r) < kSleepThreshold &&
            std::abs(wet_l) < kSleepThreshold && std::abs(wet_r) < kSleepThreshold) {
          ++sleep_cnt_;
          if (sleep_cnt_ >= sleep_hold_) {
            is_sleeping_ = true;
            ch_[0].reset();
            ch_[1].reset();
            cur_meter = 0.0;
          }
        } else {
          sleep_cnt_ = 0;
        }
      }

      out_l[i] = static_cast<float>(raw_l + wet_mix * (wet_l - raw_l));
      out_r[i] = static_cast<float>(raw_r + wet_mix * (wet_r - raw_r));
    }

    if (block_moved && drive_smoother_.settled(drive_pct_) &&
        tone_smoother_.settled(tone_pct_) && level_smoother_.settled(level_db_) &&
        bright_smoother_.settled(bright_db_)) {
      last_attack_ = attack_;
      last_mode_ = mode_;
      update_params(drive_pct_, tone_pct_, attack_, level_db_, bright_db_, nam_tight_hz_, mode_);
    }

    clip_meter_.store(static_cast<float>(cur_meter), std::memory_order_relaxed);
  }

 private:
  static constexpr double kVinScale = 0.85;
  static constexpr double kBaseTrimDb = -6.3;

  // 8x Cascaded Butterworth Polyphase Half-Band Allpass Coefficients
  static constexpr double kA1[4] = {0.008586551, 0.080954209, 0.247945074, 0.570274096};
  static constexpr double kB1[4] = {0.034943721, 0.150080359, 0.383376177, 0.831051850};
  static constexpr double kA2[2] = {0.031091204, 0.333333333};
  static constexpr double kB2[2] = {0.132474331, 0.704088191};
  static constexpr double kA3 = 0.105572809;
  static constexpr double kB3 = 0.527860409;

  struct ChannelState {
    double mem[80]{};
    BiquadState bq[5]{};
    double nam_mem[2]{};
    BiquadState nam_bq[4]{};  // [0]=Pre-NAM Tight HP2, [1]=Post Tilt LowShelf, [2]=Post Tilt HighShelf, [3]=spare
    double prev_vf = 0.0;

    void reset() noexcept {
      std::fill(std::begin(mem), std::end(mem), 0.0);
      for (auto& s : bq) {
        s.reset();
      }
      nam_mem[0] = 0.0;
      nam_mem[1] = 0.0;
      for (auto& s : nam_bq) {
        s.reset();
      }
      prev_vf = 0.0;
    }
  };

  static double ap4_run(double x, double* m, const double* a) noexcept {
    for (int k = 0; k < 4; ++k) {
      const int idx = k * 2;
      const double y = a[k] * (x - m[idx + 1]) + m[idx];
      m[idx] = x;
      m[idx + 1] = y;
      x = y;
    }
    return x;
  }

  static double ap2_run(double x, double* m, const double* a) noexcept {
    for (int k = 0; k < 2; ++k) {
      const int idx = k * 2;
      const double y = a[k] * (x - m[idx + 1]) + m[idx];
      m[idx] = x;
      m[idx + 1] = y;
      x = y;
    }
    return x;
  }

  static double ap1_run(double x, double* m, double a) noexcept {
    const double y = a * (x - m[1]) + m[0];
    m[0] = x;
    m[1] = y;
    return y;
  }

  void process_nam_chunk(NamSlot& slot,
                         const float* in_l,
                         const float* in_r,
                         float* out_l,
                         float* out_r,
                         uint32_t chunk) noexcept {
    for (uint32_t i = 0; i < chunk; ++i) {
      const bool discrete_changed = (attack_ != last_attack_) || (mode_ != last_mode_);
      const bool cont_moving = !drive_smoother_.settled(drive_pct_) ||
                               !tone_smoother_.settled(tone_pct_) ||
                               !level_smoother_.settled(level_db_) ||
                               !bright_smoother_.settled(bright_db_) ||
                               !nam_tight_smoother_.settled(nam_tight_hz_);
      const double d_cur = drive_smoother_.next(drive_pct_);
      const double t_cur = tone_smoother_.next(tone_pct_);
      const double l_cur = level_smoother_.next(level_db_);
      const double b_cur = bright_smoother_.next(bright_db_);
      const double nt_cur = nam_tight_smoother_.next(nam_tight_hz_);
      if (discrete_changed || (cont_moving && (i & 31u) == 0u)) {
        last_attack_ = attack_;
        last_mode_ = mode_;
        update_params(d_cur, t_cur, attack_, l_cur, b_cur, nt_cur, mode_);
      } else if (cont_moving) {
        nam_out_gain_ = db_to_linear(l_cur);
      }
      // NAM Drive Input: bipolar -12..+18 dB (50% center = +0.0 dB unity)
      const double pre_gain = db_to_linear(nam_input_pct_to_db(d_cur));
      const float sl = sanitize_sample(in_l[i]);
      const float sr = sanitize_sample(in_r[i]);
      nam_dry_l_[i] = sl;
      nam_dry_r_[i] = sr;

      auto run_pre = [&](ChannelState& st, double x) -> float {
        const double xd = x + kAntiDenorm;
        const double s0 = st.nam_mem[0];
        double vh0 = (xd - s0) * inv_1_nam_dc_in_;
        st.nam_mem[0] = s0 + 2.0 * g_nam_dc_in_ * vh0;
        if (nam_tight_hp_on_) {
          vh0 = st.nam_bq[0].process(vh0, nam_pre_hp_bq_);
        }
        return static_cast<float>(vh0 * pre_gain);
      };
      nam_in_l_[i] = run_pre(ch_[0], static_cast<double>(sl));
      nam_in_r_[i] = run_pre(ch_[1], static_cast<double>(sr));
    }

    slot.process(nam_in_l_.data(), nam_in_r_.data(), nam_wet_l_.data(), nam_wet_r_.data(), chunk);

    const double target_mix = enabled_ ? 1.0 : 0.0;
    for (uint32_t i = 0; i < chunk; ++i) {
      const double wet_mix = mix_smoother_.next(target_mix);
      double yl = static_cast<double>(nam_wet_l_[i]);
      double yr = static_cast<double>(nam_wet_r_[i]);
      if (nam_tilt_on_) {
        yl = ch_[0].nam_bq[1].process(yl, nam_post_bq_[0]);
        yl = ch_[0].nam_bq[2].process(yl, nam_post_bq_[1]);
        yr = ch_[1].nam_bq[1].process(yr, nam_post_bq_[0]);
        yr = ch_[1].nam_bq[2].process(yr, nam_post_bq_[1]);
      }
      yl *= nam_out_gain_;
      yr *= nam_out_gain_;
      const double dl = static_cast<double>(nam_dry_l_[i]);
      const double dr = static_cast<double>(nam_dry_r_[i]);
      out_l[i] = static_cast<float>(dl + wet_mix * (yl - dl));
      out_r[i] = static_cast<float>(dr + wet_mix * (yr - dr));
    }
  }

  // High-precision branchless IEEE-754 exp(x) (~1e-11 rel error, <-180 dB, ~4x faster than libm)
  static inline double fast_exp_d(double x) noexcept {
    x = std::clamp(x, -700.0, 700.0);
    constexpr double kInvLn2 = 1.44269504088896340736;
    constexpr double kLn2Hi = 0.69314718055994530942;
    const double kf = std::floor(x * kInvLn2 + 0.5);
    const int64_t k = static_cast<int64_t>(kf);
    const double r = x - kf * kLn2Hi;
    // Degree-5 minimax polynomial for exp(r) on [-ln2/2, ln2/2]
    const double p = 1.0 + r * (1.0 + r * (0.5 + r * (0.16666666666666666 +
                     r * (0.041666666666666664 + r * 0.008333333333333333))));
    const uint64_t exp_bits = static_cast<uint64_t>(k + 1023) << 52;
    double scale = 1.0;
    std::memcpy(&scale, &exp_bits, sizeof(double));
    return p * scale;
  }

  static inline double fast_tanh_d(double x) noexcept {
    if (x >= 18.0) return 1.0;
    if (x <= -18.0) return -1.0;
    const double e = fast_exp_d(-2.0 * std::abs(x));
    const double t = (1.0 - e) / (1.0 + e);
    return (x >= 0.0) ? t : -t;
  }

  double ode_clip_sample(double x_os, ChannelState& st, double& frame_max_vf) const noexcept {
    // Circuit 1: Klon Clean (parallel clean-blend + 1k push + Ge asymmetric clip + high-headroom charge pump)
    if (circuit_mode_ == 1) {
      const double vin = x_os * kVinScale;
      const double clean_branch = vin * klon_clean_blend_;
      // Shunt HPF pushes upper-mids above ~1 kHz into Ge diodes
      const double s_hp = st.mem[62];
      const double v_hp = (vin - s_hp) * inv_1_clip_hp_;
      st.mem[62] = s_hp + 2.0 * g_clip_hp_ * v_hp;
      const double drv_in = v_hp * klon_drive_gain_;
      // Germanium soft-knee asymmetric clip (~0.35V threshold, +18V charge-pump ceiling 9.0)
      const double asym = drv_in + 0.04 * drv_in * drv_in;
      const double clipped = 0.68 * fast_tanh_d(asym * 1.45);
      frame_max_vf = std::max(frame_max_vf, std::abs(clipped));
      double v_out = clean_branch + clipped * klon_dirt_blend_;
      v_out = 8.5 * fast_tanh_d(v_out * (1.0 / 8.5));
      return v_out / kVinScale;
    }

    // Circuit 2: Rodent RAT (LM308 op-amp slew limiter + hard Si clip to ground)
    if (circuit_mode_ == 2) {
      double vin = x_os * kVinScale * rat_pre_gain_;
      const double prev_slew = st.mem[76];
      const double dv = std::clamp(vin - prev_slew, -rat_max_dv_, rat_max_dv_);
      vin = prev_slew + dv;
      st.mem[76] = vin;
      // High-gain stage into hard Silicon clipping (~0.62V hard knee)
      const double s_hp = st.mem[62];
      const double v_hp = (vin - s_hp) * inv_1_clip_hp_;
      st.mem[62] = s_hp + 2.0 * g_clip_hp_ * v_hp;
      const double gain_v = v_hp * rat_gain_mul_;
      const double abs_v = std::abs(gain_v);
      const double knee = 0.62;
      double vf = (abs_v <= knee)
                      ? gain_v
                      : ((gain_v >= 0.0 ? 1.0 : -1.0) * (knee + 0.34 * fast_tanh_d((abs_v - knee) * 1.8)));
      // Subtle asymmetry for odd+even grind
      vf = vf - 0.03 * vf * vf;
      frame_max_vf = std::max(frame_max_vf, std::min(1.0, abs_v * 0.25));
      return (0.85 * vf) / kVinScale;
    }

    // Circuit 3: Blues Warm (open-bass dual soft clip, Bluesbreaker style)
    if (circuit_mode_ == 3) {
      const double vin = x_os * kVinScale;
      const double s_hp = st.mem[62];
      const double v_hp = (vin - s_hp) * inv_1_clip_hp_;
      st.mem[62] = s_hp + 2.0 * g_clip_hp_ * v_hp;
      const double pushed = v_hp * blues_gain_mul_;
      // Two gentle soft-saturation stages preserving touch dynamics & warm lows
      const double s1 = 0.95 * fast_tanh_d(pushed + 0.04 * pushed * pushed);
      const double s2 = 0.88 * fast_tanh_d(s1 * 1.12);
      frame_max_vf = std::max(frame_max_vf, std::abs(s2 - pushed * 0.15));
      const double v_out = 0.25 * vin + s2;
      return v_out / kVinScale;
    }

    // Circuit 4: Boost 33 (Fortin 33 clean tight surgical boost, ultra-high headroom)
    if (circuit_mode_ == 4) {
      const double vin = x_os * kVinScale;
      const double s_hp = st.mem[62];
      const double v_hp = (vin - s_hp) * inv_1_clip_hp_;
      st.mem[62] = s_hp + 2.0 * g_clip_hp_ * v_hp;
      const double boosted = v_hp * boost33_gain_;
      // Clean surgical transient peak protection (+16 dB+ headroom, subtle 2nd harmonic warmth)
      const double v_out = 3.8 * fast_tanh_d(boosted * (1.0 / 3.8));
      frame_max_vf = std::max(frame_max_vf, std::min(1.0, std::abs(boosted) * 0.18));
      return v_out / kVinScale;
    }

    // Circuit 0: Tight 808 (warm-started Newton-Raphson TS808 ODE with fast_exp_d)
    const double vin = x_os * kVinScale;

    // Shunt leg (R4 + C3) TPT HPF at 8x rate
    const double s_hp = st.mem[62];
    const double v_hp = (vin - s_hp) * inv_1_clip_hp_;
    st.mem[62] = s_hp + 2.0 * g_clip_hp_ * v_hp;
    const double i_in = v_hp * inv_r4_;

    const double s_c4 = st.mem[63];
    const double i_rhs = i_in + s_c4;

    // Fast-path linear region below diode conduction knee (~0.25V -> diode current < 1e-8 A)
    double vf = 0.0;
    if (std::abs(i_rhs) < 0.25 * g_lin_) {
      vf = i_rhs / g_lin_;
    } else {
      // Warm-start from previous 8x sample's diode voltage (converges in 1-2 iterations in steady state,
      // up to 4 iterations with wide step clamp for abrupt sign-reversal transients).
      vf = std::clamp(st.prev_vf, -0.95, 0.95);
      for (int it = 0; it < 4; ++it) {
        const double u = std::clamp(vf * d_inv_p_, -35.0, 35.0);
        const double ep = fast_exp_d(u);
        const double em = 1.0 / ep;
        const double fval = g_lin_ * vf + d_is_ * (ep - em) - i_rhs;
        const double df = g_lin_ + d_is_ * d_inv_p_ * (ep + em);
        const double step = std::clamp(fval / df, -0.45, 0.45);
        vf -= step;
        if (std::abs(step) < 1.0e-5) break;
      }
    }
    st.prev_vf = vf;

    st.mem[63] = 2.0 * g_c4_ * vf - s_c4;
    frame_max_vf = std::max(frame_max_vf, std::abs(vf));

    double v_out = vin + vf;
    const double vr = std::clamp(v_out * (1.0 / 4.5), -10.0, 10.0);
    if (std::abs(vr) > 0.0001) {
      v_out = 4.5 * fast_tanh_d(vr);
    }
    return v_out / kVinScale;
  }

  double process_channel(ChannelState& st, double x_in, double& frame_max_vf) const noexcept {
    const double x = x_in + kAntiDenorm;

    // 1. Sub-sonic 25 Hz TPT HPF
    const double s0 = st.mem[60];
    const double vh0 = (x - s0) * inv_1_dc_in_;
    st.mem[60] = s0 + 2.0 * g_dc_in_ * vh0;

    // 2. Attack pre-tighten 2nd-order (-12 dB/oct) TPT HPF
    const double s1 = st.mem[61];
    const double vh1 = (vh0 - s1) * inv_1_pre_hp_;
    st.mem[61] = s1 + 2.0 * g_pre_hp_ * vh1;

    const double s2 = st.mem[65];
    const double vh2 = (vh1 - s2) * inv_1_pre_hp_;
    st.mem[65] = s2 + 2.0 * g_pre_hp_ * vh2;

    // 3. Upsample 1x -> 8x (exact state slot parity with RT_Tight_Drive.jsfx)
    const double s1_0 = ap4_run(vh2, st.mem + 0, kA1);
    const double s1_1 = ap4_run(vh2, st.mem + 8, kB1);
    const double u0 = ap2_run(s1_0, st.mem + 16, kA2);
    const double u1 = ap2_run(s1_0, st.mem + 20, kB2);
    const double u2 = ap2_run(s1_1, st.mem + 16, kA2);
    const double u3 = ap2_run(s1_1, st.mem + 20, kB2);
    const double w0 = ap1_run(u0, st.mem + 66, kA3);
    const double w1 = ap1_run(u0, st.mem + 68, kB3);
    const double w2 = ap1_run(u1, st.mem + 66, kA3);
    const double w3 = ap1_run(u1, st.mem + 68, kB3);
    const double w4 = ap1_run(u2, st.mem + 66, kA3);
    const double w5 = ap1_run(u2, st.mem + 68, kB3);
    const double w6 = ap1_run(u3, st.mem + 66, kA3);
    const double w7 = ap1_run(u3, st.mem + 68, kB3);

    // 4. Nonlinear TS808 op-amp + diode ODE at 8x rate
    const double z0 = ode_clip_sample(w0, st, frame_max_vf);
    const double z1 = ode_clip_sample(w1, st, frame_max_vf);
    const double z2 = ode_clip_sample(w2, st, frame_max_vf);
    const double z3 = ode_clip_sample(w3, st, frame_max_vf);
    const double z4 = ode_clip_sample(w4, st, frame_max_vf);
    const double z5 = ode_clip_sample(w5, st, frame_max_vf);
    const double z6 = ode_clip_sample(w6, st, frame_max_vf);
    const double z7 = ode_clip_sample(w7, st, frame_max_vf);

    // 5. Downsample 8x -> 1x
    const double v0 = 0.5 * (ap1_run(z1, st.mem + 70, kA3) + ap1_run(z0, st.mem + 72, kB3));
    const double v1 = 0.5 * (ap1_run(z3, st.mem + 70, kA3) + ap1_run(z2, st.mem + 72, kB3));
    const double v2 = 0.5 * (ap1_run(z5, st.mem + 70, kA3) + ap1_run(z4, st.mem + 72, kB3));
    const double v3 = 0.5 * (ap1_run(z7, st.mem + 70, kA3) + ap1_run(z6, st.mem + 72, kB3));
    const double d1_0 =
        0.5 * (ap2_run(v1, st.mem + 24, kA2) + ap2_run(v0, st.mem + 28, kB2));
    const double d1_1 =
        0.5 * (ap2_run(v3, st.mem + 24, kA2) + ap2_run(v2, st.mem + 28, kB2));
    double y = 0.5 * (ap4_run(d1_1, st.mem + 32, kA1) + ap4_run(d1_0, st.mem + 40, kB1));

    // 6. Post-clip DC blocker (15 Hz TPT HPF)
    const double s_dc = st.mem[64];
    y = (y - s_dc) * inv_1_dc_out_;
    st.mem[64] = s_dc + 2.0 * g_dc_out_ * y;

    // 7. 5 cascaded post-biquads
    for (int k = 0; k < 5; ++k) {
      y = st.bq[k].process(y, post_bq_[k]);
    }
    return y * out_gain_;
  }

  void update_params(double drive_pct,
                     double tone_pct,
                     int attack,
                     double level_db,
                     double bright_db,
                     double nam_tight_hz,
                     int mode) noexcept {
    const double sr_safe = std::max(8000.0, sample_rate_);
    const double sr_os = sr_safe * 8.0;

    const double d = std::clamp(drive_pct * 0.01, 0.0, 1.0);
    const double r_drv = 400000.0 * (std::exp(3.2 * d) - 1.0) / (std::exp(3.2) - 1.0);
    const double r_f = 16000.0 + r_drv;
    inv_r4_ = 1.0 / 4700.0;
    g_c4_ = 2.0 * (51.0e-12) * sr_os;
    g_lin_ = g_c4_ + 1.0 / r_f;

    circuit_mode_ = std::clamp(mode, 0, 4);
    d_is_ = 2.52e-9;
    d_vt_p_ = 0.0453;
    d_inv_p_ = 1.0 / 0.0453;
    d_vt_n_ = 0.0453;
    d_inv_n_ = 1.0 / 0.0453;

    const int atk = std::clamp(attack, 0, 5);
    double pre_hp_hz = 130.0;
    double clip_hp_hz = 900.0;
    double mid_db = 1.5;
    switch (atk) {
      case 0: pre_hp_hz = 190.0; clip_hp_hz = 1200.0; mid_db = 1.5; break;
      case 1: pre_hp_hz = 130.0; clip_hp_hz = 900.0;  mid_db = 1.5; break;
      case 2: pre_hp_hz = 75.0;  clip_hp_hz = 720.0;  mid_db = 1.5; break;
      case 3: pre_hp_hz = 55.0;  clip_hp_hz = 520.0;  mid_db = 0.8; break;
      case 4: pre_hp_hz = 40.0;  clip_hp_hz = 360.0;  mid_db = 0.0; break;
      default: pre_hp_hz = 28.0; clip_hp_hz = 220.0;  mid_db = 0.0; break;
    }

    const double t = std::clamp(tone_pct * 0.01, 0.0, 1.0);

    // Shape circuit-specific pre/clip/post voicing while keeping mode 0 bit-exact to Tight 808 JSFX
    double eff_dc_in = 25.0;
    double eff_pre_hp = pre_hp_hz;
    double eff_clip_hp = clip_hp_hz;
    double level_offset_db = 0.0;

    if (circuit_mode_ == 1) {
      // Klon Clean: dual proportional clean-blend + 1k push
      eff_pre_hp = pre_hp_hz * 0.65;
      eff_clip_hp = 920.0 + (1.0 - atk / 5.0) * 180.0;
      klon_clean_blend_ = 0.68 - 0.50 * d;
      klon_dirt_blend_ = 0.45 + 0.55 * d;
      klon_drive_gain_ = 1.6 + d * 11.5;
      post_bq_[0] = BiquadCoeffs::make_lp2(sr_safe, 7800.0, 0.7071);
      post_bq_[1] = BiquadCoeffs::make_highshelf(sr_safe, 1600.0, 0.65, (t - 0.5) * 9.5);
      post_bq_[2] = BiquadCoeffs::make_peak(sr_safe, 1020.0, 0.90, 2.2 + d * 1.4);
      post_bq_[3] = BiquadCoeffs::identity();
      post_bq_[4] = BiquadCoeffs::make_peak(sr_safe, 2600.0, 0.75, bright_db);
      level_offset_db = 2.0;
    } else if (circuit_mode_ == 2) {
      // Rodent RAT: LM308 slew ceiling + broader low-end + reverse-tilt passive Filter
      eff_dc_in = 20.0;
      eff_pre_hp = pre_hp_hz * 0.55;
      eff_clip_hp = std::max(140.0, clip_hp_hz * 0.45);
      rat_pre_gain_ = 1.0 + d * 1.4;
      rat_gain_mul_ = 2.2 + d * 24.0;
      // Slewing subtly softens ultra-fast transients at higher gain (~8V/us style ceiling)
      rat_max_dv_ = (0.45 + (1.0 - d) * 0.65) * (48000.0 / sr_safe);
      // Tone 0% -> dark warm 850 Hz LPF; 50% -> 3.4 kHz; 100% -> wide open 12.5 kHz
      const double rat_fc = 850.0 * std::pow(14.5, t);
      post_bq_[0] = BiquadCoeffs::make_lp1(sr_safe, rat_fc);
      post_bq_[1] = BiquadCoeffs::make_lowshelf(sr_safe, 140.0, 0.7071, 1.5);
      post_bq_[2] = BiquadCoeffs::make_peak(sr_safe, 1650.0, 0.80, (t - 0.5) * 4.0);
      post_bq_[3] = BiquadCoeffs::make_lp2(sr_safe, 7200.0, 0.7071);
      post_bq_[4] = BiquadCoeffs::make_peak(sr_safe, 2500.0, 0.75, bright_db);
      level_offset_db = 1.8;
    } else if (circuit_mode_ == 3) {
      // Blues Warm: transparent low-gain overdrive, open bass, zero mid-hump
      eff_dc_in = 18.0;
      eff_pre_hp = std::max(28.0, pre_hp_hz * 0.48);
      eff_clip_hp = 90.0 + (1.0 - atk / 5.0) * 150.0;
      blues_gain_mul_ = 1.45 + d * 8.5;
      const double blues_fc = 1400.0 * std::pow(5.5, t);
      post_bq_[0] = BiquadCoeffs::make_lp1(sr_safe, blues_fc);
      post_bq_[1] = BiquadCoeffs::make_highshelf(sr_safe, 2200.0, 0.65, (t - 0.5) * 7.0);
      post_bq_[2] = BiquadCoeffs::make_lowshelf(sr_safe, 180.0, 0.7071, 1.8);
      post_bq_[3] = BiquadCoeffs::make_lp2(sr_safe, 5800.0, 0.7071);
      post_bq_[4] = BiquadCoeffs::make_peak(sr_safe, 2400.0, 0.75, bright_db);
      level_offset_db = 2.4;
    } else if (circuit_mode_ == 4) {
      // Boost 33: surgical steep low-cut + upper-mid presence push + clean headroom
      eff_dc_in = 30.0;
      eff_pre_hp = 140.0 + (5 - atk) * 56.0;  // Atk 0 (Djent) = 420 Hz, Atk 5 (Full) = 140 Hz
      eff_clip_hp = eff_pre_hp * 1.15;
      boost33_gain_ = db_to_linear(2.0 + d * 16.0);
      const double b33_fc = 2400.0 * std::pow(4.2, t);
      post_bq_[0] = BiquadCoeffs::make_lp1(sr_safe, b33_fc);
      post_bq_[1] = BiquadCoeffs::make_peak(sr_safe, 2100.0, 0.90, 2.2 + d * 2.5 + (t - 0.5) * 5.0);
      post_bq_[2] = BiquadCoeffs::make_hp2(sr_safe, std::max(70.0, eff_pre_hp * 0.75), 0.7071);
      post_bq_[3] = BiquadCoeffs::make_lp2(sr_safe, 10500.0, 0.7071);
      post_bq_[4] = BiquadCoeffs::make_peak(sr_safe, 2800.0, 0.75, bright_db);
      level_offset_db = -1.5;
    } else {
      // Mode 0: Tight 808 (EXACT JSFX mode 0)
      const double fc_tone = 720.0 * std::pow(6.5, t);
      const double tone_db = (t - 0.50) * 8.0;
      post_bq_[0] = BiquadCoeffs::make_lp1(sr_safe, fc_tone);
      post_bq_[1] = BiquadCoeffs::make_peak(sr_safe, 2200.0, 0.75, tone_db);
      post_bq_[2] = BiquadCoeffs::make_peak(sr_safe, 850.0, 0.85, mid_db);
      post_bq_[3] = BiquadCoeffs::make_lp2(sr_safe, 4800.0, 0.7071);
      post_bq_[4] = BiquadCoeffs::make_peak(sr_safe, 2400.0, 0.75, bright_db);
    }

    g_dc_in_ = std::tan(kPi * std::min(eff_dc_in, sr_safe * 0.40) / sr_safe);
    inv_1_dc_in_ = 1.0 / (1.0 + g_dc_in_);

    g_pre_hp_ = std::tan(kPi * std::min(eff_pre_hp, sr_safe * 0.40) / sr_safe);
    inv_1_pre_hp_ = 1.0 / (1.0 + g_pre_hp_);

    g_clip_hp_ = std::tan(kPi * std::min(eff_clip_hp, sr_os * 0.40) / sr_os);
    inv_1_clip_hp_ = 1.0 / (1.0 + g_clip_hp_);

    g_dc_out_ = std::tan(kPi * std::min(15.0, sr_safe * 0.40) / sr_safe);
    inv_1_dc_out_ = 1.0 / (1.0 + g_dc_out_);

    level_offset_db_ = level_offset_db;
    out_gain_ = db_to_linear(level_db + kBaseTrimDb + level_offset_db_);
    nam_out_gain_ = db_to_linear(level_db);

    // NAM Drive Mode:
    //  - 20 Hz DC blocker
    //  - Pre-NAM 2nd-order Tight HPF (Off <= 20.5 Hz .. 300 Hz)
    //  - Post-NAM Musical Tilt EQ (+-6 dB around 1.2 kHz, strictly flat at Tone=50%)
    g_nam_dc_in_ = std::tan(kPi * std::min(20.0, sr_safe * 0.40) / sr_safe);
    inv_1_nam_dc_in_ = 1.0 / (1.0 + g_nam_dc_in_);
    nam_tight_hp_on_ = (nam_tight_hz > 20.5);
    if (nam_tight_hp_on_) {
      nam_pre_hp_bq_ = BiquadCoeffs::make_hp2(sr_safe, std::clamp(nam_tight_hz, 20.0, 300.0), 0.7071);
    } else {
      nam_pre_hp_bq_ = BiquadCoeffs::identity();
    }

    const double tilt = (t - 0.5) * 2.0;  // -1.0 .. +1.0
    nam_tilt_on_ = (std::abs(tilt) > 0.005);
    if (nam_tilt_on_) {
      nam_post_bq_[0] = BiquadCoeffs::make_lowshelf(sr_safe, 1200.0, 0.55, -6.0 * tilt);
      nam_post_bq_[1] = BiquadCoeffs::make_highshelf(sr_safe, 1200.0, 0.55, +6.0 * tilt);
    } else {
      nam_post_bq_[0] = BiquadCoeffs::identity();
      nam_post_bq_[1] = BiquadCoeffs::identity();
    }

    meter_rel_ = std::exp(-1.0 / std::max(1.0, 0.120 * sr_safe));
    sleep_hold_ = static_cast<uint32_t>(std::max(64.0, std::floor(0.5 * sr_safe)));
  }

  double sample_rate_ = 48000.0;
  bool enabled_ = true;
  double drive_pct_ = 0.0;
  double tone_pct_ = 80.0;
  int attack_ = 1;
  double level_db_ = 5.0;
  double bright_db_ = 1.5;
  double nam_tight_hz_ = 0.0;
  int mode_ = 0;

  int last_attack_ = 1;
  int last_mode_ = 0;

  OnePoleSmoother mix_smoother_;
  OnePoleSmoother drive_smoother_;
  OnePoleSmoother tone_smoother_;
  OnePoleSmoother level_smoother_;
  OnePoleSmoother bright_smoother_;
  OnePoleSmoother nam_tight_smoother_;

  double inv_r4_ = 1.0 / 4700.0;
  double g_c4_ = 0.0;
  double g_lin_ = 0.0;
  int circuit_mode_ = 0;
  double d_is_ = 2.52e-9;
  double d_vt_p_ = 0.0453;
  double d_inv_p_ = 1.0 / 0.0453;
  double d_vt_n_ = 0.0453;
  double d_inv_n_ = 1.0 / 0.0453;

  double klon_clean_blend_ = 0.5;
  double klon_dirt_blend_ = 0.5;
  double klon_drive_gain_ = 2.0;
  double rat_pre_gain_ = 1.0;
  double rat_gain_mul_ = 2.0;
  double rat_max_dv_ = 0.6;
  double blues_gain_mul_ = 1.5;
  double boost33_gain_ = 1.5;

  double g_dc_in_ = 0.0;
  double inv_1_dc_in_ = 1.0;
  double g_pre_hp_ = 0.0;
  double inv_1_pre_hp_ = 1.0;
  double g_clip_hp_ = 0.0;
  double inv_1_clip_hp_ = 1.0;
  double g_dc_out_ = 0.0;
  double inv_1_dc_out_ = 1.0;

  std::array<BiquadCoeffs, 5> post_bq_{};
  double level_offset_db_ = 0.0;
  double out_gain_ = 1.0;
  double g_nam_dc_in_ = 0.0;
  double inv_1_nam_dc_in_ = 1.0;
  bool nam_tight_hp_on_ = false;
  bool nam_tilt_on_ = false;
  BiquadCoeffs nam_pre_hp_bq_{};
  std::array<BiquadCoeffs, 2> nam_post_bq_{};
  double nam_out_gain_ = 1.0;
  double meter_rel_ = 0.99;

  ChannelState ch_[2];
  uint32_t sleep_cnt_ = 0;
  uint32_t sleep_hold_ = 24000;
  bool is_sleeping_ = false;
  bool mono_mode_ = true;
  std::atomic<float> clip_meter_{0.0f};

  NamSlot custom_nam_;
  NamSlot factory_nam_;
  std::array<float, kChunkSize> nam_dry_l_{};
  std::array<float, kChunkSize> nam_dry_r_{};
  std::array<float, kChunkSize> nam_in_l_{};
  std::array<float, kChunkSize> nam_in_r_{};
  std::array<float, kChunkSize> nam_wet_l_{};
  std::array<float, kChunkSize> nam_wet_r_{};
};

}  // namespace rt_amp::dsp
