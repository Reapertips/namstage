#pragma once

#include "dsp/Biquad.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>

namespace rt_amp::dsp {

// Zero-latency 6-band graphic equalizer + Output Level + Chug Tamer dynamic 185 Hz controller
// + 3 surgical high-Q notches with transient Listen solo bandpass.
class GraphicEq {
 public:
  static constexpr size_t kNumBands = 6;
  static constexpr size_t kNumNotches = 3;
  static constexpr size_t kNumCurves = 5;
  static constexpr size_t kAnalyzerFftSize = 1024;
  static constexpr std::array<double, kNumBands> kBandFreqsHz = {
      100.0, 250.0, 650.0, 1600.0, 3500.0, 8000.0};

  static constexpr std::array<const char*, kNumCurves> kCurveNames = {
      "Flat", "Tight Rhythm", "Mid Scoop", "Lead Push", "Warm Jazz"};
  static constexpr std::array<std::array<double, kNumBands>, kNumCurves> kCurveGainsDb = {{
      {{0.0, 0.0, 0.0, 0.0, 0.0, 0.0}},         // Flat
      {{-3.5, -2.0, 0.5, 2.5, 1.5, -1.0}},      // Tight Rhythm
      {{3.0, 1.5, -4.5, -1.5, 3.0, 2.0}},       // Mid Scoop
      {{-1.5, 0.5, 3.5, 3.0, 1.0, -1.5}},       // Lead Push
      {{1.5, 2.0, 1.0, -1.5, -3.5, -4.5}},      // Warm Jazz
  }};

  void prepare(double sample_rate) noexcept {
    sample_rate_ = std::max(8000.0, sample_rate);
    mix_smoother_.set_tau(0.005, sample_rate_);
    level_smoother_.set_tau(0.005, sample_rate_);
    for (size_t b = 0; b < kNumBands; ++b) {
      band_smoother_[b].set_tau(0.005, sample_rate_);
      mid_band_smoother_[b].set_tau(0.005, sample_rate_);
      side_band_smoother_[b].set_tau(0.005, sample_rate_);
    }
    for (size_t n = 0; n < kNumNotches; ++n) {
      notch_freq_smoother_[n].set_tau(0.005, sample_rate_);
      notch_cut_smoother_[n].set_tau(0.005, sample_rate_);
      notch_q_smoother_[n].set_tau(0.005, sample_rate_);
    }
    chug_sc_lo_coeffs_ = BiquadCoeffs::make_bandpass(sample_rate_, 165.0, 0.80);
    chug_sc_ref_coeffs_ = BiquadCoeffs::make_bandpass(sample_rate_, 1250.0, 0.55);
    chug_env_atk_ = 1.0 - std::exp(-1.0 / std::max(1.0, 0.006 * sample_rate_));
    chug_env_rel_ = 1.0 - std::exp(-1.0 / std::max(1.0, 0.080 * sample_rate_));
    chug_gr_atk_ = 1.0 - std::exp(-1.0 / std::max(1.0, 0.006 * sample_rate_));
    chug_gr_rel_ = 1.0 - std::exp(-1.0 / std::max(1.0, 0.075 * sample_rate_));
    snap_targets();
    reset();
  }

  void set_enabled(bool enabled) noexcept { enabled_ = enabled; }
  bool is_enabled() const noexcept { return enabled_; }
  void set_post_fx(bool post_fx) noexcept { post_fx_ = post_fx; }
  bool is_post_fx() const noexcept { return post_fx_; }
  // Active editing/analyzer view: 0 = Stereo, 1 = Mid, 2 = Side (all 3 layers process simultaneously)
  void set_channel_mode(int mode) noexcept { channel_mode_ = std::clamp(mode, 0, 2); }

  void set_band_db(size_t band_idx, double db) noexcept {
    if (band_idx < kNumBands) {
      band_db_[band_idx] = std::clamp(db, -15.0, 15.0);
    }
  }

  void set_mid_band_db(size_t band_idx, double db) noexcept {
    if (band_idx < kNumBands) {
      mid_band_db_[band_idx] = std::clamp(db, -15.0, 15.0);
    }
  }

