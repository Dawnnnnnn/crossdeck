#include "nvidia_video_decoder.h"

#include "dav1d/dav1d_av1_decoder.h"
#include "../../../../shared/sdr_color.h"

#include <array>
#include <atomic>
#include <cstring>
#include <mutex>
#include <new>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <d3dcommon.h>
#include <d3d10_1.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>
#endif

#include "log.h"
#include "minirtc_types.h"
#include "openh264_decoder.h"

// #define SAVE_DECODED_NV12_STREAM
// #define SAVE_RECEIVED_H264_STREAM

#include "bitstream_parser.h"

namespace minirtc {

#ifdef _WIN32
struct NvidiaAyuvD3D11Bridge;
#endif

struct NvidiaVideoDecoderState {
  ~NvidiaVideoDecoderState();

  CUcontext cuda_context = nullptr;
  std::unique_ptr<NvDecoder> decoder;
#ifdef _WIN32
  std::unique_ptr<NvidiaAyuvD3D11Bridge> ayuv_bridge;
#endif
};

#ifdef _WIN32
namespace {

using Microsoft::WRL::ComPtr;

using D3DCompileFn = HRESULT(WINAPI*)(LPCVOID pSrcData, SIZE_T SrcDataSize,
                                      LPCSTR pSourceName,
                                      const D3D_SHADER_MACRO* pDefines,
                                      ID3DInclude* pInclude, LPCSTR pEntrypoint,
                                      LPCSTR pTarget, UINT Flags1, UINT Flags2,
                                      ID3DBlob** ppCode,
                                      ID3DBlob** ppErrorMsgs);

D3DCompileFn LoadD3DCompile() {
  static D3DCompileFn fn = []() -> D3DCompileFn {
    HMODULE mod = LoadLibraryExW(L"d3dcompiler_47.dll", nullptr,
                                 LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!mod) return nullptr;
    return reinterpret_cast<D3DCompileFn>(GetProcAddress(mod, "D3DCompile"));
  }();
  return fn;
}

constexpr char kNvdecYuv444ToAyuvShader[] = R"hlsl(
struct VSOut {
  float4 pos : SV_Position;
};
VSOut VS(uint vid : SV_VertexID) {
  float2 p = float2((vid << 1) & 2, vid & 2);
  VSOut o;
  o.pos = float4(p * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
  return o;
}
Texture2D<float> tex_y : register(t0);
Texture2D<float> tex_u : register(t1);
Texture2D<float> tex_v : register(t2);
float4 PS(VSOut i) : SV_Target {
  int3 coord = int3(int(i.pos.x), int(i.pos.y), 0);
  // DXGI_FORMAT_AYUV viewed as R8G8B8A8_UNORM: R=V, G=U, B=Y, A=1.
  return float4(tex_v.Load(coord), tex_u.Load(coord), tex_y.Load(coord), 1.0);
}
)hlsl";

class NvidiaDecodedAyuvSlot {
 public:
  ULONG AddRef() { return refs_.fetch_add(1, std::memory_order_relaxed) + 1; }
  ULONG Release() {
    const ULONG next = refs_.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (next == 0) delete this;
    return next;
  }
  bool Available() const { return refs_.load(std::memory_order_acquire) == 1; }

  bool EnsureTexture(ID3D11Device* device, UINT width, UINT height,
                     bool need_rtv) {
    if (texture_ && width_ == width && height_ == height &&
        (!need_rtv || rtv_ != nullptr)) {
      return true;
    }
    texture_.Reset();
    keyed_mutex_.Reset();
    rtv_.Reset();
    staging_.Reset();
    shared_handle_ = nullptr;
    width_ = height_ = 0;

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_AYUV;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = need_rtv
                         ? (D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE)
                         : D3D11_BIND_SHADER_RESOURCE;
    desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;

    HRESULT hr = device->CreateTexture2D(&desc, nullptr, &texture_);
    if (FAILED(hr) && need_rtv) {
      return false;
    }
    if (FAILED(hr)) {
      desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED;
      hr = device->CreateTexture2D(&desc, nullptr, &texture_);
      if (FAILED(hr)) return false;
    }
    ComPtr<IDXGIResource> dxgi;
    if (FAILED(texture_.As(&dxgi)) ||
        FAILED(dxgi->GetSharedHandle(&shared_handle_)) || !shared_handle_) {
      texture_.Reset();
      return false;
    }
    texture_.As(&keyed_mutex_);
    if (need_rtv) {
      D3D11_RENDER_TARGET_VIEW_DESC rtv_desc{};
      rtv_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
      rtv_desc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
      if (FAILED(device->CreateRenderTargetView(texture_.Get(), &rtv_desc,
                                                &rtv_))) {
        texture_.Reset();
        keyed_mutex_.Reset();
        shared_handle_ = nullptr;
        return false;
      }
    }
    width_ = width;
    height_ = height;
    return true;
  }

  ID3D11Texture2D* Texture() const { return texture_.Get(); }
  ID3D11RenderTargetView* Rtv() const { return rtv_.Get(); }
  IDXGIKeyedMutex* KeyedMutex() const { return keyed_mutex_.Get(); }

  MiniRtcNativeVideoFrame* PrepareDescriptor(const VideoColorInfo& color) {
    color_ = color;
    color_.bit_depth = MiniRtcVideoBitDepth8;
    descriptor_ = {};
    descriptor_.struct_size = sizeof(descriptor_);
    descriptor_.type = MiniRtcNativeVideoFrameD3D11Ayuv444;
    descriptor_.width = width_;
    descriptor_.height = height_;
    descriptor_.payload.d3d11_ayuv444 = {texture_.Get(), shared_handle_, nullptr};
    descriptor_.owner = this;
    descriptor_.retain = [](void* p) {
      static_cast<NvidiaDecodedAyuvSlot*>(p)->AddRef();
    };
    descriptor_.release = [](void* p) {
      static_cast<NvidiaDecodedAyuvSlot*>(p)->Release();
    };
    descriptor_.copy_to_nv12 = &CopyToNv12;
    MiniRtcNativeVideoFrameSetColorSpace(&descriptor_, color_.ToAbi());
    return &descriptor_;
  }

