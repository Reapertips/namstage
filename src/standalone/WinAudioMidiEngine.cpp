#include "standalone/WinAudioMidiEngine.h"
#include "assets/UserDataMigration.h"

#include "plugin/rt_amp_plugin.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif

#include <windows.h>
#include <objbase.h>
#include <initguid.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <avrt.h>
#include <propidl.h>
#include <propkeydef.h>
#include <functiondiscoverykeys_devpkey.h>
#include <ks.h>
#include <ksmedia.h>
#include <mmreg.h>
#include <mmsystem.h>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace rt_amp::standalone {
namespace {

struct AudioDeviceInfo {
  std::string id;
  std::string name;
};

struct MidiDeviceInfo {
  UINT dev_id = 0;
  std::string name;
  bool enabled = true;
  HMIDIIN handle = nullptr;
  std::atomic<uint64_t> last_msg_ms{0};
};

std::string wide_to_utf8(const wchar_t* ws) {
  if (!ws || !*ws) return {};
  const int needed = WideCharToMultiByte(CP_UTF8, 0, ws, -1, nullptr, 0, nullptr, nullptr);
  if (needed <= 1) return {};
  std::string out(static_cast<size_t>(needed - 1), '\0');
  WideCharToMultiByte(CP_UTF8, 0, ws, -1, out.data(), needed, nullptr, nullptr);
  return out;
}

uint64_t steady_ms_now() noexcept {
  return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                   std::chrono::steady_clock::now().time_since_epoch())
                                   .count());
}

std::filesystem::path prefs_file_path() {
  const char* appdata = std::getenv("APPDATA");
  std::filesystem::path base = appdata ? std::filesystem::path(appdata) : std::filesystem::current_path();
  const auto dst = base / "Reapertips" / "NamStage" / "standalone_win_prefs.json";
  const auto legacy = base / "Reapertips" / "RT Amp" / "standalone_win_prefs.json";
  assets::migrate_legacy_file_if_missing(dst, legacy);
  return dst;
}

bool is_float_format(const WAVEFORMATEX* fmt) noexcept {
  if (!fmt) return false;
  if (fmt->wFormatTag == WAVE_FORMAT_IEEE_FLOAT && fmt->wBitsPerSample == 32) return true;
  if (fmt->wFormatTag == WAVE_FORMAT_EXTENSIBLE && fmt->cbSize >= 22) {
    const auto* ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(fmt);
    return IsEqualGUID(ext->SubFormat, KSDATAFORMAT_SUBTYPE_IEEE_FLOAT) && fmt->wBitsPerSample == 32;
  }
  return false;
}

bool is_pcm16_format(const WAVEFORMATEX* fmt) noexcept {
  if (!fmt) return false;
  if (fmt->wFormatTag == WAVE_FORMAT_PCM && fmt->wBitsPerSample == 16) return true;
  if (fmt->wFormatTag == WAVE_FORMAT_EXTENSIBLE && fmt->cbSize >= 22) {
    const auto* ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(fmt);
    return IsEqualGUID(ext->SubFormat, KSDATAFORMAT_SUBTYPE_PCM) && fmt->wBitsPerSample == 16;
  }
  return false;
}

