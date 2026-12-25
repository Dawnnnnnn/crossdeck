/*
 * @Author: DI JUNKUN
 * @Date: 2026-11-29
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _D3D11_OPENGL_VIDEO_H_
#define _D3D11_OPENGL_VIDEO_H_

#include <array>
#include <cstdint>
#include <memory>
#include <mutex>

#include "minirtc.h"

namespace crossdesk {

// Serializes multi-call ID3D11DeviceContext pipeline passes (OM/VS/PS/VP/ClearState)
// across D3D11FlipVideoRenderer and D3D11OpenGlVideo when both adopt the same
// hardware decoder ID3D11Device. ID3D11Multithread::SetMultithreadProtected alone
// only guards individual COM calls, not state sequences across calls.
inline std::mutex& SharedD3D11DeviceContextMutex(const void* d3d11_device) {
  static std::array<std::mutex, 64> stripes{};
  const uintptr_t raw = reinterpret_cast<uintptr_t>(d3d11_device);
  const size_t idx =
      static_cast<size_t>((raw >> 4) ^ (raw >> 12) ^ (raw >> 20)) %
      stripes.size();
  return stripes[idx];
}

#ifdef _WIN32
template <typename DeviceT, typename MultithreadT>
class ScopedD3D11DeviceContextLock {
 public:
  explicit ScopedD3D11DeviceContextLock(DeviceT* device) {
    if (!device) return;
    lock_ = std::unique_lock<std::mutex>(SharedD3D11DeviceContextMutex(device));
    MultithreadT* mt = nullptr;
    if (device->QueryInterface(__uuidof(MultithreadT),
                               reinterpret_cast<void**>(&mt)) >= 0 &&
        mt != nullptr) {
      mt_ = mt;
      mt_->Enter();
    }
  }

  ~ScopedD3D11DeviceContextLock() {
    if (mt_) {
      mt_->Leave();
      mt_->Release();
    }
  }

  ScopedD3D11DeviceContextLock(const ScopedD3D11DeviceContextLock&) = delete;
  ScopedD3D11DeviceContextLock& operator=(const ScopedD3D11DeviceContextLock&) =
      delete;

 private:
  std::unique_lock<std::mutex> lock_;
  MultithreadT* mt_ = nullptr;
};
#endif

// Used only with the renderer's WGL context current. Supports both 8-bit NV12
// (via ID3D11VideoProcessor) and 10-bit P010 HDR/SDR (via D3D11 HLSL
// BT.2020 PQ/HLG -> BT.2390 -> BT.709 -> sRGB tone-mapping into BGRA8).
// The returned texture is readable by GL until the next Convert or Reset,
// including on expose/redraw.
class D3D11OpenGlVideo {
 public:
  D3D11OpenGlVideo();
  ~D3D11OpenGlVideo();
  unsigned int Convert(const MiniRtcNativeVideoFrame& frame);
  void Reset();

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace crossdesk

#endif
