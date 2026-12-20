#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

namespace rt_amp::midi {

enum class MidiMsgKind : uint8_t {
  kNote = 0,
  kCc = 1,
  kProgramChange = 2,
};

enum class MidiTargetKind : uint8_t {
  kPreset = 0,
  kPrevPreset = 1,
  kNextPreset = 2,
  kSlotBypass = 3,
  kTunerMute = 4,
  kAbToggle = 5,
  kGateToggle = 6,
  kParamControl = 7,
  kScene1 = 8,
  kScene2 = 9,
  kScene3 = 10,
  kScene4 = 11,
  kScene5 = 12,
  kScene6 = 13,
  kScene7 = 14,
  kScene8 = 15,
  kSceneNext = 16,
  kScenePrev = 17,
  kLooperRecToggle = 18,
  kLooperPlayStop = 19,
  kLooperUndoLayer = 20,
  kLooperClear = 21,
  kLooperDrawerToggle = 22,
  kTapTempo = 23,
  kMetronomeToggle = 24,
};

enum class MidiCcSwitchMode : uint8_t {
  kMomentary = 0,
  kLatchingState = 1,
  kToggleBothEdges = 2,
};

struct MidiMapping {
  MidiMsgKind msg_kind = MidiMsgKind::kNote;
  int channel = 0;  // 0 = Any channel, 1..16 = specific
  int number = 60;  // MIDI note (0..127), CC (0..127), or PC (0..127)
  MidiTargetKind target_kind = MidiTargetKind::kPreset;
  std::string preset_id;
  std::string preset_name;
  std::string preset_category;
  int32_t slot_uid = 0;
  std::string slot_label;
  uint8_t slot_module_type = 0xFFu;  // dsp::ModuleType fallback when slot_uid changes
  uint32_t param_id = 0xFFFFFFFFu;   // global CLAP param_id (UINT32_MAX when slot param)
  int slot_param_idx = -1;           // ChainSlotState::params[] index when >= 0
  double param_min = 0.0;
  double param_max = 1.0;
  MidiCcSwitchMode cc_switch_mode = MidiCcSwitchMode::kMomentary;
};

struct IncomingMidiEvent {
  MidiMsgKind kind = MidiMsgKind::kNote;
  uint8_t channel = 1;
  uint8_t number = 0;
  uint8_t value = 0;
  uint64_t timestamp_ms = 0;
};

std::string midi_note_name(int note);
std::string midi_msg_short_label(MidiMsgKind kind, int number);
std::string midi_msg_table_label(MidiMsgKind kind, int number);
std::string midi_target_display_label(const MidiMapping& m);
const char* midi_mode_label(MidiTargetKind kind) noexcept;
uint64_t monotonic_ms_now() noexcept;

class MidiMapManager {
 public:
  MidiMapManager();

  void set_storage_path_override(const std::filesystem::path& path);
  std::filesystem::path storage_path() const;

  void load_from_disk();
  void save_to_disk() const;

  // Lock-free RT-safe push (CoreMIDI or audio/CLAP event thread -> main/UI thread)
  void push_midi_bytes(uint8_t status, uint8_t data1, uint8_t data2) noexcept;
  void push_event(const IncomingMidiEvent& ev) noexcept;

  // Learn mode (main thread)
  void start_learn_preset(const std::string& preset_id, const std::string& preset_name,
                          const std::string& preset_category);
  void start_learn_action(MidiTargetKind target_kind, const std::string& label);
  void start_learn_slot(int32_t slot_uid, const std::string& slot_label);
  void start_learn_slot(int32_t slot_uid, uint8_t slot_module_type, const std::string& slot_label);
  void start_learn_param(uint32_t param_id, int32_t slot_uid, uint8_t slot_module_type,
                         int slot_param_idx, double min_val, double max_val,
                         const std::string& label);
  void cancel_learn();

  // Direct edits (main thread)
  void bind_preset_to_note(int midi_note, const std::string& preset_id,
                           const std::string& preset_name, const std::string& preset_category);
  void bind_action_to_note(int midi_note, MidiTargetKind target_kind, const std::string& label);
  void clear_note(int midi_note);
  void clear_preset(const std::string& preset_id);
  void remap_preset_id(const std::string& old_id, const std::string& new_id,
                       const std::string& new_name, const std::string& new_cat);
  void remap_folder_prefix(const std::string& old_folder, const std::string& new_folder);
  void clear_slot(int32_t slot_uid);
  void clear_action(MidiTargetKind target_kind);
  void clear_param(uint32_t param_id, int32_t slot_uid, int slot_param_idx);
  void remove_mapping_at(size_t index);
  void set_mapping_cc_mode(size_t index, MidiCcSwitchMode mode);
  void set_mapping_channel(size_t index, int channel);
  void set_mapping_range(size_t index, double min_val, double max_val);

  // Drains incoming lock-free queue, handles Learn capture or triggers recall callbacks.
  using DispatchCallback = std::function<void(const MidiMapping&, uint8_t raw_value)>;
  bool drain_and_dispatch(const DispatchCallback& cb);

  // Snapshot / lookup helpers
  std::vector<MidiMapping> mappings() const;
  bool learn_active() const;
  bool learn_expects_cc() const;
  std::string learn_label() const;
  int last_midi_note() const noexcept { return last_note_.load(std::memory_order_relaxed); }
  uint64_t last_note_ms() const noexcept {
    return last_note_ms_.load(std::memory_order_relaxed);
  }
  uint64_t last_activity_ms() const noexcept {
    return last_activity_ms_.load(std::memory_order_relaxed);
  }
  uint64_t held_notes_lo() const noexcept {
    return held_notes_lo_.load(std::memory_order_relaxed);
  }
  uint64_t held_notes_hi() const noexcept {
    return held_notes_hi_.load(std::memory_order_relaxed);
  }
  void get_toast(std::string& out_title, std::string& out_desc, uint64_t& out_until_ms) const;

 private:
  static constexpr size_t kQueueCap = 256;

  void set_toast_locked(const std::string& title, const std::string& desc);
  void upsert_mapping_locked(const MidiMapping& m);

  mutable std::mutex mutex_;
  std::filesystem::path storage_override_;
  std::vector<MidiMapping> mappings_;

  bool learn_active_ = false;
  MidiTargetKind learn_target_kind_ = MidiTargetKind::kPreset;
  std::string learn_preset_id_;
  std::string learn_preset_name_;
  std::string learn_preset_category_;
  int32_t learn_slot_uid_ = 0;
  uint8_t learn_slot_module_type_ = 0xFFu;
  uint32_t learn_param_id_ = 0xFFFFFFFFu;
  int learn_slot_param_idx_ = -1;
  double learn_param_min_ = 0.0;
  double learn_param_max_ = 1.0;
  std::string learn_label_;

  std::string toast_title_;
  std::string toast_desc_;
  uint64_t toast_until_ms_ = 0;

  std::array<IncomingMidiEvent, kQueueCap> ring_{};
  std::atomic<uint32_t> write_idx_{0};
  std::atomic<uint32_t> read_idx_{0};
  std::atomic<int> last_note_{-1};
  std::atomic<uint64_t> last_note_ms_{0};
  std::atomic<uint64_t> last_activity_ms_{0};
  std::atomic<uint64_t> held_notes_lo_{0};
  std::atomic<uint64_t> held_notes_hi_{0};
};

}  // namespace rt_amp::midi
