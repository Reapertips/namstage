#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <vector>

namespace rt_amp::dsp {

enum class LooperState : uint8_t {
  Idle = 0,
  CountIn = 1,
  CountInAuto = 2,
  Recording = 3,
  Playing = 4,
  Standby = 5,  // Re-armed for Bar 1 after Scrap while other layers keep playing
};

enum class LooperCountInMode : uint8_t {
  Off = 0,
  OneBar = 1,
  TwoBars = 2,
  Auto = 3,  // Threshold-triggered with 250 ms pre-roll & nearest-beat click lock
};

enum class LooperClickMode : uint8_t {
  OnPlayAndRecord = 0,
  RecordAndCountInOnly = 1,
};

struct LooperClipSnapshot {
  uint64_t start_sample = 0;
  uint64_t src_offset = 0;
  uint64_t clip_length = 0;
  uint64_t rec_length = 0;
  uint64_t fade_in_samples = 0;
  uint64_t fade_out_samples = 0;
  bool reversed = false;
  int take_count = 0;
  int active_take = 0;
  std::array<char, 64> preset_id{};
  std::array<char, 64> preset_name{};
  std::array<char, 24> preset_tag{};
};

struct LooperLayerSnapshot {
  static constexpr int kMaxClipsPerLayer = 4;

  bool exists = false;
  bool has_audio = false;
  bool muted = false;
  bool solo = false;
  float volume = 1.0f;

  // Active clip geometry on the timeline (mirrored from clips[active_clip]).
  uint64_t start_sample = 0;
  uint64_t src_offset = 0;
  uint64_t clip_length = 0;
  uint64_t rec_length = 0;       // Total underlying recorded buffer length
  uint64_t length_samples = 0;   // End sample on timeline (start_sample + clip_length)
  uint64_t fade_in_samples = 0;
  uint64_t fade_out_samples = 0;
  bool reversed = false;

  // Smart Takes metadata for the active clip.
  int take_count = 0;
  int active_take = 0;

  // Multi-clip regions on this layer (each with its own takes & preset metadata).
  int clip_count = 0;
  int active_clip = 0;
  std::array<LooperClipSnapshot, kMaxClipsPerLayer> clips{};

  // Preset/Tone badge of the active clip (or uniform layer preset).
  std::array<char, 64> preset_id{};
  std::array<char, 64> preset_name{};
  std::array<char, 24> preset_tag{};
  bool has_mixed_presets = false;

  // Zero-jitter peaks mapped across [view_start_samples, view_end_samples].
  std::array<float, 256> peaks{};
};

struct LooperSnapshot {
  static constexpr int kMaxLayers = 8;
  static constexpr int kMaxClipsPerLayer = 4;
  static constexpr int kMaxTakesPerLayer = 4;
  static constexpr size_t kWaveformBins = 256;

  LooperState state = LooperState::Idle;
  double sample_rate = 48000.0;
  float bpm = 120.0f;
  int time_sig_num = 4;
  int time_sig_den = 4;
  bool sync_bpm_to_global = true;

  bool loop_enabled = true;
  bool metronome_enabled = true;
  LooperClickMode click_mode = LooperClickMode::OnPlayAndRecord;
  LooperCountInMode count_in_mode = LooperCountInMode::TwoBars;
  int count_in_bars = 2;  // Legacy mirror: 0=Off, 1=1B, 2=2B, -1=Auto
  int count_in_remaining_beats = 0;
  bool auto_layer = false;

  uint64_t playhead_samples = 0;
  uint64_t timeline_samples = 0;
  uint64_t max_samples = 0;
  uint64_t view_start_samples = 0;
  uint64_t view_end_samples = 0;

  bool has_time_selection = false;
  uint64_t sel_start_samples = 0;
  uint64_t sel_end_samples = 0;

  int active_layer = 0;
  int layer_count = 1;
  bool can_undo = false;
  bool pool_full = false;
  float master_volume = 1.0f;

  std::array<LooperLayerSnapshot, kMaxLayers> layers{};
};

enum class LooperExportStatus : uint8_t {
  Ok = 0,
  Empty,
  OutsideSelection,
  AllMuted,
  WriteFailed,
  Recording,
};

struct LooperExportResult {
  LooperExportStatus status = LooperExportStatus::Empty;
  float peak_linear = 0.0f;
  size_t files_written = 0;
};

// Zero-allocation audio-thread Post-FX stereo DAW-style Looper Engine.
//
// Signal flow contract:
// - Placed Post-FX (after DualChain / Post-Mix FX and Output level, before Metronome).
// - process_post_fx(io_l, io_r, nframes) captures the live Post-FX input into the
//   armed layer while mixing previously recorded layers into io_l / io_r without
//   re-recording playback layers.
class LooperEngine {
 public:
  static constexpr int kMaxLayers = LooperSnapshot::kMaxLayers;
  static constexpr int kMaxTakesPerLayer = LooperSnapshot::kMaxTakesPerLayer;
  static constexpr int kBufferPoolSize = 12;  // 8 primary layers + 4 shared extra take slots
  static constexpr size_t kWaveformBins = LooperSnapshot::kWaveformBins;
  static constexpr uint32_t kPeakBlockSamples = 256u;
  static constexpr float kDefaultMaxSeconds = 60.0f;
  // -45 dBFS peak threshold used to discard silent passes.
  static constexpr float kSilenceThresholdLinear = 0.005623413f;
  // ~-28 dBFS RMS threshold over ~2 ms used by Count-In Auto to trigger recording.
  static constexpr float kAutoTriggerThresholdLinear = 0.039810717f;
  static constexpr double kCrossfadeMs = 5.0;
  static constexpr double kPreRollMs = 250.0;

  LooperEngine() = default;

  // Call on non-audio thread (plugin activate / sample-rate change).
  // Pre-allocates all stereo buffers, peak caches, and pre-roll ring buffer so
  // the audio thread never allocates. Preserves recorded buffers at the same SR.
  void prepare(double sample_rate, float max_seconds = kDefaultMaxSeconds) {
    std::lock_guard<std::mutex> lock(export_mutex_);
    const double clamped_sr = std::max(8000.0, sample_rate);
    const float clamped_sec = std::clamp(max_seconds, 2.0f, 300.0f);
    const uint64_t new_max_samples =
        static_cast<uint64_t>(std::llround(clamped_sr * static_cast<double>(clamped_sec)));
    if (max_samples_ > 0u && std::abs(clamped_sr - sample_rate_) < 1e-3 &&
        new_max_samples == max_samples_) {
      if (state_ == LooperState::Recording) {
        finalize_recording_on_stop();
        state_ = (timeline_samples_ > 0u) ? LooperState::Playing : LooperState::Idle;
      } else if (state_ == LooperState::CountIn || state_ == LooperState::CountInAuto) {
        state_ = LooperState::Idle;
        count_in_remaining_samples_ = 0u;
        count_in_remaining_beats_.store(0, std::memory_order_relaxed);
      }
      published_state_.store(static_cast<uint8_t>(state_), std::memory_order_relaxed);
      return;
    }

    sample_rate_ = clamped_sr;
    max_samples_ = new_max_samples;
    crossfade_samples_ = std::max<uint64_t>(
        16u, static_cast<uint64_t>(std::llround(sample_rate_ * (kCrossfadeMs / 1000.0))));

    const size_t peak_blocks =
        static_cast<size_t>((max_samples_ + kPeakBlockSamples - 1u) / kPeakBlockSamples);
    for (auto& slot : buffer_pool_) {
      slot.left.assign(static_cast<size_t>(max_samples_), 0.0f);
      slot.right.assign(static_cast<size_t>(max_samples_), 0.0f);
      slot.peak_cache.assign(peak_blocks, 0.0f);
      slot.in_use = false;
      slot.ref_count = 0;
    }

    preroll_capacity_ = std::max<size_t>(
        64u, static_cast<size_t>(std::llround(sample_rate_ * (kPreRollMs / 1000.0))));
    preroll_l_.assign(preroll_capacity_, 0.0f);
    preroll_r_.assign(preroll_capacity_, 0.0f);
    preroll_write_pos_ = 0u;
    preroll_filled_ = 0u;
    auto_beat_phase_samples_ = 0u;
    auto_beat_idx_ = 0;

    for (auto& layer : layers_) {
      reset_layer_struct(layer);
    }

    // Start with Layer 1 ready and default 4-bar Time Selection.
    layers_[0].exists = true;
    layer_count_ = 1;
    active_layer_ = 0;
    reset_transport_unlocked();
    has_time_selection_ = true;
    sel_start_bars_ = 0.0;
    sel_end_bars_ = 4.0;
    sync_selection_samples_from_bars();
    cmd_head_.store(0u, std::memory_order_relaxed);
    cmd_tail_.store(0u, std::memory_order_relaxed);
  }

  double sample_rate() const noexcept { return sample_rate_; }
  uint64_t max_samples() const noexcept { return max_samples_; }

  bool is_running_rt() const noexcept {
    return state_ != LooperState::Idle;
  }

  bool is_counting_in_rt() const noexcept {
    return state_ == LooperState::CountIn || state_ == LooperState::CountInAuto;
  }

  bool should_sound_metronome_rt() const noexcept {
    if (state_ == LooperState::CountIn || state_ == LooperState::CountInAuto) {
      return true;
    }
    if (!metronome_enabled_.load(std::memory_order_relaxed)) {
      return false;
    }
    const auto mode = static_cast<LooperClickMode>(click_mode_.load(std::memory_order_relaxed));
    if (state_ == LooperState::Recording || state_ == LooperState::Standby) {
      return true;
    }
    if (state_ == LooperState::Playing && mode == LooperClickMode::OnPlayAndRecord) {
      return true;
    }
    return false;
  }

  // --- Atomic musical & mode settings (safe from UI or audio thread) ---

  void set_bpm(float bpm) noexcept {
    bpm_.store(std::clamp(bpm, 30.0f, 300.0f), std::memory_order_relaxed);
  }
  float bpm() const noexcept { return bpm_.load(std::memory_order_relaxed); }

  void set_time_sig(int num, int den) noexcept {
    const int n = std::clamp(num, 1, 16);
    const int d = (den == 2 || den == 8 || den == 16) ? den : 4;
    time_sig_num_.store(n, std::memory_order_relaxed);
    time_sig_den_.store(d, std::memory_order_relaxed);
  }
  int time_sig_num() const noexcept { return time_sig_num_.load(std::memory_order_relaxed); }
  int time_sig_den() const noexcept { return time_sig_den_.load(std::memory_order_relaxed); }

  void set_sync_bpm_to_global(bool sync) noexcept {
    sync_bpm_to_global_.store(sync, std::memory_order_relaxed);
  }
  bool sync_bpm_to_global() const noexcept {
    return sync_bpm_to_global_.load(std::memory_order_relaxed);
  }

  void set_loop_enabled(bool enabled) noexcept {
    loop_enabled_.store(enabled, std::memory_order_relaxed);
  }
  bool loop_enabled() const noexcept { return loop_enabled_.load(std::memory_order_relaxed); }

  void set_metronome_enabled(bool enabled) noexcept {
    metronome_enabled_.store(enabled, std::memory_order_relaxed);
  }
  bool metronome_enabled() const noexcept {
    return metronome_enabled_.load(std::memory_order_relaxed);
  }

  void set_click_mode(LooperClickMode mode) noexcept {
    click_mode_.store(static_cast<uint8_t>(mode), std::memory_order_relaxed);
  }
  LooperClickMode click_mode() const noexcept {
    return static_cast<LooperClickMode>(click_mode_.load(std::memory_order_relaxed));
  }

  void set_count_in_mode(LooperCountInMode mode) noexcept {
    count_in_mode_.store(static_cast<uint8_t>(mode), std::memory_order_relaxed);
    int legacy = 0;
    if (mode == LooperCountInMode::OneBar) legacy = 1;
    else if (mode == LooperCountInMode::TwoBars) legacy = 2;
    else if (mode == LooperCountInMode::Auto) legacy = -1;
    count_in_bars_.store(legacy, std::memory_order_relaxed);
  }
  LooperCountInMode count_in_mode() const noexcept {
    return static_cast<LooperCountInMode>(count_in_mode_.load(std::memory_order_relaxed));
  }

  void set_count_in_bars(int bars) noexcept {
    if (bars < 0) {
      set_count_in_mode(LooperCountInMode::Auto);
    } else if (bars == 0) {
      set_count_in_mode(LooperCountInMode::Off);
    } else if (bars == 1) {
      set_count_in_mode(LooperCountInMode::OneBar);
    } else {
      set_count_in_mode(LooperCountInMode::TwoBars);
    }
  }
  int count_in_bars() const noexcept { return count_in_bars_.load(std::memory_order_relaxed); }

  void set_auto_layer(bool enabled) noexcept {
    auto_layer_.store(enabled, std::memory_order_relaxed);
  }
  bool auto_layer() const noexcept { return auto_layer_.load(std::memory_order_relaxed); }

  void set_master_volume(float vol) noexcept {
    master_volume_.store(std::clamp(vol, 0.0f, 2.0f), std::memory_order_relaxed);
  }
  float master_volume() const noexcept { return master_volume_.load(std::memory_order_relaxed); }

  // Update the current NamStage preset metadata so newly recorded layers inherit it.
  // Safe from UI thread.
  void set_current_preset_metadata(const char* preset_id,
                                   const char* preset_name,
                                   const char* preset_tag) noexcept {
    std::lock_guard<std::mutex> lock(meta_mutex_);
    copy_cstr(pending_preset_id_, preset_id);
    copy_cstr(pending_preset_name_, preset_name);
    copy_cstr(pending_preset_tag_, preset_tag);
  }

  // Per-layer mixer controls (safe from UI thread).
  void set_layer_muted(int idx, bool muted) noexcept {
    if (idx >= 0 && idx < kMaxLayers) {
      layers_[static_cast<size_t>(idx)].muted.store(muted, std::memory_order_relaxed);
    }
  }
  void set_layer_solo(int idx, bool solo) noexcept {
    if (idx >= 0 && idx < kMaxLayers) {
      layers_[static_cast<size_t>(idx)].solo.store(solo, std::memory_order_relaxed);
    }
  }
  void set_layer_volume(int idx, float volume) noexcept {
    if (idx >= 0 && idx < kMaxLayers) {
      layers_[static_cast<size_t>(idx)].volume.store(
          std::clamp(volume, 0.0f, 1.5f), std::memory_order_relaxed);
    }
  }

  // --- Lock-free transport & editing commands (safe from UI / MIDI thread) ---

  void toggle_record() noexcept { push_command({CmdType::ToggleRecord, 0, 0, 0, 0, 0}); }
  void toggle_play() noexcept { push_command({CmdType::TogglePlay, 0, 0, 0, 0, 0}); }
  void stop() noexcept { push_command({CmdType::Stop, 0, 0, 0, 0, 0}); }
  void go_to_start() noexcept { push_command({CmdType::GoToStart, 0, 0, 0, 0, 0}); }
  void select_clip(int layer_idx, int clip_idx) noexcept {
    push_command({CmdType::SelectClip, layer_idx, clip_idx, 0, 0, 0});
  }
  void seek(uint64_t sample_pos) noexcept { push_command({CmdType::Seek, 0, 0, sample_pos, 0, 0}); }

  void set_time_selection(uint64_t start_sample, uint64_t end_sample) noexcept {
    push_command({CmdType::SetTimeSelection, 0, 0, start_sample, end_sample, 0});
  }
  void clear_time_selection() noexcept {
    push_command({CmdType::ClearTimeSelection, 0, 0, 0, 0, 0});
  }

