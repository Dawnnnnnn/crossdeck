#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "sdr_color.h"

namespace {

struct Vec3 {
  double r = 0.0;
  double g = 0.0;
  double b = 0.0;
};

bool Expect(bool condition, const char* message) {
  if (condition) return true;
  std::cerr << "FAIL: " << message << '\n';
  return false;
}

std::filesystem::path FindRepoRoot() {
  std::filesystem::path current = std::filesystem::current_path();
  while (!current.empty()) {
    if (std::filesystem::exists(current / "xmake.lua") &&
        std::filesystem::exists(
            current /
            "apps/desktop/src/platform/windows/screen_capturer/dxgi_nv12_frames.cpp")) {
      return current;
    }
    current = current.parent_path();
  }
  return {};
}

std::string ReadFile(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) return {};
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

// Mirrors HLSL kBgraToNv12 / kWgcBgraToNv12Shader Luma() and Chroma().
double HlslLumaNorm(Vec3 rgb) {
  return (rgb.r * 65.481 + rgb.g * 128.553 + rgb.b * 24.966 + 16.0) / 255.0;
}

std::array<double, 2> HlslChromaNorm(Vec3 rgb) {
  const double u = rgb.r * -37.797 + rgb.g * -74.203 + rgb.b * 112.0;
  const double v = rgb.r * 112.0 + rgb.g * -93.786 + rgb.b * -18.214;
  return {(u + 128.0) / 255.0, (v + 128.0) / 255.0};
}

// Mirrors HLSL LumaBt709Full / ChromaBt709Full / AyuvBt709Full.
double HlslBt709FullLumaNorm(Vec3 rgb) {
  return rgb.r * 0.2126 + rgb.g * 0.7152 + rgb.b * 0.0722;
}

std::array<double, 2> HlslBt709FullChromaNorm(Vec3 rgb) {
  const double u =
      rgb.r * -0.114572106 + rgb.g * -0.385427894 + rgb.b * 0.5 + 128.0 / 255.0;
  const double v =
      rgb.r * 0.5 + rgb.g * -0.454152908 + rgb.b * -0.045847092 + 128.0 / 255.0;
  return {u, v};
}

uint8_t QuantizeUnorm8(double value) {
  const double clamped = std::clamp(value, 0.0, 1.0);
  return static_cast<uint8_t>(std::lround(clamped * 255.0));
}

// Mirrors Metal nv12_fragment and OpenGL fragment shader BT.601 / BT.709 decode.
Vec3 RendererDecodeNv12(uint8_t y_code, uint8_t u_code, uint8_t v_code,
                        bool full_range, bool bt709) {
  double y = static_cast<double>(y_code) / 255.0;
  double u = static_cast<double>(u_code) / 255.0 - 128.0 / 255.0;
  double v = static_cast<double>(v_code) / 255.0 - 128.0 / 255.0;
  if (!full_range) {
    y = (y - 16.0 / 255.0) * (255.0 / 219.0);
    u *= 255.0 / 224.0;
    v *= 255.0 / 224.0;
  }
  const double r = bt709 ? (y + 1.5748 * v) : (y + 1.402 * v);
  const double g = bt709 ? (y - 0.187324 * u - 0.468124 * v)
                         : (y - 0.344136 * u - 0.714136 * v);
  const double b = bt709 ? (y + 1.8556 * u) : (y + 1.772 * u);
  return {std::clamp(r, 0.0, 1.0), std::clamp(g, 0.0, 1.0),
          std::clamp(b, 0.0, 1.0)};
}

bool TestBt601MatrixAndRoundtrip() {
  bool ok = true;

  // 1. Float-domain inverse matrix exactness (without 8-bit quantization).
  double max_float_error = 0.0;
  for (int r = 0; r <= 255; r += 15) {
    for (int g = 0; g <= 255; g += 15) {
      for (int b = 0; b <= 255; b += 15) {
        const Vec3 src{r / 255.0, g / 255.0, b / 255.0};
        const double y_norm = HlslLumaNorm(src);
        const auto uv_norm = HlslChromaNorm(src);

        const double y = (y_norm - 16.0 / 255.0) * (255.0 / 219.0);
        const double u = (uv_norm[0] - 128.0 / 255.0) * (255.0 / 224.0);
        const double v = (uv_norm[1] - 128.0 / 255.0) * (255.0 / 224.0);
        const Vec3 dst{y + 1.402 * v, y - 0.344136 * u - 0.714136 * v,
                       y + 1.772 * u};
        max_float_error =
            std::max({max_float_error, std::abs(dst.r - src.r),
                      std::abs(dst.g - src.g), std::abs(dst.b - src.b)});
      }
    }
  }
  ok &= Expect(max_float_error < 1e-4,
               "BT.601 float encode->decode roundtrip error must be < 1e-4");

  // 2. Neutral gray ramp must remain strictly achromatic (U == 128, V == 128).
  for (int gray = 0; gray <= 255; ++gray) {
    const Vec3 src{gray / 255.0, gray / 255.0, gray / 255.0};
    const uint8_t y_code = QuantizeUnorm8(HlslLumaNorm(src));
    const auto uv_norm = HlslChromaNorm(src);
    const uint8_t u_code = QuantizeUnorm8(uv_norm[0]);
    const uint8_t v_code = QuantizeUnorm8(uv_norm[1]);
    ok &= Expect(u_code == 128 && v_code == 128,
                 "Neutral gray must encode to exact neutral chroma (128, 128)");
    ok &= Expect(y_code >= 16 && y_code <= 235,
                 "Studio-range luma must stay within [16, 235]");
    const Vec3 dst = RendererDecodeNv12(y_code, u_code, v_code, false, false);
    const double err = std::max({std::abs(dst.r - src.r),
                                 std::abs(dst.g - src.g),
                                 std::abs(dst.b - src.b)});
    ok &= Expect(err < 1.0 / 255.0,
                 "Quantized gray roundtrip error must be < 1/255");
  }

  // 3. Full RGB cube quantized 8-bit UNORM roundtrip: check closed-loop error.
  double max_quant_error_rgb = 0.0;
  double sum_quant_error_rgb = 0.0;
  size_t sample_count = 0;
  for (int r = 0; r <= 255; r += 5) {
    for (int g = 0; g <= 255; g += 5) {
      for (int b = 0; b <= 255; b += 5) {
        const Vec3 src{r / 255.0, g / 255.0, b / 255.0};
        const uint8_t y = QuantizeUnorm8(HlslLumaNorm(src));
        const auto uv = HlslChromaNorm(src);
        const uint8_t u = QuantizeUnorm8(uv[0]);
        const uint8_t v = QuantizeUnorm8(uv[1]);
        const Vec3 dst = RendererDecodeNv12(y, u, v, false, false);
        const double err = std::max({std::abs(dst.r - src.r),
                                     std::abs(dst.g - src.g),
                                     std::abs(dst.b - src.b)});
        max_quant_error_rgb = std::max(max_quant_error_rgb, err);
        sum_quant_error_rgb += err;
        ++sample_count;
      }
    }
  }
  const double mean_quant_error_rgb =
      sum_quant_error_rgb / static_cast<double>(sample_count);
  // 8-bit studio Y (219 steps) + UV (224 steps) theoretical quantization bound
  // is ~0.5*(255/219 + 1.772*255/224)/255 ~= 1.6/255 in worst-case corners,
  // while mean error is well under 1/255 (~0.55/255).
  ok &= Expect(mean_quant_error_rgb < 1.0 / 255.0,
               "Mean 8-bit studio BT.601 roundtrip error must be < 1/255");
  ok &= Expect(max_quant_error_rgb < 2.0 / 255.0,
               "Worst-case 8-bit studio BT.601 roundtrip error must be < 2/255");

  // 4. Verify the severe color shift when BT.601 stream is misclassified as
  //    BT.709 by a decoder lacking VUI metadata (e.g., VideoToolbox at >=1080p).
  const Vec3 pure_green{0.0, 1.0, 0.0};
  const uint8_t g_y = QuantizeUnorm8(HlslLumaNorm(pure_green));
  const auto g_uv = HlslChromaNorm(pure_green);
  const uint8_t g_u = QuantizeUnorm8(g_uv[0]);
  const uint8_t g_v = QuantizeUnorm8(g_uv[1]);
  const Vec3 correct_green = RendererDecodeNv12(g_y, g_u, g_v, false, false);
  const Vec3 wrong_709_green = RendererDecodeNv12(g_y, g_u, g_v, false, true);
  const double correct_err =
      std::max({std::abs(correct_green.r - pure_green.r),
                std::abs(correct_green.g - pure_green.g),
                std::abs(correct_green.b - pure_green.b)});
  const double wrong_err =
      std::max({std::abs(wrong_709_green.r - pure_green.r),
                std::abs(wrong_709_green.g - pure_green.g),
                std::abs(wrong_709_green.b - pure_green.b)});
  ok &= Expect(correct_err < 1.5 / 255.0,
               "Correctly tagged BT.601 pure green must stay accurate");
  ok &= Expect(wrong_err > 20.0 / 255.0,
               "Misclassifying BT.601 as BT.709 causes large (>20/255) shift");

  std::cout << std::fixed << std::setprecision(6)
            << "BT.601 matrix check: max_float_err=" << max_float_error
            << ", mean_8bit_err=" << mean_quant_error_rgb * 255.0 << "/255"
            << ", max_8bit_err=" << max_quant_error_rgb * 255.0 << "/255"
            << ", bt709_mismatch_green_err=" << wrong_err * 255.0 << "/255\n";
  return ok;
}

bool TestBt709FullRangeMatrixAndRoundtrip() {
  bool ok = true;

  // 1. Float-domain inverse matrix exactness for BT.709 Full Range.
  double max_float_error = 0.0;
  for (int r = 0; r <= 255; r += 15) {
    for (int g = 0; g <= 255; g += 15) {
      for (int b = 0; b <= 255; b += 15) {
        const Vec3 src{r / 255.0, g / 255.0, b / 255.0};
        const double y = HlslBt709FullLumaNorm(src);
        const auto uv = HlslBt709FullChromaNorm(src);
        const double u = uv[0] - 128.0 / 255.0;
        const double v = uv[1] - 128.0 / 255.0;
        const Vec3 dst{y + 1.5748 * v, y - 0.187324 * u - 0.468124 * v,
                       y + 1.8556 * u};
        max_float_error =
            std::max({max_float_error, std::abs(dst.r - src.r),
                      std::abs(dst.g - src.g), std::abs(dst.b - src.b)});
      }
    }
  }
  ok &= Expect(max_float_error < 1e-4,
               "BT.709 full-range float encode->decode roundtrip error must be < 1e-4");

  // 2. Neutral gray ramp spans full [0, 255] luma with exact neutral chroma (128, 128).
  for (int gray = 0; gray <= 255; ++gray) {
    const Vec3 src{gray / 255.0, gray / 255.0, gray / 255.0};
    const uint8_t y_code = QuantizeUnorm8(HlslBt709FullLumaNorm(src));
    const auto uv = HlslBt709FullChromaNorm(src);
    const uint8_t u_code = QuantizeUnorm8(uv[0]);
    const uint8_t v_code = QuantizeUnorm8(uv[1]);
    ok &= Expect(y_code == gray && u_code == 128 && v_code == 128,
                 "BT.709 full-range neutral gray must preserve exact 0-255 luma and neutral UV");
    const Vec3 dst = RendererDecodeNv12(y_code, u_code, v_code, true, true);
    const double err = std::max({std::abs(dst.r - src.r),
                                 std::abs(dst.g - src.g),
                                 std::abs(dst.b - src.b)});
    ok &= Expect(err < 1e-6,
                 "BT.709 full-range neutral gray roundtrip must be exact");
  }

  // 3. Full RGB cube quantized 8-bit UNORM closed-loop roundtrip.
  double max_quant_error_rgb = 0.0;
  double sum_quant_error_rgb = 0.0;
  size_t sample_count = 0;
  for (int r = 0; r <= 255; r += 5) {
    for (int g = 0; g <= 255; g += 5) {
      for (int b = 0; b <= 255; b += 5) {
        const Vec3 src{r / 255.0, g / 255.0, b / 255.0};
        const uint8_t y = QuantizeUnorm8(HlslBt709FullLumaNorm(src));
        const auto uv = HlslBt709FullChromaNorm(src);
        const uint8_t u = QuantizeUnorm8(uv[0]);
        const uint8_t v = QuantizeUnorm8(uv[1]);
        const Vec3 dst = RendererDecodeNv12(y, u, v, true, true);
        const double err = std::max({std::abs(dst.r - src.r),
                                     std::abs(dst.g - src.g),
                                     std::abs(dst.b - src.b)});
        max_quant_error_rgb = std::max(max_quant_error_rgb, err);
        sum_quant_error_rgb += err;
        ++sample_count;
      }
    }
  }
  const double mean_quant_error_rgb =
      sum_quant_error_rgb / static_cast<double>(sample_count);
  ok &= Expect(mean_quant_error_rgb < 1.0 / 255.0,
               "Mean 8-bit full-range BT.709 roundtrip error must be < 1/255");
  ok &= Expect(max_quant_error_rgb < 2.0 / 255.0,
               "Worst-case 8-bit full-range BT.709 roundtrip error must be < 2/255");

  std::cout << std::fixed << std::setprecision(6)
            << "BT.709 full-range matrix check: max_float_err=" << max_float_error
            << ", mean_8bit_err=" << mean_quant_error_rgb * 255.0 << "/255"
            << ", max_8bit_err=" << max_quant_error_rgb * 255.0 << "/255\n";
  return ok;
}

bool TestClearTypeSubpixel2x2AveragingVsPointSample() {
  bool ok = true;

  // Classic Windows RGB ClearType white vertical stem on dark background:
  // Within a 2x2 block, the left pixel carries blue/cyan subpixel fringe and
  // the right pixel carries complementary red/orange subpixel fringe so their
  // visual average is neutral white/gray (128, 128, 128).
  const std::array<Vec3, 4> block = {
      Vec3{20.0 / 255.0, 128.0 / 255.0, 236.0 / 255.0},  // top-left (cyan)
      Vec3{236.0 / 255.0, 128.0 / 255.0, 20.0 / 255.0},  // top-right (orange)
      Vec3{20.0 / 255.0, 128.0 / 255.0, 236.0 / 255.0},  // bottom-left (cyan)
      Vec3{236.0 / 255.0, 128.0 / 255.0, 20.0 / 255.0},  // bottom-right (orange)
  };

  // Path A (legacy AMD/NVIDIA ID3D11VideoProcessor defect): point-samples only
  // the left column (p(0,0)) for chroma.
  const auto point_uv = HlslChromaNorm(block[0]);
  const uint8_t point_u = QuantizeUnorm8(point_uv[0]);
  const uint8_t point_v = QuantizeUnorm8(point_uv[1]);

  // Path B (unified 2x2 centered average shader on all GPUs).
  const Vec3 avg{
      (block[0].r + block[1].r + block[2].r + block[3].r) * 0.25,
      (block[0].g + block[1].g + block[2].g + block[3].g) * 0.25,
      (block[0].b + block[1].b + block[2].b + block[3].b) * 0.25,
  };
  const auto avg_uv = HlslChromaNorm(avg);
  const uint8_t avg_u = QuantizeUnorm8(avg_uv[0]);
  const uint8_t avg_v = QuantizeUnorm8(avg_uv[1]);

  // Reconstruct the 4 pixels for both methods and measure residual chroma
  // cast |R - B| on the white glyph stroke.
  double max_point_chroma_fringe = 0.0;
  double max_avg_chroma_fringe = 0.0;
  for (const Vec3& px : block) {
    const uint8_t y = QuantizeUnorm8(HlslLumaNorm(px));
    const Vec3 decoded_point =
        RendererDecodeNv12(y, point_u, point_v, false, false);
    const Vec3 decoded_avg = RendererDecodeNv12(y, avg_u, avg_v, false, false);
    max_point_chroma_fringe =
        std::max(max_point_chroma_fringe,
                 std::abs(decoded_point.r - decoded_point.b));
    max_avg_chroma_fringe =
        std::max(max_avg_chroma_fringe, std::abs(decoded_avg.r - decoded_avg.b));
  }

  ok &= Expect(max_point_chroma_fringe > 0.70,
               "Left-column point sampling must exhibit severe ClearType fringe");
  ok &= Expect(avg_u == 128 && avg_v == 128 && max_avg_chroma_fringe < 1e-6,
               "2x2 centered averaging must eliminate ClearType chroma fringe");

  // Also test asymmetric dark-background ClearType glyph edge:
  // cyan edge (40, 142, 244) / orange edge (244, 142, 40) average to (142, 142, 142).
  const Vec3 left_edge{40.0 / 255.0, 142.0 / 255.0, 244.0 / 255.0};
  const Vec3 right_edge{244.0 / 255.0, 142.0 / 255.0, 40.0 / 255.0};
  const Vec3 mirrored_avg{(left_edge.r + right_edge.r) * 0.5,
                          (left_edge.g + right_edge.g) * 0.5,
                          (left_edge.b + right_edge.b) * 0.5};
  const auto mirrored_uv = HlslChromaNorm(mirrored_avg);
  ok &= Expect(QuantizeUnorm8(mirrored_uv[0]) == 128 &&
                   QuantizeUnorm8(mirrored_uv[1]) == 128,
               "Complementary ClearType subpixel pair must average to neutral UV");

  std::cout << std::fixed << std::setprecision(4)
            << "ClearType 2x2 check: point_sample_fringe="
            << max_point_chroma_fringe * 255.0 << "/255, centered_2x2_fringe="
            << max_avg_chroma_fringe * 255.0 << "/255\n";
  return ok;
}

bool TestSdrColorNormalizationConsistency() {
  bool ok = true;
  // Build a 2x2 BT.709 limited-range NV12 green block and verify
  // minirtc::SdrColor::Normalize converts it into BT.601 limited-range that
  // decodes back to pure green via the BT.601 renderer shader.
  const Vec3 src{0.15, 0.85, 0.25};
  // BT.709 limited-range encode:
  const double y709 = 16.0 + 219.0 * (0.2126 * src.r + 0.7152 * src.g + 0.0722 * src.b);
  const double cb709 =
      128.0 + 112.0 * (src.b - (0.2126 * src.r + 0.7152 * src.g + 0.0722 * src.b)) / 0.9278;
  const double cr709 =
      128.0 + 112.0 * (src.r - (0.2126 * src.r + 0.7152 * src.g + 0.0722 * src.b)) / 0.7874;
  std::array<uint8_t, 6> nv12{
      static_cast<uint8_t>(std::lround(y709)),
      static_cast<uint8_t>(std::lround(y709)),
      static_cast<uint8_t>(std::lround(y709)),
      static_cast<uint8_t>(std::lround(y709)),
      static_cast<uint8_t>(std::lround(cb709)),
      static_cast<uint8_t>(std::lround(cr709)),
  };
  minirtc::SdrColor{false, true}.Normalize(nv12.data(), 2, 2);
  const Vec3 decoded = RendererDecodeNv12(nv12[0], nv12[4], nv12[5], false, false);
  const double err = std::max({std::abs(decoded.r - src.r),
                               std::abs(decoded.g - src.g),
                               std::abs(decoded.b - src.b)});
  ok &= Expect(err < 2.5 / 255.0,
               "SdrColor::Normalize BT.709->BT.601 must match BT.601 renderer");
  return ok;
}

bool TestSourceContracts() {
  bool ok = true;
  const auto root = FindRepoRoot();
  if (!Expect(!root.empty(), "must locate repository root")) return false;

  const std::string dxgi = ReadFile(
      root / "apps/desktop/src/platform/windows/screen_capturer/dxgi_nv12_frames.cpp");
  const std::string wgc = ReadFile(
      root / "apps/desktop/src/platform/windows/screen_capturer/wgc_nv12_frames.h");
  const std::string metal = ReadFile(
      root / "apps/desktop/src/platform/macos/gui/metal_video_renderer.mm");
  const std::string opengl = ReadFile(
      root / "apps/desktop/src/platform/common/gui/opengl_video_renderer.cpp");
  const std::string amf = ReadFile(
      root / "deps/submodules/minirtc/src/media/video/encode/amf/amf_video_encoder.cpp");
  const std::string wmf = ReadFile(
      root / "deps/submodules/minirtc/src/media/video/encode/wmf/wmf_video_encoder.cpp");
  const std::string nvenc = ReadFile(
      root / "deps/submodules/minirtc/src/media/video/encode/nvcodec/nvidia_video_encoder.cpp");

  // 1. DXGI & WGC must no longer restrict BGRA->NV12 2x2 shader to Intel only.
  ok &= Expect(dxgi.find("const bool intel") == std::string::npos,
               "dxgi_nv12_frames.cpp must not gate shader on Intel vendor");
  ok &= Expect(dxgi.find("desc.Width == width && desc.Height == height") !=
                   std::string::npos &&
                   dxgi.find("if (InitBgraShaders()) return true;") !=
                       std::string::npos &&
                   dxgi.find("vertex_shader_.Reset();") != std::string::npos,
               "dxgi_nv12_frames.cpp must prefer 2x2 shader on 1:1 BGRA with clean Reset fallback");

  ok &= Expect(wgc.find("const bool intel") == std::string::npos,
               "wgc_nv12_frames.h must not gate shader on Intel vendor");
  ok &= Expect(wgc.find("(desc.Width & ~1u) == width && (desc.Height & ~1u) == height") !=
                   std::string::npos &&
                   wgc.find("bgra_view_.Reset();") != std::string::npos &&
                   wgc.find("source_.Reset();") != std::string::npos &&
                   wgc.find("D3D11_BIND_RENDER_TARGET") != std::string::npos,
               "wgc_nv12_frames.h must prefer 2x2 shader (incl. odd window crop) with clean fallback");

  // 2. Shader BT.601 coefficients match between DXGI, WGC, Metal, and OpenGL.
  for (const auto& [name, src] :
       std::array<std::pair<const char*, const std::string*>, 2>{
           {{"dxgi", &dxgi}, {"wgc", &wgc}}}) {
    (void)name;
    ok &= Expect(src->find("float3(65.481, 128.553, 24.966)") != std::string::npos &&
                     src->find("float3(-37.797, -74.203, 112.0)") != std::string::npos &&
                     src->find("float3(112.0, -93.786, -18.214)") != std::string::npos,
                 "BGRA->NV12 HLSL shader must use exact limited-range BT.601 coefficients");
  }
  ok &= Expect(metal.find("1.402 * uv.y") != std::string::npos &&
                   metal.find(".344136 * uv.x - .714136 * uv.y") != std::string::npos &&
                   metal.find("1.772 * uv.x") != std::string::npos,
               "metal_video_renderer.mm must use matching BT.601 inverse matrix");
  ok &= Expect(opengl.find("1.402 * uv.y") != std::string::npos &&
                   opengl.find("0.344136 * uv.x - 0.714136 * uv.y") != std::string::npos &&
                   opengl.find("1.772 * uv.x") != std::string::npos,
               "opengl_video_renderer.cpp must use matching BT.601 inverse matrix");

  // 3. macOS CAMetalLayer explicitly configures sRGB colorspace with balanced release.
  ok &= Expect(metal.find("CGColorSpaceCreateWithName(kCGColorSpaceSRGB)") !=
                   std::string::npos &&
                   metal.find("_surface.colorspace = srgb;") != std::string::npos &&
                   metal.find("CGColorSpaceRelease(srgb);") != std::string::npos,
               "metal_video_renderer.mm must set _surface.colorspace = sRGB and release CGColorSpaceRef");

  // 4. All three Windows hardware encoders dynamically tag BT.2020 PQ ST.2084 (HDR 10-bit),
  //    BT.709 Full Range, or BT.601 Limited VUI based on frame color metadata (default BT.601 Limited).
  ok &= Expect(dxgi.find("LumaBt709Full") != std::string::npos &&
                   dxgi.find("ChromaBt709Full") != std::string::npos &&
                   dxgi.find("AyuvBt709Full") != std::string::npos &&
                   dxgi.find("MiniRtcColorMatrixBt709") != std::string::npos &&
                   dxgi.find("MiniRtcColorRangeFull") != std::string::npos &&
                   dxgi.find("MiniRtcNativeVideoFrameD3D11P010") != std::string::npos &&
                   dxgi.find("MiniRtcColorMatrixBt2020") != std::string::npos &&
                   dxgi.find("MiniRtcColorTransferPqSt2084") != std::string::npos,
               "dxgi_nv12_frames.cpp must provide BT.709 Full Range NV12/AYUV444 and BT.2020 PQ P010 shaders with metadata");

  ok &= Expect(amf.find("GetNativeVideoFrameVideoColor(") != std::string::npos &&
                   amf.find("AMF_VIDEO_CONVERTER_COLOR_PROFILE_FULL_709") != std::string::npos &&
                   amf.find("AMF_VIDEO_CONVERTER_COLOR_PROFILE_601") != std::string::npos &&
                   amf.find("AMF_VIDEO_CONVERTER_COLOR_PROFILE_2020") != std::string::npos &&
                   amf.find("#ifdef AMF_VIDEO_ENCODER_HEVC_NOMINAL_RANGE") != std::string::npos &&
                   amf.find("AMF_VIDEO_ENCODER_HEVC_NOMINAL_RANGE_FULL") != std::string::npos &&
                   amf.find("AMF_VIDEO_ENCODER_HEVC_NOMINAL_RANGE_STUDIO") != std::string::npos &&
                   amf.find("#ifdef AMF_VIDEO_ENCODER_OUTPUT_FULL_RANGE_COLOR") != std::string::npos &&
                   amf.find("AMF_COLOR_PRIMARIES_BT709") != std::string::npos &&
                   amf.find("AMF_COLOR_PRIMARIES_BT2020") != std::string::npos &&
                   amf.find("AMF_COLOR_TRANSFER_CHARACTERISTIC_BT709") != std::string::npos &&
                   amf.find("AMF_COLOR_TRANSFER_CHARACTERISTIC_SMPTE2084") != std::string::npos,
               "amf_video_encoder.cpp must guard and dynamically apply BT.2020 PQ / BT.709 Full / BT.601 Studio VUI metadata");

  ok &= Expect(wmf.find("GetNativeVideoFrameVideoColor(") != std::string::npos &&
                   wmf.find("MFVideoTransferMatrix_BT709") != std::string::npos &&
                   wmf.find("MFVideoTransferMatrix_BT601") != std::string::npos &&
                   wmf.find("MFVideoTransferMatrix_BT2020_10") != std::string::npos &&
                   wmf.find("MFNominalRange_0_255") != std::string::npos &&
                   wmf.find("MFNominalRange_16_235") != std::string::npos &&
                   wmf.find("MF_MT_VIDEO_PRIMARIES") != std::string::npos &&
                   wmf.find("MFVideoPrimaries_BT709") != std::string::npos &&
                   wmf.find("MFVideoPrimaries_BT2020") != std::string::npos &&
                   wmf.find("MF_MT_TRANSFER_FUNCTION") != std::string::npos &&
                   wmf.find("MFVideoTransFunc_709") != std::string::npos &&
                   wmf.find("MFVideoTransFunc_2084") != std::string::npos,
               "wmf_video_encoder.cpp must dynamically tag BT.2020 PQ / BT.709 Full / BT.601 Studio colorimetry with fallback");

  ok &= Expect(nvenc.find("GetNativeVideoFrameVideoColor(") != std::string::npos &&
                   nvenc.find("ComputeNvencVuiColorSpec(") != std::string::npos &&
                   nvenc.find("MiniRtcColorMatrixBt2020") != std::string::npos &&
                   nvenc.find("MiniRtcColorTransferPqSt2084") != std::string::npos &&
                   nvenc.find("vui.videoSignalTypePresentFlag = 1;") != std::string::npos &&
                   nvenc.find("vui.videoFullRangeFlag = spec.full_range_flag;") != std::string::npos &&
                   nvenc.find("vui.colourDescriptionPresentFlag = 1;") != std::string::npos &&
                   nvenc.find("ConfigureVuiColorimetry(hevc.hevcVUIParameters, active_color_);") !=
                       std::string::npos &&
                   nvenc.find("ConfigureVuiColorimetry(h264.h264VUIParameters, active_color_);") !=
                       std::string::npos &&
                   nvenc.find("ConfigureAv1Colorimetry(av1, active_color_);") !=
                       std::string::npos,
               "nvidia_video_encoder.cpp must dynamically tag BT.2020 PQ / BT.709 Full / BT.601 Studio VUI across H.264/H.265/AV1");

  // 5. True-color 4:4:4 capture-capability gating & dynamic resync contracts.
  const std::string capturer_h =
      ReadFile(root / "apps/desktop/src/screen_capturer/screen_capturer.h");
  const std::string dxgi_h = ReadFile(
      root / "apps/desktop/src/platform/windows/screen_capturer/screen_capturer_dxgi.h");
  const std::string wgc_plugin_h = ReadFile(
      root / "apps/desktop/src/platform/windows/screen_capturer/wgc_plugin_capturer.h");
  const std::string win_cap_cpp = ReadFile(
      root / "apps/desktop/src/platform/windows/screen_capturer/screen_capturer_win.cpp");
  const std::string device_mgr_cpp = ReadFile(
      root / "apps/desktop/src/gui/features/devices/session_device_manager.cpp");
  const std::string peer_cb_cpp = ReadFile(
      root / "apps/desktop/src/gui/runtime/peer_data_callbacks.cpp");
  const std::string gui_runtime_cpp = ReadFile(
      root / "apps/desktop/src/gui/runtime/gui_runtime.cpp");

  const auto hdr_meta_pos = capturer_h.find("GetCurrentDisplayHdrMetadata");
  const auto tc444_cap_pos =
      capturer_h.find("virtual bool SupportsTrueColor444Capture() const { return false; }");
  ok &= Expect(hdr_meta_pos != std::string::npos &&
                   tc444_cap_pos != std::string::npos &&
                   tc444_cap_pos > hdr_meta_pos,
               "ScreenCapturer::SupportsTrueColor444Capture() must be appended after GetCurrentDisplayHdrMetadata to preserve WGC plugin vtable");

  ok &= Expect(dxgi_h.find("bool SupportsTrueColor444Capture() const override") !=
                   std::string::npos &&
                   dxgi_h.find("gpu_444_available_") != std::string::npos,
               "ScreenCapturerDxgi must report 4:4:4 capture capability from gpu_444_available_");
  ok &= Expect(wgc_plugin_h.find("bool SupportsTrueColor444Capture() const override { return false; }") !=
                   std::string::npos,
               "WgcPluginCapturer must return false for SupportsTrueColor444Capture without cross-DLL vtable call");
  ok &= Expect(win_cap_cpp.find("bool ScreenCapturerWin::SupportsTrueColor444Capture() const") !=
                   std::string::npos &&
                   win_cap_cpp.find("impl_->SupportsTrueColor444Capture()") !=
                       std::string::npos,
               "ScreenCapturerWin must delegate SupportsTrueColor444Capture to active impl_");
  ok &= Expect(device_mgr_cpp.find("bool SessionDeviceManager::SupportsTrueColor444Capture() const") !=
                   std::string::npos &&
                   device_mgr_cpp.find("bool SessionDeviceManager::RefreshTrueColor444CaptureSupport()") !=
                       std::string::npos &&
                   device_mgr_cpp.find("capture_444_supported_.load(std::memory_order_acquire)") !=
                       std::string::npos &&
                   device_mgr_cpp.find("owner_.MarkHostTrueColor444StateDirty();") !=
                       std::string::npos &&
                   device_mgr_cpp.find("owner_.TickHostTrueColor444State();") !=
                       std::string::npos,
               "SessionDeviceManager must expose lock-free SupportsTrueColor444Capture, UI-thread RefreshTrueColor444CaptureSupport, and trigger 4:4:4 resync");
  ok &= Expect(peer_cb_cpp.find("runtime->devices_.SupportsTrueColor444Capture()") !=
                   std::string::npos &&
                   peer_cb_cpp.find("const bool want_444 = encoder_444_eligible && capture_444_supported;") !=
                       std::string::npos,
               "peer_data_callbacks.cpp must require both encoder and capture 4:4:4 support before enabling MiniRtcVideoChroma444");
  ok &= Expect(gui_runtime_cpp.find("void GuiRuntime::TickHostTrueColor444State()") !=
                   std::string::npos &&
                   gui_runtime_cpp.find("devices_.RefreshTrueColor444CaptureSupport()") !=
                       std::string::npos &&
                   gui_runtime_cpp.find("Host 4:4:4 capture unavailable; downgraded controller={} to 4:2:0") !=
                       std::string::npos &&
                   gui_runtime_cpp.find("Host 4:4:4 capture restored; re-enabled 4:4:4 for controller={}") !=
                       std::string::npos &&
                   gui_runtime_cpp.find("MiniRtcVideoChroma420") != std::string::npos &&
                   gui_runtime_cpp.find("MiniRtcVideoChroma444") != std::string::npos,
               "GuiRuntime::TickHostTrueColor444State must refresh capability on UI thread and dynamically downgrade/restore 4:4:4 on backend transitions");

  return ok;
}

bool TestTrueColor444CaptureGatingStateMachine() {
  bool ok = true;

  struct Host444State {
    bool encoder_444_hw = true;
    bool capture_444_supported = true;
    bool codec_accepts_444 = true;
    bool hdr_active = false;
    bool requested = false;
    bool active = false;
    int encoder_chroma = 420;
    int status_pushes = 0;
    int upgrade_attempts = 0;

    bool HandleVideoSettings(bool client_chroma_444, bool client_hdr_10bit) {
      if (client_hdr_10bit && !client_chroma_444) {
        hdr_active = true;
        requested = false;
        active = false;
        encoder_chroma = 420;
        return false;
      }
      hdr_active = false;
      const bool eligible = client_chroma_444 && encoder_444_hw;
      const bool want = eligible && capture_444_supported;
      if (want) {
        ++upgrade_attempts;
        active = codec_accepts_444;
        encoder_chroma = active ? 444 : 420;
      } else {
        active = false;
        encoder_chroma = 420;
      }
      requested = active || (eligible && !capture_444_supported);
      return active;
    }

    void Tick() {
      if (!capture_444_supported) {
        if (active) {
          active = false;
          encoder_chroma = 420;
          ++status_pushes;
        }
        return;
      }
      if (hdr_active || !requested || active || !encoder_444_hw) return;
      ++upgrade_attempts;
      if (codec_accepts_444) {
        active = true;
        encoder_chroma = 444;
        ++status_pushes;
      } else {
        requested = false;
      }
    }
  };

  // 1. GDI / WGC-WARP (capture_444_supported=false) refuses pseudo-4:4:4.
  Host444State s;
  s.capture_444_supported = false;
  ok &= Expect(!s.HandleVideoSettings(/*client_chroma_444=*/true, false) &&
                   s.encoder_chroma == 420 && s.requested && !s.active,
               "GDI/WGC-WARP must reject pseudo-4:4:4 while retaining 4:4:4 intent");

  // 2. Exiting privacy restores DXGI (capture_444_supported=true) -> auto-enables true 4:4:4.
  s.capture_444_supported = true;
  s.Tick();
  ok &= Expect(s.active && s.encoder_chroma == 444 && s.status_pushes == 1,
               "Restoring DXGI must automatically re-enable true 4:4:4 and push status");

  // 3. Entering privacy (DXGI -> WGC-WARP/GDI) -> auto-downgrades to 4:2:0 and pushes status.
  s.capture_444_supported = false;
  s.Tick();
  ok &= Expect(!s.active && s.encoder_chroma == 420 && s.requested &&
                   s.status_pushes == 2,
               "Falling back to WGC-WARP/GDI must downgrade encoder to 4:2:0 and push status");

  // 4. Manual 4:4:4 disable must not auto-restore when DXGI returns.
  ok &= Expect(!s.HandleVideoSettings(false, false) && !s.requested && !s.active,
               "Explicit 4:4:4 off must clear retained intent");
  s.capture_444_supported = true;
  s.Tick();
  ok &= Expect(!s.active && s.encoder_chroma == 420 && s.status_pushes == 2,
               "Explicitly disabled 4:4:4 must remain off after DXGI returns");

  // 5. Non-HEVC peer (codec_accepts_444=false) must not spin-retry on ticks.
  Host444State av1_peer;
  av1_peer.capture_444_supported = false;
  av1_peer.codec_accepts_444 = false;
  av1_peer.HandleVideoSettings(true, false);
  av1_peer.capture_444_supported = true;
  av1_peer.Tick();
  const int attempts_after_first = av1_peer.upgrade_attempts;
  av1_peer.Tick();
  av1_peer.Tick();
  ok &= Expect(!av1_peer.active && av1_peer.encoder_chroma == 420 &&
                   attempts_after_first == 1 &&
                   av1_peer.upgrade_attempts == 1,
               "Codec 4:4:4 rejection must not spin-retry across subsequent ticks");

  return ok;
}

}  // namespace

int main() {
  bool ok = true;
  ok &= TestBt601MatrixAndRoundtrip();
  ok &= TestBt709FullRangeMatrixAndRoundtrip();
  ok &= TestClearTypeSubpixel2x2AveragingVsPointSample();
  ok &= TestSdrColorNormalizationConsistency();
  ok &= TestSourceContracts();
  ok &= TestTrueColor444CaptureGatingStateMachine();
  if (ok) {
    std::cout << "PASS: color pipeline verification tests\n";
  }
  return ok ? 0 : 1;
}
