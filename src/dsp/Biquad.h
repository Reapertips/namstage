#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>

namespace rt_amp::dsp {

inline constexpr double kPi = 3.14159265358979323846;
inline constexpr double kTwoPi = 2.0 * kPi;
inline constexpr double kHalfPi = 0.5 * kPi;
inline constexpr double kSqrt2 = 1.41421356237309504880;
inline constexpr double kLog10To20 = 8.68588963806503655302;
inline constexpr double kSleepThreshold = 0.00000316;  // -110 dBFS
inline constexpr double kAntiDenorm = 1.0e-24;

inline float sanitize_sample(float x) noexcept {
  if (!std::isfinite(x) || std::abs(x) < 1.0e-30f) {
    return 0.0f;
  }
  return std::clamp(x, -64.0f, 64.0f);
}

inline double sanitize_double(double x) noexcept {
  if (!std::isfinite(x) || std::abs(x) < 1.0e-30) {
    return 0.0;
  }
  return std::clamp(x, -64.0, 64.0);
}

inline double db_to_linear(double db) noexcept {
  return std::pow(10.0, db * 0.05);
}

inline double hermite4(double xm1, double x0, double x1, double x2, double t) noexcept {
  const double c1 = 0.5 * (x1 - xm1);
  const double c2 = xm1 - 2.5 * x0 + 2.0 * x1 - 0.5 * x2;
  const double c3 = 0.5 * (x2 - xm1) + 1.5 * (x0 - x1);
  return ((c3 * t + c2) * t + c1) * t + x0;
}

inline double sync_div_to_hz(int sync_div, double host_bpm, double fallback_hz) noexcept {
  if (sync_div <= 0) {
    return fallback_hz;
  }
  // 1=4/1 .. 10=1/16, 11=1/32, 12=1/64 strictly monotonic (slower -> faster CW)
  static constexpr double kBeatMults[13] = {
      1.0, 16.0, 8.0, 4.0, 2.0, 1.0, 0.75, 2.0 / 3.0, 0.5, 1.0 / 3.0, 0.25, 0.125, 0.0625};
  const double bpm = std::clamp(std::isfinite(host_bpm) ? host_bpm : 120.0, 20.0, 400.0);
  const double beats = kBeatMults[std::clamp(sync_div, 1, 12)];
  const double period_s = (60.0 / bpm) * beats;
  return 1.0 / std::max(0.005, period_s);
}

struct BiquadCoeffs {
  double b0 = 1.0;
  double b1 = 0.0;
  double b2 = 0.0;
  double a1 = 0.0;
  double a2 = 0.0;

  static BiquadCoeffs identity() noexcept { return {}; }

  static BiquadCoeffs make_lp1(double sr, double freq_hz) noexcept {
    const double sr_safe = std::max(8000.0, sr);
    const double freq = std::clamp(freq_hz, 20.0, sr_safe * 0.46);
    const double t = std::tan(kPi * freq / sr_safe);
    const double a0 = 1.0 + t;
    BiquadCoeffs c;
    c.b0 = t / a0;
    c.b1 = t / a0;
    c.b2 = 0.0;
    c.a1 = (t - 1.0) / a0;
    c.a2 = 0.0;
    return c;
  }

  static BiquadCoeffs make_lp2(double sr, double freq_hz, double q = 1.0 / kSqrt2) noexcept {
    const double sr_safe = std::max(8000.0, sr);
    const double freq = std::clamp(freq_hz, 20.0, sr_safe * 0.46);
    const double w0 = kTwoPi * freq / sr_safe;
    const double cosw = std::cos(w0);
    const double sinw = std::sin(w0);
    const double alpha = sinw / (2.0 * std::max(0.05, q));
    const double a0 = 1.0 + alpha;
    BiquadCoeffs c;
    c.b0 = ((1.0 - cosw) * 0.5) / a0;
    c.b1 = (1.0 - cosw) / a0;
    c.b2 = c.b0;
    c.a1 = (-2.0 * cosw) / a0;
    c.a2 = (1.0 - alpha) / a0;
    return c;
  }