  void add_layer() noexcept { push_command({CmdType::AddLayer, 0, 0, 0, 0, 0}); }
  void select_layer(int idx) noexcept { push_command({CmdType::SelectLayer, idx, 0, 0, 0, 0}); }
  void delete_layer(int idx) noexcept { push_command({CmdType::DeleteLayer, idx, 0, 0, 0, 0}); }
  void undo_last_layer() noexcept { push_command({CmdType::UndoLastLayer, 0, 0, 0, 0, 0}); }
  void scrap_recording() noexcept { push_command({CmdType::ScrapRecording, 0, 0, 0, 0, 0}); }
  void clear_all() noexcept { push_command({CmdType::ClearAll, 0, 0, 0, 0, 0}); }

  // Smart Takes switching.
  void set_active_take(int layer_idx, int take_idx) noexcept {
    push_command({CmdType::SetActiveTake, layer_idx, take_idx, 0, 0, 0});
  }
  void crop_to_active_take(int layer_idx) noexcept {
    push_command({CmdType::CropToActiveTake, layer_idx, 0, 0, 0, 0});
  }
  void clear_layer(int layer_idx) noexcept {
    push_command({CmdType::ClearLayer, layer_idx, 0, 0, 0, 0});
  }

  // Non-destructive clip editing commands.
  void move_clip(int layer_idx, uint64_t new_start_sample, int target_layer_idx = -1) noexcept {
    push_command({CmdType::MoveClip, layer_idx, target_layer_idx, new_start_sample, 0, 0});
  }
  void trim_clip(int layer_idx,
                 uint64_t new_start_sample,
                 uint64_t new_src_offset,
                 uint64_t new_clip_length) noexcept {
    push_command(
        {CmdType::TrimClip, layer_idx, 0, new_start_sample, new_src_offset, new_clip_length});
  }
  void set_clip_fades(int layer_idx, uint64_t fade_in_samples, uint64_t fade_out_samples) noexcept {
    push_command({CmdType::SetClipFades, layer_idx, 0, fade_in_samples, fade_out_samples, 0});
  }
  void toggle_clip_reverse(int layer_idx) noexcept {
    push_command({CmdType::ToggleClipReverse, layer_idx, 0, 0, 0, 0});
  }
  void split_clip_at_playhead(int layer_idx) noexcept {
    push_command({CmdType::SplitClipAtPlayhead, layer_idx, 0, 0, 0, 0});
  }
  void duplicate_clip(int layer_idx,
                      uint64_t new_start_sample,
                      int target_layer_idx = -1) noexcept {
    push_command({CmdType::DuplicateClip, layer_idx, target_layer_idx, new_start_sample, 0, 0});
  }
  void delete_clip(int layer_idx) noexcept {
    push_command({CmdType::DeleteClip, layer_idx, 0, 0, 0, 0});
  }

  // Helper: compute samples per bar from current BPM and time signature.
  // Uses one canonical bar length: samples_per_beat() * time_sig_num.
  uint64_t samples_per_bar() const noexcept {
    const int num = std::clamp(time_sig_num_.load(std::memory_order_relaxed), 1, 16);
    return samples_per_beat() * static_cast<uint64_t>(num);
  }

  uint64_t samples_per_beat() const noexcept {
    const double cur_bpm =
        std::max(30.0, static_cast<double>(bpm_.load(std::memory_order_relaxed)));
    const int raw_den = time_sig_den_.load(std::memory_order_relaxed);
    const int den = (raw_den == 2 || raw_den == 8 || raw_den == 16) ? raw_den : 4;
    const double beat_sec = (60.0 / cur_bpm) * (4.0 / static_cast<double>(den));
    return std::max<uint64_t>(64u, static_cast<uint64_t>(std::llround(beat_sec * sample_rate_)));
  }

  // --- Audio-thread processing (strictly zero-allocation, real-time safe) ---
  void process_post_fx(float* io_l, float* io_r, uint32_t nframes,
                       int8_t* click_triggers = nullptr) noexcept {
    if (!io_l || !io_r || nframes == 0u || max_samples_ == 0u) {
      return;
    }

    drain_commands();
    sync_selection_if_tempo_changed();

    const bool loop_on = loop_enabled_.load(std::memory_order_relaxed);
    const float master_vol = master_volume_.load(std::memory_order_relaxed);
    const float gain_smooth_coeff =
        static_cast<float>(1.0 - std::exp(-1.0 / std::max(1.0, 0.008 * sample_rate_)));
    const uint64_t grid_spb = samples_per_beat();
    const int grid_num = std::clamp(time_sig_num_.load(std::memory_order_relaxed), 1, 16);
    const uint64_t grid_bar_smp = grid_spb * static_cast<uint64_t>(grid_num);

    bool any_solo = false;
    for (int i = 0; i < kMaxLayers; ++i) {
      if (layers_[static_cast<size_t>(i)].exists &&
          layers_[static_cast<size_t>(i)].solo.load(std::memory_order_relaxed)) {
        any_solo = true;
        break;
      }
    }

    for (uint32_t i = 0; i < nframes; ++i) {
      if (click_triggers != nullptr) {
        click_triggers[i] = -1;
      }
      const float in_l = sanitize(io_l[i]);
      const float in_r = sanitize(io_r[i]);

      // Smooth live guitar monitoring gain:
      // Never let any_solo on other layers mute live guitar in Idle or Playing.
      // Only gate live monitoring by active layer's mute/solo while Recording.
      float target_mon_gain = 1.0f;
      const bool active_layer_valid = (active_layer_ >= 0 && active_layer_ < kMaxLayers &&
                                       layers_[static_cast<size_t>(active_layer_)].exists);
      const bool active_layer_empty =
          active_layer_valid && !layers_[static_cast<size_t>(active_layer_)].has_audio;
      if (state_ == LooperState::Recording && active_layer_valid) {
        const Layer& al = layers_[static_cast<size_t>(active_layer_)];
        const bool al_muted = al.muted.load(std::memory_order_relaxed);
        const bool al_solo = al.solo.load(std::memory_order_relaxed);
        const bool al_audible = any_solo ? al_solo : !al_muted;
        target_mon_gain = al_audible ? al.volume.load(std::memory_order_relaxed) : 0.0f;
      } else if (active_layer_empty) {
        const Layer& al = layers_[static_cast<size_t>(active_layer_)];
        target_mon_gain = al.muted.load(std::memory_order_relaxed)
                              ? 0.0f
                              : al.volume.load(std::memory_order_relaxed);
      }
      live_monitor_gain_ += (target_mon_gain - live_monitor_gain_) * gain_smooth_coeff;

      if (state_ == LooperState::Idle) {
        io_l[i] = sanitize(in_l * live_monitor_gain_);
        io_r[i] = sanitize(in_r * live_monitor_gain_);
        continue;
      }

      if (state_ == LooperState::CountIn) {
        if (click_triggers != nullptr && grid_bar_smp > 0u) {
          const uint64_t grid_pos =
              (count_in_target_start_ + grid_bar_smp - (count_in_remaining_samples_ % grid_bar_smp)) %
              grid_bar_smp;
          if ((grid_pos % grid_spb) == 0u) {
            click_triggers[i] =
                static_cast<int8_t>((grid_pos / grid_spb) % static_cast<uint64_t>(grid_num));
          }
        }
        // Musical pre-roll: if recording starts at Bar 5+ and earlier bars have audio,
        // play the preceding bars right into the punch-in point alongside the click!
        float pre_l = 0.0f;
        float pre_r = 0.0f;
        if (count_in_target_start_ >= count_in_remaining_samples_ && timeline_samples_ > 0u) {
          const uint64_t pr_pos = count_in_target_start_ - count_in_remaining_samples_;
          mix_audible_layers_at(pr_pos, 1.0f, any_solo, gain_smooth_coeff, false, pre_l, pre_r);
        }
        if (count_in_remaining_samples_ > 0u) {
          --count_in_remaining_samples_;
          const uint64_t spb = samples_per_beat();
          const int rem_beats = static_cast<int>((count_in_remaining_samples_ + spb - 1u) / spb);
          count_in_remaining_beats_.store(std::max(1, rem_beats), std::memory_order_relaxed);
        }
        if (count_in_remaining_samples_ == 0u) {
          count_in_remaining_beats_.store(0, std::memory_order_relaxed);
          begin_recording_now();
        }
        io_l[i] = sanitize(in_l * live_monitor_gain_ + pre_l * master_vol);
        io_r[i] = sanitize(in_r * live_monitor_gain_ + pre_r * master_vol);
        continue;
      }

      if (state_ == LooperState::CountInAuto) {
        if (preroll_capacity_ > 0u) {
          preroll_l_[preroll_write_pos_] = in_l;
          preroll_r_[preroll_write_pos_] = in_r;
          preroll_write_pos_ = (preroll_write_pos_ + 1u) % preroll_capacity_;
          if (preroll_filled_ < preroll_capacity_) {
            ++preroll_filled_;
          }
        }
        const uint64_t spb = samples_per_beat();
        if (click_triggers != nullptr && auto_beat_phase_samples_ == 0u) {
          click_triggers[i] = static_cast<int8_t>(auto_beat_idx_ % grid_num);
          auto_beat_idx_ = (auto_beat_idx_ + 1) % grid_num;
        }
        float auto_mix_l = 0.0f;
        float auto_mix_r = 0.0f;
        if (timeline_samples_ > 0u) {
          const uint64_t pr_pos = count_in_target_start_ + auto_beat_phase_samples_;
          mix_audible_layers_at(pr_pos, 1.0f, any_solo, gain_smooth_coeff, false, auto_mix_l, auto_mix_r);
        }
        // Short RMS/envelope trigger (~-28 dBFS over 2 ms) instead of single-sample peak.
        const float mono_sq = 0.5f * (in_l * in_l + in_r * in_r);
        const float env_coeff =
            static_cast<float>(1.0 - std::exp(-1.0 / std::max(1.0, 0.002 * sample_rate_)));
        auto_rms_sq_ += (mono_sq - auto_rms_sq_) * env_coeff;
        const float abs_pk = std::max(std::fabs(in_l), std::fabs(in_r));
        if (std::sqrt(std::max(0.0f, auto_rms_sq_)) >= kAutoTriggerThresholdLinear) {
          auto_rms_sq_ = 0.0f;
          trigger_auto_count_in_now(spb, abs_pk);
        } else {
          auto_beat_phase_samples_ = (auto_beat_phase_samples_ + 1u) % spb;
        }
        io_l[i] = sanitize(in_l * live_monitor_gain_ + auto_mix_l * master_vol);
        io_r[i] = sanitize(in_r * live_monitor_gain_ + auto_mix_r * master_vol);
        continue;
      }

      if (click_triggers != nullptr && should_sound_metronome_rt() &&
          (playhead_samples_ % grid_spb) == 0u) {
        click_triggers[i] =
            static_cast<int8_t>((playhead_samples_ / grid_spb) % static_cast<uint64_t>(grid_num));
      }

      // Compute active loop region if loop is enabled and valid.
      uint64_t region_start = 0u;
      uint64_t region_end = timeline_samples_;
      bool can_loop_wrap = false;
      if (loop_on) {
        if (has_time_selection_ && sel_end_samples_ > sel_start_samples_) {
          region_start = sel_start_samples_;
          region_end = sel_end_samples_;
          can_loop_wrap = true;
        } else if (state_ == LooperState::Recording && rec_loop_end_ > 0u) {
          region_start = 0u;
          region_end = rec_loop_end_;
          can_loop_wrap = true;
        } else if (timeline_samples_ > 0u &&
                   (state_ == LooperState::Playing || state_ == LooperState::Standby)) {
          region_start = 0u;
          region_end = timeline_samples_;
          can_loop_wrap = true;
        }
      }

      // 1) Mix playback layers (all clips on all layers, skipping only the currently-recording clip).
      float mix_l = 0.0f;
      float mix_r = 0.0f;
      const float wrap_env =
          can_loop_wrap ? compute_loop_boundary_env(playhead_samples_, region_start, region_end)
                        : 1.0f;
      const bool skip_active_clip =
          (state_ == LooperState::Recording || state_ == LooperState::Standby);
      mix_audible_layers_at(playhead_samples_, wrap_env, any_solo, gain_smooth_coeff,
                            skip_active_clip, mix_l, mix_r);

      // 2) Record live Post-FX input into active take if Recording.
      if (state_ == LooperState::Recording && active_layer_ >= 0 && active_layer_ < kMaxLayers) {
        Layer& rec_layer = layers_[static_cast<size_t>(active_layer_)];
        ClipTake* rec_take = active_take_ptr(rec_layer);
        if (rec_take && rec_take->buffer_idx >= 0 && playhead_samples_ < max_samples_) {
          const uint64_t write_pos = playhead_samples_ - rec_take->start_sample;
          if (playhead_samples_ >= rec_take->start_sample && write_pos < max_samples_) {
            float rec_env = 1.0f;
            if (rec_pass_samples_ < crossfade_samples_) {
              rec_env =
                  static_cast<float>(rec_pass_samples_) / static_cast<float>(crossfade_samples_);
            }
            BufferSlot& buf = buffer_pool_[static_cast<size_t>(rec_take->buffer_idx)];
            const size_t pos = static_cast<size_t>(write_pos);
            const float wl = in_l * rec_env;
            const float wr = in_r * rec_env;
            buf.left[pos] = wl;
            buf.right[pos] = wr;
            const float abs_peak = std::max(std::fabs(wl), std::fabs(wr));
            // O(1) zero-alloc fixed-resolution peak cache update.
            const size_t blk = pos / kPeakBlockSamples;
            if (blk < buf.peak_cache.size() && abs_peak > buf.peak_cache[blk]) {
              buf.peak_cache[blk] = abs_peak;
            }
            const float raw_peak = std::max(std::fabs(in_l), std::fabs(in_r));
            if (raw_peak > rec_pass_peak_) {
              rec_pass_peak_ = raw_peak;
            }
            ++rec_pass_samples_;
            if (write_pos + 1u > rec_take->rec_length) {
              rec_take->rec_length = write_pos + 1u;
            }
            if (write_pos + 1u > rec_take->clip_length) {
              rec_take->clip_length = write_pos + 1u;
            }
            const uint64_t clip_end = rec_take->start_sample + rec_take->clip_length;
            if (clip_end > timeline_samples_) {
              timeline_samples_ = clip_end;
            }
          }
        }
      }

      // 3) Output = live guitar (scaled by active recording layer fader) + looper mix.
      io_l[i] = sanitize(in_l * live_monitor_gain_ + mix_l * master_vol);
      io_r[i] = sanitize(in_r * live_monitor_gain_ + mix_r * master_vol);

      // 4) Advance playhead & handle loop wrap or max buffer end.
      ++playhead_samples_;

      if (can_loop_wrap && playhead_samples_ >= region_end) {
        if (state_ == LooperState::Recording) {
          handle_record_loop_wrap(region_start, region_end);
        } else if (state_ == LooperState::Standby) {
          // Re-armed for Bar 1: punch back in cleanly at region_start!
          playhead_samples_ = region_start;
          begin_recording_now();
          continue;
        }
        playhead_samples_ = region_start;
      } else if (state_ == LooperState::Playing && !loop_on) {
        const uint64_t stop_point =
            (has_time_selection_ && sel_end_samples_ > sel_start_samples_) ? sel_end_samples_
                                                                           : timeline_samples_;
        if (stop_point == 0u || playhead_samples_ >= stop_point) {
          state_ = LooperState::Idle;
          playhead_samples_ =
              (has_time_selection_ && sel_end_samples_ > sel_start_samples_) ? sel_start_samples_
                                                                             : 0u;
        }
      } else if (playhead_samples_ >= max_samples_) {
        if (state_ == LooperState::Recording) {
          finalize_active_recording(false);
        }
        state_ = LooperState::Idle;
        playhead_samples_ = 0u;
      }
    }

    // Publish lightweight telemetry for UI thread.
    published_state_.store(static_cast<uint8_t>(state_), std::memory_order_relaxed);
    published_playhead_.store(playhead_samples_, std::memory_order_relaxed);
    published_timeline_.store(timeline_samples_, std::memory_order_relaxed);
    published_active_layer_.store(active_layer_, std::memory_order_relaxed);
    published_layer_count_.store(layer_count_, std::memory_order_relaxed);
    published_pool_full_.store(is_pool_full(), std::memory_order_relaxed);
  }

