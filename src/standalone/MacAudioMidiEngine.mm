#include "standalone/MacAudioMidiEngine.h"

#include "assets/UserAssetLibrary.h"
#include "midi/MidiMapManager.h"
#include "plugin/rt_amp_plugin.h"

#import <AudioToolbox/AudioToolbox.h>
#import <CoreAudio/CoreAudio.h>
#import <CoreFoundation/CoreFoundation.h>
#import <CoreMIDI/CoreMIDI.h>
#import <Foundation/Foundation.h>
#import <dispatch/dispatch.h>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace rt_amp::standalone {
namespace {

constexpr AudioObjectPropertyElement kAudioMainElement = 0u;

std::string cfstring_to_utf8(CFStringRef s) {
  if (!s) return {};
  const char* cstr = CFStringGetCStringPtr(s, kCFStringEncodingUTF8);
  if (cstr) return std::string(cstr);
  CFIndex len = CFStringGetLength(s);
  CFIndex max_sz = CFStringGetMaximumSizeForEncoding(len, kCFStringEncodingUTF8) + 1;
  std::string out(static_cast<size_t>(max_sz), '\0');
  if (CFStringGetCString(s, out.data(), max_sz, kCFStringEncodingUTF8)) {
    out.resize(std::strlen(out.c_str()));
    return out;
  }
  return {};
}

std::string audio_device_string_prop(AudioObjectID dev, AudioObjectPropertySelector sel) {
  AudioObjectPropertyAddress addr{sel, kAudioObjectPropertyScopeGlobal,
                                  kAudioMainElement};
  CFStringRef str = nullptr;
  UInt32 sz = sizeof(str);
  if (AudioObjectGetPropertyData(dev, &addr, 0, nullptr, &sz, &str) != noErr || !str) {
    return {};
  }
  std::string out = cfstring_to_utf8(str);
  CFRelease(str);
  return out;
}

uint32_t audio_device_channel_count(AudioObjectID dev, AudioObjectPropertyScope scope) {
  AudioObjectPropertyAddress addr{kAudioDevicePropertyStreamConfiguration, scope,
                                  kAudioMainElement};
  UInt32 sz = 0;
  if (AudioObjectGetPropertyDataSize(dev, &addr, 0, nullptr, &sz) != noErr || sz == 0) {
    return 0;
  }
  std::vector<uint8_t> buf(sz);
  auto* abl = reinterpret_cast<AudioBufferList*>(buf.data());
  if (AudioObjectGetPropertyData(dev, &addr, 0, nullptr, &sz, abl) != noErr) {
    return 0;
  }
  uint32_t total = 0;
  for (UInt32 i = 0; i < abl->mNumberBuffers; ++i) {
    total += abl->mBuffers[i].mNumberChannels;
  }
  return total;
}

std::vector<int> audio_device_sample_rates(AudioObjectID dev) {
  static constexpr int kPreferredRates[] = {44100, 48000, 88200, 96000};
  AudioObjectPropertyAddress addr{kAudioDevicePropertyAvailableNominalSampleRates,
                                  kAudioObjectPropertyScopeGlobal,
                                  kAudioMainElement};
  UInt32 sz = 0;
  std::vector<AudioValueRange> ranges;
  if (AudioObjectGetPropertyDataSize(dev, &addr, 0, nullptr, &sz) == noErr && sz > 0) {
    ranges.resize(sz / sizeof(AudioValueRange));
    if (AudioObjectGetPropertyData(dev, &addr, 0, nullptr, &sz, ranges.data()) != noErr) {
      ranges.clear();
    }
  }
  std::vector<int> rates;
  for (int r : kPreferredRates) {
    bool supported = ranges.empty();
    for (const auto& rg : ranges) {
      if (static_cast<double>(r) >= rg.mMinimum - 1.0 &&
          static_cast<double>(r) <= rg.mMaximum + 1.0) {
        supported = true;
        break;
      }
    }
    if (supported) rates.push_back(r);
  }
  if (rates.empty()) {
    rates = {44100, 48000};
  }
  return rates;
}

AudioObjectID default_system_device(AudioObjectPropertySelector sel) {
  AudioObjectPropertyAddress addr{sel, kAudioObjectPropertyScopeGlobal,
                                  kAudioMainElement};
  AudioObjectID dev = kAudioObjectUnknown;
  UInt32 sz = sizeof(dev);
  if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &addr, 0, nullptr, &sz, &dev) != noErr) {
    return kAudioObjectUnknown;
  }
  return dev;
}

bool set_device_sample_rate(AudioObjectID dev, int sr) {
  if (dev == kAudioObjectUnknown) return false;
  AudioObjectPropertyAddress addr{kAudioDevicePropertyNominalSampleRate,
                                  kAudioObjectPropertyScopeGlobal,
                                  kAudioMainElement};
  Float64 rate = static_cast<Float64>(sr);
  return AudioObjectSetPropertyData(dev, &addr, 0, nullptr, sizeof(rate), &rate) == noErr;
}

int get_device_sample_rate(AudioObjectID dev) {
  if (dev == kAudioObjectUnknown) return 48000;
  AudioObjectPropertyAddress addr{kAudioDevicePropertyNominalSampleRate,
                                  kAudioObjectPropertyScopeGlobal,
                                  kAudioMainElement};
  Float64 rate = 48000.0;
  UInt32 sz = sizeof(rate);
  if (AudioObjectGetPropertyData(dev, &addr, 0, nullptr, &sz, &rate) == noErr && rate > 8000.0) {
    return static_cast<int>(std::lround(rate));
  }
  return 48000;
}

int get_device_buffer_size(AudioObjectID dev) {
  if (dev == kAudioObjectUnknown) return 64;
  AudioObjectPropertyAddress addr{kAudioDevicePropertyBufferFrameSize,
                                  kAudioObjectPropertyScopeGlobal,
                                  kAudioMainElement};
  UInt32 val = 0;
  UInt32 sz = sizeof(val);
  if (AudioObjectGetPropertyData(dev, &addr, 0, nullptr, &sz, &val) == noErr && val >= 16u &&
      val <= 4096u) {
    return static_cast<int>(val);
  }
  return 64;
}

bool set_device_buffer_size(AudioObjectID dev, int frames) {
  if (dev == kAudioObjectUnknown) return false;
  AudioObjectPropertyAddress addr{kAudioDevicePropertyBufferFrameSize,
                                  kAudioObjectPropertyScopeGlobal,
                                  kAudioMainElement};
  UInt32 val = static_cast<UInt32>(std::clamp(frames, 16, 2048));
  return AudioObjectSetPropertyData(dev, &addr, 0, nullptr, sizeof(val), &val) == noErr;
}

std::vector<int> audio_device_buffer_sizes(AudioObjectID dev) {
  static constexpr int kCandidates[] = {16, 32, 64, 128, 256, 512};
  if (dev == kAudioObjectUnknown) {
    return {16, 32, 64, 128, 256, 512};
  }
  AudioObjectPropertyAddress addr{kAudioDevicePropertyBufferFrameSizeRange,
                                  kAudioObjectPropertyScopeGlobal,
                                  kAudioMainElement};
  AudioValueRange range{0.0, 0.0};
  UInt32 sz = sizeof(range);
  if (AudioObjectGetPropertyData(dev, &addr, 0, nullptr, &sz, &range) == noErr &&
      range.mMaximum >= 16.0) {
    std::vector<int> out;
    for (int bs : kCandidates) {
      if (static_cast<double>(bs) >= range.mMinimum - 0.5 &&
          static_cast<double>(bs) <= range.mMaximum + 0.5) {
        out.push_back(bs);
      }
    }
    if (!out.empty()) return out;
  }
  return {16, 32, 64, 128, 256, 512};
}

int compute_recommended_buffer_size(const std::vector<int>& sizes) {
  const unsigned cores = std::thread::hardware_concurrency();
#if defined(__arm64__) || defined(__aarch64__)
  const int target = (cores >= 8u) ? 64 : 128;
#else
  const int target = (cores >= 12u) ? 64 : 128;
#endif
  for (int bs : sizes) {
    if (bs >= target) return bs;
  }
  return sizes.empty() ? target : sizes.back();
}

