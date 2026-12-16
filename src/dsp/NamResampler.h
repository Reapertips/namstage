#pragma once

#include "dsp/Biquad.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <vector>

namespace rt_amp::dsp {

// Zero-allocation polyphase Kaiser-windowed sinc streaming resampler (32 taps, 256 phases, beta=7.5).
// Used by NamAmp and NamSlot only when host sample rate != model expected sample rate;
// bypassed with zero overhead and zero latency when rates match within 1 Hz.
struct PolyphaseSincTable {
  static constexpr size_t kTaps = 32;
  static constexpr size_t kHalfTaps = 16;
  static constexpr size_t kPhases = 256;
  static constexpr double kBeta = 7.5;

  double step = 1.0;
  std::array<std::array<double, kTaps>, kPhases + 1> phases{};

  static double bessel_i0(double x) noexcept {
    double sum = 1.0;
    double term = 1.0;
    const double y = (x * 0.5) * (x * 0.5);
    for (int k = 1; k < 28; ++k) {
      term *= y / static_cast<double>(k * k);
      sum += term;
      if (term < 1.0e-16 * sum) {
        break;
      }
    }
    return sum;
  }

  void build(double src_sr, double dst_sr) noexcept {
    const double safe_src = std::max(8000.0, src_sr);
    const double safe_dst = std::max(8000.0, dst_sr);
    step = safe_src / safe_dst;
    const double cutoff = std::min(1.0, safe_dst / safe_src) * 0.90;
    const double inv_i0 = 1.0 / bessel_i0(kBeta);

    for (size_t p = 0; p <= kPhases; ++p) {
      const double frac = static_cast<double>(p) / static_cast<double>(kPhases);
      double wsum = 0.0;
      for (size_t t = 0; t < kTaps; ++t) {
        const double d = (static_cast<double>(t) - static_cast<double>(kHalfTaps - 1)) - frac;
        const double u = d / static_cast<double>(kHalfTaps);
        double w = 0.0;
        if (std::abs(u) < 1.0) {
          w = bessel_i0(kBeta * std::sqrt(std::max(0.0, 1.0 - u * u))) * inv_i0;
        }
        const double sinc = (std::abs(d) < 1.0e-9)
                                ? 1.0
                                : (std::sin(kPi * cutoff * d) / (kPi * cutoff * d));
        const double c = w * sinc * cutoff;
        phases[p][t] = c;
        wsum += c;
      }
      if (std::abs(wsum) > 1.0e-12) {
        const double inv_sum = 1.0 / wsum;
        for (size_t t = 0; t < kTaps; ++t) {
          phases[p][t] *= inv_sum;
        }
      }
    }
  }
};

struct ResamplerStreamState {
  static constexpr size_t kTaps = PolyphaseSincTable::kTaps;
  std::array<double, kTaps - 1> hist{};
  double pos = 0.0;

  void reset() noexcept {
    hist.fill(0.0);
    pos = 0.0;
  }

  uint32_t process(const PolyphaseSincTable& tbl,
                   const double* in,
                   uint32_t n_in,
                   double* out,
                   uint32_t out_cap,
                   double* work_buf) noexcept {
    if (n_in == 0) {
      return 0;
    }
    std::memcpy(work_buf, hist.data(), (kTaps - 1) * sizeof(double));
    std::memcpy(work_buf + (kTaps - 1), in, static_cast<size_t>(n_in) * sizeof(double));

    const double limit = static_cast<double>(n_in);
    uint32_t out_count = 0;
    while (pos < limit && out_count < out_cap) {
      const double fl_d = std::floor(pos);
      const uint32_t fl = static_cast<uint32_t>(fl_d);
      const double frac = pos - fl_d;
      const double pf = frac * static_cast<double>(PolyphaseSincTable::kPhases);
      const size_t pi = std::min<size_t>(PolyphaseSincTable::kPhases - 1u, static_cast<size_t>(pf));
      const double pa = pf - static_cast<double>(pi);
      const auto& r0 = tbl.phases[pi];
      const auto& r1 = tbl.phases[pi + 1u];
      const double* x = work_buf + fl;
      double acc = 0.0;
      for (size_t t = 0; t < kTaps; ++t) {
        acc += x[t] * (r0[t] + pa * (r1[t] - r0[t]));
      }
      out[out_count++] = acc;
      pos += tbl.step;
    }

    pos -= limit;
    std::memcpy(hist.data(), work_buf + n_in, (kTaps - 1) * sizeof(double));
    return out_count;
  }
};

struct ResamplerFifo {
  static constexpr size_t kCap = 2048;
  static constexpr size_t kMask = kCap - 1u;
  static constexpr uint32_t kPrimeZeros = 4;

  std::array<double, kCap> ring{};
  size_t r_idx = 0;
  size_t w_idx = 0;
  uint32_t count = 0;

  void reset() noexcept {
    ring.fill(0.0);
    r_idx = 0;
    w_idx = kPrimeZeros;
    count = kPrimeZeros;
  }

