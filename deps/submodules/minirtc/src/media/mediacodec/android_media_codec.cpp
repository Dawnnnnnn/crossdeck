#include "android_media_codec.h"

#include <android/api-level.h>
#include <android/native_window.h>
#include <dav1d/dav1d.h>
#include <dlfcn.h>
#include <libyuv.h>
#include <media/NdkMediaCodec.h>
#include <media/NdkMediaFormat.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <map>
#include <optional>
#include <shared_mutex>
#include <utility>

#include "android_codec_support.h"
#include "android_low_latency_policy.h"

namespace minirtc {
namespace {
constexpr int64_t kOutputTimeoutUs = kAndroidOutputWatchdogTimeoutUs;
using Format = std::unique_ptr<AMediaFormat, decltype(&AMediaFormat_delete)>;
Format NewFormat() { return {AMediaFormat_new(), AMediaFormat_delete}; }
int Field(AMediaFormat* f, const char* key, int fallback) {
  int32_t value = fallback;
  AMediaFormat_getInt32(f, key, &value);
  return value;
}
std::optional<int> OptionalField(AMediaFormat* f, const char* key) {
  int32_t value = 0;
  if (AMediaFormat_getInt32(f, key, &value)) return value;
  return std::nullopt;
}
// MediaCodec normally emits Annex B. Normalize four-byte length prefixes too;
// never forward avcC/invalid lengths as an RTP H.264 access unit.
std::vector<uint8_t> AnnexB(const uint8_t* p, size_t n) {
  if (!p || n < 4) return {};
  if (p[0] == 0 && p[1] == 0 && (p[2] == 1 || (p[2] == 0 && p[3] == 1)))
    return {p, p + n};
  std::vector<uint8_t> result;
  for (size_t offset = 0; offset < n;) {
    if (n - offset < 4) return {};
    size_t size = (uint32_t(p[offset]) << 24) |
                  (uint32_t(p[offset + 1]) << 16) |
                  (uint32_t(p[offset + 2]) << 8) | p[offset + 3];
    offset += 4;
    if (!size || size > n - offset) return {};
    result.insert(result.end(), {0, 0, 0, 1});
    result.insert(result.end(), p + offset, p + offset + size);
    offset += size;
  }
  return result;
}
std::vector<uint8_t> Av1Config(const uint8_t* p, size_t n) {
  if (!p || !n) return {};
  // Android CSD may be AV1CodecConfigurationRecord, whose four-byte av1C
  // header is not part of the low-overhead OBU stream used by RTP.
  if (p[0] == 0x81) {
    if (n < 4) return {};
    p += 4;
    n -= 4;
  }
  Dav1dSequenceHeader header{};
  if (dav1d_parse_sequence_header(&header, p, n) != 0) return {};
  return {p, p + n};
}
struct Pending {
  int64_t captured = 0, received = 0, submitted = 0;
  std::function<int(const EncodedFrame&)> encoded;
  std::function<void(const DecodedFrame*)> decoded;
};

struct ParsedOutputFormat {
  bool valid = false;
  bool has_csd = false;
  std::vector<uint8_t> csd;
  std::optional<int> width;
  std::optional<int> height;
  std::optional<int> stride;
  std::optional<int> slice_height;
  std::optional<int> color;
  int crop_left = 0;
  int crop_top = 0;
  std::optional<int> crop_right;
  std::optional<int> crop_bottom;
  bool has_crop_rect = false;
  int32_t rect_left = 0;
  int32_t rect_top = 0;
  int32_t rect_right = 0;
  int32_t rect_bottom = 0;
  std::string description;
};

struct AsyncOutputItem {
  enum class Kind { Buffer, FormatChanged };
  Kind kind = Kind::Buffer;
  int32_t index = -1;
  AMediaCodecBufferInfo info{};
  ParsedOutputFormat format;
};

// ABI-compatible mirror of API 28 AMediaCodecOnAsyncNotifyCallback so we can
// resolve AMediaCodec_setAsyncNotifyCallback dynamically without raising minSdk.
struct AsyncNotifyCallbackAbi {
  void (*onAsyncInputAvailable)(AMediaCodec* codec, void* userdata,
                                int32_t index);
  void (*onAsyncOutputAvailable)(AMediaCodec* codec, void* userdata,
                                 int32_t index,
                                 AMediaCodecBufferInfo* bufferInfo);
  void (*onAsyncFormatChanged)(AMediaCodec* codec, void* userdata,
                               AMediaFormat* format);
  void (*onAsyncError)(AMediaCodec* codec, void* userdata, media_status_t error,
                       int32_t actionCode, const char* detail);
};

using SetAsyncNotifyCallbackFn = media_status_t (*)(AMediaCodec*,
                                                    AsyncNotifyCallbackAbi,
                                                    void*);

SetAsyncNotifyCallbackFn ResolveSetAsyncNotifyCallback() {
  if (android_get_device_api_level() < 28) return nullptr;
  static const auto fn = reinterpret_cast<SetAsyncNotifyCallbackFn>(
      dlsym(RTLD_DEFAULT, "AMediaCodec_setAsyncNotifyCallback"));
  return fn;
}

ParsedOutputFormat ParseOutputFormat(bool encoder, VideoCodecType type,
                                     AMediaFormat* f);
void ApplyParsedOutputFormatLocked(AndroidCodecState& s,
                                   const ParsedOutputFormat& parsed);
}  // namespace

struct AndroidDrainWakeSignal {
  // Strict leaf lock: never call into NDK or acquire AndroidMediaCodec::mutex_
  // or AndroidCodecState::mutex while holding this lock.
  std::mutex mutex;
  std::condition_variable cv;
  bool stopping = false;
  std::atomic<uint64_t> input_sequence{0};
  std::atomic<uint64_t> async_event_sequence{0};

  void NotifyInput() {
    input_sequence.fetch_add(1, std::memory_order_release);
    {
      std::lock_guard<std::mutex> lock(mutex);
    }
    cv.notify_one();
  }

  void NotifyAsyncEvent() {
    async_event_sequence.fetch_add(1, std::memory_order_release);
    {
      std::lock_guard<std::mutex> lock(mutex);
    }
    cv.notify_one();
  }

  void RequestStop() {
    {
      std::lock_guard<std::mutex> lock(mutex);
      stopping = true;
    }
    cv.notify_all();
  }
};

struct AndroidOutputWindowSlot {
  mutable std::mutex mutex;
  ANativeWindow* window = nullptr;
  ~AndroidOutputWindowSlot() {
    std::lock_guard<std::mutex> lock(mutex);
    if (window) {
      ANativeWindow_release(window);
      window = nullptr;
    }
  }
  void Set(ANativeWindow* next) {
    std::lock_guard<std::mutex> lock(mutex);
    if (window == next) return;
    if (next) ANativeWindow_acquire(next);
    if (window) ANativeWindow_release(window);
    window = next;
  }
  ANativeWindow* Acquire() const {
    std::lock_guard<std::mutex> lock(mutex);
    if (window) ANativeWindow_acquire(window);
    return window;
  }
};

struct AndroidCodecState {
  // Strict lock hierarchy (DAG — never violate):
  //   1. AndroidMediaCodec::mutex_  (outermost; never held across NDK codec calls)
  //   2. codec_lifecycle_mutex      (shared for NDK ops, unique ONLY in Stop();
  //                                  NEVER acquired by NDK MediaCodec_looper!)
  //   3. surface_mutex              (serializes output_window / placeholder /
  //                                  setOutputSurface / SurfaceBuffer release;
  //                                  NEVER acquired by NDK MediaCodec_looper!)
  //   4. cb_mutex                   (STRICT LEAF LOCK: acquired by NDK looper
  //                                  callbacks & workers for brief state/queue
  //                                  updates ONLY. NEVER call any AMediaCodec_*,
  //                                  ANativeWindow_*, AndroidSurface, user
  //                                  callback, or acquire another mutex while
  //                                  holding cb_mutex!)
  std::shared_mutex codec_lifecycle_mutex;
  std::mutex surface_mutex;
  std::mutex cb_mutex;
  std::condition_variable input_cv;  // Paired exclusively with cb_mutex.

  // Protected by codec_lifecycle_mutex (mutated before start & under unique_lock in Stop).
  AMediaCodec* codec = nullptr;
  bool started = false;

  // Immutable once the codec is started/published.
  bool async_mode = false;
  bool low_latency_applied = false;
  bool encoder = false, surface_output = false;
  bool direct_surface_bound = false;
  VideoCodecType type = VideoCodecType::H264;
  std::string name;

  // Protected by surface_mutex (and codec_lifecycle_mutex when calling NDK).
  std::unique_ptr<AndroidSurface> placeholder;
  ANativeWindow* output_window = nullptr;
  std::function<void(ANativeWindow*)> on_window_bound;

