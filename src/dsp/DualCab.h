#pragma once

#include "assets/FactoryAssets.h"
#include "dsp/Biquad.h"
#include "dsp/NamSlot.h"

#if defined(__SSE__) || defined(__x86_64__) || defined(_M_X64)
  #include <xmmintrin.h>
#endif
#include <TwoStageFFTConvolver.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <complex>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <vector>

namespace rt_amp::dsp {

// Zero-latency Dual-IR Cab Loader using TwoStageFFTConvolver (Accelerate vDSP on macOS),
// 16-tap Blackman-windowed sinc resampling + REAVERB_M18 gain scaling matching RT_Cab_Loader_Dual.jsfx.
class DualCab {
 public:
  static constexpr uint32_t kChunkSize = 256;
  static constexpr size_t kHeadBlockSize = 64;
  static constexpr size_t kTailBlockSize = 1024;
  static constexpr size_t kMaxIrSamples = 16384;
  static constexpr double kReaverbM18 = 0.1249036;

  DualCab() {
    // Band-limited speaker NAM captures report ~-26..-32 dB loudness on NAM's full-range sweep.
    // Targeting -28 dB with max +6 dB boost matches standard WAV IR levels and prevents clipping.
    nam_a_.set_loudness_target_db(-28.0, 6.0);
    nam_b_.set_loudness_target_db(-28.0, 6.0);
  }

  ~DualCab() {
    delete pending_a_.exchange(nullptr, std::memory_order_acquire);
    delete pending_b_.exchange(nullptr, std::memory_order_acquire);
    delete active_a_;
    delete active_b_;
    delete fading_a_;
    delete fading_b_;
    retired_.drain();
  }

  void prepare(double sample_rate, uint32_t /*max_block*/) {
    const bool sr_changed = std::abs(sample_rate - sample_rate_) > 1.0;
    sample_rate_ = std::max(8000.0, sample_rate);
    retired_.drain();
    nam_a_.prepare(sample_rate_);
    nam_b_.prepare(sample_rate_);

    mix_smoother_.set_tau(0.005, sample_rate_);
    cab_b_en_smoother_.set_tau(0.005, sample_rate_);
    blend_smoother_.set_tau(0.005, sample_rate_);
    phase_b_smoother_.set_tau(0.005, sample_rate_);
    low_cut_smoother_.set_tau(0.005, sample_rate_);
    hi_cut_smoother_.set_tau(0.005, sample_rate_);
    room_smoother_.set_tau(0.008, sample_rate_);
    level_smoother_.set_tau(0.005, sample_rate_);
    setup_room_delays();

    if (sr_changed) {
      if (raw_a_.valid) {
        rebuild_slot_from_raw(raw_a_, true);
      }
      if (raw_b_.valid) {
        rebuild_slot_from_raw(raw_b_, false);
      }
    }

    snap_targets();
    commit_pending_immediately();
    reset();
  }

  void set_enabled(bool enabled) noexcept { enabled_ = enabled; }
  void set_cab_b_enabled(bool enabled) noexcept { cab_b_enabled_ = enabled; }
  bool is_cab_b_enabled() const noexcept { return cab_b_enabled_; }
  void set_blend_pct(double pct) noexcept { blend_pct_ = std::clamp(pct, 0.0, 100.0); }
  void set_low_cut_hz(double hz) noexcept { low_cut_hz_ = std::clamp(hz, 20.0, 240.0); }
  void set_hi_cut_hz(double hz) noexcept { hi_cut_hz_ = std::clamp(hz, 4000.0, 20000.0); }
  void set_room_pct(double pct) noexcept { room_pct_ = std::clamp(pct, 0.0, 100.0); }
  double room_pct() const noexcept { return room_pct_; }
  void set_level_db(double db) noexcept { level_db_ = std::clamp(db, -18.0, 12.0); }
  double level_db() const noexcept { return level_db_; }
  void set_phase_b_invert(bool inv) noexcept { phase_b_invert_ = inv; }
  void set_align_enabled(bool enabled) noexcept { align_enabled_ = enabled; }
  bool align_enabled() const noexcept { return align_enabled_; }
  NamFormat cab_a_nam_format() const noexcept {
    return is_nam_a_.load(std::memory_order_acquire) ? nam_a_.active_model_format()
                                                     : NamFormat::kNone;
  }
  NamFormat cab_b_nam_format() const noexcept {
    return is_nam_b_.load(std::memory_order_acquire) ? nam_b_.active_model_format()
                                                     : NamFormat::kNone;
  }

  // Off-audio-thread: rebuilds loaded user IR slots when Align state changes.
  void rebuild_for_align() {
    if (built_align_state_ == align_enabled_) {
      return;
    }
    built_align_state_ = align_enabled_;
    retired_.drain();
    if (raw_a_.valid && !raw_a_.is_factory_mpt) {
      rebuild_slot_from_raw(raw_a_, true);
    }
    if (raw_b_.valid && !raw_b_.is_factory_mpt) {
      rebuild_slot_from_raw(raw_b_, false);
    }
  }

  void snap_targets() noexcept {
    mix_smoother_.snap(enabled_ ? 1.0 : 0.0);
    cab_b_en_smoother_.snap(cab_b_enabled_ ? 1.0 : 0.0);
    blend_smoother_.snap(blend_pct_ * 0.01);
    phase_b_smoother_.snap(phase_b_invert_ ? -1.0 : 1.0);
    low_cut_smoother_.snap(low_cut_hz_);
    hi_cut_smoother_.snap(hi_cut_hz_);
    room_smoother_.snap(room_pct_);
    level_smoother_.snap(db_to_linear(level_db_));
    update_tone_coeffs(low_cut_hz_, hi_cut_hz_);
  }

  void reset() noexcept {
    hp_state_[0].reset();
    hp_state_[1].reset();
    lp_state_[0].reset();
    lp_state_[1].reset();
    room_reset();
    flush_slot_buffers(active_a_);
    flush_slot_buffers(active_b_);
    nam_a_.reset();
    nam_b_.reset();
    mono_mode_ = true;
    had_mono_signal_ = false;
    stereo_warm_pos_ = 0;
    stereo_warm_len_ = 0;
    sleep_cnt_ = 0;
    is_sleeping_ = true;
    fade_a_pos_ = fade_a_len_;
    fade_b_pos_ = fade_b_len_;
    if (fading_a_) {
      retired_.retire(fading_a_);
      fading_a_ = nullptr;
    }
    if (fading_b_) {
      retired_.retire(fading_b_);
      fading_b_ = nullptr;
    }
  }

  // Off-audio-thread: loads WAV IR into Cab A or Cab B.
  bool load_ir_a_file(const std::filesystem::path& path) { return load_ir_file(path, true); }
  bool load_ir_b_file(const std::filesystem::path& path) { return load_ir_file(path, false); }

  bool load_ir_a_samples(const float* samples_interleaved,
                         size_t num_frames,
                         uint32_t channels,
                         double src_sr,
                         bool is_factory_mpt = false) {
    return load_ir_samples(samples_interleaved, num_frames, channels, src_sr, true, is_factory_mpt);
  }

  bool load_ir_b_samples(const float* samples_interleaved,
                         size_t num_frames,
                         uint32_t channels,
                         double src_sr,
                         bool is_factory_mpt = false) {
    return load_ir_samples(samples_interleaved, num_frames, channels, src_sr, false, is_factory_mpt);
  }

