#ifndef NOMINMAX
#define NOMINMAX
#endif

#include "d3d11_opengl_video.h"

#include <d3d11.h>
#include <d3d11_4.h>
#include <d3dcompiler.h>
#include <dxgi.h>
#include <wrl/client.h>
#include <GL/gl.h>
#include <GL/glext.h>
#include <GL/wglext.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>
#include <utility>

namespace crossdesk {
using Microsoft::WRL::ComPtr;

namespace {
constexpr size_t kInteropSlotCount = 2;

template <typename T>
T WglExtension(const char* name) {
  const auto address = wglGetProcAddress(name);
  const auto value = reinterpret_cast<uintptr_t>(address);
  return value > 3 && address != reinterpret_cast<PROC>(-1)
             ? reinterpret_cast<T>(address)
             : nullptr;
}

struct alignas(16) P010ToneMapConstants {
  float uv_crop_x;
  float uv_crop_y;
  float uv_crop_w;
  float uv_crop_h;
  float tex_width;
  float tex_height;
  float content_peak_nits;
  float pad0;
  uint32_t full_range;
  uint32_t color_matrix;    // 0=BT.601, 1=BT.709, 2=BT.2020
  uint32_t color_transfer;  // 0=SDR, 1=ST.2084 PQ, 2=HLG
  uint32_t pad1;
};
static_assert(sizeof(P010ToneMapConstants) == 48,
              "P010ToneMapConstants must be 16-byte aligned");

constexpr char kP010ToneMapHlsl[] = R"hlsl(
Texture2D<float4> tex_y  : register(t0);
Texture2D<float4> tex_uv : register(t1);
SamplerState linear_sampler : register(s0);

cbuffer P010Constants : register(b0) {
  float4 uv_crop;
  float2 texture_size;
  float  content_peak_nits;
  float  pad0;
  uint   full_range;
  uint   color_matrix;
  uint   color_transfer;
  uint   pad1;
};

struct VSOut {
  float4 pos : SV_Position;
  float2 uv  : TEXCOORD0;
};

VSOut P010VS(uint vid : SV_VertexID) {
  float2 positions[4] = {
    float2(-1.0,  1.0),
    float2( 1.0,  1.0),
    float2(-1.0, -1.0),
    float2( 1.0, -1.0)
  };
  float2 texcoords[4] = {
    float2(0.0, 0.0),
    float2(1.0, 0.0),
    float2(0.0, 1.0),
    float2(1.0, 1.0)
  };
  VSOut output;
  output.pos = float4(positions[vid], 0.0, 1.0);
  output.uv = texcoords[vid];
  return output;
}

float PqEotfScalar(float pq) {
  const float m1 = 2610.0 / 16384.0;
  const float m2 = 2523.0 / 4096.0 * 128.0;
  const float c1 = 3424.0 / 4096.0;
  const float c2 = 2413.0 / 4096.0 * 32.0;
  const float c3 = 2392.0 / 4096.0 * 32.0;
  float n = pow(max(saturate(pq), 0.0), 1.0 / m2);
  float num = max(n - c1, 0.0);
  float den = max(c2 - c3 * n, 1e-6);
  return pow(max(num / den, 0.0), 1.0 / m1);
}

float3 PqEotf(float3 pq) {
  return float3(PqEotfScalar(pq.r), PqEotfScalar(pq.g), PqEotfScalar(pq.b));
}

float PqOetfScalar(float lin) {
  const float m1 = 2610.0 / 16384.0;
  const float m2 = 2523.0 / 4096.0 * 128.0;
  const float c1 = 3424.0 / 4096.0;
  const float c2 = 2413.0 / 4096.0 * 32.0;
  const float c3 = 2392.0 / 4096.0 * 32.0;
  float y = pow(max(saturate(lin), 0.0), m1);
  return pow(max((c1 + c2 * y) / (1.0 + c3 * y), 0.0), m2);
}

float HlgInvOetfScalar(float e) {
  const float a = 0.17883277;
  const float b = 0.28466892;
  const float c = 0.55991073;
  e = saturate(e);
  return (e <= 0.5) ? (e * e) / 3.0 : (exp((e - c) / a) + b) / 12.0;
}

float3 HlgToLinearNits(float3 hlg) {
  float3 lin = float3(HlgInvOetfScalar(hlg.r),
                      HlgInvOetfScalar(hlg.g),
                      HlgInvOetfScalar(hlg.b));
  float ys = dot(lin, float3(0.2627, 0.6780, 0.0593));
  float ootf = 1000.0 * pow(max(ys, 1e-6), 0.2);
  return lin * ootf;
}

float Bt2390Eetf(float e_pq, float src_peak, float dst_peak) {
  if (src_peak <= dst_peak + 1.0) return saturate(e_pq);
  float e_src_max = max(PqOetfScalar(src_peak / 10000.0), 1e-5);
  float e_dst_max = PqOetfScalar(dst_peak / 10000.0);
  float e1 = saturate(e_pq / e_src_max);
  float max_lum = clamp(e_dst_max / e_src_max, 0.01, 1.0);
  float ks = 1.5 * max_lum - 0.5;
  float e2 = e1;
  if (e1 > ks && ks < 1.0) {
    float span = max(1.0 - ks, 1e-5);
    float b = saturate((e1 - ks) / span);
    float b2 = b * b;
    float b3 = b2 * b;
    float h00 = 2.0 * b3 - 3.0 * b2 + 1.0;
    float h10 = b3 - 2.0 * b2 + b;
    float h01 = -2.0 * b3 + 3.0 * b2;
    e2 = h00 * ks + h10 * span + h01 * max_lum;
  }
  return clamp(e2 * e_src_max, 0.0, e_dst_max);
}

float3 Bt2020ToBt709(float3 c) {
  float3 rgb709 = float3(
      dot(c, float3( 1.6604910, -0.5876411, -0.0728499)),
      dot(c, float3(-0.1245505,  1.1328999, -0.0083494)),
      dot(c, float3(-0.0181508, -0.1005789,  1.1187297)));
  float lowest = min(rgb709.r, min(rgb709.g, rgb709.b));
  if (lowest < 0.0) {
    float lum = dot(rgb709, float3(0.2126, 0.7152, 0.0722));
    if (lum <= 0.0) {
      rgb709 = float3(0.0, 0.0, 0.0);
    } else {
      float scale = lum / (lum - lowest);
      rgb709 = lerp(float3(lum, lum, lum), rgb709, scale);
    }
  }
  return saturate(rgb709);
}

float3 LinearToSrgb(float3 lin) {
  lin = saturate(lin);
  float3 lo = 12.92 * lin;
  float3 hi = 1.055 * pow(max(lin, float3(0.0031308, 0.0031308, 0.0031308)), 1.0 / 2.4) - 0.055;
  return lerp(lo, hi, step(0.0031308, lin));
}

float3 MapLinear2020NitsToSdrSrgb(float3 rgb_nits, float src_peak) {
  const float dst_peak = 203.0;
  rgb_nits = max(rgb_nits, float3(0.0, 0.0, 0.0));
  float clamped_src = clamp(src_peak, dst_peak, 10000.0);
  float max_c = max(rgb_nits.r, max(rgb_nits.g, rgb_nits.b));
  float3 mapped_nits = rgb_nits;
  if (max_c > 1e-5 && clamped_src > dst_peak + 1.0) {
    float pq_max = PqOetfScalar(max_c / 10000.0);
    float pq_mapped = Bt2390Eetf(pq_max, clamped_src, dst_peak);
    float mapped_max_nits = PqEotfScalar(pq_mapped) * 10000.0;
    mapped_nits = min(rgb_nits * (mapped_max_nits / max_c), float3(dst_peak, dst_peak, dst_peak));
  } else {
    mapped_nits = min(rgb_nits, float3(dst_peak, dst_peak, dst_peak));
  }
  float3 lin709 = Bt2020ToBt709(mapped_nits / dst_peak);
  return LinearToSrgb(lin709);
}

float2 ClampYCoord(float2 logical_uv) {
  float2 inv_tex = float2(1.0, 1.0) / max(texture_size, float2(1.0, 1.0));
  float2 min_tc = uv_crop.xy + inv_tex * 0.5;
  float2 max_tc = uv_crop.xy + uv_crop.zw - inv_tex * 0.5;
  return clamp(uv_crop.xy + logical_uv * uv_crop.zw, min_tc, max_tc);
}

float2 ClampUvCoord(float2 logical_uv) {
  float2 inv_uv = float2(2.0, 2.0) / max(texture_size, float2(2.0, 2.0));
  float2 min_tc = uv_crop.xy + inv_uv * 0.5;
  float2 max_tc = uv_crop.xy + uv_crop.zw - inv_uv * 0.5;
  return clamp(uv_crop.xy + logical_uv * uv_crop.zw, min_tc, max_tc);
}

float4 P010ToSdrPS(VSOut input) : SV_Target {
  float y = tex_y.SampleLevel(linear_sampler, ClampYCoord(input.uv), 0.0).r;
  float2 uv = tex_uv.SampleLevel(linear_sampler, ClampUvCoord(input.uv), 0.0).rg -
              float2(32768.0 / 65535.0, 32768.0 / 65535.0);
  if (full_range == 0u) {
    y = (y - (4096.0 / 65535.0)) * (65535.0 / 56064.0);
    uv *= (65535.0 / 57344.0);
  } else {
    y *= (65535.0 / 65472.0);
    uv *= (65535.0 / 65472.0);
  }

  float3 rgb;
  if (color_matrix == 2u) {
    rgb = saturate(float3(
        y + 1.4746 * uv.y,
        y - 0.164553 * uv.x - 0.571353 * uv.y,
        y + 1.8814 * uv.x));
  } else if (color_matrix == 1u) {
    rgb = saturate(float3(
        y + 1.5748 * uv.y,
        y - 0.187324 * uv.x - 0.468124 * uv.y,
        y + 1.8556 * uv.x));
  } else {
    rgb = saturate(float3(
        y + 1.402 * uv.y,
        y - 0.344136 * uv.x - 0.714136 * uv.y,
        y + 1.772 * uv.x));
  }

  if (color_transfer != 0u) {
    float3 lin_nits = (color_transfer == 1u)
        ? (PqEotf(rgb) * 10000.0)
        : HlgToLinearNits(rgb);
    return float4(MapLinear2020NitsToSdrSrgb(lin_nits, content_peak_nits), 1.0);
  }
  return float4(rgb, 1.0);
}
)hlsl";

struct ResolvedP010Color {
  bool full_range = false;
  uint32_t matrix = 2u;    // default BT.2020 when unspecified on HDR
  uint32_t transfer = 0u;  // 0=SDR, 1=PQ, 2=HLG
  float content_peak_nits = 1000.0f;
};

ResolvedP010Color ResolveP010Color(const MiniRtcNativeVideoFrame& frame) {
  ResolvedP010Color out{};
  const MiniRtcVideoColorSpace cs = MiniRtcNativeVideoFrameGetColorSpace(&frame);
  out.full_range = cs.range == MiniRtcColorRangeFull;
  if (cs.matrix == MiniRtcColorMatrixBt2020) {
    out.matrix = 2u;
  } else if (cs.matrix == MiniRtcColorMatrixBt709) {
    out.matrix = 1u;
  } else {
    out.matrix = 0u;
  }
  if (cs.transfer == MiniRtcColorTransferPqSt2084) {
    out.transfer = 1u;
  } else if (cs.transfer == MiniRtcColorTransferHlg) {
    out.transfer = 2u;
  } else {
    out.transfer = 0u;
  }
  // Fallback to payload fields if top-level HDR fields were left default.
  if (frame.type == MiniRtcNativeVideoFrameD3D11DecodedP010) {
    const auto& p = frame.payload.d3d11_decoded_p010;
    if (!out.full_range && p.full_range != 0) out.full_range = true;
    if (out.matrix == 0u && p.color_matrix != MiniRtcColorMatrixBt601) {
      out.matrix = (p.color_matrix == MiniRtcColorMatrixBt2020) ? 2u : 1u;
    }
    if (out.transfer == 0u && p.color_transfer != MiniRtcColorTransferSdr) {
      out.transfer = (p.color_transfer == MiniRtcColorTransferPqSt2084) ? 1u : 2u;
    }
  }
  if (cs.hdr_metadata.valid) {
    if (cs.hdr_metadata.max_cll > 0) {
      out.content_peak_nits = static_cast<float>(cs.hdr_metadata.max_cll);
    } else if (cs.hdr_metadata.max_display_mastering_luminance > 0) {
      out.content_peak_nits =
          static_cast<float>(cs.hdr_metadata.max_display_mastering_luminance);
    }
  }
  out.content_peak_nits =
      (std::max)(203.0f, (std::min)(out.content_peak_nits, 10000.0f));
  return out;
}

class ScopedKeyedMutex {
 public:
  explicit ScopedKeyedMutex(ID3D11Texture2D* tex) {
    if (!tex) return;
    if (SUCCEEDED(tex->QueryInterface(IID_PPV_ARGS(mutex_.GetAddressOf()))) &&
        mutex_) {
      has_mutex_ = true;
      acquired_ = (mutex_->AcquireSync(0, 100) == S_OK);
    }
  }
  ~ScopedKeyedMutex() {
    if (acquired_ && mutex_) {
      mutex_->ReleaseSync(0);
    }
  }
  bool Ok() const { return !has_mutex_ || acquired_; }

