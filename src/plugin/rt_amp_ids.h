#pragma once

#include <clap/clap.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace rt_amp {

inline constexpr const char* kPluginId = "com.reapertips.rt-amp";
inline constexpr const char* kPluginName = "NamStage";
inline constexpr const char* kPluginVendor = "Reapertips";
inline constexpr const char* kPluginUrl = "https://namstage.com";
inline constexpr const char* kPluginManualUrl = "https://namstage.com";
inline constexpr const char* kPluginSupportUrl = "https://namstage.com";
inline constexpr const char* kPluginVersion = "1.0.11";
inline constexpr const char* kPluginDescription =
    "NamStage by Reapertips: Modular NAM guitar rig with Dual Cab IRs, Dual Split routing, 20+ FX, External VST3/AU hosting, TONE3000 browser, and Looper.";

// Stable CLAP parameter IDs matching SUITE-DESIGN-SPEC.md + v2 extensions:
//   0..9   : Global (Bypass, Out, Input)
//   10..19 : Gate
//   20..29 : Drive
//   30..39 : Amp
//   40..49 : Dual Cab
//   50..59 : Delay
//   60..69 : Reverb
//   70..79 : Comp
//   80..89 : 6-Band Graphic EQ
enum ParamId : clap_id {
  // Global
  kParamBypass = 0,
  kParamOutGainDb = 1,
  kParamInputGainDb = 2,

  // Gate
  kParamGateEnable = 10,
  kParamGateThresholdDb = 11,
  kParamGateReleaseMs = 12,
  kParamGateRangeDb = 13,
  kParamGateResponse = 14,

  // Drive
  kParamDriveEnable = 20,
  kParamDriveAmount = 21,
  kParamDriveTone = 22,
  kParamDriveAttack = 23,
  kParamDriveLevelDb = 24,
  kParamDriveBrightDb = 25,
  kParamDriveMode = 26,

  // Amp
  kParamAmpEnable = 30,
  kParamAmpGain = 31,
  kParamAmpBass = 32,
  kParamAmpMid = 33,
  kParamAmpTreble = 34,
  kParamAmpTight = 35,
  kParamAmpPresence = 36,
  kParamAmpModel = 37,
  kParamAmpMasterDb = 38,

  // Dual Cab
  kParamCabEnable = 40,
  kParamCabBlend = 41,
  kParamCabLowCutHz = 42,
  kParamCabHiCutHz = 43,
  kParamCabPhaseB = 44,
  kParamCabAIr = 45,
  kParamCabBIr = 46,
  kParamCabAlign = 47,
  kParamCabRoom = 48,

  // Delay
  kParamDelayEnable = 50,
  kParamDelayMix = 51,
  kParamDelayTimeMs = 52,
  kParamDelayFeedback = 53,
  kParamDelaySync = 54,
  kParamDelayPingPong = 55,
  kParamDelayMode = 56,
  kParamDelayMod = 57,
  kParamDelayLowCutHz = 58,
  kParamDelayHiCutHz = 59,

  // Reverb
  kParamReverbEnable = 60,
  kParamReverbMix = 61,
  kParamReverbSize = 62,
  kParamReverbDecaySec = 63,
  kParamReverbPreDelayMs = 64,
  kParamReverbDamp = 65,
  kParamReverbMode = 66,
  kParamReverbLowCutHz = 67,
  kParamReverbHiCutHz = 68,
  kParamReverbFreeze = 69,

  // Comp
  kParamCompEnable = 70,
  kParamCompAmount = 71,
  kParamCompMix = 72,
  kParamCompLevelDb = 73,
  kParamCompAttack = 74,
  kParamCompModel = 75,

  // 6-Band Graphic EQ
  kParamEqEnable = 80,
  kParamEqPostFx = 81,
  kParamEqBand0 = 82,
  kParamEqBand1 = 83,
  kParamEqBand2 = 84,
  kParamEqBand3 = 85,
  kParamEqBand4 = 86,
  kParamEqBand5 = 87,
  kParamEqChugMode = 88,
  kParamEqLevelDb = 89,

  // Fuzz (100..105)
  kParamFuzzEnable = 100,
  kParamFuzzSustain = 101,
  kParamFuzzTone = 102,
  kParamFuzzBias = 103,
  kParamFuzzLevelDb = 104,
  kParamFuzzMode = 105,

  // Octaver (110..115)
  kParamOctaverEnable = 110,
  kParamOctaverP0 = 111,
  kParamOctaverP1 = 112,
  kParamOctaverP2 = 113,
  kParamOctaverP3 = 114,
  kParamOctaverMode = 115,

  // Auto-Wah (120..125)
  kParamWahEnable = 120,
  kParamWahSens = 121,
  kParamWahFreqHz = 122,
  kParamWahPeak = 123,
  kParamWahMix = 124,
  kParamWahMode = 125,

  // Phaser (130..136)
  kParamPhaserEnable = 130,
  kParamPhaserRateHz = 131,
  kParamPhaserDepth = 132,
  kParamPhaserFeedback = 133,
  kParamPhaserCenterHz = 134,
  kParamPhaserMix = 135,
  kParamPhaserMode = 136,

  // Chorus (140..146)
  kParamChorusEnable = 140,
  kParamChorusRateHz = 141,
  kParamChorusDepth = 142,
  kParamChorusMix = 143,
  kParamChorusTone = 144,
  kParamChorusWidth = 145,
  kParamChorusMode = 146,

  // Flanger (150..156)
  kParamFlangerEnable = 150,
  kParamFlangerRateHz = 151,
  kParamFlangerDepth = 152,
  kParamFlangerManualMs = 153,
  kParamFlangerFeedback = 154,
  kParamFlangerMix = 155,
  kParamFlangerMode = 156,

