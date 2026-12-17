#pragma once

#include "ui/UiState.h"

#include <clap/clap.h>

#include <memory>
#include <string>

namespace rt_amp::standalone {

class WinAudioMidiEngine final : public ui::StandaloneAudioBridge {
 public:
  explicit WinAudioMidiEngine(const clap_plugin_t* plugin);
  ~WinAudioMidiEngine() override;

  void set_parent_window(void* hwnd);
  bool start();
  void stop();

  std::string saved_last_preset_id() const;
  void save_last_preset_id(const std::string& preset_id);

  // ui::StandaloneAudioBridge
  void read_state(ui::StandaloneAudioState& out) override;
  void select_audio_driver(int index) override;
  void select_input_device(int index) override;
  void select_input_channel(int index) override;
  void select_output_device(int index) override;
  void select_sample_rate(int sample_rate) override;
  void select_buffer_size(int buffer_size) override;
  void open_audio_control_panel() override;
  void trigger_test_tone() override;
  void set_midi_input_enabled(int index, bool enabled) override;
  void refresh_devices() override;
  void complete_first_launch_setup() override;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace rt_amp::standalone