std::vector<AudioDeviceInfo> enumerate_wasapi_endpoints(EDataFlow flow) {
  std::vector<AudioDeviceInfo> out;
  IMMDeviceEnumerator* enumerator = nullptr;
  if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                              __uuidof(IMMDeviceEnumerator),
                              reinterpret_cast<void**>(&enumerator))) ||
      !enumerator) {
    return out;
  }

  IMMDeviceCollection* col = nullptr;
  if (SUCCEEDED(enumerator->EnumAudioEndpoints(flow, DEVICE_STATE_ACTIVE, &col)) && col) {
    UINT count = 0;
    col->GetCount(&count);
    for (UINT i = 0; i < count; ++i) {
      IMMDevice* dev = nullptr;
      if (SUCCEEDED(col->Item(i, &dev)) && dev) {
        LPWSTR dev_id = nullptr;
        std::string id_utf8;
        if (SUCCEEDED(dev->GetId(&dev_id)) && dev_id) {
          id_utf8 = wide_to_utf8(dev_id);
          CoTaskMemFree(dev_id);
        }
        std::string name = "Audio Device " + std::to_string(i + 1);
        IPropertyStore* store = nullptr;
        if (SUCCEEDED(dev->OpenPropertyStore(STGM_READ, &store)) && store) {
          PROPVARIANT pv;
          PropVariantInit(&pv);
          if (SUCCEEDED(store->GetValue(PKEY_Device_FriendlyName, &pv)) &&
              pv.vt == VT_LPWSTR && pv.pwszVal) {
            std::string parsed = wide_to_utf8(pv.pwszVal);
            if (!parsed.empty()) name = std::move(parsed);
          }
          PropVariantClear(&pv);
          store->Release();
        }
        if (!id_utf8.empty()) {
          out.push_back({std::move(id_utf8), std::move(name)});
        }
        dev->Release();
      }
    }
    col->Release();
  }
  enumerator->Release();
  return out;
}

std::string default_wasapi_endpoint_id(EDataFlow flow, ERole role) {
  std::string res;
  IMMDeviceEnumerator* enumerator = nullptr;
  if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                              __uuidof(IMMDeviceEnumerator),
                              reinterpret_cast<void**>(&enumerator))) ||
      !enumerator) {
    return res;
  }
  IMMDevice* dev = nullptr;
  if (SUCCEEDED(enumerator->GetDefaultAudioEndpoint(flow, role, &dev)) && dev) {
    LPWSTR dev_id = nullptr;
    if (SUCCEEDED(dev->GetId(&dev_id)) && dev_id) {
      res = wide_to_utf8(dev_id);
      CoTaskMemFree(dev_id);
    }
    dev->Release();
  }
  enumerator->Release();
  return res;
}

std::wstring utf8_to_wide(const std::string& s) {
  if (s.empty()) return {};
  const int needed = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
  if (needed <= 1) return {};
  std::wstring out(static_cast<size_t>(needed - 1), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, out.data(), needed);
  return out;
}

IMMDevice* open_wasapi_device_by_id(const std::string& id, EDataFlow flow) {
  IMMDeviceEnumerator* enumerator = nullptr;
  if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                              __uuidof(IMMDeviceEnumerator),
                              reinterpret_cast<void**>(&enumerator))) ||
      !enumerator) {
    return nullptr;
  }
  IMMDevice* dev = nullptr;
  if (!id.empty()) {
    const std::wstring wid = utf8_to_wide(id);
    if (!wid.empty()) {
      if (FAILED(enumerator->GetDevice(wid.c_str(), &dev))) {
        dev = nullptr;
      }
    }
  }
  if (!dev) {
    enumerator->GetDefaultAudioEndpoint(flow, eConsole, &dev);
  }
  enumerator->Release();
  return dev;
}

}  // namespace

struct WinAudioMidiEngine::Impl {
  const clap_plugin_t* plugin = nullptr;

  mutable std::mutex state_mutex;
  std::vector<AudioDeviceInfo> input_devices;
  std::vector<AudioDeviceInfo> output_devices;
  std::vector<std::string> input_channels{"Ch 1 (Mono)", "Ch 2 (Mono)", "Ch 1-2 (Stereo)"};
  std::vector<int> sample_rates{44100, 48000, 96000};
  std::vector<int> buffer_sizes{64, 128, 256, 512};

  int active_input_idx = -1;
  int active_output_idx = -1;
  int active_input_ch = 0;
  int active_sr = 48000;
  int active_bs = 128;

  std::string saved_input_id;
  std::string saved_output_id;
  std::string last_preset_id;
  std::vector<std::string> disabled_midi_names;

  std::vector<std::unique_ptr<MidiDeviceInfo>> midi_devices;

  std::atomic<bool> running{false};
  std::atomic<bool> rebuild_requested{false};
  std::atomic<float> raw_input_peak{0.0f};
  std::atomic<int> test_tone_samples_left{0};
  double test_tone_phase = 0.0;
  std::thread audio_thread;

