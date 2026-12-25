#include "d3d11_video_decoder.h"
#include "../../../../shared/sdr_color.h"
#include "../../encode/h26x_bitstream.h"

#include <codecapi.h>
#include <d3d10_1.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <strmif.h>
#include <wmcodecdsp.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <limits>
#include <map>

#include "av1_temporal_unit.h"
#include "dav1d/dav1d_av1_decoder.h"
#include "native_nv12_frame.h"
#include "openh264/openh264_decoder.h"
#include "wmf/wmf_utils.h"

namespace minirtc {
namespace {
using wmf::ComPtr;

// DXVA / D3D11VA HEVC Range Extensions Main 4:4:4 8-bit VLD profile GUID.
static constexpr GUID kD3D11DecoderProfileHevcVldMain444 = {
    0x4008018f, 0xf537, 0x4b36, {0x98, 0xcf, 0x61, 0xaf, 0x8a, 0x2c, 0x1a, 0x33}};

HRESULT CreateVideoDevice(const GUID& profile, DXGI_FORMAT output_format,
                          ComPtr<ID3D11Device>& device,
                          ComPtr<ID3D11DeviceContext>& context) {
  ComPtr<IDXGIFactory1> factory;
  HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
  if (FAILED(hr)) return hr;
  for (UINT index = 0;; ++index) {
    ComPtr<IDXGIAdapter1> adapter;
    hr = factory->EnumAdapters1(index, &adapter);
    if (hr == DXGI_ERROR_NOT_FOUND) break;
    if (FAILED(hr)) return hr;
    DXGI_ADAPTER_DESC1 adapter_desc{};
    if (FAILED(adapter->GetDesc1(&adapter_desc)) ||
        (adapter_desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE))
      continue;
    ComPtr<ID3D11Device> candidate;
    ComPtr<ID3D11DeviceContext> candidate_context;
    hr = D3D11CreateDevice(
        adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
        D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT,
        nullptr, 0, D3D11_SDK_VERSION, &candidate, nullptr, &candidate_context);
    if (FAILED(hr)) continue;
    ComPtr<ID3D11VideoDevice> video;
    if (FAILED(candidate.As(&video))) continue;
    BOOL supported = FALSE;
    hr = video->CheckVideoDecoderFormat(&profile, output_format, &supported);
    if (FAILED(hr) || !supported) continue;
    if (output_format == DXGI_FORMAT_P010) {
      UINT format_support = 0;
      if (FAILED(candidate->CheckFormatSupport(DXGI_FORMAT_P010, &format_support)) ||
          (format_support & D3D11_FORMAT_SUPPORT_SHADER_SAMPLE) == 0) {
        continue;
      }
    } else if (output_format == DXGI_FORMAT_AYUV) {
      UINT format_support = 0;
      if (FAILED(candidate->CheckFormatSupport(DXGI_FORMAT_AYUV, &format_support)) ||
          (format_support & D3D11_FORMAT_SUPPORT_SHADER_SAMPLE) == 0) {
        continue;
      }
    }
    D3D11_VIDEO_DECODER_DESC desc{};
    desc.Guid = profile;
    desc.SampleWidth = 1920;
    desc.SampleHeight = 1080;
    desc.OutputFormat = output_format;
    UINT configs = 0;
    if (FAILED(video->GetVideoDecoderConfigCount(&desc, &configs)) || !configs)
      continue;
    ComPtr<ID3D10Multithread> multithread;
    if (FAILED(candidate.As(&multithread))) continue;
    multithread->SetMultithreadProtected(TRUE);
    device = candidate;
    context = candidate_context;
    return S_OK;
  }
  return MF_E_UNSUPPORTED_D3D_TYPE;
}

void CopyNv12Rows(const uint8_t* source, size_t pitch, UINT coded_height,
                  UINT x, UINT y, UINT width, UINT height, uint8_t* destination) {
  const auto* luma = source + y * pitch + x;
  const auto* chroma = source + (coded_height + y / 2) * pitch + x;
  auto* uv = destination + size_t(width) * height;
  for (UINT row = 0; row < height; ++row)
    std::memcpy(destination + size_t(row) * width, luma + row * pitch, width);
  for (UINT row = 0; row < height / 2; ++row)
    std::memcpy(uv + size_t(row) * width, chroma + row * pitch, width);
}

// Readback is shared by CPU output and snapshots of a retained native frame.
HRESULT ReadNv12(ID3D11Texture2D* texture, UINT subresource, UINT x, UINT y,
                 UINT width, UINT height, const VideoColorInfo& color,
                 ComPtr<ID3D11Texture2D>& staging, uint8_t* destination) {
  ComPtr<ID3D11Device> device;
  ComPtr<ID3D11DeviceContext> context;
  texture->GetDevice(&device);
  device->GetImmediateContext(&context);
  D3D11_TEXTURE2D_DESC desc{}, staged{};
  texture->GetDesc(&desc);
  if (staging) staging->GetDesc(&staged);
  if (!staging || staged.Width != desc.Width || staged.Height != desc.Height ||
      staged.Format != desc.Format) {
    staging.Reset();
    staged = desc;
    staged.MipLevels = staged.ArraySize = 1;
    staged.Usage = D3D11_USAGE_STAGING;
    staged.BindFlags = staged.MiscFlags = 0;
    staged.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    HRESULT hr = device->CreateTexture2D(&staged, nullptr, &staging);
    if (FAILED(hr)) return hr;
  }
  context->CopySubresourceRegion(staging.Get(), 0, 0, 0, 0, texture,
                                 subresource, nullptr);
  D3D11_MAPPED_SUBRESOURCE mapped{};
  HRESULT hr = context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped);
  if (FAILED(hr)) return hr;
  const size_t pitch = mapped.RowPitch;
  const auto* source = static_cast<const uint8_t*>(mapped.pData);
  if (desc.Format == DXGI_FORMAT_AYUV) {
    if (pitch < (static_cast<size_t>(x) + width) * 4u) {
      context->Unmap(staging.Get(), 0);
      return MF_E_BUFFERTOOSMALL;
    }
    const auto* ayuv_src = source + static_cast<size_t>(y) * pitch +
                           static_cast<size_t>(x) * 4u;
    const bool ok = ConvertAyuvToSdrBt601Nv12(
        ayuv_src, pitch, static_cast<int>(width), static_cast<int>(height),
        color, destination);
    context->Unmap(staging.Get(), 0);
    return ok ? S_OK : E_FAIL;
  }
  if (desc.Format == DXGI_FORMAT_P010) {
    if (pitch < (static_cast<size_t>(x) + width) * 2u) {
      context->Unmap(staging.Get(), 0);
      return MF_E_BUFFERTOOSMALL;
    }
    const auto* y_src = reinterpret_cast<const uint16_t*>(
        source + static_cast<size_t>(y) * pitch + static_cast<size_t>(x) * 2u);
    const auto* uv_src = reinterpret_cast<const uint16_t*>(
        source + static_cast<size_t>(desc.Height + y / 2u) * pitch +
        static_cast<size_t>(x) * 2u);
    const bool ok = ConvertP010ToSdrBt601Nv12(
        y_src, pitch, uv_src, pitch, static_cast<int>(width),
        static_cast<int>(height), color, destination);
    context->Unmap(staging.Get(), 0);
    return ok ? S_OK : E_FAIL;
  }
  if (pitch < x + width) {
    context->Unmap(staging.Get(), 0);
    return MF_E_BUFFERTOOSMALL;
  }
  CopyNv12Rows(source, pitch, desc.Height, x, y, width, height, destination);
  context->Unmap(staging.Get(), 0);
  color.ToSdrColor().Normalize(destination, width, height);
  return S_OK;
}

// Copy out of the MFT pool so the decoder can recycle reference surfaces
// while a window retains its last decoded frame for repainting.
class DecodedTexture {
 public:
  ULONG AddRef() { return ++refs_; }
  ULONG Release() {
    const auto refs = --refs_;
    if (!refs) delete this;
    return refs;
  }
  bool Available() const { return refs_.load() == 1; }

