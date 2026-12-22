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
// subpixels into cyan/orange color fringes. Write limited-range BT.601
// directly to NV12 with full-resolution Y and 2x2 centered averaged UV.
constexpr char kBgraToNv12[] = R"hlsl(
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
  if (!width || !height || ((width | height) & 1) ||
      width > slot.frame_.width || height > slot.frame_.height || !slot.scaler_)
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
    size = {width, height, std::make_unique<DxgiNv12Frames>(
                               device.Get(), nullptr, slot.readback_failures_)};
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
                         UINT height, ID3D11Device* consumer_device) {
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
  frame_.struct_size = sizeof(frame_);
  frame_.type = MiniRtcNativeVideoFrameD3D11Nv12;
  frame_.width = width;
  frame_.height = height;
  frame_.payload.d3d11_nv12 = {texture_.Get(), handle};
  frame_.owner = this;
  frame_.retain = [](void* p) { static_cast<DxgiNv12Frame*>(p)->AddRef(); };
  frame_.release = [](void* p) { static_cast<DxgiNv12Frame*>(p)->Release(); };
  frame_.copy_to_nv12 = &Readback;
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
      LOG_WARN("DXGI: repeated native NV12 readback failure, size={}x{}, hr=0x{:08X}",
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
  const auto* y = static_cast<const uint8_t*>(map.pData);
  const int result = libyuv::NV12Copy(
      y, map.RowPitch, y + size_t(map.RowPitch) * h, map.RowPitch, destination,
      w, destination + pixels, w, w, h);
  context->Unmap(slot.staging_.Get(), 0);
  if (result != 0) return failed(E_FAIL);
  slot.readback_failures_->store(0, std::memory_order_relaxed);
  return 0;
}

bool DxgiNv12Frames::InitBgraShaders() {
  vertex_shader_.Reset();
  y_shader_.Reset();
  uv_shader_.Reset();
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
  ComPtr<ID3D11PixelShader> y_shader, uv_shader;
  if (!create_pixel_shader("Luma", y_shader) ||
      !create_pixel_shader("Chroma", uv_shader))
    return false;
  vertex_shader_ = std::move(vertex_shader);
  y_shader_ = std::move(y_shader);
  uv_shader_ = std::move(uv_shader);
  return true;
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

bool DxgiNv12Frames::Init(const D3D11_TEXTURE2D_DESC& desc, UINT width,
                          UINT height) {
  device_->GetImmediateContext(&context_);
  ComPtr<ID3D10Multithread> multithread;
  if (FAILED(context_.As(&multithread))) return false;
  // Software/scaled consumers can materialize a retained frame on another
  // thread.
  multithread->SetMultithreadProtected(TRUE);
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
  yuv.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
  yuv.YCbCr_Matrix = 0;  // BT.601, matching libyuv::ARGBToNV12.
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
    ID3D11Device* consumer) {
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
    return std::make_unique<DxgiNv12Frames>(device, consumer);
  }
#if USE_CUDA
  if (vendor_id == 0x10DE) return std::make_unique<DxgiNv12Frames>(device, consumer);
#endif
  return nullptr;
}

bool DxgiNv12Frames::HasAvailableOutput() const {
  if (disabled_ || HasPersistentReadbackFailure()) return false;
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
          LOG_INFO("DXGI: direct zero-copy shader BGRA->NV12 enabled ({}x{})",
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

ComPtr<DxgiNv12Frame> DxgiNv12Frames::Convert(ID3D11Texture2D* desktop) {
  D3D11_TEXTURE2D_DESC desc{};
  desktop->GetDesc(&desc);
  if (desc.Format != DXGI_FORMAT_B8G8R8A8_UNORM ||
      ((desc.Width | desc.Height) & 1))
    return {};
  return Convert(desktop, desc, desc.Width, desc.Height);
}

ComPtr<DxgiNv12Frame> DxgiNv12Frames::Convert(ID3D11Texture2D* texture,
                                              const D3D11_TEXTURE2D_DESC& desc,
                                              UINT width, UINT height) {
  if (disabled_) return {};
  if (context_ &&
      (source_width_ != desc.Width || source_height_ != desc.Height))
    *this = DxgiNv12Frames(device_.Get(), consumer_device_.Get(), readback_failures_);
  if (!context_ && !Init(desc, width, height)) {
    disabled_ = true;
    LOG_WARN(
        "DXGI: BGRA to NV12 video processing unavailable; using CPU "
        "conversion");
    return {};
  }
  for (auto& slot : slots_) {
    if (!slot) {
      slot.Attach(new DxgiNv12Frame);
      if (!slot->Init(device_.Get(), video_.Get(), enumerator_.Get(), width,
                      height, consumer_device_.Get())) {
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

}  // namespace crossdesk
