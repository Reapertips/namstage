#include "assets/Tone3000Client.h"
#include "tone3000_config.h"

#include <NAM/dsp.h>
#include <NAM/get_dsp.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>

#if defined(_WIN32)
  #include <winsock2.h>
  #include <ws2tcpip.h>
#else
  #include <arpa/inet.h>
  #include <errno.h>
  #include <fcntl.h>
  #include <netdb.h>
  #include <netinet/in.h>
  #include <sys/select.h>
  #include <sys/socket.h>
  #include <unistd.h>
#endif

namespace rt_amp::assets {
namespace {

#if defined(_WIN32)
using SocketHandle = SOCKET;
constexpr SocketHandle kInvalidSock = INVALID_SOCKET;
void close_sock(SocketHandle s) noexcept {
  if (s != INVALID_SOCKET) closesocket(s);
}
bool sock_would_block() noexcept {
  const int e = WSAGetLastError();
  return e == WSAEWOULDBLOCK || e == WSAEINTR || e == WSAEINPROGRESS;
}
struct WsaScope {
  WsaScope() {
    WSADATA wd{};
    WSAStartup(MAKEWORD(2, 2), &wd);
  }
  ~WsaScope() { WSACleanup(); }
};
void ensure_net_init() {
  static WsaScope init;
}
#else
using SocketHandle = int;
constexpr SocketHandle kInvalidSock = -1;
void close_sock(SocketHandle s) noexcept {
  if (s >= 0) close(s);
}
bool sock_would_block() noexcept {
  return errno == EWOULDBLOCK || errno == EAGAIN || errno == EINTR || errno == EINPROGRESS;
}
void ensure_net_init() {}
#endif

bool set_nonblocking(SocketHandle s, bool nb) noexcept {
#if defined(_WIN32)
  u_long mode = nb ? 1ul : 0ul;
  return ioctlsocket(s, FIONBIO, &mode) == 0;
#else
  const int flags = fcntl(s, F_GETFL, 0);
  if (flags < 0) return false;
  return fcntl(s, F_SETFL, nb ? (flags | O_NONBLOCK) : (flags & ~O_NONBLOCK)) == 0;
#endif
}

// -----------------------------------------------------------------------------
// RFC 6234 SHA-256 + RFC 4648 Base64URL
// -----------------------------------------------------------------------------
inline uint32_t rotr32(uint32_t x, uint32_t n) noexcept {
  return (x >> n) | (x << (32u - n));
}

std::array<uint8_t, 32> sha256_bytes(const void* data, size_t len) noexcept {
  static constexpr uint32_t kK[64] = {
      0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
      0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
      0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
      0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
      0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
      0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
      0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
      0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
  };
  uint32_t h[8] = {
      0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
      0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u,
  };

  const uint8_t* bytes = static_cast<const uint8_t*>(data);
  std::vector<uint8_t> msg(bytes, bytes + len);
  msg.push_back(0x80u);
  while ((msg.size() % 64u) != 56u) {
    msg.push_back(0x00u);
  }
  const uint64_t bit_len = static_cast<uint64_t>(len) * 8ull;
  for (int i = 7; i >= 0; --i) {
    msg.push_back(static_cast<uint8_t>((bit_len >> (i * 8)) & 0xffu));
  }

  for (size_t off = 0; off < msg.size(); off += 64u) {
    uint32_t w[64]{};
    for (size_t i = 0; i < 16u; ++i) {
      const size_t j = off + i * 4u;
      w[i] = (static_cast<uint32_t>(msg[j]) << 24) | (static_cast<uint32_t>(msg[j + 1]) << 16) |
             (static_cast<uint32_t>(msg[j + 2]) << 8) | static_cast<uint32_t>(msg[j + 3]);
    }
    for (size_t i = 16u; i < 64u; ++i) {
      const uint32_t s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
      const uint32_t s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
      w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hv = h[7];
    for (size_t i = 0; i < 64u; ++i) {
      const uint32_t S1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
      const uint32_t ch = (e & f) ^ ((~e) & g);
      const uint32_t tmp1 = hv + S1 + ch + kK[i] + w[i];
      const uint32_t S0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
      const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
      const uint32_t tmp2 = S0 + maj;
      hv = g;
      g = f;
      f = e;
      e = d + tmp1;
      d = c;
      c = b;
      b = a;
      a = tmp1 + tmp2;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d;
    h[4] += e; h[5] += f; h[6] += g; h[7] += hv;
  }

  std::array<uint8_t, 32> out{};
  for (size_t i = 0; i < 8u; ++i) {
    out[i * 4 + 0] = static_cast<uint8_t>((h[i] >> 24) & 0xffu);
    out[i * 4 + 1] = static_cast<uint8_t>((h[i] >> 16) & 0xffu);
    out[i * 4 + 2] = static_cast<uint8_t>((h[i] >> 8) & 0xffu);
    out[i * 4 + 3] = static_cast<uint8_t>(h[i] & 0xffu);
  }
  return out;
}

std::string base64url_encode(const uint8_t* data, size_t len) {
  static constexpr char kTbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
  std::string out;
  out.reserve(((len + 2u) / 3u) * 4u);
  for (size_t i = 0; i < len; i += 3u) {
    const uint32_t b0 = data[i];
    const bool has1 = (i + 1u < len);
    const bool has2 = (i + 2u < len);
    const uint32_t b1 = has1 ? data[i + 1u] : 0u;
    const uint32_t b2 = has2 ? data[i + 2u] : 0u;
    const uint32_t tri = (b0 << 16) | (b1 << 8) | b2;
    out.push_back(kTbl[(tri >> 18) & 0x3fu]);
    out.push_back(kTbl[(tri >> 12) & 0x3fu]);
    if (has1) out.push_back(kTbl[(tri >> 6) & 0x3fu]);
    if (has2) out.push_back(kTbl[tri & 0x3fu]);
  }
  return out;
}

std::string random_urlsafe_token(size_t num_bytes) {
  std::vector<uint8_t> buf(num_bytes, 0u);
  if (!detail::platform_random_bytes(buf.data(), buf.size())) {
    const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
    for (size_t i = 0; i < buf.size(); ++i) {
      buf[i] = static_cast<uint8_t>((now >> ((i % 8u) * 8u)) ^ (i * 131u + 17u));
    }
  }
  return base64url_encode(buf.data(), buf.size());
}

std::string url_encode(const std::string& s) {
  static constexpr char kHex[] = "0123456789ABCDEF";
  std::string out;
  out.reserve(s.size() * 3u);
  for (unsigned char c : s) {
    if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
        c == '-' || c == '_' || c == '.' || c == '~') {
      out.push_back(static_cast<char>(c));
    } else {
      out.push_back('%');
      out.push_back(kHex[(c >> 4) & 0xfu]);
      out.push_back(kHex[c & 0xfu]);
    }
  }
  return out;
}

std::string url_decode(const std::string& s) {
  auto hexv = [](char c) -> int {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
  };
  std::string out;
  out.reserve(s.size());
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] == '%' && i + 2u < s.size()) {
      const int hi = hexv(s[i + 1]);
      const int lo = hexv(s[i + 2]);
      if (hi >= 0 && lo >= 0) {
        out.push_back(static_cast<char>((hi << 4) | lo));
        i += 2u;
        continue;
      }
    } else if (s[i] == '+') {
      out.push_back(' ');
      continue;
    }
    out.push_back(s[i]);
  }
  return out;
}

std::string ascii_lower(std::string s) {
  for (char& ch : s) {
    ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
  }
  return s;
}

struct ParsedUrl {
  bool valid = false;
  std::string scheme;
  std::string host;
  uint16_t port = 80;
  std::string path_query = "/";
};

ParsedUrl parse_http_url(const std::string& url) {
  ParsedUrl r{};
  const size_t sc = url.find("://");
  if (sc == std::string::npos) return r;
  r.scheme = ascii_lower(url.substr(0, sc));
  if (r.scheme != "http" && r.scheme != "https") return r;
  const size_t host_start = sc + 3u;
  const size_t slash = url.find('/', host_start);
  const std::string authority =
      (slash == std::string::npos) ? url.substr(host_start) : url.substr(host_start, slash - host_start);
  r.path_query = (slash == std::string::npos) ? "/" : url.substr(slash);
  const size_t colon = authority.rfind(':');
  if (colon != std::string::npos) {
    r.host = authority.substr(0, colon);
    const int p = std::atoi(authority.substr(colon + 1u).c_str());
    r.port = (p > 0 && p <= 65535) ? static_cast<uint16_t>(p) : ((r.scheme == "https") ? 443 : 80);
  } else {
    r.host = authority;
    r.port = (r.scheme == "https") ? 443 : 80;
  }
  r.valid = !r.host.empty();
  return r;
}

bool is_loopback_http(const std::string& url) {
  const ParsedUrl p = parse_http_url(url);
  const std::string hl = ascii_lower(p.host);
  return p.valid && p.scheme == "http" && (hl == "127.0.0.1" || hl == "localhost");
}

// Minimal HTTP/1.1 client for local 127.0.0.1/localhost mock server tests (avoids ATS/nsurlsessiond).
Tone3000HttpResponse loopback_http_request(
    const std::string& method,
    const std::string& url,
    const std::string& bearer_token,
    const std::string& content_type,
    const std::string& body,
    const std::function<void(size_t received, int64_t total)>& on_progress,
    const std::atomic<bool>& cancel_flag) {
  ensure_net_init();
  Tone3000HttpResponse resp{};
  const ParsedUrl u = parse_http_url(url);
  if (!u.valid) {
    resp.error = "Invalid HTTP URL";
    return resp;
  }

  SocketHandle s = socket(AF_INET, SOCK_STREAM, 0);
  if (s == kInvalidSock) {
    resp.error = "Failed to create loopback client socket";
    return resp;
  }

  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(u.port);
  inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);

  if (connect(s, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
    close_sock(s);
    resp.error = "Connection refused on loopback server";
    return resp;
  }
  set_nonblocking(s, true);

  std::ostringstream req;
  req << method << " " << u.path_query << " HTTP/1.1\r\n"
      << "Host: " << u.host << ":" << u.port << "\r\n"
      << "Connection: close\r\n"
      << "Accept: */*\r\n";
  if (!bearer_token.empty()) {
    req << "Authorization: Bearer " << bearer_token << "\r\n";
  }
  if (!body.empty() || method == "POST") {
    req << "Content-Type: " << (content_type.empty() ? "application/x-www-form-urlencoded" : content_type) << "\r\n";
    req << "Content-Length: " << body.size() << "\r\n";
  }
  req << "\r\n" << body;
  const std::string wire = req.str();

  size_t sent = 0;
  while (sent < wire.size()) {
    if (cancel_flag.load(std::memory_order_acquire)) {
      close_sock(s);
      resp.error = "Canceled";
      return resp;
    }
    const int n = static_cast<int>(send(s, wire.data() + sent, static_cast<int>(wire.size() - sent), 0));
    if (n > 0) {
      sent += static_cast<size_t>(n);
    } else if (n < 0 && sock_would_block()) {
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    } else {
      close_sock(s);
      resp.error = "Socket write failed";
      return resp;
    }
  }

  std::string raw;
  char chunk[8192];
  size_t header_end = std::string::npos;
  int64_t content_length = -1;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);

  for (;;) {
    if (cancel_flag.load(std::memory_order_acquire)) {
      close_sock(s);
      resp.error = "Canceled";
      return resp;
    }
    if (std::chrono::steady_clock::now() > deadline) {
      close_sock(s);
      resp.error = "Loopback HTTP timeout";
      return resp;
    }
    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET(s, &rfds);
    timeval tv{0, 50000};
    const int sel = select(static_cast<int>(s + 1), &rfds, nullptr, nullptr, &tv);
    if (sel <= 0) continue;

    const int n = static_cast<int>(recv(s, chunk, sizeof(chunk), 0));
    if (n == 0) break;
    if (n < 0) {
      if (sock_would_block()) continue;
      break;
    }
    raw.append(chunk, static_cast<size_t>(n));
    if (header_end == std::string::npos) {
      header_end = raw.find("\r\n\r\n");
      if (header_end != std::string::npos) {
        const std::string hdr = ascii_lower(raw.substr(0, header_end));
        const size_t cl_pos = hdr.find("content-length:");
        if (cl_pos != std::string::npos) {
          content_length = std::strtoll(hdr.c_str() + cl_pos + 15, nullptr, 10);
        }
      }
    }
    if (header_end != std::string::npos) {
      const size_t body_got = raw.size() - (header_end + 4u);
      if (on_progress) on_progress(body_got, content_length);
      if (content_length >= 0 && static_cast<int64_t>(body_got) >= content_length) {
        break;
      }
    }
  }
  close_sock(s);

  if (header_end == std::string::npos) {
    resp.error = "Malformed HTTP response";
    return resp;
  }
  const std::string status_line = raw.substr(0, raw.find("\r\n"));
  const size_t sp1 = status_line.find(' ');
  if (sp1 != std::string::npos) {
    resp.status_code = std::atoi(status_line.c_str() + sp1 + 1);
  }
  const size_t bstart = header_end + 4u;
  resp.body.assign(raw.begin() + static_cast<std::ptrdiff_t>(bstart), raw.end());
  if (content_length >= 0 && resp.body.size() > static_cast<size_t>(content_length)) {
    resp.body.resize(static_cast<size_t>(content_length));
  }
  return resp;
}

Tone3000HttpResponse dispatch_http_request(
    const std::string& method,
    const std::string& url,
    const std::string& bearer_token,
    const std::string& content_type,
    const std::string& body,
    const std::function<void(size_t received, int64_t total)>& on_progress,
    const std::atomic<bool>& cancel_flag) {
  if (is_loopback_http(url)) {
    return loopback_http_request(method, url, bearer_token, content_type, body, on_progress, cancel_flag);
  }
  return detail::platform_https_request(method, url, bearer_token, content_type, body, on_progress, cancel_flag);
}

struct CallbackResult {
  bool received = false;
  bool canceled = false;
  std::string code;
  std::string tone_id;
  std::string state;
  std::string error;
  std::string error_description;
};

void parse_query_params(const std::string& query, CallbackResult& out) {
  size_t pos = 0;
  while (pos < query.size()) {
    const size_t amp = query.find('&', pos);
    const std::string kv =
        (amp == std::string::npos) ? query.substr(pos) : query.substr(pos, amp - pos);
    const size_t eq = kv.find('=');
    const std::string k = url_decode((eq == std::string::npos) ? kv : kv.substr(0, eq));
    const std::string v = url_decode((eq == std::string::npos) ? "" : kv.substr(eq + 1u));
    if (k == "code") out.code = v;
    else if (k == "tone_id" || k == "toneId") out.tone_id = v;
    else if (k == "state") out.state = v;
    else if (k == "error") out.error = v;
    else if (k == "error_description") out.error_description = v;
    else if (k == "canceled" && (v == "true" || v == "1")) out.canceled = true;
    if (amp == std::string::npos) break;
    pos = amp + 1u;
  }
}