  NativeVideoFrameRef Store(ID3D11Device* device, ID3D11DeviceContext* context,
                            ID3D11Texture2D* source, UINT subresource, UINT x,
                            UINT y, UINT width, UINT height,
                            const VideoColorInfo& color) {
    D3D11_TEXTURE2D_DESC desc{}, previous{};
    source->GetDesc(&desc);
    const bool is_p010 = (desc.Format == DXGI_FORMAT_P010);
    const bool is_ayuv = (desc.Format == DXGI_FORMAT_AYUV);
    const UINT target_width = is_ayuv ? width : desc.Width;
    const UINT target_height = is_ayuv ? height : desc.Height;
    if (texture_) texture_->GetDesc(&previous);
    if (!texture_ || previous.Width != target_width ||
        previous.Height != target_height || previous.Format != desc.Format) {
      texture_.Reset();
      keyed_mutex_.Reset();
      shared_handle_ = nullptr;
      desc.Width = target_width;
      desc.Height = target_height;
      desc.MipLevels = desc.ArraySize = 1;
      desc.Usage = D3D11_USAGE_DEFAULT;
      UINT bind_flags = 0;
      UINT format_support = 0;
      const HRESULT support_hr =
          is_ayuv
              ? device->CheckFormatSupport(DXGI_FORMAT_AYUV, &format_support)
              : (is_p010
                     ? device->CheckFormatSupport(DXGI_FORMAT_P010,
                                                  &format_support)
                     : device->CheckFormatSupport(DXGI_FORMAT_NV12,
                                                  &format_support));
      if (SUCCEEDED(support_hr) &&
          (format_support & D3D11_FORMAT_SUPPORT_SHADER_SAMPLE) != 0) {
        bind_flags = D3D11_BIND_SHADER_RESOURCE;
      }
      // P010 and AYUV zero-copy rendering require D3D11_BIND_SHADER_RESOURCE.
      if ((is_p010 || is_ayuv) && bind_flags == 0) return {};
      desc.BindFlags = bind_flags;
      desc.CPUAccessFlags = 0;
      desc.MiscFlags = is_ayuv ? D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX : 0;
      if (FAILED(device->CreateTexture2D(&desc, nullptr, &texture_))) {
        if (is_ayuv) {
          desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED;
          if (FAILED(device->CreateTexture2D(&desc, nullptr, &texture_))) {
            return {};
          }
        } else {
          if (is_p010 || bind_flags == 0) return {};
          desc.BindFlags = 0;
          if (FAILED(device->CreateTexture2D(&desc, nullptr, &texture_)))
            return {};
        }
      }
      if (is_ayuv) {
        ComPtr<IDXGIResource> dxgi;
        if (FAILED(texture_.As(&dxgi)) ||
            FAILED(dxgi->GetSharedHandle(&shared_handle_)) || !shared_handle_) {
          texture_.Reset();
          return {};
        }
        texture_.As(&keyed_mutex_);
      }
    }
    if (is_ayuv) {
      bool locked = true;
      if (keyed_mutex_) locked = (keyed_mutex_->AcquireSync(0, 100) == S_OK);
      if (!locked) return {};
      const D3D11_BOX box{x, y, 0, x + width, y + height, 1};
      context->CopySubresourceRegion(texture_.Get(), 0, 0, 0, 0, source,
                                     subresource, &box);
      context->Flush();
      if (keyed_mutex_) keyed_mutex_->ReleaseSync(0);
    } else {
      context->CopySubresourceRegion(texture_.Get(), 0, 0, 0, 0, source,
                                     subresource, nullptr);
    }
    MiniRtcNativeVideoFrame frame{};
    frame.struct_size = sizeof(frame);
    frame.width = width_ = width;
    frame.height = height_ = height;
    if (is_ayuv) {
      frame.type = MiniRtcNativeVideoFrameD3D11Ayuv444;
      frame.payload.d3d11_ayuv444 = {texture_.Get(), shared_handle_, nullptr};
    } else if (is_p010) {
      frame.type = MiniRtcNativeVideoFrameD3D11DecodedP010;
      frame.payload.d3d11_decoded_p010 = {
          texture_.Get(), x, y, color.IsFullRange() ? 1u : 0u,
          color.matrix, color.transfer};
    } else {
      frame.type = MiniRtcNativeVideoFrameD3D11DecodedNv12;
      frame.payload.d3d11_decoded_nv12 = {
          texture_.Get(), x, y, color.IsFullRange() ? 1u : 0u,
          color.IsBt709() ? 1u : 0u};
    }
    VideoColorInfo resolved_color = color;
    resolved_color.bit_depth =
        is_p010 ? static_cast<MiniRtcVideoBitDepth>(MiniRtcVideoBitDepth10)
                : static_cast<MiniRtcVideoBitDepth>(MiniRtcVideoBitDepth8);
    MiniRtcNativeVideoFrameSetColorSpace(&frame, resolved_color.ToAbi());
    x_ = is_ayuv ? 0 : x;
    y_ = is_ayuv ? 0 : y;
    color_ = resolved_color;
    frame.owner = this;
    frame.retain = [](void* p) { static_cast<DecodedTexture*>(p)->AddRef(); };
    frame.release = [](void* p) { static_cast<DecodedTexture*>(p)->Release(); };
    frame.copy_to_nv12 = [](void* p, uint8_t* dst, size_t size) {
      auto& self = *static_cast<DecodedTexture*>(p);
      if (!dst || size < size_t(self.width_) * self.height_ * 3 / 2) return -1;
      std::lock_guard lock(self.readback_mutex_);
      bool locked = false;
      if (self.keyed_mutex_) {
        if (self.keyed_mutex_->AcquireSync(0, 100) != S_OK) return -1;
        locked = true;
      }
      const HRESULT hr = ReadNv12(self.texture_.Get(), 0, self.x_, self.y_,
                                  self.width_, self.height_, self.color_,
                                  self.staging_, dst);
      if (locked) self.keyed_mutex_->ReleaseSync(0);
      return SUCCEEDED(hr) ? 0 : -1;
    };
    return NativeVideoFrameRef(&frame);
  }