  // --- UI Snapshot (called at 30-60 Hz from UI thread) ---
  // Pass [view_start, view_end] to sample peaks cleanly for the visible viewport with zero jitter.
  void copy_snapshot(LooperSnapshot& out,
                     uint64_t view_start = 0u,
                     uint64_t view_end = 0u) const noexcept {
    out.state = static_cast<LooperState>(published_state_.load(std::memory_order_relaxed));
    out.sample_rate = sample_rate_;
    out.bpm = bpm_.load(std::memory_order_relaxed);
    out.time_sig_num = time_sig_num_.load(std::memory_order_relaxed);
    out.time_sig_den = time_sig_den_.load(std::memory_order_relaxed);
    out.sync_bpm_to_global = sync_bpm_to_global_.load(std::memory_order_relaxed);
    out.loop_enabled = loop_enabled_.load(std::memory_order_relaxed);
    out.metronome_enabled = metronome_enabled_.load(std::memory_order_relaxed);
    out.click_mode = static_cast<LooperClickMode>(click_mode_.load(std::memory_order_relaxed));
    out.count_in_mode =
        static_cast<LooperCountInMode>(count_in_mode_.load(std::memory_order_relaxed));
    out.count_in_bars = count_in_bars_.load(std::memory_order_relaxed);
    out.count_in_remaining_beats = count_in_remaining_beats_.load(std::memory_order_relaxed);
    out.auto_layer = auto_layer_.load(std::memory_order_relaxed);
    out.playhead_samples = published_playhead_.load(std::memory_order_relaxed);
    out.timeline_samples = published_timeline_.load(std::memory_order_relaxed);
    out.max_samples = max_samples_;
    out.has_time_selection = has_time_selection_;
    if (has_time_selection_) {
      const double live_bar_smp = static_cast<double>(samples_per_bar());
      const uint64_t live_s0 =
          static_cast<uint64_t>(std::llround(std::max(0.0, sel_start_bars_) * live_bar_smp));
      const uint64_t live_s1 = static_cast<uint64_t>(
          std::llround(std::max(sel_start_bars_, sel_end_bars_) * live_bar_smp));
      out.sel_start_samples = std::min(live_s0, max_samples_);
      out.sel_end_samples = std::min(std::max(live_s1, out.sel_start_samples + 64u), max_samples_);
    } else {
      out.sel_start_samples = 0u;
      out.sel_end_samples = 0u;
    }
    out.active_layer = published_active_layer_.load(std::memory_order_relaxed);
    out.layer_count = published_layer_count_.load(std::memory_order_relaxed);
    out.can_undo = (undo_depth_ > 0) || (out.state == LooperState::Recording) ||
                   (out.state == LooperState::Standby);
    out.pool_full = published_pool_full_.load(std::memory_order_relaxed);
    out.master_volume = master_volume_.load(std::memory_order_relaxed);

    // Determine fixed viewport window for zero-jitter peak-cache sampling.
    const uint64_t bar_smp = samples_per_bar();
    uint64_t vs = view_start;
    uint64_t ve = view_end;
    if (ve <= vs) {
      vs = 0u;
      uint64_t min_len = bar_smp * 4u;
      uint64_t tl = std::max(out.timeline_samples, min_len);
      if (out.has_time_selection && out.sel_end_samples > tl) {
        tl = out.sel_end_samples;
      }
      const uint64_t rem = tl % bar_smp;
      if (rem > bar_smp / 16u) {
        tl += (bar_smp - rem);
      }
      if (max_samples_ > 0u) {
        tl = std::min(tl, std::max(min_len, max_samples_));
      }
      ve = std::max<uint64_t>(1u, tl);
    }
    out.view_start_samples = vs;
    out.view_end_samples = ve;
    const double view_span = static_cast<double>(std::max<uint64_t>(1u, ve - vs));
    const double samples_per_bin = view_span / static_cast<double>(kWaveformBins);

    for (int i = 0; i < kMaxLayers; ++i) {
      const Layer& src = layers_[static_cast<size_t>(i)];
      LooperLayerSnapshot& dst = out.layers[static_cast<size_t>(i)];
      dst.exists = src.exists;
      dst.muted = src.muted.load(std::memory_order_relaxed);
      dst.solo = src.solo.load(std::memory_order_relaxed);
      dst.volume = src.volume.load(std::memory_order_relaxed);
      dst.has_audio = src.has_audio;
      dst.clip_count = 0;
      dst.active_clip = std::clamp(src.active_clip, 0, std::max(0, src.clip_count - 1));
      dst.has_mixed_presets = false;
      dst.peaks.fill(0.0f);

      const bool is_live_layer = (out.state == LooperState::Recording && i == out.active_layer);
      const char* first_preset_id = nullptr;

      for (int ci = 0; ci < src.clip_count && ci < LooperLayerSnapshot::kMaxClipsPerLayer; ++ci) {
        const ClipRegion& reg = src.clips[static_cast<size_t>(ci)];
        const ClipTake* clip = active_take_ptr_region(reg);
        const bool is_live_clip = (is_live_layer && ci == src.active_clip && clip != nullptr);
        const int bidx = clip ? clip->buffer_idx : -1;
        if (!clip || bidx < 0 || bidx >= kBufferPoolSize || (!dst.has_audio && !is_live_clip)) {
          continue;
        }
        LooperClipSnapshot& csnap = dst.clips[static_cast<size_t>(dst.clip_count++)];
        csnap.start_sample = clip->start_sample;
        csnap.src_offset = clip->src_offset;
        csnap.clip_length = clip->clip_length;
        csnap.rec_length = clip->rec_length;
        csnap.fade_in_samples = clip->fade_in_samples;
        csnap.fade_out_samples = clip->fade_out_samples;
        csnap.reversed = clip->reversed;
        csnap.take_count = reg.take_count;
        csnap.active_take = reg.active_take;
        csnap.preset_id = reg.preset_id;
        csnap.preset_name = reg.preset_name;
        csnap.preset_tag = reg.preset_tag;

        if (reg.preset_id[0] != '\0') {
          if (!first_preset_id) {
            first_preset_id = reg.preset_id.data();
          } else if (std::strcmp(first_preset_id, reg.preset_id.data()) != 0) {
            dst.has_mixed_presets = true;
          }
        }

        if (src.exists && clip->clip_length > 0u) {
          const BufferSlot& buf = buffer_pool_[static_cast<size_t>(bidx)];
          const uint64_t clip_start = clip->start_sample;
          const uint64_t clip_end = clip->start_sample + clip->clip_length;
          const size_t max_blk = buf.peak_cache.size();
          for (size_t b = 0; b < kWaveformBins; ++b) {
            const uint64_t bin_s0 =
                vs + static_cast<uint64_t>(std::floor(static_cast<double>(b) * samples_per_bin));
            const uint64_t bin_s1 =
                vs + static_cast<uint64_t>(std::floor(static_cast<double>(b + 1u) * samples_per_bin));
            const uint64_t s0 = std::max(bin_s0, clip_start);
            const uint64_t s1 = std::min(std::max(bin_s1, bin_s0 + 1u), clip_end);
            if (s0 >= s1) continue;
            const uint64_t rel0 = s0 - clip_start;
            const uint64_t rel1 = s1 - clip_start;
            const uint64_t buf_s0 = !clip->reversed ? (clip->src_offset + rel0)
                                                    : (clip->src_offset + (clip->clip_length - rel1));
            const uint64_t buf_s1 = !clip->reversed ? (clip->src_offset + rel1)
                                                    : (clip->src_offset + (clip->clip_length - rel0));
            const size_t blk0 = static_cast<size_t>(buf_s0 / kPeakBlockSamples);
            const size_t blk1 =
                static_cast<size_t>((buf_s1 > 0u ? (buf_s1 - 1u) : 0u) / kPeakBlockSamples);
            float peak = dst.peaks[b];
            for (size_t k = blk0; k <= blk1 && k < max_blk; ++k) {
              if (buf.peak_cache[k] > peak) peak = buf.peak_cache[k];
            }
            dst.peaks[b] = std::clamp(peak, 0.0f, 1.0f);
          }
        }
      }

      // Mirror active clip fields onto top-level LayerSnapshot for backward compatibility.
      const int ac = (dst.clip_count > 0) ? std::clamp(dst.active_clip, 0, dst.clip_count - 1) : -1;
      if (ac >= 0) {
        const LooperClipSnapshot& acs = dst.clips[static_cast<size_t>(ac)];
        dst.start_sample = acs.start_sample;
        dst.src_offset = acs.src_offset;
        dst.clip_length = acs.clip_length;
        dst.rec_length = acs.rec_length;
        dst.length_samples = acs.start_sample + acs.clip_length;
        dst.fade_in_samples = acs.fade_in_samples;
        dst.fade_out_samples = acs.fade_out_samples;
        dst.reversed = acs.reversed;
        dst.take_count = acs.take_count;
        dst.active_take = acs.active_take;
        dst.preset_id = acs.preset_id;
        dst.preset_name = acs.preset_name;
        dst.preset_tag = acs.preset_tag;
      } else {
        dst.start_sample = 0u;
        dst.src_offset = 0u;
        dst.clip_length = 0u;
        dst.rec_length = 0u;
        dst.length_samples = 0u;
        dst.fade_in_samples = 0u;
        dst.fade_out_samples = 0u;
        dst.reversed = false;
        dst.take_count = 0;
        dst.active_take = 0;
        dst.preset_id = src.preset_id;
        dst.preset_name = src.preset_name;
        dst.preset_tag = src.preset_tag;
      }
    }
  }

  // --- 24-bit PCM Stereo WAV Export (call from UI or background thread) ---

  bool export_mix_wav(const std::filesystem::path& filepath,
                      bool trim_to_selection = true,
                      LooperExportResult* out_result = nullptr) const {
    auto set_res = [&](LooperExportStatus st, float pk = 0.0f, size_t n = 0u) {
      if (out_result) {
        out_result->status = st;
        out_result->peak_linear = pk;
        out_result->files_written = n;
      }
      return st == LooperExportStatus::Ok;
    };
    if (published_state_.load(std::memory_order_relaxed) ==
        static_cast<uint8_t>(LooperState::Recording)) {
      return set_res(LooperExportStatus::Recording);
    }
    std::lock_guard<std::mutex> lock(export_mutex_);
    if (timeline_samples_ == 0u) {
      return set_res(LooperExportStatus::Empty);
    }
    uint64_t start = 0u;
    uint64_t end = timeline_samples_;
    if (trim_to_selection && has_time_selection_ && sel_end_samples_ > sel_start_samples_) {
      start = sel_start_samples_;
      end = std::min(sel_end_samples_, max_samples_);
    }
    if (end <= start) {
      return set_res(LooperExportStatus::OutsideSelection);
    }

    const size_t num_frames = static_cast<size_t>(end - start);
    std::vector<float> mix_l(num_frames, 0.0f);
    std::vector<float> mix_r(num_frames, 0.0f);

    bool any_solo = false;
    bool any_layer_has_audio = false;
    for (int i = 0; i < kMaxLayers; ++i) {
      if (layers_[static_cast<size_t>(i)].exists && layers_[static_cast<size_t>(i)].has_audio) {
        any_layer_has_audio = true;
        if (layers_[static_cast<size_t>(i)].solo.load(std::memory_order_relaxed)) {
          any_solo = true;
        }
      }
    }
    if (!any_layer_has_audio) {
      return set_res(LooperExportStatus::Empty);
    }

    const float master_vol = master_volume_.load(std::memory_order_relaxed);
    bool any_audible_layer = false;
    bool any_audio_mixed = false;
    float peak_lin = 0.0f;

    for (int li = 0; li < kMaxLayers; ++li) {
      const Layer& layer = layers_[static_cast<size_t>(li)];
      if (!layer.exists || !layer.has_audio || layer.clip_count <= 0) continue;
      const bool muted = layer.muted.load(std::memory_order_relaxed);
      const bool solo = layer.solo.load(std::memory_order_relaxed);
      if (any_solo ? !solo : muted) continue;
      any_audible_layer = true;
      const float g = layer.volume.load(std::memory_order_relaxed) * master_vol;
      for (int ci = 0; ci < layer.clip_count; ++ci) {
        const ClipTake* clip = active_take_ptr_region(layer.clips[static_cast<size_t>(ci)]);
        if (!clip || clip->buffer_idx < 0 || clip->buffer_idx >= kBufferPoolSize ||
            clip->clip_length == 0u) continue;
        const uint64_t seg_start = std::max(start, clip->start_sample);
        const uint64_t seg_end = std::min(end, clip->start_sample + clip->clip_length);
        if (seg_end <= seg_start) continue;
        const BufferSlot& buf = buffer_pool_[static_cast<size_t>(clip->buffer_idx)];
        for (uint64_t s = seg_start; s < seg_end; ++s) {
          const uint64_t rel = s - clip->start_sample;
          const uint64_t src_pos =
              clip->reversed ? (clip->src_offset + clip->clip_length - 1u - rel)
                             : (clip->src_offset + rel);
          if (src_pos >= max_samples_) continue;
          float fade_env = 1.0f;
          if (clip->fade_in_samples > 0u && rel < clip->fade_in_samples) {
            fade_env *= static_cast<float>(rel) / static_cast<float>(clip->fade_in_samples);
          }
          const uint64_t rem_to_end = clip->clip_length - 1u - rel;
          if (clip->fade_out_samples > 0u && rem_to_end < clip->fade_out_samples) {
            fade_env *= static_cast<float>(rem_to_end) / static_cast<float>(clip->fade_out_samples);
          }
          const size_t dst_idx = static_cast<size_t>(s - start);
          const float sl = buf.left[static_cast<size_t>(src_pos)] * g * fade_env;
          const float sr = buf.right[static_cast<size_t>(src_pos)] * g * fade_env;
          mix_l[dst_idx] += sl;
          mix_r[dst_idx] += sr;
          peak_lin = std::max(peak_lin, std::max(std::fabs(mix_l[dst_idx]), std::fabs(mix_r[dst_idx])));
        }
        any_audio_mixed = true;
      }
    }

    if (!any_audible_layer) {
      return set_res(LooperExportStatus::AllMuted);
    }
    if (!any_audio_mixed) {
      return set_res(LooperExportStatus::OutsideSelection);
    }

    if (!write_wav_24bit_stereo(filepath, mix_l.data(), mix_r.data(), num_frames,
                                static_cast<uint32_t>(std::llround(sample_rate_)))) {
      return set_res(LooperExportStatus::WriteFailed, peak_lin);
    }
    return set_res(LooperExportStatus::Ok, peak_lin, 1u);
  }

