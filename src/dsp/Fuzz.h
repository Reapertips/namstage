#pragma once

#include "assets/FactoryAssets.h"
#include "dsp/Biquad.h"
#include "dsp/NamSlot.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>

namespace rt_amp::dsp {

// Dual-mono 4x oversampled polyphase guitar fuzz + embedded MIT NAM neural fuzz models:
// 0 = Big Muff Pi (4-stage cascaded clipping + classic passive 1st-order RC LP/HP tilt)
// 1 = Germanium Face (envelope-following bias sag + warm asymmetric transistor clipping)
// 2 = Octave Fuzz (full-wave rectified upper-octave harmonic fuzz)
// 3 = Velcro Gate (starved-voltage sputter with smooth envelope-tracked gate hysteresis)
// 4..6 = Embedded MIT NAM Fuzz models (JHS Bender, Beetronics Fatbee, PettyJohn Nuke)
// (Custom user .nam overrides via custom_nam_ when loaded)
class Fuzz {
 public:
  static constexpr uint32_t kChunkSize = 256;

  void prepare(double sample_rate) noexcept {
    sample_rate_ = std::max(8000.0, sample_rate);
    enable_smoother_.set_tau(0.006, sample_rate_);
    sustain_smoother_.set_tau(0.008, sample_rate_);
    tone_smoother_.set_tau(0.008, sample_rate_);
    bias_smoother_.set_tau(0.008, sample_rate_);
    level_smoother_.set_tau(0.006, sample_rate_);
    nam_mix_smoother_.set_tau(0.006, sample_rate_);
    mid_push_smoother_.set_tau(0.006, sample_rate_);
    mid_push_c_ = BiquadCoeffs::make_peak(sample_rate_, 800.0, 1.1, 3.5);

    dc_in_g_ = std::tan(kPi * std::min(22.0, sample_rate_ * 0.4) / sample_rate_);
    inv_1_dc_in_ = 1.0 / (1.0 + dc_in_g_);
    dc_out_l_.set_cutoff(sample_rate_, 20.0);
    dc_out_r_.set_cutoff(sample_rate_, 20.0);

    // Passive 1st-order RC LP (480 Hz) & 1st-order HP (1250 Hz) -> max 90 deg diff (zero 180 deg phase hole!)
    bmp_lp1_c_ = BiquadCoeffs::make_lp1(sample_rate_, 480.0);
    const double t_hp = std::tan(kPi * std::min(1250.0, sample_rate_ * 0.44) / sample_rate_);
    const double a0_hp = 1.0 + t_hp;
    bmp_hp1_c_.b0 = 1.0 / a0_hp;
    bmp_hp1_c_.b1 = -1.0 / a0_hp;
    bmp_hp1_c_.b2 = 0.0;
    bmp_hp1_c_.a1 = (t_hp - 1.0) / a0_hp;
    bmp_hp1_c_.a2 = 0.0;

    sag_atk_c_ = 1.0 - std::exp(-1.0 / std::max(1.0, 0.006 * sample_rate_));
    sag_rel_c_ = 1.0 - std::exp(-1.0 / std::max(1.0, 0.085 * sample_rate_));
    velcro_atk_c_ = 1.0 - std::exp(-1.0 / std::max(1.0, 0.0015 * sample_rate_));
    velcro_rel_c_ = 1.0 - std::exp(-1.0 / std::max(1.0, 0.055 * sample_rate_));
    velcro_gate_open_c_ = 1.0 - std::exp(-1.0 / std::max(1.0, 0.0015 * sample_rate_));
    velcro_gate_close_c_ = 1.0 - std::exp(-1.0 / std::max(1.0, 0.018 * sample_rate_));

    const double os_sr = sample_rate_ * 4.0;
    stage_hp_c_ = 1.0 - std::exp(-kTwoPi * 245.0 / os_sr);
    oct_hp_c_ = 1.0 - std::exp(-kTwoPi * 260.0 / os_sr);
    oct_lp_c_ = 1.0 - std::exp(-kTwoPi * 1800.0 / os_sr);
    oct_dc_c_ = 1.0 - std::exp(-kTwoPi * 25.0 / os_sr);

    custom_nam_.prepare(sample_rate_);
    factory_nam_.prepare(sample_rate_);

    update_tone_filters(tone_pct_ * 0.01);
    snap_targets();
    reset();
  }