constexpr const char* kInputMutedUid = "__none__";

std::string ascii_lower_str(std::string s) {
  for (char& c : s) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  }
  return s;
}

UInt32 audio_device_transport_type(AudioObjectID dev) {
  if (dev == kAudioObjectUnknown) return 0u;
  AudioObjectPropertyAddress addr{kAudioDevicePropertyTransportType,
                                  kAudioObjectPropertyScopeGlobal,
                                  kAudioMainElement};
  UInt32 transport = 0u;
  UInt32 sz = sizeof(transport);
  if (AudioObjectGetPropertyData(dev, &addr, 0, nullptr, &sz, &transport) != noErr) {
    return 0u;
  }
  return transport;
}

UInt32 audio_device_data_source(AudioObjectID dev, AudioObjectPropertyScope scope) {
  if (dev == kAudioObjectUnknown) return 0u;
  AudioObjectPropertyAddress addr{kAudioDevicePropertyDataSource, scope, kAudioMainElement};
  UInt32 src = 0u;
  UInt32 sz = sizeof(src);
  if (AudioObjectGetPropertyData(dev, &addr, 0, nullptr, &sz, &src) != noErr) {
    return 0u;
  }
  return src;
}

bool is_builtin_audio_device(AudioObjectID dev, const std::string& name) {
  const UInt32 transport = audio_device_transport_type(dev);
  if (transport == kAudioDeviceTransportTypeBuiltIn) return true;
  if (transport != 0u) return false;
  const std::string lo = ascii_lower_str(name);
  return lo.find("macbook") != std::string::npos || lo.find("built-in") != std::string::npos ||
         lo.find("imac") != std::string::npos || lo.find("mac mini") != std::string::npos ||
         lo.find("mac studio") != std::string::npos;
}

bool is_builtin_mic_device(AudioObjectID dev, const std::string& name) {
  if (!is_builtin_audio_device(dev, name)) return false;
  const std::string lo = ascii_lower_str(name);
  if (lo.find("line in") != std::string::npos) return false;
  return true;
}

bool is_builtin_speakers_device(AudioObjectID dev, const std::string& name) {
  if (!is_builtin_audio_device(dev, name)) return false;
  const UInt32 ds = audio_device_data_source(dev, kAudioDevicePropertyScopeOutput);
  if (ds == 'hdpn' || ds == 'line' || ds == 'spdf') return false;
  if (ds == 'ispk') return true;
  const std::string lo = ascii_lower_str(name);
  if (lo.find("headphone") != std::string::npos || lo.find("airpods") != std::string::npos ||
      lo.find("earpods") != std::string::npos) {
    return false;
  }
  return lo.find("speaker") != std::string::npos || lo.find("macbook") != std::string::npos ||
         lo.find("imac") != std::string::npos || lo.find("built-in") != std::string::npos;
}

bool is_external_audio_interface(AudioObjectID dev, const std::string& name) {
  if (is_builtin_audio_device(dev, name)) return false;
  const UInt32 transport = audio_device_transport_type(dev);
  if (transport == kAudioDeviceTransportTypeVirtual ||
      transport == kAudioDeviceTransportTypeAirPlay ||
      transport == 'ccap' || transport == 'ccwd' || transport == 'ccwl' ||
      transport == kAudioDeviceTransportTypeBluetooth ||
      transport == kAudioDeviceTransportTypeBluetoothLE) {
    return false;
  }
  const std::string lo = ascii_lower_str(name);
  static constexpr const char* kVirtualHints[] = {
      "iphone", "ipad", "blackhole", "soundflower", "loopback",
      "zoom",   "teams", "virtual",    "airpods",     "continuity"};
  for (const char* hint : kVirtualHints) {
    if (lo.find(hint) != std::string::npos) return false;
  }
  return true;
}

std::string midi_endpoint_name(MIDIEndpointRef ep) {
  if (!ep) return {};
  CFStringRef str = nullptr;
  if (MIDIObjectGetStringProperty(ep, kMIDIPropertyDisplayName, &str) == noErr && str) {
    std::string out = cfstring_to_utf8(str);
    CFRelease(str);
    if (!out.empty()) return out;
  }
  if (MIDIObjectGetStringProperty(ep, kMIDIPropertyName, &str) == noErr && str) {
    std::string out = cfstring_to_utf8(str);
    CFRelease(str);
    return out;
  }
  return {};
}

uint32_t CLAP_ABI empty_events_size(const clap_input_events_t*) { return 0; }
const clap_event_header_t* CLAP_ABI empty_events_get(const clap_input_events_t*, uint32_t) {
  return nullptr;
}
bool CLAP_ABI sink_try_push(const clap_output_events_t*, const clap_event_header_t*) {
  return true;
}

const clap_input_events_t kEmptyInEvents = {nullptr, &empty_events_size, &empty_events_get};
const clap_output_events_t kSinkOutEvents = {nullptr, &sink_try_push};

struct AudioDeviceInfo {
  AudioObjectID id = kAudioObjectUnknown;
  std::string name;
  std::string uid;
  uint32_t in_channels = 0;
  uint32_t out_channels = 0;
  bool is_builtin_mic = false;
  bool is_builtin_speakers = false;
  bool is_external_interface = false;
};

struct MidiSourceInfo {
  MIDIEndpointRef endpoint = 0;
  std::string name;
  bool enabled = false;
  uint64_t last_activity_ms = 0;
};

}  // namespace

struct MacAudioMidiEngine::Impl {
  static constexpr size_t kMaxBlockFrames = 4096;
  static constexpr size_t kCrossRingCap = 16384;

  explicit Impl(const clap_plugin_t* plugin) : plugin_(plugin) {}
  ~Impl() {
    if (alive_token_) alive_token_->store(false, std::memory_order_release);
  }

  std::filesystem::path config_path() const {
    return assets::UserAssetLibrary::default_assets_root() / "standalone_audio.json";
  }

  void load_config() {
    std::error_code ec;
    const auto p = config_path();
    if (!std::filesystem::exists(p, ec)) {
      audio_setup_completed_ = false;
      return;
    }
    std::ifstream ifs(p, std::ios::binary);
    if (!ifs) return;
    const auto j = nlohmann::json::parse(ifs, nullptr, false);
    if (!j.is_object()) return;
    saved_input_uid_ = j.value("input_uid", std::string());
    saved_output_uid_ = j.value("output_uid", std::string());
    active_input_channel_ = std::max(0, j.value("input_channel", 0));
    active_sample_rate_ = j.value("sample_rate", 48000);
    preferred_buffer_size_ = std::clamp(j.value("buffer_size", 64), 16, 512);
    active_buffer_size_ = preferred_buffer_size_;
    last_preset_id_ = j.value("last_preset_id", std::string());
    audio_setup_completed_ =
        j.contains("audio_setup_completed") ? j.value("audio_setup_completed", true) : true;
    if (j.contains("enabled_midi_names") && j["enabled_midi_names"].is_array()) {
      has_saved_midi_prefs_ = true;
      saved_enabled_midi_.clear();
      for (const auto& item : j["enabled_midi_names"]) {
        if (item.is_string()) saved_enabled_midi_.push_back(item.get<std::string>());
      }
    }
  }

  void save_config() const {
    nlohmann::json midi_arr = nlohmann::json::array();
    for (const auto& m : midi_sources_) {
      if (m.enabled) midi_arr.push_back(m.name);
    }
    const std::string in_uid =
        (active_in_idx_ >= 0 && static_cast<size_t>(active_in_idx_) < input_devices_.size())
            ? input_devices_[static_cast<size_t>(active_in_idx_)].uid
            : saved_input_uid_;
    const std::string out_uid =
        (active_out_idx_ >= 0 && static_cast<size_t>(active_out_idx_) < output_devices_.size())
            ? output_devices_[static_cast<size_t>(active_out_idx_)].uid
            : saved_output_uid_;
    const nlohmann::json j = {
        {"version", 1},
        {"input_uid", in_uid},
        {"output_uid", out_uid},
        {"input_channel", active_input_channel_},
        {"sample_rate", active_sample_rate_},
        {"buffer_size", preferred_buffer_size_},
        {"audio_setup_completed", audio_setup_completed_},
        {"enabled_midi_names", std::move(midi_arr)},
        {"last_preset_id", last_preset_id_},
    };
    std::error_code ec;
    const auto p = config_path();
    std::filesystem::create_directories(p.parent_path(), ec);
    auto tmp = p;
    tmp += ".tmp";
    {
      std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
      if (!ofs) return;
      ofs << j.dump(2) << '\n';
    }
    std::filesystem::rename(tmp, p, ec);
  }