 private:
  std::atomic<ULONG> refs_{1};
  ComPtr<ID3D11Texture2D> texture_, staging_;
  ComPtr<IDXGIKeyedMutex> keyed_mutex_;
  HANDLE shared_handle_ = nullptr;
  std::mutex readback_mutex_;
  UINT x_ = 0, y_ = 0, width_ = 0, height_ = 0;
  VideoColorInfo color_{};
};

struct FrameOutput {
  DecodedFrame frame;
  // Retains pooled pixels until the caller has finished its callback.
  NativeVideoFrameRef native;
};

bool HasKeySlice(const ReceivedFrame& frame, bool hevc) {
  const auto nalus = wmf::AnnexBNalus(frame.Buffer(), frame.Size(), hevc);
  return std::any_of(nalus.begin(), nalus.end(), [hevc](const auto& nalu) {
    return nalu.IsKeySlice(hevc);
  });
}
}  // namespace

class D3D11VideoDecoder::Impl {
 public:
  enum class Mode { Hardware, Probe, SoftwareHevc };

  Impl(std::shared_ptr<SystemClock> clock, bool native_output,
       VideoCodecType codec)
      : clock_(std::move(clock)),
        native_output_(native_output),
        codec_(codec),
        pool_(NativeNv12FramePool::Create()) {}
  ~Impl() {
    worker_.Call([this] {
      Reset();
      fallback_.reset();
    });
  }

  void Reset() {
    wmf::ShutdownTransform(decoder_);
    staging_.Reset();
    textures_ = {};
    native_textures_supported_ = true;
    manager_.Reset();
    if (context_) {
      context_->ClearState();
      context_->Flush();
    }
    context_.Reset();
    device_.Reset();
    timestamps_.clear();
    width_ = height_ = crop_x_ = crop_y_ = 0;
  }

  HRESULT SetOutputType() {
    auto try_subtype = [&](const GUID& desired_subtype) -> HRESULT {
      for (DWORD i = 0;; ++i) {
        ComPtr<IMFMediaType> type;
        HRESULT hr = decoder_->GetOutputAvailableType(0, i, &type);
        if (FAILED(hr)) return hr;
        GUID subtype{};
        if (FAILED(type->GetGUID(MF_MT_SUBTYPE, &subtype)) ||
            subtype != desired_subtype)
          continue;
        hr = decoder_->SetOutputType(0, type.Get(), 0);
        if (FAILED(hr)) continue;
        hr = MFGetAttributeSize(type.Get(), MF_MT_FRAME_SIZE, &width_, &height_);
        if (FAILED(hr)) return hr;
        const bool is_p010 = (desired_subtype == MFVideoFormat_P010);
        const bool is_ayuv = (desired_subtype == MFVideoFormat_AYUV);
        output_is_p010_ = is_p010;
        output_is_ayuv_ = is_ayuv;
        coded_width_ = width_;
        coded_height_ = height_;
        stride_ = MFGetAttributeUINT32(
            type.Get(), MF_MT_DEFAULT_STRIDE,
            is_ayuv ? (coded_width_ * 4u)
                    : (is_p010 ? (coded_width_ * 2u) : coded_width_));

        VideoColorInfo parsed{};
        parsed.bit_depth =
            is_p010 ? static_cast<MiniRtcVideoBitDepth>(MiniRtcVideoBitDepth10)
                    : static_cast<MiniRtcVideoBitDepth>(MiniRtcVideoBitDepth8);
        const UINT32 nominal =
            MFGetAttributeUINT32(type.Get(), MF_MT_VIDEO_NOMINAL_RANGE, 0);
        if (nominal == MFNominalRange_0_255) {
          parsed.range = MiniRtcColorRangeFull;
        } else if (nominal == MFNominalRange_16_235) {
          parsed.range = MiniRtcColorRangeLimited;
        } else {
          parsed.range = stream_color_.range;
        }
        const UINT32 matrix =
            MFGetAttributeUINT32(type.Get(), MF_MT_YUV_MATRIX, 0);
        if (matrix == UINT32(MFVideoTransferMatrix_BT2020_10) || matrix == 5u) {
          parsed.matrix = MiniRtcColorMatrixBt2020;
        } else if (matrix == UINT32(MFVideoTransferMatrix_BT709)) {
          parsed.matrix = MiniRtcColorMatrixBt709;
        } else if (matrix == UINT32(MFVideoTransferMatrix_BT601)) {
          parsed.matrix = MiniRtcColorMatrixBt601;
        } else {
          parsed.matrix = stream_color_.matrix;
        }
        const UINT32 transfer =
            MFGetAttributeUINT32(type.Get(), MF_MT_TRANSFER_FUNCTION, 0);
        if (transfer == UINT32(MFVideoTransFunc_2084)) {
          parsed.transfer = MiniRtcColorTransferPqSt2084;
        } else if (transfer == 16u) {  // MFVideoTransFunc_HLG
          parsed.transfer = MiniRtcColorTransferHlg;
        } else if (stream_color_.IsHdr() && is_p010) {
          parsed.transfer = stream_color_.transfer;
        } else {
          parsed.transfer = MiniRtcColorTransferSdr;
        }
        if (is_p010 && parsed.matrix == MiniRtcColorMatrixBt601 &&
            stream_color_.IsBt2020()) {
          parsed.matrix = MiniRtcColorMatrixBt2020;
        }
        parsed.hdr_metadata = stream_color_.hdr_metadata;
#ifdef MF_MT_MAX_LUMINANCE_LEVEL
        const UINT32 max_cll =
            MFGetAttributeUINT32(type.Get(), MF_MT_MAX_LUMINANCE_LEVEL, 0);
        if (max_cll > 0u) {
          parsed.hdr_metadata.max_cll = static_cast<uint16_t>(
              max_cll <= 65535u ? max_cll : 65535u);
          parsed.hdr_metadata.valid = true;
        }
#endif
#ifdef MF_MT_MAX_FRAME_AVERAGE_LUMINANCE_LEVEL
        const UINT32 max_fall = MFGetAttributeUINT32(
            type.Get(), MF_MT_MAX_FRAME_AVERAGE_LUMINANCE_LEVEL, 0);
        if (max_fall > 0u) {
          parsed.hdr_metadata.max_fall = static_cast<uint16_t>(
              max_fall <= 65535u ? max_fall : 65535u);
          parsed.hdr_metadata.valid = true;
        }
#endif
        color_ = parsed;
        crop_x_ = crop_y_ = 0;
        MFVideoArea area{};
        if (SUCCEEDED(type->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE,
                                    reinterpret_cast<UINT8*>(&area), sizeof(area),
                                    nullptr)) ||
            SUCCEEDED(type->GetBlob(MF_MT_GEOMETRIC_APERTURE,
                                    reinterpret_cast<UINT8*>(&area), sizeof(area),
                                    nullptr))) {
          if (area.OffsetX.value < 0 || area.OffsetY.value < 0 ||
              area.OffsetX.fract || area.OffsetY.fract || area.Area.cx <= 0 ||
              area.Area.cy <= 0)
            return MF_E_INVALIDMEDIATYPE;
          crop_x_ = area.OffsetX.value;
          crop_y_ = area.OffsetY.value;
          width_ = area.Area.cx;
          height_ = area.Area.cy;
        }
        size_t size = 0;
        if (width_ > 8192 || height_ > 8192 || (crop_x_ & 1) || (crop_y_ & 1) ||
            !GetNv12FrameSize(width_, height_, &size))
          return MF_E_INVALIDMEDIATYPE;
        staging_.Reset();
        return S_OK;
      }
    };