  void set_enabled(bool enabled) noexcept { enabled_ = enabled; }
  void set_mode(int mode) noexcept { mode_ = std::clamp(mode, 0, 7); }
  void set_sustain_pct(double pct) noexcept { sustain_pct_ = std::clamp(pct, 0.0, 100.0); }
  void set_tone_pct(double pct) noexcept { tone_pct_ = std::clamp(pct, 0.0, 100.0); }
  void set_bias_pct(double pct) noexcept { bias_pct_ = std::clamp(pct, 0.0, 100.0); }
  void set_level_db(double db) noexcept { level_db_ = std::clamp(db, -12.0, 12.0); }
  void set_nam_mix_pct(double pct) noexcept { nam_mix_pct_ = std::clamp(pct, 0.0, 100.0); }
  void set_mid_push(bool on) noexcept { mid_push_ = on; }

  bool load_factory_nam(size_t factory_fuzz_index) {
    if (factory_fuzz_index >= assets::factory_fuzz_count()) {
      return false;
    }
    const auto& desc = assets::factory_fuzz(factory_fuzz_index);
    return factory_nam_.load_from_embedded_blob(desc.blob_nam_index, desc.input_trim_db,
                                                desc.output_trim_db);
  }
  void clear_factory_nam() { factory_nam_.clear(); }
  bool has_factory_nam() const noexcept { return factory_nam_.has_model(); }

  bool load_custom_nam(const std::filesystem::path& path) {
    return custom_nam_.load_from_file(path);
  }
  void clear_custom_nam() { custom_nam_.clear(); }
  bool has_custom_nam() const noexcept { return custom_nam_.has_model(); }
  bool is_active_nam_a2() const noexcept {
    if (mode_ >= 4 && custom_nam_.has_model() && (mode_ == 7 || !factory_nam_.has_model())) {
      return custom_nam_.is_active_model_a2();
    }
    if (mode_ >= 4 && mode_ <= 6 && factory_nam_.has_model()) {
      return factory_nam_.is_active_model_a2();
    }
    return false;
  }
  NamFormat active_nam_format() const noexcept {
    if (mode_ >= 4 && custom_nam_.has_model() && (mode_ == 7 || !factory_nam_.has_model())) {
      return custom_nam_.active_model_format();
    }
    if (mode_ >= 4 && mode_ <= 6 && factory_nam_.has_model()) {
      return factory_nam_.active_model_format();
    }
    return NamFormat::kNone;
  }

  void commit_pending_immediately() noexcept {
    custom_nam_.commit_pending_immediately();
    factory_nam_.commit_pending_immediately();
  }
  void promote_pending_rt_instant() noexcept {
    custom_nam_.promote_pending_rt_instant();
    factory_nam_.promote_pending_rt_instant();
  }

  uint32_t latency_samples() const noexcept {
    if (mode_ >= 4 && custom_nam_.has_model()) {
      return custom_nam_.latency_samples();
    }
    if (mode_ >= 4 && mode_ <= 6 && factory_nam_.has_model()) {
      return factory_nam_.latency_samples();
    }
    return 0u;
  }

  void snap_targets() noexcept {
    enable_smoother_.snap(enabled_ ? 1.0 : 0.0);
    sustain_smoother_.snap(sustain_pct_ * 0.01);
    tone_smoother_.snap(tone_pct_ * 0.01);
    bias_smoother_.snap(bias_pct_ * 0.01);
    level_smoother_.snap(db_to_linear(level_db_));
    nam_mix_smoother_.snap(nam_mix_pct_ * 0.01);
    mid_push_smoother_.snap(mid_push_ ? 1.0 : 0.0);
    update_tone_filters(tone_pct_ * 0.01);
  }