  std::vector<std::filesystem::path> export_stems_wav(
      const std::filesystem::path& directory,
      bool trim_to_selection = true,
      LooperExportResult* out_result = nullptr) const {
    std::vector<std::filesystem::path> written;
    auto set_res = [&](LooperExportStatus st, float pk = 0.0f) -> std::vector<std::filesystem::path> {
      if (out_result) {
        out_result->status = st;
        out_result->peak_linear = pk;
        out_result->files_written = written.size();
      }
      return written;
    };
    if (published_state_.load(std::memory_order_relaxed) ==
        static_cast<uint8_t>(LooperState::Recording)) {
      return set_res(LooperExportStatus::Recording);
    }
    std::lock_guard<std::mutex> lock(export_mutex_);

    if (timeline_samples_ == 0u) {
      return set_res(LooperExportStatus::Empty);
    }
    uint64_t start = 0u;
    uint64_t end = timeline_samples_;
    if (trim_to_selection && has_time_selection_ && sel_end_samples_ > sel_start_samples_) {
      start = sel_start_samples_;
      end = std::min(sel_end_samples_, max_samples_);
    }
    if (end <= start) {
      return set_res(LooperExportStatus::OutsideSelection);
    }

    std::error_code ec;
    std::filesystem::create_directories(directory, ec);
    if (ec) {
      return set_res(LooperExportStatus::WriteFailed);
    }

    const int bpm_int = static_cast<int>(std::lround(bpm_.load(std::memory_order_relaxed)));
    const size_t num_frames = static_cast<size_t>(end - start);
    std::vector<float> buf_l(num_frames, 0.0f);
    std::vector<float> buf_r(num_frames, 0.0f);
    float peak_lin = 0.0f;

    for (int li = 0; li < kMaxLayers; ++li) {
      const Layer& layer = layers_[static_cast<size_t>(li)];
      if (!layer.exists || !layer.has_audio || layer.clip_count <= 0) continue;

      std::fill(buf_l.begin(), buf_l.end(), 0.0f);
      std::fill(buf_r.begin(), buf_r.end(), 0.0f);

      const float g = layer.volume.load(std::memory_order_relaxed);
      bool wrote_any = false;
      for (int ci = 0; ci < layer.clip_count; ++ci) {
        const ClipTake* clip = active_take_ptr_region(layer.clips[static_cast<size_t>(ci)]);
        if (!clip || clip->buffer_idx < 0 || clip->buffer_idx >= kBufferPoolSize ||
            clip->clip_length == 0u) continue;
        const uint64_t seg_start = std::max(start, clip->start_sample);
        const uint64_t seg_end = std::min(end, clip->start_sample + clip->clip_length);
        if (seg_end <= seg_start) continue;
        const BufferSlot& src_buf = buffer_pool_[static_cast<size_t>(clip->buffer_idx)];
        for (uint64_t s = seg_start; s < seg_end; ++s) {
          const uint64_t rel = s - clip->start_sample;
          const uint64_t src_pos =
              clip->reversed ? (clip->src_offset + clip->clip_length - 1u - rel)
                             : (clip->src_offset + rel);
          if (src_pos >= max_samples_) continue;
          float fade_env = 1.0f;
          if (clip->fade_in_samples > 0u && rel < clip->fade_in_samples) {
            fade_env *= static_cast<float>(rel) / static_cast<float>(clip->fade_in_samples);
          }
          const uint64_t rem_to_end = clip->clip_length - 1u - rel;
          if (clip->fade_out_samples > 0u && rem_to_end < clip->fade_out_samples) {
            fade_env *= static_cast<float>(rem_to_end) / static_cast<float>(clip->fade_out_samples);
          }
          const size_t dst_idx = static_cast<size_t>(s - start);
          buf_l[dst_idx] += src_buf.left[static_cast<size_t>(src_pos)] * g * fade_env;
          buf_r[dst_idx] += src_buf.right[static_cast<size_t>(src_pos)] * g * fade_env;
          peak_lin = std::max(peak_lin, std::max(std::fabs(buf_l[dst_idx]), std::fabs(buf_r[dst_idx])));
        }
        wrote_any = true;
      }
      if (!wrote_any) continue;

      char stem_base[96];
      std::snprintf(stem_base, sizeof(stem_base), "NamStage_%dbpm_Layer%d", bpm_int, li + 1);
      auto path = directory / (std::string(stem_base) + ".wav");
      int suffix = 1;
      while (std::filesystem::exists(path, ec) && suffix < 1000) {
        path = directory / (std::string(stem_base) + "_" + std::to_string(suffix++) + ".wav");
      }
      if (write_wav_24bit_stereo(path, buf_l.data(), buf_r.data(), num_frames,
                                 static_cast<uint32_t>(std::llround(sample_rate_)))) {
        written.push_back(path);
      }
    }

    if (written.empty()) {
      return set_res(LooperExportStatus::OutsideSelection, peak_lin);
    }
    return set_res(LooperExportStatus::Ok, peak_lin);
  }

 private:
  enum class CmdType : uint8_t {
    ToggleRecord = 0,
    TogglePlay,
    Stop,
    GoToStart,
    Seek,
    SetTimeSelection,
    ClearTimeSelection,
    AddLayer,
    SelectLayer,
    SelectClip,
    DeleteLayer,
    UndoLastLayer,
    ScrapRecording,
    ClearAll,
    SetActiveTake,
    CropToActiveTake,
    ClearLayer,
    MoveClip,
    TrimClip,
    SetClipFades,
    ToggleClipReverse,
    SplitClipAtPlayhead,
    DuplicateClip,
    DeleteClip,
  };

  enum class UndoKind : uint8_t {
    AddLayer = 0,
    AddClip,
    AddTake,
    DuplicateClip,
  };

  struct UndoEntry {
    UndoKind kind = UndoKind::AddLayer;
    int layer_idx = 0;
    int clip_idx = 0;
    int take_idx = 0;
  };

  struct Command {
    CmdType type = CmdType::Stop;
    int arg_i0 = 0;
    int arg_i1 = 0;
    uint64_t arg_u0 = 0;
    uint64_t arg_u1 = 0;
    uint64_t arg_u2 = 0;
  };

  struct BufferSlot {
    std::vector<float> left;
    std::vector<float> right;
    std::vector<float> peak_cache;
    bool in_use = false;
    int ref_count = 0;
  };

  struct ClipTake {
    int buffer_idx = -1;
    uint64_t start_sample = 0;
    uint64_t src_offset = 0;
    uint64_t clip_length = 0;
    uint64_t rec_length = 0;
    uint64_t fade_in_samples = 0;
    uint64_t fade_out_samples = 0;
    bool reversed = false;
  };

  static constexpr int kMaxClipsPerLayer = LooperLayerSnapshot::kMaxClipsPerLayer;

  struct ClipRegion {
    std::array<ClipTake, kMaxTakesPerLayer> takes{};
    int take_count = 0;
    int active_take = 0;
    std::array<char, 64> preset_id{};
    std::array<char, 64> preset_name{};
    std::array<char, 24> preset_tag{};
  };

  struct Layer {
    bool exists = false;
    bool has_audio = false;
    bool auto_created = false;
    std::array<ClipRegion, kMaxClipsPerLayer> clips{};
    int clip_count = 0;
    int active_clip = 0;
    std::array<char, 64> preset_id{};
    std::array<char, 64> preset_name{};
    std::array<char, 24> preset_tag{};
    std::atomic<bool> muted{false};
    std::atomic<bool> solo{false};
    std::atomic<float> volume{1.0f};
    float smoothed_gain = 1.0f;
  };

  static constexpr size_t kCmdQueueSize = 64u;
  static constexpr int kUndoStackMax = 32;

  static inline float sanitize(float x) noexcept { return std::isfinite(x) ? x : 0.0f; }

  template <size_t N>
  static void copy_cstr(std::array<char, N>& dst, const char* src) noexcept {
    dst.fill('\0');
    if (!src) return;
    std::strncpy(dst.data(), src, N - 1u);
    dst[N - 1u] = '\0';
  }

  static void reset_clip_region(ClipRegion& reg) noexcept {
    for (auto& t : reg.takes) t = ClipTake{};
    reg.take_count = 0;
    reg.active_take = 0;
    reg.preset_id.fill('\0');
    reg.preset_name.fill('\0');
    reg.preset_tag.fill('\0');
  }

  static void reset_layer_struct(Layer& layer) noexcept {
    layer.exists = false;
    layer.has_audio = false;
    layer.auto_created = false;
    for (auto& reg : layer.clips) reset_clip_region(reg);
    layer.clip_count = 0;
    layer.active_clip = 0;
    layer.preset_id.fill('\0');
    layer.preset_name.fill('\0');
    layer.preset_tag.fill('\0');
    layer.muted.store(false, std::memory_order_relaxed);
    layer.solo.store(false, std::memory_order_relaxed);
    layer.volume.store(1.0f, std::memory_order_relaxed);
    layer.smoothed_gain = 1.0f;
  }

  static ClipTake* active_take_ptr_region(ClipRegion& reg) noexcept {
    if (reg.take_count <= 0 || reg.active_take < 0 || reg.active_take >= reg.take_count) {
      return nullptr;
    }
    return &reg.takes[static_cast<size_t>(reg.active_take)];
  }
  static const ClipTake* active_take_ptr_region(const ClipRegion& reg) noexcept {
    if (reg.take_count <= 0 || reg.active_take < 0 || reg.active_take >= reg.take_count) {
      return nullptr;
    }
    return &reg.takes[static_cast<size_t>(reg.active_take)];
  }

  static ClipRegion* active_clip_ptr(Layer& layer) noexcept {
    if (layer.clip_count <= 0 || layer.active_clip < 0 || layer.active_clip >= layer.clip_count) {
      return nullptr;
    }
    return &layer.clips[static_cast<size_t>(layer.active_clip)];
  }
  static const ClipRegion* active_clip_ptr(const Layer& layer) noexcept {
    if (layer.clip_count <= 0 || layer.active_clip < 0 || layer.active_clip >= layer.clip_count) {
      return nullptr;
    }
    return &layer.clips[static_cast<size_t>(layer.active_clip)];
  }

  static ClipTake* active_take_ptr(Layer& layer) noexcept {
    ClipRegion* reg = active_clip_ptr(layer);
    return reg ? active_take_ptr_region(*reg) : nullptr;
  }
  static const ClipTake* active_take_ptr(const Layer& layer) noexcept {
    const ClipRegion* reg = active_clip_ptr(layer);
    return reg ? active_take_ptr_region(*reg) : nullptr;
  }

  void mix_audible_layers_at(uint64_t pos, float wrap_env, bool any_solo,
                             float gain_smooth_coeff, bool skip_active_clip,
                             float& mix_l, float& mix_r) noexcept {
    for (int li = 0; li < kMaxLayers; ++li) {
      Layer& layer = layers_[static_cast<size_t>(li)];
      if (!layer.exists || layer.clip_count <= 0) continue;
      const bool is_muted = layer.muted.load(std::memory_order_relaxed);
      const bool is_solo = layer.solo.load(std::memory_order_relaxed);
      const bool audible = any_solo ? is_solo : !is_muted;
      const float target_gain = audible ? layer.volume.load(std::memory_order_relaxed) : 0.0f;
      layer.smoothed_gain += gain_smooth_coeff * (target_gain - layer.smoothed_gain);
      if (layer.smoothed_gain <= 1.0e-5f) continue;

      for (int ci = 0; ci < layer.clip_count; ++ci) {
        if (skip_active_clip && li == active_layer_ && ci == layer.active_clip) continue;
        const ClipTake* clip = active_take_ptr_region(layer.clips[static_cast<size_t>(ci)]);
        if (!clip || clip->buffer_idx < 0 || clip->clip_length == 0u) continue;
        if (pos >= clip->start_sample && pos < clip->start_sample + clip->clip_length) {
          const uint64_t rel = pos - clip->start_sample;
          const uint64_t src_pos =
              clip->reversed ? (clip->src_offset + clip->clip_length - 1u - rel)
                             : (clip->src_offset + rel);
          if (src_pos < max_samples_) {
            float fade_env = 1.0f;
            if (clip->fade_in_samples > 0u && rel < clip->fade_in_samples) {
              fade_env *= static_cast<float>(rel) / static_cast<float>(clip->fade_in_samples);
            }
            const uint64_t rem_to_end = clip->clip_length - 1u - rel;
            if (clip->fade_out_samples > 0u && rem_to_end < clip->fade_out_samples) {
              fade_env *=
                  static_cast<float>(rem_to_end) / static_cast<float>(clip->fade_out_samples);
            }
            const BufferSlot& buf = buffer_pool_[static_cast<size_t>(clip->buffer_idx)];
            const float g = layer.smoothed_gain * wrap_env * fade_env;
            mix_l += buf.left[static_cast<size_t>(src_pos)] * g;
            mix_r += buf.right[static_cast<size_t>(src_pos)] * g;
          }
        }
      }
    }
  }

  void clear_buffer_slot(int buf_idx, uint64_t used_len) noexcept {
    if (buf_idx < 0 || buf_idx >= kBufferPoolSize) return;
    BufferSlot& slot = buffer_pool_[static_cast<size_t>(buf_idx)];
    if (slot.ref_count > 1) return;
    const size_t n = static_cast<size_t>(std::min(used_len, max_samples_));
    if (n > 0u) {
      std::fill(slot.left.begin(), slot.left.begin() + static_cast<std::ptrdiff_t>(n), 0.0f);
      std::fill(slot.right.begin(), slot.right.begin() + static_cast<std::ptrdiff_t>(n), 0.0f);
      const size_t p_end = std::min(slot.peak_cache.size(), (n + kPeakBlockSamples - 1u) / kPeakBlockSamples);
      std::fill(slot.peak_cache.begin(), slot.peak_cache.begin() + static_cast<std::ptrdiff_t>(p_end), 0.0f);
    }
  }

  void retain_buffer_slot(int buf_idx) noexcept {
    if (buf_idx < 0 || buf_idx >= kBufferPoolSize) return;
    ++buffer_pool_[static_cast<size_t>(buf_idx)].ref_count;
  }

  void release_buffer_slot(int buf_idx, uint64_t used_len) noexcept {
    if (buf_idx < 0 || buf_idx >= kBufferPoolSize) return;
    BufferSlot& slot = buffer_pool_[static_cast<size_t>(buf_idx)];
    if (slot.ref_count > 1) {
      --slot.ref_count;
      return;
    }
    slot.ref_count = 0;
    clear_buffer_slot(buf_idx, used_len);
    slot.in_use = false;
  }

  int allocate_buffer_slot() noexcept {
    for (int i = 0; i < kBufferPoolSize; ++i) {
      if (!buffer_pool_[static_cast<size_t>(i)].in_use) {
        buffer_pool_[static_cast<size_t>(i)].in_use = true;
        buffer_pool_[static_cast<size_t>(i)].ref_count = 1;
        return i;
      }
    }
    return -1;
  }

  bool is_pool_full() const noexcept {
    for (int i = 0; i < kBufferPoolSize; ++i) {
      if (!buffer_pool_[static_cast<size_t>(i)].in_use) {
        return false;
      }
    }
    return true;
  }