  void set_side_band_db(size_t band_idx, double db) noexcept {
    if (band_idx < kNumBands) {
      side_band_db_[band_idx] = std::clamp(db, -15.0, 15.0);
    }
  }

  void set_level_db(double db) noexcept {
    level_db_ = std::clamp(db, -12.0, 12.0);
  }
  double level_db() const noexcept { return level_db_; }

  void set_chug_amount(double pct) noexcept { chug_amount_pct_ = std::clamp(pct, 0.0, 100.0); }
  double chug_amount() const noexcept { return chug_amount_pct_; }
  float chug_gr_db() const noexcept { return chug_gr_db_.load(std::memory_order_relaxed); }

  void set_notch(size_t idx, bool enabled, double freq_hz, double cut_db,
                 double q = 10.0) noexcept {
    if (idx >= kNumNotches) return;
    notch_enabled_[idx] = enabled;
    notch_freq_hz_[idx] = std::clamp(freq_hz, 1200.0, 10000.0);
    notch_cut_db_[idx] = std::clamp(cut_db, -12.0, 0.0);
    notch_q_[idx] = std::clamp(q, 2.5, 18.0);
  }

  void set_analyzer_enabled(bool on) noexcept {
    analyzer_enabled_.store(on, std::memory_order_relaxed);
  }
  bool is_analyzer_enabled() const noexcept {
    return analyzer_enabled_.load(std::memory_order_relaxed);
  }
  bool copy_analyzer_samples(float* dst_1024, double& out_sr) const noexcept {
    if (!dst_1024 || !analyzer_enabled_.load(std::memory_order_relaxed)) {
      return false;
    }
    const uint32_t wp = analyzer_write_pos_.load(std::memory_order_acquire);
    for (size_t i = 0; i < kAnalyzerFftSize; ++i) {
      const uint32_t idx = (wp + static_cast<uint32_t>(i)) &
                           static_cast<uint32_t>(kAnalyzerFftSize - 1u);
      dst_1024[i] = analyzer_ring_[idx];
    }
    out_sr = sample_rate_;
    return true;
  }

  void set_listening_notch(int idx) noexcept {
    listening_notch_ = (idx >= 0 && idx < static_cast<int>(kNumNotches)) ? idx : -1;
    update_listen_coeffs();
  }
  int listening_notch() const noexcept { return listening_notch_; }

  void apply_curve(size_t curve_idx) noexcept {
    const size_t idx = std::min(curve_idx, kNumCurves - 1u);
    for (size_t b = 0; b < kNumBands; ++b) {
      band_db_[b] = kCurveGainsDb[idx][b];
    }
  }

  void snap_targets() noexcept {
    mix_smoother_.snap(enabled_ ? 1.0 : 0.0);
    level_smoother_.snap(db_to_linear(level_db_));
    for (size_t b = 0; b < kNumBands; ++b) {
      band_smoother_[b].snap(band_db_[b]);
      update_layer_coeffs(coeffs_, band_on_, b, band_db_[b]);
      mid_band_smoother_[b].snap(mid_band_db_[b]);
      update_layer_coeffs(mid_coeffs_, mid_band_on_, b, mid_band_db_[b]);
      side_band_smoother_[b].snap(side_band_db_[b]);
      update_layer_coeffs(side_coeffs_, side_band_on_, b, side_band_db_[b]);
    }
    for (size_t n = 0; n < kNumNotches; ++n) {
      notch_freq_smoother_[n].snap(notch_freq_hz_[n]);
      notch_cut_smoother_[n].snap(notch_cut_db_[n]);
      notch_q_smoother_[n].snap(notch_q_[n]);
      update_notch_coeffs(n, notch_enabled_[n], notch_freq_hz_[n], notch_cut_db_[n], notch_q_[n]);
    }
    update_listen_coeffs();
  }

