#include <Eigen/Dense>
#include <FFTConvolver.h>
#include <NAM/activations.h>
#include <NAM/version.h>
#include <blend2d/blend2d.h>
#include <nlohmann/json.hpp>
#include <pugl/pugl.h>

#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>

namespace {

bool verify_eigen() {
  const Eigen::Vector4f a(1.0f, 2.0f, 3.0f, 4.0f);
  const Eigen::Vector4f b(2.0f, -1.0f, 0.5f, 3.0f);
  const float dot = a.dot(b);  // 2 - 2 + 1.5 + 12 = 13.5
  return std::abs(dot - 13.5f) < 1e-6f;
}

bool verify_nam_core() {
  static_assert(NEURAL_AMP_MODELER_DSP_VERSION_MAJOR == 0);
  auto act = nam::activations::Activation::get_activation(std::string("ReLU"));
  if (!act) {
    return false;
  }
  std::array<float, 4> buf = {-1.0f, 0.0f, 0.5f, 2.0f};
  act->apply(buf.data(), static_cast<long>(buf.size()));
  return std::abs(buf[0] - 0.0f) < 1e-6f && std::abs(buf[3] - 2.0f) < 1e-6f;
}

bool verify_fft_convolver() {
  constexpr size_t kBlock = 64;
  constexpr size_t kIrLen = 128;
  std::array<float, kIrLen> ir{};
  ir[0] = 1.0f;

  fftconvolver::FFTConvolver conv;
  if (!conv.init(kBlock, ir.data(), ir.size())) {
    return false;
  }

  std::array<float, kBlock> in{};
  std::array<float, kBlock> out{};
  for (size_t i = 0; i < kBlock; ++i) {
    in[i] = std::sin(0.15f * static_cast<float>(i));
  }
  conv.process(in.data(), out.data(), kBlock);
  for (size_t i = 0; i < kBlock; ++i) {
    if (std::abs(out[i] - in[i]) > 1e-5f) {
      return false;
    }
  }
  return true;
}

bool verify_blend2d() {
  BLImage img(64, 64, BL_FORMAT_PRGB32);
  {
    BLContext ctx(img);
    ctx.set_fill_style(BLRgba32(0xFF262624u));
    ctx.fill_all();
    ctx.set_fill_style(BLRgba32(0xFF3C6BE5u));
    ctx.fill_rect(16, 16, 32, 32);
    ctx.end();
  }

  BLImageData data{};
  if (img.get_data(&data) != BL_SUCCESS || !data.pixel_data) {
    return false;
  }

  const auto* base = static_cast<const uint8_t*>(data.pixel_data);
  const auto read_px = [&](int x, int y) -> uint32_t {
    const auto* row = reinterpret_cast<const uint32_t*>(base + static_cast<intptr_t>(y) * data.stride);
    return row[x];
  };

  const uint32_t bg = read_px(4, 4);
  const uint32_t fg = read_px(32, 32);
  return bg == 0xFF262624u && fg == 0xFF3C6BE5u;
}

bool verify_pugl_linkage() {
  // Verify static linkage of pugl symbols + platform frameworks without opening a window.
  auto* fn = &puglNewWorld;
  return fn != nullptr;
}

}  // namespace

int main() {
  if (!verify_eigen()) {
    std::fprintf(stderr, "FAIL: eigen\n");
    return 1;
  }
  if (!verify_nam_core()) {
    std::fprintf(stderr, "FAIL: nam_core\n");
    return 1;
  }
  if (!verify_fft_convolver()) {
    std::fprintf(stderr, "FAIL: fftconvolver\n");
    return 1;
  }
  if (!verify_blend2d()) {
    std::fprintf(stderr, "FAIL: blend2d\n");
    return 1;
  }
  if (!verify_pugl_linkage()) {
    std::fprintf(stderr, "FAIL: pugl\n");
    return 1;
  }

  nlohmann::json summary = {
      {"eigen", "ok"},
      {"nam_core_version",
       std::to_string(NEURAL_AMP_MODELER_DSP_VERSION_MAJOR) + "." +
           std::to_string(NEURAL_AMP_MODELER_DSP_VERSION_MINOR) + "." +
           std::to_string(NEURAL_AMP_MODELER_DSP_VERSION_PATCH)},
      {"fftconvolver", "ok"},
      {"blend2d", "ok"},
      {"pugl", "ok"},
  };
  std::printf("dep_smoke PASS: %s\n", summary.dump().c_str());
  return 0;
}