 private:
  static int CopyToNv12(void* owner, uint8_t* dst, size_t dst_size) {
    auto* self = static_cast<NvidiaDecodedAyuvSlot*>(owner);
    if (!self || !self->texture_ || !dst ||
        dst_size < static_cast<size_t>(self->width_) * self->height_ * 3u / 2u) {
      return -1;
    }
    std::lock_guard<std::mutex> lock(self->readback_mutex_);
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    self->texture_->GetDevice(&device);
    device->GetImmediateContext(&context);
    D3D11_TEXTURE2D_DESC staged{};
    if (self->staging_) self->staging_->GetDesc(&staged);
    if (!self->staging_ || staged.Width != self->width_ ||
        staged.Height != self->height_) {
      self->staging_.Reset();
      D3D11_TEXTURE2D_DESC desc{};
      self->texture_->GetDesc(&desc);
      desc.MipLevels = 1;
      desc.ArraySize = 1;
      desc.Usage = D3D11_USAGE_STAGING;
      desc.BindFlags = 0;
      desc.MiscFlags = 0;
      desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
      if (FAILED(device->CreateTexture2D(&desc, nullptr, &self->staging_))) {
        return -1;
      }
    }
    bool locked = false;
    if (self->keyed_mutex_) {
      if (self->keyed_mutex_->AcquireSync(0, 100) != S_OK) return -1;
      locked = true;
    }
    context->CopyResource(self->staging_.Get(), self->texture_.Get());
    if (locked) self->keyed_mutex_->ReleaseSync(0);
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(context->Map(self->staging_.Get(), 0, D3D11_MAP_READ, 0,
                            &mapped))) {
      return -1;
    }
    const bool ok = ConvertAyuvToSdrBt601Nv12(
        static_cast<const uint8_t*>(mapped.pData), mapped.RowPitch,
        static_cast<int>(self->width_), static_cast<int>(self->height_),
        self->color_, dst);
    context->Unmap(self->staging_.Get(), 0);
    return ok ? 0 : -1;
  }

  std::atomic<ULONG> refs_{1};
  ComPtr<ID3D11Texture2D> texture_;
  ComPtr<IDXGIKeyedMutex> keyed_mutex_;
  ComPtr<ID3D11RenderTargetView> rtv_;
  ComPtr<ID3D11Texture2D> staging_;
  HANDLE shared_handle_ = nullptr;
  UINT width_ = 0;
  UINT height_ = 0;
  VideoColorInfo color_{};
  std::mutex readback_mutex_;
  MiniRtcNativeVideoFrame descriptor_{};
};

}  // namespace

struct NvidiaAyuvD3D11Bridge {
  ComPtr<ID3D11Device> device;
  ComPtr<ID3D11DeviceContext> context;
  ComPtr<ID3D11VertexShader> vs;
  ComPtr<ID3D11PixelShader> ps;
  std::array<ComPtr<ID3D11Texture2D>, 3> plane_tex;
  std::array<ComPtr<ID3D11ShaderResourceView>, 3> plane_srv;
  std::array<CUgraphicsResource, 3> cuda_planes{nullptr, nullptr, nullptr};
  UINT plane_width = 0;
  UINT plane_height = 0;
  CUcontext cuda_context = nullptr;
  bool gpu_interop_ready = false;
  bool gpu_interop_attempted = false;
  bool d3d11_failed = false;
  std::array<ComPtr<NvidiaDecodedAyuvSlot>, 4> slots;
  std::vector<uint8_t> host_planes;
  std::vector<uint8_t> ayuv_scratch;

  ~NvidiaAyuvD3D11Bridge() { ReleaseInteropPlanes(); }

  void ReleaseInteropPlanes() {
    if (cuda_context && cuCtxPushCurrent_ld && cuGraphicsUnregisterResource_ld) {
      if (cuCtxPushCurrent_ld(cuda_context) == CUDA_SUCCESS) {
        for (auto& res : cuda_planes) {
          if (res) {
            cuGraphicsUnregisterResource_ld(res);
            res = nullptr;
          }
        }
        CUcontext popped = nullptr;
        cuCtxPopCurrent_ld(&popped);
      }
    }
    for (auto& srv : plane_srv) srv.Reset();
    for (auto& tex : plane_tex) tex.Reset();
    plane_width = plane_height = 0;
  }

  bool EnsureDevice(CUcontext cu_ctx) {
    if (device) return true;
    if (d3d11_failed) return false;
    cuda_context = cu_ctx;
    ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
      d3d11_failed = true;
      return false;
    }
    ComPtr<IDXGIAdapter1> adapter;
    for (UINT i = 0;
         factory->EnumAdapters1(i, adapter.ReleaseAndGetAddressOf()) == S_OK;
         ++i) {
      DXGI_ADAPTER_DESC1 desc{};
      if (FAILED(adapter->GetDesc1(&desc)) || desc.VendorId != 0x10de ||
          (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) {
        continue;
      }
      if (SUCCEEDED(D3D11CreateDevice(
              adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
              D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION,
              &device, nullptr, &context))) {
        ComPtr<ID3D10Multithread> mt;
        if (SUCCEEDED(device.As(&mt))) mt->SetMultithreadProtected(TRUE);
        return true;
      }
    }
    d3d11_failed = true;
    return false;
  }

  bool EnsureGpuPipeline(UINT width, UINT height) {
    if (gpu_interop_attempted && !gpu_interop_ready) return false;
    if (!gpu_interop_attempted) {
      gpu_interop_attempted = true;
      if (LoadCudaD3D11Interop() != 0) return false;
      auto compile = LoadD3DCompile();
      if (!compile) return false;
      ComPtr<ID3DBlob> vs_blob, ps_blob;
      if (FAILED(compile(kNvdecYuv444ToAyuvShader,
                         sizeof(kNvdecYuv444ToAyuvShader) - 1, nullptr, nullptr,
                         nullptr, "VS", "vs_4_0", 0, 0, &vs_blob, nullptr)) ||
          FAILED(compile(kNvdecYuv444ToAyuvShader,
                         sizeof(kNvdecYuv444ToAyuvShader) - 1, nullptr, nullptr,
                         nullptr, "PS", "ps_4_0", 0, 0, &ps_blob, nullptr))) {
        return false;
      }
      if (FAILED(device->CreateVertexShader(vs_blob->GetBufferPointer(),
                                            vs_blob->GetBufferSize(), nullptr,
                                            &vs)) ||
          FAILED(device->CreatePixelShader(ps_blob->GetBufferPointer(),
                                           ps_blob->GetBufferSize(), nullptr,
                                           &ps))) {
        vs.Reset();
        ps.Reset();
        return false;
      }
      gpu_interop_ready = true;
    }

    if (plane_width == width && plane_height == height && cuda_planes[0]) {
      return true;
    }
    ReleaseInteropPlanes();
    D3D11_TEXTURE2D_DESC td{};
    td.Width = width;
    td.Height = height;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    for (size_t p = 0; p < 3; ++p) {
      if (FAILED(device->CreateTexture2D(&td, nullptr, &plane_tex[p])) ||
          FAILED(device->CreateShaderResourceView(plane_tex[p].Get(), nullptr,
                                                  &plane_srv[p]))) {
        ReleaseInteropPlanes();
        gpu_interop_ready = false;
        return false;
      }
    }
    if (cuCtxPushCurrent_ld(cuda_context) != CUDA_SUCCESS) {
      ReleaseInteropPlanes();
      gpu_interop_ready = false;
      return false;
    }
    bool ok = true;
    for (size_t p = 0; p < 3; ++p) {
      if (cuGraphicsD3D11RegisterResource_ld(
              &cuda_planes[p], plane_tex[p].Get(), 0u) != CUDA_SUCCESS) {
        ok = false;
        break;
      }
    }
    CUcontext popped = nullptr;
    cuCtxPopCurrent_ld(&popped);
    if (!ok) {
      ReleaseInteropPlanes();
      gpu_interop_ready = false;
      return false;
    }
    plane_width = width;
    plane_height = height;
    return true;
  }

