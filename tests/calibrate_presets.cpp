#include "assets/FactoryAssets.h"
#include "assets/FactoryPresets.h"
#include "dsp/DspChain.h"
#include "plugin/rt_amp_ids.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace {

constexpr double kSampleRate = 48000.0;
constexpr double kTargetPresetLufs = -16.0;
constexpr double kLufsTolerance = 0.8;
constexpr double kMaxTruePeakDbtp = -1.5;
constexpr double kStandardDiLufs = -22.0;

struct Bq {
  double b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0;
  double z1 = 0, z2 = 0;
  double process(double x) noexcept {
    const double y = b0 * x + z1;
    z1 = b1 * x - a1 * y + z2;
    z2 = b2 * x - a2 * y;
    return y;
  }
};

// ITU-R BS.1770-4 K-weighting coefficients for 48000 Hz
std::pair<Bq, Bq> make_bs1770_k_weight_48k() noexcept {
  Bq stage1{1.53512485958697, -2.69169618940638, 1.19839281085285,
            -1.69065929318241, 0.73248077421585, 0.0, 0.0};
  Bq stage2{1.0, -2.0, 1.0, -1.99004745483398, 0.99007225036621, 0.0, 0.0};
  return {stage1, stage2};
}

double compute_integrated_lufs(const std::vector<float>& l, const std::vector<float>& r) {
  const size_t n = std::min(l.size(), r.size());
  if (n < 19200) {
    return -100.0;
  }
  auto [s1_l, s2_l] = make_bs1770_k_weight_48k();
  auto [s1_r, s2_r] = make_bs1770_k_weight_48k();

  std::vector<double> kl(n), kr(n);
  for (size_t i = 0; i < n; ++i) {
    kl[i] = s2_l.process(s1_l.process(static_cast<double>(l[i])));
    kr[i] = s2_r.process(s1_r.process(static_cast<double>(r[i])));
  }

  constexpr size_t kBlock = 19200;  // 400 ms @ 48 kHz
  constexpr size_t kStep = 4800;    // 100 ms @ 48 kHz
  std::vector<double> block_powers;
  for (size_t start = 0; start + kBlock <= n; start += kStep) {
    double sum_l = 0.0, sum_r = 0.0;
    for (size_t i = 0; i < kBlock; ++i) {
      const double vl = kl[start + i];
      const double vr = kr[start + i];
      sum_l += vl * vl;
      sum_r += vr * vr;
    }
    const double z = (sum_l + sum_r) / static_cast<double>(kBlock);
    const double lufs = -0.691 + 10.0 * std::log10(std::max(z, 1.0e-24));
    if (lufs > -70.0) {
      block_powers.push_back(z);
    }
  }
  if (block_powers.empty()) {
    return -100.0;
  }

  double mean_abs = 0.0;
  for (double z : block_powers) {
    mean_abs += z;
  }
  mean_abs /= static_cast<double>(block_powers.size());
  const double rel_thresh = mean_abs * std::pow(10.0, -1.0);  // -10 LU

  double sum_rel = 0.0;
  size_t cnt_rel = 0;
  for (double z : block_powers) {
    if (z > rel_thresh) {
      sum_rel += z;
      ++cnt_rel;
    }
  }
  if (cnt_rel == 0) {
    return -0.691 + 10.0 * std::log10(std::max(mean_abs, 1.0e-24));
  }
  return -0.691 + 10.0 * std::log10(std::max(sum_rel / static_cast<double>(cnt_rel), 1.0e-24));
}

double compute_true_peak_dbtp(const std::vector<float>& l, const std::vector<float>& r) {
  auto chan_tp = [](const std::vector<float>& s) -> double {
    double pk = 0.0;
    const size_t n = s.size();
    for (size_t i = 0; i < n; ++i) {
      pk = std::max(pk, std::abs(static_cast<double>(s[i])));
      if (i >= 1 && i + 2 < n) {
        const double y0 = s[i - 1], y1 = s[i], y2 = s[i + 1], y3 = s[i + 2];
        for (int sub = 1; sub <= 3; ++sub) {
          const double t = 0.25 * static_cast<double>(sub);
          const double t2 = t * t;
          const double t3 = t2 * t;
          const double v = 0.5 * ((2.0 * y1) + (-y0 + y2) * t +
                                  (2.0 * y0 - 5.0 * y1 + 4.0 * y2 - y3) * t2 +
                                  (-y0 + 3.0 * y1 - 3.0 * y2 + y3) * t3);
          pk = std::max(pk, std::abs(v));
        }
      }
    }
    return pk;
  };
  const double pk = std::max(chan_tp(l), chan_tp(r));
  return 20.0 * std::log10(std::max(pk, 1.0e-12));
}

double compute_rms_db(const std::vector<float>& l, const std::vector<float>& r) {
  const size_t n = std::min(l.size(), r.size());
  double ss = 0.0;
  for (size_t i = 0; i < n; ++i) {
    ss += static_cast<double>(l[i]) * l[i] + static_cast<double>(r[i]) * r[i];
  }
  return 10.0 * std::log10(ss / std::max<size_t>(1, 2 * n) + 1.0e-24);
}

bool load_wav_mono_48k_window(const std::filesystem::path& path,
                              double start_sec,
                              double dur_sec,
                              std::vector<float>& out) {
  std::ifstream ifs(path, std::ios::binary | std::ios::ate);
  if (!ifs.is_open()) {
    return false;
  }
  const size_t sz = static_cast<size_t>(ifs.tellg());
  if (sz < 44) {
    return false;
  }
  ifs.seekg(0, std::ios::beg);
  std::vector<uint8_t> bytes(sz);
  if (!ifs.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(sz))) {
    return false;
  }
  auto u16 = [&](size_t o) -> uint16_t { return uint16_t(bytes[o] | (bytes[o + 1] << 8)); };
  auto u32 = [&](size_t o) -> uint32_t {
    return uint32_t(bytes[o]) | (uint32_t(bytes[o + 1]) << 8) |
           (uint32_t(bytes[o + 2]) << 16) | (uint32_t(bytes[o + 3]) << 24);
  };
  uint16_t fmt = 0, ch = 0, bps = 0, align = 0;
  uint32_t sr = 0, data_bytes = 0;
  size_t data_off = 0, pos = 12;
  while (pos + 8 <= sz) {
    const uint32_t csz = u32(pos + 4);
    if (pos + 8 + csz > sz) break;
    if (std::memcmp(bytes.data() + pos, "fmt ", 4) == 0 && csz >= 16) {
      fmt = u16(pos + 8);
      ch = u16(pos + 10);
      sr = u32(pos + 12);
      align = u16(pos + 20);
      bps = u16(pos + 22);
      if (fmt == 0xFFFE && csz >= 40) fmt = u16(pos + 32);
    } else if (std::memcmp(bytes.data() + pos, "data", 4) == 0) {
      data_off = pos + 8;
      data_bytes = csz;
      break;
    }
    pos += 8 + csz + (csz & 1u);
  }
  if (!data_off || sr != 48000 || ch == 0 || align == 0) return false;
  const size_t total_frames = data_bytes / align;
  const size_t start_f = std::min(total_frames, static_cast<size_t>(start_sec * 48000.0));
  const size_t want_f = static_cast<size_t>(dur_sec * 48000.0);
  const size_t count = std::min(want_f, total_frames - start_f);
  if (count < 48000) return false;

  out.resize(count);
  for (size_t i = 0; i < count; ++i) {
    const size_t off = data_off + (start_f + i) * align;
    float v = 0.0f;
    if (fmt == 3 && bps == 32) {
      uint32_t u = u32(off);
      std::memcpy(&v, &u, sizeof(float));
    } else if (fmt == 1 && bps == 24) {
      int32_t iv = int32_t(bytes[off]) | (int32_t(bytes[off + 1]) << 8) | (int32_t(bytes[off + 2]) << 16);
      if (iv & 0x800000) iv |= int32_t(0xFF000000u);
      v = static_cast<float>(iv) / 8388608.0f;
    } else if (fmt == 1 && bps == 16) {
      v = static_cast<float>(static_cast<int16_t>(u16(off))) / 32768.0f;
    } else {
      return false;
    }
    out[i] = std::isfinite(v) ? v : 0.0f;
  }
  return true;
}

std::vector<float> make_synth_di(rt_amp::assets::AssetCategory cat) {
  constexpr size_t kN = 48000 * 6;
  std::vector<float> buf(kN, 0.0f);
  for (size_t i = 0; i < kN; ++i) {
    const double t = static_cast<double>(i) / kSampleRate;
    const double seg = std::fmod(t, 1.5);
    const double env = std::exp(-2.0 * seg) * (1.0 - std::exp(-350.0 * seg));
    const double f0 = (cat == rt_amp::assets::AssetCategory::kClean) ? 146.83 : 82.41;
    buf[i] = static_cast<float>(
        0.22 * env *
        (0.55 * std::sin(2.0 * rt_amp::dsp::kPi * f0 * t) +
         0.30 * std::sin(2.0 * rt_amp::dsp::kPi * 2.0 * f0 * t + 0.3) +
         0.15 * std::sin(2.0 * rt_amp::dsp::kPi * 3.0 * f0 * t + 0.7)));
  }
  return buf;
}

void normalize_di_lufs(std::vector<float>& buf, double target_lufs) {
  const double cur = compute_integrated_lufs(buf, buf);
  if (cur > -80.0) {
    const double g = std::pow(10.0, (target_lufs - cur) * 0.05);
    for (float& v : buf) {
      v = static_cast<float>(static_cast<double>(v) * g);
    }
  }
}

bool configure_preset(rt_amp::dsp::DspChain& chain, const rt_amp::assets::MasterPreset& p) {
  const int amp_idx = rt_amp::assets::find_factory_amp_by_id(p.amp_id);
  const int cab_a_idx = rt_amp::assets::find_factory_ir_by_id(p.cab_a_ir_id);
  const int cab_b_idx = rt_amp::assets::find_factory_ir_by_id(p.cab_b_ir_id);

  chain.set_param(rt_amp::kParamBypass, 0.0);
  chain.set_param(rt_amp::kParamInputGainDb, 0.0);
  chain.set_param(rt_amp::kParamOutGainDb, p.out_gain_db);

  chain.set_param(rt_amp::kParamGateEnable, p.gate_enable ? 1.0 : 0.0);
  chain.set_param(rt_amp::kParamGateThresholdDb, p.gate_threshold_db);
  chain.set_param(rt_amp::kParamGateReleaseMs, p.gate_release_ms);
  chain.set_param(rt_amp::kParamGateRangeDb, p.gate_range_db);
  chain.set_param(rt_amp::kParamGateResponse, static_cast<double>(p.gate_response));

  chain.set_param(rt_amp::kParamCompEnable, p.comp_enable ? 1.0 : 0.0);
  chain.set_param(rt_amp::kParamCompModel, static_cast<double>(p.comp_model));
  chain.set_param(rt_amp::kParamCompAmount, p.comp_amount);
  chain.set_param(rt_amp::kParamCompMix, p.comp_mix);
  chain.set_param(rt_amp::kParamCompLevelDb, p.comp_level_db);
  chain.set_param(rt_amp::kParamCompAttack, static_cast<double>(p.comp_attack));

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
  chain.set_param(rt_amp::kParamAmpMasterDb, p.amp_master_db);

  chain.set_param(rt_amp::kParamCabEnable, p.cab_enable ? 1.0 : 0.0);
  chain.set_param(rt_amp::kParamCabBlend, p.cab_blend);
  chain.set_param(rt_amp::kParamCabLowCutHz, p.cab_low_cut_hz);
  chain.set_param(rt_amp::kParamCabHiCutHz, p.cab_hi_cut_hz);
  chain.set_param(rt_amp::kParamCabPhaseB, p.cab_phase_b ? 1.0 : 0.0);
  chain.set_param(rt_amp::kParamCabRoom, p.cab_room_pct);
  chain.set_param(rt_amp::kParamCabAlign, 1.0);
  chain.set_cab_b_enabled(p.cab_blend > 0.01);

  chain.set_param(rt_amp::kParamEqEnable, p.eq_enable ? 1.0 : 0.0);
  chain.set_param(rt_amp::kParamEqPostFx, p.eq_post_fx ? 1.0 : 0.0);
  chain.set_param(rt_amp::kParamEqChugMode, p.eq_chug_pct);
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

  const bool ok_nam = (amp_idx >= 0) && chain.load_nam_embedded(static_cast<size_t>(amp_idx));
  const bool ok_a = (cab_a_idx >= 0) && chain.load_cab_a_embedded(static_cast<size_t>(cab_a_idx));
  const bool ok_b = (cab_b_idx >= 0) && chain.load_cab_b_embedded(static_cast<size_t>(cab_b_idx));
  bool ok_drv = true;
  if (p.drive_mode >= 5) {
    ok_drv = chain.load_drive_embedded(static_cast<size_t>(p.drive_mode - 5));
  } else {
    chain.clear_drive_embedded();
  }
  const int preset_idx = rt_amp::assets::find_master_preset_by_key(p.load_key);
  rt_amp::dsp::ModularChainSnapshot special_chain{};
  if (preset_idx >= 0 && rt_amp::assets::build_special_preset_chain(static_cast<size_t>(preset_idx), special_chain)) {
    for (uint8_t si = 0; si < special_chain.count; ++si) {
      const auto& cs = special_chain.slots[si];
      if (cs.type == rt_amp::dsp::ModuleType::kDrive && cs.mode >= 5 && cs.mode <= 8) {
        ok_drv = ok_drv && chain.load_drive_embedded(static_cast<size_t>(cs.mode - 5), cs.inst_idx);
      } else if (cs.type == rt_amp::dsp::ModuleType::kFuzz && cs.mode >= 4 && cs.mode <= 6) {
        ok_drv = ok_drv && chain.load_fuzz_embedded(static_cast<size_t>(cs.mode - 4), cs.inst_idx);
      }
    }
    chain.publish_chain_plan(special_chain);
    chain.pull_published_plan_no_xfade();
  } else {
    auto canonical = rt_amp::dsp::make_canonical_chain(p.eq_post_fx);
    if (auto ci = canonical.find_first_index(rt_amp::dsp::ModuleType::kCab); ci >= 0) {
      canonical.slots[static_cast<size_t>(ci)].toggles[2] = (p.cab_blend > 0.01);
    }
    chain.publish_chain_plan(canonical);
    chain.pull_published_plan_no_xfade();
    // Re-apply params onto freshly published canonical chain
    chain.set_param(rt_amp::kParamCompEnable, p.comp_enable ? 1.0 : 0.0);
    chain.set_param(rt_amp::kParamCompModel, static_cast<double>(p.comp_model));
    chain.set_param(rt_amp::kParamCompAmount, p.comp_amount);
    chain.set_param(rt_amp::kParamCompMix, p.comp_mix);
    chain.set_param(rt_amp::kParamCompLevelDb, p.comp_level_db);
    chain.set_param(rt_amp::kParamCompAttack, static_cast<double>(p.comp_attack));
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
    chain.set_param(rt_amp::kParamAmpMasterDb, p.amp_master_db);
    chain.set_param(rt_amp::kParamCabEnable, p.cab_enable ? 1.0 : 0.0);
    chain.set_param(rt_amp::kParamCabBlend, p.cab_blend);
    chain.set_param(rt_amp::kParamCabLowCutHz, p.cab_low_cut_hz);
    chain.set_param(rt_amp::kParamCabHiCutHz, p.cab_hi_cut_hz);
    chain.set_param(rt_amp::kParamCabRoom, p.cab_room_pct);
    chain.set_param(rt_amp::kParamCabPhaseB, p.cab_phase_b ? 1.0 : 0.0);
    chain.set_param(rt_amp::kParamCabAlign, 1.0);
    chain.set_param(rt_amp::kParamEqEnable, p.eq_enable ? 1.0 : 0.0);
    chain.set_param(rt_amp::kParamEqPostFx, p.eq_post_fx ? 1.0 : 0.0);
    chain.set_param(rt_amp::kParamEqChugMode, p.eq_chug_pct);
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
  }
  chain.commit_pending_assets();
  chain.snap_targets();
  chain.reset();
  return ok_nam && ok_a && ok_b && ok_drv;
}

bool write_wav_stereo_24bit(const std::filesystem::path& path,
                            const std::vector<float>& l,
                            const std::vector<float>& r) {
  const size_t frames = std::min(l.size(), r.size());
  if (frames == 0) return false;
  std::filesystem::create_directories(path.parent_path());
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  if (!out.is_open()) return false;

  const uint32_t sr = 48000u;
  const uint16_t ch = 2u;
  const uint16_t bps = 24u;
  const uint16_t align = ch * (bps / 8u);
  const uint32_t byte_rate = sr * align;
  const uint32_t data_bytes = static_cast<uint32_t>(frames * align);
  const uint32_t riff_bytes = 36u + data_bytes;

  auto put_u16 = [&](uint16_t v) {
    const uint8_t b[2] = {uint8_t(v & 0xFFu), uint8_t((v >> 8) & 0xFFu)};
    out.write(reinterpret_cast<const char*>(b), 2);
  };
  auto put_u32 = [&](uint32_t v) {
    const uint8_t b[4] = {uint8_t(v & 0xFFu), uint8_t((v >> 8) & 0xFFu),
                          uint8_t((v >> 16) & 0xFFu), uint8_t((v >> 24) & 0xFFu)};
    out.write(reinterpret_cast<const char*>(b), 4);
  };

  out.write("RIFF", 4);
  put_u32(riff_bytes);
  out.write("WAVE", 4);
  out.write("fmt ", 4);
  put_u32(16u);
  put_u16(1u);  // PCM
  put_u16(ch);
  put_u32(sr);
  put_u32(byte_rate);
  put_u16(align);
  put_u16(bps);
  out.write("data", 4);
  put_u32(data_bytes);

  for (size_t i = 0; i < frames; ++i) {
    const float samps[2] = {l[i], r[i]};
    for (float s : samps) {
      const double cl = std::clamp(static_cast<double>(s), -1.0, 0.9999998);
      int32_t iv = static_cast<int32_t>(std::llround(cl * 8388607.0));
      const uint8_t b[3] = {uint8_t(iv & 0xFF), uint8_t((iv >> 8) & 0xFF), uint8_t((iv >> 16) & 0xFF)};
      out.write(reinterpret_cast<const char*>(b), 3);
    }
  }
  return out.good();
}

