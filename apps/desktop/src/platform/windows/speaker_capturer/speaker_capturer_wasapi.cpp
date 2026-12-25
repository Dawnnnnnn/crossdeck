#include "speaker_capturer_wasapi.h"
#include "playback_monitor.h"
#include "process_audio_loopback.h"
#include "wasapi_pcm_converter.h"

#include <windows.h>
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <propsys.h>
#include <propkeydef.h>
#include <functiondiscoverykeys_devpkey.h>
#include <wrl.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cwchar>
#include <future>
#include <limits>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "rd_log.h"

#define MINIAUDIO_IMPLEMENTATION
#include "miniaudio.h"

namespace crossdesk {
namespace {

using Microsoft::WRL::ComPtr;
using Microsoft::WRL::Wrappers::Event;

struct CoTaskMemDeleter {
  void operator()(void* ptr) const noexcept {
    if (ptr) CoTaskMemFree(ptr);
  }
};

class MmcssProAudioGuard {
 public:
  MmcssProAudioGuard() {
    avrt_module_ =
        LoadLibraryExW(L"avrt.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!avrt_module_) return;
    using SetFn = HANDLE(WINAPI*)(LPCWSTR, LPDWORD);
    using RevertFn = BOOL(WINAPI*)(HANDLE);
    const auto set_fn = reinterpret_cast<SetFn>(
        GetProcAddress(avrt_module_, "AvSetMmThreadCharacteristicsW"));
    revert_fn_ = reinterpret_cast<RevertFn>(
        GetProcAddress(avrt_module_, "AvRevertMmThreadCharacteristics"));
    if (set_fn) {
      DWORD task_index = 0;
      task_handle_ = set_fn(L"Pro Audio", &task_index);
    }
  }

  ~MmcssProAudioGuard() {
    if (task_handle_ && revert_fn_) {
      revert_fn_(task_handle_);
    }
    if (avrt_module_) {
      FreeLibrary(avrt_module_);
    }
  }

  MmcssProAudioGuard(const MmcssProAudioGuard&) = delete;
  MmcssProAudioGuard& operator=(const MmcssProAudioGuard&) = delete;

 private:
  using RevertFn = BOOL(WINAPI*)(HANDLE);
  HMODULE avrt_module_ = nullptr;
  RevertFn revert_fn_ = nullptr;
  HANDLE task_handle_ = nullptr;
};

std::string WideToUtf8(const wchar_t* wstr) {
  if (!wstr || !*wstr) return {};
  const size_t wlen = std::wcslen(wstr);
  if (wlen == 0u || wlen > static_cast<size_t>((std::numeric_limits<int>::max)()))
    return {};
  const int bytes = WideCharToMultiByte(CP_UTF8, 0, wstr, static_cast<int>(wlen),
                                        nullptr, 0, nullptr, nullptr);
  if (bytes <= 0) return {};
  std::string out(static_cast<size_t>(bytes), '\0');
  if (WideCharToMultiByte(CP_UTF8, 0, wstr, static_cast<int>(wlen), out.data(),
                          bytes, nullptr, nullptr) <= 0) {
    return {};
  }
  return out;
}

std::string ReadDeviceFriendlyName(IMMDevice* device) {
  if (!device) return "default";
  ComPtr<IPropertyStore> props;
  if (FAILED(device->OpenPropertyStore(STGM_READ, &props)) || !props) {
    return "default";
  }
  PROPVARIANT value{};
  std::string name;
  if (SUCCEEDED(props->GetValue(PKEY_Device_FriendlyName, &value)) &&
      value.vt == VT_LPWSTR && value.pwszVal) {
    name = WideToUtf8(value.pwszVal);
  }
  PropVariantClear(&value);
  return name.empty() ? std::string("default") : name;
}

}  // namespace

// Each attempt owns its device. A failed/old session must never uninitialize
// a device belonging to another capturer or reuse already released storage.
class SpeakerCapturerWasapi::Impl {
 public:
  class CaptureLatencyWindow {
   public:
    void Configure(std::string backend, std::string device,
                   uint32_t sample_rate, uint32_t channels,
                   uint32_t buffer_frames, uint32_t output_channels = 2u) {
      backend_ = std::move(backend);
      device_ = device.empty() ? std::string("default") : std::move(device);
      sample_rate_ = sample_rate;
      channels_ = channels;
      buffer_frames_ = buffer_frames;
      output_channels_ = (output_channels == 0u) ? 1u : output_channels;
      ResetWindow();
    }