  NvidiaDecodedAyuvSlot* AcquireSlot(UINT width, UINT height, bool need_rtv) {
    for (auto& slot : slots) {
      if (!slot) slot.Attach(new NvidiaDecodedAyuvSlot());
      if (!slot->Available()) continue;
      if (slot->EnsureTexture(device.Get(), width, height, need_rtv)) {
        return slot.Get();
      }
      return nullptr;
    }
    return nullptr;
  }

  NvidiaDecodedAyuvSlot* ConvertDeviceYuv444ToAyuvSlot(
      CUcontext cu_ctx, const uint8_t* device_ptr, uint32_t pitch, UINT width,
      UINT height, bool is_16bit) {
    if (!EnsureDevice(cu_ctx)) return nullptr;

    // Zero-copy GPU-to-GPU path for 8-bit YUV 4:4:4.
    if (!is_16bit && EnsureGpuPipeline(width, height)) {
      NvidiaDecodedAyuvSlot* slot = AcquireSlot(width, height, true);
      if (slot && cuCtxPushCurrent_ld(cu_ctx) == CUDA_SUCCESS) {
        bool copied = false;
        if (cuGraphicsMapResources_ld(3, cuda_planes.data(), nullptr) ==
            CUDA_SUCCESS) {
          copied = true;
          for (size_t p = 0; p < 3; ++p) {
            CUarray arr = nullptr;
            if (cuGraphicsSubResourceGetMappedArray_ld(&arr, cuda_planes[p], 0,
                                                       0) != CUDA_SUCCESS) {
              copied = false;
              break;
            }
            CUDA_MEMCPY2D cp{};
            cp.srcMemoryType = CU_MEMORYTYPE_DEVICE;
            cp.srcDevice = static_cast<CUdeviceptr>(reinterpret_cast<uintptr_t>(
                device_ptr + static_cast<size_t>(pitch) * height * p));
            cp.srcPitch = pitch;
            cp.dstMemoryType = CU_MEMORYTYPE_ARRAY;
            cp.dstArray = arr;
            cp.WidthInBytes = width;
            cp.Height = height;
            if (cuMemcpy2D_ld(&cp) != CUDA_SUCCESS) {
              copied = false;
              break;
            }
          }
          cuGraphicsUnmapResources_ld(3, cuda_planes.data(), nullptr);
        }
        CUcontext popped = nullptr;
        cuCtxPopCurrent_ld(&popped);

        if (copied) {
          bool locked = true;
          if (slot->KeyedMutex()) {
            locked = (slot->KeyedMutex()->AcquireSync(0, 100) == S_OK);
          }
          if (locked) {
            D3D11_VIEWPORT vp{0.0f, 0.0f, static_cast<float>(width),
                              static_cast<float>(height), 0.0f, 1.0f};
            ID3D11RenderTargetView* rtv = slot->Rtv();
            ID3D11ShaderResourceView* srvs[3] = {
                plane_srv[0].Get(), plane_srv[1].Get(), plane_srv[2].Get()};
            context->OMSetRenderTargets(1, &rtv, nullptr);
            context->RSSetViewports(1, &vp);
            context->IASetInputLayout(nullptr);
            context->IASetPrimitiveTopology(
                D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            context->VSSetShader(vs.Get(), nullptr, 0);
            context->PSSetShader(ps.Get(), nullptr, 0);
            context->PSSetShaderResources(0, 3, srvs);
            context->Draw(3, 0);
            ID3D11ShaderResourceView* null_srvs[3] = {nullptr, nullptr, nullptr};
            ID3D11RenderTargetView* null_rtv = nullptr;
            context->PSSetShaderResources(0, 3, null_srvs);
            context->OMSetRenderTargets(1, &null_rtv, nullptr);
            context->Flush();
            if (slot->KeyedMutex()) slot->KeyedMutex()->ReleaseSync(0);
            return slot;
          }
        }
      }
      gpu_interop_ready = false;
    }

    // Fallback: pack on host and upload into a shared DXGI_FORMAT_AYUV texture.
    NvidiaDecodedAyuvSlot* slot = AcquireSlot(width, height, false);
    if (!slot) return nullptr;
    const size_t bpp = is_16bit ? 2u : 1u;
    const size_t plane_row = static_cast<size_t>(width) * bpp;
    const size_t plane_bytes = plane_row * height;
    host_planes.resize(plane_bytes * 3u);
    if (cuCtxPushCurrent_ld(cu_ctx) != CUDA_SUCCESS) return nullptr;
    bool copied = true;
    for (size_t p = 0; p < 3; ++p) {
      CUDA_MEMCPY2D cp{};
      cp.srcMemoryType = CU_MEMORYTYPE_DEVICE;
      cp.srcDevice = static_cast<CUdeviceptr>(reinterpret_cast<uintptr_t>(
          device_ptr + static_cast<size_t>(pitch) * height * p));
      cp.srcPitch = pitch;
      cp.dstMemoryType = CU_MEMORYTYPE_HOST;
      cp.dstHost = host_planes.data() + plane_bytes * p;
      cp.dstPitch = plane_row;
      cp.WidthInBytes = plane_row;
      cp.Height = height;
      if (cuMemcpy2D_ld(&cp) != CUDA_SUCCESS) {
        copied = false;
        break;
      }
    }
    CUcontext popped = nullptr;
    cuCtxPopCurrent_ld(&popped);
    if (!copied) return nullptr;

    ayuv_scratch.resize(static_cast<size_t>(width) * height * 4u);
    const bool packed =
        is_16bit
            ? PackPlanarYuv444_16ToAyuv(
                  reinterpret_cast<const uint16_t*>(host_planes.data()),
                  plane_row,
                  reinterpret_cast<const uint16_t*>(host_planes.data() +
                                                    plane_bytes),
                  plane_row,
                  reinterpret_cast<const uint16_t*>(host_planes.data() +
                                                    plane_bytes * 2u),
                  plane_row, width, height, ayuv_scratch.data(),
                  static_cast<size_t>(width) * 4u)
            : PackPlanarYuv444ToAyuv(
                  host_planes.data(), plane_row,
                  host_planes.data() + plane_bytes, plane_row,
                  host_planes.data() + plane_bytes * 2u, plane_row, width,
                  height, ayuv_scratch.data(),
                  static_cast<size_t>(width) * 4u);
    if (!packed) return nullptr;

    bool locked = true;
    if (slot->KeyedMutex()) {
      locked = (slot->KeyedMutex()->AcquireSync(0, 100) == S_OK);
    }
    if (!locked) return nullptr;
    context->UpdateSubresource(slot->Texture(), 0, nullptr, ayuv_scratch.data(),
                               width * 4u, 0);
    context->Flush();
    if (slot->KeyedMutex()) slot->KeyedMutex()->ReleaseSync(0);
    return slot;
  }
};
#endif

NvidiaVideoDecoderState::~NvidiaVideoDecoderState() {
#ifdef _WIN32
  ayuv_bridge.reset();
#endif
  decoder.reset();
  if (cuda_context) {
    cuCtxDestroy_ld(cuda_context);
    cuda_context = nullptr;
  }
}

namespace {

class NvidiaNativeNv12Frame final {
 public:
  static NvidiaNativeNv12Frame* Create(
      std::shared_ptr<NvidiaVideoDecoderState> state, uint8_t* frame,
      uint32_t width, uint32_t height, uint32_t pitch, SdrColor color) {
    if (!state || !state->decoder || !frame || width == 0 || height == 0 ||
        pitch < width) {
      return nullptr;
    }
    return new (std::nothrow) NvidiaNativeNv12Frame(
        std::move(state), frame, width, height, pitch, color);
  }

