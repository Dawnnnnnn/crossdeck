#include "screen_capturer_gdi.h"

#include <d3d10_1.h>
#include <dxgi1_2.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include <display_stream_id.h>
#include "bgra_to_nv12_bt709.h"
#include "capture_frame_pacer.h"
#include "capture_timing_guard.h"
#include "capture_dib.h"
#include "captured_cursor_state.h"
#include "cursor_draw.h"
#include "display_label.h"
#include "dxgi_nv12_frames.h"
#include "libyuv.h"
#include "rd_log.h"
#include "windows_thread_dpi.h"
#include "../privacy/privacy_display_off.h"

namespace crossdesk {
namespace {
using Microsoft::WRL::ComPtr;

bool CopyDesktop(HDC target, HDC screen, const DisplayInfo& display, int width,
                 int height, bool show_cursor, bool& cursor_embedded) {
  // CAPTUREBLT briefly hides the host's hardware cursor on each desktop copy.
  if (!BitBlt(target, 0, 0, width, height, screen, display.left, display.top,
              SRCCOPY))
    return false;
  CURSORINFO cursor{sizeof(CURSORINFO)};
  cursor_embedded = show_cursor && GetCursorInfo(&cursor) &&
                    DrawCursorInCapture(target, cursor, display.left, display.top,
                                        width, height);
  return GdiFlush() != FALSE;
}

class GdiGpuSurface {
 public:
  static std::unique_ptr<GdiGpuSurface> Create(int width, int height) {
    // The privacy fallback must not reintroduce shared D3D11 textures via
    // the GDI destination. Use the DIB and CPU NV12 conversion instead.
    if (GetWindowsPrivacyOutputState() != PrivacyOutputState::inactive)
      return nullptr;

    // GDI reads from the virtual desktop DC. D3D is only the destination, so
    // this also works when the selected monitor has no duplicable DXGI output.
    ComPtr<ID3D11Device> device;
    constexpr UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT |
                           D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                 flags, nullptr, 0, D3D11_SDK_VERSION, &device,
                                 nullptr, nullptr)))
      return nullptr;
    ComPtr<IDXGIDevice> dxgi;
    ComPtr<IDXGIAdapter> adapter;
    DXGI_ADAPTER_DESC adapter_desc{};
    if (FAILED(device.As(&dxgi)) || FAILED(dxgi->GetAdapter(&adapter)) ||
        FAILED(adapter->GetDesc(&adapter_desc)))
      return nullptr;

    // GetDC holds the capture device during the desktop blit. Give the
    // asynchronous encoder a separate device on the same adapter so it can
    // consume the previous shared NV12 slot while GDI fills the next frame.
    ComPtr<ID3D11Device> consumer;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<ID3D10Multithread> multithread;
    if (FAILED(D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                                 flags, nullptr, 0, D3D11_SDK_VERSION, &consumer,
                                 nullptr, &context)) ||
        FAILED(context.As(&multithread)))
      return nullptr;
    multithread->SetMultithreadProtected(TRUE);
    auto gpu = std::make_unique<GdiGpuSurface>();
    gpu->frames_ = DxgiNv12Frames::CreateForCapture(
        device.Get(), adapter_desc.VendorId, gpu->demand_, consumer.Get());
    if (!gpu->frames_) return nullptr;
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET;
    desc.MiscFlags = D3D11_RESOURCE_MISC_GDI_COMPATIBLE;
    if (FAILED(device->CreateTexture2D(&desc, nullptr, &gpu->texture_)) ||
        FAILED(gpu->texture_.As(&gpu->surface_)))
      return nullptr;
    LOG_INFO("GDI: prepared {}x{} GPU capture surface on '{}'", width, height,
             WideToUtf8(adapter_desc.Description));
    return gpu;
  }

  ComPtr<DxgiNv12Frame> Capture(HDC screen, const DisplayInfo& display,
                                int width, int height, bool show_cursor,
                                bool& cursor_embedded) {
    if (!surface_ || !frames_->HasAvailableOutput() ||
        (demand_ && !demand_->TryNative()))
      return {};
    HDC dc = nullptr;
    HRESULT hr = surface_->GetDC(TRUE, &dc);
    bool copied = false;
    if (SUCCEEDED(hr)) {
      copied = CopyDesktop(dc, screen, display, width, height, show_cursor,
                           cursor_embedded);
      hr = surface_->ReleaseDC(nullptr);
    }
    if (FAILED(hr) || !copied) {
      LOG_WARN("GDI: GPU surface capture failed on '{}', using CPU NV12", display.name);
      surface_.Reset();
      return {};
    }
    return frames_->Convert(texture_.Get());
  }

 private:
  ComPtr<ID3D11Texture2D> texture_;
  ComPtr<IDXGISurface1> surface_;
  ComPtr<WmfCaptureDemand> demand_;
  std::unique_ptr<DxgiNv12Frames> frames_;
};