  // Allocate a fresh take slot on layer_idx; if pool is full or layer already has
  // kMaxTakesPerLayer takes, recycle the oldest inactive take on this layer (FIFO).
  bool allocate_take_on_layer(int layer_idx, uint64_t start_sample) noexcept {
    if (layer_idx < 0 || layer_idx >= kMaxLayers) return false;
    Layer& layer = layers_[static_cast<size_t>(layer_idx)];
    if (layer.clip_count <= 0) {
      layer.clip_count = 1;
      layer.active_clip = 0;
      reset_clip_region(layer.clips[0]);
    }
    ClipRegion& reg = layer.clips[static_cast<size_t>(std::clamp(layer.active_clip, 0, layer.clip_count - 1))];

    int buf_idx = -1;
    if (reg.take_count < kMaxTakesPerLayer) {
      buf_idx = allocate_buffer_slot();
    }

    if (buf_idx >= 0) {
      ClipTake& t = reg.takes[static_cast<size_t>(reg.take_count)];
      t = ClipTake{};
      t.buffer_idx = buf_idx;
      t.start_sample = start_sample;
      reg.active_take = reg.take_count;
      ++reg.take_count;
      return true;
    }

    if (reg.take_count >= 2) {
      // Never recycle reg.takes[reg.active_take]: pick oldest inactive take.
      int victim = -1;
      for (int k = 0; k < reg.take_count; ++k) {
        if (k != reg.active_take && reg.takes[static_cast<size_t>(k)].buffer_idx >= 0) {
          victim = k;
          break;
        }
      }
      if (victim >= 0) {
        const int old_buf = reg.takes[static_cast<size_t>(victim)].buffer_idx;
        const uint64_t old_len = reg.takes[static_cast<size_t>(victim)].rec_length;
        int recycled_buf = -1;
        if (old_buf >= 0 && old_buf < kBufferPoolSize &&
            buffer_pool_[static_cast<size_t>(old_buf)].ref_count <= 1) {
          clear_buffer_slot(old_buf, old_len);
          recycled_buf = old_buf;
        } else {
          release_buffer_slot(old_buf, old_len);
          recycled_buf = allocate_buffer_slot();
        }
        if (recycled_buf >= 0) {
          for (int k = victim + 1; k < reg.take_count; ++k) {
            reg.takes[static_cast<size_t>(k - 1)] = reg.takes[static_cast<size_t>(k)];
          }
          ClipTake& t = reg.takes[static_cast<size_t>(reg.take_count - 1)];
          t = ClipTake{};
          t.buffer_idx = recycled_buf;
          t.start_sample = start_sample;
          reg.active_take = reg.take_count - 1;
          return true;
        }
      }
    }

    if (reg.take_count == 1 && reg.takes[0].buffer_idx >= 0) {
      const int b = reg.takes[0].buffer_idx;
      if (b >= 0 && b < kBufferPoolSize && buffer_pool_[static_cast<size_t>(b)].ref_count <= 1) {
        clear_buffer_slot(b, reg.takes[0].rec_length);
        reg.takes[0] = ClipTake{};
        reg.takes[0].buffer_idx = b;
        reg.takes[0].start_sample = start_sample;
        reg.active_take = 0;
        return true;
      }
    }

    return false;
  }

  void push_command(const Command& cmd) noexcept {
    const size_t head = cmd_head_.load(std::memory_order_relaxed);
    const size_t next = (head + 1u) % kCmdQueueSize;
    if (next == cmd_tail_.load(std::memory_order_acquire)) {
      return;
    }
    cmd_queue_[head] = cmd;
    cmd_head_.store(next, std::memory_order_release);
  }

  void drain_commands() noexcept {
    size_t tail = cmd_tail_.load(std::memory_order_relaxed);
    const size_t head = cmd_head_.load(std::memory_order_acquire);
    while (tail != head) {
      apply_command(cmd_queue_[tail]);
      tail = (tail + 1u) % kCmdQueueSize;
    }
    cmd_tail_.store(tail, std::memory_order_release);
  }

  void apply_command(const Command& cmd) noexcept {
    switch (cmd.type) {
      case CmdType::ToggleRecord:
        handle_toggle_record();
        break;
      case CmdType::TogglePlay:
        handle_toggle_play();
        break;
      case CmdType::Stop:
        handle_stop();
        break;
      case CmdType::GoToStart:
        if (has_time_selection_ && sel_end_samples_ > sel_start_samples_ &&
            playhead_samples_ != sel_start_samples_) {
          playhead_samples_ = sel_start_samples_;
        } else {
          playhead_samples_ = 0u;
        }
        published_playhead_.store(playhead_samples_, std::memory_order_relaxed);
        break;
      case CmdType::Seek:
        playhead_samples_ = std::min(cmd.arg_u0, max_samples_ > 0u ? max_samples_ - 1u : 0u);
        break;
      case CmdType::SetTimeSelection: {
        const uint64_t a = std::min(cmd.arg_u0, max_samples_);
        const uint64_t b = std::min(cmd.arg_u1, max_samples_);
        if (b > a + 32u) {
          sel_start_samples_ = a;
          sel_end_samples_ = b;
          const double bar_smp = static_cast<double>(std::max<uint64_t>(1u, samples_per_bar()));
          double sb = static_cast<double>(a) / bar_smp;
          double eb = static_cast<double>(b) / bar_smp;
          if (std::abs(sb - std::round(sb)) < 0.002) sb = std::round(sb);
          if (std::abs(eb - std::round(eb)) < 0.002) eb = std::round(eb);
          sel_start_bars_ = std::max(0.0, sb);
          sel_end_bars_ = std::max(sel_start_bars_ + 0.0625, eb);
          last_synced_bpm_ = bpm_.load(std::memory_order_relaxed);
          last_synced_ts_num_ = time_sig_num_.load(std::memory_order_relaxed);
          last_synced_ts_den_ = time_sig_den_.load(std::memory_order_relaxed);
          has_time_selection_ = true;
          if (state_ == LooperState::Idle) {
            playhead_samples_ = sel_start_samples_;
          }
        }
        break;
      }
      case CmdType::ClearTimeSelection:
        has_time_selection_ = false;
        sel_start_samples_ = 0u;
        sel_end_samples_ = 0u;
        sel_start_bars_ = 0.0;
        sel_end_bars_ = 0.0;
        break;
      case CmdType::AddLayer:
        add_layer_internal(false);
        break;
      case CmdType::SelectLayer:
        if (cmd.arg_i0 >= 0 && cmd.arg_i0 < kMaxLayers &&
            layers_[static_cast<size_t>(cmd.arg_i0)].exists) {
          active_layer_ = cmd.arg_i0;
        }
        break;
      case CmdType::SelectClip:
        if (cmd.arg_i0 >= 0 && cmd.arg_i0 < kMaxLayers &&
            layers_[static_cast<size_t>(cmd.arg_i0)].exists) {
          active_layer_ = cmd.arg_i0;
          Layer& l = layers_[static_cast<size_t>(cmd.arg_i0)];
          if (cmd.arg_i1 >= 0 && cmd.arg_i1 < l.clip_count) {
            l.active_clip = cmd.arg_i1;
          }
        }
        break;
      case CmdType::DeleteLayer:
        delete_layer_internal(cmd.arg_i0);
        break;
      case CmdType::UndoLastLayer:
        undo_last_layer_internal();
        break;
      case CmdType::ScrapRecording:
        handle_scrap_recording();
        break;
      case CmdType::ClearAll:
        clear_all_internal();
        break;
      case CmdType::SetActiveTake:
        handle_set_active_take(cmd.arg_i0, cmd.arg_i1);
        break;
      case CmdType::CropToActiveTake:
        handle_crop_to_active_take(cmd.arg_i0);
        break;
      case CmdType::ClearLayer:
        clear_layer_buffer(cmd.arg_i0);
        recompute_timeline_length();
        break;
      case CmdType::MoveClip:
        handle_move_clip(cmd.arg_i0, cmd.arg_u0, cmd.arg_i1);
        break;
      case CmdType::TrimClip:
        handle_trim_clip(cmd.arg_i0, cmd.arg_u0, cmd.arg_u1, cmd.arg_u2);
        break;
      case CmdType::SetClipFades:
        handle_set_clip_fades(cmd.arg_i0, cmd.arg_u0, cmd.arg_u1);
        break;
      case CmdType::ToggleClipReverse:
        handle_toggle_clip_reverse(cmd.arg_i0);
        break;
      case CmdType::SplitClipAtPlayhead:
        handle_split_clip_at_playhead(cmd.arg_i0);
        break;
      case CmdType::DuplicateClip:
        handle_duplicate_clip(cmd.arg_i0, cmd.arg_u0, cmd.arg_i1);
        break;
      case CmdType::DeleteClip:
        handle_delete_clip(cmd.arg_i0);
        break;
    }
  }

  void capture_preset_for_layer(int layer_idx) noexcept {
    if (layer_idx < 0 || layer_idx >= kMaxLayers) return;
    if (meta_mutex_.try_lock()) {
      Layer& layer = layers_[static_cast<size_t>(layer_idx)];
      layer.preset_id = pending_preset_id_;
      layer.preset_name = pending_preset_name_;
      layer.preset_tag = pending_preset_tag_;
      if (ClipRegion* reg = active_clip_ptr(layer)) {
        reg->preset_id = pending_preset_id_;
        reg->preset_name = pending_preset_name_;
        reg->preset_tag = pending_preset_tag_;
      }
      meta_mutex_.unlock();
    }
  }

  void handle_toggle_record() noexcept {
    if (state_ == LooperState::CountIn || state_ == LooperState::CountInAuto) {
      state_ = LooperState::Idle;
      count_in_remaining_samples_ = 0u;
      count_in_remaining_beats_.store(0, std::memory_order_relaxed);
      return;
    }

    if (state_ == LooperState::Standby) {
      // Disarm standby -> keep playing if there is audio, otherwise Idle.
      cleanup_trailing_empty_auto_layer();
      state_ = (timeline_samples_ > 0u) ? LooperState::Playing : LooperState::Idle;
      return;
    }

    if (state_ == LooperState::Recording) {
      finalize_recording_on_stop();
      if (loop_enabled_.load(std::memory_order_relaxed) && timeline_samples_ > 0u) {
        state_ = LooperState::Playing;
      } else {
        state_ = LooperState::Idle;
        playhead_samples_ =
            (has_time_selection_ && sel_end_samples_ > sel_start_samples_) ? sel_start_samples_
                                                                           : 0u;
      }
      return;
    }

    // Ensure active_layer_ points to a valid existing layer (respect user's explicit selection!).
    if (active_layer_ < 0 || active_layer_ >= kMaxLayers ||
        !layers_[static_cast<size_t>(active_layer_)].exists) {
      ensure_armed_layer_ready();
    }

    // Live Punch-In when already Playing: drop straight into Recording at current playhead!
    if (state_ == LooperState::Playing) {
      begin_recording_now();
      return;
    }

    if (state_ == LooperState::Idle) {
      // Playhead-aware start:
      // - With Loop ON + Time Selection: snap start to sel_start_samples_.
      // - Without Time Selection or Loop OFF: record from current playhead_samples_!
      if (loop_enabled_.load(std::memory_order_relaxed) && has_time_selection_ &&
          sel_end_samples_ > sel_start_samples_) {
        playhead_samples_ = sel_start_samples_;
      }
      count_in_target_start_ = playhead_samples_;
      const auto ci_mode =
          static_cast<LooperCountInMode>(count_in_mode_.load(std::memory_order_relaxed));
      if (ci_mode == LooperCountInMode::OneBar || ci_mode == LooperCountInMode::TwoBars) {
        const uint64_t spb = samples_per_beat();
        const int bars = (ci_mode == LooperCountInMode::TwoBars) ? 2 : 1;
        count_in_remaining_samples_ = static_cast<uint64_t>(bars) * samples_per_bar();
        count_in_remaining_beats_.store(
            static_cast<int>((count_in_remaining_samples_ + spb - 1u) / spb),
            std::memory_order_relaxed);
        state_ = LooperState::CountIn;
        return;
      }
      if (ci_mode == LooperCountInMode::Auto) {
        preroll_write_pos_ = 0u;
        preroll_filled_ = 0u;
        auto_beat_phase_samples_ = 0u;
    auto_beat_idx_ = 0;
        count_in_remaining_beats_.store(0, std::memory_order_relaxed);
        state_ = LooperState::CountInAuto;
        return;
      }
    }

    begin_recording_now();
  }

  void handle_toggle_play() noexcept {
    if (state_ == LooperState::Playing) {
      state_ = LooperState::Idle;
      return;
    }
    if (state_ == LooperState::Recording) {
      finalize_recording_on_stop();
      state_ = (timeline_samples_ > 0u) ? LooperState::Playing : LooperState::Idle;
      return;
    }
    if (state_ == LooperState::Standby) {
      cleanup_trailing_empty_auto_layer();
      state_ = (timeline_samples_ > 0u) ? LooperState::Playing : LooperState::Idle;
      return;
    }
    if (state_ == LooperState::CountIn || state_ == LooperState::CountInAuto) {
      state_ = LooperState::Idle;
      count_in_remaining_samples_ = 0u;
      count_in_remaining_beats_.store(0, std::memory_order_relaxed);
      return;
    }
    if (timeline_samples_ > 0u) {
      if (has_time_selection_ && sel_end_samples_ > sel_start_samples_) {
        if (playhead_samples_ < sel_start_samples_ || playhead_samples_ >= sel_end_samples_) {
          playhead_samples_ = sel_start_samples_;
        }
      } else if (playhead_samples_ >= timeline_samples_) {
        playhead_samples_ = 0u;
      }
      state_ = LooperState::Playing;
    }
  }

  void handle_stop() noexcept {
    if (state_ == LooperState::Recording) {
      finalize_recording_on_stop();
    } else if (state_ == LooperState::Standby) {
      cleanup_trailing_empty_auto_layer();
    }
    state_ = LooperState::Idle;
    count_in_remaining_samples_ = 0u;
    count_in_remaining_beats_.store(0, std::memory_order_relaxed);
    playhead_samples_ =
        (has_time_selection_ && sel_end_samples_ > sel_start_samples_) ? sel_start_samples_ : 0u;
  }

  void ensure_armed_layer_ready() noexcept {
    if (active_layer_ >= 0 && active_layer_ < kMaxLayers) {
      Layer& cur = layers_[static_cast<size_t>(active_layer_)];
      if (cur.exists && !cur.has_audio) {
        return;
      }
    }
    for (int i = 0; i < kMaxLayers; ++i) {
      if (layers_[static_cast<size_t>(i)].exists && !layers_[static_cast<size_t>(i)].has_audio) {
        active_layer_ = i;
        return;
      }
    }
    if (add_layer_internal(false)) {
      return;
    }
    clear_layer_buffer(active_layer_);
  }

  int find_overlapping_clip_on_layer(const Layer& layer, uint64_t pos, uint64_t end_hint) const noexcept {
    for (int ci = 0; ci < layer.clip_count; ++ci) {
      const ClipTake* t = active_take_ptr_region(layer.clips[static_cast<size_t>(ci)]);
      if (!t || t->clip_length == 0u) continue;
      const uint64_t cs = t->start_sample;
      const uint64_t ce = cs + t->clip_length;
      if (pos >= cs && pos < ce) return ci;
      if (end_hint > pos && pos < ce && end_hint > cs) return ci;
    }
    return -1;
  }

