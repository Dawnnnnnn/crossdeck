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

  // Continuous multi-frame Surface rendering regression (Frame 1 -> Frame 2..60):
  // verify that after Frame 1 binds the display Surface and retains a consumed
  // detach token, Frames 2..60 (including mid-stream resolution switch and
  // superseded frame drops) keep rendering continuously without stalling at
  // Frame 1 or leaking Surface buffer references.
  {
    struct SurfaceToken {
      int refs = 1;
      int frame_index = 0;
      bool consumed = false;
      std::atomic<int>* live_tokens = nullptr;
      std::atomic<int>* render_calls = nullptr;
      std::atomic<int>* discard_releases = nullptr;
      std::atomic<int>* detach_calls = nullptr;
      std::atomic<void*>* bound_window = nullptr;
    };
    std::atomic<int> live_tokens{0};
    std::atomic<int> render_calls{0};
    std::atomic<int> discard_releases{0};
    std::atomic<int> detach_calls{0};
    std::atomic<void*> bound_window{nullptr};
    int dummy_window_a = 1;
    int dummy_window_b = 2;

    std::mutex render_mu;
    void* active_window = &dummy_window_a;
    uint32_t cur_w = 0, cur_h = 0;
    int size_changes = 0;
    std::optional<VideoPicture> retained_surface_picture;
    std::atomic<int> delivered_count{0};
    std::promise<void> done_60;

    LatestFrameWorker<VideoPicture> surface_worker([&](VideoPicture pic) {
      std::lock_guard<std::mutex> lk(render_mu);
      if (!active_window || !pic.IsSurface()) return;
      if (pic.RenderSurface(active_window) != 0) return;
      retained_surface_picture = std::move(pic);
      if (cur_w != retained_surface_picture->width ||
          cur_h != retained_surface_picture->height) {
        cur_w = retained_surface_picture->width;
        cur_h = retained_surface_picture->height;
        ++size_changes;
      }
      if (delivered_count.fetch_add(1, std::memory_order_acq_rel) + 1 == 60) {
        done_60.set_value();
      }
    });

    auto submit_surface_frame = [&](int idx, uint32_t w, uint32_t h) {
      auto* tok = new SurfaceToken{1, idx, false, &live_tokens, &render_calls,
                                   &discard_releases, &detach_calls,
                                   &bound_window};
      live_tokens.fetch_add(1, std::memory_order_relaxed);
      MiniRtcNativeVideoFrame nf{};
      nf.struct_size = sizeof(nf);
      nf.type = MiniRtcNativeVideoFrameAndroidMediaCodec;
      nf.width = w;
      nf.height = h;
      nf.owner = tok;
      nf.retain = [](void* p) { ++static_cast<SurfaceToken*>(p)->refs; };
      nf.release = [](void* p) {
        auto* t = static_cast<SurfaceToken*>(p);
        if (--t->refs == 0) {
          if (!t->consumed) {
            t->discard_releases->fetch_add(1, std::memory_order_relaxed);
          }
          t->live_tokens->fetch_sub(1, std::memory_order_relaxed);
          delete t;
        }
      };
      nf.payload.android_media_codec.render = [](void* p, void* win) -> int {
        auto* t = static_cast<SurfaceToken*>(p);
        if (!win) {
          t->bound_window->store(nullptr, std::memory_order_release);
          t->detach_calls->fetch_add(1, std::memory_order_relaxed);
          return 0;
        }
        if (t->consumed) return -1;
        t->consumed = true;
        t->bound_window->store(win, std::memory_order_release);
        t->render_calls->fetch_add(1, std::memory_order_relaxed);
        return 0;
      };
      MiniRtcVideoFrame vf{};
      vf.width = w;
      vf.height = h;
      vf.captured_timestamp = static_cast<uint64_t>(idx) * 16667u;
      vf.received_timestamp = vf.captured_timestamp + 5000u;
      vf.native_frame = &nf;
      auto pic = VideoPicture::RetainOrCopy(vf, 1);
      nf.release(tok);  // Drop producer's initial reference; pic now owns it.
      assert(pic && pic->IsSurface());
      assert(surface_worker.Submit(std::move(*pic)));
    };

    // Frame 1 at 960x540 -> Frames 2..60 with resolution jump to 2560x1440 at Frame 11
    // and Surface switch at Frame 31 (paced so all 60 frames render cleanly).
    for (int i = 1; i <= 60; ++i) {
      if (i == 31) {
        std::lock_guard<std::mutex> lk(render_mu);
        if (retained_surface_picture) {
          assert(retained_surface_picture->RenderSurface(nullptr) == 0);
          retained_surface_picture.reset();
        }
        active_window = &dummy_window_b;
      }
      const uint32_t w = (i <= 10) ? 960u : 2560u;
      const uint32_t h = (i <= 10) ? 540u : 1440u;
      submit_surface_frame(i, w, h);
      const auto wait_deadline = std::chrono::steady_clock::now() + 2s;
      while (delivered_count.load(std::memory_order_acquire) < i &&
             std::chrono::steady_clock::now() < wait_deadline) {
        std::this_thread::sleep_for(std::chrono::microseconds(200));
      }
      assert(delivered_count.load(std::memory_order_acquire) == i);
    }
    assert(done_60.get_future().wait_for(2s) == std::future_status::ready);
    surface_worker.Stop();
    {
      std::lock_guard<std::mutex> lk(render_mu);
      assert(retained_surface_picture.has_value());
      assert(retained_surface_picture->RenderSurface(nullptr) == 0);
      retained_surface_picture.reset();
    }
    assert(render_calls.load() == 60);
    assert(discard_releases.load() == 0);
    assert(detach_calls.load() == 2);
    assert(size_changes == 2);
    assert(bound_window.load() == nullptr);
    assert(live_tokens.load() == 0);
  }
}
