#pragma once

#include "extfx/ExternalPluginBackend.h"
#include "extfx/ExternalPluginTypes.h"

#include <memory>
#include <string>
#include <vector>

namespace rt_amp::extfx {

#ifdef __APPLE__
std::vector<ExternalPluginEntry> enumerate_macos_audio_units();
std::unique_ptr<ExternalPluginBackend> create_macos_au_backend(const std::string& uid,
                                                               std::string& out_error);
#endif

}  // namespace rt_amp::extfx
