#include "extfx/AuBackend.h"
#include "extfx/Base64.h"

#import <AVFoundation/AVFoundation.h>
#import <AudioToolbox/AudioToolbox.h>
#import <Foundation/Foundation.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <vector>

namespace rt_amp::extfx {
namespace {

bool parse_fourcc(const std::string& tok, OSType& out) {
  if (tok.size() == 4u) {
    out = (static_cast<OSType>(static_cast<uint8_t>(tok[0])) << 24) |
          (static_cast<OSType>(static_cast<uint8_t>(tok[1])) << 16) |
          (static_cast<OSType>(static_cast<uint8_t>(tok[2])) << 8) |
          static_cast<OSType>(static_cast<uint8_t>(tok[3]));
    return true;
  }
  if (tok.size() == 8u) {
    char* endp = nullptr;
    unsigned long v = std::strtoul(tok.c_str(), &endp, 16);
    if (endp && *endp == '\0') {
      out = static_cast<OSType>(v);
      return true;
    }
  }
  return false;
}

bool parse_au_uid(const std::string& uid, AudioComponentDescription& out_desc) {
  const size_t c1 = uid.find(':');
  if (c1 == std::string::npos) return false;
  const size_t c2 = uid.find(':', c1 + 1);
  if (c2 == std::string::npos) return false;
  OSType tp = 0, sub = 0, mfr = 0;
  if (!parse_fourcc(uid.substr(0, c1), tp) ||
      !parse_fourcc(uid.substr(c1 + 1, c2 - c1 - 1), sub) ||
      !parse_fourcc(uid.substr(c2 + 1), mfr)) {
    return false;
  }
  out_desc = {};
  out_desc.componentType = tp;
  out_desc.componentSubType = sub;
  out_desc.componentManufacturer = mfr;
  return true;
}

struct AuPullCtx {
  std::vector<float> in_l;
  std::vector<float> in_r;
  uint32_t max_frames = 512;
  uint32_t cur_frames = 0;
};

class AuBackend final : public ExternalPluginBackend {
 public:
  AuBackend(AUAudioUnit* au, std::string uid, std::string name, std::string vendor)
      : au_(au), uid_(std::move(uid)), name_(std::move(name)), vendor_(std::move(vendor)) {
    // Cache parameters & stable 32-bit param IDs
    NSArray<AUParameter*>* all = au_.parameterTree ? au_.parameterTree.allParameters : nil;
    uint32_t fallback_idx = 0;
    for (AUParameter* p in all) {
      if ((p.flags & kAudioUnitParameterFlag_IsWritable) == 0) {
        continue;
      }
      uint32_t pid = 0;
      if (p.address < 0x80000000ULL) {
        pid = static_cast<uint32_t>(p.address);
      } else {
        pid = 0x80000000u + fallback_idx++;
      }
      param_entries_.push_back(
          {pid, p.address, static_cast<double>(p.minValue), static_cast<double>(p.maxValue), p});
    }

    // Pre-allocate stereo planar AudioBufferList storage (header + 2 AudioBuffers)
    const size_t abl_bytes = offsetof(AudioBufferList, mBuffers) + 2u * sizeof(AudioBuffer);
    out_abl_raw_.resize(abl_bytes, 0);

    // Pre-allocate pull input block once off the audio thread
    AuPullCtx* ctx_ptr = &pull_ctx_;
    pull_block_ = ^AUAudioUnitStatus(AudioUnitRenderActionFlags* /*actionFlags*/,
                                     const AudioTimeStamp* /*timestamp*/,
                                     AUAudioFrameCount frameCount,
                                     NSInteger inputBusNumber,
                                     AudioBufferList* inputData) {
      if (inputBusNumber != 0 || !inputData || inputData->mNumberBuffers < 1) {
        return kAudioUnitErr_InvalidParameter;
      }
      const uint32_t n = std::min<uint32_t>(frameCount, ctx_ptr->cur_frames);
      if (inputData->mBuffers[0].mData && n > 0) {
        std::memcpy(inputData->mBuffers[0].mData, ctx_ptr->in_l.data(), n * sizeof(float));
        inputData->mBuffers[0].mDataByteSize = n * sizeof(float);
      }
      if (inputData->mNumberBuffers > 1 && inputData->mBuffers[1].mData && n > 0) {
        std::memcpy(inputData->mBuffers[1].mData, ctx_ptr->in_r.data(), n * sizeof(float));
        inputData->mBuffers[1].mDataByteSize = n * sizeof(float);
      }
      return noErr;
    };

    // Parameter observer for dirty + last-touched parameter tracking
    if (au_.parameterTree) {
      observer_token_ = [au_.parameterTree
          tokenByAddingParameterObserver:^(AUParameterAddress address, AUValue /*value*/) {
            dirty_flag_.store(true, std::memory_order_release);
            last_touched_addr_.store(address, std::memory_order_release);
            has_last_touched_.store(true, std::memory_order_release);
          }];
    }
  }

