#include "assets/FactoryAssets.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>

extern "C" {
extern const uint32_t kRtAmpFactoryAssetsWords[];
extern const size_t kRtAmpFactoryAssetsSize;
}

namespace rt_amp::assets {
namespace {

#include "assets/FactoryAssetTables.inl"

constexpr size_t kFactoryAmpCount = sizeof(kFactoryAmps) / sizeof(kFactoryAmps[0]);
constexpr size_t kFactoryDriveCount = sizeof(kFactoryDrives) / sizeof(kFactoryDrives[0]);
constexpr size_t kFactoryFuzzCount = sizeof(kFactoryFuzzes) / sizeof(kFactoryFuzzes[0]);
constexpr size_t kFactoryIrCount = sizeof(kFactoryIrs) / sizeof(kFactoryIrs[0]);

struct PackHeader {
  char magic[4];
  uint32_t version;
  uint32_t num_nams;
  uint32_t num_irs;
  uint32_t nam_table_off;
  uint32_t ir_table_off;
  uint32_t payload_off;
  uint32_t total_bytes;
};

struct NamEntry {
  uint32_t weights_off;
  uint32_t weights_count;
  double head_scale;
  double loudness_db;
  uint32_t sample_rate;
  uint32_t reserved;
};

struct IrEntry {
  uint32_t samples_off;
  uint32_t num_frames;
  uint32_t sample_rate;
  uint32_t channels;
};

static_assert(sizeof(PackHeader) == 32, "PackHeader layout mismatch");
static_assert(sizeof(NamEntry) == 32, "NamEntry layout mismatch");
static_assert(sizeof(IrEntry) == 16, "IrEntry layout mismatch");

const uint8_t* pack_bytes() noexcept {
  return reinterpret_cast<const uint8_t*>(kRtAmpFactoryAssetsWords);
}

bool read_valid_header(PackHeader& hdr) noexcept {
  if (kRtAmpFactoryAssetsSize < sizeof(PackHeader)) {
    return false;
  }
  std::memcpy(&hdr, pack_bytes(), sizeof(PackHeader));
  if (std::memcmp(hdr.magic, "RTAP", 4) != 0 || hdr.version != 1u) {
    return false;
  }
  if (hdr.total_bytes != kRtAmpFactoryAssetsSize) {
    return false;
  }
  if (hdr.nam_table_off < sizeof(PackHeader) || hdr.ir_table_off < hdr.nam_table_off ||
      hdr.payload_off < hdr.ir_table_off || hdr.payload_off > hdr.total_bytes) {
    return false;
  }
  const uint64_t nam_end =
      static_cast<uint64_t>(hdr.nam_table_off) + static_cast<uint64_t>(hdr.num_nams) * sizeof(NamEntry);
  const uint64_t ir_end =
      static_cast<uint64_t>(hdr.ir_table_off) + static_cast<uint64_t>(hdr.num_irs) * sizeof(IrEntry);
  return nam_end <= hdr.ir_table_off && ir_end <= hdr.payload_off;
}

bool icase_equals(const char* a, const char* b) noexcept {
  if (!a || !b) {
    return false;
  }
  while (*a && *b) {
    if (std::tolower(static_cast<unsigned char>(*a)) !=
        std::tolower(static_cast<unsigned char>(*b))) {
      return false;
    }
    ++a;
    ++b;
  }
  return *a == '\0' && *b == '\0';
}

bool parse_strict_index(const char* text, size_t limit, int& out_idx) noexcept {
  if (!text || !*text) {
    return false;
  }
  char* end = nullptr;
  const long val = std::strtol(text, &end, 10);
  if (end == text) {
    return false;
  }
  while (*end) {
    if (!std::isspace(static_cast<unsigned char>(*end))) {
      return false;
    }
    ++end;
  }
  if (val < 0 || static_cast<size_t>(val) >= limit) {
    return false;
  }
  out_idx = static_cast<int>(val);
  return true;
}

constexpr struct FallbackMapEntry {
  const char* old_key;
  const char* target_id;
} kLegacyAmpFallbacks[] = {
    {"dist_05", "dist_04"},
    {"dist_06", "dist_03"},
    {"dist_08", "dist_03"},
    {"dist_09", "dist_03"},
    {"dist_10", "dist_01"},
    {"dist_11", "dist_12"},
    {"dist_13", "dist_02"},
    {"dist_14", "crunch_02"},
    {"dist_15", "crunch_02"},
    {"dist_16", "dist_12"},
    {"crunch_01", "crunch_03"},
    {"crunch_04", "crunch_03"},
    {"crunch_05", "crunch_02"},
    {"crunch_06", "crunch_02"},
    {"crunch_08", "crunch_07"},
    {"crunch_09", "crunch_07"},
    {"crunch_12", "clean_02"},
    {"crunch_13", "crunch_10"},
    {"lead_04", "lead_03"},
    {"lead_06", "lead_01"},
    {"clean_05", "clean_03"},
    {"clean_06", "clean_02"},
    {"clean_07", "clean_04"},
    {"clean_08", "clean_02"},
    {"clean_09", "clean_01"},
    // Legacy display/short names for pruned models
    {"[DIST] Lichtlaerm Prometheus Ch3", "dist_04"},
    {"Lichtlaerm Prometheus Ch3", "dist_04"},
    {"[DIST] Lichtlaerm Prometheus Ch2", "dist_03"},
    {"Lichtlaerm Prometheus Ch2", "dist_03"},
    {"[DIST] Ampete One Ch4", "dist_03"},
    {"Ampete One Ch4", "dist_03"},
    {"[DIST] Ampete One Ch3", "dist_03"},
    {"Ampete One Ch3", "dist_03"},
    {"[DIST] Brunetti XL 2 Ch3", "dist_01"},
    {"Brunetti XL 2 Ch3", "dist_01"},
    {"[DIST] H&K TriAmp Mk2 Ch6", "dist_12"},
    {"H&K TriAmp Mk2 Ch6", "dist_12"},
    {"[DIST] Marshall JVM 210H Ch6", "dist_02"},
    {"Marshall JVM 210H Ch6", "dist_02"},
    {"[DIST] Marshall JMP 2203 Modded", "crunch_02"},
    {"Marshall JMP 2203 Modded", "crunch_02"},
    {"[DIST] Marshall 2204 Ch6", "crunch_02"},
    {"Marshall 2204 Ch6", "crunch_02"},
    {"[DIST] THC Sunset Ch5", "dist_12"},
    {"THC Sunset Ch5", "dist_12"},
    {"[CRUNCH] Soldano SLO100 Ch2", "crunch_03"},
    {"Soldano SLO100 Ch2", "crunch_03"},
    {"[CRUNCH] Marshall JMP 2203 Ch3", "crunch_03"},
    {"Marshall JMP 2203 Ch3", "crunch_03"},
    {"[CRUNCH] Marshall 2204 Ch3", "crunch_02"},
    {"Marshall 2204 Ch3", "crunch_02"},
    {"[CRUNCH] Marshall JVM 210H Ch3", "crunch_02"},
    {"Marshall JVM 210H Ch3", "crunch_02"},
    {"[CRUNCH] Orange OD120 Ch3", "crunch_07"},
    {"Orange OD120 Ch3", "crunch_07"},
    {"[CRUNCH] Orange ORS100 Ch2", "crunch_07"},
    {"Orange ORS100 Ch2", "crunch_07"},
    {"[CRUNCH] Fender Deluxe Breakup", "clean_02"},
    {"Fender Deluxe Breakup", "clean_02"},
    {"[CRUNCH] Bad Cat Mini Cat Ch2", "crunch_10"},
    {"Bad Cat Mini Cat Ch2", "crunch_10"},
    {"[LEAD] Ampete One Ch3 Vocal", "lead_03"},
    {"Ampete One Ch3 Vocal", "lead_03"},
    {"[LEAD] Brunetti XL 2 Ch3 Creamy", "lead_01"},
    {"Brunetti XL 2 Ch3 Creamy", "lead_01"},
    {"[CLEAN] Soldano SLO100 Ch1", "clean_03"},
    {"Soldano SLO100 Ch1", "clean_03"},
    {"[CLEAN] Sebago Texas Flood Ch1", "clean_02"},
    {"Sebago Texas Flood Ch1", "clean_02"},
    {"[CLEAN] H&K TriAmp Mk2 Ch1", "clean_04"},
    {"H&K TriAmp Mk2 Ch1", "clean_04"},
    {"[CLEAN] Bad Cat Mini Cat Ch1", "clean_02"},
    {"Bad Cat Mini Cat Ch1", "clean_02"},
    {"[CLEAN] Riffsmith Clean", "clean_01"},
    {"Riffsmith Clean", "clean_01"},
};

constexpr FallbackMapEntry kLegacyIrFallbacks[] = {
    {"ir_08_rt_guitar_cab_ir", "ir_30_rt_mixready_metal_tight_v30_dv77"},
    {"08_RT_Guitar_Cab_IR.wav", "ir_30_rt_mixready_metal_tight_v30_dv77"},
    {"Guitar Cab IR", "ir_30_rt_mixready_metal_tight_v30_dv77"},
    {"ir_10_cab_eminence_governor", "ir_31_rt_mixready_metal_modern_mesa_57"},
    {"10_Cab_Eminence_Governor.wav", "ir_31_rt_mixready_metal_modern_mesa_57"},
    {"Eminence Governor", "ir_31_rt_mixready_metal_modern_mesa_57"},
    {"ir_11_cab_mesa_4x12_os", "ir_31_rt_mixready_metal_modern_mesa_57"},
    {"11_Cab_Mesa_4x12_OS.wav", "ir_31_rt_mixready_metal_modern_mesa_57"},
    {"Mesa 4x12 OS", "ir_31_rt_mixready_metal_modern_mesa_57"},
    {"ir_13_cab_classic_balanced", "ir_36_rt_mixready_crunch_warm_studio"},
    {"13_Cab_Classic_Balanced.wav", "ir_36_rt_mixready_crunch_warm_studio"},
    {"Classic Balanced", "ir_36_rt_mixready_crunch_warm_studio"},
    {"ir_14_cab_classic_bright_sm57", "ir_38_rt_mixready_lead_cutting_v30"},
    {"14_Cab_Classic_Bright_SM57.wav", "ir_38_rt_mixready_lead_cutting_v30"},
    {"Classic Bright SM57", "ir_38_rt_mixready_lead_cutting_v30"},
    {"ir_16_cab_volum_g65_vintage", "ir_35_rt_mixready_crunch_brit_g65_greenback"},
    {"16_Cab_VoLum_G65_Vintage.wav", "ir_35_rt_mixready_crunch_brit_g65_greenback"},
    {"G65 Vintage", "ir_35_rt_mixready_crunch_brit_g65_greenback"},
    {"ir_17_cab_volum_v30_studio", "ir_38_rt_mixready_lead_cutting_v30"},
    {"17_Cab_VoLum_V30_Studio.wav", "ir_38_rt_mixready_lead_cutting_v30"},
    {"V30 Studio", "ir_38_rt_mixready_lead_cutting_v30"},
    {"ir_19_cab_t3k_studio_b", "ir_18_cab_t3k_studio_a"},
    {"19_Cab_T3K_Studio_B.wav", "ir_18_cab_t3k_studio_a"},
    {"Studio B", "ir_18_cab_t3k_studio_a"},
    {"ir_20_cab_jester_dv77_tight_bright", "ir_30_rt_mixready_metal_tight_v30_dv77"},
    {"20_Cab_Jester_DV77_Tight_Bright.wav", "ir_30_rt_mixready_metal_tight_v30_dv77"},
    {"DV77 Tight Bright", "ir_30_rt_mixready_metal_tight_v30_dv77"},
    {"ir_21_cab_jester_dv77_tight_dark", "ir_32_rt_mixready_metal_dark_royer_v30"},
    {"21_Cab_Jester_DV77_Tight_Dark.wav", "ir_32_rt_mixready_metal_dark_royer_v30"},
    {"DV77 Tight Dark", "ir_32_rt_mixready_metal_dark_royer_v30"},
    {"ir_22_cab_jester_classic_v30_mid", "ir_34_rt_mixready_metal_massive_wall"},
    {"22_Cab_Jester_Classic_V30_Mid.wav", "ir_34_rt_mixready_metal_massive_wall"},
    {"Classic V30 Mid", "ir_34_rt_mixready_metal_massive_wall"},
    {"ir_23_cab_jester_classic_v30_dark_e606", "ir_32_rt_mixready_metal_dark_royer_v30"},
    {"23_Cab_Jester_Classic_V30_Dark_e606.wav", "ir_32_rt_mixready_metal_dark_royer_v30"},
    {"Classic V30 Dark e606", "ir_32_rt_mixready_metal_dark_royer_v30"},
    {"ir_24_cab_jester_heavy_rockdriver_bright", "ir_33_rt_mixready_metal_djent_cut"},
    {"24_Cab_Jester_Heavy_Rockdriver_Bright.wav", "ir_33_rt_mixready_metal_djent_cut"},
    {"Heavy Rockdriver Bright", "ir_33_rt_mixready_metal_djent_cut"},
    {"ir_25_cab_jester_heavy_rockdriver_dark", "ir_32_rt_mixready_metal_dark_royer_v30"},
    {"25_Cab_Jester_Heavy_Rockdriver_Dark.wav", "ir_32_rt_mixready_metal_dark_royer_v30"},
    {"Heavy Rockdriver Dark", "ir_32_rt_mixready_metal_dark_royer_v30"},
    {"ir_27_cab_emerald_greenback_sm57_b", "ir_26_cab_emerald_greenback_sm57_a"},
    {"27_Cab_Emerald_Greenback_SM57_B.wav", "ir_26_cab_emerald_greenback_sm57_a"},
    {"Greenback SM57 B", "ir_26_cab_emerald_greenback_sm57_a"},
    {"ir_28_cab_emerald_greenback_e606_a", "ir_35_rt_mixready_crunch_brit_g65_greenback"},
    {"28_Cab_Emerald_Greenback_e606_A.wav", "ir_35_rt_mixready_crunch_brit_g65_greenback"},
    {"Greenback e606 A", "ir_35_rt_mixready_crunch_brit_g65_greenback"},
    {"ir_29_cab_emerald_greenback_e606_dark", "ir_12_cab_marshall_4x12_royer"},
    {"29_Cab_Emerald_Greenback_e606_Dark.wav", "ir_12_cab_marshall_4x12_royer"},
    {"Greenback e606 Dark", "ir_12_cab_marshall_4x12_royer"},
};

}  // namespace

size_t factory_amp_count() noexcept { return kFactoryAmpCount; }

const FactoryAmpDesc& factory_amp(size_t idx) noexcept {
  return kFactoryAmps[std::min(idx, kFactoryAmpCount - 1)];
}

int find_factory_amp_by_id(const char* id) noexcept {
  if (!id || !*id) {
    return -1;
  }
  for (size_t i = 0; i < kFactoryAmpCount; ++i) {
    if (icase_equals(kFactoryAmps[i].id, id)) {
      return static_cast<int>(i);
    }
  }
  for (const auto& entry : kLegacyAmpFallbacks) {
    if (icase_equals(entry.old_key, id)) {
      for (size_t i = 0; i < kFactoryAmpCount; ++i) {
        if (icase_equals(kFactoryAmps[i].id, entry.target_id)) {
          return static_cast<int>(i);
        }
      }
    }
  }
  return -1;
}

int find_factory_amp_by_text(const char* text) noexcept {
  if (!text || !*text) {
    return -1;
  }
  for (size_t i = 0; i < kFactoryAmpCount; ++i) {
    if (icase_equals(kFactoryAmps[i].display_name, text) ||
        icase_equals(kFactoryAmps[i].short_name, text) ||
        icase_equals(kFactoryAmps[i].id, text)) {
      return static_cast<int>(i);
    }
  }
  for (const auto& entry : kLegacyAmpFallbacks) {
    if (icase_equals(entry.old_key, text)) {
      for (size_t i = 0; i < kFactoryAmpCount; ++i) {
        if (icase_equals(kFactoryAmps[i].id, entry.target_id)) {
          return static_cast<int>(i);
        }
      }
    }
  }
  int parsed = -1;
  if (parse_strict_index(text, kFactoryAmpCount, parsed)) {
    return parsed;
  }
  return -1;
}

size_t factory_ir_count() noexcept { return kFactoryIrCount; }

const FactoryIrDesc& factory_ir(size_t idx) noexcept {
  return kFactoryIrs[std::min(idx, kFactoryIrCount - 1)];
}

int find_factory_ir_by_id(const char* id) noexcept {
  if (!id || !*id) {
    return -1;
  }
  for (size_t i = 0; i < kFactoryIrCount; ++i) {
    if (icase_equals(kFactoryIrs[i].id, id)) {
      return static_cast<int>(i);
    }
  }
  for (const auto& entry : kLegacyIrFallbacks) {
    if (icase_equals(entry.old_key, id)) {
      for (size_t i = 0; i < kFactoryIrCount; ++i) {
        if (icase_equals(kFactoryIrs[i].id, entry.target_id)) {
          return static_cast<int>(i);
        }
      }
    }
  }
  return -1;
}

int find_factory_ir_by_text(const char* text) noexcept {
  if (!text || !*text) {
    return -1;
  }
  for (size_t i = 0; i < kFactoryIrCount; ++i) {
    if (icase_equals(kFactoryIrs[i].display_name, text) ||
        icase_equals(kFactoryIrs[i].short_name, text) ||
        icase_equals(kFactoryIrs[i].source_filename, text) ||
        icase_equals(kFactoryIrs[i].id, text)) {
      return static_cast<int>(i);
    }
  }
  for (const auto& entry : kLegacyIrFallbacks) {
    if (icase_equals(entry.old_key, text)) {
      for (size_t i = 0; i < kFactoryIrCount; ++i) {
        if (icase_equals(kFactoryIrs[i].id, entry.target_id)) {
          return static_cast<int>(i);
        }
      }
    }
  }
  int parsed = -1;
  if (parse_strict_index(text, kFactoryIrCount, parsed)) {
    return parsed;
  }
  return -1;
}

size_t factory_drive_count() noexcept { return kFactoryDriveCount; }

const FactoryDriveDesc& factory_drive(size_t idx) noexcept {
  return kFactoryDrives[std::min(idx, kFactoryDriveCount - 1)];
}

int find_factory_drive_by_id(const char* id) noexcept {
  if (!id || !*id) {
    return -1;
  }
  for (size_t i = 0; i < kFactoryDriveCount; ++i) {
    if (icase_equals(kFactoryDrives[i].id, id)) {
      return static_cast<int>(i);
    }
  }
  return -1;
}

size_t factory_fuzz_count() noexcept { return kFactoryFuzzCount; }

const FactoryFuzzDesc& factory_fuzz(size_t idx) noexcept {
  return kFactoryFuzzes[std::min(idx, kFactoryFuzzCount - 1)];
}

int find_factory_fuzz_by_id(const char* id) noexcept {
  if (!id || !*id) {
    return -1;
  }
  for (size_t i = 0; i < kFactoryFuzzCount; ++i) {
    if (icase_equals(kFactoryFuzzes[i].id, id)) {
      return static_cast<int>(i);
    }
  }
  return -1;
}

bool get_embedded_nam(uint32_t blob_nam_index, EmbeddedNamView& out) noexcept {
  PackHeader hdr{};
  if (!read_valid_header(hdr) || blob_nam_index >= hdr.num_nams) {
    return false;
  }
  NamEntry entry{};
  std::memcpy(&entry, pack_bytes() + hdr.nam_table_off + blob_nam_index * sizeof(NamEntry),
              sizeof(NamEntry));

  const uint64_t byte_len = static_cast<uint64_t>(entry.weights_count) * sizeof(float);
  if (entry.weights_count == 0 || entry.weights_off < hdr.payload_off ||
      (entry.weights_off & 3u) != 0u ||
      static_cast<uint64_t>(entry.weights_off) + byte_len > hdr.total_bytes ||
      entry.sample_rate == 0u) {
    return false;
  }

  out.weights = reinterpret_cast<const float*>(pack_bytes() + entry.weights_off);
  out.weights_count = entry.weights_count;
  out.head_scale = entry.head_scale;
  out.loudness_db = entry.loudness_db;
  out.sample_rate = static_cast<double>(entry.sample_rate);
  return true;
}

bool get_embedded_ir(uint32_t blob_ir_index, EmbeddedIrView& out) noexcept {
  PackHeader hdr{};
  if (!read_valid_header(hdr) || blob_ir_index >= hdr.num_irs) {
    return false;
  }
  IrEntry entry{};
  std::memcpy(&entry, pack_bytes() + hdr.ir_table_off + blob_ir_index * sizeof(IrEntry),
              sizeof(IrEntry));

  const uint64_t byte_len =
      static_cast<uint64_t>(entry.num_frames) * static_cast<uint64_t>(entry.channels) * sizeof(float);
  if (entry.num_frames == 0 || (entry.channels != 1u && entry.channels != 2u) ||
      entry.samples_off < hdr.payload_off || (entry.samples_off & 3u) != 0u ||
      static_cast<uint64_t>(entry.samples_off) + byte_len > hdr.total_bytes ||
      entry.sample_rate == 0u) {
    return false;
  }

  out.samples = reinterpret_cast<const float*>(pack_bytes() + entry.samples_off);
  out.num_frames = entry.num_frames;
  out.channels = entry.channels;
  out.sample_rate = static_cast<double>(entry.sample_rate);
  return true;
}

const nlohmann::json& shared_wavenet_base_config() {
  static const nlohmann::json kConfig = nlohmann::json::parse(kSharedWaveNetBaseConfigJson);
  return kConfig;
}

const char* asset_category_tag(AssetCategory cat) noexcept {
  switch (cat) {
    case AssetCategory::kDist: return "DIST";
    case AssetCategory::kCrunch: return "CRUNCH";
    case AssetCategory::kLead: return "LEAD";
    case AssetCategory::kClean: return "CLEAN";
    case AssetCategory::kSpecial: return "SPECIAL";
  }
  return "DIST";
}

}  // namespace rt_amp::assets
