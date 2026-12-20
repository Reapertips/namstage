#pragma once

#include "ui/UiRenderer.h"
#include "ui/UiState.h"

#include <cstdint>
#include <memory>
#include <string>

namespace rt_amp::ui {

class UiPlatformView {
 public:
  virtual ~UiPlatformView() = default;

  virtual bool create(UiHostBridge* bridge, double initial_scale) = 0;
  virtual bool set_parent(void* native_parent) = 0;
  virtual bool set_size(uint32_t width, uint32_t height) = 0;
  virtual bool set_scale(double scale) = 0;
  virtual bool show() = 0;
  virtual bool hide() = 0;
  virtual void destroy() = 0;
  virtual void request_redraw() = 0;
  virtual bool open_file_dialog(CustomSlot slot, std::string& out_path) = 0;
  virtual bool open_files_dialog(CustomSlot slot, std::vector<std::string>& out_paths) {
    out_paths.clear();
    std::string single;
    if (open_file_dialog(slot, single) && !single.empty()) {
      out_paths.push_back(std::move(single));
      return true;
    }
    return false;
  }
  virtual bool open_slot_nam_dialog(int32_t uid, std::string& out_path) {
    (void)uid;
    return open_file_dialog(CustomSlot::kAmpNam, out_path);
  }
  virtual bool open_slot_vst3_dialog(int32_t /*uid*/, std::string& /*out_path*/) { return false; }
  virtual bool save_bundle_dialog(const std::string& /*default_name*/, std::string& /*out_path*/) {
    return false;
  }
  virtual bool open_bundle_dialog(std::string& /*out_path*/) { return false; }
  virtual bool open_image_dialog(std::string& /*out_path*/) { return false; }
  virtual bool save_wav_dialog(const std::string& /*default_name*/, std::string& /*out_path*/) {
    return false;
  }
  virtual bool open_directory_dialog(const std::string& /*title*/, std::string& /*out_dir*/) {
    return false;
  }
  virtual bool open_folder(const std::string& dir_path) = 0;
  virtual bool reveal_in_finder(const std::string& /*file_path*/) { return false; }
  virtual bool move_file_to_trash(const std::string& /*file_path*/) { return false; }

  static std::unique_ptr<UiPlatformView> create_native();
};

}  // namespace rt_amp::ui
