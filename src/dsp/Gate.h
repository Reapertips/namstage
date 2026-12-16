#pragma once

#include "dsp/Biquad.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>

namespace rt_amp::dsp {

// Exact C++20 port of RT_Guitar_Gate.jsfx (Dual-Mono zero-latency adaptive guitar noise gate).
class Gate {
 public:
  void prepare(double sample_rate) noexcept {
    sample_rate_ = std::max(8000.0, sample_rate);
    mix_smoother_.set_tau(0.005, sample_rate_);
    thresh_smoother_.set_tau(0.005, sample_rate_);
    rel_smoother_.set_tau(0.005, sample_rate_);
    range_smoother_.set_tau(0.005, sample_rate_);
    snap_targets();
    reset();
  }

  void set_enabled(bool enabled) noexcept { enabled_ = enabled; }
  void set_threshold_db(double db) noexcept { threshold_db_ = std::clamp(db, -92.0, -15.0); }
  void set_release_ms(double ms) noexcept { release_ms_ = std::clamp(ms, 10.0, 400.0); }
  void set_range_db(double db) noexcept { range_db_ = std::clamp(db, -90.0, -12.0); }
  void set_tight(bool tight) noexcept { tight_ = tight; }
  void set_stereo_link(bool linked) noexcept { stereo_link_ = linked; }

  void snap_targets() noexcept {
    mix_smoother_.snap(enabled_ ? 1.0 : 0.0);
    thresh_smoother_.snap(threshold_db_);
    rel_smoother_.snap(release_ms_);
    range_smoother_.snap(range_db_);
    last_tight_ = tight_;
    update_coeffs(threshold_db_, release_ms_, range_db_, tight_);
  }

  void reset() noexcept {
    ch_[0].reset();
    ch_[1].reset();
    sleep_cnt_ = 0;
    is_sleeping_ = false;
    post_bypass_ = true;
    for (uint32_t i = 0; i < kMaxPostChunk; ++i) {
      post_gain_l_[i] = 1.0;
      post_gain_r_[i] = 1.0;
    }
    gr_meter_.store(1.0f, std::memory_order_relaxed);
  }

  float gr_meter_linear() const noexcept { return gr_meter_.load(std::memory_order_relaxed); }

  void apply_post(float* l, float* r, uint32_t nframes) const noexcept {
    if (post_bypass_) {
      return;
    }
    const uint32_t count = std::min(nframes, kMaxPostChunk);
    for (uint32_t i = 0; i < count; ++i) {
      l[i] = static_cast<float>(static_cast<double>(l[i]) * post_gain_l_[i]);
      r[i] = static_cast<float>(static_cast<double>(r[i]) * post_gain_r_[i]);
    }
  }