  void reset() noexcept {
    for (auto& ch : state_) {
      for (auto& st : ch) {
        st.reset();
      }
    }
    for (auto& st : mid_state_) st.reset();
    for (auto& st : side_state_) st.reset();
    for (auto& ch : notch_state_) {
      for (auto& st : ch) {
        st.reset();
      }
    }
    chug_sc_lo_state_.reset();
    chug_sc_ref_state_.reset();
    chug_state_[0].reset();
    chug_state_[1].reset();
    listen_state_[0].reset();
    listen_state_[1].reset();
    chug_lo_env_ = 0.0;
    chug_ref_env_ = 0.0;
    chug_cur_gr_db_ = 0.0;
    chug_coeffs_ = BiquadCoeffs::identity();
    chug_gr_db_.store(0.0f, std::memory_order_relaxed);
  }

  void process(const float* in_l,
               const float* in_r,
               float* out_l,
               float* out_r,
               uint32_t nframes) noexcept {
    const double target_mix = enabled_ ? 1.0 : 0.0;
    const double target_lvl = db_to_linear(level_db_);
    if (!enabled_ && mix_smoother_.settled(0.0) && listening_notch_ < 0) {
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
      push_analyzer_block(out_l, out_r, nframes);
      chug_gr_db_.store(0.0f, std::memory_order_relaxed);
      return;
    }

    bool block_moved = !mix_smoother_.settled(target_mix) || !level_smoother_.settled(target_lvl);
    bool any_band_on = false;
    bool any_mid_on = false;
    bool any_side_on = false;
    for (size_t b = 0; b < kNumBands; ++b) {
      if (!band_smoother_[b].settled(band_db_[b]) ||
          !mid_band_smoother_[b].settled(mid_band_db_[b]) ||
          !side_band_smoother_[b].settled(side_band_db_[b])) {
        block_moved = true;
      }
      if (band_on_[b]) any_band_on = true;
      if (mid_band_on_[b] || std::abs(mid_band_db_[b]) > 0.02) any_mid_on = true;
      if (side_band_on_[b] || std::abs(side_band_db_[b]) > 0.02) any_side_on = true;
    }
    bool any_notch_on = false;
    for (size_t n = 0; n < kNumNotches; ++n) {
      const bool want_on = notch_enabled_[n] && (notch_cut_db_[n] < -0.02);
      const bool q_matters = want_on || notch_on_[n] || (listening_notch_ == static_cast<int>(n));
      if (!notch_freq_smoother_[n].settled(notch_freq_hz_[n]) ||
          !notch_cut_smoother_[n].settled(notch_cut_db_[n]) ||
          (q_matters && !notch_q_smoother_[n].settled(notch_q_[n])) ||
          want_on != notch_on_[n]) {
        block_moved = true;
      }
      if (want_on) {
        any_notch_on = true;
      }
    }

    if (!block_moved && !any_band_on && !any_mid_on && !any_side_on && !any_notch_on &&
        chug_amount_pct_ <= 0.5 && listening_notch_ < 0 && std::abs(level_db_) <= 0.02) {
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
      push_analyzer_block(out_l, out_r, nframes);
      chug_cur_gr_db_ = 0.0;
      chug_gr_db_.store(0.0f, std::memory_order_relaxed);
      return;
    }

    // Re-sync discrete notch enables at start of block
    for (size_t n = 0; n < kNumNotches; ++n) {
      const bool want_on = notch_enabled_[n] && (notch_cut_smoother_[n].value < -0.02);
      if (want_on != notch_on_[n]) {
        update_notch_coeffs(n, notch_enabled_[n], notch_freq_smoother_[n].value,
                            notch_cut_smoother_[n].value, notch_q_smoother_[n].value);
      }
    }

    const int listen_idx = listening_notch_;
    if (listen_idx >= 0) {
      update_listen_coeffs(notch_freq_smoother_[static_cast<size_t>(listen_idx)].value,
                           notch_q_smoother_[static_cast<size_t>(listen_idx)].value);
    }
    const bool analyzer_on = analyzer_enabled_.load(std::memory_order_relaxed);
    uint32_t analyzer_wp = analyzer_on ? analyzer_write_pos_.load(std::memory_order_relaxed) : 0u;

    double min_gr_block = 0.0;
    for (uint32_t i = 0; i < nframes; ++i) {
      for (size_t b = 0; b < kNumBands; ++b) {
        if (!band_smoother_[b].settled(band_db_[b])) {
          const double g = band_smoother_[b].next(band_db_[b]);
          if ((i & 15u) == 0u || band_smoother_[b].settled(band_db_[b])) {
            update_layer_coeffs(coeffs_, band_on_, b, g);
          }
        }
        if (!mid_band_smoother_[b].settled(mid_band_db_[b])) {
          const double g = mid_band_smoother_[b].next(mid_band_db_[b]);
          if ((i & 15u) == 0u || mid_band_smoother_[b].settled(mid_band_db_[b])) {
            update_layer_coeffs(mid_coeffs_, mid_band_on_, b, g);
          }
        }
        if (!side_band_smoother_[b].settled(side_band_db_[b])) {
          const double g = side_band_smoother_[b].next(side_band_db_[b]);
          if ((i & 15u) == 0u || side_band_smoother_[b].settled(side_band_db_[b])) {
            update_layer_coeffs(side_coeffs_, side_band_on_, b, g);
          }
        }
      }

      for (size_t n = 0; n < kNumNotches; ++n) {
        const bool n_moving = !notch_freq_smoother_[n].settled(notch_freq_hz_[n]) ||
                              !notch_cut_smoother_[n].settled(notch_cut_db_[n]) ||
                              !notch_q_smoother_[n].settled(notch_q_[n]);
        const double nf = notch_freq_smoother_[n].next(notch_freq_hz_[n]);
        const double nc = notch_cut_smoother_[n].next(notch_cut_db_[n]);
        const double nq = notch_q_smoother_[n].next(notch_q_[n]);
        if (n_moving) {
          update_notch_coeffs(n, notch_enabled_[n], nf, nc, nq);
          if (listen_idx == static_cast<int>(n)) {
            update_listen_coeffs(nf, nq);
          }
        }
      }

      const double wet_mix = mix_smoother_.next(target_mix);
      const double lvl = level_smoother_.next(target_lvl);
      const double raw_l = static_cast<double>(sanitize_sample(in_l[i]));
      const double raw_r = static_cast<double>(sanitize_sample(in_r[i]));

      const int ch_mode = channel_mode_;
      double y_l = raw_l + kAntiDenorm;
      double y_r = raw_r + kAntiDenorm;

      // Temporary Notch Listen solo: isolate target frequency with bandpass matching Width Q
      if (listen_idx >= 0 && listen_idx < static_cast<int>(kNumNotches)) {
        if (analyzer_on) {
          analyzer_ring_[analyzer_wp & static_cast<uint32_t>(kAnalyzerFftSize - 1u)] =
              static_cast<float>((ch_mode == 2) ? (0.5 * (raw_l - raw_r)) : (0.5 * (raw_l + raw_r)));
          ++analyzer_wp;
        }
        const double ll = listen_state_[0].process(y_l, listen_coeffs_) * 1.41;
        const double lr = listen_state_[1].process(y_r, listen_coeffs_) * 1.41;
        out_l[i] = static_cast<float>(sanitize_double(ll));
        out_r[i] = static_cast<float>(sanitize_double(lr));
        continue;
      }

      // Layer 1: Stereo (L/R) 6-band EQ
      for (size_t b = 0; b < kNumBands; ++b) {
        if (band_on_[b]) {
          y_l = state_[0][b].process(y_l, coeffs_[b]);
          y_r = state_[1][b].process(y_r, coeffs_[b]);
        }
      }

      // Layer 2 & 3: Independent Mid and Side 6-band EQ running simultaneously
      if (any_mid_on || any_side_on) {
        double mid = 0.5 * (y_l + y_r) + kAntiDenorm;
        double side = 0.5 * (y_l - y_r) + kAntiDenorm;
        if (any_mid_on) {
          for (size_t b = 0; b < kNumBands; ++b) {
            if (mid_band_on_[b]) {
              mid = mid_state_[b].process(mid, mid_coeffs_[b]);
            }
          }
        }
        if (any_side_on) {
          for (size_t b = 0; b < kNumBands; ++b) {
            if (side_band_on_[b]) {
              side = side_state_[b].process(side, side_coeffs_[b]);
            }
          }
        }
        y_l = mid + side;
        y_r = mid - side;
      }

      // Chug Tamer: Andy Sneap C4-style dynamic palm-mute low-mid buildup controller.
      if (chug_amount_pct_ > 0.5) {
        const double amount = std::clamp(chug_amount_pct_ / 100.0, 0.0, 1.0);
        const double sc_src = 0.5 * (y_l + y_r);
        const double sc_lo = std::abs(chug_sc_lo_state_.process(sc_src, chug_sc_lo_coeffs_));
        const double sc_ref = std::abs(chug_sc_ref_state_.process(sc_src, chug_sc_ref_coeffs_));
        chug_lo_env_ += ((sc_lo > chug_lo_env_) ? chug_env_atk_ : chug_env_rel_) * (sc_lo - chug_lo_env_);
        chug_ref_env_ += ((sc_ref > chug_ref_env_) ? chug_env_atk_ : chug_env_rel_) * (sc_ref - chug_ref_env_);

        const double lo_db = 20.0 * std::log10(std::max(1.0e-7, chug_lo_env_));
        const double ref_db = 20.0 * std::log10(std::max(1.0e-7, chug_ref_env_));
        const double excess_db = lo_db - ref_db;
        const double lvl_w = std::clamp((lo_db + 44.0) / 12.0, 0.0, 1.0);
        const double ratio_thresh_db = 5.5 - 3.5 * amount;
        const double max_cut_db = -(1.5 + 5.5 * amount);
        const double slope = 0.25 + 0.50 * amount;
        const double over = excess_db - ratio_thresh_db;
        double eff_over = 0.0;
        if (over >= 1.0) {
          eff_over = over;
        } else if (over > -1.0) {
          eff_over = 0.25 * (over + 1.0) * (over + 1.0);
        }
        const double target_gr_db =
            (lvl_w > 0.0 && eff_over > 0.0)
                ? std::clamp(-eff_over * slope * lvl_w, max_cut_db, 0.0)
                : 0.0;
        const double gr_c = (target_gr_db < chug_cur_gr_db_) ? chug_gr_atk_ : chug_gr_rel_;
        chug_cur_gr_db_ += gr_c * (target_gr_db - chug_cur_gr_db_);
        if (std::abs(chug_cur_gr_db_) < 0.02 && target_gr_db == 0.0) {
          chug_cur_gr_db_ = 0.0;
        }
        if ((i & 15u) == 0u) {
          chug_coeffs_ = (chug_cur_gr_db_ < -0.02)
                             ? BiquadCoeffs::make_peak(sample_rate_, 165.0, 0.95, chug_cur_gr_db_)
                             : BiquadCoeffs::identity();
        }
        if (chug_cur_gr_db_ < -0.02) {
          y_l = chug_state_[0].process(y_l, chug_coeffs_);
          y_r = chug_state_[1].process(y_r, chug_coeffs_);
        }
        min_gr_block = std::min(min_gr_block, chug_cur_gr_db_);
      } else {
        chug_cur_gr_db_ = 0.0;
      }

      // Surgical Fizz Notches (Q = 10.0)
      for (size_t n = 0; n < kNumNotches; ++n) {
        if (notch_on_[n]) {
          y_l = notch_state_[0][n].process(y_l, notch_coeffs_[n]);
          y_r = notch_state_[1][n].process(y_r, notch_coeffs_[n]);
        }
      }

      y_l *= lvl;
      y_r *= lvl;

      out_l[i] = static_cast<float>(raw_l + wet_mix * (sanitize_double(y_l) - raw_l));
      out_r[i] = static_cast<float>(raw_r + wet_mix * (sanitize_double(y_r) - raw_r));
      if (analyzer_on) {
        analyzer_ring_[analyzer_wp & static_cast<uint32_t>(kAnalyzerFftSize - 1u)] =
            (ch_mode == 2) ? (0.5f * (out_l[i] - out_r[i])) : (0.5f * (out_l[i] + out_r[i]));
        ++analyzer_wp;
      }
    }

    if (analyzer_on) {
      analyzer_write_pos_.store(analyzer_wp, std::memory_order_release);
    }
    chug_gr_db_.store(static_cast<float>((chug_amount_pct_ > 0.5) ? min_gr_block : 0.0),
                      std::memory_order_relaxed);

    if (block_moved) {
      bool all_settled = true;
      for (size_t b = 0; b < kNumBands; ++b) {
        if (!band_smoother_[b].settled(band_db_[b]) ||
            !mid_band_smoother_[b].settled(mid_band_db_[b]) ||
            !side_band_smoother_[b].settled(side_band_db_[b])) {
          all_settled = false;
          break;
        }
      }
      for (size_t n = 0; n < kNumNotches; ++n) {
        if (!notch_freq_smoother_[n].settled(notch_freq_hz_[n]) ||
            !notch_cut_smoother_[n].settled(notch_cut_db_[n]) ||
            !notch_q_smoother_[n].settled(notch_q_[n])) {
          all_settled = false;
          break;
        }
      }
      if (all_settled) {
        for (size_t b = 0; b < kNumBands; ++b) {
          update_layer_coeffs(coeffs_, band_on_, b, band_db_[b]);
          update_layer_coeffs(mid_coeffs_, mid_band_on_, b, mid_band_db_[b]);
          update_layer_coeffs(side_coeffs_, side_band_on_, b, side_band_db_[b]);
        }
        for (size_t n = 0; n < kNumNotches; ++n) {
          update_notch_coeffs(n, notch_enabled_[n], notch_freq_hz_[n], notch_cut_db_[n], notch_q_[n]);
        }
        if (listen_idx >= 0) {
          update_listen_coeffs();
        }
      }
    }
  }

