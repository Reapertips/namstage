#include "midi/MidiMapManager.h"

#include "assets/UserAssetLibrary.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <fstream>

namespace rt_amp::midi {
namespace {

const char* msg_kind_to_str(MidiMsgKind k) noexcept {
  switch (k) {
    case MidiMsgKind::kCc:
      return "cc";
    case MidiMsgKind::kProgramChange:
      return "pc";
    case MidiMsgKind::kNote:
    default:
      return "note";
  }
}

MidiMsgKind str_to_msg_kind(const std::string& s) noexcept {
  if (s == "cc") return MidiMsgKind::kCc;
  if (s == "pc") return MidiMsgKind::kProgramChange;
  return MidiMsgKind::kNote;
}

const char* target_kind_to_str(MidiTargetKind t) noexcept {
  switch (t) {
    case MidiTargetKind::kPrevPreset:
      return "prev_preset";
    case MidiTargetKind::kNextPreset:
      return "next_preset";
    case MidiTargetKind::kSlotBypass:
      return "slot_bypass";
    case MidiTargetKind::kTunerMute:
      return "tuner_mute";
    case MidiTargetKind::kAbToggle:
      return "ab_toggle";
    case MidiTargetKind::kGateToggle:
      return "gate_toggle";
    case MidiTargetKind::kParamControl:
      return "param_control";
    case MidiTargetKind::kScene1: return "scene_1";
    case MidiTargetKind::kScene2: return "scene_2";
    case MidiTargetKind::kScene3: return "scene_3";
    case MidiTargetKind::kScene4: return "scene_4";
    case MidiTargetKind::kScene5: return "scene_5";
    case MidiTargetKind::kScene6: return "scene_6";
    case MidiTargetKind::kScene7: return "scene_7";
    case MidiTargetKind::kScene8: return "scene_8";
    case MidiTargetKind::kSceneNext: return "scene_next";
    case MidiTargetKind::kScenePrev: return "scene_prev";
    case MidiTargetKind::kLooperRecToggle: return "looper_rec_toggle";
    case MidiTargetKind::kLooperPlayStop: return "looper_play_stop";
    case MidiTargetKind::kLooperUndoLayer: return "looper_undo_layer";
    case MidiTargetKind::kLooperClear: return "looper_clear";
    case MidiTargetKind::kLooperDrawerToggle: return "looper_drawer_toggle";
    case MidiTargetKind::kTapTempo: return "tap_tempo";
    case MidiTargetKind::kMetronomeToggle: return "metronome_toggle";
    case MidiTargetKind::kPreset:
    default:
      return "preset";
  }
}

MidiTargetKind str_to_target_kind(const std::string& s) noexcept {
  if (s == "prev_preset") return MidiTargetKind::kPrevPreset;
  if (s == "next_preset") return MidiTargetKind::kNextPreset;
  if (s == "slot_bypass") return MidiTargetKind::kSlotBypass;
  if (s == "tuner_mute") return MidiTargetKind::kTunerMute;
  if (s == "ab_toggle") return MidiTargetKind::kAbToggle;
  if (s == "gate_toggle") return MidiTargetKind::kGateToggle;
  if (s == "param_control") return MidiTargetKind::kParamControl;
  if (s == "scene_1") return MidiTargetKind::kScene1;
  if (s == "scene_2") return MidiTargetKind::kScene2;
  if (s == "scene_3") return MidiTargetKind::kScene3;
  if (s == "scene_4") return MidiTargetKind::kScene4;
  if (s == "scene_5") return MidiTargetKind::kScene5;
  if (s == "scene_6") return MidiTargetKind::kScene6;
  if (s == "scene_7") return MidiTargetKind::kScene7;
  if (s == "scene_8") return MidiTargetKind::kScene8;
  if (s == "scene_next") return MidiTargetKind::kSceneNext;
  if (s == "scene_prev") return MidiTargetKind::kScenePrev;
  if (s == "looper_rec_toggle") return MidiTargetKind::kLooperRecToggle;
  if (s == "looper_play_stop") return MidiTargetKind::kLooperPlayStop;
  if (s == "looper_undo_layer") return MidiTargetKind::kLooperUndoLayer;
  if (s == "looper_clear") return MidiTargetKind::kLooperClear;
  if (s == "looper_drawer_toggle") return MidiTargetKind::kLooperDrawerToggle;
  if (s == "tap_tempo") return MidiTargetKind::kTapTempo;
  if (s == "metronome_toggle") return MidiTargetKind::kMetronomeToggle;
  return MidiTargetKind::kPreset;
}

}  // namespace

uint64_t monotonic_ms_now() noexcept {
  const auto now = std::chrono::steady_clock::now().time_since_epoch();
  return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(now).count());
}

