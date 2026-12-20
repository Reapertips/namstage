#include "assets/RigBundle.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fstream>
#include <unordered_map>

namespace rt_amp::assets {
namespace {

constexpr uint32_t kZipLocalSig = 0x04034B50u;
constexpr uint32_t kZipCentralSig = 0x02014B50u;
constexpr uint32_t kZipEocdSig = 0x06054B50u;
constexpr uint64_t kMaxEntryBytes = 128ull * 1024ull * 1024ull;
constexpr uint64_t kMaxTotalBytes = 512ull * 1024ull * 1024ull;

void push_u16(std::vector<uint8_t>& out, uint16_t v) {
  out.push_back(static_cast<uint8_t>(v & 0xFFu));
  out.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
}

void push_u32(std::vector<uint8_t>& out, uint32_t v) {
  out.push_back(static_cast<uint8_t>(v & 0xFFu));
  out.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
  out.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
  out.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
}

uint16_t read_u16(const uint8_t* p) noexcept {
  return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

uint32_t read_u32(const uint8_t* p) noexcept {
  return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
         (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

bool read_file_bytes(const std::filesystem::path& p, std::vector<uint8_t>& out, uint64_t max_bytes) {
  out.clear();
  std::error_code ec;
  if (!std::filesystem::is_regular_file(p, ec)) return false;
  const uint64_t sz = std::filesystem::file_size(p, ec);
  if (ec || sz > max_bytes) return false;
  std::ifstream in(p, std::ios::binary);
  if (!in.is_open()) return false;
  out.resize(static_cast<size_t>(sz));
  if (sz > 0) {
    in.read(reinterpret_cast<char*>(out.data()), static_cast<std::streamsize>(sz));
    if (!in) return false;
  }
  return true;
}

bool is_safe_archive_rel_path(const std::string& s) {
  if (s.empty() || s.size() > 512u) return false;
  if (s.front() == '/' || s.front() == '\\') return false;
  if (s.find('\\') != std::string::npos) return false;
  if (s.find('\0') != std::string::npos) return false;
  size_t pos = 0;
  while (pos <= s.size()) {
    const size_t next = s.find('/', pos);
    const std::string seg =
        (next == std::string::npos) ? s.substr(pos) : s.substr(pos, next - pos);
    if (seg == ".." || seg == ".") return false;
    if (next == std::string::npos) break;
    pos = next + 1;
  }
  return true;
}

std::string sanitize_asset_filename(const std::string& filename) {
  std::string out;
  out.reserve(filename.size());
  for (unsigned char c : filename) {
    if (std::isalnum(c) || c == '.' || c == '-' || c == '_') {
      out.push_back(static_cast<char>(c));
    } else if (c == ' ') {
      out.push_back('_');
    }
  }
  while (!out.empty() && out.front() == '.') out.erase(out.begin());
  return out.empty() ? std::string("asset.bin") : out;
}

std::string current_iso8601_utc() {
  const auto now = std::chrono::system_clock::now();
  const std::time_t tt = std::chrono::system_clock::to_time_t(now);
  std::tm tm_utc{};
#if defined(_WIN32)
  gmtime_s(&tm_utc, &tt);
#else
  gmtime_r(&tt, &tm_utc);
#endif
  char buf[32]{};
  std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02dZ",
                tm_utc.tm_year + 1900, tm_utc.tm_mon + 1, tm_utc.tm_mday,
                tm_utc.tm_hour, tm_utc.tm_min, tm_utc.tm_sec);
  return buf;
}

std::unordered_map<std::string, std::filesystem::path> index_dir_by_sha256(
    const std::filesystem::path& dir) {
  std::unordered_map<std::string, std::filesystem::path> map;
  std::error_code ec;
  if (!std::filesystem::exists(dir, ec)) return map;
  for (const auto& it : std::filesystem::directory_iterator(dir, ec)) {
    if (!it.is_regular_file(ec)) continue;
    std::vector<uint8_t> bytes;
    if (read_file_bytes(it.path(), bytes, kMaxEntryBytes)) {
      map.emplace(sha256_hex(bytes.data(), bytes.size()), it.path());
    }
  }
  return map;
}

}  // namespace

uint32_t crc32_ieee(const uint8_t* data, size_t size) noexcept {
  uint32_t crc = 0xFFFFFFFFu;
  for (size_t i = 0; i < size; ++i) {
    crc ^= data[i];
    for (int b = 0; b < 8; ++b) {
      crc = (crc & 1u) ? ((crc >> 1) ^ 0xEDB88320u) : (crc >> 1);
    }
  }
  return crc ^ 0xFFFFFFFFu;
}

std::string sha256_hex(const uint8_t* data, size_t size) {
  static constexpr std::array<uint32_t, 64> kK = {
      0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
      0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
      0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
      0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
      0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
      0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
      0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
      0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u};
  std::array<uint32_t, 8> h = {
      0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
      0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u};

  auto rotr = [](uint32_t x, uint32_t n) noexcept -> uint32_t {
    return (x >> n) | (x << (32u - n));
  };

  const uint64_t bit_len = static_cast<uint64_t>(size) * 8ull;
  std::vector<uint8_t> msg;
  msg.reserve(size + 72u);
  if (size > 0 && data) msg.insert(msg.end(), data, data + size);
  msg.push_back(0x80u);
  while ((msg.size() % 64u) != 56u) msg.push_back(0x00u);
  for (int i = 7; i >= 0; --i) {
    msg.push_back(static_cast<uint8_t>((bit_len >> (i * 8)) & 0xFFu));
  }

  for (size_t off = 0; off < msg.size(); off += 64u) {
    std::array<uint32_t, 64> w{};
    for (size_t i = 0; i < 16u; ++i) {
      const size_t p = off + i * 4u;
      w[i] = (static_cast<uint32_t>(msg[p]) << 24) |
             (static_cast<uint32_t>(msg[p + 1u]) << 16) |
             (static_cast<uint32_t>(msg[p + 2u]) << 8) |
             static_cast<uint32_t>(msg[p + 3u]);
    }
    for (size_t i = 16u; i < 64u; ++i) {
      const uint32_t s0 = rotr(w[i - 15u], 7u) ^ rotr(w[i - 15u], 18u) ^ (w[i - 15u] >> 3);
      const uint32_t s1 = rotr(w[i - 2u], 17u) ^ rotr(w[i - 2u], 19u) ^ (w[i - 2u] >> 10);
      w[i] = w[i - 16u] + s0 + w[i - 7u] + s1;
    }
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
    for (size_t i = 0; i < 64u; ++i) {
      const uint32_t S1 = rotr(e, 6u) ^ rotr(e, 11u) ^ rotr(e, 25u);
      const uint32_t ch = (e & f) ^ ((~e) & g);
      const uint32_t temp1 = hh + S1 + ch + kK[i] + w[i];
      const uint32_t S0 = rotr(a, 2u) ^ rotr(a, 13u) ^ rotr(a, 22u);
      const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
      const uint32_t temp2 = S0 + maj;
      hh = g;
      g = f;
      f = e;
      e = d + temp1;
      d = c;
      c = b;
      b = a;
      a = temp1 + temp2;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d;
    h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
  }

  static constexpr char kHex[] = "0123456789abcdef";
  std::string out(64u, '0');
  for (size_t i = 0; i < 8u; ++i) {
    for (int j = 7; j >= 0; --j) {
      out[i * 8u + static_cast<size_t>(7 - j)] = kHex[(h[i] >> (j * 4)) & 0xFu];
    }
  }
  return out;
}

bool write_stored_zip(const std::filesystem::path& zip_path,
                      const std::vector<ZipArchiveEntry>& entries,
                      std::string& out_error) {
  out_error.clear();
  if (entries.size() > 65535u) {
    out_error = "Too many archive entries";
    return false;
  }

  struct CentralMeta {
    uint32_t crc = 0;
    uint32_t size = 0;
    uint32_t offset = 0;
    std::string path;
  };
  std::vector<uint8_t> archive;
  std::vector<CentralMeta> metas;
  metas.reserve(entries.size());

  for (const auto& entry : entries) {
    if (!is_safe_archive_rel_path(entry.path)) {
      out_error = "Unsafe archive path: " + entry.path;
      return false;
    }
    if (entry.data.size() > kMaxEntryBytes ||
        archive.size() + entry.data.size() > 0xFFFFFFFFull) {
      out_error = "Archive entry exceeds size limit";
      return false;
    }
    const uint32_t local_off = static_cast<uint32_t>(archive.size());
    const uint32_t sz = static_cast<uint32_t>(entry.data.size());
    const uint32_t crc = crc32_ieee(entry.data.data(), entry.data.size());
    const uint16_t name_len = static_cast<uint16_t>(entry.path.size());

    // Local File Header
    push_u32(archive, kZipLocalSig);
    push_u16(archive, 20u);  // version needed 2.0
    push_u16(archive, 0x0800u);  // UTF-8 filename flag
    push_u16(archive, 0u);  // compression method: stored (0)
    push_u16(archive, 0u);
    push_u16(archive, 0u);
    push_u32(archive, crc);
    push_u32(archive, sz);
    push_u32(archive, sz);
    push_u16(archive, name_len);
    push_u16(archive, 0u);  // extra len
    archive.insert(archive.end(), entry.path.begin(), entry.path.end());
    archive.insert(archive.end(), entry.data.begin(), entry.data.end());

    metas.push_back({crc, sz, local_off, entry.path});
  }

  const uint32_t cd_offset = static_cast<uint32_t>(archive.size());
  for (const auto& m : metas) {
    const uint16_t name_len = static_cast<uint16_t>(m.path.size());
    push_u32(archive, kZipCentralSig);
    push_u16(archive, 20u);
    push_u16(archive, 20u);
    push_u16(archive, 0x0800u);
    push_u16(archive, 0u);  // stored
    push_u16(archive, 0u);
    push_u16(archive, 0u);
    push_u32(archive, m.crc);
    push_u32(archive, m.size);
    push_u32(archive, m.size);
    push_u16(archive, name_len);
    push_u16(archive, 0u);
    push_u16(archive, 0u);
    push_u16(archive, 0u);
    push_u16(archive, 0u);
    push_u32(archive, 0u);
    push_u32(archive, m.offset);
    archive.insert(archive.end(), m.path.begin(), m.path.end());
  }
  const uint32_t cd_size = static_cast<uint32_t>(archive.size()) - cd_offset;

  // EOCD
  push_u32(archive, kZipEocdSig);
  push_u16(archive, 0u);
  push_u16(archive, 0u);
  push_u16(archive, static_cast<uint16_t>(metas.size()));
  push_u16(archive, static_cast<uint16_t>(metas.size()));
  push_u32(archive, cd_size);
  push_u32(archive, cd_offset);
  push_u16(archive, 0u);

  std::error_code ec;
  if (zip_path.has_parent_path()) {
    std::filesystem::create_directories(zip_path.parent_path(), ec);
  }
  std::ofstream out(zip_path, std::ios::binary | std::ios::trunc);
  if (!out.is_open()) {
    out_error = "Could not open output file: " + zip_path.string();
    return false;
  }
  out.write(reinterpret_cast<const char*>(archive.data()),
            static_cast<std::streamsize>(archive.size()));
  if (!out) {
    out_error = "Failed writing bundle archive";
    return false;
  }
  return true;
}

bool read_stored_zip(const std::filesystem::path& zip_path,
                     std::vector<ZipArchiveEntry>& out_entries,
                     std::string& out_error) {
  out_entries.clear();
  out_error.clear();
  std::vector<uint8_t> buf;
  if (!read_file_bytes(zip_path, buf, kMaxTotalBytes)) {
    out_error = "Could not read .namrig archive";
    return false;
  }
  if (buf.size() < 22u) {
    out_error = "Invalid or truncated .namrig archive";
    return false;
  }

  size_t eocd_pos = std::string::npos;
  const size_t min_search = (buf.size() > 65557u) ? (buf.size() - 65557u) : 0u;
  for (size_t pos = buf.size() - 22u;; --pos) {
    if (read_u32(buf.data() + pos) == kZipEocdSig) {
      eocd_pos = pos;
      break;
    }
    if (pos == min_search) break;
  }
  if (eocd_pos == std::string::npos) {
    out_error = "Missing ZIP end-of-central-directory";
    return false;
  }

  const uint16_t total_entries = read_u16(buf.data() + eocd_pos + 10u);
  const uint32_t cd_size = read_u32(buf.data() + eocd_pos + 12u);
  const uint32_t cd_offset = read_u32(buf.data() + eocd_pos + 16u);
  if (static_cast<uint64_t>(cd_offset) + cd_size > eocd_pos) {
    out_error = "Corrupt ZIP central directory";
    return false;
  }

  size_t cur = cd_offset;
  uint64_t total_extracted = 0;
  out_entries.reserve(total_entries);
  for (uint16_t idx = 0; idx < total_entries; ++idx) {
    if (cur + 46u > cd_offset + cd_size) {
      out_error = "Truncated central directory entry";
      return false;
    }
    if (read_u32(buf.data() + cur) != kZipCentralSig) {
      out_error = "Invalid central directory signature";
      return false;
    }
    const uint16_t method = read_u16(buf.data() + cur + 10u);
    const uint32_t crc = read_u32(buf.data() + cur + 16u);
    const uint32_t comp_sz = read_u32(buf.data() + cur + 20u);
    const uint32_t uncomp_sz = read_u32(buf.data() + cur + 24u);
    const uint16_t name_len = read_u16(buf.data() + cur + 28u);
    const uint16_t extra_len = read_u16(buf.data() + cur + 30u);
    const uint16_t cmt_len = read_u16(buf.data() + cur + 32u);
    const uint32_t local_off = read_u32(buf.data() + cur + 42u);

    if (cur + 46u + name_len + extra_len + cmt_len > cd_offset + cd_size) {
      out_error = "Corrupt central directory lengths";
      return false;
    }
    if (method != 0u || comp_sz != uncomp_sz) {
      out_error = "Unsupported ZIP compression method in .namrig";
      return false;
    }
    if (uncomp_sz > kMaxEntryBytes || total_extracted + uncomp_sz > kMaxTotalBytes) {
      out_error = "Archive entry exceeds size limit";
      return false;
    }
    std::string rel_path(reinterpret_cast<const char*>(buf.data() + cur + 46u), name_len);
    if (!is_safe_archive_rel_path(rel_path)) {
      out_error = "Unsafe path inside .namrig archive";
      return false;
    }
    cur += 46u + name_len + extra_len + cmt_len;

    // Validate matching Local File Header
    if (static_cast<uint64_t>(local_off) + 30u > cd_offset) {
      out_error = "Invalid local file offset";
      return false;
    }
    if (read_u32(buf.data() + local_off) != kZipLocalSig) {
      out_error = "Invalid local file signature";
      return false;
    }
    const uint16_t lf_name_len = read_u16(buf.data() + local_off + 26u);
    const uint16_t lf_extra_len = read_u16(buf.data() + local_off + 28u);
    const uint64_t data_off = static_cast<uint64_t>(local_off) + 30u + lf_name_len + lf_extra_len;
    if (data_off + uncomp_sz > cd_offset) {
      out_error = "Truncated local file payload";
      return false;
    }
    std::vector<uint8_t> payload(buf.begin() + static_cast<std::ptrdiff_t>(data_off),
                                 buf.begin() + static_cast<std::ptrdiff_t>(data_off + uncomp_sz));
    if (crc32_ieee(payload.data(), payload.size()) != crc) {
      out_error = "CRC-32 mismatch for " + rel_path;
      return false;
    }
    total_extracted += uncomp_sz;
    out_entries.push_back({std::move(rel_path), std::move(payload)});
  }
  return true;
}

bool export_rig_bundle_to_file(const std::filesystem::path& bundle_path,
                                 const nlohmann::json& serialized_state,
                                 const std::string& preset_name,
                                 const std::string& author,
                                 const std::vector<BundleExternalPluginRef>& external_plugins,
                                 std::string& out_error) {
  out_error.clear();
  if (!serialized_state.is_object()) {
    out_error = "Invalid rig state";
    return false;
  }

  nlohmann::json preset_j = serialized_state;
  preset_j["active_preset_name"] = preset_name.empty() ? "Exported Rig" : preset_name;
  preset_j["preset_dirty"] = false;

  std::vector<ZipArchiveEntry> zip_entries;
  std::unordered_map<std::string, std::string> packed_rel_by_abs;

  auto bundle_asset_path = [&](const std::string& abs_path_str, bool is_ir) -> std::string {
    if (abs_path_str.empty()) return {};
    auto existing = packed_rel_by_abs.find(abs_path_str);
    if (existing != packed_rel_by_abs.end()) return existing->second;

    const std::filesystem::path src(abs_path_str);
    std::vector<uint8_t> bytes;
    if (!read_file_bytes(src, bytes, kMaxEntryBytes)) {
      return abs_path_str;  // Leave path untouched if file unavailable on disk
    }
    const std::string hash = sha256_hex(bytes.data(), bytes.size());
    const std::string prefix = hash.substr(0, 12u);
    const std::string clean_name = sanitize_asset_filename(src.filename().string());
    const std::string rel =
        std::string(is_ir ? "assets/irs/" : "assets/nams/") + prefix + "_" + clean_name;
    packed_rel_by_abs.emplace(abs_path_str, rel);
    zip_entries.push_back({rel, std::move(bytes)});
    return rel;
  };

  auto rewrite_top_key = [&](const char* key, bool is_ir) {
    if (preset_j.contains(key) && preset_j[key].is_string()) {
      const std::string p = preset_j[key].get<std::string>();
      if (!p.empty()) preset_j[key] = bundle_asset_path(p, is_ir);
    }
  };
  rewrite_top_key("comp_nam_path", false);
  rewrite_top_key("drive_nam_path", false);
  rewrite_top_key("nam_model_path", false);
  rewrite_top_key("cab_a_ir_path", true);
  rewrite_top_key("cab_b_ir_path", true);
  rewrite_top_key("reverb_ir_path", true);
  rewrite_top_key("comp_b_nam_path", false);
  rewrite_top_key("drive_b_nam_path", false);
  rewrite_top_key("nam_b_model_path", false);
  rewrite_top_key("cab_b_a_ir_path", true);
  rewrite_top_key("cab_b_b_ir_path", true);
  rewrite_top_key("reverb_b_ir_path", true);

  for (const char* chain_key : {"chain", "chain_b"}) {
    if (preset_j.contains(chain_key) && preset_j[chain_key].is_array()) {
      for (auto& item : preset_j[chain_key]) {
        if (!item.is_object()) continue;
        auto rewrite_slot_obj = [&](nlohmann::json& slot_obj) {
          if (!slot_obj.is_object()) return;
          const std::string st = slot_obj.value("type", "");
          const bool is_ir = (st == "cab" || st == "reverb");
          if (slot_obj.contains("custom_path") && slot_obj["custom_path"].is_string()) {
            const std::string cp = slot_obj["custom_path"].get<std::string>();
            if (!cp.empty()) slot_obj["custom_path"] = bundle_asset_path(cp, is_ir);
          }
        };
        if (item.value("type", "") == "core") {
          if (item.contains("amp")) rewrite_slot_obj(item["amp"]);
          if (item.contains("cab")) rewrite_slot_obj(item["cab"]);
        } else {
          rewrite_slot_obj(item);
        }
      }
    }
  }

  // U21: Pack custom .nam / .wav IR files referenced by Scenes 1-8
  if (preset_j.contains("scenes") && preset_j["scenes"].is_array()) {
    for (auto& sc : preset_j["scenes"]) {
      if (!sc.is_object()) continue;
      auto rw_sc_key = [&](const char* key, bool is_ir) {
        if (sc.contains(key) && sc[key].is_string()) {
          const std::string p = sc[key].get<std::string>();
          if (!p.empty()) sc[key] = bundle_asset_path(p, is_ir);
        }
      };
      rw_sc_key("custom_amp_nam_path", false);
      rw_sc_key("custom_cab_a_ir_path", true);
      rw_sc_key("custom_cab_b_ir_path", true);
      rw_sc_key("custom_reverb_ir_path", true);
      rw_sc_key("custom_b_amp_nam_path", false);
      rw_sc_key("custom_b_cab_a_ir_path", true);
      rw_sc_key("custom_b_cab_b_ir_path", true);
      rw_sc_key("custom_b_reverb_ir_path", true);
      for (const char* sk : {"slots", "slots_b"}) {
        if (sc.contains(sk) && sc[sk].is_array()) {
          for (auto& sl : sc[sk]) {
            if (!sl.is_object()) continue;
            const std::string st = sl.value("type", "");
            const bool is_ir = (st == "cab" || st == "reverb");
            if (sl.contains("custom_path") && sl["custom_path"].is_string()) {
              const std::string cp = sl["custom_path"].get<std::string>();
              if (!cp.empty()) sl["custom_path"] = bundle_asset_path(cp, is_ir);
            }
          }
        }
      }
    }
  }

  nlohmann::json ext_arr = nlohmann::json::array();
  for (const auto& ref : external_plugins) {
    ext_arr.push_back({
        {"format", ref.format},
        {"name", ref.name},
        {"vendor", ref.vendor},
        {"uid", ref.uid},
    });
  }
  const nlohmann::json manifest_j = {
      {"format_version", 1},
      {"preset_name", preset_j["active_preset_name"]},
      {"author", author.empty() ? std::string("NamStage User") : author},
      {"created_at", current_iso8601_utc()},
      {"external_plugins_required", std::move(ext_arr)},
  };

  const std::string manifest_str = manifest_j.dump(2);
  const std::string preset_str = preset_j.dump(2);
  zip_entries.insert(
      zip_entries.begin(),
      {
          {"manifest.json", std::vector<uint8_t>(manifest_str.begin(), manifest_str.end())},
          {"preset.json", std::vector<uint8_t>(preset_str.begin(), preset_str.end())},
      });

  return write_stored_zip(bundle_path, zip_entries, out_error);
}

RigBundleImportResult import_rig_bundle_from_file(const std::filesystem::path& bundle_path,
                                                  UserAssetLibrary& asset_lib) {
  RigBundleImportResult res{};
  std::vector<ZipArchiveEntry> entries;
  if (!read_stored_zip(bundle_path, entries, res.error)) {
    return res;
  }

  const ZipArchiveEntry* manifest_e = nullptr;
  const ZipArchiveEntry* preset_e = nullptr;
  std::unordered_map<std::string, const ZipArchiveEntry*> by_path;
  for (const auto& e : entries) {
    by_path[e.path] = &e;
    if (e.path == "manifest.json") manifest_e = &e;
    else if (e.path == "preset.json") preset_e = &e;
  }
  if (!manifest_e || !preset_e) {
    res.error = "Bundle missing manifest.json or preset.json";
    return res;
  }

  const nlohmann::json manifest_j = nlohmann::json::parse(
      std::string(manifest_e->data.begin(), manifest_e->data.end()), nullptr, false);
  const nlohmann::json preset_raw = nlohmann::json::parse(
      std::string(preset_e->data.begin(), preset_e->data.end()), nullptr, false);
  if (!manifest_j.is_object() || !preset_raw.is_object()) {
    res.error = "Invalid JSON inside .namrig bundle";
    return res;
  }
  if (manifest_j.value("format_version", 0) != 1) {
    res.error = "Unsupported .namrig format_version";
    return res;
  }

  res.preset_name = manifest_j.value("preset_name", bundle_path.stem().string());
  res.author = manifest_j.value("author", "NamStage User");
  if (manifest_j.contains("external_plugins_required") &&
      manifest_j["external_plugins_required"].is_array()) {
    for (const auto& item : manifest_j["external_plugins_required"]) {
      if (!item.is_object()) continue;
      res.required_external_plugins.push_back({
          item.value("format", ""),
          item.value("name", ""),
          item.value("vendor", ""),
          item.value("uid", ""),
      });
    }
  }

  std::error_code ec;
  std::filesystem::create_directories(asset_lib.nams_dir(), ec);
  std::filesystem::create_directories(asset_lib.irs_dir(), ec);
  auto nam_hashes = index_dir_by_sha256(asset_lib.nams_dir());
  auto ir_hashes = index_dir_by_sha256(asset_lib.irs_dir());

  std::unordered_map<std::string, std::string> local_by_rel;
  auto resolve_rel_asset = [&](const std::string& rel, bool is_ir) -> std::string {
    if (rel.empty()) return {};
    auto cached = local_by_rel.find(rel);
    if (cached != local_by_rel.end()) return cached->second;

    const auto it = by_path.find(rel);
    if (it == by_path.end()) {
      return rel;  // External or non-bundled path left as-is
    }
    const ZipArchiveEntry* ze = it->second;
    const std::string digest = sha256_hex(ze->data.data(), ze->data.size());
    auto& hmap = is_ir ? ir_hashes : nam_hashes;
    auto hit = hmap.find(digest);
    if (hit != hmap.end()) {
      ++res.assets_deduplicated;
      const std::string local = hit->second.string();
      local_by_rel.emplace(rel, local);
      return local;
    }

    const std::filesystem::path target_dir = is_ir ? asset_lib.irs_dir() : asset_lib.nams_dir();
    std::string fname = std::filesystem::path(rel).filename().string();
    // Strip the 12-char hash prefix "<hash>_" if present so user library shows clean filename
    if (fname.size() > 13u && fname[12] == '_') {
      bool hex12 = true;
      for (size_t i = 0; i < 12u; ++i) {
        if (!std::isxdigit(static_cast<unsigned char>(fname[i]))) {
          hex12 = false;
          break;
        }
      }
      if (hex12) fname = fname.substr(13u);
    }
    fname = sanitize_asset_filename(fname);
    std::filesystem::path dst = target_dir / fname;
    if (std::filesystem::exists(dst, ec)) {
      const std::string stem = dst.stem().string();
      const std::string ext = dst.extension().string();
      dst = target_dir / (stem + "_" + digest.substr(0, 6u) + ext);
    }
    {
      std::ofstream out(dst, std::ios::binary | std::ios::trunc);
      if (!out.is_open()) return rel;
      out.write(reinterpret_cast<const char*>(ze->data.data()),
                static_cast<std::streamsize>(ze->data.size()));
      if (!out) return rel;
    }
    hmap.emplace(digest, dst);
    ++res.assets_extracted;
    const std::string local = dst.string();
    local_by_rel.emplace(rel, local);
    return local;
  };

  nlohmann::json remapped = preset_raw;
  auto remap_top_key = [&](const char* key, bool is_ir) {
    if (remapped.contains(key) && remapped[key].is_string()) {
      const std::string p = remapped[key].get<std::string>();
      if (p.rfind("assets/", 0) == 0) {
        remapped[key] = resolve_rel_asset(p, is_ir);
      }
    }
  };
  remap_top_key("comp_nam_path", false);
  remap_top_key("drive_nam_path", false);
  remap_top_key("nam_model_path", false);
  remap_top_key("cab_a_ir_path", true);
  remap_top_key("cab_b_ir_path", true);
  remap_top_key("reverb_ir_path", true);
  remap_top_key("comp_b_nam_path", false);
  remap_top_key("drive_b_nam_path", false);
  remap_top_key("nam_b_model_path", false);
  remap_top_key("cab_b_a_ir_path", true);
  remap_top_key("cab_b_b_ir_path", true);
  remap_top_key("reverb_b_ir_path", true);

  for (const char* chain_key : {"chain", "chain_b"}) {
    if (remapped.contains(chain_key) && remapped[chain_key].is_array()) {
      for (auto& item : remapped[chain_key]) {
        if (!item.is_object()) continue;
        auto remap_slot_obj = [&](nlohmann::json& slot_obj) {
          if (!slot_obj.is_object()) return;
          const std::string st = slot_obj.value("type", "");
          const bool is_ir = (st == "cab" || st == "reverb");
          if (slot_obj.contains("custom_path") && slot_obj["custom_path"].is_string()) {
            const std::string cp = slot_obj["custom_path"].get<std::string>();
            if (cp.rfind("assets/", 0) == 0) {
              slot_obj["custom_path"] = resolve_rel_asset(cp, is_ir);
            }
          }
        };
        if (item.value("type", "") == "core") {
          if (item.contains("amp")) remap_slot_obj(item["amp"]);
          if (item.contains("cab")) remap_slot_obj(item["cab"]);
        } else {
          remap_slot_obj(item);
        }
      }
    }
  }

  // U21: Remap custom .nam / .wav IR paths referenced inside Scenes 1-8
  if (remapped.contains("scenes") && remapped["scenes"].is_array()) {
    for (auto& sc : remapped["scenes"]) {
      if (!sc.is_object()) continue;
      auto rm_sc_key = [&](const char* key, bool is_ir) {
        if (sc.contains(key) && sc[key].is_string()) {
          const std::string p = sc[key].get<std::string>();
          if (p.rfind("assets/", 0) == 0) sc[key] = resolve_rel_asset(p, is_ir);
        }
      };
      rm_sc_key("custom_amp_nam_path", false);
      rm_sc_key("custom_cab_a_ir_path", true);
      rm_sc_key("custom_cab_b_ir_path", true);
      rm_sc_key("custom_reverb_ir_path", true);
      rm_sc_key("custom_b_amp_nam_path", false);
      rm_sc_key("custom_b_cab_a_ir_path", true);
      rm_sc_key("custom_b_cab_b_ir_path", true);
      rm_sc_key("custom_b_reverb_ir_path", true);
      for (const char* sk : {"slots", "slots_b"}) {
        if (sc.contains(sk) && sc[sk].is_array()) {
          for (auto& sl : sc[sk]) {
            if (!sl.is_object()) continue;
            const std::string st = sl.value("type", "");
            const bool is_ir = (st == "cab" || st == "reverb");
            if (sl.contains("custom_path") && sl["custom_path"].is_string()) {
              const std::string cp = sl["custom_path"].get<std::string>();
              if (cp.rfind("assets/", 0) == 0) sl["custom_path"] = resolve_rel_asset(cp, is_ir);
            }
          }
        }
      }
    }
  }

  asset_lib.rescan();
  res.preset_json = std::move(remapped);
  res.ok = true;
  return res;
}

}  // namespace rt_amp::assets