  static void CALLBACK midi_in_callback(HMIDIIN /*hMidiIn*/,
                                        UINT wMsg,
                                        DWORD_PTR dwInstance,
                                        DWORD_PTR dwParam1,
                                        DWORD_PTR /*dwParam2*/) {
    if (wMsg != MIM_DATA) return;
    auto* entry = reinterpret_cast<MidiDeviceInfo*>(dwInstance);
    if (!entry || !entry->enabled) return;
    entry->last_msg_ms.store(steady_ms_now(), std::memory_order_relaxed);
    // Packed short MIDI msg in dwParam1: status | (d1 << 8) | (d2 << 16)
    const uint8_t status = static_cast<uint8_t>(dwParam1 & 0xFFu);
    const uint8_t d1 = static_cast<uint8_t>((dwParam1 >> 8) & 0x7Fu);
    const uint8_t d2 = static_cast<uint8_t>((dwParam1 >> 16) & 0x7Fu);
    if (const clap_plugin_t* plug = g_active_plugin_for_midi.load(std::memory_order_acquire)) {
      rt_amp::push_external_midi_message(plug, status, d1, d2);
    }
  }

  static inline std::atomic<const clap_plugin_t*> g_active_plugin_for_midi{nullptr};

  void load_prefs() {
    std::ifstream in(prefs_file_path());
    if (!in.is_open()) return;
    const nlohmann::json j = nlohmann::json::parse(in, nullptr, false);
    if (!j.is_object()) return;
    saved_input_id = j.value("input_id", std::string{});
    saved_output_id = j.value("output_id", std::string{});
    active_input_ch = std::clamp(j.value("input_channel", 0), 0, 2);
    active_sr = j.value("sample_rate", 48000);
    active_bs = j.value("buffer_size", 128);
    last_preset_id = j.value("last_preset_id", std::string{});
    if (j.contains("disabled_midi") && j["disabled_midi"].is_array()) {
      disabled_midi_names.clear();
      for (const auto& item : j["disabled_midi"]) {
        if (item.is_string()) disabled_midi_names.push_back(item.get<std::string>());
      }
    }
  }

  void save_prefs_locked() const {
    const auto p = prefs_file_path();
    std::error_code ec;
    std::filesystem::create_directories(p.parent_path(), ec);
    nlohmann::json dis = nlohmann::json::array();
    for (const auto& dn : disabled_midi_names) dis.push_back(dn);
    const nlohmann::json j = {
        {"input_id", saved_input_id},
        {"output_id", saved_output_id},
        {"input_channel", active_input_ch},
        {"sample_rate", active_sr},
        {"buffer_size", active_bs},
        {"last_preset_id", last_preset_id},
        {"disabled_midi", std::move(dis)},
    };
    std::ofstream out(p, std::ios::trunc);
    if (out.is_open()) out << j.dump(2);
  }

  void close_midi_locked() {
    for (auto& md : midi_devices) {
      if (md && md->handle) {
        midiInStop(md->handle);
        midiInClose(md->handle);
        md->handle = nullptr;
      }
    }
    midi_devices.clear();
  }