  MiniRtcNativeVideoFrame* Descriptor() { return &descriptor_; }

  void AddRef() { references_.fetch_add(1, std::memory_order_relaxed); }

  void Release() {
    if (references_.fetch_sub(1, std::memory_order_acq_rel) == 1) {
      delete this;
    }
  }

 private:
  NvidiaNativeNv12Frame(std::shared_ptr<NvidiaVideoDecoderState> state,
                         uint8_t* frame, uint32_t width, uint32_t height,
                         uint32_t pitch, SdrColor color)
      : state_(std::move(state)), frame_(frame), color_(color) {
    descriptor_.struct_size = sizeof(descriptor_);
    descriptor_.type = MiniRtcNativeVideoFrameCudaNv12;
    descriptor_.width = width;
    descriptor_.height = height;
    descriptor_.payload.cuda_nv12 = {
        reinterpret_cast<uint64_t>(frame_),
        reinterpret_cast<uint64_t>(frame_) +
            static_cast<uint64_t>(pitch) * height,
        pitch, pitch, state_->cuda_context,
        color_.full_range ? 1U : 0U,
        color_.bt709 ? 1U : 0U};
    descriptor_.owner = this;
    descriptor_.retain = &RetainOwner;
    descriptor_.release = &ReleaseOwner;
    descriptor_.copy_to_nv12 = &CopyToNv12;
    descriptor_.color_matrix =
        color_.bt709 ? MiniRtcColorMatrixBt709 : MiniRtcColorMatrixBt601;
    descriptor_.color_range =
        color_.full_range ? MiniRtcColorRangeFull : MiniRtcColorRangeLimited;
  }

  ~NvidiaNativeNv12Frame() {
    if (state_ && state_->decoder && frame_) {
      state_->decoder->UnlockFrame(&frame_);
    }
  }

  static void RetainOwner(void* owner) {
    static_cast<NvidiaNativeNv12Frame*>(owner)->AddRef();
  }

  static void ReleaseOwner(void* owner) {
    static_cast<NvidiaNativeNv12Frame*>(owner)->Release();
  }

  static int CopyToNv12(void* owner, uint8_t* destination,
                        size_t destination_size) {
    auto* native = static_cast<NvidiaNativeNv12Frame*>(owner);
    if (!native || !destination ||
        destination_size < static_cast<size_t>(native->descriptor_.width) *
                               native->descriptor_.height * 3U / 2U ||
        !native->state_ ||
        !native->state_->cuda_context || !native->frame_) {
      return -1;
    }

    if (cuCtxPushCurrent_ld(native->state_->cuda_context) != CUDA_SUCCESS) {
      return -1;
    }

    CUDA_MEMCPY2D copy{};
    copy.srcMemoryType = CU_MEMORYTYPE_DEVICE;
    copy.srcDevice =
        static_cast<CUdeviceptr>(
            native->descriptor_.payload.cuda_nv12.y_device_pointer);
    copy.srcPitch = native->descriptor_.payload.cuda_nv12.y_stride;
    copy.dstMemoryType = CU_MEMORYTYPE_HOST;
    copy.dstHost = destination;
    copy.dstPitch = native->descriptor_.width;
    copy.WidthInBytes = native->descriptor_.width;
    copy.Height = native->descriptor_.height;
    CUresult result = cuMemcpy2D_ld(&copy);
    if (result == CUDA_SUCCESS) {
      copy.srcDevice =
          static_cast<CUdeviceptr>(
              native->descriptor_.payload.cuda_nv12.uv_device_pointer);
      copy.srcPitch = native->descriptor_.payload.cuda_nv12.uv_stride;
      copy.dstHost = destination +
                     static_cast<size_t>(native->descriptor_.width) *
                         native->descriptor_.height;
      copy.Height = native->descriptor_.height / 2U;
      result = cuMemcpy2D_ld(&copy);
    }
    CUcontext popped_context = nullptr;
    const CUresult pop_result = cuCtxPopCurrent_ld(&popped_context);
    if (result != CUDA_SUCCESS || pop_result != CUDA_SUCCESS) {
      return -1;
    }
    // Keep CPU readback/fallback consistent with the API's standard BT.601
    // limited-range NV12 contract (matching d3d11_decoded_nv12::copy_to_nv12).
    native->color_.Normalize(destination,
                             static_cast<int>(native->descriptor_.width),
                             static_cast<int>(native->descriptor_.height));
    return 0;
  }

