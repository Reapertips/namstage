#pragma once

#include "extfx/ExternalPluginBackend.h"
#include "extfx/Vst3HostContext.h"

#include "pluginterfaces/gui/iplugview.h"
#include "pluginterfaces/vst/ivstaudioprocessor.h"
#include "pluginterfaces/vst/ivstcomponent.h"
#include "pluginterfaces/vst/ivsteditcontroller.h"
#include "pluginterfaces/vst/ivstevents.h"
#include "pluginterfaces/vst/ivstmessage.h"
#include "pluginterfaces/vst/ivstprocesscontext.h"
#include "public.sdk/source/vst/hosting/eventlist.h"
#include "public.sdk/source/vst/hosting/module.h"
#include "public.sdk/source/vst/hosting/parameterchanges.h"
#include "public.sdk/source/vst/hosting/processdata.h"

#include <array>
#include <atomic>
#include <memory>
#include <string>
#include <vector>

namespace rt_amp::extfx {

class Vst3Backend final : public ExternalPluginBackend {
 public:
  ~Vst3Backend() override;

  static std::unique_ptr<Vst3Backend> create(const std::string& bundle_path,
                                             const std::string& class_uid,
                                             std::string& out_error);

  ExternalPluginFormat format() const noexcept override { return ExternalPluginFormat::kVst3; }
  std::string plugin_name() const override { return name_; }
  std::string plugin_vendor() const override { return vendor_; }
  std::string plugin_uid() const override { return uid_; }
  std::string plugin_path() const override { return path_; }

  bool prepare(double sample_rate, uint32_t max_block) override;
  void reset() noexcept override;

  void process_block(float* left, float* right, uint32_t nframes,
                     double host_bpm) noexcept override;

  uint32_t latency_samples() const noexcept override {
    return latency_.load(std::memory_order_relaxed);
  }

  std::vector<ExternalParamInfo> list_parameters() const override;
  double get_param_norm(uint32_t param_id) const override;
  void set_param_norm_rt(uint32_t param_id, double norm) noexcept override;
  std::string format_param_value(uint32_t param_id, double norm) const override;

  std::string save_state_base64() const override;
  bool restore_state_base64(const std::string& b64) override;

  bool consume_dirty_flag() noexcept override;
  bool consume_latency_changed() noexcept override;
  bool consume_last_touched_param(uint32_t& out_id, std::string& out_name) override;

  void* create_vst3_plug_view() override;

 private:
  Vst3Backend() = default;
  bool init_instance(const std::string& bundle_path, const std::string& class_uid,
                     std::string& out_error);
  void shutdown();
  void queue_param_change_rt(uint32_t param_id, double norm) noexcept;

  VST3::Hosting::Module::Ptr module_;
  Steinberg::IPtr<Steinberg::Vst::IComponent> component_;
  Steinberg::IPtr<Steinberg::Vst::IAudioProcessor> processor_;
  Steinberg::IPtr<Steinberg::Vst::IEditController> controller_;
  Steinberg::IPtr<Vst3ComponentHandler> handler_;
  Steinberg::IPtr<Steinberg::Vst::IConnectionPoint> comp_cp_;
  Steinberg::IPtr<Steinberg::Vst::IConnectionPoint> ctrl_cp_;
  bool single_component_ = false;
  bool active_ = false;
  bool processing_ = false;

  std::string name_;
  std::string vendor_;
  std::string uid_;
  std::string path_;

  double sample_rate_ = 48000.0;
  uint32_t max_block_ = 512;
  int32_t num_in_ch_ = 2;
  int32_t num_out_ch_ = 2;
  std::atomic<uint32_t> latency_{0};
  int64_t project_samples_ = 0;

  Steinberg::Vst::HostProcessData process_data_{};
  Steinberg::Vst::ProcessContext process_context_{};
  Steinberg::Vst::ParameterChanges in_param_changes_{64};
  Steinberg::Vst::ParameterChanges out_param_changes_{64};
  Steinberg::Vst::EventList in_events_{16};
  Steinberg::Vst::EventList out_events_{16};

  static constexpr uint32_t kBufCap = 1024;
  std::array<float, kBufCap> in_l_{};
  std::array<float, kBufCap> in_r_{};
  std::array<float, kBufCap> out_l_{};
  std::array<float, kBufCap> out_r_{};
  std::array<float*, 2> in_ptrs_{in_l_.data(), in_r_.data()};
  std::array<float*, 2> out_ptrs_{out_l_.data(), out_r_.data()};

  // Also queue controller->setParamNormalized calls safely off-audio-thread
  struct PendingControllerSync {
    uint32_t param_id = 0;
    double norm = 0.0;
  };
  static constexpr uint32_t kSyncCap = 64;
  std::array<PendingControllerSync, kSyncCap> sync_ring_{};
  std::atomic<uint32_t> sync_w_{0};
  std::atomic<uint32_t> sync_r_{0};
};

}  // namespace rt_amp::extfx
