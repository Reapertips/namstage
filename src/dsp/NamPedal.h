#pragma once

#include "dsp/Biquad.h"
#include "dsp/NamSlot.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <filesystem>

namespace rt_amp::dsp {

// Zero-allocation all-terrain standalone neural pedal slot (17th module: NAM Pedal):
// Load any user .nam capture (compressor, overdrive, fuzz, preamp, EQ) and sculpt
// it with Input (-18..+18 dB), Bass (-6..+6 dB @ 120 Hz), Treble (-6..+6 dB @ 2.8 kHz),
// parallel latency-aligned Mix (0..100%), Level (-18..+18 dB), Norm toggle (calibrated
// level matching on/off), and Phase toggle (wet polarity invert before Mix).
class NamPedal {
 public:
  static constexpr uint32_t kChunkSize = 256;
  static constexpr size_t kDryRingCap = 256;
  static constexpr size_t kDryRingMask = kDryRingCap - 1u;

  void prepare(double sample_rate) noexcept {
    sample_rate_ = std::max(8000.0, sample_rate);
    enable_smoother_.set_tau(0.006, sample_rate_);
    input_smoother_.set_tau(0.006, sample_rate_);
    bass_smoother_.set_tau(0.008, sample_rate_);
    treble_smoother_.set_tau(0.008, sample_rate_);
    mix_smoother_.set_tau(0.008, sample_rate_);
    level_smoother_.set_tau(0.006, sample_rate_);

    dc_in_l_.set_cutoff(sample_rate_, 20.0);
    dc_in_r_.set_cutoff(sample_rate_, 20.0);
    dc_out_l_.set_cutoff(sample_rate_, 20.0);
    dc_out_r_.set_cutoff(sample_rate_, 20.0);

    slot_.prepare(sample_rate_);
    update_bass_coeffs(bass_db_);
    update_treble_coeffs(treble_db_);
    snap_targets();
    reset();
  }

  void set_enabled(bool enabled) noexcept { enabled_ = enabled; }
  void set_input_db(double db) noexcept { input_db_ = std::clamp(db, -18.0, 18.0); }
  void set_bass_db(double db) noexcept { bass_db_ = std::clamp(db, -6.0, 6.0); }
  void set_treble_db(double db) noexcept { treble_db_ = std::clamp(db, -6.0, 6.0); }
  void set_tone_pct(double pct) noexcept { set_treble_db((std::clamp(pct, 0.0, 100.0) * 0.01 - 0.5) * 9.0); }
  void set_mix_pct(double pct) noexcept { mix_pct_ = std::clamp(pct, 0.0, 100.0); }
  void set_level_db(double db) noexcept { level_db_ = std::clamp(db, -18.0, 18.0); }
  void set_normalize(bool enabled) noexcept { slot_.set_normalize_enabled(enabled); }
  void set_phase_invert(bool invert) noexcept { phase_invert_ = invert; }

  bool load_custom_nam(const std::filesystem::path& path) { return slot_.load_from_file(path); }
  void clear_custom_nam() { slot_.clear(); }
  bool has_custom_nam() const noexcept { return slot_.has_model(); }
  bool is_active_nam_a2() const noexcept { return slot_.is_active_model_a2(); }
  NamFormat active_nam_format() const noexcept { return slot_.active_model_format(); }

  void commit_pending_immediately() noexcept { slot_.commit_pending_immediately(); }
  void promote_pending_rt_instant() noexcept { slot_.promote_pending_rt_instant(); }
  uint32_t latency_samples() const noexcept { return enabled_ ? slot_.latency_samples() : 0u; }

  void snap_targets() noexcept {
    enable_smoother_.snap(enabled_ ? 1.0 : 0.0);
    input_smoother_.snap(db_to_linear(input_db_));
    bass_smoother_.snap(bass_db_);
    treble_smoother_.snap(treble_db_);
    mix_smoother_.snap(mix_pct_ * 0.01);
    level_smoother_.snap(db_to_linear(level_db_));
    update_bass_coeffs(bass_db_);
    update_treble_coeffs(treble_db_);
  }

  void reset() noexcept {
    dc_in_l_.reset();
    dc_in_r_.reset();
    dc_out_l_.reset();
    dc_out_r_.reset();
    bass_l_.reset();
    bass_r_.reset();
    treble_l_.reset();
    treble_r_.reset();
    dry_ring_l_.fill(0.0);
    dry_ring_r_.fill(0.0);
    dry_w_ = 0;
    slot_.reset();
    cleared_on_bypass_ = false;
  }

  void process(const float* in_l,
               const float* in_r,
               float* out_l,
               float* out_r,
               uint32_t nframes) noexcept {
    slot_.poll_pending_rt();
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

    uint32_t offset = 0;
    while (offset < nframes) {
      const uint32_t chunk = std::min(kChunkSize, nframes - offset);
      process_chunk(in_l + offset, in_r + offset, out_l + offset, out_r + offset, chunk);
      offset += chunk;
    }
  }

