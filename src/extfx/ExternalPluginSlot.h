#pragma once

#include "dsp/Biquad.h"
#include "extfx/ExternalPluginBackend.h"
#include "extfx/ExternalPluginTypes.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

namespace rt_amp::extfx {

// Lock-free, real-time safe External Plugin wrapper slot for ModularChain.
// Owns an atomic active ExternalPluginBackend with epoch/in-flight safe off-thread
// retirement (zero audio-thread allocations or locks), latency-aligned dry ring buffer,
// input/output trim, phase invert, parallel wet/dry mix, clickless 6 ms bypass,
// and an SPSC queue for Quick Knob parameter updates.
class ExternalPluginSlot {
 public:
  static constexpr uint32_t kDryRingCap = 8192;
  static constexpr uint32_t kParamQueueCap = 64;

  ExternalPluginSlot();
  ~ExternalPluginSlot();

  ExternalPluginSlot(const ExternalPluginSlot&) = delete;
  ExternalPluginSlot& operator=(const ExternalPluginSlot&) = delete;

  // Off-audio-thread lifecycle
  void prepare(double sample_rate, uint32_t max_block = 512) noexcept;
  void reset() noexcept;
  void snap_targets() noexcept;

  // Off-audio-thread backend swap (safe retirement of previous instance)
  void set_backend(std::unique_ptr<ExternalPluginBackend> backend);
  void clear_backend();
  bool has_backend() const noexcept {
    return active_backend_.load(std::memory_order_acquire) != nullptr;
  }

  // Audio-thread RT parameter setters
  void set_enabled(bool enabled) noexcept { enabled_ = enabled; }
  void set_input_db(double db) noexcept;
  void set_mix_pct(double pct) noexcept;
  void set_output_db(double db) noexcept;
  void set_phase_invert(bool inv) noexcept { phase_invert_ = inv; }
  void set_host_bpm(double bpm) noexcept { host_bpm_ = std::clamp(bpm, 20.0, 400.0); }

  // Enqueue a Quick Knob normalized value from UI / MIDI Learn / RT slot sync
  // (lock-free SPSC; safe to call from RT sync_slot_to_dsp or UI thread via slot params)
  void set_quick_knob_target(size_t knob_idx, bool bound, uint32_t param_id, double norm) noexcept;

  // Audio-thread processing (strictly lock-free & allocation-free)
  void process(float* in_out_l, float* in_out_r, uint32_t num_samples) noexcept;

  uint32_t latency_samples() const noexcept {
    return enabled_ ? cached_latency_.load(std::memory_order_relaxed) : 0u;
  }
  uint32_t raw_plugin_latency_samples() const noexcept {
    return cached_latency_.load(std::memory_order_relaxed);
  }

  // Off-audio-thread inspection / state sync (acquires meta_mutex_ only off audio thread)
  std::vector<ExternalParamInfo> list_parameters();
  double get_param_norm(uint32_t param_id);
  std::string format_param_value(uint32_t param_id, double norm);
  std::string save_state_base64();
  bool restore_state_base64(const std::string& b64);
  bool consume_dirty_flag();
  bool consume_latency_changed();
  bool consume_last_touched_param(uint32_t& out_id, std::string& out_name);
  void* create_vst3_plug_view();
  void* native_au_audio_unit();

  // Safely drain any retired backends once audio thread has exited older epochs
  void drain_retired();

 private:
  struct PendingKnobUpdate {
    uint32_t param_id = 0;
    double norm = 0.0;
  };

  struct RetiredBackend {
    ExternalPluginBackend* ptr = nullptr;
    uint64_t retire_epoch = 0;
  };

  void retire_backend_locked(ExternalPluginBackend* old_ptr);
  void drain_retired_locked();

  double sample_rate_ = 48000.0;
  uint32_t max_block_ = 512;
  bool enabled_ = true;
  bool phase_invert_ = false;
  double input_db_ = 0.0;
  double mix_pct_ = 100.0;
  double output_db_ = 0.0;
  double host_bpm_ = 120.0;

  dsp::OnePoleSmoother bypass_smoother_;
  dsp::OnePoleSmoother in_gain_smoother_;
  dsp::OnePoleSmoother out_gain_smoother_;
  dsp::OnePoleSmoother mix_smoother_;

  // Latency-aligned dry ring buffer (power-of-two capacity)
  std::array<float, kDryRingCap> dry_ring_l_{};
  std::array<float, kDryRingCap> dry_ring_r_{};
  uint32_t dry_write_pos_ = 0;

  // Scratch buffers for wet processing (max 256 chunk size, stack-safe member arrays)
  static constexpr uint32_t kMaxChunk = 512;
  std::array<float, kMaxChunk> wet_l_{};
  std::array<float, kMaxChunk> wet_r_{};
  std::array<float, kMaxChunk> dry_aligned_l_{};
  std::array<float, kMaxChunk> dry_aligned_r_{};

  // Quick Knob state mirrored into RT thread
  struct RtKnobSlot {
    std::atomic<bool> bound{false};
    std::atomic<uint32_t> param_id{0};
    std::atomic<double> norm{0.5};
    double last_sent_norm = -1.0;
    uint32_t last_sent_id = 0xFFFFFFFFu;
  };
  std::array<RtKnobSlot, kMaxQuickKnobs> rt_knobs_{};

  // Atomic backend pointer + epoch-based hazard counter (audio thread never locks)
  std::atomic<ExternalPluginBackend*> active_backend_{nullptr};
  std::atomic<uint64_t> rt_epoch_{0};
  std::atomic<uint32_t> rt_in_flight_{0};
  std::atomic<uint32_t> cached_latency_{0};

  std::mutex retire_mutex_;
  std::vector<RetiredBackend> retired_;
};

}  // namespace rt_amp::extfx