// Reusable ref-counted CPU NV12 frame slots for GDI fallback. Writing
// libyuv::ARGBToNV12 directly into a pooled MiniRtcNativeVideoFrameCpuNv12
// avoids an extra full-frame 5.5MB memcpy inside ScreenCapturerWin.
class GdiCpuNv12Frame;

class GdiCpuNv12Pool final
    : public std::enable_shared_from_this<GdiCpuNv12Pool> {
 public:
  static std::shared_ptr<GdiCpuNv12Pool> Create(size_t max_cached_buffers = 4) {
    return std::shared_ptr<GdiCpuNv12Pool>(
        new GdiCpuNv12Pool(max_cached_buffers));
  }

  GdiCpuNv12Frame* Acquire(uint32_t width, uint32_t height);

  void Clear() {
    std::vector<std::vector<uint8_t>> discarded;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      discarded.swap(free_buffers_);
    }
  }

 private:
  explicit GdiCpuNv12Pool(size_t max_cached_buffers)
      : max_cached_buffers_(max_cached_buffers) {}

  void Recycle(std::vector<uint8_t> storage) {
    if (max_cached_buffers_ == 0 || storage.empty()) return;
    std::lock_guard<std::mutex> lock(mutex_);
    if (free_buffers_.size() < max_cached_buffers_) {
      free_buffers_.push_back(std::move(storage));
      return;
    }
    auto smallest = std::min_element(
        free_buffers_.begin(), free_buffers_.end(),
        [](const auto& lhs, const auto& rhs) {
          return lhs.capacity() < rhs.capacity();
        });
    if (smallest != free_buffers_.end() &&
        smallest->capacity() < storage.capacity()) {
      *smallest = std::move(storage);
    }
  }

  friend class GdiCpuNv12Frame;

  const size_t max_cached_buffers_;
  std::mutex mutex_;
  std::vector<std::vector<uint8_t>> free_buffers_;
};

class GdiCpuNv12Frame final {
 public:
  uint8_t* YPlane() { return storage_.data(); }
  uint8_t* UvPlane() {
    return storage_.data() + static_cast<size_t>(width_) * height_;
  }
  const MiniRtcNativeVideoFrame* Descriptor() const { return &descriptor_; }
  size_t Size() const { return storage_.size(); }

  void AddRef() { references_.fetch_add(1, std::memory_order_relaxed); }
  void Release() {
    if (references_.fetch_sub(1, std::memory_order_acq_rel) == 1) {
      delete this;
    }
  }

 private:
  friend class GdiCpuNv12Pool;

  GdiCpuNv12Frame(std::shared_ptr<GdiCpuNv12Pool> pool,
                  std::vector<uint8_t> storage, uint32_t width,
                  uint32_t height)
      : pool_(std::move(pool)),
        storage_(std::move(storage)),
        width_(width),
        height_(height) {
    descriptor_.struct_size = static_cast<uint32_t>(sizeof(descriptor_));
    descriptor_.type = MiniRtcNativeVideoFrameCpuNv12;
    descriptor_.width = width_;
    descriptor_.height = height_;
    descriptor_.payload.cpu_nv12 = {
        storage_.data(),
        storage_.data() + static_cast<size_t>(width_) * height_, width_,
        width_};
    descriptor_.owner = this;
    descriptor_.retain = &RetainOwner;
    descriptor_.release = &ReleaseOwner;
    descriptor_.copy_to_nv12 = &CopyToNv12;
    descriptor_.color_matrix = MiniRtcColorMatrixBt709;
    descriptor_.color_range = MiniRtcColorRangeFull;
    descriptor_.color_transfer = MiniRtcColorTransferSdr;
    descriptor_.bit_depth = MiniRtcVideoBitDepth8;
  }

  ~GdiCpuNv12Frame() {
    if (pool_) {
      pool_->Recycle(std::move(storage_));
    }
  }

