/*
 * @Author: DI JUNKUN
 * @Date: 2026-11-25
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _DXGI_NV12_FRAMES_H_
#define _DXGI_NV12_FRAMES_H_

#include <algorithm>
#include <cstddef>
#include <cstdint>

namespace crossdesk {
namespace dxgi_color {

// ITU-R BT.709 Full Range (0-255) coefficients matching the HLSL shaders.
inline constexpr float kBt709Kr = 0.2126f;
inline constexpr float kBt709Kg = 0.7152f;
inline constexpr float kBt709Kb = 0.0722f;
inline constexpr float kBt709CbR = -0.114572106f;
inline constexpr float kBt709CbG = -0.385427894f;
inline constexpr float kBt709CbB = 0.5f;
inline constexpr float kBt709CrR = 0.5f;
inline constexpr float kBt709CrG = -0.454152908f;
inline constexpr float kBt709CrB = -0.045847092f;

inline uint8_t ClampByte(int v) {
  return static_cast<uint8_t>((std::max)(0, (std::min)(255, v)));
}

inline uint8_t ClampLimitedY(int v) {
  return static_cast<uint8_t>((std::max)(16, (std::min)(235, v)));
}

inline uint8_t ClampLimitedUv(int v) {
  return static_cast<uint8_t>((std::max)(16, (std::min)(240, v)));
}

inline uint8_t FloatToUnorm8(float v) {
  const float clamped = (std::max)(0.0f, (std::min)(1.0f, v));
  return static_cast<uint8_t>(clamped * 255.0f + 0.5f);
}

inline void RgbToBt709FullYuv8(uint8_t r8, uint8_t g8, uint8_t b8, uint8_t* y,
                                uint8_t* u, uint8_t* v) {
  const float r = static_cast<float>(r8) / 255.0f;
  const float g = static_cast<float>(g8) / 255.0f;
  const float b = static_cast<float>(b8) / 255.0f;
  const float yf = kBt709Kr * r + kBt709Kg * g + kBt709Kb * b;
  const float uf = kBt709CbR * r + kBt709CbG * g + kBt709CbB * b +
                   (128.0f / 255.0f);
  const float vf = kBt709CrR * r + kBt709CrG * g + kBt709CrB * b +
                   (128.0f / 255.0f);
  if (y) *y = FloatToUnorm8(yf);
  if (u) *u = FloatToUnorm8(uf);
  if (v) *v = FloatToUnorm8(vf);
}

// Little-endian DXGI_FORMAT_AYUV / NV_ENC_BUFFER_FORMAT_AYUV layout:
// Byte 0 (bits 0..7) = V, Byte 1 = U, Byte 2 = Y, Byte 3 (bits 24..31) = A.
// Matches writing float4(V, U, Y, 1.0) to a DXGI_FORMAT_R8G8B8A8_UNORM RTV.
inline uint32_t PackAyuvPixel(uint8_t y, uint8_t u, uint8_t v,
                              uint8_t a = 255) {
  return static_cast<uint32_t>(v) | (static_cast<uint32_t>(u) << 8) |
         (static_cast<uint32_t>(y) << 16) | (static_cast<uint32_t>(a) << 24);
}

inline void UnpackAyuvPixel(uint32_t pixel, uint8_t* y, uint8_t* u, uint8_t* v,
                            uint8_t* a = nullptr) {
  if (v) *v = static_cast<uint8_t>(pixel & 0xFFu);
  if (u) *u = static_cast<uint8_t>((pixel >> 8) & 0xFFu);
  if (y) *y = static_cast<uint8_t>((pixel >> 16) & 0xFFu);
  if (a) *a = static_cast<uint8_t>((pixel >> 24) & 0xFFu);
}

// Direct 14-bit fixed-point conversion from BT.709 Full Range (0-255) to
// BT.601 Limited Range (Y: 16-235, UV: 16-240), matching libyuv::ARGBToNV12.
// Positive biases keep numerators strictly non-negative before shifting.
inline uint8_t Bt709FullToBt601LimitedY(int y709, int u709, int v709) {
  const int du = u709 - 128;
  const int dv = v709 - 128;
  const int y_scaled =
      ((14071 * y709 + 1429 * du + 2759 * dv + (64 << 14) + 8192) >> 14) - 64;
  return ClampLimitedY(16 + y_scaled);
}

inline void Bt709FullToBt601LimitedUv(int u709, int v709, uint8_t* u601,
                                      uint8_t* v601) {
  const int du = u709 - 128;
  const int dv = v709 - 128;
  const int u_val = (14246 * du - 1593 * dv + (128 << 14) + 8192) >> 14;
  const int v_val = (-1043 * du + 14153 * dv + (128 << 14) + 8192) >> 14;
  *u601 = ClampLimitedUv(u_val);
  *v601 = ClampLimitedUv(v_val);
}

inline bool ConvertBt709FullNv12ToBt601LimitedNv12(
    const uint8_t* src_y, size_t src_y_pitch, const uint8_t* src_uv,
    size_t src_uv_pitch, uint8_t* dst_nv12, size_t dst_size, uint32_t width,
    uint32_t height) {
  if (!src_y || !src_uv || !dst_nv12 || width == 0 || height == 0 ||
      ((width | height) & 1u) != 0) {
    return false;
  }
  const size_t w = width;
  const size_t h = height;
  if (src_y_pitch < w || src_uv_pitch < w) return false;
  const size_t pixels = w * h;
  if (dst_size < pixels + pixels / 2) return false;

  uint8_t* dst_y = dst_nv12;
  uint8_t* dst_uv = dst_nv12 + pixels;
  for (size_t row = 0; row < h; row += 2) {
    const uint8_t* sy0 = src_y + row * src_y_pitch;
    const uint8_t* sy1 = src_y + (row + 1) * src_y_pitch;
    const uint8_t* suv = src_uv + (row / 2) * src_uv_pitch;
    uint8_t* dy0 = dst_y + row * w;
    uint8_t* dy1 = dst_y + (row + 1) * w;
    uint8_t* duv = dst_uv + (row / 2) * w;
    for (size_t col = 0; col < w; col += 2) {
      const int u709 = suv[col];
      const int v709 = suv[col + 1];
      dy0[col] = Bt709FullToBt601LimitedY(sy0[col], u709, v709);
      dy0[col + 1] = Bt709FullToBt601LimitedY(sy0[col + 1], u709, v709);
      dy1[col] = Bt709FullToBt601LimitedY(sy1[col], u709, v709);
      dy1[col + 1] = Bt709FullToBt601LimitedY(sy1[col + 1], u709, v709);
      Bt709FullToBt601LimitedUv(u709, v709, &duv[col], &duv[col + 1]);
    }
  }
  return true;
}

inline bool ConvertBt709FullAyuvToBt601LimitedNv12(
    const uint8_t* src_ayuv, size_t src_pitch, uint8_t* dst_nv12,
    size_t dst_size, uint32_t width, uint32_t height) {
  if (!src_ayuv || !dst_nv12 || width == 0 || height == 0 ||
      ((width | height) & 1u) != 0) {
    return false;
  }
  const size_t w = width;
  const size_t h = height;
  if (src_pitch < w * 4) return false;
  const size_t pixels = w * h;
  if (dst_size < pixels + pixels / 2) return false;

  uint8_t* dst_y = dst_nv12;
  uint8_t* dst_uv = dst_nv12 + pixels;
  for (size_t row = 0; row < h; row += 2) {
    const uint8_t* s0 = src_ayuv + row * src_pitch;
    const uint8_t* s1 = src_ayuv + (row + 1) * src_pitch;
    uint8_t* dy0 = dst_y + row * w;
    uint8_t* dy1 = dst_y + (row + 1) * w;
    uint8_t* duv = dst_uv + (row / 2) * w;
    for (size_t col = 0; col < w; col += 2) {
      const uint8_t* p00 = s0 + col * 4;
      const uint8_t* p10 = p00 + 4;
      const uint8_t* p01 = s1 + col * 4;
      const uint8_t* p11 = p01 + 4;
      // Packed AYUV byte order: [0]=V, [1]=U, [2]=Y, [3]=A.
      dy0[col] = Bt709FullToBt601LimitedY(p00[2], p00[1], p00[0]);
      dy0[col + 1] = Bt709FullToBt601LimitedY(p10[2], p10[1], p10[0]);
      dy1[col] = Bt709FullToBt601LimitedY(p01[2], p01[1], p01[0]);
      dy1[col + 1] = Bt709FullToBt601LimitedY(p11[2], p11[1], p11[0]);
      const int u_avg = (p00[1] + p10[1] + p01[1] + p11[1] + 2) >> 2;
      const int v_avg = (p00[0] + p10[0] + p01[0] + p11[0] + 2) >> 2;
      Bt709FullToBt601LimitedUv(u_avg, v_avg, &duv[col], &duv[col + 1]);
    }
  }
  return true;
}

}  // namespace dxgi_color
}  // namespace crossdesk

#ifndef CROSSDESK_DXGI_COLOR_MATH_ONLY

#include <d3d11.h>
#include <wrl/client.h>
#include <wrl/implements.h>

#include <array>
#include <atomic>
#include <memory>
#include <mutex>
#include <utility>

#include "minirtc.h"
#include "d3d11_capture_feedback.h"

namespace crossdesk {

struct DxgiNv12Scaler;

class WmfCaptureDemand final : public Microsoft::WRL::RuntimeClass<
    Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, minirtc::D3D11CaptureFeedback> {
 public:
  void STDMETHODCALLTYPE EncoderStarted() override { ++encoders_; retry_after_ = 0; }
  void STDMETHODCALLTYPE EncoderStopped() override { --encoders_; }
  void STDMETHODCALLTYPE RequestCpuFrames() override { retry_after_ = GetTickCount64() + 2000; }
  bool PrefersCpu() const { return !encoders_.load() && retry_after_.load() != 0; }
  bool TryNative();

 private:
  std::atomic<unsigned> encoders_{0};
  std::atomic<ULONGLONG> retry_after_{0};
};

class DxgiNv12Frame {
 public:
  ULONG AddRef() { return ++refs_; }
  ULONG Release();
  const MiniRtcNativeVideoFrame* Descriptor() const { return &frame_; }

 private:
  friend class DxgiNv12Frames;
  bool Init(ID3D11Device* device, ID3D11VideoDevice* video,
            ID3D11VideoProcessorEnumerator* enumerator, UINT width,
            UINT height, ID3D11Device* consumer_device,
            bool bt709_full_range);
  bool InitAyuv444(ID3D11Device* device, UINT width, UINT height,
                   ID3D11Device* consumer_device);
  static const MiniRtcNativeVideoFrame* Scale(void* owner, uint32_t width,
                                              uint32_t height);
  static int Readback(void* owner, uint8_t* destination, size_t size);

  std::atomic<ULONG> refs_{1};
  MiniRtcNativeVideoFrame frame_{};
  bool is_ayuv444_ = false;
  bool bt709_full_range_ = false;
  Microsoft::WRL::ComPtr<ID3D11Texture2D> texture_, staging_;
  Microsoft::WRL::ComPtr<IDXGIKeyedMutex> key_, output_key_;
  Microsoft::WRL::ComPtr<ID3D11VideoProcessorOutputView> output_;
  Microsoft::WRL::ComPtr<ID3D11RenderTargetView> y_target_, uv_target_, ayuv_target_;
  std::mutex readback_mutex_;
  Microsoft::WRL::ComPtr<minirtc::D3D11CaptureFeedback> feedback_;
  std::shared_ptr<std::atomic_uint> readback_failures_;
  std::shared_ptr<DxgiNv12Scaler> scaler_;
};

class DxgiNv12Frames {
 public:
  explicit DxgiNv12Frames(ID3D11Device* device, ID3D11Device* consumer = nullptr,
                          std::shared_ptr<std::atomic_uint> readback_failures =
                              std::make_shared<std::atomic_uint>(0),
                          bool prefer_bt709_full_range = true,
                          bool prefer_ayuv444 = false)
      : readback_failures_(std::move(readback_failures)),
        device_(device),
        consumer_device_(consumer),
        prefer_bt709_full_range_(prefer_bt709_full_range),
        prefer_ayuv444_(prefer_ayuv444) {}
  static std::unique_ptr<DxgiNv12Frames> CreateForCapture(
      ID3D11Device* device, UINT vendor_id,
      Microsoft::WRL::ComPtr<WmfCaptureDemand>& demand,
      ID3D11Device* consumer = nullptr, bool prefer_ayuv444 = false);
  void SetPreferAyuv444(bool enabled);
  bool PreferAyuv444() const { return prefer_ayuv444_; }
  bool IsAyuv444Active() const {
    return prefer_ayuv444_ && !ayuv_disabled_ && ayuv_shader_ != nullptr;
  }
  bool HasAvailableOutput() const;
  bool HasPersistentReadbackFailure() const;
  Microsoft::WRL::ComPtr<DxgiNv12Frame> Convert(ID3D11Texture2D* desktop);
  ID3D11Texture2D* CleanDesktop() const { return source_.Get(); }

 private:
  friend class DxgiNv12Frame;
  friend struct DxgiNv12Scaler;
  Microsoft::WRL::ComPtr<DxgiNv12Frame> Convert(ID3D11Texture2D* texture,
                                                const D3D11_TEXTURE2D_DESC& desc,
                                                UINT width, UINT height);
  Microsoft::WRL::ComPtr<DxgiNv12Frame> ConvertAyuv(
      ID3D11Texture2D* texture, const D3D11_TEXTURE2D_DESC& desc, UINT width,
      UINT height);
  bool Init(const D3D11_TEXTURE2D_DESC& desc, UINT width, UINT height);
  bool InitBgraShaders();
  bool EnsureCopyFallback(const D3D11_TEXTURE2D_DESC& desc);
  void DrawNv12(const DxgiNv12Frame& slot, ID3D11ShaderResourceView* bgra_view);
  void DrawAyuv(const DxgiNv12Frame& slot, ID3D11ShaderResourceView* bgra_view);
  HRESULT ProcessFrame(ID3D11Texture2D* texture, const D3D11_TEXTURE2D_DESC& desc,
                       const DxgiNv12Frame& slot);
  HRESULT ProcessAyuvFrame(ID3D11Texture2D* texture,
                           const D3D11_TEXTURE2D_DESC& desc,
                           const DxgiNv12Frame& slot);
  // Scaled and retained textures report to the capture pool that produced them.
  std::shared_ptr<std::atomic_uint> readback_failures_;
  std::shared_ptr<DxgiNv12Scaler> scaler_;
  UINT source_width_ = 0, source_height_ = 0;
  Microsoft::WRL::ComPtr<ID3D11Device> device_, consumer_device_;
  Microsoft::WRL::ComPtr<ID3D11DeviceContext> context_;
  Microsoft::WRL::ComPtr<ID3D11VideoDevice> video_;
  Microsoft::WRL::ComPtr<ID3D11VideoContext> video_context_;
  Microsoft::WRL::ComPtr<ID3D11VideoProcessorEnumerator> enumerator_;
  Microsoft::WRL::ComPtr<ID3D11VideoProcessor> processor_;
  Microsoft::WRL::ComPtr<ID3D11Texture2D> source_;
  Microsoft::WRL::ComPtr<ID3D11VideoProcessorInputView> input_;
  Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> bgra_view_;
  Microsoft::WRL::ComPtr<ID3D11VertexShader> vertex_shader_;
  Microsoft::WRL::ComPtr<ID3D11PixelShader> y_shader_, uv_shader_, ayuv_shader_;
  std::array<Microsoft::WRL::ComPtr<DxgiNv12Frame>, 3> slots_;
  std::array<Microsoft::WRL::ComPtr<DxgiNv12Frame>, 3> ayuv_slots_;
  bool prefer_bt709_full_range_ = true;
  bool prefer_ayuv444_ = false;
  bool ayuv_disabled_ = false;
  bool ayuv_logged_ = false;
  bool direct_input_supported_ = true;
  bool direct_input_logged_ = false;
  bool disabled_ = false;
};

}  // namespace crossdesk
#endif  // CROSSDESK_DXGI_COLOR_MATH_ONLY
#endif