  void reset() noexcept {
    ch_[0].reset();
    ch_[1].reset();
    dc_out_l_.reset();
    dc_out_r_.reset();
    custom_nam_.reset();
    factory_nam_.reset();
    dry_ring_l_.fill(0.0);
    dry_ring_r_.fill(0.0);
    dry_ring_pos_ = 0u;
    cleared_on_bypass_ = false;
    mono_mode_ = true;
  }

  void process(const float* in_l,
               const float* in_r,
               float* out_l,
               float* out_r,
               uint32_t nframes) noexcept {
    custom_nam_.poll_pending_rt();
    factory_nam_.poll_pending_rt();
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

    if (mode_ >= 4) {
      NamSlot* active_slot = nullptr;
      if (custom_nam_.has_model() && (mode_ == 7 || !factory_nam_.has_model())) {
        active_slot = &custom_nam_;
      } else if (factory_nam_.has_model()) {
        active_slot = &factory_nam_;
      }
      if (active_slot) {
        uint32_t offset = 0;
        while (offset < nframes) {
          const uint32_t chunk = std::min(kChunkSize, nframes - offset);
          process_nam_chunk(*active_slot, in_l + offset, in_r + offset, out_l + offset,
                            out_r + offset, chunk);
          offset += chunk;
        }
        return;
      }
    }

    if (mono_mode_) {
      for (uint32_t i = 0; i < nframes; ++i) {
        if (std::abs(in_l[i] - in_r[i]) > 1.0e-7f) {
          mono_mode_ = false;
          ch_[1] = ch_[0];
          dc_out_r_ = dc_out_l_;
          break;
        }
      }
    }

    const double target_sus = sustain_pct_ * 0.01;
    const double target_tone = tone_pct_ * 0.01;
    const double target_bias = bias_pct_ * 0.01;
    const double target_lvl = db_to_linear(level_db_);
    const double target_mp = mid_push_ ? 1.0 : 0.0;
    const bool tone_moving = !tone_smoother_.settled(target_tone);

    for (uint32_t i = 0; i < nframes; ++i) {
      const double en = enable_smoother_.next(target_en);
      const double sus = sustain_smoother_.next(target_sus);
      const double tone = tone_smoother_.next(target_tone);
      const double bias = bias_smoother_.next(target_bias);
      const double lvl = level_smoother_.next(target_lvl);
      const double mp = mid_push_smoother_.next(target_mp);

      if (tone_moving && (i & 15u) == 0u) {
        update_tone_filters(tone);
      }

      const double raw_l = static_cast<double>(sanitize_sample(in_l[i]));
      const double raw_r = static_cast<double>(sanitize_sample(in_r[i]));

      double wet_l = process_channel(ch_[0], dc_out_l_, raw_l, sus, tone, bias, lvl, mp);
      double wet_r = mono_mode_ ? wet_l : process_channel(ch_[1], dc_out_r_, raw_r, sus, tone, bias, lvl, mp);

      out_l[i] = static_cast<float>(raw_l + en * (wet_l - raw_l));
      out_r[i] = static_cast<float>(raw_r + en * (wet_r - raw_r));
    }
    if (tone_moving && tone_smoother_.settled(target_tone)) {
      update_tone_filters(target_tone);
    }
  }

 private:
  static constexpr double kA1[4] = {0.008586551, 0.080954209, 0.247945074, 0.570274096};
  static constexpr double kB1[4] = {0.034943721, 0.150080359, 0.383376177, 0.831051850};
  static constexpr double kA2[2] = {0.031091204, 0.333333333};
  static constexpr double kB2[2] = {0.132474331, 0.704088191};

