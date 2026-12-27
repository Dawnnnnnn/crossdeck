#define CROSSDESK_AUDIO_OUTPUT_NO_DLSYM
#include "audio_output.h"

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

// Mock AAudio implementation for deterministic host unit testing.
struct AAudioStreamBuilder {
  aaudio_direction_t direction = AAUDIO_DIRECTION_OUTPUT;
  aaudio_performance_mode_t performance_mode = AAUDIO_PERFORMANCE_MODE_NONE;
  aaudio_sharing_mode_t sharing_mode = AAUDIO_SHARING_MODE_SHARED;
  int32_t sample_rate = 0;
  int32_t channel_count = 0;
  aaudio_format_t format = AAUDIO_FORMAT_UNSPECIFIED;
  AAudioStream_dataCallback data_callback = nullptr;
  void* data_user = nullptr;
  AAudioStream_errorCallback error_callback = nullptr;
  void* error_user = nullptr;
};

struct AAudioStream {
  aaudio_sharing_mode_t sharing_mode = AAUDIO_SHARING_MODE_SHARED;
  aaudio_performance_mode_t performance_mode = AAUDIO_PERFORMANCE_MODE_NONE;
  int32_t sample_rate = 48000;
  int32_t channel_count = 2;
  aaudio_format_t format = AAUDIO_FORMAT_PCM_I16;
  int32_t buffer_size = 384;
  bool started = false;
  AAudioStream_dataCallback data_callback = nullptr;
  void* data_user = nullptr;
  AAudioStream_errorCallback error_callback = nullptr;
  void* error_user = nullptr;
};

namespace {
struct MockAAudioConfig {
  bool fail_exclusive = false;
  bool fail_low_latency = false;
  bool fail_all = false;
  int open_calls = 0;
  int close_calls = 0;
  AAudioStream* last_stream = nullptr;
} g_mock;

void ResetMock() {
  g_mock = MockAAudioConfig{};
}
}  // namespace