  void begin_recording_now() noexcept {
    if (active_layer_ < 0 || active_layer_ >= kMaxLayers) {
      active_layer_ = 0;
    }
    Layer& layer = layers_[static_cast<size_t>(active_layer_)];
    layer.exists = true;

    const bool loop_on = loop_enabled_.load(std::memory_order_relaxed);
    // Capture free-length overdub wrap target when other layers/clips already exist.
    rec_loop_end_ = (loop_on && !has_time_selection_ && timeline_samples_ > 0u)
                        ? timeline_samples_
                        : 0u;
    wrapped_this_session_ = false;

    const int prev_clip_count = layer.clip_count;
    const int prev_active_clip = layer.active_clip;
    const bool prev_has_audio = layer.has_audio;
    pending_undo_kind_ = UndoKind::AddLayer;

    // Multi-clip vs. Takes overlap detection on active_layer_:
    // - If playhead overlaps an existing clip -> record a new Take on that clip.
    // - If playhead is in empty space on a layer with audio -> append a new ClipRegion!
    const uint64_t end_hint =
        (loop_on && has_time_selection_ &&
         sel_end_samples_ > sel_start_samples_ && playhead_samples_ == sel_start_samples_)
            ? sel_end_samples_
            : 0u;
    bool added_clip = false;
    if (!layer.has_audio || layer.clip_count <= 0) {
      layer.clip_count = 1;
      layer.active_clip = 0;
      reset_clip_region(layer.clips[0]);
      pending_undo_kind_ = UndoKind::AddLayer;
    } else {
      const int overlap_ci = find_overlapping_clip_on_layer(layer, playhead_samples_, end_hint);
      if (overlap_ci >= 0) {
        layer.active_clip = overlap_ci;
        pending_undo_kind_ = UndoKind::AddTake;
      } else if (layer.clip_count < kMaxClipsPerLayer) {
        const int new_ci = layer.clip_count++;
        reset_clip_region(layer.clips[static_cast<size_t>(new_ci)]);
        layer.active_clip = new_ci;
        added_clip = true;
        pending_undo_kind_ = UndoKind::AddClip;
      } else {
        state_ = LooperState::Idle;
        return;
      }
    }

    if (!allocate_take_on_layer(active_layer_, playhead_samples_)) {
      if (added_clip) {
        reset_clip_region(layer.clips[static_cast<size_t>(layer.clip_count - 1)]);
      }
      layer.clip_count = prev_clip_count;
      layer.active_clip = prev_active_clip;
      layer.has_audio = prev_has_audio;
      state_ = LooperState::Idle;
      return;
    }
    capture_preset_for_layer(active_layer_);
    rec_pass_start_sample_ = playhead_samples_;
    rec_pass_samples_ = 0u;
    rec_pass_peak_ = 0.0f;
    state_ = LooperState::Recording;
  }

  // Triggered from CountInAuto when RMS >= ~-28 dBFS over 2 ms.
  // Aligns Bar 1 Beat 1 to the nearest click beat and copies pre-roll attack samples with 5 ms fade-in.
  void trigger_auto_count_in_now(uint64_t spb, float trig_peak) noexcept {
    const uint64_t region_start =
        (has_time_selection_ && sel_end_samples_ > sel_start_samples_) ? sel_start_samples_
                                                                       : count_in_target_start_;
    playhead_samples_ = region_start;
    begin_recording_now();
    if (state_ != LooperState::Recording) {
      return;
    }

    Layer& layer = layers_[static_cast<size_t>(active_layer_)];
    ClipTake* take = active_take_ptr(layer);
    if (!take || take->buffer_idx < 0) {
      return;
    }

    // Calculate nearest-beat offset:
    const size_t attack_lookback =
        static_cast<size_t>(std::llround(sample_rate_ * 0.010));
    size_t copy_n = 0u;
    if (auto_beat_phase_samples_ <= spb / 2u) {
      copy_n = static_cast<size_t>(std::min<uint64_t>(auto_beat_phase_samples_, preroll_filled_));
      if (copy_n < attack_lookback) {
        copy_n = std::min(attack_lookback, preroll_filled_);
      }
    } else {
      copy_n = std::min(attack_lookback, preroll_filled_);
    }

    if (copy_n > 0u && preroll_capacity_ > 0u) {
      BufferSlot& buf = buffer_pool_[static_cast<size_t>(take->buffer_idx)];
      const size_t start_ring =
          (preroll_write_pos_ + preroll_capacity_ - copy_n) % preroll_capacity_;
      const size_t fade_in_n = std::min(copy_n, static_cast<size_t>(crossfade_samples_));
      for (size_t k = 0u; k < copy_n && (region_start + k) < max_samples_; ++k) {
        const size_t ridx = (start_ring + k) % preroll_capacity_;
        const float env = (fade_in_n > 0u && k < fade_in_n)
                              ? (static_cast<float>(k) / static_cast<float>(fade_in_n))
                              : 1.0f;
        const float sl = preroll_l_[ridx] * env;
        const float sr = preroll_r_[ridx] * env;
        buf.left[k] = sl;
        buf.right[k] = sr;
        const float pk = std::max(std::fabs(sl), std::fabs(sr));
        const size_t blk = k / kPeakBlockSamples;
        if (blk < buf.peak_cache.size() && pk > buf.peak_cache[blk]) {
          buf.peak_cache[blk] = pk;
        }
        if (pk > rec_pass_peak_) {
          rec_pass_peak_ = pk;
        }
      }
      take->rec_length = copy_n;
      take->clip_length = copy_n;
      rec_pass_samples_ = copy_n;
      rec_pass_peak_ = std::max(rec_pass_peak_, trig_peak);
      playhead_samples_ = std::min(region_start + copy_n, max_samples_ - 1u);
      if (region_start + copy_n > timeline_samples_) {
        timeline_samples_ = region_start + copy_n;
      }
    }
  }

  void handle_record_loop_wrap(uint64_t region_start, uint64_t region_end) noexcept {
    (void)region_end;
    wrapped_this_session_ = true;
    const bool auto_layer_on = auto_layer_.load(std::memory_order_relaxed);
    const bool had_audio = (rec_pass_peak_ >= kSilenceThresholdLinear) && (rec_pass_samples_ > 0u);

    if (!auto_layer_on) {
      // Smart Takes mode (default):
      if (!had_audio) {
        // Silent pass: wipe current take buffer and reuse cleanly without clutter.
        wipe_active_take_buffer(active_layer_, region_start);
        rec_pass_start_sample_ = region_start;
        rec_pass_samples_ = 0u;
        rec_pass_peak_ = 0.0f;
        return;
      }

      // Finalize current take and immediately open Take N+1 on the SAME layer!
      finalize_active_recording(false);
      if (allocate_take_on_layer(active_layer_, region_start)) {
        pending_undo_kind_ = UndoKind::AddTake;
        rec_pass_start_sample_ = region_start;
        rec_pass_samples_ = 0u;
        rec_pass_peak_ = 0.0f;
        state_ = LooperState::Recording;
      } else {
        state_ = LooperState::Playing;
      }
      return;
    }

    // Auto-Layer mode:
    if (!had_audio) {
      wipe_active_take_buffer(active_layer_, region_start);
      rec_pass_start_sample_ = region_start;
      rec_pass_samples_ = 0u;
      rec_pass_peak_ = 0.0f;
      return;
    }

    finalize_active_recording(false);
    if (find_or_add_empty_layer(true)) {
      capture_preset_for_layer(active_layer_);
      if (allocate_take_on_layer(active_layer_, region_start)) {
        pending_undo_kind_ = UndoKind::AddLayer;
        rec_pass_start_sample_ = region_start;
        rec_pass_samples_ = 0u;
        rec_pass_peak_ = 0.0f;
        state_ = LooperState::Recording;
        return;
      }
    }
    state_ = LooperState::Playing;
  }

  // Called when user presses Stop or Rec to end a recording pass.
  // Only auto-discards stub (< 1 beat) passes after a loop wrap in Loop mode.
  void finalize_recording_on_stop() noexcept {
    if (active_layer_ < 0 || active_layer_ >= kMaxLayers) return;
    Layer& layer = layers_[static_cast<size_t>(active_layer_)];
    ClipRegion* reg = active_clip_ptr(layer);
    const int reg_takes = reg ? reg->take_count : 0;

    const bool had_audio = (rec_pass_peak_ >= kSilenceThresholdLinear) && (rec_pass_samples_ > 0u);
    const bool has_loop_region = (has_time_selection_ && sel_end_samples_ > sel_start_samples_);
    const bool loop_on = loop_enabled_.load(std::memory_order_relaxed);
    const bool stub_after_wrap = loop_on && has_loop_region &&
                                 rec_pass_start_sample_ == sel_start_samples_ &&
                                 wrapped_this_session_ &&
                                 (rec_pass_samples_ < samples_per_beat());

    if (!auto_layer_.load(std::memory_order_relaxed) && reg_takes > 1 &&
        (!had_audio || stub_after_wrap)) {
      discard_active_take_and_restore_previous(active_layer_);
      recompute_timeline_length();
      if (layer.has_audio) {
        find_or_add_empty_layer(false);
      }
      return;
    }

    if (auto_layer_.load(std::memory_order_relaxed) && layer.auto_created &&
        (!had_audio || stub_after_wrap)) {
      delete_layer_internal(active_layer_);
      if (timeline_samples_ > 0u) {
        find_or_add_empty_layer(false);
      }
      return;
    }

    finalize_active_recording(!had_audio);
    // Always leave an empty armed channel ready for auditioning the next preset/volume!
    if (had_audio && layer.has_audio) {
      find_or_add_empty_layer(false);
    }
  }

  void cleanup_trailing_empty_auto_layer() noexcept {
    if (active_layer_ >= 0 && active_layer_ < kMaxLayers) {
      Layer& layer = layers_[static_cast<size_t>(active_layer_)];
      if (layer.auto_created && !layer.has_audio && layer_count_ > 1) {
        delete_layer_internal(active_layer_);
      }
    }
  }

  // Musical Scrap (Undo during Recording / Standby):
  // - In Auto-Layer: collapses current in-progress layer, pops the previous completed layer from
  //   undo_stack_, clears it, and jumps back to that previous empty layer.
  // - In Smart Takes: 1st Scrap mid-pass cancels current pass into Standby/Bar 1; 2nd Scrap (or
  //   right after wrap) pops the previous completed take and restores the take before it.
  // - Transport stays in time in Standby ("Re-armed for Bar 1") if other layers have audio,
  //   or resets straight to Bar 1 if solo.
  void handle_scrap_recording() noexcept {
    if (state_ != LooperState::Recording && state_ != LooperState::Standby) {
      undo_last_layer_internal();
      return;
    }

    const uint64_t region_start =
        (has_time_selection_ && sel_end_samples_ > sel_start_samples_) ? sel_start_samples_ : 0u;
    const uint64_t spb = samples_per_beat();
    const bool auto_layer_on = auto_layer_.load(std::memory_order_relaxed);

    if (auto_layer_on) {
      const bool mid_pass = (state_ == LooperState::Recording) && (rec_pass_samples_ >= spb / 2u);
      const int cur_idx = active_layer_;
      clear_layer_buffer(cur_idx);
      if (!mid_pass && undo_depth_ > 0) {
        if (layer_count_ > 1 && layers_[static_cast<size_t>(cur_idx)].auto_created) {
          layers_[static_cast<size_t>(cur_idx)].exists = false;
          layers_[static_cast<size_t>(cur_idx)].auto_created = false;
          recount_layers();
        }
        // Pop previous completed entry and jump back to it empty!
        const UndoEntry prev_entry = undo_stack_[static_cast<size_t>(--undo_depth_)];
        const int prev_idx = prev_entry.layer_idx;
        if (prev_idx >= 0 && prev_idx < kMaxLayers) {
          clear_layer_buffer(prev_idx);
          layers_[static_cast<size_t>(prev_idx)].exists = true;
          active_layer_ = prev_idx;
          recount_layers();
        }
      }
      recompute_timeline_length();
    } else {
      // Smart Takes mode:
      Layer& layer = layers_[static_cast<size_t>(active_layer_)];
      ClipRegion* reg = active_clip_ptr(layer);
      const bool mid_pass = (state_ == LooperState::Recording) && (rec_pass_samples_ >= spb / 2u);
      if (mid_pass) {
        // 1st Scrap mid-pass: discard current in-progress pass only.
        discard_active_take_and_restore_previous(active_layer_);
      } else {
        // In Standby or right after wrap: pop the last completed take too!
        if (state_ == LooperState::Recording && reg && reg->take_count > 1) {
          discard_active_take_and_restore_previous(active_layer_);
        }
        reg = active_clip_ptr(layer);
        if (reg && reg->take_count > 0) {
          discard_active_take_and_restore_previous(active_layer_);
        }
      }
      recompute_timeline_length();
    }

    // Check if any OTHER layer still has audio to keep the groove playing.
    bool other_layers_playing = false;
    for (int i = 0; i < kMaxLayers; ++i) {
      if (i != active_layer_ && layers_[static_cast<size_t>(i)].exists &&
          layers_[static_cast<size_t>(i)].has_audio) {
        other_layers_playing = true;
        break;
      }
    }

    if (other_layers_playing && loop_enabled_.load(std::memory_order_relaxed)) {
      // Keep the groove in time and enter Standby ("Re-armed for Bar 1").
      rec_pass_samples_ = 0u;
      rec_pass_peak_ = 0.0f;
      state_ = LooperState::Standby;
    } else {
      // No other layers playing: jump straight back to Bar 1 for instant retry!
      playhead_samples_ = region_start;
      begin_recording_now();
    }
  }

  void wipe_active_take_buffer(int layer_idx, uint64_t new_start) noexcept {
    if (layer_idx < 0 || layer_idx >= kMaxLayers) return;
    ClipTake* t = active_take_ptr(layers_[static_cast<size_t>(layer_idx)]);
    if (!t || t->buffer_idx < 0) return;
    clear_buffer_slot(t->buffer_idx, t->rec_length);
    t->start_sample = new_start;
    t->src_offset = 0u;
    t->clip_length = 0u;
    t->rec_length = 0u;
    t->fade_in_samples = 0u;
    t->fade_out_samples = 0u;
    t->reversed = false;
  }

  void remove_clip_region(Layer& layer, int clip_idx) noexcept {
    if (clip_idx < 0 || clip_idx >= layer.clip_count) return;
    ClipRegion& reg = layer.clips[static_cast<size_t>(clip_idx)];
    for (int k = 0; k < reg.take_count; ++k) {
      release_buffer_slot(reg.takes[static_cast<size_t>(k)].buffer_idx,
                          reg.takes[static_cast<size_t>(k)].rec_length);
    }
    for (int k = clip_idx + 1; k < layer.clip_count; ++k) {
      layer.clips[static_cast<size_t>(k - 1)] = layer.clips[static_cast<size_t>(k)];
    }
    reset_clip_region(layer.clips[static_cast<size_t>(layer.clip_count - 1)]);
    --layer.clip_count;
    layer.active_clip = std::clamp(layer.active_clip, 0, std::max(0, layer.clip_count - 1));
    bool any_audio = false;
    for (int ci = 0; ci < layer.clip_count; ++ci) {
      const ClipTake* t = active_take_ptr_region(layer.clips[static_cast<size_t>(ci)]);
      if (t && t->clip_length > 0u) {
        any_audio = true;
        break;
      }
    }
    layer.has_audio = any_audio;
  }