std::array<double, 4> compute_band_rms_db(const std::vector<float>& l, const std::vector<float>& r) {
  const size_t n = std::min(l.size(), r.size());
  auto mk_lp = [](double fc) -> Bq {
    const double w0 = 2.0 * rt_amp::dsp::kPi * fc / kSampleRate;
    const double c = std::cos(w0);
    const double a = std::sin(w0) / (2.0 * 0.70710678);
    const double norm = 1.0 / (1.0 + a);
    return {(1.0 - c) * 0.5 * norm, (1.0 - c) * norm, (1.0 - c) * 0.5 * norm, -2.0 * c * norm,
            (1.0 - a) * norm, 0.0, 0.0};
  };
  Bq lp200 = mk_lp(200.0);
  Bq lp2k = mk_lp(2000.0);
  Bq lp6k = mk_lp(6000.0);
  double e0 = 0, e1 = 0, e2 = 0, e3 = 0;
  for (size_t i = 0; i < n; ++i) {
    const double x = 0.5 * (static_cast<double>(l[i]) + static_cast<double>(r[i]));
    const double b200 = lp200.process(x);
    const double b2k = lp2k.process(x);
    const double b6k = lp6k.process(x);
    const double low = b200;
    const double mid = b2k - b200;
    const double himid = b6k - b2k;
    const double air = x - b6k;
    e0 += low * low;
    e1 += mid * mid;
    e2 += himid * himid;
    e3 += air * air;
  }
  const double inv = 1.0 / std::max<size_t>(1, n);
  return {10.0 * std::log10(e0 * inv + 1e-18), 10.0 * std::log10(e1 * inv + 1e-18),
          10.0 * std::log10(e2 * inv + 1e-18), 10.0 * std::log10(e3 * inv + 1e-18)};
}

std::array<double, 5> compute_5band_rel_db(const std::vector<float>& l, const std::vector<float>& r) {
  const size_t n = std::min(l.size(), r.size());
  auto mk_lp = [](double fc) -> Bq {
    const double w0 = 2.0 * rt_amp::dsp::kPi * fc / kSampleRate;
    const double c = std::cos(w0);
    const double a = std::sin(w0) / (2.0 * 0.70710678);
    const double norm = 1.0 / (1.0 + a);
    return {(1.0 - c) * 0.5 * norm, (1.0 - c) * norm, (1.0 - c) * 0.5 * norm, -2.0 * c * norm,
            (1.0 - a) * norm, 0.0, 0.0};
  };
  Bq lp250 = mk_lp(250.0);
  Bq lp600 = mk_lp(600.0);
  Bq lp2k = mk_lp(2000.0);
  Bq lp5500 = mk_lp(5500.0);
  Bq lp12k = mk_lp(12000.0);
  double e_low = 0, e_lmid = 0, e_mid = 0, e_pres = 0, e_fizz = 0;
  for (size_t i = 0; i < n; ++i) {
    const double x = 0.5 * (static_cast<double>(l[i]) + static_cast<double>(r[i]));
    const double b250 = lp250.process(x);
    const double b600 = lp600.process(x);
    const double b2k = lp2k.process(x);
    const double b5500 = lp5500.process(x);
    const double b12k = lp12k.process(x);
    const double low = b250;
    const double lmid = b600 - b250;
    const double mid = b2k - b600;
    const double pres = b5500 - b2k;
    const double fizz = b12k - b5500;
    e_low += low * low;
    e_lmid += lmid * lmid;
    e_mid += mid * mid;
    e_pres += pres * pres;
    e_fizz += fizz * fizz;
  }
  const double inv = 1.0 / std::max<size_t>(1, n);
  const double db_mid = 10.0 * std::log10(e_mid * inv + 1e-18);
  return {10.0 * std::log10(e_low * inv + 1e-18) - db_mid,
          10.0 * std::log10(e_lmid * inv + 1e-18) - db_mid,
          0.0,
          10.0 * std::log10(e_pres * inv + 1e-18) - db_mid,
          10.0 * std::log10(e_fizz * inv + 1e-18) - db_mid};
}

struct CuratedSpec {
  rt_amp::assets::MasterPreset preset;
  const char* wav_slug;  // non-null to export WAV audition
};

const rt_amp::assets::MasterPreset& fixed_orange_curated_spec() {
  static const rt_amp::assets::MasterPreset kFixedOrange = {
      "cur_crunch_orange_stoner",
      "Orange Brit Stoner Grit",
      "Open organic Orange OD120 Ch2 crunch into Mix-Ready Brit G65 Greenback & Warm Studio cabs.",
      rt_amp::assets::AssetCategory::kCrunch,
      true, -58.0, 55.0, -80.0, 0, 0.0,
      false, "open_punch", 0.0, 68.0, 3, 2.0, 0.0, 2,
      true, "crunch_07", 32.0, 4.9, 5.4, 5.0, 10.0, 5.0,
      true, "greenback_warm", "ir_35_rt_mixready_crunch_brit_g65_greenback", "ir_36_rt_mixready_crunch_warm_studio", 45.0, 80.0, 11500.0, false,
      false, "vintage_tape", 20.0, 340.0, 22.0, 5, false,
      true, "studio_room", 16.0, 42.0, 1.3, 16.0, 52.0,
      false, 1, 22.0, 55.0, 0.0, 1,
      1, 0,
      false, false, {0.0, 0.0, 0.0, 0.0, 0.0, 0.0},
      18.0, 180.0, 4800.0, 150.0, 6600.0,
  };
  return kFixedOrange;
}