  void enumerate_audio_devices_locked() {
    input_devices_.clear();
    output_devices_.clear();

    AudioObjectPropertyAddress addr{kAudioHardwarePropertyDevices,
                                    kAudioObjectPropertyScopeGlobal,
                                    kAudioMainElement};
    UInt32 sz = 0;
    if (AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &addr, 0, nullptr, &sz) != noErr ||
        sz == 0) {
      return;
    }
    std::vector<AudioObjectID> ids(sz / sizeof(AudioObjectID));
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &addr, 0, nullptr, &sz, ids.data()) !=
        noErr) {
      return;
    }

    for (AudioObjectID id : ids) {
      const uint32_t in_ch = audio_device_channel_count(id, kAudioDevicePropertyScopeInput);
      const uint32_t out_ch = audio_device_channel_count(id, kAudioDevicePropertyScopeOutput);
      if (in_ch == 0 && out_ch == 0) continue;
      AudioDeviceInfo info;
      info.id = id;
      info.name = audio_device_string_prop(id, kAudioObjectPropertyName);
      info.uid = audio_device_string_prop(id, kAudioDevicePropertyDeviceUID);
      info.in_channels = in_ch;
      info.out_channels = out_ch;
      if (info.name.empty()) info.name = "Audio Device";
      info.is_builtin_mic = (in_ch > 0) && is_builtin_mic_device(id, info.name);
      info.is_builtin_speakers = (out_ch > 0) && is_builtin_speakers_device(id, info.name);
      info.is_external_interface = is_external_audio_interface(id, info.name);
      if (in_ch > 0) input_devices_.push_back(info);
      if (out_ch > 0) output_devices_.push_back(info);
    }

    auto pick_device = [](const std::vector<AudioDeviceInfo>& list, const std::string& want_uid,
                          AudioObjectID fallback_id) -> int {
      if (!want_uid.empty()) {
        for (size_t i = 0; i < list.size(); ++i) {
          if (list[i].uid == want_uid) return static_cast<int>(i);
        }
      }
      for (size_t i = 0; i < list.size(); ++i) {
        if (list[i].id == fallback_id) return static_cast<int>(i);
      }
      return list.empty() ? -1 : 0;
    };

    const AudioObjectID def_out = default_system_device(kAudioHardwarePropertyDefaultOutputDevice);
    const AudioObjectID def_in = default_system_device(kAudioHardwarePropertyDefaultInputDevice);

    if (!audio_setup_completed_) {
      // First launch: ALWAYS start with input muted to prevent acoustic/mic feedback loops,
      // while picking the best output (preferring an external interface if connected).
      int ext_out = -1;
      for (size_t i = 0; i < output_devices_.size(); ++i) {
        if (output_devices_[i].is_external_interface) {
          ext_out = static_cast<int>(i);
          break;
        }
      }
      active_out_idx_ =
          (ext_out >= 0) ? ext_out : pick_device(output_devices_, saved_output_uid_, def_out);
      active_in_idx_ = -1;
      saved_input_uid_ = kInputMutedUid;
      auto_muted_feedback_ = false;
    } else {
      active_out_idx_ = pick_device(output_devices_, saved_output_uid_, def_out);
      if (saved_input_uid_ == kInputMutedUid) {
        active_in_idx_ = -1;
        auto_muted_feedback_ = false;
      } else {
        const int cand_in = pick_device(input_devices_, saved_input_uid_, def_in);
        bool saved_in_found = false;
        if (!saved_input_uid_.empty()) {
          for (const auto& d : input_devices_) {
            if (d.uid == saved_input_uid_) {
              saved_in_found = true;
              break;
            }
          }
        }
        const bool in_is_builtin =
            (cand_in >= 0 && static_cast<size_t>(cand_in) < input_devices_.size() &&
             input_devices_[static_cast<size_t>(cand_in)].is_builtin_mic);
        const bool out_is_speakers =
            (active_out_idx_ >= 0 && static_cast<size_t>(active_out_idx_) < output_devices_.size() &&
             output_devices_[static_cast<size_t>(active_out_idx_)].is_builtin_speakers);
        if (!saved_in_found && in_is_builtin && out_is_speakers) {
          // Saved external interface was disconnected; auto-mute built-in mic to prevent laptop feedback
          // without overwriting saved_input_uid_ so reconnecting the interface restores it automatically.
          active_in_idx_ = -1;
          auto_muted_feedback_ = true;
        } else {
          active_in_idx_ = cand_in;
          auto_muted_feedback_ = false;
        }
      }
    }

    rebuild_channel_and_rate_options_locked();
  }

  void rebuild_channel_and_rate_options_locked() {
    input_channel_labels_.clear();
    uint32_t in_ch = 1;
    if (active_in_idx_ >= 0 && static_cast<size_t>(active_in_idx_) < input_devices_.size()) {
      in_ch = std::max<uint32_t>(1u, input_devices_[static_cast<size_t>(active_in_idx_)].in_channels);
    }
    input_channel_labels_.push_back("Input 1 (Inst · Mono)");
    if (in_ch >= 2) {
      input_channel_labels_.push_back("Input 2 (Mono)");
      input_channel_labels_.push_back("Input 1-2 (Stereo)");
    }
    const uint32_t extra = std::min<uint32_t>(in_ch, 8u);
    for (uint32_t c = 3; c <= extra; ++c) {
      input_channel_labels_.push_back("Input " + std::to_string(c) + " (Mono)");
    }
    active_input_channel_ =
        std::clamp(active_input_channel_, 0, static_cast<int>(input_channel_labels_.size()) - 1);

    AudioObjectID rate_dev = kAudioObjectUnknown;
    if (active_out_idx_ >= 0 && static_cast<size_t>(active_out_idx_) < output_devices_.size()) {
      rate_dev = output_devices_[static_cast<size_t>(active_out_idx_)].id;
    } else if (active_in_idx_ >= 0 && static_cast<size_t>(active_in_idx_) < input_devices_.size()) {
      rate_dev = input_devices_[static_cast<size_t>(active_in_idx_)].id;
    }
    sample_rates_ = audio_device_sample_rates(rate_dev);
    if (std::find(sample_rates_.begin(), sample_rates_.end(), active_sample_rate_) ==
        sample_rates_.end()) {
      const int cur = get_device_sample_rate(rate_dev);
      if (std::find(sample_rates_.begin(), sample_rates_.end(), cur) != sample_rates_.end()) {
        active_sample_rate_ = cur;
      } else {
        active_sample_rate_ = sample_rates_.front();
      }
    }
    buffer_sizes_ = audio_device_buffer_sizes(rate_dev);
    recommended_buffer_size_ = compute_recommended_buffer_size(buffer_sizes_);
    if (std::find(buffer_sizes_.begin(), buffer_sizes_.end(), preferred_buffer_size_) ==
        buffer_sizes_.end()) {
      preferred_buffer_size_ = recommended_buffer_size_;
    }
    if (std::find(buffer_sizes_.begin(), buffer_sizes_.end(), active_buffer_size_) ==
        buffer_sizes_.end()) {
      active_buffer_size_ = preferred_buffer_size_;
    }
  }

  void ensure_midi_client_locked() {
    if (midi_client_ && midi_port_) return;
    OSStatus st = MIDIClientCreateWithBlock(CFSTR("NamStage"), &midi_client_,
                                            ^(const MIDINotification* msg) {
                                              if (!msg) return;
                                              if (msg->messageID == kMIDIMsgSetupChanged ||
                                                  msg->messageID == kMIDIMsgObjectAdded ||
                                                  msg->messageID == kMIDIMsgObjectRemoved) {
                                                dispatch_async(dispatch_get_main_queue(), ^{
                                                  refresh_midi_only();
                                                });
                                              }
                                            });
    if (st != noErr) return;

    MIDIInputPortCreate(midi_client_, CFSTR("NamStage MIDI In"), &Impl::midi_read_proc, this,
                        &midi_port_);
  }

  static void midi_read_proc(const MIDIPacketList* pktlist, void* readProcRefCon,
                             void* srcConnRefCon) {
    auto* self = static_cast<Impl*>(readProcRefCon);
    if (!self || !pktlist || !self->plugin_) return;
    const uintptr_t src_idx = reinterpret_cast<uintptr_t>(srcConnRefCon);
    const uint64_t now_ms = midi::monotonic_ms_now();
    if (src_idx < kMaxMidiTrack) {
      self->midi_activity_ms_[src_idx].store(now_ms, std::memory_order_relaxed);
    }

    const MIDIPacket* pkt = &pktlist->packet[0];
    bool pushed = false;
    for (UInt32 p = 0; p < pktlist->numPackets; ++p) {
      uint8_t running_status = 0;
      UInt16 i = 0;
      while (i < pkt->length) {
        const uint8_t b = pkt->data[i];
        if (b >= 0xF8u) {
          ++i;
          continue;
        }
        if (b == 0xF0u) {
          while (i < pkt->length && pkt->data[i] != 0xF7u) ++i;
          if (i < pkt->length) ++i;
          running_status = 0;
          continue;
        }
        if (b >= 0x80u) {
          running_status = b;
          ++i;
        }
        if (running_status == 0) {
          ++i;
          continue;
        }
        const uint8_t hi = running_status & 0xF0u;
        if (hi == 0xC0u || hi == 0xD0u) {
          if (i < pkt->length) {
            push_external_midi_message(self->plugin_, running_status, pkt->data[i], 0);
            pushed = true;
            ++i;
          } else {
            break;
          }
        } else if (hi >= 0x80u && hi <= 0xE0u) {
          if (i + 1u < pkt->length) {
            push_external_midi_message(self->plugin_, running_status, pkt->data[i],
                                       pkt->data[i + 1u]);
            pushed = true;
            i += 2u;
          } else {
            break;
          }
        } else {
          ++i;
        }
      }
      pkt = MIDIPacketNext(pkt);
    }

    if (pushed && !self->midi_drain_pending_.exchange(true, std::memory_order_acq_rel)) {
      const clap_plugin_t* plug = self->plugin_;
      Impl* impl_ptr = self;
      dispatch_async(dispatch_get_main_queue(), ^{
        impl_ptr->midi_drain_pending_.store(false, std::memory_order_release);
        drain_external_midi_on_main_thread(plug);
      });
    }
  }

  void refresh_midi_only() {
    std::lock_guard<std::mutex> lk(mutex_);
    enumerate_midi_sources_locked();
  }

  void enumerate_midi_sources_locked() {
    ensure_midi_client_locked();
    if (midi_port_) {
      for (const auto& s : midi_sources_) {
        if (s.enabled && s.endpoint) {
          MIDIPortDisconnectSource(midi_port_, s.endpoint);
        }
      }
    }
    midi_sources_.clear();

    const ItemCount n = MIDIGetNumberOfSources();
    for (ItemCount i = 0; i < n; ++i) {
      MIDIEndpointRef ep = MIDIGetSource(i);
      if (!ep) continue;
      MidiSourceInfo info;
      info.endpoint = ep;
      info.name = midi_endpoint_name(ep);
      if (info.name.empty()) info.name = "MIDI Device " + std::to_string(i + 1);
      if (has_saved_midi_prefs_) {
        info.enabled =
            std::find(saved_enabled_midi_.begin(), saved_enabled_midi_.end(), info.name) !=
            saved_enabled_midi_.end();
      } else {
        // First launch: enable hardware keyboards/controllers, leave virtual IAC off.
        info.enabled = (info.name.find("IAC") == std::string::npos);
      }
      if (info.enabled && midi_port_) {
        MIDIPortConnectSource(midi_port_, ep,
                              reinterpret_cast<void*>(static_cast<uintptr_t>(midi_sources_.size())));
      }
      midi_sources_.push_back(std::move(info));
    }
  }

  static OSStatus on_hw_prop_changed(AudioObjectID,
                                     UInt32,
                                     const AudioObjectPropertyAddress*,
                                     void* client_data) {
    auto* self = static_cast<Impl*>(client_data);
    if (!self || !self->alive_token_ ||
        !self->alive_token_->load(std::memory_order_acquire)) {
      return noErr;
    }
    if (!self->hw_change_pending_.exchange(true, std::memory_order_acq_rel)) {
      const auto tok = self->alive_token_;
      dispatch_async(dispatch_get_main_queue(), ^{
        if (!tok->load(std::memory_order_acquire)) return;
        self->handle_hardware_prop_change();
      });
    }
    return noErr;
  }

  void handle_hardware_prop_change() {
    std::lock_guard<std::mutex> lk(mutex_);
    hw_change_pending_.store(false, std::memory_order_release);
    if (!alive_token_->load(std::memory_order_acquire) || !plugin_ ||
        out_dev_ == kAudioObjectUnknown) {
      return;
    }
    const int hw_sr = get_device_sample_rate(out_dev_);
    const int hw_buf = get_device_buffer_size(out_dev_);
    if (hw_sr != active_sample_rate_) {
      sample_rates_ = audio_device_sample_rates(out_dev_);
      start_audio_locked(false);
    } else if (hw_buf != active_buffer_size_) {
      // If another app or driver wake-up bumped buffer size larger than our preference,
      // re-assert preferred_buffer_size_ once instead of silently drifting to 512 samples!
      if (hw_buf > preferred_buffer_size_ && !buf_reasserted_for_session_) {
        buf_reasserted_for_session_ = true;
        set_device_buffer_size(out_dev_, preferred_buffer_size_);
        if (in_dev_ != kAudioObjectUnknown && in_dev_ != out_dev_) {
          set_device_buffer_size(in_dev_, preferred_buffer_size_);
        }
        const int settled = get_device_buffer_size(out_dev_);
        if (settled > 0) active_buffer_size_ = settled;
      } else if (hw_buf > 0) {
        active_buffer_size_ = hw_buf;
      }
    }
  }

  void attach_dev_listeners(AudioObjectID dev) {
    if (dev == kAudioObjectUnknown) return;
    AudioObjectPropertyAddress sr_addr{kAudioDevicePropertyNominalSampleRate,
                                       kAudioObjectPropertyScopeGlobal, kAudioMainElement};
    AudioObjectPropertyAddress buf_addr{kAudioDevicePropertyBufferFrameSize,
                                        kAudioObjectPropertyScopeGlobal, kAudioMainElement};
    AudioObjectAddPropertyListener(dev, &sr_addr, &Impl::on_hw_prop_changed, this);
    AudioObjectAddPropertyListener(dev, &buf_addr, &Impl::on_hw_prop_changed, this);
  }

  void detach_dev_listeners(AudioObjectID dev) {
    if (dev == kAudioObjectUnknown) return;
    AudioObjectPropertyAddress sr_addr{kAudioDevicePropertyNominalSampleRate,
                                       kAudioObjectPropertyScopeGlobal, kAudioMainElement};
    AudioObjectPropertyAddress buf_addr{kAudioDevicePropertyBufferFrameSize,
                                        kAudioObjectPropertyScopeGlobal, kAudioMainElement};
    AudioObjectRemovePropertyListener(dev, &sr_addr, &Impl::on_hw_prop_changed, this);
    AudioObjectRemovePropertyListener(dev, &buf_addr, &Impl::on_hw_prop_changed, this);
  }

  void detach_all_hw_listeners_locked() {
    if (listened_in_dev_ != kAudioObjectUnknown && listened_in_dev_ != listened_out_dev_) {
      detach_dev_listeners(listened_in_dev_);
    }
    if (listened_out_dev_ != kAudioObjectUnknown) {
      detach_dev_listeners(listened_out_dev_);
    }
    listened_out_dev_ = kAudioObjectUnknown;
    listened_in_dev_ = kAudioObjectUnknown;
  }

  void stop_audio_locked() {
    detach_all_hw_listeners_locked();
    if (in_dev_ != kAudioObjectUnknown && in_ioproc_) {
      AudioDeviceStop(in_dev_, in_ioproc_);
      AudioDeviceDestroyIOProcID(in_dev_, in_ioproc_);
      in_ioproc_ = nullptr;
    }
    if (out_dev_ != kAudioObjectUnknown && out_ioproc_) {
      AudioDeviceStop(out_dev_, out_ioproc_);
      AudioDeviceDestroyIOProcID(out_dev_, out_ioproc_);
      out_ioproc_ = nullptr;
    }
    in_dev_ = kAudioObjectUnknown;
    out_dev_ = kAudioObjectUnknown;
    if (plugin_ && plugin_active_) {
      plugin_->stop_processing(plugin_);
      plugin_->deactivate(plugin_);
      plugin_active_ = false;
    }
  }

  bool start_audio_locked(bool apply_hw_props = true) {
    stop_audio_locked();
    if (!plugin_) return false;

    const AudioObjectID want_out =
        (active_out_idx_ >= 0 && static_cast<size_t>(active_out_idx_) < output_devices_.size())
            ? output_devices_[static_cast<size_t>(active_out_idx_)].id
            : kAudioObjectUnknown;
    const AudioObjectID want_in =
        (active_in_idx_ >= 0 && static_cast<size_t>(active_in_idx_) < input_devices_.size())
            ? input_devices_[static_cast<size_t>(active_in_idx_)].id
            : kAudioObjectUnknown;

    if (want_out == kAudioObjectUnknown) {
      return false;
    }

    if (apply_hw_props) {
      if (want_in != kAudioObjectUnknown && want_in != want_out) {
        set_device_sample_rate(want_in, active_sample_rate_);
        set_device_buffer_size(want_in, preferred_buffer_size_);
      }
      set_device_sample_rate(want_out, active_sample_rate_);
      set_device_buffer_size(want_out, preferred_buffer_size_);
    }

    const int actual_sr = get_device_sample_rate(want_out);
    const int actual_buf = get_device_buffer_size(want_out);
    active_sample_rate_ = actual_sr;
    if (!apply_hw_props && actual_buf > 0) {
      active_buffer_size_ = actual_buf;
    } else {
      active_buffer_size_ = preferred_buffer_size_;
    }
    buf_reasserted_for_session_ = false;
    rt_actual_block_frames_.store(0u, std::memory_order_relaxed);
    rt_sr_ = static_cast<double>(actual_sr);
    rt_in_channel_mode_.store(active_input_channel_, std::memory_order_relaxed);

    if (!plugin_->activate(plugin_, rt_sr_, 16u, static_cast<uint32_t>(kMaxBlockFrames))) {
      return false;
    }
    if (!plugin_->start_processing(plugin_)) {
      plugin_->deactivate(plugin_);
      return false;
    }
    plugin_active_ = true;

    cross_w_.store(0, std::memory_order_relaxed);
    cross_r_.store(0, std::memory_order_relaxed);
    cross_ring_l_.fill(0.0f);
    cross_ring_r_.fill(0.0f);

    if (want_in == want_out) {
      // Full-duplex single-device IOProc
      out_dev_ = want_out;
      in_dev_ = kAudioObjectUnknown;
      if (AudioDeviceCreateIOProcID(out_dev_, &Impl::duplex_ioproc, this, &out_ioproc_) != noErr) {
        stop_audio_locked();
        return false;
      }
      if (apply_hw_props) {
        set_device_buffer_size(out_dev_, preferred_buffer_size_);
      }
      if (AudioDeviceStart(out_dev_, out_ioproc_) != noErr) {
        stop_audio_locked();
        return false;
      }
      if (apply_hw_props && get_device_buffer_size(out_dev_) != preferred_buffer_size_) {
        set_device_buffer_size(out_dev_, preferred_buffer_size_);
      }
      const int started_buf = get_device_buffer_size(out_dev_);
      if (started_buf > 0) active_buffer_size_ = started_buf;
      schedule_post_start_buffer_check_locked();
      listened_out_dev_ = out_dev_;
      attach_dev_listeners(out_dev_);
      return true;
    }

    // Separate output (and optional separate input)
    out_dev_ = want_out;
    has_separate_in_.store(want_in != kAudioObjectUnknown, std::memory_order_relaxed);
    if (AudioDeviceCreateIOProcID(out_dev_, &Impl::output_only_ioproc, this, &out_ioproc_) !=
        noErr) {
      stop_audio_locked();
      return false;
    }
    if (apply_hw_props) {
      set_device_buffer_size(out_dev_, preferred_buffer_size_);
    }
    if (AudioDeviceStart(out_dev_, out_ioproc_) != noErr) {
      stop_audio_locked();
      return false;
    }
    if (apply_hw_props && get_device_buffer_size(out_dev_) != preferred_buffer_size_) {
      set_device_buffer_size(out_dev_, preferred_buffer_size_);
    }
    {
      const int started_buf = get_device_buffer_size(out_dev_);
      if (started_buf > 0) active_buffer_size_ = started_buf;
    }
    listened_out_dev_ = out_dev_;
    attach_dev_listeners(out_dev_);

    if (want_in != kAudioObjectUnknown) {
      in_dev_ = want_in;
      if (AudioDeviceCreateIOProcID(in_dev_, &Impl::input_only_ioproc, this, &in_ioproc_) !=
          noErr) {
        in_dev_ = kAudioObjectUnknown;
        has_separate_in_.store(false, std::memory_order_relaxed);
      } else {
        if (apply_hw_props) {
          set_device_buffer_size(in_dev_, preferred_buffer_size_);
        }
        if (AudioDeviceStart(in_dev_, in_ioproc_) != noErr) {
          AudioDeviceDestroyIOProcID(in_dev_, in_ioproc_);
          in_ioproc_ = nullptr;
          in_dev_ = kAudioObjectUnknown;
          has_separate_in_.store(false, std::memory_order_relaxed);
        } else {
          if (apply_hw_props && get_device_buffer_size(in_dev_) != preferred_buffer_size_) {
            set_device_buffer_size(in_dev_, preferred_buffer_size_);
          }
          listened_in_dev_ = in_dev_;
          attach_dev_listeners(in_dev_);
        }
      }
    }
    schedule_post_start_buffer_check_locked();
    return true;
  }

  void schedule_post_start_buffer_check_locked() {
    const auto tok = alive_token_;
    const int want_buf = preferred_buffer_size_;
    Impl* self = this;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, static_cast<int64_t>(180 * NSEC_PER_MSEC)),
                   dispatch_get_main_queue(), ^{
                     if (!tok || !tok->load(std::memory_order_acquire)) return;
                     std::lock_guard<std::mutex> lk(self->mutex_);
                     if (!tok->load(std::memory_order_acquire) ||
                         self->out_dev_ == kAudioObjectUnknown) {
                       return;
                     }
                     const int cur = get_device_buffer_size(self->out_dev_);
                     if (cur > want_buf) {
                       set_device_buffer_size(self->out_dev_, want_buf);
                       if (self->in_dev_ != kAudioObjectUnknown && self->in_dev_ != self->out_dev_) {
                         set_device_buffer_size(self->in_dev_, want_buf);
                       }
                       const int updated = get_device_buffer_size(self->out_dev_);
                       if (updated > 0) self->active_buffer_size_ = updated;
                     }
                   });
  }

  static void extract_input_stereo(const AudioBufferList* abl, int ch_mode, float* dst_l,
                                   float* dst_r, uint32_t nframes) noexcept {
    if (!abl || abl->mNumberBuffers == 0 || nframes == 0) {
      std::memset(dst_l, 0, sizeof(float) * nframes);
      std::memset(dst_r, 0, sizeof(float) * nframes);
      return;
    }

    auto read_channel = [&](uint32_t target_ch, float* dst) {
      uint32_t ch_base = 0;
      for (UInt32 b = 0; b < abl->mNumberBuffers; ++b) {
        const AudioBuffer& buf = abl->mBuffers[b];
        const uint32_t nch = buf.mNumberChannels;
        if (target_ch >= ch_base && target_ch < (ch_base + nch) && buf.mData &&
            buf.mDataByteSize >= nframes * nch * sizeof(float)) {
          const float* src = static_cast<const float*>(buf.mData);
          const uint32_t local = target_ch - ch_base;
          if (nch == 1u) {
            std::memcpy(dst, src, sizeof(float) * nframes);
          } else {
            for (uint32_t i = 0; i < nframes; ++i) {
              dst[i] = src[i * nch + local];
            }
          }
          return true;
        }
        ch_base += nch;
      }
      return false;
    };

    if (ch_mode == 1) {
      if (!read_channel(1u, dst_l)) read_channel(0u, dst_l);
      std::memcpy(dst_r, dst_l, sizeof(float) * nframes);
    } else if (ch_mode == 2) {
      if (!read_channel(0u, dst_l)) std::memset(dst_l, 0, sizeof(float) * nframes);
      if (!read_channel(1u, dst_r)) std::memcpy(dst_r, dst_l, sizeof(float) * nframes);
    } else if (ch_mode >= 3) {
      const uint32_t target = static_cast<uint32_t>(ch_mode - 1);
      if (!read_channel(target, dst_l)) std::memset(dst_l, 0, sizeof(float) * nframes);
      std::memcpy(dst_r, dst_l, sizeof(float) * nframes);
    } else {
      if (!read_channel(0u, dst_l)) std::memset(dst_l, 0, sizeof(float) * nframes);
      std::memcpy(dst_r, dst_l, sizeof(float) * nframes);
    }
  }

  static void write_output_stereo(AudioBufferList* abl, const float* src_l, const float* src_r,
                                  uint32_t nframes) noexcept {
    if (!abl || abl->mNumberBuffers == 0 || nframes == 0) return;
    uint32_t ch_base = 0;
    for (UInt32 b = 0; b < abl->mNumberBuffers; ++b) {
      AudioBuffer& buf = abl->mBuffers[b];
      const uint32_t nch = buf.mNumberChannels;
      if (!buf.mData || buf.mDataByteSize < nframes * nch * sizeof(float)) {
        ch_base += nch;
        continue;
      }
      float* dst = static_cast<float*>(buf.mData);
      if (nch == 1u) {
        if (ch_base == 0u) {
          std::memcpy(dst, src_l, sizeof(float) * nframes);
        } else if (ch_base == 1u) {
          std::memcpy(dst, src_r, sizeof(float) * nframes);
        } else {
          std::memset(dst, 0, sizeof(float) * nframes);
        }
      } else {
        std::memset(dst, 0, sizeof(float) * nframes * nch);
        for (uint32_t i = 0; i < nframes; ++i) {
          if (ch_base == 0u) {
            dst[i * nch] = src_l[i];
            if (nch >= 2u) dst[i * nch + 1u] = src_r[i];
          } else if (ch_base == 1u) {
            dst[i * nch] = src_r[i];
          }
        }
      }
      ch_base += nch;
    }
  }

  void run_plugin_and_test_tone(const float* in_l, const float* in_r, float* out_l, float* out_r,
                                uint32_t nframes) noexcept {
    float peak = 0.0f;
    for (uint32_t i = 0; i < nframes; ++i) {
      const float a = std::max(std::abs(in_l[i]), std::abs(in_r[i]));
      if (a > peak) peak = a;
    }
    const float prev = raw_in_peak_.load(std::memory_order_relaxed);
    raw_in_peak_.store(std::max(peak, prev * 0.85f), std::memory_order_relaxed);

    const float* in_ptrs[2] = {in_l, in_r};
    float* out_ptrs[2] = {out_l, out_r};
    clap_audio_buffer_t in_buf{};
    in_buf.data32 = const_cast<float**>(in_ptrs);
    in_buf.channel_count = 2;
    clap_audio_buffer_t out_buf{};
    out_buf.data32 = out_ptrs;
    out_buf.channel_count = 2;

    clap_process_t proc{};
    proc.steady_time = steady_samples_;
    proc.frames_count = nframes;
    proc.audio_inputs = &in_buf;
    proc.audio_inputs_count = 1;
    proc.audio_outputs = &out_buf;
    proc.audio_outputs_count = 1;
    proc.in_events = &kEmptyInEvents;
    proc.out_events = &kSinkOutEvents;
    steady_samples_ += static_cast<int64_t>(nframes);

    plugin_->process(plugin_, &proc);

    uint32_t left = test_tone_left_.load(std::memory_order_relaxed);
    if (left > 0u) {
      const uint32_t total = std::max<uint32_t>(1u, test_tone_total_.load(std::memory_order_relaxed));
      const double phase_inc = 2.0 * 3.14159265358979323846 * 440.0 / std::max(8000.0, rt_sr_);
      const uint32_t fade = static_cast<uint32_t>(0.015 * rt_sr_);
      for (uint32_t i = 0; i < nframes && left > 0u; ++i, --left) {
        const uint32_t elapsed = total - left;
        double env = 1.0;
        if (elapsed < fade) {
          env = static_cast<double>(elapsed) / static_cast<double>(fade);
        } else if (left < fade) {
          env = static_cast<double>(left) / static_cast<double>(fade);
        }
        const float s = static_cast<float>(0.125 * env * std::sin(test_phase_));
        test_phase_ += phase_inc;
        out_l[i] += s;
        out_r[i] += s;
      }
      test_tone_left_.store(left, std::memory_order_relaxed);
    }
  }

  static OSStatus duplex_ioproc(AudioObjectID, const AudioTimeStamp*,
                                const AudioBufferList* inInputData, const AudioTimeStamp*,
                                AudioBufferList* outOutputData, const AudioTimeStamp*,
                                void* inClientData) {
    auto* self = static_cast<Impl*>(inClientData);
    if (!self || !outOutputData || outOutputData->mNumberBuffers == 0) return noErr;
    const uint32_t nframes = std::min<uint32_t>(
        static_cast<uint32_t>(kMaxBlockFrames),
        outOutputData->mBuffers[0].mDataByteSize /
            std::max<UInt32>(1u, outOutputData->mBuffers[0].mNumberChannels) / sizeof(float));
    if (nframes == 0) return noErr;
    self->rt_actual_block_frames_.store(nframes, std::memory_order_relaxed);

    extract_input_stereo(inInputData, self->rt_in_channel_mode_.load(std::memory_order_relaxed),
                         self->rt_in_l_.data(), self->rt_in_r_.data(), nframes);
    self->run_plugin_and_test_tone(self->rt_in_l_.data(), self->rt_in_r_.data(),
                                   self->rt_out_l_.data(), self->rt_out_r_.data(), nframes);
    write_output_stereo(outOutputData, self->rt_out_l_.data(), self->rt_out_r_.data(), nframes);
    return noErr;
  }

  static OSStatus input_only_ioproc(AudioObjectID, const AudioTimeStamp*,
                                    const AudioBufferList* inInputData, const AudioTimeStamp*,
                                    AudioBufferList*, const AudioTimeStamp*, void* inClientData) {
    auto* self = static_cast<Impl*>(inClientData);
    if (!self || !inInputData || inInputData->mNumberBuffers == 0) return noErr;
    const uint32_t nframes = std::min<uint32_t>(
        static_cast<uint32_t>(kMaxBlockFrames),
        inInputData->mBuffers[0].mDataByteSize /
            std::max<UInt32>(1u, inInputData->mBuffers[0].mNumberChannels) / sizeof(float));
    if (nframes == 0) return noErr;
    self->rt_actual_block_frames_.store(nframes, std::memory_order_relaxed);

    extract_input_stereo(inInputData, self->rt_in_channel_mode_.load(std::memory_order_relaxed),
                         self->in_thread_l_.data(), self->in_thread_r_.data(), nframes);
    const uint32_t w = self->cross_w_.load(std::memory_order_relaxed);
    for (uint32_t i = 0; i < nframes; ++i) {
      const size_t idx = (w + i) % kCrossRingCap;
      self->cross_ring_l_[idx] = self->in_thread_l_[i];
      self->cross_ring_r_[idx] = self->in_thread_r_[i];
    }
    self->cross_w_.store(w + nframes, std::memory_order_release);
    return noErr;
  }

  static OSStatus output_only_ioproc(AudioObjectID, const AudioTimeStamp*, const AudioBufferList*,
                                     const AudioTimeStamp*, AudioBufferList* outOutputData,
                                     const AudioTimeStamp*, void* inClientData) {
    auto* self = static_cast<Impl*>(inClientData);
    if (!self || !outOutputData || outOutputData->mNumberBuffers == 0) return noErr;
    const uint32_t nframes = std::min<uint32_t>(
        static_cast<uint32_t>(kMaxBlockFrames),
        outOutputData->mBuffers[0].mDataByteSize /
            std::max<UInt32>(1u, outOutputData->mBuffers[0].mNumberChannels) / sizeof(float));
    if (nframes == 0) return noErr;
    self->rt_actual_block_frames_.store(nframes, std::memory_order_relaxed);

    if (self->has_separate_in_.load(std::memory_order_relaxed)) {
      const uint32_t w = self->cross_w_.load(std::memory_order_acquire);
      uint32_t r = self->cross_r_.load(std::memory_order_relaxed);
      uint32_t avail = w - r;
      // Keep cross-device ring lead tightly bounded to <= 2 blocks (avoids 10+ ms stuck lag)
      const uint32_t max_ring_lead = std::max<uint32_t>(nframes * 2u, 128u);
      if (avail > max_ring_lead) {
        r = w - nframes;
        avail = w - r;
      }
      const uint32_t copy_n = std::min(nframes, avail);
      for (uint32_t i = 0; i < copy_n; ++i) {
        const size_t idx = (r + i) % kCrossRingCap;
        self->rt_in_l_[i] = self->cross_ring_l_[idx];
        self->rt_in_r_[i] = self->cross_ring_r_[idx];
      }
      if (copy_n < nframes) {
        std::memset(self->rt_in_l_.data() + copy_n, 0, sizeof(float) * (nframes - copy_n));
        std::memset(self->rt_in_r_.data() + copy_n, 0, sizeof(float) * (nframes - copy_n));
      }
      self->cross_r_.store(r + copy_n, std::memory_order_release);
    } else {
      std::memset(self->rt_in_l_.data(), 0, sizeof(float) * nframes);
      std::memset(self->rt_in_r_.data(), 0, sizeof(float) * nframes);
    }

    self->run_plugin_and_test_tone(self->rt_in_l_.data(), self->rt_in_r_.data(),
                                   self->rt_out_l_.data(), self->rt_out_r_.data(), nframes);
    write_output_stereo(outOutputData, self->rt_out_l_.data(), self->rt_out_r_.data(), nframes);
    return noErr;
  }

  static constexpr size_t kMaxMidiTrack = 32;

  const clap_plugin_t* plugin_ = nullptr;
  mutable std::mutex mutex_;

  std::vector<AudioDeviceInfo> input_devices_;
  std::vector<AudioDeviceInfo> output_devices_;
  std::vector<std::string> input_channel_labels_;
  std::vector<int> sample_rates_;
  std::vector<int> buffer_sizes_;
  std::vector<MidiSourceInfo> midi_sources_;

  int active_in_idx_ = -1;
  int active_out_idx_ = -1;
  int active_input_channel_ = 0;
  int active_sample_rate_ = 48000;
  int active_buffer_size_ = 64;
  int preferred_buffer_size_ = 64;
  int recommended_buffer_size_ = 64;
  bool buf_reasserted_for_session_ = false;
  std::atomic<uint32_t> rt_actual_block_frames_{0};

  std::string saved_input_uid_;
  std::string saved_output_uid_;
  bool audio_setup_completed_ = false;
  bool auto_muted_feedback_ = false;
  bool has_saved_midi_prefs_ = false;
  std::vector<std::string> saved_enabled_midi_;
  std::string last_preset_id_;

  MIDIClientRef midi_client_ = 0;
  MIDIPortRef midi_port_ = 0;
  std::array<std::atomic<uint64_t>, kMaxMidiTrack> midi_activity_ms_{};
  std::atomic<bool> midi_drain_pending_{false};

  AudioObjectID in_dev_ = kAudioObjectUnknown;
  AudioObjectID out_dev_ = kAudioObjectUnknown;
  AudioObjectID listened_in_dev_ = kAudioObjectUnknown;
  AudioObjectID listened_out_dev_ = kAudioObjectUnknown;
  AudioDeviceIOProcID in_ioproc_ = nullptr;
  AudioDeviceIOProcID out_ioproc_ = nullptr;
  std::shared_ptr<std::atomic<bool>> alive_token_ = std::make_shared<std::atomic<bool>>(true);
  std::atomic<bool> hw_change_pending_{false};
  bool plugin_active_ = false;
  double rt_sr_ = 48000.0;
  int64_t steady_samples_ = 0;
  std::atomic<int> rt_in_channel_mode_{0};
  std::atomic<bool> has_separate_in_{false};
  std::atomic<float> raw_in_peak_{0.0f};
  std::atomic<uint32_t> test_tone_left_{0};
  std::atomic<uint32_t> test_tone_total_{1};
  double test_phase_ = 0.0;

  std::array<float, kMaxBlockFrames> rt_in_l_{};
  std::array<float, kMaxBlockFrames> rt_in_r_{};
  std::array<float, kMaxBlockFrames> rt_out_l_{};
  std::array<float, kMaxBlockFrames> rt_out_r_{};
  std::array<float, kMaxBlockFrames> in_thread_l_{};
  std::array<float, kMaxBlockFrames> in_thread_r_{};
  std::array<float, kCrossRingCap> cross_ring_l_{};
  std::array<float, kCrossRingCap> cross_ring_r_{};
  std::atomic<uint32_t> cross_w_{0};
  std::atomic<uint32_t> cross_r_{0};
};

