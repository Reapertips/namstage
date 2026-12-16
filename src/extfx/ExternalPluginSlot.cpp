#include "extfx/ExternalPluginSlot.h"

#include <algorithm>
#include <cmath>

namespace rt_amp::extfx {

ExternalPluginSlot::ExternalPluginSlot() {
  prepare(48000.0, 512);
}

ExternalPluginSlot::~ExternalPluginSlot() {
  ExternalPluginBackend* old = active_backend_.exchange(nullptr, std::memory_order_acq_rel);
  std::lock_guard<std::mutex> lk(retire_mutex_);
  delete old;
  for (auto& r : retired_) {
    delete r.ptr;
  }
  retired_.clear();
}

void ExternalPluginSlot::prepare(double sample_rate, uint32_t max_block) noexcept {
  sample_rate_ = std::max(8000.0, sample_rate);
  max_block_ = std::clamp(max_block, 16u, kMaxChunk);
  bypass_smoother_.set_tau(0.006, sample_rate_);
  in_gain_smoother_.set_tau(0.005, sample_rate_);
  out_gain_smoother_.set_tau(0.005, sample_rate_);
  mix_smoother_.set_tau(0.005, sample_rate_);

  {
    std::lock_guard<std::mutex> lk(retire_mutex_);
    if (auto* b = active_backend_.load(std::memory_order_acquire)) {
      b->prepare(sample_rate_, max_block_);
      cached_latency_.store(b->latency_samples(), std::memory_order_release);
    }
    drain_retired_locked();
  }
  snap_targets();
  reset();
}

void ExternalPluginSlot::reset() noexcept {
  dry_ring_l_.fill(0.0f);
  dry_ring_r_.fill(0.0f);
  dry_write_pos_ = 0;
  if (auto* b = active_backend_.load(std::memory_order_acquire)) {
    b->reset();
  }
}

void ExternalPluginSlot::snap_targets() noexcept {
  bypass_smoother_.snap(enabled_ ? 1.0 : 0.0);
  in_gain_smoother_.snap(dsp::db_to_linear(input_db_));
  out_gain_smoother_.snap(dsp::db_to_linear(output_db_));
  mix_smoother_.snap(std::clamp(mix_pct_ / 100.0, 0.0, 1.0));
}

void ExternalPluginSlot::set_input_db(double db) noexcept {
  input_db_ = std::clamp(db, -18.0, 18.0);
}

void ExternalPluginSlot::set_mix_pct(double pct) noexcept {
  mix_pct_ = std::clamp(pct, 0.0, 100.0);
}

void ExternalPluginSlot::set_output_db(double db) noexcept {
  output_db_ = std::clamp(db, -18.0, 18.0);
}

void ExternalPluginSlot::set_quick_knob_target(size_t knob_idx, bool bound, uint32_t param_id,
                                               double norm) noexcept {
  if (knob_idx >= kMaxQuickKnobs) return;
  auto& rk = rt_knobs_[knob_idx];
  rk.param_id.store(param_id, std::memory_order_relaxed);
  rk.norm.store(std::clamp(norm, 0.0, 1.0), std::memory_order_relaxed);
  rk.bound.store(bound, std::memory_order_release);
}

void ExternalPluginSlot::set_backend(std::unique_ptr<ExternalPluginBackend> backend) {
  std::lock_guard<std::mutex> lk(retire_mutex_);
  if (backend) {
    backend->prepare(sample_rate_, max_block_);
    cached_latency_.store(backend->latency_samples(), std::memory_order_release);
  } else {
    cached_latency_.store(0u, std::memory_order_release);
  }
  for (auto& rk : rt_knobs_) {
    rk.last_sent_norm = -1.0;
    rk.last_sent_id = 0xFFFFFFFFu;
  }
  ExternalPluginBackend* old =
      active_backend_.exchange(backend.release(), std::memory_order_acq_rel);
  if (old) {
    retire_backend_locked(old);
  }
  drain_retired_locked();
}

void ExternalPluginSlot::clear_backend() {
  set_backend(nullptr);
}

void ExternalPluginSlot::retire_backend_locked(ExternalPluginBackend* old_ptr) {
  if (!old_ptr) return;
  const uint64_t snap_epoch = rt_epoch_.load(std::memory_order_acquire);
  retired_.push_back({old_ptr, snap_epoch});
}

void ExternalPluginSlot::drain_retired_locked() {
  const uint32_t in_flight = rt_in_flight_.load(std::memory_order_acquire);
  const uint64_t cur_epoch = rt_epoch_.load(std::memory_order_acquire);
  auto it = retired_.begin();
  while (it != retired_.end()) {
    // Safe to delete if audio thread is not currently inside process() OR has advanced >= 2 epochs
    if (in_flight == 0 || (cur_epoch > it->retire_epoch + 1)) {
      delete it->ptr;
      it = retired_.erase(it);
    } else {
      ++it;
    }
  }
}

void ExternalPluginSlot::drain_retired() {
  std::lock_guard<std::mutex> lk(retire_mutex_);
  drain_retired_locked();
}

void ExternalPluginSlot::process(float* in_out_l, float* in_out_r, uint32_t num_samples) noexcept {
  if (!in_out_l || !in_out_r || num_samples == 0) return;

  const double target_bypass = enabled_ ? 1.0 : 0.0;
  const double target_in_gain = dsp::db_to_linear(input_db_);
  const double target_out_gain = dsp::db_to_linear(output_db_);
  const double target_mix = std::clamp(mix_pct_ / 100.0, 0.0, 1.0);

  // Fast pass-through if no backend is loaded or completely bypassed & settled
  rt_in_flight_.fetch_add(1, std::memory_order_acq_rel);
  rt_epoch_.fetch_add(1, std::memory_order_release);
  ExternalPluginBackend* backend = active_backend_.load(std::memory_order_acquire);

  if (!backend) {
    // Still push dry samples into ring buffer? Not needed when empty; keep bypass smoother current.
    for (uint32_t i = 0; i < num_samples; ++i) {
      bypass_smoother_.next(target_bypass);
      in_gain_smoother_.next(target_in_gain);
      out_gain_smoother_.next(target_out_gain);
      mix_smoother_.next(target_mix);
    }
    rt_in_flight_.fetch_sub(1, std::memory_order_acq_rel);
    return;
  }

  // Forward any changed Quick Knob values lock-free to the active backend before processing
  for (size_t k = 0; k < kMaxQuickKnobs; ++k) {
    auto& rk = rt_knobs_[k];
    if (!rk.bound.load(std::memory_order_acquire)) continue;
    const uint32_t pid = rk.param_id.load(std::memory_order_relaxed);
    const double nv = rk.norm.load(std::memory_order_relaxed);
    if (pid != rk.last_sent_id || std::abs(nv - rk.last_sent_norm) > 1.0e-5) {
      backend->set_param_norm_rt(pid, nv);
      rk.last_sent_id = pid;
      rk.last_sent_norm = nv;
    }
  }

  const uint32_t lat = std::min(backend->latency_samples(), kDryRingCap - 1u);
  cached_latency_.store(lat, std::memory_order_relaxed);

  uint32_t offset = 0;
  while (offset < num_samples) {
    const uint32_t chunk = std::min(num_samples - offset, kMaxChunk);
    for (uint32_t i = 0; i < chunk; ++i) {
      const float dl = in_out_l[offset + i];
      const float dr = in_out_r[offset + i];
      dry_ring_l_[dry_write_pos_] = dl;
      dry_ring_r_[dry_write_pos_] = dr;
      const uint32_t read_pos = (dry_write_pos_ - lat) & (kDryRingCap - 1u);
      dry_aligned_l_[i] = dry_ring_l_[read_pos];
      dry_aligned_r_[i] = dry_ring_r_[read_pos];
      dry_write_pos_ = (dry_write_pos_ + 1u) & (kDryRingCap - 1u);

      const float ig = static_cast<float>(in_gain_smoother_.next(target_in_gain));
      wet_l_[i] = dl * ig;
      wet_r_[i] = dr * ig;
    }

    backend->process_block(wet_l_.data(), wet_r_.data(), chunk, host_bpm_);

    const float phase_sign = phase_invert_ ? -1.0f : 1.0f;
    for (uint32_t i = 0; i < chunk; ++i) {
      float wl = wet_l_[i];
      float wr = wet_r_[i];
      if (!std::isfinite(wl)) wl = 0.0f;
      if (!std::isfinite(wr)) wr = 0.0f;
      const float og = static_cast<float>(out_gain_smoother_.next(target_out_gain)) * phase_sign;
      wl *= og;
      wr *= og;

      const float mix = static_cast<float>(mix_smoother_.next(target_mix));
      const float al = dry_aligned_l_[i];
      const float ar = dry_aligned_r_[i];
      const float blended_l = al * (1.0f - mix) + wl * mix;
      const float blended_r = ar * (1.0f - mix) + wr * mix;

      const float en = static_cast<float>(bypass_smoother_.next(target_bypass));
      in_out_l[offset + i] = al * (1.0f - en) + blended_l * en;
      in_out_r[offset + i] = ar * (1.0f - en) + blended_r * en;
    }

    offset += chunk;
  }

  rt_in_flight_.fetch_sub(1, std::memory_order_acq_rel);
}

std::vector<ExternalParamInfo> ExternalPluginSlot::list_parameters() {
  std::lock_guard<std::mutex> lk(retire_mutex_);
  auto* b = active_backend_.load(std::memory_order_acquire);
  return b ? b->list_parameters() : std::vector<ExternalParamInfo>{};
}

double ExternalPluginSlot::get_param_norm(uint32_t param_id) {
  std::lock_guard<std::mutex> lk(retire_mutex_);
  auto* b = active_backend_.load(std::memory_order_acquire);
  return b ? b->get_param_norm(param_id) : 0.5;
}

std::string ExternalPluginSlot::format_param_value(uint32_t param_id, double norm) {
  std::lock_guard<std::mutex> lk(retire_mutex_);
  auto* b = active_backend_.load(std::memory_order_acquire);
  return b ? b->format_param_value(param_id, norm) : std::string{};
}

std::string ExternalPluginSlot::save_state_base64() {
  std::lock_guard<std::mutex> lk(retire_mutex_);
  auto* b = active_backend_.load(std::memory_order_acquire);
  return b ? b->save_state_base64() : std::string{};
}

bool ExternalPluginSlot::restore_state_base64(const std::string& b64) {
  std::lock_guard<std::mutex> lk(retire_mutex_);
  auto* b = active_backend_.load(std::memory_order_acquire);
  if (!b) return false;
  const bool ok = b->restore_state_base64(b64);
  cached_latency_.store(b->latency_samples(), std::memory_order_release);
  return ok;
}

bool ExternalPluginSlot::consume_dirty_flag() {
  std::lock_guard<std::mutex> lk(retire_mutex_);
  auto* b = active_backend_.load(std::memory_order_acquire);
  return b ? b->consume_dirty_flag() : false;
}

bool ExternalPluginSlot::consume_latency_changed() {
  std::lock_guard<std::mutex> lk(retire_mutex_);
  auto* b = active_backend_.load(std::memory_order_acquire);
  if (!b) return false;
  const bool chg = b->consume_latency_changed();
  if (chg) {
    cached_latency_.store(b->latency_samples(), std::memory_order_release);
  }
  return chg;
}

bool ExternalPluginSlot::consume_last_touched_param(uint32_t& out_id, std::string& out_name) {
  std::lock_guard<std::mutex> lk(retire_mutex_);
  auto* b = active_backend_.load(std::memory_order_acquire);
  return b ? b->consume_last_touched_param(out_id, out_name) : false;
}

void* ExternalPluginSlot::create_vst3_plug_view() {
  std::lock_guard<std::mutex> lk(retire_mutex_);
  auto* b = active_backend_.load(std::memory_order_acquire);
  return b ? b->create_vst3_plug_view() : nullptr;
}

void* ExternalPluginSlot::native_au_audio_unit() {
  std::lock_guard<std::mutex> lk(retire_mutex_);
  auto* b = active_backend_.load(std::memory_order_acquire);
  return b ? b->native_au_audio_unit() : nullptr;
}

}  // namespace rt_amp::extfx
