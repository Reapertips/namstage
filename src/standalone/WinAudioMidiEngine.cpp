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
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifndef AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM
#define AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM 0x80000000u
#endif
#ifndef AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY
#define AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY 0x08000000u
#endif
#ifndef AUDCLNT_E_BUFFER_SIZE_NOT_ALIGNED
#define AUDCLNT_E_BUFFER_SIZE_NOT_ALIGNED static_cast<HRESULT>(0x88890019L)
#endif

namespace rt_amp::standalone {
namespace {

enum class WinDriverType : int {
  kAsio = 0,
  kWasapiExclusive = 1,
  kWasapiShared = 2,
};

constexpr const char* kInputMutedId = "__none__";

// -----------------------------------------------------------------------------
// Clean-room Windows x64 ASIO 2.x COM ABI definitions (4-byte struct packing)
// -----------------------------------------------------------------------------
#pragma pack(push, 4)

using AsioBool = long;
using AsioError = long;
using AsioSampleType = long;

constexpr AsioError kAseOk = 0;
constexpr AsioError kAseSuccess = 0x3f4847a0L;

constexpr AsioSampleType kAsioStInt16Lsb = 16;
constexpr AsioSampleType kAsioStInt24Lsb = 17;
constexpr AsioSampleType kAsioStInt32Lsb = 18;
constexpr AsioSampleType kAsioStFloat32Lsb = 19;
constexpr AsioSampleType kAsioStFloat64Lsb = 20;
constexpr AsioSampleType kAsioStInt32Lsb16 = 24;
constexpr AsioSampleType kAsioStInt32Lsb18 = 25;
constexpr AsioSampleType kAsioStInt32Lsb20 = 26;
constexpr AsioSampleType kAsioStInt32Lsb24 = 27;

constexpr long kAsioSelectorSupported = 1;
constexpr long kAsioEngineVersion = 2;
constexpr long kAsioResetRequest = 3;
constexpr long kAsioBufferSizeChange = 4;
constexpr long kAsioResyncRequest = 5;
constexpr long kAsioLatenciesChanged = 6;
constexpr long kAsioSupportsTimeInfo = 7;

struct AsioSamples {
  unsigned long hi;
  unsigned long lo;
};

struct AsioTimeStamp {
  unsigned long hi;
  unsigned long lo;
};

struct AsioClockSource {
  long index;
  long associatedChannel;
  long associatedGroup;
  AsioBool isCurrentSource;
  char name[32];
};

struct AsioChannelInfo {
  long channel;
  AsioBool isInput;
  AsioBool isActive;
  long channelGroup;
  AsioSampleType type;
  char name[32];
};

struct AsioBufferInfo {
  AsioBool isInput;
  long channelNum;
  void* buffers[2];
};

struct AsioTimeInfo {
  double speed;
  AsioTimeStamp systemTime;
  AsioSamples samplePosition;
  double sampleRate;
  unsigned long flags;
  char reserved[12];
};

struct AsioTimeCode {
  double speed;
  AsioSamples timeCodeSamples;
  unsigned long flags;
  char future[64];
};

struct AsioTime {
  long reserved[4];
  AsioTimeInfo timeInfo;
  AsioTimeCode timeCode;
};

struct AsioCallbacks {
  void (*bufferSwitch)(long doubleBufferIndex, AsioBool directProcess);
  void (*sampleRateDidChange)(double sRate);
  long (*asioMessage)(long selector, long value, void* message, double* opt);
  AsioTime* (*bufferSwitchTimeInfo)(AsioTime* params, long doubleBufferIndex,
                                    AsioBool directProcess);
};

#pragma pack(pop)

// Standard Windows x64 IASIO COM vtable (inherits IUnknown: QueryInterface, AddRef, Release)
struct IAsio : public IUnknown {
  virtual AsioBool init(void* sysHandle) = 0;
  virtual void getDriverName(char* name) = 0;
  virtual long getDriverVersion() = 0;
  virtual void getErrorMessage(char* string) = 0;
  virtual AsioError start() = 0;
  virtual AsioError stop() = 0;
  virtual AsioError getChannels(long* numInputChannels, long* numOutputChannels) = 0;
  virtual AsioError getLatencies(long* inputLatency, long* outputLatency) = 0;
  virtual AsioError getBufferSize(long* minSize, long* maxSize, long* preferredSize,
                                  long* granularity) = 0;
  virtual AsioError canSampleRate(double sampleRate) = 0;
  virtual AsioError getSampleRate(double* sampleRate) = 0;
  virtual AsioError setSampleRate(double sampleRate) = 0;
  virtual AsioError getClockSources(AsioClockSource* clocks, long* numSources) = 0;
  virtual AsioError setClockSource(long reference) = 0;
  virtual AsioError getSamplePosition(AsioSamples* sPos, AsioTimeStamp* tStamp) = 0;
  virtual AsioError getChannelInfo(AsioChannelInfo* info) = 0;
  virtual AsioError createBuffers(AsioBufferInfo* bufferInfos, long numChannels, long bufferSize,
                                  AsioCallbacks* callbacks) = 0;
  virtual AsioError disposeBuffers() = 0;
  virtual AsioError controlPanel() = 0;
  virtual AsioError future(long selector, void* opt) = 0;
  virtual AsioError outputReady() = 0;
};

struct AudioDeviceInfo {
  std::string id;
  std::string name;
};

struct AsioDriverInfo {
  std::string clsid_str;
  CLSID clsid{};
  std::string name;
};

struct AsioInputOption {
  std::string label;
  int ch_l = -1;
  int ch_r = -1;
  bool is_stereo = false;
};

struct AsioOutputPair {
  std::string label;
  int ch_l = 0;
  int ch_r = 1;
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

std::wstring utf8_to_wide(const std::string& s) {
  if (s.empty()) return {};
  const int needed = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
  if (needed <= 1) return {};
  std::wstring out(static_cast<size_t>(needed - 1), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, out.data(), needed);
  return out;
}

std::string ascii_lower(std::string s) {
  for (char& c : s) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  }
  return s;
}

uint64_t steady_ms_now() noexcept {
  return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                   std::chrono::steady_clock::now().time_since_epoch())
                                   .count());
}

std::filesystem::path prefs_file_path() {
  const char* appdata = std::getenv("APPDATA");
  std::filesystem::path base =
      appdata ? std::filesystem::path(appdata) : std::filesystem::current_path();
  const auto dst = base / "Reapertips" / "NamStage" / "standalone_win_prefs.json";
  const auto legacy = base / "Reapertips" / "RT Amp" / "standalone_win_prefs.json";
  assets::migrate_legacy_file_if_missing(dst, legacy);
  return dst;
}

std::vector<AsioDriverInfo> enumerate_asio_drivers() {
  std::vector<AsioDriverInfo> out;
  HKEY root = nullptr;
  if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\ASIO", 0, KEY_READ, &root) != ERROR_SUCCESS ||
      !root) {
    return out;
  }

  DWORD idx = 0;
  wchar_t sub_name[256]{};
  for (;;) {
    DWORD sub_len = static_cast<DWORD>(std::size(sub_name));
    const LSTATUS st = RegEnumKeyExW(root, idx++, sub_name, &sub_len, nullptr, nullptr, nullptr,
                                     nullptr);
    if (st == ERROR_NO_MORE_ITEMS) break;
    if (st != ERROR_SUCCESS) continue;

    HKEY sub = nullptr;
    if (RegOpenKeyExW(root, sub_name, 0, KEY_READ, &sub) != ERROR_SUCCESS || !sub) continue;

    wchar_t clsid_buf[128]{};
    DWORD clsid_bytes = sizeof(clsid_buf);
    DWORD type = 0;
    const bool has_clsid =
        (RegQueryValueExW(sub, L"CLSID", nullptr, &type, reinterpret_cast<LPBYTE>(clsid_buf),
                          &clsid_bytes) == ERROR_SUCCESS) &&
        (type == REG_SZ || type == REG_EXPAND_SZ);

    wchar_t desc_buf[256]{};
    DWORD desc_bytes = sizeof(desc_buf);
    DWORD desc_type = 0;
    const bool has_desc =
        (RegQueryValueExW(sub, L"Description", nullptr, &desc_type,
                          reinterpret_cast<LPBYTE>(desc_buf), &desc_bytes) == ERROR_SUCCESS) &&
        (desc_type == REG_SZ || desc_type == REG_EXPAND_SZ) && desc_buf[0] != L'\0';

    RegCloseKey(sub);

    if (has_clsid) {
      CLSID clsid{};
      if (SUCCEEDED(CLSIDFromString(clsid_buf, &clsid))) {
        AsioDriverInfo info;
        info.clsid = clsid;
        info.clsid_str = wide_to_utf8(clsid_buf);
        info.name = has_desc ? wide_to_utf8(desc_buf) : wide_to_utf8(sub_name);
        if (info.name.empty()) info.name = wide_to_utf8(sub_name);
        out.push_back(std::move(info));
      }
    }
  }

  RegCloseKey(root);
  return out;
}

bool is_virtual_only_asio_name(const std::string& name) {
  const std::string lo = ascii_lower(name);
  return lo.find("rearoute") != std::string::npos || lo.find("vb-cable") != std::string::npos ||
         lo.find("voicemeeter") != std::string::npos;
}

bool is_float_format(const WAVEFORMATEX* fmt) noexcept {
  if (!fmt) return false;
  if (fmt->wFormatTag == WAVE_FORMAT_IEEE_FLOAT && fmt->wBitsPerSample == 32) return true;
  if (fmt->wFormatTag == WAVE_FORMAT_EXTENSIBLE && fmt->cbSize >= 22) {
    const auto* ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(fmt);
    return IsEqualGUID(ext->SubFormat, KSDATAFORMAT_SUBTYPE_IEEE_FLOAT) &&
           fmt->wBitsPerSample == 32;
  }
  return false;
}

bool is_pcm_format(const WAVEFORMATEX* fmt) noexcept {
  if (!fmt) return false;
  if (fmt->wFormatTag == WAVE_FORMAT_PCM) return true;
  if (fmt->wFormatTag == WAVE_FORMAT_EXTENSIBLE && fmt->cbSize >= 22) {
    const auto* ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(fmt);
    return IsEqualGUID(ext->SubFormat, KSDATAFORMAT_SUBTYPE_PCM);
  }
  return false;
}

float read_wasapi_sample(const BYTE* base, const WAVEFORMATEX* fmt, UINT32 frame, WORD ch) noexcept {
  const WORD nch = std::max<WORD>(1u, fmt->nChannels);
  const WORD c = std::min<WORD>(ch, static_cast<WORD>(nch - 1u));
  const size_t sample_idx = static_cast<size_t>(frame) * nch + c;
  if (is_float_format(fmt)) {
    return reinterpret_cast<const float*>(base)[sample_idx];
  }
  if (is_pcm_format(fmt)) {
    if (fmt->wBitsPerSample == 16) {
      return static_cast<float>(reinterpret_cast<const int16_t*>(base)[sample_idx]) / 32768.0f;
    }
    if (fmt->wBitsPerSample == 24) {
      const BYTE* p = base + sample_idx * 3u;
      int32_t v = static_cast<int32_t>(p[0]) | (static_cast<int32_t>(p[1]) << 8) |
                  (static_cast<int32_t>(p[2]) << 16);
      if (v & 0x00800000) v |= static_cast<int32_t>(0xFF000000u);
      return static_cast<float>(v) / 8388608.0f;
    }
    if (fmt->wBitsPerSample == 32) {
      return static_cast<float>(reinterpret_cast<const int32_t*>(base)[sample_idx]) /
             2147483648.0f;
    }
  }
  return 0.0f;
}