extern "C" {
aaudio_result_t AAudio_createStreamBuilder(AAudioStreamBuilder** builder) {
  *builder = new AAudioStreamBuilder();
  return AAUDIO_OK;
}
aaudio_result_t AAudioStreamBuilder_delete(AAudioStreamBuilder* builder) {
  delete builder;
  return AAUDIO_OK;
}
void AAudioStreamBuilder_setDirection(AAudioStreamBuilder* b, aaudio_direction_t d) { b->direction = d; }
void AAudioStreamBuilder_setPerformanceMode(AAudioStreamBuilder* b, aaudio_performance_mode_t m) { b->performance_mode = m; }
void AAudioStreamBuilder_setSharingMode(AAudioStreamBuilder* b, aaudio_sharing_mode_t s) { b->sharing_mode = s; }
void AAudioStreamBuilder_setSampleRate(AAudioStreamBuilder* b, int32_t r) { b->sample_rate = r; }
void AAudioStreamBuilder_setChannelCount(AAudioStreamBuilder* b, int32_t c) { b->channel_count = c; }
void AAudioStreamBuilder_setFormat(AAudioStreamBuilder* b, aaudio_format_t f) { b->format = f; }
void AAudioStreamBuilder_setFramesPerDataCallback(AAudioStreamBuilder*, int32_t) {}
void AAudioStreamBuilder_setDataCallback(AAudioStreamBuilder* b, AAudioStream_dataCallback cb, void* user) {
  b->data_callback = cb;
  b->data_user = user;
}
void AAudioStreamBuilder_setErrorCallback(AAudioStreamBuilder* b, AAudioStream_errorCallback cb, void* user) {
  b->error_callback = cb;
  b->error_user = user;
}
aaudio_result_t AAudioStreamBuilder_openStream(AAudioStreamBuilder* b, AAudioStream** out) {
  ++g_mock.open_calls;
  if (g_mock.fail_all) return AAUDIO_ERROR_UNAVAILABLE;
  if (g_mock.fail_exclusive && b->sharing_mode == AAUDIO_SHARING_MODE_EXCLUSIVE) {
    return AAUDIO_ERROR_UNAVAILABLE;
  }
  if (g_mock.fail_low_latency && b->performance_mode == AAUDIO_PERFORMANCE_MODE_LOW_LATENCY) {
    return AAUDIO_ERROR_UNAVAILABLE;
  }
  auto* s = new AAudioStream();
  s->sharing_mode = b->sharing_mode;
  s->performance_mode = b->performance_mode;
  s->sample_rate = b->sample_rate;
  s->channel_count = b->channel_count;
  s->format = b->format;
  s->data_callback = b->data_callback;
  s->data_user = b->data_user;
  s->error_callback = b->error_callback;
  s->error_user = b->error_user;
  g_mock.last_stream = s;
  *out = s;
  return AAUDIO_OK;
}
int32_t AAudioStream_getSampleRate(AAudioStream* s) { return s->sample_rate; }
int32_t AAudioStream_getChannelCount(AAudioStream* s) { return s->channel_count; }
aaudio_format_t AAudioStream_getFormat(AAudioStream* s) { return s->format; }
aaudio_sharing_mode_t AAudioStream_getSharingMode(AAudioStream* s) { return s->sharing_mode; }
int32_t AAudioStream_getFramesPerBurst(AAudioStream*) { return 192; }
int32_t AAudioStream_getBufferCapacityInFrames(AAudioStream*) { return 1536; }
aaudio_result_t AAudioStream_setBufferSizeInFrames(AAudioStream* s, int32_t n) {
  s->buffer_size = n;
  return n;
}
aaudio_result_t AAudioStream_requestStart(AAudioStream* s) {
  s->started = true;
  return AAUDIO_OK;
}
aaudio_result_t AAudioStream_requestStop(AAudioStream* s) {
  s->started = false;
  return AAUDIO_OK;
}
aaudio_result_t AAudioStream_close(AAudioStream* s) {
  ++g_mock.close_calls;
  if (g_mock.last_stream == s) g_mock.last_stream = nullptr;
  delete s;
  return AAUDIO_OK;
}
}  // extern "C"