  std::atomic<uint32_t> references_{1};
  std::shared_ptr<NvidiaVideoDecoderState> state_;
  uint8_t* frame_ = nullptr;
  SdrColor color_{};
  MiniRtcNativeVideoFrame descriptor_{};
};

class NvidiaNativeP010Frame final {
 public:
  static NvidiaNativeP010Frame* Create(
      std::shared_ptr<NvidiaVideoDecoderState> state, uint8_t* frame,
      uint32_t width, uint32_t height, uint32_t pitch,
      const VideoColorInfo& color) {
    if (!state || !state->decoder || !frame || width == 0 || height == 0 ||
        pitch < width * 2u) {
      return nullptr;
    }
    return new (std::nothrow) NvidiaNativeP010Frame(
        std::move(state), frame, width, height, pitch, color);
  }

  MiniRtcNativeVideoFrame* Descriptor() { return &descriptor_; }

  void AddRef() { references_.fetch_add(1, std::memory_order_relaxed); }

  void Release() {
    if (references_.fetch_sub(1, std::memory_order_acq_rel) == 1) {
      delete this;
    }
  }

 private:
  NvidiaNativeP010Frame(std::shared_ptr<NvidiaVideoDecoderState> state,
                        uint8_t* frame, uint32_t width, uint32_t height,
                        uint32_t pitch, const VideoColorInfo& color)
      : state_(std::move(state)), frame_(frame), color_(color) {
    color_.bit_depth = MiniRtcVideoBitDepth10;
    descriptor_.struct_size = sizeof(descriptor_);
    descriptor_.type = MiniRtcNativeVideoFrameCudaP010;
    descriptor_.width = width;
    descriptor_.height = height;
    descriptor_.payload.cuda_p010 = {
        reinterpret_cast<uint64_t>(frame_),
        reinterpret_cast<uint64_t>(frame_) +
            static_cast<uint64_t>(pitch) * height,
        pitch, pitch, state_->cuda_context,
        color_.IsFullRange() ? 1U : 0U,
        color_.matrix, color_.transfer};
    descriptor_.owner = this;
    descriptor_.retain = &RetainOwner;
    descriptor_.release = &ReleaseOwner;
    descriptor_.copy_to_nv12 = &CopyToNv12;
    MiniRtcNativeVideoFrameSetColorSpace(&descriptor_, color_.ToAbi());
  }

  ~NvidiaNativeP010Frame() {
    if (state_ && state_->decoder && frame_) {
      state_->decoder->UnlockFrame(&frame_);
    }
  }

  static void RetainOwner(void* owner) {
    static_cast<NvidiaNativeP010Frame*>(owner)->AddRef();
  }

  static void ReleaseOwner(void* owner) {
    static_cast<NvidiaNativeP010Frame*>(owner)->Release();
  }

  static int CopyToNv12(void* owner, uint8_t* destination,
                        size_t destination_size) {
    auto* native = static_cast<NvidiaNativeP010Frame*>(owner);
    if (!native || !destination ||
        destination_size < static_cast<size_t>(native->descriptor_.width) *
                               native->descriptor_.height * 3U / 2U ||
        !native->state_ || !native->state_->cuda_context || !native->frame_) {
      return -1;
    }

    const uint32_t w = native->descriptor_.width;
    const uint32_t h = native->descriptor_.height;
    const size_t y_samples = static_cast<size_t>(w) * h;
    const size_t uv_samples = static_cast<size_t>(w) * (h / 2U);
    std::vector<uint16_t> host_p010(y_samples + uv_samples);

    if (cuCtxPushCurrent_ld(native->state_->cuda_context) != CUDA_SUCCESS) {
      return -1;
    }

    CUDA_MEMCPY2D copy{};
    copy.srcMemoryType = CU_MEMORYTYPE_DEVICE;
    copy.srcDevice = static_cast<CUdeviceptr>(
        native->descriptor_.payload.cuda_p010.y_device_pointer);
    copy.srcPitch = native->descriptor_.payload.cuda_p010.y_stride;
    copy.dstMemoryType = CU_MEMORYTYPE_HOST;
    copy.dstHost = host_p010.data();
    copy.dstPitch = static_cast<size_t>(w) * 2U;
    copy.WidthInBytes = static_cast<size_t>(w) * 2U;
    copy.Height = h;
    CUresult result = cuMemcpy2D_ld(&copy);
    if (result == CUDA_SUCCESS) {
      copy.srcDevice = static_cast<CUdeviceptr>(
          native->descriptor_.payload.cuda_p010.uv_device_pointer);
      copy.srcPitch = native->descriptor_.payload.cuda_p010.uv_stride;
      copy.dstHost = host_p010.data() + y_samples;
      copy.Height = h / 2U;
      result = cuMemcpy2D_ld(&copy);
    }
    CUcontext popped_context = nullptr;
    const CUresult pop_result = cuCtxPopCurrent_ld(&popped_context);
    if (result != CUDA_SUCCESS || pop_result != CUDA_SUCCESS) {
      return -1;
    }
    return ConvertP010ToSdrBt601Nv12(
               host_p010.data(), static_cast<size_t>(w) * 2U,
               host_p010.data() + y_samples, static_cast<size_t>(w) * 2U,
               static_cast<int>(w), static_cast<int>(h), native->color_,
               destination)
               ? 0
               : -1;
  }