std::string html_escape(const std::string& raw) {
  std::string out;
  out.reserve(raw.size());
  for (char c : raw) {
    if (c == '&') out += "&amp;";
    else if (c == '<') out += "&lt;";
    else if (c == '>') out += "&gt;";
    else if (c == '"') out += "&quot;";
    else out.push_back(c);
  }
  return out;
}

std::string friendly_t3k_oauth_error(const std::string& code, const std::string& raw_desc) {
  const std::string lc = ascii_lower(code);
  const std::string ld = ascii_lower(raw_desc);
  if (lc == "access_denied") {
    return "Sign-in canceled\nClick TONE3000 to retry";
  }
  if (lc == "invalid_client" || lc == "unauthorized_client") {
    return "TONE3000 key rejected\nCheck API key and rebuild";
  }
  if (lc == "invalid_request" || lc == "invalid_scope" || lc == "unsupported_response_type") {
    return "TONE3000 sign-in error\nSign in at tone3000.com";
  }
  if (lc == "server_error" || lc == "temporarily_unavailable" ||
      ld.find("temporarily") != std::string::npos) {
    return "TONE3000 is busy right now\nWait a moment & retry";
  }
  return "TONE3000 connection error\nSign in at tone3000.com";
}

std::string build_callback_html(const std::string& heading, const std::string& sub) {
  std::ostringstream os;
  os << "<!doctype html><html><head><meta charset=\"utf-8\"><title>NamStage + TONE3000</title>"
     << "<style>body{margin:0;min-height:100vh;display:flex;align-items:center;justify-content:center;"
     << "background:#111318;color:#e9ecf2;font-family:-apple-system,BlinkMacSystemFont,'Segoe UI',sans-serif;}"
     << ".card{background:#181b22;border:1px solid #2a3140;border-radius:12px;padding:28px 32px;text-align:center;max-width:360px;}"
     << "h1{margin:0 0 8px;font-size:18px;font-weight:700;color:#74d6c4;}p{margin:0;font-size:13px;color:#9aa3b2;}</style>"
     << "</head><body><div class=\"card\"><h1>" << heading << "</h1><p>" << sub
     << "</p></div></body></html>";
  const std::string html = os.str();
  std::ostringstream http;
  http << "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\n"
       << "Content-Length: " << html.size() << "\r\nConnection: close\r\n\r\n" << html;
  return http.str();
}

std::string sanitize_filename(const std::string& raw, const std::string& fallback) {
  std::string out;
  out.reserve(raw.size());
  for (unsigned char c : raw) {
    if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
        c == '-' || c == '_' || c == ' ' || c == '.') {
      out.push_back(static_cast<char>(c));
    } else if (c == '/' || c == '\\' || c == ':') {
      out.push_back('-');
    }
  }
  while (!out.empty() && (out.front() == ' ' || out.front() == '.')) out.erase(out.begin());
  while (!out.empty() && (out.back() == ' ' || out.back() == '.')) out.pop_back();
  return out.empty() ? fallback : out;
}

std::string extract_tone_field_str(const nlohmann::json& obj,
                                   std::initializer_list<const char*> keys) {
  for (const char* k : keys) {
    if (obj.contains(k) && obj[k].is_string()) {
      const std::string v = obj[k].get<std::string>();
      if (!v.empty()) return v;
    }
  }
  return {};
}

bool is_webpage_url(std::string_view u) {
  const std::string lu = ascii_lower(std::string(u));
  if (lu.find(".nam") != std::string::npos || lu.find(".wav") != std::string::npos ||
      lu.find("/download") != std::string::npos) {
    return false;
  }
  return lu.find("/tones/") != std::string::npos;
}

std::string sanitize_url_for_log(const std::string& raw) {
  const auto q = raw.find('?');
  return (q == std::string::npos) ? raw : raw.substr(0, q);
}

void write_t3k_diagnostic_log(const std::filesystem::path& dir,
                              int status,
                              const std::string& url,
                              const std::string& content_type,
                              size_t bytes,
                              const std::string& reason) {
  if (dir.empty()) return;
  std::error_code ec;
  std::filesystem::create_directories(dir, ec);
  if (ec) return;
  std::ofstream f(dir / "tone3000_last_error.log", std::ios::trunc);
  if (!f.is_open()) return;
  f << "status=" << status
    << " bytes=" << bytes
    << " ct=" << (content_type.empty() ? "-" : content_type)
    << " url=" << sanitize_url_for_log(url)
    << " reason=" << reason << "\n";
}

bool validate_and_diagnose_payload(const std::vector<uint8_t>& body,
                                   const std::string& file_ext,
                                   Tone3000Category cat,
                                   const std::string& content_type,
                                   std::string& out_error,
                                   std::string& out_reason) {
  out_error.clear();
  out_reason.clear();
  if (body.empty()) {
    out_error = "Downloaded file empty\nPick another tone";
    out_reason = "empty_body";
    return false;
  }

  size_t start = 0;
  if (body.size() >= 3u && body[0] == 0xEFu && body[1] == 0xBBu && body[2] == 0xBFu) {
    start = 3u;
  }
  while (start < body.size() &&
         (body[start] == ' ' || body[start] == '\t' ||
          body[start] == '\r' || body[start] == '\n')) {
    ++start;
  }

  const bool is_riff_wav =
      body.size() >= 12u &&
      body[0] == 'R' && body[1] == 'I' && body[2] == 'F' && body[3] == 'F' &&
      body[8] == 'W' && body[9] == 'A' && body[10] == 'V' && body[11] == 'E';
  const bool is_zip = body.size() >= 2u && body[0] == 'P' && body[1] == 'K';

  if (is_zip) {
    out_error = "Tone returned a ZIP archive\nUnzip manually and Load .nam/.wav";
    out_reason = "zip_archive";
    return false;
  }

  std::string head_snip;
  if (start < body.size()) {
    const size_t n = std::min<size_t>(160u, body.size() - start);
    head_snip.assign(reinterpret_cast<const char*>(body.data() + start), n);
  }
  const std::string head_lo = ascii_lower(head_snip);
  const std::string ct_lo = ascii_lower(content_type);
  const bool looks_html =
      ct_lo.find("text/html") != std::string::npos ||
      head_lo.rfind("<!doctype", 0) == 0 ||
      head_lo.rfind("<html", 0) == 0 ||
      head_lo.rfind("<head", 0) == 0 ||
      head_lo.rfind("<body", 0) == 0;
  if (looks_html) {
    out_error = "TONE3000 returned a web page\nRe-sign in or Load .nam manually";
    out_reason = "html_response";
    return false;
  }

  const std::string ext_lo = ascii_lower(file_ext);
  const bool want_wav =
      (ext_lo == ".wav") || (ext_lo.empty() && cat == Tone3000Category::kIr);
  if (want_wav) {
    if (!is_riff_wav || body.size() < 44u) {
      out_error = "Not a valid WAV IR file\nPick another IR";
      out_reason = "invalid_wav";
      return false;
    }
    return true;
  }

  if (is_riff_wav) {
    out_error = "File is an IR (.wav), not a NAM\nSelect Cab or Reverb for IRs";
    out_reason = "wav_in_nam_slot";
    return false;
  }

  if (start >= body.size() || body[start] != '{') {
    out_error = "Unexpected file format\nDownload from tone3000.com instead";
    out_reason = "non_json_nam";
    return false;
  }

  auto j = nlohmann::json::parse(body.begin() + static_cast<std::ptrdiff_t>(start),
                                 body.end(), nullptr, false);
  if (j.is_discarded() || !j.is_object()) {
    out_error = "Invalid NAM JSON\nPick another tone";
    out_reason = "malformed_json";
    return false;
  }

  const bool has_model_keys =
      j.contains("architecture") || j.contains("config") || j.contains("weights");
  if (!has_model_keys && (j.contains("error") || j.contains("message"))) {
    std::string msg = extract_tone_field_str(j, {"error", "message"});
    if (msg.size() > 38u) msg = msg.substr(0, 35u) + "...";
    out_error = msg.empty()
                    ? "TONE3000 API error\nPick another tone"
                    : ("TONE3000 API error\n" + msg);
    out_reason = "api_json_error";
    return false;
  }

  try {
    nam::dspData cfg;
    nam::DspLoadOptions opts;
    opts.prewarm = false;
    auto model = nam::get_dsp(j, cfg, opts);
    if (!model) {
      out_error = "Unsupported NAM architecture\nPick another tone";
      out_reason = "null_dsp";
      return false;
    }
    return true;
  } catch (const std::exception& e) {
    const std::string what_lo = ascii_lower(e.what() ? e.what() : "");
    out_reason = std::string("nam_get_dsp:") + (e.what() ? e.what() : "exception");
    if (what_lo.find("version") != std::string::npos) {
      out_error = "Unsupported NAM version\nPick another tone";
    } else {
      std::string brief = e.what() ? e.what() : "Parse error";
      if (brief.size() > 34u) brief = brief.substr(0, 31u) + "...";
      out_error = "Invalid NAM: " + brief + "\nPick another tone";
    }
    return false;
  } catch (...) {
    out_error = "Unsupported NAM model\nPick another tone";
    out_reason = "nam_get_dsp_unknown";
    return false;
  }
}

std::string pick_model_download_url(const nlohmann::json& j, Tone3000Category cat,
                                    std::string& out_ext,
                                    std::string* out_variant_id = nullptr) {
  const std::string want_ext = (cat == Tone3000Category::kIr) ? ".wav" : ".nam";
  out_ext = want_ext;
  if (out_variant_id) out_variant_id->clear();

  auto explicit_dl_from_obj = [&](const nlohmann::json& obj) -> std::string {
    return extract_tone_field_str(obj, {"model_url", "download_url", "file_url"});
  };

  auto check_models = [&](const nlohmann::json& arr) -> std::string {
    if (!arr.is_array()) return {};
    std::string fallback_url;
    std::string fallback_id;
    for (const auto& item : arr) {
      if (!item.is_object()) continue;
      std::string u = explicit_dl_from_obj(item);
      if (u.empty()) {
        const std::string gen_u = extract_tone_field_str(item, {"url"});
        const std::string gen_lo = ascii_lower(gen_u);
        if (gen_lo.find(".nam") != std::string::npos ||
            gen_lo.find(".wav") != std::string::npos ||
            gen_lo.find("/download") != std::string::npos) {
          u = gen_u;
        }
      }
      if (u.empty() || is_webpage_url(u)) continue;
      const std::string ul = ascii_lower(u);
      const std::string nm = ascii_lower(extract_tone_field_str(item, {"name", "file_name", "format"}));
      const std::string vid = extract_tone_field_str(item, {"id", "model_id", "variant_id"});
      if (ul.find(want_ext) != std::string::npos || nm.find(want_ext.substr(1)) != std::string::npos) {
        if (out_variant_id) *out_variant_id = vid;
        return u;
      }
      if (fallback_url.empty()) {
        fallback_url = u;
        fallback_id = vid;
      }
    }
    if (out_variant_id && !fallback_url.empty()) *out_variant_id = fallback_id;
    return fallback_url;
  };

  if (j.is_array()) {
    const std::string u = check_models(j);
    if (!u.empty()) return u;
  }
  if (j.contains("models")) {
    const std::string u = check_models(j["models"]);
    if (!u.empty()) return u;
  }
  if (j.contains("data")) {
    if (j["data"].is_array()) {
      const std::string u = check_models(j["data"]);
      if (!u.empty()) return u;
    } else if (j["data"].is_object()) {
      if (j["data"].contains("models")) {
        const std::string u = check_models(j["data"]["models"]);
        if (!u.empty()) return u;
      }
      const std::string du = explicit_dl_from_obj(j["data"]);
      if (!du.empty() && !is_webpage_url(du)) return du;
    }
  }
  const std::string direct = explicit_dl_from_obj(j);
  if (!direct.empty() && !is_webpage_url(direct)) return direct;
  return {};
}

std::string category_key(Tone3000Category c) {
  switch (c) {
    case Tone3000Category::kAmp: return "amp";
    case Tone3000Category::kPedal: return "pedal";
    case Tone3000Category::kIr: return "ir";
  }
  return "amp";
}

}  // namespace

std::string Tone3000Client::default_client_id() {
#ifdef RT_AMP_TONE3000_CLIENT_ID
  return std::string(RT_AMP_TONE3000_CLIENT_ID);
#else
  return {};
#endif
}

bool Tone3000Client::is_configured() {
  return !default_client_id().empty();
}

Tone3000Endpoints Tone3000Client::default_endpoints() {
  return {
      "https://www.tone3000.com/api/v1/oauth/authorize",
      "https://www.tone3000.com/api/v1/oauth/token",
      "https://www.tone3000.com/api/v1",
  };
}

std::string Tone3000Client::pkce_code_challenge_s256(const std::string& verifier) {
  const auto digest = sha256_bytes(verifier.data(), verifier.size());
  return base64url_encode(digest.data(), digest.size());
}

std::string Tone3000Client::build_authorize_url(const std::string& base_url,
                                                const std::string& client_id,
                                                const std::string& redirect_uri,
                                                const std::string& code_challenge,
                                                const std::string& state,
                                                Tone3000Category category) {
  std::ostringstream url;
  url << base_url
      << "?client_id=" << url_encode(client_id)
      << "&redirect_uri=" << url_encode(redirect_uri)
      << "&response_type=code"
      << "&code_challenge=" << url_encode(code_challenge)
      << "&code_challenge_method=S256"
      << "&state=" << url_encode(state)
      << "&prompt=select_tone"
      << "&preview=true";
  if (category == Tone3000Category::kAmp) {
    url << "&gears=amp_amp-cab&format=nam";
  } else if (category == Tone3000Category::kPedal) {
    url << "&gears=pedal&format=nam";
  } else if (category == Tone3000Category::kIr) {
    url << "&gears=cab";
  }
  return url.str();
}

Tone3000Client::~Tone3000Client() {
  cancel();
}

bool Tone3000Client::start_select(const Tone3000Request& req, std::string* out_error) {
  const std::string cid = req.client_id_override.empty() ? default_client_id() : req.client_id_override;
  if (cid.empty()) {
    if (out_error) *out_error = "TONE3000 direct sign-in unavailable\nUse Open Web to browse tones";
    return false;
  }

  cancel();
  if (worker_.joinable()) {
    worker_.join();
  }

  Tone3000Endpoints ep = default_endpoints();
  if (!req.endpoints_override.authorize_url.empty()) ep.authorize_url = req.endpoints_override.authorize_url;
  if (!req.endpoints_override.token_url.empty()) ep.token_url = req.endpoints_override.token_url;
  if (!req.endpoints_override.api_base_url.empty()) ep.api_base_url = req.endpoints_override.api_base_url;

  cancel_flag_.store(false, std::memory_order_release);
  {
    std::lock_guard<std::mutex> lk(status_mutex_);
    status_ = Tone3000Status{};
    status_.stage = Tone3000Stage::kWaitingBrowser;
    status_.target_kind = req.target_kind;
    status_.slot_uid = req.slot_uid;
  }
  notify_changed();

  worker_ = std::thread(&Tone3000Client::run_worker, this, req, cid, ep);
  return true;
}

