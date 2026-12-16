#pragma once

#include "dsp/Biquad.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <vector>

namespace rt_amp::dsp {

// Zero-allocation guitar octaver & micropitch doubler:
// 0 = Poly (Adaptive 2048/4096-pt STFT Time-Stretch + Exact Resampling with
//           Laroche-Dolson Peak Continuity & Identity Phase Locking + transient reset;
//           0-sample dry latency, consistent ~23.4 Hz/bin resolution at 44.1..96 kHz)
// 1 = Mono (Sample-rate-adaptive decimated YIN fundamental tracker (~22-24 kHz internal)
//           tracking cleanly down to 48 Hz / Drop B / E2 at 44.1..192 kHz + warm analog
//           OC-2 Sub -1 & Oct +1 oscillators with DC blocking)
// 2 = Detune (tight Eventide-style +/- cents micropitch stereo doubler)
class Octaver {
 public:
  static constexpr size_t kYinCap = 2048;
  static constexpr size_t kYinMask = kYinCap - 1u;
  static constexpr size_t kYinWin = 384;  // ~16 ms @ 22-24 kHz decimated

  void prepare(double sample_rate) {
    sample_rate_ = std::max(8000.0, sample_rate);
    const size_t min_smp = static_cast<size_t>(std::ceil(0.085 * sample_rate_)) + 32u;
    size_t cap = 2048u;
    while (cap < min_smp) {
      cap <<= 1u;
    }
    buf_l_.assign(cap, 0.0);
    buf_r_.assign(cap, 0.0);
    mask_ = cap - 1u;
    max_delay_smp_ = static_cast<double>(cap - 8u);
    det_win_ = std::clamp(std::round(0.038 * sample_rate_), 256.0, max_delay_smp_ * 0.45);

    // Adaptive FFT size keeps ~23.4 Hz/bin resolution at both 44.1/48 kHz and 88.2/96+ kHz
    fft_stages_ = (sample_rate_ > 64000.0) ? 12u : 11u;
    fft_size_ = size_t(1) << fft_stages_;
    fft_mask_ = fft_size_ - 1u;
    half_ = fft_size_ / 2u;
    bins_ = half_ + 1u;
    ana_hop_ = fft_size_ / 8u;      // 8x analysis overlap
    syn_hop_sub_ = fft_size_ / 16u; // read at 0.5x -> -12 st
    syn_hop_oct_ = fft_size_ / 4u;  // read at 2.0x -> +12 st
    ola_cap_ = fft_size_ * 2u;
    ola_mask_ = ola_cap_ - 1u;

    hann_.assign(fft_size_, 0.0);
    omega_bin_.assign(bins_, 0.0);
    bit_rev_.assign(fft_size_, 0u);
    stage_cos_.assign(fft_stages_, 0.0);
    stage_sin_.assign(fft_stages_, 0.0);

    for (size_t i = 0; i < fft_size_; ++i) {
      hann_[i] =
          0.5 * (1.0 - std::cos(kTwoPi * static_cast<double>(i) / static_cast<double>(fft_size_)));
    }
    for (size_t k = 0; k < bins_; ++k) {
      omega_bin_[k] = kTwoPi * static_cast<double>(k) * static_cast<double>(ana_hop_) /
                      static_cast<double>(fft_size_);
    }
    size_t bit_j = 0;
    bit_rev_[0] = 0;
    for (size_t i = 1; i < fft_size_; ++i) {
      size_t b = fft_size_ >> 1u;
      while (bit_j & b) {
        bit_j ^= b;
        b >>= 1u;
      }
      bit_j ^= b;
      bit_rev_[i] = static_cast<uint16_t>(bit_j);
    }
    for (size_t stage = 0; stage < fft_stages_; ++stage) {
      const size_t len = size_t(1) << (stage + 1u);
      const double ang = kTwoPi / static_cast<double>(len);
      stage_cos_[stage] = std::cos(ang);
      stage_sin_[stage] = std::sin(ang);
    }

    pv_[0].allocate(fft_size_, bins_, ola_cap_);
    pv_[1].allocate(fft_size_, bins_, ola_cap_);

    // Pre-allocated scratch buffers (zero heap allocation on audio thread)
    wk_re_.assign(fft_size_, 0.0);
    wk_im_.assign(fft_size_, 0.0);
    wk_syn_re_.assign(fft_size_, 0.0);
    wk_syn_im_.assign(fft_size_, 0.0);
    wk_mag_.assign(bins_, 0.0);
    wk_ana_ph_.assign(bins_, 0.0);
    wk_inst_inc_.assign(bins_, 0.0);
    wk_is_peak_.assign(bins_, 0u);
    wk_owner_.assign(bins_, 0u);
    wk_new_sub_.assign(bins_, 0.0);
    wk_new_oct_.assign(bins_, 0.0);

    enable_smoother_.set_tau(0.008, sample_rate_);
    dry_smoother_.set_tau(0.008, sample_rate_);
    sub_smoother_.set_tau(0.008, sample_rate_);
    oct_smoother_.set_tau(0.008, sample_rate_);
    tone_smoother_.set_tau(0.012, sample_rate_);
    mix_smoother_.set_tau(0.008, sample_rate_);

    // Mono YIN pre-conditioning & smooth voice filters (extended to 36 Hz for Drop A / 8-string)
    mono_pre_hp_c_ = BiquadCoeffs::make_hp2(sample_rate_, 36.0, 0.7071);
    mono_pre_lp_c_ = BiquadCoeffs::make_lp2(sample_rate_, 1050.0, 0.7071);
    mono_sub_lp_c_ = BiquadCoeffs::make_lp2(sample_rate_, 420.0, 0.7071);
    mono_oct_lp_c_ = BiquadCoeffs::make_lp2(sample_rate_, 2600.0, 0.7071);
    mono_dc_l_.set_cutoff(sample_rate_, 22.0);
    mono_dc_r_.set_cutoff(sample_rate_, 22.0);

    mono_env_atk_c_ = 1.0 - std::exp(-1.0 / std::max(1.0, 0.0025 * sample_rate_));
    mono_env_rel_c_ = 1.0 - std::exp(-1.0 / std::max(1.0, 0.060 * sample_rate_));
    mono_freq_slew_c_ = 1.0 - std::exp(-1.0 / std::max(1.0, 0.0032 * sample_rate_));

    // Adaptive decimation keeps YIN internal rate at ~22-24 kHz for 44.1..192 kHz
    yin_decim_ = static_cast<uint8_t>(
        std::clamp(static_cast<int>(std::round(sample_rate_ / 24000.0)), 1, 16));
    if (yin_decim_ < 2u && sample_rate_ >= 40000.0) yin_decim_ = 2u;
    yin_sr_ = sample_rate_ / static_cast<double>(yin_decim_);
    yin_hop_in_ = static_cast<size_t>(std::max(32.0, std::round(0.002 * sample_rate_)));
    yin_tau_min_ = std::max<size_t>(4u, static_cast<size_t>(std::floor(yin_sr_ / 1100.0)));
    yin_tau_max_ = std::min<size_t>(508u,
                                    std::min<size_t>(kYinCap - kYinWin - 8u,
                                                     static_cast<size_t>(std::ceil(yin_sr_ / 48.0))));

    update_tone_coeffs(tone_pct_ * 0.01);
    snap_targets();
    reset();
  }

