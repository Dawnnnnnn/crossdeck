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
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <utility>

#ifndef CROSSDESK_DXGI_COLOR_MATH_ONLY
#define CROSSDESK_WGC_DEFINED_COLOR_MATH_ONLY 1
#define CROSSDESK_DXGI_COLOR_MATH_ONLY 1
#endif
#include "dxgi_nv12_frames.h"
#ifdef CROSSDESK_WGC_DEFINED_COLOR_MATH_ONLY
#undef CROSSDESK_DXGI_COLOR_MATH_ONLY
#undef CROSSDESK_WGC_DEFINED_COLOR_MATH_ONLY
#endif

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
// Render directly via pixel shaders with exact DXGI parity:
//   - BT.709 Full Range NV12 (full-resolution Y + centered 2x2 averaged UV)
//   - BT.709 Full Range AYUV 4:4:4 (DXGI_FORMAT_AYUV via R8G8B8A8_UNORM RTV)
//   - Legacy BT.601 Limited NV12 fallback
inline constexpr char kWgcBgraToNv12Shader[] = R"hlsl(
Texture2D<float4> desktop : register(t0);

float4 FullscreenTriangle(uint vertex : SV_VertexID) : SV_Position {
  return float4(float2((vertex << 1) & 2, vertex & 2) * float2(2, -2)
                    + float2(-1, 1), 0, 1);
}

float LumaBt709Full(float4 position : SV_Position) : SV_Target {
  float3 rgb = desktop.Load(int3(int2(position.xy), 0)).rgb;
  return saturate(dot(rgb, float3(0.2126, 0.7152, 0.0722)));
}

float2 ChromaBt709Full(float4 position : SV_Position) : SV_Target {
  int3 p = int3(int2(position.xy) * 2, 0);
  float3 rgb = (desktop.Load(p).rgb +
                desktop.Load(p, int2(1, 0)).rgb +
                desktop.Load(p, int2(0, 1)).rgb +
                desktop.Load(p, int2(1, 1)).rgb) * 0.25;
  float u = dot(rgb, float3(-0.114572106, -0.385427894, 0.5)) + (128.0 / 255.0);
  float v = dot(rgb, float3(0.5, -0.454152908, -0.045847092)) + (128.0 / 255.0);
  return saturate(float2(u, v));
}

float4 AyuvBt709Full(float4 position : SV_Position) : SV_Target {
  float3 rgb = desktop.Load(int3(int2(position.xy), 0)).rgb;
  float y = dot(rgb, float3(0.2126, 0.7152, 0.0722));
  float u = dot(rgb, float3(-0.114572106, -0.385427894, 0.5)) + (128.0 / 255.0);
  float v = dot(rgb, float3(0.5, -0.454152908, -0.045847092)) + (128.0 / 255.0);
  return float4(saturate(v), saturate(u), saturate(y), 1.0);
}

float LumaBt601Limited(float4 position : SV_Position) : SV_Target {
  float3 rgb = desktop.Load(int3(int2(position.xy), 0)).rgb;
  return (dot(rgb, float3(65.481, 128.553, 24.966)) + 16.0) / 255.0;
}

