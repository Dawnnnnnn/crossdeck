#include "d3d11_opengl_video.h"

#include <d3d11.h>
#include <wrl/client.h>
#include <GL/gl.h>
#include <GL/glext.h>
#include <GL/wglext.h>

#include <array>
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

  bool Initialize(ID3D11Device* source_device, UINT sw, UINT sh, UINT w,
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
    // Open fails cleanly when WGL and the decoder use incompatible adapters.
    interop = open(device.Get());
    if (!interop) return false;
    device->GetImmediateContext(&immediate);
    if (FAILED(device.As(&video)) || FAILED(immediate.As(&context)))
      return false;

    const auto create_enumerator = [&](D3D11_VIDEO_USAGE usage) -> bool {
      enumerator.Reset();
      D3D11_VIDEO_PROCESSOR_CONTENT_DESC content{};
      content.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
      content.InputWidth = source_width = sw;
      content.InputHeight = source_height = sh;
      content.OutputWidth = width = w;
      content.OutputHeight = height = h;
      content.InputFrameRate = content.OutputFrameRate = {60, 1};
      content.Usage = usage;
      return SUCCEEDED(video->CreateVideoProcessorEnumerator(&content,
                                                             &enumerator));
    };
    if ((!create_enumerator(D3D11_VIDEO_USAGE_OPTIMAL_SPEED) &&
         !create_enumerator(D3D11_VIDEO_USAGE_PLAYBACK_NORMAL)) ||
        FAILED(video->CreateVideoProcessor(enumerator.Get(), 0, &processor)))
      return false;

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = w;
    desc.Height = h;
    desc.ArraySize = desc.MipLevels = desc.SampleDesc.Count = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET;
    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC view_desc{};
    view_desc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
    if (FAILED(device->CreateTexture2D(&desc, nullptr, &converted)) ||
        FAILED(video->CreateVideoProcessorOutputView(
            converted.Get(), enumerator.Get(), &view_desc, &view)))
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
    has_active_slot = false;
    active_slot = 0;
    return true;
  }

  bool Convert(ID3D11Texture2D* input, const MiniRtcNativeVideoFrame& frame,
               GLuint* out_texture) {
    if (slot_count == 0) return false;
    const size_t next_slot =
        has_active_slot ? (active_slot + 1) % slot_count : 0;
    // In single-slot fallback, release the GL lock before overwriting it.
    if (slots[next_slot].locked) {
      if (!unlock(interop, 1, &slots[next_slot].object)) return false;
      slots[next_slot].locked = false;
    }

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
    // WGL can sample tiles from two frames when the video processor writes
    // directly into the registered texture. Submit a full GPU copy into the
    // inactive ping-pong slot before transferring ownership to OpenGL.
    immediate->CopyResource(slots[next_slot].shared_output.Get(),
                            converted.Get());
    immediate->Flush();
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
  auto* input =
      static_cast<ID3D11Texture2D*>(frame.payload.d3d11_decoded_nv12.texture);
  ComPtr<ID3D11Device> device;
  input->GetDevice(&device);
  D3D11_TEXTURE2D_DESC desc{};
  input->GetDesc(&desc);
  const auto& aperture = frame.payload.d3d11_decoded_nv12;
  if (desc.Format != DXGI_FORMAT_NV12 || frame.width > desc.Width ||
      frame.height > desc.Height || aperture.crop_x > desc.Width - frame.width ||
      aperture.crop_y > desc.Height - frame.height)
    return 0;
  auto& state = *impl_;
  const bool changed =
      device.Get() != state.device.Get() || state.source_width != desc.Width ||
      state.source_height != desc.Height || state.width != frame.width ||
      state.height != frame.height;
  if (changed) state.Reset();
  GLuint texture = 0;
  if ((changed && !state.Initialize(device.Get(), desc.Width, desc.Height,
                                    frame.width, frame.height)) ||
      !state.Convert(input, frame, &texture)) {
    state.Reset();
    return 0;
  }
  return texture;
}

}  // namespace crossdesk