void write_wasapi_stereo_frame(BYTE* base, const WAVEFORMATEX* fmt, UINT32 frame, float l,
                               float r) noexcept {
  const WORD nch = std::max<WORD>(1u, fmt->nChannels);
  const size_t frame_base = static_cast<size_t>(frame) * nch;
  if (is_float_format(fmt)) {
    float* dst = reinterpret_cast<float*>(base) + frame_base;
    dst[0] = l;
    if (nch >= 2) dst[1] = r;
    for (WORD c = 2; c < nch; ++c) dst[c] = 0.0f;
    return;
  }
  if (is_pcm_format(fmt)) {
    if (fmt->wBitsPerSample == 16) {
      auto to16 = [](float v) -> int16_t {
        return static_cast<int16_t>(std::lround(std::clamp(v, -1.0f, 1.0f) * 32767.0f));
      };
      int16_t* dst = reinterpret_cast<int16_t*>(base) + frame_base;
      dst[0] = to16(l);
      if (nch >= 2) dst[1] = to16(r);
      for (WORD c = 2; c < nch; ++c) dst[c] = 0;
    } else if (fmt->wBitsPerSample == 24) {
      auto write24 = [](BYTE* p, float v) {
        const int32_t iv =
            static_cast<int32_t>(std::lround(std::clamp(v, -1.0f, 1.0f) * 8388607.0f));
        p[0] = static_cast<BYTE>(iv & 0xFF);
        p[1] = static_cast<BYTE>((iv >> 8) & 0xFF);
        p[2] = static_cast<BYTE>((iv >> 16) & 0xFF);
      };
      BYTE* dst = base + frame_base * 3u;
      write24(dst, l);
      if (nch >= 2) write24(dst + 3u, r);
      for (WORD c = 2; c < nch; ++c) {
        dst[c * 3u] = 0;
        dst[c * 3u + 1u] = 0;
        dst[c * 3u + 2u] = 0;
      }
    } else if (fmt->wBitsPerSample == 32) {
      auto to32 = [](float v) -> int32_t {
        const double clamped = std::clamp(static_cast<double>(v), -1.0, 1.0);
        return static_cast<int32_t>(std::llround(clamped * 2147483647.0));
      };
      int32_t* dst = reinterpret_cast<int32_t*>(base) + frame_base;
      dst[0] = to32(l);
      if (nch >= 2) dst[1] = to32(r);
      for (WORD c = 2; c < nch; ++c) dst[c] = 0;
    }
  }
}

void asio_read_channel(const void* src, AsioSampleType type, float* dst, long nframes) noexcept {
  if (!src || !dst || nframes <= 0) {
    if (dst && nframes > 0) std::memset(dst, 0, sizeof(float) * static_cast<size_t>(nframes));
    return;
  }
  switch (type) {
    case kAsioStFloat32Lsb:
      std::memcpy(dst, src, sizeof(float) * static_cast<size_t>(nframes));
      break;
    case kAsioStFloat64Lsb: {
      const auto* p = static_cast<const double*>(src);
      for (long i = 0; i < nframes; ++i) dst[i] = static_cast<float>(p[i]);
      break;
    }
    case kAsioStInt32Lsb: {
      const auto* p = static_cast<const int32_t*>(src);
      constexpr float kScale = 1.0f / 2147483648.0f;
      for (long i = 0; i < nframes; ++i) dst[i] = static_cast<float>(p[i]) * kScale;
      break;
    }
    case kAsioStInt24Lsb: {
      const auto* p = static_cast<const uint8_t*>(src);
      constexpr float kScale = 1.0f / 8388608.0f;
      for (long i = 0; i < nframes; ++i) {
        int32_t v = static_cast<int32_t>(p[0]) | (static_cast<int32_t>(p[1]) << 8) |
                    (static_cast<int32_t>(p[2]) << 16);
        if (v & 0x00800000) v |= static_cast<int32_t>(0xFF000000u);
        dst[i] = static_cast<float>(v) * kScale;
        p += 3;
      }
      break;
    }
    case kAsioStInt16Lsb: {
      const auto* p = static_cast<const int16_t*>(src);
      constexpr float kScale = 1.0f / 32768.0f;
      for (long i = 0; i < nframes; ++i) dst[i] = static_cast<float>(p[i]) * kScale;
      break;
    }
    case kAsioStInt32Lsb24: {
      const auto* p = static_cast<const int32_t*>(src);
      constexpr float kScale = 1.0f / 8388608.0f;
      for (long i = 0; i < nframes; ++i) dst[i] = static_cast<float>(p[i]) * kScale;
      break;
    }
    case kAsioStInt32Lsb20: {
      const auto* p = static_cast<const int32_t*>(src);
      constexpr float kScale = 1.0f / 524288.0f;
      for (long i = 0; i < nframes; ++i) dst[i] = static_cast<float>(p[i]) * kScale;
      break;
    }
    case kAsioStInt32Lsb18: {
      const auto* p = static_cast<const int32_t*>(src);
      constexpr float kScale = 1.0f / 131072.0f;
      for (long i = 0; i < nframes; ++i) dst[i] = static_cast<float>(p[i]) * kScale;
      break;
    }
    case kAsioStInt32Lsb16: {
      const auto* p = static_cast<const int32_t*>(src);
      constexpr float kScale = 1.0f / 32768.0f;
      for (long i = 0; i < nframes; ++i) dst[i] = static_cast<float>(p[i]) * kScale;
      break;
    }
    default:
      std::memset(dst, 0, sizeof(float) * static_cast<size_t>(nframes));
      break;
  }
}

void asio_write_channel(void* dst, AsioSampleType type, const float* src, long nframes) noexcept {
  if (!dst || !src || nframes <= 0) return;
  switch (type) {
    case kAsioStFloat32Lsb:
      std::memcpy(dst, src, sizeof(float) * static_cast<size_t>(nframes));
      break;
    case kAsioStFloat64Lsb: {
      auto* p = static_cast<double*>(dst);
      for (long i = 0; i < nframes; ++i) p[i] = static_cast<double>(src[i]);
      break;
    }
    case kAsioStInt32Lsb: {
      auto* p = static_cast<int32_t*>(dst);
      for (long i = 0; i < nframes; ++i) {
        const double c = std::clamp(static_cast<double>(src[i]), -1.0, 1.0);
        p[i] = static_cast<int32_t>(std::llround(c * 2147483647.0));
      }
      break;
    }
    case kAsioStInt24Lsb: {
      auto* p = static_cast<uint8_t*>(dst);
      for (long i = 0; i < nframes; ++i) {
        const int32_t v =
            static_cast<int32_t>(std::lround(std::clamp(src[i], -1.0f, 1.0f) * 8388607.0f));
        p[0] = static_cast<uint8_t>(v & 0xFF);
        p[1] = static_cast<uint8_t>((v >> 8) & 0xFF);
        p[2] = static_cast<uint8_t>((v >> 16) & 0xFF);
        p += 3;
      }
      break;
    }
    case kAsioStInt16Lsb: {
      auto* p = static_cast<int16_t*>(dst);
      for (long i = 0; i < nframes; ++i) {
        p[i] = static_cast<int16_t>(std::lround(std::clamp(src[i], -1.0f, 1.0f) * 32767.0f));
      }
      break;
    }
    case kAsioStInt32Lsb24: {
      auto* p = static_cast<int32_t*>(dst);
      for (long i = 0; i < nframes; ++i) {
        p[i] = static_cast<int32_t>(std::lround(std::clamp(src[i], -1.0f, 1.0f) * 8388607.0f));
      }
      break;
    }
    case kAsioStInt32Lsb20: {
      auto* p = static_cast<int32_t*>(dst);
      for (long i = 0; i < nframes; ++i) {
        p[i] = static_cast<int32_t>(std::lround(std::clamp(src[i], -1.0f, 1.0f) * 524287.0f));
      }
      break;
    }
    case kAsioStInt32Lsb18: {
      auto* p = static_cast<int32_t*>(dst);
      for (long i = 0; i < nframes; ++i) {
        p[i] = static_cast<int32_t>(std::lround(std::clamp(src[i], -1.0f, 1.0f) * 131071.0f));
      }
      break;
    }
    case kAsioStInt32Lsb16: {
      auto* p = static_cast<int32_t*>(dst);
      for (long i = 0; i < nframes; ++i) {
        p[i] = static_cast<int32_t>(std::lround(std::clamp(src[i], -1.0f, 1.0f) * 32767.0f));
      }
      break;
    }
    default:
      break;
  }
}

WAVEFORMATEXTENSIBLE make_wasapi_ext_format(DWORD sr, WORD channels, WORD bits_per_sample,
                                            WORD valid_bits, bool is_float) noexcept {
  WAVEFORMATEXTENSIBLE w{};
  w.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
  w.Format.nChannels = channels;
  w.Format.nSamplesPerSec = sr;
  w.Format.wBitsPerSample = bits_per_sample;
  w.Format.nBlockAlign = static_cast<WORD>(channels * (bits_per_sample / 8));
  w.Format.nAvgBytesPerSec = sr * w.Format.nBlockAlign;
  w.Format.cbSize = 22;
  w.Samples.wValidBitsPerSample = valid_bits;
  w.dwChannelMask = (channels == 1) ? SPEAKER_FRONT_CENTER
                                    : (SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT);
  w.SubFormat = is_float ? KSDATAFORMAT_SUBTYPE_IEEE_FLOAT : KSDATAFORMAT_SUBTYPE_PCM;
  return w;
}

bool pick_exclusive_format(IAudioClient* client, DWORD wanted_sr, DWORD mix_sr, WORD mix_ch,
                           WAVEFORMATEXTENSIBLE& out_fmt) {
  if (!client) return false;
  const std::array<DWORD, 2> rates = {wanted_sr, mix_sr};
  const WORD ch = (mix_ch == 1u) ? 1u : 2u;
  struct Spec {
    WORD bits;
    WORD valid;
    bool is_float;
  };
  static constexpr std::array<Spec, 4> kSpecs = {{
      {32, 32, true},
      {32, 24, false},
      {24, 24, false},
      {16, 16, false},
  }};

  for (size_t ri = 0; ri < rates.size(); ++ri) {
    if (ri == 1 && rates[1] == rates[0]) continue;
    if (rates[ri] < 8000u) continue;
    for (const auto& sp : kSpecs) {
      WAVEFORMATEXTENSIBLE cand =
          make_wasapi_ext_format(rates[ri], ch, sp.bits, sp.valid, sp.is_float);
      if (client->IsFormatSupported(AUDCLNT_SHAREMODE_EXCLUSIVE,
                                    reinterpret_cast<const WAVEFORMATEX*>(&cand), nullptr) ==
          S_OK) {
        out_fmt = cand;
        return true;
      }
    }
  }
  return false;
}

struct ScopedComInit {
  bool should_uninit = false;
  explicit ScopedComInit(DWORD coinit = COINIT_APARTMENTTHREADED) noexcept {
    const HRESULT hr = CoInitializeEx(nullptr, coinit);
    should_uninit = (hr == S_OK || hr == S_FALSE);
  }
  ~ScopedComInit() noexcept {
    if (should_uninit) CoUninitialize();
  }
};

std::string format_stereo_pair_label(const std::string& a, const std::string& b) {
  if (a.empty()) return b;
  if (b.empty() || a == b) return a;
  size_t prefix = 0;
  const size_t min_len = std::min(a.size(), b.size());
  while (prefix < min_len && a[prefix] == b[prefix]) ++prefix;
  // Trim prefix back to a clean token boundary if we split inside a word/number
  while (prefix > 0 && a[prefix - 1] != ' ' && a[prefix - 1] != '-' && a[prefix - 1] != '_' &&
         a[prefix - 1] != '(' && a[prefix - 1] != '>') {
    --prefix;
  }
  if (prefix >= 4u && prefix < b.size()) {
    return a + " / " + b.substr(prefix);
  }
  return a + " / " + b;
}