const std::array<CuratedSpec, 40>& studio_specs() {
  static const std::array<CuratedSpec, 40> kStudio = {{
      // --- DISTORTION (10) ---
      {{
          "studio_dist_01",
          "Modern Metalcore 5153",
          "Tight EVH 5150 III boosted with Smooth OD into Mesa 57 + V30/DV77.",
          rt_amp::assets::AssetCategory::kDist,
          true, -57.0, 34.0, -85.0, 1, 0.0,
          true, "djent_tight", 0.0, 80.0, 1, 1.5, 1.0, 0,
          true, "dist_02", 48.0, 4.8, 5.4, 4.9, 28.0, 5.1,
          true, "v30_punch", "ir_31_rt_mixready_metal_modern_mesa_57", "ir_30_rt_mixready_metal_tight_v30_dv77", 40.0, 90.0, 13500.0, false,
          false, "vintage_tape", 20.0, 350.0, 24.0, 5, true,
          false, "studio_room", 15.0, 44.0, 1.4, 18.0, 50.0,
          false, 1, 35.0, 60.0, 0.0, 1,
          1, 1,
          false, false, {0.0, 0.0, 0.0, 0.0, 0.0, 0.0},
          18.0, 200.0, 4800.0, 180.0, 6500.0,
      }, "studio_dist_01_modern_metalcore_5153.wav"},
      {{
          "studio_dist_02",
          "Periphery Djent Precision",
          "Surgical Lichtlaerm Prometheus Ch3 with Djent Tight boost into Djent Cut + Dark Royer V30.",
          rt_amp::assets::AssetCategory::kDist,
          true, -56.0, 32.0, -85.0, 1, 0.0,
          true, "djent_tight", 0.0, 78.0, 0, 1.0, 0.0, 0,
          true, "dist_05", 48.0, 4.7, 5.5, 4.8, 36.0, 4.6,
          true, "djent_dual", "ir_33_rt_mixready_metal_djent_cut", "ir_32_rt_mixready_metal_dark_royer_v30", 52.0, 95.0, 6400.0, false,
          false, "vintage_tape", 20.0, 340.0, 24.0, 5, true,
          false, "studio_room", 15.0, 44.0, 1.4, 18.0, 50.0,
          false, 1, 35.0, 60.0, 0.0, 1,
          1, 1,
          true, true, {-0.8, -0.8, 0.6, 0.8, -1.2, -4.0},
          16.0, 220.0, 5000.0, 180.0, 6800.0,
      }, "studio_dist_02_periphery_djent_precision.wav"},
      {{
          "studio_dist_03",
          "German Sub-Metal Herbert",
          "Massive Diezel Herbert Ch3 tightened with Open boost into Mesa 57 + Dark Royer V30.",
          rt_amp::assets::AssetCategory::kDist,
          true, -57.0, 35.0, -85.0, 1, 0.0,
          true, "open_punch", 0.0, 78.0, 1, 1.0, 0.8, 2,
          true, "dist_03", 48.0, 4.7, 5.3, 5.0, 32.0, 5.1,
          true, "v30_punch", "ir_31_rt_mixready_metal_modern_mesa_57", "ir_32_rt_mixready_metal_dark_royer_v30", 38.0, 90.0, 13500.0, false,
          false, "vintage_tape", 20.0, 350.0, 24.0, 5, true,
          false, "studio_room", 16.0, 46.0, 1.5, 18.0, 50.0,
          false, 1, 35.0, 60.0, 0.0, 1,
          1, 1,
          false, false, {0.0, 0.0, 0.0, 0.0, 0.0, 0.0},
          18.0, 200.0, 4800.0, 180.0, 6600.0,
      }, "studio_dist_03_german_sub_metal_herbert.wav"},
      {{
          "studio_dist_04",
          "Drop-C Groove TriAmp",
          "Punchy H&K TriAmp Mk2 Ch5 refined from Rhythm 1 fav into Massive Wall + Djent Cut.",
          rt_amp::assets::AssetCategory::kDist,
          true, -58.0, 35.0, -85.0, 1, 0.0,
          true, "djent_tight", 0.0, 80.0, 2, 0.5, 0.0, 0,
          true, "dist_12", 50.0, 4.8, 5.4, 4.8, 25.0, 4.8,
          true, "djent_dual", "ir_34_rt_mixready_metal_massive_wall", "ir_33_rt_mixready_metal_djent_cut", 38.0, 85.0, 7800.0, false,
          false, "vintage_tape", 20.0, 360.0, 24.0, 5, true,
          false, "studio_room", 16.0, 46.0, 1.5, 18.0, 50.0,
          false, 1, 35.0, 60.0, 0.0, 1,
          1, 1,
          false, false, {0.0, 0.0, 0.0, 0.0, 0.0, 0.0},
          18.0, 200.0, 4800.0, 180.0, 6800.0,
      }, "studio_dist_04_drop_c_groove_triamp.wav"},
      {{
          "studio_dist_05",
          "90s Grunge Wall",
          "Thick harmonically rich Ampete One Ch3 into Massive Wall + Dark Royer V30.",
          rt_amp::assets::AssetCategory::kDist,
          true, -58.0, 40.0, -84.0, 0, 0.0,
          false, "open_punch", 6.0, 74.0, 2, 1.5, 0.5, 2,
          true, "dist_09", 50.0, 5.2, 5.4, 4.8, 15.0, 4.9,
          true, "djent_dual", "ir_34_rt_mixready_metal_massive_wall", "ir_32_rt_mixready_metal_dark_royer_v30", 42.0, 75.0, 12500.0, false,
          false, "vintage_tape", 20.0, 360.0, 24.0, 5, true,
          false, "studio_room", 16.0, 48.0, 1.5, 18.0, 50.0,
          false, 1, 35.0, 60.0, 0.0, 1,
          1, 1,
          false, false, {0.0, 0.0, 0.0, 0.0, 0.0, 0.0},
          18.0, 200.0, 4600.0, 170.0, 6600.0,
      }, "studio_dist_05_90s_grunge_wall.wav"},
      {{
          "studio_dist_06",
          "Classic 80s Thrash 2203",
          "Snarling modded Marshall JMP 2203 driven with Bite OD into Tight V30/DV77 + Dark Royer.",
          rt_amp::assets::AssetCategory::kDist,
          true, -56.0, 35.0, -85.0, 1, 0.0,
          true, "modern_bite", 5.0, 74.0, 2, 1.5, 0.0, 1,
          true, "dist_14", 44.0, 4.9, 5.5, 4.9, 26.0, 4.8,
          true, "v30_punch", "ir_30_rt_mixready_metal_tight_v30_dv77", "ir_32_rt_mixready_metal_dark_royer_v30", 48.0, 90.0, 7600.0, false,
          false, "vintage_tape", 20.0, 350.0, 22.0, 5, true,
          false, "studio_room", 15.0, 44.0, 1.4, 18.0, 52.0,
          false, 1, 35.0, 60.0, 0.0, 1,
          1, 1,
          true, true, {0.0, -0.8, 0.0, 0.6, -0.8, -2.5},
          16.0, 200.0, 4600.0, 180.0, 6500.0,
      }, "studio_dist_06_classic_80s_thrash_2203.wav"},
      {{
          "studio_dist_07",
          "Pop-Punk Power Chords",
          "Crisp mid-forward Marshall JVM 210H Ch6 into Mesa 57 + Brit G65 Greenback.",
          rt_amp::assets::AssetCategory::kDist,
          true, -58.0, 38.0, -84.0, 1, 0.0,
          false, "classic_808", 0.0, 78.0, 2, 1.5, 0.5, 0,
          true, "dist_13", 38.0, 4.8, 5.6, 4.7, 22.0, 4.5,
          true, "v30_punch", "ir_31_rt_mixready_metal_modern_mesa_57", "ir_35_rt_mixready_crunch_brit_g65_greenback", 50.0, 85.0, 6500.0, false,
          false, "vintage_tape", 18.0, 340.0, 22.0, 5, true,
          false, "studio_room", 15.0, 44.0, 1.4, 18.0, 50.0,
          false, 1, 35.0, 60.0, 0.0, 1,
          1, 1,
          true, false, {0.0, 0.0, 0.5, 0.5, -0.5, -2.5},
          16.0, 200.0, 4800.0, 170.0, 6600.0,
      }, "studio_dist_07_pop_punk_power_chords.wav"},
      {{
          "studio_dist_08",
          "Melodic Rock SLO100",
          "Polished Soldano SLO100 Ch3 rhythm with Smooth boost into Dark Royer V30 + Mesa 57.",
          rt_amp::assets::AssetCategory::kDist,
          true, -57.0, 38.0, -84.0, 1, 0.0,
          true, "classic_808", 0.0, 76.0, 2, 0.8, 0.5, 0,
          true, "dist_01", 44.0, 4.9, 5.4, 4.7, 22.0, 5.1,
          true, "v30_punch", "ir_32_rt_mixready_metal_dark_royer_v30", "ir_31_rt_mixready_metal_modern_mesa_57", 42.0, 85.0, 12500.0, false,
          false, "vintage_tape", 20.0, 350.0, 24.0, 5, true,
          false, "studio_room", 16.0, 46.0, 1.5, 18.0, 50.0,
          false, 1, 35.0, 60.0, 0.0, 1,
          1, 1,
          false, false, {0.0, 0.0, 0.0, 0.0, 0.0, 0.0},
          18.0, 200.0, 4800.0, 170.0, 6600.0,
      }, "studio_dist_08_melodic_rock_slo100.wav"},
      {{
          "studio_dist_09",
          "Tight Prog Fryette",
          "Articulate Fryette Deliverance 120 Ch4 with Open boost into Tight V30/DV77 + Dark Royer.",
          rt_amp::assets::AssetCategory::kDist,
          true, -56.0, 34.0, -85.0, 1, 0.0,
          true, "open_punch", 0.0, 76.0, 2, 1.0, 0.0, 2,
          true, "dist_07", 48.0, 5.1, 5.3, 4.7, 26.0, 4.5,
          true, "v30_punch", "ir_30_rt_mixready_metal_tight_v30_dv77", "ir_32_rt_mixready_metal_dark_royer_v30", 58.0, 85.0, 6500.0, false,
          false, "vintage_tape", 20.0, 350.0, 24.0, 5, true,
          false, "studio_room", 16.0, 46.0, 1.5, 18.0, 50.0,
          false, 1, 35.0, 60.0, 0.0, 1,
          1, 1,
          true, false, {-0.5, -0.5, 0.4, 0.6, -0.6, -2.5},
          18.0, 200.0, 4800.0, 180.0, 6600.0,
      }, "studio_dist_09_tight_prog_fryette.wav"},
      {{
          "studio_dist_10",
          "Modern Rock Heavy THC",
          "Boutique high-gain THC Sunset Ch5 into Massive Wall + Tight V30/DV77.",
          rt_amp::assets::AssetCategory::kDist,
          true, -57.0, 36.0, -84.0, 1, 0.0,
          false, "open_punch", 8.0, 74.0, 2, 1.5, 0.5, 2,
          true, "dist_16", 46.0, 5.0, 5.5, 4.9, 20.0, 5.0,
          true, "djent_dual", "ir_34_rt_mixready_metal_massive_wall", "ir_30_rt_mixready_metal_tight_v30_dv77", 45.0, 80.0, 13000.0, false,
          false, "vintage_tape", 20.0, 350.0, 24.0, 5, true,
          false, "studio_room", 16.0, 46.0, 1.5, 18.0, 50.0,
          false, 1, 35.0, 60.0, 0.0, 1,
          1, 1,
          false, false, {0.0, 0.0, 0.0, 0.0, 0.0, 0.0},
          18.0, 200.0, 4800.0, 180.0, 6600.0,
      }, "studio_dist_10_modern_rock_heavy_thc.wav"},

      // --- CRUNCH (10) ---
      {{
          "studio_crunch_01",
          "AC-DC Classic Plexi",
          "Dry open Marshall JMP 2203 Ch2 crunch into Brit G65 Greenback + Warm Studio.",
          rt_amp::assets::AssetCategory::kCrunch,
          true, -60.0, 55.0, -80.0, 0, 0.0,
          false, "classic_808", 0.0, 72.0, 2, 2.0, 0.0, 0,
          true, "crunch_03", 26.0, 4.9, 5.5, 5.0, 10.0, 5.1,
          true, "greenback_warm", "ir_35_rt_mixready_crunch_brit_g65_greenback", "ir_36_rt_mixready_crunch_warm_studio", 35.0, 85.0, 12000.0, false,
          false, "vintage_tape", 18.0, 340.0, 20.0, 5, false,
          true, "studio_room", 14.0, 38.0, 1.1, 14.0, 54.0,
          false, 1, 20.0, 55.0, 0.0, 1,
          1, 0,
          false, false, {0.0, 0.0, 0.0, 0.0, 0.0, 0.0},
          16.0, 180.0, 5000.0, 150.0, 6500.0,
      }, "studio_crunch_01_acdc_classic_plexi.wav"},
      {{
          "studio_crunch_02",
          "80s Classic Rock JCM800",
          "Dynamic Marshall JCM800 roar without fuzz into Brit G65 Greenback + Warm Studio.",
          rt_amp::assets::AssetCategory::kCrunch,
          true, -60.0, 55.0, -80.0, 0, 0.0,
          false, "classic_808", 0.0, 74.0, 2, 2.0, 0.0, 0,
          true, "crunch_02", 30.0, 4.9, 5.4, 4.9, 10.0, 5.0,
          true, "greenback_warm", "ir_35_rt_mixready_crunch_brit_g65_greenback", "ir_36_rt_mixready_crunch_warm_studio", 42.0, 80.0, 11500.0, false,
          false, "vintage_tape", 18.0, 340.0, 20.0, 5, false,
          true, "studio_room", 16.0, 42.0, 1.3, 16.0, 52.0,
          false, 1, 20.0, 55.0, 0.0, 1,
          1, 1,
          false, false, {0.0, 0.0, 0.0, 0.0, 0.0, 0.0},
          16.0, 180.0, 4800.0, 150.0, 6500.0,
      }, "studio_crunch_02_80s_classic_rock_jcm800.wav"},
      {{
          "studio_crunch_03",
          "Texas Blues Deluxe",
          "Touch-sensitive Fender Deluxe pushed gently with Smooth OD and dispersive Spring reverb.",
          rt_amp::assets::AssetCategory::kCrunch,
          false, -68.0, 70.0, -76.0, 0, 0.0,
          true, "warm_crunch", 18.0, 60.0, 4, 1.0, 0.0, 0,
          true, "clean_02", 64.0, 4.8, 5.4, 5.0, 5.0, 5.1,
          true, "greenback_warm", "ir_36_rt_mixready_crunch_warm_studio", "ir_39_rt_mixready_clean_open_studio", 45.0, 75.0, 12500.0, false,
          false, "vintage_tape", 18.0, 340.0, 22.0, 4, false,
          true, "spring_plate", 20.0, 46.0, 1.5, 14.0, 46.0,
          true, 1, 22.0, 55.0, 0.0, 2,
          1, 3,
          false, false, {0.0, 0.0, 0.0, 0.0, 0.0, 0.0},
          18.0, 180.0, 4600.0, 160.0, 6800.0,
      }, "studio_crunch_03_texas_blues_deluxe.wav"},
      {{
          "studio_crunch_04",
          "Nashville Edge AC10",
          "Chimey Vox AC10 edge-of-breakup with Smooth comp, Warm Studio + Open Studio and Spring.",
          rt_amp::assets::AssetCategory::kCrunch,
          false, -68.0, 70.0, -76.0, 0, 0.0,
          false, "warm_crunch", 10.0, 64.0, 4, 1.0, 0.0, 0,
          true, "crunch_10", 44.0, 4.8, 5.2, 5.0, 0.0, 5.1,
          true, "greenback_warm", "ir_36_rt_mixready_crunch_warm_studio", "ir_39_rt_mixready_clean_open_studio", 40.0, 75.0, 12500.0, false,
          false, "vintage_tape", 18.0, 340.0, 20.0, 4, false,
          true, "spring_plate", 18.0, 44.0, 1.4, 14.0, 48.0,
          true, 1, 28.0, 55.0, 0.0, 1,
          1, 3,
          false, false, {0.0, 0.0, 0.0, 0.0, 0.0, 0.0},
          18.0, 180.0, 4800.0, 160.0, 6800.0,
      }, "studio_crunch_04_nashville_edge_ac10.wav"},
      {{
          "studio_crunch_05",
          "John Mayer Dumble Edge",
          "Glassy responsive Dumble ODS edge breakup with Warm Studio + Open Studio & Plate.",
          rt_amp::assets::AssetCategory::kCrunch,
          false, -68.0, 70.0, -76.0, 0, 0.0,
          false, "warm_crunch", 12.0, 62.0, 4, 1.0, 0.0, 0,
          true, "crunch_11", 44.0, 4.9, 5.6, 5.0, 5.0, 5.0,
          true, "greenback_warm", "ir_36_rt_mixready_crunch_warm_studio", "ir_39_rt_mixready_clean_open_studio", 38.0, 75.0, 12000.0, false,
          false, "vintage_tape", 18.0, 350.0, 22.0, 5, false,
          true, "studio_room", 20.0, 48.0, 1.6, 18.0, 50.0,
          true, 1, 24.0, 50.0, 0.0, 2,
          1, 1,
          false, false, {0.0, 0.0, 0.0, 0.0, 0.0, 0.0},
          18.0, 180.0, 4800.0, 160.0, 6800.0,
      }, "studio_crunch_05_john_mayer_dumble_edge.wav"},
      {{
          "studio_crunch_06",
          "British Indie Bad Cat",
          "Sparkling EL84 Bad Cat Mini Cat Ch1 pushed with Warm Crunch, Tape 1/8D echo and Plate sheen.",
          rt_amp::assets::AssetCategory::kCrunch,
          false, -66.0, 65.0, -76.0, 0, 0.0,
          true, "warm_crunch", 26.0, 64.0, 4, 1.8, 0.0, 2,
          true, "clean_08", 66.0, 4.8, 5.4, 5.1, 10.0, 5.1,
          true, "greenback_warm", "ir_35_rt_mixready_crunch_brit_g65_greenback", "ir_36_rt_mixready_crunch_warm_studio", 45.0, 80.0, 11000.0, false,
          true, "vintage_tape", 16.0, 360.0, 24.0, 4, true,
          true, "studio_room", 18.0, 46.0, 1.5, 16.0, 50.0,
          true, 1, 25.0, 55.0, 0.0, 1,
          1, 1,
          false, false, {0.0, 0.0, 0.0, 0.0, 0.0, 0.0},
          16.0, 180.0, 4800.0, 160.0, 6800.0,
      }, "studio_crunch_06_british_indie_bad_cat.wav"},
      {{
          "studio_crunch_07",
          "Classic Orange Rock",
          "Woody punchy Orange OD120 Ch2 rock crunch into Brit G65 Greenback + Warm Studio.",
          rt_amp::assets::AssetCategory::kCrunch,
          true, -60.0, 55.0, -80.0, 0, 0.0,
          false, "open_punch", 0.0, 68.0, 3, 1.5, 0.0, 2,
          true, "crunch_07", 30.0, 4.8, 5.4, 5.1, 10.0, 5.0,
          true, "greenback_warm", "ir_35_rt_mixready_crunch_brit_g65_greenback", "ir_36_rt_mixready_crunch_warm_studio", 45.0, 80.0, 11500.0, false,
          false, "vintage_tape", 18.0, 340.0, 22.0, 5, false,
          true, "studio_room", 16.0, 42.0, 1.3, 16.0, 52.0,
          false, 1, 20.0, 55.0, 0.0, 1,
          1, 0,
          false, false, {0.0, 0.0, 0.0, 0.0, 0.0, 0.0},
          16.0, 180.0, 4800.0, 150.0, 6600.0,
      }, "studio_crunch_07_classic_orange_rock.wav"},
      {{
          "studio_crunch_08",
          "90s Britpop Marshall 2204",
          "Open jangly Marshall 2204 Ch3 crunch into Brit G65 Greenback + G65 Vintage cabs.",
          rt_amp::assets::AssetCategory::kCrunch,
          true, -60.0, 55.0, -80.0, 0, 0.0,
          false, "classic_808", 0.0, 72.0, 2, 1.5, 0.0, 0,
          true, "crunch_05", 30.0, 4.8, 5.5, 5.0, 10.0, 5.1,
          true, "greenback_warm", "ir_35_rt_mixready_crunch_brit_g65_greenback", "ir_16_cab_volum_g65_vintage", 30.0, 80.0, 12000.0, false,
          false, "vintage_tape", 18.0, 340.0, 22.0, 5, false,
          true, "studio_room", 18.0, 46.0, 1.4, 16.0, 50.0,
          false, 1, 20.0, 55.0, 0.0, 1,
          1, 1,
          false, false, {0.0, 0.0, 0.0, 0.0, 0.0, 0.0},
          16.0, 180.0, 4800.0, 150.0, 6800.0,
      }, "studio_crunch_08_90s_britpop_marshall_2204.wav"},
      {{
          "studio_crunch_09",
          "Warm Blues Sebago Push",
          "Fat SRV-inspired Sebago Texas Flood Ch1 pushed with Open drive and Spring reverb.",
          rt_amp::assets::AssetCategory::kCrunch,
          false, -68.0, 70.0, -76.0, 0, 0.0,
          true, "open_punch", 24.0, 58.0, 4, 1.5, 0.0, 2,
          true, "clean_06", 62.0, 4.9, 5.4, 4.9, 5.0, 5.0,
          true, "greenback_warm", "ir_36_rt_mixready_crunch_warm_studio", "ir_15_cab_volum_g12_studio", 35.0, 75.0, 11500.0, false,
          false, "vintage_tape", 18.0, 340.0, 22.0, 4, false,
          true, "spring_plate", 20.0, 46.0, 1.5, 14.0, 46.0,
          true, 1, 20.0, 50.0, 0.0, 2,
          1, 3,
          false, false, {0.0, 0.0, 0.0, 0.0, 0.0, 0.0},
          16.0, 180.0, 4600.0, 160.0, 6600.0,
      }, "studio_crunch_09_warm_blues_sebago_push.wav"},
      {{
          "studio_crunch_10",
          "Arena Rock SLO Crunch",
          "Big mid-forward Soldano SLO100 Ch2 crunch into Brit G65 Greenback + Dark Royer V30.",
          rt_amp::assets::AssetCategory::kCrunch,
          true, -58.0, 52.0, -80.0, 0, 0.0,
          false, "classic_808", 0.0, 72.0, 2, 1.5, 0.0, 0,
          true, "crunch_01", 34.0, 4.9, 5.5, 5.0, 18.0, 5.1,
          true, "greenback_warm", "ir_35_rt_mixready_crunch_brit_g65_greenback", "ir_32_rt_mixready_metal_dark_royer_v30", 35.0, 85.0, 12000.0, false,
          false, "vintage_tape", 18.0, 350.0, 22.0, 5, false,
          true, "studio_room", 18.0, 46.0, 1.5, 18.0, 50.0,
          false, 1, 20.0, 55.0, 0.0, 1,
          1, 1,
          false, false, {0.0, 0.0, 0.0, 0.0, 0.0, 0.0},
          18.0, 180.0, 4800.0, 160.0, 6800.0,
      }, "studio_crunch_10_arena_rock_slo_crunch.wav"},

      // --- LEAD (10) ---
      {{
          "studio_lead_01",
          "80s Hair Metal SLO",
          "Soaring Soldano SLO100 Ch3 Liquid solo tone with Stereo 1/8D delay and Hall.",
          rt_amp::assets::AssetCategory::kLead,
          true, -58.0, 50.0, -85.0, 0, 0.0,
          true, "lead_push", 8.0, 72.0, 2, 2.0, 0.5, 0,
          true, "lead_01", 50.0, 4.8, 5.7, 4.8, 20.0, 5.2,
          true, "v30_smooth_lead", "ir_37_rt_mixready_lead_liquid_vocal", "ir_38_rt_mixready_lead_cutting_v30", 35.0, 90.0, 14500.0, false,
          true, "stereo_lead", 26.0, 420.0, 34.0, 4, true,
          true, "lush_hall", 24.0, 58.0, 2.2, 24.0, 42.0,
          false, 1, 30.0, 50.0, 0.0, 1,
          3, 2,
          false, false, {0.0, 0.0, 0.0, 0.0, 0.0, 0.0},
          16.0, 200.0, 5400.0, 180.0, 7200.0,
      }, "studio_lead_01_80s_hair_metal_slo.wav"},
      {{
          "studio_lead_02",
          "Silky Legato TriAmp",
          "Liquid H&K TriAmp Mk2 Ch6 sustain smoothed by Marshall Royer + Tape 1/4 delay.",
          rt_amp::assets::AssetCategory::kLead,
          true, -58.0, 50.0, -85.0, 0, 0.0,
          true, "lead_push", 10.0, 70.0, 2, 2.0, 0.5, 0,
          true, "lead_05", 50.0, 4.8, 5.8, 4.7, 18.0, 5.1,
          true, "v30_smooth_lead", "ir_37_rt_mixready_lead_liquid_vocal", "ir_12_cab_marshall_4x12_royer", 30.0, 90.0, 14000.0, false,
          true, "vintage_tape", 25.0, 380.0, 30.0, 5, true,
          true, "lush_hall", 22.0, 56.0, 2.1, 22.0, 44.0,
          false, 1, 30.0, 50.0, 0.0, 1,
          1, 2,
          false, false, {0.0, 0.0, 0.0, 0.0, 0.0, 0.0},
          18.0, 200.0, 4800.0, 180.0, 7000.0,
      }, "studio_lead_02_silky_legato_triamp.wav"},
      {{
          "studio_lead_03",
          "Modern Prog Shred Herbert",
          "Focused Diezel Herbert Ch3 Smooth with tight Digital 1/4 delay for fast picking runs.",
          rt_amp::assets::AssetCategory::kLead,
          true, -56.0, 45.0, -85.0, 0, 0.0,
          true, "djent_tight", 0.0, 78.0, 1, 1.5, 0.8, 0,
          true, "lead_03", 48.0, 4.8, 5.6, 4.9, 25.0, 5.2,
          true, "v30_smooth_lead", "ir_38_rt_mixready_lead_cutting_v30", "ir_37_rt_mixready_lead_liquid_vocal", 55.0, 95.0, 14500.0, false,
          true, "slap_tight", 20.0, 340.0, 24.0, 5, true,
          true, "studio_room", 18.0, 48.0, 1.6, 18.0, 48.0,
          false, 1, 30.0, 50.0, 0.0, 1,
          0, 1,
          false, false, {0.0, 0.0, 0.0, 0.0, 0.0, 0.0},
          8.0, 220.0, 5800.0, 180.0, 7200.0,
      }, "studio_lead_03_modern_prog_shred_herbert.wav"},
      {{
          "studio_lead_04",
          "Blues-Rock Singing Dumble",
          "Expressive Dumble ODS lead with Smooth drive, Analog 1/8D echo and Plate reverb.",
          rt_amp::assets::AssetCategory::kLead,
          true, -60.0, 55.0, -82.0, 0, 0.0,
          true, "warm_crunch", 26.0, 64.0, 4, 1.0, 0.0, 0,
          true, "crunch_11", 50.0, 4.9, 6.0, 4.9, 12.0, 5.0,
          true, "v30_smooth_lead", "ir_37_rt_mixready_lead_liquid_vocal", "ir_36_rt_mixready_crunch_warm_studio", 35.0, 85.0, 13000.0, false,
          true, "ambient_dotted", 24.0, 380.0, 28.0, 4, true,
          true, "studio_room", 22.0, 52.0, 1.8, 20.0, 48.0,
          true, 1, 25.0, 45.0, 0.0, 2,
          2, 1,
          false, false, {0.0, 0.0, 0.0, 0.0, 0.0, 0.0},
          18.0, 200.0, 4600.0, 180.0, 6800.0,
      }, "studio_lead_04_blues_rock_singing_dumble.wav"},
      {{
          "studio_lead_05",
          "Gilmour Soaring Wall",
          "Sebago Texas Flood Ch1 pushed by Smooth comp & singing OD into Tape 1/8D + Hall.",
          rt_amp::assets::AssetCategory::kLead,
          true, -60.0, 55.0, -82.0, 0, 0.0,
          true, "warm_crunch", 62.0, 58.0, 4, 1.0, 0.0, 0,
          true, "clean_06", 46.0, 5.0, 5.8, 4.8, 12.0, 5.0,
          true, "v30_smooth_lead", "ir_37_rt_mixready_lead_liquid_vocal", "ir_12_cab_marshall_4x12_royer", 35.0, 85.0, 12500.0, false,
          true, "vintage_tape", 30.0, 400.0, 38.0, 4, true,
          true, "lush_hall", 28.0, 64.0, 2.6, 26.0, 42.0,
          true, 1, 38.0, 60.0, 0.0, 1,
          1, 2,
          false, false, {0.0, 0.0, 0.0, 0.0, 0.0, 0.0},
          20.0, 180.0, 4600.0, 180.0, 7000.0,
      }, "studio_lead_05_gilmour_soaring_wall.wav"},
      {{
          "studio_lead_06",
          "Santana Smooth Neck",
          "Thick woody Brunetti XL 2 Ch3 singing sustain with dark Warm Studio cab & Plate.",
          rt_amp::assets::AssetCategory::kLead,
          true, -58.0, 52.0, -84.0, 0, 0.0,
          true, "warm_crunch", 12.0, 56.0, 4, 1.8, 0.0, 0,
          true, "lead_06", 48.0, 5.1, 6.2, 4.3, 15.0, 4.6,
          true, "v30_smooth_lead", "ir_37_rt_mixready_lead_liquid_vocal", "ir_36_rt_mixready_crunch_warm_studio", 40.0, 85.0, 10500.0, false,
          true, "ambient_dotted", 20.0, 360.0, 24.0, 5, false,
          true, "studio_room", 22.0, 50.0, 1.7, 18.0, 52.0,
          false, 1, 28.0, 45.0, 0.0, 2,
          2, 1,
          false, false, {0.0, 0.0, 0.0, 0.0, 0.0, 0.0},
          16.0, 180.0, 4200.0, 160.0, 6200.0,
      }, "studio_lead_06_santana_smooth_neck.wav"},
      {{
          "studio_lead_07",
          "Post-Rock Ambient Lead",
          "Lichtlaerm Prometheus Ch2 floating into wide Stereo 1/8D delay and Ambient wash.",
          rt_amp::assets::AssetCategory::kLead,
          true, -58.0, 52.0, -84.0, 0, 0.0,
          true, "open_punch", 8.0, 72.0, 2, 1.5, 0.5, 2,
          true, "dist_06", 48.0, 4.8, 5.6, 4.8, 20.0, 5.0,
          true, "v30_smooth_lead", "ir_37_rt_mixready_lead_liquid_vocal", "ir_38_rt_mixready_lead_cutting_v30", 40.0, 90.0, 13500.0, false,
          true, "stereo_lead", 30.0, 440.0, 40.0, 4, true,
          true, "lush_hall", 32.0, 74.0, 3.2, 26.0, 38.0,
          false, 1, 30.0, 50.0, 0.0, 1,
          3, 5,
          false, false, {0.0, 0.0, 0.0, 0.0, 0.0, 0.0},
          20.0, 200.0, 5000.0, 180.0, 7400.0,
      }, "studio_lead_07_post_rock_ambient_lead.wav"},
      {{
          "studio_lead_08",
          "Classic Rock Gary Moore",
          "Singing boosted Marshall JCM800 into Liquid Vocal + Brit G65 Greenback with Tape 1/4.",
          rt_amp::assets::AssetCategory::kLead,
          true, -58.0, 52.0, -84.0, 0, 0.0,
          true, "classic_808", 24.0, 66.0, 2, 3.2, 0.5, 0,
          true, "crunch_02", 48.0, 5.0, 5.9, 4.8, 15.0, 5.0,
          true, "v30_smooth_lead", "ir_37_rt_mixready_lead_liquid_vocal", "ir_35_rt_mixready_crunch_brit_g65_greenback", 30.0, 85.0, 12500.0, false,
          true, "vintage_tape", 24.0, 380.0, 28.0, 5, true,
          true, "lush_hall", 24.0, 56.0, 2.2, 22.0, 46.0,
          false, 1, 28.0, 50.0, 0.0, 1,
          1, 2,
          false, false, {0.0, 0.0, 0.0, 0.0, 0.0, 0.0},
          18.0, 180.0, 4800.0, 180.0, 6800.0,
      }, "studio_lead_08_classic_rock_gary_moore.wav"},
      {{
          "studio_lead_09",
          "Neo-Soul Fusion Lead",
          "Touch-sensitive THC Sunset Ch2 boutique lead with Analog 1/8D echo and Plate depth.",
          rt_amp::assets::AssetCategory::kLead,
          true, -62.0, 58.0, -80.0, 0, 0.0,
          true, "open_punch", 16.0, 62.0, 3, 1.5, 0.0, 2,
          true, "crunch_14", 42.0, 4.9, 5.8, 4.9, 10.0, 5.0,
          true, "v30_smooth_lead", "ir_37_rt_mixready_lead_liquid_vocal", "ir_36_rt_mixready_crunch_warm_studio", 45.0, 80.0, 13000.0, false,
          true, "ambient_dotted", 22.0, 380.0, 28.0, 4, true,
          true, "studio_room", 20.0, 50.0, 1.8, 20.0, 48.0,
          true, 1, 28.0, 55.0, 0.0, 2,
          2, 1,
          false, false, {0.0, 0.0, 0.0, 0.0, 0.0, 0.0},
          18.0, 200.0, 4800.0, 180.0, 7000.0,
      }, "studio_lead_09_neo_soul_fusion_lead.wav"},
      {{
          "studio_lead_10",
          "Arena Harmonic 5153",
          "Saturated EVH 5150 III Singing lead with Bite OD, Stereo 1/4 delay and Plate.",
          rt_amp::assets::AssetCategory::kLead,
          true, -58.0, 50.0, -85.0, 0, 0.0,
          true, "modern_bite", 6.0, 74.0, 1, 1.8, 0.5, 1,
          true, "lead_02", 48.0, 4.8, 5.8, 4.8, 22.0, 5.1,
          true, "v30_smooth_lead", "ir_37_rt_mixready_lead_liquid_vocal", "ir_09_cab_celestion_g12_vintage", 30.0, 90.0, 14000.0, false,
          true, "stereo_lead", 24.0, 400.0, 30.0, 5, true,
          true, "studio_room", 20.0, 52.0, 1.8, 20.0, 46.0,
          false, 1, 30.0, 50.0, 0.0, 1,
          3, 1,
          false, false, {0.0, 0.0, 0.0, 0.0, 0.0, 0.0},
          14.0, 200.0, 5400.0, 180.0, 7200.0,
      }, "studio_lead_10_arena_harmonic_5153.wav"},

      // --- CLEAN (10) ---
      {{
          "studio_clean_01",
          "Blackface Spring Deluxe",
          "Classic Fender Deluxe Clean with Smooth comp, Open Studio + G12 and dispersive Spring.",
          rt_amp::assets::AssetCategory::kClean,
          false, -74.0, 80.0, -75.0, 0, 0.0,
          false, "warm_crunch", 0.0, 55.0, 4, 0.0, 0.0, 0,
          true, "clean_02", 48.0, 5.0, 5.1, 5.2, 0.0, 5.1,
          true, "open_back_2x12", "ir_39_rt_mixready_clean_open_studio", "ir_15_cab_volum_g12_studio", 25.0, 70.0, 15500.0, false,
          false, "vintage_tape", 18.0, 340.0, 22.0, 4, false,
          true, "spring_plate", 28.0, 48.0, 1.7, 14.0, 44.0,
          true, 1, 42.0, 75.0, 0.5, 1,
          1, 3,
          false, false, {0.0, 0.0, 0.0, 0.0, 0.0, 0.0},
          16.0, 160.0, 5400.0, 150.0, 6800.0,
      }, "studio_clean_01_blackface_spring_deluxe.wav"},
      {{
          "studio_clean_02",
          "Angel Shimmer Cathedral",
          "High-headroom Diezel Herbert Ch1 with Stereo 1/8D delay and silky 4-grain Shimmer.",
          rt_amp::assets::AssetCategory::kClean,
          false, -74.0, 80.0, -75.0, 0, 0.0,
          false, "open_punch", 0.0, 55.0, 4, 0.0, 0.0, 2,
          true, "clean_04", 46.0, 5.0, 5.2, 5.2, 0.0, 5.2,
          true, "clean_wide", "ir_39_rt_mixready_clean_open_studio", "ir_36_rt_mixready_crunch_warm_studio", 30.0, 70.0, 15500.0, false,
          true, "stereo_lead", 26.0, 430.0, 38.0, 4, true,
          true, "shimmer_space", 34.0, 76.0, 3.4, 28.0, 32.0,
          true, 1, 44.0, 75.0, 0.5, 2,
          3, 4,
          false, false, {0.0, 0.0, 0.0, 0.0, 0.0, 0.0},
          18.0, 200.0, 5600.0, 180.0, 8500.0,
      }, "studio_clean_02_angel_shimmer_cathedral.wav"},
      {{
          "studio_clean_03",
          "80s Lush JC-120 Chorus",
          "Sparkling Roland JC-120 with modulated 45ms stereo Analog chorus delay and Plate.",
          rt_amp::assets::AssetCategory::kClean,
          false, -74.0, 80.0, -75.0, 0, 0.0,
          false, "open_punch", 0.0, 55.0, 4, 0.0, 0.0, 2,
          true, "clean_01", 58.0, 5.1, 5.3, 4.9, 0.0, 5.0,
          true, "clean_wide", "ir_39_rt_mixready_clean_open_studio", "ir_18_cab_t3k_studio_a", 25.0, 85.0, 13500.0, false,
          true, "ambient_dotted", 24.0, 45.0, 12.0, 0, true,
          true, "studio_room", 24.0, 54.0, 2.0, 20.0, 46.0,
          true, 1, 45.0, 75.0, 0.0, 1,
          2, 1,
          true, true, {-1.5, 1.5, 1.0, -0.8, -1.2, -1.5},
          42.0, 180.0, 6200.0, 160.0, 8000.0,
      }, "studio_clean_03_80s_lush_jc120_chorus.wav"},
      {{
          "studio_clean_04",
          "Neo-Soul Warm Boutique",
          "Rich rounded THC Sunset Ch1 clean with Smooth comp, Warm Studio cab and lush Plate.",
          rt_amp::assets::AssetCategory::kClean,
          false, -74.0, 80.0, -75.0, 0, 0.0,
          false, "warm_crunch", 0.0, 55.0, 4, 0.0, 0.0, 0,
          true, "clean_03", 46.0, 5.1, 5.4, 4.7, 0.0, 4.8,
          true, "open_back_2x12", "ir_39_rt_mixready_clean_open_studio", "ir_36_rt_mixready_crunch_warm_studio", 45.0, 70.0, 13000.0, false,
          false, "vintage_tape", 18.0, 350.0, 22.0, 4, false,
          true, "studio_room", 22.0, 48.0, 1.7, 18.0, 50.0,
          true, 1, 46.0, 78.0, 0.5, 2,
          1, 1,
          false, false, {0.0, 0.0, 0.0, 0.0, 0.0, 0.0},
          18.0, 160.0, 5200.0, 150.0, 7200.0,
      }, "studio_clean_04_neo_soul_warm_boutique.wav"},
      {{
          "studio_clean_05",
          "Warm Hollowbody Jazz",
          "Woody rolled-off Riffsmith Clean neck tone into Warm Studio + G12 and cozy Room.",
          rt_amp::assets::AssetCategory::kClean,
          false, -74.0, 80.0, -75.0, 0, 0.0,
          false, "warm_crunch", 0.0, 55.0, 4, 0.0, 0.0, 0,
          true, "clean_09", 44.0, 5.2, 5.6, 4.2, 0.0, 4.3,
          true, "open_back_2x12", "ir_36_rt_mixready_crunch_warm_studio", "ir_15_cab_volum_g12_studio", 40.0, 65.0, 10500.0, false,
          false, "ambient_dotted", 16.0, 350.0, 20.0, 5, false,
          true, "studio_room", 20.0, 44.0, 1.4, 16.0, 60.0,
          true, 1, 32.0, 65.0, 0.5, 2,
          2, 0,
          false, false, {0.0, 0.0, 0.0, 0.0, 0.0, 0.0},
          14.0, 160.0, 4200.0, 140.0, 5500.0,
      }, "studio_clean_05_warm_hollowbody_jazz.wav"},
      {{
          "studio_clean_06",
          "Worship Ambient Swells",
          "Bell-like Soldano SLO100 Ch1 floating into Tape 1/8D echo and wide Ambient cloud.",
          rt_amp::assets::AssetCategory::kClean,
          false, -74.0, 80.0, -75.0, 0, 0.0,
          false, "open_punch", 0.0, 55.0, 4, 0.0, 0.0, 2,
          true, "clean_05", 50.0, 5.0, 5.2, 5.3, 0.0, 5.2,
          true, "clean_wide", "ir_39_rt_mixready_clean_open_studio", "ir_37_rt_mixready_lead_liquid_vocal", 25.0, 70.0, 15000.0, false,
          true, "vintage_tape", 30.0, 420.0, 42.0, 4, true,
          true, "lush_hall", 36.0, 78.0, 3.6, 28.0, 36.0,
          true, 1, 48.0, 80.0, 0.5, 2,
          1, 5,
          false, false, {0.0, 0.0, 0.0, 0.0, 0.0, 0.0},
          20.0, 180.0, 5000.0, 160.0, 8000.0,
      }, "studio_clean_06_worship_ambient_swells.wav"},
      {{
          "studio_clean_07",
          "Nashville Country Twang",
          "Snappy Sebago Texas Flood Ch1 with FET Punch comp, Tape Slapback 115ms and Spring.",
          rt_amp::assets::AssetCategory::kClean,
          false, -74.0, 80.0, -75.0, 0, 0.0,
          false, "open_punch", 0.0, 55.0, 4, 0.0, 0.0, 2,
          true, "clean_06", 48.0, 4.7, 5.3, 5.4, 8.0, 5.3,
          true, "open_back_2x12", "ir_39_rt_mixready_clean_open_studio", "ir_16_cab_volum_g65_vintage", 30.0, 80.0, 15500.0, false,
          true, "vintage_tape", 20.0, 115.0, 10.0, 0, false,
          true, "spring_plate", 18.0, 44.0, 1.4, 14.0, 46.0,
          true, 2, 38.0, 68.0, 0.0, 1,
          1, 3,
          false, false, {0.0, 0.0, 0.0, 0.0, 0.0, 0.0},
          12.0, 180.0, 5200.0, 150.0, 6800.0,
      }, "studio_clean_07_nashville_country_twang.wav"},
      {{
          "studio_clean_08",
          "Chic Studio Funk",
          "Percussive H&K TriAmp Mk2 Ch1 with Studio VCA comp, fast attack and Tight Room.",
          rt_amp::assets::AssetCategory::kClean,
          false, -74.0, 80.0, -75.0, 0, 0.0,
          false, "open_punch", 0.0, 55.0, 4, 0.0, 0.0, 2,
          true, "clean_07", 46.0, 4.6, 5.4, 5.4, 12.0, 5.4,
          true, "clean_wide", "ir_39_rt_mixready_clean_open_studio", "ir_36_rt_mixready_crunch_warm_studio", 25.0, 90.0, 16000.0, false,
          false, "slap_tight", 14.0, 280.0, 14.0, 2, false,
          true, "tight_room", 14.0, 34.0, 1.0, 10.0, 48.0,
          true, 3, 48.0, 78.0, 0.5, 0,
          0, 0,
          false, false, {0.0, 0.0, 0.0, 0.0, 0.0, 0.0},
          8.0, 180.0, 6000.0, 150.0, 7800.0,
      }, "studio_clean_08_chic_studio_funk.wav"},
      {{
          "studio_clean_09",
          "Post-Rock Sparkling Clean",
          "Shimmering Bad Cat Mini Cat Ch1 arpeggios with Stereo 1/8D delay and spacious Hall.",
          rt_amp::assets::AssetCategory::kClean,
          false, -74.0, 80.0, -75.0, 0, 0.0,
          false, "open_punch", 0.0, 55.0, 4, 0.0, 0.0, 2,
          true, "clean_08", 44.0, 4.9, 5.2, 5.3, 0.0, 5.3,
          true, "clean_wide", "ir_39_rt_mixready_clean_open_studio", "ir_15_cab_volum_g12_studio", 30.0, 75.0, 15500.0, false,
          true, "stereo_lead", 26.0, 420.0, 36.0, 4, true,
          true, "lush_hall", 30.0, 64.0, 2.8, 24.0, 40.0,
          true, 1, 40.0, 70.0, 0.5, 1,
          3, 2,
          false, false, {0.0, 0.0, 0.0, 0.0, 0.0, 0.0},
          18.0, 180.0, 5800.0, 160.0, 8200.0,
      }, "studio_clean_09_post_rock_sparkling_clean.wav"},
      {{
          "studio_clean_10",
          "Surf Drip Blackface",
          "Drippy Fender Deluxe Clean into deep resonant dispersive Spring reverb tank.",
          rt_amp::assets::AssetCategory::kClean,
          false, -74.0, 80.0, -75.0, 0, 0.0,
          false, "warm_crunch", 0.0, 55.0, 4, 0.0, 0.0, 0,
          true, "clean_02", 52.0, 4.8, 5.0, 5.4, 0.0, 5.3,
          true, "open_back_2x12", "ir_39_rt_mixready_clean_open_studio", "ir_16_cab_volum_g65_vintage", 30.0, 75.0, 15500.0, false,
          false, "vintage_tape", 16.0, 320.0, 18.0, 4, false,
          true, "spring_plate", 38.0, 58.0, 2.2, 14.0, 34.0,
          true, 1, 35.0, 70.0, 0.5, 1,
          1, 3,
          false, false, {0.0, 0.0, 0.0, 0.0, 0.0, 0.0},
          14.0, 160.0, 5400.0, 160.0, 6800.0,
      }, "studio_clean_10_surf_drip_blackface.wav"},
  }};
  return kStudio;
}