float2 ChromaBt601Limited(float4 position : SV_Position) : SV_Target {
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

// FP16 scRGB (1.0 == 80 nits, linear BT.709 primaries with negative wide-gamut
// excursions) -> linear BT.2020 -> SMPTE ST 2084 PQ -> 10-bit BT.2020 YCbCr
// packed MSB-aligned into DXGI_FORMAT_P010 via R16_UNORM / R16G16_UNORM RTVs.
inline constexpr char kWgcScRgbToP010Shader[] = R"hlsl(
Texture2D<float4> scRgbFrame : register(t0);
cbuffer HdrP010Constants : register(b0) {
  float scRgbToPqScale;
  float fullRangeFlag;
  float2 reserved;
};

float4 FullscreenTriangle(uint vertex : SV_VertexID) : SV_Position {
  return float4(float2((vertex << 1) & 2, vertex & 2) * float2(2, -2)
                    + float2(-1, 1), 0, 1);
}

float SanitizeScRgb(float channel) {
  uint bits = asuint(channel);
  if ((bits & 0x7f800000u) == 0x7f800000u)
    return bits == 0x7f800000u ? 125.0 : 0.0;
  return channel;
}

float3 CompressNegativeBt2020(float3 rgb) {
  float lowest = min(rgb.r, min(rgb.g, rgb.b));
  if (lowest >= -1e-5) return max(rgb, float3(0.0, 0.0, 0.0));
  float luminance = dot(rgb, float3(0.2627, 0.6780, 0.0593));
  if (luminance <= 0.0) return float3(0.0, 0.0, 0.0);
  float chromaScale = luminance / (luminance - lowest);
  return max((rgb - lowest) * chromaScale, float3(0.0, 0.0, 0.0));
}

float3 LinearToPqSt2084(float3 linearRgb) {
  const float m1 = 0.1593017578125;
  const float m2 = 78.84375;
  const float c1 = 0.8359375;
  const float c2 = 18.8515625;
  const float c3 = 18.6875;
  float3 y = saturate(linearRgb);
  float3 ym1 = pow(max(y, float3(1e-12, 1e-12, 1e-12)), m1);
  float3 pq = pow(saturate((c1 + c2 * ym1) / (1.0 + c3 * ym1)), m2);
  return lerp(float3(0.0, 0.0, 0.0), pq, step(1e-12, y));
}

float3 LoadPqBt2020(int3 coord) {
  float3 raw = scRgbFrame.Load(coord).rgb;
  float3 sc = float3(SanitizeScRgb(raw.r), SanitizeScRgb(raw.g), SanitizeScRgb(raw.b));
  float3 bt2020;
  bt2020.r = dot(sc, float3(0.6274039, 0.3292830, 0.0433131));
  bt2020.g = dot(sc, float3(0.0690973, 0.9195404, 0.0113623));
  bt2020.b = dot(sc, float3(0.0163914, 0.0880133, 0.8955953));
  bt2020 = CompressNegativeBt2020(bt2020) * scRgbToPqScale;
  return LinearToPqSt2084(bt2020);
}

float QuantizeP010(float code10) {
  float c = floor(clamp(code10, 0.0, 1023.0) + 0.5);
  return (c * 64.0) / 65535.0;
}

float LumaP010(float4 position : SV_Position) : SV_Target {
  float3 pq = LoadPqBt2020(int3(int2(position.xy), 0));
  float y = dot(pq, float3(0.2627, 0.6780, 0.0593));
  float code10 = lerp(64.0 + 876.0 * y, 1023.0 * y, fullRangeFlag);
  return QuantizeP010(code10);
}

float2 ChromaP010(float4 position : SV_Position) : SV_Target {
  int3 p = int3(int2(position.xy) * 2, 0);
  float3 pq = (LoadPqBt2020(p) +
               LoadPqBt2020(p + int3(1, 0, 0)) +
               LoadPqBt2020(p + int3(0, 1, 0)) +
               LoadPqBt2020(p + int3(1, 1, 0))) * 0.25;
  float cb = dot(pq, float3(-0.1396300627, -0.3603699373, 0.5));
  float cr = dot(pq, float3(0.5, -0.4597857046, -0.0402142954));
  float u10 = lerp(512.0 + 896.0 * cb, 512.0 + 1022.0 * cb, fullRangeFlag);
  float v10 = lerp(512.0 + 896.0 * cr, 512.0 + 1022.0 * cr, fullRangeFlag);
  return float2(QuantizeP010(u10), QuantizeP010(v10));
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
            UINT height, bool bt709_full_range) {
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

    is_ayuv444_ = false;
    is_p010_ = false;
    p010_full_range_ = false;
    bt709_full_range_ = bt709_full_range;
    texture_ = std::move(output_texture);
    frame_ = {};
    frame_.struct_size = static_cast<uint32_t>(sizeof(frame_));
    frame_.type = MiniRtcNativeVideoFrameD3D11Nv12;
    frame_.width = width;
    frame_.height = height;
    frame_.payload.d3d11_nv12 = {texture_.Get(), handle, nullptr};
    frame_.owner = this;
    frame_.retain = [](void* p) { static_cast<WgcNv12Frame*>(p)->AddRef(); };
    frame_.release = [](void* p) { static_cast<WgcNv12Frame*>(p)->Release(); };
    frame_.copy_to_nv12 = &Readback;
    frame_.color_matrix =
        bt709_full_range ? MiniRtcColorMatrixBt709 : MiniRtcColorMatrixBt601;
    frame_.color_range =
        bt709_full_range ? MiniRtcColorRangeFull : MiniRtcColorRangeLimited;
    frame_.color_transfer = MiniRtcColorTransferSdr;
    frame_.bit_depth = MiniRtcVideoBitDepth8;
    feedback_ = WgcD3D11CaptureFeedback::Find(device);
    return true;
  }

  bool InitAyuv444(ID3D11Device* device, UINT width, UINT height) {
    if (!device || width == 0 || height == 0 || ((width | height) & 1u) != 0 ||
        width > detail::kWgcMaxNv12Dimension ||
        height > detail::kWgcMaxNv12Dimension) {
      return false;
    }
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width;
    desc.Height = height;
    desc.Format = DXGI_FORMAT_AYUV;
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
    D3D11_RENDER_TARGET_VIEW_DESC view{};
    view.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    view.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    if (FAILED(device->CreateRenderTargetView(output_texture.Get(), &view,
                                              &ayuv_target_))) {
      return false;
    }

    is_ayuv444_ = true;
    is_p010_ = false;
    p010_full_range_ = false;
    bt709_full_range_ = true;
    texture_ = std::move(output_texture);
    frame_ = {};
    frame_.struct_size = static_cast<uint32_t>(sizeof(frame_));
    frame_.type = MiniRtcNativeVideoFrameD3D11Ayuv444;
    frame_.width = width;
    frame_.height = height;
    frame_.payload.d3d11_ayuv444 = {texture_.Get(), handle, nullptr};
    frame_.owner = this;
    frame_.retain = [](void* p) { static_cast<WgcNv12Frame*>(p)->AddRef(); };
    frame_.release = [](void* p) { static_cast<WgcNv12Frame*>(p)->Release(); };
    frame_.copy_to_nv12 = &Readback;
    frame_.color_matrix = MiniRtcColorMatrixBt709;
    frame_.color_range = MiniRtcColorRangeFull;
    frame_.color_transfer = MiniRtcColorTransferSdr;
    frame_.bit_depth = MiniRtcVideoBitDepth8;
    feedback_ = WgcD3D11CaptureFeedback::Find(device);
    return true;
  }

  bool InitP010(ID3D11Device* device, UINT width, UINT height, bool full_range,
                float sdr_white_nits, const MiniRtcHdrMetadata& hdr_metadata) {
    if (!device || width == 0 || height == 0 || ((width | height) & 1u) != 0 ||
        width > detail::kWgcMaxNv12Dimension ||
        height > detail::kWgcMaxNv12Dimension) {
      return false;
    }
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width;
    desc.Height = height;
    desc.Format = DXGI_FORMAT_P010;
    desc.ArraySize = desc.MipLevels = desc.SampleDesc.Count = 1;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> output_texture;
    if (FAILED(device->CreateTexture2D(&desc, nullptr, &output_texture))) {
      desc.BindFlags = D3D11_BIND_RENDER_TARGET;
      if (FAILED(device->CreateTexture2D(&desc, nullptr, &output_texture))) {
        return false;
      }
    }
    Microsoft::WRL::ComPtr<IDXGIResource> dxgi;
    HANDLE handle = nullptr;
    if (FAILED(output_texture.As(&key_)) || FAILED(output_texture.As(&dxgi)) ||
        FAILED(dxgi->GetSharedHandle(&handle)) || !handle) {
      return false;
    }

    D3D11_RENDER_TARGET_VIEW_DESC view{};
    view.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    view.Format = DXGI_FORMAT_R16_UNORM;
    if (FAILED(device->CreateRenderTargetView(output_texture.Get(), &view,
                                              &y_target_))) {
      return false;
    }
    view.Format = DXGI_FORMAT_R16G16_UNORM;
    if (FAILED(device->CreateRenderTargetView(output_texture.Get(), &view,
                                              &uv_target_))) {
      return false;
    }

    is_ayuv444_ = false;
    is_p010_ = true;
    p010_full_range_ = full_range;
    bt709_full_range_ = false;
    hdr_sdr_white_nits_ =
        (std::isfinite(sdr_white_nits) && sdr_white_nits >= 40.0f)
            ? sdr_white_nits
            : dxgi_color::kDefaultSdrWhiteNits;
    texture_ = std::move(output_texture);
    frame_ = {};
    frame_.struct_size = static_cast<uint32_t>(sizeof(frame_));
    frame_.type = MiniRtcNativeVideoFrameD3D11P010;
    frame_.width = width;
    frame_.height = height;
    frame_.payload.d3d11_p010 = {texture_.Get(), handle, nullptr};
    frame_.owner = this;
    frame_.retain = [](void* p) { static_cast<WgcNv12Frame*>(p)->AddRef(); };
    frame_.release = [](void* p) { static_cast<WgcNv12Frame*>(p)->Release(); };
    frame_.copy_to_nv12 = &Readback;
    frame_.color_matrix = MiniRtcColorMatrixBt2020;
    frame_.color_range =
        full_range ? MiniRtcColorRangeFull : MiniRtcColorRangeLimited;
    frame_.color_transfer = MiniRtcColorTransferPqSt2084;
    frame_.bit_depth = MiniRtcVideoBitDepth10;
    frame_.hdr_metadata = hdr_metadata;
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
            "WGC: repeated native {} readback failure, size={}x{}, hr=0x{:08X}",
            slot.is_p010_ ? "P010" : slot.is_ayuv444_ ? "AYUV444" : "NV12", w,
            h, static_cast<uint32_t>(hr));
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

    bool ok = false;
    const UINT min_row_pitch =
        slot.is_ayuv444_ ? (w * 4u) : (slot.is_p010_ ? (w * 2u) : w);
    if (map.pData && map.RowPitch >= min_row_pitch &&
        map.RowPitch <=
            static_cast<UINT>((std::numeric_limits<int>::max)())) {
      const auto* src = static_cast<const uint8_t*>(map.pData);
      if (slot.is_p010_) {
        ok = dxgi_color::ConvertBt2020PqP010ToBt601LimitedNv12(
            src, map.RowPitch, src + static_cast<size_t>(map.RowPitch) * h,
            map.RowPitch, destination, size, w, h, slot.p010_full_range_,
            slot.hdr_sdr_white_nits_);
      } else if (slot.is_ayuv444_) {
        ok = dxgi_color::ConvertBt709FullAyuvToBt601LimitedNv12(
            src, map.RowPitch, destination, size, w, h);
      } else if (slot.bt709_full_range_) {
        ok = dxgi_color::ConvertBt709FullNv12ToBt601LimitedNv12(
            src, map.RowPitch, src + static_cast<size_t>(map.RowPitch) * h,
            map.RowPitch, destination, size, w, h);
      } else {
        const int pitch = static_cast<int>(map.RowPitch);
        const int width = static_cast<int>(w);
        const int height = static_cast<int>(h);
        ok = libyuv::NV12Copy(
                 src, pitch, src + static_cast<size_t>(map.RowPitch) * h, pitch,
                 destination, width, destination + pixels, width, width,
                 height) == 0;
      }
    }
    context->Unmap(slot.staging_.Get(), 0);
    if (!ok) return failed(E_FAIL);
    if (slot.readback_failures_) {
      slot.readback_failures_->store(0, std::memory_order_relaxed);
    }
    return 0;
  }

  std::atomic<ULONG> refs_{1};
  MiniRtcNativeVideoFrame frame_{};
  bool is_ayuv444_ = false;
  bool is_p010_ = false;
  bool p010_full_range_ = false;
  bool bt709_full_range_ = true;
  float hdr_sdr_white_nits_ = dxgi_color::kDefaultSdrWhiteNits;
  Microsoft::WRL::ComPtr<ID3D11Texture2D> texture_, staging_;
  Microsoft::WRL::ComPtr<IDXGIKeyedMutex> key_;
  Microsoft::WRL::ComPtr<ID3D11VideoProcessorOutputView> output_;
  Microsoft::WRL::ComPtr<ID3D11RenderTargetView> y_target_, uv_target_,
      ayuv_target_;
  std::mutex readback_mutex_;
  Microsoft::WRL::ComPtr<WgcD3D11CaptureFeedback> feedback_;
  std::shared_ptr<std::atomic_uint> readback_failures_;
  std::shared_ptr<WgcNv12Scaler> scaler_;
};

