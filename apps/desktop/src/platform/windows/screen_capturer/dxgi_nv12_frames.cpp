#include "dxgi_nv12_frames.h"

#include <d3d10.h>
#include <d3dcompiler.h>
#include <libyuv.h>

#include <algorithm>
#include <utility>

#include "rd_log.h"

namespace crossdesk {
using Microsoft::WRL::ComPtr;

namespace {
constexpr unsigned kReadbackFailureLimit = 3;

// Hardware video processors across GPU vendors (Intel, AMD, NVIDIA) can
// point-sample a single column of each 2x2 block, turning Windows ClearType
// subpixels into cyan/orange color fringes. Render directly via pixel shaders:
//   - BT.709 Full Range NV12 (full-resolution Y + 2x2 centered averaged UV)
//   - BT.709 Full Range AYUV 4:4:4 (DXGI_FORMAT_AYUV via R8G8B8A8_UNORM RTV:
//     R=V, G=U, B=Y, A=1.0 -> little-endian word 0xAAYYUUVV matching NVENC)
//   - Legacy BT.601 Limited NV12 for capture-adapter MFTs without VUI metadata.
constexpr char kBgraToNv12[] = R"hlsl(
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
// packed MSB-aligned (bits 15..6, low 6 bits zero) into DXGI_FORMAT_P010 via
// R16_UNORM (Y) and R16G16_UNORM (UV) render target views.
constexpr char kScRgbToP010[] = R"hlsl(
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
}  // namespace

bool WmfCaptureDemand::TryNative() {
  if (encoders_.load()) return true;
  auto retry = retry_after_.load();
  if (!retry) return true;
  const auto now = GetTickCount64();
  // Allow a new viewer/codec to discover native input while CPU consumers
  // continue using the original BGRA readback path between probes.
  return now >= retry && retry_after_.compare_exchange_strong(retry, now + 2000);
}

// Shared by the capture slots, but not by the derived textures. Bound the
// retained viewport sizes when independent viewers resize their windows.
struct DxgiNv12Scaler {
  struct Size {
    UINT width = 0, height = 0;
    std::unique_ptr<DxgiNv12Frames> outputs;
  };
  std::mutex mutex;
  std::array<Size, 2> sizes;
  size_t next = 0;
};

const MiniRtcNativeVideoFrame* DxgiNv12Frame::Scale(void* owner, uint32_t width,
                                                    uint32_t height) {
  auto& slot = *static_cast<DxgiNv12Frame*>(owner);
  if (slot.is_ayuv444_ || slot.is_p010_ || !width || !height ||
      ((width | height) & 1) || width > slot.frame_.width ||
      height > slot.frame_.height || !slot.scaler_)
    return nullptr;
  auto& scaler = *slot.scaler_;
  std::lock_guard lock(scaler.mutex);
  DxgiNv12Frames* outputs = nullptr;
  for (auto& size : scaler.sizes) {
    if (size.width == width && size.height == height)
      outputs = size.outputs.get();
  }
  if (!outputs) {
    ComPtr<ID3D11Device> device;
    slot.texture_->GetDevice(&device);
    auto& size = scaler.sizes[scaler.next];
    scaler.next = (scaler.next + 1) % scaler.sizes.size();
    size = {width, height,
            std::make_unique<DxgiNv12Frames>(device.Get(), nullptr,
                                             slot.readback_failures_,
                                             slot.bt709_full_range_, false)};
    outputs = size.outputs.get();
  }
  if (slot.key_->AcquireSync(0, 100) != S_OK) return nullptr;
  D3D11_TEXTURE2D_DESC src_desc{};
  slot.texture_->GetDesc(&src_desc);
  auto scaled = outputs->Convert(slot.texture_.Get(), src_desc, width, height);
  if (FAILED(slot.key_->ReleaseSync(0)) || !scaled) return nullptr;
  return scaled.Detach()->Descriptor();
}

ULONG DxgiNv12Frame::Release() {
  const ULONG refs = --refs_;
  if (!refs) delete this;
  return refs;
}

bool DxgiNv12Frame::Init(ID3D11Device* device, ID3D11VideoDevice* video,
                         ID3D11VideoProcessorEnumerator* enumerator, UINT width,
                         UINT height, ID3D11Device* consumer_device,
                         bool bt709_full_range) {
  D3D11_TEXTURE2D_DESC desc{};
  desc.Width = width;
  desc.Height = height;
  desc.Format = DXGI_FORMAT_NV12;
  desc.ArraySize = desc.MipLevels = desc.SampleDesc.Count = 1;
  desc.BindFlags = D3D11_BIND_RENDER_TARGET;
  desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;
  ComPtr<IDXGIResource> dxgi;
  HANDLE handle = nullptr;
  ComPtr<ID3D11Texture2D> output_texture;
  if (FAILED(device->CreateTexture2D(&desc, nullptr, &output_texture)) ||
      FAILED(output_texture.As(&output_key_)) || FAILED(output_texture.As(&dxgi)) ||
      FAILED(dxgi->GetSharedHandle(&handle)) || !handle)
    return false;
  if (video) {
    if (!enumerator) return false;
    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC view{};
    view.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
    if (FAILED(video->CreateVideoProcessorOutputView(
            output_texture.Get(), enumerator, &view, &output_)))
      return false;
  } else {
    // D3D11 selects the plane of an NV12 texture by the view format.
    D3D11_RENDER_TARGET_VIEW_DESC view{};
    view.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    view.Format = DXGI_FORMAT_R8_UNORM;
    if (FAILED(device->CreateRenderTargetView(output_texture.Get(), &view,
                                              &y_target_)))
      return false;
    view.Format = DXGI_FORMAT_R8G8_UNORM;
    if (FAILED(device->CreateRenderTargetView(output_texture.Get(), &view,
                                              &uv_target_)))
      return false;
  }
  // Each device uses its own interface to the mutex on the shared NV12 slot.
  if (consumer_device) {
    if (FAILED(consumer_device->OpenSharedResource(handle, IID_PPV_ARGS(&texture_))) ||
        FAILED(texture_.As(&key_)))
      return false;
  } else {
    texture_ = std::move(output_texture);
    key_ = output_key_;
  }
  is_ayuv444_ = false;
  is_p010_ = false;
  p010_full_range_ = false;
  bt709_full_range_ = bt709_full_range;
  frame_ = {};
  frame_.struct_size = sizeof(frame_);
  frame_.type = MiniRtcNativeVideoFrameD3D11Nv12;
  frame_.width = width;
  frame_.height = height;
  frame_.payload.d3d11_nv12 = {texture_.Get(), handle, nullptr};
  frame_.owner = this;
  frame_.retain = [](void* p) { static_cast<DxgiNv12Frame*>(p)->AddRef(); };
  frame_.release = [](void* p) { static_cast<DxgiNv12Frame*>(p)->Release(); };
  frame_.copy_to_nv12 = &Readback;
  frame_.color_matrix =
      bt709_full_range ? MiniRtcColorMatrixBt709 : MiniRtcColorMatrixBt601;
  frame_.color_range =
      bt709_full_range ? MiniRtcColorRangeFull : MiniRtcColorRangeLimited;
  frame_.color_transfer = MiniRtcColorTransferSdr;
  frame_.bit_depth = MiniRtcVideoBitDepth8;
  feedback_ = minirtc::D3D11CaptureFeedback::Find(consumer_device ? consumer_device : device);
  return true;
}

bool DxgiNv12Frame::InitAyuv444(ID3D11Device* device, UINT width, UINT height,
                                ID3D11Device* consumer_device) {
  D3D11_TEXTURE2D_DESC desc{};
  desc.Width = width;
  desc.Height = height;
  desc.Format = DXGI_FORMAT_AYUV;
  desc.ArraySize = desc.MipLevels = desc.SampleDesc.Count = 1;
  desc.BindFlags = D3D11_BIND_RENDER_TARGET;
  desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;
  ComPtr<IDXGIResource> dxgi;
  HANDLE handle = nullptr;
  ComPtr<ID3D11Texture2D> output_texture;
  if (FAILED(device->CreateTexture2D(&desc, nullptr, &output_texture)) ||
      FAILED(output_texture.As(&output_key_)) ||
      FAILED(output_texture.As(&dxgi)) ||
      FAILED(dxgi->GetSharedHandle(&handle)) || !handle) {
    return false;
  }
  // D3D11 video format DXGI_FORMAT_AYUV accepts R8G8B8A8_UNORM RTVs, mapping
  // R=Byte0(V), G=Byte1(U), B=Byte2(Y), A=Byte3(A) on little-endian hosts.
  D3D11_RENDER_TARGET_VIEW_DESC view{};
  view.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
  view.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  if (FAILED(device->CreateRenderTargetView(output_texture.Get(), &view,
                                            &ayuv_target_))) {
    return false;
  }
  if (consumer_device) {
    if (FAILED(consumer_device->OpenSharedResource(handle,
                                                   IID_PPV_ARGS(&texture_))) ||
        FAILED(texture_.As(&key_))) {
      return false;
    }
  } else {
    texture_ = std::move(output_texture);
    key_ = output_key_;
  }
  is_ayuv444_ = true;
  is_p010_ = false;
  p010_full_range_ = false;
  bt709_full_range_ = true;
  frame_ = {};
  frame_.struct_size = sizeof(frame_);
  frame_.type = MiniRtcNativeVideoFrameD3D11Ayuv444;
  frame_.width = width;
  frame_.height = height;
  frame_.payload.d3d11_ayuv444 = {texture_.Get(), handle, nullptr};
  frame_.owner = this;
  frame_.retain = [](void* p) { static_cast<DxgiNv12Frame*>(p)->AddRef(); };
  frame_.release = [](void* p) { static_cast<DxgiNv12Frame*>(p)->Release(); };
  frame_.copy_to_nv12 = &Readback;
  frame_.color_matrix = MiniRtcColorMatrixBt709;
  frame_.color_range = MiniRtcColorRangeFull;
  frame_.color_transfer = MiniRtcColorTransferSdr;
  frame_.bit_depth = MiniRtcVideoBitDepth8;
  feedback_ = minirtc::D3D11CaptureFeedback::Find(consumer_device ? consumer_device : device);
  return true;
}

bool DxgiNv12Frame::InitP010(ID3D11Device* device, UINT width, UINT height,
                             ID3D11Device* consumer_device, bool full_range,
                             float sdr_white_nits,
                             const MiniRtcHdrMetadata& hdr_metadata) {
  D3D11_TEXTURE2D_DESC desc{};
  desc.Width = width;
  desc.Height = height;
  desc.Format = DXGI_FORMAT_P010;
  desc.ArraySize = desc.MipLevels = desc.SampleDesc.Count = 1;
  desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
  desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;
  ComPtr<ID3D11Texture2D> output_texture;
  if (FAILED(device->CreateTexture2D(&desc, nullptr, &output_texture))) {
    desc.BindFlags = D3D11_BIND_RENDER_TARGET;
    if (FAILED(device->CreateTexture2D(&desc, nullptr, &output_texture))) {
      return false;
    }
  }
  ComPtr<IDXGIResource> dxgi;
  HANDLE handle = nullptr;
  if (FAILED(output_texture.As(&output_key_)) ||
      FAILED(output_texture.As(&dxgi)) ||
      FAILED(dxgi->GetSharedHandle(&handle)) || !handle) {
    return false;
  }
  // D3D11 selects the Y and interleaved UV planes of a P010 texture via
  // R16_UNORM and R16G16_UNORM render target views respectively.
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
  if (consumer_device) {
    if (FAILED(consumer_device->OpenSharedResource(handle,
                                                   IID_PPV_ARGS(&texture_))) ||
        FAILED(texture_.As(&key_))) {
      return false;
    }
  } else {
    texture_ = std::move(output_texture);
    key_ = output_key_;
  }
  is_ayuv444_ = false;
  is_p010_ = true;
  p010_full_range_ = full_range;
  bt709_full_range_ = false;
  hdr_sdr_white_nits_ =
      (std::isfinite(sdr_white_nits) && sdr_white_nits >= 40.0f)
          ? sdr_white_nits
          : dxgi_color::kDefaultSdrWhiteNits;
  frame_ = {};
  frame_.struct_size = sizeof(frame_);
  frame_.type = MiniRtcNativeVideoFrameD3D11P010;
  frame_.width = width;
  frame_.height = height;
  frame_.payload.d3d11_p010 = {texture_.Get(), handle, nullptr};
  frame_.owner = this;
  frame_.retain = [](void* p) { static_cast<DxgiNv12Frame*>(p)->AddRef(); };
  frame_.release = [](void* p) { static_cast<DxgiNv12Frame*>(p)->Release(); };
  frame_.copy_to_nv12 = &Readback;
  frame_.color_matrix = MiniRtcColorMatrixBt2020;
  frame_.color_range =
      full_range ? MiniRtcColorRangeFull : MiniRtcColorRangeLimited;
  frame_.color_transfer = MiniRtcColorTransferPqSt2084;
  frame_.bit_depth = MiniRtcVideoBitDepth10;
  frame_.hdr_metadata = hdr_metadata;
  feedback_ = minirtc::D3D11CaptureFeedback::Find(consumer_device ? consumer_device : device);
  return true;
}

int DxgiNv12Frame::Readback(void* owner, uint8_t* destination, size_t size) {
  auto& slot = *static_cast<DxgiNv12Frame*>(owner);
  const UINT w = slot.frame_.width, h = slot.frame_.height;
  const size_t pixels = static_cast<size_t>(w) * h;
  if (!destination || size < pixels + pixels / 2) return -1;
  if (slot.feedback_) slot.feedback_->RequestCpuFrames();
  std::lock_guard lock(slot.readback_mutex_);
  const auto failed = [&](HRESULT hr) {
    if (slot.readback_failures_->fetch_add(1, std::memory_order_relaxed) + 1 ==
        kReadbackFailureLimit) {
      LOG_WARN("DXGI: repeated native {} readback failure, size={}x{}, hr=0x{:08X}",
               slot.is_p010_ ? "P010" : slot.is_ayuv444_ ? "AYUV444" : "NV12",
               w, h, static_cast<uint32_t>(hr));
    }
    return -1;
  };
  ComPtr<ID3D11Device> device;
  ComPtr<ID3D11DeviceContext> context;
  slot.texture_->GetDevice(&device);
  device->GetImmediateContext(&context);
  if (!slot.staging_) {
    D3D11_TEXTURE2D_DESC desc{};
    slot.texture_->GetDesc(&desc);
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = desc.MiscFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    const HRESULT hr = device->CreateTexture2D(&desc, nullptr, &slot.staging_);
    if (FAILED(hr)) return failed(hr);
  }
  if (slot.key_) {
    const HRESULT hr = slot.key_->AcquireSync(0, 100);
    if (hr != S_OK) return failed(hr);
  }
  context->CopyResource(slot.staging_.Get(), slot.texture_.Get());
  if (slot.key_) {
    const HRESULT hr = slot.key_->ReleaseSync(0);
    if (FAILED(hr)) return failed(hr);
  }
  D3D11_MAPPED_SUBRESOURCE map{};
  const HRESULT hr = context->Map(slot.staging_.Get(), 0, D3D11_MAP_READ, 0, &map);
  if (FAILED(hr)) return failed(hr);
  const auto* src = static_cast<const uint8_t*>(map.pData);
  bool ok = false;
  // copy_to_nv12 always produces untagged BT.601 Limited 8-bit NV12 so CPU
  // compositors, thumbnails, web cursor frames, and software encoders stay
  // color-accurate without washed-out HDR highlights.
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
    ok = libyuv::NV12Copy(src, map.RowPitch,
                          src + static_cast<size_t>(map.RowPitch) * h,
                          map.RowPitch, destination, w, destination + pixels, w,
                          w, h) == 0;
  }
  context->Unmap(slot.staging_.Get(), 0);
  if (!ok) return failed(E_FAIL);
  slot.readback_failures_->store(0, std::memory_order_relaxed);
  return 0;
}