 private:
  ComPtr<IDXGIKeyedMutex> mutex_;
  bool has_mutex_ = false;
  bool acquired_ = false;
};
}  // namespace

struct D3D11OpenGlVideo::Impl {
  struct InteropSlot {
    ComPtr<ID3D11Texture2D> shared_output;
    GLuint texture = 0;
    HANDLE object = nullptr;
    bool locked = false;
    bool params_configured = false;
  };

  ComPtr<ID3D11Device> device;
  ComPtr<ID3D11DeviceContext> immediate;
  ComPtr<ID3D11VideoDevice> video;
  ComPtr<ID3D11VideoContext> context;
  ComPtr<ID3D11VideoProcessorEnumerator> enumerator;
  ComPtr<ID3D11VideoProcessor> processor;
  ComPtr<ID3D11Texture2D> converted;
  ComPtr<ID3D11VideoProcessorOutputView> view;

  // Lazy P010 HLSL tone-mapping pipeline (writes BGRA8 SDR to `converted`).
  ComPtr<ID3D11RenderTargetView> p010_rtv;
  ComPtr<ID3D11VertexShader> p010_vs;
  ComPtr<ID3D11PixelShader> p010_ps;
  ComPtr<ID3D11Buffer> p010_cb;
  ComPtr<ID3D11SamplerState> p010_sampler;
  ComPtr<ID3D11Texture2D> p010_srv_copy;
  ComPtr<ID3D11ShaderResourceView> p010_copy_y_srv;
  ComPtr<ID3D11ShaderResourceView> p010_copy_uv_srv;
  UINT p010_copy_width = 0;
  UINT p010_copy_height = 0;