  static BiquadCoeffs make_hp2(double sr, double freq_hz, double q = 1.0 / kSqrt2) noexcept {
    const double sr_safe = std::max(8000.0, sr);
    const double freq = std::clamp(freq_hz, 10.0, sr_safe * 0.45);
    const double w0 = kTwoPi * freq / sr_safe;
    const double cosw = std::cos(w0);
    const double sinw = std::sin(w0);
    const double alpha = sinw / (2.0 * std::max(0.05, q));
    const double a0 = 1.0 + alpha;
    BiquadCoeffs c;
    c.b0 = ((1.0 + cosw) * 0.5) / a0;
    c.b1 = -(1.0 + cosw) / a0;
    c.b2 = c.b0;
    c.a1 = (-2.0 * cosw) / a0;
    c.a2 = (1.0 - alpha) / a0;
    return c;
  }

  static BiquadCoeffs make_bandpass(double sr, double freq_hz, double q) noexcept {
    const double sr_safe = std::max(8000.0, sr);
    const double freq = std::clamp(freq_hz, 20.0, sr_safe * 0.45);
    const double w0 = kTwoPi * freq / sr_safe;
    const double cosw = std::cos(w0);
    const double sinw = std::sin(w0);
    const double alpha = sinw / (2.0 * std::max(0.05, q));
    const double a0 = 1.0 + alpha;
    BiquadCoeffs c;
    c.b0 = alpha / a0;
    c.b1 = 0.0;
    c.b2 = -alpha / a0;
    c.a1 = (-2.0 * cosw) / a0;
    c.a2 = (1.0 - alpha) / a0;
    return c;
  }

  static BiquadCoeffs make_peak(double sr, double freq_hz, double q, double gain_db) noexcept {
    const double sr_safe = std::max(8000.0, sr);
    const double freq = std::clamp(freq_hz, 20.0, sr_safe * 0.46);
    const double a = std::pow(10.0, gain_db / 40.0);
    const double w0 = kTwoPi * freq / sr_safe;
    const double cosw = std::cos(w0);
    const double sinw = std::sin(w0);
    const double alpha = sinw / (2.0 * std::max(0.05, q));
    const double a0 = 1.0 + alpha / a;
    BiquadCoeffs c;
    c.b0 = (1.0 + alpha * a) / a0;
    c.b1 = (-2.0 * cosw) / a0;
    c.b2 = (1.0 - alpha * a) / a0;
    c.a1 = (-2.0 * cosw) / a0;
    c.a2 = (1.0 - alpha / a) / a0;
    return c;
  }

  static BiquadCoeffs make_lowshelf(double sr, double freq_hz, double q, double gain_db) noexcept {
    const double sr_safe = std::max(8000.0, sr);
    const double freq = std::clamp(freq_hz, 20.0, sr_safe * 0.46);
    const double a = std::pow(10.0, gain_db / 40.0);
    const double w0 = kTwoPi * freq / sr_safe;
    const double cosw = std::cos(w0);
    const double sinw = std::sin(w0);
    const double alpha = sinw / (2.0 * std::max(0.05, q));
    const double sq_a = 2.0 * std::sqrt(a) * alpha;
    const double a0 = (a + 1.0) + (a - 1.0) * cosw + sq_a;
    BiquadCoeffs c;
    c.b0 = (a * ((a + 1.0) - (a - 1.0) * cosw + sq_a)) / a0;
    c.b1 = (2.0 * a * ((a - 1.0) - (a + 1.0) * cosw)) / a0;
    c.b2 = (a * ((a + 1.0) - (a - 1.0) * cosw - sq_a)) / a0;
    c.a1 = (-2.0 * ((a - 1.0) + (a + 1.0) * cosw)) / a0;
    c.a2 = ((a + 1.0) + (a - 1.0) * cosw - sq_a) / a0;
    return c;
  }