void Tone3000Client::cancel() {
  cancel_flag_.store(true, std::memory_order_release);
  detail::platform_close_webview_modal();
  if (worker_.joinable()) {
    worker_.join();
  }
  bool was_active = false;
  {
    std::lock_guard<std::mutex> lk(status_mutex_);
    if (status_.stage == Tone3000Stage::kWaitingBrowser ||
        status_.stage == Tone3000Stage::kExchangingToken ||
        status_.stage == Tone3000Stage::kDownloading) {
      status_.stage = Tone3000Stage::kIdle;
      status_.error_message.clear();
      status_.progress = 0.0f;
      was_active = true;
    }
  }
  if (was_active) {
    notify_changed();
  }
}

void Tone3000Client::clear_error_or_done() {
  bool changed = false;
  {
    std::lock_guard<std::mutex> lk(status_mutex_);
    if (status_.stage == Tone3000Stage::kCompleted || status_.stage == Tone3000Stage::kError) {
      status_.stage = Tone3000Stage::kIdle;
      status_.error_message.clear();
      status_.progress = 0.0f;
      changed = true;
    }
  }
  if (changed) notify_changed();
}

Tone3000Status Tone3000Client::status() const {
  std::lock_guard<std::mutex> lk(status_mutex_);
  return status_;
}

void Tone3000Client::set_status(const Tone3000Status& next) {
  {
    std::lock_guard<std::mutex> lk(status_mutex_);
    status_ = next;
  }
  notify_changed();
}

void Tone3000Client::update_progress(float progress) {
  {
    std::lock_guard<std::mutex> lk(status_mutex_);
    status_.progress = std::clamp(progress, 0.0f, 1.0f);
  }
  notify_changed();
}

void Tone3000Client::notify_changed() {
  if (on_state_changed) {
    on_state_changed();
  }
}

void Tone3000Client::run_worker(Tone3000Request req, std::string client_id, Tone3000Endpoints endpoints) {
  ensure_net_init();

  auto fail = [&](const std::string& msg) {
    if (cancel_flag_.load(std::memory_order_acquire)) {
      Tone3000Status st{};
      st.stage = Tone3000Stage::kIdle;
      st.target_kind = req.target_kind;
      st.slot_uid = req.slot_uid;
      set_status(st);
      return;
    }
    Tone3000Status st{};
    st.stage = Tone3000Stage::kError;
    st.target_kind = req.target_kind;
    st.slot_uid = req.slot_uid;
    st.error_message = msg;
    set_status(st);
  };

  // 1. Bind ephemeral loopback callback listener on 127.0.0.1:0
  SocketHandle listen_sock = socket(AF_INET, SOCK_STREAM, 0);
  if (listen_sock == kInvalidSock) {
    fail("Local callback blocked\nCheck firewall & retry");
    return;
  }
  int reuse = 1;
  setsockopt(listen_sock, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));

  sockaddr_in sin{};
  sin.sin_family = AF_INET;
  sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  sin.sin_port = 0;
  if (bind(listen_sock, reinterpret_cast<const sockaddr*>(&sin), sizeof(sin)) != 0 ||
      listen(listen_sock, 4) != 0) {
    close_sock(listen_sock);
    fail("Local callback blocked\nCheck firewall & retry");
    return;
  }
  socklen_t slen = sizeof(sin);
  if (getsockname(listen_sock, reinterpret_cast<sockaddr*>(&sin), &slen) != 0) {
    close_sock(listen_sock);
    fail("Local callback blocked\nCheck firewall & retry");
    return;
  }
  set_nonblocking(listen_sock, true);
  const uint16_t port = ntohs(sin.sin_port);
  const std::string redirect_uri = "http://127.0.0.1:" + std::to_string(port) + "/callback";

  // 2. PKCE S256 verifier + challenge + CSRF state
  const std::string code_verifier = random_urlsafe_token(48);
  const std::string code_challenge = pkce_code_challenge_s256(code_verifier);
  const std::string state = random_urlsafe_token(24);
  const std::string auth_url =
      req.use_catalog_url
          ? build_catalog_url(endpoints.authorize_url, client_id, redirect_uri, code_challenge,
                              state, req.catalog_gear)
          : build_authorize_url(endpoints.authorize_url, client_id, redirect_uri, code_challenge,
                                state, req.category);

  bool used_webview = false;
  bool launched = false;
  if (req.open_browser_override) {
    launched = req.open_browser_override(auth_url);
  } else if (req.open_embedded_webview) {
    used_webview = detail::platform_open_webview_modal(
        auth_url, "TONE3000 Catalog", redirect_uri,
        [this]() { cancel_flag_.store(true, std::memory_order_release); });
    launched = used_webview || detail::platform_open_browser(auth_url);
  } else {
    launched = detail::platform_open_browser(auth_url);
  }
  if (!launched) {
    close_sock(listen_sock);
    fail("Could not open browser\nSet a default browser");
    return;
  }

  // 3. Wait for callback redirect (ignore /favicon.ico, poll every 50 ms)
  CallbackResult cb{};
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(std::max(1, req.timeout_sec));
  while (!cancel_flag_.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline) {
    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET(listen_sock, &rfds);
    timeval tv{0, 50000};
    const int sel = select(static_cast<int>(listen_sock + 1), &rfds, nullptr, nullptr, &tv);
    if (sel <= 0) continue;

    SocketHandle client_sock = accept(listen_sock, nullptr, nullptr);
    if (client_sock == kInvalidSock) continue;

    set_nonblocking(client_sock, false);
#if defined(_WIN32)
    DWORD rcv_ms = 2000;
    setsockopt(client_sock, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&rcv_ms), sizeof(rcv_ms));
#else
    timeval rtv{2, 0};
    setsockopt(client_sock, SOL_SOCKET, SO_RCVTIMEO, &rtv, sizeof(rtv));
#endif

    char req_buf[4096]{};
    const int nr = static_cast<int>(recv(client_sock, req_buf, sizeof(req_buf) - 1u, 0));
    std::string req_str(nr > 0 ? req_buf : "");
    const size_t line_end = req_str.find("\r\n");
    const std::string req_line =
        (line_end == std::string::npos) ? req_str : req_str.substr(0, line_end);
    const size_t sp1 = req_line.find(' ');
    const size_t sp2 = (sp1 == std::string::npos) ? std::string::npos : req_line.find(' ', sp1 + 1u);
    const std::string target = (sp1 != std::string::npos && sp2 != std::string::npos)
                                   ? req_line.substr(sp1 + 1u, sp2 - sp1 - 1u)
                                   : "/";

    if (target.rfind("/favicon.ico", 0) == 0) {
      const char* not_found = "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
      send(client_sock, not_found, static_cast<int>(std::strlen(not_found)), 0);
      close_sock(client_sock);
      continue;
    }

    const size_t qm = target.find('?');
    if (qm != std::string::npos) {
      parse_query_params(target.substr(qm + 1u), cb);
    }
    cb.received = true;

    const std::string err_detail =
        (!cb.error.empty() && !cb.error_description.empty())
            ? (cb.error + " - " + cb.error_description)
            : (!cb.error.empty() ? cb.error : cb.error_description);

    std::string reply_html;
    if (cb.canceled) {
      reply_html = build_callback_html("Selection Canceled", "Return to NamStage and click TONE3000 when ready.");
    } else if (!err_detail.empty()) {
      if (ascii_lower(cb.error) == "access_denied") {
        reply_html = build_callback_html(
            "Sign-in Canceled",
            "Return to NamStage and click TONE3000 to sign in again.");
      } else {
        reply_html = build_callback_html(
            "Authorization Error",
            "Return to NamStage and click TONE3000 to retry. Make sure you are signed in to tone3000.com. (" +
                html_escape(err_detail) + ")");
      }
    } else if (cb.state != state) {
      reply_html = build_callback_html("Security Check Failed", "Return to NamStage and click TONE3000 again.");
    } else {
      reply_html = build_callback_html("Sent to NamStage", "Your TONE3000 model is downloading. You can close this tab.");
    }
    send(client_sock, reply_html.data(), static_cast<int>(reply_html.size()), 0);
    close_sock(client_sock);
    if (used_webview) {
      detail::platform_close_webview_modal();
    } else if (!req.open_browser_override) {
      detail::platform_bring_app_to_front();
    }
    break;
  }
  close_sock(listen_sock);
  if (used_webview) {
    detail::platform_close_webview_modal();
  }

  if (cancel_flag_.load(std::memory_order_acquire)) {
    fail("Canceled");
    return;
  }
  if (!cb.received) {
    fail("Timed out in browser\nClick TONE3000 & pick a tone");
    return;
  }
  if (cb.canceled) {
    Tone3000Status idle{};
    idle.stage = Tone3000Stage::kIdle;
    idle.target_kind = req.target_kind;
    idle.slot_uid = req.slot_uid;
    set_status(idle);
    return;
  }
  if (!cb.error.empty() || !cb.error_description.empty()) {
    fail(friendly_t3k_oauth_error(cb.error, cb.error_description));
    return;
  }
  if (cb.state != state) {
    fail("Security check failed\nClick TONE3000 to retry");
    return;
  }
  if (cb.code.empty() || cb.tone_id.empty()) {
    fail("No tone was selected\nClick TONE3000 & pick a tone");
    return;
  }

  // 4. Exchange authorization_code for Bearer access_token
  {
    Tone3000Status st{};
    st.stage = Tone3000Stage::kExchangingToken;
    st.target_kind = req.target_kind;
    st.slot_uid = req.slot_uid;
    st.tone_id = cb.tone_id;
    set_status(st);
  }

  std::ostringstream form;
  form << "client_id=" << url_encode(client_id)
       << "&grant_type=authorization_code"
       << "&code=" << url_encode(cb.code)
       << "&redirect_uri=" << url_encode(redirect_uri)
       << "&code_verifier=" << url_encode(code_verifier);

  const auto tok_resp = dispatch_http_request(
      "POST", endpoints.token_url, {}, "application/x-www-form-urlencoded", form.str(), {}, cancel_flag_);
  if (cancel_flag_.load(std::memory_order_acquire)) {
    fail("Canceled");
    return;
  }
  if (!tok_resp.error.empty() || tok_resp.status_code < 200 || tok_resp.status_code >= 300) {
    if (!tok_resp.error.empty() || tok_resp.status_code == 0) {
      fail("Cannot reach TONE3000\nCheck connection & retry");
    } else if (tok_resp.status_code == 401 || tok_resp.status_code == 403) {
      fail("Session expired\nClick TONE3000 to retry");
    } else if (tok_resp.status_code == 429) {
      fail("Too many requests\nWait a moment & retry");
    } else if (tok_resp.status_code >= 500) {
      fail("TONE3000 is busy right now\nWait a moment & retry");
    } else {
      fail("TONE3000 sign-in error\nSign in at tone3000.com");
    }
    return;
  }
  const auto tok_json = nlohmann::json::parse(tok_resp.body.begin(), tok_resp.body.end(), nullptr, false);
  const std::string access_token =
      (tok_json.is_object() && tok_json.contains("access_token") && tok_json["access_token"].is_string())
          ? tok_json["access_token"].get<std::string>()
          : std::string();
  if (access_token.empty()) {
    fail("TONE3000 session missing\nClick TONE3000 to retry");
    return;
  }
  if (!req.session_file.empty()) {
    Tone3000AuthSession sess{};
    sess.access_token = access_token;
    if (tok_json.contains("refresh_token") && tok_json["refresh_token"].is_string()) {
      sess.refresh_token = tok_json["refresh_token"].get<std::string>();
    }
    const int64_t exp_in =
        (tok_json.contains("expires_in") && tok_json["expires_in"].is_number_integer())
            ? tok_json["expires_in"].get<int64_t>()
            : 3600;
    const auto now_s = std::chrono::duration_cast<std::chrono::seconds>(
                           std::chrono::system_clock::now().time_since_epoch())
                           .count();
    sess.expires_at_unix = static_cast<int64_t>(now_s) + std::max<int64_t>(60, exp_in);
    fetch_user_profile(endpoints, access_token, sess, nullptr, &cancel_flag_);
    save_session(req.session_file, sess);
  }

  // 5. Fetch tone metadata + model download URL
  std::string api_base = endpoints.api_base_url;
  if (!api_base.empty() && api_base.back() == '/') api_base.pop_back();
  const std::string tone_url = api_base + "/tones/" + url_encode(cb.tone_id);

  const auto meta_resp =
      dispatch_http_request("GET", tone_url, access_token, {}, {}, {}, cancel_flag_);
  if (cancel_flag_.load(std::memory_order_acquire)) {
    fail("Canceled");
    return;
  }
  if (!meta_resp.error.empty() || meta_resp.status_code < 200 || meta_resp.status_code >= 300) {
    if (!meta_resp.error.empty() || meta_resp.status_code == 0) {
      fail("Cannot reach TONE3000\nCheck connection & retry");
    } else if (meta_resp.status_code == 401 || meta_resp.status_code == 403) {
      fail("Session expired\nClick TONE3000 to retry");
    } else if (meta_resp.status_code == 404) {
      fail("Tone is unavailable\nPick another tone");
    } else if (meta_resp.status_code >= 500) {
      fail("TONE3000 server error\nWait a moment & retry");
    } else {
      fail("Could not load tone\nPick another tone");
    }
    return;
  }
  const auto meta_json = nlohmann::json::parse(meta_resp.body.begin(), meta_resp.body.end(), nullptr, false);
  if (!meta_json.is_object()) {
    fail("Invalid tone data\nPick another tone");
    return;
  }

  std::string tone_title = extract_tone_field_str(meta_json, {"title", "name"});
  if (tone_title.empty() && meta_json.contains("data") && meta_json["data"].is_object()) {
    tone_title = extract_tone_field_str(meta_json["data"], {"title", "name"});
  }
  if (tone_title.empty()) tone_title = "Tone " + cb.tone_id;

  std::string creator = extract_tone_field_str(meta_json, {"creator", "author"});
  if (creator.empty() && meta_json.contains("user") && meta_json["user"].is_object()) {
    creator = extract_tone_field_str(meta_json["user"], {"username", "name"});
  }

  std::string tone_gear = extract_tone_field_str(meta_json, {"gear", "gear_type"});
  if (tone_gear.empty() && meta_json.contains("data") && meta_json["data"].is_object()) {
    tone_gear = extract_tone_field_str(meta_json["data"], {"gear", "gear_type"});
  }

  std::string tone_license =
      extract_tone_field_str(meta_json, {"license", "license_name", "license_type"});
  if (tone_license.empty() && meta_json.contains("license") && meta_json["license"].is_object()) {
    tone_license = extract_tone_field_str(meta_json["license"], {"short_name", "code", "name", "id"});
  }
  if (tone_license.empty() && meta_json.contains("data") && meta_json["data"].is_object()) {
    tone_license =
        extract_tone_field_str(meta_json["data"], {"license", "license_name", "license_type"});
  }

  std::string file_ext;
  std::string variant_id;
  std::string dl_url = pick_model_download_url(meta_json, req.category, file_ext, &variant_id);
  auto query_models_endpoint = [&](const std::string& extra_query) -> std::string {
    const std::string models_url =
        api_base + "/models?tone_id=" + url_encode(cb.tone_id) + "&page_size=100" + extra_query;
    const auto models_resp = dispatch_http_request(
        "GET", models_url, access_token, {}, {}, {}, cancel_flag_);
    if (models_resp.status_code >= 200 && models_resp.status_code < 300) {
      const auto mj = nlohmann::json::parse(models_resp.body.begin(), models_resp.body.end(), nullptr, false);
      if (mj.is_array()) {
        nlohmann::json wrap = nlohmann::json::object();
        wrap["models"] = mj;
        return pick_model_download_url(wrap, req.category, file_ext, &variant_id);
      }
      if (mj.is_object()) {
        return pick_model_download_url(mj, req.category, file_ext, &variant_id);
      }
    }
    return {};
  };
  if (dl_url.empty()) {
    dl_url = query_models_endpoint({});
  }
  if (dl_url.empty()) {
    dl_url = query_models_endpoint("&architecture=2");
  }
  if (dl_url.empty()) {
    write_t3k_diagnostic_log(req.download_dir, meta_resp.status_code, tone_url,
                             meta_resp.content_type, meta_resp.body.size(), "no_model_url");
    fail("No NAM or IR file found\nPick a NAM or IR tone");
    return;
  }

  const ParsedUrl api_u = parse_http_url(endpoints.api_base_url);
  if (dl_url.front() == '/' && api_u.valid) {
    const bool is_default_port =
        (api_u.scheme == "https" && api_u.port == 443) ||
        (api_u.scheme == "http" && api_u.port == 80);
    dl_url = api_u.scheme + "://" + api_u.host +
             (is_default_port ? std::string() : (":" + std::to_string(api_u.port))) + dl_url;
  } else if (api_u.valid && ascii_lower(api_u.host) == "www.tone3000.com") {
    const std::string prefix = "https://tone3000.com/";
    if (dl_url.size() > prefix.size() &&
        ascii_lower(dl_url.substr(0, prefix.size())) == prefix) {
      dl_url = "https://www.tone3000.com/" + dl_url.substr(prefix.size());
    }
  }

  {
    Tone3000Status st{};
    st.stage = Tone3000Stage::kDownloading;
    st.target_kind = req.target_kind;
    st.slot_uid = req.slot_uid;
    st.tone_name = tone_title;
    st.creator = creator;
    st.tone_id = cb.tone_id;
    st.progress = 0.0f;
    set_status(st);
  }

  // Send Bearer when downloading from API host / tone3000.com; omit for third-party presigned S3/R2 links
  const ParsedUrl dl_u = parse_http_url(dl_url);
  const std::string dl_host = ascii_lower(dl_u.host);
  const bool send_bearer =
      (dl_host == ascii_lower(api_u.host)) ||
      (dl_host == "tone3000.com") ||
      (dl_host.size() > 13u && dl_host.compare(dl_host.size() - 13u, 13u, ".tone3000.com") == 0);
  const std::string dl_bearer = send_bearer ? access_token : std::string();

  const auto file_resp = dispatch_http_request(
      "GET", dl_url, dl_bearer, {}, {},
      [&](size_t got, int64_t total) {
        if (total > 0) {
          update_progress(static_cast<float>(got) / static_cast<float>(total));
        }
      },
      cancel_flag_);
  if (cancel_flag_.load(std::memory_order_acquire)) {
    fail("Canceled");
    return;
  }
  if (!file_resp.error.empty() || file_resp.status_code < 200 || file_resp.status_code >= 300 ||
      file_resp.body.empty()) {
    write_t3k_diagnostic_log(req.download_dir, file_resp.status_code,
                             file_resp.final_url.empty() ? dl_url : file_resp.final_url,
                             file_resp.content_type, file_resp.body.size(),
                             !file_resp.error.empty() ? file_resp.error : "http_status");
    if (!file_resp.error.empty() || file_resp.status_code == 0) {
      fail("Download interrupted\nCheck connection & retry");
    } else if (file_resp.status_code == 401 || file_resp.status_code == 403) {
      fail("Download expired\nClick TONE3000 to retry");
    } else if (file_resp.status_code >= 500) {
      fail("Download unavailable\nWait a moment & retry");
    } else {
      fail("Downloaded file empty\nPick another tone");
    }
    return;
  }

  std::string val_err;
  std::string val_reason;
  if (!validate_and_diagnose_payload(file_resp.body, file_ext, req.category,
                                     file_resp.content_type, val_err, val_reason)) {
    write_t3k_diagnostic_log(req.download_dir, file_resp.status_code,
                             file_resp.final_url.empty() ? dl_url : file_resp.final_url,
                             file_resp.content_type, file_resp.body.size(), val_reason);
    fail(val_err);
    return;
  }

  // 6. Write downloaded asset + .t3kmeta sidecar atomically
  std::error_code ec;
  std::filesystem::create_directories(req.download_dir, ec);
  if (ec) {
    fail("Could not save tone\nCheck folder permissions");
    return;
  }

  std::string clean_base = sanitize_filename(tone_title, "tone_" + cb.tone_id);
  const std::string lower_base = ascii_lower(clean_base);
  if (lower_base.size() >= file_ext.size() &&
      lower_base.compare(lower_base.size() - file_ext.size(), file_ext.size(), file_ext) == 0) {
    clean_base.resize(clean_base.size() - file_ext.size());
  }
  const std::filesystem::path final_path = req.download_dir / (clean_base + file_ext);
  std::filesystem::path tmp_path = final_path;
  tmp_path += ".tmp";

  {
    std::ofstream ofs(tmp_path, std::ios::binary | std::ios::trunc);
    if (!ofs) {
      fail("Could not write downloaded file");
      return;
    }
    ofs.write(reinterpret_cast<const char*>(file_resp.body.data()),
              static_cast<std::streamsize>(file_resp.body.size()));
    ofs.close();
    if (!ofs) {
      std::filesystem::remove(tmp_path, ec);
      fail("Disk write error saving TONE3000 file");
      return;
    }
  }
  std::filesystem::rename(tmp_path, final_path, ec);
  if (ec) {
    std::filesystem::remove(tmp_path, ec);
    fail("Could not finalize downloaded TONE3000 file");
    return;
  }

  // Save .t3kmeta sidecar identifying source as tone3000
  {
    std::filesystem::path meta_path = final_path;
    meta_path += ".t3kmeta";
    nlohmann::json sidecar = {
        {"source", "tone3000"},
        {"tone_id", cb.tone_id},
        {"variant_id", variant_id},
        {"model_id", variant_id},
        {"format", (file_ext == ".wav") ? "ir" : "nam"},
        {"title", tone_title},
        {"creator", creator},
        {"category", category_key(req.category)},
    };
    if (!tone_gear.empty()) {
      sidecar["gear"] = tone_gear;
    }
    if (!tone_license.empty()) {
      sidecar["license"] = tone_license;
    }
    std::ofstream mfs(meta_path, std::ios::binary | std::ios::trunc);
    if (mfs) {
      mfs << sidecar.dump(2);
    }
  }

  Tone3000Status done{};
  {
    std::lock_guard<std::mutex> lk(status_mutex_);
    done.stage = Tone3000Stage::kCompleted;
    done.target_kind = req.target_kind;
    done.slot_uid = req.slot_uid;
    done.tone_name = tone_title;
    done.creator = creator;
    done.tone_id = cb.tone_id;
    done.saved_path = final_path.string();
    done.progress = 1.0f;
    done.completion_seq = next_seq_++;
    status_ = done;
  }
  notify_changed();
}

