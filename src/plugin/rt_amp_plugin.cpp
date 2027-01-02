#include "plugin/rt_amp_plugin.h"
#include "assets/CommunityClient.h"
#include "assets/FactoryAssets.h"
#include "assets/FactoryPresets.h"
#include "assets/PresetManager.h"
#include "assets/RigBundle.h"
#include "assets/Tone3000Client.h"
#include "assets/UserAssetLibrary.h"
#include "dsp/DspChain.h"
#include "dsp/LooperEngine.h"
#include "dsp/ModularTypes.h"
#include "dsp/NamActivationInit.h"
#include "extfx/AuBackend.h"
#include "extfx/ExternalPluginCatalog.h"
#include "extfx/Vst3Backend.h"
#include "midi/MidiMapManager.h"
#include "plugin/rt_amp_entry.h"
#include "plugin/rt_amp_ids.h"
#include "ui/ExtFxEditorWindow.h"
#include "ui/UiPlatformView.h"
#include "ui/UiState.h"
#include "ui/UiTokens.h"

#include <clap/ext/gui.h>
#include <clap/ext/latency.h>
#include <clap/ext/note-ports.h>
#include <thread>
#include <clap/ext/preset-load.h>
#include <clap/ext/render.h>
#include <clap/factory/preset-discovery.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <sstream>
#if defined(__APPLE__) || defined(__linux__)
#include <dlfcn.h>
#include <unistd.h>
#elif defined(_WIN32)
#include <process.h>
#else
#include <unistd.h>
#endif
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <new>
#include <optional>
#include <string>
#include <unordered_map>

namespace rt_amp {

namespace {

constexpr uint8_t kDirtyAmp = 1u << 0;
constexpr uint8_t kDirtyCabA = 1u << 1;
constexpr uint8_t kDirtyCabB = 1u << 2;
constexpr uint8_t kDirtyCabAlign = 1u << 3;
constexpr uint8_t kDirtyCompNam = 1u << 4;
constexpr uint8_t kDirtyDriveNam = 1u << 5;
constexpr uint8_t kDirtyReverbIr = 1u << 6;
constexpr uint8_t kDirtyDriveModel = 1u << 7;

bool equals_ascii_icase(const char* a, size_t len_a, const char* b) noexcept {
  const size_t len_b = std::strlen(b);
  if (len_a != len_b) {
    return false;
  }
  for (size_t i = 0; i < len_a; ++i) {
    const unsigned char ca = static_cast<unsigned char>(a[i]);
    const unsigned char cb = static_cast<unsigned char>(b[i]);
    if (std::tolower(ca) != std::tolower(cb)) {
      return false;
    }
  }
  return true;
}

void compute_eq_fizz_spectrum_fft(
    const float* time_1024,
    double sample_rate,
    std::array<float, ui::UiSnapshot::kEqSpectrumBins>& smooth_bins,
    double min_hz = 1200.0,
    double max_hz = 10000.0) noexcept {
  constexpr size_t N = dsp::GraphicEq::kAnalyzerFftSize;
  constexpr double kTwoPi = 6.28318530717958647692;
  std::array<double, N> re{};
  std::array<double, N> im{};
  for (size_t i = 0; i < N; ++i) {
    const double w = 0.5 * (1.0 - std::cos(kTwoPi * static_cast<double>(i) / static_cast<double>(N - 1u)));
    re[i] = static_cast<double>(time_1024[i]) * w;
  }
  // Bit-reversal permutation
  for (size_t i = 1, j = 0; i < N; ++i) {
    size_t bit = N >> 1;
    for (; j & bit; bit >>= 1) {
      j ^= bit;
    }
    j ^= bit;
    if (i < j) {
      std::swap(re[i], re[j]);
      std::swap(im[i], im[j]);
    }
  }
  // Iterative radix-2 Cooley-Tukey FFT
  for (size_t len = 2; len <= N; len <<= 1) {
    const double ang = -kTwoPi / static_cast<double>(len);
    const double wlen_r = std::cos(ang);
    const double wlen_i = std::sin(ang);
    for (size_t i = 0; i < N; i += len) {
      double wr = 1.0;
      double wi = 0.0;
      const size_t half = len >> 1;
      for (size_t j = 0; j < half; ++j) {
        const size_t u = i + j;
        const size_t v = u + half;
        const double vr = re[v] * wr - im[v] * wi;
        const double vi = re[v] * wi + im[v] * wr;
        re[v] = re[u] - vr;
        im[v] = im[u] - vi;
        re[u] += vr;
        im[u] += vi;
        const double nwr = wr * wlen_r - wi * wlen_i;
        wi = wr * wlen_i + wi * wlen_r;
        wr = nwr;
      }
    }
  }
  const double sr = std::max(8000.0, sample_rate);
  const double inv_scale = 1.0 / (0.25 * static_cast<double>(N));
  std::array<double, N / 2> mag_db{};
  for (size_t k = 0; k < N / 2; ++k) {
    const double mag = std::hypot(re[k], im[k]) * inv_scale;
    mag_db[k] = 20.0 * std::log10(std::max(1.0e-7, mag));
  }
  const double kMinHz = min_hz;
  const double kMaxHz = max_hz;
  const double log_span = std::log(kMaxHz / kMinHz);
  for (size_t b = 0; b < ui::UiSnapshot::kEqSpectrumBins; ++b) {
    const double t = static_cast<double>(b) / static_cast<double>(ui::UiSnapshot::kEqSpectrumBins - 1u);
    const double hz = kMinHz * std::exp(t * log_span);
    const double bin_f = std::clamp(hz * static_cast<double>(N) / sr, 1.0, static_cast<double>(N / 2 - 2u));
    const size_t k0 = static_cast<size_t>(bin_f);
    const double frac = bin_f - static_cast<double>(k0);
    const double db = mag_db[k0] + (mag_db[k0 + 1u] - mag_db[k0]) * frac;
    const float target = std::clamp(static_cast<float>((db + 68.0) / 56.0), 0.0f, 1.0f);
    const float prev = smooth_bins[b];
    const float coef = (target > prev) ? 0.45f : 0.18f;
    smooth_bins[b] = prev + coef * (target - prev);
  }
}

const char* drive_attack_label(int idx) noexcept {
  switch (std::clamp(idx, 0, 5)) {
    case 0: return "1: Djent";
    case 1: return "2: Tight";
    case 2: return "3: 808";
    case 3: return "4: Punch";
    case 4: return "5: Warm";
    default: return "6: Full";
  }
}

const char* drive_mode_label(int idx) noexcept {
  switch (std::clamp(idx, 0, 8)) {
    case 0: return "Green 808";
    case 1: return "Mythic Clean";
    case 2: return "Rodent Dist";
    case 3: return "Blues Warm";
    case 4: return "Tight Boost";
    case 5: return "Mythic";
    case 6: return "Adapt";
    case 7: return "Mash";
    default: return "Valve";
  }
}

const char* delay_sync_label(int idx) noexcept {
  switch (std::clamp(idx, 0, 14)) {
    case 0: return "Free";
    case 1: return "1/16";
    case 2: return "1/8";
    case 3: return "1/8T";
    case 4: return "1/8D";
    case 5: return "1/4";
    case 6: return "1/4D";
    case 7: return "1/2";
    case 8: return "1/16T";
    case 9: return "1/16D";
    case 10: return "1/4T";
    case 11: return "1/2T";
    case 12: return "1/2D";
    case 13: return "1/32";
    default: return "1/64";
  }
}

const char* delay_mode_label(int idx) noexcept {
  switch (std::clamp(idx, 0, 4)) {
    case 0: return "Digital";
    case 1: return "Tape";
    case 2: return "Analog";
    case 3: return "Dual Tap";
    default: return "Reverse";
  }
}

const char* comp_attack_label(int idx) noexcept {
  switch (std::clamp(idx, 0, 2)) {
    case 0: return "Fast";
    case 1: return "Med";
    default: return "Slow";
  }
}

const char* comp_model_label(int idx) noexcept {
  const size_t i = static_cast<size_t>(std::clamp(idx, 0, 3));
  return assets::kCompModels[i].name;
}

const char* reverb_mode_label(int idx) noexcept {
  const size_t i = static_cast<size_t>(std::clamp(idx, 0, 6));
  return assets::kReverbModeNames[i];
}

std::string basename_utf8(const std::string& path_str) {
  if (path_str.empty()) {
    return {};
  }
  return std::filesystem::path(path_str).filename().string();
}

const char* const kPluginFeatures[] = {
    CLAP_PLUGIN_FEATURE_AUDIO_EFFECT,
    CLAP_PLUGIN_FEATURE_DISTORTION,
    CLAP_PLUGIN_FEATURE_STEREO,
    nullptr,
};

const clap_plugin_descriptor_t kDescriptor = {
    CLAP_VERSION_INIT,
    kPluginId,
    kPluginName,
    kPluginVendor,
    kPluginUrl,
    kPluginManualUrl,
    kPluginSupportUrl,
    kPluginVersion,
    kPluginDescription,
    kPluginFeatures,
};

class RtAmpPlugin final : public ui::UiHostBridge {
 public:
  explicit RtAmpPlugin(const clap_host_t* host) noexcept : host_(host) {
    for (size_t i = 0; i < kParamCount; ++i) {
      rt_param_touched_[i].store(false, std::memory_order_relaxed);
      param_values_[i].store(kParamDescs[i].default_val, std::memory_order_relaxed);
      dsp_.set_param(kParamDescs[i].id, kParamDescs[i].default_val);
    }
    load_ui_prefs();
    dsp_.tuner().set_enabled(tuner_live_bar_enabled_.load(std::memory_order_relaxed));

    const auto& p0 = assets::kMasterPresets[0];
    active_preset_id_ = std::string("factory:") + p0.load_key;
    active_preset_name_ = p0.name;
    active_preset_folder_ = "Distortion";
    active_preset_tag_ = "high";
    preset_dirty_.store(false, std::memory_order_relaxed);
    drive_preset_id_ = p0.drive_preset_id;
    cab_preset_id_ = p0.cab_preset_id;
    delay_preset_id_ = p0.delay_preset_id;
    reverb_preset_id_ = p0.reverb_preset_id;
    sync_preset_indices_locked();
    sync_comm_saved_ids_from_presets();

    loaded_amp_idx_ = assets::kDefaultAmpIndex;
    loaded_cab_a_idx_ = assets::kDefaultCabAIndex;
    loaded_cab_b_idx_ = assets::kDefaultCabBIndex;

    dsp_.prepare(48000.0, 512);
    dsp::ensure_nam_fast_tanh_enabled();
    dsp_.set_looper(&looper_);
    looper_.prepare(48000.0, 60.0f);
    looper_.set_bpm(dsp_.metronome().bpm());
    looper_.set_time_sig(dsp_.metronome().time_sig_num(), dsp_.metronome().time_sig_den());
    apply_master_preset(0);
    midi_map_.load_from_disk();
    extfx_catalog_.load_cache();

    plugin_.desc = &kDescriptor;
    plugin_.plugin_data = this;
    plugin_.init = &RtAmpPlugin::clap_init;
    plugin_.destroy = &RtAmpPlugin::clap_destroy;
    plugin_.activate = &RtAmpPlugin::clap_activate;
    plugin_.deactivate = &RtAmpPlugin::clap_deactivate;
    plugin_.start_processing = &RtAmpPlugin::clap_start_processing;
    plugin_.stop_processing = &RtAmpPlugin::clap_stop_processing;
    plugin_.reset = &RtAmpPlugin::clap_reset;
    plugin_.process = &RtAmpPlugin::clap_process;
    plugin_.get_extension = &RtAmpPlugin::clap_get_extension;
    plugin_.on_main_thread = &RtAmpPlugin::clap_on_main_thread;

    tone3000_client_.on_state_changed = [this]() {
      pending_bg_redraw_.store(true, std::memory_order_release);
    };
    assets::Tone3000Client::load_session(tone3000_session_path(), t3k_session_);
    assets::CommunityClient::load_session(community_session_path(), comm_session_);
    if (comm_session_.is_authenticated()) {
      community_refresh_notifications();
    }
    start_release_check_if_due();
  }

  ~RtAmpPlugin() override {
    release_checker_.cancel_and_join();
    shutdown_t3k_workers();
  }

  const clap_plugin_t* clap_plugin() const noexcept { return &plugin_; }

 private:
  struct UiEvent {
    enum class Kind : uint8_t {
      kBeginGesture = 0,
      kValue,
      kEndGesture,
    };
    Kind kind = Kind::kValue;
    clap_id param_id = 0;
    double value = 0.0;
  };

  class UiToAudioQueue {
   public:
    static constexpr size_t kCapacity = 512;

    bool push(const UiEvent& ev) noexcept {
      const size_t w = write_.load(std::memory_order_relaxed);
      const size_t next = (w + 1u) % kCapacity;
      if (next == read_.load(std::memory_order_acquire)) {
        return false;
      }
      ring_[w] = ev;
      write_.store(next, std::memory_order_release);
      return true;
    }

    bool pop(UiEvent& out) noexcept {
      const size_t r = read_.load(std::memory_order_relaxed);
      if (r == write_.load(std::memory_order_acquire)) {
        return false;
      }
      out = ring_[r];
      read_.store((r + 1u) % kCapacity, std::memory_order_release);
      return true;
    }

   private:
    std::array<UiEvent, kCapacity> ring_{};
    std::atomic<size_t> write_{0};
    std::atomic<size_t> read_{0};
  };

  static bool is_asset_param(clap_id param_id) noexcept {
    return param_id == kParamAmpModel || param_id == kParamCabAIr || param_id == kParamCabBIr;
  }

  void sync_preset_indices_locked() noexcept {
    const char* key = active_preset_id_.c_str();
    if (std::strncmp(key, "factory:", 8) == 0) {
      key += 8;
    }
    active_master_idx_.store(assets::find_master_preset_by_key(key), std::memory_order_relaxed);
    active_drive_idx_.store(assets::find_drive_preset_by_id(drive_preset_id_.c_str()),
                            std::memory_order_relaxed);
    active_cab_idx_.store(assets::find_cab_preset_by_id(cab_preset_id_.c_str()),
                          std::memory_order_relaxed);
    active_delay_idx_.store(assets::find_delay_preset_by_id(delay_preset_id_.c_str()),
                            std::memory_order_relaxed);
    active_reverb_idx_.store(assets::find_reverb_preset_by_id(reverb_preset_id_.c_str()),
                             std::memory_order_relaxed);
  }

  // Real-time safe (also called by params_flush when !processing_).
  void drain_ui_events(const clap_output_events_t* out_events) noexcept {
    UiEvent ev{};
    while (ui_queue_.pop(ev)) {
      if (ev.kind == UiEvent::Kind::kValue) {
        if (!is_asset_param(ev.param_id)) {
          dsp_.set_param(ev.param_id, ev.value);
        }
        if (out_events && out_events->try_push) {
          clap_event_param_value_t out{};
          out.header.size = sizeof(clap_event_param_value_t);
          out.header.time = 0;
          out.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
          out.header.type = CLAP_EVENT_PARAM_VALUE;
          out.header.flags = 0;
          out.param_id = ev.param_id;
          out.cookie = nullptr;
          out.note_id = -1;
          out.port_index = -1;
          out.channel = -1;
          out.key = -1;
          out.value = ev.value;
          out_events->try_push(out_events, &out.header);
        }
      } else if (out_events && out_events->try_push) {
        clap_event_param_gesture_t out{};
        out.header.size = sizeof(clap_event_param_gesture_t);
        out.header.time = 0;
        out.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
        out.header.type = (ev.kind == UiEvent::Kind::kBeginGesture)
                              ? CLAP_EVENT_PARAM_GESTURE_BEGIN
                              : CLAP_EVENT_PARAM_GESTURE_END;
        out.header.flags = 0;
        out.param_id = ev.param_id;
        out_events->try_push(out_events, &out.header);
      }
    }
  }

  void flush_rt_legacy_into_chain_locked() {
    if (rt_legacy_touched_.exchange(false, std::memory_order_acquire)) {
      for (size_t i = 0; i < kParamCount; ++i) {
        if (rt_param_touched_[i].exchange(false, std::memory_order_acq_rel)) {
          sync_legacy_param_into_chain_locked(
              kParamDescs[i].id, param_values_[i].load(std::memory_order_relaxed));
        }
      }
    }
  }

  // UiHostBridge implementation (Main/UI thread)
  void read_snapshot(ui::UiSnapshot& out) override {
    drain_midi_events_main_thread();
    drain_pending_clap_scene();
    for (size_t i = 0; i < kParamCount; ++i) {
      out.params[i] = param_values_[i].load(std::memory_order_relaxed);
    }
    bool dirty = preset_dirty_.load(std::memory_order_relaxed);
    const int master_idx = active_master_idx_.load(std::memory_order_relaxed);
    out.active_master_preset_idx = dirty ? -1 : master_idx;
    auto populate_chain_and_preset_fields = [&]() {
      std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
      flush_rt_legacy_into_chain_locked();
      out.chain = chain_snap_;
      out.slot_custom_paths.fill({});
      for (size_t i = 0; i < dsp::kMaxFxSlots; ++i) {
        if (auto* ef = dsp_.modular_chain().ext_fx_slot(i)) {
          if (ef->has_backend()) {
            if (ef->consume_dirty_flag()) {
              mark_rig_modified_locked();
            }
            if (ef->consume_latency_changed()) {
              maybe_notify_latency_changed();
            }
            uint32_t lt_id = 0;
            std::string lt_name;
            if (ef->consume_last_touched_param(lt_id, lt_name)) {
              extfx_meta_[i].last_touched_param_id = lt_id;
              extfx_meta_[i].last_touched_param_name = lt_name;
            }
            extfx_meta_[i].latency_samples = ef->raw_plugin_latency_samples();
            // Sync Quick Knob formatted readback + live plugin UI changes
            for (size_t qk = 0; qk < extfx::kMaxQuickKnobs; ++qk) {
              auto& qb = extfx_meta_[i].quick_knobs[qk];
              if (qb.bound) {
                const double nv = ef->get_param_norm(qb.param_id);
                qb.norm_val = nv;
                qb.formatted_val = ef->format_param_value(qb.param_id, qb.norm_val);
              }
            }
          }
        }
      }
      for (uint8_t i = 0; i < out.chain.count && i < dsp::kMaxChainItems; ++i) {
        auto it = slot_custom_path_by_uid_.find(out.chain.slots[i].uid);
        if (it != slot_custom_path_by_uid_.end()) {
          out.slot_custom_paths[i] = it->second;
        }
        auto lit = slot_custom_label_by_uid_.find(out.chain.slots[i].uid);
        if (lit != slot_custom_label_by_uid_.end()) {
          out.slot_custom_labels[i] = lit->second;
        }
        if (out.chain.slots[i].type == dsp::ModuleType::kExternalFx &&
            out.chain.slots[i].inst_idx < dsp::kMaxFxSlots) {
          const uint8_t inst = out.chain.slots[i].inst_idx;
          auto win_it = extfx_windows_.find(out.chain.slots[i].uid);
          extfx_meta_[inst].editor_open =
              (win_it != extfx_windows_.end() && win_it->second && win_it->second->is_open());
          // Mirror slot.params[kExtFxQuick0..3] into extfx_meta_ if bound
          for (size_t qk = 0; qk < extfx::kMaxQuickKnobs; ++qk) {
            if (extfx_meta_[inst].quick_knobs[qk].bound) {
              const double pnorm = std::clamp(
                  out.chain.slots[i].params[dsp::slot_param::kExtFxQuick0 + qk] / 100.0, 0.0, 1.0);
              if (auto* ef = dsp_.modular_chain().ext_fx_slot(inst)) {
                ef->set_quick_knob_target(qk, true, extfx_meta_[inst].quick_knobs[qk].param_id,
                                          pnorm);
              }
            }
          }
        }
      }
      out.ext_fx_meta = extfx_meta_;
      for (size_t i = 0; i < dsp::kMaxFxSlots; ++i) {
        if (auto* ef = dsp_.modular_chain_b().ext_fx_slot(i)) {
          if (ef->has_backend()) {
            if (ef->consume_dirty_flag()) {
              mark_rig_modified_locked();
            }
            if (ef->consume_latency_changed()) {
              maybe_notify_latency_changed();
            }
            uint32_t lt_id = 0;
            std::string lt_name;
            if (ef->consume_last_touched_param(lt_id, lt_name)) {
              extfx_meta_b_[i].last_touched_param_id = lt_id;
              extfx_meta_b_[i].last_touched_param_name = lt_name;
            }
            extfx_meta_b_[i].latency_samples = ef->raw_plugin_latency_samples();
            for (size_t qk = 0; qk < extfx::kMaxQuickKnobs; ++qk) {
              auto& qb = extfx_meta_b_[i].quick_knobs[qk];
              if (qb.bound) {
                const double nv = ef->get_param_norm(qb.param_id);
                qb.norm_val = nv;
                qb.formatted_val = ef->format_param_value(qb.param_id, qb.norm_val);
              }
            }
          }
        }
      }
      for (uint8_t i = 0; i < chain_b_snap_.count && i < dsp::kMaxChainItems; ++i) {
        if (chain_b_snap_.slots[i].type == dsp::ModuleType::kExternalFx &&
            chain_b_snap_.slots[i].inst_idx < dsp::kMaxFxSlots) {
          const uint8_t inst = chain_b_snap_.slots[i].inst_idx;
          auto win_it = extfx_windows_.find(chain_b_snap_.slots[i].uid);
          extfx_meta_b_[inst].editor_open =
              (win_it != extfx_windows_.end() && win_it->second && win_it->second->is_open());
          for (size_t qk = 0; qk < extfx::kMaxQuickKnobs; ++qk) {
            if (extfx_meta_b_[inst].quick_knobs[qk].bound) {
              const double pnorm = std::clamp(
                  chain_b_snap_.slots[i].params[dsp::slot_param::kExtFxQuick0 + qk] / 100.0,
                  0.0, 1.0);
              if (auto* ef = dsp_.modular_chain_b().ext_fx_slot(inst)) {
                ef->set_quick_knob_target(qk, true, extfx_meta_b_[inst].quick_knobs[qk].param_id,
                                          pnorm);
              }
            }
          }
        }
      }
      out.missing_amp_nam_path = missing_amp_nam_path_;
      out.missing_cab_a_ir_path = missing_cab_a_ir_path_;
      out.missing_cab_b_ir_path = missing_cab_b_ir_path_;
      out.missing_reverb_ir_path = missing_reverb_ir_path_;
      out.slot_missing_paths = slot_missing_paths_;
      out.slot_b_missing_paths = slot_b_missing_paths_;
      out.ext_fx_meta_b = extfx_meta_b_;
      const uint64_t cat_rev = extfx_catalog_.revision();
      if (out.ext_fx_catalog_revision != cat_rev) {
        out.ext_fx_catalog = extfx_catalog_.entries();
        out.ext_fx_favorites = extfx_catalog_.favorite_uids();
        out.ext_fx_recents = extfx_catalog_.recent_uids();
        out.ext_fx_custom_dirs = extfx_catalog_.custom_vst3_dirs();
        out.ext_fx_catalog_revision = cat_rev;
      }
      if (!saved_extfx_pedals_loaded_) {
        load_saved_extfx_pedals_locked();
      }
      if (out.ext_fx_saved_pedals_revision != saved_extfx_pedals_rev_) {
        out.ext_fx_saved_pedals = saved_extfx_pedals_cache_;
        out.ext_fx_saved_pedals_revision = saved_extfx_pedals_rev_;
      }
      out.ext_fx_scanning = extfx_catalog_.is_scanning();
      out.ext_fx_scan_progress = extfx_catalog_.scan_progress();
      out.ext_fx_scan_status = extfx_catalog_.scan_status_label();
      out.ext_fx_skipped_count = extfx_catalog_.skipped_count();
      out.active_preset_id = active_preset_id_;
      out.preset_load_seq = preset_load_seq_.load(std::memory_order_relaxed);
      out.active_preset_name = active_preset_name_;
      out.active_preset_folder = active_preset_folder_;
      out.active_preset_tag = active_preset_tag_;
      out.active_preset_is_factory =
          (active_preset_id_.rfind("factory:", 0) == 0 ||
           assets::find_master_preset_by_key(active_preset_id_.c_str()) >= 0);
      out.active_preset_is_favorite = preset_manager_.is_favorite(active_preset_id_);
      const uint8_t ext = ext_path_active_mask_.load(std::memory_order_acquire);
      out.custom_comp_nam_name = (ext & kDirtyCompNam) ? basename_utf8(comp_nam_path_) : std::string();
      out.custom_drive_nam_name =
          (ext & kDirtyDriveNam) ? basename_utf8(drive_nam_path_) : std::string();
      out.custom_amp_nam_name = (ext & kDirtyAmp) ? basename_utf8(nam_model_path_) : std::string();
      out.custom_cab_a_ir_name = (ext & kDirtyCabA) ? basename_utf8(cab_a_ir_path_) : std::string();
      out.custom_cab_b_ir_name = (ext & kDirtyCabB) ? basename_utf8(cab_b_ir_path_) : std::string();
      out.custom_reverb_ir_name =
          (ext & kDirtyReverbIr) ? basename_utf8(reverb_ir_path_) : std::string();
      out.custom_amp_nam_path = (ext & kDirtyAmp) ? nam_model_path_ : std::string();
      out.custom_cab_a_ir_path = (ext & kDirtyCabA) ? cab_a_ir_path_ : std::string();
      out.custom_cab_b_ir_path = (ext & kDirtyCabB) ? cab_b_ir_path_ : std::string();
      out.custom_reverb_ir_path = (ext & kDirtyReverbIr) ? reverb_ir_path_ : std::string();
      out.amp_is_full_rig = amp_is_full_rig_;
      out.amp_nam_fmt = dsp_.modular_chain().amp().active_model_format();
      out.amp_is_a2 = (out.amp_nam_fmt == dsp::NamFormat::kA2 ||
                       out.amp_nam_fmt == dsp::NamFormat::kA2Lite);
      out.cab_a_nam_fmt = dsp_.modular_chain().cab().cab_a_nam_format();
      out.cab_b_nam_fmt = dsp_.modular_chain().cab().cab_b_nam_format();
      out.slot_is_a2.fill(false);
      out.slot_nam_fmt.fill(dsp::NamFormat::kNone);
      for (uint8_t i = 0; i < out.chain.count && i < dsp::kMaxChainItems; ++i) {
        const auto fmt = dsp_.modular_chain().slot_nam_format(
            out.chain.slots[i].type, out.chain.slots[i].inst_idx);
        out.slot_nam_fmt[i] = fmt;
        out.slot_is_a2[i] = (fmt == dsp::NamFormat::kA2 || fmt == dsp::NamFormat::kA2Lite);
      }

      out.dual_enabled = is_dual_enabled_atomic();
      out.dual_split_mode = std::clamp(
          static_cast<int>(std::lround(param_val_atomic(kParamDualSplitMode))), 0, 3);
      out.active_edit_chain = out.dual_enabled ? active_edit_chain_ : 0;
      out.chain_b = chain_b_snap_;
      out.slot_b_custom_paths.fill({});
      out.slot_b_custom_labels.fill({});
      for (uint8_t i = 0; i < out.chain_b.count && i < dsp::kMaxChainItems; ++i) {
        auto bit = slot_b_custom_path_by_uid_.find(out.chain_b.slots[i].uid);
        if (bit != slot_b_custom_path_by_uid_.end()) {
          out.slot_b_custom_paths[i] = bit->second;
        }
        auto bl = slot_b_custom_label_by_uid_.find(out.chain_b.slots[i].uid);
        if (bl != slot_b_custom_label_by_uid_.end()) {
          out.slot_b_custom_labels[i] = bl->second;
        }
      }
      out.custom_b_amp_nam_name = basename_utf8(nam_b_model_path_);
      out.custom_b_cab_a_ir_name = basename_utf8(cab_b_a_ir_path_);
      out.custom_b_cab_b_ir_name = basename_utf8(cab_b_b_ir_path_);
      out.custom_b_reverb_ir_name = basename_utf8(reverb_b_ir_path_);
      out.custom_b_amp_nam_path = nam_b_model_path_;
      out.custom_b_cab_a_ir_path = cab_b_a_ir_path_;
      out.custom_b_cab_b_ir_path = cab_b_b_ir_path_;
      out.custom_b_reverb_ir_path = reverb_b_ir_path_;
      out.amp_b_is_full_rig = amp_b_is_full_rig_;
      out.amp_b_nam_fmt = dsp_.modular_chain_b().amp().active_model_format();
      out.amp_b_is_a2 = (out.amp_b_nam_fmt == dsp::NamFormat::kA2 ||
                         out.amp_b_nam_fmt == dsp::NamFormat::kA2Lite);
      out.cab_b_a_nam_fmt = dsp_.modular_chain_b().cab().cab_a_nam_format();
      out.cab_b_b_nam_fmt = dsp_.modular_chain_b().cab().cab_b_nam_format();
      out.slot_b_is_a2.fill(false);
      out.slot_b_nam_fmt.fill(dsp::NamFormat::kNone);
      for (uint8_t i = 0; i < out.chain_b.count && i < dsp::kMaxChainItems; ++i) {
        const auto fmt = dsp_.modular_chain_b().slot_nam_format(
            out.chain_b.slots[i].type, out.chain_b.slots[i].inst_idx);
        out.slot_b_nam_fmt[i] = fmt;
        out.slot_b_is_a2[i] = (fmt == dsp::NamFormat::kA2 || fmt == dsp::NamFormat::kA2Lite);
      }
      out.mix_a_peak_l = dsp_.mix_a_peak_l();
      out.mix_a_peak_r = dsp_.mix_a_peak_r();
      out.mix_b_peak_l = dsp_.mix_b_peak_l();
      out.mix_b_peak_r = dsp_.mix_b_peak_r();
      out.mix_fader_link = (param_val_atomic(kParamMixFaderLink) >= 0.5);
      out.mix_mono_check = (param_val_atomic(kParamMixMonoCheck) >= 0.5);
      out.mix_blend = param_val_atomic(kParamMixBlend);
    };
    populate_chain_and_preset_fields();
    for (size_t i = 0; i < dsp::kMaxFxSlots; ++i) {
      out.comp_slot_gr_linear[i] = dsp_.modular_chain().comp_gr_linear(i);
      out.swell_env_norm[i] = dsp_.swell_env_norm(i);
      out.swell_thresh_norm[i] = dsp_.swell_thresh_norm(i);
      out.swell_open[i] = dsp_.swell_is_open(i);
      out.wah_sweep_norm[i] = dsp_.wah_sweep_norm(i);
      out.wah_sweep_hz[i] = dsp_.wah_sweep_hz(i);
    }
    const uint64_t ua_rev = user_asset_library_.revision();
    if (out.user_assets_revision != ua_rev) {
      out.user_nams = user_asset_library_.user_nams();
      out.user_irs = user_asset_library_.user_irs();
      out.user_ir_folders = user_asset_library_.user_ir_folders();
      out.user_nam_folders = user_asset_library_.user_nam_folders();
      out.user_irs_root_dir = user_asset_library_.irs_dir().string();
      out.user_nams_root_dir = user_asset_library_.nams_dir().string();
      out.unstarred_t3k_count = user_asset_library_.unstarred_t3k_count(collect_protected_t3k_paths_locked());
      out.asset_favorites = user_asset_library_.favorites();
      out.user_assets_revision = ua_rev;
    }
    out.all_fx_temp_bypass = all_fx_temp_bypass_;
    out.ui_zoom = ui_zoom_.load(std::memory_order_relaxed);
    out.window_w = window_w_.load(std::memory_order_relaxed);
    out.window_h = window_h_.load(std::memory_order_relaxed);
    out.full_rig_drop_mode = full_rig_drop_mode_.load(std::memory_order_relaxed);

    // Poll Input Auto-Calibrate completion & commit to CLAP param cleanly on UI thread
    // cal_state: 0=Idle, 1=Armed, 2=Measuring, 3=Done, 4=TooQuiet
    const uint8_t cal_st = dsp_.cal_state();
    if (cal_st == 3u && !cal_committed_.exchange(true, std::memory_order_acq_rel)) {
      const double cal_db = static_cast<double>(dsp_.cal_result_gain_db());
      begin_param_gesture(kParamInputGainDb);
      set_param_from_ui(kParamInputGainDb, cal_db);
      end_param_gesture(kParamInputGainDb);
      const int in_pidx = find_param_index(kParamInputGainDb);
      if (in_pidx >= 0) {
        out.params[static_cast<size_t>(in_pidx)] =
            param_values_[static_cast<size_t>(in_pidx)].load(std::memory_order_relaxed);
      }
    } else if (cal_st == 1u || cal_st == 2u) {
      cal_committed_.store(false, std::memory_order_release);
    }
    out.input_cal_state = cal_st;
    out.input_cal_progress = dsp_.cal_progress();
    out.input_cal_remaining_sec = dsp_.cal_remaining_sec();
    out.input_cal_result_db = dsp_.cal_result_gain_db();
    out.input_coach_state = dsp_.input_coach_state();
    out.input_coach_peak_db = dsp_.input_coach_peak_db();

    {
      std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
      if (rt_ab_dirty_.exchange(false, std::memory_order_acquire) &&
          scenes_[0].populated && scenes_[1].populated) {
        ab_has_diff_ = true;
      }
      out.active_ab_slot = (active_scene_ == 1) ? 1 : 0;
      out.ab_has_diff = ab_has_diff_;
      out.active_scene = active_scene_;
      for (int si = 0; si < ui::kNumScenes; ++si) {
        const auto& sc = scenes_[static_cast<size_t>(si)];
        out.scene_names[static_cast<size_t>(si)] =
            sc.name.empty() ? ("Scene " + std::to_string(si + 1)) : sc.name;
        out.scene_populated[static_cast<size_t>(si)] = sc.populated;
      }
      out.eq_listening_notch = eq_listening_notch_;
      if (eq_analyzer_inst_ >= 0) {
        std::array<float, dsp::GraphicEq::kAnalyzerFftSize> time_buf{};
        double sr = 48000.0;
        if (dsp_.modular_chain().read_eq_analyzer_samples(
                static_cast<size_t>(eq_analyzer_inst_), time_buf.data(), sr)) {
          compute_eq_fizz_spectrum_fft(time_buf.data(), sr, eq_spectrum_smooth_);
          out.eq_fizz_spectrum = eq_spectrum_smooth_;
          out.eq_fizz_spectrum_active = true;
        }
      }
      if (mb_analyzer_inst_ >= 0) {
        std::array<float, dsp::MultibandDrive::kAnalyzerFftSize> time_buf{};
        double sr = 48000.0;
        if (dsp_.modular_chain().read_mb_analyzer_samples(
                static_cast<size_t>(mb_analyzer_inst_), time_buf.data(), sr)) {
          compute_eq_fizz_spectrum_fft(time_buf.data(), sr, mb_spectrum_smooth_, 40.0, 14000.0);
          out.mb_spectrum = mb_spectrum_smooth_;
          out.mb_spectrum_active = true;
        }
      }
      out.widener_scope_active = false;
      out.widener_correlation = 1.0f;
      if (widener_scope_inst_ >= 0) {
        auto& mc = widener_scope_chain_b_ ? dsp_.modular_chain_b() : dsp_.modular_chain();
        float corr = 1.0f;
        if (mc.read_widener_scope_samples(static_cast<size_t>(widener_scope_inst_),
                                          out.widener_scope_l.data(),
                                          out.widener_scope_r.data(), corr)) {
          out.widener_scope_active = true;
          out.widener_correlation = corr;
        }
      }
    }
    out.eq_chug_gr_db = dsp_.eq_chug_gr_db();

    // Drain any completed TONE3000 sidebar download/selection onto DSP on the main/UI thread
    {
      std::optional<T3kPendingLoad> pending;
      {
        std::lock_guard<std::mutex> lk(t3k_browser_mutex_);
        if (t3k_pending_load_.has_value()) {
          pending = std::move(t3k_pending_load_);
          t3k_pending_load_.reset();
        }
      }
      if (pending.has_value() && !pending->path.empty()) {
        // Avoid synchronous full disk rescan if the newly loaded file is already indexed
        bool already_indexed = false;
        for (const auto& e : user_asset_library_.user_nams()) {
          if (e.full_path == pending->path) { already_indexed = true; break; }
        }
        if (!already_indexed) {
          for (const auto& e : user_asset_library_.user_irs()) {
            if (e.full_path == pending->path) { already_indexed = true; break; }
          }
        }
        if (!already_indexed) {
          rescan_user_assets();
        }
        uint8_t loaded_zone = 1u;
        int32_t loaded_uid = 0;
        const bool ok = apply_t3k_loaded_file(*pending, &loaded_zone, &loaded_uid);
        if (ok) {
          std::lock_guard<std::mutex> lk(t3k_browser_mutex_);
          if (!pending->model_id.empty()) {
            t3k_active_model_id_ = pending->model_id;
            if (!t3k_spotlight_pack_.id.empty() && t3k_spotlight_pack_.id == pending->tone_id) {
              t3k_spotlight_pack_active_model_id_ = pending->model_id;
            }
          } else if (!pending->tone_id.empty()) {
            t3k_active_model_id_ = pending->tone_id;
            if (!t3k_spotlight_pack_.id.empty() && t3k_spotlight_pack_.id == pending->tone_id) {
              t3k_spotlight_pack_active_model_id_ = pending->tone_id;
            }
          }
          ++t3k_last_loaded_seq_;
          t3k_last_loaded_zone_ = loaded_zone;
          t3k_last_loaded_slot_uid_ = loaded_uid;
          t3k_browse_error_.clear();
        } else {
          std::lock_guard<std::mutex> lk(t3k_browser_mutex_);
          t3k_browse_error_ = "Downloaded file failed to load";
        }
        populate_chain_and_preset_fields();
        out.user_nams = user_asset_library_.user_nams();
        out.user_irs = user_asset_library_.user_irs();
      }
    }

    // Drain any completed Community rig audition/save onto DSP & presets strictly on main/UI thread
    if (drain_pending_community_apply_main_thread()) {
      for (size_t i = 0; i < kParamCount; ++i) {
        out.params[i] = param_values_[i].load(std::memory_order_relaxed);
      }
      populate_chain_and_preset_fields();
      out.user_nams = user_asset_library_.user_nams();
      out.user_irs = user_asset_library_.user_irs();
    }

    out.tone3000_configured = assets::Tone3000Client::is_configured();
    {
      auto t3k = tone3000_client_.status();
      if (t3k.stage == assets::Tone3000Stage::kCompleted && t3k.completion_seq != 0 &&
          t3k.completion_seq != tone3000_handled_seq_) {
        tone3000_handled_seq_ = t3k.completion_seq;
        rescan_user_assets();
        out.user_nams = user_asset_library_.user_nams();
        out.user_irs = user_asset_library_.user_irs();
        {
          assets::Tone3000AuthSession disk_sess{};
          if (assets::Tone3000Client::load_session(tone3000_session_path(), disk_sess)) {
            std::lock_guard<std::mutex> lk(t3k_browser_mutex_);
            t3k_session_ = std::move(disk_sess);
            t3k_browse_cache_.clear();
          }
        }
        if (!t3k.saved_path.empty()) {
          bool load_ok = false;
          switch (t3k.target_kind) {
            case assets::Tone3000TargetKind::kAmpNam: {
              T3kPendingLoad pl{};
              pl.path = t3k.saved_path;
              pl.tone_id = t3k.tone_id;
              pl.tone_name = t3k.tone_name;
              pl.target_kind = 0xFFu;
              std::error_code ec;
              std::filesystem::path mp = std::filesystem::path(t3k.saved_path);
              mp += ".t3kmeta";
              if (std::filesystem::exists(mp, ec)) {
                std::ifstream mfs(mp, std::ios::binary);
                const auto mj = nlohmann::json::parse(mfs, nullptr, false);
                if (mj.is_object()) {
                  pl.gear = mj.value("gear", std::string());
                }
              }
              load_ok = apply_t3k_loaded_file(pl);
              break;
            }
            case assets::Tone3000TargetKind::kCabAIr:
              load_ok = load_custom_file(ui::CustomSlot::kCabAIr, t3k.saved_path);
              break;
            case assets::Tone3000TargetKind::kCabBIr:
              load_ok = load_custom_file(ui::CustomSlot::kCabBIr, t3k.saved_path);
              break;
            case assets::Tone3000TargetKind::kSlotNam:
              load_ok = set_slot_custom_nam(t3k.slot_uid, t3k.saved_path);
              break;
            case assets::Tone3000TargetKind::kNewRig: {
              const std::string display_tone =
                  !t3k.tone_name.empty() ? t3k.tone_name
                                         : std::filesystem::path(t3k.saved_path).stem().string();
              if (dirty) {
                std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
                pending_t3k_new_rig_path_ = t3k.saved_path;
                pending_t3k_new_rig_name_ = display_tone;
                load_ok = true;
              } else {
                load_ok = load_t3k_as_new_rig(t3k.saved_path, display_tone);
                if (load_ok) {
                  for (size_t i = 0; i < kParamCount; ++i) {
                    out.params[i] = param_values_[i].load(std::memory_order_relaxed);
                  }
                  dirty = preset_dirty_.load(std::memory_order_acquire);
                  out.active_master_preset_idx =
                      dirty ? -1 : active_master_idx_.load(std::memory_order_relaxed);
                }
              }
              break;
            }
          }
          if (!load_ok) {
            tone3000_local_err_ =
                "File downloaded but failed to load\nCheck file in TONE3000 folder";
          }
          populate_chain_and_preset_fields();
        }
        tone3000_client_.clear_error_or_done();
        t3k = tone3000_client_.status();
      }
      {
        std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
        out.pending_t3k_new_rig_path = pending_t3k_new_rig_path_;
        out.pending_t3k_new_rig_name = pending_t3k_new_rig_name_;
      }
      if (!tone3000_local_err_.empty()) {
        out.tone3000_stage = static_cast<uint8_t>(assets::Tone3000Stage::kError);
        out.tone3000_error = tone3000_local_err_;
        out.tone3000_tone_name.clear();
        out.tone3000_progress = 0.0f;
      } else {
        out.tone3000_stage = static_cast<uint8_t>(t3k.stage);
        out.tone3000_tone_name = t3k.tone_name;
        out.tone3000_error = t3k.error_message;
        out.tone3000_progress = t3k.progress;
      }
    }

    {
      std::lock_guard<std::mutex> lk(t3k_browser_mutex_);
      out.t3k_logged_in = t3k_session_.is_authenticated();
      out.t3k_username = t3k_session_.username;
      out.t3k_auth_busy = t3k_auth_busy_;
      out.t3k_auto_load = t3k_auto_load_;
      out.t3k_source = t3k_source_;
      out.t3k_gear = t3k_gear_;
      out.t3k_fav_only = t3k_fav_only_;
      out.t3k_query = t3k_query_;
      out.t3k_format_filter = t3k_format_filter_;
      out.t3k_loading = t3k_loading_;
      out.t3k_loading_more = t3k_loading_more_;
      out.t3k_has_more = t3k_has_more_;
      out.t3k_browse_error = t3k_browse_error_;
      if (out.t3k_items_revision != t3k_items_rev_ || out.t3k_items.size() != t3k_items_.size()) {
        out.t3k_items = t3k_items_;
        out.t3k_items_revision = t3k_items_rev_;
      }
      out.t3k_selected_tone_id = t3k_selected_tone_id_;
      out.t3k_active_model_id = t3k_active_model_id_;
      out.t3k_downloading_model_id = t3k_downloading_model_id_;
      out.t3k_download_progress = t3k_download_progress_;
      out.t3k_models_loading = t3k_models_loading_;
      out.t3k_last_loaded_seq = t3k_last_loaded_seq_;
      out.t3k_last_loaded_zone = t3k_last_loaded_zone_;
      out.t3k_last_loaded_slot_uid = t3k_last_loaded_slot_uid_;
      if (out.t3k_spotlight_pack_revision != t3k_spotlight_pack_rev_) {
        out.t3k_spotlight_pack = t3k_spotlight_pack_;
        out.t3k_spotlight_pack_revision = t3k_spotlight_pack_rev_;
      }
      out.t3k_spotlight_pack_active_model_id = t3k_spotlight_pack_active_model_id_;
      out.t3k_spotlight_pack_loading = t3k_spotlight_pack_loading_;
      out.t3k_spotlight_pack_error = t3k_spotlight_pack_error_;
    }
    {
      std::lock_guard<std::mutex> lk(comm_mutex_);
      out.community_open = comm_open_;
      out.community_view = comm_view_;
      out.community_modal = comm_modal_;
      out.community_logged_in = comm_session_.is_authenticated();
      out.community_auth_busy = comm_auth_busy_;
      out.community_user_id = comm_session_.user_id;
      out.community_is_admin = comm_session_.is_admin;
      out.community_in_private_circle =
          comm_session_.is_authenticated() &&
          (comm_session_.in_private_circle || comm_session_.is_admin);
      out.community_private_scope =
          comm_private_scope_ && out.community_in_private_circle;
      out.community_handle = comm_session_.handle;
      out.community_display_name = comm_session_.display_name;
      out.community_bio = comm_session_.bio;
      out.community_website_url = comm_session_.website_url;
      out.community_youtube_url = comm_session_.youtube_url;
      out.community_instagram_url = comm_session_.instagram_url;
      out.community_profile_saving = comm_profile_saving_;
      out.community_profile_error = comm_profile_error_;
      out.community_avatar_url = comm_session_.avatar_url;
      out.community_avatar_paths = comm_avatar_paths_;
      out.community_auth_error = comm_auth_error_;
      out.community_query = comm_query_;
      out.community_category = comm_category_;
      out.community_sort = comm_sort_;
      out.community_native_only = comm_native_only_;
      out.community_fav_only = comm_fav_only_;
      out.community_compat = comm_compat_;
      out.community_rig_type = comm_rig_type_;
      out.community_verified_only = comm_verified_only_;
      out.community_featured_only = comm_featured_only_;
      out.community_tags = comm_tags_;
      out.community_profile_favorites = comm_profile_favorites_;
      out.community_loading = comm_loading_;
      out.community_loading_more = comm_loading_more_;
      out.community_has_more = comm_has_more_;
      out.community_page = comm_page_;
      out.community_total = comm_total_;
      out.community_error = comm_error_;
      out.community_toast = comm_toast_;
      if (out.community_items_revision != comm_items_rev_ ||
          out.community_items.size() != comm_items_.size()) {
        out.community_items = comm_items_;
        out.community_items_revision = comm_items_rev_;
      }
      out.community_detail_rig = comm_detail_rig_;
      out.community_detail_loading = comm_detail_loading_;
      out.community_sidebar_open = comm_sidebar_open_;
      out.community_sidebar_tab = comm_sidebar_tab_;
      out.community_highlight_comment_id = comm_highlight_comment_id_;
      out.community_comments = comm_comments_;
      out.community_comments_loading = comm_comments_loading_;
      out.community_comment_posting = comm_comment_posting_;
      out.community_comments_error = comm_comments_error_;
      out.community_notifications = comm_notifications_;
      out.community_unread_notifications = comm_unread_notifications_;
      out.community_notifications_loading = comm_notifications_loading_;
      out.community_profile = comm_profile_;
      out.community_profile_loading = comm_profile_loading_;
      out.community_profile_tab = comm_profile_tab_;
      out.community_auditioning = comm_auditioning_;
      out.community_audition_rig_id = comm_audition_rig_id_;
      out.community_audition_slug = comm_audition_slug_;
      out.community_audition_title = comm_audition_title_;
      out.community_audition_author = comm_audition_author_;
      out.community_resolving_t3k = comm_resolving_t3k_;
      out.community_resolving_label = comm_resolving_label_;
      out.community_saved_ids = comm_saved_ids_;
      out.community_publishing = comm_publishing_;
      out.community_publish_error = comm_publish_error_;
      out.community_publish_blocked_files = comm_publish_blocked_files_;
      out.community_publish_t3k_refs = comm_publish_t3k_refs_;
      out.community_publish_ext_plugins = comm_publish_ext_plugins_;
      if (out.community_publish_preview_rev != comm_publish_preview_rev_) {
        out.community_publish_preview_png = comm_publish_preview_png_;
        out.community_publish_preview_rev = comm_publish_preview_rev_;
      }
      out.community_t3k_prompt_title = comm_t3k_prompt_title_;
    }
    out.sidebar_open = sidebar_open_.load(std::memory_order_relaxed);
    out.sidebar_width_px = sidebar_width_px_.load(std::memory_order_relaxed);
    out.t3k_sidebar_width_px = t3k_sidebar_width_px_.load(std::memory_order_relaxed);
    out.rail_height_offset = rail_height_offset_.load(std::memory_order_relaxed);
    out.t3k_exp_grid_cols = t3k_exp_grid_cols_.load(std::memory_order_relaxed);
    out.t3k_sb_grid_cols = t3k_sb_grid_cols_.load(std::memory_order_relaxed);
    out.t3k_list_density = t3k_list_density_.load(std::memory_order_relaxed);
    out.mouse_wheel_knobs = mouse_wheel_knobs_.load(std::memory_order_relaxed);
    out.looper_open = looper_open_.load(std::memory_order_relaxed);
    out.looper_height_px = looper_height_px_.load(std::memory_order_relaxed);
    looper_.copy_snapshot(out.looper,
                          looper_view_start_.load(std::memory_order_relaxed),
                          looper_view_end_.load(std::memory_order_relaxed));

    out.preset_dirty = dirty;
    out.active_drive_preset_idx = active_drive_idx_.load(std::memory_order_relaxed);
    out.active_cab_preset_idx = active_cab_idx_.load(std::memory_order_relaxed);
    out.active_delay_preset_idx = active_delay_idx_.load(std::memory_order_relaxed);
    out.active_reverb_preset_idx = active_reverb_idx_.load(std::memory_order_relaxed);
    out.in_peak_l = dsp_.in_peak_l();
    out.in_peak_r = dsp_.in_peak_r();
    out.gate_gr_linear = dsp_.gate_gr_linear();
    out.gate_gr_db = dsp_.gate_gr_db();
    out.comp_gr_linear = dsp_.comp_gr_linear();
    out.out_peak_l = dsp_.out_peak_l();
    out.out_peak_r = dsp_.out_peak_r();
    out.lock_input = lock_input_.load(std::memory_order_relaxed);
    out.lock_gate = lock_gate_.load(std::memory_order_relaxed);
    out.lock_output = lock_output_.load(std::memory_order_relaxed);
    out.lock_transpose = lock_transpose_.load(std::memory_order_relaxed);
    out.lock_doubler = lock_doubler_.load(std::memory_order_relaxed);
    out.tuner_on = dsp_.tuner().is_enabled();
    out.tuner_mute = dsp_.tuner().is_muted();
    out.tuner_has_pitch = dsp_.tuner().has_pitch();
    out.tuner_note_index = dsp_.tuner().note_index();
    out.tuner_octave = dsp_.tuner().note_octave();
    out.tuner_cents = dsp_.tuner().cents();
    out.tuner_freq_hz = dsp_.tuner().freq_hz();
    out.tuner_ref_hz = dsp_.tuner().ref_hz();
    out.tuner_live_bar_enabled = tuner_live_bar_enabled_.load(std::memory_order_relaxed);
    out.tuner_display_hz = tuner_display_hz_.load(std::memory_order_relaxed);
    out.output_mono_check = dsp_.output_mono_check();
    out.output_dim_12db = dsp_.output_dim_12db();
    out.output_mute = dsp_.output_mute();
    out.feedback_muted = dsp_.feedback_muted();

    out.metronome_on = dsp_.metronome().is_enabled();
    out.metronome_bpm = dsp_.metronome().bpm();
    out.tempo_follow_host = !out.is_standalone && tempo_follow_host_.load(std::memory_order_relaxed);
    out.metronome_volume_db = dsp_.metronome().volume_db();
    out.metronome_pan = dsp_.metronome().pan();
    out.metronome_time_sig_num = dsp_.metronome().time_sig_num();
    out.metronome_time_sig_den = dsp_.metronome().time_sig_den();
    out.metronome_rhythm = dsp_.metronome().rhythm();
    out.metronome_sound = dsp_.metronome().sound();
    out.metronome_beat_states = dsp_.metronome().beat_states();
    out.metronome_active_beat = dsp_.metronome().active_beat();
    out.metronome_beat_flash = dsp_.metronome().beat_flash();

    out.midi_mappings = midi_map_.mappings();
    out.midi_learn_active = midi_map_.learn_active();
    out.midi_learn_expects_cc = midi_map_.learn_expects_cc();
    out.midi_learn_label = midi_map_.learn_label();
    out.midi_last_note = midi_map_.last_midi_note();
    out.midi_last_note_ms = midi_map_.last_note_ms();
    out.midi_held_notes_lo = midi_map_.held_notes_lo();
    out.midi_held_notes_hi = midi_map_.held_notes_hi();
    out.midi_last_activity_ms = midi_map_.last_activity_ms();
    midi_map_.get_toast(out.midi_toast_title, out.midi_toast_desc, out.midi_toast_until_ms);

    if (standalone_audio_bridge_) {
      out.is_standalone = true;
      standalone_audio_bridge_->read_state(out.audio_state);
      out.audio_state.is_standalone = true;
      out.midi_active_device_name.clear();
      int enabled_midi_count = 0;
      std::string first_midi_name;
      for (const auto& md : out.audio_state.midi_inputs) {
        if (md.enabled) {
          if (enabled_midi_count == 0) {
            first_midi_name = md.name;
          }
          ++enabled_midi_count;
        }
      }
      if (enabled_midi_count == 0) {
        out.midi_active_device_name = "No MIDI";
      } else if (enabled_midi_count == 1) {
        out.midi_active_device_name = first_midi_name;
      } else {
        out.midi_active_device_name = std::to_string(enabled_midi_count) + " MIDI Inputs";
      }
      out.active_sample_rate_hz = out.audio_state.active_sample_rate;
      out.active_buffer_size_samples = out.audio_state.active_buffer_size;
      out.roundtrip_latency_ms =
          (out.audio_state.reported_latency_ms > 0.0f)
              ? out.audio_state.reported_latency_ms
              : ((out.active_sample_rate_hz > 0 && out.active_buffer_size_samples > 0)
                     ? (static_cast<float>(out.active_buffer_size_samples) /
                        static_cast<float>(out.active_sample_rate_hz) * 1000.0f)
                     : 0.0f);
    } else {
      out.is_standalone = false;
      out.audio_state = {};
      out.midi_active_device_name = "DAW MIDI";
      out.active_sample_rate_hz = std::max(8000, static_cast<int>(std::lround(sample_rate_)));
      out.active_buffer_size_samples = static_cast<int>(last_block_frames_.load(std::memory_order_relaxed));
      out.roundtrip_latency_ms =
          (out.active_sample_rate_hz > 0 && out.active_buffer_size_samples > 0)
              ? (static_cast<float>(out.active_buffer_size_samples) /
                 static_cast<float>(out.active_sample_rate_hz) * 1000.0f)
              : 0.0f;
    }
    const int64_t now_steady_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                      std::chrono::steady_clock::now().time_since_epoch())
                                      .count();
    const int64_t last_proc_ms = last_audio_process_ms_.load(std::memory_order_relaxed);
    const bool bypassed = (param_val_atomic(kParamBypass) >= 0.5);
    const bool audio_active =
        !bypassed && (last_proc_ms > 0) && ((now_steady_ms - last_proc_ms) <= 1500);
    out.dsp_cpu_pct = audio_active ? dsp_cpu_pct_.load(std::memory_order_relaxed) : 0.0f;
    out.cpu_breakdown.clear();
    if (cpu_profile_enabled_.load(std::memory_order_relaxed)) {
      for (uint8_t i = 0; i < out.chain.count && i < dsp::kMaxChainItems; ++i) {
        const auto& s = out.chain.slots[i];
        ui::UiSnapshot::CpuModuleStat st{};
        st.uid = s.uid;
        st.chain_idx = 0;
        st.module_type = static_cast<uint8_t>(s.type);
        st.enabled = s.enabled;
        st.cpu_pct = (audio_active && s.enabled) ? dsp_.slot_cpu_pct(false, i) : 0.0f;
        out.cpu_breakdown.push_back(st);
      }
      if (out.dual_enabled) {
        for (uint8_t i = 0; i < out.chain_b.count && i < dsp::kMaxChainItems; ++i) {
          const auto& s = out.chain_b.slots[i];
          ui::UiSnapshot::CpuModuleStat st{};
          st.uid = s.uid;
          st.chain_idx = 1;
          st.module_type = static_cast<uint8_t>(s.type);
          st.enabled = s.enabled;
          st.cpu_pct = (audio_active && s.enabled) ? dsp_.slot_cpu_pct(true, i) : 0.0f;
          out.cpu_breakdown.push_back(st);
        }
      }
    }
    out.plugin_version = assets::ReleaseChecker::current_version_string();
    out.plugin_format = detected_plugin_format();
    out.platform_arch = detected_platform_arch();
    const auto rel = release_checker_.snapshot();
    out.update_available = rel.update_available();
    out.update_checking = (rel.status == assets::ReleaseCheckStatus::kChecking);
    out.update_up_to_date = (rel.status == assets::ReleaseCheckStatus::kUpToDate);
    out.update_auto_check = auto_check_updates_.load(std::memory_order_relaxed);
    out.update_is_simulated = rel.is_simulated;
    out.update_last_check_manual = rel.is_manual;
    out.update_check_seq = update_check_seq_.load(std::memory_order_relaxed);
    out.update_latest_version = rel.latest_version;
    {
      std::lock_guard<std::mutex> lk(update_prefs_mutex_);
      out.update_dismissed_version = dismissed_update_version_;
    }
    out.update_release_notes = rel.release_notes;
    out.update_info_url = rel.info_url;
    out.update_error = rel.error_message;
  }

  void begin_param_gesture(clap_id param_id) override {
    ui_queue_.push({UiEvent::Kind::kBeginGesture, param_id, 0.0});
    if ((param_id == kParamMixALevelDb || param_id == kParamMixBLevelDb) &&
        param_val_atomic(kParamMixFaderLink) >= 0.5) {
      const clap_id partner =
          (param_id == kParamMixALevelDb) ? kParamMixBLevelDb : kParamMixALevelDb;
      ui_queue_.push({UiEvent::Kind::kBeginGesture, partner, 0.0});
    }
    if (!processing_.load(std::memory_order_acquire) && host_params_ &&
        host_params_->request_flush) {
      host_params_->request_flush(host_);
    }
  }

  void set_param_from_ui(clap_id param_id, double value) override {
    const int idx = find_param_index(param_id);
    if (idx < 0) {
      return;
    }
    const double clamped = clamp_param_value(kParamDescs[static_cast<size_t>(idx)], value);
    if (param_id == kParamActiveScene) {
      select_scene(std::clamp(static_cast<int>(std::llround(clamped)), 0, ui::kNumScenes - 1));
      return;
    }

    // Route Amp/Cab asset selection to Chain B when Dual Mode is active and editing Chain B
    if (is_asset_param(param_id) && is_dual_enabled_atomic()) {
      std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
      if (active_edit_chain_ == 1) {
        const int32_t asset_v = static_cast<int32_t>(std::floor(clamped + 0.5));
        if (param_id == kParamAmpModel) {
          nam_b_model_path_.clear();
          apply_amp_full_rig_cab_policy_chain_b_locked(false);
          if (const int ai = chain_b_snap_.find_first_index(dsp::ModuleType::kAmp); ai >= 0) {
            chain_b_snap_.slots[static_cast<size_t>(ai)].asset_idx = asset_v;
          }
          if (assets::factory_amp_count() > 0) {
            const size_t aidx = std::min(static_cast<size_t>(std::max(0, asset_v)),
                                         assets::factory_amp_count() - 1);
            if (dsp_.load_chain_b_nam_embedded(aidx)) {
              loaded_b_amp_idx_ = aidx;
            }
          }
        } else if (param_id == kParamCabAIr) {
          cab_b_a_ir_path_.clear();
          if (const int ci = chain_b_snap_.find_first_index(dsp::ModuleType::kCab); ci >= 0) {
            chain_b_snap_.slots[static_cast<size_t>(ci)].asset_idx = asset_v;
          }
          if (assets::factory_ir_count() > 0) {
            const size_t cidx = std::min(static_cast<size_t>(std::max(0, asset_v)),
                                         assets::factory_ir_count() - 1);
            if (dsp_.load_chain_b_cab_a_embedded(cidx)) {
              loaded_b_cab_a_idx_ = cidx;
            }
          }
        } else if (param_id == kParamCabBIr) {
          cab_b_b_ir_path_.clear();
          if (const int ci = chain_b_snap_.find_first_index(dsp::ModuleType::kCab); ci >= 0) {
            chain_b_snap_.slots[static_cast<size_t>(ci)].asset_idx_b = asset_v;
          }
          if (assets::factory_ir_count() > 0) {
            const size_t cidx = std::min(static_cast<size_t>(std::max(0, asset_v)),
                                         assets::factory_ir_count() - 1);
            if (dsp_.load_chain_b_cab_b_embedded(cidx)) {
              loaded_b_cab_b_idx_ = cidx;
            }
          }
        }
        if (!active_.load(std::memory_order_acquire)) {
          dsp_.commit_pending_assets();
        }
        mark_rig_modified_locked();
        publish_chain_b_locked();
        return;
      }
    }

    const double prev =
        param_values_[static_cast<size_t>(idx)].exchange(clamped, std::memory_order_relaxed);
    if (std::abs(prev - clamped) > 1e-6 && !is_param_locked(param_id) &&
        !is_global_utility_param(param_id)) {
      preset_dirty_.store(true, std::memory_order_relaxed);
      rt_ab_dirty_.store(true, std::memory_order_release);
    }

    // Fader Link: move partner fader by the exact dB delta, clamped to [-60, +12] dB
    if ((param_id == kParamMixALevelDb || param_id == kParamMixBLevelDb) &&
        param_val_atomic(kParamMixFaderLink) >= 0.5 && std::abs(clamped - prev) > 1e-6) {
      const clap_id partner_id =
          (param_id == kParamMixALevelDb) ? kParamMixBLevelDb : kParamMixALevelDb;
      const int partner_idx = find_param_index(partner_id);
      if (partner_idx >= 0) {
        const double partner_cur =
            param_values_[static_cast<size_t>(partner_idx)].load(std::memory_order_relaxed);
        const double partner_new = std::clamp(partner_cur + (clamped - prev), -60.0, 12.0);
        param_values_[static_cast<size_t>(partner_idx)].store(partner_new,
                                                              std::memory_order_relaxed);
        dsp_.set_param(partner_id, partner_new);
        ui_queue_.push({UiEvent::Kind::kValue, partner_id, partner_new});
      }
    }

    if (param_id >= kParamDualEnable && param_id <= kParamMixBlend) {
      dsp_.set_param(param_id, clamped);
      if (param_id == kParamDualEnable) {
        maybe_notify_latency_changed();
      }
    }

    if (param_id == kParamInputGainDb && std::abs(prev - clamped) > 0.01) {
      dsp_.reset_input_coach();
    }

    if (is_asset_param(param_id)) {
      const uint8_t bit = (param_id == kParamAmpModel)
                              ? kDirtyAmp
                              : ((param_id == kParamCabAIr) ? kDirtyCabA : kDirtyCabB);
      ext_path_active_mask_.fetch_and(static_cast<uint8_t>(~bit), std::memory_order_release);
      asset_dirty_mask_.fetch_or(bit, std::memory_order_release);
      sync_pending_embedded_assets(!active_.load(std::memory_order_acquire));
    } else if (param_id == kParamDriveMode) {
      dsp_.set_param(param_id, clamped);
      const bool has_ext = (ext_path_active_mask_.load(std::memory_order_relaxed) & kDirtyDriveNam) != 0;
      if (clamped >= 4.5 && !has_ext &&
          (std::abs(prev - clamped) > 0.25 || !dsp_.drive().has_factory_nam())) {
        asset_dirty_mask_.fetch_or(kDirtyDriveModel, std::memory_order_release);
        sync_pending_embedded_assets(!active_.load(std::memory_order_acquire));
      }
    } else if (param_id == kParamCabAlign) {
      dsp_.set_param(param_id, clamped);
      if (std::abs(prev - clamped) > 0.25) {
        asset_dirty_mask_.fetch_or(kDirtyCabAlign, std::memory_order_release);
        sync_pending_embedded_assets(!active_.load(std::memory_order_acquire));
      }
    }

    {
      std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
      if (param_id == kParamEqEnable && clamped >= 0.5 &&
          chain_snap_.find_first_index(dsp::ModuleType::kEq) < 0 &&
          chain_snap_.fx_count() < dsp::kMaxFxSlots) {
        const uint8_t inst = chain_snap_.allocate_inst_idx(dsp::ModuleType::kEq);
        auto eq_s = dsp::make_default_slot(dsp::ModuleType::kEq, chain_snap_.next_uid++, inst, true);
        for (size_t b = 0; b < 6; ++b) {
          const int bi = find_param_index(kParamEqBand0 + static_cast<clap_id>(b));
          if (bi >= 0) eq_s.params[b] = param_values_[static_cast<size_t>(bi)].load(std::memory_order_relaxed);
        }
        const int chug_i = find_param_index(kParamEqChugMode);
        if (chug_i >= 0) {
          eq_s.params[dsp::slot_param::kEqChugAmount] = std::clamp(
              param_values_[static_cast<size_t>(chug_i)].load(std::memory_order_relaxed), 0.0, 100.0);
        }
        const bool eq_post =
            (find_param_index(kParamEqPostFx) >= 0)
                ? (param_values_[static_cast<size_t>(find_param_index(kParamEqPostFx))].load(std::memory_order_relaxed) >= 0.5)
                : true;
        int pos = eq_post ? static_cast<int>(chain_snap_.count)
                          : (chain_snap_.find_first_index(dsp::ModuleType::kCab) + 1);
        insert_chain_slot_raw_locked(eq_s, pos);
      } else {
        sync_legacy_param_into_chain_locked(param_id, clamped);
      }
      dsp_.publish_chain_plan(chain_snap_);
      if (!active_.load(std::memory_order_acquire)) {
        dsp_.pull_published_plan_no_xfade();
      }
    }

    ui_queue_.push({UiEvent::Kind::kValue, param_id, clamped});
    if (!processing_.load(std::memory_order_acquire) && host_params_ &&
        host_params_->request_flush) {
      host_params_->request_flush(host_);
    }
  }

  void end_param_gesture(clap_id param_id) override {
    ui_queue_.push({UiEvent::Kind::kEndGesture, param_id, 0.0});
    if ((param_id == kParamMixALevelDb || param_id == kParamMixBLevelDb) &&
        param_val_atomic(kParamMixFaderLink) >= 0.5) {
      const clap_id partner =
          (param_id == kParamMixALevelDb) ? kParamMixBLevelDb : kParamMixALevelDb;
      ui_queue_.push({UiEvent::Kind::kEndGesture, partner, 0.0});
    }
    if (!processing_.load(std::memory_order_acquire) && host_params_ &&
        host_params_->request_flush) {
      host_params_->request_flush(host_);
    }
  }

  void select_master_preset(size_t preset_idx) override { apply_master_preset(preset_idx); }

  void select_drive_preset(size_t preset_idx) override {
    if (preset_idx >= assets::kDrivePresets.size()) {
      return;
    }
    const auto& p = assets::kDrivePresets[preset_idx];
    auto push_p = [&](clap_id pid, double v) {
      set_param_atomic(pid, v);
      ui_queue_.push({UiEvent::Kind::kBeginGesture, pid, 0.0});
      ui_queue_.push({UiEvent::Kind::kValue, pid, v});
      ui_queue_.push({UiEvent::Kind::kEndGesture, pid, 0.0});
    };
    push_p(kParamDriveAmount, p.drive_pct);
    push_p(kParamDriveTone, p.tone_pct);
    push_p(kParamDriveAttack, static_cast<double>(p.attack));
    push_p(kParamDriveLevelDb, p.level_db);
    push_p(kParamDriveBrightDb, p.bright_db);
    push_p(kParamDriveMode, static_cast<double>(p.mode));
    {
      std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
      drive_preset_id_ = p.id;
      sync_drive_embedded_locked();
      sync_legacy_group_into_chain_locked(dsp::ModuleType::kDrive);
      dsp_.publish_chain_plan(chain_snap_);
      if (!active_.load(std::memory_order_acquire)) {
        dsp_.pull_published_plan_no_xfade();
        dsp_.drive().commit_pending_immediately();
      }
      preset_dirty_.store(true, std::memory_order_relaxed);
      sync_preset_indices_locked();
      refresh_missing_asset_paths_locked();
    }
    if (host_params_ && host_params_->rescan) {
      host_params_->rescan(host_, CLAP_PARAM_RESCAN_VALUES);
    }
    if (!processing_.load(std::memory_order_acquire) && host_params_ &&
        host_params_->request_flush) {
      host_params_->request_flush(host_);
    }
  }

  void select_cab_preset(size_t preset_idx) override {
    if (preset_idx >= assets::kCabPresets.size()) {
      return;
    }
    const auto& p = assets::kCabPresets[preset_idx];
    const int cab_a_idx = assets::find_factory_ir_by_id(p.cab_a_ir_id);
    const int cab_b_idx = assets::find_factory_ir_by_id(p.cab_b_ir_id);
    if (cab_a_idx < 0 || cab_b_idx < 0) {
      return;
    }
    auto push_p = [&](clap_id pid, double v) {
      set_param_atomic(pid, v);
      ui_queue_.push({UiEvent::Kind::kBeginGesture, pid, 0.0});
      ui_queue_.push({UiEvent::Kind::kValue, pid, v});
      ui_queue_.push({UiEvent::Kind::kEndGesture, pid, 0.0});
    };
    push_p(kParamCabBlend, p.blend_pct);
    push_p(kParamCabLowCutHz, p.low_cut_hz);
    push_p(kParamCabHiCutHz, p.hi_cut_hz);
    push_p(kParamCabRoom, p.room_pct);
    push_p(kParamCabPhaseB, p.phase_b_invert ? 1.0 : 0.0);
    set_param_atomic(kParamCabAIr, static_cast<double>(cab_a_idx));
    set_param_atomic(kParamCabBIr, static_cast<double>(cab_b_idx));
    {
      std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
      cab_preset_id_ = p.id;
      preset_dirty_.store(true, std::memory_order_relaxed);
      cab_a_ir_path_.clear();
      cab_b_ir_path_.clear();
      ext_path_active_mask_.fetch_and(static_cast<uint8_t>(~(kDirtyCabA | kDirtyCabB)),
                                       std::memory_order_release);
      if (dsp_.load_cab_a_embedded(static_cast<size_t>(cab_a_idx))) {
        loaded_cab_a_idx_ = static_cast<size_t>(cab_a_idx);
      }
      if (dsp_.load_cab_b_embedded(static_cast<size_t>(cab_b_idx))) {
        loaded_cab_b_idx_ = static_cast<size_t>(cab_b_idx);
      }
      sync_legacy_group_into_chain_locked(dsp::ModuleType::kCab);
      const int cab_idx_s = chain_snap_.find_first_index(dsp::ModuleType::kCab);
      if (cab_idx_s >= 0) {
        chain_snap_.slots[static_cast<size_t>(cab_idx_s)].toggles[2] = (p.blend_pct > 0.01);
      }
      dsp_.publish_chain_plan(chain_snap_);
      sync_preset_indices_locked();
      refresh_missing_asset_paths_locked();
    }
    if (!active_.load(std::memory_order_acquire)) {
      dsp_.pull_published_plan_no_xfade();
      dsp_.commit_pending_assets();
    }
    if (host_params_ && host_params_->rescan) {
      host_params_->rescan(host_, CLAP_PARAM_RESCAN_VALUES);
    }
    if (!processing_.load(std::memory_order_acquire) && host_params_ &&
        host_params_->request_flush) {
      host_params_->request_flush(host_);
    }
  }

  void select_delay_preset(size_t preset_idx) override {
    if (preset_idx >= assets::kDelayPresets.size()) {
      return;
    }
    const auto& p = assets::kDelayPresets[preset_idx];
    auto push_p = [&](clap_id pid, double v) {
      set_param_atomic(pid, v);
      ui_queue_.push({UiEvent::Kind::kBeginGesture, pid, 0.0});
      ui_queue_.push({UiEvent::Kind::kValue, pid, v});
      ui_queue_.push({UiEvent::Kind::kEndGesture, pid, 0.0});
    };
    push_p(kParamDelayMix, p.mix_pct);
    push_p(kParamDelayTimeMs, p.time_ms);
    push_p(kParamDelayFeedback, p.feedback_pct);
    push_p(kParamDelaySync, static_cast<double>(p.sync));
    push_p(kParamDelayPingPong, p.ping_pong ? 1.0 : 0.0);
    push_p(kParamDelayMode, static_cast<double>(p.mode));
    push_p(kParamDelayMod, p.mod_pct);
    push_p(kParamDelayLowCutHz, p.low_cut_hz);
    push_p(kParamDelayHiCutHz, p.hi_cut_hz);
    {
      std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
      delay_preset_id_ = p.id;
      sync_legacy_group_into_chain_locked(dsp::ModuleType::kDelay);
      dsp_.publish_chain_plan(chain_snap_);
      if (!active_.load(std::memory_order_acquire)) dsp_.pull_published_plan_no_xfade();
      mark_rig_modified_locked();
      sync_preset_indices_locked();
      refresh_missing_asset_paths_locked();
    }
    if (host_params_ && host_params_->rescan) {
      host_params_->rescan(host_, CLAP_PARAM_RESCAN_VALUES);
    }
    if (!processing_.load(std::memory_order_acquire) && host_params_ &&
        host_params_->request_flush) {
      host_params_->request_flush(host_);
    }
  }

  void select_reverb_preset(size_t preset_idx) override {
    if (preset_idx >= assets::kReverbPresets.size()) {
      return;
    }
    const auto& p = assets::kReverbPresets[preset_idx];
    auto push_p = [&](clap_id pid, double v) {
      set_param_atomic(pid, v);
      ui_queue_.push({UiEvent::Kind::kBeginGesture, pid, 0.0});
      ui_queue_.push({UiEvent::Kind::kValue, pid, v});
      ui_queue_.push({UiEvent::Kind::kEndGesture, pid, 0.0});
    };
    push_p(kParamReverbMix, p.mix_pct);
    push_p(kParamReverbSize, p.size_pct);
    push_p(kParamReverbDecaySec, p.decay_s);
    push_p(kParamReverbPreDelayMs, p.pre_delay_ms);
    push_p(kParamReverbDamp, p.damp_pct);
    push_p(kParamReverbMode, static_cast<double>(p.mode));
    push_p(kParamReverbLowCutHz, p.low_cut_hz);
    push_p(kParamReverbHiCutHz, p.hi_cut_hz);
    {
      std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
      reverb_preset_id_ = p.id;
      reverb_ir_path_.clear();
      ext_path_active_mask_.fetch_and(static_cast<uint8_t>(~kDirtyReverbIr),
                                       std::memory_order_release);
      dsp_.clear_reverb_ir();
      sync_legacy_group_into_chain_locked(dsp::ModuleType::kReverb);
      dsp_.publish_chain_plan(chain_snap_);
      if (!active_.load(std::memory_order_acquire)) dsp_.pull_published_plan_no_xfade();
      mark_rig_modified_locked();
      sync_preset_indices_locked();
      refresh_missing_asset_paths_locked();
    }
    if (host_params_ && host_params_->rescan) {
      host_params_->rescan(host_, CLAP_PARAM_RESCAN_VALUES);
    }
    if (!processing_.load(std::memory_order_acquire) && host_params_ &&
        host_params_->request_flush) {
      host_params_->request_flush(host_);
    }
  }

  void select_preset_by_id(const std::string& preset_id) override {
    clear_community_audition_state();
    if (preset_id.rfind("factory:", 0) == 0) {
      const int idx = assets::find_master_preset_by_key(preset_id.c_str() + 8);
      if (idx >= 0) {
        apply_master_preset(static_cast<size_t>(idx));
        preset_load_seq_.fetch_add(1, std::memory_order_relaxed);
      }
      return;
    }
    const int factory_direct = assets::find_master_preset_by_key(preset_id.c_str());
    if (factory_direct >= 0) {
      apply_master_preset(static_cast<size_t>(factory_direct));
      preset_load_seq_.fetch_add(1, std::memory_order_relaxed);
      return;
    }

    nlohmann::json j;
    std::string err;
    if (!preset_manager_.load_user_preset_json(preset_id, j, err)) {
      return;
    }
    apply_state_json(j, /*respect_locks=*/true, /*from_preset_load=*/true, preset_id);
    preset_load_seq_.fetch_add(1, std::memory_order_relaxed);
    dsp_.reset_input_coach();
  }

  void set_lock(ui::LockSlot slot, bool locked) override {
    switch (slot) {
      case ui::LockSlot::kInput:
        lock_input_.store(locked, std::memory_order_relaxed);
        break;
      case ui::LockSlot::kGate:
        lock_gate_.store(locked, std::memory_order_relaxed);
        break;
      case ui::LockSlot::kOutput:
        lock_output_.store(locked, std::memory_order_relaxed);
        break;
      case ui::LockSlot::kTranspose:
        lock_transpose_.store(locked, std::memory_order_relaxed);
        break;
      case ui::LockSlot::kDoubler:
        lock_doubler_.store(locked, std::memory_order_relaxed);
        break;
    }
  }

  void set_tuner_enabled(bool enabled) override { dsp_.tuner().set_enabled(enabled); }

  void set_tuner_mute(bool muted) override { dsp_.tuner().set_muted(muted); }

  void set_tuner_ref_hz(float hz) override {
    const float clamped = std::clamp(hz, 415.0f, 466.0f);
    tuner_ref_hz_.store(clamped, std::memory_order_relaxed);
    dsp_.tuner().set_ref_hz(clamped);
    save_ui_prefs();
  }

  void set_tuner_live_bar(bool enabled) override {
    tuner_live_bar_enabled_.store(enabled, std::memory_order_relaxed);
    dsp_.tuner().set_enabled(enabled);
    save_ui_prefs();
  }

  void set_tuner_display_hz(bool hz) override {
    tuner_display_hz_.store(hz, std::memory_order_relaxed);
    save_ui_prefs();
  }

  void tap_tempo() override {
    const auto now = std::chrono::steady_clock::now();
    double computed_bpm = -1.0;
    {
      std::lock_guard<std::mutex> lk(tap_mutex_);
      if (tap_count_ > 0) {
        const double gap_s =
            std::chrono::duration<double>(now - tap_times_[tap_count_ - 1]).count();
        if (gap_s > 2.5) {
          tap_count_ = 0;
        } else if (gap_s < 0.05) {
          return;  // debounce double-triggers
        }
      }
      if (tap_count_ < tap_times_.size()) {
        tap_times_[tap_count_++] = now;
      } else {
        for (size_t i = 0; i + 1 < tap_times_.size(); ++i) {
          tap_times_[i] = tap_times_[i + 1];
        }
        tap_times_[tap_times_.size() - 1] = now;
      }
      if (tap_count_ >= 2) {
        const double total_s =
            std::chrono::duration<double>(tap_times_[tap_count_ - 1] - tap_times_[0]).count();
        const double avg_s = total_s / static_cast<double>(tap_count_ - 1);
        if (avg_s > 0.01) {
          computed_bpm = std::clamp(60.0 / avg_s, 30.0, 300.0);
          computed_bpm = std::round(computed_bpm);
        }
      }
    }
    if (computed_bpm > 0.0) {
      set_metronome_bpm(static_cast<float>(computed_bpm));
    }
  }

  void set_metronome_enabled(bool enabled) override { dsp_.metronome().set_enabled(enabled); }

  void apply_master_bpm(float bpm, bool from_host) {
    const float clamped = std::clamp(bpm, 30.0f, 300.0f);
    if (!from_host && !standalone_audio_bridge_) {
      tempo_follow_host_.store(false, std::memory_order_relaxed);
    }
    dsp_.metronome().set_bpm(clamped);
    dsp_.set_host_bpm(static_cast<double>(clamped));
    looper_.set_sync_bpm_to_global(true);
    looper_.set_bpm(clamped);
  }

  void set_metronome_bpm(float bpm) override {
    apply_master_bpm(bpm, false);
    if (gui_view_) gui_view_->request_redraw();
  }

  void set_tempo_follow_host(bool follow) override {
    if (standalone_audio_bridge_) return;
    tempo_follow_host_.store(follow, std::memory_order_relaxed);
    if (follow) {
      const double hbpm = last_host_bpm_.load(std::memory_order_relaxed);
      if (hbpm > 10.0) {
        apply_master_bpm(static_cast<float>(hbpm), true);
      }
      const int hnum = last_host_ts_num_.load(std::memory_order_relaxed);
      const int hden = last_host_ts_den_.load(std::memory_order_relaxed);
      if (hnum > 0 && hden > 0) {
        dsp_.metronome().set_time_sig(hnum, hden);
        looper_.set_time_sig(hnum, hden);
      }
    }
    if (gui_view_) gui_view_->request_redraw();
  }

  void set_metronome_volume_db(float db) override { dsp_.metronome().set_volume_db(db); }

  void set_metronome_pan(float pan) override {
    dsp_.metronome().set_pan(pan);
    save_ui_prefs();
  }

  void set_metronome_time_sig(int num, int den) override {
    tempo_follow_host_.store(false, std::memory_order_relaxed);
    dsp_.metronome().set_time_sig(num, den);
    looper_.set_time_sig(dsp_.metronome().time_sig_num(), dsp_.metronome().time_sig_den());
    if (gui_view_) gui_view_->request_redraw();
  }

  void set_metronome_rhythm(int div) override { dsp_.metronome().set_rhythm(div); }

  void set_metronome_sound(int sound) override {
    dsp_.metronome().set_sound(sound);
    save_ui_prefs();
  }

  void cycle_metronome_beat_state(int beat_idx) override {
    dsp_.metronome().cycle_beat_state(beat_idx);
  }

  void set_output_mono_check(bool mono) override { dsp_.set_output_mono_check(mono); }

  void set_output_dim_12db(bool dim) override { dsp_.set_output_dim_12db(dim); }
  void set_output_mute(bool muted) override { dsp_.set_output_mute(muted); }
  void trigger_panic() override {
    {
      std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
      bool changed_a = false;
      for (uint8_t i = 0; i < chain_snap_.count; ++i) {
        if (chain_snap_.slots[i].type == dsp::ModuleType::kReverb && chain_snap_.slots[i].toggles[0]) {
          chain_snap_.slots[i].toggles[0] = false;
          changed_a = true;
        }
      }
      bool changed_b = false;
      for (uint8_t i = 0; i < chain_b_snap_.count; ++i) {
        if (chain_b_snap_.slots[i].type == dsp::ModuleType::kReverb && chain_b_snap_.slots[i].toggles[0]) {
          chain_b_snap_.slots[i].toggles[0] = false;
          changed_b = true;
        }
      }
      if (changed_a) {
        dsp_.publish_chain_plan(chain_snap_);
      }
      if (changed_b) {
        publish_chain_b_locked();
      }
    }
    dsp_.trigger_panic();
  }

  uint64_t preset_revision() const override {
    return preset_rev_.load(std::memory_order_relaxed);
  }

  bool toggle_preset_favorite(const std::string& preset_id) override {
    const bool fav = preset_manager_.toggle_favorite(preset_id);
    preset_rev_.fetch_add(1, std::memory_order_relaxed);
    return fav;
  }

  bool save_active_user_preset(std::string& out_error) override {
    std::string id_copy;
    {
      std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
      id_copy = active_preset_id_;
    }
    const auto* entry = preset_manager_.find_by_id(id_copy);
    if (!entry) {
      out_error = "No active preset selected. Use Save As.";
      return false;
    }
    {
      std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
      promote_active_t3k_cache_paths_locked();
    }
    preset_dirty_.store(false, std::memory_order_relaxed);
    nlohmann::json state_j = serialize_state_to_json();
    std::string new_id;
    if (!preset_manager_.save_or_override_preset(id_copy, state_j, new_id, out_error)) {
      preset_dirty_.store(true, std::memory_order_relaxed);
      return false;
    }
    {
      std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
      active_preset_id_ = new_id;
      if (const auto* e = preset_manager_.find_by_id(new_id)) {
        active_preset_name_ = e->name;
        active_preset_folder_ = e->folder;
        active_preset_tag_ = e->tag;
      }
      sync_preset_indices_locked();
      refresh_missing_asset_paths_locked();
    }
    preset_rev_.fetch_add(1, std::memory_order_relaxed);
    return true;
  }

  bool save_preset_as(const std::string& folder, const std::string& name,
                      const std::string& color_tag, std::string& out_error) override {
    {
      std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
      promote_active_t3k_cache_paths_locked();
    }
    std::string new_id;
    const std::string target_folder = folder.empty() ? std::string("Distortion") : folder;
    nlohmann::json state_j = serialize_state_to_json();
    // U15: Only mutate active metadata and clear dirty AFTER disk write succeeds
    if (!preset_manager_.save_user_preset(target_folder, name, color_tag, state_j, new_id,
                                          out_error, /*allow_overwrite=*/false)) {
      return false;
    }
    preset_dirty_.store(false, std::memory_order_relaxed);
    clear_community_audition_state();
    {
      std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
      active_preset_id_ = new_id;
      if (const auto* e = preset_manager_.find_by_id(new_id)) {
        active_preset_name_ = e->name;
        active_preset_folder_ = e->folder;
        active_preset_tag_ = e->tag;
      } else {
        active_preset_name_ = name;
        active_preset_folder_ = target_folder;
        active_preset_tag_ = color_tag;
      }
      sync_preset_indices_locked();
      refresh_missing_asset_paths_locked();
    }
    preset_rev_.fetch_add(1, std::memory_order_relaxed);
    return true;
  }

  bool save_scene_as_preset(int scene_idx, const std::string& folder, const std::string& name,
                            const std::string& color_tag, std::string& out_error) override {
    const std::string target_folder = folder.empty() ? std::string("Distortion") : folder;
    std::string resolved_tag = color_tag;
    if (resolved_tag.empty()) {
      if (target_folder == "Distortion") resolved_tag = "high";
      else if (target_folder == "Crunch") resolved_tag = "amber";
      else if (target_folder == "Lead") resolved_tag = "lead";
      else if (target_folder == "Clean") resolved_tag = "emerald";
      else if (target_folder == "Special") resolved_tag = "special";
      else resolved_tag = "amber";
    }

    nlohmann::json state_j;
    {
      std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
      const int target = std::clamp(scene_idx, 0, ui::kNumScenes - 1);
      const int prev_active = active_scene_;
      capture_live_scene_locked(prev_active);
      const bool need_temp_switch =
          (target != prev_active) && scenes_[static_cast<size_t>(target)].populated;
      if (need_temp_switch) {
        apply_scene_selection_locked(target);
      }
      state_j = serialize_core_state_to_json_locked();
      ui::RigScene single_sc = scenes_[static_cast<size_t>(need_temp_switch ? target : prev_active)];
      single_sc.populated = true;
      single_sc.name = "Scene 1";
      if (need_temp_switch) {
        apply_scene_selection_locked(prev_active);
      }

      state_j["active_preset_name"] = name;
      state_j["active_preset_folder"] = target_folder;
      state_j["active_preset_tag"] = resolved_tag;
      state_j["preset_dirty"] = false;
      state_j["active_scene"] = 0;
      state_j["ab_active"] = 0;
      nlohmann::json scenes_arr = nlohmann::json::array();
      scenes_arr.push_back(serialize_scene_json(single_sc));
      for (int si = 1; si < ui::kNumScenes; ++si) {
        ui::RigScene empty_sc;
        empty_sc.populated = false;
        empty_sc.name = "Scene " + std::to_string(si + 1);
        scenes_arr.push_back(serialize_scene_json(empty_sc));
      }
      state_j["scenes"] = std::move(scenes_arr);
    }

    std::string new_id;
    if (!preset_manager_.save_user_preset(target_folder, name, resolved_tag, state_j, new_id, out_error)) {
      return false;
    }
    {
      std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
      sync_preset_indices_locked();
      refresh_missing_asset_paths_locked();
    }
    preset_rev_.fetch_add(1, std::memory_order_relaxed);
    return true;
  }

  bool rename_user_preset(const std::string& preset_id, const std::string& new_name,
                          std::string& out_error) override {
    if (preset_id == "blank") {
      return save_preset_as("Clean", new_name, "emerald", out_error);
    }
    const auto* e = preset_manager_.find_by_id(preset_id);
    if (!e) {
      out_error = "Preset not found.";
      return false;
    }
    nlohmann::json factory_state;
    const nlohmann::json* factory_ptr = nullptr;
    if (e->is_factory) {
      bool is_active = false;
      {
        std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
        is_active = (active_preset_id_ == preset_id);
      }
      if (is_active) {
        factory_state = serialize_state_to_json();
      } else if (e->factory_index >= 0) {
        factory_state = serialize_master_preset_to_json(static_cast<size_t>(e->factory_index));
      } else {
        factory_state = serialize_state_to_json();
      }
      factory_ptr = &factory_state;
    }
    std::string new_id;
    if (!preset_manager_.rename_any_preset(preset_id, new_name, factory_ptr, new_id, out_error)) {
      return false;
    }
    if (const auto* ne = preset_manager_.find_by_id(new_id)) {
      midi_map_.remap_preset_id(preset_id, new_id, ne->name, ne->folder);
    }
    {
      std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
      if (active_preset_id_ == preset_id) {
        active_preset_id_ = new_id;
        if (const auto* ne = preset_manager_.find_by_id(new_id)) {
          active_preset_name_ = ne->name;
          active_preset_folder_ = ne->folder;
          active_preset_tag_ = ne->tag;
        }
      }
      sync_preset_indices_locked();
      refresh_missing_asset_paths_locked();
    }
    preset_rev_.fetch_add(1, std::memory_order_relaxed);
    return true;
  }

  bool move_preset_to_category(const std::string& preset_id, const std::string& target_category,
                               std::string& out_error) override {
    const auto* e = preset_manager_.find_by_id(preset_id);
    if (!e) {
      out_error = "Preset not found.";
      return false;
    }
    nlohmann::json factory_state;
    const nlohmann::json* factory_ptr = nullptr;
    if (e->is_factory) {
      bool is_active = false;
      {
        std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
        is_active = (active_preset_id_ == preset_id);
      }
      if (is_active) {
        factory_state = serialize_state_to_json();
      } else if (e->factory_index >= 0) {
        factory_state = serialize_master_preset_to_json(static_cast<size_t>(e->factory_index));
      } else {
        factory_state = serialize_state_to_json();
      }
      factory_ptr = &factory_state;
    }
    std::string new_id;
    if (!preset_manager_.move_preset_to_category(preset_id, target_category, factory_ptr, new_id,
                                                out_error)) {
      return false;
    }
    if (const auto* ne = preset_manager_.find_by_id(new_id)) {
      midi_map_.remap_preset_id(preset_id, new_id, ne->name, ne->folder);
    }
    {
      std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
      if (active_preset_id_ == preset_id) {
        active_preset_id_ = new_id;
        if (const auto* ne = preset_manager_.find_by_id(new_id)) {
          active_preset_name_ = ne->name;
          active_preset_folder_ = ne->folder;
          active_preset_tag_ = ne->tag;
        }
      }
      sync_preset_indices_locked();
      refresh_missing_asset_paths_locked();
    }
    preset_rev_.fetch_add(1, std::memory_order_relaxed);
    return true;
  }

  bool set_preset_tag(const std::string& preset_id, const std::string& color_tag,
                      std::string& out_error) override {
    if (!preset_manager_.set_user_preset_tag(preset_id, color_tag, out_error)) {
      return false;
    }
    {
      std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
      if (active_preset_id_ == preset_id) {
        if (const auto* ne = preset_manager_.find_by_id(preset_id)) {
          active_preset_tag_ = ne->tag;
        }
      }
      sync_preset_indices_locked();
      refresh_missing_asset_paths_locked();
    }
    preset_rev_.fetch_add(1, std::memory_order_relaxed);
    return true;
  }

  bool restore_factory_defaults(std::string& /*out_error*/) override {
    preset_manager_.restore_factory_defaults();
    preset_rev_.fetch_add(1, std::memory_order_relaxed);
    return true;
  }

  bool duplicate_preset(const std::string& preset_id, std::string& out_error) override {
    const auto* src_entry = preset_manager_.find_by_id(preset_id);
    bool is_active = false;
    {
      std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
      is_active = (preset_id == active_preset_id_);
    }
    nlohmann::json state_j;
    if (src_entry && src_entry->is_factory && !is_active && src_entry->factory_index >= 0) {
      state_j = serialize_master_preset_to_json(static_cast<size_t>(src_entry->factory_index));
    } else {
      state_j = serialize_state_to_json();
    }
    std::string new_id;
    if (!preset_manager_.duplicate_preset(preset_id, state_j, new_id, out_error)) {
      return false;
    }
    select_preset_by_id(new_id);
    preset_rev_.fetch_add(1, std::memory_order_relaxed);
    return true;
  }

  // Modular Signal Chain UiHostBridge CRUD
  int32_t add_chain_module(dsp::ModuleType type, int insert_index) override {
    const bool is_core = dsp::is_core_module(type);
    if (!dsp::is_fx_module(type) && !is_core) {
      return -1;
    }
    int32_t new_uid = -1;
    bool is_b = false;
    {
      std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
      is_b = is_dual_enabled_atomic() && (active_edit_chain_ == 1);
      auto& snap = is_b ? chain_b_snap_ : chain_snap_;
      if (is_core) {
        if (snap.find_first_index(type) >= 0 || snap.count >= dsp::kMaxChainItems) {
          return -1;
        }
      } else if (snap.fx_count() >= dsp::kMaxFxSlots || snap.count >= dsp::kMaxChainItems) {
        return -1;
      }
      const uint8_t inst = snap.allocate_inst_idx(type);
      if (is_b) {
        snap.next_uid = std::max<int32_t>(kChainBUidBase, snap.next_uid);
      }
      new_uid = snap.next_uid++;
      dsp::ChainSlotState s = dsp::make_default_slot(type, new_uid, inst, true);

      const int amp_idx = snap.find_first_index(dsp::ModuleType::kAmp);
      const int cab_idx = snap.find_first_index(dsp::ModuleType::kCab);
      const bool split_core = (!is_core && insert_index == ui::kSplitCoreGap && amp_idx >= 0);
      const bool only_local = (!is_b && is_dual_enabled_atomic());
      int arr_pos = static_cast<int>(snap.count);
      if (is_core) {
        if (insert_index >= 0) {
          arr_pos = rail_gap_to_array_index_in_locked(snap, insert_index, only_local);
        } else if (type == dsp::ModuleType::kAmp && cab_idx >= 0) {
          arr_pos = cab_idx;
        } else if (type == dsp::ModuleType::kCab && amp_idx >= 0) {
          arr_pos = amp_idx + 1;
        } else {
          // Place after Pre-FX modules and before Post-FX / shared Post-Mix modules
          arr_pos = static_cast<int>(snap.count);
          for (uint8_t i = 0; i < snap.count && i < dsp::kMaxChainItems; ++i) {
            const auto& sl = snap.slots[i];
            if (!dsp::is_core_module(sl.type) && sl.shared_bus == 1u) continue;
            if (!dsp::module_desc(sl.type).default_pre || sl.shared_bus == 2u) {
              arr_pos = static_cast<int>(i);
              break;
            }
          }
        }
      } else if (split_core) {
        arr_pos = amp_idx + 1;
      } else if (insert_index < 0) {
        const int core_anchor = (amp_idx >= 0) ? amp_idx : cab_idx;
        if (dsp::module_desc(type).default_pre && core_anchor >= 0) {
          arr_pos = core_anchor;
        } else if (only_local) {
          arr_pos = static_cast<int>(snap.count);
          for (uint8_t i = 0; i < snap.count && i < dsp::kMaxChainItems; ++i) {
            if (!dsp::is_core_module(snap.slots[i].type) && snap.slots[i].shared_bus == 2u) {
              arr_pos = static_cast<int>(i);
              break;
            }
          }
        } else {
          arr_pos = static_cast<int>(snap.count);
        }
      } else {
        arr_pos = rail_gap_to_array_index_in_locked(snap, insert_index, only_local);
      }
      if (type == dsp::ModuleType::kNamPedal) {
        std::array<bool, 6> used{};
        int nam_count = 0;
        for (uint8_t i = 0; i < snap.count && i < dsp::kMaxChainItems; ++i) {
          if (snap.slots[i].type == dsp::ModuleType::kNamPedal) {
            ++nam_count;
            if (snap.slots[i].color_idx >= 1u && snap.slots[i].color_idx <= 6u) {
              used[(snap.slots[i].color_idx - 1u) % 6u] = true;
            } else {
              used[0] = true;  // default brown-ish / palette 0
            }
          }
        }
        if (nam_count > 0) {
          uint8_t next_col = static_cast<uint8_t>(nam_count % 6u);
          for (uint8_t c = 0; c < 6u; ++c) {
            if (!used[c]) { next_col = c; break; }
          }
          s.color_idx = static_cast<uint8_t>(next_col + 1u);
        }
      }
      insert_chain_slot_in_locked(snap, s, arr_pos, split_core);
      if (only_local) {
        snap.normalize_shared_bus_order();
      }
      if (is_b) {
        mark_rig_modified_locked();
        publish_chain_b_locked();
      } else {
        const int placed_idx = chain_snap_.find_index_by_uid(new_uid);
        if (placed_idx >= 0) {
          sync_slot_at_index_into_clap_params_locked(placed_idx, true);
        }
        sync_first_fx2_slot_locked(true);
        mark_rig_modified_locked();
        dsp_.publish_chain_plan(chain_snap_);
        if (!active_.load(std::memory_order_acquire)) {
          dsp_.pull_published_plan_no_xfade();
        }
      }
    }
    if (!is_b && host_params_ && host_params_->rescan) {
      host_params_->rescan(host_, CLAP_PARAM_RESCAN_VALUES);
    }
    return new_uid;
  }

  bool remove_chain_module(int32_t uid) override {
    bool removed = false;
    {
      std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
      int idx = chain_snap_.find_index_by_uid(uid);
      bool is_b = false;
      if (idx < 0) {
        idx = chain_b_snap_.find_index_by_uid(uid);
        is_b = (idx >= 0);
      }
      auto& snap = is_b ? chain_b_snap_ : chain_snap_;
      auto& path_map = is_b ? slot_b_custom_path_by_uid_ : slot_custom_path_by_uid_;
      if (idx < 0 || idx >= static_cast<int>(snap.count)) {
        return false;
      }
      const auto removed_slot = snap.slots[static_cast<size_t>(idx)];
      const dsp::ModuleType t = removed_slot.type;
      if (!is_b && t == dsp::ModuleType::kExternalFx && removed_slot.inst_idx < dsp::kMaxFxSlots) {
        close_extfx_window_locked(uid);
        if (auto* ef = dsp_.modular_chain().ext_fx_slot(removed_slot.inst_idx)) {
          ef->clear_backend();
        }
        extfx_meta_[removed_slot.inst_idx] = extfx::ExternalSlotMeta{};
      }
      for (int i = idx; i + 1 < static_cast<int>(snap.count); ++i) {
        snap.slots[static_cast<size_t>(i)] = snap.slots[static_cast<size_t>(i + 1)];
      }
      --snap.count;
      snap.slots[snap.count] = dsp::ChainSlotState{};
      snap.ensure_valid_core_pair();
      path_map.erase(uid);

      if (is_b) {
        mark_rig_modified_locked();
        publish_chain_b_locked();
        maybe_notify_latency_changed();
      } else {
        if (t == dsp::ModuleType::kAmp) {
          dsp_.amp().set_enabled(false);
          set_param_and_push_locked(kParamAmpEnable, 0.0);
        } else if (t == dsp::ModuleType::kCab) {
          dsp_.cab().set_enabled(false);
          set_param_and_push_locked(kParamCabEnable, 0.0);
        } else if (t == dsp::ModuleType::kEq &&
            chain_snap_.find_first_index(dsp::ModuleType::kEq) < 0) {
          dsp_.eq().set_enabled(false);
          set_param_and_push_locked(kParamEqEnable, 0.0);
        } else if (const int next_primary = chain_snap_.find_first_index(t); next_primary >= 0) {
          sync_slot_into_legacy_params_locked(chain_snap_.slots[static_cast<size_t>(next_primary)],
                                              true);
        }
        sync_first_fx2_slot_locked(true);
        mark_rig_modified_locked();
        dsp_.publish_chain_plan(chain_snap_);
        if (!active_.load(std::memory_order_acquire)) {
          dsp_.pull_published_plan_no_xfade();
        }
        maybe_notify_latency_changed();
      }
      removed = true;
    }
    return removed;
  }

  int32_t duplicate_chain_module(int32_t uid) override {
    int32_t new_uid = -1;
    {
      std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
      int idx = chain_snap_.find_index_by_uid(uid);
      bool is_b = false;
      if (idx < 0) {
        idx = chain_b_snap_.find_index_by_uid(uid);
        is_b = (idx >= 0);
      }
      auto& snap = is_b ? chain_b_snap_ : chain_snap_;
      auto& path_map = is_b ? slot_b_custom_path_by_uid_ : slot_custom_path_by_uid_;
      if (idx < 0 || snap.fx_count() >= dsp::kMaxFxSlots ||
          snap.count >= dsp::kMaxChainItems) {
        return -1;
      }
      const dsp::ChainSlotState src = snap.slots[static_cast<size_t>(idx)];
      if (dsp::is_core_module(src.type)) {
        return -1;
      }
      dsp::ChainSlotState copy = src;
      if (is_b) {
        snap.next_uid = std::max<int32_t>(kChainBUidBase, snap.next_uid);
      }
      copy.uid = snap.next_uid++;
      copy.inst_idx = snap.allocate_inst_idx(src.type);
      new_uid = copy.uid;
      insert_chain_slot_in_locked(snap, copy, idx + 1);
      if (src.type == dsp::ModuleType::kDrive && src.mode >= 5 &&
          assets::factory_drive_count() > 0) {
        const size_t drv_i =
            std::min(static_cast<size_t>(src.mode - 5), assets::factory_drive_count() - 1);
        if (is_b) dsp_.load_chain_b_drive_embedded(drv_i, copy.inst_idx);
        else dsp_.load_drive_embedded(drv_i, copy.inst_idx);
        if (!active_.load(std::memory_order_acquire)) {
          dsp_.commit_pending_assets();
        }
      } else if (src.type == dsp::ModuleType::kFuzz && src.mode >= 4 && src.mode <= 6 &&
                 assets::factory_fuzz_count() > 0) {
        const size_t fz_i =
            std::min(static_cast<size_t>(src.mode - 4), assets::factory_fuzz_count() - 1);
        if (is_b) dsp_.load_chain_b_fuzz_embedded(fz_i, copy.inst_idx);
        else dsp_.load_fuzz_embedded(fz_i, copy.inst_idx);
        if (!active_.load(std::memory_order_acquire)) {
          dsp_.commit_pending_assets();
        }
      }
      if (!is_b && src.type == dsp::ModuleType::kExternalFx && src.inst_idx < dsp::kMaxFxSlots &&
          copy.inst_idx < dsp::kMaxFxSlots) {
        extfx_meta_[copy.inst_idx] = extfx_meta_[src.inst_idx];
        extfx_meta_[copy.inst_idx].editor_open = false;
        if (auto* src_ef = dsp_.modular_chain().ext_fx_slot(src.inst_idx)) {
          if (src_ef->has_backend()) {
            extfx_meta_[copy.inst_idx].state_b64 = src_ef->save_state_base64();
          }
        }
        dsp_.modular_chain().ensure_slot_prepared(dsp::ModuleType::kExternalFx, copy.inst_idx);
        restore_extfx_slot_from_meta_locked(copy.inst_idx);
      }
      if (auto it = path_map.find(uid); it != path_map.end() && !it->second.empty()) {
        path_map[copy.uid] = it->second;
        if (is_b) load_slot_b_custom_nam_internal_locked(copy.type, copy.inst_idx, it->second);
        else load_slot_custom_nam_internal_locked(copy.type, copy.inst_idx, it->second);
        if (!active_.load(std::memory_order_acquire)) {
          dsp_.commit_pending_assets();
        }
      }
      preset_dirty_.store(true, std::memory_order_relaxed);
      if (is_b) {
        publish_chain_b_locked();
      } else {
        dsp_.publish_chain_plan(chain_snap_);
        if (!active_.load(std::memory_order_acquire)) {
          dsp_.pull_published_plan_no_xfade();
        }
      }
    }
    return new_uid;
  }

  bool move_chain_item(int32_t uid, int target_rail_index) override {
    std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
    int src_arr = chain_snap_.find_index_by_uid(uid);
    bool is_b = false;
    if (src_arr < 0) {
      src_arr = chain_b_snap_.find_index_by_uid(uid);
      is_b = (src_arr >= 0);
    }
    if (src_arr < 0) {
      return false;
    }
    auto& snap = is_b ? chain_b_snap_ : chain_snap_;
    const bool core_joined = snap.is_core_pair_joined();
    const dsp::ModuleType moving_type = snap.slots[static_cast<size_t>(src_arr)].type;
    if (target_rail_index == ui::kSplitCoreGap) {
      if (dsp::is_core_module(moving_type)) return false;
      const int amp_i = snap.find_first_index(dsp::ModuleType::kAmp);
      if (amp_i < 0) return false;
      const dsp::ChainSlotState moved_copy = snap.slots[static_cast<size_t>(src_arr)];
      for (int i = src_arr; i + 1 < static_cast<int>(snap.count); ++i) {
        snap.slots[static_cast<size_t>(i)] = snap.slots[static_cast<size_t>(i + 1)];
      }
      --snap.count;
      const int new_amp_i = snap.find_first_index(dsp::ModuleType::kAmp);
      if (new_amp_i < 0) {
        snap.ensure_valid_core_pair();
        return false;
      }
      insert_chain_slot_in_locked(snap, moved_copy, new_amp_i + 1, true);
      if (!is_b) sync_first_fx2_slot_locked(true);
      mark_rig_modified_locked();
      if (is_b) publish_chain_b_locked();
      else {
        dsp_.publish_chain_plan(chain_snap_);
        if (!active_.load(std::memory_order_acquire)) dsp_.pull_published_plan_no_xfade();
      }
      return true;
    }

    struct RailUnit {
      bool is_core = false;
      int arr_idx = 0;
    };
    const uint8_t target_bus =
        (!is_b && is_dual_enabled_atomic() && !dsp::is_core_module(moving_type))
            ? snap.slots[static_cast<size_t>(src_arr)].shared_bus
            : 0u;
    std::vector<RailUnit> pre_shared;
    std::vector<RailUnit> rail;
    std::vector<RailUnit> post_shared;
    pre_shared.reserve(snap.count);
    rail.reserve(snap.count);
    post_shared.reserve(snap.count);
    int src_pre = -1;
    int src_rail = -1;
    int src_post = -1;
    for (uint8_t i = 0; i < snap.count; ++i) {
      const auto& s = snap.slots[i];
      if (!is_b && is_dual_enabled_atomic() && !dsp::is_core_module(s.type) &&
          s.shared_bus != 0u) {
        if (s.shared_bus == 1u) {
          if (static_cast<int>(i) == src_arr) src_pre = static_cast<int>(pre_shared.size());
          pre_shared.push_back({false, static_cast<int>(i)});
        } else {
          if (static_cast<int>(i) == src_arr) src_post = static_cast<int>(post_shared.size());
          post_shared.push_back({false, static_cast<int>(i)});
        }
        continue;
      }
      if (core_joined &&
          s.type == dsp::ModuleType::kAmp &&
          i + 1 < snap.count &&
          snap.slots[i + 1].type == dsp::ModuleType::kCab) {
        if (static_cast<int>(i) == src_arr || static_cast<int>(i + 1) == src_arr) {
          src_rail = static_cast<int>(rail.size());
        }
        rail.push_back({true, static_cast<int>(i)});
        ++i;
      } else {
        if (static_cast<int>(i) == src_arr) {
          src_rail = static_cast<int>(rail.size());
        }
        rail.push_back({false, static_cast<int>(i)});
      }
    }
    if (target_bus == 1u) {
      if (src_pre < 0) return false;
      const RailUnit moving = pre_shared[static_cast<size_t>(src_pre)];
      pre_shared.erase(pre_shared.begin() + src_pre);
      int ins = target_rail_index;
      if (ins > src_pre) --ins;
      ins = std::clamp(ins, 0, static_cast<int>(pre_shared.size()));
      if (ins == src_pre) return false;
      pre_shared.insert(pre_shared.begin() + ins, moving);
    } else if (target_bus == 2u) {
      if (src_post < 0) return false;
      const RailUnit moving = post_shared[static_cast<size_t>(src_post)];
      post_shared.erase(post_shared.begin() + src_post);
      int ins = target_rail_index;
      if (ins > src_post) --ins;
      ins = std::clamp(ins, 0, static_cast<int>(post_shared.size()));
      if (ins == src_post) return false;
      post_shared.insert(post_shared.begin() + ins, moving);
    } else {
      if (src_rail < 0) {
        return false;
      }
      const RailUnit moving = rail[static_cast<size_t>(src_rail)];
      rail.erase(rail.begin() + src_rail);
      int ins = target_rail_index;
      if (ins > src_rail) {
        --ins;
      }
      ins = std::clamp(ins, 0, static_cast<int>(rail.size()));
      if (!core_joined) {
        int amp_after = -1;
        int cab_after = -1;
        for (int i = 0; i < static_cast<int>(rail.size()); ++i) {
          const auto mt = snap.slots[static_cast<size_t>(rail[static_cast<size_t>(i)].arr_idx)].type;
          if (mt == dsp::ModuleType::kAmp) amp_after = i;
          else if (mt == dsp::ModuleType::kCab) cab_after = i;
        }
        if (moving_type == dsp::ModuleType::kAmp && cab_after >= 0) {
          ins = std::min(ins, cab_after);
        } else if (moving_type == dsp::ModuleType::kCab && amp_after >= 0) {
          ins = std::max(ins, amp_after + 1);
        }
      }
      if (ins == src_rail) {
        return false;
      }
      rail.insert(rail.begin() + ins, moving);
    }

    dsp::ModularChainSnapshot rebuilt{};
    rebuilt.next_uid = snap.next_uid;
    uint8_t n = 0;
    for (const auto& u : pre_shared) {
      rebuilt.slots[n++] = snap.slots[static_cast<size_t>(u.arr_idx)];
    }
    for (const auto& u : rail) {
      if (u.is_core) {
        rebuilt.slots[n++] = snap.slots[static_cast<size_t>(u.arr_idx)];
        rebuilt.slots[n++] = snap.slots[static_cast<size_t>(u.arr_idx + 1)];
      } else {
        rebuilt.slots[n++] = snap.slots[static_cast<size_t>(u.arr_idx)];
      }
    }
    for (const auto& u : post_shared) {
      rebuilt.slots[n++] = snap.slots[static_cast<size_t>(u.arr_idx)];
    }
    rebuilt.count = n;
    rebuilt.ensure_valid_core_pair();
    if (!is_b && is_dual_enabled_atomic()) {
      rebuilt.normalize_shared_bus_order();
    }
    snap = rebuilt;

    if (is_b) {
      mark_rig_modified_locked();
      publish_chain_b_locked();
    } else {
      const int eq_i = chain_snap_.find_first_index(dsp::ModuleType::kEq);
      const int cab_i = chain_snap_.find_first_index(dsp::ModuleType::kCab);
      if (eq_i >= 0 && cab_i >= 0) {
        set_param_and_push_locked(kParamEqPostFx, (eq_i > cab_i) ? 1.0 : 0.0);
      }
      sync_first_fx2_slot_locked(true);
      mark_rig_modified_locked();
      dsp_.publish_chain_plan(chain_snap_);
      if (!active_.load(std::memory_order_acquire)) {
        dsp_.pull_published_plan_no_xfade();
      }
    }
    return true;
  }

  void set_slot_enabled(int32_t uid, bool enabled) override {
    std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
    int idx = chain_snap_.find_index_by_uid(uid);
    bool is_b = false;
    if (idx < 0) {
      idx = chain_b_snap_.find_index_by_uid(uid);
      is_b = (idx >= 0);
    }
    if (idx < 0) return;
    auto& snap = is_b ? chain_b_snap_ : chain_snap_;
    auto& s = snap.slots[static_cast<size_t>(idx)];
    if (s.type == dsp::ModuleType::kCab) {
      if (is_b) cab_b_auto_bypassed_for_full_rig_ = false;
      else cab_auto_bypassed_for_full_rig_.store(false, std::memory_order_relaxed);
    }
    if (s.enabled == enabled) return;
    s.enabled = enabled;
    mark_rig_modified_locked();
    if (is_b) {
      publish_chain_b_locked();
    } else {
      sync_slot_at_index_into_clap_params_locked(idx, true);
      dsp_.publish_chain_plan(chain_snap_);
      if (!active_.load(std::memory_order_acquire)) dsp_.pull_published_plan_no_xfade();
    }
  }

  void set_slot_param(int32_t uid, size_t param_idx, double value) override {
    std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
    int idx = chain_snap_.find_index_by_uid(uid);
    bool is_b = false;
    if (idx < 0) {
      idx = chain_b_snap_.find_index_by_uid(uid);
      is_b = (idx >= 0);
    }
    if (idx < 0 || param_idx >= dsp::kMaxSlotParams) return;
    auto& snap = is_b ? chain_b_snap_ : chain_snap_;
    auto& s = snap.slots[static_cast<size_t>(idx)];
    const auto& desc = dsp::module_desc(s.type);
    if (param_idx >= desc.total_param_count) return;
    const auto& pd = desc.params[param_idx];
    const double clamped = std::clamp(value, pd.min_val, pd.max_val);
    if (std::abs(s.params[param_idx] - clamped) <= 1e-7) return;
    s.params[param_idx] = clamped;
    if (!is_b && s.type == dsp::ModuleType::kExternalFx && s.inst_idx < dsp::kMaxFxSlots &&
        param_idx >= dsp::slot_param::kExtFxQuick0 &&
        param_idx <= dsp::slot_param::kExtFxQuick5) {
      const size_t qk = param_idx - dsp::slot_param::kExtFxQuick0;
      auto& qb = extfx_meta_[s.inst_idx].quick_knobs[qk];
      if (qb.bound) {
        qb.norm_val = std::clamp(clamped / 100.0, 0.0, 1.0);
        if (auto* ef = dsp_.modular_chain().ext_fx_slot(s.inst_idx)) {
          ef->set_quick_knob_target(qk, true, qb.param_id, qb.norm_val);
          qb.formatted_val = ef->format_param_value(qb.param_id, qb.norm_val);
        }
      }
    }
    mark_rig_modified_locked();
    if (is_b) {
      publish_chain_b_locked();
    } else {
      sync_slot_at_index_into_clap_params_locked(idx, true);
      dsp_.publish_chain_plan(chain_snap_);
      if (!active_.load(std::memory_order_acquire)) dsp_.pull_published_plan_no_xfade();
    }
  }

  void set_slot_mode(int32_t uid, int32_t mode) override {
    std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
    int idx = chain_snap_.find_index_by_uid(uid);
    bool is_b = false;
    if (idx < 0) {
      idx = chain_b_snap_.find_index_by_uid(uid);
      is_b = (idx >= 0);
    }
    if (idx < 0) return;
    auto& snap = is_b ? chain_b_snap_ : chain_snap_;
    auto& path_map = is_b ? slot_b_custom_path_by_uid_ : slot_custom_path_by_uid_;
    auto& s = snap.slots[static_cast<size_t>(idx)];
    const auto& desc = dsp::module_desc(s.type);
    const int max_m = (s.type == dsp::ModuleType::kDrive) ? 8
                      : ((s.type == dsp::ModuleType::kFuzz) ? 7
                         : (s.type == dsp::ModuleType::kReverb ? 6
                            : std::max(0, static_cast<int>(desc.mode_count) - 1)));
    if (s.type == dsp::ModuleType::kReverb && mode >= 7) {
      s.seg = 1;
      s.mode = 0;
      mark_rig_modified_locked();
      if (is_b) {
        publish_chain_b_locked();
      } else {
        dsp_.publish_chain_plan(chain_snap_);
        if (!active_.load(std::memory_order_acquire)) dsp_.pull_published_plan_no_xfade();
      }
      return;
    }
    const int32_t clamped = std::clamp(mode, 0, max_m);
    if (s.mode == clamped) return;
    s.mode = clamped;
    if (s.type == dsp::ModuleType::kDrive) {
      const int32_t prev_seg = s.seg;
      s.seg = (clamped >= 5) ? 1 : 0;
      if (prev_seg == 0 && s.seg == 1) {
        s.params[dsp::slot_param::kDriveAmount] = 50.0;
        s.params[dsp::slot_param::kDriveTone] = 50.0;
      }
      if (clamped >= 5 && assets::factory_drive_count() > 0) {
        const size_t di = std::min(static_cast<size_t>(clamped - 5), assets::factory_drive_count() - 1);
        if (is_b) dsp_.clear_chain_b_drive_nam(s.inst_idx);
        else dsp_.clear_drive_nam(s.inst_idx);
        path_map.erase(uid);
        if (is_b) dsp_.load_chain_b_drive_embedded(di, s.inst_idx);
        else dsp_.load_drive_embedded(di, s.inst_idx);
        if (!active_.load(std::memory_order_acquire)) dsp_.commit_pending_assets();
      } else {
        if (is_b) dsp_.clear_chain_b_drive_embedded(s.inst_idx);
        else dsp_.clear_drive_embedded(s.inst_idx);
      }
    } else if (s.type == dsp::ModuleType::kFuzz) {
      const int32_t prev_seg = s.seg;
      s.seg = (clamped >= 4) ? 1 : 0;
      if (prev_seg == 0 && s.seg == 1) {
        s.params[dsp::slot_param::kFuzzSustain] = 50.0;
        s.params[dsp::slot_param::kFuzzTone] = 50.0;
      }
      if (clamped >= 4 && clamped <= 6 && assets::factory_fuzz_count() > 0) {
        const size_t fi = std::min(static_cast<size_t>(clamped - 4), assets::factory_fuzz_count() - 1);
        if (is_b) dsp_.clear_chain_b_fuzz_nam(s.inst_idx);
        else dsp_.clear_fuzz_nam(s.inst_idx);
        path_map.erase(uid);
        s.asset_idx = static_cast<int32_t>(fi);
        if (is_b) dsp_.load_chain_b_fuzz_embedded(fi, s.inst_idx);
        else dsp_.load_fuzz_embedded(fi, s.inst_idx);
        if (!active_.load(std::memory_order_acquire)) dsp_.commit_pending_assets();
      } else if (clamped < 4) {
        if (is_b) {
          dsp_.clear_chain_b_fuzz_embedded(s.inst_idx);
          dsp_.clear_chain_b_fuzz_nam(s.inst_idx);
        } else {
          dsp_.clear_fuzz_embedded(s.inst_idx);
          dsp_.clear_fuzz_nam(s.inst_idx);
        }
        path_map.erase(uid);
      }
    } else if (s.type == dsp::ModuleType::kPhaser) {
      static constexpr int32_t kPhSeg[5] = {0, 0, 1, 2, 3};
      const size_t pi = static_cast<size_t>(std::clamp(clamped, 0, 4));
      s.seg = kPhSeg[pi];
    }
    mark_rig_modified_locked();
    if (is_b) {
      publish_chain_b_locked();
    } else {
      sync_slot_at_index_into_clap_params_locked(idx, true);
      dsp_.publish_chain_plan(chain_snap_);
      if (!active_.load(std::memory_order_acquire)) dsp_.pull_published_plan_no_xfade();
    }
  }

  void set_slot_seg(int32_t uid, int32_t seg) override {
    std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
    int idx = chain_snap_.find_index_by_uid(uid);
    bool is_b = false;
    if (idx < 0) {
      idx = chain_b_snap_.find_index_by_uid(uid);
      is_b = (idx >= 0);
    }
    if (idx < 0) return;
    auto& snap = is_b ? chain_b_snap_ : chain_snap_;
    auto& path_map = is_b ? slot_b_custom_path_by_uid_ : slot_custom_path_by_uid_;
    auto& s = snap.slots[static_cast<size_t>(idx)];
    const auto& desc = dsp::module_desc(s.type);
    const int32_t clamped = std::clamp(seg, 0, std::max(0, static_cast<int>(desc.seg_count) - 1));
    const int32_t prev_seg = s.seg;
    s.seg = clamped;
    if (s.type == dsp::ModuleType::kOctaver && prev_seg != 2 && clamped == 2) {
      if (std::abs(s.params[dsp::slot_param::kOctaverDry] - 100.0) < 0.01 &&
          std::abs(s.params[dsp::slot_param::kOctaverSub1] - 65.0) < 0.01) {
        s.params[dsp::slot_param::kOctaverDry] = 100.0 * (14.0 / 30.0);
      }
    } else if (s.type == dsp::ModuleType::kComp) {
      s.params[dsp::slot_param::kCompModel] = (clamped == 1) ? 2.0 : 1.0;
    } else if (s.type == dsp::ModuleType::kDrive) {
      if (clamped == 0 && s.mode >= 5) {
        slot_nam_engine_cache_[uid] = {s.mode, s.asset_idx, s.params};
        if (auto it = slot_dsp_engine_cache_.find(uid); it != slot_dsp_engine_cache_.end()) {
          s.mode = std::clamp(it->second.mode, 0, 4);
          s.params = it->second.params;
        } else {
          s.mode = 0;
        }
        if (is_b) dsp_.clear_chain_b_drive_embedded(s.inst_idx);
        else dsp_.clear_drive_embedded(s.inst_idx);
      } else if (clamped == 1 && s.mode < 5) {
        slot_dsp_engine_cache_[uid] = {s.mode, s.asset_idx, s.params};
        int nam_idx = 0;
        if (auto it = slot_nam_engine_cache_.find(uid); it != slot_nam_engine_cache_.end()) {
          s.mode = std::max(5, it->second.mode);
          s.params = it->second.params;
          nam_idx = std::max(0, s.mode - 5);
        } else {
          if (prev_seg == 0) {
            s.params[dsp::slot_param::kDriveAmount] = 50.0;
            s.params[dsp::slot_param::kDriveTone] = 50.0;
          }
          s.mode = 5;
        }
        if (assets::factory_drive_count() > 0) {
          const size_t clamped_nam =
              std::min(static_cast<size_t>(nam_idx), assets::factory_drive_count() - 1u);
          if (is_b) dsp_.load_chain_b_drive_embedded(clamped_nam, s.inst_idx);
          else dsp_.load_drive_embedded(clamped_nam, s.inst_idx);
          if (!active_.load(std::memory_order_acquire)) dsp_.commit_pending_assets();
        }
      }
    } else if (s.type == dsp::ModuleType::kFuzz) {
      if (clamped == 0 && s.mode >= 4) {
        slot_nam_engine_cache_[uid] = {s.mode, s.asset_idx, s.params};
        if (auto it = slot_dsp_engine_cache_.find(uid); it != slot_dsp_engine_cache_.end()) {
          s.mode = std::clamp(it->second.mode, 0, 3);
          s.params = it->second.params;
        } else {
          s.mode = 0;
        }
        if (is_b) {
          dsp_.clear_chain_b_fuzz_embedded(s.inst_idx);
          dsp_.clear_chain_b_fuzz_nam(s.inst_idx);
        } else {
          dsp_.clear_fuzz_embedded(s.inst_idx);
          dsp_.clear_fuzz_nam(s.inst_idx);
        }
        path_map.erase(uid);
      } else if (clamped == 1 && s.mode < 4) {
        slot_dsp_engine_cache_[uid] = {s.mode, s.asset_idx, s.params};
        int fuzz_nam_idx = 0;
        if (auto it = slot_nam_engine_cache_.find(uid); it != slot_nam_engine_cache_.end()) {
          s.mode = std::max(4, it->second.mode);
          s.asset_idx = it->second.asset_idx;
          s.params = it->second.params;
          fuzz_nam_idx = std::max(0, s.asset_idx);
        } else {
          if (prev_seg == 0) {
            s.params[dsp::slot_param::kFuzzSustain] = 50.0;
            s.params[dsp::slot_param::kFuzzTone] = 50.0;
          }
          s.mode = 4;
          s.asset_idx = 0;
        }
        if (assets::factory_fuzz_count() > 0) {
          const size_t clamped_fn =
              std::min(static_cast<size_t>(fuzz_nam_idx), assets::factory_fuzz_count() - 1u);
          if (is_b) dsp_.load_chain_b_fuzz_embedded(clamped_fn, s.inst_idx);
          else dsp_.load_fuzz_embedded(clamped_fn, s.inst_idx);
          if (!active_.load(std::memory_order_acquire)) dsp_.commit_pending_assets();
        }
      }
    }
    mark_rig_modified_locked();
    if (is_b) {
      publish_chain_b_locked();
    } else {
      sync_slot_at_index_into_clap_params_locked(idx, true);
      dsp_.publish_chain_plan(chain_snap_);
      if (!active_.load(std::memory_order_acquire)) dsp_.pull_published_plan_no_xfade();
    }
  }

  void set_slot_toggle(int32_t uid, size_t toggle_idx, bool value) override {
    std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
    int idx = chain_snap_.find_index_by_uid(uid);
    bool is_b = false;
    if (idx < 0) {
      idx = chain_b_snap_.find_index_by_uid(uid);
      is_b = (idx >= 0);
    }
    if (idx < 0 || toggle_idx >= dsp::kMaxSlotToggles) return;
    auto& snap = is_b ? chain_b_snap_ : chain_snap_;
    auto& s = snap.slots[static_cast<size_t>(idx)];
    if (s.toggles[toggle_idx] == value) return;
    s.toggles[toggle_idx] = value;
    if (s.type == dsp::ModuleType::kCab && toggle_idx == 0) {
      if (is_b) {
        dsp_.modular_chain_b().cab().set_align_enabled(value);
        dsp_.modular_chain_b().cab().rebuild_for_align();
      } else {
        dsp_.set_param(kParamCabAlign, value ? 1.0 : 0.0);
        dsp_.cab().rebuild_for_align();
      }
    }
    mark_rig_modified_locked();
    if (is_b) {
      publish_chain_b_locked();
    } else {
      sync_slot_at_index_into_clap_params_locked(idx, true);
      dsp_.publish_chain_plan(chain_snap_);
      if (!active_.load(std::memory_order_acquire)) dsp_.pull_published_plan_no_xfade();
    }
  }

  void reset_slot_defaults(int32_t uid) override {
    std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
    int idx = chain_snap_.find_index_by_uid(uid);
    bool is_b = false;
    if (idx < 0) {
      idx = chain_b_snap_.find_index_by_uid(uid);
      is_b = (idx >= 0);
    }
    if (idx < 0) return;
    auto& snap = is_b ? chain_b_snap_ : chain_snap_;
    auto& path_map = is_b ? slot_b_custom_path_by_uid_ : slot_custom_path_by_uid_;
    const auto old = snap.slots[static_cast<size_t>(idx)];
    // U12: Reset only knobs/toggles/mode to defaults; preserve routing, color, label & loaded assets
    snap.slots[static_cast<size_t>(idx)] =
        dsp::make_default_slot(old.type, old.uid, old.inst_idx, old.enabled);
    snap.slots[static_cast<size_t>(idx)].asset_idx = old.asset_idx;
    snap.slots[static_cast<size_t>(idx)].asset_idx_b = old.asset_idx_b;
    snap.slots[static_cast<size_t>(idx)].shared_bus = old.shared_bus;
    snap.slots[static_cast<size_t>(idx)].color_idx = old.color_idx;
    if (old.type == dsp::ModuleType::kExternalFx && old.inst_idx < dsp::kMaxFxSlots) {
      // Keep plugin loaded, only reset bypass/in/mix/out/phase params
      snap.slots[static_cast<size_t>(idx)].params[dsp::slot_param::kExtFxInputDb] = 0.0;
      snap.slots[static_cast<size_t>(idx)].params[dsp::slot_param::kExtFxMixPct] = 100.0;
      snap.slots[static_cast<size_t>(idx)].params[dsp::slot_param::kExtFxOutputDb] = 0.0;
    }
    (void)path_map;
    mark_rig_modified_locked();
    if (is_b) {
      publish_chain_b_locked();
    } else {
      sync_slot_at_index_into_clap_params_locked(idx, true);
      dsp_.publish_chain_plan(chain_snap_);
      if (!active_.load(std::memory_order_acquire)) dsp_.pull_published_plan_no_xfade();
    }
  }

  void select_drive_preset_for_slot(int32_t uid, size_t preset_idx) override {
    if (preset_idx >= assets::kDrivePresets.size()) return;
    std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
    int idx = chain_snap_.find_index_by_uid(uid);
    bool is_b = false;
    if (idx < 0) {
      idx = chain_b_snap_.find_index_by_uid(uid);
      is_b = (idx >= 0);
    }
    if (idx < 0) return;
    auto& snap = is_b ? chain_b_snap_ : chain_snap_;
    auto& s = snap.slots[static_cast<size_t>(idx)];
    if (s.type != dsp::ModuleType::kDrive) return;
    const auto& p = assets::kDrivePresets[preset_idx];
    s.params[dsp::slot_param::kDriveAmount] = p.drive_pct;
    s.params[dsp::slot_param::kDriveTone] = p.tone_pct;
    s.params[dsp::slot_param::kDriveLevelDb] = p.level_db;
    s.params[dsp::slot_param::kDriveAttack] = static_cast<double>(p.attack);
    s.params[dsp::slot_param::kDriveBrightDb] = p.bright_db;
    s.mode = p.mode;
    s.seg = (p.mode >= 5) ? 1 : 0;
    if (is_b) dsp_.clear_chain_b_drive_nam(s.inst_idx);
    else dsp_.clear_drive_nam(s.inst_idx);
    if (p.mode >= 5 && assets::factory_drive_count() > 0) {
      const size_t di = std::min(static_cast<size_t>(p.mode - 5), assets::factory_drive_count() - 1);
      if (is_b) dsp_.load_chain_b_drive_embedded(di, s.inst_idx);
      else dsp_.load_drive_embedded(di, s.inst_idx);
      if (!active_.load(std::memory_order_acquire)) dsp_.commit_pending_assets();
    } else {
      if (is_b) dsp_.clear_chain_b_drive_embedded(s.inst_idx);
      else dsp_.clear_drive_embedded(s.inst_idx);
    }
    mark_rig_modified_locked();
    if (is_b) {
      publish_chain_b_locked();
    } else {
      if (chain_snap_.find_first_index(dsp::ModuleType::kDrive) == idx) {
        drive_preset_id_ = p.id;
        sync_slot_into_legacy_params_locked(s, true);
        sync_preset_indices_locked();
      refresh_missing_asset_paths_locked();
      }
      dsp_.publish_chain_plan(chain_snap_);
      if (!active_.load(std::memory_order_acquire)) dsp_.pull_published_plan_no_xfade();
    }
  }

  bool delete_user_preset(const std::string& preset_id, std::string& out_error) override {
    std::string deleted_folder;
    std::filesystem::path target_file;
    bool was_active = false;
    if (const auto* target = preset_manager_.find_by_id(preset_id)) {
      deleted_folder = target->folder;
      target_file = target->file_path;
    }
    {
      std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
      was_active = (active_preset_id_ == preset_id);
    }
    // U15 + Q2=1: Route user preset deletion through native OS Trash when available
    bool trashed_via_gui = false;
    if (!target_file.empty() && gui_view_) {
      std::error_code ec;
      if (std::filesystem::exists(target_file, ec)) {
        if (gui_view_->move_file_to_trash(target_file.string())) {
          preset_manager_.rescan();
          trashed_via_gui = true;
        }
      }
    }
    if (!trashed_via_gui && !preset_manager_.delete_user_preset(preset_id, out_error)) {
      return false;
    }
    sync_comm_saved_ids_from_presets();
    midi_map_.clear_preset(preset_id);
    if (was_active) {
      std::string next_id;
      const auto& remaining = preset_manager_.entries();
      if (!deleted_folder.empty()) {
        for (const auto& entry : remaining) {
          if (entry.folder == deleted_folder) {
            next_id = entry.id;
            break;
          }
        }
      }
      if (next_id.empty() && !remaining.empty()) {
        next_id = remaining.front().id;
      }
      if (!next_id.empty()) {
        select_preset_by_id(next_id);
      } else {
        std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
        preset_dirty_.store(true, std::memory_order_relaxed);
        active_preset_id_.clear();
        sync_preset_indices_locked();
      refresh_missing_asset_paths_locked();
      }
    } else {
      std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
      sync_preset_indices_locked();
      refresh_missing_asset_paths_locked();
    }
    preset_rev_.fetch_add(1, std::memory_order_relaxed);
    return true;
  }

  bool create_preset_folder(const std::string& folder_name) override {
    const bool ok = preset_manager_.create_folder(folder_name);
    if (ok) {
      preset_rev_.fetch_add(1, std::memory_order_relaxed);
    }
    return ok;
  }

  bool rename_preset_folder(const std::string& old_name, const std::string& new_name,
                            std::string& out_clean_name, std::string& out_error) override {
    if (!preset_manager_.rename_folder(old_name, new_name, out_clean_name, out_error)) {
      return false;
    }
    midi_map_.remap_folder_prefix(old_name, out_clean_name);
    {
      std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
      const std::string old_prefix = "user:" + old_name + "/";
      if (active_preset_id_.rfind(old_prefix, 0) == 0) {
        active_preset_id_ = "user:" + out_clean_name + "/" + active_preset_id_.substr(old_prefix.size());
        active_preset_folder_ = out_clean_name;
      }
      sync_preset_indices_locked();
      refresh_missing_asset_paths_locked();
    }
    preset_rev_.fetch_add(1, std::memory_order_relaxed);
    return true;
  }

  bool delete_preset_folder(const std::string& folder_name, std::string& out_error) override {
    if (!preset_manager_.is_custom_user_folder(folder_name)) {
      out_error = "Built-in sections cannot be deleted.";
      return false;
    }
    bool was_active_in_folder = false;
    {
      std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
      const std::string prefix = "user:" + folder_name + "/";
      was_active_in_folder = (active_preset_id_.rfind(prefix, 0) == 0);
    }
    if (gui_view_) {
      std::error_code ec;
      const auto dir = preset_manager_.root_dir() / folder_name;
      if (std::filesystem::exists(dir, ec)) {
        if (!gui_view_->move_file_to_trash(dir.string())) {
          out_error = "Could not move section to Trash.";
          return false;
        }
      }
      preset_manager_.cleanup_deleted_folder(folder_name);
    } else {
      if (!preset_manager_.delete_folder(folder_name, out_error)) {
        return false;
      }
    }
    if (was_active_in_folder) {
      const auto& remaining = preset_manager_.entries();
      if (!remaining.empty()) {
        select_preset_by_id(remaining.front().id);
      } else {
        std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
        preset_dirty_.store(true, std::memory_order_relaxed);
        active_preset_id_.clear();
        sync_preset_indices_locked();
      refresh_missing_asset_paths_locked();
      }
    } else {
      std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
      sync_preset_indices_locked();
      refresh_missing_asset_paths_locked();
    }
    preset_rev_.fetch_add(1, std::memory_order_relaxed);
    return true;
  }

  std::vector<std::string> preset_folders() const override {
    return preset_manager_.folders();
  }

  std::vector<std::string> preset_user_folders() const override {
    return preset_manager_.user_folders();
  }

  std::vector<assets::PresetEntry> preset_entries() const override {
    return preset_manager_.entries();
  }

  std::string presets_root_dir() const override {
    return preset_manager_.root_dir().string();
  }

  bool load_custom_file(ui::CustomSlot slot, const std::string& path_str) override {
    return load_custom_file_impl(slot, path_str, /*copy_external_to_lib=*/true);
  }

  bool load_custom_file_in_place(ui::CustomSlot slot, const std::string& path_str) override {
    return load_custom_file_impl(slot, path_str, /*copy_external_to_lib=*/false);
  }

  bool load_custom_file_impl(ui::CustomSlot slot, const std::string& path_str,
                             bool copy_external_to_lib) {
    std::error_code ec;
    const std::filesystem::path p(path_str);
    if (path_str.empty() || !std::filesystem::exists(p, ec)) {
      return false;
    }
    bool loaded = false;
    bool is_b = false;
    std::string stored_path = path_str;
    {
      std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
      is_b = is_dual_enabled_atomic() && (active_edit_chain_ == 1);
      std::string ext_lo = p.extension().string();
      for (char& ch : ext_lo) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
      }
      const bool is_ir = (ext_lo == ".wav");
      auto ensure_stored = [&]() {
        if (!copy_external_to_lib) return;
        if (user_asset_library_.is_t3k_cache_path(p) || user_asset_library_.is_linked_asset_path(p)) {
          return;
        }
        const std::string imp = user_asset_library_.import_user_file(p, is_ir);
        if (!imp.empty()) stored_path = imp;
      };
      if (is_b) {
        switch (slot) {
          case ui::CustomSlot::kCompNam:
            if (dsp_.load_chain_b_comp_nam_file(p)) {
              ensure_stored();
              comp_b_nam_path_ = stored_path;
              if (const int idx = chain_b_snap_.find_first_index(dsp::ModuleType::kComp); idx >= 0) {
                chain_b_snap_.slots[static_cast<size_t>(idx)].enabled = true;
                slot_b_custom_path_by_uid_[chain_b_snap_.slots[static_cast<size_t>(idx)].uid] = stored_path;
              }
              loaded = true;
            }
            break;
          case ui::CustomSlot::kDriveNam:
            if (dsp_.load_chain_b_drive_nam_file(p)) {
              ensure_stored();
              drive_b_nam_path_ = stored_path;
              if (const int idx = chain_b_snap_.find_first_index(dsp::ModuleType::kDrive); idx >= 0) {
                chain_b_snap_.slots[static_cast<size_t>(idx)].enabled = true;
                slot_b_custom_path_by_uid_[chain_b_snap_.slots[static_cast<size_t>(idx)].uid] = stored_path;
              }
              loaded = true;
            }
            break;
          case ui::CustomSlot::kAmpNam:
            if (dsp_.load_chain_b_nam_file(p)) {
              ensure_stored();
              nam_b_model_path_ = stored_path;
              loaded_b_amp_idx_ = SIZE_MAX;
              apply_amp_full_rig_cab_policy_chain_b_locked(assets::detect_nam_includes_cab(p));
              loaded = true;
            }
            break;
          case ui::CustomSlot::kCabAIr:
            if (dsp_.load_chain_b_cab_a_file(p)) {
              ensure_stored();
              cab_b_a_ir_path_ = stored_path;
              loaded_b_cab_a_idx_ = SIZE_MAX;
              loaded = true;
            }
            break;
          case ui::CustomSlot::kCabBIr:
            if (dsp_.load_chain_b_cab_b_file(p)) {
              ensure_stored();
              cab_b_b_ir_path_ = stored_path;
              loaded_b_cab_b_idx_ = SIZE_MAX;
              loaded = true;
            }
            break;
          case ui::CustomSlot::kReverbIr:
            if (dsp_.load_chain_b_reverb_ir_file(p)) {
              ensure_stored();
              reverb_b_ir_path_ = stored_path;
              if (const int idx = chain_b_snap_.find_first_index(dsp::ModuleType::kReverb); idx >= 0) {
                chain_b_snap_.slots[static_cast<size_t>(idx)].seg = 1;
                chain_b_snap_.slots[static_cast<size_t>(idx)].enabled = true;
              }
              loaded = true;
            }
            break;
        }
        if (loaded) {
          if (!active_.load(std::memory_order_acquire)) {
            dsp_.commit_pending_assets();
          }
          mark_rig_modified_locked();
          publish_chain_b_locked();
        }
      } else {
        switch (slot) {
          case ui::CustomSlot::kCompNam:
            if (dsp_.load_comp_nam_file(p)) {
              ensure_stored();
              comp_nam_path_ = stored_path;
              ext_path_active_mask_.fetch_or(kDirtyCompNam, std::memory_order_release);
              loaded = true;
            }
            break;
          case ui::CustomSlot::kDriveNam:
            if (dsp_.load_drive_nam_file(p)) {
              ensure_stored();
              drive_nam_path_ = stored_path;
              ext_path_active_mask_.fetch_or(kDirtyDriveNam, std::memory_order_release);
              loaded = true;
            }
            break;
          case ui::CustomSlot::kAmpNam:
            if (dsp_.load_nam_file(p)) {
              ensure_stored();
              nam_model_path_ = stored_path;
              loaded_amp_idx_ = SIZE_MAX;
              ext_path_active_mask_.fetch_or(kDirtyAmp, std::memory_order_release);
              apply_amp_full_rig_cab_policy_locked(assets::detect_nam_includes_cab(p));
              dsp_.reset_input_coach();
              loaded = true;
            }
            break;
          case ui::CustomSlot::kCabAIr:
            if (dsp_.load_cab_a_file(p)) {
              ensure_stored();
              cab_a_ir_path_ = stored_path;
              loaded_cab_a_idx_ = SIZE_MAX;
              ext_path_active_mask_.fetch_or(kDirtyCabA, std::memory_order_release);
              loaded = true;
            }
            break;
          case ui::CustomSlot::kCabBIr:
            if (dsp_.load_cab_b_file(p)) {
              ensure_stored();
              cab_b_ir_path_ = stored_path;
              loaded_cab_b_idx_ = SIZE_MAX;
              ext_path_active_mask_.fetch_or(kDirtyCabB, std::memory_order_release);
              loaded = true;
            }
            break;
          case ui::CustomSlot::kReverbIr:
            if (dsp_.load_reverb_ir_file(p)) {
              ensure_stored();
              reverb_ir_path_ = stored_path;
              ext_path_active_mask_.fetch_or(kDirtyReverbIr, std::memory_order_release);
              loaded = true;
            }
            break;
        }
        if (loaded && !active_.load(std::memory_order_acquire)) {
          dsp_.commit_pending_assets();
        }
      }
    }
    if (loaded && !is_b) {
      if (slot == ui::CustomSlot::kCompNam) {
        std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
        if (const int idx = chain_snap_.find_first_index(dsp::ModuleType::kComp); idx >= 0) {
          slot_custom_path_by_uid_[chain_snap_.slots[static_cast<size_t>(idx)].uid] = stored_path;
        }
      } else if (slot == ui::CustomSlot::kDriveNam) {
        std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
        if (const int idx = chain_snap_.find_first_index(dsp::ModuleType::kDrive); idx >= 0) {
          slot_custom_path_by_uid_[chain_snap_.slots[static_cast<size_t>(idx)].uid] = stored_path;
        }
      }
      preset_dirty_.store(true, std::memory_order_relaxed);
      if (slot == ui::CustomSlot::kReverbIr) {
        {
          std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
          if (const int idx = chain_snap_.find_first_index(dsp::ModuleType::kReverb); idx >= 0) {
            auto& rs = chain_snap_.slots[static_cast<size_t>(idx)];
            rs.seg = 1;
            rs.enabled = true;
            dsp_.publish_chain_plan(chain_snap_);
            if (!active_.load(std::memory_order_acquire)) dsp_.pull_published_plan_no_xfade();
          }
        }
        set_param_from_ui(kParamReverbEnable, 1.0);
      } else if (slot == ui::CustomSlot::kCompNam) {
        set_param_from_ui(kParamCompEnable, 1.0);
      } else if (slot == ui::CustomSlot::kDriveNam) {
        set_param_from_ui(kParamDriveEnable, 1.0);
      }
    }
    return loaded;
  }

  // v0.8 Extensions
  void load_new_blank_rig() override {
    clear_community_audition_state();
    auto set_unless_locked = [&](clap_id pid, double v) {
      if (!is_param_locked(pid)) {
        set_param_atomic(pid, v);
      }
    };
    const int amp_i = std::max(0, assets::find_factory_amp_by_id("clean_02"));
    const int cab_i =
        std::max(0, assets::find_factory_ir_by_id("ir_39_rt_mixready_clean_open_studio"));

    set_unless_locked(kParamBypass, 0.0);
    set_unless_locked(kParamInputGainDb, 0.0);
    set_unless_locked(kParamOutGainDb, 0.0);
    set_unless_locked(kParamTransposeSt, 0.0);
    set_unless_locked(kParamGateEnable, 1.0);
    set_unless_locked(kParamGateThresholdDb, -79.0);
    set_unless_locked(kParamGateReleaseMs, 55.0);
    set_unless_locked(kParamGateRangeDb, -85.0);
    set_unless_locked(kParamGateResponse, 0.0);

    set_param_atomic(kParamCompEnable, 0.0);
    set_param_atomic(kParamDriveEnable, 0.0);
    set_param_atomic(kParamAmpEnable, 1.0);
    set_param_atomic(kParamAmpGain, 50.0);
    set_param_atomic(kParamAmpBass, 5.0);
    set_param_atomic(kParamAmpMid, 5.0);
    set_param_atomic(kParamAmpTreble, 5.0);
    set_param_atomic(kParamAmpTight, 0.0);
    set_param_atomic(kParamAmpPresence, 5.0);
    set_param_atomic(kParamAmpMasterDb, 0.0);
    set_param_atomic(kParamAmpModel, static_cast<double>(amp_i));

    set_param_atomic(kParamCabEnable, 1.0);
    set_param_atomic(kParamCabBlend, 35.0);
    set_param_atomic(kParamCabLowCutHz, 20.0);
    set_param_atomic(kParamCabHiCutHz, 20000.0);
    set_param_atomic(kParamCabRoom, 0.0);
    set_param_atomic(kParamCabPhaseB, 0.0);
    set_param_atomic(kParamCabAIr, static_cast<double>(cab_i));
    set_param_atomic(kParamCabBIr, static_cast<double>(cab_i));
    set_param_atomic(kParamCabAlign, 1.0);

    set_param_atomic(kParamEqEnable, 0.0);
    for (size_t b = 0; b < 6; ++b) {
      set_param_atomic(kParamEqBand0 + static_cast<clap_id>(b), 0.0);
    }
    set_param_atomic(kParamDelayEnable, 0.0);
    set_param_atomic(kParamReverbEnable, 0.0);
    set_param_atomic(kParamDualEnable, 0.0);
    set_param_atomic(kParamDualSplitMode, 0.0);
    set_param_atomic(kParamMixALevelDb, 0.0);
    set_param_atomic(kParamMixAPan, -100.0);
    set_param_atomic(kParamMixADelayMs, 0.0);
    set_param_atomic(kParamMixAPhase, 0.0);
    set_param_atomic(kParamMixAMute, 0.0);
    set_param_atomic(kParamMixASolo, 0.0);
    set_param_atomic(kParamMixBLevelDb, 0.0);
    set_param_atomic(kParamMixBPan, 100.0);
    set_param_atomic(kParamMixBDelayMs, 0.0);
    set_param_atomic(kParamMixBPhase, 0.0);
    set_param_atomic(kParamMixBMute, 0.0);
    set_param_atomic(kParamMixBSolo, 0.0);
    set_param_atomic(kParamMixFaderLink, 0.0);
    set_param_atomic(kParamMixMonoCheck, 0.0);
    set_param_atomic(kParamMixBlend, 50.0);

    {
      std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
      reset_chain_b_to_single_locked();
      reset_ab_state_locked();
      all_fx_temp_bypass_ = false;
      active_preset_id_ = "blank";
      active_preset_name_ = "Init Clean Rig";
      active_preset_folder_ = "Clean";
      active_preset_tag_ = "blank";
      drive_preset_id_.clear();
      cab_preset_id_.clear();
      delay_preset_id_.clear();
      reverb_preset_id_.clear();
      comp_nam_path_.clear();
      drive_nam_path_.clear();
      nam_model_path_.clear();
      amp_is_full_rig_ = false;
      cab_auto_bypassed_for_full_rig_.store(false, std::memory_order_relaxed);
      cab_a_ir_path_.clear();
      cab_b_ir_path_.clear();
      reverb_ir_path_.clear();
      slot_custom_path_by_uid_.clear();
      slot_custom_label_by_uid_.clear();
      slot_b_custom_label_by_uid_.clear();
      ext_path_active_mask_.store(0, std::memory_order_release);
      asset_dirty_mask_.store(0, std::memory_order_release);

      dsp_.clear_comp_nam();
      dsp_.clear_drive_nam();
      dsp_.clear_reverb_ir();
      for (size_t i = 0; i < dsp::kMaxFxSlots; ++i) {
        dsp_.clear_fuzz_nam(i);
        dsp_.clear_fuzz_embedded(i);
        dsp_.clear_nam_pedal(i);
        if (auto* ef = dsp_.modular_chain().ext_fx_slot(i)) {
          ef->clear_backend();
        }
        extfx_meta_[i] = extfx::ExternalSlotMeta{};
        if (auto* efb = dsp_.modular_chain_b().ext_fx_slot(i)) {
          efb->clear_backend();
        }
        extfx_meta_b_[i] = extfx::ExternalSlotMeta{};
      }
      close_all_extfx_windows_locked();
      if (dsp_.load_nam_embedded(static_cast<size_t>(amp_i))) {
        loaded_amp_idx_ = static_cast<size_t>(amp_i);
      }
      if (dsp_.load_cab_a_embedded(static_cast<size_t>(cab_i))) {
        loaded_cab_a_idx_ = static_cast<size_t>(cab_i);
      }
      if (dsp_.load_cab_b_embedded(static_cast<size_t>(cab_i))) {
        loaded_cab_b_idx_ = static_cast<size_t>(cab_i);
      }

      dsp::ModularChainSnapshot blank{};
      auto amp = dsp::make_default_slot(dsp::ModuleType::kAmp, 1, 0, true);
      amp.asset_idx = static_cast<int32_t>(amp_i);
      auto cab = dsp::make_default_slot(dsp::ModuleType::kCab, 2, 0, true);
      cab.asset_idx = static_cast<int32_t>(cab_i);
      cab.asset_idx_b = static_cast<int32_t>(cab_i);
      cab.toggles[2] = false;  // Single IR by default
      blank.slots[0] = amp;
      blank.slots[1] = cab;
      blank.count = 2;
      blank.next_uid = 3;
      chain_snap_ = blank;
      sync_preset_indices_locked();
      refresh_missing_asset_paths_locked();
      dsp_.publish_chain_plan(chain_snap_);
    }

    active_master_idx_.store(-1, std::memory_order_relaxed);
    preset_dirty_.store(false, std::memory_order_relaxed);
    pending_snap_.store(true, std::memory_order_release);
    first_block_.store(true, std::memory_order_release);
    if (!active_.load(std::memory_order_acquire)) {
      dsp_.pull_published_plan_no_xfade();
      dsp_.commit_pending_assets();
      sync_all_params_to_dsp(true);
      dsp_.reset();
      pending_snap_.store(false, std::memory_order_release);
    }
    if (host_params_ && host_params_->rescan) {
      host_params_->rescan(host_, CLAP_PARAM_RESCAN_VALUES);
    }
  }

  void rescan_user_assets() override {
    bool presets_changed = false;
    {
      std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
      user_asset_library_.rescan();
      const auto prev_folders = preset_manager_.folders();
      const auto& prev_entries = preset_manager_.entries();
      std::vector<std::pair<std::string, std::string>> prev_ids;
      prev_ids.reserve(prev_entries.size());
      for (const auto& e : prev_entries) {
        prev_ids.emplace_back(e.id, e.name);
      }
      preset_manager_.rescan();
      const auto& next_folders = preset_manager_.folders();
      const auto& next_entries = preset_manager_.entries();
      if (next_folders != prev_folders || next_entries.size() != prev_ids.size()) {
        presets_changed = true;
      } else {
        for (size_t i = 0; i < next_entries.size(); ++i) {
          if (next_entries[i].id != prev_ids[i].first ||
              next_entries[i].name != prev_ids[i].second) {
            presets_changed = true;
            break;
          }
        }
      }
      if (presets_changed) {
        sync_preset_indices_locked();
        sync_comm_saved_ids_from_presets();
      refresh_missing_asset_paths_locked();
      }
    }
    if (presets_changed) {
      preset_rev_.fetch_add(1, std::memory_order_relaxed);
    }
  }

  std::vector<assets::UserAssetEntry> user_nams() const override {
    return user_asset_library_.user_nams();
  }

  std::vector<assets::UserAssetEntry> user_irs() const override {
    return user_asset_library_.user_irs();
  }

  bool set_slot_custom_nam(int32_t uid, const std::string& path) override {
    std::error_code ec;
    const std::filesystem::path p(path);
    if (path.empty() || !std::filesystem::exists(p, ec)) {
      return false;
    }
    std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
    int idx = chain_snap_.find_index_by_uid(uid);
    bool is_b = false;
    if (idx < 0) {
      idx = chain_b_snap_.find_index_by_uid(uid);
      is_b = (idx >= 0);
    }
    if (idx < 0) return false;
    auto& snap = is_b ? chain_b_snap_ : chain_snap_;
    auto& path_map = is_b ? slot_b_custom_path_by_uid_ : slot_custom_path_by_uid_;
    auto& s = snap.slots[static_cast<size_t>(idx)];
    const bool ok = is_b ? load_slot_b_custom_nam_internal_locked(s.type, s.inst_idx, path)
                         : load_slot_custom_nam_internal_locked(s.type, s.inst_idx, path);
    if (!ok) {
      return false;
    }
    std::string stored_path = path;
    if (!user_asset_library_.is_t3k_cache_path(p) && !user_asset_library_.is_linked_asset_path(p)) {
      const std::string imp = user_asset_library_.import_user_file(p, false);
      if (!imp.empty()) stored_path = imp;
    }
    path_map[uid] = stored_path;
    if (s.type == dsp::ModuleType::kDrive) {
      const int32_t prev_seg = s.seg;
      s.seg = 1;
      if (prev_seg == 0) {
        s.params[dsp::slot_param::kDriveAmount] = 50.0;
        s.params[dsp::slot_param::kDriveTone] = 50.0;
      }
      if (is_b) {
        drive_b_nam_path_ = stored_path;
      } else {
        drive_nam_path_ = stored_path;
        ext_path_active_mask_.fetch_or(kDirtyDriveNam, std::memory_order_release);
      }
    } else if (s.type == dsp::ModuleType::kComp) {
      if (is_b) {
        comp_b_nam_path_ = stored_path;
      } else {
        comp_nam_path_ = stored_path;
        ext_path_active_mask_.fetch_or(kDirtyCompNam, std::memory_order_release);
      }
    } else if (s.type == dsp::ModuleType::kFuzz) {
      const int32_t prev_seg = s.seg;
      s.seg = 1;
      if (prev_seg == 0) {
        s.params[dsp::slot_param::kFuzzSustain] = 50.0;
        s.params[dsp::slot_param::kFuzzTone] = 50.0;
      }
      s.mode = 7;
    }
    s.enabled = true;
    if (!active_.load(std::memory_order_acquire)) {
      dsp_.commit_pending_assets();
    }
    preset_dirty_.store(true, std::memory_order_relaxed);
    if (is_b) {
      publish_chain_b_locked();
    } else {
      dsp_.publish_chain_plan(chain_snap_);
      if (!active_.load(std::memory_order_acquire)) dsp_.pull_published_plan_no_xfade();
    }
    return true;
  }

  bool toggle_asset_favorite(const std::string& key) override {
    std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
    std::string effective_key = key;
    if (key.rfind("user:", 0) == 0) {
      const std::string raw_path = key.substr(5);
      if (!user_asset_library_.is_favorite(key) &&
          user_asset_library_.is_t3k_cache_path(std::filesystem::path(raw_path))) {
        const std::string promoted = user_asset_library_.promote_t3k_cache_file(raw_path);
        if (!promoted.empty() && promoted != raw_path) {
          replace_loaded_asset_path_locked(raw_path, promoted);
          effective_key = "user:" + promoted;
        }
      }
    }
    return user_asset_library_.toggle_favorite(effective_key);
  }

  bool request_import_folder(bool is_ir) override {
    if (!gui_view_) return false;
    std::string chosen_dir;
    const std::string title = is_ir ? "Import IR Folder" : "Import NAM Folder";
    if (!gui_view_->open_directory_dialog(title, chosen_dir) || chosen_dir.empty()) {
      return false;
    }
    return import_folder_path(chosen_dir, is_ir) > 0;
  }

  int import_folder_path(const std::string& dir, bool is_ir) override {
    if (dir.empty()) return 0;
    (void)is_ir;
    int n_nams = 0;
    int n_irs = 0;
    std::vector<std::string> imported;
    {
      std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
      imported = user_asset_library_.import_user_files({std::filesystem::path(dir)}, n_nams, n_irs);
    }
    if (!imported.empty()) request_ui_redraw();
    return static_cast<int>(imported.size());
  }

  bool request_add_linked_folder(bool is_ir) override {
    if (!gui_view_) return false;
    std::string chosen_dir;
    const std::string title = is_ir ? "Link IR Folder" : "Link NAM Folder";
    if (!gui_view_->open_directory_dialog(title, chosen_dir) || chosen_dir.empty()) {
      return false;
    }
    return add_linked_folder_path(chosen_dir, is_ir);
  }

  bool add_linked_folder_path(const std::string& dir, bool is_ir) override {
    if (dir.empty()) return false;
    std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
    const bool ok = user_asset_library_.add_linked_folder(std::filesystem::path(dir), is_ir);
    if (ok) request_ui_redraw();
    return ok;
  }

  bool remove_linked_folder(const std::string& dir, bool is_ir) override {
    if (dir.empty()) return false;
    std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
    const bool ok = user_asset_library_.remove_linked_folder(std::filesystem::path(dir), is_ir);
    if (ok) request_ui_redraw();
    return ok;
  }

  bool create_user_asset_folder(const std::string& parent_dir, const std::string& name,
                                bool is_ir, std::string& out_error) override {
    std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
    std::string created;
    const bool ok = user_asset_library_.create_folder(
        parent_dir.empty() ? std::filesystem::path() : std::filesystem::path(parent_dir),
        name, is_ir, created, out_error);
    if (ok) request_ui_redraw();
    return ok;
  }

  bool rename_user_asset_folder(const std::string& folder_path, const std::string& new_name,
                                std::string& out_error) override {
    std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
    std::string new_path;
    if (!user_asset_library_.rename_folder(std::filesystem::path(folder_path), new_name,
                                           new_path, out_error)) {
      return false;
    }
    replace_loaded_asset_prefix_locked(folder_path, new_path);
    request_ui_redraw();
    return true;
  }

  int move_user_assets_to_folder(const std::vector<std::string>& paths,
                                 const std::string& target_dir) override {
    std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
    std::vector<std::pair<std::string, std::string>> moved;
    const int cnt = user_asset_library_.move_assets_to_folder(
        paths, std::filesystem::path(target_dir), moved);
    for (const auto& [old_p, new_p] : moved) {
      replace_loaded_asset_path_locked(old_p, new_p);
    }
    if (cnt > 0) request_ui_redraw();
    return cnt;
  }

  int trash_user_assets_batch(const std::vector<std::string>& paths) override {
    if (paths.empty()) return 0;
    std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
    std::vector<std::string> trashed;
    for (const auto& path : paths) {
      if (path.empty()) continue;
      const std::filesystem::path p(path);
      if (!user_asset_library_.is_user_asset_path(p)) continue;
      bool removed = false;
      if (gui_view_) {
        removed = gui_view_->move_file_to_trash(path);
      } else {
        std::error_code ec;
        removed = std::filesystem::remove(p, ec);
      }
      if (removed) {
        trashed.push_back(path);
      }
    }
    if (trashed.empty()) return 0;
    user_asset_library_.cleanup_trashed_assets_batch(trashed);
    for (const auto& path : trashed) {
      if (nam_model_path_ == path) clear_custom_file(ui::CustomSlot::kAmpNam);
      if (cab_a_ir_path_ == path) clear_custom_file(ui::CustomSlot::kCabAIr);
      if (cab_b_ir_path_ == path) clear_custom_file(ui::CustomSlot::kCabBIr);
      if (comp_nam_path_ == path) clear_custom_file(ui::CustomSlot::kCompNam);
      if (drive_nam_path_ == path) clear_custom_file(ui::CustomSlot::kDriveNam);
      if (reverb_ir_path_ == path) clear_custom_file(ui::CustomSlot::kReverbIr);
      std::vector<int32_t> clear_uids;
      for (const auto& kv : slot_custom_path_by_uid_) {
        if (kv.second == path) clear_uids.push_back(kv.first);
      }
      for (int32_t uid : clear_uids) clear_slot_custom_nam(uid);
    }
    request_ui_redraw();
    return static_cast<int>(trashed.size());
  }

  bool trash_user_asset_folder(const std::string& folder_path, std::string& out_error) override {
    out_error.clear();
    if (folder_path.empty()) {
      out_error = "Invalid folder path";
      return false;
    }
    std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
    const std::filesystem::path p(folder_path);
    if (!user_asset_library_.is_user_asset_path(p) ||
        p == user_asset_library_.irs_dir() || p == user_asset_library_.nams_dir() ||
        p == user_asset_library_.tone3000_dir()) {
      out_error = "Only user subfolders can be moved to Trash";
      return false;
    }
    bool removed = false;
    if (gui_view_) {
      removed = gui_view_->move_file_to_trash(folder_path);
    } else {
      std::error_code ec;
      removed = std::filesystem::remove_all(p, ec) > 0;
    }
    if (!removed) {
      out_error = "Could not move folder to Trash";
      return false;
    }
    user_asset_library_.rescan();
    request_ui_redraw();
    return true;
  }

  int clean_unstarred_t3k_to_cache() override {
    std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
    auto prot = collect_protected_t3k_paths_locked();
    // Also protect any TONE3000 asset referenced inside saved user presets
    std::error_code ec;
    const std::filesystem::path proot(presets_root_dir());
    if (std::filesystem::exists(proot, ec) && std::filesystem::is_directory(proot, ec)) {
      const std::string t3k_marker = user_asset_library_.tone3000_dir().string();
      for (const auto& de : std::filesystem::recursive_directory_iterator(
               proot, std::filesystem::directory_options::skip_permission_denied, ec)) {
        if (ec || !de.is_regular_file(ec)) continue;
        if (de.path().extension() != ".json") continue;
        std::ifstream ifs(de.path(), std::ios::binary);
        if (!ifs) continue;
        const std::string txt((std::istreambuf_iterator<char>(ifs)),
                              std::istreambuf_iterator<char>());
        if (txt.find("TONE3000") == std::string::npos) continue;
        const auto pj = nlohmann::json::parse(txt, nullptr, false);
        if (!pj.is_object()) continue;
        std::function<void(const nlohmann::json&)> walk = [&](const nlohmann::json& node) {
          if (node.is_string()) {
            const std::string s = node.get<std::string>();
            if (s.find("TONE3000") != std::string::npos) prot.push_back(s);
          } else if (node.is_array()) {
            for (const auto& el : node) walk(el);
          } else if (node.is_object()) {
            for (auto it = node.begin(); it != node.end(); ++it) walk(it.value());
          }
        };
        walk(pj);
      }
      (void)t3k_marker;
    }
    const int moved = user_asset_library_.clean_unstarred_t3k_to_cache(prot);
    if (moved > 0) request_ui_redraw();
    return moved;
  }

  void replace_loaded_asset_path_locked(const std::string& old_path, const std::string& new_path) {
    auto upd = [&](std::string& slot_path) {
      if (slot_path == old_path) slot_path = new_path;
    };
    upd(nam_model_path_);
    upd(cab_a_ir_path_);
    upd(cab_b_ir_path_);
    upd(comp_nam_path_);
    upd(drive_nam_path_);
    upd(reverb_ir_path_);
    upd(nam_b_model_path_);
    upd(cab_b_a_ir_path_);
    upd(cab_b_b_ir_path_);
    upd(comp_b_nam_path_);
    upd(drive_b_nam_path_);
    upd(reverb_b_ir_path_);
    for (auto& kv : slot_custom_path_by_uid_) upd(kv.second);
    for (auto& kv : slot_b_custom_path_by_uid_) upd(kv.second);
    for (auto& sc : scenes_) {
      for (auto& ss : sc.slots) upd(ss.custom_path);
      for (auto& ss : sc.slots_b) upd(ss.custom_path);
    }
    refresh_missing_asset_paths_locked();
  }

  void replace_loaded_asset_prefix_locked(const std::string& old_dir, const std::string& new_dir) {
    auto upd = [&](std::string& p) {
      if (p.rfind(old_dir, 0) == 0 &&
          (p.size() == old_dir.size() || p[old_dir.size()] == '/' || p[old_dir.size()] == '\\')) {
        p = new_dir + p.substr(old_dir.size());
      }
    };
    upd(nam_model_path_);
    upd(cab_a_ir_path_);
    upd(cab_b_ir_path_);
    upd(comp_nam_path_);
    upd(drive_nam_path_);
    upd(reverb_ir_path_);
    upd(nam_b_model_path_);
    upd(cab_b_a_ir_path_);
    upd(cab_b_b_ir_path_);
    upd(comp_b_nam_path_);
    upd(drive_b_nam_path_);
    upd(reverb_b_ir_path_);
    for (auto& kv : slot_custom_path_by_uid_) upd(kv.second);
    for (auto& kv : slot_b_custom_path_by_uid_) upd(kv.second);
    for (auto& sc : scenes_) {
      for (auto& ss : sc.slots) upd(ss.custom_path);
      for (auto& ss : sc.slots_b) upd(ss.custom_path);
    }
    refresh_missing_asset_paths_locked();
  }

  std::vector<std::string> collect_protected_t3k_paths_locked() const {
    std::vector<std::string> out;
    auto add = [&](const std::string& p) {
      if (!p.empty()) out.push_back(p);
    };
    add(nam_model_path_);
    add(cab_a_ir_path_);
    add(cab_b_ir_path_);
    add(comp_nam_path_);
    add(drive_nam_path_);
    add(reverb_ir_path_);
    add(nam_b_model_path_);
    add(cab_b_a_ir_path_);
    add(cab_b_b_ir_path_);
    add(comp_b_nam_path_);
    add(drive_b_nam_path_);
    add(reverb_b_ir_path_);
    for (const auto& kv : slot_custom_path_by_uid_) add(kv.second);
    for (const auto& kv : slot_b_custom_path_by_uid_) add(kv.second);
    for (const auto& sc : scenes_) {
      for (const auto& ss : sc.slots) add(ss.custom_path);
      for (const auto& ss : sc.slots_b) add(ss.custom_path);
    }
    return out;
  }

  void promote_active_t3k_cache_paths_locked() {
    const auto active = collect_protected_t3k_paths_locked();
    for (const auto& p : active) {
      if (user_asset_library_.is_t3k_cache_path(std::filesystem::path(p))) {
        const std::string promoted = user_asset_library_.promote_t3k_cache_file(p);
        if (!promoted.empty() && promoted != p) {
          replace_loaded_asset_path_locked(p, promoted);
        }
      }
    }
  }

  void set_ui_zoom(float zoom) override { set_ui_zoom(zoom, true); }

  void set_ui_zoom(float zoom, bool persist) override {
    const float clamped = std::clamp(zoom, ui::kUiZoomMin, ui::kUiZoomMax);
    const bool zoom_changed =
        (std::abs(ui_zoom_.load(std::memory_order_relaxed) - clamped) >= 0.002f);
    if (zoom_changed) {
      ui_zoom_.store(clamped, std::memory_order_relaxed);
      if (persist) {
        save_ui_prefs();
        ui_zoom_prefs_dirty_ = false;
      } else {
        ui_zoom_prefs_dirty_ = true;
      }
      if (gui_view_) {
#if defined(__APPLE__) || defined(_WIN32) || defined(__linux__)
        gui_view_->set_scale(gui_dpi_scale() * static_cast<double>(clamped));
#endif
        gui_view_->request_redraw();
      }
    } else if (persist && ui_zoom_prefs_dirty_) {
      save_ui_prefs();
      ui_zoom_prefs_dirty_ = false;
    }

    // If the window was shrunk below the auto-fit threshold for this scale, expand it just enough
    // so selecting 100% (or any scale) immediately achieves the true requested UI scale.
    const uint32_t min_w_for_scale = static_cast<uint32_t>(std::ceil(
        static_cast<double>(ui::kMinViewportW) * static_cast<double>(clamped)));
    const uint32_t min_h_for_scale = static_cast<uint32_t>(std::ceil(
        static_cast<double>(ui::kMinViewportH) * static_cast<double>(clamped)));
    const uint32_t cur_w = window_w_.load(std::memory_order_relaxed);
    const uint32_t cur_h = window_h_.load(std::memory_order_relaxed);
    if (cur_w < min_w_for_scale || cur_h < min_h_for_scale) {
      request_window_size(std::max(cur_w, min_w_for_scale), std::max(cur_h, min_h_for_scale),
                          persist);
    }
  }

  void sync_ui_zoom_from_view(float zoom) override {
    const float clamped = std::clamp(zoom, ui::kUiZoomMin, ui::kUiZoomMax);
    if (std::abs(ui_zoom_.load(std::memory_order_relaxed) - clamped) >= 0.002f) {
      ui_zoom_.store(clamped, std::memory_order_relaxed);
      ui_zoom_prefs_dirty_ = true;
    }
  }

  void request_window_size(uint32_t w_pt, uint32_t h_pt, bool persist) override {
    const uint32_t cw = std::clamp(w_pt, ui::kMinWindowW, ui::kMaxWindowW);
    const uint32_t ch = std::clamp(h_pt, ui::kMinWindowH, ui::kMaxWindowH);
    const uint32_t cur_w = window_w_.load(std::memory_order_relaxed);
    const uint32_t cur_h = window_h_.load(std::memory_order_relaxed);
    if (cw == cur_w && ch == cur_h) {
      if (persist && ui_zoom_prefs_dirty_) {
        save_ui_prefs();
        ui_zoom_prefs_dirty_ = false;
      }
      return;
    }
    const double dpi = gui_dpi_scale();
    const uint32_t host_w = static_cast<uint32_t>(std::lround(static_cast<double>(cw) * dpi));
    const uint32_t host_h = static_cast<uint32_t>(std::lround(static_cast<double>(ch) * dpi));
    if (gui_view_) {
      if (standalone_resize_cb_) {
        gui_set_size_called_ = false;
        standalone_resize_cb_(standalone_resize_ctx_, host_w, host_h);
        if (!gui_set_size_called_) {
          window_w_.store(cw, std::memory_order_relaxed);
          window_h_.store(ch, std::memory_order_relaxed);
          gui_view_->set_size(host_w, host_h);
        }
        if (persist) {
          save_ui_prefs();
          ui_zoom_prefs_dirty_ = false;
        } else {
          ui_zoom_prefs_dirty_ = true;
        }
        gui_view_->request_redraw();
        return;
      }
      if (host_gui_ && host_gui_->request_resize) {
        gui_set_size_called_ = false;
        // Keep window_w_/window_h_ at old size while request_resize runs so VST3 hosts (REAPER)
        // observe the size delta in IPlugView::getSize().
        const bool ok = host_gui_->request_resize(host_, host_w, host_h);
        if (ok) {
          if (persist && ui_zoom_prefs_dirty_) {
            save_ui_prefs();
            ui_zoom_prefs_dirty_ = false;
          }
          if (gui_set_size_called_) {
            gui_view_->request_redraw();
          }
        }
        return;
      }
      window_w_.store(cw, std::memory_order_relaxed);
      window_h_.store(ch, std::memory_order_relaxed);
      if (persist) {
        save_ui_prefs();
        ui_zoom_prefs_dirty_ = false;
      } else {
        ui_zoom_prefs_dirty_ = true;
      }
      gui_view_->set_size(host_w, host_h);
      gui_view_->request_redraw();
      return;
    }
    window_w_.store(cw, std::memory_order_relaxed);
    window_h_.store(ch, std::memory_order_relaxed);
    if (persist) {
      save_ui_prefs();
      ui_zoom_prefs_dirty_ = false;
    } else {
      ui_zoom_prefs_dirty_ = true;
    }
  }

  void sync_window_size_from_view(uint32_t w_pt, uint32_t h_pt) override {
    const uint32_t cw = std::clamp(w_pt, ui::kMinWindowW, ui::kMaxWindowW);
    const uint32_t ch = std::clamp(h_pt, ui::kMinWindowH, ui::kMaxWindowH);
    if (window_w_.load(std::memory_order_relaxed) != cw ||
        window_h_.load(std::memory_order_relaxed) != ch) {
      window_w_.store(cw, std::memory_order_relaxed);
      window_h_.store(ch, std::memory_order_relaxed);
      ui_zoom_prefs_dirty_ = true;
    }
  }

  void reset_window_size() override {
    const double z = std::clamp(static_cast<double>(ui_zoom_.load(std::memory_order_relaxed)),
                                static_cast<double>(ui::kUiZoomMin), static_cast<double>(ui::kUiZoomMax));
    const uint32_t def_w = static_cast<uint32_t>(std::lround(static_cast<double>(ui::kWinWidth) * z));
    const uint32_t def_h = static_cast<uint32_t>(std::lround(static_cast<double>(ui::kWinHeight) * z));
    request_window_size(def_w, def_h, true);
  }

  void set_sidebar_open(bool open) override {
    if (sidebar_open_.exchange(open, std::memory_order_relaxed) != open) {
      save_ui_prefs();
    }
  }
  void set_mouse_wheel_knobs(bool enabled) override {
    if (mouse_wheel_knobs_.exchange(enabled, std::memory_order_relaxed) != enabled) {
      save_ui_prefs();
    }
  }

  void set_sidebar_width(float width_px) override {
    const float clamped =
        std::clamp(std::round(width_px), ui::kSidebarMinW, ui::kT3kSidebarMaxW);
    if (std::abs(sidebar_width_px_.exchange(clamped, std::memory_order_relaxed) - clamped) > 0.1f) {
      save_ui_prefs();
    }
  }

  void set_t3k_sidebar_width(float width_px) override {
    const float clamped =
        std::clamp(std::round(width_px), ui::kSidebarMinW, ui::kT3kSidebarMaxW);
    if (std::abs(t3k_sidebar_width_px_.exchange(clamped, std::memory_order_relaxed) - clamped) > 0.1f) {
      save_ui_prefs();
    }
  }

  void set_t3k_exp_grid_cols(int cols) override {
    const int clamped = std::clamp(cols, 2, 8);
    if (t3k_exp_grid_cols_.exchange(clamped, std::memory_order_relaxed) != clamped) {
      save_ui_prefs();
    }
  }

  void set_t3k_sb_grid_cols(int cols) override {
    const int clamped = std::clamp(cols, 1, 8);
    if (t3k_sb_grid_cols_.exchange(clamped, std::memory_order_relaxed) != clamped) {
      save_ui_prefs();
    }
  }

  void set_t3k_list_density(int density) override {
    const int clamped = std::clamp(density, 0, 3);
    if (t3k_list_density_.exchange(clamped, std::memory_order_relaxed) != clamped) {
      save_ui_prefs();
    }
  }

  void set_rail_height_offset(float offset_px) override {
    const float clamped = std::clamp(std::round(offset_px), -24.0f, 28.0f);
    if (std::abs(rail_height_offset_.exchange(clamped, std::memory_order_relaxed) - clamped) >
        0.01f) {
      save_ui_prefs();
    }
  }

  void set_looper_open(bool open) override {
    looper_open_.store(open, std::memory_order_relaxed);
    if (gui_view_) gui_view_->request_redraw();
  }

  void set_looper_height(float height_px) override {
    const float clamped =
        std::clamp(std::round(height_px), ui::kLooperMinH, ui::kLooperMaxH);
    if (std::abs(looper_height_px_.exchange(clamped, std::memory_order_relaxed) - clamped) > 0.1f) {
      save_ui_prefs();
    }
  }

  void sync_looper_preset_metadata() {
    std::string pid, pname, ptag;
    {
      std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
      pid = active_preset_id_;
      pname = active_preset_name_;
      ptag = active_preset_tag_;
    }
    looper_.set_current_preset_metadata(pid.c_str(), pname.c_str(), ptag.c_str());
  }

  void looper_toggle_record() override {
    sync_looper_preset_metadata();
    looper_.toggle_record();
    if (gui_view_) gui_view_->request_redraw();
  }

  void looper_toggle_play() override {
    looper_.toggle_play();
    if (gui_view_) gui_view_->request_redraw();
  }

  void looper_stop() override {
    looper_.stop();
    if (gui_view_) gui_view_->request_redraw();
  }

  void looper_go_to_start() override {
    looper_.go_to_start();
    if (gui_view_) gui_view_->request_redraw();
  }

  void looper_seek(uint64_t sample_pos) override {
    looper_.seek(sample_pos);
    if (gui_view_) gui_view_->request_redraw();
  }

  void looper_set_loop(bool enabled) override {
    looper_.set_loop_enabled(enabled);
    if (gui_view_) gui_view_->request_redraw();
  }

  void looper_set_metronome(bool enabled) override {
    looper_.set_metronome_enabled(enabled);
    if (gui_view_) gui_view_->request_redraw();
  }

  void looper_set_count_in_bars(int bars) override {
    looper_.set_count_in_bars(bars);
    if (gui_view_) gui_view_->request_redraw();
  }

  void looper_set_count_in_mode(int mode) override {
    const int m = std::clamp(mode, 0, 3);
    looper_.set_count_in_mode(static_cast<dsp::LooperCountInMode>(m));
    if (gui_view_) gui_view_->request_redraw();
  }

  void looper_set_click_mode(int mode) override {
    const int m = (mode == 1) ? 1 : 0;
    looper_.set_click_mode(static_cast<dsp::LooperClickMode>(m));
    if (gui_view_) gui_view_->request_redraw();
  }

  void looper_set_bpm(float bpm) override {
    apply_master_bpm(bpm, false);
    if (gui_view_) gui_view_->request_redraw();
  }

  void looper_tap_tempo() override {
    const auto now = std::chrono::steady_clock::now();
    double computed_bpm = 0.0;
    {
      std::lock_guard<std::mutex> lk(tap_mutex_);
      if (looper_tap_count_ > 0) {
        const double gap_s =
            std::chrono::duration<double>(now - looper_tap_times_[looper_tap_count_ - 1]).count();
        if (gap_s > 2.5) {
          looper_tap_count_ = 0;
        } else if (gap_s < 0.05) {
          return;
        }
      }
      if (looper_tap_count_ < looper_tap_times_.size()) {
        looper_tap_times_[looper_tap_count_++] = now;
      } else {
        for (size_t i = 0; i + 1 < looper_tap_times_.size(); ++i) {
          looper_tap_times_[i] = looper_tap_times_[i + 1];
        }
        looper_tap_times_[looper_tap_times_.size() - 1] = now;
      }
      if (looper_tap_count_ >= 2) {
        const double total_s =
            std::chrono::duration<double>(looper_tap_times_[looper_tap_count_ - 1] -
                                          looper_tap_times_[0]).count();
        const double avg_s = total_s / static_cast<double>(looper_tap_count_ - 1);
        if (avg_s > 0.01) {
          computed_bpm = std::round(std::clamp(60.0 / avg_s, 30.0, 300.0));
        }
      }
    }
    if (computed_bpm > 0.0) {
      looper_set_bpm(static_cast<float>(computed_bpm));
    }
  }

  void looper_set_time_sig(int num, int den) override {
    tempo_follow_host_.store(false, std::memory_order_relaxed);
    dsp_.metronome().set_time_sig(num, den);
    looper_.set_time_sig(num, den);
    if (gui_view_) gui_view_->request_redraw();
  }

  void looper_set_sync_bpm(bool sync) override {
    if (!standalone_audio_bridge_) {
      set_tempo_follow_host(sync);
      return;
    }
    looper_.set_sync_bpm_to_global(true);
    apply_master_bpm(dsp_.metronome().bpm(), false);
    if (gui_view_) gui_view_->request_redraw();
  }

  void looper_set_auto_layer(bool enabled) override {
    looper_.set_auto_layer(enabled);
    if (gui_view_) gui_view_->request_redraw();
  }

  void looper_set_time_selection(uint64_t start_sample, uint64_t end_sample) override {
    looper_.set_time_selection(start_sample, end_sample);
    if (gui_view_) gui_view_->request_redraw();
  }

  void looper_clear_time_selection() override {
    looper_.clear_time_selection();
    if (gui_view_) gui_view_->request_redraw();
  }

  void looper_add_layer() override {
    looper_.add_layer();
    if (gui_view_) gui_view_->request_redraw();
  }

  void looper_select_layer(int layer_idx) override {
    looper_.select_layer(layer_idx);
    if (gui_view_) gui_view_->request_redraw();
  }

  void looper_select_clip(int layer_idx, int clip_idx) override {
    looper_.select_clip(layer_idx, clip_idx);
    if (gui_view_) gui_view_->request_redraw();
  }

  void looper_delete_layer(int layer_idx) override {
    looper_.delete_layer(layer_idx);
    if (gui_view_) gui_view_->request_redraw();
  }

  void looper_set_layer_muted(int layer_idx, bool muted) override {
    looper_.set_layer_muted(layer_idx, muted);
    if (gui_view_) gui_view_->request_redraw();
  }

  void looper_set_layer_solo(int layer_idx, bool solo) override {
    looper_.set_layer_solo(layer_idx, solo);
    if (gui_view_) gui_view_->request_redraw();
  }

  void looper_set_layer_volume(int layer_idx, float volume) override {
    looper_.set_layer_volume(layer_idx, volume);
    if (gui_view_) gui_view_->request_redraw();
  }

  void looper_undo_layer() override {
    looper_.undo_last_layer();
    if (gui_view_) gui_view_->request_redraw();
  }

  void looper_scrap() override {
    looper_.scrap_recording();
    if (gui_view_) gui_view_->request_redraw();
  }

  void looper_clear_all() override {
    looper_.clear_all();
    if (gui_view_) gui_view_->request_redraw();
  }

  void looper_set_active_take(int layer_idx, int take_idx) override {
    looper_.set_active_take(layer_idx, take_idx);
    if (gui_view_) gui_view_->request_redraw();
  }

  void looper_move_clip(int layer_idx, uint64_t new_start_sample, int target_layer_idx) override {
    looper_.move_clip(layer_idx, new_start_sample, target_layer_idx);
    if (gui_view_) gui_view_->request_redraw();
  }

  void looper_trim_clip(int layer_idx,
                        uint64_t new_start_sample,
                        uint64_t new_src_offset,
                        uint64_t new_clip_length) override {
    looper_.trim_clip(layer_idx, new_start_sample, new_src_offset, new_clip_length);
    if (gui_view_) gui_view_->request_redraw();
  }

  void looper_set_clip_fades(int layer_idx,
                             uint64_t fade_in_samples,
                             uint64_t fade_out_samples) override {
    looper_.set_clip_fades(layer_idx, fade_in_samples, fade_out_samples);
    if (gui_view_) gui_view_->request_redraw();
  }

  void looper_toggle_clip_reverse(int layer_idx) override {
    looper_.toggle_clip_reverse(layer_idx);
    if (gui_view_) gui_view_->request_redraw();
  }

  void looper_split_clip_at_playhead(int layer_idx) override {
    looper_.split_clip_at_playhead(layer_idx);
    if (gui_view_) gui_view_->request_redraw();
  }

  void looper_duplicate_clip(int layer_idx,
                             uint64_t target_start_sample,
                             int target_layer_idx) override {
    looper_.duplicate_clip(layer_idx, target_start_sample, target_layer_idx);
    if (gui_view_) gui_view_->request_redraw();
  }

  void looper_delete_clip(int layer_idx) override {
    looper_.delete_clip(layer_idx);
    if (gui_view_) gui_view_->request_redraw();
  }

  void looper_clear_layer(int layer_idx) override {
    looper_.clear_layer(layer_idx);
    if (gui_view_) gui_view_->request_redraw();
  }

  void looper_crop_to_active_take(int layer_idx) override {
    looper_.crop_to_active_take(layer_idx);
    if (gui_view_) gui_view_->request_redraw();
  }

  void looper_set_viewport(uint64_t start_sample, uint64_t end_sample) override {
    looper_view_start_.store(start_sample, std::memory_order_relaxed);
    looper_view_end_.store(end_sample, std::memory_order_relaxed);
  }

  bool looper_export_wav(bool stems, std::string& out_message) override {
    out_message.clear();
    if (!gui_view_) {
      out_message = "No window available";
      return false;
    }
    const bool trim_to_sel = looper_.loop_enabled();
    const int bpm_int = static_cast<int>(std::lround(looper_.bpm()));
    auto format_err = [](dsp::LooperExportStatus st) -> std::string {
      switch (st) {
        case dsp::LooperExportStatus::Recording:
          return "Stop recording before exporting";
        case dsp::LooperExportStatus::OutsideSelection:
          return "No audio inside the time selection";
        case dsp::LooperExportStatus::AllMuted:
          return "All recorded layers are muted";
        case dsp::LooperExportStatus::WriteFailed:
          return "Failed to write WAV file";
        case dsp::LooperExportStatus::Empty:
        default:
          return "Nothing recorded to export";
      }
    };
    if (stems) {
      std::string dir;
      if (!gui_view_->open_directory_dialog("Export Looper Stems (24-bit WAV)", dir) || dir.empty()) {
        return false;
      }
      dsp::LooperExportResult res{};
      const auto written = looper_.export_stems_wav(std::filesystem::path(dir), trim_to_sel, &res);
      if (res.status != dsp::LooperExportStatus::Ok || written.empty()) {
        out_message = format_err(res.status);
        return false;
      }
      out_message = "Exported " + std::to_string(written.size()) +
                    (written.size() == 1u ? " WAV stem" : " WAV stems");
      if (res.peak_linear > 1.0f) {
        out_message += " (clipped - lower layer volumes)";
      }
      return true;
    }
    char def_name[64]{};
    std::snprintf(def_name, sizeof(def_name), "NamStage_%dbpm_LoopMix.wav", bpm_int);
    std::string chosen;
    if (!gui_view_->save_wav_dialog(def_name, chosen) || chosen.empty()) {
      return false;
    }
    dsp::LooperExportResult res{};
    if (!looper_.export_mix_wav(std::filesystem::path(chosen), trim_to_sel, &res)) {
      out_message = format_err(res.status);
      return false;
    }
    out_message = (res.peak_linear > 1.0f)
                      ? "Exported WAV (clipped - lower layer volumes)"
                      : "Exported Loop Mix WAV";
    return true;
  }

  void set_full_rig_drop_mode(uint8_t mode) override {
    full_rig_drop_mode_.store((mode <= 2u) ? mode : 0u, std::memory_order_relaxed);
    save_ui_prefs();
  }

  std::vector<std::string> import_user_files_batch(const std::vector<std::string>& paths,
                                                   int& out_nams, int& out_irs) override {
    std::vector<std::filesystem::path> src_paths;
    src_paths.reserve(paths.size());
    for (const auto& s : paths) {
      if (!s.empty()) src_paths.emplace_back(s);
    }
    std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
    return user_asset_library_.import_user_files(src_paths, out_nams, out_irs);
  }

  int create_presets_from_nams(const std::vector<std::string>& paths,
                               const std::string& target_folder,
                               std::string& out_first_preset_id,
                               std::string& out_error) override {
    out_first_preset_id.clear();
    out_error.clear();
    int n_nams = 0;
    int n_irs = 0;
    const std::vector<std::string> imported = import_user_files_batch(paths, n_nams, n_irs);
    std::vector<std::string> nam_paths;
    for (const auto& sp : imported) {
      std::string ext = std::filesystem::path(sp).extension().string();
      for (char& ch : ext) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
      if (ext == ".nam" || ext == ".json") {
        nam_paths.push_back(sp);
      }
    }
    if (nam_paths.empty()) {
      out_error = "No .nam files found to import.";
      return 0;
    }

    const std::string folder = target_folder.empty() ? std::string("Clean") : target_folder;
    std::string color_tag = "amber";
    if (folder == "Distortion") color_tag = "crimson";
    else if (folder == "Crunch") color_tag = "amber";
    else if (folder == "Lead") color_tag = "cobalt";
    else if (folder == "Clean") color_tag = "emerald";
    else if (folder == "Special") color_tag = "violet";
    else {
      std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
      for (const auto& e : preset_manager_.entries()) {
        if (e.folder == folder && !e.tag.empty()) {
          color_tag = e.tag;
          break;
        }
      }
    }

    const int def_amp_i = std::max(0, assets::find_factory_amp_by_id("clean_02"));
    const int def_cab_i =
        std::max(0, assets::find_factory_ir_by_id("ir_39_rt_mixready_clean_open_studio"));

    int created = 0;
    for (const auto& stored_path : nam_paths) {
      const bool includes_cab = assets::detect_nam_includes_cab(stored_path);
      const std::string preset_name = std::filesystem::path(stored_path).stem().string();

      nlohmann::json params_obj = nlohmann::json::object();
      for (size_t i = 0; i < kParamCount; ++i) {
        params_obj[kParamDescs[i].json_key] = kParamDescs[i].default_val;
      }
      params_obj["bypass"] = 0.0;
      params_obj["input_gain_db"] = 0.0;
      params_obj["out_gain_db"] = 0.0;
      params_obj["transpose_st"] = 0.0;
      params_obj["input_mode"] = 0.0;
      params_obj["doubler_on"] = 0.0;
      params_obj["doubler_spread_ms"] = 6.0;
      params_obj["gate_enable"] = 1.0;
      params_obj["gate_threshold_db"] = -79.0;
      params_obj["gate_release_ms"] = 55.0;
      params_obj["gate_range_db"] = -85.0;
      params_obj["gate_response"] = 0.0;
      params_obj["comp_enable"] = 0.0;
      params_obj["drive_enable"] = 0.0;
      params_obj["eq_enable"] = 0.0;
      params_obj["delay_enable"] = 0.0;
      params_obj["reverb_enable"] = 0.0;
      params_obj["amp_enable"] = 1.0;
      params_obj["amp_gain"] = 50.0;
      params_obj["amp_bass"] = 5.0;
      params_obj["amp_mid"] = 5.0;
      params_obj["amp_treble"] = 5.0;
      params_obj["amp_tight"] = 0.0;
      params_obj["amp_presence"] = 5.0;
      params_obj["amp_model"] = static_cast<double>(def_amp_i);
      params_obj["cab_enable"] = includes_cab ? 0.0 : 1.0;
      params_obj["cab_blend"] = 35.0;
      params_obj["cab_low_cut_hz"] = 80.0;
      params_obj["cab_hi_cut_hz"] = 13000.0;
      params_obj["cab_phase_b"] = 0.0;
      params_obj["cab_a_ir"] = static_cast<double>(def_cab_i);
      params_obj["cab_b_ir"] = static_cast<double>(def_cab_i);
      params_obj["cab_align"] = 1.0;

      dsp::ChainSlotState amp_slot = dsp::make_default_slot(dsp::ModuleType::kAmp, 1, 0, true);
      amp_slot.asset_idx = def_amp_i;
      dsp::ChainSlotState cab_slot =
          dsp::make_default_slot(dsp::ModuleType::kCab, 2, 0, !includes_cab);
      cab_slot.asset_idx = def_cab_i;
      cab_slot.asset_idx_b = def_cab_i;
      cab_slot.toggles[0] = true;
      cab_slot.toggles[1] = false;
      cab_slot.toggles[2] = false;

      nlohmann::json chain_arr = nlohmann::json::array({
          {{"type", "core"},
           {"amp", serialize_slot_json(amp_slot, stored_path)},
           {"cab", serialize_slot_json(cab_slot)}},
      });

      nlohmann::json state_j = {
          {"version", 4},
          {"schema_version", 2},
          {"active_preset_name", preset_name},
          {"active_preset_folder", folder},
          {"active_preset_tag", color_tag},
          {"preset_dirty", false},
          {"amp_model_id", assets::factory_amp(static_cast<size_t>(def_amp_i)).id},
          {"cab_a_ir_id", assets::factory_ir(static_cast<size_t>(def_cab_i)).id},
          {"cab_b_ir_id", assets::factory_ir(static_cast<size_t>(def_cab_i)).id},
          {"drive_preset_id", ""},
          {"cab_preset_id", ""},
          {"delay_preset_id", ""},
          {"reverb_preset_id", ""},
          {"params", std::move(params_obj)},
          {"chain", std::move(chain_arr)},
          {"comp_nam_path", ""},
          {"drive_nam_path", ""},
          {"nam_model_path", stored_path},
          {"cab_a_ir_path", ""},
          {"cab_b_ir_path", ""},
          {"reverb_ir_path", ""},
      };

      std::string new_id;
      std::string err;
      // U15: Auto-suffix on collision when batch-creating presets from dropped NAMs
      const std::string unique_name = preset_manager_.unique_preset_name(folder, preset_name);
      if (preset_manager_.save_user_preset(folder, unique_name, color_tag, state_j, new_id, err,
                                           /*allow_overwrite=*/false)) {
        if (out_first_preset_id.empty()) {
          out_first_preset_id = new_id;
        }
        ++created;
      } else if (out_error.empty()) {
        out_error = err;
      }
    }

    if (created > 0) {
      preset_rev_.fetch_add(1, std::memory_order_relaxed);
      if (!out_first_preset_id.empty()) {
        select_preset_by_id(out_first_preset_id);
      }
    }
    return created;
  }

  bool rename_user_asset(const std::string& old_path, const std::string& new_stem,
                         std::string& out_new_path, std::string& out_error) override {
    std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
    if (!user_asset_library_.rename_user_asset(old_path, new_stem, out_new_path, out_error)) {
      return false;
    }
    auto update_if_match = [&](std::string& slot_path) {
      if (slot_path == old_path) slot_path = out_new_path;
    };
    update_if_match(nam_model_path_);
    update_if_match(cab_a_ir_path_);
    update_if_match(cab_b_ir_path_);
    update_if_match(comp_nam_path_);
    update_if_match(drive_nam_path_);
    update_if_match(reverb_ir_path_);
    update_if_match(nam_b_model_path_);
    update_if_match(cab_b_a_ir_path_);
    update_if_match(cab_b_b_ir_path_);
    update_if_match(comp_b_nam_path_);
    update_if_match(drive_b_nam_path_);
    update_if_match(reverb_b_ir_path_);
    for (auto& kv : slot_custom_path_by_uid_) {
      update_if_match(kv.second);
    }
    for (auto& kv : slot_b_custom_path_by_uid_) {
      update_if_match(kv.second);
    }
    // U19: Also update custom paths stored inside all 8 Scenes
    for (auto& sc : scenes_) {
      for (auto& ss : sc.slots) {
        update_if_match(ss.custom_path);
      }
      for (auto& ss : sc.slots_b) {
        update_if_match(ss.custom_path);
      }
    }
    refresh_missing_asset_paths_locked();
    return true;
  }

  bool trash_user_asset(const std::string& path, std::string& out_error) override {
    out_error.clear();
    if (path.empty()) {
      out_error = "Invalid file path";
      return false;
    }
    std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
    const std::filesystem::path p(path);
    if (!user_asset_library_.is_user_asset_path(p)) {
      out_error = "Only user library files can be moved to Trash";
      return false;
    }
    bool removed = false;
    if (gui_view_) {
      removed = gui_view_->move_file_to_trash(path);
    } else {
      std::error_code ec;
      removed = std::filesystem::remove(p, ec);
    }
    if (!removed) {
      out_error = "Could not move file to Trash";
      return false;
    }
    user_asset_library_.cleanup_trashed_asset(path);

    if (nam_model_path_ == path) clear_custom_file(ui::CustomSlot::kAmpNam);
    if (cab_a_ir_path_ == path) clear_custom_file(ui::CustomSlot::kCabAIr);
    if (cab_b_ir_path_ == path) clear_custom_file(ui::CustomSlot::kCabBIr);
    if (comp_nam_path_ == path) clear_custom_file(ui::CustomSlot::kCompNam);
    if (drive_nam_path_ == path) clear_custom_file(ui::CustomSlot::kDriveNam);
    if (reverb_ir_path_ == path) clear_custom_file(ui::CustomSlot::kReverbIr);

    std::vector<int32_t> clear_uids;
    for (const auto& kv : slot_custom_path_by_uid_) {
      if (kv.second == path) clear_uids.push_back(kv.first);
    }
    for (int32_t uid : clear_uids) {
      clear_slot_custom_nam(uid);
    }
    return true;
  }

  void clear_slot_custom_nam(int32_t uid) override {
    std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
    int idx = chain_snap_.find_index_by_uid(uid);
    bool is_b = false;
    if (idx < 0) {
      idx = chain_b_snap_.find_index_by_uid(uid);
      is_b = (idx >= 0);
    }
    if (idx < 0) return;
    auto& snap = is_b ? chain_b_snap_ : chain_snap_;
    auto& path_map = is_b ? slot_b_custom_path_by_uid_ : slot_custom_path_by_uid_;
    auto& s = snap.slots[static_cast<size_t>(idx)];
    path_map.erase(uid);
    if (s.type == dsp::ModuleType::kComp) {
      if (is_b) {
        dsp_.clear_chain_b_comp_nam(s.inst_idx);
        comp_b_nam_path_.clear();
      } else {
        dsp_.clear_comp_nam(s.inst_idx);
        comp_nam_path_.clear();
        ext_path_active_mask_.fetch_and(static_cast<uint8_t>(~kDirtyCompNam), std::memory_order_release);
      }
    } else if (s.type == dsp::ModuleType::kDrive) {
      if (is_b) {
        dsp_.clear_chain_b_drive_nam(s.inst_idx);
        drive_b_nam_path_.clear();
      } else {
        dsp_.clear_drive_nam(s.inst_idx);
        drive_nam_path_.clear();
        ext_path_active_mask_.fetch_and(static_cast<uint8_t>(~kDirtyDriveNam), std::memory_order_release);
      }
      if (s.mode >= 5 && assets::factory_drive_count() > 0) {
        const size_t di = std::min(static_cast<size_t>(s.mode - 5), assets::factory_drive_count() - 1);
        if (is_b) dsp_.load_chain_b_drive_embedded(di, s.inst_idx);
        else dsp_.load_drive_embedded(di, s.inst_idx);
      }
    } else if (s.type == dsp::ModuleType::kFuzz) {
      if (is_b) dsp_.clear_chain_b_fuzz_nam(s.inst_idx);
      else dsp_.clear_fuzz_nam(s.inst_idx);
      if (s.mode == 7) {
        s.mode = 4;
        s.asset_idx = 0;
        if (is_b) dsp_.load_chain_b_fuzz_embedded(0, s.inst_idx);
        else dsp_.load_fuzz_embedded(0, s.inst_idx);
      }
    } else if (s.type == dsp::ModuleType::kNamPedal) {
      if (is_b) dsp_.clear_chain_b_nam_pedal(s.inst_idx);
      else dsp_.clear_nam_pedal(s.inst_idx);
    }
    if (!active_.load(std::memory_order_acquire)) dsp_.commit_pending_assets();
    preset_dirty_.store(true, std::memory_order_relaxed);
    if (is_b) {
      publish_chain_b_locked();
    } else {
      dsp_.publish_chain_plan(chain_snap_);
      if (!active_.load(std::memory_order_acquire)) dsp_.pull_published_plan_no_xfade();
    }
  }

  void set_slot_fuzz_factory_nam(int32_t uid, size_t fuzz_idx) override {
    if (fuzz_idx >= assets::factory_fuzz_count()) return;
    std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
    int idx = chain_snap_.find_index_by_uid(uid);
    bool is_b = false;
    if (idx < 0) {
      idx = chain_b_snap_.find_index_by_uid(uid);
      is_b = (idx >= 0);
    }
    if (idx < 0) return;
    auto& snap = is_b ? chain_b_snap_ : chain_snap_;
    auto& path_map = is_b ? slot_b_custom_path_by_uid_ : slot_custom_path_by_uid_;
    auto& s = snap.slots[static_cast<size_t>(idx)];
    if (s.type != dsp::ModuleType::kFuzz) return;
    path_map.erase(uid);
    if (is_b) dsp_.clear_chain_b_fuzz_nam(s.inst_idx);
    else dsp_.clear_fuzz_nam(s.inst_idx);
    const int32_t prev_seg = s.seg;
    s.seg = 1;
    if (prev_seg == 0) {
      s.params[dsp::slot_param::kFuzzSustain] = 50.0;
      s.params[dsp::slot_param::kFuzzTone] = 50.0;
    }
    s.mode = static_cast<int32_t>(4 + fuzz_idx);
    s.asset_idx = static_cast<int32_t>(fuzz_idx);
    if (is_b) dsp_.load_chain_b_fuzz_embedded(fuzz_idx, s.inst_idx);
    else dsp_.load_fuzz_embedded(fuzz_idx, s.inst_idx);
    if (!active_.load(std::memory_order_acquire)) dsp_.commit_pending_assets();
    mark_rig_modified_locked();
    if (is_b) {
      publish_chain_b_locked();
    } else {
      dsp_.publish_chain_plan(chain_snap_);
      if (!active_.load(std::memory_order_acquire)) dsp_.pull_published_plan_no_xfade();
    }
  }

  void set_slot_cab_b_enabled(bool enabled) override {
    std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
    const bool is_b = is_dual_enabled_atomic() && (active_edit_chain_ == 1);
    auto& snap = is_b ? chain_b_snap_ : chain_snap_;
    const int cab_idx = snap.find_first_index(dsp::ModuleType::kCab);
    if (cab_idx < 0) return;
    auto& s = snap.slots[static_cast<size_t>(cab_idx)];
    if (s.toggles[2] == enabled) return;
    s.toggles[2] = enabled;
    preset_dirty_.store(true, std::memory_order_relaxed);
    if (is_b) {
      publish_chain_b_locked();
    } else {
      dsp_.publish_chain_plan(chain_snap_);
      if (!active_.load(std::memory_order_acquire)) dsp_.pull_published_plan_no_xfade();
    }
  }

  bool replace_chain_module(int32_t uid, dsp::ModuleType new_type) override {
    if (!dsp::is_fx_module(new_type)) return false;
    std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
    int idx = chain_snap_.find_index_by_uid(uid);
    bool is_b = false;
    if (idx < 0) {
      idx = chain_b_snap_.find_index_by_uid(uid);
      is_b = (idx >= 0);
    }
    if (idx < 0) return false;
    auto& snap = is_b ? chain_b_snap_ : chain_snap_;
    auto& path_map = is_b ? slot_b_custom_path_by_uid_ : slot_custom_path_by_uid_;
    const auto old = snap.slots[static_cast<size_t>(idx)];
    if (dsp::is_core_module(old.type)) return false;
    path_map.erase(uid);
    if (old.type == dsp::ModuleType::kDrive) {
      if (is_b) {
        dsp_.clear_chain_b_drive_embedded(old.inst_idx);
        dsp_.clear_chain_b_drive_nam(old.inst_idx);
      } else {
        dsp_.clear_drive_embedded(old.inst_idx);
        dsp_.clear_drive_nam(old.inst_idx);
      }
    } else if (old.type == dsp::ModuleType::kFuzz) {
      if (is_b) {
        dsp_.clear_chain_b_fuzz_embedded(old.inst_idx);
        dsp_.clear_chain_b_fuzz_nam(old.inst_idx);
      } else {
        dsp_.clear_fuzz_embedded(old.inst_idx);
        dsp_.clear_fuzz_nam(old.inst_idx);
      }
    } else if (old.type == dsp::ModuleType::kNamPedal) {
      if (is_b) dsp_.clear_chain_b_nam_pedal(old.inst_idx);
      else dsp_.clear_nam_pedal(old.inst_idx);
    } else if (!is_b && old.type == dsp::ModuleType::kExternalFx && old.inst_idx < dsp::kMaxFxSlots) {
      close_extfx_window_locked(uid);
      if (auto* ef = dsp_.modular_chain().ext_fx_slot(old.inst_idx)) {
        ef->clear_backend();
      }
      extfx_meta_[old.inst_idx] = extfx::ExternalSlotMeta{};
    }
    const uint8_t new_inst =
        (old.type == new_type) ? old.inst_idx : snap.allocate_inst_idx(new_type);
    snap.slots[static_cast<size_t>(idx)] =
        dsp::make_default_slot(new_type, uid, new_inst, old.enabled);
    snap.slots[static_cast<size_t>(idx)].shared_bus = old.shared_bus;
    preset_dirty_.store(true, std::memory_order_relaxed);
    if (is_b) {
      publish_chain_b_locked();
    } else {
      if (chain_snap_.find_first_index(new_type) == idx) {
        sync_slot_into_legacy_params_locked(chain_snap_.slots[static_cast<size_t>(idx)], true);
      }
      dsp_.publish_chain_plan(chain_snap_);
      if (!active_.load(std::memory_order_acquire)) dsp_.pull_published_plan_no_xfade();
    }
    return true;
  }

  void restore_chain_snapshot(
      const dsp::ModularChainSnapshot& snap,
      const std::array<std::string, dsp::kMaxChainItems>& custom_paths) override {
    std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
    bool is_b = (snap.next_uid >= kChainBUidBase);
    for (uint8_t i = 0; i < snap.count && i < dsp::kMaxChainItems && !is_b; ++i) {
      if (snap.slots[i].uid >= kChainBUidBase) {
        is_b = true;
      }
    }
    if (is_b) {
      chain_b_snap_ = snap;
      chain_b_snap_.ensure_valid_core_pair();
      slot_b_custom_path_by_uid_.clear();
      for (uint8_t i = 0; i < chain_b_snap_.count && i < dsp::kMaxChainItems; ++i) {
        const auto& cs = chain_b_snap_.slots[i];
        if (!custom_paths[i].empty()) {
          slot_b_custom_path_by_uid_[cs.uid] = custom_paths[i];
        }
      }
      ensure_chain_b_uids_disjoint_locked();
      chain_b_initialized_ = true;
      sync_chain_b_assets_locked();
      preset_dirty_.store(true, std::memory_order_relaxed);
      publish_chain_b_locked();
      return;
    }

    const auto prev_custom_paths = slot_custom_path_by_uid_;
    chain_snap_ = snap;
    chain_snap_.ensure_valid_core_pair();
    slot_custom_path_by_uid_.clear();
    for (uint8_t i = 0; i < chain_snap_.count && i < dsp::kMaxChainItems; ++i) {
      const auto& cs = chain_snap_.slots[i];
      if (!custom_paths[i].empty()) {
        slot_custom_path_by_uid_[cs.uid] = custom_paths[i];
        auto pit = prev_custom_paths.find(cs.uid);
        if (pit == prev_custom_paths.end() || pit->second != custom_paths[i]) {
          load_slot_custom_nam_internal_locked(cs.type, cs.inst_idx, custom_paths[i]);
        }
      } else if (cs.type == dsp::ModuleType::kFuzz && cs.mode >= 4 && cs.mode <= 6) {
        dsp_.load_fuzz_embedded(static_cast<size_t>(cs.mode - 4), cs.inst_idx);
      } else if (cs.type == dsp::ModuleType::kDrive && cs.mode >= 5) {
        dsp_.load_drive_embedded(static_cast<size_t>(cs.mode - 5), cs.inst_idx);
      }
      if (chain_snap_.find_first_index(cs.type) == static_cast<int>(i)) {
        sync_slot_into_legacy_params_locked(cs, true);
      }
    }
    if (!active_.load(std::memory_order_acquire)) dsp_.commit_pending_assets();
    preset_dirty_.store(true, std::memory_order_relaxed);
    dsp_.publish_chain_plan(chain_snap_);
    if (!active_.load(std::memory_order_acquire)) dsp_.pull_published_plan_no_xfade();
  }

  void restore_preset_meta(const std::string& id, const std::string& name,
                           const std::string& folder, const std::string& tag,
                           bool dirty) override {
    std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
    active_preset_id_ = id;
    active_preset_name_ = name;
    active_preset_folder_ = folder;
    active_preset_tag_ = tag;
    preset_dirty_.store(dirty, std::memory_order_relaxed);
    sync_preset_indices_locked();
    preset_rev_.fetch_add(1, std::memory_order_relaxed);
  }

  void restore_chain_core_assets(
      bool is_chain_b, const std::string& amp_path, const std::string& cab_a_path,
      const std::string& cab_b_path, const std::string& reverb_path) override {
    std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
    std::error_code ec;
    if (is_chain_b) {
      const bool paths_changed = (nam_b_model_path_ != amp_path || cab_b_a_ir_path_ != cab_a_path ||
                                  cab_b_b_ir_path_ != cab_b_path || reverb_b_ir_path_ != reverb_path);
      nam_b_model_path_ = amp_path;
      cab_b_a_ir_path_ = cab_a_path;
      cab_b_b_ir_path_ = cab_b_path;
      reverb_b_ir_path_ = reverb_path;
      if (paths_changed) {
        sync_chain_b_assets_locked();
        if (!active_.load(std::memory_order_acquire)) dsp_.commit_pending_assets();
      }
      return;
    }

    int32_t amp_asset = 0;
    int32_t cab_a_asset = 0;
    int32_t cab_b_asset = 0;
    for (uint8_t i = 0; i < chain_snap_.count && i < dsp::kMaxChainItems; ++i) {
      const auto& cs = chain_snap_.slots[i];
      if (cs.type == dsp::ModuleType::kAmp) amp_asset = std::max<int32_t>(0, cs.asset_idx);
      else if (cs.type == dsp::ModuleType::kCab) {
        cab_a_asset = std::max<int32_t>(0, cs.asset_idx);
        cab_b_asset = std::max<int32_t>(0, cs.asset_idx_b);
      }
    }

    auto set_legacy_idx = [&](clap_id pid, int32_t idx_val) {
      const int pi = find_param_index(pid);
      if (pi < 0) return;
      const double clamped =
          clamp_param_value(kParamDescs[static_cast<size_t>(pi)], static_cast<double>(idx_val));
      param_values_[static_cast<size_t>(pi)].store(clamped, std::memory_order_relaxed);
      ui_queue_.push({UiEvent::Kind::kValue, pid, clamped});
    };

    const uint8_t cur_ext = ext_path_active_mask_.load(std::memory_order_acquire);
    uint8_t next_ext = cur_ext;

    const std::string cur_amp = (cur_ext & kDirtyAmp) ? nam_model_path_ : std::string();
    const size_t desired_amp_idx =
        (assets::factory_amp_count() > 0)
            ? std::min(static_cast<size_t>(amp_asset), assets::factory_amp_count() - 1)
            : 0u;
    if (amp_path != cur_amp || (amp_path.empty() && loaded_amp_idx_ != desired_amp_idx)) {
      if (!amp_path.empty() && std::filesystem::exists(amp_path, ec) && dsp_.load_nam_file(amp_path)) {
        nam_model_path_ = amp_path;
        loaded_amp_idx_ = SIZE_MAX;
        amp_is_full_rig_ = assets::detect_nam_includes_cab(amp_path);
        next_ext |= kDirtyAmp;
      } else {
        nam_model_path_.clear();
        amp_is_full_rig_ = false;
        next_ext &= static_cast<uint8_t>(~kDirtyAmp);
        set_legacy_idx(kParamAmpModel, amp_asset);
        if (assets::factory_amp_count() > 0 && dsp_.load_nam_embedded(desired_amp_idx)) {
          loaded_amp_idx_ = desired_amp_idx;
        }
      }
    }

    const std::string cur_cab_a = (cur_ext & kDirtyCabA) ? cab_a_ir_path_ : std::string();
    const size_t desired_cab_a_idx =
        (assets::factory_ir_count() > 0)
            ? std::min(static_cast<size_t>(cab_a_asset), assets::factory_ir_count() - 1)
            : 0u;
    if (cab_a_path != cur_cab_a || (cab_a_path.empty() && loaded_cab_a_idx_ != desired_cab_a_idx)) {
      if (!cab_a_path.empty() && std::filesystem::exists(cab_a_path, ec) &&
          dsp_.load_cab_a_file(cab_a_path)) {
        cab_a_ir_path_ = cab_a_path;
        loaded_cab_a_idx_ = SIZE_MAX;
        next_ext |= kDirtyCabA;
      } else {
        cab_a_ir_path_.clear();
        next_ext &= static_cast<uint8_t>(~kDirtyCabA);
        set_legacy_idx(kParamCabAIr, cab_a_asset);
        if (assets::factory_ir_count() > 0 && dsp_.load_cab_a_embedded(desired_cab_a_idx)) {
          loaded_cab_a_idx_ = desired_cab_a_idx;
        }
      }
    }

    const std::string cur_cab_b = (cur_ext & kDirtyCabB) ? cab_b_ir_path_ : std::string();
    const size_t desired_cab_b_idx =
        (assets::factory_ir_count() > 0)
            ? std::min(static_cast<size_t>(cab_b_asset), assets::factory_ir_count() - 1)
            : 0u;
    if (cab_b_path != cur_cab_b || (cab_b_path.empty() && loaded_cab_b_idx_ != desired_cab_b_idx)) {
      if (!cab_b_path.empty() && std::filesystem::exists(cab_b_path, ec) &&
          dsp_.load_cab_b_file(cab_b_path)) {
        cab_b_ir_path_ = cab_b_path;
        loaded_cab_b_idx_ = SIZE_MAX;
        next_ext |= kDirtyCabB;
      } else {
        cab_b_ir_path_.clear();
        next_ext &= static_cast<uint8_t>(~kDirtyCabB);
        set_legacy_idx(kParamCabBIr, cab_b_asset);
        if (assets::factory_ir_count() > 0 && dsp_.load_cab_b_embedded(desired_cab_b_idx)) {
          loaded_cab_b_idx_ = desired_cab_b_idx;
        }
      }
    }

    const std::string cur_rev = (cur_ext & kDirtyReverbIr) ? reverb_ir_path_ : std::string();
    if (reverb_path != cur_rev) {
      if (!reverb_path.empty() && std::filesystem::exists(reverb_path, ec) &&
          dsp_.load_reverb_ir_file(reverb_path)) {
        reverb_ir_path_ = reverb_path;
        next_ext |= kDirtyReverbIr;
      } else {
        reverb_ir_path_.clear();
        dsp_.clear_reverb_ir();
        next_ext &= static_cast<uint8_t>(~kDirtyReverbIr);
      }
    }

    ext_path_active_mask_.store(next_ext, std::memory_order_release);
    if (!active_.load(std::memory_order_acquire)) dsp_.commit_pending_assets();
  }

  void set_all_fx_temp_bypass(bool bypass) override {
    std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
    if (bypass == all_fx_temp_bypass_) return;
    if (bypass) {
      for (uint8_t i = 0; i < chain_snap_.count && i < dsp::kMaxChainItems; ++i) {
        pre_temp_bypass_en_[i] = chain_snap_.slots[i].enabled;
        if (dsp::is_fx_module(chain_snap_.slots[i].type)) {
          chain_snap_.slots[i].enabled = false;
        }
      }
      if (is_dual_enabled_atomic()) {
        for (uint8_t i = 0; i < chain_b_snap_.count && i < dsp::kMaxChainItems; ++i) {
          pre_temp_bypass_b_en_[i] = chain_b_snap_.slots[i].enabled;
          if (dsp::is_fx_module(chain_b_snap_.slots[i].type)) {
            chain_b_snap_.slots[i].enabled = false;
          }
        }
      }
      all_fx_temp_bypass_ = true;
    } else {
      for (uint8_t i = 0; i < chain_snap_.count && i < dsp::kMaxChainItems; ++i) {
        if (dsp::is_fx_module(chain_snap_.slots[i].type)) {
          chain_snap_.slots[i].enabled = pre_temp_bypass_en_[i];
        }
      }
      if (is_dual_enabled_atomic()) {
        for (uint8_t i = 0; i < chain_b_snap_.count && i < dsp::kMaxChainItems; ++i) {
          if (dsp::is_fx_module(chain_b_snap_.slots[i].type)) {
            chain_b_snap_.slots[i].enabled = pre_temp_bypass_b_en_[i];
          }
        }
      }
      all_fx_temp_bypass_ = false;
    }
    dsp_.publish_chain_plan(chain_snap_);
    if (!active_.load(std::memory_order_acquire)) dsp_.pull_published_plan_no_xfade();
    if (is_dual_enabled_atomic()) {
      publish_chain_b_locked();
    }
  }

  // v1.7 Dual / Stereo Signal Chain & Dual Chain Mixer overrides
  void set_dual_enabled(bool enabled) override {
    {
      std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
      begin_param_gesture(kParamDualEnable);
      set_param_from_ui(kParamDualEnable, enabled ? 1.0 : 0.0);
      end_param_gesture(kParamDualEnable);
      if (enabled) {
        if (!chain_b_initialized_ || chain_b_snap_.count == 0) {
          clone_chain_a_to_b_locked();
          const double pan_a = param_val_atomic(kParamMixAPan);
          const double pan_b = param_val_atomic(kParamMixBPan);
          if (std::abs(pan_a - pan_b) < 1.0) {
            begin_param_gesture(kParamMixAPan);
            set_param_from_ui(kParamMixAPan, -100.0);
            end_param_gesture(kParamMixAPan);
            begin_param_gesture(kParamMixBPan);
            set_param_from_ui(kParamMixBPan, 100.0);
            end_param_gesture(kParamMixBPan);
          }
        } else {
          sync_chain_b_assets_locked();
          publish_chain_b_locked();
        }
      } else {
        active_edit_chain_ = 0;
        // Exiting Dual flattens Pre-Split / Post-Mix slots cleanly back into the Single rail.
        bool cleared_shared = false;
        for (uint8_t i = 0; i < chain_snap_.count && i < dsp::kMaxChainItems; ++i) {
          if (chain_snap_.slots[i].shared_bus != 0u) {
            chain_snap_.slots[i].shared_bus = 0u;
            cleared_shared = true;
          }
        }
        if (cleared_shared) {
          dsp_.publish_chain_plan(chain_snap_);
          if (!active_.load(std::memory_order_acquire)) {
            dsp_.pull_published_plan_no_xfade();
          }
        }
      }
      maybe_notify_latency_changed();
      mark_rig_modified_locked();
    }
    if (host_params_ && host_params_->rescan) {
      host_params_->rescan(host_, CLAP_PARAM_RESCAN_VALUES);
    }
    if (!processing_.load(std::memory_order_acquire) && host_params_ &&
        host_params_->request_flush) {
      host_params_->request_flush(host_);
    }
  }

  void set_dual_split_mode(int mode) override {
    const int clamped = std::clamp(mode, 0, 3);
    begin_param_gesture(kParamDualSplitMode);
    set_param_from_ui(kParamDualSplitMode, static_cast<double>(clamped));
    end_param_gesture(kParamDualSplitMode);
  }

  void set_active_edit_chain(int chain_idx) override {
    std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
    active_edit_chain_ = is_dual_enabled_atomic() ? std::clamp(chain_idx, 0, 2) : 0;
  }

  void copy_chain_a_to_b() override {
    {
      std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
      clone_chain_a_to_b_locked();
      mark_rig_modified_locked();
      maybe_notify_latency_changed();
    }
    if (!processing_.load(std::memory_order_acquire) && host_params_ &&
        host_params_->request_flush) {
      host_params_->request_flush(host_);
    }
  }

  void swap_chains_a_b() override {
    {
      std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
      if (!chain_b_initialized_ || chain_b_snap_.count == 0) {
        clone_chain_a_to_b_locked();
      }
      flush_rt_legacy_into_chain_locked();

      // Normalize Chain A paths according to ext_path_active_mask_ before swapping
      const uint8_t old_ext = ext_path_active_mask_.load(std::memory_order_acquire);
      if (!(old_ext & kDirtyCompNam)) comp_nam_path_.clear();
      if (!(old_ext & kDirtyDriveNam)) drive_nam_path_.clear();
      if (!(old_ext & kDirtyAmp)) nam_model_path_.clear();
      if (!(old_ext & kDirtyCabA)) cab_a_ir_path_.clear();
      if (!(old_ext & kDirtyCabB)) cab_b_ir_path_.clear();
      if (!(old_ext & kDirtyReverbIr)) reverb_ir_path_.clear();

      // Ensure Chain A's Amp/Cab asset_idx reflect current legacy params before swapping
      if (const int ai = chain_snap_.find_first_index(dsp::ModuleType::kAmp); ai >= 0) {
        chain_snap_.slots[static_cast<size_t>(ai)].asset_idx = static_cast<int32_t>(
            param_index_clamped(kParamAmpModel, assets::factory_amp_count()));
      }
      if (const int ci = chain_snap_.find_first_index(dsp::ModuleType::kCab); ci >= 0) {
        chain_snap_.slots[static_cast<size_t>(ci)].asset_idx = static_cast<int32_t>(
            param_index_clamped(kParamCabAIr, assets::factory_ir_count()));
        chain_snap_.slots[static_cast<size_t>(ci)].asset_idx_b = static_cast<int32_t>(
            param_index_clamped(kParamCabBIr, assets::factory_ir_count()));
      }

      // Preserve shared Pre-Split & Post-Mix slots across A <-> B swap.
      struct SavedShared {
        dsp::ChainSlotState slot;
        std::string custom_path;
      };
      std::vector<SavedShared> saved_shared;
      {
        uint8_t shared_fx_count = 0;
        for (uint8_t i = 0; i < chain_snap_.count && i < dsp::kMaxChainItems; ++i) {
          const auto& s = chain_snap_.slots[i];
          if (!dsp::is_core_module(s.type) && s.shared_bus != 0u) {
            ++shared_fx_count;
          }
        }
        // Guard against overflowing Chain A's FX/slot caps when reinserting shared FX after swap
        if (shared_fx_count > 0u &&
            (static_cast<size_t>(chain_b_snap_.fx_count()) + shared_fx_count > dsp::kMaxFxSlots ||
             static_cast<size_t>(chain_b_snap_.count) + shared_fx_count > dsp::kMaxChainItems)) {
          return;
        }
        dsp::ModularChainSnapshot a_local{};
        a_local.next_uid = chain_snap_.next_uid;
        uint8_t n = 0;
        for (uint8_t i = 0; i < chain_snap_.count && i < dsp::kMaxChainItems; ++i) {
          const auto& s = chain_snap_.slots[i];
          if (!dsp::is_core_module(s.type) && s.shared_bus != 0u) {
            std::string p;
            if (auto it = slot_custom_path_by_uid_.find(s.uid); it != slot_custom_path_by_uid_.end()) {
              p = it->second;
              slot_custom_path_by_uid_.erase(it);
            }
            saved_shared.push_back({s, std::move(p)});
          } else {
            a_local.slots[n++] = s;
          }
        }
        a_local.count = n;
        chain_snap_ = a_local;
      }

      std::swap(chain_snap_, chain_b_snap_);
      std::swap(slot_custom_path_by_uid_, slot_b_custom_path_by_uid_);
      std::swap(comp_nam_path_, comp_b_nam_path_);
      std::swap(drive_nam_path_, drive_b_nam_path_);
      std::swap(nam_model_path_, nam_b_model_path_);
      std::swap(cab_a_ir_path_, cab_b_a_ir_path_);
      std::swap(cab_b_ir_path_, cab_b_b_ir_path_);
      std::swap(reverb_ir_path_, reverb_b_ir_path_);
      std::swap(amp_is_full_rig_, amp_b_is_full_rig_);
      {
        const bool old_auto = cab_auto_bypassed_for_full_rig_.load(std::memory_order_relaxed);
        cab_auto_bypassed_for_full_rig_.store(cab_b_auto_bypassed_for_full_rig_,
                                              std::memory_order_relaxed);
        cab_b_auto_bypassed_for_full_rig_ = old_auto;
      }

      if (!saved_shared.empty()) {
        int32_t tmp_uid = 90001;
        for (auto& sv : saved_shared) {
          if (chain_snap_.count >= dsp::kMaxChainItems ||
              chain_snap_.fx_count() >= dsp::kMaxFxSlots) {
            break;
          }
          sv.slot.uid = tmp_uid++;
          sv.slot.inst_idx = chain_snap_.allocate_inst_idx(sv.slot.type);
          if (!sv.custom_path.empty()) {
            slot_custom_path_by_uid_[sv.slot.uid] = sv.custom_path;
          }
          chain_snap_.slots[chain_snap_.count++] = sv.slot;
        }
        chain_snap_.normalize_shared_bus_order();
      }
      for (uint8_t i = 0; i < chain_b_snap_.count && i < dsp::kMaxChainItems; ++i) {
        chain_b_snap_.slots[i].shared_bus = 0u;
      }

      ensure_chain_a_uids_normal_locked();
      ensure_chain_b_uids_disjoint_locked();
      chain_b_initialized_ = true;

      uint8_t new_ext = 0;
      if (!comp_nam_path_.empty()) new_ext |= kDirtyCompNam;
      if (!drive_nam_path_.empty()) new_ext |= kDirtyDriveNam;
      if (!nam_model_path_.empty()) new_ext |= kDirtyAmp;
      if (!cab_a_ir_path_.empty()) new_ext |= kDirtyCabA;
      if (!cab_b_ir_path_.empty()) new_ext |= kDirtyCabB;
      if (!reverb_ir_path_.empty()) new_ext |= kDirtyReverbIr;
      ext_path_active_mask_.store(new_ext, std::memory_order_release);

      // Sync Chain A slots into CLAP params & reload Chain A DSP assets
      std::error_code ec;
      dsp_.clear_comp_nam();
      dsp_.clear_drive_nam();
      dsp_.clear_reverb_ir();
      for (size_t i = 0; i < dsp::kMaxFxSlots; ++i) {
        dsp_.clear_fuzz_nam(i);
        dsp_.clear_fuzz_embedded(i);
        dsp_.clear_nam_pedal(i);
      }

      std::array<bool, static_cast<size_t>(dsp::ModuleType::kCount)> synced_first{};
      for (uint8_t i = 0; i < chain_snap_.count && i < dsp::kMaxChainItems; ++i) {
        const auto& cs = chain_snap_.slots[i];
        if (cs.type == dsp::ModuleType::kAmp && cs.asset_idx >= 0) {
          set_param_and_push_locked(kParamAmpModel, static_cast<double>(cs.asset_idx));
        } else if (cs.type == dsp::ModuleType::kCab) {
          if (cs.asset_idx >= 0) {
            set_param_and_push_locked(kParamCabAIr, static_cast<double>(cs.asset_idx));
          }
          if (cs.asset_idx_b >= 0) {
            set_param_and_push_locked(kParamCabBIr, static_cast<double>(cs.asset_idx_b));
          }
        }
        auto pit = slot_custom_path_by_uid_.find(cs.uid);
        if (pit != slot_custom_path_by_uid_.end() && !pit->second.empty() &&
            std::filesystem::exists(pit->second, ec)) {
          load_slot_custom_nam_internal_locked(cs.type, cs.inst_idx, pit->second);
        } else if (cs.type == dsp::ModuleType::kDrive && cs.mode >= 5 &&
                   assets::factory_drive_count() > 0) {
          const size_t di =
              std::min(static_cast<size_t>(cs.mode - 5), assets::factory_drive_count() - 1);
          dsp_.load_drive_embedded(di, cs.inst_idx);
        } else if (cs.type == dsp::ModuleType::kFuzz && cs.mode >= 4 && cs.mode <= 6 &&
                   assets::factory_fuzz_count() > 0) {
          const size_t fi =
              std::min(static_cast<size_t>(cs.mode - 4), assets::factory_fuzz_count() - 1);
          dsp_.load_fuzz_embedded(fi, cs.inst_idx);
        }
        const size_t ti = static_cast<size_t>(cs.type);
        if (ti < synced_first.size() && !synced_first[ti]) {
          synced_first[ti] = true;
          sync_slot_into_legacy_params_locked(cs, true);
        } else {
          sync_slot_at_index_into_clap_params_locked(static_cast<int>(i), true);
        }
      }

      if (!nam_model_path_.empty() && std::filesystem::exists(nam_model_path_, ec) &&
          dsp_.load_nam_file(nam_model_path_)) {
        loaded_amp_idx_ = SIZE_MAX;
      } else {
        const size_t ai = param_index_clamped(kParamAmpModel, assets::factory_amp_count());
        if (dsp_.load_nam_embedded(ai)) loaded_amp_idx_ = ai;
      }
      if (!cab_a_ir_path_.empty() && std::filesystem::exists(cab_a_ir_path_, ec) &&
          dsp_.load_cab_a_file(cab_a_ir_path_)) {
        loaded_cab_a_idx_ = SIZE_MAX;
      } else {
        const size_t ci = param_index_clamped(kParamCabAIr, assets::factory_ir_count());
        if (dsp_.load_cab_a_embedded(ci)) loaded_cab_a_idx_ = ci;
      }
      if (!cab_b_ir_path_.empty() && std::filesystem::exists(cab_b_ir_path_, ec) &&
          dsp_.load_cab_b_file(cab_b_ir_path_)) {
        loaded_cab_b_idx_ = SIZE_MAX;
      } else {
        const size_t ci = param_index_clamped(kParamCabBIr, assets::factory_ir_count());
        if (dsp_.load_cab_b_embedded(ci)) loaded_cab_b_idx_ = ci;
      }
      if (!reverb_ir_path_.empty() && std::filesystem::exists(reverb_ir_path_, ec)) {
        dsp_.load_reverb_ir_file(reverb_ir_path_);
      }

      dsp_.publish_chain_plan(chain_snap_);
      if (!active_.load(std::memory_order_acquire)) {
        dsp_.pull_published_plan_no_xfade();
      }
      sync_chain_b_assets_locked();
      publish_chain_b_locked();
      if (!active_.load(std::memory_order_acquire)) {
        dsp_.commit_pending_assets();
      }
      mark_rig_modified_locked();
      maybe_notify_latency_changed();
    }
    if (host_params_ && host_params_->rescan) {
      host_params_->rescan(host_, CLAP_PARAM_RESCAN_VALUES);
    }
    if (!processing_.load(std::memory_order_acquire) && host_params_ &&
        host_params_->request_flush) {
      host_params_->request_flush(host_);
    }
  }

  void set_mix_fader_link(bool linked) override {
    begin_param_gesture(kParamMixFaderLink);
    set_param_from_ui(kParamMixFaderLink, linked ? 1.0 : 0.0);
    end_param_gesture(kParamMixFaderLink);
  }

  void set_mix_mono_check(bool mono) override {
    begin_param_gesture(kParamMixMonoCheck);
    set_param_from_ui(kParamMixMonoCheck, mono ? 1.0 : 0.0);
    end_param_gesture(kParamMixMonoCheck);
  }

  void apply_mix_pan_preset(int preset_idx) override {
    double pan_a = -100.0;
    double pan_b = 100.0;
    if (preset_idx == 1) {
      pan_a = -75.0;
      pan_b = 75.0;
    } else if (preset_idx == 2) {
      pan_a = 0.0;
      pan_b = 0.0;
    }
    begin_param_gesture(kParamMixAPan);
    set_param_from_ui(kParamMixAPan, pan_a);
    end_param_gesture(kParamMixAPan);
    begin_param_gesture(kParamMixBPan);
    set_param_from_ui(kParamMixBPan, pan_b);
    end_param_gesture(kParamMixBPan);
  }

  void swap_mix_pans() override {
    const double pan_a = param_val_atomic(kParamMixAPan);
    const double pan_b = param_val_atomic(kParamMixBPan);
    begin_param_gesture(kParamMixAPan);
    set_param_from_ui(kParamMixAPan, pan_b);
    end_param_gesture(kParamMixAPan);
    begin_param_gesture(kParamMixBPan);
    set_param_from_ui(kParamMixBPan, pan_a);
    end_param_gesture(kParamMixBPan);
  }

  void enable_dual_with_setup(bool mono_blend, bool duplicate_rig,
                              bool keep_fx_inside = false,
                              int split_pre_count = -1) override {
    {
      std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
      flush_rt_legacy_into_chain_locked();
      begin_param_gesture(kParamDualEnable);
      set_param_from_ui(kParamDualEnable, 1.0);
      end_param_gesture(kParamDualEnable);
      begin_param_gesture(kParamDualSplitMode);
      set_param_from_ui(kParamDualSplitMode, 0.0);  // Mono guitar -> A+B
      end_param_gesture(kParamDualSplitMode);

      const double pan_a = mono_blend ? 0.0 : -100.0;
      const double pan_b = mono_blend ? 0.0 : 100.0;
      begin_param_gesture(kParamMixAPan);
      set_param_from_ui(kParamMixAPan, pan_a);
      end_param_gesture(kParamMixAPan);
      begin_param_gesture(kParamMixBPan);
      set_param_from_ui(kParamMixBPan, pan_b);
      end_param_gesture(kParamMixBPan);
      begin_param_gesture(kParamMixBlend);
      set_param_from_ui(kParamMixBlend, 50.0);
      end_param_gesture(kParamMixBlend);

      for (uint8_t i = 0; i < chain_snap_.count && i < dsp::kMaxChainItems; ++i) {
        chain_snap_.slots[i].shared_bus = 0u;
      }

      if (!keep_fx_inside) {
        const int amp_idx = chain_snap_.find_first_index(dsp::ModuleType::kAmp);
        const int cab_idx = chain_snap_.find_first_index(dsp::ModuleType::kCab);
        if (amp_idx > 0) {
          int moved_pre = 0;
          for (int i = 0; i < amp_idx && i < static_cast<int>(chain_snap_.count); ++i) {
            auto& sl = chain_snap_.slots[static_cast<size_t>(i)];
            if (dsp::is_core_module(sl.type)) continue;
            if (split_pre_count < 0 || moved_pre < split_pre_count) {
              sl.shared_bus = static_cast<uint8_t>(dsp::SharedBus::kPreSplit);
              ++moved_pre;
            }
          }
        }
        if (cab_idx >= 0) {
          for (int i = cab_idx + 1; i < static_cast<int>(chain_snap_.count); ++i) {
            auto& sl = chain_snap_.slots[static_cast<size_t>(i)];
            if (!dsp::is_core_module(sl.type)) {
              sl.shared_bus = static_cast<uint8_t>(dsp::SharedBus::kPostMix);
            }
          }
        }
        chain_snap_.normalize_shared_bus_order();
      }

      dsp_.publish_chain_plan(chain_snap_);
      if (!active_.load(std::memory_order_acquire)) {
        dsp_.pull_published_plan_no_xfade();
      }

      if (duplicate_rig) {
        clone_chain_a_to_b_locked();
        active_edit_chain_ = 0;
      } else {
        chain_b_snap_ = dsp::ModularChainSnapshot{};
        slot_b_custom_path_by_uid_.clear();
        comp_b_nam_path_.clear();
        drive_b_nam_path_.clear();
        nam_b_model_path_.clear();
        cab_b_a_ir_path_.clear();
        cab_b_b_ir_path_.clear();
        reverb_b_ir_path_.clear();
        amp_b_is_full_rig_ = false;
        cab_b_auto_bypassed_for_full_rig_ = false;

        auto amp_s = dsp::make_default_slot(dsp::ModuleType::kAmp, kChainBUidBase, 0, true);
        const int clean_amp = assets::find_factory_amp_by_id("clean_02");
        amp_s.asset_idx = (clean_amp >= 0) ? clean_amp : 0;
        auto cab_s = dsp::make_default_slot(dsp::ModuleType::kCab, kChainBUidBase + 1, 0, true);
        cab_s.asset_idx = 0;
        cab_s.asset_idx_b = 0;
        chain_b_snap_.slots[0] = amp_s;
        chain_b_snap_.slots[1] = cab_s;
        chain_b_snap_.count = 2;
        chain_b_snap_.next_uid = kChainBUidBase + 2;
        chain_b_initialized_ = true;
        sync_chain_b_assets_locked();
        publish_chain_b_locked();
        active_edit_chain_ = 1;
      }
      maybe_notify_latency_changed();
      mark_rig_modified_locked();
    }
    if (host_params_ && host_params_->rescan) {
      host_params_->rescan(host_, CLAP_PARAM_RESCAN_VALUES);
    }
    if (!processing_.load(std::memory_order_acquire) && host_params_ &&
        host_params_->request_flush) {
      host_params_->request_flush(host_);
    }
  }

  int32_t add_module_shared(dsp::ModuleType type, uint8_t shared_bus) override {
    if (!dsp::is_fx_module(type) || shared_bus == 0u || shared_bus > 2u) {
      return -1;
    }
    int32_t new_uid = -1;
    {
      std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
      if (chain_snap_.fx_count() >= dsp::kMaxFxSlots ||
          chain_snap_.count >= dsp::kMaxChainItems) {
        return -1;
      }
      const uint8_t inst = chain_snap_.allocate_inst_idx(type);
      new_uid = chain_snap_.next_uid++;
      dsp::ChainSlotState s = dsp::make_default_slot(type, new_uid, inst, true);
      s.shared_bus = shared_bus;
      const int arr_pos = (shared_bus == 1u) ? 0 : static_cast<int>(chain_snap_.count);
      insert_chain_slot_in_locked(chain_snap_, s, arr_pos, false);
      chain_snap_.normalize_shared_bus_order();
      const int placed_idx = chain_snap_.find_index_by_uid(new_uid);
      if (placed_idx >= 0) {
        sync_slot_at_index_into_clap_params_locked(placed_idx, true);
      }
      sync_first_fx2_slot_locked(true);
      active_edit_chain_ = 0;
      mark_rig_modified_locked();
      dsp_.publish_chain_plan(chain_snap_);
      if (!active_.load(std::memory_order_acquire)) {
        dsp_.pull_published_plan_no_xfade();
      }
      maybe_notify_latency_changed();
    }
    if (host_params_ && host_params_->rescan) {
      host_params_->rescan(host_, CLAP_PARAM_RESCAN_VALUES);
    }
    return new_uid;
  }

  int32_t move_slot_dual_scope(int32_t uid, int src_chain, int dst_scope) override {
    // dst_scope: 0=PreSplit (chain_snap shared_bus=1), 1=ChainA (0), 2=ChainB, 3=PostMix (2)
    if (dst_scope < 0 || dst_scope > 3) return uid;
    int32_t result_uid = uid;
    {
      std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
      int idx = (src_chain == 1) ? chain_b_snap_.find_index_by_uid(uid)
                                 : chain_snap_.find_index_by_uid(uid);
      bool from_b = (src_chain == 1);
      if (idx < 0) {
        idx = chain_snap_.find_index_by_uid(uid);
        from_b = false;
        if (idx < 0) {
          idx = chain_b_snap_.find_index_by_uid(uid);
          from_b = (idx >= 0);
        }
      }
      if (idx < 0) return uid;

      auto& src_snap = from_b ? chain_b_snap_ : chain_snap_;
      auto& src_paths = from_b ? slot_b_custom_path_by_uid_ : slot_custom_path_by_uid_;
      const dsp::ChainSlotState src_slot = src_snap.slots[static_cast<size_t>(idx)];
      if (dsp::is_core_module(src_slot.type)) return uid;

      const uint8_t target_bus =
          (dst_scope == 0) ? 1u : ((dst_scope == 3) ? 2u : 0u);
      const bool dst_is_b = (dst_scope == 2);

      if (!from_b && !dst_is_b) {
        if (src_slot.shared_bus == target_bus) return uid;
        dsp::ChainSlotState moved = src_slot;
        moved.shared_bus = target_bus;
        for (int i = idx; i + 1 < static_cast<int>(chain_snap_.count); ++i) {
          chain_snap_.slots[static_cast<size_t>(i)] = chain_snap_.slots[static_cast<size_t>(i + 1)];
        }
        --chain_snap_.count;
        chain_snap_.slots[chain_snap_.count] = dsp::ChainSlotState{};

        int arr_pos = static_cast<int>(chain_snap_.count);
        if (target_bus == 1u) {
          arr_pos = static_cast<int>(chain_snap_.shared_count(1u));
        } else if (target_bus == 0u) {
          const int amp_i = chain_snap_.find_first_index(dsp::ModuleType::kAmp);
          const int cab_i = chain_snap_.find_first_index(dsp::ModuleType::kCab);
          if (src_slot.shared_bus == 1u && amp_i >= 0) {
            arr_pos = amp_i;
          } else if (cab_i >= 0) {
            arr_pos = cab_i + 1;
          }
        }
        insert_chain_slot_in_locked(chain_snap_, moved, arr_pos, false);
        chain_snap_.normalize_shared_bus_order();
        sync_first_fx2_slot_locked(true);
        active_edit_chain_ = 0;
        mark_rig_modified_locked();
        dsp_.publish_chain_plan(chain_snap_);
        if (!active_.load(std::memory_order_acquire)) {
          dsp_.pull_published_plan_no_xfade();
        }
        maybe_notify_latency_changed();
        return uid;
      }

      // Cross-chain transfer between Chain A (or shared) and Chain B
      auto& dst_snap = dst_is_b ? chain_b_snap_ : chain_snap_;
      auto& dst_paths = dst_is_b ? slot_b_custom_path_by_uid_ : slot_custom_path_by_uid_;
      if (dst_snap.fx_count() >= dsp::kMaxFxSlots ||
          dst_snap.count >= dsp::kMaxChainItems) {
        return uid;
      }

      std::string custom_path;
      if (auto pit = src_paths.find(uid); pit != src_paths.end()) {
        custom_path = pit->second;
        src_paths.erase(pit);
      }
      extfx::ExternalSlotMeta moved_extfx_meta{};
      bool had_moved_extfx = false;
      if (src_slot.type == dsp::ModuleType::kExternalFx && src_slot.inst_idx < dsp::kMaxFxSlots) {
        auto& src_meta_arr = from_b ? extfx_meta_b_ : extfx_meta_;
        auto& src_mc = from_b ? dsp_.modular_chain_b() : dsp_.modular_chain();
        close_extfx_window_locked(uid);
        moved_extfx_meta = src_meta_arr[src_slot.inst_idx];
        moved_extfx_meta.editor_open = false;
        if (auto* ef = src_mc.ext_fx_slot(src_slot.inst_idx)) {
          if (ef->has_backend()) {
            moved_extfx_meta.state_b64 = ef->save_state_base64();
          }
          ef->clear_backend();
        }
        src_meta_arr[src_slot.inst_idx] = extfx::ExternalSlotMeta{};
        had_moved_extfx = (moved_extfx_meta.format != extfx::ExternalPluginFormat::kNone);
      }
      for (int i = idx; i + 1 < static_cast<int>(src_snap.count); ++i) {
        src_snap.slots[static_cast<size_t>(i)] = src_snap.slots[static_cast<size_t>(i + 1)];
      }
      --src_snap.count;
      src_snap.slots[src_snap.count] = dsp::ChainSlotState{};
      src_snap.ensure_valid_core_pair();

      dsp::ChainSlotState dst_slot = src_slot;
      if (dst_is_b) {
        dst_snap.next_uid = std::max<int32_t>(kChainBUidBase, dst_snap.next_uid);
      }
      dst_slot.uid = dst_snap.next_uid++;
      dst_slot.inst_idx = dst_snap.allocate_inst_idx(dst_slot.type);
      dst_slot.shared_bus = dst_is_b ? 0u : target_bus;
      if (!custom_path.empty()) {
        dst_paths[dst_slot.uid] = custom_path;
      }
      if (had_moved_extfx && dst_slot.inst_idx < dsp::kMaxFxSlots) {
        auto& dst_meta_arr = dst_is_b ? extfx_meta_b_ : extfx_meta_;
        auto& dst_mc = dst_is_b ? dsp_.modular_chain_b() : dsp_.modular_chain();
        dst_meta_arr[dst_slot.inst_idx] = std::move(moved_extfx_meta);
        dst_mc.ensure_slot_prepared(dsp::ModuleType::kExternalFx, dst_slot.inst_idx);
        restore_extfx_slot_from_meta_locked(dst_slot.inst_idx, dst_is_b);
      }

      int arr_pos = static_cast<int>(dst_snap.count);
      if (target_bus == 1u) {
        arr_pos = static_cast<int>(dst_snap.shared_count(1u));
      } else if (target_bus == 0u) {
        const int amp_i = dst_snap.find_first_index(dsp::ModuleType::kAmp);
        arr_pos = (dsp::module_desc(dst_slot.type).default_pre && amp_i >= 0)
                      ? amp_i
                      : static_cast<int>(dst_snap.count);
      }
      insert_chain_slot_in_locked(dst_snap, dst_slot, arr_pos, false);
      if (!dst_is_b) {
        dst_snap.normalize_shared_bus_order();
      }

      if (dst_slot.type == dsp::ModuleType::kDrive && dst_slot.mode >= 5 &&
          assets::factory_drive_count() > 0 && custom_path.empty()) {
        const size_t di =
            std::min(static_cast<size_t>(dst_slot.mode - 5), assets::factory_drive_count() - 1);
        if (dst_is_b) dsp_.load_chain_b_drive_embedded(di, dst_slot.inst_idx);
        else dsp_.load_drive_embedded(di, dst_slot.inst_idx);
      } else if (dst_slot.type == dsp::ModuleType::kFuzz && dst_slot.mode >= 4 &&
                 dst_slot.mode <= 6 && assets::factory_fuzz_count() > 0 && custom_path.empty()) {
        const size_t fi =
            std::min(static_cast<size_t>(dst_slot.mode - 4), assets::factory_fuzz_count() - 1);
        if (dst_is_b) dsp_.load_chain_b_fuzz_embedded(fi, dst_slot.inst_idx);
        else dsp_.load_fuzz_embedded(fi, dst_slot.inst_idx);
      } else if (!custom_path.empty()) {
        std::error_code ec;
        if (std::filesystem::exists(custom_path, ec)) {
          if (dst_is_b) {
            load_slot_b_custom_nam_internal_locked(dst_slot.type, dst_slot.inst_idx, custom_path);
          } else {
            load_slot_custom_nam_internal_locked(dst_slot.type, dst_slot.inst_idx, custom_path);
          }
        }
      }
      if (!active_.load(std::memory_order_acquire)) {
        dsp_.commit_pending_assets();
      }

      chain_b_initialized_ = true;
      active_edit_chain_ = dst_is_b ? 1 : 0;
      sync_first_fx2_slot_locked(true);
      mark_rig_modified_locked();
      dsp_.publish_chain_plan(chain_snap_);
      publish_chain_b_locked();
      if (!active_.load(std::memory_order_acquire)) {
        dsp_.pull_published_plan_no_xfade();
      }
      maybe_notify_latency_changed();
      result_uid = dst_slot.uid;
    }
    if (host_params_ && host_params_->rescan) {
      host_params_->rescan(host_, CLAP_PARAM_RESCAN_VALUES);
    }
    return result_uid;
  }

  void select_ab_slot(int slot) override {
    select_scene((slot == 1) ? 1 : 0);
  }

  void copy_ab_active_to_inactive() override {
    std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
    const int other = (active_scene_ == 0) ? 1 : 0;
    copy_scene(active_scene_, other);
    ab_has_diff_ = false;
  }

  // Must be called with asset_mutex_ locked. Never calls host_params_->rescan or request_flush.
  bool apply_scene_selection_locked(int scene_idx) {
    const int target = std::clamp(scene_idx, 0, ui::kNumScenes - 1);
    if (target == active_scene_) {
      scenes_[static_cast<size_t>(target)].populated = true;
      return false;
    }
    capture_live_scene_locked(active_scene_);
    if (!scenes_[static_cast<size_t>(target)].populated) {
      // Clicking an empty scene clones the current active tone into it seamlessly.
      const std::string keep_name = scenes_[static_cast<size_t>(target)].name;
      scenes_[static_cast<size_t>(target)] = scenes_[static_cast<size_t>(active_scene_)];
      scenes_[static_cast<size_t>(target)].name =
          keep_name.empty() ? ("Scene " + std::to_string(target + 1)) : keep_name;
      scenes_[static_cast<size_t>(target)].populated = true;
      active_scene_ = target;
      active_ab_slot_ = (target == 1) ? 1 : 0;
    } else {
      active_scene_ = target;
      active_ab_slot_ = (target == 1) ? 1 : 0;
      apply_scene_locked(target);
    }
    const double sv = static_cast<double>(active_scene_);
    set_param_atomic(kParamActiveScene, sv);
    ui_queue_.push({UiEvent::Kind::kValue, kParamActiveScene, sv});
    return true;
  }

  void select_scene(int scene_idx) override {
    set_eq_listening_notch(-1, -1);
    bool changed = false;
    {
      std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
      changed = apply_scene_selection_locked(scene_idx);
    }
    if (!changed) {
      return;
    }
    if (host_params_ && host_params_->rescan) {
      host_params_->rescan(host_, CLAP_PARAM_RESCAN_VALUES);
    }
    if (!processing_.load(std::memory_order_acquire) && host_params_ &&
        host_params_->request_flush) {
      host_params_->request_flush(host_);
    }
  }

  void copy_scene(int src_idx, int dst_idx) override {
    if (src_idx < 0 || src_idx >= ui::kNumScenes || dst_idx < 0 || dst_idx >= ui::kNumScenes ||
        src_idx == dst_idx) {
      return;
    }
    std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
    if (src_idx == active_scene_) {
      capture_live_scene_locked(active_scene_);
    }
    const std::string dst_name = scenes_[static_cast<size_t>(dst_idx)].name;
    scenes_[static_cast<size_t>(dst_idx)] = scenes_[static_cast<size_t>(src_idx)];
    scenes_[static_cast<size_t>(dst_idx)].name =
        dst_name.empty() ? ("Scene " + std::to_string(dst_idx + 1)) : dst_name;
    scenes_[static_cast<size_t>(dst_idx)].populated = true;
    if (dst_idx == active_scene_) {
      apply_scene_locked(active_scene_);
    }
    mark_rig_modified_locked();
  }

  void swap_scenes(int idx_a, int idx_b) override {
    if (idx_a < 0 || idx_a >= ui::kNumScenes || idx_b < 0 || idx_b >= ui::kNumScenes ||
        idx_a == idx_b) {
      return;
    }
    {
      std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
      capture_live_scene_locked(active_scene_);
      if (!scenes_[static_cast<size_t>(idx_a)].populated) {
        scenes_[static_cast<size_t>(idx_a)] = scenes_[static_cast<size_t>(active_scene_)];
        scenes_[static_cast<size_t>(idx_a)].name = "Scene " + std::to_string(idx_a + 1);
        scenes_[static_cast<size_t>(idx_a)].populated = true;
      }
      if (!scenes_[static_cast<size_t>(idx_b)].populated) {
        scenes_[static_cast<size_t>(idx_b)] = scenes_[static_cast<size_t>(active_scene_)];
        scenes_[static_cast<size_t>(idx_b)].name = "Scene " + std::to_string(idx_b + 1);
        scenes_[static_cast<size_t>(idx_b)].populated = true;
      }
      std::swap(scenes_[static_cast<size_t>(idx_a)], scenes_[static_cast<size_t>(idx_b)]);
      if (active_scene_ == idx_a || active_scene_ == idx_b) {
        apply_scene_locked(active_scene_);
      }
      mark_rig_modified_locked();
    }
    if (host_params_ && host_params_->rescan) {
      host_params_->rescan(host_, CLAP_PARAM_RESCAN_VALUES);
    }
  }

  void rename_scene(int scene_idx, const std::string& name) override {
    if (scene_idx < 0 || scene_idx >= ui::kNumScenes) {
      return;
    }
    std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
    std::string clean = name;
    while (!clean.empty() && (clean.back() == ' ' || clean.back() == '\t')) clean.pop_back();
    size_t lead = 0;
    while (lead < clean.size() && (clean[lead] == ' ' || clean[lead] == '\t')) ++lead;
    if (lead > 0) clean.erase(0, lead);
    if (clean.size() > 32) clean.resize(32);
    scenes_[static_cast<size_t>(scene_idx)].name =
        clean.empty() ? ("Scene " + std::to_string(scene_idx + 1)) : clean;
    mark_rig_modified_locked();
  }

  void reset_scene(int scene_idx) override {
    if (scene_idx < 0 || scene_idx >= ui::kNumScenes) {
      return;
    }
    std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
    if (scene_idx == active_scene_) {
      // U10: Resetting the active scene restores defaults with non-core FX disabled
      for (uint8_t i = 0; i < chain_snap_.count && i < dsp::kMaxChainItems; ++i) {
        auto& s = chain_snap_.slots[i];
        const bool def_on = dsp::is_core_module(s.type);
        const dsp::ChainSlotState def = dsp::make_default_slot(s.type, s.uid, s.inst_idx, def_on);
        s.enabled = def.enabled;
        s.mode = def.mode;
        s.seg = def.seg;
        s.toggles = def.toggles;
        s.params = def.params;
        const size_t ti = static_cast<size_t>(s.type);
        bool first_of_type = true;
        for (uint8_t j = 0; j < i; ++j) {
          if (chain_snap_.slots[j].type == s.type) {
            first_of_type = false;
            break;
          }
        }
        if (first_of_type) sync_slot_into_legacy_params_locked(s, true);
        else sync_slot_at_index_into_clap_params_locked(static_cast<int>(i), true);
        (void)ti;
      }
      dsp_.publish_chain_plan(chain_snap_);
      if (!active_.load(std::memory_order_acquire)) dsp_.pull_published_plan_no_xfade();
      if (is_dual_enabled_atomic()) {
        for (uint8_t i = 0; i < chain_b_snap_.count && i < dsp::kMaxChainItems; ++i) {
          auto& s = chain_b_snap_.slots[i];
          const dsp::ChainSlotState def = dsp::make_default_slot(s.type, s.uid, s.inst_idx, true);
          s.enabled = def.enabled;
          s.mode = def.mode;
          s.seg = def.seg;
          s.toggles = def.toggles;
          s.params = def.params;
        }
        publish_chain_b_locked();
      }
      capture_live_scene_locked(scene_idx);
      scenes_[static_cast<size_t>(scene_idx)].name = "Scene " + std::to_string(scene_idx + 1);
      scenes_[static_cast<size_t>(scene_idx)].populated = true;
    } else {
      scenes_[static_cast<size_t>(scene_idx)] = ui::RigScene{};
      scenes_[static_cast<size_t>(scene_idx)].name = "Scene " + std::to_string(scene_idx + 1);
      scenes_[static_cast<size_t>(scene_idx)].populated = false;
    }
    mark_rig_modified_locked();
  }

  void start_input_calibrate() override {
    cal_committed_.store(false, std::memory_order_release);
    dsp_.start_input_calibrate(5.0);
  }

  void cancel_input_calibrate() override {
    cal_committed_.store(false, std::memory_order_release);
    dsp_.cancel_input_calibrate();
  }

  void clear_input_calibrate_status() override {
    dsp_.clear_input_calibrate_result();
  }

  void reset_input_gain_unity() override {
    cancel_input_calibrate();
    dsp_.clear_input_calibrate_result();
    dsp_.reset_input_coach();
    begin_param_gesture(kParamInputGainDb);
    set_param_from_ui(kParamInputGainDb, 0.0);
    end_param_gesture(kParamInputGainDb);
  }

  void reset_input_coach() override {
    dsp_.reset_input_coach();
  }

  void set_input_coach_suppressed(bool suppressed) override {
    input_coach_temp_suppressed_.store(suppressed, std::memory_order_relaxed);
    const bool perm = input_coach_disabled_.load(std::memory_order_relaxed);
    dsp_.set_input_coach_suppressed(perm || suppressed);
  }

  void set_input_coach_disabled_permanently(bool disabled) override {
    const bool changed = (input_coach_disabled_.exchange(disabled, std::memory_order_relaxed) != disabled);
    const bool temp = input_coach_temp_suppressed_.load(std::memory_order_relaxed);
    dsp_.set_input_coach_suppressed(disabled || temp);
    if (changed) {
      save_ui_prefs();
    }
  }

  void set_eq_listening_notch(int32_t uid, int notch_idx) override {
    std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
    const int nidx = (notch_idx >= 0 && notch_idx < 3) ? notch_idx : -1;
    eq_listening_notch_ = nidx;
    if (uid < 0 || nidx < 0) {
      for (size_t i = 0; i < dsp::kMaxFxSlots; ++i) {
        dsp_.modular_chain().set_eq_listening_notch(i, -1);
      }
      return;
    }
    const int idx = chain_snap_.find_index_by_uid(uid);
    if (idx >= 0 && chain_snap_.slots[static_cast<size_t>(idx)].type == dsp::ModuleType::kEq) {
      dsp_.modular_chain().set_eq_listening_notch(
          chain_snap_.slots[static_cast<size_t>(idx)].inst_idx, nidx);
    }
  }

  void set_eq_analyzer_active(int32_t uid, bool active) override {
    std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
    for (size_t i = 0; i < dsp::kMaxFxSlots; ++i) {
      dsp_.modular_chain().set_eq_analyzer_enabled(i, false);
    }
    if (!active || uid <= 0) {
      eq_analyzer_inst_ = -1;
      eq_spectrum_smooth_.fill(0.0f);
      return;
    }
    const int idx = chain_snap_.find_index_by_uid(uid);
    if (idx >= 0 && chain_snap_.slots[static_cast<size_t>(idx)].type == dsp::ModuleType::kEq) {
      const size_t inst = chain_snap_.slots[static_cast<size_t>(idx)].inst_idx;
      dsp_.modular_chain().set_eq_analyzer_enabled(inst, true);
      eq_analyzer_inst_ = static_cast<int>(inst);
    } else {
      eq_analyzer_inst_ = -1;
      eq_spectrum_smooth_.fill(0.0f);
    }
  }

  void set_mb_analyzer_active(int32_t uid, bool active) override {
    std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
    for (size_t i = 0; i < dsp::kMaxFxSlots; ++i) {
      dsp_.modular_chain().set_mb_analyzer_enabled(i, false);
    }
    if (!active || uid <= 0) {
      mb_analyzer_inst_ = -1;
      mb_spectrum_smooth_.fill(0.0f);
      return;
    }
    const int idx = chain_snap_.find_index_by_uid(uid);
    if (idx >= 0 &&
        chain_snap_.slots[static_cast<size_t>(idx)].type == dsp::ModuleType::kMultibandDrive) {
      const size_t inst = chain_snap_.slots[static_cast<size_t>(idx)].inst_idx;
      dsp_.modular_chain().set_mb_analyzer_enabled(inst, true);
      mb_analyzer_inst_ = static_cast<int>(inst);
    } else {
      mb_analyzer_inst_ = -1;
      mb_spectrum_smooth_.fill(0.0f);
    }
  }

  void set_widener_scope_active(int32_t uid, bool active) override {
    std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
    for (size_t i = 0; i < dsp::kMaxFxSlots; ++i) {
      dsp_.modular_chain().set_widener_scope_enabled(i, false);
      dsp_.modular_chain_b().set_widener_scope_enabled(i, false);
    }
    if (!active || uid <= 0) {
      widener_scope_inst_ = -1;
      widener_scope_chain_b_ = false;
      return;
    }
    int idx = chain_snap_.find_index_by_uid(uid);
    if (idx >= 0 && chain_snap_.slots[static_cast<size_t>(idx)].type == dsp::ModuleType::kWidener) {
      const size_t inst = chain_snap_.slots[static_cast<size_t>(idx)].inst_idx;
      dsp_.modular_chain().set_widener_scope_enabled(inst, true);
      widener_scope_inst_ = static_cast<int>(inst);
      widener_scope_chain_b_ = false;
      return;
    }
    idx = chain_b_snap_.find_index_by_uid(uid);
    if (idx >= 0 && chain_b_snap_.slots[static_cast<size_t>(idx)].type == dsp::ModuleType::kWidener) {
      const size_t inst = chain_b_snap_.slots[static_cast<size_t>(idx)].inst_idx;
      dsp_.modular_chain_b().set_widener_scope_enabled(inst, true);
      widener_scope_inst_ = static_cast<int>(inst);
      widener_scope_chain_b_ = true;
      return;
    }
    widener_scope_inst_ = -1;
    widener_scope_chain_b_ = false;
  }

  void request_open_slot_nam_dialog(int32_t uid) override {
    std::string chosen;
    if (gui_view_ && gui_view_->open_file_dialog(ui::CustomSlot::kDriveNam, chosen) &&
        !chosen.empty()) {
      set_slot_custom_nam(uid, chosen);
      if (gui_view_) gui_view_->request_redraw();
    }
  }

  void request_open_slot_vst3_dialog(int32_t uid) override {
    std::string chosen;
    if (gui_view_ && gui_view_->open_slot_vst3_dialog(uid, chosen) && !chosen.empty()) {
      load_vst3_path_for_slot(uid, chosen);
      if (gui_view_) gui_view_->request_redraw();
    }
  }

  void rescan_external_plugins(bool force_full = false) override {
    extfx_catalog_.start_async_rescan(force_full);
  }

  bool load_external_plugin(int32_t slot_uid,
                            const extfx::ExternalPluginEntry& entry) override {
    if (extfx::is_self_plugin(entry.name, entry.uid, entry.path)) {
      return false;
    }
    std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
    const int idx = chain_snap_.find_index_by_uid(slot_uid);
    if (idx < 0) return false;
    auto& s = chain_snap_.slots[static_cast<size_t>(idx)];
    if (s.type != dsp::ModuleType::kExternalFx || s.inst_idx >= dsp::kMaxFxSlots) return false;

    close_extfx_window_locked(slot_uid);
    dsp_.modular_chain().ensure_slot_prepared(dsp::ModuleType::kExternalFx, s.inst_idx);
    auto* ef = dsp_.modular_chain().ext_fx_slot(s.inst_idx);
    if (!ef) return false;

    std::string err;
    std::unique_ptr<extfx::ExternalPluginBackend> backend;
    if (entry.format == extfx::ExternalPluginFormat::kVst3) {
      backend = extfx::Vst3Backend::create(entry.path, entry.uid, err);
    } else if (entry.format == extfx::ExternalPluginFormat::kAu) {
#ifdef __APPLE__
      backend = extfx::create_macos_au_backend(entry.uid, err);
#else
      err = "Audio Units only supported on macOS";
#endif
    }

    auto& meta = extfx_meta_[s.inst_idx];
    const bool was_empty = (meta.status == extfx::ExternalSlotStatus::kEmpty &&
                            meta.format == extfx::ExternalPluginFormat::kNone);
    if (was_empty) {
      std::array<bool, 6> used{};
      size_t active_ext = 0;
      for (uint8_t ci = 0; ci < chain_snap_.count && ci < dsp::kMaxChainItems; ++ci) {
        const auto& cs = chain_snap_.slots[ci];
        if (cs.uid != slot_uid && cs.type == dsp::ModuleType::kExternalFx &&
            cs.inst_idx < dsp::kMaxFxSlots &&
            extfx_meta_[cs.inst_idx].status != extfx::ExternalSlotStatus::kEmpty) {
          used[extfx_meta_[cs.inst_idx].color_idx % 6u] = true;
          ++active_ext;
        }
      }
      uint8_t next_col = static_cast<uint8_t>(active_ext % 6u);
      for (uint8_t k = 0; k < 6u; ++k) {
        if (!used[k]) {
          next_col = k;
          break;
        }
      }
      meta.color_idx = next_col;
    }
    meta.format = entry.format;
    meta.uid = entry.uid;
    meta.name = entry.name;
    meta.vendor = entry.vendor;
    meta.path = entry.path;
    meta.editor_open = false;
    meta.last_touched_param_id = 0xFFFFFFFFu;
    meta.last_touched_param_name.clear();
    meta.quick_knobs = {};
    meta.state_b64.clear();

    if (!backend && entry.format == extfx::ExternalPluginFormat::kVst3) {
      extfx::ExternalPluginEntry fb{};
      if (extfx_catalog_.find_smart_fallback(entry.uid, entry.path, entry.name, entry.vendor,
                                             entry.format, fb) &&
          (fb.path != entry.path || fb.uid != entry.uid)) {
        std::string fb_err;
        backend = extfx::Vst3Backend::create(fb.path, fb.uid, fb_err);
        if (backend) {
          meta.uid = fb.uid;
          meta.path = fb.path;
          meta.name = fb.name.empty() ? meta.name : fb.name;
          meta.vendor = fb.vendor.empty() ? meta.vendor : fb.vendor;
          err.clear();
        }
      }
    }

    if (!backend) {
      ef->clear_backend();
      meta.status = extfx::ExternalSlotStatus::kError;
      meta.error_msg = err.empty() ? "Failed to load plugin" : err;
      meta.latency_samples = 0;
      return false;
    }

    if (meta.name.empty()) meta.name = backend->plugin_name();
    if (meta.vendor.empty()) meta.vendor = backend->plugin_vendor();
    if (meta.uid.empty()) meta.uid = backend->plugin_uid();
    if (meta.path.empty()) meta.path = backend->plugin_path();

    ef->set_backend(std::move(backend));
    meta.status = extfx::ExternalSlotStatus::kLoaded;
    meta.error_msg.clear();
    meta.latency_samples = ef->raw_plugin_latency_samples();

    const auto params = ef->list_parameters();
    bool applied_saved_map = false;
    {
      const std::filesystem::path map_path =
          extfx_catalog_.cache_path().parent_path() / "extfx_mappings.json";
      std::ifstream ifs(map_path);
      if (ifs.is_open()) {
        const auto root = nlohmann::json::parse(ifs, nullptr, false);
        if (root.is_object() && root.contains(meta.uid) && root[meta.uid].is_object()) {
          const auto& rec = root[meta.uid];
          if (rec.contains("color_idx") && rec["color_idx"].is_number_integer()) {
            meta.color_idx = static_cast<uint8_t>(std::clamp(rec["color_idx"].get<int>(), 0, 5));
          }
          if (rec.contains("quick_knobs") && rec["quick_knobs"].is_array()) {
            const auto& qa = rec["quick_knobs"];
            for (size_t qk = 0; qk < extfx::kMaxQuickKnobs; ++qk) {
              ef->set_quick_knob_target(qk, false, 0, 0.5);
              s.params[dsp::slot_param::kExtFxQuick0 + qk] = 50.0;
              if (qk < qa.size() && qa[qk].is_object() && qa[qk].value("bound", false)) {
                const uint32_t pid = qa[qk].value("param_id", uint32_t{0});
                std::string lbl = qa[qk].value("label", "");
                bool exists = false;
                for (const auto& pi : params) {
                  if (pi.param_id == pid) {
                    exists = true;
                    if (lbl.empty()) lbl = pi.name;
                    break;
                  }
                }
                if (exists) {
                  const double nv = ef->get_param_norm(pid);
                  meta.quick_knobs[qk] = {true, pid, lbl, nv, ef->format_param_value(pid, nv)};
                  s.params[dsp::slot_param::kExtFxQuick0 + qk] = std::clamp(nv * 100.0, 0.0, 100.0);
                  ef->set_quick_knob_target(qk, true, pid, nv);
                }
              }
            }
            applied_saved_map = true;
          }
        }
      }
    }
    if (!applied_saved_map) {
      auto to_lower_str = [](const std::string& in) {
        std::string out = in;
        for (char& ch : out) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        return out;
      };
      auto trim_str = [](std::string s) {
        while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.erase(s.begin());
        while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
        return s;
      };
      auto is_junk_param = [&](const extfx::ExternalParamInfo& pi, const std::string& fmt_lo) {
        const std::string n = trim_str(to_lower_str(pi.name));
        if (n.empty() || n[0] == '_') return true;
        bool all_digits = true;
        for (char ch : n) {
          if (!std::isdigit(static_cast<unsigned char>(ch))) {
            all_digits = false;
            break;
          }
        }
        if (all_digits) return true;
        static constexpr const char* kSkipSubstr[] = {
            "bypass", "clear", "reset", "undo", "redo", "program", "preset", "midi",
            "reserved", "unused", "oversampl", "panic", "version", "debug", "license",
            "bank", "internal", "learn", "mute", "solo", "polarity", "invert", "phase",
            "lock", "scroll", "zoom", "window", "panel", "help", "about", "enable",
            "disable", "active", "host", "autom", "sync",
        };
        for (const char* kw : kSkipSubstr) {
          if (n.find(kw) != std::string::npos) return true;
        }
        if (fmt_lo == "on" || fmt_lo == "off" || fmt_lo == "cleared" || fmt_lo == "active" ||
            fmt_lo == "bypassed" || fmt_lo == "true" || fmt_lo == "false" || fmt_lo == "yes" ||
            fmt_lo == "no" || fmt_lo == "enabled" || fmt_lo == "disabled") {
          return true;
        }
        return false;
      };
      auto score_param = [&](const extfx::ExternalParamInfo& pi) {
        const std::string n = to_lower_str(pi.name);
        int sc = 0;
        auto has_any = [&](std::initializer_list<const char*> kws) {
          for (const char* kw : kws) {
            if (n.find(kw) != std::string::npos) return true;
          }
          return false;
        };
        if (has_any({"mix", "wet", "blend", "amount", "drive", "gain", "distortion",
                     "saturation", "fuzz", "overdrive", "threshold", "thresh", "ratio",
                     "comp"})) {
          sc += 100;
        }
        if (has_any({"feedback", "decay", "size", "space", "time", "delay", "ms", "rate",
                     "speed", "cutoff", "filter", "freq", "tone", "presence", "resonance",
                     "density", "diffusion", "depth"})) {
          sc += 80;
        }
        if (has_any({"width", "spread", "stereo", "warp", "mod", "pitch", "shift", "detune",
                     "attack", "release", "sustain", "punch", "sag", "bias", "bass", "low",
                     "mid", "treble", "high", "air", "bright", "warmth", "character", "tilt",
                     "shape"})) {
          sc += 60;
        }
        if (has_any({"level", "output", "volume", "vol", "master", "makeup", "trim"})) {
          sc += 40;
        }
        if (has_any({"lowcut", "low cut", "highcut", "high cut", "hpf", "lpf", "predelay",
                     "pre-delay", "pre delay", "duck"})) {
          sc -= 20;
        }
        if (has_any({"note", "div", "mode", "type", "style", "model", "channel", "routing",
                     "mono", "link", "input"})) {
          sc -= 40;
        }
        return sc;
      };

      struct ScoredParam {
        size_t idx;
        int score;
        bool junk;
        double norm;
        std::string fmt;
      };
      std::vector<ScoredParam> scored;
      scored.reserve(params.size());
      for (size_t i = 0; i < params.size(); ++i) {
        const double nv = ef->get_param_norm(params[i].param_id);
        const std::string fmt = ef->format_param_value(params[i].param_id, nv);
        const std::string fmt_lo = trim_str(to_lower_str(fmt));
        scored.push_back({i, score_param(params[i]), is_junk_param(params[i], fmt_lo), nv, fmt});
      }
      std::stable_sort(scored.begin(), scored.end(), [](const ScoredParam& a, const ScoredParam& b) {
        if (a.junk != b.junk) return !a.junk;
        if (a.score != b.score) return a.score > b.score;
        return a.idx < b.idx;
      });
      std::vector<ScoredParam> picked;
      for (const auto& sp : scored) {
        if (picked.size() >= extfx::kMaxQuickKnobs) break;
        if (sp.junk && !picked.empty()) break;
        picked.push_back(sp);
      }
      if (picked.size() < extfx::kMaxQuickKnobs) {
        for (const auto& sp : scored) {
          if (picked.size() >= extfx::kMaxQuickKnobs) break;
          if (!sp.junk) continue;
          const std::string n = to_lower_str(params[sp.idx].name);
          if (n.find("reserved") != std::string::npos || n.find("unused") != std::string::npos ||
              n.find("clear") != std::string::npos || n.find("bypass") != std::string::npos ||
              n.find("program") != std::string::npos || n.find("preset") != std::string::npos) {
            continue;
          }
          picked.push_back(sp);
        }
      }
      for (size_t qk = 0; qk < picked.size(); ++qk) {
        const auto& sp = picked[qk];
        const auto& pi = params[sp.idx];
        meta.quick_knobs[qk] = {true, pi.param_id, pi.name, sp.norm, sp.fmt};
        s.params[dsp::slot_param::kExtFxQuick0 + qk] = std::clamp(sp.norm * 100.0, 0.0, 100.0);
        ef->set_quick_knob_target(qk, true, pi.param_id, sp.norm);
      }
      for (size_t qk = picked.size(); qk < extfx::kMaxQuickKnobs; ++qk) {
        ef->set_quick_knob_target(qk, false, 0, 0.5);
      }
    }
    extfx_catalog_.record_recent_uid(meta.uid);

    s.enabled = true;
    sync_slot_at_index_into_clap_params_locked(idx, true);
    mark_rig_modified_locked();
    dsp_.publish_chain_plan(chain_snap_);
    if (!active_.load(std::memory_order_acquire)) dsp_.pull_published_plan_no_xfade();
    maybe_notify_latency_changed();
    return true;
  }

  bool load_vst3_path_for_slot(int32_t slot_uid, const std::string& path) override {
    const auto probed = extfx_catalog_.probe_single_vst3(path);
    if (probed.empty()) return false;
    return load_external_plugin(slot_uid, probed.front());
  }

  void clear_external_plugin(int32_t slot_uid) override {
    std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
    const int idx = chain_snap_.find_index_by_uid(slot_uid);
    if (idx < 0) return;
    const auto& s = chain_snap_.slots[static_cast<size_t>(idx)];
    if (s.type != dsp::ModuleType::kExternalFx || s.inst_idx >= dsp::kMaxFxSlots) return;
    close_extfx_window_locked(slot_uid);
    if (auto* ef = dsp_.modular_chain().ext_fx_slot(s.inst_idx)) {
      ef->clear_backend();
    }
    extfx_meta_[s.inst_idx] = extfx::ExternalSlotMeta{};
    mark_rig_modified_locked();
    dsp_.publish_chain_plan(chain_snap_);
    if (!active_.load(std::memory_order_acquire)) dsp_.pull_published_plan_no_xfade();
    maybe_notify_latency_changed();
  }

  bool open_external_plugin_ui(int32_t slot_uid) override {
    std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
    auto it = extfx_windows_.find(slot_uid);
    if (it != extfx_windows_.end() && it->second && it->second->is_open()) {
      it->second->bring_to_front();
      return true;
    }
    const int idx = chain_snap_.find_index_by_uid(slot_uid);
    if (idx < 0) return false;
    const auto& s = chain_snap_.slots[static_cast<size_t>(idx)];
    if (s.type != dsp::ModuleType::kExternalFx || s.inst_idx >= dsp::kMaxFxSlots) return false;
    auto* ef = dsp_.modular_chain().ext_fx_slot(s.inst_idx);
    if (!ef || !ef->has_backend()) return false;

    const auto& meta = extfx_meta_[s.inst_idx];
    const std::string title =
        "NamStage · " + (meta.name.empty() ? std::string("External FX") : meta.name);
    std::unique_ptr<ui::ExtFxEditorWindow> win;
    auto on_close = [this, slot_uid]() {
      if (gui_view_) gui_view_->request_redraw();
      (void)slot_uid;
    };
    if (meta.format == extfx::ExternalPluginFormat::kVst3) {
      if (void* pv = ef->create_vst3_plug_view()) {
        win = ui::ExtFxEditorWindow::open_vst3(title, pv, on_close);
      }
    } else if (meta.format == extfx::ExternalPluginFormat::kAu) {
      if (void* au = ef->native_au_audio_unit()) {
        win = ui::ExtFxEditorWindow::open_au(title, au, on_close);
      }
    }
    if (win && win->is_open()) {
      extfx_meta_[s.inst_idx].editor_open = true;
      extfx_windows_[slot_uid] = std::move(win);
      return true;
    }
    return false;
  }

  void close_external_plugin_ui(int32_t slot_uid) override {
    std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
    close_extfx_window_locked(slot_uid);
  }

  std::vector<extfx::ExternalParamInfo> list_external_slot_params(int32_t slot_uid) const override {
    auto* self = const_cast<RtAmpPlugin*>(this);
    std::lock_guard<std::recursive_mutex> lk(self->asset_mutex_);
    const int idx = chain_snap_.find_index_by_uid(slot_uid);
    if (idx < 0) return {};
    const auto& s = chain_snap_.slots[static_cast<size_t>(idx)];
    if (s.type != dsp::ModuleType::kExternalFx || s.inst_idx >= dsp::kMaxFxSlots) return {};
    if (auto* ef = self->dsp_.modular_chain().ext_fx_slot(s.inst_idx)) {
      return ef->list_parameters();
    }
    return {};
  }

  void bind_external_quick_knob(int32_t slot_uid, size_t knob_idx, uint32_t param_id,
                                const std::string& label) override {
    if (knob_idx >= extfx::kMaxQuickKnobs) return;
    std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
    const int idx = chain_snap_.find_index_by_uid(slot_uid);
    if (idx < 0) return;
    auto& s = chain_snap_.slots[static_cast<size_t>(idx)];
    if (s.type != dsp::ModuleType::kExternalFx || s.inst_idx >= dsp::kMaxFxSlots) return;
    auto* ef = dsp_.modular_chain().ext_fx_slot(s.inst_idx);
    if (!ef || !ef->has_backend()) return;

    const double nv = ef->get_param_norm(param_id);
    std::string clean_label = label;
    if (clean_label.empty()) {
      for (const auto& p : ef->list_parameters()) {
        if (p.param_id == param_id) {
          clean_label = p.name;
          break;
        }
      }
      if (clean_label.empty()) clean_label = "Param " + std::to_string(param_id);
    }
    extfx_meta_[s.inst_idx].quick_knobs[knob_idx] = {
        true, param_id, clean_label, nv, ef->format_param_value(param_id, nv)};
    s.params[dsp::slot_param::kExtFxQuick0 + knob_idx] = std::clamp(nv * 100.0, 0.0, 100.0);
    ef->set_quick_knob_target(knob_idx, true, param_id, nv);
    save_extfx_plugin_mapping_locked(extfx_meta_[s.inst_idx]);
    sync_slot_at_index_into_clap_params_locked(idx, true);
    mark_rig_modified_locked();
  }

  void clear_external_quick_knob(int32_t slot_uid, size_t knob_idx) override {
    if (knob_idx >= extfx::kMaxQuickKnobs) return;
    std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
    const int idx = chain_snap_.find_index_by_uid(slot_uid);
    if (idx < 0) return;
    auto& s = chain_snap_.slots[static_cast<size_t>(idx)];
    if (s.type != dsp::ModuleType::kExternalFx || s.inst_idx >= dsp::kMaxFxSlots) return;
    extfx_meta_[s.inst_idx].quick_knobs[knob_idx] = extfx::QuickKnobBinding{};
    s.params[dsp::slot_param::kExtFxQuick0 + knob_idx] = 50.0;
    if (auto* ef = dsp_.modular_chain().ext_fx_slot(s.inst_idx)) {
      ef->set_quick_knob_target(knob_idx, false, 0, 0.5);
    }
    save_extfx_plugin_mapping_locked(extfx_meta_[s.inst_idx]);
    mark_rig_modified_locked();
  }

  void swap_external_quick_knobs(int32_t slot_uid, size_t a, size_t b) override {
    if (a >= extfx::kMaxQuickKnobs || b >= extfx::kMaxQuickKnobs || a == b) return;
    std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
    const int idx = chain_snap_.find_index_by_uid(slot_uid);
    if (idx < 0) return;
    auto& s = chain_snap_.slots[static_cast<size_t>(idx)];
    if (s.type != dsp::ModuleType::kExternalFx || s.inst_idx >= dsp::kMaxFxSlots) return;
    auto& meta = extfx_meta_[s.inst_idx];
    std::swap(meta.quick_knobs[a], meta.quick_knobs[b]);
    std::swap(s.params[dsp::slot_param::kExtFxQuick0 + a],
              s.params[dsp::slot_param::kExtFxQuick0 + b]);
    if (auto* ef = dsp_.modular_chain().ext_fx_slot(s.inst_idx)) {
      for (size_t qi : {a, b}) {
        const auto& qb = meta.quick_knobs[qi];
        ef->set_quick_knob_target(qi, qb.bound, qb.param_id, qb.norm_val);
      }
    }
    save_extfx_plugin_mapping_locked(meta);
    sync_slot_at_index_into_clap_params_locked(idx, true);
    mark_rig_modified_locked();
    if (gui_view_) gui_view_->request_redraw();
  }

  void set_external_pedal_color(int32_t slot_uid, uint8_t color_idx) override {
    std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
    const int idx = chain_snap_.find_index_by_uid(slot_uid);
    if (idx < 0) return;
    const auto& s = chain_snap_.slots[static_cast<size_t>(idx)];
    if (s.type != dsp::ModuleType::kExternalFx || s.inst_idx >= dsp::kMaxFxSlots) return;
    extfx_meta_[s.inst_idx].color_idx = static_cast<uint8_t>(color_idx % 6u);
    save_extfx_plugin_mapping_locked(extfx_meta_[s.inst_idx]);
    mark_rig_modified_locked();
    if (gui_view_) gui_view_->request_redraw();
  }

  void toggle_external_plugin_favorite(const std::string& uid) override {
    extfx_catalog_.toggle_favorite_uid(uid);
    if (gui_view_) gui_view_->request_redraw();
  }

  std::filesystem::path saved_extfx_pedals_path() const {
    return extfx_catalog_.cache_path().parent_path() / "extfx_pedals.json";
  }

  std::vector<extfx::SavedExternalPedal> load_saved_extfx_pedals_locked() {
    if (saved_extfx_pedals_loaded_) return saved_extfx_pedals_cache_;
    saved_extfx_pedals_loaded_ = true;
    saved_extfx_pedals_cache_.clear();
    std::ifstream ifs(saved_extfx_pedals_path());
    if (!ifs.is_open()) return saved_extfx_pedals_cache_;
    const auto root = nlohmann::json::parse(ifs, nullptr, false);
    if (!root.is_array()) return saved_extfx_pedals_cache_;
    for (const auto& item : root) {
      if (!item.is_object()) continue;
      extfx::SavedExternalPedal sp;
      sp.id = item.value("id", "");
      sp.name = item.value("name", "");
      sp.format = extfx::format_from_string(item.value("format", "vst3"));
      sp.uid = item.value("uid", "");
      sp.plugin_name = item.value("plugin_name", "");
      sp.vendor = item.value("vendor", "");
      sp.path = item.value("path", "");
      sp.state_b64 = item.value("state_b64", "");
      sp.color_idx = static_cast<uint8_t>(std::clamp(item.value("color_idx", 0), 0, 5));
      sp.phase_invert = item.value("phase_invert", false);
      sp.params = {0.0, 100.0, 0.0, 50.0, 50.0, 50.0, 50.0, 50.0, 50.0};
      if (item.contains("params") && item["params"].is_array()) {
        for (size_t i = 0; i < item["params"].size() && i < sp.params.size(); ++i) {
          if (item["params"][i].is_number()) sp.params[i] = item["params"][i].get<double>();
        }
      }
      if (item.contains("quick_knobs") && item["quick_knobs"].is_array()) {
        for (size_t qk = 0; qk < item["quick_knobs"].size() && qk < extfx::kMaxQuickKnobs; ++qk) {
          const auto& qi = item["quick_knobs"][qk];
          if (!qi.is_object()) continue;
          sp.quick_knobs[qk].bound = qi.value("bound", false);
          sp.quick_knobs[qk].param_id = qi.value("param_id", uint32_t{0});
          sp.quick_knobs[qk].label = qi.value("label", "");
        }
      }
      if (!sp.id.empty() && !sp.name.empty()) {
        saved_extfx_pedals_cache_.push_back(std::move(sp));
      }
    }
    return saved_extfx_pedals_cache_;
  }

  void persist_saved_extfx_pedals_locked() const {
    ++saved_extfx_pedals_rev_;
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& sp : saved_extfx_pedals_cache_) {
      nlohmann::json parr = nlohmann::json::array();
      for (double v : sp.params) parr.push_back(v);
      nlohmann::json qarr = nlohmann::json::array();
      for (size_t qk = 0; qk < extfx::kMaxQuickKnobs; ++qk) {
        qarr.push_back({
            {"bound", sp.quick_knobs[qk].bound},
            {"param_id", sp.quick_knobs[qk].param_id},
            {"label", sp.quick_knobs[qk].label},
        });
      }
      arr.push_back({
          {"id", sp.id},
          {"name", sp.name},
          {"format", extfx::format_to_string(sp.format)},
          {"uid", sp.uid},
          {"plugin_name", sp.plugin_name},
          {"vendor", sp.vendor},
          {"path", sp.path},
          {"state_b64", sp.state_b64},
          {"color_idx", static_cast<int>(sp.color_idx % 6u)},
          {"phase_invert", sp.phase_invert},
          {"params", std::move(parr)},
          {"quick_knobs", std::move(qarr)},
      });
    }
    const auto p = saved_extfx_pedals_path();
    std::error_code ec;
    std::filesystem::create_directories(p.parent_path(), ec);
    std::ofstream ofs(p);
    if (ofs.is_open()) ofs << arr.dump(2);
  }

  bool save_external_as_pedal(int32_t slot_uid, const std::string& name) override {
    std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
    load_saved_extfx_pedals_locked();
    const int idx = chain_snap_.find_index_by_uid(slot_uid);
    if (idx < 0) return false;
    const auto& s = chain_snap_.slots[static_cast<size_t>(idx)];
    if (s.type != dsp::ModuleType::kExternalFx || s.inst_idx >= dsp::kMaxFxSlots) return false;
    const auto& meta = extfx_meta_[s.inst_idx];
    if (meta.status != extfx::ExternalSlotStatus::kLoaded) return false;

    extfx::SavedExternalPedal sp;
    sp.name = name.empty() ? (meta.name.empty() ? "Saved VST3 Pedal" : meta.name) : name;
    sp.id = "extp_" + std::to_string(
                          std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::system_clock::now().time_since_epoch())
                              .count());
    sp.format = meta.format;
    sp.uid = meta.uid;
    sp.plugin_name = meta.name;
    sp.vendor = meta.vendor;
    sp.path = meta.path;
    sp.color_idx = meta.color_idx % 6u;
    sp.phase_invert = s.toggles[0];
    if (auto* ef = dsp_.modular_chain().ext_fx_slot(s.inst_idx); ef && ef->has_backend()) {
      sp.state_b64 = ef->save_state_base64();
    } else {
      sp.state_b64 = meta.state_b64;
    }
    for (size_t i = 0; i < sp.params.size(); ++i) sp.params[i] = s.params[i];
    sp.quick_knobs = meta.quick_knobs;

    saved_extfx_pedals_cache_.push_back(std::move(sp));
    persist_saved_extfx_pedals_locked();
    if (gui_view_) gui_view_->request_redraw();
    return true;
  }

  bool load_saved_external_pedal(const std::string& pedal_id, int insert_gap_idx) override {
    extfx::SavedExternalPedal sp;
    {
      std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
      load_saved_extfx_pedals_locked();
      bool found = false;
      for (const auto& item : saved_extfx_pedals_cache_) {
        if (item.id == pedal_id) {
          sp = item;
          found = true;
          break;
        }
      }
      if (!found) return false;
    }
    const int32_t new_uid = add_chain_module(dsp::ModuleType::kExternalFx, insert_gap_idx);
    if (new_uid <= 0) return false;

    extfx::ExternalPluginEntry entry;
    entry.format = sp.format;
    entry.uid = sp.uid;
    entry.name = sp.plugin_name.empty() ? sp.name : sp.plugin_name;
    entry.vendor = sp.vendor;
    entry.path = sp.path;
    if (!load_external_plugin(new_uid, entry)) {
      return false;
    }
    std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
    const int idx = chain_snap_.find_index_by_uid(new_uid);
    if (idx < 0) return false;
    auto& s = chain_snap_.slots[static_cast<size_t>(idx)];
    if (s.type != dsp::ModuleType::kExternalFx || s.inst_idx >= dsp::kMaxFxSlots) return false;
    auto& meta = extfx_meta_[s.inst_idx];
    meta.color_idx = sp.color_idx % 6u;
    s.toggles[0] = sp.phase_invert;
    for (size_t i = 0; i < sp.params.size(); ++i) s.params[i] = sp.params[i];
    if (auto* ef = dsp_.modular_chain().ext_fx_slot(s.inst_idx); ef && ef->has_backend()) {
      if (!sp.state_b64.empty()) {
        ef->restore_state_base64(sp.state_b64);
      }
      for (size_t qk = 0; qk < extfx::kMaxQuickKnobs; ++qk) {
        if (sp.quick_knobs[qk].bound) {
          const double nv = std::clamp(s.params[dsp::slot_param::kExtFxQuick0 + qk] / 100.0, 0.0, 1.0);
          meta.quick_knobs[qk] = {true, sp.quick_knobs[qk].param_id, sp.quick_knobs[qk].label, nv,
                                  ef->format_param_value(sp.quick_knobs[qk].param_id, nv)};
          ef->set_quick_knob_target(qk, true, sp.quick_knobs[qk].param_id, nv);
        } else {
          meta.quick_knobs[qk] = extfx::QuickKnobBinding{};
          ef->set_quick_knob_target(qk, false, 0, 0.5);
        }
      }
    }
    mark_rig_modified_locked();
    dsp_.publish_chain_plan(chain_snap_);
    if (!active_.load(std::memory_order_acquire)) dsp_.pull_published_plan_no_xfade();
    if (gui_view_) gui_view_->request_redraw();
    return true;
  }

  bool rename_saved_external_pedal(const std::string& pedal_id,
                                   const std::string& new_name) override {
    if (new_name.empty()) return false;
    std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
    load_saved_extfx_pedals_locked();
    for (auto& sp : saved_extfx_pedals_cache_) {
      if (sp.id == pedal_id) {
        sp.name = new_name;
        persist_saved_extfx_pedals_locked();
        if (gui_view_) gui_view_->request_redraw();
        return true;
      }
    }
    return false;
  }

  bool duplicate_saved_external_pedal(const std::string& pedal_id) override {
    std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
    load_saved_extfx_pedals_locked();
    for (const auto& sp : saved_extfx_pedals_cache_) {
      if (sp.id == pedal_id) {
        extfx::SavedExternalPedal copy = sp;
        static std::atomic<uint32_t> s_dup_seq{0};
        copy.id = "extp_" +
                  std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(
                                     std::chrono::system_clock::now().time_since_epoch())
                                     .count()) +
                  "_" + std::to_string(++s_dup_seq);
        copy.name = sp.name + " Copy";
        saved_extfx_pedals_cache_.push_back(std::move(copy));
        persist_saved_extfx_pedals_locked();
        if (gui_view_) gui_view_->request_redraw();
        return true;
      }
    }
    return false;
  }

  void set_saved_external_pedal_color(const std::string& pedal_id, uint8_t color_idx) override {
    std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
    load_saved_extfx_pedals_locked();
    for (auto& sp : saved_extfx_pedals_cache_) {
      if (sp.id == pedal_id) {
        sp.color_idx = color_idx % 6u;
        persist_saved_extfx_pedals_locked();
        if (gui_view_) gui_view_->request_redraw();
        return;
      }
    }
  }

  void delete_saved_external_pedal(const std::string& pedal_id) override {
    std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
    load_saved_extfx_pedals_locked();
    saved_extfx_pedals_cache_.erase(
        std::remove_if(saved_extfx_pedals_cache_.begin(), saved_extfx_pedals_cache_.end(),
                       [&](const auto& sp) { return sp.id == pedal_id; }),
        saved_extfx_pedals_cache_.end());
    persist_saved_extfx_pedals_locked();
    if (gui_view_) gui_view_->request_redraw();
  }

  bool request_add_custom_vst3_dir() override {
    if (!gui_view_) return false;
    std::string chosen;
    if (!gui_view_->open_directory_dialog("Choose VST3 Plugin Folder", chosen) || chosen.empty()) {
      return false;
    }
    extfx_catalog_.add_custom_vst3_dir(std::filesystem::path(chosen));
    extfx_catalog_.start_async_rescan(true);
    if (gui_view_) gui_view_->request_redraw();
    return true;
  }

  void save_extfx_plugin_mapping_locked(const extfx::ExternalSlotMeta& meta) {
    if (meta.uid.empty()) return;
    const std::filesystem::path map_path =
        extfx_catalog_.cache_path().parent_path() / "extfx_mappings.json";
    nlohmann::json root = nlohmann::json::object();
    {
      std::ifstream ifs(map_path);
      if (ifs.is_open()) {
        auto parsed = nlohmann::json::parse(ifs, nullptr, false);
        if (parsed.is_object()) root = std::move(parsed);
      }
    }
    nlohmann::json qarr = nlohmann::json::array();
    for (size_t qk = 0; qk < extfx::kMaxQuickKnobs; ++qk) {
      qarr.push_back({
          {"bound", meta.quick_knobs[qk].bound},
          {"param_id", meta.quick_knobs[qk].param_id},
          {"label", meta.quick_knobs[qk].label},
      });
    }
    root[meta.uid] = {
        {"color_idx", static_cast<int>(meta.color_idx % 6u)},
        {"quick_knobs", std::move(qarr)},
    };
    std::error_code ec;
    std::filesystem::create_directories(map_path.parent_path(), ec);
    std::ofstream ofs(map_path);
    if (ofs.is_open()) ofs << root.dump(2);
  }

  void clear_custom_file(ui::CustomSlot slot) override {
    {
      std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
      const bool is_b = is_dual_enabled_atomic() && (active_edit_chain_ == 1);
      if (is_b) {
        switch (slot) {
          case ui::CustomSlot::kCompNam:
            comp_b_nam_path_.clear();
            dsp_.clear_chain_b_comp_nam();
            if (const int idx = chain_b_snap_.find_first_index(dsp::ModuleType::kComp); idx >= 0) {
              slot_b_custom_path_by_uid_.erase(chain_b_snap_.slots[static_cast<size_t>(idx)].uid);
            }
            break;
          case ui::CustomSlot::kDriveNam:
            drive_b_nam_path_.clear();
            dsp_.clear_chain_b_drive_nam();
            if (const int idx = chain_b_snap_.find_first_index(dsp::ModuleType::kDrive); idx >= 0) {
              const auto& ds = chain_b_snap_.slots[static_cast<size_t>(idx)];
              slot_b_custom_path_by_uid_.erase(ds.uid);
              if (ds.mode >= 5 && assets::factory_drive_count() > 0) {
                const size_t di =
                    std::min(static_cast<size_t>(ds.mode - 5), assets::factory_drive_count() - 1);
                dsp_.load_chain_b_drive_embedded(di, ds.inst_idx);
              }
            }
            break;
          case ui::CustomSlot::kAmpNam: {
            nam_b_model_path_.clear();
            apply_amp_full_rig_cab_policy_chain_b_locked(false);
            int32_t a_idx = 0;
            if (const int ai = chain_b_snap_.find_first_index(dsp::ModuleType::kAmp); ai >= 0) {
              a_idx = std::max<int32_t>(0, chain_b_snap_.slots[static_cast<size_t>(ai)].asset_idx);
            }
            if (assets::factory_amp_count() > 0) {
              const size_t amp_idx =
                  std::min(static_cast<size_t>(a_idx), assets::factory_amp_count() - 1);
              if (dsp_.load_chain_b_nam_embedded(amp_idx)) {
                loaded_b_amp_idx_ = amp_idx;
              }
            }
            break;
          }
          case ui::CustomSlot::kCabAIr: {
            cab_b_a_ir_path_.clear();
            int32_t c_idx = 0;
            if (const int ci = chain_b_snap_.find_first_index(dsp::ModuleType::kCab); ci >= 0) {
              c_idx = std::max<int32_t>(0, chain_b_snap_.slots[static_cast<size_t>(ci)].asset_idx);
            }
            if (assets::factory_ir_count() > 0) {
              const size_t ir_idx =
                  std::min(static_cast<size_t>(c_idx), assets::factory_ir_count() - 1);
              if (dsp_.load_chain_b_cab_a_embedded(ir_idx)) {
                loaded_b_cab_a_idx_ = ir_idx;
              }
            }
            break;
          }
          case ui::CustomSlot::kCabBIr: {
            cab_b_b_ir_path_.clear();
            int32_t c_idx = 0;
            if (const int ci = chain_b_snap_.find_first_index(dsp::ModuleType::kCab); ci >= 0) {
              c_idx = std::max<int32_t>(0, chain_b_snap_.slots[static_cast<size_t>(ci)].asset_idx_b);
            }
            if (assets::factory_ir_count() > 0) {
              const size_t ir_idx =
                  std::min(static_cast<size_t>(c_idx), assets::factory_ir_count() - 1);
              if (dsp_.load_chain_b_cab_b_embedded(ir_idx)) {
                loaded_b_cab_b_idx_ = ir_idx;
              }
            }
            break;
          }
          case ui::CustomSlot::kReverbIr:
            reverb_b_ir_path_.clear();
            dsp_.clear_chain_b_reverb_ir();
            if (const int idx = chain_b_snap_.find_first_index(dsp::ModuleType::kReverb); idx >= 0) {
              chain_b_snap_.slots[static_cast<size_t>(idx)].seg = 0;
            }
            break;
        }
        if (!active_.load(std::memory_order_acquire)) {
          dsp_.commit_pending_assets();
        }
        publish_chain_b_locked();
        preset_dirty_.store(true, std::memory_order_relaxed);
        return;
      }

      switch (slot) {
        case ui::CustomSlot::kCompNam:
          comp_nam_path_.clear();
          ext_path_active_mask_.fetch_and(static_cast<uint8_t>(~kDirtyCompNam),
                                           std::memory_order_release);
          dsp_.clear_comp_nam();
          break;
        case ui::CustomSlot::kDriveNam:
          drive_nam_path_.clear();
          ext_path_active_mask_.fetch_and(static_cast<uint8_t>(~kDirtyDriveNam),
                                           std::memory_order_release);
          dsp_.clear_drive_nam();
          sync_drive_embedded_locked();
          break;
        case ui::CustomSlot::kAmpNam: {
          nam_model_path_.clear();
          ext_path_active_mask_.fetch_and(static_cast<uint8_t>(~kDirtyAmp),
                                           std::memory_order_release);
          apply_amp_full_rig_cab_policy_locked(false);
          const size_t amp_idx = param_index_clamped(kParamAmpModel, assets::factory_amp_count());
          if (dsp_.load_nam_embedded(amp_idx)) {
            loaded_amp_idx_ = amp_idx;
          }
          break;
        }
        case ui::CustomSlot::kCabAIr: {
          cab_a_ir_path_.clear();
          ext_path_active_mask_.fetch_and(static_cast<uint8_t>(~kDirtyCabA),
                                           std::memory_order_release);
          const size_t ir_idx = param_index_clamped(kParamCabAIr, assets::factory_ir_count());
          if (dsp_.load_cab_a_embedded(ir_idx)) {
            loaded_cab_a_idx_ = ir_idx;
          }
          break;
        }
        case ui::CustomSlot::kCabBIr: {
          cab_b_ir_path_.clear();
          ext_path_active_mask_.fetch_and(static_cast<uint8_t>(~kDirtyCabB),
                                           std::memory_order_release);
          const size_t ir_idx = param_index_clamped(kParamCabBIr, assets::factory_ir_count());
          if (dsp_.load_cab_b_embedded(ir_idx)) {
            loaded_cab_b_idx_ = ir_idx;
          }
          break;
        }
        case ui::CustomSlot::kReverbIr:
          reverb_ir_path_.clear();
          ext_path_active_mask_.fetch_and(static_cast<uint8_t>(~kDirtyReverbIr),
                                           std::memory_order_release);
          dsp_.clear_reverb_ir();
          if (const int idx = chain_snap_.find_first_index(dsp::ModuleType::kReverb); idx >= 0) {
            chain_snap_.slots[static_cast<size_t>(idx)].seg = 0;
            dsp_.publish_chain_plan(chain_snap_);
            if (!active_.load(std::memory_order_acquire)) dsp_.pull_published_plan_no_xfade();
          }
          break;
      }
      if (!active_.load(std::memory_order_acquire)) {
        dsp_.commit_pending_assets();
      }
    }
    preset_dirty_.store(true, std::memory_order_relaxed);
  }

  void request_open_file_dialog(ui::CustomSlot slot) override {
    if (!gui_view_) return;
    std::vector<std::string> chosen;
    if (!gui_view_->open_files_dialog(slot, chosen) || chosen.empty()) {
      return;
    }
    std::error_code ec;
    const bool single_file =
        (chosen.size() == 1u) && !std::filesystem::is_directory(std::filesystem::path(chosen[0]), ec);
    if (single_file) {
      // Load in-place so Browse... preserves the external folder's sibling context for '<' / '>'
      load_custom_file_impl(slot, chosen[0], /*copy_external_to_lib=*/false);
    } else {
      int n_nams = 0;
      int n_irs = 0;
      const auto imported = import_user_files_batch(chosen, n_nams, n_irs);
      const bool is_cab_slot = (slot == ui::CustomSlot::kCabAIr || slot == ui::CustomSlot::kCabBIr);
      const bool wants_ir = (slot == ui::CustomSlot::kReverbIr);
      for (const auto& sp : imported) {
        std::string ext = std::filesystem::path(sp).extension().string();
        for (char& ch : ext) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        const bool is_ir_file = (ext == ".wav");
        const bool is_nam_file = (ext == ".nam" || ext == ".json");
        if (is_cab_slot ? (is_ir_file || is_nam_file) : (is_ir_file == wants_ir)) {
          load_custom_file(slot, sp);
          break;
        }
      }
    }
    if (gui_view_) {
      gui_view_->request_redraw();
    }
  }

  void request_open_presets_folder() override {
    if (gui_view_) {
      gui_view_->open_folder(presets_root_dir());
    }
  }

  void request_open_user_data_folder() override {
    if (gui_view_) {
      std::error_code ec;
      const auto root = user_asset_library_.root_dir();
      std::filesystem::create_directories(root, ec);
      gui_view_->open_folder(root.string());
    }
  }

  void request_open_help_url() override {
    assets::detail::platform_open_browser("https://namstage.com");
  }

  void request_open_user_guide() override {
    const std::string pdf = assets::detail::platform_find_user_guide_pdf();
    if (!pdf.empty() && assets::detail::platform_open_file(pdf)) {
      return;
    }
    assets::detail::platform_open_browser("https://github.com/Reapertips/namstage/releases/latest");
  }

  void request_open_feedback_url() override {
    assets::detail::platform_open_browser("https://github.com/Reapertips/namstage/issues/new");
  }

  bool request_copy_system_info() override {
    ui::UiSnapshot s{};
    read_snapshot(s);
    std::ostringstream os;
    os << "NamStage v" << s.plugin_version << " (" << s.plugin_format << ")\n";
    os << "Platform: " << s.platform_arch << "\n";
    if (host_ && host_->name && *host_->name && !s.is_standalone) {
      os << "Host: " << host_->name;
      if (host_->version && *host_->version) os << " " << host_->version;
      os << "\n";
    }
    os << "Audio: " << s.active_sample_rate_hz << " Hz, " << s.active_buffer_size_samples
       << " smp, ";
    const float cores = static_cast<float>(std::max(1u, std::thread::hardware_concurrency()));
    char lat_buf[64]{};
    std::snprintf(lat_buf, sizeof(lat_buf), "%.1f ms, CPU %.1f%% (%.1f%% 1-core)",
                  s.roundtrip_latency_ms, s.dsp_cpu_pct / cores, s.dsp_cpu_pct);
    os << lat_buf << "\n";
    os << "UI Zoom: " << static_cast<int>(std::lround((s.ui_zoom / ui::kUiZoomBaseline) * 100.0f)) << "%\n";
    os << "Active Preset: " << (s.active_preset_name.empty() ? "(none)" : s.active_preset_name)
       << "\n";
    if (!s.custom_amp_nam_name.empty()) {
      os << "Amp NAM: " << s.custom_amp_nam_name << "\n";
    }
    if (!s.custom_cab_a_ir_name.empty()) {
      os << "Cab A IR: " << s.custom_cab_a_ir_name << "\n";
    }
    if (!s.custom_cab_b_ir_name.empty()) {
      os << "Cab B IR: " << s.custom_cab_b_ir_name << "\n";
    }
    return assets::detail::platform_copy_to_clipboard(os.str());
  }

  void request_check_for_updates() override {
    release_checker_.check_now(
        user_asset_library_.root_dir(),
        [this](int64_t checked_unix, bool should_persist) {
          if (should_persist) {
            last_update_check_unix_.store(checked_unix, std::memory_order_relaxed);
            save_ui_prefs();
          }
          update_check_seq_.fetch_add(1, std::memory_order_acq_rel);
        },
        [this]() {
          pending_bg_redraw_.store(true, std::memory_order_release);
        });
  }

  void set_update_auto_check(bool enabled) override {
    auto_check_updates_.store(enabled, std::memory_order_relaxed);
    save_ui_prefs();
  }

  void dismiss_update_version(const std::string& version) override {
    if (version.empty()) return;
    {
      std::lock_guard<std::mutex> lk(update_prefs_mutex_);
      if (dismissed_update_version_ == version) return;
      dismissed_update_version_ = version;
    }
    save_ui_prefs();
  }

  void request_open_update_page() override {
    const auto rel = release_checker_.snapshot();
    const std::string url =
        rel.info_url.empty() ? assets::ReleaseChecker::default_release_page_url() : rel.info_url;
    assets::detail::platform_open_browser(url);
  }

  void set_cpu_profile_enabled(bool enabled) override {
    cpu_profile_enabled_.store(enabled, std::memory_order_relaxed);
    dsp_.set_cpu_profile_enabled(enabled);
  }

  bool export_rig_bundle(const std::string& bundle_path, std::string& out_error) override {
    if (bundle_path.empty()) {
      out_error = "Bundle path is empty.";
      return false;
    }
    nlohmann::json state_j;
    std::string pname;
    std::vector<assets::BundleExternalPluginRef> ext_refs;
    {
      std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
      state_j = serialize_state_to_json();
      pname = active_preset_name_;
      for (uint8_t i = 0; i < chain_snap_.count && i < dsp::kMaxChainItems; ++i) {
        const auto& s = chain_snap_.slots[i];
        if (s.type == dsp::ModuleType::kExternalFx && s.inst_idx < dsp::kMaxFxSlots) {
          const auto& meta = extfx_meta_[s.inst_idx];
          if (meta.format != extfx::ExternalPluginFormat::kNone) {
            ext_refs.push_back({
                extfx::format_to_string(meta.format),
                meta.name,
                meta.vendor,
                meta.uid,
            });
          }
        }
      }
    }
    return assets::export_rig_bundle_to_file(std::filesystem::path(bundle_path), state_j, pname,
                                             "NamStage User", ext_refs, out_error);
  }

  bool import_rig_bundle(const std::string& bundle_path,
                         std::vector<std::string>& out_missing_plugins,
                         std::string& out_preset_name,
                         std::string& out_error) override {
    return import_rig_bundle_impl(bundle_path, {}, out_missing_plugins, out_preset_name, out_error,
                                  nullptr);
  }

  bool import_rig_bundle_impl(const std::string& bundle_path,
                              const std::string& community_rig_id,
                              std::vector<std::string>& out_missing_plugins,
                              std::string& out_preset_name,
                              std::string& out_error,
                              bool* out_already_existed) {
    out_missing_plugins.clear();
    out_preset_name.clear();
    out_error.clear();
    if (out_already_existed) *out_already_existed = false;
    if (bundle_path.empty()) {
      out_error = "Bundle path is empty.";
      return false;
    }

    assets::RigBundleImportResult res;
    {
      std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
      res = assets::import_rig_bundle_from_file(std::filesystem::path(bundle_path),
                                                user_asset_library_);
    }
    if (!res.ok) {
      out_error = res.error.empty() ? "Could not import .namrig bundle." : res.error;
      return false;
    }

    std::string target_folder =
        res.preset_json.value("active_preset_folder", std::string("Clean"));
    const std::string pname_base =
        res.preset_name.empty() ? std::filesystem::path(bundle_path).stem().string()
                                : res.preset_name;
    std::string pname;
    std::string new_id;
    const auto* existing =
        preset_manager_.find_identical_user_preset(res.preset_json, community_rig_id);
    if (existing != nullptr) {
      if (out_already_existed) *out_already_existed = true;
      new_id = existing->id;
      pname = existing->name;
      target_folder = existing->folder;
      res.preset_json["active_preset_id"] = new_id;
      res.preset_json["active_preset_folder"] = target_folder;
      res.preset_json["active_preset_name"] = pname;
      res.preset_json["preset_dirty"] = false;
    } else {
      pname = preset_manager_.unique_preset_name(target_folder, pname_base);
      const std::string ptag = res.preset_json.value("active_preset_tag", std::string{});
      if (!community_rig_id.empty()) {
        if (!res.preset_json.contains("preset_meta") || !res.preset_json["preset_meta"].is_object()) {
          res.preset_json["preset_meta"] = nlohmann::json::object();
        }
        res.preset_json["preset_meta"]["community_rig_id"] = community_rig_id;
      }
      std::string save_err;
      if (!preset_manager_.save_user_preset(target_folder, pname, ptag, res.preset_json, new_id,
                                            save_err, /*allow_overwrite=*/false)) {
        new_id.clear();
      } else {
        res.preset_json["active_preset_id"] = new_id;
        res.preset_json["active_preset_folder"] = target_folder;
        res.preset_json["active_preset_name"] = pname;
        res.preset_json["preset_dirty"] = false;
      }
    }

    if (!apply_state_json(res.preset_json, /*respect_locks=*/false, /*from_preset_load=*/true,
                          new_id)) {
      out_error = "Failed to apply imported rig state.";
      return false;
    }
    clear_community_audition_state();

    {
      std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
      for (uint8_t i = 0; i < chain_snap_.count && i < dsp::kMaxChainItems; ++i) {
        const auto& s = chain_snap_.slots[i];
        if (s.type == dsp::ModuleType::kExternalFx && s.inst_idx < dsp::kMaxFxSlots) {
          const auto& meta = extfx_meta_[s.inst_idx];
          if (meta.format != extfx::ExternalPluginFormat::kNone &&
              (meta.status == extfx::ExternalSlotStatus::kMissing ||
               meta.status == extfx::ExternalSlotStatus::kError)) {
            out_missing_plugins.push_back(meta.name.empty() ? meta.uid : meta.name);
          }
        }
      }
    }
    preset_rev_.fetch_add(1u, std::memory_order_relaxed);
    out_preset_name = pname;
    if (gui_view_) gui_view_->request_redraw();
    return true;
  }

  bool export_rig_bundle_for_preset(const std::string& preset_id,
                                    const std::string& bundle_path,
                                    std::string& out_error) override {
    if (preset_id.empty()) return export_rig_bundle(bundle_path, out_error);
    {
      std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
      if (preset_id == active_preset_id_) {
        return export_rig_bundle(bundle_path, out_error);
      }
    }
    const auto* e = preset_manager_.find_by_id(preset_id);
    if (!e) {
      out_error = "Preset not found.";
      return false;
    }
    nlohmann::json state_j;
    if (e->is_factory) {
      if (e->factory_index < 0) {
        out_error = "Invalid factory preset.";
        return false;
      }
      state_j = serialize_master_preset_to_json(static_cast<size_t>(e->factory_index));
    } else {
      if (!preset_manager_.load_user_preset_json(preset_id, state_j, out_error)) {
        return false;
      }
    }
    std::vector<assets::BundleExternalPluginRef> ext_refs;
    if (state_j.contains("chain") && state_j["chain"].is_array()) {
      for (const auto& item : state_j["chain"]) {
        if (!item.is_object() || !item.contains("ext_fx") || !item["ext_fx"].is_object()) continue;
        const auto& ef = item["ext_fx"];
        assets::BundleExternalPluginRef r{};
        r.format = ef.value("format", std::string());
        r.name = ef.value("name", std::string());
        r.vendor = ef.value("vendor", std::string());
        r.uid = ef.value("uid", std::string());
        if (!r.name.empty()) ext_refs.push_back(std::move(r));
      }
    }
    return assets::export_rig_bundle_to_file(std::filesystem::path(bundle_path), state_j, e->name,
                                             {}, ext_refs, out_error);
  }

  bool request_export_rig_bundle_dialog(std::string& out_bundle_name,
                                        std::string& out_error) override {
    out_bundle_name.clear();
    out_error.clear();
    if (!gui_view_) return false;
    std::string def_name;
    {
      std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
      def_name = assets::PresetManager::sanitize_filename(active_preset_name_);
    }
    std::string chosen;
    if (!gui_view_->save_bundle_dialog(def_name, chosen) || chosen.empty()) {
      return false;
    }
    if (!export_rig_bundle(chosen, out_error)) {
      return false;
    }
    out_bundle_name = std::filesystem::path(chosen).filename().string();
    return true;
  }

  bool request_export_rig_bundle_dialog_for_preset(const std::string& preset_id,
                                                   std::string& out_bundle_name,
                                                   std::string& out_error) override {
    out_bundle_name.clear();
    out_error.clear();
    if (!gui_view_) return false;
    std::string def_name = "Preset";
    {
      std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
      if (const auto* e = preset_manager_.find_by_id(preset_id)) {
        def_name = assets::PresetManager::sanitize_filename(e->name);
      }
    }
    std::string chosen;
    if (!gui_view_->save_bundle_dialog(def_name, chosen) || chosen.empty()) {
      return false;
    }
    if (!export_rig_bundle_for_preset(preset_id, chosen, out_error)) {
      return false;
    }
    out_bundle_name = std::filesystem::path(chosen).filename().string();
    return true;
  }

  bool request_import_rig_bundle_dialog(std::vector<std::string>& out_missing_plugins,
                                        std::string& out_preset_name,
                                        std::string& out_error) override {
    out_missing_plugins.clear();
    out_preset_name.clear();
    out_error.clear();
    if (!gui_view_) return false;
    std::string chosen;
    if (!gui_view_->open_bundle_dialog(chosen) || chosen.empty()) {
      return false;
    }
    return import_rig_bundle(chosen, out_missing_plugins, out_preset_name, out_error);
  }

  void request_open_assets_folder(bool is_ir) override {
    if (gui_view_) {
      const auto dir = is_ir ? user_asset_library_.irs_dir() : user_asset_library_.nams_dir();
      gui_view_->open_folder(dir.string());
    }
  }

  void request_reveal_file_in_finder(const std::string& path) override {
    if (gui_view_ && !path.empty()) {
      gui_view_->reveal_in_finder(path);
    }
  }

  // MIDI Mapping overrides
  void start_midi_learn_preset(const std::string& preset_id, const std::string& preset_name,
                               const std::string& preset_category) override {
    midi_map_.start_learn_preset(preset_id, preset_name, preset_category);
    if (gui_view_) gui_view_->request_redraw();
  }

  void start_midi_learn_action(midi::MidiTargetKind kind, const std::string& label) override {
    midi_map_.start_learn_action(kind, label);
    if (gui_view_) gui_view_->request_redraw();
  }

  void start_midi_learn_slot(int32_t slot_uid, const std::string& slot_label) override {
    midi_map_.start_learn_slot(slot_uid, slot_label);
    if (gui_view_) gui_view_->request_redraw();
  }

  void start_midi_learn_slot_typed(int32_t slot_uid, uint8_t module_type,
                                   const std::string& slot_label) override {
    midi_map_.start_learn_slot(slot_uid, module_type, slot_label);
    if (gui_view_) gui_view_->request_redraw();
  }

  void start_midi_learn_param(uint32_t param_id, int32_t slot_uid, uint8_t module_type,
                              int slot_param_idx, double min_val, double max_val,
                              const std::string& label) override {
    midi_map_.start_learn_param(param_id, slot_uid, module_type, slot_param_idx, min_val, max_val,
                                label);
    if (gui_view_) gui_view_->request_redraw();
  }

  void cancel_midi_learn() override {
    midi_map_.cancel_learn();
    if (gui_view_) gui_view_->request_redraw();
  }

  void bind_preset_to_midi_note(int midi_note, const std::string& preset_id,
                                const std::string& preset_name,
                                const std::string& preset_category) override {
    midi_map_.bind_preset_to_note(midi_note, preset_id, preset_name, preset_category);
    if (gui_view_) gui_view_->request_redraw();
  }

  void bind_action_to_midi_note(int midi_note, midi::MidiTargetKind kind,
                                const std::string& label) override {
    midi_map_.bind_action_to_note(midi_note, kind, label);
    if (gui_view_) gui_view_->request_redraw();
  }

  void clear_midi_note(int midi_note) override {
    midi_map_.clear_note(midi_note);
    if (gui_view_) gui_view_->request_redraw();
  }

  void clear_preset_midi(const std::string& preset_id) override {
    midi_map_.clear_preset(preset_id);
    if (gui_view_) gui_view_->request_redraw();
  }

  void clear_slot_midi(int32_t slot_uid) override {
    midi_map_.clear_slot(slot_uid);
    if (gui_view_) gui_view_->request_redraw();
  }

  void clear_action_midi(midi::MidiTargetKind kind) override {
    midi_map_.clear_action(kind);
    if (gui_view_) gui_view_->request_redraw();
  }

  void clear_param_midi(uint32_t param_id, int32_t slot_uid, int slot_param_idx) override {
    midi_map_.clear_param(param_id, slot_uid, slot_param_idx);
    if (gui_view_) gui_view_->request_redraw();
  }

  void remove_midi_mapping(size_t index) override {
    midi_map_.remove_mapping_at(index);
    if (gui_view_) gui_view_->request_redraw();
  }

  void trigger_midi_note_from_ui(int midi_note) override {
    if (midi_note < 0 || midi_note > 127) return;
    midi_map_.push_midi_bytes(0x90u, static_cast<uint8_t>(midi_note), 100u);
    midi_map_.push_midi_bytes(0x80u, static_cast<uint8_t>(midi_note), 0u);
    drain_midi_events_main_thread();
    if (gui_view_) gui_view_->request_redraw();
  }

  // Standalone Audio & MIDI Device Settings overrides
  void set_audio_driver(int index) override {
    if (standalone_audio_bridge_) standalone_audio_bridge_->select_audio_driver(index);
    if (gui_view_) gui_view_->request_redraw();
  }

  void set_audio_input_device(int index) override {
    if (standalone_audio_bridge_) standalone_audio_bridge_->select_input_device(index);
    if (gui_view_) gui_view_->request_redraw();
  }

  void set_audio_input_channel(int index) override {
    if (standalone_audio_bridge_) standalone_audio_bridge_->select_input_channel(index);
    if (gui_view_) gui_view_->request_redraw();
  }

  void set_audio_output_device(int index) override {
    if (standalone_audio_bridge_) standalone_audio_bridge_->select_output_device(index);
    if (gui_view_) gui_view_->request_redraw();
  }

  void set_audio_sample_rate(int sample_rate) override {
    if (standalone_audio_bridge_) standalone_audio_bridge_->select_sample_rate(sample_rate);
    if (gui_view_) gui_view_->request_redraw();
  }

  void set_audio_buffer_size(int buffer_size) override {
    if (standalone_audio_bridge_) standalone_audio_bridge_->select_buffer_size(buffer_size);
    if (gui_view_) gui_view_->request_redraw();
  }

  void open_audio_driver_control_panel() override {
    if (standalone_audio_bridge_) standalone_audio_bridge_->open_audio_control_panel();
    if (gui_view_) gui_view_->request_redraw();
  }

  void trigger_audio_test_tone() override {
    if (standalone_audio_bridge_) standalone_audio_bridge_->trigger_test_tone();
  }

  void set_midi_input_enabled(int index, bool enabled) override {
    if (standalone_audio_bridge_) standalone_audio_bridge_->set_midi_input_enabled(index, enabled);
    if (gui_view_) gui_view_->request_redraw();
  }

  void refresh_audio_midi_devices() override {
    if (standalone_audio_bridge_) standalone_audio_bridge_->refresh_devices();
    if (gui_view_) gui_view_->request_redraw();
  }

  void complete_audio_first_launch_setup() override {
    if (standalone_audio_bridge_) standalone_audio_bridge_->complete_first_launch_setup();
    if (gui_view_) gui_view_->request_redraw();
  }

 public:
  void attach_standalone_audio_bridge_ptr(ui::StandaloneAudioBridge* audio_bridge) noexcept {
    standalone_audio_bridge_ = audio_bridge;
    dsp_.set_feedback_risk(audio_bridge != nullptr);
  }

  void set_standalone_resize_cb(void (*cb)(void* ctx, uint32_t w, uint32_t h), void* ctx) noexcept {
    standalone_resize_cb_ = cb;
    standalone_resize_ctx_ = ctx;
  }

  void push_external_midi_bytes(uint8_t status, uint8_t data1, uint8_t data2) noexcept {
    midi_map_.push_midi_bytes(status, data1, data2);
  }

  void drain_midi_events_main_thread() {
    auto resolve_slot_uid = [this](int32_t uid, uint8_t mod_type, bool& out_cur_en) -> int32_t {
      std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
      auto find_in = [&](const dsp::ModularChainSnapshot& ch) -> int32_t {
        if (uid == 0) return 0;
        const int idx = ch.find_index_by_uid(uid);
        if (idx >= 0 && (mod_type == 0xFFu ||
                         ch.slots[static_cast<size_t>(idx)].type ==
                             static_cast<dsp::ModuleType>(mod_type))) {
          out_cur_en = ch.slots[static_cast<size_t>(idx)].enabled;
          return ch.slots[static_cast<size_t>(idx)].uid;
        }
        return 0;
      };
      if (const int32_t found_a = find_in(chain_snap_)) return found_a;
      if (const int32_t found_b = find_in(chain_b_snap_)) return found_b;
      if (mod_type != 0xFFu) {
        const int idx_a = chain_snap_.find_first_index(static_cast<dsp::ModuleType>(mod_type));
        if (idx_a >= 0) {
          out_cur_en = chain_snap_.slots[static_cast<size_t>(idx_a)].enabled;
          return chain_snap_.slots[static_cast<size_t>(idx_a)].uid;
        }
        const int idx_b = chain_b_snap_.find_first_index(static_cast<dsp::ModuleType>(mod_type));
        if (idx_b >= 0) {
          out_cur_en = chain_b_snap_.slots[static_cast<size_t>(idx_b)].enabled;
          return chain_b_snap_.slots[static_cast<size_t>(idx_b)].uid;
        }
      }
      return 0;
    };

    const bool any = midi_map_.drain_and_dispatch([&](const midi::MidiMapping& m, uint8_t raw_val) {
      midi_cb_pending_.store(false, std::memory_order_relaxed);
      switch (m.target_kind) {
        case midi::MidiTargetKind::kPreset:
          if (!m.preset_id.empty()) {
            select_preset_by_id(m.preset_id);
          }
          break;
        case midi::MidiTargetKind::kPrevPreset:
        case midi::MidiTargetKind::kNextPreset: {
          const int dir = (m.target_kind == midi::MidiTargetKind::kNextPreset) ? 1 : -1;
          step_midi_preset(dir);
          break;
        }
        case midi::MidiTargetKind::kSlotBypass: {
          bool cur_en = true;
          const int32_t target_uid = resolve_slot_uid(m.slot_uid, m.slot_module_type, cur_en);
          if (target_uid != 0) {
            const bool next_en = (m.msg_kind == midi::MidiMsgKind::kCc &&
                                  m.cc_switch_mode == midi::MidiCcSwitchMode::kLatchingState)
                                     ? (raw_val >= 64u)
                                     : !cur_en;
            set_slot_enabled(target_uid, next_en);
          }
          break;
        }
        case midi::MidiTargetKind::kTunerMute: {
          const bool was_muted = dsp_.tuner().is_muted();
          if (!dsp_.tuner().is_enabled() && !was_muted) {
            set_tuner_enabled(true);
          }
          set_tuner_mute(!was_muted);
          break;
        }
        case midi::MidiTargetKind::kAbToggle: {
          int cur_sc = 0;
          {
            std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
            cur_sc = active_scene_;
          }
          select_scene(cur_sc == 0 ? 1 : 0);
          break;
        }
        case midi::MidiTargetKind::kScene1:
        case midi::MidiTargetKind::kScene2:
        case midi::MidiTargetKind::kScene3:
        case midi::MidiTargetKind::kScene4:
        case midi::MidiTargetKind::kScene5:
        case midi::MidiTargetKind::kScene6:
        case midi::MidiTargetKind::kScene7:
        case midi::MidiTargetKind::kScene8: {
          const int target = static_cast<int>(m.target_kind) -
                             static_cast<int>(midi::MidiTargetKind::kScene1);
          select_scene(target);
          break;
        }
        case midi::MidiTargetKind::kSceneNext: {
          int next_sc = 0;
          {
            std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
            next_sc = (active_scene_ + 1) % ui::kNumScenes;
          }
          select_scene(next_sc);
          break;
        }
        case midi::MidiTargetKind::kScenePrev: {
          int prev_sc = 0;
          {
            std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
            prev_sc = (active_scene_ + ui::kNumScenes - 1) % ui::kNumScenes;
          }
          select_scene(prev_sc);
          break;
        }
        case midi::MidiTargetKind::kLooperRecToggle: {
          looper_toggle_record();
          break;
        }
        case midi::MidiTargetKind::kLooperPlayStop: {
          looper_toggle_play();
          break;
        }
        case midi::MidiTargetKind::kLooperUndoLayer: {
          looper_undo_layer();
          break;
        }
        case midi::MidiTargetKind::kLooperClear: {
          looper_clear_all();
          break;
        }
        case midi::MidiTargetKind::kLooperDrawerToggle: {
          set_looper_open(!looper_open_.load(std::memory_order_relaxed));
          break;
        }
        case midi::MidiTargetKind::kGateToggle: {
          const int gidx = find_param_index(kParamGateEnable);
          const bool cur_on =
              (gidx >= 0)
                  ? (param_values_[static_cast<size_t>(gidx)].load(std::memory_order_relaxed) >= 0.5)
                  : true;
          const bool next_on = (m.msg_kind == midi::MidiMsgKind::kCc &&
                                m.cc_switch_mode == midi::MidiCcSwitchMode::kLatchingState)
                                   ? (raw_val >= 64u)
                                   : !cur_on;
          set_param_from_ui(kParamGateEnable, next_on ? 1.0 : 0.0);
          break;
        }
        case midi::MidiTargetKind::kTapTempo: {
          tap_tempo();
          break;
        }
        case midi::MidiTargetKind::kMetronomeToggle: {
          set_metronome_enabled(!dsp_.metronome().is_enabled());
          break;
        }
        case midi::MidiTargetKind::kParamControl: {
          const double norm = std::clamp(static_cast<double>(raw_val) / 127.0, 0.0, 1.0);
          double val = m.param_min + norm * (m.param_max - m.param_min);
          if (m.slot_param_idx >= 0) {
            bool dummy_en = true;
            const int32_t target_uid = resolve_slot_uid(m.slot_uid, m.slot_module_type, dummy_en);
            if (target_uid != 0) {
              bool use_log = false;
              {
                std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
                auto check_log = [&](const dsp::ModularChainSnapshot& ch) {
                  const int sidx = ch.find_index_by_uid(target_uid);
                  if (sidx >= 0) {
                    const auto& desc = dsp::module_desc(ch.slots[static_cast<size_t>(sidx)].type);
                    if (m.slot_param_idx < static_cast<int>(desc.params.size()) &&
                        desc.params[static_cast<size_t>(m.slot_param_idx)].log_taper) {
                      use_log = true;
                    }
                  }
                };
                check_log(chain_snap_);
                if (!use_log) check_log(chain_b_snap_);
              }
              if (use_log && m.param_min > 0.0 && m.param_max > 0.0) {
                val = m.param_min * std::pow(m.param_max / m.param_min, norm);
              }
              set_slot_param(target_uid, static_cast<size_t>(m.slot_param_idx), val);
            }
          } else if (m.param_id != 0xFFFFFFFFu) {
            set_param_from_ui(static_cast<clap_id>(m.param_id), val);
          }
          break;
        }
      }
    });
    if (any && gui_view_) {
      gui_view_->request_redraw();
    }
  }

  void step_midi_preset(int dir) {
    // Collect all mapped preset IDs in entry order if >= 2 mapped; otherwise cycle all presets.
    const auto maps = midi_map_.mappings();
    std::vector<std::string> mapped_ids;
    for (const auto& entry : preset_manager_.entries()) {
      for (const auto& m : maps) {
        if (m.target_kind == midi::MidiTargetKind::kPreset && m.preset_id == entry.id) {
          mapped_ids.push_back(entry.id);
          break;
        }
      }
    }
    std::vector<std::string> list;
    if (mapped_ids.size() >= 2) {
      list = std::move(mapped_ids);
    } else {
      for (const auto& entry : preset_manager_.entries()) {
        list.push_back(entry.id);
      }
    }
    if (list.empty()) return;
    std::string cur_id;
    {
      std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
      cur_id = active_preset_id_;
    }
    int cur_idx = -1;
    for (size_t i = 0; i < list.size(); ++i) {
      if (list[i] == cur_id) {
        cur_idx = static_cast<int>(i);
        break;
      }
    }
    const int n = static_cast<int>(list.size());
    const int next_idx = (cur_idx < 0) ? 0 : ((cur_idx + dir + n) % n);
    select_preset_by_id(list[static_cast<size_t>(next_idx)]);
  }

 private:
  void open_tone3000_web(uint8_t target_kind) override {
    std::string url = "https://www.tone3000.com/tones";
    if (target_kind == 1u || target_kind == 2u) {
      url = "https://www.tone3000.com/tones?gears=cab&format=ir";
    } else if (target_kind == 3u) {
      url = "https://www.tone3000.com/tones?gears=pedal&format=nam";
    }
    assets::detail::platform_open_browser(url);
  }

  bool load_t3k_as_new_rig(const std::string& path_str, const std::string& tone_name) {
    load_new_blank_rig();
    std::string ext = std::filesystem::path(path_str).extension().string();
    for (char& ch : ext) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    const bool loaded = load_custom_file(
        (ext == ".wav") ? ui::CustomSlot::kCabAIr : ui::CustomSlot::kAmpNam, path_str);
    if (loaded) {
      std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
      active_preset_id_ = "blank";
      active_preset_name_ =
          !tone_name.empty() ? tone_name : std::filesystem::path(path_str).stem().string();
      active_preset_tag_ = "blank";
      preset_dirty_.store(false, std::memory_order_release);
    }
    return loaded;
  }

  void apply_pending_t3k_new_rig() override {
    std::string path;
    std::string name;
    {
      std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
      path = std::move(pending_t3k_new_rig_path_);
      name = std::move(pending_t3k_new_rig_name_);
      pending_t3k_new_rig_path_.clear();
      pending_t3k_new_rig_name_.clear();
    }
    if (!path.empty() && !load_t3k_as_new_rig(path, name)) {
      tone3000_local_err_ = "File downloaded but failed to load\nCheck file in TONE3000 folder";
    }
    if (gui_view_) gui_view_->request_redraw();
  }

  void clear_pending_t3k_new_rig() override {
    std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
    pending_t3k_new_rig_path_.clear();
    pending_t3k_new_rig_name_.clear();
  }

  void start_tone3000_select(uint8_t target_kind, int32_t slot_uid) override {
    tone3000_local_err_.clear();
    if (!assets::Tone3000Client::is_configured()) {
      open_tone3000_web(target_kind);
      return;
    }
    assets::Tone3000Request req{};
    req.target_kind = static_cast<assets::Tone3000TargetKind>(
        std::min<uint8_t>(target_kind, static_cast<uint8_t>(assets::Tone3000TargetKind::kNewRig)));
    req.slot_uid = slot_uid;
    req.download_dir = user_asset_library_.tone3000_dir();
    if (req.target_kind == assets::Tone3000TargetKind::kAmpNam ||
        req.target_kind == assets::Tone3000TargetKind::kNewRig) {
      req.category = assets::Tone3000Category::kAmp;
    } else if (req.target_kind == assets::Tone3000TargetKind::kCabAIr ||
               req.target_kind == assets::Tone3000TargetKind::kCabBIr) {
      req.category = assets::Tone3000Category::kIr;
    } else {
      req.category = assets::Tone3000Category::kPedal;
    }
    std::string err;
    if (!tone3000_client_.start_select(req, &err)) {
      tone3000_local_err_ = !err.empty() ? err : "TONE3000 direct sign-in unavailable\nUse Open Web to browse tones";
      if (gui_view_) gui_view_->request_redraw();
    }
  }

  void cancel_tone3000_select() override {
    tone3000_local_err_.clear();
    tone3000_client_.cancel();
  }

  void dismiss_tone3000_status() override {
    tone3000_local_err_.clear();
    tone3000_client_.clear_error_or_done();
  }

  // Embedded TONE3000 Sidebar Browser
  void t3k_sign_in() override {
    if (!assets::Tone3000Client::is_configured()) {
      assets::detail::platform_open_browser("https://www.tone3000.com/login");
      return;
    }
    {
      std::lock_guard<std::mutex> lk(t3k_browser_mutex_);
      if (t3k_auth_busy_) return;
      t3k_auth_busy_ = true;
      t3k_browse_error_.clear();
    }
    request_ui_redraw();
    spawn_t3k_worker(0, [this](const std::shared_ptr<std::atomic<bool>>& cancel) {
      assets::Tone3000AuthSession next_sess{};
      std::string err;
      const bool ok = assets::Tone3000Client::run_oauth_login(
          assets::Tone3000Client::default_endpoints(), assets::Tone3000Client::default_client_id(),
          tone3000_session_path(), next_sess, &err, cancel.get(), true, {}, 300);
      {
        std::lock_guard<std::mutex> lk(t3k_browser_mutex_);
        t3k_auth_busy_ = false;
        if (ok) {
          t3k_session_ = std::move(next_sess);
          t3k_browse_error_.clear();
          t3k_browse_cache_.clear();
        } else if (!err.empty() && err != "Sign-in canceled") {
          t3k_browse_error_ = err;
        }
      }
      if (ok && !t3k_shutdown_.load(std::memory_order_acquire)) {
        t3k_refresh_catalog();
        bool resume_comm = false;
        {
          std::lock_guard<std::mutex> clk(comm_mutex_);
          resume_comm = comm_pending_t3k_rig_.has_value();
        }
        if (resume_comm) {
          community_resume_pending_t3k(false);
        }
      }
      request_ui_redraw();
    });
  }

  void t3k_sign_out() override {
    assets::Tone3000Client::clear_session(tone3000_session_path());
    uint8_t cur_src = 0;
    {
      std::lock_guard<std::mutex> lk(t3k_browser_mutex_);
      t3k_session_ = assets::Tone3000AuthSession{};
      t3k_browse_error_.clear();
      t3k_browse_cache_.clear();
      cur_src = t3k_source_;
      if (cur_src == 1u || cur_src == 2u) {
        t3k_items_.clear();
        ++t3k_items_rev_;
      }
    }
    t3k_refresh_catalog();
    request_ui_redraw();
  }

  void t3k_set_auto_load(bool enabled) override {
    {
      std::lock_guard<std::mutex> lk(t3k_browser_mutex_);
      t3k_auto_load_ = enabled;
    }
    save_ui_prefs();
    request_ui_redraw();
  }

  void t3k_set_browse_params(uint8_t source, uint8_t gear, bool fav_only,
                             const std::string& query) override {
    const uint8_t clamped_src = std::min<uint8_t>(source, 8u);
    const uint8_t clamped_gear = std::min<uint8_t>(gear, 7u);
    {
      std::lock_guard<std::mutex> lk(t3k_browser_mutex_);
      t3k_source_ = clamped_src;
      t3k_gear_ = clamped_gear;
      t3k_fav_only_ = fav_only;
      t3k_query_ = query;
      t3k_page_ = 1;
      t3k_browse_error_.clear();
    }
    start_t3k_fetch(false);
  }

  void t3k_apply_branch_state(uint8_t source, uint8_t gear, bool fav_only,
                              const std::string& query, const std::string& tags_csv,
                              const std::string& format_filter,
                              const std::string& selected_tone_id) override {
    const uint8_t clamped_src = std::min<uint8_t>(source, 8u);
    const uint8_t clamped_gear = std::min<uint8_t>(gear, 7u);
    std::string norm_fmt = format_filter;
    for (char& ch : norm_fmt) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    if (clamped_gear != 4u || (norm_fmt != "ir" && norm_fmt != "nam")) norm_fmt.clear();
    {
      std::lock_guard<std::mutex> lk(t3k_browser_mutex_);
      t3k_source_ = clamped_src;
      t3k_gear_ = clamped_gear;
      t3k_fav_only_ = fav_only;
      t3k_query_ = query;
      t3k_tags_ = tags_csv;
      t3k_format_filter_ = norm_fmt;
      t3k_selected_tone_id_ = selected_tone_id;
      t3k_page_ = 1;
      t3k_browse_error_.clear();
    }
    start_t3k_fetch(false);
  }

  void t3k_fetch_spotlight_pack(const std::string& tone_id,
                                const std::string& active_model_id,
                                const std::string& title,
                                const std::string& creator,
                                const std::string& gear,
                                const std::string& format,
                                const std::string& thumbnail_url) override {
    if (tone_id.empty()) return;
    assets::Tone3000ToneItem pack{};
    bool found_models = false;
    bool authed = false;
    {
      std::lock_guard<std::mutex> lk(t3k_browser_mutex_);
      authed = t3k_session_.is_authenticated();
      t3k_spotlight_pack_active_model_id_ = active_model_id;
      t3k_spotlight_pack_error_.clear();
      // Check current spotlight pack, live items, and browse cache first (0ms hit!)
      if (t3k_spotlight_pack_.id == tone_id && !t3k_spotlight_pack_.models.empty()) {
        pack = t3k_spotlight_pack_;
        found_models = true;
      }
      if (!found_models) {
        for (const auto& it : t3k_items_) {
          if (it.id == tone_id) {
            pack = it;
            found_models = !it.models.empty();
            break;
          }
        }
      }
      if (!found_models) {
        for (const auto& [ck, ce] : t3k_browse_cache_) {
          for (const auto& cit : ce.items) {
            if (cit.id == tone_id) {
              if (pack.id.empty() || !cit.models.empty()) pack = cit;
              if (!cit.models.empty()) {
                found_models = true;
                break;
              }
            }
          }
          if (found_models) break;
        }
      }
      if (pack.id.empty()) pack.id = tone_id;
      if (pack.title.empty() && !title.empty()) pack.title = title;
      if (pack.creator.empty() && !creator.empty()) pack.creator = creator;
      if (pack.gear.empty() && !gear.empty()) pack.gear = gear;
      if (pack.format.empty() && !format.empty()) pack.format = format;
      if (pack.thumbnail_url.empty() && !thumbnail_url.empty()) pack.thumbnail_url = thumbnail_url;
      if (pack.local_thumbnail_path.empty()) {
        std::error_code ec;
        const auto th_dir = user_asset_library_.tone3000_dir() / ".thumbs";
        const auto th_jpg = th_dir / (tone_id + ".jpg");
        const auto th_png = th_dir / (tone_id + ".png");
        if (std::filesystem::exists(th_jpg, ec)) pack.local_thumbnail_path = th_jpg.string();
        else if (std::filesystem::exists(th_png, ec)) pack.local_thumbnail_path = th_png.string();
      }
      t3k_spotlight_pack_ = pack;
      ++t3k_spotlight_pack_rev_;
      t3k_spotlight_pack_loading_ = (!found_models && authed);
      if (!found_models && !authed) {
        t3k_spotlight_pack_error_ = "Sign in to TONE3000 to view all captures";
      }
    }
    request_ui_redraw();
    if (found_models || !authed) return;

    const uint64_t gen = ++t3k_spotlight_gen_;
    const std::filesystem::path thumbs_dir = user_asset_library_.tone3000_dir() / ".thumbs";
    spawn_t3k_worker(6, [this, gen, tone_id, pack, thumbs_dir](
                            const std::shared_ptr<std::atomic<bool>>& cancel) mutable {
      assets::Tone3000AuthSession sess{};
      {
        std::lock_guard<std::mutex> lk(t3k_browser_mutex_);
        sess = t3k_session_;
      }
      const auto ep = assets::Tone3000Client::default_endpoints();
      ensure_valid_t3k_token(ep, sess, cancel.get());
      std::string err;
      auto models = assets::Tone3000Client::fetch_tone_models(
          ep, sess.access_token, tone_id, &err, cancel.get());
      if (models.empty() && err.find("401") != std::string::npos &&
          !cancel->load(std::memory_order_acquire)) {
        if (!sess.refresh_token.empty() &&
            assets::Tone3000Client::refresh_access_token(
                ep, assets::Tone3000Client::default_client_id(), sess, nullptr, cancel.get())) {
          assets::Tone3000Client::save_session(tone3000_session_path(), sess);
          {
            std::lock_guard<std::mutex> lk(t3k_browser_mutex_);
            t3k_session_ = sess;
          }
          err.clear();
          models = assets::Tone3000Client::fetch_tone_models(
              ep, sess.access_token, tone_id, &err, cancel.get());
        }
      }
      if (pack.local_thumbnail_path.empty() && !pack.thumbnail_url.empty() &&
          !cancel->load(std::memory_order_acquire)) {
        std::filesystem::path th_out;
        if (assets::Tone3000Client::download_thumbnail_to_cache(
                pack.thumbnail_url, tone_id, thumbs_dir, th_out, cancel.get())) {
          pack.local_thumbnail_path = th_out.string();
        }
      }
      if (t3k_shutdown_.load(std::memory_order_acquire) || cancel->load(std::memory_order_acquire) ||
          gen != t3k_spotlight_gen_.load(std::memory_order_acquire)) {
        return;
      }
      bool has_a2 = false;
      for (const auto& mv : models) {
        if (mv.architecture == "2" || mv.architecture == "a2" || mv.architecture == "A2") {
          has_a2 = true;
          break;
        }
      }
      {
        std::lock_guard<std::mutex> lk(t3k_browser_mutex_);
        if (t3k_spotlight_pack_.id == tone_id) {
          t3k_spotlight_pack_loading_ = false;
          if (!pack.local_thumbnail_path.empty()) {
            t3k_spotlight_pack_.local_thumbnail_path = pack.local_thumbnail_path;
          }
          if (!models.empty()) {
            t3k_spotlight_pack_.models = models;
            t3k_spotlight_pack_.models_count = static_cast<int>(models.size());
            if (has_a2) t3k_spotlight_pack_.is_a2 = true;
            t3k_spotlight_pack_error_.clear();
          } else {
            t3k_spotlight_pack_error_ = err.empty() ? "Could not load captures" : err;
          }
          ++t3k_spotlight_pack_rev_;
        }
        // Also populate matching items in cache/live list without changing selection or order
        if (!models.empty()) {
          for (auto& it : t3k_items_) {
            if (it.id == tone_id) {
              it.models = models;
              it.models_count = static_cast<int>(models.size());
              if (has_a2) it.is_a2 = true;
              break;
            }
          }
          for (auto& [ck, ce] : t3k_browse_cache_) {
            for (auto& cit : ce.items) {
              if (cit.id == tone_id) {
                cit.models = models;
                cit.models_count = static_cast<int>(models.size());
                if (has_a2) cit.is_a2 = true;
                break;
              }
            }
          }
        }
      }
      request_ui_redraw();
    });
  }

  void t3k_set_tags(const std::string& tags_csv) override {
    {
      std::lock_guard<std::mutex> lk(t3k_browser_mutex_);
      if (t3k_tags_ == tags_csv) return;
      t3k_tags_ = tags_csv;
      t3k_page_ = 1;
      t3k_browse_error_.clear();
    }
    start_t3k_fetch(false);
  }

  void t3k_set_format_filter(const std::string& format_filter) override {
    std::string norm = format_filter;
    for (char& ch : norm) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    if (norm != "ir" && norm != "nam") norm.clear();
    {
      std::lock_guard<std::mutex> lk(t3k_browser_mutex_);
      if (t3k_format_filter_ == norm) return;
      t3k_format_filter_ = norm;
      t3k_page_ = 1;
      t3k_browse_error_.clear();
    }
    start_t3k_fetch(false);
  }

  void t3k_set_search_filters(const std::string& makes_csv,
                              const std::string& sizes_csv,
                              const std::string& architecture,
                              bool calibrated,
                              const std::string& tags_csv,
                              bool trigger_fetch) override {
    bool changed = false;
    {
      std::lock_guard<std::mutex> lk(t3k_browser_mutex_);
      if (t3k_filter_makes_ != makes_csv || t3k_filter_sizes_ != sizes_csv ||
          t3k_filter_arch_ != architecture || t3k_filter_calibrated_ != calibrated ||
          t3k_tags_ != tags_csv) {
        t3k_filter_makes_ = makes_csv;
        t3k_filter_sizes_ = sizes_csv;
        t3k_filter_arch_ = architecture;
        t3k_filter_calibrated_ = calibrated;
        t3k_tags_ = tags_csv;
        t3k_page_ = 1;
        t3k_browse_error_.clear();
        changed = true;
      }
    }
    if (changed && trigger_fetch) {
      start_t3k_fetch(false);
    }
  }

  void t3k_load_more() override {
    {
      std::lock_guard<std::mutex> lk(t3k_browser_mutex_);
      if (t3k_loading_ || t3k_loading_more_ || !t3k_has_more_ || t3k_source_ == 3u) return;
      ++t3k_page_;
    }
    start_t3k_fetch(true);
  }

  void t3k_refresh_catalog() override {
    {
      std::lock_guard<std::mutex> lk(t3k_browser_mutex_);
      t3k_page_ = 1;
      t3k_browse_error_.clear();
      t3k_browse_cache_.clear();
    }
    start_t3k_fetch(false);
  }

  void t3k_select_tone(const std::string& tone_id, bool auto_load_if_enabled) override {
    if (tone_id.empty()) return;
    bool is_local = false;
    bool has_models = false;
    bool auto_load = false;
    bool authed = false;
    assets::Tone3000ToneItem copy_item{};
    {
      std::lock_guard<std::mutex> lk(t3k_browser_mutex_);
      t3k_selected_tone_id_ = tone_id;
      auto_load = auto_load_if_enabled;
      authed = t3k_session_.is_authenticated();
      for (const auto& it : t3k_items_) {
        if (it.id == tone_id) {
          copy_item = it;
          is_local = !it.local_model_path.empty();
          has_models = !it.models.empty();
          break;
        }
      }
      if (!is_local && !authed) {
        t3k_models_loading_ = false;
        t3k_browse_error_.clear();
      }
    }
    request_ui_redraw();

    if (is_local) {
      if (auto_load) {
        std::lock_guard<std::mutex> lk(t3k_browser_mutex_);
        t3k_pending_load_ = T3kPendingLoad{
            copy_item.local_model_path, copy_item.id, copy_item.id, copy_item.gear,
            copy_item.format, 0xFFu, -1, copy_item.title};
      }
      request_ui_redraw();
      return;
    }

    if (!authed) {
      return;
    }

    if (has_models) {
      if (auto_load) {
        t3k_load_variant(tone_id, copy_item.models.front().id, 0xFFu, -1);
      }
      return;
    }

    // Fetch model variants asynchronously
    const uint64_t gen = ++t3k_models_gen_;
    {
      std::lock_guard<std::mutex> lk(t3k_browser_mutex_);
      t3k_models_loading_ = true;
      t3k_browse_error_.clear();
    }
    request_ui_redraw();
    spawn_t3k_worker(2, [this, gen, tone_id, auto_load](const std::shared_ptr<std::atomic<bool>>& cancel) {
      assets::Tone3000AuthSession sess{};
      {
        std::lock_guard<std::mutex> lk(t3k_browser_mutex_);
        sess = t3k_session_;
      }
      const auto ep = assets::Tone3000Client::default_endpoints();
      ensure_valid_t3k_token(ep, sess, cancel.get());
      std::string err;
      auto models = assets::Tone3000Client::fetch_tone_models(
          ep, sess.access_token, tone_id, &err, cancel.get());
      if (models.empty() && err.find("401") != std::string::npos &&
          !cancel->load(std::memory_order_acquire)) {
        bool refreshed = false;
        if (!sess.refresh_token.empty() &&
            assets::Tone3000Client::refresh_access_token(
                ep, assets::Tone3000Client::default_client_id(), sess, nullptr, cancel.get())) {
          refreshed = true;
          assets::Tone3000Client::save_session(tone3000_session_path(), sess);
          {
            std::lock_guard<std::mutex> lk(t3k_browser_mutex_);
            t3k_session_ = sess;
          }
          err.clear();
          models = assets::Tone3000Client::fetch_tone_models(
              ep, sess.access_token, tone_id, &err, cancel.get());
        }
        if (!refreshed || err.find("401") != std::string::npos) {
          assets::Tone3000Client::clear_session(tone3000_session_path());
          {
            std::lock_guard<std::mutex> lk(t3k_browser_mutex_);
            t3k_session_ = {};
          }
          err = "Session expired · Sign in to TONE3000";
        }
      }
      if (t3k_shutdown_.load(std::memory_order_acquire) || cancel->load(std::memory_order_acquire) ||
          gen != t3k_models_gen_.load(std::memory_order_acquire)) {
        return;
      }
      std::string first_model_id;
      {
        std::lock_guard<std::mutex> lk(t3k_browser_mutex_);
        t3k_models_loading_ = false;
        if (models.empty() && !err.empty()) {
          t3k_browse_error_ = err;
        } else {
          t3k_browse_error_.clear();
          for (auto& it : t3k_items_) {
            if (it.id == tone_id) {
              it.models = std::move(models);
              if (!it.models.empty()) {
                it.models_count = static_cast<int>(it.models.size());
                for (const auto& m : it.models) {
                  if (m.architecture == "2" || m.architecture == "a2") it.is_a2 = true;
                }
                first_model_id = it.models.front().id;
              }
              break;
            }
          }
          for (auto& [ck, ce] : t3k_browse_cache_) {
            for (auto& cit : ce.items) {
              if (cit.id == tone_id) {
                for (const auto& it : t3k_items_) {
                  if (it.id == tone_id) {
                    cit.models = it.models;
                    cit.models_count = it.models_count;
                    cit.is_a2 = it.is_a2;
                    break;
                  }
                }
                break;
              }
            }
          }
          ++t3k_items_rev_;
        }
      }
      request_ui_redraw();
      if (auto_load && !first_model_id.empty()) {
        t3k_load_variant(tone_id, first_model_id, 0xFFu, -1);
      }
    });
  }

  void t3k_stack_tone(const std::string& tone_id) override {
    if (tone_id.empty()) return;
    bool is_local = false;
    bool has_models = false;
    bool authed = false;
    assets::Tone3000ToneItem copy_item{};
    {
      std::lock_guard<std::mutex> lk(t3k_browser_mutex_);
      t3k_selected_tone_id_ = tone_id;
      authed = t3k_session_.is_authenticated();
      for (const auto& it : t3k_items_) {
        if (it.id == tone_id) {
          copy_item = it;
          is_local = !it.local_model_path.empty();
          has_models = !it.models.empty();
          break;
        }
      }
    }
    if (is_local) {
      std::lock_guard<std::mutex> lk(t3k_browser_mutex_);
      t3k_pending_load_ = T3kPendingLoad{
          copy_item.local_model_path, copy_item.id, copy_item.id, copy_item.gear,
          copy_item.format, 5u, -1, copy_item.title};
      request_ui_redraw();
      return;
    }
    if (!authed) return;
    if (has_models) {
      t3k_load_variant(tone_id, copy_item.models.front().id, 5u, -1);
      return;
    }
    const uint64_t gen = ++t3k_models_gen_;
    {
      std::lock_guard<std::mutex> lk(t3k_browser_mutex_);
      t3k_models_loading_ = true;
      t3k_browse_error_.clear();
    }
    request_ui_redraw();
    spawn_t3k_worker(2, [this, gen, tone_id](const std::shared_ptr<std::atomic<bool>>& cancel) {
      assets::Tone3000AuthSession sess{};
      {
        std::lock_guard<std::mutex> lk(t3k_browser_mutex_);
        sess = t3k_session_;
      }
      const auto ep = assets::Tone3000Client::default_endpoints();
      ensure_valid_t3k_token(ep, sess, cancel.get());
      std::string err;
      auto models = assets::Tone3000Client::fetch_tone_models(
          ep, sess.access_token, tone_id, &err, cancel.get());
      if (models.empty() && err.find("401") != std::string::npos &&
          !cancel->load(std::memory_order_acquire)) {
        bool refreshed = false;
        if (!sess.refresh_token.empty() &&
            assets::Tone3000Client::refresh_access_token(
                ep, assets::Tone3000Client::default_client_id(), sess, nullptr, cancel.get())) {
          refreshed = true;
          assets::Tone3000Client::save_session(tone3000_session_path(), sess);
          {
            std::lock_guard<std::mutex> lk(t3k_browser_mutex_);
            t3k_session_ = sess;
          }
          err.clear();
          models = assets::Tone3000Client::fetch_tone_models(
              ep, sess.access_token, tone_id, &err, cancel.get());
        }
        if (!refreshed || err.find("401") != std::string::npos) {
          assets::Tone3000Client::clear_session(tone3000_session_path());
          {
            std::lock_guard<std::mutex> lk(t3k_browser_mutex_);
            t3k_session_ = {};
          }
          err = "Session expired · Sign in to TONE3000";
        }
      }
      if (t3k_shutdown_.load(std::memory_order_acquire) || cancel->load(std::memory_order_acquire) ||
          gen != t3k_models_gen_.load(std::memory_order_acquire)) {
        return;
      }
      std::string first_model_id;
      {
        std::lock_guard<std::mutex> lk(t3k_browser_mutex_);
        t3k_models_loading_ = false;
        if (!models.empty()) {
          t3k_browse_error_.clear();
          for (auto& it : t3k_items_) {
            if (it.id == tone_id) {
              it.models = models;
              it.models_count = static_cast<int>(it.models.size());
              first_model_id = it.models.front().id;
              break;
            }
          }
          for (auto& [ck, ce] : t3k_browse_cache_) {
            for (auto& cit : ce.items) {
              if (cit.id == tone_id) {
                cit.models = models;
                cit.models_count = static_cast<int>(cit.models.size());
                break;
              }
            }
          }
          ++t3k_items_rev_;
        } else if (!err.empty()) {
          t3k_browse_error_ = err;
        }
      }
      request_ui_redraw();
      if (!first_model_id.empty()) {
        t3k_load_variant(tone_id, first_model_id, 5u, -1);
      }
    });
  }

  void t3k_load_variant(const std::string& tone_id, const std::string& model_id,
                        uint8_t target_kind, int32_t slot_uid) override {
    if (tone_id.empty()) return;
    assets::Tone3000ToneItem tone{};
    assets::Tone3000ModelVariant variant{};
    bool found_tone = false;
    bool found_variant = false;
    {
      std::lock_guard<std::mutex> lk(t3k_browser_mutex_);
      auto try_pick_from = [&](const assets::Tone3000ToneItem& it) {
        tone = it;
        found_tone = true;
        if (!it.models.empty()) {
          for (const auto& mv : it.models) {
            if (model_id.empty() || mv.id == model_id) {
              variant = mv;
              found_variant = true;
              break;
            }
          }
          if (!found_variant) {
            variant = it.models.front();
            found_variant = true;
          }
        }
      };
      bool in_live_items = false;
      for (const auto& it : t3k_items_) {
        if (it.id == tone_id) {
          try_pick_from(it);
          in_live_items = true;
          break;
        }
      }
      if (in_live_items) {
        t3k_selected_tone_id_ = tone_id;
      }
      if (!found_tone && t3k_spotlight_pack_.id == tone_id) {
        try_pick_from(t3k_spotlight_pack_);
      }
      if (!found_tone) {
        for (const auto& [ck, ce] : t3k_browse_cache_) {
          for (const auto& cit : ce.items) {
            if (cit.id == tone_id) {
              try_pick_from(cit);
              break;
            }
          }
          if (found_tone) break;
        }
      }
    }
    if (!found_tone) return;

    if (!tone.local_model_path.empty()) {
      {
        std::lock_guard<std::mutex> lk(t3k_browser_mutex_);
        t3k_pending_load_ = T3kPendingLoad{
            tone.local_model_path, tone.id, tone.id, tone.gear, tone.format,
            target_kind, slot_uid, tone.title};
      }
      request_ui_redraw();
      return;
    }

    bool authed = false;
    {
      std::lock_guard<std::mutex> lk(t3k_browser_mutex_);
      authed = t3k_session_.is_authenticated();
      if (!authed) {
        t3k_downloading_model_id_.clear();
        t3k_models_loading_ = false;
        t3k_browse_error_.clear();
      }
    }
    if (!authed) {
      request_ui_redraw();
      return;
    }

    const uint64_t dl_gen = ++t3k_dl_gen_;
    {
      std::lock_guard<std::mutex> lk(t3k_browser_mutex_);
      t3k_downloading_model_id_ = found_variant ? variant.id : tone_id;
      t3k_download_progress_ = 0.0f;
      t3k_browse_error_.clear();
    }
    request_ui_redraw();

    const std::filesystem::path dl_dir = user_asset_library_.tone3000_cache_dir();
    spawn_t3k_worker(3, [this, dl_gen, tone, variant, found_variant, target_kind, slot_uid, dl_dir](
                            const std::shared_ptr<std::atomic<bool>>& cancel) mutable {
      assets::Tone3000AuthSession sess{};
      {
        std::lock_guard<std::mutex> lk(t3k_browser_mutex_);
        sess = t3k_session_;
      }
      const auto ep = assets::Tone3000Client::default_endpoints();
      ensure_valid_t3k_token(ep, sess, cancel.get());

      if (!found_variant) {
        std::string merr;
        auto fetched = assets::Tone3000Client::fetch_tone_models(
            ep, sess.access_token, tone.id, &merr, cancel.get());
        if (fetched.empty() && merr.find("401") != std::string::npos &&
            !cancel->load(std::memory_order_acquire)) {
          bool refreshed = false;
          if (!sess.refresh_token.empty() &&
              assets::Tone3000Client::refresh_access_token(
                  ep, assets::Tone3000Client::default_client_id(), sess, nullptr, cancel.get())) {
            refreshed = true;
            assets::Tone3000Client::save_session(tone3000_session_path(), sess);
            {
              std::lock_guard<std::mutex> lk(t3k_browser_mutex_);
              t3k_session_ = sess;
            }
            merr.clear();
            fetched = assets::Tone3000Client::fetch_tone_models(
                ep, sess.access_token, tone.id, &merr, cancel.get());
          }
          if (!refreshed || merr.find("401") != std::string::npos) {
            assets::Tone3000Client::clear_session(tone3000_session_path());
            {
              std::lock_guard<std::mutex> lk(t3k_browser_mutex_);
              t3k_session_ = {};
            }
            merr = "Session expired · Sign in to TONE3000";
          }
        }
        if (t3k_shutdown_.load(std::memory_order_acquire) || cancel->load(std::memory_order_acquire) ||
            dl_gen != t3k_dl_gen_.load(std::memory_order_acquire)) {
          return;
        }
        if (fetched.empty()) {
          std::lock_guard<std::mutex> lk(t3k_browser_mutex_);
          t3k_downloading_model_id_.clear();
          t3k_download_progress_ = 0.0f;
          t3k_browse_error_ = merr.empty() ? "No downloadable model found" : merr;
          request_ui_redraw();
          return;
        }
        variant = fetched.front();
        {
          std::lock_guard<std::mutex> lk(t3k_browser_mutex_);
          for (auto& it : t3k_items_) {
            if (it.id == tone.id) {
              it.models = fetched;
              it.models_count = static_cast<int>(fetched.size());
              break;
            }
          }
          for (auto& [ck, ce] : t3k_browse_cache_) {
            for (auto& cit : ce.items) {
              if (cit.id == tone.id) {
                cit.models = fetched;
                cit.models_count = static_cast<int>(fetched.size());
                break;
              }
            }
          }
          t3k_downloading_model_id_ = variant.id;
        }
      }

      std::filesystem::path saved_path;
      std::string err;
      const bool ok = assets::Tone3000Client::download_model_variant(
          ep, sess.access_token, tone, variant, dl_dir, saved_path, &err,
          [this, dl_gen](float p) {
            if (dl_gen != t3k_dl_gen_.load(std::memory_order_acquire)) return;
            {
              std::lock_guard<std::mutex> lk(t3k_browser_mutex_);
              t3k_download_progress_ = p;
            }
            request_ui_redraw();
          },
          cancel.get());

      if (t3k_shutdown_.load(std::memory_order_acquire) || cancel->load(std::memory_order_acquire) ||
          dl_gen != t3k_dl_gen_.load(std::memory_order_acquire)) {
        return;
      }

      {
        std::lock_guard<std::mutex> lk(t3k_browser_mutex_);
        t3k_downloading_model_id_.clear();
        t3k_download_progress_ = 0.0f;
        if (ok) {
          {
            std::lock_guard<std::recursive_mutex> alk(asset_mutex_);
            auto prot = collect_protected_t3k_paths_locked();
            prot.push_back(saved_path.string());
            user_asset_library_.prune_t3k_cache(60u, prot);
          }
          t3k_pending_load_ = T3kPendingLoad{
              saved_path.string(), tone.id, variant.id, tone.gear,
              !variant.format.empty() ? variant.format : tone.format,
              target_kind, slot_uid, tone.title};
          t3k_browse_error_.clear();
        } else {
          t3k_browse_error_ = err.empty() ? "Download failed" : err;
        }
      }
      request_ui_redraw();
    });
  }

  void t3k_toggle_favorite(const std::string& tone_id, bool favorite) override {
    if (tone_id.empty()) return;
    std::string local_path;
    {
      std::lock_guard<std::mutex> lk(t3k_browser_mutex_);
      for (auto& it : t3k_items_) {
        if (it.id == tone_id) {
          local_path = it.local_model_path;
          it.is_favorited = favorite;
          break;
        }
      }
      for (auto& [ck, ce] : t3k_browse_cache_) {
        for (auto& cit : ce.items) {
          if (cit.id == tone_id) {
            cit.is_favorited = favorite;
            break;
          }
        }
      }
      ++t3k_items_rev_;
    }
    if (favorite) {
      // Promote any auditioned file for this tone_id from TONE3000/_cache into permanent TONE3000/
      std::lock_guard<std::recursive_mutex> alk(asset_mutex_);
      std::error_code ec;
      const auto cdir = user_asset_library_.tone3000_cache_dir();
      if (std::filesystem::exists(cdir, ec) && std::filesystem::is_directory(cdir, ec)) {
        std::vector<std::string> to_promote;
        for (const auto& de : std::filesystem::directory_iterator(cdir, ec)) {
          if (ec || !de.is_regular_file(ec)) continue;
          const auto& p = de.path();
          if (p.extension() != ".t3kmeta") continue;
          std::ifstream ifs(p, std::ios::binary);
          if (!ifs) continue;
          const auto mj = nlohmann::json::parse(ifs, nullptr, false);
          if (mj.is_object() && mj.value("tone_id", std::string()) == tone_id) {
            std::string model_p = p.string();
            if (model_p.size() > 8 && model_p.substr(model_p.size() - 8) == ".t3kmeta") {
              to_promote.push_back(model_p.substr(0, model_p.size() - 8));
            }
          }
        }
        for (const auto& cp : to_promote) {
          const std::string promoted = user_asset_library_.promote_t3k_cache_file(cp);
          if (!promoted.empty() && promoted != cp) {
            replace_loaded_asset_path_locked(cp, promoted);
            if (!user_asset_library_.is_favorite("user:" + promoted)) {
              user_asset_library_.toggle_favorite("user:" + promoted);
            }
          }
        }
      }
    }
    if (!local_path.empty()) {
      toggle_asset_favorite(std::string("user:") + local_path);
      request_ui_redraw();
      return;
    }

    bool authed = false;
    {
      std::lock_guard<std::mutex> lk(t3k_browser_mutex_);
      authed = t3k_session_.is_authenticated();
    }
    if (!authed) {
      // Revert optimistic toggle and select row so inline Sign In CTA appears calmly
      std::lock_guard<std::mutex> lk(t3k_browser_mutex_);
      for (auto& it : t3k_items_) {
        if (it.id == tone_id) {
          it.is_favorited = !favorite;
          break;
        }
      }
      t3k_selected_tone_id_ = tone_id;
      t3k_browse_error_.clear();
      ++t3k_items_rev_;
      request_ui_redraw();
      return;
    }

    spawn_t3k_worker(4, [this, tone_id, favorite](const std::shared_ptr<std::atomic<bool>>& cancel) {
      assets::Tone3000AuthSession sess{};
      {
        std::lock_guard<std::mutex> lk(t3k_browser_mutex_);
        sess = t3k_session_;
      }
      const auto ep = assets::Tone3000Client::default_endpoints();
      ensure_valid_t3k_token(ep, sess, cancel.get());
      std::string err;
      bool ok = assets::Tone3000Client::set_tone_favorite(
          ep, sess.access_token, tone_id, favorite, &err, cancel.get());
      if (!ok && err.find("401") != std::string::npos &&
          !cancel->load(std::memory_order_acquire)) {
        if (!sess.refresh_token.empty() &&
            assets::Tone3000Client::refresh_access_token(
                ep, assets::Tone3000Client::default_client_id(), sess, nullptr, cancel.get())) {
          assets::Tone3000Client::save_session(tone3000_session_path(), sess);
          {
            std::lock_guard<std::mutex> lk(t3k_browser_mutex_);
            t3k_session_ = sess;
          }
          err.clear();
          ok = assets::Tone3000Client::set_tone_favorite(
              ep, sess.access_token, tone_id, favorite, &err, cancel.get());
        } else {
          assets::Tone3000Client::clear_session(tone3000_session_path());
          {
            std::lock_guard<std::mutex> lk(t3k_browser_mutex_);
            t3k_session_ = {};
          }
          err = "Session expired · Sign in to TONE3000";
        }
      }
      if (!ok && !t3k_shutdown_.load(std::memory_order_acquire)) {
        std::lock_guard<std::mutex> lk(t3k_browser_mutex_);
        for (auto& it : t3k_items_) {
          if (it.id == tone_id) {
            it.is_favorited = !favorite;
            break;
          }
        }
        for (auto& [ck, ce] : t3k_browse_cache_) {
          for (auto& cit : ce.items) {
            if (cit.id == tone_id) {
              cit.is_favorited = !favorite;
              break;
            }
          }
        }
        t3k_browse_error_ = err.empty() ? "Could not update favorite" : err;
        ++t3k_items_rev_;
        request_ui_redraw();
      }
    });
  }

  void t3k_open_full_catalog(uint8_t gear_filter) override {
    tone3000_local_err_.clear();
    const auto gf = static_cast<assets::Tone3000GearFilter>(std::min<uint8_t>(gear_filter, 4u));
    if (!assets::Tone3000Client::is_configured()) {
      std::string url = "https://www.tone3000.com/tones";
      if (gf == assets::Tone3000GearFilter::kAmp) url += "?gears=amp&format=nam";
      else if (gf == assets::Tone3000GearFilter::kAmpCab) url += "?gears=amp-cab&format=nam";
      else if (gf == assets::Tone3000GearFilter::kPedal) url += "?gears=pedal&format=nam";
      else if (gf == assets::Tone3000GearFilter::kIr) url += "?gears=cab";
      assets::detail::platform_open_browser(url);
      return;
    }
    assets::Tone3000Request req{};
    req.target_kind = assets::Tone3000TargetKind::kAmpNam;
    req.slot_uid = -1;
    req.category = (gf == assets::Tone3000GearFilter::kIr)
                       ? assets::Tone3000Category::kIr
                       : ((gf == assets::Tone3000GearFilter::kPedal)
                              ? assets::Tone3000Category::kPedal
                              : assets::Tone3000Category::kAmp);
    req.download_dir = user_asset_library_.tone3000_dir();
    req.use_catalog_url = true;
    req.catalog_gear = gf;
    req.open_embedded_webview = true;
    req.session_file = tone3000_session_path();
    std::string err;
    if (!tone3000_client_.start_select(req, &err)) {
      tone3000_local_err_ = !err.empty() ? err : "TONE3000 unavailable";
      request_ui_redraw();
    }
  }

  void t3k_open_tone_page(const std::string& tone_id) override {
    if (tone_id.empty()) return;
    assets::detail::platform_open_browser("https://www.tone3000.com/tones/" + tone_id);
  }

  bool t3k_copy_tone_link(const std::string& tone_id) override {
    if (tone_id.empty()) return false;
    return assets::detail::platform_copy_to_clipboard("https://www.tone3000.com/tones/" + tone_id);
  }

  void t3k_open_tone_by_id(const std::string& tone_id,
                           const std::string& active_model_id) override {
    if (tone_id.empty()) return;
    bool found_in_items = false;
    bool has_models = false;
    assets::Tone3000ToneItem cached_item{};
    bool found_in_cache = false;
    bool authed = false;
    {
      std::lock_guard<std::mutex> lk(t3k_browser_mutex_);
      authed = t3k_session_.is_authenticated();
      if (!active_model_id.empty()) t3k_active_model_id_ = active_model_id;
      for (const auto& it : t3k_items_) {
        if (it.id == tone_id) {
          found_in_items = true;
          has_models = !it.models.empty();
          break;
        }
      }
      if (!found_in_items) {
        for (const auto& [ck, ce] : t3k_browse_cache_) {
          for (const auto& cit : ce.items) {
            if (cit.id == tone_id) {
              cached_item = cit;
              found_in_cache = true;
              has_models = !cit.models.empty();
              break;
            }
          }
          if (found_in_cache) break;
        }
        if (found_in_cache) {
          t3k_items_.insert(t3k_items_.begin(), cached_item);
          ++t3k_items_rev_;
        }
      }
      t3k_selected_tone_id_ = tone_id;
      t3k_browse_error_.clear();
    }
    request_ui_redraw();
    if (!found_in_items && !found_in_cache) {
      // Synthesize a minimal entry so the inspector/list can display it while fetching models
      assets::Tone3000ToneItem synth{};
      synth.id = tone_id;
      synth.title = "TONE3000 Capture";
      synth.gear = "pedal";
      synth.format = "nam";
      {
        std::lock_guard<std::mutex> lk(t3k_browser_mutex_);
        t3k_items_.insert(t3k_items_.begin(), synth);
        ++t3k_items_rev_;
      }
    }
    if (authed && !has_models) {
      t3k_select_tone(tone_id, false);
    }
  }

  void t3k_cancel_download() override {
    ++t3k_dl_gen_;
    std::lock_guard<std::mutex> lk(t3k_browser_mutex_);
    t3k_downloading_model_id_.clear();
    t3k_download_progress_ = 0.0f;
    t3k_pending_load_.reset();
    request_ui_redraw();
  }

  void t3k_clear_error() override {
    std::lock_guard<std::mutex> lk(t3k_browser_mutex_);
    t3k_browse_error_.clear();
    request_ui_redraw();
  }

  void t3k_set_selected_slot_uid(int32_t slot_uid) override {
    t3k_selected_slot_uid_.store(slot_uid, std::memory_order_release);
  }

  void t3k_step_slot_variation(int32_t slot_uid, int delta,
                               uint8_t target_kind_override = 0xFFu) override {
    if (delta == 0) return;
    std::string path;
    uint8_t target_kind = target_kind_override;
    {
      std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
      const bool is_b = (is_dual_enabled_atomic() && active_edit_chain_ == 1);
      const auto& snap = is_b ? chain_b_snap_ : chain_snap_;
      const int idx = snap.find_index_by_uid(slot_uid);
      if (idx < 0) return;
      const auto& sl = snap.slots[static_cast<size_t>(idx)];
      if (sl.type == dsp::ModuleType::kReverb) {
        path = is_b ? reverb_b_ir_path_ : reverb_ir_path_;
        target_kind = 9u;
      } else if (sl.type == dsp::ModuleType::kAmp) {
        path = is_b ? nam_b_model_path_ : nam_model_path_;
        target_kind = 0u;
      } else if (sl.type == dsp::ModuleType::kCab) {
        if (target_kind_override == 2u) {
          path = is_b ? cab_b_b_ir_path_ : cab_b_ir_path_;
          target_kind = 2u;
        } else {
          path = is_b ? cab_b_a_ir_path_ : cab_a_ir_path_;
          target_kind = 1u;
        }
      } else {
        auto& pmap = is_b ? slot_b_custom_path_by_uid_ : slot_custom_path_by_uid_;
        auto it = pmap.find(slot_uid);
        if (it != pmap.end()) path = it->second;
        target_kind = 3u;
      }
    }
    if (path.empty()) return;
    std::string tone_id, model_id, title, creator, gear, format, thumb_url;
    {
      std::error_code ec;
      std::filesystem::path mp(path);
      mp += ".t3kmeta";
      if (!std::filesystem::exists(mp, ec)) return;
      std::ifstream mfs(mp, std::ios::binary);
      const auto mj = nlohmann::json::parse(mfs, nullptr, false);
      if (!mj.is_object()) return;
      tone_id = mj.value("tone_id", std::string());
      model_id = mj.value("model_id", mj.value("variant_id", std::string()));
      title = mj.value("title", std::string());
      creator = mj.value("creator", std::string());
      gear = mj.value("gear", std::string());
      format = mj.value("format", std::string());
      thumb_url = mj.value("thumbnail_url", std::string());
    }
    if (tone_id.empty()) return;
    // Ensure tone exists in spotlight pack / items / cache
    bool has_models = false;
    std::vector<assets::Tone3000ModelVariant> models;
    bool authed = false;
    {
      std::lock_guard<std::mutex> lk(t3k_browser_mutex_);
      authed = t3k_session_.is_authenticated();
      if (t3k_spotlight_pack_.id == tone_id && !t3k_spotlight_pack_.models.empty()) {
        models = t3k_spotlight_pack_.models;
        has_models = true;
      }
      if (!has_models) {
        for (const auto& it : t3k_items_) {
          if (it.id == tone_id && !it.models.empty()) {
            models = it.models;
            has_models = true;
            break;
          }
        }
      }
      if (!has_models) {
        for (const auto& [ck, ce] : t3k_browse_cache_) {
          for (const auto& cit : ce.items) {
            if (cit.id == tone_id && !cit.models.empty()) {
              models = cit.models;
              has_models = true;
              break;
            }
          }
          if (has_models) break;
        }
      }
    }
    auto pick_and_load = [&](const std::vector<assets::Tone3000ModelVariant>& mlist) {
      if (mlist.size() < 2u) return;
      int cur = 0;
      for (size_t i = 0; i < mlist.size(); ++i) {
        if (mlist[i].id == model_id) { cur = static_cast<int>(i); break; }
      }
      const int n = static_cast<int>(mlist.size());
      const int next = ((cur + delta) % n + n) % n;
      t3k_load_variant(tone_id, mlist[static_cast<size_t>(next)].id, target_kind, slot_uid);
    };
    if (has_models) {
      pick_and_load(models);
      return;
    }
    if (!authed) return;
    const uint64_t gen = ++t3k_spotlight_gen_;
    spawn_t3k_worker(6, [this, gen, tone_id, model_id, title, creator, gear, format, thumb_url,
                         delta, target_kind, slot_uid](
                            const std::shared_ptr<std::atomic<bool>>& cancel) {
      assets::Tone3000AuthSession sess{};
      {
        std::lock_guard<std::mutex> lk(t3k_browser_mutex_);
        sess = t3k_session_;
      }
      const auto ep = assets::Tone3000Client::default_endpoints();
      ensure_valid_t3k_token(ep, sess, cancel.get());
      std::string err;
      auto fetched = assets::Tone3000Client::fetch_tone_models(
          ep, sess.access_token, tone_id, &err, cancel.get());
      if (t3k_shutdown_.load(std::memory_order_acquire) || cancel->load(std::memory_order_acquire) ||
          gen != t3k_spotlight_gen_.load(std::memory_order_acquire) || fetched.size() < 2u) {
        return;
      }
      {
        std::lock_guard<std::mutex> lk(t3k_browser_mutex_);
        for (auto& it : t3k_items_) {
          if (it.id == tone_id) {
            it.models = fetched;
            it.models_count = static_cast<int>(fetched.size());
            break;
          }
        }
        // Store in isolated spotlight pack (never inject unrelated gear into t3k_items_!)
        assets::Tone3000ToneItem pack{};
        pack.id = tone_id;
        pack.title = title;
        pack.creator = creator;
        pack.gear = gear;
        pack.format = format;
        pack.thumbnail_url = thumb_url;
        pack.models = fetched;
        pack.models_count = static_cast<int>(fetched.size());
        t3k_spotlight_pack_ = std::move(pack);
        ++t3k_spotlight_pack_rev_;
        t3k_spotlight_pack_active_model_id_ = model_id;
      }
      int cur = 0;
      for (size_t i = 0; i < fetched.size(); ++i) {
        if (fetched[i].id == model_id) { cur = static_cast<int>(i); break; }
      }
      const int n = static_cast<int>(fetched.size());
      const int next = ((cur + delta) % n + n) % n;
      t3k_load_variant(tone_id, fetched[static_cast<size_t>(next)].id, target_kind, slot_uid);
    });
  }

  void set_slot_color(int32_t slot_uid, uint8_t color_idx) override {
    std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
    // U13: Resolve slot_uid across both Chain A and Chain B
    bool is_b = false;
    int idx = chain_snap_.find_index_by_uid(slot_uid);
    if (idx < 0) {
      idx = chain_b_snap_.find_index_by_uid(slot_uid);
      is_b = (idx >= 0);
    }
    if (idx < 0) return;
    auto& snap = is_b ? chain_b_snap_ : chain_snap_;
    snap.slots[static_cast<size_t>(idx)].color_idx = static_cast<uint8_t>(std::min<uint8_t>(color_idx, 6u));
    preset_dirty_.store(true, std::memory_order_relaxed);
    if (is_b) publish_chain_b_locked();
    else dsp_.publish_chain_plan(chain_snap_);
    request_ui_redraw();
  }

  void set_slot_custom_label(int32_t slot_uid, const std::string& label) override {
    std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
    // U13: Resolve slot_uid across both Chain A and Chain B
    const bool is_b = (chain_snap_.find_index_by_uid(slot_uid) < 0 &&
                       chain_b_snap_.find_index_by_uid(slot_uid) >= 0);
    auto& lmap = is_b ? slot_b_custom_label_by_uid_ : slot_custom_label_by_uid_;
    std::string trimmed = label;
    while (!trimmed.empty() && (trimmed.back() == ' ' || trimmed.back() == '\t')) trimmed.pop_back();
    size_t start = 0;
    while (start < trimmed.size() && (trimmed[start] == ' ' || trimmed[start] == '\t')) ++start;
    if (start > 0) trimmed.erase(0, start);
    if (trimmed.size() > 36u) trimmed.resize(36u);
    if (trimmed.empty()) lmap.erase(slot_uid);
    else lmap[slot_uid] = trimmed;
    preset_dirty_.store(true, std::memory_order_relaxed);
    request_ui_redraw();
  }

  // v2.0 Community Rigs
  void community_set_open(bool open) override {
    bool should_fetch = false;
    std::string my_avatar;
    {
      std::lock_guard<std::mutex> lk(comm_mutex_);
      comm_open_ = open;
      if (!open) {
        comm_modal_ = 0;
      } else {
        my_avatar = comm_session_.avatar_url;
        if (comm_items_.empty() && !comm_loading_) {
          should_fetch = true;
        }
      }
    }
    if (!my_avatar.empty()) {
      prefetch_community_avatar(my_avatar);
    }
    if (open) {
      community_refresh_notifications();
    }
    if (should_fetch) {
      community_refresh_feed();
    }
    request_ui_redraw();
  }

  void community_set_view(uint8_t view) override {
    bool should_fetch = false;
    {
      std::lock_guard<std::mutex> lk(comm_mutex_);
      comm_view_ = view;
      if (view == 0u && comm_items_.empty() && !comm_loading_) {
        should_fetch = true;
      }
    }
    if (should_fetch) {
      community_refresh_feed();
    }
    request_ui_redraw();
  }

  void community_set_modal(uint8_t modal) override {
    {
      std::lock_guard<std::mutex> lk(comm_mutex_);
      comm_modal_ = modal;
      if (modal == 0) {
        comm_publish_error_.clear();
        comm_auth_error_.clear();
        comm_profile_error_.clear();
        comm_pending_t3k_rig_.reset();
        comm_pending_t3k_save_ = false;
      }
    }
    request_ui_redraw();
  }

  void community_set_toast(const std::string& msg) override {
    {
      std::lock_guard<std::mutex> lk(comm_mutex_);
      comm_toast_ = msg;
    }
    request_ui_redraw();
  }

  void community_set_publish_board_png(const std::vector<uint8_t>& png_bytes) override {
    if (png_bytes.size() < 45 || png_bytes.size() > assets::kCommunityMaxBoardPngBytes) return;
    {
      std::lock_guard<std::mutex> lk(comm_mutex_);
      comm_publish_preview_png_ = png_bytes;
      ++comm_publish_preview_rev_;
    }
    request_ui_redraw();
  }

  void community_upload_avatar() override {
    if (!gui_view_) return;
    std::string chosen;
    if (!gui_view_->open_image_dialog(chosen) || chosen.empty()) return;

    std::string handle_copy;
    uint64_t auth_gen = 0;
    {
      std::lock_guard<std::mutex> lk(comm_mutex_);
      if (!comm_session_.is_authenticated()) {
        comm_modal_ = 2;
        request_ui_redraw();
        return;
      }
      handle_copy = comm_session_.handle;
      auth_gen = comm_auth_gen_;
      comm_toast_ = "Uploading avatar...";
    }
    request_ui_redraw();

    spawn_t3k_worker(110, [this, chosen, handle_copy, auth_gen](
                              const std::shared_ptr<std::atomic<bool>>& cancel) {
      // Load image via Blend2D, square center-crop & scale to 256x256 PNG
      BLImage src;
      std::string err;
      if (src.read_from_file(chosen.c_str()) != BL_SUCCESS || src.width() <= 0 || src.height() <= 0) {
        std::lock_guard<std::mutex> lk(comm_mutex_);
        comm_toast_ = "Could not read image file.";
        request_ui_redraw();
        return;
      }
      const int sw = src.width();
      const int sh = src.height();
      const int side = std::min(sw, sh);
      const int sx = (sw - side) / 2;
      const int sy = (sh - side) / 2;
      BLImage dst(256, 256, BL_FORMAT_PRGB32);
      {
        BLContext ctx(dst);
        ctx.clear_all();
        ctx.blit_image(BLRect(0, 0, 256, 256), src, BLRectI(sx, sy, side, side));
        ctx.end();
      }
      BLImageCodec codec;
      BLArray<uint8_t> encoded;
      if (codec.find_by_name("PNG") != BL_SUCCESS ||
          dst.write_to_data(encoded, codec) != BL_SUCCESS || encoded.size() == 0) {
        std::lock_guard<std::mutex> lk(comm_mutex_);
        comm_toast_ = "Could not encode avatar PNG.";
        request_ui_redraw();
        return;
      }
      std::vector<uint8_t> png_bytes(encoded.data(), encoded.data() + encoded.size());
      std::string token;
      if (!ensure_fresh_community_token(token, auth_gen, cancel.get(), /*open_signin_on_expire=*/true)) {
        return;
      }
      std::string new_url;
      int status_code = 0;
      bool ok = assets::CommunityClient::upload_avatar_png(
          assets::CommunityClient::default_endpoints(), token, png_bytes, new_url, &err,
          cancel.get(), {}, &status_code);
      if (!ok && status_code == 401 &&
          refresh_community_token_on_401(token, auth_gen, cancel.get(), /*open_signin_on_expire=*/true)) {
        err.clear();
        ok = assets::CommunityClient::upload_avatar_png(
            assets::CommunityClient::default_endpoints(), token, png_bytes, new_url, &err,
            cancel.get(), {}, &status_code);
      }
      if (cancel->load(std::memory_order_acquire)) return;
      if (ok && !new_url.empty()) {
        std::filesystem::path av_cached;
        assets::CommunityClient::download_avatar_to_cache(
            new_url, community_avatar_cache_dir(), av_cached, cancel.get());
        assets::CommunityAuthSession saved_sess{};
        bool still_same_auth = false;
        {
          std::lock_guard<std::mutex> lk(comm_mutex_);
          if (comm_auth_gen_ == auth_gen && comm_session_.is_authenticated()) {
            comm_session_.avatar_url = new_url;
            saved_sess = comm_session_;
            still_same_auth = true;
          }
          if (!av_cached.empty()) {
            comm_avatar_paths_[new_url] = av_cached.string();
          }
          if (comm_profile_.handle == handle_copy) {
            comm_profile_.avatar_url = new_url;
          }
          for (auto& it : comm_items_) {
            if (it.author.handle == handle_copy) it.author.avatar_url = new_url;
          }
          ++comm_items_rev_;
          comm_toast_ = "Profile photo updated";
        }
        if (still_same_auth) {
          assets::CommunityClient::save_session(community_session_path(), saved_sess);
        }
      } else {
        std::lock_guard<std::mutex> lk(comm_mutex_);
        if (comm_auth_gen_ == auth_gen) {
          comm_toast_ = err.empty() ? "Could not upload photo." : err;
        }
      }
      request_ui_redraw();
    });
  }

  void community_sign_in() override {
    {
      std::lock_guard<std::mutex> lk(comm_mutex_);
      if (comm_auth_busy_) return;
      comm_auth_busy_ = true;
      comm_auth_error_.clear();
    }
    request_ui_redraw();
    spawn_t3k_worker(100, [this](const std::shared_ptr<std::atomic<bool>>& cancel) {
      assets::CommunityAuthSession next_sess{};
      std::string err;
      const bool ok = assets::CommunityClient::run_oauth_login(
          assets::CommunityClient::default_endpoints(), community_session_path(), next_sess, &err,
          cancel.get(), {}, 300);
      std::string avatar_url_copy;
      {
        std::lock_guard<std::mutex> lk(comm_mutex_);
        comm_auth_busy_ = false;
        if (ok) {
          ++comm_auth_gen_;
          comm_session_ = std::move(next_sess);
          avatar_url_copy = comm_session_.avatar_url;
          comm_auth_error_.clear();
          if (comm_modal_ == 2) comm_modal_ = 0;
          comm_toast_ = "Signed in as @" + comm_session_.handle;
        } else if (!err.empty() && err != "Sign-in canceled") {
          comm_auth_error_ = err;
        }
      }
      if (ok && !t3k_shutdown_.load(std::memory_order_acquire)) {
        prefetch_community_avatar(avatar_url_copy);
        community_refresh_feed();
        community_refresh_notifications();
      }
      request_ui_redraw();
    });
  }

  void community_cancel_sign_in() override {
    std::lock_guard<std::mutex> lk(t3k_workers_mutex_);
    for (auto& w : t3k_workers_) {
      if (w.kind == 100 && w.cancel) w.cancel->store(true, std::memory_order_release);
    }
    std::lock_guard<std::mutex> clk(comm_mutex_);
    comm_auth_busy_ = false;
    request_ui_redraw();
  }

  void community_sign_out() override {
    std::string rt;
    bool was_fav_only = false;
    {
      std::lock_guard<std::mutex> lk(comm_mutex_);
      ++comm_auth_gen_;
      rt = comm_session_.refresh_token;
      comm_session_ = assets::CommunityAuthSession{};
      was_fav_only = comm_fav_only_ || comm_private_scope_;
      comm_fav_only_ = false;
      comm_private_scope_ = false;
      comm_profile_favorites_.clear();
      comm_notifications_.clear();
      comm_unread_notifications_ = 0;
      comm_notifications_loading_ = false;
      comm_sidebar_open_ = false;
      comm_comments_.clear();
      comm_comments_error_.clear();
      comm_highlight_comment_id_.clear();
      for (auto& r : comm_items_) r.favorited_by_me = false;
      comm_detail_rig_.favorited_by_me = false;
      for (auto& r : comm_profile_.rigs.items) r.favorited_by_me = false;
      ++comm_items_rev_;
      comm_toast_ = "Signed out";
    }
    {
      std::lock_guard<std::mutex> wlk(t3k_workers_mutex_);
      for (auto& w : t3k_workers_) {
        if ((w.kind == 100 || w.kind == 107 || w.kind == 109 || w.kind == 110 ||
             w.kind == 111 || w.kind == 112 || w.kind == 115 || w.kind == 117 ||
             w.kind == 118 || w.kind == 119) &&
            w.cancel) {
          w.cancel->store(true, std::memory_order_release);
        }
      }
    }
    assets::CommunityClient::clear_session(community_session_path());
    if (!rt.empty()) {
      spawn_t3k_worker(101, [rt](const std::shared_ptr<std::atomic<bool>>& cancel) {
        assets::CommunityClient::logout(assets::CommunityClient::default_endpoints(), rt,
                                        cancel.get());
      });
    }
    if (was_fav_only) {
      community_refresh_feed();
    }
    request_ui_redraw();
  }

  void community_set_filters(const std::string& query, const std::string& category,
                             const std::string& sort, bool native_only) override {
    {
      std::lock_guard<std::mutex> lk(comm_mutex_);
      comm_query_ = query;
      comm_category_ = category;
      comm_sort_ = sort.empty() ? "popular" : sort;
      comm_native_only_ = native_only;
      comm_page_ = 1;
    }
    community_refresh_feed();
  }

  void community_set_extended_filters(
      const std::string& query, const std::string& category, const std::string& sort,
      bool fav_only, const std::string& compat, const std::string& rig_type, bool verified_only,
      bool featured_only, const std::vector<std::string>& tags) override {
    {
      std::lock_guard<std::mutex> lk(comm_mutex_);
      comm_query_ = query;
      comm_category_ = category;
      comm_sort_ = sort.empty() ? "popular" : sort;
      comm_fav_only_ = fav_only;
      comm_compat_ = compat;
      comm_native_only_ = (compat == "native");
      comm_rig_type_ = rig_type;
      comm_verified_only_ = verified_only;
      comm_featured_only_ = featured_only;
      comm_tags_ = tags;
      comm_page_ = 1;
    }
    community_refresh_feed();
  }

  void community_set_publish_tags(const std::vector<std::string>& tags) override {
    std::lock_guard<std::mutex> lk(comm_mutex_);
    comm_publish_tags_ = tags;
  }

  void community_fetch_profile_favorites() override {
    uint64_t auth_gen = 0;
    {
      std::lock_guard<std::mutex> lk(comm_mutex_);
      if (!comm_session_.is_authenticated()) return;
      auth_gen = comm_auth_gen_;
    }
    spawn_t3k_worker(111, [this, auth_gen](const std::shared_ptr<std::atomic<bool>>& cancel) {
      std::string token;
      if (!ensure_fresh_community_token(token, auth_gen, cancel.get(), /*open_signin_on_expire=*/false)) {
        return;
      }
      assets::CommunityFeedQuery q{};
      q.fav_only = true;
      q.sort = "latest";
      q.page = 1;
      q.page_size = 24;
      auto pg = assets::CommunityClient::fetch_rigs(
          assets::CommunityClient::default_endpoints(), token, q, cancel.get());
      if (pg.status_code == 401 &&
          refresh_community_token_on_401(token, auth_gen, cancel.get(), /*open_signin_on_expire=*/false)) {
        pg = assets::CommunityClient::fetch_rigs(
            assets::CommunityClient::default_endpoints(), token, q, cancel.get());
      }
      if (cancel->load(std::memory_order_acquire)) return;
      if (pg.error.empty()) {
        for (auto& item : pg.items) {
          if (cancel->load(std::memory_order_acquire)) break;
          if (!item.board_image_url.empty()) {
            std::filesystem::path cached;
            if (assets::CommunityClient::download_board_png_to_cache(
                    item.board_image_url, item.id, community_board_cache_dir(), cached,
                    cancel.get(), {}, item.is_private ? token : std::string())) {
              item.local_board_png_path = cached.string();
            }
          }
        }
        if (cancel->load(std::memory_order_acquire)) return;
        std::lock_guard<std::mutex> lk(comm_mutex_);
        if (comm_auth_gen_ == auth_gen) {
          comm_profile_favorites_ = std::move(pg.items);
          ++comm_items_rev_;
        }
        request_ui_redraw();
      }
    });
  }

  void community_refresh_feed() override {
    fetch_community_feed_page(1, false);
  }

  void community_load_more() override {
    int next_page = 1;
    {
      std::lock_guard<std::mutex> lk(comm_mutex_);
      if (comm_loading_ || comm_loading_more_ || !comm_has_more_) return;
      next_page = comm_page_ + 1;
    }
    fetch_community_feed_page(next_page, true);
  }

  void community_open_detail(const std::string& id_or_slug) override {
    community_open_detail_tab(id_or_slug, 0, {}, -1);
  }

  void community_close_detail() override {
    {
      std::lock_guard<std::mutex> lk(comm_mutex_);
      comm_sidebar_open_ = false;
      comm_highlight_comment_id_.clear();
      if (comm_view_ == 1u) comm_view_ = 0u;
    }
    request_ui_redraw();
  }

  void community_set_sidebar_tab(uint8_t tab) override {
    std::string rig_id_to_fetch;
    {
      std::lock_guard<std::mutex> lk(comm_mutex_);
      comm_sidebar_tab_ = (tab == 1u) ? 1u : 0u;
      if (comm_sidebar_tab_ == 1u && !comm_detail_rig_.id.empty() && !comm_comments_loading_) {
        rig_id_to_fetch = comm_detail_rig_.id;
      }
    }
    if (!rig_id_to_fetch.empty()) {
      fetch_community_rig_comments(rig_id_to_fetch);
    }
    request_ui_redraw();
  }

  void community_open_detail_tab(const std::string& id_or_slug, uint8_t tab,
                                 const std::string& highlight_comment_id,
                                 int scope_hint) override {
    if (id_or_slug.empty()) return;
    uint64_t detail_gen = 0;
    uint64_t auth_gen = 0;
    bool need_feed_refresh = false;
    {
      std::lock_guard<std::mutex> lk(comm_mutex_);
      comm_open_ = true;
      if (scope_hint == 0 || scope_hint == 1) {
        const bool want_priv = (scope_hint == 1) &&
                               comm_session_.is_authenticated() &&
                               (comm_session_.in_private_circle || comm_session_.is_admin);
        if (comm_private_scope_ != want_priv) {
          comm_private_scope_ = want_priv;
          need_feed_refresh = true;
        }
        comm_view_ = 0u;
      } else if (comm_view_ == 1u) {
        comm_view_ = 0u;
      }
      if (comm_items_.empty() && !comm_loading_) {
        need_feed_refresh = true;
      }
      const bool same_rig =
          (!comm_detail_rig_.id.empty() &&
           (comm_detail_rig_.id == id_or_slug || comm_detail_rig_.slug == id_or_slug));
      comm_sidebar_open_ = true;
      comm_sidebar_tab_ = (tab == 1u) ? 1u : 0u;
      comm_highlight_comment_id_ = highlight_comment_id;
      comm_detail_loading_ = true;
      comm_comments_error_.clear();
      if (!same_rig) {
        comm_comments_.clear();
      }
      comm_comments_loading_ = true;
      comm_error_.clear();
      detail_gen = ++comm_detail_gen_;
      auth_gen = comm_auth_gen_;
      auto try_match = [&](const std::vector<assets::CommunityRigItem>& list) {
        for (const auto& item : list) {
          if (item.id == id_or_slug || item.slug == id_or_slug) {
            comm_detail_rig_ = item;
            return true;
          }
        }
        return false;
      };
      if (!try_match(comm_items_) && !try_match(comm_profile_.rigs.items) &&
          !try_match(comm_profile_favorites_)) {
        if (comm_detail_rig_.id != id_or_slug && comm_detail_rig_.slug != id_or_slug) {
          comm_detail_rig_ = assets::CommunityRigItem{};
        }
      }
      if (comm_detail_rig_.local_board_png_path.empty() &&
          assets::CommunityClient::is_valid_rig_id(comm_detail_rig_.id)) {
        const auto p = community_board_cache_dir() / (comm_detail_rig_.id + ".png");
        std::error_code ec;
        if (std::filesystem::exists(p, ec) && std::filesystem::file_size(p, ec) > 32) {
          comm_detail_rig_.local_board_png_path = p.string();
        }
      }
    }
    if (need_feed_refresh) {
      community_refresh_feed();
    }
    request_ui_redraw();
    fetch_community_rig_comments(id_or_slug);
    spawn_t3k_worker(103, [this, id_or_slug, detail_gen, auth_gen](
                              const std::shared_ptr<std::atomic<bool>>& cancel) {
      std::string token;
      ensure_fresh_community_token(token, auth_gen, cancel.get(), /*open_signin_on_expire=*/false);
      assets::CommunityRigItem rig{};
      std::string err;
      int status_code = 0;
      const bool ok = assets::CommunityClient::fetch_rig_detail(
          assets::CommunityClient::default_endpoints(), token, id_or_slug, rig, &err, cancel.get(),
          {}, &status_code);
      if (cancel->load(std::memory_order_acquire)) return;
      if (ok && !rig.board_image_url.empty()) {
        std::filesystem::path cached;
        if (assets::CommunityClient::download_board_png_to_cache(
                rig.board_image_url, rig.id, community_board_cache_dir(), cached, cancel.get(), {},
                rig.is_private ? token : std::string())) {
          rig.local_board_png_path = cached.string();
        }
      }
      if (ok && !rig.author.avatar_url.empty()) {
        std::filesystem::path av_cached;
        if (assets::CommunityClient::download_avatar_to_cache(
                rig.author.avatar_url, community_avatar_cache_dir(), av_cached, cancel.get())) {
          std::lock_guard<std::mutex> alk(comm_mutex_);
          comm_avatar_paths_[rig.author.avatar_url] = av_cached.string();
        }
      }
      if (cancel->load(std::memory_order_acquire)) return;
      {
        std::lock_guard<std::mutex> lk(comm_mutex_);
        if (detail_gen != comm_detail_gen_) return;
        comm_detail_loading_ = false;
        if (ok) {
          comm_detail_rig_ = std::move(rig);
        } else if (!err.empty()) {
          comm_error_ = err;
        }
      }
      request_ui_redraw();
    });
  }

  void fetch_community_rig_comments(const std::string& id_or_slug) {
    if (id_or_slug.empty()) return;
    uint64_t cgen = 0;
    uint64_t auth_gen = 0;
    {
      std::lock_guard<std::mutex> lk(comm_mutex_);
      comm_comments_loading_ = true;
      comm_comments_error_.clear();
      cgen = ++comm_comments_gen_;
      auth_gen = comm_auth_gen_;
    }
    request_ui_redraw();
    spawn_t3k_worker(115, [this, id_or_slug, cgen, auth_gen](
                              const std::shared_ptr<std::atomic<bool>>& cancel) {
      std::string token;
      ensure_fresh_community_token(token, auth_gen, cancel.get(), /*open_signin_on_expire=*/false);
      std::vector<assets::CommunityCommentItem> items;
      int total = 0;
      std::string err;
      int status_code = 0;
      const bool ok = assets::CommunityClient::fetch_rig_comments(
          assets::CommunityClient::default_endpoints(), token, id_or_slug, items, &total, &err,
          cancel.get(), {}, &status_code);
      if (cancel->load(std::memory_order_acquire)) return;
      if (ok) {
        for (const auto& c : items) {
          if (!c.author.avatar_url.empty()) prefetch_community_avatar(c.author.avatar_url);
          for (const auto& rep : c.replies) {
            if (!rep.author.avatar_url.empty()) prefetch_community_avatar(rep.author.avatar_url);
          }
        }
      }
      if (cancel->load(std::memory_order_acquire)) return;
      {
        std::lock_guard<std::mutex> lk(comm_mutex_);
        if (cgen != comm_comments_gen_) return;
        comm_comments_loading_ = false;
        if (ok) {
          comm_comments_ = std::move(items);
          if (comm_detail_rig_.id == id_or_slug || comm_detail_rig_.slug == id_or_slug) {
            comm_detail_rig_.comments_count = total;
          }
          for (auto& r : comm_items_) {
            if (r.id == id_or_slug || r.slug == id_or_slug) {
              r.comments_count = total;
              ++comm_items_rev_;
            }
          }
        } else if (!err.empty()) {
          comm_comments_error_ = err;
        }
      }
      request_ui_redraw();
    });
  }

  void community_post_comment(const std::string& rig_id, const std::string& body,
                              const std::string& parent_id) override {
    if (rig_id.empty()) return;
    std::string trimmed = body;
    while (!trimmed.empty() && (trimmed.front() == ' ' || trimmed.front() == '\t' ||
                                trimmed.front() == '\n' || trimmed.front() == '\r')) {
      trimmed.erase(trimmed.begin());
    }
    while (!trimmed.empty() && (trimmed.back() == ' ' || trimmed.back() == '\t' ||
                                trimmed.back() == '\n' || trimmed.back() == '\r')) {
      trimmed.pop_back();
    }
    if (trimmed.empty()) return;

    uint64_t auth_gen = 0;
    {
      std::lock_guard<std::mutex> lk(comm_mutex_);
      if (!comm_session_.is_authenticated()) {
        comm_modal_ = 2;
        request_ui_redraw();
        return;
      }
      if (comm_comment_posting_) return;
      comm_comment_posting_ = true;
      comm_comments_error_.clear();
      auth_gen = comm_auth_gen_;
    }
    request_ui_redraw();

    spawn_t3k_worker(119, [this, rig_id, trimmed, parent_id, auth_gen](
                              const std::shared_ptr<std::atomic<bool>>& cancel) {
      std::string token;
      if (!ensure_fresh_community_token(token, auth_gen, cancel.get(),
                                        /*open_signin_on_expire=*/true)) {
        std::lock_guard<std::mutex> lk(comm_mutex_);
        comm_comment_posting_ = false;
        request_ui_redraw();
        return;
      }
      assets::CommunityCommentItem created{};
      int new_count = 0;
      std::string err;
      int status_code = 0;
      bool ok = assets::CommunityClient::post_rig_comment(
          assets::CommunityClient::default_endpoints(), token, rig_id, trimmed, parent_id, created,
          &new_count, &err, cancel.get(), {}, &status_code);
      if (!ok && status_code == 401 &&
          refresh_community_token_on_401(token, auth_gen, cancel.get(), true)) {
        err.clear();
        ok = assets::CommunityClient::post_rig_comment(
            assets::CommunityClient::default_endpoints(), token, rig_id, trimmed, parent_id, created,
            &new_count, &err, cancel.get(), {}, &status_code);
      }
      if (cancel->load(std::memory_order_acquire)) return;
      if (ok && !created.author.avatar_url.empty()) {
        prefetch_community_avatar(created.author.avatar_url);
      }
      {
        std::lock_guard<std::mutex> lk(comm_mutex_);
        comm_comment_posting_ = false;
        if (comm_auth_gen_ != auth_gen) return;
        if (ok) {
          if (!created.parent_id.empty()) {
            bool attached = false;
            for (auto& root : comm_comments_) {
              if (root.id == created.parent_id) {
                root.replies.push_back(created);
                attached = true;
                break;
              }
            }
            if (!attached) comm_comments_.push_back(created);
          } else {
            comm_comments_.push_back(created);
          }
          if (comm_detail_rig_.id == rig_id) {
            comm_detail_rig_.comments_count = new_count;
          }
          for (auto& r : comm_items_) {
            if (r.id == rig_id) r.comments_count = new_count;
          }
          for (auto& r : comm_profile_.rigs.items) {
            if (r.id == rig_id) r.comments_count = new_count;
          }
          for (auto& r : comm_profile_favorites_) {
            if (r.id == rig_id) r.comments_count = new_count;
          }
          ++comm_items_rev_;
        } else {
          comm_comments_error_ = err.empty() ? "Could not post comment." : err;
        }
      }
      request_ui_redraw();
    });
  }

  void community_delete_comment(const std::string& rig_id,
                                const std::string& comment_id) override {
    if (rig_id.empty() || comment_id.empty()) return;
    uint64_t auth_gen = 0;
    {
      std::lock_guard<std::mutex> lk(comm_mutex_);
      if (!comm_session_.is_authenticated()) return;
      auth_gen = comm_auth_gen_;
    }
    spawn_t3k_worker(119, [this, rig_id, comment_id, auth_gen](
                              const std::shared_ptr<std::atomic<bool>>& cancel) {
      std::string token;
      if (!ensure_fresh_community_token(token, auth_gen, cancel.get(),
                                        /*open_signin_on_expire=*/true)) {
        return;
      }
      int new_count = 0;
      std::string err;
      int status_code = 0;
      bool ok = assets::CommunityClient::delete_rig_comment(
          assets::CommunityClient::default_endpoints(), token, rig_id, comment_id, &new_count,
          &err, cancel.get(), {}, &status_code);
      if (!ok && status_code == 401 &&
          refresh_community_token_on_401(token, auth_gen, cancel.get(), true)) {
        err.clear();
        ok = assets::CommunityClient::delete_rig_comment(
            assets::CommunityClient::default_endpoints(), token, rig_id, comment_id, &new_count,
            &err, cancel.get(), {}, &status_code);
      }
      if (cancel->load(std::memory_order_acquire)) return;
      {
        std::lock_guard<std::mutex> lk(comm_mutex_);
        if (comm_auth_gen_ != auth_gen) return;
        if (ok) {
          comm_comments_.erase(
              std::remove_if(comm_comments_.begin(), comm_comments_.end(),
                             [&](const auto& c) { return c.id == comment_id; }),
              comm_comments_.end());
          for (auto& root : comm_comments_) {
            root.replies.erase(
                std::remove_if(root.replies.begin(), root.replies.end(),
                               [&](const auto& rep) { return rep.id == comment_id; }),
                root.replies.end());
          }
          if (comm_detail_rig_.id == rig_id) comm_detail_rig_.comments_count = new_count;
          for (auto& r : comm_items_) {
            if (r.id == rig_id) r.comments_count = new_count;
          }
          for (auto& r : comm_profile_.rigs.items) {
            if (r.id == rig_id) r.comments_count = new_count;
          }
          ++comm_items_rev_;
        } else if (!err.empty()) {
          comm_comments_error_ = err;
        }
      }
      request_ui_redraw();
    });
  }

  void community_refresh_notifications() override {
    uint64_t ngen = 0;
    uint64_t auth_gen = 0;
    {
      std::lock_guard<std::mutex> lk(comm_mutex_);
      if (!comm_session_.is_authenticated()) {
        comm_notifications_.clear();
        comm_unread_notifications_ = 0;
        comm_notifications_loading_ = false;
        return;
      }
      comm_notifications_loading_ = true;
      ngen = ++comm_notif_gen_;
      auth_gen = comm_auth_gen_;
    }
    spawn_t3k_worker(117, [this, ngen, auth_gen](
                              const std::shared_ptr<std::atomic<bool>>& cancel) {
      std::string token;
      if (!ensure_fresh_community_token(token, auth_gen, cancel.get(),
                                        /*open_signin_on_expire=*/false)) {
        std::lock_guard<std::mutex> lk(comm_mutex_);
        if (ngen == comm_notif_gen_) comm_notifications_loading_ = false;
        return;
      }
      std::vector<assets::CommunityNotificationItem> items;
      int unread = 0;
      std::string err;
      int status_code = 0;
      bool ok = assets::CommunityClient::fetch_notifications(
          assets::CommunityClient::default_endpoints(), token, items, &unread, &err, cancel.get(),
          {}, &status_code);
      if (!ok && status_code == 401 &&
          refresh_community_token_on_401(token, auth_gen, cancel.get(), false)) {
        ok = assets::CommunityClient::fetch_notifications(
            assets::CommunityClient::default_endpoints(), token, items, &unread, &err, cancel.get(),
            {}, &status_code);
      }
      if (cancel->load(std::memory_order_acquire)) return;
      if (ok) {
        for (const auto& n : items) {
          if (!n.actor.avatar_url.empty()) prefetch_community_avatar(n.actor.avatar_url);
        }
      }
      if (cancel->load(std::memory_order_acquire)) return;
      {
        std::lock_guard<std::mutex> lk(comm_mutex_);
        if (ngen != comm_notif_gen_ || auth_gen != comm_auth_gen_) return;
        comm_notifications_loading_ = false;
        if (ok) {
          comm_notifications_ = std::move(items);
          comm_unread_notifications_ = unread;
        }
      }
      request_ui_redraw();
    });
  }

  void community_mark_notification_read(const std::string& notification_id) override {
    if (notification_id.empty()) return;
    uint64_t auth_gen = 0;
    {
      std::lock_guard<std::mutex> lk(comm_mutex_);
      if (!comm_session_.is_authenticated()) return;
      auth_gen = comm_auth_gen_;
      for (auto& n : comm_notifications_) {
        if (n.id == notification_id && !n.is_read) {
          n.is_read = true;
          comm_unread_notifications_ = std::max(0, comm_unread_notifications_ - 1);
          break;
        }
      }
    }
    request_ui_redraw();
    spawn_t3k_worker(118, [this, notification_id, auth_gen](
                              const std::shared_ptr<std::atomic<bool>>& cancel) {
      std::string token;
      if (!ensure_fresh_community_token(token, auth_gen, cancel.get(), false)) return;
      int unread = 0;
      int status_code = 0;
      const bool ok = assets::CommunityClient::mark_notifications_read(
          assets::CommunityClient::default_endpoints(), token, notification_id, false, &unread,
          nullptr, cancel.get(), {}, &status_code);
      if (cancel->load(std::memory_order_acquire)) return;
      if (ok) {
        std::lock_guard<std::mutex> lk(comm_mutex_);
        if (auth_gen == comm_auth_gen_) comm_unread_notifications_ = unread;
        request_ui_redraw();
      }
    });
  }

  void community_mark_all_notifications_read() override {
    uint64_t auth_gen = 0;
    {
      std::lock_guard<std::mutex> lk(comm_mutex_);
      if (!comm_session_.is_authenticated()) return;
      auth_gen = comm_auth_gen_;
      for (auto& n : comm_notifications_) n.is_read = true;
      comm_unread_notifications_ = 0;
    }
    request_ui_redraw();
    spawn_t3k_worker(118, [this, auth_gen](const std::shared_ptr<std::atomic<bool>>& cancel) {
      std::string token;
      if (!ensure_fresh_community_token(token, auth_gen, cancel.get(), false)) return;
      int unread = 0;
      int status_code = 0;
      const bool ok = assets::CommunityClient::mark_notifications_read(
          assets::CommunityClient::default_endpoints(), token, {}, true, &unread, nullptr,
          cancel.get(), {}, &status_code);
      if (cancel->load(std::memory_order_acquire)) return;
      if (ok) {
        std::lock_guard<std::mutex> lk(comm_mutex_);
        if (auth_gen == comm_auth_gen_) comm_unread_notifications_ = unread;
        request_ui_redraw();
      }
    });
  }

  void community_open_profile(const std::string& handle) override {
    if (handle.empty()) return;
    uint64_t prof_gen = 0;
    uint64_t auth_gen = 0;
    bool is_own_profile = false;
    {
      std::lock_guard<std::mutex> lk(comm_mutex_);
      comm_open_ = true;
      comm_view_ = 2;
      comm_profile_loading_ = true;
      comm_profile_tab_ = 0;
      comm_error_.clear();
      prof_gen = ++comm_profile_gen_;
      auth_gen = comm_auth_gen_;
      is_own_profile = comm_session_.is_authenticated() && handle == comm_session_.handle;
      if (comm_profile_.handle != handle) {
        comm_profile_ = assets::CommunityUserProfile{};
        comm_profile_.handle = handle;
        if (is_own_profile) {
          comm_profile_.id = comm_session_.user_id;
          comm_profile_.display_name = comm_session_.display_name;
          comm_profile_.avatar_url = comm_session_.avatar_url;
          comm_profile_.bio = comm_session_.bio;
          comm_profile_.website_url = comm_session_.website_url;
          comm_profile_.youtube_url = comm_session_.youtube_url;
          comm_profile_.instagram_url = comm_session_.instagram_url;
        }
      }
    }
    if (is_own_profile) {
      community_fetch_profile_favorites();
    }
    request_ui_redraw();
    spawn_t3k_worker(105, [this, handle, prof_gen, auth_gen](
                              const std::shared_ptr<std::atomic<bool>>& cancel) {
      std::string token;
      ensure_fresh_community_token(token, auth_gen, cancel.get(), /*open_signin_on_expire=*/false);
      assets::CommunityUserProfile prof{};
      std::string err;
      int status_code = 0;
      const bool ok = assets::CommunityClient::fetch_user_profile(
          assets::CommunityClient::default_endpoints(), token, handle, 1, 24, prof, &err,
          cancel.get(), {}, &status_code);
      if (cancel->load(std::memory_order_acquire)) return;
      if (ok) {
        if (!prof.avatar_url.empty()) {
          std::filesystem::path av_cached;
          if (assets::CommunityClient::download_avatar_to_cache(
                  prof.avatar_url, community_avatar_cache_dir(), av_cached, cancel.get())) {
            std::lock_guard<std::mutex> alk(comm_mutex_);
            comm_avatar_paths_[prof.avatar_url] = av_cached.string();
          }
        }
        for (auto& r : prof.rigs.items) {
          if (cancel->load(std::memory_order_acquire)) break;
          if (!r.board_image_url.empty()) {
            std::filesystem::path cached;
            if (assets::CommunityClient::download_board_png_to_cache(
                    r.board_image_url, r.id, community_board_cache_dir(), cached, cancel.get())) {
              r.local_board_png_path = cached.string();
            }
          }
        }
      }
      if (cancel->load(std::memory_order_acquire)) return;
      {
        std::lock_guard<std::mutex> lk(comm_mutex_);
        if (prof_gen != comm_profile_gen_) return;
        comm_profile_loading_ = false;
        if (ok) {
          comm_profile_ = std::move(prof);
        } else if (!err.empty()) {
          comm_error_ = err;
        }
      }
      request_ui_redraw();
    });
  }

  void community_audition_rig(const std::string& id_or_slug,
                              bool allow_without_t3k = false) override {
    start_or_save_community_rig(id_or_slug, /*for_save=*/false, allow_without_t3k);
  }

  void community_save_rig_to_presets(const std::string& id_or_slug,
                                     bool allow_without_t3k = false) override {
    start_or_save_community_rig(id_or_slug, /*for_save=*/true, allow_without_t3k);
  }

  void community_resume_pending_t3k(bool load_without_amp) override {
    std::optional<assets::CommunityRigItem> rig_opt;
    bool for_save = false;
    {
      std::lock_guard<std::mutex> lk(comm_mutex_);
      rig_opt = std::move(comm_pending_t3k_rig_);
      comm_pending_t3k_rig_.reset();
      for_save = comm_pending_t3k_save_;
      if (comm_modal_ == 3) comm_modal_ = 0;
    }
    if (rig_opt.has_value()) {
      resolve_and_apply_community_rig(*rig_opt, for_save, load_without_amp, /*on_main_thread=*/true);
    }
    request_ui_redraw();
  }

  void community_exit_audition() override {
    std::optional<nlohmann::json> restore_j;
    std::string pid, pname, pfolder, ptag;
    bool pdirty = false;
    {
      std::lock_guard<std::mutex> lk(comm_mutex_);
      if (!comm_auditioning_) return;
      restore_j = std::move(pre_audition_state_json_);
      pre_audition_state_json_.reset();
      pid = pre_audition_preset_id_;
      pname = pre_audition_preset_name_;
      pfolder = pre_audition_preset_folder_;
      ptag = pre_audition_preset_tag_;
      pdirty = pre_audition_dirty_;
      comm_auditioning_ = false;
      comm_audition_rig_id_.clear();
      comm_audition_slug_.clear();
      comm_audition_title_.clear();
      comm_audition_author_.clear();
      comm_audition_category_.clear();
    }
    if (restore_j.has_value()) {
      apply_state_json(*restore_j, /*respect_locks=*/false, /*from_preset_load=*/false, {});
      std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
      active_preset_id_ = pid;
      active_preset_name_ = pname;
      active_preset_folder_ = pfolder;
      active_preset_tag_ = ptag;
      preset_dirty_.store(pdirty, std::memory_order_relaxed);
      sync_preset_indices_locked();
      refresh_missing_asset_paths_locked();
    }
    request_ui_redraw();
  }

  void community_toggle_favorite(const std::string& rig_id, bool favorite) override {
    if (rig_id.empty()) return;
    uint64_t auth_gen = 0;
    std::optional<assets::CommunityRigItem> removed_fav_backup;
    auto apply_fav_delta = [&](bool fav_val, int explicit_cnt) {
      auto upd_vec = [&](std::vector<assets::CommunityRigItem>& vec) {
        for (auto& r : vec) {
          if (r.id == rig_id) {
            if (explicit_cnt >= 0) {
              r.favorited_by_me = fav_val;
              r.favorites_count = explicit_cnt;
            } else if (r.favorited_by_me != fav_val) {
              r.favorited_by_me = fav_val;
              r.favorites_count = std::max(0, r.favorites_count + (fav_val ? 1 : -1));
            }
          }
        }
      };
      upd_vec(comm_items_);
      upd_vec(comm_profile_.rigs.items);
      if (comm_detail_rig_.id == rig_id) {
        if (explicit_cnt >= 0) {
          comm_detail_rig_.favorited_by_me = fav_val;
          comm_detail_rig_.favorites_count = explicit_cnt;
        } else if (comm_detail_rig_.favorited_by_me != fav_val) {
          comm_detail_rig_.favorited_by_me = fav_val;
          comm_detail_rig_.favorites_count =
              std::max(0, comm_detail_rig_.favorites_count + (fav_val ? 1 : -1));
        }
      }
      if (!fav_val) {
        for (auto it = comm_profile_favorites_.begin(); it != comm_profile_favorites_.end(); ++it) {
          if (it->id == rig_id) {
            if (!removed_fav_backup.has_value()) removed_fav_backup = *it;
            comm_profile_favorites_.erase(it);
            break;
          }
        }
      } else {
        upd_vec(comm_profile_favorites_);
      }
      ++comm_items_rev_;
    };
    {
      std::lock_guard<std::mutex> lk(comm_mutex_);
      if (!comm_session_.is_authenticated()) {
        comm_modal_ = 2;
        request_ui_redraw();
        return;
      }
      auth_gen = comm_auth_gen_;
      // Optimistic instant update (TASTE-CORE C13)
      apply_fav_delta(favorite, -1);
    }
    request_ui_redraw();
    spawn_t3k_worker(107, [this, rig_id, favorite, auth_gen, removed_fav_backup](
                              const std::shared_ptr<std::atomic<bool>>& cancel) mutable {
      std::string token;
      if (!ensure_fresh_community_token(token, auth_gen, cancel.get(), /*open_signin_on_expire=*/true)) {
        std::lock_guard<std::mutex> lk(comm_mutex_);
        if (comm_auth_gen_ == auth_gen) {
          // Roll back optimistic toggle
          for (auto& r : comm_items_) {
            if (r.id == rig_id && r.favorited_by_me == favorite) {
              r.favorited_by_me = !favorite;
              r.favorites_count = std::max(0, r.favorites_count + (favorite ? -1 : 1));
            }
          }
          for (auto& r : comm_profile_.rigs.items) {
            if (r.id == rig_id && r.favorited_by_me == favorite) {
              r.favorited_by_me = !favorite;
              r.favorites_count = std::max(0, r.favorites_count + (favorite ? -1 : 1));
            }
          }
          if (comm_detail_rig_.id == rig_id && comm_detail_rig_.favorited_by_me == favorite) {
            comm_detail_rig_.favorited_by_me = !favorite;
            comm_detail_rig_.favorites_count =
                std::max(0, comm_detail_rig_.favorites_count + (favorite ? -1 : 1));
          }
          if (!favorite && removed_fav_backup.has_value()) {
            comm_profile_favorites_.push_back(*removed_fav_backup);
          }
          ++comm_items_rev_;
        }
        request_ui_redraw();
        return;
      }
      int new_cnt = 0;
      std::string err;
      int status_code = 0;
      bool ok = assets::CommunityClient::set_favorite(
          assets::CommunityClient::default_endpoints(), token, rig_id, favorite, &new_cnt, &err,
          cancel.get(), {}, &status_code);
      if (!ok && status_code == 401 &&
          refresh_community_token_on_401(token, auth_gen, cancel.get(), /*open_signin_on_expire=*/true)) {
        err.clear();
        ok = assets::CommunityClient::set_favorite(
            assets::CommunityClient::default_endpoints(), token, rig_id, favorite, &new_cnt, &err,
            cancel.get(), {}, &status_code);
      }
      if (cancel->load(std::memory_order_acquire)) return;
      {
        std::lock_guard<std::mutex> lk(comm_mutex_);
        if (comm_auth_gen_ != auth_gen) return;
        if (ok) {
          for (auto& r : comm_items_) {
            if (r.id == rig_id) {
              r.favorited_by_me = favorite;
              r.favorites_count = new_cnt;
            }
          }
          for (auto& r : comm_profile_.rigs.items) {
            if (r.id == rig_id) {
              r.favorited_by_me = favorite;
              r.favorites_count = new_cnt;
            }
          }
          if (comm_detail_rig_.id == rig_id) {
            comm_detail_rig_.favorited_by_me = favorite;
            comm_detail_rig_.favorites_count = new_cnt;
          }
          for (auto& r : comm_profile_favorites_) {
            if (r.id == rig_id) {
              r.favorited_by_me = favorite;
              r.favorites_count = new_cnt;
            }
          }
          ++comm_items_rev_;
        } else {
          // Roll back optimistic favorite state and inform user
          for (auto& r : comm_items_) {
            if (r.id == rig_id && r.favorited_by_me == favorite) {
              r.favorited_by_me = !favorite;
              r.favorites_count = std::max(0, r.favorites_count + (favorite ? -1 : 1));
            }
          }
          for (auto& r : comm_profile_.rigs.items) {
            if (r.id == rig_id && r.favorited_by_me == favorite) {
              r.favorited_by_me = !favorite;
              r.favorites_count = std::max(0, r.favorites_count + (favorite ? -1 : 1));
            }
          }
          if (comm_detail_rig_.id == rig_id && comm_detail_rig_.favorited_by_me == favorite) {
            comm_detail_rig_.favorited_by_me = !favorite;
            comm_detail_rig_.favorites_count =
                std::max(0, comm_detail_rig_.favorites_count + (favorite ? -1 : 1));
          }
          if (!favorite && removed_fav_backup.has_value()) {
            comm_profile_favorites_.push_back(*removed_fav_backup);
          }
          ++comm_items_rev_;
          comm_toast_ = err.empty() ? "Could not update favorite" : err;
        }
      }
      request_ui_redraw();
    });
  }

  void community_report_rig(const std::string& rig_id, const std::string& reason) override {
    if (rig_id.empty() || reason.empty()) return;
    uint64_t auth_gen = 0;
    {
      std::lock_guard<std::mutex> lk(comm_mutex_);
      if (!comm_session_.is_authenticated()) {
        comm_modal_ = 1;
        comm_toast_ = "Sign in to report a rig.";
        request_ui_redraw();
        return;
      }
      auth_gen = comm_auth_gen_;
    }
    spawn_t3k_worker(108, [this, rig_id, reason, auth_gen](
                              const std::shared_ptr<std::atomic<bool>>& cancel) {
      std::string token;
      ensure_fresh_community_token(token, auth_gen, cancel.get(), /*open_signin_on_expire=*/true);
      if (token.empty()) {
        if (!cancel->load(std::memory_order_acquire)) {
          std::lock_guard<std::mutex> lk(comm_mutex_);
          comm_modal_ = 1;
          comm_toast_ = "Sign in to report a rig.";
          request_ui_redraw();
        }
        return;
      }
      std::string err;
      int status_code = 0;
      bool ok = assets::CommunityClient::report_rig(
          assets::CommunityClient::default_endpoints(), token, rig_id, reason, &err, cancel.get(),
          {}, &status_code);
      if (!ok && status_code == 401 &&
          refresh_community_token_on_401(token, auth_gen, cancel.get(), /*open_signin_on_expire=*/true)) {
        err.clear();
        ok = assets::CommunityClient::report_rig(
            assets::CommunityClient::default_endpoints(), token, rig_id, reason, &err, cancel.get(),
            {}, &status_code);
      }
      if (cancel->load(std::memory_order_acquire)) return;
      {
        std::lock_guard<std::mutex> lk(comm_mutex_);
        if (!ok && status_code == 401) {
          comm_modal_ = 1;
          comm_toast_ = "Sign in to report a rig.";
        } else {
          comm_modal_ = 0;
          comm_toast_ = ok ? "Report submitted for review" : (err.empty() ? "Could not report" : err);
        }
      }
      request_ui_redraw();
    });
  }

  void community_delete_rig(const std::string& rig_id) override {
    if (rig_id.empty()) return;
    uint64_t auth_gen = 0;
    {
      std::lock_guard<std::mutex> lk(comm_mutex_);
      if (!comm_session_.is_authenticated()) {
        comm_modal_ = 2;
        comm_toast_ = "Sign in to delete a rig.";
        request_ui_redraw();
        return;
      }
      auth_gen = comm_auth_gen_;
    }
    spawn_t3k_worker(114, [this, rig_id, auth_gen](
                              const std::shared_ptr<std::atomic<bool>>& cancel) {
      std::string token;
      ensure_fresh_community_token(token, auth_gen, cancel.get(), /*open_signin_on_expire=*/true);
      if (token.empty()) {
        if (!cancel->load(std::memory_order_acquire)) {
          std::lock_guard<std::mutex> lk(comm_mutex_);
          comm_modal_ = 2;
          comm_toast_ = "Sign in to delete a rig.";
          request_ui_redraw();
        }
        return;
      }
      std::string err;
      int status_code = 0;
      bool ok = assets::CommunityClient::delete_rig(
          assets::CommunityClient::default_endpoints(), token, rig_id, &err, cancel.get(), {},
          &status_code);
      if (!ok && status_code == 401 &&
          refresh_community_token_on_401(token, auth_gen, cancel.get(), /*open_signin_on_expire=*/true)) {
        err.clear();
        ok = assets::CommunityClient::delete_rig(
            assets::CommunityClient::default_endpoints(), token, rig_id, &err, cancel.get(), {},
            &status_code);
      }
      if (cancel->load(std::memory_order_acquire)) return;
      bool should_exit_audition = false;
      {
        std::lock_guard<std::mutex> lk(comm_mutex_);
        if (!ok && status_code == 401) {
          comm_modal_ = 2;
          comm_toast_ = "Sign in to delete a rig.";
        } else if (ok) {
          auto erase_by_id = [&](std::vector<assets::CommunityRigItem>& vec) -> bool {
            const size_t before = vec.size();
            vec.erase(std::remove_if(vec.begin(), vec.end(),
                                     [&](const assets::CommunityRigItem& it) { return it.id == rig_id; }),
                      vec.end());
            return vec.size() != before;
          };
          if (erase_by_id(comm_items_)) {
            comm_total_ = std::max(0, comm_total_ - 1);
            ++comm_items_rev_;
          }
          if (erase_by_id(comm_profile_.rigs.items)) {
            comm_profile_.rigs_count = std::max(0, comm_profile_.rigs_count - 1);
          }
          erase_by_id(comm_profile_favorites_);
          if (comm_detail_rig_.id == rig_id) {
            comm_detail_rig_ = assets::CommunityRigItem{};
            comm_sidebar_open_ = false;
            comm_comments_.clear();
            comm_view_ = 0;
          }
          if (comm_auditioning_ && comm_audition_rig_id_ == rig_id) {
            should_exit_audition = true;
          }
          comm_modal_ = 0;
          comm_toast_ = "Rig deleted";
        } else {
          comm_modal_ = 0;
          comm_toast_ = err.empty() ? "Could not delete rig" : err;
        }
      }
      if (should_exit_audition) {
        community_exit_audition();
      }
      request_ui_redraw();
    });
  }

  void community_open_publish_modal() override {
    {
      std::lock_guard<std::mutex> lk(comm_mutex_);
      if (comm_auditioning_) {
        comm_toast_ = "Exit Live Audition before publishing your rig.";
        request_ui_redraw();
        return;
      }
    }
    const nlohmann::json cur = serialize_state_to_json();
    assets::PublishInspectionResult insp = assets::CommunityClient::inspect_rig_for_publish(cur);
    std::string name_copy, folder_copy;
    {
      std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
      name_copy = active_preset_name_;
      folder_copy = active_preset_folder_;
    }
    std::vector<uint8_t> png_bytes;
    assets::CommunityClient::render_rig_board_png(
        insp.sanitized_preset_json, name_copy,
        assets::CommunityClient::folder_to_category(folder_copy), png_bytes);
    {
      std::lock_guard<std::mutex> lk(comm_mutex_);
      comm_publish_inspection_ = std::move(insp);
      comm_publish_blocked_files_ = comm_publish_inspection_.blocked_custom_files;
      comm_publish_t3k_refs_ = comm_publish_inspection_.tone3000_refs;
      comm_publish_ext_plugins_ = comm_publish_inspection_.external_plugins;
      comm_publish_preview_png_ = std::move(png_bytes);
      ++comm_publish_preview_rev_;
      comm_publish_error_.clear();
      if (!comm_session_.is_authenticated()) {
        comm_modal_ = 2;
      } else {
        comm_modal_ = 1;
      }
    }
    request_ui_redraw();
  }

  void community_set_private_scope(bool is_private) override {
    {
      std::lock_guard<std::mutex> lk(comm_mutex_);
      const bool allowed = comm_session_.is_authenticated() &&
                           (comm_session_.in_private_circle || comm_session_.is_admin);
      const bool next = is_private && allowed;
      if (comm_private_scope_ == next) return;
      comm_private_scope_ = next;
    }
    community_refresh_feed();
  }

  void community_create_circle_invite() override {
    uint64_t auth_gen = 0;
    {
      std::lock_guard<std::mutex> lk(comm_mutex_);
      if (!comm_session_.is_authenticated() || !comm_session_.is_admin) return;
      auth_gen = comm_auth_gen_;
      comm_toast_ = "Creating invite link...";
    }
    request_ui_redraw();
    spawn_t3k_worker(115, [this, auth_gen](const std::shared_ptr<std::atomic<bool>>& cancel) {
      std::string token;
      if (!ensure_fresh_community_token(token, auth_gen, cancel.get(),
                                        /*open_signin_on_expire=*/true)) {
        return;
      }
      std::string invite_url;
      std::string err;
      int status_code = 0;
      bool ok = assets::CommunityClient::create_circle_invite(
          assets::CommunityClient::default_endpoints(), token, "", 1, 7, invite_url, &err,
          cancel.get(), {}, &status_code);
      if (!ok && status_code == 401 &&
          refresh_community_token_on_401(token, auth_gen, cancel.get(),
                                         /*open_signin_on_expire=*/true)) {
        err.clear();
        ok = assets::CommunityClient::create_circle_invite(
            assets::CommunityClient::default_endpoints(), token, "", 1, 7, invite_url, &err,
            cancel.get(), {}, &status_code);
      }
      if (cancel->load(std::memory_order_acquire)) return;
      if (ok && !invite_url.empty()) {
        assets::detail::platform_copy_to_clipboard(invite_url);
      }
      {
        std::lock_guard<std::mutex> lk(comm_mutex_);
        if (ok && !invite_url.empty()) {
          comm_toast_ = "Invite link copied (1 use, 7 days)";
        } else {
          comm_toast_ = err.empty() ? "Could not create invite link" : err;
        }
      }
      request_ui_redraw();
    });
  }

  void community_publish_current_rig(const std::string& title, const std::string& category,
                                     const std::string& note,
                                     const std::string& gear_meta,
                                     bool is_private = false) override {
    assets::CommunityPublishRequest req{};
    uint64_t auth_gen = 0;
    bool use_private = false;
    {
      std::lock_guard<std::mutex> lk(comm_mutex_);
      if (!comm_session_.is_authenticated()) {
        comm_modal_ = 2;
        request_ui_redraw();
        return;
      }
      if (comm_auditioning_) {
        comm_publish_error_ = "Exit Live Audition before publishing your own rig.";
        request_ui_redraw();
        return;
      }
      // Trim title and validate length locally before calling API
      std::string trimmed_title = title;
      while (!trimmed_title.empty() &&
             std::isspace(static_cast<unsigned char>(trimmed_title.front()))) {
        trimmed_title.erase(trimmed_title.begin());
      }
      while (!trimmed_title.empty() &&
             std::isspace(static_cast<unsigned char>(trimmed_title.back()))) {
        trimmed_title.pop_back();
      }
      if (trimmed_title.size() < 3u || trimmed_title.size() > 60u) {
        comm_publish_error_ = "Title must be 3 to 60 characters.";
        request_ui_redraw();
        return;
      }
      use_private = is_private && (comm_session_.in_private_circle || comm_session_.is_admin);
      if (!use_private && !comm_publish_inspection_.can_publish()) {
        comm_publish_error_ =
            "For safety and copyright, replace or remove " +
            comm_publish_inspection_.blocked_custom_files.front() + " to publish.";
        request_ui_redraw();
        return;
      }
      if (comm_publishing_) return;
      comm_publishing_ = true;
      comm_publish_error_.clear();
      req.title = trimmed_title;
      req.category = category.empty() ? "dist" : category;
      req.note = note;
      req.gear_meta = gear_meta;
      req.tags = comm_publish_tags_;
      req.namstage_min_version = "2.0.0";
      req.inspection = comm_publish_inspection_;
      req.board_png_bytes = comm_publish_preview_png_;
      req.is_private = use_private;
      auth_gen = comm_auth_gen_;
    }
    if (use_private) {
      std::error_code ec;
      const auto cache_dir = community_board_cache_dir();
      std::filesystem::create_directories(cache_dir, ec);
      static std::atomic<uint64_t> priv_pub_seq{0};
      const auto tmp_bundle =
          cache_dir /
          ("tmp_priv_pub_" +
           std::to_string(priv_pub_seq.fetch_add(1u, std::memory_order_relaxed)) + ".namrig");
      std::string bundle_err;
      if (!export_rig_bundle(tmp_bundle.string(), bundle_err)) {
        std::filesystem::remove(tmp_bundle, ec);
        std::lock_guard<std::mutex> lk(comm_mutex_);
        comm_publishing_ = false;
        comm_publish_error_ =
            bundle_err.empty() ? "Could not package private rig bundle." : bundle_err;
        request_ui_redraw();
        return;
      }
      std::ifstream ifs(tmp_bundle, std::ios::binary | std::ios::ate);
      const auto fsz = ifs ? static_cast<size_t>(ifs.tellg()) : size_t{0};
      if (!ifs || fsz < 22u || fsz > 25u * 1024u * 1024u) {
        ifs.close();
        std::filesystem::remove(tmp_bundle, ec);
        std::lock_guard<std::mutex> lk(comm_mutex_);
        comm_publishing_ = false;
        comm_publish_error_ = (fsz > 25u * 1024u * 1024u)
                                  ? "Private rig bundle exceeds the 25 MB limit."
                                  : "Could not read private rig bundle.";
        request_ui_redraw();
        return;
      }
      req.rig_bundle_bytes.resize(fsz);
      ifs.seekg(0, std::ios::beg);
      ifs.read(reinterpret_cast<char*>(req.rig_bundle_bytes.data()),
               static_cast<std::streamsize>(fsz));
      ifs.close();
      std::filesystem::remove(tmp_bundle, ec);
    }
    request_ui_redraw();
    spawn_t3k_worker(109, [this, req = std::move(req), auth_gen](
                              const std::shared_ptr<std::atomic<bool>>& cancel) mutable {
      std::string token;
      if (!ensure_fresh_community_token(token, auth_gen, cancel.get(), /*open_signin_on_expire=*/true)) {
        std::lock_guard<std::mutex> lk(comm_mutex_);
        comm_publishing_ = false;
        request_ui_redraw();
        return;
      }
      assets::CommunityRigItem published{};
      std::string err;
      int status_code = 0;
      bool ok = assets::CommunityClient::publish_rig(
          assets::CommunityClient::default_endpoints(), token, req, published, &err, cancel.get(),
          {}, &status_code);
      if (!ok && status_code == 401 &&
          refresh_community_token_on_401(token, auth_gen, cancel.get(), /*open_signin_on_expire=*/true)) {
        err.clear();
        ok = assets::CommunityClient::publish_rig(
            assets::CommunityClient::default_endpoints(), token, req, published, &err, cancel.get(),
            {}, &status_code);
      }
      if (ok && assets::CommunityClient::is_valid_rig_id(published.id)) {
        if (req.board_png_bytes.size() > 32) {
          std::error_code ec;
          const auto cache_dir = community_board_cache_dir();
          std::filesystem::create_directories(cache_dir, ec);
          if (!ec) {
            static std::atomic<uint64_t> pub_tmp_seq{0};
            const auto tmp_p =
                cache_dir / (published.id + ".png.tmp." +
                             std::to_string(pub_tmp_seq.fetch_add(1u, std::memory_order_relaxed)));
            const auto final_p = cache_dir / (published.id + ".png");
            std::ofstream ofs(tmp_p, std::ios::binary | std::ios::trunc);
            if (ofs) {
              ofs.write(reinterpret_cast<const char*>(req.board_png_bytes.data()),
                        static_cast<std::streamsize>(req.board_png_bytes.size()));
              ofs.close();
              std::filesystem::rename(tmp_p, final_p, ec);
              if (!ec) {
                published.local_board_png_path = final_p.string();
              } else {
                std::filesystem::remove(tmp_p, ec);
              }
            }
          }
        }
        if (published.local_board_png_path.empty() && !published.board_image_url.empty()) {
          std::filesystem::path cached;
          if (assets::CommunityClient::download_board_png_to_cache(
                  published.board_image_url, published.id, community_board_cache_dir(), cached,
                  cancel.get())) {
            published.local_board_png_path = cached.string();
          }
        }
      }
      std::string avatar_url_copy;
      {
        std::lock_guard<std::mutex> lk(comm_mutex_);
        comm_publishing_ = false;
        if (ok) {
          comm_modal_ = 0;
          comm_toast_ = "Published " + published.title;
          comm_detail_rig_ = published;
          comm_view_ = 1;
          avatar_url_copy = comm_session_.avatar_url;
        } else {
          comm_publish_error_ = err.empty() ? "Could not publish rig." : err;
        }
      }
      if (ok && !t3k_shutdown_.load(std::memory_order_acquire)) {
        prefetch_community_avatar(avatar_url_copy);
        community_refresh_feed();
        community_refresh_notifications();
      }
      request_ui_redraw();
    });
  }

  bool community_pick_cover_image(std::vector<uint8_t>& out_png_640x360) override {
    out_png_640x360.clear();
    if (!gui_view_) return false;
    std::string chosen;
    if (!gui_view_->open_image_dialog(chosen) || chosen.empty()) return false;

    BLImage src;
    if (src.read_from_file(chosen.c_str()) != BL_SUCCESS || src.width() <= 0 || src.height() <= 0) {
      // Fallback: native platform transcode (e.g. WebP/HEIC on macOS)
      std::ifstream ifs(chosen, std::ios::binary | std::ios::ate);
      if (ifs) {
        const auto sz = static_cast<size_t>(ifs.tellg());
        if (sz > 0 && sz <= 16u * 1024u * 1024u) {
          std::vector<uint8_t> raw(sz);
          ifs.seekg(0, std::ios::beg);
          ifs.read(reinterpret_cast<char*>(raw.data()), static_cast<std::streamsize>(sz));
          std::vector<uint8_t> transcoded;
          if (assets::detail::platform_transcode_image_to_png(raw, transcoded) &&
              !transcoded.empty()) {
            src.read_from_data(transcoded.data(), transcoded.size());
          }
        }
      }
    }
    if (src.width() <= 0 || src.height() <= 0) {
      std::lock_guard<std::mutex> lk(comm_mutex_);
      comm_publish_error_ = "Could not read selected image file.";
      request_ui_redraw();
      return false;
    }

    const int sw = src.width();
    const int sh = src.height();
    constexpr int kDstW = static_cast<int>(assets::kCommunityBoardPngWidth);
    constexpr int kDstH = static_cast<int>(assets::kCommunityBoardPngHeight);
    const double target_aspect = static_cast<double>(kDstW) / static_cast<double>(kDstH);
    const double src_aspect = static_cast<double>(sw) / static_cast<double>(sh);
    int crop_w = sw;
    int crop_h = sh;
    if (src_aspect > target_aspect) {
      crop_w = std::max(1, static_cast<int>(std::lround(static_cast<double>(sh) * target_aspect)));
    } else if (src_aspect < target_aspect) {
      crop_h = std::max(1, static_cast<int>(std::lround(static_cast<double>(sw) / target_aspect)));
    }
    const int sx = std::max(0, (sw - crop_w) / 2);
    const int sy = std::max(0, (sh - crop_h) / 2);

    BLImage dst(kDstW, kDstH, BL_FORMAT_PRGB32);
    {
      BLContext ctx(dst);
      ctx.set_fill_style(BLRgba32(0xFF151413u));
      ctx.fill_all();
      ctx.blit_image(BLRect(0, 0, kDstW, kDstH), src, BLRectI(sx, sy, crop_w, crop_h));
      ctx.end();
    }
    BLImageCodec codec;
    BLArray<uint8_t> encoded;
    if (codec.find_by_name("PNG") != BL_SUCCESS ||
        dst.write_to_data(encoded, codec) != BL_SUCCESS || encoded.size() == 0) {
      std::lock_guard<std::mutex> lk(comm_mutex_);
      comm_publish_error_ = "Could not encode cover image as PNG.";
      request_ui_redraw();
      return false;
    }
    if (encoded.size() > assets::kCommunityMaxBoardPngBytes) {
      std::lock_guard<std::mutex> lk(comm_mutex_);
      comm_publish_error_ = "Cover image exceeds 512 KB after PNG encoding. Try a simpler image.";
      request_ui_redraw();
      return false;
    }
    out_png_640x360.assign(encoded.data(), encoded.data() + encoded.size());
    {
      std::lock_guard<std::mutex> lk(comm_mutex_);
      comm_publish_error_.clear();
    }
    return true;
  }

  void community_update_rig(const std::string& rig_id,
                            const std::string& title,
                            const std::string& category,
                            const std::string& note,
                            const std::string& gear_meta,
                            const std::vector<std::string>& tags,
                            const std::vector<uint8_t>& custom_cover_png) override {
    if (rig_id.empty()) return;
    uint64_t auth_gen = 0;
    std::string trimmed_title = title;
    while (!trimmed_title.empty() &&
           std::isspace(static_cast<unsigned char>(trimmed_title.front()))) {
      trimmed_title.erase(trimmed_title.begin());
    }
    while (!trimmed_title.empty() &&
           std::isspace(static_cast<unsigned char>(trimmed_title.back()))) {
      trimmed_title.pop_back();
    }
    {
      std::lock_guard<std::mutex> lk(comm_mutex_);
      if (!comm_session_.is_authenticated()) {
        comm_modal_ = 2;
        request_ui_redraw();
        return;
      }
      if (trimmed_title.size() < 3u || trimmed_title.size() > 60u) {
        comm_publish_error_ = "Title must be 3 to 60 characters.";
        request_ui_redraw();
        return;
      }
      if (comm_publishing_) return;
      comm_publishing_ = true;
      comm_publish_error_.clear();
      auth_gen = comm_auth_gen_;
    }
    request_ui_redraw();
    spawn_t3k_worker(
        117, [this, rig_id, trimmed_title, category, note, gear_meta, tags, custom_cover_png,
              auth_gen](const std::shared_ptr<std::atomic<bool>>& cancel) {
          std::string token;
          if (!ensure_fresh_community_token(token, auth_gen, cancel.get(),
                                            /*open_signin_on_expire=*/true)) {
            std::lock_guard<std::mutex> lk(comm_mutex_);
            comm_publishing_ = false;
            request_ui_redraw();
            return;
          }
          assets::CommunityRigItem updated{};
          std::string err;
          int status_code = 0;
          bool ok = assets::CommunityClient::update_rig(
              assets::CommunityClient::default_endpoints(), token, rig_id, trimmed_title, category,
              note, gear_meta, tags, custom_cover_png, updated, &err, cancel.get(), {},
              &status_code);
          if (!ok && status_code == 401 &&
              refresh_community_token_on_401(token, auth_gen, cancel.get(),
                                             /*open_signin_on_expire=*/true)) {
            err.clear();
            ok = assets::CommunityClient::update_rig(
                assets::CommunityClient::default_endpoints(), token, rig_id, trimmed_title,
                category, note, gear_meta, tags, custom_cover_png, updated, &err, cancel.get(), {},
                &status_code);
          }
          if (cancel->load(std::memory_order_acquire)) return;
          if (ok && !updated.board_image_url.empty()) {
            std::filesystem::path cached;
            if (assets::CommunityClient::download_board_png_to_cache(
                    updated.board_image_url, updated.id, community_board_cache_dir(), cached,
                    cancel.get(), {}, updated.is_private ? token : std::string())) {
              updated.local_board_png_path = cached.string();
            }
          }
          {
            std::lock_guard<std::mutex> lk(comm_mutex_);
            comm_publishing_ = false;
            if (ok) {
              comm_modal_ = 0;
              comm_toast_ = "Updated " + updated.title;
              if (comm_detail_rig_.id == updated.id) {
                comm_detail_rig_ = updated;
              }
              for (auto& r : comm_items_) {
                if (r.id == updated.id) {
                  r = updated;
                  break;
                }
              }
              for (auto& r : comm_profile_.rigs.items) {
                if (r.id == updated.id) {
                  r = updated;
                  break;
                }
              }
              ++comm_items_rev_;
            } else {
              comm_publish_error_ = err.empty() ? "Could not update rig." : err;
            }
          }
          request_ui_redraw();
        });
  }

  bool community_copy_rig_link(const std::string& slug) override {
    if (slug.empty()) return false;
    const bool ok =
        assets::detail::platform_copy_to_clipboard(assets::CommunityClient::build_rig_web_url(slug));
    if (ok) {
      std::lock_guard<std::mutex> lk(comm_mutex_);
      comm_toast_ = "Link copied";
      request_ui_redraw();
    }
    return ok;
  }

  bool community_copy_profile_link(const std::string& handle) override {
    if (handle.empty()) return false;
    const bool ok = assets::detail::platform_copy_to_clipboard(
        assets::CommunityClient::build_profile_web_url(handle));
    if (ok) {
      std::lock_guard<std::mutex> lk(comm_mutex_);
      comm_toast_ = "Profile link copied";
      request_ui_redraw();
    }
    return ok;
  }

  void community_open_rig_in_browser(const std::string& slug) override {
    if (slug.empty()) return;
    assets::detail::platform_open_browser(assets::CommunityClient::build_rig_web_url(slug));
  }

  void community_open_external_url(const std::string& url) override {
    if (url.rfind("https://", 0) != 0 && url.rfind("http://", 0) != 0) return;
    assets::detail::platform_open_browser(url);
  }

  void community_update_profile(const std::string& display_name, const std::string& bio,
                                const std::string& website_url, const std::string& youtube_url,
                                const std::string& instagram_url) override {
    assets::CommunityAuthSession sess_copy;
    uint64_t auth_gen = 0;
    {
      std::lock_guard<std::mutex> lk(comm_mutex_);
      if (!comm_session_.is_authenticated() || comm_profile_saving_) return;
      comm_profile_saving_ = true;
      comm_profile_error_.clear();
      sess_copy = comm_session_;
      auth_gen = comm_auth_gen_;
    }
    request_ui_redraw();
    spawn_t3k_worker(112, [this, sess_copy, auth_gen, display_name, bio, website_url, youtube_url,
                           instagram_url](const std::shared_ptr<std::atomic<bool>>& cancel) mutable {
      std::string token;
      if (!ensure_fresh_community_token(token, auth_gen, cancel.get(), /*open_signin_on_expire=*/true)) {
        std::lock_guard<std::mutex> lk(comm_mutex_);
        comm_profile_saving_ = false;
        request_ui_redraw();
        return;
      }
      {
        std::lock_guard<std::mutex> lk(comm_mutex_);
        if (comm_auth_gen_ == auth_gen) sess_copy = comm_session_;
      }
      std::string err;
      int status_code = 0;
      bool ok = assets::CommunityClient::update_profile(
          assets::CommunityClient::default_endpoints(), token, display_name, bio,
          website_url, youtube_url, instagram_url, sess_copy, &err, cancel.get(), {}, &status_code);
      if (!ok && status_code == 401 &&
          refresh_community_token_on_401(token, auth_gen, cancel.get(), /*open_signin_on_expire=*/true)) {
        {
          std::lock_guard<std::mutex> lk(comm_mutex_);
          if (comm_auth_gen_ == auth_gen) sess_copy = comm_session_;
        }
        err.clear();
        ok = assets::CommunityClient::update_profile(
            assets::CommunityClient::default_endpoints(), token, display_name, bio, website_url,
            youtube_url, instagram_url, sess_copy, &err, cancel.get(), {}, &status_code);
      }
      if (cancel->load(std::memory_order_acquire)) return;
      bool should_save = false;
      assets::CommunityAuthSession to_save{};
      {
        std::lock_guard<std::mutex> lk(comm_mutex_);
        comm_profile_saving_ = false;
        if (ok && comm_auth_gen_ == auth_gen) {
          comm_session_.display_name = sess_copy.display_name;
          comm_session_.bio = sess_copy.bio;
          comm_session_.website_url = sess_copy.website_url;
          comm_session_.youtube_url = sess_copy.youtube_url;
          comm_session_.instagram_url = sess_copy.instagram_url;
          to_save = comm_session_;
          should_save = true;
          if (comm_profile_.handle == comm_session_.handle) {
            comm_profile_.display_name = comm_session_.display_name;
            comm_profile_.bio = comm_session_.bio;
            comm_profile_.website_url = comm_session_.website_url;
            comm_profile_.youtube_url = comm_session_.youtube_url;
            comm_profile_.instagram_url = comm_session_.instagram_url;
          }
          comm_modal_ = 0;
          comm_profile_error_.clear();
          comm_toast_ = "Profile updated";
        } else if (!ok) {
          comm_profile_error_ = err.empty() ? "Could not update profile." : err;
        }
      }
      if (should_save) {
        assets::CommunityClient::save_session(community_session_path(), to_save);
      }
      request_ui_redraw();
    });
  }

  double gui_dpi_scale() const noexcept {
#if defined(_WIN32) || defined(__linux__)
    return std::clamp(gui_scale_, 1.0, 4.0);
#else
    return 1.0;
#endif
  }

  void compute_gui_size(uint32_t& out_w, uint32_t& out_h) const noexcept {
#if defined(_WIN32) || defined(__APPLE__) || defined(__linux__)
    const double dpi = gui_dpi_scale();
    const uint32_t ww = std::clamp(window_w_.load(std::memory_order_relaxed),
                                   ui::kMinWindowW, ui::kMaxWindowW);
    const uint32_t wh = std::clamp(window_h_.load(std::memory_order_relaxed),
                                   ui::kMinWindowH, ui::kMaxWindowH);
    out_w = static_cast<uint32_t>(std::lround(static_cast<double>(ww) * dpi));
    out_h = static_cast<uint32_t>(std::lround(static_cast<double>(wh) * dpi));
#else
    out_w = ui::kWinWidth;
    out_h = ui::kWinHeight;
#endif
  }

  static RtAmpPlugin* from(const clap_plugin_t* plugin) noexcept {
    return plugin ? static_cast<RtAmpPlugin*>(plugin->plugin_data) : nullptr;
  }

  void sync_all_params_to_dsp(bool snap) noexcept {
    for (size_t i = 0; i < kParamCount; ++i) {
      dsp_.set_param(kParamDescs[i].id, param_values_[i].load(std::memory_order_relaxed));
    }
    if (snap) {
      dsp_.snap_targets();
    }
  }

  size_t param_index_clamped(clap_id param_id, size_t max_count) const noexcept {
    const int p_idx = find_param_index(param_id);
    if (p_idx < 0 || max_count == 0) {
      return 0;
    }
    const double v = param_values_[static_cast<size_t>(p_idx)].load(std::memory_order_relaxed);
    const long iv = static_cast<long>(std::floor(v + 0.5));
    return static_cast<size_t>(std::clamp<long>(iv, 0, static_cast<long>(max_count - 1)));
  }

  void set_param_atomic(clap_id param_id, double value) noexcept {
    const int idx = find_param_index(param_id);
    if (idx < 0) {
      return;
    }
    const double clamped = clamp_param_value(kParamDescs[static_cast<size_t>(idx)], value);
    param_values_[static_cast<size_t>(idx)].store(clamped, std::memory_order_relaxed);
  }

  static bool is_gate_param(clap_id param_id) noexcept {
    return param_id >= kParamGateEnable && param_id <= kParamGateResponse;
  }

  static bool is_doubler_param(clap_id param_id) noexcept {
    return param_id == kParamDoublerOn || param_id == kParamDoublerSpreadMs;
  }

  static bool is_global_utility_param(clap_id param_id) noexcept {
    return param_id == kParamInputMode || param_id == kParamActiveScene;
  }

  bool is_param_locked(clap_id param_id) const noexcept {
    if ((param_id == kParamInputGainDb || param_id == kParamInputMode) &&
        lock_input_.load(std::memory_order_relaxed)) {
      return true;
    }
    if (is_gate_param(param_id) && lock_gate_.load(std::memory_order_relaxed)) {
      return true;
    }
    if (param_id == kParamOutGainDb && lock_output_.load(std::memory_order_relaxed)) {
      return true;
    }
    if (param_id == kParamTransposeSt && lock_transpose_.load(std::memory_order_relaxed)) {
      return true;
    }
    if (is_doubler_param(param_id) && lock_doubler_.load(std::memory_order_relaxed)) {
      return true;
    }
    return false;
  }

  // Real-time safe: never acquires asset_mutex_ or allocates.
  void apply_param_value(clap_id param_id, double value) noexcept {
    rt_legacy_touched_.store(true, std::memory_order_relaxed);
    const int idx = find_param_index(param_id);
    if (idx < 0) {
      return;
    }
    rt_param_touched_[static_cast<size_t>(idx)].store(true, std::memory_order_release);
    const double clamped = clamp_param_value(kParamDescs[static_cast<size_t>(idx)], value);
    const double prev =
        param_values_[static_cast<size_t>(idx)].exchange(clamped, std::memory_order_relaxed);
    if (std::abs(prev - clamped) > 1e-6 && !is_param_locked(param_id) &&
        !is_global_utility_param(param_id)) {
      preset_dirty_.store(true, std::memory_order_relaxed);
      rt_ab_dirty_.store(true, std::memory_order_release);
    }

    if (param_id == kParamActiveScene) {
      const int target_scene =
          std::clamp(static_cast<int>(std::llround(clamped)), 0, ui::kNumScenes - 1);
      pending_clap_scene_.store(target_scene, std::memory_order_release);
      if (active_.load(std::memory_order_acquire) && host_ && host_->request_callback) {
        host_->request_callback(host_);
      }
      return;
    }

    uint8_t dirty_bit = 0;
    if (param_id == kParamAmpModel) {
      dirty_bit = kDirtyAmp;
    } else if (param_id == kParamCabAIr) {
      dirty_bit = kDirtyCabA;
    } else if (param_id == kParamCabBIr) {
      dirty_bit = kDirtyCabB;
    }

    if (dirty_bit != 0) {
      const bool had_ext = (ext_path_active_mask_.load(std::memory_order_relaxed) & dirty_bit) != 0;
      if (std::abs(prev - clamped) > 0.25 || had_ext) {
        ext_path_active_mask_.fetch_and(static_cast<uint8_t>(~dirty_bit), std::memory_order_release);
        asset_dirty_mask_.fetch_or(dirty_bit, std::memory_order_release);
        if (active_.load(std::memory_order_acquire) && host_ && host_->request_callback) {
          host_->request_callback(host_);
        }
      }
      return;
    }

    dsp_.set_param(param_id, clamped);
    if (param_id == kParamCabEnable) {
      cab_auto_bypassed_for_full_rig_.store(false, std::memory_order_relaxed);
    }
    if (param_id == kParamDriveMode) {
      const bool has_ext = (ext_path_active_mask_.load(std::memory_order_relaxed) & kDirtyDriveNam) != 0;
      if (clamped >= 4.5 && !has_ext &&
          (std::abs(prev - clamped) > 0.25 || !dsp_.drive().has_factory_nam())) {
        asset_dirty_mask_.fetch_or(kDirtyDriveModel, std::memory_order_release);
        if (active_.load(std::memory_order_acquire) && host_ && host_->request_callback) {
          host_->request_callback(host_);
        }
      }
    } else if (param_id == kParamCabAlign && std::abs(prev - clamped) > 0.25) {
      asset_dirty_mask_.fetch_or(kDirtyCabAlign, std::memory_order_release);
      if (active_.load(std::memory_order_acquire) && host_ && host_->request_callback) {
        host_->request_callback(host_);
      }
    }
  }

  // Must be called with asset_mutex_ locked.
  void apply_amp_full_rig_cab_policy_chain_b_locked(bool is_full_rig) {
    amp_b_is_full_rig_ = is_full_rig;
    const int cab_idx = chain_b_snap_.find_first_index(dsp::ModuleType::kCab);
    if (cab_idx < 0) {
      if (!is_full_rig) cab_b_auto_bypassed_for_full_rig_ = false;
      return;
    }
    auto& cab = chain_b_snap_.slots[static_cast<size_t>(cab_idx)];
    bool cab_changed = false;
    if (is_full_rig) {
      if (cab.enabled) {
        cab.enabled = false;
        cab_b_auto_bypassed_for_full_rig_ = true;
        cab_changed = true;
      }
    } else if (cab_b_auto_bypassed_for_full_rig_) {
      cab_b_auto_bypassed_for_full_rig_ = false;
      if (!cab.enabled) {
        cab.enabled = true;
        cab_changed = true;
      }
    }
    if (cab_changed) {
      publish_chain_b_locked();
    }
  }

  // Must be called with asset_mutex_ locked.
  void apply_amp_full_rig_cab_policy_locked(bool is_full_rig) {
    amp_is_full_rig_ = is_full_rig;
    const int cab_idx = chain_snap_.find_first_index(dsp::ModuleType::kCab);
    if (cab_idx < 0) {
      if (!is_full_rig) cab_auto_bypassed_for_full_rig_.store(false, std::memory_order_relaxed);
      return;
    }
    auto& cab = chain_snap_.slots[static_cast<size_t>(cab_idx)];
    bool cab_changed = false;
    if (is_full_rig) {
      if (cab.enabled) {
        cab.enabled = false;
        cab_auto_bypassed_for_full_rig_.store(true, std::memory_order_relaxed);
        cab_changed = true;
      }
    } else if (cab_auto_bypassed_for_full_rig_.load(std::memory_order_relaxed)) {
      cab_auto_bypassed_for_full_rig_.store(false, std::memory_order_relaxed);
      if (!cab.enabled) {
        cab.enabled = true;
        cab_changed = true;
      }
    }
    if (cab_changed) {
      sync_slot_into_legacy_params_locked(cab, true);
      dsp_.publish_chain_plan(chain_snap_);
      if (!active_.load(std::memory_order_acquire)) dsp_.pull_published_plan_no_xfade();
      if (host_params_ && host_params_->rescan) {
        host_params_->rescan(host_, CLAP_PARAM_RESCAN_VALUES);
      }
    }
  }

  // Must be called with asset_mutex_ locked.
  void sync_drive_embedded_locked() {
    if (!drive_nam_path_.empty()) {
      return;
    }
    const int d_idx = find_param_index(kParamDriveMode);
    if (d_idx < 0) {
      return;
    }
    const int mode = static_cast<int>(
        std::floor(param_values_[static_cast<size_t>(d_idx)].load(std::memory_order_relaxed) + 0.5));
    if (mode >= 5) {
      const size_t drv_idx = std::min(static_cast<size_t>(mode - 5), assets::factory_drive_count() - 1);
      if (drv_idx != loaded_drive_idx_ || !dsp_.drive().has_factory_nam()) {
        if (dsp_.load_drive_embedded(drv_idx)) {
          loaded_drive_idx_ = drv_idx;
        }
      }
    }
  }

  // Off-audio-thread ONLY.
  void sync_pending_embedded_assets(bool commit_now) {
    const uint8_t dirty = asset_dirty_mask_.exchange(0, std::memory_order_acq_rel);
    if (dirty == 0 && !commit_now) {
      return;
    }

    std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
    if (dirty & kDirtyDriveModel) {
      sync_drive_embedded_locked();
    }
    if (dirty & kDirtyAmp) {
      const size_t amp_idx = param_index_clamped(kParamAmpModel, assets::factory_amp_count());
      nam_model_path_.clear();
      if (amp_idx != loaded_amp_idx_ || !dsp_.amp().has_model()) {
        if (dsp_.load_nam_embedded(amp_idx)) {
          loaded_amp_idx_ = amp_idx;
        }
      }
    }
    if (dirty & kDirtyCabA) {
      const size_t ir_idx = param_index_clamped(kParamCabAIr, assets::factory_ir_count());
      cab_a_ir_path_.clear();
      if (ir_idx != loaded_cab_a_idx_ || !dsp_.cab().has_ir_a()) {
        if (dsp_.load_cab_a_embedded(ir_idx)) {
          loaded_cab_a_idx_ = ir_idx;
        }
      }
    }
    if (dirty & kDirtyCabB) {
      const size_t ir_idx = param_index_clamped(kParamCabBIr, assets::factory_ir_count());
      cab_b_ir_path_.clear();
      if (ir_idx != loaded_cab_b_idx_ || !dsp_.cab().has_ir_b()) {
        if (dsp_.load_cab_b_embedded(ir_idx)) {
          loaded_cab_b_idx_ = ir_idx;
        }
      }
    }
    if (dirty & kDirtyCabAlign) {
      dsp_.cab().rebuild_for_align();
    }
    if (commit_now) {
      dsp_.commit_pending_assets();
    }
  }

  bool apply_master_preset(size_t preset_idx) {
    if (preset_idx >= assets::kMasterPresets.size()) {
      return false;
    }
    clear_community_audition_state();
    const auto& p = assets::kMasterPresets[preset_idx];
    if (assets::kMasterPresetEmbeddedJson[preset_idx] != nullptr) {
      const nlohmann::json j =
          nlohmann::json::parse(assets::kMasterPresetEmbeddedJson[preset_idx], nullptr, false);
      if (j.is_object() &&
          apply_state_json(j, /*respect_locks=*/true, /*from_preset_load=*/true,
                           std::string("factory:") + p.load_key)) {
        std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
        reset_ab_state_locked();
        all_fx_temp_bypass_ = false;
        active_preset_id_ = std::string("factory:") + p.load_key;
        active_preset_name_ = p.name;
        switch (p.category) {
          case assets::AssetCategory::kDist:
            active_preset_folder_ = "Distortion";
            active_preset_tag_ = "high";
            break;
          case assets::AssetCategory::kCrunch:
            active_preset_folder_ = "Crunch";
            active_preset_tag_ = "amber";
            break;
          case assets::AssetCategory::kLead:
            active_preset_folder_ = "Lead";
            active_preset_tag_ = "lead";
            break;
          case assets::AssetCategory::kSpecial:
            active_preset_folder_ = "Special";
            active_preset_tag_ = "special";
            break;
          case assets::AssetCategory::kClean:
          default:
            active_preset_folder_ = "Clean";
            active_preset_tag_ = "emerald";
            break;
        }
        preset_dirty_.store(false, std::memory_order_relaxed);
        sync_preset_indices_locked();
      refresh_missing_asset_paths_locked();
      }
      if (host_preset_load_ && host_preset_load_->loaded) {
        host_preset_load_->loaded(host_, CLAP_PRESET_DISCOVERY_LOCATION_PLUGIN, nullptr, p.load_key);
      }
      return true;
    }
    const int amp_idx = assets::find_factory_amp_by_id(p.amp_id);
    const int cab_a_idx = assets::find_factory_ir_by_id(p.cab_a_ir_id);
    const int cab_b_idx = assets::find_factory_ir_by_id(p.cab_b_ir_id);
    if (amp_idx < 0 || cab_a_idx < 0 || cab_b_idx < 0) {
      return false;
    }

    auto set_unless_locked = [&](clap_id pid, double v) {
      if (!is_param_locked(pid)) {
        set_param_atomic(pid, v);
      }
    };

    set_unless_locked(kParamBypass, 0.0);
    set_unless_locked(kParamInputGainDb, 0.0);
    set_unless_locked(kParamOutGainDb, p.out_gain_db);
    set_unless_locked(kParamTransposeSt, 0.0);

    set_unless_locked(kParamGateEnable, p.gate_enable ? 1.0 : 0.0);
    set_unless_locked(kParamGateThresholdDb, p.gate_threshold_db);
    set_unless_locked(kParamGateReleaseMs, p.gate_release_ms);
    set_unless_locked(kParamGateRangeDb, p.gate_range_db);
    set_unless_locked(kParamGateResponse, static_cast<double>(p.gate_response));

    set_param_atomic(kParamCompEnable, p.comp_enable ? 1.0 : 0.0);
    set_param_atomic(kParamCompAmount, p.comp_amount);
    set_param_atomic(kParamCompMix, p.comp_mix);
    set_param_atomic(kParamCompLevelDb, p.comp_level_db);
    set_param_atomic(kParamCompAttack, static_cast<double>(p.comp_attack));
    set_param_atomic(kParamCompModel, static_cast<double>(p.comp_model));

    set_param_atomic(kParamDriveEnable, p.drive_enable ? 1.0 : 0.0);
    set_param_atomic(kParamDriveAmount, p.drive_amount);
    set_param_atomic(kParamDriveTone, p.drive_tone);
    set_param_atomic(kParamDriveAttack, static_cast<double>(p.drive_attack));
    set_param_atomic(kParamDriveLevelDb, p.drive_level_db);
    set_param_atomic(kParamDriveBrightDb, p.drive_bright_db);
    set_param_atomic(kParamDriveMode, static_cast<double>(p.drive_mode));

    set_param_atomic(kParamAmpEnable, p.amp_enable ? 1.0 : 0.0);
    set_param_atomic(kParamAmpGain, p.amp_gain);
    set_param_atomic(kParamAmpBass, p.amp_bass);
    set_param_atomic(kParamAmpMid, p.amp_mid);
    set_param_atomic(kParamAmpTreble, p.amp_treble);
    set_param_atomic(kParamAmpTight, p.amp_tight);
    set_param_atomic(kParamAmpPresence, p.amp_presence);
    set_param_atomic(kParamAmpMasterDb, p.amp_master_db);
    set_param_atomic(kParamAmpModel, static_cast<double>(amp_idx));

    set_param_atomic(kParamCabEnable, p.cab_enable ? 1.0 : 0.0);
    set_param_atomic(kParamCabBlend, p.cab_blend);
    set_param_atomic(kParamCabLowCutHz, p.cab_low_cut_hz);
    set_param_atomic(kParamCabHiCutHz, p.cab_hi_cut_hz);
    set_param_atomic(kParamCabRoom, p.cab_room_pct);
    set_param_atomic(kParamCabPhaseB, p.cab_phase_b ? 1.0 : 0.0);
    set_param_atomic(kParamCabAIr, static_cast<double>(cab_a_idx));
    set_param_atomic(kParamCabBIr, static_cast<double>(cab_b_idx));
    set_param_atomic(kParamCabAlign, 1.0);

    set_param_atomic(kParamEqEnable, p.eq_enable ? 1.0 : 0.0);
    set_param_atomic(kParamEqPostFx, p.eq_post_fx ? 1.0 : 0.0);
    set_param_atomic(kParamEqChugMode, p.eq_chug_pct);
    for (size_t b = 0; b < 6; ++b) {
      set_param_atomic(kParamEqBand0 + static_cast<clap_id>(b), p.eq_bands[b]);
    }

    set_param_atomic(kParamDelayEnable, p.delay_enable ? 1.0 : 0.0);
    set_param_atomic(kParamDelayMix, p.delay_mix);
    set_param_atomic(kParamDelayTimeMs, p.delay_time_ms);
    set_param_atomic(kParamDelayFeedback, p.delay_feedback);
    set_param_atomic(kParamDelaySync, static_cast<double>(p.delay_sync));
    set_param_atomic(kParamDelayPingPong, p.delay_ping_pong ? 1.0 : 0.0);
    set_param_atomic(kParamDelayMode, static_cast<double>(p.delay_mode));
    set_param_atomic(kParamDelayMod, p.delay_mod);
    set_param_atomic(kParamDelayLowCutHz, p.delay_low_cut_hz);
    set_param_atomic(kParamDelayHiCutHz, p.delay_hi_cut_hz);

    set_param_atomic(kParamReverbEnable, p.reverb_enable ? 1.0 : 0.0);
    set_param_atomic(kParamReverbMix, p.reverb_mix);
    set_param_atomic(kParamReverbSize, p.reverb_size);
    set_param_atomic(kParamReverbDecaySec, p.reverb_decay_s);
    set_param_atomic(kParamReverbPreDelayMs, p.reverb_pre_delay_ms);
    set_param_atomic(kParamReverbDamp, p.reverb_damp);
    set_param_atomic(kParamReverbMode, static_cast<double>(p.reverb_mode));
    set_param_atomic(kParamReverbLowCutHz, p.reverb_low_cut_hz);
    set_param_atomic(kParamReverbHiCutHz, p.reverb_hi_cut_hz);
    set_param_atomic(kParamDualEnable, 0.0);
    set_param_atomic(kParamDualSplitMode, 0.0);
    set_param_atomic(kParamMixALevelDb, 0.0);
    set_param_atomic(kParamMixAPan, -100.0);
    set_param_atomic(kParamMixADelayMs, 0.0);
    set_param_atomic(kParamMixAPhase, 0.0);
    set_param_atomic(kParamMixAMute, 0.0);
    set_param_atomic(kParamMixASolo, 0.0);
    set_param_atomic(kParamMixBLevelDb, 0.0);
    set_param_atomic(kParamMixBPan, 100.0);
    set_param_atomic(kParamMixBDelayMs, 0.0);
    set_param_atomic(kParamMixBPhase, 0.0);
    set_param_atomic(kParamMixBMute, 0.0);
    set_param_atomic(kParamMixBSolo, 0.0);
    set_param_atomic(kParamMixFaderLink, 0.0);
    set_param_atomic(kParamMixMonoCheck, 0.0);
    set_param_atomic(kParamMixBlend, 50.0);

    {
      std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
      reset_chain_b_to_single_locked();
      reset_ab_state_locked();
      active_preset_id_ = std::string("factory:") + p.load_key;
      active_preset_name_ = p.name;
      switch (p.category) {
        case assets::AssetCategory::kDist:
          active_preset_folder_ = "Distortion";
          active_preset_tag_ = "high";
          break;
        case assets::AssetCategory::kCrunch:
          active_preset_folder_ = "Crunch";
          active_preset_tag_ = "amber";
          break;
        case assets::AssetCategory::kLead:
          active_preset_folder_ = "Lead";
          active_preset_tag_ = "lead";
          break;
        case assets::AssetCategory::kSpecial:
          active_preset_folder_ = "Special";
          active_preset_tag_ = "special";
          break;
        case assets::AssetCategory::kClean:
        default:
          active_preset_folder_ = "Clean";
          active_preset_tag_ = "emerald";
          break;
      }
      all_fx_temp_bypass_ = false;
      drive_preset_id_ = p.drive_preset_id;
      cab_preset_id_ = p.cab_preset_id;
      delay_preset_id_ = p.delay_preset_id;
      reverb_preset_id_ = p.reverb_preset_id;

      comp_nam_path_.clear();
      drive_nam_path_.clear();
      nam_model_path_.clear();
      amp_is_full_rig_ = false;
      cab_auto_bypassed_for_full_rig_.store(false, std::memory_order_relaxed);
      cab_a_ir_path_.clear();
      cab_b_ir_path_.clear();
      reverb_ir_path_.clear();
      slot_custom_path_by_uid_.clear();
      slot_custom_label_by_uid_.clear();
      slot_b_custom_label_by_uid_.clear();
      ext_path_active_mask_.store(0, std::memory_order_release);
      asset_dirty_mask_.store(0, std::memory_order_release);

      dsp_.clear_comp_nam();
      dsp_.clear_drive_nam();
      dsp_.clear_reverb_ir();
      for (size_t i = 0; i < dsp::kMaxFxSlots; ++i) {
        dsp_.clear_fuzz_nam(i);
        dsp_.clear_fuzz_embedded(i);
        dsp_.clear_nam_pedal(i);
        if (auto* ef = dsp_.modular_chain().ext_fx_slot(i)) {
          ef->clear_backend();
        }
        extfx_meta_[i] = extfx::ExternalSlotMeta{};
        if (auto* efb = dsp_.modular_chain_b().ext_fx_slot(i)) {
          efb->clear_backend();
        }
        extfx_meta_b_[i] = extfx::ExternalSlotMeta{};
      }
      close_all_extfx_windows_locked();
      sync_drive_embedded_locked();
      if (dsp_.load_nam_embedded(static_cast<size_t>(amp_idx))) {
        loaded_amp_idx_ = static_cast<size_t>(amp_idx);
      }
      if (dsp_.load_cab_a_embedded(static_cast<size_t>(cab_a_idx))) {
        loaded_cab_a_idx_ = static_cast<size_t>(cab_a_idx);
      }
      if (dsp_.load_cab_b_embedded(static_cast<size_t>(cab_b_idx))) {
        loaded_cab_b_idx_ = static_cast<size_t>(cab_b_idx);
      }
      sync_preset_indices_locked();
      refresh_missing_asset_paths_locked();
      eq_listening_notch_ = -1;
      for (size_t i = 0; i < dsp::kMaxFxSlots; ++i) {
        dsp_.modular_chain().set_eq_listening_notch(i, -1);
      }
      dsp::ModularChainSnapshot special_chain{};
      if (assets::build_special_preset_chain(preset_idx, special_chain)) {
        chain_snap_ = special_chain;
        for (uint8_t si = 0; si < chain_snap_.count; ++si) {
          const auto& cs = chain_snap_.slots[si];
          if (cs.type == dsp::ModuleType::kDrive && cs.mode >= 5 && cs.mode <= 8) {
            dsp_.load_drive_embedded(static_cast<size_t>(cs.mode - 5), cs.inst_idx);
          } else if (cs.type == dsp::ModuleType::kFuzz && cs.mode >= 4 && cs.mode <= 6) {
            dsp_.load_fuzz_embedded(static_cast<size_t>(cs.mode - 4), cs.inst_idx);
          }
        }
      } else {
        chain_snap_ = build_canonical_chain_from_params_locked(p.eq_chug_pct > 0.5);
      }
      dsp_.publish_chain_plan(chain_snap_);
    }
    preset_dirty_.store(false, std::memory_order_relaxed);

    pending_snap_.store(true, std::memory_order_release);
    first_block_.store(true, std::memory_order_release);
    if (!active_.load(std::memory_order_acquire)) {
      dsp_.pull_published_plan_no_xfade();
      dsp_.commit_pending_assets();
      sync_all_params_to_dsp(true);
      dsp_.reset();
      pending_snap_.store(false, std::memory_order_release);
    }
    if (host_params_ && host_params_->rescan) {
      host_params_->rescan(host_, CLAP_PARAM_RESCAN_VALUES);
    }
    if (host_preset_load_ && host_preset_load_->loaded) {
      host_preset_load_->loaded(host_, CLAP_PRESET_DISCOVERY_LOCATION_PLUGIN, nullptr, p.load_key);
    }
    return true;
  }

  void process_event(const clap_event_header_t* hdr, bool snap_if_first_sample) noexcept {
    if (!hdr) {
      return;
    }
    if (hdr->space_id == CLAP_CORE_EVENT_SPACE_ID && hdr->type == CLAP_EVENT_PARAM_VALUE) {
      const auto* ev = reinterpret_cast<const clap_event_param_value_t*>(hdr);
      apply_param_value(ev->param_id, ev->value);
      if (snap_if_first_sample && hdr->time == 0) {
        dsp_.snap_targets();
      }
    } else if (hdr->space_id == CLAP_CORE_EVENT_SPACE_ID && hdr->type == CLAP_EVENT_NOTE_ON) {
      const auto* ev = reinterpret_cast<const clap_event_note_t*>(hdr);
      const uint8_t vel = static_cast<uint8_t>(std::clamp(static_cast<int>(std::lround(ev->velocity * 127.0)), 1, 127));
      const uint8_t ch = static_cast<uint8_t>(std::clamp<int>(ev->channel, 0, 15));
      if (ev->key >= 0 && ev->key <= 127) {
        midi_map_.push_midi_bytes(static_cast<uint8_t>(0x90u | ch),
                                  static_cast<uint8_t>(ev->key), vel);
        if (host_ && host_->request_callback &&
            !midi_cb_pending_.exchange(true, std::memory_order_acq_rel)) {
          host_->request_callback(host_);
        }
      }
    } else if (hdr->space_id == CLAP_CORE_EVENT_SPACE_ID && hdr->type == CLAP_EVENT_NOTE_OFF) {
      const auto* ev = reinterpret_cast<const clap_event_note_t*>(hdr);
      const uint8_t ch = static_cast<uint8_t>(std::clamp<int>(ev->channel, 0, 15));
      if (ev->key >= 0 && ev->key <= 127) {
        midi_map_.push_midi_bytes(static_cast<uint8_t>(0x80u | ch),
                                  static_cast<uint8_t>(ev->key), 0u);
      }
    } else if (hdr->space_id == CLAP_CORE_EVENT_SPACE_ID && hdr->type == CLAP_EVENT_MIDI) {
      const auto* ev = reinterpret_cast<const clap_event_midi_t*>(hdr);
      midi_map_.push_midi_bytes(ev->data[0], ev->data[1], ev->data[2]);
      if (host_ && host_->request_callback &&
          !midi_cb_pending_.exchange(true, std::memory_order_acq_rel)) {
        host_->request_callback(host_);
      }
    }
  }

  // ---------------------------------------------------------------------------
  // clap_plugin callbacks
  // ---------------------------------------------------------------------------
  static bool CLAP_ABI clap_init(const clap_plugin_t* plugin) {
    auto* self = from(plugin);
    if (!self) {
      return false;
    }
    if (self->host_ && self->host_->get_extension) {
      self->host_params_ = static_cast<const clap_host_params_t*>(
          self->host_->get_extension(self->host_, CLAP_EXT_PARAMS));
      self->host_preset_load_ = static_cast<const clap_host_preset_load_t*>(
          self->host_->get_extension(self->host_, CLAP_EXT_PRESET_LOAD));
      if (!self->host_preset_load_) {
        self->host_preset_load_ = static_cast<const clap_host_preset_load_t*>(
            self->host_->get_extension(self->host_, CLAP_EXT_PRESET_LOAD_COMPAT));
      }
      self->host_gui_ = static_cast<const clap_host_gui_t*>(
          self->host_->get_extension(self->host_, CLAP_EXT_GUI));
      self->host_latency_ = static_cast<const clap_host_latency_t*>(
          self->host_->get_extension(self->host_, CLAP_EXT_LATENCY));
    }
    return true;
  }

  static void CLAP_ABI clap_destroy(const clap_plugin_t* plugin) {
    auto* self = from(plugin);
    if (self) {
      self->shutdown_t3k_workers();
      {
        std::lock_guard<std::recursive_mutex> lk(self->asset_mutex_);
        self->close_all_extfx_windows_locked();
      }
      if (self->ui_zoom_prefs_dirty_) {
        self->save_ui_prefs();
        self->ui_zoom_prefs_dirty_ = false;
      }
      self->set_cpu_profile_enabled(false);
      if (self->gui_view_) {
        self->gui_view_->destroy();
        self->gui_view_.reset();
      }
      delete self;
    }
  }

  static bool CLAP_ABI clap_activate(const clap_plugin_t* plugin,
                                     double sample_rate,
                                     uint32_t /*min_frames_count*/,
                                     uint32_t max_frames_count) {
    auto* self = from(plugin);
    if (!self || !(sample_rate > 0.0) || !std::isfinite(sample_rate)) {
      return false;
    }
    self->sample_rate_ = sample_rate;
    self->sync_pending_embedded_assets(false);
    self->dsp_.prepare(sample_rate, std::max<uint32_t>(64u, max_frames_count));
    self->looper_.prepare(sample_rate, 60.0f);
    self->looper_.set_bpm(self->dsp_.metronome().bpm());
    self->looper_.set_time_sig(self->dsp_.metronome().time_sig_num(),
                               self->dsp_.metronome().time_sig_den());
    self->dsp_.set_looper(&self->looper_);
    {
      std::lock_guard<std::recursive_mutex> lk(self->asset_mutex_);
      if (self->chain_b_initialized_) {
        self->dsp_.pull_published_plan_b_no_xfade();
      }
    }
    self->sync_all_params_to_dsp(true);
    {
      const uint32_t lat = self->dsp_.latency_samples();
      const uint32_t prev_lat = self->last_reported_latency_.exchange(lat, std::memory_order_acq_rel);
      const bool had_prev = self->has_reported_latency_;
      self->has_reported_latency_ = true;
      self->pending_latency_restart_.store(false, std::memory_order_release);
      if (had_prev && lat != prev_lat && self->host_latency_ && self->host_latency_->changed) {
        self->host_latency_->changed(self->host_);
      }
    }
    self->pending_snap_.store(false, std::memory_order_release);
    self->first_block_.store(true, std::memory_order_release);
    self->active_.store(true, std::memory_order_release);
    return true;
  }

  static void CLAP_ABI clap_deactivate(const clap_plugin_t* plugin) {
    if (auto* self = from(plugin)) {
      self->active_.store(false, std::memory_order_release);
      self->processing_.store(false, std::memory_order_release);
      self->dsp_cpu_pct_.store(0.0f, std::memory_order_relaxed);
      self->last_audio_process_ms_.store(0, std::memory_order_relaxed);
      self->dsp_.reset_cpu_stats();
    }
  }

  static bool CLAP_ABI clap_start_processing(const clap_plugin_t* plugin) {
    if (auto* self = from(plugin)) {
      self->processing_.store(true, std::memory_order_release);
      return true;
    }
    return false;
  }

  static void CLAP_ABI clap_stop_processing(const clap_plugin_t* plugin) {
    if (auto* self = from(plugin)) {
      self->processing_.store(false, std::memory_order_release);
      self->dsp_cpu_pct_.store(0.0f, std::memory_order_relaxed);
      self->last_audio_process_ms_.store(0, std::memory_order_relaxed);
      self->dsp_.reset_cpu_stats();
    }
  }

  static void CLAP_ABI clap_reset(const clap_plugin_t* plugin) {
    if (auto* self = from(plugin)) {
      self->dsp_.promote_pending_rt_instant();
      self->sync_all_params_to_dsp(true);
      self->dsp_.reset();
      self->pending_snap_.store(false, std::memory_order_release);
      self->first_block_.store(true, std::memory_order_release);
    }
  }

  static clap_process_status CLAP_ABI clap_process(const clap_plugin_t* plugin,
                                                   const clap_process_t* process) {
    auto* self = from(plugin);
    if (!self || !process) {
      return CLAP_PROCESS_ERROR;
    }

    self->drain_ui_events(process->out_events);

    if (process->transport && (process->transport->flags & CLAP_TRANSPORT_HAS_TEMPO) &&
        process->transport->tempo > 0.0) {
      self->last_host_bpm_.store(process->transport->tempo, std::memory_order_relaxed);
      if (self->tempo_follow_host_.load(std::memory_order_relaxed)) {
        const float hbpm = static_cast<float>(std::clamp(process->transport->tempo, 30.0, 300.0));
        self->dsp_.set_host_bpm(static_cast<double>(hbpm));
        self->dsp_.metronome().set_bpm(hbpm);
        self->looper_.set_bpm(hbpm);
      }
    }
    if (process->transport && (process->transport->flags & CLAP_TRANSPORT_HAS_TIME_SIGNATURE) &&
        process->transport->tsig_num > 0 && process->transport->tsig_denom > 0) {
      const int hnum = static_cast<int>(process->transport->tsig_num);
      const int hden = static_cast<int>(process->transport->tsig_denom);
      self->last_host_ts_num_.store(hnum, std::memory_order_relaxed);
      self->last_host_ts_den_.store(hden, std::memory_order_relaxed);
      if (self->tempo_follow_host_.load(std::memory_order_relaxed)) {
        self->dsp_.metronome().set_time_sig(hnum, hden);
        self->looper_.set_time_sig(hnum, hden);
      }
    }

    const uint32_t nframes = process->frames_count;
    self->last_block_frames_.store(nframes, std::memory_order_relaxed);
    const uint32_t num_events =
        process->in_events ? process->in_events->size(process->in_events) : 0;
    uint32_t ev_index = 0;

    if (nframes == 0 || process->audio_inputs_count == 0 || process->audio_outputs_count == 0) {
      while (ev_index < num_events) {
        self->process_event(process->in_events->get(process->in_events, ev_index++), false);
      }
      return CLAP_PROCESS_CONTINUE;
    }

    const clap_audio_buffer_t& in_buf = process->audio_inputs[0];
    clap_audio_buffer_t& out_buf = process->audio_outputs[0];

    if (in_buf.channel_count == 0 || out_buf.channel_count == 0 || !in_buf.data32 ||
        !out_buf.data32 || !in_buf.data32[0] || !out_buf.data32[0]) {
      while (ev_index < num_events) {
        self->process_event(process->in_events->get(process->in_events, ev_index++), false);
      }
      return CLAP_PROCESS_CONTINUE;
    }

    const float* in_l_base = in_buf.data32[0];
    const float* in_r_base =
        (in_buf.channel_count >= 2 && in_buf.data32[1]) ? in_buf.data32[1] : in_buf.data32[0];
    float* out_l_base = out_buf.data32[0];
    const bool has_out_r = (out_buf.channel_count >= 2 && out_buf.data32[1] != nullptr);

    const auto cpu_t0 = std::chrono::steady_clock::now();

    const bool snap_from_state = self->pending_snap_.exchange(false, std::memory_order_acq_rel);
    if (snap_from_state) {
      if (self->looper_.is_running_rt()) {
        // Seamless live preset switch while Looper is running: avoid heavy audio-thread
        // buffer memset (dsp_.reset) and let ModularChain crossfade the new rig glitch-free.
        self->sync_all_params_to_dsp(false);
      } else {
        self->dsp_.promote_pending_rt_instant();
        self->sync_all_params_to_dsp(true);
        self->dsp_.reset();
      }
    } else {
      self->sync_all_params_to_dsp(false);
    }
    const bool snap_initial = self->first_block_.exchange(false, std::memory_order_acq_rel);

    uint32_t frame = 0;
    while (frame < nframes) {
      while (ev_index < num_events) {
        const clap_event_header_t* hdr = process->in_events->get(process->in_events, ev_index);
        if (!hdr || hdr->time > frame) {
          break;
        }
        self->process_event(hdr, snap_initial);
        ++ev_index;
      }

      uint32_t next_frame = nframes;
      if (ev_index < num_events) {
        const clap_event_header_t* next_hdr = process->in_events->get(process->in_events, ev_index);
        if (next_hdr && next_hdr->time < next_frame) {
          next_frame = next_hdr->time;
        }
      }

      if (next_frame > frame) {
        uint32_t seg = next_frame - frame;
        if (has_out_r) {
          self->dsp_.process(in_l_base + frame, in_r_base + frame, out_l_base + frame,
                             out_buf.data32[1] + frame, seg);
        } else {
          uint32_t pos = frame;
          while (pos < next_frame) {
            const uint32_t sub =
                std::min<uint32_t>(dsp::DspChain::kChunkSize, next_frame - pos);
            self->dsp_.process(in_l_base + pos, in_r_base + pos, out_l_base + pos,
                               self->mono_scratch_r_.data(), sub);
            pos += sub;
          }
        }
        frame = next_frame;
      }
    }

    while (ev_index < num_events) {
      self->process_event(process->in_events->get(process->in_events, ev_index++), false);
    }

    const auto cpu_t1 = std::chrono::steady_clock::now();
    const int64_t now_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(cpu_t1.time_since_epoch()).count();
    self->last_audio_process_ms_.store(now_ms, std::memory_order_relaxed);
    const double sr_hz = std::max(8000.0, self->sample_rate_);
    const double block_sec = static_cast<double>(nframes) / sr_hz;
    const double elapsed_sec = std::chrono::duration<double>(cpu_t1 - cpu_t0).count();
    if (block_sec > 0.0 && std::isfinite(elapsed_sec) && elapsed_sec >= 0.0) {
      const float instant_pct =
          static_cast<float>(std::clamp((elapsed_sec / block_sec) * 100.0, 0.0, 999.0));
      // Calm time-constant EMA (~0.85s) so readout stays smooth at 32-sample buffers
      const float alpha = static_cast<float>(std::clamp(block_sec / (0.85 + block_sec), 0.005, 0.35));
      const float prev = self->dsp_cpu_pct_.load(std::memory_order_relaxed);
      const float smoothed = prev + alpha * (instant_pct - prev);
      self->dsp_cpu_pct_.store(smoothed, std::memory_order_relaxed);
    }

    return CLAP_PROCESS_CONTINUE;
  }

  static const void* CLAP_ABI clap_get_extension(const clap_plugin_t* /*plugin*/, const char* id) {
    if (!id) {
      return nullptr;
    }
    if (std::strcmp(id, CLAP_EXT_AUDIO_PORTS) == 0) {
      return &kAudioPortsExt;
    }
    if (std::strcmp(id, CLAP_EXT_NOTE_PORTS) == 0) {
      return &kNotePortsExt;
    }
    if (std::strcmp(id, CLAP_EXT_PARAMS) == 0) {
      return &kParamsExt;
    }
    if (std::strcmp(id, CLAP_EXT_STATE) == 0) {
      return &kStateExt;
    }
    if (std::strcmp(id, CLAP_EXT_LATENCY) == 0) {
      return &kLatencyExt;
    }
    if (std::strcmp(id, CLAP_EXT_PRESET_LOAD) == 0 ||
        std::strcmp(id, CLAP_EXT_PRESET_LOAD_COMPAT) == 0) {
      return &kPresetLoadExt;
    }
    if (std::strcmp(id, CLAP_EXT_GUI) == 0) {
      return &kGuiExt;
    }
    if (std::strcmp(id, CLAP_EXT_RENDER) == 0) {
      return &kRenderExt;
    }
    return nullptr;
  }

  static void CLAP_ABI clap_on_main_thread(const clap_plugin_t* plugin) {
    if (auto* self = from(plugin)) {
      self->sync_pending_embedded_assets(false);
      self->drain_pending_clap_scene();
      self->drain_midi_events_main_thread();
      self->drain_pending_community_apply_main_thread();
    }
  }

  static bool CLAP_ABI render_has_hard_realtime_requirement(const clap_plugin_t* /*plugin*/) {
    return false;
  }

  static bool CLAP_ABI render_set(const clap_plugin_t* plugin, clap_plugin_render_mode mode) {
    if (auto* self = from(plugin)) {
      self->dsp_.set_offline_render(mode == CLAP_RENDER_OFFLINE);
    }
    return true;
  }

  static inline constexpr clap_plugin_render_t kRenderExt = {
      &RtAmpPlugin::render_has_hard_realtime_requirement,
      &RtAmpPlugin::render_set,
  };

  // ---------------------------------------------------------------------------
  // CLAP_EXT_AUDIO_PORTS
  // ---------------------------------------------------------------------------
  static uint32_t CLAP_ABI ports_count(const clap_plugin_t* /*plugin*/, bool /*is_input*/) {
    return 1;
  }

  static bool CLAP_ABI ports_get(const clap_plugin_t* /*plugin*/,
                                 uint32_t index,
                                 bool is_input,
                                 clap_audio_port_info_t* info) {
    if (!info || index != 0) {
      return false;
    }
    std::memset(info, 0, sizeof(*info));
    info->id = 0;
    std::snprintf(info->name, sizeof(info->name), "%s", is_input ? "Input" : "Output");
    info->flags = CLAP_AUDIO_PORT_IS_MAIN;
    info->channel_count = 2;
    info->port_type = CLAP_PORT_STEREO;
    info->in_place_pair = 0;
    return true;
  }

  // ---------------------------------------------------------------------------
  // CLAP_EXT_NOTE_PORTS (MIDI Input for DAW preset/pedal mapping)
  // ---------------------------------------------------------------------------
  static uint32_t CLAP_ABI note_ports_count(const clap_plugin_t* /*plugin*/, bool is_input) {
    return is_input ? 1u : 0u;
  }

  static bool CLAP_ABI note_ports_get(const clap_plugin_t* /*plugin*/,
                                      uint32_t index,
                                      bool is_input,
                                      clap_note_port_info_t* info) {
    if (!info || !is_input || index != 0u) {
      return false;
    }
    std::memset(info, 0, sizeof(*info));
    info->id = 0;
    info->supported_dialects = CLAP_NOTE_DIALECT_MIDI | CLAP_NOTE_DIALECT_CLAP;
    info->preferred_dialect = CLAP_NOTE_DIALECT_MIDI;
    std::snprintf(info->name, sizeof(info->name), "%s", "MIDI In");
    return true;
  }

  // ---------------------------------------------------------------------------
  // CLAP_EXT_PARAMS
  // ---------------------------------------------------------------------------
  static uint32_t CLAP_ABI params_count(const clap_plugin_t* /*plugin*/) {
    return static_cast<uint32_t>(kParamCount);
  }

  static bool CLAP_ABI params_get_info(const clap_plugin_t* /*plugin*/,
                                        uint32_t param_index,
                                        clap_param_info_t* param_info) {
    if (!param_info || param_index >= kParamCount) {
      return false;
    }
    const ParamDesc& d = kParamDescs[param_index];
    std::memset(param_info, 0, sizeof(*param_info));
    param_info->id = d.id;
    param_info->flags = 0;
    if (d.is_automatable) {
      param_info->flags |= CLAP_PARAM_IS_AUTOMATABLE;
    }
    if (d.is_stepped) {
      param_info->flags |= CLAP_PARAM_IS_STEPPED;
    }
    if (d.is_bypass) {
      param_info->flags |= CLAP_PARAM_IS_BYPASS;
    }
    std::snprintf(param_info->name, sizeof(param_info->name), "%s", d.name);
    std::snprintf(param_info->module, sizeof(param_info->module), "%s", d.module);
    param_info->min_value = d.min_val;
    param_info->max_value = d.max_val;
    param_info->default_value = d.default_val;
    return true;
  }

  static bool CLAP_ABI params_get_value(const clap_plugin_t* plugin,
                                         clap_id param_id,
                                         double* out_value) {
    const auto* self = from(plugin);
    if (!self || !out_value) {
      return false;
    }
    const int idx = find_param_index(param_id);
    if (idx < 0) {
      return false;
    }
    *out_value = self->param_values_[static_cast<size_t>(idx)].load(std::memory_order_relaxed);
    return true;
  }

  static bool CLAP_ABI params_value_to_text(const clap_plugin_t* /*plugin*/,
                                             clap_id param_id,
                                             double value,
                                             char* out_buffer,
                                             uint32_t out_buffer_capacity) {
    if (!out_buffer || out_buffer_capacity == 0) {
      return false;
    }
    const int idx = find_param_index(param_id);
    if (idx < 0) {
      return false;
    }
    const ParamDesc& d = kParamDescs[static_cast<size_t>(idx)];
    const double v = clamp_param_value(d, value);

    switch (d.unit) {
      case ParamUnit::kBoolOnOff:
        std::snprintf(out_buffer, out_buffer_capacity, "%s", (v >= 0.5) ? "On" : "Off");
        return true;
      case ParamUnit::kDecibels:
        if (std::abs(v) < 0.005) {
          std::snprintf(out_buffer, out_buffer_capacity, "0.00 dB");
        } else {
          std::snprintf(out_buffer, out_buffer_capacity, "%+.2f dB", v);
        }
        return true;
      case ParamUnit::kPercent:
        std::snprintf(out_buffer, out_buffer_capacity, "%.1f %%", v);
        return true;
      case ParamUnit::kMilliseconds:
        if (d.max_val <= 20.0) {
          std::snprintf(out_buffer, out_buffer_capacity, "%.2f ms", v);
        } else {
          std::snprintf(out_buffer, out_buffer_capacity, "%.0f ms", v);
        }
        return true;
      case ParamUnit::kHertz:
        if (v >= 1000.0) {
          std::snprintf(out_buffer, out_buffer_capacity, "%.2f kHz", v * 0.001);
        } else {
          std::snprintf(out_buffer, out_buffer_capacity, "%.0f Hz", v);
        }
        return true;
      case ParamUnit::kSeconds:
        std::snprintf(out_buffer, out_buffer_capacity, "%.2f s", v);
        return true;
      case ParamUnit::kScalar10:
        std::snprintf(out_buffer, out_buffer_capacity, "%.2f", v);
        return true;
      case ParamUnit::kRateHz:
        std::snprintf(out_buffer, out_buffer_capacity, "%.2f Hz", v);
        return true;
      case ParamUnit::kSteppedInt:
        std::snprintf(out_buffer, out_buffer_capacity, "%.0f", std::floor(v + 0.5));
        return true;
      case ParamUnit::kSemitones: {
        const int st = static_cast<int>(std::lround(v));
        if (st == 0) {
          std::snprintf(out_buffer, out_buffer_capacity, "0 st");
        } else {
          std::snprintf(out_buffer, out_buffer_capacity, "%+d st", st);
        }
        return true;
      }
      case ParamUnit::kInputMode:
        std::snprintf(out_buffer, out_buffer_capacity, "%s", (v >= 0.5) ? "Stereo" : "Mono");
        return true;
      case ParamUnit::kGateResponse:
        std::snprintf(out_buffer, out_buffer_capacity, "%s", (v >= 0.5) ? "Tight" : "Natural");
        return true;
      case ParamUnit::kDriveAttack:
        std::snprintf(out_buffer, out_buffer_capacity, "%s",
                      drive_attack_label(static_cast<int>(std::floor(v + 0.5))));
        return true;
      case ParamUnit::kDriveMode:
        std::snprintf(out_buffer, out_buffer_capacity, "%s",
                      drive_mode_label(static_cast<int>(std::floor(v + 0.5))));
        return true;
      case ParamUnit::kCabPhase:
        std::snprintf(out_buffer, out_buffer_capacity, "%s", (v >= 0.5) ? "Invert" : "Normal");
        return true;
      case ParamUnit::kDelaySync:
        std::snprintf(out_buffer, out_buffer_capacity, "%s",
                      delay_sync_label(static_cast<int>(std::floor(v + 0.5))));
        return true;
      case ParamUnit::kDelayMode:
        std::snprintf(out_buffer, out_buffer_capacity, "%s",
                      delay_mode_label(static_cast<int>(std::floor(v + 0.5))));
        return true;
      case ParamUnit::kCompAttack:
        std::snprintf(out_buffer, out_buffer_capacity, "%s",
                      comp_attack_label(static_cast<int>(std::floor(v + 0.5))));
        return true;
      case ParamUnit::kCompModel:
        std::snprintf(out_buffer, out_buffer_capacity, "%s",
                      comp_model_label(static_cast<int>(std::floor(v + 0.5))));
        return true;
      case ParamUnit::kReverbMode:
        std::snprintf(out_buffer, out_buffer_capacity, "%s",
                      reverb_mode_label(static_cast<int>(std::floor(v + 0.5))));
        return true;
      case ParamUnit::kEqRoute:
        std::snprintf(out_buffer, out_buffer_capacity, "%s", (v >= 0.5) ? "Post FX" : "Pre FX");
        return true;
      case ParamUnit::kEqChugMode:
        if (v < 0.5) {
          std::snprintf(out_buffer, out_buffer_capacity, "Off");
        } else {
          std::snprintf(out_buffer, out_buffer_capacity, "%.0f%%",
                        std::round(std::clamp(v, 0.0, 100.0)));
        }
        return true;
      case ParamUnit::kAmpModel: {
        const size_t amp_i = static_cast<size_t>(std::clamp<long>(
            static_cast<long>(std::floor(v + 0.5)), 0,
            static_cast<long>(assets::factory_amp_count() - 1)));
        std::snprintf(out_buffer, out_buffer_capacity, "%s",
                      assets::factory_amp(amp_i).display_name);
        return true;
      }
      case ParamUnit::kCabIr: {
        const size_t ir_i = static_cast<size_t>(std::clamp<long>(
            static_cast<long>(std::floor(v + 0.5)), 0,
            static_cast<long>(assets::factory_ir_count() - 1)));
        std::snprintf(out_buffer, out_buffer_capacity, "%s",
                      assets::factory_ir(ir_i).display_name);
        return true;
      }
      case ParamUnit::kPan: {
        const int pct = static_cast<int>(std::lround(std::clamp(v, -100.0, 100.0)));
        if (pct == 0) {
          std::snprintf(out_buffer, out_buffer_capacity, "Center");
        } else if (pct < 0) {
          std::snprintf(out_buffer, out_buffer_capacity, "%d%% L", -pct);
        } else {
          std::snprintf(out_buffer, out_buffer_capacity, "%d%% R", pct);
        }
        return true;
      }
      case ParamUnit::kSplitMode: {
        static constexpr const char* kLabels[] = {"Mono -> A+B", "Stereo L/R", "A Only", "B Only"};
        const int idx_s = std::clamp(static_cast<int>(std::lround(v)), 0, 3);
        std::snprintf(out_buffer, out_buffer_capacity, "%s", kLabels[idx_s]);
        return true;
      }
    }
    return false;
  }

  static bool CLAP_ABI params_text_to_value(const clap_plugin_t* /*plugin*/,
                                             clap_id param_id,
                                             const char* param_value_text,
                                             double* out_value) {
    if (!param_value_text || !out_value) {
      return false;
    }
    const int idx = find_param_index(param_id);
    if (idx < 0) {
      return false;
    }
    const ParamDesc& d = kParamDescs[static_cast<size_t>(idx)];

    const char* p = param_value_text;
    while (*p && std::isspace(static_cast<unsigned char>(*p))) {
      ++p;
    }
    const char* end = p + std::strlen(p);
    while (end > p && std::isspace(static_cast<unsigned char>(*(end - 1)))) {
      --end;
    }
    const size_t len = static_cast<size_t>(end - p);
    if (len == 0) {
      return false;
    }

    auto try_parse_number = [&](double& parsed_out, const char*& tail_out) -> bool {
      std::string trimmed(p, len);
      char* num_end = nullptr;
      const double val = std::strtod(trimmed.c_str(), &num_end);
      if (num_end == trimmed.c_str() || !std::isfinite(val)) {
        return false;
      }
      const size_t consumed = static_cast<size_t>(num_end - trimmed.c_str());
      const char* tail = p + consumed;
      while (tail < end && std::isspace(static_cast<unsigned char>(*tail))) {
        ++tail;
      }
      parsed_out = val;
      tail_out = tail;
      return true;
    };

    switch (d.unit) {
      case ParamUnit::kBoolOnOff: {
        if (equals_ascii_icase(p, len, "on") || equals_ascii_icase(p, len, "true") ||
            equals_ascii_icase(p, len, "1")) {
          *out_value = 1.0;
          return true;
        }
        if (equals_ascii_icase(p, len, "off") || equals_ascii_icase(p, len, "false") ||
            equals_ascii_icase(p, len, "0")) {
          *out_value = 0.0;
          return true;
        }
        return false;
      }
      case ParamUnit::kGateResponse: {
        if (equals_ascii_icase(p, len, "natural") || equals_ascii_icase(p, len, "0")) {
          *out_value = 0.0;
          return true;
        }
        if (equals_ascii_icase(p, len, "tight") || equals_ascii_icase(p, len, "1")) {
          *out_value = 1.0;
          return true;
        }
        return false;
      }
      case ParamUnit::kDriveAttack: {
        for (int k = 0; k <= 5; ++k) {
          if (equals_ascii_icase(p, len, drive_attack_label(k))) {
            *out_value = static_cast<double>(k);
            return true;
          }
        }
        static constexpr const char* kShortNames[6] = {"djent", "tight", "808",
                                                        "punch", "warm",  "full"};
        for (int k = 0; k < 6; ++k) {
          if (equals_ascii_icase(p, len, kShortNames[k])) {
            *out_value = static_cast<double>(k);
            return true;
          }
        }
        double num = 0.0;
        const char* tail = nullptr;
        if (try_parse_number(num, tail) && tail == end) {
          *out_value = clamp_param_value(d, num);
          return true;
        }
        return false;
      }
      case ParamUnit::kDriveMode: {
        for (int k = 0; k <= 8; ++k) {
          if (equals_ascii_icase(p, len, drive_mode_label(k))) {
            *out_value = static_cast<double>(k);
            return true;
          }
        }
        if (equals_ascii_icase(p, len, "smooth")) { *out_value = 0.0; return true; }
        if (equals_ascii_icase(p, len, "bite")) { *out_value = 1.0; return true; }
        if (equals_ascii_icase(p, len, "open")) { *out_value = 2.0; return true; }
        double num = 0.0;
        const char* tail = nullptr;
        if (try_parse_number(num, tail) && tail == end) {
          *out_value = clamp_param_value(d, num);
          return true;
        }
        return false;
      }
      case ParamUnit::kCabPhase: {
        if (equals_ascii_icase(p, len, "normal") || equals_ascii_icase(p, len, "0")) {
          *out_value = 0.0;
          return true;
        }
        if (equals_ascii_icase(p, len, "invert") || equals_ascii_icase(p, len, "inverted") ||
            equals_ascii_icase(p, len, "1")) {
          *out_value = 1.0;
          return true;
        }
        return false;
      }
      case ParamUnit::kDelaySync: {
        for (int k = 0; k <= 14; ++k) {
          if (equals_ascii_icase(p, len, delay_sync_label(k))) {
            *out_value = static_cast<double>(k);
            return true;
          }
        }
        double num = 0.0;
        const char* tail = nullptr;
        if (try_parse_number(num, tail) && tail == end) {
          *out_value = clamp_param_value(d, num);
          return true;
        }
        return false;
      }
      case ParamUnit::kDelayMode: {
        for (int k = 0; k <= 4; ++k) {
          if (equals_ascii_icase(p, len, delay_mode_label(k))) {
            *out_value = static_cast<double>(k);
            return true;
          }
        }
        double num = 0.0;
        const char* tail = nullptr;
        if (try_parse_number(num, tail) && tail == end) {
          *out_value = clamp_param_value(d, num);
          return true;
        }
        return false;
      }
      case ParamUnit::kCompAttack: {
        for (int k = 0; k <= 2; ++k) {
          if (equals_ascii_icase(p, len, comp_attack_label(k))) {
            *out_value = static_cast<double>(k);
            return true;
          }
        }
        double num = 0.0;
        const char* tail = nullptr;
        if (try_parse_number(num, tail) && tail == end) {
          *out_value = clamp_param_value(d, num);
          return true;
        }
        return false;
      }
      case ParamUnit::kCompModel: {
        for (int k = 0; k <= 3; ++k) {
          if (equals_ascii_icase(p, len, comp_model_label(k))) {
            *out_value = static_cast<double>(k);
            return true;
          }
        }
        double num = 0.0;
        const char* tail = nullptr;
        if (try_parse_number(num, tail) && tail == end) {
          *out_value = clamp_param_value(d, num);
          return true;
        }
        return false;
      }
      case ParamUnit::kReverbMode: {
        for (int k = 0; k <= 7; ++k) {
          if (equals_ascii_icase(p, len, reverb_mode_label(k))) {
            *out_value = static_cast<double>(k);
            return true;
          }
        }
        double num = 0.0;
        const char* tail = nullptr;
        if (try_parse_number(num, tail) && tail == end) {
          *out_value = clamp_param_value(d, num);
          return true;
        }
        return false;
      }
      case ParamUnit::kEqRoute: {
        if (equals_ascii_icase(p, len, "pre fx") || equals_ascii_icase(p, len, "pre") ||
            equals_ascii_icase(p, len, "0")) {
          *out_value = 0.0;
          return true;
        }
        if (equals_ascii_icase(p, len, "post fx") || equals_ascii_icase(p, len, "post") ||
            equals_ascii_icase(p, len, "1")) {
          *out_value = 1.0;
          return true;
        }
        return false;
      }
      case ParamUnit::kEqChugMode: {
        if (equals_ascii_icase(p, len, "off")) {
          *out_value = 0.0;
          return true;
        }
        if (equals_ascii_icase(p, len, "soft")) {
          *out_value = 30.0;
          return true;
        }
        if (equals_ascii_icase(p, len, "tight")) {
          *out_value = 60.0;
          return true;
        }
        double num = 0.0;
        const char* tail = nullptr;
        if (try_parse_number(num, tail)) {
          while (tail < end && (*tail == ' ' || *tail == '%')) ++tail;
          if (tail == end) {
            *out_value = clamp_param_value(d, num);
            return true;
          }
        }
        return false;
      }
      case ParamUnit::kAmpModel: {
        std::string trimmed(p, len);
        const int found = assets::find_factory_amp_by_text(trimmed.c_str());
        if (found >= 0) {
          *out_value = static_cast<double>(found);
          return true;
        }
        return false;
      }
      case ParamUnit::kCabIr: {
        std::string trimmed(p, len);
        const int found = assets::find_factory_ir_by_text(trimmed.c_str());
        if (found >= 0) {
          *out_value = static_cast<double>(found);
          return true;
        }
        return false;
      }
      case ParamUnit::kDecibels:
      case ParamUnit::kPercent:
      case ParamUnit::kMilliseconds:
      case ParamUnit::kHertz:
      case ParamUnit::kSeconds:
      case ParamUnit::kScalar10:
      case ParamUnit::kRateHz:
      case ParamUnit::kSteppedInt: {
        double num = 0.0;
        const char* tail = nullptr;
        if (!try_parse_number(num, tail)) {
          return false;
        }
        const size_t tail_len = static_cast<size_t>(end - tail);
        if (tail_len > 0) {
          if (d.unit == ParamUnit::kDecibels && equals_ascii_icase(tail, tail_len, "db")) {
            // ok
          } else if (d.unit == ParamUnit::kPercent && equals_ascii_icase(tail, tail_len, "%")) {
            // ok
          } else if (d.unit == ParamUnit::kMilliseconds &&
                     equals_ascii_icase(tail, tail_len, "ms")) {
            // ok
          } else if (d.unit == ParamUnit::kSeconds && equals_ascii_icase(tail, tail_len, "s")) {
            // ok
          } else if ((d.unit == ParamUnit::kHertz || d.unit == ParamUnit::kRateHz) &&
                     equals_ascii_icase(tail, tail_len, "hz")) {
            // ok
          } else if (d.unit == ParamUnit::kHertz && equals_ascii_icase(tail, tail_len, "khz")) {
            num *= 1000.0;
          } else {
            return false;
          }
        }
        *out_value = clamp_param_value(d, num);
        return true;
      }
      case ParamUnit::kSemitones: {
        double num = 0.0;
        const char* tail = nullptr;
        if (!try_parse_number(num, tail)) {
          return false;
        }
        const size_t tail_len = static_cast<size_t>(end - tail);
        if (tail_len > 0 && !equals_ascii_icase(tail, tail_len, "st")) {
          return false;
        }
        *out_value = clamp_param_value(d, num);
        return true;
      }
      case ParamUnit::kInputMode: {
        if (equals_ascii_icase(p, len, "mono") || equals_ascii_icase(p, len, "0")) {
          *out_value = 0.0;
          return true;
        }
        if (equals_ascii_icase(p, len, "stereo") || equals_ascii_icase(p, len, "1")) {
          *out_value = 1.0;
          return true;
        }
        return false;
      }
      case ParamUnit::kPan: {
        if (equals_ascii_icase(p, len, "c") || equals_ascii_icase(p, len, "center")) {
          *out_value = 0.0;
          return true;
        }
        double num = 0.0;
        const char* tail = nullptr;
        if (!try_parse_number(num, tail)) {
          return false;
        }
        const size_t tail_len = static_cast<size_t>(end - tail);
        if (tail_len > 0) {
          if (equals_ascii_icase(tail, tail_len, "l") || equals_ascii_icase(tail, tail_len, "% l") ||
              equals_ascii_icase(tail, tail_len, "%l")) {
            num = -std::abs(num);
          } else if (equals_ascii_icase(tail, tail_len, "r") || equals_ascii_icase(tail, tail_len, "% r") ||
                     equals_ascii_icase(tail, tail_len, "%r")) {
            num = std::abs(num);
          } else if (!equals_ascii_icase(tail, tail_len, "%")) {
            return false;
          }
        }
        *out_value = clamp_param_value(d, num);
        return true;
      }
      case ParamUnit::kSplitMode: {
        if (equals_ascii_icase(p, len, "mono -> a+b") || equals_ascii_icase(p, len, "a+b") ||
            equals_ascii_icase(p, len, "0")) {
          *out_value = 0.0;
          return true;
        }
        if (equals_ascii_icase(p, len, "stereo l/r") || equals_ascii_icase(p, len, "l/r") ||
            equals_ascii_icase(p, len, "1")) {
          *out_value = 1.0;
          return true;
        }
        if (equals_ascii_icase(p, len, "a only") || equals_ascii_icase(p, len, "a") ||
            equals_ascii_icase(p, len, "2")) {
          *out_value = 2.0;
          return true;
        }
        if (equals_ascii_icase(p, len, "b only") || equals_ascii_icase(p, len, "b") ||
            equals_ascii_icase(p, len, "3")) {
          *out_value = 3.0;
          return true;
        }
        return false;
      }
    }
    return false;
  }

  static void CLAP_ABI params_flush(const clap_plugin_t* plugin,
                                     const clap_input_events_t* in,
                                     const clap_output_events_t* out) {
    auto* self = from(plugin);
    if (!self) {
      return;
    }
    self->drain_ui_events(out);
    if (in) {
      const uint32_t count = in->size(in);
      for (uint32_t i = 0; i < count; ++i) {
        self->process_event(in->get(in, i), false);
      }
    }
    if (!self->active_.load(std::memory_order_acquire)) {
      const int pending_scene = self->pending_clap_scene_.exchange(-1, std::memory_order_acq_rel);
      if (pending_scene >= 0 && pending_scene < ui::kNumScenes) {
        std::lock_guard<std::recursive_mutex> lk(self->asset_mutex_);
        self->apply_scene_selection_locked(pending_scene);
      }
      self->sync_pending_embedded_assets(true);
      self->sync_all_params_to_dsp(true);
    }
  }

  // ---------------------------------------------------------------------------
  // Modular Chain Helpers & State Serialization v4 / schema_version 2
  // ---------------------------------------------------------------------------
  static int rail_gap_to_array_index_in_locked(const dsp::ModularChainSnapshot& snap,
                                               int rail_gap,
                                               bool only_chain_local = false) noexcept {
    int local_start = 0;
    int local_end = static_cast<int>(snap.count);
    if (only_chain_local) {
      for (uint8_t i = 0; i < snap.count; ++i) {
        if (!dsp::is_core_module(snap.slots[i].type) && snap.slots[i].shared_bus == 1u) {
          local_start = static_cast<int>(i) + 1;
        } else if (!dsp::is_core_module(snap.slots[i].type) && snap.slots[i].shared_bus == 2u) {
          local_end = std::min(local_end, static_cast<int>(i));
        }
      }
    }
    if (rail_gap <= 0) return local_start;
    const bool core_joined = snap.is_core_pair_joined();
    int g = 0;
    for (int i = local_start; i < local_end; ++i) {
      if (g == rail_gap) return i;
      if (core_joined &&
          snap.slots[static_cast<size_t>(i)].type == dsp::ModuleType::kAmp &&
          i + 1 < local_end &&
          snap.slots[static_cast<size_t>(i + 1)].type == dsp::ModuleType::kCab) {
        ++i;  // [Amp | Cab] spans one visual rail item
      }
      ++g;
    }
    return local_end;
  }

  int rail_gap_to_array_index_locked(int rail_gap) const noexcept {
    return rail_gap_to_array_index_in_locked(chain_snap_, rail_gap);
  }

  static void insert_chain_slot_in_locked(dsp::ModularChainSnapshot& snap,
                                          const dsp::ChainSlotState& s, int arr_pos,
                                          bool allow_core_split = false) noexcept {
    if (snap.count >= dsp::kMaxChainItems) return;
    int clamped = std::clamp(arr_pos, 0, static_cast<int>(snap.count));
    const int amp_i = snap.find_first_index(dsp::ModuleType::kAmp);
    const int cab_i = snap.find_first_index(dsp::ModuleType::kCab);
    if (!allow_core_split && amp_i >= 0 && cab_i == amp_i + 1 && clamped == cab_i) {
      clamped = cab_i + 1;  // Keep [Amp | Cab] intact unless explicitly split
    }
    for (int i = static_cast<int>(snap.count); i > clamped; --i) {
      snap.slots[static_cast<size_t>(i)] = snap.slots[static_cast<size_t>(i - 1)];
    }
    snap.slots[static_cast<size_t>(clamped)] = s;
    ++snap.count;
    snap.ensure_valid_core_pair();
  }

  void insert_chain_slot_raw_locked(const dsp::ChainSlotState& s, int arr_pos,
                                    bool allow_core_split = false) noexcept {
    insert_chain_slot_in_locked(chain_snap_, s, arr_pos, allow_core_split);
  }

  void set_param_and_push_locked(clap_id pid, double v) {
    const int idx = find_param_index(pid);
    if (idx < 0) return;
    const double clamped = clamp_param_value(kParamDescs[static_cast<size_t>(idx)], v);
    param_values_[static_cast<size_t>(idx)].store(clamped, std::memory_order_relaxed);
    dsp_.set_param(pid, clamped);
    ui_queue_.push({UiEvent::Kind::kValue, pid, clamped});
  }

  void sync_slot_at_index_into_clap_params_locked(int idx, bool push_queue) {
    if (idx < 0 || idx >= static_cast<int>(chain_snap_.count)) return;
    const auto& s = chain_snap_.slots[static_cast<size_t>(idx)];
    if (chain_snap_.find_first_index(s.type) == idx) {
      sync_slot_into_legacy_params_locked(s, push_queue);
      return;
    }
    // Check if this slot is the first 2nd-instance FX slot -> sync FX #2 normalized bank
    for (int i = 0; i < static_cast<int>(chain_snap_.count); ++i) {
      if (chain_snap_.find_first_index(chain_snap_.slots[static_cast<size_t>(i)].type) != i) {
        if (i == idx) {
          sync_fx2_slot_into_params_locked(s, push_queue);
        }
        break;
      }
    }
  }

  void sync_first_fx2_slot_locked(bool push_queue) {
    for (int i = 0; i < static_cast<int>(chain_snap_.count); ++i) {
      if (chain_snap_.find_first_index(chain_snap_.slots[static_cast<size_t>(i)].type) != i) {
        sync_fx2_slot_into_params_locked(chain_snap_.slots[static_cast<size_t>(i)], push_queue);
        return;
      }
    }
  }

  void sync_fx2_slot_into_params_locked(const dsp::ChainSlotState& s, bool push_queue) {
    auto push_v = [&](clap_id pid, double val) {
      const int pi = find_param_index(pid);
      if (pi < 0) return;
      const double clamped = clamp_param_value(kParamDescs[static_cast<size_t>(pi)], val);
      const double prev =
          param_values_[static_cast<size_t>(pi)].exchange(clamped, std::memory_order_relaxed);
      if (push_queue && std::abs(prev - clamped) > 1.0e-7) {
        ui_queue_.push({UiEvent::Kind::kValue, pid, clamped});
      }
    };
    push_v(kParamFx2Enable, s.enabled ? 1.0 : 0.0);
    const auto& desc = dsp::module_desc(s.type);
    for (size_t k = 0; k < 6u && k < desc.total_param_count; ++k) {
      const auto& kd = desc.params[k];
      const double span = std::max(1.0e-9, kd.max_val - kd.min_val);
      const double pct = std::clamp((s.params[k] - kd.min_val) / span, 0.0, 1.0) * 100.0;
      push_v(kParamFx2Param0 + static_cast<clap_id>(k), pct);
    }
  }

  void sync_slot_into_legacy_params_locked(const dsp::ChainSlotState& s, bool push_queue) {
    auto push_legacy = [&](clap_id pid, double val) {
      const int idx = find_param_index(pid);
      if (idx < 0) return;
      const double clamped = clamp_param_value(kParamDescs[static_cast<size_t>(idx)], val);
      const double prev =
          param_values_[static_cast<size_t>(idx)].exchange(clamped, std::memory_order_relaxed);
      if (push_queue && std::abs(prev - clamped) > 1.0e-7) {
        ui_queue_.push({UiEvent::Kind::kValue, pid, clamped});
      }
    };
    switch (s.type) {
      case dsp::ModuleType::kComp:
        push_legacy(kParamCompEnable, s.enabled ? 1.0 : 0.0);
        push_legacy(kParamCompAmount, s.params[dsp::slot_param::kCompAmount]);
        push_legacy(kParamCompMix, s.params[dsp::slot_param::kCompMix]);
        push_legacy(kParamCompLevelDb, s.params[dsp::slot_param::kCompLevelDb]);
        push_legacy(kParamCompAttack, s.params[dsp::slot_param::kCompAttack]);
        push_legacy(kParamCompModel, s.params[dsp::slot_param::kCompModel]);
        break;
      case dsp::ModuleType::kDrive:
        push_legacy(kParamDriveEnable, s.enabled ? 1.0 : 0.0);
        push_legacy(kParamDriveAmount, s.params[dsp::slot_param::kDriveAmount]);
        push_legacy(kParamDriveTone, s.params[dsp::slot_param::kDriveTone]);
        push_legacy(kParamDriveLevelDb, s.params[dsp::slot_param::kDriveLevelDb]);
        push_legacy(kParamDriveAttack, s.params[dsp::slot_param::kDriveAttack]);
        push_legacy(kParamDriveBrightDb, s.params[dsp::slot_param::kDriveBrightDb]);
        push_legacy(kParamDriveMode, static_cast<double>(s.mode));
        break;
      case dsp::ModuleType::kAmp:
        push_legacy(kParamAmpEnable, s.enabled ? 1.0 : 0.0);
        push_legacy(kParamAmpGain, s.params[dsp::slot_param::kAmpGain]);
        push_legacy(kParamAmpBass, s.params[dsp::slot_param::kAmpBass]);
        push_legacy(kParamAmpMid, s.params[dsp::slot_param::kAmpMid]);
        push_legacy(kParamAmpTreble, s.params[dsp::slot_param::kAmpTreble]);
        push_legacy(kParamAmpTight, s.params[dsp::slot_param::kAmpTight]);
        push_legacy(kParamAmpPresence, s.params[dsp::slot_param::kAmpPresence]);
        push_legacy(kParamAmpMasterDb, s.params[dsp::slot_param::kAmpMasterDb]);
        break;
      case dsp::ModuleType::kCab: {
        push_legacy(kParamCabEnable, s.enabled ? 1.0 : 0.0);
        push_legacy(kParamCabBlend, s.params[dsp::slot_param::kCabBlend]);
        push_legacy(kParamCabLowCutHz, s.params[dsp::slot_param::kCabLowCutHz]);
        push_legacy(kParamCabHiCutHz, s.params[dsp::slot_param::kCabHiCutHz]);
        push_legacy(kParamCabRoom, s.params[dsp::slot_param::kCabRoom]);
        push_legacy(kParamCabAlign, s.toggles[0] ? 1.0 : 0.0);
        push_legacy(kParamCabPhaseB, s.toggles[1] ? 1.0 : 0.0);
        break;
      }
      case dsp::ModuleType::kEq: {
        push_legacy(kParamEqEnable, s.enabled ? 1.0 : 0.0);
        push_legacy(kParamEqLevelDb, s.params[dsp::slot_param::kEqLevelDb]);
        push_legacy(kParamEqChugMode,
                    std::clamp(s.params[dsp::slot_param::kEqChugAmount], 0.0, 100.0));
        const int eq_i = chain_snap_.find_first_index(dsp::ModuleType::kEq);
        const int cab_i = chain_snap_.find_first_index(dsp::ModuleType::kCab);
        if (eq_i >= 0 && cab_i >= 0) {
          push_legacy(kParamEqPostFx, (eq_i > cab_i) ? 1.0 : 0.0);
        }
        for (size_t b = 0; b < 6; ++b) {
          push_legacy(kParamEqBand0 + static_cast<clap_id>(b), s.params[b]);
        }
        break;
      }
      case dsp::ModuleType::kDelay:
        push_legacy(kParamDelayEnable, s.enabled ? 1.0 : 0.0);
        push_legacy(kParamDelayMix, s.params[dsp::slot_param::kDelayMix]);
        push_legacy(kParamDelayTimeMs, s.params[dsp::slot_param::kDelayTimeMs]);
        push_legacy(kParamDelayFeedback, s.params[dsp::slot_param::kDelayFeedback]);
        push_legacy(kParamDelayMod, s.params[dsp::slot_param::kDelayMod]);
        push_legacy(kParamDelayLowCutHz, s.params[dsp::slot_param::kDelayLowCutHz]);
        push_legacy(kParamDelayHiCutHz, s.params[dsp::slot_param::kDelayHiCutHz]);
        push_legacy(kParamDelaySync,
                    s.toggles[0] ? s.params[dsp::slot_param::kDelaySyncDiv] : 0.0);
        push_legacy(kParamDelayPingPong, s.toggles[1] ? 1.0 : 0.0);
        push_legacy(kParamDelayMode, static_cast<double>(s.mode));
        break;
      case dsp::ModuleType::kReverb:
        push_legacy(kParamReverbEnable, s.enabled ? 1.0 : 0.0);
        push_legacy(kParamReverbMix, s.params[dsp::slot_param::kReverbMix]);
        push_legacy(kParamReverbDecaySec, s.params[dsp::slot_param::kReverbDecaySec]);
        push_legacy(kParamReverbSize, s.params[dsp::slot_param::kReverbSize]);
        push_legacy(kParamReverbPreDelayMs, s.params[dsp::slot_param::kReverbPreDelayMs]);
        push_legacy(kParamReverbLowCutHz, s.params[dsp::slot_param::kReverbLowCutHz]);
        push_legacy(kParamReverbHiCutHz, s.params[dsp::slot_param::kReverbHiCutHz]);
        push_legacy(kParamReverbDamp, s.params[dsp::slot_param::kReverbDamp]);
        push_legacy(kParamReverbMode, static_cast<double>(s.mode));
        push_legacy(kParamReverbFreeze, s.toggles[0] ? 1.0 : 0.0);
        break;
      case dsp::ModuleType::kFuzz:
        push_legacy(kParamFuzzEnable, s.enabled ? 1.0 : 0.0);
        push_legacy(kParamFuzzSustain, s.params[dsp::slot_param::kFuzzSustain]);
        push_legacy(kParamFuzzTone, s.params[dsp::slot_param::kFuzzTone]);
        push_legacy(kParamFuzzBias, s.params[dsp::slot_param::kFuzzBias]);
        push_legacy(kParamFuzzLevelDb, s.params[dsp::slot_param::kFuzzLevelDb]);
        push_legacy(kParamFuzzMode, static_cast<double>(s.mode));
        break;
      case dsp::ModuleType::kOctaver:
        push_legacy(kParamOctaverEnable, s.enabled ? 1.0 : 0.0);
        push_legacy(kParamOctaverP0, s.params[0]);
        push_legacy(kParamOctaverP1, s.params[1]);
        push_legacy(kParamOctaverP2, s.params[2]);
        push_legacy(kParamOctaverP3, s.params[3]);
        push_legacy(kParamOctaverMode, static_cast<double>(s.seg));
        break;
      case dsp::ModuleType::kAutoWah:
        push_legacy(kParamWahEnable, s.enabled ? 1.0 : 0.0);
        push_legacy(kParamWahSens, s.params[dsp::slot_param::kWahSens]);
        push_legacy(kParamWahFreqHz, s.params[dsp::slot_param::kWahFreqHz]);
        push_legacy(kParamWahPeak, s.params[dsp::slot_param::kWahResonance]);
        push_legacy(kParamWahMix, s.params[dsp::slot_param::kWahMix]);
        push_legacy(kParamWahMode, static_cast<double>(s.mode));
        break;
      case dsp::ModuleType::kPhaser:
        push_legacy(kParamPhaserEnable, s.enabled ? 1.0 : 0.0);
        push_legacy(kParamPhaserRateHz, s.params[dsp::slot_param::kPhaserRateHz]);
        push_legacy(kParamPhaserDepth, s.params[dsp::slot_param::kPhaserDepth]);
        push_legacy(kParamPhaserFeedback, s.params[dsp::slot_param::kPhaserFeedback]);
        push_legacy(kParamPhaserCenterHz, s.params[dsp::slot_param::kPhaserCenterHz]);
        push_legacy(kParamPhaserMix, s.params[dsp::slot_param::kPhaserMix]);
        push_legacy(kParamPhaserMode, static_cast<double>(s.mode));
        break;
      case dsp::ModuleType::kChorus:
        push_legacy(kParamChorusEnable, s.enabled ? 1.0 : 0.0);
        push_legacy(kParamChorusRateHz, s.params[dsp::slot_param::kChorusRateHz]);
        push_legacy(kParamChorusDepth, s.params[dsp::slot_param::kChorusDepth]);
        push_legacy(kParamChorusMix, s.params[dsp::slot_param::kChorusMix]);
        push_legacy(kParamChorusTone, s.params[dsp::slot_param::kChorusTone]);
        push_legacy(kParamChorusWidth, s.params[dsp::slot_param::kChorusWidth]);
        push_legacy(kParamChorusMode, static_cast<double>(s.mode));
        break;
      case dsp::ModuleType::kFlanger:
        push_legacy(kParamFlangerEnable, s.enabled ? 1.0 : 0.0);
        push_legacy(kParamFlangerRateHz, s.params[dsp::slot_param::kFlangerRateHz]);
        push_legacy(kParamFlangerDepth, s.params[dsp::slot_param::kFlangerDepth]);
        push_legacy(kParamFlangerFeedback, s.params[dsp::slot_param::kFlangerRegen]);
        push_legacy(kParamFlangerManualMs, s.params[dsp::slot_param::kFlangerManual]);
        push_legacy(kParamFlangerMix, s.params[dsp::slot_param::kFlangerMix]);
        push_legacy(kParamFlangerMode, static_cast<double>(s.mode));
        break;
      case dsp::ModuleType::kTremolo:
        push_legacy(kParamTremoloEnable, s.enabled ? 1.0 : 0.0);
        push_legacy(kParamTremoloRateHz, s.params[dsp::slot_param::kTremoloRateHz]);
        push_legacy(kParamTremoloDepth, s.params[dsp::slot_param::kTremoloDepth]);
        push_legacy(kParamTremoloShape, s.params[dsp::slot_param::kTremoloShape]);
        push_legacy(kParamTremoloLevelDb, s.params[dsp::slot_param::kTremoloLevelDb]);
        push_legacy(kParamTremoloMode, static_cast<double>(s.mode));
        break;
      case dsp::ModuleType::kSwell:
        push_legacy(kParamSwellEnable, s.enabled ? 1.0 : 0.0);
        push_legacy(kParamSwellRiseMs, s.params[dsp::slot_param::kSwellRiseMs]);
        push_legacy(kParamSwellSens, s.params[dsp::slot_param::kSwellSens]);
        push_legacy(kParamSwellReleaseMs, s.params[dsp::slot_param::kSwellReleaseMs]);
        push_legacy(kParamSwellLevelDb, s.params[dsp::slot_param::kSwellLevelDb]);
        push_legacy(kParamSwellMode, static_cast<double>(s.mode));
        break;
      case dsp::ModuleType::kNamPedal:
        push_legacy(kParamNamPedalEnable, s.enabled ? 1.0 : 0.0);
        push_legacy(kParamNamPedalInput, s.params[dsp::slot_param::kNamPedalInputDb]);
        push_legacy(kParamNamPedalBassDb, s.params[dsp::slot_param::kNamPedalBassDb]);
        push_legacy(kParamNamPedalTrebleDb, s.params[dsp::slot_param::kNamPedalTrebleDb]);
        push_legacy(kParamNamPedalMix, s.params[dsp::slot_param::kNamPedalMixPct]);
        push_legacy(kParamNamPedalLevelDb, s.params[dsp::slot_param::kNamPedalLevelDb]);
        break;
      case dsp::ModuleType::kUtility:
        push_legacy(kParamUtilEnable, s.enabled ? 1.0 : 0.0);
        push_legacy(kParamUtilGainDb, s.params[dsp::slot_param::kUtilGainDb]);
        push_legacy(kParamUtilWidthPct, s.params[dsp::slot_param::kUtilWidth]);
        break;
      case dsp::ModuleType::kExternalFx:
        push_legacy(kParamExtFxEnable, s.enabled ? 1.0 : 0.0);
        push_legacy(kParamExtFxInputDb, s.params[dsp::slot_param::kExtFxInputDb]);
        push_legacy(kParamExtFxMixPct, s.params[dsp::slot_param::kExtFxMixPct]);
        push_legacy(kParamExtFxOutputDb, s.params[dsp::slot_param::kExtFxOutputDb]);
        push_legacy(kParamExtFxQuick0, s.params[dsp::slot_param::kExtFxQuick0]);
        push_legacy(kParamExtFxQuick1, s.params[dsp::slot_param::kExtFxQuick1]);
        push_legacy(kParamExtFxQuick2, s.params[dsp::slot_param::kExtFxQuick2]);
        push_legacy(kParamExtFxQuick3, s.params[dsp::slot_param::kExtFxQuick3]);
        break;
      default:
        break;
    }
  }

  void sync_legacy_group_into_chain_locked(dsp::ModuleType t) noexcept {
    const int idx = chain_snap_.find_first_index(t);
    if (idx < 0) return;
    dsp::ChainSlotState& s = chain_snap_.slots[static_cast<size_t>(idx)];
    auto pval = [&](clap_id pid) -> double {
      const int pi = find_param_index(pid);
      return (pi >= 0) ? param_values_[static_cast<size_t>(pi)].load(std::memory_order_relaxed) : 0.0;
    };
    switch (t) {
      case dsp::ModuleType::kComp:
        s.enabled = (pval(kParamCompEnable) >= 0.5);
        s.params[dsp::slot_param::kCompAmount] = pval(kParamCompAmount);
        s.params[dsp::slot_param::kCompMix] = pval(kParamCompMix);
        s.params[dsp::slot_param::kCompLevelDb] = pval(kParamCompLevelDb);
        s.params[dsp::slot_param::kCompAttack] = pval(kParamCompAttack);
        s.params[dsp::slot_param::kCompModel] = pval(kParamCompModel);
        s.seg = (s.params[dsp::slot_param::kCompModel] >= 1.5) ? 1 : 0;
        break;
      case dsp::ModuleType::kDrive:
        s.enabled = (pval(kParamDriveEnable) >= 0.5);
        s.params[dsp::slot_param::kDriveAmount] = pval(kParamDriveAmount);
        s.params[dsp::slot_param::kDriveTone] = pval(kParamDriveTone);
        s.params[dsp::slot_param::kDriveLevelDb] = pval(kParamDriveLevelDb);
        s.params[dsp::slot_param::kDriveAttack] = pval(kParamDriveAttack);
        s.params[dsp::slot_param::kDriveBrightDb] = pval(kParamDriveBrightDb);
        s.mode = static_cast<int>(std::floor(pval(kParamDriveMode) + 0.5));
        s.seg = (s.mode >= 5) ? 1 : 0;
        break;
      case dsp::ModuleType::kAmp:
        s.enabled = (pval(kParamAmpEnable) >= 0.5);
        s.params[dsp::slot_param::kAmpGain] = pval(kParamAmpGain);
        s.params[dsp::slot_param::kAmpBass] = pval(kParamAmpBass);
        s.params[dsp::slot_param::kAmpMid] = pval(kParamAmpMid);
        s.params[dsp::slot_param::kAmpTreble] = pval(kParamAmpTreble);
        s.params[dsp::slot_param::kAmpTight] = pval(kParamAmpTight);
        s.params[dsp::slot_param::kAmpPresence] = pval(kParamAmpPresence);
        s.params[dsp::slot_param::kAmpMasterDb] = pval(kParamAmpMasterDb);
        s.asset_idx = static_cast<int32_t>(std::floor(pval(kParamAmpModel) + 0.5));
        break;
      case dsp::ModuleType::kCab:
        s.enabled = (pval(kParamCabEnable) >= 0.5);
        s.params[dsp::slot_param::kCabBlend] = pval(kParamCabBlend);
        s.params[dsp::slot_param::kCabLowCutHz] = pval(kParamCabLowCutHz);
        s.params[dsp::slot_param::kCabHiCutHz] = pval(kParamCabHiCutHz);
        s.params[dsp::slot_param::kCabRoom] = pval(kParamCabRoom);
        s.toggles[0] = (pval(kParamCabAlign) >= 0.5);
        s.toggles[1] = (pval(kParamCabPhaseB) >= 0.5);
        s.asset_idx = static_cast<int32_t>(std::floor(pval(kParamCabAIr) + 0.5));
        s.asset_idx_b = static_cast<int32_t>(std::floor(pval(kParamCabBIr) + 0.5));
        break;
      case dsp::ModuleType::kEq:
        s.enabled = (pval(kParamEqEnable) >= 0.5);
        s.params[dsp::slot_param::kEqLevelDb] = pval(kParamEqLevelDb);
        s.params[dsp::slot_param::kEqChugAmount] = std::clamp(pval(kParamEqChugMode), 0.0, 100.0);
        for (size_t b = 0; b < 6; ++b) {
          s.params[b] = pval(kParamEqBand0 + static_cast<clap_id>(b));
        }
        break;
      case dsp::ModuleType::kDelay: {
        s.enabled = (pval(kParamDelayEnable) >= 0.5);
        s.params[dsp::slot_param::kDelayMix] = pval(kParamDelayMix);
        s.params[dsp::slot_param::kDelayTimeMs] = pval(kParamDelayTimeMs);
        s.params[dsp::slot_param::kDelayFeedback] = pval(kParamDelayFeedback);
        s.params[dsp::slot_param::kDelayMod] = pval(kParamDelayMod);
        s.params[dsp::slot_param::kDelayLowCutHz] = pval(kParamDelayLowCutHz);
        s.params[dsp::slot_param::kDelayHiCutHz] = pval(kParamDelayHiCutHz);
        const int sync_v = static_cast<int>(std::floor(pval(kParamDelaySync) + 0.5));
        s.toggles[0] = (sync_v > 0);
        if (sync_v > 0) s.params[dsp::slot_param::kDelaySyncDiv] = static_cast<double>(sync_v);
        s.toggles[1] = (pval(kParamDelayPingPong) >= 0.5);
        s.mode = static_cast<int>(std::floor(pval(kParamDelayMode) + 0.5));
        break;
      }
      case dsp::ModuleType::kReverb:
        s.enabled = (pval(kParamReverbEnable) >= 0.5);
        s.params[dsp::slot_param::kReverbMix] = pval(kParamReverbMix);
        s.params[dsp::slot_param::kReverbDecaySec] = pval(kParamReverbDecaySec);
        s.params[dsp::slot_param::kReverbSize] = pval(kParamReverbSize);
        s.params[dsp::slot_param::kReverbPreDelayMs] = pval(kParamReverbPreDelayMs);
        s.params[dsp::slot_param::kReverbLowCutHz] = pval(kParamReverbLowCutHz);
        s.params[dsp::slot_param::kReverbHiCutHz] = pval(kParamReverbHiCutHz);
        s.params[dsp::slot_param::kReverbDamp] = pval(kParamReverbDamp);
        s.mode = static_cast<int>(std::floor(pval(kParamReverbMode) + 0.5));
        dsp::migrate_legacy_reverb_slot(s);
        s.toggles[0] = (pval(kParamReverbFreeze) >= 0.5);
        break;
      case dsp::ModuleType::kFuzz:
        s.enabled = (pval(kParamFuzzEnable) >= 0.5);
        s.params[dsp::slot_param::kFuzzSustain] = pval(kParamFuzzSustain);
        s.params[dsp::slot_param::kFuzzTone] = pval(kParamFuzzTone);
        s.params[dsp::slot_param::kFuzzBias] = pval(kParamFuzzBias);
        s.params[dsp::slot_param::kFuzzLevelDb] = pval(kParamFuzzLevelDb);
        s.mode = static_cast<int>(std::floor(pval(kParamFuzzMode) + 0.5));
        break;
      case dsp::ModuleType::kOctaver:
        s.enabled = (pval(kParamOctaverEnable) >= 0.5);
        s.params[0] = pval(kParamOctaverP0);
        s.params[1] = pval(kParamOctaverP1);
        s.params[2] = pval(kParamOctaverP2);
        s.params[3] = pval(kParamOctaverP3);
        s.seg = static_cast<int>(std::floor(pval(kParamOctaverMode) + 0.5));
        break;
      case dsp::ModuleType::kAutoWah:
        s.enabled = (pval(kParamWahEnable) >= 0.5);
        s.params[dsp::slot_param::kWahSens] = pval(kParamWahSens);
        s.params[dsp::slot_param::kWahFreqHz] = pval(kParamWahFreqHz);
        s.params[dsp::slot_param::kWahResonance] = pval(kParamWahPeak);
        s.params[dsp::slot_param::kWahMix] = pval(kParamWahMix);
        s.mode = static_cast<int>(std::floor(pval(kParamWahMode) + 0.5));
        break;
      case dsp::ModuleType::kPhaser:
        s.enabled = (pval(kParamPhaserEnable) >= 0.5);
        s.params[dsp::slot_param::kPhaserRateHz] = pval(kParamPhaserRateHz);
        s.params[dsp::slot_param::kPhaserDepth] = pval(kParamPhaserDepth);
        s.params[dsp::slot_param::kPhaserFeedback] = pval(kParamPhaserFeedback);
        s.params[dsp::slot_param::kPhaserCenterHz] = pval(kParamPhaserCenterHz);
        s.params[dsp::slot_param::kPhaserMix] = pval(kParamPhaserMix);
        s.mode = static_cast<int>(std::floor(pval(kParamPhaserMode) + 0.5));
        break;
      case dsp::ModuleType::kChorus:
        s.enabled = (pval(kParamChorusEnable) >= 0.5);
        s.params[dsp::slot_param::kChorusRateHz] = pval(kParamChorusRateHz);
        s.params[dsp::slot_param::kChorusDepth] = pval(kParamChorusDepth);
        s.params[dsp::slot_param::kChorusMix] = pval(kParamChorusMix);
        s.params[dsp::slot_param::kChorusTone] = pval(kParamChorusTone);
        s.params[dsp::slot_param::kChorusWidth] = pval(kParamChorusWidth);
        s.mode = static_cast<int>(std::floor(pval(kParamChorusMode) + 0.5));
        break;
      case dsp::ModuleType::kFlanger:
        s.enabled = (pval(kParamFlangerEnable) >= 0.5);
        s.params[dsp::slot_param::kFlangerRateHz] = pval(kParamFlangerRateHz);
        s.params[dsp::slot_param::kFlangerDepth] = pval(kParamFlangerDepth);
        s.params[dsp::slot_param::kFlangerRegen] = pval(kParamFlangerFeedback);
        s.params[dsp::slot_param::kFlangerManual] = pval(kParamFlangerManualMs);
        s.params[dsp::slot_param::kFlangerMix] = pval(kParamFlangerMix);
        s.mode = static_cast<int>(std::floor(pval(kParamFlangerMode) + 0.5));
        break;
      case dsp::ModuleType::kTremolo:
        s.enabled = (pval(kParamTremoloEnable) >= 0.5);
        s.params[dsp::slot_param::kTremoloRateHz] = pval(kParamTremoloRateHz);
        s.params[dsp::slot_param::kTremoloDepth] = pval(kParamTremoloDepth);
        s.params[dsp::slot_param::kTremoloShape] = pval(kParamTremoloShape);
        s.params[dsp::slot_param::kTremoloLevelDb] = pval(kParamTremoloLevelDb);
        s.mode = static_cast<int>(std::floor(pval(kParamTremoloMode) + 0.5));
        break;
      case dsp::ModuleType::kSwell:
        s.enabled = (pval(kParamSwellEnable) >= 0.5);
        s.params[dsp::slot_param::kSwellRiseMs] = pval(kParamSwellRiseMs);
        s.params[dsp::slot_param::kSwellSens] = pval(kParamSwellSens);
        s.params[dsp::slot_param::kSwellReleaseMs] = pval(kParamSwellReleaseMs);
        s.params[dsp::slot_param::kSwellLevelDb] = pval(kParamSwellLevelDb);
        s.mode = static_cast<int>(std::floor(pval(kParamSwellMode) + 0.5));
        break;
      case dsp::ModuleType::kNamPedal:
        s.enabled = (pval(kParamNamPedalEnable) >= 0.5);
        s.params[dsp::slot_param::kNamPedalInputDb] = pval(kParamNamPedalInput);
        s.params[dsp::slot_param::kNamPedalBassDb] = pval(kParamNamPedalBassDb);
        s.params[dsp::slot_param::kNamPedalTrebleDb] = pval(kParamNamPedalTrebleDb);
        s.params[dsp::slot_param::kNamPedalMixPct] = pval(kParamNamPedalMix);
        s.params[dsp::slot_param::kNamPedalLevelDb] = pval(kParamNamPedalLevelDb);
        break;
      case dsp::ModuleType::kUtility:
        s.enabled = (pval(kParamUtilEnable) >= 0.5);
        s.params[dsp::slot_param::kUtilGainDb] = pval(kParamUtilGainDb);
        s.params[dsp::slot_param::kUtilWidth] = pval(kParamUtilWidthPct);
        break;
      case dsp::ModuleType::kExternalFx:
        s.enabled = (pval(kParamExtFxEnable) >= 0.5);
        s.params[dsp::slot_param::kExtFxInputDb] = pval(kParamExtFxInputDb);
        s.params[dsp::slot_param::kExtFxMixPct] = pval(kParamExtFxMixPct);
        s.params[dsp::slot_param::kExtFxOutputDb] = pval(kParamExtFxOutputDb);
        s.params[dsp::slot_param::kExtFxQuick0] = pval(kParamExtFxQuick0);
        s.params[dsp::slot_param::kExtFxQuick1] = pval(kParamExtFxQuick1);
        s.params[dsp::slot_param::kExtFxQuick2] = pval(kParamExtFxQuick2);
        s.params[dsp::slot_param::kExtFxQuick3] = pval(kParamExtFxQuick3);
        break;
      default:
        break;
    }
  }

  void sync_legacy_param_into_chain_locked(clap_id param_id, double value) noexcept {
    auto find_first = [&](dsp::ModuleType t) -> dsp::ChainSlotState* {
      const int idx = chain_snap_.find_first_index(t);
      return (idx >= 0) ? &chain_snap_.slots[static_cast<size_t>(idx)] : nullptr;
    };
    switch (param_id) {
      case kParamCompEnable: if (auto* s = find_first(dsp::ModuleType::kComp)) s->enabled = (value >= 0.5); break;
      case kParamCompAmount: if (auto* s = find_first(dsp::ModuleType::kComp)) s->params[dsp::slot_param::kCompAmount] = value; break;
      case kParamCompMix: if (auto* s = find_first(dsp::ModuleType::kComp)) s->params[dsp::slot_param::kCompMix] = value; break;
      case kParamCompLevelDb: if (auto* s = find_first(dsp::ModuleType::kComp)) s->params[dsp::slot_param::kCompLevelDb] = value; break;
      case kParamCompAttack: if (auto* s = find_first(dsp::ModuleType::kComp)) s->params[dsp::slot_param::kCompAttack] = value; break;
      case kParamCompModel:
        if (auto* s = find_first(dsp::ModuleType::kComp)) {
          s->params[dsp::slot_param::kCompModel] = value;
          s->seg = (value >= 1.5) ? 1 : 0;
        }
        break;
      case kParamDriveEnable: if (auto* s = find_first(dsp::ModuleType::kDrive)) s->enabled = (value >= 0.5); break;
      case kParamDriveAmount: if (auto* s = find_first(dsp::ModuleType::kDrive)) s->params[dsp::slot_param::kDriveAmount] = value; break;
      case kParamDriveTone: if (auto* s = find_first(dsp::ModuleType::kDrive)) s->params[dsp::slot_param::kDriveTone] = value; break;
      case kParamDriveAttack: if (auto* s = find_first(dsp::ModuleType::kDrive)) s->params[dsp::slot_param::kDriveAttack] = value; break;
      case kParamDriveLevelDb: if (auto* s = find_first(dsp::ModuleType::kDrive)) s->params[dsp::slot_param::kDriveLevelDb] = value; break;
      case kParamDriveBrightDb: if (auto* s = find_first(dsp::ModuleType::kDrive)) s->params[dsp::slot_param::kDriveBrightDb] = value; break;
      case kParamDriveMode:
        if (auto* s = find_first(dsp::ModuleType::kDrive)) {
          s->mode = static_cast<int>(std::floor(value + 0.5));
          s->seg = (s->mode >= 5) ? 1 : 0;
        }
        break;
      case kParamAmpEnable: if (auto* s = find_first(dsp::ModuleType::kAmp)) s->enabled = (value >= 0.5); break;
      case kParamAmpGain: if (auto* s = find_first(dsp::ModuleType::kAmp)) s->params[dsp::slot_param::kAmpGain] = value; break;
      case kParamAmpBass: if (auto* s = find_first(dsp::ModuleType::kAmp)) s->params[dsp::slot_param::kAmpBass] = value; break;
      case kParamAmpMid: if (auto* s = find_first(dsp::ModuleType::kAmp)) s->params[dsp::slot_param::kAmpMid] = value; break;
      case kParamAmpTreble: if (auto* s = find_first(dsp::ModuleType::kAmp)) s->params[dsp::slot_param::kAmpTreble] = value; break;
      case kParamAmpTight: if (auto* s = find_first(dsp::ModuleType::kAmp)) s->params[dsp::slot_param::kAmpTight] = value; break;
      case kParamAmpPresence: if (auto* s = find_first(dsp::ModuleType::kAmp)) s->params[dsp::slot_param::kAmpPresence] = value; break;
      case kParamAmpMasterDb: if (auto* s = find_first(dsp::ModuleType::kAmp)) s->params[dsp::slot_param::kAmpMasterDb] = value; break;
      case kParamAmpModel: if (auto* s = find_first(dsp::ModuleType::kAmp)) s->asset_idx = static_cast<int32_t>(std::floor(value + 0.5)); break;
      case kParamCabEnable: if (auto* s = find_first(dsp::ModuleType::kCab)) s->enabled = (value >= 0.5); break;
      case kParamCabBlend: if (auto* s = find_first(dsp::ModuleType::kCab)) s->params[dsp::slot_param::kCabBlend] = value; break;
      case kParamCabLowCutHz: if (auto* s = find_first(dsp::ModuleType::kCab)) s->params[dsp::slot_param::kCabLowCutHz] = value; break;
      case kParamCabHiCutHz: if (auto* s = find_first(dsp::ModuleType::kCab)) s->params[dsp::slot_param::kCabHiCutHz] = value; break;
      case kParamCabRoom: if (auto* s = find_first(dsp::ModuleType::kCab)) s->params[dsp::slot_param::kCabRoom] = value; break;
      case kParamCabAlign: if (auto* s = find_first(dsp::ModuleType::kCab)) s->toggles[0] = (value >= 0.5); break;
      case kParamCabPhaseB: if (auto* s = find_first(dsp::ModuleType::kCab)) s->toggles[1] = (value >= 0.5); break;
      case kParamCabAIr: if (auto* s = find_first(dsp::ModuleType::kCab)) s->asset_idx = static_cast<int32_t>(std::floor(value + 0.5)); break;
      case kParamCabBIr: if (auto* s = find_first(dsp::ModuleType::kCab)) s->asset_idx_b = static_cast<int32_t>(std::floor(value + 0.5)); break;
      case kParamEqEnable: if (auto* s = find_first(dsp::ModuleType::kEq)) s->enabled = (value >= 0.5); break;
      case kParamEqChugMode: if (auto* s = find_first(dsp::ModuleType::kEq)) s->params[dsp::slot_param::kEqChugAmount] = std::clamp(value, 0.0, 100.0); break;
      case kParamEqPostFx: {
        const int eq_i = chain_snap_.find_first_index(dsp::ModuleType::kEq);
        const int cab_i = chain_snap_.find_first_index(dsp::ModuleType::kCab);
        if (eq_i >= 0 && cab_i >= 0) {
          const int target = (value >= 0.5) ? static_cast<int>(chain_snap_.count) : (cab_i + 1);
          const auto copy = chain_snap_.slots[static_cast<size_t>(eq_i)];
          for (int i = eq_i; i + 1 < static_cast<int>(chain_snap_.count); ++i)
            chain_snap_.slots[static_cast<size_t>(i)] = chain_snap_.slots[static_cast<size_t>(i + 1)];
          --chain_snap_.count;
          const int t_clamped = std::clamp((eq_i < target) ? (target - 1) : target, 0, static_cast<int>(chain_snap_.count));
          insert_chain_slot_raw_locked(copy, t_clamped);
        }
        break;
      }
      case kParamEqBand0: case kParamEqBand1: case kParamEqBand2:
      case kParamEqBand3: case kParamEqBand4: case kParamEqBand5:
        if (auto* s = find_first(dsp::ModuleType::kEq))
          s->params[static_cast<size_t>(param_id - kParamEqBand0)] = value;
        break;
      case kParamDelayEnable: if (auto* s = find_first(dsp::ModuleType::kDelay)) s->enabled = (value >= 0.5); break;
      case kParamDelayMix: if (auto* s = find_first(dsp::ModuleType::kDelay)) s->params[dsp::slot_param::kDelayMix] = value; break;
      case kParamDelayTimeMs: if (auto* s = find_first(dsp::ModuleType::kDelay)) s->params[dsp::slot_param::kDelayTimeMs] = value; break;
      case kParamDelayFeedback: if (auto* s = find_first(dsp::ModuleType::kDelay)) s->params[dsp::slot_param::kDelayFeedback] = value; break;
      case kParamDelaySync:
        if (auto* s = find_first(dsp::ModuleType::kDelay)) {
          const int sv = static_cast<int>(std::floor(value + 0.5));
          s->toggles[0] = (sv > 0);
          if (sv > 0) s->params[dsp::slot_param::kDelaySyncDiv] = static_cast<double>(sv);
        }
        break;
      case kParamDelayPingPong: if (auto* s = find_first(dsp::ModuleType::kDelay)) s->toggles[1] = (value >= 0.5); break;
      case kParamDelayMode: if (auto* s = find_first(dsp::ModuleType::kDelay)) s->mode = static_cast<int>(std::floor(value + 0.5)); break;
      case kParamDelayMod: if (auto* s = find_first(dsp::ModuleType::kDelay)) s->params[dsp::slot_param::kDelayMod] = value; break;
      case kParamDelayLowCutHz: if (auto* s = find_first(dsp::ModuleType::kDelay)) s->params[dsp::slot_param::kDelayLowCutHz] = value; break;
      case kParamDelayHiCutHz: if (auto* s = find_first(dsp::ModuleType::kDelay)) s->params[dsp::slot_param::kDelayHiCutHz] = value; break;
      case kParamReverbEnable: if (auto* s = find_first(dsp::ModuleType::kReverb)) s->enabled = (value >= 0.5); break;
      case kParamReverbMix: if (auto* s = find_first(dsp::ModuleType::kReverb)) s->params[dsp::slot_param::kReverbMix] = value; break;
      case kParamReverbSize: if (auto* s = find_first(dsp::ModuleType::kReverb)) s->params[dsp::slot_param::kReverbSize] = value; break;
      case kParamReverbDecaySec: if (auto* s = find_first(dsp::ModuleType::kReverb)) s->params[dsp::slot_param::kReverbDecaySec] = value; break;
      case kParamReverbPreDelayMs: if (auto* s = find_first(dsp::ModuleType::kReverb)) s->params[dsp::slot_param::kReverbPreDelayMs] = value; break;
      case kParamReverbDamp: if (auto* s = find_first(dsp::ModuleType::kReverb)) s->params[dsp::slot_param::kReverbDamp] = value; break;
      case kParamReverbMode:
        if (auto* s = find_first(dsp::ModuleType::kReverb)) {
          s->mode = static_cast<int>(std::floor(value + 0.5));
          dsp::migrate_legacy_reverb_slot(*s);
        }
        break;
      case kParamReverbLowCutHz: if (auto* s = find_first(dsp::ModuleType::kReverb)) s->params[dsp::slot_param::kReverbLowCutHz] = value; break;
      case kParamReverbHiCutHz: if (auto* s = find_first(dsp::ModuleType::kReverb)) s->params[dsp::slot_param::kReverbHiCutHz] = value; break;
      case kParamReverbFreeze: if (auto* s = find_first(dsp::ModuleType::kReverb)) s->toggles[0] = (value >= 0.5); break;
      case kParamEqLevelDb: if (auto* s = find_first(dsp::ModuleType::kEq)) s->params[dsp::slot_param::kEqLevelDb] = value; break;
      case kParamFuzzEnable: if (auto* s = find_first(dsp::ModuleType::kFuzz)) s->enabled = (value >= 0.5); break;
      case kParamFuzzSustain: case kParamFuzzTone: case kParamFuzzBias: case kParamFuzzLevelDb:
        if (auto* s = find_first(dsp::ModuleType::kFuzz)) s->params[static_cast<size_t>(param_id - kParamFuzzSustain)] = value;
        break;
      case kParamFuzzMode:
        if (auto* s = find_first(dsp::ModuleType::kFuzz)) { s->mode = static_cast<int>(std::floor(value + 0.5)); s->seg = (s->mode >= 4) ? 1 : 0; }
        break;
      case kParamOctaverEnable: if (auto* s = find_first(dsp::ModuleType::kOctaver)) s->enabled = (value >= 0.5); break;
      case kParamOctaverP0: case kParamOctaverP1: case kParamOctaverP2: case kParamOctaverP3:
        if (auto* s = find_first(dsp::ModuleType::kOctaver)) s->params[static_cast<size_t>(param_id - kParamOctaverP0)] = value;
        break;
      case kParamOctaverMode: if (auto* s = find_first(dsp::ModuleType::kOctaver)) s->seg = std::clamp(static_cast<int>(std::floor(value + 0.5)), 0, 2); break;
      case kParamWahEnable: if (auto* s = find_first(dsp::ModuleType::kAutoWah)) s->enabled = (value >= 0.5); break;
      case kParamWahSens: case kParamWahFreqHz: case kParamWahPeak: case kParamWahMix:
        if (auto* s = find_first(dsp::ModuleType::kAutoWah)) s->params[static_cast<size_t>(param_id - kParamWahSens)] = value;
        break;
      case kParamWahMode: if (auto* s = find_first(dsp::ModuleType::kAutoWah)) s->mode = std::clamp(static_cast<int>(std::floor(value + 0.5)), 0, 3); break;
      case kParamPhaserEnable: if (auto* s = find_first(dsp::ModuleType::kPhaser)) s->enabled = (value >= 0.5); break;
      case kParamPhaserRateHz: case kParamPhaserDepth: case kParamPhaserFeedback: case kParamPhaserCenterHz: case kParamPhaserMix:
        if (auto* s = find_first(dsp::ModuleType::kPhaser)) s->params[static_cast<size_t>(param_id - kParamPhaserRateHz)] = value;
        break;
      case kParamPhaserMode: if (auto* s = find_first(dsp::ModuleType::kPhaser)) s->mode = std::clamp(static_cast<int>(std::floor(value + 0.5)), 0, 4); break;
      case kParamChorusEnable: if (auto* s = find_first(dsp::ModuleType::kChorus)) s->enabled = (value >= 0.5); break;
      case kParamChorusRateHz: case kParamChorusDepth: case kParamChorusMix: case kParamChorusTone: case kParamChorusWidth:
        if (auto* s = find_first(dsp::ModuleType::kChorus)) s->params[static_cast<size_t>(param_id - kParamChorusRateHz)] = value;
        break;
      case kParamChorusMode: if (auto* s = find_first(dsp::ModuleType::kChorus)) s->mode = std::clamp(static_cast<int>(std::floor(value + 0.5)), 0, 3); break;
      case kParamFlangerEnable: if (auto* s = find_first(dsp::ModuleType::kFlanger)) s->enabled = (value >= 0.5); break;
      case kParamFlangerRateHz: case kParamFlangerDepth: case kParamFlangerFeedback: case kParamFlangerManualMs: case kParamFlangerMix:
        if (auto* s = find_first(dsp::ModuleType::kFlanger)) {
          size_t sp = 0;
          if (param_id == kParamFlangerRateHz) sp = dsp::slot_param::kFlangerRateHz;
          else if (param_id == kParamFlangerDepth) sp = dsp::slot_param::kFlangerDepth;
          else if (param_id == kParamFlangerFeedback) sp = dsp::slot_param::kFlangerRegen;
          else if (param_id == kParamFlangerManualMs) sp = dsp::slot_param::kFlangerManual;
          else sp = dsp::slot_param::kFlangerMix;
          s->params[sp] = value;
        }
        break;
      case kParamFlangerMode: if (auto* s = find_first(dsp::ModuleType::kFlanger)) s->mode = std::clamp(static_cast<int>(std::floor(value + 0.5)), 0, 3); break;
      case kParamTremoloEnable: if (auto* s = find_first(dsp::ModuleType::kTremolo)) s->enabled = (value >= 0.5); break;
      case kParamTremoloRateHz: case kParamTremoloDepth: case kParamTremoloShape: case kParamTremoloLevelDb:
        if (auto* s = find_first(dsp::ModuleType::kTremolo)) s->params[static_cast<size_t>(param_id - kParamTremoloRateHz)] = value;
        break;
      case kParamTremoloMode: if (auto* s = find_first(dsp::ModuleType::kTremolo)) s->mode = std::clamp(static_cast<int>(std::floor(value + 0.5)), 0, 3); break;
      case kParamSwellEnable: if (auto* s = find_first(dsp::ModuleType::kSwell)) s->enabled = (value >= 0.5); break;
      case kParamSwellRiseMs: case kParamSwellSens: case kParamSwellReleaseMs: case kParamSwellLevelDb:
        if (auto* s = find_first(dsp::ModuleType::kSwell)) s->params[static_cast<size_t>(param_id - kParamSwellRiseMs)] = value;
        break;
      case kParamSwellMode: if (auto* s = find_first(dsp::ModuleType::kSwell)) s->mode = std::clamp(static_cast<int>(std::floor(value + 0.5)), 0, 2); break;
      case kParamNamPedalEnable: if (auto* s = find_first(dsp::ModuleType::kNamPedal)) s->enabled = (value >= 0.5); break;
      case kParamNamPedalInput: case kParamNamPedalBassDb: case kParamNamPedalTrebleDb: case kParamNamPedalMix: case kParamNamPedalLevelDb:
        if (auto* s = find_first(dsp::ModuleType::kNamPedal)) s->params[static_cast<size_t>(param_id - kParamNamPedalInput)] = value;
        break;
      case kParamUtilEnable: if (auto* s = find_first(dsp::ModuleType::kUtility)) s->enabled = (value >= 0.5); break;
      case kParamUtilGainDb: case kParamUtilWidthPct:
        if (auto* s = find_first(dsp::ModuleType::kUtility)) s->params[static_cast<size_t>(param_id - kParamUtilGainDb)] = value;
        break;
      case kParamExtFxEnable: if (auto* s = find_first(dsp::ModuleType::kExternalFx)) s->enabled = (value >= 0.5); break;
      case kParamExtFxInputDb: case kParamExtFxMixPct: case kParamExtFxOutputDb:
      case kParamExtFxQuick0: case kParamExtFxQuick1: case kParamExtFxQuick2: case kParamExtFxQuick3:
        if (auto* s = find_first(dsp::ModuleType::kExternalFx)) {
          s->params[static_cast<size_t>(param_id - kParamExtFxInputDb)] = value;
        }
        break;
      case kParamFx2Enable: case kParamFx2Param0: case kParamFx2Param1: case kParamFx2Param2:
      case kParamFx2Param3: case kParamFx2Param4: case kParamFx2Param5: {
        for (uint8_t i = 0; i < chain_snap_.count && i < dsp::kMaxChainItems; ++i) {
          if (chain_snap_.find_first_index(chain_snap_.slots[i].type) != static_cast<int>(i)) {
            auto& fx2 = chain_snap_.slots[i];
            if (param_id == kParamFx2Enable) fx2.enabled = (value >= 0.5);
            else {
              const size_t pi = static_cast<size_t>(param_id - kParamFx2Param0);
              const auto& desc = dsp::module_desc(fx2.type);
              if (pi < desc.total_param_count) {
                const auto& kd = desc.params[pi];
                fx2.params[pi] = kd.min_val + std::clamp(value / 100.0, 0.0, 1.0) * (kd.max_val - kd.min_val);
              }
            }
            break;
          }
        }
        break;
      }
      default: break;
    }
  }

  dsp::ModularChainSnapshot build_canonical_chain_from_params_locked(bool always_include_eq) const noexcept {
    auto pval = [&](clap_id pid) -> double {
      const int pi = find_param_index(pid);
      return (pi >= 0) ? param_values_[static_cast<size_t>(pi)].load(std::memory_order_relaxed) : 0.0;
    };
    const bool eq_on = (pval(kParamEqEnable) >= 0.5);
    bool eq_nonzero = false;
    for (size_t b = 0; b < 6; ++b) {
      if (std::abs(pval(kParamEqBand0 + static_cast<clap_id>(b))) > 1e-4) eq_nonzero = true;
    }
    const bool include_eq = always_include_eq || eq_on || eq_nonzero;
    const bool eq_post = (pval(kParamEqPostFx) >= 0.5);

    dsp::ModularChainSnapshot ch{};
    uint8_t n = 0;
    int32_t uid = 1;

    auto add_slot = [&](dsp::ModuleType t) -> dsp::ChainSlotState& {
      ch.slots[n] = dsp::make_default_slot(t, uid++, 0, true);
      return ch.slots[n++];
    };

    {
      auto& s = add_slot(dsp::ModuleType::kComp);
      s.enabled = (pval(kParamCompEnable) >= 0.5);
      s.params[dsp::slot_param::kCompAmount] = pval(kParamCompAmount);
      s.params[dsp::slot_param::kCompMix] = pval(kParamCompMix);
      s.params[dsp::slot_param::kCompLevelDb] = pval(kParamCompLevelDb);
      s.params[dsp::slot_param::kCompAttack] = pval(kParamCompAttack);
      s.params[dsp::slot_param::kCompModel] = pval(kParamCompModel);
      s.seg = (s.params[dsp::slot_param::kCompModel] >= 1.5) ? 1 : 0;
    }
    {
      auto& s = add_slot(dsp::ModuleType::kDrive);
      s.enabled = (pval(kParamDriveEnable) >= 0.5);
      s.params[dsp::slot_param::kDriveAmount] = pval(kParamDriveAmount);
      s.params[dsp::slot_param::kDriveTone] = pval(kParamDriveTone);
      s.params[dsp::slot_param::kDriveLevelDb] = pval(kParamDriveLevelDb);
      s.params[dsp::slot_param::kDriveAttack] = pval(kParamDriveAttack);
      s.params[dsp::slot_param::kDriveBrightDb] = pval(kParamDriveBrightDb);
      s.mode = static_cast<int>(std::floor(pval(kParamDriveMode) + 0.5));
      s.seg = (s.mode >= 5) ? 1 : 0;
    }
    {
      auto& s = add_slot(dsp::ModuleType::kAmp);
      s.enabled = (pval(kParamAmpEnable) >= 0.5);
      s.params[dsp::slot_param::kAmpGain] = pval(kParamAmpGain);
      s.params[dsp::slot_param::kAmpBass] = pval(kParamAmpBass);
      s.params[dsp::slot_param::kAmpMid] = pval(kParamAmpMid);
      s.params[dsp::slot_param::kAmpTreble] = pval(kParamAmpTreble);
      s.params[dsp::slot_param::kAmpTight] = pval(kParamAmpTight);
      s.params[dsp::slot_param::kAmpPresence] = pval(kParamAmpPresence);
      s.params[dsp::slot_param::kAmpMasterDb] = pval(kParamAmpMasterDb);
      s.asset_idx = static_cast<int32_t>(std::floor(pval(kParamAmpModel) + 0.5));
    }
    {
      auto& s = add_slot(dsp::ModuleType::kCab);
      s.enabled = (pval(kParamCabEnable) >= 0.5);
      s.params[dsp::slot_param::kCabBlend] = pval(kParamCabBlend);
      s.params[dsp::slot_param::kCabLowCutHz] = pval(kParamCabLowCutHz);
      s.params[dsp::slot_param::kCabHiCutHz] = pval(kParamCabHiCutHz);
      s.params[dsp::slot_param::kCabRoom] = pval(kParamCabRoom);
      s.toggles[0] = (pval(kParamCabAlign) >= 0.5);
      s.toggles[1] = (pval(kParamCabPhaseB) >= 0.5);
      s.toggles[2] = (s.params[dsp::slot_param::kCabBlend] > 0.01);
      s.asset_idx = static_cast<int32_t>(std::floor(pval(kParamCabAIr) + 0.5));
      s.asset_idx_b = static_cast<int32_t>(std::floor(pval(kParamCabBIr) + 0.5));
    }
    auto push_eq = [&]() {
      auto& s = add_slot(dsp::ModuleType::kEq);
      s.enabled = eq_on;
      s.params[dsp::slot_param::kEqChugAmount] = std::clamp(pval(kParamEqChugMode), 0.0, 100.0);
      for (size_t b = 0; b < 6; ++b) s.params[b] = pval(kParamEqBand0 + static_cast<clap_id>(b));
    };
    if (include_eq && !eq_post) push_eq();
    {
      auto& s = add_slot(dsp::ModuleType::kDelay);
      s.enabled = (pval(kParamDelayEnable) >= 0.5);
      s.params[dsp::slot_param::kDelayMix] = pval(kParamDelayMix);
      s.params[dsp::slot_param::kDelayTimeMs] = pval(kParamDelayTimeMs);
      s.params[dsp::slot_param::kDelayFeedback] = pval(kParamDelayFeedback);
      s.params[dsp::slot_param::kDelayMod] = pval(kParamDelayMod);
      s.params[dsp::slot_param::kDelayLowCutHz] = pval(kParamDelayLowCutHz);
      s.params[dsp::slot_param::kDelayHiCutHz] = pval(kParamDelayHiCutHz);
      const int sv = static_cast<int>(std::floor(pval(kParamDelaySync) + 0.5));
      s.toggles[0] = (sv > 0);
      if (sv > 0) s.params[dsp::slot_param::kDelaySyncDiv] = static_cast<double>(sv);
      s.toggles[1] = (pval(kParamDelayPingPong) >= 0.5);
      s.mode = static_cast<int>(std::floor(pval(kParamDelayMode) + 0.5));
    }
    {
      auto& s = add_slot(dsp::ModuleType::kReverb);
      s.enabled = (pval(kParamReverbEnable) >= 0.5);
      s.params[dsp::slot_param::kReverbMix] = pval(kParamReverbMix);
      s.params[dsp::slot_param::kReverbDecaySec] = pval(kParamReverbDecaySec);
      s.params[dsp::slot_param::kReverbSize] = pval(kParamReverbSize);
      s.params[dsp::slot_param::kReverbPreDelayMs] = pval(kParamReverbPreDelayMs);
      s.params[dsp::slot_param::kReverbLowCutHz] = pval(kParamReverbLowCutHz);
      s.params[dsp::slot_param::kReverbHiCutHz] = pval(kParamReverbHiCutHz);
      s.params[dsp::slot_param::kReverbDamp] = pval(kParamReverbDamp);
      s.mode = static_cast<int>(std::floor(pval(kParamReverbMode) + 0.5));
      dsp::migrate_legacy_reverb_slot(s);
      s.toggles[0] = (pval(kParamReverbFreeze) >= 0.5);
    }
    if (include_eq && eq_post) push_eq();
    ch.count = n;
    ch.next_uid = uid;
    return ch;
  }

  static nlohmann::json serialize_slot_json(const dsp::ChainSlotState& s,
                                          const std::string& custom_path = {}) {
    const auto& desc = dsp::module_desc(s.type);
    nlohmann::json params = nlohmann::json::object();
    for (uint8_t i = 0; i < desc.total_param_count && i < dsp::kMaxSlotParams; ++i) {
      params[desc.params[i].key] = s.params[i];
    }
    nlohmann::json obj = {
        {"type", desc.json_type},
        {"enabled", s.enabled},
        {"mode", s.mode},
        {"seg", s.seg},
        {"params", std::move(params)},
    };
    if (s.shared_bus != 0u && !dsp::is_core_module(s.type)) {
      obj["shared_bus"] = static_cast<int>(s.shared_bus);
    }
    if (s.color_idx != 0u) {
      obj["color_idx"] = static_cast<int>(s.color_idx);
    }
    if (desc.toggle_count > 0) {
      nlohmann::json tog = nlohmann::json::array();
      for (uint8_t i = 0; i < desc.toggle_count && i < dsp::kMaxSlotToggles; ++i) {
        tog.push_back(s.toggles[i]);
      }
      obj["toggles"] = std::move(tog);
    }
    if (s.asset_idx >= 0) obj["asset_idx"] = s.asset_idx;
    if (s.asset_idx_b >= 0) obj["asset_idx_b"] = s.asset_idx_b;
    if (!custom_path.empty()) obj["custom_path"] = custom_path;
    return obj;
  }

  nlohmann::json serialize_chain_json(
      const dsp::ModularChainSnapshot& snap,
      const std::unordered_map<int32_t, std::string>* custom_paths_override = nullptr,
      const std::unordered_map<int32_t, std::string>* custom_labels_override = nullptr,
      bool is_chain_b = false) const {
    nlohmann::json arr = nlohmann::json::array();
    const auto& path_map =
        custom_paths_override ? *custom_paths_override : slot_custom_path_by_uid_;
    const auto& label_map =
        custom_labels_override ? *custom_labels_override : slot_custom_label_by_uid_;
    const bool allow_extfx = (custom_paths_override == nullptr) || is_chain_b;
    const auto& meta_arr = is_chain_b ? extfx_meta_b_ : extfx_meta_;
    auto find_p = [&](int32_t uid) -> std::string {
      auto it = path_map.find(uid);
      return (it != path_map.end()) ? it->second : std::string();
    };
    auto append_label = [&](nlohmann::json obj, const dsp::ChainSlotState& s) {
      auto it = label_map.find(s.uid);
      if (it != label_map.end() && !it->second.empty()) {
        obj["custom_label"] = it->second;
      }
      return obj;
    };
    auto append_extfx = [&](nlohmann::json obj, const dsp::ChainSlotState& s) {
      obj = append_label(std::move(obj), s);
      if (allow_extfx && s.type == dsp::ModuleType::kExternalFx && s.inst_idx < dsp::kMaxFxSlots) {
        const auto& meta = meta_arr[s.inst_idx];
        if (meta.format != extfx::ExternalPluginFormat::kNone) {
          std::string state_b64 = meta.state_b64;
          auto& mc = is_chain_b ? const_cast<dsp::DspChain&>(dsp_).modular_chain_b()
                                : const_cast<dsp::DspChain&>(dsp_).modular_chain();
          if (auto* ef = mc.ext_fx_slot(s.inst_idx)) {
            if (ef->has_backend()) {
              state_b64 = ef->save_state_base64();
            }
          }
          nlohmann::json qarr = nlohmann::json::array();
          for (size_t qk = 0; qk < extfx::kMaxQuickKnobs; ++qk) {
            qarr.push_back({
                {"bound", meta.quick_knobs[qk].bound},
                {"param_id", meta.quick_knobs[qk].param_id},
                {"label", meta.quick_knobs[qk].label},
            });
          }
          obj["ext_fx"] = {
              {"format", extfx::format_to_string(meta.format)},
              {"uid", meta.uid},
              {"name", meta.name},
              {"vendor", meta.vendor},
              {"path", meta.path},
              {"state_b64", state_b64},
              {"color_idx", static_cast<int>(meta.color_idx % 6u)},
              {"quick_knobs", std::move(qarr)},
          };
        }
      }
      return obj;
    };
    for (uint8_t i = 0; i < snap.count && i < dsp::kMaxChainItems; ++i) {
      const auto& s = snap.slots[i];
      if (s.type == dsp::ModuleType::kAmp && i + 1 < snap.count &&
          snap.slots[i + 1].type == dsp::ModuleType::kCab) {
        arr.push_back({
            {"type", "core"},
            {"amp", serialize_slot_json(s, find_p(s.uid))},
            {"cab", append_label(serialize_slot_json(snap.slots[i + 1], find_p(snap.slots[i + 1].uid)),
                                 snap.slots[i + 1])},
        });
        ++i;
      } else {
        arr.push_back(append_extfx(serialize_slot_json(s, find_p(s.uid)), s));
      }
    }
    return arr;
  }

  static bool parse_slot_object(
      const nlohmann::json& obj, dsp::ModuleType t, dsp::ModularChainSnapshot& out,
      std::array<std::string, dsp::kMaxChainItems>* out_paths = nullptr,
      std::array<extfx::ExternalSlotMeta, dsp::kMaxChainItems>* out_extfx = nullptr,
      std::array<std::string, dsp::kMaxChainItems>* out_labels = nullptr) {
    if (!obj.is_object() || out.count >= dsp::kMaxChainItems) return false;
    if (!dsp::is_core_module(t) && out.fx_count() >= dsp::kMaxFxSlots) return false;
    dsp::ChainSlotState s =
        dsp::make_default_slot(t, out.next_uid++, out.allocate_inst_idx(t),
                               obj.value("enabled", true));
    s.mode = obj.value("mode", s.mode);
    s.seg = obj.value("seg", s.seg);
    dsp::migrate_legacy_reverb_slot(s);
    s.shared_bus = dsp::is_core_module(t)
        ? 0u
        : static_cast<uint8_t>(std::clamp(obj.value("shared_bus", 0), 0, 2));
    s.color_idx = static_cast<uint8_t>(std::clamp(obj.value("color_idx", 0), 0, 6));
    s.asset_idx = obj.value("asset_idx", s.asset_idx);
    s.asset_idx_b = obj.value("asset_idx_b", s.asset_idx_b);
    const auto& desc = dsp::module_desc(t);
    bool eq_had_chug = false;
    bool delay_had_time_r = false;
    bool delay_had_sync_r = false;
    if (obj.contains("params") && obj["params"].is_object()) {
      const auto& po = obj["params"];
      if (t == dsp::ModuleType::kEq && po.contains("chug") && po["chug"].is_number()) {
        eq_had_chug = true;
      }
      if (t == dsp::ModuleType::kDelay) {
        delay_had_time_r = po.contains("timeR") && po["timeR"].is_number();
        delay_had_sync_r = po.contains("syncDivR") && po["syncDivR"].is_number();
      }
      for (uint8_t i = 0; i < desc.total_param_count && i < dsp::kMaxSlotParams; ++i) {
        if (po.contains(desc.params[i].key) && po[desc.params[i].key].is_number()) {
          const double val = po[desc.params[i].key].get<double>();
          if (std::isfinite(val)) {
            s.params[i] = std::clamp(val, desc.params[i].min_val, desc.params[i].max_val);
          }
        }
      }
    }
    if (t == dsp::ModuleType::kDelay) {
      if (!delay_had_time_r) {
        s.params[dsp::slot_param::kDelayTimeRMs] =
            std::clamp(s.params[dsp::slot_param::kDelayTimeMs] * 0.75, 40.0, 2000.0);
      }
      if (!delay_had_sync_r) {
        const int sv = static_cast<int>(std::floor(s.params[dsp::slot_param::kDelaySyncDiv] + 0.5));
        int partner = 4;  // Default partner: 1/8D
        if (sv == 4) partner = 2;       // 1/8D -> 1/8
        else if (sv == 6) partner = 5;  // 1/4D -> 1/4
        else if (sv == 9) partner = 1;  // 1/16D -> 1/16
        else if (sv == 12) partner = 7; // 1/2D -> 1/2
        s.params[dsp::slot_param::kDelaySyncDivR] = static_cast<double>(partner);
      }
    }
    if (t == dsp::ModuleType::kEq && !eq_had_chug && s.seg > 0) {
      s.params[dsp::slot_param::kEqChugAmount] = (s.seg >= 2) ? 55.0 : 30.0;
      s.seg = 0;
    }
    bool cab_had_b_toggle = false;
    if (obj.contains("toggles") && obj["toggles"].is_array()) {
      const auto& tarr = obj["toggles"];
      for (size_t i = 0; i < tarr.size() && i < dsp::kMaxSlotToggles; ++i) {
        if (tarr[i].is_boolean()) {
          s.toggles[i] = tarr[i].get<bool>();
          if (t == dsp::ModuleType::kCab && i == 2) cab_had_b_toggle = true;
        }
      }
    }
    if (t == dsp::ModuleType::kCab && !cab_had_b_toggle) {
      s.toggles[2] = (s.params[dsp::slot_param::kCabBlend] > 0.01);
    }
    if (out_paths && obj.contains("custom_path") && obj["custom_path"].is_string()) {
      (*out_paths)[out.count] = obj["custom_path"].get<std::string>();
    }
    if (out_extfx && t == dsp::ModuleType::kExternalFx && obj.contains("ext_fx") &&
        obj["ext_fx"].is_object()) {
      const auto& ef = obj["ext_fx"];
      extfx::ExternalSlotMeta meta;
      meta.format = extfx::format_from_string(ef.value("format", ""));
      meta.uid = ef.value("uid", "");
      meta.name = ef.value("name", "");
      meta.vendor = ef.value("vendor", "");
      meta.path = ef.value("path", "");
      meta.state_b64 = ef.value("state_b64", "");
      meta.color_idx = static_cast<uint8_t>(std::clamp(ef.value("color_idx", 0), 0, 5));
      if (ef.contains("quick_knobs") && ef["quick_knobs"].is_array()) {
        for (size_t qk = 0; qk < ef["quick_knobs"].size() && qk < extfx::kMaxQuickKnobs; ++qk) {
          const auto& qi = ef["quick_knobs"][qk];
          if (!qi.is_object()) continue;
          meta.quick_knobs[qk].bound = qi.value("bound", false);
          meta.quick_knobs[qk].param_id = qi.value("param_id", uint32_t{0});
          meta.quick_knobs[qk].label = qi.value("label", "");
        }
      }
      (*out_extfx)[out.count] = std::move(meta);
    }
    if (out_labels && obj.contains("custom_label") && obj["custom_label"].is_string()) {
      (*out_labels)[out.count] = obj["custom_label"].get<std::string>();
    }
    out.slots[out.count++] = s;
    return true;
  }

  static bool parse_chain_json(
      const nlohmann::json& arr, dsp::ModularChainSnapshot& out,
      std::array<std::string, dsp::kMaxChainItems>* out_paths = nullptr,
      std::array<extfx::ExternalSlotMeta, dsp::kMaxChainItems>* out_extfx = nullptr,
      std::array<std::string, dsp::kMaxChainItems>* out_labels = nullptr) {
    if (!arr.is_array()) return false;
    out = dsp::ModularChainSnapshot{};
    if (out_paths) out_paths->fill({});
    if (out_extfx) out_extfx->fill({});
    if (out_labels) out_labels->fill({});
    out.next_uid = 1;
    for (const auto& item : arr) {
      if (!item.is_object() || !item.contains("type") || !item["type"].is_string()) continue;
      const std::string tstr = item["type"].get<std::string>();
      if (tstr == "core") {
        if (item.contains("amp")) parse_slot_object(item["amp"], dsp::ModuleType::kAmp, out, out_paths, out_extfx, out_labels);
        if (item.contains("cab")) parse_slot_object(item["cab"], dsp::ModuleType::kCab, out, out_paths, out_extfx, out_labels);
      } else {
        const int ti = dsp::module_type_from_json(tstr);
        if (ti >= 0) {
          parse_slot_object(item, static_cast<dsp::ModuleType>(ti), out, out_paths, out_extfx, out_labels);
        }
      }
    }
    out.ensure_valid_core_pair();
    out.normalize_shared_bus_order();
    return arr.empty() || out.count > 0;
  }

  nlohmann::json serialize_master_preset_to_json(size_t preset_idx) const {
    if (preset_idx >= assets::kMasterPresets.size()) return nlohmann::json::object();
    if (assets::kMasterPresetEmbeddedJson[preset_idx] != nullptr) {
      const nlohmann::json ej =
          nlohmann::json::parse(assets::kMasterPresetEmbeddedJson[preset_idx], nullptr, false);
      if (ej.is_object()) return ej;
    }
    const auto& p = assets::kMasterPresets[preset_idx];
    const int amp_idx = assets::find_factory_amp_by_id(p.amp_id);
    const int cab_a_idx = assets::find_factory_ir_by_id(p.cab_a_ir_id);
    const int cab_b_idx = assets::find_factory_ir_by_id(p.cab_b_ir_id);
    std::array<double, kParamCount> vals{};
    for (size_t i = 0; i < kParamCount; ++i) vals[i] = kParamDescs[i].default_val;
    auto setv = [&](clap_id pid, double v) {
      const int idx = find_param_index(pid);
      if (idx >= 0) vals[static_cast<size_t>(idx)] = clamp_param_value(kParamDescs[static_cast<size_t>(idx)], v);
    };
    setv(kParamOutGainDb, p.out_gain_db);
    setv(kParamGateEnable, p.gate_enable ? 1.0 : 0.0);
    setv(kParamGateThresholdDb, p.gate_threshold_db);
    setv(kParamGateReleaseMs, p.gate_release_ms);
    setv(kParamGateRangeDb, p.gate_range_db);
    setv(kParamGateResponse, static_cast<double>(p.gate_response));
    setv(kParamCompEnable, p.comp_enable ? 1.0 : 0.0);
    setv(kParamCompAmount, p.comp_amount);
    setv(kParamCompMix, p.comp_mix);
    setv(kParamCompLevelDb, p.comp_level_db);
    setv(kParamCompAttack, static_cast<double>(p.comp_attack));
    setv(kParamCompModel, static_cast<double>(p.comp_model));
    setv(kParamDriveEnable, p.drive_enable ? 1.0 : 0.0);
    setv(kParamDriveAmount, p.drive_amount);
    setv(kParamDriveTone, p.drive_tone);
    setv(kParamDriveAttack, static_cast<double>(p.drive_attack));
    setv(kParamDriveLevelDb, p.drive_level_db);
    setv(kParamDriveBrightDb, p.drive_bright_db);
    setv(kParamDriveMode, static_cast<double>(p.drive_mode));
    setv(kParamAmpEnable, p.amp_enable ? 1.0 : 0.0);
    setv(kParamAmpGain, p.amp_gain);
    setv(kParamAmpBass, p.amp_bass);
    setv(kParamAmpMid, p.amp_mid);
    setv(kParamAmpTreble, p.amp_treble);
    setv(kParamAmpTight, p.amp_tight);
    setv(kParamAmpPresence, p.amp_presence);
    setv(kParamAmpMasterDb, p.amp_master_db);
    if (amp_idx >= 0) setv(kParamAmpModel, static_cast<double>(amp_idx));
    setv(kParamCabEnable, p.cab_enable ? 1.0 : 0.0);
    setv(kParamCabBlend, p.cab_blend);
    setv(kParamCabLowCutHz, p.cab_low_cut_hz);
    setv(kParamCabHiCutHz, p.cab_hi_cut_hz);
    setv(kParamCabRoom, p.cab_room_pct);
    setv(kParamCabPhaseB, p.cab_phase_b ? 1.0 : 0.0);
    if (cab_a_idx >= 0) setv(kParamCabAIr, static_cast<double>(cab_a_idx));
    if (cab_b_idx >= 0) setv(kParamCabBIr, static_cast<double>(cab_b_idx));
    setv(kParamCabAlign, 1.0);
    setv(kParamEqEnable, p.eq_enable ? 1.0 : 0.0);
    setv(kParamEqPostFx, p.eq_post_fx ? 1.0 : 0.0);
    setv(kParamEqChugMode, p.eq_chug_pct);
    for (size_t b = 0; b < 6; ++b) setv(kParamEqBand0 + static_cast<clap_id>(b), p.eq_bands[b]);
    setv(kParamDelayEnable, p.delay_enable ? 1.0 : 0.0);
    setv(kParamDelayMix, p.delay_mix);
    setv(kParamDelayTimeMs, p.delay_time_ms);
    setv(kParamDelayFeedback, p.delay_feedback);
    setv(kParamDelaySync, static_cast<double>(p.delay_sync));
    setv(kParamDelayPingPong, p.delay_ping_pong ? 1.0 : 0.0);
    setv(kParamDelayMode, static_cast<double>(p.delay_mode));
    setv(kParamDelayMod, p.delay_mod);
    setv(kParamDelayLowCutHz, p.delay_low_cut_hz);
    setv(kParamDelayHiCutHz, p.delay_hi_cut_hz);
    setv(kParamReverbEnable, p.reverb_enable ? 1.0 : 0.0);
    setv(kParamReverbMix, p.reverb_mix);
    setv(kParamReverbSize, p.reverb_size);
    setv(kParamReverbDecaySec, p.reverb_decay_s);
    setv(kParamReverbPreDelayMs, p.reverb_pre_delay_ms);
    setv(kParamReverbDamp, p.reverb_damp);
    setv(kParamReverbMode, static_cast<double>(p.reverb_mode));
    setv(kParamReverbLowCutHz, p.reverb_low_cut_hz);
    setv(kParamReverbHiCutHz, p.reverb_hi_cut_hz);

    nlohmann::json params_obj = nlohmann::json::object();
    for (size_t i = 0; i < kParamCount; ++i) params_obj[kParamDescs[i].json_key] = vals[i];
    const char* ffolder = "Distortion";
    const char* ftag = "high";
    if (p.category == assets::AssetCategory::kCrunch) { ffolder = "Crunch"; ftag = "amber"; }
    else if (p.category == assets::AssetCategory::kLead) { ffolder = "Lead"; ftag = "lead"; }
    else if (p.category == assets::AssetCategory::kClean) { ffolder = "Clean"; ftag = "emerald"; }
    else if (p.category == assets::AssetCategory::kSpecial) { ffolder = "Special"; ftag = "special"; }

    nlohmann::json out_j = {
        {"version", 4},
        {"schema_version", 2},
        {"active_preset_id", std::string("factory:") + p.load_key},
        {"active_preset_name", p.name},
        {"active_preset_folder", ffolder},
        {"active_preset_tag", ftag},
        {"preset_dirty", false},
        {"amp_model_id", p.amp_id},
        {"cab_a_ir_id", p.cab_a_ir_id},
        {"cab_b_ir_id", p.cab_b_ir_id},
        {"drive_preset_id", p.drive_preset_id},
        {"cab_preset_id", p.cab_preset_id},
        {"delay_preset_id", p.delay_preset_id},
        {"reverb_preset_id", p.reverb_preset_id},
        {"params", std::move(params_obj)},
    };
    dsp::ModularChainSnapshot special_chain{};
    if (assets::build_special_preset_chain(preset_idx, special_chain)) {
      out_j["chain"] = serialize_chain_json(special_chain);
    }
    return out_j;
  }

  // Must be called with asset_mutex_ locked.
  nlohmann::json serialize_core_state_to_json_locked() {
    flush_rt_legacy_into_chain_locked();
    nlohmann::json params_obj = nlohmann::json::object();
    for (size_t i = 0; i < kParamCount; ++i) {
      params_obj[kParamDescs[i].json_key] =
          param_values_[i].load(std::memory_order_relaxed);
    }

    const size_t amp_idx = param_index_clamped(kParamAmpModel, assets::factory_amp_count());
    const size_t cab_a_idx = param_index_clamped(kParamCabAIr, assets::factory_ir_count());
    const size_t cab_b_idx = param_index_clamped(kParamCabBIr, assets::factory_ir_count());

    std::string comp_path;
    std::string drive_path;
    std::string nam_path;
    std::string cab_a_path;
    std::string cab_b_path;
    std::string rev_path;
    const uint8_t ext_mask = ext_path_active_mask_.load(std::memory_order_acquire);
    if (ext_mask & kDirtyCompNam) comp_path = comp_nam_path_;
    if (ext_mask & kDirtyDriveNam) drive_path = drive_nam_path_;
    if (ext_mask & kDirtyAmp) nam_path = nam_model_path_;
    if (ext_mask & kDirtyCabA) cab_a_path = cab_a_ir_path_;
    if (ext_mask & kDirtyCabB) cab_b_path = cab_b_ir_path_;
    if (ext_mask & kDirtyReverbIr) rev_path = reverb_ir_path_;

    nlohmann::json j = {
        {"version", 4},
        {"master_bpm", static_cast<double>(dsp_.metronome().bpm())},
        {"tempo_follow_host", tempo_follow_host_.load(std::memory_order_relaxed)},
        {"time_sig_num", dsp_.metronome().time_sig_num()},
        {"time_sig_den", dsp_.metronome().time_sig_den()},
        {"metronome_rhythm", dsp_.metronome().rhythm()},
        {"metronome_beat_states", dsp_.metronome().beat_states()},
        {"output_mono_check", dsp_.output_mono_check()},
        {"output_dim_12db", dsp_.output_dim_12db()},
        {"schema_version", 2},
        {"active_preset_id", active_preset_id_},
        {"active_preset_name", active_preset_name_},
        {"active_preset_folder", active_preset_folder_},
        {"active_preset_tag", active_preset_tag_},
        {"preset_dirty", preset_dirty_.load(std::memory_order_relaxed)},
        {"amp_model_id", assets::factory_amp(amp_idx).id},
        {"cab_a_ir_id", assets::factory_ir(cab_a_idx).id},
        {"cab_b_ir_id", assets::factory_ir(cab_b_idx).id},
        {"drive_preset_id", drive_preset_id_},
        {"cab_preset_id", cab_preset_id_},
        {"delay_preset_id", delay_preset_id_},
        {"reverb_preset_id", reverb_preset_id_},
        {"params", std::move(params_obj)},
        {"chain", serialize_chain_json(chain_snap_)},
        {"comp_nam_path", comp_path},
        {"drive_nam_path", drive_path},
        {"nam_model_path", nam_path},
        {"cab_a_ir_path", cab_a_path},
        {"cab_b_ir_path", cab_b_path},
        {"reverb_ir_path", rev_path},
        {"lock_input", lock_input_.load(std::memory_order_relaxed)},
        {"lock_gate", lock_gate_.load(std::memory_order_relaxed)},
        {"lock_output", lock_output_.load(std::memory_order_relaxed)},
        {"lock_transpose", lock_transpose_.load(std::memory_order_relaxed)},
        {"lock_doubler", lock_doubler_.load(std::memory_order_relaxed)},
    };
    const bool dual_on = is_dual_enabled_atomic();
    j["dual_enabled"] = dual_on;
    j["dual_split_mode"] =
        std::clamp(static_cast<int>(std::lround(param_val_atomic(kParamDualSplitMode))), 0, 3);
    j["chain_b_initialized"] = chain_b_initialized_;
    if (chain_b_initialized_ && chain_b_snap_.count >= 2) {
      int32_t amp_b_i = 0;
      int32_t cab_b_a_i = 0;
      int32_t cab_b_b_i = 0;
      if (const int ai = chain_b_snap_.find_first_index(dsp::ModuleType::kAmp); ai >= 0) {
        amp_b_i = std::max<int32_t>(0, chain_b_snap_.slots[static_cast<size_t>(ai)].asset_idx);
      }
      if (const int ci = chain_b_snap_.find_first_index(dsp::ModuleType::kCab); ci >= 0) {
        cab_b_a_i = std::max<int32_t>(0, chain_b_snap_.slots[static_cast<size_t>(ci)].asset_idx);
        cab_b_b_i = std::max<int32_t>(0, chain_b_snap_.slots[static_cast<size_t>(ci)].asset_idx_b);
      }
      if (assets::factory_amp_count() > 0) {
        const size_t safe_a =
            std::min(static_cast<size_t>(amp_b_i), assets::factory_amp_count() - 1);
        j["amp_b_model_id"] = assets::factory_amp(safe_a).id;
      }
      if (assets::factory_ir_count() > 0) {
        const size_t safe_ca =
            std::min(static_cast<size_t>(cab_b_a_i), assets::factory_ir_count() - 1);
        const size_t safe_cb =
            std::min(static_cast<size_t>(cab_b_b_i), assets::factory_ir_count() - 1);
        j["cab_b_a_ir_id"] = assets::factory_ir(safe_ca).id;
        j["cab_b_b_ir_id"] = assets::factory_ir(safe_cb).id;
      }
      j["chain_b"] = serialize_chain_json(chain_b_snap_, &slot_b_custom_path_by_uid_,
                                          &slot_b_custom_label_by_uid_, true);
      j["comp_b_nam_path"] = comp_b_nam_path_;
      j["drive_b_nam_path"] = drive_b_nam_path_;
      j["nam_b_model_path"] = nam_b_model_path_;
      j["cab_b_a_ir_path"] = cab_b_a_ir_path_;
      j["cab_b_b_ir_path"] = cab_b_b_ir_path_;
      j["reverb_b_ir_path"] = reverb_b_ir_path_;
    }
    return j;
  }

  static nlohmann::json serialize_scene_slots_json(const std::vector<ui::SceneSlotSnapshot>& slots) {
    nlohmann::json slots_arr = nlohmann::json::array();
    for (const auto& ss : slots) {
      nlohmann::json params_arr = nlohmann::json::array();
      for (size_t pi = 0; pi < dsp::kMaxSlotParams; ++pi) {
        params_arr.push_back(ss.params[pi]);
      }
      nlohmann::json sobj = {
          {"uid", ss.uid},
          {"type", dsp::module_desc(static_cast<dsp::ModuleType>(ss.type)).json_type},
          {"enabled", ss.enabled},
          {"mode", ss.mode},
          {"seg", ss.seg},
          {"toggles", {ss.toggles[0], ss.toggles[1], ss.toggles[2]}},
          {"params", std::move(params_arr)},
      };
      if (ss.shared_bus != 0u) sobj["shared_bus"] = static_cast<int>(ss.shared_bus);
      if (ss.color_idx != 0u) sobj["color_idx"] = static_cast<int>(ss.color_idx);
      if (ss.asset_idx != 0) sobj["asset_idx"] = ss.asset_idx;
      if (ss.asset_idx_b != 0) sobj["asset_idx_b"] = ss.asset_idx_b;
      if (!ss.custom_path.empty()) sobj["custom_path"] = ss.custom_path;
      if (!ss.ext_fx_state_b64.empty()) sobj["ext_fx_state_b64"] = ss.ext_fx_state_b64;
      slots_arr.push_back(std::move(sobj));
    }
    return slots_arr;
  }

  static void parse_scene_slots_json(const nlohmann::json& arr,
                                     std::vector<ui::SceneSlotSnapshot>& out_slots) {
    if (!arr.is_array()) return;
    for (const auto& js : arr) {
      if (!js.is_object()) continue;
      ui::SceneSlotSnapshot ss{};
      ss.uid = js.value("uid", 0);
      if (js.contains("type") && js["type"].is_string()) {
        const int ti = dsp::module_type_from_json(js["type"].get<std::string>());
        if (ti >= 0) ss.type = static_cast<uint8_t>(ti);
      } else if (js.contains("type") && js["type"].is_number_integer()) {
        ss.type = static_cast<uint8_t>(std::clamp(js["type"].get<int>(), 0, 255));
      }
      ss.enabled = js.value("enabled", true);
      ss.mode = js.value("mode", 0);
      ss.seg = js.value("seg", 0);
      if (ss.type == static_cast<uint8_t>(dsp::ModuleType::kReverb)) {
        if (ss.mode == 7) {
          ss.seg = 1;
          ss.mode = 0;
        }
        ss.seg = std::clamp(ss.seg, 0, 1);
        ss.mode = std::clamp(ss.mode, 0, 6);
      }
      ss.asset_idx = js.value("asset_idx", 0);
      ss.asset_idx_b = js.value("asset_idx_b", 0);
      ss.custom_path = js.value("custom_path", std::string());
      ss.ext_fx_state_b64 = js.value("ext_fx_state_b64", std::string());
      ss.shared_bus = static_cast<uint8_t>(std::clamp(js.value("shared_bus", 0), 0, 2));
      ss.color_idx = static_cast<uint8_t>(std::clamp(js.value("color_idx", 0), 0, 6));
      if (js.contains("toggles") && js["toggles"].is_array()) {
        const auto& tarr = js["toggles"];
        for (size_t ti = 0; ti < tarr.size() && ti < dsp::kMaxSlotToggles; ++ti) {
          if (tarr[ti].is_boolean()) ss.toggles[ti] = tarr[ti].get<bool>();
        }
      }
      if (js.contains("params") && js["params"].is_array()) {
        for (size_t pi = 0; pi < js["params"].size() && pi < dsp::kMaxSlotParams; ++pi) {
          if (js["params"][pi].is_number()) {
            const double v = js["params"][pi].get<double>();
            if (std::isfinite(v)) ss.params[pi] = v;
          }
        }
      }
      if (ss.type == static_cast<uint8_t>(dsp::ModuleType::kDelay)) {
        if (ss.params[dsp::slot_param::kDelayTimeRMs] < 40.0) {
          ss.params[dsp::slot_param::kDelayTimeRMs] =
              std::clamp(ss.params[dsp::slot_param::kDelayTimeMs] * 0.75, 40.0, 2000.0);
        }
        if (ss.params[dsp::slot_param::kDelaySyncDivR] < 1.0) {
          const int sv = static_cast<int>(std::floor(ss.params[dsp::slot_param::kDelaySyncDiv] + 0.5));
          int partner = 4;
          if (sv == 4) partner = 2;
          else if (sv == 6) partner = 5;
          else if (sv == 9) partner = 1;
          else if (sv == 12) partner = 7;
          ss.params[dsp::slot_param::kDelaySyncDivR] = static_cast<double>(partner);
        }
      }
      out_slots.push_back(std::move(ss));
    }
  }

  static nlohmann::json serialize_scene_json(const ui::RigScene& sc) {
    nlohmann::json out = {
        {"populated", sc.populated},
        {"name", sc.name},
        {"gate_enable", sc.gate_enable},
        {"gate_threshold_db", sc.gate_threshold_db},
        {"gate_response", sc.gate_response},
        {"gate_release_ms", sc.gate_release_ms},
        {"gate_range_db", sc.gate_range_db},
        {"doubler_on", sc.doubler_on},
        {"doubler_spread_ms", sc.doubler_spread_ms},
        {"input_mode", sc.input_mode},
        {"input_gain_db", sc.input_gain_db},
        {"out_gain_db", sc.out_gain_db},
        {"transpose_st", sc.transpose_st},
        {"slots", serialize_scene_slots_json(sc.slots)},
        {"dual_enabled", sc.dual_enabled},
        {"split_mode", sc.split_mode},
        {"mix_a_level_db", sc.mix_a_level_db},
        {"mix_a_pan", sc.mix_a_pan},
        {"mix_a_delay_ms", sc.mix_a_delay_ms},
        {"mix_a_phase", sc.mix_a_phase},
        {"mix_a_mute", sc.mix_a_mute},
        {"mix_a_solo", sc.mix_a_solo},
        {"mix_b_level_db", sc.mix_b_level_db},
        {"mix_b_pan", sc.mix_b_pan},
        {"mix_b_delay_ms", sc.mix_b_delay_ms},
        {"mix_b_phase", sc.mix_b_phase},
        {"mix_b_mute", sc.mix_b_mute},
        {"mix_b_solo", sc.mix_b_solo},
        {"mix_fader_link", sc.mix_fader_link},
        {"mix_mono_check", sc.mix_mono_check},
        {"mix_blend", sc.mix_blend},
    };
    if (sc.has_rig_assets) {
      out["has_rig_assets"] = true;
      if (!sc.custom_amp_nam_path.empty()) out["custom_amp_nam_path"] = sc.custom_amp_nam_path;
      if (!sc.custom_cab_a_ir_path.empty()) out["custom_cab_a_ir_path"] = sc.custom_cab_a_ir_path;
      if (!sc.custom_cab_b_ir_path.empty()) out["custom_cab_b_ir_path"] = sc.custom_cab_b_ir_path;
      if (!sc.custom_reverb_ir_path.empty()) out["custom_reverb_ir_path"] = sc.custom_reverb_ir_path;
      if (sc.amp_is_full_rig) out["amp_is_full_rig"] = true;
      if (!sc.custom_b_amp_nam_path.empty()) out["custom_b_amp_nam_path"] = sc.custom_b_amp_nam_path;
      if (!sc.custom_b_cab_a_ir_path.empty()) out["custom_b_cab_a_ir_path"] = sc.custom_b_cab_a_ir_path;
      if (!sc.custom_b_cab_b_ir_path.empty()) out["custom_b_cab_b_ir_path"] = sc.custom_b_cab_b_ir_path;
      if (!sc.custom_b_reverb_ir_path.empty()) out["custom_b_reverb_ir_path"] = sc.custom_b_reverb_ir_path;
      if (sc.amp_b_is_full_rig) out["amp_b_is_full_rig"] = true;
    }
    if (!sc.slots_b.empty()) {
      out["slots_b"] = serialize_scene_slots_json(sc.slots_b);
    }
    return out;
  }

  static void parse_scene_json(const nlohmann::json& sj, int idx, ui::RigScene& out) {
    out = ui::RigScene{};
    out.name = sj.value("name", "Scene " + std::to_string(idx + 1));
    if (out.name.empty()) out.name = "Scene " + std::to_string(idx + 1);
    out.populated = sj.value("populated", idx == 0);
    out.gate_enable = sj.value("gate_enable", true);
    out.gate_threshold_db = sj.value("gate_threshold_db", -56.0);
    out.gate_response = sj.value("gate_response", 1.0);
    out.gate_release_ms = sj.value("gate_release_ms", 55.0);
    out.gate_range_db = sj.value("gate_range_db", -85.0);
    out.doubler_on = sj.value("doubler_on", false);
    out.doubler_spread_ms = sj.value("doubler_spread_ms", 12.0);
    out.input_mode = std::clamp(sj.value("input_mode", 0), 0, 1);
    out.input_gain_db = sj.value("input_gain_db", 0.0);
    out.out_gain_db = sj.value("out_gain_db", 0.0);
    out.transpose_st = sj.value("transpose_st", 0.0);
    out.dual_enabled = sj.value("dual_enabled", false);
    out.split_mode = std::clamp(sj.value("split_mode", 0), 0, 3);
    out.mix_a_level_db = std::clamp(sj.value("mix_a_level_db", 0.0), -60.0, 12.0);
    out.mix_a_pan = std::clamp(sj.value("mix_a_pan", -100.0), -100.0, 100.0);
    out.mix_a_delay_ms = std::clamp(sj.value("mix_a_delay_ms", 0.0), 0.0, 40.0);
    out.mix_a_phase = sj.value("mix_a_phase", false);
    out.mix_a_mute = sj.value("mix_a_mute", false);
    out.mix_a_solo = sj.value("mix_a_solo", false);
    out.mix_b_level_db = std::clamp(sj.value("mix_b_level_db", 0.0), -60.0, 12.0);
    out.mix_b_pan = std::clamp(sj.value("mix_b_pan", 100.0), -100.0, 100.0);
    out.mix_b_delay_ms = std::clamp(sj.value("mix_b_delay_ms", 0.0), 0.0, 40.0);
    out.mix_b_phase = sj.value("mix_b_phase", false);
    out.mix_b_mute = sj.value("mix_b_mute", false);
    out.mix_b_solo = sj.value("mix_b_solo", false);
    out.mix_fader_link = sj.value("mix_fader_link", false);
    out.mix_mono_check = sj.value("mix_mono_check", false);
    out.mix_blend = std::clamp(sj.value("mix_blend", 50.0), 0.0, 100.0);
    out.has_rig_assets = sj.value("has_rig_assets", false);
    out.custom_amp_nam_path = sj.value("custom_amp_nam_path", std::string());
    out.custom_cab_a_ir_path = sj.value("custom_cab_a_ir_path", std::string());
    out.custom_cab_b_ir_path = sj.value("custom_cab_b_ir_path", std::string());
    out.custom_reverb_ir_path = sj.value("custom_reverb_ir_path", std::string());
    out.amp_is_full_rig = sj.value("amp_is_full_rig", false);
    out.custom_b_amp_nam_path = sj.value("custom_b_amp_nam_path", std::string());
    out.custom_b_cab_a_ir_path = sj.value("custom_b_cab_a_ir_path", std::string());
    out.custom_b_cab_b_ir_path = sj.value("custom_b_cab_b_ir_path", std::string());
    out.custom_b_reverb_ir_path = sj.value("custom_b_reverb_ir_path", std::string());
    out.amp_b_is_full_rig = sj.value("amp_b_is_full_rig", false);
    if (sj.contains("slots")) parse_scene_slots_json(sj["slots"], out.slots);
    if (sj.contains("slots_b")) parse_scene_slots_json(sj["slots_b"], out.slots_b);
  }

  void extract_scene_from_legacy_json_locked(const nlohmann::json& lj,
                                             int scene_idx,
                                             ui::RigScene& out) const {
    out = ui::RigScene{};
    out.populated = true;
    out.name = "Scene " + std::to_string(scene_idx + 1);
    auto pval = [&](clap_id pid) -> double {
      const int pi = find_param_index(pid);
      return (pi >= 0) ? param_values_[static_cast<size_t>(pi)].load(std::memory_order_relaxed) : 0.0;
    };
    out.gate_enable = (pval(kParamGateEnable) >= 0.5);
    out.gate_threshold_db = pval(kParamGateThresholdDb);
    out.gate_response = pval(kParamGateResponse);
    out.input_gain_db = pval(kParamInputGainDb);
    out.out_gain_db = pval(kParamOutGainDb);
    out.transpose_st = pval(kParamTransposeSt);
    if (lj.contains("params") && lj["params"].is_object()) {
      const auto& po = lj["params"];
      auto read_p = [&](clap_id pid, double& dst) {
        const int pi = find_param_index(pid);
        if (pi >= 0 && po.contains(kParamDescs[static_cast<size_t>(pi)].json_key) &&
            po[kParamDescs[static_cast<size_t>(pi)].json_key].is_number()) {
          dst = clamp_param_value(kParamDescs[static_cast<size_t>(pi)],
                                  po[kParamDescs[static_cast<size_t>(pi)].json_key].get<double>());
        }
      };
      double ge = out.gate_enable ? 1.0 : 0.0;
      read_p(kParamGateEnable, ge);
      out.gate_enable = (ge >= 0.5);
      read_p(kParamGateThresholdDb, out.gate_threshold_db);
      read_p(kParamGateResponse, out.gate_response);
      read_p(kParamInputGainDb, out.input_gain_db);
      read_p(kParamOutGainDb, out.out_gain_db);
      read_p(kParamTransposeSt, out.transpose_st);
    }

    dsp::ModularChainSnapshot tmp_chain{};
    bool has_tmp = false;
    if (lj.contains("chain") && lj["chain"].is_array()) {
      has_tmp = parse_chain_json(lj["chain"], tmp_chain);
    }
    std::array<int, 32> live_occ{};
    for (uint8_t i = 0; i < chain_snap_.count && i < dsp::kMaxChainItems; ++i) {
      const auto& cs = chain_snap_.slots[i];
      const int ti = static_cast<int>(cs.type);
      const int occ = (ti >= 0 && ti < 32) ? live_occ[static_cast<size_t>(ti)]++ : 0;
      ui::SceneSlotSnapshot ss{};
      ss.uid = cs.uid;
      ss.type = static_cast<uint8_t>(cs.type);
      ss.enabled = cs.enabled;
      ss.mode = cs.mode;
      ss.seg = cs.seg;
      ss.toggles = cs.toggles;
      ss.params = cs.params;
      if (has_tmp) {
        int seen = 0;
        for (uint8_t j = 0; j < tmp_chain.count && j < dsp::kMaxChainItems; ++j) {
          if (tmp_chain.slots[j].type == cs.type) {
            if (seen == occ) {
              ss.enabled = tmp_chain.slots[j].enabled;
              ss.mode = tmp_chain.slots[j].mode;
              ss.seg = tmp_chain.slots[j].seg;
              ss.toggles = tmp_chain.slots[j].toggles;
              ss.params = tmp_chain.slots[j].params;
              break;
            }
            ++seen;
          }
        }
      }
      out.slots.push_back(std::move(ss));
    }
  }

  // Must be called with asset_mutex_ locked.
  void capture_live_scene_locked(int idx) {
    if (idx < 0 || idx >= ui::kNumScenes) return;
    flush_rt_legacy_into_chain_locked();
    auto& sc = scenes_[static_cast<size_t>(idx)];
    if (sc.name.empty()) sc.name = "Scene " + std::to_string(idx + 1);
    sc.populated = true;
    auto pval = [&](clap_id pid) -> double {
      const int pi = find_param_index(pid);
      return (pi >= 0) ? param_values_[static_cast<size_t>(pi)].load(std::memory_order_relaxed) : 0.0;
    };
    sc.gate_enable = (pval(kParamGateEnable) >= 0.5);
    sc.gate_threshold_db = pval(kParamGateThresholdDb);
    sc.gate_response = pval(kParamGateResponse);
    sc.gate_release_ms = pval(kParamGateReleaseMs);
    sc.gate_range_db = pval(kParamGateRangeDb);
    sc.doubler_on = (pval(kParamDoublerOn) >= 0.5);
    sc.doubler_spread_ms = pval(kParamDoublerSpreadMs);
    sc.input_mode = std::clamp(static_cast<int>(std::lround(pval(kParamInputMode))), 0, 1);
    sc.input_gain_db = pval(kParamInputGainDb);
    sc.out_gain_db = pval(kParamOutGainDb);
    sc.transpose_st = pval(kParamTransposeSt);
    sc.dual_enabled = (pval(kParamDualEnable) >= 0.5);
    sc.split_mode = std::clamp(static_cast<int>(std::lround(pval(kParamDualSplitMode))), 0, 3);
    sc.mix_a_level_db = pval(kParamMixALevelDb);
    sc.mix_a_pan = pval(kParamMixAPan);
    sc.mix_a_delay_ms = pval(kParamMixADelayMs);
    sc.mix_a_phase = (pval(kParamMixAPhase) >= 0.5);
    sc.mix_a_mute = (pval(kParamMixAMute) >= 0.5);
    sc.mix_a_solo = (pval(kParamMixASolo) >= 0.5);
    sc.mix_b_level_db = pval(kParamMixBLevelDb);
    sc.mix_b_pan = pval(kParamMixBPan);
    sc.mix_b_delay_ms = pval(kParamMixBDelayMs);
    sc.mix_b_phase = (pval(kParamMixBPhase) >= 0.5);
    sc.mix_b_mute = (pval(kParamMixBMute) >= 0.5);
    sc.mix_b_solo = (pval(kParamMixBSolo) >= 0.5);
    sc.mix_fader_link = (pval(kParamMixFaderLink) >= 0.5);
    sc.mix_mono_check = (pval(kParamMixMonoCheck) >= 0.5);
    sc.mix_blend = pval(kParamMixBlend);
    const uint8_t ext_mask = ext_path_active_mask_.load(std::memory_order_acquire);
    sc.has_rig_assets = true;
    sc.custom_amp_nam_path = (ext_mask & kDirtyAmp) ? nam_model_path_ : std::string();
    sc.custom_cab_a_ir_path = (ext_mask & kDirtyCabA) ? cab_a_ir_path_ : std::string();
    sc.custom_cab_b_ir_path = (ext_mask & kDirtyCabB) ? cab_b_ir_path_ : std::string();
    sc.custom_reverb_ir_path = (ext_mask & kDirtyReverbIr) ? reverb_ir_path_ : std::string();
    sc.amp_is_full_rig = amp_is_full_rig_;
    sc.custom_b_amp_nam_path = nam_b_model_path_;
    sc.custom_b_cab_a_ir_path = cab_b_a_ir_path_;
    sc.custom_b_cab_b_ir_path = cab_b_b_ir_path_;
    sc.custom_b_reverb_ir_path = reverb_b_ir_path_;
    sc.amp_b_is_full_rig = amp_b_is_full_rig_;
    auto fill_slots = [this](const dsp::ModularChainSnapshot& snap,
                             const std::unordered_map<int32_t, std::string>& custom_map,
                             std::vector<ui::SceneSlotSnapshot>& dst) {
      dst.clear();
      dst.reserve(snap.count);
      for (uint8_t i = 0; i < snap.count && i < dsp::kMaxChainItems; ++i) {
        const auto& s = snap.slots[i];
        ui::SceneSlotSnapshot ss{};
        ss.uid = s.uid;
        ss.type = static_cast<uint8_t>(s.type);
        ss.shared_bus = s.shared_bus;
        ss.enabled = s.enabled;
        ss.mode = s.mode;
        ss.seg = s.seg;
        ss.asset_idx = s.asset_idx;
        ss.asset_idx_b = s.asset_idx_b;
        ss.color_idx = s.color_idx;
        auto cit = custom_map.find(s.uid);
        if (cit != custom_map.end()) ss.custom_path = cit->second;
        if (s.type == dsp::ModuleType::kExternalFx && s.inst_idx < dsp::kMaxFxSlots) {
          if (auto* ef = const_cast<dsp::DspChain&>(dsp_).modular_chain().ext_fx_slot(s.inst_idx)) {
            if (ef->has_backend()) {
              ss.ext_fx_state_b64 = ef->save_state_base64();
              // U20: Keep cached meta state in sync so returning to Scene 1 never skips restore
              if (&snap == &chain_snap_) {
                extfx_meta_[s.inst_idx].state_b64 = ss.ext_fx_state_b64;
              }
            }
          }
        }
        ss.toggles = s.toggles;
        ss.params = s.params;
        dst.push_back(std::move(ss));
      }
    };
    fill_slots(chain_snap_, slot_custom_path_by_uid_, sc.slots);
    if (chain_b_initialized_) {
      fill_slots(chain_b_snap_, slot_b_custom_path_by_uid_, sc.slots_b);
    } else {
      sc.slots_b.clear();
    }
  }

  // Gapless scene switch: ONLY updates slot params/bypass/toggles & globals, never reloads assets/plugins.
  // Must be called with asset_mutex_ locked.
  void apply_scene_locked(int idx) {
    if (idx < 0 || idx >= ui::kNumScenes) return;
    const auto& sc = scenes_[static_cast<size_t>(idx)];

    auto apply_global = [&](clap_id pid, double val, bool check_lock) {
      if (check_lock && is_param_locked(pid)) return;
      const int pi = find_param_index(pid);
      if (pi < 0) return;
      const double clamped = clamp_param_value(kParamDescs[static_cast<size_t>(pi)], val);
      param_values_[static_cast<size_t>(pi)].store(clamped, std::memory_order_relaxed);
      dsp_.set_param(pid, clamped);
      ui_queue_.push({UiEvent::Kind::kValue, pid, clamped});
    };
    apply_global(kParamInputGainDb, sc.input_gain_db, true);
    apply_global(kParamInputMode, static_cast<double>(sc.input_mode), true);
    apply_global(kParamGateEnable, sc.gate_enable ? 1.0 : 0.0, true);
    apply_global(kParamGateThresholdDb, sc.gate_threshold_db, true);
    apply_global(kParamGateResponse, sc.gate_response, true);
    apply_global(kParamGateReleaseMs, sc.gate_release_ms, true);
    apply_global(kParamGateRangeDb, sc.gate_range_db, true);
    apply_global(kParamDoublerOn, sc.doubler_on ? 1.0 : 0.0, true);
    apply_global(kParamDoublerSpreadMs, sc.doubler_spread_ms, true);
    apply_global(kParamOutGainDb, sc.out_gain_db, true);
    apply_global(kParamTransposeSt, sc.transpose_st, true);

    if (sc.dual_enabled && !chain_b_initialized_) {
      clone_chain_a_to_b_locked();
    }
    apply_global(kParamDualEnable, sc.dual_enabled ? 1.0 : 0.0, false);
    apply_global(kParamDualSplitMode, static_cast<double>(sc.split_mode), false);
    apply_global(kParamMixALevelDb, sc.mix_a_level_db, false);
    apply_global(kParamMixAPan, sc.mix_a_pan, false);
    apply_global(kParamMixADelayMs, sc.mix_a_delay_ms, false);
    apply_global(kParamMixAPhase, sc.mix_a_phase ? 1.0 : 0.0, false);
    apply_global(kParamMixAMute, sc.mix_a_mute ? 1.0 : 0.0, false);
    apply_global(kParamMixASolo, sc.mix_a_solo ? 1.0 : 0.0, false);
    apply_global(kParamMixBLevelDb, sc.mix_b_level_db, false);
    apply_global(kParamMixBPan, sc.mix_b_pan, false);
    apply_global(kParamMixBDelayMs, sc.mix_b_delay_ms, false);
    apply_global(kParamMixBPhase, sc.mix_b_phase ? 1.0 : 0.0, false);
    apply_global(kParamMixBMute, sc.mix_b_mute ? 1.0 : 0.0, false);
    apply_global(kParamMixBSolo, sc.mix_b_solo ? 1.0 : 0.0, false);
    apply_global(kParamMixFaderLink, sc.mix_fader_link ? 1.0 : 0.0, false);
    apply_global(kParamMixMonoCheck, sc.mix_mono_check ? 1.0 : 0.0, false);
    apply_global(kParamMixBlend, sc.mix_blend, false);
    if (!sc.dual_enabled && active_edit_chain_ != 0) {
      active_edit_chain_ = 0;
    }

    auto match_scene_slot = [](const dsp::ModularChainSnapshot& snap,
                               const std::vector<ui::SceneSlotSnapshot>& sc_slots,
                               uint8_t ci) -> const ui::SceneSlotSnapshot* {
      const auto& s = snap.slots[ci];
      for (const auto& candidate : sc_slots) {
        if (candidate.uid != 0 && candidate.uid == s.uid) return &candidate;
      }
      int target_occ = 0;
      for (uint8_t j = 0; j < ci; ++j) {
        if (snap.slots[j].type == s.type) ++target_occ;
      }
      int seen = 0;
      for (const auto& candidate : sc_slots) {
        if (candidate.type == static_cast<uint8_t>(s.type)) {
          if (seen == target_occ) return &candidate;
          ++seen;
        }
      }
      return nullptr;
    };

    std::array<bool, 32> synced_first{};
    bool any_slot_asset_reloaded = false;
    for (uint8_t ci = 0; ci < chain_snap_.count && ci < dsp::kMaxChainItems; ++ci) {
      auto& s = chain_snap_.slots[ci];
      const ui::SceneSlotSnapshot* match = match_scene_slot(chain_snap_, sc.slots, ci);
      if (!match) {
        // U10: A non-core FX pedal added in another Scene should be bypassed in this populated Scene
        if (!dsp::is_core_module(s.type)) {
          s.enabled = false;
        }
        continue;
      }
      const int32_t prev_mode = s.mode;
      s.enabled = match->enabled;
      s.mode = match->mode;
      s.seg = match->seg;
      if (sc.has_rig_assets) {
        s.asset_idx = match->asset_idx;
        s.asset_idx_b = match->asset_idx_b;
        auto cur_it = slot_custom_path_by_uid_.find(s.uid);
        const std::string cur_custom = (cur_it != slot_custom_path_by_uid_.end()) ? cur_it->second : std::string();
        if (match->custom_path != cur_custom) {
          if (!match->custom_path.empty()) {
            slot_custom_path_by_uid_[s.uid] = match->custom_path;
            load_slot_custom_nam_internal_locked(s.type, s.inst_idx, match->custom_path);
          } else {
            slot_custom_path_by_uid_.erase(s.uid);
            // U10: Explicitly clear stale DSP NAM audio when switching back to empty path
            if (s.type == dsp::ModuleType::kNamPedal) {
              dsp_.clear_nam_pedal(s.inst_idx);
            } else if (s.type == dsp::ModuleType::kComp) {
              dsp_.clear_comp_nam(s.inst_idx);
            } else if (s.type == dsp::ModuleType::kFuzz) {
              dsp_.clear_fuzz_nam(s.inst_idx);
              if (s.mode >= 4 && s.mode <= 6) {
                dsp_.load_fuzz_embedded(static_cast<size_t>(s.mode - 4), s.inst_idx);
              }
            } else if (s.type == dsp::ModuleType::kDrive) {
              dsp_.clear_drive_nam(s.inst_idx);
              if (s.mode >= 5) {
                dsp_.load_drive_embedded(static_cast<size_t>(s.mode - 5), s.inst_idx);
              }
            }
          }
          any_slot_asset_reloaded = true;
        } else if (match->custom_path.empty() && s.mode != prev_mode) {
          if (s.type == dsp::ModuleType::kFuzz && s.mode >= 4 && s.mode <= 6) {
            dsp_.load_fuzz_embedded(static_cast<size_t>(s.mode - 4), s.inst_idx);
            any_slot_asset_reloaded = true;
          } else if (s.type == dsp::ModuleType::kDrive && s.mode >= 5) {
            dsp_.load_drive_embedded(static_cast<size_t>(s.mode - 5), s.inst_idx);
            any_slot_asset_reloaded = true;
          }
        }
      }
      s.toggles = match->toggles;
      s.params = match->params;

      if (s.type == dsp::ModuleType::kExternalFx && s.inst_idx < dsp::kMaxFxSlots) {
        if (auto* ef = dsp_.modular_chain().ext_fx_slot(s.inst_idx)) {
          if (ef->has_backend()) {
            if (!match->ext_fx_state_b64.empty() &&
                match->ext_fx_state_b64 != extfx_meta_[s.inst_idx].state_b64) {
              ef->restore_state_base64(match->ext_fx_state_b64);
              extfx_meta_[s.inst_idx].state_b64 = match->ext_fx_state_b64;
            }
            for (size_t qk = 0; qk < extfx::kMaxQuickKnobs; ++qk) {
              auto& qb = extfx_meta_[s.inst_idx].quick_knobs[qk];
              if (qb.bound) {
                const double nv = std::clamp(
                    s.params[dsp::slot_param::kExtFxQuick0 + qk] / 100.0, 0.0, 1.0);
                qb.norm_val = nv;
                ef->set_quick_knob_target(qk, true, qb.param_id, nv);
                qb.formatted_val = ef->format_param_value(qb.param_id, qb.norm_val);
              }
            }
          }
        }
      }

      const size_t ti = static_cast<size_t>(s.type);
      if (ti < synced_first.size() && !synced_first[ti]) {
        synced_first[ti] = true;
        sync_slot_into_legacy_params_locked(s, true);
      } else {
        sync_slot_at_index_into_clap_params_locked(static_cast<int>(ci), true);
      }
    }

    if (sc.has_rig_assets) {
      restore_chain_core_assets(false, sc.custom_amp_nam_path, sc.custom_cab_a_ir_path,
                                sc.custom_cab_b_ir_path, sc.custom_reverb_ir_path);
      if (any_slot_asset_reloaded && !active_.load(std::memory_order_acquire)) {
        dsp_.commit_pending_assets();
      }
    }

    dsp_.publish_chain_plan(chain_snap_);
    if (!active_.load(std::memory_order_acquire)) {
      dsp_.pull_published_plan_no_xfade();
    }

    if (chain_b_initialized_ && !sc.slots_b.empty()) {
      bool chain_b_assets_changed = false;
      for (uint8_t ci = 0; ci < chain_b_snap_.count && ci < dsp::kMaxChainItems; ++ci) {
        auto& s = chain_b_snap_.slots[ci];
        const ui::SceneSlotSnapshot* match = match_scene_slot(chain_b_snap_, sc.slots_b, ci);
        if (!match) continue;
        const int32_t prev_mode = s.mode;
        const int32_t prev_a = s.asset_idx;
        const int32_t prev_b = s.asset_idx_b;
        s.enabled = match->enabled;
        s.mode = match->mode;
        s.seg = match->seg;
        if (sc.has_rig_assets) {
          s.asset_idx = match->asset_idx;
          s.asset_idx_b = match->asset_idx_b;
          if (s.asset_idx != prev_a || s.asset_idx_b != prev_b || s.mode != prev_mode) {
            chain_b_assets_changed = true;
          }
          auto cur_it = slot_b_custom_path_by_uid_.find(s.uid);
          const std::string cur_custom =
              (cur_it != slot_b_custom_path_by_uid_.end()) ? cur_it->second : std::string();
          if (match->custom_path != cur_custom) {
            if (!match->custom_path.empty()) slot_b_custom_path_by_uid_[s.uid] = match->custom_path;
            else slot_b_custom_path_by_uid_.erase(s.uid);
            chain_b_assets_changed = true;
          }
        }
        s.toggles = match->toggles;
        s.params = match->params;
      }
      if (sc.has_rig_assets) {
        const bool b_paths_changed =
            (nam_b_model_path_ != sc.custom_b_amp_nam_path ||
             cab_b_a_ir_path_ != sc.custom_b_cab_a_ir_path ||
             cab_b_b_ir_path_ != sc.custom_b_cab_b_ir_path ||
             reverb_b_ir_path_ != sc.custom_b_reverb_ir_path);
        nam_b_model_path_ = sc.custom_b_amp_nam_path;
        cab_b_a_ir_path_ = sc.custom_b_cab_a_ir_path;
        cab_b_b_ir_path_ = sc.custom_b_cab_b_ir_path;
        reverb_b_ir_path_ = sc.custom_b_reverb_ir_path;
        if (b_paths_changed || chain_b_assets_changed) {
          sync_chain_b_assets_locked();
          if (!active_.load(std::memory_order_acquire)) dsp_.commit_pending_assets();
        }
      }
      publish_chain_b_locked();
    }
    maybe_notify_latency_changed();
  }

  void drain_pending_clap_scene() {
    const int target = pending_clap_scene_.exchange(-1, std::memory_order_acq_rel);
    if (target >= 0 && target < ui::kNumScenes) {
      select_scene(target);
    }
  }

  nlohmann::json serialize_state_to_json() {
    std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
    const int pending_scene = pending_clap_scene_.exchange(-1, std::memory_order_acq_rel);
    if (pending_scene >= 0 && pending_scene < ui::kNumScenes) {
      apply_scene_selection_locked(pending_scene);
    }
    capture_live_scene_locked(active_scene_);
    nlohmann::json out = serialize_core_state_to_json_locked();
    out["active_scene"] = active_scene_;
    out["master_bpm"] = static_cast<double>(dsp_.metronome().bpm());
    out["tempo_follow_host"] = tempo_follow_host_.load(std::memory_order_relaxed);
    out["time_sig_num"] = dsp_.metronome().time_sig_num();
    out["time_sig_den"] = dsp_.metronome().time_sig_den();
    out["output_mono_check"] = dsp_.output_mono_check();
    out["output_dim_12db"] = dsp_.output_dim_12db();
    nlohmann::json scenes_arr = nlohmann::json::array();
    for (int si = 0; si < ui::kNumScenes; ++si) {
      scenes_arr.push_back(serialize_scene_json(scenes_[static_cast<size_t>(si)]));
    }
    out["scenes"] = std::move(scenes_arr);
    out["ab_active"] = (active_scene_ == 1) ? 1 : 0;
    return out;
  }

  bool apply_state_json(const nlohmann::json& j,
                        bool respect_locks,
                        bool from_preset_load,
                        const std::string& preset_id_override) {
    if (!apply_core_state_json(j, respect_locks, from_preset_load, preset_id_override)) {
      return false;
    }
    std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
    pending_clap_scene_.store(-1, std::memory_order_release);
    if (!respect_locks) {
      if (j.contains("master_bpm") && j["master_bpm"].is_number()) {
        const float bpm = static_cast<float>(j["master_bpm"].get<double>());
        if (std::isfinite(bpm) && bpm >= 30.0f && bpm <= 300.0f) {
          apply_master_bpm(bpm, true);
        }
      }
      if (j.contains("tempo_follow_host") && j["tempo_follow_host"].is_boolean()) {
        tempo_follow_host_.store(j["tempo_follow_host"].get<bool>(), std::memory_order_relaxed);
      }
      if (j.contains("time_sig_num") && j["time_sig_num"].is_number_integer() &&
          j.contains("time_sig_den") && j["time_sig_den"].is_number_integer()) {
        const int tn = std::clamp(j["time_sig_num"].get<int>(), 1, 16);
        const int td = j["time_sig_den"].get<int>();
        if (td == 2 || td == 4 || td == 8 || td == 16) {
          dsp_.metronome().set_time_sig(tn, td);
        }
      }
      if (j.contains("output_mono_check") && j["output_mono_check"].is_boolean()) {
        dsp_.set_output_mono_check(j["output_mono_check"].get<bool>());
      }
      if (j.contains("output_dim_12db") && j["output_dim_12db"].is_boolean()) {
        dsp_.set_output_dim_12db(j["output_dim_12db"].get<bool>());
      }
    }
    if (j.contains("scenes") && j["scenes"].is_array() && !j["scenes"].empty()) {
      reset_scenes_locked();
      for (size_t si = 0; si < j["scenes"].size() && si < static_cast<size_t>(ui::kNumScenes); ++si) {
        if (j["scenes"][si].is_object()) {
          parse_scene_json(j["scenes"][si], static_cast<int>(si), scenes_[si]);
        }
      }
      active_scene_ = std::clamp(j.value("active_scene", 0), 0, ui::kNumScenes - 1);
      scenes_[static_cast<size_t>(active_scene_)].populated = true;
      capture_live_scene_locked(active_scene_);
      active_ab_slot_ = (active_scene_ == 1) ? 1 : 0;
      set_param_atomic(kParamActiveScene, static_cast<double>(active_scene_));
    } else if (from_preset_load) {
      reset_ab_state_locked();
    } else if (!respect_locks && (j.contains("ab_active") || j.contains("ab_inactive_state"))) {
      // Automatic A/B -> Scene 1/2 migration for legacy v1.4 presets/projects
      reset_scenes_locked();
      const int ab_act = (j.value("ab_active", 0) == 1) ? 1 : 0;
      const int other = (ab_act == 0) ? 1 : 0;
      active_scene_ = ab_act;
      capture_live_scene_locked(active_scene_);
      if (j.contains("ab_inactive_state") && j["ab_inactive_state"].is_object()) {
        extract_scene_from_legacy_json_locked(j["ab_inactive_state"], other,
                                              scenes_[static_cast<size_t>(other)]);
      } else {
        capture_live_scene_locked(other);
      }
      scenes_[0].populated = true;
      active_ab_slot_ = ab_act;
      set_param_atomic(kParamActiveScene, static_cast<double>(active_scene_));
    } else if (!respect_locks) {
      reset_scenes_locked();
    }
    return true;
  }

  bool apply_core_state_json(const nlohmann::json& j,
                             bool respect_locks,
                             bool from_preset_load,
                             const std::string& preset_id_override) {
    if (!j.is_object() || !j.contains("version") || !j["version"].is_number_integer()) {
      return false;
    }
    const int64_t version = j["version"].get<int64_t>();

    if (version == 1) {
      if (!j.contains("bypass") || !j["bypass"].is_number() || !j.contains("out_gain_db") ||
          !j["out_gain_db"].is_number()) {
        return false;
      }
      const double bypass_val = j["bypass"].get<double>();
      const double gain_val = j["out_gain_db"].get<double>();
      if (!std::isfinite(bypass_val) || !std::isfinite(gain_val)) {
        return false;
      }

      for (size_t i = 0; i < kParamCount; ++i) {
        if (!respect_locks ||
            (!is_param_locked(kParamDescs[i].id) &&
             !is_global_utility_param(kParamDescs[i].id))) {
          param_values_[i].store(kParamDescs[i].default_val, std::memory_order_relaxed);
        }
      }
      if (!respect_locks || !is_param_locked(kParamBypass)) {
        set_param_atomic(kParamBypass, bypass_val);
      }
      if (!respect_locks || !is_param_locked(kParamOutGainDb)) {
        set_param_atomic(kParamOutGainDb, gain_val);
      }
      {
        std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
        active_preset_id_.clear();
        active_preset_name_ = "Legacy v1 State";
        active_preset_folder_ = "User";
        active_preset_tag_ = "amber";
        drive_preset_id_.clear();
        cab_preset_id_.clear();
        delay_preset_id_.clear();
        reverb_preset_id_.clear();
        comp_nam_path_.clear();
        drive_nam_path_.clear();
        nam_model_path_.clear();
        cab_a_ir_path_.clear();
        cab_b_ir_path_.clear();
        reverb_ir_path_.clear();
        ext_path_active_mask_.store(0, std::memory_order_release);
        asset_dirty_mask_.store(0, std::memory_order_release);
        loaded_amp_idx_ = SIZE_MAX;
        loaded_cab_a_idx_ = SIZE_MAX;
        loaded_cab_b_idx_ = SIZE_MAX;
        dsp_.clear_comp_nam();
        dsp_.clear_drive_nam();
        dsp_.clear_nam();
        dsp_.clear_cab_a();
        dsp_.clear_cab_b();
        dsp_.clear_reverb_ir();
        chain_snap_ = build_canonical_chain_from_params_locked(false);
        dsp_.publish_chain_plan(chain_snap_);
        reset_chain_b_to_single_locked();
        sync_preset_indices_locked();
      refresh_missing_asset_paths_locked();
      }
      lock_input_.store(false, std::memory_order_relaxed);
      lock_gate_.store(false, std::memory_order_relaxed);
      lock_output_.store(false, std::memory_order_relaxed);
      lock_transpose_.store(false, std::memory_order_relaxed);
      lock_doubler_.store(false, std::memory_order_relaxed);
      preset_dirty_.store(true, std::memory_order_relaxed);
    } else if (version == 2 || version == 3 || version == 4) {
      // U22 + R3: Restore BPM, tempo follow, time signature, metronome rhythm/beats from .rtamp & DAW state
      if (from_preset_load || !respect_locks) {
        if (j.contains("master_bpm") && j["master_bpm"].is_number()) {
          const float bpm = static_cast<float>(j["master_bpm"].get<double>());
          if (std::isfinite(bpm) && bpm >= 30.0f && bpm <= 300.0f) {
            apply_master_bpm(bpm, true);
          }
        }
        if (j.contains("tempo_follow_host") && j["tempo_follow_host"].is_boolean()) {
          tempo_follow_host_.store(j["tempo_follow_host"].get<bool>(), std::memory_order_relaxed);
        }
      }
      if (!respect_locks) {
        if (j.contains("time_sig_num") && j["time_sig_num"].is_number_integer() &&
            j.contains("time_sig_den") && j["time_sig_den"].is_number_integer()) {
          const int tn = std::clamp(j["time_sig_num"].get<int>(), 1, 16);
          const int td = j["time_sig_den"].get<int>();
          if (td == 2 || td == 4 || td == 8 || td == 16) {
            dsp_.metronome().set_time_sig(tn, td);
          }
        }
        if (j.contains("metronome_rhythm") && j["metronome_rhythm"].is_number_integer()) {
          dsp_.metronome().set_rhythm(std::clamp(j["metronome_rhythm"].get<int>(), 0, 3));
        }
        if (j.contains("metronome_beat_states") && j["metronome_beat_states"].is_array()) {
          const auto& arr = j["metronome_beat_states"];
          for (size_t bi = 0; bi < std::min<size_t>(16u, arr.size()); ++bi) {
            if (arr[bi].is_number_integer()) {
              dsp_.metronome().set_beat_state(static_cast<int>(bi),
                                              static_cast<uint8_t>(std::clamp(arr[bi].get<int>(), 0, 2)));
            }
          }
        }
        if (j.contains("output_mono_check") && j["output_mono_check"].is_boolean()) {
          dsp_.set_output_mono_check(j["output_mono_check"].get<bool>());
        }
        if (j.contains("output_dim_12db") && j["output_dim_12db"].is_boolean()) {
          dsp_.set_output_dim_12db(j["output_dim_12db"].get<bool>());
        }
      }
      if (!j.contains("params") || !j["params"].is_object()) {
        return false;
      }
      const auto& p_obj = j["params"];
      std::array<double, kParamCount> staged{};
      for (size_t i = 0; i < kParamCount; ++i) {
        const ParamDesc& d = kParamDescs[i];
        if (respect_locks && (is_param_locked(d.id) || is_global_utility_param(d.id))) {
          staged[i] = param_values_[i].load(std::memory_order_relaxed);
          continue;
        }
        double val = d.default_val;
        if (p_obj.contains(d.json_key)) {
          if (version >= 3 && !p_obj[d.json_key].is_number()) {
            return false;
          }
          if (p_obj[d.json_key].is_number()) {
            const double candidate = p_obj[d.json_key].get<double>();
            if (!std::isfinite(candidate)) {
              return false;
            }
            val = clamp_param_value(d, candidate);
          }
        }
        staged[i] = val;
      }

      auto remap_legacy_sync = [](int legacy_sync) -> double {
        switch (std::clamp(legacy_sync, 0, 3)) {
          case 0: return 0.0;  // Free
          case 1: return 2.0;  // 1/8
          case 2: return 5.0;  // 1/4
          default: return 4.0; // 1/8D
        }
      };
      if (version <= 3) {
        const int sync_idx = find_param_index(kParamDelaySync);
        if (sync_idx >= 0) {
          staged[static_cast<size_t>(sync_idx)] =
              remap_legacy_sync(static_cast<int>(std::floor(staged[static_cast<size_t>(sync_idx)] + 0.5)));
        }
      }

      auto resolve_string_id = [&](const char* key, auto finder, clap_id param_id) {
        if (j.contains(key) && j[key].is_string()) {
          const std::string s = j[key].get<std::string>();
          const int resolved = finder(s.c_str());
          if (resolved >= 0) {
            const int pidx = find_param_index(param_id);
            if (pidx >= 0) {
              staged[static_cast<size_t>(pidx)] =
                  clamp_param_value(kParamDescs[static_cast<size_t>(pidx)],
                                    static_cast<double>(resolved));
            }
          }
        }
      };

      if (version >= 3) {
        resolve_string_id("amp_model_id", &assets::find_factory_amp_by_id, kParamAmpModel);
        resolve_string_id("cab_a_ir_id", &assets::find_factory_ir_by_id, kParamCabAIr);
        resolve_string_id("cab_b_ir_id", &assets::find_factory_ir_by_id, kParamCabBIr);
      }

      auto get_str = [&](const char* k) -> std::string {
        return (j.contains(k) && j[k].is_string()) ? j[k].get<std::string>() : std::string();
      };
      const std::string comp_path = get_str("comp_nam_path");
      const std::string drive_path = get_str("drive_nam_path");
      const std::string nam_path = get_str("nam_model_path");
      const std::string cab_a_path = get_str("cab_a_ir_path");
      const std::string cab_b_path = get_str("cab_b_ir_path");
      const std::string rev_path = get_str("reverb_ir_path");

      // Preserve raw IR timing for v2 JSFX parity & v3 custom external IR states.
      const int align_pidx = find_param_index(kParamCabAlign);
      if (align_pidx >= 0) {
        if (version == 2) {
          staged[static_cast<size_t>(align_pidx)] = 0.0;
        } else if (version == 3) {
          staged[static_cast<size_t>(align_pidx)] =
              (!cab_a_path.empty() || !cab_b_path.empty()) ? 0.0 : 1.0;
        }
      }

      for (size_t i = 0; i < kParamCount; ++i) {
        param_values_[i].store(staged[i], std::memory_order_relaxed);
      }

      if (!respect_locks) {
        if (version >= 4) {
          lock_input_.store(j.value("lock_input", false), std::memory_order_relaxed);
          lock_gate_.store(j.value("lock_gate", false), std::memory_order_relaxed);
          lock_output_.store(j.value("lock_output", false), std::memory_order_relaxed);
          lock_transpose_.store(j.value("lock_transpose", false), std::memory_order_relaxed);
          lock_doubler_.store(j.value("lock_doubler", false), std::memory_order_relaxed);
        } else {
          lock_input_.store(false, std::memory_order_relaxed);
          lock_gate_.store(false, std::memory_order_relaxed);
          lock_output_.store(false, std::memory_order_relaxed);
          lock_transpose_.store(false, std::memory_order_relaxed);
          lock_doubler_.store(false, std::memory_order_relaxed);
        }
      }

      const size_t amp_idx = param_index_clamped(kParamAmpModel, assets::factory_amp_count());
      const size_t cab_a_idx = param_index_clamped(kParamCabAIr, assets::factory_ir_count());
      const size_t cab_b_idx = param_index_clamped(kParamCabBIr, assets::factory_ir_count());
      const double align_val = (align_pidx >= 0) ? staged[static_cast<size_t>(align_pidx)] : 1.0;

      std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
      dsp_.set_param(kParamCabAlign, align_val);
      dsp_.cab().rebuild_for_align();

      if (version == 2) {
        active_preset_id_.clear();
        active_preset_name_ = "Legacy v2 State";
        active_preset_folder_ = "User";
        active_preset_tag_ = "amber";
        drive_preset_id_.clear();
        cab_preset_id_.clear();
        delay_preset_id_.clear();
        reverb_preset_id_.clear();
        preset_dirty_.store(true, std::memory_order_relaxed);
      } else {
        active_preset_id_ = !preset_id_override.empty() ? preset_id_override : get_str("active_preset_id");
        std::string meta_name = get_str("active_preset_name");
        std::string meta_folder = get_str("active_preset_folder");
        std::string meta_tag = get_str("active_preset_tag");
        if (j.contains("preset_meta") && j["preset_meta"].is_object()) {
          const auto& m = j["preset_meta"];
          if (m.contains("name") && m["name"].is_string()) {
            meta_name = m["name"].get<std::string>();
          }
          if (m.contains("folder") && m["folder"].is_string()) {
            meta_folder = m["folder"].get<std::string>();
          }
          if (m.contains("tag") && m["tag"].is_string()) {
            meta_tag = m["tag"].get<std::string>();
          }
        }
        active_preset_name_ = !meta_name.empty() ? meta_name : std::string("User Preset");
        active_preset_folder_ = !meta_folder.empty() ? meta_folder : std::string("User");
        active_preset_tag_ = !meta_tag.empty() ? meta_tag : std::string("amber");
        drive_preset_id_ = get_str("drive_preset_id");
        cab_preset_id_ = get_str("cab_preset_id");
        delay_preset_id_ = get_str("delay_preset_id");
        reverb_preset_id_ = get_str("reverb_preset_id");
        const bool dirty_flag = from_preset_load ? false : j.value("preset_dirty", false);
        preset_dirty_.store(dirty_flag, std::memory_order_relaxed);
      }
      asset_dirty_mask_.store(0, std::memory_order_release);

      std::error_code ec;
      uint8_t ext_mask = 0;

      if (!comp_path.empty() && std::filesystem::exists(comp_path, ec) &&
          dsp_.load_comp_nam_file(comp_path)) {
        comp_nam_path_ = comp_path;
        ext_mask |= kDirtyCompNam;
      } else {
        comp_nam_path_.clear();
        dsp_.clear_comp_nam();
      }

      if (!drive_path.empty() && std::filesystem::exists(drive_path, ec) &&
          dsp_.load_drive_nam_file(drive_path)) {
        drive_nam_path_ = drive_path;
        ext_mask |= kDirtyDriveNam;
      } else {
        drive_nam_path_.clear();
        dsp_.clear_drive_nam();
        sync_drive_embedded_locked();
      }

      if (!nam_path.empty() && std::filesystem::exists(nam_path, ec)) {
        if (nam_path != nam_model_path_ || loaded_amp_idx_ != SIZE_MAX) {
          if (dsp_.load_nam_file(nam_path)) {
            nam_model_path_ = nam_path;
            loaded_amp_idx_ = SIZE_MAX;
            ext_mask |= kDirtyAmp;
          } else {
            nam_model_path_.clear();
            if (version != 2 && dsp_.load_nam_embedded(amp_idx)) {
              loaded_amp_idx_ = amp_idx;
            }
          }
        } else {
          ext_mask |= kDirtyAmp;
        }
      } else {
        nam_model_path_.clear();
        if (version == 2) {
          loaded_amp_idx_ = SIZE_MAX;
          dsp_.clear_nam();
        } else if (loaded_amp_idx_ != amp_idx || !dsp_.amp().has_model()) {
          if (dsp_.load_nam_embedded(amp_idx)) {
            loaded_amp_idx_ = amp_idx;
          }
        }
      }

      if (!cab_a_path.empty() && std::filesystem::exists(cab_a_path, ec)) {
        if (cab_a_path != cab_a_ir_path_ || loaded_cab_a_idx_ != SIZE_MAX) {
          if (dsp_.load_cab_a_file(cab_a_path)) {
            cab_a_ir_path_ = cab_a_path;
            loaded_cab_a_idx_ = SIZE_MAX;
            ext_mask |= kDirtyCabA;
          } else {
            cab_a_ir_path_.clear();
            if (version != 2 && dsp_.load_cab_a_embedded(cab_a_idx)) {
              loaded_cab_a_idx_ = cab_a_idx;
            }
          }
        } else {
          ext_mask |= kDirtyCabA;
        }
      } else {
        cab_a_ir_path_.clear();
        if (version == 2) {
          loaded_cab_a_idx_ = SIZE_MAX;
          dsp_.clear_cab_a();
        } else if (loaded_cab_a_idx_ != cab_a_idx || !dsp_.cab().has_ir_a()) {
          if (dsp_.load_cab_a_embedded(cab_a_idx)) {
            loaded_cab_a_idx_ = cab_a_idx;
          }
        }
      }

      if (cab_b_path.rfind("factory://", 0) == 0) {
        const std::string fid = cab_b_path.substr(10);
        const int aidx = assets::find_factory_amp_by_id(fid.c_str());
        if (aidx >= 0 &&
            dsp_.load_cab_b_embedded_nam(assets::factory_amp(static_cast<size_t>(aidx)).blob_nam_index)) {
          cab_b_ir_path_ = cab_b_path;
          loaded_cab_b_idx_ = SIZE_MAX;
          ext_mask |= kDirtyCabB;
        } else {
          cab_b_ir_path_.clear();
          if (version != 2 && dsp_.load_cab_b_embedded(cab_b_idx)) {
            loaded_cab_b_idx_ = cab_b_idx;
          }
        }
      } else if (!cab_b_path.empty() && std::filesystem::exists(cab_b_path, ec)) {
        if (cab_b_path != cab_b_ir_path_ || loaded_cab_b_idx_ != SIZE_MAX) {
          if (dsp_.load_cab_b_file(cab_b_path)) {
            cab_b_ir_path_ = cab_b_path;
            loaded_cab_b_idx_ = SIZE_MAX;
            ext_mask |= kDirtyCabB;
          } else {
            cab_b_ir_path_.clear();
            if (version != 2 && dsp_.load_cab_b_embedded(cab_b_idx)) {
              loaded_cab_b_idx_ = cab_b_idx;
            }
          }
        } else {
          ext_mask |= kDirtyCabB;
        }
      } else {
        cab_b_ir_path_.clear();
        if (version == 2) {
          loaded_cab_b_idx_ = SIZE_MAX;
          dsp_.clear_cab_b();
        } else if (loaded_cab_b_idx_ != cab_b_idx || !dsp_.cab().has_ir_b()) {
          if (dsp_.load_cab_b_embedded(cab_b_idx)) {
            loaded_cab_b_idx_ = cab_b_idx;
          }
        }
      }

      if (!rev_path.empty() && std::filesystem::exists(rev_path, ec) &&
          dsp_.load_reverb_ir_file(rev_path)) {
        reverb_ir_path_ = rev_path;
        ext_mask |= kDirtyReverbIr;
      } else {
        reverb_ir_path_.clear();
        dsp_.clear_reverb_ir();
      }

      ext_path_active_mask_.store(ext_mask, std::memory_order_release);
      amp_is_full_rig_ = (!nam_model_path_.empty() && assets::detect_nam_includes_cab(nam_model_path_));
      cab_auto_bypassed_for_full_rig_.store(false, std::memory_order_relaxed);

      dsp::ModularChainSnapshot parsed_chain{};
      std::array<std::string, dsp::kMaxChainItems> parsed_paths{};
      std::array<extfx::ExternalSlotMeta, dsp::kMaxChainItems> parsed_extfx{};
      slot_custom_path_by_uid_.clear();
      slot_custom_label_by_uid_.clear();
      slot_b_custom_label_by_uid_.clear();
      for (size_t i = 0; i < dsp::kMaxFxSlots; ++i) {
        dsp_.clear_fuzz_nam(i);
        dsp_.clear_fuzz_embedded(i);
        dsp_.clear_nam_pedal(i);
        if (auto* ef = dsp_.modular_chain().ext_fx_slot(i)) {
          ef->clear_backend();
        }
        extfx_meta_[i] = extfx::ExternalSlotMeta{};
        if (auto* efb = dsp_.modular_chain_b().ext_fx_slot(i)) {
          efb->clear_backend();
        }
        extfx_meta_b_[i] = extfx::ExternalSlotMeta{};
      }
      close_all_extfx_windows_locked();
      std::array<std::string, dsp::kMaxChainItems> parsed_labels{};
      if (j.contains("chain") && j["chain"].is_array() &&
          parse_chain_json(j["chain"], parsed_chain, &parsed_paths, &parsed_extfx, &parsed_labels)) {
        chain_snap_ = parsed_chain;
        slot_custom_label_by_uid_.clear();
        for (uint8_t li = 0; li < chain_snap_.count; ++li) {
          if (!parsed_labels[li].empty()) {
            slot_custom_label_by_uid_[chain_snap_.slots[li].uid] = parsed_labels[li];
          }
        }
        std::array<bool, static_cast<size_t>(dsp::ModuleType::kCount)> synced_first{};
        for (uint8_t ci = 0; ci < chain_snap_.count; ++ci) {
          auto& cs = chain_snap_.slots[ci];
          if (cs.type == dsp::ModuleType::kAmp) {
            if (cs.asset_idx < 0) cs.asset_idx = static_cast<int32_t>(amp_idx);
          } else if (cs.type == dsp::ModuleType::kCab) {
            if (cs.asset_idx < 0) cs.asset_idx = static_cast<int32_t>(cab_a_idx);
            if (cs.asset_idx_b < 0) cs.asset_idx_b = static_cast<int32_t>(cab_b_idx);
          } else if (cs.type == dsp::ModuleType::kDrive && cs.mode >= 5 &&
                     assets::factory_drive_count() > 0 && parsed_paths[ci].empty()) {
            const size_t di =
                std::min(static_cast<size_t>(cs.mode - 5), assets::factory_drive_count() - 1);
            dsp_.load_drive_embedded(di, cs.inst_idx);
          } else if (cs.type == dsp::ModuleType::kFuzz && cs.mode >= 4 && cs.mode <= 6 &&
                     assets::factory_fuzz_count() > 0 && parsed_paths[ci].empty()) {
            const size_t fi =
                std::min(static_cast<size_t>(cs.mode - 4), assets::factory_fuzz_count() - 1);
            dsp_.load_fuzz_embedded(fi, cs.inst_idx);
          } else if (cs.type == dsp::ModuleType::kExternalFx && cs.inst_idx < dsp::kMaxFxSlots) {
            if (parsed_extfx[ci].format != extfx::ExternalPluginFormat::kNone) {
              extfx_meta_[cs.inst_idx] = parsed_extfx[ci];
              dsp_.modular_chain().ensure_slot_prepared(dsp::ModuleType::kExternalFx, cs.inst_idx);
              restore_extfx_slot_from_meta_locked(cs.inst_idx);
            }
          }
          if (!parsed_paths[ci].empty()) {
            if (std::filesystem::exists(parsed_paths[ci], ec)) {
              if (load_slot_custom_nam_internal_locked(cs.type, cs.inst_idx, parsed_paths[ci])) {
                slot_custom_path_by_uid_[cs.uid] = parsed_paths[ci];
              }
            } else {
              // U19: Preserve missing raw path so re-saving does not silently drop it
              slot_custom_path_by_uid_[cs.uid] = parsed_paths[ci];
            }
          }
          const size_t ti = static_cast<size_t>(cs.type);
          if (!synced_first[ti]) {
            synced_first[ti] = true;
            sync_slot_into_legacy_params_locked(cs, false);
          } else {
            sync_slot_at_index_into_clap_params_locked(static_cast<int>(ci), false);
          }
        }
      } else {
        chain_snap_ = build_canonical_chain_from_params_locked(false);
      }
      dsp_.publish_chain_plan(chain_snap_);
      sync_preset_indices_locked();
      refresh_missing_asset_paths_locked();

      // Restore v1.7 Dual / Stereo Signal Chain state (backward-compatible Single fallback)
      const bool json_dual =
          j.value("dual_enabled", false) || (param_val_atomic(kParamDualEnable) >= 0.5);
      if (j.contains("dual_enabled") && j["dual_enabled"].is_boolean()) {
        set_param_atomic(kParamDualEnable, j["dual_enabled"].get<bool>() ? 1.0 : 0.0);
      }
      if (j.contains("dual_split_mode") && j["dual_split_mode"].is_number_integer()) {
        set_param_atomic(kParamDualSplitMode,
                         static_cast<double>(std::clamp(j["dual_split_mode"].get<int>(), 0, 3)));
      }
      active_edit_chain_ = 0;

      dsp::ModularChainSnapshot parsed_b{};
      std::array<std::string, dsp::kMaxChainItems> parsed_b_paths{};
      std::array<extfx::ExternalSlotMeta, dsp::kMaxChainItems> parsed_b_extfx{};
      std::array<std::string, dsp::kMaxChainItems> parsed_b_labels{};
      if (j.contains("chain_b") && j["chain_b"].is_array() &&
          parse_chain_json(j["chain_b"], parsed_b, &parsed_b_paths, &parsed_b_extfx, &parsed_b_labels)) {
        chain_b_snap_ = parsed_b;
        slot_b_custom_path_by_uid_.clear();
        slot_b_custom_label_by_uid_.clear();
        for (uint8_t ci = 0; ci < chain_b_snap_.count; ++ci) {
          chain_b_snap_.slots[ci].shared_bus = 0u;
          if (!parsed_b_paths[ci].empty()) {
            slot_b_custom_path_by_uid_[chain_b_snap_.slots[ci].uid] = parsed_b_paths[ci];
          }
          if (!parsed_b_labels[ci].empty()) {
            slot_b_custom_label_by_uid_[chain_b_snap_.slots[ci].uid] = parsed_b_labels[ci];
          }
          if (chain_b_snap_.slots[ci].type == dsp::ModuleType::kExternalFx &&
              chain_b_snap_.slots[ci].inst_idx < dsp::kMaxFxSlots &&
              parsed_b_extfx[ci].format != extfx::ExternalPluginFormat::kNone) {
            extfx_meta_b_[chain_b_snap_.slots[ci].inst_idx] = parsed_b_extfx[ci];
            dsp_.modular_chain_b().ensure_slot_prepared(dsp::ModuleType::kExternalFx,
                                                        chain_b_snap_.slots[ci].inst_idx);
            restore_extfx_slot_from_meta_locked(chain_b_snap_.slots[ci].inst_idx, true);
          }
        }
        ensure_chain_b_uids_disjoint_locked();
        if (j.contains("amp_b_model_id") && j["amp_b_model_id"].is_string()) {
          const int resolved =
              assets::find_factory_amp_by_id(j["amp_b_model_id"].get<std::string>().c_str());
          if (resolved >= 0) {
            if (const int ai = chain_b_snap_.find_first_index(dsp::ModuleType::kAmp); ai >= 0) {
              chain_b_snap_.slots[static_cast<size_t>(ai)].asset_idx = resolved;
            }
          }
        }
        if (j.contains("cab_b_a_ir_id") && j["cab_b_a_ir_id"].is_string()) {
          const int resolved =
              assets::find_factory_ir_by_id(j["cab_b_a_ir_id"].get<std::string>().c_str());
          if (resolved >= 0) {
            if (const int ci = chain_b_snap_.find_first_index(dsp::ModuleType::kCab); ci >= 0) {
              chain_b_snap_.slots[static_cast<size_t>(ci)].asset_idx = resolved;
            }
          }
        }
        if (j.contains("cab_b_b_ir_id") && j["cab_b_b_ir_id"].is_string()) {
          const int resolved =
              assets::find_factory_ir_by_id(j["cab_b_b_ir_id"].get<std::string>().c_str());
          if (resolved >= 0) {
            if (const int ci = chain_b_snap_.find_first_index(dsp::ModuleType::kCab); ci >= 0) {
              chain_b_snap_.slots[static_cast<size_t>(ci)].asset_idx_b = resolved;
            }
          }
        }
        comp_b_nam_path_ = get_str("comp_b_nam_path");
        drive_b_nam_path_ = get_str("drive_b_nam_path");
        nam_b_model_path_ = get_str("nam_b_model_path");
        cab_b_a_ir_path_ = get_str("cab_b_a_ir_path");
        cab_b_b_ir_path_ = get_str("cab_b_b_ir_path");
        reverb_b_ir_path_ = get_str("reverb_b_ir_path");
        chain_b_initialized_ = true;
        sync_chain_b_assets_locked();
        publish_chain_b_locked();
      } else if (json_dual) {
        clone_chain_a_to_b_locked();
      } else {
        reset_chain_b_to_single_locked();
      }
    } else {
      return false;
    }

    pending_snap_.store(true, std::memory_order_release);
    first_block_.store(true, std::memory_order_release);
    if (!active_.load(std::memory_order_acquire)) {
      dsp_.pull_published_plan_no_xfade();
      dsp_.pull_published_plan_b_no_xfade();
      dsp_.commit_pending_assets();
      sync_all_params_to_dsp(true);
      dsp_.reset();
      pending_snap_.store(false, std::memory_order_release);
    }
    if (host_params_ && host_params_->rescan) {
      host_params_->rescan(host_, CLAP_PARAM_RESCAN_VALUES);
    }
    return true;
  }

  static bool CLAP_ABI state_save(const clap_plugin_t* plugin, const clap_ostream_t* stream) {
    auto* self = from(plugin);
    if (!self || !stream || !stream->write) {
      return false;
    }

    nlohmann::json j;
    {
      std::lock_guard<std::mutex> clk(self->comm_mutex_);
      if (self->comm_auditioning_ && self->pre_audition_state_json_.has_value()) {
        j = *self->pre_audition_state_json_;
      }
    }
    if (!j.is_object()) {
      j = self->serialize_state_to_json();
    }
    const std::string payload = j.dump();
    size_t written = 0;
    while (written < payload.size()) {
      const int64_t n =
          stream->write(stream, payload.data() + written, payload.size() - written);
      if (n <= 0) {
        return false;
      }
      written += static_cast<size_t>(n);
    }
    return true;
  }

  static bool CLAP_ABI state_load(const clap_plugin_t* plugin, const clap_istream_t* stream) {
    auto* self = from(plugin);
    if (!self || !stream || !stream->read) {
      return false;
    }
    constexpr size_t kMaxStateBytes = 16u * 1024u * 1024u;
    std::string payload;
    char chunk[4096];
    for (;;) {
      const int64_t n = stream->read(stream, chunk, sizeof(chunk));
      if (n < 0) {
        return false;
      }
      if (n == 0) {
        break;
      }
      if (payload.size() + static_cast<size_t>(n) > kMaxStateBytes) {
        return false;
      }
      payload.append(chunk, static_cast<size_t>(n));
    }
    if (payload.empty()) {
      return false;
    }

    const nlohmann::json j = nlohmann::json::parse(payload, nullptr, false);
    self->clear_community_audition_state();
    return self->apply_state_json(j, /*respect_locks=*/false, /*from_preset_load=*/false, {});
  }

  // ---------------------------------------------------------------------------
  // CLAP_EXT_PRESET_LOAD
  // ---------------------------------------------------------------------------
  static bool CLAP_ABI preset_load_from_location(const clap_plugin_t* plugin,
                                                 uint32_t location_kind,
                                                 const char* location,
                                                 const char* load_key) {
    auto* self = from(plugin);
    if (!self) {
      return false;
    }
    const bool valid_plugin_loc =
        (location_kind == CLAP_PRESET_DISCOVERY_LOCATION_PLUGIN) && (location == nullptr);
    const bool valid_file_loc = (location_kind == CLAP_PRESET_DISCOVERY_LOCATION_FILE) &&
                                (location != nullptr) && (location[0] != '\0');
    if ((!valid_plugin_loc && !valid_file_loc) || !load_key) {
      return false;
    }
    if (location_kind != CLAP_PRESET_DISCOVERY_LOCATION_PLUGIN) {
      if (self->host_preset_load_ && self->host_preset_load_->on_error) {
        self->host_preset_load_->on_error(self->host_, location_kind, location, load_key, 0,
                                          "Unsupported preset location kind");
      }
      return false;
    }
    const int idx = assets::find_master_preset_by_key(load_key);
    if (idx < 0 || !self->apply_master_preset(static_cast<size_t>(idx))) {
      if (self->host_preset_load_ && self->host_preset_load_->on_error) {
        self->host_preset_load_->on_error(self->host_, location_kind, location, load_key, 0,
                                          "Unknown factory preset key");
      }
      return false;
    }
    return true;
  }

  // ---------------------------------------------------------------------------
  // CLAP_EXT_GUI
  // ---------------------------------------------------------------------------
  static bool CLAP_ABI gui_is_api_supported(const clap_plugin_t* /*plugin*/,
                                            const char* api,
                                            bool is_floating) {
    if (is_floating || !api) {
      return false;
    }
#if defined(__APPLE__)
    return std::strcmp(api, CLAP_WINDOW_API_COCOA) == 0;
#elif defined(_WIN32)
    return std::strcmp(api, CLAP_WINDOW_API_WIN32) == 0;
#elif defined(__linux__)
    return std::strcmp(api, CLAP_WINDOW_API_X11) == 0;
#else
    return false;
#endif
  }

  static bool CLAP_ABI gui_get_preferred_api(const clap_plugin_t* /*plugin*/,
                                             const char** api,
                                             bool* is_floating) {
    if (!api || !is_floating) {
      return false;
    }
    *is_floating = false;
#if defined(__APPLE__)
    *api = CLAP_WINDOW_API_COCOA;
    return true;
#elif defined(_WIN32)
    *api = CLAP_WINDOW_API_WIN32;
    return true;
#elif defined(__linux__)
    *api = CLAP_WINDOW_API_X11;
    return true;
#else
    return false;
#endif
  }

  static bool CLAP_ABI gui_create(const clap_plugin_t* plugin,
                                  const char* api,
                                  bool is_floating) {
    auto* self = from(plugin);
    if (!self || !gui_is_api_supported(plugin, api, is_floating)) {
      return false;
    }
    if (self->gui_view_) {
      self->gui_view_->destroy();
      self->gui_view_.reset();
    }
    auto view = ui::UiPlatformView::create_native();
#if defined(__APPLE__) || defined(_WIN32) || defined(__linux__)
    const double init_scale =
        self->gui_dpi_scale() *
        std::clamp(static_cast<double>(self->ui_zoom_.load(std::memory_order_relaxed)),
                   static_cast<double>(ui::kUiZoomMin), static_cast<double>(ui::kUiZoomMax));
#else
    const double init_scale = self->gui_scale_;
#endif
    if (!view || !view->create(self, init_scale)) {
      return false;
    }
    uint32_t init_w = 0, init_h = 0;
    self->compute_gui_size(init_w, init_h);
    view->set_size(init_w, init_h);
    self->gui_view_ = std::move(view);
    return true;
  }

  static void CLAP_ABI gui_destroy(const clap_plugin_t* plugin) {
    if (auto* self = from(plugin)) {
      if (self->ui_zoom_prefs_dirty_) {
        self->save_ui_prefs();
        self->ui_zoom_prefs_dirty_ = false;
      }
      self->set_cpu_profile_enabled(false);
      self->set_tuner_mute(false);
      if (!self->tuner_live_bar_enabled_.load(std::memory_order_relaxed)) {
        self->set_tuner_enabled(false);
      }
      self->set_eq_analyzer_active(-1, false);
      self->set_mb_analyzer_active(-1, false);
      self->set_widener_scope_active(-1, false);
      self->set_eq_listening_notch(-1, -1);
      {
        std::lock_guard<std::recursive_mutex> lk(self->asset_mutex_);
        self->close_all_extfx_windows_locked();
      }
      if (self->gui_view_) {
        self->gui_view_->destroy();
        self->gui_view_.reset();
      }
    }
  }

  static bool CLAP_ABI gui_set_scale(const clap_plugin_t* plugin, double scale) {
    auto* self = from(plugin);
    if (!self || !(scale > 0.0) || !std::isfinite(scale)) {
      return false;
    }
#if defined(_WIN32) || defined(__linux__)
    self->gui_scale_ = std::clamp(scale, 1.0, 4.0);
    if (self->gui_view_) {
      uint32_t w = 0;
      uint32_t h = 0;
      self->compute_gui_size(w, h);
      self->gui_view_->set_scale(
          self->gui_dpi_scale() *
          std::clamp(static_cast<double>(self->ui_zoom_.load(std::memory_order_relaxed)),
                     static_cast<double>(ui::kUiZoomMin), static_cast<double>(ui::kUiZoomMax)));
      self->gui_view_->set_size(w, h);
    }
    return true;
#else
    return false;
#endif
  }

  static bool CLAP_ABI gui_get_size(const clap_plugin_t* plugin,
                                    uint32_t* width,
                                    uint32_t* height) {
    const auto* self = from(plugin);
    if (!self || !width || !height) {
      return false;
    }
    self->compute_gui_size(*width, *height);
    return true;
  }

  static bool CLAP_ABI gui_can_resize(const clap_plugin_t* /*plugin*/) {
#if defined(__APPLE__) || defined(_WIN32) || defined(__linux__)
    return true;
#else
    return false;
#endif
  }

  static bool CLAP_ABI gui_get_resize_hints(const clap_plugin_t* /*plugin*/,
                                            clap_gui_resize_hints_t* hints) {
    if (!hints) {
      return false;
    }
#if defined(__APPLE__) || defined(_WIN32) || defined(__linux__)
    hints->can_resize_horizontally = true;
    hints->can_resize_vertically = true;
    hints->preserve_aspect_ratio = false;
    hints->aspect_ratio_width = 0;
    hints->aspect_ratio_height = 0;
#else
    hints->can_resize_horizontally = false;
    hints->can_resize_vertically = false;
    hints->preserve_aspect_ratio = false;
    hints->aspect_ratio_width = 0;
    hints->aspect_ratio_height = 0;
#endif
    return true;
  }

  static bool CLAP_ABI gui_adjust_size(const clap_plugin_t* plugin,
                                       uint32_t* width,
                                       uint32_t* height) {
    const auto* self = from(plugin);
    if (!self || !width || !height) {
      return false;
    }
#if defined(__APPLE__) || defined(_WIN32) || defined(__linux__)
    const double dpi = self->gui_dpi_scale();
    const uint32_t min_w = static_cast<uint32_t>(std::lround(static_cast<double>(ui::kMinWindowW) * dpi));
    const uint32_t max_w = static_cast<uint32_t>(std::lround(static_cast<double>(ui::kMaxWindowW) * dpi));
    const uint32_t min_h = static_cast<uint32_t>(std::lround(static_cast<double>(ui::kMinWindowH) * dpi));
    const uint32_t max_h = static_cast<uint32_t>(std::lround(static_cast<double>(ui::kMaxWindowH) * dpi));
    uint32_t def_w = 0, def_h = 0;
    self->compute_gui_size(def_w, def_h);
    const uint32_t req_w = (*width > 0u) ? *width : def_w;
    const uint32_t req_h = (*height > 0u) ? *height : def_h;
    *width = std::clamp(req_w, min_w, max_w);
    *height = std::clamp(req_h, min_h, max_h);
#else
    self->compute_gui_size(*width, *height);
#endif
    return true;
  }

  static bool CLAP_ABI gui_set_size(const clap_plugin_t* plugin,
                                    uint32_t width,
                                    uint32_t height) {
    auto* self = from(plugin);
    if (!self) {
      return false;
    }
    self->gui_set_size_called_ = true;
    uint32_t snap_w = width;
    uint32_t snap_h = height;
#if defined(__APPLE__) || defined(_WIN32) || defined(__linux__)
    gui_adjust_size(plugin, &snap_w, &snap_h);
    const double dpi = self->gui_dpi_scale();
    const uint32_t w_pt = std::clamp(
        static_cast<uint32_t>(std::lround(static_cast<double>(snap_w) / dpi)),
        ui::kMinWindowW, ui::kMaxWindowW);
    const uint32_t h_pt = std::clamp(
        static_cast<uint32_t>(std::lround(static_cast<double>(snap_h) / dpi)),
        ui::kMinWindowH, ui::kMaxWindowH);
    if (self->window_w_.load(std::memory_order_relaxed) != w_pt ||
        self->window_h_.load(std::memory_order_relaxed) != h_pt) {
      self->window_w_.store(w_pt, std::memory_order_relaxed);
      self->window_h_.store(h_pt, std::memory_order_relaxed);
      self->ui_zoom_prefs_dirty_ = true;
    }
#else
    self->compute_gui_size(snap_w, snap_h);
#endif
    return self->gui_view_ ? self->gui_view_->set_size(snap_w, snap_h) : true;
  }

  static bool CLAP_ABI gui_set_parent(const clap_plugin_t* plugin,
                                      const clap_window_t* window) {
    auto* self = from(plugin);
    if (!self || !self->gui_view_ || !window ||
        !gui_is_api_supported(plugin, window->api, false)) {
      return false;
    }
#if defined(__linux__)
    if (window->x11 == 0) return false;
    return self->gui_view_->set_parent(
        reinterpret_cast<void*>(static_cast<uintptr_t>(window->x11)));
#else
    if (!window->ptr) return false;
    return self->gui_view_->set_parent(window->ptr);
#endif
  }

  static bool CLAP_ABI gui_set_transient(const clap_plugin_t* /*plugin*/,
                                         const clap_window_t* /*window*/) {
    return false;
  }

  static void CLAP_ABI gui_suggest_title(const clap_plugin_t* /*plugin*/,
                                         const char* /*title*/) {}

  static bool CLAP_ABI gui_show(const clap_plugin_t* plugin) {
    auto* self = from(plugin);
    return (self && self->gui_view_) ? self->gui_view_->show() : false;
  }

  static bool CLAP_ABI gui_hide(const clap_plugin_t* plugin) {
    auto* self = from(plugin);
    if (self) {
      if (self->ui_zoom_prefs_dirty_) {
        self->save_ui_prefs();
        self->ui_zoom_prefs_dirty_ = false;
      }
      self->set_cpu_profile_enabled(false);
      self->set_tuner_mute(false);
      if (!self->tuner_live_bar_enabled_.load(std::memory_order_relaxed)) {
        self->set_tuner_enabled(false);
      }
      self->set_eq_analyzer_active(-1, false);
      self->set_mb_analyzer_active(-1, false);
      self->set_widener_scope_active(-1, false);
    }
    return (self && self->gui_view_) ? self->gui_view_->hide() : false;
  }

  // ---------------------------------------------------------------------------
  // CLAP_EXT_LATENCY
  // ---------------------------------------------------------------------------
  static uint32_t CLAP_ABI latency_get(const clap_plugin_t* plugin) {
    const auto* self = from(plugin);
    return self ? self->dsp_.latency_samples() : 0u;
  }

  static constexpr clap_plugin_audio_ports_t kAudioPortsExt = {
      &RtAmpPlugin::ports_count,
      &RtAmpPlugin::ports_get,
  };

  static constexpr clap_plugin_note_ports_t kNotePortsExt = {
      &RtAmpPlugin::note_ports_count,
      &RtAmpPlugin::note_ports_get,
  };

  static constexpr clap_plugin_params_t kParamsExt = {
      &RtAmpPlugin::params_count,
      &RtAmpPlugin::params_get_info,
      &RtAmpPlugin::params_get_value,
      &RtAmpPlugin::params_value_to_text,
      &RtAmpPlugin::params_text_to_value,
      &RtAmpPlugin::params_flush,
  };

  static constexpr clap_plugin_state_t kStateExt = {
      &RtAmpPlugin::state_save,
      &RtAmpPlugin::state_load,
  };

  static constexpr clap_plugin_latency_t kLatencyExt = {
      &RtAmpPlugin::latency_get,
  };

  static constexpr clap_plugin_preset_load_t kPresetLoadExt = {
      &RtAmpPlugin::preset_load_from_location,
  };

  static constexpr clap_plugin_gui_t kGuiExt = {
      &RtAmpPlugin::gui_is_api_supported,
      &RtAmpPlugin::gui_get_preferred_api,
      &RtAmpPlugin::gui_create,
      &RtAmpPlugin::gui_destroy,
      &RtAmpPlugin::gui_set_scale,
      &RtAmpPlugin::gui_get_size,
      &RtAmpPlugin::gui_can_resize,
      &RtAmpPlugin::gui_get_resize_hints,
      &RtAmpPlugin::gui_adjust_size,
      &RtAmpPlugin::gui_set_size,
      &RtAmpPlugin::gui_set_parent,
      &RtAmpPlugin::gui_set_transient,
      &RtAmpPlugin::gui_suggest_title,
      &RtAmpPlugin::gui_show,
      &RtAmpPlugin::gui_hide,
  };

  double param_val_atomic(clap_id param_id) const noexcept {
    const int idx = find_param_index(param_id);
    return (idx >= 0) ? param_values_[static_cast<size_t>(idx)].load(std::memory_order_relaxed) : 0.0;
  }

  bool is_dual_enabled_atomic() const noexcept {
    return param_val_atomic(kParamDualEnable) >= 0.5;
  }

  void publish_chain_b_locked() {
    dsp_.publish_chain_b_plan(chain_b_snap_);
    if (!active_.load(std::memory_order_acquire)) {
      dsp_.pull_published_plan_b_no_xfade();
    }
  }

  bool load_slot_custom_nam_internal_locked(dsp::ModuleType type, uint8_t inst_idx,
                                            const std::string& path) {
    const std::filesystem::path p(path);
    switch (type) {
      case dsp::ModuleType::kComp:
        return dsp_.load_comp_nam_file(p, inst_idx);
      case dsp::ModuleType::kDrive:
        return dsp_.load_drive_nam_file(p, inst_idx);
      case dsp::ModuleType::kFuzz:
        return dsp_.load_fuzz_nam_file(p, inst_idx);
      case dsp::ModuleType::kNamPedal:
        return dsp_.load_nam_pedal_file(p, inst_idx);
      default:
        return false;
    }
  }

  bool load_slot_b_custom_nam_internal_locked(dsp::ModuleType type, uint8_t inst_idx,
                                              const std::string& path) {
    const std::filesystem::path p(path);
    switch (type) {
      case dsp::ModuleType::kComp:
        return dsp_.load_chain_b_comp_nam_file(p, inst_idx);
      case dsp::ModuleType::kDrive:
        return dsp_.load_chain_b_drive_nam_file(p, inst_idx);
      case dsp::ModuleType::kFuzz:
        return dsp_.load_chain_b_fuzz_nam_file(p, inst_idx);
      case dsp::ModuleType::kNamPedal:
        return dsp_.load_chain_b_nam_pedal_file(p, inst_idx);
      default:
        return false;
    }
  }

  void ensure_chain_b_uids_disjoint_locked() {
    std::unordered_map<int32_t, std::string> remapped;
    int32_t next_u = kChainBUidBase;
    for (uint8_t i = 0; i < chain_b_snap_.count && i < dsp::kMaxChainItems; ++i) {
      const int32_t old_u = chain_b_snap_.slots[i].uid;
      int32_t new_u = old_u;
      if (new_u < kChainBUidBase) {
        new_u = next_u;
      }
      // Ensure strictly unique
      bool dup = false;
      for (uint8_t j = 0; j < i; ++j) {
        if (chain_b_snap_.slots[j].uid == new_u) {
          dup = true;
          break;
        }
      }
      if (dup) new_u = next_u;
      chain_b_snap_.slots[i].uid = new_u;
      next_u = std::max(next_u, new_u + 1);
      auto it = slot_b_custom_path_by_uid_.find(old_u);
      if (it != slot_b_custom_path_by_uid_.end() && !it->second.empty()) {
        remapped[new_u] = it->second;
      }
    }
    chain_b_snap_.next_uid = std::max(kChainBUidBase, next_u);
    slot_b_custom_path_by_uid_ = std::move(remapped);
  }

  void ensure_chain_a_uids_normal_locked() {
    std::unordered_map<int32_t, std::string> remapped;
    int32_t next_u = 1;
    for (uint8_t i = 0; i < chain_snap_.count && i < dsp::kMaxChainItems; ++i) {
      const int32_t old_u = chain_snap_.slots[i].uid;
      const int32_t new_u = next_u++;
      chain_snap_.slots[i].uid = new_u;
      auto it = slot_custom_path_by_uid_.find(old_u);
      if (it != slot_custom_path_by_uid_.end() && !it->second.empty()) {
        remapped[new_u] = it->second;
      }
    }
    chain_snap_.next_uid = next_u;
    slot_custom_path_by_uid_ = std::move(remapped);
  }

  void sync_chain_b_assets_locked() {
    std::error_code ec;
    dsp_.clear_chain_b_comp_nam();
    dsp_.clear_chain_b_drive_nam();
    dsp_.clear_chain_b_reverb_ir();
    for (size_t i = 0; i < dsp::kMaxFxSlots; ++i) {
      dsp_.clear_chain_b_fuzz_nam(i);
      dsp_.clear_chain_b_fuzz_embedded(i);
      dsp_.clear_chain_b_nam_pedal(i);
    }

    int32_t amp_asset = 0;
    int32_t cab_a_asset = 0;
    int32_t cab_b_asset = 0;
    bool cab_align = true;
    for (uint8_t i = 0; i < chain_b_snap_.count && i < dsp::kMaxChainItems; ++i) {
      const auto& cs = chain_b_snap_.slots[i];
      if (cs.type == dsp::ModuleType::kAmp) {
        amp_asset = std::max<int32_t>(0, cs.asset_idx);
      } else if (cs.type == dsp::ModuleType::kCab) {
        cab_a_asset = std::max<int32_t>(0, cs.asset_idx);
        cab_b_asset = std::max<int32_t>(0, cs.asset_idx_b);
        cab_align = cs.toggles[0];
      }
    }
    dsp_.modular_chain_b().cab().set_align_enabled(cab_align);
    dsp_.modular_chain_b().cab().rebuild_for_align();

    if (!nam_b_model_path_.empty() && std::filesystem::exists(nam_b_model_path_, ec) &&
        dsp_.load_chain_b_nam_file(nam_b_model_path_)) {
      loaded_b_amp_idx_ = SIZE_MAX;
      amp_b_is_full_rig_ = assets::detect_nam_includes_cab(nam_b_model_path_);
    } else {
      nam_b_model_path_.clear();
      amp_b_is_full_rig_ = false;
      if (assets::factory_amp_count() > 0) {
        const size_t ai = std::min(static_cast<size_t>(amp_asset), assets::factory_amp_count() - 1);
        if (dsp_.load_chain_b_nam_embedded(ai)) {
          loaded_b_amp_idx_ = ai;
        }
      }
    }

    if (!cab_b_a_ir_path_.empty() && std::filesystem::exists(cab_b_a_ir_path_, ec) &&
        dsp_.load_chain_b_cab_a_file(cab_b_a_ir_path_)) {
      loaded_b_cab_a_idx_ = SIZE_MAX;
    } else {
      cab_b_a_ir_path_.clear();
      if (assets::factory_ir_count() > 0) {
        const size_t ci = std::min(static_cast<size_t>(cab_a_asset), assets::factory_ir_count() - 1);
        if (dsp_.load_chain_b_cab_a_embedded(ci)) {
          loaded_b_cab_a_idx_ = ci;
        }
      }
    }

    if (!cab_b_b_ir_path_.empty() && std::filesystem::exists(cab_b_b_ir_path_, ec) &&
        dsp_.load_chain_b_cab_b_file(cab_b_b_ir_path_)) {
      loaded_b_cab_b_idx_ = SIZE_MAX;
    } else {
      cab_b_b_ir_path_.clear();
      if (assets::factory_ir_count() > 0) {
        const size_t ci = std::min(static_cast<size_t>(cab_b_asset), assets::factory_ir_count() - 1);
        if (dsp_.load_chain_b_cab_b_embedded(ci)) {
          loaded_b_cab_b_idx_ = ci;
        }
      }
    }

    if (!reverb_b_ir_path_.empty() && std::filesystem::exists(reverb_b_ir_path_, ec)) {
      dsp_.load_chain_b_reverb_ir_file(reverb_b_ir_path_);
    } else {
      reverb_b_ir_path_.clear();
    }

    for (uint8_t i = 0; i < chain_b_snap_.count && i < dsp::kMaxChainItems; ++i) {
      const auto& cs = chain_b_snap_.slots[i];
      auto pit = slot_b_custom_path_by_uid_.find(cs.uid);
      if (pit != slot_b_custom_path_by_uid_.end() && !pit->second.empty() &&
          std::filesystem::exists(pit->second, ec)) {
        load_slot_b_custom_nam_internal_locked(cs.type, cs.inst_idx, pit->second);
      } else if (cs.type == dsp::ModuleType::kDrive && cs.mode >= 5 &&
                 assets::factory_drive_count() > 0) {
        const size_t di =
            std::min(static_cast<size_t>(cs.mode - 5), assets::factory_drive_count() - 1);
        dsp_.load_chain_b_drive_embedded(di, cs.inst_idx);
      } else if (cs.type == dsp::ModuleType::kFuzz && cs.mode >= 4 && cs.mode <= 6 &&
                 assets::factory_fuzz_count() > 0) {
        const size_t fi =
            std::min(static_cast<size_t>(cs.mode - 4), assets::factory_fuzz_count() - 1);
        dsp_.load_chain_b_fuzz_embedded(fi, cs.inst_idx);
      }
    }

    if (!active_.load(std::memory_order_acquire)) {
      dsp_.commit_pending_assets();
    }
  }

  void reset_chain_b_to_single_locked() {
    chain_b_initialized_ = false;
    active_edit_chain_ = 0;
    chain_b_snap_ = dsp::ModularChainSnapshot{};
    chain_b_snap_.next_uid = kChainBUidBase;
    slot_b_custom_path_by_uid_.clear();
    comp_b_nam_path_.clear();
    drive_b_nam_path_.clear();
    nam_b_model_path_.clear();
    cab_b_a_ir_path_.clear();
    cab_b_b_ir_path_.clear();
    reverb_b_ir_path_.clear();
    loaded_b_amp_idx_ = SIZE_MAX;
    loaded_b_cab_a_idx_ = SIZE_MAX;
    loaded_b_cab_b_idx_ = SIZE_MAX;
    amp_b_is_full_rig_ = false;
    cab_b_auto_bypassed_for_full_rig_ = false;
    pre_temp_bypass_b_en_.fill(false);
    dsp_.clear_chain_b_comp_nam();
    dsp_.clear_chain_b_drive_nam();
    dsp_.clear_chain_b_nam();
    dsp_.clear_chain_b_cab_a();
    dsp_.clear_chain_b_cab_b();
    dsp_.clear_chain_b_reverb_ir();
    for (size_t i = 0; i < dsp::kMaxFxSlots; ++i) {
      dsp_.clear_chain_b_fuzz_nam(i);
      dsp_.clear_chain_b_fuzz_embedded(i);
      dsp_.clear_chain_b_nam_pedal(i);
    }
    publish_chain_b_locked();
  }

  void clone_chain_a_to_b_locked() {
    flush_rt_legacy_into_chain_locked();
    chain_b_snap_ = dsp::ModularChainSnapshot{};
    slot_b_custom_path_by_uid_.clear();
    uint8_t bn = 0;
    for (uint8_t i = 0; i < chain_snap_.count && i < dsp::kMaxChainItems; ++i) {
      const auto& src = chain_snap_.slots[i];
      if (!dsp::is_core_module(src.type) && src.shared_bus != 0u) {
        continue;  // Shared Pre-Split & Post-Mix belong to common signal, not Chain B
      }
      auto copy = src;
      copy.shared_bus = 0u;
      const int32_t old_uid = src.uid;
      const int32_t new_uid = kChainBUidBase + static_cast<int32_t>(bn);
      copy.uid = new_uid;
      if (auto it = slot_custom_path_by_uid_.find(old_uid);
          it != slot_custom_path_by_uid_.end() && !it->second.empty()) {
        slot_b_custom_path_by_uid_[new_uid] = it->second;
      }
      if (copy.type == dsp::ModuleType::kAmp) {
        copy.asset_idx = static_cast<int32_t>(
            param_index_clamped(kParamAmpModel, assets::factory_amp_count()));
      } else if (copy.type == dsp::ModuleType::kCab) {
        copy.asset_idx = static_cast<int32_t>(
            param_index_clamped(kParamCabAIr, assets::factory_ir_count()));
        copy.asset_idx_b = static_cast<int32_t>(
            param_index_clamped(kParamCabBIr, assets::factory_ir_count()));
      }
      chain_b_snap_.slots[bn++] = copy;
    }
    chain_b_snap_.count = bn;
    chain_b_snap_.ensure_valid_core_pair();
    chain_b_snap_.next_uid = kChainBUidBase + static_cast<int32_t>(chain_b_snap_.count);
    const uint8_t ext = ext_path_active_mask_.load(std::memory_order_acquire);
    comp_b_nam_path_ = (ext & kDirtyCompNam) ? comp_nam_path_ : std::string();
    drive_b_nam_path_ = (ext & kDirtyDriveNam) ? drive_nam_path_ : std::string();
    nam_b_model_path_ = (ext & kDirtyAmp) ? nam_model_path_ : std::string();
    cab_b_a_ir_path_ = (ext & kDirtyCabA) ? cab_a_ir_path_ : std::string();
    cab_b_b_ir_path_ = (ext & kDirtyCabB) ? cab_b_ir_path_ : std::string();
    reverb_b_ir_path_ = (ext & kDirtyReverbIr) ? reverb_ir_path_ : std::string();
    amp_b_is_full_rig_ = amp_is_full_rig_;
    cab_b_auto_bypassed_for_full_rig_ = cab_auto_bypassed_for_full_rig_.load(std::memory_order_relaxed);
    chain_b_initialized_ = true;
    sync_chain_b_assets_locked();
    publish_chain_b_locked();
  }

  const clap_host_t* host_ = nullptr;
  const clap_host_params_t* host_params_ = nullptr;
  const clap_host_preset_load_t* host_preset_load_ = nullptr;
  const clap_host_gui_t* host_gui_ = nullptr;
  const clap_host_latency_t* host_latency_ = nullptr;
  clap_plugin_t plugin_{};

  static std::mutex& ui_prefs_file_mutex() {
    static std::mutex g_mu;
    return g_mu;
  }

  void load_ui_prefs() {
    std::lock_guard<std::mutex> prefs_lk(ui_prefs_file_mutex());
    std::error_code ec;
    const auto p = user_asset_library_.root_dir() / "ui_prefs.json";
    if (!std::filesystem::exists(p, ec)) return;
    std::ifstream ifs(p, std::ios::binary);
    if (!ifs) return;
    const auto j = nlohmann::json::parse(ifs, nullptr, false);
    if (j.is_object() && j.contains("ui_zoom") && j["ui_zoom"].is_number()) {
      const float z = static_cast<float>(j["ui_zoom"].get<double>());
      if (std::isfinite(z)) {
        const float clamped_z = std::clamp(z, ui::kUiZoomMin, ui::kUiZoomMax);
        ui_zoom_.store(clamped_z, std::memory_order_relaxed);
        // Legacy fallback: derive initial window size from saved zoom if window_w/h absent.
        window_w_.store(
            std::clamp(static_cast<uint32_t>(std::lround(static_cast<double>(ui::kWinWidth) * clamped_z)),
                       ui::kMinWindowW, ui::kMaxWindowW),
            std::memory_order_relaxed);
        window_h_.store(
            std::clamp(static_cast<uint32_t>(std::lround(static_cast<double>(ui::kWinHeight) * clamped_z)),
                       ui::kMinWindowH, ui::kMaxWindowH),
            std::memory_order_relaxed);
      }
    }
    if (j.is_object() && j.contains("window_w") && j["window_w"].is_number() &&
        j.contains("window_h") && j["window_h"].is_number()) {
      const double ww = j["window_w"].get<double>();
      const double wh = j["window_h"].get<double>();
      if (std::isfinite(ww) && std::isfinite(wh) && ww >= 400.0 && wh >= 240.0) {
        window_w_.store(std::clamp(static_cast<uint32_t>(std::lround(ww)),
                                   ui::kMinWindowW, ui::kMaxWindowW),
                        std::memory_order_relaxed);
        window_h_.store(std::clamp(static_cast<uint32_t>(std::lround(wh)),
                                   ui::kMinWindowH, ui::kMaxWindowH),
                        std::memory_order_relaxed);
      }
    }
    if (j.is_object() && j.contains("full_rig_drop_mode") && j["full_rig_drop_mode"].is_number_integer()) {
      const int m = j["full_rig_drop_mode"].get<int>();
      full_rig_drop_mode_.store((m >= 0 && m <= 2) ? static_cast<uint8_t>(m) : 0u,
                                std::memory_order_relaxed);
    }
    if (j.is_object() && j.contains("tuner_live_bar_enabled") &&
        j["tuner_live_bar_enabled"].is_boolean()) {
      tuner_live_bar_enabled_.store(j["tuner_live_bar_enabled"].get<bool>(),
                                    std::memory_order_relaxed);
    }
    if (j.is_object() && j.contains("tuner_display_hz") && j["tuner_display_hz"].is_boolean()) {
      tuner_display_hz_.store(j["tuner_display_hz"].get<bool>(), std::memory_order_relaxed);
    }
    if (j.is_object() && j.contains("t3k_auto_load") && j["t3k_auto_load"].is_boolean()) {
      std::lock_guard<std::mutex> lk(t3k_browser_mutex_);
      t3k_auto_load_ = j["t3k_auto_load"].get<bool>();
    }
    if (j.is_object() && j.contains("sidebar_open") && j["sidebar_open"].is_boolean()) {
      sidebar_open_.store(j["sidebar_open"].get<bool>(), std::memory_order_relaxed);
    }
    if (j.is_object() && j.contains("mouse_wheel_knobs") && j["mouse_wheel_knobs"].is_boolean()) {
      mouse_wheel_knobs_.store(j["mouse_wheel_knobs"].get<bool>(), std::memory_order_relaxed);
    }
    if (j.is_object() && j.contains("sidebar_width_px") && j["sidebar_width_px"].is_number()) {
      const float sw = static_cast<float>(j["sidebar_width_px"].get<double>());
      if (std::isfinite(sw)) {
        sidebar_width_px_.store(std::clamp(std::round(sw), ui::kSidebarMinW, ui::kT3kSidebarMaxW),
                                std::memory_order_relaxed);
      }
    }
    if (j.is_object() && j.contains("t3k_sidebar_width_px") && j["t3k_sidebar_width_px"].is_number()) {
      const float tw = static_cast<float>(j["t3k_sidebar_width_px"].get<double>());
      if (std::isfinite(tw)) {
        t3k_sidebar_width_px_.store(std::clamp(std::round(tw), ui::kSidebarMinW, ui::kT3kSidebarMaxW),
                                    std::memory_order_relaxed);
      }
    }
    if (j.is_object() && j.contains("looper_height_px") && j["looper_height_px"].is_number()) {
      const float lh = static_cast<float>(j["looper_height_px"].get<double>());
      if (std::isfinite(lh)) {
        looper_height_px_.store(std::clamp(std::round(lh), ui::kLooperMinH, ui::kLooperMaxH),
                                std::memory_order_relaxed);
      }
    }
    if (j.is_object() && j.contains("tuner_ref_hz") && j["tuner_ref_hz"].is_number()) {
      const float hz = static_cast<float>(j["tuner_ref_hz"].get<double>());
      if (std::isfinite(hz) && hz >= 415.0f && hz <= 466.0f) {
        tuner_ref_hz_.store(hz, std::memory_order_relaxed);
        dsp_.tuner().set_ref_hz(hz);
      }
    }
    if (j.is_object() && j.contains("t3k_exp_grid_cols") &&
        j["t3k_exp_grid_cols"].is_number_integer()) {
      t3k_exp_grid_cols_.store(std::clamp(j["t3k_exp_grid_cols"].get<int>(), 2, 8),
                               std::memory_order_relaxed);
    }
    if (j.is_object() && j.contains("t3k_sb_grid_cols") &&
        j["t3k_sb_grid_cols"].is_number_integer()) {
      t3k_sb_grid_cols_.store(std::clamp(j["t3k_sb_grid_cols"].get<int>(), 1, 8),
                              std::memory_order_relaxed);
    }
    if (j.is_object() && j.contains("t3k_list_density") &&
        j["t3k_list_density"].is_number_integer()) {
      t3k_list_density_.store(std::clamp(j["t3k_list_density"].get<int>(), 0, 3),
                              std::memory_order_relaxed);
    }
    if (j.is_object() && j.contains("rail_height_offset") &&
        j["rail_height_offset"].is_number()) {
      const float off = static_cast<float>(j["rail_height_offset"].get<double>());
      if (std::isfinite(off)) {
        rail_height_offset_.store(std::clamp(std::round(off), -24.0f, 28.0f),
                                  std::memory_order_relaxed);
      }
    }
    if (j.is_object() && j.contains("auto_check_updates") &&
        j["auto_check_updates"].is_boolean()) {
      auto_check_updates_.store(j["auto_check_updates"].get<bool>(), std::memory_order_relaxed);
    }
    if (j.is_object() && j.contains("last_update_check_unix") &&
        j["last_update_check_unix"].is_number_integer()) {
      last_update_check_unix_.store(j["last_update_check_unix"].get<int64_t>(),
                                    std::memory_order_relaxed);
    }
    if (j.is_object() && j.contains("dismissed_update_version") &&
        j["dismissed_update_version"].is_string()) {
      std::lock_guard<std::mutex> lk(update_prefs_mutex_);
      dismissed_update_version_ = j["dismissed_update_version"].get<std::string>();
    }
    if (j.is_object() && j.contains("input_coach_disabled") &&
        j["input_coach_disabled"].is_boolean()) {
      const bool dis = j["input_coach_disabled"].get<bool>();
      input_coach_disabled_.store(dis, std::memory_order_relaxed);
      dsp_.set_input_coach_suppressed(dis);
    }
    if (j.is_object() && j.contains("metronome_sound") && j["metronome_sound"].is_number_integer()) {
      dsp_.metronome().set_sound(std::clamp(j["metronome_sound"].get<int>(), 0, 3));
    }
    if (j.is_object() && j.contains("metronome_volume_db") && j["metronome_volume_db"].is_number()) {
      const float vdb = static_cast<float>(j["metronome_volume_db"].get<double>());
      if (std::isfinite(vdb)) dsp_.metronome().set_volume_db(vdb);
    }
    if (j.is_object() && j.contains("metronome_pan") && j["metronome_pan"].is_number()) {
      const float pan = static_cast<float>(j["metronome_pan"].get<double>());
      if (std::isfinite(pan)) dsp_.metronome().set_pan(pan);
    }
  }

  void save_ui_prefs() const {
    std::lock_guard<std::mutex> prefs_lk(ui_prefs_file_mutex());
    std::error_code ec;
    const auto root = user_asset_library_.root_dir();
    std::filesystem::create_directories(root, ec);
    const auto p = root / "ui_prefs.json";
    static std::atomic<uint64_t> g_tmp_seq{0};
    const uint64_t seq = g_tmp_seq.fetch_add(1, std::memory_order_relaxed);
#ifdef _WIN32
    const long pid = static_cast<long>(_getpid());
#else
    const long pid = static_cast<long>(getpid());
#endif
    const auto tmp =
        root / ("ui_prefs.json." + std::to_string(pid) + "." + std::to_string(seq) + ".tmp");
    bool t3k_auto = true;
    {
      std::lock_guard<std::mutex> lk(t3k_browser_mutex_);
      t3k_auto = t3k_auto_load_;
    }
    std::string dismissed_ver;
    {
      std::lock_guard<std::mutex> lk(update_prefs_mutex_);
      dismissed_ver = dismissed_update_version_;
    }
    nlohmann::json j = {{"ui_zoom", static_cast<double>(ui_zoom_.load(std::memory_order_relaxed))},
                        {"window_w", window_w_.load(std::memory_order_relaxed)},
                        {"window_h", window_h_.load(std::memory_order_relaxed)},
                        {"full_rig_drop_mode",
                         static_cast<int>(full_rig_drop_mode_.load(std::memory_order_relaxed))},
                        {"tuner_live_bar_enabled",
                         tuner_live_bar_enabled_.load(std::memory_order_relaxed)},
                        {"tuner_display_hz", tuner_display_hz_.load(std::memory_order_relaxed)},
                        {"t3k_auto_load", t3k_auto},
                        {"sidebar_open", sidebar_open_.load(std::memory_order_relaxed)},
                        {"mouse_wheel_knobs", mouse_wheel_knobs_.load(std::memory_order_relaxed)},
                        {"sidebar_width_px",
                         static_cast<double>(sidebar_width_px_.load(std::memory_order_relaxed))},
                        {"t3k_sidebar_width_px",
                         static_cast<double>(t3k_sidebar_width_px_.load(std::memory_order_relaxed))},
                        {"looper_height_px",
                         static_cast<double>(looper_height_px_.load(std::memory_order_relaxed))},
                        {"rail_height_offset",
                         static_cast<double>(rail_height_offset_.load(std::memory_order_relaxed))},
                        {"t3k_exp_grid_cols",
                         t3k_exp_grid_cols_.load(std::memory_order_relaxed)},
                        {"t3k_sb_grid_cols",
                         t3k_sb_grid_cols_.load(std::memory_order_relaxed)},
                        {"t3k_list_density",
                         t3k_list_density_.load(std::memory_order_relaxed)},
                        {"tuner_ref_hz",
                         static_cast<double>(tuner_ref_hz_.load(std::memory_order_relaxed))},
                        {"auto_check_updates",
                         auto_check_updates_.load(std::memory_order_relaxed)},
                        {"last_update_check_unix",
                         last_update_check_unix_.load(std::memory_order_relaxed)},
                        {"dismissed_update_version", dismissed_ver},
                        {"input_coach_disabled",
                         input_coach_disabled_.load(std::memory_order_relaxed)},
                        {"metronome_sound", dsp_.metronome().sound()},
                        {"metronome_volume_db", static_cast<double>(dsp_.metronome().volume_db())},
                        {"metronome_pan", static_cast<double>(dsp_.metronome().pan())}};
    {
      std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
      if (!ofs) return;
      ofs << j.dump(2) << '\n';
    }
    std::filesystem::rename(tmp, p, ec);
    if (ec) {
      std::error_code rm_ec;
      std::filesystem::remove(tmp, rm_ec);
    }
  }

  void close_extfx_window_locked(int32_t slot_uid) {
    auto it = extfx_windows_.find(slot_uid);
    if (it != extfx_windows_.end()) {
      if (it->second) it->second->close();
      extfx_windows_.erase(it);
    }
    for (uint8_t i = 0; i < chain_snap_.count; ++i) {
      if (chain_snap_.slots[i].uid == slot_uid &&
          chain_snap_.slots[i].inst_idx < dsp::kMaxFxSlots) {
        extfx_meta_[chain_snap_.slots[i].inst_idx].editor_open = false;
      }
    }
  }

  void close_all_extfx_windows_locked() {
    for (auto& kv : extfx_windows_) {
      if (kv.second) kv.second->close();
    }
    extfx_windows_.clear();
    for (auto& m : extfx_meta_) m.editor_open = false;
  }

  void maybe_notify_latency_changed() {
    const uint32_t lat = dsp_.latency_samples();
    if (lat == last_reported_latency_.load(std::memory_order_acquire)) {
      return;
    }
    if (!active_.load(std::memory_order_acquire)) {
      return;
    }
    // CLAP_EXT_LATENCY: host_latency_->changed() may ONLY be called inside clap_plugin::activate().
    // Request a host restart instead (thread-safe per clap_host_t) so the host reactivates cleanly.
    if (!pending_latency_restart_.exchange(true, std::memory_order_acq_rel)) {
      if (host_ && host_->request_restart) {
        host_->request_restart(host_);
      }
    }
  }

  void restore_extfx_slot_from_meta_locked(uint8_t inst_idx, bool is_b = false) {
    if (inst_idx >= dsp::kMaxFxSlots) return;
    auto& meta = is_b ? extfx_meta_b_[inst_idx] : extfx_meta_[inst_idx];
    if (meta.format == extfx::ExternalPluginFormat::kNone) {
      meta.status = extfx::ExternalSlotStatus::kEmpty;
      return;
    }
    auto* ef = is_b ? dsp_.modular_chain_b().ext_fx_slot(inst_idx)
                    : dsp_.modular_chain().ext_fx_slot(inst_idx);
    if (!ef) return;
    if (extfx::is_self_plugin(meta.name, meta.uid, meta.path)) {
      ef->clear_backend();
      meta.status = extfx::ExternalSlotStatus::kError;
      return;
    }

    std::string resolved_path = meta.path;
    std::string resolved_uid = meta.uid;
    extfx::ExternalPluginEntry found_entry;
    if (extfx_catalog_.find_by_uid_or_path(meta.uid, meta.path, meta.format, found_entry)) {
      if (!found_entry.path.empty()) resolved_path = found_entry.path;
      if (!found_entry.uid.empty()) resolved_uid = found_entry.uid;
    }

    std::string err;
    std::unique_ptr<extfx::ExternalPluginBackend> backend;
    if (meta.format == extfx::ExternalPluginFormat::kVst3) {
      std::error_code ec;
      if (!resolved_path.empty() && std::filesystem::exists(resolved_path, ec)) {
        backend = extfx::Vst3Backend::create(resolved_path, resolved_uid, err);
      }
    } else if (meta.format == extfx::ExternalPluginFormat::kAu) {
#ifdef __APPLE__
      backend = extfx::create_macos_au_backend(resolved_uid, err);
#endif
    }

    if (!backend && meta.format == extfx::ExternalPluginFormat::kVst3) {
      extfx::ExternalPluginEntry fb{};
      if (extfx_catalog_.find_smart_fallback(resolved_uid, resolved_path, meta.name, meta.vendor,
                                             meta.format, fb) &&
          (fb.path != resolved_path || fb.uid != resolved_uid)) {
        std::string fb_err;
        backend = extfx::Vst3Backend::create(fb.path, fb.uid, fb_err);
        if (backend) {
          meta.uid = fb.uid;
          meta.path = fb.path;
          meta.name = fb.name.empty() ? meta.name : fb.name;
          meta.vendor = fb.vendor.empty() ? meta.vendor : fb.vendor;
          err.clear();
        }
      }
    }

    if (!backend) {
      ef->clear_backend();
      meta.status = extfx::ExternalSlotStatus::kMissing;
      meta.latency_samples = 0;
      return;
    }

    if (!meta.state_b64.empty()) {
      backend->restore_state_base64(meta.state_b64);
    }
    ef->set_backend(std::move(backend));
    meta.status = extfx::ExternalSlotStatus::kLoaded;
    meta.error_msg.clear();
    meta.latency_samples = ef->raw_plugin_latency_samples();

    for (size_t qk = 0; qk < extfx::kMaxQuickKnobs; ++qk) {
      auto& qb = meta.quick_knobs[qk];
      if (qb.bound) {
        const double nv = ef->get_param_norm(qb.param_id);
        qb.norm_val = nv;
        qb.formatted_val = ef->format_param_value(qb.param_id, nv);
        ef->set_quick_knob_target(qk, true, qb.param_id, nv);
      } else {
        ef->set_quick_knob_target(qk, false, 0, 0.5);
      }
    }
    maybe_notify_latency_changed();
  }

  extfx::ExternalPluginCatalog extfx_catalog_;
  std::array<extfx::ExternalSlotMeta, dsp::kMaxFxSlots> extfx_meta_{};
  std::array<extfx::ExternalSlotMeta, dsp::kMaxFxSlots> extfx_meta_b_{};
  std::unordered_map<int32_t, std::unique_ptr<ui::ExtFxEditorWindow>> extfx_windows_;
  mutable std::vector<extfx::SavedExternalPedal> saved_extfx_pedals_cache_{};
  mutable bool saved_extfx_pedals_loaded_ = false;
  mutable uint64_t saved_extfx_pedals_rev_ = 1;
  std::atomic<uint32_t> last_reported_latency_{0};
  std::atomic<bool> pending_latency_restart_{false};
  bool has_reported_latency_ = false;

  std::array<std::atomic<double>, kParamCount> param_values_{};
  std::array<std::atomic<bool>, kParamCount> rt_param_touched_{};
  std::atomic<float> ui_zoom_{ui::kUiZoomBaseline};
  std::atomic<uint32_t> window_w_{
      static_cast<uint32_t>(std::lround(static_cast<double>(ui::kWinWidth) * ui::kUiZoomBaseline))};
  std::atomic<uint32_t> window_h_{
      static_cast<uint32_t>(std::lround(static_cast<double>(ui::kWinHeight) * ui::kUiZoomBaseline))};
  std::atomic<uint8_t> full_rig_drop_mode_{0};  // 0=Ask, 1=BlankRig, 2=AmpOnly
  bool ui_zoom_prefs_dirty_ = false;
  mutable std::atomic<bool> pending_bg_redraw_{false};
  bool gui_set_size_called_ = false;
  UiToAudioQueue ui_queue_;
  dsp::DspChain dsp_;
  std::array<float, dsp::DspChain::kChunkSize> mono_scratch_r_{};

  static constexpr int32_t kChainBUidBase = 10001;
  std::recursive_mutex asset_mutex_;
  dsp::ModularChainSnapshot chain_snap_;
  dsp::ModularChainSnapshot chain_b_snap_{};
  bool chain_b_initialized_ = false;
  int active_edit_chain_ = 0;  // 0=A, 1=B, 2=Mixer
  std::unordered_map<int32_t, std::string> slot_b_custom_path_by_uid_;
  std::string comp_b_nam_path_;
  std::string drive_b_nam_path_;
  std::string nam_b_model_path_;
  std::string cab_b_a_ir_path_;
  std::string cab_b_b_ir_path_;
  std::string reverb_b_ir_path_;
  size_t loaded_b_amp_idx_ = SIZE_MAX;
  size_t loaded_b_cab_a_idx_ = SIZE_MAX;
  size_t loaded_b_cab_b_idx_ = SIZE_MAX;
  bool amp_b_is_full_rig_ = false;
  bool cab_b_auto_bypassed_for_full_rig_ = false;
  std::array<bool, dsp::kMaxChainItems> pre_temp_bypass_b_en_{};
  std::atomic<bool> rt_legacy_touched_{false};
  static std::string detected_platform_arch() {
#if defined(__APPLE__)
#if defined(__arm64__) || defined(__aarch64__)
    return "macOS arm64";
#else
    return "macOS x86_64";
#endif
#elif defined(_WIN32)
#if defined(_M_ARM64) || defined(__aarch64__)
    return "Windows arm64";
#else
    return "Windows x64";
#endif
#else
#if defined(__aarch64__) || defined(__arm64__)
    return "Linux arm64";
#else
    return "Linux x86_64";
#endif
#endif
  }

  std::string detected_plugin_format() const {
    if (standalone_audio_bridge_) return "Standalone";
    return assets::detail::platform_detect_plugin_format();
  }

  void start_release_check_if_due() {
    release_checker_.start_auto_check_if_due(
        user_asset_library_.root_dir(),
        auto_check_updates_.load(std::memory_order_relaxed),
        last_update_check_unix_.load(std::memory_order_relaxed),
        [this](int64_t checked_unix, bool should_persist) {
          if (should_persist) {
            last_update_check_unix_.store(checked_unix, std::memory_order_relaxed);
            save_ui_prefs();
          }
          update_check_seq_.fetch_add(1, std::memory_order_acq_rel);
        },
        [this]() {
          pending_bg_redraw_.store(true, std::memory_order_release);
        });
  }

  assets::PresetManager preset_manager_;
  assets::UserAssetLibrary user_asset_library_;
  assets::Tone3000Client tone3000_client_;
  assets::ReleaseChecker release_checker_;
  uint64_t tone3000_handled_seq_ = 0;
  std::string tone3000_local_err_;
  std::string pending_t3k_new_rig_path_;
  std::string pending_t3k_new_rig_name_;

  // Embedded TONE3000 Sidebar Browser state & async workers
  struct T3kPendingLoad {
    std::string path;
    std::string tone_id;
    std::string model_id;
    std::string gear;
    std::string format;
    uint8_t target_kind = 0xFFu;
    int32_t slot_uid = -1;
    std::string tone_name;
  };
  struct T3kWorkerEntry {
    int kind = 0;
    std::thread th;
    std::shared_ptr<std::atomic<bool>> done;
    std::shared_ptr<std::atomic<bool>> cancel;
  };

  std::filesystem::path tone3000_session_path() const {
    return user_asset_library_.root_dir() / "tone3000_session.json";
  }

  std::filesystem::path community_session_path() const {
    return user_asset_library_.root_dir() / "community_session.json";
  }

  std::filesystem::path community_board_cache_dir() const {
    return user_asset_library_.root_dir() / "community_cache" / "boards";
  }

  std::filesystem::path community_avatar_cache_dir() const {
    return user_asset_library_.root_dir() / "community_cache" / "avatars";
  }

  void sync_comm_saved_ids_from_presets() {
    auto saved = preset_manager_.saved_community_rig_ids();
    std::lock_guard<std::mutex> lk(comm_mutex_);
    comm_saved_ids_ = std::move(saved);
  }

  void clear_community_audition_state() {
    std::lock_guard<std::mutex> lk(comm_mutex_);
    comm_auditioning_ = false;
    pre_audition_state_json_.reset();
    comm_audition_rig_id_.clear();
    comm_audition_slug_.clear();
    comm_audition_title_.clear();
    comm_audition_author_.clear();
    comm_audition_category_.clear();
  }

  bool refresh_community_token_on_401(std::string& out_token, uint64_t auth_gen,
                                      const std::atomic<bool>* cancel,
                                      bool open_signin_on_expire) {
    assets::CommunityAuthSession sess{};
    {
      std::lock_guard<std::mutex> lk(comm_mutex_);
      if (comm_auth_gen_ != auth_gen || !comm_session_.is_authenticated()) return false;
      sess = comm_session_;
    }
    // Check if another plugin instance already refreshed the token on disk
    assets::CommunityAuthSession disk_sess{};
    if (assets::CommunityClient::load_session(community_session_path(), disk_sess) &&
        disk_sess.user_id == sess.user_id && !disk_sess.access_token.empty() &&
        disk_sess.access_token != sess.access_token &&
        disk_sess.expires_at_unix > sess.expires_at_unix) {
      std::lock_guard<std::mutex> lk(comm_mutex_);
      if (comm_auth_gen_ != auth_gen) return false;
      comm_session_ = disk_sess;
      out_token = comm_session_.access_token;
      return true;
    }
    if (sess.refresh_token.empty()) {
      if (open_signin_on_expire) {
        std::lock_guard<std::mutex> lk(comm_mutex_);
        if (comm_auth_gen_ == auth_gen) {
          comm_session_ = assets::CommunityAuthSession{};
          comm_modal_ = 2;
          comm_toast_ = "Session expired. Please sign in again.";
        }
        assets::CommunityClient::clear_session(community_session_path());
        request_ui_redraw();
      }
      return false;
    }
    int status_code = 0;
    std::string ref_err;
    const bool ok = assets::CommunityClient::refresh_access_token(
        assets::CommunityClient::default_endpoints(), sess, &ref_err, cancel, {}, &status_code);
    if (cancel && cancel->load(std::memory_order_acquire)) return false;
    if (ok) {
      // Persist rotated refresh_token immediately so a subsequent 400 never orphans the session
      assets::CommunityAuthSession to_save{};
      bool accepted = false;
      {
        std::lock_guard<std::mutex> lk(comm_mutex_);
        if (comm_auth_gen_ == auth_gen) {
          comm_session_ = sess;
          to_save = comm_session_;
          out_token = comm_session_.access_token;
          accepted = true;
        }
      }
      if (accepted) {
        assets::CommunityClient::save_session(community_session_path(), to_save);
      }
      return accepted;
    }
    if (status_code == 400 || status_code == 401) {
      // Refresh token is permanently invalid/revoked: clear dead session cleanly
      bool cleared = false;
      {
        std::lock_guard<std::mutex> lk(comm_mutex_);
        if (comm_auth_gen_ == auth_gen) {
          ++comm_auth_gen_;
          comm_session_ = assets::CommunityAuthSession{};
          comm_fav_only_ = false;
          comm_profile_favorites_.clear();
          if (open_signin_on_expire) {
            comm_modal_ = 2;
            comm_toast_ = "Session expired. Please sign in again.";
          }
          cleared = true;
        }
      }
      if (cleared) {
        assets::CommunityClient::clear_session(community_session_path());
        request_ui_redraw();
      }
    }
    return false;
  }

  bool ensure_fresh_community_token(std::string& out_token, uint64_t auth_gen,
                                    const std::atomic<bool>* cancel,
                                    bool open_signin_on_expire) {
    assets::CommunityAuthSession sess{};
    {
      std::lock_guard<std::mutex> lk(comm_mutex_);
      if (comm_auth_gen_ != auth_gen) return false;
      sess = comm_session_;
    }
    if (!sess.is_authenticated()) {
      out_token.clear();
      return !open_signin_on_expire;
    }
    const int64_t now_s = std::chrono::duration_cast<std::chrono::seconds>(
                              std::chrono::system_clock::now().time_since_epoch())
                              .count();
    if (sess.expires_at_unix > 0 && now_s + 60 >= sess.expires_at_unix) {
      if (refresh_community_token_on_401(out_token, auth_gen, cancel, open_signin_on_expire)) {
        return true;
      }
      if (open_signin_on_expire) return false;
    }
    out_token = sess.access_token;
    return true;
  }

  void prefetch_community_avatar(const std::string& url) {
    if (url.empty()) return;
    {
      std::lock_guard<std::mutex> lk(comm_mutex_);
      if (comm_avatar_paths_.count(url) > 0) return;
    }
    spawn_t3k_worker(113, [this, url](const std::shared_ptr<std::atomic<bool>>& cancel) {
      std::filesystem::path cached;
      if (assets::CommunityClient::download_avatar_to_cache(
              url, community_avatar_cache_dir(), cached, cancel.get())) {
        std::lock_guard<std::mutex> lk(comm_mutex_);
        comm_avatar_paths_[url] = cached.string();
        request_ui_redraw();
      }
    });
  }

  void fetch_community_feed_page(int page, bool append) {
    assets::CommunityFeedQuery q{};
    uint64_t feed_gen = 0;
    uint64_t auth_gen = 0;
    {
      std::lock_guard<std::mutex> lk(comm_mutex_);
      if (append) {
        comm_loading_more_ = true;
      } else {
        comm_loading_ = true;
        comm_error_.clear();
      }
      feed_gen = ++comm_feed_gen_;
      auth_gen = comm_auth_gen_;
      q.query = comm_query_;
      q.category = comm_category_;
      q.sort = comm_sort_;
      q.native_only = comm_native_only_;
      q.fav_only = comm_fav_only_;
      q.compat = comm_compat_;
      q.rig_type = comm_rig_type_;
      q.verified_only = comm_verified_only_;
      q.featured_only = comm_featured_only_;
      q.private_scope = comm_private_scope_ && comm_session_.is_authenticated() &&
                        (comm_session_.in_private_circle || comm_session_.is_admin);
      q.tags = comm_tags_;
      q.page = page;
      q.page_size = 24;
    }
    request_ui_redraw();
    spawn_t3k_worker(102, [this, q, append, feed_gen, auth_gen](
                              const std::shared_ptr<std::atomic<bool>>& cancel) {
      std::string token;
      ensure_fresh_community_token(token, auth_gen, cancel.get(), /*open_signin_on_expire=*/false);
      if (!append && q.page == 1 && !token.empty()) {
        assets::CommunityAuthSession me_sess{};
        {
          std::lock_guard<std::mutex> lk(comm_mutex_);
          if (comm_auth_gen_ == auth_gen) me_sess = comm_session_;
        }
        me_sess.access_token = token;
        int me_status = 0;
        if (assets::CommunityClient::fetch_me(assets::CommunityClient::default_endpoints(),
                                              me_sess, nullptr, cancel.get(), {}, &me_status)) {
          assets::CommunityAuthSession to_save{};
          bool updated = false;
          {
            std::lock_guard<std::mutex> lk(comm_mutex_);
            if (comm_auth_gen_ == auth_gen) {
              comm_session_.handle = me_sess.handle;
              comm_session_.display_name = me_sess.display_name;
              comm_session_.avatar_url = me_sess.avatar_url;
              comm_session_.bio = me_sess.bio;
              comm_session_.website_url = me_sess.website_url;
              comm_session_.youtube_url = me_sess.youtube_url;
              comm_session_.instagram_url = me_sess.instagram_url;
              comm_session_.is_verified = me_sess.is_verified;
              comm_session_.is_admin = me_sess.is_admin;
              comm_session_.in_private_circle = me_sess.in_private_circle || me_sess.is_admin;
              to_save = comm_session_;
              updated = true;
            }
          }
          if (updated) {
            assets::CommunityClient::save_session(community_session_path(), to_save);
          }
        }
      }
      auto pg = assets::CommunityClient::fetch_rigs(
          assets::CommunityClient::default_endpoints(), token, q, cancel.get());
      if (pg.status_code == 401 &&
          refresh_community_token_on_401(token, auth_gen, cancel.get(), /*open_signin_on_expire=*/false)) {
        pg = assets::CommunityClient::fetch_rigs(
            assets::CommunityClient::default_endpoints(), token, q, cancel.get());
      }
      if (cancel->load(std::memory_order_acquire)) return;
      if (pg.error.empty()) {
        for (auto& item : pg.items) {
          if (cancel->load(std::memory_order_acquire)) break;
          if (!item.board_image_url.empty()) {
            std::filesystem::path cached;
            if (assets::CommunityClient::download_board_png_to_cache(
                    item.board_image_url, item.id, community_board_cache_dir(), cached,
                    cancel.get(), {}, item.is_private ? token : std::string())) {
              item.local_board_png_path = cached.string();
            }
          }
          if (!item.author.avatar_url.empty()) {
            bool have_av = false;
            {
              std::lock_guard<std::mutex> alk(comm_mutex_);
              have_av = comm_avatar_paths_.count(item.author.avatar_url) > 0;
            }
            if (!have_av) {
              std::filesystem::path av_cached;
              if (assets::CommunityClient::download_avatar_to_cache(
                      item.author.avatar_url, community_avatar_cache_dir(), av_cached,
                      cancel.get())) {
                std::lock_guard<std::mutex> alk(comm_mutex_);
                comm_avatar_paths_[item.author.avatar_url] = av_cached.string();
              }
            }
          }
        }
      }
      if (cancel->load(std::memory_order_acquire)) return;
      {
        std::lock_guard<std::mutex> lk(comm_mutex_);
        if (feed_gen != comm_feed_gen_) return;
        comm_loading_ = false;
        comm_loading_more_ = false;
        if (!pg.error.empty()) {
          // Preserve cached rigs on error (TASTE-CORE C15).
          comm_error_ = pg.error;
        } else {
          comm_error_.clear();
          comm_page_ = pg.page;
          comm_total_ = pg.total;
          comm_has_more_ = pg.has_more;
          if (append) {
            for (auto& item : pg.items) {
              const bool dup = std::any_of(comm_items_.begin(), comm_items_.end(),
                                           [&](const auto& c) { return c.id == item.id; });
              if (!dup) comm_items_.push_back(std::move(item));
            }
          } else {
            comm_items_ = std::move(pg.items);
          }
          ++comm_items_rev_;
        }
      }
      request_ui_redraw();
    });
  }

  void start_or_save_community_rig(const std::string& id_or_slug, bool for_save,
                                   bool allow_without_t3k) {
    if (id_or_slug.empty()) return;
    std::optional<assets::CommunityRigItem> cached;
    std::optional<assets::CommunityRigItem> live_audition_save;
    uint64_t auth_gen = 0;
    {
      std::lock_guard<std::mutex> lk(comm_mutex_);
      auth_gen = comm_auth_gen_;
      if (for_save &&
          std::find(comm_saved_ids_.begin(), comm_saved_ids_.end(), id_or_slug) !=
              comm_saved_ids_.end()) {
        comm_toast_ = "Already saved in Presets";
        request_ui_redraw();
        return;
      }
      if (for_save && comm_auditioning_ &&
          (comm_audition_rig_id_ == id_or_slug || comm_audition_slug_ == id_or_slug)) {
        if (std::find(comm_saved_ids_.begin(), comm_saved_ids_.end(), comm_audition_rig_id_) !=
            comm_saved_ids_.end()) {
          comm_toast_ = "Already saved in Presets";
          request_ui_redraw();
          return;
        }
        assets::CommunityRigItem live_rig{};
        live_rig.id = comm_audition_rig_id_;
        live_rig.slug = comm_audition_slug_;
        live_rig.title = comm_audition_title_;
        live_rig.category = comm_audition_category_;
        live_rig.author.handle = comm_audition_author_;
        live_audition_save = std::move(live_rig);
      } else if (comm_detail_rig_.has_preset_json &&
                 !(comm_detail_rig_.is_private && comm_detail_rig_.has_bundle) &&
                 (comm_detail_rig_.id == id_or_slug || comm_detail_rig_.slug == id_or_slug)) {
        if (for_save &&
            std::find(comm_saved_ids_.begin(), comm_saved_ids_.end(), comm_detail_rig_.id) !=
                comm_saved_ids_.end()) {
          comm_toast_ = "Already saved in Presets";
          request_ui_redraw();
          return;
        }
        cached = comm_detail_rig_;
      }
    }
    if (live_audition_save.has_value()) {
      apply_resolved_community_rig_main_thread(*live_audition_save, {}, /*for_save=*/true);
      return;
    }
    if (cached.has_value()) {
      resolve_and_apply_community_rig(*cached, for_save, allow_without_t3k, /*on_main_thread=*/true);
      return;
    }
    uint64_t apply_gen = 0;
    {
      std::lock_guard<std::mutex> lk(comm_mutex_);
      apply_gen = ++comm_apply_gen_;
      comm_resolving_t3k_ = true;
      comm_resolving_label_ = "Loading rig...";
    }
    request_ui_redraw();
    const int worker_kind = for_save ? 114 : 104;
    spawn_t3k_worker(worker_kind, [this, id_or_slug, for_save, allow_without_t3k, auth_gen,
                                   apply_gen](const std::shared_ptr<std::atomic<bool>>& cancel) {
      std::string token;
      ensure_fresh_community_token(token, auth_gen, cancel.get(), /*open_signin_on_expire=*/false);
      assets::CommunityRigItem rig{};
      std::string err;
      int status_code = 0;
      const bool ok = assets::CommunityClient::fetch_rig_detail(
          assets::CommunityClient::default_endpoints(), token, id_or_slug, rig, &err, cancel.get(),
          {}, &status_code);
      if (cancel->load(std::memory_order_acquire)) return;
      {
        std::lock_guard<std::mutex> lk(comm_mutex_);
        if (apply_gen != comm_apply_gen_) return;
        comm_resolving_t3k_ = false;
        comm_resolving_label_.clear();
        if (!ok) {
          comm_error_ = err.empty() ? "Could not load rig" : err;
        }
      }
      if (ok && !cancel->load(std::memory_order_acquire)) {
        if (rig.is_private && rig.has_bundle) {
          {
            std::lock_guard<std::mutex> lk(comm_mutex_);
            if (apply_gen != comm_apply_gen_) return;
            comm_resolving_t3k_ = true;
            comm_resolving_label_ = "Downloading private rig...";
          }
          request_ui_redraw();
          std::error_code ec;
          const auto cache_dir = community_board_cache_dir();
          std::filesystem::create_directories(cache_dir, ec);
          static std::atomic<uint64_t> priv_dl_seq{0};
          const auto dest_bundle =
              cache_dir /
              ("priv_" + rig.id + "_" +
               std::to_string(priv_dl_seq.fetch_add(1u, std::memory_order_relaxed)) + ".namrig");
          std::string dl_err;
          int dl_status = 0;
          bool dl_ok = assets::CommunityClient::download_rig_bundle(
              assets::CommunityClient::default_endpoints(), token, rig.id, dest_bundle, &dl_err,
              cancel.get(), {}, &dl_status);
          if (!dl_ok && dl_status == 401 &&
              refresh_community_token_on_401(token, auth_gen, cancel.get(),
                                             /*open_signin_on_expire=*/false)) {
            dl_err.clear();
            dl_ok = assets::CommunityClient::download_rig_bundle(
                assets::CommunityClient::default_endpoints(), token, rig.id, dest_bundle, &dl_err,
                cancel.get(), {}, &dl_status);
          }
          if (cancel->load(std::memory_order_acquire)) {
            std::filesystem::remove(dest_bundle, ec);
            return;
          }
          {
            std::lock_guard<std::mutex> lk(comm_mutex_);
            if (apply_gen != comm_apply_gen_) {
              std::filesystem::remove(dest_bundle, ec);
              return;
            }
            comm_resolving_t3k_ = false;
            comm_resolving_label_.clear();
            if (!dl_ok) {
              comm_error_ = dl_err.empty() ? "Could not download private rig bundle" : dl_err;
            } else {
              CommPendingApply pa{};
              pa.rig = rig;
              pa.for_save = for_save;
              pa.bundle_path = dest_bundle.string();
              pa.gen = ++comm_apply_gen_;
              comm_pending_apply_ = std::move(pa);
            }
          }
          request_ui_redraw();
          if (dl_ok && host_ && host_->request_callback) {
            host_->request_callback(host_);
          }
        } else {
          resolve_and_apply_community_rig(rig, for_save, allow_without_t3k,
                                          /*on_main_thread=*/false);
        }
      }
      request_ui_redraw();
    });
  }

  void queue_community_apply_for_main_thread(
      assets::CommunityRigItem rig,
      std::unordered_map<std::string, std::string> resolved_paths,
      bool for_save) {
    {
      std::lock_guard<std::mutex> lk(comm_mutex_);
      CommPendingApply pa{};
      pa.rig = std::move(rig);
      pa.resolved_paths = std::move(resolved_paths);
      pa.for_save = for_save;
      pa.gen = ++comm_apply_gen_;
      comm_pending_apply_ = std::move(pa);
    }
    request_ui_redraw();
    if (host_ && host_->request_callback) {
      host_->request_callback(host_);
    }
  }

  bool drain_pending_community_apply_main_thread() {
    std::optional<CommPendingApply> pending;
    {
      std::lock_guard<std::mutex> lk(comm_mutex_);
      if (!comm_pending_apply_.has_value()) return false;
      pending = std::move(comm_pending_apply_);
      comm_pending_apply_.reset();
    }
    if (!pending->bundle_path.empty()) {
      std::error_code ec;
      if (!pending->for_save) {
        // Live Audition of Private Vault bundle: extract custom assets + apply without saving a preset
        assets::RigBundleImportResult res;
        {
          std::lock_guard<std::recursive_mutex> alk(asset_mutex_);
          res = assets::import_rig_bundle_from_file(std::filesystem::path(pending->bundle_path),
                                                    user_asset_library_);
        }
        std::filesystem::remove(pending->bundle_path, ec);
        if (!res.ok) {
          std::lock_guard<std::mutex> lk(comm_mutex_);
          comm_error_ = res.error.empty() ? "Could not audition private rig bundle" : res.error;
          comm_toast_ = comm_error_;
          request_ui_redraw();
          return true;
        }
        bool need_capture = false;
        {
          std::lock_guard<std::mutex> lk(comm_mutex_);
          need_capture = !comm_auditioning_;
        }
        if (need_capture) {
          nlohmann::json snap = serialize_state_to_json();
          std::lock_guard<std::recursive_mutex> alk(asset_mutex_);
          std::lock_guard<std::mutex> clk(comm_mutex_);
          if (!comm_auditioning_) {
            pre_audition_state_json_ = std::move(snap);
            pre_audition_preset_id_ = active_preset_id_;
            pre_audition_preset_name_ = active_preset_name_;
            pre_audition_preset_folder_ = active_preset_folder_;
            pre_audition_preset_tag_ = active_preset_tag_;
            pre_audition_dirty_ = preset_dirty_.load(std::memory_order_relaxed);
          }
        }
        if (!apply_state_json(res.preset_json, /*respect_locks=*/true, /*from_preset_load=*/true,
                              "community:" + pending->rig.id)) {
          std::lock_guard<std::mutex> clk(comm_mutex_);
          if (need_capture) pre_audition_state_json_.reset();
          comm_error_ = "Could not load private rig.";
          comm_toast_ = comm_error_;
          request_ui_redraw();
          return true;
        }
        {
          std::lock_guard<std::mutex> clk(comm_mutex_);
          comm_auditioning_ = true;
          comm_audition_rig_id_ = pending->rig.id;
          comm_audition_slug_ = pending->rig.slug;
          comm_audition_title_ = pending->rig.title;
          comm_audition_author_ = pending->rig.author.handle;
          comm_audition_category_ = pending->rig.category;
        }
        request_ui_redraw();
        return true;
      }

      std::vector<std::string> missing;
      std::string pname;
      std::string err;
      bool already_existed = false;
      const bool ok = import_rig_bundle_impl(pending->bundle_path, pending->rig.id, missing, pname,
                                             err, &already_existed);
      std::filesystem::remove(pending->bundle_path, ec);
      {
        std::lock_guard<std::mutex> lk(comm_mutex_);
        if (ok) {
          if (!pending->rig.id.empty() &&
              std::find(comm_saved_ids_.begin(), comm_saved_ids_.end(), pending->rig.id) ==
                  comm_saved_ids_.end()) {
            comm_saved_ids_.push_back(pending->rig.id);
          }
          comm_toast_ = (already_existed ? "Already in Presets \xC2\xB7 "
                                         : "Imported private rig \xC2\xB7 ") +
                        (pname.empty() ? pending->rig.title : pname);
        } else {
          comm_error_ = err.empty() ? "Could not import private rig bundle" : err;
        }
      }
      if (ok && !already_existed && !pending->rig.id.empty()) {
        const std::string rid = pending->rig.id;
        uint64_t auth_gen = 0;
        {
          std::lock_guard<std::mutex> lk(comm_mutex_);
          auth_gen = comm_auth_gen_;
        }
        spawn_t3k_worker(116, [this, rid, auth_gen](
                                  const std::shared_ptr<std::atomic<bool>>& cancel) {
          std::string tok;
          ensure_fresh_community_token(tok, auth_gen, cancel.get(), false);
          assets::CommunityClient::record_download(
              assets::CommunityClient::default_endpoints(), tok, rid, nullptr, cancel.get());
        });
      }
      request_ui_redraw();
      return true;
    }
    apply_resolved_community_rig_main_thread(pending->rig, pending->resolved_paths,
                                             pending->for_save);
    return true;
  }

  void resolve_and_apply_community_rig(const assets::CommunityRigItem& rig, bool for_save,
                                       bool allow_without_t3k, bool on_main_thread = false) {
    const auto refs = assets::CommunityClient::collect_t3k_uris(rig.preset_json);
    std::unordered_map<std::string, std::string> resolved_paths;
    struct MissingT3kEntry {
      assets::CommunityTone3000Ref ref;
      std::string orig_key;
    };
    std::vector<MissingT3kEntry> missing;
    for (const auto& ref : refs) {
      const std::string local = assets::CommunityClient::find_local_t3k_asset(
          user_asset_library_.root_dir(), ref.tone_id, ref.variant_id);
      const std::string orig_key = ref.tone_id + "/" + ref.variant_id;
      if (!local.empty()) {
        resolved_paths[orig_key] = local;
      } else {
        auto enriched = ref;
        for (const auto& tr : rig.tone3000_refs) {
          if (tr.tone_id == ref.tone_id &&
              (ref.variant_id.empty() || tr.variant_id == ref.variant_id)) {
            enriched = tr;
            break;
          }
        }
        missing.push_back({std::move(enriched), orig_key});
      }
    }

    if (!missing.empty() && !allow_without_t3k) {
      assets::Tone3000AuthSession t3k_sess{};
      {
        std::lock_guard<std::mutex> lk(t3k_browser_mutex_);
        t3k_sess = t3k_session_;
      }
      if (!t3k_sess.is_authenticated()) {
        std::lock_guard<std::mutex> lk(comm_mutex_);
        comm_pending_t3k_rig_ = rig;
        comm_pending_t3k_save_ = for_save;
        comm_t3k_prompt_title_ = missing.front().ref.title;
        comm_modal_ = 3;
        request_ui_redraw();
        return;
      }

      {
        std::lock_guard<std::mutex> lk(comm_mutex_);
        comm_resolving_t3k_ = true;
        comm_resolving_label_ = "Downloading " + missing.front().ref.title + "...";
      }
      request_ui_redraw();
      const int worker_kind = for_save ? 114 : 104;
      spawn_t3k_worker(worker_kind, [this, rig, for_save, missing = std::move(missing),
                                     resolved_paths = std::move(resolved_paths), t3k_sess](
                                        const std::shared_ptr<std::atomic<bool>>& cancel) mutable {
        const auto ep = assets::Tone3000Client::default_endpoints();
        const int64_t now_s = std::chrono::duration_cast<std::chrono::seconds>(
                                  std::chrono::system_clock::now().time_since_epoch())
                                  .count();
        if (t3k_sess.expires_at_unix > 0 && now_s + 60 >= t3k_sess.expires_at_unix &&
            !t3k_sess.refresh_token.empty()) {
          if (assets::Tone3000Client::refresh_access_token(
                  ep, assets::Tone3000Client::default_client_id(), t3k_sess, nullptr,
                  cancel.get())) {
            assets::Tone3000Client::save_session(tone3000_session_path(), t3k_sess);
            std::lock_guard<std::mutex> blk(t3k_browser_mutex_);
            t3k_session_ = t3k_sess;
          }
        }
        bool all_ok = true;
        std::string dl_err;
        for (const auto& entry : missing) {
          const auto& m = entry.ref;
          if (cancel->load(std::memory_order_acquire)) {
            all_ok = false;
            break;
          }
          const auto models = assets::Tone3000Client::fetch_tone_models(
              ep, t3k_sess.access_token, m.tone_id, &dl_err, cancel.get());
          if (models.empty()) {
            all_ok = false;
            break;
          }
          assets::Tone3000ModelVariant chosen = models.front();
          if (!m.variant_id.empty()) {
            for (const auto& mv : models) {
              if (mv.id == m.variant_id) {
                chosen = mv;
                break;
              }
            }
          }
          assets::Tone3000ToneItem item{};
          item.id = m.tone_id;
          item.title = m.title;
          item.creator = m.creator;
          item.gear = m.gear;
          item.format = m.format;
          std::filesystem::path saved;
          if (!assets::Tone3000Client::download_model_variant(
                  ep, t3k_sess.access_token, item, chosen, user_asset_library_.tone3000_dir(),
                  saved, &dl_err, {}, cancel.get())) {
            all_ok = false;
            break;
          }
          resolved_paths[entry.orig_key] = saved.string();
          resolved_paths[m.tone_id + "/" + m.variant_id] = saved.string();
        }
        if (all_ok) {
          std::lock_guard<std::recursive_mutex> alk(asset_mutex_);
          user_asset_library_.rescan();
        }
        {
          std::lock_guard<std::mutex> lk(comm_mutex_);
          comm_resolving_t3k_ = false;
          comm_resolving_label_.clear();
          if (!all_ok && !dl_err.empty() && !cancel->load(std::memory_order_acquire)) {
            comm_error_ = dl_err;
          }
        }
        if (all_ok && !cancel->load(std::memory_order_acquire)) {
          queue_community_apply_for_main_thread(rig, std::move(resolved_paths), for_save);
        }
        request_ui_redraw();
      });
      return;
    }

    if (on_main_thread) {
      apply_resolved_community_rig_main_thread(rig, resolved_paths, for_save);
    } else {
      queue_community_apply_for_main_thread(rig, std::move(resolved_paths), for_save);
    }
  }

  void apply_resolved_community_rig_main_thread(
      const assets::CommunityRigItem& rig,
      const std::unordered_map<std::string, std::string>& resolved_paths,
      bool for_save) {
    const nlohmann::json resolved_json = assets::CommunityClient::remap_t3k_uris(
        rig.preset_json, [&](const std::string& tid, const std::string& vid) -> std::string {
          auto it = resolved_paths.find(tid + "/" + vid);
          if (it != resolved_paths.end()) return it->second;
          return std::string();
        });

    if (for_save) {
      bool saving_live_audition = false;
      {
        std::lock_guard<std::mutex> lk(comm_mutex_);
        saving_live_audition =
            comm_auditioning_ && !rig.id.empty() && comm_audition_rig_id_ == rig.id;
      }
      nlohmann::json save_json =
          saving_live_audition ? serialize_state_to_json() : resolved_json;
      const std::string folder = assets::CommunityClient::category_to_folder(rig.category);
      std::string new_id;
      std::string saved_name;
      std::string saved_folder = folder;
      bool already_existed = false;
      if (const auto* existing = preset_manager_.find_identical_user_preset(save_json, rig.id)) {
        already_existed = true;
        new_id = existing->id;
        saved_name = existing->name;
        saved_folder = existing->folder;
      } else {
        if (!rig.id.empty()) {
          if (!save_json.contains("preset_meta") || !save_json["preset_meta"].is_object()) {
            save_json["preset_meta"] = nlohmann::json::object();
          }
          save_json["preset_meta"]["community_rig_id"] = rig.id;
        }
        const std::string unique_title = preset_manager_.unique_preset_name(folder, rig.title);
        std::string err;
        if (!preset_manager_.save_user_preset(folder, unique_title, {}, save_json, new_id, err,
                                              /*allow_overwrite=*/false)) {
          std::lock_guard<std::mutex> lk(comm_mutex_);
          comm_error_ = err.empty() ? "Could not save preset." : err;
          comm_toast_ = comm_error_;
          request_ui_redraw();
          return;
        }
        saved_name = unique_title;
      }
      if (!saving_live_audition &&
          !apply_state_json(save_json, /*respect_locks=*/true, /*from_preset_load=*/true,
                            new_id)) {
        std::lock_guard<std::mutex> lk(comm_mutex_);
        comm_error_ = "Saved preset could not be loaded.";
        comm_toast_ = comm_error_;
        request_ui_redraw();
        return;
      }
      {
        std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
        active_preset_id_ = new_id;
        if (const auto* entry = preset_manager_.find_by_id(new_id)) {
          active_preset_name_ = entry->name;
          active_preset_folder_ = entry->folder;
          active_preset_tag_ = entry->tag;
        } else {
          active_preset_name_ = saved_name;
          active_preset_folder_ = saved_folder;
        }
        preset_dirty_.store(false, std::memory_order_relaxed);
        sync_preset_indices_locked();
        refresh_missing_asset_paths_locked();
      }
      preset_rev_.fetch_add(1u, std::memory_order_relaxed);
      preset_load_seq_.fetch_add(1u, std::memory_order_relaxed);
      uint64_t auth_gen = 0;
      {
        std::lock_guard<std::mutex> lk(comm_mutex_);
        comm_auditioning_ = false;
        pre_audition_state_json_.reset();
        comm_audition_rig_id_.clear();
        comm_audition_slug_.clear();
        comm_audition_title_.clear();
        comm_audition_author_.clear();
        comm_audition_category_.clear();
        if (!rig.id.empty() &&
            std::find(comm_saved_ids_.begin(), comm_saved_ids_.end(), rig.id) ==
                comm_saved_ids_.end()) {
          comm_saved_ids_.push_back(rig.id);
        }
        comm_toast_ = already_existed ? ("Already in Presets \xC2\xB7 " + saved_name)
                                      : ("Saved to " + saved_folder);
        auth_gen = comm_auth_gen_;
      }
      if (!already_existed) {
      spawn_t3k_worker(106, [this, rid = rig.id, auth_gen](
                                const std::shared_ptr<std::atomic<bool>>& cancel) {
        std::string token;
        ensure_fresh_community_token(token, auth_gen, cancel.get(), /*open_signin_on_expire=*/false);
        int new_dl = 0;
        if (assets::CommunityClient::record_download(
                assets::CommunityClient::default_endpoints(), token, rid, &new_dl, cancel.get())) {
          std::lock_guard<std::mutex> lk(comm_mutex_);
          for (auto& r : comm_items_) {
            if (r.id == rid) r.downloads_count = new_dl;
          }
          if (comm_detail_rig_.id == rid) comm_detail_rig_.downloads_count = new_dl;
          ++comm_items_rev_;
        }
        request_ui_redraw();
      });
      }
      request_ui_redraw();
      return;
    }

    // Zero-loss Live Audition snapshot (only capture on first entry!)
    bool need_capture = false;
    {
      std::lock_guard<std::mutex> lk(comm_mutex_);
      need_capture = !comm_auditioning_;
    }
    if (need_capture) {
      nlohmann::json snap = serialize_state_to_json();
      std::lock_guard<std::recursive_mutex> alk(asset_mutex_);
      std::lock_guard<std::mutex> clk(comm_mutex_);
      if (!comm_auditioning_) {
        pre_audition_state_json_ = std::move(snap);
        pre_audition_preset_id_ = active_preset_id_;
        pre_audition_preset_name_ = active_preset_name_;
        pre_audition_preset_folder_ = active_preset_folder_;
        pre_audition_preset_tag_ = active_preset_tag_;
        pre_audition_dirty_ = preset_dirty_.load(std::memory_order_relaxed);
      }
    }
    if (!apply_state_json(resolved_json, /*respect_locks=*/true, /*from_preset_load=*/true,
                          "community:" + rig.id)) {
      std::lock_guard<std::mutex> clk(comm_mutex_);
      if (need_capture) {
        pre_audition_state_json_.reset();
      }
      comm_error_ = "Could not load Community rig.";
      comm_toast_ = comm_error_;
      request_ui_redraw();
      return;
    }
    {
      std::lock_guard<std::mutex> clk(comm_mutex_);
      comm_auditioning_ = true;
      comm_audition_rig_id_ = rig.id;
      comm_audition_slug_ = rig.slug;
      comm_audition_title_ = rig.title;
      comm_audition_author_ = rig.author.handle;
      comm_audition_category_ = rig.category;
    }
    request_ui_redraw();
  }

  void request_ui_redraw() const {
    pending_bg_redraw_.store(true, std::memory_order_release);
  }

  void spawn_t3k_worker(int kind, std::function<void(const std::shared_ptr<std::atomic<bool>>&)> fn) {
    std::lock_guard<std::mutex> lk(t3k_workers_mutex_);
    if (t3k_shutdown_.load(std::memory_order_acquire)) return;
    for (auto it = t3k_workers_.begin(); it != t3k_workers_.end();) {
      if (it->done->load(std::memory_order_acquire)) {
        if (it->th.joinable()) it->th.join();
        it = t3k_workers_.erase(it);
      } else {
        if (it->kind == kind) {
          it->cancel->store(true, std::memory_order_release);
        }
        ++it;
      }
    }
    auto done = std::make_shared<std::atomic<bool>>(false);
    auto cancel = std::make_shared<std::atomic<bool>>(false);
    std::thread th([fn = std::move(fn), done, cancel]() {
      fn(cancel);
      done->store(true, std::memory_order_release);
    });
    t3k_workers_.push_back({kind, std::move(th), std::move(done), std::move(cancel)});
  }

  void shutdown_t3k_workers() {
    t3k_shutdown_.store(true, std::memory_order_release);
    assets::detail::platform_close_webview_modal();
    tone3000_client_.cancel();
    for (;;) {
      std::vector<T3kWorkerEntry> local;
      {
        std::lock_guard<std::mutex> lk(t3k_workers_mutex_);
        if (t3k_workers_.empty()) break;
        for (auto& w : t3k_workers_) {
          w.cancel->store(true, std::memory_order_release);
        }
        local = std::move(t3k_workers_);
        t3k_workers_.clear();
      }
      for (auto& w : local) {
        if (w.th.joinable()) w.th.join();
      }
    }
  }

  void ensure_valid_t3k_token(const assets::Tone3000Endpoints& ep,
                              assets::Tone3000AuthSession& sess,
                              const std::atomic<bool>* cancel) {
    if (!sess.is_authenticated() || sess.refresh_token.empty()) return;
    const auto now_s = std::chrono::duration_cast<std::chrono::seconds>(
                           std::chrono::system_clock::now().time_since_epoch())
                           .count();
    if (sess.expires_at_unix > 0 && now_s >= sess.expires_at_unix - 120) {
      if (assets::Tone3000Client::refresh_access_token(
              ep, assets::Tone3000Client::default_client_id(), sess, nullptr, cancel)) {
        assets::Tone3000Client::save_session(tone3000_session_path(), sess);
        std::lock_guard<std::mutex> lk(t3k_browser_mutex_);
        t3k_session_ = sess;
      }
    }
  }

  bool apply_t3k_loaded_file(const T3kPendingLoad& pl, uint8_t* out_zone = nullptr,
                             int32_t* out_slot_uid = nullptr) {
    std::string ext = std::filesystem::path(pl.path).extension().string();
    for (char& ch : ext) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    std::string gear_lo = pl.gear;
    for (char& ch : gear_lo) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    std::string fmt_lo = pl.format;
    for (char& ch : fmt_lo) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    const bool is_space = (gear_lo == "space" || gear_lo == "spaces");
    const bool is_experimental = (gear_lo == "experimental");
    const bool is_full_rig = (gear_lo == "amp-cab" || gear_lo == "amp_cab" || gear_lo == "full-rig");
    const bool is_amp_only = (gear_lo == "amp");
    const bool is_ir = (ext == ".wav") || (fmt_lo == "ir") ||
                       (gear_lo == "cab" || gear_lo == "ir" || is_space);
    // T8/T9: IR pedals/outboard/spaces/experimental route to Reverb (IR engine) so they never overwrite Cab A
    const bool is_reverb_ir =
        is_ir && (is_space || is_experimental || gear_lo == "pedal" || gear_lo == "outboard");
    const bool is_pedal =
        !is_ir && (gear_lo == "pedal" || gear_lo == "outboard" || is_experimental);

    auto finish_meta = [&](uint8_t zone, int32_t uid) {
      if (out_zone) *out_zone = zone;
      if (out_slot_uid) *out_slot_uid = uid;
    };
    auto ensure_core_present = [&](dsp::ModuleType core_t) -> int32_t {
      int32_t uid = 0;
      {
        std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
        const auto& snap = (is_dual_enabled_atomic() && active_edit_chain_ == 1) ? chain_b_snap_ : chain_snap_;
        const int idx = snap.find_first_index(core_t);
        if (idx >= 0) uid = snap.slots[static_cast<size_t>(idx)].uid;
      }
      if (uid <= 0) {
        const int32_t added = add_chain_module(core_t, -1);
        if (added > 0) uid = added;
      }
      return uid;
    };
    auto load_into_reverb_ir = [&]() -> bool {
      const int32_t rev_uid = ensure_core_present(dsp::ModuleType::kReverb);
      const bool ok = load_custom_file(ui::CustomSlot::kReverbIr, pl.path);
      if (ok) {
        if (rev_uid > 0) {
          set_slot_seg(rev_uid, 1);
          set_slot_enabled(rev_uid, true);
        }
        finish_meta(2u, rev_uid);
      }
      return ok;
    };

    // Optional Chain A (-2) / Chain B (-3) targeting when Dual Split is active
    if (is_dual_enabled_atomic()) {
      if (pl.slot_uid == -2) set_active_edit_chain(0);
      else if (pl.slot_uid == -3) set_active_edit_chain(1);
    }
    const int32_t eff_slot_uid =
        (pl.slot_uid == -2 || pl.slot_uid == -3) ? -1 : pl.slot_uid;

    if (pl.target_kind == 7u) {
      load_new_blank_rig();
    }

    if (pl.target_kind == 1u) {
      const int32_t cab_uid = ensure_core_present(dsp::ModuleType::kCab);
      const bool ok = load_custom_file(ui::CustomSlot::kCabAIr, pl.path);
      if (ok) {
        if (cab_uid > 0) set_slot_enabled(cab_uid, true);
        finish_meta(3u, cab_uid);
      }
      return ok;
    }
    if (pl.target_kind == 2u) {
      const int32_t cab_uid = ensure_core_present(dsp::ModuleType::kCab);
      set_slot_cab_b_enabled(true);
      const bool ok = load_custom_file(ui::CustomSlot::kCabBIr, pl.path);
      if (ok) {
        if (cab_uid > 0) set_slot_enabled(cab_uid, true);
        finish_meta(3u, cab_uid);
      }
      return ok;
    }
    if (pl.target_kind == 3u) {
      const bool ok = set_slot_custom_nam(eff_slot_uid, pl.path);
      if (ok) finish_meta(0u, eff_slot_uid);
      return ok;
    }
    if (pl.target_kind == 5u) {
      // T8: If user clicks '+' on an IR tone, route it to Reverb instead of creating an empty NAM Pedal
      if (is_ir) {
        return is_reverb_ir ? load_into_reverb_ir() : [&]() {
          const int32_t cab_uid = ensure_core_present(dsp::ModuleType::kCab);
          const bool ok = load_custom_file(ui::CustomSlot::kCabAIr, pl.path);
          if (ok) {
            if (cab_uid > 0) set_slot_enabled(cab_uid, true);
            finish_meta(3u, cab_uid);
          }
          return ok;
        }();
      }
      const int32_t uid = add_chain_module(dsp::ModuleType::kNamPedal, eff_slot_uid);
      const bool ok = (uid > 0) ? set_slot_custom_nam(uid, pl.path) : false;
      if (ok) finish_meta(0u, uid);
      return ok;
    }
    if (pl.target_kind == 8u) {
      int post_idx = -1;
      {
        std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
        const auto& active_snap =
            (is_dual_enabled_atomic() && active_edit_chain_ == 1) ? chain_b_snap_ : chain_snap_;
        const int cab_idx = active_snap.find_first_index(dsp::ModuleType::kCab);
        const int amp_idx = active_snap.find_first_index(dsp::ModuleType::kAmp);
        if (cab_idx >= 0) post_idx = cab_idx + 1;
        else if (amp_idx >= 0) post_idx = amp_idx + 1;
        else post_idx = static_cast<int>(active_snap.count);
      }
      const int32_t uid = add_chain_module(dsp::ModuleType::kNamPedal, post_idx);
      const bool ok = (uid > 0) ? set_slot_custom_nam(uid, pl.path) : false;
      if (ok) finish_meta(2u, uid);
      return ok;
    }
    if (pl.target_kind == 0u || pl.target_kind == 6u) {
      const bool ok = load_custom_file(ui::CustomSlot::kAmpNam, pl.path);
      if (ok) {
        const int32_t amp_uid = ensure_core_present(dsp::ModuleType::kAmp);
        // T9: Respect Amp+Cab auto-bypass even when loaded from Inspector (target_kind 6u / 0u)
        if (pl.target_kind == 6u || is_full_rig || is_amp_only) {
          const int32_t cab_uid = ensure_core_present(dsp::ModuleType::kCab);
          if (cab_uid > 0) {
            if (is_full_rig) set_slot_enabled(cab_uid, false);
            else if (pl.target_kind == 6u || is_amp_only) set_slot_enabled(cab_uid, true);
          }
        }
        finish_meta(1u, amp_uid);
      }
      return ok;
    }

    if (pl.target_kind == 9u) {
      return load_into_reverb_ir();
    }

    // Auto-route (0xFF or fallthrough after Blank Rig 7u)
    if (is_reverb_ir) {
      return load_into_reverb_ir();
    }
    if (is_ir) {
      const int32_t cab_uid = ensure_core_present(dsp::ModuleType::kCab);
      const bool ok = load_custom_file(ui::CustomSlot::kCabAIr, pl.path);
      if (ok) {
        if (cab_uid > 0) set_slot_enabled(cab_uid, true);
        finish_meta(3u, cab_uid);
      }
      return ok;
    }
    if (is_pedal) {
      // T6 + Q1 (recommended): Replace ONLY if the currently selected slot is a NAM Pedal.
      // Otherwise add a new NAM Pedal instead of silently overwriting Pedal #1.
      const int32_t pref_uid = t3k_selected_slot_uid_.load(std::memory_order_acquire);
      int32_t target_uid = -1;
      {
        std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
        const auto& active_snap =
            (is_dual_enabled_atomic() && active_edit_chain_ == 1) ? chain_b_snap_ : chain_snap_;
        if (pref_uid > 0) {
          const int pidx = active_snap.find_index_by_uid(pref_uid);
          if (pidx >= 0 && active_snap.slots[static_cast<size_t>(pidx)].type == dsp::ModuleType::kNamPedal) {
            target_uid = pref_uid;
          }
        }
      }
      if (target_uid < 0) {
        target_uid = add_chain_module(dsp::ModuleType::kNamPedal, -1);
      }
      if (target_uid > 0) {
        const bool ok = set_slot_custom_nam(target_uid, pl.path);
        if (ok) finish_meta(0u, target_uid);
        return ok;
      }
    }
    const bool ok = load_custom_file(ui::CustomSlot::kAmpNam, pl.path);
    if (ok) {
      const int32_t amp_uid = ensure_core_present(dsp::ModuleType::kAmp);
      if (is_full_rig || is_amp_only) {
        int32_t cab_uid = 0;
        {
          std::lock_guard<std::recursive_mutex> lk(asset_mutex_);
          const auto& active_snap =
              (is_dual_enabled_atomic() && active_edit_chain_ == 1) ? chain_b_snap_ : chain_snap_;
          const int cidx = active_snap.find_first_index(dsp::ModuleType::kCab);
          if (cidx >= 0) cab_uid = active_snap.slots[static_cast<size_t>(cidx)].uid;
        }
        if (cab_uid > 0) {
          set_slot_enabled(cab_uid, !is_full_rig);
        }
      }
      finish_meta(1u, amp_uid);
    }
    return ok;
  }

  void start_t3k_fetch(bool load_more) {
    uint8_t src = 0, gear = 0;
    bool fav_only = false;
    std::string query;
    std::string tags;
    std::string fmt_filter;
    assets::Tone3000SearchFilters extra_filters{};
    int page = 1;
    assets::Tone3000AuthSession sess{};
    {
      std::lock_guard<std::mutex> lk(t3k_browser_mutex_);
      src = t3k_source_;
      gear = t3k_gear_;
      fav_only = t3k_fav_only_;
      query = t3k_query_;
      tags = t3k_tags_;
      fmt_filter = t3k_format_filter_;
      extra_filters.makes_csv = t3k_filter_makes_;
      extra_filters.sizes_csv = t3k_filter_sizes_;
      extra_filters.architecture = t3k_filter_arch_;
      extra_filters.calibrated = t3k_filter_calibrated_;
      page = t3k_page_;
      sess = t3k_session_;
    }

    auto ci_contains = [](const std::string& hay, const std::string& needle) -> bool {
      if (needle.empty()) return true;
      auto lower_str = [](std::string s) {
        for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return s;
      };
      return lower_str(hay).find(lower_str(needle)) != std::string::npos;
    };

    if (src == 3u) {
      // Local downloaded / imported NAMs & IRs
      rescan_user_assets();
      std::vector<assets::Tone3000ToneItem> local_items;
      auto append_asset = [&](const assets::UserAssetEntry& e, bool is_ir) {
        assets::Tone3000ToneItem item{};
        item.id = std::string("local:") + e.full_path;
        item.title = e.display_name;
        item.creator = e.is_tone3000 ? "tone3000" : "local";
        item.format = is_ir ? "ir" : "nam";
        item.gear = is_ir ? "cab" : (e.includes_cab ? "amp-cab" : "amp");
        item.local_model_path = e.full_path;
        item.is_favorited = user_asset_library_.is_favorite(std::string("user:") + e.full_path);

        std::error_code ec;
        std::filesystem::path mp(e.full_path);
        mp += ".t3kmeta";
        if (std::filesystem::exists(mp, ec)) {
          std::ifstream mfs(mp, std::ios::binary);
          const auto mj = nlohmann::json::parse(mfs, nullptr, false);
          if (mj.is_object()) {
            const std::string t = mj.value("title", std::string());
            const std::string c = mj.value("creator", std::string());
            const std::string g = mj.value("gear", std::string());
            const std::string lic = mj.value("license", std::string());
            const std::string tid = mj.value("tone_id", std::string());
            const std::string thumb = mj.value("thumbnail_url", std::string());
            const int mc = mj.value("models_count", 0);
            if (!t.empty()) item.title = t;
            if (!c.empty()) item.creator = c;
            if (!g.empty()) item.gear = g;
            if (!lic.empty()) item.license = lic;
            if (!tid.empty()) item.id = tid;
            if (!thumb.empty()) item.thumbnail_url = thumb;
            if (mc > 0) item.models_count = mc;
          }
        }

        if (fav_only && !item.is_favorited) return;
        const auto gf = static_cast<assets::Tone3000GearFilter>(gear);
        if (gf == assets::Tone3000GearFilter::kAmp && item.gear != "amp") return;
        if (gf == assets::Tone3000GearFilter::kAmpCab &&
            item.gear != "amp-cab" && item.gear != "amp_cab" && item.gear != "full-rig") return;
        if (gf == assets::Tone3000GearFilter::kPedal &&
            item.gear != "pedal" && item.gear != "outboard") return;
        if (gf == assets::Tone3000GearFilter::kIr && item.format != "ir" && item.gear != "cab") return;
        if (gear == 5u && item.gear != "outboard") return;
        if (gear == 6u && item.gear != "space" && item.gear != "spaces") return;
        if (gear == 7u && item.gear != "experimental") return;
        if (!ci_contains(item.title, query) && !ci_contains(item.creator, query) &&
            !ci_contains(item.gear, query)) {
          return;
        }
        if (!fmt_filter.empty() && item.format != fmt_filter) return;
        local_items.push_back(std::move(item));
      };
      for (const auto& u : user_asset_library_.user_nams()) append_asset(u, false);
      for (const auto& u : user_asset_library_.user_irs()) append_asset(u, true);

      std::lock_guard<std::mutex> lk(t3k_browser_mutex_);
      t3k_loading_ = false;
      t3k_loading_more_ = false;
      t3k_has_more_ = false;
      t3k_browse_error_.clear();
      t3k_items_ = std::move(local_items);
      ++t3k_items_rev_;
      request_ui_redraw();
      return;
    }

    const bool needs_auth = (src == 1u || src == 2u || fav_only);
    if (needs_auth && !sess.is_authenticated()) {
      std::lock_guard<std::mutex> lk(t3k_browser_mutex_);
      t3k_loading_ = false;
      t3k_loading_more_ = false;
      t3k_has_more_ = false;
      t3k_items_.clear();
      t3k_browse_error_ = "Sign in to view this list";
      ++t3k_items_rev_;
      request_ui_redraw();
      return;
    }

    auto item_matches_gear = [](const assets::Tone3000ToneItem& item, uint8_t gf_val) -> bool {
      const auto gf = static_cast<assets::Tone3000GearFilter>(gf_val);
      if (gf == assets::Tone3000GearFilter::kAll) return true;
      if (gf == assets::Tone3000GearFilter::kAmp) return item.gear == "amp";
      if (gf == assets::Tone3000GearFilter::kAmpCab) {
        return item.gear == "amp-cab" || item.gear == "amp_cab" || item.gear == "full-rig";
      }
      if (gf == assets::Tone3000GearFilter::kPedal) return item.gear == "pedal";
      if (gf == assets::Tone3000GearFilter::kIr) {
        return item.gear == "cab" || item.gear == "cabinet" ||
               (item.format == "ir" && item.gear != "space" && item.gear != "spaces" &&
                item.gear != "experimental");
      }
      if (gf == assets::Tone3000GearFilter::kOutboard) return item.gear == "outboard";
      if (gf == assets::Tone3000GearFilter::kSpaces) {
        return item.gear == "space" || item.gear == "spaces";
      }
      if (gf == assets::Tone3000GearFilter::kExperimental) return item.gear == "experimental";
      return true;
    };

    const auto make_cache_key = [](uint8_t s_val, uint8_t g_val, bool f_val,
                                   const std::string& q_val, const std::string& t_val,
                                   const std::string& fmt_val,
                                   const assets::Tone3000SearchFilters& ef) -> std::string {
      return std::to_string(s_val) + "|" + std::to_string(g_val) + "|" +
             (f_val ? "1" : "0") + "|" + q_val + "|" + t_val + "|" + fmt_val + "|" +
             ef.makes_csv + "|" + ef.sizes_csv + "|" + ef.architecture + "|" +
             (ef.calibrated ? "1" : "0");
    };

    const std::string cache_key =
        make_cache_key(src, gear, fav_only, query, tags, fmt_filter, extra_filters);
    bool cache_primed = false;
    bool exact_cache_hit = false;
    if (!load_more && src != 8u) {
      std::lock_guard<std::mutex> lk(t3k_browser_mutex_);
      const auto it_exact = t3k_browse_cache_.find(cache_key);
      if (it_exact != t3k_browse_cache_.end() && !it_exact->second.items.empty()) {
        t3k_items_ = it_exact->second.items;
        t3k_has_more_ = it_exact->second.has_more;
        t3k_page_ = std::max(1, it_exact->second.page);
        page = t3k_page_;
        ++t3k_items_rev_;
        cache_primed = true;
        exact_cache_hit = true;
      } else if (gear != 0u && fmt_filter.empty()) {
        const auto it_all = t3k_browse_cache_.find(
            make_cache_key(src, 0u, fav_only, query, tags, {}, extra_filters));
        if (it_all != t3k_browse_cache_.end() && !it_all->second.items.empty()) {
          std::vector<assets::Tone3000ToneItem> filtered;
          for (const auto& candidate : it_all->second.items) {
            if (item_matches_gear(candidate, gear)) {
              filtered.push_back(candidate);
            }
          }
          if (!filtered.empty()) {
            t3k_items_ = std::move(filtered);
            t3k_has_more_ = it_all->second.has_more;
            ++t3k_items_rev_;
            cache_primed = true;
          }
        }
      }
    }
    if (exact_cache_hit) {
      std::lock_guard<std::mutex> lk(t3k_browser_mutex_);
      t3k_loading_ = false;
      t3k_loading_more_ = false;
      t3k_browse_error_.clear();
      request_ui_redraw();
      return;
    }

    const uint64_t gen = ++t3k_fetch_gen_;
    {
      std::lock_guard<std::mutex> lk(t3k_browser_mutex_);
      if (load_more) t3k_loading_more_ = true;
      else t3k_loading_ = !cache_primed || (t3k_items_.empty());
      t3k_browse_error_.clear();
    }
    request_ui_redraw();

    spawn_t3k_worker(1, [this, gen, src, gear, fav_only, query, tags, fmt_filter, extra_filters, page, load_more, cache_key](
                            const std::shared_ptr<std::atomic<bool>>& cancel) {
      assets::Tone3000AuthSession s{};
      {
        std::lock_guard<std::mutex> lk(t3k_browser_mutex_);
        s = t3k_session_;
      }
      const auto ep = assets::Tone3000Client::default_endpoints();
      ensure_valid_t3k_token(ep, s, cancel.get());

      const bool is_discover_src = (src == 0u || src >= 4u);
      assets::Tone3000BrowseSource api_src = assets::Tone3000BrowseSource::kTrending;
      if (fav_only && is_discover_src) api_src = assets::Tone3000BrowseSource::kFavorited;
      else if (src == 1u) api_src = assets::Tone3000BrowseSource::kDownloaded;
      else if (src == 2u) api_src = assets::Tone3000BrowseSource::kCreated;
      else if (src == 4u) api_src = assets::Tone3000BrowseSource::kLatest;
      else if (src == 5u) api_src = assets::Tone3000BrowseSource::kMostDownloaded;
      else if (src == 6u) api_src = assets::Tone3000BrowseSource::kTopFavorited;
      else if (src == 7u) api_src = assets::Tone3000BrowseSource::kHiddenGems;
      else if (src == 8u) api_src = assets::Tone3000BrowseSource::kShuffle;

      const auto gf = static_cast<assets::Tone3000GearFilter>(gear);
      auto pg = assets::Tone3000Client::fetch_tones(
          ep, s.access_token, api_src, gf, query, page, 20, cancel.get(), tags, fmt_filter,
          extra_filters);
      if ((pg.status_code == 401 || pg.status_code == 403) &&
          !cancel->load(std::memory_order_acquire)) {
        bool refreshed = false;
        if (!s.refresh_token.empty() &&
            assets::Tone3000Client::refresh_access_token(
                ep, assets::Tone3000Client::default_client_id(), s, nullptr, cancel.get())) {
          refreshed = true;
          assets::Tone3000Client::save_session(tone3000_session_path(), s);
          {
            std::lock_guard<std::mutex> lk(t3k_browser_mutex_);
            t3k_session_ = s;
          }
          pg = assets::Tone3000Client::fetch_tones(
              ep, s.access_token, api_src, gf, query, page, 20, cancel.get(), tags, fmt_filter,
              extra_filters);
        }
        if (pg.status_code == 401 && !s.access_token.empty() && (!refreshed || pg.status_code == 401)) {
          assets::Tone3000Client::clear_session(tone3000_session_path());
          {
            std::lock_guard<std::mutex> lk(t3k_browser_mutex_);
            t3k_session_ = {};
          }
          pg.error = "Session expired · Sign in to TONE3000";
        }
      }

      if (t3k_shutdown_.load(std::memory_order_acquire) || cancel->load(std::memory_order_acquire) ||
          gen != t3k_fetch_gen_.load(std::memory_order_acquire)) {
        return;
      }

      // If fav_only was enabled on Downloaded / My Uploads, filter returned items locally
      if (fav_only && src != 0u) {
        pg.items.erase(std::remove_if(pg.items.begin(), pg.items.end(),
                                      [](const assets::Tone3000ToneItem& t) { return !t.is_favorited; }),
                       pg.items.end());
      }

      std::vector<std::pair<std::string, std::string>> thumbs_to_fetch;
      {
        std::lock_guard<std::mutex> lk(t3k_browser_mutex_);
        t3k_loading_ = false;
        t3k_loading_more_ = false;
        if (!pg.error.empty()) {
          if (load_more) {
            // Stop infinite scroll cleanly without hiding existing list
            t3k_has_more_ = false;
          } else {
            t3k_browse_error_ = pg.error;
          }
        } else {
          t3k_browse_error_.clear();
          t3k_has_more_ = pg.has_more;

          auto apply_existing_thumbs = [&](assets::Tone3000ToneItem& dst) {
            if (!dst.local_thumbnail_path.empty()) return;
            for (const auto& cur : t3k_items_) {
              if (cur.id == dst.id && !cur.local_thumbnail_path.empty()) {
                dst.local_thumbnail_path = cur.local_thumbnail_path;
                return;
              }
            }
          };

          if (!load_more) {
            for (auto& ni : pg.items) apply_existing_thumbs(ni);
            t3k_items_ = std::move(pg.items);
          } else {
            int added = 0;
            for (auto& ni : pg.items) {
              const bool dup = std::any_of(t3k_items_.begin(), t3k_items_.end(),
                                           [&](const auto& ex) { return ex.id == ni.id; });
              if (!dup) {
                apply_existing_thumbs(ni);
                t3k_items_.push_back(std::move(ni));
                ++added;
              }
            }
            if (added == 0) t3k_has_more_ = false;
          }

          t3k_browse_cache_[cache_key] = T3kBrowseCacheEntry{t3k_items_, t3k_has_more_, page};
          for (const auto& it : t3k_items_) {
            if (!it.thumbnail_url.empty() && it.local_thumbnail_path.empty()) {
              thumbs_to_fetch.emplace_back(it.id, it.thumbnail_url);
            }
          }
          ++t3k_items_rev_;
        }
      }
      request_ui_redraw();

      if (!thumbs_to_fetch.empty() && !t3k_shutdown_.load(std::memory_order_acquire)) {
        const auto cache_dir = user_asset_library_.tone3000_dir() / ".thumbs";
        spawn_t3k_worker(5, [this, gen, cache_dir, thumbs = std::move(thumbs_to_fetch)](
                                const std::shared_ptr<std::atomic<bool>>& tcancel) {
          const size_t n_thumbs = thumbs.size();
          const size_t n_workers = std::min<size_t>(4u, n_thumbs);
          std::atomic<size_t> next_idx{0};
          std::atomic<size_t> pending_notify{0};
          auto worker_fn = [&]() {
            for (;;) {
              if (t3k_shutdown_.load(std::memory_order_acquire) ||
                  tcancel->load(std::memory_order_acquire) ||
                  gen != t3k_fetch_gen_.load(std::memory_order_acquire)) {
                break;
              }
              const size_t idx = next_idx.fetch_add(1u, std::memory_order_relaxed);
              if (idx >= n_thumbs) break;
              const auto& [tid, turl] = thumbs[idx];
              std::filesystem::path cached_path;
              if (assets::Tone3000Client::download_thumbnail_to_cache(
                      turl, tid, cache_dir, cached_path, tcancel.get())) {
                const std::string pstr = cached_path.string();
                {
                  std::lock_guard<std::mutex> lk(t3k_browser_mutex_);
                  for (auto& it : t3k_items_) {
                    if (it.id == tid) {
                      it.local_thumbnail_path = pstr;
                      break;
                    }
                  }
                  for (auto& [ck, ce] : t3k_browse_cache_) {
                    for (auto& cit : ce.items) {
                      if (cit.id == tid) {
                        cit.local_thumbnail_path = pstr;
                        break;
                      }
                    }
                  }
                  ++t3k_items_rev_;
                }
                const size_t done = pending_notify.fetch_add(1u, std::memory_order_relaxed) + 1u;
                if (done <= 6u || (done % 4u) == 0u || idx + 1u >= n_thumbs) {
                  request_ui_redraw();
                }
              }
            }
          };
          std::vector<std::thread> pool;
          pool.reserve(n_workers);
          for (size_t wi = 0; wi < n_workers; ++wi) {
            pool.emplace_back(worker_fn);
          }
          for (auto& t : pool) {
            if (t.joinable()) t.join();
          }
          request_ui_redraw();
        });
      }
    });
  }

  mutable std::mutex t3k_browser_mutex_;
  std::mutex t3k_workers_mutex_;
  std::vector<T3kWorkerEntry> t3k_workers_;
  std::atomic<bool> t3k_shutdown_{false};
  std::atomic<uint64_t> t3k_fetch_gen_{0};
  std::atomic<uint64_t> t3k_models_gen_{0};
  std::atomic<uint64_t> t3k_spotlight_gen_{0};
  std::atomic<uint64_t> t3k_dl_gen_{0};
  assets::Tone3000AuthSession t3k_session_{};
  bool t3k_auth_busy_ = false;
  bool t3k_auto_load_ = true;
  uint8_t t3k_source_ = 0;
  uint8_t t3k_gear_ = 0;
  bool t3k_fav_only_ = false;
  std::string t3k_query_;
  std::string t3k_tags_;
  std::string t3k_format_filter_;
  std::string t3k_filter_makes_;
  std::string t3k_filter_sizes_;
  std::string t3k_filter_arch_;
  bool t3k_filter_calibrated_ = false;
  int t3k_page_ = 1;
  bool t3k_loading_ = false;
  bool t3k_loading_more_ = false;
  bool t3k_has_more_ = false;
  std::string t3k_browse_error_;
  struct T3kBrowseCacheEntry {
    std::vector<assets::Tone3000ToneItem> items;
    bool has_more = false;
    int page = 1;
  };
  std::unordered_map<std::string, T3kBrowseCacheEntry> t3k_browse_cache_;
  std::vector<assets::Tone3000ToneItem> t3k_items_;
  uint64_t t3k_items_rev_ = 0;
  std::string t3k_selected_tone_id_;
  std::string t3k_active_model_id_;
  std::string t3k_downloading_model_id_;
  float t3k_download_progress_ = 0.0f;
  bool t3k_models_loading_ = false;
  std::optional<T3kPendingLoad> t3k_pending_load_;
  uint64_t t3k_last_loaded_seq_ = 0;
  uint8_t t3k_last_loaded_zone_ = 1u;
  int32_t t3k_last_loaded_slot_uid_ = 0;
  std::atomic<int32_t> t3k_selected_slot_uid_{0};
  assets::Tone3000ToneItem t3k_spotlight_pack_{};
  uint64_t t3k_spotlight_pack_rev_ = 0;
  std::string t3k_spotlight_pack_active_model_id_;
  bool t3k_spotlight_pack_loading_ = false;
  std::string t3k_spotlight_pack_error_;

  // v2.0 Community Rigs state
  struct CommPendingApply {
    assets::CommunityRigItem rig{};
    std::unordered_map<std::string, std::string> resolved_paths;
    std::string bundle_path;
    bool for_save = false;
    uint64_t gen = 0;
  };
  mutable std::mutex comm_mutex_;
  uint64_t comm_auth_gen_ = 0;
  uint64_t comm_feed_gen_ = 0;
  uint64_t comm_detail_gen_ = 0;
  uint64_t comm_comments_gen_ = 0;
  uint64_t comm_notif_gen_ = 0;
  uint64_t comm_profile_gen_ = 0;
  uint64_t comm_apply_gen_ = 0;
  std::optional<CommPendingApply> comm_pending_apply_;
  assets::CommunityAuthSession comm_session_{};
  bool comm_open_ = false;
  uint8_t comm_view_ = 0;
  uint8_t comm_modal_ = 0;
  bool comm_auth_busy_ = false;
  std::string comm_auth_error_;
  std::string comm_query_;
  std::string comm_category_;
  std::string comm_sort_ = "popular";
  bool comm_native_only_ = false;
  bool comm_fav_only_ = false;
  bool comm_private_scope_ = false;
  std::string comm_compat_;
  std::string comm_rig_type_;
  bool comm_verified_only_ = false;
  bool comm_featured_only_ = false;
  std::vector<std::string> comm_tags_;
  std::vector<std::string> comm_publish_tags_;
  std::vector<assets::CommunityRigItem> comm_profile_favorites_;
  bool comm_loading_ = false;
  bool comm_loading_more_ = false;
  bool comm_has_more_ = false;
  int comm_page_ = 1;
  int comm_total_ = 0;
  std::string comm_error_;
  std::string comm_toast_;
  std::vector<assets::CommunityRigItem> comm_items_;
  uint64_t comm_items_rev_ = 0;
  assets::CommunityRigItem comm_detail_rig_{};
  bool comm_detail_loading_ = false;
  bool comm_sidebar_open_ = false;
  uint8_t comm_sidebar_tab_ = 0;
  std::string comm_highlight_comment_id_;
  std::vector<assets::CommunityCommentItem> comm_comments_;
  bool comm_comments_loading_ = false;
  bool comm_comment_posting_ = false;
  std::string comm_comments_error_;
  std::vector<assets::CommunityNotificationItem> comm_notifications_;
  int comm_unread_notifications_ = 0;
  bool comm_notifications_loading_ = false;
  assets::CommunityUserProfile comm_profile_{};
  bool comm_profile_loading_ = false;
  bool comm_profile_saving_ = false;
  std::string comm_profile_error_;
  uint8_t comm_profile_tab_ = 0;
  bool comm_auditioning_ = false;
  std::string comm_audition_rig_id_;
  std::string comm_audition_slug_;
  std::string comm_audition_title_;
  std::string comm_audition_author_;
  std::string comm_audition_category_;
  std::optional<nlohmann::json> pre_audition_state_json_;
  std::string pre_audition_preset_id_;
  std::string pre_audition_preset_name_;
  std::string pre_audition_preset_folder_;
  std::string pre_audition_preset_tag_;
  bool pre_audition_dirty_ = false;
  bool comm_resolving_t3k_ = false;
  std::string comm_resolving_label_;
  std::optional<assets::CommunityRigItem> comm_pending_t3k_rig_;
  bool comm_pending_t3k_save_ = false;
  std::string comm_t3k_prompt_title_;
  std::vector<std::string> comm_saved_ids_;
  assets::PublishInspectionResult comm_publish_inspection_{};
  bool comm_publishing_ = false;
  std::string comm_publish_error_;
  std::vector<std::string> comm_publish_blocked_files_;
  std::vector<assets::CommunityTone3000Ref> comm_publish_t3k_refs_;
  std::vector<assets::CommunityExternalPluginRef> comm_publish_ext_plugins_;
  std::vector<uint8_t> comm_publish_preview_png_;
  uint64_t comm_publish_preview_rev_ = 0;
  std::unordered_map<std::string, std::string> comm_avatar_paths_;
  std::atomic<bool> sidebar_open_{true};
  std::atomic<bool> mouse_wheel_knobs_{false};
  std::atomic<float> sidebar_width_px_{ui::kSidebarDefaultW};
  std::atomic<float> t3k_sidebar_width_px_{ui::kT3kSidebarDefaultW};
  std::atomic<float> rail_height_offset_{0.0f};
  std::atomic<int> t3k_exp_grid_cols_{3};
  std::atomic<int> t3k_sb_grid_cols_{2};
  std::atomic<int> t3k_list_density_{2};
  std::atomic<float> tuner_ref_hz_{440.0f};
  std::atomic<bool> looper_open_{false};
  std::atomic<float> looper_height_px_{ui::kLooperCompactH};
  std::atomic<uint64_t> looper_view_start_{0};
  std::atomic<uint64_t> looper_view_end_{0};
  dsp::LooperEngine looper_;
  std::unordered_map<int32_t, std::string> slot_custom_path_by_uid_;
  std::unordered_map<int32_t, std::string> slot_custom_label_by_uid_;
  std::unordered_map<int32_t, std::string> slot_b_custom_label_by_uid_;
  bool all_fx_temp_bypass_ = false;
  std::array<bool, dsp::kMaxChainItems> pre_temp_bypass_en_{};
  std::string active_preset_id_;
  std::string active_preset_name_;
  std::string active_preset_folder_;
  std::string active_preset_tag_;
  std::string drive_preset_id_;
  std::string cab_preset_id_;
  std::string delay_preset_id_;
  std::string reverb_preset_id_;
  std::string comp_nam_path_;
  std::string drive_nam_path_;
  std::string nam_model_path_;
  bool amp_is_full_rig_ = false;
  std::atomic<bool> cab_auto_bypassed_for_full_rig_{false};
  std::string cab_a_ir_path_;
  std::string cab_b_ir_path_;
  std::string reverb_ir_path_;
  size_t loaded_amp_idx_ = SIZE_MAX;
  size_t loaded_drive_idx_ = SIZE_MAX;
  size_t loaded_cab_a_idx_ = SIZE_MAX;
  size_t loaded_cab_b_idx_ = SIZE_MAX;

  std::atomic<int> active_master_idx_{0};
  std::atomic<int> active_drive_idx_{0};
  std::atomic<int> active_cab_idx_{0};
  std::atomic<int> active_delay_idx_{0};
  std::atomic<int> active_reverb_idx_{0};
  std::atomic<bool> preset_dirty_{false};
  std::atomic<bool> lock_input_{false};
  std::atomic<bool> lock_gate_{false};
  std::atomic<bool> lock_output_{false};
  std::atomic<bool> lock_transpose_{false};
  std::atomic<bool> lock_doubler_{false};
  std::atomic<bool> tuner_live_bar_enabled_{false};
  std::atomic<bool> tuner_display_hz_{false};
  std::atomic<uint32_t> last_block_frames_{0};
  std::atomic<float> dsp_cpu_pct_{0.0f};
  std::atomic<int64_t> last_audio_process_ms_{0};
  std::atomic<bool> cpu_profile_enabled_{false};
  std::atomic<bool> auto_check_updates_{true};
  std::atomic<bool> input_coach_disabled_{false};
  std::atomic<bool> input_coach_temp_suppressed_{false};
  std::atomic<bool> midi_cb_pending_{false};
  std::atomic<int64_t> last_update_check_unix_{0};
  std::atomic<uint64_t> update_check_seq_{0};
  mutable std::mutex update_prefs_mutex_;
  std::string dismissed_update_version_;
  struct EngineModeCache {
    int32_t mode = 0;
    int32_t asset_idx = 0;
    std::array<double, dsp::kMaxSlotParams> params{};
  };
  std::unordered_map<int32_t, EngineModeCache> slot_dsp_engine_cache_;
  std::unordered_map<int32_t, EngineModeCache> slot_nam_engine_cache_;
  std::mutex tap_mutex_;
  std::array<std::chrono::steady_clock::time_point, 4> tap_times_{};
  size_t tap_count_ = 0;
  std::array<std::chrono::steady_clock::time_point, 4> looper_tap_times_{};
  size_t looper_tap_count_ = 0;
  std::atomic<bool> tempo_follow_host_{true};
  std::atomic<double> last_host_bpm_{120.0};
  std::atomic<int> last_host_ts_num_{4};
  std::atomic<int> last_host_ts_den_{4};
  std::atomic<uint64_t> preset_rev_{1};
  std::atomic<uint64_t> preset_load_seq_{0};
  [[maybe_unused]] double gui_scale_ = 1.0;
  std::unique_ptr<ui::UiPlatformView> gui_view_;

  std::atomic<uint8_t> asset_dirty_mask_{0};
  std::atomic<uint8_t> ext_path_active_mask_{0};

  void mark_rig_modified_locked() noexcept {
    preset_dirty_.store(true, std::memory_order_relaxed);
    if (scenes_[0].populated && scenes_[1].populated) ab_has_diff_ = true;
  }

  void reset_scenes_locked() noexcept {
    active_scene_ = 0;
    for (int si = 0; si < ui::kNumScenes; ++si) {
      scenes_[static_cast<size_t>(si)] = ui::RigScene{};
      scenes_[static_cast<size_t>(si)].name = "Scene " + std::to_string(si + 1);
      scenes_[static_cast<size_t>(si)].populated = (si == 0);
    }
    capture_live_scene_locked(0);
    set_param_atomic(kParamActiveScene, 0.0);
  }

  void reset_ab_state_locked() noexcept {
    active_ab_slot_ = 0;
    ab_inactive_json_ = nlohmann::json{};
    ab_has_diff_ = false;
    rt_ab_dirty_.store(false, std::memory_order_release);
    reset_scenes_locked();
  }

  int active_scene_ = 0;
  void refresh_missing_asset_paths_locked() {
    std::error_code ec;
    auto check_miss = [&](const std::string& p) -> std::string {
      if (p.empty()) return {};
      ec.clear();
      return std::filesystem::exists(p, ec) ? std::string() : p;
    };
    missing_amp_nam_path_ = check_miss(nam_model_path_);
    missing_cab_a_ir_path_ = check_miss(cab_a_ir_path_);
    missing_cab_b_ir_path_ = check_miss(cab_b_ir_path_);
    missing_reverb_ir_path_ = check_miss(reverb_ir_path_);
    slot_missing_paths_.fill({});
    for (uint8_t i = 0; i < chain_snap_.count && i < dsp::kMaxChainItems; ++i) {
      auto it = slot_custom_path_by_uid_.find(chain_snap_.slots[i].uid);
      if (it != slot_custom_path_by_uid_.end()) {
        slot_missing_paths_[i] = check_miss(it->second);
      }
    }
    slot_b_missing_paths_.fill({});
    for (uint8_t i = 0; i < chain_b_snap_.count && i < dsp::kMaxChainItems; ++i) {
      auto it = slot_b_custom_path_by_uid_.find(chain_b_snap_.slots[i].uid);
      if (it != slot_b_custom_path_by_uid_.end()) {
        slot_b_missing_paths_[i] = check_miss(it->second);
      }
    }
  }

  std::string missing_amp_nam_path_;
  std::string missing_cab_a_ir_path_;
  std::string missing_cab_b_ir_path_;
  std::string missing_reverb_ir_path_;
  std::array<std::string, dsp::kMaxChainItems> slot_missing_paths_{};
  std::array<std::string, dsp::kMaxChainItems> slot_b_missing_paths_{};

  std::array<ui::RigScene, ui::kNumScenes> scenes_{};
  std::atomic<int> pending_clap_scene_{-1};
  int active_ab_slot_ = 0;
  nlohmann::json ab_inactive_json_;
  bool ab_has_diff_ = false;
  std::atomic<bool> rt_ab_dirty_{false};
  int eq_listening_notch_ = -1;
  int eq_analyzer_inst_ = -1;
  std::array<float, ui::UiSnapshot::kEqSpectrumBins> eq_spectrum_smooth_{};
  int mb_analyzer_inst_ = -1;
  std::array<float, ui::UiSnapshot::kEqSpectrumBins> mb_spectrum_smooth_{};
  int widener_scope_inst_ = -1;
  bool widener_scope_chain_b_ = false;
  std::atomic<bool> cal_committed_{false};

  double sample_rate_ = 48000.0;
  std::atomic<bool> first_block_{true};
  std::atomic<bool> pending_snap_{false};
  std::atomic<bool> active_{false};
  std::atomic<bool> processing_{false};
  midi::MidiMapManager midi_map_;
  ui::StandaloneAudioBridge* standalone_audio_bridge_ = nullptr;
  void (*standalone_resize_cb_)(void* ctx, uint32_t w, uint32_t h) = nullptr;
  void* standalone_resize_ctx_ = nullptr;
};

// -----------------------------------------------------------------------------
// CLAP_PRESET_DISCOVERY_FACTORY_ID
// -----------------------------------------------------------------------------
constexpr const char* kPresetProviderId = "com.reapertips.rt-amp.presets";
constexpr const char* kSoundpackId = "com.reapertips.rt-amp.factory";

const clap_preset_discovery_provider_descriptor_t kPresetProviderDesc = {
    CLAP_VERSION_INIT,
    kPresetProviderId,
    "NamStage Factory Presets",
    kPluginVendor,
};

struct PresetProviderInstance {
  const clap_preset_discovery_indexer_t* indexer = nullptr;
  clap_preset_discovery_provider_t provider{};
};

bool CLAP_ABI preset_provider_init(const clap_preset_discovery_provider_t* provider) {
  auto* inst = provider ? static_cast<PresetProviderInstance*>(provider->provider_data) : nullptr;
  if (!inst || !inst->indexer) {
    return false;
  }

  if (inst->indexer->declare_soundpack) {
    clap_preset_discovery_soundpack_t sp{};
    sp.flags = CLAP_PRESET_DISCOVERY_IS_FACTORY_CONTENT;
    sp.id = kSoundpackId;
    sp.name = "NamStage Factory";
    sp.description = "Curated DIST, CRUNCH, LEAD, CLEAN, and SPECIAL guitar presets.";
    sp.homepage_url = kPluginUrl;
    sp.vendor = kPluginVendor;
    sp.image_path = nullptr;
    sp.release_timestamp = CLAP_TIMESTAMP_UNKNOWN;
    inst->indexer->declare_soundpack(inst->indexer, &sp);
  }

  if (inst->indexer->declare_location) {
    clap_preset_discovery_location_t loc{};
    loc.flags = CLAP_PRESET_DISCOVERY_IS_FACTORY_CONTENT;
    loc.name = "NamStage Factory Presets";
    loc.kind = CLAP_PRESET_DISCOVERY_LOCATION_PLUGIN;
    loc.location = nullptr;
    if (!inst->indexer->declare_location(inst->indexer, &loc)) {
      return false;
    }
  }
  return true;
}

void CLAP_ABI preset_provider_destroy(const clap_preset_discovery_provider_t* provider) {
  if (provider) {
    delete static_cast<PresetProviderInstance*>(provider->provider_data);
  }
}

bool CLAP_ABI preset_provider_get_metadata(
    const clap_preset_discovery_provider_t* /*provider*/,
    uint32_t location_kind,
    const char* location,
    const clap_preset_discovery_metadata_receiver_t* receiver) {
  if (!receiver || !receiver->begin_preset ||
      location_kind != CLAP_PRESET_DISCOVERY_LOCATION_PLUGIN ||
      (location != nullptr && location[0] != '\0')) {
    return false;
  }

  const clap_universal_plugin_id_t plugin_uid = {"clap", kPluginId};

  for (const auto& p : assets::kMasterPresets) {
    if (!receiver->begin_preset(receiver, p.name, p.load_key)) {
      break;
    }
    if (receiver->add_plugin_id) {
      receiver->add_plugin_id(receiver, &plugin_uid);
    }
    if (receiver->set_soundpack_id) {
      receiver->set_soundpack_id(receiver, kSoundpackId);
    }
    if (receiver->set_flags) {
      receiver->set_flags(receiver, CLAP_PRESET_DISCOVERY_IS_FACTORY_CONTENT);
    }
    if (receiver->add_creator) {
      receiver->add_creator(receiver, kPluginVendor);
    }
    if (receiver->set_description) {
      receiver->set_description(receiver, p.description);
    }
    if (receiver->add_feature) {
      receiver->add_feature(receiver, "guitar");
      receiver->add_feature(receiver, assets::asset_category_tag(p.category));
    }
  }
  return true;
}

const void* CLAP_ABI preset_provider_get_extension(
    const clap_preset_discovery_provider_t* /*provider*/,
    const char* /*extension_id*/) {
  return nullptr;
}

uint32_t CLAP_ABI preset_factory_count(const clap_preset_discovery_factory_t* /*factory*/) {
  return 1;
}

const clap_preset_discovery_provider_descriptor_t* CLAP_ABI preset_factory_get_descriptor(
    const clap_preset_discovery_factory_t* /*factory*/,
    uint32_t index) {
  return (index == 0) ? &kPresetProviderDesc : nullptr;
}

const clap_preset_discovery_provider_t* CLAP_ABI preset_factory_create(
    const clap_preset_discovery_factory_t* /*factory*/,
    const clap_preset_discovery_indexer_t* indexer,
    const char* provider_id) {
  if (!indexer || !provider_id || std::strcmp(provider_id, kPresetProviderId) != 0) {
    return nullptr;
  }
  auto* inst = new (std::nothrow) PresetProviderInstance();
  if (!inst) {
    return nullptr;
  }
  inst->indexer = indexer;
  inst->provider.desc = &kPresetProviderDesc;
  inst->provider.provider_data = inst;
  inst->provider.init = &preset_provider_init;
  inst->provider.destroy = &preset_provider_destroy;
  inst->provider.get_metadata = &preset_provider_get_metadata;
  inst->provider.get_extension = &preset_provider_get_extension;
  return &inst->provider;
}

const clap_preset_discovery_factory_t kPresetDiscoveryFactory = {
    preset_factory_count,
    preset_factory_get_descriptor,
    preset_factory_create,
};

uint32_t CLAP_ABI factory_get_plugin_count(const clap_plugin_factory_t* /*factory*/) { return 1; }

const clap_plugin_descriptor_t* CLAP_ABI factory_get_plugin_descriptor(
    const clap_plugin_factory_t* /*factory*/,
    uint32_t index) {
  return (index == 0) ? &kDescriptor : nullptr;
}

const clap_plugin_t* CLAP_ABI factory_create_plugin(const clap_plugin_factory_t* /*factory*/,
                                                    const clap_host_t* host,
                                                    const char* plugin_id) {
  if (!host || !plugin_id || std::strcmp(plugin_id, kPluginId) != 0) {
    return nullptr;
  }
  auto* instance = new (std::nothrow) RtAmpPlugin(host);
  return instance ? instance->clap_plugin() : nullptr;
}

const clap_plugin_factory_t kPluginFactory = {
    factory_get_plugin_count,
    factory_get_plugin_descriptor,
    factory_create_plugin,
};

}  // namespace

const clap_plugin_descriptor_t* get_plugin_descriptor() noexcept { return &kDescriptor; }

const clap_plugin_t* create_plugin(const clap_host_t* host) noexcept {
  return factory_create_plugin(&kPluginFactory, host, kPluginId);
}

ui::UiHostBridge* get_ui_bridge(const clap_plugin_t* plugin) noexcept {
  if (!plugin || !plugin->plugin_data) return nullptr;
  return static_cast<RtAmpPlugin*>(plugin->plugin_data);
}

ui::UiHostBridge* get_ui_bridge_for_test(const clap_plugin_t* plugin) noexcept {
  return get_ui_bridge(plugin);
}

void attach_standalone_audio_bridge(const clap_plugin_t* plugin,
                                    ui::StandaloneAudioBridge* audio_bridge) noexcept {
  if (!plugin || !plugin->plugin_data) return;
  static_cast<RtAmpPlugin*>(plugin->plugin_data)->attach_standalone_audio_bridge_ptr(audio_bridge);
}

void push_external_midi_message(const clap_plugin_t* plugin, uint8_t status, uint8_t data1,
                                uint8_t data2) noexcept {
  if (!plugin || !plugin->plugin_data) return;
  static_cast<RtAmpPlugin*>(plugin->plugin_data)->push_external_midi_bytes(status, data1, data2);
}

void drain_external_midi_on_main_thread(const clap_plugin_t* plugin) noexcept {
  if (!plugin || !plugin->plugin_data) return;
  static_cast<RtAmpPlugin*>(plugin->plugin_data)->drain_midi_events_main_thread();
}

void set_standalone_resize_callback(const clap_plugin_t* plugin,
                                    void (*cb)(void* ctx, uint32_t w, uint32_t h),
                                    void* ctx) noexcept {
  if (!plugin || !plugin->plugin_data) return;
  static_cast<RtAmpPlugin*>(plugin->plugin_data)->set_standalone_resize_cb(cb, ctx);
}

bool parse_namstage_rig_deep_link(const char* uri, char* out_slug, size_t out_cap) noexcept {
  if (!uri || !out_slug || out_cap < 2u) return false;
  out_slug[0] = '\0';
  const char* p = uri;
  while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') ++p;

  const char* scheme = "namstage://";
  for (size_t i = 0; scheme[i] != '\0'; ++i) {
    char c = p[i];
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + ('a' - 'A'));
    if (c != scheme[i]) return false;
  }
  p += 11;  // strlen("namstage://")

  const char* host = "rig/";
  for (size_t i = 0; host[i] != '\0'; ++i) {
    char c = p[i];
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + ('a' - 'A'));
    if (c != host[i]) return false;
  }
  p += 4;  // strlen("rig/")

  size_t len = 0;
  while (p[len] != '\0' && p[len] != '/' && p[len] != '?' && p[len] != '#') {
    const unsigned char uc = static_cast<unsigned char>(p[len]);
    const bool valid =
        (uc >= 'a' && uc <= 'z') || (uc >= 'A' && uc <= 'Z') || (uc >= '0' && uc <= '9') ||
        uc == '-' || uc == '_';
    if (!valid) return false;
    ++len;
  }
  if (len == 0u || len > 120u || len + 1u > out_cap) return false;
  // Trailing path segments are rejected (allow optional single trailing '/')
  if (p[len] == '/' && p[len + 1] != '\0' && p[len + 1] != '?' && p[len + 1] != '#') {
    return false;
  }
  for (size_t i = 0; i < len; ++i) {
    char c = p[i];
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + ('a' - 'A'));
    out_slug[i] = c;
  }
  out_slug[len] = '\0';
  return true;
}

void open_community_rig_by_slug(const clap_plugin_t* plugin, const char* slug) noexcept {
  if (!plugin || !plugin->plugin_data || !slug || !*slug) return;
  char safe_slug[128]{};
  size_t len = 0;
  while (slug[len] != '\0') {
    const unsigned char uc = static_cast<unsigned char>(slug[len]);
    const bool valid =
        (uc >= 'a' && uc <= 'z') || (uc >= 'A' && uc <= 'Z') || (uc >= '0' && uc <= '9') ||
        uc == '-' || uc == '_';
    if (!valid || len >= 120u) return;
    char c = slug[len];
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + ('a' - 'A'));
    safe_slug[len] = c;
    ++len;
  }
  if (len == 0u) return;
  safe_slug[len] = '\0';
  try {
    static_cast<ui::UiHostBridge*>(static_cast<RtAmpPlugin*>(plugin->plugin_data))
        ->community_open_detail(std::string(safe_slug));
  } catch (...) {
  }
}

}  // namespace rt_amp

extern "C" {

bool rt_amp_entry_init(const char* /*plugin_path*/) { return true; }

void rt_amp_entry_deinit(void) {}

const void* rt_amp_entry_get_factory(const char* factory_id) {
  if (!factory_id) {
    return nullptr;
  }
  if (std::strcmp(factory_id, CLAP_PLUGIN_FACTORY_ID) == 0) {
    return &rt_amp::kPluginFactory;
  }
  if (std::strcmp(factory_id, CLAP_PRESET_DISCOVERY_FACTORY_ID) == 0 ||
      std::strcmp(factory_id, CLAP_PRESET_DISCOVERY_FACTORY_ID_COMPAT) == 0) {
    return &rt_amp::kPresetDiscoveryFactory;
  }
  return nullptr;
}

}  // extern "C"