bool DxgiNv12Frames::InitBgraShaders() {
  vertex_shader_.Reset();
  y_shader_.Reset();
  uv_shader_.Reset();
  ayuv_shader_.Reset();
  const auto compile = [](const char* entry, const char* profile,
                          ID3DBlob** code) {
    return D3DCompile(kBgraToNv12, sizeof(kBgraToNv12) - 1, nullptr, nullptr,
                      nullptr, entry, profile, 0, 0, code, nullptr);
  };
  ComPtr<ID3DBlob> vertex;
  ComPtr<ID3D11VertexShader> vertex_shader;
  if (FAILED(compile("FullscreenTriangle", "vs_4_0", &vertex)) ||
      FAILED(device_->CreateVertexShader(vertex->GetBufferPointer(),
                                         vertex->GetBufferSize(), nullptr,
                                         &vertex_shader)))
    return false;
  const auto create_pixel_shader = [&](const char* entry,
                                       ComPtr<ID3D11PixelShader>& shader) {
    ComPtr<ID3DBlob> code;
    return SUCCEEDED(compile(entry, "ps_4_0", &code)) &&
           SUCCEEDED(device_->CreatePixelShader(code->GetBufferPointer(),
                                                code->GetBufferSize(), nullptr,
                                                &shader));
  };
  const char* luma_entry =
      prefer_bt709_full_range_ ? "LumaBt709Full" : "LumaBt601Limited";
  const char* chroma_entry =
      prefer_bt709_full_range_ ? "ChromaBt709Full" : "ChromaBt601Limited";
  ComPtr<ID3D11PixelShader> y_shader, uv_shader;
  if (!create_pixel_shader(luma_entry, y_shader) ||
      !create_pixel_shader(chroma_entry, uv_shader))
    return false;
  ComPtr<ID3D11PixelShader> ayuv_shader;
  if (!create_pixel_shader("AyuvBt709Full", ayuv_shader)) {
    ayuv_disabled_ = true;
    LOG_WARN("DXGI: BGRA->AYUV444 pixel shader init failed; keeping NV12");
  }
  vertex_shader_ = std::move(vertex_shader);
  y_shader_ = std::move(y_shader);
  uv_shader_ = std::move(uv_shader);
  ayuv_shader_ = std::move(ayuv_shader);
  return true;
}