class WgcNv12Frames {
 public:
  explicit WgcNv12Frames(ID3D11Device* device,
                         std::shared_ptr<std::atomic_uint> readback_failures =
                             std::make_shared<std::atomic_uint>(0),
                         bool prefer_bt709_full_range = true,
                         bool prefer_ayuv444 = false)
      : readback_failures_(std::move(readback_failures)),
        device_(device),
        prefer_bt709_full_range_(prefer_bt709_full_range),
        prefer_ayuv444_(prefer_ayuv444) {}

  static std::unique_ptr<WgcNv12Frames> CreateForCapture(
      ID3D11Device* device, UINT vendor_id,
      Microsoft::WRL::ComPtr<WgcCaptureDemand>& demand,
      bool prefer_ayuv444 = false) {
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
    return std::make_unique<WgcNv12Frames>(
        device, std::make_shared<std::atomic_uint>(0),
        /*prefer_bt709_full_range=*/true, prefer_ayuv444);
  }

  void SetPreferAyuv444(bool enabled) { prefer_ayuv444_ = enabled; }
  bool PreferAyuv444() const { return prefer_ayuv444_; }
  bool IsAyuv444Disabled() const { return ayuv_disabled_; }
  bool IsAyuv444Active() const {
    return prefer_ayuv444_ && !ayuv_disabled_ && ayuv_shader_ != nullptr;
  }
  bool IsP010Disabled() const { return p010_disabled_; }
  bool HasP010Resources() const {
    return p010_vertex_shader_ != nullptr || hdr_source_ != nullptr ||
           std::any_of(p010_slots_.begin(), p010_slots_.end(),
                       [](const auto& slot) { return slot != nullptr; });
  }
  void ReleaseP010Resources() {
    p010_slots_ = {};
    hdr_view_.Reset();
    hdr_source_.Reset();
    p010_vertex_shader_.Reset();
    p010_y_shader_.Reset();
    p010_uv_shader_.Reset();
    p010_constants_.Reset();
    p010_source_width_ = 0;
    p010_source_height_ = 0;
    p010_width_ = 0;
    p010_height_ = 0;
    p010_logged_ = false;
  }