 private:
  void push_analyzer_block(const float* l, const float* r, uint32_t nframes) noexcept {
    if (!analyzer_enabled_.load(std::memory_order_relaxed) || !l || !r || nframes == 0u) {
      return;
    }
    uint32_t wp = analyzer_write_pos_.load(std::memory_order_relaxed);
    for (uint32_t i = 0; i < nframes; ++i) {
      analyzer_ring_[wp & static_cast<uint32_t>(kAnalyzerFftSize - 1u)] =
          0.5f * (l[i] + r[i]);
      ++wp;
    }
    analyzer_write_pos_.store(wp, std::memory_order_release);
  }
  void update_layer_coeffs(std::array<BiquadCoeffs, kNumBands>& out_coeffs,
                           std::array<bool, kNumBands>& out_on,
                           size_t b,
                           double gain_db) noexcept {
    out_on[b] = std::abs(gain_db) > 0.02;
    if (!out_on[b]) {
      out_coeffs[b] = BiquadCoeffs::identity();
      return;
    }
    if (b == 0) {
      out_coeffs[b] = BiquadCoeffs::make_lowshelf(sample_rate_, kBandFreqsHz[0], 0.7071, gain_db);
    } else if (b == kNumBands - 1) {
      out_coeffs[b] = BiquadCoeffs::make_highshelf(sample_rate_, kBandFreqsHz[b], 0.7071, gain_db);
    } else {
      out_coeffs[b] = BiquadCoeffs::make_peak(sample_rate_, kBandFreqsHz[b], 1.0, gain_db);
    }
  }