MacAudioMidiEngine::MacAudioMidiEngine(const clap_plugin_t* plugin)
    : impl_(std::make_unique<Impl>(plugin)) {}

MacAudioMidiEngine::~MacAudioMidiEngine() { stop(); }

bool MacAudioMidiEngine::start() {
  std::lock_guard<std::mutex> lk(impl_->mutex_);
  if (impl_->alive_token_) impl_->alive_token_->store(true, std::memory_order_release);
  impl_->load_config();
  impl_->enumerate_audio_devices_locked();
  impl_->enumerate_midi_sources_locked();
  return impl_->start_audio_locked();
}

void MacAudioMidiEngine::stop() {
  std::lock_guard<std::mutex> lk(impl_->mutex_);
  if (impl_->alive_token_) impl_->alive_token_->store(false, std::memory_order_release);
  impl_->save_config();
  impl_->stop_audio_locked();
  if (impl_->midi_port_) {
    MIDIPortDispose(impl_->midi_port_);
    impl_->midi_port_ = 0;
  }
  if (impl_->midi_client_) {
    MIDIClientDispose(impl_->midi_client_);
    impl_->midi_client_ = 0;
  }
}

void MacAudioMidiEngine::restart_audio_after_permission() {
  std::lock_guard<std::mutex> lk(impl_->mutex_);
  impl_->enumerate_audio_devices_locked();
  impl_->start_audio_locked();
}