  std::array<InteropSlot, kInteropSlotCount> slots{};
  size_t slot_count = 0;
  size_t active_slot = 0;
  bool has_active_slot = false;
  UINT source_width = 0, source_height = 0, width = 0, height = 0;
  bool stream_state_initialized = false;
  uint32_t last_crop_x = 0, last_crop_y = 0;
  bool last_bt709 = false, last_full_range = false;
  HANDLE interop = nullptr;
  PFNWGLDXCLOSEDEVICENVPROC close = nullptr;
  PFNWGLDXUNREGISTEROBJECTNVPROC unregister_object = nullptr;
  PFNWGLDXLOCKOBJECTSNVPROC lock = nullptr;
  PFNWGLDXUNLOCKOBJECTSNVPROC unlock = nullptr;

  bool InitializeCommon(ID3D11Device* source_device, UINT sw, UINT sh, UINT w,
                        UINT h) {
    auto extensions = WglExtension<PFNWGLGETEXTENSIONSSTRINGARBPROC>(
        "wglGetExtensionsStringARB");
    if (!extensions || !wglGetCurrentDC()) return false;
    const char* list = extensions(wglGetCurrentDC());
    if (!list || std::string_view(list).find("WGL_NV_DX_interop2") ==
                     std::string_view::npos)
      return false;
    auto open = WglExtension<PFNWGLDXOPENDEVICENVPROC>("wglDXOpenDeviceNV");
    auto register_object =
        WglExtension<PFNWGLDXREGISTEROBJECTNVPROC>("wglDXRegisterObjectNV");
    close = WglExtension<PFNWGLDXCLOSEDEVICENVPROC>("wglDXCloseDeviceNV");
    unregister_object =
        WglExtension<PFNWGLDXUNREGISTEROBJECTNVPROC>("wglDXUnregisterObjectNV");
    lock = WglExtension<PFNWGLDXLOCKOBJECTSNVPROC>("wglDXLockObjectsNV");
    unlock = WglExtension<PFNWGLDXUNLOCKOBJECTSNVPROC>("wglDXUnlockObjectsNV");
    if (!open || !close || !register_object || !unregister_object || !lock ||
        !unlock)
      return false;
    device = source_device;
    // Enable D3D11 device multithread protection so WGL conversion and
    // concurrent decoder/D3D11 Flip threads share the device safely.
    {
      ComPtr<ID3D11Multithread> mt;
      if (SUCCEEDED(device.As(&mt)) && mt) {
        mt->SetMultithreadProtected(TRUE);
      }
    }
    // Open fails cleanly when WGL and the decoder use incompatible adapters.
    interop = open(device.Get());
    if (!interop) return false;
    device->GetImmediateContext(&immediate);
    if (!immediate) return false;

    source_width = sw;
    source_height = sh;
    width = w;
    height = h;

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = w;
    desc.Height = h;
    desc.ArraySize = desc.MipLevels = desc.SampleDesc.Count = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET;
    if (FAILED(device->CreateTexture2D(&desc, nullptr, &converted)))
      return false;

    desc.BindFlags |= D3D11_BIND_SHADER_RESOURCE;
    desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED;
    // Double-buffer the registered WGL interop texture so D3D11 conversion for
    // frame N+1 overlaps with GL sampling frame N without cross-API stalls.
    slot_count = 0;
    for (size_t i = 0; i < kInteropSlotCount; ++i) {
      InteropSlot candidate{};
      if (FAILED(device->CreateTexture2D(&desc, nullptr,
                                         &candidate.shared_output))) {
        break;
      }
      glGenTextures(1, &candidate.texture);
      if (!candidate.texture) {
        if (i > 0) {
          while (glGetError() != GL_NO_ERROR) {}
        }
        break;
      }
      candidate.object =
          register_object(interop, candidate.shared_output.Get(),
                          candidate.texture, GL_TEXTURE_2D,
                          WGL_ACCESS_READ_ONLY_NV);
      if (!candidate.object) {
        glDeleteTextures(1, &candidate.texture);
        if (i > 0) {
          while (glGetError() != GL_NO_ERROR) {}
        }
        break;
      }
      slots[slot_count++] = std::move(candidate);
    }
    if (slot_count == 0) return false;

    stream_state_initialized = false;
    has_active_slot = false;
    active_slot = 0;
    return true;
  }