  // Tremolo (160..165)
  kParamTremoloEnable = 160,
  kParamTremoloRateHz = 161,
  kParamTremoloDepth = 162,
  kParamTremoloShape = 163,
  kParamTremoloLevelDb = 164,
  kParamTremoloMode = 165,

  // Auto-Swell (170..175)
  kParamSwellEnable = 170,
  kParamSwellRiseMs = 171,
  kParamSwellSens = 172,
  kParamSwellReleaseMs = 173,
  kParamSwellLevelDb = 174,
  kParamSwellMode = 175,

  // NAM Pedal (180..185)
  kParamNamPedalEnable = 180,
  kParamNamPedalInput = 181,
  kParamNamPedalBassDb = 182,
  kParamNamPedalTrebleDb = 183,
  kParamNamPedalMix = 184,
  kParamNamPedalLevelDb = 185,

  // Utility (190..192)
  kParamUtilEnable = 190,
  kParamUtilGainDb = 191,
  kParamUtilWidthPct = 192,

  // 2nd Instance FX #2 Generic Normalized Bank (210..216)
  kParamFx2Enable = 210,
  kParamFx2Param0 = 211,
  kParamFx2Param1 = 212,
  kParamFx2Param2 = 213,
  kParamFx2Param3 = 214,
  kParamFx2Param4 = 215,
  kParamFx2Param5 = 216,

  // v1.4 Bottom Signal Bar Utilities (220..223)
  kParamTransposeSt = 220,
  kParamInputMode = 221,
  kParamDoublerOn = 222,
  kParamDoublerSpreadMs = 223,

  // v1.5 External FX & 8 Gapless Scenes (230..238)
  kParamExtFxEnable = 230,
  kParamExtFxInputDb = 231,
  kParamExtFxMixPct = 232,
  kParamExtFxOutputDb = 233,
  kParamExtFxQuick0 = 234,
  kParamExtFxQuick1 = 235,
  kParamExtFxQuick2 = 236,
  kParamExtFxQuick3 = 237,
  kParamActiveScene = 238,

  // v1.7 Dual / Stereo Signal Chain & Dual Chain Mixer (240..255)
  kParamDualEnable = 240,
  kParamDualSplitMode = 241,
  kParamMixALevelDb = 242,
  kParamMixAPan = 243,
  kParamMixADelayMs = 244,
  kParamMixAPhase = 245,
  kParamMixAMute = 246,
  kParamMixASolo = 247,
  kParamMixBLevelDb = 248,
  kParamMixBPan = 249,
  kParamMixBDelayMs = 250,
  kParamMixBPhase = 251,
  kParamMixBMute = 252,
  kParamMixBSolo = 253,
  kParamMixFaderLink = 254,
  kParamMixMonoCheck = 255,
  kParamMixBlend = 256,
};

enum class ParamUnit : uint8_t {
  kBoolOnOff = 0,
  kDecibels,
  kPercent,
  kMilliseconds,
  kHertz,
  kSeconds,
  kScalar10,
  kGateResponse,
  kDriveAttack,
  kDriveMode,
  kCabPhase,
  kDelaySync,
  kAmpModel,
  kCabIr,
  kCompAttack,
  kCompModel,
  kDelayMode,
  kReverbMode,
  kEqRoute,
  kEqChugMode,
  kRateHz,
  kSteppedInt,
  kSemitones,
  kInputMode,
  kPan,
  kSplitMode,
};

struct ParamDesc {
  clap_id id;
  const char* name;
  const char* module;
  const char* json_key;
  double min_val;
  double max_val;
  double default_val;
  bool is_stepped;
  bool is_bypass;
  bool is_automatable;
  ParamUnit unit;
};

inline constexpr size_t kLegacyParamCount = 67;
inline constexpr size_t kParamCount = 166;

inline constexpr double kInputGainMinDb = -24.0;
inline constexpr double kInputGainMaxDb = 24.0;
inline constexpr double kInputGainDefaultDb = 0.0;

inline constexpr double kOutGainMinDb = -24.0;
inline constexpr double kOutGainMaxDb = 24.0;
inline constexpr double kOutGainDefaultDb = 0.0;