std::string midi_note_name(int note) {
  static constexpr const char* kNames[12] = {"C",  "C#", "D",  "D#", "E",  "F",
                                             "F#", "G",  "G#", "A",  "A#", "B"};
  const int n = std::clamp(note, 0, 127);
  const int octave = (n / 12) - 1;
  char buf[16]{};
  std::snprintf(buf, sizeof(buf), "%s%d", kNames[n % 12], octave);
  return std::string(buf);
}

std::string midi_msg_short_label(MidiMsgKind kind, int number) {
  const int n = std::clamp(number, 0, 127);
  char buf[24]{};
  switch (kind) {
    case MidiMsgKind::kCc:
      std::snprintf(buf, sizeof(buf), "CC %d", n);
      return std::string(buf);
    case MidiMsgKind::kProgramChange:
      std::snprintf(buf, sizeof(buf), "PC %d", n);
      return std::string(buf);
    case MidiMsgKind::kNote:
    default:
      return midi_note_name(n);
  }
}

std::string midi_msg_table_label(MidiMsgKind kind, int number) {
  const int n = std::clamp(number, 0, 127);
  char buf[28]{};
  switch (kind) {
    case MidiMsgKind::kCc:
      std::snprintf(buf, sizeof(buf), "CC %d", n);
      return std::string(buf);
    case MidiMsgKind::kProgramChange:
      std::snprintf(buf, sizeof(buf), "PC %d", n);
      return std::string(buf);
    case MidiMsgKind::kNote:
    default:
      return "Note " + midi_note_name(n);
  }
}

std::string midi_target_display_label(const MidiMapping& m) {
  switch (m.target_kind) {
    case MidiTargetKind::kPrevPreset:
      return "Action: Previous Preset";
    case MidiTargetKind::kNextPreset:
      return "Action: Next Preset";
    case MidiTargetKind::kSlotBypass:
      return "Pedal: " + (m.slot_label.empty() ? std::string("Module Bypass") : m.slot_label);
    case MidiTargetKind::kTunerMute:
      return "Action: Tuner Mute";
    case MidiTargetKind::kAbToggle:
      return "Action: A / B Switch";
    case MidiTargetKind::kGateToggle:
      return "Action: Gate Toggle";
    case MidiTargetKind::kParamControl:
      return "Knob: " + (m.slot_label.empty() ? std::string("Parameter") : m.slot_label);
    case MidiTargetKind::kScene1: return "Scene: 1";
    case MidiTargetKind::kScene2: return "Scene: 2";
    case MidiTargetKind::kScene3: return "Scene: 3";
    case MidiTargetKind::kScene4: return "Scene: 4";
    case MidiTargetKind::kScene5: return "Scene: 5";
    case MidiTargetKind::kScene6: return "Scene: 6";
    case MidiTargetKind::kScene7: return "Scene: 7";
    case MidiTargetKind::kScene8: return "Scene: 8";
    case MidiTargetKind::kSceneNext: return "Action: Next Scene";
    case MidiTargetKind::kScenePrev: return "Action: Previous Scene";
    case MidiTargetKind::kLooperRecToggle: return "Looper: Record";
    case MidiTargetKind::kLooperPlayStop: return "Looper: Play / Stop";
    case MidiTargetKind::kLooperUndoLayer: return "Looper: Undo Layer";
    case MidiTargetKind::kLooperClear: return "Looper: Clear All";
    case MidiTargetKind::kLooperDrawerToggle: return "Looper: Toggle Drawer";
    case MidiTargetKind::kTapTempo: return "Tap Tempo";
    case MidiTargetKind::kMetronomeToggle: return "Metronome Toggle";
    case MidiTargetKind::kPreset:
    default:
      return "Preset: " + (m.preset_name.empty() ? m.preset_id : m.preset_name);
  }
}