  void discard_active_take_and_restore_previous(int layer_idx) noexcept {
    if (layer_idx < 0 || layer_idx >= kMaxLayers) return;
    Layer& layer = layers_[static_cast<size_t>(layer_idx)];
    ClipRegion* reg = active_clip_ptr(layer);
    if (!reg || reg->take_count <= 0) return;

    const int cur = reg->active_take;
    if (cur >= 0 && cur < reg->take_count) {
      release_buffer_slot(reg->takes[static_cast<size_t>(cur)].buffer_idx,
                          reg->takes[static_cast<size_t>(cur)].rec_length);
      for (int k = cur + 1; k < reg->take_count; ++k) {
        reg->takes[static_cast<size_t>(k - 1)] = reg->takes[static_cast<size_t>(k)];
      }
      reg->takes[static_cast<size_t>(reg->take_count - 1)] = ClipTake{};
      --reg->take_count;
    }
    if (reg->take_count > 0) {
      reg->active_take = reg->take_count - 1;
      layer.has_audio = true;
    } else {
      remove_clip_region(layer, layer.active_clip);
    }
  }

  void finalize_active_recording(bool force_discard) noexcept {
    if (active_layer_ < 0 || active_layer_ >= kMaxLayers) {
      return;
    }
    Layer& layer = layers_[static_cast<size_t>(active_layer_)];
    ClipTake* take = active_take_ptr(layer);
    if (!take || take->buffer_idx < 0 || force_discard || rec_pass_samples_ == 0u) {
      discard_active_take_and_restore_previous(active_layer_);
      recompute_timeline_length();
      return;
    }

    // Apply short fade-out at the end of the recorded segment to eliminate clicks.
    BufferSlot& buf = buffer_pool_[static_cast<size_t>(take->buffer_idx)];
    const uint64_t end_pos = std::min(take->rec_length, max_samples_);
    const uint64_t fade_len = std::min<uint64_t>(crossfade_samples_, rec_pass_samples_);
    if (end_pos >= fade_len && fade_len > 0u) {
      const uint64_t fade_start = end_pos - fade_len;
      for (uint64_t k = 0u; k < fade_len; ++k) {
        const float env = 1.0f - (static_cast<float>(k) / static_cast<float>(fade_len));
        const size_t idx = static_cast<size_t>(fade_start + k);
        buf.left[idx] *= env;
        buf.right[idx] *= env;
      }
    }

    layer.has_audio = true;
    layer.auto_created = false;
    if (ClipRegion* cur_reg = active_clip_ptr(layer)) {
      push_undo_entry(pending_undo_kind_, active_layer_, layer.active_clip, cur_reg->active_take);
    } else {
      push_undo_entry(pending_undo_kind_, active_layer_, 0, 0);
    }
    recompute_timeline_length();
  }

  void handle_set_active_take(int layer_idx, int take_idx) noexcept {
    if (layer_idx < 0 || layer_idx >= kMaxLayers) return;
    Layer& layer = layers_[static_cast<size_t>(layer_idx)];
    ClipRegion* reg = active_clip_ptr(layer);
    if (!layer.exists || !reg || take_idx < 0 || take_idx >= reg->take_count) return;
    reg->active_take = take_idx;
    recompute_timeline_length();
  }

  void handle_crop_to_active_take(int layer_idx) noexcept {
    if (layer_idx < 0 || layer_idx >= kMaxLayers) return;
    Layer& layer = layers_[static_cast<size_t>(layer_idx)];
    ClipRegion* reg = active_clip_ptr(layer);
    if (!layer.exists || !reg || reg->take_count <= 1) return;
    const int keep = std::clamp(reg->active_take, 0, reg->take_count - 1);
    const ClipTake kept = reg->takes[static_cast<size_t>(keep)];
    for (int k = 0; k < reg->take_count; ++k) {
      if (k != keep) {
        release_buffer_slot(reg->takes[static_cast<size_t>(k)].buffer_idx,
                            reg->takes[static_cast<size_t>(k)].rec_length);
      }
      reg->takes[static_cast<size_t>(k)] = ClipTake{};
    }
    reg->takes[0] = kept;
    reg->take_count = 1;
    reg->active_take = 0;
    recompute_timeline_length();
  }

  void handle_move_clip(int layer_idx, uint64_t new_start, int target_layer_idx) noexcept {
    if (layer_idx < 0 || layer_idx >= kMaxLayers) return;
    Layer& src = layers_[static_cast<size_t>(layer_idx)];
    ClipRegion* reg = active_clip_ptr(src);
    ClipTake* clip = active_take_ptr(src);
    if (!src.exists || !src.has_audio || !reg || !clip) return;

    const uint64_t clamped_start =
        (max_samples_ > clip->clip_length)
            ? std::min(new_start, max_samples_ - clip->clip_length)
            : 0u;
    clip->start_sample = clamped_start;

    if (target_layer_idx >= 0 && target_layer_idx < kMaxLayers &&
        target_layer_idx != layer_idx &&
        layers_[static_cast<size_t>(target_layer_idx)].exists) {
      Layer& dst = layers_[static_cast<size_t>(target_layer_idx)];
      if (dst.clip_count < kMaxClipsPerLayer &&
          find_overlapping_clip_on_layer(dst, clamped_start, clamped_start + clip->clip_length) < 0) {
        const int dst_ci = dst.clip_count++;
        dst.clips[static_cast<size_t>(dst_ci)] = *reg;
        dst.active_clip = dst_ci;
        dst.has_audio = true;
        dst.preset_id = reg->preset_id;
        dst.preset_name = reg->preset_name;
        dst.preset_tag = reg->preset_tag;
        for (int k = src.active_clip + 1; k < src.clip_count; ++k) {
          src.clips[static_cast<size_t>(k - 1)] = src.clips[static_cast<size_t>(k)];
        }
        reset_clip_region(src.clips[static_cast<size_t>(src.clip_count - 1)]);
        --src.clip_count;
        src.active_clip = std::clamp(src.active_clip, 0, std::max(0, src.clip_count - 1));
        src.has_audio = (src.clip_count > 0);
        active_layer_ = target_layer_idx;
      } else {
        std::swap(src.clips, dst.clips);
        std::swap(src.clip_count, dst.clip_count);
        std::swap(src.active_clip, dst.active_clip);
        std::swap(src.has_audio, dst.has_audio);
        std::swap(src.preset_id, dst.preset_id);
        std::swap(src.preset_name, dst.preset_name);
        std::swap(src.preset_tag, dst.preset_tag);
        active_layer_ = target_layer_idx;
      }
    }

    recompute_timeline_length();
  }

  void handle_trim_clip(int layer_idx,
                        uint64_t new_start,
                        uint64_t new_src_offset,
                        uint64_t new_clip_length) noexcept {
    if (layer_idx < 0 || layer_idx >= kMaxLayers) return;
    Layer& layer = layers_[static_cast<size_t>(layer_idx)];
    ClipTake* clip = active_take_ptr(layer);
    if (!layer.exists || !layer.has_audio || !clip || clip->rec_length == 0u) return;

    const uint64_t min_len = std::min<uint64_t>(clip->rec_length, 256u);
    const uint64_t clamped_off = std::min(new_src_offset, clip->rec_length - min_len);
    const uint64_t max_avail = clip->rec_length - clamped_off;
    const uint64_t clamped_len = std::clamp(new_clip_length, min_len, max_avail);
    const uint64_t clamped_start =
        (max_samples_ > clamped_len) ? std::min(new_start, max_samples_ - clamped_len) : 0u;

    clip->start_sample = clamped_start;
    clip->src_offset = clamped_off;
    clip->clip_length = clamped_len;
    if (clip->fade_in_samples > clamped_len) clip->fade_in_samples = clamped_len;
    if (clip->fade_out_samples > clamped_len) clip->fade_out_samples = clamped_len;
    recompute_timeline_length();
  }

  void handle_set_clip_fades(int layer_idx,
                             uint64_t fade_in,
                             uint64_t fade_out) noexcept {
    if (layer_idx < 0 || layer_idx >= kMaxLayers) return;
    Layer& layer = layers_[static_cast<size_t>(layer_idx)];
    ClipTake* clip = active_take_ptr(layer);
    if (!layer.exists || !layer.has_audio || !clip) return;
    clip->fade_in_samples = std::min(fade_in, clip->clip_length);
    clip->fade_out_samples = std::min(fade_out, clip->clip_length);
  }

  void handle_toggle_clip_reverse(int layer_idx) noexcept {
    if (layer_idx < 0 || layer_idx >= kMaxLayers) return;
    Layer& layer = layers_[static_cast<size_t>(layer_idx)];
    ClipTake* clip = active_take_ptr(layer);
    if (!layer.exists || !layer.has_audio || !clip) return;
    clip->reversed = !clip->reversed;
  }

  void handle_split_clip_at_playhead(int layer_idx) noexcept {
    if (layer_idx < 0 || layer_idx >= kMaxLayers) return;
    Layer& layer = layers_[static_cast<size_t>(layer_idx)];
    ClipRegion* reg = active_clip_ptr(layer);
    ClipTake* clip = active_take_ptr(layer);
    if (!layer.exists || !layer.has_audio || !reg || !clip || clip->buffer_idx < 0) return;

    const uint64_t split_pos = playhead_samples_;
    if (split_pos <= clip->start_sample + 256u ||
        split_pos + 256u >= clip->start_sample + clip->clip_length) {
      return;
    }

    const uint64_t left_len = split_pos - clip->start_sample;
    const uint64_t right_len = clip->clip_length - left_len;
    const bool same_layer = (layer.clip_count < kMaxClipsPerLayer);
    int dst_layer_idx = same_layer ? layer_idx : find_empty_layer_or_add();
    if (dst_layer_idx < 0) return;
    const int shared_buf_idx = clip->buffer_idx;
    retain_buffer_slot(shared_buf_idx);

    Layer& dst_layer = layers_[static_cast<size_t>(dst_layer_idx)];
    dst_layer.exists = true;
    dst_layer.has_audio = true;
    const int new_ci = same_layer ? dst_layer.clip_count++ : 0;
    if (!same_layer) {
      dst_layer.clip_count = 1;
      dst_layer.active_clip = 0;
      dst_layer.preset_id = reg->preset_id;
      dst_layer.preset_name = reg->preset_name;
      dst_layer.preset_tag = reg->preset_tag;
    }
    ClipRegion& right_reg = dst_layer.clips[static_cast<size_t>(new_ci)];
    reset_clip_region(right_reg);
    right_reg.take_count = 1;
    right_reg.active_take = 0;
    right_reg.preset_id = reg->preset_id;
    right_reg.preset_name = reg->preset_name;
    right_reg.preset_tag = reg->preset_tag;

    ClipTake& right_take = right_reg.takes[0];
    right_take = *clip;
    right_take.buffer_idx = shared_buf_idx;
    right_take.start_sample = split_pos;
    right_take.src_offset = clip->reversed ? clip->src_offset : (clip->src_offset + left_len);
    right_take.clip_length = right_len;
    right_take.fade_in_samples = std::min(crossfade_samples_, right_len / 2u);

    // Trim left half.
    if (clip->reversed) {
      clip->src_offset += right_len;
    }
    clip->clip_length = left_len;
    clip->fade_out_samples = std::min(crossfade_samples_, left_len / 2u);

    recount_layers();
    recompute_timeline_length();
  }

  void handle_duplicate_clip(int layer_idx, uint64_t new_start, int target_layer_idx) noexcept {
    if (layer_idx < 0 || layer_idx >= kMaxLayers) return;
    Layer& src = layers_[static_cast<size_t>(layer_idx)];
    ClipRegion* reg = active_clip_ptr(src);
    ClipTake* clip = active_take_ptr(src);
    if (!src.exists || !src.has_audio || !reg || !clip || clip->buffer_idx < 0) return;

    const uint64_t clamped_start =
        (max_samples_ > clip->clip_length)
            ? std::min(new_start, max_samples_ - clip->clip_length)
            : 0u;
    const uint64_t dup_end = clamped_start + clip->clip_length;

    int dst_idx = -1;
    bool append_to_dst = false;
    const int preferred_layer = (target_layer_idx >= 0 && target_layer_idx < kMaxLayers)
                                    ? target_layer_idx
                                    : layer_idx;
    if (layers_[static_cast<size_t>(preferred_layer)].exists) {
      Layer& pref = layers_[static_cast<size_t>(preferred_layer)];
      if (!pref.has_audio) {
        dst_idx = preferred_layer;
      } else if (pref.clip_count < kMaxClipsPerLayer &&
                 find_overlapping_clip_on_layer(pref, clamped_start, dup_end) < 0) {
        dst_idx = preferred_layer;
        append_to_dst = true;
      }
    }
    if (dst_idx < 0) {
      dst_idx = find_empty_layer_or_add();
    }
    if (dst_idx < 0) return;

    const int shared_buf_idx = clip->buffer_idx;
    retain_buffer_slot(shared_buf_idx);

    Layer& dst = layers_[static_cast<size_t>(dst_idx)];
    dst.exists = true;
    dst.has_audio = true;
    const int dst_ci = append_to_dst ? dst.clip_count++ : 0;
    if (!append_to_dst) {
      dst.clip_count = 1;
      dst.preset_id = reg->preset_id;
      dst.preset_name = reg->preset_name;
      dst.preset_tag = reg->preset_tag;
    }
    dst.active_clip = dst_ci;
    ClipRegion& dst_reg = dst.clips[static_cast<size_t>(dst_ci)];
    reset_clip_region(dst_reg);
    dst_reg.take_count = 1;
    dst_reg.active_take = 0;
    dst_reg.preset_id = reg->preset_id;
    dst_reg.preset_name = reg->preset_name;
    dst_reg.preset_tag = reg->preset_tag;

    ClipTake& dup = dst_reg.takes[0];
    dup = *clip;
    dup.buffer_idx = shared_buf_idx;
    dup.start_sample = clamped_start;

    active_layer_ = dst_idx;
    push_undo_entry(UndoKind::DuplicateClip, dst_idx, dst_ci, 0);
    recount_layers();
    recompute_timeline_length();
  }

  void handle_delete_clip(int layer_idx) noexcept {
    if (layer_idx < 0 || layer_idx >= kMaxLayers) return;
    Layer& layer = layers_[static_cast<size_t>(layer_idx)];
    if (layer.clip_count > 1) {
      remove_clip_region(layer, layer.active_clip);
    } else {
      clear_layer_buffer(layer_idx);
    }
    recompute_timeline_length();
    if (timeline_samples_ == 0u && state_ == LooperState::Playing) {
      state_ = LooperState::Idle;
      playhead_samples_ = 0u;
    }
  }

  int find_empty_layer_or_add() noexcept {
    for (int i = 0; i < kMaxLayers; ++i) {
      if (layers_[static_cast<size_t>(i)].exists && !layers_[static_cast<size_t>(i)].has_audio) {
        return i;
      }
    }
    for (int i = 0; i < kMaxLayers; ++i) {
      if (!layers_[static_cast<size_t>(i)].exists) {
        reset_layer_struct(layers_[static_cast<size_t>(i)]);
        layers_[static_cast<size_t>(i)].exists = true;
        recount_layers();
        return i;
      }
    }
    return -1;
  }

  bool find_or_add_empty_layer(bool mark_auto_created) noexcept {
    for (int i = 0; i < kMaxLayers; ++i) {
      if (layers_[static_cast<size_t>(i)].exists && !layers_[static_cast<size_t>(i)].has_audio) {
        active_layer_ = i;
        return true;
      }
    }
    return add_layer_internal(mark_auto_created);
  }

  bool add_layer_internal(bool mark_auto_created) noexcept {
    for (int i = 0; i < kMaxLayers; ++i) {
      if (!layers_[static_cast<size_t>(i)].exists) {
        reset_layer_struct(layers_[static_cast<size_t>(i)]);
        layers_[static_cast<size_t>(i)].exists = true;
        layers_[static_cast<size_t>(i)].auto_created = mark_auto_created;
        active_layer_ = i;
        recount_layers();
        return true;
      }
    }
    return false;
  }