  void set_enabled(bool enabled) noexcept { enabled_ = enabled; }
  void set_mode(int mode) noexcept { mode_ = std::clamp(mode, 0, 2); }

  // Poly / Mono setters
  void set_dry_pct(double pct) noexcept { dry_pct_ = std::clamp(pct, 0.0, 100.0); }
  void set_sub1_pct(double pct) noexcept { sub1_pct_ = std::clamp(pct, 0.0, 100.0); }
  void set_oct1_pct(double pct) noexcept { oct1_pct_ = std::clamp(pct, 0.0, 100.0); }
  void set_tone_pct(double pct) noexcept { tone_pct_ = std::clamp(pct, 0.0, 100.0); }
  void set_mix_pct(double pct) noexcept { mix_pct_ = std::clamp(pct, 0.0, 100.0); }

  // Direct Detune mode helpers (alias cleanly to params 0..3 when mode_ == 2)
  void set_detune_cents(double cents) noexcept { detune_cents_ = std::clamp(cents, 0.0, 30.0); }
  void set_detune_spread_pct(double pct) noexcept {
    detune_spread_pct_ = std::clamp(pct, 0.0, 100.0);
  }

  // Zero monitoring latency on dry guitar; octave voices bloom smoothly behind attack
  uint32_t latency_samples() const noexcept { return 0u; }

  void snap_targets() noexcept {
    enable_smoother_.snap(enabled_ ? 1.0 : 0.0);
    if (mode_ == 2) {
      dry_smoother_.snap(detune_cents_);
      sub_smoother_.snap(detune_spread_pct_ * 0.01);
      oct_smoother_.snap(0.0);
      mix_smoother_.snap(mix_pct_ * 0.01);
    } else {
      dry_smoother_.snap(dry_pct_ * 0.01);
      sub_smoother_.snap(sub1_pct_ * 0.01);
      oct_smoother_.snap(oct1_pct_ * 0.01);
      mix_smoother_.snap(1.0);
    }
    tone_smoother_.snap(tone_pct_ * 0.01);
    update_tone_coeffs(tone_pct_ * 0.01);
  }

  void reset() noexcept {
    std::fill(buf_l_.begin(), buf_l_.end(), 0.0);
    std::fill(buf_r_.begin(), buf_r_.end(), 0.0);
    w_pos_ = 0;
    ph_det_dn_ = 0.0;
    ph_det_up_ = 0.0;
    tone_lp_l_.reset();
    tone_lp_r_.reset();
    ch_[0].reset();
    ch_[1].reset();
    mono_dc_l_.reset();
    mono_dc_r_.reset();

    pv_[0].reset();
    pv_[1].reset();
    hop_cnt_ = 0;
    cleared_on_bypass_ = false;
  }