const char* midi_mode_label(MidiTargetKind kind) noexcept {
  switch (kind) {
    case MidiTargetKind::kPrevPreset:
    case MidiTargetKind::kNextPreset:
    case MidiTargetKind::kSceneNext:
    case MidiTargetKind::kScenePrev:
      return "Step";
    case MidiTargetKind::kSlotBypass:
    case MidiTargetKind::kTunerMute:
    case MidiTargetKind::kAbToggle:
    case MidiTargetKind::kGateToggle:
    case MidiTargetKind::kLooperRecToggle:
    case MidiTargetKind::kLooperPlayStop:
    case MidiTargetKind::kLooperDrawerToggle:
      return "Toggle";
    case MidiTargetKind::kLooperUndoLayer:
    case MidiTargetKind::kLooperClear:
      return "Trigger";
    case MidiTargetKind::kParamControl:
      return "CC";
    case MidiTargetKind::kScene1:
    case MidiTargetKind::kScene2:
    case MidiTargetKind::kScene3:
    case MidiTargetKind::kScene4:
    case MidiTargetKind::kScene5:
    case MidiTargetKind::kScene6:
    case MidiTargetKind::kScene7:
    case MidiTargetKind::kScene8:
      return "Scene";
    case MidiTargetKind::kPreset:
    default:
      return "Recall";
  }
}

MidiMapManager::MidiMapManager() = default;

void MidiMapManager::set_storage_path_override(const std::filesystem::path& path) {
  std::lock_guard<std::mutex> lk(mutex_);
  storage_override_ = path;
}

std::filesystem::path MidiMapManager::storage_path() const {
  std::lock_guard<std::mutex> lk(mutex_);
  if (!storage_override_.empty()) {
    return storage_override_;
  }
  return assets::UserAssetLibrary::default_assets_root() / "midi_map.json";
}

void MidiMapManager::load_from_disk() {
  const auto p = storage_path();
  std::error_code ec;
  if (!std::filesystem::exists(p, ec)) {
    return;
  }
  std::ifstream ifs(p, std::ios::binary);
  if (!ifs) {
    return;
  }
  const auto j = nlohmann::json::parse(ifs, nullptr, false);
  if (!j.is_object() || !j.contains("mappings") || !j["mappings"].is_array()) {
    return;
  }
  std::vector<MidiMapping> loaded;
  for (const auto& item : j["mappings"]) {
    if (!item.is_object()) continue;
    try {
      MidiMapping m;
      m.msg_kind = str_to_msg_kind(item.value("msg_kind", std::string("note")));
      m.channel = std::clamp(item.value("channel", 0), 0, 16);
      m.number = std::clamp(item.value("number", 60), 0, 127);
      m.target_kind = str_to_target_kind(item.value("target_kind", std::string("preset")));
      m.preset_id = item.value("preset_id", std::string());
      m.preset_name = item.value("preset_name", std::string());
      m.preset_category = item.value("preset_category", std::string());
      m.slot_uid = item.value("slot_uid", 0);
      m.slot_label = item.value("slot_label", std::string());
      m.slot_module_type = static_cast<uint8_t>(std::clamp(item.value("slot_module_type", 255), 0, 255));
      m.param_id = item.value("param_id", static_cast<uint32_t>(0xFFFFFFFFu));
      m.slot_param_idx = item.value("slot_param_idx", -1);
      m.param_min = item.value("param_min", 0.0);
      m.param_max = item.value("param_max", 1.0);
      const int cc_mode = std::clamp(item.value("cc_switch_mode", 0), 0, 2);
      m.cc_switch_mode = static_cast<MidiCcSwitchMode>(cc_mode);
      loaded.push_back(std::move(m));
    } catch (const std::exception&) {
      continue;
    }
  }
  std::lock_guard<std::mutex> lk(mutex_);
  mappings_ = std::move(loaded);
}