    void Record(std::chrono::steady_clock::time_point now,
                size_t output_frames, bool backlog_dropped) {
      if (window_start_ == std::chrono::steady_clock::time_point{}) {
        window_start_ = now;
      }
      if (last_cb_ != std::chrono::steady_clock::time_point{} &&
          now >= last_cb_) {
        const double gap_ms =
            std::chrono::duration<double, std::milli>(now - last_cb_).count();
        cb_gap_max_ms_ = (std::max)(cb_gap_max_ms_, gap_ms);
      }
      last_cb_ = now;
      ++callbacks_;
      total_output_frames_ += static_cast<uint64_t>(output_frames);
      if (backlog_dropped) {
        ++backlog_drops_;
      }
      FlushIfDue(now);
    }

    void FlushIfDue(std::chrono::steady_clock::time_point now) {
      if (window_start_ == std::chrono::steady_clock::time_point{}) return;
      if (now < window_start_ ||
          now - window_start_ < std::chrono::seconds(5)) {
        return;
      }
      if (callbacks_ > 0u) {
        const double chunk_avg_ms =
            (static_cast<double>(total_output_frames_) / 48.0) /
            static_cast<double>(callbacks_);
        (void)chunk_avg_ms;
        LOG_INFO(
            "Audio capture latency: backend={} device='{}' sr={} ch={} "
            "out_ch={} buffer_frames={} callbacks={} cb_gap_max_ms={:.1f} "
            "chunk_avg_ms={:.1f} backlog_drops={}",
            backend_, device_, sample_rate_, channels_, output_channels_,
            buffer_frames_, callbacks_, cb_gap_max_ms_, chunk_avg_ms,
            backlog_drops_);
      }
      window_start_ = now;
      callbacks_ = 0u;
      cb_gap_max_ms_ = 0.0;
      total_output_frames_ = 0u;
      backlog_drops_ = 0u;
    }

   private:
    void ResetWindow() {
      window_start_ = {};
      last_cb_ = {};
      callbacks_ = 0u;
      cb_gap_max_ms_ = 0.0;
      total_output_frames_ = 0u;
      backlog_drops_ = 0u;
    }

    std::string backend_ = "wasapi";
    std::string device_ = "default";
    uint32_t sample_rate_ = 48000u;
    uint32_t channels_ = 2u;
    uint32_t output_channels_ = 2u;
    uint32_t buffer_frames_ = 0u;
    std::chrono::steady_clock::time_point window_start_{};
    std::chrono::steady_clock::time_point last_cb_{};
    uint64_t callbacks_ = 0u;
    double cb_gap_max_ms_ = 0.0;
    uint64_t total_output_frames_ = 0u;
    uint64_t backlog_drops_ = 0u;
  };

  class NativeWasapiLoopback {
   public:
    ~NativeWasapiLoopback() { Stop(); }

    bool Start(const SpeakerCapturer::speaker_data_cb& callback) {
      if (IsRunning()) return true;
      Stop();
      stop_.Attach(CreateEventW(nullptr, TRUE, FALSE, nullptr));
      if (!stop_.IsValid()) return false;
      std::promise<bool> started;
      auto ready = started.get_future();
      thread_ = std::thread(
          [this, callback, started = std::move(started)]() mutable {
            HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            if (SUCCEEDED(hr)) {
              MmcssProAudioGuard mmcss;
              hr = CaptureLoop(stop_.Get(), callback, started, running_);
              CoUninitialize();
            }
            if (FAILED(hr)) {
              if (hr == AUDCLNT_E_DEVICE_INVALIDATED) {
                LOG_INFO(
                    "WASAPI native loopback device invalidated, hr=0x{:08X}",
                    static_cast<uint32_t>(hr));
              } else {
                LOG_WARN("WASAPI native loopback ended, hr=0x{:08X}",
                         static_cast<uint32_t>(hr));
              }
            }
            if (!running_.exchange(false)) {
              started.set_value(false);
            }
          });
      if (ready.get()) return true;
      Stop();
      return false;
    }