  bool load_ir_a_embedded(size_t factory_ir_index) {
    if (factory_ir_index >= assets::factory_ir_count()) {
      return false;
    }
    const assets::FactoryIrDesc& desc = assets::factory_ir(factory_ir_index);
    assets::EmbeddedIrView view{};
    if (!assets::get_embedded_ir(desc.blob_ir_index, view)) {
      return false;
    }
    return load_ir_a_samples(view.samples, view.num_frames, view.channels, view.sample_rate, true);
  }

  bool load_ir_b_embedded(size_t factory_ir_index) {
    if (factory_ir_index >= assets::factory_ir_count()) {
      return false;
    }
    const assets::FactoryIrDesc& desc = assets::factory_ir(factory_ir_index);
    assets::EmbeddedIrView view{};
    if (!assets::get_embedded_ir(desc.blob_ir_index, view)) {
      return false;
    }
    return load_ir_b_samples(view.samples, view.num_frames, view.channels, view.sample_rate, true);
  }

  bool load_ir_a_embedded_nam(uint32_t blob_nam_index) {
    retired_.drain();
    if (!nam_a_.load_from_embedded_blob(blob_nam_index, 0.0, 0.0)) {
      return false;
    }
    raw_a_ = {};
    auto slot = std::make_unique<CabSlot>();
    slot->valid = true;
    slot->is_mono = true;
    slot->is_nam = true;
    publish_slot(slot.release(), true);
    return true;
  }

  bool load_ir_b_embedded_nam(uint32_t blob_nam_index) {
    retired_.drain();
    if (!nam_b_.load_from_embedded_blob(blob_nam_index, 0.0, 0.0)) {
      return false;
    }
    raw_b_ = {};
    auto slot = std::make_unique<CabSlot>();
    slot->valid = true;
    slot->is_mono = true;
    slot->is_nam = true;
    publish_slot(slot.release(), false);
    return true;
  }

  // Off-audio-thread ONLY: promotes any pending IR/NAM slots immediately without crossfade
  // and resets active convolver/NAM state cleanly for deterministic .RPP reload.
  void commit_pending_immediately() {
    nam_a_.commit_pending_immediately();
    nam_b_.commit_pending_immediately();
    auto commit_slot = [&](bool is_a, std::atomic<CabSlot*>& pending, CabSlot*& active,
                           CabSlot*& fading, uint32_t& fade_pos, uint32_t& fade_len,
                           std::atomic<bool>& has_flag, std::atomic<bool>& is_nam_flag,
                           const RawIrData& raw) {
      if (CabSlot* next = pending.exchange(nullptr, std::memory_order_acquire)) {
        delete fading;
        fading = nullptr;
        delete active;
        active = next;
      } else {
        delete fading;
        fading = nullptr;
        if (raw.valid) {
          if (rebuild_slot_from_raw(raw, is_a)) {
            if (CabSlot* rebuilt = pending.exchange(nullptr, std::memory_order_acquire)) {
              delete active;
              active = rebuilt;
            }
          }
        }
      }
      fade_pos = 0;
      fade_len = 0;
      has_flag.store(active && active->valid, std::memory_order_release);
      is_nam_flag.store(active && active->valid && active->is_nam, std::memory_order_release);
    };

    commit_slot(true, pending_a_, active_a_, fading_a_, fade_a_pos_, fade_a_len_, has_a_,
                is_nam_a_, raw_a_);
    commit_slot(false, pending_b_, active_b_, fading_b_, fade_b_pos_, fade_b_len_, has_b_,
                is_nam_b_, raw_b_);
    retired_.drain();
  }

  // Audio-thread safe: promotes pending IRs/NAMs with zero crossfade and retires replaced slots.
  void promote_pending_rt_instant() noexcept {
    nam_a_.promote_pending_rt_instant();
    nam_b_.promote_pending_rt_instant();
    bool swapped = false;
    auto promote = [&](std::atomic<CabSlot*>& pending, CabSlot*& active, CabSlot*& fading,
                       uint32_t& fade_pos, uint32_t& fade_len, std::atomic<bool>& has_flag,
                       std::atomic<bool>& is_nam_flag) {
      if (CabSlot* next = pending.exchange(nullptr, std::memory_order_acquire)) {
        if (fading) {
          retired_.retire(fading);
          fading = nullptr;
        }
        if (active) {
          retired_.retire(active);
        }
        active = next;
        has_flag.store(active && active->valid, std::memory_order_release);
        is_nam_flag.store(active && active->valid && active->is_nam, std::memory_order_release);
        fade_pos = 0;
        fade_len = 0;
        swapped = true;
      } else if (fading) {
        retired_.retire(fading);
        fading = nullptr;
        fade_pos = 0;
        fade_len = 0;
      }
    };
    promote(pending_a_, active_a_, fading_a_, fade_a_pos_, fade_a_len_, has_a_, is_nam_a_);
    promote(pending_b_, active_b_, fading_b_, fade_b_pos_, fade_b_len_, has_b_, is_nam_b_);
    if (swapped) {
      is_sleeping_ = false;
      sleep_cnt_ = 0;
    }
  }

  void clear_ir_a() {
    retired_.drain();
    raw_a_ = {};
    nam_a_.clear();
    publish_slot(new CabSlot(), true);
  }

  void clear_ir_b() {
    retired_.drain();
    raw_b_ = {};
    nam_b_.clear();
    publish_slot(new CabSlot(), false);
  }

  bool has_ir_a() const noexcept { return has_a_.load(std::memory_order_acquire); }
  bool has_ir_b() const noexcept { return has_b_.load(std::memory_order_acquire); }
  bool is_nam_a() const noexcept { return is_nam_a_.load(std::memory_order_acquire); }
  bool is_nam_b() const noexcept { return is_nam_b_.load(std::memory_order_acquire); }
  uint32_t latency_samples() const noexcept {
    if (!enabled_) {
      return 0u;
    }
    const uint32_t la = is_nam_a_.load(std::memory_order_relaxed) ? nam_a_.latency_samples() : 0u;
    const uint32_t lb = (cab_b_enabled_ && is_nam_b_.load(std::memory_order_relaxed))
                            ? nam_b_.latency_samples()
                            : 0u;
    return std::max(la, lb);
  }

