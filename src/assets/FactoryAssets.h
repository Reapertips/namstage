#pragma once

#include <nlohmann/json.hpp>

#include <cstddef>
#include <cstdint>

namespace rt_amp::assets {

enum class AssetCategory : uint8_t {
  kDist = 0,
  kCrunch = 1,
  kLead = 2,
  kClean = 3,
  kSpecial = 4,
};

struct FactoryAmpDesc {
  const char* id;
  const char* display_name;
  const char* short_name;
  AssetCategory category;
  uint32_t blob_nam_index;
  double input_trim_db;
  double output_trim_db;
};

struct FactoryIrDesc {
  const char* id;
  const char* display_name;
  const char* short_name;
  const char* source_filename;
  uint32_t blob_ir_index;
};

struct FactoryDriveDesc {
  const char* id;
  const char* display_name;
  const char* short_name;
  uint32_t blob_nam_index;
  double input_trim_db;
  double output_trim_db;
};

struct FactoryFuzzDesc {
  const char* id;
  const char* display_name;
  const char* short_name;
  const char* subtitle;
  const char* source_filename;
  uint32_t blob_nam_index;
  double input_trim_db;
  double output_trim_db;
};

struct EmbeddedNamView {
  const float* weights = nullptr;
  size_t weights_count = 0;
  double head_scale = 0.0;
  double loudness_db = -18.0;
  double sample_rate = 48000.0;
};

struct EmbeddedIrView {
  const float* samples = nullptr;
  size_t num_frames = 0;
  uint32_t channels = 1;
  double sample_rate = 48000.0;
};

size_t factory_amp_count() noexcept;
const FactoryAmpDesc& factory_amp(size_t idx) noexcept;
int find_factory_amp_by_id(const char* id) noexcept;
int find_factory_amp_by_text(const char* text) noexcept;

size_t factory_ir_count() noexcept;
const FactoryIrDesc& factory_ir(size_t idx) noexcept;
int find_factory_ir_by_id(const char* id) noexcept;
int find_factory_ir_by_text(const char* text) noexcept;

size_t factory_drive_count() noexcept;
const FactoryDriveDesc& factory_drive(size_t idx) noexcept;
int find_factory_drive_by_id(const char* id) noexcept;

size_t factory_fuzz_count() noexcept;
const FactoryFuzzDesc& factory_fuzz(size_t idx) noexcept;
int find_factory_fuzz_by_id(const char* id) noexcept;

bool get_embedded_nam(uint32_t blob_nam_index, EmbeddedNamView& out) noexcept;
bool get_embedded_ir(uint32_t blob_ir_index, EmbeddedIrView& out) noexcept;

const nlohmann::json& shared_wavenet_base_config();
const char* asset_category_tag(AssetCategory cat) noexcept;

inline constexpr size_t kDefaultAmpIndex = 5;     // dist_12: [DIST] H&K TriAmp Mk2 Ch5
inline constexpr size_t kDefaultCabAIndex = 9;    // ir_34_rt_mixready_metal_massive_wall
inline constexpr size_t kDefaultCabBIndex = 8;    // ir_33_rt_mixready_metal_djent_cut

}  // namespace rt_amp::assets
