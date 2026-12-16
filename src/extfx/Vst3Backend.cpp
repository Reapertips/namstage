#include "extfx/Vst3Backend.h"
#include "extfx/Base64.h"

#include "pluginterfaces/base/ibstream.h"
#include "pluginterfaces/vst/vstspeaker.h"
#include "public.sdk/source/common/memorystream.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>

namespace rt_amp::extfx {
namespace {

std::string tchar128_to_utf8(const Steinberg::Vst::TChar* src) {
  if (!src) return {};
  std::string out;
  for (int i = 0; i < 128 && src[i] != 0; ++i) {
    const uint16_t ch = static_cast<uint16_t>(src[i]);
    if (ch < 0x80) {
      out.push_back(static_cast<char>(ch));
    } else if (ch < 0x800) {
      out.push_back(static_cast<char>(0xC0 | (ch >> 6)));
      out.push_back(static_cast<char>(0x80 | (ch & 0x3F)));
    } else {
      out.push_back(static_cast<char>(0xE0 | (ch >> 12)));
      out.push_back(static_cast<char>(0x80 | ((ch >> 6) & 0x3F)));
      out.push_back(static_cast<char>(0x80 | (ch & 0x3F)));
    }
  }
  return out;
}

bool is_pure_instrument(const std::string& sub) {
  std::string low;
  low.reserve(sub.size());
  for (char c : sub) low.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  return (low.find("instrument") != std::string::npos) &&
         (low.find("fx") == std::string::npos);
}

void write_u32_le(std::vector<uint8_t>& dst, uint32_t v) {
  dst.push_back(static_cast<uint8_t>(v & 0xFF));
  dst.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
  dst.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
  dst.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
}

uint32_t read_u32_le(const uint8_t* p) {
  return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
         (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

}  // namespace

Vst3Backend::~Vst3Backend() {
  shutdown();
}

std::unique_ptr<Vst3Backend> Vst3Backend::create(const std::string& bundle_path,
                                                 const std::string& class_uid,
                                                 std::string& out_error) {
  auto ptr = std::unique_ptr<Vst3Backend>(new Vst3Backend());
  if (!ptr->init_instance(bundle_path, class_uid, out_error)) {
    return nullptr;
  }
  return ptr;
}

bool Vst3Backend::init_instance(const std::string& bundle_path, const std::string& class_uid,
                                std::string& out_error) {
  out_error.clear();
  if (is_self_plugin("", class_uid, bundle_path)) {
    out_error = "Cannot host NamStage inside itself";
    return false;
  }

  std::string mod_err;
  module_ = VST3::Hosting::Module::create(bundle_path, mod_err);
  if (!module_) {
    out_error = mod_err.empty() ? "Failed to open VST3 module" : mod_err;
    return false;
  }

  const auto& factory = module_->getFactory();
  const auto finfo = factory.info();
  VST3::Hosting::ClassInfo chosen{};
  bool found = false;

  for (const auto& ci : factory.classInfos()) {
    if (ci.category() != kVstAudioEffectClass) continue;
    if (is_pure_instrument(ci.subCategoriesString())) continue;
    const std::string cid_str = ci.ID().toString();
    if (is_self_plugin(ci.name(), cid_str, bundle_path)) continue;
    if (!class_uid.empty()) {
      if (cid_str == class_uid) {
        chosen = ci;
        found = true;
        break;
      }
    } else {
      chosen = ci;
      found = true;
      break;
    }
  }
  if (!found) {
    out_error = "No compatible VST3 audio effect found in bundle";
    return false;
  }

  name_ = chosen.name();
  vendor_ = chosen.vendor().empty() ? finfo.vendor() : chosen.vendor();
  uid_ = chosen.ID().toString();
  path_ = bundle_path;

  auto host_app = Vst3HostApplication::shared();
  component_ = factory.createInstance<Steinberg::Vst::IComponent>(chosen.ID());
  if (!component_) {
    out_error = "Failed to create VST3 IComponent";
    return false;
  }
  if (component_->initialize(host_app.get()) != Steinberg::kResultOk) {
    out_error = "VST3 component->initialize() failed";
    shutdown();
    return false;
  }

  processor_ = Steinberg::FUnknownPtr<Steinberg::Vst::IAudioProcessor>(component_);
  if (!processor_) {
    out_error = "VST3 component does not expose IAudioProcessor";
    shutdown();
    return false;
  }

  controller_ = Steinberg::FUnknownPtr<Steinberg::Vst::IEditController>(component_);
  if (controller_) {
    single_component_ = true;
  } else {
    Steinberg::TUID ctrl_tuid{};
    if (component_->getControllerClassId(ctrl_tuid) == Steinberg::kResultTrue) {
      VST3::UID ctrl_uid = VST3::UID::fromTUID(ctrl_tuid);
      controller_ = factory.createInstance<Steinberg::Vst::IEditController>(ctrl_uid);
      if (controller_ && controller_->initialize(host_app.get()) != Steinberg::kResultOk) {
        controller_ = nullptr;
      }
    }
  }

  handler_ = Steinberg::owned(new Vst3ComponentHandler());
  if (controller_) {
    controller_->setComponentHandler(handler_.get());
    if (!single_component_) {
      comp_cp_ = Steinberg::FUnknownPtr<Steinberg::Vst::IConnectionPoint>(component_);
      ctrl_cp_ = Steinberg::FUnknownPtr<Steinberg::Vst::IConnectionPoint>(controller_);
      if (comp_cp_ && ctrl_cp_) {
        comp_cp_->connect(ctrl_cp_.get());
        ctrl_cp_->connect(comp_cp_.get());
      }
      Steinberg::MemoryStream ms;
      if (component_->getState(&ms) == Steinberg::kResultTrue) {
        ms.seek(0, Steinberg::IBStream::kIBSeekSet, nullptr);
        controller_->setComponentState(&ms);
      }
    }
  }

  return prepare(48000.0, 512);
}

void Vst3Backend::shutdown() {
  if (processing_ && processor_) {
    processor_->setProcessing(false);
    processing_ = false;
  }
  if (active_ && component_) {
    component_->setActive(false);
    active_ = false;
  }
  process_data_.unprepare();

  if (comp_cp_ && ctrl_cp_) {
    comp_cp_->disconnect(ctrl_cp_.get());
    ctrl_cp_->disconnect(comp_cp_.get());
  }
  comp_cp_ = nullptr;
  ctrl_cp_ = nullptr;

  if (controller_) {
    controller_->setComponentHandler(nullptr);
    if (!single_component_) {
      controller_->terminate();
    }
    controller_ = nullptr;
  }
  processor_ = nullptr;
  if (component_) {
    component_->terminate();
    component_ = nullptr;
  }
  handler_ = nullptr;
  module_.reset();
}

bool Vst3Backend::prepare(double sample_rate, uint32_t max_block) {
  if (!component_ || !processor_) return false;
  sample_rate_ = std::max(8000.0, sample_rate);
  max_block_ = std::clamp(max_block, 16u, kBufCap);

  if (processing_) {
    processor_->setProcessing(false);
    processing_ = false;
  }
  if (active_) {
    component_->setActive(false);
    active_ = false;
  }
  process_data_.unprepare();

  const int32_t in_buses = component_->getBusCount(Steinberg::Vst::kAudio, Steinberg::Vst::kInput);
  const int32_t out_buses = component_->getBusCount(Steinberg::Vst::kAudio, Steinberg::Vst::kOutput);
  if (out_buses <= 0) return false;

  // Prefer Stereo -> Stereo, fallback Mono -> Stereo
  Steinberg::Vst::SpeakerArrangement in_arr = Steinberg::Vst::SpeakerArr::kStereo;
  Steinberg::Vst::SpeakerArrangement out_arr = Steinberg::Vst::SpeakerArr::kStereo;
  num_in_ch_ = (in_buses > 0) ? 2 : 0;
  num_out_ch_ = 2;

  if (in_buses > 0) {
    if (processor_->setBusArrangements(&in_arr, 1, &out_arr, 1) != Steinberg::kResultTrue) {
      in_arr = Steinberg::Vst::SpeakerArr::kMono;
      if (processor_->setBusArrangements(&in_arr, 1, &out_arr, 1) == Steinberg::kResultTrue) {
        num_in_ch_ = 1;
        num_out_ch_ = 2;
      } else {
        // Accept whatever default bus counts the plugin provides
        Steinberg::Vst::BusInfo bi{};
        if (component_->getBusInfo(Steinberg::Vst::kAudio, Steinberg::Vst::kInput, 0, bi) ==
            Steinberg::kResultOk) {
          num_in_ch_ = std::clamp(static_cast<int32_t>(bi.channelCount), 1, 2);
        }
        if (component_->getBusInfo(Steinberg::Vst::kAudio, Steinberg::Vst::kOutput, 0, bi) ==
            Steinberg::kResultOk) {
          num_out_ch_ = std::clamp(static_cast<int32_t>(bi.channelCount), 1, 2);
        }
      }
    }
  } else {
    num_in_ch_ = 0;
  }

  if (in_buses > 0) {
    component_->activateBus(Steinberg::Vst::kAudio, Steinberg::Vst::kInput, 0, true);
  }
  component_->activateBus(Steinberg::Vst::kAudio, Steinberg::Vst::kOutput, 0, true);

  Steinberg::Vst::ProcessSetup setup{};
  setup.processMode = Steinberg::Vst::kRealtime;
  setup.symbolicSampleSize = Steinberg::Vst::kSample32;
  setup.maxSamplesPerBlock = static_cast<Steinberg::int32>(max_block_);
  setup.sampleRate = sample_rate_;
  if (processor_->setupProcessing(setup) != Steinberg::kResultOk) {
    return false;
  }

  // Zero-buffer mode: HostProcessData allocates pointer arrays only (we point to in_ptrs_/out_ptrs_)
  process_data_.prepare(*component_, 0, Steinberg::Vst::kSample32);
  process_data_.processMode = Steinberg::Vst::kRealtime;
  process_data_.symbolicSampleSize = Steinberg::Vst::kSample32;
  process_data_.inputParameterChanges = &in_param_changes_;
  process_data_.outputParameterChanges = &out_param_changes_;
  process_data_.inputEvents = &in_events_;
  process_data_.outputEvents = &out_events_;
  process_data_.processContext = &process_context_;

  if (component_->setActive(true) != Steinberg::kResultOk) {
    return false;
  }
  active_ = true;

  if (processor_->setProcessing(true) == Steinberg::kResultOk) {
    processing_ = true;
  }

  latency_.store(processor_->getLatencySamples(), std::memory_order_release);
  return true;
}

void Vst3Backend::reset() noexcept {
  project_samples_ = 0;
  in_l_.fill(0.0f);
  in_r_.fill(0.0f);
  out_l_.fill(0.0f);
  out_r_.fill(0.0f);
}

void Vst3Backend::queue_param_change_rt(uint32_t param_id, double norm) noexcept {
  Steinberg::int32 idx = 0;
  auto* q = in_param_changes_.addParameterData(param_id, idx);
  if (q) {
    Steinberg::int32 pidx = 0;
    q->addPoint(0, std::clamp(norm, 0.0, 1.0), pidx);
  }
}

void Vst3Backend::set_param_norm_rt(uint32_t param_id, double norm) noexcept {
  const double clamped = std::clamp(norm, 0.0, 1.0);
  queue_param_change_rt(param_id, clamped);
  const uint32_t w = sync_w_.load(std::memory_order_relaxed);
  const uint32_t r = sync_r_.load(std::memory_order_acquire);
  if (w - r < kSyncCap) {
    sync_ring_[w % kSyncCap] = {param_id, clamped};
    sync_w_.store(w + 1u, std::memory_order_release);
  }
}

void Vst3Backend::process_block(float* left, float* right, uint32_t nframes,
                                double host_bpm) noexcept {
  if (!processor_ || !active_ || !left || !right || nframes == 0) return;

  // Drain any UI-thread edits from the plugin's floating window
  if (handler_) {
    Vst3ComponentHandler::PendingEdit ed{};
    while (handler_->pop_ui_edit(ed)) {
      queue_param_change_rt(ed.param_id, ed.value);
    }
  }

  uint32_t offset = 0;
  while (offset < nframes) {
    const uint32_t chunk = std::min(nframes - offset, std::min(max_block_, kBufCap));
    for (uint32_t i = 0; i < chunk; ++i) {
      in_l_[i] = left[offset + i];
      in_r_[i] = right[offset + i];
      out_l_[i] = 0.0f;
      out_r_[i] = 0.0f;
    }

    process_data_.numSamples = static_cast<Steinberg::int32>(chunk);
    if (process_data_.numInputs > 0 && process_data_.inputs) {
      if (num_in_ch_ == 1) {
        // Sum to mono in L for mono-only guitar plugins
        for (uint32_t i = 0; i < chunk; ++i) {
          in_l_[i] = 0.5f * (in_l_[i] + in_r_[i]);
        }
        process_data_.setChannelBuffers(Steinberg::Vst::kInput, 0, in_ptrs_.data(), 1);
      } else {
        process_data_.setChannelBuffers(Steinberg::Vst::kInput, 0, in_ptrs_.data(), 2);
      }
      process_data_.inputs[0].silenceFlags = 0;
    }
    if (process_data_.numOutputs > 0 && process_data_.outputs) {
      process_data_.setChannelBuffers(Steinberg::Vst::kOutput, 0, out_ptrs_.data(),
                                      std::min<int32_t>(2, num_out_ch_));
      process_data_.outputs[0].silenceFlags = 0;
    }

    process_context_.state = Steinberg::Vst::ProcessContext::kTempoValid |
                             Steinberg::Vst::ProcessContext::kPlaying |
                             Steinberg::Vst::ProcessContext::kProjectTimeMusicValid;
    process_context_.sampleRate = sample_rate_;
    process_context_.projectTimeSamples = project_samples_;
    process_context_.tempo = std::clamp(host_bpm, 20.0, 400.0);
    process_context_.timeSigNumerator = 4;
    process_context_.timeSigDenominator = 4;

    processor_->process(process_data_);

    if (num_out_ch_ == 1) {
      for (uint32_t i = 0; i < chunk; ++i) {
        left[offset + i] = out_l_[i];
        right[offset + i] = out_l_[i];
      }
    } else {
      for (uint32_t i = 0; i < chunk; ++i) {
        left[offset + i] = out_l_[i];
        right[offset + i] = out_r_[i];
      }
    }

    in_param_changes_.clearQueue();
    out_param_changes_.clearQueue();
    in_events_.clear();
    out_events_.clear();
    project_samples_ += static_cast<int64_t>(chunk);
    offset += chunk;
  }
}

std::vector<ExternalParamInfo> Vst3Backend::list_parameters() const {
  std::vector<ExternalParamInfo> out;
  if (!controller_) return out;
  const Steinberg::int32 n = controller_->getParameterCount();
  out.reserve(static_cast<size_t>(std::max<Steinberg::int32>(0, n)));
  for (Steinberg::int32 i = 0; i < n; ++i) {
    Steinberg::Vst::ParameterInfo pi{};
    if (controller_->getParameterInfo(i, pi) != Steinberg::kResultOk) continue;
    if (pi.flags & Steinberg::Vst::ParameterInfo::kIsHidden) continue;
    if (pi.flags & Steinberg::Vst::ParameterInfo::kIsReadOnly) continue;
    ExternalParamInfo info;
    info.param_id = static_cast<uint32_t>(pi.id);
    info.name = tchar128_to_utf8(pi.title);
    if (info.name.empty()) info.name = tchar128_to_utf8(pi.shortTitle);
    if (info.name.empty()) info.name = "Param " + std::to_string(info.param_id);
    info.unit = tchar128_to_utf8(pi.units);
    info.default_norm = std::clamp(pi.defaultNormalizedValue, 0.0, 1.0);
    out.push_back(std::move(info));
  }
  return out;
}

double Vst3Backend::get_param_norm(uint32_t param_id) const {
  if (!controller_) return 0.5;
  return std::clamp(controller_->getParamNormalized(param_id), 0.0, 1.0);
}

std::string Vst3Backend::format_param_value(uint32_t param_id, double norm) const {
  if (!controller_) return {};
  Steinberg::Vst::String128 str{};
  if (controller_->getParamStringByValue(param_id, std::clamp(norm, 0.0, 1.0), str) ==
      Steinberg::kResultOk) {
    std::string s = tchar128_to_utf8(str);
    if (!s.empty()) return s;
  }
  char buf[24]{};
  std::snprintf(buf, sizeof(buf), "%.0f%%", std::clamp(norm, 0.0, 1.0) * 100.0);
  return buf;
}

std::string Vst3Backend::save_state_base64() const {
  if (!component_) return {};
  Steinberg::MemoryStream comp_ms;
  std::vector<uint8_t> comp_bytes;
  if (component_->getState(&comp_ms) == Steinberg::kResultTrue && comp_ms.getSize() > 0) {
    const auto* p = reinterpret_cast<const uint8_t*>(comp_ms.getData());
    comp_bytes.assign(p, p + static_cast<size_t>(comp_ms.getSize()));
  }

  std::vector<uint8_t> ctrl_bytes;
  if (controller_) {
    Steinberg::MemoryStream ctrl_ms;
    if (controller_->getState(&ctrl_ms) == Steinberg::kResultTrue && ctrl_ms.getSize() > 0) {
      const auto* p = reinterpret_cast<const uint8_t*>(ctrl_ms.getData());
      ctrl_bytes.assign(p, p + static_cast<size_t>(ctrl_ms.getSize()));
    }
  }

  std::vector<uint8_t> packed;
  packed.reserve(12 + comp_bytes.size() + ctrl_bytes.size());
  packed.push_back('N');
  packed.push_back('V');
  packed.push_back('3');
  packed.push_back('S');
  write_u32_le(packed, static_cast<uint32_t>(comp_bytes.size()));
  packed.insert(packed.end(), comp_bytes.begin(), comp_bytes.end());
  write_u32_le(packed, static_cast<uint32_t>(ctrl_bytes.size()));
  packed.insert(packed.end(), ctrl_bytes.begin(), ctrl_bytes.end());
  return base64_encode(packed.data(), packed.size());
}

bool Vst3Backend::restore_state_base64(const std::string& b64) {
  if (!component_ || b64.empty()) return false;
  std::vector<uint8_t> raw;
  if (!base64_decode(b64, raw) || raw.size() < 12) return false;
  if (raw[0] != 'N' || raw[1] != 'V' || raw[2] != '3' || raw[3] != 'S') return false;

  const uint32_t comp_len = read_u32_le(raw.data() + 4);
  if (8ull + comp_len + 4ull > raw.size()) return false;
  const uint32_t ctrl_len = read_u32_le(raw.data() + 8 + comp_len);
  if (12ull + comp_len + ctrl_len > raw.size()) return false;

  if (comp_len > 0) {
    Steinberg::MemoryStream comp_ms(raw.data() + 8, static_cast<Steinberg::TSize>(comp_len));
    component_->setState(&comp_ms);
    if (controller_ && !single_component_) {
      comp_ms.seek(0, Steinberg::IBStream::kIBSeekSet, nullptr);
      controller_->setComponentState(&comp_ms);
    }
  }
  if (ctrl_len > 0 && controller_) {
    Steinberg::MemoryStream ctrl_ms(raw.data() + 12 + comp_len,
                                    static_cast<Steinberg::TSize>(ctrl_len));
    controller_->setState(&ctrl_ms);
  }
  if (processor_) {
    latency_.store(processor_->getLatencySamples(), std::memory_order_release);
  }
  return true;
}

bool Vst3Backend::consume_dirty_flag() noexcept {
  // Also drain Quick Knob controller sync on main/UI thread!
  if (controller_) {
    uint32_t r = sync_r_.load(std::memory_order_relaxed);
    const uint32_t w = sync_w_.load(std::memory_order_acquire);
    while (r != w) {
      const auto item = sync_ring_[r % kSyncCap];
      controller_->setParamNormalized(item.param_id, item.norm);
      ++r;
    }
    sync_r_.store(r, std::memory_order_release);
  }
  return handler_ ? handler_->consume_dirty() : false;
}

bool Vst3Backend::consume_latency_changed() noexcept {
  if (!handler_ || !handler_->consume_latency_changed()) return false;
  if (processor_) {
    latency_.store(processor_->getLatencySamples(), std::memory_order_release);
  }
  return true;
}

bool Vst3Backend::consume_last_touched_param(uint32_t& out_id, std::string& out_name) {
  if (!handler_ || !handler_->consume_last_touched(out_id)) return false;
  out_name.clear();
  if (controller_) {
    const Steinberg::int32 n = controller_->getParameterCount();
    for (Steinberg::int32 i = 0; i < n; ++i) {
      Steinberg::Vst::ParameterInfo pi{};
      if (controller_->getParameterInfo(i, pi) == Steinberg::kResultOk &&
          static_cast<uint32_t>(pi.id) == out_id) {
        out_name = tchar128_to_utf8(pi.title);
        break;
      }
    }
  }
  if (out_name.empty()) out_name = "Param " + std::to_string(out_id);
  return true;
}

void* Vst3Backend::create_vst3_plug_view() {
  if (!controller_) return nullptr;
  Steinberg::IPlugView* view = controller_->createView(Steinberg::Vst::ViewType::kEditor);
  return static_cast<void*>(view);
}

}  // namespace rt_amp::extfx
