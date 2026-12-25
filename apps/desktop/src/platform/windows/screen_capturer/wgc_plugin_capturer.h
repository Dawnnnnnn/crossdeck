/*
 * @Author: DI JUNKUN
 * @Date: 2026-11-09
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _WGC_PLUGIN_CAPTURER_H_
#define _WGC_PLUGIN_CAPTURER_H_

#include <Windows.h>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>
#include "capture_dirty_rect.h"
#include "captured_cursor_state.h"
#include "wgc_plugin_api.h"

namespace crossdesk {
class WgcPluginCapturer final : public ScreenCapturer {
 public:
  using CreateFn = ScreenCapturer* (*)();
  using DestroyFn = void (*)(ScreenCapturer*);
  using SetCursorFn = decltype(&CrossDeskSetWgcCursorCapture);
  using FrameCursorFn = decltype(&CrossDeskWgcFrameCapturesCursor);
  using FrameBoundsFn = decltype(&CrossDeskWgcFrameBounds);
  using CreateWindowFn = decltype(&CrossDeskCreateWgcWindowCapturer);
  using SetTargetWindowFn = decltype(&CrossDeskSetWgcTargetWindow);
  using GetWindowStateFn = decltype(&CrossDeskGetWgcWindowState);
  using SetSoftwareDeviceFn = decltype(&CrossDeskSetWgcSoftwareDevice);
  using SetTrueColor444Fn = decltype(&CrossDeskSetWgcTrueColor444);
  using SupportsTrueColor444Fn = decltype(&CrossDeskSupportsWgcTrueColor444);
  using SetHdrPassthroughFn = decltype(&CrossDeskSetWgcHdrPassthrough);
  using GetHdrMetadataFn = decltype(&CrossDeskGetWgcHdrMetadata);
  using ConsumeDirtyRectsFn = decltype(&CrossDeskConsumeWgcDirtyRects);

  // Creates a WGC capturer bound to a single application window (RemoteApp mode).
  // Returns nullptr if the loaded wgc_plugin.dll does not export window capture.
  static std::unique_ptr<WgcPluginCapturer> CreateForWindow(
      HWND hwnd, const std::atomic<int>* frame_rate = nullptr) {
    if (!hwnd) return nullptr;
    wchar_t module_path[MAX_PATH] = {0};
    const DWORD len = GetModuleFileNameW(nullptr, module_path, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) {
      return nullptr;
    }
    const auto plugin_path =
        std::filesystem::path(module_path).parent_path() / L"wgc_plugin.dll";

    HMODULE module = LoadLibraryW(plugin_path.c_str());
    if (!module) {
      return nullptr;
    }

    auto create_window_fn = reinterpret_cast<CreateWindowFn>(
        GetProcAddress(module, "CrossDeskCreateWgcWindowCapturer"));
    auto destroy_fn = reinterpret_cast<DestroyFn>(
        GetProcAddress(module, "CrossDeskDestroyWgcCapturer"));
    if (!create_window_fn || !destroy_fn) {
      FreeLibrary(module);
      return nullptr;
    }

    const CrossDeskWgcReadFrameRate read_rate = [](const void* context) {
      return static_cast<const std::atomic<int>*>(context)->load(
          std::memory_order_relaxed);
    };
    const uint64_t hwnd_id =
        static_cast<uint64_t>(reinterpret_cast<uintptr_t>(hwnd));
    ScreenCapturer* impl = create_window_fn(
        hwnd_id, frame_rate ? read_rate : nullptr, frame_rate);
    if (!impl) {
      FreeLibrary(module);
      return nullptr;
    }

    return std::unique_ptr<WgcPluginCapturer>(
        new WgcPluginCapturer(module, impl, destroy_fn));
  }

  // The rate source, when supplied, outlives the plugin instance.
  static std::unique_ptr<ScreenCapturer> Create(const std::atomic<int>* frame_rate = nullptr) {
    wchar_t module_path[MAX_PATH] = {0};
    const DWORD len = GetModuleFileNameW(nullptr, module_path, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) {
      return nullptr;
    }
    const auto plugin_path =
        std::filesystem::path(module_path).parent_path() / L"wgc_plugin.dll";

    HMODULE module = LoadLibraryW(plugin_path.c_str());
    if (!module) {
      return nullptr;
    }

    auto create_fn = reinterpret_cast<CreateFn>(
        GetProcAddress(module, "CrossDeskCreateWgcCapturer"));
    auto destroy_fn = reinterpret_cast<DestroyFn>(
        GetProcAddress(module, "CrossDeskDestroyWgcCapturer"));
    if (!create_fn || !destroy_fn) {
      FreeLibrary(module);
      return nullptr;
    }

    auto create_with_rate = reinterpret_cast<decltype(&CrossDeskCreateWgcCapturerWithFrameRate)>(
        GetProcAddress(module, "CrossDeskCreateWgcCapturerWithFrameRate"));
    const auto read_rate = [](const void* context) {
      return static_cast<const std::atomic<int>*>(context)->load(std::memory_order_relaxed);
    };
    ScreenCapturer* impl = frame_rate && create_with_rate
        ? create_with_rate(read_rate, frame_rate) : create_fn();
    if (!impl) {
      FreeLibrary(module);
      return nullptr;
    }

    return std::unique_ptr<ScreenCapturer>(
        new WgcPluginCapturer(module, impl, destroy_fn));
  }

  ~WgcPluginCapturer() override {
    destroy_fn_(impl_);
    FreeLibrary(module_);
  }

  int Init(const int fps, cb_desktop_data cb) override {
    return impl_->Init(fps, [this, cb = std::move(cb)](
        unsigned char* data, int size, int width, int height,
        const char* stream_id, const MiniRtcNativeVideoFrame* native_frame) {
      if (size == ScreenCapturer::kDisplayTopologyChanged) {
        SyncMonitorIndexFromDisplays(impl_->GetDisplayInfoList());
      } else if (size > 0 && stream_id) {
        SyncMonitorIndexFromStreamId(stream_id);
      }
      bool embedded = false;
      if (frame_cursor_fn_) {
        embedded = frame_cursor_fn_();
      } else if (legacy_capture_cursor_.load(std::memory_order_relaxed)) {
        CURSORINFO info{};
        info.cbSize = sizeof(info);
        embedded = GetCursorInfo(&info) && (info.flags & CURSOR_SHOWING) != 0;
      }
      // The plugin has its own globals. Bridge only this callback's metadata
      // into the executable before the wrapper accepts/publishes the frame.
      const char* method =
          software_device_.load(std::memory_order_relaxed) ? "WGC (WARP)"
                                                           : "WGC";
      CapturedFrameScope frame_scope(
          {embedded, frame_repeat_fn_ && frame_repeat_fn_(), method});
      cb(data, size, width, height, stream_id, native_frame);
    });
  }
  int Destroy() override { return impl_->Destroy(); }
  int Start(bool show_cursor) override {
    if (!frame_cursor_fn_) {
      legacy_capture_cursor_.store(show_cursor, std::memory_order_relaxed);
    }
    return impl_->Start(show_cursor);
  }
  bool ReportsIdleFrames() const { return frame_repeat_fn_ != nullptr; }
  bool SetPointerRefresh(bool enabled) {
    if (!pointer_refresh_fn_) return false;
    pointer_refresh_fn_(impl_, enabled);
    return true;
  }
  bool SetNativeOutput(bool enabled) {
    if (!native_output_fn_) return false;
    native_output_fn_(impl_, enabled);
    return true;
  }
  bool SupportsSoftwareDevice() const { return software_device_fn_ != nullptr; }
  bool IsSoftwareDevice() const {
    return software_device_.load(std::memory_order_relaxed);
  }
  bool SetSoftwareDevice(bool enabled) {
    if (!software_device_fn_) return false;
    software_device_fn_(impl_, enabled);
    software_device_.store(enabled, std::memory_order_relaxed);
    return true;
  }
  bool SupportsTrueColor444Capture() const override { return false; }
  bool SupportsPluginTrueColor444Capture() const {
    if (software_device_.load(std::memory_order_relaxed) || !supports_444_fn_) {
      return false;
    }
    return supports_444_fn_(impl_);
  }
  bool SetTrueColor444Enabled(bool enabled) override {
    if (enabled && !SupportsPluginTrueColor444Capture()) {
      true_color_444_.store(false, std::memory_order_relaxed);
      return false;
    }
    if (!set_444_fn_) {
      true_color_444_.store(false, std::memory_order_relaxed);
      return !enabled;
    }
    const bool ok = set_444_fn_(impl_, enabled);
    true_color_444_.store(ok && enabled, std::memory_order_relaxed);
    return ok;
  }
  bool IsTrueColor444Enabled() const override {
    return true_color_444_.load(std::memory_order_relaxed) &&
           SupportsPluginTrueColor444Capture();
  }
  bool SetHdrPassthroughEnabled(bool enabled) override {
    hdr_passthrough_.store(enabled, std::memory_order_release);
    if (!set_hdr_passthrough_fn_) return !enabled;
    return set_hdr_passthrough_fn_(impl_, enabled);
  }
  bool IsHdrPassthroughEnabled() const override {
    return hdr_passthrough_.load(std::memory_order_acquire) &&
           set_hdr_passthrough_fn_ != nullptr;
  }
  bool IsCurrentDisplayHdr() const override {
    if (!get_hdr_metadata_fn_) return false;
    return get_hdr_metadata_fn_(impl_, nullptr);
  }
  bool GetCurrentDisplayHdrMetadata(
      MiniRtcHdrMetadata* out_metadata) const override {
    if (!out_metadata) return false;
    *out_metadata = {};
    if (!get_hdr_metadata_fn_) return false;
    return get_hdr_metadata_fn_(impl_, out_metadata);
  }
  bool ConsumeLatestDirtyRects(std::vector<CaptureDirtyRect>& out) {
    out.clear();
    if (!consume_dirty_rects_fn_) return false;
    CrossDeskCaptureDirtyRect stack_rects[32] = {};
    uint32_t count = 0;
    if (!consume_dirty_rects_fn_(impl_, stack_rects, 32u, &count) ||
        count == 0u) {
      return false;
    }
    const uint32_t copy_count = count < 32u ? count : 32u;
    out.reserve(copy_count);
    for (uint32_t i = 0; i < copy_count; ++i) {
      out.push_back({stack_rects[i].left, stack_rects[i].top,
                     stack_rects[i].right, stack_rects[i].bottom});
    }
    return !out.empty();
  }
  bool SupportsWindowCapture() const {
    return set_target_window_fn_ != nullptr && get_window_state_fn_ != nullptr;
  }
  int SetTargetWindow(HWND hwnd) {
    if (!set_target_window_fn_) return -1;
    return set_target_window_fn_(
        impl_, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(hwnd)));
  }
  bool GetWindowState(CrossDeskWgcWindowState* out_state) const {
    if (!get_window_state_fn_ || !out_state) return false;
    return get_window_state_fn_(impl_, out_state);
  }
  bool GetCurrentFrameBounds(int32_t* left, int32_t* top,
                             int32_t* width, int32_t* height,
                             bool* has_popup) const {
    if (!frame_bounds_fn_) return false;
    return frame_bounds_fn_(left, top, width, height, has_popup);
  }
  int SetCursorCapture(bool enabled) {
    if (set_cursor_fn_) return set_cursor_fn_(impl_, enabled);
    // Older plugins only apply the cursor setting at startup.
    const int ret = impl_->Stop();
    return ret == 0 ? Start(enabled) : ret;
  }
  int Stop() override { return impl_->Stop(); }
  int Pause(int monitor_index) override {
    return impl_->Pause(monitor_index);
  }
  int Resume(int monitor_index) override {
    return impl_->Resume(monitor_index);
  }
  std::vector<DisplayInfo> GetDisplayInfoList() override {
    auto displays = impl_->GetDisplayInfoList();
    SyncMonitorIndexFromDisplays(displays);
    return displays;
  }
  int GetCurrentMonitorIndex() const override { return monitor_index_.load(); }
  int SwitchTo(int monitor_index) override {
    const int result = impl_->SwitchTo(monitor_index);
    if (result == 0) {
      monitor_index_.store(monitor_index, std::memory_order_relaxed);
      const auto displays = impl_->GetDisplayInfoList();
      if (monitor_index >= 0 &&
          monitor_index < static_cast<int>(displays.size())) {
        std::lock_guard<std::mutex> lock(monitor_state_mutex_);
        selected_display_name_ = displays[monitor_index].name;
      }
    }
    return result;
  }
  int ResetToInitialMonitor() override {
    const int result = impl_->ResetToInitialMonitor();
    if (result == 0) {
      const auto displays = impl_->GetDisplayInfoList();
      int resolved = 0;
      for (int i = 0; i < static_cast<int>(displays.size()); ++i) {
        if (displays[i].is_primary && displays[i].handle != nullptr) {
          resolved = i;
          break;
        }
      }
      monitor_index_.store(resolved, std::memory_order_relaxed);
      std::lock_guard<std::mutex> lock(monitor_state_mutex_);
      selected_display_name_ =
          (resolved >= 0 && resolved < static_cast<int>(displays.size()))
              ? displays[resolved].name
              : std::string{};
    }
    return result;
  }

 private:
  void SyncMonitorIndexFromStreamId(const char* stream_id) {
    constexpr const char kPrefix[] = "Display";
    constexpr size_t kPrefixLen = sizeof(kPrefix) - 1;
    if (!stream_id || std::strncmp(stream_id, kPrefix, kPrefixLen) != 0) return;
    const char* digits = stream_id + kPrefixLen;
    if (!*digits) return;
    char* end = nullptr;
    const long parsed = std::strtol(digits, &end, 10);
    if (end == digits || *end != '\0' || parsed < 0 || parsed > 64) return;
    const int idx = static_cast<int>(parsed);
    if (monitor_index_.load(std::memory_order_relaxed) != idx) {
      monitor_index_.store(idx, std::memory_order_relaxed);
      const auto displays = impl_->GetDisplayInfoList();
      if (idx < static_cast<int>(displays.size())) {
        std::lock_guard<std::mutex> lock(monitor_state_mutex_);
        selected_display_name_ = displays[idx].name;
      }
    }
  }

  void SyncMonitorIndexFromDisplays(const std::vector<DisplayInfo>& displays) {
    if (displays.empty()) return;
    std::lock_guard<std::mutex> lock(monitor_state_mutex_);
    const int current = monitor_index_.load(std::memory_order_relaxed);
    if (!selected_display_name_.empty()) {
      for (int i = 0; i < static_cast<int>(displays.size()); ++i) {
        if (displays[i].name == selected_display_name_ &&
            displays[i].handle != nullptr) {
          monitor_index_.store(i, std::memory_order_relaxed);
          return;
        }
      }
    }
    if (current >= 0 && current < static_cast<int>(displays.size()) &&
        displays[current].handle != nullptr) {
      if (selected_display_name_.empty()) {
        selected_display_name_ = displays[current].name;
      }
      return;
    }
    for (int i = 0; i < static_cast<int>(displays.size()); ++i) {
      if (displays[i].handle != nullptr) {
        monitor_index_.store(i, std::memory_order_relaxed);
        selected_display_name_ = displays[i].name;
        return;
      }
    }
  }
  WgcPluginCapturer(HMODULE module, ScreenCapturer* impl, DestroyFn destroy_fn)
      : module_(module), impl_(impl), destroy_fn_(destroy_fn) {
    set_cursor_fn_ = reinterpret_cast<SetCursorFn>(
        GetProcAddress(module, "CrossDeskSetWgcCursorCapture"));
    frame_cursor_fn_ = reinterpret_cast<FrameCursorFn>(
        GetProcAddress(module, "CrossDeskWgcFrameCapturesCursor"));
    frame_repeat_fn_ = reinterpret_cast<decltype(frame_repeat_fn_)>(
        GetProcAddress(module, "CrossDeskWgcFrameIsRepeat"));
    pointer_refresh_fn_ = reinterpret_cast<decltype(pointer_refresh_fn_)>(
        GetProcAddress(module, "CrossDeskSetWgcPointerRefresh"));
    native_output_fn_ = reinterpret_cast<decltype(native_output_fn_)>(
        GetProcAddress(module, "CrossDeskSetWgcNativeOutput"));
    software_device_fn_ = reinterpret_cast<SetSoftwareDeviceFn>(
        GetProcAddress(module, "CrossDeskSetWgcSoftwareDevice"));
    set_target_window_fn_ = reinterpret_cast<SetTargetWindowFn>(
        GetProcAddress(module, "CrossDeskSetWgcTargetWindow"));
    get_window_state_fn_ = reinterpret_cast<GetWindowStateFn>(
        GetProcAddress(module, "CrossDeskGetWgcWindowState"));
    frame_bounds_fn_ = reinterpret_cast<FrameBoundsFn>(
        GetProcAddress(module, "CrossDeskWgcFrameBounds"));
    set_444_fn_ = reinterpret_cast<SetTrueColor444Fn>(
        GetProcAddress(module, "CrossDeskSetWgcTrueColor444"));
    supports_444_fn_ = reinterpret_cast<SupportsTrueColor444Fn>(
        GetProcAddress(module, "CrossDeskSupportsWgcTrueColor444"));
    set_hdr_passthrough_fn_ = reinterpret_cast<SetHdrPassthroughFn>(
        GetProcAddress(module, "CrossDeskSetWgcHdrPassthrough"));
    get_hdr_metadata_fn_ = reinterpret_cast<GetHdrMetadataFn>(
        GetProcAddress(module, "CrossDeskGetWgcHdrMetadata"));
    consume_dirty_rects_fn_ = reinterpret_cast<ConsumeDirtyRectsFn>(
        GetProcAddress(module, "CrossDeskConsumeWgcDirtyRects"));
    // Use the legacy restart path unless both parts of the extension exist.
    if (!frame_cursor_fn_) set_cursor_fn_ = nullptr;
  }

  // Create() validates these before constructing the wrapper.
  HMODULE module_;
  ScreenCapturer* impl_;
  DestroyFn destroy_fn_;
  decltype(&CrossDeskSetWgcPointerRefresh) pointer_refresh_fn_ = nullptr;
  decltype(&CrossDeskSetWgcNativeOutput) native_output_fn_ = nullptr;
  SetSoftwareDeviceFn software_device_fn_ = nullptr;
  std::atomic<bool> software_device_{false};
  decltype(&CrossDeskWgcFrameIsRepeat) frame_repeat_fn_ = nullptr;
  SetTargetWindowFn set_target_window_fn_ = nullptr;
  GetWindowStateFn get_window_state_fn_ = nullptr;
  SetCursorFn set_cursor_fn_ = nullptr;
  FrameCursorFn frame_cursor_fn_ = nullptr;
  FrameBoundsFn frame_bounds_fn_ = nullptr;
  SetTrueColor444Fn set_444_fn_ = nullptr;
  SupportsTrueColor444Fn supports_444_fn_ = nullptr;
  SetHdrPassthroughFn set_hdr_passthrough_fn_ = nullptr;
  GetHdrMetadataFn get_hdr_metadata_fn_ = nullptr;
  ConsumeDirtyRectsFn consume_dirty_rects_fn_ = nullptr;
  std::atomic<bool> true_color_444_{false};
  std::atomic<bool> hdr_passthrough_{false};
  std::atomic<bool> legacy_capture_cursor_{false};
  // WGC starts on slot zero. Track successful switches and topology updates
  // here so a hot-plug refresh keeps monitor_index_ synchronized even with
  // older plugin vtables.
  std::atomic<int> monitor_index_{0};
  std::mutex monitor_state_mutex_;
  std::string selected_display_name_;
};

}  // namespace crossdesk

#endif