std::vector<AudioDeviceInfo> enumerate_wasapi_endpoints(EDataFlow flow) {
  ScopedComInit com;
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
          if (SUCCEEDED(store->GetValue(PKEY_Device_FriendlyName, &pv)) && pv.vt == VT_LPWSTR &&
              pv.pwszVal) {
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
  ScopedComInit com;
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

IMMDevice* open_wasapi_device_by_id(const std::string& id, EDataFlow flow) {
  IMMDeviceEnumerator* enumerator = nullptr;
  if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                              __uuidof(IMMDeviceEnumerator),
                              reinterpret_cast<void**>(&enumerator))) ||
      !enumerator) {
    return nullptr;
  }
  IMMDevice* dev = nullptr;
  if (!id.empty() && id != kInputMutedId) {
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

bool initialize_wasapi_exclusive_client(IMMDevice* dev, const WAVEFORMATEX* fmt,
                                        REFERENCE_TIME req_hns, IAudioClient*& out_client,
                                        HANDLE event_handle, UINT32& out_frames) {
  out_client = nullptr;
  out_frames = 0;
  if (!dev || !fmt || !event_handle) return false;

  IAudioClient* client = nullptr;
  if (FAILED(dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                           reinterpret_cast<void**>(&client))) ||
      !client) {
    return false;
  }

  REFERENCE_TIME def_period = 0;
  REFERENCE_TIME min_period = 0;
  client->GetDevicePeriod(&def_period, &min_period);
  REFERENCE_TIME hns = std::max(req_hns, min_period);
  if (hns <= 0) hns = (min_period > 0) ? min_period : 30000;

  HRESULT hr = client->Initialize(AUDCLNT_SHAREMODE_EXCLUSIVE, AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                                  hns, hns, fmt, nullptr);
  if (hr == AUDCLNT_E_BUFFER_SIZE_NOT_ALIGNED) {
    UINT32 aligned_frames = 0;
    if (SUCCEEDED(client->GetBufferSize(&aligned_frames)) && aligned_frames > 0) {
      const REFERENCE_TIME aligned_hns = static_cast<REFERENCE_TIME>(
          (10000.0 * 1000.0 / static_cast<double>(fmt->nSamplesPerSec) *
           static_cast<double>(aligned_frames)) +
          0.5);
      client->Release();
      client = nullptr;
      if (SUCCEEDED(dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                  reinterpret_cast<void**>(&client))) &&
          client) {
        hr = client->Initialize(AUDCLNT_SHAREMODE_EXCLUSIVE, AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                                aligned_hns, aligned_hns, fmt, nullptr);
      } else {
        return false;
      }
    }
  }

  if (FAILED(hr) || FAILED(client->SetEventHandle(event_handle)) ||
      FAILED(client->GetBufferSize(&out_frames)) || out_frames == 0) {
    client->Release();
    return false;
  }
  out_client = client;
  return true;
}

bool initialize_wasapi_shared_low_latency(IMMDevice* dev, int wanted_bs, HANDLE event_handle,
                                          bool want_event, IAudioClient*& out_client,
                                          WAVEFORMATEX*& out_fmt, UINT32& out_buf_frames,
                                          UINT32& out_period_frames, bool& out_event_mode,
                                          DWORD force_sr = 0) {
  out_client = nullptr;
  out_fmt = nullptr;
  out_buf_frames = 0;
  out_period_frames = 0;
  out_event_mode = false;
  if (!dev) return false;

  // Try IAudioClient3 low-latency shared mode first (Windows 10/11) when sample rate matches mix
  IAudioClient3* client3 = nullptr;
  if (force_sr == 0 &&
      SUCCEEDED(dev->Activate(__uuidof(IAudioClient3), CLSCTX_ALL, nullptr,
                              reinterpret_cast<void**>(&client3))) &&
      client3) {
    WAVEFORMATEX* mix_fmt = nullptr;
    if (SUCCEEDED(client3->GetMixFormat(&mix_fmt)) && mix_fmt) {
      UINT32 def_p = 0, fund_p = 0, min_p = 0, max_p = 0;
      if (SUCCEEDED(client3->GetSharedModeEnginePeriod(mix_fmt, &def_p, &fund_p, &min_p, &max_p)) &&
          min_p > 0 && fund_p > 0) {
        UINT32 target = static_cast<UINT32>(std::clamp(wanted_bs, static_cast<int>(min_p),
                                                       static_cast<int>(std::max(min_p, max_p))));
        // Round target to a valid multiple of fundamental period
        const UINT32 rem = (target - min_p) % fund_p;
        if (rem != 0) {
          target = std::min(max_p, target + (fund_p - rem));
        }
        const DWORD flags = (want_event && event_handle) ? AUDCLNT_STREAMFLAGS_EVENTCALLBACK : 0u;
        HRESULT hr = client3->InitializeSharedAudioStream(flags, target, mix_fmt, nullptr);
        if (SUCCEEDED(hr) && (!want_event || !event_handle ||
                              SUCCEEDED(client3->SetEventHandle(event_handle)))) {
          if (SUCCEEDED(client3->GetBufferSize(&out_buf_frames)) && out_buf_frames > 0) {
            out_client = client3;  // IAudioClient3 inherits IAudioClient
            out_fmt = mix_fmt;
            out_period_frames = target;
            out_event_mode = (want_event && event_handle != nullptr);
            return true;
          }
        }
      }
      CoTaskMemFree(mix_fmt);
    }
    client3->Release();
  }

  // Fallback: standard IAudioClient shared mode (with AUTOCONVERTPCM if rate override requested)
  IAudioClient* client = nullptr;
  if (FAILED(dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                           reinterpret_cast<void**>(&client))) ||
      !client) {
    return false;
  }
  WAVEFORMATEX* mix_fmt = nullptr;
  if (FAILED(client->GetMixFormat(&mix_fmt)) || !mix_fmt) {
    client->Release();
    return false;
  }

  DWORD extra_flags = 0;
  if (force_sr > 0 && mix_fmt->nSamplesPerSec != force_sr) {
    mix_fmt->nSamplesPerSec = force_sr;
    mix_fmt->nAvgBytesPerSec = force_sr * mix_fmt->nBlockAlign;
    extra_flags |= (AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY);
  }

  REFERENCE_TIME def_period = 0;
  REFERENCE_TIME min_period = 0;
  client->GetDevicePeriod(&def_period, &min_period);
  const REFERENCE_TIME req_dur =
      (def_period > 0) ? def_period
                       : static_cast<REFERENCE_TIME>(
                             (static_cast<double>(wanted_bs) * 10000000.0) /
                             std::max(8000.0, static_cast<double>(mix_fmt->nSamplesPerSec)));

  HRESULT hr = E_FAIL;
  if (want_event && event_handle) {
    hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED,
                            AUDCLNT_STREAMFLAGS_EVENTCALLBACK | extra_flags, req_dur, 0, mix_fmt,
                            nullptr);
    if (SUCCEEDED(hr) && SUCCEEDED(client->SetEventHandle(event_handle))) {
      out_event_mode = true;
    } else {
      client->Release();
      client = nullptr;
      if (FAILED(dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                               reinterpret_cast<void**>(&client))) ||
          !client) {
        CoTaskMemFree(mix_fmt);
        return false;
      }
      hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, extra_flags, req_dur, 0, mix_fmt, nullptr);
    }
  } else {
    hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, extra_flags, req_dur, 0, mix_fmt, nullptr);
  }

  if (FAILED(hr) || FAILED(client->GetBufferSize(&out_buf_frames)) || out_buf_frames == 0) {
    CoTaskMemFree(mix_fmt);
    client->Release();
    return false;
  }

  const UINT32 def_frames =
      (def_period > 0)
          ? static_cast<UINT32>(std::llround(static_cast<double>(def_period) *
                                             static_cast<double>(mix_fmt->nSamplesPerSec) /
                                             10000000.0))
          : out_buf_frames;
  out_period_frames = std::clamp<UINT32>(def_frames, 32u, out_buf_frames);
  out_client = client;
  out_fmt = mix_fmt;
  return true;
}

}  // namespace

struct WinAudioMidiEngine::Impl {
  const clap_plugin_t* plugin = nullptr;
  std::atomic<void*> parent_hwnd{nullptr};

  mutable std::mutex state_mutex;

  // Available driver modes: 0=ASIO, 1=WASAPI (Exclusive), 2=WASAPI (Shared)
  std::vector<std::string> driver_names{"ASIO", "WASAPI (Exclusive)", "WASAPI (Shared)"};
  WinDriverType driver_type = WinDriverType::kWasapiExclusive;

  // ASIO inventory & active state
  std::vector<AsioDriverInfo> asio_drivers;
  int active_asio_idx = -1;
  std::string saved_asio_clsid;
  std::vector<AsioInputOption> asio_input_options;
  int active_asio_in_opt = -1;  // -1 = None (Muted)
  std::vector<AsioOutputPair> asio_output_pairs;
  int active_asio_out_pair = 0;
  bool asio_buf_managed_by_driver = false;
  std::vector<int> asio_sample_rates{44100, 48000, 96000};
  std::vector<int> asio_buffer_sizes{64, 128, 256, 512};

  // WASAPI inventory & active state
  std::vector<AudioDeviceInfo> wasapi_inputs;
  std::vector<AudioDeviceInfo> wasapi_outputs;
  std::vector<std::string> wasapi_input_channels{"Input 1 (Mono)", "Input 2 (Mono)",
                                                 "Input 1-2 (Stereo)"};
  int active_wasapi_in_idx = -1;  // -1 = None (Muted)
  int active_wasapi_out_idx = -1;
  int active_wasapi_in_ch = 0;
  std::string saved_wasapi_in_id;
  std::string saved_wasapi_out_id;

  // Common sample rate / buffer / latency state
  int wanted_sr = 48000;
  int wanted_bs = 128;
  int actual_sr = 48000;
  int actual_bs = 128;
  float reported_latency_ms = 0.0f;
  std::string status_note;

  bool audio_setup_completed = false;
  std::string last_preset_id;
  std::vector<std::string> disabled_midi_names;
  std::vector<std::unique_ptr<MidiDeviceInfo>> midi_devices;

  // Threading & control signals
  std::atomic<bool> running{false};
  std::atomic<bool> rebuild_requested{false};
  std::atomic<bool> control_panel_requested{false};
  std::atomic<bool> asio_reset_requested{false};
  std::atomic<bool> asio_latencies_dirty{false};
  std::atomic<int> rt_wasapi_in_ch{0};
  std::atomic<float> raw_input_peak{0.0f};
  std::atomic<int> test_tone_samples_left{0};
  std::atomic<int> test_tone_total_samples{1};
  double test_tone_phase = 0.0;
  HANDLE wake_event = nullptr;
  std::thread audio_thread;

  // Live ASIO RT callback state (only touched by ASIO RT thread while active, configured before start())
  IAsio* rt_asio_drv = nullptr;
  bool rt_asio_output_ready = false;
  long rt_asio_buf_size = 128;
  double rt_asio_sr = 48000.0;
  int rt_asio_in_buf_l = -1;
  int rt_asio_in_buf_r = -1;
  int rt_asio_out_buf_l = -1;
  int rt_asio_out_buf_r = -1;
  AsioSampleType rt_asio_in_type_l = kAsioStInt32Lsb;
  AsioSampleType rt_asio_in_type_r = kAsioStInt32Lsb;
  AsioSampleType rt_asio_out_type_l = kAsioStInt32Lsb;
  AsioSampleType rt_asio_out_type_r = kAsioStInt32Lsb;
  std::vector<AsioBufferInfo> rt_asio_buf_infos;
  std::vector<float> rt_asio_in_l;
  std::vector<float> rt_asio_in_r;
  std::vector<float> rt_asio_out_l;
  std::vector<float> rt_asio_out_r;
  int64_t rt_steady_samples = 0;

  static inline std::atomic<const clap_plugin_t*> g_active_plugin_for_midi{nullptr};
  static inline std::atomic<Impl*> g_active_asio_impl{nullptr};

