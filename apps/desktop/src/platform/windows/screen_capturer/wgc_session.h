#ifndef _WGC_SESSION_H_
#define _WGC_SESSION_H_

#include <Windows.h>

#include <chrono>
#include <cstdint>
#include <vector>

#include "capture_dirty_rect.h"
#include "minirtc.h"

namespace crossdesk {

class WgcSession {
 public:
  struct wgc_session_frame {
    unsigned int width = 0;
    unsigned int height = 0;
    unsigned int row_pitch = 0;

    const unsigned char* data = nullptr;
    bool cursor_captured = false;
    const MiniRtcNativeVideoFrame* native_frame = nullptr;
    // Frame-bound physical virtual-desktop bounds (RemoteApp window mode).
    bool has_frame_bounds = false;
    int32_t frame_left = 0;
    int32_t frame_top = 0;
    int32_t frame_bounds_width = 0;
    int32_t frame_bounds_height = 0;
    bool has_popup = false;
  };

  class wgc_session_observer {
   public:
    virtual ~wgc_session_observer() {}
    virtual void OnFrame(const wgc_session_frame& frame, int id) = 0;
    virtual void FrameAvailable() = 0;
    virtual void RepeatFrame(
        int id, const MiniRtcNativeVideoFrame* native_frame = nullptr) = 0;
    virtual void OnWindowClosed(int id) { (void)id; }
  };

 public:
  virtual void Release() = 0;

  virtual int Initialize(HWND hwnd) = 0;
  virtual int Initialize(HMONITOR hmonitor) = 0;

  virtual void RegisterObserver(wgc_session_observer* observer) = 0;
  virtual void SetNativeOutput(bool enabled) = 0;
  virtual void SetSoftwareDevice(bool enabled) { (void)enabled; }
  virtual void SetTrueColor444Enabled(bool enabled) { (void)enabled; }
  virtual bool SupportsTrueColor444() const { return false; }
  virtual void SetHdrPassthroughEnabled(bool enabled) { (void)enabled; }
  virtual bool IsCurrentDisplayHdr() const { return false; }
  virtual bool GetCurrentDisplayHdrMetadata(
      MiniRtcHdrMetadata* out_metadata) const {
    (void)out_metadata;
    return false;
  }
  virtual bool ConsumeLatestDirtyRects(std::vector<CaptureDirtyRect>& out) {
    out.clear();
    return false;
  }

  virtual int Start(bool show_cursor) = 0;
  virtual int Stop() = 0;

  virtual int Pause() = 0;
  virtual int Resume() = 0;
  struct SampleResult {
    std::chrono::steady_clock::time_point next_repeat{};
    std::chrono::steady_clock::time_point next_poll{};
    bool delivered_frame = false;
    bool delivered_cursor_frame = false;
    int display_refresh_hz = 0;
  };

  // Returns the next scheduled repeat deadline, whether a frame was produced
  // during this sample, and the target monitor's refresh rate (0 if unknown).
  virtual SampleResult Sample(int fps, bool pointer_changed) = 0;

  virtual bool IsWindowClosed() const { return false; }

  virtual ~WgcSession() {};
};
}  // namespace crossdesk
#endif