    void Stop() {
      if (thread_.joinable()) {
        SetEvent(stop_.Get());
        thread_.join();
      }
      stop_.Close();
    }

    bool IsRunning() const { return running_.load(); }

   private:
    static HRESULT CaptureLoop(HANDLE stop,
                               const SpeakerCapturer::speaker_data_cb& callback,
                               std::promise<bool>& started,
                               std::atomic<bool>& running) {
      ComPtr<IMMDeviceEnumerator> enumerator;
      HRESULT hr =
          CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr,
                           CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&enumerator));
      if (FAILED(hr)) return hr;

      ComPtr<IMMDevice> device;
      hr = enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device);
      if (FAILED(hr)) return hr;

      const std::string device_name = ReadDeviceFriendlyName(device.Get());

      ComPtr<IAudioClient> client;
      hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                            reinterpret_cast<void**>(client.GetAddressOf()));
      if (FAILED(hr)) return hr;

      // Disable hardware offloading explicitly before GetMixFormat/Initialize
      // to prevent 100-200 ms DSP offload buffering on supported render
      // endpoints.
      ComPtr<IAudioClient2> client2;
      if (SUCCEEDED(client.As(&client2)) && client2) {
        AudioClientProperties props{};
        props.cbSize = static_cast<UINT32>(sizeof(props));
        props.bIsOffload = FALSE;
        props.eCategory = AudioCategory_Other;
        props.Options = AUDCLNT_STREAMOPTIONS_NONE;
        const HRESULT prop_hr = client2->SetClientProperties(&props);
        if (FAILED(prop_hr)) {
          LOG_WARN("WASAPI native SetClientProperties failed, hr=0x{:08X}",
                   static_cast<uint32_t>(prop_hr));
        }
      }

      WAVEFORMATEX* raw_mix = nullptr;
      hr = client->GetMixFormat(&raw_mix);
      if (FAILED(hr) || !raw_mix) return FAILED(hr) ? hr : E_FAIL;
      std::unique_ptr<WAVEFORMATEX, CoTaskMemDeleter> mix_format(raw_mix);

      const WasapiFormatDesc format = ParseWaveFormatEx(mix_format.get());
      constexpr uint16_t kOutputChannels = 2u;
      WasapiPcmConverter converter;
      if (!converter.Configure(format, kOutputChannels)) {
        LOG_WARN(
            "WASAPI native unsupported mix format (tag=0x{:04X}, sr={}, ch={}, "
            "bits={}, align={})",
            mix_format->wFormatTag, mix_format->nSamplesPerSec,
            mix_format->nChannels, mix_format->wBitsPerSample,
            mix_format->nBlockAlign);
        return AUDCLNT_E_UNSUPPORTED_FORMAT;
      }

      constexpr REFERENCE_TIME kBufferDuration = 20 * 10000;  // 20 ms in 100ns.
      hr = client->Initialize(
          AUDCLNT_SHAREMODE_SHARED,
          AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
          kBufferDuration, 0, mix_format.get(), nullptr);
      if (FAILED(hr)) return hr;

      UINT32 actual_buffer_frames = 0;
      hr = client->GetBufferSize(&actual_buffer_frames);
      if (FAILED(hr)) return hr;

      Event sample_event(CreateEventW(nullptr, FALSE, FALSE, nullptr));
      if (!sample_event.IsValid()) return HRESULT_FROM_WIN32(GetLastError());
      hr = client->SetEventHandle(sample_event.Get());
      if (FAILED(hr)) return hr;

      ComPtr<IAudioCaptureClient> capture;
      hr = client->GetService(IID_PPV_ARGS(&capture));
      if (FAILED(hr)) return hr;

      hr = client->Start();
      if (FAILED(hr)) return hr;

      LOG_INFO(
          "WASAPI native loopback started (device='{}', sr={}, ch={}, out_ch={}, "
          "bits={}, buffer_frames={}, direct_48k={})",
          device_name, format.sample_rate, format.channels, kOutputChannels,
          format.bits_per_sample, actual_buffer_frames,
          converter.IsDirect48k());

      running = true;
      started.set_value(true);