  void process(const float* in_l,
               const float* in_r,
               float* out_l,
               float* out_r,
               uint32_t nframes) noexcept {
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

    const double target_p0 = (mode_ == 2) ? detune_cents_ : (dry_pct_ * 0.01);
    const double target_p1 = (mode_ == 2) ? (detune_spread_pct_ * 0.01) : (sub1_pct_ * 0.01);
    const double target_p2 = (mode_ == 2) ? 0.0 : (oct1_pct_ * 0.01);
    const double target_tone = tone_pct_ * 0.01;
    const double target_mix = (mode_ == 2) ? (mix_pct_ * 0.01) : 1.0;
    const bool tone_moving = !tone_smoother_.settled(target_tone);
    const bool cents_moving = (mode_ == 2) && !dry_smoother_.settled(target_p0);
    double cached_down_slope = 0.0;
    double cached_up_slope = 0.0;
    if (mode_ == 2 && !cents_moving) {
      const double cents = std::clamp(target_p0, 0.0, 30.0);
      const double ratio_up = std::pow(2.0, cents / 1200.0);
      const double ratio_dn = 1.0 / ratio_up;
      cached_down_slope = 1.0 - ratio_dn;
      cached_up_slope = ratio_up - 1.0;
    }

    for (uint32_t i = 0; i < nframes; ++i) {
      const double en = enable_smoother_.next(target_en);
      const double p0 = dry_smoother_.next(target_p0);
      const double p1 = sub_smoother_.next(target_p1);
      const double p2 = oct_smoother_.next(target_p2);
      const double tone = tone_smoother_.next(target_tone);
      const double mix = mix_smoother_.next(target_mix);

      if (tone_moving && (i & 15u) == 0u) {
        update_tone_coeffs(tone);
      }

      const double raw_l = static_cast<double>(sanitize_sample(in_l[i]));
      const double raw_r = static_cast<double>(sanitize_sample(in_r[i]));
      buf_l_[w_pos_] = raw_l + kAntiDenorm;
      buf_r_[w_pos_] = raw_r + kAntiDenorm;

      double voice_l = raw_l;
      double voice_r = raw_r;

      if (mode_ == 0) {
        // Polyphonic adaptive STFT Time-Stretch + Resampling with Peak Continuity & IPL
        pv_[0].in_ring[pv_[0].in_w] = raw_l;
        pv_[1].in_ring[pv_[1].in_w] = raw_r;

        // Sub -1: Hermite read at 0.5x rate from 0.5x time-stretched OLA buffer
        const double sub_l = read_ola_hermite(pv_[0].ola_sub, pv_[0].sub_r);
        const double sub_r = read_ola_hermite(pv_[1].ola_sub, pv_[1].sub_r);
        pv_[0].sub_r += 0.5;
        pv_[1].sub_r += 0.5;
        const double ola_cap_d = static_cast<double>(ola_cap_);
        if (pv_[0].sub_r >= ola_cap_d) pv_[0].sub_r -= ola_cap_d;
        if (pv_[1].sub_r >= ola_cap_d) pv_[1].sub_r -= ola_cap_d;

        // Oct +1: Exact 2.0x read from 2.0x time-stretched bandlimited (< fs/4) OLA buffer
        const size_t oct_idx0 = pv_[0].oct_r & ola_mask_;
        const size_t oct_idx1 = pv_[1].oct_r & ola_mask_;
        const double oct_l = pv_[0].ola_oct[oct_idx0];
        const double oct_r = pv_[1].ola_oct[oct_idx1];
        pv_[0].oct_r = (pv_[0].oct_r + 2u) & ola_mask_;
        pv_[1].oct_r = (pv_[1].oct_r + 2u) & ola_mask_;

        pv_[0].in_w = (pv_[0].in_w + 1u) & fft_mask_;
        pv_[1].in_w = (pv_[1].in_w + 1u) & fft_mask_;
        ++hop_cnt_;
        if (hop_cnt_ >= ana_hop_) {
          hop_cnt_ = 0;
          process_pv_frame(pv_[0]);
          if (std::abs(raw_l - raw_r) > 1.0e-7 || !pv_stereo_synced(pv_[0], pv_[1])) {
            process_pv_frame(pv_[1]);
          } else {
            pv_[1].copy_ola_from(pv_[0]);
          }
        }

        const double wet_l = tone_lp_l_.process(p1 * sub_l + p2 * oct_l, tone_lp_c_);
        const double wet_r = tone_lp_r_.process(p1 * sub_r + p2 * oct_r, tone_lp_c_);
        voice_l = p0 * raw_l + wet_l;
        voice_r = p0 * raw_r + wet_r;
        out_l[i] = static_cast<float>(raw_l + en * (voice_l - raw_l));
        out_r[i] = static_cast<float>(raw_r + en * (voice_r - raw_r));
      } else if (mode_ == 1) {
        // Mono YIN fundamental pitch tracker + warm analog OC-2 Sub -1 & Oct +1 oscillators
        const auto [sub_l, oct_l] = process_mono(ch_[0], raw_l);
        double sub_r = sub_l;
        double oct_r = oct_l;
        if (std::abs(raw_l - raw_r) > 1.0e-7 || !ch_[0].synced(ch_[1])) {
          const auto rr = process_mono(ch_[1], raw_r);
          sub_r = rr.first;
          oct_r = rr.second;
        } else {
          ch_[1].copy_tracking_from(ch_[0]);
        }
        const double wet_l = mono_dc_l_.process(tone_lp_l_.process(p1 * sub_l + p2 * oct_l, tone_lp_c_));
        const double wet_r = mono_dc_r_.process(tone_lp_r_.process(p1 * sub_r + p2 * oct_r, tone_lp_c_));
        voice_l = p0 * raw_l + wet_l;
        voice_r = p0 * raw_r + wet_r;
        out_l[i] = static_cast<float>(raw_l + en * (voice_l - raw_l));
        out_r[i] = static_cast<float>(raw_r + en * (voice_r - raw_r));
      } else {
        // Detune: tight Eventide-style +/- Cents micropitch stereo doubler
        double down_slope = cached_down_slope;
        double up_slope = cached_up_slope;
        if (cents_moving) {
          const double cents = std::clamp(p0, 0.0, 30.0);
          const double ratio_up = std::pow(2.0, cents / 1200.0);
          const double ratio_dn = 1.0 / ratio_up;
          down_slope = 1.0 - ratio_dn;
          up_slope = ratio_up - 1.0;
        }

        // Tighter 5 ms / 9 ms base offsets eliminate slapback feel
        const double base_dn = 0.005 * sample_rate_;
        const double base_up = 0.009 * sample_rate_;
        double dl_acc = 0.0, dr_acc = 0.0;
        double ul_acc = 0.0, ur_acc = 0.0;
        for (int k = 0; k < 4; ++k) {
          const double off = 0.25 * static_cast<double>(k);
          double pd = ph_det_dn_ + off;
          if (pd >= 1.0) pd -= 1.0;
          double pu = ph_det_up_ + off;
          if (pu >= 1.0) pu -= 1.0;
          const double wd = 0.5 - 0.5 * std::cos(kTwoPi * pd);
          const double wu = 0.5 - 0.5 * std::cos(kTwoPi * pu);
          const double d_down = base_dn + pd * det_win_;
          const double d_up = base_up + (1.0 - pu) * det_win_;
          dl_acc += wd * read_frac(buf_l_, d_down);
          dr_acc += wd * read_frac(buf_r_, d_down);
          ul_acc += wu * read_frac(buf_l_, d_up);
          ur_acc += wu * read_frac(buf_r_, d_up);
        }
        dl_acc *= 0.5;
        dr_acc *= 0.5;
        ul_acc *= 0.5;
        ur_acc *= 0.5;

        ph_det_dn_ += down_slope / det_win_;
        if (ph_det_dn_ >= 1.0) ph_det_dn_ -= 1.0;
        ph_det_up_ += up_slope / det_win_;
        if (ph_det_up_ >= 1.0) ph_det_up_ -= 1.0;

        const double spread = std::clamp(p1, 0.0, 1.0);
        const double mono_w = 0.5 * (dl_acc + ul_acc);
        const double mono_wr = 0.5 * (dr_acc + ur_acc);
        double wet_l = mono_w + spread * (dl_acc - mono_w);
        double wet_r = mono_wr + spread * (ur_acc - mono_wr);
        wet_l = tone_lp_l_.process(wet_l, tone_lp_c_);
        wet_r = tone_lp_r_.process(wet_r, tone_lp_c_);

        out_l[i] = static_cast<float>(raw_l + (en * mix) * (wet_l - raw_l));
        out_r[i] = static_cast<float>(raw_r + (en * mix) * (wet_r - raw_r));
      }

      w_pos_ = (w_pos_ + 1u) & mask_;
    }
    if (tone_moving && tone_smoother_.settled(target_tone)) {
      update_tone_coeffs(target_tone);
    }
  }