std::string MacAudioMidiEngine::saved_last_preset_id() const {
  std::lock_guard<std::mutex> lk(impl_->mutex_);
  return impl_->last_preset_id_;
}

void MacAudioMidiEngine::save_last_preset_id(const std::string& preset_id) {
  std::lock_guard<std::mutex> lk(impl_->mutex_);
  impl_->last_preset_id_ = preset_id;
  impl_->save_config();
}

void MacAudioMidiEngine::read_state(ui::StandaloneAudioState& out) {
  std::lock_guard<std::mutex> lk(impl_->mutex_);
  out.is_standalone = true;
  out.input_devices.clear();
  for (const auto& d : impl_->input_devices_) out.input_devices.push_back(d.name);
  out.active_input_device = impl_->active_in_idx_;
  out.input_channels = impl_->input_channel_labels_;
  out.active_input_channel = impl_->active_input_channel_;
  out.output_devices.clear();
  for (const auto& d : impl_->output_devices_) out.output_devices.push_back(d.name);
  out.active_output_device = impl_->active_out_idx_;
  out.sample_rates = impl_->sample_rates_;
  out.active_sample_rate = impl_->active_sample_rate_;
  out.buffer_sizes = impl_->buffer_sizes_;
  out.recommended_buffer_size = impl_->recommended_buffer_size_;
  const uint32_t live_blk = impl_->rt_actual_block_frames_.load(std::memory_order_relaxed);
  out.active_buffer_size =
      (live_blk >= 16u && live_blk <= 4096u) ? static_cast<int>(live_blk) : impl_->active_buffer_size_;
  out.input_muted = (impl_->active_in_idx_ < 0);
  out.raw_input_peak =
      out.input_muted ? 0.0f : impl_->raw_in_peak_.load(std::memory_order_relaxed);
  const bool in_builtin =
      (impl_->active_in_idx_ >= 0 &&
       static_cast<size_t>(impl_->active_in_idx_) < impl_->input_devices_.size() &&
       impl_->input_devices_[static_cast<size_t>(impl_->active_in_idx_)].is_builtin_mic);
  const bool out_speakers =
      (impl_->active_out_idx_ >= 0 &&
       static_cast<size_t>(impl_->active_out_idx_) < impl_->output_devices_.size() &&
       impl_->output_devices_[static_cast<size_t>(impl_->active_out_idx_)].is_builtin_speakers);
  out.feedback_risk = (!out.input_muted && in_builtin && out_speakers);
  out.auto_muted_feedback = (out.input_muted && impl_->auto_muted_feedback_);
  out.needs_first_launch_setup = !impl_->audio_setup_completed_;
  out.midi_inputs.clear();
  const uint64_t now_ms = midi::monotonic_ms_now();
  for (size_t i = 0; i < impl_->midi_sources_.size(); ++i) {
    const auto& s = impl_->midi_sources_[i];
    bool active_recent = false;
    if (i < Impl::kMaxMidiTrack) {
      const uint64_t t = impl_->midi_activity_ms_[i].load(std::memory_order_relaxed);
      active_recent = (t > 0 && (now_ms - t) < 1200u);
    }
    out.midi_inputs.push_back({s.name, s.enabled, active_recent});
  }
}