      // Stereo frame-aligned limits: 30 ms max wake backlog, retain newest 20 ms.
      constexpr size_t kMaxWakeBacklogSamples =
          30u * 48u * static_cast<size_t>(kOutputChannels);
      constexpr size_t kRetainWakeSamples =
          20u * 48u * static_cast<size_t>(kOutputChannels);
      const HANDLE events[]{stop, sample_event.Get()};
      std::vector<int16_t> pcm_out;
      pcm_out.reserve(kMaxWakeBacklogSamples * 2u);

      CaptureLatencyWindow stats;
      stats.Configure("wasapi_native", device_name, format.sample_rate,
                      format.channels, actual_buffer_frames, kOutputChannels);

      for (;;) {
        const DWORD wait = WaitForMultipleObjects(2, events, FALSE, 100);
        if (wait == WAIT_OBJECT_0) {
          hr = S_OK;
          break;
        }
        if (wait == WAIT_FAILED) {
          hr = HRESULT_FROM_WIN32(GetLastError());
          break;
        }
        if (wait != WAIT_OBJECT_0 + 1 && wait != WAIT_TIMEOUT) {
          break;
        }

        pcm_out.clear();
        bool device_invalidated = false;
        for (;;) {
          BYTE* data = nullptr;
          UINT32 frames = 0;
          DWORD flags = 0;
          hr = capture->GetBuffer(&data, &frames, &flags, nullptr, nullptr);
          if (hr == AUDCLNT_S_BUFFER_EMPTY) {
            hr = S_OK;
            break;
          }
          if (hr == AUDCLNT_E_DEVICE_INVALIDATED) {
            device_invalidated = true;
            break;
          }
          if (FAILED(hr)) {
            break;
          }
          const bool silent =
              ((flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0u) || (data == nullptr);
          if (frames > 0u) {
            converter.ConvertAndAppend(data, frames, silent, pcm_out);
          }
          const HRESULT rel_hr = capture->ReleaseBuffer(frames);
          if (rel_hr == AUDCLNT_E_DEVICE_INVALIDATED) {
            hr = rel_hr;
            device_invalidated = true;
            break;
          }
          if (FAILED(rel_hr)) {
            hr = rel_hr;
            break;
          }
          if (frames == 0u) {
            break;
          }
        }

        const auto now = std::chrono::steady_clock::now();
        if (!pcm_out.empty()) {
          bool dropped_backlog = false;
          int16_t* emit_ptr = pcm_out.data();
          size_t emit_samples = pcm_out.size();
          if (emit_samples > kMaxWakeBacklogSamples) {
            // Keep stereo L/R pair alignment when trimming wake backlog.
            const size_t drop_samples =
                ((emit_samples - kRetainWakeSamples) / kOutputChannels) *
                kOutputChannels;
            emit_ptr += drop_samples;
            emit_samples -= drop_samples;
            dropped_backlog = true;
          }
          stats.Record(now, emit_samples / kOutputChannels, dropped_backlog);
          if (callback) {
            callback(reinterpret_cast<unsigned char*>(emit_ptr),
                     emit_samples * sizeof(int16_t), "audio_stereo");
          }
        } else {
          stats.FlushIfDue(now);
        }

        if (device_invalidated || FAILED(hr)) {
          break;
        }
      }

      client->Stop();
      return hr;
    }

    Event stop_;
    std::thread thread_;
    std::atomic<bool> running_{false};
  };

  ma_device device{};
  PlaybackMonitor output;
  bool initialized = false;
  bool using_native = false;
  NativeWasapiLoopback native_loopback;
  CaptureLatencyWindow miniaudio_stats;
  std::vector<int16_t> miniaudio_stereo_scratch;
  ProcessAudioLoopback process_mix;
  speaker_data_cb callback;
};

SpeakerCapturerWasapi::SpeakerCapturerWasapi() : impl_(new Impl) {}
SpeakerCapturerWasapi::~SpeakerCapturerWasapi() {
  Destroy();
  delete impl_;
}

int SpeakerCapturerWasapi::Init(speaker_data_cb cb) {
  if (impl_->initialized || impl_->callback) return 0;
  impl_->callback = std::move(cb);
  return impl_->callback ? 0 : -1;
}

