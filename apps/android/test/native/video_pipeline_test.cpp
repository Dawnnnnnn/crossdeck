#include "latest_frame_worker.h"
#include "video_timing.h"
#include "video_picture.h"
#include <cassert>
#include <chrono>
#include <future>
#include <memory>
#include <vector>

int main() {
  using namespace crossdesk::android_controller;
  using namespace std::chrono_literals;
  assert(VideoLatencyMilliseconds(1'000'000, 1'020'000, 1'050'000) == 50);
  // Reproduce a valid frame delayed in the local decode/Surface queue.
  // The old submission-time five-second cutoff hid both of these samples.
  assert(VideoLatencyMilliseconds(1'000'000, 1'020'000, 7'000'000) == 6000);
  assert(VideoLatencyMilliseconds(1'000'000, 1'020'000, 31'000'000) == 30000);
  assert(VideoLatencyMilliseconds(0, 1'020'000, 7'000'000) < 0);
  assert(VideoLatencyMilliseconds(1'030'000, 1'020'000, 7'000'000) < 0);
  assert(VideoLatencyMilliseconds(1'000'000, 6'000'001, 7'000'000) < 0);
  assert(VideoLatencyMilliseconds(1'000'000, 1'020'000, 1'010'000) < 0);
  assert(VideoLatencyMilliseconds(1'000'000, 1'020'000, -1) < 0);

  struct Owner { int references = 1; uint8_t pixels[12]{}; } owner;
  MiniRtcNativeVideoFrame native{};
  native.struct_size = sizeof(native); native.type = MiniRtcNativeVideoFrameCpuNv12;
  native.width = native.height = 2; native.owner = &owner;
  native.retain = [](void* p) { ++static_cast<Owner*>(p)->references; };
  native.release = [](void* p) { --static_cast<Owner*>(p)->references; };
  native.payload.cpu_nv12 = {owner.pixels, owner.pixels + 8, 4, 4};
  MiniRtcVideoFrame source{}; source.width = source.height = 2;
  source.native_frame = &native; source.captured_timestamp = 100; source.received_timestamp = 120;
  {
    auto retained = VideoPicture::RetainOrCopy(source, 3);
    assert(retained && owner.references == 2 && retained->pixels.empty());
    assert(retained->Y() == owner.pixels && retained->UV() == owner.pixels + 8);
    assert(retained->YStride() == 4 && retained->UVStride() == 4);
    assert(retained->captured_us == 100 && retained->received_us == 120 && retained->generation == 3);
    auto moved = std::move(*retained); retained.reset(); assert(owner.references == 2);
  }
  assert(owner.references == 1);
  uint8_t borrowed[6]{1, 2, 3, 4, 5, 6};
  source.native_frame = nullptr; source.data = reinterpret_cast<const char*>(borrowed); source.size = 6;
  auto copied = VideoPicture::RetainOrCopy(source, 4); borrowed[0] = 0;
  assert(copied && copied->Y()[0] == 1 && copied->UV()[0] == 5 && copied->YStride() == 2);
  source.size = 5; assert(!VideoPicture::RetainOrCopy(source, 4));
  source.width = 3; assert(!VideoPicture::RetainOrCopy(source, 4));

  // Verify HDR10 (10-bit BT.2020 + PQ ST.2084) & SDR dynamic DataSpace selection.
  {
    struct CodecOwner { int references = 1; } codec_owner;
    MiniRtcNativeVideoFrame hdr_surface{};
    hdr_surface.struct_size = sizeof(hdr_surface);
    hdr_surface.type = MiniRtcNativeVideoFrameAndroidMediaCodec;
    hdr_surface.width = 1920; hdr_surface.height = 1080;
    hdr_surface.owner = &codec_owner;
    hdr_surface.retain = [](void* p) { ++static_cast<CodecOwner*>(p)->references; };
    hdr_surface.release = [](void* p) { --static_cast<CodecOwner*>(p)->references; };
    hdr_surface.payload.android_media_codec.render = [](void*, void*) { return 0; };
    MiniRtcVideoColorSpace hdr_cs{};
    hdr_cs.matrix = MiniRtcColorMatrixBt2020;
    hdr_cs.range = MiniRtcColorRangeLimited;
    hdr_cs.transfer = MiniRtcColorTransferPqSt2084;
    hdr_cs.bit_depth = MiniRtcVideoBitDepth10;
    hdr_cs.hdr_metadata = {1000, 400, 1000, 50, true};
    MiniRtcNativeVideoFrameSetColorSpace(&hdr_surface, hdr_cs);

    MiniRtcVideoFrame hdr_frame{};
    hdr_frame.width = 1920; hdr_frame.height = 1080;
    hdr_frame.native_frame = &hdr_surface;
    auto hdr_pic = VideoPicture::RetainOrCopy(hdr_frame, 7);
    assert(hdr_pic && hdr_pic->IsSurface() && hdr_pic->IsHdr10());
    assert(VideoPicture::ShouldApplySurfaceDataSpace(hdr_pic->IsHdr10(), false));
    assert(VideoPicture::ShouldApplySurfaceDataSpace(hdr_pic->IsHdr10(), true));
    assert(hdr_pic->ResolveWindowColorTarget(true, false) == WindowColorTarget::kBt2020Pq);
    assert(hdr_pic->ResolveWindowColorTarget(false, false) == WindowColorTarget::kBt2020Pq);
    assert(hdr_pic->ResolveWindowColorTarget(false, true) == WindowColorTarget::kBt2020Pq);

    // Returning to SDR BT.709 limited / full restores BT709 / SRGB respectively.
    // Ordinary 8-bit SDR Surface frames without prior HDR10 must NOT call
    // ANativeWindow_setBuffersDataSpace().
    MiniRtcVideoColorSpace sdr709{};
    sdr709.matrix = MiniRtcColorMatrixBt709;
    sdr709.range = MiniRtcColorRangeLimited;
    sdr709.transfer = MiniRtcColorTransferSdr;
    sdr709.bit_depth = MiniRtcVideoBitDepth8;
    MiniRtcNativeVideoFrameSetColorSpace(&hdr_surface, sdr709);
    auto sdr_pic = VideoPicture::RetainOrCopy(hdr_frame, 8);
    assert(sdr_pic && !sdr_pic->IsHdr10());
    assert(!VideoPicture::ShouldApplySurfaceDataSpace(sdr_pic->IsHdr10(), false));
    assert(VideoPicture::ShouldApplySurfaceDataSpace(sdr_pic->IsHdr10(), true));
    assert(sdr_pic->ResolveWindowColorTarget(true, false) == WindowColorTarget::kBt709);
    assert(sdr_pic->ResolveWindowColorTarget(false, false) == WindowColorTarget::kBt709);
    assert(sdr_pic->ResolveWindowColorTarget(false, true) == WindowColorTarget::kSrgb);

    sdr709.range = MiniRtcColorRangeFull;
    MiniRtcNativeVideoFrameSetColorSpace(&hdr_surface, sdr709);
    auto full_pic = VideoPicture::RetainOrCopy(hdr_frame, 9);
    assert(full_pic && !full_pic->IsHdr10());
    assert(full_pic->ResolveWindowColorTarget(true, false) == WindowColorTarget::kSrgb);
    assert(full_pic->ResolveWindowColorTarget(false, true) == WindowColorTarget::kSrgb);

    // Software CPU NV12 BT.709 frame must not be locked to BT.601_625.
    MiniRtcNativeVideoFrame sw_bt709 = native;
    sw_bt709.color_matrix = MiniRtcColorMatrixBt709;
    sw_bt709.color_range = MiniRtcColorRangeLimited;
    sw_bt709.color_transfer = MiniRtcColorTransferSdr;
    sw_bt709.bit_depth = MiniRtcVideoBitDepth8;
    MiniRtcVideoFrame sw_frame{};
    sw_frame.width = sw_frame.height = 2;
    sw_frame.native_frame = &sw_bt709;
    auto sw_pic = VideoPicture::RetainOrCopy(sw_frame, 10);
    assert(sw_pic && !sw_pic->IsSurface() && !sw_pic->IsHdr10());
    assert(sw_pic->ResolveWindowColorTarget(false, false) == WindowColorTarget::kBt709);
    assert(sw_pic->ResolveWindowColorTarget(false, true) == WindowColorTarget::kSrgb);

    // Legacy untagged BT.601 CPU NV12 keeps BT.601_625 for YV12 and SRGB for RGBA.
    auto legacy_pic = VideoPicture::RetainOrCopy(source, 11);
    assert(!legacy_pic);
    source.width = 2; source.size = 6;
    legacy_pic = VideoPicture::RetainOrCopy(source, 11);
    assert(legacy_pic && !legacy_pic->IsHdr10());
    assert(legacy_pic->ResolveWindowColorTarget(false, false) == WindowColorTarget::kBt601_625);
    assert(legacy_pic->ResolveWindowColorTarget(false, true) == WindowColorTarget::kSrgb);
  }
  assert(owner.references == 1);

  std::promise<void> started, release, finished;
  auto released = release.get_future();
  std::vector<int> rendered;
  LatestFrameWorker<std::unique_ptr<int>> worker([&](std::unique_ptr<int> value) {
    rendered.push_back(*value);
    if (*value == 1) { started.set_value(); released.wait(); }
    if (*value == 4) finished.set_value();
  });
  assert(worker.Submit(std::make_unique<int>(1)));
  assert(started.get_future().wait_for(2s) == std::future_status::ready);
  // A blocked Surface must not block frame submission; obsolete frames 2/3
  // must not be displayed after it recovers, even with move-only ownership.
  assert(worker.Submit(std::make_unique<int>(2)));
  assert(worker.Submit(std::make_unique<int>(3)));
  assert(worker.Submit(std::make_unique<int>(4)));
  release.set_value();
  assert(finished.get_future().wait_for(2s) == std::future_status::ready);
  worker.Stop();
  assert((rendered == std::vector<int>{1, 4}));
  assert(!worker.Submit(std::make_unique<int>(5)));
  worker.Stop();

  std::promise<void> first_started, first_release;
  auto first_released = first_release.get_future();
  int count = 0;
  LatestFrameWorker<int> cleared([&](int value) {
    ++count; assert(value == 1); first_started.set_value(); first_released.wait();
  });
  cleared.Submit(1);
  assert(first_started.get_future().wait_for(2s) == std::future_status::ready);
  cleared.Submit(2);
  cleared.Clear(); // Surface replacement/display switch discards pending pixels.
  first_release.set_value();
  cleared.Stop();
  assert(count == 1);
}