  void enumerate_all_locked() {
    input_devices.clear();
    input_devices.push_back({"__none__", "No Input (Output Only)"});
    const auto real_in = enumerate_wasapi_endpoints(eCapture);
    for (const auto& d : real_in) input_devices.push_back(d);

    output_devices = enumerate_wasapi_endpoints(eRender);

    const std::string def_out = default_wasapi_endpoint_id(eRender, eConsole);
    const std::string def_in = default_wasapi_endpoint_id(eCapture, eConsole);

    active_output_idx = -1;
    for (size_t i = 0; i < output_devices.size(); ++i) {
      if (!saved_output_id.empty() && output_devices[i].id == saved_output_id) {
        active_output_idx = static_cast<int>(i);
        break;
      }
    }
    if (active_output_idx < 0) {
      for (size_t i = 0; i < output_devices.size(); ++i) {
        if (output_devices[i].id == def_out) {
          active_output_idx = static_cast<int>(i);
          break;
        }
      }
    }
    if (active_output_idx < 0 && !output_devices.empty()) active_output_idx = 0;

    active_input_idx = -1;
    for (size_t i = 0; i < input_devices.size(); ++i) {
      if (!saved_input_id.empty() && input_devices[i].id == saved_input_id) {
        active_input_idx = static_cast<int>(i);
        break;
      }
    }
    if (active_input_idx < 0) {
      for (size_t i = 1; i < input_devices.size(); ++i) {
        if (input_devices[i].id == def_in) {
          active_input_idx = static_cast<int>(i);
          break;
        }
      }
    }
    if (active_input_idx < 0) {
      active_input_idx = (input_devices.size() > 1u) ? 1 : 0;
    }

    // Re-open WinMM MIDI devices
    close_midi_locked();
    const UINT num_midi = midiInGetNumDevs();
    for (UINT i = 0; i < num_midi; ++i) {
      MIDIINCAPSW caps{};
      if (midiInGetDevCapsW(i, &caps, sizeof(caps)) != MMSYSERR_NOERROR) continue;
      auto md = std::make_unique<MidiDeviceInfo>();
      md->dev_id = i;
      md->name = wide_to_utf8(caps.szPname);
      if (md->name.empty()) md->name = "MIDI In " + std::to_string(i + 1);
      md->enabled = std::find(disabled_midi_names.begin(), disabled_midi_names.end(),
                              md->name) == disabled_midi_names.end();
      if (md->enabled) {
        if (midiInOpen(&md->handle, i, reinterpret_cast<DWORD_PTR>(&Impl::midi_in_callback),
                       reinterpret_cast<DWORD_PTR>(md.get()), CALLBACK_FUNCTION) ==
            MMSYSERR_NOERROR) {
          midiInStart(md->handle);
        } else {
          md->handle = nullptr;
        }
      }
      midi_devices.push_back(std::move(md));
    }
  }

