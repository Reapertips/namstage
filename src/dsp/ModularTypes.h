#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>

namespace rt_amp::dsp {

inline constexpr size_t kMaxFxSlots = 32;
inline constexpr size_t kMaxChainItems = kMaxFxSlots + 2;  // 32 FX + Amp + Cab
inline constexpr size_t kMaxSlotParams = 32;
inline constexpr size_t kMaxSlotToggles = 4;

enum class NamFormat : uint8_t {
  kNone = 0,
  kA1 = 1,
  kA2 = 2,
  kA2Lite = 3,
};

enum class ModuleType : uint8_t {
  kComp = 0,
  kSwell = 1,
  kDrive = 2,
  kFuzz = 3,
  kAmp = 4,
  kCab = 5,
  kPhaser = 6,
  kChorus = 7,
  kFlanger = 8,
  kTremolo = 9,
  kOctaver = 10,
  kAutoWah = 11,
  kDelay = 12,
  kReverb = 13,
  kEq = 14,
  kUtility = 15,
  kNamPedal = 16,
  kExternalFx = 17,
  kWidener = 18,
  kTape = 19,
  kSynth = 20,
  kBassDriver = 21,
  kMultibandDrive = 22,
  kRotary = 23,
  kCount = 24,
};

enum class ModuleCat : uint8_t {
  kDynamics = 0,
  kDrive = 1,
  kCore = 2,
  kMod = 3,
  kPitch = 4,
  kTime = 5,
  kUtility = 6,
};

enum class CardSize : uint8_t {
  kSmall = 0,   // 372 px (Comp, NAM Pedal)
  kMedium = 1,  // 460 px (4-5 knobs)
  kLarge = 2,   // 488 px (6 knobs / 6-Band EQ)
  kXLarge = 3,  // 584 px (Dual Cab)
};

// Parameter indices within ChainSlotState::params[] for each ModuleType.
namespace slot_param {
// kComp
inline constexpr size_t kCompAmount = 0;
inline constexpr size_t kCompMix = 1;
inline constexpr size_t kCompLevelDb = 2;
inline constexpr size_t kCompAttack = 3;
inline constexpr size_t kCompModel = 4;

// kSwell
inline constexpr size_t kSwellRiseMs = 0;
inline constexpr size_t kSwellSens = 1;
inline constexpr size_t kSwellDepth = 2;    // Release ms (40..1200)
inline constexpr size_t kSwellReleaseMs = 2;
inline constexpr size_t kSwellLevelDb = 3;

// kDrive
inline constexpr size_t kDriveAmount = 0;
inline constexpr size_t kDriveTone = 1;
inline constexpr size_t kDriveLevelDb = 2;
inline constexpr size_t kDriveAttack = 3;
inline constexpr size_t kDriveBrightDb = 4;
inline constexpr size_t kDriveNamTightHz = 5;

// kFuzz
inline constexpr size_t kFuzzSustain = 0;
inline constexpr size_t kFuzzTone = 1;
inline constexpr size_t kFuzzBias = 2;
inline constexpr size_t kFuzzLevelDb = 3;
inline constexpr size_t kFuzzNamMix = 4;
// kFuzz toggle[0] = Mid Push

// kAmp
inline constexpr size_t kAmpGain = 0;
inline constexpr size_t kAmpBass = 1;
inline constexpr size_t kAmpMid = 2;
inline constexpr size_t kAmpTreble = 3;
inline constexpr size_t kAmpTight = 4;
inline constexpr size_t kAmpPresence = 5;
inline constexpr size_t kAmpMasterDb = 6;

// kCab
inline constexpr size_t kCabBlend = 0;
inline constexpr size_t kCabLowCutHz = 1;
inline constexpr size_t kCabHiCutHz = 2;
inline constexpr size_t kCabRoom = 3;
inline constexpr size_t kCabLevelDb = 4;
// kCab toggles: [0] = Align, [1] = Phase B, [2] = Cab B Enabled

// kPhaser
inline constexpr size_t kPhaserRateHz = 0;
inline constexpr size_t kPhaserDepth = 1;
inline constexpr size_t kPhaserFeedback = 2;
inline constexpr size_t kPhaserCenterHz = 3;
inline constexpr size_t kPhaserMix = 4;
inline constexpr size_t kPhaserSyncDiv = 5;
// kPhaser seg: 0=4-Stg, 1=6-Stg, 2=12-Stg, 3=Vibe; toggle[0]=Sync

// kChorus
inline constexpr size_t kChorusRateHz = 0;
inline constexpr size_t kChorusDepth = 1;
inline constexpr size_t kChorusMix = 2;
inline constexpr size_t kChorusTone = 3;
inline constexpr size_t kChorusWidth = 4;
inline constexpr size_t kChorusSyncDiv = 5;
// kChorus toggle[0]=Sync

// kFlanger
inline constexpr size_t kFlangerRateHz = 0;
inline constexpr size_t kFlangerDepth = 1;
inline constexpr size_t kFlangerRegen = 2;
inline constexpr size_t kFlangerManual = 3;
inline constexpr size_t kFlangerMix = 4;
inline constexpr size_t kFlangerSyncDiv = 5;
// kFlanger toggles: [0]=Sync, [1]=Invert

// kTremolo
inline constexpr size_t kTremoloRateHz = 0;
inline constexpr size_t kTremoloDepth = 1;
inline constexpr size_t kTremoloShape = 2;
inline constexpr size_t kTremoloLevelDb = 3;
inline constexpr size_t kTremoloSyncDiv = 4;

// kOctaver
inline constexpr size_t kOctaverDry = 0;
inline constexpr size_t kOctaverSub1 = 1;
inline constexpr size_t kOctaverOct1 = 2;
inline constexpr size_t kOctaverTone = 3;
inline constexpr size_t kOctaverMix = 4;
// kOctaver seg: 0=Poly, 1=Mono, 2=Detune

// kAutoWah
inline constexpr size_t kWahSens = 0;
inline constexpr size_t kWahFreqHz = 1;
inline constexpr size_t kWahResonance = 2;
inline constexpr size_t kWahMix = 3;

// kDelay
inline constexpr size_t kDelayMix = 0;
inline constexpr size_t kDelayTimeMs = 1;
inline constexpr size_t kDelayFeedback = 2;
inline constexpr size_t kDelayMod = 3;
inline constexpr size_t kDelayLowCutHz = 4;
inline constexpr size_t kDelayHiCutHz = 5;
inline constexpr size_t kDelaySyncDiv = 6;
inline constexpr size_t kDelayTimeRMs = 7;
inline constexpr size_t kDelaySyncDivR = 8;
// kDelay toggles: [0]=Sync, [1]=Ping-Pong, [2]=Duck (trails always on)

// kReverb
inline constexpr size_t kReverbMix = 0;
inline constexpr size_t kReverbDecaySec = 1;
inline constexpr size_t kReverbSize = 2;
inline constexpr size_t kReverbPreDelayMs = 3;
inline constexpr size_t kReverbLowCutHz = 4;
inline constexpr size_t kReverbHiCutHz = 5;
inline constexpr size_t kReverbDamp = 6;
inline constexpr size_t kReverbCharacter = 7;
// kReverb seg: 0=DSP (algorithmic), 1=IR (custom stereo WAV IR)
// kReverb toggles: [0]=Freeze, [1]=Parallel, [2]=Duck (trails always on)

// kEq
inline constexpr size_t kEqBand0 = 0;
inline constexpr size_t kEqBand1 = 1;
inline constexpr size_t kEqBand2 = 2;
inline constexpr size_t kEqBand3 = 3;
inline constexpr size_t kEqBand4 = 4;
inline constexpr size_t kEqBand5 = 5;
inline constexpr size_t kEqLevelDb = 6;
inline constexpr size_t kEqNotch0Freq = 7;
inline constexpr size_t kEqNotch0Cut = 8;
inline constexpr size_t kEqNotch1Freq = 9;
inline constexpr size_t kEqNotch1Cut = 10;
inline constexpr size_t kEqNotch2Freq = 11;
inline constexpr size_t kEqNotch2Cut = 12;
inline constexpr size_t kEqChugAmount = 13;
inline constexpr size_t kEqNotch0Q = 14;
inline constexpr size_t kEqNotch1Q = 15;
inline constexpr size_t kEqNotch2Q = 16;
inline constexpr size_t kEqMidBand0 = 17;
inline constexpr size_t kEqMidBand1 = 18;
inline constexpr size_t kEqMidBand2 = 19;
inline constexpr size_t kEqMidBand3 = 20;
inline constexpr size_t kEqMidBand4 = 21;
inline constexpr size_t kEqMidBand5 = 22;
inline constexpr size_t kEqSideBand0 = 23;
inline constexpr size_t kEqSideBand1 = 24;
inline constexpr size_t kEqSideBand2 = 25;
inline constexpr size_t kEqSideBand3 = 26;
inline constexpr size_t kEqSideBand4 = 27;
inline constexpr size_t kEqSideBand5 = 28;
// kEq toggles: [0..2] = Notch 1..3 Enabled; params[13] = Chug Tamer Amount (0..100%); params[14..16] = Notch 1..3 Q; params[17..22] = Mid bands; params[23..28] = Side bands

// kUtility
inline constexpr size_t kUtilGainDb = 0;
inline constexpr size_t kUtilWidth = 1;
inline constexpr size_t kUtilLowCutHz = 2;
inline constexpr size_t kUtilHiCutHz = 3;
// kUtility toggles: [0]=Phase, [1]=Mono

// kNamPedal
inline constexpr size_t kNamPedalInputDb = 0;
inline constexpr size_t kNamPedalBassDb = 1;
inline constexpr size_t kNamPedalTrebleDb = 2;
inline constexpr size_t kNamPedalMixPct = 3;
inline constexpr size_t kNamPedalLevelDb = 4;

// kExternalFx
inline constexpr size_t kExtFxInputDb = 0;
inline constexpr size_t kExtFxMixPct = 1;
inline constexpr size_t kExtFxOutputDb = 2;
inline constexpr size_t kExtFxQuick0 = 3;
inline constexpr size_t kExtFxQuick1 = 4;
inline constexpr size_t kExtFxQuick2 = 5;
inline constexpr size_t kExtFxQuick3 = 6;
inline constexpr size_t kExtFxQuick4 = 7;
inline constexpr size_t kExtFxQuick5 = 8;
// kExternalFx toggles: [0]=Phase

// kWidener
inline constexpr size_t kWidenerWidth = 0;
inline constexpr size_t kWidenerTone = 1;

// kTape (Lo-Fi Tape)
inline constexpr size_t kTapeDrive = 0;
inline constexpr size_t kTapeWarble = 1;
inline constexpr size_t kTapeTone = 2;
inline constexpr size_t kTapeWear = 3;
inline constexpr size_t kTapeMix = 4;
// kTape mode: 0=Reel, 1=Cassette, 2=VHS, 3=Radio; toggle[0]=Stereo

// kSynth (Guitar Synth)
inline constexpr size_t kSynthCutoff = 0;
inline constexpr size_t kSynthReso = 1;
inline constexpr size_t kSynthEnv = 2;
inline constexpr size_t kSynthGlide = 3;
inline constexpr size_t kSynthSub = 4;
inline constexpr size_t kSynthMix = 5;
// kSynth mode: 0=Mono Lead, 1=8-Bit, 2=Sub Bass, 3=Super Saw, 4=Fifths, 5=Poly Synth; toggle[0]=Wide

// kBassDriver (Bass Driver DI)
inline constexpr size_t kBassDriverDrive = 0;
inline constexpr size_t kBassDriverBass = 1;
inline constexpr size_t kBassDriverTreble = 2;
inline constexpr size_t kBassDriverPresence = 3;
inline constexpr size_t kBassDriverBlend = 4;
inline constexpr size_t kBassDriverLevel = 5;
inline constexpr size_t kBassDriverInputDb = 6;
inline constexpr size_t kBassDriverOutputDb = 7;

// kMultibandDrive (Multiband Drive)
inline constexpr size_t kMbDriveXover1Hz = 0;
inline constexpr size_t kMbDriveXover2Hz = 1;
inline constexpr size_t kMbDriveB1Drive = 2;
inline constexpr size_t kMbDriveB1Mode = 3;
inline constexpr size_t kMbDriveB1Bias = 4;
inline constexpr size_t kMbDriveB1OutDb = 5;
inline constexpr size_t kMbDriveB1Mix = 6;
inline constexpr size_t kMbDriveB2Drive = 7;
inline constexpr size_t kMbDriveB2Mode = 8;
inline constexpr size_t kMbDriveB2Bias = 9;
inline constexpr size_t kMbDriveB2OutDb = 10;
inline constexpr size_t kMbDriveB2Mix = 11;
inline constexpr size_t kMbDriveB3Drive = 12;
inline constexpr size_t kMbDriveB3Mode = 13;
inline constexpr size_t kMbDriveB3Bias = 14;
inline constexpr size_t kMbDriveB3OutDb = 15;
inline constexpr size_t kMbDriveB3Mix = 16;
inline constexpr size_t kMbDriveMasterOutDb = 17;
inline constexpr size_t kMbDriveMasterMix = 18;
// kMultibandDrive seg: 0=1 Band, 1=2 Bands, 2=3 Bands; toggle[0]=Safe

// kRotary (Leslie 122 / Strymon Lex style stereo rotary speaker)
inline constexpr size_t kRotarySpeedHz = 0;
inline constexpr size_t kRotaryDrive = 1;
inline constexpr size_t kRotaryHorn = 2;
inline constexpr size_t kRotaryMix = 3;
// kRotary mode: 0=Classic 122, 1=Bright Horn, 2=Stereo Wide; toggles: [0]=Fast, [1]=Brake
}  // namespace slot_param

struct ModuleKnobDesc {
  const char* key = "";
  const char* label = "";
  const char* unit = "";
  double min_val = 0.0;
  double max_val = 100.0;
  double default_val = 0.0;
  bool bipolar = false;
  bool log_taper = false;
  uint8_t decimals = 0;
};

struct ModuleTypeDesc {
  ModuleType type = ModuleType::kComp;
  const char* json_type = "";
  const char* name = "";
  ModuleCat category = ModuleCat::kDynamics;
  CardSize card_size = CardSize::kMedium;
  bool is_core = false;
  bool default_pre = true;
  uint8_t visible_knob_count = 0;
  uint8_t total_param_count = 0;
  std::array<ModuleKnobDesc, kMaxSlotParams> params{};
  uint8_t mode_count = 0;
  std::array<const char*, 8> modes{};
  uint8_t seg_count = 0;
  std::array<const char*, 4> seg_options{};
  uint8_t toggle_count = 0;
  std::array<const char*, kMaxSlotToggles> toggle_labels{};
  std::array<bool, kMaxSlotToggles> toggle_defaults{};
  int macro_knob_index = 0;
};

inline constexpr bool is_core_module(ModuleType type) noexcept {
  return type == ModuleType::kAmp || type == ModuleType::kCab;
}

inline constexpr bool is_fx_module(ModuleType type) noexcept {
  return static_cast<size_t>(type) < static_cast<size_t>(ModuleType::kCount) && !is_core_module(type);
}

inline const ModuleTypeDesc& module_desc(ModuleType type) noexcept {
  static const std::array<ModuleTypeDesc, static_cast<size_t>(ModuleType::kCount)> kDescs = [] {
    std::array<ModuleTypeDesc, static_cast<size_t>(ModuleType::kCount)> d{};

    // 0: Comp
    d[0] = {ModuleType::kComp, "comp", "Comp", ModuleCat::kDynamics, CardSize::kSmall, false, true, 3, 5,
            {ModuleKnobDesc{"comp", "Comp", "%", 0.0, 100.0, 28.0, false, false, 0},
             ModuleKnobDesc{"mix", "Mix", "%", 0.0, 100.0, 100.0, false, false, 0},
             ModuleKnobDesc{"level", "Level", "dB", -12.0, 12.0, 0.0, true, false, 1},
             ModuleKnobDesc{"attack", "Attack", "", 0.0, 2.0, 1.0, false, false, 0},
             ModuleKnobDesc{"model", "Model", "", 0.0, 3.0, 1.0, false, false, 0}},
            0, {}, 2, {"Smooth", "Snappy"}, 0, {}, {false, false, false}, 0};

    // 1: Auto-Swell (Post-Cab by default; Attack ms, Sens %, Release ms, Level dB)
    d[1] = {ModuleType::kSwell, "swell", "Swell", ModuleCat::kDynamics, CardSize::kMedium, false, false, 4, 4,
            {ModuleKnobDesc{"attack", "Attack", "ms", 40.0, 1200.0, 420.0, false, true, 0},
             ModuleKnobDesc{"sens", "Sens", "%", 0.0, 100.0, 58.0, false, false, 0},
             ModuleKnobDesc{"release", "Release", "ms", 40.0, 1200.0, 320.0, false, true, 0},
             ModuleKnobDesc{"level", "Level", "dB", -12.0, 12.0, 0.0, true, false, 1}},
            3, {"Violin", "Slow Pad", "Rev Gate"}, 0, {}, 0, {}, {false, false, false}, 0};

    // 2: Drive (5 distinct 8x DSP circuits + NAM mode with Input/Tight/Tone/Level)
    d[2] = {ModuleType::kDrive, "drive", "Drive", ModuleCat::kDrive, CardSize::kMedium, false, true, 5, 6,
            {ModuleKnobDesc{"drive", "Drive", "%", 0.0, 100.0, 16.0, false, false, 0},
             ModuleKnobDesc{"tone", "Tone", "%", 0.0, 100.0, 50.0, true, false, 0},
             ModuleKnobDesc{"level", "Level", "dB", -12.0, 18.0, 0.0, true, false, 1},
             ModuleKnobDesc{"attack", "Attack", "atk", 0.0, 5.0, 4.0, false, false, 0},
             ModuleKnobDesc{"bright", "Bright", "dB", -6.0, 6.0, 0.0, true, false, 1},
             ModuleKnobDesc{"namTight", "Tight", "Hz", 0.0, 300.0, 0.0, false, false, 0}},
            5, {"Green 808", "Mythic Clean", "Rodent Dist", "Blues Warm", "Tight Boost"}, 2, {"DSP", "NAM"},
            0, {}, {false, false, false}, 0};

    // 3: Fuzz (DSP 4 modes + MIT NAM 3 modes via Engine seg + model stepper)
    d[3] = {ModuleType::kFuzz, "fuzz", "Fuzz", ModuleCat::kDrive, CardSize::kMedium, false, true, 4, 5,
            {ModuleKnobDesc{"sustain", "Sustain", "%", 0.0, 100.0, 74.0, false, false, 0},
             ModuleKnobDesc{"tone", "Tone", "%", 0.0, 100.0, 56.0, false, false, 0},
             ModuleKnobDesc{"bias", "Bias", "%", 0.0, 100.0, 48.0, false, false, 0},
             ModuleKnobDesc{"level", "Level", "dB", -12.0, 12.0, 0.0, true, false, 1},
             ModuleKnobDesc{"mix", "Mix", "%", 0.0, 100.0, 100.0, false, false, 0}},
            7, {"Big Pi Fuzz", "Germanium Face", "Octave Fuzz", "Velcro Gate",
                "Brit Bender", "Honey Buzz", "Atomic Fuzz"},
            2, {"DSP", "NAM"}, 1, {"Mid Push"}, {false, false, false}, 0};

    // 4: Amp (Core left: Option B — Gain, Tight, Master + Bass, Mid, Treble, Presence)
    d[4] = {ModuleType::kAmp, "amp", "Amp", ModuleCat::kCore, CardSize::kLarge, true, false, 7, 7,
            {ModuleKnobDesc{"gain", "Gain", "%", 0.0, 100.0, 50.0, false, false, 0},
             ModuleKnobDesc{"bass", "Bass", "10", 0.0, 10.0, 5.0, false, false, 1},
             ModuleKnobDesc{"mid", "Mid", "10", 0.0, 10.0, 5.0, false, false, 1},
             ModuleKnobDesc{"treble", "Treble", "10", 0.0, 10.0, 5.0, false, false, 1},
             ModuleKnobDesc{"tight", "Tight", "%", 0.0, 100.0, 0.0, false, false, 0},
             ModuleKnobDesc{"presence", "Presence", "10", 0.0, 10.0, 5.0, false, false, 1},
             ModuleKnobDesc{"master", "Master", "dB", -12.0, 12.0, 0.0, true, false, 1}},
            0, {}, 0, {}, 0, {}, {false, false, false}, 0};

    // 5: Cab (Core right: Single IR by default, Cab B toggle[2]=false)
    d[5] = {ModuleType::kCab, "cab", "Cab", ModuleCat::kCore, CardSize::kXLarge, true, false, 5, 5,
            {ModuleKnobDesc{"blend", "Mix A/B", "%", 0.0, 100.0, 35.0, true, false, 0},
             ModuleKnobDesc{"lowCut", "Low Cut", "Hz", 20.0, 240.0, 20.0, false, true, 0},
             ModuleKnobDesc{"hiCut", "Hi Cut", "kHz", 4000.0, 20000.0, 20000.0, false, true, 1},
             ModuleKnobDesc{"room", "Room", "%", 0.0, 100.0, 0.0, false, false, 0},
             ModuleKnobDesc{"level", "Level", "dB", -18.0, 12.0, 0.0, true, false, 1}},
            0, {}, 0, {}, 3, {"Align", "Phase B", "Cab B"}, {true, false, false}, 0};

    // 6: Phaser (Pre-Amp by default; 5 curated modes + 4-Stg | 6-Stg | 12-Stg | Vibe, Sync OFF default, Mix 85%)
    d[6] = {ModuleType::kPhaser, "phaser", "Phaser", ModuleCat::kMod, CardSize::kMedium, false, true, 5, 6,
            {ModuleKnobDesc{"rate", "Rate", "Hz", 0.05, 6.0, 0.45, false, true, 2},
             ModuleKnobDesc{"depth", "Depth", "%", 0.0, 100.0, 65.0, false, false, 0},
             ModuleKnobDesc{"feedback", "Feedback", "%", 0.0, 90.0, 40.0, false, false, 0},
             ModuleKnobDesc{"center", "Center", "Hz", 150.0, 3000.0, 720.0, false, true, 0},
             ModuleKnobDesc{"mix", "Mix", "%", 0.0, 100.0, 85.0, false, false, 0},
             ModuleKnobDesc{"syncDiv", "Sync", "div", 1.0, 10.0, 5.0, false, false, 0}},
            5, {"Vintage 90", "Chewy 4-Stg", "Studio 6-Stg", "Dual 12-Stg", "Optical Vibe"},
            4, {"4-Stg", "6-Stg", "12-Stg", "Vibe"}, 1, {"Sync"}, {true, false, false}, 4};

    // 7: Chorus (Post-Cab by default; Sync optional, 120 Hz wet HPF)
    d[7] = {ModuleType::kChorus, "chorus", "Chorus", ModuleCat::kMod, CardSize::kMedium, false, false, 5, 6,
            {ModuleKnobDesc{"rate", "Rate", "Hz", 0.1, 5.0, 0.8, false, true, 2},
             ModuleKnobDesc{"depth", "Depth", "%", 0.0, 100.0, 52.0, false, false, 0},
             ModuleKnobDesc{"mix", "Mix", "%", 0.0, 100.0, 45.0, false, false, 0},
             ModuleKnobDesc{"tone", "Tone", "%", 0.0, 100.0, 64.0, false, false, 0},
             ModuleKnobDesc{"spread", "Width", "%", 0.0, 100.0, 85.0, false, false, 0},
             ModuleKnobDesc{"syncDiv", "Sync", "div", 1.0, 10.0, 5.0, false, false, 0}},
            4, {"Analog BBD", "Studio Dim", "Tri-Chorus", "Vibrato"},
            0, {}, 1, {"Sync"}, {true, false, false}, 2};

    // 8: Flanger (Post-Cab by default; 4 modes, Manual 0.15..5.0 ms, Feedback, Sync + Invert, Mix 85%)
    d[8] = {ModuleType::kFlanger, "flanger", "Flanger", ModuleCat::kMod, CardSize::kMedium, false, false, 5, 6,
            {ModuleKnobDesc{"rate", "Rate", "Hz", 0.05, 4.0, 0.35, false, true, 2},
             ModuleKnobDesc{"depth", "Depth", "%", 0.0, 100.0, 62.0, false, false, 0},
             ModuleKnobDesc{"feedback", "Feedback", "%", 0.0, 95.0, 45.0, false, false, 0},
             ModuleKnobDesc{"manual", "Manual", "ms", 0.15, 5.0, 1.4, false, true, 2},
             ModuleKnobDesc{"mix", "Mix", "%", 0.0, 100.0, 85.0, false, false, 0},
             ModuleKnobDesc{"syncDiv", "Sync", "div", 1.0, 10.0, 5.0, false, false, 0}},
            4, {"Classic Jet", "Chime Flanger", "Tape Zero", "Liquid Mist"},
            0, {}, 2, {"Sync", "Invert"}, {true, false, false}, 4};

    // 9: Tremolo (Post-Cab by default; Sync OFF default, Level 0.0 dB unity)
    d[9] = {ModuleType::kTremolo, "tremolo", "Tremolo", ModuleCat::kMod, CardSize::kMedium, false, false, 4, 5,
            {ModuleKnobDesc{"rate", "Rate", "Hz", 0.5, 14.0, 3.6, false, true, 2},
             ModuleKnobDesc{"depth", "Depth", "%", 0.0, 100.0, 65.0, false, false, 0},
             ModuleKnobDesc{"shape", "Shape", "%", 0.0, 100.0, 35.0, false, false, 0},
             ModuleKnobDesc{"level", "Level", "dB", -6.0, 6.0, 0.0, true, false, 1},
             ModuleKnobDesc{"syncDiv", "Sync", "div", 1.0, 12.0, 5.0, false, false, 0}},
            4, {"Optical", "Harmonic", "Chopper", "Auto-Pan"},
            0, {}, 1, {"Sync"}, {true, false, false}, 1};

    // 10: Octaver (4 visible knobs: Dry, Sub -1, Oct +1, Tone; Detune maps to Cents/Spread/Tone/Mix)
    d[10] = {ModuleType::kOctaver, "octaver", "Octaver", ModuleCat::kPitch, CardSize::kMedium, false, true, 4, 5,
             {ModuleKnobDesc{"dry", "Dry", "%", 0.0, 100.0, 100.0, false, false, 0},
              ModuleKnobDesc{"sub1", "Sub -1", "%", 0.0, 100.0, 65.0, false, false, 0},
              ModuleKnobDesc{"oct1", "Oct +1", "%", 0.0, 100.0, 40.0, false, false, 0},
              ModuleKnobDesc{"tone", "Tone", "%", 0.0, 100.0, 62.0, false, false, 0},
              ModuleKnobDesc{"mix", "Mix", "%", 0.0, 100.0, 100.0, false, false, 0}},
             0, {}, 3, {"Poly", "Mono", "Detune"}, 0, {}, {false, false, false}, 1};

    // 11: Auto-Wah (Peak (Q), live SWEEP bar)
    d[11] = {ModuleType::kAutoWah, "wah", "Auto-Wah", ModuleCat::kPitch, CardSize::kMedium, false, true, 4, 4,
             {ModuleKnobDesc{"sens", "Sens", "%", 0.0, 100.0, 62.0, false, false, 0},
              ModuleKnobDesc{"freq", "Freq", "Hz", 120.0, 2400.0, 480.0, false, true, 0},
              ModuleKnobDesc{"peak", "Peak (Q)", "%", 0.0, 100.0, 55.0, false, false, 0},
              ModuleKnobDesc{"mix", "Mix", "%", 0.0, 100.0, 85.0, false, false, 0}},
             4, {"Env Up", "Env Down", "Cocked Wah", "LFO"}, 0, {}, 0, {}, {false, false, false}, 0};

    // 12: Delay
    d[12] = {ModuleType::kDelay, "delay", "Delay", ModuleCat::kTime, CardSize::kLarge, false, false, 6, 9,
             {ModuleKnobDesc{"mix", "Mix", "%", 0.0, 100.0, 28.0, false, false, 0},
              ModuleKnobDesc{"time", "Time", "ms", 40.0, 2000.0, 350.0, false, true, 0},
              ModuleKnobDesc{"feedback", "Feedback", "%", 0.0, 95.0, 30.0, false, false, 0},
              ModuleKnobDesc{"mod", "Mod", "%", 0.0, 100.0, 18.0, false, false, 0},
              ModuleKnobDesc{"lowCut", "Low Cut", "Hz", 20.0, 1000.0, 200.0, false, true, 0},
              ModuleKnobDesc{"hiCut", "Hi Cut", "kHz", 1000.0, 20000.0, 6500.0, false, true, 1},
              ModuleKnobDesc{"syncDiv", "Sync", "div", 0.0, 14.0, 4.0, false, false, 0},
              ModuleKnobDesc{"timeR", "Time R", "ms", 40.0, 2000.0, 262.5, false, true, 0},
              ModuleKnobDesc{"syncDivR", "Sync R", "div", 0.0, 14.0, 5.0, false, false, 0}},
             5, {"Digital", "Tape", "Analog", "Dual Tap", "Reverse"},
             0, {}, 3, {"Sync", "Ping-Pong", "Duck"}, {true, true, false}, 0};

    // 13: Reverb
    d[13] = {ModuleType::kReverb, "reverb", "Reverb", ModuleCat::kTime, CardSize::kLarge, false, false, 6, 8,
             {ModuleKnobDesc{"mix", "Mix", "%", 0.0, 100.0, 26.0, false, false, 0},
              ModuleKnobDesc{"decay", "Decay", "s", 0.2, 16.0, 1.6, false, true, 2},
              ModuleKnobDesc{"size", "Size", "%", 0.0, 100.0, 30.0, false, false, 0},
              ModuleKnobDesc{"predelay", "Pre-Delay", "ms", 0.0, 250.0, 28.0, false, false, 0},
              ModuleKnobDesc{"lowCut", "Low Cut", "Hz", 20.0, 1000.0, 220.0, false, true, 0},
              ModuleKnobDesc{"hiCut", "Hi Cut", "kHz", 1000.0, 20000.0, 9500.0, false, true, 1},
              ModuleKnobDesc{"damp", "Damp", "%", 0.0, 100.0, 48.0, false, false, 0},
              ModuleKnobDesc{"character", "Character", "%", 0.0, 100.0, 55.0, false, false, 0}},
             7, {"Room", "Plate", "Hall", "Spring", "Shimmer", "Bloom", "Cloud"},
             2, {"DSP", "IR"}, 3, {"Freeze", "Parallel", "Duck"}, {false, false, false}, 0};

    // 14: 6-Band EQ (3 simultaneous layers: Stereo + Mid + Side +-12 dB + Level + Chug Tamer + 3 Notches)
    d[14] = {ModuleType::kEq, "eq", "6-Band EQ", ModuleCat::kUtility, CardSize::kLarge, false, false, 0, 29,
             {ModuleKnobDesc{"b0", "100", "dB", -12.0, 12.0, 0.0, true, false, 1},
              ModuleKnobDesc{"b1", "250", "dB", -12.0, 12.0, 0.0, true, false, 1},
              ModuleKnobDesc{"b2", "650", "dB", -12.0, 12.0, 0.0, true, false, 1},
              ModuleKnobDesc{"b3", "1.6k", "dB", -12.0, 12.0, 0.0, true, false, 1},
              ModuleKnobDesc{"b4", "3.5k", "dB", -12.0, 12.0, 0.0, true, false, 1},
              ModuleKnobDesc{"b5", "8.0k", "dB", -12.0, 12.0, 0.0, true, false, 1},
              ModuleKnobDesc{"level", "Level", "dB", -12.0, 12.0, 0.0, true, false, 1},
              ModuleKnobDesc{"n1Freq", "Freq", "notch_khz", 1200.0, 10000.0, 2800.0, false, true, 0},
              ModuleKnobDesc{"n1Cut", "Cut", "dB", -12.0, 0.0, 0.0, false, false, 1},
              ModuleKnobDesc{"n2Freq", "Freq", "notch_khz", 1200.0, 10000.0, 3950.0, false, true, 0},
              ModuleKnobDesc{"n2Cut", "Cut", "dB", -12.0, 0.0, 0.0, false, false, 1},
              ModuleKnobDesc{"n3Freq", "Freq", "notch_khz", 1200.0, 10000.0, 5800.0, false, true, 0},
              ModuleKnobDesc{"n3Cut", "Cut", "dB", -12.0, 0.0, 0.0, false, false, 1},
              ModuleKnobDesc{"chug", "Chug Tamer", "%", 0.0, 100.0, 0.0, false, false, 0},
              ModuleKnobDesc{"n1Q", "Focus (Q)", "notch_q", 2.5, 18.0, 10.0, false, true, 1},
              ModuleKnobDesc{"n2Q", "Focus (Q)", "notch_q", 2.5, 18.0, 10.0, false, true, 1},
              ModuleKnobDesc{"n3Q", "Focus (Q)", "notch_q", 2.5, 18.0, 10.0, false, true, 1},
              ModuleKnobDesc{"m0", "100", "dB", -12.0, 12.0, 0.0, true, false, 1},
              ModuleKnobDesc{"m1", "250", "dB", -12.0, 12.0, 0.0, true, false, 1},
              ModuleKnobDesc{"m2", "650", "dB", -12.0, 12.0, 0.0, true, false, 1},
              ModuleKnobDesc{"m3", "1.6k", "dB", -12.0, 12.0, 0.0, true, false, 1},
              ModuleKnobDesc{"m4", "3.5k", "dB", -12.0, 12.0, 0.0, true, false, 1},
              ModuleKnobDesc{"m5", "8.0k", "dB", -12.0, 12.0, 0.0, true, false, 1},
              ModuleKnobDesc{"s0", "100", "dB", -12.0, 12.0, 0.0, true, false, 1},
              ModuleKnobDesc{"s1", "250", "dB", -12.0, 12.0, 0.0, true, false, 1},
              ModuleKnobDesc{"s2", "650", "dB", -12.0, 12.0, 0.0, true, false, 1},
              ModuleKnobDesc{"s3", "1.6k", "dB", -12.0, 12.0, 0.0, true, false, 1},
              ModuleKnobDesc{"s4", "3.5k", "dB", -12.0, 12.0, 0.0, true, false, 1},
              ModuleKnobDesc{"s5", "8.0k", "dB", -12.0, 12.0, 0.0, true, false, 1}},
             5, {"Flat", "Tight Rhythm", "Mid Scoop", "Lead Push", "Warm Jazz"},
             3, {"Stereo", "Mid", "Side"}, 3, {"Notch 1", "Notch 2", "Notch 3"}, {true, true, true}, 0};

    // 15: Utility (Post-Cab by default; 100% neutral defaults + Phase + Mono)
    d[15] = {ModuleType::kUtility, "utility", "Utility", ModuleCat::kUtility, CardSize::kMedium, false, false, 4, 4,
             {ModuleKnobDesc{"gain", "Gain", "dB", -24.0, 24.0, 0.0, true, false, 1},
              ModuleKnobDesc{"width", "Width", "%", 0.0, 200.0, 100.0, true, false, 0},
              ModuleKnobDesc{"hp", "Low Cut", "Hz", 20.0, 1200.0, 20.0, false, true, 0},
              ModuleKnobDesc{"lp", "Hi Cut", "kHz", 1200.0, 20000.0, 20000.0, false, true, 1}},
             4, {"Clean", "Mid Boost", "Bright", "Stereo Wide"},
             0, {}, 2, {"Phase", "Mono"}, {false, false, false}, 0};

    // 16: NAM Pedal (All-Terrain standalone user .nam loader: Input, Bass, Treble, Mix, Level + Norm/Phase)
    d[16] = {ModuleType::kNamPedal, "nam_pedal", "NAM Pedal", ModuleCat::kDrive, CardSize::kMedium, false, true, 5, 5,
             {ModuleKnobDesc{"input", "Input", "dB", -18.0, 18.0, 0.0, true, false, 1},
              ModuleKnobDesc{"bass", "Bass", "dB", -6.0, 6.0, 0.0, true, false, 1},
              ModuleKnobDesc{"treble", "Treble", "dB", -6.0, 6.0, 0.0, true, false, 1},
              ModuleKnobDesc{"mix", "Mix", "%", 0.0, 100.0, 100.0, false, false, 0},
              ModuleKnobDesc{"level", "Level", "dB", -18.0, 18.0, 0.0, true, false, 1}},
             0, {}, 0, {}, 2, {"Norm", "Phase"}, {true, false, false}, 0};

    // 17: External FX (VST3 / macOS AU wrapper + 6 Quick Knobs)
#ifdef __APPLE__
    d[17] = {ModuleType::kExternalFx, "ext_fx", "VST3 / AU", ModuleCat::kUtility, CardSize::kMedium, false, false, 3, 9,
#else
    d[17] = {ModuleType::kExternalFx, "ext_fx", "VST3 Plugin", ModuleCat::kUtility, CardSize::kMedium, false, false, 3, 9,
#endif
             {ModuleKnobDesc{"input", "Input", "dB", -18.0, 18.0, 0.0, true, false, 1},
              ModuleKnobDesc{"mix", "Mix", "%", 0.0, 100.0, 100.0, false, false, 0},
              ModuleKnobDesc{"output", "Output", "dB", -18.0, 18.0, 0.0, true, false, 1},
              ModuleKnobDesc{"q1", "Quick 1", "%", 0.0, 100.0, 50.0, false, false, 0},
              ModuleKnobDesc{"q2", "Quick 2", "%", 0.0, 100.0, 50.0, false, false, 0},
              ModuleKnobDesc{"q3", "Quick 3", "%", 0.0, 100.0, 50.0, false, false, 0},
              ModuleKnobDesc{"q4", "Quick 4", "%", 0.0, 100.0, 50.0, false, false, 0},
              ModuleKnobDesc{"q5", "Quick 5", "%", 0.0, 100.0, 50.0, false, false, 0},
              ModuleKnobDesc{"q6", "Quick 6", "%", 0.0, 100.0, 50.0, false, false, 0}},
             0, {}, 0, {}, 1, {"Phase"}, {false, false, false}, 1};

    // 18: Widener (100% mono-compatible psychoacoustic stereo widener — Side-only injection)
    d[18] = {ModuleType::kWidener, "widener", "Widener", ModuleCat::kUtility, CardSize::kMedium, false, false, 2, 2,
             {ModuleKnobDesc{"width", "Width", "%", 0.0, 100.0, 65.0, false, false, 0},
              ModuleKnobDesc{"tone", "Tone", "%", 0.0, 100.0, 50.0, false, false, 0}},
             3, {"Tight", "Wide", "Air"},
             0, {}, 0, {}, {false, false, false}, 0};

    // 19: Lo-Fi Tape (Post-Cab by default; 4 tape/lo-fi modes, 5 knobs + Stereo toggle)
    d[19] = {ModuleType::kTape, "tape", "Lo-Fi Tape", ModuleCat::kTime, CardSize::kMedium, false, false, 5, 5,
             {ModuleKnobDesc{"drive", "Drive", "%", 0.0, 100.0, 35.0, false, false, 0},
              ModuleKnobDesc{"warble", "Warble", "%", 0.0, 100.0, 32.0, false, false, 0},
              ModuleKnobDesc{"tone", "Tone", "%", 0.0, 100.0, 60.0, false, false, 0},
              ModuleKnobDesc{"wear", "Wear", "%", 0.0, 100.0, 25.0, false, false, 0},
              ModuleKnobDesc{"mix", "Mix", "%", 0.0, 100.0, 100.0, false, false, 0}},
             4, {"Reel", "Cassette", "VHS", "Radio"},
             0, {}, 1, {"Stereo"}, {true, false, false}, 0};

    // 20: Guitar Synth (Pre-Amp by default; Overlord-inspired monosynth with 8-Bit Game Boy mode)
    d[20] = {ModuleType::kSynth, "synth", "Guitar Synth", ModuleCat::kPitch, CardSize::kLarge, false, true, 6, 6,
             {ModuleKnobDesc{"cutoff", "Cutoff", "Hz", 80.0, 14000.0, 1600.0, false, true, 0},
              ModuleKnobDesc{"reso", "Reso", "%", 0.0, 100.0, 32.0, false, false, 0},
              ModuleKnobDesc{"env", "Env", "%", 0.0, 100.0, 55.0, false, false, 0},
              ModuleKnobDesc{"glide", "Glide", "%", 0.0, 100.0, 0.0, false, false, 0},
              ModuleKnobDesc{"sub", "Sub", "%", 0.0, 100.0, 45.0, false, false, 0},
              ModuleKnobDesc{"mix", "Mix", "%", 0.0, 100.0, 100.0, false, false, 0}},
             6, {"Mono Lead", "8-Bit", "Sub Bass", "Super Saw", "Fifths", "Poly Synth"},
             0, {}, 1, {"Wide"}, {false, false, false}, 0};

    // 21: Bass Driver (Pre-Amp by default; SansAmp-style Bass Driver DI)
    d[21] = {ModuleType::kBassDriver, "bass_driver", "Bass Driver", ModuleCat::kDrive, CardSize::kLarge, false, true, 6, 8,
             {ModuleKnobDesc{"drive", "Drive", "%", 0.0, 100.0, 37.4, false, false, 1},
              ModuleKnobDesc{"bass", "Bass", "%", 0.0, 100.0, 63.3, true, false, 1},
              ModuleKnobDesc{"treble", "Treble", "%", 0.0, 100.0, 64.1, true, false, 1},
              ModuleKnobDesc{"presence", "Presence", "%", 0.0, 100.0, 36.4, false, false, 1},
              ModuleKnobDesc{"blend", "Blend", "%", 0.0, 100.0, 57.2, false, false, 1},
              ModuleKnobDesc{"level", "Level", "%", 0.0, 100.0, 81.4, false, false, 1},
              ModuleKnobDesc{"input", "Input", "dB", -12.0, 12.0, 0.0, true, false, 1},
              ModuleKnobDesc{"output", "Output", "dB", -12.0, 12.0, 0.0, true, false, 1}},
             4, {"Modern Crunch", "Warm DI", "Heavy Grit", "Scooped Pick"},
             0, {}, 0, {}, {false, false, false}, 0};

    // 22: Multiband Drive (1/2/3-band LR4 stereo waveshaper with Safe Mode)
    d[22] = {ModuleType::kMultibandDrive, "multiband_drive", "Multiband Drive", ModuleCat::kDrive, CardSize::kXLarge, false, false, 6, 19,
             {ModuleKnobDesc{"xover1", "Xover 1", "Hz", 20.0, 16000.0, 145.0, false, true, 0},
              ModuleKnobDesc{"xover2", "Xover 2", "Hz", 20.0, 16000.0, 904.0, false, true, 0},
              ModuleKnobDesc{"b1Drive", "Low Drive", "%", 0.0, 100.0, 0.0, false, false, 1},
              ModuleKnobDesc{"b1Mode", "Low Mode", "", 0.0, 8.0, 0.0, false, false, 0},
              ModuleKnobDesc{"b1Bias", "Low Bias", "", -1.0, 1.0, 0.0, true, false, 2},
              ModuleKnobDesc{"b1Out", "Low Out", "dB", -24.0, 24.0, 0.0, true, false, 1},
              ModuleKnobDesc{"b1Mix", "Low Mix", "%", 0.0, 100.0, 100.0, false, false, 0},
              ModuleKnobDesc{"b2Drive", "Mid Drive", "%", 0.0, 100.0, 0.0, false, false, 1},
              ModuleKnobDesc{"b2Mode", "Mid Mode", "", 0.0, 8.0, 0.0, false, false, 0},
              ModuleKnobDesc{"b2Bias", "Mid Bias", "", -1.0, 1.0, 0.0, true, false, 2},
              ModuleKnobDesc{"b2Out", "Mid Out", "dB", -24.0, 24.0, 0.0, true, false, 1},
              ModuleKnobDesc{"b2Mix", "Mid Mix", "%", 0.0, 100.0, 100.0, false, false, 0},
              ModuleKnobDesc{"b3Drive", "High Drive", "%", 0.0, 100.0, 0.0, false, false, 1},
              ModuleKnobDesc{"b3Mode", "High Mode", "", 0.0, 8.0, 0.0, false, false, 0},
              ModuleKnobDesc{"b3Bias", "High Bias", "", -1.0, 1.0, 0.0, true, false, 2},
              ModuleKnobDesc{"b3Out", "High Out", "dB", -24.0, 24.0, 0.0, true, false, 1},
              ModuleKnobDesc{"b3Mix", "High Mix", "%", 0.0, 100.0, 100.0, false, false, 0},
              ModuleKnobDesc{"masterOut", "Output", "dB", -24.0, 24.0, 0.0, true, false, 1},
              ModuleKnobDesc{"masterMix", "Mix", "%", 0.0, 100.0, 100.0, false, false, 0}},
             0, {}, 3, {"1 Band", "2 Bands", "3 Bands"}, 1, {"Safe"}, {true, false, false}, 2};

    // 23: Rotary (Post-Cab by default; Leslie 122 / Strymon Lex style stereo rotary speaker)
    d[23] = {ModuleType::kRotary, "rotary", "Rotary", ModuleCat::kMod, CardSize::kMedium, false, false, 4, 4,
             {ModuleKnobDesc{"speed", "Speed", "Hz", 0.5, 10.0, 5.8, false, true, 1},
              ModuleKnobDesc{"drive", "Drive", "%", 0.0, 100.0, 22.0, false, false, 0},
              ModuleKnobDesc{"horn", "Horn", "%", 0.0, 100.0, 55.0, false, false, 0},
              ModuleKnobDesc{"mix", "Mix", "%", 0.0, 100.0, 85.0, false, false, 0}},
             3, {"Classic 122", "Bright Horn", "Stereo Wide"},
             0, {}, 2, {"Fast", "Brake"}, {false, false, false}, 3};

    return d;
  }();

  const size_t idx = static_cast<size_t>(type);
  return kDescs[(idx < kDescs.size()) ? idx : 0];
}

inline int module_type_from_json(std::string_view s) noexcept {
  for (size_t i = 0; i < static_cast<size_t>(ModuleType::kCount); ++i) {
    const auto t = static_cast<ModuleType>(i);
    if (s == module_desc(t).json_type) {
      return static_cast<int>(i);
    }
  }
  return -1;
}

enum class SharedBus : uint8_t {
  kNone = 0,
  kPreSplit = 1,
  kPostMix = 2,
};

struct ChainSlotState {
  int32_t uid = 0;
  ModuleType type = ModuleType::kComp;
  uint8_t inst_idx = 0;  // 0..15 slot index within that ModuleType's DSP pool
  uint8_t shared_bus = 0;  // 0=chain-local (default), 1=Pre-Split, 2=Post-Mix
  bool enabled = true;
  int32_t mode = 0;
  int32_t seg = 0;
  std::array<bool, kMaxSlotToggles> toggles{};
  int32_t asset_idx = -1;    // Amp index, Cab IR A index, Drive NAM index, or Fuzz NAM index
  int32_t asset_idx_b = -1;  // Cab IR B index
  uint8_t color_idx = 0;     // 0=default family color, 1..6=explicit anodized finish (0..5)
  std::array<double, kMaxSlotParams> params{};
};

inline ChainSlotState make_default_slot(ModuleType type, int32_t uid, uint8_t inst_idx = 0,
                                        bool enabled = true) noexcept {
  ChainSlotState s{};
  s.uid = uid;
  s.type = type;
  s.inst_idx = inst_idx;
  s.enabled = enabled;
  const auto& desc = module_desc(type);
  for (uint8_t i = 0; i < desc.total_param_count && i < kMaxSlotParams; ++i) {
    s.params[i] = desc.params[i].default_val;
  }
  for (uint8_t i = 0; i < kMaxSlotToggles; ++i) {
    s.toggles[i] = desc.toggle_defaults[i];
  }
  if (type == ModuleType::kDelay) {
    s.mode = 2;  // Analog default
  } else if (type == ModuleType::kTremolo) {
    s.mode = 0;  // Optical
  } else if (type == ModuleType::kWidener) {
    s.mode = 1;  // Wide default
  } else if (type == ModuleType::kTape) {
    s.mode = 1;  // Cassette default
  } else if (type == ModuleType::kMultibandDrive) {
    s.seg = 2;  // 3 Bands default
  }
  return s;
}

inline void migrate_legacy_reverb_slot(ChainSlotState& s) noexcept {
  if (s.type != ModuleType::kReverb) return;
  if (s.mode == 7) {
    s.seg = 1;
    s.mode = 0;
  }
  s.seg = std::clamp(s.seg, 0, 1);
  s.mode = std::clamp(s.mode, 0, 6);
}

inline std::string slot_short_subtitle(const ChainSlotState& s) {
  const auto& desc = module_desc(s.type);
  char buf[48]{};
  switch (s.type) {
    case ModuleType::kComp:
      return (s.seg == 1) ? "Snappy" : "Smooth";
    case ModuleType::kDrive: {
      if (s.seg == 1 || s.mode >= 5) {
        if (s.mode == 5) return "Mythic";
        if (s.mode == 6) return "Adapt";
        if (s.mode == 7) return "Mash";
        if (s.mode == 8) return "Valve";
        return "NAM";
      }
      const int m = std::clamp(s.mode, 0, 4);
      static constexpr const char* kD[5] = {"808", "Mythic", "Rodent", "Blues", "Boost"};
      return kD[m];
    }
    case ModuleType::kFuzz: {
      if (s.seg == 1 || s.mode >= 4) {
        if (s.mode == 4) return "Brit";
        if (s.mode == 5) return "Buzz";
        if (s.mode == 6) return "Atomic";
        return "NAM";
      }
      const int m = std::clamp(s.mode, 0, 3);
      static constexpr const char* kF[4] = {"Pi", "Germ", "Octave", "Velcro"};
      return kF[m];
    }
    case ModuleType::kPhaser: {
      const int sg = std::clamp(s.seg, 0, 3);
      static constexpr const char* kPh[4] = {"4-Stg", "6-Stg", "12-Stg", "Vibe"};
      return kPh[sg];
    }
    case ModuleType::kOctaver:
      return (s.seg == 2) ? "Detune" : ((s.seg == 1) ? "Mono" : "Poly");
    case ModuleType::kChorus: {
      const int m = std::clamp(s.mode, 0, 3);
      static constexpr const char* kC[4] = {"Analog", "Dim", "Tri", "Vibrato"};
      return kC[m];
    }
    case ModuleType::kFlanger: {
      const int m = std::clamp(s.mode, 0, 3);
      static constexpr const char* kFl[4] = {"Jet", "Chime", "Tape", "Mist"};
      return kFl[m];
    }
    case ModuleType::kEq: {
      bool has_m = false;
      bool has_s = false;
      for (size_t b = 0; b < 6; ++b) {
        if (std::abs(s.params[slot_param::kEqMidBand0 + b]) > 0.05) has_m = true;
        if (std::abs(s.params[slot_param::kEqSideBand0 + b]) > 0.05) has_s = true;
      }
      if (has_m && has_s) return "M/S";
      if (has_m) return "Mid";
      if (has_s) return "Side";
      return "Graphic";
    }
    case ModuleType::kNamPedal:
      return "Neural";
    case ModuleType::kBassDriver:
      return "DI";
    case ModuleType::kMultibandDrive:
      return (s.seg == 0) ? "1-Band" : ((s.seg == 1) ? "2-Band" : "3-Band");
    case ModuleType::kExternalFx:
      return "VST3 / AU";
    case ModuleType::kUtility: {
      const double g = s.params[slot_param::kUtilGainDb];
      std::snprintf(buf, sizeof(buf), "%+.1f dB", g);
      return buf;
    }
    case ModuleType::kReverb: {
      if (s.seg == 1) return "IR";
      const int m = std::clamp(s.mode, 0, 6);
      return desc.modes[static_cast<size_t>(m)];
    }
    case ModuleType::kDelay:
    case ModuleType::kSwell:
    case ModuleType::kTremolo:
    case ModuleType::kRotary:
    case ModuleType::kAutoWah:
    case ModuleType::kWidener:
    case ModuleType::kTape:
    case ModuleType::kSynth: {
      if (desc.mode_count > 0) {
        const int m = std::clamp(s.mode, 0, static_cast<int>(desc.mode_count) - 1);
        return desc.modes[static_cast<size_t>(m)];
      }
      break;
    }
    default:
      break;
  }
  return desc.name;
}

struct ModularChainSnapshot {
  std::array<ChainSlotState, kMaxChainItems> slots{};
  uint8_t count = 0;
  int32_t next_uid = 1;

  int find_first_index(ModuleType t) const noexcept {
    for (uint8_t i = 0; i < count && i < kMaxChainItems; ++i) {
      if (slots[i].type == t) return static_cast<int>(i);
    }
    return -1;
  }

  int find_index_by_uid(int32_t uid) const noexcept {
    for (uint8_t i = 0; i < count && i < kMaxChainItems; ++i) {
      if (slots[i].uid == uid) return static_cast<int>(i);
    }
    return -1;
  }

  size_t fx_count() const noexcept {
    size_t n = 0;
    for (uint8_t i = 0; i < count && i < kMaxChainItems; ++i) {
      if (!is_core_module(slots[i].type)) ++n;
    }
    return n;
  }

  size_t count_type(ModuleType t) const noexcept {
    size_t n = 0;
    for (uint8_t i = 0; i < count && i < kMaxChainItems; ++i) {
      if (slots[i].type == t) ++n;
    }
    return n;
  }

  size_t shared_count(uint8_t bus) const noexcept {
    size_t n = 0;
    for (uint8_t i = 0; i < count && i < kMaxChainItems; ++i) {
      if (slots[i].shared_bus == bus && !is_core_module(slots[i].type)) ++n;
    }
    return n;
  }

  void normalize_shared_bus_order() noexcept {
    std::array<ChainSlotState, kMaxChainItems> ordered{};
    uint8_t n = 0;
    for (uint8_t target = 0; target < 3; ++target) {
      const uint8_t bus = (target == 0) ? 1u : ((target == 1) ? 0u : 2u);
      for (uint8_t i = 0; i < count && i < kMaxChainItems; ++i) {
        ChainSlotState s = slots[i];
        if (is_core_module(s.type)) s.shared_bus = 0u;
        if (s.shared_bus == bus && n < kMaxChainItems) {
          ordered[n++] = s;
        }
      }
    }
    slots = ordered;
    count = n;
  }

  uint8_t allocate_inst_idx(ModuleType t) const noexcept {
    bool used[kMaxFxSlots]{};
    for (uint8_t i = 0; i < count && i < kMaxChainItems; ++i) {
      if (slots[i].type == t && slots[i].inst_idx < kMaxFxSlots) {
        used[slots[i].inst_idx] = true;
      }
    }
    for (uint8_t k = 0; k < kMaxFxSlots; ++k) {
      if (!used[k]) return k;
    }
    return 0;
  }

  bool is_core_pair_joined() const noexcept {
    const int amp_idx = find_first_index(ModuleType::kAmp);
    const int cab_idx = find_first_index(ModuleType::kCab);
    return amp_idx >= 0 && cab_idx == amp_idx + 1;
  }

  void ensure_valid_core_pair() noexcept {
    // Allow 0 or 1 Amp and 0 or 1 Cab. When both exist, ensure Amp precedes Cab.
    const int amp_idx = find_first_index(ModuleType::kAmp);
    const int cab_idx = find_first_index(ModuleType::kCab);
    int amp_cnt = 0;
    int cab_cnt = 0;
    for (uint8_t i = 0; i < count && i < kMaxChainItems; ++i) {
      if (slots[i].type == ModuleType::kAmp) ++amp_cnt;
      else if (slots[i].type == ModuleType::kCab) ++cab_cnt;
    }
    const bool dup_core = (amp_cnt > 1 || cab_cnt > 1);
    const bool bad_order = (amp_idx >= 0 && cab_idx >= 0 && amp_idx > cab_idx);
    if (!dup_core && !bad_order) {
      return;
    }
    const bool has_amp = (amp_idx >= 0);
    const bool has_cab = (cab_idx >= 0);
    ChainSlotState amp = has_amp ? slots[amp_idx] : ChainSlotState{};
    ChainSlotState cab = has_cab ? slots[cab_idx] : ChainSlotState{};
    std::array<ChainSlotState, kMaxChainItems> clean{};
    uint8_t n = 0;
    bool inserted_core = false;
    for (uint8_t i = 0; i < count && i < kMaxChainItems; ++i) {
      if (slots[i].type == ModuleType::kAmp || slots[i].type == ModuleType::kCab) {
        if (!inserted_core) {
          if (has_amp && n < kMaxChainItems) clean[n++] = amp;
          if (has_cab && n < kMaxChainItems) clean[n++] = cab;
          inserted_core = true;
        }
        continue;
      }
      if (n < kMaxChainItems) {
        clean[n++] = slots[i];
      }
    }
    slots = clean;
    count = n;
  }
};

inline ModularChainSnapshot make_canonical_chain(bool eq_post_fx = true) noexcept {
  ModularChainSnapshot snap{};
  uint8_t n = 0;
  snap.slots[n++] = make_default_slot(ModuleType::kComp, 1, 0, false);
  snap.slots[n++] = make_default_slot(ModuleType::kDrive, 2, 0, true);
  snap.slots[n++] = make_default_slot(ModuleType::kAmp, 3, 0, true);
  snap.slots[n++] = make_default_slot(ModuleType::kCab, 4, 0, true);
  if (!eq_post_fx) {
    snap.slots[n++] = make_default_slot(ModuleType::kEq, 7, 0, false);
  }
  snap.slots[n++] = make_default_slot(ModuleType::kDelay, 5, 0, false);
  snap.slots[n++] = make_default_slot(ModuleType::kReverb, 6, 0, false);
  if (eq_post_fx) {
    snap.slots[n++] = make_default_slot(ModuleType::kEq, 7, 0, false);
  }
  snap.count = n;
  snap.next_uid = 8;
  return snap;
}

}  // namespace rt_amp::dsp
