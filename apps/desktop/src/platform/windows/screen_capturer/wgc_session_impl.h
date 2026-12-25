#ifndef _WGC_SESSION_IMPL_H_
#define _WGC_SESSION_IMPL_H_

#include <d3d11_4.h>
#include <wrl/client.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.Capture.h>

#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>

#include "wgc_session.h"

namespace crossdesk {

class HdrToneMapper;
class WgcCaptureDemand;
class WgcNv12Frame;
class WgcNv12Frames;
class WgcWindowCompositor;

class WgcSessionImpl : public WgcSession {
  struct __declspec(uuid("A9B3D012-3DF2-4EE3-B8D1-8695F457D3C1"))
  IDirect3DDxgiInterfaceAccess : ::IUnknown {
    virtual HRESULT __stdcall GetInterface(GUID const& id, void** object) = 0;
  };

  template <typename T>
  inline auto GetDXGIInterfaceFromObject(
      winrt::Windows::Foundation::IInspectable const& object) {
    auto access = object.as<IDirect3DDxgiInterfaceAccess>();
    winrt::com_ptr<T> result;
    winrt::check_hresult(
        access->GetInterface(winrt::guid_of<T>(), result.put_void()));
    return result;
  }

  struct {
    union {
      HWND hwnd;
      HMONITOR hmonitor;
    };
    bool is_window;
  } target_{0};

 public:
  WgcSessionImpl(int id, std::shared_ptr<winrt::handle> frame_event);
  ~WgcSessionImpl() override;

 public:
  void Release() override;

  int Initialize(HWND hwnd) override;
  int Initialize(HMONITOR hmonitor) override;

  void RegisterObserver(wgc_session_observer* observer) override;
  void SetNativeOutput(bool enabled) override;
  void SetSoftwareDevice(bool enabled) override;

  int Start(bool show_cursor) override;
  int Stop() override;

  int Pause() override;
  int Resume() override;
  SampleResult Sample(int fps, bool pointer_changed) override;
  bool IsWindowClosed() const override {
    return window_closed_.load(std::memory_order_acquire);
  }

 private:
  auto CreateD3D11Device();
  auto CreateCaptureItemForWindow(HWND hwnd);
  auto CreateCaptureItemForMonitor(HMONITOR hmonitor);

  HRESULT CreateMappedTexture(ID3D11Texture2D* source);
  bool ComputeCursorCaptured() const;
  int QueryDisplayRefreshHz() const;
  winrt::Windows::Graphics::DirectX::DirectXPixelFormat CapturePixelFormat() const;
  void RecoverClosedItemLocked();
  void HandleWindowClosedLocked();
  bool ReadFrameLocked(const winrt::Windows::Graphics::Capture::Direct3D11CaptureFrame& frame);
  bool ConsumeMainFrameForCompositeLocked(
      const winrt::Windows::Graphics::Capture::Direct3D11CaptureFrame& frame);
  bool DeliverSdrTextureLocked(
      ID3D11Texture2D* sdr_texture, bool has_frame_bounds, int32_t frame_left,
      int32_t frame_top, int32_t frame_bounds_width,
      int32_t frame_bounds_height, bool has_popup,
      const winrt::Windows::Graphics::Capture::Direct3D11CaptureFrame*
          close_after_copy);

  int InitializeLocked();
  void ReportFrameFailure(HRESULT error);
  int StartLocked(bool show_cursor);
  int StartCaptureLocked(bool show_cursor);
  void StopLocked();
  void CleanUp();
  void CleanUpLocked();

  // void message_func();

 private:
  int id_ = -1;
  std::mutex lock_;
  bool is_initialized_ = false;
  bool is_running_ = false;
  bool is_paused_ = false;
  bool restart_on_sample_ = false;
  bool last_show_cursor_ = false;
  bool native_output_enabled_ = true;
  bool software_device_ = false;
  bool is_hardware_device_ = false;
  UINT d3d11_vendor_id_ = 0;
  bool frame_failure_reported_ = false;
  std::atomic<bool> window_closed_{false};
  int applied_fps_ = 0;
  int applied_refresh_hz_ = -1;
  int display_refresh_hz_ = 0;
  std::chrono::steady_clock::time_point repeat_after_{};
  std::chrono::steady_clock::time_point next_hdr_check_{};
  float hdr_white_scale_ = 0;
  std::unique_ptr<HdrToneMapper> hdr_tone_mapper_;
  std::unique_ptr<WgcWindowCompositor> window_compositor_;
  Microsoft::WRL::ComPtr<ID3D11Device> d3d11_device_;
  Microsoft::WRL::ComPtr<WgcCaptureDemand> wmf_demand_;
  std::unique_ptr<WgcNv12Frames> gpu_frames_;
  Microsoft::WRL::ComPtr<WgcNv12Frame> cached_gpu_frame_;
  // Each pool has its own mailbox. WinRT callbacks never acquire the session
  // lock, which may be held across frame pool recreation or shutdown.
  struct FrameMailbox {
    void Pause();
    std::mutex mutex;
    winrt::Windows::Graphics::Capture::Direct3D11CaptureFrame frame{nullptr};
    HRESULT error = S_OK;
    bool closed = false;
    bool paused = false;
  };
  std::shared_ptr<FrameMailbox> mailbox_;
  std::shared_ptr<winrt::handle> frame_event_;

  wgc_session_observer* observer_ = nullptr;

  // wgc
  winrt::Windows::Graphics::Capture::GraphicsCaptureItem capture_item_{nullptr};
  winrt::Windows::Graphics::Capture::GraphicsCaptureSession capture_session_{
      nullptr};
  winrt::Windows::Graphics::SizeInt32 capture_frame_size_;

  winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice
      d3d11_direct_device_{nullptr};
  winrt::com_ptr<ID3D11DeviceContext> d3d11_device_context_{nullptr};
  winrt::com_ptr<ID3D11Texture2D> d3d11_texture_mapped_{nullptr};

  winrt::Windows::Graphics::Capture::Direct3D11CaptureFramePool
      capture_framepool_{nullptr};
  winrt::Windows::Graphics::Capture::Direct3D11CaptureFramePool::
      FrameArrived_revoker capture_framepool_trigger_;
  winrt::Windows::Graphics::Capture::GraphicsCaptureItem::Closed_revoker
      capture_close_trigger_;
};

// template <typename T>
// inline auto WgcSessionImpl::GetDXGIInterfaceFromObject(
//     winrt::Windows::Foundation::IInspectable const &object) {
//   auto access = object.as<IDirect3DDxgiInterfaceAccess>();
//   winrt::com_ptr<T> result;
//   winrt::check_hresult(
//       access->GetInterface(winrt::guid_of<T>(), result.put_void()));
//   return result;
// }
}  // namespace crossdesk
#endif
