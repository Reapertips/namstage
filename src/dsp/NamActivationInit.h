#pragma once

#include <NAM/activations.h>

#include <mutex>

namespace rt_amp::dsp {

// Thread-safe one-time process-wide enablement of NeuralAmpModelerCore fast_tanh.
// Activation::enable_fast_tanh() mutates a non-synchronized static map inside nam_core,
// so every NAM loader path must synchronize through this single once_flag.
inline void ensure_nam_fast_tanh_enabled() noexcept {
  static std::once_flag once_flag;
  std::call_once(once_flag, []() {
    nam::activations::Activation::enable_fast_tanh();
  });
}

}  // namespace rt_amp::dsp