  void process(const float* in_l,
               const float* in_r,
               float* out_l,
               float* out_r,
               uint32_t nframes) noexcept {
    // Check pending Cab A / Cab B swaps (lock-free).
    if (CabSlot* next_a = pending_a_.exchange(nullptr, std::memory_order_acquire)) {
      if (fading_a_) {
        retired_.retire(fading_a_);
        fading_a_ = nullptr;
      }
      if (active_a_ && active_a_->is_nam && next_a->is_nam) {
        // NamSlot crossfades NAM1 -> NAM2 internally; avoid running nam_a_ twice in one chunk.
        retired_.retire(active_a_);
        fade_a_len_ = 0;
        fade_a_pos_ = 0;
      } else if (active_a_) {
        fading_a_ = active_a_;
        fade_a_len_ = static_cast<uint32_t>(std::max(1.0, std::round(0.005 * sample_rate_)));
        fade_a_pos_ = 0;
      } else {
        fade_a_len_ = 0;
        fade_a_pos_ = 0;
      }
      active_a_ = next_a;
      has_a_.store(active_a_ && active_a_->valid, std::memory_order_release);
      is_nam_a_.store(active_a_ && active_a_->valid && active_a_->is_nam, std::memory_order_release);
      is_sleeping_ = false;
      sleep_cnt_ = 0;
    }

    if (CabSlot* next_b = pending_b_.exchange(nullptr, std::memory_order_acquire)) {
      if (fading_b_) {
        retired_.retire(fading_b_);
        fading_b_ = nullptr;
      }
      if (active_b_ && active_b_->is_nam && next_b->is_nam) {
        retired_.retire(active_b_);
        fade_b_len_ = 0;
        fade_b_pos_ = 0;
      } else if (active_b_) {
        fading_b_ = active_b_;
        fade_b_len_ = static_cast<uint32_t>(std::max(1.0, std::round(0.005 * sample_rate_)));
        fade_b_pos_ = 0;
      } else {
        fade_b_len_ = 0;
        fade_b_pos_ = 0;
      }
      active_b_ = next_b;
      has_b_.store(active_b_ && active_b_->valid, std::memory_order_release);
      is_nam_b_.store(active_b_ && active_b_->valid && active_b_->is_nam, std::memory_order_release);
      is_sleeping_ = false;
      sleep_cnt_ = 0;
    }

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
      return;
    }

    const bool block_moved =
        !low_cut_smoother_.settled(low_cut_hz_) || !hi_cut_smoother_.settled(hi_cut_hz_);

    uint32_t offset = 0;
    while (offset < nframes) {
      const uint32_t chunk = std::min(kChunkSize, nframes - offset);
      process_chunk(in_l + offset, in_r + offset, out_l + offset, out_r + offset, chunk);
      offset += chunk;
    }

    if (block_moved && low_cut_smoother_.settled(low_cut_hz_) &&
        hi_cut_smoother_.settled(hi_cut_hz_)) {
      update_tone_coeffs(low_cut_hz_, hi_cut_hz_);
    }
  }

 private:
  struct RawIrData {
    bool valid = false;
    bool is_factory_mpt = false;
    uint32_t channels = 1;
    double src_sr = 48000.0;
    std::vector<float> samples;  // interleaved
  };

  static void fft_radix2(std::vector<std::complex<double>>& a, bool inverse) {
    const size_t n = a.size();
    if (n <= 1) {
      return;
    }
    size_t j = 0;
    for (size_t i = 1; i < n; ++i) {
      size_t bit = n >> 1u;
      while (j & bit) {
        j ^= bit;
        bit >>= 1u;
      }
      j ^= bit;
      if (i < j) {
        std::swap(a[i], a[j]);
      }
    }
    const double sign = inverse ? 1.0 : -1.0;
    for (size_t len = 2; len <= n; len <<= 1u) {
      const size_t half = len >> 1u;
      const double ang = sign * (kTwoPi / static_cast<double>(len));
      const std::complex<double> wlen(std::cos(ang), std::sin(ang));
      for (size_t i = 0; i < n; i += len) {
        std::complex<double> w(1.0, 0.0);
        for (size_t k = 0; k < half; ++k) {
          const std::complex<double> u = a[i + k];
          const std::complex<double> v = a[i + k + half] * w;
          a[i + k] = u + v;
          a[i + k + half] = u - v;
          w *= wlen;
        }
      }
    }
    if (inverse) {
      const double inv_n = 1.0 / static_cast<double>(n);
      for (auto& c : a) {
        c *= inv_n;
      }
    }
  }

  static void apply_min_phase_transform(std::vector<float>& ir) {
    if (ir.empty()) {
      return;
    }
    const size_t orig_len = ir.size();
    size_t n = 16384;
    while (n < 4 * orig_len && n < 131072) {
      n <<= 1u;
    }
    std::vector<std::complex<double>> spec(n, std::complex<double>(0.0, 0.0));
    for (size_t i = 0; i < orig_len && i < n; ++i) {
      spec[i] = std::complex<double>(static_cast<double>(ir[i]), 0.0);
    }
    fft_radix2(spec, false);

    double max_mag = 0.0;
    for (size_t k = 0; k < n; ++k) {
      max_mag = std::max(max_mag, std::abs(spec[k]));
    }
    const double eps = std::max(1.0e-12, 1.0e-8 * max_mag);
    for (size_t k = 0; k < n; ++k) {
      spec[k] = std::complex<double>(std::log(std::max(std::abs(spec[k]), eps)), 0.0);
    }
    fft_radix2(spec, true);

    std::vector<std::complex<double>> causal(n, std::complex<double>(0.0, 0.0));
    causal[0] = std::complex<double>(spec[0].real(), 0.0);
    const size_t half = n >> 1u;
    for (size_t i = 1; i < half; ++i) {
      causal[i] = std::complex<double>(2.0 * spec[i].real(), 0.0);
    }
    causal[half] = std::complex<double>(spec[half].real(), 0.0);
    fft_radix2(causal, false);
    for (size_t k = 0; k < n; ++k) {
      causal[k] = std::exp(causal[k]);
    }
    fft_radix2(causal, true);

    const size_t out_len = std::min(orig_len, kMaxIrSamples);
    ir.resize(out_len);
    for (size_t i = 0; i < out_len; ++i) {
      ir[i] = static_cast<float>(causal[i].real());
    }

    const size_t fade = std::min<size_t>(64, out_len);
    for (size_t k = 0; k < fade; ++k) {
      const double w = 0.5 * (1.0 + std::cos(kPi * static_cast<double>(k + 1) / static_cast<double>(fade)));
      ir[out_len - fade + k] = static_cast<float>(static_cast<double>(ir[out_len - fade + k]) * w);
    }

    // Ensure positive polarity and align peak to sample 6 (matching factory MPT IRs)
    size_t pk_idx = 0;
    float pk_abs = 0.0f;
    const size_t scan_lim = std::min<size_t>(32, out_len);
    for (size_t i = 0; i < scan_lim; ++i) {
      const float av = std::abs(ir[i]);
      if (av > pk_abs) {
        pk_abs = av;
        pk_idx = i;
      }
    }
    if (ir[pk_idx] < 0.0f) {
      for (float& v : ir) {
        v = -v;
      }
    }
    constexpr size_t kTargetPeak = 6;
    if (pk_idx < kTargetPeak && out_len > kTargetPeak) {
      const size_t sh = kTargetPeak - pk_idx;
      for (size_t i = out_len; i-- > sh;) {
        ir[i] = ir[i - sh];
      }
      for (size_t i = 0; i < sh; ++i) {
        ir[i] = 0.0f;
      }
    } else if (pk_idx > kTargetPeak && pk_idx < out_len) {
      const size_t sh = pk_idx - kTargetPeak;
      for (size_t i = 0; i + sh < out_len; ++i) {
        ir[i] = ir[i + sh];
      }
      for (size_t i = out_len - sh; i < out_len; ++i) {
        ir[i] = 0.0f;
      }
    }
  }

  struct CabSlot {
    bool valid = false;
    bool is_mono = true;
    bool is_nam = false;
    size_t ir_len = 0;
    bool dirty_l = false;
    bool dirty_r = false;
    fftconvolver::TwoStageFFTConvolver conv_l;
    fftconvolver::TwoStageFFTConvolver conv_r;
  };

