#pragma once

#include "assets/FactoryAssets.h"
#include "dsp/ModularTypes.h"

#include <blend2d/blend2d.h>

#include <algorithm>
#include <cstdint>

namespace rt_amp::ui {

// TipRig v0.8.0 -> NamStage single-window default logical dimensions (px @1x)
inline constexpr uint32_t kWinWidth = 1040;
inline constexpr uint32_t kWinHeight = 624;
inline constexpr uint32_t kEditWidth = kWinWidth;
inline constexpr uint32_t kEditHeight = kWinHeight;
inline constexpr float kMinViewportW = static_cast<float>(kWinWidth);
inline constexpr float kMinViewportH = static_cast<float>(kWinHeight);
inline constexpr float kMaxViewportW = 3200.0f;
inline constexpr float kMaxViewportH = 2200.0f;
inline constexpr uint32_t kMinWindowW = 780;
inline constexpr uint32_t kMinWindowH = 468;
inline constexpr uint32_t kMaxWindowW = 3840;
inline constexpr uint32_t kMaxWindowH = 2160;
inline constexpr float kUiZoomBaseline = 1.14f;  // 100% UI Scale = 114% of base canvas (1186x711)
inline constexpr float kUiZoomMin = 0.75f;
inline constexpr float kUiZoomMax = 1.80f;

inline constexpr float kSidebarW = 296.0f;
inline constexpr float kSidebarDefaultW = 263.0f;
inline constexpr float kSidebarMinW = 205.0f;
inline constexpr float kSidebarMaxW = 360.0f;
inline constexpr float kSidebarWideMaxW = 480.0f;
inline constexpr float kSidebarSnapCloseW = 150.0f;
inline constexpr float kPresetFontSize = 12.6f;
inline constexpr float kPresetPadY = 3.5f;
inline constexpr float kPresetRowH = 26.0f;
inline constexpr float kModTileH = 30.0f;
inline constexpr float kModTileRowStep = 35.0f;
inline constexpr float kModTileFontSize = 12.0f;
inline constexpr float kModTileIconSize = 13.0f;
inline constexpr float kLooperMinH = 168.0f;
inline constexpr float kLooperCompactH = 178.0f;
inline constexpr float kLooperExpandedH = 510.0f;
inline constexpr float kLooperMaxH = 510.0f;
inline constexpr float kLooperHeaderH = 36.0f;
inline constexpr float kLooperRulerH = 22.0f;
inline constexpr float kLooperLaneH = 44.0f;
inline constexpr float kLooperTrackHeaderW = 136.0f;
inline constexpr float kHeaderH = 34.0f;
inline constexpr float kRailH = 72.0f;
inline constexpr float kDualRailH = 98.0f;
inline constexpr float kDualTileH = 36.0f;
inline constexpr float kDualSplitW = 34.0f;
inline constexpr float kDualMixW = 34.0f;
inline constexpr float kDualPillH = 34.0f;
inline constexpr float kSingleSplitSlotW = 34.0f;
inline constexpr float kSingleSplitSlotH = 56.0f;
inline constexpr float kDualMixerPanelW = 576.0f;
inline constexpr float kDualDbReadoutW = 52.0f;
inline constexpr float kBottomTier1H = 54.0f;
inline constexpr float kBottomTier2H = 26.0f;
inline constexpr float kBottomBarH = kBottomTier1H + kBottomTier2H;  // 80.0f
inline constexpr float kTopBarHeight = kRailH;
inline constexpr float kBottomBarHeight = kBottomBarH;
inline constexpr float kCanvasX = kSidebarW;
inline constexpr float kCanvasY = kHeaderH + kRailH;                                      // 106
inline constexpr float kCanvasW = static_cast<float>(kWinWidth) - kSidebarW;            // 744
inline constexpr float kCanvasH = static_cast<float>(kWinHeight) - kHeaderH - kRailH - kBottomBarH;  // 438

inline constexpr float kTunerSlotW = 180.0f;
inline constexpr float kMinFontPx = 12.0f;

inline constexpr float kCardRadius = 13.0f;
inline constexpr float kAmpRadius = 16.0f;
inline constexpr float kAmpInnerRadius = 10.0f;
inline constexpr float kPedalRadius = 12.0f;
inline constexpr float kCabRadius = 12.0f;
inline constexpr float kTileRadius = 8.0f;
inline constexpr float kPillRadius = 6.0f;
inline constexpr float kPopRadius = 10.0f;
inline constexpr float kBoardZoneWidth = 716.0f;
inline constexpr float kBoardCardGap = 10.0f;

// Studio-scale rotary knob geometry (logical px)
inline constexpr float kHeroKnobPx = 72.0f;  // 3-4 knob cards & Amp 2x3
inline constexpr float kSixKnobPx = 68.0f;   // 5-in-a-row boutique cards, Cab, Delay, Reverb
inline constexpr float kUtilKnobPx = 28.0f;  // Bottom utility bar knobs

namespace colors {

// Core surfaces matched 1:1 to _claude/tip-rig-v08-final-polish/tokens.css
inline constexpr uint32_t kChassis = 0xFF1C1B1A;       // --rt-canvas
inline constexpr uint32_t kChassisDeep = 0xFF1A1918;   // --rt-chassis-deep
inline constexpr uint32_t kRecessed = 0xFF181716;      // --rt-recess (Signal Rail backdrop)
inline constexpr uint32_t kBar = 0xFF1F1E1D;           // --rt-bar-bg
inline constexpr uint32_t kBarBg = kBar;
inline constexpr uint32_t kSidebar = 0xFF1F1E1D;       // --rt-bar-bg
inline constexpr uint32_t kSheet = 0xFF262624;         // --rt-sheet
inline constexpr uint32_t kControlBg = 0xFF262624;     // --rt-input-bg / --rt-switch-bg
inline constexpr uint32_t kFaceplate = 0xFF22211F;     // --rt-faceplate (Cab rows container)
inline constexpr uint32_t kCard = 0xFF302F2C;          // --rt-card
inline constexpr uint32_t kCardTop = 0xFF31302D;       // --rt-card-top
inline constexpr uint32_t kCardBot = 0xFF282724;       // --rt-card-bot
inline constexpr uint32_t kCardHi = 0xFF34332F;
inline constexpr uint32_t kSel = 0xFF34332F;           // --rt-sel
inline constexpr uint32_t kElevated = 0xFF34332F;
inline constexpr uint32_t kLine = 0xFF363532;          // --rt-line
inline constexpr uint32_t kWire = 0xFF363532;
inline constexpr uint32_t kPop = 0xFF3A3936;           // --rt-pop
inline constexpr uint32_t kPopLine = 0xFF4A4843;       // --rt-pop-line

// Signal Rail tile surfaces (100% solid opaque gradients — zero wire bleed-through)
inline constexpr uint32_t kTileTop = 0xFF31302D;
inline constexpr uint32_t kTileBot = 0xFF282724;
inline constexpr uint32_t kCoreTop = 0xFF34332F;
inline constexpr uint32_t kCoreBot = 0xFF22211F;
inline constexpr uint32_t kTileOffTop = 0xFF232220;    // --rt-tile-off-top
inline constexpr uint32_t kTileOffBot = 0xFF1D1C1A;    // --rt-tile-off-bot

// Borders & translucent overlays
inline constexpr uint32_t kBorderSubtle = 0x16FFFFFF;  // rgba(255,255,255,0.085)
inline constexpr uint32_t kBorder = 0x16FFFFFF;
inline constexpr uint32_t kBorderMid = 0x29FFFFFF;     // rgba(255,255,255,0.16)
inline constexpr uint32_t kBorderHi = 0x29FFFFFF;
inline constexpr uint32_t kBevelTop = 0x13FFFFFF;      // rgba(255,255,255,0.075)
inline constexpr uint32_t kWhiteSoft = 0x0AFFFFFF;     // rgba(255,255,255,0.04)
inline constexpr uint32_t kWhiteFaint = 0x12FFFFFF;    // rgba(255,255,255,0.07)
inline constexpr uint32_t kHoverRow = 0x11F3F1EA;      // rgba(243,241,234,0.065)
inline constexpr uint32_t kHair = 0xFF363532;

// Accents & Category Semantics
inline constexpr uint32_t kAcc = 0xFF3C6BE5;
inline constexpr uint32_t kAcc2 = 0xFF7EA0FF;
inline constexpr uint32_t kAccBg = 0x333C6BE5;         // rgba(60,107,229,0.20)
inline constexpr uint32_t kAccBorder = 0x853C6BE5;     // rgba(60,107,229,0.52)
inline constexpr uint32_t kAccSoft = 0x1C3C6BE5;       // rgba(60,107,229,0.11)
inline constexpr uint32_t kCobaltHalo = 0x423C6BE5;    // rgba(60,107,229,0.26)
inline constexpr uint32_t kOnAccent = 0xFFFFFFFF;

inline constexpr uint32_t kSky = 0xFF62C8F0;
inline constexpr uint32_t kSkyBg = 0x2E62C8F0;
inline constexpr uint32_t kSkyBorder = 0x7062C8F0;

inline constexpr uint32_t kGreen = 0xFF3FB26B;
inline constexpr uint32_t kGreenBg = 0x303FB26B;
inline constexpr uint32_t kGreenBorder = 0x7A3FB26B;

inline constexpr uint32_t kAmber = 0xFFD4A017;
inline constexpr uint32_t kAmberBg = 0x33D4A017;
inline constexpr uint32_t kAmberBorder = 0x80D4A017;

inline constexpr uint32_t kOrange = 0xFFE89143;
inline constexpr uint32_t kOrangeBg = 0x33E89143;
inline constexpr uint32_t kOrangeBorder = 0x80E89143;

inline constexpr uint32_t kPurple = 0xFFB08CF2;
inline constexpr uint32_t kSpecial = 0xFFB08CF2;
inline constexpr uint32_t kPurpleBg = 0x33B08CF2;
inline constexpr uint32_t kPurpleBorder = 0x7AB08CF2;

inline constexpr uint32_t kRed = 0xFFE5484D;
inline constexpr uint32_t kRedText = 0xFFFF7B80;
inline constexpr uint32_t kRedBg = 0x33E5484D;
inline constexpr uint32_t kRedBorder = 0x85E5484D;
inline constexpr uint32_t kRedLed = 0xFFE5484D;

// Calm desaturated studio category dots (Option C grouped preset sidebar)
inline constexpr uint32_t kDotDist = 0xFFC96A6E;
inline constexpr uint32_t kDotCrunch = 0xFF5AA87A;
inline constexpr uint32_t kDotLead = 0xFFDF873E;
inline constexpr uint32_t kDotClean = 0xFF6D8FE8;
inline constexpr uint32_t kDotSpecial = 0xFF9B85C9;

inline constexpr uint32_t kDspBg = 0x14F3F1EA;         // rgba(243,241,234,0.08)
inline constexpr uint32_t kDspBorder = 0x2EF3F1EA;     // rgba(243,241,234,0.18)

inline constexpr uint32_t kGateGr = 0xD17EA0FF;        // rgba(126,160,255,0.82) calm cool-blue
inline constexpr uint32_t kCalGreen = 0xFF34D399;      // Auto-Calibrate confirmation green
inline constexpr uint32_t kCalGreenBg = 0x2634D399;    // rgba(52,211,153,0.15)
inline constexpr uint32_t kCalGreenBorder = 0x6634D399;
inline constexpr uint32_t kListenAmber = 0xFFEAB308;   // Notch Listen active amber
inline constexpr uint32_t kListenAmberBg = 0x33EAB308;
inline constexpr uint32_t kListenAmberBorder = 0x80EAB308;
inline constexpr uint32_t kNotchWell = 0xFF21201E;
inline constexpr uint32_t kNotchWellBorder = 0x1AFFFFFF;
inline constexpr uint32_t kSpectrumFill = 0x2ED6D3CA;
inline constexpr uint32_t kSpectrumStroke = 0x5CD6D3CA;
inline constexpr uint32_t kNotchGridLine = 0x10FFFFFF;
inline constexpr uint32_t kNotchZeroRail = 0x26FFFFFF;
inline constexpr uint32_t kNotchNodeFlatBg = 0xFF282725;
inline constexpr uint32_t kNotchNodeFlatBorder = 0x52F3F1EA;
inline constexpr uint32_t kListenBandFill = 0x2EEAB308;
inline constexpr uint32_t kListenBandStroke = 0xCCEAB308;
inline constexpr uint32_t kChugMeterTrack = 0xFF1A1917;
inline constexpr uint32_t kChugMeterFill = 0xFF7EA0FF;
inline constexpr uint32_t kAbInactiveText = 0xFF9C9A91;  // kMuted (consistent warm gray)
inline constexpr uint32_t kAbHoverText = 0xFFF3F1EA;     // kText
inline constexpr uint32_t kAbCopyText = 0xFF9C9A91;      // kMuted (consistent warm gray)

// Hardware Knob & EQ Fader Cap Materials
inline constexpr uint32_t kKnobRing = 0xFF45433E;      // --rt-knob-ring
inline constexpr uint32_t kKnobCapTop = 0xFF3C3A36;    // --rt-knob-cap-top
inline constexpr uint32_t kKnobCapBot = 0xFF21201D;    // --rt-knob-cap-bot
inline constexpr uint32_t kKnobRim = 0x2EFFFFFF;       // rgba(255,255,255,0.18)
inline constexpr uint32_t kKnobShadow = 0x94000000;    // rgba(0,0,0,0.58)
inline constexpr uint32_t kEqCapTop = 0xFFEAE7DF;      // --rt-fader-cap-top
inline constexpr uint32_t kEqCapBot = 0xFFBDB8AD;      // --rt-fader-cap-bot
inline constexpr uint32_t kEqCapEdge = 0x8CFFFFFF;     // rgba(255,255,255,0.55)
inline constexpr uint32_t kEqCapLine = 0xFF262624;     // --rt-fader-cap-notch

// Meters
inline constexpr uint32_t kMeterBg = 0xFF1F1E1D;       // --rt-meter-well
inline constexpr uint32_t kMeterLo = 0xFF3FB26B;
inline constexpr uint32_t kMeterMid = 0xFFD4A017;
inline constexpr uint32_t kMeterClip = 0xFFFF7B80;

// Text
inline constexpr uint32_t kText = 0xFFF3F1EA;
inline constexpr uint32_t kSoft = 0xFFD6D3CA;
inline constexpr uint32_t kMuted = 0xFF9C9A91;
inline constexpr uint32_t kDim = 0xFF6F6D66;

// Overlays / Shadows
inline constexpr uint32_t kShadowDark = 0xD1100F0E;    // rgba(16,15,14,0.82)
inline constexpr uint32_t kCardShadow = 0x47000000;    // rgba(0,0,0,0.28)
inline constexpr uint32_t kScrim = 0x940F0E0D;         // rgba(15,14,13,0.58) Spotlight scrim

// v1.1.0 Tactile 4-Zone Pedalboard Tokens
inline constexpr uint32_t kZoneRing = 0x5C7EA0FF;      // rgba(126,160,255,0.36)
inline constexpr uint32_t kBoardRailLine = 0x06FFFFFF; // rgba(255,255,255,0.022)
inline constexpr uint32_t kBorderFaint = 0x0EFFFFFF;   // rgba(255,255,255,0.055)
inline constexpr uint32_t kBevelTopHw = 0x1FFFFFFF;    // rgba(255,255,255,0.12)
inline constexpr uint32_t kBevelSide = 0x0BFFFFFF;     // rgba(255,255,255,0.045)
inline constexpr uint32_t kEdgeDark = 0x85000000;      // rgba(0,0,0,0.52)
inline constexpr uint32_t kEdgeSoft = 0x57000000;      // rgba(0,0,0,0.34)
inline constexpr uint32_t kSilkShadow = 0x6B000000;    // rgba(0,0,0,0.42)
inline constexpr uint32_t kMeterWellDark = 0xFF151413; // --rt-meter-well

// Inter-pedal Patch Wires & Overflow Fades
inline constexpr uint32_t kStageWireTop = 0xFF484642;
inline constexpr uint32_t kStageWireBot = 0xFF262523;
inline constexpr uint32_t kStageJackHi = 0xFF73716B;
inline constexpr uint32_t kStageJackMid = 0xFF474642;
inline constexpr uint32_t kStageJackLo = 0xFF242321;
inline constexpr uint32_t kEdgeFadeSolid = 0xFF1C1B1A;
inline constexpr uint32_t kEdgeFadeClear = 0x001C1B1A;

// Amp Sculpted Bezel, Grille & Warm Amber Pilot
inline constexpr uint32_t kAmpFrameTop = 0xFF31302D;
inline constexpr uint32_t kAmpFrameBot = 0xFF201F1D;
inline constexpr uint32_t kAmpFrameLip = 0xFF161514;
inline constexpr uint32_t kAmpPanelTop = 0xFF272624;
inline constexpr uint32_t kAmpPanelBot = 0xFF201F1D;
inline constexpr uint32_t kAmpRecessStroke = 0x8A000000;
inline constexpr uint32_t kAmpDividerDark = 0x70000000;
inline constexpr uint32_t kAmpDividerHi = 0x0BFFFFFF;
inline constexpr uint32_t kGrilleBg = 0xFF161514;
inline constexpr uint32_t kGrilleHole = 0xFF0D0C0B;
inline constexpr uint32_t kGrilleHoleLip = 0x0CFFFFFF;
inline constexpr uint32_t kPilotBezelTop = 0xFF565149;
inline constexpr uint32_t kPilotBezelBot = 0xFF24211E;
inline constexpr uint32_t kPilotCore = 0xFFFFF4D4;
inline constexpr uint32_t kPilotMid = 0xFFF0A134;
inline constexpr uint32_t kPilotRim = 0xFF9C5312;
inline constexpr uint32_t kPilotGlow = 0x5CF0A134;
inline constexpr uint32_t kPilotGlowSoft = 0x1FF0A134;
inline constexpr uint32_t kPilotOff = 0xFF403428;

// Cab Geometric Acoustic Cabinet
inline constexpr uint32_t kCabTop = 0xFF32312E;
inline constexpr uint32_t kCabBot = 0xFF232220;
inline constexpr uint32_t kCabLip = 0xFF181716;
inline constexpr uint32_t kCabBaffleBg = 0xFF1A1917;
inline constexpr uint32_t kCabPiping = 0x40D6D3CA;
inline constexpr uint32_t kCabRingOuter = 0x52D6D3CA;
inline constexpr uint32_t kCabRingInner = 0x2BD6D3CA;
inline constexpr uint32_t kCabRingFill = 0x06FFFFFF;
inline constexpr uint32_t kCabRowBg = 0xFF1D1C1A;

// Knob A (Silky Matte Cylinder)
inline constexpr uint32_t kKnobTrackAmp = 0xFF3B3A36;
inline constexpr uint32_t kKnobTrackPedal = 0x1FFFFFFF;
inline constexpr uint32_t kKnobArcAmp = 0xFF3C6BE5;
inline constexpr uint32_t kKnobArcAmpHi = 0xFF6D93F8;
inline constexpr uint32_t kKnobACapTop = 0xFF3B3A37;
inline constexpr uint32_t kKnobACapMid = 0xFF2C2B28;
inline constexpr uint32_t kKnobACapBot = 0xFF1F1E1C;
inline constexpr uint32_t kKnobACapTopHover = 0xFF43423E;
inline constexpr uint32_t kKnobARimSoft = 0x1AFFFFFF;
inline constexpr uint32_t kKnobAEdge = 0x7A000000;
inline constexpr uint32_t kKnobAPointer = 0xFFF0EDE5;
inline constexpr uint32_t kKnobAShadow = 0x70000000;
inline constexpr uint32_t kKnobNeutralTick = 0x4DD6D3CA;

// Button B (38px Clean Vector 3PDT)
inline constexpr uint32_t kPbtnBRingTop = 0xFF9A978F;
inline constexpr uint32_t kPbtnBRingBot = 0xFF5A5853;
inline constexpr uint32_t kPbtnBWell = 0xFF1D1C1A;
inline constexpr uint32_t kPbtnBCapTop = 0xFFCFCBC2;
inline constexpr uint32_t kPbtnBCapBot = 0xFF85837C;
inline constexpr uint32_t kPbtnBHi = 0x61FFFFFF;

// Top Jewel LED Bezel & Off Lens
inline constexpr uint32_t kLedBezelTop = 0xFF6E6C66;
inline constexpr uint32_t kLedBezelBot = 0xFF292825;
inline constexpr uint32_t kLedOffTop = 0xFF3C3B38;
inline constexpr uint32_t kLedOffBot = 0xFF232220;
inline constexpr uint32_t kLedRingShadow = 0x7A000000;

// Flush Digital Micro-Buttons, Model Picker & Comp Slide Toggle
inline constexpr uint32_t kDigBtnBg = 0x3D000000;
inline constexpr uint32_t kDigBtnBorder = 0x17FFFFFF;
inline constexpr uint32_t kDigBtnHover = 0x0FFFFFFF;
inline constexpr uint32_t kDigBtnDotOff = 0x29FFFFFF;
inline constexpr uint32_t kDigPickerBg = 0x33000000;
inline constexpr uint32_t kDigPickerBorder = 0x14FFFFFF;
inline constexpr uint32_t kTogTrackBg = 0x57000000;
inline constexpr uint32_t kTogTrackBorder = 0x1CFFFFFF;
inline constexpr uint32_t kTogThumbTop = 0xFFD6D3CB;
inline constexpr uint32_t kTogThumbBot = 0xFF8F8D86;
inline constexpr uint32_t kTogThumbEdge = 0x7A000000;

// v1.3 Visual MIDI Keyboard Dock
inline constexpr uint32_t kKbWell = 0xFF141312;
inline constexpr uint32_t kKbWhiteTop = 0xFF2B2A27;
inline constexpr uint32_t kKbWhiteBot = 0xFF21201E;
inline constexpr uint32_t kKbWhiteHover = 0xFF353430;
inline constexpr uint32_t kKbWhiteActTop = 0xFF283654;
inline constexpr uint32_t kKbWhiteActBot = 0xFF1F2940;
inline constexpr uint32_t kKbBlackTop = 0xFF181716;
inline constexpr uint32_t kKbBlackBot = 0xFF11100F;
inline constexpr uint32_t kKbBlackHover = 0xFF242320;
inline constexpr uint32_t kKbBlackActTop = 0xFF283A63;
inline constexpr uint32_t kKbBlackActBot = 0xFF1A243D;

// v1.4 Two-Tier Bottom Bar, Popovers & Stage Horizon Brand
inline constexpr uint32_t kTier1Bg = 0xFF1B1B1F;
inline constexpr uint32_t kTier2Bg = 0xFF131316;
inline constexpr uint32_t kTier2Hair = 0xFF2A2A30;
inline constexpr uint32_t kPopSurface = 0xFF1C1C20;
inline constexpr uint32_t kPopBorder = 0xFF323238;
inline constexpr uint32_t kTunerGreen = 0xFF2ECC71;
inline constexpr uint32_t kTunerGreenGlow = 0x4D2ECC71;
inline constexpr uint32_t kBrandBlue = 0xFF5B8DEF;
inline constexpr uint32_t kBrandStageGray = 0xFF9A9AA2;
inline constexpr uint32_t kUpdateOrange = 0xFFF08C3A;

// v1.7 Dual / Stereo Signal Chain accents
inline constexpr uint32_t kChainA = kBrandBlue;          // #5B8DEF Electric Blue
inline constexpr uint32_t kChainABg = 0x265B8DEF;        // rgba(91,141,239,0.15)
inline constexpr uint32_t kChainABorder = 0x735B8DEF;    // rgba(91,141,239,0.45)
inline constexpr uint32_t kChainAWire = 0x8C5B8DEF;      // rgba(91,141,239,0.55)
inline constexpr uint32_t kChainB = kAmber;              // #D4A017 Warm Desaturated Amber
inline constexpr uint32_t kChainBBg = kAmberBg;
inline constexpr uint32_t kChainBBorder = kAmberBorder;
inline constexpr uint32_t kChainBWire = 0x8CD4A017;      // rgba(212,160,23,0.55)

}  // namespace colors

inline uint32_t scale_rgb_opaque(uint32_t argb, float factor) noexcept {
  const float f = std::clamp(factor, 0.0f, 1.5f);
  const auto scale_ch = [f](uint32_t ch) -> uint32_t {
    return static_cast<uint32_t>(std::clamp(static_cast<int>(static_cast<float>(ch) * f + 0.5f), 0, 255));
  };
  const uint32_t r = scale_ch((argb >> 16) & 0xFFu);
  const uint32_t g = scale_ch((argb >> 8) & 0xFFu);
  const uint32_t b = scale_ch(argb & 0xFFu);
  return 0xFF000000u | (r << 16) | (g << 8) | b;
}

struct ModuleFamilyPalette {
  uint32_t body_top;
  uint32_t body_bot;
  uint32_t lip;
  uint32_t arc_lo;
  uint32_t arc_hi;
  uint32_t val;
  uint32_t soft_bg;
  uint32_t line_brd;
  uint32_t led_core;
  uint32_t led_mid;
  uint32_t led_rim;
  uint32_t led_glow;
};

inline ModuleFamilyPalette module_family_palette(dsp::ModuleType type) noexcept {
  switch (type) {
    // Batch 1 — Dynamics, Drive, Pitch, Tape (v6 lifted warm-charcoal anodized)
    case dsp::ModuleType::kComp:
      // v6 Anodized Walnut-Bronze studio comp
      return {0xFF423A32, 0xFF2A2520, 0xFF1E1B18, 0xFFA9834C, 0xFFC69D5E, 0xFFD4B27D,
              0x26C69D5E, 0x62C69D5E, 0xFFFCE4BE, 0xFFD8AB68, 0xFF916E37, 0x74D8AB68};
    case dsp::ModuleType::kDrive:
      // v6 Anodized Pine-Charcoal overdrive
      return {0xFF2E3C34, 0xFF202A25, 0xFF181F1B, 0xFF448B62, 0xFF56A677, 0xFF7BB994,
              0x2656A677, 0x6256A677, 0xFFC8EED7, 0xFF67BC8B, 0xFF367751, 0x7267BC8B};
    case dsp::ModuleType::kOctaver:
      // v6 Anodized Slate-Petrol octaver
      return {0xFF2C3D44, 0xFF1F2B30, 0xFF171F23, 0xFF478394, 0xFF5A9CAE, 0xFF81B6C6,
              0x265A9CAE, 0x625A9CAE, 0xFFC8EAF2, 0xFF6FB5C8, 0xFF377282, 0x746FB5C8};
    case dsp::ModuleType::kTape:
      // v6 Anodized Charcoal-Taupe + Dusty Terracotta
      return {0xFF3F3B37, 0xFF2A2724, 0xFF1E1C1A, 0xFFAC6F49, 0xFFC8855A, 0xFFD69F7C,
              0x26C8855A, 0x62C8855A, 0xFFFADAC4, 0xFFD89468, 0xFF925D3A, 0x74D89468};

    // Batch 2 — Space, Time, Dirt, Pulse (v6 lifted warm-charcoal anodized)
    case dsp::ModuleType::kReverb:
      // v6 Anodized Dusty Plum-Charcoal reverb
      return {0xFF393042, 0xFF27212E, 0xFF1C1821, 0xFF7D5FAE, 0xFF9474C9, 0xFFB097D9,
              0x269474C9, 0x629474C9, 0xFFE2D4FA, 0xFFA888DB, 0xFF694E96, 0x74A888DB};
    case dsp::ModuleType::kDelay:
      // v6 Anodized Slate-Cobalt delay
      return {0xFF2D3644, 0xFF202630, 0xFF171C23, 0xFF4F74B8, 0xFF6389D1, 0xFF88A7E0,
              0x266389D1, 0x626389D1, 0xFFCCE0FA, 0xFF789EE3, 0xFF3F609E, 0x74789EE3};
    case dsp::ModuleType::kFuzz:
      // v6 Anodized Oxblood-Charcoal fuzz
      return {0xFF422F32, 0xFF2C2022, 0xFF1F1719, 0xFFA6555D, 0xFFC26A73, 0xFFD48D94,
              0x26C26A73, 0x62C26A73, 0xFFFAD0D4, 0xFFD67C85, 0xFF8F454C, 0x74D67C85};
    case dsp::ModuleType::kTremolo:
      // v6 Anodized Umber-Charcoal tremolo
      return {0xFF42342C, 0xFF2C231E, 0xFF1F1915, 0xFFAD6F4A, 0xFFC9855C, 0xFFD8A07E,
              0x26C9855C, 0x62C9855C, 0xFFFADAC7, 0xFFDB966C, 0xFF945C3B, 0x74DB966C};
    case dsp::ModuleType::kRotary:
      // v6 Anodized Burnished Burgundy-Bronze + Champagne Copper rotary finish
      return {0xFF40272B, 0xFF2A191C, 0xFF1B1012, 0xFFB87048, 0xFFD6895E, 0xFFF0B38E,
              0x26D6895E, 0x62D6895E, 0xFFFFE4D6, 0xFFF2A87A, 0xFF9C5430, 0x74F2A87A};

    // Batch 3 — Modulation & Filter (v6 lifted warm-charcoal anodized)
    case dsp::ModuleType::kChorus:
      // v6 Anodized Cerulean-Charcoal chorus
      return {0xFF2B3B46, 0xFF1E2931, 0xFF161E24, 0xFF4B8AA8, 0xFF5FA3C4, 0xFF87BCD6,
              0x265FA3C4, 0x625FA3C4, 0xFFC8EAFA, 0xFF74B8D8, 0xFF3B7692, 0x7474B8D8};
    case dsp::ModuleType::kPhaser:
      // v6 Anodized Terracotta-Charcoal phaser
      return {0xFF44352B, 0xFF2D231D, 0xFF201915, 0xFFB37444, 0xFFCE8A56, 0xFFDBA47A,
              0x26CE8A56, 0x62CE8A56, 0xFFFADEC4, 0xFFDF9B68, 0xFF996136, 0x74DF9B68};
    case dsp::ModuleType::kFlanger:
      // v6 Anodized Gunmetal Steel flanger
      return {0xFF333941, 0xFF23272D, 0xFF191C20, 0xFF6A88AA, 0xFF80A0C4, 0xFFA0BAD6,
              0x2680A0C4, 0x6280A0C4, 0xFFD4E6FA, 0xFF94B4D6, 0xFF557190, 0x7494B4D6};
    case dsp::ModuleType::kAutoWah:
      // v6 Anodized Olive-Charcoal auto-wah
      return {0xFF3A3E2D, 0xFF272A1F, 0xFF1C1E16, 0xFF8B9949, 0xFFA4B35B, 0xFFBCC880,
              0x26A4B35B, 0x62A4B35B, 0xFFE6F0BC, 0xFFB6C66C, 0xFF748238, 0x74B6C66C};

    // Batch 4 — Boutique, Ambient, Synth & Stereo (v6 lifted warm-charcoal anodized)
    case dsp::ModuleType::kNamPedal:
      // v6 Anodized Obsidian Graphite + Warm Champagne Gold
      return {0xFF363430, 0xFF242320, 0xFF1A1917, 0xFFAC8F50, 0xFFC9A964, 0xFFD8BE84,
              0x26C9A964, 0x62C9A964, 0xFFFCEBC8, 0xFFDAB974, 0xFF92773E, 0x74DAB974};
    case dsp::ModuleType::kSwell:
      // v6 Anodized Seafoam-Charcoal auto-swell
      return {0xFF2B3E3B, 0xFF1E2B29, 0xFF16201E, 0xFF4A8F7A, 0xFF5DA992, 0xFF83C0AD,
              0x265DA992, 0x625DA992, 0xFFC8EFE3, 0xFF70BFA7, 0xFF3A7865, 0x7470BFA7};
    case dsp::ModuleType::kSynth:
      // v6 Anodized Velvet Plum-Magenta guitar synth
      return {0xFF412E3D, 0xFF2B1F29, 0xFF1E161D, 0xFFA15A8E, 0xFFBD70A7, 0xFFD193BF,
              0x26BD70A7, 0x62BD70A7, 0xFFFAD0EC, 0xFFD182BA, 0xFF8A4978, 0x74D182BA};
    case dsp::ModuleType::kWidener:
      // v6 Anodized Cool Slate + Soft Ice Blue
      return {0xFF363A40, 0xFF24272B, 0xFF191C1F, 0xFF7B90AD, 0xFF93A9C7, 0xFFB0C2DA,
              0x2693A9C7, 0x6293A9C7, 0xFFDCE8FA, 0xFFA6BCD8, 0xFF637690, 0x74A6BCD8};
    case dsp::ModuleType::kBassDriver:
      // Matte black enclosure + vivid studio yellow accents + classic BOD red jewel LED
      return {0xFF22211E, 0xFF131311, 0xFF0A0A09, 0xFFD4AC20, 0xFFEBC630, 0xFFF3D75E,
              0x26EBC630, 0x62EBC630, 0xFFFFD6D4, 0xFFF0473E, 0xFF9C1D17, 0x78F0473E};
    case dsp::ModuleType::kMultibandDrive:
      // Deep Saturn 2 burgundy + crimson primary / warm rose-amber secondary + ruby jewel LED
      return {0xFF3A1C20, 0xFF1D0F12, 0xFF11080A, 0xFFC93D42, 0xFFEE4E53, 0xFFF5A38C,
              0x26EE4E53, 0x66EE4E53, 0xFFFFD6D8, 0xFFEE5256, 0xFF941B20, 0x78EE5256};

    // Untouched Core / Utility / External FX modules
    case dsp::ModuleType::kEq:
    case dsp::ModuleType::kUtility:
      return {0xFF32312E, 0xFF242321, 0xFF181716, 0xFF3C6BE5, 0xFF6D93F8, 0xFF7EA0FF,
              0x213C6BE5, 0x8F3C6BE5, 0xFFECF2FF, 0xFF7EA0FF, 0xFF26489A, 0x667EA0FF};
    case dsp::ModuleType::kExternalFx:
      return {0xFF28323B, 0xFF1C232A, 0xFF12171C, 0xFF3C6BE5, 0xFF79A6FF, 0xFF91BEFF,
              0x243C6BE5, 0x7579A6FF, 0xFFECF4FF, 0xFF6B9EFF, 0xFF1F4B9B, 0x6E6B9EFF};
    case dsp::ModuleType::kAmp:
      return {0xFF31302D, 0xFF201F1D, 0xFF161514, 0xFF3C6BE5, 0xFF6D93F8, 0xFF7EA0FF,
              0x213C6BE5, 0x8F3C6BE5, 0xFFFFF4D4, 0xFFF0A134, 0xFF9C5312, 0x5CF0A134};
    case dsp::ModuleType::kCab:
    default:
      return {0xFF32312E, 0xFF232220, 0xFF181716, 0xFF3C6BE5, 0xFF6D93F8, 0xFF7EA0FF,
              0x213C6BE5, 0x8F3C6BE5, 0xFFECF2FF, 0xFF7EA0FF, 0xFF26489A, 0x667EA0FF};
  }
}

inline constexpr size_t kNumExtFxColors = 6;

inline const char* extfx_color_name(uint8_t idx) noexcept {
  static constexpr const char* kNames[kNumExtFxColors] = {
      "Slate Blue", "Seafoam", "Dusty Plum", "Terracotta", "Oxblood", "Olive"};
  return kNames[idx % kNumExtFxColors];
}

inline ModuleFamilyPalette extfx_color_palette(uint8_t idx) noexcept {
  switch (idx % kNumExtFxColors) {
    case 1: return module_family_palette(dsp::ModuleType::kSwell);       // Seafoam
    case 2: return module_family_palette(dsp::ModuleType::kReverb);      // Dusty Plum
    case 3: return module_family_palette(dsp::ModuleType::kPhaser);      // Terracotta
    case 4: return module_family_palette(dsp::ModuleType::kFuzz);        // Oxblood
    case 5: return module_family_palette(dsp::ModuleType::kAutoWah);     // Olive
    case 0:
    default: return module_family_palette(dsp::ModuleType::kExternalFx); // Slate Blue
  }
}

// Amp Head Option A Anodized Tone Finishes (slot.color_idx: 0=Auto, 1..5=Tone, 6=Graphite Neutral)
struct AmpToneFinish {
  uint32_t shell_top;
  uint32_t shell_mid1;
  uint32_t shell_mid2;
  uint32_t shell_bot;
  uint32_t shell_edge_tint;
  uint32_t face_bounce;
  uint32_t seam_mid;
  uint32_t arc_lo;
  uint32_t arc_hi;
  uint32_t val;
  uint32_t badge_bg;
  uint32_t badge_brd;
  uint32_t badge_txt;
  uint32_t dot;
};

inline constexpr uint8_t kAmpFinishAuto = 0u;
inline constexpr uint8_t kAmpFinishOxblood = 1u;
inline constexpr uint8_t kAmpFinishAmber = 2u;
inline constexpr uint8_t kAmpFinishCobalt = 3u;
inline constexpr uint8_t kAmpFinishEmerald = 4u;
inline constexpr uint8_t kAmpFinishPlum = 5u;
inline constexpr uint8_t kAmpFinishGraphite = 6u;

inline const char* amp_tone_finish_label(uint8_t finish_idx) noexcept {
  switch (finish_idx) {
    case kAmpFinishOxblood: return "Oxblood (Distortion)";
    case kAmpFinishEmerald: return "Emerald (Crunch)";
    case kAmpFinishAmber: return "Burnt Orange (Lead)";
    case kAmpFinishCobalt: return "Cobalt (Clean)";
    case kAmpFinishPlum: return "Plum (Special)";
    case kAmpFinishGraphite:
    default: return "Graphite (Neutral)";
  }
}

inline AmpToneFinish amp_tone_finish(uint8_t finish_idx) noexcept {
  switch (finish_idx) {
    case kAmpFinishOxblood:  // Distortion (Red)
      return {0xFF473034u, 0xFF382528u, 0xFF2B1D20u, 0xFF221719u,
              0x33DE8086u, 0x0E9E3840u, 0x47DC7278u,
              0xFFB8545Au, 0xFFE2787Fu, 0xFFEB9CA1u,
              0x30C96A6Eu, 0x7AE2787Fu, 0xFFF0A4A9u, colors::kDotDist};
    case kAmpFinishAmber:    // Lead (Burnt Orange)
      return {0xFF4A3324u, 0xFF3B281Cu, 0xFF2D1E15u, 0xFF231710u,
              0x38EE9548u, 0x0EC26220u, 0x47E88D40u,
              0xFFC96E28u, 0xFFEC964Au, 0xFFF4B376u,
              0x33DF873Eu, 0x80EC964Au, 0xFFF6BE88u, colors::kDotLead};
    case kAmpFinishCobalt:   // Clean (Blue)
      return {0xFF2E3849u, 0xFF242C3Au, 0xFF1C232Eu, 0xFF161C25u,
              0x3682A8FAu, 0x0E3E6CD4u, 0x47769EF8u,
              0xFF436FD8u, 0xFF749BF7u, 0xFF92B4FCu,
              0x333C6BE5u, 0x80749BF7u, 0xFF94B6FFu, colors::kDotClean};
    case kAmpFinishEmerald:  // Crunch (Green)
      return {0xFF2B3E35u, 0xFF22312Au, 0xFF1B2620u, 0xFF151E1Au,
              0x3074CA9Au, 0x0E3A9266u, 0x4768BE8Eu,
              0xFF449267u, 0xFF62BA8Au, 0xFF86CEA5u,
              0x305AA87Au, 0x7A62BA8Au, 0xFF8CD1AAu, colors::kDotCrunch};
    case kAmpFinishPlum:     // Special (Purple)
      return {0xFF3C3248u, 0xFF2F2739u, 0xFF241E2Cu, 0xFF1D1823u,
              0x36B69AECu, 0x0E8262BEu, 0x47AC90E4u,
              0xFF8467BBu, 0xFFAA8EE2u, 0xFFC3AEEDu,
              0x339B85C9u, 0x80AA8EE2u, 0xFFC6B3F0u, colors::kDotSpecial};
    case kAmpFinishGraphite:
    default:                 // Neutral Graphite
      return {0xFF353431u, 0xFF2B2A28u, 0xFF232220u, 0xFF1E1D1Bu,
              0x2EFFFFFFu, 0x00000000u, 0x34FFFFFFu,
              colors::kKnobArcAmp, colors::kKnobArcAmpHi, colors::kAcc2,
              colors::kAccBg, colors::kAccBorder, colors::kAcc2, 0xFF8A8880u};
  }
}

namespace colors_compat {
}  // namespace colors_compat

inline BLRgba32 rgba(uint32_t argb) noexcept { return BLRgba32(argb); }
inline BLRgba32 rgba(BLRgba32 c) noexcept { return c; }

inline uint32_t with_alpha_u32(uint32_t argb, float alpha_mul) noexcept {
  const uint32_t a = (argb >> 24) & 0xFFu;
  const uint32_t na = static_cast<uint32_t>(
      std::clamp(static_cast<int>(static_cast<float>(a) * std::clamp(alpha_mul, 0.0f, 1.0f) + 0.5f),
                 0, 255));
  return (argb & 0x00FFFFFFu) | (na << 24);
}

inline BLRgba32 with_alpha(uint32_t argb, float alpha_mul) noexcept {
  return BLRgba32(with_alpha_u32(argb, alpha_mul));
}

struct CategoryStyle {
  const char* label;
  uint32_t text_color;
  uint32_t bg_color;
  uint32_t border_color;
  uint32_t dot_color;
};

inline CategoryStyle category_style(assets::AssetCategory cat) noexcept {
  switch (cat) {
    case assets::AssetCategory::kDist:
      return {"Dist", colors::kRedText, colors::kRedBg, colors::kRedBorder, colors::kDotDist};
    case assets::AssetCategory::kCrunch:
      return {"Crunch", colors::kGreen, colors::kGreenBg, colors::kGreenBorder, colors::kDotCrunch};
    case assets::AssetCategory::kLead:
      return {"Lead", colors::kOrange, colors::kOrangeBg, colors::kOrangeBorder, colors::kDotLead};
    case assets::AssetCategory::kSpecial:
      return {"Special", colors::kSpecial, colors::kPurpleBg, colors::kPurpleBorder, colors::kDotSpecial};
    case assets::AssetCategory::kClean:
    default:
      return {"Clean", colors::kAcc2, colors::kAccBg, colors::kAccBorder, colors::kDotClean};
  }
}

inline void draw_brand_logo(BLContext& ctx, float x, float y, float size,
                            float alpha = 1.0f) noexcept {
  const float radius = 6.0f * (size / 22.0f);
  ctx.fill_round_rect(BLRoundRect(x, y, size, size, radius),
                      with_alpha(colors::kAcc, alpha));

  const float inset = (size - 14.0f * (size / 24.0f)) * 0.5f;
  const float s = (size - 2.0f * inset) / 24.0f;
  const float ox = x + inset;
  const float oy = y + inset;

  BLPath bolt;
  bolt.move_to(ox + 13.0 * s, oy + 2.0 * s);
  bolt.line_to(ox + 3.0 * s, oy + 14.0 * s);
  bolt.line_to(ox + 12.0 * s, oy + 14.0 * s);
  bolt.line_to(ox + 11.0 * s, oy + 22.0 * s);
  bolt.line_to(ox + 21.0 * s, oy + 10.0 * s);
  bolt.line_to(ox + 12.0 * s, oy + 10.0 * s);
  bolt.close();

  ctx.set_stroke_width(2.2 * (size / 24.0f));
  ctx.set_stroke_caps(BL_STROKE_CAP_ROUND);
  ctx.set_stroke_join(BL_STROKE_JOIN_ROUND);
  ctx.stroke_path(bolt, with_alpha(colors::kOnAccent, alpha));
}

}  // namespace rt_amp::ui