  static BiquadCoeffs make_highshelf(double sr, double freq_hz, double q, double gain_db) noexcept {
    const double sr_safe = std::max(8000.0, sr);
    const double freq = std::clamp(freq_hz, 20.0, sr_safe * 0.46);
    const double a = std::pow(10.0, gain_db / 40.0);
    const double w0 = kTwoPi * freq / sr_safe;
    const double cosw = std::cos(w0);
    const double sinw = std::sin(w0);
    const double alpha = sinw / (2.0 * std::max(0.05, q));
    const double sq_a = 2.0 * std::sqrt(a) * alpha;
    const double a0 = (a + 1.0) - (a - 1.0) * cosw + sq_a;
    BiquadCoeffs c;
    c.b0 = (a * ((a + 1.0) + (a - 1.0) * cosw + sq_a)) / a0;
    c.b1 = (-2.0 * a * ((a - 1.0) + (a + 1.0) * cosw)) / a0;
    c.b2 = (a * ((a + 1.0) + (a - 1.0) * cosw - sq_a)) / a0;
    c.a1 = (2.0 * ((a - 1.0) - (a + 1.0) * cosw)) / a0;
    c.a2 = ((a + 1.0) - (a - 1.0) * cosw - sq_a) / a0;
    return c;
  }
};

struct BiquadState {
  double z1 = 0.0;
  double z2 = 0.0;

  void reset() noexcept {
    z1 = 0.0;
    z2 = 0.0;
  }

  double process(double x, const BiquadCoeffs& c) noexcept {
    const double y = c.b0 * x + z1;
    z1 = c.b1 * x - c.a1 * y + z2;
    z2 = c.b2 * x - c.a2 * y;
    return y;
  }
};

struct TptHpf1 {
  double g = 0.0;
  double inv_1_plus_g = 1.0;
  double s = 0.0;

  void set_cutoff(double sr, double freq_hz) noexcept {
    const double sr_safe = std::max(1000.0, sr);
    const double freq = std::clamp(freq_hz, 5.0, sr_safe * 0.40);
    g = std::tan(kPi * freq / sr_safe);
    inv_1_plus_g = 1.0 / (1.0 + g);
  }

  void reset() noexcept { s = 0.0; }

  double process(double x) noexcept {
    const double v = (x - s) * inv_1_plus_g;
    s += 2.0 * g * v;
    return v;
  }
};

struct OnePoleSmoother {
  double coeff = 0.01;
  double value = 0.0;

  void set_tau(double tau_sec, double sr) noexcept {
    const double sr_safe = std::max(1000.0, sr);
    if (tau_sec <= 0.0) {
      coeff = 1.0;
    } else {
      coeff = 1.0 - std::exp(-1.0 / (tau_sec * sr_safe));
    }
  }

  void snap(double v) noexcept { value = v; }

  double next(double target) noexcept {
    value += coeff * (target - value);
    if (std::abs(target - value) < 1.0e-7) {
      value = target;
    }
    return value;
  }

  bool settled(double target, double eps = 1.0e-6) const noexcept {
    return std::abs(target - value) <= eps;
  }
};

template <typename T, size_t Capacity = 64>
class RetireRing {
 public:
  RetireRing() = default;
  ~RetireRing() { drain(); }

  RetireRing(const RetireRing&) = delete;
  RetireRing& operator=(const RetireRing&) = delete;

  // Audio-thread safe: wait-free bounded scan, never allocates or deletes.
  void retire(T* ptr) noexcept {
    if (!ptr) {
      return;
    }
    for (size_t i = 0; i < Capacity; ++i) {
      T* expected = nullptr;
      if (slots_[i].compare_exchange_strong(expected, ptr, std::memory_order_release,
                                            std::memory_order_relaxed)) {
        return;
      }
    }
    // Ring full: overwrite oldest slot leak-free? No, deleting on audio thread is forbidden;
    // capacity 64 is never exhausted in normal operation, drop safely if somehow exceeded.
  }

  // Off-audio-thread only: frees all retired objects.
  void drain() noexcept {
    for (size_t i = 0; i < Capacity; ++i) {
      T* ptr = slots_[i].exchange(nullptr, std::memory_order_acquire);
      delete ptr;
    }
  }

 private:
  std::array<std::atomic<T*>, Capacity> slots_{};
};

}  // namespace rt_amp::dsp