  void signal_wake() noexcept {
    if (wake_event) SetEvent(wake_event);
  }

  static void CALLBACK midi_in_callback(HMIDIIN /*hMidiIn*/, UINT wMsg, DWORD_PTR dwInstance,
                                        DWORD_PTR dwParam1, DWORD_PTR /*dwParam2*/) {
    if (wMsg != MIM_DATA) return;
    auto* entry = reinterpret_cast<MidiDeviceInfo*>(dwInstance);
    if (!entry || !entry->enabled) return;
    entry->last_msg_ms.store(steady_ms_now(), std::memory_order_relaxed);
    const uint8_t status = static_cast<uint8_t>(dwParam1 & 0xFFu);
    const uint8_t d1 = static_cast<uint8_t>((dwParam1 >> 8) & 0x7Fu);
    const uint8_t d2 = static_cast<uint8_t>((dwParam1 >> 16) & 0x7Fu);
    if (const clap_plugin_t* plug = g_active_plugin_for_midi.load(std::memory_order_acquire)) {
      rt_amp::push_external_midi_message(plug, status, d1, d2);
    }
  }

  // Static ASIO callbacks
  static void asio_buffer_switch(long double_buf_idx, AsioBool /*direct_process*/) {
    Impl* self = g_active_asio_impl.load(std::memory_order_acquire);
    if (!self || !self->plugin || !self->rt_asio_drv) return;
    const int bi = (double_buf_idx == 0) ? 0 : 1;
    const long n = self->rt_asio_buf_size;
    if (n <= 0 || static_cast<size_t>(n) > self->rt_asio_in_l.size()) return;

    float* in_l = self->rt_asio_in_l.data();
    float* in_r = self->rt_asio_in_r.data();
    float* out_l = self->rt_asio_out_l.data();
    float* out_r = self->rt_asio_out_r.data();

    if (self->rt_asio_in_buf_l >= 0 &&
        static_cast<size_t>(self->rt_asio_in_buf_l) < self->rt_asio_buf_infos.size()) {
      asio_read_channel(
          self->rt_asio_buf_infos[static_cast<size_t>(self->rt_asio_in_buf_l)].buffers[bi],
          self->rt_asio_in_type_l, in_l, n);
      if (self->rt_asio_in_buf_r >= 0 &&
          static_cast<size_t>(self->rt_asio_in_buf_r) < self->rt_asio_buf_infos.size()) {
        asio_read_channel(
            self->rt_asio_buf_infos[static_cast<size_t>(self->rt_asio_in_buf_r)].buffers[bi],
            self->rt_asio_in_type_r, in_r, n);
      } else {
        std::memcpy(in_r, in_l, sizeof(float) * static_cast<size_t>(n));
      }
      float pk = 0.0f;
      for (long i = 0; i < n; ++i) {
        const float a = std::max(std::abs(in_l[i]), std::abs(in_r[i]));
        if (a > pk) pk = a;
      }
      const float prev = self->raw_input_peak.load(std::memory_order_relaxed);
      self->raw_input_peak.store(std::max(pk, prev * 0.85f), std::memory_order_relaxed);
    } else {
      std::memset(in_l, 0, sizeof(float) * static_cast<size_t>(n));
      std::memset(in_r, 0, sizeof(float) * static_cast<size_t>(n));
      self->raw_input_peak.store(0.0f, std::memory_order_relaxed);
    }

    self->process_plugin_and_test_tone(in_l, in_r, out_l, out_r, static_cast<uint32_t>(n),
                                       self->rt_asio_sr);

    if (self->rt_asio_out_buf_l >= 0 &&
        static_cast<size_t>(self->rt_asio_out_buf_l) < self->rt_asio_buf_infos.size()) {
      asio_write_channel(
          self->rt_asio_buf_infos[static_cast<size_t>(self->rt_asio_out_buf_l)].buffers[bi],
          self->rt_asio_out_type_l, out_l, n);
    }
    if (self->rt_asio_out_buf_r >= 0 &&
        static_cast<size_t>(self->rt_asio_out_buf_r) < self->rt_asio_buf_infos.size()) {
      asio_write_channel(
          self->rt_asio_buf_infos[static_cast<size_t>(self->rt_asio_out_buf_r)].buffers[bi],
          self->rt_asio_out_type_r, out_r, n);
    }
    if (self->rt_asio_output_ready) {
      self->rt_asio_drv->outputReady();
    }
  }

  static AsioTime* asio_buffer_switch_time_info(AsioTime* params, long double_buf_idx,
                                                AsioBool direct_process) {
    asio_buffer_switch(double_buf_idx, direct_process);
    return params;
  }

  static void asio_sample_rate_changed(double s_rate) {
    if (Impl* self = g_active_asio_impl.load(std::memory_order_acquire)) {
      if (s_rate >= 8000.0 && s_rate <= 384000.0) {
        self->asio_reset_requested.store(true, std::memory_order_release);
        self->signal_wake();
      }
    }
  }

  static long asio_message(long selector, long value, void* /*message*/, double* /*opt*/) {
    Impl* self = g_active_asio_impl.load(std::memory_order_acquire);
    switch (selector) {
      case kAsioSelectorSupported:
        return (value == kAsioEngineVersion || value == kAsioResetRequest ||
                value == kAsioBufferSizeChange || value == kAsioResyncRequest ||
                value == kAsioLatenciesChanged || value == kAsioSupportsTimeInfo)
                   ? 1L
                   : 0L;
      case kAsioEngineVersion:
        return 2L;
      case kAsioResetRequest:
      case kAsioBufferSizeChange:
        if (self) {
          self->asio_reset_requested.store(true, std::memory_order_release);
          self->signal_wake();
        }
        return 1L;
      case kAsioResyncRequest:
        return 1L;
      case kAsioLatenciesChanged:
        if (self) {
          self->asio_latencies_dirty.store(true, std::memory_order_release);
          self->signal_wake();
        }
        return 1L;
      case kAsioSupportsTimeInfo:
        return 1L;
      default:
        return 0L;
    }
  }

  void process_plugin_and_test_tone(const float* in_l, const float* in_r, float* out_l,
                                    float* out_r, uint32_t nframes, double host_sr) noexcept {
    static auto in_ev_size = [](const clap_input_events_t*) -> uint32_t { return 0u; };
    static auto in_ev_get = [](const clap_input_events_t*, uint32_t) -> const clap_event_header_t* {
      return nullptr;
    };
    static auto out_ev_push = [](const clap_output_events_t*, const clap_event_header_t*) -> bool {
      return true;
    };
    static const clap_input_events_t kEvIn{nullptr, in_ev_size, in_ev_get};
    static const clap_output_events_t kEvOut{nullptr, out_ev_push};

    float* ins[2] = {const_cast<float*>(in_l), const_cast<float*>(in_r)};
    float* outs[2] = {out_l, out_r};
    clap_audio_buffer_t ab_in{};
    ab_in.data32 = ins;
    ab_in.channel_count = 2u;
    clap_audio_buffer_t ab_out{};
    ab_out.data32 = outs;
    ab_out.channel_count = 2u;
    clap_process_t proc{};
    proc.steady_time = rt_steady_samples;
    proc.frames_count = nframes;
    proc.audio_inputs = &ab_in;
    proc.audio_inputs_count = 1u;
    proc.audio_outputs = &ab_out;
    proc.audio_outputs_count = 1u;
    proc.in_events = &kEvIn;
    proc.out_events = &kEvOut;
    rt_steady_samples += static_cast<int64_t>(nframes);
    plugin->process(plugin, &proc);

    int left = test_tone_samples_left.load(std::memory_order_relaxed);
    if (left > 0) {
      const int total = std::max(1, test_tone_total_samples.load(std::memory_order_relaxed));
      const double sr_safe = std::max(8000.0, host_sr);
      const double inc = 2.0 * 3.14159265358979323846 * 440.0 / sr_safe;
      const int fade = std::max(1, static_cast<int>(0.015 * sr_safe));
      for (uint32_t i = 0; i < nframes && left > 0; ++i, --left) {
        const int elapsed = total - left;
        double env = 1.0;
        if (elapsed < fade) {
          env = static_cast<double>(elapsed) / static_cast<double>(fade);
        } else if (left < fade) {
          env = static_cast<double>(left) / static_cast<double>(fade);
        }
        const float s = static_cast<float>(0.14 * env * std::sin(test_tone_phase));
        test_tone_phase += inc;
        out_l[i] += s;
        out_r[i] += s;
      }
      test_tone_samples_left.store(left, std::memory_order_relaxed);
    }
  }