  static void RetainOwner(void* owner) {
    static_cast<GdiCpuNv12Frame*>(owner)->AddRef();
  }
  static void ReleaseOwner(void* owner) {
    static_cast<GdiCpuNv12Frame*>(owner)->Release();
  }
  static int CopyToNv12(void* owner, uint8_t* destination,
                        size_t destination_size) {
    auto* frame = static_cast<GdiCpuNv12Frame*>(owner);
    if (!frame || !destination || destination_size < frame->Size()) {
      return -1;
    }
    std::memcpy(destination, frame->storage_.data(), frame->Size());
    return 0;
  }

  std::atomic<uint32_t> references_{1};
  std::shared_ptr<GdiCpuNv12Pool> pool_;
  std::vector<uint8_t> storage_;
  uint32_t width_ = 0;
  uint32_t height_ = 0;
  MiniRtcNativeVideoFrame descriptor_{};
};

GdiCpuNv12Frame* GdiCpuNv12Pool::Acquire(uint32_t width, uint32_t height) {
  if (width == 0 || height == 0 || ((width | height) & 1U) != 0 ||
      static_cast<size_t>(width) >
          (std::numeric_limits<size_t>::max)() / height) {
    return nullptr;
  }
  const size_t pixels = static_cast<size_t>(width) * height;
  if (pixels > (std::numeric_limits<size_t>::max)() / 3U * 2U) {
    return nullptr;
  }
  const size_t required_size = pixels * 3U / 2U;

  std::vector<uint8_t> storage;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    auto best = free_buffers_.end();
    for (auto it = free_buffers_.begin(); it != free_buffers_.end(); ++it) {
      if (it->capacity() < required_size) continue;
      if (best == free_buffers_.end() || it->capacity() < best->capacity()) {
        best = it;
      }
    }
    if (best == free_buffers_.end() && !free_buffers_.empty()) {
      best = std::max_element(
          free_buffers_.begin(), free_buffers_.end(),
          [](const auto& lhs, const auto& rhs) {
            return lhs.capacity() < rhs.capacity();
          });
    }
    if (best != free_buffers_.end()) {
      storage = std::move(*best);
      free_buffers_.erase(best);
    }
  }

  try {
    storage.resize(required_size);
    return new GdiCpuNv12Frame(shared_from_this(), std::move(storage), width,
                               height);
  } catch (...) {
    return nullptr;
  }
}
}  // namespace

ScreenCapturerGdi::ScreenCapturerGdi(const std::atomic<int>* live_frame_rate)
    : live_frame_rate_(live_frame_rate) {}
ScreenCapturerGdi::~ScreenCapturerGdi() {
  Stop();
  Destroy();
}

BOOL CALLBACK ScreenCapturerGdi::EnumMonitorProc(HMONITOR hMonitor, HDC, LPRECT,
                                                 LPARAM data) {
  auto displays = reinterpret_cast<std::vector<DisplayInfo>*>(data);
  MONITORINFOEX mi{};
  mi.cbSize = sizeof(MONITORINFOEX);
  if (GetMonitorInfo(hMonitor, &mi)) {
    std::string name = GetDisplayLabel(mi.szDevice);
    bool is_primary = (mi.dwFlags & MONITORINFOF_PRIMARY) ? true : false;
    DisplayInfo info((void*)hMonitor, name, is_primary, mi.rcMonitor.left,
                     mi.rcMonitor.top, mi.rcMonitor.right, mi.rcMonitor.bottom);
    if (is_primary)
      displays->insert(displays->begin(), info);
    else
      displays->push_back(info);
  }
  return TRUE;
}

std::vector<DisplayInfo> ScreenCapturerGdi::EnumerateDisplays() {
  std::vector<DisplayInfo> displays;
  if (!EnumDisplayMonitors(nullptr, nullptr, EnumMonitorProc,
                           reinterpret_cast<LPARAM>(&displays)))
    displays.clear();
  return displays;
}

bool ScreenCapturerGdi::RefreshDisplayBounds(std::vector<DisplayInfo>& slots) {
  const auto current = EnumerateDisplays();
  bool changed = false;
  // Keep each negotiated DisplayN on its device even if the primary changes
  // or Windows replaces HMONITOR during a mode switch.
  for (auto& slot : slots) {
    const auto found = std::find_if(current.begin(), current.end(),
        [&](const DisplayInfo& display) { return display.name == slot.name; });
    const DisplayInfo next = found != current.end() ? *found
        : DisplayInfo(nullptr, slot.name, false, 0, 0, 0, 0);
    if (next == slot) continue;
    slot = next;
    changed = true;
  }
  // Detect hot-plugged monitors absent from the previous display set.
  for (const auto& display : current) {
    const bool exists = std::any_of(
        slots.begin(), slots.end(),
        [&](const DisplayInfo& slot) { return slot.name == display.name; });
    if (!exists) {
      slots.push_back(display);
      changed = true;
    }
  }
  if (changed) {
    std::lock_guard lock(displays_mutex_);
    display_info_list_ = slots;
    const int idx = monitor_index_.load(std::memory_order_relaxed);
    const bool active_valid =
        idx >= 0 && idx < static_cast<int>(display_info_list_.size()) &&
        display_info_list_[idx].handle != nullptr;
    if (!active_valid) {
      for (int i = 0; i < static_cast<int>(display_info_list_.size()); ++i) {
        if (display_info_list_[i].handle != nullptr) {
          monitor_index_.store(i, std::memory_order_relaxed);
          break;
        }
      }
    }
  }
  return changed;
}