// -----------------------------------------------------------------------------
// Embedded Sidebar Browser: API v1 + Session Persistence + Caching
// -----------------------------------------------------------------------------
namespace {

std::string strip_trailing_slash(std::string s) {
  while (!s.empty() && s.back() == '/') s.pop_back();
  return s;
}

std::string gear_filter_api_param(Tone3000GearFilter gear) {
  switch (gear) {
    case Tone3000GearFilter::kAmp: return "amp";
    case Tone3000GearFilter::kAmpCab: return "amp-cab";
    case Tone3000GearFilter::kPedal: return "pedal";
    case Tone3000GearFilter::kIr: return "cab";
    case Tone3000GearFilter::kOutboard: return "outboard";
    case Tone3000GearFilter::kSpaces: return "space";
    case Tone3000GearFilter::kExperimental: return "experimental";
    case Tone3000GearFilter::kAll: break;
  }
  return {};
}

std::string extract_json_id(const nlohmann::json& obj) {
  if (!obj.is_object() || !obj.contains("id")) return {};
  const auto& v = obj["id"];
  if (v.is_string()) return v.get<std::string>();
  if (v.is_number_integer()) return std::to_string(v.get<int64_t>());
  if (v.is_number_unsigned()) return std::to_string(v.get<uint64_t>());
  return {};
}

int extract_json_int(const nlohmann::json& obj, std::initializer_list<const char*> keys, int def = 0) {
  if (!obj.is_object()) return def;
  for (const char* k : keys) {
    auto it = obj.find(k);
    if (it != obj.end() && it->is_number_integer()) {
      return it->get<int>();
    }
  }
  return def;
}

int64_t extract_json_i64(const nlohmann::json& obj, std::initializer_list<const char*> keys, int64_t def = 0) {
  if (!obj.is_object()) return def;
  for (const char* k : keys) {
    auto it = obj.find(k);
    if (it != obj.end() && it->is_number_integer()) {
      return it->get<int64_t>();
    }
  }
  return def;
}

bool extract_json_bool(const nlohmann::json& obj, std::initializer_list<const char*> keys, bool def = false) {
  if (!obj.is_object()) return def;
  for (const char* k : keys) {
    auto it = obj.find(k);
    if (it != obj.end() && it->is_boolean()) {
      return it->get<bool>();
    }
  }
  return def;
}

std::string normalize_api_url(const std::string& raw_url, const std::string& api_base_url) {
  if (raw_url.empty()) return {};
  const ParsedUrl api_u = parse_http_url(api_base_url);
  if (raw_url.front() == '/' && api_u.valid) {
    const bool is_default_port =
        (api_u.scheme == "https" && api_u.port == 443) ||
        (api_u.scheme == "http" && api_u.port == 80);
    return api_u.scheme + "://" + api_u.host +
           (is_default_port ? std::string() : (":" + std::to_string(api_u.port))) + raw_url;
  }
  if (api_u.valid && ascii_lower(api_u.host) == "www.tone3000.com") {
    const std::string prefix = "https://tone3000.com/";
    if (raw_url.size() > prefix.size() &&
        ascii_lower(raw_url.substr(0, prefix.size())) == prefix) {
      return "https://www.tone3000.com/" + raw_url.substr(prefix.size());
    }
  }
  return raw_url;
}

bool should_send_bearer(const std::string& url, const std::string& api_base_url) {
  const ParsedUrl api_u = parse_http_url(api_base_url);
  const ParsedUrl dl_u = parse_http_url(url);
  const std::string dl_host = ascii_lower(dl_u.host);
  return (dl_host == ascii_lower(api_u.host)) ||
         (dl_host == "tone3000.com") ||
         (dl_host.size() > 13u && dl_host.compare(dl_host.size() - 13u, 13u, ".tone3000.com") == 0);
}

Tone3000ModelVariant parse_model_variant(const nlohmann::json& item) {
  Tone3000ModelVariant m{};
  if (!item.is_object()) return m;
  m.id = extract_json_id(item);
  m.name = extract_tone_field_str(item, {"name", "title", "file_name"});
  m.model_url = extract_tone_field_str(item, {"model_url", "download_url", "file_url"});
  if (m.model_url.empty()) {
    const std::string u = extract_tone_field_str(item, {"url"});
    const std::string ulo = ascii_lower(u);
    if (!u.empty() && !is_webpage_url(u) &&
        (ulo.find(".nam") != std::string::npos || ulo.find(".wav") != std::string::npos ||
         ulo.find("/download") != std::string::npos)) {
      m.model_url = u;
    }
  }
  m.format = ascii_lower(extract_tone_field_str(item, {"format", "file_type"}));
  if (m.format.empty()) {
    const std::string ulo = ascii_lower(m.model_url);
    if (ulo.find(".wav") != std::string::npos) m.format = "ir";
    else m.format = "nam";
  }
  if (item.contains("architecture")) {
    if (item["architecture"].is_string()) m.architecture = item["architecture"].get<std::string>();
    else if (item["architecture"].is_number_integer())
      m.architecture = std::to_string(item["architecture"].get<int>());
  }
  m.size = ascii_lower(extract_tone_field_str(item, {"size", "model_size"}));
  m.file_size = extract_json_i64(item, {"file_size", "size_bytes"}, 0);
  if (m.name.empty()) {
    if (!m.size.empty()) m.name = m.size;
    else if (!m.id.empty()) m.name = "Model " + m.id;
    else m.name = "Default";
  }
  return m;
}

Tone3000ToneItem parse_tone_item(const nlohmann::json& obj) {
  Tone3000ToneItem t{};
  if (!obj.is_object()) return t;
  t.id = extract_json_id(obj);
  t.title = extract_tone_field_str(obj, {"title", "name"});
  if (t.title.empty() && !t.id.empty()) t.title = "Tone " + t.id;

  t.creator = extract_tone_field_str(obj, {"creator", "author", "username"});
  if (t.creator.empty() && obj.contains("user") && obj["user"].is_object()) {
    t.creator = extract_tone_field_str(obj["user"], {"username", "name"});
  }
  t.license = extract_tone_field_str(obj, {"license", "license_name", "license_type"});
  if (t.license.empty() && obj.contains("license") && obj["license"].is_object()) {
    t.license = extract_tone_field_str(obj["license"], {"short_name", "code", "name", "id"});
  }
  t.gear = ascii_lower(extract_tone_field_str(obj, {"gear", "gear_type"}));
  t.format = ascii_lower(extract_tone_field_str(obj, {"format", "file_type"}));
  const bool format_was_missing = t.format.empty();

  t.thumbnail_url = extract_tone_field_str(
      obj, {"thumbnail_url", "image_url", "cover_url", "photo_url", "picture_url"});
  if (t.thumbnail_url.empty() && obj.contains("images") && obj["images"].is_array() &&
      !obj["images"].empty()) {
    const auto& img0 = obj["images"][0];
    if (img0.is_string()) t.thumbnail_url = img0.get<std::string>();
    else if (img0.is_object()) {
      t.thumbnail_url = extract_tone_field_str(img0, {"url", "thumbnail_url", "src"});
    }
  }

  t.is_favorited = extract_json_bool(obj, {"is_favorited", "favorited", "is_favorite"}, false);
  t.calibrated = extract_json_bool(obj, {"calibrated", "is_calibrated"}, false);
  if (!t.calibrated) {
    if ((obj.contains("input_level") && obj["input_level"].is_number()) ||
        (obj.contains("input_level_dbu") && obj["input_level_dbu"].is_number()) ||
        (obj.contains("calibration_dbu") && obj["calibration_dbu"].is_number())) {
      t.calibrated = true;
    }
  }
  t.verified = extract_json_bool(obj, {"verified", "is_verified", "creator_verified"}, false);
  if (!t.verified && obj.contains("user") && obj["user"].is_object()) {
    t.verified = extract_json_bool(obj["user"], {"verified", "is_verified"}, false);
  }
  t.make = extract_tone_field_str(obj, {"make", "brand", "manufacturer", "amp_make"});
  if (t.make.empty() && obj.contains("make") && obj["make"].is_object()) {
    t.make = extract_tone_field_str(obj["make"], {"name", "title"});
  }
  t.size = ascii_lower(extract_tone_field_str(obj, {"size", "model_size"}));
  auto parse_tag_array = [&](const char* key) {
    if (!obj.contains(key) || !obj[key].is_array()) return;
    for (const auto& tj : obj[key]) {
      std::string tag_s;
      if (tj.is_string()) tag_s = tj.get<std::string>();
      else if (tj.is_object()) tag_s = extract_tone_field_str(tj, {"name", "label", "slug", "title"});
      if (!tag_s.empty()) t.tags.push_back(std::move(tag_s));
    }
  };
  parse_tag_array("tags");
  parse_tag_array("genres");
  parse_tag_array("styles");

  t.models_count = extract_json_int(obj, {"models_count", "model_count", "modelsCount"}, 0);
  t.downloads_count = extract_json_int(
      obj, {"downloads_count", "download_count", "downloads", "downloadsCount", "total_downloads"}, 0);
  t.favorites_count = extract_json_int(
      obj, {"favorites_count", "favorite_count", "favorites", "favoritesCount"}, 0);

  if (extract_json_int(obj, {"a2_models_count", "a2ModelsCount"}, 0) > 0) {
    t.is_a2 = true;
  }
  if (!t.is_a2 && obj.contains("architecture")) {
    if (obj["architecture"].is_number_integer() && obj["architecture"].get<int>() >= 2) {
      t.is_a2 = true;
    } else if (obj["architecture"].is_string()) {
      const std::string a = ascii_lower(obj["architecture"].get<std::string>());
      if (a == "2" || a == "a2" || a == "v2") t.is_a2 = true;
    }
  }
  if (obj.contains("models") && obj["models"].is_array()) {
    for (const auto& mj : obj["models"]) {
      auto mv = parse_model_variant(mj);
      if (!mv.model_url.empty() || !mv.id.empty()) {
        if (mv.architecture == "2" || ascii_lower(mv.architecture) == "a2") {
          t.is_a2 = true;
        }
        if (t.size.empty() && !mv.size.empty()) {
          t.size = mv.size;
        }
        t.models.push_back(std::move(mv));
      }
    }
    if (t.models_count == 0) t.models_count = static_cast<int>(t.models.size());
  }
  if (format_was_missing) {
    if (!t.models.empty() && !t.models.front().format.empty()) {
      t.format = t.models.front().format;
    } else {
      t.format = (t.gear == "cab" || t.gear == "ir" || t.gear == "space") ? "ir" : "nam";
    }
  }
  return t;
}

bool tone_matches_gear_filter(const Tone3000ToneItem& t, Tone3000GearFilter filter) {
  switch (filter) {
    case Tone3000GearFilter::kAll: return true;
    case Tone3000GearFilter::kAmp: return t.gear == "amp" || t.gear == "amp-head" || t.gear == "amp_head";
    case Tone3000GearFilter::kAmpCab: return t.gear == "amp-cab" || t.gear == "amp_cab" || t.gear == "full-rig";
    case Tone3000GearFilter::kPedal: return t.gear == "pedal";
    case Tone3000GearFilter::kIr:
      return t.gear == "cab" || t.gear == "cabinet" ||
             (t.format == "ir" && t.gear != "space" && t.gear != "spaces" && t.gear != "experimental");
    case Tone3000GearFilter::kOutboard: return t.gear == "outboard";
    case Tone3000GearFilter::kSpaces: return t.gear == "space" || t.gear == "spaces";
    case Tone3000GearFilter::kExperimental: return t.gear == "experimental";
  }
  return true;
}

bool tone_matches_query(const Tone3000ToneItem& t, const std::string& query) {
  if (query.empty()) return true;
  const std::string q = ascii_lower(query);
  if (ascii_lower(t.title).find(q) != std::string::npos) return true;
  if (ascii_lower(t.creator).find(q) != std::string::npos) return true;
  if (ascii_lower(t.gear).find(q) != std::string::npos) return true;
  return false;
}

}  // namespace