const std::array<CuratedSpec, 20>& dist_crunch_v2_specs() {
  static const std::array<CuratedSpec, 20> kDistCrunchV2 = {{
      // --- 10 NEW CRUNCH (truly open, dynamic, low-to-medium breakup) ---
      {{
          "studio_crunch_v2_01",
          "Edge of Breakup Deluxe",
          "Dynamic Fender Deluxe Clean nudged with Minotaur Klon NAM into Open + Warm Studio & Spring.",
          rt_amp::assets::AssetCategory::kCrunch,
          false, -68.0, 70.0, -76.0, 0, 0.0,
          true, "nam_klon", 14.0, 52.0, 4, 1.5, 0.0, 3,
          true, "clean_02", 58.0, 4.8, 5.3, 5.0, 5.0, 5.1,
          true, "greenback_warm", "ir_39_rt_mixready_clean_open_studio", "ir_36_rt_mixready_crunch_warm_studio", 45.0, 75.0, 11500.0, false,
          false, "vintage_tape", 16.0, 340.0, 20.0, 4, false,
          true, "spring_plate", 18.0, 44.0, 1.4, 14.0, 44.0,
          true, 1, 20.0, 50.0, 0.0, 2,
          1, 3,
          false, false, {0.0, 0.0, 0.0, 0.0, 0.0, 0.0},
          18.0, 180.0, 5000.0, 150.0, 6800.0,
      }, "v3_crunch_01_edge_of_breakup_deluxe.wav"},
      {{
          "studio_crunch_v2_02",
          "Glass Blues SLO Ch1 Push",
          "Glassy Soldano SLO100 Ch1 pushed by Halcyon TS NAM into Warm + Open Studio cabs.",
          rt_amp::assets::AssetCategory::kCrunch,
          false, -68.0, 70.0, -76.0, 0, 0.0,
          true, "nam_halcyon", 18.0, 54.0, 3, 1.8, 0.0, 4,
          true, "clean_05", 64.0, 4.9, 5.4, 5.0, 5.0, 5.0,
          true, "greenback_warm", "ir_36_rt_mixready_crunch_warm_studio", "ir_39_rt_mixready_clean_open_studio", 42.0, 75.0, 11500.0, false,
          false, "vintage_tape", 16.0, 340.0, 20.0, 4, false,
          true, "studio_room", 18.0, 44.0, 1.4, 16.0, 50.0,
          true, 1, 22.0, 50.0, 0.0, 2,
          1, 0,
          false, false, {0.0, 0.0, 0.0, 0.0, 0.0, 0.0},
          18.0, 180.0, 5000.0, 150.0, 6800.0,
      }, "v3_crunch_02_glass_blues_slo_ch1_push.wav"},
      {{
          "studio_crunch_v2_03",
          "Indie Jangle Bad Cat Edge",
          "Sparkling EL84 Bad Cat Mini Cat Ch1 pushed by PettyJohn Mash NAM for open indie chime.",
          rt_amp::assets::AssetCategory::kCrunch,
          false, -68.0, 68.0, -76.0, 0, 0.0,
          true, "nam_mash", 14.0, 52.0, 3, 1.2, 0.0, 5,
          true, "clean_08", 60.0, 4.8, 5.3, 5.1, 8.0, 5.1,
          true, "greenback_warm", "ir_36_rt_mixready_crunch_warm_studio", "ir_39_rt_mixready_clean_open_studio", 48.0, 80.0, 11000.0, false,
          false, "vintage_tape", 16.0, 340.0, 20.0, 4, false,
          true, "studio_room", 20.0, 46.0, 1.5, 16.0, 50.0,
          true, 1, 24.0, 55.0, 0.0, 1,
          1, 1,
          false, false, {0.0, 0.0, 0.0, 0.0, 0.0, 0.0},
          18.0, 180.0, 5000.0, 160.0, 6800.0,
      }, "v3_crunch_03_indie_jangle_bad_cat_edge.wav"},
      {{
          "studio_crunch_v2_04",
          "Boutique Studio THC Push",
          "Responsive THC Sunset Ch1 clean pushed by RevivalDrive NAM into organic boutique breakup.",
          rt_amp::assets::AssetCategory::kCrunch,
          false, -68.0, 70.0, -76.0, 0, 0.0,
          true, "nam_revival", 22.0, 50.0, 4, 1.5, 0.0, 6,
          true, "clean_03", 62.0, 4.9, 5.4, 5.0, 6.0, 5.0,
          true, "greenback_warm", "ir_36_rt_mixready_crunch_warm_studio", "ir_35_rt_mixready_crunch_brit_g65_greenback", 38.0, 75.0, 11500.0, false,
          false, "vintage_tape", 16.0, 340.0, 20.0, 4, false,
          true, "studio_room", 16.0, 42.0, 1.3, 16.0, 52.0,
          true, 1, 22.0, 50.0, 0.0, 2,
          1, 0,
          false, false, {0.0, 0.0, 0.0, 0.0, 0.0, 0.0},
          18.0, 180.0, 5000.0, 150.0, 6800.0,
      }, "v3_crunch_04_boutique_studio_thc_push.wav"},
      {{
          "studio_crunch_v2_05",
          "Sparkling TriAmp Tweed",
          "Punchy H&K TriAmp Ch1 clean pushed into G12 Studio + Open Studio & Spring.",
          rt_amp::assets::AssetCategory::kCrunch,
          false, -68.0, 70.0, -76.0, 0, 0.0,
          true, "open_punch", 18.0, 60.0, 4, 1.5, 0.0, 2,
          true, "clean_07", 64.0, 4.8, 5.3, 5.0, 6.0, 5.1,
          true, "greenback_warm", "ir_39_rt_mixready_clean_open_studio", "ir_15_cab_volum_g12_studio", 45.0, 75.0, 11500.0, false,
          false, "vintage_tape", 16.0, 340.0, 20.0, 4, false,
          true, "spring_plate", 18.0, 44.0, 1.4, 14.0, 46.0,
          true, 1, 24.0, 52.0, 0.0, 1,
          1, 3,
          false, false, {0.0, 0.0, 0.0, 0.0, 0.0, 0.0},
          18.0, 180.0, 5000.0, 150.0, 6800.0,
      }, "v3_crunch_05_sparkling_triamp_tweed.wav"},
      {{
          "studio_crunch_v2_06",
          "Vintage Plexi Low Gain",
          "Unboosted low-gain Marshall JMP 2203 Ch2 breathing openly with zero pedal fuzz.",
          rt_amp::assets::AssetCategory::kCrunch,
          false, -64.0, 65.0, -76.0, 0, 0.0,
          false, "open_punch", 0.0, 70.0, 2, 0.0, 0.0, 2,
          true, "crunch_03", 16.0, 4.9, 5.5, 5.0, 8.0, 5.0,
          true, "greenback_warm", "ir_35_rt_mixready_crunch_brit_g65_greenback", "ir_36_rt_mixready_crunch_warm_studio", 48.0, 80.0, 11000.0, false,
          false, "vintage_tape", 16.0, 340.0, 20.0, 5, false,
          true, "studio_room", 15.0, 40.0, 1.2, 15.0, 54.0,
          false, 1, 20.0, 50.0, 0.0, 1,
          1, 0,
          false, false, {0.0, 0.0, 0.0, 0.0, 0.0, 0.0},
          18.0, 180.0, 5000.0, 150.0, 6600.0,
      }, "v3_crunch_06_vintage_plexi_low_gain.wav"},
      {{
          "studio_crunch_v2_07",
          "Smooth Dumble Mid Breakup",
          "Warm vocal Dumble ODS at low gain with light Smooth comp & studio Plate.",
          rt_amp::assets::AssetCategory::kCrunch,
          false, -68.0, 70.0, -76.0, 0, 0.0,
          false, "warm_crunch", 0.0, 64.0, 4, 0.0, 0.0, 0,
          true, "crunch_11", 24.0, 4.9, 5.5, 5.0, 5.0, 5.0,
          true, "greenback_warm", "ir_36_rt_mixready_crunch_warm_studio", "ir_39_rt_mixready_clean_open_studio", 45.0, 75.0, 11000.0, false,
          false, "vintage_tape", 16.0, 340.0, 20.0, 4, false,
          true, "studio_room", 20.0, 48.0, 1.5, 18.0, 50.0,
          true, 1, 20.0, 48.0, 0.0, 2,
          1, 1,
          false, false, {0.0, 0.0, 0.0, 0.0, 0.0, 0.0},
          18.0, 180.0, 5000.0, 150.0, 6800.0,
      }, "v3_crunch_07_smooth_dumble_mid_breakup.wav"},
      {{
          "studio_crunch_v2_08",
          "British JVM Clean-Crunch",
          "Crisp unboosted Marshall JVM 210H Ch3 clean-crunch into Greenback & G65 Vintage.",
          rt_amp::assets::AssetCategory::kCrunch,
          false, -64.0, 65.0, -76.0, 0, 0.0,
          false, "open_punch", 0.0, 70.0, 2, 0.0, 0.0, 2,
          true, "crunch_06", 20.0, 4.9, 5.4, 5.0, 8.0, 5.0,
          true, "greenback_warm", "ir_35_rt_mixready_crunch_brit_g65_greenback", "ir_16_cab_volum_g65_vintage", 40.0, 80.0, 11500.0, false,
          false, "vintage_tape", 16.0, 340.0, 20.0, 5, false,
          true, "studio_room", 16.0, 42.0, 1.3, 16.0, 52.0,
          false, 1, 20.0, 50.0, 0.0, 1,
          1, 0,
          false, false, {0.0, 0.0, 0.0, 0.0, 0.0, 0.0},
          18.0, 180.0, 5000.0, 150.0, 6600.0,
      }, "v3_crunch_08_british_jvm_clean_crunch.wav"},
      {{
          "studio_crunch_v2_09",
          "Orange ORS Vintage Grit",
          "Mild low-gain Orange ORS100 Ch2 woody crunch into Warm Studio + Greenback.",
          rt_amp::assets::AssetCategory::kCrunch,
          false, -64.0, 65.0, -76.0, 0, 0.0,
          false, "open_punch", 0.0, 68.0, 3, 0.0, 0.0, 2,
          true, "crunch_09", 18.0, 4.9, 5.4, 5.0, 8.0, 5.0,
          true, "greenback_warm", "ir_36_rt_mixready_crunch_warm_studio", "ir_35_rt_mixready_crunch_brit_g65_greenback", 45.0, 80.0, 11000.0, false,
          false, "vintage_tape", 16.0, 340.0, 20.0, 5, false,
          true, "studio_room", 16.0, 42.0, 1.3, 16.0, 52.0,
          false, 1, 20.0, 50.0, 0.0, 1,
          1, 0,
          false, false, {0.0, 0.0, 0.0, 0.0, 0.0, 0.0},
          18.0, 180.0, 5000.0, 150.0, 6600.0,
      }, "v3_crunch_09_orange_ors_vintage_grit.wav"},
      {{
          "studio_crunch_v2_10",
          "Boutique THC Mild Crunch",
          "Open low-gain THC Sunset Ch2 studio crunch without compression or pedal slam.",
          rt_amp::assets::AssetCategory::kCrunch,
          false, -64.0, 65.0, -76.0, 0, 0.0,
          false, "open_punch", 0.0, 68.0, 2, 0.0, 0.0, 2,
          true, "crunch_14", 18.0, 4.9, 5.4, 5.0, 6.0, 5.0,
          true, "greenback_warm", "ir_36_rt_mixready_crunch_warm_studio", "ir_35_rt_mixready_crunch_brit_g65_greenback", 38.0, 75.0, 11500.0, false,
          false, "vintage_tape", 16.0, 340.0, 20.0, 5, false,
          true, "studio_room", 16.0, 42.0, 1.3, 16.0, 52.0,
          false, 1, 20.0, 50.0, 0.0, 1,
          1, 0,
          false, false, {0.0, 0.0, 0.0, 0.0, 0.0, 0.0},
          18.0, 180.0, 5000.0, 150.0, 6600.0,
      }, "v3_crunch_10_boutique_thc_mild_crunch.wav"},

      // --- 10 NEW DISTORTION (natural amp response, open top end) ---
      {{
          "studio_dist_v2_01",
          "5153 Natural Amp Wall",
          "Pure EVH 5150 III saturation with zero boost pedal into Massive Wall + Mesa 57.",
          rt_amp::assets::AssetCategory::kDist,
          true, -57.0, 36.0, -85.0, 1, 0.0,
          false, "open_punch", 0.0, 76.0, 2, 0.0, 0.0, 2,
          true, "dist_02", 52.0, 4.9, 5.4, 4.9, 26.0, 5.0,
          true, "djent_dual", "ir_34_rt_mixready_metal_massive_wall", "ir_31_rt_mixready_metal_modern_mesa_57", 40.0, 85.0, 11500.0, false,
          false, "vintage_tape", 20.0, 350.0, 24.0, 5, true,
          false, "studio_room", 15.0, 44.0, 1.4, 18.0, 50.0,
          false, 1, 35.0, 60.0, 0.0, 1,
          1, 0,
          false, false, {0.0, 0.0, 0.0, 0.0, 0.0, 0.0},
          18.0, 200.0, 4800.0, 180.0, 6600.0,
      }, "v3_dist_01_5153_natural_amp_wall.wav"},
      {{
          "studio_dist_v2_02",
          "Diezel Herbert Ch4 Brutal",
          "Massive Diezel Herbert Ch4 pushed by Halcyon TS NAM into Mesa 57 + Dark Royer V30.",
          rt_amp::assets::AssetCategory::kDist,
          true, -57.0, 35.0, -85.0, 1, 0.0,
          true, "nam_halcyon", 4.0, 56.0, 1, 2.2, 0.0, 4,
          true, "dist_04", 46.0, 4.7, 5.4, 4.8, 30.0, 4.9,
          true, "v30_punch", "ir_31_rt_mixready_metal_modern_mesa_57", "ir_32_rt_mixready_metal_dark_royer_v30", 42.0, 90.0, 10500.0, false,
          false, "vintage_tape", 20.0, 350.0, 24.0, 5, true,
          false, "studio_room", 15.0, 44.0, 1.4, 18.0, 50.0,
          false, 1, 35.0, 60.0, 0.0, 1,
          1, 0,
          false, false, {0.0, 0.0, 0.0, 0.0, 0.0, 0.0},
          18.0, 200.0, 4800.0, 180.0, 6600.0,
      }, "v3_dist_02_diezel_herbert_ch4_brutal.wav"},
      {{
          "studio_dist_v2_03",
          "Prometheus Ch2 Modern Rock",
          "Natural Lichtlaerm Prometheus Ch2 heavy rock grind into V30/DV77 + Dark Royer V30.",
          rt_amp::assets::AssetCategory::kDist,
          true, -58.0, 38.0, -85.0, 1, 0.0,
          false, "open_punch", 0.0, 76.0, 2, 0.0, 0.0, 2,
          true, "dist_06", 50.0, 5.0, 5.5, 4.9, 22.0, 4.9,
          true, "v30_punch", "ir_30_rt_mixready_metal_tight_v30_dv77", "ir_32_rt_mixready_metal_dark_royer_v30", 45.0, 85.0, 10500.0, false,
          false, "vintage_tape", 20.0, 350.0, 24.0, 5, true,
          false, "studio_room", 15.0, 44.0, 1.4, 18.0, 50.0,
          false, 1, 35.0, 60.0, 0.0, 1,
          1, 0,
          false, false, {0.0, 0.0, 0.0, 0.0, 0.0, 0.0},
          18.0, 200.0, 4800.0, 180.0, 6600.0,
      }, "v3_dist_03_prometheus_ch2_modern_rock.wav"},
      {{
          "studio_dist_v2_04",
          "Ampete Ch4 Heavy Rock",
          "Unboosted harmonically rich Ampete One Ch4 into Mesa 57 + Massive Wall.",
          rt_amp::assets::AssetCategory::kDist,
          true, -58.0, 38.0, -85.0, 1, 0.0,
          false, "open_punch", 0.0, 76.0, 2, 0.0, 0.0, 2,
          true, "dist_08", 50.0, 4.9, 5.5, 4.9, 20.0, 5.0,
          true, "djent_dual", "ir_31_rt_mixready_metal_modern_mesa_57", "ir_34_rt_mixready_metal_massive_wall", 45.0, 85.0, 11000.0, false,
          false, "vintage_tape", 20.0, 350.0, 24.0, 5, true,
          false, "studio_room", 15.0, 44.0, 1.4, 18.0, 50.0,
          false, 1, 35.0, 60.0, 0.0, 1,
          1, 0,
          false, false, {0.0, 0.0, 0.0, 0.0, 0.0, 0.0},
          18.0, 200.0, 4800.0, 180.0, 6600.0,
      }, "v3_dist_04_ampete_ch4_heavy_rock.wav"},
      {{
          "studio_dist_v2_05",
          "TriAmp Ch6 Liquid Metal",
          "Harmonic H&K TriAmp Mk2 Ch6 pushed by PettyJohn Mash NAM into Massive Wall + Dark Royer V30.",
          rt_amp::assets::AssetCategory::kDist,
          true, -57.0, 35.0, -85.0, 1, 0.0,
          true, "nam_mash", 4.0, 54.0, 1, 1.8, 0.0, 5,
          true, "dist_11", 44.0, 4.8, 5.4, 4.8, 28.0, 4.7,
          true, "djent_dual", "ir_34_rt_mixready_metal_massive_wall", "ir_32_rt_mixready_metal_dark_royer_v30", 40.0, 90.0, 8800.0, false,
          false, "vintage_tape", 20.0, 350.0, 24.0, 5, true,
          false, "studio_room", 15.0, 44.0, 1.4, 18.0, 50.0,
          false, 1, 35.0, 60.0, 0.0, 1,
          1, 0,
          false, false, {0.0, 0.0, 0.0, 0.0, 0.0, 0.0},
          18.0, 200.0, 4800.0, 180.0, 6600.0,
      }, "v3_dist_05_triamp_ch6_liquid_metal.wav"},
      {{
          "studio_dist_v2_06",
          "Marshall 2204 Ch6 Hard Rock",
          "Hot-rodded Marshall 2204 Ch6 pushed with RevivalDrive NAM into V30/DV77 + Greenback.",
          rt_amp::assets::AssetCategory::kDist,
          true, -58.0, 38.0, -85.0, 1, 0.0,
          true, "nam_revival", 10.0, 52.0, 3, 1.5, 0.0, 6,
          true, "dist_15", 42.0, 5.0, 5.6, 4.8, 18.0, 4.9,
          true, "v30_punch", "ir_30_rt_mixready_metal_tight_v30_dv77", "ir_35_rt_mixready_crunch_brit_g65_greenback", 48.0, 85.0, 10000.0, false,
          false, "vintage_tape", 20.0, 350.0, 24.0, 5, true,
          false, "studio_room", 15.0, 44.0, 1.4, 18.0, 50.0,
          false, 1, 35.0, 60.0, 0.0, 1,
          1, 0,
          false, false, {0.0, 0.0, 0.0, 0.0, 0.0, 0.0},
          18.0, 200.0, 4800.0, 180.0, 6600.0,
      }, "v3_dist_06_marshall_2204_ch6_hard_rock.wav"},
      {{
          "studio_dist_v2_07",
          "SLO100 Raw Arena Rock",
          "Pure unboosted Soldano SLO100 Ch3 roar into Massive Wall + Brit G65 Greenback.",
          rt_amp::assets::AssetCategory::kDist,
          true, -58.0, 38.0, -85.0, 1, 0.0,
          false, "open_punch", 0.0, 76.0, 2, 0.0, 0.0, 2,
          true, "dist_01", 50.0, 5.0, 5.5, 4.8, 18.0, 5.0,
          true, "v30_punch", "ir_34_rt_mixready_metal_massive_wall", "ir_35_rt_mixready_crunch_brit_g65_greenback", 42.0, 80.0, 11000.0, false,
          false, "vintage_tape", 20.0, 350.0, 24.0, 5, true,
          false, "studio_room", 15.0, 44.0, 1.4, 18.0, 50.0,
          false, 1, 35.0, 60.0, 0.0, 1,
          1, 0,
          false, false, {0.0, 0.0, 0.0, 0.0, 0.0, 0.0},
          18.0, 200.0, 4800.0, 180.0, 6600.0,
      }, "v3_dist_07_slo100_raw_arena_rock.wav"},
      {{
          "studio_dist_v2_08",
          "THC Ch5 Modern Punch",
          "Boutique THC Sunset Ch5 pushed by Minotaur Klon NAM into Mesa 57 + Dark Royer.",
          rt_amp::assets::AssetCategory::kDist,
          true, -57.0, 36.0, -85.0, 1, 0.0,
          true, "nam_klon", 8.0, 54.0, 2, 2.0, 0.0, 3,
          true, "dist_16", 46.0, 4.9, 5.5, 4.8, 24.0, 4.9,
          true, "v30_punch", "ir_31_rt_mixready_metal_modern_mesa_57", "ir_32_rt_mixready_metal_dark_royer_v30", 45.0, 85.0, 10500.0, false,
          false, "vintage_tape", 20.0, 350.0, 24.0, 5, true,
          false, "studio_room", 15.0, 44.0, 1.4, 18.0, 50.0,
          false, 1, 35.0, 60.0, 0.0, 1,
          1, 0,
          false, false, {0.0, 0.0, 0.0, 0.0, 0.0, 0.0},
          18.0, 200.0, 4800.0, 180.0, 6600.0,
      }, "v3_dist_08_thc_ch5_modern_punch.wav"},
      {{
          "studio_dist_v2_09",
          "Orange OD120 Heavy Fuzz-Rock",
          "Thick cranked Orange OD120 Ch3 wool into Massive Wall + Dark Royer V30.",
          rt_amp::assets::AssetCategory::kDist,
          true, -58.0, 38.0, -84.0, 0, 0.0,
          false, "open_punch", 0.0, 74.0, 3, 0.0, 0.0, 2,
          true, "crunch_08", 58.0, 4.9, 5.5, 4.9, 16.0, 5.0,
          true, "djent_dual", "ir_34_rt_mixready_metal_massive_wall", "ir_32_rt_mixready_metal_dark_royer_v30", 42.0, 80.0, 11000.0, false,
          false, "vintage_tape", 20.0, 350.0, 24.0, 5, true,
          false, "studio_room", 15.0, 44.0, 1.4, 18.0, 50.0,
          false, 1, 35.0, 60.0, 0.0, 1,
          1, 0,
          false, false, {0.0, 0.0, 0.0, 0.0, 0.0, 0.0},
          18.0, 200.0, 4800.0, 180.0, 6600.0,
      }, "v3_dist_09_orange_od120_heavy_fuzz_rock.wav"},
      {{
          "studio_dist_v2_10",
          "Brunetti Raw Modern Metal",
          "Natural unboosted Brunetti XL 2 Ch3 metal wall into V30/DV77 + Dark Royer V30.",
          rt_amp::assets::AssetCategory::kDist,
          true, -57.0, 35.0, -85.0, 1, 0.0,
          false, "open_punch", 0.0, 76.0, 2, 0.0, 0.0, 2,
          true, "dist_10", 56.0, 5.0, 5.2, 4.8, 24.0, 4.8,
          true, "v30_punch", "ir_30_rt_mixready_metal_tight_v30_dv77", "ir_32_rt_mixready_metal_dark_royer_v30", 42.0, 85.0, 8600.0, false,
          false, "vintage_tape", 20.0, 350.0, 24.0, 5, true,
          false, "studio_room", 15.0, 44.0, 1.4, 18.0, 50.0,
          false, 1, 35.0, 60.0, 0.0, 1,
          1, 0,
          false, false, {0.0, 0.0, 0.0, 0.0, 0.0, 0.0},
          18.0, 200.0, 4800.0, 180.0, 6600.0,
      }, "v3_dist_10_brunetti_raw_modern_metal.wav"},
  }};
  return kDistCrunchV2;
}

