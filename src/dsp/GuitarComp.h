#pragma once

#include "dsp/Biquad.h"
#include "dsp/NamSlot.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <filesystem>

namespace rt_amp::dsp {

// Zero-latency stereo/dual-mono guitar compressor with 4 distinct algorithmic DSP modes
// (Clean Squash, Opto Smooth, FET Punch, Studio VCA) plus lock-free custom .nam capture slot.
class GuitarComp {
 public:
  static constexpr uint32_t kChunkSize = 256;

  void prepare(double sample_rate) noexcept {
    sample_rate_ = std::max(8000.0, sample_rate);
    mix_smoother_.set_tau(0.005, sample_rate_);
    amount_smoother_.set_tau(0.005, sample_rate_);
    blend_smoother_.set_tau(0.005, sample_rate_);
    level_smoother_.set_tau(0.005, sample_rate_);
    meter_rel_ = std::exp(-1.0 / std::max(1.0, 0.100 * sample_rate_));
    peak_atk_c_ = 1.0 - std::exp(-1.0 / std::max(1.0, 0.0004 * sample_rate_));
    peak_rel_c_ = 1.0 - std::exp(-1.0 / std::max(1.0, 0.030 * sample_rate_));
    sc_hp_c_ = BiquadCoeffs::make_hp2(sample_rate_, 100.0, 0.7071);
    sleep_hold_ = static_cast<uint32_t>(std::max(64.0, std::floor(0.5 * sample_rate_)));

    custom_nam_.prepare(sample_rate_);
    snap_targets();
    reset();
  }

  void set_enabled(bool enabled) noexcept { enabled_ = enabled; }
  void set_amount(double pct) noexcept { amount_pct_ = std::clamp(pct, 0.0, 100.0); }
  void set_mix_pct(double pct) noexcept { mix_pct_ = std::clamp(pct, 0.0, 100.0); }
  void set_level_db(double db) noexcept { level_db_ = std::clamp(db, -12.0, 12.0); }
  void set_attack_mode(int mode) noexcept { attack_mode_ = std::clamp(mode, 0, 2); }
  void set_model(int model) noexcept { model_ = std::clamp(model, 0, 3); }

  // Off-audio-thread custom .nam compressor loader
  bool load_custom_nam(const std::filesystem::path& path) {
    return custom_nam_.load_from_file(path);
  }
  void clear_custom_nam() { custom_nam_.clear(); }
  void commit_pending_immediately() noexcept { custom_nam_.commit_pending_immediately(); }
  void promote_pending_rt_instant() noexcept { custom_nam_.promote_pending_rt_instant(); }
  bool has_custom_nam() const noexcept { return custom_nam_.has_model(); }
  bool is_active_nam_a2() const noexcept { return custom_nam_.is_active_model_a2(); }
  NamFormat active_nam_format() const noexcept { return custom_nam_.active_model_format(); }

  void snap_targets() noexcept {
    mix_smoother_.snap(enabled_ ? 1.0 : 0.0);
    amount_smoother_.snap(amount_pct_);
    blend_smoother_.snap(mix_pct_ * 0.01);
    level_smoother_.snap(level_db_);
    last_model_ = model_;
    last_attack_ = attack_mode_;
    update_coeffs(model_, attack_mode_);
  }

  void reset() noexcept {
    ch_[0].reset();
    ch_[1].reset();
    mono_synced_ = true;
    custom_nam_.reset();
    sleep_cnt_ = 0;
    is_sleeping_ = true;
    cleared_on_bypass_ = false;
    gr_meter_.store(1.0f, std::memory_order_relaxed);
  }

  float gr_meter_linear() const noexcept { return gr_meter_.load(std::memory_order_relaxed); }
  uint32_t latency_samples() const noexcept {
    return custom_nam_.has_model() ? custom_nam_.latency_samples() : 0u;
  }