// Indices 0..40 are strictly preserved from v0.4.0; v2 parameters are appended at 41..58.
// Default values match Master Preset #0 ("01_dist_rhythm1").
inline constexpr std::array<ParamDesc, kParamCount> kParamDescs = {{
    // Global (0..1)
    {kParamBypass, "Bypass", "", "bypass", 0.0, 1.0, 0.0, true, true, true, ParamUnit::kBoolOnOff},
    {kParamOutGainDb, "Out", "", "out_gain_db", -24.0, 24.0, 0.0, false, false, true, ParamUnit::kDecibels},

    // Gate (10..14)
    {kParamGateEnable, "Gate Enable", "Gate", "gate_enable", 0.0, 1.0, 1.0, true, false, true, ParamUnit::kBoolOnOff},
    {kParamGateThresholdDb, "Gate Threshold", "Gate", "gate_threshold_db", -92.0, -15.0, -79.0, false, false, true, ParamUnit::kDecibels},
    {kParamGateReleaseMs, "Gate Release", "Gate", "gate_release_ms", 10.0, 400.0, 35.0, false, false, true, ParamUnit::kMilliseconds},
    {kParamGateRangeDb, "Gate Range", "Gate", "gate_range_db", -90.0, -12.0, -85.0, false, false, true, ParamUnit::kDecibels},
    {kParamGateResponse, "Gate Response", "Gate", "gate_response", 0.0, 1.0, 1.0, true, false, true, ParamUnit::kGateResponse},

    // Drive (20..26)
    {kParamDriveEnable, "Drive Enable", "Drive", "drive_enable", 0.0, 1.0, 1.0, true, false, true, ParamUnit::kBoolOnOff},
    {kParamDriveAmount, "Drive", "Drive", "drive_amount", 0.0, 100.0, 0.0, false, false, true, ParamUnit::kPercent},
    {kParamDriveTone, "Drive Tone", "Drive", "drive_tone", 0.0, 100.0, 82.0, false, false, true, ParamUnit::kPercent},
    {kParamDriveAttack, "Drive Attack", "Drive", "drive_attack", 0.0, 5.0, 0.0, true, false, true, ParamUnit::kDriveAttack},
    {kParamDriveLevelDb, "Drive Level", "Drive", "drive_level_db", -12.0, 18.0, 5.0, false, false, true, ParamUnit::kDecibels},
    {kParamDriveBrightDb, "Drive Bright", "Drive", "drive_bright_db", -6.0, 6.0, 1.5, false, false, true, ParamUnit::kDecibels},
    {kParamDriveMode, "Drive Mode", "Drive", "drive_mode", 0.0, 8.0, 0.0, true, false, true, ParamUnit::kDriveMode},

    // Amp (30..36)
    {kParamAmpEnable, "Amp Enable", "Amp", "amp_enable", 0.0, 1.0, 1.0, true, false, true, ParamUnit::kBoolOnOff},
    {kParamAmpGain, "Amp Gain", "Amp", "amp_gain", 0.0, 100.0, 50.0, false, false, true, ParamUnit::kPercent},
    {kParamAmpBass, "Amp Bass", "Amp", "amp_bass", 0.0, 10.0, 4.8, false, false, true, ParamUnit::kScalar10},
    {kParamAmpMid, "Amp Mid", "Amp", "amp_mid", 0.0, 10.0, 5.3, false, false, true, ParamUnit::kScalar10},
    {kParamAmpTreble, "Amp Treble", "Amp", "amp_treble", 0.0, 10.0, 4.8, false, false, true, ParamUnit::kScalar10},
    {kParamAmpTight, "Amp Tight", "Amp", "amp_tight", 0.0, 100.0, 25.0, false, false, true, ParamUnit::kPercent},
    {kParamAmpPresence, "Amp Presence", "Amp", "amp_presence", 0.0, 10.0, 5.0, false, false, true, ParamUnit::kScalar10},

    // Dual Cab (40..44)
    {kParamCabEnable, "Cab Enable", "Cab", "cab_enable", 0.0, 1.0, 1.0, true, false, true, ParamUnit::kBoolOnOff},
    {kParamCabBlend, "Cab Blend", "Cab", "cab_blend", 0.0, 100.0, 83.0, false, false, true, ParamUnit::kPercent},
    {kParamCabLowCutHz, "Cab Low Cut", "Cab", "cab_low_cut_hz", 20.0, 240.0, 85.0, false, false, true, ParamUnit::kHertz},
    {kParamCabHiCutHz, "Cab Hi Cut", "Cab", "cab_hi_cut_hz", 4000.0, 20000.0, 9500.0, false, false, true, ParamUnit::kHertz},
    {kParamCabPhaseB, "Cab Phase B", "Cab", "cab_phase_b", 0.0, 1.0, 0.0, true, false, true, ParamUnit::kCabPhase},

    // Delay (50..55)
    {kParamDelayEnable, "Delay Enable", "Delay", "delay_enable", 0.0, 1.0, 0.0, true, false, true, ParamUnit::kBoolOnOff},
    {kParamDelayMix, "Delay Mix", "Delay", "delay_mix", 0.0, 100.0, 19.0, false, false, true, ParamUnit::kPercent},
    {kParamDelayTimeMs, "Delay Time", "Delay", "delay_time_ms", 40.0, 2000.0, 310.0, false, false, true, ParamUnit::kMilliseconds},
    {kParamDelayFeedback, "Delay Feedback", "Delay", "delay_feedback", 0.0, 95.0, 18.0, false, false, true, ParamUnit::kPercent},
    {kParamDelaySync, "Delay Sync", "Delay", "delay_sync", 0.0, 14.0, 2.0, true, false, true, ParamUnit::kDelaySync},
    {kParamDelayPingPong, "Delay Ping-Pong", "Delay", "delay_ping_pong", 0.0, 1.0, 0.0, true, false, true, ParamUnit::kBoolOnOff},

    // Reverb (60..65)
    {kParamReverbEnable, "Reverb Enable", "Reverb", "reverb_enable", 0.0, 1.0, 0.0, true, false, true, ParamUnit::kBoolOnOff},
    {kParamReverbMix, "Reverb Mix", "Reverb", "reverb_mix", 0.0, 100.0, 12.0, false, false, true, ParamUnit::kPercent},
    {kParamReverbSize, "Reverb Size", "Reverb", "reverb_size", 0.0, 100.0, 32.0, false, false, true, ParamUnit::kPercent},
    {kParamReverbDecaySec, "Reverb Decay", "Reverb", "reverb_decay_s", 0.2, 16.0, 1.1, false, false, true, ParamUnit::kSeconds},
    {kParamReverbPreDelayMs, "Reverb Pre-Delay", "Reverb", "reverb_pre_delay_ms", 0.0, 250.0, 12.0, false, false, true, ParamUnit::kMilliseconds},
    {kParamReverbDamp, "Reverb Damp", "Reverb", "reverb_damp", 0.0, 100.0, 45.0, false, false, true, ParamUnit::kPercent},

    // Embedded Asset Selectors (38..40, stepped, non-automatable)
    {kParamAmpModel, "Amp Model", "Amp", "amp_model", 0.0, 19.0, 5.0, true, false, false, ParamUnit::kAmpModel},
    {kParamCabAIr, "Cab A IR", "Cab", "cab_a_ir", 0.0, 14.0, 9.0, true, false, false, ParamUnit::kCabIr},
    {kParamCabBIr, "Cab B IR", "Cab", "cab_b_ir", 0.0, 14.0, 8.0, true, false, false, ParamUnit::kCabIr},

    // v2 Extensions (indices 41..58)
    {kParamInputGainDb, "Input", "", "input_gain_db", -24.0, 24.0, 0.0, false, false, true, ParamUnit::kDecibels},
    {kParamCabAlign, "Cab Align", "Cab", "cab_align", 0.0, 1.0, 1.0, true, false, true, ParamUnit::kBoolOnOff},
    {kParamDelayMode, "Delay Mode", "Delay", "delay_mode", 0.0, 5.0, 0.0, true, false, true, ParamUnit::kDelayMode},
    {kParamReverbMode, "Reverb Mode", "Reverb", "reverb_mode", 0.0, 7.0, 0.0, true, false, true, ParamUnit::kReverbMode},

    // Comp (70..75)
    {kParamCompEnable, "Comp Enable", "Comp", "comp_enable", 0.0, 1.0, 0.0, true, false, true, ParamUnit::kBoolOnOff},
    {kParamCompAmount, "Comp", "Comp", "comp_amount", 0.0, 100.0, 42.0, false, false, true, ParamUnit::kPercent},
    {kParamCompMix, "Comp Mix", "Comp", "comp_mix", 0.0, 100.0, 65.0, false, false, true, ParamUnit::kPercent},
    {kParamCompLevelDb, "Comp Level", "Comp", "comp_level_db", -12.0, 12.0, 1.5, false, false, true, ParamUnit::kDecibels},
    {kParamCompAttack, "Comp Attack", "Comp", "comp_attack", 0.0, 2.0, 1.0, true, false, true, ParamUnit::kCompAttack},
    {kParamCompModel, "Comp Model", "Comp", "comp_model", 0.0, 3.0, 1.0, true, false, true, ParamUnit::kCompModel},

    // 6-Band Graphic EQ (80..87)
    {kParamEqEnable, "EQ Enable", "EQ", "eq_enable", 0.0, 1.0, 0.0, true, false, true, ParamUnit::kBoolOnOff},
    {kParamEqPostFx, "EQ Route", "EQ", "eq_post_fx", 0.0, 1.0, 0.0, true, false, true, ParamUnit::kEqRoute},
    {kParamEqBand0, "EQ 100 Hz", "EQ", "eq_band_0", -15.0, 15.0, 0.0, false, false, true, ParamUnit::kDecibels},
    {kParamEqBand1, "EQ 250 Hz", "EQ", "eq_band_1", -15.0, 15.0, 0.0, false, false, true, ParamUnit::kDecibels},
    {kParamEqBand2, "EQ 650 Hz", "EQ", "eq_band_2", -15.0, 15.0, 0.0, false, false, true, ParamUnit::kDecibels},
    {kParamEqBand3, "EQ 1.6 kHz", "EQ", "eq_band_3", -15.0, 15.0, 0.0, false, false, true, ParamUnit::kDecibels},
    {kParamEqBand4, "EQ 3.5 kHz", "EQ", "eq_band_4", -15.0, 15.0, 0.0, false, false, true, ParamUnit::kDecibels},
    {kParamEqBand5, "EQ 8.0 kHz", "EQ", "eq_band_5", -15.0, 15.0, 0.0, false, false, true, ParamUnit::kDecibels},

    // v0.6 Extensions (indices 59..63)
    {kParamDelayMod, "Delay Mod", "Delay", "delay_mod", 0.0, 100.0, 12.0, false, false, true, ParamUnit::kPercent},
    {kParamDelayLowCutHz, "Delay Low Cut", "Delay", "delay_low_cut_hz", 20.0, 1000.0, 160.0, false, false, true, ParamUnit::kHertz},
    {kParamDelayHiCutHz, "Delay Hi Cut", "Delay", "delay_hi_cut_hz", 1000.0, 20000.0, 7500.0, false, false, true, ParamUnit::kHertz},
    {kParamReverbLowCutHz, "Reverb Low Cut", "Reverb", "reverb_low_cut_hz", 20.0, 1000.0, 150.0, false, false, true, ParamUnit::kHertz},
    {kParamReverbHiCutHz, "Reverb Hi Cut", "Reverb", "reverb_hi_cut_hz", 1000.0, 20000.0, 8000.0, false, false, true, ParamUnit::kHertz},

    // v0.7 Extension (index 64)
    {kParamReverbFreeze, "Reverb Freeze", "Reverb", "reverb_freeze", 0.0, 1.0, 0.0, true, false, true, ParamUnit::kBoolOnOff},

    // v0.9 Extensions (indices 65..66)
    {kParamCabRoom, "Cab Room", "Cab", "cab_room", 0.0, 100.0, 14.0, false, false, true, ParamUnit::kPercent},
    {kParamEqChugMode, "EQ Chug Tamer", "EQ", "eq_chug_mode", 0.0, 100.0, 0.0, false, false, true, ParamUnit::kEqChugMode},

    // v1.0 Modular REAPER Automation Extensions (indices 67..133)
    {kParamAmpMasterDb, "Amp Master", "Amp", "amp_master_db", -12.0, 12.0, 0.0, false, false, true, ParamUnit::kDecibels},
    {kParamEqLevelDb, "EQ Level", "EQ", "eq_level_db", -12.0, 12.0, 0.0, false, false, true, ParamUnit::kDecibels},

    {kParamFuzzEnable, "Fuzz Enable", "Fuzz", "fuzz_enable", 0.0, 1.0, 1.0, true, false, true, ParamUnit::kBoolOnOff},
    {kParamFuzzSustain, "Fuzz Sustain", "Fuzz", "fuzz_sustain", 0.0, 100.0, 74.0, false, false, true, ParamUnit::kPercent},
    {kParamFuzzTone, "Fuzz Tone", "Fuzz", "fuzz_tone", 0.0, 100.0, 56.0, false, false, true, ParamUnit::kPercent},
    {kParamFuzzBias, "Fuzz Bias", "Fuzz", "fuzz_bias", 0.0, 100.0, 48.0, false, false, true, ParamUnit::kPercent},
    {kParamFuzzLevelDb, "Fuzz Level", "Fuzz", "fuzz_level_db", -12.0, 12.0, 0.0, false, false, true, ParamUnit::kDecibels},
    {kParamFuzzMode, "Fuzz Mode", "Fuzz", "fuzz_mode", 0.0, 6.0, 0.0, true, false, true, ParamUnit::kSteppedInt},

    {kParamOctaverEnable, "Octaver Enable", "Octaver", "oct_enable", 0.0, 1.0, 1.0, true, false, true, ParamUnit::kBoolOnOff},
    {kParamOctaverP0, "Octaver Dry / Cents", "Octaver", "oct_p0", 0.0, 100.0, 100.0, false, false, true, ParamUnit::kPercent},
    {kParamOctaverP1, "Octaver Sub1 / Spread", "Octaver", "oct_p1", 0.0, 100.0, 65.0, false, false, true, ParamUnit::kPercent},
    {kParamOctaverP2, "Octaver Oct1 / Tone", "Octaver", "oct_p2", 0.0, 100.0, 40.0, false, false, true, ParamUnit::kPercent},
    {kParamOctaverP3, "Octaver Tone / Mix", "Octaver", "oct_p3", 0.0, 100.0, 62.0, false, false, true, ParamUnit::kPercent},
    {kParamOctaverMode, "Octaver Mode", "Octaver", "oct_mode", 0.0, 2.0, 0.0, true, false, true, ParamUnit::kSteppedInt},

    {kParamWahEnable, "Auto-Wah Enable", "Auto-Wah", "wah_enable", 0.0, 1.0, 1.0, true, false, true, ParamUnit::kBoolOnOff},
    {kParamWahSens, "Auto-Wah Sens", "Auto-Wah", "wah_sens", 0.0, 100.0, 62.0, false, false, true, ParamUnit::kPercent},
    {kParamWahFreqHz, "Auto-Wah Freq", "Auto-Wah", "wah_freq_hz", 120.0, 2400.0, 480.0, false, false, true, ParamUnit::kHertz},
    {kParamWahPeak, "Auto-Wah Peak (Q)", "Auto-Wah", "wah_peak", 0.0, 100.0, 55.0, false, false, true, ParamUnit::kPercent},
    {kParamWahMix, "Auto-Wah Mix", "Auto-Wah", "wah_mix", 0.0, 100.0, 85.0, false, false, true, ParamUnit::kPercent},
    {kParamWahMode, "Auto-Wah Mode", "Auto-Wah", "wah_mode", 0.0, 3.0, 0.0, true, false, true, ParamUnit::kSteppedInt},

    {kParamPhaserEnable, "Phaser Enable", "Phaser", "ph_enable", 0.0, 1.0, 1.0, true, false, true, ParamUnit::kBoolOnOff},
    {kParamPhaserRateHz, "Phaser Rate", "Phaser", "ph_rate_hz", 0.05, 6.0, 0.45, false, false, true, ParamUnit::kRateHz},
    {kParamPhaserDepth, "Phaser Depth", "Phaser", "ph_depth", 0.0, 100.0, 65.0, false, false, true, ParamUnit::kPercent},
    {kParamPhaserFeedback, "Phaser Feedback", "Phaser", "ph_fb", 0.0, 90.0, 40.0, false, false, true, ParamUnit::kPercent},
    {kParamPhaserCenterHz, "Phaser Center", "Phaser", "ph_center_hz", 150.0, 3000.0, 720.0, false, false, true, ParamUnit::kHertz},
    {kParamPhaserMix, "Phaser Mix", "Phaser", "ph_mix", 0.0, 100.0, 85.0, false, false, true, ParamUnit::kPercent},
    {kParamPhaserMode, "Phaser Mode", "Phaser", "ph_mode", 0.0, 4.0, 0.0, true, false, true, ParamUnit::kSteppedInt},

    {kParamChorusEnable, "Chorus Enable", "Chorus", "ch_enable", 0.0, 1.0, 1.0, true, false, true, ParamUnit::kBoolOnOff},
    {kParamChorusRateHz, "Chorus Rate", "Chorus", "ch_rate_hz", 0.1, 5.0, 0.8, false, false, true, ParamUnit::kRateHz},
    {kParamChorusDepth, "Chorus Depth", "Chorus", "ch_depth", 0.0, 100.0, 52.0, false, false, true, ParamUnit::kPercent},
    {kParamChorusMix, "Chorus Mix", "Chorus", "ch_mix", 0.0, 100.0, 45.0, false, false, true, ParamUnit::kPercent},
    {kParamChorusTone, "Chorus Tone", "Chorus", "ch_tone", 0.0, 100.0, 64.0, false, false, true, ParamUnit::kPercent},
    {kParamChorusWidth, "Chorus Width", "Chorus", "ch_width", 0.0, 100.0, 85.0, false, false, true, ParamUnit::kPercent},
    {kParamChorusMode, "Chorus Mode", "Chorus", "ch_mode", 0.0, 3.0, 0.0, true, false, true, ParamUnit::kSteppedInt},

    {kParamFlangerEnable, "Flanger Enable", "Flanger", "fl_enable", 0.0, 1.0, 1.0, true, false, true, ParamUnit::kBoolOnOff},
    {kParamFlangerRateHz, "Flanger Rate", "Flanger", "fl_rate_hz", 0.05, 4.0, 0.35, false, false, true, ParamUnit::kRateHz},
    {kParamFlangerDepth, "Flanger Depth", "Flanger", "fl_depth", 0.0, 100.0, 62.0, false, false, true, ParamUnit::kPercent},
    {kParamFlangerManualMs, "Flanger Manual", "Flanger", "fl_manual_ms", 0.15, 5.0, 1.4, false, false, true, ParamUnit::kMilliseconds},
    {kParamFlangerFeedback, "Flanger Feedback", "Flanger", "fl_fb", 0.0, 95.0, 45.0, false, false, true, ParamUnit::kPercent},
    {kParamFlangerMix, "Flanger Mix", "Flanger", "fl_mix", 0.0, 100.0, 85.0, false, false, true, ParamUnit::kPercent},
    {kParamFlangerMode, "Flanger Mode", "Flanger", "fl_mode", 0.0, 3.0, 0.0, true, false, true, ParamUnit::kSteppedInt},

    {kParamTremoloEnable, "Tremolo Enable", "Tremolo", "tr_enable", 0.0, 1.0, 1.0, true, false, true, ParamUnit::kBoolOnOff},
    {kParamTremoloRateHz, "Tremolo Rate", "Tremolo", "tr_rate_hz", 0.5, 14.0, 3.6, false, false, true, ParamUnit::kRateHz},
    {kParamTremoloDepth, "Tremolo Depth", "Tremolo", "tr_depth", 0.0, 100.0, 65.0, false, false, true, ParamUnit::kPercent},
    {kParamTremoloShape, "Tremolo Shape", "Tremolo", "tr_shape", 0.0, 100.0, 35.0, false, false, true, ParamUnit::kPercent},
    {kParamTremoloLevelDb, "Tremolo Level", "Tremolo", "tr_level_db", -6.0, 6.0, 0.0, false, false, true, ParamUnit::kDecibels},
    {kParamTremoloMode, "Tremolo Mode", "Tremolo", "tr_mode", 0.0, 3.0, 0.0, true, false, true, ParamUnit::kSteppedInt},

    {kParamSwellEnable, "Auto-Swell Enable", "Auto-Swell", "sw_enable", 0.0, 1.0, 1.0, true, false, true, ParamUnit::kBoolOnOff},
    {kParamSwellRiseMs, "Auto-Swell Rise", "Auto-Swell", "sw_rise_ms", 40.0, 1200.0, 420.0, false, false, true, ParamUnit::kMilliseconds},
    {kParamSwellSens, "Auto-Swell Sens", "Auto-Swell", "sw_sens", 0.0, 100.0, 58.0, false, false, true, ParamUnit::kPercent},
    {kParamSwellReleaseMs, "Auto-Swell Release", "Auto-Swell", "sw_rel_ms", 40.0, 1200.0, 320.0, false, false, true, ParamUnit::kMilliseconds},
    {kParamSwellLevelDb, "Auto-Swell Level", "Auto-Swell", "sw_level_db", -12.0, 12.0, 0.0, false, false, true, ParamUnit::kDecibels},
    {kParamSwellMode, "Auto-Swell Mode", "Auto-Swell", "sw_mode", 0.0, 2.0, 0.0, true, false, true, ParamUnit::kSteppedInt},

    {kParamNamPedalEnable, "NAM Pedal Enable", "NAM Pedal", "np_enable", 0.0, 1.0, 1.0, true, false, true, ParamUnit::kBoolOnOff},
    {kParamNamPedalInput, "NAM Pedal Input", "NAM Pedal", "np_input_db", -18.0, 18.0, 0.0, false, false, true, ParamUnit::kDecibels},
    {kParamNamPedalBassDb, "NAM Pedal Bass", "NAM Pedal", "np_bass_db", -6.0, 6.0, 0.0, false, false, true, ParamUnit::kDecibels},
    {kParamNamPedalTrebleDb, "NAM Pedal Treble", "NAM Pedal", "np_treble_db", -6.0, 6.0, 0.0, false, false, true, ParamUnit::kDecibels},
    {kParamNamPedalMix, "NAM Pedal Mix", "NAM Pedal", "np_mix", 0.0, 100.0, 100.0, false, false, true, ParamUnit::kPercent},
    {kParamNamPedalLevelDb, "NAM Pedal Level", "NAM Pedal", "np_level_db", -18.0, 18.0, 0.0, false, false, true, ParamUnit::kDecibels},

    {kParamUtilEnable, "Utility Enable", "Utility", "ut_enable", 0.0, 1.0, 1.0, true, false, true, ParamUnit::kBoolOnOff},
    {kParamUtilGainDb, "Utility Gain", "Utility", "ut_gain_db", -24.0, 24.0, 0.0, false, false, true, ParamUnit::kDecibels},
    {kParamUtilWidthPct, "Utility Width", "Utility", "ut_width_pct", 0.0, 200.0, 100.0, false, false, true, ParamUnit::kPercent},

    {kParamFx2Enable, "FX #2 Enable", "FX #2", "fx2_enable", 0.0, 1.0, 1.0, true, false, true, ParamUnit::kBoolOnOff},
    {kParamFx2Param0, "FX #2 Param 1", "FX #2", "fx2_p0", 0.0, 100.0, 50.0, false, false, true, ParamUnit::kPercent},
    {kParamFx2Param1, "FX #2 Param 2", "FX #2", "fx2_p1", 0.0, 100.0, 50.0, false, false, true, ParamUnit::kPercent},
    {kParamFx2Param2, "FX #2 Param 3", "FX #2", "fx2_p2", 0.0, 100.0, 50.0, false, false, true, ParamUnit::kPercent},
    {kParamFx2Param3, "FX #2 Param 4", "FX #2", "fx2_p3", 0.0, 100.0, 50.0, false, false, true, ParamUnit::kPercent},
    {kParamFx2Param4, "FX #2 Param 5", "FX #2", "fx2_p4", 0.0, 100.0, 50.0, false, false, true, ParamUnit::kPercent},
    {kParamFx2Param5, "FX #2 Param 6", "FX #2", "fx2_p5", 0.0, 100.0, 50.0, false, false, true, ParamUnit::kPercent},

    // v1.4 Bottom Signal Bar Utilities (indices 136..139)
    {kParamTransposeSt, "Transpose", "", "transpose_st", -12.0, 12.0, 0.0, true, false, true, ParamUnit::kSemitones},
    {kParamInputMode, "Input Mode", "", "input_mode", 0.0, 1.0, 0.0, true, false, true, ParamUnit::kInputMode},
    {kParamDoublerOn, "Doubler Enable", "", "doubler_on", 0.0, 1.0, 0.0, true, false, true, ParamUnit::kBoolOnOff},
    {kParamDoublerSpreadMs, "Doubler Spread", "", "doubler_spread_ms", 0.0, 20.0, 6.0, false, false, true, ParamUnit::kMilliseconds},

    // v1.5 External FX & 8 Gapless Scenes (indices 140..148)
    {kParamExtFxEnable, "Ext FX Enable", "Ext FX", "extfx_enable", 0.0, 1.0, 1.0, true, false, true, ParamUnit::kBoolOnOff},
    {kParamExtFxInputDb, "Ext FX Input", "Ext FX", "extfx_input_db", -18.0, 18.0, 0.0, false, false, true, ParamUnit::kDecibels},
    {kParamExtFxMixPct, "Ext FX Mix", "Ext FX", "extfx_mix_pct", 0.0, 100.0, 100.0, false, false, true, ParamUnit::kPercent},
    {kParamExtFxOutputDb, "Ext FX Output", "Ext FX", "extfx_output_db", -18.0, 18.0, 0.0, false, false, true, ParamUnit::kDecibels},
    {kParamExtFxQuick0, "Ext FX Quick 1", "Ext FX", "extfx_q1", 0.0, 100.0, 50.0, false, false, true, ParamUnit::kPercent},
    {kParamExtFxQuick1, "Ext FX Quick 2", "Ext FX", "extfx_q2", 0.0, 100.0, 50.0, false, false, true, ParamUnit::kPercent},
    {kParamExtFxQuick2, "Ext FX Quick 3", "Ext FX", "extfx_q3", 0.0, 100.0, 50.0, false, false, true, ParamUnit::kPercent},
    {kParamExtFxQuick3, "Ext FX Quick 4", "Ext FX", "extfx_q4", 0.0, 100.0, 50.0, false, false, true, ParamUnit::kPercent},
    {kParamActiveScene, "Active Scene", "", "active_scene", 0.0, 7.0, 0.0, true, false, true, ParamUnit::kSteppedInt},

    // v1.7 Dual / Stereo Signal Chain & Dual Chain Mixer (indices 149..164)
    {kParamDualEnable, "Dual Chain Enable", "Dual", "dual_enable", 0.0, 1.0, 0.0, true, false, true, ParamUnit::kBoolOnOff},
    {kParamDualSplitMode, "Dual Split Mode", "Dual", "dual_split_mode", 0.0, 3.0, 0.0, true, false, true, ParamUnit::kSplitMode},
    {kParamMixALevelDb, "Mix A Level", "Mixer", "mix_a_level_db", -60.0, 12.0, 0.0, false, false, true, ParamUnit::kDecibels},
    {kParamMixAPan, "Mix A Pan", "Mixer", "mix_a_pan", -100.0, 100.0, -100.0, false, false, true, ParamUnit::kPan},
    {kParamMixADelayMs, "Mix A Delay", "Mixer", "mix_a_delay_ms", 0.0, 40.0, 0.0, false, false, true, ParamUnit::kMilliseconds},
    {kParamMixAPhase, "Mix A Phase", "Mixer", "mix_a_phase", 0.0, 1.0, 0.0, true, false, true, ParamUnit::kCabPhase},
    {kParamMixAMute, "Mix A Mute", "Mixer", "mix_a_mute", 0.0, 1.0, 0.0, true, false, true, ParamUnit::kBoolOnOff},
    {kParamMixASolo, "Mix A Solo", "Mixer", "mix_a_solo", 0.0, 1.0, 0.0, true, false, true, ParamUnit::kBoolOnOff},
    {kParamMixBLevelDb, "Mix B Level", "Mixer", "mix_b_level_db", -60.0, 12.0, 0.0, false, false, true, ParamUnit::kDecibels},
    {kParamMixBPan, "Mix B Pan", "Mixer", "mix_b_pan", -100.0, 100.0, 100.0, false, false, true, ParamUnit::kPan},
    {kParamMixBDelayMs, "Mix B Delay", "Mixer", "mix_b_delay_ms", 0.0, 40.0, 0.0, false, false, true, ParamUnit::kMilliseconds},
    {kParamMixBPhase, "Mix B Phase", "Mixer", "mix_b_phase", 0.0, 1.0, 0.0, true, false, true, ParamUnit::kCabPhase},
    {kParamMixBMute, "Mix B Mute", "Mixer", "mix_b_mute", 0.0, 1.0, 0.0, true, false, true, ParamUnit::kBoolOnOff},
    {kParamMixBSolo, "Mix B Solo", "Mixer", "mix_b_solo", 0.0, 1.0, 0.0, true, false, true, ParamUnit::kBoolOnOff},
    {kParamMixFaderLink, "Mix Fader Link", "Mixer", "mix_fader_link", 0.0, 1.0, 0.0, true, false, true, ParamUnit::kBoolOnOff},
    {kParamMixMonoCheck, "Mix Mono Check", "Mixer", "mix_mono_check", 0.0, 1.0, 0.0, true, false, true, ParamUnit::kBoolOnOff},
    {kParamMixBlend, "Mix Blend", "Mixer", "mix_blend", 0.0, 100.0, 50.0, false, false, true, ParamUnit::kPercent},
}};