void MidiMapManager::save_to_disk() const {
  std::filesystem::path p;
  nlohmann::json arr = nlohmann::json::array();
  {
    std::lock_guard<std::mutex> lk(mutex_);
    p = !storage_override_.empty()
            ? storage_override_
            : (assets::UserAssetLibrary::default_assets_root() / "midi_map.json");
    for (const auto& m : mappings_) {
      arr.push_back({
          {"msg_kind", msg_kind_to_str(m.msg_kind)},
          {"channel", m.channel},
          {"number", m.number},
          {"target_kind", target_kind_to_str(m.target_kind)},
          {"preset_id", m.preset_id},
          {"preset_name", m.preset_name},
          {"preset_category", m.preset_category},
          {"slot_uid", m.slot_uid},
          {"slot_label", m.slot_label},
          {"slot_module_type", static_cast<int>(m.slot_module_type)},
          {"param_id", m.param_id},
          {"slot_param_idx", m.slot_param_idx},
          {"param_min", m.param_min},
          {"param_max", m.param_max},
          {"cc_switch_mode", static_cast<int>(m.cc_switch_mode)},
      });
    }
  }
  std::error_code ec;
  if (p.has_parent_path()) {
    std::filesystem::create_directories(p.parent_path(), ec);
  }
  const nlohmann::json j = {{"version", 1}, {"mappings", std::move(arr)}};
  std::filesystem::path tmp = p;
  tmp += ".tmp";
  {
    std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
    if (!ofs) return;
    ofs << j.dump(2) << '\n';
  }
  std::filesystem::rename(tmp, p, ec);
  if (ec) {
    std::filesystem::copy_file(tmp, p, std::filesystem::copy_options::overwrite_existing, ec);
    std::filesystem::remove(tmp, ec);
  }
}

void MidiMapManager::push_midi_bytes(uint8_t status, uint8_t data1, uint8_t data2) noexcept {
  const uint8_t hi = status & 0xF0u;
  const uint8_t ch = static_cast<uint8_t>((status & 0x0Fu) + 1u);
  const uint64_t now_ms = monotonic_ms_now();
  IncomingMidiEvent ev{};
  ev.channel = ch;
  ev.timestamp_ms = now_ms;
  if (hi == 0x90u && data2 > 0u) {
    const uint8_t note = data1 & 0x7Fu;
    if (note < 64u) {
      held_notes_lo_.fetch_or(uint64_t{1} << note, std::memory_order_relaxed);
    } else {
      held_notes_hi_.fetch_or(uint64_t{1} << (note - 64u), std::memory_order_relaxed);
    }
    last_note_.store(static_cast<int>(note), std::memory_order_relaxed);
    last_note_ms_.store(now_ms, std::memory_order_relaxed);
    last_activity_ms_.store(now_ms, std::memory_order_relaxed);
    ev.kind = MidiMsgKind::kNote;
    ev.number = note;
    ev.value = data2 & 0x7Fu;
    push_event(ev);
  } else if (hi == 0x80u || (hi == 0x90u && data2 == 0u)) {
    const uint8_t note = data1 & 0x7Fu;
    if (note < 64u) {
      held_notes_lo_.fetch_and(~(uint64_t{1} << note), std::memory_order_relaxed);
    } else {
      held_notes_hi_.fetch_and(~(uint64_t{1} << (note - 64u)), std::memory_order_relaxed);
    }
    last_activity_ms_.store(now_ms, std::memory_order_relaxed);
  } else if (hi == 0xB0u) {
    last_activity_ms_.store(now_ms, std::memory_order_relaxed);
    ev.kind = MidiMsgKind::kCc;
    ev.number = data1 & 0x7Fu;
    ev.value = data2 & 0x7Fu;
    push_event(ev);
  } else if (hi == 0xC0u) {
    last_activity_ms_.store(now_ms, std::memory_order_relaxed);
    ev.kind = MidiMsgKind::kProgramChange;
    ev.number = data1 & 0x7Fu;
    ev.value = 127u;
    push_event(ev);
  }
}

void MidiMapManager::push_event(const IncomingMidiEvent& ev) noexcept {
  const uint32_t w = write_idx_.load(std::memory_order_relaxed);
  const uint32_t r = read_idx_.load(std::memory_order_acquire);
  if ((w - r) >= kQueueCap) {
    return;
  }
  ring_[w % kQueueCap] = ev;
  write_idx_.store(w + 1u, std::memory_order_release);
}

void MidiMapManager::start_learn_preset(const std::string& preset_id,
                                          const std::string& preset_name,
                                          const std::string& preset_category) {
  std::lock_guard<std::mutex> lk(mutex_);
  learn_active_ = true;
  learn_target_kind_ = MidiTargetKind::kPreset;
  learn_preset_id_ = preset_id;
  learn_preset_name_ = preset_name;
  learn_preset_category_ = preset_category;
  learn_slot_uid_ = 0;
  learn_slot_module_type_ = 0xFFu;
  learn_param_id_ = 0xFFFFFFFFu;
  learn_slot_param_idx_ = -1;
  learn_param_min_ = 0.0;
  learn_param_max_ = 1.0;
  learn_label_ = preset_name.empty() ? preset_id : preset_name;
}