const std::array<CuratedSpec, 20>& curated_specs() {
  static const std::array<CuratedSpec, 20> kCurated = {{
      // --- DISTORTION (5) ---
      {{
          "cur_dist_fryette_djent",
          "Fryette Tight Djent",
          "Dry razor-sharp Deliverance 120 Ch4 tightened with Djent Boost into DV77 + Djent Cut.",
          rt_amp::assets::AssetCategory::kDist,
          true, -56.0, 32.0, -85.0, 1, 0.0,
          true, "djent_tight", 0.0, 84.0, 0, 5.5, 1.5, 0,
          true, "dist_07", 54.0, 4.6, 5.6, 5.4, 42.0, 5.3,
          true, "djent_dual", "ir_33_rt_mixready_metal_djent_cut", "ir_20_cab_jester_dv77_tight_bright", 35.0, 90.0, 16500.0, false,
          false, "vintage_tape", 22.0, 360.0, 25.0, 5, true,
          false, "studio_room", 16.0, 46.0, 1.5, 18.0, 50.0,
          false, 1, 35.0, 60.0, 1.0, 1,
          1, 1,
          true, true, {-1.5, -1.0, 0.5, 1.5, 0.8, -1.0},
          20.0, 200.0, 4600.0, 180.0, 6800.0,
      }, "curated_dist_fryette_djent.wav"},
      {{
          "cur_dist_prometheus_prog",
          "Prometheus Modern Prog",
          "Lichtlaerm Prometheus Ch3 with Modern Bite boost into V30/DV77 + Mesa 57.",
          rt_amp::assets::AssetCategory::kDist,
          true, -55.0, 35.0, -85.0, 1, 0.0,
          true, "modern_bite", 6.0, 82.0, 1, 5.0, 1.5, 1,
          true, "dist_05", 50.0, 4.8, 5.4, 5.1, 35.0, 5.2,
          true, "v30_punch", "ir_30_rt_mixready_metal_tight_v30_dv77", "ir_31_rt_mixready_metal_modern_mesa_57", 45.0, 85.0, 17000.0, false,
          false, "stereo_lead", 20.0, 340.0, 26.0, 4, true,
          false, "studio_room", 17.0, 48.0, 1.6, 18.0, 48.0,
          false, 1, 35.0, 60.0, 1.0, 1,
          3, 1,
          false, false, {0.0, 0.0, 0.0, 0.0, 0.0, 0.0},
          18.0, 220.0, 5000.0, 180.0, 6800.0,
      }, nullptr},
      {{
          "cur_dist_ampete_alt",
          "Ampete Massive 90s Alt",
          "Thick harmonically rich Ampete One Ch4 into Massive Wall + Royer ribbon.",
          rt_amp::assets::AssetCategory::kDist,
          true, -58.0, 38.0, -85.0, 1, 0.0,
          true, "open_punch", 10.0, 74.0, 2, 4.5, 1.0, 2,
          true, "dist_08", 52.0, 5.1, 5.5, 5.0, 22.0, 5.1,
          true, "djent_dual", "ir_34_rt_mixready_metal_massive_wall", "ir_12_cab_marshall_4x12_royer", 30.0, 80.0, 15500.0, false,
          false, "vintage_tape", 22.0, 360.0, 26.0, 5, true,
          false, "lush_hall", 18.0, 50.0, 1.8, 20.0, 48.0,
          false, 1, 35.0, 60.0, 1.0, 1,
          1, 2,
          false, false, {0.0, 0.0, 0.0, 0.0, 0.0, 0.0},
          20.0, 200.0, 4600.0, 170.0, 6600.0,
      }, nullptr},
      {{
          "cur_dist_brunetti_scoop",
          "Brunetti Recto Scoop",
          "Brunetti XL 2 Ch3 driven by Classic 808 into Mesa 57 + Dark Royer V30.",
          rt_amp::assets::AssetCategory::kDist,
          true, -57.0, 35.0, -85.0, 1, 0.0,
          true, "classic_808", 5.0, 80.0, 1, 5.0, 0.5, 0,
          true, "dist_10", 54.0, 5.2, 4.6, 5.3, 30.0, 5.3,
          true, "v30_punch", "ir_31_rt_mixready_metal_modern_mesa_57", "ir_32_rt_mixready_metal_dark_royer_v30", 35.0, 85.0, 16500.0, false,
          false, "vintage_tape", 21.0, 360.0, 24.0, 5, true,
          false, "studio_room", 17.0, 46.0, 1.5, 18.0, 50.0,
          false, 1, 35.0, 60.0, 1.0, 1,
          1, 1,
          false, false, {0.0, 0.0, 0.0, 0.0, 0.0, 0.0},
          20.0, 200.0, 4800.0, 180.0, 6800.0,
      }, nullptr},
      {{
          "cur_dist_jmp_thrash",
          "JMP 2203 Hot-Rod Thrash",
          "Raw modded Marshall JMP 2203 snarling mids into Rockdriver + Royer 4x12.",
          rt_amp::assets::AssetCategory::kDist,
          true, -56.0, 36.0, -85.0, 1, 0.0,
          true, "classic_808", 18.0, 78.0, 2, 5.5, 1.0, 1,
          true, "dist_14", 56.0, 5.0, 6.0, 5.2, 25.0, 5.3,
          true, "v30_punch", "ir_24_cab_jester_heavy_rockdriver_bright", "ir_12_cab_marshall_4x12_royer", 35.0, 85.0, 15000.0, false,
          false, "vintage_tape", 22.0, 360.0, 24.0, 5, true,
          false, "studio_room", 16.0, 46.0, 1.5, 18.0, 50.0,
          false, 1, 35.0, 60.0, 1.0, 1,
          1, 1,
          false, false, {0.0, 0.0, 0.0, 0.0, 0.0, 0.0},
          20.0, 200.0, 4600.0, 180.0, 6600.0,
      }, "curated_dist_jmp_thrash.wav"},

      // --- CRUNCH (5) ---
      {{
          "cur_crunch_dumble_texas",
          "Dumble Texas Push",
          "Touch-sensitive Dumble ODS into Warm Studio + Studio A cabs with Plate reverb.",
          rt_amp::assets::AssetCategory::kCrunch,
          true, -58.0, 60.0, -78.0, 0, 0.0,
          false, "warm_crunch", 25.0, 65.0, 4, 2.5, 0.0, 0,
          true, "crunch_11", 54.0, 5.0, 5.8, 5.2, 10.0, 5.2,
          true, "greenback_warm", "ir_36_rt_mixready_crunch_warm_studio", "ir_18_cab_t3k_studio_a", 32.0, 75.0, 14500.0, false,
          false, "vintage_tape", 22.0, 360.0, 24.0, 5, true,
          true, "studio_room", 20.0, 46.0, 1.5, 18.0, 50.0,
          true, 1, 24.0, 55.0, 0.8, 2,
          1, 1,
          false, false, {0.0, 0.0, 0.0, 0.0, 0.0, 0.0},
          22.0, 180.0, 4800.0, 160.0, 6800.0,
      }, "curated_crunch_dumble_texas.wav"},
      {{
          "cur_crunch_orange_stoner",
          "Orange Brit Stoner Grit",
          "Woody fuzz-edged Orange OD120 Ch3 pushed with Open Punch into Greenback cabs.",
          rt_amp::assets::AssetCategory::kCrunch,
          true, -54.0, 55.0, -80.0, 0, 0.0,
          true, "open_punch", 28.0, 64.0, 4, 3.0, 0.5, 2,
          true, "crunch_08", 52.0, 5.1, 5.4, 5.2, 10.0, 5.1,
          true, "greenback_warm", "ir_35_rt_mixready_crunch_brit_g65_greenback", "ir_28_cab_emerald_greenback_e606_a", 35.0, 75.0, 14500.0, false,
          false, "vintage_tape", 22.0, 360.0, 24.0, 5, true,
          true, "studio_room", 18.0, 42.0, 1.3, 16.0, 52.0,
          false, 1, 25.0, 60.0, 0.5, 1,
          1, 0,
          false, false, {0.0, 0.0, 0.0, 0.0, 0.0, 0.0},
          22.0, 180.0, 4800.0, 150.0, 6600.0,
      }, nullptr},
      {{
          "cur_crunch_deluxe_tweed",
          "Deluxe Tweed Edge",
          "Airy Fender Deluxe edge-of-breakup with Snappy comp, Spring reverb and Tape 1/8D.",
          rt_amp::assets::AssetCategory::kCrunch,
          false, -68.0, 75.0, -75.0, 0, 0.0,
          false, "warm_crunch", 30.0, 62.0, 4, 2.5, 0.0, 0,
          true, "crunch_12", 55.0, 4.8, 5.3, 5.5, 5.0, 5.4,
          true, "open_back_2x12", "ir_15_cab_volum_g12_studio", "ir_39_rt_mixready_clean_open_studio", 40.0, 70.0, 15000.0, false,
          true, "vintage_tape", 16.0, 340.0, 22.0, 4, false,
          true, "spring_plate", 24.0, 48.0, 1.6, 14.0, 46.0,
          true, 2, 22.0, 55.0, 1.0, 1,
          1, 3,
          false, false, {0.0, 0.0, 0.0, 0.0, 0.0, 0.0},
          22.0, 180.0, 4500.0, 160.0, 7200.0,
      }, "curated_crunch_deluxe_tweed.wav"},
      {{
          "cur_crunch_slo100_rock",
          "SLO100 Ch2 Hard Rock",
          "Punchy 80s arena rock crunch on Soldano SLO100 Ch2 into G65 Greenback + V30.",
          rt_amp::assets::AssetCategory::kCrunch,
          true, -54.0, 50.0, -82.0, 0, 0.0,
          true, "classic_808", 18.0, 72.0, 2, 4.0, 0.5, 0,
          true, "crunch_01", 56.0, 4.9, 5.6, 5.4, 22.0, 5.3,
          true, "greenback_warm", "ir_35_rt_mixready_crunch_brit_g65_greenback", "ir_22_cab_jester_classic_v30_mid", 40.0, 80.0, 15500.0, false,
          false, "vintage_tape", 20.0, 360.0, 24.0, 5, true,
          true, "studio_room", 18.0, 48.0, 1.5, 18.0, 50.0,
          false, 1, 25.0, 60.0, 0.5, 1,
          1, 1,
          false, false, {0.0, 0.0, 0.0, 0.0, 0.0, 0.0},
          20.0, 180.0, 4800.0, 160.0, 6800.0,
      }, nullptr},
      {{
          "cur_crunch_badcat_chime",
          "Bad Cat Indie Chime",
          "Glassy EL84 Class-A crunch with Smooth comp, Analog 1/8D echo and Plate sheen.",
          rt_amp::assets::AssetCategory::kCrunch,
          false, -68.0, 70.0, -76.0, 0, 0.0,
          true, "warm_crunch", 16.0, 64.0, 4, 1.5, 0.0, 2,
          true, "crunch_13", 58.0, 4.7, 5.4, 5.6, 12.0, 5.5,
          true, "greenback_warm", "ir_16_cab_volum_g65_vintage", "ir_26_cab_emerald_greenback_sm57_a", 35.0, 75.0, 16000.0, false,
          true, "ambient_dotted", 18.0, 380.0, 28.0, 4, true,
          true, "studio_room", 22.0, 50.0, 1.6, 18.0, 48.0,
          true, 1, 32.0, 65.0, 0.5, 1,
          2, 1,
          false, false, {0.0, 0.0, 0.0, 0.0, 0.0, 0.0},
          28.0, 180.0, 5000.0, 160.0, 7200.0,
      }, nullptr},

      // --- LEAD (5) ---
      {{
          "cur_lead_ampete_singing",
          "Ampete Singing Solo",
          "Expressive vocal Ampete One Ch3 lead with Stereo Lead delay and Plate depth.",
          rt_amp::assets::AssetCategory::kLead,
          true, -58.0, 50.0, -85.0, 0, 0.0,
          true, "lead_push", 18.0, 72.0, 2, 4.5, 1.0, 1,
          true, "lead_04", 52.0, 4.8, 6.1, 5.2, 25.0, 5.2,
          true, "v30_smooth_lead", "ir_37_rt_mixready_lead_liquid_vocal", "ir_38_rt_mixready_lead_cutting_v30", 40.0, 90.0, 15500.0, false,
          true, "stereo_lead", 26.0, 420.0, 32.0, 5, true,
          true, "studio_room", 22.0, 54.0, 1.8, 20.0, 48.0,
          false, 1, 30.0, 50.0, 0.5, 1,
          3, 1,
          false, false, {0.0, 0.0, 0.0, 0.0, 0.0, 0.0},
          20.0, 200.0, 5200.0, 180.0, 7000.0,
      }, "curated_lead_ampete_singing.wav"},
      {{
          "cur_lead_brunetti_velvet",
          "Brunetti Velvet Liquid",
          "Silky legato Brunetti XL 2 Ch3 sustain with Tape 1/8D echo and Lush Hall.",
          rt_amp::assets::AssetCategory::kLead,
          true, -58.0, 50.0, -85.0, 0, 0.0,
          true, "lead_push", 15.0, 68.0, 3, 4.5, 0.5, 0,
          true, "lead_06", 52.0, 4.7, 6.0, 5.1, 20.0, 5.1,
          true, "v30_smooth_lead", "ir_37_rt_mixready_lead_liquid_vocal", "ir_12_cab_marshall_4x12_royer", 30.0, 90.0, 14500.0, false,
          true, "vintage_tape", 28.0, 360.0, 34.0, 4, true,
          true, "lush_hall", 24.0, 58.0, 2.1, 22.0, 45.0,
          true, 1, 30.0, 45.0, 0.5, 1,
          1, 2,
          false, false, {0.0, 0.0, 0.0, 0.0, 0.0, 0.0},
          24.0, 220.0, 4600.0, 180.0, 6800.0,
      }, nullptr},
      {{
          "cur_lead_jvm_shred",
          "JVM Harmonic Shred",
          "Focused Marshall JVM 210H Ch6 cutting lead with Digital 1/4 delay for fast runs.",
          rt_amp::assets::AssetCategory::kLead,
          true, -56.0, 45.0, -85.0, 0, 0.0,
          true, "modern_bite", 12.0, 78.0, 1, 4.8, 1.0, 1,
          true, "dist_13", 50.0, 4.7, 5.9, 5.2, 35.0, 5.2,
          true, "v30_smooth_lead", "ir_38_rt_mixready_lead_cutting_v30", "ir_09_cab_celestion_g12_vintage", 35.0, 95.0, 15500.0, false,
          true, "stereo_lead", 24.0, 400.0, 30.0, 5, true,
          true, "studio_room", 20.0, 52.0, 1.7, 18.0, 48.0,
          false, 1, 30.0, 50.0, 0.5, 1,
          0, 1,
          false, false, {0.0, 0.0, 0.0, 0.0, 0.0, 0.0},
          12.0, 240.0, 5800.0, 180.0, 7000.0,
      }, nullptr},
      {{
          "cur_lead_dumble_fusion",
          "Dumble Pushed Fusion",
          "Creamy fusion sustain built on Dumble ODS + Warm Crunch + Analog 1/8D echo.",
          rt_amp::assets::AssetCategory::kLead,
          true, -58.0, 55.0, -82.0, 0, 0.0,
          true, "warm_crunch", 32.0, 68.0, 4, 4.2, 0.5, 0,
          true, "crunch_11", 58.0, 4.8, 6.2, 5.2, 15.0, 5.2,
          true, "v30_smooth_lead", "ir_37_rt_mixready_lead_liquid_vocal", "ir_18_cab_t3k_studio_a", 35.0, 80.0, 14500.0, false,
          true, "ambient_dotted", 25.0, 380.0, 30.0, 4, true,
          true, "studio_room", 22.0, 54.0, 1.9, 20.0, 48.0,
          true, 1, 26.0, 45.0, 0.5, 2,
          2, 1,
          false, false, {0.0, 0.0, 0.0, 0.0, 0.0, 0.0},
          26.0, 200.0, 4800.0, 180.0, 6800.0,
      }, nullptr},
      {{
          "cur_lead_5153_ambient",
          "5153 Ambient Solo",
          "Stadium EVH 5150 III Singing lead drenched in Stereo 1/8D delay and Ambient cloud.",
          rt_amp::assets::AssetCategory::kLead,
          true, -56.0, 50.0, -85.0, 0, 0.0,
          true, "open_punch", 14.0, 72.0, 2, 4.5, 0.5, 2,
          true, "lead_02", 54.0, 4.7, 5.8, 5.0, 28.0, 5.0,
          true, "v30_smooth_lead", "ir_38_rt_mixready_lead_cutting_v30", "ir_37_rt_mixready_lead_liquid_vocal", 50.0, 90.0, 15000.0, false,
          true, "stereo_lead", 30.0, 420.0, 38.0, 4, true,
          true, "lush_hall", 28.0, 68.0, 2.8, 26.0, 40.0,
          false, 1, 30.0, 50.0, 0.5, 1,
          3, 5,
          false, false, {0.0, 0.0, 0.0, 0.0, 0.0, 0.0},
          26.0, 220.0, 5000.0, 180.0, 7200.0,
      }, nullptr},

      // --- CLEAN (5) ---
      {{
          "cur_clean_texas_flood",
          "Texas Flood Clean",
          "Bold Strat clean on Sebago Texas Flood Ch1 with Smooth comp and lush Spring reverb.",
          rt_amp::assets::AssetCategory::kClean,
          false, -72.0, 80.0, -75.0, 0, 0.0,
          false, "open_punch", 0.0, 55.0, 4, 0.0, 0.0, 2,
          true, "clean_06", 48.0, 5.1, 5.3, 5.3, 0.0, 5.3,
          true, "clean_wide", "ir_39_rt_mixready_clean_open_studio", "ir_18_cab_t3k_studio_a", 30.0, 65.0, 17500.0, false,
          false, "ambient_dotted", 20.0, 380.0, 26.0, 4, true,
          true, "spring_plate", 25.0, 50.0, 1.7, 16.0, 44.0,
          true, 1, 36.0, 65.0, 0.8, 1,
          2, 3,
          false, false, {0.0, 0.0, 0.0, 0.0, 0.0, 0.0},
          24.0, 180.0, 5400.0, 140.0, 7800.0,
      }, nullptr},
      {{
          "cur_clean_funk_snappy",
          "Snappy Funk Strat",
          "Percussive Fender Deluxe studio funk tone with tight Snappy comp and crisp Room.",
          rt_amp::assets::AssetCategory::kClean,
          false, -72.0, 80.0, -75.0, 0, 0.0,
          false, "warm_crunch", 0.0, 55.0, 4, 0.0, 0.0, 0,
          true, "clean_02", 44.0, 4.6, 5.5, 5.8, 15.0, 5.6,
          true, "open_back_2x12", "ir_39_rt_mixready_clean_open_studio", "ir_15_cab_volum_g12_studio", 28.0, 85.0, 18000.0, false,
          false, "slap_tight", 16.0, 280.0, 16.0, 2, false,
          true, "tight_room", 15.0, 36.0, 1.1, 10.0, 48.0,
          true, 2, 55.0, 80.0, 1.0, 0,
          0, 0,
          false, false, {0.0, 0.0, 0.0, 0.0, 0.0, 0.0},
          10.0, 180.0, 6000.0, 140.0, 8000.0,
      }, "curated_clean_funk_snappy.wav"},
      {{
          "cur_clean_slo_ballad",
          "SLO100 Glassy Ballad",
          "Wide LA clean built on Soldano SLO100 Ch1 with modulated Analog 1/8D + Hall.",
          rt_amp::assets::AssetCategory::kClean,
          false, -72.0, 80.0, -75.0, 0, 0.0,
          false, "open_punch", 0.0, 55.0, 4, 0.0, 0.0, 2,
          true, "clean_05", 48.0, 5.0, 5.1, 5.5, 0.0, 5.5,
          true, "clean_wide", "ir_39_rt_mixready_clean_open_studio", "ir_18_cab_t3k_studio_a", 30.0, 65.0, 18000.0, false,
          true, "ambient_dotted", 24.0, 420.0, 34.0, 4, true,
          true, "lush_hall", 26.0, 60.0, 2.2, 24.0, 42.0,
          true, 1, 40.0, 68.0, 1.0, 1,
          2, 2,
          false, false, {0.0, 0.0, 0.0, 0.0, 0.0, 0.0},
          35.0, 180.0, 5200.0, 150.0, 8200.0,
      }, nullptr},
      {{
          "cur_clean_herbert_shimmer",
          "Herbert Shimmer Clouds",
          "High-headroom Diezel Herbert Ch1 floating into Stereo 1/8D delay and Shimmer sky.",
          rt_amp::assets::AssetCategory::kClean,
          false, -72.0, 80.0, -75.0, 0, 0.0,
          false, "open_punch", 0.0, 55.0, 4, 0.0, 0.0, 2,
          true, "clean_04", 46.0, 5.0, 5.2, 5.4, 0.0, 5.6,
          true, "clean_wide", "ir_39_rt_mixready_clean_open_studio", "ir_19_cab_t3k_studio_b", 35.0, 65.0, 18500.0, false,
          true, "stereo_lead", 30.0, 440.0, 42.0, 4, true,
          true, "shimmer_space", 34.0, 74.0, 2.9, 28.0, 36.0,
          true, 1, 44.0, 72.0, 1.0, 2,
          3, 4,
          false, false, {0.0, 0.0, 0.0, 0.0, 0.0, 0.0},
          32.0, 200.0, 5800.0, 200.0, 9500.0,
      }, "curated_clean_herbert_shimmer.wav"},
      {{
          "cur_clean_riffsmith_jazz",
          "Riffsmith Jazz Warmth",
          "Mellow woody Riffsmith Clean into G12 + Warm Studio cabs with dark cozy Room.",
          rt_amp::assets::AssetCategory::kClean,
          false, -72.0, 80.0, -75.0, 0, 0.0,
          false, "warm_crunch", 0.0, 55.0, 4, 0.0, 0.0, 0,
          true, "clean_09", 46.0, 5.2, 5.6, 4.4, 0.0, 4.5,
          true, "open_back_2x12", "ir_15_cab_volum_g12_studio", "ir_36_rt_mixready_crunch_warm_studio", 35.0, 65.0, 12500.0, false,
          false, "ambient_dotted", 18.0, 360.0, 22.0, 5, false,
          true, "studio_room", 20.0, 44.0, 1.4, 16.0, 58.0,
          true, 1, 34.0, 62.0, 0.8, 2,
          2, 0,
          false, false, {0.0, 0.0, 0.0, 0.0, 0.0, 0.0},
          18.0, 160.0, 4200.0, 140.0, 5800.0,
      }, nullptr},
  }};
  return kCurated;
}

