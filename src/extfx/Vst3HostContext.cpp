#include "extfx/Vst3HostContext.h"

#include "pluginterfaces/base/ustring.h"

namespace rt_amp::extfx {

Steinberg::IPtr<Vst3HostApplication>& Vst3HostApplication::shared() {
  static Steinberg::IPtr<Vst3HostApplication> inst =
      Steinberg::owned(new Vst3HostApplication());
  return inst;
}

Steinberg::tresult PLUGIN_API Vst3HostApplication::getName(Steinberg::Vst::String128 name) {
  Steinberg::UString128("NamStage").copyTo(name, 128);
  return Steinberg::kResultTrue;
}

IMPLEMENT_FUNKNOWN_METHODS(Vst3ComponentHandler, Steinberg::Vst::IComponentHandler,
                           Steinberg::Vst::IComponentHandler::iid)

Steinberg::tresult PLUGIN_API Vst3ComponentHandler::beginEdit(Steinberg::Vst::ParamID id) {
  last_touched_id_.store(static_cast<uint32_t>(id), std::memory_order_release);
  has_last_touched_.store(true, std::memory_order_release);
  return Steinberg::kResultOk;
}

Steinberg::tresult PLUGIN_API Vst3ComponentHandler::performEdit(
    Steinberg::Vst::ParamID id, Steinberg::Vst::ParamValue valueNormalized) {
  last_touched_id_.store(static_cast<uint32_t>(id), std::memory_order_release);
  has_last_touched_.store(true, std::memory_order_release);
  dirty_.store(true, std::memory_order_release);

  const uint32_t w = write_idx_.load(std::memory_order_relaxed);
  const uint32_t r = read_idx_.load(std::memory_order_acquire);
  if (w - r < kRingCap) {
    ring_[w % kRingCap] = {static_cast<uint32_t>(id), valueNormalized};
    write_idx_.store(w + 1u, std::memory_order_release);
  }
  return Steinberg::kResultOk;
}

Steinberg::tresult PLUGIN_API Vst3ComponentHandler::endEdit(Steinberg::Vst::ParamID id) {
  (void)id;
  dirty_.store(true, std::memory_order_release);
  return Steinberg::kResultOk;
}

Steinberg::tresult PLUGIN_API Vst3ComponentHandler::restartComponent(Steinberg::int32 flags) {
  if (flags & Steinberg::Vst::kLatencyChanged) {
    latency_changed_.store(true, std::memory_order_release);
  }
  if (flags & Steinberg::Vst::kParamValuesChanged) {
    params_changed_.store(true, std::memory_order_release);
    dirty_.store(true, std::memory_order_release);
  }
  if (flags & Steinberg::Vst::kIoChanged) {
    latency_changed_.store(true, std::memory_order_release);
  }
  return Steinberg::kResultOk;
}

}  // namespace rt_amp::extfx