  bool EnsureVideoProcessor() {
    if (processor && enumerator && view && video && context) return true;
    if (!device || !immediate || !converted) return false;
    if (FAILED(device.As(&video)) || FAILED(immediate.As(&context)))
      return false;

    const auto create_enumerator = [&](D3D11_VIDEO_USAGE usage) -> bool {
      enumerator.Reset();
      D3D11_VIDEO_PROCESSOR_CONTENT_DESC content{};
      content.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
      content.InputWidth = source_width;
      content.InputHeight = source_height;
      content.OutputWidth = width;
      content.OutputHeight = height;
      content.InputFrameRate = content.OutputFrameRate = {60, 1};
      content.Usage = usage;
      return SUCCEEDED(
          video->CreateVideoProcessorEnumerator(&content, &enumerator));
    };
    if ((!create_enumerator(D3D11_VIDEO_USAGE_OPTIMAL_SPEED) &&
         !create_enumerator(D3D11_VIDEO_USAGE_PLAYBACK_NORMAL)) ||
        FAILED(video->CreateVideoProcessor(enumerator.Get(), 0, &processor)))
      return false;

    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC view_desc{};
    view_desc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
    if (FAILED(video->CreateVideoProcessorOutputView(
            converted.Get(), enumerator.Get(), &view_desc, &view)))
      return false;

    D3D11_VIDEO_PROCESSOR_COLOR_SPACE rgb{};
    rgb.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255;
    context->VideoProcessorSetOutputColorSpace(processor.Get(), &rgb);
    context->VideoProcessorSetStreamFrameFormat(
        processor.Get(), 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
    context->VideoProcessorSetStreamAutoProcessingMode(processor.Get(), 0,
                                                       FALSE);
    const RECT destination{0, 0, LONG(width), LONG(height)};
    context->VideoProcessorSetStreamDestRect(processor.Get(), 0, TRUE,
                                             &destination);
    context->VideoProcessorSetOutputTargetRect(processor.Get(), TRUE,
                                               &destination);
    stream_state_initialized = false;
    return true;
  }

  bool EnsureP010Pipeline() {
    if (p010_rtv && p010_vs && p010_ps && p010_cb && p010_sampler) return true;
    if (!device || !immediate || !converted) return false;

    if (!p010_rtv) {
      if (FAILED(device->CreateRenderTargetView(converted.Get(), nullptr,
                                                &p010_rtv))) {
        return false;
      }
    }
    if (!p010_vs || !p010_ps) {
      ComPtr<ID3DBlob> vs_blob;
      ComPtr<ID3DBlob> ps_blob;
      ComPtr<ID3DBlob> err_blob;
      if (FAILED(D3DCompile(kP010ToneMapHlsl, sizeof(kP010ToneMapHlsl) - 1,
                            "d3d11_opengl_p010.hlsl", nullptr, nullptr,
                            "P010VS", "vs_4_0", D3DCOMPILE_OPTIMIZATION_LEVEL3,
                            0, vs_blob.GetAddressOf(),
                            err_blob.GetAddressOf()))) {
        return false;
      }
      if (FAILED(D3DCompile(kP010ToneMapHlsl, sizeof(kP010ToneMapHlsl) - 1,
                            "d3d11_opengl_p010.hlsl", nullptr, nullptr,
                            "P010ToSdrPS", "ps_4_0",
                            D3DCOMPILE_OPTIMIZATION_LEVEL3, 0,
                            ps_blob.GetAddressOf(),
                            err_blob.ReleaseAndGetAddressOf()))) {
        return false;
      }
      if (FAILED(device->CreateVertexShader(vs_blob->GetBufferPointer(),
                                            vs_blob->GetBufferSize(), nullptr,
                                            &p010_vs)) ||
          FAILED(device->CreatePixelShader(ps_blob->GetBufferPointer(),
                                           ps_blob->GetBufferSize(), nullptr,
                                           &p010_ps))) {
        return false;
      }
    }
    if (!p010_cb) {
      D3D11_BUFFER_DESC cb_desc{};
      cb_desc.ByteWidth = sizeof(P010ToneMapConstants);
      cb_desc.Usage = D3D11_USAGE_DEFAULT;
      cb_desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
      if (FAILED(device->CreateBuffer(&cb_desc, nullptr, &p010_cb))) {
        return false;
      }
    }
    if (!p010_sampler) {
      D3D11_SAMPLER_DESC samp{};
      samp.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
      samp.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
      samp.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
      samp.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
      samp.MaxLOD = D3D11_FLOAT32_MAX;
      if (FAILED(device->CreateSamplerState(&samp, &p010_sampler))) {
        return false;
      }
    }
    return true;
  }

  bool EnsureP010SrvCopy(UINT sw, UINT sh) {
    if (p010_srv_copy && p010_copy_y_srv && p010_copy_uv_srv &&
        p010_copy_width == sw && p010_copy_height == sh) {
      return true;
    }
    p010_srv_copy.Reset();
    p010_copy_y_srv.Reset();
    p010_copy_uv_srv.Reset();
    p010_copy_width = 0;
    p010_copy_height = 0;

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = sw;
    desc.Height = sh;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_P010;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(device->CreateTexture2D(&desc, nullptr, &p010_srv_copy))) {
      return false;
    }
    D3D11_SHADER_RESOURCE_VIEW_DESC y_desc{};
    y_desc.Format = DXGI_FORMAT_R16_UNORM;
    y_desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    y_desc.Texture2D.MipLevels = 1;
    D3D11_SHADER_RESOURCE_VIEW_DESC uv_desc{};
    uv_desc.Format = DXGI_FORMAT_R16G16_UNORM;
    uv_desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    uv_desc.Texture2D.MipLevels = 1;
    if (FAILED(device->CreateShaderResourceView(p010_srv_copy.Get(), &y_desc,
                                                &p010_copy_y_srv)) ||
        FAILED(device->CreateShaderResourceView(p010_srv_copy.Get(), &uv_desc,
                                                &p010_copy_uv_srv))) {
      p010_srv_copy.Reset();
      p010_copy_y_srv.Reset();
      p010_copy_uv_srv.Reset();
      return false;
    }
    p010_copy_width = sw;
    p010_copy_height = sh;
    return true;
  }