  void delete_layer_internal(int idx) noexcept {
    if (idx < 0 || idx >= kMaxLayers || !layers_[static_cast<size_t>(idx)].exists) {
      return;
    }
    clear_layer_buffer(idx);
    if (layer_count_ > 1) {
      layers_[static_cast<size_t>(idx)].exists = false;
      layers_[static_cast<size_t>(idx)].auto_created = false;
      layers_[static_cast<size_t>(idx)].muted.store(false, std::memory_order_relaxed);
      layers_[static_cast<size_t>(idx)].solo.store(false, std::memory_order_relaxed);
      layers_[static_cast<size_t>(idx)].volume.store(1.0f, std::memory_order_relaxed);
    }
    recount_layers();
    if (!layers_[static_cast<size_t>(active_layer_)].exists) {
      for (int i = 0; i < kMaxLayers; ++i) {
        if (layers_[static_cast<size_t>(i)].exists) {
          active_layer_ = i;
          break;
        }
      }
    }
    recompute_timeline_length();
    if (timeline_samples_ == 0u && state_ == LooperState::Playing) {
      state_ = LooperState::Idle;
      playhead_samples_ = 0u;
    }
  }

  void undo_last_layer_internal() noexcept {
    if (state_ == LooperState::Recording || state_ == LooperState::Standby) {
      handle_scrap_recording();
      return;
    }
    if (undo_depth_ <= 0) {
      return;
    }
    const UndoEntry entry = undo_stack_[static_cast<size_t>(--undo_depth_)];
    const int idx = entry.layer_idx;
    if (idx < 0 || idx >= kMaxLayers || !layers_[static_cast<size_t>(idx)].exists) {
      return;
    }
    Layer& layer = layers_[static_cast<size_t>(idx)];
    if (entry.kind == UndoKind::AddTake && entry.clip_idx >= 0 &&
        entry.clip_idx < layer.clip_count) {
      ClipRegion& reg = layer.clips[static_cast<size_t>(entry.clip_idx)];
      if (reg.take_count > 1) {
        const int remove_ti = std::clamp(entry.take_idx, 0, reg.take_count - 1);
        release_buffer_slot(reg.takes[static_cast<size_t>(remove_ti)].buffer_idx,
                            reg.takes[static_cast<size_t>(remove_ti)].rec_length);
        for (int k = remove_ti + 1; k < reg.take_count; ++k) {
          reg.takes[static_cast<size_t>(k - 1)] = reg.takes[static_cast<size_t>(k)];
        }
        reg.takes[static_cast<size_t>(reg.take_count - 1)] = ClipTake{};
        --reg.take_count;
        reg.active_take = std::clamp(reg.active_take, 0, reg.take_count - 1);
        recompute_timeline_length();
        return;
      }
    }
    if ((entry.kind == UndoKind::AddClip || entry.kind == UndoKind::DuplicateClip) &&
        layer.clip_count > 1 && entry.clip_idx >= 0 && entry.clip_idx < layer.clip_count) {
      remove_clip_region(layer, entry.clip_idx);
      recompute_timeline_length();
      if (timeline_samples_ == 0u && state_ == LooperState::Playing) {
        state_ = LooperState::Idle;
        playhead_samples_ = 0u;
      }
      return;
    }
    delete_layer_internal(idx);
  }

  void clear_all_internal() noexcept {
    for (int i = 0; i < kMaxLayers; ++i) {
      clear_layer_buffer(i);
      reset_layer_struct(layers_[static_cast<size_t>(i)]);
      layers_[static_cast<size_t>(i)].exists = (i == 0);
    }
    layer_count_ = 1;
    active_layer_ = 0;
    reset_transport_unlocked();
  }

  void clear_layer_buffer(int idx) noexcept {
    if (idx < 0 || idx >= kMaxLayers) {
      return;
    }
    Layer& layer = layers_[static_cast<size_t>(idx)];
    for (int ci = 0; ci < layer.clip_count; ++ci) {
      ClipRegion& reg = layer.clips[static_cast<size_t>(ci)];
      for (int k = 0; k < reg.take_count; ++k) {
        release_buffer_slot(reg.takes[static_cast<size_t>(k)].buffer_idx,
                            reg.takes[static_cast<size_t>(k)].rec_length);
      }
      reset_clip_region(reg);
    }
    layer.clip_count = 0;
    layer.active_clip = 0;
    layer.has_audio = false;
  }

  void recount_layers() noexcept {
    int count = 0;
    for (int i = 0; i < kMaxLayers; ++i) {
      if (layers_[static_cast<size_t>(i)].exists) {
        ++count;
      }
    }
    layer_count_ = std::max(1, count);
  }

  void recompute_timeline_length() noexcept {
    uint64_t max_end = 0u;
    for (int i = 0; i < kMaxLayers; ++i) {
      const Layer& layer = layers_[static_cast<size_t>(i)];
      if (!layer.exists || !layer.has_audio) continue;
      for (int ci = 0; ci < layer.clip_count; ++ci) {
        const ClipTake* clip = active_take_ptr_region(layer.clips[static_cast<size_t>(ci)]);
        if (clip && clip->clip_length > 0u) {
          max_end = std::max(max_end, clip->start_sample + clip->clip_length);
        }
      }
    }
    timeline_samples_ = max_end;
  }

  void push_undo_entry(UndoKind kind, int layer_idx, int clip_idx = 0, int take_idx = 0) noexcept {
    const UndoEntry entry{kind, layer_idx, clip_idx, take_idx};
    if (undo_depth_ < kUndoStackMax) {
      undo_stack_[static_cast<size_t>(undo_depth_++)] = entry;
    } else {
      for (int i = 1; i < kUndoStackMax; ++i) {
        undo_stack_[static_cast<size_t>(i - 1)] = undo_stack_[static_cast<size_t>(i)];
      }
      undo_stack_[kUndoStackMax - 1] = entry;
    }
  }

  void sync_selection_samples_from_bars() noexcept {
    last_synced_bpm_ = bpm_.load(std::memory_order_relaxed);
    last_synced_ts_num_ = time_sig_num_.load(std::memory_order_relaxed);
    last_synced_ts_den_ = time_sig_den_.load(std::memory_order_relaxed);
    if (!has_time_selection_) return;
    const double bar_smp = static_cast<double>(samples_per_bar());
    const uint64_t s0 =
        static_cast<uint64_t>(std::llround(std::max(0.0, sel_start_bars_) * bar_smp));
    const uint64_t s1 =
        static_cast<uint64_t>(std::llround(std::max(sel_start_bars_, sel_end_bars_) * bar_smp));
    sel_start_samples_ = std::min(s0, max_samples_);
    sel_end_samples_ = std::min(std::max(s1, sel_start_samples_ + 64u), max_samples_);
    if (state_ == LooperState::Idle && playhead_samples_ > sel_end_samples_) {
      playhead_samples_ = sel_start_samples_;
      published_playhead_.store(playhead_samples_, std::memory_order_relaxed);
    }
  }

  void sync_selection_if_tempo_changed() noexcept {
    if (bpm_.load(std::memory_order_relaxed) != last_synced_bpm_ ||
        time_sig_num_.load(std::memory_order_relaxed) != last_synced_ts_num_ ||
        time_sig_den_.load(std::memory_order_relaxed) != last_synced_ts_den_) {
      sync_selection_samples_from_bars();
    }
  }

  void reset_transport_unlocked() noexcept {
    state_ = LooperState::Idle;
    playhead_samples_ = 0u;
    timeline_samples_ = 0u;
    has_time_selection_ = false;
    sel_start_samples_ = 0u;
    sel_end_samples_ = 0u;
    sel_start_bars_ = 0.0;
    sel_end_bars_ = 0.0;
    count_in_remaining_samples_ = 0u;
    count_in_remaining_beats_.store(0, std::memory_order_relaxed);
    rec_pass_start_sample_ = 0u;
    rec_pass_samples_ = 0u;
    rec_pass_peak_ = 0.0f;
    preroll_write_pos_ = 0u;
    preroll_filled_ = 0u;
    auto_beat_phase_samples_ = 0u;
    auto_beat_idx_ = 0;
    undo_depth_ = 0;
    published_state_.store(static_cast<uint8_t>(LooperState::Idle), std::memory_order_relaxed);
    published_playhead_.store(0u, std::memory_order_relaxed);
    published_timeline_.store(0u, std::memory_order_relaxed);
    published_active_layer_.store(0, std::memory_order_relaxed);
    published_layer_count_.store(1, std::memory_order_relaxed);
  }

  float compute_loop_boundary_env(uint64_t pos, uint64_t start, uint64_t end) const noexcept {
    if (end <= start + 2u * crossfade_samples_ || crossfade_samples_ == 0u) {
      return 1.0f;
    }
    if (pos >= start && pos < start + crossfade_samples_) {
      return static_cast<float>(pos - start) / static_cast<float>(crossfade_samples_);
    }
    if (pos < end && pos >= end - crossfade_samples_) {
      return static_cast<float>(end - pos) / static_cast<float>(crossfade_samples_);
    }
    return 1.0f;
  }

  static bool write_wav_24bit_stereo(const std::filesystem::path& filepath,
                                     const float* left,
                                     const float* right,
                                     size_t num_frames,
                                     uint32_t sample_rate) {
    if (!left || !right || num_frames == 0u) {
      return false;
    }
    std::ofstream out(filepath, std::ios::binary | std::ios::trunc);
    if (!out.is_open()) {
      return false;
    }

    constexpr uint16_t kChannels = 2u;
    constexpr uint16_t kBitsPerSample = 24u;
    constexpr uint16_t kBlockAlign = kChannels * (kBitsPerSample / 8u);
    const uint32_t byte_rate = sample_rate * kBlockAlign;
    const uint32_t data_bytes = static_cast<uint32_t>(num_frames * kBlockAlign);
    const uint32_t riff_size = 36u + data_bytes;

    auto write_u16 = [&out](uint16_t v) {
      uint8_t b[2] = {static_cast<uint8_t>(v & 0xFFu), static_cast<uint8_t>((v >> 8u) & 0xFFu)};
      out.write(reinterpret_cast<const char*>(b), 2);
    };
    auto write_u32 = [&out](uint32_t v) {
      uint8_t b[4] = {static_cast<uint8_t>(v & 0xFFu),
                      static_cast<uint8_t>((v >> 8u) & 0xFFu),
                      static_cast<uint8_t>((v >> 16u) & 0xFFu),
                      static_cast<uint8_t>((v >> 24u) & 0xFFu)};
      out.write(reinterpret_cast<const char*>(b), 4);
    };

    out.write("RIFF", 4);
    write_u32(riff_size);
    out.write("WAVE", 4);

    out.write("fmt ", 4);
    write_u32(16u);
    write_u16(1u);  // PCM
    write_u16(kChannels);
    write_u32(sample_rate);
    write_u32(byte_rate);
    write_u16(kBlockAlign);
    write_u16(kBitsPerSample);

    out.write("data", 4);
    write_u32(data_bytes);

    std::array<uint8_t, 6> frame_bytes{};
    for (size_t i = 0; i < num_frames; ++i) {
      const float fl = std::clamp(sanitize(left[i]), -1.0f, 1.0f);
      const float fr = std::clamp(sanitize(right[i]), -1.0f, 1.0f);
      const int32_t il = static_cast<int32_t>(std::lrint(static_cast<double>(fl) * 8388607.0));
      const int32_t ir = static_cast<int32_t>(std::lrint(static_cast<double>(fr) * 8388607.0));

      frame_bytes[0] = static_cast<uint8_t>(il & 0xFF);
      frame_bytes[1] = static_cast<uint8_t>((il >> 8) & 0xFF);
      frame_bytes[2] = static_cast<uint8_t>((il >> 16) & 0xFF);
      frame_bytes[3] = static_cast<uint8_t>(ir & 0xFF);
      frame_bytes[4] = static_cast<uint8_t>((ir >> 8) & 0xFF);
      frame_bytes[5] = static_cast<uint8_t>((ir >> 16) & 0xFF);
      out.write(reinterpret_cast<const char*>(frame_bytes.data()), 6);
    }

    return out.good();
  }

  mutable std::mutex export_mutex_;
  mutable std::mutex meta_mutex_;
  double sample_rate_ = 48000.0;
  uint64_t max_samples_ = 0u;
  uint64_t crossfade_samples_ = 240u;

  std::array<BufferSlot, kBufferPoolSize> buffer_pool_{};
  std::array<Layer, kMaxLayers> layers_{};
  int layer_count_ = 1;
  int active_layer_ = 0;

  std::vector<float> preroll_l_;
  std::vector<float> preroll_r_;
  size_t preroll_capacity_ = 0u;
  size_t preroll_write_pos_ = 0u;
  size_t preroll_filled_ = 0u;
  uint64_t auto_beat_phase_samples_ = 0u;
  int auto_beat_idx_ = 0;

  std::array<char, 64> pending_preset_id_{};
  std::array<char, 64> pending_preset_name_{};
  std::array<char, 24> pending_preset_tag_{};

  LooperState state_ = LooperState::Idle;
  uint64_t playhead_samples_ = 0u;
  uint64_t timeline_samples_ = 0u;

  bool has_time_selection_ = false;
  uint64_t sel_start_samples_ = 0u;
  uint64_t sel_end_samples_ = 0u;
  double sel_start_bars_ = 0.0;
  double sel_end_bars_ = 4.0;
  float last_synced_bpm_ = 120.0f;
  int last_synced_ts_num_ = 4;
  int last_synced_ts_den_ = 4;

  uint64_t count_in_remaining_samples_ = 0u;
  uint64_t count_in_target_start_ = 0u;
  uint64_t rec_pass_start_sample_ = 0u;
  uint64_t rec_pass_samples_ = 0u;
  uint64_t rec_loop_end_ = 0u;
  bool wrapped_this_session_ = false;
  float rec_pass_peak_ = 0.0f;
  float auto_rms_sq_ = 0.0f;
  float live_monitor_gain_ = 1.0f;

  UndoKind pending_undo_kind_ = UndoKind::AddLayer;
  std::array<UndoEntry, kUndoStackMax> undo_stack_{};
  int undo_depth_ = 0;

  std::atomic<float> bpm_{120.0f};
  std::atomic<int> time_sig_num_{4};
  std::atomic<int> time_sig_den_{4};
  std::atomic<bool> sync_bpm_to_global_{true};
  std::atomic<bool> loop_enabled_{true};
  std::atomic<bool> metronome_enabled_{true};
  std::atomic<uint8_t> click_mode_{static_cast<uint8_t>(LooperClickMode::OnPlayAndRecord)};
  std::atomic<uint8_t> count_in_mode_{static_cast<uint8_t>(LooperCountInMode::TwoBars)};
  std::atomic<int> count_in_bars_{2};
  std::atomic<int> count_in_remaining_beats_{0};
  std::atomic<bool> auto_layer_{false};
  std::atomic<float> master_volume_{1.0f};

  std::atomic<uint8_t> published_state_{0u};
  std::atomic<uint64_t> published_playhead_{0u};
  std::atomic<uint64_t> published_timeline_{0u};
  std::atomic<int> published_active_layer_{0};
  std::atomic<int> published_layer_count_{1};
  std::atomic<bool> published_pool_full_{false};

  std::array<Command, kCmdQueueSize> cmd_queue_{};
  std::atomic<size_t> cmd_head_{0u};
  std::atomic<size_t> cmd_tail_{0u};
};

}  // namespace rt_amp::dsp