 private:
  struct PvChannel {
    std::vector<double> in_ring;
    std::vector<double> ola_sub;
    std::vector<double> ola_oct;
    std::vector<double> prev_ana_ph;
    std::vector<double> prev_mag;
    std::vector<double> syn_ph_sub;
    std::vector<double> syn_ph_oct;
    std::vector<uint8_t> prev_is_peak;
    size_t in_w = 0;
    size_t sub_w = 0;
    size_t oct_w = 0;
    double sub_r = 0.0;
    size_t oct_r = 0;
    double prev_flux_tot = 0.0;
    uint8_t transient_holdoff = 0;

    void allocate(size_t fft_size, size_t bins, size_t ola_cap) {
      in_ring.assign(fft_size, 0.0);
      ola_sub.assign(ola_cap, 0.0);
      ola_oct.assign(ola_cap, 0.0);
      prev_ana_ph.assign(bins, 0.0);
      prev_mag.assign(bins, 0.0);
      syn_ph_sub.assign(bins, 0.0);
      syn_ph_oct.assign(bins, 0.0);
      prev_is_peak.assign(bins, 0u);
    }

    void reset() noexcept {
      std::fill(in_ring.begin(), in_ring.end(), 0.0);
      std::fill(ola_sub.begin(), ola_sub.end(), 0.0);
      std::fill(ola_oct.begin(), ola_oct.end(), 0.0);
      std::fill(prev_ana_ph.begin(), prev_ana_ph.end(), 0.0);
      std::fill(prev_mag.begin(), prev_mag.end(), 0.0);
      std::fill(syn_ph_sub.begin(), syn_ph_sub.end(), 0.0);
      std::fill(syn_ph_oct.begin(), syn_ph_oct.end(), 0.0);
      std::fill(prev_is_peak.begin(), prev_is_peak.end(), 0u);
      in_w = 0;
      sub_w = 0;
      oct_w = 0;
      sub_r = 0.0;
      oct_r = 0;
      prev_flux_tot = 0.0;
      transient_holdoff = 0;
    }

    void copy_ola_from(const PvChannel& src) noexcept {
      std::copy(src.ola_sub.begin(), src.ola_sub.end(), ola_sub.begin());
      std::copy(src.ola_oct.begin(), src.ola_oct.end(), ola_oct.begin());
      std::copy(src.prev_ana_ph.begin(), src.prev_ana_ph.end(), prev_ana_ph.begin());
      std::copy(src.prev_mag.begin(), src.prev_mag.end(), prev_mag.begin());
      std::copy(src.syn_ph_sub.begin(), src.syn_ph_sub.end(), syn_ph_sub.begin());
      std::copy(src.syn_ph_oct.begin(), src.syn_ph_oct.end(), syn_ph_oct.begin());
      std::copy(src.prev_is_peak.begin(), src.prev_is_peak.end(), prev_is_peak.begin());
      sub_w = src.sub_w;
      oct_w = src.oct_w;
      sub_r = src.sub_r;
      oct_r = src.oct_r;
      prev_flux_tot = src.prev_flux_tot;
      transient_holdoff = src.transient_holdoff;
    }
  };

  bool pv_stereo_synced(const PvChannel& a, const PvChannel& b) const noexcept {
    for (size_t i = 0; i < fft_size_; i += 64) {
      if (std::abs(a.in_ring[i] - b.in_ring[i]) > 1.0e-7) return false;
    }
    return true;
  }

  static double wrap_pi(double x) noexcept {
    x = std::fmod(x + kPi, kTwoPi);
    if (x < 0.0) x += kTwoPi;
    return x - kPi;
  }

  double read_ola_hermite(const std::vector<double>& buf, double pos) const noexcept {
    const double fl = std::floor(pos);
    const double t = pos - fl;
    const int64_t b = static_cast<int64_t>(fl);
    return hermite4(buf[static_cast<size_t>(b - 1) & ola_mask_],
                    buf[static_cast<size_t>(b) & ola_mask_],
                    buf[static_cast<size_t>(b + 1) & ola_mask_],
                    buf[static_cast<size_t>(b + 2) & ola_mask_], t);
  }