inline constexpr int find_param_index(clap_id id) noexcept {
  for (size_t i = 0; i < kParamCount; ++i) {
    if (kParamDescs[i].id == id) {
      return static_cast<int>(i);
    }
  }
  return -1;
}

inline double clamp_param_value(const ParamDesc& desc, double v) noexcept {
  if (!std::isfinite(v)) {
    return desc.default_val;
  }
  const double clamped = std::clamp(v, desc.min_val, desc.max_val);
  if (desc.is_stepped) {
    return std::floor(clamped + 0.5);
  }
  return clamped;
}

inline constexpr bool param_is_bipolar_center_zero(clap_id id) noexcept {
  return id == kParamInputGainDb || id == kParamOutGainDb ||
         id == kParamCompLevelDb || id == kParamDriveLevelDb ||
         id == kParamDriveBrightDb || id == kParamAmpMasterDb ||
         id == kParamEqLevelDb || id == kParamFuzzLevelDb ||
         id == kParamTremoloLevelDb || id == kParamSwellLevelDb ||
         id == kParamNamPedalInput || id == kParamNamPedalBassDb ||
         id == kParamNamPedalTrebleDb || id == kParamNamPedalLevelDb ||
         id == kParamUtilGainDb || id == kParamTransposeSt ||
         id == kParamExtFxInputDb || id == kParamExtFxOutputDb ||
         id == kParamMixAPan || id == kParamMixBPan;
}