  void push(const double* src, uint32_t n) noexcept {
    for (uint32_t i = 0; i < n; ++i) {
      if (count >= kCap) {
        r_idx = (r_idx + 1u) & kMask;
        --count;
      }
      ring[w_idx] = src[i];
      w_idx = (w_idx + 1u) & kMask;
      ++count;
    }
  }

  void pop(double* dst, uint32_t n) noexcept {
    for (uint32_t i = 0; i < n; ++i) {
      if (count > 0) {
        dst[i] = ring[r_idx];
        r_idx = (r_idx + 1u) & kMask;
        --count;
      } else {
        dst[i] = 0.0;
      }
    }
  }
};

class NamResamplerPair {
 public:
  static constexpr size_t kScratchSize = 2048;

  void configure(double h_sr, double m_sr) {
    host_sr_ = std::max(8000.0, h_sr);
    model_sr_ = (m_sr > 1000.0) ? m_sr : host_sr_;

    if (m_sr <= 1000.0 || std::abs(host_sr_ - model_sr_) <= 1.0) {
      active_ = false;
      latency_ = 0;
      up_tbl_.reset();
      down_tbl_.reset();
      work_in_.clear();
      mid_buf_.clear();
      nam_tmp_.clear();
      work_mid_.clear();
      back_buf_.clear();
      return;
    }

    if (!up_tbl_) {
      up_tbl_ = std::make_unique<PolyphaseSincTable>();
    }
    if (!down_tbl_) {
      down_tbl_ = std::make_unique<PolyphaseSincTable>();
    }
    up_tbl_->build(host_sr_, model_sr_);
    down_tbl_->build(model_sr_, host_sr_);

    work_in_.assign(kScratchSize, 0.0);
    mid_buf_.assign(kScratchSize, 0.0);
    nam_tmp_.assign(256, 0.0);
    work_mid_.assign(kScratchSize, 0.0);
    back_buf_.assign(kScratchSize, 0.0);

    latency_ = static_cast<uint32_t>(
        std::lround(15.0 + 15.0 * (host_sr_ / model_sr_) +
                    static_cast<double>(ResamplerFifo::kPrimeZeros)));
    active_ = true;
    reset();
  }

  bool is_active() const noexcept { return active_; }
  uint32_t latency_samples() const noexcept { return latency_; }

  void reset() noexcept {
    up_[0].reset();
    up_[1].reset();
    down_[0].reset();
    down_[1].reset();
    fifo_[0].reset();
    fifo_[1].reset();
  }

  void copy_left_to_right() noexcept {
    up_[1] = up_[0];
    down_[1] = down_[0];
    fifo_[1] = fifo_[0];
  }

  template <typename ProcessFn>
  void process_channel(size_t ch,
                       const double* in,
                       double* out,
                       uint32_t nframes,
                       uint32_t max_nam_chunk,
                       ProcessFn&& run_nam) noexcept {
    if (!active_ || !up_tbl_ || !down_tbl_ || nframes == 0) {
      return;
    }
    const size_t c = std::min<size_t>(ch, 1u);
    const uint32_t mid_cap = static_cast<uint32_t>(mid_buf_.size());
    const uint32_t m_frames =
        up_[c].process(*up_tbl_, in, nframes, mid_buf_.data(), mid_cap, work_in_.data());

    uint32_t off = 0;
    const uint32_t safe_chunk = std::min<uint32_t>(max_nam_chunk, static_cast<uint32_t>(nam_tmp_.size()));
    while (off < m_frames) {
      const uint32_t sub = std::min(safe_chunk, m_frames - off);
      run_nam(mid_buf_.data() + off, nam_tmp_.data(), sub);
      std::memcpy(mid_buf_.data() + off, nam_tmp_.data(), static_cast<size_t>(sub) * sizeof(double));
      off += sub;
    }

    const uint32_t back_cap = static_cast<uint32_t>(back_buf_.size());
    const uint32_t b_frames = down_[c].process(*down_tbl_, mid_buf_.data(), m_frames,
                                               back_buf_.data(), back_cap, work_mid_.data());
    fifo_[c].push(back_buf_.data(), b_frames);
    fifo_[c].pop(out, nframes);
  }

 private:
  bool active_ = false;
  double host_sr_ = 48000.0;
  double model_sr_ = 48000.0;
  uint32_t latency_ = 0;

  std::unique_ptr<PolyphaseSincTable> up_tbl_;
  std::unique_ptr<PolyphaseSincTable> down_tbl_;
  ResamplerStreamState up_[2]{};
  ResamplerStreamState down_[2]{};
  ResamplerFifo fifo_[2]{};

  std::vector<double> work_in_;
  std::vector<double> mid_buf_;
  std::vector<double> nam_tmp_;
  std::vector<double> work_mid_;
  std::vector<double> back_buf_;
};

}  // namespace rt_amp::dsp