  void load_prefs() {
    std::error_code ec;
    const auto p = prefs_file_path();
    if (!std::filesystem::exists(p, ec)) {
      audio_setup_completed = false;
      return;
    }
    std::ifstream in(p);
    if (!in.is_open()) {
      audio_setup_completed = false;
      return;
    }
    const nlohmann::json j = nlohmann::json::parse(in, nullptr, false);
    if (!j.is_object()) {
      audio_setup_completed = false;
      return;
    }

    const int drv = j.value("driver_type", -1);
    if (drv >= 0 && drv <= 2) {
      driver_type = static_cast<WinDriverType>(drv);
    }
    saved_asio_clsid = j.value("asio_clsid", std::string{});
    active_asio_in_opt = j.value("asio_in_channel", -1);
    active_asio_out_pair = std::max(0, j.value("asio_out_pair", 0));

    saved_wasapi_in_id = j.value("input_id", std::string{});
    saved_wasapi_out_id = j.value("output_id", std::string{});
    active_wasapi_in_ch = std::clamp(j.value("input_channel", 0), 0, 7);
    rt_wasapi_in_ch.store(active_wasapi_in_ch, std::memory_order_relaxed);
    wanted_sr = std::clamp(j.value("sample_rate", 48000), 44100, 192000);
    wanted_bs = std::clamp(j.value("buffer_size", 128), 16, 2048);
    actual_sr = wanted_sr;
    actual_bs = wanted_bs;
    last_preset_id = j.value("last_preset_id", std::string{});
    // Upgrade path: pre-v1.0.4 prefs had no "audio_setup_completed" key -> prompt once so user
    // picks ASIO / WASAPI Exclusive and confirms their input safely.
    audio_setup_completed = j.value("audio_setup_completed", false);
    if (!audio_setup_completed) {
      saved_wasapi_in_id = kInputMutedId;
      active_asio_in_opt = -1;
    }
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
        {"version", 2},
        {"driver_type", static_cast<int>(driver_type)},
        {"asio_clsid", saved_asio_clsid},
        {"asio_in_channel", active_asio_in_opt},
        {"asio_out_pair", active_asio_out_pair},
        {"input_id", saved_wasapi_in_id},
        {"output_id", saved_wasapi_out_id},
        {"input_channel", active_wasapi_in_ch},
        {"sample_rate", wanted_sr},
        {"buffer_size", wanted_bs},
        {"audio_setup_completed", audio_setup_completed},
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

  void enumerate_all_locked(bool is_initial_boot) {
    asio_drivers = enumerate_asio_drivers();
    wasapi_inputs = enumerate_wasapi_endpoints(eCapture);
    wasapi_outputs = enumerate_wasapi_endpoints(eRender);

    // On first launch, choose best default driver:
    // Prefer ASIO if a real hardware ASIO driver is installed (EVO8, Focusrite, Tandem, GX-100);
    // otherwise default to WASAPI (Exclusive) for low latency out of the box.
    if (is_initial_boot && !audio_setup_completed) {
      int hw_asio_idx = -1;
      for (size_t i = 0; i < asio_drivers.size(); ++i) {
        if (!is_virtual_only_asio_name(asio_drivers[i].name)) {
          hw_asio_idx = static_cast<int>(i);
          break;
        }
      }
      if (hw_asio_idx >= 0) {
        driver_type = WinDriverType::kAsio;
        active_asio_idx = hw_asio_idx;
        saved_asio_clsid = asio_drivers[static_cast<size_t>(hw_asio_idx)].clsid_str;
      } else {
        driver_type = WinDriverType::kWasapiExclusive;
      }
    }

    // Resolve ASIO driver index
    active_asio_idx = -1;
    if (!asio_drivers.empty()) {
      for (size_t i = 0; i < asio_drivers.size(); ++i) {
        if (!saved_asio_clsid.empty() && asio_drivers[i].clsid_str == saved_asio_clsid) {
          active_asio_idx = static_cast<int>(i);
          break;
        }
      }
      if (active_asio_idx < 0) {
        // Prefer non-virtual ASIO driver if available
        for (size_t i = 0; i < asio_drivers.size(); ++i) {
          if (!is_virtual_only_asio_name(asio_drivers[i].name)) {
            active_asio_idx = static_cast<int>(i);
            break;
          }
        }
        if (active_asio_idx < 0) active_asio_idx = 0;
        saved_asio_clsid = asio_drivers[static_cast<size_t>(active_asio_idx)].clsid_str;
      }
    }

    // Resolve WASAPI output device
    const std::string def_out = default_wasapi_endpoint_id(eRender, eConsole);
    active_wasapi_out_idx = -1;
    for (size_t i = 0; i < wasapi_outputs.size(); ++i) {
      if (!saved_wasapi_out_id.empty() && wasapi_outputs[i].id == saved_wasapi_out_id) {
        active_wasapi_out_idx = static_cast<int>(i);
        break;
      }
    }
    if (active_wasapi_out_idx < 0) {
      for (size_t i = 0; i < wasapi_outputs.size(); ++i) {
        if (wasapi_outputs[i].id == def_out) {
          active_wasapi_out_idx = static_cast<int>(i);
          break;
        }
      }
    }
    if (active_wasapi_out_idx < 0 && !wasapi_outputs.empty()) active_wasapi_out_idx = 0;

    // Resolve WASAPI input device: ALWAYS start muted (-1) on first launch to prevent feedback!
    if (!audio_setup_completed || saved_wasapi_in_id == kInputMutedId || saved_wasapi_in_id.empty()) {
      active_wasapi_in_idx = -1;
      if (!audio_setup_completed) {
        saved_wasapi_in_id = kInputMutedId;
        active_asio_in_opt = -1;
      }
    } else {
      active_wasapi_in_idx = -1;
      for (size_t i = 0; i < wasapi_inputs.size(); ++i) {
        if (wasapi_inputs[i].id == saved_wasapi_in_id) {
          active_wasapi_in_idx = static_cast<int>(i);
          break;
        }
      }
      // If previously saved interface was unplugged, stay safely muted instead of grabbing laptop mic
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
      md->enabled = std::find(disabled_midi_names.begin(), disabled_midi_names.end(), md->name) ==
                    disabled_midi_names.end();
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

  void run_asio_session() {
    CLSID clsid{};
    std::string drv_name;
    int req_sr = 48000;
    int req_bs = 128;
    int sel_in_opt = -1;
    int sel_out_pair = 0;
    {
      std::lock_guard<std::mutex> lk(state_mutex);
      if (active_asio_idx < 0 || static_cast<size_t>(active_asio_idx) >= asio_drivers.size()) {
        status_note = "No ASIO drivers found. Select WASAPI Exclusive or install an ASIO driver.";
        reported_latency_ms = 0.0f;
        asio_input_options.clear();
        asio_output_pairs.clear();
        return;
      }
      clsid = asio_drivers[static_cast<size_t>(active_asio_idx)].clsid;
      drv_name = asio_drivers[static_cast<size_t>(active_asio_idx)].name;
      req_sr = wanted_sr;
      req_bs = wanted_bs;
      sel_in_opt = active_asio_in_opt;
      sel_out_pair = active_asio_out_pair;
      status_note.clear();
    }

    IAsio* drv = nullptr;
    HRESULT hr = CoCreateInstance(clsid, nullptr, CLSCTX_INPROC_SERVER, clsid,
                                  reinterpret_cast<void**>(&drv));
    if (FAILED(hr) || !drv) {
      std::lock_guard<std::mutex> lk(state_mutex);
      status_note = "Could not load ASIO driver (" + drv_name + ").";
      reported_latency_ms = 0.0f;
      return;
    }

    HWND sys_hwnd = static_cast<HWND>(parent_hwnd.load(std::memory_order_acquire));
    if (!sys_hwnd) sys_hwnd = GetDesktopWindow();
    if (!drv->init(sys_hwnd)) {
      char err_buf[128]{};
      drv->getErrorMessage(err_buf);
      drv->Release();
      std::lock_guard<std::mutex> lk(state_mutex);
      status_note = err_buf[0] ? std::string("ASIO: ") + err_buf
                               : ("ASIO driver failed to initialize (" + drv_name + ").");
      reported_latency_ms = 0.0f;
      return;
    }

    long num_in = 0;
    long num_out = 0;
    if (drv->getChannels(&num_in, &num_out) != kAseOk || num_out <= 0) {
      drv->Release();
      std::lock_guard<std::mutex> lk(state_mutex);
      status_note = "ASIO driver reported no output channels (" + drv_name + ").";
      reported_latency_ms = 0.0f;
      return;
    }

    // Query channel names and sample types
    const long cap_in = std::min<long>(num_in, 16L);
    const long cap_out = std::min<long>(num_out, 16L);
    std::vector<AsioChannelInfo> in_infos(static_cast<size_t>(cap_in));
    std::vector<AsioChannelInfo> out_infos(static_cast<size_t>(cap_out));
    for (long c = 0; c < cap_in; ++c) {
      in_infos[static_cast<size_t>(c)].channel = c;
      in_infos[static_cast<size_t>(c)].isInput = 1;
      in_infos[static_cast<size_t>(c)].name[0] = '\0';
      drv->getChannelInfo(&in_infos[static_cast<size_t>(c)]);
    }
    for (long c = 0; c < cap_out; ++c) {
      out_infos[static_cast<size_t>(c)].channel = c;
      out_infos[static_cast<size_t>(c)].isInput = 0;
      out_infos[static_cast<size_t>(c)].name[0] = '\0';
      drv->getChannelInfo(&out_infos[static_cast<size_t>(c)]);
    }

    std::vector<AsioInputOption> in_opts;
    for (long c = 0; c < cap_in; ++c) {
      const char* nm = in_infos[static_cast<size_t>(c)].name;
      std::string label =
          (nm[0] != '\0') ? std::string(nm) : ("Input " + std::to_string(c + 1));
      label += " (Mono)";
      in_opts.push_back({std::move(label), static_cast<int>(c), -1, false});
    }
    for (long c = 0; c + 1 < cap_in; c += 2) {
      const char* n0 = in_infos[static_cast<size_t>(c)].name;
      const char* n1 = in_infos[static_cast<size_t>(c + 1)].name;
      std::string l0 = (n0[0] != '\0') ? std::string(n0) : ("In " + std::to_string(c + 1));
      std::string l1 = (n1[0] != '\0') ? std::string(n1) : ("In " + std::to_string(c + 2));
      in_opts.push_back({format_stereo_pair_label(l0, l1) + " (Stereo)", static_cast<int>(c),
                         static_cast<int>(c + 1), true});
    }

    std::vector<AsioOutputPair> out_pairs;
    for (long c = 0; c < cap_out; c += 2) {
      const char* n0 = out_infos[static_cast<size_t>(c)].name;
      std::string l0 = (n0[0] != '\0') ? std::string(n0) : ("Out " + std::to_string(c + 1));
      if (c + 1 < cap_out) {
        const char* n1 = out_infos[static_cast<size_t>(c + 1)].name;
        std::string l1 = (n1[0] != '\0') ? std::string(n1) : ("Out " + std::to_string(c + 2));
        out_pairs.push_back(
            {format_stereo_pair_label(l0, l1), static_cast<int>(c), static_cast<int>(c + 1)});
      } else {
        out_pairs.push_back({l0, static_cast<int>(c), static_cast<int>(c)});
      }
    }

    // Query supported sample rates
    static constexpr int kCandidateRates[] = {44100, 48000, 88200, 96000};
    std::vector<int> avail_rates;
    for (int r : kCandidateRates) {
      if (drv->canSampleRate(static_cast<double>(r)) == kAseOk) {
        avail_rates.push_back(r);
      }
    }
    double cur_sr = 0.0;
    if (drv->getSampleRate(&cur_sr) != kAseOk || cur_sr < 8000.0) {
      cur_sr = 48000.0;
    }
    if (std::find(avail_rates.begin(), avail_rates.end(), req_sr) != avail_rates.end() &&
        std::abs(cur_sr - static_cast<double>(req_sr)) > 1.0) {
      if (drv->setSampleRate(static_cast<double>(req_sr)) == kAseOk) {
        drv->getSampleRate(&cur_sr);
      }
    }
    const int final_sr = std::max(8000, static_cast<int>(std::lround(cur_sr)));
    if (avail_rates.empty()) avail_rates.push_back(final_sr);
    if (std::find(avail_rates.begin(), avail_rates.end(), final_sr) == avail_rates.end()) {
      avail_rates.push_back(final_sr);
      std::sort(avail_rates.begin(), avail_rates.end());
    }

    // Query ASIO buffer size constraints
    long min_sz = 64, max_sz = 512, pref_sz = 128, gran = 0;
    if (drv->getBufferSize(&min_sz, &max_sz, &pref_sz, &gran) != kAseOk || pref_sz <= 0) {
      min_sz = max_sz = pref_sz = 128;
      gran = 0;
    }
    const bool fixed_by_driver = (min_sz >= max_sz);
    std::vector<int> avail_bufs;
    long chosen_bs = pref_sz;
    if (fixed_by_driver) {
      avail_bufs.push_back(static_cast<int>(pref_sz));
      chosen_bs = pref_sz;
    } else {
      static constexpr int kStdBufs[] = {32, 64, 96, 128, 192, 256, 384, 512, 1024};
      for (int b : kStdBufs) {
        if (b < min_sz || b > max_sz) continue;
        bool valid = true;
        if (gran == -1) {
          // Power of 2 only
          valid = (b & (b - 1)) == 0;
        } else if (gran > 0) {
          valid = ((b - min_sz) % gran) == 0;
        }
        if (valid) avail_bufs.push_back(b);
      }
      if (std::find(avail_bufs.begin(), avail_bufs.end(), static_cast<int>(pref_sz)) ==
          avail_bufs.end()) {
        avail_bufs.push_back(static_cast<int>(pref_sz));
        std::sort(avail_bufs.begin(), avail_bufs.end());
      }
      if (std::find(avail_bufs.begin(), avail_bufs.end(), req_bs) != avail_bufs.end()) {
        chosen_bs = req_bs;
      } else {
        chosen_bs = pref_sz;
      }
    }

    if (sel_in_opt >= static_cast<int>(in_opts.size())) sel_in_opt = -1;
    if (sel_out_pair < 0 || sel_out_pair >= static_cast<int>(out_pairs.size())) sel_out_pair = 0;

    // Build active ASIO buffer list (only the selected input channel(s) + selected stereo output pair)
    rt_asio_buf_infos.clear();
    rt_asio_in_buf_l = -1;
    rt_asio_in_buf_r = -1;
    rt_asio_out_buf_l = -1;
    rt_asio_out_buf_r = -1;

    if (sel_in_opt >= 0) {
      const auto& opt = in_opts[static_cast<size_t>(sel_in_opt)];
      AsioBufferInfo bi{};
      bi.isInput = 1;
      bi.channelNum = opt.ch_l;
      rt_asio_in_buf_l = static_cast<int>(rt_asio_buf_infos.size());
      rt_asio_in_type_l = in_infos[static_cast<size_t>(opt.ch_l)].type;
      rt_asio_buf_infos.push_back(bi);
      if (opt.is_stereo && opt.ch_r >= 0 && opt.ch_r < cap_in) {
        AsioBufferInfo bi_r{};
        bi_r.isInput = 1;
        bi_r.channelNum = opt.ch_r;
        rt_asio_in_buf_r = static_cast<int>(rt_asio_buf_infos.size());
        rt_asio_in_type_r = in_infos[static_cast<size_t>(opt.ch_r)].type;
        rt_asio_buf_infos.push_back(bi_r);
      }
    }

    const auto& op = out_pairs[static_cast<size_t>(sel_out_pair)];
    {
      AsioBufferInfo bo_l{};
      bo_l.isInput = 0;
      bo_l.channelNum = op.ch_l;
      rt_asio_out_buf_l = static_cast<int>(rt_asio_buf_infos.size());
      rt_asio_out_type_l = out_infos[static_cast<size_t>(op.ch_l)].type;
      rt_asio_buf_infos.push_back(bo_l);
      if (op.ch_r != op.ch_l) {
        AsioBufferInfo bo_r{};
        bo_r.isInput = 0;
        bo_r.channelNum = op.ch_r;
        rt_asio_out_buf_r = static_cast<int>(rt_asio_buf_infos.size());
        rt_asio_out_type_r = out_infos[static_cast<size_t>(op.ch_r)].type;
        rt_asio_buf_infos.push_back(bo_r);
      }
    }

    rt_asio_buf_size = chosen_bs;
    rt_asio_sr = static_cast<double>(final_sr);
    rt_asio_in_l.assign(static_cast<size_t>(chosen_bs), 0.0f);
    rt_asio_in_r.assign(static_cast<size_t>(chosen_bs), 0.0f);
    rt_asio_out_l.assign(static_cast<size_t>(chosen_bs), 0.0f);
    rt_asio_out_r.assign(static_cast<size_t>(chosen_bs), 0.0f);

    AsioCallbacks cbs{};
    cbs.bufferSwitch = &Impl::asio_buffer_switch;
    cbs.sampleRateDidChange = &Impl::asio_sample_rate_changed;
    cbs.asioMessage = &Impl::asio_message;
    cbs.bufferSwitchTimeInfo = &Impl::asio_buffer_switch_time_info;

    const AsioError create_err =
        drv->createBuffers(rt_asio_buf_infos.data(),
                           static_cast<long>(rt_asio_buf_infos.size()), chosen_bs, &cbs);
    if (create_err != kAseOk) {
      drv->Release();
      std::lock_guard<std::mutex> lk(state_mutex);
      asio_input_options = std::move(in_opts);
      asio_output_pairs = std::move(out_pairs);
      asio_sample_rates = std::move(avail_rates);
      asio_buffer_sizes = std::move(avail_bufs);
      asio_buf_managed_by_driver = fixed_by_driver;
      status_note = "ASIO failed to create buffers (" + drv_name + ").";
      reported_latency_ms = 0.0f;
      return;
    }

    long in_lat = 0;
    long out_lat = 0;
    float rtl_ms = static_cast<float>(chosen_bs * 2.0 * 1000.0 / rt_asio_sr);
    if (drv->getLatencies(&in_lat, &out_lat) == kAseOk && (in_lat + out_lat) > 0) {
      rtl_ms = static_cast<float>(static_cast<double>(in_lat + out_lat) * 1000.0 / rt_asio_sr);
    }

    rt_asio_drv = drv;
    rt_asio_output_ready = (drv->outputReady() == kAseOk);

    {
      std::lock_guard<std::mutex> lk(state_mutex);
      asio_input_options = std::move(in_opts);
      asio_output_pairs = std::move(out_pairs);
      active_asio_in_opt = sel_in_opt;
      active_asio_out_pair = sel_out_pair;
      asio_sample_rates = std::move(avail_rates);
      asio_buffer_sizes = std::move(avail_bufs);
      asio_buf_managed_by_driver = fixed_by_driver;
      actual_sr = final_sr;
      actual_bs = static_cast<int>(chosen_bs);
      reported_latency_ms = rtl_ms;
      status_note.clear();
    }

    plugin->activate(plugin, rt_asio_sr, 16u, static_cast<uint32_t>(std::max<long>(chosen_bs, 512L)));
    plugin->start_processing(plugin);
    g_active_asio_impl.store(this, std::memory_order_release);

    if (drv->start() != kAseOk) {
      g_active_asio_impl.store(nullptr, std::memory_order_release);
      plugin->stop_processing(plugin);
      plugin->deactivate(plugin);
      drv->disposeBuffers();
      drv->Release();
      rt_asio_drv = nullptr;
      std::lock_guard<std::mutex> lk(state_mutex);
      status_note = "ASIO driver failed to start (" + drv_name + ").";
      return;
    }

    // STA message-pumping loop while ASIO RT thread runs
    while (running.load(std::memory_order_acquire) &&
           !rebuild_requested.load(std::memory_order_acquire) &&
           !asio_reset_requested.load(std::memory_order_acquire)) {
      if (control_panel_requested.exchange(false, std::memory_order_acq_rel)) {
        drv->controlPanel();
      }
      if (asio_latencies_dirty.exchange(false, std::memory_order_acq_rel)) {
        long il = 0, ol = 0;
        if (drv->getLatencies(&il, &ol) == kAseOk && (il + ol) > 0) {
          std::lock_guard<std::mutex> lk(state_mutex);
          reported_latency_ms =
              static_cast<float>(static_cast<double>(il + ol) * 1000.0 / rt_asio_sr);
        }
      }
      const DWORD w = MsgWaitForMultipleObjects(1, &wake_event, FALSE, 50, QS_ALLINPUT);
      if (w == WAIT_OBJECT_0 + 1) {
        MSG msg{};
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
          TranslateMessage(&msg);
          DispatchMessageW(&msg);
        }
      }
    }

    drv->stop();
    g_active_asio_impl.store(nullptr, std::memory_order_release);
    plugin->stop_processing(plugin);
    plugin->deactivate(plugin);
    drv->disposeBuffers();
    drv->Release();
    rt_asio_drv = nullptr;
    asio_reset_requested.store(false, std::memory_order_release);
  }

  void run_wasapi_session(bool exclusive) {
    std::string out_id;
    std::string in_id;
    int req_sr = 48000;
    int req_bs = 128;
    {
      std::lock_guard<std::mutex> lk(state_mutex);
      if (active_wasapi_out_idx >= 0 &&
          static_cast<size_t>(active_wasapi_out_idx) < wasapi_outputs.size()) {
        out_id = wasapi_outputs[static_cast<size_t>(active_wasapi_out_idx)].id;
      }
      if (active_wasapi_in_idx >= 0 &&
          static_cast<size_t>(active_wasapi_in_idx) < wasapi_inputs.size()) {
        in_id = wasapi_inputs[static_cast<size_t>(active_wasapi_in_idx)].id;
      }
      req_sr = wanted_sr;
      req_bs = std::clamp(wanted_bs, 32, 2048);
    }

    IMMDevice* render_dev = open_wasapi_device_by_id(out_id, eRender);
    IAudioClient* render_client = nullptr;
    IAudioRenderClient* render_out = nullptr;
    WAVEFORMATEX* render_fmt_heap = nullptr;
    WAVEFORMATEXTENSIBLE render_fmt_excl{};
    const WAVEFORMATEX* render_fmt = nullptr;
    HANDLE render_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    UINT32 render_buf_frames = 0;
    UINT32 render_period_frames = 0;
    bool event_mode = false;
    bool running_exclusive = false;
    std::string note;

    if (render_dev && exclusive) {
      IAudioClient* probe = nullptr;
      WAVEFORMATEX* mix = nullptr;
      if (SUCCEEDED(render_dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                         reinterpret_cast<void**>(&probe))) &&
          probe && SUCCEEDED(probe->GetMixFormat(&mix)) && mix) {
        const bool fmt_ok =
            pick_exclusive_format(probe, static_cast<DWORD>(req_sr), mix->nSamplesPerSec,
                                  mix->nChannels, render_fmt_excl);
        CoTaskMemFree(mix);
        probe->Release();
        if (fmt_ok) {
          const REFERENCE_TIME req_hns = static_cast<REFERENCE_TIME>(
              (static_cast<double>(req_bs) * 10000000.0) /
              static_cast<double>(render_fmt_excl.Format.nSamplesPerSec));
          if (initialize_wasapi_exclusive_client(
                  render_dev, reinterpret_cast<const WAVEFORMATEX*>(&render_fmt_excl), req_hns,
                  render_client, render_event, render_buf_frames)) {
            if (SUCCEEDED(render_client->GetService(__uuidof(IAudioRenderClient),
                                                    reinterpret_cast<void**>(&render_out)))) {
              render_fmt = reinterpret_cast<const WAVEFORMATEX*>(&render_fmt_excl);
              render_period_frames = render_buf_frames;
              event_mode = true;
              running_exclusive = true;
            } else {
              render_client->Release();
              render_client = nullptr;
            }
          }
        }
      } else {
        if (mix) CoTaskMemFree(mix);
        if (probe) probe->Release();
      }
      if (!running_exclusive) {
        note = "Exclusive mode busy or unsupported on this output; using Shared low-latency.";
      }
    }

    if (!render_out && render_dev) {
      if (initialize_wasapi_shared_low_latency(render_dev, req_bs, render_event, true,
                                               render_client, render_fmt_heap, render_buf_frames,
                                               render_period_frames, event_mode)) {
        if (SUCCEEDED(render_client->GetService(__uuidof(IAudioRenderClient),
                                                reinterpret_cast<void**>(&render_out)))) {
          render_fmt = render_fmt_heap;
        } else {
          render_client->Release();
          render_client = nullptr;
        }
      }
    }

    if (!render_out || !render_fmt) {
      if (render_fmt_heap) CoTaskMemFree(render_fmt_heap);
      if (render_dev) render_dev->Release();
      if (render_event) CloseHandle(render_event);
      std::lock_guard<std::mutex> lk(state_mutex);
      status_note = "No active Windows audio output available.";
      reported_latency_ms = 0.0f;
      return;
    }

    // Optional Capture endpoint
    IMMDevice* cap_dev = in_id.empty() ? nullptr : open_wasapi_device_by_id(in_id, eCapture);
    IAudioClient* cap_client = nullptr;
    IAudioCaptureClient* cap_in = nullptr;
    WAVEFORMATEX* cap_fmt_heap = nullptr;
    WAVEFORMATEXTENSIBLE cap_fmt_excl{};
    const WAVEFORMATEX* cap_fmt = nullptr;
    HANDLE cap_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    UINT32 cap_buf_frames = 0;
    UINT32 cap_period_frames = 0;
    bool cap_event_mode = false;
    bool cap_running_exclusive = false;

    if (cap_dev) {
      bool cap_ok = false;
      if (running_exclusive) {
        IAudioClient* cprobe = nullptr;
        WAVEFORMATEX* cmix = nullptr;
        if (SUCCEEDED(cap_dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                        reinterpret_cast<void**>(&cprobe))) &&
            cprobe && SUCCEEDED(cprobe->GetMixFormat(&cmix)) && cmix) {
          const bool cf_ok =
              pick_exclusive_format(cprobe, render_fmt->nSamplesPerSec, render_fmt->nSamplesPerSec,
                                    cmix->nChannels, cap_fmt_excl);
          CoTaskMemFree(cmix);
          cprobe->Release();
          if (cf_ok && cap_fmt_excl.Format.nSamplesPerSec == render_fmt->nSamplesPerSec) {
            const REFERENCE_TIME req_hns = static_cast<REFERENCE_TIME>(
                (static_cast<double>(render_period_frames) * 10000000.0) /
                static_cast<double>(render_fmt->nSamplesPerSec));
            if (initialize_wasapi_exclusive_client(
                    cap_dev, reinterpret_cast<const WAVEFORMATEX*>(&cap_fmt_excl), req_hns,
                    cap_client, cap_event, cap_buf_frames)) {
              if (SUCCEEDED(cap_client->GetService(__uuidof(IAudioCaptureClient),
                                                   reinterpret_cast<void**>(&cap_in)))) {
                cap_fmt = reinterpret_cast<const WAVEFORMATEX*>(&cap_fmt_excl);
                cap_period_frames = cap_buf_frames;
                cap_running_exclusive = true;
                cap_ok = true;
              } else {
                cap_client->Release();
                cap_client = nullptr;
              }
            }
          }
        } else {
          if (cmix) CoTaskMemFree(cmix);
          if (cprobe) cprobe->Release();
        }
      }

      if (!cap_ok) {
        if (initialize_wasapi_shared_low_latency(cap_dev, static_cast<int>(render_period_frames),
                                                 nullptr, false, cap_client, cap_fmt_heap,
                                                 cap_buf_frames, cap_period_frames, cap_event_mode,
                                                 render_fmt->nSamplesPerSec)) {
          if (SUCCEEDED(cap_client->GetService(__uuidof(IAudioCaptureClient),
                                               reinterpret_cast<void**>(&cap_in)))) {
            cap_fmt = cap_fmt_heap;
            cap_ok = true;
          } else {
            cap_client->Release();
            cap_client = nullptr;
          }
        }
      }
    }

    const double host_sr = static_cast<double>(render_fmt->nSamplesPerSec);
    const UINT32 actual_period = std::max<UINT32>(16u, render_period_frames);
    const UINT32 cap_p = (cap_in && cap_period_frames > 0) ? cap_period_frames : actual_period;
    const float rtl_ms =
        running_exclusive
            ? static_cast<float>(static_cast<double>(actual_period + cap_p) * 1000.0 / host_sr)
            : static_cast<float>(static_cast<double>(actual_period + cap_p) * 1000.0 / host_sr);

    // Update channel list and truthful telemetry
    {
      std::lock_guard<std::mutex> lk(state_mutex);
      actual_sr = static_cast<int>(render_fmt->nSamplesPerSec);
      actual_bs = static_cast<int>(actual_period);
      reported_latency_ms = rtl_ms;
      if (!running_exclusive && note.empty() && actual_period > static_cast<UINT32>(req_bs)) {
        note = "WASAPI Shared locked to " + std::to_string(actual_period) +
               " smp. Switch Driver to ASIO or WASAPI Exclusive for lower latency.";
      }
      status_note = note;

      const WORD cap_ch = cap_fmt ? std::max<WORD>(1u, cap_fmt->nChannels) : 2u;
      wasapi_input_channels.clear();
      wasapi_input_channels.push_back("Input 1 (Mono)");
      if (cap_ch >= 2) {
        wasapi_input_channels.push_back("Input 2 (Mono)");
        wasapi_input_channels.push_back("Input 1-2 (Stereo)");
      }
      for (WORD c = 3; c <= std::min<WORD>(cap_ch, 8u); ++c) {
        wasapi_input_channels.push_back("Input " + std::to_string(c) + " (Mono)");
      }
      active_wasapi_in_ch =
          std::clamp(active_wasapi_in_ch, 0, static_cast<int>(wasapi_input_channels.size()) - 1);
      rt_wasapi_in_ch.store(active_wasapi_in_ch, std::memory_order_relaxed);
    }

    const UINT32 max_blk = std::max<UINT32>(render_buf_frames, 512u);
    plugin->activate(plugin, host_sr, 16u, max_blk);
    plugin->start_processing(plugin);

    // Pre-fill 1 silent period before Start() for clean event-driven startup
    {
      const UINT32 prefill = running_exclusive ? render_buf_frames : actual_period;
      BYTE* rdata = nullptr;
      if (SUCCEEDED(render_out->GetBuffer(prefill, &rdata)) && rdata) {
        render_out->ReleaseBuffer(prefill, AUDCLNT_BUFFERFLAGS_SILENT);
      }
    }

    if (cap_client) cap_client->Start();
    render_client->Start();

    std::vector<float> in_l(max_blk, 0.0f);
    std::vector<float> in_r(max_blk, 0.0f);
    std::vector<float> out_l(max_blk, 0.0f);
    std::vector<float> out_r(max_blk, 0.0f);

    size_t pow2_sz = 1u;
    while (pow2_sz < std::max<size_t>(max_blk * 4u, 4096u)) pow2_sz <<= 1u;
    std::vector<float> cap_ring_l(pow2_sz, 0.0f);
    std::vector<float> cap_ring_r(pow2_sz, 0.0f);
    const size_t p2_mask = pow2_sz - 1u;
    size_t ring_r = 0;
    size_t ring_w = 0;

    HANDLE wait_handles[2] = {render_event, wake_event};
    while (running.load(std::memory_order_acquire) &&
           !rebuild_requested.load(std::memory_order_acquire)) {
      if (event_mode) {
        const DWORD wr = WaitForMultipleObjects(2, wait_handles, FALSE, 25);
        if (wr == WAIT_OBJECT_0 + 1) break;
      } else {
        const DWORD wr = WaitForSingleObject(wake_event, 2);
        if (wr == WAIT_OBJECT_0) break;
      }

      // Drain all available capture packets into ring buffer
      if (cap_in && cap_fmt) {
        const int ch_mode = rt_wasapi_in_ch.load(std::memory_order_relaxed);
        auto ingest_cap_buffer = [&](BYTE* cdata, UINT32 cframes, DWORD flags) {
          const bool silent = (flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0;
          for (UINT32 f = 0; f < cframes; ++f) {
            float sl = 0.0f;
            float sr = 0.0f;
            if (!silent && cdata) {
              if (ch_mode == 1) {
                sl = read_wasapi_sample(cdata, cap_fmt, f, 1);
                sr = sl;
              } else if (ch_mode == 2) {
                sl = read_wasapi_sample(cdata, cap_fmt, f, 0);
                sr = read_wasapi_sample(cdata, cap_fmt, f, 1);
              } else if (ch_mode >= 3) {
                sl = read_wasapi_sample(cdata, cap_fmt, f, static_cast<WORD>(ch_mode - 1));
                sr = sl;
              } else {
                sl = read_wasapi_sample(cdata, cap_fmt, f, 0);
                sr = sl;
              }
            }
            cap_ring_l[ring_w & p2_mask] = sl;
            cap_ring_r[ring_w & p2_mask] = sr;
            ++ring_w;
          }
        };

        if (cap_running_exclusive) {
          while (cap_event && WaitForSingleObject(cap_event, 0) == WAIT_OBJECT_0) {
            BYTE* cdata = nullptr;
            UINT32 cframes = 0;
            DWORD flags = 0;
            const HRESULT chr = cap_in->GetBuffer(&cdata, &cframes, &flags, nullptr, nullptr);
            if (chr == AUDCLNT_S_BUFFER_EMPTY || FAILED(chr)) break;
            if (cframes > 0) ingest_cap_buffer(cdata, cframes, flags);
            cap_in->ReleaseBuffer(cframes);
          }
        } else {
          UINT32 pkt_frames = 0;
          while (SUCCEEDED(cap_in->GetNextPacketSize(&pkt_frames)) && pkt_frames > 0) {
            BYTE* cdata = nullptr;
            UINT32 cframes = 0;
            DWORD flags = 0;
            if (FAILED(cap_in->GetBuffer(&cdata, &cframes, &flags, nullptr, nullptr))) break;
            if (cframes > 0) ingest_cap_buffer(cdata, cframes, flags);
            cap_in->ReleaseBuffer(cframes);
          }
        }
      }

      // Compute exact frames to write without stuffing extra latency into oversized shared buffers!
      UINT32 nframes = 0;
      if (running_exclusive) {
        nframes = render_buf_frames;
      } else {
        UINT32 padding = 0;
        if (FAILED(render_client->GetCurrentPadding(&padding))) break;
        const UINT32 avail = (render_buf_frames > padding) ? (render_buf_frames - padding) : 0u;
        if (avail == 0u) continue;
        // Keep queued shared-mode padding bounded to ~1.5 engine periods instead of filling 22ms+
        const UINT32 target_pad =
            std::min<UINT32>(render_buf_frames, actual_period + std::max<UINT32>(actual_period / 2u, 32u));
        if (padding >= target_pad) continue;
        nframes = std::min<UINT32>(avail, target_pad - padding);
        nframes = std::min<UINT32>(nframes, max_blk);
      }
      if (nframes == 0u) continue;

      // CRITICAL: Cap capture ring lead so startup delay / clock drift NEVER accumulates latency!
      if (cap_in) {
        const size_t avail_cap = ring_w - ring_r;
        const size_t max_lead =
            std::max<size_t>(static_cast<size_t>(nframes) * 2u, static_cast<size_t>(cap_p) + nframes);
        if (avail_cap > max_lead) {
          ring_r = ring_w - static_cast<size_t>(nframes);
        }
      }

      BYTE* rdata = nullptr;
      const HRESULT ghr = render_out->GetBuffer(nframes, &rdata);
      if (FAILED(ghr) || !rdata) {
        if (ghr == AUDCLNT_E_DEVICE_INVALIDATED) break;
        continue;
      }

      float block_peak = 0.0f;
      if (cap_in) {
        for (UINT32 f = 0; f < nframes; ++f) {
          float sl = 0.0f;
          float sr = 0.0f;
          if (ring_r < ring_w) {
            sl = cap_ring_l[ring_r & p2_mask];
            sr = cap_ring_r[ring_r & p2_mask];
            ++ring_r;
          }
          in_l[f] = sl;
          in_r[f] = sr;
          block_peak = std::max(block_peak, std::max(std::abs(sl), std::abs(sr)));
        }
        const float prev = raw_input_peak.load(std::memory_order_relaxed);
        raw_input_peak.store(std::max(block_peak, prev * 0.85f), std::memory_order_relaxed);
      } else {
        std::memset(in_l.data(), 0, sizeof(float) * nframes);
        std::memset(in_r.data(), 0, sizeof(float) * nframes);
        raw_input_peak.store(0.0f, std::memory_order_relaxed);
      }

      process_plugin_and_test_tone(in_l.data(), in_r.data(), out_l.data(), out_r.data(), nframes,
                                   host_sr);

      for (UINT32 f = 0; f < nframes; ++f) {
        write_wasapi_stereo_frame(rdata, render_fmt, f, out_l[f], out_r[f]);
      }
      render_out->ReleaseBuffer(nframes, 0);
    }

    render_client->Stop();
    if (cap_client) cap_client->Stop();
    plugin->stop_processing(plugin);
    plugin->deactivate(plugin);

    if (cap_in) cap_in->Release();
    if (cap_client) cap_client->Release();
    if (cap_fmt_heap) CoTaskMemFree(cap_fmt_heap);
    if (cap_dev) cap_dev->Release();
    if (cap_event) CloseHandle(cap_event);
    render_out->Release();
    render_client->Release();
    if (render_fmt_heap) CoTaskMemFree(render_fmt_heap);
    render_dev->Release();
    if (render_event) CloseHandle(render_event);
  }

  void run_audio_loop() {
    // STA is required by many Windows ASIO drivers (and also works cleanly with WASAPI COM!)
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    DWORD av_task_idx = 0;
    HANDLE av_handle = AvSetMmThreadCharacteristicsW(L"Pro Audio", &av_task_idx);

    while (running.load(std::memory_order_acquire)) {
      rebuild_requested.store(false, std::memory_order_release);
      if (wake_event) ResetEvent(wake_event);

      WinDriverType mode = WinDriverType::kWasapiExclusive;
      {
        std::lock_guard<std::mutex> lk(state_mutex);
        mode = driver_type;
      }

      if (mode == WinDriverType::kAsio) {
        run_asio_session();
      } else if (mode == WinDriverType::kWasapiExclusive) {
        run_wasapi_session(true);
      } else {
        run_wasapi_session(false);
      }

      // If session exited without an explicit rebuild request (e.g. device failure/missing),
      // wait cleanly on wake_event instead of spinning CPU.
      if (running.load(std::memory_order_acquire) &&
          !rebuild_requested.load(std::memory_order_acquire) &&
          !asio_reset_requested.load(std::memory_order_acquire)) {
        WaitForSingleObject(wake_event, 250);
      }
    }

    if (av_handle) AvRevertMmThreadCharacteristics(av_handle);
    CoUninitialize();
  }
};

WinAudioMidiEngine::WinAudioMidiEngine(const clap_plugin_t* plugin)
    : impl_(std::make_unique<Impl>()) {
  impl_->plugin = plugin;
  impl_->wake_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  impl_->load_prefs();
  Impl::g_active_plugin_for_midi.store(plugin, std::memory_order_release);
}

WinAudioMidiEngine::~WinAudioMidiEngine() {
  stop();
  if (impl_->wake_event) {
    CloseHandle(impl_->wake_event);
    impl_->wake_event = nullptr;
  }
  Impl::g_active_plugin_for_midi.store(nullptr, std::memory_order_release);
}

void WinAudioMidiEngine::set_parent_window(void* hwnd) {
  impl_->parent_hwnd.store(hwnd, std::memory_order_release);
}

bool WinAudioMidiEngine::start() {
  if (impl_->running.load(std::memory_order_acquire)) return true;
  {
    std::lock_guard<std::mutex> lk(impl_->state_mutex);
    impl_->load_prefs();
    impl_->enumerate_all_locked(true);
  }
  impl_->running.store(true, std::memory_order_release);
  impl_->audio_thread = std::thread([this]() { impl_->run_audio_loop(); });
  return true;
}

void WinAudioMidiEngine::stop() {
  impl_->running.store(false, std::memory_order_release);
  impl_->signal_wake();
  if (impl_->audio_thread.joinable()) impl_->audio_thread.join();
  std::lock_guard<std::mutex> lk(impl_->state_mutex);
  impl_->save_prefs_locked();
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
  out.audio_drivers = impl_->driver_names;
  out.active_audio_driver = static_cast<int>(impl_->driver_type);
  const bool is_asio = (impl_->driver_type == WinDriverType::kAsio);
  out.driver_is_single_device = is_asio;
  out.driver_has_control_panel = is_asio && (impl_->active_asio_idx >= 0);
  out.buffer_size_managed_by_driver = is_asio && impl_->asio_buf_managed_by_driver;

  if (is_asio) {
    out.input_devices.clear();
    for (const auto& d : impl_->asio_drivers) out.input_devices.push_back(d.name);
    out.active_input_device = impl_->active_asio_idx;

    out.input_channels.clear();
    for (const auto& c : impl_->asio_input_options) out.input_channels.push_back(c.label);
    out.active_input_channel = impl_->active_asio_in_opt;

    out.output_devices.clear();
    for (const auto& p : impl_->asio_output_pairs) out.output_devices.push_back(p.label);
    out.active_output_device =
        impl_->asio_output_pairs.empty() ? -1 : impl_->active_asio_out_pair;

    out.sample_rates = impl_->asio_sample_rates;
    out.buffer_sizes = impl_->asio_buffer_sizes;
    out.input_muted = (impl_->active_asio_in_opt < 0) || (impl_->active_asio_idx < 0);
  } else {
    out.input_devices.clear();
    for (const auto& d : impl_->wasapi_inputs) out.input_devices.push_back(d.name);
    out.active_input_device = impl_->active_wasapi_in_idx;

    out.input_channels = impl_->wasapi_input_channels;
    out.active_input_channel = impl_->active_wasapi_in_ch;

    out.output_devices.clear();
    for (const auto& d : impl_->wasapi_outputs) out.output_devices.push_back(d.name);
    out.active_output_device = impl_->active_wasapi_out_idx;

    out.sample_rates = {44100, 48000, 88200, 96000};
    out.buffer_sizes = {64, 128, 256, 512};
    out.input_muted = (impl_->active_wasapi_in_idx < 0);
  }

  out.active_sample_rate = impl_->actual_sr;
  out.active_buffer_size = impl_->actual_bs;
  {
    const unsigned cores = std::thread::hardware_concurrency();
    const int target = (is_asio && cores >= 8u) ? 64 : 128;
    int rec = out.buffer_sizes.empty() ? target : out.buffer_sizes.back();
    for (int bs : out.buffer_sizes) {
      if (bs >= target) {
        rec = bs;
        break;
      }
    }
    out.recommended_buffer_size = rec;
  }
  out.reported_latency_ms = impl_->reported_latency_ms;
  out.status_note = impl_->status_note;
  out.raw_input_peak =
      out.input_muted ? 0.0f : impl_->raw_input_peak.load(std::memory_order_relaxed);
  out.feedback_risk = false;
  out.auto_muted_feedback = false;
  out.needs_first_launch_setup = !impl_->audio_setup_completed;

  out.midi_inputs.clear();
  const uint64_t now = steady_ms_now();
  for (const auto& md : impl_->midi_devices) {
    if (!md) continue;
    const uint64_t last = md->last_msg_ms.load(std::memory_order_relaxed);
    const bool recent = (last > 0u) && (now >= last) && ((now - last) < 1200u);
    out.midi_inputs.push_back({md->name, md->enabled, recent});
  }
}

void WinAudioMidiEngine::select_audio_driver(int index) {
  std::lock_guard<std::mutex> lk(impl_->state_mutex);
  if (index < 0 || index > 2) return;
  const auto next_type = static_cast<WinDriverType>(index);
  if (impl_->driver_type == next_type) return;
  impl_->driver_type = next_type;
  impl_->status_note.clear();
  // Re-scan ASIO/WASAPI when switching drivers
  impl_->enumerate_all_locked(false);
  impl_->save_prefs_locked();
  impl_->rebuild_requested.store(true, std::memory_order_release);
  impl_->signal_wake();
}

void WinAudioMidiEngine::select_input_device(int index) {
  std::lock_guard<std::mutex> lk(impl_->state_mutex);
  if (impl_->driver_type == WinDriverType::kAsio) {
    if (index < 0) {
      // Muting from first-launch "Mute Input" button in ASIO mode mutes the ASIO input channel
      impl_->active_asio_in_opt = -1;
      impl_->raw_input_peak.store(0.0f, std::memory_order_relaxed);
      impl_->save_prefs_locked();
      impl_->rebuild_requested.store(true, std::memory_order_release);
      impl_->signal_wake();
      return;
    }
    if (static_cast<size_t>(index) < impl_->asio_drivers.size()) {
      impl_->active_asio_idx = index;
      impl_->saved_asio_clsid = impl_->asio_drivers[static_cast<size_t>(index)].clsid_str;
      // Keep input muted until user picks a channel when changing ASIO drivers on first launch
      if (!impl_->audio_setup_completed) impl_->active_asio_in_opt = -1;
      impl_->active_asio_out_pair = 0;
      impl_->status_note.clear();
      impl_->save_prefs_locked();
      impl_->rebuild_requested.store(true, std::memory_order_release);
      impl_->signal_wake();
    }
    return;
  }

  if (index < 0) {
    impl_->active_wasapi_in_idx = -1;
    impl_->saved_wasapi_in_id = kInputMutedId;
    impl_->raw_input_peak.store(0.0f, std::memory_order_relaxed);
    impl_->save_prefs_locked();
    impl_->rebuild_requested.store(true, std::memory_order_release);
    impl_->signal_wake();
    return;
  }
  if (static_cast<size_t>(index) < impl_->wasapi_inputs.size()) {
    impl_->active_wasapi_in_idx = index;
    impl_->saved_wasapi_in_id = impl_->wasapi_inputs[static_cast<size_t>(index)].id;
    impl_->save_prefs_locked();
    impl_->rebuild_requested.store(true, std::memory_order_release);
    impl_->signal_wake();
  }
}

void WinAudioMidiEngine::select_input_channel(int index) {
  std::lock_guard<std::mutex> lk(impl_->state_mutex);
  if (impl_->driver_type == WinDriverType::kAsio) {
    if (index < 0) {
      impl_->active_asio_in_opt = -1;
      impl_->raw_input_peak.store(0.0f, std::memory_order_relaxed);
    } else if (static_cast<size_t>(index) < impl_->asio_input_options.size()) {
      impl_->active_asio_in_opt = index;
    }
    impl_->save_prefs_locked();
    impl_->rebuild_requested.store(true, std::memory_order_release);
    impl_->signal_wake();
    return;
  }
  impl_->active_wasapi_in_ch =
      std::clamp(index, 0, std::max(0, static_cast<int>(impl_->wasapi_input_channels.size()) - 1));
  impl_->rt_wasapi_in_ch.store(impl_->active_wasapi_in_ch, std::memory_order_relaxed);
  impl_->save_prefs_locked();
}

void WinAudioMidiEngine::select_output_device(int index) {
  std::lock_guard<std::mutex> lk(impl_->state_mutex);
  if (impl_->driver_type == WinDriverType::kAsio) {
    if (index >= 0 && static_cast<size_t>(index) < impl_->asio_output_pairs.size()) {
      impl_->active_asio_out_pair = index;
      impl_->save_prefs_locked();
      impl_->rebuild_requested.store(true, std::memory_order_release);
      impl_->signal_wake();
    }
    return;
  }
  if (index >= 0 && static_cast<size_t>(index) < impl_->wasapi_outputs.size()) {
    impl_->active_wasapi_out_idx = index;
    impl_->saved_wasapi_out_id = impl_->wasapi_outputs[static_cast<size_t>(index)].id;
    impl_->save_prefs_locked();
    impl_->rebuild_requested.store(true, std::memory_order_release);
    impl_->signal_wake();
  }
}

void WinAudioMidiEngine::select_sample_rate(int sample_rate) {
  std::lock_guard<std::mutex> lk(impl_->state_mutex);
  impl_->wanted_sr = std::clamp(sample_rate, 44100, 192000);
  impl_->save_prefs_locked();
  impl_->rebuild_requested.store(true, std::memory_order_release);
  impl_->signal_wake();
}

void WinAudioMidiEngine::select_buffer_size(int buffer_size) {
  std::lock_guard<std::mutex> lk(impl_->state_mutex);
  impl_->wanted_bs = std::clamp(buffer_size, 16, 2048);
  impl_->save_prefs_locked();
  impl_->rebuild_requested.store(true, std::memory_order_release);
  impl_->signal_wake();
}

void WinAudioMidiEngine::open_audio_control_panel() {
  std::lock_guard<std::mutex> lk(impl_->state_mutex);
  if (impl_->driver_type == WinDriverType::kAsio && impl_->active_asio_idx >= 0) {
    impl_->control_panel_requested.store(true, std::memory_order_release);
    impl_->signal_wake();
  }
}

void WinAudioMidiEngine::trigger_test_tone() {
  std::lock_guard<std::mutex> lk(impl_->state_mutex);
  const int samples = std::max(4000, static_cast<int>(0.35 * std::max(8000, impl_->actual_sr)));
  impl_->test_tone_phase = 0.0;
  impl_->test_tone_total_samples.store(samples, std::memory_order_release);
  impl_->test_tone_samples_left.store(samples, std::memory_order_release);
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
  impl_->enumerate_all_locked(false);
}

void WinAudioMidiEngine::refresh_devices() {
  std::lock_guard<std::mutex> lk(impl_->state_mutex);
  impl_->enumerate_all_locked(false);
  impl_->rebuild_requested.store(true, std::memory_order_release);
  impl_->signal_wake();
}

void WinAudioMidiEngine::complete_first_launch_setup() {
  std::lock_guard<std::mutex> lk(impl_->state_mutex);
  impl_->audio_setup_completed = true;
  impl_->save_prefs_locked();
}

}  // namespace rt_amp::standalone
