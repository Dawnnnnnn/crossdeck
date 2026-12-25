#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace minirtc {

// Expand packed 8-bit NV12 into DXGI_FORMAT_AYUV / NV_ENC_BUFFER_FORMAT_AYUV
// (little-endian word 0xAAYYUUVV -> byte order V, U, Y, A).
// Pair horizontally adjacent luma samples per shared UV chroma sample and write
// 32-bit words via memcpy to halve UV loads and allow auto-vectorization.
void ConvertNv12ToAyuv(const uint8_t* nv12, uint32_t width, uint32_t height,
                       std::vector<uint8_t>& out) {
  if (!nv12 || width == 0u || height == 0u) {
    out.clear();
    return;
  }
  const size_t stride = static_cast<size_t>(width);
  out.resize(stride * static_cast<size_t>(height) * 4u);
  const uint8_t* y_plane = nv12;
  const uint8_t* uv_plane = nv12 + stride * static_cast<size_t>(height);
  const uint32_t width_even = width & ~1u;
  for (uint32_t row = 0u; row < height; ++row) {
    const uint8_t* y_row = y_plane + static_cast<size_t>(row) * stride;
    const uint8_t* uv_row =
        uv_plane + static_cast<size_t>(row >> 1u) * stride;
    uint8_t* dst = out.data() + static_cast<size_t>(row) * stride * 4u;
    for (uint32_t col = 0u; col < width_even; col += 2u) {
      const uint32_t u = uv_row[col];
      const uint32_t v = uv_row[col + 1u];
      const uint32_t uv_alpha = 0xFF000000u | (u << 8u) | v;
      const uint32_t pair[2] = {
          uv_alpha | (static_cast<uint32_t>(y_row[col]) << 16u),
          uv_alpha | (static_cast<uint32_t>(y_row[col + 1u]) << 16u),
      };
      std::memcpy(dst, pair, sizeof(pair));
      dst += 8;
    }
    if (width_even < width) {
      const uint32_t u = width_even >= 2u
                             ? static_cast<uint32_t>(uv_row[width_even - 2u])
                             : 0x80u;
      const uint32_t v = width_even >= 2u
                             ? static_cast<uint32_t>(uv_row[width_even - 1u])
                             : 0x80u;
      const uint32_t pixel =
          0xFF000000u | (static_cast<uint32_t>(y_row[width_even]) << 16u) |
          (u << 8u) | v;
      std::memcpy(dst, &pixel, sizeof(pixel));
    }
  }
}

}  // namespace minirtc

#ifdef _WIN32
#include "nv_encoder_d3d11.h"

#include <dxgi1_2.h>

#include "../../shared/sdr_color.h"
#include "log.h"

namespace minirtc {
using Microsoft::WRL::ComPtr;

namespace {

// Convert 8-bit SDR NV12 into 10-bit MSB-aligned P010 mapped to BT.2020 + PQ
// ST.2084 at 203-nit SDR reference white (never raw << 8 promotion).
bool ConvertSdrNv12ToP010Hdr(const uint8_t* nv12, uint32_t width,
                             uint32_t height, const SdrColor& src_sdr,
                             bool dst_full_range, std::vector<uint16_t>& out) {
  const size_t y_samples = static_cast<size_t>(width) * static_cast<size_t>(height);
  const size_t sample_count = y_samples * 3u / 2u;
  out.resize(sample_count);
  return ConvertSdrNv12ToHdr10P010(
      nv12, width, nv12 + y_samples, width, static_cast<int>(width),
      static_cast<int>(height), src_sdr, dst_full_range, out.data(),
      static_cast<size_t>(width) * 2u, out.data() + y_samples,
      static_cast<size_t>(width) * 2u);
}

MiniRtcNativeVideoFrameType ExpectedFrameType(NV_ENC_BUFFER_FORMAT format) {
  if (format == NV_ENC_BUFFER_FORMAT_AYUV) {
    return MiniRtcNativeVideoFrameD3D11Ayuv444;
  }
  if (format == NV_ENC_BUFFER_FORMAT_YUV420_10BIT) {
    return MiniRtcNativeVideoFrameD3D11P010;
  }
  return MiniRtcNativeVideoFrameD3D11Nv12;
}

DXGI_FORMAT ExpectedDxgiFormat(NV_ENC_BUFFER_FORMAT format) {
  if (format == NV_ENC_BUFFER_FORMAT_AYUV) {
    return DXGI_FORMAT_AYUV;
  }
  if (format == NV_ENC_BUFFER_FORMAT_YUV420_10BIT) {
    return DXGI_FORMAT_P010;
  }
  return DXGI_FORMAT_NV12;
}

const char* FormatLabel(NV_ENC_BUFFER_FORMAT format) {
  if (format == NV_ENC_BUFFER_FORMAT_AYUV) return "AYUV 4:4:4";
  if (format == NV_ENC_BUFFER_FORMAT_YUV420_10BIT) return "P010 10-bit";
  return "NV12";
}

}  // namespace

std::unique_ptr<NvEncoderD3D11> NvEncoderD3D11::Create(
    uint32_t width, uint32_t height, NV_ENC_BUFFER_FORMAT format) {
  ComPtr<IDXGIFactory1> factory;
  if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return {};
  ComPtr<IDXGIAdapter1> adapter;
  for (UINT i = 0;
       factory->EnumAdapters1(i, adapter.ReleaseAndGetAddressOf()) == S_OK;
       ++i) {
    DXGI_ADAPTER_DESC1 desc{};
    if (FAILED(adapter->GetDesc1(&desc)) || desc.VendorId != 0x10de ||
        (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE))
      continue;
    ComPtr<ID3D11Device> device;
    if (SUCCEEDED(D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN,
                                    nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                    nullptr, 0, D3D11_SDK_VERSION, &device,
                                    nullptr, nullptr)))
      return std::unique_ptr<NvEncoderD3D11>(
          new NvEncoderD3D11(device.Get(), width, height, format));
  }
  return {};
}

