#include "extfx/ExternalPluginTypes.h"

#include "pluginterfaces/vst/ivstaudioprocessor.h"
#include "public.sdk/source/vst/hosting/module.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <iostream>
#include <string>
#include <vector>

namespace {

bool is_pure_instrument_only(const std::string& subcats) {
  std::string low;
  low.reserve(subcats.size());
  for (char c : subcats) {
    low.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  }
  const bool has_inst = (low.find("instrument") != std::string::npos);
  const bool has_fx = (low.find("fx") != std::string::npos);
  return has_inst && !has_fx;
}

}  // namespace

int main(int argc, char** argv) {
  std::string bundle_path;
  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    if (arg == "--probe" && i + 1 < argc) {
      bundle_path = argv[++i];
    }
  }
  if (bundle_path.empty()) {
    std::cout << "[]" << std::endl;
    return 1;
  }

  std::string err;
  auto mod = VST3::Hosting::Module::create(bundle_path, err);
  if (!mod) {
    std::cerr << err << std::endl;
    std::cout << "[]" << std::endl;
    return 2;
  }

  nlohmann::json out = nlohmann::json::array();
  const auto& factory = mod->getFactory();
  const auto finfo = factory.info();

  for (const auto& ci : factory.classInfos()) {
    if (ci.category() != kVstAudioEffectClass) continue;
    const std::string sub = ci.subCategoriesString();
    if (is_pure_instrument_only(sub)) continue;
    const std::string vendor = ci.vendor().empty() ? finfo.vendor() : ci.vendor();
    const std::string uid = ci.ID().toString();
    if (rt_amp::extfx::is_self_plugin(ci.name(), uid, bundle_path)) continue;

    out.push_back({
        {"format", "vst3"},
        {"name", ci.name()},
        {"vendor", vendor},
        {"uid", uid},
        {"path", bundle_path},
        {"sub_categories", sub},
        {"version", ci.version()},
    });
  }

  std::cout << out.dump() << std::endl;
  return 0;
}