  ~AuBackend() override {
    if (au_ && au_.parameterTree && observer_token_ != nullptr) {
      [au_.parameterTree removeParameterObserver:observer_token_];
      observer_token_ = nullptr;
    }
    if (resources_allocated_ && au_) {
      [au_ deallocateRenderResources];
      resources_allocated_ = false;
    }
    render_block_ = nil;
    schedule_param_block_ = nil;
    pull_block_ = nil;
    au_ = nil;
  }

  ExternalPluginFormat format() const noexcept override { return ExternalPluginFormat::kAu; }
  std::string plugin_name() const override { return name_; }
  std::string plugin_vendor() const override { return vendor_; }
  std::string plugin_uid() const override { return uid_; }
  std::string plugin_path() const override { return uid_; }

  bool prepare(double sample_rate, uint32_t max_block) override {
    if (!au_) return false;
    sample_rate_ = std::max(8000.0, sample_rate);
    const uint32_t max_f = std::clamp(max_block, 16u, 8192u);
    pull_ctx_.max_frames = max_f;
    pull_ctx_.in_l.assign(max_f, 0.0f);
    pull_ctx_.in_r.assign(max_f, 0.0f);

    if (resources_allocated_) {
      [au_ deallocateRenderResources];
      resources_allocated_ = false;
    }

    AVAudioFormat* fmt = [[AVAudioFormat alloc] initStandardFormatWithSampleRate:sample_rate_
                                                                        channels:2];
    if (!fmt) return false;
    if (au_.inputBusses.count > 0) {
      NSError* err = nil;
      [au_.inputBusses[0] setFormat:fmt error:&err];
    }
    if (au_.outputBusses.count > 0) {
      NSError* err = nil;
      [au_.outputBusses[0] setFormat:fmt error:&err];
    }
    au_.maximumFramesToRender = static_cast<AUAudioFrameCount>(max_f);
    NSError* alloc_err = nil;
    if (![au_ allocateRenderResourcesAndReturnError:&alloc_err]) {
      return false;
    }
    resources_allocated_ = true;
    render_block_ = au_.renderBlock;
    schedule_param_block_ = au_.scheduleParameterBlock;
    sample_pos_ = 0;
    return (render_block_ != nil);
  }

  void reset() noexcept override {
    if (au_) {
      [au_ reset];
    }
    sample_pos_ = 0;
  }

  void process_block(float* left, float* right, uint32_t nframes,
                     double /*host_bpm*/) noexcept override {
    if (!render_block_ || !resources_allocated_ || nframes == 0u ||
        nframes > pull_ctx_.max_frames) {
      return;
    }
    std::memcpy(pull_ctx_.in_l.data(), left, nframes * sizeof(float));
    std::memcpy(pull_ctx_.in_r.data(), right, nframes * sizeof(float));
    pull_ctx_.cur_frames = nframes;

    auto* abl = reinterpret_cast<AudioBufferList*>(out_abl_raw_.data());
    abl->mNumberBuffers = 2;
    abl->mBuffers[0].mNumberChannels = 1;
    abl->mBuffers[0].mDataByteSize = nframes * sizeof(float);
    abl->mBuffers[0].mData = left;
    abl->mBuffers[1].mNumberChannels = 1;
    abl->mBuffers[1].mDataByteSize = nframes * sizeof(float);
    abl->mBuffers[1].mData = right;

    AudioUnitRenderActionFlags flags = 0;
    AudioTimeStamp ts{};
    ts.mSampleTime = static_cast<Float64>(sample_pos_);
    ts.mFlags = kAudioTimeStampSampleTimeValid;

    const AUAudioUnitStatus st =
        render_block_(&flags, &ts, nframes, 0, abl, pull_block_);
    sample_pos_ += nframes;

    if (st != noErr) {
      std::memcpy(left, pull_ctx_.in_l.data(), nframes * sizeof(float));
      std::memcpy(right, pull_ctx_.in_r.data(), nframes * sizeof(float));
    } else {
      for (uint32_t i = 0; i < nframes; ++i) {
        if (!std::isfinite(left[i])) left[i] = 0.0f;
        if (!std::isfinite(right[i])) right[i] = 0.0f;
      }
    }
  }