  void process(const float* in_l,
               const float* in_r,
               float* out_l,
               float* out_r,
               uint32_t nframes) noexcept {
    const double target_mix = enabled_ ? 1.0 : 0.0;
    const bool fast_bypass = !enabled_ && mix_smoother_.settled(0.0);

    if (fast_bypass) {
      post_bypass_ = true;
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

    post_bypass_ = false;

    const bool block_moved =
        !thresh_smoother_.settled(threshold_db_) || !rel_smoother_.settled(release_ms_) ||
        !range_smoother_.settled(range_db_) || (tight_ != last_tight_);
    double block_gr = 1.0;

    for (uint32_t i = 0; i < nframes; ++i) {
      const bool params_moving =
          !thresh_smoother_.settled(threshold_db_) || !rel_smoother_.settled(release_ms_) ||
          !range_smoother_.settled(range_db_) || (tight_ != last_tight_);

      const double cur_thresh = thresh_smoother_.next(threshold_db_);
      const double cur_rel = rel_smoother_.next(release_ms_);
      const double cur_range = range_smoother_.next(range_db_);
      if (params_moving && ((i & 15u) == 0u || tight_ != last_tight_)) {
        last_tight_ = tight_;
        update_coeffs(cur_thresh, cur_rel, cur_range, tight_);
      }

      const double wet_mix = mix_smoother_.next(target_mix);
      const double raw_l = static_cast<double>(sanitize_sample(in_l[i]));
      const double raw_r = static_cast<double>(sanitize_sample(in_r[i]));

      if (std::abs(raw_l) >= kSleepThreshold || std::abs(raw_r) >= kSleepThreshold) {
        is_sleeping_ = false;
        sleep_cnt_ = 0;
      }

      double gated_l = 0.0;
      double gated_r = 0.0;
      if (is_sleeping_) {
        block_gr = range_g_;
        if (i < kMaxPostChunk) {
          const double eff = 1.0 + wet_mix * (range_g_ - 1.0);
          post_gain_l_[i] = eff;
          post_gain_r_[i] = eff;
        }
      } else {
        double g_l = process_channel(ch_[0], raw_l);
        double g_r = process_channel(ch_[1], raw_r);
        if (stereo_link_) {
          const double g_link = std::max(g_l, g_r);
          g_l = g_link;
          g_r = g_link;
        }
        gated_l = raw_l * g_l;
        gated_r = raw_r * g_r;
        block_gr = std::max(g_l, g_r);
        if (i < kMaxPostChunk) {
          post_gain_l_[i] = 1.0 + wet_mix * (g_l - 1.0);
          post_gain_r_[i] = 1.0 + wet_mix * (g_r - 1.0);
        }

        if (std::abs(raw_l) < kSleepThreshold && std::abs(raw_r) < kSleepThreshold &&
            std::abs(gated_l) < kSleepThreshold && std::abs(gated_r) < kSleepThreshold) {
          ++sleep_cnt_;
          if (sleep_cnt_ >= sleep_hold_) {
            is_sleeping_ = true;
            ch_[0].reset_to_floor(range_g_);
            ch_[1].reset_to_floor(range_g_);
          }
        } else {
          sleep_cnt_ = 0;
        }
      }

      out_l[i] = static_cast<float>(raw_l + wet_mix * (gated_l - raw_l));
      out_r[i] = static_cast<float>(raw_r + wet_mix * (gated_r - raw_r));
    }

    gr_meter_.store(static_cast<float>(block_gr), std::memory_order_relaxed);

    // Ensure final smoothed parameter values are applied cleanly at block end.
    if (block_moved && thresh_smoother_.settled(threshold_db_) &&
        rel_smoother_.settled(release_ms_) && range_smoother_.settled(range_db_)) {
      last_tight_ = tight_;
      update_coeffs(threshold_db_, release_ms_, range_db_, tight_);
    }
  }

 private:
  struct ChannelState {
    BiquadState dhp1;
    BiquadState dhp2;
    BiquadState dlp;
    double env_fast = 0.0;
    double env_slow = 0.0;
    bool open_state = false;
    uint32_t hold = 0;
    double gain = 0.0;

    void reset() noexcept {
      dhp1.reset();
      dhp2.reset();
      dlp.reset();
      env_fast = 0.0;
      env_slow = 0.0;
      open_state = false;
      hold = 0;
      gain = 0.0;
    }

    void reset_to_floor(double floor_gain) noexcept {
      reset();
      gain = floor_gain;
    }
  };

  void update_coeffs(double thresh_db, double rel_ms, double rng_db, bool tight) noexcept {
    tight_mode_ = tight;
    range_db_cur_ = rng_db;

    open_th_ = db_to_linear(thresh_db);
    trans_th_ = open_th_ * 5.0;  // +14 dB pre-LPF pick transient fast-open
    const double hyst_db = tight ? 2.0 : 3.0;
    close_th_ = open_th_ * db_to_linear(-hyst_db);
    close_th_db_ = thresh_db - hyst_db;

    range_g_ = db_to_linear(rng_db);
    range_snap_ = range_g_ * 1.0005;
    base_rel_ms_ = std::max(10.0, rel_ms);
    hold_samples_ = static_cast<uint32_t>(std::floor((tight ? 0.008 : 0.015) * sample_rate_));

    fast_atk_c_ = std::exp(-1.0 / std::max(1.0, 0.0005 * sample_rate_));
    fast_rel_c_ = std::exp(-1.0 / std::max(1.0, 0.020 * sample_rate_));
    slow_atk_c_ = std::exp(-1.0 / std::max(1.0, 0.012 * sample_rate_));
    slow_rel_c_ = std::exp(-1.0 / std::max(1.0, 0.320 * sample_rate_));
    gain_atk_c_ = 1.0 - std::exp(-1.0 / std::max(1.0, 0.00007 * sample_rate_));

    inv_sr_ms_ = 1000.0 / std::max(1.0, sample_rate_);
    const double x_base = inv_sr_ms_ / std::max(12.0, base_rel_ms_ * (tight ? 0.55 : 1.0));
    base_rel_c_ = x_base / (1.0 + 0.5 * x_base);
    const double neg_range = -rng_db;
    const double floor_below_db =
        tight ? (neg_range / 12.0 + 0.25)
              : ((neg_range <= 15.0 ? neg_range / 6.0 : 2.5 + (neg_range - 15.0) / 20.0) + 0.25);
    floor_env_ = close_th_ * db_to_linear(-floor_below_db);

    dhp_coeffs_ = BiquadCoeffs::make_hp2(sample_rate_, std::min(140.0, sample_rate_ * 0.40));
    dlp_coeffs_ = BiquadCoeffs::make_lp2(sample_rate_, std::min(4500.0, sample_rate_ * 0.42));

    sleep_hold_ = static_cast<uint32_t>(std::max(1.0, std::floor(0.5 * sample_rate_)));
  }

  double process_channel(ChannelState& st, double in) const noexcept {
    const double in_d = in + kAntiDenorm;
    const double d0 = st.dhp1.process(in_d, dhp_coeffs_);
    const double d = st.dhp2.process(d0, dhp_coeffs_);
    const double y = st.dlp.process(d, dlp_coeffs_);

    const double a = std::abs(y);
    const double ad = std::abs(d);

    st.env_fast = a + ((a > st.env_fast) ? fast_atk_c_ : fast_rel_c_) * (st.env_fast - a);
    st.env_slow = a + ((a > st.env_slow) ? slow_atk_c_ : slow_rel_c_) * (st.env_slow - a);

    if (st.env_fast >= open_th_ || ad >= trans_th_) {
      st.open_state = true;
      st.hold = hold_samples_;
      if (ad >= trans_th_ && st.env_fast < open_th_) {
        st.env_fast = open_th_;
      }
    } else if (st.open_state) {
      if (st.env_fast >= close_th_) {
        st.hold = hold_samples_;
      } else if (st.hold > 0) {
        --st.hold;
      } else {
        st.open_state = false;
      }
    }

    double targ = 1.0;
    double rel_c = gain_atk_c_;
    if (st.open_state) {
      targ = 1.0;
      rel_c = gain_atk_c_;
    } else if (st.env_fast <= floor_env_) {
      targ = range_g_;
      rel_c = base_rel_c_;
    } else {
      const double env_db = std::log(std::max(st.env_fast, 1.0e-9)) * kLog10To20;
      const double below_db = std::max(0.0, close_th_db_ - env_db);
      const double att_db =
          tight_mode_
              ? std::min(-range_db_cur_, below_db * 12.0)
              : std::min(-range_db_cur_,
                         below_db <= 2.5 ? (below_db * 6.0) : (15.0 + (below_db - 2.5) * 20.0));
      targ = std::max(range_g_, db_to_linear(-att_db));
      const double near_th = std::clamp(1.0 - below_db / 6.0, 0.0, 1.0);
      const double sustain_boost =
          tight_mode_
              ? 0.50
              : (1.0 + 1.2 * near_th * std::min(1.0, st.env_slow / std::max(open_th_, 1.0e-6)));
      const double rel_ms = std::clamp(base_rel_ms_ * sustain_boost, 10.0, 140.0);
      const double x_r = inv_sr_ms_ / rel_ms;
      rel_c = x_r / (1.0 + 0.5 * x_r);
    }

    if (targ > st.gain) {
      st.gain += gain_atk_c_ * (targ - st.gain);
    } else if (st.gain <= range_snap_ && targ <= range_g_) {
      st.gain = range_g_;
    } else {
      st.gain += rel_c * (targ - st.gain);
    }
    return st.gain;
  }

  double sample_rate_ = 48000.0;
  bool enabled_ = true;
  double threshold_db_ = -58.5;
  double release_ms_ = 45.0;
  double range_db_ = -85.0;
  bool tight_ = false;
  bool last_tight_ = false;
  bool stereo_link_ = false;

  OnePoleSmoother mix_smoother_;
  OnePoleSmoother thresh_smoother_;
  OnePoleSmoother rel_smoother_;
  OnePoleSmoother range_smoother_;

  bool tight_mode_ = false;
  double range_db_cur_ = -85.0;
  double open_th_ = 0.001;
  double trans_th_ = 0.005;
  double close_th_ = 0.0006;
  double close_th_db_ = -63.0;
  double range_g_ = 0.000056;
  double range_snap_ = 0.000056;
  double base_rel_ms_ = 45.0;
  uint32_t hold_samples_ = 960;

  double fast_atk_c_ = 0.0;
  double fast_rel_c_ = 0.0;
  double slow_atk_c_ = 0.0;
  double slow_rel_c_ = 0.0;
  double gain_atk_c_ = 0.0;
  double inv_sr_ms_ = 1.0 / 48.0;
  double base_rel_c_ = 0.0;
  double floor_env_ = 0.0;

  BiquadCoeffs dhp_coeffs_;
  BiquadCoeffs dlp_coeffs_;

  static constexpr uint32_t kMaxPostChunk = 256;
  ChannelState ch_[2];
  double post_gain_l_[kMaxPostChunk]{};
  double post_gain_r_[kMaxPostChunk]{};
  bool post_bypass_ = true;
  uint32_t sleep_cnt_ = 0;
  uint32_t sleep_hold_ = 24000;
  bool is_sleeping_ = false;
  std::atomic<float> gr_meter_{1.0f};
};

}  // namespace rt_amp::dsp