std::string Tone3000Client::build_login_authorize_url(const std::string& base_url,
                                                      const std::string& client_id,
                                                      const std::string& redirect_uri,
                                                      const std::string& code_challenge,
                                                      const std::string& state) {
  std::ostringstream url;
  url << base_url
      << "?client_id=" << url_encode(client_id)
      << "&redirect_uri=" << url_encode(redirect_uri)
      << "&response_type=code"
      << "&code_challenge=" << url_encode(code_challenge)
      << "&code_challenge_method=S256"
      << "&state=" << url_encode(state);
  return url.str();
}

std::string Tone3000Client::build_catalog_url(const std::string& base_url,
                                              const std::string& client_id,
                                              const std::string& redirect_uri,
                                              const std::string& code_challenge,
                                              const std::string& state,
                                              Tone3000GearFilter gear) {
  std::ostringstream url;
  url << base_url
      << "?client_id=" << url_encode(client_id)
      << "&redirect_uri=" << url_encode(redirect_uri)
      << "&response_type=code"
      << "&code_challenge=" << url_encode(code_challenge)
      << "&code_challenge_method=S256"
      << "&state=" << url_encode(state)
      << "&prompt=select_tone"
      << "&menubar=true"
      << "&preview=true";
  switch (gear) {
    case Tone3000GearFilter::kAmp:
      url << "&gears=amp&format=nam";
      break;
    case Tone3000GearFilter::kAmpCab:
      url << "&gears=amp-cab&format=nam";
      break;
    case Tone3000GearFilter::kPedal:
      url << "&gears=pedal&format=nam";
      break;
    case Tone3000GearFilter::kIr:
      url << "&gears=cab";
      break;
    case Tone3000GearFilter::kOutboard:
      url << "&gears=outboard";
      break;
    case Tone3000GearFilter::kSpaces:
      url << "&gears=space";
      break;
    case Tone3000GearFilter::kExperimental:
      url << "&gears=experimental";
      break;
    case Tone3000GearFilter::kAll:
      break;
  }
  return url.str();
}

bool Tone3000Client::save_session(const std::filesystem::path& session_file,
                                  const Tone3000AuthSession& session) {
  std::error_code ec;
  if (session_file.has_parent_path()) {
    std::filesystem::create_directories(session_file.parent_path(), ec);
    if (ec) return false;
  }
  nlohmann::json j = {
      {"version", 1},
      {"access_token", session.access_token},
      {"refresh_token", session.refresh_token},
      {"expires_at_unix", session.expires_at_unix},
      {"username", session.username},
      {"user_id", session.user_id},
      {"avatar_url", session.avatar_url},
  };
  std::filesystem::path tmp = session_file;
  tmp += ".tmp";
  {
    std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
    if (!ofs) return false;
    ofs << j.dump(2);
    ofs.close();
    if (!ofs) {
      std::filesystem::remove(tmp, ec);
      return false;
    }
  }
#ifndef _WIN32
  std::filesystem::permissions(
      tmp,
      std::filesystem::perms::owner_read | std::filesystem::perms::owner_write,
      std::filesystem::perm_options::replace, ec);
  ec.clear();
#endif
  std::filesystem::rename(tmp, session_file, ec);
  if (ec) {
    std::filesystem::remove(tmp, ec);
    return false;
  }
  return true;
}

bool Tone3000Client::load_session(const std::filesystem::path& session_file,
                                  Tone3000AuthSession& out_session) {
  out_session = Tone3000AuthSession{};
  std::ifstream ifs(session_file, std::ios::binary);
  if (!ifs) return false;
  const auto j = nlohmann::json::parse(ifs, nullptr, false);
  if (!j.is_object()) return false;
  out_session.access_token = j.value("access_token", std::string());
  out_session.refresh_token = j.value("refresh_token", std::string());
  out_session.expires_at_unix = j.value("expires_at_unix", int64_t{0});
  out_session.username = j.value("username", std::string());
  out_session.user_id = j.value("user_id", std::string());
  out_session.avatar_url = j.value("avatar_url", std::string());
  return out_session.is_authenticated();
}

void Tone3000Client::clear_session(const std::filesystem::path& session_file) {
  std::error_code ec;
  std::filesystem::remove(session_file, ec);
}

bool Tone3000Client::refresh_access_token(const Tone3000Endpoints& endpoints,
                                          const std::string& client_id,
                                          Tone3000AuthSession& session,
                                          std::string* out_error,
                                          const std::atomic<bool>* cancel_flag) {
  if (session.refresh_token.empty()) {
    if (out_error) *out_error = "No refresh token available";
    return false;
  }
  ensure_net_init();
  std::atomic<bool> local_cancel{false};
  const std::atomic<bool>& cf = cancel_flag ? *cancel_flag : local_cancel;

  const std::string cid = client_id.empty() ? default_client_id() : client_id;
  const std::string token_url =
      endpoints.token_url.empty() ? default_endpoints().token_url : endpoints.token_url;

  std::ostringstream form;
  form << "client_id=" << url_encode(cid)
       << "&grant_type=refresh_token"
       << "&refresh_token=" << url_encode(session.refresh_token);

  const auto resp = dispatch_http_request(
      "POST", token_url, {}, "application/x-www-form-urlencoded", form.str(), {}, cf);
  if (!resp.error.empty() || resp.status_code < 200 || resp.status_code >= 300) {
    if (out_error) {
      *out_error = !resp.error.empty() ? resp.error
                                       : ("Token refresh failed (HTTP " +
                                          std::to_string(resp.status_code) + ")");
    }
    return false;
  }
  const auto j = nlohmann::json::parse(resp.body.begin(), resp.body.end(), nullptr, false);
  if (!j.is_object() || !j.contains("access_token") || !j["access_token"].is_string()) {
    if (out_error) *out_error = "Invalid token refresh response";
    return false;
  }
  session.access_token = j["access_token"].get<std::string>();
  if (j.contains("refresh_token") && j["refresh_token"].is_string() &&
      !j["refresh_token"].get<std::string>().empty()) {
    session.refresh_token = j["refresh_token"].get<std::string>();
  }
  const int64_t expires_in = extract_json_i64(j, {"expires_in"}, 3600);
  const auto now_sec = std::chrono::duration_cast<std::chrono::seconds>(
                           std::chrono::system_clock::now().time_since_epoch())
                           .count();
  session.expires_at_unix = static_cast<int64_t>(now_sec) + std::max<int64_t>(60, expires_in);
  return true;
}

bool Tone3000Client::fetch_user_profile(const Tone3000Endpoints& endpoints,
                                        const std::string& access_token,
                                        Tone3000AuthSession& out_session,
                                        std::string* out_error,
                                        const std::atomic<bool>* cancel_flag) {
  ensure_net_init();
  std::atomic<bool> local_cancel{false};
  const std::atomic<bool>& cf = cancel_flag ? *cancel_flag : local_cancel;

  const std::string api_base = strip_trailing_slash(
      endpoints.api_base_url.empty() ? default_endpoints().api_base_url : endpoints.api_base_url);
  const auto resp =
      dispatch_http_request("GET", api_base + "/user", access_token, {}, {}, {}, cf);
  if (!resp.error.empty() || resp.status_code < 200 || resp.status_code >= 300) {
    if (out_error) {
      *out_error = !resp.error.empty() ? resp.error
                                       : ("User fetch failed (HTTP " +
                                          std::to_string(resp.status_code) + ")");
    }
    return false;
  }
  const auto j = nlohmann::json::parse(resp.body.begin(), resp.body.end(), nullptr, false);
  if (!j.is_object()) {
    if (out_error) *out_error = "Invalid user profile response";
    return false;
  }
  const nlohmann::json& u = (j.contains("data") && j["data"].is_object()) ? j["data"] : j;
  out_session.user_id = extract_json_id(u);
  out_session.username = extract_tone_field_str(u, {"username", "name", "handle"});
  out_session.avatar_url = extract_tone_field_str(u, {"avatar_url", "image_url", "picture"});
  return !out_session.username.empty() || !out_session.user_id.empty();
}

