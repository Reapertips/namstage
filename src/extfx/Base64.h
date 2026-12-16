#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace rt_amp::extfx {

inline std::string base64_encode(const uint8_t* data, size_t len) {
  static constexpr char kTbl[] =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  if (!data || len == 0) return {};
  std::string out;
  out.reserve(((len + 2) / 3) * 4);
  for (size_t i = 0; i < len; i += 3) {
    const uint32_t b0 = data[i];
    const uint32_t b1 = (i + 1 < len) ? data[i + 1] : 0;
    const uint32_t b2 = (i + 2 < len) ? data[i + 2] : 0;
    const uint32_t triple = (b0 << 16) | (b1 << 8) | b2;
    out.push_back(kTbl[(triple >> 18) & 0x3F]);
    out.push_back(kTbl[(triple >> 12) & 0x3F]);
    out.push_back((i + 1 < len) ? kTbl[(triple >> 6) & 0x3F] : '=');
    out.push_back((i + 2 < len) ? kTbl[triple & 0x3F] : '=');
  }
  return out;
}

inline bool base64_decode(const std::string& b64, std::vector<uint8_t>& out) {
  out.clear();
  if (b64.empty()) return true;
  auto dec_char = [](unsigned char c) -> int {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
  };
  uint32_t val = 0;
  int valb = -8;
  out.reserve((b64.size() * 3) / 4);
  for (unsigned char c : b64) {
    if (c == ' ' || c == '\n' || c == '\r' || c == '\t') continue;
    if (c == '=') break;
    const int d = dec_char(c);
    if (d < 0) {
      out.clear();
      return false;
    }
    val = (val << 6) + static_cast<uint32_t>(d);
    valb += 6;
    if (valb >= 0) {
      out.push_back(static_cast<uint8_t>((val >> valb) & 0xFF));
      valb -= 8;
    }
  }
  return true;
}

}  // namespace rt_amp::extfx