void MidiMapManager::start_learn_action(MidiTargetKind target_kind, const std::string& label) {
  std::lock_guard<std::mutex> lk(mutex_);
  learn_active_ = true;
  learn_target_kind_ = target_kind;
  learn_preset_id_.clear();
  learn_preset_name_.clear();
  learn_preset_category_.clear();
  learn_slot_uid_ = 0;
  learn_slot_module_type_ = 0xFFu;
  learn_param_id_ = 0xFFFFFFFFu;
  learn_slot_param_idx_ = -1;
  learn_param_min_ = 0.0;
  learn_param_max_ = 1.0;
  learn_label_ = label;
}

void MidiMapManager::start_learn_slot(int32_t slot_uid, const std::string& slot_label) {
  start_learn_slot(slot_uid, 0xFFu, slot_label);
}

void MidiMapManager::start_learn_slot(int32_t slot_uid, uint8_t slot_module_type,
                                        const std::string& slot_label) {
  std::lock_guard<std::mutex> lk(mutex_);
  learn_active_ = true;
  learn_target_kind_ = MidiTargetKind::kSlotBypass;
  learn_preset_id_.clear();
  learn_preset_name_.clear();
  learn_preset_category_.clear();
  learn_slot_uid_ = slot_uid;
  learn_slot_module_type_ = slot_module_type;
  learn_param_id_ = 0xFFFFFFFFu;
  learn_slot_param_idx_ = -1;
  learn_param_min_ = 0.0;
  learn_param_max_ = 1.0;
  learn_label_ = slot_label;
}

void MidiMapManager::start_learn_param(uint32_t param_id, int32_t slot_uid, uint8_t slot_module_type,
                                         int slot_param_idx, double min_val, double max_val,
                                         const std::string& label) {
  std::lock_guard<std::mutex> lk(mutex_);
  learn_active_ = true;
  learn_target_kind_ = MidiTargetKind::kParamControl;
  learn_preset_id_.clear();
  learn_preset_name_.clear();
  learn_preset_category_.clear();
  learn_slot_uid_ = slot_uid;
  learn_slot_module_type_ = slot_module_type;
  learn_param_id_ = param_id;
  learn_slot_param_idx_ = slot_param_idx;
  learn_param_min_ = min_val;
  learn_param_max_ = max_val;
  learn_label_ = label;
}

void MidiMapManager::cancel_learn() {
  std::lock_guard<std::mutex> lk(mutex_);
  learn_active_ = false;
  learn_label_.clear();
}

void MidiMapManager::upsert_mapping_locked(const MidiMapping& m) {
  // One mapping per (msg_kind, number) so pressing a key never triggers conflicting targets.
  mappings_.erase(
      std::remove_if(mappings_.begin(), mappings_.end(),
                     [&](const MidiMapping& existing) {
                       return existing.msg_kind == m.msg_kind && existing.number == m.number;
                     }),
      mappings_.end());

  // For preset, parameter, or fixed-action bindings, also keep 1 primary shortcut per target.
  if (m.target_kind == MidiTargetKind::kPreset && !m.preset_id.empty()) {
    mappings_.erase(
        std::remove_if(mappings_.begin(), mappings_.end(),
                       [&](const MidiMapping& existing) {
                         return existing.target_kind == MidiTargetKind::kPreset &&
                                existing.preset_id == m.preset_id;
                       }),
        mappings_.end());
  } else if (m.target_kind == MidiTargetKind::kSlotBypass && m.slot_uid != 0) {
    mappings_.erase(
        std::remove_if(mappings_.begin(), mappings_.end(),
                       [&](const MidiMapping& existing) {
                         return existing.target_kind == MidiTargetKind::kSlotBypass &&
                                existing.slot_uid == m.slot_uid;
                       }),
        mappings_.end());
  } else if (m.target_kind == MidiTargetKind::kParamControl) {
    mappings_.erase(
        std::remove_if(mappings_.begin(), mappings_.end(),
                       [&](const MidiMapping& existing) {
                         if (existing.target_kind != MidiTargetKind::kParamControl) return false;
                         if (m.slot_param_idx >= 0) {
                           if (existing.slot_param_idx != m.slot_param_idx) return false;
                           if (m.slot_uid != 0 && existing.slot_uid != 0) {
                             return existing.slot_uid == m.slot_uid;
                           }
                           if (m.slot_uid != 0 && existing.slot_uid == m.slot_uid) return true;
                           return m.slot_module_type != 0xFFu &&
                                  existing.slot_module_type == m.slot_module_type;
                         }
                         return existing.slot_param_idx < 0 && m.param_id != 0xFFFFFFFFu &&
                                existing.param_id == m.param_id;
                       }),
        mappings_.end());
  } else if (m.target_kind != MidiTargetKind::kPreset &&
             m.target_kind != MidiTargetKind::kSlotBypass) {
    mappings_.erase(
        std::remove_if(mappings_.begin(), mappings_.end(),
                       [&](const MidiMapping& existing) {
                         return existing.target_kind == m.target_kind;
                       }),
        mappings_.end());
  }

  mappings_.push_back(m);
  std::sort(mappings_.begin(), mappings_.end(), [](const MidiMapping& a, const MidiMapping& b) {
    if (a.msg_kind != b.msg_kind) {
      return static_cast<int>(a.msg_kind) < static_cast<int>(b.msg_kind);
    }
    return a.number < b.number;
  });
}