int ScreenCapturerGdi::Init(const int fps, cb_desktop_data cb) {
  fps_ = fps;
  callback_ = cb;
  if (!callback_) {
    LOG_ERROR("GDI: callback is null");
    return -1;
  }
  ScopedWindowsPhysicalCoordinates physical_coordinates;
  std::lock_guard lock(displays_mutex_);
  display_info_list_ = EnumerateDisplays();
  if (display_info_list_.empty()) {
    LOG_ERROR("GDI: no displays found");
    return -2;
  }
  monitor_index_ = 0;
  initial_monitor_index_ = monitor_index_;
  return 0;
}

int ScreenCapturerGdi::Destroy() {
  Stop();
  if (nv12_frame_) {
    delete[] nv12_frame_;
    nv12_frame_ = nullptr;
    nv12_width_ = 0;
    nv12_height_ = 0;
  }
  return 0;
}

int ScreenCapturerGdi::Start(bool show_cursor) {
  if (running_) return 0;
  show_cursor_ = show_cursor;
  paused_ = false;
  running_ = true;
  thread_ = std::thread([this]() { CaptureLoop(); });
  return 0;
}

int ScreenCapturerGdi::Stop() {
  if (running_) {
    running_ = false;
    if (thread_.joinable()) thread_.join();
  }
  if (nv12_frame_) {
    delete[] nv12_frame_;
    nv12_frame_ = nullptr;
    nv12_width_ = 0;
    nv12_height_ = 0;
  }
  return 0;
}

int ScreenCapturerGdi::Pause(int monitor_index) {
  paused_ = true;
  return 0;
}

int ScreenCapturerGdi::Resume(int monitor_index) {
  paused_ = false;
  return 0;
}

int ScreenCapturerGdi::SwitchTo(int monitor_index) {
  std::lock_guard lock(displays_mutex_);
  if (monitor_index < 0 || monitor_index >= (int)display_info_list_.size()) {
    LOG_ERROR("GDI: invalid monitor index {}", monitor_index);
    return -1;
  }
  monitor_index_ = monitor_index;
  LOG_INFO("GDI: switched to monitor {}:{}", monitor_index_.load(),
           display_info_list_[monitor_index_].name);
  return 0;
}

int ScreenCapturerGdi::ResetToInitialMonitor() {
  return SwitchTo(initial_monitor_index_);
}