    if (stream_is_444_ && !stream_is_10bit_) {
      HRESULT hr = try_subtype(MFVideoFormat_AYUV);
      if (SUCCEEDED(hr)) return hr;
      if (probing_444_) return hr;
      return try_subtype(MFVideoFormat_NV12);
    }
    if (stream_is_10bit_) {
      HRESULT hr = try_subtype(MFVideoFormat_P010);
      if (SUCCEEDED(hr)) return hr;
      if (probing_10bit_) return hr;
      return try_subtype(MFVideoFormat_NV12);
    }
    HRESULT hr = try_subtype(MFVideoFormat_NV12);
    if (SUCCEEDED(hr)) return hr;
    return try_subtype(MFVideoFormat_P010);
  }

  HRESULT Initialize(Mode mode = Mode::Hardware) {
    Reset();
    av1_buffered_frames_streak_ = 0;
    if (FAILED(worker_.Status())) return worker_.Status();
    HRESULT hr;
    const bool use_10bit =
        stream_is_10bit_ &&
        (codec_ == VideoCodecType::H265 || codec_ == VideoCodecType::AV1);
    const bool use_444 =
        !use_10bit && stream_is_444_ && codec_ == VideoCodecType::H265;
    const DXGI_FORMAT desired_dxgi =
        use_444 ? DXGI_FORMAT_AYUV
                : (use_10bit ? DXGI_FORMAT_P010 : DXGI_FORMAT_NV12);
    if (mode != Mode::SoftwareHevc) {
      const GUID& profile =
          codec_ == VideoCodecType::AV1
              ? D3D11_DECODER_PROFILE_AV1_VLD_PROFILE0
              : (codec_ == VideoCodecType::H265
                     ? (use_444 ? kD3D11DecoderProfileHevcVldMain444
                                : (use_10bit
                                       ? D3D11_DECODER_PROFILE_HEVC_VLD_MAIN10
                                       : D3D11_DECODER_PROFILE_HEVC_VLD_MAIN))
                     : D3D11_DECODER_PROFILE_H264_VLD_NOFGT);
      hr = CreateVideoDevice(profile, desired_dxgi, device_, context_);
      if (FAILED(hr)) return hr;
      UINT token = 0;
      hr = MFCreateDXGIDeviceManager(&token, &manager_);
      if (FAILED(hr)) return hr;
      hr = manager_->ResetDevice(device_.Get(), token);
      if (FAILED(hr)) return hr;
    }
    if (codec_ == VideoCodecType::H264) {
      hr = CoCreateInstance(CLSID_CMSH264DecoderMFT, nullptr,
                            CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&decoder_));
      return FAILED(hr) ? hr : Configure(mode);
    }

    // The HEVC/AV1 Video Extension registers a synchronous, DXVA-aware MFT.
    // Activate the registered decoder (including Store-packaged codecs).
    MFT_REGISTER_TYPE_INFO input{MFMediaType_Video, wmf::VideoSubtype(codec_)};
    MFT_REGISTER_TYPE_INFO output{
        MFMediaType_Video,
        use_444 ? MFVideoFormat_AYUV
                : (use_10bit ? MFVideoFormat_P010 : MFVideoFormat_NV12)};
    IMFActivate** activations = nullptr;
    UINT32 count = 0;
    hr = MFTEnumEx(MFT_CATEGORY_VIDEO_DECODER,
                   MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_SORTANDFILTER, &input,
                   &output, &activations, &count);
    if ((FAILED(hr) || count == 0) && (use_10bit || use_444)) {
      if (activations) {
        for (UINT32 i = 0; i < count; ++i) activations[i]->Release();
        CoTaskMemFree(activations);
        activations = nullptr;
        count = 0;
      }
      // Some Store HEVC/AV1 decoder MFTs only list NV12 in registry metadata
      // while exposing P010/AYUV dynamically via GetOutputAvailableType.
      hr = MFTEnumEx(MFT_CATEGORY_VIDEO_DECODER,
                     MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_SORTANDFILTER, &input,
                     nullptr, &activations, &count);
    }
    if (FAILED(hr)) return hr;
    hr = MF_E_TOPO_CODEC_NOT_FOUND;
    for (UINT32 i = 0; i < count; ++i) {
      if (FAILED(hr)) {
        hr = activations[i]->ActivateObject(IID_PPV_ARGS(&decoder_));
        if (SUCCEEDED(hr)) hr = Configure(mode);
        if (SUCCEEDED(hr)) {
          if (mode == Mode::Probe) {
            wmf::ShutdownTransform(decoder_);
            activations[i]->ShutdownObject();
          } else {
            activations[i]->DetachObject();
          }
        } else {
          wmf::ShutdownTransform(decoder_);
          activations[i]->ShutdownObject();
        }
      }
      activations[i]->Release();
    }
    CoTaskMemFree(activations);
    return hr;
  }

  HRESULT Configure(Mode mode) {
    ComPtr<IMFAttributes> attributes;
    HRESULT hr = decoder_->GetAttributes(&attributes);
    if (SUCCEEDED(hr)) {
      attributes->SetUINT32(CODECAPI_AVLowLatencyMode, TRUE);
      attributes->SetUINT32(MF_LOW_LATENCY, TRUE);
    }
    ComPtr<ICodecAPI> codec_api;
    if (SUCCEEDED(decoder_.As(&codec_api))) {
      VARIANT low_latency{};
      low_latency.vt = VT_BOOL;
      low_latency.boolVal = VARIANT_TRUE;
      codec_api->SetValue(&CODECAPI_AVLowLatencyMode, &low_latency);
    }
    if (mode != Mode::SoftwareHevc) {
      if (FAILED(hr)) return hr;
      if (!MFGetAttributeUINT32(attributes.Get(), MF_SA_D3D11_AWARE, FALSE))
        return MF_E_UNSUPPORTED_D3D_TYPE;
      hr = decoder_->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER,
                                    reinterpret_cast<ULONG_PTR>(manager_.Get()));
      if (FAILED(hr)) return hr;
    }
    // AV1 MFTs may require av1C and the actual stream dimensions up front.
    // Capability probes can validate the adapter and D3D manager before the
    // first sequence header arrives.
    if (codec_ == VideoCodecType::AV1 && av1_sequence_.obu.empty()) return S_OK;
    ComPtr<IMFMediaType> input;
    hr = MFCreateMediaType(&input);
    if (FAILED(hr)) return hr;
    input->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    input->SetGUID(MF_MT_SUBTYPE,
                   wmf::VideoSubtype(codec_));
    if (codec_ != VideoCodecType::H264) {
      const bool use_10bit = stream_is_10bit_;
      const bool use_444 =
          !use_10bit && stream_is_444_ && codec_ == VideoCodecType::H265;
      input->SetUINT32(
          MF_MT_MPEG2_PROFILE,
          codec_ == VideoCodecType::AV1
              ? (use_10bit ? UINT32(2)  // eAVEncAV1VProfile_Main_420_10
                           : UINT32(eAVEncAV1VProfile_Main_420_8))
              : (use_444 ? UINT32(6)    // eAVEncH265VProfile_Main_444_8
                         : (use_10bit ? UINT32(eAVEncH265VProfile_Main_420_10)
                                      : UINT32(eAVEncH265VProfile_Main_420_8))));
      const bool av1 = codec_ == VideoCodecType::AV1;
      hr = MFSetAttributeSize(input.Get(), MF_MT_FRAME_SIZE,
                              av1 ? av1_sequence_.width : MINIRTC_INIT_WIDTH,
                              av1 ? av1_sequence_.height : MINIRTC_INIT_HEIGHT);
      if (FAILED(hr)) return hr;
      if (av1) {
        const auto record = av1_sequence_.ConfigurationRecord();
        hr = input->SetBlob(MF_MT_MPEG_SEQUENCE_HEADER, record.data(),
                            static_cast<UINT32>(record.size()));
      }
      if (FAILED(hr)) return hr;
    }
    hr = decoder_->SetInputType(0, input.Get(), 0);
    if (FAILED(hr)) return hr;
    hr = SetOutputType();
    if (FAILED(hr)) return hr;
    // Skip streaming startup messages during capability probes so hardware
    // decoder MFTs do not allocate streaming pipelines or leak semaphores/VCN
    // contexts when zero frames are submitted.
    if (mode == Mode::Probe) return S_OK;
    hr = decoder_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    if (FAILED(hr)) return hr;
    return decoder_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
  }

  uint8_t* AllocateCpuFrame(FrameOutput& output, size_t size) {
    if (!native_output_) {
      output.frame = DecodedFrame(size, width_, height_);
      return output.frame.MutableBuffer();
    }
    auto* cpu = pool_->Acquire(width_, height_);
    if (!cpu) return nullptr;
    output.native = NativeVideoFrameRef(cpu->Descriptor());
    auto* pixels = cpu->YPlane();
    cpu->Release();
    return pixels;
  }

  HRESULT CopySoftwareFrame(IMFSample* sample, FrameOutput& output, size_t size) {
    size_t coded_size = 0;
    if (coded_width_ > 8192 || coded_height_ > 8192 ||
        !GetNv12FrameSize(coded_width_, coded_height_, &coded_size) ||
        width_ > coded_width_ || height_ > coded_height_ ||
        crop_x_ > coded_width_ - width_ || crop_y_ > coded_height_ - height_)
      return MF_E_INVALIDMEDIATYPE;

    ComPtr<IMFMediaBuffer> buffer;
    HRESULT hr = sample->ConvertToContiguousBuffer(&buffer);
    if (FAILED(hr)) return hr;
    auto* destination = AllocateCpuFrame(output, size);
    if (!destination) return E_OUTOFMEMORY;

    if (output_is_ayuv_) {
      BYTE* pixels = nullptr;
      DWORD length = 0;
      hr = buffer->Lock(&pixels, nullptr, &length);
      if (FAILED(hr)) return hr;
      const size_t pitch =
          stride_ >= coded_width_ * 4u ? stride_ : coded_width_ * 4u;
      const uint64_t last_row = static_cast<uint64_t>(crop_y_ + height_ - 1);
      if (!pixels ||
          last_row * pitch + static_cast<uint64_t>(crop_x_ + width_) * 4u >
              length) {
        buffer->Unlock();
        return MF_E_BUFFERTOOSMALL;
      }
      const auto* ayuv_src = pixels + static_cast<size_t>(crop_y_) * pitch +
                             static_cast<size_t>(crop_x_) * 4u;
      const bool ok = ConvertAyuvToSdrBt601Nv12(
          ayuv_src, pitch, static_cast<int>(width_), static_cast<int>(height_),
          color_, destination);
      buffer->Unlock();
      return ok ? S_OK : E_FAIL;
    }

    if (output_is_p010_) {
      BYTE* pixels = nullptr;
      DWORD length = 0;
      hr = buffer->Lock(&pixels, nullptr, &length);
      if (FAILED(hr)) return hr;
      const size_t pitch = stride_ >= coded_width_ * 2u ? stride_ : coded_width_ * 2u;
      const uint64_t last_row = coded_height_ + (crop_y_ + height_) / 2 - 1;
      if (!pixels || last_row * pitch + (crop_x_ + width_) * 2u > length) {
        buffer->Unlock();
        return MF_E_BUFFERTOOSMALL;
      }
      const auto* y_src = reinterpret_cast<const uint16_t*>(
          pixels + static_cast<size_t>(crop_y_) * pitch +
          static_cast<size_t>(crop_x_) * 2u);
      const auto* uv_src = reinterpret_cast<const uint16_t*>(
          pixels + static_cast<size_t>(coded_height_ + crop_y_ / 2u) * pitch +
          static_cast<size_t>(crop_x_) * 2u);
      const bool ok = ConvertP010ToSdrBt601Nv12(
          y_src, pitch, uv_src, pitch, static_cast<int>(width_),
          static_cast<int>(height_), color_, destination);
      buffer->Unlock();
      return ok ? S_OK : E_FAIL;
    }

    ComPtr<IMF2DBuffer> image;
    if (SUCCEEDED(buffer.As(&image))) {
      // A 2D surface may have driver-specific padding between its planes.
      // Let the MFT pack it before applying the visible aperture.
      DWORD length = 0;
      hr = image->GetContiguousLength(&length);
      if (FAILED(hr)) return hr;
      if (length != coded_size) return MF_E_INVALIDMEDIATYPE;
      if (size != coded_size) packed_nv12_.resize(coded_size);
      auto* packed = size == coded_size ? destination : packed_nv12_.data();
      hr = image->ContiguousCopyTo(packed, length);
      if (FAILED(hr)) return hr;
      if (packed != destination)
        CopyNv12Rows(packed, coded_width_, coded_height_, crop_x_, crop_y_,
                     width_, height_, destination);
    } else {
      BYTE* pixels = nullptr;
      DWORD length = 0;
      hr = buffer->Lock(&pixels, nullptr, &length);
      if (FAILED(hr)) return hr;
      const uint64_t last_row = coded_height_ + (crop_y_ + height_) / 2 - 1;
      if (!pixels || stride_ < coded_width_ ||
          last_row * stride_ + crop_x_ + width_ > length) {
        buffer->Unlock();
        return MF_E_BUFFERTOOSMALL;
      }
      CopyNv12Rows(pixels, stride_, coded_height_, crop_x_, crop_y_,
                   width_, height_, destination);
      buffer->Unlock();
    }
    color_.ToSdrColor().Normalize(destination, width_, height_);
    return S_OK;
  }

  HRESULT CopyHardwareFrame(IMFSample* sample, FrameOutput& output, size_t size) {
    ComPtr<IMFMediaBuffer> buffer;
    HRESULT hr = sample->GetBufferByIndex(0, &buffer);
    if (FAILED(hr)) return hr;
    ComPtr<IMFDXGIBuffer> dxgi;
    hr = buffer.As(&dxgi);
    // Do not report hardware decoding when the MFT silently returns CPU data.
    if (FAILED(hr)) return MF_E_UNSUPPORTED_D3D_TYPE;
    ComPtr<ID3D11Texture2D> texture;
    hr = dxgi->GetResource(IID_PPV_ARGS(&texture));
    if (FAILED(hr)) return hr;
    UINT subresource = 0;
    hr = dxgi->GetSubresourceIndex(&subresource);
    if (FAILED(hr)) return hr;
    D3D11_TEXTURE2D_DESC desc{};
    texture->GetDesc(&desc);
    const DXGI_FORMAT expected_format =
        output_is_ayuv_ ? DXGI_FORMAT_AYUV
                        : (output_is_p010_ ? DXGI_FORMAT_P010 : DXGI_FORMAT_NV12);
    if (desc.Format != expected_format || width_ > desc.Width ||
        height_ > desc.Height || crop_x_ > desc.Width - width_ ||
        crop_y_ > desc.Height - height_)
      return MF_E_INVALIDMEDIATYPE;
    if (native_output_ && native_textures_supported_) {
      for (auto& slot : textures_) {
        if (!slot) slot.Attach(new DecodedTexture);
        if (!slot->Available()) continue;
        output.native =
            slot->Store(device_.Get(), context_.Get(), texture.Get(),
                        subresource, crop_x_, crop_y_, width_, height_, color_);
        native_textures_supported_ = bool(output.native);
        if (!native_textures_supported_)
          LOG_WARN("D3D11 decoder texture allocation failed; using CPU frames");
        break;
      }
    }
    if (output.native) return S_OK;
    auto* destination = AllocateCpuFrame(output, size);
    if (!destination) return E_OUTOFMEMORY;
    return ReadNv12(texture.Get(), subresource, crop_x_, crop_y_, width_,
                    height_, color_, staging_, destination);
  }

  HRESULT CopyFrame(IMFSample* sample, FrameOutput& output) {
    size_t size = 0;
    if (!GetNv12FrameSize(width_, height_, &size)) return MF_E_INVALIDMEDIATYPE;
    HRESULT hr = hevc_mode_ == Mode::SoftwareHevc
                     ? CopySoftwareFrame(sample, output, size)
                     : CopyHardwareFrame(sample, output, size);
    if (FAILED(hr)) return hr;
    output.frame.SetSize(size);
    LONGLONG time = 0;
    hr = sample->GetSampleTime(&time);
    if (FAILED(hr)) return hr;
    const auto metadata = timestamps_.find(time);
    if (metadata == timestamps_.end()) return MF_E_INVALID_TIMESTAMP;
    output.frame.SetWidth(width_);
    output.frame.SetHeight(height_);
    output.frame.SetDecodedWidth(width_);
    output.frame.SetDecodedHeight(height_);
    output.frame.SetCapturedTimestamp(metadata->second.first);
    output.frame.SetReceivedTimestamp(metadata->second.second);
    output.frame.SetDecodedTimestamp(clock_->CurrentTime());
    timestamps_.erase(metadata);
    return S_OK;
  }

  HRESULT ReadFrames(std::vector<FrameOutput>& output) {
    // Bound retries for malformed streams and repeated driver stream changes.
    for (unsigned i = 0; i < 64; ++i) {
      ComPtr<IMFSample> sample;
      const HRESULT hr = wmf::ReadOutput(decoder_.Get(), 0, sample);
      if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) return S_OK;
      if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
        const HRESULT changed = SetOutputType();
        if (FAILED(changed)) return changed;
        continue;
      }
      if (FAILED(hr)) return hr;
      if (!sample) continue;
      FrameOutput frame;
      const HRESULT copied = CopyFrame(sample.Get(), frame);
      if (FAILED(copied)) return copied;
      output.push_back(std::move(frame));
    }
    return E_UNEXPECTED;
  }

  HRESULT SubmitFrame(const ReceivedFrame& frame,
                      std::vector<FrameOutput>& output, bool clean_point) {
    if (!decoder_) return MF_E_NOT_INITIALIZED;
    ComPtr<IMFSample> sample;
    const LONGLONG time = next_time_;
    next_time_ += 166667;
    HRESULT hr =
        wmf::CreateSample(frame.Buffer(), frame.Size(), time, 166667, sample);
    if (FAILED(hr)) return hr;
    if (clean_point) sample->SetUINT32(MFSampleExtension_CleanPoint, TRUE);
    hr = decoder_->ProcessInput(0, sample.Get(), 0);
    if (hr == MF_E_NOTACCEPTING) {
      hr = ReadFrames(output);
      if (FAILED(hr)) return hr;
      // The rejected input was not consumed. Retry that exact sample.
      hr = decoder_->ProcessInput(0, sample.Get(), 0);
    }
    if (FAILED(hr)) return hr;
    timestamps_[time] = {frame.CapturedTimestamp(), frame.ReceivedTimestamp()};
    if (timestamps_.size() > 64) return MF_E_NOTACCEPTING;
    const HRESULT read_hr = ReadFrames(output);
    if (SUCCEEDED(read_hr) && codec_ == VideoCodecType::AV1) {
      // Some Windows AV1 Video Extension builds ignore low-latency flags and
      // hold 4-8 frames in an internal FIFO (+67-133 ms constant lag). Detect
      // sustained multi-frame retention and fall back to zero-delay dav1d.
      if (timestamps_.size() >= 4) {
        if (++av1_buffered_frames_streak_ >= 12) {
          LOG_WARN("D3D11VA AV1 decoder retained {} buffered frames across {} consecutive inputs; switching to low-latency dav1d",
                   timestamps_.size(), av1_buffered_frames_streak_);
          return MF_E_NOTACCEPTING;
        }
      } else {
        av1_buffered_frames_streak_ = 0;
      }
    }
    return read_hr;
  }

  bool StartSoftwareHevc(HRESULT hardware_error) {
    hevc_needs_key_ = true;
    const HRESULT hr = Initialize(Mode::SoftwareHevc);
    if (FAILED(hr)) {
      LOG_WARN("H.265 D3D11VA failed (0x{:08x}); software decoder unavailable (0x{:08x})",
               static_cast<uint32_t>(hardware_error), static_cast<uint32_t>(hr));
      return false;
    }
    hevc_mode_ = Mode::SoftwareHevc;
    LOG_WARN("H.265 D3D11VA failed (0x{:08x}); using Media Foundation software decoding",
             static_cast<uint32_t>(hardware_error));
    return true;
  }

  int DecodeHevc(const ReceivedFrame& frame, std::vector<FrameOutput>& output) {
    bool is_key = false;
    bool sps_found = false;
    h26x::HevcSpsHeaderInfo sps_info{};
    const auto nalus = wmf::AnnexBNalus(frame.Buffer(), frame.Size(), true);
    for (const auto& nalu : nalus) {
      if (nalu.IsKeySlice(true)) is_key = true;
      if (nalu.type == 33u && !sps_found) {
        sps_found = h26x::ParseHevcSpsNalu(frame.Buffer() + nalu.offset,
                                           nalu.size, &sps_info);
      }
    }
    if (sps_found) {
      const bool next_10bit = sps_info.Is10Bit();
      const bool next_444 = (sps_info.chroma_format_idc == 3u) && !next_10bit;
      stream_color_ = VideoColorInfo::FromH273(
          sps_info.video_signal_type_present && sps_info.video_full_range_flag,
          sps_info.colour_description_present ? sps_info.colour_primaries : 2u,
          sps_info.colour_description_present ? sps_info.transfer_characteristics : 2u,
          sps_info.colour_description_present ? sps_info.matrix_coeffs : 2u,
          next_10bit);
      if (next_10bit != stream_is_10bit_ || next_444 != stream_is_444_) {
        LOG_INFO(
            "D3D11VA HEVC stream format transition: {}-bit/{} -> {}-bit/{}",
            stream_is_10bit_ ? 10 : 8, stream_is_444_ ? "4:4:4" : "4:2:0",
            next_10bit ? 10 : 8, next_444 ? "4:4:4" : "4:2:0");
        stream_is_10bit_ = next_10bit;
        stream_is_444_ = next_444;
        Reset();
        hevc_mode_ = Mode::Hardware;
        hevc_needs_key_ = true;
      }
    }
    const bool recovery_key = hevc_needs_key_ && is_key;
    if (hevc_needs_key_ && !recovery_key) return -1;
    if (!decoder_ && FAILED(Initialize(hevc_mode_))) {
      if (hevc_mode_ == Mode::Hardware && StartSoftwareHevc(E_FAIL)) {
        if (!is_key) return -1;
      } else {
        return -1;
      }
    }
    HRESULT hr = SubmitFrame(frame, output, recovery_key);
    if (FAILED(hr) && hevc_mode_ == Mode::Hardware) {
      if (!StartSoftwareHevc(hr)) return -1;
      if (!recovery_key && !is_key) return -1;
      // The failing input can seed the fresh decoder if it is a key frame.
      hr = SubmitFrame(frame, output, true);
    }
    if (FAILED(hr)) {
      LOG_WARN("Media Foundation software H.265 decoding failed (0x{:08x})",
               static_cast<uint32_t>(hr));
      Reset();
      hevc_needs_key_ = true;
      return -1;
    }
    hevc_needs_key_ = false;
    return 0;
  }

  int StartFallback() {
    Reset();
    av1_buffered_frames_streak_ = 0;
    if (codec_ == VideoCodecType::AV1)
      fallback_ = std::make_unique<Dav1dAv1Decoder>(clock_, native_output_);
    else
      fallback_ = std::make_unique<OpenH264Decoder>(clock_, native_output_);
    if (fallback_->Init() == 0) return 0;
    fallback_.reset();
    return -1;
  }

  wmf::CodecThread worker_;
  std::shared_ptr<SystemClock> clock_;
  bool native_output_;
  const VideoCodecType codec_;
  Av1Sequence av1_sequence_;
  bool av1_needs_config_ = true;
  unsigned av1_buffered_frames_streak_ = 0;
  bool initialized_ = false;
  Mode hevc_mode_ = Mode::Hardware;
  bool hevc_needs_key_ = false;
  std::shared_ptr<NativeNv12FramePool> pool_;
  ComPtr<ID3D11Device> device_;
  ComPtr<ID3D11DeviceContext> context_;
  ComPtr<IMFDXGIDeviceManager> manager_;
  ComPtr<IMFTransform> decoder_;
  ComPtr<ID3D11Texture2D> staging_;
  std::array<ComPtr<DecodedTexture>, 4> textures_;
  bool native_textures_supported_ = true;
  bool stream_is_10bit_ = false;
  bool output_is_p010_ = false;
  bool probing_10bit_ = false;
  bool stream_is_444_ = false;
  bool output_is_ayuv_ = false;
  bool probing_444_ = false;
  VideoColorInfo stream_color_{};
  VideoColorInfo color_{};
  UINT width_ = 0, height_ = 0, crop_x_ = 0, crop_y_ = 0;
  UINT coded_width_ = 0, coded_height_ = 0, stride_ = 0;
  std::vector<uint8_t> packed_nv12_;
  LONGLONG next_time_ = 0;
  std::map<LONGLONG, std::pair<int64_t, int64_t>> timestamps_;
  std::unique_ptr<MediaCodec> fallback_;
};