Tone3000BrowsePage Tone3000Client::fetch_tones(const Tone3000Endpoints& endpoints,
                                               const std::string& access_token,
                                               Tone3000BrowseSource source,
                                               Tone3000GearFilter gear,
                                               const std::string& query,
                                               int page,
                                               int page_size,
                                               const std::atomic<bool>* cancel_flag,
                                               const std::string& tags_csv,
                                               const std::string& format_filter,
                                               const Tone3000SearchFilters& extra_filters) {
  Tone3000BrowsePage out{};
  out.page = std::max(1, page);
  out.page_size = std::clamp(page_size, 1, 100);

  ensure_net_init();
  std::atomic<bool> local_cancel{false};
  const std::atomic<bool>& cf = cancel_flag ? *cancel_flag : local_cancel;

  const std::string api_base = strip_trailing_slash(
      endpoints.api_base_url.empty() ? default_endpoints().api_base_url : endpoints.api_base_url);
  const std::string gear_param = gear_filter_api_param(gear);
  const std::string fmt_param = ascii_lower(format_filter);
  const bool has_fmt_filter = (fmt_param == "nam" || fmt_param == "ir");
  const bool has_extra_filter = !extra_filters.empty();
  const bool has_search_filter =
      !query.empty() || !tags_csv.empty() || has_fmt_filter || has_extra_filter;
  const bool trending_search =
      (source == Tone3000BrowseSource::kTrending && !access_token.empty() &&
       (out.page > 1 || has_search_filter));
  const bool discover_search =
      !access_token.empty() &&
      (source == Tone3000BrowseSource::kLatest || source == Tone3000BrowseSource::kMostDownloaded ||
       source == Tone3000BrowseSource::kTopFavorited ||
       source == Tone3000BrowseSource::kHiddenGems || source == Tone3000BrowseSource::kShuffle);
  const bool uses_search_endpoint = (trending_search || discover_search);

  auto build_url = [&](const std::string& q_str, const Tone3000SearchFilters& ef) -> std::string {
    auto append_common_filters = [&](std::ostringstream& os) {
      if (!gear_param.empty()) os << "&gear=" << url_encode(gear_param);
      if (has_fmt_filter) os << "&format=" << url_encode(fmt_param);
      if (!q_str.empty()) os << "&query=" << url_encode(q_str);
      if (!tags_csv.empty()) os << "&tags=" << url_encode(tags_csv);
      if (uses_search_endpoint) {
        if (!ef.makes_csv.empty()) os << "&makes=" << url_encode(ef.makes_csv);
        if (!ef.sizes_csv.empty()) os << "&sizes=" << url_encode(ef.sizes_csv);
        if (!ef.architecture.empty()) os << "&architecture=" << url_encode(ef.architecture);
        if (ef.calibrated) os << "&calibrated=true";
      }
    };

    std::ostringstream url;
    switch (source) {
      case Tone3000BrowseSource::kTrending:
        if (trending_search) {
          const int search_page = !has_search_filter ? std::max(1, out.page - 1) : out.page;
          url << api_base << "/tones/search?page=" << search_page
              << "&page_size=" << out.page_size
              << "&sort=" << (!q_str.empty() ? "best-match" : "trending");
          append_common_filters(url);
        } else {
          url << api_base << "/tones/trending";
          if (!gear_param.empty()) url << "?gear=" << url_encode(gear_param);
        }
        break;
      case Tone3000BrowseSource::kLatest:
        if (discover_search) {
          url << api_base << "/tones/search?page=" << out.page << "&page_size=" << out.page_size
              << "&sort=newest";
          append_common_filters(url);
        } else {
          url << api_base << "/tones/latest";
          if (!gear_param.empty()) url << "?gear=" << url_encode(gear_param);
        }
        break;
      case Tone3000BrowseSource::kMostDownloaded:
        if (discover_search) {
          url << api_base << "/tones/search?page=" << out.page << "&page_size=" << out.page_size
              << "&sort=downloads-all-time";
          append_common_filters(url);
        } else {
          url << api_base << "/tones/trending";
          if (!gear_param.empty()) url << "?gear=" << url_encode(gear_param);
        }
        break;
      case Tone3000BrowseSource::kTopFavorited:
        if (discover_search) {
          url << api_base << "/tones/search?page=" << out.page << "&page_size=" << out.page_size
              << "&sort=downloads-all-time";
          append_common_filters(url);
        } else {
          url << api_base << "/tones/trending";
          if (!gear_param.empty()) url << "?gear=" << url_encode(gear_param);
        }
        break;
      case Tone3000BrowseSource::kHiddenGems:
        if (discover_search) {
          const int gem_page = !has_search_filter ? (out.page + 2) : out.page;
          url << api_base << "/tones/search?page=" << gem_page << "&page_size=" << out.page_size
              << "&sort=trending";
          append_common_filters(url);
        } else {
          url << api_base << "/tones/latest";
          if (!gear_param.empty()) url << "?gear=" << url_encode(gear_param);
        }
        break;
      case Tone3000BrowseSource::kShuffle:
        if (discover_search) {
          uint32_t rnd = 1u;
          detail::platform_random_bytes(reinterpret_cast<uint8_t*>(&rnd), sizeof(rnd));
          const int shuf_page =
              !has_search_filter ? (1 + static_cast<int>(rnd % 8u) + (out.page - 1)) : out.page;
          url << api_base << "/tones/search?page=" << shuf_page << "&page_size=" << out.page_size
              << "&sort=trending";
          append_common_filters(url);
        } else {
          url << api_base << "/tones/trending";
          if (!gear_param.empty()) url << "?gear=" << url_encode(gear_param);
        }
        break;
      case Tone3000BrowseSource::kFavorited:
        url << api_base << "/tones/favorited?page=" << out.page << "&page_size=" << out.page_size;
        append_common_filters(url);
        break;
      case Tone3000BrowseSource::kDownloaded:
        url << api_base << "/tones/downloaded?page=" << out.page << "&page_size=" << out.page_size;
        append_common_filters(url);
        break;
      case Tone3000BrowseSource::kCreated:
        url << api_base << "/tones/created?page=" << out.page << "&page_size=" << out.page_size;
        append_common_filters(url);
        break;
    }
    return url.str();
  };

  const bool client_filter =
      ((source == Tone3000BrowseSource::kTrending && !trending_search) ||
       (!discover_search &&
        (source == Tone3000BrowseSource::kLatest ||
         source == Tone3000BrowseSource::kMostDownloaded ||
         source == Tone3000BrowseSource::kTopFavorited ||
         source == Tone3000BrowseSource::kHiddenGems ||
         source == Tone3000BrowseSource::kShuffle)));

  auto parse_response = [&](const Tone3000HttpResponse& resp, Tone3000BrowsePage& dst) -> bool {
    dst.status_code = resp.status_code;
    dst.error.clear();
    dst.items.clear();
    dst.total_count = 0;
    dst.has_more = false;
    if (!resp.error.empty() || resp.status_code < 200 || resp.status_code >= 300) {
      dst.error = !resp.error.empty()
                      ? resp.error
                      : ("HTTP " + std::to_string(resp.status_code));
      return false;
    }
    const auto j = nlohmann::json::parse(resp.body.begin(), resp.body.end(), nullptr, false);
    if (j.is_discarded()) {
      dst.error = "Invalid JSON response from TONE3000";
      return false;
    }
    const nlohmann::json* arr = nullptr;
    if (j.is_array()) {
      arr = &j;
    } else if (j.is_object()) {
      if (j.contains("data") && j["data"].is_array()) arr = &j["data"];
      else if (j.contains("tones") && j["tones"].is_array()) arr = &j["tones"];
      else if (j.contains("items") && j["items"].is_array()) arr = &j["items"];
      dst.total_count = extract_json_int(j, {"total", "total_count", "count"}, 0);
      dst.has_more = extract_json_bool(j, {"has_more", "has_next"}, false);
      if (j.contains("pagination") && j["pagination"].is_object()) {
        const auto& pg = j["pagination"];
        dst.total_count = extract_json_int(pg, {"total", "total_count"}, dst.total_count);
        dst.has_more = extract_json_bool(pg, {"has_more", "has_next"}, dst.has_more);
      }
    }
    if (!arr) {
      dst.error = "Unexpected TONE3000 catalog response format";
      return false;
    }
    for (const auto& elem : *arr) {
      auto item = parse_tone_item(elem);
      if (item.id.empty() && item.title.empty()) continue;
      if (source == Tone3000BrowseSource::kFavorited) {
        item.is_favorited = true;
      }
      if (has_fmt_filter && ascii_lower(item.format) != fmt_param) continue;
      if (client_filter) {
        if (!tone_matches_gear_filter(item, gear)) continue;
        if (!tone_matches_query(item, query)) continue;
      }
      dst.items.push_back(std::move(item));
    }
    return true;
  };

  const auto resp =
      dispatch_http_request("GET", build_url(query, extra_filters), access_token, {}, {}, {}, cf);
  bool ok = parse_response(resp, out);

  // Resilient fallbacks when Tone3000 /tones/search rejects an optional filter or uses an alias:
  // 1) A2 Lite: some Tone3000 builds index A2 Lite under sizes=nano instead of sizes=lite.
  if (uses_search_endpoint && !cf.load(std::memory_order_acquire) &&
      extra_filters.sizes_csv == "lite" &&
      ((!ok && (out.status_code == 400 || out.status_code == 422)) || (ok && out.items.empty()))) {
    Tone3000SearchFilters fb = extra_filters;
    fb.sizes_csv = "nano";
    const auto r2 = dispatch_http_request("GET", build_url(query, fb), access_token, {}, {}, {}, cf);
    Tone3000BrowsePage alt = out;
    if (parse_response(r2, alt) && !alt.items.empty()) {
      out = std::move(alt);
      ok = true;
    }
  }

  // 2) Make alias fallback: if &makes= returned 400/422 or 0 items, retry moving make into query=.
  if (uses_search_endpoint && !cf.load(std::memory_order_acquire) &&
      !extra_filters.makes_csv.empty() &&
      ((!ok && (out.status_code == 400 || out.status_code == 422)) || (ok && out.items.empty()))) {
    Tone3000SearchFilters fb = extra_filters;
    std::string fb_query = query;
    if (!fb_query.empty()) fb_query.push_back(' ');
    fb_query += fb.makes_csv;
    fb.makes_csv.clear();
    const auto r2 =
        dispatch_http_request("GET", build_url(fb_query, fb), access_token, {}, {}, {}, cf);
    Tone3000BrowsePage alt = out;
    if (parse_response(r2, alt) && !alt.items.empty()) {
      out = std::move(alt);
      ok = true;
    }
  }

  // 3) Generic 400/422 fallback: strip extra search params so browse never fails outright.
  if (uses_search_endpoint && !cf.load(std::memory_order_acquire) && has_extra_filter && !ok &&
      (out.status_code == 400 || out.status_code == 422)) {
    Tone3000SearchFilters empty_ef{};
    std::string fb_query = query;
    if (!extra_filters.makes_csv.empty()) {
      if (!fb_query.empty()) fb_query.push_back(' ');
      fb_query += extra_filters.makes_csv;
    }
    const auto r2 =
        dispatch_http_request("GET", build_url(fb_query, empty_ef), access_token, {}, {}, {}, cf);
    ok = parse_response(r2, out);
  }

  if (!ok) {
    return out;
  }

  if (source == Tone3000BrowseSource::kMostDownloaded && !discover_search) {
    std::sort(out.items.begin(), out.items.end(), [](const auto& a, const auto& b) {
      return a.downloads_count > b.downloads_count;
    });
  } else if (source == Tone3000BrowseSource::kTopFavorited) {
    std::sort(out.items.begin(), out.items.end(), [](const auto& a, const auto& b) {
      return a.favorites_count > b.favorites_count;
    });
  } else if (source == Tone3000BrowseSource::kHiddenGems) {
    auto gem_score = [](const Tone3000ToneItem& t) -> double {
      return static_cast<double>(t.favorites_count + 1) /
             std::sqrt(static_cast<double>(std::max(10, t.downloads_count)));
    };
    std::sort(out.items.begin(), out.items.end(), [&](const auto& a, const auto& b) {
      return gem_score(a) > gem_score(b);
    });
  } else if (source == Tone3000BrowseSource::kShuffle && out.items.size() > 1u) {
    uint32_t seed = 0x9E3779B9u;
    detail::platform_random_bytes(reinterpret_cast<uint8_t*>(&seed), sizeof(seed));
    for (size_t i = out.items.size() - 1u; i > 0u; --i) {
      seed ^= seed << 13;
      seed ^= seed >> 17;
      seed ^= seed << 5;
      const size_t j = static_cast<size_t>(seed % static_cast<uint32_t>(i + 1u));
      std::swap(out.items[i], out.items[j]);
    }
  }

  if (out.total_count == 0) {
    out.total_count = static_cast<int>(out.items.size());
  }
  if (!access_token.empty() && source == Tone3000BrowseSource::kTrending && !trending_search &&
      out.page == 1 && !out.items.empty()) {
    // Allow seamless infinite scroll past curated top 10 into /tones/search
    out.has_more = true;
  }
  if (!out.has_more && !client_filter &&
      (out.total_count > out.page * out.page_size ||
       static_cast<int>(out.items.size()) >= out.page_size)) {
    out.has_more = true;
  }
  return out;
}

std::vector<Tone3000ModelVariant> Tone3000Client::fetch_tone_models(
    const Tone3000Endpoints& endpoints,
    const std::string& access_token,
    const std::string& tone_id,
    std::string* out_error,
    const std::atomic<bool>* cancel_flag) {
  std::vector<Tone3000ModelVariant> result;
  if (tone_id.empty()) return result;

  ensure_net_init();
  std::atomic<bool> local_cancel{false};
  const std::atomic<bool>& cf = cancel_flag ? *cancel_flag : local_cancel;

  const std::string api_base = strip_trailing_slash(
      endpoints.api_base_url.empty() ? default_endpoints().api_base_url : endpoints.api_base_url);

  auto query_once = [&](const std::string& extra) -> bool {
    const std::string url =
        api_base + "/models?tone_id=" + url_encode(tone_id) + "&page_size=50" + extra;
    const auto resp = dispatch_http_request("GET", url, access_token, {}, {}, {}, cf);
    if (!resp.error.empty() || resp.status_code < 200 || resp.status_code >= 300) {
      if (out_error) {
        *out_error = !resp.error.empty()
                         ? resp.error
                         : ("HTTP " + std::to_string(resp.status_code));
      }
      return false;
    }
    const auto j = nlohmann::json::parse(resp.body.begin(), resp.body.end(), nullptr, false);
    const nlohmann::json* arr = nullptr;
    if (j.is_array()) arr = &j;
    else if (j.is_object()) {
      if (j.contains("data") && j["data"].is_array()) arr = &j["data"];
      else if (j.contains("models") && j["models"].is_array()) arr = &j["models"];
    }
    if (!arr) return false;
    for (const auto& elem : *arr) {
      auto mv = parse_model_variant(elem);
      if (!mv.model_url.empty()) {
        mv.model_url = normalize_api_url(mv.model_url, api_base);
        result.push_back(std::move(mv));
      }
    }
    return !result.empty();
  };

  // Prefer architecture=2 (returns NAM A2 + A1 variants); fall back to default if empty.
  if (!query_once("&architecture=2")) {
    query_once({});
  }
  return result;
}

bool Tone3000Client::set_tone_favorite(const Tone3000Endpoints& endpoints,
                                       const std::string& access_token,
                                       const std::string& tone_id,
                                       bool favorite,
                                       std::string* out_error,
                                       const std::atomic<bool>* cancel_flag) {
  if (tone_id.empty() || access_token.empty()) {
    if (out_error) *out_error = "Sign in to favorite tones";
    return false;
  }
  ensure_net_init();
  std::atomic<bool> local_cancel{false};
  const std::atomic<bool>& cf = cancel_flag ? *cancel_flag : local_cancel;

  const std::string api_base = strip_trailing_slash(
      endpoints.api_base_url.empty() ? default_endpoints().api_base_url : endpoints.api_base_url);
  const std::string url = api_base + "/tones/" + url_encode(tone_id) + "/favorite";
  const auto resp = dispatch_http_request(
      favorite ? "PUT" : "DELETE", url, access_token, {}, {}, {}, cf);
  if (!resp.error.empty() || resp.status_code < 200 || resp.status_code >= 300) {
    if (out_error) {
      *out_error = !resp.error.empty()
                       ? resp.error
                       : ("HTTP " + std::to_string(resp.status_code));
    }
    return false;
  }
  return true;
}