  // Zero-alloc radix-2 Cooley-Tukey FFT on pre-allocated vectors
  void fft_exec(std::vector<double>& re,
                std::vector<double>& im,
                bool inverse) const noexcept {
    for (size_t i = 0; i < fft_size_; ++i) {
      const size_t j = bit_rev_[i];
      if (i < j) {
        std::swap(re[i], re[j]);
        std::swap(im[i], im[j]);
      }
    }
    for (size_t stage = 0; stage < fft_stages_; ++stage) {
      const size_t half = size_t(1) << stage;
      const size_t step = half << 1u;
      const double w_step_re = stage_cos_[stage];
      const double w_step_im = inverse ? stage_sin_[stage] : -stage_sin_[stage];
      for (size_t group = 0; group < fft_size_; group += step) {
        double w_re = 1.0;
        double w_im = 0.0;
        for (size_t k = 0; k < half; ++k) {
          const size_t e = group + k;
          const size_t o = e + half;
          const double t_re = w_re * re[o] - w_im * im[o];
          const double t_im = w_re * im[o] + w_im * re[o];
          re[o] = re[e] - t_re;
          im[o] = im[e] - t_im;
          re[e] += t_re;
          im[e] += t_im;
          const double next_re = w_re * w_step_re - w_im * w_step_im;
          w_im = w_re * w_step_im + w_im * w_step_re;
          w_re = next_re;
        }
      }
    }
    if (inverse) {
      const double inv_n = 1.0 / static_cast<double>(fft_size_);
      for (size_t i = 0; i < fft_size_; ++i) {
        re[i] *= inv_n;
        im[i] *= inv_n;
      }
    }
  }