NvEncoderD3D11::NvEncoderD3D11(ID3D11Device* device, uint32_t width,
                               uint32_t height, NV_ENC_BUFFER_FORMAT format)
    : NvEncoder(NV_ENC_DEVICE_TYPE_DIRECTX, device, width, height, format, 0,
                false),
      device_(device) {
  device_->GetImmediateContext(&context_);
}

void NvEncoderD3D11::AllocateInputBuffers(int32_t count) {
  // With no lookahead, B-frames or extra output delay, EncodeFrame waits for
  // the bitstream and unmaps this input before its owner releases the mutex.
  if (count != 1)
    NVENC_THROW_ERROR("Direct texture input requires synchronous output",
                      NV_ENC_ERR_UNSUPPORTED_PARAM);
  m_vRegisteredResources.resize(1);
}

void NvEncoderD3D11::Clear(Input& input) {
  if (input.registered)
    m_nvenc.nvEncUnregisterResource(m_hEncoder, input.registered);
  input = {};
}

void NvEncoderD3D11::ReleaseInputBuffers() {
  // The registration in the active slot is borrowed from one of our entries.
  m_vRegisteredResources.clear();
  UnregisterInputResources();
  Finish();
  for (auto& input : shared_) Clear(input);
  Clear(upload_);
}

NvEncoderD3D11::Input* NvEncoderD3D11::OpenShared(
    const MiniRtcNativeVideoFrame& frame) {
  const NV_ENC_BUFFER_FORMAT fmt = GetPixelFormat();
  const MiniRtcNativeVideoFrameType expected_type = ExpectedFrameType(fmt);
  if (frame.type != expected_type) return nullptr;

  ID3D11Texture2D* source = nullptr;
  void* shared_handle = nullptr;
  if (fmt == NV_ENC_BUFFER_FORMAT_AYUV) {
    source = static_cast<ID3D11Texture2D*>(frame.payload.d3d11_ayuv444.texture);
    shared_handle = frame.payload.d3d11_ayuv444.shared_handle;
  } else if (fmt == NV_ENC_BUFFER_FORMAT_YUV420_10BIT) {
    source = static_cast<ID3D11Texture2D*>(frame.payload.d3d11_p010.texture);
    shared_handle = frame.payload.d3d11_p010.shared_handle;
  } else {
    source = static_cast<ID3D11Texture2D*>(frame.payload.d3d11_nv12.texture);
    shared_handle = frame.payload.d3d11_nv12.shared_handle;
  }
  for (auto& input : shared_) {
    if (input.source.Get() == source)
      return input.registered ? &input : nullptr;
  }
  auto& input = shared_[next_];
  next_ = (next_ + 1) % shared_.size();
  Clear(input);
  input.source = source;
  if (FAILED(device_->OpenSharedResource(shared_handle,
                                         IID_PPV_ARGS(&input.texture))) ||
      FAILED(input.texture.As(&input.mutex)))
    return nullptr;
  D3D11_TEXTURE2D_DESC desc{};
  input.texture->GetDesc(&desc);
  const DXGI_FORMAT expected_dxgi = ExpectedDxgiFormat(fmt);
  if (desc.Format != expected_dxgi || desc.Width != frame.width ||
      desc.Height != frame.height || desc.ArraySize != 1 || desc.MipLevels != 1)
    return nullptr;
  try {
    input.registered = RegisterResource(
        input.texture.Get(), NV_ENC_INPUT_RESOURCE_TYPE_DIRECTX, desc.Width,
        desc.Height, 0, fmt);
  } catch (const NVENCException& e) {
    LOG_WARN("NVENC shared texture registration failed: {}", e.what());
    return nullptr;
  }
  return &input;
}