bool Tone3000Client::download_model_variant(const Tone3000Endpoints& endpoints,
                                            const std::string& access_token,
                                            const Tone3000ToneItem& tone,
                                            const Tone3000ModelVariant& variant,
                                            const std::filesystem::path& download_dir,
                                            std::filesystem::path& out_saved_path,
                                            std::string* out_error,
                                            const std::function<void(float)>& on_progress,
                                            const std::atomic<bool>* cancel_flag) {
  if (variant.model_url.empty()) {
    if (out_error) *out_error = "Missing model download URL";
    return false;
  }
  ensure_net_init();
  std::atomic<bool> local_cancel{false};
  const std::atomic<bool>& cf = cancel_flag ? *cancel_flag : local_cancel;

  const std::string api_base = strip_trailing_slash(
      endpoints.api_base_url.empty() ? default_endpoints().api_base_url : endpoints.api_base_url);
  const std::string dl_url = normalize_api_url(variant.model_url, api_base);
  const std::string vfmt = ascii_lower(variant.format);
  const std::string tfmt = ascii_lower(tone.format);
  const std::string dl_lo = ascii_lower(dl_url);
  const bool is_ir =
      (dl_lo.find(".wav") != std::string::npos) ||
      (dl_lo.find(".nam") == std::string::npos &&
       (vfmt == "ir" || (vfmt.empty() && tfmt == "ir")));
  const std::string file_ext = is_ir ? ".wav" : ".nam";
  const Tone3000Category cat = is_ir ? Tone3000Category::kIr
                                     : (tone.gear == "pedal" ? Tone3000Category::kPedal
                                                             : Tone3000Category::kAmp);

  std::string base_label = tone.title;
  if (!variant.name.empty() && ascii_lower(variant.name) != ascii_lower(tone.title) &&
      ascii_lower(variant.name) != "default") {
    base_label += " - " + variant.name;
  }
  std::string clean_base = sanitize_filename(base_label, "tone_" + tone.id);
  const std::string lower_base = ascii_lower(clean_base);
  if (lower_base.size() >= file_ext.size() &&
      lower_base.compare(lower_base.size() - file_ext.size(), file_ext.size(), file_ext) == 0) {
    clean_base.resize(clean_base.size() - file_ext.size());
  }

  std::error_code ec;
  std::filesystem::create_directories(download_dir, ec);
  if (ec) {
    if (out_error) *out_error = "Could not create TONE3000 download folder";
    return false;
  }

  std::filesystem::path final_path = download_dir / (clean_base + file_ext);
  auto meta_matches = [&](const std::filesystem::path& p) -> bool {
    std::error_code mec;
    if (!std::filesystem::exists(p, mec) || std::filesystem::file_size(p, mec) <= 32u) {
      return false;
    }
    std::filesystem::path mp = p;
    mp += ".t3kmeta";
    if (!std::filesystem::exists(mp, mec)) {
      // Legacy file without sidecar: treat as matching only if tone.id is empty
      return tone.id.empty();
    }
    std::ifstream mfs(mp, std::ios::binary);
    const auto mj = nlohmann::json::parse(mfs, nullptr, false);
    if (!mj.is_object()) return false;
    const std::string mt = mj.value("tone_id", std::string());
    const std::string mm = mj.value("model_id", mj.value("variant_id", std::string()));
    if (!tone.id.empty() && mt != tone.id) return false;
    if (!variant.id.empty() && !mm.empty() && mm != variant.id) return false;
    return true;
  };
  if (meta_matches(final_path)) {
    out_saved_path = final_path;
    if (on_progress) on_progress(1.0f);
    return true;
  }
  if (std::filesystem::exists(final_path, ec) && !tone.id.empty()) {
    std::string disambig = sanitize_filename(
        tone.id + (variant.id.empty() ? std::string() : ("_" + variant.id)), "id");
    final_path = download_dir / (clean_base + "_" + disambig + file_ext);
    if (meta_matches(final_path)) {
      out_saved_path = final_path;
      if (on_progress) on_progress(1.0f);
      return true;
    }
  }

  const std::string bearer = should_send_bearer(dl_url, api_base) ? access_token : std::string();
  const auto resp = dispatch_http_request(
      "GET", dl_url, bearer, {}, {},
      [&](size_t got, int64_t total) {
        if (on_progress && total > 0) {
          on_progress(std::clamp(static_cast<float>(got) / static_cast<float>(total), 0.0f, 1.0f));
        }
      },
      cf);
  if (cf.load(std::memory_order_acquire)) {
    if (out_error) *out_error = "Canceled";
    return false;
  }
  if (!resp.error.empty() || resp.status_code < 200 || resp.status_code >= 300 ||
      resp.body.empty()) {
    if (out_error) {
      *out_error = !resp.error.empty()
                       ? resp.error
                       : ("Download failed (HTTP " + std::to_string(resp.status_code) + ")");
    }
    return false;
  }

  std::string val_err;
  std::string val_reason;
  if (!validate_and_diagnose_payload(resp.body, file_ext, cat, resp.content_type, val_err, val_reason)) {
    if (out_error) *out_error = val_err;
    return false;
  }

  std::filesystem::path tmp_path = final_path;
  tmp_path += ".tmp";
  {
    std::ofstream ofs(tmp_path, std::ios::binary | std::ios::trunc);
    if (!ofs) {
      if (out_error) *out_error = "Could not write downloaded file";
      return false;
    }
    ofs.write(reinterpret_cast<const char*>(resp.body.data()),
              static_cast<std::streamsize>(resp.body.size()));
    ofs.close();
    if (!ofs) {
      std::filesystem::remove(tmp_path, ec);
      if (out_error) *out_error = "Disk write error saving TONE3000 file";
      return false;
    }
  }
  std::filesystem::rename(tmp_path, final_path, ec);
  if (ec) {
    std::filesystem::remove(tmp_path, ec);
    if (out_error) *out_error = "Could not finalize downloaded TONE3000 file";
    return false;
  }

  {
    std::filesystem::path meta_path = final_path;
    meta_path += ".t3kmeta";
    nlohmann::json sidecar = {
        {"source", "tone3000"},
        {"tone_id", tone.id},
        {"model_id", variant.id},
        {"variant_id", variant.id},
        {"format", variant.format.empty() ? ((file_ext == ".wav") ? "ir" : "nam") : variant.format},
        {"title", tone.title},
        {"variant", variant.name},
        {"creator", tone.creator},
        {"license", tone.license},
        {"category", category_key(cat)},
        {"gear", tone.gear},
        {"thumbnail_url", tone.thumbnail_url},
        {"models_count", std::max(tone.models_count, static_cast<int>(tone.models.size()))},
    };
    std::ofstream mfs(meta_path, std::ios::binary | std::ios::trunc);
    if (mfs) mfs << sidecar.dump(2);
  }

  out_saved_path = final_path;
  if (on_progress) on_progress(1.0f);
  return true;
}

bool Tone3000Client::run_oauth_login(
    const Tone3000Endpoints& endpoints,
    const std::string& client_id,
    const std::filesystem::path& session_file,
    Tone3000AuthSession& out_session,
    std::string* out_error,
    const std::atomic<bool>* cancel_flag,
    bool use_webview,
    const std::function<bool(const std::string&)>& open_browser_override,
    int timeout_sec) {
  out_session = Tone3000AuthSession{};
  const std::string cid = client_id.empty() ? default_client_id() : client_id;
  if (cid.empty()) {
    if (out_error) *out_error = "TONE3000 client key not configured";
    return false;
  }

  Tone3000Endpoints ep = default_endpoints();
  if (!endpoints.authorize_url.empty()) ep.authorize_url = endpoints.authorize_url;
  if (!endpoints.token_url.empty()) ep.token_url = endpoints.token_url;
  if (!endpoints.api_base_url.empty()) ep.api_base_url = endpoints.api_base_url;

  ensure_net_init();
  std::atomic<bool> local_cancel{false};
  const std::atomic<bool>& cf = cancel_flag ? *cancel_flag : local_cancel;

  SocketHandle listen_sock = socket(AF_INET, SOCK_STREAM, 0);
  if (listen_sock == kInvalidSock) {
    if (out_error) *out_error = "Local callback blocked";
    return false;
  }
  int reuse = 1;
  setsockopt(listen_sock, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));

  sockaddr_in sin{};
  sin.sin_family = AF_INET;
  sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  sin.sin_port = 0;
  if (bind(listen_sock, reinterpret_cast<const sockaddr*>(&sin), sizeof(sin)) != 0 ||
      listen(listen_sock, 4) != 0) {
    close_sock(listen_sock);
    if (out_error) *out_error = "Local callback blocked";
    return false;
  }
  socklen_t slen = sizeof(sin);
  if (getsockname(listen_sock, reinterpret_cast<sockaddr*>(&sin), &slen) != 0) {
    close_sock(listen_sock);
    if (out_error) *out_error = "Local callback blocked";
    return false;
  }
  set_nonblocking(listen_sock, true);
  const uint16_t port = ntohs(sin.sin_port);
  const std::string redirect_uri = "http://127.0.0.1:" + std::to_string(port) + "/callback";

  const std::string code_verifier = random_urlsafe_token(48);
  const std::string code_challenge = pkce_code_challenge_s256(code_verifier);
  const std::string state = random_urlsafe_token(24);
  const std::string auth_url =
      build_login_authorize_url(ep.authorize_url, cid, redirect_uri, code_challenge, state);

  std::atomic<bool> modal_closed_by_user{false};
  bool used_webview = false;
  bool launched = false;
  if (open_browser_override) {
    launched = open_browser_override(auth_url);
  } else if (use_webview) {
    used_webview = detail::platform_open_webview_modal(
        auth_url, "Sign in to TONE3000", redirect_uri,
        [&modal_closed_by_user]() { modal_closed_by_user.store(true, std::memory_order_release); });
    launched = used_webview || detail::platform_open_browser(auth_url);
  } else {
    launched = detail::platform_open_browser(auth_url);
  }
  if (!launched) {
    close_sock(listen_sock);
    if (out_error) *out_error = "Could not open browser";
    return false;
  }

  CallbackResult cb{};
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(std::max(1, timeout_sec));
  while (!cf.load(std::memory_order_acquire) &&
         !modal_closed_by_user.load(std::memory_order_acquire) &&
         std::chrono::steady_clock::now() < deadline) {
    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET(listen_sock, &rfds);
    timeval tv{0, 50000};
    const int sel = select(static_cast<int>(listen_sock + 1), &rfds, nullptr, nullptr, &tv);
    if (sel <= 0) continue;

    SocketHandle client_sock = accept(listen_sock, nullptr, nullptr);
    if (client_sock == kInvalidSock) continue;
    set_nonblocking(client_sock, false);
#if defined(_WIN32)
    DWORD rcv_ms = 2000;
    setsockopt(client_sock, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&rcv_ms), sizeof(rcv_ms));
#else
    timeval rtv{2, 0};
    setsockopt(client_sock, SOL_SOCKET, SO_RCVTIMEO, &rtv, sizeof(rtv));
#endif

    char req_buf[4096]{};
    const int nr = static_cast<int>(recv(client_sock, req_buf, sizeof(req_buf) - 1u, 0));
    std::string req_str(nr > 0 ? req_buf : "");
    const size_t line_end = req_str.find("\r\n");
    const std::string req_line =
        (line_end == std::string::npos) ? req_str : req_str.substr(0, line_end);
    const size_t sp1 = req_line.find(' ');
    const size_t sp2 = (sp1 == std::string::npos) ? std::string::npos : req_line.find(' ', sp1 + 1u);
    const std::string target = (sp1 != std::string::npos && sp2 != std::string::npos)
                                   ? req_line.substr(sp1 + 1u, sp2 - sp1 - 1u)
                                   : "/";
    if (target.rfind("/favicon.ico", 0) == 0) {
      const char* not_found = "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
      send(client_sock, not_found, static_cast<int>(std::strlen(not_found)), 0);
      close_sock(client_sock);
      continue;
    }

    const size_t qm = target.find('?');
    if (qm != std::string::npos) {
      parse_query_params(target.substr(qm + 1u), cb);
    }
    cb.received = true;

    std::string reply_html;
    if (cb.canceled || !cb.error.empty() || !cb.error_description.empty()) {
      reply_html = build_callback_html("Sign-in Canceled", "Return to NamStage to retry.");
    } else if (cb.state != state) {
      reply_html = build_callback_html("Security Check Failed", "Return to NamStage and try signing in again.");
    } else {
      reply_html = build_callback_html("Signed in to NamStage", "Your TONE3000 account is connected. You can close this tab.");
    }
    send(client_sock, reply_html.data(), static_cast<int>(reply_html.size()), 0);
    close_sock(client_sock);
    if (used_webview) {
      detail::platform_close_webview_modal();
    } else if (!open_browser_override) {
      detail::platform_bring_app_to_front();
    }
    break;
  }
  close_sock(listen_sock);
  if (used_webview) {
    detail::platform_close_webview_modal();
  }

  if (cf.load(std::memory_order_acquire) || modal_closed_by_user.load(std::memory_order_acquire)) {
    if (out_error) *out_error = "Sign-in canceled";
    return false;
  }
  if (!cb.received) {
    if (out_error) *out_error = "Sign-in timed out";
    return false;
  }
  if (cb.canceled || !cb.error.empty() || !cb.error_description.empty()) {
    if (out_error) *out_error = friendly_t3k_oauth_error(cb.error, cb.error_description);
    return false;
  }
  if (cb.state != state || cb.code.empty()) {
    if (out_error) *out_error = "Security check failed";
    return false;
  }

  std::ostringstream form;
  form << "client_id=" << url_encode(cid)
       << "&grant_type=authorization_code"
       << "&code=" << url_encode(cb.code)
       << "&redirect_uri=" << url_encode(redirect_uri)
       << "&code_verifier=" << url_encode(code_verifier);
  const auto tok_resp = dispatch_http_request(
      "POST", ep.token_url, {}, "application/x-www-form-urlencoded", form.str(), {}, cf);
  if (!tok_resp.error.empty() || tok_resp.status_code < 200 || tok_resp.status_code >= 300) {
    if (out_error) {
      *out_error = !tok_resp.error.empty()
                       ? tok_resp.error
                       : ("Token exchange failed (HTTP " + std::to_string(tok_resp.status_code) + ")");
    }
    return false;
  }
  const auto tok_json = nlohmann::json::parse(tok_resp.body.begin(), tok_resp.body.end(), nullptr, false);
  const std::string access_token =
      (tok_json.is_object() && tok_json.contains("access_token") && tok_json["access_token"].is_string())
          ? tok_json["access_token"].get<std::string>()
          : std::string();
  if (access_token.empty()) {
    if (out_error) *out_error = "Missing access token";
    return false;
  }

  out_session.access_token = access_token;
  if (tok_json.contains("refresh_token") && tok_json["refresh_token"].is_string()) {
    out_session.refresh_token = tok_json["refresh_token"].get<std::string>();
  }
  const int64_t exp_in = extract_json_i64(tok_json, {"expires_in"}, 3600);
  const auto now_s = std::chrono::duration_cast<std::chrono::seconds>(
                         std::chrono::system_clock::now().time_since_epoch())
                         .count();
  out_session.expires_at_unix = static_cast<int64_t>(now_s) + std::max<int64_t>(60, exp_in);

  fetch_user_profile(ep, access_token, out_session, nullptr, &cf);
  if (!session_file.empty()) {
    save_session(session_file, out_session);
  }
  return true;
}