nlohmann::json master_preset_to_v4_json(const rt_amp::assets::MasterPreset& p,
                                         const char* tag,
                                         const char* subtitle,
                                         const char* folder = "Curated") {
  const int amp_idx = std::max(0, rt_amp::assets::find_factory_amp_by_id(p.amp_id));
  const int cab_a_idx = std::max(0, rt_amp::assets::find_factory_ir_by_id(p.cab_a_ir_id));
  const int cab_b_idx = std::max(0, rt_amp::assets::find_factory_ir_by_id(p.cab_b_ir_id));

  std::array<double, rt_amp::kParamCount> vals{};
  for (size_t i = 0; i < rt_amp::kParamCount; ++i) {
    vals[i] = rt_amp::kParamDescs[i].default_val;
  }
  auto set_v = [&](clap_id id, double v) {
    const int idx = rt_amp::find_param_index(id);
    if (idx >= 0) vals[static_cast<size_t>(idx)] = rt_amp::clamp_param_value(rt_amp::kParamDescs[static_cast<size_t>(idx)], v);
  };

  set_v(rt_amp::kParamBypass, 0.0);
  set_v(rt_amp::kParamInputGainDb, 0.0);
  set_v(rt_amp::kParamOutGainDb, p.out_gain_db);
  set_v(rt_amp::kParamGateEnable, p.gate_enable ? 1.0 : 0.0);
  set_v(rt_amp::kParamGateThresholdDb, p.gate_threshold_db);
  set_v(rt_amp::kParamGateReleaseMs, p.gate_release_ms);
  set_v(rt_amp::kParamGateRangeDb, p.gate_range_db);
  set_v(rt_amp::kParamGateResponse, static_cast<double>(p.gate_response));

  set_v(rt_amp::kParamCompEnable, p.comp_enable ? 1.0 : 0.0);
  set_v(rt_amp::kParamCompModel, static_cast<double>(p.comp_model));
  set_v(rt_amp::kParamCompAmount, p.comp_amount);
  set_v(rt_amp::kParamCompMix, p.comp_mix);
  set_v(rt_amp::kParamCompLevelDb, p.comp_level_db);
  set_v(rt_amp::kParamCompAttack, static_cast<double>(p.comp_attack));

  set_v(rt_amp::kParamDriveEnable, p.drive_enable ? 1.0 : 0.0);
  set_v(rt_amp::kParamDriveAmount, p.drive_amount);
  set_v(rt_amp::kParamDriveTone, p.drive_tone);
  set_v(rt_amp::kParamDriveAttack, static_cast<double>(p.drive_attack));
  set_v(rt_amp::kParamDriveLevelDb, p.drive_level_db);
  set_v(rt_amp::kParamDriveBrightDb, p.drive_bright_db);
  set_v(rt_amp::kParamDriveMode, static_cast<double>(p.drive_mode));

  set_v(rt_amp::kParamAmpEnable, p.amp_enable ? 1.0 : 0.0);
  set_v(rt_amp::kParamAmpModel, static_cast<double>(amp_idx));
  set_v(rt_amp::kParamAmpGain, p.amp_gain);
  set_v(rt_amp::kParamAmpBass, p.amp_bass);
  set_v(rt_amp::kParamAmpMid, p.amp_mid);
  set_v(rt_amp::kParamAmpTreble, p.amp_treble);
  set_v(rt_amp::kParamAmpTight, p.amp_tight);
  set_v(rt_amp::kParamAmpPresence, p.amp_presence);

  set_v(rt_amp::kParamCabEnable, p.cab_enable ? 1.0 : 0.0);
  set_v(rt_amp::kParamCabAIr, static_cast<double>(cab_a_idx));
  set_v(rt_amp::kParamCabBIr, static_cast<double>(cab_b_idx));
  set_v(rt_amp::kParamCabBlend, p.cab_blend);
  set_v(rt_amp::kParamCabLowCutHz, p.cab_low_cut_hz);
  set_v(rt_amp::kParamCabHiCutHz, p.cab_hi_cut_hz);
  set_v(rt_amp::kParamCabRoom, p.cab_room_pct);
  set_v(rt_amp::kParamCabPhaseB, p.cab_phase_b ? 1.0 : 0.0);
  set_v(rt_amp::kParamCabAlign, 1.0);

  set_v(rt_amp::kParamEqEnable, p.eq_enable ? 1.0 : 0.0);
  set_v(rt_amp::kParamEqPostFx, p.eq_post_fx ? 1.0 : 0.0);
  set_v(rt_amp::kParamEqChugMode, p.eq_chug_pct);
  for (size_t b = 0; b < 6; ++b) {
    set_v(rt_amp::kParamEqBand0 + static_cast<clap_id>(b), p.eq_bands[b]);
  }

  set_v(rt_amp::kParamDelayEnable, p.delay_enable ? 1.0 : 0.0);
  set_v(rt_amp::kParamDelayMix, p.delay_mix);
  set_v(rt_amp::kParamDelayTimeMs, p.delay_time_ms);
  set_v(rt_amp::kParamDelayFeedback, p.delay_feedback);
  set_v(rt_amp::kParamDelaySync, static_cast<double>(p.delay_sync));
  set_v(rt_amp::kParamDelayPingPong, p.delay_ping_pong ? 1.0 : 0.0);
  set_v(rt_amp::kParamDelayMode, static_cast<double>(p.delay_mode));
  set_v(rt_amp::kParamDelayMod, p.delay_mod);
  set_v(rt_amp::kParamDelayLowCutHz, p.delay_low_cut_hz);
  set_v(rt_amp::kParamDelayHiCutHz, p.delay_hi_cut_hz);

  set_v(rt_amp::kParamReverbEnable, p.reverb_enable ? 1.0 : 0.0);
  set_v(rt_amp::kParamReverbMix, p.reverb_mix);
  set_v(rt_amp::kParamReverbSize, p.reverb_size);
  set_v(rt_amp::kParamReverbDecaySec, p.reverb_decay_s);
  set_v(rt_amp::kParamReverbPreDelayMs, p.reverb_pre_delay_ms);
  set_v(rt_amp::kParamReverbDamp, p.reverb_damp);
  set_v(rt_amp::kParamReverbMode, static_cast<double>(p.reverb_mode));
  set_v(rt_amp::kParamReverbLowCutHz, p.reverb_low_cut_hz);
  set_v(rt_amp::kParamReverbHiCutHz, p.reverb_hi_cut_hz);

  nlohmann::json params_obj = nlohmann::json::object();
  for (size_t i = 0; i < rt_amp::kParamCount; ++i) {
    params_obj[rt_amp::kParamDescs[i].json_key] = vals[i];
  }

  return nlohmann::json{
      {"version", 4},
      {"amp_model_id", p.amp_id},
      {"cab_a_ir_id", p.cab_a_ir_id},
      {"cab_b_ir_id", p.cab_b_ir_id},
      {"drive_preset_id", p.drive_preset_id},
      {"cab_preset_id", p.cab_preset_id},
      {"delay_preset_id", p.delay_preset_id},
      {"reverb_preset_id", p.reverb_preset_id},
      {"comp_nam_path", ""},
      {"drive_nam_path", ""},
      {"nam_model_path", ""},
      {"cab_a_ir_path", ""},
      {"cab_b_ir_path", ""},
      {"reverb_ir_path", ""},
      {"lock_input", false},
      {"lock_gate", false},
      {"lock_output", false},
      {"preset_meta", {{"name", p.name}, {"folder", folder}, {"tag", tag}, {"subtitle", subtitle}}},
      {"params", std::move(params_obj)},
  };
}

}  // namespace