  void update_notch_coeffs(size_t n, bool enabled, double freq_hz, double cut_db,
                           double q) noexcept {
    notch_on_[n] = enabled && (cut_db < -0.02);
    if (!notch_on_[n]) {
      notch_coeffs_[n] = BiquadCoeffs::identity();
      return;
    }
    notch_coeffs_[n] = BiquadCoeffs::make_peak(sample_rate_, std::clamp(freq_hz, 1200.0, 10000.0),
                                               std::clamp(q, 2.5, 18.0),
                                               std::clamp(cut_db, -12.0, 0.0));
  }

  void update_listen_coeffs(double freq_hz_override = -1.0, double q_override = -1.0) noexcept {
    if (listening_notch_ >= 0 && listening_notch_ < static_cast<int>(kNumNotches)) {
      const size_t idx = static_cast<size_t>(listening_notch_);
      const double freq = (freq_hz_override > 0.0) ? freq_hz_override : notch_freq_hz_[idx];
      const double q = (q_override > 0.0) ? q_override : notch_q_[idx];
      listen_coeffs_ = BiquadCoeffs::make_bandpass(
          sample_rate_, std::clamp(freq, 1200.0, 10000.0), std::clamp(q, 2.5, 18.0));
    } else {
      listen_coeffs_ = BiquadCoeffs::identity();
    }
  }