bool SpeakerCapturerWasapi::StartEndpoint() {
  if (impl_->native_loopback.Start(impl_->callback)) {
    impl_->using_native = true;
    impl_->initialized = true;
    return true;
  }
  LOG_WARN("WASAPI native loopback unavailable; falling back to miniaudio");

  const auto init_config = [&](ma_uint32 period_frames, ma_uint32 channels) {
    ma_device_config config = ma_device_config_init(ma_device_type_loopback);
    // Reopening inside IMMNotificationClient can block MMDevice notification
    // delivery, including unregistration of the mute monitor during teardown.
    config.wasapi.noAutoStreamRouting = MA_TRUE;
    config.wasapi.noHardwareOffloading = MA_TRUE;
    config.wasapi.usage = ma_wasapi_usage_pro_audio;
    config.capture.format = ma_format_s16;
    config.capture.channels = channels;
    config.sampleRate = 48000;
    if (period_frames > 0) {
      // Request 2 x 5 ms (240 frames) periods first to halve 10 ms capture
      // slice alignment jitter, falling back to 2 x 10 ms (480 frames), then
      // default buffering. SpeakerCaptureController::CaptureQueue slices
      // arbitrary driver callback lengths into 480-frame Opus stereo frames.
      config.performanceProfile = ma_performance_profile_low_latency;
      config.periodSizeInFrames = period_frames;
      config.periods = 2;
      config.noFixedSizedCallback = MA_TRUE;
    }
    config.pUserData = impl_;
    config.dataCallback = [](ma_device* device, void*, const void* input,
                             ma_uint32 frames) {
      auto* state = static_cast<Impl*>(device->pUserData);
      if (state && state->callback && input && frames > 0) {
        state->miniaudio_stats.Record(std::chrono::steady_clock::now(), frames,
                                      false);
        const ma_uint32 ch = device->capture.channels;
        if (ch == 2u) {
          state->callback(
              reinterpret_cast<unsigned char*>(const_cast<void*>(input)),
              static_cast<size_t>(frames) * 2u * sizeof(int16_t),
              "audio_stereo");
        } else {
          // Duplicate 1ch endpoint into stereo L/R interleaved S16LE.
          const auto* mono = static_cast<const int16_t*>(input);
          state->miniaudio_stereo_scratch.resize(static_cast<size_t>(frames) *
                                                 2u);
          for (ma_uint32 i = 0; i < frames; ++i) {
            const int16_t sample = mono[i];
            state->miniaudio_stereo_scratch[static_cast<size_t>(i) * 2u] =
                sample;
            state->miniaudio_stereo_scratch[static_cast<size_t>(i) * 2u + 1u] =
                sample;
          }
          state->callback(
              reinterpret_cast<unsigned char*>(
                  state->miniaudio_stereo_scratch.data()),
              state->miniaudio_stereo_scratch.size() * sizeof(int16_t),
              "audio_stereo");
        }
      }
    };
    return config;
  };

  ma_backend backends[] = {ma_backend_wasapi};
  const ma_uint32 channel_candidates[] = {2u, 1u};
  const ma_uint32 period_candidates[] = {240, 480, 0};
  ma_device_config config{};
  ma_result result = MA_ERROR;
  for (ma_uint32 req_channels : channel_candidates) {
    for (ma_uint32 candidate_frames : period_candidates) {
      config = init_config(candidate_frames, req_channels);
      result = ma_device_init_ex(backends, 1, nullptr, &config, &impl_->device);
      if (result == MA_SUCCESS) {
        break;
      }
      if (candidate_frames == 240) {
        LOG_WARN(
            "WASAPI 5 ms loopback ({}ch) init failed ({}); retrying 10 ms "
            "low-latency period",
            req_channels, static_cast<int>(result));
      } else if (candidate_frames == 480) {
        LOG_WARN(
            "WASAPI 10 ms low-latency loopback ({}ch) init failed ({}); "
            "retrying default buffering",
            req_channels, static_cast<int>(result));
      }
    }
    if (result == MA_SUCCESS) {
      break;
    }
    if (req_channels == 2u) {
      LOG_WARN(
          "WASAPI 2ch stereo loopback init failed ({}); retrying 1ch with "
          "stereo duplication",
          static_cast<int>(result));
    }
  }
  const bool low_latency_active = (config.periodSizeInFrames > 0);
  if (result != MA_SUCCESS) {
    LOG_ERROR("Failed to initialize WASAPI loopback device: {}",
              static_cast<int>(result));
    return false;
  }

  const std::string device_name =
      impl_->device.capture.name[0] != '\0'
          ? std::string(impl_->device.capture.name)
          : std::string("default");
  const uint32_t actual_sr = impl_->device.capture.internalSampleRate > 0u
                                 ? impl_->device.capture.internalSampleRate
                                 : impl_->device.sampleRate;
  const uint32_t actual_ch = impl_->device.capture.internalChannels > 0u
                                 ? impl_->device.capture.internalChannels
                                 : impl_->device.capture.channels;
  const uint32_t actual_buf_frames =
      impl_->device.wasapi.actualBufferSizeInFramesCapture > 0u
          ? impl_->device.wasapi.actualBufferSizeInFramesCapture
          : impl_->device.capture.internalPeriodSizeInFrames;
  impl_->miniaudio_stats.Configure("miniaudio", device_name, actual_sr,
                                   actual_ch, actual_buf_frames, 2u);

  impl_->using_native = false;
  impl_->initialized = true;
  const ma_result started = ma_device_start(&impl_->device);
  if (started != MA_SUCCESS) {
    LOG_ERROR("Failed to start WASAPI loopback device: {}",
              static_cast<int>(started));
    CloseEndpoint();
    return false;
  }
  (void)low_latency_active;
  LOG_INFO(
      "WASAPI miniaudio loopback started (device='{}', low_latency={}, "
      "req_period_frames={}, actual_period_frames={}, actual_buffer_frames={}, "
      "internal_sr={}, internal_ch={})",
      device_name, low_latency_active, config.periodSizeInFrames,
      impl_->device.capture.internalPeriodSizeInFrames,
      impl_->device.wasapi.actualBufferSizeInFramesCapture,
      impl_->device.capture.internalSampleRate,
      impl_->device.capture.internalChannels);
  return true;
}