inline double param_value_to_ui_norm(const ParamDesc& d, double v, bool center_zero) noexcept {
  if (center_zero) {
    if (v >= 0.0) {
      return 0.5 + 0.5 * std::clamp(v / std::max(0.001, d.max_val), 0.0, 1.0);
    }
    return 0.5 - 0.5 * std::clamp(std::abs(v) / std::max(0.001, std::abs(d.min_val)), 0.0, 1.0);
  }
  if ((d.id == kParamReverbDecaySec || d.id == kParamGateReleaseMs) &&
      d.min_val > 0.0 && d.max_val > d.min_val) {
    const double cv = std::clamp(v, d.min_val, d.max_val);
    return std::clamp(std::log(cv / d.min_val) / std::log(d.max_val / d.min_val), 0.0, 1.0);
  }
  const double span = d.max_val - d.min_val;
  if (span <= 0.0) {
    return 0.0;
  }
  return std::clamp((v - d.min_val) / span, 0.0, 1.0);
}

inline double ui_norm_to_param_value(const ParamDesc& d, double n, bool center_zero) noexcept {
  const double t = std::clamp(n, 0.0, 1.0);
  double v = 0.0;
  if (center_zero) {
    v = (t >= 0.5) ? ((t - 0.5) * 2.0 * d.max_val) : ((0.5 - t) * 2.0 * d.min_val);
  } else if ((d.id == kParamReverbDecaySec || d.id == kParamGateReleaseMs) &&
             d.min_val > 0.0 && d.max_val > d.min_val) {
    v = d.min_val * std::pow(d.max_val / d.min_val, t);
  } else {
    v = d.min_val + t * (d.max_val - d.min_val);
  }
  return clamp_param_value(d, v);
}