  void run_audio_loop() {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    DWORD av_task_idx = 0;
    HANDLE av_handle = AvSetMmThreadCharacteristicsW(L"Pro Audio", &av_task_idx);

    while (running.load(std::memory_order_acquire)) {
      rebuild_requested.store(false, std::memory_order_release);

      std::string out_id;
      std::string in_id;
      int wanted_sr = 48000;
      int wanted_bs = 128;
      {
        std::lock_guard<std::mutex> lk(state_mutex);
        if (active_output_idx >= 0 &&
            static_cast<size_t>(active_output_idx) < output_devices.size()) {
          out_id = output_devices[static_cast<size_t>(active_output_idx)].id;
        }
        if (active_input_idx > 0 &&
            static_cast<size_t>(active_input_idx) < input_devices.size()) {
          in_id = input_devices[static_cast<size_t>(active_input_idx)].id;
        }
        wanted_sr = active_sr;
        wanted_bs = std::clamp(active_bs, 32, 2048);
      }

      IMMDevice* render_dev = open_wasapi_device_by_id(out_id, eRender);
      IAudioClient* render_client_if = nullptr;
      IAudioRenderClient* render_out = nullptr;
      WAVEFORMATEX* render_fmt = nullptr;
      HANDLE render_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
      UINT32 render_buf_frames = 0;
      bool event_mode = false;

      if (render_dev &&
          SUCCEEDED(render_dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                         reinterpret_cast<void**>(&render_client_if))) &&
          render_client_if && SUCCEEDED(render_client_if->GetMixFormat(&render_fmt)) &&
          render_fmt) {
        const REFERENCE_TIME req_dur =
            static_cast<REFERENCE_TIME>((static_cast<double>(wanted_bs) * 10000000.0) /
                                        std::max(8000u, static_cast<unsigned>(render_fmt->nSamplesPerSec)));
        HRESULT hr = render_client_if->Initialize(
            AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_EVENTCALLBACK, req_dur, 0,
            render_fmt, nullptr);
        if (SUCCEEDED(hr) && render_event &&
            SUCCEEDED(render_client_if->SetEventHandle(render_event))) {
          event_mode = true;
        } else {
          hr = render_client_if->Initialize(AUDCLNT_SHAREMODE_SHARED, 0, req_dur, 0,
                                            render_fmt, nullptr);
        }
        if (SUCCEEDED(hr) &&
            SUCCEEDED(render_client_if->GetBufferSize(&render_buf_frames)) &&
            SUCCEEDED(render_client_if->GetService(__uuidof(IAudioRenderClient),
                                                   reinterpret_cast<void**>(&render_out)))) {
          std::lock_guard<std::mutex> lk(state_mutex);
          active_sr = static_cast<int>(render_fmt->nSamplesPerSec);
        } else {
          if (render_out) { render_out->Release(); render_out = nullptr; }
          if (render_client_if) { render_client_if->Release(); render_client_if = nullptr; }
        }
      }

      if (!render_out) {
        // Output endpoint unavailable (e.g. headless VM): run idle CLAP sleep cleanly
        if (render_fmt) CoTaskMemFree(render_fmt);
        if (render_dev) render_dev->Release();
        if (render_event) CloseHandle(render_event);
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        continue;
      }

      // Optional Capture endpoint (graceful silent fallback if no mic / output-only)
      IMMDevice* cap_dev = in_id.empty() ? nullptr : open_wasapi_device_by_id(in_id, eCapture);
      IAudioClient* cap_client = nullptr;
      IAudioCaptureClient* cap_in = nullptr;
      WAVEFORMATEX* cap_fmt = nullptr;
      if (cap_dev &&
          SUCCEEDED(cap_dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                      reinterpret_cast<void**>(&cap_client))) &&
          cap_client && SUCCEEDED(cap_client->GetMixFormat(&cap_fmt)) && cap_fmt &&
          cap_fmt->nSamplesPerSec == render_fmt->nSamplesPerSec) {
        const REFERENCE_TIME cap_dur = 200000;  // 20 ms capture cushion
        if (FAILED(cap_client->Initialize(AUDCLNT_SHAREMODE_SHARED, 0, cap_dur, 0,
                                          cap_fmt, nullptr)) ||
            FAILED(cap_client->GetService(__uuidof(IAudioCaptureClient),
                                          reinterpret_cast<void**>(&cap_in)))) {
          if (cap_in) { cap_in->Release(); cap_in = nullptr; }
          if (cap_client) { cap_client->Release(); cap_client = nullptr; }
        }
      }

      const double host_sr = static_cast<double>(render_fmt->nSamplesPerSec);
      const UINT32 max_blk = std::max<UINT32>(render_buf_frames, 512u);
      plugin->activate(plugin, host_sr, 16u, max_blk);
      plugin->start_processing(plugin);

      if (cap_client) cap_client->Start();
      render_client_if->Start();

      std::vector<float> in_l(max_blk, 0.0f);
      std::vector<float> in_r(max_blk, 0.0f);
      std::vector<float> out_l(max_blk, 0.0f);
      std::vector<float> out_r(max_blk, 0.0f);
      std::vector<float> cap_ring_l(max_blk * 4u, 0.0f);
      std::vector<float> cap_ring_r(max_blk * 4u, 0.0f);
      size_t ring_r = 0;
      size_t ring_w = 0;
      const size_t ring_mask = cap_ring_l.size() - 1u;
      // Ensure ring size is power of 2
      size_t pow2_sz = 1u;
      while (pow2_sz < max_blk * 4u) pow2_sz <<= 1u;
      cap_ring_l.assign(pow2_sz, 0.0f);
      cap_ring_r.assign(pow2_sz, 0.0f);
      const size_t p2_mask = pow2_sz - 1u;
      (void)ring_mask;

      auto in_ev_size = [](const clap_input_events_t*) -> uint32_t { return 0u; };
      auto in_ev_get = [](const clap_input_events_t*, uint32_t) -> const clap_event_header_t* {
        return nullptr;
      };
      auto out_ev_push = [](const clap_output_events_t*, const clap_event_header_t*) -> bool {
        return true;
      };
      const clap_input_events_t ev_in{nullptr, in_ev_size, in_ev_get};
      const clap_output_events_t ev_out{nullptr, out_ev_push};