  struct ChannelState {
    double up1_a[8]{};
    double up1_b[8]{};
    double up2_a[4]{};
    double up2_b[4]{};
    double dn2_a[4]{};
    double dn2_b[4]{};
    double dn1_a[8]{};
    double dn1_b[8]{};
    double dc_in_s = 0.0;
    double stage_hp_s = 0.0;
    double oct_hp_s = 0.0;
    double oct_lp_s = 0.0;
    double oct_dc_s = 0.0;
    double env_sag = 0.0;
    double velcro_env = 0.0;
    double velcro_gate = 0.0;
    BiquadState bmp_lp;
    BiquadState bmp_hp;
    BiquadState post_lp;
    BiquadState nam_tone;
    BiquadState mid_push;

    void reset() noexcept {
      std::fill(std::begin(up1_a), std::end(up1_a), 0.0);
      std::fill(std::begin(up1_b), std::end(up1_b), 0.0);
      std::fill(std::begin(up2_a), std::end(up2_a), 0.0);
      std::fill(std::begin(up2_b), std::end(up2_b), 0.0);
      std::fill(std::begin(dn2_a), std::end(dn2_a), 0.0);
      std::fill(std::begin(dn2_b), std::end(dn2_b), 0.0);
      std::fill(std::begin(dn1_a), std::end(dn1_a), 0.0);
      std::fill(std::begin(dn1_b), std::end(dn1_b), 0.0);
      dc_in_s = 0.0;
      stage_hp_s = 0.0;
      oct_hp_s = 0.0;
      oct_lp_s = 0.0;
      oct_dc_s = 0.0;
      env_sag = 0.0;
      velcro_env = 0.0;
      velcro_gate = 0.0;
      bmp_lp.reset();
      bmp_hp.reset();
      post_lp.reset();
      nam_tone.reset();
      mid_push.reset();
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

  void process_nam_chunk(NamSlot& slot,
                         const float* in_l,
                         const float* in_r,
                         float* out_l,
                         float* out_r,
                         uint32_t chunk) noexcept {
    const double target_en = enabled_ ? 1.0 : 0.0;
    const double target_sus = sustain_pct_ * 0.01;
    const double target_tone = tone_pct_ * 0.01;
    const double target_bias = bias_pct_ * 0.01;
    const double target_lvl = db_to_linear(level_db_);
    const double target_mix = nam_mix_pct_ * 0.01;
    const double target_mp = mid_push_ ? 1.0 : 0.0;
    const uint32_t lat = std::min<uint32_t>(slot.latency_samples(), kDryRingMask);

    for (uint32_t i = 0; i < chunk; ++i) {
      const double sus = sustain_smoother_.next(target_sus);
      const double tone = tone_smoother_.next(target_tone);
      bias_smoother_.next(target_bias);
      nam_lvl_cur_[i] = level_smoother_.next(target_lvl);
      if ((i & 15u) == 0u) {
        update_tone_filters(tone);
      }
      // Drive/Sustain maps -12..+12 dB centered at 50%
      const double pre_gain = db_to_linear((sus - 0.5) * 24.0);
      const float sl = sanitize_sample(in_l[i]);
      const float sr = sanitize_sample(in_r[i]);
      dry_ring_l_[dry_ring_pos_] = static_cast<double>(sl);
      dry_ring_r_[dry_ring_pos_] = static_cast<double>(sr);
      const uint32_t read_idx = (dry_ring_pos_ - lat) & kDryRingMask;
      nam_dry_l_[i] = static_cast<float>(dry_ring_l_[read_idx]);
      nam_dry_r_[i] = static_cast<float>(dry_ring_r_[read_idx]);
      dry_ring_pos_ = (dry_ring_pos_ + 1u) & kDryRingMask;
      nam_in_l_[i] = static_cast<float>(static_cast<double>(sl) * pre_gain);
      nam_in_r_[i] = static_cast<float>(static_cast<double>(sr) * pre_gain);
    }

    slot.process(nam_in_l_.data(), nam_in_r_.data(), nam_wet_l_.data(), nam_wet_r_.data(), chunk);

    for (uint32_t i = 0; i < chunk; ++i) {
      const double en = enable_smoother_.next(target_en);
      const double mix = nam_mix_smoother_.next(target_mix);
      const double mp = mid_push_smoother_.next(target_mp);
      double yl = ch_[0].nam_tone.process(static_cast<double>(nam_wet_l_[i]), nam_shelf_c_);
      double yr = ch_[1].nam_tone.process(static_cast<double>(nam_wet_r_[i]), nam_shelf_c_);
      const double yl_mp = ch_[0].mid_push.process(yl, mid_push_c_);
      const double yr_mp = ch_[1].mid_push.process(yr, mid_push_c_);
      yl += mp * (yl_mp - yl);
      yr += mp * (yr_mp - yr);
      yl = dc_out_l_.process(yl) * nam_lvl_cur_[i];
      yr = dc_out_r_.process(yr) * nam_lvl_cur_[i];
      const double dl = static_cast<double>(nam_dry_l_[i]);
      const double dr = static_cast<double>(nam_dry_r_[i]);
      const double eff = en * mix;
      out_l[i] = static_cast<float>(dl + eff * (yl - dl));
      out_r[i] = static_cast<float>(dr + eff * (yr - dr));
    }
  }

  static inline double fast_exp_d(double x) noexcept {
    x = std::clamp(x, -700.0, 700.0);
    constexpr double kInvLn2 = 1.44269504088896340736;
    constexpr double kLn2Hi = 0.69314718055994530942;
    const double kf = std::floor(x * kInvLn2 + 0.5);
    const int64_t k = static_cast<int64_t>(kf);
    const double r = x - kf * kLn2Hi;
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

  double clip_4x(ChannelState& st, double x, double sus, double bias, double gate_g) noexcept {
    if (mode_ == 0) {
      // Big Muff Pi: 4-stage cascaded soft/hard saturation with inter-stage AC coupling
      const double gain = 3.0 + 38.0 * sus * sus;
      const double asym = (bias - 0.5) * 0.30;
      double s = fast_tanh_d((x * gain + asym) * 0.9);
      s = (2.0 / kPi) * std::atan(s * (2.2 + 1.8 * sus));
      // Sample-rate-scaled inter-stage RC coupling (~245 Hz) prevents DC lock-up consistently at all SRs
      st.stage_hp_s += stage_hp_c_ * (s - st.stage_hp_s);
      s = s - st.stage_hp_s;
      s = fast_tanh_d(s * (1.8 + 1.4 * sus) - asym * 0.35);
      s = (2.0 / kPi) * std::atan(s * 1.6);
      const double dc_zero = (2.0 / kPi) * std::atan(fast_tanh_d(-asym * 0.35) * 1.6);
      return (s - dc_zero) * 0.55;
    }
    if (mode_ == 1) {
      // Germanium Face: envelope-following bias sag + guitar volume-knob cleanup
      const double cleanup = std::clamp(st.env_sag / 0.04, 0.35, 1.0);
      const double gain = 1.6 + (18.4 * sus) * cleanup;
      const double sag_shift = st.env_sag * 0.28;
      const double asym = 0.06 + 0.36 * bias + sag_shift;
      const double u = x * gain + asym;
      const double shaped = (u >= 0.0) ? fast_tanh_d(u * 1.15) : (0.88 * fast_tanh_d(u * 0.80));
      return (shaped - fast_tanh_d(asym * 1.15)) * 0.62;
    }
    if (mode_ == 2) {
      // Octave Fuzz: pre-rectifier bandpass focuses the upper octave + dynamic DC tracker (zero DC on silence)
      const double gain = 4.0 + 32.0 * sus;
      const double fz = (2.0 / kPi) * std::atan(fast_tanh_d(x * gain) * 2.2);
      st.oct_hp_s += oct_hp_c_ * (x - st.oct_hp_s);
      const double oct_hp = x - st.oct_hp_s;
      st.oct_lp_s += oct_lp_c_ * (oct_hp - st.oct_lp_s);
      const double raw_oct = std::abs(fast_tanh_d(st.oct_lp_s * (4.5 + 8.0 * sus)));
      st.oct_dc_s += oct_dc_c_ * (raw_oct - st.oct_dc_s);
      const double oct_wave = raw_oct - st.oct_dc_s;
      const double oct_mix = 0.65 + 0.75 * bias;
      return (fz * 0.75 + oct_wave * oct_mix) * 0.68;
    }
    // Velcro Gate: starved-voltage asymmetric duty-cycle pinch + smooth musical choke
    const double gain = 5.0 + 42.0 * sus;
    const double env_norm = std::clamp(st.velcro_env * 12.0, 0.0, 1.0);
    const double starve = (0.12 + 0.62 * bias) * (1.0 - 0.50 * env_norm);
    const double drive = 1.35 + 0.65 * sus;
    const double u = x * gain;
    const double shaped = fast_tanh_d((u - starve) * drive);
    const double asym_pinch = shaped - fast_tanh_d(-starve * drive);
    const double pinch = 0.08 + 0.42 * bias;
    const double rip = asym_pinch * (1.0 - pinch * 0.35 * (1.0 - std::abs(asym_pinch)));
    return rip * 0.62 * gate_g;
  }

  double process_channel(ChannelState& st,
                         TptHpf1& dc_out,
                         double raw,
                         double sus,
                         double tone,
                         double bias,
                         double lvl,
                         double mp) noexcept {
    // Input DC block
    const double vh0 = (raw + kAntiDenorm - st.dc_in_s) * inv_1_dc_in_;
    st.dc_in_s += 2.0 * dc_in_g_ * vh0;

    // Track envelope for Germanium sag & Velcro Gate hysteresis at base rate
    const double ax = std::abs(vh0);
    st.env_sag += ((ax > st.env_sag) ? sag_atk_c_ : sag_rel_c_) * (ax - st.env_sag);
    st.velcro_env += ((ax > st.velcro_env) ? velcro_atk_c_ : velcro_rel_c_) * (ax - st.velcro_env);

    double velcro_g = 1.0;
    if (mode_ == 3) {
      if (bias <= 0.01) {
        st.velcro_gate += velcro_gate_open_c_ * (1.0 - st.velcro_gate);
      } else {
        // Calibrated for guitar DI: -68 dB at 1% -> -49 dB at 56% -> -34 dB at 100%
        const double open_t = 0.0004 * std::pow(50.0, bias);
        const double close_t = open_t * 0.45;
        const double tgt = (st.velcro_env >= open_t) ? 1.0
                         : ((st.velcro_env <= close_t) ? 0.0 : st.velcro_gate);
        const double ramp_c = (tgt > st.velcro_gate) ? velcro_gate_open_c_ : velcro_gate_close_c_;
        st.velcro_gate += ramp_c * (tgt - st.velcro_gate);
      }
      velcro_g = st.velcro_gate;
    }

    // 1x -> 4x polyphase upsampling
    const double s1_0 = ap4_run(vh0, st.up1_a, kA1);
    const double s1_1 = ap4_run(vh0, st.up1_b, kB1);
    const double u0 = ap2_run(s1_0, st.up2_a, kA2);
    const double u1 = ap2_run(s1_0, st.up2_b, kB2);
    const double u2 = ap2_run(s1_1, st.up2_a, kA2);
    const double u3 = ap2_run(s1_1, st.up2_b, kB2);

    const double z0 = clip_4x(st, u0, sus, bias, velcro_g);
    const double z1 = clip_4x(st, u1, sus, bias, velcro_g);
    const double z2 = clip_4x(st, u2, sus, bias, velcro_g);
    const double z3 = clip_4x(st, u3, sus, bias, velcro_g);

    // 4x -> 1x polyphase downsampling
    const double d0 = 0.5 * (ap2_run(z1, st.dn2_a, kA2) + ap2_run(z0, st.dn2_b, kB2));
    const double d1 = 0.5 * (ap2_run(z3, st.dn2_a, kA2) + ap2_run(z2, st.dn2_b, kB2));
    double y = 0.5 * (ap4_run(d1, st.dn1_a, kA1) + ap4_run(d0, st.dn1_b, kB1));

    y = dc_out.process(y);

    if (mode_ == 0) {
      // Passive 1st-order RC LP / HP scoop/tilt stack (smooth mid transition, zero 180 deg cancel)
      const double lo = st.bmp_lp.process(y, bmp_lp1_c_);
      const double hi = st.bmp_hp.process(y, bmp_hp1_c_);
      y = (1.0 - tone) * lo * 1.18 + tone * hi * 1.18;
    } else {
      y = st.post_lp.process(y, post_lp_c_);
    }

    const double y_mp = st.mid_push.process(y, mid_push_c_);
    y += mp * (y_mp - y);

    return y * lvl * 0.58;
  }

  void update_tone_filters(double tone_norm) noexcept {
    const double t = std::clamp(tone_norm, 0.0, 1.0);
    const double lp_hz = 1100.0 * std::pow(9500.0 / 1100.0, t);
    post_lp_c_ = BiquadCoeffs::make_lp2(sample_rate_, lp_hz, 0.7071);
    const double shelf_db = (t - 0.5) * 9.0;
    nam_shelf_c_ = BiquadCoeffs::make_highshelf(sample_rate_, 2200.0, 0.7071, shelf_db);
  }

  double sample_rate_ = 48000.0;
  bool enabled_ = false;
  int mode_ = 0;  // 0..3 DSP, 4..6 MIT NAM, 7 Custom NAM
  static constexpr uint32_t kDryRingSize = 256u;
  static constexpr uint32_t kDryRingMask = kDryRingSize - 1u;

  double sustain_pct_ = 74.0;
  double tone_pct_ = 56.0;
  double bias_pct_ = 48.0;
  double level_db_ = 0.0;
  double nam_mix_pct_ = 100.0;
  bool mid_push_ = false;

  OnePoleSmoother enable_smoother_;
  OnePoleSmoother sustain_smoother_;
  OnePoleSmoother tone_smoother_;
  OnePoleSmoother bias_smoother_;
  OnePoleSmoother level_smoother_;
  OnePoleSmoother nam_mix_smoother_;
  OnePoleSmoother mid_push_smoother_;

  double dc_in_g_ = 0.0;
  double inv_1_dc_in_ = 1.0;
  double sag_atk_c_ = 0.01;
  double sag_rel_c_ = 0.001;
  double velcro_atk_c_ = 0.02;
  double velcro_rel_c_ = 0.001;
  double velcro_gate_open_c_ = 0.015;
  double velcro_gate_close_c_ = 0.0012;
  double stage_hp_c_ = 0.008;
  double oct_hp_c_ = 0.0085;
  double oct_lp_c_ = 0.057;
  double oct_dc_c_ = 0.0008;
  TptHpf1 dc_out_l_{};
  TptHpf1 dc_out_r_{};
  BiquadCoeffs bmp_lp1_c_{};
  BiquadCoeffs bmp_hp1_c_{};
  BiquadCoeffs post_lp_c_{};
  BiquadCoeffs nam_shelf_c_{};
  BiquadCoeffs mid_push_c_{};

  NamSlot factory_nam_;
  NamSlot custom_nam_;
  std::array<double, kDryRingSize> dry_ring_l_{};
  std::array<double, kDryRingSize> dry_ring_r_{};
  uint32_t dry_ring_pos_ = 0u;
  std::array<float, kChunkSize> nam_dry_l_{};
  std::array<float, kChunkSize> nam_dry_r_{};
  std::array<float, kChunkSize> nam_in_l_{};
  std::array<float, kChunkSize> nam_in_r_{};
  std::array<float, kChunkSize> nam_wet_l_{};
  std::array<float, kChunkSize> nam_wet_r_{};
  std::array<double, kChunkSize> nam_lvl_cur_{};

  ChannelState ch_[2]{};
  bool cleared_on_bypass_ = false;
  bool mono_mode_ = true;
};

}  // namespace rt_amp::dsp
