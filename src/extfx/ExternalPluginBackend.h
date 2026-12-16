#pragma once

#include "extfx/ExternalPluginTypes.h"

#include <cstdint>
#include <string>
#include <vector>

namespace rt_amp::extfx {

class ExternalPluginBackend {
 public:
  virtual ~ExternalPluginBackend() = default;

  virtual ExternalPluginFormat format() const noexcept = 0;
  virtual std::string plugin_name() const = 0;
  virtual std::string plugin_vendor() const = 0;
  virtual std::string plugin_uid() const = 0;
  virtual std::string plugin_path() const = 0;

  virtual bool prepare(double sample_rate, uint32_t max_block) = 0;
  virtual void reset() noexcept = 0;

  // Audio-thread contract: strictly zero allocations, zero mutex locks, zero Obj-C/system calls.
  virtual void process_block(float* left, float* right, uint32_t nframes,
                             double host_bpm) noexcept = 0;

  virtual uint32_t latency_samples() const noexcept = 0;

  // Parameter enumeration, RT updates, and formatted readback
  virtual std::vector<ExternalParamInfo> list_parameters() const = 0;
  virtual double get_param_norm(uint32_t param_id) const = 0;
  // Called on audio thread (lock-free) during process_block()
  virtual void set_param_norm_rt(uint32_t param_id, double norm) noexcept = 0;
  virtual std::string format_param_value(uint32_t param_id, double norm) const = 0;

  // State persistence
  virtual std::string save_state_base64() const = 0;
  virtual bool restore_state_base64(const std::string& b64) = 0;

  // Host / UI notifications (consumed off audio thread)
  virtual bool consume_dirty_flag() noexcept = 0;
  virtual bool consume_latency_changed() noexcept = 0;
  virtual bool consume_last_touched_param(uint32_t& out_id, std::string& out_name) = 0;

  // Native editor handle accessors (cast safely by ExtFxEditorWindow):
  // - For kVst3: returns Steinberg::IPlugView* (created if needed; caller takes/releases ownership)
  // - For kAu:   returns (__bridge void*)AUAudioUnit* on macOS
  virtual void* create_vst3_plug_view() { return nullptr; }
  virtual void* native_au_audio_unit() { return nullptr; }
};

}  // namespace rt_amp::extfx
