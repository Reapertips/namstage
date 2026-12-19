#pragma once

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <string>

namespace rt_amp::extfx {

enum class ExternalPluginFormat : uint8_t {
  kNone = 0,
  kVst3 = 1,
  kAu = 2,
};

enum class ExternalSlotStatus : uint8_t {
  kEmpty = 0,
  kLoaded = 1,
  kMissing = 2,
  kError = 3,
};

inline constexpr size_t kMaxQuickKnobs = 6;

struct ExternalPluginEntry {
  ExternalPluginFormat format = ExternalPluginFormat::kNone;
  std::string name;
  std::string vendor;
  std::string uid;
  std::string path;
  std::string sub_categories;
  std::string version;
  int64_t mtime = 0;
};

struct ExternalParamInfo {
  uint32_t param_id = 0;
  std::string name;
  std::string unit;
  double default_norm = 0.5;
};

struct QuickKnobBinding {
  bool bound = false;
  uint32_t param_id = 0;
  std::string label;
  double norm_val = 0.5;
  std::string formatted_val;
};

struct ExternalSlotMeta {
  ExternalPluginFormat format = ExternalPluginFormat::kNone;
  ExternalSlotStatus status = ExternalSlotStatus::kEmpty;
  std::string uid;
  std::string name;
  std::string vendor;
  std::string path;
  std::string state_b64;
  std::string error_msg;
  uint32_t latency_samples = 0;
  bool editor_open = false;
  uint8_t color_idx = 0;  // 0..5 anodized pedal finish (auto-cycled on add)
  std::array<QuickKnobBinding, kMaxQuickKnobs> quick_knobs{};
  uint32_t last_touched_param_id = 0xFFFFFFFFu;
  std::string last_touched_param_name;
};

struct SavedExternalPedal {
  std::string id;
  std::string name;
  ExternalPluginFormat format = ExternalPluginFormat::kNone;
  std::string uid;
  std::string plugin_name;
  std::string vendor;
  std::string path;
  std::string state_b64;
  uint8_t color_idx = 0;
  bool phase_invert = false;
  std::array<double, 9> params{};  // In, Mix, Out, Quick0..5
  std::array<QuickKnobBinding, kMaxQuickKnobs> quick_knobs{};
};

inline const char* format_to_string(ExternalPluginFormat fmt) noexcept {
  switch (fmt) {
    case ExternalPluginFormat::kVst3: return "vst3";
    case ExternalPluginFormat::kAu: return "au";
    default: return "none";
  }
}

inline const char* format_badge_label(ExternalPluginFormat fmt) noexcept {
  switch (fmt) {
    case ExternalPluginFormat::kVst3: return "VST3";
    case ExternalPluginFormat::kAu: return "AU";
    default: return "";
  }
}

inline ExternalPluginFormat format_from_string(const std::string& s) noexcept {
  std::string low;
  low.reserve(s.size());
  for (char c : s) {
    low.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  }
  if (low == "vst3") return ExternalPluginFormat::kVst3;
  if (low == "au") return ExternalPluginFormat::kAu;
  return ExternalPluginFormat::kNone;
}

inline bool is_self_plugin(const std::string& name, const std::string& uid,
                           const std::string& path) noexcept {
  auto contains_ci = [](const std::string& hay, const char* needle) {
    if (hay.empty() || !needle || !*needle) return false;
    std::string h;
    h.reserve(hay.size());
    for (char c : hay) h.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    return h.find(needle) != std::string::npos;
  };
  if (contains_ci(uid, "com.reapertips.rt-amp") || contains_ci(uid, "com.reapertips.namstage") ||
      contains_ci(path, "rt amp.vst3") || contains_ci(path, "rt amp.component") ||
      contains_ci(path, "namstage.vst3") || contains_ci(path, "namstage.component")) {
    return true;
  }
  std::string lname;
  lname.reserve(name.size());
  for (char c : name) {
    lname.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  }
  if (lname == "rt amp" || lname == "namstage" || lname == "rt amp auv3") {
    return true;
  }
  return false;
}

}  // namespace rt_amp::extfx