  bool HasAvailableOutput() const {
    if (disabled_ || HasPersistentReadbackFailure()) return false;
    const auto& active_slots =
        (prefer_ayuv444_ && !ayuv_disabled_) ? ayuv_slots_ : slots_;
    return std::any_of(active_slots.begin(), active_slots.end(),
                       [](const auto& slot) {
                         return !slot ||
                                slot->refs_.load(std::memory_order_acquire) == 1;
                       });
  }

  bool HasPersistentReadbackFailure() const {
    return readback_failures_ &&
           readback_failures_->load(std::memory_order_relaxed) >=
               detail::kWgcReadbackFailureLimit;
  }

  inline Microsoft::WRL::ComPtr<WgcNv12Frame> Convert(ID3D11Texture2D* desktop);
  inline Microsoft::WRL::ComPtr<WgcNv12Frame> ConvertP010(
      ID3D11Texture2D* fp16_desktop, float sdr_white_scale,
      const MiniRtcHdrMetadata& hdr_metadata);

 private:
  friend class WgcNv12Frame;
  friend struct WgcNv12Scaler;

  inline Microsoft::WRL::ComPtr<WgcNv12Frame> Convert(ID3D11Texture2D* texture,
                                                      UINT width, UINT height);
  inline Microsoft::WRL::ComPtr<WgcNv12Frame> ConvertAyuv(
      ID3D11Texture2D* texture, UINT width, UINT height);
  inline bool EnsureContext();
  inline bool Init(const D3D11_TEXTURE2D_DESC& desc, UINT width, UINT height);
  inline bool InitP010Shaders();