  void process_pv_frame(PvChannel& ch) noexcept {
    for (size_t n = 0; n < fft_size_; ++n) {
      const size_t idx = (ch.in_w + n) & fft_mask_;
      wk_re_[n] = ch.in_ring[idx] * hann_[n];
      wk_im_[n] = 0.0;
    }
    fft_exec(wk_re_, wk_im_, false);

    double flux_pos = 0.0;
    double flux_tot = 1.0e-9;

    for (size_t k = 0; k < bins_; ++k) {
      const double rk = wk_re_[k];
      const double ik = wk_im_[k];
      const double m = std::sqrt(rk * rk + ik * ik);
      wk_mag_[k] = m;
      const double ph = std::atan2(ik, rk);
      wk_ana_ph_[k] = ph;
      const double dp = wrap_pi(ph - ch.prev_ana_ph[k] - omega_bin_[k]);
      wk_inst_inc_[k] = omega_bin_[k] + dp;
      if (m > ch.prev_mag[k]) {
        flux_pos += (m - ch.prev_mag[k]);
      }
      flux_tot += m;
      ch.prev_ana_ph[k] = ph;
    }

    const bool transient = (ch.prev_flux_tot > 0.05) && (flux_tot > 0.05) &&
                           ((flux_pos / flux_tot) > 0.52) && (ch.transient_holdoff == 0);
    ch.prev_flux_tot = flux_tot;
    ch.transient_holdoff =
        transient ? 3u : (ch.transient_holdoff > 0 ? static_cast<uint8_t>(ch.transient_holdoff - 1u) : 0u);

    // 1. Identify local spectral maxima (2-bin neighborhood keeps low notes crisp)
    std::fill(wk_is_peak_.begin(), wk_is_peak_.end(), 0u);
    for (size_t k = 1; k + 1 < bins_; ++k) {
      const double m = wk_mag_[k];
      if (m > 1.0e-7 && m >= wk_mag_[k - 1] && m >= wk_mag_[k + 1]) {
        const double m_l2 = (k >= 2) ? wk_mag_[k - 2] : 0.0;
        const double m_r2 = (k + 2 < bins_) ? wk_mag_[k + 2] : 0.0;
        if (m >= m_l2 && m >= m_r2) {
          wk_is_peak_[k] = 1u;
        }
      }
    }
    wk_is_peak_[0] = (wk_mag_[0] >= wk_mag_[1]) ? 1u : 0u;
    wk_is_peak_[bins_ - 1u] = (wk_mag_[bins_ - 1u] >= wk_mag_[bins_ - 2u]) ? 1u : 0u;

    // 2. Nearest peak lookup + Laroche-Dolson Peak Continuity & Identity Phase Locking
    uint16_t cur_peak = 0;
    for (size_t k = 0; k < bins_; ++k) {
      if (wk_is_peak_[k]) cur_peak = static_cast<uint16_t>(k);
      wk_owner_[k] = cur_peak;
    }
    uint16_t next_peak = static_cast<uint16_t>(bins_ - 1u);
    for (size_t k = bins_; k-- > 0;) {
      if (wk_is_peak_[k]) next_peak = static_cast<uint16_t>(k);
      if (next_peak > k && wk_owner_[k] <= k) {
        const size_t dl = k - wk_owner_[k];
        const size_t dr = next_peak - k;
        if (dr < dl) wk_owner_[k] = next_peak;
      }
    }

    constexpr double kAlphaSub = 0.5;
    constexpr double kAlphaOct = 2.0;

    for (size_t p = 0; p < bins_; ++p) {
      if (!wk_is_peak_[p]) continue;
      if (transient) {
        wk_new_sub_[p] = wk_ana_ph_[p];
        wk_new_oct_[p] = wk_ana_ph_[p];
      } else {
        // Peak Continuity: match peak `p` to strongest previous peak in [p-1, p, p+1]
        // so string bends and vibrato propagate phase smoothly across bin boundaries
        size_t src = p;
        if (!ch.prev_is_peak[p]) {
          double best_m = ch.prev_mag[p];
          if (p > 0 && ch.prev_is_peak[p - 1] && ch.prev_mag[p - 1] > best_m * 0.5) {
            src = p - 1;
            best_m = ch.prev_mag[p - 1];
          }
          if (p + 1 < bins_ && ch.prev_is_peak[p + 1] && ch.prev_mag[p + 1] > best_m) {
            src = p + 1;
          }
        }
        wk_new_sub_[p] = wrap_pi(ch.syn_ph_sub[src] + kAlphaSub * wk_inst_inc_[p]);
        wk_new_oct_[p] = wrap_pi(ch.syn_ph_oct[src] + kAlphaOct * wk_inst_inc_[p]);
      }
    }
    for (size_t k = 0; k < bins_; ++k) {
      const size_t p = wk_owner_[k];
      const double d_sub = wrap_pi(wk_new_sub_[p] - wk_ana_ph_[p]);
      const double d_oct = wrap_pi(wk_new_oct_[p] - wk_ana_ph_[p]);
      wk_new_sub_[k] = wrap_pi(wk_ana_ph_[k] + d_sub);
      wk_new_oct_[k] = wrap_pi(wk_ana_ph_[k] + d_oct);
      ch.prev_mag[k] = wk_mag_[k];
      ch.prev_is_peak[k] = wk_is_peak_[k];
    }
    std::copy(wk_new_sub_.begin(), wk_new_sub_.end(), ch.syn_ph_sub.begin());
    std::copy(wk_new_oct_.begin(), wk_new_oct_.end(), ch.syn_ph_oct.begin());

    // 3. Reconstruct Sub -1 (0.5x time-stretched; COLA norm at 16x hann^2 overlap = 6.0)
    wk_syn_re_[0] = wk_mag_[0] * std::cos(wk_new_sub_[0]);
    wk_syn_im_[0] = 0.0;
    for (size_t k = 1; k < half_; ++k) {
      const double ph = wk_new_sub_[k];
      const double rk = wk_mag_[k] * std::cos(ph);
      const double ik = wk_mag_[k] * std::sin(ph);
      wk_syn_re_[k] = rk;
      wk_syn_im_[k] = ik;
      wk_syn_re_[fft_size_ - k] = rk;
      wk_syn_im_[fft_size_ - k] = -ik;
    }
    wk_syn_re_[half_] = wk_mag_[half_] * std::cos(wk_new_sub_[half_]);
    wk_syn_im_[half_] = 0.0;
    fft_exec(wk_syn_re_, wk_syn_im_, true);

    for (size_t n = fft_size_ - syn_hop_sub_; n < fft_size_; ++n) {
      ch.ola_sub[(ch.sub_w + n) & ola_mask_] = 0.0;
    }
    constexpr double kSubScale = 1.0 / 6.0;
    for (size_t n = 0; n < fft_size_; ++n) {
      ch.ola_sub[(ch.sub_w + n) & ola_mask_] += wk_syn_re_[n] * hann_[n] * kSubScale;
    }
    ch.sub_r = static_cast<double>(ch.sub_w);
    ch.sub_w = (ch.sub_w + syn_hop_sub_) & ola_mask_;

    // 4. Reconstruct Oct +1 (2.0x time-stretched, bandlimited < fs/4 so 2.0x read has 0 aliasing;
    //    COLA norm at 4x hann^2 overlap = 1.5)
    std::fill(wk_syn_re_.begin(), wk_syn_re_.end(), 0.0);
    std::fill(wk_syn_im_.begin(), wk_syn_im_.end(), 0.0);
    wk_syn_re_[0] = wk_mag_[0] * std::cos(wk_new_oct_[0]);
    const size_t oct_limit = half_ / 2u;  // fs/4 -> shifts cleanly up to fs/2
    for (size_t k = 1; k < oct_limit; ++k) {
      const double ph = wk_new_oct_[k];
      const double rk = wk_mag_[k] * std::cos(ph);
      const double ik = wk_mag_[k] * std::sin(ph);
      wk_syn_re_[k] = rk;
      wk_syn_im_[k] = ik;
      wk_syn_re_[fft_size_ - k] = rk;
      wk_syn_im_[fft_size_ - k] = -ik;
    }
    fft_exec(wk_syn_re_, wk_syn_im_, true);

    for (size_t n = fft_size_ - syn_hop_oct_; n < fft_size_; ++n) {
      ch.ola_oct[(ch.oct_w + n) & ola_mask_] = 0.0;
    }
    constexpr double kOctScale = 1.0 / 1.5;
    for (size_t n = 0; n < fft_size_; ++n) {
      ch.ola_oct[(ch.oct_w + n) & ola_mask_] += wk_syn_re_[n] * hann_[n] * kOctScale;
    }
    ch.oct_r = ch.oct_w;
    ch.oct_w = (ch.oct_w + syn_hop_oct_) & ola_mask_;
  }

  struct MonoState {
    BiquadState pre_hp{};
    BiquadState pre_lp{};
    BiquadState sub_lp{};
    BiquadState oct_lp{};
    std::array<double, kYinCap> ds_ring{};
    size_t ds_w = 0;
    double ds_acc = 0.0;
    uint8_t ds_phase = 0;
    size_t hop_cnt = 0;
    double env = 0.0;
    double slow_env = 0.0;
    double prev_x = 0.0;
    double tracked_freq = 110.0;
    double target_freq = 110.0;
    bool pitch_valid = false;
    bool recent_onset = false;
    uint32_t onset_cooldown = 0;
    double sub_phase = 0.0;
    double oct_phase = 0.0;
    uint8_t oct_jump_confirm = 0;

    void reset() noexcept {
      pre_hp.reset();
      pre_lp.reset();
      sub_lp.reset();
      oct_lp.reset();
      ds_ring.fill(0.0);
      ds_w = 0;
      ds_acc = 0.0;
      ds_phase = 0;
      hop_cnt = 0;
      env = 0.0;
      slow_env = 0.0;
      prev_x = 0.0;
      tracked_freq = 110.0;
      target_freq = 110.0;
      pitch_valid = false;
      recent_onset = false;
      onset_cooldown = 0;
      sub_phase = 0.0;
      oct_phase = 0.0;
      oct_jump_confirm = 0;
    }

