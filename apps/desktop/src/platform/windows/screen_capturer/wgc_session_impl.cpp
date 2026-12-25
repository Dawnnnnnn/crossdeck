#include "wgc_session_impl.h"

#include <Windows.Graphics.Capture.Interop.h>
#include <d3d10.h>
#include <dwmapi.h>
#include <dxgi1_2.h>
#include <inspectable.h>
#include <winrt/Windows.Security.Authorization.AppCapabilityAccess.h>

#include <algorithm>
#include <string>
#include <utility>

#include "../windows_thread_dpi.h"
#include "display_label.h"
#include "hdr_capture.h"
#include "rd_log.h"
#include "screen_capturer.h"
#include "wgc_nv12_frames.h"
#include "wgc_window_compositor.h"

namespace crossdesk {

namespace {

// SDK-independent Win11 24H2+ WGC COM definitions (UniversalApiContract v19)
// so older Windows SDKs compile cleanly and Win10/older Win11 runtimes degrade
// gracefully via QueryInterface E_NOINTERFACE.
enum class WgcDirtyRegionMode : int32_t {
  ReportOnly = 0,
  ReportAndRender = 1,
};

struct WgcRectInt32 {
  int32_t X;
  int32_t Y;
  int32_t Width;
  int32_t Height;
};

// ABI::Windows::Graphics::Capture::IGraphicsCaptureSession4 (DirtyRegionMode)
struct __declspec(uuid("AE99813C-C257-5759-8ED0-668C9B557ED4"))
IWgcGraphicsCaptureSession4 : ::IInspectable {
  virtual HRESULT __stdcall get_DirtyRegionMode(WgcDirtyRegionMode* value) = 0;
  virtual HRESULT __stdcall put_DirtyRegionMode(WgcDirtyRegionMode value) = 0;
};

// ABI::Windows::Graphics::Capture::IGraphicsCaptureSession6 (Win11 24H2+ probe)
struct __declspec(uuid("D7419236-BE20-5E9F-BCD6-C4E98FD6AFDC"))
IWgcGraphicsCaptureSession6 : ::IInspectable {
  virtual HRESULT __stdcall get_IncludeSecondaryWindows(uint8_t* value) = 0;
  virtual HRESULT __stdcall put_IncludeSecondaryWindows(uint8_t value) = 0;
};

// ABI::Windows::Foundation::Collections::IVectorView<RectInt32>
// Standard WinRT IVectorView<T> vtable order after IInspectable (slots 6..9):
//   slot 6: GetAt, slot 7: get_Size, slot 8: IndexOf, slot 9: GetMany.
struct IWgcRectInt32VectorView : ::IInspectable {
  virtual HRESULT __stdcall GetAt(uint32_t index, WgcRectInt32* item) = 0;
  virtual HRESULT __stdcall get_Size(uint32_t* size) = 0;
  virtual HRESULT __stdcall IndexOf(WgcRectInt32 value, uint32_t* index,
                                    uint8_t* found) = 0;
  virtual HRESULT __stdcall GetMany(uint32_t start_index, uint32_t capacity,
                                    WgcRectInt32* items, uint32_t* actual) = 0;
};

// ABI::Windows::Graphics::Capture::IDirect3D11CaptureFrame2 (DirtyRegions)
struct __declspec(uuid("37869CFA-2B48-5EBF-9AFB-DFFD805DEFDB"))
IWgcDirect3D11CaptureFrame2 : ::IInspectable {
  virtual HRESULT __stdcall get_DirtyRegions(
      IWgcRectInt32VectorView** value) = 0;
  virtual HRESULT __stdcall get_DirtyRegionMode(WgcDirtyRegionMode* value) = 0;
};

MiniRtcHdrMetadata MakeWgcHdrMetadata(const HdrOutputInfo& info) {
  MiniRtcHdrMetadata meta{};
  if (!info.is_hdr) return meta;
  meta.max_cll = info.max_cll;
  meta.max_fall = info.max_fall;
  meta.max_display_mastering_luminance = info.max_display_mastering_luminance;
  meta.min_display_mastering_luminance = info.min_display_mastering_luminance;
  meta.valid = true;
  return meta;
}

bool ConfigureDirtyRegionReportOnly(
    const winrt::Windows::Graphics::Capture::GraphicsCaptureSession& session,
    int session_id) {
  auto* raw_unknown = static_cast<::IUnknown*>(winrt::get_abi(session));
  if (!raw_unknown) return false;

  bool has_session6 = false;
  Microsoft::WRL::ComPtr<IWgcGraphicsCaptureSession6> session6;
  if (SUCCEEDED(raw_unknown->QueryInterface(
          __uuidof(IWgcGraphicsCaptureSession6),
          reinterpret_cast<void**>(session6.GetAddressOf()))) &&
      session6) {
    has_session6 = true;
  }

  Microsoft::WRL::ComPtr<IWgcGraphicsCaptureSession4> session4;
  if (FAILED(raw_unknown->QueryInterface(
          __uuidof(IWgcGraphicsCaptureSession4),
          reinterpret_cast<void**>(session4.GetAddressOf()))) ||
      !session4) {
    return false;
  }

  const HRESULT hr =
      session4->put_DirtyRegionMode(WgcDirtyRegionMode::ReportOnly);
  if (FAILED(hr)) {
    LOG_DEBUG(
        "WGC: session {} DirtyRegionMode::ReportOnly unavailable (hr=0x{:08X}, "
        "session6={})",
        session_id, static_cast<uint32_t>(hr), has_session6);
    return false;
  }

  LOG_INFO(
      "WGC: session {} DirtyRegionMode=ReportOnly enabled (win11_24h2_session6={})",
      session_id, has_session6);
  return true;
}

Microsoft::WRL::ComPtr<IDXGIAdapter1> FindHardwareAdapterForMonitor(
    HMONITOR monitor) {
  if (!monitor) return nullptr;
  Microsoft::WRL::ComPtr<IDXGIFactory1> factory;
  if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return nullptr;
  Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
  for (UINT a = 0; SUCCEEDED(factory->EnumAdapters1(
                       a, adapter.ReleaseAndGetAddressOf()));
       ++a) {
    DXGI_ADAPTER_DESC1 adapter_desc{};
    if (FAILED(adapter->GetDesc1(&adapter_desc)) ||
        (adapter_desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0) {
      continue;
    }
    Microsoft::WRL::ComPtr<IDXGIOutput> output;
    for (UINT o = 0; SUCCEEDED(adapter->EnumOutputs(
                         o, output.ReleaseAndGetAddressOf()));
         ++o) {
      DXGI_OUTPUT_DESC output_desc{};
      if (SUCCEEDED(output->GetDesc(&output_desc)) &&
          output_desc.AttachedToDesktop && output_desc.Monitor == monitor) {
        return adapter;
      }
    }
  }
  return nullptr;
}

HRESULT DwmGetWindowAttributeDynamic(HWND hwnd, DWORD attribute,
                                     PVOID pv_attribute, DWORD cb_attribute) {
  using DwmGetWindowAttributeFn = HRESULT(WINAPI*)(HWND, DWORD, PVOID, DWORD);
  static const auto fn = []() -> DwmGetWindowAttributeFn {
    HMODULE module = GetModuleHandleW(L"dwmapi.dll");
    if (!module) module = LoadLibraryW(L"dwmapi.dll");
    if (!module) return nullptr;
    return reinterpret_cast<DwmGetWindowAttributeFn>(
        GetProcAddress(module, "DwmGetWindowAttribute"));
  }();
  if (!fn) return E_NOTIMPL;
  return fn(hwnd, attribute, pv_attribute, cb_attribute);
}

void ApplyCaptureBorderPreference(
    const winrt::Windows::Graphics::Capture::GraphicsCaptureSession& session) {
#ifdef ____x_ABI_CWindows_CGraphics_CCapture_CIGraphicsCaptureSession3_INTERFACE_DEFINED__
  using namespace winrt::Windows::Security::Authorization::AppCapabilityAccess;
  try {
    auto border = session.try_as<winrt::Windows::Graphics::Capture::IGraphicsCaptureSession3>();
    if (!border) return;
    // Capture also starts unattended. Only use consent already granted in Windows.
    const auto access = AppCapability::Create(L"graphicsCaptureWithoutBorder").CheckAccess();
    if (access == AppCapabilityAccessStatus::Allowed) border.IsBorderRequired(false);
    LOG_INFO("WGC: capture border required={}, access={}", border.IsBorderRequired(), static_cast<int>(access));
  } catch (const winrt::hresult_error& error) {
    LOG_DEBUG("WGC: capture border preference unavailable, hr={}", static_cast<int>(error.code()));
  }
#endif
}
}  // namespace

extern "C" {
HRESULT __stdcall CreateDirect3D11DeviceFromDXGIDevice(
    ::IDXGIDevice* dxgiDevice, ::IInspectable** graphicsDevice);
}

WgcSessionImpl::WgcSessionImpl(int id, std::shared_ptr<winrt::handle> frame_event)
    : id_(id), frame_event_(std::move(frame_event)) {}

WgcSessionImpl::~WgcSessionImpl() {
  Stop();
  CleanUp();
}

void WgcSessionImpl::Release() { delete this; }

int WgcSessionImpl::Initialize(HWND hwnd) {
  std::lock_guard locker(lock_);

  if (!hwnd || !IsWindow(hwnd)) {
    LOG_WARN("WGC: invalid target window handle");
    return 86;
  }
  window_closed_.store(false, std::memory_order_release);
  target_.hwnd = hwnd;
  target_.is_window = true;
  return InitializeLocked();
}

int WgcSessionImpl::Initialize(HMONITOR hmonitor) {
  std::lock_guard locker(lock_);

  window_closed_.store(false, std::memory_order_release);
  target_.hmonitor = hmonitor;
  target_.is_window = false;
  return InitializeLocked();
}

void WgcSessionImpl::RegisterObserver(wgc_session_observer* observer) {
  std::lock_guard locker(lock_);
  observer_ = observer;
}

void WgcSessionImpl::SetNativeOutput(bool enabled) {
  std::lock_guard locker(lock_);
  native_output_enabled_ = enabled;
  if (!enabled) {
    cached_gpu_frame_.Reset();
    gpu_frames_.reset();
    gpu_444_available_.store(false, std::memory_order_release);
  }
}

void WgcSessionImpl::SetSoftwareDevice(bool enabled) {
  std::lock_guard locker(lock_);
  software_device_ = enabled;
  if (enabled) {
    cached_gpu_frame_.Reset();
    gpu_frames_.reset();
    gpu_444_available_.store(false, std::memory_order_release);
  }
}

void WgcSessionImpl::SetTrueColor444Enabled(bool enabled) {
  true_color_444_enabled_.store(enabled, std::memory_order_release);
  std::lock_guard locker(lock_);
  if (gpu_frames_) {
    gpu_frames_->SetPreferAyuv444(enabled);
  }
}

bool WgcSessionImpl::SupportsTrueColor444() const {
  return gpu_444_available_.load(std::memory_order_acquire);
}

void WgcSessionImpl::SetHdrPassthroughEnabled(bool enabled) {
  hdr_passthrough_enabled_.store(enabled, std::memory_order_release);
}

bool WgcSessionImpl::IsCurrentDisplayHdr() const {
  return current_display_hdr_.load(std::memory_order_acquire);
}

bool WgcSessionImpl::GetCurrentDisplayHdrMetadata(
    MiniRtcHdrMetadata* out_metadata) const {
  if (!out_metadata) return false;
  std::lock_guard<std::mutex> lock(hdr_state_mutex_);
  *out_metadata = MakeWgcHdrMetadata(published_hdr_info_);
  return published_hdr_info_.is_hdr;
}

void WgcSessionImpl::UpdatePublishedHdrState(const HdrOutputInfo& info) {
  current_display_hdr_.store(info.is_hdr, std::memory_order_release);
  std::lock_guard<std::mutex> lock(hdr_state_mutex_);
  published_hdr_info_ = info;
}

void WgcSessionImpl::StoreDirtyRects(std::vector<CaptureDirtyRect> rects) {
  std::lock_guard<std::mutex> lock(dirty_rects_mutex_);
  latest_dirty_rects_ = std::move(rects);
}

void WgcSessionImpl::ClearDirtyRects() {
  std::lock_guard<std::mutex> lock(dirty_rects_mutex_);
  latest_dirty_rects_.clear();
}

bool WgcSessionImpl::ConsumeLatestDirtyRects(
    std::vector<CaptureDirtyRect>& out) {
  out.clear();
  std::lock_guard<std::mutex> lock(dirty_rects_mutex_);
  if (latest_dirty_rects_.empty()) return false;
  out.swap(latest_dirty_rects_);
  return true;
}

bool WgcSessionImpl::ExtractFrameDirtyRectsLocked(
    const winrt::Windows::Graphics::Capture::Direct3D11CaptureFrame& frame,
    int32_t frame_width, int32_t frame_height,
    std::vector<CaptureDirtyRect>& out_rects, bool* out_empty_frame) {
  out_rects.clear();
  if (out_empty_frame) *out_empty_frame = false;
  if (!dirty_region_report_only_enabled_ || frame_width <= 0 ||
      frame_height <= 0) {
    return false;
  }

  auto* raw_unknown = static_cast<::IUnknown*>(winrt::get_abi(frame));
  if (!raw_unknown) return false;

  Microsoft::WRL::ComPtr<IWgcDirect3D11CaptureFrame2> frame2;
  if (FAILED(raw_unknown->QueryInterface(
          __uuidof(IWgcDirect3D11CaptureFrame2),
          reinterpret_cast<void**>(frame2.GetAddressOf()))) ||
      !frame2) {
    return false;
  }

  Microsoft::WRL::ComPtr<IWgcRectInt32VectorView> regions;
  if (FAILED(frame2->get_DirtyRegions(regions.GetAddressOf())) || !regions) {
    return false;
  }

  uint32_t count = 0;
  if (FAILED(regions->get_Size(&count))) {
    return false;
  }
  if (count == 0u) {
    if (out_empty_frame) *out_empty_frame = true;
    return true;
  }

  std::vector<CaptureDirtyRect> raw;
  const uint32_t capped = (std::min)(count, uint32_t{256});
  raw.reserve(capped);
  for (uint32_t i = 0; i < capped; ++i) {
    WgcRectInt32 r{};
    if (SUCCEEDED(regions->GetAt(i, &r)) && r.Width > 0 && r.Height > 0) {
      raw.push_back({r.X, r.Y, r.X + r.Width, r.Y + r.Height});
    }
  }
  NormalizeAndMergeDirtyRects(raw, frame_width, frame_height, out_rects);
  if (out_rects.empty() && out_empty_frame) {
    *out_empty_frame = true;
  }
  return true;
}

int WgcSessionImpl::Start(bool show_cursor) {
  std::lock_guard locker(lock_);

  return StartLocked(show_cursor);
}

int WgcSessionImpl::Stop() {
  std::lock_guard locker(lock_);

  CleanUpLocked();
  return 0;
}

void WgcSessionImpl::FrameMailbox::Pause() {
  winrt::Windows::Graphics::Capture::Direct3D11CaptureFrame discarded{nullptr};
  std::lock_guard lock(mutex);
  paused = true;
  superseded_frame = false;
  std::swap(frame, discarded);
}

int WgcSessionImpl::Pause() {
  std::lock_guard locker(lock_);

  is_paused_ = true;
  restart_on_sample_ = false;
  has_delivered_initial_frame_ = false;
  ClearDirtyRects();
  if (mailbox_) mailbox_->Pause();
  if (window_compositor_) window_compositor_->ResetAll();
  cached_gpu_frame_.Reset();
  repeat_after_ = {};

  if (!is_initialized_) {
    LOG_ERROR("AE_NEED_INIT");
    return 4;
  }
  return 0;
}

int WgcSessionImpl::Resume() {
  std::lock_guard locker(lock_);

  const bool was_paused = is_paused_;
  is_paused_ = false;

  if (!is_initialized_) {
    LOG_ERROR("AE_NEED_INIT");
    return 4;
  }
  if (was_paused && is_running_) {
    // A monitor may stay static indefinitely after being selected. Request a
    // fresh first frame on the sampling thread instead of replaying old pixels.
    restart_on_sample_ = true;
    if (observer_) observer_->FrameAvailable();
  }
  return 0;
}

auto WgcSessionImpl::CreateD3D11Device() {
  using Microsoft::WRL::ComPtr;
  ComPtr<ID3D11Device> d3d_device;
  HRESULT hr = E_FAIL;
  is_hardware_device_ = false;
  d3d11_vendor_id_ = 0;

  constexpr D3D_FEATURE_LEVEL kFeatureLevels[] = {
      D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0,
      D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0};

  const auto try_create = [&](IDXGIAdapter* adapter,
                              D3D_DRIVER_TYPE driver_type,
                              UINT flags) -> HRESULT {
    ComPtr<ID3D11Device> candidate;
    HRESULT result = D3D11CreateDevice(
        adapter, driver_type, nullptr, flags, kFeatureLevels,
        static_cast<UINT>(ARRAYSIZE(kFeatureLevels)), D3D11_SDK_VERSION,
        candidate.GetAddressOf(), nullptr, nullptr);
    if (result == E_INVALIDARG) {
      result = D3D11CreateDevice(adapter, driver_type, nullptr, flags, nullptr,
                                 0, D3D11_SDK_VERSION, candidate.GetAddressOf(),
                                 nullptr, nullptr);
    }
    if (SUCCEEDED(result) && candidate) {
      d3d_device = std::move(candidate);
    }
    return result;
  };

  constexpr UINT kVideoFlags =
      D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
  constexpr UINT kBasicFlags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;

  if (software_device_) {
    // Forced software WARP device (e.g. NVIDIA isolated privacy display):
    // never enumerate or open any hardware adapter or create shared GPU
    // surfaces/keyed mutexes.
    hr = try_create(nullptr, D3D_DRIVER_TYPE_WARP, kBasicFlags);
    is_hardware_device_ = false;
  } else {
    const HMONITOR monitor =
        target_.is_window
            ? MonitorFromWindow(target_.hwnd, MONITOR_DEFAULTTONEAREST)
            : target_.hmonitor;
    ComPtr<IDXGIAdapter1> monitor_adapter =
        FindHardwareAdapterForMonitor(monitor);

    if (monitor_adapter) {
      hr = try_create(monitor_adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN,
                      kVideoFlags);
      if (FAILED(hr)) {
        hr = try_create(monitor_adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN,
                        kBasicFlags);
      }
      if (SUCCEEDED(hr)) is_hardware_device_ = true;
    }

    if (FAILED(hr)) {
      hr = try_create(nullptr, D3D_DRIVER_TYPE_HARDWARE, kVideoFlags);
      if (FAILED(hr)) {
        hr = try_create(nullptr, D3D_DRIVER_TYPE_HARDWARE, kBasicFlags);
      }
      if (SUCCEEDED(hr)) is_hardware_device_ = true;
    }

    if (FAILED(hr)) {
      hr = try_create(nullptr, D3D_DRIVER_TYPE_WARP, kBasicFlags);
      is_hardware_device_ = false;
    }
  }

  winrt::check_hresult(hr);

  ComPtr<IDXGIDevice> dxgi_device;
  winrt::check_hresult(d3d_device.As(&dxgi_device));

  ComPtr<IDXGIAdapter> actual_adapter;
  DXGI_ADAPTER_DESC actual_desc{};
  if (SUCCEEDED(dxgi_device->GetAdapter(&actual_adapter)) &&
      SUCCEEDED(actual_adapter->GetDesc(&actual_desc))) {
    d3d11_vendor_id_ = actual_desc.VendorId;
    if (software_device_ ||
        (actual_desc.VendorId == 0x1414u && actual_desc.DeviceId == 0x008Cu)) {
      // Microsoft Basic Render Driver (WARP) or forced software device.
      is_hardware_device_ = false;
    }
    LOG_INFO("WGC: session {} D3D11 device ready on '{}' (vendor=0x{:04X}, hw={}, warp_forced={})",
             id_, WideToUtf8(actual_desc.Description), d3d11_vendor_id_,
             is_hardware_device_, software_device_);
  } else if (software_device_) {
    is_hardware_device_ = false;
  }

  d3d11_device_ = std::move(d3d_device);

  winrt::com_ptr<::IInspectable> inspectable_device;
  winrt::check_hresult(CreateDirect3D11DeviceFromDXGIDevice(
      dxgi_device.Get(), inspectable_device.put()));
  return inspectable_device
      .as<winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice>();
}

auto WgcSessionImpl::CreateCaptureItemForWindow(HWND hwnd) {
  auto activation_factory = winrt::get_activation_factory<
      winrt::Windows::Graphics::Capture::GraphicsCaptureItem>();
  auto interop_factory = activation_factory.as<IGraphicsCaptureItemInterop>();
  winrt::Windows::Graphics::Capture::GraphicsCaptureItem item = {nullptr};
  winrt::check_hresult(interop_factory->CreateForWindow(
      hwnd,
      winrt::guid_of<ABI::Windows::Graphics::Capture::IGraphicsCaptureItem>(),
      reinterpret_cast<void**>(winrt::put_abi(item))));
  return item;
}

auto WgcSessionImpl::CreateCaptureItemForMonitor(HMONITOR hmonitor) {
  auto activation_factory = winrt::get_activation_factory<
      winrt::Windows::Graphics::Capture::GraphicsCaptureItem>();
  auto interop_factory = activation_factory.as<IGraphicsCaptureItemInterop>();
  winrt::Windows::Graphics::Capture::GraphicsCaptureItem item = {nullptr};
  winrt::check_hresult(interop_factory->CreateForMonitor(
      hmonitor,
      winrt::guid_of<ABI::Windows::Graphics::Capture::IGraphicsCaptureItem>(),
      reinterpret_cast<void**>(winrt::put_abi(item))));
  return item;
}

HRESULT WgcSessionImpl::CreateMappedTexture(ID3D11Texture2D* source) {
  D3D11_TEXTURE2D_DESC map_desc{};
  source->GetDesc(&map_desc);
  map_desc.Usage = D3D11_USAGE_STAGING;
  map_desc.BindFlags = 0;
  map_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  map_desc.MiscFlags = 0;

  if (!d3d11_device_) return E_POINTER;
  return d3d11_device_->CreateTexture2D(&map_desc, nullptr,
                                        d3d11_texture_mapped_.put());
}

bool WgcSessionImpl::ComputeCursorCaptured() const {
  if (!last_show_cursor_) return false;
  CURSORINFO cursor{};
  cursor.cbSize = sizeof(cursor);
  if (!GetCursorInfo(&cursor) || !cursor.hCursor ||
      (cursor.flags & CURSOR_SHOWING) == 0) {
    return false;
  }
  if (target_.is_window) {
    if (!target_.hwnd || !IsWindow(target_.hwnd) || IsIconic(target_.hwnd)) {
      return false;
    }
    ScopedWindowsPhysicalCoordinates physical_coords;
    RECT bounds{};
    if (FAILED(DwmGetWindowAttributeDynamic(
            target_.hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &bounds,
            sizeof(bounds))) &&
        !GetWindowRect(target_.hwnd, &bounds)) {
      return false;
    }
    if (window_compositor_ && window_compositor_->IsActive() &&
        window_compositor_->IsPointInVisiblePopup(cursor.ptScreenPos)) {
      // Associated popups disable WGC cursor capture (to avoid duplicate
      // cursors) and PrintWindow excludes the pointer, so report unembedded
      // while hovering a popup to keep the cursor visible on the controller.
      return false;
    }
    return PtInRect(&bounds, cursor.ptScreenPos) != FALSE;
  }
  return MonitorFromPoint(cursor.ptScreenPos, MONITOR_DEFAULTTONULL) ==
         target_.hmonitor;
}

int WgcSessionImpl::QueryDisplayRefreshHz() const {
  const HMONITOR monitor =
      target_.is_window
          ? MonitorFromWindow(target_.hwnd, MONITOR_DEFAULTTONEAREST)
          : target_.hmonitor;
  if (!monitor) return 0;
  MONITORINFOEXW info{};
  info.cbSize = sizeof(info);
  if (!GetMonitorInfoW(monitor, &info)) return 0;
  DEVMODEW mode{};
  mode.dmSize = sizeof(mode);
  if (!EnumDisplaySettingsW(info.szDevice, ENUM_CURRENT_SETTINGS, &mode) ||
      mode.dmDisplayFrequency <= 1) {
    return 0;
  }
  return static_cast<int>(mode.dmDisplayFrequency);
}

winrt::Windows::Graphics::DirectX::DirectXPixelFormat
WgcSessionImpl::CapturePixelFormat() const {
  using winrt::Windows::Graphics::DirectX::DirectXPixelFormat;
  return hdr_white_scale_ > 0 ? DirectXPixelFormat::R16G16B16A16Float
                             : DirectXPixelFormat::B8G8R8A8UIntNormalized;
}

int WgcSessionImpl::StartCaptureLocked(bool show_cursor) {
  if (!is_initialized_) {
    LOG_ERROR("AE_NEED_INIT");
    return 4;
  }
  if (!capture_item_) {
    LOG_ERROR("WGC: capture item is null");
    return 4;
  }

  try {
    if (!capture_session_) {
      auto current_size = capture_item_.Size();
      if (current_size.Width < 2 || current_size.Height < 2) {
        LOG_WARN(
            "WGC: session {} initial capture size {}x{} too small, clamping "
            "to >=2x2",
            id_, current_size.Width, current_size.Height);
        if (current_size.Width < 2) current_size.Width = 2;
        if (current_size.Height < 2) current_size.Height = 2;
      }
      display_refresh_hz_ = QueryDisplayRefreshHz();
      hdr_output_info_ =
          target_.is_window ? HdrOutputInfo{} : ReadHdrOutputInfo(target_.hmonitor);
      hdr_white_scale_ = hdr_output_info_.sdr_white_scale;
      UpdatePublishedHdrState(hdr_output_info_);
      next_hdr_check_ = std::chrono::steady_clock::now() + std::chrono::seconds(1);
      capture_framepool_ =
          winrt::Windows::Graphics::Capture::Direct3D11CaptureFramePool::
              CreateFreeThreaded(d3d11_direct_device_, CapturePixelFormat(),
                                 3, current_size);
      if (hdr_white_scale_ > 0)
        LOG_INFO("WGC: HDR session {}, SDR white={:.1f} nits, max_lum={:.0f} nits",
                 id_, hdr_white_scale_ * 80.0f, hdr_output_info_.max_luminance);
      capture_session_ = capture_framepool_.CreateCaptureSession(capture_item_);
      capture_frame_size_ = current_size;
      dirty_region_report_only_enabled_ =
          ConfigureDirtyRegionReportOnly(capture_session_, id_);
      has_delivered_initial_frame_ = false;
      ClearDirtyRects();
      mailbox_ = std::make_shared<FrameMailbox>();
      mailbox_->paused = is_paused_;
      capture_framepool_trigger_ = capture_framepool_.FrameArrived(
          winrt::auto_revoke, [box = mailbox_, event = frame_event_](auto const& pool, auto const&) {
            try {
              auto frame = pool.TryGetNextFrame();
              if (!frame) return;
              bool wake;
              {
                std::lock_guard lock(box->mutex);
                if (box->paused) return;
                wake = !box->frame;
                if (box->frame) box->superseded_frame = true;
                std::swap(box->frame, frame);
              }
              if (wake) SetEvent(event->get());
            } catch (...) {
              const HRESULT error = winrt::to_hresult();
              std::lock_guard lock(box->mutex);
              box->error = error;
              SetEvent(event->get());
            }
          });
      capture_close_trigger_ = capture_item_.Closed(
          winrt::auto_revoke, [box = mailbox_, event = frame_event_](auto const&, auto const&) {
            std::lock_guard lock(box->mutex);
            box->closed = true;
            SetEvent(event->get());
          });
    }

    if (!capture_framepool_ || !capture_session_) {
      throw std::exception();
    }

    ApplyCaptureBorderPreference(capture_session_);
    capture_session_.IsCursorCaptureEnabled(show_cursor);
    LOG_INFO(
        "WGC: session {} cursor capture enabled={} (window={}, size={}x{}, "
        "refresh_hz={}, warp_forced={}, pool_buffers=3, thread={})",
        id_, capture_session_.IsCursorCaptureEnabled(), target_.is_window,
        capture_frame_size_.Width, capture_frame_size_.Height,
        display_refresh_hz_, software_device_, GetCurrentThreadId());
    if (native_output_enabled_ && !software_device_ && is_hardware_device_ &&
        !gpu_frames_ && d3d11_device_) {
      gpu_frames_ = WgcNv12Frames::CreateForCapture(
          d3d11_device_.Get(), d3d11_vendor_id_, wmf_demand_,
          true_color_444_enabled_.load(std::memory_order_acquire));
      if (gpu_frames_) {
        gpu_444_available_.store(!gpu_frames_->IsAyuv444Disabled(),
                                 std::memory_order_release);
        LOG_INFO(
            "WGC: session {} GPU zero-copy enabled (vendor=0x{:04X}, "
            "bt709_full=true, ayuv444_ready={}, hdr_p010_ready=true)",
            id_, d3d11_vendor_id_, !gpu_frames_->IsAyuv444Disabled());
      } else {
        gpu_444_available_.store(false, std::memory_order_release);
      }
    } else if (!native_output_enabled_ || software_device_ ||
               !is_hardware_device_) {
      gpu_444_available_.store(false, std::memory_order_release);
    }
    if (target_.is_window && !window_compositor_ && d3d11_device_ &&
        d3d11_direct_device_) {
      window_compositor_ = std::make_unique<WgcWindowCompositor>(
          target_.hwnd, d3d11_device_.Get(), d3d11_direct_device_,
          frame_event_);
    }
    capture_session_.StartCapture();
    is_running_ = true;
    return 0;
  } catch (const winrt::hresult_error& error) {
    LOG_ERROR("WGC: start capture failed, hr=0x{:08X}, thread={}",
              static_cast<uint32_t>(error.code().value), GetCurrentThreadId());
    return 86;
  } catch (...) {
    LOG_ERROR("AE_WGC_CREATE_CAPTURER_FAILED");
    return 86;
  }
}

int WgcSessionImpl::StartLocked(bool show_cursor) {
  const bool was_paused = is_paused_;
  if (is_running_) {
    if (last_show_cursor_ == show_cursor) return 0;
    // Replace the pool along with the setting, so buffered frames from the
    // previous cursor mode cannot be labeled with the new mode.
    StopLocked();
  }

  last_show_cursor_ = show_cursor;
  if (!is_initialized_) {
    const int init_ret = InitializeLocked();
    if (init_ret != 0) {
      return init_ret;
    }
  }

  int ret = StartCaptureLocked(show_cursor);
  if (ret == 0) {
    return 0;
  }

  LOG_WARN("WGC: start capture failed, rebuilding capture item");
  CleanUpLocked();
  is_paused_ = was_paused;
  ret = InitializeLocked();
  if (ret != 0) {
    return ret;
  }
  return StartCaptureLocked(show_cursor);
}

void WgcSessionImpl::StopLocked() {
  is_running_ = false;
  restart_on_sample_ = false;
  frame_failure_reported_ = false;
  dirty_region_report_only_enabled_ = false;
  has_delivered_initial_frame_ = false;
  ClearDirtyRects();
  UpdatePublishedHdrState({});
  hdr_output_info_ = {};
  hdr_white_scale_ = 0;
  gpu_444_available_.store(false, std::memory_order_release);

  // Release buffered surfaces before closing the pool. An in-flight callback
  // may still own the mailbox, but cannot publish into the next generation.
  if (mailbox_) mailbox_->Pause();
  mailbox_.reset();
  repeat_after_ = {};
  applied_fps_ = 0;
  applied_refresh_hz_ = -1;

  if (capture_framepool_trigger_) capture_framepool_trigger_.revoke();
  if (capture_close_trigger_) capture_close_trigger_.revoke();

  if (capture_session_) {
    try {
      capture_session_.Close();
    } catch (...) {
      LOG_WARN("WGC: capture session close failed");
    }
    capture_session_ = nullptr;
  }

  if (capture_framepool_) {
    try {
      capture_framepool_.Close();
    } catch (...) {
      LOG_WARN("WGC: frame pool close failed");
    }
    capture_framepool_ = nullptr;
  }

  d3d11_texture_mapped_ = nullptr;
  cached_gpu_frame_.Reset();
  gpu_frames_.reset();
  hdr_tone_mapper_.reset();
  window_compositor_.reset();
}

WgcSession::SampleResult WgcSessionImpl::Sample(
    int fps, bool pointer_changed) {
  std::lock_guard locker(lock_);
  SampleResult result{};
  result.display_refresh_hz = display_refresh_hz_;
  if (!is_running_) return result;
  try {
    if (target_.is_window && (!target_.hwnd || !IsWindow(target_.hwnd))) {
      HandleWindowClosedLocked();
      return result;
    }
    if (restart_on_sample_) {
      StopLocked();
      if (StartLocked(last_show_cursor_) != 0) {
        ReportFrameFailure(E_FAIL);
        return result;
      }
      result.display_refresh_hz = display_refresh_hz_;
    }
    winrt::Windows::Graphics::Capture::Direct3D11CaptureFrame frame{nullptr};
    HRESULT error;
    bool closed;
    bool superseded_frame = false;
    {
      std::lock_guard lock(mailbox_->mutex);
      std::swap(mailbox_->frame, frame);
      error = std::exchange(mailbox_->error, S_OK);
      closed = mailbox_->closed;
      superseded_frame = std::exchange(mailbox_->superseded_frame, false);
    }
    if (closed) {
      frame = nullptr;
      if (target_.is_window) {
        // Never spin-recover a closed application window; report closed cleanly.
        HandleWindowClosedLocked();
        return result;
      }
      RecoverClosedItemLocked();
      return result;
    }
    if (FAILED(error)) {
      ReportFrameFailure(error);
      return result;
    }
    const int clamped_fps = (std::clamp)(fps > 0 ? fps : 30, 1, 1000);
    if (applied_fps_ != clamped_fps ||
        applied_refresh_hz_ != display_refresh_hz_) {
      applied_fps_ = clamped_fps;
      applied_refresh_hz_ = display_refresh_hz_;
#ifdef ____x_ABI_CWindows_CGraphics_CCapture_CIGraphicsCaptureSession5_INTERFACE_DEFINED__
      // On older SDKs and runtimes the sampling thread still limits readback.
      // When streaming at or above the display's native refresh rate, leave
      // WGC uncapped (0) so frames phase-lock to DWM VSync without beat drops.
      // Otherwise apply an 85% floor and let CaptureFramePacer hold cadence.
      using ABI::Windows::Graphics::Capture::IGraphicsCaptureSession5;
      if (auto session = capture_session_.try_as<IGraphicsCaptureSession5>()) {
        const int64_t interval_100ns =
            (display_refresh_hz_ > 0 && clamped_fps >= display_refresh_hz_)
                ? 0LL
                : (10'000'000LL / clamped_fps) * 85LL / 100LL;
        const HRESULT hr = session->put_MinUpdateInterval({interval_100ns});
        if (FAILED(hr))
          LOG_DEBUG("WGC: native frame interval unavailable, hr={}", static_cast<int>(hr));
        else
          LOG_INFO("WGC: session {} cadence target_fps={}, display_refresh_hz={}, min_update_interval_100ns={}",
                   id_, clamped_fps, display_refresh_hz_, interval_100ns);
      }
#endif
    }
    if (is_paused_) return result;
    if (target_.is_window && target_.hwnd && IsIconic(target_.hwnd)) {
      // A minimized window stops producing frames; hold the session quietly
      // without repeating stale pixels or failing capture until restored.
      // Clear cached GPU frame, repeat deadline, and compositor state so
      // unminimizing cannot flash a stale pre-minimize popup frame.
      if (window_compositor_) {
        window_compositor_->ResetAll();
      }
      cached_gpu_frame_.Reset();
      repeat_after_ = {};
      return result;
    }

    const auto dispatch_idle_repeat = [&]() {
      const auto now = std::chrono::steady_clock::now();
      const auto* cached_native =
          cached_gpu_frame_ ? cached_gpu_frame_->Descriptor() : nullptr;
      if (pointer_changed) {
        if (observer_) {
          observer_->RepeatFrame(id_, cached_native);
          result.delivered_cursor_frame = true;
        }
        repeat_after_ = now + ScreenCapturer::kFinalFrameRefreshDelay;
      } else if (repeat_after_ != std::chrono::steady_clock::time_point{} &&
                 now >= repeat_after_) {
        repeat_after_ = now + ScreenCapturer::kIdleRefreshInterval;
        if (observer_) observer_->RepeatFrame(id_, cached_native);
      }
    };

    if (target_.is_window && window_compositor_ && d3d11_device_context_) {
      const auto poll_now = std::chrono::steady_clock::now();
      const auto poll = window_compositor_->Poll(
          d3d11_device_context_.get(), poll_now, pointer_changed,
          frame != nullptr);
      result.next_poll = poll.next_poll;

      if (poll.active) {
        bool main_updated = false;
        if (frame) {
          main_updated = ConsumeMainFrameForCompositeLocked(frame);
        }
        if (!window_compositor_->HasMainSnapshot()) {
          if (window_compositor_->WarmupMainSnapshotWithPrintWindow(
                  d3d11_device_context_.get())) {
            main_updated = true;
          }
        }
        if (window_compositor_->HasMainSnapshot() &&
            (main_updated || poll.dirty)) {
          ID3D11Texture2D* composite_tex = nullptr;
          WgcPixelRect canvas_rect{};
          if (window_compositor_->Composite(d3d11_device_context_.get(),
                                            &composite_tex, &canvas_rect)) {
            result.delivered_frame = DeliverSdrTextureLocked(
                composite_tex, true, canvas_rect.left, canvas_rect.top,
                canvas_rect.width, canvas_rect.height, true, nullptr);
            result.display_refresh_hz = display_refresh_hz_;
          }
        } else {
          dispatch_idle_repeat();
        }
        result.next_repeat = repeat_after_;
        return result;
      }

      if (poll.transitioned_to_idle) {
        if (frame) {
          window_compositor_->ResetMainSnapshot();
          result.delivered_frame = ReadFrameLocked(frame, superseded_frame);
          result.display_refresh_hz = display_refresh_hz_;
        } else {
          if (window_compositor_->HasMainSnapshot()) {
            const WgcPixelRect& ext = poll.main_ext;
            result.delivered_frame = DeliverSdrTextureLocked(
                window_compositor_->MainSnapshotTexture(), ext.valid(),
                ext.left, ext.top, ext.width, ext.height, false, nullptr);
            result.display_refresh_hz = display_refresh_hz_;
          }
          window_compositor_->ResetMainSnapshot();
        }
        result.next_repeat = repeat_after_;
        return result;
      }
    }

    if (!frame) {
      // Slower viewers can skip the last update from a shared 60 FPS stream,
      // and static desktops still need periodic 1s idle refreshes so FIR /
      // keyframe requests can recover after packet loss.
      dispatch_idle_repeat();
    } else {
      // Keep repeat_after_ intact if ReadFrameLocked returns early without
      // delivering a frame (e.g. pool recreate on resize or HDR toggle).
      result.delivered_frame = ReadFrameLocked(frame, superseded_frame);
      result.display_refresh_hz = display_refresh_hz_;
    }
  } catch (const winrt::hresult_error& error) {
    ReportFrameFailure(error.code());
  } catch (...) {
    ReportFrameFailure(E_FAIL);
  }
  result.next_repeat = repeat_after_;
  return result;
}

bool WgcSessionImpl::ReadFrameLocked(
    const winrt::Windows::Graphics::Capture::Direct3D11CaptureFrame& frame,
    bool superseded_frame) {
  const auto frame_size = frame.ContentSize();
  if (frame_size.Width < 2 || frame_size.Height < 2) {
    frame.Close();
    return false;
  }

  bool hdr_changed = false;
  const auto now = std::chrono::steady_clock::now();
  if (!target_.is_window && now >= next_hdr_check_) {
    next_hdr_check_ = now + std::chrono::seconds(1);
    const HdrOutputInfo probed_hdr = ReadHdrOutputInfo(target_.hmonitor);
    hdr_changed = (hdr_white_scale_ > 0) != probed_hdr.is_hdr;
    hdr_output_info_ = probed_hdr;
    hdr_white_scale_ = probed_hdr.sdr_white_scale;
    UpdatePublishedHdrState(probed_hdr);
    const int previous_refresh_hz = display_refresh_hz_;
    display_refresh_hz_ = QueryDisplayRefreshHz();
    if (display_refresh_hz_ != previous_refresh_hz) {
      LOG_INFO("WGC: session {} display refresh_hz changed: {} -> {}", id_,
               previous_refresh_hz, display_refresh_hz_);
    }
  }
  if (hdr_changed || frame_size.Width != capture_frame_size_.Width ||
      frame_size.Height != capture_frame_size_.Height) {
    // The acquired surface still belongs to the old pool.
    frame.Close();
    d3d11_texture_mapped_ = nullptr;
    cached_gpu_frame_.Reset();
    has_delivered_initial_frame_ = false;
    ClearDirtyRects();
    if (hdr_changed) {
      hdr_tone_mapper_.reset();
      if (gpu_frames_) gpu_frames_->ReleaseP010Resources();
    }
    capture_framepool_.Recreate(d3d11_direct_device_, CapturePixelFormat(),
                                3, frame_size);
    capture_frame_size_ = frame_size;
    const int previous_refresh_hz = display_refresh_hz_;
    display_refresh_hz_ = QueryDisplayRefreshHz();
    LOG_INFO("WGC: session {} recreated frame pool ({}x{}, refresh_hz={} -> {}, pool_buffers=3)",
             id_, frame_size.Width, frame_size.Height, previous_refresh_hz,
             display_refresh_hz_);
    return false;
  }

  std::vector<CaptureDirtyRect> dirty_rects;
  if (!superseded_frame) {
    bool empty_dirty_frame = false;
    const bool got_dirty_regions = ExtractFrameDirtyRectsLocked(
        frame, frame_size.Width, frame_size.Height, dirty_rects,
        &empty_dirty_frame);
    if (got_dirty_regions && empty_dirty_frame &&
        has_delivered_initial_frame_) {
      // Win11 24H2 DirtyRegionMode::ReportOnly reported zero dirty regions on an
      // unchanged desktop: skip redundant GPU shader conversion and readback.
      frame.Close();
      return false;
    }
    if (!got_dirty_regions) {
      dirty_rects.clear();
    }
  }
  if (dirty_rects.empty()) {
    // Either dirty metadata was unavailable or an earlier frame in FrameMailbox
    // was superseded before consumption: fall back to full-frame dirty region
    // so no dropped-frame update is skipped or degraded as static background.
    dirty_rects.push_back(
        {0, 0, frame_size.Width & ~1, frame_size.Height & ~1});
  }

  auto frame_captured =
      GetDXGIInterfaceFromObject<ID3D11Texture2D>(frame.Surface());
  D3D11_TEXTURE2D_DESC desc{};
  frame_captured->GetDesc(&desc);
  if (desc.Width != static_cast<UINT>(frame_size.Width) ||
      desc.Height != static_cast<UINT>(frame_size.Height)) {
    frame.Close();
    return false;
  }

  bool has_frame_bounds = false;
  int32_t frame_left = 0;
  int32_t frame_top = 0;
  int32_t frame_bounds_width = 0;
  int32_t frame_bounds_height = 0;
  if (target_.is_window) {
    WgcPixelRect ext{};
    if (!QueryWgcWindowRectsWin32(target_.hwnd, &ext) && window_compositor_ &&
        window_compositor_->LastMainExt().valid()) {
      ext = window_compositor_->LastMainExt();
    }
    if (ext.valid()) {
      has_frame_bounds = true;
      frame_left = ext.left;
      frame_top = ext.top;
      frame_bounds_width = ext.width;
      frame_bounds_height = ext.height;
    }
  }

  StoreDirtyRects(std::move(dirty_rects));

  // Direct 10-bit P010 HDR10 zero-copy passthrough when capturing FP16 scRGB
  // on an HDR monitor with HDR10 passthrough enabled (matches DXGI quality).
  const bool want_hdr_p010 =
      hdr_white_scale_ > 0 &&
      hdr_passthrough_enabled_.load(std::memory_order_acquire) &&
      desc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT &&
      native_output_enabled_ && !software_device_ && gpu_frames_ &&
      (!wmf_demand_ || wmf_demand_->TryNative()) &&
      !gpu_frames_->IsP010Disabled();
  if (want_hdr_p010) {
    bool frame_closed = false;
    if (DeliverP010TextureLocked(frame_captured.get(), has_frame_bounds,
                                 frame_left, frame_top, frame_bounds_width,
                                 frame_bounds_height, false, &frame,
                                 &frame_closed)) {
      return true;
    }
    // If DeliverP010TextureLocked already consumed/closed the frame (e.g.
    // transient 3-slot backpressure), stop here without double-closing.
    // Otherwise (P010 became disabled or GPU pool reset), fall through to SDR.
    if (frame_closed) {
      return false;
    }
  } else if (gpu_frames_ && gpu_frames_->HasP010Resources()) {
    gpu_frames_->ReleaseP010Resources();
  }

  auto* sdr_texture = frame_captured.get();
  if (hdr_white_scale_ > 0) {
    if (!hdr_tone_mapper_) hdr_tone_mapper_ = std::make_unique<HdrToneMapper>();
    const HRESULT result = hdr_tone_mapper_->Convert(
        d3d11_device_context_.get(), sdr_texture, hdr_white_scale_);
    if (FAILED(result)) {
      frame.Close();
      ReportFrameFailure(result);
      return false;
    }
    sdr_texture = hdr_tone_mapper_->Output();
  } else if (desc.Format != DXGI_FORMAT_B8G8R8A8_UNORM) {
    frame.Close();
    return false;
  }

  return DeliverSdrTextureLocked(sdr_texture, has_frame_bounds, frame_left,
                                 frame_top, frame_bounds_width,
                                 frame_bounds_height, false, &frame);
}

bool WgcSessionImpl::ConsumeMainFrameForCompositeLocked(
    const winrt::Windows::Graphics::Capture::Direct3D11CaptureFrame& frame) {
  const auto frame_size = frame.ContentSize();
  if (frame_size.Width < 2 || frame_size.Height < 2) {
    frame.Close();
    return false;
  }
  if (frame_size.Width != capture_frame_size_.Width ||
      frame_size.Height != capture_frame_size_.Height) {
    frame.Close();
    d3d11_texture_mapped_ = nullptr;
    cached_gpu_frame_.Reset();
    capture_framepool_.Recreate(d3d11_direct_device_, CapturePixelFormat(), 3,
                                frame_size);
    capture_frame_size_ = frame_size;
    display_refresh_hz_ = QueryDisplayRefreshHz();
    return false;
  }

  auto frame_captured =
      GetDXGIInterfaceFromObject<ID3D11Texture2D>(frame.Surface());
  D3D11_TEXTURE2D_DESC desc{};
  frame_captured->GetDesc(&desc);
  if (desc.Width != static_cast<UINT>(frame_size.Width) ||
      desc.Height != static_cast<UINT>(frame_size.Height) ||
      desc.Format != DXGI_FORMAT_B8G8R8A8_UNORM) {
    frame.Close();
    return false;
  }

  const bool copied =
      window_compositor_ && d3d11_device_context_ &&
      window_compositor_->UpdateMainSnapshot(d3d11_device_context_.get(),
                                             frame_captured.get());
  // Immediately release the main FramePool slot so 3-buffer delivery never
  // stalls while associated popups are composited.
  frame.Close();
  return copied;
}

bool WgcSessionImpl::DeliverP010TextureLocked(
    ID3D11Texture2D* fp16_texture, bool has_frame_bounds, int32_t frame_left,
    int32_t frame_top, int32_t frame_bounds_width,
    int32_t frame_bounds_height, bool has_popup,
    const winrt::Windows::Graphics::Capture::Direct3D11CaptureFrame*
        close_after_copy,
    bool* frame_closed_out) {
  if (frame_closed_out) *frame_closed_out = false;
  if (!fp16_texture || !gpu_frames_) return false;
  if (gpu_frames_->HasPersistentReadbackFailure()) {
    LOG_WARN(
        "WGC: session {} disabling GPU frames after persistent readback "
        "failures",
        id_);
    cached_gpu_frame_.Reset();
    gpu_frames_.reset();
    gpu_444_available_.store(false, std::memory_order_release);
    return false;
  }

  cached_gpu_frame_.Reset();
  cached_gpu_frame_ = gpu_frames_->ConvertP010(
      fp16_texture, hdr_white_scale_, MakeWgcHdrMetadata(hdr_output_info_));
  if (!cached_gpu_frame_) {
    if (!gpu_frames_->IsP010Disabled() && close_after_copy) {
      close_after_copy->Close();
      if (frame_closed_out) *frame_closed_out = true;
    }
    return false;
  }

  hdr_tone_mapper_.reset();
  if (close_after_copy) {
    close_after_copy->Close();
    if (frame_closed_out) *frame_closed_out = true;
  }
  if (!observer_) return false;

  const auto* native = cached_gpu_frame_->Descriptor();
  wgc_session_frame out{};
  out.width = native->width;
  out.height = native->height;
  out.row_pitch = 0;
  out.data = nullptr;
  out.cursor_captured = ComputeCursorCaptured();
  out.native_frame = native;
  out.has_frame_bounds = has_frame_bounds;
  out.frame_left = frame_left;
  out.frame_top = frame_top;
  out.frame_bounds_width = frame_bounds_width;
  out.frame_bounds_height = frame_bounds_height;
  out.has_popup = has_popup;
  observer_->OnFrame(out, id_);
  frame_failure_reported_ = false;
  has_delivered_initial_frame_ = true;
  repeat_after_ = std::chrono::steady_clock::now() +
                  ScreenCapturer::kFinalFrameRefreshDelay;
  return true;
}

bool WgcSessionImpl::DeliverSdrTextureLocked(
    ID3D11Texture2D* sdr_texture, bool has_frame_bounds, int32_t frame_left,
    int32_t frame_top, int32_t frame_bounds_width,
    int32_t frame_bounds_height, bool has_popup,
    const winrt::Windows::Graphics::Capture::Direct3D11CaptureFrame*
        close_after_copy) {
  if (!sdr_texture) {
    if (close_after_copy) close_after_copy->Close();
    return false;
  }
  D3D11_TEXTURE2D_DESC sdr_desc{};
  sdr_texture->GetDesc(&sdr_desc);
  if (sdr_desc.Width < 2u || sdr_desc.Height < 2u) {
    if (close_after_copy) close_after_copy->Close();
    return false;
  }

  if (gpu_frames_ && gpu_frames_->HasPersistentReadbackFailure()) {
    LOG_WARN(
        "WGC: session {} disabling GPU NV12 after persistent readback failures",
        id_);
    cached_gpu_frame_.Reset();
    gpu_frames_.reset();
    gpu_444_available_.store(false, std::memory_order_release);
  }

  // Release the cached GPU slot before converting so all 3 shared slots
  // remain available for the asynchronous hardware encoder.
  cached_gpu_frame_.Reset();
  if (native_output_enabled_ && !software_device_ && gpu_frames_ &&
      (!wmf_demand_ || wmf_demand_->TryNative())) {
    const bool want_444 =
        true_color_444_enabled_.load(std::memory_order_acquire);
    if (gpu_frames_->PreferAyuv444() != want_444) {
      gpu_frames_->SetPreferAyuv444(want_444);
    }
    cached_gpu_frame_ = gpu_frames_->Convert(sdr_texture);
    gpu_444_available_.store(!gpu_frames_->IsAyuv444Disabled(),
                             std::memory_order_release);
    if (cached_gpu_frame_) {
      if (close_after_copy) close_after_copy->Close();
      if (observer_) {
        const auto* native = cached_gpu_frame_->Descriptor();
        wgc_session_frame out{};
        out.width = native->width;
        out.height = native->height;
        out.row_pitch = 0;
        out.data = nullptr;
        out.cursor_captured = ComputeCursorCaptured();
        out.native_frame = native;
        out.has_frame_bounds = has_frame_bounds;
        out.frame_left = frame_left;
        out.frame_top = frame_top;
        out.frame_bounds_width = frame_bounds_width;
        out.frame_bounds_height = frame_bounds_height;
        out.has_popup = has_popup;
        observer_->OnFrame(out, id_);
        frame_failure_reported_ = false;
        has_delivered_initial_frame_ = true;
        repeat_after_ = std::chrono::steady_clock::now() +
                        ScreenCapturer::kFinalFrameRefreshDelay;
        return true;
      }
      return false;
    }
  }

  if (d3d11_texture_mapped_) {
    D3D11_TEXTURE2D_DESC mapped_desc{};
    d3d11_texture_mapped_->GetDesc(&mapped_desc);
    if (mapped_desc.Width != sdr_desc.Width ||
        mapped_desc.Height != sdr_desc.Height ||
        mapped_desc.Format != sdr_desc.Format) {
      d3d11_texture_mapped_ = nullptr;
    }
  }
  if (!d3d11_texture_mapped_) {
    HRESULT tex_hr = CreateMappedTexture(sdr_texture);
    if (FAILED(tex_hr)) {
      if (close_after_copy) close_after_copy->Close();
      ReportFrameFailure(tex_hr);
      return false;
    }
  }

  d3d11_device_context_->CopyResource(d3d11_texture_mapped_.get(), sdr_texture);
  if (close_after_copy) close_after_copy->Close();

  D3D11_MAPPED_SUBRESOURCE map_result{};
  HRESULT hr = d3d11_device_context_->Map(d3d11_texture_mapped_.get(), 0,
                                          D3D11_MAP_READ, 0, &map_result);
  if (FAILED(hr)) {
    ReportFrameFailure(hr);
    return false;
  }

  bool delivered = false;
  {
    struct UnmapOnExit {
      ID3D11DeviceContext* context;
      ID3D11Texture2D* texture;
      ~UnmapOnExit() { context->Unmap(texture, 0); }
    } unmap{d3d11_device_context_.get(), d3d11_texture_mapped_.get()};
    if (map_result.pData && observer_) {
      wgc_session_frame out{};
      out.width = static_cast<unsigned int>(sdr_desc.Width);
      out.height = static_cast<unsigned int>(sdr_desc.Height);
      out.row_pitch = map_result.RowPitch;
      out.data = static_cast<const unsigned char*>(map_result.pData);
      out.cursor_captured = ComputeCursorCaptured();
      out.native_frame = nullptr;
      out.has_frame_bounds = has_frame_bounds;
      out.frame_left = frame_left;
      out.frame_top = frame_top;
      out.frame_bounds_width = frame_bounds_width;
      out.frame_bounds_height = frame_bounds_height;
      out.has_popup = has_popup;
      observer_->OnFrame(out, id_);
      frame_failure_reported_ = false;
      has_delivered_initial_frame_ = true;
      repeat_after_ = std::chrono::steady_clock::now() +
                      ScreenCapturer::kFinalFrameRefreshDelay;
      delivered = true;
    }
  }
  return delivered;
}

void WgcSessionImpl::ReportFrameFailure(HRESULT error) {
  repeat_after_ = {};
  if (frame_failure_reported_) return;
  frame_failure_reported_ = true;
  LOG_WARN(
      "WGC: frame processing failed, session={}, window={}, hr=0x{:08X}, "
      "thread={}",
      id_, target_.is_window, static_cast<uint32_t>(error),
      GetCurrentThreadId());
  // Let both normal and secure capture advance to GDI rather than replay a
  // stale image indefinitely after a readback/device failure.
  if (observer_) observer_->OnFrame({}, id_);
}

void WgcSessionImpl::HandleWindowClosedLocked() {
  window_closed_.store(true, std::memory_order_release);
  LOG_INFO("WGC: target window closed on session {}, is_window={}", id_,
           target_.hwnd != nullptr && IsWindow(target_.hwnd) != FALSE);
  StopLocked();
  capture_item_ = nullptr;
  is_initialized_ = false;
  if (observer_) observer_->OnWindowClosed(id_);
}

void WgcSessionImpl::RecoverClosedItemLocked() {
  if (observer_) observer_->OnFrame({}, id_);
  const bool was_paused = is_paused_;
  try {
    CleanUpLocked();
    is_paused_ = was_paused;
    if (InitializeLocked() == 0) {
      int ret = StartCaptureLocked(last_show_cursor_);
      if (ret == 0) {
        OutputDebugStringW(L"WgcSessionImpl::OnClosed: auto recovered");
      } else {
        OutputDebugStringW(L"WgcSessionImpl::OnClosed: recover Start failed");
      }
    } else {
      OutputDebugStringW(
          L"WgcSessionImpl::OnClosed: recover Initialize failed");
    }
  } catch (...) {
    OutputDebugStringW(L"WgcSessionImpl::OnClosed: exception during recover");
  }
}

int WgcSessionImpl::InitializeLocked() {
  if (is_initialized_) return 0;

  frame_failure_reported_ = false;
  d3d11_texture_mapped_ = nullptr;
  cached_gpu_frame_.Reset();
  gpu_frames_.reset();
  wmf_demand_.Reset();
  d3d11_device_.Reset();
  d3d11_device_context_ = nullptr;
  d3d11_direct_device_ = nullptr;
  d3d11_vendor_id_ = 0;
  is_hardware_device_ = false;
  capture_frame_size_ = {};

  try {
    d3d11_direct_device_ = CreateD3D11Device();
    if (target_.is_window)
      capture_item_ = CreateCaptureItemForWindow(target_.hwnd);
    else
      capture_item_ = CreateCaptureItemForMonitor(target_.hmonitor);
    if (!capture_item_) {
      LOG_ERROR("WGC: create capture item returned null");
      return 86;
    }

    // Set up immediate context with multithread protection so hardware encoders
    // (AMD AMF / WMF QSV) and async readbacks can safely access this device.
    if (!d3d11_device_) {
      auto d3d11_device =
          GetDXGIInterfaceFromObject<ID3D11Device>(d3d11_direct_device_);
      d3d11_device_ = d3d11_device.get();
    }
    d3d11_device_->GetImmediateContext(d3d11_device_context_.put());
    if (d3d11_device_context_) {
      Microsoft::WRL::ComPtr<ID3D10Multithread> multithread;
      if (SUCCEEDED(d3d11_device_context_->QueryInterface(
              IID_PPV_ARGS(&multithread)))) {
        multithread->SetMultithreadProtected(TRUE);
      }
    }

  } catch (const winrt::hresult_error& error) {
    LOG_ERROR("WGC: initialize capture failed, hr=0x{:08X}, thread={}",
              static_cast<uint32_t>(error.code().value), GetCurrentThreadId());
    return 86;
  } catch (...) {
    return 86;
  }

  display_refresh_hz_ = QueryDisplayRefreshHz();
  is_initialized_ = true;

  return 0;
}

void WgcSessionImpl::CleanUp() {
  std::lock_guard locker(lock_);

  CleanUpLocked();
}

void WgcSessionImpl::CleanUpLocked() {
  StopLocked();

  capture_item_ = nullptr;
  wmf_demand_.Reset();
  d3d11_device_.Reset();
  d3d11_device_context_ = nullptr;
  d3d11_direct_device_ = nullptr;
  d3d11_vendor_id_ = 0;
  is_hardware_device_ = false;
  capture_frame_size_ = {};
  display_refresh_hz_ = 0;
  is_initialized_ = false;
  is_paused_ = false;
}

LRESULT CALLBACK WindowProc(HWND window, UINT message, WPARAM w_param,
                            LPARAM l_param) {
  return DefWindowProc(window, message, w_param, l_param);
}

// void WgcSessionImpl::message_func() {
//   const std::wstring kClassName = L"am_fake_window";

//   WNDCLASS wc = {};

//   wc.style = CS_HREDRAW | CS_VREDRAW;
//   wc.lpfnWndProc = DefWindowProc;
//   wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
//   wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW);
//   wc.lpszClassName = kClassName.c_str();

//   if (!::RegisterClassW(&wc)) return;

//   hwnd_ = ::CreateWindowW(kClassName.c_str(), nullptr, WS_OVERLAPPEDWINDOW,
//   0,
//                           0, 0, 0, nullptr, nullptr, nullptr, nullptr);
//   MSG msg;
//   while (is_running_) {
//     while (PeekMessage(&msg, NULL, 0, 0, PM_REMOVE)) {
//       if (!is_running_) break;
//       TranslateMessage(&msg);
//       DispatchMessage(&msg);
//     }
//     Sleep(10);
//   }

//   ::CloseWindow(hwnd_);
//   ::DestroyWindow(hwnd_);
// }
}  // namespace crossdesk