  uint32_t latency_samples() const noexcept override {
    if (!au_) return 0u;
    const double lat_s = std::max(0.0, au_.latency);
    return static_cast<uint32_t>(std::llround(lat_s * sample_rate_));
  }

  std::vector<ExternalParamInfo> list_parameters() const override {
    std::vector<ExternalParamInfo> out;
    out.reserve(param_entries_.size());
    for (const auto& pe : param_entries_) {
      ExternalParamInfo pi{};
      pi.param_id = pe.id;
      const char* disp = [pe.param.displayName UTF8String];
      pi.name = disp ? disp : "Param";
      const char* un = pe.param.unitName ? [pe.param.unitName UTF8String] : "";
      pi.unit = un ? un : "";
      const double lo = pe.param.minValue;
      const double hi = pe.param.maxValue;
      const double span = (hi > lo) ? (hi - lo) : 1.0;
      pi.default_norm = std::clamp((pe.param.value - lo) / span, 0.0, 1.0);
      out.push_back(std::move(pi));
    }
    return out;
  }

  double get_param_norm(uint32_t param_id) const override {
    for (const auto& pe : param_entries_) {
      if (pe.id == param_id) {
        const double lo = pe.param.minValue;
        const double hi = pe.param.maxValue;
        const double span = (hi > lo) ? (hi - lo) : 1.0;
        return std::clamp((pe.param.value - lo) / span, 0.0, 1.0);
      }
    }
    return 0.0;
  }

  void set_param_norm_rt(uint32_t param_id, double norm) noexcept override {
    const double cl = std::clamp(norm, 0.0, 1.0);
    for (const auto& pe : param_entries_) {
      if (pe.id == param_id) {
        const AUValue v = static_cast<AUValue>(pe.min_val + cl * (pe.max_val - pe.min_val));
        if (schedule_param_block_) {
          schedule_param_block_(AUEventSampleTimeImmediate, 0, pe.address, v);
        } else if (pe.param) {
          [pe.param setValue:v];
        }
        return;
      }
    }
  }

  std::string format_param_value(uint32_t param_id, double norm) const override {
    for (const auto& pe : param_entries_) {
      if (pe.id == param_id) {
        const double lo = pe.param.minValue;
        const double hi = pe.param.maxValue;
        const AUValue v = static_cast<AUValue>(lo + std::clamp(norm, 0.0, 1.0) * (hi - lo));
        NSString* s = [pe.param stringFromValue:&v];
        const char* u = pe.param.unitName ? [pe.param.unitName UTF8String] : "";
        if (s) {
          const char* sv = [s UTF8String];
          if (sv && *sv) {
            return (u && *u) ? (std::string(sv) + " " + u) : std::string(sv);
          }
        }
        char buf[32]{};
        std::snprintf(buf, sizeof(buf), "%.2f", static_cast<double>(v));
        return buf;
      }
    }
    return {};
  }

  std::string save_state_base64() const override {
    if (!au_) return {};
    NSDictionary<NSString*, id>* st = au_.fullState;
    if (!st) return {};
    NSError* err = nil;
    NSData* data = [NSPropertyListSerialization dataWithPropertyList:st
                                                              format:NSPropertyListBinaryFormat_v1_0
                                                             options:0
                                                               error:&err];
    if (!data || data.length == 0) return {};
    return base64_encode(static_cast<const uint8_t*>(data.bytes), static_cast<size_t>(data.length));
  }