    bool synced(const MonoState& o) const noexcept {
      return std::abs(prev_x - o.prev_x) <= 1.0e-7 &&
             std::abs(env - o.env) <= 1.0e-7 &&
             std::abs(tracked_freq - o.tracked_freq) <= 1.0e-5;
    }

    void copy_tracking_from(const MonoState& src) noexcept {
      pre_hp = src.pre_hp;
      pre_lp = src.pre_lp;
      sub_lp = src.sub_lp;
      oct_lp = src.oct_lp;
      ds_ring = src.ds_ring;
      ds_w = src.ds_w;
      ds_acc = src.ds_acc;
      ds_phase = src.ds_phase;
      hop_cnt = src.hop_cnt;
      env = src.env;
      prev_x = src.prev_x;
      tracked_freq = src.tracked_freq;
      target_freq = src.target_freq;
      pitch_valid = src.pitch_valid;
      sub_phase = src.sub_phase;
      oct_phase = src.oct_phase;
      oct_jump_confirm = src.oct_jump_confirm;
    }
  };

  void update_yin_pitch(MonoState& st) const noexcept {
    if (st.env < 6.0e-4) {
      st.pitch_valid = false;
      st.oct_jump_confirm = 0;
      return;
    }

    const size_t end_pos = st.ds_w;
    std::array<double, 512> diff{};
    double running = 0.0;
    diff[0] = 1.0;

    // Step 1: evaluate raw squared differences & cumulative mean normalized difference
    const size_t base_a = (end_pos - kYinWin) & kYinMask;
    for (size_t tau = 1; tau <= yin_tau_max_ && tau < diff.size(); ++tau) {
      double d_sum = 0.0;
      const size_t base_b = (end_pos - kYinWin - tau) & kYinMask;
      for (size_t j = 0; j < kYinWin; ++j) {
        const double v = st.ds_ring[(base_a + j) & kYinMask] - st.ds_ring[(base_b + j) & kYinMask];
        d_sum += v * v;
      }
      running += d_sum;
      diff[tau] = (running > 1.0e-12) ? (d_sum * static_cast<double>(tau) / running) : 1.0;
    }

    // Step 2: first valley below 0.16 threshold avoids 2*period subharmonic errors
    size_t best_tau = 0;
    double best_val = 1.0;
    const size_t limit = std::min(yin_tau_max_, diff.size() - 2u);
    for (size_t tau = yin_tau_min_; tau < limit; ++tau) {
      if (diff[tau] < 0.16) {
        while (tau + 1 < limit && diff[tau + 1] < diff[tau]) {
          ++tau;
        }
        best_tau = tau;
        best_val = diff[tau];
        break;
      }
    }
    if (best_tau == 0) {
      for (size_t tau = yin_tau_min_; tau < limit; ++tau) {
        if (diff[tau] < best_val) {
          best_val = diff[tau];
          best_tau = tau;
        }
      }
    }
    if (best_tau == 0 || best_val > 0.36) {
      return;
    }

    // Parabolic refinement around best_tau
    double refined_tau = static_cast<double>(best_tau);
    if (best_tau > 1 && best_tau + 1 < limit) {
      const double y0 = diff[best_tau - 1];
      const double y1 = diff[best_tau];
      const double y2 = diff[best_tau + 1];
      const double denom = 2.0 * (2.0 * y1 - y0 - y2);
      if (std::abs(denom) > 1.0e-9) {
        refined_tau += std::clamp((y2 - y0) / denom, -0.5, 0.5);
      }
    }

    const double cand_freq = std::clamp(yin_sr_ / std::max(2.0, refined_tau), 36.0, 1300.0);
    if (!st.pitch_valid || st.recent_onset) {
      st.target_freq = cand_freq;
      if (!st.pitch_valid) st.tracked_freq = cand_freq;
      st.pitch_valid = true;
      st.recent_onset = false;
      st.oct_jump_confirm = 0;
      return;
    }

    // Reject single-frame octave glitches mid-sustain unless high confidence or confirmed
    const double ratio = cand_freq / st.target_freq;
    if (ratio < 0.65 || ratio > 1.55) {
      if (best_val < 0.06 || (best_val < 0.14 && ++st.oct_jump_confirm >= 2)) {
        st.target_freq = cand_freq;
        st.oct_jump_confirm = 0;
      }
    } else {
      st.oct_jump_confirm = 0;
      st.target_freq = cand_freq;
    }
  }