  bool InitBgraShaders() {
    bgra_view_.Reset();
    vertex_shader_.Reset();
    y_shader_.Reset();
    uv_shader_.Reset();
    ayuv_shader_.Reset();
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
    const char* luma_entry =
        prefer_bt709_full_range_ ? "LumaBt709Full" : "LumaBt601Limited";
    const char* chroma_entry =
        prefer_bt709_full_range_ ? "ChromaBt709Full" : "ChromaBt601Limited";
    Microsoft::WRL::ComPtr<ID3D11PixelShader> y_shader, uv_shader;
    if (!create_pixel_shader(luma_entry, y_shader) ||
        !create_pixel_shader(chroma_entry, uv_shader)) {
      return false;
    }
    Microsoft::WRL::ComPtr<ID3D11PixelShader> ayuv_shader;
    if (!create_pixel_shader("AyuvBt709Full", ayuv_shader)) {
      ayuv_disabled_ = true;
      LOG_WARN("WGC: BGRA->AYUV444 pixel shader init failed; keeping NV12");
    }
    bgra_view_ = std::move(bgra_view);
    vertex_shader_ = std::move(vertex_shader);
    y_shader_ = std::move(y_shader);
    uv_shader_ = std::move(uv_shader);
    ayuv_shader_ = std::move(ayuv_shader);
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

  void DrawAyuv(const WgcNv12Frame& slot) {
    context_->IASetInputLayout(nullptr);
    context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context_->VSSetShader(vertex_shader_.Get(), nullptr, 0);
    context_->GSSetShader(nullptr, nullptr, 0);
    context_->RSSetState(nullptr);
    context_->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFFu);
    context_->OMSetDepthStencilState(nullptr, 0);
    context_->PSSetShaderResources(0, 1, bgra_view_.GetAddressOf());
    const D3D11_VIEWPORT viewport{0.0f, 0.0f,
                                  static_cast<float>(output_width_),
                                  static_cast<float>(output_height_), 0.0f,
                                  1.0f};
    ID3D11RenderTargetView* target = slot.ayuv_target_.Get();
    context_->RSSetViewports(1, &viewport);
    context_->OMSetRenderTargets(1, &target, nullptr);
    context_->PSSetShader(ayuv_shader_.Get(), nullptr, 0);
    context_->Draw(3, 0);
    ID3D11ShaderResourceView* no_input = nullptr;
    context_->PSSetShaderResources(0, 1, &no_input);
    context_->OMSetRenderTargets(0, nullptr, nullptr);
  }