  std::atomic<uint32_t> references_{1};
  std::shared_ptr<NvidiaVideoDecoderState> state_;
  uint8_t* frame_ = nullptr;
  VideoColorInfo color_{};
  MiniRtcNativeVideoFrame descriptor_{};
};

}  // namespace

NvidiaVideoDecoder::NvidiaVideoDecoder(std::shared_ptr<SystemClock> clock,
                                       bool native_video_output, VideoCodecType codec)
    : clock_(std::move(clock)), codec_(codec),
      native_video_output_(native_video_output) {}
NvidiaVideoDecoder::~NvidiaVideoDecoder() {
#ifdef SAVE_DECODED_NV12_STREAM
  if (file_nv12_) {
    fflush(file_nv12_);
    fclose(file_nv12_);
    file_nv12_ = nullptr;
  }
#endif

#ifdef SAVE_RECEIVED_H264_STREAM
  if (file_h264_) {
    fflush(file_h264_);
    fclose(file_h264_);
    file_h264_ = nullptr;
  }
#endif

  state_.reset();

  if (decoded_frame_) {
    delete decoded_frame_;
  }
}

int NvidiaVideoDecoder::Init() {
  if (LoadNvDecodeApi() != 0 || !CudaInitializer::Init()) return -1;
  int nGpu = 0;
  int iGpu = 0;

  if (cuDeviceGetCount_ld(&nGpu) != CUDA_SUCCESS || nGpu < 1) {
    return -1;
  }

  if (cuDeviceGet_ld(&cuda_device_, iGpu) != CUDA_SUCCESS) return -1;

  state_ = std::make_shared<NvidiaVideoDecoderState>();
  if (cuCtxCreate_ld(&state_->cuda_context, 0, cuda_device_) != CUDA_SUCCESS ||
      !state_->cuda_context) {
    state_.reset();
    return -1;
  }

  state_->decoder = std::make_unique<NvDecoder>(
      state_->cuda_context, native_video_output_,
      CudaDecoderCodec(codec_), true,
      false, nullptr, nullptr, 4096, 4096, 1000, false);

  if (!decoded_frame_ && !native_video_output_) {
    decoded_frame_ = new DecodedFrame(frame_width_ * frame_height_ * 3 / 2,
                                      frame_width_, frame_height_);
  }
  if (native_video_output_) {
    LOG_INFO("NVIDIA native CUDA NV12 output enabled");
  }

#ifdef SAVE_DECODED_NV12_STREAM
  nv12_file_name_ = "decoded_nv12_stream_" +
                    std::to_string(reinterpret_cast<uintptr_t>(this)) + ".yuv";
  file_nv12_ = fopen(nv12_file_name_.c_str(), "w+b");
  if (!file_nv12_) {
    LOG_WARN("Fail to open {}", nv12_file_name_.c_str());
  }
#endif

#ifdef SAVE_RECEIVED_H264_STREAM
  h264_file_name_ = "received_h264_stream_" +
                    std::to_string(reinterpret_cast<uintptr_t>(this)) + ".h264";
  file_h264_ = fopen(h264_file_name_.c_str(), "w+b");
  if (!file_h264_) {
    LOG_WARN("Fail to open {}", h264_file_name_.c_str());
  }
#endif

  return 0;
}

int NvidiaVideoDecoder::Decode(
    std::unique_ptr<ReceivedFrame> received_frame,
    std::function<void(const DecodedFrame*)> on_receive_decoded_frame) {
  if (software_decoder_) {
    return software_decoder_->Decode(std::move(received_frame),
                                     std::move(on_receive_decoded_frame));
  }
  if (!state_ || !state_->decoder) {
    return -1;
  }

  const uint8_t* data = received_frame->Buffer();
  size_t size = received_frame->Size();

#ifdef SAVE_RECEIVED_H264_STREAM
  fwrite((unsigned char*)data, 1, size, file_h264_);
#endif

  int num_frame_returned = 0;
  try {
    const NvDecoder::FrameTiming timing{received_frame->CapturedTimestamp(),
                                        received_frame->ReceivedTimestamp()};
    // MiniRTC delivers complete access units. Parse this picture now so its
    // decode surface keeps these timestamps until the display callback.
    num_frame_returned = state_->decoder->Decode(
        data, (int)size, CUVID_PKT_ENDOFPICTURE, 0, &timing);
  } catch (const NVDECException& error) {
    LOG_WARN("NVDEC runtime failure, code={}: {}",
             static_cast<int>(error.getErrorCode()), error.what());
    if (codec_ == VideoCodecType::H265) return -1;
    std::unique_ptr<MediaCodec> software;
    if (codec_ == VideoCodecType::AV1)
      software = std::make_unique<Dav1dAv1Decoder>(clock_, native_video_output_);
    else
      software = std::make_unique<OpenH264Decoder>(clock_, native_video_output_);
    if (software->Init() != 0) {
      LOG_ERROR("{} initialization failed", software->GetDecoderName());
      return -1;
    }
    software_decoder_ = std::move(software);
    using_software_decoder_.store(true, std::memory_order_release);
    // Native frames already delivered to the renderer retain their own state.
    state_.reset();
    LOG_WARN("Using {} after NVDEC runtime failure; requesting a key frame",
             software_decoder_->GetDecoderName());
    // The transport requests a key frame on a negative Decode result. The
    // failed input may be a P frame: do not feed it into the fresh decoder.
    return -1;
  }
  for (int i = 0; i < num_frame_returned; ++i) {
    cudaVideoSurfaceFormat format = state_->decoder->GetOutputFormat();
    const bool is_nv12 = (format == cudaVideoSurfaceFormat_NV12);
    const bool is_p016 = (format == cudaVideoSurfaceFormat_P016);
    const bool is_yuv444 = (format == cudaVideoSurfaceFormat_YUV444 ||
                            format == cudaVideoSurfaceFormat_YUV444_16Bit);
    const bool is_yuv444_16 = (format == cudaVideoSurfaceFormat_YUV444_16Bit);
    if (!is_nv12 && !is_p016 && !is_yuv444) {
      if (codec_ != VideoCodecType::H264) {
        LOG_ERROR("NVDEC stream uses unsupported surface format {}",
                  static_cast<int>(format));
        return -1;
      }
      continue;
    }
    active_10bit_.store(is_p016, std::memory_order_release);
    active_444_.store(is_yuv444, std::memory_order_release);
    NvDecoder::FrameTiming timing;
    uint8_t* decoded_frame_buffer =
        native_video_output_ ? state_->decoder->GetLockedFrame(nullptr, &timing)
                             : state_->decoder->GetFrame(nullptr, &timing);
    frame_width_ = state_->decoder->GetWidth();
    frame_height_ = state_->decoder->GetHeight();
    const auto& fmt_info = state_->decoder->GetVideoFormatInfo();
    const auto& signal = fmt_info.video_signal_description;
    const VideoColorInfo video_color = VideoColorInfo::FromH273(
        signal.video_full_range_flag != 0, signal.color_primaries,
        signal.transfer_characteristics, signal.matrix_coefficients,
        is_p016 || is_yuv444_16);
    if (decoded_frame_buffer) {
      if (on_receive_decoded_frame) {
        if (native_video_output_) {
          const size_t size =
              static_cast<size_t>(frame_width_) * frame_height_ * 3U / 2U;
          DecodedFrame native_decoded_frame{};
          if (is_yuv444) {
#ifdef _WIN32
            if (!state_->ayuv_bridge) {
              state_->ayuv_bridge = std::make_unique<NvidiaAyuvD3D11Bridge>();
            }
            NvidiaDecodedAyuvSlot* ayuv_slot =
                state_->ayuv_bridge->ConvertDeviceYuv444ToAyuvSlot(
                    state_->cuda_context, decoded_frame_buffer,
                    static_cast<uint32_t>(
                        state_->decoder->GetDeviceFramePitch()),
                    frame_width_, frame_height_, is_yuv444_16);
            if (ayuv_slot) {
              state_->decoder->UnlockFrame(&decoded_frame_buffer);
              ayuv_slot->AddRef();
              const auto release_slot = [](NvidiaDecodedAyuvSlot* s) {
                s->Release();
              };
              std::unique_ptr<NvidiaDecodedAyuvSlot, decltype(release_slot)>
                  slot_owner(ayuv_slot, release_slot);
              native_decoded_frame.SetNativeFrame(
                  ayuv_slot->PrepareDescriptor(video_color));
              native_decoded_frame.SetSize(size);
              native_decoded_frame.SetWidth(frame_width_);
              native_decoded_frame.SetHeight(frame_height_);
              native_decoded_frame.SetDecodedWidth(frame_width_);
              native_decoded_frame.SetDecodedHeight(frame_height_);
              native_decoded_frame.SetReceivedTimestamp(timing.received_us);
              native_decoded_frame.SetCapturedTimestamp(timing.captured_us);
              native_decoded_frame.SetDecodedTimestamp(clock_->CurrentTime());
              on_receive_decoded_frame(&native_decoded_frame);
              continue;
            }
#endif
            // Graceful fallback: read back planar YUV 4:4:4 and downsample to
            // standard BT.601 limited NV12 so the stream never goes black.
            const uint32_t pitch =
                static_cast<uint32_t>(state_->decoder->GetDeviceFramePitch());
            const size_t bpp = is_yuv444_16 ? 2u : 1u;
            const size_t row_bytes = static_cast<size_t>(frame_width_) * bpp;
            const size_t plane_bytes = row_bytes * frame_height_;
            std::vector<uint8_t> host_yuv444(plane_bytes * 3u);
            bool copied = false;
            if (cuCtxPushCurrent_ld(state_->cuda_context) == CUDA_SUCCESS) {
              copied = true;
              for (size_t p = 0; p < 3; ++p) {
                CUDA_MEMCPY2D cp{};
                cp.srcMemoryType = CU_MEMORYTYPE_DEVICE;
                cp.srcDevice = static_cast<CUdeviceptr>(
                    reinterpret_cast<uintptr_t>(
                        decoded_frame_buffer +
                        static_cast<size_t>(pitch) * frame_height_ * p));
                cp.srcPitch = pitch;
                cp.dstMemoryType = CU_MEMORYTYPE_HOST;
                cp.dstHost = host_yuv444.data() + plane_bytes * p;
                cp.dstPitch = row_bytes;
                cp.WidthInBytes = row_bytes;
                cp.Height = frame_height_;
                if (cuMemcpy2D_ld(&cp) != CUDA_SUCCESS) {
                  copied = false;
                  break;
                }
              }
              CUcontext popped = nullptr;
              cuCtxPopCurrent_ld(&popped);
            }
            state_->decoder->UnlockFrame(&decoded_frame_buffer);
            if (!copied) {
              LOG_WARN("NVDEC YUV444 fallback host readback failed");
              return -1;
            }
            std::vector<uint8_t> nv12_buf(size);
            bool converted = false;
            if (is_yuv444_16) {
              std::vector<uint8_t> ayuv_tmp(
                  static_cast<size_t>(frame_width_) * frame_height_ * 4u);
              converted =
                  PackPlanarYuv444_16ToAyuv(
                      reinterpret_cast<const uint16_t*>(host_yuv444.data()),
                      row_bytes,
                      reinterpret_cast<const uint16_t*>(host_yuv444.data() +
                                                        plane_bytes),
                      row_bytes,
                      reinterpret_cast<const uint16_t*>(host_yuv444.data() +
                                                        plane_bytes * 2u),
                      row_bytes, frame_width_, frame_height_, ayuv_tmp.data(),
                      static_cast<size_t>(frame_width_) * 4u) &&
                  ConvertAyuvToSdrBt601Nv12(
                      ayuv_tmp.data(), static_cast<size_t>(frame_width_) * 4u,
                      static_cast<int>(frame_width_),
                      static_cast<int>(frame_height_), video_color,
                      nv12_buf.data());
            } else {
              converted = ConvertPlanarYuv444ToSdrBt601Nv12(
                  host_yuv444.data(), row_bytes,
                  host_yuv444.data() + plane_bytes, row_bytes,
                  host_yuv444.data() + plane_bytes * 2u, row_bytes,
                  static_cast<int>(frame_width_),
                  static_cast<int>(frame_height_), video_color,
                  nv12_buf.data());
            }
            if (!converted) return -1;
            DecodedFrame fallback_frame(nv12_buf.data(), nv12_buf.size(),
                                        frame_width_, frame_height_);
            fallback_frame.SetDecodedWidth(frame_width_);
            fallback_frame.SetDecodedHeight(frame_height_);
            fallback_frame.SetReceivedTimestamp(timing.received_us);
            fallback_frame.SetCapturedTimestamp(timing.captured_us);
            fallback_frame.SetDecodedTimestamp(clock_->CurrentTime());
            on_receive_decoded_frame(&fallback_frame);
            continue;
          }
          if (is_p016) {
            auto* native_frame = NvidiaNativeP010Frame::Create(
                state_, decoded_frame_buffer, frame_width_, frame_height_,
                state_->decoder->GetDeviceFramePitch(), video_color);
            if (!native_frame) {
              state_->decoder->UnlockFrame(&decoded_frame_buffer);
              LOG_ERROR("Failed to wrap native NVIDIA P010 frame");
              return -1;
            }
            const auto release = [](NvidiaNativeP010Frame* frame) {
              frame->Release();
            };
            std::unique_ptr<NvidiaNativeP010Frame, decltype(release)> owner(
                native_frame, release);
            native_decoded_frame.SetNativeFrame(native_frame->Descriptor());
            native_decoded_frame.SetSize(size);
            native_decoded_frame.SetWidth(frame_width_);
            native_decoded_frame.SetHeight(frame_height_);
            native_decoded_frame.SetDecodedWidth(frame_width_);
            native_decoded_frame.SetDecodedHeight(frame_height_);
            native_decoded_frame.SetReceivedTimestamp(timing.received_us);
            native_decoded_frame.SetCapturedTimestamp(timing.captured_us);
            native_decoded_frame.SetDecodedTimestamp(clock_->CurrentTime());
            on_receive_decoded_frame(&native_decoded_frame);
            continue;
          }

          const SdrColor sdr_color = video_color.ToSdrColor();
          auto* native_frame = NvidiaNativeNv12Frame::Create(
              state_, decoded_frame_buffer, frame_width_, frame_height_,
              state_->decoder->GetDeviceFramePitch(), sdr_color);
          if (!native_frame) {
            state_->decoder->UnlockFrame(&decoded_frame_buffer);
            LOG_ERROR("Failed to wrap native NVIDIA NV12 frame");
            return -1;
          }

          const auto release = [](NvidiaNativeNv12Frame* frame) { frame->Release(); };
          std::unique_ptr<NvidiaNativeNv12Frame, decltype(release)> owner(native_frame, release);
          native_decoded_frame.SetNativeFrame(native_frame->Descriptor());
          native_decoded_frame.SetSize(size);
          native_decoded_frame.SetWidth(frame_width_);
          native_decoded_frame.SetHeight(frame_height_);
          native_decoded_frame.SetDecodedWidth(frame_width_);
          native_decoded_frame.SetDecodedHeight(frame_height_);
          native_decoded_frame.SetReceivedTimestamp(timing.received_us);
          native_decoded_frame.SetCapturedTimestamp(timing.captured_us);
          native_decoded_frame.SetDecodedTimestamp(clock_->CurrentTime());
          on_receive_decoded_frame(&native_decoded_frame);
          continue;
        }

        const size_t nv12_size =
            static_cast<size_t>(frame_width_) * frame_height_ * 3U / 2U;
        if (is_yuv444) {
          if (!decoded_frame_ || decoded_frame_->Size() != nv12_size) {
            delete decoded_frame_;
            decoded_frame_ =
                new DecodedFrame(nv12_size, frame_width_, frame_height_);
          }
          const size_t bpp = is_yuv444_16 ? 2u : 1u;
          const size_t row_bytes = static_cast<size_t>(frame_width_) * bpp;
          const size_t plane_bytes = row_bytes * frame_height_;
          bool converted = false;
          if (is_yuv444_16) {
            std::vector<uint8_t> ayuv_tmp(
                static_cast<size_t>(frame_width_) * frame_height_ * 4u);
            converted =
                PackPlanarYuv444_16ToAyuv(
                    reinterpret_cast<const uint16_t*>(decoded_frame_buffer),
                    row_bytes,
                    reinterpret_cast<const uint16_t*>(decoded_frame_buffer +
                                                      plane_bytes),
                    row_bytes,
                    reinterpret_cast<const uint16_t*>(decoded_frame_buffer +
                                                      plane_bytes * 2u),
                    row_bytes, frame_width_, frame_height_, ayuv_tmp.data(),
                    static_cast<size_t>(frame_width_) * 4u) &&
                ConvertAyuvToSdrBt601Nv12(
                    ayuv_tmp.data(), static_cast<size_t>(frame_width_) * 4u,
                    static_cast<int>(frame_width_),
                    static_cast<int>(frame_height_), video_color,
                    decoded_frame_->MutableBuffer());
          } else {
            converted = ConvertPlanarYuv444ToSdrBt601Nv12(
                decoded_frame_buffer, row_bytes,
                decoded_frame_buffer + plane_bytes, row_bytes,
                decoded_frame_buffer + plane_bytes * 2u, row_bytes,
                static_cast<int>(frame_width_), static_cast<int>(frame_height_),
                video_color, decoded_frame_->MutableBuffer());
          }
          if (!converted) return -1;
        } else if (is_p016) {
          if (!decoded_frame_ || decoded_frame_->Size() != nv12_size) {
            delete decoded_frame_;
            decoded_frame_ = new DecodedFrame(nv12_size, frame_width_, frame_height_);
          }
          const size_t row_bytes = static_cast<size_t>(frame_width_) * 2U;
          const auto* y_src = reinterpret_cast<const uint16_t*>(decoded_frame_buffer);
          const auto* uv_src = reinterpret_cast<const uint16_t*>(
              decoded_frame_buffer + row_bytes * frame_height_);
          if (!ConvertP010ToSdrBt601Nv12(
                  y_src, row_bytes, uv_src, row_bytes,
                  static_cast<int>(frame_width_),
                  static_cast<int>(frame_height_), video_color,
                  decoded_frame_->MutableBuffer())) {
            return -1;
          }
        } else {
          const SdrColor sdr_color = video_color.ToSdrColor();
          decoded_frame_->UpdateBuffer(decoded_frame_buffer, nv12_size);
          sdr_color.Normalize(decoded_frame_->MutableBuffer(), frame_width_,
                              frame_height_);
        }
        decoded_frame_->SetWidth(frame_width_);
        decoded_frame_->SetHeight(frame_height_);
        decoded_frame_->SetDecodedWidth(frame_width_);
        decoded_frame_->SetDecodedHeight(frame_height_);
        decoded_frame_->SetReceivedTimestamp(timing.received_us);
        decoded_frame_->SetCapturedTimestamp(timing.captured_us);
        decoded_frame_->SetDecodedTimestamp(clock_->CurrentTime());
#ifdef SAVE_DECODED_NV12_STREAM
        fwrite((unsigned char*)decoded_frame_->Buffer(), 1,
               decoded_frame_->Size(), file_nv12_);
#endif
        on_receive_decoded_frame(decoded_frame_);
      } else if (native_video_output_) {
        state_->decoder->UnlockFrame(&decoded_frame_buffer);
      }
    }
  }

  return 0;
}
}  // namespace minirtc