bool NvEncoderD3D11::Prepare(const RawFrame& frame, bool hdr_full_range) {
  const NV_ENC_BUFFER_FORMAT fmt = GetPixelFormat();
  const MiniRtcNativeVideoFrameType expected_type = ExpectedFrameType(fmt);
  const auto* native = frame.NativeFrame();
  if (native && native->type == expected_type) {
    auto* input = OpenShared(*native);
    if (input) {
      const HRESULT acquired = input->mutex->AcquireSync(0, 100);
      if (acquired != S_OK) {
        if (FAILED(device_->GetDeviceRemovedReason()))
          NVENC_THROW_ERROR("NVENC input device was removed", NV_ENC_ERR_DEVICE_NOT_EXIST);
        return false;
      }
      acquired_ = input->mutex;
      m_vRegisteredResources[0] = input->registered;
      if (!shared_logged_) {
        LOG_INFO("NVENC consuming shared DXGI {} textures directly ({}x{})",
                 FormatLabel(fmt), frame.Width(), frame.Height());
        shared_logged_ = true;
      }
      return true;
    }
  }
  if (shared_logged_) {
    LOG_INFO("NVENC switching to CPU {} upload input ({}x{})",
             FormatLabel(fmt), frame.Width(), frame.Height());
    shared_logged_ = false;
  }
  return Upload(frame, hdr_full_range);
}

bool NvEncoderD3D11::Upload(const RawFrame& frame, bool hdr_full_range) {
  const auto w = frame.Width(), h = frame.Height();
  const NV_ENC_BUFFER_FORMAT fmt = GetPixelFormat();
  const DXGI_FORMAT expected_dxgi = ExpectedDxgiFormat(fmt);
  D3D11_TEXTURE2D_DESC desc{};
  if (upload_.texture) upload_.texture->GetDesc(&desc);
  if (!upload_.registered || w != desc.Width || h != desc.Height ||
      desc.Format != expected_dxgi) {
    Clear(upload_);
    desc = {};
    desc.Width = w;
    desc.Height = h;
    desc.Format = expected_dxgi;
    desc.ArraySize = desc.MipLevels = desc.SampleDesc.Count = 1;
    if (FAILED(device_->CreateTexture2D(&desc, nullptr, &upload_.texture)))
      NVENC_THROW_ERROR("NVENC upload texture allocation failed", NV_ENC_ERR_OUT_OF_MEMORY);
    upload_.registered = RegisterResource(upload_.texture.Get(),
                                          NV_ENC_INPUT_RESOURCE_TYPE_DIRECTX, w,
                                          h, 0, fmt);
  }
  const uint8_t* pixels = frame.Buffer();
  const auto* native = frame.NativeFrame();
  if (native) {
    const auto& cpu = native->payload.cpu_nv12;
    if (native->type == MiniRtcNativeVideoFrameCpuNv12 && cpu.y_stride == w &&
        cpu.uv_stride == w && cpu.uv_plane == cpu.y_plane + size_t(w) * h) {
      pixels = cpu.y_plane;
    } else {
      scratch_.resize(size_t(w) * h * 3 / 2);
      if (native->copy_to_nv12(native->owner, scratch_.data(),
                               scratch_.size()) != 0)
        return false;
      pixels = scratch_.data();
    }
  }
  if (!pixels) return false;
  if (fmt == NV_ENC_BUFFER_FORMAT_AYUV) {
    ConvertNv12ToAyuv(pixels, w, h, ayuv_scratch_);
    context_->UpdateSubresource(upload_.texture.Get(), 0, nullptr,
                                ayuv_scratch_.data(), w * 4u, 0);
  } else if (fmt == NV_ENC_BUFFER_FORMAT_YUV420_10BIT) {
    // Native copy_to_nv12 normalizes to BT.601 limited; direct CpuNv12 carries
    // its own SDR metadata.
    const bool used_copy_to_nv12 = (pixels == scratch_.data());
    const SdrColor src_sdr =
        used_copy_to_nv12 ? SdrColor{} : GetNativeVideoFrameColor(native);
    if (!ConvertSdrNv12ToP010Hdr(pixels, w, h, src_sdr, hdr_full_range,
                                 p010_scratch_)) {
      return false;
    }
    context_->UpdateSubresource(upload_.texture.Get(), 0, nullptr,
                                p010_scratch_.data(), w * 2u, 0);
  } else {
    context_->UpdateSubresource(upload_.texture.Get(), 0, nullptr, pixels, w,
                                0);
  }
  m_vRegisteredResources[0] = upload_.registered;
  return true;
}

void NvEncoderD3D11::Finish() {
  if (acquired_) {
    acquired_->ReleaseSync(0);
    acquired_.Reset();
  }
}
}  // namespace minirtc
#endif