bool DxgiNv12Frames::EnsureContext() {
  if (context_) return true;
  if (!device_) return false;
  ComPtr<ID3D11DeviceContext> ctx;
  device_->GetImmediateContext(&ctx);
  if (!ctx) return false;
  ComPtr<ID3D10Multithread> multithread;
  if (FAILED(ctx.As(&multithread))) return false;
  // Software/scaled consumers can materialize a retained frame on another
  // thread.
  multithread->SetMultithreadProtected(TRUE);
  context_ = std::move(ctx);
  return true;
}

bool DxgiNv12Frames::InitP010Shaders() {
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
    return D3DCompile(kScRgbToP010, sizeof(kScRgbToP010) - 1, nullptr, nullptr,
                      nullptr, entry, profile, 0, 0, code, nullptr);
  };
  ComPtr<ID3DBlob> vertex;
  ComPtr<ID3D11VertexShader> vertex_shader;
  if (FAILED(compile("FullscreenTriangle", "vs_4_0", &vertex)) ||
      FAILED(device_->CreateVertexShader(vertex->GetBufferPointer(),
                                         vertex->GetBufferSize(), nullptr,
                                         &vertex_shader))) {
    return false;
  }
  const auto create_pixel_shader = [&](const char* entry,
                                       ComPtr<ID3D11PixelShader>& shader) {
    ComPtr<ID3DBlob> code;
    return SUCCEEDED(compile(entry, "ps_4_0", &code)) &&
           SUCCEEDED(device_->CreatePixelShader(code->GetBufferPointer(),
                                                code->GetBufferSize(), nullptr,
                                                &shader));
  };
  ComPtr<ID3D11PixelShader> y_shader, uv_shader;
  if (!create_pixel_shader("LumaP010", y_shader) ||
      !create_pixel_shader("ChromaP010", uv_shader)) {
    return false;
  }
  D3D11_BUFFER_DESC cb_desc{};
  cb_desc.ByteWidth = 4 * sizeof(float);
  cb_desc.Usage = D3D11_USAGE_DEFAULT;
  cb_desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
  ComPtr<ID3D11Buffer> constants;
  if (FAILED(device_->CreateBuffer(&cb_desc, nullptr, &constants))) {
    return false;
  }
  p010_vertex_shader_ = std::move(vertex_shader);
  p010_y_shader_ = std::move(y_shader);
  p010_uv_shader_ = std::move(uv_shader);
  p010_constants_ = std::move(constants);
  return true;
}

