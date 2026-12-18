#pragma once

#include "dsp/Biquad.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>

namespace rt_amp::dsp {

// Zero-latency symmetric True-RMS soft-knee downward-expander guitar noise gate
// (Dual-Mono / Stereo-Linked) with smooth dB-domain release and non-intrusive
// 4-cable post-amp hiss clamping.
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
    ch_[0].reset_to_floor(range_db_cur_);
    ch_[1].reset_to_floor(range_db_cur_);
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
          const double post_g = post_gain_from_gr_db(range_db_cur_);
          const double eff = 1.0 + wet_mix * (post_g - 1.0);
          post_gain_l_[i] = eff;
          post_gain_r_[i] = eff;
        }
      } else {
        double gr_l_db = process_channel_gr_db(ch_[0], raw_l);
        double gr_r_db = process_channel_gr_db(ch_[1], raw_r);
        if (stereo_link_) {
          const double gr_link = std::max(gr_l_db, gr_r_db);
          gr_l_db = gr_link;
          gr_r_db = gr_link;
        }
        const double g_l = linear_from_gr_db(gr_l_db);
        const double g_r = linear_from_gr_db(gr_r_db);
        gated_l = raw_l * g_l;
        gated_r = raw_r * g_r;
        block_gr = std::max(g_l, g_r);

        if (i < kMaxPostChunk) {
          const double pg_l = post_gain_from_gr_db(gr_l_db);
          const double pg_r = post_gain_from_gr_db(gr_r_db);
          post_gain_l_[i] = 1.0 + wet_mix * (pg_l - 1.0);
          post_gain_r_[i] = 1.0 + wet_mix * (pg_r - 1.0);
        }

        if (std::abs(raw_l) < kSleepThreshold && std::abs(raw_r) < kSleepThreshold &&
            std::abs(gated_l) < kSleepThreshold && std::abs(gated_r) < kSleepThreshold) {
          ++sleep_cnt_;
          if (sleep_cnt_ >= sleep_hold_) {
            is_sleeping_ = true;
            ch_[0].reset_to_floor(range_db_cur_);
            ch_[1].reset_to_floor(range_db_cur_);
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
  static constexpr double kDbToLn = 0.11512925464970228420;  // ln(10) / 20
  static constexpr double kPostEngageDb = -26.0;             // Keep post-amp 0 dB through full audible decay

  struct ChannelState {
    double dc_x1 = 0.0;
    double dc_y1 = 0.0;
    double env_sq = 0.0;
    double gr_db = 0.0;

    void reset_to_floor(double floor_db) noexcept {
      dc_x1 = 0.0;
      dc_y1 = 0.0;
      env_sq = 0.0;
      gr_db = floor_db;
    }
  };

  void update_coeffs(double thresh_db, double rel_ms, double rng_db, bool tight) noexcept {
    tight_mode_ = tight;
    range_db_cur_ = rng_db;
    range_g_ = db_to_linear(rng_db);

    // Perceptual RMS knee mapping calibrated to Neural DSP Nolly X:
    // -80 dB knob -> -64 dBFS RMS knee, -60 dB -> -52 dBFS, -40 dB -> -40 dBFS.
    knee_db_ = 0.60 * thresh_db - 16.0;
    knee_width_db_ = tight ? 4.5 : 5.0;
    knee_top_db_ = knee_db_ + 0.5 * knee_width_db_;
    slope1_ = tight ? 1.32 : 1.02;
    slope2_ = tight ? 2.05 : 1.60;
    sub_slope_ = tight ? 3.8 : 3.2;

    // Deep silence floor transition: tracks -80 dBFS RMS for low thresholds and
    // scales cleanly for higher thresholds so idle noise always fades to full Range.
    floor_start_db_ = std::max(std::min(knee_db_ - 16.0, -79.5), knee_db_ - 28.0);

    // Instant zero-latency pick-attack boost only for genuine transients (+10 dB above knee),
    // so high-crest noise spikes near threshold can never false-trigger the gate.
    trans_lin_ = db_to_linear(knee_top_db_ + 10.0);

    // 20 Hz 1-pole DC blocker (preserves full 40 Hz..20 kHz bandwidth, zero low-string loss).
    dc_pole_ = std::exp(-kTwoPi * 20.0 / sample_rate_);

    // Symmetric True-RMS squared-energy integrator (0 dB crest-factor bias on noise/hum).
    // Note: in squared-energy space, amplitude decay tau = 2 * tau_sq.
    // Natural: tau_sq = 13.5 ms -> 27 ms RMS decay (~320 dB/s, matches Neural DSP).
    // Tight:   tau_sq =  7.0 ms -> 14 ms RMS decay + +10 dB over-knee ceiling so loud chugs
    //          never overcharge the RMS detector and fast palm-mute gaps clamp crisply.
    const double tau_sq = tight ? 0.0070 : 0.0135;
    rms_c_ = std::exp(-1.0 / std::max(1.0, tau_sq * sample_rate_));
    const double ceil_lin = db_to_linear(knee_top_db_ + 10.0);
    tight_env_ceil_sq_ = ceil_lin * ceil_lin;

    // Smooth dB-domain gain reduction ballistics (0.12 ms click-free attack, silky release).
    const double base_rel = std::max(10.0, rel_ms);
    const double tau_gr_atk = 0.00012;  // 0.12 ms (<0.5 ms full pick attack open)
    const double tau_gr_rel = std::max(0.004, (base_rel * (tight ? 0.00035 : 0.00050)));
    gr_atk_c_ = 1.0 - std::exp(-1.0 / std::max(1.0, tau_gr_atk * sample_rate_));
    gr_rel_c_ = 1.0 - std::exp(-1.0 / std::max(1.0, tau_gr_rel * sample_rate_));

    sleep_hold_ = static_cast<uint32_t>(std::max(1.0, std::floor(0.5 * sample_rate_)));
  }

  double linear_from_gr_db(double gr_db) const noexcept {
    if (gr_db >= -1.0e-4) {
      return 1.0;
    }
    if (gr_db <= range_db_cur_ + 0.05) {
      return range_g_;
    }
    return std::exp(gr_db * kDbToLn);
  }

  double post_gain_from_gr_db(double gr_db) const noexcept {
    // Stay 100% transparent (1.0) during playing & audible note decay to avoid double-gating (g^2).
    // Only ramp in post-amp hiss clamping once the pre-gate is already deep in silence.
    if (gr_db >= kPostEngageDb) {
      return 1.0;
    }
    const double post_db = std::max(range_db_cur_, gr_db - kPostEngageDb);
    if (post_db <= range_db_cur_ + 0.05) {
      return range_g_;
    }
    return std::exp(post_db * kDbToLn);
  }

  double process_channel_gr_db(ChannelState& st, double in) const noexcept {
    // 20 Hz DC / sub-rumble blocker
    const double y = in - st.dc_x1 + dc_pole_ * st.dc_y1;
    st.dc_x1 = in;
    st.dc_y1 = y + kAntiDenorm;

    // Symmetric True-RMS squared energy detector (immune to high-crest noise spikes)
    const double x2 = y * y;
    st.env_sq = x2 + rms_c_ * (st.env_sq - x2) + kAntiDenorm;

    // Zero-latency pick transient fast-open (ignores noise spikes near threshold)
    const double abs_y = std::abs(y);
    if (abs_y > trans_lin_) {
      const double boost_sq = 0.5 * x2;
      if (boost_sq > st.env_sq) {
        st.env_sq = boost_sq;
      }
    }
    if (tight_mode_ && st.env_sq > tight_env_ceil_sq_) {
      st.env_sq = tight_env_ceil_sq_;
    }

    const double rms_db = 0.5 * std::log(std::max(st.env_sq, 1.0e-20)) * kLog10To20;

    // Continuous C1 soft-knee downward expander (zero binary open/close chattering)
    double targ_gr_db = 0.0;
    const double below = knee_top_db_ - rms_db;
    if (below > 0.0) {
      const double eff = (below < knee_width_db_)
                             ? (below * below) / (2.0 * knee_width_db_)
                             : (below - 0.5 * knee_width_db_);
      double att_db = (eff <= 14.0) ? (eff * slope1_) : (14.0 * slope1_ + (eff - 14.0) * slope2_);
      if (rms_db < floor_start_db_) {
        att_db += (floor_start_db_ - rms_db) * sub_slope_;
      }
      targ_gr_db = -std::min(-range_db_cur_, att_db);
    }

    // Smooth dB-domain gain ballistics
    if (targ_gr_db > st.gr_db) {
      st.gr_db += gr_atk_c_ * (targ_gr_db - st.gr_db);
    } else {
      st.gr_db += gr_rel_c_ * (targ_gr_db - st.gr_db);
    }
    if (st.gr_db > 0.0) {
      st.gr_db = 0.0;
    } else if (st.gr_db < range_db_cur_) {
      st.gr_db = range_db_cur_;
    }
    return st.gr_db;
  }

  double sample_rate_ = 48000.0;
  bool enabled_ = true;
  double threshold_db_ = -79.0;
  double release_ms_ = 35.0;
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
  double range_g_ = 0.000056;
  double knee_db_ = -63.4;
  double knee_width_db_ = 5.0;
  double knee_top_db_ = -60.9;
  double slope1_ = 1.02;
  double slope2_ = 1.60;
  double sub_slope_ = 3.2;
  double floor_start_db_ = -79.5;
  double trans_lin_ = 0.0028;

  double dc_pole_ = 0.997;
  double rms_c_ = 0.0;
  double tight_env_ceil_sq_ = 1.0e-4;
  double gr_atk_c_ = 0.0;
  double gr_rel_c_ = 0.0;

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
