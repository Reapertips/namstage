#pragma once

#include "assets/UserAssetLibrary.h"
#include "extfx/ExternalPluginTypes.h"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace rt_amp::assets {

struct BundleExternalPluginRef {
  std::string format;  // "vst3" or "au"
  std::string name;
  std::string vendor;
  std::string uid;
};

struct RigBundleImportResult {
  bool ok = false;
  std::string preset_name;
  std::string author;
  nlohmann::json preset_json;
  std::vector<BundleExternalPluginRef> required_external_plugins;
  int assets_extracted = 0;
  int assets_deduplicated = 0;
  std::string error;
};

struct ZipArchiveEntry {
  std::string path;
  std::vector<uint8_t> data;
};

// Pure C++ stored-ZIP (method 0 + IEEE CRC-32) helpers with strict bounds checks.
uint32_t crc32_ieee(const uint8_t* data, size_t size) noexcept;
std::string sha256_hex(const uint8_t* data, size_t size);

bool write_stored_zip(const std::filesystem::path& zip_path,
                      const std::vector<ZipArchiveEntry>& entries,
                      std::string& out_error);

bool read_stored_zip(const std::filesystem::path& zip_path,
                     std::vector<ZipArchiveEntry>& out_entries,
                     std::string& out_error);

// Exports the serialized rig state, collects all existing custom .nam/.wav assets referenced by
// top-level or chain slot fields, rewrites paths inside preset.json to relative assets/nams/ and
// assets/irs/ paths, writes manifest.json, and packages everything into a .namrig stored ZIP.
bool export_rig_bundle_to_file(const std::filesystem::path& bundle_path,
                                 const nlohmann::json& serialized_state,
                                 const std::string& preset_name,
                                 const std::string& author,
                                 const std::vector<BundleExternalPluginRef>& external_plugins,
                                 std::string& out_error);

// Reads a .namrig stored ZIP, extracts custom .nam/.wav assets into asset_lib (nams_dir/irs_dir)
// using SHA-256 content deduplication, remaps relative paths in preset.json to local paths, and
// returns the ready-to-apply preset_json plus required external plugins list.
RigBundleImportResult import_rig_bundle_from_file(const std::filesystem::path& bundle_path,
                                                  UserAssetLibrary& asset_lib);

}  // namespace rt_amp::assets