void ScreenCapturerGdi::CaptureLoop() {
  TimerPeriodGuard timer_period;
  ScopedThreadPriority thread_priority(THREAD_PRIORITY_ABOVE_NORMAL);
  ScopedWindowsPhysicalCoordinates physical_coordinates;
  CaptureFramePacer pacer;
  CaptureFramePacer::Clock::time_point last_sample{};
  CaptureFramePacer::Clock::time_point next_display_check{};
  auto displays = GetDisplayInfoList();
  CaptureDib surface;
  std::unique_ptr<GdiGpuSurface> gpu;
  auto cpu_pool = GdiCpuNv12Pool::Create();
  const auto release_cpu = [](GdiCpuNv12Frame* frame) {
    if (frame) frame->Release();
  };
  int gpu_monitor = -1;
  HDC screen_dc = nullptr;
  bool dc_error_logged = false;
  bool capture_error_logged = false;
  while (running_) {
    if (paused_) {
      last_sample = {};
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
      continue;
    }
    const int fps = live_frame_rate_ ? live_frame_rate_->load(std::memory_order_relaxed) : fps_;
    if (last_sample != CaptureFramePacer::Clock::time_point{})
      pacer.Wait(last_sample, fps);
    if (!running_ || paused_) continue;
    last_sample = CaptureFramePacer::Clock::now();
    if (last_sample >= next_display_check) {
      next_display_check = last_sample + std::chrono::milliseconds(500);
      if (RefreshDisplayBounds(displays)) {
        if (screen_dc) ReleaseDC(nullptr, screen_dc);
        screen_dc = nullptr;
        surface.Reset();
        gpu.reset();
        gpu_monitor = -1;
        callback_(nullptr, kDisplayTopologyChanged, 0, 0, "", nullptr);
      }
    }
    if (!screen_dc) screen_dc = GetDC(nullptr);
    if (!screen_dc) {
      // The screen DC can be unavailable during a desktop switch; retry so
      // capture resumes once the desktop is reachable again.
      if (!dc_error_logged) {
        LOG_WARN("GDI: GetDC(nullptr) failed, error={}; retrying",
                 GetLastError());
        dc_error_logged = true;
      }
      continue;
    }
    dc_error_logged = false;

    int idx = monitor_index_.load();
    if (idx < 0 || idx >= static_cast<int>(displays.size())) {
      LOG_ERROR("GDI: CaptureLoop invalid monitor_index {} (list size {})",
                idx, displays.size());
      continue;
    }
    const auto& di = displays[idx];
    int width = di.width & ~1;
    int height = di.height & ~1;
    if (width <= 0 || height <= 0) {
      continue;
    }

    // BitBlt reads from the entire virtual desktop. A stale rectangle could
    // include an adjacent monitor between topology checks.
    MONITORINFO monitor{sizeof(monitor)};
    const RECT bounds{di.left, di.top, di.right, di.bottom};
    if (!GetMonitorInfoW(static_cast<HMONITOR>(di.handle), &monitor) ||
        !EqualRect(&monitor.rcMonitor, &bounds)) {
      next_display_check = {};
      continue;
    }

    if (gpu_monitor != idx) {
      gpu = GdiGpuSurface::Create(width, height);
      gpu_monitor = idx;
    }
    const bool show_cursor = show_cursor_.load(std::memory_order_relaxed);
    bool cursor_embedded = false;
    ComPtr<DxgiNv12Frame> native;
    if (gpu)
      native = gpu->Capture(screen_dc, di, width, height, show_cursor,
                            cursor_embedded);
    const int nv12_size = width * height * 3 / 2;
    std::unique_ptr<GdiCpuNv12Frame, decltype(release_cpu)> cpu_frame(
        nullptr, release_cpu);
    if (!native) {
      if (!surface.EnsureSize(width, height, screen_dc)) {
        LOG_WARN("GDI: frame buffer allocation failed ({}x{}), error={}", width,
                 height, GetLastError());
        continue;
      }
      if (!CopyDesktop(surface.dc(), screen_dc, di, width, height, show_cursor,
                       cursor_embedded)) {
        if (!capture_error_logged) {
          LOG_WARN("GDI: desktop copy failed, error={}; reacquiring desktop DC", GetLastError());
          capture_error_logged = true;
        }
        surface.Reset();
        ReleaseDC(nullptr, screen_dc);
        screen_dc = nullptr;
        continue;
      }
      cpu_frame.reset(cpu_pool->Acquire(static_cast<uint32_t>(width),
                                        static_cast<uint32_t>(height)));
      if (cpu_frame) {
        if (ConvertBgraToNv12Bt709Full(surface.bits(), width * 4,
                                       cpu_frame->YPlane(), width,
                                       cpu_frame->UvPlane(), width, width,
                                       height) != 0) {
          continue;
        }
      } else {
        if (!nv12_frame_ || nv12_width_ != width || nv12_height_ != height) {
          delete[] nv12_frame_;
          nv12_frame_ = new unsigned char[nv12_size];
          nv12_width_ = width;
          nv12_height_ = height;
        }
        if (libyuv::ARGBToNV12(surface.bits(), width * 4, nv12_frame_, width,
                               nv12_frame_ + width * height, width, width,
                               height) != 0) {
          continue;
        }
      }
    }
    capture_error_logged = false;
    if (callback_) {
      CapturedFrameScope frame_scope({cursor_embedded, false, "GDI"});
      const std::string stream_id = MakeDisplayStreamId(idx);
      const MiniRtcNativeVideoFrame* out_native =
          native ? native->Descriptor()
                 : (cpu_frame ? cpu_frame->Descriptor() : nullptr);
      callback_(out_native ? nullptr : nv12_frame_, nv12_size, width, height,
                stream_id.c_str(), out_native);
    }
  }
  cpu_pool->Clear();
  if (screen_dc) ReleaseDC(nullptr, screen_dc);
}

}  // namespace crossdesk