D3D11VideoDecoder::D3D11VideoDecoder(std::shared_ptr<SystemClock> clock,
                                     bool native_video_output,
                                     VideoCodecType codec)
    : impl_(std::make_unique<Impl>(std::move(clock), native_video_output,
                                   codec)) {}
D3D11VideoDecoder::~D3D11VideoDecoder() = default;

bool D3D11VideoDecoder::IsSupported(VideoCodecType codec) {
  if (codec != VideoCodecType::H264 && codec != VideoCodecType::H265 &&
      codec != VideoCodecType::AV1) return false;
  Impl probe(std::make_shared<SystemClock>(), false, codec);
  return probe.worker_.Call(
      [&] { return SUCCEEDED(probe.Initialize(Impl::Mode::Probe)); });
}

bool D3D11VideoDecoder::Is10BitSupported(VideoCodecType codec) {
  if (codec != VideoCodecType::H265 && codec != VideoCodecType::AV1) {
    return false;
  }
  Impl probe(std::make_shared<SystemClock>(), false, codec);
  return probe.worker_.Call([&] {
    probe.stream_is_10bit_ = true;
    probe.probing_10bit_ = true;
    const HRESULT hr = probe.Initialize(Impl::Mode::Probe);
    const bool ok = SUCCEEDED(hr) &&
                    (codec == VideoCodecType::AV1 || probe.output_is_p010_);
    probe.Reset();
    return ok;
  });
}