void SpeakerCapturerWasapi::CloseEndpoint() {
  if (!impl_->initialized) return;
  if (impl_->using_native) {
    impl_->native_loopback.Stop();
    impl_->using_native = false;
  } else {
    // ma_device_uninit also stops and drains the device callback thread.
    ma_device_uninit(&impl_->device);
  }
  impl_->initialized = false;
}

int SpeakerCapturerWasapi::Start() {
  if (!impl_->callback) return -1;
  if (IsRunning()) return 0;
  CloseEndpoint();
  // Process loopback also picks up audio routed to virtual mixers. Opt in only.
  if (capture_all_outputs_) {
    if (mute_local_output_ && !impl_->output.Start(true)) return -1;
    if (impl_->process_mix.Start(impl_->callback)) {
      LOG_INFO("WASAPI: capturing system playback across output devices");
      return 0;
    }
    LOG_WARN(
        "WASAPI: cross-device capture unavailable, falling back to default "
        "output");
  }
  LOG_INFO("WASAPI: capturing the default playback device");
  if (!impl_->output.Start(mute_local_output_) || !StartEndpoint()) {
    impl_->output.Stop();
    return -1;
  }
  return 0;
}

bool SpeakerCapturerWasapi::RefreshCapture() {
  if (!impl_->initialized || !impl_->output.IsRunning() ||
      !impl_->output.TakeDefaultChange())
    return IsRunning();
  // Keep the same mute ownership across route changes. Only the loopback
  // device is replaced, on the worker that owns its lifetime.
  LOG_INFO("WASAPI: reopening loopback after default playback device changed");
  CloseEndpoint();
  return StartEndpoint();
}

int SpeakerCapturerWasapi::Stop() {
  impl_->process_mix.Stop();
  CloseEndpoint();
  impl_->output.Stop();
  return 0;
}

int SpeakerCapturerWasapi::Destroy() {
  Stop();
  impl_->callback = nullptr;
  return 0;
}

bool SpeakerCapturerWasapi::IsRunning() const {
  if (impl_->process_mix.IsRunning())
    return !mute_local_output_ || impl_->output.IsRunning();
  if (!impl_->output.IsRunning() || !impl_->initialized) return false;
  if (impl_->using_native) return impl_->native_loopback.IsRunning();
  return ma_device_is_started(&impl_->device) != 0;
}
int SpeakerCapturerWasapi::Pause() { return Stop(); }
int SpeakerCapturerWasapi::Resume() { return Start(); }
}  // namespace crossdesk
