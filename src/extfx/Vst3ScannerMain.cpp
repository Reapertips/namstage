#include "extfx/ExternalPluginTypes.h"

#include "pluginterfaces/vst/ivstaudioprocessor.h"
#include "public.sdk/source/vst/hosting/module.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <vector>

namespace fs = std::filesystem;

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

// Steinberg's moduleinfo.json allows trailing commas before '}' or ']'.
std::string strip_json_trailing_commas(const std::string& in) {
  std::string out;
  out.reserve(in.size());
  bool in_str = false;
  bool escaped = false;
  for (size_t i = 0; i < in.size(); ++i) {
    const char c = in[i];
    if (in_str) {
      out.push_back(c);
      if (escaped) {
        escaped = false;
      } else if (c == '\\') {
        escaped = true;
      } else if (c == '"') {
        in_str = false;
      }
      continue;
    }
    if (c == '"') {
      in_str = true;
      out.push_back(c);
      continue;
    }
    if (c == ',') {
      size_t j = i + 1;
      while (j < in.size() &&
             std::isspace(static_cast<unsigned char>(in[j]))) {
        ++j;
      }
      if (j < in.size() && (in[j] == '}' || in[j] == ']')) {
        continue;
      }
    }
    out.push_back(c);
  }
  return out;
}

std::string to_upper_copy(std::string s) {
  for (char& c : s) {
    c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
  }
  return s;
}

bool try_read_moduleinfo_json(const std::string& bundle_path, nlohmann::json& out) {
  std::error_code ec;
  const fs::path mi_path = fs::path(bundle_path) / "Contents" / "Resources" / "moduleinfo.json";
  if (!fs::exists(mi_path, ec) || !fs::is_regular_file(mi_path, ec)) return false;

  std::ifstream ifs(mi_path, std::ios::binary);
  if (!ifs.is_open()) return false;
  const std::string raw((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
  if (raw.empty()) return false;

  const auto root = nlohmann::json::parse(strip_json_trailing_commas(raw), nullptr, false);
  if (!root.is_object() || !root.contains("Classes") || !root["Classes"].is_array()) {
    return false;
  }

  std::string factory_vendor;
  if (root.contains("Factory Info") && root["Factory Info"].is_object()) {
    factory_vendor = root["Factory Info"].value("Vendor", "");
  }

  out = nlohmann::json::array();
  for (const auto& ci : root["Classes"]) {
    if (!ci.is_object()) continue;
    if (ci.value("Category", "") != kVstAudioEffectClass) continue;

    std::string sub;
    if (ci.contains("Sub Categories") && ci["Sub Categories"].is_array()) {
      for (const auto& sc : ci["Sub Categories"]) {
        if (!sc.is_string()) continue;
        if (!sub.empty()) sub.push_back('|');
        sub += sc.get<std::string>();
      }
    } else if (ci.contains("Sub Categories") && ci["Sub Categories"].is_string()) {
      sub = ci["Sub Categories"].get<std::string>();
    }
    if (is_pure_instrument_only(sub)) continue;

    const std::string name = ci.value("Name", "");
    const std::string cid = to_upper_copy(ci.value("CID", ""));
    if (name.empty() || cid.empty()) continue;
    if (rt_amp::extfx::is_self_plugin(name, cid, bundle_path)) continue;

    std::string vendor = ci.value("Vendor", "");
    if (vendor.empty()) vendor = factory_vendor;

    out.push_back({
        {"format", "vst3"},
        {"name", name},
        {"vendor", vendor},
        {"uid", cid},
        {"path", bundle_path},
        {"sub_categories", sub},
        {"version", ci.value("Version", "")},
    });
  }
  return true;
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

  // Prefer reading moduleinfo.json directly so we avoid loading plugin DLLs
  // (and triggering plugin init code / antivirus warnings) whenever possible.
  nlohmann::json out = nlohmann::json::array();
  if (try_read_moduleinfo_json(bundle_path, out)) {
    std::cout << out.dump() << std::endl;
    return 0;
  }

  std::string err;
  auto mod = VST3::Hosting::Module::create(bundle_path, err);
  if (!mod) {
    std::cerr << err << std::endl;
    std::cout << "[]" << std::endl;
    return 2;
  }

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