bool D3D11VideoDecoder::IsHevc444Supported() {
  Impl probe(std::make_shared<SystemClock>(), false, VideoCodecType::H265);
  return probe.worker_.Call([&] {
    probe.stream_is_444_ = true;
    probe.probing_444_ = true;
    const HRESULT hr = probe.Initialize(Impl::Mode::Probe);
    bool ok = SUCCEEDED(hr) && probe.output_is_ayuv_ && probe.device_ != nullptr;
    if (ok) {
      D3D11_TEXTURE2D_DESC td{};
      td.Width = 64;
      td.Height = 64;
      td.MipLevels = 1;
      td.ArraySize = 1;
      td.Format = DXGI_FORMAT_AYUV;
      td.SampleDesc.Count = 1;
      td.Usage = D3D11_USAGE_DEFAULT;
      td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
      td.MiscFlags = D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;
      ComPtr<ID3D11Texture2D> test_tex;
      if (FAILED(probe.device_->CreateTexture2D(&td, nullptr, &test_tex))) {
        td.MiscFlags = D3D11_RESOURCE_MISC_SHARED;
        if (FAILED(probe.device_->CreateTexture2D(&td, nullptr, &test_tex))) {
          ok = false;
        }
      }
      if (ok) {
        ComPtr<IDXGIResource> dxgi;
        HANDLE handle = nullptr;
        ok = SUCCEEDED(test_tex.As(&dxgi)) &&
             SUCCEEDED(dxgi->GetSharedHandle(&handle)) && handle != nullptr;
      }
    }
    probe.Reset();
    LOG_INFO_IF_CONFIGURED(
        "D3D11VA HEVC 4:4:4 AYUV capability probe: supported={}", ok);
    return ok;
  });
}