  // Allocation-free zero flush clearing TwoStageFFTConvolver overlap-add & tail state on reset(),
  // skipped for channels that have not processed audio since the previous reset.
  static void flush_slot_buffers(CabSlot* slot) noexcept {
    if (!slot || !slot->valid || slot->is_nam) {
      return;
    }
    const bool need_l = slot->dirty_l;
    const bool need_r = slot->dirty_r;
    if (!need_l && !need_r) {
      return;
    }
    std::array<float, kChunkSize> zero_in{};
    std::array<float, kChunkSize> sink{};
    const size_t flush_samples = std::min(slot->ir_len, kMaxIrSamples) + 3u * kTailBlockSize;
    size_t chunks = (flush_samples + kChunkSize - 1u) / kChunkSize;
    chunks = (chunks + 3u) & ~size_t(3u);  // align to kTailBlockSize (1024 = 4 * 256)
    for (size_t i = 0; i < chunks; ++i) {
      if (need_l) {
        slot->conv_l.process(zero_in.data(), sink.data(), kChunkSize);
      }
      if (need_r) {
        slot->conv_r.process(zero_in.data(), sink.data(), kChunkSize);
      }
    }
    slot->dirty_l = false;
    slot->dirty_r = false;
  }

  static uint16_t read_u16_le(const uint8_t* p) noexcept {
    return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
  }

  static uint32_t read_u32_le(const uint8_t* p) noexcept {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
  }

  static bool parse_wav(const std::filesystem::path& path, RawIrData& out) {
    std::ifstream ifs(path, std::ios::binary | std::ios::ate);
    if (!ifs.is_open()) {
      return false;
    }
    const std::streamsize size = ifs.tellg();
    if (size < 44 || size > 64 * 1024 * 1024) {
      return false;
    }
    ifs.seekg(0, std::ios::beg);
    std::vector<uint8_t> bytes(static_cast<size_t>(size));
    if (!ifs.read(reinterpret_cast<char*>(bytes.data()), size)) {
      return false;
    }

    if (std::memcmp(bytes.data(), "RIFF", 4) != 0 ||
        std::memcmp(bytes.data() + 8, "WAVE", 4) != 0) {
      return false;
    }

    uint16_t audio_fmt = 0;
    uint16_t channels = 0;
    uint32_t sample_rate = 0;
    uint16_t bits_per_sample = 0;
    uint16_t block_align = 0;
    const uint8_t* data_ptr = nullptr;
    uint32_t data_bytes = 0;

    size_t pos = 12;
    while (pos + 8 <= bytes.size()) {
      const uint8_t* hdr = bytes.data() + pos;
      const uint32_t chunk_sz = read_u32_le(hdr + 4);
      const size_t payload_pos = pos + 8;
      if (payload_pos + chunk_sz > bytes.size()) {
        break;
      }

      if (std::memcmp(hdr, "fmt ", 4) == 0 && chunk_sz >= 16) {
        const uint8_t* fmt = bytes.data() + payload_pos;
        audio_fmt = read_u16_le(fmt + 0);
        channels = read_u16_le(fmt + 2);
        sample_rate = read_u32_le(fmt + 4);
        block_align = read_u16_le(fmt + 12);
        bits_per_sample = read_u16_le(fmt + 14);
        if (audio_fmt == 0xFFFE && chunk_sz >= 40) {
          audio_fmt = read_u16_le(fmt + 24);
        }
      } else if (std::memcmp(hdr, "data", 4) == 0) {
        data_ptr = bytes.data() + payload_pos;
        data_bytes = chunk_sz;
        break;
      }
      pos = payload_pos + chunk_sz + (chunk_sz & 1u);
    }

    if (!data_ptr || data_bytes == 0 || (channels != 1 && channels != 2) || sample_rate == 0 ||
        block_align == 0) {
      return false;
    }

    const size_t total_frames = data_bytes / block_align;
    if (total_frames == 0) {
      return false;
    }

    const size_t max_raw_frames = std::min(total_frames, size_t(262144));
    out.samples.resize(max_raw_frames * channels);
    out.channels = channels;
    out.src_sr = static_cast<double>(sample_rate);

    const uint32_t bps_bytes = bits_per_sample / 8u;
    if (audio_fmt == 1 && bits_per_sample == 16 && block_align >= channels * 2) {
      for (size_t f = 0; f < max_raw_frames; ++f) {
        for (uint16_t c = 0; c < channels; ++c) {
          const uint8_t* p = data_ptr + f * block_align + c * 2;
          const int16_t v = static_cast<int16_t>(read_u16_le(p));
          out.samples[f * channels + c] = static_cast<float>(v) / 32768.0f;
        }
      }
    } else if (audio_fmt == 1 && bits_per_sample == 24 && block_align >= channels * 3) {
      for (size_t f = 0; f < max_raw_frames; ++f) {
        for (uint16_t c = 0; c < channels; ++c) {
          const uint8_t* p = data_ptr + f * block_align + c * 3;
          int32_t v = static_cast<int32_t>(p[0]) | (static_cast<int32_t>(p[1]) << 8) |
                      (static_cast<int32_t>(p[2]) << 16);
          if (v & 0x800000) {
            v |= static_cast<int32_t>(0xFF000000u);
          }
          out.samples[f * channels + c] = static_cast<float>(v) / 8388608.0f;
        }
      }
    } else if (audio_fmt == 1 && bits_per_sample == 32 && block_align >= channels * 4) {
      for (size_t f = 0; f < max_raw_frames; ++f) {
        for (uint16_t c = 0; c < channels; ++c) {
          const uint8_t* p = data_ptr + f * block_align + c * 4;
          const int32_t v = static_cast<int32_t>(read_u32_le(p));
          out.samples[f * channels + c] = static_cast<float>(static_cast<double>(v) / 2147483648.0);
        }
      }
    } else if (audio_fmt == 3 && bits_per_sample == 32 && bps_bytes == 4 &&
               block_align >= channels * 4) {
      for (size_t f = 0; f < max_raw_frames; ++f) {
        for (uint16_t c = 0; c < channels; ++c) {
          const uint8_t* p = data_ptr + f * block_align + c * 4;
          uint32_t u = read_u32_le(p);
          float fv = 0.0f;
          std::memcpy(&fv, &u, sizeof(float));
          out.samples[f * channels + c] = std::isfinite(fv) ? fv : 0.0f;
        }
      }
    } else {
      return false;
    }

    out.valid = true;
    return true;
  }