int main() {
  using namespace crossdesk::android_controller;

  // 1. SPSC RingBuffer: prebuffer threshold, wrap-around, drift trim, lock-free flush.
  {
    StereoSpscRingBuffer ring;
    std::vector<int16_t> chunk(480 * 2, 1000);
    std::vector<int16_t> out(480 * 2, 0);

    // Below prebuffer (576 frames): Pop returns 0.
    assert(ring.Push(chunk.data(), 480) == 480);
    assert(ring.Pop(out.data(), 480) == 0);
    // Push another 480 -> 960 frames >= 576: primed and pops cleanly.
    assert(ring.Push(chunk.data(), 480) == 480);
    assert(ring.Pop(out.data(), 480) == 480);
    assert(out[0] == 1000 && out[959] == 1000);

    // Wrap-around verification across 4096-frame boundary.
    ring.Reset();
    for (int iter = 0; iter < 25; ++iter) {
      std::vector<int16_t> in(600 * 2);
      for (size_t f = 0; f < 600; ++f) {
        in[f * 2] = static_cast<int16_t>((iter * 600 + f) & 0x3FFF);
        in[f * 2 + 1] = static_cast<int16_t>(-((iter * 600 + f) & 0x3FFF));
      }
      assert(ring.Push(in.data(), 600) == 600);
      std::vector<int16_t> read_buf(600 * 2);
      assert(ring.Pop(read_buf.data(), 600) == 600);
      assert(read_buf == in);
    }

    // Consumer-only drift trim when buffer exceeds kMaxLatencyFrames (3360).
    ring.Reset();
    std::vector<int16_t> big(3600 * 2);
    for (size_t f = 0; f < 3600; ++f) {
      big[f * 2] = static_cast<int16_t>(f);
      big[f * 2 + 1] = static_cast<int16_t>(f);
    }
    assert(ring.Push(big.data(), 3600) == 3600);
    std::vector<int16_t> trimmed(480 * 2);
    assert(ring.Pop(trimmed.data(), 480) == 480);
    // Should have skipped 3600 - 960 = 2640 frames to keep latency low.
    assert(trimmed[0] == 2640);

    // Lock-free flush discards stale audio cleanly.
    ring.RequestFlush();
    assert(ring.Pop(trimmed.data(), 480) == 0);
    assert(ring.BufferedFrames() == 0);
  }

  // 2. Concurrent SPSC producer/consumer stress test (50,000 stereo frames).
  {
    StereoSpscRingBuffer ring;
    constexpr size_t kTotalFrames = 50000;
    constexpr size_t kBlock = 160;
    std::atomic<bool> done{false};

    std::thread producer([&]() {
      // Push kPrebufferFrames trailing frames so the consumer can always re-prime
      // and drain all kTotalFrames even after a transient underrun near the tail.
      const size_t kTotalWithTail = kTotalFrames + StereoSpscRingBuffer::kPrebufferFrames;
      size_t produced = 0;
      std::vector<int16_t> buf(kBlock * 2);
      while (produced < kTotalWithTail) {
        const size_t n = std::min(kBlock, kTotalWithTail - produced);
        for (size_t i = 0; i < n; ++i) {
          const int16_t val = static_cast<int16_t>((produced + i) % 30000);
          buf[i * 2] = val;
          buf[i * 2 + 1] = static_cast<int16_t>(-val);
        }
        size_t pushed = 0;
        while (pushed < n) {
          if (ring.BufferedFrames() > 1500) {
            std::this_thread::yield();
            continue;
          }
          pushed += ring.Push(buf.data() + pushed * 2, n - pushed);
        }
        produced += n;
      }
      done.store(true, std::memory_order_release);
    });

    size_t consumed = 0;
    std::vector<int16_t> out(kBlock * 2);
    while (consumed < kTotalFrames) {
      const size_t need = std::min(kBlock, kTotalFrames - consumed);
      const size_t popped = ring.Pop(out.data(), need);
      if (popped == 0) {
        if (done.load(std::memory_order_acquire) &&
            ring.BufferedFrames() < StereoSpscRingBuffer::kPrebufferFrames) {
          break;
        }
        std::this_thread::yield();
        continue;
      }
      for (size_t i = 0; i < popped; ++i) {
        const int16_t expected = static_cast<int16_t>((consumed + i) % 30000);
        assert(out[i * 2] == expected);
        assert(out[i * 2 + 1] == static_cast<int16_t>(-expected));
      }
      consumed += popped;
    }
    producer.join();
    assert(consumed == kTotalFrames);
  }

  // 3. AudioOutput EXCLUSIVE -> SHARED -> fallback failure semantics.
  {
    ResetMock();
    AudioOutput output;
    assert(output.Start());
    assert(output.IsActive());
    assert(output.ActiveSharingMode() == AAUDIO_SHARING_MODE_EXCLUSIVE);
    output.Stop();
    assert(!output.IsActive());
    assert(g_mock.close_calls == 1);

    // EXCLUSIVE fails -> automatically falls back to SHARED low-latency.
    ResetMock();
    g_mock.fail_exclusive = true;
    assert(output.Start());
    assert(output.IsActive());
    assert(output.ActiveSharingMode() == AAUDIO_SHARING_MODE_SHARED);
    assert(g_mock.open_calls == 2);
    output.Stop();

    // LOW_LATENCY fails -> falls back to NONE + SHARED.
    ResetMock();
    g_mock.fail_low_latency = true;
    assert(output.Start());
    assert(output.IsActive());
    assert(g_mock.last_stream->performance_mode == AAUDIO_PERFORMANCE_MODE_NONE);
    output.Stop();

    // All open attempts fail -> Start() returns false, Push() returns false for Java fallback.
    ResetMock();
    g_mock.fail_all = true;
    assert(!output.Start());
    assert(!output.IsActive());
    int16_t dummy[8]{};
    assert(!output.Push(dummy, sizeof(dummy)));
  }

  // 4. Float volume gain ramping, AudioFocus ducking/pause, and mute.
  {
    ResetMock();
    AudioOutput output;
    assert(output.Start());
    output.SetVolume(0.5f);
    assert(std::abs(output.EffectiveGain() - 0.5f) < 1e-5f);

    std::vector<int16_t> pcm(960 * 2);
    for (size_t i = 0; i < 960; ++i) {
      pcm[i * 2] = 20000;
      pcm[i * 2 + 1] = -10000;
    }
    assert(output.Push(pcm.data(), pcm.size() * sizeof(int16_t)));

    // First block ramps from initial 1.0f down to 0.5f smoothly; final frame reaches 0.5f.
    std::vector<int16_t> out(480 * 2, 0);
    output.RenderFrames(out.data(), 480);
    assert(out[0] < 20000 && out[0] > 10000);
    assert(std::abs(out[479 * 2] - 10000) <= 2);
    assert(std::abs(out[479 * 2 + 1] - (-5000)) <= 2);

    // Second block stays steady at 0.5f.
    output.RenderFrames(out.data(), 480);
    assert(out[0] == 10000 && out[1] == -5000);

    // AudioFocus ducking (0.2x) stacks cleanly with user volume (0.5 * 0.2 = 0.1).
    output.SetFocusState(false, 0.2f);
    assert(std::abs(output.EffectiveGain() - 0.1f) < 1e-5f);
    assert(output.Push(pcm.data(), pcm.size() * sizeof(int16_t)));
    output.RenderFrames(out.data(), 480);
    assert(std::abs(out[479 * 2] - 2000) <= 2);
    assert(std::abs(out[479 * 2 + 1] - (-1000)) <= 2);

    // Focus pause immediately outputs silence and drains buffer.
    output.SetFocusState(true, 1.0f);
    output.RenderFrames(out.data(), 480);
    for (int16_t s : out) assert(s == 0);

    output.Stop();
  }

  // 5. ErrorCallback hotplug disconnect & automatic stream rebuild recovery.
  {
    ResetMock();
    AudioOutput output;
    assert(output.Start());
    assert(output.ReconnectCount() == 0);
    AAudioStream* original = g_mock.last_stream;
    assert(original != nullptr && original->error_callback != nullptr);

    // Simulate Bluetooth / headphone hotplug disconnect via AAudio ErrorCallback.
    original->error_callback(original, original->error_user, AAUDIO_ERROR_DISCONNECTED);

    std::vector<int16_t> pcm(960 * 2, 4000);
    assert(output.Push(pcm.data(), pcm.size() * sizeof(int16_t)));
    assert(output.IsActive());
    assert(output.ReconnectCount() == 1);
    assert(g_mock.close_calls == 1);
    assert(g_mock.last_stream != nullptr);

    // Playback continues cleanly on the rebuilt stream.
    std::vector<int16_t> out(480 * 2, 0);
    g_mock.last_stream->data_callback(g_mock.last_stream, g_mock.last_stream->data_user,
                                      out.data(), 480);
    assert(out[0] == 4000 && out[959] == 4000);
    output.Stop();
  }

  // 6. Concurrent Push() vs Stop()/Start() race freedom & post-restart playback.
  {
    ResetMock();
    AudioOutput output;
    assert(output.Start());
    std::atomic<bool> stop_producer{false};
    std::vector<int16_t> chunk(480 * 2, 3000);
    std::thread producer([&]() {
      while (!stop_producer.load(std::memory_order_acquire)) {
        output.Push(chunk.data(), chunk.size() * sizeof(int16_t));
      }
    });
    for (int i = 0; i < 40; ++i) {
      output.Stop();
      assert(output.Start());
    }
    stop_producer.store(true, std::memory_order_release);
    producer.join();

    // Stop() uses RequestFlush() and subsequent Start() drains consumer cleanly
    // so fresh PCM pushed after restart plays immediately without being flushed.
    output.Stop();
    assert(output.Start());
    std::vector<int16_t> fresh(960 * 2, 7777);
    assert(output.Push(fresh.data(), fresh.size() * sizeof(int16_t)));
    std::vector<int16_t> rendered(480 * 2, 0);
    output.RenderFrames(rendered.data(), 480);
    assert(rendered[0] == 7777 && rendered[959] == 7777);
    output.Stop();
  }

  // 7. Source contract guard: Android rtc_bridge.cpp must request 2ch output for
  //    both kHostAudioStream ("audio") and kAudioStream ("control_audio"), and
  //    never for kMicrophoneStream ("microphone").
  {
    auto read_text = [](const std::filesystem::path& path) -> std::string {
      std::ifstream in(path, std::ios::binary);
      if (!in.good()) return {};
      std::ostringstream ss;
      ss << in.rdbuf();
      return ss.str();
    };
    auto strip_comments = [](const std::string& src) -> std::string {
      std::string out;
      out.reserve(src.size());
      for (size_t i = 0; i < src.size();) {
        if (src[i] == '/' && i + 1 < src.size() && src[i + 1] == '/') {
          while (i < src.size() && src[i] != '\n') ++i;
        } else if (src[i] == '/' && i + 1 < src.size() && src[i + 1] == '*') {
          i += 2;
          while (i + 1 < src.size() && !(src[i] == '*' && src[i + 1] == '/')) ++i;
          i = std::min(src.size(), i + 2);
        } else {
          out.push_back(src[i++]);
        }
      }
      return out;
    };
    auto trim = [](std::string s) -> std::string {
      auto is_ws = [](unsigned char c) { return std::isspace(c) != 0; };
      while (!s.empty() && is_ws(static_cast<unsigned char>(s.front()))) s.erase(s.begin());
      while (!s.empty() && is_ws(static_cast<unsigned char>(s.back()))) s.pop_back();
      return s;
    };

    const auto android_root =
        std::filesystem::path(__FILE__).parent_path().parent_path().parent_path();
    const auto repo_root = android_root.parent_path().parent_path();

    const std::string stream_names =
        read_text(repo_root / "libs/wire/include/stream_names.h");
    assert(stream_names.find("kHostAudioStream[] = \"audio\"") != std::string::npos);

    const std::string bridge_src =
        strip_comments(read_text(android_root / "native/rtc_bridge.cpp"));
    assert(!bridge_src.empty());

    bool has_host_2ch = false;
    bool has_ctrl_2ch = false;
    bool has_mic_2ch = false;
    const std::string needle = "MiniRtcSetAudioOutputChannels(";
    size_t pos = 0;
    while ((pos = bridge_src.find(needle, pos)) != std::string::npos) {
      size_t start = pos + needle.size();
      int depth = 1;
      size_t end = start;
      while (end < bridge_src.size() && depth > 0) {
        if (bridge_src[end] == '(') ++depth;
        else if (bridge_src[end] == ')') --depth;
        ++end;
      }
      assert(depth == 0);
      const std::string args_str = bridge_src.substr(start, end - start - 1);
      std::vector<std::string> parts;
      size_t seg_start = 0;
      int paren = 0;
      for (size_t i = 0; i <= args_str.size(); ++i) {
        if (i < args_str.size() && args_str[i] == '(') ++paren;
        else if (i < args_str.size() && args_str[i] == ')') --paren;
        else if (i == args_str.size() || (args_str[i] == ',' && paren == 0)) {
          parts.push_back(trim(args_str.substr(seg_start, i - seg_start)));
          seg_start = i + 1;
        }
      }
      if (parts.size() == 3) {
        if (parts[1] == "kHostAudioStream" && parts[2] == "2") has_host_2ch = true;
        if (parts[1] == "kAudioStream" && parts[2] == "2") has_ctrl_2ch = true;
        if (parts[1].find("kMicrophoneStream") != std::string::npos && parts[2] == "2") {
          has_mic_2ch = true;
        }
      }
      pos = end;
    }
    assert(has_host_2ch);
    assert(has_ctrl_2ch);
    assert(!has_mic_2ch);
  }

  return 0;
}