 private:
  void process_chunk(const float* in_l,
                     const float* in_r,
                     float* out_l,
                     float* out_r,
                     uint32_t chunk) noexcept {
    const double target_en = enabled_ ? 1.0 : 0.0;
    const double target_in = db_to_linear(input_db_);
    const double target_bass = bass_db_;
    const double target_treble = treble_db_;
    const double target_mix = mix_pct_ * 0.01;
    const double target_lvl = db_to_linear(level_db_);
    const bool has_model = slot_.has_model();
    const uint32_t lat = std::min<uint32_t>(slot_.latency_samples(), static_cast<uint32_t>(kDryRingMask));
    const double pol = phase_invert_ ? -1.0 : 1.0;

    for (uint32_t i = 0; i < chunk; ++i) {
      const double in_g = input_smoother_.next(target_in);
      const double b_db = bass_smoother_.next(target_bass);
      const double t_db = treble_smoother_.next(target_treble);
      mix_cur_[i] = mix_smoother_.next(target_mix);
      lvl_cur_[i] = level_smoother_.next(target_lvl);
      if ((i & 15u) == 0u) {
        update_bass_coeffs(b_db);
        update_treble_coeffs(t_db);
      }
      const float sl = sanitize_sample(in_l[i]);
      const float sr = sanitize_sample(in_r[i]);
      raw_l_[i] = sl;
      raw_r_[i] = sr;
      dry_ring_l_[dry_w_] = static_cast<double>(sl);
      dry_ring_r_[dry_w_] = static_cast<double>(sr);
      const size_t dr_idx = (dry_w_ - lat) & kDryRingMask;
      dry_del_l_[i] = dry_ring_l_[dr_idx];
      dry_del_r_[i] = dry_ring_r_[dr_idx];
      dry_w_ = (dry_w_ + 1u) & kDryRingMask;

      if (has_model) {
        nam_in_l_[i] = static_cast<float>(dc_in_l_.process(static_cast<double>(sl)) * in_g);
        nam_in_r_[i] = static_cast<float>(dc_in_r_.process(static_cast<double>(sr)) * in_g);
      } else {
        wet_l_[i] = static_cast<float>(static_cast<double>(sl) * in_g);
        wet_r_[i] = static_cast<float>(static_cast<double>(sr) * in_g);
      }
    }

    if (has_model) {
      slot_.process(nam_in_l_.data(), nam_in_r_.data(), wet_l_.data(), wet_r_.data(), chunk);
    }

    for (uint32_t i = 0; i < chunk; ++i) {
      const double en = enable_smoother_.next(target_en);
      double yl = static_cast<double>(wet_l_[i]);
      double yr = static_cast<double>(wet_r_[i]);
      if (bass_active_) {
        yl = bass_l_.process(yl, bass_c_);
        yr = bass_r_.process(yr, bass_c_);
      }
      if (treble_active_) {
        yl = treble_l_.process(yl, treble_c_);
        yr = treble_r_.process(yr, treble_c_);
      }
      if (has_model) {
        yl = dc_out_l_.process(yl);
        yr = dc_out_r_.process(yr);
      }
      yl *= lvl_cur_[i] * pol;
      yr *= lvl_cur_[i] * pol;

      const double rl = static_cast<double>(raw_l_[i]);
      const double rr = static_cast<double>(raw_r_[i]);
      const double dl = dry_del_l_[i];
      const double dr = dry_del_r_[i];
      const double par_l = dl + mix_cur_[i] * (yl - dl);
      const double par_r = dr + mix_cur_[i] * (yr - dr);
      const double base_l = rl + en * (dl - rl);
      const double base_r = rr + en * (dr - rr);
      out_l[i] = static_cast<float>(base_l + en * (par_l - base_l));
      out_r[i] = static_cast<float>(base_r + en * (par_r - base_r));
    }
  }

  void update_bass_coeffs(double db) noexcept {
    bass_active_ = std::abs(db) > 0.02;
    if (bass_active_) {
      bass_c_ = BiquadCoeffs::make_lowshelf(sample_rate_, 120.0, 0.7071, std::clamp(db, -6.0, 6.0));
    }
  }

  void update_treble_coeffs(double db) noexcept {
    treble_active_ = std::abs(db) > 0.02;
    if (treble_active_) {
      treble_c_ = BiquadCoeffs::make_highshelf(sample_rate_, 2800.0, 0.7071, std::clamp(db, -6.0, 6.0));
    }
  }

  double sample_rate_ = 48000.0;
  bool enabled_ = false;
  double input_db_ = 0.0;
  double bass_db_ = 0.0;
  double treble_db_ = 0.0;
  double mix_pct_ = 100.0;
  double level_db_ = 0.0;
  bool phase_invert_ = false;

  OnePoleSmoother enable_smoother_;
  OnePoleSmoother input_smoother_;
  OnePoleSmoother bass_smoother_;
  OnePoleSmoother treble_smoother_;
  OnePoleSmoother mix_smoother_;
  OnePoleSmoother level_smoother_;

  TptHpf1 dc_in_l_{};
  TptHpf1 dc_in_r_{};
  TptHpf1 dc_out_l_{};
  TptHpf1 dc_out_r_{};
  bool bass_active_ = false;
  bool treble_active_ = false;
  BiquadCoeffs bass_c_{};
  BiquadState bass_l_{};
  BiquadState bass_r_{};
  BiquadCoeffs treble_c_{};
  BiquadState treble_l_{};
  BiquadState treble_r_{};

  NamSlot slot_;
  std::array<double, kDryRingCap> dry_ring_l_{};
  std::array<double, kDryRingCap> dry_ring_r_{};
  size_t dry_w_ = 0;
  std::array<float, kChunkSize> raw_l_{};
  std::array<float, kChunkSize> raw_r_{};
  std::array<double, kChunkSize> dry_del_l_{};
  std::array<double, kChunkSize> dry_del_r_{};
  std::array<float, kChunkSize> nam_in_l_{};
  std::array<float, kChunkSize> nam_in_r_{};
  std::array<float, kChunkSize> wet_l_{};
  std::array<float, kChunkSize> wet_r_{};
  std::array<double, kChunkSize> mix_cur_{};
  std::array<double, kChunkSize> lvl_cur_{};
  bool cleared_on_bypass_ = false;
};

}  // namespace rt_amp::dsp