  // Protected by cb_mutex (strict leaf lock).
  bool running = false, failed = false, stopping = false;
  bool first_output_seen = false;
  bool surface_rejected = false;
  std::function<void()> on_async_event;
  int width = 0, height = 0, stride = 0, slice_height = 0, color = 0;
  int crop_left = 0, crop_top = 0, crop_right = 0, crop_bottom = 0;
  std::vector<uint8_t> csd;
  std::map<int64_t, Pending> pending;
  std::deque<int32_t> async_inputs;
  std::deque<AsyncOutputItem> async_outputs;
  bool MayReorderPictures() const {
    return !encoder && type == VideoCodecType::H265;
  }
  void Stop() {
    std::function<void()> abandoned_async_event;
    // Step 1: Signal stopping under cb_mutex so waiting Decode()/Encode()
    // threads wake immediately and NDK looper callbacks become fast no-ops.
    {
      std::lock_guard<std::mutex> lock(cb_mutex);
      stopping = true;
      running = false;
      abandoned_async_event = std::move(on_async_event);
      on_async_event = {};
      input_cv.notify_all();
    }
    abandoned_async_event = {};

    // Step 2: Wait for all in-flight AMediaCodec_* calls (shared_lock) to
    // finish, then stop & delete the NDK codec under exclusive lifecycle lock.
    // cb_mutex is NOT held here, so NDK's MediaCodec_looper can complete any
    // in-flight callback and exit cleanly without AB-BA deadlock.
    {
      std::unique_lock<std::shared_mutex> lifecycle_lock(codec_lifecycle_mutex);
      AMediaCodec* raw_codec = std::exchange(codec, nullptr);
      const bool was_started = std::exchange(started, false);
      if (raw_codec) {
        if (was_started) AMediaCodec_stop(raw_codec);
        AMediaCodec_delete(raw_codec);
      }
    }

    // Step 3: Release Surface/placeholder resources after codec deletion.
    ANativeWindow* old_window = nullptr;
    std::unique_ptr<AndroidSurface> old_placeholder;
    std::function<void(ANativeWindow*)> abandoned_window_cb;
    {
      std::lock_guard<std::mutex> slock(surface_mutex);
      old_window = std::exchange(output_window, nullptr);
      old_placeholder = std::move(placeholder);
      abandoned_window_cb = std::move(on_window_bound);
      on_window_bound = {};
    }
    if (old_window) ANativeWindow_release(old_window);
    old_placeholder.reset();
    abandoned_window_cb = {};

    // Step 4: Drain queues and destroy Pending callbacks outside cb_mutex so
    // DecodeReservation destructors never execute under cb_mutex.
    std::map<int64_t, Pending> abandoned_pending;
    {
      std::lock_guard<std::mutex> lock(cb_mutex);
      abandoned_pending.swap(pending);
      async_inputs.clear();
      async_outputs.clear();
    }
    abandoned_pending.clear();
  }
  ~AndroidCodecState() { Stop(); }
};

namespace {
struct SurfaceBuffer {
  std::atomic<int> refs{1};
  std::shared_ptr<AndroidCodecState> state;
  size_t index;
  std::atomic<bool> consumed{false};  // Serialized by state->surface_mutex.
  MiniRtcNativeVideoFrame descriptor{};
  SurfaceBuffer(std::shared_ptr<AndroidCodecState> s, size_t i, int w, int h)
      : state(std::move(s)), index(i) {
    descriptor.struct_size = sizeof(descriptor);
    descriptor.type = MiniRtcNativeVideoFrameAndroidMediaCodec;
    descriptor.width = w;
    descriptor.height = h;
    descriptor.owner = this;
    descriptor.retain = [](void* p) { ++static_cast<SurfaceBuffer*>(p)->refs; };
    descriptor.release = [](void* p) {
      auto* b = static_cast<SurfaceBuffer*>(p);
      if (--b->refs == 0) delete b;
    };
    descriptor.payload.android_media_codec.render = [](void* p, void* window) {
      return static_cast<SurfaceBuffer*>(p)->Render(
          static_cast<ANativeWindow*>(window));
    };
  }
  ~SurfaceBuffer() {
    if (consumed.load(std::memory_order_acquire)) return;
    std::shared_lock<std::shared_mutex> lifecycle_lock(
        state->codec_lifecycle_mutex);
    if (!state->codec || !state->started) return;
    bool release_failed = false;
    {
      std::lock_guard<std::mutex> slock(state->surface_mutex);
      if (!consumed.load(std::memory_order_relaxed)) {
        consumed.store(true, std::memory_order_release);
        if (AMediaCodec_releaseOutputBuffer(state->codec, index, false) !=
            AMEDIA_OK) {
          release_failed = true;
        }
      }
    }
    if (release_failed) {
      std::lock_guard<std::mutex> cblock(state->cb_mutex);
      state->failed = true;
      state->input_cv.notify_all();
    }
  }
  int Render(ANativeWindow* window) {
    std::function<void(ANativeWindow*)> bound_cb;
    {
      std::shared_lock<std::shared_mutex> lifecycle_lock(
          state->codec_lifecycle_mutex);
      if (!state->codec || !state->started) return -1;
      {
        std::lock_guard<std::mutex> cblock(state->cb_mutex);
        if (state->failed || state->stopping) return -1;
      }
      std::lock_guard<std::mutex> slock(state->surface_mutex);
      if (window != state->output_window) {
        ANativeWindow* target = window;
        if (!target) {
          if (!state->placeholder) {
            state->placeholder = std::make_unique<AndroidSurface>();
          }
          target = state->placeholder ? state->placeholder->window : nullptr;
        }
        if (!target ||
            AMediaCodec_setOutputSurface(state->codec, target) != AMEDIA_OK) {
          std::lock_guard<std::mutex> cblock(state->cb_mutex);
          state->surface_rejected = window != nullptr;
          state->failed = true;
          state->input_cv.notify_all();
          return -1;
        }
        if (window) ANativeWindow_acquire(window);
        if (state->output_window) ANativeWindow_release(state->output_window);
        state->output_window = window;
        bound_cb = state->on_window_bound;
      }
      if (window) {
        if (consumed.load(std::memory_order_relaxed)) return -1;
        consumed.store(true, std::memory_order_release);
        if (AMediaCodec_releaseOutputBuffer(state->codec, index, true) !=
            AMEDIA_OK) {
          std::lock_guard<std::mutex> cblock(state->cb_mutex);
          state->surface_rejected = true;
          state->failed = true;
          state->input_cv.notify_all();
          return -1;
        }
      }
    }
    if (bound_cb) bound_cb(window);
    return 0;
  }
};

ParsedOutputFormat ParseOutputFormat(bool encoder, VideoCodecType type,
                                     AMediaFormat* f) {
  ParsedOutputFormat parsed;
  if (!f) return parsed;
  parsed.valid = true;
  if (encoder) {
    if (type == VideoCodecType::H264) {
      std::vector<uint8_t> csd;
      for (const char* key : {"csd-0", "csd-1"}) {
        void* data = nullptr;
        size_t size = 0;
        if (AMediaFormat_getBuffer(f, key, &data, &size)) {
          auto bytes = AnnexB(static_cast<uint8_t*>(data), size);
          csd.insert(csd.end(), bytes.begin(), bytes.end());
        }
      }
      if (!csd.empty()) {
        parsed.has_csd = true;
        parsed.csd = std::move(csd);
      }
    } else {
      void* data = nullptr;
      size_t size = 0;
      if (AMediaFormat_getBuffer(f, "csd-0", &data, &size)) {
        parsed.has_csd = true;
        parsed.csd = Av1Config(static_cast<uint8_t*>(data), size);
      }
    }
    return parsed;
  }
  parsed.width = OptionalField(f, "width");
  parsed.height = OptionalField(f, "height");
  parsed.stride = OptionalField(f, "stride");
  parsed.slice_height = OptionalField(f, "slice-height");
  parsed.color = OptionalField(f, "color-format");
  parsed.crop_left = Field(f, "crop-left", 0);
  parsed.crop_top = Field(f, "crop-top", 0);
  parsed.crop_right = OptionalField(f, "crop-right");
  parsed.crop_bottom = OptionalField(f, "crop-bottom");
  // API 26/27 have no NDK rectangle accessor. Keep the parsed SPS dimensions
  // there; resolve the API 28 accessor without raising the library's min API.
  using GetRect = bool (*)(AMediaFormat*, const char*, int32_t*, int32_t*,
                           int32_t*, int32_t*);
  static const auto get_rect =
      reinterpret_cast<GetRect>(dlsym(RTLD_DEFAULT, "AMediaFormat_getRect"));
  if (get_rect &&
      get_rect(f, "crop", &parsed.rect_left, &parsed.rect_top,
               &parsed.rect_right, &parsed.rect_bottom)) {
    parsed.has_crop_rect = true;
  }
  if (const char* text = AMediaFormat_toString(f)) {
    parsed.description = text;
  }
  return parsed;
}

void ApplyParsedOutputFormatLocked(AndroidCodecState& s,
                                   const ParsedOutputFormat& parsed) {
  if (!parsed.valid) {
    s.failed = true;
    s.input_cv.notify_all();
    return;
  }
  if (s.encoder) {
    if (parsed.has_csd) s.csd = parsed.csd;
    return;
  }
  if (parsed.width) s.width = *parsed.width;
  if (parsed.height) s.height = *parsed.height;
  s.stride = parsed.stride.value_or(s.width);
  s.slice_height = parsed.slice_height.value_or(s.height);
  if (s.slice_height == 0) s.slice_height = s.height;
  if (parsed.color) s.color = *parsed.color;
  s.crop_left = parsed.crop_left;
  s.crop_top = parsed.crop_top;
  if (parsed.crop_right) s.crop_right = *parsed.crop_right;
  if (parsed.crop_bottom) s.crop_bottom = *parsed.crop_bottom;
  if (parsed.has_crop_rect) {
    s.crop_left = parsed.rect_left;
    s.crop_top = parsed.rect_top;
    s.crop_right = parsed.rect_right;
    s.crop_bottom = parsed.rect_bottom;
  }
}

void ReadOutputFormat(AndroidCodecState& s) {
  // Caller holds shared_lock(s.codec_lifecycle_mutex) and does NOT hold cb_mutex.
  Format f(AMediaCodec_getOutputFormat(s.codec), AMediaFormat_delete);
  const auto parsed = ParseOutputFormat(s.encoder, s.type, f.get());
  {
    std::lock_guard<std::mutex> lock(s.cb_mutex);
    ApplyParsedOutputFormatLocked(s, parsed);
  }
  if (!s.encoder && parsed.valid) {
    LOG_INFO("MediaCodec [{}] output: {}", s.name, parsed.description);
  }
}

void OnAsyncInputAvailable(AMediaCodec*, void* userdata, int32_t index) {
  auto* s = static_cast<AndroidCodecState*>(userdata);
  if (!s || index < 0) return;
  std::lock_guard<std::mutex> lock(s->cb_mutex);
  if (s->stopping || s->failed) return;
  s->async_inputs.push_back(index);
  s->input_cv.notify_one();
}

void OnAsyncOutputAvailable(AMediaCodec*, void* userdata, int32_t index,
                            AMediaCodecBufferInfo* buffer_info) {
  auto* s = static_cast<AndroidCodecState*>(userdata);
  if (!s || index < 0 || !buffer_info) return;
  std::function<void()> notify;
  {
    std::lock_guard<std::mutex> lock(s->cb_mutex);
    if (s->stopping || s->failed) return;
    AsyncOutputItem item;
    item.kind = AsyncOutputItem::Kind::Buffer;
    item.index = index;
    item.info = *buffer_info;
    s->async_outputs.push_back(std::move(item));
    notify = s->on_async_event;
  }
  if (notify) notify();
}

void OnAsyncFormatChanged(AMediaCodec*, void* userdata, AMediaFormat* format) {
  auto* s = static_cast<AndroidCodecState*>(userdata);
  if (!s) return;
  // Parse format fields outside cb_mutex and enqueue in strict FIFO order with
  // async_outputs so pending buffers keep their matching format metadata.
  ParsedOutputFormat parsed = ParseOutputFormat(s->encoder, s->type, format);
  std::function<void()> notify;
  {
    std::lock_guard<std::mutex> lock(s->cb_mutex);
    if (s->stopping || s->failed) return;
    AsyncOutputItem item;
    item.kind = AsyncOutputItem::Kind::FormatChanged;
    item.format = std::move(parsed);
    s->async_outputs.push_back(std::move(item));
    notify = s->on_async_event;
  }
  if (notify) notify();
}

void OnAsyncError(AMediaCodec*, void* userdata,
                  [[maybe_unused]] media_status_t error,
                  [[maybe_unused]] int32_t action_code,
                  [[maybe_unused]] const char* detail) {
  auto* s = static_cast<AndroidCodecState*>(userdata);
  if (!s) return;
  std::function<void()> notify;
  bool should_log = false;
  {
    std::lock_guard<std::mutex> lock(s->cb_mutex);
    if (s->stopping) return;
    s->failed = true;
    s->input_cv.notify_all();
    notify = s->on_async_event;
    should_log = true;
  }
  if (should_log) {
    LOG_WARN("MediaCodec [{}] async error={} action={} detail={}", s->name,
             static_cast<int>(error), action_code, detail ? detail : "");
  }
  if (notify) notify();
}

// Returns a callback to run without any codec locks. A retained Surface token
// pins the codec state, but Stop() invalidates it before reusing the Surface.
std::function<void()> DrainOne(const std::shared_ptr<AndroidCodecState>& state,
                               const std::shared_ptr<SystemClock>& clock) {
  std::shared_lock<std::shared_mutex> lifecycle_lock(
      state->codec_lifecycle_mutex);
  auto& s = *state;
  if (!s.codec || !s.started) return {};

  AMediaCodecBufferInfo info{};
  ssize_t index = AMEDIACODEC_INFO_TRY_AGAIN_LATER;
  if (s.async_mode) {
    bool format_event = false;
    ParsedOutputFormat parsed_format;
    {
      std::lock_guard<std::mutex> lock(s.cb_mutex);
      if (s.failed || s.stopping) return {};
      if (!s.async_outputs.empty()) {
        auto item = std::move(s.async_outputs.front());
        s.async_outputs.pop_front();
        if (item.kind == AsyncOutputItem::Kind::FormatChanged) {
          ApplyParsedOutputFormatLocked(s, item.format);
          parsed_format = std::move(item.format);
          format_event = true;
        } else {
          index = item.index;
          info = item.info;
        }
      }
    }
    if (format_event) {
      if (!s.encoder && parsed_format.valid) {
        LOG_INFO("MediaCodec [{}] output: {}", s.name,
                 parsed_format.description);
      }
      return [] {};
    }
  } else {
    {
      std::lock_guard<std::mutex> lock(s.cb_mutex);
      if (s.failed || s.stopping) return {};
    }
    index = AMediaCodec_dequeueOutputBuffer(s.codec, &info, 0);
  }
  if (index == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) {
    ReadOutputFormat(s);
    return [] {};
  }
  if (index == AMEDIACODEC_INFO_OUTPUT_BUFFERS_CHANGED) return [] {};
  if (index < 0) {
    bool watchdog_tripped = false;
    [[maybe_unused]] size_t pending_count = 0;
    [[maybe_unused]] bool first_output = false;
    [[maybe_unused]] int64_t oldest_age_us = 0;
    {
      std::lock_guard<std::mutex> lock(s.cb_mutex);
      if (s.failed || s.stopping) return {};
      if (index != AMEDIACODEC_INFO_TRY_AGAIN_LATER) {
        s.failed = true;
        s.input_cv.notify_all();
        return {};
      }
      // Enforce the 2-second stall watchdog on all non-reordering streams AND on
      // HEVC until its first decoded frame is observed, so a broken driver cannot
      // spin forever on a black screen.
      if (!s.pending.empty()) {
        oldest_age_us =
            clock->CurrentTimeUs() - s.pending.begin()->second.submitted;
        if (IsAndroidOutputWatchdogTripped(s.pending.size(),
                                           s.MayReorderPictures(),
                                           s.first_output_seen, oldest_age_us)) {
          pending_count = s.pending.size();
          first_output = s.first_output_seen;
          s.failed = true;
          s.input_cv.notify_all();
          watchdog_tripped = true;
        }
      }
    }
    if (watchdog_tripped) {
      LOG_WARN(
          "MediaCodec [{}] output watchdog tripped (pending={}, "
          "first_output={}, oldest_age_ms={}, async={})",
          s.name, pending_count, first_output, oldest_age_us / 1000,
          s.async_mode);
    }
    return {};
  }
  auto mark_failed = [&] {
    std::lock_guard<std::mutex> lock(s.cb_mutex);
    s.failed = true;
    s.input_cv.notify_all();
  };
  auto discard = [&] {
    if (AMediaCodec_releaseOutputBuffer(s.codec, index, false) != AMEDIA_OK) {
      mark_failed();
    }
  };
  size_t capacity = 0;
  uint8_t* buffer =
      s.surface_output ? nullptr
                       : AMediaCodec_getOutputBuffer(s.codec, index, &capacity);
  if (!s.surface_output &&
      (!buffer || info.offset < 0 || info.size < 0 ||
       size_t(info.offset) > capacity ||
       size_t(info.size) > capacity - size_t(info.offset))) {
    discard();
    mark_failed();
    return {};
  }
  if (info.flags & AMEDIACODEC_BUFFER_FLAG_CODEC_CONFIG) {
    if (s.encoder && info.size) {
      auto* p = buffer + info.offset;
      auto parsed_csd = s.type == VideoCodecType::H264
                            ? AnnexB(p, info.size)
                            : Av1Config(p, info.size);
      {
        std::lock_guard<std::mutex> lock(s.cb_mutex);
        s.csd = std::move(parsed_csd);
      }
    }
    discard();
    return [] {};
  }
  bool stopped_or_failed = false;
  bool found_pending = false;
  Pending metadata;
  std::vector<Pending> pruned_pending;
  int width = 0, height = 0, stride = 0, slice_height = 0, color = 0;
  int crop_left = 0, crop_top = 0, crop_right = 0, crop_bottom = 0;
  std::vector<uint8_t> csd;
  {
    std::lock_guard<std::mutex> lock(s.cb_mutex);
    if (s.failed || s.stopping) {
      stopped_or_failed = true;
    } else {
      auto found = s.pending.find(info.presentationTimeUs);
      if (found != s.pending.end()) {
        found_pending = true;
        metadata = std::move(found->second);
        if (!s.MayReorderPictures()) {
          // Non-reordering streams emit output in monotonic PTS order. Prune any
          // older orphan entries (e.g. dropped or non-display input frames) so they
          // cannot linger and trip the 2s stall timeout on a healthy decoder.
          for (auto it = s.pending.begin(); it != found; ++it) {
            pruned_pending.push_back(std::move(it->second));
          }
          s.pending.erase(s.pending.begin(), std::next(found));
        } else {
          s.pending.erase(found);
          const int64_t now_us = clock->CurrentTimeUs();
          while (!s.pending.empty() &&
                 s.pending.begin()->first < info.presentationTimeUs &&
                 now_us - s.pending.begin()->second.submitted >
                     kOutputTimeoutUs) {
            pruned_pending.push_back(std::move(s.pending.begin()->second));
            s.pending.erase(s.pending.begin());
          }
        }
        width = s.width;
        height = s.height;
        stride = s.stride;
        slice_height = s.slice_height;
        color = s.color;
        crop_left = s.crop_left;
        crop_top = s.crop_top;
        crop_right = s.crop_right;
        crop_bottom = s.crop_bottom;
        if (s.encoder) csd = s.csd;
      }
    }
  }
  pruned_pending.clear();
  if (stopped_or_failed) {
    discard();
    return {};
  }
  if (!found_pending) {
    discard();
    return [] {};
  }
  if (s.encoder) {
    auto* p = buffer + info.offset;
    auto bytes = s.type == VideoCodecType::H264
                     ? AnnexB(p, info.size)
                     : std::vector<uint8_t>(p, p + info.size);
    const bool key = (info.flags & 1 /* BUFFER_FLAG_KEY_FRAME, API 21 */) != 0;
    if (key && !csd.empty())
      bytes.insert(bytes.begin(), csd.begin(), csd.end());
    discard();
    if (bytes.empty()) {
      mark_failed();
      return {};
    }
    if (key && s.type == VideoCodecType::H264) {
      H264BitstreamParser parser;
      parser.ParseBitstream(bytes.data(), bytes.size());
      int parsed_w = 0, parsed_h = 0;
      if (!parser.GetResolution(&parsed_w, &parsed_h) || parsed_w != width ||
          parsed_h != height) {
        mark_failed();
        return {};
      }
    }
    if (key && s.type == VideoCodecType::AV1) {
      Dav1dSequenceHeader header{};
      if (dav1d_parse_sequence_header(&header, bytes.data(), bytes.size()) !=
          0) {
        mark_failed();
        return {};
      }
    }
    {
      std::lock_guard<std::mutex> lock(s.cb_mutex);
      s.first_output_seen = true;
    }
    EncodedFrame frame(bytes.data(), bytes.size(), width, height);
    frame.SetCapturedTimestamp(metadata.captured);
    frame.SetEncodedTimestamp(clock->CurrentTimeUs());
    frame.SetEncodedWidth(width);
    frame.SetEncodedHeight(height);
    frame.SetFrameType(key ? kVideoFrameKey : kVideoFrameDelta);
    return [metadata = std::move(metadata), frame = std::move(frame)] {
      if (metadata.encoded) metadata.encoded(frame);
    };
  }
  const int w = crop_right - crop_left + 1, h = crop_bottom - crop_top + 1;
  if (!AndroidMediaCodec::IsValidSize(w, h) || crop_left < 0 || crop_top < 0 ||
      (crop_left & 1) || (crop_top & 1) || crop_right >= width ||
      crop_bottom >= height) {
    discard();
    mark_failed();
    return {};
  }
  DecodedFrame frame;
  frame.SetWidth(w);
  frame.SetHeight(h);
  frame.SetDecodedWidth(w);
  frame.SetDecodedHeight(h);
  frame.SetCapturedTimestamp(metadata.captured);
  frame.SetReceivedTimestamp(metadata.received);
  frame.SetDecodedTimestamp(clock->CurrentTimeUs());
  frame.SetSize(size_t(w) * h * 3 / 2);
  if (s.surface_output) {
    {
      std::lock_guard<std::mutex> lock(s.cb_mutex);
      s.first_output_seen = true;
    }
    auto* token = new SurfaceBuffer(state, index, w, h);
    std::shared_ptr<SurfaceBuffer> owner(
        token, [](SurfaceBuffer* b) { b->descriptor.release(b); });
    return [metadata = std::move(metadata), frame,
            owner = std::move(owner)]() mutable {
      frame.SetNativeFrame(&owner->descriptor);
      if (metadata.decoded) metadata.decoded(&frame);
    };
  }
  if ((color != 19 && color != 21) || stride < width || stride > 16384 ||
      slice_height < height || slice_height > 16384 || (stride & 1) ||
      (slice_height & 1) ||
      size_t(stride) * slice_height * 3 / 2 > size_t(info.size)) {
    discard();
    mark_failed();
    return {};
  }
  std::vector<uint8_t> nv12(frame.Size());
  auto* base = buffer + info.offset;
  auto* y = base + size_t(crop_top) * stride + crop_left;
  auto* chroma = base + size_t(stride) * slice_height;
  int status = 0;
  if (color == 21) {
    status = libyuv::NV12Copy(
        y, stride, chroma + size_t(crop_top / 2) * stride + crop_left, stride,
        nv12.data(), w, nv12.data() + size_t(w) * h, w, w, h);
  } else {
    auto* u = chroma + size_t(crop_top / 2) * (stride / 2) + crop_left / 2;
    auto* v = u + size_t(stride / 2) * (slice_height / 2);
    status = libyuv::I420ToNV12(y, stride, u, stride / 2, v, stride / 2,
                                nv12.data(), w, nv12.data() + size_t(w) * h, w,
                                w, h);
  }
  discard();
  if (status) {
    mark_failed();
    return {};
  }
  {
    std::lock_guard<std::mutex> lock(s.cb_mutex);
    s.first_output_seen = true;
  }
  frame.UpdateBuffer(nv12.data(), nv12.size());
  return [metadata = std::move(metadata), frame = std::move(frame)] {
    if (metadata.decoded) metadata.decoded(&frame);
  };
}
}  // namespace

AndroidMediaCodec::AndroidMediaCodec(std::shared_ptr<SystemClock> clock,
                                     VideoCodecType type, Mode mode,
                                     bool native_output,
                                     ANativeWindow* output_window)
    : clock_(std::move(clock)),
      type_(type),
      encoder_(mode == Mode::Encoder),
      native_output_(native_output),
      wake_signal_(std::make_shared<AndroidDrainWakeSignal>()),
      output_window_slot_(std::make_shared<AndroidOutputWindowSlot>()) {
  if (output_window) {
    output_window_slot_->Set(output_window);
  }
}
AndroidMediaCodec::~AndroidMediaCodec() {
  std::shared_ptr<AndroidCodecState> old_state;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    stopping_ = true;
    ++stop_generation_;
    old_state = std::move(state_);
  }
  if (wake_signal_) wake_signal_->RequestStop();
  if (drain_thread_.joinable()) drain_thread_.join();
  if (old_state) {
    old_state->Stop();
  }
  if (output_window_slot_) {
    output_window_slot_->Set(nullptr);
    output_window_slot_.reset();
  }
}
void AndroidMediaCodec::SetOutputWindow(ANativeWindow* output_window) {
  RememberOutputWindow(output_window);
}
void AndroidMediaCodec::RememberOutputWindow(ANativeWindow* window) {
  if (output_window_slot_) {
    output_window_slot_->Set(window);
  }
}
ANativeWindow* AndroidMediaCodec::AcquireBoundOutputWindowLocked() const {
  if (output_window_slot_) {
    if (ANativeWindow* bound = output_window_slot_->Acquire()) {
      return bound;
    }
  }
  return android::AcquirePreferredOutputWindow();
}
int64_t AndroidMediaCodec::NextPts() {
  const int64_t now = clock_->CurrentTimeUs();
  int64_t prev = next_pts_.load(std::memory_order_relaxed);
  for (;;) {
    const int64_t candidate = std::max(prev + 1, now);
    if (next_pts_.compare_exchange_weak(prev, candidate,
                                        std::memory_order_acq_rel,
                                        std::memory_order_relaxed)) {
      return candidate;
    }
  }
}
bool AndroidMediaCodec::FinalizeStoppedState(
    std::shared_ptr<AndroidCodecState> old_state,
    bool count_failure_for_degrade, bool force_failure) {
  if (!old_state) return false;
  // Always invoke AMediaCodec_stop()/AMediaCodec_delete() outside mutex_ so
  // NDK's MediaCodec_looper thread can never deadlock against AndroidMediaCodec.
  old_state->Stop();
  bool surface_rejected = false;
  bool failed = false;
  [[maybe_unused]] bool first_output_seen = false;
  bool actual_async = false;
  bool actual_low_latency = false;
  bool actual_surface = false;
  std::string name;
  {
    std::lock_guard<std::mutex> codec_lock(old_state->cb_mutex);
    surface_rejected = old_state->surface_rejected;
    failed = old_state->failed;
    first_output_seen = old_state->first_output_seen;
  }
  actual_async = old_state->async_mode;
  actual_low_latency = old_state->low_latency_applied;
  actual_surface = old_state->surface_output;
  name = old_state->name;
  if (surface_rejected) {
    RememberOutputWindow(nullptr);
  }
  if (encoder_) return false;
  std::lock_guard<std::mutex> lock(mutex_);
  if (surface_rejected && type_ == VideoCodecType::H265) {
    prefer_buffer_output_ = true;
    LOG_WARN("MediaCodec [{}] rejected display Surface, trying HEVC buffer output",
             name);
  }
  if (!count_failure_for_degrade ||
      (!failed && !surface_rejected && !force_failure)) {
    return false;
  }
  const auto prev_level = runtime_degrade_level_;
  const auto next_level = AdvanceAndroidDecoderRuntimeDegradeLevel(
      prev_level, actual_async, actual_low_latency, actual_surface,
      surface_rejected);
  if (next_level == prev_level) return false;
  runtime_degrade_level_ = next_level;
  if (next_level == AndroidDecoderRuntimeDegradeLevel::kByteBufferSync) {
    prefer_buffer_output_ = true;
  }
  LOG_WARN(
      "MediaCodec [{}] runtime failure (first_output={}, async={}, "
      "low_latency={}, surface={}, surface_rejected={}); degrading decoder "
      "level {} -> {}",
      name, first_output_seen, actual_async, actual_low_latency, actual_surface,
      surface_rejected, static_cast<int>(prev_level),
      static_cast<int>(next_level));
  return true;
}
void AndroidMediaCodec::StopCodecLocked(std::unique_lock<std::mutex>& lock,
                                        bool count_failure_for_degrade) {
  auto old_state = std::move(state_);
  consecutive_input_timeouts_ = 0;
  if (!old_state) return;
  lock.unlock();
  FinalizeStoppedState(std::move(old_state), count_failure_for_degrade,
                       /*force_failure=*/false);
  lock.lock();
}
void AndroidMediaCodec::Stop() {
  std::shared_ptr<AndroidCodecState> old_state;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    ++stop_generation_;
    consecutive_input_timeouts_ = 0;
    old_state = std::move(state_);
  }
  FinalizeStoppedState(std::move(old_state), /*count_failure_for_degrade=*/true,
                       /*force_failure=*/false);
}
bool AndroidMediaCodec::StopAndTryDegrade(bool force_failure) {
  std::shared_ptr<AndroidCodecState> old_state;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    ++stop_generation_;
    consecutive_input_timeouts_ = 0;
    old_state = std::move(state_);
  }
  return FinalizeStoppedState(std::move(old_state),
                              /*count_failure_for_degrade=*/true,
                              force_failure);
}
bool AndroidMediaCodec::IsValidSize(int w, int h) {
  return w > 0 && h > 0 && w <= 8192 && h <= 8192 && !(w & 1) && !(h & 1) &&
         int64_t(w) * h <= 33554432;
}
int AndroidMediaCodec::InitDecoder() {
  std::lock_guard<std::mutex> lock(mutex_);
  if (encoder_ || drain_thread_.joinable()) return -1;
  if (FindAndroidCodecs(type_, false).empty()) return -1;
  drain_thread_ = std::thread(&AndroidMediaCodec::DrainLoop, this);
  return 0;
}
int AndroidMediaCodec::InitEncoder(const MediaCodecConfig& config) {
  std::unique_lock<std::mutex> lock(mutex_);
  if (!encoder_) return -1;
  config_ = config;
  config_.init_bitrate =
      ClampEncoderTargetBitrate(config.init_bitrate, config.max_bitrate);
  if ((!state_ || width_ != config.init_width || height_ != config.init_height) &&
      !ConfigureLocked(lock, config.init_width, config.init_height))
    return -1;
  if (!drain_thread_.joinable())
    drain_thread_ = std::thread(&AndroidMediaCodec::DrainLoop, this);
  return 0;
}
bool AndroidMediaCodec::ConfigureLocked(std::unique_lock<std::mutex>& lock,
                                        int w, int h) {
  StopCodecLocked(lock, /*count_failure_for_degrade=*/true);
  if (stopping_ || !AndroidMediaCodec::IsValidSize(w, h)) return false;

  const uint64_t gen = stop_generation_;
  const MediaCodecConfig config_snapshot = config_;
  const bool want_10bit =
      !encoder_ && type_ == VideoCodecType::H265 && hevc_config_.bit_depth > 8;
  const std::vector<uint8_t> hevc_csd =
      (!encoder_ && type_ == VideoCodecType::H265) ? hevc_config_.CodecData()
                                                   : std::vector<uint8_t>{};
  const auto degrade_level = runtime_degrade_level_;
  const auto runtime_plan = ResolveAndroidDecoderRuntimePlan(degrade_level);
  const bool prefer_buffer =
      prefer_buffer_output_ || runtime_plan.prefer_buffer_output;

  // Release mutex_ across MediaCodecList JNI probing and AMediaCodec
  // create/configure/start/stop so NDK threads and DrainLoop are never blocked.
  lock.unlock();

  std::shared_ptr<AndroidCodecState> selected;
  bool selected_surface = false;
  auto codecs = FindAndroidCodecs(type_, encoder_, w, h);
  if (!encoder_ && codecs.size() > 1) {
    std::stable_sort(
        codecs.begin(), codecs.end(),
        [want_10bit](const AndroidCodecInfo& a, const AndroidCodecInfo& b) {
          return ComputeAndroidDecoderPriorityScore(
                     a.name, a.low_latency, a.supports_10bit, want_10bit) >
                 ComputeAndroidDecoderPriorityScore(
                     b.name, b.low_latency, b.supports_10bit, want_10bit);
        });
  }
  auto try_output = [&](bool surface) -> bool {
    for (const auto& info : codecs) {
      if (!encoder_ && !surface && !info.color) continue;
      if (encoder_ && config_snapshot.UseDesktopRealtimeRateControl()) {
        if (auto s = ConfigureCandidateUnlocked(info, w, h, true, false,
                                                config_snapshot, hevc_csd,
                                                runtime_plan)) {
          selected = std::move(s);
          selected_surface = false;
          return true;
        }
      }
      // A vendor codec can reject CBR for a particular profile or size.
      if (auto s = ConfigureCandidateUnlocked(info, w, h, false, surface,
                                              config_snapshot, hevc_csd,
                                              runtime_plan)) {
        selected = std::move(s);
        selected_surface = surface;
        return true;
      }
    }
    return false;
  };
  const bool native = !encoder_ && native_output_;
  const bool surface_first = native && !prefer_buffer;
  bool ok = try_output(surface_first);
  if (!ok && native && type_ == VideoCodecType::H265) {
    // HEVC has no software decoder. The same hardware component may still
    // expose usable I420/NV12 buffers when its Surface path is unavailable.
    ok = try_output(!surface_first);
  }

  lock.lock();
  if (!ok || !selected) return false;
  if (stopping_ || stop_generation_ != gen) {
    lock.unlock();
    selected->Stop();
    lock.lock();
    return false;
  }

  [[maybe_unused]] const std::string selected_name = selected->name;
  [[maybe_unused]] const bool async_active = selected->async_mode;
  [[maybe_unused]] const bool low_latency_active =
      selected->low_latency_applied;
  [[maybe_unused]] const bool direct_surface = selected->direct_surface_bound;
  width_ = w;
  height_ = h;
  consecutive_input_timeouts_ = 0;
  state_ = std::move(selected);
  (void)selected_surface;
  LOG_INFO(
      "Using MediaCodec [{}] {}x{}{} (async={}, low_latency={}, "
      "direct_surface={}, degrade_level={})",
      selected_name, w, h,
      selected_surface ? " Surface output" : " ByteBuffer output", async_active,
      low_latency_active, direct_surface, static_cast<int>(degrade_level));
  return true;
}