  void process(const float* in_l,
               const float* in_r,
               float* out_l,
               float* out_r,
               uint32_t nframes) noexcept {
    custom_nam_.poll_pending_rt();
    if (!enabled_ && mix_smoother_.settled(0.0)) {
      if (!cleared_on_bypass_) {
        ch_[0].reset();
        ch_[1].reset();
        mono_synced_ = true;
        sleep_cnt_ = 0;
        is_sleeping_ = false;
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
      gr_meter_.store(1.0f, std::memory_order_relaxed);
      return;
    }
    cleared_on_bypass_ = false;

    const bool use_nam = custom_nam_.has_model();
    uint32_t offset = 0;
    while (offset < nframes) {
      const uint32_t chunk = std::min(kChunkSize, nframes - offset);
      if (use_nam) {
        process_custom_nam_chunk(in_l + offset, in_r + offset, out_l + offset, out_r + offset,
                                 chunk);
      } else {
        process_dsp_chunk(in_l + offset, in_r + offset, out_l + offset, out_r + offset, chunk);
      }
      offset += chunk;
    }
  }

 private:
  struct ChannelState {
    double peak_env = 0.0;
    double rms_sq = 0.0;
    double gr_fast = 0.0;
    double gr_slow = 0.0;
    BiquadState sc_hp{};

    void reset() noexcept {
      peak_env = 0.0;
      rms_sq = 0.0;
      gr_fast = 0.0;
      gr_slow = 0.0;
      sc_hp.reset();
    }

    bool equals(const ChannelState& o) const noexcept {
      return peak_env == o.peak_env && rms_sq == o.rms_sq &&
             gr_fast == o.gr_fast && gr_slow == o.gr_slow;
    }
  };

  void process_custom_nam_chunk(const float* in_l,
                                const float* in_r,
                                float* out_l,
                                float* out_r,
                                uint32_t chunk) noexcept {
    // When custom .nam is loaded, amount acts as Input (-12..+12 dB), mix blends dry/wet,
    // and level acts as Output (-12..+12 dB).
    for (uint32_t i = 0; i < chunk; ++i) {
      const double a_cur = amount_smoother_.next(amount_pct_);
      const double in_g = db_to_linear((a_cur - 50.0) * 0.24);
      const float sl = sanitize_sample(in_l[i]);
      const float sr = sanitize_sample(in_r[i]);
      nam_dry_l_[i] = sl;
      nam_dry_r_[i] = sr;
      nam_in_l_[i] = static_cast<float>(static_cast<double>(sl) * in_g);
      nam_in_r_[i] = static_cast<float>(static_cast<double>(sr) * in_g);
    }
    custom_nam_.process(nam_in_l_.data(), nam_in_r_.data(), nam_wet_l_.data(), nam_wet_r_.data(),
                        chunk);
    const double target_en = enabled_ ? 1.0 : 0.0;
    const double target_blend = mix_pct_ * 0.01;
    for (uint32_t i = 0; i < chunk; ++i) {
      const double en = mix_smoother_.next(target_en);
      const double wet_blend = blend_smoother_.next(target_blend);
      const double out_g = db_to_linear(level_smoother_.next(level_db_));
      const double dl = static_cast<double>(nam_dry_l_[i]);
      const double dr = static_cast<double>(nam_dry_r_[i]);
      const double wl = static_cast<double>(nam_wet_l_[i]) * out_g;
      const double wr = static_cast<double>(nam_wet_r_[i]) * out_g;
      const double bl = dl + wet_blend * (wl - dl);
      const double br = dr + wet_blend * (wr - dr);
      out_l[i] = static_cast<float>(dl + en * (bl - dl));
      out_r[i] = static_cast<float>(dr + en * (br - dr));
    }
    gr_meter_.store(1.0f, std::memory_order_relaxed);
  }

  void process_dsp_chunk(const float* in_l,
                         const float* in_r,
                         float* out_l,
                         float* out_r,
                         uint32_t chunk) noexcept {
    const double target_en = enabled_ ? 1.0 : 0.0;
    const double target_blend = mix_pct_ * 0.01;
    double cur_gr = static_cast<double>(gr_meter_.load(std::memory_order_relaxed));

    const bool lvl_fixed = level_smoother_.settled(level_db_);
    const bool amt_fixed = amount_smoother_.settled(amount_pct_);
    const double fixed_level_lin = lvl_fixed ? db_to_linear(level_db_) : 1.0;
    const double fixed_amt_n = amt_fixed ? (amount_pct_ * 0.01) : 0.0;
    const double fixed_makeup_lin = amt_fixed ? auto_makeup_lin(fixed_amt_n) : 1.0;

    bool chunk_mono = (in_l == in_r);
    if (!chunk_mono) {
      chunk_mono = true;
      for (uint32_t i = 0; i < chunk; ++i) {
        if (in_l[i] != in_r[i]) {
          chunk_mono = false;
          break;
        }
      }
    }
    const bool use_mono_fast = chunk_mono && (mono_synced_ || ch_[0].equals(ch_[1]));
    if (!use_mono_fast) {
      mono_synced_ = false;
    }

    for (uint32_t i = 0; i < chunk; ++i) {
      if (model_ != last_model_ || attack_mode_ != last_attack_) {
        last_model_ = model_;
        last_attack_ = attack_mode_;
        update_coeffs(model_, attack_mode_);
      }

      const double en = mix_smoother_.next(target_en);
      const double amt = amt_fixed ? amount_pct_ : amount_smoother_.next(amount_pct_);
      const double wet_blend = blend_smoother_.next(target_blend);
      const double level_lin =
          lvl_fixed ? fixed_level_lin : db_to_linear(level_smoother_.next(level_db_));

      const double raw_l = static_cast<double>(sanitize_sample(in_l[i]));
      const double raw_r = static_cast<double>(sanitize_sample(in_r[i]));

      if (std::abs(raw_l) >= kSleepThreshold || std::abs(raw_r) >= kSleepThreshold) {
        is_sleeping_ = false;
        sleep_cnt_ = 0;
      }

      if (is_sleeping_) {
        cur_gr += (1.0 - cur_gr) * (1.0 - meter_rel_);
        out_l[i] = static_cast<float>(raw_l);
        out_r[i] = static_cast<float>(raw_r);
        continue;
      }

      // Musical guitar-pedal threshold: -6 dBFS down to -30 dBFS (prevents Clean wall-of-pumping)
      const double amt_n = amt_fixed ? fixed_amt_n : (amt * 0.01);
      const double makeup_lin = amt_fixed ? fixed_makeup_lin : auto_makeup_lin(amt_n);
      const double thresh_db = -6.0 - amt_n * 24.0;

      // Stereo-linked detector with 100 Hz sidechain HPF prevents sub-bass pumping and stereo pull
      const double sc_l = ch_[0].sc_hp.process(raw_l, sc_hp_c_);
      double det_pk = std::abs(sc_l);
      double det_sq = sc_l * sc_l;
      if (!use_mono_fast) {
        const double sc_r = ch_[1].sc_hp.process(raw_r, sc_hp_c_);
        det_pk = std::max(det_pk, std::abs(sc_r));
        det_sq = 0.5 * (det_sq + sc_r * sc_r);
      }
      const double gr = compute_linked_gain(ch_[0], det_pk, det_sq, thresh_db);
      double comp_l = raw_l * gr * makeup_lin * level_lin;
      if (model_ == 2) {
        comp_l = std::tanh(comp_l * 1.18) / 1.18;
      }

      double comp_r = comp_l;
      if (!use_mono_fast) {
        comp_r = raw_r * gr * makeup_lin * level_lin;
        if (model_ == 2) {
          comp_r = std::tanh(comp_r * 1.18) / 1.18;
        }
      }

      if (gr < cur_gr) {
        cur_gr = gr;
      } else {
        cur_gr += (gr - cur_gr) * (1.0 - meter_rel_);
      }

      const double bl = raw_l + wet_blend * (comp_l - raw_l);
      const double y_l = raw_l + en * (bl - raw_l);
      double y_r = y_l;
      if (!use_mono_fast) {
        const double br = raw_r + wet_blend * (comp_r - raw_r);
        y_r = raw_r + en * (br - raw_r);
      }

      if (std::abs(raw_l) < kSleepThreshold && std::abs(raw_r) < kSleepThreshold &&
          std::abs(y_l) < kSleepThreshold && std::abs(y_r) < kSleepThreshold) {
        ++sleep_cnt_;
        if (sleep_cnt_ >= sleep_hold_) {
          is_sleeping_ = true;
          ch_[0].reset();
          ch_[1].reset();
          mono_synced_ = true;
        }
      } else {
        sleep_cnt_ = 0;
      }

      out_l[i] = static_cast<float>(y_l);
      out_r[i] = static_cast<float>(y_r);
    }

    if (use_mono_fast) {
      ch_[1] = ch_[0];
      mono_synced_ = true;
    }

    gr_meter_.store(static_cast<float>(std::clamp(cur_gr, 0.05, 1.0)), std::memory_order_relaxed);
  }

  double auto_makeup_lin(double amt_n) const noexcept {
    // Gentle automatic gain compensation so Clean presets gain body without loudness surges
    const double db = amt_n * makeup_scale_db_;
    return db_to_linear(db);
  }

  double compute_linked_gain(ChannelState& st, double ax, double x_sq, double thresh_db) const noexcept {
    // Decoupled smooth peak + RMS envelope detector BEFORE gain computer (zero waveform ripple)
    const double pk_c = (ax > st.peak_env) ? peak_atk_c_ : peak_rel_c_;
    st.peak_env += pk_c * (ax - st.peak_env);
    st.rms_sq = st.rms_sq * rms_c_ + x_sq * (1.0 - rms_c_);
    const double rms = std::sqrt(std::max(0.0, st.rms_sq) + 1.0e-24);

    double det = rms;
    if (model_ == 0) {
      det = 0.35 * st.peak_env + 0.65 * rms;
    } else if (model_ == 1) {
      det = rms;
    } else if (model_ == 2) {
      det = 0.82 * st.peak_env + 0.18 * rms;
    } else {
      det = 0.40 * st.peak_env + 0.60 * rms;
    }

    const double env_db = std::log(det + 1.0e-12) * kLog10To20;
    const double over_db = env_db - thresh_db;
    double gr_db = 0.0;
    if (over_db > -half_knee_db_) {
      if (over_db >= half_knee_db_) {
        gr_db = (1.0 - inv_ratio_) * over_db;
      } else {
        const double u = over_db + half_knee_db_;
        gr_db = (1.0 - inv_ratio_) * (u * u) / (4.0 * half_knee_db_);
      }
    }

    // Smooth gain reduction continuously in the dB domain
    double eff_gr = 0.0;
    if (model_ == 1) {
      const double cf = (gr_db > st.gr_fast) ? atk_coeff_ : rel_fast_c_;
      const double cs = (gr_db > st.gr_slow) ? atk_coeff_ : rel_slow_c_;
      st.gr_fast += cf * (gr_db - st.gr_fast);
      st.gr_slow += cs * (gr_db - st.gr_slow);
      eff_gr = 0.55 * st.gr_fast + 0.45 * st.gr_slow;
    } else {
      const double c = (gr_db > st.gr_fast) ? atk_coeff_ : rel_fast_c_;
      st.gr_fast += c * (gr_db - st.gr_fast);
      eff_gr = st.gr_fast;
    }

    static constexpr double kDbToLn = 0.1151292546497022842;  // ln(10) / 20
    return std::clamp(std::exp(-eff_gr * kDbToLn), 0.05, 1.0);
  }

  void update_coeffs(int model, int attack_mode) noexcept {
    double atk_ms = 10.0;
    double rel_ms = 140.0;
    double rms_ms = 12.0;
    double ratio = 3.5;
    double knee_db = 8.0;
    makeup_scale_db_ = 3.5;

    switch (model) {
      case 0:  // Clean Squash (musical OTA sustain)
        ratio = 3.5;
        knee_db = 8.0;
        atk_ms = (attack_mode == 0) ? 1.5 : (attack_mode == 1 ? 10.0 : 28.0);
        rel_ms = 150.0;
        rms_ms = 8.0;
        makeup_scale_db_ = 3.5;
        break;
      case 1:  // Smooth (Opto Smooth: soft knee, gentle attack, program two-stage release)
        ratio = 2.6;
        knee_db = 14.0;
        atk_ms = (attack_mode == 0) ? 10.0 : (attack_mode == 1 ? 24.0 : 40.0);
        rel_ms = 80.0;
        rms_ms = 22.0;
        makeup_scale_db_ = 3.2;
        break;
      case 2:  // Snappy (FET Punch: fast transient clamp, hard knee, punchy release)
        ratio = 5.0;
        knee_db = 4.0;
        atk_ms = (attack_mode == 0) ? 0.8 : (attack_mode == 1 ? 2.5 : 10.0);
        rel_ms = 55.0;
        rms_ms = 4.5;
        makeup_scale_db_ = 4.2;
        break;
      default:  // Studio VCA
        ratio = 2.5;
        knee_db = 8.0;
        atk_ms = (attack_mode == 0) ? 3.0 : (attack_mode == 1 ? 14.0 : 32.0);
        rel_ms = 130.0;
        rms_ms = 12.0;
        makeup_scale_db_ = 2.5;
        break;
    }

    inv_ratio_ = 1.0 / std::max(1.0, ratio);
    half_knee_db_ = std::max(0.5, knee_db * 0.5);
    atk_coeff_ = 1.0 - std::exp(-1.0 / std::max(1.0, atk_ms * 0.001 * sample_rate_));
    rel_fast_c_ = 1.0 - std::exp(-1.0 / std::max(1.0, rel_ms * 0.001 * sample_rate_));
    rel_slow_c_ = 1.0 - std::exp(-1.0 / std::max(1.0, 0.360 * sample_rate_));
    rms_c_ = std::exp(-1.0 / std::max(1.0, rms_ms * 0.001 * sample_rate_));
  }

  double sample_rate_ = 48000.0;
  bool enabled_ = false;
  double amount_pct_ = 42.0;
  double mix_pct_ = 65.0;
  double level_db_ = 1.5;
  int attack_mode_ = 1;  // 0=Fast, 1=Med, 2=Slow
  int model_ = 0;        // 0=Clean Squash, 1=Opto Smooth, 2=FET Punch, 3=Studio VCA
  int last_attack_ = 1;
  int last_model_ = 0;

  OnePoleSmoother mix_smoother_;
  OnePoleSmoother amount_smoother_;
  OnePoleSmoother blend_smoother_;
  OnePoleSmoother level_smoother_;

  double inv_ratio_ = 0.25;
  double half_knee_db_ = 3.0;
  double atk_coeff_ = 0.01;
  double rel_fast_c_ = 0.001;
  double rel_slow_c_ = 0.0002;
  double rms_c_ = 0.99;
  double peak_atk_c_ = 0.05;
  double peak_rel_c_ = 0.0007;
  double makeup_scale_db_ = 3.5;
  double meter_rel_ = 0.999;
  BiquadCoeffs sc_hp_c_{};

  ChannelState ch_[2]{};
  bool mono_synced_ = true;
  uint32_t sleep_cnt_ = 0;
  uint32_t sleep_hold_ = 24000;
  bool is_sleeping_ = false;
  bool cleared_on_bypass_ = false;
  std::atomic<float> gr_meter_{1.0f};

  NamSlot custom_nam_;
  std::array<float, kChunkSize> nam_dry_l_{};
  std::array<float, kChunkSize> nam_dry_r_{};
  std::array<float, kChunkSize> nam_in_l_{};
  std::array<float, kChunkSize> nam_in_r_{};
  std::array<float, kChunkSize> nam_wet_l_{};
  std::array<float, kChunkSize> nam_wet_r_{};
};

}  // namespace rt_amp::dsp