void MidiMapManager::set_toast_locked(const std::string& title, const std::string& desc) {
  toast_title_ = title;
  toast_desc_ = desc;
  toast_until_ms_ = monotonic_ms_now() + 2600u;
}

void MidiMapManager::bind_preset_to_note(int midi_note, const std::string& preset_id,
                                         const std::string& preset_name,
                                         const std::string& preset_category) {
  if (preset_id.empty()) return;
  {
    std::lock_guard<std::mutex> lk(mutex_);
    MidiMapping m;
    m.msg_kind = MidiMsgKind::kNote;
    m.channel = 0;
    m.number = std::clamp(midi_note, 0, 127);
    m.target_kind = MidiTargetKind::kPreset;
    m.preset_id = preset_id;
    m.preset_name = preset_name;
    m.preset_category = preset_category;
    upsert_mapping_locked(m);
    learn_active_ = false;
    set_toast_locked("Mapped " + midi_note_name(m.number), preset_name);
  }
  save_to_disk();
}

void MidiMapManager::bind_action_to_note(int midi_note, MidiTargetKind target_kind,
                                         const std::string& label) {
  {
    std::lock_guard<std::mutex> lk(mutex_);
    MidiMapping m;
    m.msg_kind = MidiMsgKind::kNote;
    m.channel = 0;
    m.number = std::clamp(midi_note, 0, 127);
    m.target_kind = target_kind;
    m.slot_label = label;
    upsert_mapping_locked(m);
    learn_active_ = false;
    set_toast_locked("Mapped " + midi_note_name(m.number), label);
  }
  save_to_disk();
}

void MidiMapManager::clear_note(int midi_note) {
  bool changed = false;
  {
    std::lock_guard<std::mutex> lk(mutex_);
    const size_t before = mappings_.size();
    mappings_.erase(
        std::remove_if(mappings_.begin(), mappings_.end(),
                       [&](const MidiMapping& m) {
                         return m.msg_kind == MidiMsgKind::kNote && m.number == midi_note;
                       }),
        mappings_.end());
    changed = (mappings_.size() != before);
    if (changed) {
      set_toast_locked("Cleared " + midi_note_name(midi_note), "Key unmapped");
    }
  }
  if (changed) save_to_disk();
}

void MidiMapManager::clear_preset(const std::string& preset_id) {
  bool changed = false;
  {
    std::lock_guard<std::mutex> lk(mutex_);
    const size_t before = mappings_.size();
    mappings_.erase(
        std::remove_if(mappings_.begin(), mappings_.end(),
                       [&](const MidiMapping& m) {
                         return m.target_kind == MidiTargetKind::kPreset &&
                                m.preset_id == preset_id;
                       }),
        mappings_.end());
    changed = (mappings_.size() != before);
  }
  if (changed) save_to_disk();
}

void MidiMapManager::remap_preset_id(const std::string& old_id, const std::string& new_id,
                                     const std::string& new_name, const std::string& new_cat) {
  if (old_id.empty() || new_id.empty()) return;
  bool changed = false;
  {
    std::lock_guard<std::mutex> lk(mutex_);
    for (auto& m : mappings_) {
      if (m.target_kind == MidiTargetKind::kPreset && m.preset_id == old_id) {
        m.preset_id = new_id;
        if (!new_name.empty()) m.preset_name = new_name;
        if (!new_cat.empty()) m.preset_category = new_cat;
        changed = true;
      }
    }
  }
  if (changed) save_to_disk();
}