std::shared_ptr<AndroidCodecState> AndroidMediaCodec::ConfigureCandidateUnlocked(
    const AndroidCodecInfo& info, int w, int h, bool request_cbr,
    bool surface_output, const MediaCodecConfig& config_snapshot,
    const std::vector<uint8_t>& hevc_csd,
    const AndroidDecoderRuntimePlan& runtime_plan) {
  auto make_state = [&](ANativeWindow* direct_window)
      -> std::shared_ptr<AndroidCodecState> {
    auto s = std::make_shared<AndroidCodecState>();
    s->encoder = encoder_;
    s->surface_output = surface_output;
    s->type = type_;
    s->name = info.name;
    s->width = w;
    s->height = h;
    s->stride = w;
    s->slice_height = h;
    s->crop_right = w - 1;
    s->crop_bottom = h - 1;
    s->color = info.color;
    std::weak_ptr<AndroidOutputWindowSlot> weak_window_slot =
        output_window_slot_;
    s->on_window_bound = [weak_window_slot = std::move(weak_window_slot)](
                             ANativeWindow* bound) {
      if (auto slot = weak_window_slot.lock()) {
        slot->Set(bound);
      }
    };
    // Never capture raw `this` or acquire AndroidMediaCodec::mutex_ on NDK's
    // MediaCodec_looper thread. Wake DrainLoop via the leaf wake signal only.
    std::weak_ptr<AndroidDrainWakeSignal> weak_wake = wake_signal_;
    s->on_async_event = [weak_wake = std::move(weak_wake)]() {
      if (auto wake = weak_wake.lock()) {
        wake->NotifyAsyncEvent();
      }
    };
    if (!encoder_ && surface_output) {
      if (direct_window) {
        ANativeWindow_acquire(direct_window);
        s->output_window = direct_window;
        s->direct_surface_bound = true;
      } else {
        s->placeholder = std::make_unique<AndroidSurface>();
        if (!s->placeholder->window) return nullptr;
      }
    }
    return s;
  };

  auto try_open_and_start =
      [&](const std::shared_ptr<AndroidCodecState>& s,
          const AndroidDecoderConfigureTier* decoder_tier,
          bool enable_async) -> bool {
    s->codec = AMediaCodec_createCodecByName(info.name.c_str());
    if (!s->codec) return false;
    s->async_mode = false;
    s->low_latency_applied =
        decoder_tier != nullptr &&
        (decoder_tier->enable_standard_low_latency ||
         decoder_tier->operating_rate > 0 ||
         !decoder_tier->vendor_keys.empty());
    if (enable_async) {
      if (auto set_async = ResolveSetAsyncNotifyCallback()) {
        AsyncNotifyCallbackAbi cb{
            &OnAsyncInputAvailable,
            &OnAsyncOutputAvailable,
            &OnAsyncFormatChanged,
            &OnAsyncError,
        };
        if (set_async(s->codec, cb, s.get()) == AMEDIA_OK) {
          s->async_mode = true;
        }
      }
    }
    auto f = NewFormat();
    AMediaFormat_setString(f.get(), "mime", VideoCodecMime(type_));
    AMediaFormat_setInt32(f.get(), "width", w);
    AMediaFormat_setInt32(f.get(), "height", h);
    AMediaFormat_setInt32(f.get(), "priority", 0);  // Real-time.
    if (encoder_) {
      AMediaFormat_setInt32(f.get(), "color-format", info.color);
      AMediaFormat_setInt32(f.get(), "bitrate", config_snapshot.init_bitrate);
      if (request_cbr) {
        // MediaCodecInfo.EncoderCapabilities.BITRATE_MODE_CBR (API 21).
        AMediaFormat_setInt32(f.get(), "bitrate-mode", 2);
      }
      AMediaFormat_setInt32(f.get(), "frame-rate",
                            std::max(1, config_snapshot.max_frame_rate));
      AMediaFormat_setInt32(
          f.get(), "i-frame-interval",
          std::max(1, config_snapshot.key_frame_interval /
                          std::max(1, config_snapshot.max_frame_rate)));
      AMediaFormat_setInt32(f.get(), "max-bframes", 0);
      if (type_ == VideoCodecType::H264) {
        AMediaFormat_setInt32(f.get(), "profile", 1);  // Baseline, no B frames.
        AMediaFormat_setInt32(f.get(), "level", info.avc_level);
      }
      AMediaFormat_setInt32(f.get(), "stride", w);
      AMediaFormat_setInt32(f.get(), "slice-height", h);
    } else {
      if (type_ == VideoCodecType::H265 && !hevc_csd.empty()) {
        AMediaFormat_setBuffer(f.get(), "csd-0", hevc_csd.data(),
                               hevc_csd.size());
      }
      AMediaFormat_setInt32(f.get(), "max-input-size", 8 * 1024 * 1024);
      if (decoder_tier) {
        if (decoder_tier->enable_standard_low_latency) {
          AMediaFormat_setInt32(f.get(), "low-latency", 1);
        }
        for (const auto& kv : decoder_tier->vendor_keys) {
          if (kv.key) AMediaFormat_setInt32(f.get(), kv.key, kv.value);
        }
        if (decoder_tier->operating_rate > 0) {
          AMediaFormat_setInt32(f.get(), "operating-rate",
                                decoder_tier->operating_rate);
        }
      }
      if (!s->surface_output) {
        AMediaFormat_setInt32(f.get(), "color-format", info.color);
      }
    }
    ANativeWindow* window =
        s->output_window ? s->output_window
                         : (s->placeholder ? s->placeholder->window : nullptr);
    const bool ok =
        AMediaCodec_configure(
            s->codec, f.get(), window, nullptr,
            encoder_ ? AMEDIACODEC_CONFIGURE_FLAG_ENCODE : 0) == AMEDIA_OK &&
        AMediaCodec_start(s->codec) == AMEDIA_OK;
    if (!ok) {
      s->Stop();
      return false;
    }
    {
      std::unique_lock<std::shared_mutex> lifecycle_lock(
          s->codec_lifecycle_mutex);
      s->started = true;
    }
    bool early_failed = false;
    {
      std::lock_guard<std::mutex> codec_lock(s->cb_mutex);
      early_failed = s->failed || s->stopping;
      s->running = !early_failed;
    }
    if (early_failed) {
      s->Stop();
      return false;
    }
    return true;
  };

  std::shared_ptr<AndroidCodecState> selected;
  if (encoder_) {
    auto s = make_state(nullptr);
    if (!s || !try_open_and_start(s, nullptr, true)) {
      s = make_state(nullptr);
      if (!s || !try_open_and_start(s, nullptr, false)) return nullptr;
    }
    selected = std::move(s);
  } else {
    ANativeWindow* direct_window =
        surface_output ? AcquireBoundOutputWindowLocked() : nullptr;
    const auto tiers =
        runtime_plan.allow_low_latency
            ? BuildAndroidDecoderLowLatencyWaterfall(info.name,
                                                     info.low_latency)
            : std::vector<AndroidDecoderConfigureTier>{{false, 0, {}}};
    auto attempt_with_window = [&](ANativeWindow* win) -> bool {
      for (const auto& tier : tiers) {
        // Prefer API>=28 async callbacks when runtime_plan allows it; fall back
        // to sync mode if a vendor codec rejects async setup or degraded.
        if (runtime_plan.allow_async && ResolveSetAsyncNotifyCallback()) {
          auto s = make_state(win);
          if (!s) return false;
          if (try_open_and_start(s, &tier, true)) {
            selected = std::move(s);
            return true;
          }
        }
        auto s = make_state(win);
        if (!s) return false;
        if (try_open_and_start(s, &tier, false)) {
          selected = std::move(s);
          return true;
        }
      }
      return false;
    };
    bool ok = false;
    if (direct_window) {
      ok = attempt_with_window(direct_window);
      if (!ok) {
        LOG_WARN(
            "MediaCodec [{}] direct Surface configure failed; falling back to "
            "placeholder SurfaceTexture",
            info.name);
        RememberOutputWindow(nullptr);
      }
      ANativeWindow_release(direct_window);
    }
    if (!ok) {
      ok = attempt_with_window(nullptr);
    }
    if (!ok || !selected) return nullptr;
  }

  if (encoder_) {
    using GetInputFormat = AMediaFormat* (*)(AMediaCodec*);
    static const auto get_input_format = reinterpret_cast<GetInputFormat>(
        dlsym(RTLD_DEFAULT, "AMediaCodec_getInputFormat"));
    if (get_input_format) {
      Format input(get_input_format(selected->codec), AMediaFormat_delete);
      if (input) {
        std::lock_guard<std::mutex> codec_lock(selected->cb_mutex);
        selected->stride = Field(input.get(), "stride", w);
        selected->slice_height = Field(input.get(), "slice-height", h);
        if (!selected->slice_height) selected->slice_height = h;
        selected->color = Field(input.get(), "color-format", info.color);
      }
    }
    bool valid_encoder_layout = false;
    {
      std::lock_guard<std::mutex> codec_lock(selected->cb_mutex);
      valid_encoder_layout =
          (selected->color == 19 || selected->color == 21) &&
          selected->stride >= w && selected->slice_height >= h &&
          selected->stride <= 16384 && selected->slice_height <= 16384 &&
          !(selected->stride & 1) && !(selected->slice_height & 1);
    }
    if (!valid_encoder_layout) {
      selected->Stop();
      return nullptr;
    }
  }
  return selected;
}