int main(int argc, char** argv) {
  bool mode_calibrate = false;
  bool mode_verify = false;
  bool mode_curate = false;
  bool mode_studio = false;
  bool mode_dist_crunch_v2 = false;
  std::filesystem::path di_dir = "/Volumes/OTIS/Claude Outputs/Reapertips/RT Amp/calibrate_di";

  for (int i = 1; i < argc; ++i) {
    if (std::strcmp(argv[i], "--calibrate") == 0) {
      mode_calibrate = true;
    } else if (std::strcmp(argv[i], "--verify") == 0) {
      mode_verify = true;
    } else if (std::strcmp(argv[i], "--curate-presets") == 0) {
      mode_curate = true;
    } else if (std::strcmp(argv[i], "--studio-pack") == 0) {
      mode_studio = true;
    } else if (std::strcmp(argv[i], "--dist-crunch-v2") == 0) {
      mode_dist_crunch_v2 = true;
    } else if (std::strcmp(argv[i], "--di-dir") == 0 && i + 1 < argc) {
      di_dir = argv[++i];
    }
  }
  if (!mode_calibrate && !mode_verify && !mode_curate && !mode_studio && !mode_dist_crunch_v2) {
    mode_verify = true;
  }

  std::array<std::vector<float>, 4> di_stems;
  struct StemSpec {
    const char* file;
    double start_s;
    rt_amp::assets::AssetCategory cat;
  };
  const StemSpec specs[4] = {
      {"di_dist.wav", 27.5, rt_amp::assets::AssetCategory::kDist},
      {"di_crunch.wav", 8.7, rt_amp::assets::AssetCategory::kCrunch},
      {"di_lead.wav", 6.0, rt_amp::assets::AssetCategory::kLead},
      {"di_clean.wav", 7.0, rt_amp::assets::AssetCategory::kClean},
  };

  bool using_real_di = true;
  for (size_t c = 0; c < 4; ++c) {
    if (!load_wav_mono_48k_window(di_dir / specs[c].file, specs[c].start_s, 6.0, di_stems[c])) {
      using_real_di = false;
      di_stems[c] = make_synth_di(specs[c].cat);
    }
    normalize_di_lufs(di_stems[c], kStandardDiLufs);
  }
  std::printf("DI source: %s (normalized to %.1f LUFS)\n",
              using_real_di ? di_dir.string().c_str() : "synthetic fallback", kStandardDiLufs);

  rt_amp::dsp::DspChain chain;
  chain.prepare(kSampleRate, 256);
  chain.set_host_bpm(120.0);

  if (mode_calibrate) {
    std::printf("\n=== 45 Factory Amps LUFS & Delta -> -16.0 LUFS ===\n");
    for (size_t i = 0; i < rt_amp::assets::factory_amp_count(); ++i) {
      const auto& a = rt_amp::assets::factory_amp(i);
      const size_t cat_idx = static_cast<size_t>(a.category);
      const auto& di = di_stems[cat_idx];

      // Configure representative chain per category
      const size_t rep_preset_idx = cat_idx * 4u;
      const bool ok_cfg = configure_preset(chain, rt_amp::assets::kMasterPresets[rep_preset_idx]);
      const bool ok_load = ok_cfg && chain.load_nam_embedded(i);
      chain.commit_pending_assets();
      chain.snap_targets();
      chain.reset();
      if (!ok_load) {
        std::fprintf(stderr, "ERROR: failed to load factory amp %s\n", a.id);
        return 1;
      }

      std::vector<float> out_l(di.size(), 0.0f), out_r(di.size(), 0.0f);
      chain.process(di.data(), di.data(), out_l.data(), out_r.data(),
                    static_cast<uint32_t>(di.size()));
      const double lufs = compute_integrated_lufs(out_l, out_r);
      const double tp = compute_true_peak_dbtp(out_l, out_r);
      const double delta = kTargetPresetLufs - lufs;
      const double suggested_trim = std::clamp(a.output_trim_db + delta, -18.0, 22.0);
      std::printf("  \"%s\": %.4f,  // ok=%d cur=%.2f LUFS TP=%.2f dBTP (old=%.4f)\n",
                  a.id, suggested_trim, ok_load ? 1 : 0, lufs, tp, a.output_trim_db);
    }
  }

  if (mode_curate) {
    const std::filesystem::path aud_dir =
        "/Volumes/OTIS/Claude Outputs/Reapertips/RT Amp/preset_auditions";
    std::filesystem::create_directories(aud_dir);
    const char* home_env = std::getenv("HOME");
    if (!home_env) {
      std::fprintf(stderr, "HOME env not set\n");
      return 1;
    }
    const std::filesystem::path curated_dir =
        std::filesystem::path(home_env) / "Library/Audio/Presets/Reapertips/RT Amp/Curated";
    std::filesystem::create_directories(curated_dir);

    // 1. Export Rhythm 1 Dry vs Rhythm 1 Delay+Reverb ON audition pair to verify FX curve fix
    {
      auto r_dry = rt_amp::assets::kMasterPresets[0];
      const auto& di = di_stems[0];
      std::vector<float> out_l(di.size(), 0.0f), out_r(di.size(), 0.0f);
      configure_preset(chain, r_dry);
      chain.process(di.data(), di.data(), out_l.data(), out_r.data(), static_cast<uint32_t>(di.size()));
      write_wav_stereo_24bit(aud_dir / "01_dist_rhythm1_dry.wav", out_l, out_r);
      const double dry_lufs = compute_integrated_lufs(out_l, out_r);

      auto r_fx = r_dry;
      r_fx.delay_enable = true;
      r_fx.delay_mix = 25.0;
      r_fx.reverb_enable = true;
      r_fx.reverb_mix = 25.0;
      configure_preset(chain, r_fx);
      chain.process(di.data(), di.data(), out_l.data(), out_r.data(), static_cast<uint32_t>(di.size()));
      write_wav_stereo_24bit(aud_dir / "01_dist_rhythm1_fx_on.wav", out_l, out_r);
      const double fx_lufs = compute_integrated_lufs(out_l, out_r);
      const double fx_tp = compute_true_peak_dbtp(out_l, out_r);
      std::printf("\n=== Rhythm 1 Simple FX Check ===\n  Dry=%.2f LUFS | FX_ON(25%%/25%%)=%.2f LUFS (TP=%.2f dBTP)\n",
                  dry_lufs, fx_lufs, fx_tp);
    }

    // 2. Calibrate, write & audit all 20 Curated Presets
    static constexpr const char* kCatTags[4] = {"high", "amber", "lead", "emerald"};
    std::printf("\n=== 20 Curated Presets LUFS Calibration & Spectral Profile ===\n");
    int cur_fail = 0;
    for (size_t i = 0; i < curated_specs().size(); ++i) {
      const auto& spec = curated_specs()[i];
      auto p = spec.preset;
      const auto& di = di_stems[static_cast<size_t>(p.category)];
      std::vector<float> out_l(di.size(), 0.0f), out_r(di.size(), 0.0f);

      p.out_gain_db = 0.0;
      if (!configure_preset(chain, p)) {
        std::fprintf(stderr, "ERROR: failed to load assets for curated preset %s\n", p.name);
        return 1;
      }
      chain.process(di.data(), di.data(), out_l.data(), out_r.data(), static_cast<uint32_t>(di.size()));
      const double lufs0 = compute_integrated_lufs(out_l, out_r);
      p.out_gain_db = std::clamp(kTargetPresetLufs - lufs0, -12.0, 12.0);

      configure_preset(chain, p);
      chain.process(di.data(), di.data(), out_l.data(), out_r.data(), static_cast<uint32_t>(di.size()));
      double tp = compute_true_peak_dbtp(out_l, out_r);
      if (tp > kMaxTruePeakDbtp) {
        p.out_gain_db = std::clamp(p.out_gain_db - (tp - (-1.65)), -12.0, 12.0);
        configure_preset(chain, p);
        chain.process(di.data(), di.data(), out_l.data(), out_r.data(), static_cast<uint32_t>(di.size()));
        tp = compute_true_peak_dbtp(out_l, out_r);
      }

      const double lufs = compute_integrated_lufs(out_l, out_r);
      const auto bands = compute_band_rms_db(out_l, out_r);
      const bool ok = (std::abs(lufs - kTargetPresetLufs) <= kLufsTolerance) && (tp <= kMaxTruePeakDbtp);
      if (!ok) ++cur_fail;

      const int amp_idx = rt_amp::assets::find_factory_amp_by_id(p.amp_id);
      const char* sub = (amp_idx >= 0) ? rt_amp::assets::factory_amp(static_cast<size_t>(amp_idx)).short_name : "Amp";
      const char* tag = kCatTags[static_cast<size_t>(p.category)];
      const nlohmann::json j = master_preset_to_v4_json(p, tag, sub);

      const std::filesystem::path dst = curated_dir / (std::string(p.name) + ".rtamp");
      std::ofstream ofs(dst, std::ios::trunc);
      ofs << j.dump(2) << '\n';

      if (spec.wav_slug) {
        write_wav_stereo_24bit(aud_dir / spec.wav_slug, out_l, out_r);
      }
      std::printf("  [%02zu] %-26s | %+.2f LUFS | TP %+.2f | gain %+.2f dB | L/M/HM/A: %.0f/%.0f/%.0f/%.0f | %s\n",
                  i + 1, p.name, lufs, tp, p.out_gain_db, bands[0], bands[1], bands[2], bands[3],
                  ok ? "PASS" : "WARN");
    }
    std::printf("Curated written to %s (warnings=%d)\n", curated_dir.string().c_str(), cur_fail);
  }

  if (mode_studio || mode_dist_crunch_v2) {
    const std::filesystem::path aud_dir =
        mode_dist_crunch_v2
            ? "/Volumes/OTIS/Claude Outputs/Reapertips/RT Amp/preset_auditions_v3"
            : "/Volumes/OTIS/Claude Outputs/Reapertips/RT Amp/preset_auditions_v2";
    std::filesystem::create_directories(aud_dir);
    const char* home_env = std::getenv("HOME");
    if (!home_env) {
      std::fprintf(stderr, "HOME env not set\n");
      return 1;
    }
    const std::filesystem::path presets_root =
        std::filesystem::path(home_env) / "Library/Audio/Presets/Reapertips/RT Amp";
    const std::filesystem::path studio_dir = presets_root / "Studio";
    const std::filesystem::path curated_dir = presets_root / "Curated";
    std::filesystem::create_directories(studio_dir);
    std::filesystem::create_directories(curated_dir);

    static constexpr const char* kCatTags[4] = {"high", "amber", "lead", "emerald"};
    auto calibrate_and_write = [&](rt_amp::assets::MasterPreset p,
                                   const char* folder,
                                   const std::filesystem::path& dst_dir,
                                   const char* wav_name,
                                   bool strict_tol,
                                   int& warn_cnt) -> bool {
      const auto& di = di_stems[static_cast<size_t>(p.category)];
      std::vector<float> out_l(di.size(), 0.0f), out_r(di.size(), 0.0f);

      p.out_gain_db = 0.0;
      if (!configure_preset(chain, p)) {
        std::fprintf(stderr, "ERROR: failed to load assets for preset %s\n", p.name);
        return false;
      }
      chain.process(di.data(), di.data(), out_l.data(), out_r.data(), static_cast<uint32_t>(di.size()));
      const double lufs0 = compute_integrated_lufs(out_l, out_r);
      p.out_gain_db = std::clamp(kTargetPresetLufs - lufs0, -8.0, 8.0);

      configure_preset(chain, p);
      chain.process(di.data(), di.data(), out_l.data(), out_r.data(), static_cast<uint32_t>(di.size()));
      double tp = compute_true_peak_dbtp(out_l, out_r);
      if (tp > kMaxTruePeakDbtp) {
        p.out_gain_db = std::clamp(p.out_gain_db - (tp - (-1.65)), -8.0, 8.0);
        configure_preset(chain, p);
        chain.process(di.data(), di.data(), out_l.data(), out_r.data(), static_cast<uint32_t>(di.size()));
        tp = compute_true_peak_dbtp(out_l, out_r);
      }

      const double lufs = compute_integrated_lufs(out_l, out_r);
      const double rms = compute_rms_db(out_l, out_r);
      const double crest = tp - rms;
      const auto b5 = compute_5band_rel_db(out_l, out_r);
      const bool fizz_warn = (p.category != rt_amp::assets::AssetCategory::kClean) && (b5[4] > -6.0);
      const bool gain_warn = std::abs(p.out_gain_db) > 5.0;
      const double tol = strict_tol ? 0.40 : kLufsTolerance;
      const bool ok = (std::abs(lufs - kTargetPresetLufs) <= tol) && (tp <= kMaxTruePeakDbtp) && !fizz_warn;
      if (!ok) ++warn_cnt;

      const int amp_idx = rt_amp::assets::find_factory_amp_by_id(p.amp_id);
      const char* sub = (amp_idx >= 0) ? rt_amp::assets::factory_amp(static_cast<size_t>(amp_idx)).short_name : "Amp";
      const char* tag = kCatTags[static_cast<size_t>(p.category)];
      const nlohmann::json j = master_preset_to_v4_json(p, tag, sub, folder);

      const std::filesystem::path dst = dst_dir / (std::string(p.name) + ".rtamp");
      std::ofstream ofs(dst, std::ios::trunc);
      ofs << j.dump(2) << '\n';

      if (wav_name) {
        write_wav_stereo_24bit(aud_dir / wav_name, out_l, out_r);
      }
      std::printf("  %-26s | %+.2f LUFS | RMS %+.2f | TP %+.2f | Crest %4.1f | out %+5.2f | L/LM/P/F: %+4.0f/%+4.0f/%+4.0f/%+4.0f | %s%s\n",
                  p.name, lufs, rms, tp, crest, p.out_gain_db, b5[0], b5[1], b5[3], b5[4],
                  ok ? "PASS" : "WARN", gain_warn ? " [GAIN>5]" : (fizz_warn ? " [FIZZ]" : ""));
      return true;
    };

    if (mode_studio) {
      int studio_fail = 0;
      std::printf("\n=== Fixed Curated Orange + Factory Audition WAVs -> preset_auditions_v2 ===\n");
      if (!calibrate_and_write(fixed_orange_curated_spec(), "Curated", curated_dir,
                               "cur_orange_brit_stoner_fixed.wav", true, studio_fail)) {
        return 1;
      }

      struct FacWav { size_t idx; const char* wav; };
      const FacWav fac_wavs[] = {
          {5, "fac_06_brit_jcm800.wav"},
          {6, "fac_07_pushed_plexi.wav"},
          {12, "fac_13_crystal_jc120_shimmer.wav"},
          {13, "fac_14_glassy_deluxe_spring.wav"},
      };
      for (const auto& fw : fac_wavs) {
        const auto& fp = rt_amp::assets::kMasterPresets[fw.idx];
        const auto& di = di_stems[static_cast<size_t>(fp.category)];
        std::vector<float> out_l(di.size(), 0.0f), out_r(di.size(), 0.0f);
        if (!configure_preset(chain, fp)) return 1;
        chain.process(di.data(), di.data(), out_l.data(), out_r.data(), static_cast<uint32_t>(di.size()));
        write_wav_stereo_24bit(aud_dir / fw.wav, out_l, out_r);
      }

      std::printf("\n=== 40 Studio Presets Calibration & 5-Band Spectral Audit ===\n");
      for (size_t i = 0; i < studio_specs().size(); ++i) {
        const auto& spec = studio_specs()[i];
        if (!calibrate_and_write(spec.preset, "Studio", studio_dir, spec.wav_slug, true, studio_fail)) {
          return 1;
        }
      }
      std::printf("Studio presets written to %s (warnings=%d)\n", studio_dir.string().c_str(), studio_fail);
      if (studio_fail > 0) {
        std::fprintf(stderr, "STUDIO PACK GATE FAILED: %d preset(s) warned!\n", studio_fail);
        return 1;
      }
    }

    if (mode_dist_crunch_v2) {
      std::printf("\n=== 4 Embedded NAM Drive Pedals Unity Check (vs dry DI RMS) ===\n");
      {
        const auto& drv_di = di_stems[1];
        const double dry_rms = compute_rms_db(drv_di, drv_di);
        rt_amp::dsp::TightDrive drv;
        drv.prepare(kSampleRate);
        drv.set_enabled(true);
        drv.set_drive(12.5);
        drv.set_tone(50.0);
        drv.set_attack(4);
        drv.set_level_db(0.0);
        drv.set_bright_db(0.0);
        for (size_t di_idx = 0; di_idx < rt_amp::assets::factory_drive_count(); ++di_idx) {
          drv.set_mode(static_cast<int>(5 + di_idx));
          drv.load_factory_nam(di_idx);
          drv.commit_pending_immediately();
          drv.snap_targets();
          drv.reset();
          std::vector<float> dl(drv_di.size(), 0.0f), dr(drv_di.size(), 0.0f);
          drv.process(drv_di.data(), drv_di.data(), dl.data(), dr.data(),
                      static_cast<uint32_t>(drv_di.size()));
          const double wet_rms = compute_rms_db(dl, dr);
          std::printf("  %-18s | delta RMS vs dry = %+.2f dB\n",
                      rt_amp::assets::factory_drive(di_idx).display_name, wet_rms - dry_rms);
        }
      }
      int v2_fail = 0;
      std::printf("\n=== 20 New Crunch & Distortion Presets -> Studio & preset_auditions_v3 ===\n");
      for (size_t i = 0; i < dist_crunch_v2_specs().size(); ++i) {
        const auto& spec = dist_crunch_v2_specs()[i];
        if (!calibrate_and_write(spec.preset, "Studio", studio_dir, spec.wav_slug, true, v2_fail)) {
          return 1;
        }
      }
      std::printf("20 Dist/Crunch v2 presets written to %s (warnings=%d)\n",
                  studio_dir.string().c_str(), v2_fail);
      if (v2_fail > 0) {
        std::fprintf(stderr, "DIST/CRUNCH V2 GATE FAILED: %d preset(s) warned!\n", v2_fail);
        return 1;
      }
    }
  }

  std::printf("\n=== %zu Factory Presets Loudness & True Peak ===\n",
              rt_amp::assets::kMasterPresets.size());
  int failures = 0;
  for (size_t i = 0; i < rt_amp::assets::kMasterPresets.size(); ++i) {
    const auto& p = rt_amp::assets::kMasterPresets[i];
    const size_t stem_idx = std::min<size_t>(static_cast<size_t>(p.category), 3u);
    const auto& di = di_stems[stem_idx];
    if (!configure_preset(chain, p)) {
      std::fprintf(stderr, "ERROR: failed to load assets for preset %s\n", p.load_key);
      return 1;
    }

    std::vector<float> out_l(di.size(), 0.0f), out_r(di.size(), 0.0f);
    chain.process(di.data(), di.data(), out_l.data(), out_r.data(),
                  static_cast<uint32_t>(di.size()));
    const double lufs = compute_integrated_lufs(out_l, out_r);
    const double rms = compute_rms_db(out_l, out_r);
    const double tp = compute_true_peak_dbtp(out_l, out_r);
    const double delta = kTargetPresetLufs - lufs;

    const bool ok_lufs = std::abs(lufs - kTargetPresetLufs) <= kLufsTolerance;
    const bool ok_tp = tp <= kMaxTruePeakDbtp;
    const bool ok_out = std::abs(p.out_gain_db) < 1e-6;
    const bool ok = ok_lufs && ok_tp && ok_out;
    if (!ok) {
      ++failures;
    }
    std::printf("  %s %-32s | %+.2f LUFS | RMS %+.2f | TP %+.2f dBTP | delta %+.2f dB | %s\n",
                p.load_key, p.name, lufs, rms, tp, delta, ok ? "PASS" : "FAIL");
  }

  if (mode_verify && failures > 0) {
    std::fprintf(stderr, "PRESET LOUDNESS GATE FAILED: %d preset(s) out of range!\n", failures);
    return 1;
  }
  if (mode_verify) {
    std::printf("ALL %zu PRESETS PASSED LOUDNESS GATE (-16.0 LUFS +/- 0.8 LU, TP <= -1.5 dBTP)!\n",
                rt_amp::assets::kMasterPresets.size());
  }
  return 0;
}
