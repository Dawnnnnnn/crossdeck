/*
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _WGC_NV12_FRAMES_H_
#define _WGC_NV12_FRAMES_H_

#include <Windows.h>
#include <d3d10.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi.h>
#include <libyuv.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <utility>

#include "minirtc.h"
#include "rd_log.h"

namespace crossdesk {

namespace detail {

inline constexpr UINT kWgcAmdAdapterVendorId = 0x1002u;
inline constexpr UINT kWgcIntelAdapterVendorId = 0x8086u;
inline constexpr UINT kWgcNvidiaAdapterVendorId = 0x10DEu;
inline constexpr unsigned kWgcReadbackFailureLimit = 3u;
inline constexpr UINT kWgcMaxNv12Dimension = 16384u;

inline bool WgcUsesCaptureAdapterMft(UINT vendor_id) {
  return vendor_id == kWgcAmdAdapterVendorId ||
         vendor_id == kWgcIntelAdapterVendorId;
}

inline UINT WgcD3D11AdapterVendorId(ID3D11Device* device) {
  Microsoft::WRL::ComPtr<IDXGIDevice> dxgi;
  Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
  DXGI_ADAPTER_DESC desc{};
  if (device && SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&dxgi))) &&
      SUCCEEDED(dxgi->GetAdapter(&adapter)) &&
      SUCCEEDED(adapter->GetDesc(&desc))) {
    return desc.VendorId;
  }
  return 0;
}

// Keep wgc_plugin.dll mapped once native D3D11 frames or COM feedback objects
// are handed across the DLL boundary, because asynchronous encoder queues can
// outlive WgcPluginCapturer::Destroy() and FreeLibrary().
inline bool PinWgcPluginModule() {
  static const bool pinned = [] {
    HMODULE self = nullptr;
    return GetModuleHandleExW(
               GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                   GET_MODULE_HANDLE_EX_FLAG_PIN,
               reinterpret_cast<LPCWSTR>(&PinWgcPluginModule), &self) != FALSE;
  }();
  return pinned;
}

// Matches DxgiNv12Frames: hardware video processors across GPU vendors
// (Intel, AMD, NVIDIA) can point-sample a single column of each 2x2 block,
// turning Windows ClearType subpixels into cyan/orange color fringes.
// Write limited-range BT.601 directly to NV12 with full-resolution Y and
// centered 2x2 averaged UV.
inline constexpr char kWgcBgraToNv12Shader[] = R"hlsl(
Texture2D<float4> desktop : register(t0);

float4 FullscreenTriangle(uint vertex : SV_VertexID) : SV_Position {
  return float4(float2((vertex << 1) & 2, vertex & 2) * float2(2, -2)
                    + float2(-1, 1), 0, 1);
}

float Luma(float4 position : SV_Position) : SV_Target {
  float3 rgb = desktop.Load(int3(int2(position.xy), 0)).rgb;
  return (dot(rgb, float3(65.481, 128.553, 24.966)) + 16.0) / 255.0;
}

float2 Chroma(float4 position : SV_Position) : SV_Target {
  int3 p = int3(int2(position.xy) * 2, 0);
  float3 rgb = (desktop.Load(p).rgb +
                desktop.Load(p, int2(1, 0)).rgb +
                desktop.Load(p, int2(0, 1)).rgb +
                desktop.Load(p, int2(1, 1)).rgb) * 0.25;
  float u = dot(rgb, float3(-37.797, -74.203, 112.0));
  float v = dot(rgb, float3(112.0, -93.786, -18.214));
  return (float2(u, v) + 128.0) / 255.0;
}
)hlsl";

}  // namespace detail

// Binary-compatible COM interface matching minirtc::D3D11CaptureFeedback
// (deps/submodules/minirtc/src/shared/d3d11_capture_feedback.h) so wgc_plugin
// cooperates with WindowsCaptureEncoder without altering xmake target includes.
struct __declspec(uuid("ab0cbbce-ae95-4553-940b-3dc390e24fd8"))
WgcD3D11CaptureFeedback : IUnknown {
  virtual void STDMETHODCALLTYPE EncoderStarted() = 0;
  virtual void STDMETHODCALLTYPE EncoderStopped() = 0;
  virtual void STDMETHODCALLTYPE RequestCpuFrames() = 0;

  static Microsoft::WRL::ComPtr<WgcD3D11CaptureFeedback> Find(
      ID3D11Device* device) {
    if (!device) return {};
    Microsoft::WRL::ComPtr<IUnknown> object;
    UINT size = static_cast<UINT>(sizeof(IUnknown*));
    Microsoft::WRL::ComPtr<WgcD3D11CaptureFeedback> feedback;
    if (SUCCEEDED(device->GetPrivateData(__uuidof(WgcD3D11CaptureFeedback),
                                         &size, object.GetAddressOf())) &&
        object) {
      object.As(&feedback);
    }
    return feedback;
  }
};

class WgcCaptureDemand final : public WgcD3D11CaptureFeedback {
 public:
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid,
                                           void** object) override {
    if (!object) return E_POINTER;
    if (riid == __uuidof(IUnknown) ||
        riid == __uuidof(WgcD3D11CaptureFeedback)) {
      *object = static_cast<WgcD3D11CaptureFeedback*>(this);
      AddRef();
      return S_OK;
    }
    *object = nullptr;
    return E_NOINTERFACE;
  }

  ULONG STDMETHODCALLTYPE AddRef() override {
    return refs_.fetch_add(1, std::memory_order_relaxed) + 1;
  }

  ULONG STDMETHODCALLTYPE Release() override {
    const ULONG refs = refs_.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (refs == 0) delete this;
    return refs;
  }

  void STDMETHODCALLTYPE EncoderStarted() override {
    encoders_.fetch_add(1, std::memory_order_relaxed);
    retry_after_.store(0, std::memory_order_relaxed);
  }

  void STDMETHODCALLTYPE EncoderStopped() override {
    encoders_.fetch_sub(1, std::memory_order_relaxed);
  }

  void STDMETHODCALLTYPE RequestCpuFrames() override {
    retry_after_.store(GetTickCount64() + 2000, std::memory_order_relaxed);
  }

  bool PrefersCpu() const {
    return encoders_.load(std::memory_order_relaxed) == 0 &&
           retry_after_.load(std::memory_order_relaxed) != 0;
  }

  bool TryNative() {
    if (encoders_.load(std::memory_order_relaxed) != 0) return true;
    ULONGLONG retry = retry_after_.load(std::memory_order_relaxed);
    if (retry == 0) return true;
    const ULONGLONG now = GetTickCount64();
    return now >= retry &&
           retry_after_.compare_exchange_strong(retry, now + 2000);
  }

 private:
  ~WgcCaptureDemand() = default;

  std::atomic<ULONG> refs_{1};
  std::atomic<unsigned> encoders_{0};
  std::atomic<ULONGLONG> retry_after_{0};
};

class WgcNv12Frames;
struct WgcNv12Scaler;

class WgcNv12Frame {
 public:
  ULONG AddRef() { return refs_.fetch_add(1, std::memory_order_relaxed) + 1; }
  ULONG Release() {
    const ULONG refs = refs_.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (refs == 0) delete this;
    return refs;
  }
  const MiniRtcNativeVideoFrame* Descriptor() const { return &frame_; }

 private:
  friend class WgcNv12Frames;

  bool Init(ID3D11Device* device, ID3D11VideoDevice* video,
            ID3D11VideoProcessorEnumerator* enumerator, UINT width,
            UINT height) {
    if (!device || width == 0 || height == 0 || ((width | height) & 1u) != 0 ||
        width > detail::kWgcMaxNv12Dimension ||
        height > detail::kWgcMaxNv12Dimension) {
      return false;
    }
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width;
    desc.Height = height;
    desc.Format = DXGI_FORMAT_NV12;
    desc.ArraySize = desc.MipLevels = desc.SampleDesc.Count = 1;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET;
    desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;

    Microsoft::WRL::ComPtr<IDXGIResource> dxgi;
    HANDLE handle = nullptr;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> output_texture;
    if (FAILED(device->CreateTexture2D(&desc, nullptr, &output_texture)) ||
        FAILED(output_texture.As(&key_)) || FAILED(output_texture.As(&dxgi)) ||
        FAILED(dxgi->GetSharedHandle(&handle)) || !handle) {
      return false;
    }
    if (video) {
      if (!enumerator) return false;
      D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC view{};
      view.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
      if (FAILED(video->CreateVideoProcessorOutputView(
              output_texture.Get(), enumerator, &view, &output_))) {
        return false;
      }
    } else {
      D3D11_RENDER_TARGET_VIEW_DESC view{};
      view.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
      view.Format = DXGI_FORMAT_R8_UNORM;
      if (FAILED(device->CreateRenderTargetView(output_texture.Get(), &view,
                                                &y_target_))) {
        return false;
      }
      view.Format = DXGI_FORMAT_R8G8_UNORM;
      if (FAILED(device->CreateRenderTargetView(output_texture.Get(), &view,
                                                &uv_target_))) {
        return false;
      }
    }

    texture_ = std::move(output_texture);
    frame_.struct_size = static_cast<uint32_t>(sizeof(frame_));
    frame_.type = MiniRtcNativeVideoFrameD3D11Nv12;
    frame_.width = width;
    frame_.height = height;
    frame_.payload.d3d11_nv12 = {texture_.Get(), handle, nullptr};
    frame_.owner = this;
    frame_.retain = [](void* p) { static_cast<WgcNv12Frame*>(p)->AddRef(); };
    frame_.release = [](void* p) { static_cast<WgcNv12Frame*>(p)->Release(); };
    frame_.copy_to_nv12 = &Readback;
    frame_.color_transfer = MiniRtcColorTransferSdr;
    frame_.bit_depth = MiniRtcVideoBitDepth8;
    feedback_ = WgcD3D11CaptureFeedback::Find(device);
    return true;
  }

  static inline const MiniRtcNativeVideoFrame* Scale(void* owner,
                                                     uint32_t width,
                                                     uint32_t height);

  static int Readback(void* owner, uint8_t* destination, size_t size) {
    auto& slot = *static_cast<WgcNv12Frame*>(owner);
    const UINT w = slot.frame_.width;
    const UINT h = slot.frame_.height;
    if (w == 0 || h == 0 || ((w | h) & 1u) != 0 ||
        w > detail::kWgcMaxNv12Dimension || h > detail::kWgcMaxNv12Dimension) {
      return -1;
    }
    const size_t pixels = static_cast<size_t>(w) * static_cast<size_t>(h);
    if (!destination || size < pixels + pixels / 2) return -1;
    if (slot.feedback_) slot.feedback_->RequestCpuFrames();

    std::lock_guard<std::mutex> lock(slot.readback_mutex_);
    const auto failed = [&](HRESULT hr) {
      if (slot.readback_failures_ &&
          slot.readback_failures_->fetch_add(1, std::memory_order_relaxed) + 1 ==
              detail::kWgcReadbackFailureLimit) {
        LOG_WARN(
            "WGC: repeated native NV12 readback failure, size={}x{}, hr=0x{:08X}",
            w, h, static_cast<uint32_t>(hr));
      }
      return -1;
    };

    Microsoft::WRL::ComPtr<ID3D11Device> device;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context;
    slot.texture_->GetDevice(&device);
    if (!device) return failed(E_FAIL);
    device->GetImmediateContext(&context);
    if (!context) return failed(E_FAIL);

    if (!slot.staging_) {
      D3D11_TEXTURE2D_DESC desc{};
      slot.texture_->GetDesc(&desc);
      desc.Usage = D3D11_USAGE_STAGING;
      desc.BindFlags = desc.MiscFlags = 0;
      desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
      const HRESULT hr = device->CreateTexture2D(&desc, nullptr, &slot.staging_);
      if (FAILED(hr)) return failed(hr);
    }

    HRESULT hr = slot.key_->AcquireSync(0, 100);
    if (hr != S_OK) return failed(hr);
    context->CopyResource(slot.staging_.Get(), slot.texture_.Get());
    hr = slot.key_->ReleaseSync(0);
    if (FAILED(hr)) return failed(hr);

    D3D11_MAPPED_SUBRESOURCE map{};
    hr = context->Map(slot.staging_.Get(), 0, D3D11_MAP_READ, 0, &map);
    if (FAILED(hr)) return failed(hr);

    int result = -1;
    if (map.pData && map.RowPitch >= w &&
        map.RowPitch <=
            static_cast<UINT>((std::numeric_limits<int>::max)())) {
      const auto* y = static_cast<const uint8_t*>(map.pData);
      const int pitch = static_cast<int>(map.RowPitch);
      const int width = static_cast<int>(w);
      const int height = static_cast<int>(h);
      result = libyuv::NV12Copy(
          y, pitch, y + static_cast<size_t>(map.RowPitch) * h, pitch,
          destination, width, destination + pixels, width, width, height);
    }
    context->Unmap(slot.staging_.Get(), 0);
    if (result != 0) return failed(E_FAIL);
    if (slot.readback_failures_) {
      slot.readback_failures_->store(0, std::memory_order_relaxed);
    }
    return 0;
  }

  std::atomic<ULONG> refs_{1};
  MiniRtcNativeVideoFrame frame_{};
  Microsoft::WRL::ComPtr<ID3D11Texture2D> texture_, staging_;
  Microsoft::WRL::ComPtr<IDXGIKeyedMutex> key_;
  Microsoft::WRL::ComPtr<ID3D11VideoProcessorOutputView> output_;
  Microsoft::WRL::ComPtr<ID3D11RenderTargetView> y_target_, uv_target_;
  std::mutex readback_mutex_;
  Microsoft::WRL::ComPtr<WgcD3D11CaptureFeedback> feedback_;
  std::shared_ptr<std::atomic_uint> readback_failures_;
  std::shared_ptr<WgcNv12Scaler> scaler_;
};

class WgcNv12Frames {
 public:
  explicit WgcNv12Frames(ID3D11Device* device,
                         std::shared_ptr<std::atomic_uint> readback_failures =
                             std::make_shared<std::atomic_uint>(0))
      : readback_failures_(std::move(readback_failures)), device_(device) {}

  static std::unique_ptr<WgcNv12Frames> CreateForCapture(
      ID3D11Device* device, UINT vendor_id,
      Microsoft::WRL::ComPtr<WgcCaptureDemand>& demand) {
    if (!device) return nullptr;
    const bool use_mft_feedback = detail::WgcUsesCaptureAdapterMft(vendor_id);
    bool supported_vendor = use_mft_feedback;
#if defined(USE_CUDA) && USE_CUDA
    supported_vendor =
        supported_vendor || (vendor_id == detail::kWgcNvidiaAdapterVendorId);
#endif
    if (!supported_vendor) return nullptr;

    if (!detail::PinWgcPluginModule()) {
      LOG_WARN("WGC: could not pin plugin module; using CPU conversion");
      return nullptr;
    }

    if (use_mft_feedback && !demand) {
      Microsoft::WRL::ComPtr<WgcCaptureDemand> feedback;
      feedback.Attach(new WgcCaptureDemand());
      if (FAILED(device->SetPrivateDataInterface(
              __uuidof(WgcD3D11CaptureFeedback), feedback.Get()))) {
        return nullptr;
      }
      demand = std::move(feedback);
    }
    return std::make_unique<WgcNv12Frames>(device);
  }

  bool HasAvailableOutput() const {
    if (disabled_ || HasPersistentReadbackFailure()) return false;
    return std::any_of(slots_.begin(), slots_.end(), [](const auto& slot) {
      return !slot || slot->refs_.load(std::memory_order_acquire) == 1;
    });
  }

  bool HasPersistentReadbackFailure() const {
    return readback_failures_ &&
           readback_failures_->load(std::memory_order_relaxed) >=
               detail::kWgcReadbackFailureLimit;
  }

  inline Microsoft::WRL::ComPtr<WgcNv12Frame> Convert(ID3D11Texture2D* desktop);

 private:
  friend class WgcNv12Frame;
  friend struct WgcNv12Scaler;

  inline Microsoft::WRL::ComPtr<WgcNv12Frame> Convert(ID3D11Texture2D* texture,
                                                      UINT width, UINT height);
  inline bool Init(const D3D11_TEXTURE2D_DESC& desc, UINT width, UINT height);

  bool InitBgraShaders() {
    bgra_view_.Reset();
    vertex_shader_.Reset();
    y_shader_.Reset();
    uv_shader_.Reset();
    const auto compile = [](const char* entry, const char* profile,
                            ID3DBlob** code) {
      return D3DCompile(detail::kWgcBgraToNv12Shader,
                        sizeof(detail::kWgcBgraToNv12Shader) - 1, nullptr,
                        nullptr, nullptr, entry, profile, 0, 0, code, nullptr);
    };
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> bgra_view;
    Microsoft::WRL::ComPtr<ID3DBlob> vertex;
    Microsoft::WRL::ComPtr<ID3D11VertexShader> vertex_shader;
    if (FAILED(device_->CreateShaderResourceView(source_.Get(), nullptr,
                                                 &bgra_view)) ||
        FAILED(compile("FullscreenTriangle", "vs_4_0", &vertex)) ||
        FAILED(device_->CreateVertexShader(vertex->GetBufferPointer(),
                                           vertex->GetBufferSize(), nullptr,
                                           &vertex_shader))) {
      return false;
    }
    const auto create_pixel_shader =
        [&](const char* entry,
            Microsoft::WRL::ComPtr<ID3D11PixelShader>& shader) {
          Microsoft::WRL::ComPtr<ID3DBlob> code;
          return SUCCEEDED(compile(entry, "ps_4_0", &code)) &&
                 SUCCEEDED(device_->CreatePixelShader(code->GetBufferPointer(),
                                                      code->GetBufferSize(),
                                                      nullptr, &shader));
        };
    Microsoft::WRL::ComPtr<ID3D11PixelShader> y_shader, uv_shader;
    if (!create_pixel_shader("Luma", y_shader) ||
        !create_pixel_shader("Chroma", uv_shader)) {
      return false;
    }
    bgra_view_ = std::move(bgra_view);
    vertex_shader_ = std::move(vertex_shader);
    y_shader_ = std::move(y_shader);
    uv_shader_ = std::move(uv_shader);
    return true;
  }

  void DrawNv12(const WgcNv12Frame& slot) {
    context_->IASetInputLayout(nullptr);
    context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context_->VSSetShader(vertex_shader_.Get(), nullptr, 0);
    context_->GSSetShader(nullptr, nullptr, 0);
    context_->RSSetState(nullptr);
    context_->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFFu);
    context_->OMSetDepthStencilState(nullptr, 0);
    context_->PSSetShaderResources(0, 1, bgra_view_.GetAddressOf());
    const auto draw = [&](ID3D11RenderTargetView* target,
                          ID3D11PixelShader* shader, float scale) {
      const D3D11_VIEWPORT viewport{
          0.0f, 0.0f, static_cast<float>(output_width_) * scale,
          static_cast<float>(output_height_) * scale, 0.0f, 1.0f};
      context_->RSSetViewports(1, &viewport);
      context_->OMSetRenderTargets(1, &target, nullptr);
      context_->PSSetShader(shader, nullptr, 0);
      context_->Draw(3, 0);
    };
    draw(slot.y_target_.Get(), y_shader_.Get(), 1.0f);
    draw(slot.uv_target_.Get(), uv_shader_.Get(), 0.5f);
    ID3D11ShaderResourceView* no_input = nullptr;
    context_->PSSetShaderResources(0, 1, &no_input);
    context_->OMSetRenderTargets(0, nullptr, nullptr);
  }

  HRESULT ProcessFrame(ID3D11Texture2D* texture, const WgcNv12Frame& slot) {
    if (source_) {
      if (source_width_ == output_width_ && source_height_ == output_height_) {
        context_->CopyResource(source_.Get(), texture);
      } else {
        const D3D11_BOX box{0u, 0u, 0u, output_width_, output_height_, 1u};
        context_->CopySubresourceRegion(source_.Get(), 0, 0, 0, 0, texture, 0,
                                        &box);
      }
    }
    if (bgra_view_) {
      DrawNv12(slot);
      return S_OK;
    }
    Microsoft::WRL::ComPtr<ID3D11VideoProcessorInputView> view = input_;
    if (!view) {
      D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC desc{};
      desc.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
      const HRESULT hr = video_->CreateVideoProcessorInputView(
          texture, enumerator_.Get(), &desc, &view);
      if (FAILED(hr)) return hr;
    }
    D3D11_VIDEO_PROCESSOR_STREAM stream{};
    stream.Enable = TRUE;
    stream.pInputSurface = view.Get();
    return video_context_->VideoProcessorBlt(processor_.Get(),
                                             slot.output_.Get(), 0, 1, &stream);
  }

  std::shared_ptr<std::atomic_uint> readback_failures_;
  std::shared_ptr<WgcNv12Scaler> scaler_;
  UINT source_width_ = 0;
  UINT source_height_ = 0;
  UINT output_width_ = 0;
  UINT output_height_ = 0;
  Microsoft::WRL::ComPtr<ID3D11Device> device_;
  Microsoft::WRL::ComPtr<ID3D11DeviceContext> context_;
  Microsoft::WRL::ComPtr<ID3D11VideoDevice> video_;
  Microsoft::WRL::ComPtr<ID3D11VideoContext> video_context_;
  Microsoft::WRL::ComPtr<ID3D11VideoProcessorEnumerator> enumerator_;
  Microsoft::WRL::ComPtr<ID3D11VideoProcessor> processor_;
  Microsoft::WRL::ComPtr<ID3D11Texture2D> source_;
  Microsoft::WRL::ComPtr<ID3D11VideoProcessorInputView> input_;
  Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> bgra_view_;
  Microsoft::WRL::ComPtr<ID3D11VertexShader> vertex_shader_;
  Microsoft::WRL::ComPtr<ID3D11PixelShader> y_shader_, uv_shader_;
  // Keep 3 slots to match NvEncoderD3D11's 3-entry shared texture cache.
  std::array<Microsoft::WRL::ComPtr<WgcNv12Frame>, 3> slots_;
  bool disabled_ = false;
};

struct WgcNv12Scaler {
  struct Size {
    UINT width = 0;
    UINT height = 0;
    std::unique_ptr<WgcNv12Frames> outputs;
  };
  std::mutex mutex;
  std::array<Size, 2> sizes;
  size_t next = 0;
};

inline Microsoft::WRL::ComPtr<WgcNv12Frame> WgcNv12Frames::Convert(
    ID3D11Texture2D* desktop) {
  if (!desktop) return {};
  D3D11_TEXTURE2D_DESC desc{};
  desktop->GetDesc(&desc);
  // Floor-align odd window surfaces to even NV12 dimensions in GPU so window
  // capture retains D3D11 zero-copy instead of falling back to CPU readback.
  const UINT even_width = desc.Width & ~1u;
  const UINT even_height = desc.Height & ~1u;
  if (desc.Format != DXGI_FORMAT_B8G8R8A8_UNORM || even_width == 0 ||
      even_height == 0 || desc.Width > detail::kWgcMaxNv12Dimension ||
      desc.Height > detail::kWgcMaxNv12Dimension) {
    return {};
  }
  return Convert(desktop, even_width, even_height);
}

inline Microsoft::WRL::ComPtr<WgcNv12Frame> WgcNv12Frames::Convert(
    ID3D11Texture2D* texture, UINT width, UINT height) {
  if (disabled_ || !texture || !device_) return {};
  D3D11_TEXTURE2D_DESC desc{};
  texture->GetDesc(&desc);
  if (context_ &&
      (source_width_ != desc.Width || source_height_ != desc.Height ||
       output_width_ != width || output_height_ != height)) {
    *this = WgcNv12Frames(device_.Get(), readback_failures_);
  }
  if (!context_ && !Init(desc, width, height)) {
    disabled_ = true;
    LOG_WARN(
        "WGC: BGRA to NV12 GPU conversion unavailable; using CPU conversion");
    return {};
  }
  for (auto& slot : slots_) {
    if (!slot) {
      slot.Attach(new WgcNv12Frame);
      if (!slot->Init(device_.Get(), video_.Get(), enumerator_.Get(), width,
                      height)) {
        slot.Reset();
        disabled_ = true;
        LOG_WARN("WGC: shared NV12 output unavailable; using CPU conversion");
        return {};
      }
      slot->scaler_ = scaler_;
      slot->readback_failures_ = readback_failures_;
      if (scaler_) {
        slot->frame_.payload.d3d11_nv12.scale = &WgcNv12Frame::Scale;
      }
    }
    if (slot->refs_.load(std::memory_order_acquire) != 1) continue;
    const HRESULT acquired = slot->key_->AcquireSync(0, 0);
    if (acquired == WAIT_TIMEOUT) continue;
    if (acquired != S_OK) {
      disabled_ = true;
      LOG_WARN(
          "WGC: acquiring shared NV12 surface failed (0x{:08X}); using CPU "
          "conversion",
          static_cast<uint32_t>(acquired));
      return {};
    }
    const HRESULT blt = ProcessFrame(texture, *slot.Get());
    const HRESULT released = slot->key_->ReleaseSync(0);
    if (FAILED(blt) || FAILED(released)) {
      disabled_ = true;
      LOG_WARN(
          "WGC: NV12 GPU conversion failed (0x{:08X}, 0x{:08X}); using CPU "
          "conversion",
          static_cast<uint32_t>(blt), static_cast<uint32_t>(released));
      return {};
    }
    return slot;
  }
  return {};
}

inline bool WgcNv12Frames::Init(const D3D11_TEXTURE2D_DESC& desc, UINT width,
                                UINT height) {
  device_->GetImmediateContext(&context_);
  if (!context_) return false;
  Microsoft::WRL::ComPtr<ID3D10Multithread> multithread;
  if (FAILED(context_.As(&multithread))) return false;
  multithread->SetMultithreadProtected(TRUE);

  source_width_ = desc.Width;
  source_height_ = desc.Height;
  output_width_ = width;
  output_height_ = height;
  if (desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM) {
    scaler_ = std::make_shared<WgcNv12Scaler>();
    auto source_desc = desc;
    source_desc.Width = width;
    source_desc.Height = height;
    source_desc.Usage = D3D11_USAGE_DEFAULT;
    source_desc.CPUAccessFlags = source_desc.MiscFlags = 0;
    if ((desc.Width & ~1u) == width && (desc.Height & ~1u) == height) {
      source_desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
      if (SUCCEEDED(device_->CreateTexture2D(&source_desc, nullptr, &source_)) &&
          InitBgraShaders()) {
        return true;
      }
      bgra_view_.Reset();
      vertex_shader_.Reset();
      y_shader_.Reset();
      uv_shader_.Reset();
      source_.Reset();
      LOG_WARN(
          "WGC: BGRA->NV12 shader init failed ({}x{} -> {}x{}); falling back "
          "to video processor",
          desc.Width, desc.Height, width, height);
    }
    source_desc.BindFlags = D3D11_BIND_RENDER_TARGET;
    if (FAILED(device_->CreateTexture2D(&source_desc, nullptr, &source_))) {
      return false;
    }
  }

  if (FAILED(device_.As(&video_)) || FAILED(context_.As(&video_context_))) {
    return false;
  }
  const UINT input_width = source_ ? width : desc.Width;
  const UINT input_height = source_ ? height : desc.Height;
  D3D11_VIDEO_PROCESSOR_CONTENT_DESC content{};
  content.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
  content.InputWidth = input_width;
  content.InputHeight = input_height;
  content.OutputWidth = width;
  content.OutputHeight = height;
  content.InputFrameRate = content.OutputFrameRate = {60, 1};
  content.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;
  UINT input = 0, output = 0;
  if (FAILED(video_->CreateVideoProcessorEnumerator(&content, &enumerator_)) ||
      FAILED(enumerator_->CheckVideoProcessorFormat(desc.Format, &input)) ||
      !(input & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_INPUT) ||
      FAILED(
          enumerator_->CheckVideoProcessorFormat(DXGI_FORMAT_NV12, &output)) ||
      !(output & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_OUTPUT) ||
      FAILED(video_->CreateVideoProcessor(enumerator_.Get(), 0, &processor_))) {
    return false;
  }

  if (source_) {
    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC view{};
    view.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
    if (FAILED(video_->CreateVideoProcessorInputView(
            source_.Get(), enumerator_.Get(), &view, &input_))) {
      return false;
    }
  }

  D3D11_VIDEO_PROCESSOR_COLOR_SPACE rgb{}, yuv{};
  rgb.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255;
  yuv.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
  yuv.YCbCr_Matrix = 0;  // BT.601, matching libyuv::ARGBToNV12.
  video_context_->VideoProcessorSetStreamColorSpace(
      processor_.Get(), 0, desc.Format == DXGI_FORMAT_NV12 ? &yuv : &rgb);
  video_context_->VideoProcessorSetOutputColorSpace(processor_.Get(), &yuv);
  video_context_->VideoProcessorSetStreamFrameFormat(
      processor_.Get(), 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
  const RECT src{0, 0, static_cast<LONG>(input_width),
                 static_cast<LONG>(input_height)};
  const RECT dst{0, 0, static_cast<LONG>(width), static_cast<LONG>(height)};
  video_context_->VideoProcessorSetStreamSourceRect(processor_.Get(), 0, TRUE,
                                                    &src);
  video_context_->VideoProcessorSetStreamDestRect(processor_.Get(), 0, TRUE,
                                                  &dst);
  video_context_->VideoProcessorSetOutputTargetRect(processor_.Get(), TRUE,
                                                    &dst);
  video_context_->VideoProcessorSetStreamAutoProcessingMode(processor_.Get(), 0,
                                                            FALSE);
  return true;
}

inline const MiniRtcNativeVideoFrame* WgcNv12Frame::Scale(void* owner,
                                                          uint32_t width,
                                                          uint32_t height) {
  auto& slot = *static_cast<WgcNv12Frame*>(owner);
  if (!width || !height || ((width | height) & 1u) != 0 ||
      width > slot.frame_.width || height > slot.frame_.height ||
      !slot.scaler_) {
    return nullptr;
  }
  auto& scaler = *slot.scaler_;
  std::lock_guard<std::mutex> lock(scaler.mutex);
  WgcNv12Frames* outputs = nullptr;
  for (auto& size : scaler.sizes) {
    if (size.width == width && size.height == height) {
      outputs = size.outputs.get();
    }
  }
  if (!outputs) {
    Microsoft::WRL::ComPtr<ID3D11Device> device;
    slot.texture_->GetDevice(&device);
    if (!device) return nullptr;
    auto& size = scaler.sizes[scaler.next];
    scaler.next = (scaler.next + 1) % scaler.sizes.size();
    size = {width, height,
            std::make_unique<WgcNv12Frames>(device.Get(),
                                            slot.readback_failures_)};
    outputs = size.outputs.get();
  }
  if (slot.key_->AcquireSync(0, 100) != S_OK) return nullptr;
  auto scaled = outputs->Convert(slot.texture_.Get(), width, height);
  if (FAILED(slot.key_->ReleaseSync(0)) || !scaled) return nullptr;
  return scaled.Detach()->Descriptor();
}

}  // namespace crossdesk
#endif