      while (running.load(std::memory_order_acquire) &&
             !rebuild_requested.load(std::memory_order_acquire)) {
        if (event_mode) {
          WaitForSingleObject(render_event, 20);
        } else {
          std::this_thread::sleep_for(std::chrono::milliseconds(3));
        }

        // Drain any available capture frames into ring
        if (cap_in && cap_fmt) {
          UINT32 pkt_frames = 0;
          while (SUCCEEDED(cap_in->GetNextPacketSize(&pkt_frames)) && pkt_frames > 0) {
            BYTE* cdata = nullptr;
            UINT32 cframes = 0;
            DWORD flags = 0;
            if (FAILED(cap_in->GetBuffer(&cdata, &cframes, &flags, nullptr, nullptr))) break;
            const int ch_mode = [&]() {
              std::lock_guard<std::mutex> lk(state_mutex);
              return active_input_ch;
            }();
            const WORD cch = std::max<WORD>(1u, cap_fmt->nChannels);
            const bool silent = (flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0;
            for (UINT32 f = 0; f < cframes; ++f) {
              float s0 = 0.0f, s1 = 0.0f;
              if (!silent && cdata) {
                if (is_float_format(cap_fmt)) {
                  const float* fp = reinterpret_cast<const float*>(cdata) + f * cch;
                  s0 = fp[0];
                  s1 = (cch >= 2) ? fp[1] : fp[0];
                } else if (is_pcm16_format(cap_fmt)) {
                  const int16_t* ip = reinterpret_cast<const int16_t*>(cdata) + f * cch;
                  s0 = static_cast<float>(ip[0]) / 32768.0f;
                  s1 = (cch >= 2) ? (static_cast<float>(ip[1]) / 32768.0f) : s0;
                }
              }
              if (ch_mode == 0) {
                s1 = s0;
              } else if (ch_mode == 1) {
                s0 = s1;
              }
              cap_ring_l[ring_w & p2_mask] = s0;
              cap_ring_r[ring_w & p2_mask] = s1;
              ++ring_w;
            }
            cap_in->ReleaseBuffer(cframes);
          }
        }

        UINT32 padding = 0;
        if (FAILED(render_client_if->GetCurrentPadding(&padding))) break;
        const UINT32 avail = (render_buf_frames > padding) ? (render_buf_frames - padding) : 0u;
        if (avail == 0u) continue;
        const UINT32 nframes = std::min<UINT32>(avail, max_blk);

        BYTE* rdata = nullptr;
        if (FAILED(render_out->GetBuffer(nframes, &rdata)) || !rdata) break;

        float block_peak = 0.0f;
        for (UINT32 f = 0; f < nframes; ++f) {
          float sl = 0.0f, sr = 0.0f;
          if (ring_r < ring_w) {
            sl = cap_ring_l[ring_r & p2_mask];
            sr = cap_ring_r[ring_r & p2_mask];
            ++ring_r;
          }
          const int tone_left = test_tone_samples_left.load(std::memory_order_relaxed);
          if (tone_left > 0) {
            const float env = std::min(1.0f, static_cast<float>(tone_left) / 2400.0f);
            const float tone =
                0.22f * env *
                static_cast<float>(std::sin(2.0 * 3.14159265358979323846 * 220.0 * test_tone_phase /
                                            host_sr));
            test_tone_phase += 1.0;
            test_tone_samples_left.fetch_sub(1, std::memory_order_relaxed);
            sl += tone;
            sr += tone;
          }
          in_l[f] = sl;
          in_r[f] = sr;
          block_peak = std::max(block_peak, std::max(std::abs(sl), std::abs(sr)));
        }
        raw_input_peak.store(block_peak, std::memory_order_relaxed);

        float* ins[2] = {in_l.data(), in_r.data()};
        float* outs[2] = {out_l.data(), out_r.data()};
        clap_audio_buffer_t ab_in{};
        ab_in.data32 = ins;
        ab_in.channel_count = 2u;
        clap_audio_buffer_t ab_out{};
        ab_out.data32 = outs;
        ab_out.channel_count = 2u;
        clap_process_t proc{};
        proc.steady_time = -1;
        proc.frames_count = nframes;
        proc.audio_inputs = &ab_in;
        proc.audio_inputs_count = 1u;
        proc.audio_outputs = &ab_out;
        proc.audio_outputs_count = 1u;
        proc.in_events = &ev_in;
        proc.out_events = &ev_out;
        plugin->process(plugin, &proc);

        const WORD rch = std::max<WORD>(1u, render_fmt->nChannels);
        if (is_float_format(render_fmt)) {
          float* dst = reinterpret_cast<float*>(rdata);
          for (UINT32 f = 0; f < nframes; ++f) {
            dst[f * rch] = out_l[f];
            if (rch >= 2) dst[f * rch + 1] = out_r[f];
            for (WORD c = 2; c < rch; ++c) dst[f * rch + c] = 0.0f;
          }
        } else if (is_pcm16_format(render_fmt)) {
          int16_t* dst = reinterpret_cast<int16_t*>(rdata);
          for (UINT32 f = 0; f < nframes; ++f) {
            auto to16 = [](float v) -> int16_t {
              return static_cast<int16_t>(
                  std::lround(std::clamp(v, -1.0f, 1.0f) * 32767.0f));
            };
            dst[f * rch] = to16(out_l[f]);
            if (rch >= 2) dst[f * rch + 1] = to16(out_r[f]);
            for (WORD c = 2; c < rch; ++c) dst[f * rch + c] = 0;
          }
        }
        render_out->ReleaseBuffer(nframes, 0);
      }

      render_client_if->Stop();
      if (cap_client) cap_client->Stop();
      plugin->stop_processing(plugin);
      plugin->deactivate(plugin);

      if (cap_in) cap_in->Release();
      if (cap_client) cap_client->Release();
      if (cap_fmt) CoTaskMemFree(cap_fmt);
      if (cap_dev) cap_dev->Release();
      render_out->Release();
      render_client_if->Release();
      CoTaskMemFree(render_fmt);
      render_dev->Release();
      if (render_event) CloseHandle(render_event);
    }