void AndroidMediaCodec::DrainLoop() {
  for (;;) {
    const uint64_t sequence =
        wake_signal_->input_sequence.load(std::memory_order_acquire);
    const uint64_t async_sequence =
        wake_signal_->async_event_sequence.load(std::memory_order_acquire);
    std::shared_ptr<AndroidCodecState> state;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (stopping_) return;
      state = state_;
    }
    if (state) {
      for (int i = 0; i < 32; ++i) {
        auto callback = DrainOne(state, clock_);
        if (!callback) break;
        callback();
      }
    }
    // In API>=28 async mode, onAsyncOutputAvailable wakes this loop immediately
    // with zero polling delay; use a coarse 100ms timeout while frames are
    // pending to enforce the 2s stall watchdog. In sync mode, keep 1ms.
    bool pending = false;
    bool async_mode = false;
    bool has_async_output = false;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (stopping_) return;
      if (state_) {
        std::lock_guard<std::mutex> codec_lock(state_->cb_mutex);
        async_mode = state_->async_mode;
        const bool runnable = !state_->failed && !state_->stopping &&
                              state_->running;
        has_async_output = runnable && !state_->async_outputs.empty();
        pending = runnable && !state_->pending.empty();
        // Keep polling an HEVC decoder until its first decoded frame arrives so
        // the 2s cold-start output watchdog fires promptly if the driver stalls.
        if (pending && state_->MayReorderPictures() &&
            state_->first_output_seen &&
            clock_->CurrentTimeUs() -
                    state_->pending.rbegin()->second.submitted >
                kOutputTimeoutUs)
          pending = false;
      }
    }
    if (has_async_output) continue;
    std::unique_lock<std::mutex> wake_lock(wake_signal_->mutex);
    auto changed = [&] {
      return wake_signal_->stopping ||
             sequence !=
                 wake_signal_->input_sequence.load(std::memory_order_acquire) ||
             async_sequence !=
                 wake_signal_->async_event_sequence.load(
                     std::memory_order_acquire);
    };
    if (pending) {
      wake_signal_->cv.wait_for(
          wake_lock,
          async_mode ? std::chrono::milliseconds(100)
                     : std::chrono::milliseconds(1),
          changed);
    } else {
      wake_signal_->cv.wait(wake_lock, changed);
    }
  }
}