bool Tone3000Client::download_thumbnail_to_cache(const std::string& thumbnail_url,
                                                 const std::string& tone_id,
                                                 const std::filesystem::path& cache_dir,
                                                 std::filesystem::path& out_path,
                                                 const std::atomic<bool>* cancel_flag) {
  if (thumbnail_url.empty() || tone_id.empty()) return false;
  std::error_code ec;
  std::filesystem::create_directories(cache_dir, ec);
  if (ec) return false;

  const std::string url_lo = ascii_lower(thumbnail_url);
  std::string ext = ".jpg";
  if (url_lo.find(".png") != std::string::npos) ext = ".png";
  else if (url_lo.find(".webp") != std::string::npos) ext = ".webp";

  const std::string safe_id = sanitize_filename(tone_id, "thumb");
  const std::filesystem::path png_dst = cache_dir / (safe_id + ".png");
  if (std::filesystem::exists(png_dst, ec) && std::filesystem::file_size(png_dst, ec) > 64u) {
    out_path = png_dst;
    return true;
  }
  const std::filesystem::path dst = cache_dir / (safe_id + ext);
  if (std::filesystem::exists(dst, ec) && std::filesystem::file_size(dst, ec) > 64u) {
    out_path = dst;
    return true;
  }

  ensure_net_init();
  std::atomic<bool> local_cancel{false};
  const std::atomic<bool>& cf = cancel_flag ? *cancel_flag : local_cancel;

  const auto resp = dispatch_http_request("GET", thumbnail_url, {}, {}, {}, {}, cf);
  if (!resp.error.empty() || resp.status_code < 200 || resp.status_code >= 300 ||
      resp.body.size() < 64u) {
    return false;
  }

  const bool is_webp_bytes =
      resp.body.size() >= 12u &&
      std::memcmp(resp.body.data(), "RIFF", 4) == 0 &&
      std::memcmp(resp.body.data() + 8, "WEBP", 4) == 0;
  std::vector<uint8_t> transcoded_png;
  const std::vector<uint8_t>* write_bytes = &resp.body;
  std::filesystem::path final_dst = dst;
  if ((ext == ".webp" || is_webp_bytes) &&
      detail::platform_transcode_image_to_png(resp.body, transcoded_png) &&
      transcoded_png.size() > 64u) {
    write_bytes = &transcoded_png;
    final_dst = png_dst;
  }

  std::filesystem::path tmp = final_dst;
  tmp += ".tmp";
  {
    std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
    if (!ofs) return false;
    ofs.write(reinterpret_cast<const char*>(write_bytes->data()),
              static_cast<std::streamsize>(write_bytes->size()));
    ofs.close();
    if (!ofs) {
      std::filesystem::remove(tmp, ec);
      return false;
    }
  }
  std::filesystem::rename(tmp, final_dst, ec);
  if (ec) {
    std::filesystem::remove(tmp, ec);
    return false;
  }
  out_path = final_dst;
  return true;
}

namespace {

#ifndef RT_AMP_VERSION_STRING
#define RT_AMP_VERSION_STRING "1.0.0"
#endif

constexpr const char* kNamStageHost = "namstage.com";

int64_t release_now_unix_sec() {
  return std::chrono::duration_cast<std::chrono::seconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

struct ParsedSemver {
  std::array<int, 3> nums{0, 0, 0};
  std::string prerelease;
};

ParsedSemver parse_release_semver(const std::string& raw) {
  ParsedSemver out{};
  size_t i = 0;
  while (i < raw.size() && (std::isspace(static_cast<unsigned char>(raw[i])) || raw[i] == 'v' ||
                            raw[i] == 'V')) {
    ++i;
  }
  for (int part = 0; part < 3 && i < raw.size(); ++part) {
    int val = 0;
    bool any = false;
    while (i < raw.size() && std::isdigit(static_cast<unsigned char>(raw[i]))) {
      val = val * 10 + (raw[i] - '0');
      any = true;
      ++i;
    }
    if (any) out.nums[static_cast<size_t>(part)] = val;
    if (i < raw.size() && raw[i] == '.') {
      ++i;
    } else {
      break;
    }
  }
  if (i < raw.size() && raw[i] == '-') {
    ++i;
    size_t end = raw.find('+', i);
    if (end == std::string::npos) end = raw.size();
    while (end > i && std::isspace(static_cast<unsigned char>(raw[end - 1]))) {
      --end;
    }
    out.prerelease = raw.substr(i, end - i);
  }
  return out;
}

bool release_env_truthy(const char* name) {
  if (!name) return false;
  std::string s;
#ifdef _WIN32
  char* buf = nullptr;
  size_t len = 0;
  if (_dupenv_s(&buf, &len, name) != 0 || !buf) return false;
  s.assign(buf);
  std::free(buf);
#else
  const char* v = std::getenv(name);
  if (!v || !*v) return false;
  s.assign(v);
#endif
  if (s.empty()) return false;
  return s != "0" && s != "false" && s != "FALSE";
}

bool is_allowed_release_url(const std::string& url) {
  const std::string prefix = std::string("https://") + kNamStageHost;
  if (url == prefix || url.rfind(prefix + "/", 0) == 0) return true;
  const std::string gh_prefix = "https://github.com/Reapertips/namstage";
  return url == gh_prefix || url.rfind(gh_prefix + "/", 0) == 0;
}

bool parse_release_manifest_json(const nlohmann::json& j,
                                 const std::string& current_ver,
                                 bool simulated,
                                 ReleaseCheckSnapshot& out) {
  if (!j.is_object()) return false;
  const std::string latest = j.value("version", std::string{});
  if (latest.empty()) return false;

  out.current_version = current_ver;
  out.latest_version = latest;
  out.is_simulated = simulated;
  out.release_notes.clear();
  if (j.contains("release_notes") && j["release_notes"].is_array()) {
    for (const auto& item : j["release_notes"]) {
      if (item.is_string()) {
        std::string s = item.get<std::string>();
        if (!s.empty()) out.release_notes.push_back(std::move(s));
        if (out.release_notes.size() >= 6u) break;
      }
    }
  }

  std::string url;
#ifdef __APPLE__
  url = j.value("mac_url", std::string{});
#elif defined(_WIN32)
  url = j.value("win_url", std::string{});
#elif defined(__linux__)
  url = j.value("linux_url", std::string{});
#endif
  if (url.empty()) {
    url = j.value("download_url", std::string{});
  }
  if (!is_allowed_release_url(url)) {
    url = ReleaseChecker::default_release_page_url();
  }
  out.info_url = url;
  out.error_message.clear();
  out.status = ReleaseChecker::is_newer_version(current_ver, latest)
                   ? ReleaseCheckStatus::kUpdateAvailable
                   : ReleaseCheckStatus::kUpToDate;
  return true;
}

nlohmann::json make_simulated_release_manifest(const std::string& current_ver) {
  const auto cur = parse_release_semver(current_ver);
  const std::string sim_ver =
      std::to_string(cur.nums[0]) + "." + std::to_string(cur.nums[1] + 1) + ".0";
  return nlohmann::json{
      {"version", sim_ver},
      {"release_notes",
       {"Real-time DSP CPU meter & per-module breakdown popover",
        "Redesigned FX pedals, Looper drawer & Dual Split routing",
        "Faster preset switching & cross-platform stability fixes"}},
      {"mac_url", ReleaseChecker::default_release_page_url()},
      {"win_url", ReleaseChecker::default_release_page_url()},
  };
}

}  // namespace

ReleaseChecker::ReleaseChecker() {
  state_.current_version = current_version_string();
}

ReleaseChecker::~ReleaseChecker() {
  cancel_and_join();
}

std::string ReleaseChecker::current_version_string() {
  return std::string(RT_AMP_VERSION_STRING);
}

std::string ReleaseChecker::default_manifest_url() {
  return std::string("https://") + kNamStageHost + "/updates/latest.json";
}

std::string ReleaseChecker::default_release_page_url() {
  return std::string("https://") + kNamStageHost + "/download";
}

bool ReleaseChecker::is_newer_version(const std::string& current, const std::string& candidate) {
  const auto cur = parse_release_semver(current);
  const auto cand = parse_release_semver(candidate);
  for (size_t i = 0; i < 3; ++i) {
    if (cand.nums[i] != cur.nums[i]) return cand.nums[i] > cur.nums[i];
  }
  // Stable release (empty prerelease) beats pre-release of the same major.minor.patch
  if (cur.prerelease.empty() && cand.prerelease.empty()) return false;
  if (cur.prerelease.empty() && !cand.prerelease.empty()) return false;
  if (!cur.prerelease.empty() && cand.prerelease.empty()) return true;
  return cand.prerelease > cur.prerelease;
}

void ReleaseChecker::start_auto_check_if_due(
    const std::filesystem::path& user_data_dir,
    bool auto_enabled,
    int64_t last_check_unix,
    std::function<void(int64_t checked_unix, bool should_persist)> on_checked,
    std::function<void()> on_state_changed) {
  std::error_code ec;
  const bool has_sim_file =
      !user_data_dir.empty() && std::filesystem::exists(user_data_dir / "simulate_update.json", ec);
  const bool sim_env = release_env_truthy("NAMSTAGE_SIMULATE_UPDATE");

  if (!has_sim_file && !sim_env) {
    if (!auto_enabled) return;
    const int64_t now = release_now_unix_sec();
    if (last_check_unix > 0 && (now - last_check_unix) < kAutoCheckIntervalSec) {
      return;
    }
  }
  launch_worker(user_data_dir, false, std::move(on_checked), std::move(on_state_changed));
}

void ReleaseChecker::check_now(
    const std::filesystem::path& user_data_dir,
    std::function<void(int64_t checked_unix, bool should_persist)> on_checked,
    std::function<void()> on_state_changed) {
  launch_worker(user_data_dir, true, std::move(on_checked), std::move(on_state_changed));
}

void ReleaseChecker::cancel_and_join() {
  cancel_flag_.store(true, std::memory_order_release);
  if (worker_.joinable()) {
    worker_.join();
  }
  std::lock_guard<std::mutex> lk(mu_);
  worker_running_ = false;
  active_run_manual_ = false;
}

ReleaseCheckSnapshot ReleaseChecker::snapshot() const {
  std::lock_guard<std::mutex> lk(mu_);
  return state_;
}

void ReleaseChecker::launch_worker(
    const std::filesystem::path& user_data_dir,
    bool manual,
    std::function<void(int64_t checked_unix, bool should_persist)> on_checked,
    std::function<void()> on_state_changed) {
  {
    std::lock_guard<std::mutex> lk(mu_);
    if (worker_running_) {
      if (manual) {
        active_run_manual_ = true;
        state_.is_manual = true;
      }
      return;
    }
    worker_running_ = true;
    active_run_manual_ = manual;
    state_.current_version = current_version_string();
    state_.status = ReleaseCheckStatus::kChecking;
    state_.error_message.clear();
    state_.is_manual = manual;
  }
  if (worker_.joinable()) {
    worker_.join();
  }
  cancel_flag_.store(false, std::memory_order_release);
  if (on_state_changed) on_state_changed();

  worker_ = std::thread([this, user_data_dir, on_checked = std::move(on_checked),
                         on_state_changed = std::move(on_state_changed)]() {
    const std::string cur_ver = current_version_string();
    ReleaseCheckSnapshot next{};
    next.current_version = cur_ver;

    std::error_code ec;
    const auto sim_file = user_data_dir / "simulate_update.json";
    if (!user_data_dir.empty() && std::filesystem::exists(sim_file, ec)) {
      std::ifstream ifs(sim_file, std::ios::binary);
      const auto j = nlohmann::json::parse(ifs, nullptr, false);
      if (!parse_release_manifest_json(j, cur_ver, true, next)) {
        parse_release_manifest_json(make_simulated_release_manifest(cur_ver), cur_ver, true, next);
      }
    } else if (release_env_truthy("NAMSTAGE_SIMULATE_UPDATE")) {
      parse_release_manifest_json(make_simulated_release_manifest(cur_ver), cur_ver, true, next);
    } else {
      bool parsed_ok = false;
      std::string last_err;
      const auto resp = detail::platform_https_request(
          "GET", default_manifest_url(), {}, {}, {}, {}, cancel_flag_);
      if (cancel_flag_.load(std::memory_order_acquire)) {
        std::lock_guard<std::mutex> lk(mu_);
        worker_running_ = false;
        active_run_manual_ = false;
        return;
      }
      if (resp.error.empty() && resp.status_code >= 200 && resp.status_code < 300 &&
          !resp.body.empty()) {
        const std::string body_str(reinterpret_cast<const char*>(resp.body.data()),
                                   resp.body.size());
        const auto j = nlohmann::json::parse(body_str, nullptr, false);
        parsed_ok = parse_release_manifest_json(j, cur_ver, false, next);
      } else {
        last_err = resp.error.empty() ? ("HTTP " + std::to_string(resp.status_code)) : resp.error;
      }

      // Fallback to GitHub Releases API (Reapertips/namstage) if namstage.com manifest is unavailable
      if (!parsed_ok && !cancel_flag_.load(std::memory_order_acquire)) {
        const auto gh_resp = detail::platform_https_request(
            "GET", "https://api.github.com/repos/Reapertips/namstage/releases/latest",
            {}, {}, {}, {}, cancel_flag_);
        if (cancel_flag_.load(std::memory_order_acquire)) {
          std::lock_guard<std::mutex> lk(mu_);
          worker_running_ = false;
          active_run_manual_ = false;
          return;
        }
        if (gh_resp.error.empty() && gh_resp.status_code >= 200 && gh_resp.status_code < 300 &&
            !gh_resp.body.empty()) {
          const std::string gh_str(reinterpret_cast<const char*>(gh_resp.body.data()),
                                   gh_resp.body.size());
          const auto gh_j = nlohmann::json::parse(gh_str, nullptr, false);
          if (gh_j.is_object()) {
            std::string tag = gh_j.value("tag_name", std::string{});
            if (!tag.empty() && (tag[0] == 'v' || tag[0] == 'V')) tag.erase(0, 1);
            if (!tag.empty()) {
              nlohmann::json synth = {{"version", tag}};
              const std::string html_url = gh_j.value(
                  "html_url", std::string("https://github.com/Reapertips/namstage/releases/latest"));
              synth["mac_url"] = html_url;
              synth["win_url"] = html_url;
              nlohmann::json notes = nlohmann::json::array();
              const std::string body = gh_j.value("body", std::string{});
              std::istringstream iss(body);
              std::string line;
              while (std::getline(iss, line) && notes.size() < 6u) {
                while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
                size_t p = 0;
                while (p < line.size() && line[p] == ' ') ++p;
                // Stop before trailing sections like "### Checksums (SHA-256)" once we have notes
                if (p < line.size() && line[p] == '#') {
                  if (!notes.empty()) break;
                  continue;
                }
                if (p + 2 < line.size() && (line[p] == '-' || line[p] == '*') && line[p + 1] == ' ') {
                  std::string clean = line.substr(p + 2);
                  // Strip basic markdown bold markers "**" and inline backticks "`"
                  size_t pos = 0;
                  while ((pos = clean.find("**", pos)) != std::string::npos) clean.erase(pos, 2);
                  clean.erase(std::remove(clean.begin(), clean.end(), '`'), clean.end());
                  if (!clean.empty()) notes.push_back(clean);
                }
              }
              if (!notes.empty()) synth["release_notes"] = std::move(notes);
              parsed_ok = parse_release_manifest_json(synth, cur_ver, false, next);
            }
          }
        } else if (last_err.empty()) {
          last_err = gh_resp.error.empty()
                         ? ("HTTP " + std::to_string(gh_resp.status_code))
                         : gh_resp.error;
        }
      }

      if (!parsed_ok) {
        next.status = ReleaseCheckStatus::kError;
        next.error_message = last_err.empty() ? "Invalid release manifest" : last_err;
      }
    }

    const bool should_persist =
        !next.is_simulated &&
        (next.status == ReleaseCheckStatus::kUpToDate ||
         next.status == ReleaseCheckStatus::kUpdateAvailable);
    const bool canceled = cancel_flag_.load(std::memory_order_acquire);
    {
      std::lock_guard<std::mutex> lk(mu_);
      if (!canceled) {
        next.is_manual = active_run_manual_;
        state_ = std::move(next);
      }
      worker_running_ = false;
      active_run_manual_ = false;
    }
    if (!canceled) {
      if (on_checked) {
        on_checked(release_now_unix_sec(), should_persist);
      }
      if (on_state_changed) {
        on_state_changed();
      }
    }
  });
}

}  // namespace rt_amp::assets