  bool restore_state_base64(const std::string& b64) override {
    if (!au_ || b64.empty()) return false;
    std::vector<uint8_t> raw;
    if (!base64_decode(b64, raw) || raw.empty()) return false;
    NSData* data = [NSData dataWithBytes:raw.data() length:raw.size()];
    NSError* err = nil;
    id plist = [NSPropertyListSerialization propertyListWithData:data
                                                         options:NSPropertyListImmutable
                                                          format:nil
                                                           error:&err];
    if (!plist || ![plist isKindOfClass:[NSDictionary class]]) return false;
    NSDictionary<NSString*, id>* dict = static_cast<NSDictionary<NSString*, id>*>(plist);
    au_.fullState = dict;
    // Refresh AUParameter refs in case AUAudioUnit rebuilt parameterTree after state load
    if (au_.parameterTree) {
      NSArray<AUParameter*>* all = au_.parameterTree.allParameters;
      uint32_t fallback_idx = 0;
      std::vector<ParamItem> refreshed;
      for (AUParameter* p in all) {
        if ((p.flags & kAudioUnitParameterFlag_IsWritable) == 0) continue;
        uint32_t pid = (p.address < 0x80000000ULL) ? static_cast<uint32_t>(p.address)
                                                   : (0x80000000u + fallback_idx++);
        refreshed.push_back(
            {pid, p.address, static_cast<double>(p.minValue), static_cast<double>(p.maxValue), p});
      }
      param_entries_ = std::move(refreshed);
    }
    return true;
  }

  bool consume_dirty_flag() noexcept override {
    return dirty_flag_.exchange(false, std::memory_order_acq_rel);
  }

  bool consume_latency_changed() noexcept override { return false; }

  bool consume_last_touched_param(uint32_t& out_id, std::string& out_name) override {
    if (!has_last_touched_.exchange(false, std::memory_order_acq_rel)) return false;
    const AUParameterAddress addr = last_touched_addr_.load(std::memory_order_acquire);
    for (const auto& pe : param_entries_) {
      if (pe.param.address == addr) {
        out_id = pe.id;
        const char* disp = [pe.param.displayName UTF8String];
        out_name = disp ? disp : "Param";
        return true;
      }
    }
    return false;
  }

  void* native_au_audio_unit() override { return (__bridge void*)au_; }

 private:
  struct ParamItem {
    uint32_t id = 0;
    AUParameterAddress address = 0;
    double min_val = 0.0;
    double max_val = 1.0;
    AUParameter* param = nil;
  };

  AUAudioUnit* au_ = nil;
  std::string uid_;
  std::string name_;
  std::string vendor_;
  double sample_rate_ = 48000.0;
  uint64_t sample_pos_ = 0;
  bool resources_allocated_ = false;
  AURenderBlock render_block_ = nil;
  AUScheduleParameterBlock schedule_param_block_ = nil;
  AURenderPullInputBlock pull_block_ = nil;
  AuPullCtx pull_ctx_{};
  std::vector<uint8_t> out_abl_raw_;
  std::vector<ParamItem> param_entries_;
  AUParameterObserverToken observer_token_ = nullptr;
  std::atomic<bool> dirty_flag_{false};
  std::atomic<bool> has_last_touched_{false};
  std::atomic<AUParameterAddress> last_touched_addr_{0};
};

}  // namespace

std::unique_ptr<ExternalPluginBackend> create_macos_au_backend(const std::string& uid,
                                                               std::string& out_error) {
  AudioComponentDescription desc{};
  if (!parse_au_uid(uid, desc)) {
    out_error = "Invalid Audio Unit UID format";
    return nullptr;
  }
  AudioComponent comp = AudioComponentFindNext(nullptr, &desc);
  if (!comp) {
    out_error = "Audio Unit component not found";
    return nullptr;
  }
  CFStringRef cf_name = nullptr;
  std::string full_name;
  if (AudioComponentCopyName(comp, &cf_name) == noErr && cf_name) {
    const char* s = [(__bridge NSString*)cf_name UTF8String];
    if (s) full_name = s;
    CFRelease(cf_name);
  }
  std::string vendor = "Apple";
  std::string name = full_name;
  const size_t sep = full_name.find(": ");
  if (sep != std::string::npos) {
    vendor = full_name.substr(0, sep);
    name = full_name.substr(sep + 2);
  }
  if (is_self_plugin(name, uid, uid)) {
    out_error = "Self-hosting excluded";
    return nullptr;
  }

  NSError* err = nil;
  AUAudioUnit* au = [[AUAudioUnit alloc] initWithComponentDescription:desc options:0 error:&err];
  if (!au) {
    const char* msg = err ? [[err localizedDescription] UTF8String] : nullptr;
    out_error = msg ? msg : "Failed to instantiate Audio Unit";
    return nullptr;
  }
  return std::make_unique<AuBackend>(au, uid, name, vendor);
}

}  // namespace rt_amp::extfx