AndroidMediaCodec::Result AndroidMediaCodec::Encode(
    const RawFrame& frame, std::function<int(const EncodedFrame&)> callback) {
  std::shared_ptr<AndroidCodecState> active_state;
  int active_w = 0, active_h = 0;
  {
    std::unique_lock<std::mutex> lock(mutex_);
    if (!encoder_ || !IsValidSize(frame.Width(), frame.Height()))
      return Result::InvalidInput;
    if ((!state_ || width_ != int(frame.Width()) ||
         height_ != int(frame.Height())) &&
        !ConfigureLocked(lock, frame.Width(), frame.Height())) {
      return Result::ConfigureFailed;
    }
    active_state = state_;
    active_w = width_;
    active_h = height_;
  }
  if (!active_state) return Result::CodecError;
  const size_t size = size_t(active_w) * active_h * 3 / 2;
  if (!frame.Buffer() || frame.Size() < size) return Result::InvalidInput;

  bool success = false;
  bool timed_out = false;
  bool codec_failed = false;
  auto& s = *active_state;
  ssize_t index = AMEDIACODEC_INFO_TRY_AGAIN_LATER;
  int stride = 0, slice_height = 0, color = 0;

  if (s.async_mode) {
    std::unique_lock<std::mutex> cb_lock(s.cb_mutex);
    stride = s.stride;
    slice_height = s.slice_height;
    color = s.color;
    if (s.failed || s.stopping) {
      codec_failed = s.failed;
    } else {
      const int64_t wait_ms = ComputeAndroidInputWaitMs(s.first_output_seen);
      if (s.async_inputs.empty()) {
        s.input_cv.wait_for(
            cb_lock, std::chrono::milliseconds(wait_ms), [&] {
              return !s.async_inputs.empty() || s.failed || s.stopping;
            });
      }
      if (s.failed || s.stopping) {
        codec_failed = s.failed;
      } else if (!s.async_inputs.empty()) {
        index = s.async_inputs.front();
        s.async_inputs.pop_front();
      } else {
        timed_out = true;
      }
    }
  }

  if (!codec_failed && !timed_out) {
    std::shared_lock<std::shared_mutex> lifecycle_lock(s.codec_lifecycle_mutex);
    if (!s.codec || !s.started) {
      std::lock_guard<std::mutex> cb_lock(s.cb_mutex);
      codec_failed = s.failed;
    } else {
      if (!s.async_mode) {
        int64_t wait_ms = 0;
        {
          std::lock_guard<std::mutex> cb_lock(s.cb_mutex);
          stride = s.stride;
          slice_height = s.slice_height;
          color = s.color;
          if (s.failed || s.stopping) {
            codec_failed = s.failed;
          } else {
            wait_ms = ComputeAndroidInputWaitMs(s.first_output_seen);
          }
        }
        if (!codec_failed && wait_ms > 0) {
          int64_t remaining_ms = wait_ms;
          while (remaining_ms > 0) {
            {
              std::lock_guard<std::mutex> cb_lock(s.cb_mutex);
              if (s.failed || s.stopping) {
                codec_failed = s.failed;
                break;
              }
            }
            const int64_t slice_ms = std::min<int64_t>(remaining_ms, 20);
            index = AMediaCodec_dequeueInputBuffer(s.codec, slice_ms * 1000);
            if (index != AMEDIACODEC_INFO_TRY_AGAIN_LATER) break;
            remaining_ms -= slice_ms;
          }
          if (!codec_failed) {
            if (index == AMEDIACODEC_INFO_TRY_AGAIN_LATER) {
              timed_out = true;
            } else if (index < 0) {
              std::lock_guard<std::mutex> cb_lock(s.cb_mutex);
              s.failed = true;
              s.input_cv.notify_all();
              codec_failed = true;
            }
          }
        }
      }
      if (index >= 0) {
        size_t capacity = 0;
        auto* input = AMediaCodec_getInputBuffer(s.codec, index, &capacity);
        const size_t padded = size_t(stride) * slice_height * 3 / 2;
        if (input && capacity >= padded) {
          const size_t luma = size_t(stride) * slice_height;
          std::memset(input, 16, luma);
          std::memset(input + luma, 128, padded - luma);
          if (color == 21)
            libyuv::NV12Copy(frame.Buffer(), active_w,
                             frame.Buffer() + size_t(active_w) * active_h,
                             active_w, input, stride, input + luma, stride,
                             active_w, active_h);
          else
            libyuv::NV12ToI420(frame.Buffer(), active_w,
                               frame.Buffer() + size_t(active_w) * active_h,
                               active_w, input, stride, input + luma,
                               stride / 2, input + luma * 5 / 4, stride / 2,
                               active_w, active_h);
          const int64_t pts = NextPts();
          // Register pending metadata before AMediaCodec_queueInputBuffer so
          // a fast async output callback cannot race ahead of emplace().
          bool still_running = false;
          {
            std::lock_guard<std::mutex> cb_lock(s.cb_mutex);
            if (!s.failed && !s.stopping) {
              s.pending.emplace(pts, Pending{frame.CapturedTimestamp(),
                                             0,
                                             clock_->CurrentTimeUs(),
                                             callback,
                                             {}});
              still_running = true;
            } else {
              codec_failed = s.failed;
            }
          }
          if (still_running) {
            success = AMediaCodec_queueInputBuffer(s.codec, index, 0, padded,
                                                   pts, 0) == AMEDIA_OK;
            if (!success) {
              Pending failed_pending;
              {
                std::lock_guard<std::mutex> cb_lock(s.cb_mutex);
                auto it = s.pending.find(pts);
                if (it != s.pending.end()) {
                  failed_pending = std::move(it->second);
                  s.pending.erase(it);
                }
                s.failed = true;
                s.input_cv.notify_all();
              }
              codec_failed = true;
            }
          }
        } else {
          std::lock_guard<std::mutex> cb_lock(s.cb_mutex);
          s.failed = true;
          s.input_cv.notify_all();
          codec_failed = true;
        }
      }
    }
  }
  if (success) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      consecutive_input_timeouts_ = 0;
    }
    wake_signal_->NotifyInput();
    return Result::Ok;
  }
  if (timed_out && !codec_failed) {
    int timeouts = 0;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      timeouts = ++consecutive_input_timeouts_;
    }
    if (timeouts < kAndroidMaxConsecutiveInputTimeouts) {
      return Result::TryAgain;
    }
    std::lock_guard<std::mutex> codec_lock(active_state->cb_mutex);
    active_state->failed = true;
    active_state->input_cv.notify_all();
  }
  return Result::CodecError;
}
AndroidMediaCodec::Result AndroidMediaCodec::Decode(
    const ReceivedFrame& frame,
    std::function<void(const DecodedFrame*)> callback) {
  if (encoder_ || !frame.Buffer() || !frame.Size() ||
      frame.Size() > 8 * 1024 * 1024)
    return Result::InvalidInput;

  size_t picture_offset = 0;
  std::shared_ptr<AndroidCodecState> active_state;
  {
    std::unique_lock<std::mutex> lock(mutex_);
    int w = width_, h = height_;
    bool reconfigure = false;
    if (type_ == VideoCodecType::H264) {
      parser_.ParseBitstream(frame.Buffer(), frame.Size());
      parser_.GetResolution(&w, &h);
    } else if (type_ == VideoCodecType::H265) {
      const auto action = hevc_config_.ReadAccessUnit(
          frame.Buffer(), frame.Size(), state_ != nullptr);
      if (action == H265DecoderConfig::Action::NoPicture) return Result::Ok;
      if (action == H265DecoderConfig::Action::RequestKeyFrame)
        return Result::NeedKeyFrame;
      reconfigure = action == H265DecoderConfig::Action::Configure;
      // A Surface or runtime error can arrive asynchronously right before a
      // recovery IDR. Reuse that IDR to degrade/reconfigure immediately.
      if (state_ && hevc_config_.random_access) {
        std::lock_guard<std::mutex> codec_lock(state_->cb_mutex);
        reconfigure = reconfigure || state_->failed;
      }
      // MediaCodec receives VPS/SPS/PPS through csd-0 at configure time.
      picture_offset = hevc_config_.picture_offset;
      w = hevc_config_.width;
      h = hevc_config_.height;
    } else {
      Dav1dSequenceHeader header{};
      if (dav1d_parse_sequence_header(&header, frame.Buffer(), frame.Size()) ==
          0) {
        w = header.max_width;
        h = header.max_height;
      }
    }
    if (!IsValidSize(w, h)) return Result::NeedKeyFrame;
    if ((reconfigure || !state_ || width_ != w || height_ != h) &&
        !ConfigureLocked(lock, w, h)) {
      return Result::ConfigureFailed;
    }
    active_state = state_;
  }
  if (!active_state) return Result::CodecError;

  bool success = false;
  bool timed_out = false;
  bool codec_failed = false;
  [[maybe_unused]] bool first_output = false;
  [[maybe_unused]] const std::string codec_name = active_state->name;
  auto& s = *active_state;
  ssize_t index = AMEDIACODEC_INFO_TRY_AGAIN_LATER;

  // Acquire an input index without ever holding cb_mutex across AMediaCodec_*
  // calls (which PostAndAwaitResponse to NDK's single-threaded MediaCodec_looper).
  if (s.async_mode) {
    std::unique_lock<std::mutex> cb_lock(s.cb_mutex);
    first_output = s.first_output_seen;
    if (s.failed || s.stopping) {
      codec_failed = s.failed;
    } else {
      const int64_t wait_ms = ComputeAndroidInputWaitMs(first_output);
      if (s.async_inputs.empty()) {
        s.input_cv.wait_for(
            cb_lock, std::chrono::milliseconds(wait_ms), [&] {
              return !s.async_inputs.empty() || s.failed || s.stopping;
            });
      }
      if (s.failed || s.stopping) {
        codec_failed = s.failed;
      } else if (!s.async_inputs.empty()) {
        index = s.async_inputs.front();
        s.async_inputs.pop_front();
      } else {
        timed_out = true;
      }
    }
  }

  if (!codec_failed && !timed_out) {
    std::shared_lock<std::shared_mutex> lifecycle_lock(s.codec_lifecycle_mutex);
    if (!s.codec || !s.started) {
      std::lock_guard<std::mutex> cb_lock(s.cb_mutex);
      codec_failed = s.failed;
    } else {
      if (!s.async_mode) {
        int64_t wait_ms = 0;
        {
          std::lock_guard<std::mutex> cb_lock(s.cb_mutex);
          first_output = s.first_output_seen;
          if (s.failed || s.stopping) {
            codec_failed = s.failed;
          } else {
            wait_ms = ComputeAndroidInputWaitMs(first_output);
          }
        }
        if (!codec_failed && wait_ms > 0) {
          int64_t remaining_ms = wait_ms;
          while (remaining_ms > 0) {
            {
              std::lock_guard<std::mutex> cb_lock(s.cb_mutex);
              if (s.failed || s.stopping) {
                codec_failed = s.failed;
                break;
              }
            }
            const int64_t slice_ms = std::min<int64_t>(remaining_ms, 20);
            index = AMediaCodec_dequeueInputBuffer(s.codec, slice_ms * 1000);
            if (index != AMEDIACODEC_INFO_TRY_AGAIN_LATER) break;
            remaining_ms -= slice_ms;
          }
          if (!codec_failed) {
            if (index == AMEDIACODEC_INFO_TRY_AGAIN_LATER) {
              timed_out = true;
            } else if (index < 0) {
              std::lock_guard<std::mutex> cb_lock(s.cb_mutex);
              s.failed = true;
              s.input_cv.notify_all();
              codec_failed = true;
            }
          }
        }
      }
      if (index >= 0) {
        size_t capacity = 0;
        auto* input = AMediaCodec_getInputBuffer(s.codec, index, &capacity);
        const size_t picture_size = frame.Size() - picture_offset;
        if (input && capacity >= picture_size) {
          std::memcpy(input, frame.Buffer() + picture_offset, picture_size);
          const int64_t pts = NextPts();
          // Register pending metadata before AMediaCodec_queueInputBuffer so
          // a fast async output callback cannot race ahead of emplace().
          bool still_running = false;
          {
            std::lock_guard<std::mutex> cb_lock(s.cb_mutex);
            if (!s.failed && !s.stopping) {
              s.pending.emplace(pts, Pending{frame.CapturedTimestamp(),
                                             frame.ReceivedTimestamp(),
                                             clock_->CurrentTimeUs(),
                                             {},
                                             callback});
              still_running = true;
            } else {
              codec_failed = s.failed;
            }
          }
          if (still_running) {
            success = AMediaCodec_queueInputBuffer(
                          s.codec, index, 0, picture_size, pts, 0) == AMEDIA_OK;
            if (!success) {
              Pending failed_pending;
              {
                std::lock_guard<std::mutex> cb_lock(s.cb_mutex);
                auto it = s.pending.find(pts);
                if (it != s.pending.end()) {
                  failed_pending = std::move(it->second);
                  s.pending.erase(it);
                }
                s.failed = true;
                s.input_cv.notify_all();
              }
              codec_failed = true;
            }
          }
        } else {
          std::lock_guard<std::mutex> cb_lock(s.cb_mutex);
          s.failed = true;
          s.input_cv.notify_all();
          codec_failed = true;
        }
      }
    }
  }
  if (success) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      consecutive_input_timeouts_ = 0;
    }
    wake_signal_->NotifyInput();
    return Result::Ok;
  }
  if (timed_out && !codec_failed) {
    int timeouts = 0;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      timeouts = ++consecutive_input_timeouts_;
    }
    if (timeouts < kAndroidMaxConsecutiveInputTimeouts) {
      if (timeouts == 1 || timeouts == 3) {
        LOG_WARN(
            "MediaCodec [{}] input buffer wait timed out (count={}/{}, "
            "first_output={}); returning TryAgain",
            codec_name, timeouts, kAndroidMaxConsecutiveInputTimeouts,
            first_output);
      }
      return Result::TryAgain;
    }
    LOG_WARN(
        "MediaCodec [{}] exhausted {} consecutive input buffer timeouts "
        "(first_output={}); escalating to runtime degrade",
        codec_name, timeouts, first_output);
    std::lock_guard<std::mutex> codec_lock(active_state->cb_mutex);
    active_state->failed = true;
    active_state->input_cv.notify_all();
  }
  return Result::CodecError;
}
int AndroidMediaCodec::ForceIdr() {
  std::shared_ptr<AndroidCodecState> active_state;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!encoder_ || !state_) return -1;
    active_state = state_;
  }
  std::shared_lock<std::shared_mutex> lifecycle_lock(
      active_state->codec_lifecycle_mutex);
  if (!active_state->codec || !active_state->started) return -1;
  {
    std::lock_guard<std::mutex> codec_lock(active_state->cb_mutex);
    if (active_state->failed || active_state->stopping) return -1;
  }
  auto f = NewFormat();
  AMediaFormat_setInt32(f.get(), "request-sync", 0);
  return AMediaCodec_setParameters(active_state->codec, f.get()) == AMEDIA_OK
             ? 0
             : -1;
}
int AndroidMediaCodec::SetTargetBitrate(int bitrate) {
  std::shared_ptr<AndroidCodecState> active_state;
  int clamped_bitrate = 0;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    config_.init_bitrate =
        ClampEncoderTargetBitrate(bitrate, config_.max_bitrate);
    clamped_bitrate = config_.init_bitrate;
    if (!encoder_ || !state_) return -1;
    active_state = state_;
  }
  std::shared_lock<std::shared_mutex> lifecycle_lock(
      active_state->codec_lifecycle_mutex);
  if (!active_state->codec || !active_state->started) return -1;
  {
    std::lock_guard<std::mutex> codec_lock(active_state->cb_mutex);
    if (active_state->failed || active_state->stopping) return -1;
  }
  auto f = NewFormat();
  AMediaFormat_setInt32(f.get(), "video-bitrate", clamped_bitrate);
  return AMediaCodec_setParameters(active_state->codec, f.get()) == AMEDIA_OK
             ? 0
             : -1;
}
int AndroidMediaCodec::GetResolution(int* w, int* h) const {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!w || !h) return -1;
  *w = width_;
  *h = height_;
  return 0;
}
std::string AndroidMediaCodec::GetName() const {
  std::lock_guard<std::mutex> lock(mutex_);
  // Vendor component names remain in the configuration/output logs.
  if (type_ == VideoCodecType::H265) return "MediaCodec (H.265)";
  return type_ == VideoCodecType::AV1 ? "MediaCodec (AV1)"
                                    : "MediaCodec (H.264)";
}
}  // namespace minirtc