void MacAudioMidiEngine::select_input_device(int index) {
  std::lock_guard<std::mutex> lk(impl_->mutex_);
  if (index < 0) {
    impl_->active_in_idx_ = -1;
    impl_->saved_input_uid_ = kInputMutedUid;
    impl_->auto_muted_feedback_ = false;
    impl_->raw_in_peak_.store(0.0f, std::memory_order_relaxed);
    impl_->rebuild_channel_and_rate_options_locked();
    impl_->start_audio_locked();
    impl_->save_config();
    return;
  }
  if (static_cast<size_t>(index) >= impl_->input_devices_.size()) return;
  impl_->active_in_idx_ = index;
  impl_->saved_input_uid_ = impl_->input_devices_[static_cast<size_t>(index)].uid;
  impl_->auto_muted_feedback_ = false;
  impl_->rebuild_channel_and_rate_options_locked();
  impl_->start_audio_locked();
  impl_->save_config();
}

void MacAudioMidiEngine::select_input_channel(int index) {
  std::lock_guard<std::mutex> lk(impl_->mutex_);
  if (index < 0 || static_cast<size_t>(index) >= impl_->input_channel_labels_.size()) return;
  impl_->active_input_channel_ = index;
  impl_->rt_in_channel_mode_.store(index, std::memory_order_relaxed);
  impl_->save_config();
}