  // Exact 16-tap Blackman-windowed sinc resampler + REAVERB_M18 gain matching RT_Cab_Loader_Dual.jsfx.
  static void resample_ir(const RawIrData& raw,
                          double dst_sr,
                          std::vector<float>& out_l,
                          std::vector<float>& out_r) {
    const size_t n_smp = raw.samples.size() / raw.channels;
    const bool mono_flag = (raw.channels == 1);
    const double src_sr = (raw.src_sr > 0.0) ? raw.src_sr : dst_sr;

    constexpr double kCD = 0.9135454576426009;
    constexpr double kSD = 0.40673664307580015;

    if (std::abs(src_sr - dst_sr) > 1.0) {
      const double rs_ratio = src_sr / dst_sr;
      const size_t rs_len =
          std::min(kMaxIrSamples, static_cast<size_t>(std::floor(static_cast<double>(n_smp) / rs_ratio + 0.5)));
      out_l.resize(rs_len);
      if (!mono_flag) {
        out_r.resize(rs_len);
      } else {
        out_r.clear();
      }

      for (size_t k = 0; k < rs_len; ++k) {
        const double pos_s = static_cast<double>(k) * rs_ratio;
        const double idx_d = std::floor(pos_s);
        const int64_t idx_s = static_cast<int64_t>(idx_d);
        const double f = pos_s - idx_d;
        const double s_pif = std::sin(kPi * f);
        const double th0 = (kTwoPi * (0.5 - f)) / 15.0;
        double cw = std::cos(th0);
        double sw_r = std::sin(th0);
        double sgn = 1.0;
        double acc_l = 0.0;
        double acc_r = 0.0;
        double w_sum = 0.0;

        for (int m = -7; m <= 8; ++m) {
          const int64_t si = idx_s + m;
          const double d = static_cast<double>(m) - f;
          const double u = d + 7.5;
          if (u > 0.0 && u < 15.0) {
            const double win = 0.34 - 0.5 * cw + 0.16 * cw * cw;
            const double sw = (std::abs(d) < 1.0e-6) ? win : win * (sgn * s_pif) / (kPi * d);
            w_sum += sw;
            if (si >= 0 && static_cast<size_t>(si) < n_smp) {
              const size_t base = static_cast<size_t>(si) * raw.channels;
              acc_l += static_cast<double>(raw.samples[base]) * sw;
              if (!mono_flag) {
                acc_r += static_cast<double>(raw.samples[base + 1]) * sw;
              }
            }
          }
          const double cw_n = cw * kCD - sw_r * kSD;
          sw_r = sw_r * kCD + cw * kSD;
          cw = cw_n;
          sgn = -sgn;
        }

        const double g_sc = (w_sum != 0.0) ? (kReaverbM18 * rs_ratio / w_sum) : 0.0;
        out_l[k] = static_cast<float>(acc_l * g_sc);
        if (!mono_flag) {
          out_r[k] = static_cast<float>(acc_r * g_sc);
        }
      }
    } else {
      const size_t rs_len = std::min(kMaxIrSamples, n_smp);
      out_l.resize(rs_len);
      if (!mono_flag) {
        out_r.resize(rs_len);
      } else {
        out_r.clear();
      }
      for (size_t k = 0; k < rs_len; ++k) {
        const size_t base = k * raw.channels;
        out_l[k] = static_cast<float>(static_cast<double>(raw.samples[base]) * kReaverbM18);
        if (!mono_flag) {
          out_r[k] = static_cast<float>(static_cast<double>(raw.samples[base + 1]) * kReaverbM18);
        }
      }
    }
  }