void MidiMapManager::remap_folder_prefix(const std::string& old_folder,
                                         const std::string& new_folder) {
  if (old_folder.empty() || new_folder.empty() || old_folder == new_folder) return;
  const std::string old_pfx = "user:" + old_folder + "/";
  const std::string new_pfx = "user:" + new_folder + "/";
  bool changed = false;
  {
    std::lock_guard<std::mutex> lk(mutex_);
    for (auto& m : mappings_) {
      if (m.target_kind == MidiTargetKind::kPreset) {
        if (m.preset_id.rfind(old_pfx, 0) == 0) {
          m.preset_id = new_pfx + m.preset_id.substr(old_pfx.size());
          m.preset_category = new_folder;
          changed = true;
        } else if (m.preset_category == old_folder) {
          m.preset_category = new_folder;
          changed = true;
        }
      }
    }
  }
  if (changed) save_to_disk();
}

void MidiMapManager::clear_slot(int32_t slot_uid) {
  bool changed = false;
  {
    std::lock_guard<std::mutex> lk(mutex_);
    const size_t before = mappings_.size();
    mappings_.erase(
        std::remove_if(mappings_.begin(), mappings_.end(),
                       [&](const MidiMapping& m) {
                         return m.target_kind == MidiTargetKind::kSlotBypass &&
                                m.slot_uid == slot_uid;
                       }),
        mappings_.end());
    changed = (mappings_.size() != before);
  }
  if (changed) save_to_disk();
}

void MidiMapManager::clear_action(MidiTargetKind target_kind) {
  bool changed = false;
  {
    std::lock_guard<std::mutex> lk(mutex_);
    const size_t before = mappings_.size();
    mappings_.erase(
        std::remove_if(mappings_.begin(), mappings_.end(),
                       [&](const MidiMapping& m) { return m.target_kind == target_kind; }),
        mappings_.end());
    changed = (mappings_.size() != before);
  }
  if (changed) save_to_disk();
}

void MidiMapManager::clear_param(uint32_t param_id, int32_t slot_uid, int slot_param_idx) {
  bool changed = false;
  {
    std::lock_guard<std::mutex> lk(mutex_);
    const size_t before = mappings_.size();
    mappings_.erase(
        std::remove_if(mappings_.begin(), mappings_.end(),
                       [&](const MidiMapping& m) {
                         if (m.target_kind != MidiTargetKind::kParamControl) return false;
                         if (slot_param_idx >= 0) {
                           return m.slot_param_idx == slot_param_idx && m.slot_uid == slot_uid;
                         }
                         return m.slot_param_idx < 0 && param_id != 0xFFFFFFFFu &&
                                m.param_id == param_id;
                       }),
        mappings_.end());
    changed = (mappings_.size() != before);
  }
  if (changed) save_to_disk();
}

void MidiMapManager::remove_mapping_at(size_t index) {
  bool changed = false;
  {
    std::lock_guard<std::mutex> lk(mutex_);
    if (index < mappings_.size()) {
      mappings_.erase(mappings_.begin() + static_cast<std::ptrdiff_t>(index));
      changed = true;
    }
  }
  if (changed) save_to_disk();
}

void MidiMapManager::set_mapping_cc_mode(size_t index, MidiCcSwitchMode mode) {
  bool changed = false;
  {
    std::lock_guard<std::mutex> lk(mutex_);
    if (index < mappings_.size()) {
      mappings_[index].cc_switch_mode = mode;
      changed = true;
    }
  }
  if (changed) save_to_disk();
}

void MidiMapManager::set_mapping_channel(size_t index, int channel) {
  bool changed = false;
  {
    std::lock_guard<std::mutex> lk(mutex_);
    if (index < mappings_.size()) {
      mappings_[index].channel = std::clamp(channel, 0, 16);
      changed = true;
    }
  }
  if (changed) save_to_disk();
}

void MidiMapManager::set_mapping_range(size_t index, double min_val, double max_val) {
  bool changed = false;
  {
    std::lock_guard<std::mutex> lk(mutex_);
    if (index < mappings_.size()) {
      mappings_[index].param_min = min_val;
      mappings_[index].param_max = max_val;
      changed = true;
    }
  }
  if (changed) save_to_disk();
}