int D3D11VideoDecoder::Init() {
  return impl_->worker_.Call([&] {
    impl_->fallback_.reset();
    impl_->av1_sequence_ = {};
    impl_->av1_needs_config_ = true;
    impl_->stream_is_10bit_ = false;
    impl_->output_is_p010_ = false;
    impl_->probing_10bit_ = false;
    impl_->stream_is_444_ = false;
    impl_->output_is_ayuv_ = false;
    impl_->probing_444_ = false;
    impl_->stream_color_ = {};
    impl_->color_ = {};
    impl_->hevc_mode_ = Impl::Mode::Hardware;
    impl_->hevc_needs_key_ = false;
    const HRESULT hr = impl_->Initialize();
    if (SUCCEEDED(hr)) {
      impl_->initialized_ = true;
      return 0;
    }
    if (impl_->codec_ == VideoCodecType::H265) {
      impl_->initialized_ = impl_->StartSoftwareHevc(hr);
      return impl_->initialized_ ? 0 : -1;
    }
    LOG_WARN("D3D11VA initialization failed (0x{:08x}); using software decoding",
             static_cast<uint32_t>(hr));
    impl_->initialized_ = impl_->StartFallback() == 0;
    return impl_->initialized_ ? 0 : -1;
  });
}

int D3D11VideoDecoder::Decode(
    std::unique_ptr<ReceivedFrame> frame,
    std::function<void(const DecodedFrame*)> callback) {
  if (!frame || !frame->Buffer() || !frame->Size() ||
      frame->Size() > static_cast<size_t>(std::numeric_limits<int>::max()))
    return -1;
  std::vector<FrameOutput> output;
  const int result = impl_->worker_.Call([&] {
    if (!impl_->initialized_) return -1;
    if (impl_->codec_ == VideoCodecType::H265) return impl_->DecodeHevc(*frame, output);
    if (!impl_->fallback_) {
      Av1TemporalUnit av1;
      HRESULT hr = S_OK;
      if (impl_->codec_ == VideoCodecType::AV1) {
        if (!ReadAv1TemporalUnit(frame->Buffer(), frame->Size(), impl_->av1_sequence_, av1))
          return -1;
        if (av1.sequence_changed) {
          impl_->av1_needs_config_ = true;
          impl_->stream_is_10bit_ = impl_->av1_sequence_.high_bitdepth;
          impl_->stream_color_ = VideoColorInfo::FromH273(
              impl_->av1_sequence_.color_range_full,
              impl_->av1_sequence_.color_primaries,
              impl_->av1_sequence_.color_transfer,
              impl_->av1_sequence_.color_matrix,
              impl_->av1_sequence_.high_bitdepth);
        }
        if (!av1.has_picture) return 0;
        if (impl_->av1_needs_config_) {
          if (!av1.key_frame || impl_->av1_sequence_.obu.empty()) return -1;
          hr = impl_->Initialize();
          impl_->av1_needs_config_ = FAILED(hr);
        }
      }
      if (SUCCEEDED(hr)) hr = impl_->SubmitFrame(*frame, output, av1.key_frame);
      if (SUCCEEDED(hr)) return 0;
      LOG_WARN("D3D11VA decoding failed (0x{:08x}); using software decoding",
               static_cast<uint32_t>(hr));
      if (impl_->StartFallback() != 0) return -1;
      // A fresh decoder cannot recover reference frames. Request a key frame
      // through the existing negative Decode() result when switching on a P
      // frame.
      if (impl_->codec_ == VideoCodecType::AV1) {
        if (!av1.has_sequence || !av1.key_frame) return -1;
      } else if (!HasKeySlice(*frame, false)) return -1;
    }
    return impl_->fallback_->Decode(
        std::move(frame), [&](const DecodedFrame* decoded) {
          FrameOutput copy;
          copy.frame = *decoded;
          copy.native = NativeVideoFrameRef(decoded->NativeFrame());
          output.push_back(std::move(copy));
        });
  });
  for (auto& decoded : output) {
    decoded.frame.SetNativeFrame(decoded.native.Get());
    if (callback) callback(&decoded.frame);
  }
  return result;
}

std::string D3D11VideoDecoder::GetDecoderName() const {
  return impl_->worker_.Call([&]() -> std::string {
    if (impl_->fallback_) return impl_->fallback_->GetDecoderName();
    if (impl_->hevc_mode_ == Impl::Mode::SoftwareHevc) {
      if (impl_->output_is_ayuv_) return "Media Foundation (H.265 4:4:4, SW)";
      return impl_->output_is_p010_ ? "Media Foundation (H.265 10-bit, SW)"
                                    : "Media Foundation (H.265, SW)";
    }
    if (impl_->codec_ == VideoCodecType::AV1) {
      return impl_->output_is_p010_ ? "D3D11VA (AV1 10-bit)" : "D3D11VA (AV1)";
    }
    if (impl_->codec_ == VideoCodecType::H265) {
      if (impl_->output_is_ayuv_) return "D3D11VA (H.265 4:4:4)";
      return impl_->output_is_p010_ ? "D3D11VA (H.265 10-bit)" : "D3D11VA (H.265)";
    }
    return "D3D11VA (H.264)";
  });
}
}  // namespace minirtc