    if (av_handle) AvRevertMmThreadCharacteristics(av_handle);
    CoUninitialize();
  }
};

WinAudioMidiEngine::WinAudioMidiEngine(const clap_plugin_t* plugin) : impl_(std::make_unique<Impl>()) {
  impl_->plugin = plugin;
  Impl::g_active_plugin_for_midi.store(plugin, std::memory_order_release);
}

WinAudioMidiEngine::~WinAudioMidiEngine() {
  stop();
  Impl::g_active_plugin_for_midi.store(nullptr, std::memory_order_release);
}

bool WinAudioMidiEngine::start() {
  if (impl_->running.load(std::memory_order_acquire)) return true;
  {
    std::lock_guard<std::mutex> lk(impl_->state_mutex);
    impl_->load_prefs();
    impl_->enumerate_all_locked();
  }
  impl_->running.store(true, std::memory_order_release);
  impl_->audio_thread = std::thread([this]() { impl_->run_audio_loop(); });
  return true;
}

void WinAudioMidiEngine::stop() {
  impl_->running.store(false, std::memory_order_release);
  if (impl_->audio_thread.joinable()) impl_->audio_thread.join();
  std::lock_guard<std::mutex> lk(impl_->state_mutex);
  impl_->close_midi_locked();
}

std::string WinAudioMidiEngine::saved_last_preset_id() const {
  std::lock_guard<std::mutex> lk(impl_->state_mutex);
  return impl_->last_preset_id;
}

void WinAudioMidiEngine::save_last_preset_id(const std::string& preset_id) {
  std::lock_guard<std::mutex> lk(impl_->state_mutex);
  impl_->last_preset_id = preset_id;
  impl_->save_prefs_locked();
}

