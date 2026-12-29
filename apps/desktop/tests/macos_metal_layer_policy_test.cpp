/*
 * Copyright (c) 2026 CrossDeck. All Rights Reserved.
 */

#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <sstream>
#include <string>
#include <string_view>

#include "platform/macos/gui/metal_display_link_policy.h"
#include "platform/macos/gui/metal_layer_policy.h"

namespace {

int g_failures = 0;

void Expect(bool condition, const char* expr, int line) {
  if (!condition) {
    std::cerr << "FAIL line " << line << ": " << expr << '\n';
    ++g_failures;
  }
}

#define EXPECT_TRUE(x) Expect(static_cast<bool>(x), #x, __LINE__)
#define EXPECT_FALSE(x) Expect(!static_cast<bool>(x), "!(" #x ")", __LINE__)
#define EXPECT_EQ(a, b) Expect((a) == (b), #a " == " #b, __LINE__)
#define EXPECT_NEAR(a, b, eps) \
  Expect(std::abs(static_cast<double>(a) - static_cast<double>(b)) <= (eps), \
         #a " ~= " #b, __LINE__)

using namespace crossdesk;

std::filesystem::path FindRepoRoot() {
  std::filesystem::path current = std::filesystem::current_path();
  while (!current.empty()) {
    if (std::filesystem::exists(current / "xmake.lua") &&
        std::filesystem::exists(
            current / "apps/desktop/src/platform/macos/gui/metal_video_renderer.mm")) {
      return current;
    }
    const std::filesystem::path parent = current.parent_path();
    if (parent == current) break;
    current = parent;
  }
  return {};
}

std::string ReadTextFile(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) return {};
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

// Strips // line comments and /* ... */ block comments for static source checks.
std::string StripComments(std::string_view src) {
  std::string out;
  out.reserve(src.size());
  bool in_line = false;
  bool in_block = false;
  bool in_str = false;
  for (size_t i = 0; i < src.size(); ++i) {
    const char c = src[i];
    const char next = (i + 1 < src.size()) ? src[i + 1] : '\0';
    if (in_line) {
      if (c == '\n') {
        in_line = false;
        out.push_back(c);
      }
      continue;
    }
    if (in_block) {
      if (c == '*' && next == '/') {
        in_block = false;
        ++i;
      } else if (c == '\n') {
        out.push_back('\n');
      }
      continue;
    }
    if (in_str) {
      out.push_back(c);
      if (c == '\\' && i + 1 < src.size()) {
        out.push_back(src[++i]);
      } else if (c == '"') {
        in_str = false;
      }
      continue;
    }
    if (c == '"') {
      in_str = true;
      out.push_back(c);
    } else if (c == '/' && next == '/') {
      in_line = true;
      ++i;
    } else if (c == '/' && next == '*') {
      in_block = true;
      ++i;
    } else {
      out.push_back(c);
    }
  }
  return out;
}

size_t CountOccurrences(std::string_view haystack, std::string_view needle) {
  if (needle.empty()) return 0;
  size_t count = 0;
  size_t pos = 0;
  while ((pos = haystack.find(needle, pos)) != std::string_view::npos) {
    ++count;
    pos += needle.size();
  }
  return count;
}

void TestRuntimeModePolicy() {
  EXPECT_EQ(kMetalLayerMaximumDrawableCount, 3u);

  const MetalLayerRuntimeMode windowed =
      ComputeMetalLayerRuntimeMode(/*direct_scanout=*/false, 2.0);
  EXPECT_TRUE(windowed.opaque);
  EXPECT_TRUE(windowed.framebuffer_only);
  EXPECT_FALSE(windowed.display_sync_enabled);
  EXPECT_NEAR(windowed.contents_scale, 2.0, 1e-9);
  EXPECT_FALSE(windowed.mutate_maximum_drawable_count);

  const MetalLayerRuntimeMode scanout =
      ComputeMetalLayerRuntimeMode(/*direct_scanout=*/true, 2.0);
  EXPECT_TRUE(scanout.opaque);
  EXPECT_TRUE(scanout.framebuffer_only);
  EXPECT_FALSE(scanout.display_sync_enabled);
  EXPECT_NEAR(scanout.contents_scale, 2.0, 1e-9);
  EXPECT_FALSE(scanout.mutate_maximum_drawable_count);

  // Toggling DirectScanout repeatedly with varying scales must never request
  // maximumDrawableCount mutation, must keep display_sync_enabled=false for
  // both windowed & DirectScanout modes, and must sanitize invalid scales.
  const double scales[] = {
      1.0,
      2.0,
      3.0,
      0.0,
      -1.5,
      0.25,
      std::numeric_limits<double>::quiet_NaN(),
      std::numeric_limits<double>::infinity(),
      -std::numeric_limits<double>::infinity(),
      64.0,
  };
  for (double raw : scales) {
    for (bool direct : {true, false}) {
      const MetalLayerRuntimeMode m =
          ComputeMetalLayerRuntimeMode(direct, raw);
      EXPECT_FALSE(m.mutate_maximum_drawable_count);
      EXPECT_FALSE(m.display_sync_enabled);
      EXPECT_TRUE(std::isfinite(m.contents_scale));
      EXPECT_TRUE(m.contents_scale >= kMetalLayerMinContentsScale);
      EXPECT_TRUE(m.contents_scale <= kMetalLayerMaxContentsScale);
    }
  }
}

void TestMetalDisplayLinkPolicy() {
  // Default policy: CAMetalDisplayLink is OFF so Metal uses immediate
  // event-driven dispatch on frame arrival (~4.8-5.6 ms recv-to-present).
  EXPECT_FALSE(ShouldUseMetalDisplayLink(true, true));
  EXPECT_FALSE(ShouldUseMetalDisplayLink(true, true, /*env_disabled=*/false));
  EXPECT_FALSE(ShouldUseMetalDisplayLink(true, true, /*env_disabled=*/true));
  EXPECT_FALSE(ShouldUseMetalDisplayLink(true, true, /*env_disabled=*/false,
                                         /*env_enabled=*/false));
  // Explicit diagnostic opt-in enables CAMetalDisplayLink on macOS 14+ when
  // the class exists and kill-switch is not set.
  EXPECT_TRUE(ShouldUseMetalDisplayLink(true, true, /*env_disabled=*/false,
                                        /*env_enabled=*/true));
  EXPECT_FALSE(ShouldUseMetalDisplayLink(true, true, /*env_disabled=*/true,
                                         /*env_enabled=*/true));
  EXPECT_FALSE(ShouldUseMetalDisplayLink(false, true, /*env_disabled=*/false,
                                         /*env_enabled=*/true));
  EXPECT_FALSE(ShouldUseMetalDisplayLink(true, false, /*env_disabled=*/false,
                                         /*env_enabled=*/true));

  // Env-var parsing: unset/empty/explicit-off -> false; explicit opt-in -> true.
  EXPECT_FALSE(ShouldUseMetalDisplayLinkForEnv(true, true, nullptr));
  EXPECT_FALSE(ShouldUseMetalDisplayLinkForEnv(true, true, ""));
  EXPECT_FALSE(ShouldUseMetalDisplayLinkForEnv(true, true, "   "));
  EXPECT_FALSE(ShouldUseMetalDisplayLinkForEnv(true, true, "0"));
  EXPECT_FALSE(ShouldUseMetalDisplayLinkForEnv(true, true, "false"));
  EXPECT_FALSE(ShouldUseMetalDisplayLinkForEnv(true, true, "FALSE"));
  EXPECT_FALSE(ShouldUseMetalDisplayLinkForEnv(true, true, "off"));
  EXPECT_FALSE(ShouldUseMetalDisplayLinkForEnv(true, true, "no"));
  EXPECT_FALSE(ShouldUseMetalDisplayLinkForEnv(true, true, "auto"));

  EXPECT_TRUE(ShouldUseMetalDisplayLinkForEnv(true, true, "1"));
  EXPECT_TRUE(ShouldUseMetalDisplayLinkForEnv(true, true, "true"));
  EXPECT_TRUE(ShouldUseMetalDisplayLinkForEnv(true, true, "TRUE"));
  EXPECT_TRUE(ShouldUseMetalDisplayLinkForEnv(true, true, "on"));
  EXPECT_TRUE(ShouldUseMetalDisplayLinkForEnv(true, true, "yes"));
  EXPECT_TRUE(ShouldUseMetalDisplayLinkForEnv(true, true, " 1 "));
  EXPECT_FALSE(ShouldUseMetalDisplayLinkForEnv(false, true, "1"));
  EXPECT_FALSE(ShouldUseMetalDisplayLinkForEnv(true, false, "1"));

  EXPECT_TRUE(IsMetalDisplayLinkEnvDisabled("0"));
  EXPECT_TRUE(IsMetalDisplayLinkEnvDisabled("false"));
  EXPECT_TRUE(IsMetalDisplayLinkEnvDisabled("OFF"));
  EXPECT_TRUE(IsMetalDisplayLinkEnvDisabled("no"));
  EXPECT_FALSE(IsMetalDisplayLinkEnvDisabled(nullptr));
  EXPECT_FALSE(IsMetalDisplayLinkEnvDisabled("1"));

  EXPECT_TRUE(IsMetalDisplayLinkEnvEnabled("1"));
  EXPECT_TRUE(IsMetalDisplayLinkEnvEnabled("True"));
  EXPECT_FALSE(IsMetalDisplayLinkEnvEnabled("0"));
  EXPECT_FALSE(IsMetalDisplayLinkEnvEnabled(nullptr));

  const auto r120 = ComputeMetalDisplayLinkFrameRateRange(120.0f, false);
  EXPECT_NEAR(r120.minimum, 60.0f, 1e-4);
  EXPECT_NEAR(r120.maximum, 120.0f, 1e-4);
  EXPECT_NEAR(r120.preferred, 120.0f, 1e-4);
  const auto r120_direct = ComputeMetalDisplayLinkFrameRateRange(120.0f, true);
  EXPECT_NEAR(r120_direct.minimum, 120.0f, 1e-4);
  EXPECT_FALSE(ShouldPauseMetalDisplayLinkForIdle(true, 1.0));
  EXPECT_TRUE(ShouldPauseMetalDisplayLinkForIdle(false, 0.3));
  EXPECT_NEAR(ComputeDisplayLinkDeadlineHeadroomMs(10.016, 10.0), 16.0, 1e-3);
}

void TestSanitizersAndDetachPlan() {
  EXPECT_NEAR(SanitizeMetalContentsScale(1.0), 1.0, 1e-9);
  EXPECT_NEAR(SanitizeMetalContentsScale(1.5), 1.5, 1e-9);
  EXPECT_NEAR(SanitizeMetalContentsScale(2.0), 2.0, 1e-9);
  EXPECT_NEAR(SanitizeMetalContentsScale(3.0), 3.0, 1e-9);
  EXPECT_NEAR(SanitizeMetalContentsScale(0.0), 1.0, 1e-9);
  EXPECT_NEAR(SanitizeMetalContentsScale(-4.0), 1.0, 1e-9);
  EXPECT_NEAR(SanitizeMetalContentsScale(std::numeric_limits<double>::quiet_NaN()),
              1.0, 1e-9);
  EXPECT_NEAR(SanitizeMetalContentsScale(std::numeric_limits<double>::infinity()),
              1.0, 1e-9);
  EXPECT_NEAR(SanitizeMetalContentsScale(-std::numeric_limits<double>::infinity()),
              1.0, 1e-9);
  EXPECT_NEAR(SanitizeMetalContentsScale(12.0), kMetalLayerMaxContentsScale, 1e-9);

  EXPECT_NEAR(SanitizeMetalDrawableDimension(1920.0), 1920.0, 1e-9);
  EXPECT_NEAR(SanitizeMetalDrawableDimension(3456.4), 3456.0, 1e-9);
  EXPECT_NEAR(SanitizeMetalDrawableDimension(3456.6), 3457.0, 1e-9);
  EXPECT_NEAR(SanitizeMetalDrawableDimension(0.0), 1.0, 1e-9);
  EXPECT_NEAR(SanitizeMetalDrawableDimension(-50.0), 1.0, 1e-9);
  EXPECT_NEAR(SanitizeMetalDrawableDimension(std::numeric_limits<double>::quiet_NaN()),
              1.0, 1e-9);
  EXPECT_NEAR(SanitizeMetalDrawableDimension(std::numeric_limits<double>::infinity()),
              1.0, 1e-9);
  EXPECT_NEAR(SanitizeMetalDrawableDimension(-std::numeric_limits<double>::infinity()),
              1.0, 1e-9);
  EXPECT_NEAR(SanitizeMetalDrawableDimension(32768.0),
              kMetalLayerMaxDrawableDimension, 1e-9);

  EXPECT_FALSE(MetalContentsScaleNeedsUpdate(2.0, 2.0));
  EXPECT_FALSE(MetalContentsScaleNeedsUpdate(2.0, 2.00005));
  EXPECT_TRUE(MetalContentsScaleNeedsUpdate(2.0, 2.001));
  EXPECT_TRUE(MetalContentsScaleNeedsUpdate(1.0, 2.0));
  EXPECT_TRUE(MetalContentsScaleNeedsUpdate(
      std::numeric_limits<double>::quiet_NaN(), 1.0));

  const MetalLayerDetachResetPlan detach = ComputeMetalLayerDetachResetPlan();
  EXPECT_TRUE(detach.reset_to_bgra8_sdr);
  EXPECT_TRUE(detach.display_sync_enabled);
  EXPECT_FALSE(detach.presents_with_transaction);
  EXPECT_FALSE(detach.wants_extended_dynamic_range);
  EXPECT_TRUE(detach.restore_srgb_colorspace);
  EXPECT_FALSE(detach.mutate_maximum_drawable_count);
}

void TestSourceContractGuards() {
  const std::filesystem::path root = FindRepoRoot();
  EXPECT_FALSE(root.empty());
  if (root.empty()) return;

  const std::string renderer_src = ReadTextFile(
      root / "apps/desktop/src/platform/macos/gui/metal_video_renderer.mm");
  const std::string policy_src = ReadTextFile(
      root / "apps/desktop/src/platform/macos/gui/metal_layer_policy.h");
  const std::string scheduler_src = ReadTextFile(
      root / "apps/desktop/src/platform/macos/gui/video_frame_scheduler.mm");
  EXPECT_FALSE(renderer_src.empty());
  EXPECT_FALSE(policy_src.empty());
  EXPECT_FALSE(scheduler_src.empty());

  const std::string renderer_code = StripComments(renderer_src);
  const std::string policy_code = StripComments(policy_src);
  const std::string scheduler_code = StripComments(scheduler_src);

  // metal_video_renderer.mm must delegate CAMetalLayer setup/mode/detach to
  // metal_layer_policy.h and NEVER write maximumDrawableCount directly.
  EXPECT_TRUE(renderer_code.find("platform/macos/gui/metal_layer_policy.h") !=
              std::string::npos);
  EXPECT_TRUE(renderer_code.find("ConfigureInitialMetalLayer(") !=
              std::string::npos);
  EXPECT_TRUE(renderer_code.find("ApplyMetalLayerModeOnRenderQueue(") !=
              std::string::npos);
  EXPECT_TRUE(renderer_code.find("ResetMetalLayerForDetach(") !=
              std::string::npos);
  EXPECT_TRUE(renderer_code.find("SanitizeMetalDrawableSize(") !=
              std::string::npos);
  EXPECT_EQ(CountOccurrences(renderer_code, "maximumDrawableCount"), 0u);
  EXPECT_EQ(CountOccurrences(renderer_code, "setMaximumDrawableCount"), 0u);

  // Event-driven immediate render dispatch, GPU completion drain, Retina
  // scaling, and Catmull-Rom + text sharpening shader must stay intact.
  EXPECT_TRUE(renderer_code.find("kMaxPendingFrames = 1") != std::string::npos);
  EXPECT_TRUE(renderer_code.find("PipelineState::kInFlight") !=
              std::string::npos);
  EXPECT_TRUE(renderer_code.find("next_epoch = frames->TryScheduleLocked(false);") !=
              std::string::npos);
  EXPECT_TRUE(renderer_code.find("DispatchRender(frames, next_epoch);") !=
              std::string::npos);
  EXPECT_TRUE(renderer_code.find("ComputeSharpnessStrength(") !=
              std::string::npos);
  EXPECT_TRUE(scheduler_code.find("CROSSDESK_MACOS_METAL_DISPLAY_LINK") !=
              std::string::npos);
  EXPECT_TRUE(scheduler_code.find("ShouldUseMetalDisplayLinkForEnv(") !=
              std::string::npos);

  // In metal_layer_policy.h, maximumDrawableCount may be written ONLY once,
  // strictly inside ConfigureInitialMetalLayer, and never in runtime/detach.
  const size_t init_pos = policy_code.find("ConfigureInitialMetalLayer(");
  const size_t mode_pos = policy_code.find("ApplyMetalLayerModeOnRenderQueue(");
  const size_t detach_pos = policy_code.find("ResetMetalLayerForDetach(");
  EXPECT_TRUE(init_pos != std::string::npos);
  EXPECT_TRUE(mode_pos != std::string::npos);
  EXPECT_TRUE(detach_pos != std::string::npos);
  EXPECT_TRUE(init_pos < mode_pos && mode_pos < detach_pos);

  const std::string_view init_section(policy_code.data() + init_pos,
                                      mode_pos - init_pos);
  const std::string_view mode_section(policy_code.data() + mode_pos,
                                      detach_pos - mode_pos);
  const std::string_view detach_section(policy_code.data() + detach_pos,
                                        policy_code.size() - detach_pos);
  EXPECT_EQ(CountOccurrences(init_section, "layer.maximumDrawableCount"), 1u);
  EXPECT_TRUE(init_section.find("layer.displaySyncEnabled = NO;") !=
              std::string_view::npos);
  EXPECT_EQ(CountOccurrences(mode_section, "maximumDrawableCount"), 0u);
  EXPECT_EQ(CountOccurrences(detach_section, "maximumDrawableCount"), 0u);
}

}  // namespace

int main() {
  TestRuntimeModePolicy();
  TestMetalDisplayLinkPolicy();
  TestSanitizersAndDetachPlan();
  TestSourceContractGuards();
  if (g_failures != 0) {
    std::cerr << "macos_metal_layer_policy_test FAILED (" << g_failures
              << " failures)\n";
    return 1;
  }
  std::cout << "PASS: macos_metal_layer_policy_test\n";
  return 0;
}