bool MidiMapManager::drain_and_dispatch(const DispatchCallback& cb) {
  bool any = false;
  bool should_save = false;
  std::vector<std::pair<MidiMapping, uint8_t>> to_dispatch;

  uint32_t r = read_idx_.load(std::memory_order_relaxed);
  const uint32_t w = write_idx_.load(std::memory_order_acquire);
  if (r == w) {
    return false;
  }

  std::vector<IncomingMidiEvent> events;
  events.reserve(static_cast<size_t>(w - r));
  while (r != w) {
    events.push_back(ring_[r % kQueueCap]);
    ++r;
  }
  read_idx_.store(r, std::memory_order_release);

  {
    std::lock_guard<std::mutex> lk(mutex_);
    for (const auto& ev : events) {
      any = true;
      last_activity_ms_.store(ev.timestamp_ms > 0 ? ev.timestamp_ms : monotonic_ms_now(),
                              std::memory_order_relaxed);
      if (ev.kind == MidiMsgKind::kNote) {
        last_note_.store(static_cast<int>(ev.number), std::memory_order_relaxed);
      }

      if (learn_active_) {
        if (learn_target_kind_ == MidiTargetKind::kParamControl) {
          // Knobs/faders expect CC messages across the full 0..127 sweep.
          if (ev.kind != MidiMsgKind::kCc) {
            continue;
          }
        } else if (ev.kind == MidiMsgKind::kCc && ev.value < 64u) {
          // Ignore momentary CC release (value < 64) when learning discrete switches.
          continue;
        }
        MidiMapping m;
        m.msg_kind = ev.kind;
        m.channel = 0;  // Default Any channel so plugging in never breaks across channels
        m.number = static_cast<int>(ev.number);
        m.target_kind = learn_target_kind_;
        m.preset_id = learn_preset_id_;
        m.preset_name = learn_preset_name_;
        m.preset_category = learn_preset_category_;
        m.slot_uid = learn_slot_uid_;
        m.slot_label = learn_label_;
        m.slot_module_type = learn_slot_module_type_;
        m.param_id = learn_param_id_;
        m.slot_param_idx = learn_slot_param_idx_;
        m.param_min = learn_param_min_;
        m.param_max = learn_param_max_;
        upsert_mapping_locked(m);
        learn_active_ = false;
        should_save = true;
        set_toast_locked("Mapped " + midi_msg_short_label(m.msg_kind, m.number),
                         learn_label_.empty() ? midi_target_display_label(m) : learn_label_);
        continue;
      }

      for (const auto& m : mappings_) {
        if (m.msg_kind == ev.kind && m.number == static_cast<int>(ev.number) &&
            (m.channel == 0 || m.channel == static_cast<int>(ev.channel))) {
          if (m.target_kind == MidiTargetKind::kParamControl) {
            to_dispatch.push_back({m, ev.value});
          } else {
            if (ev.kind == MidiMsgKind::kCc &&
                m.cc_switch_mode == MidiCcSwitchMode::kMomentary &&
                ev.value < 64u) {
              break;
            }
            to_dispatch.push_back({m, ev.value});
            set_toast_locked("MIDI " + midi_msg_short_label(m.msg_kind, m.number),
                             m.target_kind == MidiTargetKind::kPreset
                                 ? ("Recalled " + m.preset_name)
                                 : midi_target_display_label(m));
          }
          break;
        }
      }
    }
  }

  if (should_save) {
    save_to_disk();
  }
  if (cb) {
    for (const auto& item : to_dispatch) {
      cb(item.first, item.second);
    }
  }
  return any;
}

std::vector<MidiMapping> MidiMapManager::mappings() const {
  std::lock_guard<std::mutex> lk(mutex_);
  return mappings_;
}

bool MidiMapManager::learn_active() const {
  std::lock_guard<std::mutex> lk(mutex_);
  return learn_active_;
}

bool MidiMapManager::learn_expects_cc() const {
  std::lock_guard<std::mutex> lk(mutex_);
  return learn_active_ && learn_target_kind_ == MidiTargetKind::kParamControl;
}

std::string MidiMapManager::learn_label() const {
  std::lock_guard<std::mutex> lk(mutex_);
  return learn_label_;
}

void MidiMapManager::get_toast(std::string& out_title, std::string& out_desc,
                               uint64_t& out_until_ms) const {
  std::lock_guard<std::mutex> lk(mutex_);
  out_title = toast_title_;
  out_desc = toast_desc_;
  out_until_ms = toast_until_ms_;
}

}  // namespace rt_amp::midi
