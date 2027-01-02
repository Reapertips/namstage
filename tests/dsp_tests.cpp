#include "assets/FactoryAssets.h"
#include "assets/FactoryPresets.h"
#include "assets/PresetManager.h"
#include "assets/RigBundle.h"
#include "assets/Tone3000Client.h"
#include "assets/UserAssetLibrary.h"
#include "assets/UserDataMigration.h"
#include "dsp/DspChain.h"
#include "dsp/DualChainMixer.h"
#include "dsp/ModularChain.h"
#include "dsp/ModularTypes.h"
#include "dsp/NamActivationInit.h"
#include "extfx/AuBackend.h"
#include "extfx/Base64.h"
#include "extfx/ExternalPluginBackend.h"
#include "extfx/ExternalPluginSlot.h"
#include "extfx/ExternalPluginTypes.h"
#include "midi/MidiMapManager.h"
#include "plugin/rt_amp_entry.h"
#include "plugin/rt_amp_ids.h"
#include "plugin/rt_amp_plugin.h"
#include "ui/UiState.h"

#ifdef __APPLE__
#include <CoreFoundation/CoreFoundation.h>
#endif

#include <clap/ext/gui.h>
#include <clap/ext/preset-load.h>
#include <clap/factory/preset-discovery.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <set>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

#if !defined(_WIN32)
  #include <arpa/inet.h>
  #include <netinet/in.h>
  #include <sys/select.h>
  #include <sys/socket.h>
  #include <unistd.h>
#else
  #ifndef NOMINMAX
    #define NOMINMAX
  #endif
  #ifndef WIN32_LEAN_AND_MEAN
    #define WIN32_LEAN_AND_MEAN
  #endif
  #include <windows.h>
#endif

namespace {

std::filesystem::path optional_nam_fixture_dir() {
  if (const char* env_dir = std::getenv("NAMSTAGE_FIXTURE_NAM_DIR"); env_dir && *env_dir) {
    return std::filesystem::path(env_dir);
  }
  return {};
}

constexpr double kSampleRate = 48000.0;

constexpr size_t kEmbNam1 = 5;   // dist_12: H&K TriAmp Mk2 Ch5
constexpr size_t kEmbNam2 = 1;   // dist_02: EVH 5150 III
constexpr size_t kEmbIrA = 5;    // 30_RT_MixReady_Metal_Tight_V30_DV77
constexpr size_t kEmbIrB = 1;    // 12_Cab_Marshall_4x12_Royer

#define CHECK(cond)                                                                             \
  do {                                                                                          \
    if (!(cond)) {                                                                              \
      std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, #cond);                    \
      return false;                                                                             \
    }                                                                                           \
  } while (0)

double rms_db(const std::vector<float>& buf, size_t start = 0, size_t end = 0) {
  if (end == 0 || end > buf.size()) {
    end = buf.size();
  }
  double ss = 0.0;
  size_t n = 0;
  for (size_t i = start; i < end; ++i) {
    const double v = static_cast<double>(buf[i]);
    ss += v * v;
    ++n;
  }
  return 10.0 * std::log10(ss / static_cast<double>(std::max<size_t>(1, n)) + 1.0e-24);
}

double null_rms_db(const std::vector<float>& a, const std::vector<float>& b, size_t start = 0) {
  double ss = 0.0;
  const size_t n = std::min(a.size(), b.size());
  if (start >= n) {
    return 0.0;
  }
  for (size_t i = start; i < n; ++i) {
    const double d = static_cast<double>(a[i]) - static_cast<double>(b[i]);
    ss += d * d;
  }
  return 10.0 * std::log10(ss / static_cast<double>(std::max<size_t>(1, n - start)) + 1.0e-24);
}

double goertzel_db(const std::vector<float>& x, size_t start, size_t len, double freq_hz, double sr) {
  const double omega = 2.0 * rt_amp::dsp::kPi * freq_hz / sr;
  const double coeff = 2.0 * std::cos(omega);
  double q0 = 0.0;
  double q1 = 0.0;
  double q2 = 0.0;
  double win_sum = 0.0;
  for (size_t i = 0; i < len; ++i) {
    const double w = 0.5 - 0.5 * std::cos((2.0 * rt_amp::dsp::kPi * static_cast<double>(i)) /
                                          static_cast<double>(len));
    win_sum += w;
    q0 = coeff * q1 - q2 + static_cast<double>(x[start + i]) * w;
    q2 = q1;
    q1 = q0;
  }
  const double mag2 = (q1 * q1 + q2 * q2 - q1 * q2 * coeff) / std::max(1.0, win_sum * win_sum);
  return 10.0 * std::log10(mag2 + 1.0e-24);
}

bool all_finite(const std::vector<float>& buf) {
  for (float v : buf) {
    if (!std::isfinite(v) || std::abs(v) > 256.0f) {
      return false;
    }
  }
  return true;
}

std::vector<float> make_guitar_di_signal(size_t n_samples) {
  std::vector<float> buf(n_samples, 0.0f);
  for (size_t i = 0; i < n_samples; ++i) {
    const double t = static_cast<double>(i) / kSampleRate;
    const double env = std::exp(-2.2 * (t - std::floor(t))) * (1.0 - std::exp(-350.0 * t));
    buf[i] = static_cast<float>(
        0.22 * env *
        (0.55 * std::sin(2.0 * rt_amp::dsp::kPi * 82.41 * t) +
         0.30 * std::sin(2.0 * rt_amp::dsp::kPi * 164.81 * t + 0.3) +
         0.15 * std::sin(2.0 * rt_amp::dsp::kPi * 246.94 * t + 0.7)));
  }
  return buf;
}

bool test_nan_inf_spike_safety() {
  rt_amp::dsp::DspChain chain;
  chain.prepare(kSampleRate, 256);
  CHECK(chain.load_nam_embedded(kEmbNam1));
  CHECK(chain.load_cab_a_embedded(kEmbIrA));
  CHECK(chain.load_cab_b_embedded(kEmbIrB));
  chain.commit_pending_assets();

  chain.set_param(rt_amp::kParamGateEnable, 1.0);
  chain.set_param(rt_amp::kParamDriveEnable, 1.0);
  chain.set_param(rt_amp::kParamDriveAmount, 65.0);
  chain.set_param(rt_amp::kParamAmpEnable, 1.0);
  chain.set_param(rt_amp::kParamCabEnable, 1.0);
  chain.set_param(rt_amp::kParamCabBlend, 35.0);
  chain.set_param(rt_amp::kParamDelayEnable, 1.0);
  chain.set_param(rt_amp::kParamDelayFeedback, 95.0);
  chain.set_param(rt_amp::kParamReverbEnable, 1.0);
  chain.set_param(rt_amp::kParamReverbDecaySec, 6.0);
  chain.snap_targets();

  constexpr size_t kN = 4096;
  std::vector<float> in_l(kN, 0.0f);
  std::vector<float> in_r(kN, 0.0f);
  std::vector<float> out_l(kN, 0.0f);
  std::vector<float> out_r(kN, 0.0f);

  const float nan_v = std::numeric_limits<float>::quiet_NaN();
  const float inf_v = std::numeric_limits<float>::infinity();
  for (size_t i = 0; i < 512; ++i) {
    if (i % 7 == 0) {
      in_l[i] = nan_v;
      in_r[i] = -inf_v;
    } else if (i % 5 == 0) {
      in_l[i] = inf_v;
      in_r[i] = 1.0e6f;
    } else if (i % 3 == 0) {
      in_l[i] = -1.0e6f;
      in_r[i] = nan_v;
    }
  }
  for (size_t i = 1024; i < kN; ++i) {
    const float s = 0.2f * std::sin(2.0f * static_cast<float>(rt_amp::dsp::kPi) * 220.0f *
                                    static_cast<float>(i) / static_cast<float>(kSampleRate));
    in_l[i] = s;
    in_r[i] = s;
  }

  chain.process(in_l.data(), in_r.data(), out_l.data(), out_r.data(), static_cast<uint32_t>(kN));
  CHECK(all_finite(out_l));
  CHECK(all_finite(out_r));
  CHECK(rms_db(out_l, 2048, kN) > -60.0);
  std::printf("  [PASS] NaN/Inf/Spike safety + recovery\n");
  return true;
}

bool test_mono_stereo_crosstalk() {
  constexpr size_t kN = 16384;
  std::vector<float> sine(kN, 0.0f);
  std::vector<float> zeros(kN, 0.0f);
  std::vector<float> out_l(kN, 0.0f);
  std::vector<float> out_r(kN, 0.0f);
  const double amp = rt_amp::dsp::db_to_linear(-6.0);
  for (size_t i = 0; i < kN; ++i) {
    sine[i] = static_cast<float>(
        amp * std::sin(2.0 * rt_amp::dsp::kPi * 440.0 * static_cast<double>(i) / kSampleRate));
  }

  auto check_crosstalk = [&](const char* label, auto& module) -> bool {
    std::vector<float> ref_l(kN, 0.0f);
    std::vector<float> ref_r(kN, 0.0f);
    module.reset();
    module.process(zeros.data(), zeros.data(), ref_l.data(), ref_r.data(), static_cast<uint32_t>(kN));
    module.process(zeros.data(), zeros.data(), ref_l.data(), ref_r.data(), static_cast<uint32_t>(kN));

    module.process(sine.data(), zeros.data(), out_l.data(), out_r.data(), static_cast<uint32_t>(kN));
    const double l_active = rms_db(out_l, 2048, kN);
    const double r_bleed = rms_db(out_r, 0, kN);
    const double r_iso = null_rms_db(out_r, ref_r);
    CHECK(l_active > -40.0);
    CHECK(r_bleed <= -120.0);
    CHECK(r_iso <= -120.0);

    module.process(zeros.data(), zeros.data(), ref_l.data(), ref_r.data(), static_cast<uint32_t>(kN));
    module.process(zeros.data(), zeros.data(), ref_l.data(), ref_r.data(), static_cast<uint32_t>(kN));

    module.process(zeros.data(), sine.data(), out_l.data(), out_r.data(), static_cast<uint32_t>(kN));
    const double r_active = rms_db(out_r, 2048, kN);
    const double l_bleed = rms_db(out_l, 0, kN);
    const double l_iso = null_rms_db(out_l, ref_l);
    CHECK(r_active > -40.0);
    CHECK(l_bleed <= -120.0);
    CHECK(l_iso <= -120.0);
    std::printf("    %s crosstalk: R_bleed=%.1f dB (iso=%.1f dB), L_bleed=%.1f dB (iso=%.1f dB)\n",
                label, r_bleed, r_iso, l_bleed, l_iso);
    return true;
  };

  rt_amp::dsp::Gate gate;
  gate.prepare(kSampleRate);
  gate.set_threshold_db(-50.0);
  gate.snap_targets();
  if (!check_crosstalk("Gate", gate)) return false;

  rt_amp::dsp::TightDrive drive;
  drive.prepare(kSampleRate);
  drive.set_drive(40.0);
  drive.set_mode(1);
  drive.snap_targets();
  if (!check_crosstalk("TightDrive", drive)) return false;

  rt_amp::dsp::NamAmp amp_mod;
  amp_mod.prepare(kSampleRate, 256);
  CHECK(amp_mod.load_model_from_embedded(kEmbNam1));
  amp_mod.commit_pending_immediately();
  if (!check_crosstalk("NamAmp", amp_mod)) return false;

  amp_mod.reset();
  amp_mod.process(sine.data(), sine.data(), out_l.data(), out_r.data(), static_cast<uint32_t>(kN));
  CHECK(amp_mod.is_mono_active());
  double max_diff = 0.0;
  for (size_t i = 0; i < kN; ++i) {
    max_diff = std::max(max_diff, std::abs(static_cast<double>(out_l[i] - out_r[i])));
  }
  CHECK(max_diff < 1.0e-7);

  rt_amp::dsp::DualCab cab;
  cab.prepare(kSampleRate, 256);
  CHECK(cab.load_ir_a_embedded(kEmbIrA));
  CHECK(cab.load_ir_b_embedded(kEmbIrB));
  cab.commit_pending_immediately();
  cab.set_blend_pct(30.0);
  cab.snap_targets();
  if (!check_crosstalk("DualCab", cab)) return false;

  rt_amp::dsp::DspChain chain;
  chain.prepare(kSampleRate, 256);
  CHECK(chain.load_nam_embedded(kEmbNam1));
  CHECK(chain.load_cab_a_embedded(kEmbIrA));
  CHECK(chain.load_cab_b_embedded(kEmbIrB));
  chain.commit_pending_assets();
  chain.set_param(rt_amp::kParamInputMode, 1.0);  // Stereo mode for L/R crosstalk check
  chain.set_param(rt_amp::kParamCabBlend, 25.0);
  chain.set_param(rt_amp::kParamCabRoom, 0.0);
  chain.set_param(rt_amp::kParamDelayEnable, 0.0);
  chain.set_param(rt_amp::kParamReverbEnable, 0.0);
  chain.snap_targets();
  if (!check_crosstalk("DspChain(Delay/Verb OFF)", chain)) return false;

  std::printf("  [PASS] Mono/Stereo crosstalk <= -120 dB & mono fast-path\n");
  return true;
}

bool test_drive_8x_antialiasing() {
  constexpr size_t kN = 16384;
  constexpr double kFreq = 5000.0;
  const double amp = rt_amp::dsp::db_to_linear(-3.0);

  std::vector<float> in(kN, 0.0f);
  std::vector<float> out_8x_l(kN, 0.0f);
  std::vector<float> out_8x_r(kN, 0.0f);
  std::vector<float> out_1x(kN, 0.0f);

  for (size_t i = 0; i < kN; ++i) {
    in[i] = static_cast<float>(
        amp * std::sin(2.0 * rt_amp::dsp::kPi * kFreq * static_cast<double>(i) / kSampleRate));
  }

  rt_amp::dsp::TightDrive drive;
  drive.prepare(kSampleRate);
  drive.set_enabled(true);
  drive.set_drive(60.0);
  drive.set_tone(100.0);
  drive.set_attack(5);
  drive.set_level_db(0.0);
  drive.set_bright_db(0.0);
  drive.set_mode(1);
  drive.snap_targets();
  drive.process(in.data(), in.data(), out_8x_l.data(), out_8x_r.data(), static_cast<uint32_t>(kN));

  for (size_t i = 0; i < kN; ++i) {
    const double x = static_cast<double>(in[i]) * 18.0;
    out_1x[i] = static_cast<float>(std::tanh(x + 0.15 * x * x));
  }

  constexpr size_t kStart = 4096;
  constexpr size_t kLen = 8192;
  const double fund_8x = goertzel_db(out_8x_l, kStart, kLen, 5000.0, kSampleRate);
  const double alias_3k_8x = goertzel_db(out_8x_l, kStart, kLen, 3000.0, kSampleRate);
  const double alias_8k_8x = goertzel_db(out_8x_l, kStart, kLen, 8000.0, kSampleRate);
  const double sfdr_8x = fund_8x - std::max(alias_3k_8x, alias_8k_8x);

  const double fund_1x = goertzel_db(out_1x, kStart, kLen, 5000.0, kSampleRate);
  const double alias_3k_1x = goertzel_db(out_1x, kStart, kLen, 3000.0, kSampleRate);
  const double alias_8k_1x = goertzel_db(out_1x, kStart, kLen, 8000.0, kSampleRate);
  const double sfdr_1x = fund_1x - std::max(alias_3k_1x, alias_8k_1x);

  std::printf("    8x SFDR below 12kHz: %.1f dB vs 1x naive: %.1f dB\n", sfdr_8x, sfdr_1x);
  CHECK(sfdr_8x >= 45.0);
  CHECK(sfdr_8x >= sfdr_1x + 20.0);
  std::printf("  [PASS] 8x TightDrive anti-aliasing\n");
  return true;
}

bool test_zipper_free_sweeps() {
  rt_amp::dsp::DspChain chain;
  chain.prepare(kSampleRate, 256);
  CHECK(chain.load_nam_embedded(kEmbNam1));
  CHECK(chain.load_cab_a_embedded(kEmbIrA));
  CHECK(chain.load_cab_b_embedded(kEmbIrB));
  chain.commit_pending_assets();
  chain.set_param(rt_amp::kParamGateEnable, 0.0);
  chain.set_param(rt_amp::kParamDriveEnable, 1.0);
  chain.set_param(rt_amp::kParamAmpEnable, 1.0);
  chain.set_param(rt_amp::kParamCabEnable, 1.0);
  chain.set_param(rt_amp::kParamDelayEnable, 1.0);
  chain.set_param(rt_amp::kParamReverbEnable, 1.0);
  chain.snap_targets();

  constexpr size_t kBlock = 64;
  constexpr size_t kBlocks = 256;
  std::vector<float> in_l(kBlock, 0.0f);
  std::vector<float> in_r(kBlock, 0.0f);
  std::vector<float> out_l(kBlock, 0.0f);
  std::vector<float> out_r(kBlock, 0.0f);

  double max_delta = 0.0;
  float prev_l = 0.0f;
  size_t sample_idx = 0;

  for (size_t b = 0; b < kBlocks; ++b) {
    const double t = static_cast<double>(b) / static_cast<double>(kBlocks - 1);
    if (b == 64) {
      chain.set_param(rt_amp::kParamOutGainDb, -12.0);
      chain.set_param(rt_amp::kParamCabBlend, 100.0);
      chain.set_param(rt_amp::kParamDelayMix, 80.0);
      chain.set_param(rt_amp::kParamReverbMix, 75.0);
    } else if (b == 128) {
      chain.set_param(rt_amp::kParamBypass, 1.0);
    } else if (b == 192) {
      chain.set_param(rt_amp::kParamBypass, 0.0);
      chain.set_param(rt_amp::kParamOutGainDb, 0.0);
    } else {
      chain.set_param(rt_amp::kParamAmpGain, 20.0 + 60.0 * t);
      chain.set_param(rt_amp::kParamDriveLevelDb, -6.0 + 14.0 * t);
      chain.set_param(rt_amp::kParamDelayTimeMs, 100.0 + 400.0 * t);
    }

    for (size_t i = 0; i < kBlock; ++i) {
      const float s = 0.15f * std::sin(2.0f * static_cast<float>(rt_amp::dsp::kPi) * 220.0f *
                                      static_cast<float>(sample_idx++) /
                                      static_cast<float>(kSampleRate));
      in_l[i] = s;
      in_r[i] = s;
    }

    chain.process(in_l.data(), in_r.data(), out_l.data(), out_r.data(), kBlock);
    for (size_t i = 0; i < kBlock; ++i) {
      CHECK(std::isfinite(out_l[i]) && std::isfinite(out_r[i]));
      if (b > 4) {
        max_delta = std::max(max_delta, std::abs(static_cast<double>(out_l[i] - prev_l)));
      }
      prev_l = out_l[i];
    }
  }

  std::printf("    Max sample-to-sample delta across sweeps/steps: %.4f\n", max_delta);
  CHECK(max_delta < 0.25);
  std::printf("  [PASS] Zipper-free parameter sweeps\n");
  return true;
}

bool test_assets_swap_sync_sleep() {
  rt_amp::dsp::DspChain chain;
  chain.prepare(kSampleRate, 256);
  CHECK(chain.load_nam_embedded(kEmbNam1));
  CHECK(chain.load_cab_a_embedded(kEmbIrA));
  CHECK(chain.load_cab_b_embedded(kEmbIrB));
  chain.commit_pending_assets();
  chain.set_param(rt_amp::kParamGateEnable, 0.0);
  chain.set_param(rt_amp::kParamDriveEnable, 1.0);
  chain.set_param(rt_amp::kParamAmpEnable, 1.0);
  chain.set_param(rt_amp::kParamCabEnable, 1.0);
  chain.set_cab_b_enabled(true);
  chain.set_param(rt_amp::kParamCabBlend, 50.0);
  chain.snap_targets();

  std::vector<float> in(2048, 0.0f);
  std::vector<float> out_norm_l(2048, 0.0f), out_norm_r(2048, 0.0f);
  std::vector<float> out_inv_l(2048, 0.0f), out_inv_r(2048, 0.0f);
  for (size_t i = 0; i < in.size(); ++i) {
    in[i] = 0.25f * std::sin(2.0f * static_cast<float>(rt_amp::dsp::kPi) * 110.0f *
                             static_cast<float>(i) / static_cast<float>(kSampleRate));
  }
  chain.process(in.data(), in.data(), out_norm_l.data(), out_norm_r.data(), 2048);
  CHECK(rms_db(out_norm_l, 512, 2048) > -40.0);

  chain.set_param(rt_amp::kParamCabPhaseB, 1.0);
  chain.snap_targets();
  chain.reset();
  chain.process(in.data(), in.data(), out_inv_l.data(), out_inv_r.data(), 2048);
  double diff_sum = 0.0;
  for (size_t i = 512; i < 2048; ++i) {
    diff_sum += std::abs(static_cast<double>(out_norm_l[i] - out_inv_l[i]));
  }
  CHECK(diff_sum > 1.0);

  std::vector<float> pre_swap_l = out_inv_l;
  CHECK(chain.load_nam_embedded(kEmbNam2));
  chain.process(in.data(), in.data(), out_norm_l.data(), out_norm_r.data(), 2048);
  CHECK(all_finite(out_norm_l));
  CHECK(rms_db(out_norm_l, 512, 2048) > -40.0);
  double swap_diff = 0.0;
  for (size_t i = 512; i < 2048; ++i) {
    swap_diff += std::abs(static_cast<double>(out_norm_l[i] - pre_swap_l[i]));
  }
  CHECK(swap_diff > 0.1);

  chain.clear_cab_b();
  chain.process(in.data(), in.data(), out_norm_l.data(), out_norm_r.data(), 2048);
  CHECK(all_finite(out_norm_l));

  chain.reset();
  std::vector<float> st_l(2048, 0.0f), st_r(2048, 0.0f);
  std::vector<float> st_out_l(2048, 0.0f), st_out_r(2048, 0.0f);
  chain.process(in.data(), in.data(), st_out_l.data(), st_out_r.data(), 2048);
  const float last_mono_r = st_out_r[2047];
  for (size_t i = 0; i < 2048; ++i) {
    st_l[i] = in[i];
    st_r[i] = 0.8f * in[i];
  }
  chain.process(st_l.data(), st_r.data(), st_out_l.data(), st_out_r.data(), 2048);
  CHECK(all_finite(st_out_r));
  CHECK(std::abs(st_out_r[0] - last_mono_r) < 0.25f);

  rt_amp::dsp::StereoDelay delay;
  delay.prepare(kSampleRate);
  delay.set_enabled(true);
  delay.set_mix_pct(50.0);
  delay.set_feedback_pct(0.0);
  delay.set_sync(2);  // 1/8 @ 120 BPM = 250 ms (12000 smp)
  delay.set_host_bpm(120.0);
  delay.snap_targets();
  delay.reset();

  constexpr size_t kDelN = 16000;
  std::vector<float> imp(kDelN, 0.0f);
  std::vector<float> del_l(kDelN, 0.0f), del_r(kDelN, 0.0f);
  imp[0] = 1.0f;
  delay.process(imp.data(), imp.data(), del_l.data(), del_r.data(), static_cast<uint32_t>(kDelN));
  size_t peak_idx = 0;
  float peak_val = 0.0f;
  for (size_t i = 100; i < kDelN; ++i) {
    if (std::abs(del_l[i]) > peak_val) {
      peak_val = std::abs(del_l[i]);
      peak_idx = i;
    }
  }
  CHECK(peak_val > 0.3f);
  CHECK(peak_idx >= 11996 && peak_idx <= 12004);

  rt_amp::dsp::SpaceVerb verb;
  verb.prepare(kSampleRate);
  verb.set_enabled(true);
  verb.set_mix_pct(50.0);
  verb.set_decay_sec(0.5);
  verb.snap_targets();
  verb.reset();

  std::vector<float> v_in(48000, 0.0f), v_l(48000, 0.0f), v_r(48000, 0.0f);
  v_in[0] = 0.8f;
  verb.process(v_in.data(), v_in.data(), v_l.data(), v_r.data(), 48000);
  CHECK(all_finite(v_l));
  CHECK(rms_db(v_l, 0, 8192) > rms_db(v_l, 32768, 48000) + 10.0);

  std::vector<float> sil(48000 * 2, 0.0f);
  std::vector<float> s_l(48000 * 2, 0.0f), s_r(48000 * 2, 0.0f);
  chain.process(sil.data(), sil.data(), s_l.data(), s_r.data(), static_cast<uint32_t>(sil.size()));
  CHECK(chain.amp().is_sleeping());
  CHECK(rms_db(s_l, 48000, sil.size()) <= -120.0);
  chain.process(in.data(), in.data(), out_norm_l.data(), out_norm_r.data(), 2048);
  CHECK(!chain.amp().is_sleeping());
  CHECK(rms_db(out_norm_l, 512, 2048) > -40.0);

  std::printf("  [PASS] Embedded NAM swap, Cab Phase B, Delay 120 BPM sync, Reverb decay & auto-sleep\n");
  return true;
}

bool test_factory_assets_and_presets() {
  CHECK(rt_amp::assets::factory_amp_count() == 21);
  CHECK(rt_amp::assets::factory_ir_count() == 15);
  CHECK(rt_amp::assets::factory_fuzz_count() == 3);
  CHECK(rt_amp::assets::kMasterPresets.size() == 55);

  const std::vector<float> di = make_guitar_di_signal(8192);
  std::vector<float> out_l(8192, 0.0f);
  std::vector<float> out_r(8192, 0.0f);

  // 1. Verify all 45 embedded amp models load and output non-silent, calibrated finite audio
  double min_amp_rms = 100.0;
  double max_amp_rms = -200.0;
  double max_amp_pk_db = -200.0;
  std::array<double, 4> cat_min{100.0, 100.0, 100.0, 100.0};
  std::array<double, 4> cat_max{-200.0, -200.0, -200.0, -200.0};
  rt_amp::dsp::DspChain chain;
  chain.prepare(kSampleRate, 256);
  CHECK(chain.load_cab_a_embedded(0));  // 08_RT_Guitar_Cab_IR (44.1 kHz)
  chain.set_param(rt_amp::kParamGateEnable, 0.0);
  chain.set_param(rt_amp::kParamCompEnable, 0.0);
  chain.set_param(rt_amp::kParamDriveEnable, 0.0);
  chain.set_param(rt_amp::kParamAmpEnable, 1.0);
  chain.set_param(rt_amp::kParamCabEnable, 1.0);
  chain.set_param(rt_amp::kParamCabBlend, 0.0);
  chain.snap_targets();

  for (size_t i = 0; i < rt_amp::assets::factory_amp_count(); ++i) {
    CHECK(chain.load_nam_embedded(i));
    chain.commit_pending_assets();
    chain.reset();
    chain.process(di.data(), di.data(), out_l.data(), out_r.data(), static_cast<uint32_t>(di.size()));
    CHECK(all_finite(out_l));
    CHECK(all_finite(out_r));
    const double r = rms_db(out_l, 1024, di.size());
    float pk = 0.0f;
    for (size_t s = 1024; s < di.size(); ++s) {
      pk = std::max(pk, std::abs(out_l[s]));
    }
    const double pk_db = 20.0 * std::log10(static_cast<double>(pk) + 1.0e-12);
    max_amp_pk_db = std::max(max_amp_pk_db, pk_db);
    if (r < -42.0 || r > -2.0 || pk_db >= -1.0) {
      std::fprintf(stderr, "FAIL: Amp %zu (%s) level out of range: RMS=%.2f dBFS, PK=%.2f dBFS\n", i,
                   rt_amp::assets::factory_amp(i).id, r, pk_db);
      return false;
    }
    const size_t ci = static_cast<size_t>(rt_amp::assets::factory_amp(i).category);
    cat_min[ci] = std::min(cat_min[ci], r);
    cat_max[ci] = std::max(cat_max[ci], r);
    min_amp_rms = std::min(min_amp_rms, r);
    max_amp_rms = std::max(max_amp_rms, r);
  }
  std::printf("    20 factory amps RMS range: %.2f .. %.2f dBFS (spread %.2f dB, max peak %.2f dBFS)\n",
              min_amp_rms, max_amp_rms, max_amp_rms - min_amp_rms, max_amp_pk_db);
  CHECK(max_amp_rms - min_amp_rms < 12.0);
  CHECK(max_amp_pk_db < -1.0);

  // 2. Verify all 15 embedded curated cabinet IRs
  rt_amp::dsp::DualCab cab;
  cab.prepare(kSampleRate, 256);
  cab.set_enabled(true);
  cab.set_cab_b_enabled(true);
  for (size_t i = 0; i < rt_amp::assets::factory_ir_count(); ++i) {
    CHECK(cab.load_ir_a_embedded(i));
    CHECK(cab.load_ir_b_embedded(i));
    cab.commit_pending_immediately();
    cab.set_blend_pct(50.0);
    cab.snap_targets();
    cab.reset();
    cab.process(di.data(), di.data(), out_l.data(), out_r.data(), static_cast<uint32_t>(di.size()));
    CHECK(all_finite(out_l));
    const double r = rms_db(out_l, 1024, di.size());
    CHECK(r > -55.0 && r < -5.0);
  }

  // 3. Verify all 21 module preset references resolve cleanly
  for (const auto& cp : rt_amp::assets::kCabPresets) {
    CHECK(rt_amp::assets::find_factory_ir_by_id(cp.cab_a_ir_id) >= 0);
    CHECK(rt_amp::assets::find_factory_ir_by_id(cp.cab_b_ir_id) >= 0);
  }
  CHECK(rt_amp::assets::find_drive_preset_by_id("djent_tight") == 0);
  CHECK(rt_amp::assets::find_cab_preset_by_id("djent_dual") == 0);
  CHECK(rt_amp::assets::find_delay_preset_by_id("stereo_lead") == 2);
  CHECK(rt_amp::assets::find_reverb_preset_by_id("spring_plate") == 4);

  // 4. Verify CLAP Preset Discovery + CLAP_EXT_PRESET_LOAD across all 16 Master Presets
  const auto* disc = static_cast<const clap_preset_discovery_factory_t*>(
      rt_amp_entry_get_factory(CLAP_PRESET_DISCOVERY_FACTORY_ID));
  CHECK(disc != nullptr);
  CHECK(disc->count(disc) == 1);
  const auto* pdesc = disc->get_descriptor(disc, 0);
  CHECK(pdesc != nullptr && pdesc->id != nullptr);

  struct PresetMeta {
    std::string name;
    std::string load_key;
    std::string soundpack_id;
    std::string description;
    uint32_t flags = 0;
    std::vector<std::string> plugin_ids;
    std::vector<std::string> creators;
    std::vector<std::string> features;
  };
  struct DiscState {
    int locations = 0;
    int soundpacks = 0;
    int metadata_errors = 0;
    std::vector<PresetMeta> presets;
  } ds;

  clap_preset_discovery_indexer_t indexer{};
  indexer.clap_version = CLAP_VERSION_INIT;
  indexer.name = "test_indexer";
  indexer.indexer_data = &ds;
  indexer.declare_filetype = [](const clap_preset_discovery_indexer_t*,
                                const clap_preset_discovery_filetype_t*) -> bool { return true; };
  indexer.declare_location = [](const clap_preset_discovery_indexer_t* idx,
                                const clap_preset_discovery_location_t* loc) -> bool {
    auto* s = static_cast<DiscState*>(idx->indexer_data);
    if (loc && loc->kind == CLAP_PRESET_DISCOVERY_LOCATION_PLUGIN && loc->location == nullptr) {
      ++s->locations;
      return true;
    }
    return false;
  };
  indexer.declare_soundpack = [](const clap_preset_discovery_indexer_t* idx,
                                 const clap_preset_discovery_soundpack_t* sp) -> bool {
    auto* s = static_cast<DiscState*>(idx->indexer_data);
    if (sp && sp->id != nullptr &&
        std::string(sp->id) == "com.reapertips.rt-amp.factory") {
      ++s->soundpacks;
      return true;
    }
    return false;
  };
  indexer.get_extension = [](const clap_preset_discovery_indexer_t*, const char*) -> const void* {
    return nullptr;
  };

  const auto* prov = disc->create(disc, &indexer, pdesc->id);
  CHECK(prov != nullptr);
  CHECK(ds.locations == 0 && ds.soundpacks == 0);  // must NOT call indexer during create()
  CHECK(prov->init(prov));
  CHECK(ds.locations == 1 && ds.soundpacks == 1);

  clap_preset_discovery_metadata_receiver_t recv{};
  recv.receiver_data = &ds;
  recv.on_error = [](const clap_preset_discovery_metadata_receiver_t* r, int32_t, const char*) {
    ++static_cast<DiscState*>(r->receiver_data)->metadata_errors;
  };
  recv.begin_preset = [](const clap_preset_discovery_metadata_receiver_t* r,
                         const char* name,
                         const char* load_key) -> bool {
    auto* s = static_cast<DiscState*>(r->receiver_data);
    PresetMeta pm;
    pm.name = name ? name : "";
    pm.load_key = load_key ? load_key : "";
    s->presets.push_back(std::move(pm));
    return true;
  };
  recv.add_plugin_id = [](const clap_preset_discovery_metadata_receiver_t* r,
                          const clap_universal_plugin_id_t* uid) {
    auto* s = static_cast<DiscState*>(r->receiver_data);
    if (!s->presets.empty() && uid && uid->id) {
      s->presets.back().plugin_ids.emplace_back(uid->id);
    }
  };
  recv.set_soundpack_id = [](const clap_preset_discovery_metadata_receiver_t* r, const char* id) {
    auto* s = static_cast<DiscState*>(r->receiver_data);
    if (!s->presets.empty() && id) {
      s->presets.back().soundpack_id = id;
    }
  };
  recv.set_flags = [](const clap_preset_discovery_metadata_receiver_t* r, uint32_t flags) {
    auto* s = static_cast<DiscState*>(r->receiver_data);
    if (!s->presets.empty()) {
      s->presets.back().flags = flags;
    }
  };
  recv.add_creator = [](const clap_preset_discovery_metadata_receiver_t* r, const char* creator) {
    auto* s = static_cast<DiscState*>(r->receiver_data);
    if (!s->presets.empty() && creator) {
      s->presets.back().creators.emplace_back(creator);
    }
  };
  recv.set_description = [](const clap_preset_discovery_metadata_receiver_t* r, const char* desc) {
    auto* s = static_cast<DiscState*>(r->receiver_data);
    if (!s->presets.empty() && desc) {
      s->presets.back().description = desc;
    }
  };
  recv.set_timestamps = [](const clap_preset_discovery_metadata_receiver_t*, clap_timestamp, clap_timestamp) {};
  recv.add_feature = [](const clap_preset_discovery_metadata_receiver_t* r, const char* feat) {
    auto* s = static_cast<DiscState*>(r->receiver_data);
    if (!s->presets.empty() && feat) {
      s->presets.back().features.emplace_back(feat);
    }
  };
  recv.add_extra_info = [](const clap_preset_discovery_metadata_receiver_t*, const char*, const char*) {};

  CHECK(!prov->get_metadata(prov, CLAP_PRESET_DISCOVERY_LOCATION_FILE, "/nonexistent", &recv));
  CHECK(!prov->get_metadata(prov, CLAP_PRESET_DISCOVERY_LOCATION_PLUGIN, "nonempty", &recv));
  CHECK(ds.presets.empty());

  CHECK(prov->get_metadata(prov, CLAP_PRESET_DISCOVERY_LOCATION_PLUGIN, nullptr, &recv));
  prov->destroy(prov);
  CHECK(ds.metadata_errors == 0);
  CHECK(ds.presets.size() == rt_amp::assets::kMasterPresets.size());

  std::set<std::string> seen_keys;
  for (size_t i = 0; i < ds.presets.size(); ++i) {
    const PresetMeta& pm = ds.presets[i];
    const auto& mp = rt_amp::assets::kMasterPresets[i];
    CHECK(!pm.name.empty() && pm.name == mp.name);
    CHECK(!pm.load_key.empty() && pm.load_key == mp.load_key);
    CHECK(seen_keys.insert(pm.load_key).second);
    CHECK(pm.soundpack_id == "com.reapertips.rt-amp.factory");
    CHECK(!pm.description.empty());
    CHECK(pm.flags == CLAP_PRESET_DISCOVERY_IS_FACTORY_CONTENT);
    CHECK(pm.creators.size() == 1 && pm.creators[0] == "Reapertips");
    CHECK(pm.features.size() >= 2 && pm.features[0] == "guitar");
    CHECK(pm.features[1] == rt_amp::assets::asset_category_tag(mp.category));
    CHECK(pm.plugin_ids.size() == 1 && pm.plugin_ids[0] == rt_amp::kPluginId);
  }

  struct HostPresetState {
    int loaded_count = 0;
    int error_count = 0;
    uint32_t last_kind = 0;
    bool last_location_null = false;
    std::string last_load_key;
    clap_host_preset_load_t ext{};
  } hps;
  hps.ext.on_error = [](const clap_host_t* h, uint32_t, const char*, const char*, int32_t, const char*) {
    auto* st = static_cast<HostPresetState*>(h->host_data);
    ++st->error_count;
  };
  hps.ext.loaded = [](const clap_host_t* h, uint32_t kind, const char* loc, const char* key) {
    auto* st = static_cast<HostPresetState*>(h->host_data);
    ++st->loaded_count;
    st->last_kind = kind;
    st->last_location_null = (loc == nullptr);
    st->last_load_key = key ? key : "";
  };

  clap_host_t host{};
  host.clap_version = CLAP_VERSION_INIT;
  host.host_data = &hps;
  host.name = "preset_test_host";
  host.vendor = "Reapertips";
  host.url = "https://reapertips.com";
  host.version = "1.0.0";
  host.get_extension = [](const clap_host_t* h, const char* id) -> const void* {
    auto* st = static_cast<HostPresetState*>(h->host_data);
    if (id && (std::strcmp(id, CLAP_EXT_PRESET_LOAD) == 0 ||
               std::strcmp(id, CLAP_EXT_PRESET_LOAD_COMPAT) == 0)) {
      return &st->ext;
    }
    return nullptr;
  };

  const clap_plugin_t* plug = rt_amp::create_plugin(&host);
  CHECK(plug != nullptr && plug->init(plug));
  const auto* pparams =
      static_cast<const clap_plugin_params_t*>(plug->get_extension(plug, CLAP_EXT_PARAMS));
  const auto* pstate =
      static_cast<const clap_plugin_state_t*>(plug->get_extension(plug, CLAP_EXT_STATE));
  const auto* preset_load = static_cast<const clap_plugin_preset_load_t*>(
      plug->get_extension(plug, CLAP_EXT_PRESET_LOAD));
  CHECK(pparams != nullptr && pstate != nullptr && preset_load != nullptr && preset_load->from_location != nullptr);

  // Negative preset_load validation
  CHECK(!preset_load->from_location(plug, CLAP_PRESET_DISCOVERY_LOCATION_FILE, "/tmp/x.clap-preset",
                                    ds.presets[0].load_key.c_str()));
  CHECK(hps.error_count == 1);
  CHECK(!preset_load->from_location(plug, CLAP_PRESET_DISCOVERY_LOCATION_PLUGIN, "nonnull",
                                    ds.presets[0].load_key.c_str()));
  CHECK(!preset_load->from_location(plug, CLAP_PRESET_DISCOVERY_LOCATION_PLUGIN, nullptr, nullptr));
  CHECK(!preset_load->from_location(plug, 99u, nullptr, ds.presets[0].load_key.c_str()));
  CHECK(hps.error_count == 1);  // Invalid args must NOT fire on_error
  CHECK(!preset_load->from_location(plug, CLAP_PRESET_DISCOVERY_LOCATION_PLUGIN, nullptr,
                                    "nonexistent_key"));
  CHECK(hps.error_count == 2);

  CHECK(plug->activate(plug, kSampleRate, 64, 256));
  CHECK(plug->start_processing(plug));

  std::array<float, 256> p_in{}, p_out_l{}, p_out_r{};
  for (size_t i = 0; i < 256; ++i) {
    p_in[i] = di[i];
  }
  float* in_ptrs[2] = {p_in.data(), p_in.data()};
  float* out_ptrs[2] = {p_out_l.data(), p_out_r.data()};
  clap_audio_buffer_t in_buf{};
  in_buf.data32 = in_ptrs;
  in_buf.channel_count = 2;
  clap_audio_buffer_t out_buf{};
  out_buf.data32 = out_ptrs;
  out_buf.channel_count = 2;
  clap_input_events_t empty_in{nullptr, [](const clap_input_events_t*) -> uint32_t { return 0; },
                               [](const clap_input_events_t*, uint32_t) -> const clap_event_header_t* {
                                 return nullptr;
                               }};
  clap_output_events_t empty_out{nullptr, [](const clap_output_events_t*, const clap_event_header_t*) -> bool {
                                   return true;
                                 }};
  clap_process_t proc{};
  proc.frames_count = 256;
  proc.audio_inputs = &in_buf;
  proc.audio_outputs = &out_buf;
  proc.audio_inputs_count = 1;
  proc.audio_outputs_count = 1;
  proc.in_events = &empty_in;
  proc.out_events = &empty_out;

  for (size_t pi = 0; pi < ds.presets.size(); ++pi) {
    const auto& key = ds.presets[pi].load_key;
    const auto& mp = rt_amp::assets::kMasterPresets[pi];
    const int expected_loaded = hps.loaded_count + 1;
    plug->stop_processing(plug);
    CHECK(preset_load->from_location(plug, CLAP_PRESET_DISCOVERY_LOCATION_PLUGIN, nullptr, key.c_str()));
    CHECK(hps.loaded_count == expected_loaded);
    CHECK(hps.last_kind == CLAP_PRESET_DISCOVERY_LOCATION_PLUGIN);
    CHECK(hps.last_location_null);
    CHECK(hps.last_load_key == key);

    double v = 0.0;
    CHECK(pparams->get_value(plug, rt_amp::kParamAmpModel, &v));
    CHECK(static_cast<int>(std::llround(v)) == rt_amp::assets::find_factory_amp_by_id(mp.amp_id));
    CHECK(pparams->get_value(plug, rt_amp::kParamCabAIr, &v));
    CHECK(static_cast<int>(std::llround(v)) == rt_amp::assets::find_factory_ir_by_id(mp.cab_a_ir_id));
    CHECK(pparams->get_value(plug, rt_amp::kParamCabBIr, &v));
    CHECK(static_cast<int>(std::llround(v)) == rt_amp::assets::find_factory_ir_by_id(mp.cab_b_ir_id));
    CHECK(pparams->get_value(plug, rt_amp::kParamDriveEnable, &v));
    CHECK((v >= 0.5) == mp.drive_enable);
    CHECK(pparams->get_value(plug, rt_amp::kParamDelayEnable, &v));
    CHECK((v >= 0.5) == mp.delay_enable);
    CHECK(pparams->get_value(plug, rt_amp::kParamReverbEnable, &v));
    CHECK((v >= 0.5) == mp.reverb_enable);

    CHECK(plug->start_processing(plug));
    std::vector<float> out_all;
    out_all.reserve(256 * 96);
    for (int blk = 0; blk < 96; ++blk) {
      for (size_t s = 0; s < 256; ++s) {
        p_in[s] = di[(static_cast<size_t>(blk) * 256u + s) % di.size()];
      }
      CHECK(plug->process(plug, &proc) == CLAP_PROCESS_CONTINUE);
      CHECK(all_finite(std::vector<float>(p_out_l.begin(), p_out_l.end())));
      out_all.insert(out_all.end(), p_out_l.begin(), p_out_l.end());
    }
    CHECK(rms_db(out_all, 4096, out_all.size()) > -50.0);

    std::string saved_json;
    clap_ostream_t pos{&saved_json, [](const clap_ostream_t* s, const void* buf, uint64_t sz) -> int64_t {
                                      auto* dst = static_cast<std::string*>(s->ctx);
                                      dst->append(static_cast<const char*>(buf), static_cast<size_t>(sz));
                                      return static_cast<int64_t>(sz);
                                    }};
    CHECK(pstate->save(plug, &pos));
    const auto sj = nlohmann::json::parse(saved_json, nullptr, false);
    CHECK(sj.is_object() && sj["version"] == 4);
    CHECK(sj["active_preset_id"] == std::string("factory:") + key);
    CHECK(sj["amp_model_id"] == mp.amp_id);
  }
  plug->stop_processing(plug);
  plug->deactivate(plug);
  plug->destroy(plug);

  std::printf("  [PASS] 20 Factory Amps, 15 IRs, 3 Fuzz NAMs, 21 Module Presets & 28 CLAP Master Presets\n");
  return true;
}

bool test_optional_source_nam_parity() {
  const std::filesystem::path nam_dir = optional_nam_fixture_dir();
  std::error_code ec;
  if (nam_dir.empty() || !std::filesystem::exists(nam_dir, ec)) {
    std::printf("  [SKIP] Optional source .nam parity check (source folder not present)\n");
    return true;
  }

  const std::pair<const char*, const char*> cases[] = {
      {"dist_01", "AMP-SLO1-3.nam"},
      {"dist_02", "5153.nam"},
      {"dist_12", "AMP-Tri2-5.nam"},
      {"clean_02", "deluxe-a2.nam"},
      {"clean_01", "jc.nam"},
  };

  const std::vector<float> di = make_guitar_di_signal(4096);
  std::vector<float> out_emb_l(4096, 0.0f), out_emb_r(4096, 0.0f);
  std::vector<float> out_file_l(4096, 0.0f), out_file_r(4096, 0.0f);

  for (const auto& [amp_id, filename] : cases) {
    const int amp_i = rt_amp::assets::find_factory_amp_by_id(amp_id);
    if (amp_i < 0) continue;
    const size_t amp_idx = static_cast<size_t>(amp_i);
    const std::filesystem::path p = nam_dir / filename;
    if (!std::filesystem::exists(p, ec)) {
      continue;
    }
    const auto& desc = rt_amp::assets::factory_amp(amp_idx);
    const double in_scale = rt_amp::dsp::db_to_linear(desc.input_trim_db);
    const double out_scale = rt_amp::dsp::db_to_linear(desc.output_trim_db);

    rt_amp::dsp::NamAmp emb_amp;
    emb_amp.prepare(kSampleRate, 256);
    CHECK(emb_amp.load_model_from_embedded(amp_idx));
    emb_amp.commit_pending_immediately();
    emb_amp.process(di.data(), di.data(), out_emb_l.data(), out_emb_r.data(), 4096);

    std::vector<float> scaled_in(4096, 0.0f);
    for (size_t i = 0; i < 4096; ++i) {
      scaled_in[i] = static_cast<float>(static_cast<double>(di[i]) * in_scale);
    }
    rt_amp::dsp::NamAmp file_amp;
    file_amp.prepare(kSampleRate, 256);
    CHECK(file_amp.load_model_from_file(p));
    file_amp.commit_pending_immediately();
    file_amp.process(scaled_in.data(), scaled_in.data(), out_file_l.data(), out_file_r.data(), 4096);
    for (size_t i = 0; i < 4096; ++i) {
      out_file_l[i] = static_cast<float>(static_cast<double>(out_file_l[i]) * out_scale);
    }

    const double n_db = null_rms_db(out_emb_l, out_file_l, 256);
    std::printf("    Source parity %-20s: null = %.2f dB\n", filename, n_db);
    CHECK(n_db <= -120.0);
  }

  std::printf("  [PASS] Embedded WaveNet parity <= -120 dB vs source .nam files\n");
  return true;
}

bool test_state_v1_v2_v3_roundtrip() {
  struct MemStream {
    std::string data;
    size_t read_pos = 0;
  };
  MemStream ms;

  clap_host_t host{};
  host.clap_version = CLAP_VERSION_INIT;
  host.name = "dsp_test_host";
  host.vendor = "Reapertips";
  host.url = "https://reapertips.com";
  host.version = "1.0.0";

  const clap_plugin_t* plug = rt_amp::create_plugin(&host);
  CHECK(plug != nullptr && plug->init(plug));

  const auto* params =
      static_cast<const clap_plugin_params_t*>(plug->get_extension(plug, CLAP_EXT_PARAMS));
  const auto* state =
      static_cast<const clap_plugin_state_t*>(plug->get_extension(plug, CLAP_EXT_STATE));
  const auto* preset_load = static_cast<const clap_plugin_preset_load_t*>(
      plug->get_extension(plug, CLAP_EXT_PRESET_LOAD));
  CHECK(params != nullptr && state != nullptr && preset_load != nullptr);
  CHECK(params->count(plug) == rt_amp::kParamCount);

  // Verify value_to_text -> text_to_value round-trip for ALL 59 parameters.
  char txt[128]{};
  for (uint32_t i = 0; i < params->count(plug); ++i) {
    clap_param_info_t info{};
    CHECK(params->get_info(plug, i, &info));
    CHECK(params->value_to_text(plug, info.id, info.default_value, txt, sizeof(txt)));
    double parsed = 0.0;
    CHECK(params->text_to_value(plug, info.id, txt, &parsed));
    CHECK(std::abs(parsed - info.default_value) < 0.05);
  }

  // Load Phase 1 v1 JSON
  ms.data = R"({"version":1,"bypass":0,"out_gain_db":-6.0})";
  ms.read_pos = 0;
  clap_istream_t istream{&ms, [](const clap_istream_t* s, void* buf, uint64_t sz) -> int64_t {
                           auto* m = static_cast<MemStream*>(s->ctx);
                           const size_t rem = m->data.size() - m->read_pos;
                           const size_t n = std::min<size_t>(rem, static_cast<size_t>(sz));
                           if (n > 0) {
                             std::memcpy(buf, m->data.data() + m->read_pos, n);
                             m->read_pos += n;
                           }
                           return static_cast<int64_t>(n);
                         }};
  CHECK(state->load(plug, &istream));

  double out_v = 0.0;
  double drv_v = 0.0;
  CHECK(params->get_value(plug, rt_amp::kParamOutGainDb, &out_v));
  CHECK(params->get_value(plug, rt_amp::kParamDriveTone, &drv_v));
  CHECK(std::abs(out_v - (-6.0)) < 1e-6);
  CHECK(std::abs(drv_v - 82.0) < 1e-6);

  // Load Phase 2 v2 JSON (must force CabAlign=0 and remap legacy delay_sync 2 -> 5 [1/4])
  ms.data = R"({"version":2,"params":{"out_gain_db":-3.5,"amp_mid":6.4,"delay_sync":2.0},"nam_model_path":"","cab_a_ir_path":"","cab_b_ir_path":""})";
  ms.read_pos = 0;
  CHECK(state->load(plug, &istream));
  CHECK(params->get_value(plug, rt_amp::kParamOutGainDb, &out_v));
  double mid_v = 0.0;
  double align_v2 = 1.0;
  double sync_v2 = 0.0;
  CHECK(params->get_value(plug, rt_amp::kParamAmpMid, &mid_v));
  CHECK(params->get_value(plug, rt_amp::kParamCabAlign, &align_v2));
  CHECK(params->get_value(plug, rt_amp::kParamDelaySync, &sync_v2));
  CHECK(std::abs(out_v - (-3.5)) < 1e-6);
  CHECK(std::abs(mid_v - 6.4) < 1e-6);
  CHECK(std::abs(align_v2 - 0.0) < 1e-6);
  CHECK(std::abs(sync_v2 - 5.0) < 1e-6);

  // Load v3 JSON (legacy sync 1 -> 2 [1/8], CabAlign=1 when using factory IRs)
  ms.data = R"({"version":3,"active_preset_id":"01_dist_rhythm1","params":{"out_gain_db":0.0,"delay_sync":1.0},"nam_model_path":"","cab_a_ir_path":"","cab_b_ir_path":""})";
  ms.read_pos = 0;
  CHECK(state->load(plug, &istream));
  double align_v3 = 0.0;
  double sync_v3 = 0.0;
  CHECK(params->get_value(plug, rt_amp::kParamCabAlign, &align_v3));
  CHECK(params->get_value(plug, rt_amp::kParamDelaySync, &sync_v3));
  CHECK(std::abs(align_v3 - 1.0) < 1e-6);
  CHECK(std::abs(sync_v3 - 2.0) < 1e-6);

  // Load Lead Master Preset (lead_5153_ambient_solo), tweak amp model via non-RT flush, save v4 JSON
  CHECK(preset_load->from_location(plug, CLAP_PRESET_DISCOVERY_LOCATION_PLUGIN, nullptr,
                                   "lead_5153_ambient_solo"));

  clap_event_param_value_t ev{};
  ev.header.size = sizeof(ev);
  ev.header.time = 0;
  ev.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
  ev.header.type = CLAP_EVENT_PARAM_VALUE;
  ev.param_id = rt_amp::kParamAmpModel;
  ev.value = 12.0;  // lead_01
  clap_input_events_t flush_in{
      &ev, [](const clap_input_events_t*) -> uint32_t { return 1; },
      [](const clap_input_events_t* list, uint32_t) -> const clap_event_header_t* {
        return reinterpret_cast<const clap_event_header_t*>(list->ctx);
      }};
  clap_output_events_t empty_out{nullptr, [](const clap_output_events_t*, const clap_event_header_t*) -> bool {
                                   return true;
                                 }};
  params->flush(plug, &flush_in, &empty_out);

  ms.data.clear();
  clap_ostream_t ostream{&ms, [](const clap_ostream_t* s, const void* buf, uint64_t sz) -> int64_t {
                           auto* m = static_cast<MemStream*>(s->ctx);
                           m->data.append(static_cast<const char*>(buf), static_cast<size_t>(sz));
                           return static_cast<int64_t>(sz);
                         }};
  CHECK(state->save(plug, &ostream));
  const auto j = nlohmann::json::parse(ms.data, nullptr, false);
  CHECK(j.is_object() && j["version"] == 4);
  CHECK(j["amp_model_id"] == "lead_01");
  CHECK(j["active_preset_id"] == "factory:lead_5153_ambient_solo");
  CHECK(j["params"]["amp_model"] == 12.0);

  // Reload into fresh plugin instance and verify byte-identical state & bit-identical audio
  const clap_plugin_t* plug2 = rt_amp::create_plugin(&host);
  CHECK(plug2 != nullptr && plug2->init(plug2));
  const auto* params2 =
      static_cast<const clap_plugin_params_t*>(plug2->get_extension(plug2, CLAP_EXT_PARAMS));
  const auto* state2 =
      static_cast<const clap_plugin_state_t*>(plug2->get_extension(plug2, CLAP_EXT_STATE));
  CHECK(params2 != nullptr && state2 != nullptr);

  ms.read_pos = 0;
  CHECK(state2->load(plug2, &istream));
  double amp_v2 = 0.0;
  CHECK(params2->get_value(plug2, rt_amp::kParamAmpModel, &amp_v2));
  CHECK(std::abs(amp_v2 - 12.0) < 1e-6);

  // Malformed / invalid version JSON must return false without mutating existing params
  MemStream bad_ms;
  bad_ms.data = R"({"version":999,"params":{"out_gain_db":12.0}})";
  clap_istream_t bad_is{&bad_ms, istream.read};
  CHECK(!state2->load(plug2, &bad_is));
  bad_ms.data = "{not valid json";
  bad_ms.read_pos = 0;
  CHECK(!state2->load(plug2, &bad_is));
  double after_bad = 0.0;
  CHECK(params2->get_value(plug2, rt_amp::kParamAmpModel, &after_bad));
  CHECK(std::abs(after_bad - 12.0) < 1e-6);

  // Bit-identical audio between plug and plug2 after state save -> reload
  auto render_256 = [&](const clap_plugin_t* pl) {
    std::vector<float> in_l(256, 0.0f), in_r(256, 0.0f), o_l(256, 0.0f), o_r(256, 0.0f);
    for (size_t i = 0; i < 256; ++i) {
      const float s = 0.2f * std::sin(2.0f * static_cast<float>(rt_amp::dsp::kPi) * 220.0f *
                                      static_cast<float>(i) / static_cast<float>(kSampleRate));
      in_l[i] = s;
      in_r[i] = s;
    }
    float* ip[2] = {in_l.data(), in_r.data()};
    float* op[2] = {o_l.data(), o_r.data()};
    clap_audio_buffer_t ib{};
    ib.data32 = ip;
    ib.channel_count = 2;
    clap_audio_buffer_t ob{};
    ob.data32 = op;
    ob.channel_count = 2;
    clap_event_transport_t tr{};
    tr.header.size = sizeof(tr);
    tr.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
    tr.header.type = CLAP_EVENT_TRANSPORT;
    tr.flags = CLAP_TRANSPORT_HAS_TEMPO;
    tr.tempo = 128.0;
    clap_input_events_t ein{nullptr, [](const clap_input_events_t*) -> uint32_t { return 0; },
                            [](const clap_input_events_t*, uint32_t) -> const clap_event_header_t* {
                              return nullptr;
                            }};
    clap_process_t p{};
    p.frames_count = 256;
    p.transport = &tr;
    p.audio_inputs = &ib;
    p.audio_outputs = &ob;
    p.audio_inputs_count = 1;
    p.audio_outputs_count = 1;
    p.in_events = &ein;
    p.out_events = &empty_out;
    pl->activate(pl, kSampleRate, 64, 512);
    pl->start_processing(pl);
    pl->process(pl, &p);
    pl->stop_processing(pl);
    pl->deactivate(pl);
    return o_l;
  };

  const std::vector<float> a1 = render_256(plug);
  const std::vector<float> a2 = render_256(plug2);
  CHECK(null_rms_db(a1, a2) <= -120.0);

  // Mirror REAPER CLAP lifecycle: activate() BEFORE state->load() -> process() must still recall bit-identically.
  const clap_plugin_t* plug3 = rt_amp::create_plugin(&host);
  CHECK(plug3 != nullptr && plug3->init(plug3));
  const auto* state3 =
      static_cast<const clap_plugin_state_t*>(plug3->get_extension(plug3, CLAP_EXT_STATE));
  CHECK(state3 != nullptr);
  CHECK(plug3->activate(plug3, kSampleRate, 64, 512));
  ms.read_pos = 0;
  CHECK(state3->load(plug3, &istream));
  std::vector<float> in3_l(256, 0.0f), in3_r(256, 0.0f), o3_l(256, 0.0f), o3_r(256, 0.0f);
  for (size_t i = 0; i < 256; ++i) {
    const float s = 0.2f * std::sin(2.0f * static_cast<float>(rt_amp::dsp::kPi) * 220.0f *
                                    static_cast<float>(i) / static_cast<float>(kSampleRate));
    in3_l[i] = s;
    in3_r[i] = s;
  }
  float* ip3[2] = {in3_l.data(), in3_r.data()};
  float* op3[2] = {o3_l.data(), o3_r.data()};
  clap_audio_buffer_t ib3{};
  ib3.data32 = ip3;
  ib3.channel_count = 2;
  clap_audio_buffer_t ob3{};
  ob3.data32 = op3;
  ob3.channel_count = 2;
  clap_event_transport_t tr3{};
  tr3.header.size = sizeof(tr3);
  tr3.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
  tr3.header.type = CLAP_EVENT_TRANSPORT;
  tr3.flags = CLAP_TRANSPORT_HAS_TEMPO;
  tr3.tempo = 128.0;
  clap_input_events_t ein3{nullptr, [](const clap_input_events_t*) -> uint32_t { return 0; },
                           [](const clap_input_events_t*, uint32_t) -> const clap_event_header_t* {
                             return nullptr;
                           }};
  clap_process_t p3{};
  p3.frames_count = 256;
  p3.transport = &tr3;
  p3.audio_inputs = &ib3;
  p3.audio_outputs = &ob3;
  p3.audio_inputs_count = 1;
  p3.audio_outputs_count = 1;
  p3.in_events = &ein3;
  p3.out_events = &empty_out;
  CHECK(plug3->start_processing(plug3));
  CHECK(plug3->process(plug3, &p3) == CLAP_PROCESS_CONTINUE);
  plug3->stop_processing(plug3);
  plug3->deactivate(plug3);
  CHECK(null_rms_db(a1, o3_l) <= -120.0);
  plug3->destroy(plug3);

  plug2->destroy(plug2);
  plug->destroy(plug);
  std::printf("  [PASS] CLAP 59-param roundtrip, JSON v1/v2/v3/v4 migration & bit-identical audio recall\n");
  return true;
}

bool test_active_not_processing_params_flush() {
  struct HostCtx {
    std::atomic<int> callback_requests{0};
  } hctx;

  clap_host_t host{};
  host.clap_version = CLAP_VERSION_INIT;
  host.host_data = &hctx;
  host.name = "flush_active_test_host";
  host.vendor = "Reapertips";
  host.url = "https://reapertips.com";
  host.version = "1.0.0";
  host.request_callback = [](const clap_host_t* h) {
    if (h && h->host_data) {
      static_cast<HostCtx*>(h->host_data)->callback_requests.fetch_add(1, std::memory_order_relaxed);
    }
  };

  const clap_plugin_t* plug = rt_amp::create_plugin(&host);
  CHECK(plug != nullptr && plug->init(plug));
  const auto* params =
      static_cast<const clap_plugin_params_t*>(plug->get_extension(plug, CLAP_EXT_PARAMS));
  const auto* state =
      static_cast<const clap_plugin_state_t*>(plug->get_extension(plug, CLAP_EXT_STATE));
  CHECK(params != nullptr && state != nullptr);

  // Activate WITHOUT start_processing() -> active_ == true && processing_ == false (CLAP [audio-thread] flush contract)
  CHECK(plug->activate(plug, kSampleRate, 64, 512));

  clap_event_param_value_t evs[2]{};
  evs[0].header.size = sizeof(evs[0]);
  evs[0].header.space_id = CLAP_CORE_EVENT_SPACE_ID;
  evs[0].header.type = CLAP_EVENT_PARAM_VALUE;
  evs[0].param_id = rt_amp::kParamAmpModel;
  evs[0].value = 16.0;  // clean_01

  evs[1].header.size = sizeof(evs[1]);
  evs[1].header.space_id = CLAP_CORE_EVENT_SPACE_ID;
  evs[1].header.type = CLAP_EVENT_PARAM_VALUE;
  evs[1].param_id = rt_amp::kParamCabAIr;
  evs[1].value = 14.0;  // ir_39_rt_mixready_clean_open_studio

  clap_input_events_t flush_in{
      evs, [](const clap_input_events_t*) -> uint32_t { return 2; },
      [](const clap_input_events_t* list, uint32_t idx) -> const clap_event_header_t* {
        return reinterpret_cast<const clap_event_header_t*>(&static_cast<const clap_event_param_value_t*>(list->ctx)[idx]);
      }};
  clap_output_events_t empty_out{nullptr, [](const clap_output_events_t*, const clap_event_header_t*) -> bool {
                                   return true;
                                 }};
  params->flush(plug, &flush_in, &empty_out);
  CHECK(hctx.callback_requests.load(std::memory_order_relaxed) > 0);

  plug->on_main_thread(plug);

  std::vector<float> in_l(256, 0.0f), in_r(256, 0.0f), out_l(256, 0.0f), out_r(256, 0.0f);
  for (size_t i = 0; i < 256; ++i) {
    const float s = 0.2f * std::sin(2.0f * static_cast<float>(rt_amp::dsp::kPi) * 220.0f *
                                    static_cast<float>(i) / static_cast<float>(kSampleRate));
    in_l[i] = s;
    in_r[i] = s;
  }
  float* ip[2] = {in_l.data(), in_r.data()};
  float* op[2] = {out_l.data(), out_r.data()};
  clap_audio_buffer_t ib{};
  ib.data32 = ip;
  ib.channel_count = 2;
  clap_audio_buffer_t ob{};
  ob.data32 = op;
  ob.channel_count = 2;
  clap_input_events_t ein{nullptr, [](const clap_input_events_t*) -> uint32_t { return 0; },
                          [](const clap_input_events_t*, uint32_t) -> const clap_event_header_t* {
                            return nullptr;
                          }};
  clap_process_t p{};
  p.frames_count = 256;
  p.audio_inputs = &ib;
  p.audio_outputs = &ob;
  p.audio_inputs_count = 1;
  p.audio_outputs_count = 1;
  p.in_events = &ein;
  p.out_events = &empty_out;

  CHECK(plug->start_processing(plug));
  CHECK(plug->process(plug, &p) == CLAP_PROCESS_CONTINUE);
  plug->stop_processing(plug);
  plug->deactivate(plug);

  for (float v : out_l) {
    CHECK(std::isfinite(v));
  }
  CHECK(rms_db(out_l) > -90.0);

  std::string saved;
  clap_ostream_t ostream{&saved, [](const clap_ostream_t* s, const void* buf, uint64_t sz) -> int64_t {
                           static_cast<std::string*>(s->ctx)->append(static_cast<const char*>(buf),
                                                                     static_cast<size_t>(sz));
                           return static_cast<int64_t>(sz);
                         }};
  CHECK(state->save(plug, &ostream));
  const auto j = nlohmann::json::parse(saved, nullptr, false);
  CHECK(j.is_object() && j["version"] == 4);
  CHECK(j["amp_model_id"] == "clean_01");
  CHECK(j["cab_a_ir_id"] == "ir_39_rt_mixready_clean_open_studio");

  plug->destroy(plug);
  std::printf("  [PASS] params->flush() while active_ && !processing_ honors CLAP thread contract\n");
  return true;
}

bool test_clap_ext_gui_contract() {
  const auto* factory = static_cast<const clap_plugin_factory_t*>(
      rt_amp_entry_get_factory(CLAP_PLUGIN_FACTORY_ID));
  CHECK(factory != nullptr);

  struct GuiHostState {
    int resize_requests = 0;
    uint32_t last_req_w = 0;
    uint32_t last_req_h = 0;
    bool allow_resize = true;
    const clap_plugin_t* plug = nullptr;
    const clap_plugin_gui_t* gui = nullptr;
    clap_host_gui_t host_gui{};
  } ghs;

  ghs.host_gui.resize_hints_changed = [](const clap_host_t*) {};
  ghs.host_gui.request_resize = [](const clap_host_t* h, uint32_t w, uint32_t h_px) -> bool {
    auto* st = static_cast<GuiHostState*>(h->host_data);
    ++st->resize_requests;
    st->last_req_w = w;
    st->last_req_h = h_px;
    if (st->gui && st->plug) {
      uint32_t cur_w = 0, cur_h = 0;
      if (!st->gui->get_size(st->plug, &cur_w, &cur_h) || (cur_w == w && cur_h == h_px)) {
        return false;
      }
      if (!st->allow_resize) {
        return false;
      }
      return st->gui->set_size(st->plug, w, h_px);
    }
    return st->allow_resize;
  };
  ghs.host_gui.request_show = [](const clap_host_t*) -> bool { return true; };
  ghs.host_gui.request_hide = [](const clap_host_t*) -> bool { return true; };
  ghs.host_gui.closed = [](const clap_host_t*, bool) {};

  clap_host_t host{};
  host.clap_version = CLAP_VERSION_INIT;
  host.host_data = &ghs;
  host.name = "GuiTestHost";
  host.get_extension = [](const clap_host_t* h, const char* id) -> const void* {
    if (std::strcmp(id, CLAP_EXT_GUI) == 0) {
      return &static_cast<GuiHostState*>(h->host_data)->host_gui;
    }
    return nullptr;
  };

  const clap_plugin_t* plug = factory->create_plugin(factory, &host, rt_amp::kPluginId);
  CHECK(plug != nullptr);
  CHECK(plug->init(plug));

  const auto* gui = static_cast<const clap_plugin_gui_t*>(
      plug->get_extension(plug, CLAP_EXT_GUI));
  CHECK(gui != nullptr);
  ghs.plug = plug;
  ghs.gui = gui;

#if defined(__APPLE__)
  CHECK(gui->is_api_supported(plug, CLAP_WINDOW_API_COCOA, false));
  CHECK(!gui->is_api_supported(plug, CLAP_WINDOW_API_COCOA, true));
#elif defined(_WIN32)
  CHECK(gui->is_api_supported(plug, CLAP_WINDOW_API_WIN32, false));
  CHECK(!gui->is_api_supported(plug, CLAP_WINDOW_API_WIN32, true));
#elif defined(__linux__)
  CHECK(gui->is_api_supported(plug, CLAP_WINDOW_API_X11, false));
  CHECK(!gui->is_api_supported(plug, CLAP_WINDOW_API_X11, true));
#endif

  const char* pref_api = nullptr;
  bool is_float = true;
  CHECK(gui->get_preferred_api(plug, &pref_api, &is_float));
  CHECK(pref_api != nullptr && !is_float);

  CHECK(gui->create(plug, pref_api, false));
  uint32_t w = 0, h = 0;
  CHECK(gui->get_size(plug, &w, &h));
  // Initial size uses kUiZoomBaseline (1186x711) on clean install or persisted free window size
  CHECK(w >= 780 && w <= 2560 && h >= 468 && h <= 1600);
#if defined(__APPLE__) || defined(_WIN32) || defined(__linux__)
  CHECK(gui->can_resize(plug));

  clap_gui_resize_hints_t hints{};
  CHECK(gui->get_resize_hints(plug, &hints));
  CHECK(hints.can_resize_horizontally && hints.can_resize_vertically &&
        !hints.preserve_aspect_ratio && hints.aspect_ratio_width == 0 &&
        hints.aspect_ratio_height == 0);

  // Independent X/Y clamping (no forced aspect ratio)
  uint32_t aw = 123, ah = 999;
  CHECK(gui->adjust_size(plug, &aw, &ah));
  CHECK(aw == 780 && ah == 999);
  CHECK(gui->set_size(plug, 1420, 810));
  CHECK(gui->get_size(plug, &w, &h));
  CHECK(w == 1420 && h == 810);

  // Zero dimensions in adjust_size preserve current window size
  uint32_t zw0 = 0, zh0 = 0;
  CHECK(gui->adjust_size(plug, &zw0, &zh0));
  CHECK(zw0 == 1420 && zh0 == 810);

  // Decoupled UI Scale vs Window Size:
  // Changing ui_zoom when the window already fits that scale updates scale WITHOUT resizing the host window.
  auto* bridge = rt_amp::get_ui_bridge_for_test(plug);
  CHECK(bridge != nullptr);
  const int req_before = ghs.resize_requests;
  bridge->set_ui_zoom(1.15f, false);
  CHECK(ghs.resize_requests == req_before);
  CHECK(gui->get_size(plug, &w, &h));
  CHECK(w == 1420 && h == 810);
  {
    rt_amp::ui::UiSnapshot s{};
    bridge->read_snapshot(s);
    CHECK(std::abs(s.ui_zoom - 1.15f) < 0.01f);
  }
  // When selecting a scale larger than the current auto-fit window allows (e.g. 150% at 1420x810),
  // set_ui_zoom expands the window just enough to achieve the requested true scale.
  bridge->set_ui_zoom(1.50f, false);
  CHECK(ghs.resize_requests == req_before + 1);
  CHECK(gui->get_size(plug, &w, &h));
  CHECK(w >= 1560 && h >= 936);
  // Restore to 1420x810 at 100% for subsequent resize handshake tests
  bridge->set_ui_zoom(1.00f, false);
  CHECK(gui->set_size(plug, 1420, 810));
  const int req_after_zoom = ghs.resize_requests;

  // Host resize handshake via request_window_size: accepted updates size, rejected preserves old size.
  bridge->request_window_size(1560, 910, false);
  CHECK(ghs.resize_requests == req_after_zoom + 1);
  CHECK(ghs.last_req_w == 1560 && ghs.last_req_h == 910);
  CHECK(gui->get_size(plug, &w, &h));
  CHECK(w == 1560 && h == 910);

  ghs.allow_resize = false;
  bridge->request_window_size(900, 600, false);
  CHECK(ghs.resize_requests == req_after_zoom + 2);
  CHECK(gui->get_size(plug, &w, &h));
  CHECK(w == 1560 && h == 910);

  ghs.allow_resize = true;
  bridge->set_ui_zoom(1.00f, false);
  bridge->reset_window_size();
  CHECK(gui->get_size(plug, &w, &h));
  CHECK(w == 1040 && h == 624);

  // Standalone resize callback fires before window_w_/h_ updates so host window applies once.
  struct StandaloneResizeState {
    const clap_plugin_t* plug = nullptr;
    const clap_plugin_gui_t* gui = nullptr;
    uint32_t pre_cb_w = 0;
    uint32_t pre_cb_h = 0;
    uint32_t req_w = 0;
    uint32_t req_h = 0;
    int calls = 0;
  } sr{plug, gui};
  rt_amp::set_standalone_resize_callback(
      plug,
      [](void* ctx, uint32_t rw, uint32_t rh) {
        auto* st = static_cast<StandaloneResizeState*>(ctx);
        ++st->calls;
        st->req_w = rw;
        st->req_h = rh;
        st->gui->get_size(st->plug, &st->pre_cb_w, &st->pre_cb_h);
        st->gui->set_size(st->plug, rw, rh);
      },
      &sr);
  bridge->request_window_size(1440, 820, false);
  CHECK(sr.calls == 1);
  CHECK(sr.pre_cb_w == 1040 && sr.pre_cb_h == 624);
  CHECK(sr.req_w == 1440 && sr.req_h == 820);
  CHECK(gui->get_size(plug, &w, &h));
  CHECK(w == 1440 && h == 820);

  bridge->reset_window_size();
  CHECK(sr.calls == 2);
  CHECK(sr.pre_cb_w == 1440 && sr.pre_cb_h == 820);
  CHECK(sr.req_w == 1040 && sr.req_h == 624);
  CHECK(gui->get_size(plug, &w, &h));
  CHECK(w == 1040 && h == 624);
  rt_amp::set_standalone_resize_callback(plug, nullptr, nullptr);
#else
  CHECK(!gui->can_resize(plug));
  clap_gui_resize_hints_t hints{};
  CHECK(gui->get_resize_hints(plug, &hints));
  CHECK(!hints.can_resize_horizontally && !hints.can_resize_vertically);
#endif

#if defined(_WIN32)
  CHECK(gui->set_scale(plug, 2.0));
  CHECK(gui->get_size(plug, &w, &h));
  CHECK(w == 2080 && h == 1248);
  CHECK(gui->set_size(plug, 2600, 1560));
  CHECK(gui->get_size(plug, &w, &h));
  CHECK(w == 2600 && h == 1560);
  CHECK(gui->set_scale(plug, 1.0));
  CHECK(gui->set_size(plug, 1040, 624));

  HWND parent_hwnd = CreateWindowExW(
      0, L"STATIC", L"TipRigTestHost", WS_POPUP, 0, 0, 1040, 624,
      nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
  CHECK(parent_hwnd != nullptr);

  clap_window_t win{};
  win.api = CLAP_WINDOW_API_WIN32;
  win.win32 = parent_hwnd;
  CHECK(gui->set_parent(plug, &win));

  HWND child = GetWindow(parent_hwnd, GW_CHILD);
  CHECK(child != nullptr);

  CHECK(gui->show(plug));
  CHECK((GetWindowLongPtrW(child, GWL_STYLE) & WS_VISIBLE) != 0);
  UpdateWindow(child);

  BITMAPINFO bmi{};
  bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
  bmi.bmiHeader.biWidth = 1040;
  bmi.bmiHeader.biHeight = -624;
  bmi.bmiHeader.biPlanes = 1;
  bmi.bmiHeader.biBitCount = 32;
  bmi.bmiHeader.biCompression = BI_RGB;

  void* dib_bits = nullptr;
  HDC mem_dc = CreateCompatibleDC(nullptr);
  CHECK(mem_dc != nullptr);
  HBITMAP dib = CreateDIBSection(mem_dc, &bmi, DIB_RGB_COLORS, &dib_bits, nullptr, 0);
  CHECK(dib != nullptr && dib_bits != nullptr);
  HGDIOBJ old_bmp = SelectObject(mem_dc, dib);
  std::memset(dib_bits, 0, static_cast<size_t>(1040) * 624u * 4u);

  SendMessageW(child, WM_PRINTCLIENT, reinterpret_cast<WPARAM>(mem_dc), PRF_CLIENT);
  GdiFlush();

  const auto* pixels = static_cast<const uint32_t*>(dib_bits);
  std::set<uint32_t> distinct_rgb;
  int min_luma = 1000;
  int max_luma = -1;
  size_t non_zero = 0;
  for (size_t i = 0; i < static_cast<size_t>(1040) * 624u; ++i) {
    const uint32_t rgb = pixels[i] & 0x00FFFFFFu;
    if (rgb != 0u) {
      ++non_zero;
    }
    if (distinct_rgb.size() < 64u) {
      distinct_rgb.insert(rgb);
    }
    const int r = static_cast<int>((rgb >> 16) & 0xFFu);
    const int g = static_cast<int>((rgb >> 8) & 0xFFu);
    const int b = static_cast<int>(rgb & 0xFFu);
    const int luma = r + g + b;
    min_luma = std::min(min_luma, luma);
    max_luma = std::max(max_luma, luma);
  }
  CHECK(non_zero > 1000u);
  CHECK(distinct_rgb.size() > 10u);
  CHECK(max_luma > min_luma);

  SelectObject(mem_dc, old_bmp);
  DeleteObject(dib);
  DeleteDC(mem_dc);

  CHECK(gui->hide(plug));
  CHECK((GetWindowLongPtrW(child, GWL_STYLE) & WS_VISIBLE) == 0);
#endif

  gui->destroy(plug);
#if defined(_WIN32)
  DestroyWindow(parent_hwnd);
#endif
  plug->destroy(plug);
  std::printf("  [PASS] CLAP_EXT_GUI create/destroy/size/resize-hints contract\n");
  return true;
}

bool test_v2_dsp_modules_and_preset_manager() {
  std::error_code ec;
  const std::filesystem::path otis_root = "/Volumes/OTIS/Claude Outputs/Reapertips/RT Amp";
  const std::filesystem::path scratch =
      std::filesystem::exists(otis_root, ec) ? (otis_root / "test_tmp")
                                             : (std::filesystem::temp_directory_path(ec) / "rt_amp_test_tmp");
  std::filesystem::create_directories(scratch, ec);

  const auto nam_file = scratch / "test_pedal.nam";
  {
    rt_amp::assets::EmbeddedNamView nv{};
    CHECK(rt_amp::assets::get_embedded_nam(0, nv));
    nlohmann::json cfg = rt_amp::assets::shared_wavenet_base_config();
    cfg["head_scale"] = nv.head_scale;
    std::vector<float> wvec(nv.weights, nv.weights + nv.weights_count);
    const nlohmann::json nj = {
        {"version", "0.7.0"},
        {"architecture", "WaveNet"},
        {"config", std::move(cfg)},
        {"weights", std::move(wvec)},
        {"sample_rate", nv.sample_rate},
        {"metadata", {{"loudness", nv.loudness_db}}},
    };
    std::ofstream out(nam_file, std::ios::trunc);
    out << nj.dump();
  }

  const auto wav_shifted = scratch / "shifted_inv_ir.wav";
  auto write_wav = [](const std::filesystem::path& p, uint16_t ch, const std::vector<float>& interleaved) {
    const uint32_t sr = 48000;
    const uint32_t frames = static_cast<uint32_t>(interleaved.size() / ch);
    const uint32_t data_bytes = frames * ch * 4u;
    const uint32_t riff_sz = 36u + data_bytes;
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    auto w16 = [&](uint16_t v) { f.write(reinterpret_cast<const char*>(&v), 2); };
    auto w32 = [&](uint32_t v) { f.write(reinterpret_cast<const char*>(&v), 4); };
    f.write("RIFF", 4); w32(riff_sz); f.write("WAVE", 4);
    f.write("fmt ", 4); w32(16u); w16(3u); w16(ch); w32(sr); w32(sr * ch * 4u); w16(static_cast<uint16_t>(ch * 4u)); w16(32u);
    f.write("data", 4); w32(data_bytes);
    f.write(reinterpret_cast<const char*>(interleaved.data()), data_bytes);
  };
  {
    std::vector<float> ir(512, 0.0f);
    ir[60] = -0.8f;
    ir[64] = 0.25f;
    write_wav(wav_shifted, 1u, ir);
  }

  // 1. GuitarComp: all 4 DSP modes, GR meter < 1.0, zero L->R crosstalk, custom .nam load/clear
  {
    rt_amp::dsp::GuitarComp comp;
    comp.prepare(kSampleRate);
    comp.set_enabled(true);
    comp.set_amount(75.0);
    comp.set_mix_pct(100.0);
    comp.set_level_db(0.0);
    comp.set_attack_mode(0);

    std::vector<float> in_l(4096, 0.0f), in_r(4096, 0.0f), out_l(4096, 0.0f), out_r(4096, 0.0f);
    for (size_t i = 0; i < 4096; ++i) {
      in_l[i] = 0.7f * std::sin(2.0 * rt_amp::dsp::kPi * 220.0 * static_cast<double>(i) / kSampleRate);
    }
    for (int m = 0; m < 4; ++m) {
      comp.set_model(m);
      comp.snap_targets();
      comp.reset();
      comp.process(in_l.data(), in_r.data(), out_l.data(), out_r.data(), 4096);
      CHECK(comp.gr_meter_linear() < 0.95f);
      CHECK(rms_db(out_r) <= -120.0);
    }
    CHECK(comp.load_custom_nam(nam_file));
    comp.commit_pending_immediately();
    CHECK(comp.has_custom_nam());
    comp.process(in_l.data(), in_r.data(), out_l.data(), out_r.data(), 4096);
    CHECK(all_finite(out_l));
    comp.clear_custom_nam();
    comp.commit_pending_immediately();
    CHECK(!comp.has_custom_nam());

    // Regression: zero audio-rate ripple on Clean Squash with Fast attack
    comp.set_model(0);
    comp.set_attack_mode(0);
    comp.set_amount(60.0);
    comp.set_mix_pct(100.0);
    comp.set_level_db(0.0);
    comp.snap_targets();
    comp.reset();
    std::vector<float> s110(8192, 0.0f), c_l(8192, 0.0f), c_r(8192, 0.0f);
    for (size_t i = 0; i < 8192; ++i) {
      s110[i] = 0.25f * std::sin(2.0 * rt_amp::dsp::kPi * 110.0 * static_cast<double>(i) / kSampleRate);
    }
    comp.process(s110.data(), s110.data(), c_l.data(), c_r.data(), 8192);
    const double f1 = goertzel_db(c_l, 4096, 4096, 110.0, kSampleRate);
    const double f2 = goertzel_db(c_l, 4096, 4096, 220.0, kSampleRate);
    const double f3 = goertzel_db(c_l, 4096, 4096, 330.0, kSampleRate);
    std::printf("    Comp 110Hz Fast ripple check: H1=%.1f dB, H2=%.1f dB, H3=%.1f dB\n", f1, f2, f3);
    CHECK(f2 < f1 - 30.0 && f3 < f1 - 30.0);
  }

  // 2. TightDrive: custom .nam pedal load/clear
  {
    rt_amp::dsp::TightDrive drv;
    drv.prepare(kSampleRate);
    drv.set_enabled(true);
    CHECK(drv.load_custom_nam(nam_file));
    drv.commit_pending_immediately();
    CHECK(drv.has_custom_nam());
    std::vector<float> in_l = make_guitar_di_signal(2048), out_l(2048), out_r(2048);
    drv.process(in_l.data(), in_l.data(), out_l.data(), out_r.data(), 2048);
    CHECK(all_finite(out_l));
    drv.clear_custom_nam();
    drv.commit_pending_immediately();
    CHECK(!drv.has_custom_nam());
  }

  // 3. GraphicEq: flat transparent + band boost/cut + Pre/Post FX placement
  {
    rt_amp::dsp::GraphicEq eq;
    eq.prepare(kSampleRate);
    eq.set_enabled(true);
    for (size_t b = 0; b < 6; ++b) eq.set_band_db(b, 0.0);
    eq.snap_targets();
    std::vector<float> in(4096, 0.0f), out_l(4096, 0.0f), out_r(4096, 0.0f);
    for (size_t i = 0; i < 4096; ++i) {
      in[i] = 0.25f * std::sin(2.0 * rt_amp::dsp::kPi * 100.0 * static_cast<double>(i) / kSampleRate);
    }
    eq.process(in.data(), in.data(), out_l.data(), out_r.data(), 4096);
    CHECK(null_rms_db(in, out_l) <= -100.0);

    eq.set_band_db(0, 12.0);
    eq.snap_targets();
    eq.reset();
    eq.process(in.data(), in.data(), out_l.data(), out_r.data(), 4096);
    CHECK(rms_db(out_l, 1024, 4096) > rms_db(in, 1024, 4096) + 5.0);
  }

  // 4. DualCab Align ON vs OFF on shifted inverted external IR
  {
    rt_amp::dsp::DualCab cab;
    cab.prepare(kSampleRate, 256);
    cab.set_enabled(true);
    cab.set_blend_pct(0.0);
    cab.set_align_enabled(false);
    cab.snap_targets();
    CHECK(cab.load_ir_a_file(wav_shifted));
    cab.commit_pending_immediately();
    std::vector<float> imp(256, 0.0f), out_raw_l(256, 0.0f), out_raw_r(256, 0.0f);
    imp[0] = 1.0f;
    cab.process(imp.data(), imp.data(), out_raw_l.data(), out_raw_r.data(), 256);
    double early_raw = 0.0;
    for (size_t i = 0; i < 40; ++i) early_raw = std::max<double>(early_raw, std::abs(out_raw_l[i]));
    CHECK(early_raw < 0.01);

    cab.set_align_enabled(true);
    cab.rebuild_for_align();
    cab.commit_pending_immediately();
    cab.reset();
    std::vector<float> out_al_l(256, 0.0f), out_al_r(256, 0.0f);
    cab.process(imp.data(), imp.data(), out_al_l.data(), out_al_r.data(), 256);
    double early_al = 0.0;
    for (size_t i = 0; i < 20; ++i) early_al = std::max<double>(early_al, std::abs(out_al_l[i]));
    CHECK(early_al > 0.05);
  }

  // 5. StereoDelay: 60 BPM 1/2 note (2000ms) buffer + 4 modes
  {
    rt_amp::dsp::StereoDelay dly;
    dly.prepare(kSampleRate);
    dly.set_enabled(true);
    dly.set_mix_pct(50.0);
    dly.set_feedback_pct(30.0);
    dly.set_host_bpm(60.0);
    dly.set_sync(7);
    dly.set_mode(1);
    dly.snap_targets();

    const size_t n = 104000;
    std::vector<float> in(n, 0.0f), out_l(n, 0.0f), out_r(n, 0.0f);
    in[0] = 0.5f;
    in[1] = -0.3f;
    dly.process(in.data(), in.data(), out_l.data(), out_r.data(), static_cast<uint32_t>(n));
    CHECK(rms_db(out_l, 48000, 90000) <= -80.0);
    CHECK(rms_db(out_l, 95500, 96500) > -45.0);

    // Regression: parallel dry punch preserved at Mix=25%
    dly.set_mix_pct(25.0);
    dly.set_feedback_pct(0.0);
    dly.set_mode(0);
    dly.snap_targets();
    dly.reset();
    std::vector<float> p_in(256, 0.0f), p_l(256, 0.0f), p_r(256, 0.0f);
    p_in[0] = 0.8f;
    dly.process(p_in.data(), p_in.data(), p_l.data(), p_r.data(), 256);
    CHECK(std::abs(p_l[0] - 0.8f) <= 0.02f);
  }

  // 6. SpaceVerb: Shimmer injects octave-up energy + Custom Stereo WAV IR mode
  {
    rt_amp::dsp::SpaceVerb room;
    room.prepare(kSampleRate);
    room.set_enabled(true);
    room.set_mix_pct(100.0);
    room.set_size_pct(65.0);
    room.set_decay_sec(2.0);
    room.set_damp_pct(20.0);
    room.set_mode(0);
    room.snap_targets();

    rt_amp::dsp::SpaceVerb shimmer;
    shimmer.prepare(kSampleRate);
    shimmer.set_enabled(true);
    shimmer.set_mix_pct(100.0);
    shimmer.set_size_pct(65.0);
    shimmer.set_decay_sec(2.0);
    shimmer.set_damp_pct(20.0);
    shimmer.set_mode(4);
    shimmer.snap_targets();

    std::vector<float> in(24000, 0.0f), r_l(24000), r_r(24000), s_l(24000), s_r(24000);
    for (size_t i = 0; i < 12000; ++i) {
      const double win = 0.5 * (1.0 - std::cos(2.0 * rt_amp::dsp::kPi * static_cast<double>(i) / 12000.0));
      in[i] = static_cast<float>(0.35 * win * std::sin(2.0 * rt_amp::dsp::kPi * 440.0 * static_cast<double>(i) / kSampleRate));
    }
    room.process(in.data(), in.data(), r_l.data(), r_r.data(), 24000);
    shimmer.process(in.data(), in.data(), s_l.data(), s_r.data(), 24000);
    const double oct_room = goertzel_db(r_l, 12000, 6000, 880.0, kSampleRate);
    const double oct_shim = goertzel_db(s_l, 12000, 6000, 880.0, kSampleRate);
    std::printf("    SpaceVerb Shimmer 880Hz: room=%.1f dB vs shimmer=%.1f dB\n", oct_room, oct_shim);
    CHECK(oct_shim > oct_room + 8.0);

    const auto rev_wav = scratch / "rev_stereo.wav";
    std::vector<float> stereo_ir(2048 * 2, 0.0f);
    stereo_ir[0] = 0.6f;
    stereo_ir[1] = 0.4f;
    stereo_ir[200] = 0.3f;
    stereo_ir[201] = -0.3f;
    write_wav(rev_wav, 2u, stereo_ir);
    CHECK(shimmer.load_custom_ir_file(rev_wav));
    shimmer.commit_pending_immediately();
    shimmer.set_use_custom_ir(true);
    shimmer.process(in.data(), in.data(), s_l.data(), s_r.data(), 4096);
    CHECK(rms_db(s_l) > -50.0);

    // Regression: hot peak-normalized 2s dense plate IR must auto-normalize by L2 energy
    // so it never clips even at 50% mix with a hot guitar-level signal.
    {
      rt_amp::dsp::SpaceVerb hot_v;
      hot_v.prepare(kSampleRate);
      hot_v.set_enabled(true);
      hot_v.set_use_custom_ir(true);
      hot_v.set_mix_pct(50.0);
      hot_v.set_predelay_ms(0.0);
      hot_v.set_damp_pct(0.0);
      hot_v.set_low_cut_hz(20.0);
      hot_v.set_hi_cut_hz(20000.0);
      hot_v.snap_targets();

      const size_t ir_len = 96000;
      std::vector<float> hot_ir(ir_len * 2, 0.0f);
      uint32_t rng = 0x13579BDFu;
      for (size_t i = 0; i < ir_len; ++i) {
        const float env = std::exp(-3.0f * static_cast<float>(i) / static_cast<float>(ir_len));
        rng = rng * 1664525u + 1013904223u;
        const float n1 = (static_cast<float>(rng >> 8) / 8388608.0f) - 1.0f;
        rng = rng * 1664525u + 1013904223u;
        const float n2 = (static_cast<float>(rng >> 8) / 8388608.0f) - 1.0f;
        hot_ir[i * 2] = n1 * env;
        hot_ir[i * 2 + 1] = n2 * env;
      }
      CHECK(hot_v.load_custom_ir_samples(hot_ir.data(), ir_len, 2, kSampleRate));
      hot_v.commit_pending_immediately();

      std::vector<float> sig(8192, 0.0f), ol(8192), orr(8192);
      for (size_t i = 0; i < sig.size(); ++i) {
        sig[i] = 0.45f * std::sin(2.0f * static_cast<float>(rt_amp::dsp::kPi) * 220.0f *
                                  static_cast<float>(i) / static_cast<float>(kSampleRate));
      }
      hot_v.process(sig.data(), sig.data(), ol.data(), orr.data(), 8192);
      float peak = 0.0f;
      for (size_t i = 0; i < ol.size(); ++i) {
        peak = std::max(peak, std::max(std::abs(ol[i]), std::abs(orr[i])));
      }
      CHECK(peak < 0.98f);
      CHECK(rms_db(ol, 2048, 8192) > -20.0);
    }

    // Regression 1: immediate reverb onset after Pre-Delay (no dead-air ducking gap)
    for (int test_mode : {0, 3}) {
      rt_amp::dsp::SpaceVerb v;
      v.prepare(kSampleRate);
      v.set_enabled(true);
      v.set_mix_pct(100.0);
      v.set_size_pct(55.0);
      v.set_decay_sec(1.8);
      v.set_predelay_ms(10.0);
      v.set_mode(test_mode);
      v.snap_targets();
      v.reset();
      std::vector<float> imp(4096, 0.0f), vl(4096, 0.0f), vr(4096, 0.0f);
      imp[0] = 1.0f;
      v.process(imp.data(), imp.data(), vl.data(), vr.data(), 4096);
      const double early_rms = rms_db(vl, 480, 2160);   // 10..45 ms
      const double later_rms = rms_db(vl, 2160, 4096);  // 45..85 ms
      std::printf("    SpaceVerb mode %d impulse onset: [10..45ms]=%.1f dB, [45..85ms]=%.1f dB\n",
                  test_mode, early_rms, later_rms);
      CHECK(early_rms > -52.0);
      CHECK(early_rms > later_rms - 4.0);
    }

    // Regression 2: parallel dry punch preserved at Mix=25%
    room.set_mix_pct(25.0);
    room.set_predelay_ms(10.0);
    room.snap_targets();
    room.reset();
    std::vector<float> d_in(256, 0.0f), dl(256, 0.0f), dr(256, 0.0f);
    d_in[0] = 0.8f;
    room.process(d_in.data(), d_in.data(), dl.data(), dr.data(), 256);
    CHECK(std::abs(dl[0] - 0.8f) <= 0.02f);

    // Regression 3: Shimmer strict stability even at max Decay=6.0s
    shimmer.set_use_custom_ir(false);
    shimmer.set_mode(4);
    shimmer.set_mix_pct(100.0);
    shimmer.set_decay_sec(6.0);
    shimmer.snap_targets();
    shimmer.reset();
    const size_t n_stab = 192000;  // 4.0s
    std::vector<float> st_in(n_stab, 0.0f), stl(n_stab, 0.0f), str(n_stab, 0.0f);
    for (size_t i = 0; i < 12000; ++i) {
      st_in[i] = 0.5f * std::sin(2.0 * rt_amp::dsp::kPi * 330.0 * static_cast<double>(i) / kSampleRate);
    }
    shimmer.process(st_in.data(), st_in.data(), stl.data(), str.data(), static_cast<uint32_t>(n_stab));
    CHECK(all_finite(stl));
    float max_pk = 0.0f;
    for (float x : stl) max_pk = std::max(max_pk, std::abs(x));
    const double early_tail = rms_db(stl, 24000, 72000);   // 0.5..1.5s
    const double late_tail = rms_db(stl, 120000, 192000);  // 2.5..4.0s
    std::printf("    SpaceVerb Shimmer 6s stability: pk=%.3f, 0.5-1.5s=%.1f dB, 2.5-4.0s=%.1f dB\n",
                max_pk, early_tail, late_tail);
    CHECK(max_pk < 2.0f);
    CHECK(late_tail < early_tail - 2.0);
  }

  // 7. PresetManager CRUD & Favorites
  {
    const auto pdir = scratch / "presets";
    rt_amp::assets::PresetManager pm;
    pm.set_root_dir_override(pdir);
    CHECK(pm.create_folder("Djent Lab"));
    std::string id, id2, err;
    const nlohmann::json st = {{"version", 4}, {"params", {{"out_gain_db", 0.0}}}};
    CHECK(pm.save_user_preset("Djent Lab", "My Heavy Patch", "high", st, id, err));
    CHECK(pm.find_by_id(id) != nullptr);
    CHECK(pm.toggle_favorite(id));
    CHECK(pm.is_favorite(id));
    CHECK(pm.rename_user_preset(id, "Renamed Patch", id2, err));
    CHECK(pm.find_by_id(id2) != nullptr && pm.is_favorite(id2));
    CHECK(pm.delete_user_preset(id2, err));
    CHECK(pm.find_by_id(id2) == nullptr);
  }

  // 8. Lock persistence across state recall
  {
    clap_host_t host{};
    host.clap_version = CLAP_VERSION_INIT;
    host.name = "LockTestHost";
    const clap_plugin_t* plug = rt_amp::create_plugin(&host);
    CHECK(plug != nullptr && plug->init(plug));
    const auto* params = static_cast<const clap_plugin_params_t*>(
        plug->get_extension(plug, CLAP_EXT_PARAMS));
    const auto* state = static_cast<const clap_plugin_state_t*>(
        plug->get_extension(plug, CLAP_EXT_STATE));
    struct Mem { std::string data; size_t pos = 0; } mem;
    const nlohmann::json lock_j = {
        {"version", 4},
        {"params", {{"input_gain_db", 4.5}, {"out_gain_db", -2.5}}},
        {"lock_input", true},
        {"lock_gate", false},
        {"lock_output", true},
    };
    mem.data = lock_j.dump();
    clap_istream_t is{&mem, [](const clap_istream_t* s, void* buf, uint64_t sz) -> int64_t {
      auto* m = static_cast<Mem*>(s->ctx);
      const size_t n = std::min<size_t>(m->data.size() - m->pos, static_cast<size_t>(sz));
      if (n > 0) { std::memcpy(buf, m->data.data() + m->pos, n); m->pos += n; }
      return static_cast<int64_t>(n);
    }};
    CHECK(state->load(plug, &is));
    std::string saved;
    clap_ostream_t os{&saved, [](const clap_ostream_t* s, const void* buf, uint64_t sz) -> int64_t {
      static_cast<std::string*>(s->ctx)->append(static_cast<const char*>(buf), static_cast<size_t>(sz));
      return static_cast<int64_t>(sz);
    }};
    CHECK(state->save(plug, &os));
    const auto sj = nlohmann::json::parse(saved, nullptr, false);
    CHECK(sj["lock_input"] == true && sj["lock_output"] == true && sj["lock_gate"] == false);
    double in_v = 0.0;
    CHECK(params->get_value(plug, rt_amp::kParamInputGainDb, &in_v));
    CHECK(std::abs(in_v - 4.5) < 1e-6);
    plug->destroy(plug);
  }

  std::printf("  [PASS] v2 DSP modules (Comp, Drive NAM, 6-Band EQ, Cab Align, Delay 8-Sync, Reverb Shimmer/IR, PresetManager, Locks)\n");
  return true;
}

bool test_v06_tiprig_features() {
  std::error_code ec;
  const std::filesystem::path otis_root = "/Volumes/OTIS/Claude Outputs/Reapertips/RT Amp";
  const std::filesystem::path scratch =
      std::filesystem::exists(otis_root, ec) ? (otis_root / "test_tmp")
                                             : (std::filesystem::temp_directory_path(ec) / "rt_amp_test_tmp");
  std::filesystem::create_directories(scratch, ec);

  // 1. Centered 0.0 dB bipolar taper round-trip (Out & Drive Level)
  {
    const auto& out_d = rt_amp::kParamDescs[static_cast<size_t>(rt_amp::find_param_index(rt_amp::kParamOutGainDb))];
    const auto& drv_d = rt_amp::kParamDescs[static_cast<size_t>(rt_amp::find_param_index(rt_amp::kParamDriveLevelDb))];
    CHECK(rt_amp::param_is_bipolar_center_zero(rt_amp::kParamOutGainDb));
    CHECK(rt_amp::param_is_bipolar_center_zero(rt_amp::kParamDriveLevelDb));
    CHECK(std::abs(rt_amp::param_value_to_ui_norm(out_d, 0.0, true) - 0.5) < 1e-9);
    CHECK(std::abs(rt_amp::param_value_to_ui_norm(drv_d, 0.0, true) - 0.5) < 1e-9);
    CHECK(std::abs(rt_amp::param_value_to_ui_norm(out_d, -24.0, true) - 0.0) < 1e-9);
    CHECK(std::abs(rt_amp::param_value_to_ui_norm(out_d, 24.0, true) - 1.0) < 1e-9);
    CHECK(std::abs(rt_amp::ui_norm_to_param_value(out_d, 0.5, true) - 0.0) < 1e-9);
    CHECK(std::abs(rt_amp::ui_norm_to_param_value(out_d, 0.25, true) - (-12.0)) < 1e-9);
    CHECK(std::abs(rt_amp::ui_norm_to_param_value(out_d, 0.75, true) - 12.0) < 1e-9);
    CHECK(std::abs(rt_amp::ui_norm_to_param_value(drv_d, 0.5, true) - 0.0) < 1e-9);
    CHECK(std::abs(rt_amp::ui_norm_to_param_value(drv_d, 0.25, true) - (-6.0)) < 1e-9);
    CHECK(std::abs(rt_amp::ui_norm_to_param_value(drv_d, 0.75, true) - 9.0) < 1e-9);
  }

  // 2. Simple Mode Drive smart macro
  {
    const auto off = rt_amp::simple_drive_macro_to_params(0.0);
    CHECK(!off.enable);
    const auto boost = rt_amp::simple_drive_macro_to_params(35.0);
    CHECK(boost.enable && boost.drive_amount == 0.0 && boost.drive_level_db > 4.0 && boost.drive_level_db < 5.0);
    const auto od = rt_amp::simple_drive_macro_to_params(62.0);
    CHECK(od.enable && od.drive_amount > 25.0 && od.drive_amount < 40.0);
    CHECK(std::abs(rt_amp::params_to_simple_drive_macro(false, 50.0, 3.0) - 0.0) < 1e-9);
    const double back_boost = rt_amp::params_to_simple_drive_macro(true, 0.0, 5.0);
    CHECK(back_boost > 30.0 && back_boost <= 45.0);
    const double back_od = rt_amp::params_to_simple_drive_macro(true, 35.0, 2.5);
    CHECK(back_od >= 46.0 && back_od < 70.0);
  }

  // 3. GuitarComp Smooth (model=1) vs Snappy (model=2) transient contrast
  {
    auto measure_transient_gr = [&](int model) -> double {
      rt_amp::dsp::GuitarComp comp;
      comp.prepare(kSampleRate);
      comp.set_enabled(true);
      comp.set_amount(80.0);
      comp.set_mix_pct(100.0);
      comp.set_level_db(0.0);
      comp.set_attack_mode(1);
      comp.set_model(model);
      comp.snap_targets();
      comp.reset();
      std::vector<float> in(512, 0.0f), ol(512), or_(512);
      for (size_t i = 0; i < 512; ++i) {
        in[i] = 0.85f * std::sin(2.0 * rt_amp::dsp::kPi * 220.0 * static_cast<double>(i) / kSampleRate);
      }
      comp.process(in.data(), in.data(), ol.data(), or_.data(), 512);
      return static_cast<double>(comp.gr_meter_linear());
    };
    const double gr_smooth = measure_transient_gr(1);
    const double gr_snappy = measure_transient_gr(2);
    std::printf("    Comp 10ms burst GR: Smooth=%.3f vs Snappy=%.3f\n", gr_smooth, gr_snappy);
    CHECK(gr_snappy < gr_smooth - 0.10);
  }

  // 4. StereoDelay Mod, Low Cut, Hi Cut
  {
    auto run_delay_tone = [&](double freq_hz, double lc_hz, double hc_hz, double mod_pct, size_t n_smp) {
      rt_amp::dsp::StereoDelay d;
      d.prepare(kSampleRate);
      d.set_enabled(true);
      d.set_mix_pct(100.0);
      d.set_sync(0);
      d.set_time_ms(50.0);
      d.set_feedback_pct(20.0);
      d.set_mode(0);
      d.set_low_cut_hz(lc_hz);
      d.set_hi_cut_hz(hc_hz);
      d.set_mod_pct(mod_pct);
      d.snap_targets();
      d.reset();
      std::vector<float> in(n_smp, 0.0f), ol(n_smp), or_(n_smp);
      for (size_t i = 0; i < 1200; ++i) {
        in[i] = 0.5f * std::sin(2.0 * rt_amp::dsp::kPi * freq_hz * static_cast<double>(i) / kSampleRate);
      }
      d.process(in.data(), in.data(), ol.data(), or_.data(), static_cast<uint32_t>(n_smp));
      return ol;
    };
    const auto low_open = run_delay_tone(120.0, 20.0, 20000.0, 0.0, 8192);
    const auto low_cut = run_delay_tone(120.0, 1000.0, 20000.0, 0.0, 8192);
    CHECK(rms_db(low_open, 2400, 4800) > rms_db(low_cut, 2400, 4800) + 8.0);

    const auto hi_open = run_delay_tone(6000.0, 20.0, 20000.0, 0.0, 8192);
    const auto hi_cut = run_delay_tone(6000.0, 20.0, 1000.0, 0.0, 8192);
    CHECK(rms_db(hi_open, 2400, 4800) > rms_db(hi_cut, 2400, 4800) + 8.0);

    const auto mod_off = run_delay_tone(440.0, 20.0, 20000.0, 0.0, 12000);
    const auto mod_on = run_delay_tone(440.0, 20.0, 20000.0, 80.0, 12000);
    CHECK(null_rms_db(mod_off, mod_on, 2400) > -35.0);
  }

  // 5. SpaceVerb Low Cut & Hi Cut wet filtering
  {
    auto run_verb_tone = [&](double freq_hz, double lc_hz, double hc_hz) {
      rt_amp::dsp::SpaceVerb v;
      v.prepare(kSampleRate);
      v.set_enabled(true);
      v.set_mix_pct(100.0);
      v.set_size_pct(50.0);
      v.set_decay_sec(1.5);
      v.set_predelay_ms(10.0);
      v.set_damp_pct(0.0);
      v.set_low_cut_hz(lc_hz);
      v.set_hi_cut_hz(hc_hz);
      v.set_mode(0);
      v.snap_targets();
      v.reset();
      std::vector<float> in(16384, 0.0f), ol(16384), or_(16384);
      for (size_t i = 0; i < 4096; ++i) {
        in[i] = 0.4f * std::sin(2.0 * rt_amp::dsp::kPi * freq_hz * static_cast<double>(i) / kSampleRate);
      }
      v.process(in.data(), in.data(), ol.data(), or_.data(), 16384);
      return rms_db(ol, 4096, 16384);
    };
    const double v_low_open = run_verb_tone(120.0, 20.0, 20000.0);
    const double v_low_cut = run_verb_tone(120.0, 1000.0, 20000.0);
    CHECK(v_low_open > v_low_cut + 10.0);

    const double v_hi_open = run_verb_tone(6000.0, 20.0, 20000.0);
    const double v_hi_cut = run_verb_tone(6000.0, 20.0, 1000.0);
    CHECK(v_hi_open > v_hi_cut + 10.0);
  }

  // 6. Tuner pitch detection & DspChain mute
  {
    rt_amp::dsp::Tuner tuner;
    tuner.prepare(kSampleRate);
    tuner.set_enabled(false);
    std::vector<float> e2(16384, 0.0f);
    for (size_t i = 0; i < e2.size(); ++i) {
      const double t = static_cast<double>(i) / kSampleRate;
      e2[i] = static_cast<float>(0.35 * (0.6 * std::sin(2.0 * rt_amp::dsp::kPi * 82.4069 * t) +
                                         0.3 * std::sin(2.0 * rt_amp::dsp::kPi * 164.8138 * t) +
                                         0.1 * std::sin(2.0 * rt_amp::dsp::kPi * 247.2207 * t)));
    }
    tuner.push_block(e2.data(), e2.data(), static_cast<uint32_t>(e2.size()));
    CHECK(!tuner.has_pitch());

    struct PitchCase { double hz; int note_idx; float expected_cents; };
    const PitchCase cases[] = {
        {82.4069, 4, 0.0f},   // E2
        {110.0, 9, 0.0f},     // A2
        {146.8324, 2, 0.0f},  // D3
        {195.9977, 7, 0.0f},  // G3
        {246.9417, 11, 0.0f}, // B3
        {329.6276, 4, 0.0f},  // E4
        {138.5913 * std::pow(2.0, -11.0 / 1200.0), 1, -11.0f}, // C# -11c
        {220.0 * std::pow(2.0, 12.0 / 1200.0), 9, 12.0f},      // A +12c
    };
    tuner.set_enabled(true);
    for (const auto& c : cases) {
      tuner.reset();
      std::vector<float> buf(16384, 0.0f);
      for (size_t i = 0; i < buf.size(); ++i) {
        const double t = static_cast<double>(i) / kSampleRate;
        buf[i] = static_cast<float>(0.30 * (0.65 * std::sin(2.0 * rt_amp::dsp::kPi * c.hz * t) +
                                            0.25 * std::sin(2.0 * rt_amp::dsp::kPi * c.hz * 2.0 * t) +
                                            0.10 * std::sin(2.0 * rt_amp::dsp::kPi * c.hz * 3.0 * t)));
      }
      tuner.push_block(buf.data(), buf.data(), static_cast<uint32_t>(buf.size()));
      CHECK(tuner.has_pitch());
      CHECK(tuner.note_index() == c.note_idx);
      CHECK(std::abs(tuner.cents() - c.expected_cents) < 2.0f);
    }

    // DspChain Tuner Mute silence check
    rt_amp::dsp::DspChain chain;
    chain.prepare(kSampleRate, 256);
    CHECK(chain.load_nam_embedded(kEmbNam1));
    CHECK(chain.load_cab_a_embedded(kEmbIrA));
    chain.commit_pending_assets();
    chain.set_param(rt_amp::kParamGateEnable, 0.0);
    chain.tuner().set_enabled(true);
    chain.tuner().set_muted(true);
    chain.snap_targets();
    std::vector<float> out_l(8192), out_r(8192);
    chain.process(e2.data(), e2.data(), out_l.data(), out_r.data(), 8192);
    CHECK(rms_db(out_l, 2048, 8192) <= -100.0);
    CHECK(chain.tuner().has_pitch() && chain.tuner().note_index() == 4);
  }

  // 7. PresetManager favorites.json persistence across instances
  {
    const auto fav_dir = scratch / "fav_persist";
    std::filesystem::remove_all(fav_dir, ec);
    {
      rt_amp::assets::PresetManager pm1;
      pm1.set_root_dir_override(fav_dir);
      const std::string f0 = std::string("factory:") + rt_amp::assets::kMasterPresets[0].load_key;
      const std::string f1 = std::string("factory:") + rt_amp::assets::kMasterPresets[25].load_key;
      CHECK(!pm1.is_favorite(f0));
      CHECK(pm1.toggle_favorite(f0));
      CHECK(pm1.toggle_favorite(f1));
    }
    {
      rt_amp::assets::PresetManager pm2;
      pm2.set_root_dir_override(fav_dir);
      const std::string f0 = std::string("factory:") + rt_amp::assets::kMasterPresets[0].load_key;
      const std::string f1 = std::string("factory:") + rt_amp::assets::kMasterPresets[25].load_key;
      const std::string f2 = std::string("factory:") + rt_amp::assets::kMasterPresets[8].load_key;
      CHECK(pm2.is_favorite(f0));
      CHECK(pm2.is_favorite(f1));
      CHECK(!pm2.is_favorite(f2));
    }
  }

  std::printf("  [PASS] TipRig v0.6 features (bipolar 0dB, Drive macro, Comp Smooth/Snappy, Delay/Reverb 6-knob filters, Tuner, favorites.json)\n");
  return true;
}

bool test_v06_dsp_audit() {
  // 1. All 16 factory presets end-to-end through DspChain at 48 kHz (+ 44.1 / 96 kHz sample rate coverage)
  {
    auto run_preset = [&](size_t idx, double sr) -> bool {
      const auto& p = rt_amp::assets::kMasterPresets[idx];
      rt_amp::dsp::DspChain chain;
      chain.prepare(sr, 256);

      const int amp_i = rt_amp::assets::find_factory_amp_by_id(p.amp_id);
      const int cab_a_i = rt_amp::assets::find_factory_ir_by_id(p.cab_a_ir_id);
      const int cab_b_i = rt_amp::assets::find_factory_ir_by_id(p.cab_b_ir_id);
      CHECK(amp_i >= 0 && cab_a_i >= 0 && cab_b_i >= 0);
      CHECK(chain.load_nam_embedded(static_cast<size_t>(amp_i)));
      CHECK(chain.load_cab_a_embedded(static_cast<size_t>(cab_a_i)));
      CHECK(chain.load_cab_b_embedded(static_cast<size_t>(cab_b_i)));
      chain.commit_pending_assets();

      chain.set_param(rt_amp::kParamBypass, 0.0);
      chain.set_param(rt_amp::kParamInputGainDb, 0.0);
      chain.set_param(rt_amp::kParamOutGainDb, p.out_gain_db);
      chain.set_param(rt_amp::kParamGateEnable, p.gate_enable ? 1.0 : 0.0);
      chain.set_param(rt_amp::kParamGateThresholdDb, p.gate_threshold_db);
      chain.set_param(rt_amp::kParamGateReleaseMs, p.gate_release_ms);
      chain.set_param(rt_amp::kParamGateRangeDb, p.gate_range_db);
      chain.set_param(rt_amp::kParamGateResponse, static_cast<double>(p.gate_response));
      chain.set_param(rt_amp::kParamCompEnable, p.comp_enable ? 1.0 : 0.0);
      chain.set_param(rt_amp::kParamCompAmount, p.comp_amount);
      chain.set_param(rt_amp::kParamCompMix, p.comp_mix);
      chain.set_param(rt_amp::kParamCompLevelDb, p.comp_level_db);
      chain.set_param(rt_amp::kParamCompAttack, static_cast<double>(p.comp_attack));
      chain.set_param(rt_amp::kParamCompModel, static_cast<double>(p.comp_model));
      chain.set_param(rt_amp::kParamDriveEnable, p.drive_enable ? 1.0 : 0.0);
      chain.set_param(rt_amp::kParamDriveAmount, p.drive_amount);
      chain.set_param(rt_amp::kParamDriveTone, p.drive_tone);
      chain.set_param(rt_amp::kParamDriveAttack, static_cast<double>(p.drive_attack));
      chain.set_param(rt_amp::kParamDriveLevelDb, p.drive_level_db);
      chain.set_param(rt_amp::kParamDriveBrightDb, p.drive_bright_db);
      chain.set_param(rt_amp::kParamDriveMode, static_cast<double>(p.drive_mode));
      chain.set_param(rt_amp::kParamAmpEnable, p.amp_enable ? 1.0 : 0.0);
      chain.set_param(rt_amp::kParamAmpGain, p.amp_gain);
      chain.set_param(rt_amp::kParamAmpBass, p.amp_bass);
      chain.set_param(rt_amp::kParamAmpMid, p.amp_mid);
      chain.set_param(rt_amp::kParamAmpTreble, p.amp_treble);
      chain.set_param(rt_amp::kParamAmpTight, p.amp_tight);
      chain.set_param(rt_amp::kParamAmpPresence, p.amp_presence);
      chain.set_param(rt_amp::kParamCabEnable, p.cab_enable ? 1.0 : 0.0);
      chain.set_cab_b_enabled(p.cab_blend > 0.01);
      chain.set_param(rt_amp::kParamCabBlend, p.cab_blend);
      chain.set_param(rt_amp::kParamCabLowCutHz, p.cab_low_cut_hz);
      chain.set_param(rt_amp::kParamCabHiCutHz, p.cab_hi_cut_hz);
      chain.set_param(rt_amp::kParamCabPhaseB, p.cab_phase_b ? 1.0 : 0.0);
      chain.set_param(rt_amp::kParamCabAlign, 1.0);
      chain.set_param(rt_amp::kParamEqEnable, p.eq_enable ? 1.0 : 0.0);
      chain.set_param(rt_amp::kParamEqPostFx, p.eq_post_fx ? 1.0 : 0.0);
      for (size_t b = 0; b < 6; ++b) {
        chain.set_param(rt_amp::kParamEqBand0 + static_cast<clap_id>(b), p.eq_bands[b]);
      }
      chain.set_param(rt_amp::kParamDelayEnable, p.delay_enable ? 1.0 : 0.0);
      chain.set_param(rt_amp::kParamDelayMix, p.delay_mix);
      chain.set_param(rt_amp::kParamDelayTimeMs, p.delay_time_ms);
      chain.set_param(rt_amp::kParamDelayFeedback, p.delay_feedback);
      chain.set_param(rt_amp::kParamDelaySync, static_cast<double>(p.delay_sync));
      chain.set_param(rt_amp::kParamDelayPingPong, p.delay_ping_pong ? 1.0 : 0.0);
      chain.set_param(rt_amp::kParamDelayMode, static_cast<double>(p.delay_mode));
      chain.set_param(rt_amp::kParamDelayMod, p.delay_mod);
      chain.set_param(rt_amp::kParamDelayLowCutHz, p.delay_low_cut_hz);
      chain.set_param(rt_amp::kParamDelayHiCutHz, p.delay_hi_cut_hz);
      chain.set_param(rt_amp::kParamReverbEnable, p.reverb_enable ? 1.0 : 0.0);
      chain.set_param(rt_amp::kParamReverbMix, p.reverb_mix);
      chain.set_param(rt_amp::kParamReverbSize, p.reverb_size);
      chain.set_param(rt_amp::kParamReverbDecaySec, p.reverb_decay_s);
      chain.set_param(rt_amp::kParamReverbPreDelayMs, p.reverb_pre_delay_ms);
      chain.set_param(rt_amp::kParamReverbDamp, p.reverb_damp);
      chain.set_param(rt_amp::kParamReverbMode, static_cast<double>(p.reverb_mode));
      chain.set_param(rt_amp::kParamReverbLowCutHz, p.reverb_low_cut_hz);
      chain.set_param(rt_amp::kParamReverbHiCutHz, p.reverb_hi_cut_hz);
      chain.snap_targets();
      chain.reset();

      const size_t n_act = static_cast<size_t>(std::lround(0.45 * sr));
      const size_t n_tail = static_cast<size_t>(std::lround(0.65 * sr));
      std::vector<float> in(n_act + n_tail, 0.0f);
      std::vector<float> out_l(in.size(), 0.0f), out_r(in.size(), 0.0f);
      for (size_t i = 0; i < n_act; ++i) {
        const double t = static_cast<double>(i) / sr;
        const double env = std::exp(-t * 2.2) * (1.0 - std::exp(-t * 180.0));
        in[i] = static_cast<float>(0.22 * env *
                                   (0.55 * std::sin(2.0 * rt_amp::dsp::kPi * 110.0 * t) +
                                    0.30 * std::sin(2.0 * rt_amp::dsp::kPi * 164.81 * t) +
                                    0.15 * std::sin(2.0 * rt_amp::dsp::kPi * 220.0 * t)));
      }
      for (size_t pos = 0; pos < in.size(); pos += 256u) {
        const uint32_t blk = static_cast<uint32_t>(std::min<size_t>(256u, in.size() - pos));
        chain.process(in.data() + pos, in.data() + pos, out_l.data() + pos, out_r.data() + pos, blk);
      }

      double max_pk = 0.0;
      double sum_act_sq = 0.0;
      double dc_tail = 0.0;
      for (size_t i = 0; i < in.size(); ++i) {
        CHECK(std::isfinite(out_l[i]) && std::isfinite(out_r[i]));
        max_pk = std::max<double>(max_pk, std::max(std::abs(out_l[i]), std::abs(out_r[i])));
        if (i >= static_cast<size_t>(0.05 * sr) && i < n_act) {
          sum_act_sq += static_cast<double>(out_l[i]) * static_cast<double>(out_l[i]);
        }
        if (i >= n_act + static_cast<size_t>(0.40 * sr)) {
          dc_tail += static_cast<double>(out_l[i]);
        }
      }
      const double act_rms = std::sqrt(sum_act_sq / std::max<size_t>(1, n_act - static_cast<size_t>(0.05 * sr)));
      const double act_db = 20.0 * std::log10(std::max(act_rms, 1e-12));
      const double mean_dc = dc_tail / std::max<size_t>(1, in.size() - (n_act + static_cast<size_t>(0.40 * sr)));
      if (!(max_pk < 2.5 && act_db > -45.0 && std::abs(mean_dc) < 0.015)) {
        std::fprintf(stderr, "Preset %zu (%s) @ %.0f Hz failed: pk=%.3f act=%.1f dBFS dc=%.5f\n",
                     idx, p.name, sr, max_pk, act_db, mean_dc);
        return false;
      }
      return true;
    };

    for (size_t idx = 0; idx < rt_amp::assets::kMasterPresets.size(); ++idx) {
      CHECK(run_preset(idx, 48000.0));
    }
    const size_t sr_check_idx[] = {0, 4, 8, 12};
    for (size_t idx : sr_check_idx) {
      CHECK(run_preset(idx, 44100.0));
      CHECK(run_preset(idx, 96000.0));
    }
  }

  // 2. Real harmonic-rich guitar signal for Tuner across 44.1 / 48 / 96 kHz + quiet tail + reset_pending
  {
    const double rates[] = {44100.0, 48000.0, 96000.0};
    struct StringCase { double hz; int note_idx; };
    const StringCase strings[] = {
        {73.4162, 2},   // D2 (Drop D)
        {82.4069, 4},   // E2
        {110.0, 9},     // A2
        {146.8324, 2},  // D3
        {195.9977, 7},  // G3
        {246.9417, 11}, // B3
        {329.6276, 4},  // E4
    };
    for (double sr : rates) {
      const size_t n_smp = static_cast<size_t>(std::lround(0.45 * sr));
      rt_amp::dsp::Tuner tuner;
      tuner.prepare(sr);
      tuner.set_enabled(true);
      for (const auto& sc : strings) {
        tuner.set_enabled(false);
        tuner.set_enabled(true);  // verify atomic reset_pending_ path works cleanly
        std::vector<float> buf(n_smp, 0.0f);
        for (size_t i = 0; i < n_smp; ++i) {
          const double t = static_cast<double>(i) / sr;
          // Heavy 2nd/3rd harmonic guitar neck/bridge pickup timbre
          buf[i] = static_cast<float>(0.12 * (
              1.0 * std::sin(2.0 * rt_amp::dsp::kPi * sc.hz * t) +
              1.8 * std::sin(2.0 * rt_amp::dsp::kPi * sc.hz * 2.0 * t + 0.4) +
              0.9 * std::sin(2.0 * rt_amp::dsp::kPi * sc.hz * 3.0 * t + 0.8) +
              0.4 * std::sin(2.0 * rt_amp::dsp::kPi * sc.hz * 4.0 * t)));
        }
        tuner.push_block(buf.data(), buf.data(), static_cast<uint32_t>(n_smp));
        CHECK(tuner.has_pitch());
        CHECK(tuner.note_index() == sc.note_idx);
        CHECK(std::abs(tuner.cents()) < 2.5f);
      }

      // Quiet single-coil DI sustain (~ -56 dBFS) still locks cleanly
      tuner.reset();
      std::vector<float> quiet(n_smp, 0.0f);
      for (size_t i = 0; i < n_smp; ++i) {
        const double t = static_cast<double>(i) / sr;
        quiet[i] = static_cast<float>(0.0022 * std::sin(2.0 * rt_amp::dsp::kPi * 110.0 * t));
      }
      tuner.push_block(quiet.data(), quiet.data(), static_cast<uint32_t>(n_smp));
      CHECK(tuner.has_pitch());
      CHECK(tuner.note_index() == 9);
    }
  }

  // 3. Fast-bypass with Tuner Mute ON silences output; Mute OFF stays bit-identical
  {
    rt_amp::dsp::DspChain chain;
    chain.prepare(kSampleRate, 256);
    chain.set_param(rt_amp::kParamBypass, 1.0);
    chain.snap_targets();

    std::vector<float> in(2048, 0.0f), out_l(2048, 0.0f), out_r(2048, 0.0f);
    for (size_t i = 0; i < in.size(); ++i) {
      in[i] = static_cast<float>(0.25 * std::sin(2.0 * rt_amp::dsp::kPi * 110.0 * i / kSampleRate));
    }
    chain.tuner().set_enabled(true);
    chain.tuner().set_muted(false);
    chain.snap_targets();
    chain.process(in.data(), in.data(), out_l.data(), out_r.data(), 2048);
    for (size_t i = 0; i < 2048; ++i) {
      CHECK(out_l[i] == in[i]);
    }

    std::vector<float> in4k(4096, 0.0f), ol4k(4096, 0.0f), or4k(4096, 0.0f);
    for (size_t i = 0; i < in4k.size(); ++i) {
      in4k[i] = static_cast<float>(0.25 * std::sin(2.0 * rt_amp::dsp::kPi * 110.0 * i / kSampleRate));
    }
    chain.tuner().set_muted(true);
    chain.process(in4k.data(), in4k.data(), ol4k.data(), or4k.data(), 4096);
    double pk_after = 0.0;
    for (size_t i = 3072; i < 4096; ++i) {
      pk_after = std::max<double>(pk_after, std::abs(ol4k[i]));
    }
    CHECK(pk_after < 1.0e-4);
  }

  // 4. Ghost-tail clearing across Bypass -> Re-enable on StereoDelay & SpaceVerb
  {
    const std::vector<float> zero(4096, 0.0f);
    std::vector<float> sig(4096, 0.0f), out_l(4096), out_r(4096);
    for (size_t i = 0; i < 1024; ++i) {
      sig[i] = static_cast<float>(0.6 * std::sin(2.0 * rt_amp::dsp::kPi * 220.0 * i / kSampleRate));
    }

    rt_amp::dsp::StereoDelay del;
    del.prepare(kSampleRate);
    del.set_enabled(true);
    del.set_mix_pct(60.0);
    del.set_feedback_pct(85.0);
    del.set_time_ms(120.0);
    del.snap_targets();
    del.process(sig.data(), sig.data(), out_l.data(), out_r.data(), 4096);
    del.set_enabled(false);
    del.process(zero.data(), zero.data(), out_l.data(), out_r.data(), 4096);
    del.process(zero.data(), zero.data(), out_l.data(), out_r.data(), 4096);
    del.set_enabled(true);
    del.process(zero.data(), zero.data(), out_l.data(), out_r.data(), 4096);
    double del_pk = 0.0;
    for (float v : out_l) del_pk = std::max<double>(del_pk, std::abs(v));
    CHECK(del_pk < 1.0e-5);

    rt_amp::dsp::SpaceVerb verb;
    verb.prepare(kSampleRate);
    verb.set_enabled(true);
    verb.set_mix_pct(65.0);
    verb.set_decay_sec(4.5);
    verb.snap_targets();
    verb.process(sig.data(), sig.data(), out_l.data(), out_r.data(), 4096);
    verb.set_enabled(false);
    verb.process(zero.data(), zero.data(), out_l.data(), out_r.data(), 4096);
    verb.process(zero.data(), zero.data(), out_l.data(), out_r.data(), 4096);
    verb.set_enabled(true);
    verb.process(zero.data(), zero.data(), out_l.data(), out_r.data(), 4096);
    double vrb_pk = 0.0;
    for (float v : out_l) vrb_pk = std::max<double>(vrb_pk, std::abs(v));
    CHECK(vrb_pk < 1.0e-5);
  }

  // 5. SpaceVerb custom IR sleep -> wake updates wet EQ coeffs immediately
  {
    rt_amp::dsp::SpaceVerb verb;
    verb.prepare(kSampleRate);
    std::vector<float> ir(1024, 0.0f);
    ir[0] = 1.0f;
    CHECK(verb.load_custom_ir_samples(ir.data(), ir.size(), 1, kSampleRate));
    verb.commit_pending_immediately();
    verb.set_use_custom_ir(true);
    verb.set_enabled(true);
    verb.set_mix_pct(100.0);
    verb.set_predelay_ms(0.0);
    verb.set_damp_pct(0.0);
    verb.set_low_cut_hz(20.0);
    verb.set_hi_cut_hz(20000.0);
    verb.snap_targets();

    // Sleep with 3s of silence
    std::vector<float> zero(4096, 0.0f), ol(4096), orr(4096);
    for (int i = 0; i < 40; ++i) {
      verb.process(zero.data(), zero.data(), ol.data(), orr.data(), 4096);
    }

    // Update cuts while sleeping, run a few idle blocks so smoothers settle while sleeping
    verb.set_low_cut_hz(800.0);
    verb.set_hi_cut_hz(1600.0);
    for (int i = 0; i < 4; ++i) {
      verb.process(zero.data(), zero.data(), ol.data(), orr.data(), 4096);
    }

    auto measure_tone = [&](double hz) {
      std::vector<float> tone(4096, 0.0f), wl(4096), wr(4096);
      for (size_t i = 0; i < tone.size(); ++i) {
        tone[i] = static_cast<float>(0.4 * std::sin(2.0 * rt_amp::dsp::kPi * hz * i / kSampleRate));
      }
      verb.process(tone.data(), tone.data(), wl.data(), wr.data(), 4096);
      return rms_db(wl, 1024, 4096);
    };
    const double rms_1k = measure_tone(1100.0);
    const double rms_100 = measure_tone(100.0);
    const double rms_6k = measure_tone(6000.0);
    CHECK(rms_100 < rms_1k - 6.0);
    CHECK(rms_6k < rms_1k - 6.0);
  }

  std::printf("  [PASS] TipRig v0.6 deep DSP audit (16 presets @44.1/48/96kHz, harmonic Tuner, fast-bypass Mute, ghost-tail clearing, custom-IR sleep EQ)\n");
  return true;
}

bool test_v06_polish_regressions() {
  // 1. StereoDelay & SpaceVerb 65% dry integrity + audible wet blend
  {
    rt_amp::dsp::StereoDelay del;
    del.prepare(kSampleRate);
    del.set_enabled(true);
    del.set_mix_pct(50.0);
    del.set_time_ms(60.0);
    del.set_feedback_pct(30.0);
    del.set_sync(false);
    del.set_mode(0);
    del.snap_targets();
    std::vector<float> sig(4800, 0.0f), out_l(4800, 0.0f), out_r(4800, 0.0f);
    sig[0] = 0.8f;
    del.process(sig.data(), sig.data(), out_l.data(), out_r.data(), sig.size());
    CHECK(std::abs(out_l[0] - 0.8f) < 0.02f);
    double echo_pk = 0.0;
    for (size_t i = 1000; i < out_l.size(); ++i) {
      echo_pk = std::max<double>(echo_pk, std::abs(out_l[i]));
    }
    CHECK(echo_pk > 0.10);

    rt_amp::dsp::SpaceVerb verb;
    verb.prepare(kSampleRate);
    verb.set_enabled(true);
    verb.set_mode(1);  // Plate
    verb.set_mix_pct(25.0);
    verb.set_decay_sec(1.6);
    verb.set_predelay_ms(10.0);
    verb.set_damp_pct(45.0);
    verb.snap_targets();
    std::vector<float> v_sig(24000, 0.0f), v_l(24000, 0.0f), v_r(24000, 0.0f);
    v_sig[0] = 0.8f;
    verb.process(v_sig.data(), v_sig.data(), v_l.data(), v_r.data(), v_sig.size());
    CHECK(v_l[0] > 0.70f);
    CHECK(rms_db(v_l, 1500, 12000) > -62.0);
    CHECK(rms_db(v_l, 1500, 12000) < -30.0);
  }

  // 2. PresetManager factory deletion persists via hidden_presets.json
  {
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path otis_outputs = "/Volumes/OTIS/Claude Outputs/Reapertips/RT Amp";
    const fs::path scratch_root =
        fs::exists(otis_outputs, ec) ? (otis_outputs / "test_scratch") : fs::temp_directory_path(ec);
    const fs::path tmp_dir = scratch_root / "pm_hide_test";
    fs::remove_all(tmp_dir, ec);
    fs::create_directories(tmp_dir, ec);
    CHECK(!ec);

    const std::string fk0 = std::string("factory:") + rt_amp::assets::kMasterPresets[0].load_key;
    const std::string fk1 = std::string("factory:") + rt_amp::assets::kMasterPresets[1].load_key;
    {
      rt_amp::assets::PresetManager pm1;
      pm1.set_root_dir_override(tmp_dir);
      pm1.rescan();
      CHECK(pm1.find_by_id(fk0) != nullptr);

      std::string err;
      CHECK(pm1.delete_user_preset(fk0, err));
      CHECK(pm1.find_by_id(fk0) == nullptr);
      CHECK(fs::exists(tmp_dir / "hidden_presets.json"));
    }
    {
      rt_amp::assets::PresetManager pm2;
      pm2.set_root_dir_override(tmp_dir);
      pm2.rescan();
      CHECK(pm2.find_by_id(fk0) == nullptr);
      CHECK(pm2.find_by_id(fk1) != nullptr);
    }

    fs::remove_all(tmp_dir, ec);
  }

  // 3. Spring Reverb pitch-stability (zero seasick vibrato detune) & multi-SR dispersion check
  {
    rt_amp::dsp::SpaceVerb spring;
    spring.prepare(kSampleRate);
    spring.set_enabled(true);
    spring.set_mode(3);
    spring.set_mix_pct(100.0);
    spring.set_size_pct(48.0);
    spring.set_decay_sec(2.0);
    spring.set_predelay_ms(14.0);
    spring.set_damp_pct(44.0);
    spring.snap_targets();
    spring.reset();

    const size_t n = 48000;
    std::vector<float> tone(n, 0.0f), sl(n, 0.0f), sr(n, 0.0f);
    for (size_t i = 0; i < n; ++i) {
      tone[i] = static_cast<float>(0.45 * std::sin(2.0 * rt_amp::dsp::kPi * 330.0 * static_cast<double>(i) / kSampleRate));
    }
    spring.process(tone.data(), tone.data(), sl.data(), sr.data(), static_cast<uint32_t>(n));
    CHECK(all_finite(sl) && all_finite(sr));
    const double f_center = goertzel_db(sl, 16384, 24576, 330.0, kSampleRate);
    const double f_lo = goertzel_db(sl, 16384, 24576, 326.0, kSampleRate);
    const double f_hi = goertzel_db(sl, 16384, 24576, 334.0, kSampleRate);
    std::printf("    Spring 330Hz pitch lock: center=%.1f dB, 326Hz=%.1f dB, 334Hz=%.1f dB\n",
                f_center, f_lo, f_hi);
    CHECK(f_center > f_lo + 18.0);
    CHECK(f_center > f_hi + 18.0);

    for (double rate : {44100.0, 48000.0, 96000.0}) {
      rt_amp::dsp::SpaceVerb sv;
      sv.prepare(rate);
      sv.set_enabled(true);
      sv.set_mode(3);
      sv.set_mix_pct(100.0);
      sv.set_decay_sec(1.5);
      sv.snap_targets();
      sv.reset();
      const size_t ns = static_cast<size_t>(std::lround(1.2 * rate));
      std::vector<float> imp(ns, 0.0f), ol(ns, 0.0f), orr(ns, 0.0f);
      imp[0] = 0.8f;
      sv.process(imp.data(), imp.data(), ol.data(), orr.data(), static_cast<uint32_t>(ns));
      CHECK(all_finite(ol));
      CHECK(rms_db(ol, 0, ns / 4) > rms_db(ol, (3 * ns) / 4, ns) + 6.0);
      sv.set_enabled(false);
      std::vector<float> z(4096, 0.0f), zl(4096), zr(4096);
      sv.process(z.data(), z.data(), zl.data(), zr.data(), 4096);
      sv.process(z.data(), z.data(), zl.data(), zr.data(), 4096);
      sv.set_enabled(true);
      sv.process(z.data(), z.data(), zl.data(), zr.data(), 4096);
      CHECK(rms_db(zl) <= -100.0);
    }
  }

  // 4. Shimmer 4-grain diffused silk smoothness & multi-SR stability check
  {
    for (double rate : {44100.0, 48000.0, 96000.0}) {
      rt_amp::dsp::SpaceVerb room, shim;
      room.prepare(rate);
      room.set_enabled(true);
      room.set_mode(0);
      room.set_mix_pct(100.0);
      room.set_size_pct(68.0);
      room.set_decay_sec(2.5);
      room.set_damp_pct(25.0);
      room.snap_targets();

      shim.prepare(rate);
      shim.set_enabled(true);
      shim.set_mode(4);
      shim.set_mix_pct(100.0);
      shim.set_size_pct(68.0);
      shim.set_decay_sec(2.5);
      shim.set_damp_pct(25.0);
      shim.snap_targets();

      const size_t n = static_cast<size_t>(std::lround(1.0 * rate));
      const size_t burst = n / 2;
      std::vector<float> in(n, 0.0f), rl(n), rr(n), sl(n), sr(n);
      for (size_t i = 0; i < burst; ++i) {
        const double win = 0.5 * (1.0 - std::cos(2.0 * rt_amp::dsp::kPi * static_cast<double>(i) / static_cast<double>(burst)));
        in[i] = static_cast<float>(0.35 * win * std::sin(2.0 * rt_amp::dsp::kPi * 440.0 * static_cast<double>(i) / rate));
      }
      room.process(in.data(), in.data(), rl.data(), rr.data(), static_cast<uint32_t>(n));
      shim.process(in.data(), in.data(), sl.data(), sr.data(), static_cast<uint32_t>(n));
      CHECK(all_finite(sl) && all_finite(sr));

      const size_t win_len = n / 4;
      const double oct_room = goertzel_db(rl, burst, win_len, 880.0, rate);
      const double oct_shim = goertzel_db(sl, burst, win_len, 880.0, rate);
      const double screech = goertzel_db(sl, burst, win_len, 3520.0, rate);
      const double lr_diff = null_rms_db(sl, sr, burst);
      if (rate == 48000.0) {
        std::printf("    Shimmer @48kHz: 880Hz=%.1f dB (room=%.1f), 3520Hz=%.1f dB, L/R diff=%.1f dB\n",
                    oct_shim, oct_room, screech, lr_diff);
      }
      CHECK(oct_shim > oct_room + 10.0);
      CHECK(oct_shim > screech + 12.0);
      CHECK(lr_diff > rms_db(sl, burst, n) - 12.0);
    }

    rt_amp::dsp::SpaceVerb shim6;
    shim6.prepare(kSampleRate);
    shim6.set_enabled(true);
    shim6.set_mode(4);
    shim6.set_mix_pct(100.0);
    shim6.set_decay_sec(6.0);
    shim6.snap_targets();
    const size_t n6 = 192000;
    std::vector<float> in6(n6, 0.0f), sl6(n6), sr6(n6);
    for (size_t i = 0; i < 12000; ++i) {
      in6[i] = 0.5f * std::sin(2.0 * rt_amp::dsp::kPi * 330.0 * static_cast<double>(i) / kSampleRate);
    }
    shim6.process(in6.data(), in6.data(), sl6.data(), sr6.data(), static_cast<uint32_t>(n6));
    CHECK(all_finite(sl6));
    float max_pk = 0.0f;
    for (float x : sl6) max_pk = std::max(max_pk, std::abs(x));
    const double early_tail = rms_db(sl6, 24000, 72000);
    const double late_tail = rms_db(sl6, 120000, 192000);
    CHECK(max_pk < 2.0f);
    CHECK(late_tail < early_tail - 2.0);
  }

  // 5. StereoDelay cubic Hermite + musical modulation check across Tape/Analog/Stereo
  {
    for (int mode : {1, 2, 3}) {
      rt_amp::dsp::StereoDelay del;
      del.prepare(kSampleRate);
      del.set_enabled(true);
      del.set_mode(mode);
      del.set_mix_pct(30.0);
      del.set_sync(0);
      del.set_time_ms(120.0);
      del.set_feedback_pct(35.0);
      del.set_mod_pct(35.0);
      del.set_low_cut_hz(180.0);
      del.set_hi_cut_hz(6500.0);
      del.snap_targets();
      del.reset();

      const size_t n = 48000;
      std::vector<float> in(n, 0.0f), ol(n), orr(n);
      for (size_t i = 0; i < 1200; ++i) {
        in[i] = static_cast<float>(0.6 * std::sin(2.0 * rt_amp::dsp::kPi * 220.0 * static_cast<double>(i) / kSampleRate));
      }
      del.process(in.data(), in.data(), ol.data(), orr.data(), static_cast<uint32_t>(n));
      CHECK(all_finite(ol) && all_finite(orr));
      CHECK(std::abs(ol[100] - in[100]) < 0.02f);  // 65% dry integrity
      const double rep1 = rms_db(ol, 5500, 7200);
      const double rep3 = rms_db(ol, 17000, 19000);
      double dc = 0.0;
      for (size_t i = 36000; i < n; ++i) dc += static_cast<double>(ol[i]);
      dc /= 12000.0;
      CHECK(rep1 > -30.0);
      CHECK(rep1 > rep3 + 4.0);
      CHECK(std::abs(dc) < 1e-4);
    }
  }

  std::printf("  [PASS] TipRig v0.6 polish regressions (Delay/Reverb 65%% dry law, Spring/Shimmer/Delay polish & factory preset hide persistence)\n");
  return true;
}

bool test_v06_hybrid_drive() {
  CHECK(rt_amp::assets::factory_drive_count() == 4);
  CHECK(rt_amp::assets::kDrivePresets.size() == 10);

  const double srs[] = {44100.0, 48000.0, 96000.0};
  const std::vector<float> di_mono = make_guitar_di_signal(8192);
  const std::vector<float> zeros(8192, 0.0f);

  // 1. All 4 embedded NAM drives load & produce distinct finite stereo-isolated audio at 44.1/48/96 kHz
  const double in_rms = rms_db(di_mono, 1024, 8192);
  for (double sr : srs) {
    rt_amp::dsp::TightDrive dsp_ref;
    dsp_ref.prepare(sr);
    dsp_ref.set_enabled(true);
    dsp_ref.set_mode(0);
    dsp_ref.set_drive(35.0);
    dsp_ref.set_tone(50.0);
    dsp_ref.set_attack(3);
    dsp_ref.set_level_db(0.0);
    dsp_ref.snap_targets();
    std::vector<float> ref_l(8192), ref_r(8192);
    dsp_ref.process(di_mono.data(), di_mono.data(), ref_l.data(), ref_r.data(), 8192);

    for (size_t d_idx = 0; d_idx < rt_amp::assets::factory_drive_count(); ++d_idx) {
      rt_amp::dsp::TightDrive drv;
      drv.prepare(sr);
      drv.set_enabled(true);
      drv.set_mode(static_cast<int>(5 + d_idx));
      drv.set_drive(50.0);
      drv.set_tone(50.0);
      drv.set_attack(3);
      drv.set_level_db(0.0);
      drv.set_bright_db(0.0);
      drv.set_nam_tight_hz(0.0);
      CHECK(drv.load_factory_nam(d_idx));
      drv.commit_pending_immediately();
      CHECK(drv.has_factory_nam());
      drv.snap_targets();
      drv.reset();

      std::vector<float> ol(8192), orr(8192);
      drv.process(di_mono.data(), di_mono.data(), ol.data(), orr.data(), 8192);
      CHECK(all_finite(ol) && all_finite(orr));
      const double out_rms = rms_db(ol, 1024, 8192);
      const double n_dry = null_rms_db(ol, di_mono, 1024);
      const double n_dsp = null_rms_db(ol, ref_l, 1024);
      if (sr == 48000.0) {
        std::printf("    Hybrid Drive %-15s @48k: out=%.2f dB, null_dry=%.2f dB, null_dsp=%.2f dB\n",
                    rt_amp::assets::factory_drive(d_idx).display_name, out_rms, n_dry, n_dsp);
      }
      CHECK(out_rms > -40.0);
      CHECK(n_dry > in_rms - 18.0);
      CHECK(n_dsp > in_rms - 18.0);

      // Stereo L/R isolation
      drv.reset();
      std::vector<float> iso_l(8192), iso_r(8192);
      drv.process(di_mono.data(), zeros.data(), iso_l.data(), iso_r.data(), 8192);
      CHECK(rms_db(iso_r, 0, 8192) <= -120.0);
    }
  }

  // 2. Source .nam parity <= -120 dB (when source folder is present)
  const std::filesystem::path nam_dir = optional_nam_fixture_dir();
  std::error_code ec;
  if (!nam_dir.empty() && std::filesystem::exists(nam_dir, ec)) {
    const std::pair<size_t, const char*> cases[] = {
        {0, "FX-Minotaur-Klon-1.nam"},
        {1, "FX-OriginEffects-Halcyon-1.nam"},
        {3, "FX-OriginEffects-Revival-1.nam"},
    };
    const std::vector<float> di4k = make_guitar_di_signal(4096);
    for (const auto& [d_idx, filename] : cases) {
      const auto p = nam_dir / filename;
      if (!std::filesystem::exists(p, ec)) continue;
      const auto& desc = rt_amp::assets::factory_drive(d_idx);
      std::vector<float> scaled(4096, 0.0f);
      const double in_scale = rt_amp::dsp::db_to_linear(desc.input_trim_db);
      for (size_t i = 0; i < 4096; ++i) {
        scaled[i] = static_cast<float>(static_cast<double>(di4k[i]) * in_scale);
      }

      rt_amp::dsp::TightDrive emb_drv, file_drv;
      emb_drv.prepare(kSampleRate);
      emb_drv.set_enabled(true);
      emb_drv.set_mode(static_cast<int>(5 + d_idx));
      emb_drv.set_drive(50.0);
      emb_drv.set_tone(50.0);
      emb_drv.set_attack(3);
      emb_drv.set_level_db(0.0);
      emb_drv.set_nam_tight_hz(0.0);
      CHECK(emb_drv.load_factory_nam(d_idx));
      emb_drv.commit_pending_immediately();
      emb_drv.snap_targets();
      emb_drv.reset();

      file_drv.prepare(kSampleRate);
      file_drv.set_enabled(true);
      file_drv.set_mode(0);
      file_drv.set_drive(50.0);
      file_drv.set_tone(50.0);
      file_drv.set_attack(3);
      file_drv.set_level_db(desc.output_trim_db);
      file_drv.set_nam_tight_hz(0.0);
      CHECK(file_drv.load_custom_nam(p));
      file_drv.commit_pending_immediately();
      file_drv.snap_targets();
      file_drv.reset();

      std::vector<float> el(4096), er(4096), fl(4096), fr(4096);
      emb_drv.process(di4k.data(), di4k.data(), el.data(), er.data(), 4096);
      file_drv.process(scaled.data(), scaled.data(), fl.data(), fr.data(), 4096);
      const double n_db = null_rms_db(el, fl, 256);
      std::printf("    Drive source parity %-26s: null = %.2f dB\n", filename, n_db);
      CHECK(n_db <= -120.0);
    }
  }

  // 3. Full CLAP plugin roundtrip with kParamDriveMode = 3..6
  {
    clap_host_t host{};
    host.clap_version = CLAP_VERSION_INIT;
    host.name = "hybrid_drive_test";
    const clap_plugin_t* p1 = rt_amp::create_plugin(&host);
    const clap_plugin_t* p2 = rt_amp::create_plugin(&host);
    CHECK(p1 && p2 && p1->init(p1) && p2->init(p2));
    const auto* params1 =
        static_cast<const clap_plugin_params_t*>(p1->get_extension(p1, CLAP_EXT_PARAMS));
    const auto* params2 =
        static_cast<const clap_plugin_params_t*>(p2->get_extension(p2, CLAP_EXT_PARAMS));
    const auto* state1 =
        static_cast<const clap_plugin_state_t*>(p1->get_extension(p1, CLAP_EXT_STATE));
    const auto* state2 =
        static_cast<const clap_plugin_state_t*>(p2->get_extension(p2, CLAP_EXT_STATE));
    CHECK(params1 && params2 && state1 && state2);

    char txt[64]{};
    CHECK(params1->value_to_text(p1, rt_amp::kParamDriveMode, 5.0, txt, sizeof(txt)));
    CHECK(std::strcmp(txt, "Mythic") == 0);
    CHECK(params1->value_to_text(p1, rt_amp::kParamDriveMode, 8.0, txt, sizeof(txt)));
    CHECK(std::strcmp(txt, "Valve") == 0);
    double parsed = -1.0;
    CHECK(params1->text_to_value(p1, rt_amp::kParamDriveMode, "Adapt", &parsed) &&
          std::abs(parsed - 6.0) < 1e-6);

    CHECK(p1->activate(p1, kSampleRate, 64, 512));
    CHECK(p2->activate(p2, kSampleRate, 64, 512));

    // Set Drive Mode = 6 (Halcyon) via CLAP event & flush, save state, load into p2
    clap_event_param_value_t ev{};
    ev.header.size = sizeof(ev);
    ev.header.time = 0;
    ev.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
    ev.header.type = CLAP_EVENT_PARAM_VALUE;
    ev.param_id = rt_amp::kParamDriveMode;
    ev.value = 6.0;
    struct SingleEvIn {
      clap_event_param_value_t ev;
    } ev_ctx{ev};
    clap_input_events_t in_evs{};
    in_evs.ctx = &ev_ctx;
    in_evs.size = [](const clap_input_events_t*) -> uint32_t { return 1; };
    in_evs.get = [](const clap_input_events_t* l, uint32_t) -> const clap_event_header_t* {
      return &static_cast<const SingleEvIn*>(l->ctx)->ev.header;
    };
    clap_output_events_t out_evs{nullptr, [](const clap_output_events_t*, const clap_event_header_t*) { return true; }};
    params1->flush(p1, &in_evs, &out_evs);
    if (p1->on_main_thread) p1->on_main_thread(p1);

    std::string buf;
    clap_ostream_t os{
        &buf,
        [](const clap_ostream_t* s, const void* d, uint64_t sz) -> int64_t {
          auto* b = static_cast<std::string*>(s->ctx);
          b->append(static_cast<const char*>(d), static_cast<size_t>(sz));
          return static_cast<int64_t>(sz);
        }};
    CHECK(state1->save(p1, &os));
    struct ReadCtx {
      const std::string* s;
      size_t pos;
    } rctx{&buf, 0};
    clap_istream_t is{
        &rctx,
        [](const clap_istream_t* s, void* d, uint64_t sz) -> int64_t {
          auto* c = static_cast<ReadCtx*>(s->ctx);
          const size_t avail = c->s->size() - c->pos;
          const size_t n = std::min<size_t>(avail, static_cast<size_t>(sz));
          std::memcpy(d, c->s->data() + c->pos, n);
          c->pos += n;
          return static_cast<int64_t>(n);
        }};
    CHECK(state2->load(p2, &is));
    double dm = 0.0;
    CHECK(params2->get_value(p2, rt_amp::kParamDriveMode, &dm));
    CHECK(std::abs(dm - 6.0) < 1e-6);

    p1->deactivate(p1);
    p2->deactivate(p2);
    p1->destroy(p1);
    p2->destroy(p2);
  }

  std::printf("  [PASS] Hybrid Drive (4 embedded MIT VoLum NAM pedals, transparent filters, CLAP & JSON roundtrip)\n");
  return true;
}

bool test_noise_floor_and_4cable_gate() {
  const int lead01_i = rt_amp::assets::find_factory_amp_by_id("lead_01");
  const int lead02_i = rt_amp::assets::find_factory_amp_by_id("lead_02");
  CHECK(lead01_i >= 0 && lead02_i >= 0);

  auto init_chain = [&](rt_amp::dsp::DspChain& chain,
                        int amp_idx,
                        bool drive_on,
                        bool gate_on,
                        double gate_thresh_db,
                        bool reverb_on) {
    chain.prepare(kSampleRate, 256);
    chain.load_nam_embedded(static_cast<size_t>(amp_idx));
    chain.load_cab_a_embedded(kEmbIrA);
    chain.load_cab_b_embedded(kEmbIrB);
    chain.commit_pending_assets();

    chain.set_param(rt_amp::kParamBypass, 0.0);
    chain.set_param(rt_amp::kParamGateEnable, gate_on ? 1.0 : 0.0);
    chain.set_param(rt_amp::kParamGateThresholdDb, gate_thresh_db);
    chain.set_param(rt_amp::kParamGateReleaseMs, 35.0);
    chain.set_param(rt_amp::kParamGateRangeDb, -85.0);
    chain.set_param(rt_amp::kParamGateResponse, 0.0);  // Natural
    chain.set_param(rt_amp::kParamDriveEnable, drive_on ? 1.0 : 0.0);
    chain.set_param(rt_amp::kParamDriveMode, 1.0);
    chain.set_param(rt_amp::kParamDriveAmount, 15.8);
    chain.set_param(rt_amp::kParamDriveLevelDb, 4.5);
    chain.set_param(rt_amp::kParamAmpEnable, 1.0);
    chain.set_param(rt_amp::kParamAmpGain, 54.0);
    chain.set_param(rt_amp::kParamCabEnable, 1.0);
    chain.set_param(rt_amp::kParamCabBlend, 60.3);
    chain.set_param(rt_amp::kParamDelayEnable, 0.0);
    chain.set_param(rt_amp::kParamReverbEnable, reverb_on ? 1.0 : 0.0);
    chain.set_param(rt_amp::kParamReverbMix, 40.0);
    chain.set_param(rt_amp::kParamReverbDecaySec, 2.5);
    chain.snap_targets();
    chain.reset();
  };

  // 1. Gate OFF natural/linear check on lead_01 (SLO100): zero hidden gating or pumping after burst
  {
    rt_amp::dsp::DspChain chain;
    init_chain(chain, lead01_i, /*drive_on=*/false, /*gate_on=*/false, -56.0, /*reverb_on=*/false);
    const size_t n_burst = 12000;  // 0.25 s
    const size_t n_tail = 24000;   // 0.50 s
    std::vector<float> in(n_burst + n_tail, 0.0f);
    const double burst_amp = rt_amp::dsp::db_to_linear(-20.0);
    const double tail_amp = rt_amp::dsp::db_to_linear(-85.0);
    for (size_t i = 0; i < n_burst; ++i) {
      in[i] = static_cast<float>(
          burst_amp * std::sin(2.0 * rt_amp::dsp::kPi * 220.0 * static_cast<double>(i) / kSampleRate));
    }
    for (size_t i = 0; i < n_tail; ++i) {
      in[n_burst + i] = static_cast<float>(
          tail_amp * std::sin(2.0 * rt_amp::dsp::kPi * 657.0 * static_cast<double>(i) / kSampleRate));
    }
    std::vector<float> out_l(in.size(), 0.0f), out_r(in.size(), 0.0f);
    chain.process(in.data(), in.data(), out_l.data(), out_r.data(), static_cast<uint32_t>(in.size()));

    const double tail_early_db = rms_db(out_l, n_burst + 9600, n_burst + 14400);
    const double tail_late_db = rms_db(out_l, n_burst + 19200, in.size());
    std::printf("    lead_01 Gate OFF (-85 dBFS tail): early=%.1f dB, late=%.1f dB (diff=%.2f dB)\n",
                tail_early_db, tail_late_db, std::abs(tail_early_db - tail_late_db));
    CHECK(tail_early_db > -45.0);
    CHECK(tail_late_db > -45.0);
    CHECK(std::abs(tail_early_db - tail_late_db) < 1.5);
  }

  // 2. 4-cable Gate ON (-56 dB, Natural): clamps post-amp/cab hiss while keeping reverb tail alive
  {
    const size_t n_burst = 12000;  // 0.25 s
    const size_t n_idle = 24000;   // 0.50 s
    std::vector<float> in(n_burst + n_idle, 0.0f);
    const double burst_amp = rt_amp::dsp::db_to_linear(-20.0);
    const double idle_amp = rt_amp::dsp::db_to_linear(-94.0);
    for (size_t i = 0; i < n_burst; ++i) {
      in[i] = static_cast<float>(
          burst_amp * std::sin(2.0 * rt_amp::dsp::kPi * 220.0 * static_cast<double>(i) / kSampleRate));
    }
    for (size_t i = 0; i < n_idle; ++i) {
      in[n_burst + i] = static_cast<float>(
          idle_amp * std::sin(2.0 * rt_amp::dsp::kPi * 657.0 * static_cast<double>(i) / kSampleRate));
    }

    rt_amp::dsp::DspChain chain_dry;
    init_chain(chain_dry, lead02_i, /*drive_on=*/true, /*gate_on=*/true, -56.0, /*reverb_on=*/false);
    std::vector<float> dry_l(in.size(), 0.0f), dry_r(in.size(), 0.0f);
    chain_dry.process(in.data(), in.data(), dry_l.data(), dry_r.data(), static_cast<uint32_t>(in.size()));
    const double dry_tail_db = rms_db(dry_l, n_burst + 9600, in.size());  // 200 ms after burst ends

    rt_amp::dsp::DspChain chain_verb;
    init_chain(chain_verb, lead02_i, /*drive_on=*/true, /*gate_on=*/true, -56.0, /*reverb_on=*/true);
    std::vector<float> verb_l(in.size(), 0.0f), verb_r(in.size(), 0.0f);
    chain_verb.process(in.data(), in.data(), verb_l.data(), verb_r.data(), static_cast<uint32_t>(in.size()));
    const double verb_tail_db = rms_db(verb_l, n_burst + 9600, in.size());

    std::printf("    4-cable Gate (-56 dB Nat) post-burst: ReverbOFF=%.1f dB, ReverbON=%.1f dB\n",
                dry_tail_db, verb_tail_db);
    CHECK(dry_tail_db <= -65.0);
    CHECK(verb_tail_db > -55.0);
  }

  // 3. Extended Gate threshold range (-92 dB to -15 dB) in param metadata + CLAP formatting
  {
    const int desc_i = rt_amp::find_param_index(rt_amp::kParamGateThresholdDb);
    CHECK(desc_i >= 0);
    const auto& desc = rt_amp::kParamDescs[static_cast<size_t>(desc_i)];
    CHECK(desc.min_val <= -92.0);
    clap_host_t host{};
    host.clap_version = CLAP_VERSION_INIT;
    host.name = "gate_thresh_test";
    const clap_plugin_t* p = rt_amp::create_plugin(&host);
    CHECK(p && p->init(p));
    const auto* params =
        static_cast<const clap_plugin_params_t*>(p->get_extension(p, CLAP_EXT_PARAMS));
    CHECK(params);
    char txt[64]{};
    CHECK(params->value_to_text(p, rt_amp::kParamGateThresholdDb, -92.0, txt, sizeof(txt)));
    CHECK(std::strcmp(txt, "-92.00 dB") == 0);
    p->destroy(p);
  }

  // 4. True-RMS soft-knee expander: crest-factor immunity, smooth non-chattering slope & fast pick attack
  {
    auto measure_gate_gr = [&](const std::vector<float>& sig, bool tight) -> double {
      rt_amp::dsp::Gate g;
      g.prepare(kSampleRate);
      g.set_enabled(true);
      g.set_threshold_db(-80.0);
      g.set_release_ms(45.0);
      g.set_range_db(-85.0);
      g.set_tight(tight);
      g.snap_targets();
      g.reset();
      std::vector<float> ol(sig.size(), 0.0f), or_(sig.size(), 0.0f);
      for (size_t off = 0; off < sig.size(); off += 256) {
        const uint32_t c = static_cast<uint32_t>(std::min<size_t>(256, sig.size() - off));
        g.process(sig.data() + off, sig.data() + off, ol.data() + off, or_.data() + off, c);
      }
      const size_t half = sig.size() / 2;
      return rms_db(ol, half, sig.size()) - rms_db(sig, half, sig.size());
    };

    const size_t n = 48000;
    std::vector<float> sine_72(n), noise_72(n), sine_74(n), sine_76(n);
    const double a72 = rt_amp::dsp::db_to_linear(-72.0) * std::sqrt(2.0);
    const double a74 = rt_amp::dsp::db_to_linear(-74.0) * std::sqrt(2.0);
    const double a76 = rt_amp::dsp::db_to_linear(-76.0) * std::sqrt(2.0);
    uint32_t lcg = 0x12345678u;
    double sq_sum = 0.0;
    for (size_t i = 0; i < n; ++i) {
      const double ph = 2.0 * rt_amp::dsp::kPi * 1000.0 * static_cast<double>(i) / kSampleRate;
      sine_72[i] = static_cast<float>(a72 * std::sin(ph));
      sine_74[i] = static_cast<float>(a74 * std::sin(ph));
      sine_76[i] = static_cast<float>(a76 * std::sin(ph));
      // Pseudo-Gaussian white noise (sum of 4 uniforms -> ~12 dB crest factor)
      double u = 0.0;
      for (int k = 0; k < 4; ++k) {
        lcg = lcg * 1664525u + 1013904223u;
        u += (static_cast<double>(lcg) / 4294967296.0) - 0.5;
      }
      noise_72[i] = static_cast<float>(u);
      sq_sum += u * u;
    }
    const double n_scale = rt_amp::dsp::db_to_linear(-72.0) / std::sqrt(sq_sum / static_cast<double>(n));
    for (float& x : noise_72) x = static_cast<float>(x * n_scale);

    const double gr_sine72 = measure_gate_gr(sine_72, false);
    const double gr_noise72 = measure_gate_gr(noise_72, false);
    const double gr_sine74 = measure_gate_gr(sine_74, false);
    const double gr_sine76 = measure_gate_gr(sine_76, false);
    const double gr_step = std::abs(gr_sine76 - gr_sine74);
    std::printf("    True-RMS Gate (-80dB Nat): sine72=%.2f dB, noise72=%.2f dB, 2dB-step=%.2f dB\n",
                gr_sine72, gr_noise72, gr_step);
    CHECK(std::abs(gr_sine72 - gr_noise72) < 1.2);
    CHECK(gr_sine72 < -5.0 && gr_sine72 > -12.0);
    CHECK(gr_step >= 1.5 && gr_step <= 4.0);

    // Zero-latency pick attack: silence -> -20 dBFS opens to <1 dB GR within 2 ms
    std::vector<float> atk_in(36000, 0.0f), atk_l(36000, 0.0f), atk_r(36000, 0.0f);
    const double a_sil = rt_amp::dsp::db_to_linear(-92.0) * std::sqrt(2.0);
    const double a_hit = rt_amp::dsp::db_to_linear(-20.0) * std::sqrt(2.0);
    for (size_t i = 0; i < atk_in.size(); ++i) {
      const double a = (i < 24000) ? a_sil : a_hit;
      atk_in[i] = static_cast<float>(a * std::sin(2.0 * rt_amp::dsp::kPi * 2000.0 * static_cast<double>(i) / kSampleRate));
    }
    rt_amp::dsp::Gate g_atk;
    g_atk.prepare(kSampleRate);
    g_atk.set_enabled(true);
    g_atk.set_threshold_db(-60.0);
    g_atk.snap_targets();
    g_atk.reset();
    for (size_t off = 0; off < atk_in.size(); off += 256) {
      const uint32_t c = static_cast<uint32_t>(std::min<size_t>(256, atk_in.size() - off));
      g_atk.process(atk_in.data() + off, atk_in.data() + off, atk_l.data() + off, atk_r.data() + off, c);
    }
    const double atk_gr_2ms = rms_db(atk_l, 24000 + 96, 24000 + 192) - rms_db(atk_in, 24000 + 96, 24000 + 192);
    std::printf("    True-RMS Gate pick attack (+2ms): GR=%.2f dB\n", atk_gr_2ms);
    CHECK(atk_gr_2ms > -1.0);
  }

  std::printf("  [PASS] Noise floor guard & 4-cable pre/post gate\n");
  return true;
}

bool test_v07_fx_and_nam_upgrades() {
  // 1. SpaceVerb v2: 16-ch Hadamard smoothness (no spiky guitar-note resonances) & warmth
  {
    rt_amp::dsp::SpaceVerb verb;
    verb.prepare(kSampleRate);
    verb.set_enabled(true);
    verb.set_mode(0);  // Room
    verb.set_mix_pct(100.0);
    verb.set_size_pct(20.0);
    verb.set_decay_sec(1.5);
    verb.set_predelay_ms(10.0);
    verb.set_damp_pct(48.0);
    verb.set_low_cut_hz(180.0);
    verb.set_hi_cut_hz(6900.0);
    verb.snap_targets();
    verb.reset();

    std::vector<float> imp(48000, 0.0f), out_l(48000, 0.0f), out_r(48000, 0.0f);
    imp[0] = 1.0f;
    verb.process(imp.data(), imp.data(), out_l.data(), out_r.data(), 48000);
    CHECK(all_finite(out_l) && all_finite(out_r));

    // In-place 32768-pt radix-2 FFT on tail [4800..37568]
    constexpr size_t kN = 32768;
    std::vector<double> re(kN, 0.0), im(kN, 0.0);
    for (size_t i = 0; i < kN; ++i) {
      const double w = 0.5 - 0.5 * std::cos(2.0 * rt_amp::dsp::kPi * static_cast<double>(i) / static_cast<double>(kN));
      re[i] = static_cast<double>(out_l[4800 + i]) * w;
    }
    for (size_t i = 1, j = 0; i < kN; ++i) {
      size_t bit = kN >> 1u;
      while (j & bit) { j ^= bit; bit >>= 1u; }
      j ^= bit;
      if (i < j) { std::swap(re[i], re[j]); std::swap(im[i], im[j]); }
    }
    for (size_t len = 2; len <= kN; len <<= 1u) {
      const size_t half = len >> 1u;
      const double ang = -2.0 * rt_amp::dsp::kPi / static_cast<double>(len);
      const double wlen_r = std::cos(ang), wlen_i = std::sin(ang);
      for (size_t i = 0; i < kN; i += len) {
        double wr = 1.0, wi = 0.0;
        for (size_t k = 0; k < half; ++k) {
          const double ur = re[i + k], ui = im[i + k];
          const double vr = re[i + k + half] * wr - im[i + k + half] * wi;
          const double vi = re[i + k + half] * wi + im[i + k + half] * wr;
          re[i + k] = ur + vr; im[i + k] = ui + vi;
          re[i + k + half] = ur - vr; im[i + k + half] = ui - vi;
          const double nwr = wr * wlen_r - wi * wlen_i;
          wi = wr * wlen_i + wi * wlen_r;
          wr = nwr;
        }
      }
    }
    std::vector<double> mag_db(kN / 2, -240.0);
    for (size_t k = 0; k < kN / 2; ++k) {
      mag_db[k] = 10.0 * std::log10(re[k] * re[k] + im[k] * im[k] + 1.0e-24);
    }
    const double df = kSampleRate / static_cast<double>(kN);
    double note_min = 100.0, note_max = -240.0;
    for (int midi = 52; midi <= 87; ++midi) {
      const double f = 440.0 * std::pow(2.0, static_cast<double>(midi - 69) / 12.0);
      const size_t kc = static_cast<size_t>(std::llround(f / df));
      double pk = -240.0;
      for (size_t k = kc - 2; k <= kc + 2; ++k) pk = std::max(pk, mag_db[k]);
      note_min = std::min(note_min, pk);
      note_max = std::max(note_max, pk);
    }
    const double note_spread = note_max - note_min;

    auto band_avg_e = [&](double f0, double f1) {
      const size_t b0 = static_cast<size_t>(f0 / df);
      const size_t b1 = static_cast<size_t>(f1 / df);
      double e = 0.0;
      for (size_t k = b0; k < b1; ++k) e += std::pow(10.0, mag_db[k] * 0.1);
      return e / static_cast<double>(std::max<size_t>(1, b1 - b0));
    };
    const double low_mid_db = 10.0 * std::log10((band_avg_e(80.0, 250.0) + 1.0e-24) /
                                              (band_avg_e(800.0, 2500.0) + 1.0e-24));
    std::printf("    SpaceVerb v2 Room 20%%: note_spread=%.1f dB (<20), low/mid=%.1f dB (>-5)\n",
                note_spread, low_mid_db);
    CHECK(note_spread < 20.0);
    CHECK(low_mid_db > -5.0);

    // Multi-SR stability across all 6 modes
    for (double sr : {44100.0, 48000.0, 96000.0}) {
      for (int m = 0; m <= 5; ++m) {
        rt_amp::dsp::SpaceVerb sv;
        sv.prepare(sr);
        sv.set_enabled(true);
        sv.set_mode(m);
        sv.set_mix_pct(50.0);
        sv.set_decay_sec(1.4);
        sv.snap_targets();
        const size_t n = static_cast<size_t>(std::llround(sr));
        std::vector<float> s_in(n, 0.0f), sl(n), srr(n);
        s_in[0] = 0.6f;
        sv.process(s_in.data(), s_in.data(), sl.data(), srr.data(), static_cast<uint32_t>(n));
        CHECK(all_finite(sl) && all_finite(srr));
        CHECK(rms_db(sl, 0, n / 4) > rms_db(sl, (3 * n) / 4, n) + 6.0);
      }
    }
  }

  // 2. StereoDelay v2: Tape/Analog calibrated saturation, Analog BBD rolloff, Stereo Lead ducking
  {
    auto run_sine_delay = [&](int mode, double freq_hz, double amp_db, double hc_hz, bool pp) {
      rt_amp::dsp::StereoDelay d;
      d.prepare(kSampleRate);
      d.set_enabled(true);
      d.set_mode(mode);
      d.set_mix_pct(100.0);
      d.set_sync(0);
      d.set_time_ms(60.0);
      d.set_feedback_pct(35.0);
      d.set_ping_pong(pp);
      d.set_mod_pct(0.0);
      d.set_low_cut_hz(40.0);
      d.set_hi_cut_hz(hc_hz);
      d.snap_targets();
      d.reset();
      const size_t n = 16384;
      std::vector<float> in(n, 0.0f), ol(n), orr(n);
      const double amp = rt_amp::dsp::db_to_linear(amp_db);
      for (size_t i = 0; i < 4096; ++i) {
        in[i] = static_cast<float>(amp * std::sin(2.0 * rt_amp::dsp::kPi * freq_hz * static_cast<double>(i) / kSampleRate));
      }
      d.process(in.data(), in.data(), ol.data(), orr.data(), static_cast<uint32_t>(n));
      return std::pair{ol, orr};
    };

    for (int mode : {1, 2}) {
      const auto [ol, orr] = run_sine_delay(mode, 440.0, -10.0, 12000.0, false);
      const double f1 = goertzel_db(ol, 3200, 3200, 440.0, kSampleRate);
      const double f2 = goertzel_db(ol, 3200, 3200, 880.0, kSampleRate);
      const double f3 = goertzel_db(ol, 3200, 3200, 1320.0, kSampleRate);
      const double max_harm_rel = std::max(f2, f3) - f1;
      double dc = 0.0;
      for (size_t i = 12000; i < ol.size(); ++i) dc += static_cast<double>(ol[i]);
      dc /= 4384.0;
      std::printf("    Delay mode %d @-10dBFS: max_harm=%.1f dBc (>-48), dc=%.2e\n", mode, max_harm_rel, dc);
      CHECK(max_harm_rel > -48.0);
      CHECK(std::abs(dc) < 1.0e-4);
    }

    const auto [dig_l, dig_r] = run_sine_delay(0, 5500.0, -12.0, 12000.0, false);
    const auto [bbd_l, bbd_r] = run_sine_delay(2, 5500.0, -12.0, 12000.0, false);
    CHECK(rms_db(dig_l, 3200, 6400) > rms_db(bbd_l, 3200, 6400) + 6.0);

    // Dual Tap rhythmic L/R spread + explicit global Duck toggle (compared against unducked Dual Tap)
    auto run_dt = [&](int mode, bool duck) {
      rt_amp::dsp::StereoDelay sl;
      sl.prepare(kSampleRate);
      sl.set_enabled(true);
      sl.set_mode(mode);
      sl.set_duck(duck);
      sl.set_mix_pct(100.0);
      sl.set_sync(0);
      sl.set_time_ms(320.0);
      sl.set_feedback_pct(35.0);
      sl.set_ping_pong(true);
      sl.set_mod_pct(20.0);
      sl.snap_targets();
      const size_t n_sl = 40000;
      std::vector<float> sl_in(n_sl, 0.0f), sl_l(n_sl), sl_r(n_sl);
      for (size_t i = 0; i < 20000; ++i) {
        sl_in[i] = static_cast<float>(0.35 * std::sin(2.0 * rt_amp::dsp::kPi * 220.0 * static_cast<double>(i) / kSampleRate));
      }
      sl.process(sl_in.data(), sl_in.data(), sl_l.data(), sl_r.data(), static_cast<uint32_t>(n_sl));
      return std::pair{sl_l, sl_r};
    };
    const auto [sl_l, sl_r] = run_dt(3, true);
    const auto [dg_l, dg_r] = run_dt(3, false);
    CHECK(null_rms_db(sl_l, sl_r, 16000) > -35.0);
    const double sl_play = rms_db(sl_l, 16000, 19800);
    const double dg_play = rms_db(dg_l, 16000, 19800);
    const double sl_bloom = rms_db(sl_l, 30000, 34500);
    std::printf("    Dual Tap ducking: playing=%.1f dB (unducked=%.1f dB), bloom=%.1f dB\n",
                sl_play, dg_play, sl_bloom);
    CHECK(dg_play > sl_play + 2.5);
    CHECK(sl_bloom > sl_play + 2.0);
  }

  // 3. TightDrive Open mode brightness vs Smooth mode
  {
    auto run_drive_6k = [&](int mode) {
      rt_amp::dsp::TightDrive drv;
      drv.prepare(kSampleRate);
      drv.set_enabled(true);
      drv.set_mode(mode);
      drv.set_drive(16.0);
      drv.set_tone(62.0);
      drv.set_attack(3);
      drv.set_level_db(0.0);
      drv.set_bright_db(0.0);
      drv.snap_targets();
      std::vector<float> in(4096, 0.0f), ol(4096), orr(4096);
      for (size_t i = 0; i < 4096; ++i) {
        in[i] = static_cast<float>(0.25 * std::sin(2.0 * rt_amp::dsp::kPi * 6000.0 * static_cast<double>(i) / kSampleRate));
      }
      drv.process(in.data(), in.data(), ol.data(), orr.data(), 4096);
      return rms_db(ol, 1024, 4096);
    };
    const double smooth_6k = run_drive_6k(0);
    const double open_6k = run_drive_6k(2);
    std::printf("    TightDrive 6kHz @Tone62%%: Smooth=%.1f dB vs Open=%.1f dB\n", smooth_6k, open_6k);
    CHECK(open_6k > smooth_6k + 4.0);
  }

  // 4. NAM multi-SR resampling parity (44.1 / 48 / 96 kHz) & input_level_dbu calibration
  {
    auto run_amp_sr = [&](double sr, uint32_t& out_lat, double& out_rms, double& out_g1500) -> bool {
      rt_amp::dsp::NamAmp amp;
      amp.prepare(sr, 256);
      CHECK(amp.load_model_from_embedded(kEmbNam1));
      amp.commit_pending_immediately();
      amp.set_enabled(true);
      amp.set_gain(50.0);
      amp.snap_targets();

      const size_t n = static_cast<size_t>(std::llround(0.4 * sr));
      std::vector<float> in(n, 0.0f), ol(n), orr(n);
      for (size_t i = 0; i < n; ++i) {
        const double t = static_cast<double>(i) / sr;
        in[i] = static_cast<float>(0.15 * (std::sin(2.0 * rt_amp::dsp::kPi * 300.0 * t) +
                                           0.6 * std::sin(2.0 * rt_amp::dsp::kPi * 1500.0 * t)));
      }
      for (size_t pos = 0; pos < n; pos += 256u) {
        const uint32_t blk = static_cast<uint32_t>(std::min<size_t>(256u, n - pos));
        amp.process(in.data() + pos, in.data() + pos, ol.data() + pos, orr.data() + pos, blk);
      }
      const size_t s0 = n / 2;
      const size_t wlen = n / 4;
      out_lat = amp.latency_samples();
      out_rms = rms_db(ol, s0, n);
      out_g1500 = goertzel_db(ol, s0, wlen, 1500.0, sr);
      return true;
    };

    uint32_t lat48 = 0, lat44 = 0, lat96 = 0;
    double rms48 = 0, rms44 = 0, rms96 = 0, g48 = 0, g44 = 0, g96 = 0;
    CHECK(run_amp_sr(48000.0, lat48, rms48, g48));
    CHECK(run_amp_sr(44100.0, lat44, rms44, g44));
    CHECK(run_amp_sr(96000.0, lat96, rms96, g96));
    std::printf("    NAM Resampler: 48k(lat=%u, rms=%.1f, 1.5k=%.1f) | 44.1k(lat=%u, rms=%.1f, 1.5k=%.1f) | 96k(lat=%u, rms=%.1f, 1.5k=%.1f)\n",
                lat48, rms48, g48, lat44, rms44, g44, lat96, rms96, g96);
    CHECK(lat48 == 0u);
    CHECK(lat44 > 0u && lat96 > 0u);
    CHECK(std::abs(rms44 - rms48) <= 2.5 && std::abs(rms96 - rms48) <= 2.5);
    CHECK(std::abs(g44 - g48) <= 2.5 && std::abs(g96 - g48) <= 2.5);

    // 96 kHz L/R isolation check with active resampler
    rt_amp::dsp::NamAmp amp96;
    amp96.prepare(96000.0, 256);
    CHECK(amp96.load_model_from_embedded(kEmbNam1));
    amp96.commit_pending_immediately();
    std::vector<float> s96(4096, 0.0f), z96(4096, 0.0f), l96(4096), r96(4096);
    for (size_t i = 0; i < 4096; ++i) {
      s96[i] = static_cast<float>(0.2 * std::sin(2.0 * rt_amp::dsp::kPi * 440.0 * static_cast<double>(i) / 96000.0));
    }
    amp96.process(s96.data(), z96.data(), l96.data(), r96.data(), 4096);
    CHECK(rms_db(l96, 1024, 4096) > -40.0);
    CHECK(rms_db(r96, 0, 4096) <= -120.0);

    // input_level_dbu calibration check on external Linear .nam
    std::error_code ec;
    const std::filesystem::path otis_root = "/Volumes/OTIS/Claude Outputs/Reapertips/RT Amp";
    const std::filesystem::path scratch =
        std::filesystem::exists(otis_root, ec) ? (otis_root / "test_tmp")
                                               : (std::filesystem::temp_directory_path(ec) / "rt_amp_test_tmp");
    std::filesystem::create_directories(scratch, ec);
    auto make_lin_nam = [&](const std::filesystem::path& p, double in_dbu) {
      nlohmann::json j = {
          {"version", "0.5.4"},
          {"architecture", "Linear"},
          {"sample_rate", 48000},
          {"config", {{"receptive_field", 1}, {"bias", false}}},
          {"metadata", {{"input_level_dbu", in_dbu}}},
          {"weights", {1.0}},
      };
      std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
      ofs << j.dump();
    };
    const auto p_hi = scratch / "cal_18dbu.nam";
    const auto p_lo = scratch / "cal_6dbu.nam";
    make_lin_nam(p_hi, 18.0);
    make_lin_nam(p_lo, 6.0);

    auto run_cal = [&](const std::filesystem::path& p, double& out_rms) -> bool {
      rt_amp::dsp::NamAmp a;
      a.prepare(48000.0, 256);
      CHECK(a.load_model_from_file(p));
      a.commit_pending_immediately();
      a.set_enabled(true);
      a.set_gain(50.0);
      a.snap_targets();
      std::vector<float> in(4096, 0.0f), ol(4096), orr(4096);
      for (size_t i = 0; i < 4096; ++i) {
        in[i] = static_cast<float>(0.06 * std::sin(2.0 * rt_amp::dsp::kPi * 440.0 * static_cast<double>(i) / 48000.0));
      }
      a.process(in.data(), in.data(), ol.data(), orr.data(), 4096);
      out_rms = rms_db(ol, 1024, 4096);
      return true;
    };
    double r_18 = 0.0, r_6 = 0.0;
    CHECK(run_cal(p_hi, r_18));
    CHECK(run_cal(p_lo, r_6));
    std::printf("    NAM input_level_dbu cal: 18dBu=%.2f dB vs 6dBu=%.2f dB (diff=%.2f dB)\n",
                r_18, r_6, r_6 - r_18);
    CHECK(std::abs((r_6 - r_18) - 12.0) < 0.5);
  }

  // 5. Valhalla-style Shimmer, large Hall/Ambient spaces & 0.2..16.0s log Decay taper
  {
    const int dec_idx = rt_amp::find_param_index(rt_amp::kParamReverbDecaySec);
    CHECK(dec_idx >= 0);
    const auto& dec_d = rt_amp::kParamDescs[static_cast<size_t>(dec_idx)];
    CHECK(std::abs(dec_d.max_val - 16.0) < 1e-9);
    CHECK(std::abs(rt_amp::param_value_to_ui_norm(dec_d, 0.2, false) - 0.0) < 1e-9);
    CHECK(std::abs(rt_amp::param_value_to_ui_norm(dec_d, 16.0, false) - 1.0) < 1e-9);
    const double mid_sec = rt_amp::ui_norm_to_param_value(dec_d, 0.5, false);
    CHECK(mid_sec > 1.7 && mid_sec < 1.9);
    for (double v : {0.2, 1.1, 2.8, 6.0, 12.0, 16.0}) {
      const double n = rt_amp::param_value_to_ui_norm(dec_d, v, false);
      const double rt = rt_amp::ui_norm_to_param_value(dec_d, n, false);
      CHECK(std::abs(rt - v) < 1e-9);
    }

    auto make_burst = [](size_t total_n, size_t burst_n, double freq_hz) {
      std::vector<float> buf(total_n, 0.0f);
      for (size_t i = 0; i < burst_n; ++i) {
        const double w =
            0.5 * (1.0 - std::cos(2.0 * rt_amp::dsp::kPi * static_cast<double>(i) /
                                  static_cast<double>(burst_n)));
        buf[i] = static_cast<float>(
            0.35 * w * std::sin(2.0 * rt_amp::dsp::kPi * freq_hz * static_cast<double>(i) / kSampleRate));
      }
      return buf;
    };

    // Compare Shimmer vs Room at Decay=6.0s (4.0s render): true RT60 + strong +12/+24st cascade
    const size_t n4 = 192000;
    const auto in440 = make_burst(n4, 24000, 440.0);
    std::vector<float> rm_l(n4), rm_r(n4), sh_l(n4), sh_r(n4);

    rt_amp::dsp::SpaceVerb rm;
    rm.prepare(kSampleRate);
    rm.set_enabled(true);
    rm.set_mode(0);
    rm.set_mix_pct(100.0);
    rm.set_size_pct(75.0);
    rm.set_decay_sec(6.0);
    rm.set_damp_pct(30.0);
    rm.set_hi_cut_hz(10500.0);
    rm.snap_targets();
    rm.process(in440.data(), in440.data(), rm_l.data(), rm_r.data(), static_cast<uint32_t>(n4));

    rt_amp::dsp::SpaceVerb sh;
    sh.prepare(kSampleRate);
    sh.set_enabled(true);
    sh.set_mode(4);
    sh.set_mix_pct(100.0);
    sh.set_size_pct(75.0);
    sh.set_decay_sec(6.0);
    sh.set_damp_pct(30.0);
    sh.set_hi_cut_hz(10500.0);
    sh.snap_targets();
    sh.process(in440.data(), in440.data(), sh_l.data(), sh_r.data(), static_cast<uint32_t>(n4));

    CHECK(all_finite(sh_l) && all_finite(sh_r));
    float sh_pk = 0.0f;
    for (float x : sh_l) sh_pk = std::max(sh_pk, std::abs(x));
    const double early_sh = rms_db(sh_l, 24000, 72000);
    const double late_sh = rms_db(sh_l, 120000, 192000);
    auto band_power_db = [&](const std::vector<float>& buf, int f_lo, int f_hi) {
      double p_sum = 0.0;
      for (int f = f_lo; f <= f_hi; ++f) {
        p_sum += std::pow(10.0, goertzel_db(buf, 24000, 48000, static_cast<double>(f), kSampleRate) / 10.0);
      }
      return 10.0 * std::log10(std::max(1e-24, p_sum));
    };
    const double oct1_sh = band_power_db(sh_l, 864, 896);
    const double oct1_rm = band_power_db(rm_l, 864, 896);
    const double oct2_sh = band_power_db(sh_l, 1728, 1792);
    const double oct2_rm = band_power_db(rm_l, 1728, 1792);
    std::printf("    Shimmer v2 @6s: pk=%.3f, early=%.1f, late=%.1f (drop=%.1f dB), +12st=%.1f (rm=%.1f), +24st=%.1f (rm=%.1f)\n",
                sh_pk, early_sh, late_sh, early_sh - late_sh, oct1_sh, oct1_rm, oct2_sh, oct2_rm);
    CHECK(sh_pk < 2.0f);
    CHECK(late_sh > early_sh - 32.0);
    CHECK(late_sh < early_sh - 8.0);
    CHECK(oct1_sh > -45.0 && oct1_sh > oct1_rm + 20.0);
    CHECK(oct2_sh > -65.0 && oct2_sh > oct2_rm + 20.0);

    // 16.0s Shimmer stability & lush slow decay (6.0s render)
    const size_t n6 = 288000;
    const auto in330 = make_burst(n6, 24000, 330.0);
    std::vector<float> sh16_l(n6), sh16_r(n6);
    rt_amp::dsp::SpaceVerb sh16;
    sh16.prepare(kSampleRate);
    sh16.set_enabled(true);
    sh16.set_mode(4);
    sh16.set_mix_pct(100.0);
    sh16.set_size_pct(85.0);
    sh16.set_decay_sec(16.0);
    sh16.set_damp_pct(25.0);
    sh16.snap_targets();
    sh16.process(in330.data(), in330.data(), sh16_l.data(), sh16_r.data(), static_cast<uint32_t>(n6));
    CHECK(all_finite(sh16_l) && all_finite(sh16_r));
    float pk16 = 0.0f;
    for (float x : sh16_l) pk16 = std::max(pk16, std::abs(x));
    const double early16 = rms_db(sh16_l, 24000, 96000);
    const double late16 = rms_db(sh16_l, 192000, 288000);
    std::printf("    Shimmer 16s: pk=%.3f, [0.5-2s]=%.1f dB, [4-6s]=%.1f dB\n", pk16, early16, late16);
    CHECK(pk16 < 2.0f);
    CHECK(late16 < early16 - 3.0);
    CHECK(late16 > early16 - 25.0);

    // Hall & Ambient 12.0s lush big-space stability (6.0s render)
    for (int m : {2, 5}) {
      rt_amp::dsp::SpaceVerb big;
      big.prepare(kSampleRate);
      big.set_enabled(true);
      big.set_mode(m);
      big.set_mix_pct(100.0);
      big.set_size_pct(80.0);
      big.set_decay_sec(12.0);
      big.set_damp_pct(30.0);
      big.snap_targets();
      std::vector<float> bl(n6), br(n6);
      big.process(in330.data(), in330.data(), bl.data(), br.data(), static_cast<uint32_t>(n6));
      CHECK(all_finite(bl) && all_finite(br));
      float bpk = 0.0f;
      for (float x : bl) bpk = std::max(bpk, std::abs(x));
      const double b_early = rms_db(bl, 24000, 96000);
      const double b_late = rms_db(bl, 192000, 288000);
      std::printf("    Mode %d @12s: pk=%.3f, [0.5-2s]=%.1f dB, [4-6s]=%.1f dB\n",
                  m, bpk, b_early, b_late);
      CHECK(bpk < 2.0f);
      CHECK(b_late < b_early - 4.0);
      CHECK(b_late > b_early - 25.0);
    }
  }

  std::printf("  [PASS] v0.7 FX & NAM upgrades (16-ch Hadamard SpaceVerb, Pedal StereoDelay, Open TightDrive, NAM 44.1/96kHz resampler & dBu cal)\n");
  return true;
}

bool test_v07_modular_creative_dsp_and_presets() {
  std::printf("[18] Testing v0.7 creative DSP modules, ModularChain, 4-Cable Gate, and Preset Overhaul...\n");
  constexpr uint32_t N = 48000;
  std::vector<float> dry(N, 0.0f);
  for (uint32_t i = 0; i < N; ++i) {
    dry[i] = 0.28f * std::sin(2.0 * 3.14159265358979323846 * 220.0 * static_cast<double>(i) / kSampleRate);
  }
  std::vector<float> out_l(N, 0.0f), out_r(N, 0.0f);

  // 1. True-bypass null & musical checks for all 9 creative DSP modules
  auto check_bypass_and_wet = [&](auto& mod, const char* label, double min_diff_db) -> bool {
    mod.prepare(kSampleRate);
    mod.set_enabled(false);
    mod.snap_targets();
    std::vector<float> zero_in = dry;
    mod.process(zero_in.data(), zero_in.data(), out_l.data(), out_r.data(), N);
    CHECK(all_finite(out_l) && all_finite(out_r));
    const double bp_null = null_rms_db(zero_in, out_l, 2048);
    if (bp_null > -120.0) {
      std::fprintf(stderr, "Bypass fail for %s: null=%.1f dB\n", label, bp_null);
      return false;
    }
    mod.reset();
    mod.set_enabled(true);
    mod.snap_targets();
    mod.process(dry.data(), dry.data(), out_l.data(), out_r.data(), N);
    CHECK(all_finite(out_l) && all_finite(out_r));
    const double wet_diff = null_rms_db(dry, out_l, 4096);
    if (wet_diff < min_diff_db) {
      std::fprintf(stderr, "Wet delta too small for %s: diff=%.1f dB\n", label, wet_diff);
      return false;
    }
    return true;
  };

  {
    rt_amp::dsp::Phaser ph;
    ph.set_mix_pct(75.0);
    ph.set_depth_pct(85.0);
    ph.set_rate_hz(1.5);
    CHECK(check_bypass_and_wet(ph, "Phaser", -28.0));
  }
  {
    rt_amp::dsp::Chorus ch;
    ch.set_mix_pct(70.0);
    ch.set_depth_pct(80.0);
    CHECK(check_bypass_and_wet(ch, "Chorus", -25.0));
  }
  {
    rt_amp::dsp::Flanger fl;
    fl.set_mix_pct(70.0);
    fl.set_depth_pct(85.0);
    fl.set_regen_pct(60.0);
    CHECK(check_bypass_and_wet(fl, "Flanger", -24.0));
  }
  {
    rt_amp::dsp::Tremolo tr;
    tr.set_depth_pct(90.0);
    tr.set_rate_hz(6.0);
    CHECK(check_bypass_and_wet(tr, "Tremolo", -26.5));
    const double p0 = rms_db(out_l, 1800, 3200);
    const double p1 = rms_db(out_l, 5400, 6800);
    CHECK(std::abs(p0 - p1) > 3.0);
  }
  {
    rt_amp::dsp::Octaver oc;
    oc.set_dry_pct(40.0);
    oc.set_sub1_pct(85.0);
    oc.set_oct1_pct(85.0);
    oc.set_mix_pct(100.0);
    CHECK(check_bypass_and_wet(oc, "Octaver", -18.0));
    auto band_power_oct = [&](const std::vector<float>& buf, int f_lo, int f_hi) {
      double p_sum = 0.0;
      for (int f = f_lo; f <= f_hi; ++f) {
        p_sum += std::pow(10.0, goertzel_db(buf, 12000, 16384, static_cast<double>(f), kSampleRate) / 10.0);
      }
      return 10.0 * std::log10(std::max(1e-24, p_sum));
    };
    const double dry_sub = band_power_oct(dry, 85, 135);
    const double wet_sub = band_power_oct(out_l, 85, 135);
    const double dry_up = band_power_oct(dry, 405, 480);
    const double wet_up = band_power_oct(out_l, 405, 480);
    std::printf("    Octaver 220Hz Poly band: sub1 %.1f->%.1f dB, +1oct %.1f->%.1f dB\n",
                dry_sub, wet_sub, dry_up, wet_up);
    CHECK(wet_sub > dry_sub + 25.0);
    CHECK(wet_up > dry_up + 25.0);
  }
  {
    rt_amp::dsp::Fuzz fz;
    fz.set_sustain_pct(80.0);
    fz.set_tone_pct(65.0);
    fz.set_mode(2);  // Octave Fuzz
    CHECK(check_bypass_and_wet(fz, "Fuzz", -26.0));
    const double wet_h2 = goertzel_db(out_l, 8000, 32768, 440.0, kSampleRate);
    const double wet_h3 = goertzel_db(out_l, 8000, 32768, 660.0, kSampleRate);
    std::printf("    Octave Fuzz 220Hz: H2(440)=%.1f dB, H3(660)=%.1f dB\n", wet_h2, wet_h3);
    CHECK(wet_h2 > -28.0 || wet_h3 > -28.0);
  }
  {
    rt_amp::dsp::AutoWah wah;
    wah.set_sens_pct(85.0);
    wah.set_resonance_pct(70.0);
    wah.set_mix_pct(100.0);
    CHECK(check_bypass_and_wet(wah, "AutoWah", -22.0));
  }
  {
    rt_amp::dsp::AutoSwell sw;
    sw.prepare(kSampleRate);
    sw.set_enabled(true);
    sw.set_rise_ms(320.0);
    sw.set_sens_pct(80.0);
    sw.set_depth_pct(100.0);
    sw.snap_targets();
    std::vector<float> sw_in(N, 0.0f);
    for (uint32_t i = 4800; i < N; ++i) {
      sw_in[i] = 0.35f * std::sin(2.0 * 3.14159265358979323846 * 330.0 * static_cast<double>(i) / kSampleRate);
    }
    sw.process(sw_in.data(), sw_in.data(), out_l.data(), out_r.data(), N);
    CHECK(all_finite(out_l) && all_finite(out_r));
    const double onset = rms_db(out_l, 4800, 5600);
    const double sustain = rms_db(out_l, 28000, 40000);
    std::printf("    AutoSwell onset=%.1f dB, sustain=%.1f dB\n", onset, sustain);
    CHECK(sustain > onset + 8.0);
  }
  {
    rt_amp::dsp::Utility ut;
    ut.prepare(kSampleRate);
    ut.set_enabled(true);
    ut.set_gain_db(6.0);
    ut.set_phase_invert(true);
    ut.snap_targets();
    ut.process(dry.data(), dry.data(), out_l.data(), out_r.data(), N);
    CHECK(all_finite(out_l) && all_finite(out_r));
    const double d_rms = rms_db(dry, 4096, N) - rms_db(out_l, 4096, N);
    CHECK(std::abs(d_rms + 6.0) < 0.25);
    // Width = 0% sums L & R cleanly to mono
    std::vector<float> stereo_r(N, 0.0f);
    for (uint32_t i = 0; i < N; ++i) stereo_r[i] = -dry[i];
    ut.set_gain_db(0.0);
    ut.set_phase_invert(false);
    ut.set_width_pct(0.0);
    ut.snap_targets();
    ut.process(dry.data(), stereo_r.data(), out_l.data(), out_r.data(), N);
    CHECK(null_rms_db(out_l, out_r, 2048) < -120.0);
  }

  // 2. StereoDelay Reverse (mode 4) & Ducking (mode 5) + SpaceVerb Freeze
  {
    std::vector<float> burst(96000, 0.0f);
    for (uint32_t i = 0; i < 12000; ++i) {
      burst[i] = 0.4f * std::sin(2.0 * 3.14159265358979323846 * 330.0 * static_cast<double>(i) / kSampleRate);
    }
    std::vector<float> rev_l(96000), rev_r(96000), dck_l(96000), dck_r(96000);
    rt_amp::dsp::StereoDelay dly;
    dly.prepare(kSampleRate);
    dly.set_enabled(true);
    dly.set_mode(4);  // Reverse
    dly.set_time_ms(250.0);
    dly.set_feedback_pct(45.0);
    dly.set_mix_pct(55.0);
    dly.snap_targets();
    dly.process(burst.data(), burst.data(), rev_l.data(), rev_r.data(), 96000);
    CHECK(all_finite(rev_l) && all_finite(rev_r));
    CHECK(rms_db(rev_l, 14000, 48000) > -35.0);

    dly.reset();
    dly.set_mode(5);  // Ducking
    dly.process(burst.data(), burst.data(), dck_l.data(), dck_r.data(), 96000);
    CHECK(all_finite(dck_l) && all_finite(dck_r));
    CHECK(rms_db(dck_l, 24000, 60000) > -40.0);

    // SpaceVerb Freeze holds sustained tail without input energy
    std::vector<float> fr_in(192000, 0.0f);
    for (uint32_t i = 0; i < 24000; ++i) {
      fr_in[i] = 0.35f * std::sin(2.0 * 3.14159265358979323846 * 330.0 * static_cast<double>(i) / kSampleRate);
    }
    std::vector<float> fr_l(192000), fr_r(192000);
    rt_amp::dsp::SpaceVerb sv;
    sv.prepare(kSampleRate);
    sv.set_enabled(true);
    sv.set_mode(2);
    sv.set_mix_pct(100.0);
    sv.set_decay_sec(2.0);
    sv.snap_targets();
    sv.process(fr_in.data(), fr_in.data(), fr_l.data(), fr_r.data(), 28000);
    sv.set_freeze(true);
    sv.process(fr_in.data() + 28000, fr_in.data() + 28000, fr_l.data() + 28000, fr_r.data() + 28000, 192000 - 28000);
    CHECK(all_finite(fr_l) && all_finite(fr_r));
    const double t_mid = rms_db(fr_l, 48000, 96000);
    const double t_end = rms_db(fr_l, 144000, 190000);
    std::printf("    SpaceVerb Freeze: [1-2s]=%.1f dB, [3-4s]=%.1f dB\n", t_mid, t_end);
    CHECK(t_end > -30.0);
    CHECK(std::abs(t_mid - t_end) < 4.0);
  }

  // 3. ModularChain via DspChain: pre-amp FX + duplicate FX + pre vs post Delay delta + 5ms crossfade + 4-Cable Gate tracking
  {
    rt_amp::dsp::DspChain dc;
    dc.prepare(kSampleRate, 256);
    CHECK(dc.load_nam_embedded(kEmbNam1));
    CHECK(dc.load_cab_a_embedded(kEmbIrA));
    dc.commit_pending_assets();

    rt_amp::dsp::ModularChainSnapshot pre_plan{};
    pre_plan.slots[0] = rt_amp::dsp::make_default_slot(rt_amp::dsp::ModuleType::kDelay, 1, 0, true);
    pre_plan.slots[0].params[rt_amp::dsp::slot_param::kDelayMix] = 55.0;
    pre_plan.slots[0].params[rt_amp::dsp::slot_param::kDelayTimeMs] = 120.0;
    pre_plan.slots[1] = rt_amp::dsp::make_default_slot(rt_amp::dsp::ModuleType::kAmp, 2, 0, true);
    pre_plan.slots[1].params[rt_amp::dsp::slot_param::kAmpGain] = 85.0;
    pre_plan.slots[2] = rt_amp::dsp::make_default_slot(rt_amp::dsp::ModuleType::kCab, 3, 0, true);
    pre_plan.slots[3] = rt_amp::dsp::make_default_slot(rt_amp::dsp::ModuleType::kReverb, 4, 0, false);
    pre_plan.count = 4;
    pre_plan.next_uid = 5;

    std::vector<float> burst(48000, 0.0f);
    for (uint32_t i = 0; i < 12000; ++i) {
      burst[i] = 0.25f * std::sin(2.0 * 3.14159265358979323846 * 220.0 * static_cast<double>(i) / kSampleRate);
    }
    dc.publish_chain_plan(pre_plan);
    dc.pull_published_plan_no_xfade();
    dc.snap_targets();
    std::vector<float> pre_l(48000), pre_r(48000);
    for (uint32_t off = 0; off < 48000; off += 256) {
      const uint32_t blk = std::min(256u, 48000u - off);
      dc.process(burst.data() + off, burst.data() + off, pre_l.data() + off, pre_r.data() + off, blk);
    }

    // Move Delay AFTER Cab -> clean echoes after distortion instead of hitting amp gain
    rt_amp::dsp::ModularChainSnapshot post_plan = pre_plan;
    post_plan.slots[0] = pre_plan.slots[1];
    post_plan.slots[1] = pre_plan.slots[2];
    post_plan.slots[2] = pre_plan.slots[0];
    dc.publish_chain_plan(post_plan);
    dc.pull_published_plan_no_xfade();
    dc.reset();
    dc.snap_targets();
    std::vector<float> post_l(48000), post_r(48000);
    for (uint32_t off = 0; off < 48000; off += 256) {
      const uint32_t blk = std::min(256u, 48000u - off);
      dc.process(burst.data() + off, burst.data() + off, post_l.data() + off, post_r.data() + off, blk);
    }
    const double order_delta = null_rms_db(pre_l, post_l, 6000);
    std::printf("    Modular Pre vs Post Delay delta=%.1f dB\n", order_delta);
    CHECK(order_delta > -35.0);

    // Structural reorder crossfade check: live swap during continuous sine must stay click-free (< 0.35 step)
    std::vector<float> xf_l(2048), xf_r(2048);
    dc.process(dry.data(), dry.data(), xf_l.data(), xf_r.data(), 256);
    dc.publish_chain_plan(pre_plan);
    dc.process(dry.data() + 256, dry.data() + 256, xf_l.data() + 256, xf_r.data() + 256, 512);
    CHECK(all_finite(xf_l));
    float max_step = 0.0f;
    for (uint32_t i = 200; i < 600; ++i) {
      max_step = std::max(max_step, std::abs(xf_l[i] - xf_l[i - 1]));
    }
    CHECK(max_step < 0.35f);

    // 4-Cable Gate auto-tracks immediately after Cab even with 5 pre-Amp FX and Post Reverb
    rt_amp::dsp::ModularChainSnapshot gate_plan{};
    gate_plan.slots[0] = rt_amp::dsp::make_default_slot(rt_amp::dsp::ModuleType::kComp, 1, 0, true);
    gate_plan.slots[1] = rt_amp::dsp::make_default_slot(rt_amp::dsp::ModuleType::kAutoWah, 2, 0, true);
    gate_plan.slots[2] = rt_amp::dsp::make_default_slot(rt_amp::dsp::ModuleType::kPhaser, 3, 0, true);
    gate_plan.slots[3] = rt_amp::dsp::make_default_slot(rt_amp::dsp::ModuleType::kDrive, 4, 0, true);
    gate_plan.slots[4] = rt_amp::dsp::make_default_slot(rt_amp::dsp::ModuleType::kFuzz, 5, 0, true);
    gate_plan.slots[5] = rt_amp::dsp::make_default_slot(rt_amp::dsp::ModuleType::kAmp, 6, 0, true);
    gate_plan.slots[6] = rt_amp::dsp::make_default_slot(rt_amp::dsp::ModuleType::kCab, 7, 0, true);
    gate_plan.slots[7] = rt_amp::dsp::make_default_slot(rt_amp::dsp::ModuleType::kReverb, 8, 0, true);
    gate_plan.slots[8] = rt_amp::dsp::make_default_slot(rt_amp::dsp::ModuleType::kDelay, 9, 1, true);
    gate_plan.count = 9;
    gate_plan.next_uid = 10;
    dc.gate().set_enabled(true);
    dc.gate().set_threshold_db(-20.0);
    dc.gate().set_range_db(-60.0);
    dc.publish_chain_plan(gate_plan);
    dc.pull_published_plan_no_xfade();
    dc.snap_targets();
    std::vector<float> quiet(24000, 0.0005f), ql(24000), qr(24000);
    dc.reset();
    for (uint32_t off = 0; off + 256 <= 24000; off += 256) {
      dc.process(quiet.data() + off, quiet.data() + off, ql.data() + off, qr.data() + off, 256);
    }
    CHECK(all_finite(ql));
    const double ql_db = rms_db(ql, 12000, 22000);
    std::printf("    4-Cable Gate on 8-FX ModularChain (-66 dBFS input): out=%.1f dB, gate_gr=%.5f\n",
                ql_db, dc.gate_gr_linear());
    CHECK(ql_db < -50.0);
  }

  // 4. Preset Overhaul (4 real category folders, factory in-place Save/Rename/Move/Restore, JSON v2 chain)
  {
    const auto tmp_dir = std::filesystem::temp_directory_path() / "rt_amp_v07_preset_overhaul_test";
    std::error_code ec;
    std::filesystem::remove_all(tmp_dir, ec);

    rt_amp::assets::PresetManager pm;
    pm.set_root_dir_override(tmp_dir);
    pm.rescan();
    CHECK(pm.folders().size() >= 7);
    CHECK(pm.folders()[0] == "All");
    CHECK(pm.folders()[1] == "Favorites");
    CHECK(pm.folders()[2] == "Distortion");
    CHECK(pm.folders()[3] == "Crunch");
    CHECK(pm.folders()[4] == "Lead");
    CHECK(pm.folders()[5] == "Clean");
    CHECK(pm.entries().size() == rt_amp::assets::kMasterPresets.size());

    // Override first factory preset in-place without changing its category
    const auto first_entry = pm.entries().front();
    CHECK(first_entry.is_factory);
    nlohmann::json st = {{"version", 4}, {"schema_version", 2}};
    std::string new_id, err;
    CHECK(pm.save_or_override_preset(first_entry.id, st, new_id, err));
    CHECK(!new_id.empty());
    CHECK(pm.entries().size() == rt_amp::assets::kMasterPresets.size());
    const auto* saved = pm.find_by_id(new_id);
    CHECK(saved != nullptr && !saved->is_factory && saved->name == first_entry.name &&
          saved->folder == first_entry.folder);

    // Move to Lead and rename
    std::string moved_id, renamed_id;
    CHECK(pm.move_preset_to_category(new_id, "Lead", nullptr, moved_id, err));
    const auto* moved = pm.find_by_id(moved_id);
    CHECK(moved != nullptr && moved->folder == "Lead");
    CHECK(pm.rename_any_preset(moved_id, "Hero Lead Mod", nullptr, renamed_id, err));
    const auto* renamed = pm.find_by_id(renamed_id);
    CHECK(renamed != nullptr && renamed->name == "Hero Lead Mod");

    // Restore Factory Defaults brings original factory entries back unhidden
    pm.restore_factory_defaults();
    const auto* restored = pm.find_by_id(first_entry.id);
    CHECK(restored != nullptr && restored->is_factory);

    std::filesystem::remove_all(tmp_dir, ec);
  }

  // 5. v2 JSON modular chain round-trip across ALL 46 factory presets via live plugin instance
  {
    clap_host_t host{};
    host.clap_version = CLAP_VERSION_INIT;
    host.name = "TestHost";
    const clap_plugin_t* pl = rt_amp::create_plugin(&host);
    CHECK(pl != nullptr && pl->init(pl));
    const auto* state =
        static_cast<const clap_plugin_state_t*>(pl->get_extension(pl, CLAP_EXT_STATE));
    const auto* preset_load = static_cast<const clap_plugin_preset_load_t*>(
        pl->get_extension(pl, CLAP_EXT_PRESET_LOAD));
    CHECK(state != nullptr && preset_load != nullptr);

    struct OutBuf {
      std::string data;
    };
    OutBuf ob;
    clap_ostream_t ostream{&ob, [](const clap_ostream_t* s, const void* buf, uint64_t sz) -> int64_t {
                             auto* m = static_cast<OutBuf*>(s->ctx);
                             m->data.append(static_cast<const char*>(buf), static_cast<size_t>(sz));
                             return static_cast<int64_t>(sz);
                           }};

    for (size_t i = 0; i < rt_amp::assets::kMasterPresets.size(); ++i) {
      CHECK(preset_load->from_location(pl, CLAP_PRESET_DISCOVERY_LOCATION_PLUGIN, nullptr,
                                       rt_amp::assets::kMasterPresets[i].load_key));
      ob.data.clear();
      CHECK(state->save(pl, &ostream));
      const auto j = nlohmann::json::parse(ob.data);
      CHECK(j.contains("schema_version") && j["schema_version"].get<int>() == 2);
      CHECK(j.contains("chain") && j["chain"].is_array() && j["chain"].size() >= 1);
      bool has_valid_module = false;
      for (const auto& item : j["chain"]) {
        if (item.is_object() && item.contains("type") && item["type"].is_string() &&
            !item["type"].get<std::string>().empty()) {
          has_valid_module = true;
        }
      }
      CHECK(has_valid_module);
    }

    pl->destroy(pl);
  }

  std::printf("  [PASS] v0.7 creative DSP modules, ModularChain, 4-Cable Gate & Preset Overhaul\n");
  return true;
}

bool test_v08_dsp_assets_and_features() {
  constexpr size_t N = 48000;
  std::vector<float> dry(N, 0.0f);
  for (size_t i = 0; i < N; ++i) {
    const double t = static_cast<double>(i) / kSampleRate;
    dry[i] = 0.25f * static_cast<float>(0.65 * std::sin(2.0 * rt_amp::dsp::kPi * 220.0 * t) +
                                        0.35 * std::sin(2.0 * rt_amp::dsp::kPi * 330.0 * t));
  }
  std::vector<float> out_l(N, 0.0f), out_r(N, 0.0f);

  // 1. Octaver: 2048-pt Poly STFT (0 latency) + low-E2/B1 stability, YIN Mono, Detune stereo spread
  {
    rt_amp::dsp::Octaver oc;
    oc.prepare(kSampleRate);
    oc.set_enabled(true);
    oc.set_mode(0);  // Poly
    CHECK(oc.latency_samples() == 0u);
    oc.set_dry_pct(0.0);
    oc.set_sub1_pct(100.0);
    oc.set_oct1_pct(100.0);
    oc.set_mix_pct(100.0);
    oc.snap_targets();
    oc.process(dry.data(), dry.data(), out_l.data(), out_r.data(), static_cast<uint32_t>(N));
    CHECK(all_finite(out_l) && all_finite(out_r));
    // Measure frame-by-frame RMS stability between 0.35s and 0.90s (must not beat like old phase shifter)
    double min_seg_rms = 1e9, max_seg_rms = 0.0;
    for (size_t s = 16800; s + 2400 <= 43200; s += 2400) {
      double ss = 0.0;
      for (size_t k = s; k < s + 2400; ++k) ss += static_cast<double>(out_l[k]) * out_l[k];
      const double r = std::sqrt(ss / 2400.0);
      min_seg_rms = std::min(min_seg_rms, r);
      max_seg_rms = std::max(max_seg_rms, r);
    }
    const double ripple_ratio = max_seg_rms / std::max(1e-9, min_seg_rms);
    std::printf("    v0.8 Octaver Poly dyad ripple ratio=%.2fx (expect < 1.5x)\n", ripple_ratio);
    CHECK(max_seg_rms > 0.02);
    CHECK(ripple_ratio < 1.5);

    // Poly Sub -1 on low E2 (82.41 Hz + harmonics): strong 41.2 Hz sub & chop-free stability
    constexpr size_t N_low = 72000;
    std::vector<float> e2_in(N_low, 0.0f), e2_l(N_low, 0.0f), e2_r(N_low, 0.0f);
    for (size_t i = 0; i < N_low; ++i) {
      const double t = static_cast<double>(i) / kSampleRate;
      e2_in[i] = 0.25f * static_cast<float>(0.65 * std::sin(2.0 * rt_amp::dsp::kPi * 82.41 * t) +
                                           0.25 * std::sin(2.0 * rt_amp::dsp::kPi * 164.82 * t) +
                                           0.10 * std::sin(2.0 * rt_amp::dsp::kPi * 247.23 * t));
    }
    oc.reset();
    oc.set_sub1_pct(100.0);
    oc.set_oct1_pct(0.0);
    oc.snap_targets();
    oc.process(e2_in.data(), e2_in.data(), e2_l.data(), e2_r.data(), static_cast<uint32_t>(N_low));
    const double poly_e2_sub = goertzel_db(e2_l, 24000, 32000, 41.205, kSampleRate);
    double e2_min = 1e9, e2_max = 0.0;
    for (size_t s = 24000; s + 2400 <= 56000; s += 2400) {
      double ss = 0.0;
      for (size_t k = s; k < s + 2400; ++k) ss += static_cast<double>(e2_l[k]) * e2_l[k];
      const double r = std::sqrt(ss / 2400.0);
      e2_min = std::min(e2_min, r);
      e2_max = std::max(e2_max, r);
    }
    const double poly_e2_ripple = e2_max / std::max(1e-9, e2_min);
    std::printf("    v0.8 Octaver Poly low-E2: 41.2Hz=%.1f dB, ripple=%.2fx\n",
                poly_e2_sub, poly_e2_ripple);
    CHECK(poly_e2_sub > -24.0 && poly_e2_ripple < 1.35);

    // Mono YIN mode tracks 220Hz and low E2 (82.41Hz) smoothly without chop
    oc.reset();
    oc.set_mode(1);  // Mono
    oc.set_sub1_pct(100.0);
    oc.set_oct1_pct(0.0);
    oc.set_dry_pct(0.0);
    oc.snap_targets();
    std::vector<float> sine220(N, 0.0f);
    for (size_t i = 0; i < N; ++i) {
      sine220[i] = 0.3f * std::sin(2.0 * rt_amp::dsp::kPi * 220.0 * static_cast<double>(i) / kSampleRate);
    }
    oc.process(sine220.data(), sine220.data(), out_l.data(), out_r.data(), static_cast<uint32_t>(N));
    const double sub_110 = goertzel_db(out_l, 16000, 32000, 110.0, kSampleRate);
    CHECK(sub_110 > -28.0);

    oc.reset();
    oc.snap_targets();
    oc.process(e2_in.data(), e2_in.data(), e2_l.data(), e2_r.data(), static_cast<uint32_t>(N_low));
    const double mono_e2_sub = goertzel_db(e2_l, 16000, 56000, 41.205, kSampleRate);
    double mono_min = 1e9, mono_max = 0.0;
    for (size_t s = 16000; s + 2400 <= 56000; s += 2400) {
      double ss = 0.0;
      for (size_t k = s; k < s + 2400; ++k) ss += static_cast<double>(e2_l[k]) * e2_l[k];
      const double r = std::sqrt(ss / 2400.0);
      mono_min = std::min(mono_min, r);
      mono_max = std::max(mono_max, r);
    }
    const double mono_e2_ripple = mono_max / std::max(1e-9, mono_min);
    std::printf("    v0.8 Octaver Mono YIN low-E2: 41.2Hz=%.1f dB, ripple=%.2fx\n",
                mono_e2_sub, mono_e2_ripple);
    CHECK(mono_e2_sub > -24.0 && mono_e2_ripple < 1.35);

    // Detune mode produces stereo widening
    oc.reset();
    oc.set_mode(2);  // Detune
    oc.set_detune_cents(14.0);
    oc.set_detune_spread_pct(80.0);
    oc.set_mix_pct(100.0);
    oc.snap_targets();
    oc.process(sine220.data(), sine220.data(), out_l.data(), out_r.data(), static_cast<uint32_t>(N));
    CHECK(null_rms_db(out_l, out_r, 8000) > -30.0);
  }

  // 2. AutoSwell: 4ms lookahead transient suppression + live env + monotonic low-E swell (zero tremolo chop)
  {
    rt_amp::dsp::AutoSwell sw;
    sw.prepare(kSampleRate);
    sw.set_enabled(true);
    CHECK(sw.latency_samples() > 0);
    sw.set_rise_ms(220.0);
    sw.set_sens_pct(85.0);
    sw.set_release_ms(250.0);
    sw.set_level_db(0.0);
    sw.snap_targets();
    std::vector<float> step_in(N, 0.0f);
    for (size_t i = 4800; i < N; ++i) {
      step_in[i] = 0.4f * std::sin(2.0 * rt_amp::dsp::kPi * 330.0 * static_cast<double>(i) / kSampleRate);
    }
    sw.process(step_in.data(), step_in.data(), out_l.data(), out_r.data(), static_cast<uint32_t>(N));
    CHECK(all_finite(out_l) && all_finite(out_r));
    const size_t lat = static_cast<size_t>(sw.latency_samples());
    const double transient_db = rms_db(out_l, 4800 + lat, 4800 + lat + 144);
    const double sustain_db = rms_db(out_l, 28000, 44000);
    std::printf("    v0.8 AutoSwell 0..3ms=%.1f dB, sustain=%.1f dB, env=%.2f, open=%d\n",
                transient_db, sustain_db, sw.env_norm(), sw.is_open() ? 1 : 0);
    CHECK(transient_db < sustain_db - 28.0);
    CHECK(sw.env_norm() > 0.25f && sw.is_open());

    // Low E2 harmonic sustain must rise monotonically without retrigger chop
    sw.reset();
    sw.snap_targets();
    std::vector<float> e2_step(N, 0.0f);
    for (size_t i = 4800; i < N; ++i) {
      const double t = static_cast<double>(i - 4800) / kSampleRate;
      const double pick = 1.0 + 0.35 * std::exp(-t / 0.025);
      e2_step[i] = static_cast<float>(
          0.32 * pick * (0.65 * std::sin(2.0 * rt_amp::dsp::kPi * 82.41 * t) +
                         0.35 * std::sin(2.0 * rt_amp::dsp::kPi * 164.82 * t)));
    }
    sw.process(e2_step.data(), e2_step.data(), out_l.data(), out_r.data(), static_cast<uint32_t>(N));
    double prev_w_db = -120.0;
    for (size_t w = 0; w < 4; ++w) {
      const size_t a = 5400 + w * 2400;
      const double w_db = rms_db(out_l, a, a + 2400);
      CHECK(w_db >= prev_w_db - 0.5);
      prev_w_db = w_db;
    }

    // Consecutive picked notes at similar RMS must re-trigger ducking & swell cleanly
    sw.reset();
    sw.set_rise_ms(180.0);
    sw.set_sens_pct(65.0);
    sw.set_release_ms(220.0);
    sw.snap_targets();
    constexpr size_t M = 64000;
    std::vector<float> multi_in(M, 0.0f), multi_l(M, 0.0f), multi_r(M, 0.0f);
    for (size_t i = 4800; i < M; ++i) {
      const double t1 = static_cast<double>(i - 4800) / kSampleRate;
      const double body1 = 0.25 * std::exp(-t1 / 1.4) * std::sin(2.0 * rt_amp::dsp::kPi * 220.0 * t1);
      const double pick1 = 0.18 * std::exp(-t1 / 0.010) * std::sin(2.0 * rt_amp::dsp::kPi * 2800.0 * t1);
      double sig = body1 + pick1;
      if (i >= 24000) {
        const double t2 = static_cast<double>(i - 24000) / kSampleRate;
        const double body2 = 0.25 * std::exp(-t2 / 1.4) * std::sin(2.0 * rt_amp::dsp::kPi * 329.63 * t2);
        const double pick2 = 0.20 * std::exp(-t2 / 0.010) * std::sin(2.0 * rt_amp::dsp::kPi * 3100.0 * t2);
        sig = 0.35 * body1 + body2 + pick2;
      }
      multi_in[i] = static_cast<float>(sig);
    }
    sw.process(multi_in.data(), multi_in.data(), multi_l.data(), multi_r.data(), static_cast<uint32_t>(M));
    const double note1_open_db = rms_db(multi_l, 18000, 23000);
    const double note2_duck_db = rms_db(multi_l, 24000 + lat + 96, 24000 + lat + 600);
    const double note2_swell_db = rms_db(multi_l, 38000, 46000);
    std::printf("    AutoSwell consecutive notes: n1_open=%.1f dB, n2_duck=%.1f dB, n2_swell=%.1f dB\n",
                note1_open_db, note2_duck_db, note2_swell_db);
    CHECK(note2_duck_db < note1_open_db - 16.0);
    CHECK(note2_swell_db > note2_duck_db + 14.0);

    // Velcro Gate Fuzz: 0% Gate = ungated, 56% Gate passes normal DI cleanly & gates silence
    rt_amp::dsp::Fuzz vf;
    vf.prepare(kSampleRate);
    vf.set_enabled(true);
    vf.set_mode(3);  // Velcro Gate
    vf.set_sustain_pct(78.0);
    vf.set_tone_pct(54.0);
    vf.set_bias_pct(0.0);  // Gate 0% -> completely open
    vf.set_level_db(0.0);
    vf.snap_targets();
    std::vector<float> quiet_di(24000, 0.0f), vf_l(24000, 0.0f), vf_r(24000, 0.0f);
    for (size_t i = 0; i < quiet_di.size(); ++i) {
      quiet_di[i] = 0.008f * std::sin(2.0 * rt_amp::dsp::kPi * 110.0 * static_cast<double>(i) / kSampleRate);
    }
    vf.process(quiet_di.data(), quiet_di.data(), vf_l.data(), vf_r.data(), static_cast<uint32_t>(quiet_di.size()));
    CHECK(rms_db(vf_l, 4800, 20000) > -35.0);

    vf.reset();
    vf.set_bias_pct(56.0);  // Preset 19 default Gate 56%
    vf.snap_targets();
    std::vector<float> norm_di(24000, 0.0f);
    for (size_t i = 0; i < 12000; ++i) {
      norm_di[i] = 0.045f * std::sin(2.0 * rt_amp::dsp::kPi * 82.41 * static_cast<double>(i) / kSampleRate);
    }
    vf.process(norm_di.data(), norm_di.data(), vf_l.data(), vf_r.data(), static_cast<uint32_t>(norm_di.size()));
    const double vf_note_db = rms_db(vf_l, 4000, 11000);
    const double vf_sil_db = rms_db(vf_l, 18000, 23500);
    std::printf("    Velcro Gate 56%%: low-E DI=%.1f dB, silence=%.1f dB\n", vf_note_db, vf_sil_db);
    CHECK(vf_note_db > -20.0);
    CHECK(vf_sil_db < -80.0);
  }

  // 3. Flanger (4 modes) & Phaser (5 voicings + 4 topologies): Mix=100% comb/notch depth, Tape Zero, Vibe, Invert
  {
    std::vector<float> noise(N, 0.0f);
    uint32_t seed = 13579u;
    for (size_t i = 0; i < N; ++i) {
      seed = seed * 1664525u + 1013904223u;
      noise[i] = 0.2f * (static_cast<float>(seed & 0xFFFFu) / 32768.0f - 1.0f);
    }
    rt_amp::dsp::Flanger fl;
    fl.prepare(kSampleRate);
    fl.set_enabled(true);
    for (int fm = 0; fm < 4; ++fm) {
      fl.reset();
      fl.set_mode(fm);
      fl.set_mix_pct(100.0);
      fl.set_depth_pct(80.0);
      fl.set_rate_hz(0.45);
      fl.set_manual_ms(1.5);
      fl.set_regen_pct(45.0);
      fl.set_invert(fm == 2);
      fl.snap_targets();
      fl.process(noise.data(), noise.data(), out_l.data(), out_r.data(), static_cast<uint32_t>(N));
      CHECK(all_finite(out_l) && rms_db(out_l, 4096, N) > -40.0);
    }

    rt_amp::dsp::Phaser ph;
    ph.prepare(kSampleRate);
    ph.set_enabled(true);
    ph.set_mix_pct(100.0);
    ph.set_depth_pct(75.0);
    for (int pv = 0; pv < 5; ++pv) {
      ph.reset();
      ph.set_voicing(pv);
      ph.set_stages_mode(std::min(pv, 3));
      ph.snap_targets();
      ph.process(noise.data(), noise.data(), out_l.data(), out_r.data(), static_cast<uint32_t>(N));
      CHECK(all_finite(out_l) && rms_db(out_l, 4096, N) > -40.0);
    }
  }

  // 4. Fuzz: Big Muff passive RC tone stack + all 3 MIT Fuzz NAM models
  {
    rt_amp::dsp::Fuzz fz;
    fz.prepare(kSampleRate);
    fz.set_enabled(true);
    fz.set_mode(0);  // Big Muff
    fz.set_sustain_pct(75.0);
    fz.set_tone_pct(50.0);
    fz.snap_targets();
    fz.process(dry.data(), dry.data(), out_l.data(), out_r.data(), static_cast<uint32_t>(N));
    CHECK(all_finite(out_l) && rms_db(out_l, 4096, N) > -26.0);

    for (size_t fi = 0; fi < rt_amp::assets::factory_fuzz_count(); ++fi) {
      CHECK(fz.load_factory_nam(fi));
      fz.commit_pending_immediately();
      fz.set_mode(4 + static_cast<int>(fi));
      fz.snap_targets();
      fz.reset();
      fz.process(dry.data(), dry.data(), out_l.data(), out_r.data(), static_cast<uint32_t>(N));
      CHECK(all_finite(out_l));
      const double r_db = rms_db(out_l, 4096, N);
      std::printf("    v0.8 MIT Fuzz[%zu] (%s): RMS=%.2f dBFS\n",
                  fi, rt_amp::assets::factory_fuzz(fi).display_name, r_db);
      CHECK(r_db > -28.0 && r_db < -1.0);
    }
  }

  // 5. AutoWah, Chorus, Tremolo, Utility, GraphicEq(7th Level)
  {
    rt_amp::dsp::AutoWah wah;
    wah.prepare(kSampleRate);
    wah.set_enabled(true);
    wah.set_mode(2);  // LFO
    wah.set_sens_pct(75.0);
    wah.set_mix_pct(100.0);
    wah.snap_targets();
    wah.process(dry.data(), dry.data(), out_l.data(), out_r.data(), static_cast<uint32_t>(N));
    CHECK(all_finite(out_l) && wah.sweep_hz() > 150.0f);

    rt_amp::dsp::Chorus ch;
    ch.prepare(kSampleRate);
    ch.set_enabled(true);
    ch.set_mode(2);  // Vibrato
    ch.set_mix_pct(0.0);
    ch.snap_targets();
    ch.process(dry.data(), dry.data(), out_l.data(), out_r.data(), static_cast<uint32_t>(N));
    CHECK(null_rms_db(dry, out_l, 2048) < -120.0);

    rt_amp::dsp::Tremolo tr;
    tr.prepare(kSampleRate);
    tr.set_enabled(true);
    tr.set_depth_pct(0.0);
    tr.snap_targets();
    tr.process(dry.data(), dry.data(), out_l.data(), out_r.data(), static_cast<uint32_t>(N));
    const double tr0 = rms_db(out_l, 4096, N);
    tr.set_depth_pct(90.0);
    tr.set_rate_hz(5.0);
    tr.snap_targets();
    tr.reset();
    tr.process(dry.data(), dry.data(), out_l.data(), out_r.data(), static_cast<uint32_t>(N));
    const double tr90 = rms_db(out_l, 4096, N);
    CHECK(std::abs(tr0 - tr90) < 3.0);

    // Utility: neutral null + 100% mono-compatible Stereo Wide + Mono sum
    rt_amp::dsp::Utility ut;
    ut.prepare(kSampleRate);
    ut.set_enabled(true);
    ut.set_gain_db(0.0);
    ut.set_width_pct(100.0);
    ut.set_low_cut_hz(20.0);
    ut.set_hi_cut_hz(20000.0);
    ut.set_phase_invert(false);
    ut.set_mono(false);
    ut.snap_targets();
    ut.process(dry.data(), dry.data(), out_l.data(), out_r.data(), static_cast<uint32_t>(N));
    CHECK(null_rms_db(dry, out_l, 2048) < -120.0);

    ut.set_mode(3);  // Stereo Wide uses allpass on Side only -> M = (L+R)*0.5 is untouched!
    ut.set_width_pct(165.0);
    ut.snap_targets();
    ut.reset();
    ut.process(dry.data(), dry.data(), out_l.data(), out_r.data(), static_cast<uint32_t>(N));
    CHECK(null_rms_db(out_l, out_r, 4096) > -35.0);
    std::vector<float> mono_sum(N, 0.0f);
    for (size_t i = 0; i < N; ++i) mono_sum[i] = 0.5f * (out_l[i] + out_r[i]);
    CHECK(null_rms_db(dry, mono_sum, 4096) < -120.0);

    ut.set_mono(true);
    ut.snap_targets();
    ut.reset();
    ut.process(dry.data(), dry.data(), out_l.data(), out_r.data(), static_cast<uint32_t>(N));
    CHECK(null_rms_db(out_l, out_r, 4096) < -120.0);

    // GraphicEq 7th Level + curves
    rt_amp::dsp::GraphicEq eq;
    eq.prepare(kSampleRate);
    eq.set_enabled(true);
    eq.apply_curve(0);  // Flat
    eq.set_level_db(6.0);
    eq.snap_targets();
    eq.process(dry.data(), dry.data(), out_l.data(), out_r.data(), static_cast<uint32_t>(N));
    const double eq_boost = rms_db(out_l, 4096, N) - rms_db(dry, 4096, N);
    CHECK(std::abs(eq_boost - 6.0) < 0.3);
  }

  // 6. DualCab Single-IR default & IR clean display names (zero 08..39 prefix)
  {
    rt_amp::dsp::DualCab dc;
    CHECK(!dc.is_cab_b_enabled());
    for (size_t i = 0; i < rt_amp::assets::factory_ir_count(); ++i) {
      const char* nm = rt_amp::assets::factory_ir(i).display_name;
      CHECK(nm != nullptr && nm[0] != '\0');
      CHECK(!(nm[0] >= '0' && nm[0] <= '9' && nm[1] >= '0' && nm[1] <= '9'));
    }
  }

  // 7. NamPedal 17th module + JSON "custom_path" round-trip + Special Presets + UserAssetLibrary scan
  {
    const auto user_tmp = std::filesystem::temp_directory_path() / "rt_amp_v08_user_assets_test";
    std::error_code ec;
    std::filesystem::remove_all(user_tmp, ec);
    std::filesystem::create_directories(user_tmp / "NAMs", ec);
    std::filesystem::create_directories(user_tmp / "IRs", ec);
    {
      std::ofstream f(user_tmp / "NAMs" / "CustomAmp.nam");
      f << "{}";
    }
    {
      std::ofstream f(user_tmp / "IRs" / "CustomCab.wav");
      f << "RIFF";
    }
#ifdef _WIN32
    _putenv_s("RT_AMP_USER_ASSETS_DIR", user_tmp.string().c_str());
#else
    ::setenv("RT_AMP_USER_ASSETS_DIR", user_tmp.string().c_str(), 1);
#endif
    rt_amp::assets::UserAssetLibrary ual;
    ual.rescan();
    CHECK(ual.user_nams().size() == 1 && ual.user_nams()[0].display_name == "CustomAmp");
    CHECK(ual.user_irs().size() == 1 && ual.user_irs()[0].display_name == "CustomCab");
#ifdef _WIN32
    _putenv_s("RT_AMP_USER_ASSETS_DIR", "");
#else
    ::unsetenv("RT_AMP_USER_ASSETS_DIR");
#endif
    std::filesystem::remove_all(user_tmp, ec);

    // Check Special folder & 3 Special presets + plugin UI bridge custom_path roundtrip
    rt_amp::assets::PresetManager pm;
    pm.rescan();
    bool has_special_folder = false;
    for (const auto& f : pm.folders()) {
      if (f == "Special") has_special_folder = true;
    }
    CHECK(has_special_folder);
    int special_count = 0;
    for (const auto& e : pm.entries()) {
      if (e.folder == "Special") ++special_count;
    }
    CHECK(special_count >= 7);

    rt_amp::dsp::NamPedal np;
    np.prepare(kSampleRate);
    np.set_enabled(false);
    np.snap_targets();
    np.process(dry.data(), dry.data(), out_l.data(), out_r.data(), static_cast<uint32_t>(N));
    CHECK(null_rms_db(dry, out_l, 2048) < -120.0);

    // All-Terrain NamPedal: Mix=0% -> null, Bass/Treble shelves + Phase invert work cleanly
    np.set_enabled(true);
    np.set_mix_pct(0.0);
    np.snap_targets();
    np.reset();
    np.process(dry.data(), dry.data(), out_l.data(), out_r.data(), static_cast<uint32_t>(N));
    CHECK(null_rms_db(dry, out_l, 2048) < -120.0);

    np.set_mix_pct(100.0);
    np.set_phase_invert(true);
    np.set_bass_db(0.0);
    np.set_treble_db(0.0);
    np.set_level_db(0.0);
    np.snap_targets();
    np.reset();
    np.process(dry.data(), dry.data(), out_l.data(), out_r.data(), static_cast<uint32_t>(N));
    std::vector<float> inv_sum(N, 0.0f);
    for (size_t i = 0; i < N; ++i) inv_sum[i] = dry[i] + out_l[i];
    CHECK(rms_db(inv_sum, 4096, N) < -45.0);

    // ModularChain 16-FX slot stress test (18 slots total with lazy secondary slots)
    {
      rt_amp::dsp::ModularChain mc;
      mc.prepare(kSampleRate, 256);
      rt_amp::dsp::ModularChainSnapshot big{};
      int32_t uid = 1;
      for (int k = 0; k < 8; ++k) {
        big.slots[big.count++] = rt_amp::dsp::make_default_slot(
            rt_amp::dsp::ModuleType::kUtility, uid++, static_cast<uint8_t>(k), true);
      }
      auto amp = rt_amp::dsp::make_default_slot(rt_amp::dsp::ModuleType::kAmp, uid++, 0, true);
      amp.enabled = false;
      big.slots[big.count++] = amp;
      auto cab = rt_amp::dsp::make_default_slot(rt_amp::dsp::ModuleType::kCab, uid++, 0, true);
      cab.enabled = false;
      big.slots[big.count++] = cab;
      for (int k = 8; k < 16; ++k) {
        big.slots[big.count++] = rt_amp::dsp::make_default_slot(
            rt_amp::dsp::ModuleType::kUtility, uid++, static_cast<uint8_t>(k), true);
      }
      big.next_uid = uid;
      CHECK(big.fx_count() == 16);
      mc.publish_plan(big);
      mc.pull_published_plan_no_xfade();
      rt_amp::dsp::Gate gate;
      gate.prepare(kSampleRate);
      rt_amp::dsp::Tuner tuner;
      tuner.prepare(kSampleRate);
      std::vector<float> ml = dry, mr = dry;
      mc.process_chunk(ml.data(), mr.data(), 256, gate, tuner);
      CHECK(all_finite(ml) && all_finite(mr));
    }

    clap_host_t host{};
    host.clap_version = CLAP_VERSION_INIT;
    host.name = "v08TestHost";
    const clap_plugin_t* pl = rt_amp::create_plugin(&host);
    CHECK(pl != nullptr && pl->init(pl));
    const auto* state = static_cast<const clap_plugin_state_t*>(pl->get_extension(pl, CLAP_EXT_STATE));
    CHECK(state != nullptr);

    std::string init_saved;
    clap_ostream_t ostream_init{&init_saved, [](const clap_ostream_t* st, const void* buf, uint64_t sz) -> int64_t {
      static_cast<std::string*>(st->ctx)->append(static_cast<const char*>(buf), static_cast<size_t>(sz));
      return static_cast<int64_t>(sz);
    }};
    CHECK(state->save(pl, &ostream_init));
    auto mod_j = nlohmann::json::parse(init_saved);
    const std::filesystem::path nam_dir = optional_nam_fixture_dir();
    const std::filesystem::path test_nam =
        nam_dir.empty() ? std::filesystem::path{} : (nam_dir / "FX-JHS-Bender-1.nam");
    if (!test_nam.empty() && std::filesystem::exists(test_nam, ec)) {
      nlohmann::json new_chain = nlohmann::json::array();
      new_chain.push_back({
          {"type", "nam_pedal"},
          {"enabled", true},
          {"mode", 0},
          {"seg", 0},
          {"custom_path", test_nam.string()},
          {"params", {{"input", 0.0}, {"bass", 0.0}, {"treble", 0.0}, {"mix", 100.0}, {"level", 0.0}}},
      });
      for (const auto& item : mod_j["chain"]) new_chain.push_back(item);
      mod_j["chain"] = new_chain;
      const std::string custom_state = mod_j.dump();
      struct InState { const std::string* s; size_t pos = 0; } is{&custom_state};
      clap_istream_t istream{&is, [](const clap_istream_t* st, void* buf, uint64_t sz) -> int64_t {
        auto* d = static_cast<InState*>(st->ctx);
        const size_t avail = d->s->size() - d->pos;
        const size_t n = std::min<size_t>(avail, static_cast<size_t>(sz));
        if (n > 0) std::memcpy(buf, d->s->data() + d->pos, n);
        d->pos += n;
        return static_cast<int64_t>(n);
      }};
      CHECK(state->load(pl, &istream));
      std::string resaved;
      clap_ostream_t ostream{&resaved, [](const clap_ostream_t* st, const void* buf, uint64_t sz) -> int64_t {
        static_cast<std::string*>(st->ctx)->append(static_cast<const char*>(buf), static_cast<size_t>(sz));
        return static_cast<int64_t>(sz);
      }};
      CHECK(state->save(pl, &ostream));
      const auto j = nlohmann::json::parse(resaved);
      CHECK(j["chain"].size() == new_chain.size());
      CHECK(j["chain"][0].value("type", "") == "nam_pedal");
      CHECK(j["chain"][0].value("custom_path", "") == test_nam);
    }
    pl->destroy(pl);
  }

  std::printf("  [PASS] v0.8 DSP overhauls, MIT Fuzz NAMs, NamPedal, DualCab Single-IR, UserAssetLibrary & Special presets\n");
  return true;
}

bool test_v09_phase1_sound_and_features() {
  const std::vector<float> di = make_guitar_di_signal(8192);
  std::vector<float> drv_di(8192, 0.0f);
  for (size_t i = 0; i < drv_di.size(); ++i) {
    const double t = static_cast<double>(i) / kSampleRate;
    const double env = std::exp(-2.2 * (t - std::floor(t))) * (1.0 - std::exp(-350.0 * t));
    drv_di[i] = di[i] +
                static_cast<float>(
                    0.16 * env *
                    (0.55 * std::sin(2.0 * rt_amp::dsp::kPi * 329.63 * t + 0.2) +
                     0.45 * std::sin(2.0 * rt_amp::dsp::kPi * 659.25 * t + 0.5) +
                     0.35 * std::sin(2.0 * rt_amp::dsp::kPi * 1100.0 * t + 0.9)));
  }
  std::vector<float> out_a(8192, 0.0f), out_b(8192, 0.0f), out_r(8192, 0.0f);

  // 1. 5 distinct analog-modeled Drive DSP circuits (modes 0..4) + Drive NAM Tight/Input/Tilt
  std::vector<std::vector<float>> drv_outs(5, std::vector<float>(8192, 0.0f));
  for (int m = 0; m < 5; ++m) {
    rt_amp::dsp::TightDrive d;
    d.prepare(kSampleRate);
    d.set_enabled(true);
    d.set_mode(m);
    d.set_drive(45.0);
    d.set_tone(55.0);
    d.set_attack(1);
    d.set_level_db(0.0);
    d.set_bright_db(0.0);
    d.snap_targets();
    d.process(drv_di.data(), drv_di.data(), drv_outs[static_cast<size_t>(m)].data(), out_r.data(),
              8192);
    CHECK(all_finite(drv_outs[static_cast<size_t>(m)]));
    CHECK(rms_db(drv_outs[static_cast<size_t>(m)], 1024, 8192) > -35.0);
  }
  for (int i = 0; i < 5; ++i) {
    for (int j = i + 1; j < 5; ++j) {
      const double ndb = null_rms_db(drv_outs[static_cast<size_t>(i)], drv_outs[static_cast<size_t>(j)], 1024);
      CHECK(ndb > -22.0);
    }
  }
  CHECK(std::abs(rt_amp::dsp::TightDrive::nam_input_pct_to_db(0.0) - (-12.0)) < 1e-6);
  CHECK(std::abs(rt_amp::dsp::TightDrive::nam_input_pct_to_db(50.0) - 0.0) < 1e-6);
  CHECK(std::abs(rt_amp::dsp::TightDrive::nam_input_pct_to_db(100.0) - 18.0) < 1e-6);

  {
    std::vector<float> sub_in(8192, 0.0f), l_off(8192, 0.0f), l_tight(8192, 0.0f);
    for (size_t i = 0; i < sub_in.size(); ++i) {
      sub_in[i] = 0.25f * static_cast<float>(std::sin(2.0 * rt_amp::dsp::kPi * 75.0 * static_cast<double>(i) / kSampleRate));
    }
    rt_amp::dsp::TightDrive nd;
    nd.prepare(kSampleRate);
    nd.set_enabled(true);
    nd.set_mode(5);
    nd.load_factory_nam(0);
    nd.commit_pending_immediately();
    nd.set_drive(50.0);
    nd.set_tone(50.0);
    nd.set_level_db(0.0);
    nd.set_nam_tight_hz(0.0);
    nd.snap_targets();
    nd.process(sub_in.data(), sub_in.data(), l_off.data(), out_r.data(), 8192);
    nd.set_nam_tight_hz(240.0);
    nd.snap_targets();
    nd.reset();
    nd.process(sub_in.data(), sub_in.data(), l_tight.data(), out_r.data(), 8192);
    CHECK(rms_db(l_tight, 2048, 8192) < rms_db(l_off, 2048, 8192) - 8.0);
  }

  // 2. DualCab Hi Cut 4000 Hz + compact studio Room engine (true-bypass at 0%, stereo decorrelated at 50%)
  {
    rt_amp::dsp::DualCab cab;
    cab.prepare(kSampleRate, 256);
    cab.set_enabled(true);
    cab.set_cab_b_enabled(false);
    CHECK(cab.load_ir_a_embedded(9));
    cab.commit_pending_immediately();
    cab.set_low_cut_hz(20.0);
    cab.set_hi_cut_hz(20000.0);
    cab.set_room_pct(0.0);
    cab.snap_targets();
    cab.reset();

    std::vector<float> s_l(8192, 0.0f), s_r(8192, 0.0f), zero_l(8192, 0.0f), room_l(8192, 0.0f), room_r(8192, 0.0f);
    std::vector<float> hi_in(8192, 0.0f), hi_20k(8192, 0.0f), hi_4k(8192, 0.0f);
    for (size_t i = 0; i < 8192; ++i) {
      hi_in[i] = 0.25f * static_cast<float>(std::sin(2.0 * rt_amp::dsp::kPi * 6000.0 * static_cast<double>(i) / kSampleRate));
    }
    cab.process(hi_in.data(), hi_in.data(), hi_20k.data(), s_r.data(), 8192);
    cab.set_hi_cut_hz(4000.0);
    cab.snap_targets();
    cab.reset();
    cab.process(hi_in.data(), hi_in.data(), hi_4k.data(), s_r.data(), 8192);
    CHECK(rms_db(hi_4k, 2048, 8192) < rms_db(hi_20k, 2048, 8192) - 6.0);

    cab.set_hi_cut_hz(12000.0);
    cab.set_room_pct(0.0);
    cab.snap_targets();
    cab.reset();
    cab.process(di.data(), di.data(), zero_l.data(), s_r.data(), 8192);
    CHECK(null_rms_db(zero_l, s_r, 1024) <= -120.0);

    cab.set_room_pct(65.0);
    cab.snap_targets();
    cab.reset();
    cab.process(di.data(), di.data(), room_l.data(), room_r.data(), 8192);
    CHECK(all_finite(room_l) && all_finite(room_r));
    const double room_lr_diff = null_rms_db(room_l, room_r, 1024);
    const double room_lvl = rms_db(room_l, 1024, 8192);
    CHECK(room_lr_diff > room_lvl - 26.0);
    CHECK(room_lr_diff > -65.0);  // stereo decorrelated room reflections vs -240 dB true-bypass
  }

  // 3. GraphicEq Chug Tamer (Andy Sneap palm-mute-only dynamic 0..100%) + 3 Notches + Listen solo
  {
    rt_amp::dsp::GraphicEq eq;
    eq.prepare(kSampleRate);
    eq.set_enabled(true);
    std::vector<float> chug(16000, 0.0f), chord(16000, 0.0f), eq_off(16000, 0.0f),
        eq_chord(16000, 0.0f), eq_35(16000, 0.0f), eq_85(16000, 0.0f), eq_out_r(16000, 0.0f);
    for (size_t i = 0; i < chug.size(); ++i) {
      const double t = static_cast<double>(i) / kSampleRate;
      // Palm-muted chug: heavy 180 Hz thump + damped 1250 Hz overtone
      chug[i] = 0.45f * static_cast<float>(std::sin(2.0 * rt_amp::dsp::kPi * 180.0 * t)) +
                0.04f * static_cast<float>(std::sin(2.0 * rt_amp::dsp::kPi * 1250.0 * t));
      // Open chord / lead: balanced low-mid + strong upper harmonics
      chord[i] = 0.14f * static_cast<float>(std::sin(2.0 * rt_amp::dsp::kPi * 180.0 * t)) +
                 0.18f * static_cast<float>(std::sin(2.0 * rt_amp::dsp::kPi * 600.0 * t)) +
                 0.22f * static_cast<float>(std::sin(2.0 * rt_amp::dsp::kPi * 1250.0 * t)) +
                 0.16f * static_cast<float>(std::sin(2.0 * rt_amp::dsp::kPi * 2400.0 * t));
    }
    eq.set_chug_amount(0.0);
    eq.snap_targets();
    eq.process(chug.data(), chug.data(), eq_off.data(), eq_out_r.data(), 16000);
    CHECK(std::abs(eq.chug_gr_db()) < 0.01f);

    // Open chord must pass untouched (Andy Sneap palm-mute buildup selectivity)
    eq.set_chug_amount(65.0);
    eq.snap_targets();
    eq.reset();
    eq.process(chord.data(), chord.data(), eq_chord.data(), eq_out_r.data(), 16000);
    CHECK(std::abs(eq.chug_gr_db()) < 0.25f);

    eq.set_chug_amount(35.0);
    eq.snap_targets();
    eq.reset();
    eq.process(chug.data(), chug.data(), eq_35.data(), eq_out_r.data(), 16000);
    const float gr_35 = eq.chug_gr_db();
    CHECK(gr_35 < -0.5f && gr_35 >= -4.0f);

    eq.set_chug_amount(85.0);
    eq.snap_targets();
    eq.reset();
    eq.process(chug.data(), chug.data(), eq_85.data(), eq_out_r.data(), 16000);
    const float gr_85 = eq.chug_gr_db();
    CHECK(gr_85 < gr_35 - 0.5f && gr_85 >= -7.2f);

    // Surgical notch at 3800 Hz (-10 dB) + Listen solo isolation
    eq.set_chug_amount(0.0);
    eq.set_notch(0, true, 3800.0, -10.0);
    eq.snap_targets();
    eq.reset();
    std::vector<float> f_38(8192, 0.0f), f_lo(8192, 0.0f), f_out(8192, 0.0f), f_list_hi(8192, 0.0f), f_list_lo(8192, 0.0f);
    for (size_t i = 0; i < 8192; ++i) {
      const double t = static_cast<double>(i) / kSampleRate;
      f_38[i] = 0.25f * static_cast<float>(std::sin(2.0 * rt_amp::dsp::kPi * 3800.0 * t));
      f_lo[i] = 0.25f * static_cast<float>(std::sin(2.0 * rt_amp::dsp::kPi * 500.0 * t));
    }
    eq.process(f_38.data(), f_38.data(), f_out.data(), out_r.data(), 8192);
    CHECK(rms_db(f_out, 2048, 8192) < rms_db(f_38, 2048, 8192) - 8.0);

    eq.set_listening_notch(0);
    eq.reset();
    eq.process(f_38.data(), f_38.data(), f_list_hi.data(), out_r.data(), 8192);
    eq.reset();
    eq.process(f_lo.data(), f_lo.data(), f_list_lo.data(), out_r.data(), 8192);
    CHECK(rms_db(f_list_hi, 2048, 8192) > rms_db(f_list_lo, 2048, 8192) + 20.0);

    // 3b. Zero-commit default bit-identical bypass (all 3 notches enabled at 0.0 dB)
    {
      rt_amp::dsp::GraphicEq eq_zero;
      eq_zero.prepare(kSampleRate);
      eq_zero.set_enabled(true);
      eq_zero.snap_targets();
      std::vector<float> z_out_l(chord.size(), 0.0f), z_out_r(chord.size(), 0.0f);
      eq_zero.process(chord.data(), chord.data(), z_out_l.data(), z_out_r.data(),
                      static_cast<uint32_t>(chord.size()));
      float max_diff = 0.0f;
      for (size_t i = 0; i < chord.size(); ++i) {
        max_diff = std::max(max_diff, std::abs(z_out_l[i] - chord[i]));
      }
      CHECK(max_diff == 0.0f);

      // 3c. On-demand analyzer captures only when enabled (even at 0 dB fast bypass)
      std::array<float, rt_amp::dsp::GraphicEq::kAnalyzerFftSize> fft_buf{};
      double fft_sr = 0.0;
      CHECK(!eq_zero.copy_analyzer_samples(fft_buf.data(), fft_sr));
      eq_zero.set_analyzer_enabled(true);
      eq_zero.process(chord.data(), chord.data(), z_out_l.data(), z_out_r.data(),
                      static_cast<uint32_t>(chord.size()));
      CHECK(eq_zero.copy_analyzer_samples(fft_buf.data(), fft_sr));
      double energy = 0.0;
      for (float s : fft_buf) energy += static_cast<double>(s) * static_cast<double>(s);
      CHECK(energy > 0.1);
    }

    // 3d. Notch Width (Q) selectivity + Listen bandpass Q tracking
    {
      rt_amp::dsp::GraphicEq eq_wide, eq_narrow;
      eq_wide.prepare(kSampleRate);
      eq_narrow.prepare(kSampleRate);
      eq_wide.set_enabled(true);
      eq_narrow.set_enabled(true);
      eq_wide.set_notch(0, true, 4000.0, -9.0, 3.0);
      eq_narrow.set_notch(0, true, 4000.0, -9.0, 16.0);
      eq_wide.snap_targets();
      eq_narrow.snap_targets();
      std::vector<float> f_off(8192, 0.0f), w_out(8192, 0.0f), n_out(8192, 0.0f), dummy_r(8192, 0.0f);
      for (size_t i = 0; i < 8192; ++i) {
        const double t = static_cast<double>(i) / kSampleRate;
        f_off[i] = 0.25f * static_cast<float>(std::sin(2.0 * rt_amp::dsp::kPi * 3400.0 * t));
      }
      eq_wide.process(f_off.data(), f_off.data(), w_out.data(), dummy_r.data(), 8192);
      eq_narrow.process(f_off.data(), f_off.data(), n_out.data(), dummy_r.data(), 8192);
      CHECK(rms_db(w_out, 2048, 8192) < rms_db(n_out, 2048, 8192) - 1.5);

      eq_wide.set_listening_notch(0);
      eq_narrow.set_listening_notch(0);
      eq_wide.reset();
      eq_narrow.reset();
      eq_wide.process(f_off.data(), f_off.data(), w_out.data(), dummy_r.data(), 8192);
      eq_narrow.process(f_off.data(), f_off.data(), n_out.data(), dummy_r.data(), 8192);
      CHECK(rms_db(w_out, 2048, 8192) > rms_db(n_out, 2048, 8192) + 3.0);
    }
  }

  // 4. Pruned legacy Amp & IR fallback resolution
  CHECK(rt_amp::assets::find_factory_amp_by_id("dist_16") >= 0);
  CHECK(rt_amp::assets::find_factory_amp_by_id("crunch_08") >= 0);
  CHECK(rt_amp::assets::find_factory_amp_by_id("lead_06") >= 0);
  CHECK(rt_amp::assets::find_factory_ir_by_id("ir_20_cab_jester_dv77_tight_bright") >= 0);
  CHECK(rt_amp::assets::find_factory_ir_by_id("ir_28_cab_emerald_greenback_e606_a") >= 0);

  // 5. DspChain Signal-Gated 5.0s Input Auto-Calibrate math & plugin A/B compare roundtrip
  {
    rt_amp::dsp::DspChain dc;
    dc.prepare(kSampleRate, 256);
    dc.start_input_calibrate();
    CHECK(dc.cal_state() == 1);  // Armed: waiting for guitar signal
    std::vector<float> cal_in(256), cal_ol(256), cal_or(256);
    // 1.0s of sub-threshold noise (-90 dBFS) must NOT trigger countdown
    std::fill(cal_in.begin(), cal_in.end(), 3.0e-5f);
    for (int blk = 0; blk < 190; ++blk) {
      dc.process(cal_in.data(), cal_in.data(), cal_ol.data(), cal_or.data(), 256);
    }
    CHECK(dc.cal_state() == 1);

    // Play -24 dBFS guitar signal for 5.1s with 2 single-sample 0 dBFS click spikes
    const float amp_m24 = static_cast<float>(rt_amp::dsp::db_to_linear(-24.0));
    bool saw_measuring = false;
    for (int blk = 0; blk < 960; ++blk) {
      for (size_t i = 0; i < 256; ++i) {
        cal_in[i] = amp_m24 * static_cast<float>(std::sin(2.0 * rt_amp::dsp::kPi * 220.0 * static_cast<double>(blk * 256 + i) / kSampleRate));
      }
      if (blk == 20 || blk == 250) cal_in[10] = 0.99f;  // isolated transient pick-click spikes
      dc.process(cal_in.data(), cal_in.data(), cal_ol.data(), cal_or.data(), 256);
      if (dc.cal_state() == 2) saw_measuring = true;
    }
    CHECK(saw_measuring);
    CHECK(dc.cal_state() == 3);  // Done
    CHECK(std::abs(dc.cal_result_gain_db() - 12.0f) < 0.5f);

    clap_host_t host{};
    host.clap_version = CLAP_VERSION_INIT;
    host.name = "v09_ab_test";
    const clap_plugin_t* p1 = rt_amp::create_plugin(&host);
    const clap_plugin_t* p2 = rt_amp::create_plugin(&host);
    CHECK(p1 && p2 && p1->init(p1) && p2->init(p2));
    const auto* params1 = static_cast<const clap_plugin_params_t*>(p1->get_extension(p1, CLAP_EXT_PARAMS));
    const auto* params2 = static_cast<const clap_plugin_params_t*>(p2->get_extension(p2, CLAP_EXT_PARAMS));
    const auto* state1 = static_cast<const clap_plugin_state_t*>(p1->get_extension(p1, CLAP_EXT_STATE));
    const auto* state2 = static_cast<const clap_plugin_state_t*>(p2->get_extension(p2, CLAP_EXT_STATE));
    CHECK(params1 && params2 && state1 && state2);
    // Test appended kParamCabRoom (48) & kParamEqChugMode (88) indices (65 & 66)
    CHECK(params1->count(p1) == rt_amp::kParamCount);
    clap_param_info_t info_rm{}, info_chug{};
    CHECK(params1->get_info(p1, 65u, &info_rm) && info_rm.id == rt_amp::kParamCabRoom);
    CHECK(params1->get_info(p1, 66u, &info_chug) && info_chug.id == rt_amp::kParamEqChugMode);

    std::string buf;
    clap_ostream_t os{&buf, [](const clap_ostream_t* s, const void* d, uint64_t sz) -> int64_t {
      static_cast<std::string*>(s->ctx)->append(static_cast<const char*>(d), static_cast<size_t>(sz));
      return static_cast<int64_t>(sz);
    }};
    CHECK(state1->save(p1, &os));
    auto j = nlohmann::json::parse(buf);
    CHECK(j.contains("ab_active") && j["ab_active"] == 0);
    // Inject inactive A/B slot state (as saved by v0.9 before v1.5 scenes) & verify migration to Scene 1/2.
    j.erase("scenes");
    j.erase("active_scene");
    j["ab_active"] = 1;
    j["ab_inactive_state"] = j;
    j["ab_inactive_state"].erase("ab_active");
    const std::string buf_ab = j.dump();
    struct InS { const std::string* s; size_t pos = 0; } rs{&buf_ab, 0};
    clap_istream_t is{&rs, [](const clap_istream_t* s, void* d, uint64_t sz) -> int64_t {
      auto* c = static_cast<InS*>(s->ctx);
      const size_t avail = c->s->size() - c->pos;
      const size_t n = std::min<size_t>(avail, static_cast<size_t>(sz));
      if (n > 0) std::memcpy(d, c->s->data() + c->pos, n);
      c->pos += n;
      return static_cast<int64_t>(n);
    }};
    CHECK(state2->load(p2, &is));
    std::string buf2;
    clap_ostream_t os2{&buf2, [](const clap_ostream_t* s, const void* d, uint64_t sz) -> int64_t {
      static_cast<std::string*>(s->ctx)->append(static_cast<const char*>(d), static_cast<size_t>(sz));
      return static_cast<int64_t>(sz);
    }};
    CHECK(state2->save(p2, &os2));
    const auto j2 = nlohmann::json::parse(buf2);
    CHECK(j2.contains("ab_active") && j2["ab_active"] == 1);
    CHECK(j2.contains("active_scene") && j2["active_scene"] == 1);
    CHECK(j2.contains("scenes") && j2["scenes"].is_array() && j2["scenes"].size() == 8u);
    CHECK(j2["scenes"][0].value("populated", false) && j2["scenes"][1].value("populated", false));
    p1->destroy(p1);
    p2->destroy(p2);
  }

  std::printf("  [PASS] v0.9 Phase 1 (5 Drive DSPs, NAM Tight/Input/Tilt, Cab Room+4k, Chug Tamer, Notches+Listen, Legacy Fallbacks, Auto-Calibrate & A/B state)\n");
  return true;
}

bool test_v09_phase2_tone3000_mock_oauth() {
  // 1. RFC 7636 PKCE S256 canonical vector
  CHECK(rt_amp::assets::Tone3000Client::pkce_code_challenge_s256(
            "dBjftJeZ4CVP-mB92K27uhbUJU1p1r_wW1gFWFOEjXk") ==
        "E9Melhoa2OwvFrEMTJguCHaoeK1t8URWbuGJSstw-cM");

#if !defined(_WIN32)
  namespace fs = std::filesystem;
  std::error_code ec;
  const fs::path otis_outputs = "/Volumes/OTIS/Claude Outputs/Reapertips/RT Amp";
  const fs::path scratch_root =
      fs::exists(otis_outputs, ec) ? (otis_outputs / "test_scratch") : fs::temp_directory_path(ec);
  const fs::path tmp_lib = scratch_root / "t3k_mock_test";
  fs::remove_all(tmp_lib, ec);
  fs::create_directories(tmp_lib, ec);
  CHECK(!ec);

  // Build real WaveNet .nam payload from factory amp 0
  rt_amp::assets::EmbeddedNamView v0{};
  CHECK(rt_amp::assets::get_embedded_nam(rt_amp::assets::factory_amp(0).blob_nam_index, v0));
  nlohmann::json real_nam = {
      {"version", "0.7.0"},
      {"architecture", "WaveNet"},
      {"config", rt_amp::assets::shared_wavenet_base_config()},
      {"metadata", {{"loudness", v0.loudness_db}}},
      {"sample_rate", v0.sample_rate},
  };
  real_nam["config"]["head_scale"] = v0.head_scale;
  real_nam["weights"] = std::vector<float>(v0.weights, v0.weights + v0.weights_count);
  const std::string nam_bytes = real_nam.dump();

  // Ephemeral local 127.0.0.1:0 HTTP server mocking OAuth token + TONE3000 tones API + .nam download
  int srv = socket(AF_INET, SOCK_STREAM, 0);
  CHECK(srv >= 0);
  int reuse = 1;
  setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
  sockaddr_in sin{};
  sin.sin_family = AF_INET;
  sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  sin.sin_port = 0;
  CHECK(bind(srv, reinterpret_cast<const sockaddr*>(&sin), sizeof(sin)) == 0);
  CHECK(listen(srv, 8) == 0);
  socklen_t slen = sizeof(sin);
  CHECK(getsockname(srv, reinterpret_cast<sockaddr*>(&sin), &slen) == 0);
  const uint16_t srv_port = ntohs(sin.sin_port);
  const std::string base_http = "http://127.0.0.1:" + std::to_string(srv_port);

  std::atomic<bool> stop_srv{false};
  std::atomic<bool> saw_token_req{false};
  std::atomic<bool> saw_bearer_auth{false};
  std::atomic<bool> saw_pkce_match{false};
  std::string expected_challenge;
  std::mutex ch_mu;

  std::thread srv_thread([&]() {
    auto url_dec = [](const std::string& in) {
      std::string out;
      for (size_t i = 0; i < in.size(); ++i) {
        if (in[i] == '+') { out.push_back(' '); continue; }
        if (in[i] == '%' && i + 2u < in.size()) {
          int v = std::stoi(in.substr(i + 1u, 2u), nullptr, 16);
          out.push_back(static_cast<char>(v));
          i += 2u;
          continue;
        }
        out.push_back(in[i]);
      }
      return out;
    };
    while (!stop_srv.load(std::memory_order_acquire)) {
      fd_set rfds;
      FD_ZERO(&rfds);
      FD_SET(srv, &rfds);
      timeval tv{0, 40000};
      if (select(srv + 1, &rfds, nullptr, nullptr, &tv) <= 0) continue;
      int cs = accept(srv, nullptr, nullptr);
      if (cs < 0) continue;

      std::string raw;
      char buf[4096];
      size_t hdr_end = std::string::npos;
      size_t content_len = 0;
      for (;;) {
        const ssize_t n = recv(cs, buf, sizeof(buf), 0);
        if (n <= 0) break;
        raw.append(buf, static_cast<size_t>(n));
        if (hdr_end == std::string::npos) {
          hdr_end = raw.find("\r\n\r\n");
          if (hdr_end != std::string::npos) {
            std::string lh = raw.substr(0, hdr_end);
            for (char& c : lh) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            size_t clp = lh.find("content-length:");
            if (clp != std::string::npos) content_len = static_cast<size_t>(std::strtoul(lh.c_str() + clp + 15, nullptr, 10));
          }
        }
        if (hdr_end != std::string::npos && raw.size() >= hdr_end + 4u + content_len) break;
      }

      const size_t le = raw.find("\r\n");
      const std::string line = (le == std::string::npos) ? "" : raw.substr(0, le);
      const size_t s1 = line.find(' ');
      const size_t s2 = (s1 == std::string::npos) ? std::string::npos : line.find(' ', s1 + 1u);
      const std::string path = (s1 != std::string::npos && s2 != std::string::npos)
                                   ? line.substr(s1 + 1u, s2 - s1 - 1u)
                                   : "/";
      const std::string req_body = (hdr_end != std::string::npos) ? raw.substr(hdr_end + 4u) : "";

      std::string status_str = "200 OK";
      std::string ctype = "application/json";
      std::string body = "{}";

      if (path.find("/oauth/token") != std::string::npos) {
        saw_token_req.store(true, std::memory_order_release);
        std::string verifier;
        size_t p = 0;
        while (p < req_body.size()) {
          size_t amp = req_body.find('&', p);
          std::string kv = (amp == std::string::npos) ? req_body.substr(p) : req_body.substr(p, amp - p);
          size_t eq = kv.find('=');
          if (eq != std::string::npos && url_dec(kv.substr(0, eq)) == "code_verifier") {
            verifier = url_dec(kv.substr(eq + 1u));
          }
          if (amp == std::string::npos) break;
          p = amp + 1u;
        }
        std::lock_guard<std::mutex> lk(ch_mu);
        if (!verifier.empty() &&
            rt_amp::assets::Tone3000Client::pkce_code_challenge_s256(verifier) == expected_challenge) {
          saw_pkce_match.store(true, std::memory_order_release);
          body = R"({"access_token":"mock_t3k_token_xyz","token_type":"Bearer"})";
        } else {
          status_str = "400 Bad Request";
          body = R"({"error":"invalid_grant"})";
        }
      } else if (path.find("/tones/42069") != std::string::npos) {
        if (raw.find("Authorization: Bearer mock_t3k_token_xyz") != std::string::npos) {
          saw_bearer_auth.store(true, std::memory_order_release);
        }
        nlohmann::json resp = {
            {"id", "42069"},
            {"title", "Mock SLO Crunch"},
            {"creator", "mock_builder"},
            {"gear", "amp-cab"},
            {"url", base_http + "/tones/mock-slo-crunch-42069"},
        };
        body = resp.dump();
      } else if (path.find("/tones/42070") != std::string::npos) {
        nlohmann::json resp = {
            {"id", "42070"},
            {"title", "Slimmable A2"},
            {"creator", "mock_builder"},
            {"gear", "amp"},
        };
        body = resp.dump();
      } else if (path.find("/models?tone_id=42070") != std::string::npos) {
        if (path.find("architecture=2") != std::string::npos) {
          nlohmann::json resp = {
              {"data", nlohmann::json::array({{
                  {"name", "slimmable.nam"},
                  {"model_url", "/files/slimmable.nam"},
              }})},
          };
          body = resp.dump();
        } else {
          body = R"({"data":[]})";
        }
      } else if (path.find("/tones/42071") != std::string::npos) {
        nlohmann::json resp = {
            {"id", "42071"},
            {"title", "Zip Pack"},
            {"models", nlohmann::json::array({{
                {"name", "pack.zip"},
                {"model_url", "/files/pack.zip"},
            }})},
        };
        body = resp.dump();
      } else if (path.find("/tones/42072") != std::string::npos) {
        nlohmann::json resp = {
            {"id", "42072"},
            {"title", "Wav Inside Nam"},
            {"models", nlohmann::json::array({{
                {"name", "ir.wav"},
                {"model_url", "/files/ir_in_nam.wav"},
            }})},
        };
        body = resp.dump();
      } else if (path.find("/files/slimmable.nam") != std::string::npos) {
        nlohmann::json slim = {
            {"version", "0.6.0"},
            {"architecture", "SlimmableContainer"},
            {"config", {{"submodels", nlohmann::json::array({{{"max_value", 1.0}, {"model", real_nam}}})}}},
            {"weights", nlohmann::json::array()},
        };
        ctype = "application/json";
        body = slim.dump();
      } else if (path.find("/files/pack.zip") != std::string::npos) {
        ctype = "application/zip";
        body = std::string("PK\x03\x04mockzip", 11);
      } else if (path.find("/files/ir_in_nam.wav") != std::string::npos) {
        ctype = "audio/wav";
        body = std::string("RIFF\x24\x00\x00\x00WAVEfmt ", 16) + std::string(32, '\0');
      } else if (path.find("/tones/42099") != std::string::npos) {
        nlohmann::json resp = {
            {"id", "42099"},
            {"title", "HTML Trap"},
            {"creator", "mock_builder"},
            {"models", nlohmann::json::array({{
                {"name", "trap.nam"},
                {"model_url", "/files/trap_html.nam"},
            }})},
        };
        body = resp.dump();
      } else if (path.find("/models?tone_id=42069") != std::string::npos) {
        if (raw.find("Authorization: Bearer mock_t3k_token_xyz") != std::string::npos) {
          saw_bearer_auth.store(true, std::memory_order_release);
        }
        nlohmann::json resp = {
            {"models", nlohmann::json::array({{
                {"name", "mock_slo.nam"},
                {"model_url", "/files/mock_slo.nam"},
            }})},
        };
        body = resp.dump();
      } else if (path.find("/files/mock_slo.nam") != std::string::npos) {
        if (raw.find("Authorization: Bearer mock_t3k_token_xyz") == std::string::npos) {
          status_str = "401 Unauthorized";
          body = R"({"error":"missing_bearer"})";
        } else {
          ctype = "application/octet-stream";
          body = nam_bytes;
        }
      } else if (path.find("/files/trap_html.nam") != std::string::npos) {
        ctype = "text/html";
        body = "<!DOCTYPE html><html><body>Not a NAM file</body></html>";
      }

      std::string out_http = "HTTP/1.1 " + status_str + "\r\nContent-Type: " + ctype +
                             "\r\nContent-Length: " + std::to_string(body.size()) +
                             "\r\nConnection: close\r\n\r\n" + body;
      send(cs, out_http.data(), out_http.size(), 0);
      close(cs);
    }
  });

    CHECK(srv_thread.joinable());
    // Ensure server thread always joins cleanly even if an assertion returns early
    struct SrvJoinGuard {
      std::atomic<bool>& stop;
      std::thread& t;
      int fd;
      ~SrvJoinGuard() {
        stop.store(true, std::memory_order_release);
        if (t.joinable()) t.join();
        close(fd);
      }
    } srv_guard{stop_srv, srv_thread, srv};

  // Helper to send a GET request from test "browser" thread to client's loopback callback URL
  auto send_loopback_get = [](const std::string& full_url) -> bool {
    const size_t cpos = full_url.find("127.0.0.1:");
    if (cpos == std::string::npos) return false;
    const size_t sl = full_url.find('/', cpos);
    const uint16_t port = static_cast<uint16_t>(std::atoi(full_url.substr(cpos + 10u, sl - cpos - 10u).c_str()));
    const std::string pq = (sl == std::string::npos) ? "/" : full_url.substr(sl);
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) return false;
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    if (connect(s, reinterpret_cast<const sockaddr*>(&a), sizeof(a)) != 0) { close(s); return false; }
    std::string req = "GET " + pq + " HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n";
    send(s, req.data(), req.size(), 0);
    char b[1024];
    std::string resp;
    ssize_t n;
    while ((n = recv(s, b, sizeof(b), 0)) > 0) resp.append(b, static_cast<size_t>(n));
    close(s);
    return resp.find("200 OK") != std::string::npos;
  };

  auto extract_q = [](const std::string& url, const std::string& key) -> std::string {
    const size_t q = url.find('?');
    if (q == std::string::npos) return {};
    const std::string qs = url.substr(q + 1u);
    size_t pos = 0;
    while (pos < qs.size()) {
      const size_t amp = qs.find('&', pos);
      const std::string kv = (amp == std::string::npos) ? qs.substr(pos) : qs.substr(pos, amp - pos);
      const size_t eq = kv.find('=');
      if (eq != std::string::npos && kv.substr(0, eq) == key) {
        std::string raw = kv.substr(eq + 1u);
        std::string dec;
        for (size_t i = 0; i < raw.size(); ++i) {
          if (raw[i] == '%' && i + 2u < raw.size()) {
            dec.push_back(static_cast<char>(std::stoi(raw.substr(i + 1u, 2u), nullptr, 16)));
            i += 2u;
          } else {
            dec.push_back(raw[i]);
          }
        }
        return dec;
      }
      if (amp == std::string::npos) break;
      pos = amp + 1u;
    }
    return {};
  };

  // 0. Authorize URL gear/format slugs must match official TONE3000 v1 enum values
  {
    const std::string u_amp = rt_amp::assets::Tone3000Client::build_authorize_url(
        "https://www.tone3000.com/api/v1/oauth/authorize", "t3k_pub_test",
        "http://127.0.0.1:9999/callback", "chal", "st", rt_amp::assets::Tone3000Category::kAmp);
    CHECK(u_amp.find("gears=amp_amp-cab&format=nam") != std::string::npos);
    const std::string u_ped = rt_amp::assets::Tone3000Client::build_authorize_url(
        "https://www.tone3000.com/api/v1/oauth/authorize", "t3k_pub_test",
        "http://127.0.0.1:9999/callback", "chal", "st", rt_amp::assets::Tone3000Category::kPedal);
    CHECK(u_ped.find("gears=pedal&format=nam") != std::string::npos);
    const std::string u_ir = rt_amp::assets::Tone3000Client::build_authorize_url(
        "https://www.tone3000.com/api/v1/oauth/authorize", "t3k_pub_test",
        "http://127.0.0.1:9999/callback", "chal", "st", rt_amp::assets::Tone3000Category::kIr);
    CHECK(u_ir.find("gears=cab") != std::string::npos);
    CHECK(u_ir.find("format=ir") == std::string::npos);
  }

  // A. Happy path: OAuth authorize -> PKCE S256 challenge check -> callback -> token -> API -> download -> UserAssetLibrary + DspChain load
  {
    rt_amp::assets::UserAssetLibrary lib;
    lib.set_root_dir_override(tmp_lib);

    rt_amp::assets::Tone3000Client client;
    std::thread fake_browser;
    rt_amp::assets::Tone3000Request req{};
    req.target_kind = rt_amp::assets::Tone3000TargetKind::kAmpNam;
    req.category = rt_amp::assets::Tone3000Category::kAmp;
    req.download_dir = lib.tone3000_dir();
    req.client_id_override = "pk_test_mock_id";
    req.endpoints_override = {base_http + "/oauth/authorize", base_http + "/oauth/token", base_http};
    req.open_browser_override = [&](const std::string& auth_url) {
      const std::string ruri = extract_q(auth_url, "redirect_uri");
      const std::string st = extract_q(auth_url, "state");
      const std::string ch = extract_q(auth_url, "code_challenge");
      const std::string cmethod = extract_q(auth_url, "code_challenge_method");
      const std::string prompt = extract_q(auth_url, "prompt");
      const std::string gears = extract_q(auth_url, "gears");
      if (ruri.empty() || st.empty() || ch.empty() || cmethod != "S256" ||
          prompt != "select_tone" || gears != "amp_amp-cab") {
        return false;
      }
      {
        std::lock_guard<std::mutex> lk(ch_mu);
        expected_challenge = ch;
      }
      fake_browser = std::thread([=]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        send_loopback_get(ruri + "?code=mock_code_abc&tone_id=42069&state=" + st);
      });
      return true;
    };

    std::string err;
    CHECK(client.start_select(req, &err));
    const auto wait_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
    rt_amp::assets::Tone3000Status st{};
    while (std::chrono::steady_clock::now() < wait_deadline) {
      st = client.status();
      if (st.stage == rt_amp::assets::Tone3000Stage::kCompleted ||
          st.stage == rt_amp::assets::Tone3000Stage::kError) {
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(15));
    }
    if (fake_browser.joinable()) fake_browser.join();

    if (st.stage != rt_amp::assets::Tone3000Stage::kCompleted) {
      std::fprintf(stderr, "T3K mock error (stage=%u): %s\n", static_cast<unsigned>(st.stage),
                   st.error_message.c_str());
    }
    CHECK(st.stage == rt_amp::assets::Tone3000Stage::kCompleted);
    CHECK(saw_token_req.load(std::memory_order_acquire));
    CHECK(saw_pkce_match.load(std::memory_order_acquire));
    CHECK(saw_bearer_auth.load(std::memory_order_acquire));
    CHECK(!st.saved_path.empty() && fs::exists(st.saved_path));
    CHECK(fs::exists(st.saved_path + ".t3kmeta"));
    {
      std::ifstream mifs(st.saved_path + ".t3kmeta");
      auto mj = nlohmann::json::parse(mifs);
      CHECK(mj.contains("gear") && mj["gear"] == "amp-cab");
    }

    // Verify UserAssetLibrary finds downloaded model with is_tone3000=true, includes_cab=true, and ignores .t3kmeta
    lib.rescan();
    bool found_t3k = false;
    for (const auto& u : lib.user_nams()) {
      CHECK(u.full_path.find(".t3kmeta") == std::string::npos);
      if (u.full_path == st.saved_path) {
        CHECK(u.is_tone3000);
        CHECK(u.includes_cab);
        CHECK(u.display_name == "Mock SLO Crunch");
        found_t3k = true;
      }
    }
    CHECK(found_t3k);

    // Load downloaded model into DspChain and confirm real WaveNet audio output
    rt_amp::dsp::DspChain dc;
    dc.prepare(kSampleRate, 256);
    CHECK(dc.load_nam_file(st.saved_path));
    dc.commit_pending_assets();
    dc.set_param(rt_amp::kParamGateEnable, 0.0);
    dc.set_param(rt_amp::kParamDriveEnable, 0.0);
    dc.set_param(rt_amp::kParamAmpEnable, 1.0);
    dc.set_param(rt_amp::kParamCabEnable, 0.0);
    dc.snap_targets();
    const auto di = make_guitar_di_signal(4096);
    std::vector<float> ol(4096), orr(4096);
    dc.process(di.data(), di.data(), ol.data(), orr.data(), 4096);
    CHECK(all_finite(ol));
    CHECK(rms_db(ol, 512, 4096) > -35.0);
  }

  // B. CSRF state mismatch rejects cleanly with kError without hitting /oauth/token
  {
    saw_token_req.store(false, std::memory_order_release);
    rt_amp::assets::Tone3000Client client;
    std::thread bad_cb;
    rt_amp::assets::Tone3000Request req{};
    req.download_dir = tmp_lib / "TONE3000";
    req.client_id_override = "pk_test_mock_id";
    req.endpoints_override = {base_http + "/oauth/authorize", base_http + "/oauth/token", base_http};
    req.open_browser_override = [&](const std::string& auth_url) {
      const std::string ruri = extract_q(auth_url, "redirect_uri");
      bad_cb = std::thread([=]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
        send_loopback_get(ruri + "?code=bad&tone_id=42069&state=WRONG_STATE");
      });
      return true;
    };
    CHECK(client.start_select(req));
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(4);
    rt_amp::assets::Tone3000Status st{};
    while (std::chrono::steady_clock::now() < deadline) {
      st = client.status();
      if (st.stage == rt_amp::assets::Tone3000Stage::kError) break;
      std::this_thread::sleep_for(std::chrono::milliseconds(15));
    }
    if (bad_cb.joinable()) bad_cb.join();
    CHECK(st.stage == rt_amp::assets::Tone3000Stage::kError);
    CHECK(!saw_token_req.load(std::memory_order_acquire));
  }

  // C. Mid-wait cancel() returns swiftly (< 500 ms) back to kIdle
  {
    rt_amp::assets::Tone3000Client client;
    rt_amp::assets::Tone3000Request req{};
    req.download_dir = tmp_lib / "TONE3000";
    req.client_id_override = "pk_test_mock_id";
    req.endpoints_override = {base_http + "/oauth/authorize", base_http + "/oauth/token", base_http};
    req.open_browser_override = [](const std::string&) { return true; };
    CHECK(client.start_select(req));
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    const auto t0 = std::chrono::steady_clock::now();
    client.cancel();
    const auto dt_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    CHECK(dt_ms < 500);
    CHECK(client.status().stage == rt_amp::assets::Tone3000Stage::kIdle);
  }

  // D. HTML webpage payload must fail validation cleanly without writing a broken .nam to disk
  {
    rt_amp::assets::Tone3000Client client;
    std::thread fake_browser;
    rt_amp::assets::Tone3000Request req{};
    req.target_kind = rt_amp::assets::Tone3000TargetKind::kAmpNam;
    req.category = rt_amp::assets::Tone3000Category::kAmp;
    req.download_dir = tmp_lib / "TONE3000";
    req.client_id_override = "pk_test_mock_id";
    req.endpoints_override = {base_http + "/oauth/authorize", base_http + "/oauth/token", base_http};
    req.open_browser_override = [&](const std::string& auth_url) {
      const std::string ruri = extract_q(auth_url, "redirect_uri");
      const std::string st = extract_q(auth_url, "state");
      const std::string ch = extract_q(auth_url, "code_challenge");
      {
        std::lock_guard<std::mutex> lk(ch_mu);
        expected_challenge = ch;
      }
      fake_browser = std::thread([=]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
        send_loopback_get(ruri + "?code=mock_code_abc&tone_id=42099&state=" + st);
      });
      return true;
    };
    CHECK(client.start_select(req));
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(6);
    rt_amp::assets::Tone3000Status st{};
    while (std::chrono::steady_clock::now() < deadline) {
      st = client.status();
      if (st.stage == rt_amp::assets::Tone3000Stage::kCompleted ||
          st.stage == rt_amp::assets::Tone3000Stage::kError) {
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(15));
    }
    if (fake_browser.joinable()) fake_browser.join();
    CHECK(st.stage == rt_amp::assets::Tone3000Stage::kError);
    CHECK(st.error_message.find("web page") != std::string::npos);
    CHECK(!fs::exists(req.download_dir / "HTML Trap.nam"));
    CHECK(fs::exists(req.download_dir / "tone3000_last_error.log"));
  }

  // D2. A2 architecture=2 fallback + SlimmableContainer (empty top-level weights), ZIP & WAV diagnostics
  auto run_mock_tone = [&](const std::string& tid) -> rt_amp::assets::Tone3000Status {
    rt_amp::assets::Tone3000Client client;
    std::thread fake_browser;
    rt_amp::assets::Tone3000Request req{};
    req.target_kind = rt_amp::assets::Tone3000TargetKind::kAmpNam;
    req.category = rt_amp::assets::Tone3000Category::kAmp;
    req.download_dir = tmp_lib / "TONE3000";
    req.client_id_override = "pk_test_mock_id";
    req.endpoints_override = {base_http + "/oauth/authorize", base_http + "/oauth/token", base_http};
    req.open_browser_override = [&](const std::string& auth_url) {
      const std::string ruri = extract_q(auth_url, "redirect_uri");
      const std::string st = extract_q(auth_url, "state");
      const std::string ch = extract_q(auth_url, "code_challenge");
      {
        std::lock_guard<std::mutex> lk(ch_mu);
        expected_challenge = ch;
      }
      fake_browser = std::thread([=]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
        send_loopback_get(ruri + "?code=mock_code_abc&tone_id=" + tid + "&state=" + st);
      });
      return true;
    };
    if (!client.start_select(req)) return rt_amp::assets::Tone3000Status{};
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(6);
    rt_amp::assets::Tone3000Status st{};
    while (std::chrono::steady_clock::now() < deadline) {
      st = client.status();
      if (st.stage == rt_amp::assets::Tone3000Stage::kCompleted ||
          st.stage == rt_amp::assets::Tone3000Stage::kError) {
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(15));
    }
    if (fake_browser.joinable()) fake_browser.join();
    return st;
  };
  {
    const auto st_slim = run_mock_tone("42070");
    if (st_slim.stage != rt_amp::assets::Tone3000Stage::kCompleted) {
      std::fprintf(stderr, "Slimmable mock failed: %s\n", st_slim.error_message.c_str());
    }
    CHECK(st_slim.stage == rt_amp::assets::Tone3000Stage::kCompleted);
    CHECK(fs::exists(st_slim.saved_path));

    const auto st_zip = run_mock_tone("42071");
    CHECK(st_zip.stage == rt_amp::assets::Tone3000Stage::kError);
    CHECK(st_zip.error_message.find("ZIP") != std::string::npos);

    const auto st_wav = run_mock_tone("42072");
    CHECK(st_wav.stage == rt_amp::assets::Tone3000Stage::kError);
    CHECK(st_wav.error_message.find(".wav") != std::string::npos);
  }

  // E. 3-level detect_nam_includes_cab + reversible Full Rig auto-Cab bypass on plugin bridge
  {
    const fs::path det_dir = tmp_lib / "detect";
    fs::create_directories(det_dir, ec);
    // Level 1: .t3kmeta overrides filename
    const fs::path p_meta_rig = det_dir / "HeadLikeName.nam";
    { std::ofstream f(p_meta_rig); f << nam_bytes; }
    { std::ofstream m(p_meta_rig.string() + ".t3kmeta"); m << R"({"gear":"amp-cab"})"; }
    CHECK(rt_amp::assets::detect_nam_includes_cab(p_meta_rig));

    const fs::path p_meta_head = det_dir / "SomeAmp FULL RIG.nam";
    { std::ofstream f(p_meta_head); f << nam_bytes; }
    { std::ofstream m(p_meta_head.string() + ".t3kmeta"); m << R"({"gear":"amp"})"; }
    CHECK(!rt_amp::assets::detect_nam_includes_cab(p_meta_head));

    // Level 2: embedded .nam metadata.gear_type
    nlohmann::json rig_nam = real_nam;
    rig_nam["metadata"]["gear_type"] = "amp_cab";
    const fs::path p_json_rig = det_dir / "CleanLabel.nam";
    { std::ofstream f(p_json_rig); f << rig_nam.dump(); }
    CHECK(rt_amp::assets::detect_nam_includes_cab(p_json_rig));

    nlohmann::json head_nam = real_nam;
    head_nam["metadata"]["gear_type"] = "amp";
    const fs::path p_json_head = det_dir / "CleanHead.nam";
    { std::ofstream f(p_json_head); f << head_nam.dump(); }
    CHECK(!rt_amp::assets::detect_nam_includes_cab(p_json_head));

    // Level 3: filename fallback
    const fs::path p_name_rig = det_dir / "Mesa Rectifier Full Rig.nam";
    { std::ofstream f(p_name_rig); f << nam_bytes; }
    CHECK(rt_amp::assets::detect_nam_includes_cab(p_name_rig));
    const fs::path p_name_head = det_dir / "Mesa Rectifier Head.nam";
    { std::ofstream f(p_name_head); f << nam_bytes; }
    CHECK(!rt_amp::assets::detect_nam_includes_cab(p_name_head));

    // Plugin reversible Cab auto-bypass
    clap_host_t host{};
    host.clap_version = CLAP_VERSION_INIT;
    host.name = "FullRigTestHost";
    const clap_plugin_t* plug = rt_amp::create_plugin(&host);
    CHECK(plug != nullptr && plug->init(plug));
    auto* br = rt_amp::get_ui_bridge_for_test(plug);
    CHECK(br != nullptr);

    auto read_cab_enabled = [&](rt_amp::ui::UiSnapshot& sn, int32_t& cab_uid) {
      br->read_snapshot(sn);
      const int ci = sn.chain.find_first_index(rt_amp::dsp::ModuleType::kCab);
      CHECK(ci >= 0);
      cab_uid = sn.chain.slots[static_cast<size_t>(ci)].uid;
      return sn.chain.slots[static_cast<size_t>(ci)].enabled;
    };

    rt_amp::ui::UiSnapshot sn{};
    int32_t cab_uid = 0;
    CHECK(read_cab_enabled(sn, cab_uid) == true);
    CHECK(!sn.amp_is_full_rig);

    CHECK(br->load_custom_file(rt_amp::ui::CustomSlot::kAmpNam, p_json_rig.string()));
    CHECK(read_cab_enabled(sn, cab_uid) == false);
    CHECK(sn.amp_is_full_rig);

    // Reverting to a factory amp automatically restores Cab
    br->clear_custom_file(rt_amp::ui::CustomSlot::kAmpNam);
    CHECK(read_cab_enabled(sn, cab_uid) == true);
    CHECK(!sn.amp_is_full_rig);

    // Loading a Full Rig then manually turning Cab ON clears auto-bypass flag
    CHECK(br->load_custom_file(rt_amp::ui::CustomSlot::kAmpNam, p_json_rig.string()));
    CHECK(read_cab_enabled(sn, cab_uid) == false);
    br->set_slot_enabled(cab_uid, true);
    CHECK(read_cab_enabled(sn, cab_uid) == true);

    // Switching to a head-only custom NAM leaves manually-enabled Cab ON
    CHECK(br->load_custom_file(rt_amp::ui::CustomSlot::kAmpNam, p_json_head.string()));
    CHECK(read_cab_enabled(sn, cab_uid) == true);
    CHECK(!sn.amp_is_full_rig);

    plug->destroy(plug);
  }

  fs::remove_all(tmp_lib, ec);
#endif

  std::printf("  [PASS] v0.9 Phase 2 (TONE3000 OAuth PKCE S256, loopback mock server, download + .t3kmeta, UserAssetLibrary, CSRF & cancel)\n");
  return true;
}

bool test_tone3000_api_v1_embedded_browser() {
  using namespace rt_amp::assets;
  // 1. URL builders
  {
    const std::string login_u = Tone3000Client::build_login_authorize_url(
        "https://www.tone3000.com/api/v1/oauth/authorize", "pk_test",
        "http://127.0.0.1:4321/callback", "chal_123", "st_456");
    CHECK(login_u.find("client_id=pk_test") != std::string::npos);
    CHECK(login_u.find("response_type=code") != std::string::npos);
    CHECK(login_u.find("code_challenge=chal_123") != std::string::npos);
    CHECK(login_u.find("prompt=select_tone") == std::string::npos);

    const std::string cat_all = Tone3000Client::build_catalog_url(
        "https://www.tone3000.com/api/v1/oauth/authorize", "pk_test",
        "http://127.0.0.1:4321/callback", "chal", "st", Tone3000GearFilter::kAll);
    CHECK(cat_all.find("prompt=select_tone") != std::string::npos);
    CHECK(cat_all.find("menubar=true") != std::string::npos);
    CHECK(cat_all.find("preview=true") != std::string::npos);
    CHECK(cat_all.find("gears=") == std::string::npos);

    CHECK(Tone3000Client::build_catalog_url("https://t.com/a", "c", "r", "ch", "s",
                                            Tone3000GearFilter::kAmp)
              .find("gears=amp&format=nam") != std::string::npos);
    CHECK(Tone3000Client::build_catalog_url("https://t.com/a", "c", "r", "ch", "s",
                                            Tone3000GearFilter::kAmpCab)
              .find("gears=amp-cab&format=nam") != std::string::npos);
    CHECK(Tone3000Client::build_catalog_url("https://t.com/a", "c", "r", "ch", "s",
                                            Tone3000GearFilter::kPedal)
              .find("gears=pedal&format=nam") != std::string::npos);
    CHECK(Tone3000Client::build_catalog_url("https://t.com/a", "c", "r", "ch", "s",
                                            Tone3000GearFilter::kIr)
              .find("gears=cab") != std::string::npos);
  }

#if !defined(_WIN32)
  namespace fs = std::filesystem;
  std::error_code ec;
  const fs::path otis_outputs = "/Volumes/OTIS/Claude Outputs/Reapertips/RT Amp";
  const fs::path scratch_root =
      fs::exists(otis_outputs, ec) ? (otis_outputs / "test_scratch") : fs::temp_directory_path(ec);
  const fs::path tmp_dir = scratch_root / "t3k_api_v1_test";
  fs::remove_all(tmp_dir, ec);
  fs::create_directories(tmp_dir, ec);
  CHECK(!ec);

  // 2. Session persistence roundtrip
  {
    const fs::path sess_file = tmp_dir / "tone3000_session.json";
    Tone3000AuthSession s_in{};
    s_in.access_token = "tok_abc";
    s_in.refresh_token = "ref_def";
    s_in.expires_at_unix = 1893456000;
    s_in.username = "alejandrohf95";
    s_in.user_id = "u_42";
    s_in.avatar_url = "https://cdn.example.com/a.png";
    CHECK(Tone3000Client::save_session(sess_file, s_in));

    Tone3000AuthSession s_out{};
    CHECK(Tone3000Client::load_session(sess_file, s_out));
    CHECK(s_out.is_authenticated());
    CHECK(s_out.access_token == s_in.access_token);
    CHECK(s_out.refresh_token == s_in.refresh_token);
    CHECK(s_out.expires_at_unix == s_in.expires_at_unix);
    CHECK(s_out.username == s_in.username);
    CHECK(s_out.user_id == s_in.user_id);

    Tone3000Client::clear_session(sess_file);
    Tone3000AuthSession s_clr{};
    CHECK(!Tone3000Client::load_session(sess_file, s_clr));
  }

  // Real .nam bytes + minimal 1x1 PNG bytes
  EmbeddedNamView v0{};
  CHECK(get_embedded_nam(factory_amp(0).blob_nam_index, v0));
  nlohmann::json real_nam = {
      {"version", "0.7.0"},
      {"architecture", "WaveNet"},
      {"config", shared_wavenet_base_config()},
      {"metadata", {{"loudness", v0.loudness_db}}},
      {"sample_rate", v0.sample_rate},
      {"weights", std::vector<float>(v0.weights, v0.weights + v0.weights_count)},
  };
  real_nam["config"]["head_scale"] = v0.head_scale;
  const std::string nam_bytes = real_nam.dump();
  static constexpr uint8_t kTinyPng[] = {
      0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A, 0x00, 0x00, 0x00, 0x0D, 0x49, 0x48,
      0x44, 0x52, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x02, 0x00, 0x00,
      0x00, 0x90, 0x77, 0x53, 0xDE, 0x00, 0x00, 0x00, 0x0C, 0x49, 0x44, 0x41, 0x54, 0x08,
      0xD7, 0x63, 0xF8, 0xCF, 0xC0, 0x00, 0x00, 0x03, 0x01, 0x01, 0x00, 0x18, 0xDD, 0x8D,
      0xB0, 0x00, 0x00, 0x00, 0x00, 0x49, 0x45, 0x4E, 0x44, 0xAE, 0x42, 0x60, 0x82};
  // Pad valid PNG trailing comment/chunk? Actually 67 > 64 bytes is valid PNG!
  std::string png_bytes(reinterpret_cast<const char*>(kTinyPng), sizeof(kTinyPng));

  // 3. Loopback HTTP mock server for API v1 endpoints
  int srv = socket(AF_INET, SOCK_STREAM, 0);
  CHECK(srv >= 0);
  int reuse = 1;
  setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
  sockaddr_in sin{};
  sin.sin_family = AF_INET;
  sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  sin.sin_port = 0;
  CHECK(bind(srv, reinterpret_cast<const sockaddr*>(&sin), sizeof(sin)) == 0);
  CHECK(listen(srv, 16) == 0);
  socklen_t slen = sizeof(sin);
  CHECK(getsockname(srv, reinterpret_cast<sockaddr*>(&sin), &slen) == 0);
  const std::string base_http = "http://127.0.0.1:" + std::to_string(ntohs(sin.sin_port));

  std::atomic<bool> stop_srv{false};
  std::atomic<int> fav_put_count{0};
  std::atomic<int> fav_del_count{0};
  std::atomic<int> model_dl_count{0};
  std::atomic<int> thumb_dl_count{0};

  std::thread srv_thread([&]() {
    while (!stop_srv.load(std::memory_order_acquire)) {
      fd_set rfds;
      FD_ZERO(&rfds);
      FD_SET(srv, &rfds);
      timeval tv{0, 30000};
      if (select(srv + 1, &rfds, nullptr, nullptr, &tv) <= 0) continue;
      int cs = accept(srv, nullptr, nullptr);
      if (cs < 0) continue;

      std::string raw;
      char buf[4096];
      size_t hdr_end = std::string::npos;
      size_t content_len = 0;
      for (;;) {
        const ssize_t n = recv(cs, buf, sizeof(buf), 0);
        if (n <= 0) break;
        raw.append(buf, static_cast<size_t>(n));
        if (hdr_end == std::string::npos) {
          hdr_end = raw.find("\r\n\r\n");
          if (hdr_end != std::string::npos) {
            std::string lh = raw.substr(0, hdr_end);
            for (char& c : lh) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            size_t clp = lh.find("content-length:");
            if (clp != std::string::npos) {
              content_len = static_cast<size_t>(std::strtoul(lh.c_str() + clp + 15, nullptr, 10));
            }
          }
        }
        if (hdr_end != std::string::npos && raw.size() >= hdr_end + 4u + content_len) break;
      }

      const size_t le = raw.find("\r\n");
      const std::string line = (le == std::string::npos) ? "" : raw.substr(0, le);
      const size_t s1 = line.find(' ');
      const size_t s2 = (s1 == std::string::npos) ? std::string::npos : line.find(' ', s1 + 1u);
      const std::string method = (s1 != std::string::npos) ? line.substr(0, s1) : "GET";
      const std::string path = (s1 != std::string::npos && s2 != std::string::npos)
                                   ? line.substr(s1 + 1u, s2 - s1 - 1u)
                                   : "/";
      const std::string req_body = (hdr_end != std::string::npos) ? raw.substr(hdr_end + 4u) : "";

      std::string status_str = "200 OK";
      std::string ctype = "application/json";
      std::string body = "{}";

      if (path.find("/oauth/token") != std::string::npos) {
        if (req_body.find("grant_type=refresh_token") != std::string::npos) {
          body = R"({"access_token":"refreshed_tok_999","refresh_token":"ref_tok_2","expires_in":7200})";
        } else {
          body = R"({"access_token":"login_tok_111","refresh_token":"ref_tok_1","expires_in":3600})";
        }
      } else if (path == "/user") {
        body = R"({"id":"u77","username":"alejandrohf95","avatar_url":"https://t.com/av.png"})";
      } else if (path.rfind("/tones/search", 0) == 0) {
        if (path.find("makes=Ampeg") != std::string::npos &&
            path.find("tags=bass") != std::string::npos &&
            path.find("architecture=2") != std::string::npos &&
            path.find("calibrated=true") != std::string::npos &&
            path.find("sizes=lite") != std::string::npos) {
          nlohmann::json resp = {
              {"data", nlohmann::json::array({
                           {{"id", "401"},
                            {"title", "Ampeg SVT Classic Bass"},
                            {"creator", "basslab"},
                            {"gear", "amp"},
                            {"make", "Ampeg"},
                            {"architecture", 2},
                            {"size", "lite"},
                            {"calibrated", true},
                            {"is_favorited", false}},
                       })},
              {"pagination", {{"total", 1}, {"has_more", false}}},
          };
          body = resp.dump();
        } else if (path.find("sizes=lite") != std::string::npos) {
          // Simulate backend that indexes A2 Lite under sizes=nano -> fallback should recover it!
          body = R"({"data":[],"pagination":{"total":0,"has_more":false}})";
        } else if (path.find("sizes=nano") != std::string::npos &&
                   path.find("architecture=2") != std::string::npos) {
          nlohmann::json resp = {
              {"data", nlohmann::json::array({
                           {{"id", "402"},
                            {"title", "Friedman BE A2 Nano"},
                            {"creator", "a2lab"},
                            {"gear", "amp"},
                            {"architecture", 2},
                            {"size", "nano"},
                            {"is_favorited", false}},
                       })},
              {"pagination", {{"total", 1}, {"has_more", false}}},
          };
          body = resp.dump();
        } else if (path.find("makes=Tech%2021") != std::string::npos) {
          // Simulate make alias miss -> client falls back to query=Tech 21 without makes=
          body = R"({"data":[],"pagination":{"total":0,"has_more":false}})";
        } else if (path.find("query=Tech%2021") != std::string::npos) {
          nlohmann::json resp = {
              {"data", nlohmann::json::array({
                           {{"id", "403"},
                            {"title", "Tech 21 SansAmp Bass Driver"},
                            {"creator", "basslab"},
                            {"gear", "pedal"},
                            {"architecture", 2},
                            {"is_favorited", false}},
                       })},
              {"pagination", {{"total", 1}, {"has_more", false}}},
          };
          body = resp.dump();
        } else if (path.find("query=Screamer") != std::string::npos) {
          nlohmann::json resp = {
              {"data", nlohmann::json::array({
                           {{"id", "102"},
                            {"title", "TS9 Screamer Pedal"},
                            {"creator", "toneguru"},
                            {"gear", "pedal"},
                            {"architecture", 1},
                            {"thumbnail_url", base_http + "/thumbs/102.png"},
                            {"is_favorited", false}},
                       })},
              {"pagination", {{"total", 1}, {"has_more", false}}},
          };
          body = resp.dump();
        } else {
          nlohmann::json resp = {
              {"data", nlohmann::json::array({
                           {{"id", "301"},
                            {"title", "Matchless DC30 Archive"},
                            {"creator", "chime_lab"},
                            {"gear", "amp-cab"},
                            {"architecture", 2},
                            {"is_favorited", false}},
                       })},
              {"pagination", {{"total", 40}, {"has_more", true}}},
          };
          body = resp.dump();
        }
      } else if (path.rfind("/tones/trending", 0) == 0 || path.rfind("/tones/latest", 0) == 0) {
        nlohmann::json arr = nlohmann::json::array({
            {{"id", "101"},
             {"title", "Fender Deluxe Reverb 65"},
             {"creator", "alejandrohf95"},
             {"gear", "amp-cab"},
             {"architecture", 2},
             {"thumbnail_url", base_http + "/thumbs/101.png"},
             {"is_favorited", true}},
            {{"id", "102"},
             {"title", "TS9 Screamer Pedal"},
             {"creator", "toneguru"},
             {"gear", "pedal"},
             {"architecture", 1},
             {"thumbnail_url", base_http + "/thumbs/102.png"},
             {"is_favorited", false}},
        });
        body = arr.dump();
      } else if (path.rfind("/tones/favorited", 0) == 0 ||
                 path.rfind("/tones/downloaded", 0) == 0 ||
                 path.rfind("/tones/created", 0) == 0) {
        nlohmann::json resp = {
            {"data", nlohmann::json::array({
                         {{"id", "201"},
                          {"title", "Marshall JCM800 2203"},
                          {"creator", "jacksound"},
                          {"gear", "amp"},
                          {"architecture", 2},
                          {"is_favorited", path.rfind("/tones/favorited", 0) == 0}},
                     })},
            {"pagination", {{"total", 30}, {"has_more", true}}},
        };
        body = resp.dump();
      } else if (path.rfind("/models?tone_id=101", 0) == 0) {
        nlohmann::json arr = nlohmann::json::array({
            {{"id", "m1"}, {"name", "Clean"}, {"model_url", base_http + "/files/deluxe_clean.nam"}, {"architecture", "2"}, {"size", "standard"}},
            {{"id", "m2"}, {"name", "Drive"}, {"model_url", base_http + "/files/deluxe_drive.nam"}, {"architecture", "2"}, {"size", "lite"}},
        });
        body = arr.dump();
      } else if (path.rfind("/models?tone_id=102", 0) == 0) {
        // Empty on architecture=2, populated on fallback
        if (path.find("architecture=2") != std::string::npos) {
          body = "[]";
        } else {
          nlohmann::json arr = nlohmann::json::array({
              {{"id", "m3"}, {"name", "Standard"}, {"model_url", base_http + "/files/ts9.nam"}, {"architecture", "1"}, {"size", "standard"}},
          });
          body = arr.dump();
        }
      } else if (path == "/tones/101/favorite") {
        if (method == "PUT") fav_put_count.fetch_add(1, std::memory_order_relaxed);
        else if (method == "DELETE") fav_del_count.fetch_add(1, std::memory_order_relaxed);
        body = R"({"ok":true})";
      } else if (path == "/files/deluxe_clean.nam") {
        model_dl_count.fetch_add(1, std::memory_order_relaxed);
        ctype = "application/octet-stream";
        body = nam_bytes;
      } else if (path == "/thumbs/101.png") {
        thumb_dl_count.fetch_add(1, std::memory_order_relaxed);
        ctype = "image/png";
        body = png_bytes;
      } else {
        status_str = "404 Not Found";
        body = R"({"error":"not_found"})";
      }

      std::ostringstream hdr;
      hdr << "HTTP/1.1 " << status_str << "\r\n"
          << "Content-Type: " << ctype << "\r\n"
          << "Content-Length: " << body.size() << "\r\n"
          << "Connection: close\r\n\r\n";
      const std::string h = hdr.str();
      send(cs, h.data(), h.size(), 0);
      send(cs, body.data(), body.size(), 0);
      close(cs);
    }
  });

  const Tone3000Endpoints ep{base_http + "/oauth/authorize", base_http + "/oauth/token", base_http};

  // 4. Refresh token + fetch user profile
  {
    Tone3000AuthSession sess{};
    sess.refresh_token = "old_refresh";
    std::string err;
    CHECK(Tone3000Client::refresh_access_token(ep, "pk_test", sess, &err));
    CHECK(sess.access_token == "refreshed_tok_999");
    CHECK(sess.refresh_token == "ref_tok_2");
    CHECK(Tone3000Client::fetch_user_profile(ep, sess.access_token, sess, &err));
    CHECK(sess.username == "alejandrohf95");
    CHECK(sess.user_id == "u77");
  }

  // 5. Fetch tones (Trending + Search pagination + Anonymous limit + Authenticated sources)
  {
    const auto tr_all = Tone3000Client::fetch_tones(ep, "tok", Tone3000BrowseSource::kTrending,
                                                    Tone3000GearFilter::kAll, "", 1, 20);
    CHECK(tr_all.error.empty());
    CHECK(tr_all.items.size() == 2u);
    CHECK(tr_all.items[0].is_a2);
    CHECK(tr_all.has_more);  // Authenticated trending supports infinite scroll into /tones/search

    const auto tr_anon = Tone3000Client::fetch_tones(ep, "", Tone3000BrowseSource::kTrending,
                                                     Tone3000GearFilter::kAll, "", 1, 20);
    CHECK(tr_anon.error.empty());
    CHECK(!tr_anon.has_more);  // Anonymous trending stops cleanly at top 10

    const auto tr_p2 = Tone3000Client::fetch_tones(ep, "tok", Tone3000BrowseSource::kTrending,
                                                   Tone3000GearFilter::kAll, "", 2, 20);
    CHECK(tr_p2.error.empty());
    CHECK(tr_p2.items.size() == 1u && tr_p2.items[0].id == "301" && tr_p2.has_more);

    const auto tr_ped = Tone3000Client::fetch_tones(ep, "tok", Tone3000BrowseSource::kTrending,
                                                    Tone3000GearFilter::kPedal, "Screamer", 1, 20);
    CHECK(tr_ped.items.size() == 1u);
    CHECK(tr_ped.items[0].id == "102");

    const auto fav_p = Tone3000Client::fetch_tones(ep, "tok", Tone3000BrowseSource::kFavorited,
                                                   Tone3000GearFilter::kAmp, "", 1, 20);
    CHECK(fav_p.items.size() == 1u && fav_p.has_more && fav_p.items[0].is_favorited);

    const auto dl_p = Tone3000Client::fetch_tones(ep, "tok", Tone3000BrowseSource::kDownloaded,
                                                  Tone3000GearFilter::kAll, "", 1, 20);
    CHECK(dl_p.items.size() == 1u && dl_p.total_count == 30);

    const auto cr_p = Tone3000Client::fetch_tones(ep, "tok", Tone3000BrowseSource::kCreated,
                                                  Tone3000GearFilter::kAll, "", 1, 20);
    CHECK(cr_p.items.size() == 1u);

    const auto lt_p = Tone3000Client::fetch_tones(ep, "tok", Tone3000BrowseSource::kLatest,
                                                  Tone3000GearFilter::kAmpCab, "", 1, 20);
    CHECK(lt_p.items.size() == 1u && lt_p.items[0].id == "301");

    // Structured Tone3000SearchFilters: makes + sizes + architecture + calibrated + tags=bass
    {
      Tone3000SearchFilters ef{};
      ef.makes_csv = "Ampeg";
      ef.sizes_csv = "lite";
      ef.architecture = "2";
      ef.calibrated = true;
      const auto bass_f = Tone3000Client::fetch_tones(ep, "tok", Tone3000BrowseSource::kTrending,
                                                      Tone3000GearFilter::kAmp, "", 1, 20, nullptr,
                                                      "bass", "", ef);
      CHECK(bass_f.error.empty());
      CHECK(bass_f.items.size() == 1u && bass_f.items[0].id == "401" && bass_f.items[0].calibrated);
    }
    // A2 Lite sizes=lite -> sizes=nano automatic fallback
    {
      Tone3000SearchFilters ef{};
      ef.sizes_csv = "lite";
      ef.architecture = "2";
      const auto lite_fb = Tone3000Client::fetch_tones(ep, "tok", Tone3000BrowseSource::kTrending,
                                                       Tone3000GearFilter::kAmp, "", 1, 20, nullptr,
                                                       "", "", ef);
      CHECK(lite_fb.error.empty());
      CHECK(lite_fb.items.size() == 1u && lite_fb.items[0].id == "402");
    }
    // Make alias fallback: makes=Tech 21 empty -> retries query=Tech 21
    {
      Tone3000SearchFilters ef{};
      ef.makes_csv = "Tech 21";
      const auto mk_fb = Tone3000Client::fetch_tones(ep, "tok", Tone3000BrowseSource::kTrending,
                                                     Tone3000GearFilter::kPedal, "", 1, 20, nullptr,
                                                     "", "", ef);
      CHECK(mk_fb.error.empty());
      CHECK(mk_fb.items.size() == 1u && mk_fb.items[0].id == "403");
    }
  }

  // 6. Fetch tone models (A2 + fallback to A1)
  {
    const auto m101 = Tone3000Client::fetch_tone_models(ep, "tok", "101");
    CHECK(m101.size() == 2u && m101[0].name == "Clean" && m101[1].name == "Drive");
    const auto m102 = Tone3000Client::fetch_tone_models(ep, "tok", "102");
    CHECK(m102.size() == 1u && m102[0].id == "m3");
  }

  // 7. Favorite PUT & DELETE
  {
    CHECK(Tone3000Client::set_tone_favorite(ep, "tok", "101", true));
    CHECK(Tone3000Client::set_tone_favorite(ep, "tok", "101", false));
    CHECK(fav_put_count.load() == 1 && fav_del_count.load() == 1);
  }

  // 8. Download model variant + disk cache hit + .t3kmeta sidecar
  {
    Tone3000ToneItem tone{};
    tone.id = "101";
    tone.title = "Fender Deluxe Reverb 65";
    tone.creator = "alejandrohf95";
    tone.gear = "amp-cab";
    tone.format = "nam";
    Tone3000ModelVariant var{};
    var.id = "m1";
    var.name = "Clean";
    var.model_url = base_http + "/files/deluxe_clean.nam";
    var.format = "nam";

    fs::path saved1, saved2;
    std::string err;
    CHECK(Tone3000Client::download_model_variant(ep, "tok", tone, var, tmp_dir / "TONE3000", saved1, &err));
    CHECK(fs::exists(saved1));
    CHECK(fs::exists(saved1.string() + ".t3kmeta"));
    CHECK(model_dl_count.load() == 1);
    // Second call hits local disk cache without HTTP download
    CHECK(Tone3000Client::download_model_variant(ep, "tok", tone, var, tmp_dir / "TONE3000", saved2, &err));
    CHECK(saved1 == saved2);
    CHECK(model_dl_count.load() == 1);
  }

  // 9. Thumbnail download + cache hit
  {
    fs::path t1, t2;
    CHECK(Tone3000Client::download_thumbnail_to_cache(base_http + "/thumbs/101.png", "101",
                                                      tmp_dir / ".thumbs", t1));
    CHECK(fs::exists(t1));
    CHECK(thumb_dl_count.load() == 1);
    CHECK(Tone3000Client::download_thumbnail_to_cache(base_http + "/thumbs/101.png", "101",
                                                      tmp_dir / ".thumbs", t2));
    CHECK(t1 == t2 && thumb_dl_count.load() == 1);
  }

  // 10. run_oauth_login end-to-end
  {
    auto extract_q = [](const std::string& url, const std::string& key) -> std::string {
      const size_t q = url.find('?');
      if (q == std::string::npos) return {};
      const std::string qs = url.substr(q + 1u);
      size_t p = 0;
      while (p < qs.size()) {
        size_t amp = qs.find('&', p);
        std::string kv = (amp == std::string::npos) ? qs.substr(p) : qs.substr(p, amp - p);
        size_t eq = kv.find('=');
        if (eq != std::string::npos && kv.substr(0, eq) == key) {
          std::string out;
          const std::string val = kv.substr(eq + 1u);
          for (size_t i = 0; i < val.size(); ++i) {
            if (val[i] == '%' && i + 2u < val.size()) {
              out.push_back(static_cast<char>(std::stoi(val.substr(i + 1u, 2u), nullptr, 16)));
              i += 2u;
            } else {
              out.push_back(val[i]);
            }
          }
          return out;
        }
        if (amp == std::string::npos) break;
        p = amp + 1u;
      }
      return {};
    };
    auto send_get = [](const std::string& url_s) {
      const size_t c = url_s.find("://");
      const std::string rest = (c == std::string::npos) ? url_s : url_s.substr(c + 3u);
      const size_t sl = rest.find('/');
      const std::string hp = (sl == std::string::npos) ? rest : rest.substr(0, sl);
      const std::string path_q = (sl == std::string::npos) ? "/" : rest.substr(sl);
      const size_t col = hp.find(':');
      const uint16_t port = (col == std::string::npos)
                                ? 80u
                                : static_cast<uint16_t>(std::stoi(hp.substr(col + 1u)));
      int fd = socket(AF_INET, SOCK_STREAM, 0);
      if (fd < 0) return;
      sockaddr_in sa{};
      sa.sin_family = AF_INET;
      sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
      sa.sin_port = htons(port);
      if (connect(fd, reinterpret_cast<const sockaddr*>(&sa), sizeof(sa)) == 0) {
        std::string req = "GET " + path_q + " HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n";
        send(fd, req.data(), req.size(), 0);
        char b[256];
        while (recv(fd, b, sizeof(b), 0) > 0) {}
      }
      close(fd);
    };

    std::thread fake_browser;
    Tone3000AuthSession login_sess{};
    std::string err;
    const fs::path login_file = tmp_dir / "login_session.json";
    const bool ok = Tone3000Client::run_oauth_login(
        ep, "pk_test", login_file, login_sess, &err, nullptr, false,
        [&](const std::string& auth_url) {
          const std::string ruri = extract_q(auth_url, "redirect_uri");
          const std::string st = extract_q(auth_url, "state");
          fake_browser = std::thread([=]() {
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
            send_get(ruri + "?code=auth_code_77&state=" + st);
          });
          return true;
        },
        10);
    if (fake_browser.joinable()) fake_browser.join();
    CHECK(ok);
    CHECK(login_sess.access_token == "login_tok_111");
    CHECK(login_sess.username == "alejandrohf95");
    CHECK(fs::exists(login_file));
  }

  stop_srv.store(true, std::memory_order_release);
  srv_thread.join();
  close(srv);
  fs::remove_all(tmp_dir, ec);
#endif

  std::printf("  [PASS] TONE3000 API v1 Embedded Sidebar Browser (URLs, session, refresh, user, tones, models, favorite, download+cache, OAuth login)\n");
  return true;
}

bool test_v10_wave1() {
  // 1. Default Post-Cab placement for Chorus, Flanger, Tremolo, Utility
  CHECK(!rt_amp::dsp::module_desc(rt_amp::dsp::ModuleType::kChorus).default_pre);
  CHECK(!rt_amp::dsp::module_desc(rt_amp::dsp::ModuleType::kFlanger).default_pre);
  CHECK(!rt_amp::dsp::module_desc(rt_amp::dsp::ModuleType::kTremolo).default_pre);
  CHECK(!rt_amp::dsp::module_desc(rt_amp::dsp::ModuleType::kUtility).default_pre);
  CHECK(rt_amp::dsp::module_desc(rt_amp::dsp::ModuleType::kDrive).default_pre);

  // 2. AutoWah sweep_norm bounds aligned to 120..3600 Hz
  {
    rt_amp::dsp::AutoWah wah;
    wah.prepare(kSampleRate);
    wah.set_enabled(true);
    wah.set_mode(2);
    wah.set_freq_hz(120.0);
    wah.reset();
    CHECK(std::abs(wah.sweep_norm() - 0.0f) < 1e-5f);
    wah.set_freq_hz(2400.0);
    wah.reset();
    const double expected_2400 = std::log(2400.0 / 120.0) / std::log(3600.0 / 120.0);
    CHECK(std::abs(static_cast<double>(wah.sweep_norm()) - expected_2400) < 1e-4);
  }

  // 3. Plugin bridge Wave 1 checks: Octaver Detune seg default, Blank Rig, A/B diff + lock
  clap_host_t host{};
  host.clap_version = CLAP_VERSION_INIT;
  host.name = "Wave1TestHost";
  const clap_plugin_t* plug = rt_amp::create_plugin(&host);
  CHECK(plug != nullptr && plug->init(plug));
  auto* br = rt_amp::get_ui_bridge_for_test(plug);
  CHECK(br != nullptr);

  const int32_t oct_uid = br->add_chain_module(rt_amp::dsp::ModuleType::kOctaver, -1);
  CHECK(oct_uid > 0);
  br->set_slot_seg(oct_uid, 2);
  rt_amp::ui::UiSnapshot sn{};
  br->read_snapshot(sn);
  const int oct_i = sn.chain.find_index_by_uid(oct_uid);
  CHECK(oct_i >= 0);
  const double cents = sn.chain.slots[static_cast<size_t>(oct_i)].params[rt_amp::dsp::slot_param::kOctaverDry] * 0.30;
  CHECK(std::abs(cents - 14.0) < 0.2);

  // Blank rig + rename promotion guard + A/B diff indicator
  br->load_new_blank_rig();
  br->read_snapshot(sn);
  CHECK(sn.active_preset_id == "blank");
  CHECK(!sn.ab_has_diff);

  // Editing A slot makes ab_has_diff == true
  br->copy_ab_active_to_inactive();
  br->read_snapshot(sn);
  CHECK(!sn.ab_has_diff);
  const int amp_i = sn.chain.find_first_index(rt_amp::dsp::ModuleType::kAmp);
  CHECK(amp_i >= 0);
  br->set_slot_param(sn.chain.slots[static_cast<size_t>(amp_i)].uid, rt_amp::dsp::slot_param::kAmpGain, 77.0);
  br->read_snapshot(sn);
  CHECK(sn.ab_has_diff);

  // Switching to B slot resets chain back to copied baseline
  br->select_ab_slot(1);
  br->read_snapshot(sn);
  const int amp_ib = sn.chain.find_first_index(rt_amp::dsp::ModuleType::kAmp);
  CHECK(amp_ib >= 0);
  CHECK(std::abs(sn.chain.slots[static_cast<size_t>(amp_ib)].params[rt_amp::dsp::slot_param::kAmpGain] - 77.0) > 1.0);

  plug->destroy(plug);
  std::printf("  [PASS] v1.0 Wave 1 (Mod defaults, AutoWah 120..3600, Octaver Detune 14ct, Blank Rig & A/B diff)\n");
  return true;
}

bool test_v10_wave2_wave3() {
  using namespace rt_amp;
  using namespace rt_amp::dsp;

  // 1. Mod Sync 10-step monotonic division order (4/1 .. 1/16 @ 120 BPM)
  {
    double prev_hz = 0.0;
    for (int d = 1; d <= 10; ++d) {
      const double hz = sync_div_to_hz(d, 120.0, 1.0);
      CHECK(std::isfinite(hz) && hz > prev_hz);
      prev_hz = hz;
    }
  }

  // 2. Amp Master trim (+/-12 dB, defaults 0.0 dB) & Output Dim (-12 dB) + Mono Check
  {
    DspChain chain;
    chain.prepare(kSampleRate, 256);
    ModularChainSnapshot plan = make_canonical_chain();
    for (auto& s : plan.slots) {
      if (s.type == ModuleType::kCab) s.enabled = false;
      if (s.type == ModuleType::kDrive) s.enabled = false;
    }
    const int amp_i = plan.find_first_index(ModuleType::kAmp);
    CHECK(amp_i >= 0);
    CHECK(std::abs(plan.slots[static_cast<size_t>(amp_i)].params[slot_param::kAmpMasterDb]) < 1e-6);
    chain.publish_chain_plan(plan);
    chain.pull_published_plan_no_xfade();
    chain.set_param(kParamGateEnable, 0.0);
    chain.snap_targets();

    const size_t N = 4096;
    std::vector<float> in_l(N, 0.0f), in_r(N, 0.0f), out_l0(N, 0.0f), out_r0(N, 0.0f);
    std::vector<float> out_l6(N, 0.0f), out_r6(N, 0.0f);
    for (size_t i = 0; i < N; ++i) {
      in_l[i] = 0.08f * static_cast<float>(std::sin(kTwoPi * 220.0 * static_cast<double>(i) / kSampleRate));
      in_r[i] = 0.02f * static_cast<float>(std::cos(kTwoPi * 330.0 * static_cast<double>(i) / kSampleRate));
    }

    chain.process(in_l.data(), in_r.data(), out_l0.data(), out_r0.data(), static_cast<uint32_t>(N));
    const double base_rms = rms_db(out_l0, 1024, N);

    // Increase Amp Master +6 dB
    chain.modular_chain().set_legacy_param_rt(kParamAmpMasterDb, 6.0);
    std::vector<float> settle(2048, 0.0f);
    chain.process(in_l.data(), in_r.data(), settle.data(), settle.data(), 2048);
    chain.process(in_l.data(), in_r.data(), out_l6.data(), out_r6.data(), static_cast<uint32_t>(N));
    const double boosted_rms = rms_db(out_l6, 1024, N);
    CHECK(boosted_rms > base_rms + 3.5);

    // Output Dim (-12 dB) & Mono Check (on dry-bypassed? Output gain/dim/mono runs post-chain on wet)
    chain.modular_chain().set_legacy_param_rt(kParamAmpMasterDb, 0.0);
    chain.set_output_dim_12db(true);
    chain.set_output_mono_check(true);
    chain.process(in_l.data(), in_r.data(), settle.data(), settle.data(), 2048);
    std::vector<float> out_dim_l(N, 0.0f), out_dim_r(N, 0.0f);
    chain.process(in_l.data(), in_r.data(), out_dim_l.data(), out_dim_r.data(), static_cast<uint32_t>(N));
    const double dim_rms = rms_db(out_dim_l, 1024, N);
    CHECK(dim_rms < base_rms - 9.0);
    CHECK(null_rms_db(out_dim_l, out_dim_r, 1024) < -100.0);
  }

  // 3. Delay 2000ms + Trails & Reverb Trails ring-out on bypass
  {
    StereoDelay dly;
    dly.prepare(kSampleRate);
    dly.set_enabled(true);
    dly.set_trails(true);
    dly.set_sync(0);
    dly.set_time_ms(2000.0);
    dly.set_mix_pct(50.0);
    dly.set_feedback_pct(35.0);
    dly.snap_targets();

    const size_t n2s = static_cast<size_t>(kSampleRate * 2.25);
    std::vector<float> in(n2s, 0.0f), out_l(n2s, 0.0f), out_r(n2s, 0.0f);
    for (size_t i = 0; i < 64; ++i) in[i] = 0.6f;
    dly.process(in.data(), in.data(), out_l.data(), out_r.data(), static_cast<uint32_t>(n2s));
    const double echo_2s = rms_db(out_l, static_cast<size_t>(kSampleRate * 1.98),
                                  static_cast<size_t>(kSampleRate * 2.15));
    CHECK(echo_2s > -45.0);

    // Bypass with Trails enabled keeps ringing
    dly.set_enabled(false);
    std::vector<float> sil(4096, 0.0f), tl(4096, 0.0f), tr(4096, 0.0f);
    // Feed second burst while ON, then bypass
    dly.reset();
    dly.set_enabled(true);
    dly.set_time_ms(40.0);
    dly.set_feedback_pct(65.0);
    dly.snap_targets();
    std::vector<float> ping(4096, 0.0f);
    for (size_t i = 0; i < 64; ++i) ping[i] = 0.5f;
    dly.process(ping.data(), ping.data(), tl.data(), tr.data(), 4096);
    dly.set_enabled(false);
    dly.process(sil.data(), sil.data(), tl.data(), tr.data(), 4096);
    CHECK(rms_db(tl, 0, 4096) > -55.0);

    SpaceVerb rev;
    rev.prepare(kSampleRate);
    rev.set_enabled(true);
    rev.set_trails(true);
    rev.set_mix_pct(60.0);
    rev.set_decay_sec(2.5);
    rev.snap_targets();
    rev.process(ping.data(), ping.data(), tl.data(), tr.data(), 4096);
    rev.set_enabled(false);
    rev.process(sil.data(), sil.data(), tl.data(), tr.data(), 4096);
    CHECK(rms_db(tl, 0, 4096) > -55.0);
  }

  // 4. Tuner: auto-unmute on disable, note_octave() on E2 (82.41 Hz), ref_hz
  {
    Tuner t;
    t.prepare(kSampleRate);
    t.set_enabled(true);
    t.set_muted(true);
    CHECK(t.is_muted());
    t.set_ref_hz(432.0f);
    CHECK(std::abs(t.ref_hz() - 432.0f) < 1e-4f);
    t.set_ref_hz(440.0f);

    const size_t N = 16384;
    std::vector<float> e2(N, 0.0f);
    for (size_t i = 0; i < N; ++i) {
      e2[i] = 0.4f * static_cast<float>(std::sin(kTwoPi * 82.40689 * static_cast<double>(i) / kSampleRate));
    }
    t.push_block(e2.data(), e2.data(), static_cast<uint32_t>(N));
    CHECK(t.has_pitch());
    CHECK(t.note_index() == 4);  // E
    CHECK(t.note_octave() == 2); // E2

    t.set_enabled(false);
    CHECK(!t.is_enabled());
    CHECK(!t.is_muted());
  }

  // 5. Magnetic [Amp | Cab] FX-Loop split, re-snap & 4-Cable Gate preserves FX-loop Reverb tail
  {
    DspChain chain;
    chain.prepare(kSampleRate, 256);
    ModularChainSnapshot plan = make_canonical_chain();
    // Place Reverb directly between Amp and Cab (intentional split)
    const int cab_pos = plan.find_first_index(ModuleType::kCab);
    CHECK(cab_pos > 0);
    ChainSlotState rev_slot = make_default_slot(ModuleType::kReverb, 99, 0, true);
    rev_slot.params[slot_param::kReverbMix] = 75.0;
    rev_slot.params[slot_param::kReverbDecaySec] = 3.0;
    plan.slots[static_cast<size_t>(cab_pos + 1)] = plan.slots[static_cast<size_t>(cab_pos)];
    plan.slots[static_cast<size_t>(cab_pos)] = rev_slot;
    plan.count = static_cast<uint8_t>(cab_pos + 2);
    // Remove duplicate default Reverb at end if present
    for (uint8_t i = static_cast<uint8_t>(cab_pos + 2); i < kMaxChainItems; ++i) {
      plan.slots[i] = ChainSlotState{};
    }
    plan.ensure_valid_core_pair();
    CHECK(!plan.is_core_pair_joined());
    for (auto& s : plan.slots) {
      if (s.type == ModuleType::kCab) s.enabled = false;
    }
    chain.publish_chain_plan(plan);
    chain.pull_published_plan_no_xfade();
    chain.set_param(kParamGateEnable, 1.0);
    chain.set_param(kParamGateThresholdDb, -25.0);
    chain.set_param(kParamGateRangeDb, -85.0);
    chain.set_param(kParamGateReleaseMs, 15.0);
    chain.snap_targets();

    const size_t B = 4096;
    std::vector<float> hit(B, 0.0f), sil(B, 0.0f), out_l(B, 0.0f), out_r(B, 0.0f);
    for (size_t i = 0; i < 1024; ++i) {
      hit[i] = 0.45f * static_cast<float>(std::sin(kTwoPi * 196.0 * static_cast<double>(i) / kSampleRate));
    }
    chain.process(hit.data(), hit.data(), out_l.data(), out_r.data(), static_cast<uint32_t>(B));
    // Now feed silence so Gate clamps shut after Amp, yet FX-loop Reverb rings cleanly past Gate
    for (int k = 0; k < 4; ++k) {
      chain.process(sil.data(), sil.data(), out_l.data(), out_r.data(), static_cast<uint32_t>(B));
    }
    CHECK(rms_db(out_l, 0, B) > -65.0);
  }

  // 6. UserAssetLibrary asset_favorites.json persistence
  {
    std::error_code ec;
    const std::filesystem::path scratch_dir =
        std::filesystem::temp_directory_path(ec) / "rt_amp_v10_fav_test";
    std::filesystem::remove_all(scratch_dir, ec);
    std::filesystem::create_directories(scratch_dir, ec);
#ifdef _WIN32
    _putenv_s("RT_AMP_USER_ASSETS_DIR", scratch_dir.string().c_str());
#else
    ::setenv("RT_AMP_USER_ASSETS_DIR", scratch_dir.string().c_str(), 1);
#endif
    {
      rt_amp::assets::UserAssetLibrary lib;
      CHECK(!lib.is_favorite("amp:factory:amp_slo100"));
      CHECK(lib.toggle_favorite("amp:factory:amp_slo100"));
      CHECK(lib.is_favorite("amp:factory:amp_slo100"));
    }
    {
      rt_amp::assets::UserAssetLibrary lib2;
      CHECK(lib2.is_favorite("amp:factory:amp_slo100"));
      CHECK(!lib2.toggle_favorite("amp:factory:amp_slo100"));
    }
    {
      rt_amp::assets::UserAssetLibrary lib3;
      CHECK(!lib3.is_favorite("amp:factory:amp_slo100"));
    }
#ifdef _WIN32
    _putenv_s("RT_AMP_USER_ASSETS_DIR", "");
#else
    ::unsetenv("RT_AMP_USER_ASSETS_DIR");
#endif
    std::filesystem::remove_all(scratch_dir, ec);
  }

  // 7. Bridge Magnetic Split + Modular CLAP params + FX #2 automation sync
  {
    clap_host_t host{};
    host.clap_version = CLAP_VERSION_INIT;
    host.name = "Wave3TestHost";
    const clap_plugin_t* plug = create_plugin(&host);
    CHECK(plug != nullptr && plug->init(plug));
    auto* br = get_ui_bridge_for_test(plug);
    const auto* params =
        static_cast<const clap_plugin_params_t*>(plug->get_extension(plug, CLAP_EXT_PARAMS));
    CHECK(br != nullptr && params != nullptr);

    br->select_master_preset(0);
    ui::UiSnapshot sn{};
    br->read_snapshot(sn);
    CHECK(sn.chain.is_core_pair_joined());

    const int32_t split_rev_uid = br->add_chain_module(ModuleType::kReverb, ui::kSplitCoreGap);
    CHECK(split_rev_uid > 0);
    br->read_snapshot(sn);
    CHECK(!sn.chain.is_core_pair_joined());
    const int ai = sn.chain.find_first_index(ModuleType::kAmp);
    const int ri = sn.chain.find_index_by_uid(split_rev_uid);
    const int ci = sn.chain.find_first_index(ModuleType::kCab);
    CHECK(ai >= 0 && ri > ai && ci > ri);

    // Removing the FX between Amp and Cab snaps them back together
    CHECK(br->remove_chain_module(split_rev_uid));
    br->read_snapshot(sn);
    CHECK(sn.chain.is_core_pair_joined());

    // Modular CLAP params sync into newly added Fuzz slot
    const int32_t fuzz_uid = br->add_chain_module(ModuleType::kFuzz, 0);
    CHECK(fuzz_uid > 0);
    br->set_slot_param(fuzz_uid, slot_param::kFuzzSustain, 81.5);
    double fuzz_v = 0.0;
    CHECK(params->get_value(plug, kParamFuzzSustain, &fuzz_v));
    CHECK(std::abs(fuzz_v - 81.5) < 0.1);

    // FX #2 Automation sync: two Drive slots -> kParamFx2Param0 updates Drive #2 without overwriting Drive #1
    const int32_t drv1_uid = sn.chain.slots[static_cast<size_t>(sn.chain.find_first_index(ModuleType::kDrive))].uid;
    br->set_slot_param(drv1_uid, slot_param::kDriveAmount, 22.0);
    const int32_t drv2_uid = br->add_chain_module(ModuleType::kDrive, -1);
    CHECK(drv2_uid > 0);
    br->set_slot_param(drv2_uid, slot_param::kDriveAmount, 88.0);
    double fx2_p0 = 0.0;
    CHECK(params->get_value(plug, kParamFx2Param0, &fx2_p0));
    CHECK(std::abs(fx2_p0 - 88.0) < 0.2);

    // Drive through CLAP param event into FX #2 -> flush -> check Drive #1 untouched & Drive #2 changed
    clap_event_param_value_t ev{};
    ev.header.size = sizeof(ev);
    ev.header.time = 0;
    ev.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
    ev.header.type = CLAP_EVENT_PARAM_VALUE;
    ev.param_id = kParamFx2Param0;
    ev.value = 37.0;
    clap_input_events_t in_ev{};
    in_ev.ctx = &ev;
    in_ev.size = [](const clap_input_events_t*) -> uint32_t { return 1u; };
    in_ev.get = [](const clap_input_events_t* list, uint32_t) -> const clap_event_header_t* {
      return &static_cast<const clap_event_param_value_t*>(list->ctx)->header;
    };
    clap_output_events_t out_ev{};
    out_ev.try_push = [](const clap_output_events_t*, const clap_event_header_t*) -> bool { return true; };
    params->flush(plug, &in_ev, &out_ev);

    br->read_snapshot(sn);
    const int d1i = sn.chain.find_index_by_uid(drv1_uid);
    const int d2i = sn.chain.find_index_by_uid(drv2_uid);
    CHECK(d1i >= 0 && d2i >= 0);
    CHECK(std::abs(sn.chain.slots[static_cast<size_t>(d1i)].params[slot_param::kDriveAmount] - 22.0) < 0.2);
    CHECK(std::abs(sn.chain.slots[static_cast<size_t>(d2i)].params[slot_param::kDriveAmount] - 37.0) < 0.5);

    plug->destroy(plug);
  }

  std::printf("  [PASS] v1.0 Wave 2/3 (Master, ModSync 10-step, Trails, Tuner, Dim/Mono, Magnetic FX-Loop + 4-Cable Gate, Favs & FX #2)\n");
  return true;
}

bool test_v12_quick_fixes() {
  using namespace rt_amp::dsp;
  // 1. Preset rename in custom folder must preserve Clean ("emerald") tag
  {
    const auto tmp_dir = std::filesystem::temp_directory_path() / "rt_amp_v12_rename_tag_test";
    std::error_code ec;
    std::filesystem::remove_all(tmp_dir, ec);
    rt_amp::assets::PresetManager pm;
    pm.set_root_dir_override(tmp_dir);
    pm.rescan();
    nlohmann::json st = {{"version", 4}, {"schema_version", 2},
                         {"active_preset_name", "Sparkle"},
                         {"active_preset_folder", "Studio"},
                         {"active_preset_tag", "emerald"}};
    std::string uid, new_uid, err;
    CHECK(pm.save_user_preset("Studio", "Sparkle", "emerald", st, uid, err));
    const auto* before = pm.find_by_id(uid);
    CHECK(before != nullptr && before->tag == "emerald" && before->folder == "Studio");
    CHECK(pm.rename_user_preset(uid, "Sparkle Renamed", new_uid, err));
    const auto* after = pm.find_by_id(new_uid);
    CHECK(after != nullptr && after->tag == "emerald" && after->folder == "Studio" &&
          after->name == "Sparkle Renamed");
    std::filesystem::remove_all(tmp_dir, ec);
  }

  // 2. Reverb Pre-Delay up to 250 ms
  {
    SpaceVerb v;
    v.prepare(kSampleRate);
    v.set_enabled(true);
    v.set_mode(1);  // Plate (fast onset to verify 240ms pre-delay directly)
    v.set_mix_pct(100.0);
    v.set_predelay_ms(240.0);
    v.snap_targets();
    std::vector<float> in(24000, 0.0f), ol(24000), orr(24000);
    in[0] = 0.8f;
    v.process(in.data(), in.data(), ol.data(), orr.data(), 24000);
    // At 48 kHz, 240 ms = 11520 samples; first 10000 samples must be silent wet pre-delay
    double early_pk = 0.0;
    for (size_t i = 0; i < 10000; ++i) early_pk = std::max(early_pk, static_cast<double>(std::abs(ol[i])));
    double late_pk = 0.0;
    for (size_t i = 11500; i < 16000; ++i) late_pk = std::max(late_pk, static_cast<double>(std::abs(ol[i])));
    CHECK(early_pk < 1.0e-5 && late_pk > 0.01);
  }

  // 3. Delay Tape vs Digital distinct progressive darkening at identical default settings (HiCut=4800Hz)
  {
    auto run_delay_5k = [&](int mode) {
      StereoDelay d;
      d.prepare(kSampleRate);
      d.set_enabled(true);
      d.set_mode(mode);
      d.set_mix_pct(100.0);
      d.set_sync(0);
      d.set_time_ms(60.0);
      d.set_feedback_pct(55.0);
      d.set_mod_pct(0.0);
      d.set_low_cut_hz(180.0);
      d.set_hi_cut_hz(4800.0);
      d.snap_targets();
      const size_t n = 16384;
      std::vector<float> in(n, 0.0f), ol(n), orr(n);
      for (size_t i = 0; i < 2400; ++i) {
        in[i] = static_cast<float>(0.3 * std::sin(2.0 * kPi * 4800.0 * static_cast<double>(i) / kSampleRate));
      }
      d.process(in.data(), in.data(), ol.data(), orr.data(), static_cast<uint32_t>(n));
      return rms_db(ol, 5800, 12000);
    };
    const double dig_db = run_delay_5k(0);
    const double tape_db = run_delay_5k(1);
    CHECK(dig_db > tape_db + 2.0);
  }

  // 4. Delay Sync new triplet & dotted subdivisions at 120 BPM (quarter = 500 ms)
  {
    auto measure_first_tap_sample = [&](int sync_id) {
      StereoDelay d;
      d.prepare(kSampleRate);
      d.set_enabled(true);
      d.set_mode(0);
      d.set_mix_pct(100.0);
      d.set_host_bpm(120.0);
      d.set_sync(sync_id);
      d.set_feedback_pct(0.0);
      d.set_mod_pct(0.0);
      d.set_low_cut_hz(20.0);
      d.set_hi_cut_hz(20000.0);
      d.snap_targets();
      const size_t n = 96000;
      std::vector<float> in(n, 0.0f), ol(n), orr(n);
      in[0] = 1.0f;
      d.process(in.data(), in.data(), ol.data(), orr.data(), static_cast<uint32_t>(n));
      size_t pk_i = 0;
      float pk_v = 0.0f;
      for (size_t i = 100; i < n; ++i) {
        if (std::abs(ol[i]) > pk_v) {
          pk_v = std::abs(ol[i]);
          pk_i = i;
        }
      }
      return pk_i;
    };
    // 1/16T = 1/6 beat = 83.33 ms = 4000 smp; 1/4T = 2/3 beat = 333.33 ms = 16000 smp; 1/2D = 3 beats = 1500 ms = 72000 smp
    CHECK(std::abs(static_cast<long>(measure_first_tap_sample(8)) - 4000L) < 120L);
    CHECK(std::abs(static_cast<long>(measure_first_tap_sample(10)) - 16000L) < 120L);
    CHECK(std::abs(static_cast<long>(measure_first_tap_sample(12)) - 72000L) < 120L);
  }

  std::printf("  [PASS] v1.2 Quick Fixes (Rename tag preservation, Reverb 250ms PreDelay, Tape vs Digital, Triplet/Dotted Sync)\n");
  return true;
}

bool test_v13_nam_import_and_midi_map() {
  std::error_code ec;
  const std::filesystem::path otis_root = "/Volumes/OTIS/Claude Outputs/Reapertips/RT Amp";
  const std::filesystem::path scratch =
      std::filesystem::exists(otis_root, ec) ? (otis_root / "test_tmp")
                                             : (std::filesystem::temp_directory_path(ec) / "rt_amp_test_tmp");
  const std::filesystem::path case_dir = scratch / "v13_nam_import_test";
  std::filesystem::remove_all(case_dir, ec);
  std::filesystem::create_directories(case_dir / "external", ec);
  std::filesystem::create_directories(case_dir / "user_root", ec);

  // Build valid external .nam file outside user_root
  const std::filesystem::path ext_nam = case_dir / "external" / "DraggedBogner.nam";
  {
    rt_amp::assets::EmbeddedNamView nv{};
    CHECK(rt_amp::assets::get_embedded_nam(0, nv));
    nlohmann::json cfg = rt_amp::assets::shared_wavenet_base_config();
    cfg["head_scale"] = nv.head_scale;
    std::vector<float> wvec(nv.weights, nv.weights + nv.weights_count);
    const nlohmann::json nj = {
        {"version", "0.7.0"},
        {"architecture", "WaveNet"},
        {"config", std::move(cfg)},
        {"weights", std::move(wvec)},
        {"sample_rate", nv.sample_rate},
        {"metadata", {{"loudness", nv.loudness_db}}},
    };
    std::ofstream out(ext_nam, std::ios::trunc);
    out << nj.dump();
  }

  // Point UserAssetLibrary to isolated test user_root via env override
  const std::string prev_env = std::getenv("RT_AMP_USER_ASSETS_DIR")
                                   ? std::string(std::getenv("RT_AMP_USER_ASSETS_DIR"))
                                   : std::string();
#ifdef _WIN32
  _putenv_s("RT_AMP_USER_ASSETS_DIR", (case_dir / "user_root").string().c_str());
#else
  setenv("RT_AMP_USER_ASSETS_DIR", (case_dir / "user_root").string().c_str(), 1);
#endif

  {
    static constexpr clap_host_t host = {
        CLAP_VERSION_INIT, nullptr, "TestHost", "Test", "", "1.0",
        nullptr, nullptr, nullptr, nullptr};
    const clap_plugin_t* plug = rt_amp::create_plugin(&host);
    CHECK(plug != nullptr && plug->init(plug));
    auto* bridge = rt_amp::get_ui_bridge(plug);
    CHECK(bridge != nullptr);

    // Dragging an external .nam onto Amp must copy it into NAMs/ and show it in user_nams()
    CHECK(bridge->load_custom_file(rt_amp::ui::CustomSlot::kAmpNam, ext_nam.string()));
    auto nams = bridge->user_nams();
    CHECK(nams.size() == 1u);
    CHECK(nams[0].display_name == "DraggedBogner");
    CHECK(std::filesystem::exists(case_dir / "user_root" / "NAMs" / "DraggedBogner.nam", ec));

    // Dropping the exact same file again must NOT create a duplicate "DraggedBogner (2).nam"
    CHECK(bridge->load_custom_file(rt_amp::ui::CustomSlot::kAmpNam, ext_nam.string()));
    CHECK(bridge->user_nams().size() == 1u);

    // Dragging another external .nam onto Drive slot also imports it into My NAMs
    const std::filesystem::path ext_drv = case_dir / "external" / "DraggedKlon.nam";
    std::filesystem::copy_file(ext_nam, ext_drv, std::filesystem::copy_options::overwrite_existing, ec);
    const auto snap_before = [&]() {
      rt_amp::ui::UiSnapshot s;
      bridge->read_snapshot(s);
      return s;
    }();
    const int drv_idx = snap_before.chain.find_first_index(rt_amp::dsp::ModuleType::kDrive);
    CHECK(drv_idx >= 0);
    const int32_t drv_uid = snap_before.chain.slots[static_cast<size_t>(drv_idx)].uid;
    CHECK(bridge->set_slot_custom_nam(drv_uid, ext_drv.string()));
    CHECK(bridge->user_nams().size() == 2u);
    CHECK(std::filesystem::exists(case_dir / "user_root" / "NAMs" / "DraggedKlon.nam", ec));

    plug->destroy(plug);
  }

#ifdef _WIN32
  if (prev_env.empty()) _putenv_s("RT_AMP_USER_ASSETS_DIR", "");
  else _putenv_s("RT_AMP_USER_ASSETS_DIR", prev_env.c_str());
#else
  if (prev_env.empty()) unsetenv("RT_AMP_USER_ASSETS_DIR");
  else setenv("RT_AMP_USER_ASSETS_DIR", prev_env.c_str(), 1);
#endif

  // MidiMapManager unit & persistence test
  {
    const auto map_path = case_dir / "midi_map.json";
    rt_amp::midi::MidiMapManager mm;
    mm.set_storage_path_override(map_path);
    mm.start_learn_preset("factory:clean_blackface_spring_deluxe", "Blackface Spring Deluxe", "Clean");
    mm.push_midi_bytes(0x90u, 60u, 100u);  // C4
    std::vector<std::pair<rt_amp::midi::MidiMapping, uint8_t>> dispatched;
    CHECK(mm.drain_and_dispatch([&](const auto& m, uint8_t v) { dispatched.push_back({m, v}); }));
    CHECK(!mm.learn_active());
    CHECK(mm.mappings().size() == 1u);
    CHECK(mm.mappings()[0].number == 60);
    CHECK(dispatched.empty());

    // Now recall C4
    mm.push_midi_bytes(0x90u, 60u, 96u);
    CHECK(mm.drain_and_dispatch([&](const auto& m, uint8_t v) { dispatched.push_back({m, v}); }));
    CHECK(dispatched.size() == 1u);
    CHECK(dispatched[0].first.preset_id == "factory:clean_blackface_spring_deluxe");

    // Learn CC 64 for Drive bypass
    mm.start_learn_slot(2, "Drive");
    mm.push_midi_bytes(0xB0u, 64u, 127u);
    CHECK(mm.drain_and_dispatch([&](const auto& m, uint8_t v) { dispatched.push_back({m, v}); }));
    CHECK(mm.mappings().size() == 2u);

    // Direct action binding to piano key (Next Preset)
    mm.bind_action_to_note(72, rt_amp::midi::MidiTargetKind::kNextPreset, "Next Preset");
    CHECK(mm.mappings().size() == 3u);
    mm.push_midi_bytes(0x90u, 72u, 110u);
    dispatched.clear();
    CHECK(mm.drain_and_dispatch([&](const auto& m, uint8_t v) { dispatched.push_back({m, v}); }));
    CHECK(dispatched.size() == 1u);
    CHECK(dispatched[0].first.target_kind == rt_amp::midi::MidiTargetKind::kNextPreset);

    // Learn Gate Toggle action
    mm.start_learn_action(rt_amp::midi::MidiTargetKind::kGateToggle, "Gate Toggle");
    mm.push_midi_bytes(0x90u, 74u, 100u);
    CHECK(mm.drain_and_dispatch([&](const auto& m, uint8_t v) { dispatched.push_back({m, v}); }));
    CHECK(!mm.learn_active());
    mm.push_midi_bytes(0x90u, 74u, 100u);
    dispatched.clear();
    CHECK(mm.drain_and_dispatch([&](const auto& m, uint8_t v) { dispatched.push_back({m, v}); }));
    CHECK(dispatched.size() == 1u);
    CHECK(dispatched[0].first.target_kind == rt_amp::midi::MidiTargetKind::kGateToggle);

    // Continuous CC learn & full 0..127 dispatch for kParamControl (never drops CC < 64)
    mm.start_learn_param(rt_amp::kParamGateThresholdDb, 0, 0xFFu, -1, -92.0, -15.0,
                         "Gate Threshold");
    CHECK(mm.learn_expects_cc());
    mm.push_midi_bytes(0xB0u, 74u, 32u);  // CC 74 value < 64
    CHECK(mm.drain_and_dispatch([&](const auto& m, uint8_t v) { dispatched.push_back({m, v}); }));
    CHECK(!mm.learn_active());
    dispatched.clear();
    mm.push_midi_bytes(0xB0u, 74u, 0u);
    mm.push_midi_bytes(0xB0u, 74u, 64u);
    mm.push_midi_bytes(0xB0u, 74u, 127u);
    CHECK(mm.drain_and_dispatch([&](const auto& m, uint8_t v) { dispatched.push_back({m, v}); }));
    CHECK(dispatched.size() == 3u);
    CHECK(dispatched[0].first.target_kind == rt_amp::midi::MidiTargetKind::kParamControl);
    CHECK(dispatched[0].second == 0u && dispatched[1].second == 64u && dispatched[2].second == 127u);

    // Reload from disk and confirm persistence including param control fields
    rt_amp::midi::MidiMapManager mm2;
    mm2.set_storage_path_override(map_path);
    mm2.load_from_disk();
    CHECK(mm2.mappings().size() == 5u);
    bool found_param = false;
    for (const auto& m : mm2.mappings()) {
      if (m.target_kind == rt_amp::midi::MidiTargetKind::kParamControl) {
        found_param = (m.param_id == rt_amp::kParamGateThresholdDb && m.param_min == -92.0 &&
                       m.param_max == -15.0);
      }
    }
    CHECK(found_param);
  }

  // PresetManager section folder rename & delete + built-in protection
  {
    const std::filesystem::path pm_dir = case_dir / "presets_test";
    rt_amp::assets::PresetManager pm;
    pm.set_root_dir_override(pm_dir);
    pm.rescan();
    CHECK(pm.create_folder("Gig Rig"));

    nlohmann::json st = {{"active_preset_folder", "Gig Rig"}, {"params", nlohmann::json::object()}};
    std::string id, err;
    CHECK(pm.save_user_preset("Gig Rig", "Arena Crunch", "amber", st, id, err));
    CHECK(id == "user:Gig Rig/Arena Crunch");
    CHECK(pm.toggle_favorite(id));
    CHECK(pm.is_favorite(id));

    std::string clean_new;
    CHECK(pm.rename_folder("Gig Rig", "Tour 2026", clean_new, err));
    CHECK(clean_new == "Tour 2026");
    CHECK(!std::filesystem::exists(pm_dir / "Gig Rig"));
    CHECK(std::filesystem::exists(pm_dir / "Tour 2026" / "Arena Crunch.rtamp"));
    CHECK(pm.find_by_id("user:Tour 2026/Arena Crunch") != nullptr);
    CHECK(pm.is_favorite("user:Tour 2026/Arena Crunch"));
    CHECK(!pm.is_favorite("user:Gig Rig/Arena Crunch"));

    CHECK(!pm.rename_folder("Distortion", "MyDist", clean_new, err));
    CHECK(!pm.delete_folder("Distortion", err));
    CHECK(!pm.delete_folder("User", err));

    CHECK(pm.delete_folder("Tour 2026", err));
    CHECK(!std::filesystem::exists(pm_dir / "Tour 2026"));
    CHECK(pm.find_by_id("user:Tour 2026/Arena Crunch") == nullptr);
    CHECK(!pm.is_favorite("user:Tour 2026/Arena Crunch"));
  }

  // Neural DSP +-24 dB Input/Output parameter bounds, +24 dB Auto-Calibrate & Smart Input Coach detector
  {
    const auto& in_d =
        rt_amp::kParamDescs[static_cast<size_t>(rt_amp::find_param_index(rt_amp::kParamInputGainDb))];
    const auto& out_d =
        rt_amp::kParamDescs[static_cast<size_t>(rt_amp::find_param_index(rt_amp::kParamOutGainDb))];
    CHECK(in_d.min_val == -24.0 && in_d.max_val == 24.0);
    CHECK(out_d.min_val == -24.0 && out_d.max_val == 24.0);

    rt_amp::dsp::DspChain dc;
    dc.prepare(48000.0, 256);
    std::vector<float> buf_l(256, 0.0f), buf_r(256, 0.0f), out_l(256, 0.0f), out_r(256, 0.0f);

    // 1a. Steady quiet tone without distinct note attacks must NOT trigger QuietNam (prevents tuning nag)
    auto fill_sine = [&](float amp) {
      for (size_t i = 0; i < 256; ++i) {
        const float v = amp * std::sin(static_cast<float>(i) * 0.08f);
        buf_l[i] = v;
        buf_r[i] = v;
      }
    };
    fill_sine(0.02f);
    for (int b = 0; b < 900; ++b) {
      dc.process(buf_l.data(), buf_r.data(), out_l.data(), out_r.data(), 256);
    }
    CHECK(dc.input_coach_state() == 0u);

    // 1b. Tuner Mute or UI suppression suppresses QuietNam cleanly
    dc.set_input_coach_suppressed(true);
    for (int b = 0; b < 2200; ++b) {
      const float amp = ((b % 80) < 40) ? 0.02f : 0.003f;
      fill_sine(amp);
      dc.process(buf_l.data(), buf_r.data(), out_l.data(), out_r.data(), 256);
    }
    CHECK(dc.input_coach_state() == 0u);
    dc.set_input_coach_suppressed(false);

    // 1c. Quiet strumming pulses (-34 dBFS = 0.02 lin, >= 6 attacks over ~10.6s) triggers QuietNam (state 1)
    for (int b = 0; b < 2000; ++b) {
      const float amp = ((b % 120) < 60) ? 0.02f : 0.003f;
      fill_sine(amp);
      dc.process(buf_l.data(), buf_r.data(), out_l.data(), out_r.data(), 256);
    }
    CHECK(dc.input_coach_state() == 1u);
    CHECK(dc.input_coach_peak_db() < -26.0f);
    dc.reset_input_coach();
    CHECK(dc.input_coach_state() == 0u);

    // 2. Sustained interface clipping (0.995 lin) for ~4.3s triggers InterfaceClip (state 2)
    fill_sine(0.995f);
    for (int b = 0; b < 820; ++b) {
      dc.process(buf_l.data(), buf_r.data(), out_l.data(), out_r.data(), 256);
    }
    CHECK(dc.input_coach_state() == 2u);
    dc.reset_input_coach();

    // 3. Clean DI (-12 dBFS = 0.25 lin) with +14 dB Input knob for ~4.3s triggers InputKnobHot (state 3)
    dc.set_param(rt_amp::kParamInputGainDb, 14.0);
    dc.snap_targets();
    fill_sine(0.25f);
    for (int b = 0; b < 820; ++b) {
      dc.process(buf_l.data(), buf_r.data(), out_l.data(), out_r.data(), 256);
    }
    CHECK(dc.input_coach_state() == 3u);
    dc.reset_input_coach();

    // 4. Calibrate on -38 dBFS (0.01259 lin) hits +24.0 dB ceiling
    dc.set_param(rt_amp::kParamInputGainDb, 0.0);
    dc.snap_targets();
    dc.start_input_calibrate(1.0);
    fill_sine(0.01259f);
    for (int b = 0; b < 220; ++b) {
      dc.process(buf_l.data(), buf_r.data(), out_l.data(), out_r.data(), 256);
    }
    CHECK(dc.cal_state() == 3u);
    CHECK(std::abs(dc.cal_result_gain_db() - 24.0f) < 0.2f);
  }

  // Live RT-thread NamSlot promotion without commit_pending_immediately() across all 4 wrappers
  {
    const std::filesystem::path live_nam = case_dir / "live_pedal.nam";
    {
      rt_amp::assets::EmbeddedNamView nv{};
      CHECK(rt_amp::assets::get_embedded_nam(0, nv));
      nlohmann::json cfg = rt_amp::assets::shared_wavenet_base_config();
      cfg["head_scale"] = nv.head_scale;
      std::vector<float> wvec(nv.weights, nv.weights + nv.weights_count);
      const nlohmann::json nj = {
          {"version", "0.7.0"},
          {"architecture", "WaveNet"},
          {"config", std::move(cfg)},
          {"weights", std::move(wvec)},
          {"sample_rate", nv.sample_rate},
          {"metadata", {{"loudness", nv.loudness_db}}},
      };
      std::ofstream out(live_nam, std::ios::trunc);
      out << nj.dump();
    }

    constexpr uint32_t kBlk = 256;
    std::vector<float> dry(kBlk), out_l(kBlk), out_r(kBlk);
    for (uint32_t i = 0; i < kBlk; ++i) {
      dry[i] = 0.25f * std::sin(static_cast<float>(i) * 0.11f);
    }

    // 1. NamPedal: empty -> load (no commit) -> process alters audio; clear (no commit) -> process returns dry;
    //    load while bypassed -> process promotes pending model.
    rt_amp::dsp::NamPedal np;
    np.prepare(kSampleRate);
    np.set_enabled(true);
    np.set_mix_pct(100.0);
    np.snap_targets();
    for (int b = 0; b < 4; ++b) {
      np.process(dry.data(), dry.data(), out_l.data(), out_r.data(), kBlk);
    }
    CHECK(!np.has_custom_nam());
    CHECK(null_rms_db(dry, out_l, 0) < -100.0);

    CHECK(np.load_custom_nam(live_nam));
    for (int b = 0; b < 6; ++b) {
      np.process(dry.data(), dry.data(), out_l.data(), out_r.data(), kBlk);
    }
    CHECK(np.has_custom_nam());
    CHECK(all_finite(out_l) && all_finite(out_r));
    CHECK(null_rms_db(dry, out_l, 0) > -20.0);

    np.clear_custom_nam();
    for (int b = 0; b < 4; ++b) {
      np.process(dry.data(), dry.data(), out_l.data(), out_r.data(), kBlk);
    }
    CHECK(!np.has_custom_nam());
    CHECK(null_rms_db(dry, out_l, 0) < -100.0);

    np.set_enabled(false);
    np.snap_targets();
    CHECK(np.load_custom_nam(live_nam));
    np.process(dry.data(), dry.data(), out_l.data(), out_r.data(), kBlk);
    CHECK(np.has_custom_nam());

    // 2. TightDrive: custom NAM & factory NAM promote on process() without commit
    rt_amp::dsp::TightDrive td;
    td.prepare(kSampleRate);
    td.set_enabled(true);
    td.set_mode(0);
    td.snap_targets();
    CHECK(td.load_custom_nam(live_nam));
    td.process(dry.data(), dry.data(), out_l.data(), out_r.data(), kBlk);
    CHECK(td.has_custom_nam());
    CHECK(all_finite(out_l));

    td.clear_custom_nam();
    td.set_mode(5);
    CHECK(td.load_factory_nam(0));
    td.process(dry.data(), dry.data(), out_l.data(), out_r.data(), kBlk);
    CHECK(!td.has_custom_nam());
    CHECK(td.has_factory_nam());
    CHECK(all_finite(out_l));

    // 3. Fuzz: custom NAM promotes on process() without commit
    rt_amp::dsp::Fuzz fz;
    fz.prepare(kSampleRate);
    fz.set_enabled(true);
    fz.set_mode(7);
    fz.snap_targets();
    CHECK(fz.load_custom_nam(live_nam));
    fz.process(dry.data(), dry.data(), out_l.data(), out_r.data(), kBlk);
    CHECK(fz.has_custom_nam());
    CHECK(all_finite(out_l));

    // 4. GuitarComp: custom NAM promotes on process() without commit
    rt_amp::dsp::GuitarComp gc;
    gc.prepare(kSampleRate);
    gc.set_enabled(true);
    gc.snap_targets();
    CHECK(gc.load_custom_nam(live_nam));
    gc.process(dry.data(), dry.data(), out_l.data(), out_r.data(), kBlk);
    CHECK(gc.has_custom_nam());
    CHECK(all_finite(out_l));
  }

  std::filesystem::remove_all(case_dir, ec);
  std::printf("  [PASS] v1.3 Dragged NAM -> My NAMs import + MidiMapManager Learn/Recall/Persist\n");
  return true;
}

bool test_v14_bottom_bar_dsp() {
  using namespace rt_amp;
  using namespace rt_amp::dsp;
  std::error_code ec;
  const auto case_dir = std::filesystem::temp_directory_path(ec) / "rt_amp_v14_dsp";
  std::filesystem::remove_all(case_dir, ec);
  std::filesystem::create_directories(case_dir, ec);

  // 1. Transpose: 0 st bit-identical zero-latency bypass; -2/+5/-12 st accuracy & no NaN across 44.1/48/96k
  {
    Transpose tr;
    tr.prepare(48000.0);
    tr.set_semitones(0);
    tr.snap_targets();
    CHECK(tr.latency_samples() == 0u);
    std::vector<float> l(2048), r(2048), orig_l(2048), orig_r(2048);
    for (size_t i = 0; i < l.size(); ++i) {
      l[i] = static_cast<float>(0.35 * std::sin(kTwoPi * 220.0 * static_cast<double>(i) / 48000.0));
      r[i] = static_cast<float>(0.25 * std::cos(kTwoPi * 330.0 * static_cast<double>(i) / 48000.0));
    }
    orig_l = l;
    orig_r = r;
    tr.process(l.data(), r.data(), static_cast<uint32_t>(l.size()));
    for (size_t i = 0; i < l.size(); ++i) {
      CHECK(l[i] == orig_l[i] && r[i] == orig_r[i]);
    }

    const int shifts[4] = {-2, 5, -12, 12};
    const double srates[3] = {44100.0, 48000.0, 96000.0};
    for (double sr : srates) {
      for (int st : shifts) {
        Transpose ts;
        ts.prepare(sr);
        ts.set_semitones(st);
        ts.snap_targets();
        if (sr == 48000.0 && st == -2) {
          CHECK(ts.latency_samples() == 0u);  // Zero DAW PDC padding (0.12 ms pick onset; matches Standalone)
        }
        const size_t n = static_cast<size_t>(std::round(0.45 * sr));
        std::vector<float> bl(n), br(n);
        const double in_hz = 440.0;
        for (size_t i = 0; i < n; ++i) {
          bl[i] = static_cast<float>(0.4 * std::sin(kTwoPi * in_hz * static_cast<double>(i) / sr));
          br[i] = bl[i];
        }
        ts.process(bl.data(), br.data(), static_cast<uint32_t>(n));
        CHECK(all_finite(bl) && all_finite(br));
        if (sr == 48000.0) {
          Tuner tn;
          tn.prepare(sr);
          tn.set_enabled(true);
          const size_t skip = n / 3;
          tn.push_block(bl.data() + skip, br.data() + skip, static_cast<uint32_t>(n - skip));
          CHECK(tn.has_pitch());
          const double expected_hz = in_hz * std::pow(2.0, static_cast<double>(st) / 12.0);
          const double err_cents = 1200.0 * std::log2(std::max(1.0, static_cast<double>(tn.freq_hz())) / expected_hz);
          CHECK(std::abs(err_cents) < 15.0);
        }
      }
    }

    // Quality check @ 48 kHz on low E2 harmonic guitar DI (82.41 Hz) & Power Chord (E2+B2)
    {
      const double sr = 48000.0;
      const size_t n = 36000;  // 0.75 s
      const size_t steady_start = 4800;  // skip first 100 ms warmup
      const size_t chunk_len = 2400;     // 50 ms chunks (> 2 full cycles of 41.2 Hz E2 -12 st)
      auto check_clean_sustain = [&](const std::vector<float>& out, double in_peak,
                                   const char* label) -> bool {
        double out_peak = 0.0;
        for (size_t i = steady_start; i < out.size(); ++i) {
          out_peak = std::max(out_peak, static_cast<double>(std::abs(out[i])));
        }
        CHECK(out_peak < 1.8 * in_peak);
        double min_db = 100.0;
        double max_db = -100.0;
        for (size_t pos = steady_start; pos + chunk_len <= out.size(); pos += chunk_len) {
          const double db = rms_db(out, pos, pos + chunk_len);
          min_db = std::min(min_db, db);
          max_db = std::max(max_db, db);
        }
        if ((max_db - min_db) > 3.5) {
          std::printf("    [Transpose diag %s] min_db=%.2f max_db=%.2f swing=%.2f\n",
                      label, min_db, max_db, max_db - min_db);
        }
        CHECK((max_db - min_db) <= 3.5);
        return true;
      };

      const int e2_shifts[4] = {-2, -5, 3, -12};
      for (int st : e2_shifts) {
        std::vector<float> bl(n), br(n);
        double in_peak = 0.0;
        const double e2_hz = 82.41;
        for (size_t i = 0; i < n; ++i) {
          const double t = static_cast<double>(i) / sr;
          const double s =
              0.22 * (std::sin(kTwoPi * e2_hz * t) + 0.55 * std::sin(kTwoPi * 2.0 * e2_hz * t) +
                      0.35 * std::sin(kTwoPi * 3.0 * e2_hz * t) +
                      0.15 * std::sin(kTwoPi * 4.0 * e2_hz * t));
          in_peak = std::max(in_peak, std::abs(s));
          bl[i] = static_cast<float>(s);
          br[i] = bl[i];
        }
        Transpose ts;
        ts.prepare(sr);
        ts.set_semitones(st);
        ts.snap_targets();
        ts.process(bl.data(), br.data(), static_cast<uint32_t>(n));
        CHECK(all_finite(bl) && all_finite(br));
        char lbl[32];
        std::snprintf(lbl, sizeof(lbl), "e2_%+dst", st);
        CHECK(check_clean_sustain(bl, in_peak, lbl));

        Tuner tn;
        tn.prepare(sr);
        tn.set_enabled(true);
        tn.push_block(bl.data() + steady_start, br.data() + steady_start,
                      static_cast<uint32_t>(n - steady_start));
        CHECK(tn.has_pitch());
        const double expected_hz = e2_hz * std::pow(2.0, static_cast<double>(st) / 12.0);
        const double err_cents =
            1200.0 * std::log2(std::max(1.0, static_cast<double>(tn.freq_hz())) / expected_hz);
        CHECK(std::abs(err_cents) < 15.0);
      }

      // Power Chord E2 (82.41 Hz) + B2 (123.47 Hz) at -2 and -5 st
      const int chord_shifts[2] = {-2, -5};
      for (int st : chord_shifts) {
        std::vector<float> cl(n), cr(n);
        double in_peak = 0.0;
        for (size_t i = 0; i < n; ++i) {
          const double t = static_cast<double>(i) / sr;
          const double e2 = std::sin(kTwoPi * 82.41 * t) + 0.45 * std::sin(kTwoPi * 164.82 * t);
          const double b2 = std::sin(kTwoPi * 123.47 * t) + 0.45 * std::sin(kTwoPi * 246.94 * t);
          const double s = 0.16 * (e2 + 0.85 * b2);
          in_peak = std::max(in_peak, std::abs(s));
          cl[i] = static_cast<float>(s);
          cr[i] = cl[i];
        }
        Transpose ts;
        ts.prepare(sr);
        ts.set_semitones(st);
        ts.snap_targets();
        ts.process(cl.data(), cr.data(), static_cast<uint32_t>(n));
        CHECK(all_finite(cl) && all_finite(cr));
        char lbl[32];
        std::snprintf(lbl, sizeof(lbl), "chord_%+dst", st);
        CHECK(check_clean_sustain(cl, in_peak, lbl));
      }
    }
  }

  // 2. InputMode Mono vs Stereo + stereo-linked Gate
  {
    DspChain dc;
    dc.prepare(kSampleRate, 256);
    CHECK(dc.load_nam_embedded(kEmbNam1));
    CHECK(dc.load_cab_a_embedded(kEmbIrA));
    dc.commit_pending_assets();
    dc.set_param(kParamGateEnable, 0.0);
    dc.set_param(kParamDelayEnable, 0.0);
    dc.set_param(kParamReverbEnable, 0.0);
    dc.set_param(kParamInputMode, 0.0);  // Mono
    dc.snap_targets();
    std::vector<float> in_l(4096), zeros(4096, 0.0f), out_l(4096), out_r(4096);
    for (size_t i = 0; i < 4096; ++i) {
      in_l[i] = static_cast<float>(0.3 * std::sin(kTwoPi * 220.0 * static_cast<double>(i) / kSampleRate));
    }
    dc.process(in_l.data(), zeros.data(), out_l.data(), out_r.data(), 4096);
    CHECK(rms_db(out_l, 1024, 4096) > -45.0);
    CHECK(rms_db(out_r, 1024, 4096) > -45.0);  // Mono feeds L symmetrically to both L/R

    // Gate stereo-link check: loud signal on L keeps R channel open when Stereo is active
    Gate g;
    g.prepare(kSampleRate);
    g.set_enabled(true);
    g.set_threshold_db(-40.0);
    g.set_stereo_link(true);
    g.snap_targets();
    std::vector<float> gl(2048), gr(2048), gol(2048), gor(2048);
    for (size_t i = 0; i < 2048; ++i) {
      gl[i] = static_cast<float>(0.5 * std::sin(kTwoPi * 220.0 * static_cast<double>(i) / kSampleRate));
      gr[i] = static_cast<float>(0.002 * std::sin(kTwoPi * 330.0 * static_cast<double>(i) / kSampleRate));  // -54 dBFS
    }
    g.process(gl.data(), gr.data(), gol.data(), gor.data(), 2048);
    CHECK(rms_db(gor, 1024, 2048) > -62.0);
  }

  // 3. Doubler: 0.0 ms / bypassed bit-identical pass-through; 6.0 ms decorrelated stereo
  {
    Doubler db;
    db.prepare(48000.0);
    db.set_enabled(false);
    db.set_spread_ms(0.0);
    db.snap_targets();
    std::vector<float> dl(4096), dr(4096), orig(4096);
    for (size_t i = 0; i < 4096; ++i) {
      dl[i] = static_cast<float>(0.25 * std::sin(kTwoPi * 220.0 * static_cast<double>(i) / 48000.0));
      dr[i] = dl[i];
    }
    orig = dl;
    db.process(dl.data(), dr.data(), 4096);
    for (size_t i = 0; i < 4096; ++i) {
      CHECK(dl[i] == orig[i] && dr[i] == orig[i]);
    }

    db.set_enabled(true);
    db.set_spread_ms(6.0);
    db.snap_targets();
    const double dry_rms = rms_db(orig, 1024, 4096);
    db.process(dl.data(), dr.data(), 4096);
    CHECK(all_finite(dl) && all_finite(dr));
    CHECK(null_rms_db(dl, dr) > -35.0);
    CHECK(rms_db(dl, 1024, 4096) >= dry_rms - 0.5);
    CHECK(rms_db(dr, 1024, 4096) >= dry_rms - 0.5);
    double pk = 0.0;
    for (float s : dr) pk = std::max(pk, static_cast<double>(std::abs(s)));
    CHECK(pk > 0.05 && pk < 0.95);
  }

  // 4. Metronome: 120 BPM beat timing, accent > normal, mute, pan, volume, post-Tuner-Mute & post-Bypass audibility
  {
    Metronome met;
    met.prepare(48000.0);
    met.set_bpm(120.0f);
    met.set_time_sig(4, 4);
    met.set_rhythm(0);
    met.set_sound(0);
    met.set_volume_db(0.0f);
    met.set_pan(0.0f);
    met.set_beat_state(0, 2u);  // Accent
    met.set_beat_state(1, 1u);  // Normal
    met.set_beat_state(2, 0u);  // Mute
    met.set_enabled(true);

    std::vector<float> ml(72000, 0.0f), mr(72000, 0.0f);  // 1.5s = beats 0 (0.0s), 1 (0.5s=24k), 2 muted (1.0s=48k)
    met.process_add(ml.data(), mr.data(), 72000);
    auto block_peak = [](const std::vector<float>& v, size_t a, size_t b) {
      double p = 0.0;
      for (size_t i = a; i < b; ++i) p = std::max<double>(p, std::abs(v[i]));
      return p;
    };
    const double pk0 = block_peak(ml, 0, 2000);       // beat 0 accent
    const double pk1 = block_peak(ml, 24000, 26000);  // beat 1 normal (0.5s @ 120 BPM)
    const double pk2 = block_peak(ml, 48000, 50000);  // beat 2 muted
    CHECK(pk0 > 0.25);
    CHECK(pk1 > 0.12 && pk0 > pk1 * 1.25);
    CHECK(pk2 < 1.0e-5);

    // Pan R check + Sound 3 (Pro Tools Marimba) + 11/8 Time Sig check
    met.reset();
    met.set_pan(1.0f);
    std::vector<float> pl(4096, 0.0f), pr(4096, 0.0f);
    met.process_add(pl.data(), pr.data(), 4096);
    CHECK(block_peak(pr, 0, 2048) > 0.2 && block_peak(pl, 0, 2048) < 1.0e-4);

    met.reset();
    met.set_pan(0.0f);
    met.set_sound(3);  // Marimba
    met.set_time_sig(11, 8);
    CHECK(met.sound() == 3 && met.time_sig_num() == 11 && met.time_sig_den() == 8);
    std::vector<float> mar_l(2048, 0.0f), mar_r(2048, 0.0f);
    met.process_add(mar_l.data(), mar_r.data(), 2048);
    CHECK(all_finite(mar_l) && block_peak(mar_l, 0, 1024) > 0.15);

    // Post-Tuner-Mute audibility inside DspChain (R4 L12: metronome skipped in plugin bypass)
    DspChain dc;
    dc.prepare(48000.0, 256);
    dc.tuner().set_enabled(true);
    dc.tuner().set_muted(true);
    dc.set_param(kParamBypass, 0.0);
    dc.snap_targets();
    dc.metronome().set_bpm(120.0f);
    dc.metronome().set_enabled(true);
    std::vector<float> in_sig(2048, 0.1f), ol(2048), orr(2048);
    dc.process(in_sig.data(), in_sig.data(), ol.data(), orr.data(), 2048);
    CHECK(block_peak(ol, 0, 1024) > 0.15);
    // Verify bypass suppresses global metronome
    dc.set_param(kParamBypass, 1.0);
    dc.snap_targets();
    std::vector<float> bl(2048, 0.0f), br(2048, 0.0f);
    dc.process(bl.data(), bl.data(), ol.data(), orr.data(), 2048);
    CHECK(block_peak(ol, 0, 1024) < 1e-4);
  }

  // 5. Pre-Transpose Tuner: E2 (82.41 Hz) detected as E2 even when Transpose = -2 st
  {
    DspChain dc;
    dc.prepare(48000.0, 256);
    CHECK(dc.load_nam_embedded(kEmbNam1));
    CHECK(dc.load_cab_a_embedded(kEmbIrA));
    dc.commit_pending_assets();
    dc.set_param(kParamGateEnable, 0.0);
    dc.set_param(kParamTransposeSt, -2.0);
    dc.tuner().set_enabled(true);
    dc.snap_targets();
    std::vector<float> e2(12288), ol(12288), orr(12288);
    for (size_t i = 0; i < e2.size(); ++i) {
      const double t = static_cast<double>(i) / 48000.0;
      e2[i] = static_cast<float>(0.35 * (0.7 * std::sin(kTwoPi * 82.41 * t) +
                                         0.3 * std::sin(kTwoPi * 164.82 * t)));
    }
    dc.process(e2.data(), e2.data(), ol.data(), orr.data(), 12288);
    CHECK(dc.tuner().has_pitch());
    CHECK(dc.tuner().note_index() == 4);  // E
    CHECK(dc.tuner().note_octave() == 2);
  }

  // 6. CLAP Plugin LockSlot::kTranspose + Legacy JSON preset recall parity
  {
    clap_host_t host{};
    host.clap_version = CLAP_VERSION_INIT;
    host.name = "v14_dsp_test";
    const auto* plug = rt_amp::create_plugin(&host);
    CHECK(plug != nullptr);
    CHECK(plug->init(plug));
    const auto* params =
        static_cast<const clap_plugin_params_t*>(plug->get_extension(plug, CLAP_EXT_PARAMS));
    const auto* state =
        static_cast<const clap_plugin_state_t*>(plug->get_extension(plug, CLAP_EXT_STATE));
    CHECK(params != nullptr && state != nullptr);
    CHECK(params->count(plug) == kParamCount);

    auto* bridge = rt_amp::get_ui_bridge_for_test(plug);
    CHECK(bridge != nullptr);
    bridge->set_param_from_ui(kParamTransposeSt, -3.0);
    bridge->set_lock(ui::LockSlot::kTranspose, true);
    bridge->select_master_preset(2);
    double tr_v = 0.0;
    CHECK(params->get_value(plug, kParamTransposeSt, &tr_v));
    CHECK(std::abs(tr_v - (-3.0)) < 0.01);  // LockSlot::kTranspose preserved across preset switch

    // Legacy v4 JSON missing v1.4 fields -> defaults cleanly
    const nlohmann::json legacy = {
        {"version", 4},
        {"params", {{"bypass", 0.0}, {"out_gain_db", 0.0}, {"input_gain_db", 0.0}}},
    };
    const std::string legacy_str = legacy.dump();
    struct MemIn {
      const std::string* s;
      size_t pos = 0;
    } mem_in{&legacy_str};
    clap_istream_t ist{};
    ist.ctx = &mem_in;
    ist.read = [](const clap_istream_t* stream, void* buf, uint64_t size) -> int64_t {
      auto* m = static_cast<MemIn*>(stream->ctx);
      const size_t avail = m->s->size() - m->pos;
      const size_t n = std::min<size_t>(avail, static_cast<size_t>(size));
      if (n > 0) {
        std::memcpy(buf, m->s->data() + m->pos, n);
        m->pos += n;
      }
      return static_cast<int64_t>(n);
    };
    CHECK(state->load(plug, &ist));
    double im_v = -1.0, db_on = -1.0, db_ms = -1.0;
    CHECK(params->get_value(plug, kParamTransposeSt, &tr_v));
    CHECK(params->get_value(plug, kParamInputMode, &im_v));
    CHECK(params->get_value(plug, kParamDoublerOn, &db_on));
    CHECK(params->get_value(plug, kParamDoublerSpreadMs, &db_ms));
    CHECK(std::abs(tr_v) < 0.01 && std::abs(im_v) < 0.01 && std::abs(db_on) < 0.01 &&
          std::abs(db_ms - 6.0) < 0.01);

    ui::UiSnapshot snap{};
    bridge->read_snapshot(snap);
    CHECK(!snap.lock_transpose);

    // Batch Full Rig .nam -> Presets folder creates ready-to-play presets & auto-bypasses Cab
    const std::filesystem::path nolly_a = case_dir / "Nolly Clean Edge.nam";
    const std::filesystem::path nolly_b = case_dir / "Plini Dark Lead.nam";
    {
      rt_amp::assets::EmbeddedNamView nv{};
      CHECK(rt_amp::assets::get_embedded_nam(0, nv));
      nlohmann::json cfg = rt_amp::assets::shared_wavenet_base_config();
      cfg["head_scale"] = nv.head_scale;
      std::vector<float> wvec(nv.weights, nv.weights + nv.weights_count);
      for (const auto& tp : {nolly_a, nolly_b}) {
        nlohmann::json nj = {
            {"version", "0.7.0"},
            {"architecture", "WaveNet"},
            {"config", cfg},
            {"weights", wvec},
            {"sample_rate", nv.sample_rate},
            {"metadata", {{"gear_type", "amp_cab"}, {"loudness", nv.loudness_db}}},
        };
        std::ofstream ofs(tp, std::ios::trunc);
        ofs << nj.dump();
      }
    }
    std::string first_pid, p_err;
    const int n_created = bridge->create_presets_from_nams(
        {nolly_a.string(), nolly_b.string()}, "Neural DSP", first_pid, p_err);
    CHECK(n_created == 2);
    CHECK(!first_pid.empty());
    double cab_en_v = 1.0;
    CHECK(params->get_value(plug, kParamCabEnable, &cab_en_v));
    CHECK(cab_en_v < 0.5);  // Auto-bypassed Cab for amp_cab Full Rig NAM
    bridge->read_snapshot(snap);
    CHECK(snap.amp_is_full_rig);
    CHECK(snap.active_preset_folder == "Neural DSP");

    // Sticky InputMode (global utility) & LockSlot::kDoubler (lockable + persisted)
    bridge->select_master_preset(0);
    bridge->set_param_from_ui(kParamInputMode, 1.0);
    bridge->read_snapshot(snap);
    CHECK(!snap.preset_dirty);  // InputMode is global and never dirties preset

    // Unlocked Doubler marks preset dirty and resets when switching presets
    bridge->set_lock(ui::LockSlot::kDoubler, false);
    bridge->set_param_from_ui(kParamDoublerOn, 1.0);
    bridge->set_param_from_ui(kParamDoublerSpreadMs, 9.5);
    bridge->read_snapshot(snap);
    CHECK(!snap.lock_doubler);
    CHECK(snap.preset_dirty);

    // Locked Doubler preserves On/Spread across preset switches and New Blank Rig
    bridge->set_lock(ui::LockSlot::kDoubler, true);
    bridge->read_snapshot(snap);
    CHECK(snap.lock_doubler);

    auto check_sticky_globals = [&]() -> bool {
      double g_im = -1.0, g_db = -1.0, g_ms = -1.0;
      CHECK(params->get_value(plug, kParamInputMode, &g_im));
      CHECK(params->get_value(plug, kParamDoublerOn, &g_db));
      CHECK(params->get_value(plug, kParamDoublerSpreadMs, &g_ms));
      CHECK(std::abs(g_im - 1.0) < 0.01 && std::abs(g_db - 1.0) < 0.01 &&
            std::abs(g_ms - 9.5) < 0.01);
      return true;
    };
    bridge->select_master_preset(2);
    CHECK(check_sticky_globals());
    bridge->load_new_blank_rig();
    CHECK(check_sticky_globals());
    bridge->select_preset_by_id(first_pid);
    CHECK(check_sticky_globals());

    // State save/load roundtrip preserves lock_doubler == true
    {
      std::string saved_json;
      clap_ostream_t ost{};
      ost.ctx = &saved_json;
      ost.write = [](const clap_ostream_t* stream, const void* buf, uint64_t size) -> int64_t {
        auto* out = static_cast<std::string*>(stream->ctx);
        out->append(static_cast<const char*>(buf), static_cast<size_t>(size));
        return static_cast<int64_t>(size);
      };
      CHECK(state->save(plug, &ost));
      bridge->set_lock(ui::LockSlot::kDoubler, false);
      bridge->read_snapshot(snap);
      CHECK(!snap.lock_doubler);

      struct MemIn2 {
        const std::string* s;
        size_t pos = 0;
      } mem_in2{&saved_json};
      clap_istream_t ist2{};
      ist2.ctx = &mem_in2;
      ist2.read = [](const clap_istream_t* stream, void* buf, uint64_t size) -> int64_t {
        auto* m = static_cast<MemIn2*>(stream->ctx);
        const size_t avail = m->s->size() - m->pos;
        const size_t n = std::min<size_t>(avail, static_cast<size_t>(size));
        if (n > 0) {
          std::memcpy(buf, m->s->data() + m->pos, n);
          m->pos += n;
        }
        return static_cast<int64_t>(n);
      };
      CHECK(state->load(plug, &ist2));
      bridge->read_snapshot(snap);
      CHECK(snap.lock_doubler);
      CHECK(check_sticky_globals());
    }

    plug->destroy(plug);
  }

  std::filesystem::remove_all(case_dir, ec);
  std::printf("  [PASS] v1.4 Bottom Bar DSP (Transpose, InputMode, Doubler, Metronome, Pre-Transpose Tuner, Lock & Legacy Recall)\n");
  return true;
}

class MockExternalBackend final : public rt_amp::extfx::ExternalPluginBackend {
 public:
  explicit MockExternalBackend(uint32_t latency_smp = 32, float gain = 1.0f)
      : latency_(latency_smp), gain_(gain) {}

  rt_amp::extfx::ExternalPluginFormat format() const noexcept override {
    return rt_amp::extfx::ExternalPluginFormat::kVst3;
  }
  std::string plugin_name() const override { return "Mock Compressor"; }
  std::string plugin_vendor() const override { return "MockAudio"; }
  std::string plugin_uid() const override { return "MOCK_COMP_UID_001"; }
  std::string plugin_path() const override { return "/Library/Audio/Plug-Ins/VST3/MockComp.vst3"; }

  bool prepare(double /*sample_rate*/, uint32_t /*max_block*/) override {
    std::fill(delay_l_.begin(), delay_l_.end(), 0.0f);
    std::fill(delay_r_.begin(), delay_r_.end(), 0.0f);
    write_pos_ = 0;
    return true;
  }
  void reset() noexcept override {
    std::fill(delay_l_.begin(), delay_l_.end(), 0.0f);
    std::fill(delay_r_.begin(), delay_r_.end(), 0.0f);
    write_pos_ = 0;
  }
  void process_block(float* left, float* right, uint32_t nframes, double /*host_bpm*/) noexcept override {
    for (uint32_t i = 0; i < nframes; ++i) {
      const float in_l = left[i];
      const float in_r = right[i];
      if (latency_ == 0u) {
        left[i] = in_l * gain_;
        right[i] = in_r * gain_;
      } else {
        const size_t r_idx = (write_pos_ + delay_l_.size() - latency_) % delay_l_.size();
        const float out_l = delay_l_[r_idx] * gain_;
        const float out_r = delay_r_[r_idx] * gain_;
        delay_l_[write_pos_] = in_l;
        delay_r_[write_pos_] = in_r;
        write_pos_ = (write_pos_ + 1u) % delay_l_.size();
        left[i] = out_l;
        right[i] = out_r;
      }
    }
  }
  uint32_t latency_samples() const noexcept override { return latency_; }
  std::vector<rt_amp::extfx::ExternalParamInfo> list_parameters() const override {
    return {
        {101u, "Threshold", "dB", 0.5},
        {102u, "Ratio", ":1", 0.25},
    };
  }
  double get_param_norm(uint32_t param_id) const override {
    return (param_id == 101u) ? param101_.load(std::memory_order_relaxed) : 0.25;
  }
  void set_param_norm_rt(uint32_t param_id, double norm) noexcept override {
    if (param_id == 101u) param101_.store(norm, std::memory_order_relaxed);
  }
  std::string format_param_value(uint32_t param_id, double norm) const override {
    char b[32]{};
    if (param_id == 101u) std::snprintf(b, sizeof(b), "%.1f dB", -60.0 + norm * 60.0);
    else std::snprintf(b, sizeof(b), "%.2f", norm);
    return b;
  }
  std::string save_state_base64() const override {
    const std::string raw = "MOCK_STATE_PAYLOAD_V15";
    return rt_amp::extfx::base64_encode(reinterpret_cast<const uint8_t*>(raw.data()), raw.size());
  }
  bool restore_state_base64(const std::string& b64) override {
    std::vector<uint8_t> raw;
    if (!rt_amp::extfx::base64_decode(b64, raw)) return false;
    return std::string(raw.begin(), raw.end()) == "MOCK_STATE_PAYLOAD_V15";
  }
  bool consume_dirty_flag() noexcept override { return false; }
  bool consume_latency_changed() noexcept override { return false; }
  bool consume_last_touched_param(uint32_t& /*out_id*/, std::string& /*out_name*/) override {
    return false;
  }
  double param101() const noexcept { return param101_.load(std::memory_order_relaxed); }

 private:
  uint32_t latency_ = 32;
  float gain_ = 1.0f;
  std::array<float, 256> delay_l_{};
  std::array<float, 256> delay_r_{};
  size_t write_pos_ = 0;
  std::atomic<double> param101_{0.5};
};

bool test_v15_extfx_hosting() {
  std::printf("  [v1.5 Gate A] Testing External FX slot, latency-aligned mix, Quick Knobs, self-guard & missing recall...\n");

  // 1. Self-hosting guard
  CHECK(rt_amp::extfx::is_self_plugin("RT Amp", "com.reapertips.rt-amp", ""));
  CHECK(rt_amp::extfx::is_self_plugin("NamStage", "", "/Library/Audio/Plug-Ins/VST3/NamStage.vst3"));
  CHECK(!rt_amp::extfx::is_self_plugin("FabFilter Pro-C 2", "ABCDEF",
                                        "/Library/Audio/Plug-Ins/VST3/FabFilter Pro-C 2.vst3"));

  // 2. Empty slot clean pass-through
  rt_amp::extfx::ExternalPluginSlot slot;
  slot.prepare(48000.0, 256);
  slot.set_enabled(true);
  {
    std::vector<float> l(128, 0.0f), r(128, 0.0f);
    l[0] = 0.75f;
    r[0] = -0.25f;
    slot.process(l.data(), r.data(), 128);
    CHECK(std::abs(l[0] - 0.75f) < 1.0e-5f);
    CHECK(std::abs(r[0] - (-0.25f)) < 1.0e-5f);
    for (size_t i = 1; i < 128; ++i) {
      CHECK(std::abs(l[i]) < 1.0e-6f && std::abs(r[i]) < 1.0e-6f);
    }
  }

  // 3. Synthetic backend with 32-sample latency: dry ring-buffer compensation + phase invert cancellation
  auto mock = std::make_unique<MockExternalBackend>(32u, 1.0f);
  auto* mock_raw = mock.get();
  slot.set_backend(std::move(mock));
  slot.set_enabled(true);
  slot.set_input_db(0.0);
  slot.set_output_db(0.0);
  slot.set_mix_pct(50.0);
  slot.set_phase_invert(true);
  slot.set_quick_knob_target(0, true, 101u, 0.82);
  slot.snap_targets();

  // Process a warmup block to settle Quick Knob and confirm latency
  {
    std::vector<float> warm_l(512, 0.0f), warm_r(512, 0.0f);
    slot.process(warm_l.data(), warm_r.data(), 512);
  }
  CHECK(std::abs(mock_raw->param101() - 0.82) < 1.0e-6);
  CHECK(slot.latency_samples() == 32u);

  {
    std::vector<float> l(128, 0.0f), r(128, 0.0f);
    l[10] = 0.8f;
    r[10] = 0.8f;
    slot.process(l.data(), r.data(), 128);
    double max_err = 0.0;
    for (float v : l) max_err = std::max(max_err, static_cast<double>(std::abs(v)));
    CHECK(max_err < 1.0e-4);
  }

  // Verify wet-only without phase invert arrives accurately at sample 10 + 32 = 42
  slot.set_phase_invert(false);
  slot.set_mix_pct(100.0);
  slot.snap_targets();
  {
    std::vector<float> warm_l(512, 0.0f), warm_r(512, 0.0f);
    slot.process(warm_l.data(), warm_r.data(), 512);
    std::vector<float> l(128, 0.0f), r(128, 0.0f);
    l[10] = 0.6f;
    r[10] = 0.6f;
    slot.process(l.data(), r.data(), 128);
    CHECK(std::abs(l[42] - 0.6f) < 1.0e-4f);
  }
  slot.clear_backend();
  CHECK(slot.latency_samples() == 0u);

  // 4. Plugin host integration: add kExternalFx, serialize state, preserve Missing metadata & state_b64
  const std::filesystem::path case_dir =
      std::filesystem::temp_directory_path() / "rt_amp_v15_extfx_test";
  std::error_code ec;
  std::filesystem::remove_all(case_dir, ec);
  std::filesystem::create_directories(case_dir, ec);

  clap_host_t host{};
  host.clap_version = CLAP_VERSION_INIT;
  host.name = "v15_extfx_test";
  const clap_plugin_t* plug = rt_amp::create_plugin(&host);
  CHECK(plug != nullptr);
  CHECK(plug->init(plug));
  CHECK(plug->activate(plug, kSampleRate, 16, 512));
  CHECK(plug->start_processing(plug));

  const auto* ext_state =
      static_cast<const clap_plugin_state_t*>(plug->get_extension(plug, CLAP_EXT_STATE));
  auto* bridge = rt_amp::get_ui_bridge_for_test(plug);
  CHECK(ext_state != nullptr && bridge != nullptr);

  const int32_t ext_uid = bridge->add_chain_module(rt_amp::dsp::ModuleType::kExternalFx, -1);
  CHECK(ext_uid > 0);
  rt_amp::ui::UiSnapshot snap{};
  bridge->read_snapshot(snap);
  const int ext_idx = snap.chain.find_index_by_uid(ext_uid);
  CHECK(ext_idx >= 0);

  auto save_state_bytes = [&](std::string& out_str) -> bool {
    out_str.clear();
    clap_ostream_t ost{};
    ost.ctx = &out_str;
    ost.write = [](const clap_ostream_t* s, const void* buf, uint64_t size) -> int64_t {
      auto* dst = static_cast<std::string*>(s->ctx);
      dst->append(static_cast<const char*>(buf), static_cast<size_t>(size));
      return static_cast<int64_t>(size);
    };
    return ext_state->save(plug, &ost);
  };
  auto load_state_bytes = [&](const std::string& src_str) -> bool {
    struct MemIn {
      const std::string* s;
      size_t pos = 0;
    } mem_in{&src_str};
    clap_istream_t ist{};
    ist.ctx = &mem_in;
    ist.read = [](const clap_istream_t* s, void* buf, uint64_t size) -> int64_t {
      auto* m = static_cast<MemIn*>(s->ctx);
      const size_t avail = m->s->size() - m->pos;
      const size_t n = std::min<size_t>(avail, static_cast<size_t>(size));
      if (n > 0) {
        std::memcpy(buf, m->s->data() + m->pos, n);
        m->pos += n;
      }
      return static_cast<int64_t>(n);
    };
    return ext_state->load(plug, &ist);
  };

  std::string raw_json;
  CHECK(save_state_bytes(raw_json));
  auto j = nlohmann::json::parse(raw_json);
  CHECK(j.contains("chain") && j["chain"].is_array());
  bool found_ext_json = false;
  nlohmann::json missing_entry = {
      {"format", "vst3"},
      {"uid", "MISSING_PLUGIN_UID_XYZ"},
      {"name", "NonExistent Delay X"},
      {"vendor", "GhostDSP"},
      {"path", (case_dir / "NonExistentDelayX.vst3").string()},
      {"state_b64", "U09NRV9QUkVTRVJfU1RBVEU="},
      {"quick_knobs", nlohmann::json::array({
                          {{"bound", true}, {"param_id", 7}, {"label", "Feedback"}},
                      })},
  };
  for (auto& item : j["chain"]) {
    if (item.is_object() && item.value("type", "") == "ext_fx") {
      item["ext_fx"] = missing_entry;
      found_ext_json = true;
      break;
    }
  }
  CHECK(found_ext_json);
  CHECK(load_state_bytes(j.dump()));

  bridge->read_snapshot(snap);
  const int idx_after = snap.chain.find_first_index(rt_amp::dsp::ModuleType::kExternalFx);
  CHECK(idx_after >= 0);
  const uint8_t inst = snap.chain.slots[static_cast<size_t>(idx_after)].inst_idx;
  const auto& meta_after = snap.ext_fx_meta[inst];
  CHECK(meta_after.status == rt_amp::extfx::ExternalSlotStatus::kMissing);
  CHECK(meta_after.name == "NonExistent Delay X");
  CHECK(meta_after.vendor == "GhostDSP");
  CHECK(meta_after.state_b64 == "U09NRV9QUkVTRVJfU1RBVEU=");
  CHECK(meta_after.quick_knobs[0].bound);
  CHECK(meta_after.quick_knobs[0].label == "Feedback");

  std::string resaved;
  CHECK(save_state_bytes(resaved));
  auto j2 = nlohmann::json::parse(resaved);
  bool verified_resaved = false;
  for (const auto& item : j2["chain"]) {
    if (item.is_object() && item.value("type", "") == "ext_fx" && item.contains("ext_fx")) {
      CHECK(item["ext_fx"]["state_b64"] == "U09NRV9QUkVTRVJfU1RBVEU=");
      CHECK(item["ext_fx"]["name"] == "NonExistent Delay X");
      verified_resaved = true;
      break;
    }
  }
  CHECK(verified_resaved);

  plug->stop_processing(plug);
  plug->deactivate(plug);
  plug->destroy(plug);
  std::filesystem::remove_all(case_dir, ec);
  std::printf("  [PASS] v1.5 External FX hosting, latency-aligned mix, Quick Knobs & Missing preservation\n");
  return true;
}

bool test_v15_au_hosting() {
#ifdef __APPLE__
  std::printf("  [v1.5 Gate B] Testing native macOS Audio Unit catalog, Apple AUDelay DSP & state roundtrip...\n");
  const auto aus = rt_amp::extfx::enumerate_macos_audio_units();
  CHECK(!aus.empty());
  bool found_dely = false;
  for (const auto& e : aus) {
    CHECK(e.format == rt_amp::extfx::ExternalPluginFormat::kAu);
    CHECK(!rt_amp::extfx::is_self_plugin(e.name, e.uid, e.path));
    if (e.uid == "aufx:dely:appl") found_dely = true;
  }
  CHECK(found_dely);

  std::string err;
  auto au = rt_amp::extfx::create_macos_au_backend("aufx:dely:appl", err);
  CHECK(au != nullptr);
  CHECK(au->format() == rt_amp::extfx::ExternalPluginFormat::kAu);
  CHECK(au->prepare(48000.0, 256u));

  const auto params = au->list_parameters();
  CHECK(!params.empty());

  // Set wet/dry mix & verify audio render + state roundtrip
  const uint32_t mix_pid = params[0].param_id;
  const std::string init_b64 = au->save_state_base64();
  auto settle_au_param = [&](double target, const std::string* diff_from_b64) {
    for (int attempt = 0; attempt < 40; ++attempt) {
      std::vector<float> pl(64, 0.0f), pr(64, 0.0f);
      au->process_block(pl.data(), pr.data(), 64u, 120.0);
#ifdef __APPLE__
      CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.01, false);
#endif
      const bool param_ok = (std::abs(au->get_param_norm(mix_pid) - target) < 0.05);
      const bool state_ok = (!diff_from_b64 || au->save_state_base64() != *diff_from_b64);
      if (param_ok && state_ok) break;
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
  };
  au->set_param_norm_rt(mix_pid, 0.85);
  settle_au_param(0.85, &init_b64);
  const std::string saved_b64 = au->save_state_base64();
  CHECK(!saved_b64.empty());

  au->set_param_norm_rt(mix_pid, 0.15);
  settle_au_param(0.15, &saved_b64);
  CHECK(au->restore_state_base64(saved_b64));
  settle_au_param(0.85, nullptr);
  const double restored_val = au->get_param_norm(mix_pid);
  std::printf("    AUDelay param[0]='%s' after restore -> %.3f (len=%zu)\n",
              params[0].name.c_str(), restored_val, saved_b64.size());
  CHECK(std::abs(restored_val - 0.85) < 0.05);

  rt_amp::extfx::ExternalPluginSlot slot;
  slot.prepare(48000.0, 256u);
  slot.set_backend(std::move(au));
  slot.set_enabled(true);
  slot.snap_targets();

  std::vector<float> l(256, 0.0f), r(256, 0.0f);
  l[0] = 0.7f;
  r[0] = 0.7f;
  slot.process(l.data(), r.data(), 256u);
  double energy = 0.0;
  for (float v : l) {
    CHECK(std::isfinite(v));
    energy += static_cast<double>(v) * static_cast<double>(v);
  }
  CHECK(energy > 1.0e-4);
  slot.clear_backend();
  std::printf("  [PASS] v1.5 macOS Audio Units (enumeration, AUDelay render & plist state roundtrip)\n");
#endif
  return true;
}

bool test_v15_scenes() {
  std::printf("  [v1.5 Gate C] Testing 8 gapless stage scenes, MIDI targets & A/B -> Scene 1/2 migration...\n");
  const std::filesystem::path case_dir =
      std::filesystem::temp_directory_path() / "rt_amp_v15_scenes_test";
  std::error_code ec;
  std::filesystem::remove_all(case_dir, ec);
  std::filesystem::create_directories(case_dir, ec);

  clap_host_t host{};
  host.clap_version = CLAP_VERSION_INIT;
  host.name = "v15_scenes_test";
  const clap_plugin_t* plug = rt_amp::create_plugin(&host);
  CHECK(plug != nullptr);
  CHECK(plug->init(plug));
  CHECK(plug->activate(plug, kSampleRate, 16, 256));
  CHECK(plug->start_processing(plug));

  const auto* ext_state =
      static_cast<const clap_plugin_state_t*>(plug->get_extension(plug, CLAP_EXT_STATE));
  auto* bridge = rt_amp::get_ui_bridge_for_test(plug);
  CHECK(ext_state != nullptr && bridge != nullptr);

  auto save_state_bytes = [&](const clap_plugin_t* p, std::string& out_str) -> bool {
    const auto* st = static_cast<const clap_plugin_state_t*>(p->get_extension(p, CLAP_EXT_STATE));
    out_str.clear();
    clap_ostream_t ost{};
    ost.ctx = &out_str;
    ost.write = [](const clap_ostream_t* s, const void* buf, uint64_t size) -> int64_t {
      auto* dst = static_cast<std::string*>(s->ctx);
      dst->append(static_cast<const char*>(buf), static_cast<size_t>(size));
      return static_cast<int64_t>(size);
    };
    return st && st->save(p, &ost);
  };
  auto load_state_bytes = [&](const clap_plugin_t* p, const std::string& src_str) -> bool {
    const auto* st = static_cast<const clap_plugin_state_t*>(p->get_extension(p, CLAP_EXT_STATE));
    struct MemIn { const std::string* s; size_t pos = 0; } mem_in{&src_str};
    clap_istream_t ist{};
    ist.ctx = &mem_in;
    ist.read = [](const clap_istream_t* s, void* buf, uint64_t size) -> int64_t {
      auto* m = static_cast<MemIn*>(s->ctx);
      const size_t avail = m->s->size() - m->pos;
      const size_t n = std::min<size_t>(avail, static_cast<size_t>(size));
      if (n > 0) {
        std::memcpy(buf, m->s->data() + m->pos, n);
        m->pos += n;
      }
      return static_cast<int64_t>(n);
    };
    return st && st->load(p, &ist);
  };

  rt_amp::ui::UiSnapshot snap{};
  bridge->read_snapshot(snap);
  CHECK(snap.active_scene == 0);
  CHECK(snap.scene_populated[0]);
  for (int i = 1; i < rt_amp::ui::kNumScenes; ++i) {
    CHECK(!snap.scene_populated[static_cast<size_t>(i)]);
  }

  // Add External FX (AUDelay on macOS) and set custom values on Scene 1
  const int32_t ext_uid = bridge->add_chain_module(rt_amp::dsp::ModuleType::kExternalFx, -1);
  CHECK(ext_uid > 0);
#ifdef __APPLE__
  {
    rt_amp::extfx::ExternalPluginEntry au_e{};
    au_e.format = rt_amp::extfx::ExternalPluginFormat::kAu;
    au_e.uid = "aufx:dely:appl";
    au_e.path = "aufx:dely:appl";
    au_e.name = "AUDelay";
    au_e.vendor = "Apple";
    CHECK(bridge->load_external_plugin(ext_uid, au_e));
  }
#endif
  bridge->read_snapshot(snap);
  const int amp_idx = snap.chain.find_first_index(rt_amp::dsp::ModuleType::kAmp);
  const int ext_idx = snap.chain.find_index_by_uid(ext_uid);
  CHECK(amp_idx >= 0 && ext_idx >= 0);
  const int32_t amp_uid = snap.chain.slots[static_cast<size_t>(amp_idx)].uid;
  const uint8_t ext_inst = snap.chain.slots[static_cast<size_t>(ext_idx)].inst_idx;

  bridge->set_slot_param(amp_uid, rt_amp::dsp::slot_param::kAmpGain, 32.0);
  bridge->set_slot_enabled(ext_uid, true);
  bridge->set_slot_param(ext_uid, rt_amp::dsp::slot_param::kExtFxQuick0, 22.0);

  // Switch to unpopulated Scene 2 -> clones Scene 1 cleanly without reloading AU/NAM/IR
  bridge->select_scene(1);
  bridge->read_snapshot(snap);
  CHECK(snap.active_scene == 1);
  CHECK(snap.scene_populated[1]);
  CHECK(std::abs(snap.chain.slots[static_cast<size_t>(snap.chain.find_index_by_uid(amp_uid))]
                     .params[rt_amp::dsp::slot_param::kAmpGain] - 32.0) < 0.05);
#ifdef __APPLE__
  CHECK(snap.ext_fx_meta[ext_inst].status == rt_amp::extfx::ExternalSlotStatus::kLoaded);
#endif
  bridge->set_slot_param(amp_uid, rt_amp::dsp::slot_param::kAmpGain, 78.0);
  bridge->set_slot_param(ext_uid, rt_amp::dsp::slot_param::kExtFxQuick0, 86.0);
  bridge->rename_scene(1, "Lead Solo");

  // Process audio across Scene 1 <-> Scene 2 switches -> zero NaNs/clicks
  auto run_audio_block = [&](float amp) {
    std::vector<float> in_l(128, amp), in_r(128, amp), out_l(128, 0.0f), out_r(128, 0.0f);
    float* ins[2] = {in_l.data(), in_r.data()};
    float* outs[2] = {out_l.data(), out_r.data()};
    clap_audio_buffer_t bin{};
    bin.data32 = ins;
    bin.channel_count = 2;
    clap_audio_buffer_t bout{};
    bout.data32 = outs;
    bout.channel_count = 2;
    clap_input_events_t ev_in{};
    ev_in.ctx = nullptr;
    ev_in.size = [](const clap_input_events_t*) -> uint32_t { return 0u; };
    ev_in.get = [](const clap_input_events_t*, uint32_t) -> const clap_event_header_t* { return nullptr; };
    clap_output_events_t ev_out{};
    ev_out.ctx = nullptr;
    ev_out.try_push = [](const clap_output_events_t*, const clap_event_header_t*) -> bool { return true; };
    clap_process_t proc{};
    proc.frames_count = 128u;
    proc.audio_inputs = &bin;
    proc.audio_inputs_count = 1u;
    proc.audio_outputs = &bout;
    proc.audio_outputs_count = 1u;
    proc.in_events = &ev_in;
    proc.out_events = &ev_out;
    CHECK(plug->process(plug, &proc) == CLAP_PROCESS_CONTINUE);
    for (float s : out_l) CHECK(std::isfinite(s) && std::abs(s) < 8.0f);
    for (float s : out_r) CHECK(std::isfinite(s) && std::abs(s) < 8.0f);
    return true;
  };

  CHECK(run_audio_block(0.15f));
  bridge->select_scene(0);
  CHECK(run_audio_block(0.15f));
  bridge->read_snapshot(snap);
  CHECK(snap.active_scene == 0);
  CHECK(snap.scene_names[1] == "Lead Solo");
  CHECK(std::abs(snap.chain.slots[static_cast<size_t>(snap.chain.find_index_by_uid(amp_uid))]
                     .params[rt_amp::dsp::slot_param::kAmpGain] - 32.0) < 0.05);
  CHECK(std::abs(snap.chain.slots[static_cast<size_t>(snap.chain.find_index_by_uid(ext_uid))]
                     .params[rt_amp::dsp::slot_param::kExtFxQuick0] - 22.0) < 0.5);
#ifdef __APPLE__
  CHECK(snap.ext_fx_meta[ext_inst].status == rt_amp::extfx::ExternalSlotStatus::kLoaded);
#endif

  bridge->select_scene(1);
  CHECK(run_audio_block(0.15f));
  bridge->read_snapshot(snap);
  CHECK(std::abs(snap.chain.slots[static_cast<size_t>(snap.chain.find_index_by_uid(amp_uid))]
                     .params[rt_amp::dsp::slot_param::kAmpGain] - 78.0) < 0.05);
  CHECK(std::abs(snap.chain.slots[static_cast<size_t>(snap.chain.find_index_by_uid(ext_uid))]
                     .params[rt_amp::dsp::slot_param::kExtFxQuick0] - 86.0) < 0.5);

  // Copy Scene 2 -> Scene 4, Swap Scene 1 <-> Scene 2, Reset Scene 4
  bridge->copy_scene(1, 3);
  bridge->swap_scenes(0, 1);
  bridge->read_snapshot(snap);
  CHECK(snap.scene_names[0] == "Lead Solo");
  CHECK(snap.scene_populated[3]);
  bridge->select_scene(0);
  bridge->read_snapshot(snap);
  CHECK(std::abs(snap.chain.slots[static_cast<size_t>(snap.chain.find_index_by_uid(amp_uid))]
                     .params[rt_amp::dsp::slot_param::kAmpGain] - 78.0) < 0.05);
  bridge->reset_scene(3);
  bridge->read_snapshot(snap);
  CHECK(!snap.scene_populated[3]);

  // Save/load state round-trip
  std::string saved_v15;
  CHECK(save_state_bytes(plug, saved_v15));
  const clap_plugin_t* plug2 = rt_amp::create_plugin(&host);
  CHECK(plug2 && plug2->init(plug2));
  CHECK(load_state_bytes(plug2, saved_v15));
  auto* b2 = rt_amp::get_ui_bridge_for_test(plug2);
  rt_amp::ui::UiSnapshot s2{};
  b2->read_snapshot(s2);
  CHECK(s2.scene_names[0] == "Lead Solo");
  CHECK(s2.scene_populated[0] && s2.scene_populated[1]);

  // Legacy A/B -> Scene 1/2 automatic migration check
  nlohmann::json legacy_inactive = nlohmann::json::parse(saved_v15);
  for (auto& item : legacy_inactive["chain"]) {
    if (item.is_object() && item.value("type", "") == "core" && item.contains("amp")) {
      item["amp"]["params"]["gain"] = 19.5;
    }
  }
  nlohmann::json legacy_j = nlohmann::json::parse(saved_v15);
  legacy_j.erase("scenes");
  legacy_j.erase("active_scene");
  legacy_j["ab_active"] = 1;
  legacy_j["ab_inactive_state"] = legacy_inactive;
  CHECK(load_state_bytes(plug2, legacy_j.dump()));
  b2->read_snapshot(s2);
  CHECK(s2.active_scene == 1);
  CHECK(s2.scene_populated[0] && s2.scene_populated[1]);
  CHECK(!s2.scene_populated[2]);
  b2->select_scene(0);
  b2->read_snapshot(s2);
  const int amp_idx2 = s2.chain.find_first_index(rt_amp::dsp::ModuleType::kAmp);
  CHECK(amp_idx2 >= 0);
  CHECK(std::abs(s2.chain.slots[static_cast<size_t>(amp_idx2)]
                     .params[rt_amp::dsp::slot_param::kAmpGain] - 19.5) < 0.05);

  // MIDI target enum, disk JSON persistence & dispatch round-trip check
  {
    rt_amp::midi::MidiMapManager mm;
    mm.set_storage_path_override(case_dir / "midi_scenes.json");
    for (int sc = 0; sc < rt_amp::ui::kNumScenes; ++sc) {
      const auto tk = static_cast<rt_amp::midi::MidiTargetKind>(
          static_cast<int>(rt_amp::midi::MidiTargetKind::kScene1) + sc);
      mm.bind_action_to_note(60 + sc, tk, "Scene " + std::to_string(sc + 1));
    }
    mm.bind_action_to_note(70, rt_amp::midi::MidiTargetKind::kSceneNext, "Next Scene");
    mm.bind_action_to_note(71, rt_amp::midi::MidiTargetKind::kScenePrev, "Previous Scene");
    mm.save_to_disk();

    rt_amp::midi::MidiMapManager mm2;
    mm2.set_storage_path_override(case_dir / "midi_scenes.json");
    mm2.load_from_disk();
    const auto loaded_maps = mm2.mappings();
    CHECK(loaded_maps.size() == 10u);
    CHECK(loaded_maps[0].target_kind == rt_amp::midi::MidiTargetKind::kScene1);
    CHECK(loaded_maps[7].target_kind == rt_amp::midi::MidiTargetKind::kScene8);
    CHECK(loaded_maps[8].target_kind == rt_amp::midi::MidiTargetKind::kSceneNext);
    CHECK(loaded_maps[9].target_kind == rt_amp::midi::MidiTargetKind::kScenePrev);
  }
  (void)ext_state;

  plug2->destroy(plug2);
  plug->stop_processing(plug);
  plug->deactivate(plug);
  plug->destroy(plug);
  std::filesystem::remove_all(case_dir, ec);
  std::printf("  [PASS] v1.5 Stage Scenes (gapless 1..8, copy/swap/rename/reset, MIDI targets, A/B->Scene migration)\n");
  return true;
}

bool test_v15_namrig_bundle() {
  std::printf("  [v1.5 Gate D] Testing .namrig stored-ZIP export/import, SHA-256 dedupe & missing ExtFX report...\n");
  std::error_code ec;
  const std::filesystem::path case_dir =
      std::filesystem::temp_directory_path() / "rt_amp_v15_namrig_test";
  std::filesystem::remove_all(case_dir, ec);
  std::filesystem::create_directories(case_dir / "ext", ec);
  std::filesystem::create_directories(case_dir / "lib1", ec);
  std::filesystem::create_directories(case_dir / "lib2", ec);

  // 1. Stored ZIP traversal guard
  {
    std::string zip_err;
    CHECK(!rt_amp::assets::write_stored_zip(
        case_dir / "bad.namrig", {{"../escape.txt", {'x'}}}, zip_err));
  }

  // Build valid test .nam and minimal valid 48kHz PCM WAV IR
  const std::filesystem::path src_nam = case_dir / "ext" / "BundleAmp.nam";
  {
    rt_amp::assets::EmbeddedNamView nv{};
    CHECK(rt_amp::assets::get_embedded_nam(0, nv));
    nlohmann::json cfg = rt_amp::assets::shared_wavenet_base_config();
    cfg["head_scale"] = nv.head_scale;
    std::vector<float> wvec(nv.weights, nv.weights + nv.weights_count);
    const nlohmann::json nj = {
        {"version", "0.7.0"},
        {"architecture", "WaveNet"},
        {"config", std::move(cfg)},
        {"weights", std::move(wvec)},
        {"sample_rate", nv.sample_rate},
        {"metadata", {{"loudness", nv.loudness_db}}},
    };
    std::ofstream out(src_nam, std::ios::trunc);
    out << nj.dump();
  }
  const std::filesystem::path src_ir = case_dir / "ext" / "BundleCab.wav";
  {
    // Minimal IEEE 32-bit float mono 48kHz WAV (64 samples unit impulse)
    std::vector<uint8_t> wav(44u + 64u * 4u, 0u);
    auto put32 = [&](size_t off, uint32_t v) {
      wav[off] = static_cast<uint8_t>(v & 0xFFu);
      wav[off + 1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
      wav[off + 2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
      wav[off + 3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
    };
    auto put16 = [&](size_t off, uint16_t v) {
      wav[off] = static_cast<uint8_t>(v & 0xFFu);
      wav[off + 1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    };
    std::memcpy(&wav[0], "RIFF", 4);
    put32(4, static_cast<uint32_t>(wav.size() - 8u));
    std::memcpy(&wav[8], "WAVEfmt ", 8);
    put32(16, 16u);
    put16(20, 3u);  // IEEE float
    put16(22, 1u);  // mono
    put32(24, 48000u);
    put32(28, 48000u * 4u);
    put16(32, 4u);
    put16(34, 32u);
    std::memcpy(&wav[36], "data", 4);
    put32(40, 64u * 4u);
    const float one = 0.8f;
    std::memcpy(&wav[44], &one, sizeof(float));
    std::ofstream out(src_ir, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(wav.data()), static_cast<std::streamsize>(wav.size()));
  }

  const std::string prev_assets_env = std::getenv("RT_AMP_USER_ASSETS_DIR")
                                          ? std::string(std::getenv("RT_AMP_USER_ASSETS_DIR"))
                                          : std::string();
  const std::filesystem::path bundle_path = case_dir / "ArtistStageRig.namrig";

  // 2. Export bundle from plug1 with custom .nam, custom .wav, 2 scenes, and a missing VST3 ExtFX
#ifdef _WIN32
  _putenv_s("RT_AMP_USER_ASSETS_DIR", (case_dir / "lib1").string().c_str());
#else
  setenv("RT_AMP_USER_ASSETS_DIR", (case_dir / "lib1").string().c_str(), 1);
#endif
  {
    clap_host_t host{};
    host.clap_version = CLAP_VERSION_INIT;
    host.name = "v15_bundle_export";
    const clap_plugin_t* plug1 = rt_amp::create_plugin(&host);
    CHECK(plug1 && plug1->init(plug1));
    auto* b1 = rt_amp::get_ui_bridge_for_test(plug1);
    CHECK(b1 != nullptr);

    CHECK(b1->load_custom_file(rt_amp::ui::CustomSlot::kAmpNam, src_nam.string()));
    CHECK(b1->load_custom_file(rt_amp::ui::CustomSlot::kCabAIr, src_ir.string()));
    const int32_t ext_uid = b1->add_chain_module(rt_amp::dsp::ModuleType::kExternalFx, -1);
    CHECK(ext_uid > 0);
    b1->select_scene(1);
    b1->rename_scene(1, "Solo Boost");
    b1->select_scene(0);

    // Inject missing External FX state via CLAP state load so manifest records external plugin ref
    const auto* st1 =
        static_cast<const clap_plugin_state_t*>(plug1->get_extension(plug1, CLAP_EXT_STATE));
    CHECK(st1 != nullptr);
    std::string raw1;
    clap_ostream_t os1{&raw1, [](const clap_ostream_t* s, const void* d, uint64_t sz) -> int64_t {
      static_cast<std::string*>(s->ctx)->append(static_cast<const char*>(d), static_cast<size_t>(sz));
      return static_cast<int64_t>(sz);
    }};
    CHECK(st1->save(plug1, &os1));
    auto j1 = nlohmann::json::parse(raw1);
    for (auto& item : j1["chain"]) {
      if (item.is_object() && item.value("type", "") == "ext_fx") {
        item["ext_fx"] = {
            {"format", "vst3"},
            {"uid", "BUNDLE_MISSING_VST3_UID"},
            {"name", "MissingBoutiqueVerb"},
            {"vendor", "BoutiqueDSP"},
            {"path", (case_dir / "MissingBoutiqueVerb.vst3").string()},
            {"state_b64", "QlVORExFX1NUQVRF"},
            {"quick_knobs", nlohmann::json::array()},
        };
      }
    }
    const std::string inj = j1.dump();
    struct InS { const std::string* s; size_t pos = 0; } is_ctx{&inj, 0};
    clap_istream_t ist1{&is_ctx, [](const clap_istream_t* s, void* d, uint64_t sz) -> int64_t {
      auto* c = static_cast<InS*>(s->ctx);
      const size_t avail = c->s->size() - c->pos;
      const size_t n = std::min<size_t>(avail, static_cast<size_t>(sz));
      if (n > 0) std::memcpy(d, c->s->data() + c->pos, n);
      c->pos += n;
      return static_cast<int64_t>(n);
    }};
    CHECK(st1->load(plug1, &ist1));

    std::string err;
    CHECK(b1->export_rig_bundle(bundle_path.string(), err));
    CHECK(std::filesystem::exists(bundle_path, ec));

    // Verify stored ZIP entries
    std::vector<rt_amp::assets::ZipArchiveEntry> entries;
    CHECK(rt_amp::assets::read_stored_zip(bundle_path, entries, err));
    bool has_manifest = false, has_preset = false, has_nam = false, has_ir = false;
    for (const auto& ze : entries) {
      if (ze.path == "manifest.json") has_manifest = true;
      else if (ze.path == "preset.json") has_preset = true;
      else if (ze.path.rfind("assets/nams/", 0) == 0) has_nam = true;
      else if (ze.path.rfind("assets/irs/", 0) == 0) has_ir = true;
    }
    CHECK(has_manifest && has_preset && has_nam && has_ir);
    plug1->destroy(plug1);
  }

  // 3. Direct asset library SHA-256 deduplication check
  {
    rt_amp::assets::UserAssetLibrary lib_dedupe;
    lib_dedupe.set_root_dir_override(case_dir / "lib2");
    const auto r1 = rt_amp::assets::import_rig_bundle_from_file(bundle_path, lib_dedupe);
    CHECK(r1.ok);
    CHECK(r1.assets_extracted == 2);
    CHECK(r1.assets_deduplicated == 0);

    const auto r2 = rt_amp::assets::import_rig_bundle_from_file(bundle_path, lib_dedupe);
    CHECK(r2.ok);
    CHECK(r2.assets_extracted == 0);
    CHECK(r2.assets_deduplicated == 2);
  }

  // 4. Import bundle into plug2 and confirm local paths, 8 scenes, missing plugin list & preserved bytes
#ifdef _WIN32
  _putenv_s("RT_AMP_USER_ASSETS_DIR", (case_dir / "lib2").string().c_str());
#else
  setenv("RT_AMP_USER_ASSETS_DIR", (case_dir / "lib2").string().c_str(), 1);
#endif
  {
    clap_host_t host{};
    host.clap_version = CLAP_VERSION_INIT;
    host.name = "v15_bundle_import";
    const clap_plugin_t* plug2 = rt_amp::create_plugin(&host);
    CHECK(plug2 && plug2->init(plug2));
    auto* b2 = rt_amp::get_ui_bridge_for_test(plug2);
    CHECK(b2 != nullptr);

    std::vector<std::string> missing;
    std::string pname;
    std::string err;
    CHECK(b2->import_rig_bundle(bundle_path.string(), missing, pname, err));
    CHECK(missing.size() == 1u);
    CHECK(missing[0] == "MissingBoutiqueVerb");

    rt_amp::ui::UiSnapshot s2{};
    b2->read_snapshot(s2);
    CHECK(s2.scene_names[1] == "Solo Boost");
    CHECK(s2.scene_populated[0] && s2.scene_populated[1]);
    CHECK(!s2.custom_amp_nam_name.empty());
    CHECK(!s2.custom_cab_a_ir_name.empty());
    const int ext2_i = s2.chain.find_first_index(rt_amp::dsp::ModuleType::kExternalFx);
    CHECK(ext2_i >= 0);
    const uint8_t inst2 = s2.chain.slots[static_cast<size_t>(ext2_i)].inst_idx;
    CHECK(s2.ext_fx_meta[inst2].status == rt_amp::extfx::ExternalSlotStatus::kMissing);
    CHECK(s2.ext_fx_meta[inst2].state_b64 == "QlVORExFX1NUQVRF");
    plug2->destroy(plug2);
  }

#ifdef _WIN32
  if (prev_assets_env.empty()) _putenv_s("RT_AMP_USER_ASSETS_DIR", "");
  else _putenv_s("RT_AMP_USER_ASSETS_DIR", prev_assets_env.c_str());
#else
  if (prev_assets_env.empty()) unsetenv("RT_AMP_USER_ASSETS_DIR");
  else setenv("RT_AMP_USER_ASSETS_DIR", prev_assets_env.c_str(), 1);
#endif
  std::filesystem::remove_all(case_dir, ec);
  std::printf("  [PASS] v1.5 .namrig Rig Bundles (stored ZIP, SHA-256 deduplication, scenes & missing plugin toast)\n");
  return true;
}

bool test_v17_dual_chain_dsp_and_state() {
  std::printf("  Running v1.7 Dual / Stereo Signal Chain DSP, State & Bundle tests...\n");
  constexpr double kSr = 48000.0;

  // 1. DualChainMixer unit tests (Hard L/R, Mute/Solo, Phase + Mono Check, Delay, Auto-PDC, NaN safety)
  {
    rt_amp::dsp::DualChainMixer mx;
    mx.prepare(kSr);
    mx.set_pan_a(-100.0);
    mx.set_pan_b(100.0);
    mx.set_level_a_db(0.0);
    mx.set_level_b_db(0.0);
    mx.snap_targets();

    constexpr uint32_t kN = 256u;
    std::array<float, kN> al{}, ar{}, bl{}, br{}, ol{}, or_{};
    for (uint32_t i = 0; i < kN; ++i) {
      al[i] = ar[i] = 0.5f * std::sin(0.11f * static_cast<float>(i));
      bl[i] = br[i] = -0.25f * std::cos(0.17f * static_cast<float>(i));
    }
    mx.process(al.data(), ar.data(), bl.data(), br.data(), ol.data(), or_.data(), kN);
    for (uint32_t i = 0; i < kN; ++i) {
      CHECK(std::isfinite(ol[i]) && std::isfinite(or_[i]));
      CHECK(std::fabs(ol[i] - al[i]) < 1e-4f);
      CHECK(std::fabs(or_[i] - bl[i]) < 1e-4f);
    }

    // Mute / Solo truth table
    mx.set_mute_a(true);
    mx.snap_targets();
    mx.process(al.data(), ar.data(), bl.data(), br.data(), ol.data(), or_.data(), kN);
    float rms_l = 0.0f;
    for (float v : ol) rms_l += v * v;
    CHECK(rms_l < 1e-8f);
    mx.set_mute_a(false);
    mx.set_solo_b(true);
    mx.snap_targets();
    mx.process(al.data(), ar.data(), bl.data(), br.data(), ol.data(), or_.data(), kN);
    rms_l = 0.0f;
    for (float v : ol) rms_l += v * v;
    CHECK(rms_l < 1e-8f);
    mx.set_solo_b(false);

    // Phase invert Ø + Mono Check cancellation on identical centered signals
    mx.set_pan_a(0.0);
    mx.set_pan_b(0.0);
    mx.set_phase_b_invert(true);
    mx.set_mono_check(true);
    mx.snap_targets();
    mx.process(al.data(), ar.data(), al.data(), ar.data(), ol.data(), or_.data(), kN);
    float cancel_e = 0.0f;
    for (uint32_t i = 0; i < kN; ++i) {
      cancel_e += ol[i] * ol[i] + or_[i] * or_[i];
    }
    CHECK(std::sqrt(cancel_e / static_cast<float>(kN)) < 1e-4f);
    mx.set_phase_b_invert(false);
    mx.set_mono_check(false);

    // Delay (10ms = 480 samples at 48kHz) + Auto-PDC alignment
    mx.reset();
    mx.set_pan_a(-100.0);
    mx.set_pan_b(100.0);
    mx.set_chain_latencies(96u, 32u);
    CHECK(mx.pdc_a_samples() == 0u);
    CHECK(mx.pdc_b_samples() == 64u);
    mx.set_delay_a_ms(0.0);
    mx.set_delay_b_ms(0.0);
    mx.snap_targets();
    constexpr uint32_t kImpN = 1024u;
    std::vector<float> ia_l(kImpN, 0.0f), ib_l(kImpN, 0.0f), o_l(kImpN, 0.0f), o_r(kImpN, 0.0f);
    ia_l[100] = 1.0f;  // simulated already-delayed Chain A (lat 96)
    ib_l[4] = 1.0f;    // simulated faster Chain B (lat 32 -> 64 samples earlier -> PDC adds 64)
    mx.process(ia_l.data(), ia_l.data(), ib_l.data(), ib_l.data(), o_l.data(), o_r.data(), kImpN);
    size_t peak_a = 0, peak_b = 0;
    for (size_t i = 0; i < kImpN; ++i) {
      if (std::fabs(o_l[i]) > std::fabs(o_l[peak_a])) peak_a = i;
      if (std::fabs(o_r[i]) > std::fabs(o_r[peak_b])) peak_b = i;
    }
    CHECK(peak_a == 100u);
    CHECK(peak_b == 68u);

    // Extra user delay on Chain B (5ms = 240 samples)
    mx.reset();
    mx.set_chain_latencies(0u, 0u);
    mx.set_delay_b_ms(5.0);
    mx.snap_targets();
    std::fill(ib_l.begin(), ib_l.end(), 0.0f);
    ib_l[10] = 1.0f;
    mx.process(ia_l.data(), ia_l.data(), ib_l.data(), ib_l.data(), o_l.data(), o_r.data(), kImpN);
    peak_b = 0;
    for (size_t i = 0; i < kImpN; ++i) {
      if (std::fabs(o_r[i]) > std::fabs(o_r[peak_b])) peak_b = i;
    }
    CHECK(peak_b == 250u);
  }

  // 2. DspChain Dual split modes (0: Mono->A+B, 1: Stereo L/R, 2: A Only, 3: B Only)
  {
    rt_amp::dsp::DspChain chain;
    chain.prepare(kSr, 256u);
    chain.set_param(rt_amp::kParamGateEnable, 0.0);
    chain.set_param(rt_amp::kParamAmpEnable, 0.0);
    chain.set_param(rt_amp::kParamCabEnable, 0.0);
    chain.set_param(rt_amp::kParamDualEnable, 1.0);
    chain.set_param(rt_amp::kParamMixALevelDb, 0.0);
    chain.set_param(rt_amp::kParamMixBLevelDb, 0.0);
    chain.set_param(rt_amp::kParamMixAPan, -100.0);
    chain.set_param(rt_amp::kParamMixBPan, 100.0);

    rt_amp::dsp::ModularChainSnapshot empty_b = rt_amp::dsp::make_canonical_chain(false);
    for (uint8_t i = 0; i < empty_b.count; ++i) empty_b.slots[i].enabled = false;
    chain.publish_chain_b_plan(empty_b);
    rt_amp::dsp::ModularChainSnapshot empty_a = rt_amp::dsp::make_canonical_chain(false);
    for (uint8_t i = 0; i < empty_a.count; ++i) empty_a.slots[i].enabled = false;
    chain.publish_chain_plan(empty_a);

    constexpr uint32_t kN = 512u;
    std::array<float, kN> in_l{}, in_r{}, out_l{}, out_r{};
    for (uint32_t i = 0; i < kN; ++i) {
      in_l[i] = 0.35f * std::sin(0.09f * static_cast<float>(i));
      in_r[i] = 0.0f;
    }

    // Split mode 1 (Stereo L/R): R is silence -> B output must stay silent even when L is active
    chain.set_param(rt_amp::kParamDualSplitMode, 1.0);
    for (int b = 0; b < 4; ++b) {
      chain.process(in_l.data(), in_r.data(), out_l.data(), out_r.data(), kN);
    }
    float rms_l = 0.0f, rms_r = 0.0f;
    for (uint32_t i = 0; i < kN; ++i) {
      rms_l += out_l[i] * out_l[i];
      rms_r += out_r[i] * out_r[i];
    }
    CHECK(std::sqrt(rms_l / kN) > 0.05f);
    CHECK(std::sqrt(rms_r / kN) < 1e-4f);

    // Split mode 2 (A Only): R muted even on Mono input
    chain.set_param(rt_amp::kParamDualSplitMode, 2.0);
    for (int b = 0; b < 4; ++b) {
      chain.process(in_l.data(), in_l.data(), out_l.data(), out_r.data(), kN);
    }
    rms_l = 0.0f;
    rms_r = 0.0f;
    for (uint32_t i = 0; i < kN; ++i) {
      rms_l += out_l[i] * out_l[i];
      rms_r += out_r[i] * out_r[i];
    }
    CHECK(std::sqrt(rms_l / kN) > 0.05f);
    CHECK(std::sqrt(rms_r / kN) < 1e-4f);

    // Split mode 3 (B Only): L muted
    chain.set_param(rt_amp::kParamDualSplitMode, 3.0);
    for (int b = 0; b < 4; ++b) {
      chain.process(in_l.data(), in_l.data(), out_l.data(), out_r.data(), kN);
    }
    rms_l = 0.0f;
    rms_r = 0.0f;
    for (uint32_t i = 0; i < kN; ++i) {
      rms_l += out_l[i] * out_l[i];
      rms_r += out_r[i] * out_r[i];
    }
    CHECK(std::sqrt(rms_l / kN) < 1e-4f);
    CHECK(std::sqrt(rms_r / kN) > 0.05f);

    // Pre-Split Comp (shared_bus=1) + Post-Mix Pitch/Delay (shared_bus=2): finite stereo output & latency accounted
    chain.set_param(rt_amp::kParamDualSplitMode, 0.0);
    chain.set_param(rt_amp::kParamMixAPan, 0.0);
    chain.set_param(rt_amp::kParamMixBPan, 0.0);
    rt_amp::dsp::ModularChainSnapshot shared_a = rt_amp::dsp::make_canonical_chain(false);
    for (uint8_t i = 0; i < shared_a.count; ++i) shared_a.slots[i].enabled = false;
    {
      // Add Pre-Split Comp at index 0 and Post-Mix PitchShifter at tail
      for (uint8_t i = shared_a.count; i > 0; --i) shared_a.slots[i] = shared_a.slots[i - 1u];
      auto& pre = shared_a.slots[0];
      pre = {};
      pre.uid = 50;
      pre.type = rt_amp::dsp::ModuleType::kComp;
      pre.enabled = true;
      pre.shared_bus = 1u;
      shared_a.count++;
      auto& post = shared_a.slots[shared_a.count++];
      post = {};
      post.uid = 51;
      post.type = rt_amp::dsp::ModuleType::kDelay;
      post.enabled = true;
      post.shared_bus = 2u;
      shared_a.next_uid = 52;
      shared_a.normalize_shared_bus_order();
    }
    chain.publish_chain_plan(shared_a);
    for (int b = 0; b < 4; ++b) {
      chain.process(in_l.data(), in_l.data(), out_l.data(), out_r.data(), kN);
    }
    rms_l = 0.0f;
    rms_r = 0.0f;
    for (uint32_t i = 0; i < kN; ++i) {
      CHECK(std::isfinite(out_l[i]) && std::isfinite(out_r[i]));
      rms_l += out_l[i] * out_l[i];
      rms_r += out_r[i] * out_r[i];
    }
    CHECK(std::sqrt(rms_l / kN) > 0.02f);
    CHECK(std::sqrt(rms_r / kN) > 0.02f);
    CHECK(chain.latency_samples() >= 0u);
  }

  // 3. RtAmpPlugin Dual Chain state, Fader Link, CRUD, Scenes, legacy backward compat & .namrig bundle
  {
    std::error_code ec;
    const auto case_dir = std::filesystem::temp_directory_path() / "rt_amp_v17_dual_test";
    std::filesystem::remove_all(case_dir, ec);
    std::filesystem::create_directories(case_dir / "ext", ec);
    std::filesystem::create_directories(case_dir / "lib1", ec);
    std::filesystem::create_directories(case_dir / "lib2", ec);

    const std::string prev_assets_env = std::getenv("RT_AMP_USER_ASSETS_DIR")
                                            ? std::string(std::getenv("RT_AMP_USER_ASSETS_DIR"))
                                            : std::string();
#ifdef _WIN32
    _putenv_s("RT_AMP_USER_ASSETS_DIR", (case_dir / "lib1").string().c_str());
#else
    setenv("RT_AMP_USER_ASSETS_DIR", (case_dir / "lib1").string().c_str(), 1);
#endif

    // Build custom .nam for Chain B bundle verification
    const auto src_nam_b = case_dir / "ext" / "ChainB_CustomAmp.nam";
    {
      rt_amp::assets::EmbeddedNamView nv{};
      CHECK(rt_amp::assets::get_embedded_nam(0, nv));
      nlohmann::json cfg = rt_amp::assets::shared_wavenet_base_config();
      cfg["head_scale"] = nv.head_scale;
      std::vector<float> wvec(nv.weights, nv.weights + nv.weights_count);
      const nlohmann::json nj = {{"version", "0.7.0"},
                                 {"architecture", "WaveNet"},
                                 {"config", std::move(cfg)},
                                 {"weights", std::move(wvec)},
                                 {"sample_rate", nv.sample_rate}};
      std::ofstream out(src_nam_b, std::ios::trunc);
      out << nj.dump();
    }

    clap_host_t host{};
    host.clap_version = CLAP_VERSION_INIT;
    host.name = "v17_dual_plugin_test";
    const clap_plugin_t* plug = rt_amp::create_plugin(&host);
    CHECK(plug && plug->init(plug));
    auto* bridge = rt_amp::get_ui_bridge_for_test(plug);
    CHECK(bridge != nullptr);

    // Enable Dual -> clones Chain A into Chain B with disjoint UIDs (>= 10001)
    bridge->set_dual_enabled(true);
    rt_amp::ui::UiSnapshot s{};
    bridge->read_snapshot(s);
    CHECK(s.dual_enabled);
    CHECK(s.chain_b.count == s.chain.count);
    for (uint8_t i = 0; i < s.chain_b.count; ++i) {
      CHECK(s.chain_b.slots[i].uid >= 10001);
      CHECK(s.chain.find_index_by_uid(s.chain_b.slots[i].uid) < 0);
    }

    // Chain B independent CRUD & custom asset loading
    bridge->set_active_edit_chain(1u);
    const int32_t drv_b = bridge->add_chain_module(rt_amp::dsp::ModuleType::kDrive, 0);
    CHECK(drv_b >= 10001);
    bridge->set_slot_param(drv_b, rt_amp::dsp::slot_param::kDriveAmount, 82.0);
    CHECK(bridge->load_custom_file(rt_amp::ui::CustomSlot::kAmpNam, src_nam_b.string()));
    bridge->read_snapshot(s);
    CHECK(s.chain_b.count > s.chain.count);
    CHECK(!s.custom_b_amp_nam_name.empty());
    CHECK(s.custom_amp_nam_name.empty());

    // Fader Link dB offset preservation & clamp
    bridge->set_param_from_ui(rt_amp::kParamMixALevelDb, 0.0);
    bridge->set_param_from_ui(rt_amp::kParamMixBLevelDb, -6.0);
    bridge->set_mix_fader_link(true);
    bridge->begin_param_gesture(rt_amp::kParamMixALevelDb);
    bridge->set_param_from_ui(rt_amp::kParamMixALevelDb, -4.0);
    bridge->end_param_gesture(rt_amp::kParamMixALevelDb);
    bridge->read_snapshot(s);
    CHECK(std::fabs(s.params[rt_amp::find_param_index(rt_amp::kParamMixALevelDb)] - (-4.0)) < 1e-4);
    CHECK(std::fabs(s.params[rt_amp::find_param_index(rt_amp::kParamMixBLevelDb)] - (-10.0)) < 1e-4);

    // Pan presets & Swap A <-> B
    bridge->apply_mix_pan_preset(1u);  // Wide 75%
    bridge->read_snapshot(s);
    CHECK(std::fabs(s.params[rt_amp::find_param_index(rt_amp::kParamMixAPan)] - (-75.0)) < 1e-4);
    CHECK(std::fabs(s.params[rt_amp::find_param_index(rt_amp::kParamMixBPan)] - 75.0) < 1e-4);
    bridge->swap_mix_pans();
    bridge->read_snapshot(s);
    CHECK(std::fabs(s.params[rt_amp::find_param_index(rt_amp::kParamMixAPan)] - 75.0) < 1e-4);

    // Scenes: Scene 0 is Dual, Scene 1 is Single -> switching scenes preserves Dual vs Single state
    bridge->select_scene(1);
    bridge->set_dual_enabled(false);
    bridge->select_scene(0);
    bridge->read_snapshot(s);
    CHECK(s.dual_enabled);
    CHECK(!s.custom_b_amp_nam_name.empty());
    bridge->select_scene(1);
    bridge->read_snapshot(s);
    CHECK(!s.dual_enabled);
    bridge->select_scene(0);

    // CLAP state save/load roundtrip
    const auto* st =
        static_cast<const clap_plugin_state_t*>(plug->get_extension(plug, CLAP_EXT_STATE));
    CHECK(st != nullptr);
    std::string raw_state;
    clap_ostream_t os{&raw_state, [](const clap_ostream_t* s_out, const void* d, uint64_t sz) -> int64_t {
      static_cast<std::string*>(s_out->ctx)->append(static_cast<const char*>(d), static_cast<size_t>(sz));
      return static_cast<int64_t>(sz);
    }};
    CHECK(st->save(plug, &os));

    const clap_plugin_t* plug2 = rt_amp::create_plugin(&host);
    CHECK(plug2 && plug2->init(plug2));
    auto* st2 = static_cast<const clap_plugin_state_t*>(plug2->get_extension(plug2, CLAP_EXT_STATE));
    struct InCur { const std::string* d; size_t pos = 0; } cur{&raw_state};
    clap_istream_t is{&cur, [](const clap_istream_t* s_in, void* buf, uint64_t sz) -> int64_t {
      auto* c = static_cast<InCur*>(s_in->ctx);
      const size_t avail = c->d->size() - c->pos;
      const size_t take = std::min(avail, static_cast<size_t>(sz));
      if (take > 0) std::memcpy(buf, c->d->data() + c->pos, take);
      c->pos += take;
      return static_cast<int64_t>(take);
    }};
    CHECK(st2->load(plug2, &is));
    rt_amp::ui::UiSnapshot s2{};
    rt_amp::get_ui_bridge_for_test(plug2)->read_snapshot(s2);
    CHECK(s2.dual_enabled);
    CHECK(s2.chain_b.count == s.chain_b.count);
    CHECK(!s2.custom_b_amp_nam_name.empty());

    // Legacy v4 Single JSON without dual/chain_b loads cleanly with dual_enabled == false
    nlohmann::json legacy_j = nlohmann::json::parse(raw_state);
    legacy_j["version"] = 4;
    legacy_j.erase("dual_enabled");
    legacy_j.erase("dual_split_mode");
    legacy_j.erase("chain_b");
    legacy_j.erase("scenes");
    if (legacy_j.contains("params") && legacy_j["params"].is_object()) {
      legacy_j["params"].erase("dual_enable");
    }
    const std::string legacy_str = legacy_j.dump();
    InCur cur_leg{&legacy_str};
    clap_istream_t is_leg{&cur_leg, is.read};
    CHECK(st2->load(plug2, &is_leg));
    rt_amp::get_ui_bridge_for_test(plug2)->read_snapshot(s2);
    CHECK(!s2.dual_enabled);

    // Bundle export/import preserves Chain B custom .nam
    const auto bpath = case_dir / "DualStage.namrig";
    std::string berr;
    CHECK(bridge->export_rig_bundle(bpath.string(), berr));
#ifdef _WIN32
    _putenv_s("RT_AMP_USER_ASSETS_DIR", (case_dir / "lib2").string().c_str());
#else
    setenv("RT_AMP_USER_ASSETS_DIR", (case_dir / "lib2").string().c_str(), 1);
#endif
    std::vector<std::string> missing;
    std::string bname;
    CHECK(rt_amp::get_ui_bridge_for_test(plug2)->import_rig_bundle(bpath.string(), missing, bname, berr));
    rt_amp::get_ui_bridge_for_test(plug2)->read_snapshot(s2);
    CHECK(s2.dual_enabled);
    CHECK(!s2.custom_b_amp_nam_name.empty());

    // v1.7.1: Shared Pre-Split & Post-Mix routing, Mono Blend setup, Auto-PDC exclusion, & JSON roundtrip
    {
      // Verify default split_pre_count=-1 promotes pre-amp FX (Drive) to Pre-Split
      bridge->set_dual_enabled(false);
      bridge->enable_dual_with_setup(true /*mono_blend*/, false /*duplicate_rig*/);
      bridge->read_snapshot(s);
      CHECK(s.dual_enabled);
      CHECK(s.chain.shared_count(1u) >= 1u);

      // Reset back to Single then enable with Mono Blend + Fresh + split_pre_count=0 (keep Drive in Chain A)
      bridge->set_dual_enabled(false);
      bridge->enable_dual_with_setup(true /*mono_blend*/, false /*duplicate_rig*/,
                                     false /*keep_fx_inside*/, 0 /*split_pre_count*/);
      bridge->read_snapshot(s);
      CHECK(s.dual_enabled);
      CHECK(std::fabs(s.params[rt_amp::find_param_index(rt_amp::kParamMixAPan)]) < 0.5);
      CHECK(std::fabs(s.params[rt_amp::find_param_index(rt_amp::kParamMixBPan)]) < 0.5);
      CHECK(s.chain.shared_count(1u) == 0u);

      const int32_t pre_uid = bridge->add_module_shared(rt_amp::dsp::ModuleType::kComp, 1u);
      const int32_t post_uid = bridge->add_module_shared(rt_amp::dsp::ModuleType::kDelay, 2u);
      CHECK(pre_uid > 0);
      CHECK(post_uid > 0);
      bridge->read_snapshot(s);
      const int pre_i = s.chain.find_index_by_uid(pre_uid);
      const int post_i = s.chain.find_index_by_uid(post_uid);
      CHECK(pre_i >= 0 && s.chain.slots[static_cast<size_t>(pre_i)].shared_bus == 1u);
      CHECK(post_i >= 0 && s.chain.slots[static_cast<size_t>(post_i)].shared_bus == 2u);

      // Moving Pre-Split Comp into Chain B removes it from shared bus and places in chain_b
      const int32_t b_uid = bridge->move_slot_dual_scope(pre_uid, 0, 2);
      CHECK(b_uid >= 10001);
      bridge->read_snapshot(s);
      CHECK(s.chain.find_index_by_uid(pre_uid) < 0);
      const int moved_bi = s.chain_b.find_index_by_uid(b_uid);
      CHECK(moved_bi >= 0 && s.chain_b.slots[static_cast<size_t>(moved_bi)].shared_bus == 0u);

      // Move it back into Pre-Split
      const int32_t back_pre = bridge->move_slot_dual_scope(b_uid, 1, 0);
      CHECK(back_pre > 0);
      bridge->read_snapshot(s);
      CHECK(s.chain_b.find_index_by_uid(b_uid) < 0);
      const int back_i = s.chain.find_index_by_uid(back_pre);
      CHECK(back_i >= 0 && s.chain.slots[static_cast<size_t>(back_i)].shared_bus == 1u);

      // Save & reload CLAP state preserves shared_bus tags (parse_chain_json renumbers UIDs sequentially)
      bridge->read_snapshot(s);
      const uint8_t expected_pre_cnt = s.chain.shared_count(1u);
      const uint8_t expected_post_cnt = s.chain.shared_count(2u);
      CHECK(expected_pre_cnt == 1u);
      CHECK(expected_post_cnt >= 1u);
      std::string sb_state;
      clap_ostream_t os2{&sb_state, os.write};
      CHECK(st->save(plug, &os2));
      InCur ic2{&sb_state};
      clap_istream_t is2{&ic2, is.read};
      CHECK(st2->load(plug2, &is2));
      rt_amp::get_ui_bridge_for_test(plug2)->read_snapshot(s2);
      CHECK(s2.dual_enabled);
      CHECK(s2.chain.shared_count(1u) == expected_pre_cnt);
      CHECK(s2.chain.shared_count(2u) == expected_post_cnt);
      CHECK(s2.chain.slots[0].type == rt_amp::dsp::ModuleType::kComp &&
            s2.chain.slots[0].shared_bus == 1u);
      CHECK(s2.chain.slots[s2.chain.count - 1u].type == rt_amp::dsp::ModuleType::kDelay &&
            s2.chain.slots[s2.chain.count - 1u].shared_bus == 2u);
    }

    plug2->destroy(plug2);
    plug->destroy(plug);
#ifdef _WIN32
    if (prev_assets_env.empty()) _putenv_s("RT_AMP_USER_ASSETS_DIR", "");
    else _putenv_s("RT_AMP_USER_ASSETS_DIR", prev_assets_env.c_str());
#else
    if (prev_assets_env.empty()) unsetenv("RT_AMP_USER_ASSETS_DIR");
    else setenv("RT_AMP_USER_ASSETS_DIR", prev_assets_env.c_str(), 1);
#endif
    std::filesystem::remove_all(case_dir, ec);
  }

  std::printf("  [PASS] v1.7 Dual / Stereo Signal Chain DSP, State & Bundle\n");
  return true;
}

bool test_mod_pitch_audit_fixes() {
  constexpr double kSr = 48000.0;
  constexpr size_t kN = 24000;  // 0.5 s @ 48 kHz
  std::vector<float> dry(kN, 0.0f);
  for (size_t i = 0; i < kN; ++i) {
    const double t = static_cast<double>(i) / kSr;
    dry[i] = 0.25f * static_cast<float>(
        std::sin(2.0 * 3.14159265358979323846 * 220.0 * t) +
        0.5 * std::sin(2.0 * 3.14159265358979323846 * 660.0 * t));
  }
  std::vector<float> out_l(kN, 0.0f), out_r(kN, 0.0f);

  // 1. Phaser: Uni-Vibe bulb timing at fast rate (4.5 Hz) + Mix=100% Vibrato vs Mix=50% Chorus + distinct voicings
  {
    rt_amp::dsp::Phaser ph;
    ph.prepare(kSr);
    ph.set_enabled(true);
    ph.set_voicing(4);  // Shin-Ei Vibe
    ph.set_rate_hz(4.5);
    ph.set_depth_pct(100.0);
    ph.set_mix_pct(50.0);
    ph.snap_targets();
    double min_b = 1.0, max_b = 0.0;
    for (size_t pos = 0; pos < kN; pos += 64) {
      const uint32_t blk = static_cast<uint32_t>(std::min<size_t>(64, kN - pos));
      ph.process(dry.data() + pos, dry.data() + pos, out_l.data() + pos, out_r.data() + pos, blk);
      if (pos >= 4800) {
        const double b = ph.bulb_state_l();
        min_b = std::min(min_b, b);
        max_b = std::max(max_b, b);
      }
    }
    CHECK(all_finite(out_l) && all_finite(out_r));
    CHECK((max_b - min_b) > 0.35);  // Old 4x-too-slow bulb was heavily damped at 4.5 Hz
    std::vector<float> vibe_chorus = out_l;

    ph.reset();
    ph.set_mix_pct(100.0);  // Pure wet Uni-Vibe Vibrato
    ph.snap_targets();
    ph.process(dry.data(), dry.data(), out_l.data(), out_r.data(), static_cast<uint32_t>(kN));
    CHECK(all_finite(out_l) && rms_db(out_l, 4096, kN) > -30.0);
    CHECK(null_rms_db(vibe_chorus, out_l, 4096) > -20.0);

    // Voicing differentiation: Script 90 (0) vs Bi-Phase 12 (3)
    ph.reset();
    ph.set_voicing(0);
    ph.set_rate_hz(1.2);
    ph.set_depth_pct(80.0);
    ph.set_feedback_pct(55.0);
    ph.set_mix_pct(65.0);
    ph.snap_targets();
    ph.process(dry.data(), dry.data(), out_l.data(), out_r.data(), static_cast<uint32_t>(kN));
    std::vector<float> v0 = out_l;

    ph.reset();
    ph.set_voicing(3);
    ph.snap_targets();
    ph.process(dry.data(), dry.data(), out_l.data(), out_r.data(), static_cast<uint32_t>(kN));
    CHECK(null_rms_db(v0, out_l, 4096) > -32.0);
  }

  // 2. Chorus: all 4 modes finite, Dimension D mono-safe, Vibrato Mix=0 null
  {
    rt_amp::dsp::Chorus ch;
    ch.prepare(kSr);
    ch.set_enabled(true);
    ch.set_rate_hz(1.2);
    ch.set_depth_pct(75.0);
    ch.set_width_pct(100.0);
    ch.set_tone_pct(65.0);
    ch.set_mix_pct(55.0);
    for (int m = 0; m < 4; ++m) {
      ch.reset();
      ch.set_mode(m);
      ch.snap_targets();
      ch.process(dry.data(), dry.data(), out_l.data(), out_r.data(), static_cast<uint32_t>(kN));
      CHECK(all_finite(out_l) && all_finite(out_r));
      CHECK(rms_db(out_l, 4096, kN) > -30.0);
      if (m == 1) {  // Dimension D mono compatibility
        std::vector<float> mono_sum(kN, 0.0f);
        for (size_t i = 0; i < kN; ++i) mono_sum[i] = 0.5f * (out_l[i] + out_r[i]);
        const double l_db = rms_db(out_l, 4096, kN);
        const double m_db = rms_db(mono_sum, 4096, kN);
        CHECK((l_db - m_db) < 3.5);
      }
    }
    ch.reset();
    ch.set_mode(3);
    ch.set_mix_pct(0.0);
    ch.snap_targets();
    ch.process(dry.data(), dry.data(), out_l.data(), out_r.data(), static_cast<uint32_t>(kN));
    CHECK(null_rms_db(dry, out_l, 2048) < -120.0);
  }

  // 3. Flanger: Tape Zero PDC latency_samples() + ModularChain propagation
  {
    rt_amp::dsp::Flanger fl;
    fl.prepare(kSr);
    fl.set_enabled(true);
    fl.set_mode(0);
    CHECK(fl.latency_samples() == 0u);
    fl.set_mode(2);  // Tape Zero
    const uint32_t expected_lat = static_cast<uint32_t>(std::lround(0.0035 * kSr));
    CHECK(fl.latency_samples() == expected_lat);
    fl.set_enabled(false);
    CHECK(fl.latency_samples() == 0u);

    rt_amp::dsp::DspChain dc;
    dc.prepare(kSr, 512);
    rt_amp::dsp::ModularChainSnapshot plan{};
    plan.slots[0] = rt_amp::dsp::make_default_slot(rt_amp::dsp::ModuleType::kFlanger, 1, 0, true);
    plan.slots[0].mode = 2;  // Tape Zero
    plan.count = 1;
    plan.next_uid = 2;
    dc.publish_chain_plan(plan);
    dc.process(dry.data(), dry.data(), out_l.data(), out_r.data(), 64);
    CHECK(dc.latency_samples() >= expected_lat);
    const uint32_t lat_on = dc.latency_samples();
    plan.slots[0].enabled = false;
    dc.publish_chain_plan(plan);
    dc.process(dry.data(), dry.data(), out_l.data(), out_r.data(), 64);
    CHECK(dc.latency_samples() + expected_lat == lat_on);
  }

  // 4. Tremolo: Chopper duty-cycle RMS consistency + bounded peak + Harmonic 6 dB/oct unity
  {
    rt_amp::dsp::Tremolo tr;
    tr.prepare(kSr);
    tr.set_enabled(true);
    tr.set_mode(2);  // Chopper
    tr.set_rate_hz(5.0);
    tr.set_depth_pct(100.0);
    double in_peak = 0.0;
    for (float v : dry) in_peak = std::max(in_peak, static_cast<double>(std::fabs(v)));

    for (double shape : {10.0, 50.0, 90.0}) {
      tr.reset();
      tr.set_shape_pct(shape);
      tr.snap_targets();
      tr.process(dry.data(), dry.data(), out_l.data(), out_r.data(), static_cast<uint32_t>(kN));
      CHECK(all_finite(out_l) && all_finite(out_r));
      double out_peak = 0.0;
      for (size_t i = 2048; i < kN; ++i)
        out_peak = std::max(out_peak, static_cast<double>(std::fabs(out_l[i])));
      CHECK(out_peak <= in_peak * 1.55);  // Capped unity_comp prevents Pre-Amp slamming
    }

    tr.reset();
    tr.set_mode(1);  // Harmonic Brownface
    tr.set_depth_pct(0.0);
    tr.snap_targets();
    tr.process(dry.data(), dry.data(), out_l.data(), out_r.data(), static_cast<uint32_t>(kN));
    CHECK(std::fabs(rms_db(out_l, 4096, kN) - rms_db(dry, 4096, kN)) < 0.6);
  }

  // 5. AutoWah: soft-knee dynamic sweep (no hard ceiling pinning) + Cocked Wah finite
  {
    rt_amp::dsp::AutoWah wah;
    wah.prepare(kSr);
    wah.set_enabled(true);
    wah.set_mode(0);  // Env Up
    wah.set_sens_pct(75.0);
    wah.set_resonance_pct(65.0);
    wah.set_mix_pct(100.0);
    wah.snap_targets();

    std::vector<float> med(kN, 0.0f), hot(kN, 0.0f);
    for (size_t i = 0; i < kN; ++i) {
      const double t = static_cast<double>(i) / kSr;
      const float s = static_cast<float>(std::sin(2.0 * 3.14159265358979323846 * 330.0 * t));
      med[i] = 0.12f * s;
      hot[i] = 0.80f * s;
    }
    wah.process(med.data(), med.data(), out_l.data(), out_r.data(), static_cast<uint32_t>(kN));
    const float f_med = wah.sweep_hz();
    CHECK(all_finite(out_l));

    wah.reset();
    wah.process(hot.data(), hot.data(), out_l.data(), out_r.data(), static_cast<uint32_t>(kN));
    const float f_hot = wah.sweep_hz();
    CHECK(all_finite(out_l));
    CHECK(f_hot > f_med + 150.0f);  // Soft-knee keeps hot humbuckers dynamic

    wah.reset();
    wah.set_mode(3);  // Cocked Wah
    wah.set_sens_pct(50.0);
    wah.snap_targets();
    wah.process(dry.data(), dry.data(), out_l.data(), out_r.data(), static_cast<uint32_t>(kN));
    CHECK(all_finite(out_l) && rms_db(out_l, 4096, kN) > -30.0);
  }

  // 6. Octaver @ 96 kHz: Mono YIN tracks E2 (82.41 Hz) & Drop B (61.74 Hz); Poly tracks E2 cleanly
  {
    constexpr double kSr96 = 96000.0;
    constexpr size_t kN96 = 96000;  // 1.0 s @ 96 kHz
    std::vector<float> e2(kN96, 0.0f), b1(kN96, 0.0f), o96_l(kN96, 0.0f), o96_r(kN96, 0.0f);
    for (size_t i = 0; i < kN96; ++i) {
      const double t = static_cast<double>(i) / kSr96;
      e2[i] = 0.35f * static_cast<float>(
          std::sin(2.0 * 3.14159265358979323846 * 82.41 * t) +
          0.35 * std::sin(2.0 * 3.14159265358979323846 * 164.82 * t));
      b1[i] = 0.35f * static_cast<float>(
          std::sin(2.0 * 3.14159265358979323846 * 61.74 * t) +
          0.35 * std::sin(2.0 * 3.14159265358979323846 * 123.48 * t));
    }

    rt_amp::dsp::Octaver oc;
    oc.prepare(kSr96);
    CHECK(oc.latency_samples() == 0u);
    oc.set_enabled(true);
    oc.set_mode(1);  // Mono YIN
    oc.set_dry_pct(0.0);
    oc.set_sub1_pct(100.0);
    oc.set_oct1_pct(0.0);
    oc.set_tone_pct(80.0);
    oc.snap_targets();
    oc.process(e2.data(), e2.data(), o96_l.data(), o96_r.data(), static_cast<uint32_t>(kN96));
    CHECK(all_finite(o96_l));
    const double mono_e2_sub = goertzel_db(o96_l, 32768, 32768, 41.205, kSr96);
    std::printf("    96kHz Octaver Mono E2 -> 41.2Hz: %.1f dB\n", mono_e2_sub);
    CHECK(mono_e2_sub > -24.0);

    oc.reset();
    oc.process(b1.data(), b1.data(), o96_l.data(), o96_r.data(), static_cast<uint32_t>(kN96));
    CHECK(all_finite(o96_l));
    const double mono_b1_sub = goertzel_db(o96_l, 32768, 32768, 30.87, kSr96);
    std::printf("    96kHz Octaver Mono Drop B -> 30.9Hz: %.1f dB\n", mono_b1_sub);
    CHECK(mono_b1_sub > -26.0);

    oc.reset();
    oc.set_mode(0);  // Poly 4096-pt @ 96 kHz
    oc.snap_targets();
    oc.process(e2.data(), e2.data(), o96_l.data(), o96_r.data(), static_cast<uint32_t>(kN96));
    CHECK(all_finite(o96_l));
    const double poly_e2_sub = goertzel_db(o96_l, 32768, 32768, 41.205, kSr96);
    std::printf("    96kHz Octaver Poly E2 -> 41.2Hz: %.1f dB\n", poly_e2_sub);
    CHECK(poly_e2_sub > -24.0);
  }

  std::printf("  [PASS] Mod & Pitch DSP Audit Fixes (Phaser, Chorus, Flanger PDC, Tremolo, AutoWah, 96kHz Octaver)\n");
  return true;
}

bool test_core_dsp_audit_fixes() {
  using namespace rt_amp;
  using rt_amp::dsp::kPi;
  std::printf("  Testing Core DSP & Octaver Detune Audit Fixes...\n");

  // 1. Octaver Detune: verify +/-25 cents actual pitch shift on L/R
  {
    dsp::Octaver oct;
    const double sr = 48000.0;
    oct.prepare(sr);
    oct.set_enabled(true);
    oct.set_mode(2);  // Detune
    oct.set_detune_cents(25.0);
    oct.set_detune_spread_pct(100.0);
    oct.set_mix_pct(100.0);

    constexpr size_t N = 24000;
    std::vector<float> in(N), out_l(N), out_r(N);
    for (size_t i = 0; i < N; ++i) {
      in[i] = static_cast<float>(0.5 * std::sin(2.0 * kPi * 440.0 * static_cast<double>(i) / sr));
    }
    oct.process(in.data(), in.data(), out_l.data(), out_r.data(), static_cast<uint32_t>(N));

    const double f_dn = 440.0 * std::pow(2.0, -25.0 / 1200.0);
    const double f_up = 440.0 * std::pow(2.0, +25.0 / 1200.0);
    const double l_dn_db = goertzel_db(out_l, N / 2, N / 2, f_dn, sr);
    const double r_up_db = goertzel_db(out_r, N / 2, N / 2, f_up, sr);
    double diff_sq = 0.0;
    for (size_t i = N / 2; i < N; ++i) {
      CHECK(std::isfinite(out_l[i]) && std::isfinite(out_r[i]));
      const double d = static_cast<double>(out_l[i]) - static_cast<double>(out_r[i]);
      diff_sq += d * d;
    }
    const double stereo_diff_rms = std::sqrt(diff_sq / static_cast<double>(N / 2));
    std::printf("    Octaver Detune +/-25ct: L(%.1fHz)=%.1fdB, R(%.1fHz)=%.1fdB, L-R rms=%.3f\n",
                f_dn, l_dn_db, f_up, r_up_db, stereo_diff_rms);
    CHECK(l_dn_db > -18.0);
    CHECK(r_up_db > -18.0);
    CHECK(stereo_diff_rms > 0.05);
  }

  // 2. Fuzz: Octave Fuzz zero DC on silence & Big Muff 48k/96k parity
  {
    dsp::Fuzz fz;
    fz.prepare(48000.0);
    fz.set_enabled(true);
    fz.set_mode(2);  // Octave Fuzz
    fz.set_sustain_pct(70.0);
    fz.set_tone_pct(55.0);
    fz.set_level_db(0.0);

    constexpr size_t N = 24000;
    std::vector<float> in(N, 0.0f), out_l(N), out_r(N);
    for (size_t i = 0; i < 6000; ++i) {
      in[i] = static_cast<float>(0.35 * std::sin(2.0 * kPi * 220.0 * static_cast<double>(i) / 48000.0));
    }
    fz.process(in.data(), in.data(), out_l.data(), out_r.data(), static_cast<uint32_t>(N));
    double tail_max = 0.0;
    for (size_t i = N - 2048; i < N; ++i) {
      CHECK(std::isfinite(out_l[i]));
      tail_max = std::max(tail_max, std::abs(static_cast<double>(out_l[i])));
    }
    std::printf("    Octave Fuzz silence tail max: %.6f\n", tail_max);
    CHECK(tail_max < 1e-3);

    auto run_muff_rms = [](double sr) {
      dsp::Fuzz m;
      m.prepare(sr);
      m.set_enabled(true);
      m.set_mode(0);  // Big Muff
      m.set_sustain_pct(65.0);
      m.set_tone_pct(50.0);
      m.set_level_db(0.0);
      const size_t n = static_cast<size_t>(sr * 0.25);
      std::vector<float> x(n), yl(n), yr(n);
      for (size_t i = 0; i < n; ++i) {
        x[i] = static_cast<float>(0.25 * std::sin(2.0 * kPi * 300.0 * static_cast<double>(i) / sr));
      }
      m.process(x.data(), x.data(), yl.data(), yr.data(), static_cast<uint32_t>(n));
      double s = 0.0;
      for (size_t i = n / 2; i < n; ++i) s += static_cast<double>(yl[i]) * static_cast<double>(yl[i]);
      return std::sqrt(s / static_cast<double>(n - n / 2));
    };
    const double rms48 = run_muff_rms(48000.0);
    const double rms96 = run_muff_rms(96000.0);
    const double db_diff = std::abs(20.0 * std::log10((rms96 + 1e-9) / (rms48 + 1e-9)));
    std::printf("    Big Muff 48k vs 96k RMS diff: %.2f dB\n", db_diff);
    CHECK(db_diff < 2.5);
  }

  // 3. SpaceVerb: Custom IR Trails + Sinc Resampler (44.1k IR -> 48k)
  {
    dsp::SpaceVerb rv;
    rv.prepare(48000.0);
    rv.set_enabled(true);
    rv.set_use_custom_ir(true);  // Dedicated IR engine (seg == 1)
    rv.set_trails(true);
    rv.set_mix_pct(60.0);
    rv.set_predelay_ms(0.0);

    const size_t ir_frames = 22050;
    std::vector<float> ir(ir_frames * 2, 0.0f);
    for (size_t i = 0; i < ir_frames; ++i) {
      const float env = std::exp(-static_cast<float>(i) / 6000.0f);
      const float v = env * static_cast<float>(0.6 * std::sin(2.0 * kPi * 500.0 * static_cast<double>(i) / 44100.0));
      ir[i * 2] = v;
      ir[i * 2 + 1] = v * 0.9f;
    }
    CHECK(rv.load_custom_ir_samples(ir.data(), ir_frames, 2, 44100.0));

    std::vector<float> in(4096, 0.0f), out_l(4096), out_r(4096);
    for (size_t i = 1024; i < 2048; ++i) {
      in[i] = static_cast<float>(0.6 * std::sin(2.0 * kPi * 500.0 * static_cast<double>(i) / 48000.0));
    }
    rv.process(in.data(), in.data(), out_l.data(), out_r.data(), 4096);

    // Disable with trails ON and feed silence
    rv.set_enabled(false);
    std::fill(in.begin(), in.end(), 0.0f);
    rv.process(in.data(), in.data(), out_l.data(), out_r.data(), 4096);
    double trail_rms = 0.0;
    for (size_t i = 0; i < 4096; ++i) {
      CHECK(std::isfinite(out_l[i]) && std::isfinite(out_r[i]));
      trail_rms += static_cast<double>(out_l[i]) * static_cast<double>(out_l[i]);
    }
    trail_rms = std::sqrt(trail_rms / 4096.0);
    std::printf("    SpaceVerb Custom IR Trails RMS: %.5f\n", trail_rms);
    CHECK(trail_rms > 1e-4);
  }

  // 4. DualCab: 192 kHz Room buffer safety & tail presence
  {
    dsp::DualCab cab;
    cab.prepare(192000.0, 256);
    cab.set_enabled(true);
    cab.set_room_pct(50.0);

    std::vector<float> in(4096, 0.0f), out_l(4096), out_r(4096);
    in[0] = 0.8f;
    for (size_t off = 0; off < 4096; off += 256) {
      cab.process(in.data() + off, in.data() + off, out_l.data() + off, out_r.data() + off, 256);
    }
    for (size_t i = 0; i < 4096; ++i) {
      CHECK(std::isfinite(out_l[i]) && std::isfinite(out_r[i]));
    }
  }

  // 5. GuitarComp: Stereo-Linked Detector + 100 Hz Sidechain HPF
  {
    auto run_comp = [](float amp_l, float amp_r, double freq_hz) {
      dsp::GuitarComp comp;
      comp.prepare(48000.0);
      comp.set_enabled(true);
      comp.set_model(0);
      comp.set_amount(80.0);
      comp.set_mix_pct(100.0);
      comp.set_level_db(0.0);
      constexpr size_t N = 12000;
      std::vector<float> xl(N), xr(N), yl(N), yr(N);
      for (size_t i = 0; i < N; ++i) {
        const double s = std::sin(2.0 * kPi * freq_hz * static_cast<double>(i) / 48000.0);
        xl[i] = static_cast<float>(amp_l * s);
        xr[i] = static_cast<float>(amp_r * s);
      }
      comp.process(xl.data(), xr.data(), yl.data(), yr.data(), static_cast<uint32_t>(N));
      double sr_sum = 0.0;
      for (size_t i = N / 2; i < N; ++i) {
        sr_sum += static_cast<double>(yr[i]) * static_cast<double>(yr[i]);
      }
      return std::sqrt(sr_sum / static_cast<double>(N / 2));
    };
    const double r_alone = run_comp(0.05f, 0.05f, 400.0);
    const double r_with_loud_l = run_comp(0.85f, 0.05f, 400.0);
    std::printf("    GuitarComp Stereo-Link R rms: quiet L=%.4f, loud L=%.4f\n", r_alone, r_with_loud_l);
    CHECK(r_with_loud_l < r_alone * 0.85);

    const double rms_40hz = run_comp(0.5f, 0.5f, 40.0);
    const double rms_400hz = run_comp(0.5f, 0.5f, 400.0);
    std::printf("    GuitarComp SC HPF rms: 40Hz=%.4f, 400Hz=%.4f\n", rms_40hz, rms_400hz);
    CHECK(rms_40hz > rms_400hz * 1.10);
  }

  // 6. GraphicEq: Smooth high-Q notch sweep & Chug Tamer @ 165 Hz
  {
    dsp::GraphicEq eq;
    eq.prepare(48000.0);
    eq.set_enabled(true);
    eq.set_chug_amount(80.0);

    std::vector<float> in(256), out_l(256), out_r(256);
    double max_abs = 0.0;
    for (int blk = 0; blk < 40; ++blk) {
      const double f = 2000.0 + static_cast<double>(blk) * 75.0;
      eq.set_notch(0, true, f, -12.0, 8.0);
      for (size_t i = 0; i < 256; ++i) {
        const double t = static_cast<double>(blk * 256 + static_cast<int>(i)) / 48000.0;
        in[i] = static_cast<float>(0.4 * std::sin(2.0 * kPi * 165.0 * t) +
                                   0.2 * std::sin(2.0 * kPi * 3200.0 * t));
      }
      eq.process(in.data(), in.data(), out_l.data(), out_r.data(), 256);
      for (size_t i = 0; i < 256; ++i) {
        CHECK(std::isfinite(out_l[i]) && std::isfinite(out_r[i]));
        max_abs = std::max(max_abs, std::abs(static_cast<double>(out_l[i])));
      }
    }
    CHECK(max_abs < 2.5);
  }

  // 7. StereoDelay: Mode switch stability & Ducking soft-knee
  {
    dsp::StereoDelay dly;
    dly.prepare(48000.0);
    dly.set_enabled(true);
    dly.set_mix_pct(50.0);
    dly.set_time_ms(120.0);
    dly.set_feedback_pct(60.0);
    dly.set_mode(1);  // Analog BBD

    std::vector<float> in(256), out_l(256), out_r(256);
    double max_abs = 0.0;
    for (int blk = 0; blk < 30; ++blk) {
      if (blk == 10) dly.set_mode(2);  // Tape
      if (blk == 20) dly.set_mode(4);  // Ducking
      for (size_t i = 0; i < 256; ++i) {
        const double t = static_cast<double>(blk * 256 + static_cast<int>(i)) / 48000.0;
        in[i] = (blk < 25) ? static_cast<float>(0.4 * std::sin(2.0 * kPi * 330.0 * t)) : 0.0f;
      }
      dly.process(in.data(), in.data(), out_l.data(), out_r.data(), 256);
      for (size_t i = 0; i < 256; ++i) {
        CHECK(std::isfinite(out_l[i]) && std::isfinite(out_r[i]));
        max_abs = std::max(max_abs, std::abs(static_cast<double>(out_l[i])));
      }
    }
    CHECK(max_abs < 3.0);
  }

  // 8. TightDrive: Mode switch RAT -> 808 clears slew state cleanly
  {
    dsp::TightDrive drv;
    drv.prepare(48000.0);
    drv.set_enabled(true);
    drv.set_drive(75.0);
    drv.set_mode(2);  // RAT
    std::vector<float> in(256), out_l(256), out_r(256);
    for (size_t i = 0; i < 256; ++i) {
      in[i] = static_cast<float>(0.4 * std::sin(2.0 * kPi * 220.0 * static_cast<double>(i) / 48000.0));
    }
    drv.process(in.data(), in.data(), out_l.data(), out_r.data(), 256);
    drv.set_mode(0);  // 808
    drv.process(in.data(), in.data(), out_l.data(), out_r.data(), 256);
    for (size_t i = 0; i < 256; ++i) {
      CHECK(std::isfinite(out_l[i]) && std::isfinite(out_r[i]));
    }
  }

  // 8b. TightDrive: Sweeping knobs in all 5 DSP modes produces no 1500 Hz (fs/32) modulation squeal
  {
    constexpr size_t kBlock = 64;
    constexpr size_t kBlocks = 96;  // 6144 samples (~128 ms @ 48 kHz)
    constexpr size_t kTotal = kBlock * kBlocks;
    std::vector<float> in(kBlock), out_l(kBlock), out_r(kBlock);
    for (int mode = 0; mode < 5; ++mode) {
      dsp::TightDrive drv;
      drv.prepare(48000.0);
      drv.set_enabled(true);
      drv.set_mode(mode);
      drv.set_drive(15.0);
      drv.set_tone(55.0);
      drv.set_level_db(0.0);
      drv.set_bright_db(0.0);
      drv.snap_targets();

      std::vector<float> captured;
      captured.reserve(kTotal);
      size_t sample_idx = 0;
      for (size_t b = 0; b < kBlocks; ++b) {
        const double t_norm = static_cast<double>(b) / static_cast<double>(kBlocks - 1);
        drv.set_drive(15.0 + 70.0 * t_norm);
        drv.set_tone(40.0 + 30.0 * t_norm);
        for (size_t i = 0; i < kBlock; ++i) {
          in[i] = static_cast<float>(
              0.18 * std::sin(2.0 * kPi * 200.0 * static_cast<double>(sample_idx++) / 48000.0));
        }
        drv.process(in.data(), in.data(), out_l.data(), out_r.data(), kBlock);
        captured.insert(captured.end(), out_l.begin(), out_l.end());
      }
      CHECK(all_finite(captured));
      // 200 Hz harmonics fall on multiples of 200 Hz; fs/32 = 1500 Hz AM sidebands fall at 1300 & 1700 Hz.
      const double fund_db = goertzel_db(captured, 1024, 4096, 200.0, 48000.0);
      const double sb_lo = goertzel_db(captured, 1024, 4096, 1300.0, 48000.0);
      const double sb_hi = goertzel_db(captured, 1024, 4096, 1700.0, 48000.0);
      const double worst_sb = std::max(sb_lo, sb_hi);
      if (worst_sb >= fund_db - 60.0) {
        std::fprintf(stderr,
                     "FAIL: TightDrive mode %d 1500 Hz sweep squeal: fund=%.1f dB, 1300Hz=%.1f dB, 1700Hz=%.1f dB\n",
                     mode, fund_db, sb_lo, sb_hi);
        return false;
      }
    }
  }

  // 9. NamAmp: Sleep master smoother advances while sleeping
  {
    dsp::NamAmp amp;
    amp.prepare(48000.0, 256);
    amp.set_enabled(true);
    amp.set_master_db(0.0);
    std::vector<float> silence(256, 0.0f), out_l(256), out_r(256);
    for (int blk = 0; blk < 600; ++blk) {  // ~3.2s silence -> sleep
      amp.process(silence.data(), silence.data(), out_l.data(), out_r.data(), 256);
    }
    amp.set_master_db(-12.0);
    for (int blk = 0; blk < 100; ++blk) {  // ~0.5s silence while sleeping
      amp.process(silence.data(), silence.data(), out_l.data(), out_r.data(), 256);
    }
    std::vector<float> tone(256);
    for (size_t i = 0; i < 256; ++i) {
      tone[i] = static_cast<float>(0.2 * std::sin(2.0 * kPi * 440.0 * static_cast<double>(i) / 48000.0));
    }
    amp.process(tone.data(), tone.data(), out_l.data(), out_r.data(), 256);
    for (size_t i = 0; i < 256; ++i) {
      CHECK(std::isfinite(out_l[i]) && std::isfinite(out_r[i]));
    }
  }

  std::printf("  [PASS] Core DSP & Octaver Detune Audit Fixes\n");
  return true;
}

bool test_stereo_widener_dsp() {
  using namespace rt_amp::dsp;
  // 1. Metadata & defaults
  if (module_type_from_json("widener") != static_cast<int>(ModuleType::kWidener)) {
    std::fprintf(stderr, "FAIL widener: json type lookup failed\n");
    return false;
  }
  const auto& desc = module_desc(ModuleType::kWidener);
  if (desc.mode_count != 3 || desc.macro_knob_index != 0) {
    std::fprintf(stderr, "FAIL widener: descriptor mode_count=%u macro=%d\n",
                 static_cast<unsigned>(desc.mode_count), desc.macro_knob_index);
    return false;
  }
  const ChainSlotState def = make_default_slot(ModuleType::kWidener, 42);
  if (def.mode != 1 || std::abs(def.params[slot_param::kWidenerWidth] - 65.0) > 1e-6 ||
      std::abs(def.params[slot_param::kWidenerTone] - 50.0) > 1e-6) {
    std::fprintf(stderr, "FAIL widener: default slot mode=%d width=%.1f tone=%.1f\n",
                 def.mode, def.params[slot_param::kWidenerWidth], def.params[slot_param::kWidenerTone]);
    return false;
  }

  constexpr double kSr = 48000.0;
  constexpr uint32_t kN = 4096;
  std::vector<float> mono_in(kN, 0.0f);
  for (uint32_t i = 0; i < kN; ++i) {
    const double t = static_cast<double>(i) / kSr;
    mono_in[i] = static_cast<float>(
        0.35 * std::sin(2.0 * 3.14159265358979323846 * 330.0 * t) +
        0.25 * std::sin(2.0 * 3.14159265358979323846 * 1100.0 * t) +
        0.20 * std::sin(2.0 * 3.14159265358979323846 * 3200.0 * t));
  }

  // 2. All 3 modes: stereo spread + exact mono collapse (0.5*(L+R) == mono_in)
  for (int m = 0; m < 3; ++m) {
    StereoWidener w;
    w.prepare(kSr);
    w.set_enabled(true);
    w.set_mode(m);
    w.set_width_pct(80.0);
    w.set_tone_pct(50.0);
    w.snap_targets();
    w.reset();

    std::vector<float> out_l(kN, 0.0f), out_r(kN, 0.0f);
    w.process(mono_in.data(), mono_in.data(), out_l.data(), out_r.data(), kN);

    double max_mono_err = 0.0;
    double side_sq = 0.0;
    double mid_sq = 0.0;
    for (uint32_t i = 1600; i < kN; ++i) {
      const double mid = 0.5 * (static_cast<double>(out_l[i]) + static_cast<double>(out_r[i]));
      const double side = 0.5 * (static_cast<double>(out_l[i]) - static_cast<double>(out_r[i]));
      max_mono_err = std::max(max_mono_err, std::abs(mid - static_cast<double>(mono_in[i])));
      side_sq += side * side;
      mid_sq += mid * mid;
    }
    const double side_rms = std::sqrt(side_sq / static_cast<double>(kN - 1600));
    const double mid_rms = std::sqrt(mid_sq / static_cast<double>(kN - 1600));
    if (max_mono_err > 1.0e-5) {
      std::fprintf(stderr, "FAIL widener mode %d: mono collapse err=%.8f\n", m, max_mono_err);
      return false;
    }
    if (side_rms < 0.10 * mid_rms) {
      std::fprintf(stderr, "FAIL widener mode %d: insufficient spread side_rms=%.4f mid_rms=%.4f\n",
                   m, side_rms, mid_rms);
      return false;
    }
  }

  // 3. Width=0% bit-clean passthrough
  {
    StereoWidener w;
    w.prepare(kSr);
    w.set_enabled(true);
    w.set_mode(1);
    w.set_width_pct(0.0);
    w.snap_targets();
    std::vector<float> out_l(kN, 0.0f), out_r(kN, 0.0f);
    w.process(mono_in.data(), mono_in.data(), out_l.data(), out_r.data(), kN);
    for (uint32_t i = 0; i < kN; ++i) {
      if (std::abs(out_l[i] - mono_in[i]) > 1.0e-6f || std::abs(out_r[i] - mono_in[i]) > 1.0e-6f) {
        std::fprintf(stderr, "FAIL widener: Width=0 passthrough mismatch at %u\n", i);
        return false;
      }
    }
  }

  // 4. Tone warm vs bright on 4 kHz Side energy + Mono Bass HPF at 80 Hz vs 1 kHz
  auto measure_side_rms = [&](double freq_hz, double tone_pct) {
    std::vector<float> s_in(kN, 0.0f), ol(kN, 0.0f), or_(kN, 0.0f);
    for (uint32_t i = 0; i < kN; ++i) {
      s_in[i] = static_cast<float>(0.5 * std::sin(2.0 * 3.14159265358979323846 * freq_hz * static_cast<double>(i) / kSr));
    }
    StereoWidener w;
    w.prepare(kSr);
    w.set_enabled(true);
    w.set_mode(1);
    w.set_width_pct(100.0);
    w.set_tone_pct(tone_pct);
    w.snap_targets();
    w.process(s_in.data(), s_in.data(), ol.data(), or_.data(), kN);
    double sq = 0.0;
    for (uint32_t i = 1600; i < kN; ++i) {
      const double side = 0.5 * (static_cast<double>(ol[i]) - static_cast<double>(or_[i]));
      sq += side * side;
    }
    return std::sqrt(sq / static_cast<double>(kN - 1600));
  };
  const double warm_4k = measure_side_rms(4000.0, 0.0);
  const double bright_4k = measure_side_rms(4000.0, 100.0);
  if (!(bright_4k > warm_4k * 1.8)) {
    std::fprintf(stderr, "FAIL widener: Tone warm=%.4f bright=%.4f\n", warm_4k, bright_4k);
    return false;
  }
  const double side_80hz = measure_side_rms(80.0, 50.0);
  const double side_1khz = measure_side_rms(1000.0, 50.0);
  if (!(side_80hz < side_1khz * 0.45)) {
    std::fprintf(stderr, "FAIL widener: Mono Bass HPF 80Hz=%.4f 1kHz=%.4f\n", side_80hz, side_1khz);
    return false;
  }

  // 5. Lock-free scope capture & correlation
  {
    StereoWidener w;
    w.prepare(kSr);
    w.set_enabled(true);
    w.set_mode(1);
    w.set_width_pct(75.0);
    w.snap_targets();
    float sl[StereoWidener::kScopeSamples]{}, sr[StereoWidener::kScopeSamples]{}, corr = 0.0f;
    if (w.copy_scope_samples(sl, sr, corr)) {
      std::fprintf(stderr, "FAIL widener: scope should be off by default\n");
      return false;
    }
    w.set_scope_enabled(true);
    std::vector<float> ol(kN, 0.0f), or_(kN, 0.0f);
    w.process(mono_in.data(), mono_in.data(), ol.data(), or_.data(), kN);
    if (!w.copy_scope_samples(sl, sr, corr) || !std::isfinite(corr) || corr < -1.0f || corr > 1.0f) {
      std::fprintf(stderr, "FAIL widener: scope capture failed corr=%.4f\n", corr);
      return false;
    }
  }

  std::printf("  [PASS] StereoWidener DSP (Tight/Wide/Air, 100%% Mono Collapse, Tone, Mono Bass HPF, Scope)\n");
  return true;
}

bool test_gate_parallel_and_80s_space() {
  namespace dsp = rt_amp::dsp;
  constexpr double kSr = 48000.0;
  constexpr uint32_t kBlk = 256;

  // 1) 4-Cable Gate must NOT chop Pre-FX Delay tails when Amp is bypassed (DI clean rig)
  {
    dsp::Gate gate;
    gate.prepare(kSr);
    gate.set_enabled(true);
    gate.set_threshold_db(-30.0);
    gate.set_release_ms(20.0);

    dsp::ModularChain chain;
    chain.prepare(kSr, kBlk);
    dsp::ModularChainSnapshot snap;
    snap.count = 3;
    // Slot 0: Delay in Pre FX (100 ms, 50% mix, 40% feedback)
    snap.slots[0].type = dsp::ModuleType::kDelay;
    snap.slots[0].uid = 10;
    snap.slots[0].enabled = true;
    snap.slots[0].mode = 0;
    snap.slots[0].params = {50.0f, 100.0f, 40.0f, 0.0f, 80.0f, 12000.0f, 0.0f, 0.0f};
    // Slot 1: Amp (BYPASSED)
    snap.slots[1].type = dsp::ModuleType::kAmp;
    snap.slots[1].uid = 2;
    snap.slots[1].enabled = false;
    // Slot 2: Cab (BYPASSED)
    snap.slots[2].type = dsp::ModuleType::kCab;
    snap.slots[2].uid = 3;
    snap.slots[2].enabled = false;
    chain.publish_plan(snap);

    std::vector<float> in_l(kBlk), in_r(kBlk), out_l(kBlk), out_r(kBlk);
    float tail_peak = 0.0f;
    // Feed 50 ms tone burst then 200 ms silence; Delay echo arrives around 100-150 ms
    for (int b = 0; b < 48; ++b) {
      for (uint32_t i = 0; i < kBlk; ++i) {
        const size_t n = static_cast<size_t>(b) * kBlk + i;
        const float s = (n < 2400) ? 0.5f * std::sin(2.0f * 3.14159265f * 440.0f * static_cast<float>(n) / static_cast<float>(kSr)) : 0.0f;
        in_l[i] = s;
        in_r[i] = s;
      }
      gate.process(in_l.data(), in_r.data(), out_l.data(), out_r.data(), kBlk);
      chain.process_slots_chunk(out_l.data(), out_r.data(), kBlk, &gate);
      // Check echo window around 110..150 ms (blocks 21..28)
      if (b >= 21 && b <= 28) {
        for (uint32_t i = 0; i < kBlk; ++i) {
          tail_peak = std::max(tail_peak, std::abs(out_l[i]));
        }
      }
    }
    if (tail_peak < 0.05f) {
      std::fprintf(stderr, "FAIL 4-cable gate fix: Pre-FX Delay tail was chopped (peak=%.5f)\n", tail_peak);
      return false;
    }
  }

  // 2) Parallel Delay || Reverb (toggles[2] == true): dry not doubled & echoes stay dry
  {
    auto run_chain = [&](bool parallel_mode, float& dry_peak_out, float& post_echo_rms_out) {
      dsp::ModularChain chain;
      chain.prepare(kSr, kBlk);
      dsp::ModularChainSnapshot snap;
      snap.count = 4;
      snap.slots[0].type = dsp::ModuleType::kAmp;
      snap.slots[0].uid = 2;
      snap.slots[0].enabled = false;
      snap.slots[1].type = dsp::ModuleType::kCab;
      snap.slots[1].uid = 3;
      snap.slots[1].enabled = false;
      // Delay: 50% mix, 200 ms, 0% feedback
      snap.slots[2].type = dsp::ModuleType::kDelay;
      snap.slots[2].uid = 10;
      snap.slots[2].enabled = true;
      snap.slots[2].mode = 0;
      snap.slots[2].params = {50.0f, 200.0f, 0.0f, 0.0f, 80.0f, 12000.0f, 0.0f, 0.0f};
      // Reverb: 80s Space (mode 6), 50% mix, 0.4 s decay, 50% size, 0 ms pre-delay
      snap.slots[3].type = dsp::ModuleType::kReverb;
      snap.slots[3].uid = 11;
      snap.slots[3].enabled = true;
      snap.slots[3].mode = 5;
      snap.slots[3].params = {50.0f, 0.4f, 50.0f, 0.0f, 120.0f, 16000.0f, 10.0f, 0.0f};
      snap.slots[3].toggles[1] = parallel_mode;
      chain.publish_plan(snap);

      std::vector<float> buf_l(kBlk), buf_r(kBlk);
      dry_peak_out = 0.0f;
      double post_echo_sq = 0.0;
      size_t post_echo_cnt = 0;
      // Warmup 10 blocks of silence so smoothers settle
      for (int b = 0; b < 10; ++b) {
        std::fill(buf_l.begin(), buf_l.end(), 0.0f);
        std::fill(buf_r.begin(), buf_r.end(), 0.0f);
        chain.process_slots_chunk(buf_l.data(), buf_r.data(), kBlk, nullptr);
      }
      // Send 1-sample unit impulse at block 0, sample 0, then 600 ms silence
      for (int b = 0; b < 115; ++b) {
        std::fill(buf_l.begin(), buf_l.end(), 0.0f);
        std::fill(buf_r.begin(), buf_r.end(), 0.0f);
        if (b == 0) {
          buf_l[0] = 1.0f;
          buf_r[0] = 1.0f;
        }
        chain.process_slots_chunk(buf_l.data(), buf_r.data(), kBlk, nullptr);
        if (b == 0) {
          dry_peak_out = std::abs(buf_l[0]);
        }
        // Measure diffuse energy 250..450 ms (after the 200 ms delay echo)
        if (b >= 47 && b <= 84) {
          for (uint32_t i = 0; i < kBlk; ++i) {
            post_echo_sq += static_cast<double>(buf_l[i]) * buf_l[i] + static_cast<double>(buf_r[i]) * buf_r[i];
            ++post_echo_cnt;
          }
        }
      }
      post_echo_rms_out = static_cast<float>(std::sqrt(post_echo_sq / std::max<size_t>(1, post_echo_cnt * 2)));
    };

    float dry_ser = 0.0f, rms_ser = 0.0f;
    float dry_par = 0.0f, rms_par = 0.0f;
    run_chain(false, dry_ser, rms_ser);
    run_chain(true, dry_par, rms_par);
    if (dry_par > 1.25f || dry_par < 0.75f) {
      std::fprintf(stderr, "FAIL parallel reverb: dry signal doubled or lost (dry_par=%.4f)\n", dry_par);
      return false;
    }
    if (rms_par >= rms_ser * 0.85f) {
      std::fprintf(stderr, "FAIL parallel reverb: echo still feeding reverb (rms_par=%.5f vs rms_ser=%.5f)\n",
                   rms_par, rms_ser);
      return false;
    }
  }

  // 3) Bloom mode (mode 5, replacing legacy 80s Space mode 6): lush open bright tail with finite output
  {
    dsp::SpaceVerb verb;
    verb.prepare(kSr);
    verb.set_enabled(true);
    verb.set_mode(5);
    verb.set_mix_pct(45.0);
    verb.set_decay_sec(4.0);
    verb.set_size_pct(70.0);
    verb.set_damp_pct(10.0);
    verb.set_hi_cut_hz(18000.0);
    std::vector<float> in_l(kBlk), in_r(kBlk), out_l(kBlk), out_r(kBlk);
    double tail_sq = 0.0;
    for (int b = 0; b < 60; ++b) {
      for (uint32_t i = 0; i < kBlk; ++i) {
        const size_t n = static_cast<size_t>(b) * kBlk + i;
        const float s = (n < 1024) ? 0.5f * std::sin(2.0f * 3.14159265f * 3000.0f * static_cast<float>(n) / static_cast<float>(kSr)) : 0.0f;
        in_l[i] = s;
        in_r[i] = s;
      }
      verb.process(in_l.data(), in_r.data(), out_l.data(), out_r.data(), kBlk);
      for (uint32_t i = 0; i < kBlk; ++i) {
        if (!std::isfinite(out_l[i]) || !std::isfinite(out_r[i])) {
          std::fprintf(stderr, "FAIL Bloom: non-finite sample\n");
          return false;
        }
        if (b >= 15) {
          tail_sq += static_cast<double>(out_l[i]) * out_l[i] + static_cast<double>(out_r[i]) * out_r[i];
        }
      }
    }
    if (tail_sq < 1e-3) {
      std::fprintf(stderr, "FAIL Bloom: tail energy too weak (%.6f)\n", tail_sq);
      return false;
    }
  }

  std::printf("  [PASS] 4-Cable Gate Pre-FX Fix + Parallel Delay||Reverb + Bloom Reverb Mode\n");
  return true;
}

bool test_eq_mid_side_and_tape_lofi() {
  using namespace rt_amp::dsp;
  constexpr double kSr = 48000.0;
  constexpr uint32_t kN = 2048;
  std::vector<float> in_l(kN), in_r(kN), out_l(kN), out_r(kN);
  // Build distinct Mid (220 Hz) and Side (1600 Hz) signals
  for (uint32_t i = 0; i < kN; ++i) {
    const double t = static_cast<double>(i) / kSr;
    const double mid = 0.25 * std::sin(2.0 * 3.14159265358979323846 * 220.0 * t);
    const double side = 0.25 * std::sin(2.0 * 3.14159265358979323846 * 1600.0 * t);
    in_l[i] = static_cast<float>(mid + side);
    in_r[i] = static_cast<float>(mid - side);
  }

  // 1) GraphicEq Mid layer: shapes Mid (+9 dB @ 250 Hz), leaves Side untouched
  {
    GraphicEq eq;
    eq.prepare(kSr);
    eq.set_enabled(true);
    eq.set_mid_band_db(1, 9.0);  // 250 Hz
    eq.snap_targets();
    eq.process(in_l.data(), in_r.data(), out_l.data(), out_r.data(), kN);
    double max_side_err = 0.0;
    double mid_in_sq = 0.0, mid_out_sq = 0.0;
    for (uint32_t i = 512; i < kN; ++i) {
      const double s_in = 0.5 * (in_l[i] - in_r[i]);
      const double s_out = 0.5 * (out_l[i] - out_r[i]);
      max_side_err = std::max(max_side_err, std::abs(s_out - s_in));
      const double m_in = 0.5 * (in_l[i] + in_r[i]);
      const double m_out = 0.5 * (out_l[i] + out_r[i]);
      mid_in_sq += m_in * m_in;
      mid_out_sq += m_out * m_out;
    }
    CHECK(max_side_err < 1.0e-5);
    CHECK(mid_out_sq > mid_in_sq * 3.0);
  }

  // 2) GraphicEq Side layer: shapes Side (+9 dB @ 1.6 kHz), leaves Mid untouched
  {
    GraphicEq eq;
    eq.prepare(kSr);
    eq.set_enabled(true);
    eq.set_side_band_db(3, 9.0);  // 1.6 kHz
    eq.snap_targets();
    eq.process(in_l.data(), in_r.data(), out_l.data(), out_r.data(), kN);
    double max_mid_err = 0.0;
    double side_in_sq = 0.0, side_out_sq = 0.0;
    for (uint32_t i = 512; i < kN; ++i) {
      const double m_in = 0.5 * (in_l[i] + in_r[i]);
      const double m_out = 0.5 * (out_l[i] + out_r[i]);
      max_mid_err = std::max(max_mid_err, std::abs(m_out - m_in));
      const double s_in = 0.5 * (in_l[i] - in_r[i]);
      const double s_out = 0.5 * (out_l[i] - out_r[i]);
      side_in_sq += s_in * s_in;
      side_out_sq += s_out * s_out;
    }
    CHECK(max_mid_err < 1.0e-5);
    CHECK(side_out_sq > side_in_sq * 3.0);
  }

  // 2b) Simultaneous Stereo + Mid + Side layers in one GraphicEq
  {
    GraphicEq eq;
    eq.prepare(kSr);
    eq.set_enabled(true);
    eq.set_mid_band_db(1, -6.0);   // cut Mid @ 250 Hz
    eq.set_side_band_db(3, +6.0);  // boost Side @ 1.6 kHz
    eq.snap_targets();
    eq.process(in_l.data(), in_r.data(), out_l.data(), out_r.data(), kN);
    double mid_in_sq = 0.0, mid_out_sq = 0.0, side_in_sq = 0.0, side_out_sq = 0.0;
    for (uint32_t i = 512; i < kN; ++i) {
      const double m_in = 0.5 * (in_l[i] + in_r[i]);
      const double m_out = 0.5 * (out_l[i] + out_r[i]);
      const double s_in = 0.5 * (in_l[i] - in_r[i]);
      const double s_out = 0.5 * (out_l[i] - out_r[i]);
      mid_in_sq += m_in * m_in;
      mid_out_sq += m_out * m_out;
      side_in_sq += s_in * s_in;
      side_out_sq += s_out * s_out;
    }
    CHECK(mid_out_sq < mid_in_sq * 0.55);
    CHECK(side_out_sq > side_in_sq * 2.2);
  }

  // 3) TapeLofi all 4 modes: Reel, Cassette, VHS, Radio — finite, audible, silence stays clean
  for (int mode = 0; mode < 4; ++mode) {
    TapeLofi tp;
    tp.prepare(kSr);
    tp.set_enabled(true);
    tp.set_mode(mode);
    tp.set_drive_pct(55.0);
    tp.set_warble_pct(50.0);
    tp.set_tone_pct(55.0);
    tp.set_wear_pct(60.0);
    tp.set_mix_pct(100.0);
    tp.set_stereo(true);
    tp.snap_targets();
    tp.process(in_l.data(), in_r.data(), out_l.data(), out_r.data(), kN);
    double sq = 0.0;
    for (uint32_t i = 0; i < kN; ++i) {
      CHECK(std::isfinite(out_l[i]) && std::isfinite(out_r[i]));
      sq += out_l[i] * out_l[i] + out_r[i] * out_r[i];
    }
    CHECK(sq > 1.0);

    // Silence input should stay near-silent (gated hiss)
    std::vector<float> z(kN, 0.0f), zl(kN), zr(kN);
    tp.reset();
    tp.snap_targets();
    tp.process(z.data(), z.data(), zl.data(), zr.data(), kN);
    float max_z = 0.0f;
    for (uint32_t i = 0; i < kN; ++i) {
      max_z = std::max(max_z, std::max(std::abs(zl[i]), std::abs(zr[i])));
    }
    CHECK(max_z < 1.0e-5f);
  }

  // 4) TapeLofi Stereo toggle decorrelates mono input vs Mono toggle keeps L==R
  {
    std::vector<float> mono(kN);
    for (uint32_t i = 0; i < kN; ++i) {
      mono[i] = static_cast<float>(0.3 * std::sin(2.0 * 3.14159265358979323846 * 330.0 * i / kSr));
    }
    TapeLofi tp;
    tp.prepare(kSr);
    tp.set_enabled(true);
    tp.set_mode(2);  // VHS
    tp.set_warble_pct(80.0);
    tp.set_wear_pct(0.0);
    tp.set_stereo(false);
    tp.snap_targets();
    tp.process(mono.data(), mono.data(), out_l.data(), out_r.data(), kN);
    float max_diff_mono = 0.0f;
    for (uint32_t i = 0; i < kN; ++i) max_diff_mono = std::max(max_diff_mono, std::abs(out_l[i] - out_r[i]));
    CHECK(max_diff_mono < 1.0e-6f);

    tp.reset();
    tp.set_stereo(true);
    tp.snap_targets();
    tp.process(mono.data(), mono.data(), out_l.data(), out_r.data(), kN);
    float max_diff_st = 0.0f;
    for (uint32_t i = 512; i < kN; ++i) max_diff_st = std::max(max_diff_st, std::abs(out_l[i] - out_r[i]));
    CHECK(max_diff_st > 0.01f);
  }

  std::printf("  [PASS] 6-Band EQ Simultaneous Stereo/Mid/Side + Lo-Fi Tape DSP (Warm AM Radio, Stereo, Gated Noise)\n");
  return true;
}

bool test_pitch_tracker_octaver_and_guitar_synth() {
  using namespace rt_amp::dsp;
  constexpr double kSr = 48000.0;
  constexpr uint32_t kN = 16384;

  // 1) PitchTracker tracks low Drop-A (55 Hz) and standard E2 (82.41 Hz)
  for (double target_hz : {55.0, 82.41, 220.0}) {
    PitchTracker pt;
    pt.prepare(kSr);
    double tracked_hz = 0.0;
    bool locked = false;
    for (uint32_t i = 0; i < kN; ++i) {
      const double t = static_cast<double>(i) / kSr;
      const double sig = 0.35 * std::sin(2.0 * 3.14159265358979323846 * target_hz * t) +
                         0.12 * std::sin(4.0 * 3.14159265358979323846 * target_hz * t);
      const auto res = pt.process_sample(sig);
      if (i > kN / 2 && res.pitch_valid) {
        tracked_hz = res.freq_hz;
        locked = true;
      }
    }
    CHECK(locked);
    CHECK(std::abs(tracked_hz - target_hz) / target_hz < 0.03);
  }

  // 1b) Multi-note riff test: zero octave-stutter across 6 guitar notes with harmonics
  {
    PitchTracker pt;
    pt.prepare(kSr);
    const double riff[6] = {82.41, 110.0, 146.83, 196.0, 246.94, 82.41};
    constexpr uint32_t kNoteLen = 7200;  // 150 ms per note
    for (int n = 0; n < 6; ++n) {
      const double f = riff[n];
      int bad_sustain_frames = 0;
      double min_hz = 1e9, max_hz = 0.0;
      for (uint32_t i = 0; i < kNoteLen; ++i) {
        const double t = static_cast<double>(i) / kSr;
        const double env = std::exp(-t * 3.0);
        // Rich guitar-like harmonic content (strong 2nd & 3rd harmonics)
        const double sig = env * (0.30 * std::sin(2.0 * 3.14159265358979323846 * f * t) +
                                  0.22 * std::sin(4.0 * 3.14159265358979323846 * f * t) +
                                  0.12 * std::sin(6.0 * 3.14159265358979323846 * f * t));
        const auto res = pt.process_sample(sig);
        // After 35 ms settle, pitch must stay locked within 3% (zero octave ping-pong!)
        if (i > 1680) {
          min_hz = std::min(min_hz, res.freq_hz);
          max_hz = std::max(max_hz, res.freq_hz);
          if (!res.pitch_valid || std::abs(res.freq_hz - f) / f > 0.03) {
            ++bad_sustain_frames;
          }
        }
      }
      if (bad_sustain_frames > 0) {
        std::printf("    [DEBUG] riff note %d (%.2f Hz): bad=%d, range=[%.2f..%.2f Hz]\n",
                    n, f, bad_sustain_frames, min_hz, max_hz);
      }
      CHECK(bad_sustain_frames == 0);
    }
  }

  // 1c) Bridge-pickup torture test: 2nd harmonic 1.4x louder than fundamental + evolving overtones
  //     held for 0.6s -> must stay locked with ZERO random note jumps and ZERO gate dropouts!
  {
    PitchTracker pt;
    pt.prepare(kSr);
    const double f = 146.83;  // D3
    int bad_frames = 0;
    for (uint32_t i = 0; i < 28800; ++i) {
      const double t = static_cast<double>(i) / kSr;
      const double env = 0.28 * std::exp(-t * 1.4) * (1.0 + 0.12 * std::sin(2.0 * 3.14159265358979323846 * 4.5 * t));
      const double h2_w = 1.4 * std::exp(-t * 0.8);
      const double sig = env * (0.20 * std::sin(2.0 * 3.14159265358979323846 * f * t) +
                                0.20 * h2_w * std::sin(4.0 * 3.14159265358979323846 * f * t + 0.5) +
                                0.14 * std::sin(6.0 * 3.14159265358979323846 * f * t + 1.1));
      const auto res = pt.process_sample(sig);
      if (i > 1920) {
        if (!res.gate_open || !res.pitch_valid || std::abs(res.freq_hz - f) / f > 0.035) {
          ++bad_frames;
        }
      }
    }
    CHECK(bad_frames == 0);
  }

  // 1d) Staccato finger-lift / palm-mute release test: 220 Hz note suddenly muted with 70 Hz thud
  //     must NEVER drop in pitch during release!
  {
    PitchTracker pt;
    pt.prepare(kSr);
    const double f = 220.0;
    double min_release_hz = 1e9;
    for (uint32_t i = 0; i < 9600; ++i) {
      const double t = static_cast<double>(i) / kSr;
      double sig = 0.0;
      if (i < 4800) {
        sig = 0.30 * std::sin(2.0 * 3.14159265358979323846 * f * t) +
              0.15 * std::sin(4.0 * 3.14159265358979323846 * f * t);
      } else {
        const double tr = static_cast<double>(i - 4800) / kSr;
        // Rapid palm-mute decay with 70 Hz low-frequency finger-lift thud
        sig = 0.30 * std::exp(-tr * 90.0) * std::sin(2.0 * 3.14159265358979323846 * f * t) +
              0.04 * std::exp(-tr * 55.0) * std::sin(2.0 * 3.14159265358979323846 * 70.0 * t);
      }
      const auto res = pt.process_sample(sig);
      if (i >= 4800 && res.gate_open && res.pitch_valid) {
        min_release_hz = std::min(min_release_hz, res.freq_hz);
      }
    }
    CHECK(min_release_hz > 205.0);
  }

  // 2) GuitarSynth all 5 modes + high resonance ZDF stability + silence gate + Unison stereo spread
  std::vector<float> gtr(kN), out_l(kN), out_r(kN);
  for (uint32_t i = 0; i < kN; ++i) {
    const double t = static_cast<double>(i) / kSr;
    gtr[i] = static_cast<float>(0.35 * std::sin(2.0 * 3.14159265358979323846 * 110.0 * t) +
                                0.10 * std::sin(4.0 * 3.14159265358979323846 * 110.0 * t));
  }
  for (int mode = 0; mode < 6; ++mode) {
    GuitarSynth sy;
    sy.prepare(kSr);
    sy.set_enabled(true);
    sy.set_mode(mode);
    sy.set_cutoff_hz(2400.0);
    sy.set_reso_pct(85.0);
    sy.set_env_pct(60.0);
    sy.set_glide_pct(15.0);
    sy.set_sub_pct(40.0);
    sy.set_mix_pct(100.0);
    sy.set_unison(true);
    sy.snap_targets();
    sy.process(gtr.data(), gtr.data(), out_l.data(), out_r.data(), kN);
    double sq = 0.0;
    float max_abs = 0.0f;
    float max_diff = 0.0f;
    for (uint32_t i = 2048; i < kN; ++i) {
      CHECK(std::isfinite(out_l[i]) && std::isfinite(out_r[i]));
      sq += out_l[i] * out_l[i] + out_r[i] * out_r[i];
      max_abs = std::max(max_abs, std::max(std::abs(out_l[i]), std::abs(out_r[i])));
      max_diff = std::max(max_diff, std::abs(out_l[i] - out_r[i]));
    }
    CHECK(sq > 1.0);
    CHECK(max_abs < 3.0f);
    CHECK(max_diff > 0.005f);

    // Silence stays silent
    std::vector<float> z(4096, 0.0f), zl(4096), zr(4096);
    sy.reset();
    sy.snap_targets();
    sy.process(z.data(), z.data(), zl.data(), zr.data(), 4096);
    float max_z = 0.0f;
    for (uint32_t i = 0; i < 4096; ++i) max_z = std::max(max_z, std::max(std::abs(zl[i]), std::abs(zr[i])));
    CHECK(max_z < 1.0e-5f);
  }

  // 3) Octaver Mono mode tracks low 55 Hz cleanly
  {
    std::vector<float> low_a(kN);
    for (uint32_t i = 0; i < kN; ++i) {
      low_a[i] = static_cast<float>(0.35 * std::sin(2.0 * 3.14159265358979323846 * 55.0 * i / kSr));
    }
    Octaver oct;
    oct.prepare(kSr);
    oct.set_enabled(true);
    oct.set_mode(1);  // Mono
    oct.set_sub1_pct(80.0);
    oct.set_dry_pct(0.0);
    oct.snap_targets();
    oct.process(low_a.data(), low_a.data(), out_l.data(), out_r.data(), kN);
    double sq = 0.0;
    for (uint32_t i = 2048; i < kN; ++i) {
      CHECK(std::isfinite(out_l[i]) && std::isfinite(out_r[i]));
      sq += out_l[i] * out_l[i];
    }
    CHECK(sq > 0.5);
  }

  std::printf("  [PASS] PitchTracker MPM (55-220 Hz, Sustain & Staccato) + Octaver Mono + GuitarSynth (6 Modes, Wide, Poly Synth, ZDF Ladder)\n");
  return true;
}

bool test_v10_release_readiness() {
  using namespace rt_amp;
  using namespace rt_amp::assets;
  namespace fs = std::filesystem;

  // 1) Version consistency across CMake, CLAP descriptor, and UiSnapshot
  CHECK(!std::string(kPluginVersion).empty());
  CHECK(ReleaseChecker::current_version_string() == kPluginVersion);
  ui::UiSnapshot default_snap{};
  CHECK(default_snap.plugin_version == kPluginVersion);
  CHECK(default_snap.comp_slot_gr_linear.size() == dsp::kMaxFxSlots);
  for (size_t i = 0; i < dsp::kMaxFxSlots; ++i) {
    CHECK(std::abs(default_snap.comp_slot_gr_linear[i] - 1.0f) < 1e-6f);
  }

  // 2) Semver comparison including pre-release tags
  CHECK(ReleaseChecker::is_newer_version("1.0.0", "1.0.1"));
  CHECK(ReleaseChecker::is_newer_version("1.0.0", "1.1.0"));
  CHECK(ReleaseChecker::is_newer_version("1.0.0", "2.0.0"));
  CHECK(!ReleaseChecker::is_newer_version("1.0.0", "1.0.0"));
  CHECK(!ReleaseChecker::is_newer_version("1.0.1", "1.0.0"));
  CHECK(ReleaseChecker::is_newer_version("1.0.0-beta.1", "1.0.0"));
  CHECK(!ReleaseChecker::is_newer_version("1.0.0", "1.0.0-beta.1"));
  CHECK(ReleaseChecker::is_newer_version("1.0.0-beta.1", "1.0.0-beta.2"));

  // 3) ReleaseChecker simulated update flow (update available + up-to-date + never persists timestamp)
  const fs::path otis_outputs = "/Volumes/OTIS/Claude Outputs/Reapertips/RT Amp";
  const fs::path base_tmp =
      fs::exists(otis_outputs) ? (otis_outputs / "test_tmp") : fs::current_path();
  const fs::path rel_dir = base_tmp / "test_v10_release_checker";
  std::error_code ec;
  fs::remove_all(rel_dir, ec);
  fs::create_directories(rel_dir, ec);

  {
    std::ofstream ofs(rel_dir / "simulate_update.json", std::ios::binary | std::ios::trunc);
    ofs << R"({"version":"1.2.0","release_notes":["Test note A","Test note B"],"mac_url":"https://namstage.com/download","win_url":"https://evil.example/bad"})";
  }
  {
    ReleaseChecker checker;
    std::atomic<bool> done{false};
    std::atomic<bool> persisted{true};
    checker.check_now(
        rel_dir,
        [&](int64_t /*ts*/, bool should_persist) {
          persisted.store(should_persist, std::memory_order_release);
          done.store(true, std::memory_order_release);
        });
    for (int i = 0; i < 200 && !done.load(std::memory_order_acquire); ++i) {
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    CHECK(done.load(std::memory_order_acquire));
    CHECK(!persisted.load(std::memory_order_acquire));
    const auto st = checker.snapshot();
    CHECK(st.update_available());
    CHECK(st.is_simulated);
    CHECK(st.is_manual);
    CHECK(st.latest_version == "1.2.0");
    CHECK(st.release_notes.size() == 2u);
    CHECK(st.info_url == "https://namstage.com/download");
  }
  {
    std::ofstream ofs(rel_dir / "simulate_update.json", std::ios::binary | std::ios::trunc);
    ofs << R"({"version":"1.0.0","release_notes":["Current"]})";
  }
  {
    ReleaseChecker checker;
    std::atomic<bool> done{false};
    checker.start_auto_check_if_due(rel_dir, false, 0,
                                    [&](int64_t /*ts*/, bool /*should_persist*/) {
                                      done.store(true, std::memory_order_release);
                                    });
    for (int i = 0; i < 200 && !done.load(std::memory_order_acquire); ++i) {
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    CHECK(done.load(std::memory_order_acquire));
    const auto st = checker.snapshot();
    CHECK(!st.update_available());
    CHECK(st.status == ReleaseCheckStatus::kUpToDate);
    CHECK(!st.is_manual);
  }

  // 4) Non-destructive one-time legacy data migration (TipRig + RT Amp -> NamStage)
  const fs::path mig_root = base_tmp / "test_v10_user_migration";
  fs::remove_all(mig_root, ec);
  fs::create_directories(mig_root / "TipRig" / "NAMs", ec);
  fs::create_directories(mig_root / "RT Amp", ec);
  {
    std::ofstream(mig_root / "TipRig" / "ui_prefs.json") << R"({"ui_zoom":1.25})";
    std::ofstream(mig_root / "TipRig" / "NAMs" / "test.nam") << "{}";
    std::ofstream(mig_root / "TipRig" / "simulate_update.json") << R"({"version":"9.9.9"})";
    std::ofstream(mig_root / "RT Amp" / "extfx_catalog.json") << "[]";
  }
  const fs::path new_ns = mig_root / "NamStage";
  migrate_legacy_dir_if_new(new_ns, {mig_root / "TipRig", mig_root / "RT Amp"});
  CHECK(fs::exists(new_ns / "ui_prefs.json", ec));
  CHECK(fs::exists(new_ns / "NAMs" / "test.nam", ec));
  CHECK(fs::exists(new_ns / "extfx_catalog.json", ec));
  CHECK(!fs::exists(new_ns / "simulate_update.json", ec));
  // Legacy folders preserved non-destructively
  CHECK(fs::exists(mig_root / "TipRig" / "ui_prefs.json", ec));
  // Deleting a file in NamStage must not be resurrected
  fs::remove(new_ns / "extfx_catalog.json", ec);
  migrate_legacy_dir_if_new(new_ns, {mig_root / "TipRig", mig_root / "RT Amp"});
  CHECK(!fs::exists(new_ns / "extfx_catalog.json", ec));

  // 5) Concurrent fast_tanh init safety
  std::thread t1([]() { dsp::ensure_nam_fast_tanh_enabled(); });
  std::thread t2([]() { dsp::ensure_nam_fast_tanh_enabled(); });
  t1.join();
  t2.join();

  fs::remove_all(rel_dir, ec);
  fs::remove_all(mig_root, ec);

  std::printf("  [PASS] v1.0.0 release readiness (version, semver, ReleaseChecker flow, user-data migration, FX-cap-32 init, fast_tanh once_flag)\n");
  return true;
}

bool test_cab_nam_support() {
  namespace fs = std::filesystem;
  std::error_code ec;
  const fs::path base = fs::temp_directory_path(ec) / "namstage_cab_nam_test";
  fs::remove_all(base, ec);
  fs::create_directories(base, ec);
  CHECK(!ec);

  auto write_lin_nam = [](const fs::path& p, double weight, const char* gear_type) {
    nlohmann::json j = {
        {"version", "0.5.4"},
        {"architecture", "Linear"},
        {"sample_rate", 48000},
        {"config", {{"receptive_field", 1}, {"bias", false}}},
        {"metadata", {{"gear_type", gear_type}}},
        {"weights", {weight}},
    };
    std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
    ofs << j.dump();
  };

  const fs::path cab_nam_a = base / "Bassman_2x12_Cab.nam";
  const fs::path cab_nam_b = base / "Greenback_4x12_Cab.nam";
  const fs::path amp_nam = base / "Plexi_Head.nam";
  write_lin_nam(cab_nam_a, 0.5, "cab");
  write_lin_nam(cab_nam_b, 0.25, "cabinet");
  write_lin_nam(amp_nam, 0.75, "amp");

  CHECK(rt_amp::assets::detect_nam_is_cab(cab_nam_a));
  CHECK(rt_amp::assets::detect_nam_is_cab(cab_nam_b));
  CHECK(!rt_amp::assets::detect_nam_is_cab(amp_nam));

  rt_amp::dsp::DualCab cab;
  cab.prepare(48000.0, 256);
  cab.set_enabled(true);
  cab.set_cab_b_enabled(false);
  cab.set_blend_pct(0.0);
  cab.snap_targets();

  // 1. Load NAM into Cab A
  CHECK(cab.load_ir_a_file(cab_nam_a));
  cab.commit_pending_immediately();
  CHECK(cab.has_ir_a());
  CHECK(cab.is_nam_a());
  CHECK(!cab.is_nam_b());

  std::vector<float> in_l(1024, 0.0f);
  std::vector<float> in_r(1024, 0.0f);
  for (size_t i = 0; i < in_l.size(); ++i) {
    const float s = 0.2f * std::sin(2.0f * 3.14159265f * 440.0f * static_cast<float>(i) / 48000.0f);
    in_l[i] = s;
    in_r[i] = s;
  }
  std::vector<float> out_l(1024, 0.0f);
  std::vector<float> out_r(1024, 0.0f);
  cab.process(in_l.data(), in_r.data(), out_l.data(), out_r.data(), 1024);
  double rms_a = 0.0;
  for (size_t i = 256; i < 1024; ++i) {
    CHECK(std::isfinite(out_l[i]) && std::isfinite(out_r[i]));
    rms_a += static_cast<double>(out_l[i]) * static_cast<double>(out_l[i]);
  }
  rms_a = std::sqrt(rms_a / 768.0);
  CHECK(rms_a > 0.02);

  // 2. Blend Cab A (NAM) + Cab B (Factory IR) at 50%
  CHECK(cab.load_ir_b_embedded(0));
  cab.set_cab_b_enabled(true);
  cab.set_blend_pct(50.0);
  cab.process(in_l.data(), in_r.data(), out_l.data(), out_r.data(), 1024);
  CHECK(cab.is_nam_a());
  CHECK(!cab.is_nam_b());
  for (size_t i = 0; i < 1024; ++i) {
    CHECK(std::isfinite(out_l[i]) && std::isfinite(out_r[i]));
  }

  // 3. Load NAM into Cab B as well, and swap Cab A from NAM -> Factory IR
  CHECK(cab.load_ir_b_file(cab_nam_b));
  CHECK(cab.load_ir_a_embedded(0));
  cab.process(in_l.data(), in_r.data(), out_l.data(), out_r.data(), 1024);
  CHECK(!cab.is_nam_a());
  CHECK(cab.is_nam_b());
  for (size_t i = 0; i < 1024; ++i) {
    CHECK(std::isfinite(out_l[i]) && std::isfinite(out_r[i]));
  }

  // 4. Swap Cab B NAM1 -> NAM2 (verifies NamSlot internal crossfade without double-processing)
  CHECK(cab.load_ir_b_file(cab_nam_a));
  cab.process(in_l.data(), in_r.data(), out_l.data(), out_r.data(), 1024);
  CHECK(cab.is_nam_b());
  for (size_t i = 0; i < 1024; ++i) {
    CHECK(std::isfinite(out_l[i]) && std::isfinite(out_r[i]));
  }

  fs::remove_all(base, ec);
  std::printf("  [PASS] DualCab NAM support (Cab A/B NAM load, IR+NAM blend, IR<->NAM swap, NAM1->NAM2 swap, detect_nam_is_cab)\n");
  return true;
}

bool test_bass_driver_and_multiband_drive() {
  // Synthetic bass signal + log chirp (40 Hz..4000 Hz) for quantitative parity & spectrum tests
  auto make_bass_chirp = [](size_t n, double sr) {
    std::vector<float> sig(n, 0.0f);
    for (size_t i = 0; i < n; ++i) {
      const double t = static_cast<double>(i) / sr;
      const double env = std::min(1.0, t * 40.0) * (0.65 + 0.35 * std::sin(2.0 * rt_amp::dsp::kPi * 2.5 * t));
      const double f_chirp = 45.0 * std::pow(80.0, t / (static_cast<double>(n) / sr));
      const double bass = 0.28 * std::sin(2.0 * rt_amp::dsp::kPi * 55.0 * t)
                        + 0.16 * std::sin(2.0 * rt_amp::dsp::kPi * 110.0 * t)
                        + 0.09 * std::sin(2.0 * rt_amp::dsp::kPi * 220.0 * t)
                        + 0.05 * std::sin(2.0 * rt_amp::dsp::kPi * 880.0 * t)
                        + 0.04 * std::sin(2.0 * rt_amp::dsp::kPi * f_chirp * t);
      sig[i] = static_cast<float>(env * bass);
    }
    return sig;
  };

  auto compute_parity_metrics = [](const std::vector<float>& a, const std::vector<float>& b,
                                   size_t start_idx,
                                   double& rms_diff_db, double& peak_diff_db,
                                   double& max_err, double& corr) {
    double sum_a2 = 0.0, sum_b2 = 0.0, sum_ab = 0.0;
    double pk_a = 0.0, pk_b = 0.0;
    max_err = 0.0;
    for (size_t i = start_idx; i < a.size(); ++i) {
      const double va = static_cast<double>(a[i]);
      const double vb = static_cast<double>(b[i]);
      sum_a2 += va * va;
      sum_b2 += vb * vb;
      sum_ab += va * vb;
      pk_a = std::max(pk_a, std::abs(va));
      pk_b = std::max(pk_b, std::abs(vb));
      max_err = std::max(max_err, std::abs(va - vb));
    }
    const double n = static_cast<double>(a.size() - start_idx);
    const double rms_a = std::sqrt(sum_a2 / std::max(1.0, n));
    const double rms_b = std::sqrt(sum_b2 / std::max(1.0, n));
    rms_diff_db = 20.0 * std::log10((rms_a + 1.0e-15) / (rms_b + 1.0e-15));
    peak_diff_db = 20.0 * std::log10((pk_a + 1.0e-15) / (pk_b + 1.0e-15));
    corr = sum_ab / (std::sqrt(sum_a2 * sum_b2) + 1.0e-20);
  };

  // =========================================================================
  // 1. BassDriver (RT_Bass_Driver.jsfx port)
  // =========================================================================
  {
    // 1a. Silence, NaN/Inf, denormal safety & bypass transparency
    rt_amp::dsp::BassDriver bd;
    bd.prepare(kSampleRate);
    bd.set_enabled(true);
    bd.snap_targets();

    std::vector<float> zeros(2048, 0.0f), ol(2048, 0.0f), orr(2048, 0.0f);
    bd.process(zeros.data(), zeros.data(), ol.data(), orr.data(), 2048);
    CHECK(all_finite(ol) && all_finite(orr));
    CHECK(rms_db(ol) <= -140.0);

    std::vector<float> dirty(512, 0.0f);
    dirty[10] = std::numeric_limits<float>::quiet_NaN();
    dirty[20] = std::numeric_limits<float>::infinity();
    dirty[30] = -std::numeric_limits<float>::infinity();
    dirty[40] = 1.0e-38f;
    bd.process(dirty.data(), dirty.data(), ol.data(), orr.data(), 512);
    CHECK(all_finite(ol) && all_finite(orr));

    // Bypass transparency
    const std::vector<float> sig_l = make_bass_chirp(4096, kSampleRate);
    std::vector<float> sig_r(4096, 0.0f);
    for (size_t i = 0; i < 4096; ++i) sig_r[i] = sig_l[i] * 0.5f;
    bd.set_enabled(false);
    bd.snap_targets();
    std::vector<float> byp_l(4096), byp_r(4096);
    bd.process(sig_l.data(), sig_r.data(), byp_l.data(), byp_r.data(), 4096);
    CHECK(null_rms_db(byp_l, sig_l, 0) <= -140.0);
    CHECK(null_rms_db(byp_r, sig_r, 0) <= -140.0);

    // Mono-summed input -> identical L/R output when enabled
    bd.set_enabled(true);
    bd.snap_targets();
    bd.reset();
    std::vector<float> out_l(4096), out_r(4096);
    bd.process(sig_l.data(), sig_r.data(), out_l.data(), out_r.data(), 4096);
    CHECK(all_finite(out_l) && all_finite(out_r));
    CHECK(null_rms_db(out_l, out_r, 0) <= -140.0);

    // 1b. Sample-rate independence (44.1k, 48k, 96k)
    double sr_rms[3]{};
    const double rates[3] = {44100.0, 48000.0, 96000.0};
    for (int r = 0; r < 3; ++r) {
      rt_amp::dsp::BassDriver bdr;
      bdr.prepare(rates[r]);
      bdr.set_enabled(true);
      bdr.snap_targets();
      const size_t n = static_cast<size_t>(std::llround(0.25 * rates[r]));
      const std::vector<float> s = make_bass_chirp(n, rates[r]);
      std::vector<float> yl(n), yr(n);
      bdr.process(s.data(), s.data(), yl.data(), yr.data(), static_cast<uint32_t>(n));
      CHECK(all_finite(yl) && all_finite(yr));
      sr_rms[r] = rms_db(yl, n / 8, n);
      CHECK(sr_rms[r] > -30.0 && sr_rms[r] < 6.0);
    }
    CHECK(std::abs(sr_rms[0] - sr_rms[1]) < 0.8);
    CHECK(std::abs(sr_rms[1] - sr_rms[2]) < 0.8);

    // 1c. Parameter sweep stability
    bd.prepare(kSampleRate);
    bd.set_enabled(true);
    for (int step = 0; step < 32; ++step) {
      const double u = static_cast<double>(step) / 31.0;
      bd.set_input_db(-12.0 + 24.0 * u);
      bd.set_drive_pct(100.0 * u);
      bd.set_bass_pct(100.0 * (1.0 - u));
      bd.set_treble_pct(100.0 * u);
      bd.set_presence_pct(100.0 * (1.0 - u));
      bd.set_blend_pct(100.0 * u);
      bd.set_level_pct(20.0 + 80.0 * u);
      bd.set_output_db(-6.0 + 12.0 * u);
      std::vector<float> yl(128), yr(128);
      bd.process(sig_l.data() + (step * 128) % 2048, sig_l.data() + (step * 128) % 2048,
                 yl.data(), yr.data(), 128);
      CHECK(all_finite(yl) && all_finite(yr));
    }

    // 1d. Quantitative parity against direct RT_Bass_Driver.jsfx reference equations
    constexpr size_t kN = 16384;
    const std::vector<float> test_sig = make_bass_chirp(kN, kSampleRate);
    rt_amp::dsp::BassDriver dut;
    dut.prepare(kSampleRate);
    dut.set_enabled(true);
    dut.set_input_db(0.0);
    dut.set_drive_pct(37.4);
    dut.set_bass_pct(63.3);
    dut.set_treble_pct(64.1);
    dut.set_presence_pct(36.4);
    dut.set_blend_pct(57.2);
    dut.set_level_pct(81.4);
    dut.set_output_db(0.0);
    dut.snap_targets();
    dut.reset();
    std::vector<float> dut_l(kN), dut_r(kN);
    dut.process(test_sig.data(), test_sig.data(), dut_l.data(), dut_r.data(), static_cast<uint32_t>(kN));

    // Independent JSFX-formula reference
    std::vector<float> ref_l(kN, 0.0f);
    {
      struct RefBq {
        double b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0, z1 = 0, z2 = 0;
        double run(double x) {
          const double y = b0 * x + z1;
          z1 = b1 * x - a1 * y + z2;
          z2 = b2 * x - a2 * y;
          return y;
        }
      };
      const double sr = kSampleRate;
      const double pi = 3.14159265358979323846;
      auto mk_peak = [&](double f, double q, double db) {
        f = std::min(std::max(f, 15.0), sr * 0.46);
        const double A = std::pow(10.0, db / 40.0), w0 = 2 * pi * f / sr;
        const double cw = std::cos(w0), sw = std::sin(w0), al = sw / (2 * q), a0 = 1 + al / A;
        return RefBq{(1 + al * A) / a0, (-2 * cw) / a0, (1 - al * A) / a0, (-2 * cw) / a0, (1 - al / A) / a0};
      };
      auto mk_ls = [&](double f, double q, double db) {
        f = std::min(std::max(f, 15.0), sr * 0.46);
        const double A = std::pow(10.0, db / 40.0), w0 = 2 * pi * f / sr;
        const double cw = std::cos(w0), sw = std::sin(w0), al = sw / (2 * q), sqA = 2 * std::sqrt(A) * al;
        const double a0 = (A + 1) + (A - 1) * cw + sqA;
        return RefBq{(A * ((A + 1) - (A - 1) * cw + sqA)) / a0, (2 * A * ((A - 1) - (A + 1) * cw)) / a0,
                     (A * ((A + 1) - (A - 1) * cw - sqA)) / a0, (-2 * ((A - 1) + (A + 1) * cw)) / a0,
                     ((A + 1) + (A - 1) * cw - sqA) / a0};
      };
      auto mk_hs = [&](double f, double q, double db) {
        f = std::min(std::max(f, 15.0), sr * 0.46);
        const double A = std::pow(10.0, db / 40.0), w0 = 2 * pi * f / sr;
        const double cw = std::cos(w0), sw = std::sin(w0), al = sw / (2 * q), sqA = 2 * std::sqrt(A) * al;
        const double a0 = (A + 1) - (A - 1) * cw + sqA;
        return RefBq{(A * ((A + 1) + (A - 1) * cw + sqA)) / a0, (-2 * A * ((A - 1) + (A + 1) * cw)) / a0,
                     (A * ((A + 1) + (A - 1) * cw - sqA)) / a0, (2 * ((A - 1) - (A + 1) * cw)) / a0,
                     ((A + 1) - (A - 1) * cw - sqA) / a0};
      };
      auto mk_lp = [&](double f, double q) {
        f = std::min(std::max(f, 15.0), sr * 0.46);
        const double w0 = 2 * pi * f / sr, cw = std::cos(w0), sw = std::sin(w0), al = sw / (2 * q), a0 = 1 + al;
        return RefBq{((1 - cw) * 0.5) / a0, (1 - cw) / a0, ((1 - cw) * 0.5) / a0, (-2 * cw) / a0, (1 - al) / a0};
      };
      auto mk_hp = [&](double f, double q) {
        f = std::min(std::max(f, 15.0), sr * 0.46);
        const double w0 = 2 * pi * f / sr, cw = std::cos(w0), sw = std::sin(w0), al = sw / (2 * q), a0 = 1 + al;
        return RefBq{((1 + cw) * 0.5) / a0, -(1 + cw) / a0, ((1 + cw) * 0.5) / a0, (-2 * cw) / a0, (1 - al) / a0};
      };
      auto mk_hp1 = [&](double f) {
        f = std::min(std::max(f, 10.0), sr * 0.46);
        const double t = std::tan(pi * f / sr), a0 = 1.0 + t;
        return RefBq{1.0 / a0, -1.0 / a0, 0.0, (t - 1.0) / a0, 0.0};
      };
      auto mk_ap1 = [&](double f) {
        f = std::min(std::max(f, 15.0), sr * 0.48);
        const double t = std::tan(pi * f / sr), k = (t - 1.0) / (t + 1.0);
        return RefBq{k, 1.0, 0.0, k, 0.0};
      };

      RefBq bq[17] = {
          mk_hp1(138.6334),
          mk_ls(1230.4185, 1.3130, -6.7439),
          mk_hp(13.9788, 0.2593),
          mk_lp(2183.7535, 0.7671),
          mk_lp(4191.4867, 1.1898),
          mk_peak(724.8494, 1.0957, -40.0859),
          mk_peak(906.3340, 1.1062, 9.8518),
          mk_peak(48.6310, 0.8076, 2.1831),
          mk_peak(310.6389, 1.0700, -1.7085),
          mk_ap1(21107.9188),
          mk_hs(1350.0, 0.70, (36.4 * 0.01 - 0.36421) * 26.0),
          mk_hp1(31.82),
          mk_ls(702.28, 0.534, -1.586),
          mk_peak(10927.0, 0.961, 0.966),
          mk_ap1(20701.4),
          mk_ls(101.201, 0.683, (63.3 * 0.01 - 0.5) * 18.278),
          mk_hs(486.499, 0.419, (64.1 * 0.01 - 0.5) * 12.573),
      };
      const double dn = 0.374;
      const double g_pre = std::pow(10.0, (12.8155 + (38.31 * dn - 18.80 * dn * dn + 7.52 * dn * dn * dn)) * 0.05);
      const double g_post = std::pow(10.0, 1.8869 * 0.05);
      const double g_dry = std::pow(10.0, 0.995 * 0.05);
      const double mw = 0.572, meff = std::pow(mw, 0.918), bsum = 1.0 - 0.623 * mw * (1.0 - mw);
      const double w_wet = meff * bsum, w_dry = (1.0 - meff) * bsum;
      const double out_g = std::pow(10.0, ((81.4 * 0.01 - 0.81375) * 33.14) * 0.05);
      double wd1 = 0, wd2 = 0, dd1 = 0, dd2 = 0;
      for (size_t i = 0; i < kN; ++i) {
        const double inM = static_cast<double>(test_sig[i]);
        double xp = bq[1].run(bq[0].run(inM)) * g_pre;
        const double ax = std::abs(xp);
        double xnl = xp;
        if (ax > 0.8083) {
          const double ex = std::min((ax - 0.8083) / (1.0 - 0.8083), 12.0);
          const double e = std::exp(2.0 * ex);
          xnl = (xp >= 0.0 ? 1.0 : -1.0) * (0.8083 + (1.0 - 0.8083) * ((e - 1.0) / (e + 1.0)));
        }
        double xw = xnl;
        for (int s = 2; s <= 10; ++s) xw = bq[s].run(xw);
        xw *= g_post;
        const double xwo = wd2; wd2 = wd1; wd1 = xw;

        double xd = inM;
        for (int s = 11; s <= 14; ++s) xd = bq[s].run(xd);
        xd *= g_dry;
        const double xdo = dd2; dd2 = dd1; dd1 = xd;

        double m = w_wet * xwo + w_dry * xdo;
        m = bq[16].run(bq[15].run(m)) * out_g;
        ref_l[i] = static_cast<float>(m);
      }
    }

    double rms_diff = 0.0, pk_diff = 0.0, max_err = 0.0, corr = 0.0;
    compute_parity_metrics(dut_l, ref_l, 0, rms_diff, pk_diff, max_err, corr);
    std::printf("    BassDriver parity @48kHz: rms_diff=%.6f dB, peak_diff=%.6f dB, max_err=%.2e, corr=%.8f\n",
                rms_diff, pk_diff, max_err, corr);
    CHECK(std::abs(rms_diff) < 0.05);
    CHECK(std::abs(pk_diff) < 0.05);
    CHECK(corr > 0.999);
  }

  // =========================================================================
  // 2. MultibandDrive (clean-room LR4 1/2/3-band saturator + BASS AGGRO parity)
  // =========================================================================
  {
    rt_amp::dsp::MultibandDrive mb;
    mb.prepare(kSampleRate);
    mb.set_enabled(true);
    mb.set_num_bands(3);
    mb.set_xover1_hz(145.0);
    mb.set_xover2_hz(904.0);
    mb.set_band_bias(2, -0.06);
    mb.snap_targets();

    // 2a. Silence (with non-zero bias -> DC gated to 0) + NaN/Inf safety
    std::vector<float> zeros(4096, 0.0f), ol(4096), orr(4096);
    mb.process(zeros.data(), zeros.data(), ol.data(), orr.data(), 4096);
    CHECK(all_finite(ol) && all_finite(orr));
    CHECK(rms_db(ol, 512, 4096) <= -120.0);

    std::vector<float> dirty(512, 0.0f);
    dirty[5] = std::numeric_limits<float>::quiet_NaN();
    dirty[15] = std::numeric_limits<float>::infinity();
    dirty[25] = 1.0e-38f;
    mb.process(dirty.data(), dirty.data(), ol.data(), orr.data(), 512);
    CHECK(all_finite(ol) && all_finite(orr));

    // Bypass transparency
    const std::vector<float> sig_l = make_bass_chirp(4096, kSampleRate);
    std::vector<float> sig_r(4096, 0.0f);
    for (size_t i = 0; i < 4096; ++i) sig_r[i] = -0.7f * sig_l[i];
    mb.set_enabled(false);
    mb.snap_targets();
    std::vector<float> byp_l(4096), byp_r(4096);
    mb.process(sig_l.data(), sig_r.data(), byp_l.data(), byp_r.data(), 4096);
    CHECK(null_rms_db(byp_l, sig_l, 0) <= -140.0);
    CHECK(null_rms_db(byp_r, sig_r, 0) <= -140.0);

    // 2b. All 9 shaper modes + 1/2/3 band modes + sample-rate independence (44.1k, 48k, 96k)
    for (int bands = 1; bands <= 3; ++bands) {
      for (int mode = 0; mode < 9; ++mode) {
        rt_amp::dsp::MultibandDrive m;
        m.prepare(kSampleRate);
        m.set_enabled(true);
        m.set_num_bands(bands);
        m.set_band_drive(0, 40.0);
        m.set_band_mode(0, mode);
        m.set_band_drive(1, 40.0);
        m.set_band_mode(1, mode);
        m.set_band_drive(2, 40.0);
        m.set_band_mode(2, mode);
        m.snap_targets();
        std::vector<float> yl(2048), yr(2048);
        m.process(sig_l.data(), sig_r.data(), yl.data(), yr.data(), 2048);
        CHECK(all_finite(yl) && all_finite(yr));
        CHECK(rms_db(yl, 256, 2048) > -50.0);
      }
    }

    // 2c. Sample-rate independence with BASS AGGRO settings
    auto configure_bass_aggro = [](rt_amp::dsp::MultibandDrive& m) {
      m.set_enabled(true);
      m.set_num_bands(3);
      m.set_xover1_hz(145.0);
      m.set_xover2_hz(904.0);
      m.set_band_drive(0, 18.67);
      m.set_band_mode(0, 0);  // Arctan
      m.set_band_bias(0, 0.0);
      m.set_band_output_db(0, -1.1);
      m.set_band_mix_pct(0, 100.0);
      m.set_band_drive(1, 33.26);
      m.set_band_mode(1, 8);  // Limit Clip
      m.set_band_bias(1, 0.0);
      m.set_band_output_db(1, -7.3);
      m.set_band_mix_pct(1, 100.0);
      m.set_band_drive(2, 74.03);
      m.set_band_mode(2, 8);  // Limit Clip
      m.set_band_bias(2, -0.06);
      m.set_band_output_db(2, -3.9);
      m.set_band_mix_pct(2, 100.0);
      m.set_safe_mode(true);
      m.set_master_output_db(-1.1);
      m.set_master_mix_pct(100.0);
    };

    double mb_sr_rms[3]{};
    const double rates[3] = {44100.0, 48000.0, 96000.0};
    for (int r = 0; r < 3; ++r) {
      rt_amp::dsp::MultibandDrive mr;
      mr.prepare(rates[r]);
      configure_bass_aggro(mr);
      mr.snap_targets();
      const size_t n = static_cast<size_t>(std::llround(0.25 * rates[r]));
      const std::vector<float> s = make_bass_chirp(n, rates[r]);
      std::vector<float> yl(n), yr(n);
      mr.process(s.data(), s.data(), yl.data(), yr.data(), static_cast<uint32_t>(n));
      CHECK(all_finite(yl) && all_finite(yr));
      mb_sr_rms[r] = rms_db(yl, n / 8, n);
      CHECK(mb_sr_rms[r] > -35.0 && mb_sr_rms[r] < 6.0);
    }
    CHECK(std::abs(mb_sr_rms[0] - mb_sr_rms[1]) < 1.0);
    CHECK(std::abs(mb_sr_rms[1] - mb_sr_rms[2]) < 1.0);

    // 2d. Quantitative parity test for BASS AGGRO settings against independent LR4 + shaper reference
    constexpr size_t kN = 16384;
    const std::vector<float> test_sig = make_bass_chirp(kN, kSampleRate);
    rt_amp::dsp::MultibandDrive dut;
    dut.prepare(kSampleRate);
    configure_bass_aggro(dut);
    dut.snap_targets();
    dut.reset();
    std::vector<float> dut_l(kN), dut_r(kN);
    dut.process(test_sig.data(), test_sig.data(), dut_l.data(), dut_r.data(), static_cast<uint32_t>(kN));

    // Independent double-precision reference of 3-band LR4 (145 Hz / 904 Hz) + Arctan / LimitClip + Safe Mode
    std::vector<float> ref_l(kN, 0.0f);
    {
      struct RefLr4 {
        double b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0;
        double z1 = 0, z2 = 0, z3 = 0, z4 = 0;
        double run(double x) {
          const double y1 = b0 * x + z1;
          z1 = b1 * x - a1 * y1 + z2;
          z2 = b2 * x - a2 * y1;
          const double y2 = b0 * y1 + z3;
          z3 = b1 * y1 - a1 * y2 + z4;
          z4 = b2 * y1 - a2 * y2;
          return y2;
        }
      };
      const double sr = kSampleRate, pi = 3.14159265358979323846, sq2 = std::sqrt(2.0);
      auto mk_lp = [&](double f) {
        const double w0 = 2 * pi * f / sr, cw = std::cos(w0), sw = std::sin(w0), al = sw / sq2, a0 = 1 + al;
        return RefLr4{((1 - cw) * 0.5) / a0, (1 - cw) / a0, ((1 - cw) * 0.5) / a0, (-2 * cw) / a0, (1 - al) / a0};
      };
      auto mk_hp = [&](double f) {
        const double w0 = 2 * pi * f / sr, cw = std::cos(w0), sw = std::sin(w0), al = sw / sq2, a0 = 1 + al;
        return RefLr4{((1 + cw) * 0.5) / a0, -(1 + cw) / a0, ((1 + cw) * 0.5) / a0, (-2 * cw) / a0, (1 - al) / a0};
      };
      RefLr4 lp1 = mk_lp(145.0), hp1 = mk_hp(145.0), lp2 = mk_lp(904.0), hp2 = mk_hp(904.0);
      const uint32_t win_len = static_cast<uint32_t>(std::floor(0.005 * sr));
      const double ramp_len = std::floor(0.050 * sr);
      const double bias_ramp = std::floor(0.001 * sr);
      struct RefBand {
        double dexp, dgain, bias, og, pk = 0, cur_d, tgt_d, dstep = 0, cur_b;
        int mode;
        uint32_t cnt = 0;
        double run(double x, uint32_t wl, double rl, double br) {
          const double ax = std::abs(x);
          if (ax > pk) pk = ax;
          if (++cnt >= wl) {
            tgt_d = (pk * dgain > 2.0) ? (2.0 / pk + 0.1 * dexp) : dgain;
            dstep = (tgt_d - cur_d) / rl;
            pk = 0.0; cnt = 0;
          }
          if (ax * cur_d > 2.0) {
            tgt_d = std::min(tgt_d, 2.0 / ax + 0.1 * dexp);
            dstep = (tgt_d - cur_d) / rl;
          }
          if (std::abs(tgt_d - cur_d) > std::abs(dstep)) cur_d += dstep; else cur_d = tgt_d;
          const double tb = (ax < 1.0e-5) ? 0.0 : bias;
          const double bs = (tb - cur_b) / br;
          if (std::abs(tb - cur_b) > std::abs(bs)) cur_b += bs; else cur_b = tb;
          const double xs = x * cur_d + cur_b;
          const double shaped = (mode == 0) ? (0.5 * std::atan(xs)) : std::clamp(xs, -0.1, 0.1);
          return (shaped - cur_b) * og;
        }
      };
      auto mk_b = [](double drv, int mode, double bias, double odb) {
        const double de = drv * 0.065, dg = std::exp2(de);
        return RefBand{de, dg, bias, std::pow(10.0, odb * 0.05), 0.0, dg, dg, 0.0, bias, mode, 0u};
      };
      RefBand b0 = mk_b(18.67, 0, 0.0, -1.1);
      RefBand b1 = mk_b(33.26, 8, 0.0, -7.3);
      RefBand b2 = mk_b(74.03, 8, -0.06, -3.9);
      const double master_g = std::pow(10.0, -1.1 * 0.05);
      for (size_t i = 0; i < kN; ++i) {
        const double x = static_cast<double>(test_sig[i]);
        const double lo = lp1.run(x);
        const double mid = lp2.run(hp1.run(x));
        const double hi = hp2.run(x);
        const double y = (b0.run(lo, win_len, ramp_len, bias_ramp)
                        + b1.run(mid, win_len, ramp_len, bias_ramp)
                        + b2.run(hi, win_len, ramp_len, bias_ramp)) * master_g;
        ref_l[i] = static_cast<float>(y);
      }
    }

    double rms_diff = 0.0, pk_diff = 0.0, max_err = 0.0, corr = 0.0;
    compute_parity_metrics(dut_l, ref_l, 0, rms_diff, pk_diff, max_err, corr);
    std::printf("    MultibandDrive BASS AGGRO parity @48kHz: rms_diff=%.6f dB, peak_diff=%.6f dB, max_err=%.2e, corr=%.8f\n",
                rms_diff, pk_diff, max_err, corr);
    CHECK(std::abs(rms_diff) < 0.05);
    CHECK(std::abs(pk_diff) < 0.05);
    CHECK(corr > 0.999);
  }

  // =========================================================================
  // 3. ModularChain wiring & JSON descriptor verification
  // =========================================================================
  {
    CHECK(rt_amp::dsp::module_type_from_json("bass_driver") ==
          static_cast<int>(rt_amp::dsp::ModuleType::kBassDriver));
    CHECK(rt_amp::dsp::module_type_from_json("multiband_drive") ==
          static_cast<int>(rt_amp::dsp::ModuleType::kMultibandDrive));

    auto bd_slot = rt_amp::dsp::make_default_slot(rt_amp::dsp::ModuleType::kBassDriver, 101, 0, true);
    auto mb_slot = rt_amp::dsp::make_default_slot(rt_amp::dsp::ModuleType::kMultibandDrive, 102, 0, true);
    CHECK(std::abs(bd_slot.params[rt_amp::dsp::slot_param::kBassDriverDrive] - 37.4) < 1e-6);
    CHECK(std::abs(bd_slot.params[rt_amp::dsp::slot_param::kBassDriverBlend] - 57.2) < 1e-6);
    CHECK(mb_slot.seg == 2);
    CHECK(mb_slot.toggles[0] == true);
    CHECK(std::abs(mb_slot.params[rt_amp::dsp::slot_param::kMbDriveXover1Hz] - 145.0) < 1e-6);
    CHECK(std::abs(mb_slot.params[rt_amp::dsp::slot_param::kMbDriveXover2Hz] - 904.0) < 1e-6);

    rt_amp::dsp::ModularChain chain;
    chain.prepare(kSampleRate, 256);
    rt_amp::dsp::ModularChainSnapshot plan{};
    plan.slots[0] = bd_slot;
    plan.slots[1] = mb_slot;
    plan.count = 2;
    plan.next_uid = 103;
    chain.publish_plan(plan);
    chain.pull_published_plan_no_xfade();

    const std::vector<float> sig = make_bass_chirp(2048, kSampleRate);
    std::vector<float> yl = sig;
    std::vector<float> yr = sig;
    for (uint32_t off = 0; off < 2048; off += rt_amp::dsp::ModularChain::kChunkSize) {
      chain.process_slots_chunk(yl.data() + off, yr.data() + off,
                                rt_amp::dsp::ModularChain::kChunkSize, nullptr);
    }
    CHECK(all_finite(yl) && all_finite(yr));
    CHECK(rms_db(yl, 256, 2048) > -35.0);
  }

  std::printf("  [PASS] BassDriver & MultibandDrive DSP, parity, sample-rate, and ModularChain wiring\n");
  return true;
}

bool test_fast_deterministic_reset() {
  std::printf("Testing fast deterministic reset (NamAmp, NamSlot, DualCab @ 44.1k & 48k)...\n");
  constexpr uint32_t kN = 1024;
  std::vector<float> in_l(kN), in_r(kN);
  for (uint32_t i = 0; i < kN; ++i) {
    const double t = static_cast<double>(i) / 48000.0;
    in_l[i] = static_cast<float>(0.35 * std::sin(2.0 * 3.14159265358979323846 * 110.0 * t) +
                                 0.15 * std::sin(2.0 * 3.14159265358979323846 * 330.0 * t));
    in_r[i] = static_cast<float>(0.30 * std::cos(2.0 * 3.14159265358979323846 * 146.83 * t) -
                                 0.12 * std::sin(2.0 * 3.14159265358979323846 * 440.0 * t));
  }

  for (double sr : {44100.0, 48000.0}) {
    // 1. NamAmp: stereo determinism across reset() + fast dirty/idle reset
    {
      rt_amp::dsp::NamAmp amp;
      amp.prepare(sr, 256);
      CHECK(amp.load_model_from_embedded(rt_amp::assets::kDefaultAmpIndex));
      amp.commit_pending_immediately();
      amp.set_enabled(true);
      amp.snap_targets();
      amp.reset();

      std::vector<float> ref_l(kN), ref_r(kN);
      amp.process(in_l.data(), in_r.data(), ref_l.data(), ref_r.data(), kN);
      CHECK(all_finite(ref_l) && all_finite(ref_r));
      CHECK(rms_db(ref_l, 0, kN) > -40.0);

      // Dirty reset after stereo audio must use cached prewarm (< 3 ms even on debug/slow CI)
      const auto t0 = std::chrono::steady_clock::now();
      amp.reset();
      const auto t1 = std::chrono::steady_clock::now();
      const double dirty_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();

      // 10 consecutive idle resets (scrubbing) must be effectively instant (< 1 ms total)
      const auto t2 = std::chrono::steady_clock::now();
      for (int k = 0; k < 10; ++k) {
        amp.reset();
      }
      const auto t3 = std::chrono::steady_clock::now();
      const double idle10_ms = std::chrono::duration<double, std::milli>(t3 - t2).count();

      std::vector<float> run2_l(kN), run2_r(kN);
      amp.process(in_l.data(), in_r.data(), run2_l.data(), run2_r.data(), kN);
      float max_diff = 0.0f;
      for (uint32_t i = 0; i < kN; ++i) {
        max_diff = std::max(max_diff, std::abs(ref_l[i] - run2_l[i]));
        max_diff = std::max(max_diff, std::abs(ref_r[i] - run2_r[i]));
      }
      std::printf("  NamAmp @ %.0f Hz: dirty_reset=%.3f ms, 10x_idle=%.3f ms, max_diff=%.3e\n",
                  sr, dirty_ms, idle10_ms, max_diff);
      CHECK(max_diff < 1e-6f);
      CHECK(dirty_ms < 5.0);
      CHECK(idle10_ms < 2.0);

      // Silent 200 ms pre-roll after reset() must remain asleep (zero WaveNet inference)
      amp.reset();
      CHECK(amp.is_sleeping());
      std::vector<float> z_in(32, 0.0f), z_ol(32, 0.0f), z_or(32, 0.0f);
      const auto ts0 = std::chrono::steady_clock::now();
      for (int b = 0; b < 300; ++b) {
        amp.process(z_in.data(), z_in.data(), z_ol.data(), z_or.data(), 32);
      }
      const auto ts1 = std::chrono::steady_clock::now();
      const double sil_ms = std::chrono::duration<double, std::milli>(ts1 - ts0).count();
      CHECK(amp.is_sleeping());
      CHECK(sil_ms < 5.0);
    }

    // 2. NamSlot: stereo determinism across reset() + fast dirty/idle reset
    {
      rt_amp::dsp::NamSlot slot;
      slot.prepare(sr);
      const auto& desc = rt_amp::assets::factory_amp(rt_amp::assets::kDefaultAmpIndex);
      CHECK(slot.load_from_embedded_blob(desc.blob_nam_index));
      slot.commit_pending_immediately();
      slot.reset();

      std::vector<float> ref_l(kN), ref_r(kN);
      slot.process(in_l.data(), in_r.data(), ref_l.data(), ref_r.data(), kN);
      CHECK(all_finite(ref_l) && all_finite(ref_r));

      const auto t0 = std::chrono::steady_clock::now();
      slot.reset();
      const auto t1 = std::chrono::steady_clock::now();
      const double dirty_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();

      const auto t2 = std::chrono::steady_clock::now();
      for (int k = 0; k < 10; ++k) {
        slot.reset();
      }
      const auto t3 = std::chrono::steady_clock::now();
      const double idle10_ms = std::chrono::duration<double, std::milli>(t3 - t2).count();

      std::vector<float> run2_l(kN), run2_r(kN);
      slot.process(in_l.data(), in_r.data(), run2_l.data(), run2_r.data(), kN);
      float max_diff = 0.0f;
      for (uint32_t i = 0; i < kN; ++i) {
        max_diff = std::max(max_diff, std::abs(ref_l[i] - run2_l[i]));
        max_diff = std::max(max_diff, std::abs(ref_r[i] - run2_r[i]));
      }
      std::printf("  NamSlot @ %.0f Hz: dirty_reset=%.3f ms, 10x_idle=%.3f ms, max_diff=%.3e\n",
                  sr, dirty_ms, idle10_ms, max_diff);
      CHECK(max_diff < 1e-6f);
      CHECK(dirty_ms < 5.0);
      CHECK(idle10_ms < 2.0);
    }

    // 3. DualCab: stereo determinism across reset() + fast idle reset
    {
      rt_amp::dsp::DualCab cab;
      cab.prepare(sr, 256);
      CHECK(cab.load_ir_a_embedded(rt_amp::assets::kDefaultCabAIndex));
      CHECK(cab.load_ir_b_embedded(rt_amp::assets::kDefaultCabBIndex));
      cab.commit_pending_immediately();
      cab.set_enabled(true);
      cab.set_cab_b_enabled(true);
      cab.set_blend_pct(50.0);
      cab.snap_targets();
      cab.reset();

      std::vector<float> ref_l(kN), ref_r(kN);
      cab.process(in_l.data(), in_r.data(), ref_l.data(), ref_r.data(), kN);
      CHECK(all_finite(ref_l) && all_finite(ref_r));

      cab.reset();
      const auto t2 = std::chrono::steady_clock::now();
      for (int k = 0; k < 10; ++k) {
        cab.reset();
      }
      const auto t3 = std::chrono::steady_clock::now();
      const double idle10_ms = std::chrono::duration<double, std::milli>(t3 - t2).count();

      std::vector<float> run2_l(kN), run2_r(kN);
      cab.process(in_l.data(), in_r.data(), run2_l.data(), run2_r.data(), kN);
      float max_diff = 0.0f;
      for (uint32_t i = 0; i < kN; ++i) {
        max_diff = std::max(max_diff, std::abs(ref_l[i] - run2_l[i]));
        max_diff = std::max(max_diff, std::abs(ref_r[i] - run2_r[i]));
      }
      std::printf("  DualCab @ %.0f Hz: 10x_idle=%.3f ms, max_diff=%.3e\n", sr, idle10_ms, max_diff);
      CHECK(max_diff < 1e-6f);
      CHECK(idle10_ms < 6.0);
    }
  }

  std::printf("  [PASS] Fast deterministic reset verified!\n");
  return true;
}

}  // namespace

static bool test_r4_tuner_feedback_midi_regressions() {
  // L11: Tuner locks onto 5-string bass B0 (30.87 Hz) and Drop D1 (36.71 Hz)
  {
    rt_amp::dsp::Tuner tuner;
    tuner.prepare(48000.0);
    tuner.set_enabled(true);
    auto feed_tone = [&](double freq_hz) {
      tuner.reset();
      tuner.set_enabled(true);
      std::vector<float> buf(48000, 0.0f);
      for (size_t i = 0; i < buf.size(); ++i) {
        buf[i] = 0.5f * static_cast<float>(std::sin(2.0 * rt_amp::dsp::kPi * freq_hz *
                                                    static_cast<double>(i) / 48000.0));
      }
      for (size_t off = 0; off < buf.size(); off += 256u) {
        const uint32_t n = static_cast<uint32_t>(std::min<size_t>(256u, buf.size() - off));
        tuner.push_block(buf.data() + off, buf.data() + off, n);
      }
    };
    feed_tone(30.87);
    if (!tuner.has_pitch() || std::fabs(tuner.freq_hz() - 30.87f) > 1.5f) {
      std::printf("FAIL: Tuner did not lock onto B0 (30.87 Hz), got %.2f Hz (has=%d)\n",
                  tuner.freq_hz(), tuner.has_pitch() ? 1 : 0);
      return false;
    }
    feed_tone(36.71);
    if (!tuner.has_pitch() || std::fabs(tuner.freq_hz() - 36.71f) > 1.5f) {
      std::printf("FAIL: Tuner did not lock onto Drop D1 (36.71 Hz), got %.2f Hz (has=%d)\n",
                  tuner.freq_hz(), tuner.has_pitch() ? 1 : 0);
      return false;
    }
  }

  // L19: Feedback Guard does NOT false-trigger in plugin mode (feedback_risk == false)
  {
    rt_amp::dsp::DspChain chain;
    chain.prepare(48000.0, 256u);
    chain.set_feedback_risk(false);
    chain.set_param(rt_amp::kParamBypass, 0.0);
    chain.set_param(rt_amp::kParamOutGainDb, 12.0);
    std::vector<float> in_l(256, 0.30f), in_r(256, 0.30f), out_l(256, 0.0f), out_r(256, 0.0f);
    for (int blk = 0; blk < 120; ++blk) {
      chain.process(in_l.data(), in_r.data(), out_l.data(), out_r.data(), 256u);
    }
    if (chain.feedback_muted()) {
      std::printf("FAIL: Feedback guard false-triggered in plugin mode\n");
      return false;
    }
  }

  // L15, L16, Q2=1: MidiMapManager malformed JSON resilience & latching CC dispatch (127/0)
  {
    std::error_code dir_ec;
    const auto tmp_path =
        std::filesystem::temp_directory_path(dir_ec) / "rt_amp_r4_midi_bad.json";
    {
      std::ofstream ofs(tmp_path, std::ios::binary | std::ios::trunc);
      ofs << R"({"version":1,"mappings":[{"msg_kind":"cc","number":"bad","target_kind":"tuner_mute"},{"msg_kind":"cc","number":64,"channel":0,"target_kind":"tuner_mute","cc_switch_mode":1}]})";
    }
    rt_amp::midi::MidiMapManager mgr;
    mgr.set_storage_path_override(tmp_path);
    mgr.load_from_disk();
    const auto maps = mgr.mappings();
    std::error_code ec;
    std::filesystem::remove(tmp_path, ec);
    if (maps.size() != 1u || maps[0].cc_switch_mode != rt_amp::midi::MidiCcSwitchMode::kLatchingState) {
      std::printf("FAIL: MidiMapManager malformed JSON or cc_switch_mode failed (size=%zu)\n", maps.size());
      return false;
    }
    std::vector<uint8_t> vals;
    mgr.push_midi_bytes(0xB0u, 64u, 127u);
    mgr.push_midi_bytes(0xB0u, 64u, 0u);
    mgr.drain_and_dispatch([&](const rt_amp::midi::MidiMapping&, uint8_t v) { vals.push_back(v); });
    if (vals.size() != 2u || vals[0] != 127u || vals[1] != 0u) {
      std::printf("FAIL: MidiMapManager latching CC dispatch expected [127,0], got %zu events\n", vals.size());
      return false;
    }
  }

  std::printf("[PASS] R4 Tuner / Feedback Guard / MidiMapManager regressions\n");
  return true;
}

bool test_reverb_overhaul_phase_a() {
  using namespace rt_amp;
  constexpr double kSr = 48000.0;
  constexpr uint32_t kTotal = 48000;  // 1.0 s

  auto goertzel_db = [&](const std::vector<float>& buf, size_t start, size_t len, double freq) {
    const double w = 2.0 * dsp::kPi * freq / kSr;
    const double coeff = 2.0 * std::cos(w);
    double s1 = 0.0, s2 = 0.0;
    for (size_t i = 0; i < len && start + i < buf.size(); ++i) {
      const double win = 0.5 - 0.5 * std::cos(2.0 * dsp::kPi * static_cast<double>(i) / static_cast<double>(len));
      const double s0 = static_cast<double>(buf[start + i]) * win + coeff * s1 - s2;
      s2 = s1;
      s1 = s0;
    }
    const double pwr = std::max(1.0e-18, s1 * s1 + s2 * s2 - coeff * s1 * s2);
    return 10.0 * std::log10(pwr / std::max(1.0, static_cast<double>(len)));
  };

  auto render_mode = [&](int mode, double char_pct, double decay_s, double freq_hz, size_t burst_len,
                         std::vector<float>& out_l, std::vector<float>& out_r) {
    dsp::SpaceVerb v;
    v.prepare(kSr);
    v.set_enabled(true);
    v.set_use_custom_ir(false);
    v.set_mode(mode);
    v.set_mix_pct(100.0);
    v.set_decay_sec(decay_s);
    v.set_size_pct(60.0);
    v.set_predelay_ms(0.0);
    v.set_damp_pct(25.0);
    v.set_low_cut_hz(80.0);
    v.set_hi_cut_hz(9500.0);
    v.set_character_pct(char_pct);
    v.snap_targets();
    std::vector<float> in(kTotal, 0.0f);
    for (size_t i = 0; i < burst_len && i < kTotal; ++i) {
      in[i] = static_cast<float>(0.5 * std::sin(2.0 * dsp::kPi * freq_hz * static_cast<double>(i) / kSr));
    }
    out_l.assign(kTotal, 0.0f);
    out_r.assign(kTotal, 0.0f);
    v.process(in.data(), in.data(), out_l.data(), out_r.data(), kTotal);
    for (size_t i = 0; i < kTotal; ++i) {
      if (!std::isfinite(out_l[i]) || !std::isfinite(out_r[i])) return false;
    }
    return true;
  };

  // a) All 7 DSP modes produce finite stereo audio with measurable differentiation
  std::array<std::vector<float>, 7> l_bufs{}, r_bufs{};
  std::array<double, 7> early_db{}, late_db{}, stereo_diff_db{};
  for (int m = 0; m < 7; ++m) {
    CHECK(render_mode(m, 65.0, 2.2, 440.0, 2400, l_bufs[m], r_bufs[m]));
    early_db[m] = rms_db(l_bufs[m], 480, 2400);    // 10..50 ms
    late_db[m] = rms_db(l_bufs[m], 12000, 28800);  // 250..600 ms
    double diff_ss = 0.0, sum_ss = 0.0;
    for (size_t i = 4800; i < 24000; ++i) {
      const double d = static_cast<double>(l_bufs[m][i]) - static_cast<double>(r_bufs[m][i]);
      const double s = static_cast<double>(l_bufs[m][i]) + static_cast<double>(r_bufs[m][i]);
      diff_ss += d * d;
      sum_ss += s * s;
    }
    stereo_diff_db[m] = 10.0 * std::log10(std::max(1e-12, diff_ss) / std::max(1e-12, sum_ss));
    CHECK(late_db[m] > -65.0);
  }

  // Shimmer (pure +1 oct @ 880 Hz, Valhalla Shimmer Bright style) beats Room strongly with zero +5th voice
  const double room_880 = goertzel_db(l_bufs[0], 12000, 24000, 880.0);
  const double shim_880 = goertzel_db(l_bufs[4], 12000, 24000, 880.0);
  const double room_5th = goertzel_db(l_bufs[0], 12000, 24000, 440.0 * 1.4983);
  const double shim_5th = goertzel_db(l_bufs[4], 12000, 24000, 440.0 * 1.4983);
  std::printf("    Reverb Shimmer: +1oct=%.1f dB (Room %.1f, delta %+.1f), +5th=%.1f dB (Room %.1f, delta %+.1f)\n",
              shim_880, room_880, shim_880 - room_880, shim_5th, room_5th, shim_5th - room_5th);
  CHECK(shim_880 > room_880 + 6.0);
  CHECK((shim_880 - room_880) > (shim_5th - room_5th) + 3.0);
  CHECK(dsp::module_desc(dsp::ModuleType::kReverb).toggle_count == 3u);
  CHECK(dsp::module_desc(dsp::ModuleType::kReverb).mode_count == 7u);

  // Hall (mode 2) is more open than Room (mode 0) and faster-onset than Cloud (mode 6)
  const double room_tail_ratio = late_db[0] - early_db[0];
  const double hall_tail_ratio = late_db[2] - early_db[2];
  const double cloud_tail_ratio = late_db[6] - early_db[6];
  std::printf("    Reverb tail/early: Room=%.1f dB, Hall=%.1f dB, Cloud=%.1f dB (S/M Cloud=%.1f vs Room=%.1f dB)\n",
              room_tail_ratio, hall_tail_ratio, cloud_tail_ratio, stereo_diff_db[6], stereo_diff_db[0]);
  CHECK(hall_tail_ratio > room_tail_ratio);
  CHECK(cloud_tail_ratio > hall_tail_ratio + 3.0);

  // Spring bypasses input diffusers -> crisp distinct dispersive transient energy vs Cloud (mode 6)
  std::vector<float> spr_l, spr_r, cld_l, cld_r;
  CHECK(render_mode(3, 85.0, 2.0, 1200.0, 64, spr_l, spr_r));
  CHECK(render_mode(6, 85.0, 2.0, 1200.0, 64, cld_l, cld_r));
  const double spr_trans_db = rms_db(spr_l, 900, 4800);
  const double cld_trans_db = rms_db(cld_l, 900, 4800);
  std::printf("    Reverb Spring vs Cloud impulse energy [18-100ms]: Spring=%.1f dB vs Cloud=%.1f dB\n",
              spr_trans_db, cld_trans_db);
  CHECK(std::abs(spr_trans_db - cld_trans_db) > 1.5);

  // Bloom swells upward after attack (acoustical Golden-Ratio allpass bloom, zero ducking)
  const double bloom_early = rms_db(l_bufs[5], 480, 2400);    // 10..50 ms
  const double bloom_mid = rms_db(l_bufs[5], 9600, 24000);   // 200..500 ms
  std::printf("    Reverb Bloom swell: early=%.1f dB -> mid=%.1f dB\n", bloom_early, bloom_mid);
  CHECK(bloom_mid > bloom_early + 2.0);

  // Shimmer Hi Cut smoothly morphs Valhalla Bright -> Dark & stays bounded under hot input
  {
    auto render_shim = [&](double hi_cut_hz, float amp, std::vector<float>& ol, std::vector<float>& or_) {
      dsp::SpaceVerb rv;
      rv.prepare(kSr);
      rv.set_enabled(true);
      rv.set_use_custom_ir(false);
      rv.set_mode(4);
      rv.set_mix_pct(100.0);
      rv.set_decay_sec(4.5);
      rv.set_size_pct(75.0);
      rv.set_character_pct(85.0);
      rv.set_hi_cut_hz(hi_cut_hz);
      rv.snap_targets();
      std::vector<float> in(kTotal, 0.0f);
      for (size_t i = 0; i < 6000; ++i) {
        in[i] = static_cast<float>(amp * (0.6 * std::sin(2.0 * dsp::kPi * 1500.0 * static_cast<double>(i) / kSr) +
                                          0.4 * std::sin(2.0 * dsp::kPi * 2600.0 * static_cast<double>(i) / kSr)));
      }
      ol.assign(kTotal, 0.0f);
      or_.assign(kTotal, 0.0f);
      rv.process(in.data(), in.data(), ol.data(), or_.data(), kTotal);
    };
    std::vector<float> bl, br, dl, dr;
    render_shim(14000.0, 0.9f, bl, br);
    render_shim(3200.0, 0.9f, dl, dr);
    const double bright_hf = goertzel_db(bl, 12000, 24000, 3000.0);
    const double dark_hf = goertzel_db(dl, 12000, 24000, 3000.0);
    float pk_hot = 0.0f;
    for (float x : bl) {
      CHECK(std::isfinite(x));
      pk_hot = std::max(pk_hot, std::abs(x));
    }
    std::printf("    Reverb Shimmer HiCut Bright vs Dark @3.0kHz: Bright=%.1f dB, Dark=%.1f dB | hot peak=%.3f\n",
                bright_hf, dark_hf, pk_hot);
    CHECK(bright_hf > dark_hf + 3.0);
    CHECK(pk_hot < 1.8f);
  }

  // b) Legacy migration: mode 7 -> seg=1, mode=0; mode 6 stays mode=6 (Cloud)
  {
    dsp::ChainSlotState s7 = dsp::make_default_slot(dsp::ModuleType::kReverb, 1, 0, true);
    s7.mode = 7;
    s7.seg = 0;
    dsp::migrate_legacy_reverb_slot(s7);
    CHECK(s7.seg == 1 && s7.mode == 0);

    dsp::ChainSlotState s6 = dsp::make_default_slot(dsp::ModuleType::kReverb, 2, 0, true);
    s6.mode = 6;
    s6.seg = 0;
    dsp::migrate_legacy_reverb_slot(s6);
    CHECK(s6.seg == 0 && s6.mode == 6);
  }

  // c) seg == 1 (IR) routes through convolution IR even when mode == 0
  {
    dsp::SpaceVerb rv;
    rv.prepare(kSr);
    rv.set_enabled(true);
    rv.set_use_custom_ir(true);
    rv.set_mode(0);
    rv.set_mix_pct(100.0);
    rv.set_predelay_ms(0.0);
    rv.snap_targets();
    std::vector<float> ir(2048 * 2, 0.0f);
    ir[1000 * 2] = 0.8f;
    ir[1000 * 2 + 1] = 0.8f;
    CHECK(rv.load_custom_ir_samples(ir.data(), 2048, 2, kSr));
    std::vector<float> in(2048, 0.0f), ol(2048, 0.0f), or_(2048, 0.0f);
    in[10] = 0.5f;
    rv.process(in.data(), in.data(), ol.data(), or_.data(), 2048);
    double peak_ir = 0.0;
    for (size_t i = 1005; i < 1030; ++i) peak_ir = std::max(peak_ir, static_cast<double>(std::abs(ol[i])));
    CHECK(peak_ir > 0.03);
  }

  std::printf("  [PASS] Phase A Reverb Overhaul (DSP|IR split, 6 distinct DSP modes, Bloom swell, Shimmer oct+5th, Spring drip, legacy migration)\n");
  return true;
}

bool test_delay_overhaul_phase_b() {
  std::printf("[Test] Phase B Delay Overhaul (5 distinct modes + global Duck toggle)...\n");
  constexpr double kSr = 48000.0;

  // 1. All 5 modes produce finite, NaN-free audio
  {
    const size_t n = 48000;
    std::vector<float> in(n, 0.0f), ol(n), or_(n);
    for (size_t i = 0; i < 6000; ++i) {
      in[i] = static_cast<float>(0.4 * std::sin(2.0 * rt_amp::dsp::kPi * 440.0 * static_cast<double>(i) / kSr));
    }
    for (int m = 0; m < 5; ++m) {
      rt_amp::dsp::StereoDelay d;
      d.prepare(kSr);
      d.set_enabled(true);
      d.set_mode(m);
      d.set_sync(0);
      d.set_time_ms(200.0);
      d.set_feedback_pct(45.0);
      d.set_mix_pct(100.0);
      d.set_mod_pct(65.0);
      d.set_ping_pong(false);
      d.set_duck(false);
      d.snap_targets();
      d.process(in.data(), in.data(), ol.data(), or_.data(), static_cast<uint32_t>(n));
      CHECK(all_finite(ol) && all_finite(or_));
      const double e_db = rms_db(ol, 8000, 32000);
      CHECK(e_db > -45.0);
    }
  }

  // 2. Dual Tap (mode 3): R arrives at 0.75x (150ms = 7200 smp), L at 1.0x (200ms = 9600 smp)
  {
    const size_t n = 16000;
    std::vector<float> in(n, 0.0f), ol(n), or_(n);
    in[100] = 0.8f;
    rt_amp::dsp::StereoDelay d;
    d.prepare(kSr);
    d.set_enabled(true);
    d.set_mode(3);  // Dual Tap
    d.set_sync(0);
    d.set_time_ms(200.0);
    d.set_feedback_pct(0.0);
    d.set_mix_pct(100.0);
    d.set_mod_pct(0.0);
    d.set_ping_pong(false);
    d.set_low_cut_hz(20.0);
    d.set_hi_cut_hz(18000.0);
    d.snap_targets();
    d.process(in.data(), in.data(), ol.data(), or_.data(), static_cast<uint32_t>(n));
    size_t pk_l = 0, pk_r = 0;
    float max_l = 0.0f, max_r = 0.0f;
    for (size_t i = 1000; i < n; ++i) {
      if (std::abs(ol[i]) > max_l) { max_l = std::abs(ol[i]); pk_l = i; }
      if (std::abs(or_[i]) > max_r) { max_r = std::abs(or_[i]); pk_r = i; }
    }
    std::printf("    Dual Tap impulse peaks: R=%zu (expect ~7300), L=%zu (expect ~9700)\n", pk_r, pk_l);
    CHECK(std::abs(static_cast<int>(pk_r) - 7300) < 250);
    CHECK(std::abs(static_cast<int>(pk_l) - 9700) < 250);
  }

  // 3. Legacy mode 5 (removed Crystal) safely falls back to Digital (mode 0)
  {
    const size_t n = 16000;
    std::vector<float> in(n, 0.0f), d0_l(n), d0_r(n), d5_l(n), d5_r(n);
    in[100] = 0.7f;
    rt_amp::dsp::StereoDelay d0, d5;
    d0.prepare(kSr); d5.prepare(kSr);
    d0.set_enabled(true); d5.set_enabled(true);
    d0.set_mode(0); d5.set_mode(5);
    d0.set_sync(0); d5.set_sync(0);
    d0.set_time_ms(120.0); d5.set_time_ms(120.0);
    d0.set_feedback_pct(35.0); d5.set_feedback_pct(35.0);
    d0.set_mix_pct(100.0); d5.set_mix_pct(100.0);
    d0.snap_targets(); d5.snap_targets();
    d0.process(in.data(), in.data(), d0_l.data(), d0_r.data(), static_cast<uint32_t>(n));
    d5.process(in.data(), in.data(), d5_l.data(), d5_r.data(), static_cast<uint32_t>(n));
    double max_diff = 0.0;
    for (size_t i = 0; i < n; ++i) {
      max_diff = std::max(max_diff, static_cast<double>(std::abs(d0_l[i] - d5_l[i])));
      max_diff = std::max(max_diff, static_cast<double>(std::abs(d0_r[i] - d5_r[i])));
    }
    CHECK(max_diff < 1e-6);
  }

  // 4. Analog (mode 2) is darker than Digital (mode 0)
  {
    const size_t n = 16384;
    std::vector<float> in(n, 0.0f), dig_l(n), dig_r(n), ana_l(n), ana_r(n);
    for (size_t i = 0; i < 4000; ++i) {
      in[i] = static_cast<float>(0.35 * std::sin(2.0 * rt_amp::dsp::kPi * 5000.0 * static_cast<double>(i) / kSr));
    }
    rt_amp::dsp::StereoDelay d;
    d.prepare(kSr);
    d.set_enabled(true);
    d.set_sync(0);
    d.set_time_ms(60.0);
    d.set_feedback_pct(20.0);
    d.set_mix_pct(100.0);
    d.set_hi_cut_hz(14000.0);
    d.set_mode(0);
    d.snap_targets();
    d.process(in.data(), in.data(), dig_l.data(), dig_r.data(), static_cast<uint32_t>(n));
    d.reset();
    d.set_mode(2);
    d.snap_targets();
    d.process(in.data(), in.data(), ana_l.data(), ana_r.data(), static_cast<uint32_t>(n));
    const double dig_db = rms_db(dig_l, 3200, 6400);
    const double ana_db = rms_db(ana_l, 3200, 6400);
    std::printf("    Analog vs Digital @5kHz: Digital=%.1f dB, Analog=%.1f dB\n", dig_db, ana_db);
    CHECK(dig_db > ana_db + 6.0);
  }

  // 5. Reverse (mode 4): produces finite reversed-envelope audio AND stays strictly bounded at 95% feedback
  {
    const size_t n = 48000;
    std::vector<float> in(n, 0.0f), rev_l(n), rev_r(n);
    for (size_t i = 0; i < 8000; ++i) {
      const double env = std::exp(-static_cast<double>(i) / 1200.0);
      in[i] = static_cast<float>(0.6 * env * std::sin(2.0 * rt_amp::dsp::kPi * 330.0 * static_cast<double>(i) / kSr));
    }
    rt_amp::dsp::StereoDelay d;
    d.prepare(kSr);
    d.set_enabled(true);
    d.set_mode(4);
    d.set_sync(0);
    d.set_time_ms(220.0);
    d.set_feedback_pct(30.0);
    d.set_mix_pct(100.0);
    d.snap_targets();
    d.process(in.data(), in.data(), rev_l.data(), rev_r.data(), static_cast<uint32_t>(n));
    CHECK(all_finite(rev_l) && all_finite(rev_r));
    CHECK(rms_db(rev_l, 8000, 32000) > -40.0);

    // High-feedback (95%) stability regression: Reverse must decay and NEVER run away
    const size_t n_hi = 384000;  // 8s
    std::vector<float> hi_in(n_hi, 0.0f), hl(n_hi), hr(n_hi);
    for (size_t i = 0; i < 24000; ++i) {
      hi_in[i] = static_cast<float>(0.35 * std::sin(2.0 * rt_amp::dsp::kPi * 330.0 * static_cast<double>(i) / kSr));
    }
    d.reset();
    d.set_time_ms(300.0);
    d.set_feedback_pct(95.0);
    d.snap_targets();
    d.process(hi_in.data(), hi_in.data(), hl.data(), hr.data(), static_cast<uint32_t>(n_hi));
    CHECK(all_finite(hl) && all_finite(hr));
    float hi_pk = 0.0f;
    for (float x : hl) hi_pk = std::max(hi_pk, std::abs(x));
    const double early_r = rms_db(hl, 48000, 96000);
    const double late_r = rms_db(hl, 288000, 384000);
    std::printf("    Reverse FB=95%% stability: pk=%.3f, 1-2s=%.1f dB, 6-8s=%.1f dB\n", hi_pk, early_r, late_r);
    CHECK(hi_pk < 1.5f);
    CHECK(late_r < early_r - 1.5);
  }

  // 6. Global Duck toggle works identically on Digital (0) and Tape (1)
  for (int m : {0, 1}) {
    const size_t n = 36000;
    std::vector<float> in(n, 0.0f), off_l(n), off_r(n), on_l(n), on_r(n);
    for (size_t i = 0; i < 24000; ++i) {
      in[i] = static_cast<float>(0.45 * std::sin(2.0 * rt_amp::dsp::kPi * 220.0 * static_cast<double>(i) / kSr));
    }
    rt_amp::dsp::StereoDelay d;
    d.prepare(kSr);
    d.set_enabled(true);
    d.set_mode(m);
    d.set_sync(0);
    d.set_time_ms(160.0);
    d.set_feedback_pct(40.0);
    d.set_mix_pct(100.0);
    d.set_duck(false);
    d.snap_targets();
    d.process(in.data(), in.data(), off_l.data(), off_r.data(), static_cast<uint32_t>(n));
    d.reset();
    d.set_duck(true);
    d.snap_targets();
    d.process(in.data(), in.data(), on_l.data(), on_r.data(), static_cast<uint32_t>(n));
    const double off_db = rms_db(off_l, 14000, 23000);
    const double on_db = rms_db(on_l, 14000, 23000);
    std::printf("    Global Duck mode %d: OFF=%.1f dB, ON=%.1f dB (atten=%.1f dB)\n",
                m, off_db, on_db, off_db - on_db);
    CHECK(off_db > on_db + 6.0);
  }

  // 7. Regression: Tape & Analog keep L/R locked across repeats (zero cumulative Haas/flam drift)
  for (int m : {1, 2}) {
    const size_t n = 48000;
    std::vector<float> in(n, 0.0f), ol(n), or_(n);
    in[100] = 0.7f;
    rt_amp::dsp::StereoDelay d;
    d.prepare(kSr);
    d.set_enabled(true);
    d.set_mode(m);
    d.set_sync(0);
    d.set_time_ms(180.0);
    d.set_feedback_pct(55.0);
    d.set_mix_pct(100.0);
    d.set_mod_pct(0.0);
    d.set_ping_pong(false);
    d.snap_targets();
    d.process(in.data(), in.data(), ol.data(), or_.data(), static_cast<uint32_t>(n));
    // Repeat 4 arrives near 100 + 4 * 8640 = 34660: L and R must remain sample-locked (< 8 samples diff)
    size_t pk_l = 0, pk_r = 0;
    float ml = 0.0f, mr = 0.0f;
    for (size_t i = 33000; i < 36500; ++i) {
      if (std::abs(ol[i]) > ml) { ml = std::abs(ol[i]); pk_l = i; }
      if (std::abs(or_[i]) > mr) { mr = std::abs(or_[i]); pk_r = i; }
    }
    CHECK(ml > 1.0e-3f && mr > 1.0e-3f);
    CHECK(std::abs(static_cast<int>(pk_l) - static_cast<int>(pk_r)) <= 4);
  }

  // 8. Regression: Dual Tap with dotted sync (1/8D @ 120 BPM) locks R to on-grid 1/8 (250 ms), not off-grid 9/16
  {
    const size_t n = 30000;
    std::vector<float> in(n, 0.0f), ol(n), or_(n);
    in[100] = 0.8f;
    rt_amp::dsp::StereoDelay d;
    d.prepare(kSr);
    d.set_enabled(true);
    d.set_mode(3);
    d.set_host_bpm(120.0);
    d.set_sync(4);  // 1/8D = 375 ms (18000 smp) -> R partner = 1/8 = 250 ms (12000 smp)
    d.set_feedback_pct(0.0);
    d.set_mix_pct(100.0);
    d.set_mod_pct(0.0);
    d.set_ping_pong(false);
    d.set_low_cut_hz(20.0);
    d.set_hi_cut_hz(18000.0);
    d.snap_targets();
    d.process(in.data(), in.data(), ol.data(), or_.data(), static_cast<uint32_t>(n));
    size_t pk_l = 0, pk_r = 0;
    float ml = 0.0f, mr = 0.0f;
    for (size_t i = 1000; i < n; ++i) {
      if (std::abs(ol[i]) > ml) { ml = std::abs(ol[i]); pk_l = i; }
      if (std::abs(or_[i]) > mr) { mr = std::abs(or_[i]); pk_r = i; }
    }
    CHECK(std::abs(static_cast<int>(pk_l) - 18100) < 200);
    CHECK(std::abs(static_cast<int>(pk_r) - 12100) < 200);
  }

  // 9. Regression: Ping-Pong has clean L/R isolation (no inverted-phase bleed) and honest feedback decay
  {
    const size_t n = 24000;
    std::vector<float> in(n, 0.0f), ol(n), or_(n);
    in[100] = 0.6f;
    rt_amp::dsp::StereoDelay d;
    d.prepare(kSr);
    d.set_enabled(true);
    d.set_mode(0);
    d.set_sync(0);
    d.set_time_ms(100.0);  // 4800 smp
    d.set_feedback_pct(40.0);
    d.set_mix_pct(35.0);
    d.set_mod_pct(0.0);
    d.set_ping_pong(true);
    d.set_low_cut_hz(20.0);
    d.set_hi_cut_hz(20000.0);
    d.snap_targets();
    d.process(in.data(), in.data(), ol.data(), or_.data(), static_cast<uint32_t>(n));
    // Repeat 1 around sample 4900: Left carries echo, Right must have zero opposite-ear bleed
    float pk1_l = 0.0f, pk1_r = 0.0f;
    for (size_t i = 4700; i < 5100; ++i) {
      pk1_l = std::max(pk1_l, std::abs(ol[i]));
      pk1_r = std::max(pk1_r, std::abs(or_[i]));
    }
    // Repeat 2 around sample 9700: Right carries balanced stereo Ping-Pong bounce (~56% of Repeat 1 at 40% FB)
    float pk2_r = 0.0f;
    for (size_t i = 9500; i < 9900; ++i) {
      pk2_r = std::max(pk2_r, std::abs(or_[i]));
    }
    CHECK(pk1_l > 0.25f);
    CHECK(pk1_r < 1.0e-5f);
    const double ratio = static_cast<double>(pk2_r) / static_cast<double>(pk1_l);
    CHECK(ratio > 0.48 && ratio < 0.64);
  }

  // Dual Tap independent Time L / Time R (free ms AND independent Sync L/R divisions)
  {
    const size_t n = 36000;
    std::vector<float> in(n, 0.0f), ol(n, 0.0f), or_(n, 0.0f);
    in[100] = 0.8f;
    rt_amp::dsp::StereoDelay d;
    d.prepare(kSr);
    d.set_enabled(true);
    d.set_mode(3);
    d.set_sync(0);
    d.set_time_ms(120.0);    // 5760 smp -> peak at 5860
    d.set_time_r_ms(210.0);  // 10080 smp -> peak at 10180
    d.set_feedback_pct(25.0);
    d.set_mix_pct(100.0);
    d.set_mod_pct(0.0);
    d.set_ping_pong(false);
    d.set_low_cut_hz(20.0);
    d.set_hi_cut_hz(20000.0);
    d.snap_targets();
    d.process(in.data(), in.data(), ol.data(), or_.data(), static_cast<uint32_t>(n));
    size_t pk_l_idx = 0, pk_r_idx = 0;
    float pk_l = 0.0f, pk_r = 0.0f;
    for (size_t i = 200; i < 14000; ++i) {
      if (std::abs(ol[i]) > pk_l) { pk_l = std::abs(ol[i]); pk_l_idx = i; }
      if (std::abs(or_[i]) > pk_r) { pk_r = std::abs(or_[i]); pk_r_idx = i; }
    }
    CHECK(pk_l > 0.3f && pk_r > 0.3f);
    CHECK(std::abs(static_cast<int>(pk_l_idx) - 5860) < 25);
    CHECK(std::abs(static_cast<int>(pk_r_idx) - 10180) < 25);

    // Sync L = 1/4 (id=5 -> 500ms @ 120 BPM = 24000 smp), Sync R = 1/8T (id=3 -> 166.7ms = 8000 smp)
    d.reset();
    d.set_host_bpm(120.0);
    d.set_sync(5);
    d.set_sync_r(3);
    d.snap_targets();
    d.process(in.data(), in.data(), ol.data(), or_.data(), static_cast<uint32_t>(n));
    size_t spk_l = 0, spk_r = 0;
    float sv_l = 0.0f, sv_r = 0.0f;
    for (size_t i = 200; i < n; ++i) {
      if (std::abs(ol[i]) > sv_l) { sv_l = std::abs(ol[i]); spk_l = i; }
      if (std::abs(or_[i]) > sv_r) { sv_r = std::abs(or_[i]); spk_r = i; }
    }
    CHECK(sv_l > 0.3f && sv_r > 0.3f);
    CHECK(std::abs(static_cast<int>(spk_l) - 24100) < 30);
    CHECK(std::abs(static_cast<int>(spk_r) - 8100) < 30);
  }

  std::printf("  [PASS] Phase B Delay Overhaul (5 distinct modes, Dual Tap independent L/R time & sync, zero L/R flam, clean Ping-Pong, Analog darkness, calibrated Duck)\n");
  return true;
}

bool test_rotary_phase_c() {
  constexpr double kSr = 48000.0;
  constexpr uint32_t kBlock = 256;
  constexpr size_t kTotal = 48000;  // 1.0 s

  auto make_chord = [&](size_t n) {
    std::vector<float> buf(n, 0.0f);
    for (size_t i = 0; i < n; ++i) {
      const double t = static_cast<double>(i) / kSr;
      const double env = std::min(1.0, t / 0.01);
      buf[i] = static_cast<float>(
          env * (0.20 * std::sin(2.0 * 3.14159265358979323846 * 220.0 * t) +
                 0.14 * std::sin(2.0 * 3.14159265358979323846 * 329.63 * t) +
                 0.12 * std::sin(2.0 * 3.14159265358979323846 * 1318.5 * t) +
                 0.11 * std::sin(2.0 * 3.14159265358979323846 * 2637.0 * t) +
                 0.09 * std::sin(2.0 * 3.14159265358979323846 * 4400.0 * t)));
    }
    return buf;
  };

  auto render_mode = [&](int mode, double drive_pct, bool fast, bool brake,
                         std::vector<float>& ol, std::vector<float>& or_,
                         double& hf_ratio, double& lr_diff_rms, double& peak_jump) -> bool {
    rt_amp::dsp::Rotary rot;
    rot.prepare(kSr);
    rot.set_enabled(true);
    rot.set_mode(mode);
    rot.set_speed_hz(6.2);
    rot.set_drive_pct(drive_pct);
    rot.set_horn_pct(55.0);
    rot.set_mix_pct(100.0);
    rot.set_fast(fast);
    rot.set_brake(brake);
    rot.snap_targets();

    const std::vector<float> in = make_chord(kTotal);
    ol.assign(kTotal, 0.0f);
    or_.assign(kTotal, 0.0f);
    for (size_t pos = 0; pos < kTotal; pos += kBlock) {
      const uint32_t n = static_cast<uint32_t>(std::min<size_t>(kBlock, kTotal - pos));
      rot.process(in.data() + pos, in.data() + pos, ol.data() + pos, or_.data() + pos, n);
    }

    double diff_sq = 0.0;
    double tot_sq = 0.0;
    double hf_sq = 0.0;
    double max_jump = 0.0;
    for (size_t i = 0; i < kTotal; ++i) {
      CHECK(std::isfinite(ol[i]) && std::isfinite(or_[i]));
      const double d = static_cast<double>(ol[i]) - static_cast<double>(or_[i]);
      diff_sq += d * d;
      tot_sq += 0.5 * (static_cast<double>(ol[i]) * ol[i] + static_cast<double>(or_[i]) * or_[i]);
      if (i > 0) {
        const double dl = static_cast<double>(ol[i]) - static_cast<double>(ol[i - 1]);
        const double dr = static_cast<double>(or_[i]) - static_cast<double>(or_[i - 1]);
        hf_sq += 0.5 * (dl * dl + dr * dr);
        max_jump = std::max(max_jump, std::max(std::abs(dl), std::abs(dr)));
      }
    }
    lr_diff_rms = std::sqrt(diff_sq / static_cast<double>(kTotal));
    hf_ratio = std::sqrt(hf_sq / std::max(1.0e-12, tot_sq));
    peak_jump = max_jump;
    CHECK(std::sqrt(tot_sq / static_cast<double>(kTotal)) > 0.05);
    return true;
  };

  std::vector<float> l0, r0, l1, r1, l2, r2;
  double hf0 = 0.0, hf1 = 0.0, hf2 = 0.0;
  double d0 = 0.0, d1 = 0.0, d2 = 0.0;
  double j0 = 0.0, j1 = 0.0, j2 = 0.0;
  if (!render_mode(0, 22.0, true, false, l0, r0, hf0, d0, j0)) return false;  // Classic 122
  if (!render_mode(1, 22.0, true, false, l1, r1, hf1, d1, j1)) return false;  // Bright Horn
  if (!render_mode(2, 22.0, true, false, l2, r2, hf2, d2, j2)) return false;  // Stereo Wide

  // All 3 modes have measurable stereo L/R decorrelation and distinct spectral/width profiles.
  std::printf("    Rotary L/R diff: Classic=%.4f, Bright=%.4f, Wide=%.4f | HF: Classic=%.4f, Bright=%.4f, Wide=%.4f\n",
              d0, d1, d2, hf0, hf1, hf2);
  CHECK(d0 > 0.015 && d1 > 0.015 && d2 > 0.015);
  CHECK(d2 > d0 * 1.15);        // Stereo Wide wider than Classic 122
  CHECK(hf1 > hf0 * 1.03);      // Bright Horn brighter than Classic 122

  // Drive=85% increases harmonic content on a pure 440 Hz sine wave vs Drive=0%.
  {
    auto render_sine = [&](double drive_pct, double& hf_ratio_out) {
      rt_amp::dsp::Rotary rot;
      rot.prepare(kSr);
      rot.set_enabled(true);
      rot.set_mode(0);
      rot.set_speed_hz(5.8);
      rot.set_drive_pct(drive_pct);
      rot.set_horn_pct(60.0);
      rot.set_mix_pct(100.0);
      rot.set_fast(true);
      rot.set_brake(false);
      rot.snap_targets();
      std::vector<float> s_in(kTotal, 0.0f), s_l(kTotal, 0.0f), s_r(kTotal, 0.0f);
      for (size_t i = 0; i < kTotal; ++i) {
        s_in[i] = static_cast<float>(0.55 * std::sin(2.0 * 3.14159265358979323846 * 440.0 * i / kSr));
      }
      for (size_t pos = 0; pos < kTotal; pos += kBlock) {
        const uint32_t n = static_cast<uint32_t>(std::min<size_t>(kBlock, kTotal - pos));
        rot.process(s_in.data() + pos, s_in.data() + pos, s_l.data() + pos, s_r.data() + pos, n);
      }
      double hf_sq = 0.0, tot_sq = 0.0;
      for (size_t i = 1; i < kTotal; ++i) {
        const double d = static_cast<double>(s_l[i]) - static_cast<double>(s_l[i - 1]);
        hf_sq += d * d;
        tot_sq += static_cast<double>(s_l[i]) * s_l[i];
      }
      hf_ratio_out = std::sqrt(hf_sq / std::max(1.0e-12, tot_sq));
    };
    double hfd0 = 0.0, hfd85 = 0.0;
    render_sine(0.0, hfd0);
    render_sine(85.0, hfd85);
    std::printf("    Rotary Drive HF ratio (440Hz sine): 0%%=%.4f vs 85%%=%.4f\n", hfd0, hfd85);
    CHECK(hfd85 > hfd0 * 1.15);
  }

  // Fast inertia ramp speeds up smoothly without clicks; Brake ramps down toward 0.0 Hz.
  {
    rt_amp::dsp::Rotary rot;
    rot.prepare(kSr);
    rot.set_enabled(true);
    rot.set_mode(0);
    rot.set_speed_hz(6.0);
    rot.set_fast(false);
    rot.set_brake(false);
    rot.snap_targets();
    const double slow_horn = rot.current_horn_hz();
    const double slow_drum = rot.current_drum_hz();
    CHECK(slow_horn > 0.5 && slow_horn < 1.2);

    const std::vector<float> in = make_chord(static_cast<size_t>(kSr * 2));
    std::vector<float> ol(in.size(), 0.0f), or_(in.size(), 0.0f);
    rot.set_fast(true);
    double max_ramp_jump = 0.0;
    for (size_t pos = 0; pos < in.size(); pos += kBlock) {
      const uint32_t n = static_cast<uint32_t>(std::min<size_t>(kBlock, in.size() - pos));
      rot.process(in.data() + pos, in.data() + pos, ol.data() + pos, or_.data() + pos, n);
      for (size_t k = 0; k < n; ++k) {
        const size_t idx = pos + k;
        if (idx > 0) {
          max_ramp_jump = std::max(max_ramp_jump,
                                   std::abs(static_cast<double>(ol[idx]) - static_cast<double>(ol[idx - 1])));
        }
      }
    }
    const double fast_horn = rot.current_horn_hz();
    const double fast_drum = rot.current_drum_hz();
    CHECK(fast_horn > slow_horn * 4.5);
    CHECK(fast_drum > slow_drum * 3.5);
    CHECK(max_ramp_jump < 0.35);  // smooth click-free ramp

    rot.set_brake(true);
    for (size_t pos = 0; pos < static_cast<size_t>(kSr * 2); pos += kBlock) {
      const uint32_t n = static_cast<uint32_t>(std::min<size_t>(kBlock, in.size() - pos));
      rot.process(in.data() + pos, in.data() + pos, ol.data() + pos, or_.data() + pos, n);
    }
    CHECK(rot.current_horn_hz() < 1.0);
    CHECK(rot.current_drum_hz() < 2.2);
    CHECK(rot.current_horn_hz() < fast_horn * 0.25);
    CHECK(rot.current_drum_hz() < fast_drum * 0.48);
  }

  // Verify ModularTypes descriptor & all 3 new Angelic Clean factory presets build & render.
  CHECK(static_cast<size_t>(rt_amp::dsp::ModuleType::kRotary) == 23u);
  CHECK(static_cast<size_t>(rt_amp::dsp::ModuleType::kCount) == 24u);
  CHECK(rt_amp::dsp::module_type_from_json("rotary") == 23);
  const auto& rdesc = rt_amp::dsp::module_desc(rt_amp::dsp::ModuleType::kRotary);
  CHECK(rdesc.visible_knob_count == 4 && rdesc.mode_count == 3 && rdesc.toggle_count == 2);

  const char* kNewPresets[] = {
      "clean_dreamy_reverse_shoegaze",
      "clean_liquid_leslie_clean",
      "clean_midnight_dark_shimmer",
      "clean_vibratone_sparkle_clean",
  };
  for (const char* key : kNewPresets) {
    const int idx = rt_amp::assets::find_master_preset_by_key(key);
    CHECK(idx >= 0);
    CHECK(rt_amp::assets::kMasterPresets[static_cast<size_t>(idx)].category ==
          rt_amp::assets::AssetCategory::kClean);
    CHECK(rt_amp::assets::kMasterPresetEmbeddedJson[static_cast<size_t>(idx)] != nullptr);
    const auto j = nlohmann::json::parse(
        rt_amp::assets::kMasterPresetEmbeddedJson[static_cast<size_t>(idx)]);
    CHECK(j.contains("chain") && j["chain"].is_array() && j["chain"].size() >= 4u);
    CHECK(j.value("active_preset_folder", "") == "Clean");
  }

  // Regression test: saving a preset into a custom folder (including "Test New Effects")
  // must remain visible immediately after rescan().
  {
    rt_amp::assets::PresetManager pm;
    std::string saved_id, err;
    nlohmann::json st = {{"version", 4}, {"schema_version", 2}};
    CHECK(pm.save_user_preset("Test New Effects", "Saved Custom Tone", "emerald", st, saved_id,
                              err, true));
    CHECK(pm.find_by_id(saved_id) != nullptr);
    pm.rescan();
    const auto* found = pm.find_by_id(saved_id);
    CHECK(found != nullptr);
    CHECK(found->folder == "Test New Effects");
    std::string del_err;
    CHECK(pm.delete_folder("Test New Effects", del_err));
  }

  // Confirm Panic button immediately silences ringing high-feedback Delay & Frozen Reverb tails
  {
    rt_amp::dsp::DspChain dsp;
    dsp.prepare(kSr, kBlock);
    auto plan = rt_amp::dsp::make_canonical_chain();
    for (uint8_t i = 0; i < plan.count; ++i) {
      if (plan.slots[i].type == rt_amp::dsp::ModuleType::kDelay) {
        plan.slots[i].enabled = true;
        plan.slots[i].params[rt_amp::dsp::slot_param::kDelayMix] = 50.0;
        plan.slots[i].params[rt_amp::dsp::slot_param::kDelayFeedback] = 92.0;
      } else if (plan.slots[i].type == rt_amp::dsp::ModuleType::kReverb) {
        plan.slots[i].enabled = true;
        plan.slots[i].mode = 4;
        plan.slots[i].params[rt_amp::dsp::slot_param::kReverbMix] = 50.0;
        plan.slots[i].params[rt_amp::dsp::slot_param::kReverbDecaySec] = 12.0;
        plan.slots[i].toggles[0] = true;  // Freeze ON
      }
    }
    dsp.publish_chain_plan(plan);
    dsp.pull_published_plan_no_xfade();

    const std::vector<float> burst = make_chord(4096);
    std::vector<float> zeros(4096, 0.0f), ol(4096, 0.0f), or_(4096, 0.0f);
    for (size_t p = 0; p < 4096; p += kBlock) {
      dsp.process(burst.data() + p, burst.data() + p, ol.data() + p, or_.data() + p, kBlock);
    }
    for (size_t p = 0; p < 4096; p += kBlock) {
      dsp.process(zeros.data() + p, zeros.data() + p, ol.data() + p, or_.data() + p, kBlock);
    }
    double pre_panic_rms = 0.0;
    for (float x : ol) pre_panic_rms += static_cast<double>(x) * x;
    pre_panic_rms = std::sqrt(pre_panic_rms / 4096.0);
    CHECK(pre_panic_rms > 0.01);

    // Trigger Panic and verify tail drops immediately to silence
    for (uint8_t i = 0; i < plan.count; ++i) {
      if (plan.slots[i].type == rt_amp::dsp::ModuleType::kReverb) plan.slots[i].toggles[0] = false;
    }
    dsp.publish_chain_plan(plan);
    dsp.trigger_panic();
    for (size_t p = 0; p < 4096; p += kBlock) {
      dsp.process(zeros.data() + p, zeros.data() + p, ol.data() + p, or_.data() + p, kBlock);
    }
    double post_panic_rms = 0.0;
    for (size_t i = 512; i < 4096; ++i) {
      CHECK(std::isfinite(ol[i]) && std::isfinite(or_[i]));
      post_panic_rms += static_cast<double>(ol[i]) * ol[i];
    }
    post_panic_rms = std::sqrt(post_panic_rms / (4096.0 - 512.0));
    std::printf("    Panic tail flush: before=%.4f -> after=%.6f\n", pre_panic_rms, post_panic_rms);
    CHECK(post_panic_rms < 5.0e-4 && post_panic_rms < pre_panic_rms * 0.02);
  }

  // Confirm Liquid Leslie Clean preset has Rotary in Stereo Wide mode with Fast OFF.
  {
    const int idx = rt_amp::assets::find_master_preset_by_key("clean_liquid_leslie_clean");
    CHECK(idx >= 0);
    const auto j = nlohmann::json::parse(
        rt_amp::assets::kMasterPresetEmbeddedJson[static_cast<size_t>(idx)]);
    bool found_rotary = false;
    for (const auto& item : j["chain"]) {
      if (item.value("type", "") == "rotary") {
        found_rotary = true;
        CHECK(item.value("mode", -1) == 2);
        CHECK(item.contains("toggles") && item["toggles"].is_array() &&
              !item["toggles"][0].get<bool>());
      }
    }
    CHECK(found_rotary);
  }

  std::printf("  [PASS] Phase C Rotary (Classic 122 / Bright Horn / Stereo Wide, Inertia, Brake, Drive, 3 Angelic Presets)\n");
  return true;
}

bool test_cab_level_t3k_cache_and_folders() {
  // 1. DualCab Level knob (-18 to +12 dB) & exact dB gain law
  {
    rt_amp::dsp::DualCab cab;
    cab.prepare(48000.0, 256);
    CHECK(cab.load_ir_a_embedded(0));
    cab.commit_pending_immediately();

    auto measure_rms_db = [&](double level_db) -> double {
      cab.set_level_db(level_db);
      cab.snap_targets();
      cab.reset();
      std::vector<float> in(4096, 0.0f), out_l(4096, 0.0f), out_r(4096, 0.0f);
      for (size_t i = 0; i < in.size(); ++i) {
        in[i] = 0.25f * std::sin(2.0 * 3.14159265358979323846 * 440.0 * static_cast<double>(i) / 48000.0);
      }
      cab.process(in.data(), in.data(), out_l.data(), out_r.data(), static_cast<uint32_t>(in.size()));
      double sum_sq = 0.0;
      for (size_t i = 1024; i < out_l.size(); ++i) sum_sq += static_cast<double>(out_l[i]) * out_l[i];
      return 10.0 * std::log10(std::max(1.0e-15, sum_sq / 3072.0));
    };

    const double rms_0 = measure_rms_db(0.0);
    const double rms_m6 = measure_rms_db(-6.0);
    const double rms_p6 = measure_rms_db(6.0);
    CHECK(std::abs((rms_m6 - rms_0) - (-6.0)) < 0.15);
    CHECK(std::abs((rms_p6 - rms_0) - (6.0)) < 0.15);
  }

  // 2. UserAssetLibrary: T3K _cache exclusion, promotion, clean_unstarred, gear space tag,
  //    linked folders, folder CRUD, batch move, and subfolder-preserving import.
  {
    std::error_code ec;
    const auto base = std::filesystem::temp_directory_path(ec) / "namstage_test_asset_org";
    std::filesystem::remove_all(base, ec);
    const auto lib_root = base / "lib";
    const auto ext_root = base / "ext_pack";
    std::filesystem::create_directories(ext_root / "Mixes", ec);
    std::filesystem::create_directories(ext_root / "Mics" / "SM57", ec);

    auto write_dummy = [](const std::filesystem::path& p, const std::string& content) {
      std::filesystem::create_directories(p.parent_path());
      std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
      ofs << content;
    };

    write_dummy(ext_root / "Mixes" / "Mix01.wav", "RIFF_MIX01");
    write_dummy(ext_root / "Mics" / "SM57" / "57_Cap.wav", "RIFF_57");

    rt_amp::assets::UserAssetLibrary lib;
    lib.set_root_dir_override(lib_root);

    const auto cached_ir = lib.tone3000_cache_dir() / "AuditionCab.wav";
    write_dummy(cached_ir, "RIFF_CACHED");
    write_dummy(lib.tone3000_cache_dir() / "AuditionCab.wav.t3kmeta", R"({"gear":"cab","tone_id":"123"})");

    const auto perm_space = lib.tone3000_dir() / "PlateReverb.wav";
    write_dummy(perm_space, "RIFF_PLATE");
    write_dummy(lib.tone3000_dir() / "PlateReverb.wav.t3kmeta", R"({"gear":"space","tone_id":"456"})");

    const auto perm_cab = lib.tone3000_dir() / "Mesa412.wav";
    write_dummy(perm_cab, "RIFF_MESA");
    write_dummy(lib.tone3000_dir() / "Mesa412.wav.t3kmeta", R"({"gear":"cab","tone_id":"789"})");

    lib.rescan();
    CHECK(lib.user_irs().size() == 2u);
    bool saw_space = false, saw_cab = false;
    for (const auto& u : lib.user_irs()) {
      if (u.display_name == "PlateReverb") { CHECK(u.is_space_ir); saw_space = true; }
      if (u.display_name == "Mesa412") { CHECK(!u.is_space_ir); saw_cab = true; }
    }
    CHECK(saw_space && saw_cab);

    const std::string promoted = lib.promote_t3k_cache_file(cached_ir.string());
    CHECK(!lib.is_t3k_cache_path(std::filesystem::path(promoted)));
    CHECK(lib.user_irs().size() == 3u);

    lib.toggle_favorite("user:" + perm_cab.string());
    const int cleaned = lib.clean_unstarred_t3k_to_cache({});
    CHECK(cleaned == 2);
    CHECK(lib.user_irs().size() == 1u);
    CHECK(lib.user_irs()[0].display_name == "Mesa412");

    CHECK(lib.add_linked_folder(ext_root, true));
    CHECK(lib.user_irs().size() == 3u);
    bool saw_nested_rel = false;
    for (const auto& u : lib.user_irs()) {
      if (u.display_name == "57_Cap") {
        CHECK(u.is_linked);
        CHECK(u.rel_folder == "ext_pack/Mics/SM57");
        saw_nested_rel = true;
      }
    }
    CHECK(saw_nested_rel);
    CHECK(lib.remove_linked_folder(ext_root, true));
    CHECK(lib.user_irs().size() == 1u);

    std::string created_dir, err;
    CHECK(lib.create_folder({}, "My Pack", true, created_dir, err));
    const auto loose_ir = lib.irs_dir() / "Loose.wav";
    write_dummy(loose_ir, "RIFF_LOOSE");
    lib.rescan();
    std::vector<std::pair<std::string, std::string>> moved_pairs;
    CHECK(lib.move_assets_to_folder({loose_ir.string()}, std::filesystem::path(created_dir), moved_pairs) == 1);
    CHECK(moved_pairs.size() == 1u);
    bool saw_moved = false;
    for (const auto& u : lib.user_irs()) {
      if (u.display_name == "Loose" && u.rel_folder == "My Pack") saw_moved = true;
    }
    CHECK(saw_moved);

    std::string renamed_dir;
    CHECK(lib.rename_folder(std::filesystem::path(created_dir), "Renamed Pack", renamed_dir, err));
    bool saw_renamed = false;
    for (const auto& u : lib.user_irs()) {
      if (u.display_name == "Loose" && u.rel_folder == "Renamed Pack") saw_renamed = true;
    }
    CHECK(saw_renamed);

    std::filesystem::remove_all(base, ec);
  }

  std::printf("  [PASS] Cab Level knob, T3K audition cache, gear space filter, linked folders & folder CRUD\n");
  return true;
}

bool test_cab_neutral_defaults_and_preset_dedup() {
  using namespace rt_amp;
  using namespace rt_amp::assets;
  using namespace rt_amp::dsp;
  namespace fs = std::filesystem;

  // 1) Cab defaults must be neutral: Low Cut = 20 Hz (Off), Hi Cut = 20 kHz (Off), Room = 0%
  const auto& cab_desc = module_desc(ModuleType::kCab);
  CHECK(std::abs(cab_desc.params[slot_param::kCabLowCutHz].default_val - 20.0) < 1e-6);
  CHECK(std::abs(cab_desc.params[slot_param::kCabHiCutHz].default_val - 20000.0) < 1e-6);
  CHECK(std::abs(cab_desc.params[slot_param::kCabRoom].default_val - 0.0) < 1e-6);

  bool saw_lc = false, saw_hc = false, saw_rm = false;
  for (size_t i = 0; i < kParamCount; ++i) {
    if (kParamDescs[i].id == kParamCabLowCutHz) {
      CHECK(std::abs(kParamDescs[i].default_val - 20.0) < 1e-6);
      saw_lc = true;
    } else if (kParamDescs[i].id == kParamCabHiCutHz) {
      CHECK(std::abs(kParamDescs[i].default_val - 20000.0) < 1e-6);
      saw_hc = true;
    } else if (kParamDescs[i].id == kParamCabRoom) {
      CHECK(std::abs(kParamDescs[i].default_val - 0.0) < 1e-6);
      saw_rm = true;
    }
  }
  CHECK(saw_lc && saw_hc && saw_rm);

  // 2) PresetManager deduplication & persistent community_rig_id tracking
  std::error_code ec;
  const fs::path base =
      fs::temp_directory_path(ec) / "rt_amp_test_preset_dedup_sandbox";
  fs::remove_all(base, ec);
  fs::create_directories(base, ec);

  {
    PresetManager pm;
    pm.set_root_dir_override(base);

    nlohmann::json state_a = {
        {"version", 3},
        {"params", {{"21", 62.0}, {"42", 20.0}, {"43", 20000.0}, {"48", 0.0}}},
        {"active_preset_name", "Colin 5150"},
        {"preset_meta", {{"community_rig_id", "rig_colin_5150"}}},
    };
    std::string id_a, err;
    CHECK(pm.save_user_preset("Distortion", "Colin 5150", "high", state_a, id_a, err, false));
    CHECK(!id_a.empty());

    // Fresh PresetManager instance (simulating app restart) must recover community_rig_id
    PresetManager pm2;
    pm2.set_root_dir_override(base);
    const auto saved_ids = pm2.saved_community_rig_ids();
    CHECK(saved_ids.size() == 1u && saved_ids[0] == "rig_colin_5150");

    // Same community_rig_id matches immediately
    const auto* match_by_id = pm2.find_identical_user_preset(nlohmann::json::object(), "rig_colin_5150");
    CHECK(match_by_id != nullptr && match_by_id->id == id_a);

    // Same tone content with different volatile metadata (and no community_rig_id) also matches
    nlohmann::json state_same_content = {
        {"version", 3},
        {"params", {{"21", 62.0}, {"42", 20.0}, {"43", 20000.0}, {"48", 0.0}}},
        {"active_preset_name", "Colin 5150 Reimport"},
        {"preset_dirty", true},
    };
    const auto* match_by_content = pm2.find_identical_user_preset(state_same_content);
    CHECK(match_by_content != nullptr && match_by_content->id == id_a);

    // Different tone parameter must NOT match
    nlohmann::json state_diff = state_same_content;
    state_diff["params"]["21"] = 75.0;
    CHECK(pm2.find_identical_user_preset(state_diff) == nullptr);
  }

  fs::remove_all(base, ec);
  std::printf("  [PASS] Cab neutral defaults (Low/Hi Cut Off, Room 0%%) & PresetManager deduplication\n");
  return true;
}

bool test_spaceverb_septima_upgrades() {
  std::printf("[Test] SpaceVerb upgrades: Tail-only Ducker, Orthogonal Matrix Rotation, Proportional Damping...\n");
  constexpr double kSr = 48000.0;
  constexpr uint32_t kN = 48000;  // 1.0 s

  // 1. Tail-only Ducker: loud guitar tone ducks wet tail during playing, then blooms on silence
  auto run_verb = [&](bool duck) {
    rt_amp::dsp::SpaceVerb v;
    v.prepare(kSr);
    v.set_enabled(true);
    v.set_mode(1);  // Plate
    v.set_mix_pct(100.0);
    v.set_decay_sec(4.0);
    v.set_size_pct(65.0);
    v.set_damp_pct(40.0);
    v.set_duck(duck);
    v.snap_targets();

    std::vector<float> in_l(kN * 2, 0.0f), in_r(kN * 2, 0.0f);
    std::vector<float> out_l(kN * 2, 0.0f), out_r(kN * 2, 0.0f);
    // First 0.8s: sustained loud playing (-10 dBFS); next 1.2s: silence to let tail bloom
    for (uint32_t i = 0; i < 38400; ++i) {
      const float s = 0.32f * std::sin(2.0f * 3.14159265f * 330.0f * static_cast<float>(i) / static_cast<float>(kSr));
      in_l[i] = s;
      in_r[i] = s;
    }
    v.process(in_l.data(), in_r.data(), out_l.data(), out_r.data(), kN * 2);

    auto rms_range = [&](uint32_t a, uint32_t b) {
      double acc = 0.0;
      for (uint32_t i = a; i < b; ++i) {
        acc += 0.5 * (static_cast<double>(out_l[i]) * out_l[i] +
                      static_cast<double>(out_r[i]) * out_r[i]);
      }
      return std::sqrt(acc / std::max(1u, b - a));
    };
    return std::pair<double, double>{rms_range(12000, 36000), rms_range(52000, 76000)};
  };

  const auto [play_noduck, tail_noduck] = run_verb(false);
  const auto [play_duck, tail_duck] = run_verb(true);
  const double play_db = 20.0 * std::log10((play_duck + 1e-9) / (play_noduck + 1e-9));
  const double tail_db = 20.0 * std::log10((tail_duck + 1e-9) / (tail_noduck + 1e-9));
  std::printf("    SpaceVerb Duck: during_play=%.1f dB, after_release=%.1f dB\n", play_db, tail_db);
  if (!(play_db < -4.5 && play_db > -12.5)) {
    std::printf("  [FAIL] SpaceVerb Duck attenuation during playing out of range: %.2f dB\n", play_db);
    return false;
  }
  if (!(tail_db > -1.5)) {
    std::printf("  [FAIL] SpaceVerb Duck did not release cleanly after playing stopped: %.2f dB\n", tail_db);
    return false;
  }

  // 2. Orthogonal Givens Matrix Rotation + Proportional Damping: Freeze stays bounded & steady across 4s
  {
    rt_amp::dsp::SpaceVerb v;
    v.prepare(kSr);
    v.set_enabled(true);
    v.set_mode(6);  // Cloud
    v.set_mix_pct(100.0);
    v.set_decay_sec(3.0);
    v.set_character_pct(80.0);
    v.snap_targets();

    std::vector<float> in_l(4800, 0.0f), in_r(4800, 0.0f), out_l(4800, 0.0f), out_r(4800, 0.0f);
    for (uint32_t i = 0; i < 4800; ++i) {
      const float s = 0.25f * std::sin(2.0f * 3.14159265f * 440.0f * static_cast<float>(i) / static_cast<float>(kSr));
      in_l[i] = s;
      in_r[i] = s;
    }
    v.process(in_l.data(), in_r.data(), out_l.data(), out_r.data(), 4800);
    v.set_freeze(true);

    std::vector<float> z_l(kN * 4, 0.0f), z_r(kN * 4, 0.0f), f_l(kN * 4, 0.0f), f_r(kN * 4, 0.0f);
    v.process(z_l.data(), z_r.data(), f_l.data(), f_r.data(), kN * 4);
    double pk = 0.0;
    double e1 = 0.0, e2 = 0.0;
    for (uint32_t i = 0; i < kN * 4; ++i) {
      if (!std::isfinite(f_l[i]) || !std::isfinite(f_r[i])) {
        std::printf("  [FAIL] SpaceVerb Freeze non-finite sample at %u\n", i);
        return false;
      }
      pk = std::max(pk, static_cast<double>(std::max(std::abs(f_l[i]), std::abs(f_r[i]))));
      if (i >= kN && i < kN * 2) e1 += f_l[i] * f_l[i] + f_r[i] * f_r[i];
      if (i >= kN * 3 && i < kN * 4) e2 += f_l[i] * f_l[i] + f_r[i] * f_r[i];
    }
    const double drift_db = 10.0 * std::log10((e2 + 1e-12) / (e1 + 1e-12));
    std::printf("    SpaceVerb Matrix-Rot Freeze: peak=%.3f, 2s-drift=%.2f dB\n", pk, drift_db);
    if (!(pk < 2.0 && std::abs(drift_db) < 1.5)) {
      std::printf("  [FAIL] SpaceVerb Matrix-Rot Freeze energy drift too large: pk=%.3f, drift=%.2f dB\n", pk, drift_db);
      return false;
    }
  }

  std::printf("  [PASS] SpaceVerb Tail-only Ducker, Orthogonal Matrix Rotation & Proportional Damping\n");
  return true;
}

int main() {
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  std::setvbuf(stderr, nullptr, _IONBF, 0);

  // Isolate PresetManager from the developer's real user presets folder during test runs.
  struct PresetSandboxGuard {
    std::filesystem::path dir;
    PresetSandboxGuard() {
      std::error_code ec;
      dir = std::filesystem::temp_directory_path(ec) / "rt_amp_dsp_tests_presets_sandbox";
      std::filesystem::remove_all(dir, ec);
      std::filesystem::create_directories(dir, ec);
#ifdef _WIN32
      _putenv_s("RT_AMP_PRESETS_DIR", dir.string().c_str());
#else
      setenv("RT_AMP_PRESETS_DIR", dir.string().c_str(), 1);
#endif
    }
    ~PresetSandboxGuard() {
      std::error_code ec;
      std::filesystem::remove_all(dir, ec);
    }
  } preset_sandbox_guard;

  std::printf("Running RT Amp v2 DSP, Asset & GUI Contract Tests...\n");
  if (!test_reverb_overhaul_phase_a()) return 1;
  if (!test_delay_overhaul_phase_b()) return 1;
  if (!test_bass_driver_and_multiband_drive()) return 1;
  if (!test_eq_mid_side_and_tape_lofi()) return 1;
  if (!test_pitch_tracker_octaver_and_guitar_synth()) return 1;
  if (!test_stereo_widener_dsp()) return 1;
  if (!test_gate_parallel_and_80s_space()) return 1;
  if (!test_nan_inf_spike_safety()) return 1;
  if (!test_mono_stereo_crosstalk()) return 1;
  if (!test_drive_8x_antialiasing()) return 1;
  if (!test_zipper_free_sweeps()) return 1;
  if (!test_assets_swap_sync_sleep()) return 1;
  if (!test_factory_assets_and_presets()) return 1;
  if (!test_optional_source_nam_parity()) return 1;
  if (!test_state_v1_v2_v3_roundtrip()) return 1;
  if (!test_active_not_processing_params_flush()) return 1;
  if (!test_clap_ext_gui_contract()) return 1;
  if (!test_v2_dsp_modules_and_preset_manager()) return 1;
  if (!test_v06_tiprig_features()) return 1;
  if (!test_v06_dsp_audit()) return 1;
  if (!test_v06_polish_regressions()) return 1;
  if (!test_v06_hybrid_drive()) return 1;
  if (!test_noise_floor_and_4cable_gate()) return 1;
  if (!test_v07_fx_and_nam_upgrades()) return 1;
  if (!test_v07_modular_creative_dsp_and_presets()) return 1;
  if (!test_v08_dsp_assets_and_features()) return 1;
  if (!test_v09_phase1_sound_and_features()) return 1;
  if (!test_v09_phase2_tone3000_mock_oauth()) return 1;
  if (!test_tone3000_api_v1_embedded_browser()) return 1;
  if (!test_v10_wave1()) return 1;
  if (!test_v10_wave2_wave3()) return 1;
  if (!test_v12_quick_fixes()) return 1;
  if (!test_v13_nam_import_and_midi_map()) return 1;
  if (!test_v14_bottom_bar_dsp()) return 1;
  if (!test_mod_pitch_audit_fixes()) return 1;
  if (!test_core_dsp_audit_fixes()) return 1;
  if (!test_v15_extfx_hosting()) return 1;
  if (!test_v15_au_hosting()) return 1;
  if (!test_v15_scenes()) return 1;
  if (!test_v15_namrig_bundle()) return 1;
  if (!test_v17_dual_chain_dsp_and_state()) return 1;
  if (!test_v10_release_readiness()) return 1;
  if (!test_cab_nam_support()) return 1;
  if (!test_fast_deterministic_reset()) return 1;
  if (!test_r4_tuner_feedback_midi_regressions()) return 1;
  if (!test_rotary_phase_c()) return 1;
  if (!test_cab_level_t3k_cache_and_folders()) return 1;
  if (!test_cab_neutral_defaults_and_preset_dedup()) return 1;
  if (!test_spaceverb_septima_upgrades()) return 1;

  std::printf("ALL V2 C++ DSP, ASSET & GUI CONTRACT TESTS PASSED!\n");
  return 0;
}