  bool PrepareNextSlot(size_t* out_next_slot) {
    if (slot_count == 0) return false;
    const size_t next_slot =
        has_active_slot ? (active_slot + 1) % slot_count : 0;
    // In single-slot fallback, release the GL lock before overwriting it.
    if (slots[next_slot].locked) {
      if (!unlock(interop, 1, &slots[next_slot].object)) return false;
      slots[next_slot].locked = false;
    }
    *out_next_slot = next_slot;
    return true;
  }

  void CopyConvertedToSlotLocked(size_t next_slot) {
    // WGL can sample tiles from two frames when D3D11 writes directly into
    // the registered texture. Submit a full GPU copy into the inactive
    // ping-pong slot before transferring ownership to OpenGL.
    immediate->CopyResource(slots[next_slot].shared_output.Get(),
                            converted.Get());
    immediate->Flush();
  }

  bool BindSlotToGl(size_t next_slot, GLuint* out_texture) {
    if (has_active_slot && active_slot != next_slot &&
        slots[active_slot].locked) {
      if (!unlock(interop, 1, &slots[active_slot].object)) return false;
      slots[active_slot].locked = false;
    }
    slots[next_slot].locked =
        lock(interop, 1, &slots[next_slot].object) != FALSE;
    if (!slots[next_slot].locked) return false;
    if (!slots[next_slot].params_configured) {
      GLint previous_texture = 0;
      glGetIntegerv(GL_TEXTURE_BINDING_2D, &previous_texture);
      glBindTexture(GL_TEXTURE_2D, slots[next_slot].texture);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
      glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(previous_texture));
      if (glGetError() != GL_NO_ERROR) return false;
      slots[next_slot].params_configured = true;
    }
    active_slot = next_slot;
    has_active_slot = true;
    *out_texture = slots[next_slot].texture;
    return true;
  }

  bool ConvertNv12(ID3D11Texture2D* input, const MiniRtcNativeVideoFrame& frame,
                   GLuint* out_texture) {
    size_t next_slot = 0;
    if (!PrepareNextSlot(&next_slot)) return false;

    {
      ScopedD3D11DeviceContextLock<ID3D11Device, ID3D11Multithread> ctx_lock(
          device.Get());
      if (!EnsureVideoProcessor()) return false;

      D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC desc{};
      desc.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
      ComPtr<ID3D11VideoProcessorInputView> source_view;
      if (FAILED(video->CreateVideoProcessorInputView(input, enumerator.Get(),
                                                      &desc, &source_view)))
        return false;
      const auto& src = frame.payload.d3d11_decoded_nv12;
      const bool bt709 = src.bt709 != 0;
      const bool full_range = src.full_range != 0;
      if (!stream_state_initialized || last_crop_x != src.crop_x ||
          last_crop_y != src.crop_y) {
        const RECT source{LONG(src.crop_x), LONG(src.crop_y),
                          LONG(src.crop_x + width), LONG(src.crop_y + height)};
        context->VideoProcessorSetStreamSourceRect(processor.Get(), 0, TRUE,
                                                   &source);
        last_crop_x = src.crop_x;
        last_crop_y = src.crop_y;
      }
      if (!stream_state_initialized || last_bt709 != bt709 ||
          last_full_range != full_range) {
        D3D11_VIDEO_PROCESSOR_COLOR_SPACE color{};
        color.YCbCr_Matrix = bt709 ? 1 : 0;
        color.Nominal_Range = full_range
                                  ? D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255
                                  : D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
        context->VideoProcessorSetStreamColorSpace(processor.Get(), 0, &color);
        last_bt709 = bt709;
        last_full_range = full_range;
      }
      stream_state_initialized = true;

      D3D11_VIDEO_PROCESSOR_STREAM stream{};
      stream.Enable = TRUE;
      stream.pInputSurface = source_view.Get();
      if (FAILED(context->VideoProcessorBlt(processor.Get(), view.Get(), 0, 1,
                                            &stream)))
        return false;
      CopyConvertedToSlotLocked(next_slot);
    }
    return BindSlotToGl(next_slot, out_texture);
  }

  bool ConvertP010(ID3D11Texture2D* input, const D3D11_TEXTURE2D_DESC& in_desc,
                   uint32_t crop_x, uint32_t crop_y,
                   const MiniRtcNativeVideoFrame& frame, GLuint* out_texture) {
    if (!EnsureP010Pipeline()) return false;
    size_t next_slot = 0;
    if (!PrepareNextSlot(&next_slot)) return false;

    {
      // Lock order: IDXGIKeyedMutex -> SharedD3D11DeviceContextMutex/ID3D11Multithread
      // matches D3D11FlipVideoRenderer::RenderSingleFrameOnRenderThread.
      ScopedKeyedMutex keyed_mutex(input);
      if (!keyed_mutex.Ok()) return false;

      ScopedD3D11DeviceContextLock<ID3D11Device, ID3D11Multithread> ctx_lock(
          device.Get());

      ComPtr<ID3D11ShaderResourceView> transient_y_srv;
      ComPtr<ID3D11ShaderResourceView> transient_uv_srv;
      ID3D11ShaderResourceView* srvs[2] = {nullptr, nullptr};

      if ((in_desc.BindFlags & D3D11_BIND_SHADER_RESOURCE) != 0) {
        D3D11_SHADER_RESOURCE_VIEW_DESC y_desc{};
        y_desc.Format = DXGI_FORMAT_R16_UNORM;
        y_desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        y_desc.Texture2D.MipLevels = 1;
        D3D11_SHADER_RESOURCE_VIEW_DESC uv_desc{};
        uv_desc.Format = DXGI_FORMAT_R16G16_UNORM;
        uv_desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        uv_desc.Texture2D.MipLevels = 1;
        if (SUCCEEDED(device->CreateShaderResourceView(input, &y_desc,
                                                       &transient_y_srv)) &&
            SUCCEEDED(device->CreateShaderResourceView(input, &uv_desc,
                                                       &transient_uv_srv))) {
          srvs[0] = transient_y_srv.Get();
          srvs[1] = transient_uv_srv.Get();
        }
      }
      if (!srvs[0] || !srvs[1]) {
        // Decoder P010 surfaces sometimes lack D3D11_BIND_SHADER_RESOURCE.
        // Perform a GPU-only copy into a cached SRV-bindable P010 texture.
        if (!EnsureP010SrvCopy(in_desc.Width, in_desc.Height)) return false;
        immediate->CopySubresourceRegion(p010_srv_copy.Get(), 0, 0, 0, 0, input,
                                         0, nullptr);
        srvs[0] = p010_copy_y_srv.Get();
        srvs[1] = p010_copy_uv_srv.Get();
      }

      const ResolvedP010Color resolved = ResolveP010Color(frame);
      P010ToneMapConstants cb{};
      const float inv_w =
          in_desc.Width > 0 ? 1.0f / static_cast<float>(in_desc.Width) : 1.0f;
      const float inv_h =
          in_desc.Height > 0 ? 1.0f / static_cast<float>(in_desc.Height) : 1.0f;
      cb.uv_crop_x = static_cast<float>(crop_x) * inv_w;
      cb.uv_crop_y = static_cast<float>(crop_y) * inv_h;
      cb.uv_crop_w = static_cast<float>(width) * inv_w;
      cb.uv_crop_h = static_cast<float>(height) * inv_h;
      cb.tex_width = static_cast<float>(in_desc.Width);
      cb.tex_height = static_cast<float>(in_desc.Height);
      cb.content_peak_nits = resolved.content_peak_nits;
      cb.full_range = resolved.full_range ? 1u : 0u;
      cb.color_matrix = resolved.matrix;
      cb.color_transfer = resolved.transfer;
      immediate->UpdateSubresource(p010_cb.Get(), 0, nullptr, &cb, 0, 0);

      ID3D11RenderTargetView* rtv = p010_rtv.Get();
      immediate->OMSetRenderTargets(1, &rtv, nullptr);
      immediate->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFFu);
      immediate->OMSetDepthStencilState(nullptr, 0);
      immediate->RSSetState(nullptr);

      D3D11_VIEWPORT vp{};
      vp.Width = static_cast<float>(width);
      vp.Height = static_cast<float>(height);
      vp.MaxDepth = 1.0f;
      immediate->RSSetViewports(1, &vp);

      immediate->IASetInputLayout(nullptr);
      immediate->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
      immediate->VSSetShader(p010_vs.Get(), nullptr, 0);
      immediate->PSSetShader(p010_ps.Get(), nullptr, 0);
      ID3D11Buffer* cbs[1] = {p010_cb.Get()};
      immediate->PSSetConstantBuffers(0, 1, cbs);
      ID3D11SamplerState* samplers[1] = {p010_sampler.Get()};
      immediate->PSSetSamplers(0, 1, samplers);
      immediate->PSSetShaderResources(0, 2, srvs);
      immediate->Draw(4, 0);

      // Unbind SRVs and RTV so the shared decoder device context never retains
      // dangling references to transient decoded surfaces.
      ID3D11ShaderResourceView* null_srvs[2] = {nullptr, nullptr};
      immediate->PSSetShaderResources(0, 2, null_srvs);
      ID3D11RenderTargetView* null_rtv = nullptr;
      immediate->OMSetRenderTargets(1, &null_rtv, nullptr);

      CopyConvertedToSlotLocked(next_slot);
    }

    return BindSlotToGl(next_slot, out_texture);
  }

  void Reset() {
    for (size_t i = 0; i < slot_count; ++i) {
      auto& slot = slots[i];
      if (slot.locked) unlock(interop, 1, &slot.object);
      if (slot.object) unregister_object(interop, slot.object);
      if (slot.texture) glDeleteTextures(1, &slot.texture);
    }
    if (interop) close(interop);
    *this = {};
  }
};

