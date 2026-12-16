#pragma once

#include <functional>
#include <memory>
#include <string>

namespace rt_amp::ui {

class ExtFxEditorWindow {
 public:
  virtual ~ExtFxEditorWindow() = default;

  virtual bool is_open() const = 0;
  virtual void bring_to_front() = 0;
  virtual void close() = 0;

  static std::unique_ptr<ExtFxEditorWindow> open_vst3(
      const std::string& title, void* vst3_plug_view,
      std::function<void()> on_closed);

  static std::unique_ptr<ExtFxEditorWindow> open_au(
      const std::string& title, void* au_audio_unit,
      std::function<void()> on_closed);
};

}  // namespace rt_amp::ui