  double sample_rate_ = 48000.0;
  bool enabled_ = false;
  bool post_fx_ = false;
  int channel_mode_ = 0;
  double level_db_ = 0.0;
  std::array<double, kNumBands> band_db_{};
  std::array<bool, kNumBands> band_on_{};
  std::array<BiquadCoeffs, kNumBands> coeffs_{};
  std::array<std::array<BiquadState, kNumBands>, 2> state_{};

  std::array<double, kNumBands> mid_band_db_{};
  std::array<bool, kNumBands> mid_band_on_{};
  std::array<BiquadCoeffs, kNumBands> mid_coeffs_{};
  std::array<BiquadState, kNumBands> mid_state_{};

  std::array<double, kNumBands> side_band_db_{};
  std::array<bool, kNumBands> side_band_on_{};
  std::array<BiquadCoeffs, kNumBands> side_coeffs_{};
  std::array<BiquadState, kNumBands> side_state_{};

  double chug_amount_pct_ = 0.0;  // 0.0 = Off, 0..100% continuous
  BiquadCoeffs chug_sc_lo_coeffs_{};
  BiquadCoeffs chug_sc_ref_coeffs_{};
  BiquadCoeffs chug_coeffs_{};
  BiquadState chug_sc_lo_state_{};
  BiquadState chug_sc_ref_state_{};
  std::array<BiquadState, 2> chug_state_{};
  double chug_env_atk_ = 0.01;
  double chug_env_rel_ = 0.001;
  double chug_gr_atk_ = 0.01;
  double chug_gr_rel_ = 0.001;
  double chug_lo_env_ = 0.0;
  double chug_ref_env_ = 0.0;
  double chug_cur_gr_db_ = 0.0;
  std::atomic<float> chug_gr_db_{0.0f};