void WinAudioMidiEngine::read_state(ui::StandaloneAudioState& out) {
  std::lock_guard<std::mutex> lk(impl_->state_mutex);
  out.is_standalone = true;
  out.input_devices.clear();
  for (const auto& d : impl_->input_devices) out.input_devices.push_back(d.name);
  out.active_input_device = impl_->active_input_idx;
  out.input_channels = impl_->input_channels;
  out.active_input_channel = impl_->active_input_ch;
  out.output_devices.clear();
  for (const auto& d : impl_->output_devices) out.output_devices.push_back(d.name);
  out.active_output_device = impl_->active_output_idx;
  out.sample_rates = impl_->sample_rates;
  out.active_sample_rate = impl_->active_sr;
  out.buffer_sizes = impl_->buffer_sizes;
  out.active_buffer_size = impl_->active_bs;
  out.raw_input_peak = impl_->raw_input_peak.load(std::memory_order_relaxed);
  out.midi_inputs.clear();
  const uint64_t now = steady_ms_now();
  for (const auto& md : impl_->midi_devices) {
    if (!md) continue;
    const uint64_t last = md->last_msg_ms.load(std::memory_order_relaxed);
    const bool recent = (last > 0u) && (now >= last) && ((now - last) < 1200u);
    out.midi_inputs.push_back({md->name, md->enabled, recent});
  }
}

void WinAudioMidiEngine::select_input_device(int index) {
  std::lock_guard<std::mutex> lk(impl_->state_mutex);
  if (index >= 0 && static_cast<size_t>(index) < impl_->input_devices.size()) {
    impl_->active_input_idx = index;
    impl_->saved_input_id = impl_->input_devices[static_cast<size_t>(index)].id;
    impl_->save_prefs_locked();
    impl_->rebuild_requested.store(true, std::memory_order_release);
  }
}

void WinAudioMidiEngine::select_input_channel(int index) {
  std::lock_guard<std::mutex> lk(impl_->state_mutex);
  impl_->active_input_ch = std::clamp(index, 0, 2);
  impl_->save_prefs_locked();
}

void WinAudioMidiEngine::select_output_device(int index) {
  std::lock_guard<std::mutex> lk(impl_->state_mutex);
  if (index >= 0 && static_cast<size_t>(index) < impl_->output_devices.size()) {
    impl_->active_output_idx = index;
    impl_->saved_output_id = impl_->output_devices[static_cast<size_t>(index)].id;
    impl_->save_prefs_locked();
    impl_->rebuild_requested.store(true, std::memory_order_release);
  }
}

void WinAudioMidiEngine::select_sample_rate(int sample_rate) {
  std::lock_guard<std::mutex> lk(impl_->state_mutex);
  impl_->active_sr = std::clamp(sample_rate, 22050, 192000);
  impl_->save_prefs_locked();
  impl_->rebuild_requested.store(true, std::memory_order_release);
}

void WinAudioMidiEngine::select_buffer_size(int buffer_size) {
  std::lock_guard<std::mutex> lk(impl_->state_mutex);
  impl_->active_bs = std::clamp(buffer_size, 32, 2048);
  impl_->save_prefs_locked();
  impl_->rebuild_requested.store(true, std::memory_order_release);
}

void WinAudioMidiEngine::trigger_test_tone() {
  std::lock_guard<std::mutex> lk(impl_->state_mutex);
  impl_->test_tone_phase = 0.0;
  impl_->test_tone_samples_left.store(std::max(4000, impl_->active_sr / 2),
                                       std::memory_order_release);
}

void WinAudioMidiEngine::set_midi_input_enabled(int index, bool enabled) {
  std::lock_guard<std::mutex> lk(impl_->state_mutex);
  if (index < 0 || static_cast<size_t>(index) >= impl_->midi_devices.size()) return;
  auto& md = impl_->midi_devices[static_cast<size_t>(index)];
  if (!md) return;
  md->enabled = enabled;
  auto& dis = impl_->disabled_midi_names;
  dis.erase(std::remove(dis.begin(), dis.end(), md->name), dis.end());
  if (!enabled) dis.push_back(md->name);
  impl_->save_prefs_locked();
  impl_->enumerate_all_locked();
}

void WinAudioMidiEngine::refresh_devices() {
  std::lock_guard<std::mutex> lk(impl_->state_mutex);
  impl_->enumerate_all_locked();
}

}  // namespace rt_amp::standalone
