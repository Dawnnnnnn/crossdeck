/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-01
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _HDR_CAPTURE_H_
#define _HDR_CAPTURE_H_

#include <Windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <cstdint>

namespace crossdesk {

struct HdrOutputInfo {
  bool is_hdr = false;
  // SDR reference white in scRGB units, where 1.0 corresponds to 80 nits.
  // Zero when the output is SDR.
  float sdr_white_scale = 0.0f;
  // Display luminance capabilities from IDXGIOutput6::GetDesc1 (nits).
  float max_luminance = 0.0f;
  float min_luminance = 0.0f;
  float max_full_frame_luminance = 0.0f;
  // Static HDR10 mastering/CLL values aligned with DXGI_HDR_METADATA_HDR10 and
  // MiniRtcHdrMetadata:
  // - max_cll, max_fall: 1 cd/m^2 (nits); 0 = unspecified.
  // - max_display_mastering_luminance: 1 cd/m^2 (nits); 0 = unspecified.
  // - min_display_mastering_luminance: 0.0001 cd/m^2 (10^-4 nits).
  uint16_t max_cll = 0;
  uint16_t max_fall = 0;
  uint32_t max_display_mastering_luminance = 0;
  uint32_t min_display_mastering_luminance = 0;
};

// Query HDR status, SDR white scale, and static HDR10 luminance metadata.
HdrOutputInfo ReadHdrOutputInfo(IDXGIOutput* output);
HdrOutputInfo ReadHdrOutputInfo(HMONITOR monitor);

// Zero means the output is SDR. Otherwise this is the SDR reference white
// in scRGB units, where 1.0 corresponds to 80 nits.
float ReadHdrWhiteScale(IDXGIOutput* output);
float ReadHdrWhiteScale(HMONITOR monitor);

HRESULT DuplicateDesktopOutput(IDXGIOutput* output, ID3D11Device* device,
                               bool hdr, IDXGIOutputDuplication** duplication);

// One instance per capture device, used on its capture thread. Output is BGRA8
// sRGB, ready for the same cursor, rotation and NV12 paths as an SDR frame.
class HdrToneMapper {
 public:
  HRESULT Convert(ID3D11DeviceContext* context, ID3D11Texture2D* source,
                  float white_scale);
  // Reapply the SDR reference white to the last successfully copied FP16 frame.
  HRESULT Remap(ID3D11DeviceContext* context, float white_scale);
  ID3D11Texture2D* Input() const { return input_.Get(); }
  ID3D11Texture2D* Output() const { return output_.Get(); }

 private:
  HRESULT CreatePipeline(ID3D11Device* device);
  HRESULT CreateTextures(ID3D11Device* device, UINT width, UINT height,
                         bool use_shader);
  HRESULT MapOnCpu(ID3D11DeviceContext* context, float inverse_white);

  Microsoft::WRL::ComPtr<ID3D11VertexShader> vertex_shader_;
  Microsoft::WRL::ComPtr<ID3D11PixelShader> pixel_shader_;
  Microsoft::WRL::ComPtr<ID3D11Buffer> constants_;
  Microsoft::WRL::ComPtr<ID3D11Texture2D> input_, output_;
  Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> input_view_;
  Microsoft::WRL::ComPtr<ID3D11RenderTargetView> output_view_;
  UINT width_ = 0, height_ = 0;
};

}  // namespace crossdesk

#endif