void MacAudioMidiEngine::select_output_device(int index) {
  std::lock_guard<std::mutex> lk(impl_->mutex_);
  if (index < 0 || static_cast<size_t>(index) >= impl_->output_devices_.size()) return;
  impl_->active_out_idx_ = index;
  impl_->saved_output_uid_ = impl_->output_devices_[static_cast<size_t>(index)].uid;
  impl_->rebuild_channel_and_rate_options_locked();
  impl_->start_audio_locked();
  impl_->save_config();
}

void MacAudioMidiEngine::select_sample_rate(int sample_rate) {
  std::lock_guard<std::mutex> lk(impl_->mutex_);
  if (std::find(impl_->sample_rates_.begin(), impl_->sample_rates_.end(), sample_rate) ==
      impl_->sample_rates_.end()) {
    return;
  }
  impl_->active_sample_rate_ = sample_rate;
  impl_->start_audio_locked();
  impl_->save_config();
}

void MacAudioMidiEngine::select_buffer_size(int buffer_size) {
  std::lock_guard<std::mutex> lk(impl_->mutex_);
  if (std::find(impl_->buffer_sizes_.begin(), impl_->buffer_sizes_.end(), buffer_size) ==
      impl_->buffer_sizes_.end()) {
    return;
  }
  impl_->preferred_buffer_size_ = buffer_size;
  impl_->active_buffer_size_ = buffer_size;
  impl_->start_audio_locked();
  impl_->save_config();
}