  std::array<bool, kNumNotches> notch_enabled_{true, true, true};
  std::array<double, kNumNotches> notch_freq_hz_{2800.0, 3950.0, 5800.0};
  std::array<double, kNumNotches> notch_cut_db_{0.0, 0.0, 0.0};
  std::array<double, kNumNotches> notch_q_{10.0, 10.0, 10.0};
  std::array<bool, kNumNotches> notch_on_{false, false, false};
  std::array<BiquadCoeffs, kNumNotches> notch_coeffs_{};
  std::array<std::array<BiquadState, kNumNotches>, 2> notch_state_{};

  int listening_notch_ = -1;
  BiquadCoeffs listen_coeffs_{};
  std::array<BiquadState, 2> listen_state_{};

  std::atomic<bool> analyzer_enabled_{false};
  std::atomic<uint32_t> analyzer_write_pos_{0};
  std::array<float, kAnalyzerFftSize> analyzer_ring_{};

  OnePoleSmoother mix_smoother_;
  OnePoleSmoother level_smoother_;
  std::array<OnePoleSmoother, kNumBands> band_smoother_{};
  std::array<OnePoleSmoother, kNumBands> mid_band_smoother_{};
  std::array<OnePoleSmoother, kNumBands> side_band_smoother_{};
  std::array<OnePoleSmoother, kNumNotches> notch_freq_smoother_{};
  std::array<OnePoleSmoother, kNumNotches> notch_cut_smoother_{};
  std::array<OnePoleSmoother, kNumNotches> notch_q_smoother_{};
};

}  // namespace rt_amp::dsp