  static bool is_nam_extension(const std::filesystem::path& path) {
    std::string ext = path.extension().string();
    for (char& ch : ext) {
      ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return ext == ".nam" || ext == ".json";
  }

  bool load_ir_file(const std::filesystem::path& path, bool is_a) {
    retired_.drain();
    if (path.empty()) {
      if (is_a) {
        clear_ir_a();
      } else {
        clear_ir_b();
      }
      return true;
    }
    if (is_nam_extension(path)) {
      NamSlot& nam_slot = is_a ? nam_a_ : nam_b_;
      if (!nam_slot.load_from_file(path)) {
        return false;
      }
      if (is_a) {
        raw_a_ = {};
      } else {
        raw_b_ = {};
      }
      auto slot = std::make_unique<CabSlot>();
      slot->valid = true;
      slot->is_mono = true;
      slot->is_nam = true;
      publish_slot(slot.release(), is_a);
      return true;
    }
    RawIrData raw;
    if (!parse_wav(path, raw)) {
      return false;
    }
    if (is_a) {
      raw_a_ = std::move(raw);
      return rebuild_slot_from_raw(raw_a_, true);
    }
    raw_b_ = std::move(raw);
    return rebuild_slot_from_raw(raw_b_, false);
  }

  bool load_ir_samples(const float* samples_interleaved,
                       size_t num_frames,
                       uint32_t channels,
                       double src_sr,
                       bool is_a,
                       bool is_factory_mpt) {
    retired_.drain();
    if (!samples_interleaved || num_frames == 0 || (channels != 1 && channels != 2) ||
        !(src_sr > 0.0)) {
      return false;
    }
    RawIrData raw;
    raw.valid = true;
    raw.is_factory_mpt = is_factory_mpt;
    raw.channels = channels;
    raw.src_sr = src_sr;
    const size_t clamped = std::min(num_frames, size_t(262144));
    raw.samples.assign(samples_interleaved, samples_interleaved + clamped * channels);
    if (is_a) {
      raw_a_ = std::move(raw);
      return rebuild_slot_from_raw(raw_a_, true);
    }
    raw_b_ = std::move(raw);
    return rebuild_slot_from_raw(raw_b_, false);
  }

  bool rebuild_slot_from_raw(const RawIrData& raw, bool is_a) {
    built_align_state_ = align_enabled_;
    std::vector<float> ir_l;
    std::vector<float> ir_r;
    resample_ir(raw, sample_rate_, ir_l, ir_r);
    if (ir_l.empty()) {
      return false;
    }
    if (align_enabled_ && !raw.is_factory_mpt) {
      apply_min_phase_transform(ir_l);
      if (raw.channels == 2 && !ir_r.empty()) {
        apply_min_phase_transform(ir_r);
      }
    }

    // Auto-normalize external/Tone3000 WAV IRs by L2 energy to match the exact factory IR
    // reference (0.18995 = -14.43 dB after REAVERB_M18), preventing +/-12 dB jumps when
    // auditioning user or Tone3000 IRs. Factory IRs are already pre-normalized at pack time.
    if (!raw.is_factory_mpt) {
      constexpr double kFactoryIrTargetL2 = 0.18995;
      double sum_sq = 0.0;
      for (float s : ir_l) {
        sum_sq += static_cast<double>(s) * static_cast<double>(s);
      }
      if (raw.channels == 2 && !ir_r.empty()) {
        double sum_sq_r = 0.0;
        for (float s : ir_r) {
          sum_sq_r += static_cast<double>(s) * static_cast<double>(s);
        }
        sum_sq = 0.5 * (sum_sq + sum_sq_r);
      }
      const double cur_l2 = std::sqrt(sum_sq);
      if (cur_l2 > 1.0e-6) {
        const double gain_db = std::clamp(20.0 * std::log10(kFactoryIrTargetL2 / cur_l2), -24.0, 24.0);
        const float g = static_cast<float>(db_to_linear(gain_db));
        for (float& s : ir_l) s *= g;
        if (raw.channels == 2 && !ir_r.empty()) {
          for (float& s : ir_r) s *= g;
        }
      }
    }

    auto slot = std::make_unique<CabSlot>();
    slot->is_mono = (raw.channels == 1);
    slot->ir_len = ir_l.size();
    if (!slot->conv_l.init(kHeadBlockSize, kTailBlockSize, ir_l.data(), ir_l.size())) {
      return false;
    }
    const std::vector<float>& rhs = slot->is_mono ? ir_l : ir_r;
    if (!slot->conv_r.init(kHeadBlockSize, kTailBlockSize, rhs.data(), rhs.size())) {
      return false;
    }
    slot->valid = true;
    publish_slot(slot.release(), is_a);
    return true;
  }

  void publish_slot(CabSlot* next, bool is_a) noexcept {
    std::atomic<CabSlot*>& pending = is_a ? pending_a_ : pending_b_;
    CabSlot* prev = pending.exchange(next, std::memory_order_acq_rel);
    delete prev;
  }

  static void run_slot(CabSlot* slot,
                       NamSlot& nam_slot,
                       bool mono_mode,
                       const float* in_l,
                       const float* in_r,
                       float* out_l,
                       float* out_r,
                       uint32_t chunk) noexcept {
    if (!slot || !slot->valid) {
      std::memcpy(out_l, in_l, chunk * sizeof(float));
      if (!mono_mode) {
        std::memcpy(out_r, in_r, chunk * sizeof(float));
      }
      return;
    }
    if (slot->is_nam) {
      nam_slot.process(in_l, mono_mode ? in_l : in_r, out_l, out_r, chunk, 1.0, 1.0);
      return;
    }
    slot->conv_l.process(in_l, out_l, chunk);
    slot->dirty_l = true;
    if (!mono_mode) {
      slot->conv_r.process(in_r, out_r, chunk);
      slot->dirty_r = true;
    }
  }

  void process_chunk(const float* in_l,
                     const float* in_r,
                     float* out_l,
                     float* out_r,
                     uint32_t chunk) noexcept {
    bool any_non_silent = false;
    bool chunk_stereo = false;
    for (uint32_t i = 0; i < chunk; ++i) {
      const float sl = sanitize_sample(in_l[i]);
      const float sr = sanitize_sample(in_r[i]);
      raw_in_l_[i] = sl;
      raw_in_r_[i] = sr;
      if (std::abs(sl) >= kSleepThreshold || std::abs(sr) >= kSleepThreshold) {
        any_non_silent = true;
      }
      if (std::abs(sl - sr) > 1.0e-6f) {
        chunk_stereo = true;
      }
    }

    if (any_non_silent) {
      is_sleeping_ = false;
      sleep_cnt_ = 0;
    }

    const bool has_stereo_ir =
        (active_a_ && active_a_->valid && !active_a_->is_mono) ||
        (active_b_ && active_b_->valid && !active_b_->is_mono) ||
        (fading_a_ && fading_a_->valid && !fading_a_->is_mono) ||
        (fading_b_ && fading_b_->valid && !fading_b_->is_mono);

    if ((chunk_stereo || has_stereo_ir) && mono_mode_) {
      mono_mode_ = false;
      if (had_mono_signal_) {
        hp_state_[1] = hp_state_[0];
        lp_state_[1] = lp_state_[0];
        stereo_warm_len_ = static_cast<uint32_t>(std::max(1.0, std::round(0.010 * sample_rate_)));
        stereo_warm_pos_ = 0;
      } else {
        stereo_warm_len_ = 0;
        stereo_warm_pos_ = 0;
      }
    }

    const double target_mix = enabled_ ? 1.0 : 0.0;
    const double target_cab_b_en = cab_b_enabled_ ? 1.0 : 0.0;
    const double target_blend = blend_pct_ * 0.01;
    const double target_phase = phase_b_invert_ ? -1.0 : 1.0;
    const double target_level = db_to_linear(level_db_);

    if (is_sleeping_) {
      for (uint32_t i = 0; i < chunk; ++i) {
        const double wet_mix = mix_smoother_.next(target_mix);
        cab_b_en_smoother_.next(target_cab_b_en);
        blend_smoother_.next(target_blend);
        phase_b_smoother_.next(target_phase);
        low_cut_smoother_.next(low_cut_hz_);
        hi_cut_smoother_.next(hi_cut_hz_);
        room_smoother_.next(room_pct_);
        level_smoother_.next(target_level);
        out_l[i] = static_cast<float>(raw_in_l_[i] * (1.0 - wet_mix));
        out_r[i] = static_cast<float>(raw_in_r_[i] * (1.0 - wet_mix));
      }
      if (fade_a_pos_ < fade_a_len_) {
        fade_a_pos_ = fade_a_len_;
        if (fading_a_) {
          retired_.retire(fading_a_);
          fading_a_ = nullptr;
        }
      }
      if (fade_b_pos_ < fade_b_len_) {
        fade_b_pos_ = fade_b_len_;
        if (fading_b_) {
          retired_.retire(fading_b_);
          fading_b_ = nullptr;
        }
      }
      return;
    }

    if (any_non_silent && mono_mode_) {
      had_mono_signal_ = true;
    }

    const bool a_valid = active_a_ && active_a_->valid;
    const bool b_valid = active_b_ && active_b_->valid;
    const bool a_fading = fading_a_ && fading_a_->valid && fade_a_pos_ < fade_a_len_;
    const bool b_fading = fading_b_ && fading_b_->valid && fade_b_pos_ < fade_b_len_;

    const double eff_b_target = target_blend * target_cab_b_en;
    const double eff_b_cur = blend_smoother_.value * cab_b_en_smoother_.value;
    const bool need_a = (a_valid || a_fading) &&
                        (!b_valid || eff_b_cur < 0.9999 || eff_b_target < 0.9999);
    const bool need_b = (b_valid || b_fading) &&
                        (!a_valid || eff_b_cur > 0.0001 || eff_b_target > 0.0001);

    if (need_a) {
      run_slot(active_a_, nam_a_, mono_mode_, raw_in_l_.data(), raw_in_r_.data(), buf_a_l_.data(),
               buf_a_r_.data(), chunk);
      if (a_fading) {
        run_slot(fading_a_, nam_a_, mono_mode_, raw_in_l_.data(), raw_in_r_.data(), fade_buf_l_.data(),
                 fade_buf_r_.data(), chunk);
        const double inv_len = 1.0 / static_cast<double>(std::max(1u, fade_a_len_));
        for (uint32_t i = 0; i < chunk; ++i) {
          const float alpha = static_cast<float>(
              std::min(1.0, static_cast<double>(fade_a_pos_ + i + 1) * inv_len));
          buf_a_l_[i] = fade_buf_l_[i] + alpha * (buf_a_l_[i] - fade_buf_l_[i]);
          if (!mono_mode_) {
            buf_a_r_[i] = fade_buf_r_[i] + alpha * (buf_a_r_[i] - fade_buf_r_[i]);
          }
        }
        fade_a_pos_ += chunk;
        if (fade_a_pos_ >= fade_a_len_) {
          retired_.retire(fading_a_);
          fading_a_ = nullptr;
        }
      } else if (fading_a_) {
        retired_.retire(fading_a_);
        fading_a_ = nullptr;
      }
    } else if (fading_a_) {
      fade_a_pos_ = fade_a_len_;
      retired_.retire(fading_a_);
      fading_a_ = nullptr;
    }

    if (need_b) {
      run_slot(active_b_, nam_b_, mono_mode_, raw_in_l_.data(), raw_in_r_.data(), buf_b_l_.data(),
               buf_b_r_.data(), chunk);
      if (b_fading) {
        run_slot(fading_b_, nam_b_, mono_mode_, raw_in_l_.data(), raw_in_r_.data(), fade_buf_l_.data(),
                 fade_buf_r_.data(), chunk);
        const double inv_len = 1.0 / static_cast<double>(std::max(1u, fade_b_len_));
        for (uint32_t i = 0; i < chunk; ++i) {
          const float alpha = static_cast<float>(
              std::min(1.0, static_cast<double>(fade_b_pos_ + i + 1) * inv_len));
          buf_b_l_[i] = fade_buf_l_[i] + alpha * (buf_b_l_[i] - fade_buf_l_[i]);
          if (!mono_mode_) {
            buf_b_r_[i] = fade_buf_r_[i] + alpha * (buf_b_r_[i] - fade_buf_r_[i]);
          }
        }
        fade_b_pos_ += chunk;
        if (fade_b_pos_ >= fade_b_len_) {
          retired_.retire(fading_b_);
          fading_b_ = nullptr;
        }
      } else if (fading_b_) {
        retired_.retire(fading_b_);
        fading_b_ = nullptr;
      }
    } else if (fading_b_) {
      fade_b_pos_ = fade_b_len_;
      retired_.retire(fading_b_);
      fading_b_ = nullptr;
    }

    bool chunk_quiet = !any_non_silent;
    for (uint32_t i = 0; i < chunk; ++i) {
      const bool tone_moving =
          !low_cut_smoother_.settled(low_cut_hz_) || !hi_cut_smoother_.settled(hi_cut_hz_);
      const double wet_mix = mix_smoother_.next(target_mix);
      const double cab_b_en = cab_b_en_smoother_.next(target_cab_b_en);
      const double b = blend_smoother_.next(target_blend) * cab_b_en;
      const double phase_b = phase_b_smoother_.next(target_phase);
      const double lc_cur = low_cut_smoother_.next(low_cut_hz_);
      const double hc_cur = hi_cut_smoother_.next(hi_cut_hz_);
      const double room_cur = room_smoother_.next(room_pct_);
      const double level_cur = level_smoother_.next(target_level);
      if (tone_moving && (i & 31u) == 0u) {
        update_tone_coeffs(lc_cur, hc_cur);
      }

      double cab_l = raw_in_l_[i];
      double cab_r = raw_in_r_[i];
      if (need_a && need_b) {
        const double w_a = 1.0 - b;
        const double w_b = phase_b * b;
        cab_l = w_a * static_cast<double>(buf_a_l_[i]) + w_b * static_cast<double>(buf_b_l_[i]);
        if (!mono_mode_) {
          cab_r = w_a * static_cast<double>(buf_a_r_[i]) + w_b * static_cast<double>(buf_b_r_[i]);
        }
      } else if (need_a) {
        cab_l = static_cast<double>(buf_a_l_[i]);
        if (!mono_mode_) {
          cab_r = static_cast<double>(buf_a_r_[i]);
        }
      } else if (need_b) {
        cab_l = phase_b * static_cast<double>(buf_b_l_[i]);
        if (!mono_mode_) {
          cab_r = phase_b * static_cast<double>(buf_b_r_[i]);
        }
      }

      if (lc_on_) {
        cab_l = hp_state_[0].process(cab_l, hp_coeffs_);
      }
      if (hc_on_) {
        cab_l = lp_state_[0].process(cab_l, lp_coeffs_);
      }
      if (mono_mode_) {
        cab_r = cab_l;
      } else {
        if (lc_on_) {
          cab_r = hp_state_[1].process(cab_r, hp_coeffs_);
        }
        if (hc_on_) {
          cab_r = lp_state_[1].process(cab_r, lp_coeffs_);
        }
        if (stereo_warm_pos_ < stereo_warm_len_) {
          const double alpha = std::min(
              1.0, static_cast<double>(stereo_warm_pos_ + i + 1) /
                       static_cast<double>(std::max(1u, stereo_warm_len_)));
          cab_r = cab_l + alpha * (cab_r - cab_l);
        }
      }

      // True-bypass compact studio Room ambience when room <= 0.01%
      if (room_cur > 0.01) {
        double rm_l = 0.0;
        double rm_r = 0.0;
        process_room_sample(0.5 * (cab_l + cab_r), rm_l, rm_r);
        const double rn = std::clamp(room_cur * 0.01, 0.0, 1.0);
        const double rm_wet = 0.36 * std::pow(rn, 1.35);
        cab_l += rm_wet * rm_l;
        cab_r += rm_wet * rm_r;
      }

      cab_l = sanitize_double(cab_l * level_cur);
      cab_r = sanitize_double(cab_r * level_cur);
      if (std::abs(cab_l) >= kSleepThreshold || std::abs(cab_r) >= kSleepThreshold) {
        chunk_quiet = false;
      }

      out_l[i] = static_cast<float>(static_cast<double>(raw_in_l_[i]) +
                                    wet_mix * (cab_l - static_cast<double>(raw_in_l_[i])));
      out_r[i] = static_cast<float>(static_cast<double>(raw_in_r_[i]) +
                                    wet_mix * (cab_r - static_cast<double>(raw_in_r_[i])));
    }
    if (!mono_mode_ && stereo_warm_pos_ < stereo_warm_len_) {
      stereo_warm_pos_ = std::min(stereo_warm_len_, stereo_warm_pos_ + chunk);
    }

    if (chunk_quiet) {
      sleep_cnt_ += chunk;
      if (sleep_cnt_ >= sleep_hold_) {
        is_sleeping_ = true;
        mono_mode_ = true;
        had_mono_signal_ = false;
        hp_state_[0].reset();
        hp_state_[1].reset();
        lp_state_[0].reset();
        lp_state_[1].reset();
        room_reset();
      }
    } else {
      sleep_cnt_ = 0;
    }
  }

  static constexpr size_t kRoomErMask = 8191u;
  static constexpr size_t kRoomFdnMask = 16383u;

  void setup_room_delays() noexcept {
    static constexpr double kErMsL[4] = {4.1, 7.9, 12.3, 17.8};
    static constexpr double kErMsR[4] = {5.3, 9.7, 14.3, 19.6};
    static constexpr double kFdnMs[4] = {28.3, 35.7, 43.1, 52.9};
    for (size_t k = 0; k < 4; ++k) {
      er_tap_l_[k] = static_cast<size_t>(std::clamp(std::round(kErMsL[k] * 0.001 * sample_rate_), 4.0, 8180.0));
      er_tap_r_[k] = static_cast<size_t>(std::clamp(std::round(kErMsR[k] * 0.001 * sample_rate_), 4.0, 8180.0));
      fdn_len_[k] = static_cast<size_t>(std::clamp(std::round(kFdnMs[k] * 0.001 * sample_rate_), 16.0, 16370.0));
    }
    room_hp_coeffs_ = BiquadCoeffs::make_hp2(sample_rate_, 180.0, 0.7071);
    room_lp_coeffs_ = BiquadCoeffs::make_lp2(sample_rate_, 5400.0, 0.7071);
    room_damp_g_ = std::exp(-kTwoPi * 4200.0 / sample_rate_);
  }

  void room_reset() noexcept {
    if (!room_dirty_) {
      return;
    }
    std::fill(room_er_buf_.begin(), room_er_buf_.end(), 0.0);
    for (auto& d : room_fdn_buf_) {
      std::fill(d.begin(), d.end(), 0.0);
    }
    room_damp_z_.fill(0.0);
    room_er_w_ = 0;
    room_fdn_w_.fill(0);
    room_hp_state_.reset();
    room_lp_state_.reset();
    room_dirty_ = false;
  }

  void process_room_sample(double mono_in, double& out_rm_l, double& out_rm_r) noexcept {
    room_dirty_ = true;
    double s = room_hp_state_.process(mono_in + kAntiDenorm, room_hp_coeffs_);
    s = room_lp_state_.process(s, room_lp_coeffs_);

    room_er_buf_[room_er_w_] = s;
    const double er_l = 0.40 * room_er_buf_[(room_er_w_ - er_tap_l_[0]) & kRoomErMask] -
                        0.32 * room_er_buf_[(room_er_w_ - er_tap_l_[1]) & kRoomErMask] +
                        0.26 * room_er_buf_[(room_er_w_ - er_tap_l_[2]) & kRoomErMask] -
                        0.18 * room_er_buf_[(room_er_w_ - er_tap_l_[3]) & kRoomErMask];
    const double er_r = -0.38 * room_er_buf_[(room_er_w_ - er_tap_r_[0]) & kRoomErMask] +
                        0.34 * room_er_buf_[(room_er_w_ - er_tap_r_[1]) & kRoomErMask] -
                        0.25 * room_er_buf_[(room_er_w_ - er_tap_r_[2]) & kRoomErMask] +
                        0.20 * room_er_buf_[(room_er_w_ - er_tap_r_[3]) & kRoomErMask];
    room_er_w_ = (room_er_w_ + 1u) & kRoomErMask;

    // 4-channel Hadamard compact FDN (~48ms studio tail)
    double fdn_out[4]{};
    for (size_t k = 0; k < 4; ++k) {
      const size_t r = (room_fdn_w_[k] - fdn_len_[k]) & kRoomFdnMask;
      const double d = room_fdn_buf_[k][r];
      room_damp_z_[k] = d * (1.0 - room_damp_g_) + room_damp_z_[k] * room_damp_g_;
      fdn_out[k] = room_damp_z_[k];
    }
    const double a = fdn_out[0] + fdn_out[1];
    const double b = fdn_out[0] - fdn_out[1];
    const double c = fdn_out[2] + fdn_out[3];
    const double d = fdn_out[2] - fdn_out[3];
    const double h0 = 0.5 * (a + c);
    const double h1 = 0.5 * (b + d);
    const double h2 = 0.5 * (a - c);
    const double h3 = 0.5 * (b - d);
    const double fb = 0.42;
    const double h[4] = {h0, h1, h2, h3};
    const double inject = 0.45 * s + 0.35 * (er_l + er_r) * 0.5;
    for (size_t k = 0; k < 4; ++k) {
      room_fdn_buf_[k][room_fdn_w_[k]] = inject + fb * h[k];
      room_fdn_w_[k] = (room_fdn_w_[k] + 1u) & kRoomFdnMask;
    }

    const double tail_l = 0.55 * (fdn_out[0] - fdn_out[1] + fdn_out[2] - fdn_out[3]);
    const double tail_r = 0.55 * (fdn_out[0] + fdn_out[1] - fdn_out[2] - fdn_out[3]);
    out_rm_l = 0.65 * er_l + 0.55 * tail_l;
    out_rm_r = 0.65 * er_r + 0.55 * tail_r;
  }

  void update_tone_coeffs(double lc_hz, double hc_hz) noexcept {
    lc_on_ = lc_hz > 21.0;
    hc_on_ = hc_hz < 19900.0;
    hp_coeffs_ = BiquadCoeffs::make_hp2(sample_rate_, std::clamp(lc_hz, 20.0, sample_rate_ * 0.45));
    lp_coeffs_ =
        BiquadCoeffs::make_lp2(sample_rate_, std::clamp(hc_hz, 200.0, sample_rate_ * 0.45));
    sleep_hold_ = static_cast<uint32_t>(std::max(64.0, std::floor(0.5 * sample_rate_)));
  }

  double sample_rate_ = 48000.0;
  bool enabled_ = true;
  bool cab_b_enabled_ = false;
  double blend_pct_ = 0.0;
  double low_cut_hz_ = 20.0;
  double hi_cut_hz_ = 20000.0;
  double room_pct_ = 0.0;
  double level_db_ = 0.0;
  bool phase_b_invert_ = false;
  bool align_enabled_ = true;
  bool built_align_state_ = true;

  OnePoleSmoother mix_smoother_;
  OnePoleSmoother cab_b_en_smoother_;
  OnePoleSmoother blend_smoother_;
  OnePoleSmoother phase_b_smoother_;
  OnePoleSmoother low_cut_smoother_;
  OnePoleSmoother hi_cut_smoother_;
  OnePoleSmoother room_smoother_;
  OnePoleSmoother level_smoother_;

  bool lc_on_ = false;
  bool hc_on_ = false;
  BiquadCoeffs hp_coeffs_;
  BiquadCoeffs lp_coeffs_;
  BiquadState hp_state_[2]{};
  BiquadState lp_state_[2]{};

  BiquadCoeffs room_hp_coeffs_;
  BiquadCoeffs room_lp_coeffs_;
  BiquadState room_hp_state_{};
  BiquadState room_lp_state_{};
  std::array<double, 8192> room_er_buf_{};
  bool room_dirty_ = true;
  std::array<std::array<double, 16384>, 4> room_fdn_buf_{};
  std::array<double, 4> room_damp_z_{};
  std::array<size_t, 4> er_tap_l_{200, 380, 590, 850};
  std::array<size_t, 4> er_tap_r_{254, 466, 686, 940};
  std::array<size_t, 4> fdn_len_{1358, 1714, 2069, 2539};
  size_t room_er_w_ = 0;
  std::array<size_t, 4> room_fdn_w_{};
  double room_damp_g_ = 0.5;

  std::array<float, kChunkSize> raw_in_l_{};
  std::array<float, kChunkSize> raw_in_r_{};
  std::array<float, kChunkSize> buf_a_l_{};
  std::array<float, kChunkSize> buf_a_r_{};
  std::array<float, kChunkSize> buf_b_l_{};
  std::array<float, kChunkSize> buf_b_r_{};
  std::array<float, kChunkSize> fade_buf_l_{};
  std::array<float, kChunkSize> fade_buf_r_{};

  bool mono_mode_ = true;
  bool had_mono_signal_ = false;
  uint32_t stereo_warm_pos_ = 0;
  uint32_t stereo_warm_len_ = 0;
  uint32_t sleep_cnt_ = 0;
  uint32_t sleep_hold_ = 24000;
  bool is_sleeping_ = false;

  RawIrData raw_a_;
  RawIrData raw_b_;
  NamSlot nam_a_;
  NamSlot nam_b_;

  std::atomic<CabSlot*> pending_a_{nullptr};
  std::atomic<CabSlot*> pending_b_{nullptr};
  CabSlot* active_a_ = nullptr;
  CabSlot* active_b_ = nullptr;
  CabSlot* fading_a_ = nullptr;
  CabSlot* fading_b_ = nullptr;
  uint32_t fade_a_pos_ = 0;
  uint32_t fade_a_len_ = 0;
  uint32_t fade_b_pos_ = 0;
  uint32_t fade_b_len_ = 0;
  std::atomic<bool> has_a_{false};
  std::atomic<bool> has_b_{false};
  std::atomic<bool> is_nam_a_{false};
  std::atomic<bool> is_nam_b_{false};
  RetireRing<CabSlot, 64> retired_;
};

}  // namespace rt_amp::dsp