struct SimpleDriveMacroResult {
  bool enable = false;
  double drive_amount = 0.0;
  double drive_level_db = 0.0;
};

inline SimpleDriveMacroResult simple_drive_macro_to_params(double macro_pct) noexcept {
  const double m = std::clamp(macro_pct, 0.0, 100.0);
  if (m <= 0.5) {
    return {false, 0.0, 0.0};
  }
  if (m <= 45.0) {
    const double t = std::clamp(m / 45.0, 0.0, 1.0);
    return {true, 0.0, 6.0 * t};
  }
  const double u = std::clamp((m - 45.0) / 55.0, 0.0, 1.0);
  return {true, 1.0 + u * 99.0, 6.0 - u * 5.0};
}

inline double params_to_simple_drive_macro(bool drive_enable,
                                           double drive_amount,
                                           double drive_level_db) noexcept {
  if (!drive_enable) {
    return 0.0;
  }
  if (drive_amount <= 0.5) {
    const double t = std::clamp(drive_level_db / 6.0, 0.0, 1.0);
    return std::clamp(1.0 + t * 44.0, 1.0, 45.0);
  }
  const double u = std::clamp((drive_amount - 1.0) / 99.0, 0.0, 1.0);
  return std::clamp(46.0 + u * 54.0, 46.0, 100.0);
}

}  // namespace rt_amp