  void DrawP010(const WgcNv12Frame& slot) {
    const float constants[4] = {dxgi_color::kScRgbToPqScale,
                                p010_full_range_ ? 1.0f : 0.0f, 0.0f, 0.0f};
    context_->UpdateSubresource(p010_constants_.Get(), 0, nullptr, constants, 0,
                                0);
    context_->IASetInputLayout(nullptr);
    context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context_->VSSetShader(p010_vertex_shader_.Get(), nullptr, 0);
    context_->GSSetShader(nullptr, nullptr, 0);
    context_->RSSetState(nullptr);
    context_->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFFu);
    context_->OMSetDepthStencilState(nullptr, 0);
    context_->PSSetConstantBuffers(0, 1, p010_constants_.GetAddressOf());
    context_->PSSetShaderResources(0, 1, hdr_view_.GetAddressOf());
    const auto draw = [&](ID3D11RenderTargetView* target,
                          ID3D11PixelShader* shader, float scale) {
      const D3D11_VIEWPORT viewport{
          0.0f, 0.0f, static_cast<float>(p010_width_) * scale,
          static_cast<float>(p010_height_) * scale, 0.0f, 1.0f};
      context_->RSSetViewports(1, &viewport);
      context_->OMSetRenderTargets(1, &target, nullptr);
      context_->PSSetShader(shader, nullptr, 0);
      context_->Draw(3, 0);
    };
    draw(slot.y_target_.Get(), p010_y_shader_.Get(), 1.0f);
    draw(slot.uv_target_.Get(), p010_uv_shader_.Get(), 0.5f);
    ID3D11ShaderResourceView* no_input = nullptr;
    ID3D11Buffer* no_cb = nullptr;
    context_->PSSetShaderResources(0, 1, &no_input);
    context_->PSSetConstantBuffers(0, 1, &no_cb);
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
  UINT p010_source_width_ = 0;
  UINT p010_source_height_ = 0;
  UINT p010_width_ = 0;
  UINT p010_height_ = 0;
  Microsoft::WRL::ComPtr<ID3D11Device> device_;
  Microsoft::WRL::ComPtr<ID3D11DeviceContext> context_;
  Microsoft::WRL::ComPtr<ID3D11VideoDevice> video_;
  Microsoft::WRL::ComPtr<ID3D11VideoContext> video_context_;
  Microsoft::WRL::ComPtr<ID3D11VideoProcessorEnumerator> enumerator_;
  Microsoft::WRL::ComPtr<ID3D11VideoProcessor> processor_;
  Microsoft::WRL::ComPtr<ID3D11Texture2D> source_;
  Microsoft::WRL::ComPtr<ID3D11Texture2D> hdr_source_;
  Microsoft::WRL::ComPtr<ID3D11VideoProcessorInputView> input_;
  Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> bgra_view_;
  Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> hdr_view_;
  Microsoft::WRL::ComPtr<ID3D11VertexShader> vertex_shader_;
  Microsoft::WRL::ComPtr<ID3D11PixelShader> y_shader_, uv_shader_, ayuv_shader_;
  Microsoft::WRL::ComPtr<ID3D11VertexShader> p010_vertex_shader_;
  Microsoft::WRL::ComPtr<ID3D11PixelShader> p010_y_shader_, p010_uv_shader_;
  Microsoft::WRL::ComPtr<ID3D11Buffer> p010_constants_;
  // Keep 3 slots to match NvEncoderD3D11's 3-entry shared texture cache.
  std::array<Microsoft::WRL::ComPtr<WgcNv12Frame>, 3> slots_;
  std::array<Microsoft::WRL::ComPtr<WgcNv12Frame>, 3> ayuv_slots_;
  std::array<Microsoft::WRL::ComPtr<WgcNv12Frame>, 3> p010_slots_;
  bool sdr_initialized_ = false;
  bool prefer_bt709_full_range_ = true;
  bool prefer_ayuv444_ = false;
  bool p010_full_range_ = false;
  bool ayuv_disabled_ = false;
  bool ayuv_logged_ = false;
  bool p010_disabled_ = false;
  bool p010_logged_ = false;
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

inline bool WgcNv12Frames::EnsureContext() {
  if (context_) return true;
  if (!device_) return false;
  Microsoft::WRL::ComPtr<ID3D11DeviceContext> ctx;
  device_->GetImmediateContext(&ctx);
  if (!ctx) return false;
  Microsoft::WRL::ComPtr<ID3D10Multithread> multithread;
  if (FAILED(ctx.As(&multithread))) return false;
  multithread->SetMultithreadProtected(TRUE);
  context_ = std::move(ctx);
  return true;
}

inline bool WgcNv12Frames::InitP010Shaders() {
  if (p010_vertex_shader_ && p010_y_shader_ && p010_uv_shader_ &&
      p010_constants_) {
    return true;
  }
  p010_vertex_shader_.Reset();
  p010_y_shader_.Reset();
  p010_uv_shader_.Reset();
  p010_constants_.Reset();
  const auto compile = [](const char* entry, const char* profile,
                          ID3DBlob** code) {
    return D3DCompile(detail::kWgcScRgbToP010Shader,
                      sizeof(detail::kWgcScRgbToP010Shader) - 1, nullptr,
                      nullptr, nullptr, entry, profile, 0, 0, code, nullptr);
  };
  Microsoft::WRL::ComPtr<ID3DBlob> vertex;
  Microsoft::WRL::ComPtr<ID3D11VertexShader> vertex_shader;
  if (FAILED(compile("FullscreenTriangle", "vs_4_0", &vertex)) ||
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
  if (!create_pixel_shader("LumaP010", y_shader) ||
      !create_pixel_shader("ChromaP010", uv_shader)) {
    return false;
  }
  D3D11_BUFFER_DESC cb_desc{};
  cb_desc.ByteWidth = 4 * sizeof(float);
  cb_desc.Usage = D3D11_USAGE_DEFAULT;
  cb_desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
  Microsoft::WRL::ComPtr<ID3D11Buffer> constants;
  if (FAILED(device_->CreateBuffer(&cb_desc, nullptr, &constants))) {
    return false;
  }
  p010_vertex_shader_ = std::move(vertex_shader);
  p010_y_shader_ = std::move(y_shader);
  p010_uv_shader_ = std::move(uv_shader);
  p010_constants_ = std::move(constants);
  return true;
}

inline Microsoft::WRL::ComPtr<WgcNv12Frame> WgcNv12Frames::Convert(
    ID3D11Texture2D* desktop) {
  if (!desktop) return {};
  D3D11_TEXTURE2D_DESC desc{};
  desktop->GetDesc(&desc);
  // Floor-align odd window surfaces to even NV12/AYUV dimensions in GPU so
  // window capture retains D3D11 zero-copy instead of falling back to CPU.
  const UINT even_width = desc.Width & ~1u;
  const UINT even_height = desc.Height & ~1u;
  if (desc.Format != DXGI_FORMAT_B8G8R8A8_UNORM || even_width == 0 ||
      even_height == 0 || desc.Width > detail::kWgcMaxNv12Dimension ||
      desc.Height > detail::kWgcMaxNv12Dimension) {
    return {};
  }
  if (prefer_ayuv444_ && !ayuv_disabled_) {
    if (auto ayuv = ConvertAyuv(desktop, even_width, even_height)) {
      return ayuv;
    }
    if (!ayuv_disabled_) {
      return {};
    }
  }
  return Convert(desktop, even_width, even_height);
}

inline Microsoft::WRL::ComPtr<WgcNv12Frame> WgcNv12Frames::ConvertAyuv(
    ID3D11Texture2D* texture, UINT width, UINT height) {
  if (disabled_ || ayuv_disabled_ || !texture || !device_) return {};
  D3D11_TEXTURE2D_DESC desc{};
  texture->GetDesc(&desc);
  if (sdr_initialized_ &&
      (source_width_ != desc.Width || source_height_ != desc.Height ||
       output_width_ != width || output_height_ != height)) {
    *this = WgcNv12Frames(device_.Get(), readback_failures_,
                          prefer_bt709_full_range_, prefer_ayuv444_);
  }
  if (!sdr_initialized_ && !Init(desc, width, height)) {
    disabled_ = true;
    LOG_WARN(
        "WGC: BGRA to AYUV/NV12 GPU conversion unavailable; using CPU "
        "conversion");
    return {};
  }
  if (!bgra_view_ || !ayuv_shader_) {
    ayuv_disabled_ = true;
    return {};
  }

  for (auto& slot : ayuv_slots_) {
    if (!slot) {
      slot.Attach(new WgcNv12Frame);
      if (!slot->InitAyuv444(device_.Get(), width, height)) {
        slot.Reset();
        ayuv_disabled_ = true;
        LOG_WARN(
            "WGC: shared AYUV 4:4:4 output unavailable; falling back to NV12");
        return {};
      }
      slot->readback_failures_ = readback_failures_;
    }
    if (slot->refs_.load(std::memory_order_acquire) != 1) continue;
    const HRESULT acquired = slot->key_->AcquireSync(0, 0);
    if (acquired == WAIT_TIMEOUT) continue;
    if (acquired != S_OK) {
      ayuv_disabled_ = true;
      LOG_WARN(
          "WGC: acquiring shared AYUV surface failed (0x{:08X}); falling back "
          "to NV12",
          static_cast<uint32_t>(acquired));
      return {};
    }
    if (source_width_ == output_width_ && source_height_ == output_height_) {
      context_->CopyResource(source_.Get(), texture);
    } else {
      const D3D11_BOX box{0u, 0u, 0u, output_width_, output_height_, 1u};
      context_->CopySubresourceRegion(source_.Get(), 0, 0, 0, 0, texture, 0,
                                      &box);
    }
    DrawAyuv(*slot.Get());
    const HRESULT released = slot->key_->ReleaseSync(0);
    if (FAILED(released)) {
      ayuv_disabled_ = true;
      LOG_WARN(
          "WGC: AYUV 4:4:4 ReleaseSync failed (0x{:08X}); falling back to NV12",
          static_cast<uint32_t>(released));
      return {};
    }
    if (!ayuv_logged_) {
      ayuv_logged_ = true;
      LOG_INFO("WGC: GPU zero-copy BT.709 Full AYUV 4:4:4 active ({}x{})",
               width, height);
    }
    return slot;
  }
  return {};
}

inline Microsoft::WRL::ComPtr<WgcNv12Frame> WgcNv12Frames::ConvertP010(
    ID3D11Texture2D* fp16_desktop, float sdr_white_scale,
    const MiniRtcHdrMetadata& hdr_metadata) {
  if (disabled_ || p010_disabled_ || !fp16_desktop || !device_) return {};
  D3D11_TEXTURE2D_DESC desc{};
  fp16_desktop->GetDesc(&desc);
  const UINT even_width = desc.Width & ~1u;
  const UINT even_height = desc.Height & ~1u;
  if (desc.Format != DXGI_FORMAT_R16G16B16A16_FLOAT || even_width == 0 ||
      even_height == 0 || desc.Width > detail::kWgcMaxNv12Dimension ||
      desc.Height > detail::kWgcMaxNv12Dimension) {
    return {};
  }
  if (!EnsureContext() || !InitP010Shaders()) {
    p010_disabled_ = true;
    LOG_WARN("WGC: FP16->P010 HDR10 shaders unavailable; using SDR tone-map");
    return {};
  }
  if (p010_width_ != even_width || p010_height_ != even_height ||
      p010_source_width_ != desc.Width || p010_source_height_ != desc.Height) {
    p010_slots_ = {};
    hdr_view_.Reset();
    hdr_source_.Reset();
    p010_source_width_ = desc.Width;
    p010_source_height_ = desc.Height;
    p010_width_ = even_width;
    p010_height_ = even_height;
  }
  if (!hdr_source_) {
    D3D11_TEXTURE2D_DESC src_desc = desc;
    src_desc.Width = even_width;
    src_desc.Height = even_height;
    src_desc.Usage = D3D11_USAGE_DEFAULT;
    src_desc.CPUAccessFlags = src_desc.MiscFlags = 0;
    src_desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(device_->CreateTexture2D(&src_desc, nullptr, &hdr_source_)) ||
        FAILED(device_->CreateShaderResourceView(hdr_source_.Get(), nullptr,
                                                 &hdr_view_))) {
      hdr_view_.Reset();
      hdr_source_.Reset();
      p010_disabled_ = true;
      LOG_WARN("WGC: FP16 HDR SRV unavailable; using SDR tone-map");
      return {};
    }
  }

  const float sdr_white_nits =
      (std::isfinite(sdr_white_scale) && sdr_white_scale > 0.0f)
          ? (sdr_white_scale * dxgi_color::kScRgbReferenceWhiteNits)
          : dxgi_color::kDefaultSdrWhiteNits;

  for (auto& slot : p010_slots_) {
    if (!slot) {
      slot.Attach(new WgcNv12Frame);
      if (!slot->InitP010(device_.Get(), even_width, even_height,
                          p010_full_range_, sdr_white_nits, hdr_metadata)) {
        slot.Reset();
        p010_disabled_ = true;
        LOG_WARN("WGC: shared P010 HDR10 output unavailable; using SDR tone-map");
        return {};
      }
      slot->readback_failures_ = readback_failures_;
    }
    if (slot->refs_.load(std::memory_order_acquire) != 1) continue;
    const HRESULT acquired = slot->key_->AcquireSync(0, 0);
    if (acquired == WAIT_TIMEOUT) continue;
    if (acquired != S_OK) {
      p010_disabled_ = true;
      LOG_WARN(
          "WGC: acquiring shared P010 surface failed (0x{:08X}); using SDR "
          "tone-map",
          static_cast<uint32_t>(acquired));
      return {};
    }
    slot->hdr_sdr_white_nits_ = sdr_white_nits;
    slot->frame_.hdr_metadata = hdr_metadata;
    if (desc.Width == even_width && desc.Height == even_height) {
      context_->CopyResource(hdr_source_.Get(), fp16_desktop);
    } else {
      const D3D11_BOX box{0u, 0u, 0u, even_width, even_height, 1u};
      context_->CopySubresourceRegion(hdr_source_.Get(), 0, 0, 0, 0,
                                      fp16_desktop, 0, &box);
    }
    DrawP010(*slot.Get());
    const HRESULT released = slot->key_->ReleaseSync(0);
    if (FAILED(released)) {
      p010_disabled_ = true;
      LOG_WARN("WGC: P010 HDR10 ReleaseSync failed (0x{:08X}); using SDR tone-map",
               static_cast<uint32_t>(released));
      return {};
    }
    if (!p010_logged_) {
      p010_logged_ = true;
      LOG_INFO("WGC: GPU zero-copy 10-bit BT.2020 PQ P010 HDR10 active ({}x{})",
               even_width, even_height);
    }
    return slot;
  }
  return {};
}

inline Microsoft::WRL::ComPtr<WgcNv12Frame> WgcNv12Frames::Convert(
    ID3D11Texture2D* texture, UINT width, UINT height) {
  if (disabled_ || !texture || !device_) return {};
  D3D11_TEXTURE2D_DESC desc{};
  texture->GetDesc(&desc);
  if (sdr_initialized_ &&
      (source_width_ != desc.Width || source_height_ != desc.Height ||
       output_width_ != width || output_height_ != height)) {
    *this = WgcNv12Frames(device_.Get(), readback_failures_,
                          prefer_bt709_full_range_, prefer_ayuv444_);
  }
  if (!sdr_initialized_ && !Init(desc, width, height)) {
    disabled_ = true;
    LOG_WARN(
        "WGC: BGRA to NV12 GPU conversion unavailable; using CPU conversion");
    return {};
  }
  const bool use_bt709_full = prefer_bt709_full_range_ &&
                              (bgra_view_ != nullptr || video_ != nullptr);
  for (auto& slot : slots_) {
    if (!slot) {
      slot.Attach(new WgcNv12Frame);
      if (!slot->Init(device_.Get(), video_.Get(), enumerator_.Get(), width,
                      height, use_bt709_full)) {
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
  if (!EnsureContext()) return false;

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
        sdr_initialized_ = true;
        return true;
      }
      bgra_view_.Reset();
      vertex_shader_.Reset();
      y_shader_.Reset();
      uv_shader_.Reset();
      ayuv_shader_.Reset();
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
  yuv.Nominal_Range = prefer_bt709_full_range_
                          ? D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255
                          : D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
  yuv.YCbCr_Matrix = prefer_bt709_full_range_ ? 1 : 0;  // BT.709 Full or BT.601 Limited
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
  sdr_initialized_ = true;
  return true;
}

inline const MiniRtcNativeVideoFrame* WgcNv12Frame::Scale(void* owner,
                                                          uint32_t width,
                                                          uint32_t height) {
  auto& slot = *static_cast<WgcNv12Frame*>(owner);
  if (slot.is_ayuv444_ || slot.is_p010_ || !width || !height ||
      ((width | height) & 1u) != 0 || width > slot.frame_.width ||
      height > slot.frame_.height || !slot.scaler_) {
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
                                            slot.readback_failures_,
                                            slot.bt709_full_range_, false)};
    outputs = size.outputs.get();
  }
  if (slot.key_->AcquireSync(0, 100) != S_OK) return nullptr;
  auto scaled = outputs->Convert(slot.texture_.Get(), width, height);
  if (FAILED(slot.key_->ReleaseSync(0)) || !scaled) return nullptr;
  return scaled.Detach()->Descriptor();
}

}  // namespace crossdesk
#endif
