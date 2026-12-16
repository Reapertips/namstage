#pragma once

#include "assets/UserAssetLibrary.h"

#include <clap/clap.h>
#include <clap/ext/state.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>

namespace rt_amp::standalone {

inline std::filesystem::path standalone_session_path() {
  return assets::UserAssetLibrary::default_assets_root() / "standalone_session.json";
}

inline bool save_standalone_session(const clap_plugin_t* plugin) {
  if (!plugin || !plugin->get_extension) return false;
  const auto* state_ext =
      static_cast<const clap_plugin_state_t*>(plugin->get_extension(plugin, CLAP_EXT_STATE));
  if (!state_ext || !state_ext->save) return false;

  std::string buffer;
  buffer.reserve(16384);
  clap_ostream_t ostream{};
  ostream.ctx = &buffer;
  ostream.write = [](const clap_ostream_t* s, const void* data, uint64_t size) -> int64_t {
    auto* out = static_cast<std::string*>(s->ctx);
    if (!out || (!data && size > 0)) return -1;
    out->append(static_cast<const char*>(data), static_cast<size_t>(size));
    return static_cast<int64_t>(size);
  };

  if (!state_ext->save(plugin, &ostream) || buffer.empty()) {
    return false;
  }

  std::error_code ec;
  const auto p = standalone_session_path();
  std::filesystem::create_directories(p.parent_path(), ec);
  auto tmp = p;
  tmp += ".tmp";
  {
    std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
    if (!ofs) return false;
    ofs.write(buffer.data(), static_cast<std::streamsize>(buffer.size()));
    if (!ofs.good()) return false;
  }
  std::filesystem::rename(tmp, p, ec);
  if (ec) {
    // Fallback for Windows if destination already exists
    std::error_code ec2;
    std::filesystem::remove(p, ec2);
    ec.clear();
    std::filesystem::rename(tmp, p, ec);
    if (ec) {
      std::filesystem::remove(tmp, ec2);
      return false;
    }
  }
  return true;
}

inline bool load_standalone_session(const clap_plugin_t* plugin) {
  if (!plugin || !plugin->get_extension) return false;
  const auto* state_ext =
      static_cast<const clap_plugin_state_t*>(plugin->get_extension(plugin, CLAP_EXT_STATE));
  if (!state_ext || !state_ext->load) return false;

  std::error_code ec;
  const auto p = standalone_session_path();
  if (!std::filesystem::exists(p, ec)) return false;

  std::ifstream ifs(p, std::ios::binary);
  if (!ifs) return false;
  std::string buffer((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
  if (buffer.empty()) return false;

  struct ReadCtx {
    const std::string* data = nullptr;
    size_t offset = 0;
  };
  ReadCtx rctx{&buffer, 0};

  clap_istream_t istream{};
  istream.ctx = &rctx;
  istream.read = [](const clap_istream_t* s, void* dst, uint64_t size) -> int64_t {
    auto* ctx = static_cast<ReadCtx*>(s->ctx);
    if (!ctx || !ctx->data || (!dst && size > 0)) return -1;
    if (ctx->offset >= ctx->data->size()) return 0;
    const size_t avail = ctx->data->size() - ctx->offset;
    const size_t n = std::min<size_t>(avail, static_cast<size_t>(size));
    std::memcpy(dst, ctx->data->data() + ctx->offset, n);
    ctx->offset += n;
    return static_cast<int64_t>(n);
  };

  return state_ext->load(plugin, &istream);
}

}  // namespace rt_amp::standalone