D3D11OpenGlVideo::D3D11OpenGlVideo() : impl_(std::make_unique<Impl>()) {}
D3D11OpenGlVideo::~D3D11OpenGlVideo() = default;
void D3D11OpenGlVideo::Reset() { impl_->Reset(); }

unsigned int D3D11OpenGlVideo::Convert(const MiniRtcNativeVideoFrame& frame) {
  ID3D11Texture2D* input = nullptr;
  ComPtr<ID3D11Texture2D> opened_shared;
  uint32_t crop_x = 0;
  uint32_t crop_y = 0;
  bool is_p010 = false;

  if (frame.type == MiniRtcNativeVideoFrameD3D11DecodedNv12) {
    input =
        static_cast<ID3D11Texture2D*>(frame.payload.d3d11_decoded_nv12.texture);
    crop_x = frame.payload.d3d11_decoded_nv12.crop_x;
    crop_y = frame.payload.d3d11_decoded_nv12.crop_y;
    is_p010 = false;
  } else if (frame.type == MiniRtcNativeVideoFrameD3D11DecodedP010) {
    input =
        static_cast<ID3D11Texture2D*>(frame.payload.d3d11_decoded_p010.texture);
    crop_x = frame.payload.d3d11_decoded_p010.crop_x;
    crop_y = frame.payload.d3d11_decoded_p010.crop_y;
    is_p010 = true;
  } else if (frame.type == MiniRtcNativeVideoFrameD3D11P010) {
    input = static_cast<ID3D11Texture2D*>(frame.payload.d3d11_p010.texture);
    if (!input && frame.payload.d3d11_p010.shared_handle && impl_->device) {
      if (SUCCEEDED(impl_->device->OpenSharedResource(
              static_cast<HANDLE>(frame.payload.d3d11_p010.shared_handle),
              IID_PPV_ARGS(opened_shared.GetAddressOf())))) {
        input = opened_shared.Get();
      }
    }
    is_p010 = true;
  } else {
    return 0;
  }

  if (!input || frame.width == 0 || frame.height == 0) return 0;

  ComPtr<ID3D11Device> device;
  input->GetDevice(&device);
  if (!device) return 0;

  D3D11_TEXTURE2D_DESC desc{};
  input->GetDesc(&desc);
  const DXGI_FORMAT expected_format =
      is_p010 ? DXGI_FORMAT_P010 : DXGI_FORMAT_NV12;
  if (desc.Format != expected_format || frame.width > desc.Width ||
      frame.height > desc.Height || crop_x > desc.Width - frame.width ||
      crop_y > desc.Height - frame.height)
    return 0;

  auto& state = *impl_;
  const bool changed =
      device.Get() != state.device.Get() || state.source_width != desc.Width ||
      state.source_height != desc.Height || state.width != frame.width ||
      state.height != frame.height;
  if (changed) state.Reset();

  GLuint texture = 0;
  if (changed && !state.InitializeCommon(device.Get(), desc.Width, desc.Height,
                                         frame.width, frame.height)) {
    state.Reset();
    return 0;
  }
  const bool ok =
      is_p010 ? state.ConvertP010(input, desc, crop_x, crop_y, frame, &texture)
              : state.ConvertNv12(input, frame, &texture);
  if (!ok) {
    state.Reset();
    return 0;
  }
  return texture;
}

}  // namespace crossdesk