bool DxgiNv12Frames::EnsureHdrCopyFallback(const D3D11_TEXTURE2D_DESC& desc) {
  if (!hdr_source_) {
    auto source_desc = desc;
    source_desc.Usage = D3D11_USAGE_DEFAULT;
    source_desc.CPUAccessFlags = source_desc.MiscFlags = 0;
    source_desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(device_->CreateTexture2D(&source_desc, nullptr, &hdr_source_))) {
      return false;
    }
  }
  if (!hdr_view_ &&
      FAILED(device_->CreateShaderResourceView(hdr_source_.Get(), nullptr,
                                               &hdr_view_))) {
    return false;
  }
  return true;
}

void DxgiNv12Frames::DrawP010(const DxgiNv12Frame& slot,
                              ID3D11ShaderResourceView* hdr_view) {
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
  context_->PSSetShaderResources(0, 1, &hdr_view);
  const auto draw = [&](ID3D11RenderTargetView* target,
                        ID3D11PixelShader* shader, float scale) {
    const D3D11_VIEWPORT viewport{0.0f, 0.0f,
                                  static_cast<float>(p010_width_) * scale,
                                  static_cast<float>(p010_height_) * scale,
                                  0.0f, 1.0f};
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

void DxgiNv12Frames::ReleaseP010Resources() {
  p010_slots_ = {};
  hdr_view_.Reset();
  hdr_source_.Reset();
  p010_vertex_shader_.Reset();
  p010_y_shader_.Reset();
  p010_uv_shader_.Reset();
  p010_constants_.Reset();
  p010_width_ = 0;
  p010_height_ = 0;
  p010_logged_ = false;
  direct_hdr_input_supported_ = true;
}

bool DxgiNv12Frames::HasAvailableP010Output() const {
  if (disabled_ || p010_disabled_ || HasPersistentReadbackFailure())
    return false;
  return std::any_of(p010_slots_.begin(), p010_slots_.end(),
                     [](const auto& slot) {
                       return !slot || slot->refs_.load() == 1;
                     });
}

bool DxgiNv12Frames::EnsureCopyFallback(const D3D11_TEXTURE2D_DESC& desc) {
  if (!source_) {
    auto source_desc = desc;
    source_desc.Usage = D3D11_USAGE_DEFAULT;
    source_desc.CPUAccessFlags = source_desc.MiscFlags = 0;
    source_desc.BindFlags = vertex_shader_ ? D3D11_BIND_SHADER_RESOURCE
                                           : D3D11_BIND_RENDER_TARGET;
    if (FAILED(device_->CreateTexture2D(&source_desc, nullptr, &source_)))
      return false;
  }
  if (vertex_shader_) {
    if (!bgra_view_ &&
        FAILED(device_->CreateShaderResourceView(source_.Get(), nullptr,
                                                 &bgra_view_)))
      return false;
    return true;
  }
  if (!input_) {
    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC view{};
    view.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
    if (FAILED(video_->CreateVideoProcessorInputView(
            source_.Get(), enumerator_.Get(), &view, &input_)))
      return false;
  }
  return true;
}

void DxgiNv12Frames::DrawNv12(const DxgiNv12Frame& slot,
                              ID3D11ShaderResourceView* bgra_view) {
  context_->IASetInputLayout(nullptr);
  context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  context_->VSSetShader(vertex_shader_.Get(), nullptr, 0);
  context_->GSSetShader(nullptr, nullptr, 0);
  context_->RSSetState(nullptr);
  context_->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFFu);
  context_->OMSetDepthStencilState(nullptr, 0);
  context_->PSSetShaderResources(0, 1, &bgra_view);
  const auto draw = [&](ID3D11RenderTargetView* target,
                        ID3D11PixelShader* shader, float scale) {
    const D3D11_VIEWPORT viewport{0.0f, 0.0f,
                                  static_cast<float>(source_width_) * scale,
                                  static_cast<float>(source_height_) * scale,
                                  0.0f, 1.0f};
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

void DxgiNv12Frames::DrawAyuv(const DxgiNv12Frame& slot,
                              ID3D11ShaderResourceView* bgra_view) {
  context_->IASetInputLayout(nullptr);
  context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  context_->VSSetShader(vertex_shader_.Get(), nullptr, 0);
  context_->GSSetShader(nullptr, nullptr, 0);
  context_->RSSetState(nullptr);
  context_->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFFu);
  context_->OMSetDepthStencilState(nullptr, 0);
  context_->PSSetShaderResources(0, 1, &bgra_view);
  const D3D11_VIEWPORT viewport{0.0f, 0.0f, static_cast<float>(source_width_),
                                static_cast<float>(source_height_), 0.0f, 1.0f};
  ID3D11RenderTargetView* target = slot.ayuv_target_.Get();
  context_->RSSetViewports(1, &viewport);
  context_->OMSetRenderTargets(1, &target, nullptr);
  context_->PSSetShader(ayuv_shader_.Get(), nullptr, 0);
  context_->Draw(3, 0);
  ID3D11ShaderResourceView* no_input = nullptr;
  context_->PSSetShaderResources(0, 1, &no_input);
  context_->OMSetRenderTargets(0, nullptr, nullptr);
}

bool DxgiNv12Frames::Init(const D3D11_TEXTURE2D_DESC& desc, UINT width,
                          UINT height) {
  if (!EnsureContext()) return false;
  source_width_ = desc.Width;
  source_height_ = desc.Height;
  if (desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM) {
    scaler_ = std::make_shared<DxgiNv12Scaler>();
    if (desc.Width == width && desc.Height == height) {
      if (InitBgraShaders()) return true;
      LOG_WARN(
          "DXGI: BGRA->NV12 shader init failed ({}x{}); falling back to "
          "video processor",
          width, height);
    }
  }

  // Keep the video processor for NV12 scaling, resized BGRA, or shader fallback.
  if (FAILED(device_.As(&video_)) || FAILED(context_.As(&video_context_)))
    return false;
  const auto init_enumerator = [&](D3D11_VIDEO_USAGE usage) -> bool {
    enumerator_.Reset();
    D3D11_VIDEO_PROCESSOR_CONTENT_DESC content{};
    content.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    content.InputWidth = desc.Width;
    content.InputHeight = desc.Height;
    content.OutputWidth = width;
    content.OutputHeight = height;
    content.InputFrameRate = content.OutputFrameRate = {60, 1};
    content.Usage = usage;
    UINT input = 0, output = 0;
    return SUCCEEDED(
               video_->CreateVideoProcessorEnumerator(&content, &enumerator_)) &&
           SUCCEEDED(
               enumerator_->CheckVideoProcessorFormat(desc.Format, &input)) &&
           (input & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_INPUT) != 0 &&
           SUCCEEDED(enumerator_->CheckVideoProcessorFormat(DXGI_FORMAT_NV12,
                                                            &output)) &&
           (output & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_OUTPUT) != 0;
  };
  if ((!init_enumerator(D3D11_VIDEO_USAGE_OPTIMAL_SPEED) &&
       !init_enumerator(D3D11_VIDEO_USAGE_PLAYBACK_NORMAL)) ||
      FAILED(video_->CreateVideoProcessor(enumerator_.Get(), 0, &processor_)))
    return false;

  D3D11_VIDEO_PROCESSOR_COLOR_SPACE rgb{}, yuv{};
  rgb.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255;
  if (prefer_bt709_full_range_) {
    yuv.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255;
    yuv.YCbCr_Matrix = 1;  // BT.709 Full Range.
  } else {
    yuv.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
    yuv.YCbCr_Matrix = 0;  // BT.601 Limited, matching libyuv::ARGBToNV12.
  }
  video_context_->VideoProcessorSetStreamColorSpace(
      processor_.Get(), 0, desc.Format == DXGI_FORMAT_NV12 ? &yuv : &rgb);
  video_context_->VideoProcessorSetOutputColorSpace(processor_.Get(), &yuv);
  video_context_->VideoProcessorSetStreamFrameFormat(
      processor_.Get(), 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
  const RECT src{0, 0, static_cast<LONG>(desc.Width),
                 static_cast<LONG>(desc.Height)};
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

std::unique_ptr<DxgiNv12Frames> DxgiNv12Frames::CreateForCapture(
    ID3D11Device* device, UINT vendor_id, ComPtr<WmfCaptureDemand>& demand,
    ID3D11Device* consumer, bool prefer_ayuv444) {
  demand.Reset();
  // GDI passes a separate consumer device. Keep its AMD path on CPU until
  // NV12 sharing and keyed-mutex handoff across devices are validated there.
  if (vendor_id == minirtc::kIntelAdapterVendorId ||
      (!consumer && minirtc::UsesCaptureAdapterMft(vendor_id))) {
    auto feedback = Microsoft::WRL::Make<WmfCaptureDemand>();
    if (!feedback ||
        FAILED((consumer ? consumer : device)->SetPrivateDataInterface(
            __uuidof(minirtc::D3D11CaptureFeedback), feedback.Get())))
      return nullptr;
    demand = std::move(feedback);
    return std::make_unique<DxgiNv12Frames>(
        device, consumer, std::make_shared<std::atomic_uint>(0),
        /*prefer_bt709_full_range=*/true,
        /*prefer_ayuv444=*/!consumer && prefer_ayuv444);
  }
#if USE_CUDA
  if (vendor_id == 0x10DE) {
    return std::make_unique<DxgiNv12Frames>(
        device, consumer, std::make_shared<std::atomic_uint>(0),
        /*prefer_bt709_full_range=*/true, prefer_ayuv444);
  }
#endif
  (void)prefer_ayuv444;
  return nullptr;
}

void DxgiNv12Frames::SetPreferAyuv444(bool enabled) {
  if (prefer_ayuv444_ == enabled) return;
  prefer_ayuv444_ = enabled;
  if (!enabled) {
    ayuv_slots_ = {};
    ayuv_logged_ = false;
  }
}

bool DxgiNv12Frames::HasAvailableOutput() const {
  if (disabled_ || HasPersistentReadbackFailure()) return false;
  if (IsAyuv444Active()) {
    return std::any_of(ayuv_slots_.begin(), ayuv_slots_.end(),
                       [](const auto& slot) {
                         return !slot || slot->refs_.load() == 1;
                       });
  }
  return std::any_of(slots_.begin(), slots_.end(), [](const auto& slot) {
    return !slot || slot->refs_.load() == 1;
  });
}

bool DxgiNv12Frames::HasPersistentReadbackFailure() const {
  return readback_failures_->load(std::memory_order_relaxed) >= kReadbackFailureLimit;
}

HRESULT DxgiNv12Frames::ProcessFrame(ID3D11Texture2D* texture,
                                    const D3D11_TEXTURE2D_DESC& desc,
                                    const DxgiNv12Frame& slot) {
  if (vertex_shader_) {
    if (direct_input_supported_ &&
        (desc.BindFlags & D3D11_BIND_SHADER_RESOURCE) != 0) {
      ComPtr<ID3D11ShaderResourceView> direct_view;
      if (SUCCEEDED(device_->CreateShaderResourceView(texture, nullptr,
                                                      &direct_view))) {
        DrawNv12(slot, direct_view.Get());
        if (!direct_input_logged_) {
          direct_input_logged_ = true;
          LOG_INFO("DXGI: direct zero-copy shader BGRA->NV12 ({}) enabled ({}x{})",
                   prefer_bt709_full_range_ ? "BT.709 Full" : "BT.601 Limited",
                   desc.Width, desc.Height);
        }
        return S_OK;
      }
      direct_input_supported_ = false;
    }
    if (!EnsureCopyFallback(desc)) return E_FAIL;
    context_->CopyResource(source_.Get(), texture);
    DrawNv12(slot, bgra_view_.Get());
    return S_OK;
  }

  D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC view_desc{};
  view_desc.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
  if (direct_input_supported_ || desc.Format != DXGI_FORMAT_B8G8R8A8_UNORM) {
    ComPtr<ID3D11VideoProcessorInputView> direct_view;
    HRESULT hr = video_->CreateVideoProcessorInputView(
        texture, enumerator_.Get(), &view_desc, &direct_view);
    if (SUCCEEDED(hr)) {
      D3D11_VIDEO_PROCESSOR_STREAM stream{};
      stream.Enable = TRUE;
      stream.pInputSurface = direct_view.Get();
      hr = video_context_->VideoProcessorBlt(processor_.Get(),
                                             slot.output_.Get(), 0, 1, &stream);
      if (SUCCEEDED(hr)) {
        if (!direct_input_logged_ &&
            desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM) {
          direct_input_logged_ = true;
          LOG_INFO("DXGI: direct zero-copy BGRA->NV12 processing enabled ({}x{})",
                   desc.Width, desc.Height);
        }
        return S_OK;
      }
    }
    if (desc.Format != DXGI_FORMAT_B8G8R8A8_UNORM) return hr;
    direct_input_supported_ = false;
    LOG_DEBUG("DXGI: direct video processor input unavailable ({:#x}); "
              "falling back to staging copy",
              static_cast<unsigned>(hr));
  }

  if (!EnsureCopyFallback(desc)) return E_FAIL;
  context_->CopyResource(source_.Get(), texture);
  D3D11_VIDEO_PROCESSOR_STREAM stream{};
  stream.Enable = TRUE;
  stream.pInputSurface = input_.Get();
  return video_context_->VideoProcessorBlt(processor_.Get(), slot.output_.Get(),
                                           0, 1, &stream);
}

HRESULT DxgiNv12Frames::ProcessAyuvFrame(ID3D11Texture2D* texture,
                                         const D3D11_TEXTURE2D_DESC& desc,
                                         const DxgiNv12Frame& slot) {
  if (!vertex_shader_ || !ayuv_shader_) return E_FAIL;
  if (direct_input_supported_ &&
      (desc.BindFlags & D3D11_BIND_SHADER_RESOURCE) != 0) {
    ComPtr<ID3D11ShaderResourceView> direct_view;
    if (SUCCEEDED(
            device_->CreateShaderResourceView(texture, nullptr, &direct_view))) {
      DrawAyuv(slot, direct_view.Get());
      if (!ayuv_logged_) {
        ayuv_logged_ = true;
        LOG_INFO("DXGI: direct zero-copy shader BGRA->AYUV444 (BT.709 Full) "
                 "enabled ({}x{})",
                 desc.Width, desc.Height);
      }
      return S_OK;
    }
    direct_input_supported_ = false;
  }
  if (!EnsureCopyFallback(desc)) return E_FAIL;
  context_->CopyResource(source_.Get(), texture);
  DrawAyuv(slot, bgra_view_.Get());
  if (!ayuv_logged_) {
    ayuv_logged_ = true;
    LOG_INFO("DXGI: shader BGRA->AYUV444 (BT.709 Full) enabled ({}x{})",
             desc.Width, desc.Height);
  }
  return S_OK;
}

ComPtr<DxgiNv12Frame> DxgiNv12Frames::ConvertAyuv(
    ID3D11Texture2D* texture, const D3D11_TEXTURE2D_DESC& desc, UINT width,
    UINT height) {
  for (auto& slot : ayuv_slots_) {
    if (!slot) {
      slot.Attach(new DxgiNv12Frame);
      if (!slot->InitAyuv444(device_.Get(), width, height,
                             consumer_device_.Get())) {
        ayuv_disabled_ = true;
        ayuv_slots_ = {};
        LOG_WARN("DXGI: shared AYUV 4:4:4 output unavailable ({}x{}); falling "
                 "back to NV12 zero-copy",
                 width, height);
        return {};
      }
      slot->readback_failures_ = readback_failures_;
    }
    if (slot->refs_.load(std::memory_order_acquire) != 1) continue;
    const HRESULT acquired = slot->output_key_->AcquireSync(0, 0);
    if (acquired == WAIT_TIMEOUT) continue;
    if (acquired != S_OK) {
      ayuv_disabled_ = true;
      ayuv_slots_ = {};
      LOG_WARN("DXGI: acquiring shared AYUV 4:4:4 surface failed ({:#x}); "
               "falling back to NV12 zero-copy",
               static_cast<unsigned>(acquired));
      return {};
    }
    const HRESULT blt = ProcessAyuvFrame(texture, desc, *slot.Get());
    const HRESULT released = slot->output_key_->ReleaseSync(0);
    if (FAILED(blt) || FAILED(released)) {
      ayuv_disabled_ = true;
      ayuv_slots_ = {};
      LOG_WARN("DXGI: AYUV 4:4:4 conversion failed ({:#x}, {:#x}); falling "
               "back to NV12 zero-copy",
               static_cast<unsigned>(blt), static_cast<unsigned>(released));
      return {};
    }
    return slot;
  }
  return {};
}

ComPtr<DxgiNv12Frame> DxgiNv12Frames::Convert(ID3D11Texture2D* desktop) {
  if (!desktop) return {};
  D3D11_TEXTURE2D_DESC desc{};
  desktop->GetDesc(&desc);
  if (desc.Format != DXGI_FORMAT_B8G8R8A8_UNORM || !desc.Width || !desc.Height ||
      ((desc.Width | desc.Height) & 1))
    return {};
  return Convert(desktop, desc, desc.Width, desc.Height);
}

ComPtr<DxgiNv12Frame> DxgiNv12Frames::Convert(ID3D11Texture2D* texture,
                                              const D3D11_TEXTURE2D_DESC& desc,
                                              UINT width, UINT height) {
  if (disabled_) return {};
  if (sdr_initialized_ &&
      (source_width_ != desc.Width || source_height_ != desc.Height)) {
    *this = DxgiNv12Frames(device_.Get(), consumer_device_.Get(),
                           readback_failures_, prefer_bt709_full_range_,
                           prefer_ayuv444_);
  }
  if (!sdr_initialized_) {
    if (!Init(desc, width, height)) {
      disabled_ = true;
      LOG_WARN(
          "DXGI: BGRA to NV12 video processing unavailable; using CPU "
          "conversion");
      return {};
    }
    sdr_initialized_ = true;
  }
  if (prefer_ayuv444_ && !ayuv_disabled_ && vertex_shader_ && ayuv_shader_ &&
      desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM && desc.Width == width &&
      desc.Height == height) {
    auto ayuv = ConvertAyuv(texture, desc, width, height);
    if (ayuv) return ayuv;
    // If AYUV was disabled due to creation/driver error, seamlessly fall
    // through to NV12 in the same frame; if all AYUV slots are simply in use,
    // honor backpressure like the NV12 pool.
    if (!ayuv_disabled_) return {};
  }
  for (auto& slot : slots_) {
    if (!slot) {
      slot.Attach(new DxgiNv12Frame);
      if (!slot->Init(device_.Get(), video_.Get(), enumerator_.Get(), width,
                      height, consumer_device_.Get(),
                      prefer_bt709_full_range_)) {
        disabled_ = true;
        LOG_WARN("DXGI: shared NV12 output unavailable; using CPU conversion");
        return {};
      }
      slot->scaler_ = scaler_;
      slot->readback_failures_ = readback_failures_;
      if (scaler_)
        slot->frame_.payload.d3d11_nv12.scale = &DxgiNv12Frame::Scale;
    }
    // Only the pool's reference remains when all asynchronous consumers are
    // done.
    if (slot->refs_.load(std::memory_order_acquire) != 1) continue;
    const HRESULT acquired = slot->output_key_->AcquireSync(0, 0);
    if (acquired == WAIT_TIMEOUT) continue;
    if (acquired != S_OK) {
      // A failed or abandoned mutex can leave the shared surface unusable.
      // Fall back to CPU conversion as on a failed ReleaseSync.
      disabled_ = true;
      LOG_WARN("DXGI: acquiring the shared NV12 surface failed ({:#x}); using CPU conversion",
               static_cast<unsigned>(acquired));
      return {};
    }
    const HRESULT blt = ProcessFrame(texture, desc, *slot.Get());
    const HRESULT released = slot->output_key_->ReleaseSync(0);
    if (FAILED(blt) || FAILED(released)) {
      disabled_ = true;
      LOG_WARN(
          "DXGI: NV12 video processing failed ({:#x}, {:#x}); using CPU "
          "conversion",
          static_cast<unsigned>(blt), static_cast<unsigned>(released));
      return {};
    }
    return slot;
  }
  return {};
}

HRESULT DxgiNv12Frames::ProcessP010Frame(ID3D11Texture2D* texture,
                                         const D3D11_TEXTURE2D_DESC& desc,
                                         const DxgiNv12Frame& slot) {
  if (!p010_vertex_shader_ || !p010_y_shader_ || !p010_uv_shader_ ||
      !p010_constants_) {
    return E_FAIL;
  }
  if (direct_hdr_input_supported_ &&
      (desc.BindFlags & D3D11_BIND_SHADER_RESOURCE) != 0) {
    ComPtr<ID3D11ShaderResourceView> direct_view;
    if (SUCCEEDED(
            device_->CreateShaderResourceView(texture, nullptr, &direct_view))) {
      DrawP010(slot, direct_view.Get());
      if (!p010_logged_) {
        p010_logged_ = true;
        LOG_INFO("DXGI: direct zero-copy shader FP16->P010 (BT.2020 PQ {}) "
                 "enabled ({}x{})",
                 p010_full_range_ ? "Full" : "Limited", desc.Width,
                 desc.Height);
      }
      return S_OK;
    }
    direct_hdr_input_supported_ = false;
  }
  if (!EnsureHdrCopyFallback(desc)) return E_FAIL;
  context_->CopyResource(hdr_source_.Get(), texture);
  DrawP010(slot, hdr_view_.Get());
  if (!p010_logged_) {
    p010_logged_ = true;
    LOG_INFO("DXGI: shader FP16->P010 (BT.2020 PQ {}) enabled ({}x{})",
             p010_full_range_ ? "Full" : "Limited", desc.Width, desc.Height);
  }
  return S_OK;
}

ComPtr<DxgiNv12Frame> DxgiNv12Frames::ConvertP010(
    ID3D11Texture2D* fp16_desktop, float sdr_white_scale,
    const MiniRtcHdrMetadata& hdr_metadata) {
  if (disabled_ || p010_disabled_ || !fp16_desktop) return {};
  D3D11_TEXTURE2D_DESC desc{};
  fp16_desktop->GetDesc(&desc);
  if (desc.Format != DXGI_FORMAT_R16G16B16A16_FLOAT || !desc.Width ||
      !desc.Height || ((desc.Width | desc.Height) & 1u) != 0) {
    return {};
  }
  if (!EnsureContext()) {
    p010_disabled_ = true;
    ReleaseP010Resources();
    return {};
  }
  if (p010_width_ != 0 &&
      (p010_width_ != desc.Width || p010_height_ != desc.Height)) {
    ReleaseP010Resources();
  }
  p010_width_ = desc.Width;
  p010_height_ = desc.Height;
  if (!InitP010Shaders()) {
    p010_disabled_ = true;
    ReleaseP010Resources();
    LOG_WARN("DXGI: FP16->P010 shader init failed ({}x{}); falling back to "
             "SDR tone-mapping",
             desc.Width, desc.Height);
    return {};
  }
  const float sdr_white_nits =
      (std::isfinite(sdr_white_scale) && sdr_white_scale > 0.0f)
          ? (sdr_white_scale * dxgi_color::kScRgbReferenceWhiteNits)
          : dxgi_color::kDefaultSdrWhiteNits;
  for (auto& slot : p010_slots_) {
    if (!slot) {
      slot.Attach(new DxgiNv12Frame);
      if (!slot->InitP010(device_.Get(), desc.Width, desc.Height,
                          consumer_device_.Get(), p010_full_range_,
                          sdr_white_nits, hdr_metadata)) {
        p010_disabled_ = true;
        ReleaseP010Resources();
        LOG_WARN("DXGI: shared P010 output unavailable ({}x{}); falling back "
                 "to SDR tone-mapping",
                 desc.Width, desc.Height);
        return {};
      }
      slot->readback_failures_ = readback_failures_;
    }
    if (slot->refs_.load(std::memory_order_acquire) != 1) continue;
    const HRESULT acquired = slot->output_key_->AcquireSync(0, 0);
    if (acquired == WAIT_TIMEOUT) continue;
    if (acquired != S_OK) {
      p010_disabled_ = true;
      ReleaseP010Resources();
      LOG_WARN("DXGI: acquiring shared P010 surface failed ({:#x}); falling "
               "back to SDR tone-mapping",
               static_cast<unsigned>(acquired));
      return {};
    }
    slot->hdr_sdr_white_nits_ = sdr_white_nits;
    slot->frame_.hdr_metadata = hdr_metadata;
    const HRESULT blt = ProcessP010Frame(fp16_desktop, desc, *slot.Get());
    const HRESULT released = slot->output_key_->ReleaseSync(0);
    if (FAILED(blt) || FAILED(released)) {
      p010_disabled_ = true;
      ReleaseP010Resources();
      LOG_WARN("DXGI: FP16->P010 conversion failed ({:#x}, {:#x}); falling "
               "back to SDR tone-mapping",
               static_cast<unsigned>(blt), static_cast<unsigned>(released));
      return {};
    }
    return slot;
  }
  return {};
}

}  // namespace crossdesk