  std::pair<double, double> process_mono(MonoState& st, double x) noexcept {
    st.prev_x = x;
    const double bp = st.pre_lp.process(st.pre_hp.process(x + kAntiDenorm, mono_pre_hp_c_), mono_pre_lp_c_);

    // Envelope + fast onset detector so new picked notes lock immediately
    const double ax = std::abs(bp);
    st.env += ((ax > st.env) ? mono_env_atk_c_ : mono_env_rel_c_) * (ax - st.env);
    st.slow_env += mono_env_rel_c_ * (ax - st.slow_env);
    if (st.onset_cooldown > 0) {
      --st.onset_cooldown;
    } else if (st.env > 0.004 && st.env > st.slow_env * 1.6 + 0.0025) {
      st.recent_onset = true;
      st.onset_cooldown = static_cast<uint32_t>(std::lround(0.032 * sample_rate_));
      st.oct_jump_confirm = 0;
    }

    // Sample-rate-adaptive decimation push into YIN ring buffer (~22-24 kHz internal)
    st.ds_acc += bp;
    if (++st.ds_phase >= yin_decim_) {
      st.ds_ring[st.ds_w] = st.ds_acc / static_cast<double>(yin_decim_);
      st.ds_w = (st.ds_w + 1u) & kYinMask;
      st.ds_acc = 0.0;
      st.ds_phase = 0;
    }
    if (++st.hop_cnt >= yin_hop_in_) {
      st.hop_cnt = 0;
      update_yin_pitch(st);
    }

    st.tracked_freq += mono_freq_slew_c_ * (st.target_freq - st.tracked_freq);

    // Smooth phase-continuous analog oscillators locked to tracked fundamental
    const double d_sub = (0.5 * st.tracked_freq) / sample_rate_;
    const double d_oct = (2.0 * st.tracked_freq) / sample_rate_;
    st.sub_phase += d_sub;
    if (st.sub_phase >= 1.0) st.sub_phase -= std::floor(st.sub_phase);
    st.oct_phase += d_oct;
    if (st.oct_phase >= 1.0) st.oct_phase -= std::floor(st.oct_phase);

    // Warm OC-2 style sub oscillator: punchy fundamental + warm 2nd/3rd harmonics
    const double ph_s = kTwoPi * st.sub_phase;
    const double sub_osc = 0.70 * std::sin(ph_s) + 0.24 * std::sin(2.0 * ph_s) + 0.06 * std::sin(3.0 * ph_s);
    const double env_gate = (st.env > 1.0e-5) ? (st.env * 1.42) : 0.0;
    const double sub_out = st.sub_lp.process(std::tanh(sub_osc * 1.22) * env_gate, mono_sub_lp_c_);

    // Clean Oct +1 oscillator
    const double ph_o = kTwoPi * st.oct_phase;
    const double oct_osc = 0.80 * std::sin(ph_o) + 0.20 * std::sin(2.0 * ph_o);
    const double oct_out = st.oct_lp.process(oct_osc * env_gate, mono_oct_lp_c_);
    return {sub_out, oct_out};
  }

  void update_tone_coeffs(double tone_norm) noexcept {
    const double fc = 800.0 * std::pow(12000.0 / 800.0, std::clamp(tone_norm, 0.0, 1.0));
    tone_lp_c_ = BiquadCoeffs::make_lp2(sample_rate_, fc, 0.7071);
  }

  double read_frac(const std::vector<double>& buf, double delay_smp) const noexcept {
    const double clamped = std::clamp(delay_smp, 4.0, max_delay_smp_);
    const double rp = static_cast<double>(w_pos_) - clamped;
    const double fl = std::floor(rp);
    const double t = rp - fl;
    const int64_t base = static_cast<int64_t>(fl);
    return hermite4(buf[static_cast<size_t>(base - 1) & mask_],
                    buf[static_cast<size_t>(base) & mask_],
                    buf[static_cast<size_t>(base + 1) & mask_],
                    buf[static_cast<size_t>(base + 2) & mask_], t);
  }

  double sample_rate_ = 48000.0;
  bool enabled_ = false;
  int mode_ = 0;  // 0=Poly, 1=Mono, 2=Detune
  double dry_pct_ = 100.0;
  double sub1_pct_ = 65.0;
  double oct1_pct_ = 40.0;
  double tone_pct_ = 62.0;
  double mix_pct_ = 45.0;
  double detune_cents_ = 14.0;
  double detune_spread_pct_ = 80.0;

  OnePoleSmoother enable_smoother_;
  OnePoleSmoother dry_smoother_;
  OnePoleSmoother sub_smoother_;
  OnePoleSmoother oct_smoother_;
  OnePoleSmoother tone_smoother_;
  OnePoleSmoother mix_smoother_;

  std::vector<double> buf_l_;
  std::vector<double> buf_r_;
  size_t mask_ = 0;
  size_t w_pos_ = 0;
  double max_delay_smp_ = 2048.0;
  double det_win_ = 1824.0;
  double ph_det_dn_ = 0.0;
  double ph_det_up_ = 0.0;

  // Adaptive STFT geometry (2048 @ <=64 kHz, 4096 @ >64 kHz)
  size_t fft_size_ = 2048;
  size_t fft_stages_ = 11;
  size_t fft_mask_ = 2047;
  size_t half_ = 1024;
  size_t bins_ = 1025;
  size_t ana_hop_ = 256;
  size_t syn_hop_sub_ = 128;
  size_t syn_hop_oct_ = 512;
  size_t ola_cap_ = 4096;
  size_t ola_mask_ = 4095;

  std::vector<double> hann_;
  std::vector<double> omega_bin_;
  std::vector<uint16_t> bit_rev_;
  std::vector<double> stage_cos_;
  std::vector<double> stage_sin_;

  std::vector<double> wk_re_;
  std::vector<double> wk_im_;
  std::vector<double> wk_syn_re_;
  std::vector<double> wk_syn_im_;
  std::vector<double> wk_mag_;
  std::vector<double> wk_ana_ph_;
  std::vector<double> wk_inst_inc_;
  std::vector<uint8_t> wk_is_peak_;
  std::vector<uint16_t> wk_owner_;
  std::vector<double> wk_new_sub_;
  std::vector<double> wk_new_oct_;

  PvChannel pv_[2]{};
  size_t hop_cnt_ = 0;

  BiquadCoeffs tone_lp_c_{};
  BiquadState tone_lp_l_{};
  BiquadState tone_lp_r_{};

  BiquadCoeffs mono_pre_hp_c_{};
  BiquadCoeffs mono_pre_lp_c_{};
  BiquadCoeffs mono_sub_lp_c_{};
  BiquadCoeffs mono_oct_lp_c_{};
  TptHpf1 mono_dc_l_{};
  TptHpf1 mono_dc_r_{};
  double mono_env_atk_c_ = 0.01;
  double mono_env_rel_c_ = 0.001;
  double mono_freq_slew_c_ = 0.01;
  uint8_t yin_decim_ = 2;
  size_t yin_hop_in_ = 96;
  double yin_sr_ = 24000.0;
  size_t yin_tau_min_ = 20;
  size_t yin_tau_max_ = 460;
  MonoState ch_[2]{};

  bool cleared_on_bypass_ = false;
};

}  // namespace rt_amp::dsp