void MacAudioMidiEngine::trigger_test_tone() {
  std::lock_guard<std::mutex> lk(impl_->mutex_);
  const uint32_t samples = static_cast<uint32_t>(0.35 * std::max(8000.0, impl_->rt_sr_));
  impl_->test_phase_ = 0.0;
  impl_->test_tone_total_.store(samples, std::memory_order_relaxed);
  impl_->test_tone_left_.store(samples, std::memory_order_relaxed);
}

void MacAudioMidiEngine::set_midi_input_enabled(int index, bool enabled) {
  std::lock_guard<std::mutex> lk(impl_->mutex_);
  if (index < 0 || static_cast<size_t>(index) >= impl_->midi_sources_.size()) return;
  auto& src = impl_->midi_sources_[static_cast<size_t>(index)];
  if (src.enabled == enabled) return;
  src.enabled = enabled;
  if (impl_->midi_port_ && src.endpoint) {
    if (enabled) {
      MIDIPortConnectSource(impl_->midi_port_, src.endpoint,
                            reinterpret_cast<void*>(static_cast<uintptr_t>(index)));
    } else {
      MIDIPortDisconnectSource(impl_->midi_port_, src.endpoint);
    }
  }
  impl_->has_saved_midi_prefs_ = true;
  impl_->saved_enabled_midi_.clear();
  for (const auto& s : impl_->midi_sources_) {
    if (s.enabled) impl_->saved_enabled_midi_.push_back(s.name);
  }
  impl_->save_config();
}

void MacAudioMidiEngine::refresh_devices() {
  std::lock_guard<std::mutex> lk(impl_->mutex_);
  const AudioObjectID prev_in = impl_->in_dev_;
  const AudioObjectID prev_out = impl_->out_dev_;
  const bool was_running = impl_->plugin_active_ && (impl_->out_ioproc_ != nullptr);
  impl_->enumerate_audio_devices_locked();
  impl_->enumerate_midi_sources_locked();
  auto has_id = [](const std::vector<AudioDeviceInfo>& list, AudioObjectID id) {
    if (id == kAudioObjectUnknown) return false;
    for (const auto& d : list) {
      if (d.id == id) return true;
    }
    return false;
  };
  const bool in_ok = (impl_->in_dev_ == prev_in) &&
                     (prev_in == kAudioObjectUnknown || has_id(impl_->input_devices_, prev_in));
  const bool out_ok = (impl_->out_dev_ == prev_out) &&
                      (prev_out == kAudioObjectUnknown || has_id(impl_->output_devices_, prev_out));
  if (!was_running || !in_ok || !out_ok) {
    impl_->start_audio_locked();
  }
}

void MacAudioMidiEngine::complete_first_launch_setup() {
  std::lock_guard<std::mutex> lk(impl_->mutex_);
  impl_->audio_setup_completed_ = true;
  impl_->save_config();
}

}  // namespace rt_amp::standalone
