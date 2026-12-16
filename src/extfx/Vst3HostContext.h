#pragma once

#include "pluginterfaces/vst/ivsteditcontroller.h"
#include "pluginterfaces/vst/ivsthostapplication.h"
#include "public.sdk/source/vst/hosting/hostclasses.h"

#include <array>
#include <atomic>
#include <cstdint>

namespace rt_amp::extfx {

class Vst3HostApplication final : public Steinberg::Vst::HostApplication {
 public:
  static Steinberg::IPtr<Vst3HostApplication>& shared();
  Steinberg::tresult PLUGIN_API getName(Steinberg::Vst::String128 name) override;
};

// Per-slot IComponentHandler for VST3 EditController callbacks (100% lock-free SPSC for RT drain)
class Vst3ComponentHandler final : public Steinberg::Vst::IComponentHandler {
 public:
  struct PendingEdit {
    uint32_t param_id = 0;
    double value = 0.0;
  };

  Vst3ComponentHandler() { FUNKNOWN_CTOR }
  ~Vst3ComponentHandler() noexcept { FUNKNOWN_DTOR }

  DECLARE_FUNKNOWN_METHODS

  Steinberg::tresult PLUGIN_API beginEdit(Steinberg::Vst::ParamID id) override;
  Steinberg::tresult PLUGIN_API performEdit(Steinberg::Vst::ParamID id,
                                            Steinberg::Vst::ParamValue valueNormalized) override;
  Steinberg::tresult PLUGIN_API endEdit(Steinberg::Vst::ParamID id) override;
  Steinberg::tresult PLUGIN_API restartComponent(Steinberg::int32 flags) override;

  bool consume_dirty() noexcept { return dirty_.exchange(false, std::memory_order_acq_rel); }
  bool consume_latency_changed() noexcept {
    return latency_changed_.exchange(false, std::memory_order_acq_rel);
  }
  bool consume_params_changed() noexcept {
    return params_changed_.exchange(false, std::memory_order_acq_rel);
  }
  bool consume_last_touched(uint32_t& out_id) noexcept {
    if (!has_last_touched_.exchange(false, std::memory_order_acq_rel)) return false;
    out_id = last_touched_id_.load(std::memory_order_acquire);
    return true;
  }

  // Strictly lock-free audio-thread pop
  bool pop_ui_edit(PendingEdit& out) noexcept {
    const uint32_t r = read_idx_.load(std::memory_order_relaxed);
    const uint32_t w = write_idx_.load(std::memory_order_acquire);
    if (r == w) return false;
    out = ring_[r % kRingCap];
    read_idx_.store(r + 1u, std::memory_order_release);
    return true;
  }

 private:
  static constexpr uint32_t kRingCap = 256;
  std::array<PendingEdit, kRingCap> ring_{};
  std::atomic<uint32_t> write_idx_{0};
  std::atomic<uint32_t> read_idx_{0};

  std::atomic<bool> dirty_{false};
  std::atomic<bool> latency_changed_{false};
  std::atomic<bool> params_changed_{false};
  std::atomic<bool> has_last_touched_{false};
  std::atomic<uint32_t> last_touched_id_{0xFFFFFFFFu};
};

}  // namespace rt_amp::extfx
