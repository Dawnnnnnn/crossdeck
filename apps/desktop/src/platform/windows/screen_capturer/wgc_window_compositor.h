/*
 * Copyright (c) 2026 CrossDeck Contributors, All Rights Reserved.
 */

#ifndef _WGC_WINDOW_COMPOSITOR_H_
#define _WGC_WINDOW_COMPOSITOR_H_

#include <Windows.h>
#include <Windows.Graphics.Capture.Interop.h>
#include <d3d11_4.h>
#include <d3dcompiler.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
#include <winrt/Windows.Security.Authorization.AppCapabilityAccess.h>
#include <wrl/client.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "rd_log.h"
#include "wgc_window_family.h"

#ifndef PW_RENDERFULLCONTENT
#define PW_RENDERFULLCONTENT 0x00000002u
#endif

#ifndef LOAD_LIBRARY_SEARCH_SYSTEM32
#define LOAD_LIBRARY_SEARCH_SYSTEM32 0x00000800u
#endif

namespace crossdesk {

namespace detail {

// Dynamic resolver for gdi32.dll so wgc_plugin.dll never introduces a static
// gdi32.lib link dependency.
struct WgcDynamicGdiApi {
  using CreateCompatibleDcFn = HDC(WINAPI*)(HDC);
  using DeleteDcFn = BOOL(WINAPI*)(HDC);
  using CreateDibSectionFn = HBITMAP(WINAPI*)(HDC, const BITMAPINFO*, UINT,
                                              VOID**, HANDLE, DWORD);
  using SelectObjectFn = HGDIOBJ(WINAPI*)(HDC, HGDIOBJ);
  using DeleteObjectFn = BOOL(WINAPI*)(HGDIOBJ);
  using GdiFlushFn = BOOL(WINAPI*)();

  HMODULE module = nullptr;
  CreateCompatibleDcFn create_compatible_dc = nullptr;
  DeleteDcFn delete_dc = nullptr;
  CreateDibSectionFn create_dib_section = nullptr;
  SelectObjectFn select_object = nullptr;
  DeleteObjectFn delete_object = nullptr;
  GdiFlushFn gdi_flush = nullptr;

  WgcDynamicGdiApi() {
    module = LoadLibraryExW(L"gdi32.dll", nullptr,
                            LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!module) module = GetModuleHandleW(L"gdi32.dll");
    if (!module) module = LoadLibraryW(L"gdi32.dll");
    if (!module) return;
    create_compatible_dc = reinterpret_cast<CreateCompatibleDcFn>(
        GetProcAddress(module, "CreateCompatibleDC"));
    delete_dc =
        reinterpret_cast<DeleteDcFn>(GetProcAddress(module, "DeleteDC"));
    create_dib_section = reinterpret_cast<CreateDibSectionFn>(
        GetProcAddress(module, "CreateDIBSection"));
    select_object = reinterpret_cast<SelectObjectFn>(
        GetProcAddress(module, "SelectObject"));
    delete_object = reinterpret_cast<DeleteObjectFn>(
        GetProcAddress(module, "DeleteObject"));
    gdi_flush =
        reinterpret_cast<GdiFlushFn>(GetProcAddress(module, "GdiFlush"));
  }

  bool ready() const {
    return create_compatible_dc != nullptr && delete_dc != nullptr &&
           create_dib_section != nullptr && select_object != nullptr &&
           delete_object != nullptr;
  }
};

inline const WgcDynamicGdiApi& GetWgcDynamicGdiApi() {
  static const WgcDynamicGdiApi api;
  return api;
}

inline constexpr char kWgcCompositeShader[] = R"hlsl(
cbuffer CompositeQuadConstants : register(b0) {
  float4 dstNdcRect;
  float4 srcUvRect;
  float4 flags;
};

struct VsOut {
  float4 pos : SV_Position;
  float2 uv  : TEXCOORD0;
};

VsOut CompositeVS(uint vertexId : SV_VertexID) {
  float2 corner = float2((vertexId & 1u) != 0u ? 1.0 : 0.0,
                         (vertexId & 2u) != 0u ? 1.0 : 0.0);
  VsOut output;
  output.pos = float4(lerp(dstNdcRect.x, dstNdcRect.z, corner.x),
                      lerp(dstNdcRect.y, dstNdcRect.w, corner.y),
                      0.0, 1.0);
  output.uv = float2(lerp(srcUvRect.x, srcUvRect.z, corner.x),
                     lerp(srcUvRect.y, srcUvRect.w, corner.y));
  return output;
}

Texture2D<float4> layerTexture : register(t0);
SamplerState layerSampler : register(s0);

float4 CompositePS(VsOut input) : SV_Target {
  float4 color = layerTexture.Sample(layerSampler, input.uv);
  if (flags.x > 0.5) {
    return float4(color.rgb, 1.0);
  }
  return color;
}
)hlsl";

struct __declspec(uuid("A9B3D012-3DF2-4EE3-B8D1-8695F457D3C1"))
WgcCompositorDxgiAccess : ::IUnknown {
  virtual HRESULT __stdcall GetInterface(GUID const& id, void** object) = 0;
};

inline winrt::com_ptr<ID3D11Texture2D> GetD3D11TextureFromWgcSurface(
    const winrt::Windows::Foundation::IInspectable& surface) {
  auto access = surface.as<WgcCompositorDxgiAccess>();
  winrt::com_ptr<ID3D11Texture2D> texture;
  winrt::check_hresult(
      access->GetInterface(winrt::guid_of<ID3D11Texture2D>(),
                           texture.put_void()));
  return texture;
}

inline void ApplyPopupBorderPreference(
    const winrt::Windows::Graphics::Capture::GraphicsCaptureSession& session) {
#ifdef ____x_ABI_CWindows_CGraphics_CCapture_CIGraphicsCaptureSession3_INTERFACE_DEFINED__
  using namespace winrt::Windows::Security::Authorization::AppCapabilityAccess;
  try {
    auto border = session.try_as<
        winrt::Windows::Graphics::Capture::IGraphicsCaptureSession3>();
    if (!border) return;
    const auto access =
        AppCapability::Create(L"graphicsCaptureWithoutBorder").CheckAccess();
    if (access == AppCapabilityAccessStatus::Allowed) {
      border.IsBorderRequired(false);
    }
  } catch (...) {
  }
#else
  (void)session;
#endif
}

}  // namespace detail

// Same-ID3D11Device GPU multi-window compositor for RemoteApp window families.
// Zero-overhead bypass when no associated popup/menu/dialog is visible.
class WgcWindowCompositor {
 public:
  using Clock = std::chrono::steady_clock;

  struct PollResult {
    bool active = false;
    bool transitioned_to_active = false;
    bool transitioned_to_idle = false;
    bool dirty = false;
    WgcPixelRect main_ext{};
    WgcPixelRect main_raw{};
    WgcPixelRect canvas_rect{};
    Clock::time_point next_poll{};
  };

  WgcWindowCompositor(
      HWND main_hwnd, ID3D11Device* device,
      winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice
          direct_device,
      std::shared_ptr<winrt::handle> frame_event)
      : main_hwnd_(main_hwnd),
        device_(device),
        direct_device_(std::move(direct_device)),
        frame_event_(std::move(frame_event)) {}

  ~WgcWindowCompositor() { ResetAll(); }

  WgcWindowCompositor(const WgcWindowCompositor&) = delete;
  WgcWindowCompositor& operator=(const WgcWindowCompositor&) = delete;

  bool IsActive() const { return debounce_.IsActive(); }
  bool HasMainSnapshot() const {
    return main_snapshot_bgra_ != nullptr && main_snapshot_srv_ != nullptr &&
           main_snapshot_width_ > 0 && main_snapshot_height_ > 0;
  }
  ID3D11Texture2D* MainSnapshotTexture() const {
    return main_snapshot_bgra_.Get();
  }
  const WgcPixelRect& LastMainExt() const { return last_main_ext_; }
  const WgcPixelRect& LastMainRaw() const { return last_main_raw_; }
  const WgcPixelRect& LastCanvasRect() const { return last_canvas_rect_; }

  bool IsPointInVisiblePopup(POINT pt) const {
    if (!debounce_.IsActive()) return false;
    for (const auto& popup : last_popups_) {
      if (pt.x >= popup.ext_rect.left && pt.x < popup.ext_rect.right() &&
          pt.y >= popup.ext_rect.top && pt.y < popup.ext_rect.bottom()) {
        return true;
      }
    }
    return false;
  }

  void ResetMainSnapshot() {
    main_snapshot_srv_.Reset();
    main_snapshot_bgra_.Reset();
    main_snapshot_width_ = 0;
    main_snapshot_height_ = 0;
    main_snapshot_force_opaque_ = false;
  }

  void ReleasePopupsAndCanvas() {
    for (auto& kv : popup_entries_) {
      ClosePopupEntry(*kv.second);
    }
    popup_entries_.clear();
    last_popups_.clear();
    composite_rtv_.Reset();
    composite_bgra_.Reset();
    composite_width_ = 0;
    composite_height_ = 0;
    last_canvas_rect_ = {};
  }

  void ResetAll() {
    debounce_.Reset();
    ReleasePopupsAndCanvas();
    ResetMainSnapshot();
    next_family_scan_ = {};
  }

  bool UpdateMainSnapshot(ID3D11DeviceContext* context,
                          ID3D11Texture2D* source) {
    if (!device_ || !context || !source) return false;
    D3D11_TEXTURE2D_DESC desc{};
    source->GetDesc(&desc);
    if (desc.Width < 2u || desc.Height < 2u ||
        desc.Format != DXGI_FORMAT_B8G8R8A8_UNORM) {
      return false;
    }
    if (!EnsureShaderResourceTexture(main_snapshot_bgra_, main_snapshot_srv_,
                                     main_snapshot_width_,
                                     main_snapshot_height_, desc.Width,
                                     desc.Height)) {
      return false;
    }
    context->CopyResource(main_snapshot_bgra_.Get(), source);
    main_snapshot_force_opaque_ = false;
    return true;
  }

  bool WarmupMainSnapshotWithPrintWindow(ID3D11DeviceContext* context) {
    if (!device_ || !context || !main_hwnd_ || !IsWindow(main_hwnd_)) {
      return false;
    }
    const LONG_PTR ex_style = GetWindowLongPtrW(main_hwnd_, GWL_EXSTYLE);
    const bool is_layered =
        (static_cast<uintptr_t>(ex_style) & kWgcExStyleLayered) != 0;
    return CaptureWindowWithPrintWindow(
        context, main_hwnd_, is_layered, main_snapshot_bgra_,
        main_snapshot_srv_, main_snapshot_width_, main_snapshot_height_,
        main_snapshot_force_opaque_);
  }

  // Polls the window family (throttled to ~33-40ms unless a popup WGC frame
  // arrived), maintains popup capture entries, and drains popup frames.
  PollResult Poll(ID3D11DeviceContext* context, Clock::time_point now,
                  bool pointer_changed, bool main_frame_arrived) {
    PollResult out{};
    const bool popup_closed_pending = HasClosedPopupWgcEntry();
    const auto scan_interval = debounce_.IsActive()
                                   ? std::chrono::milliseconds(33)
                                   : std::chrono::milliseconds(40);
    const bool should_scan =
        (next_family_scan_ == Clock::time_point{}) || now >= next_family_scan_ ||
        popup_closed_pending ||
        (main_frame_arrived &&
         now + std::chrono::milliseconds(16) >= next_family_scan_);

    bool topology_changed = false;
    if (should_scan) {
      next_family_scan_ = now + scan_interval;
      WgcWindowFamilySnapshot snapshot{};
      if (!EnumerateWgcWindowFamilyWin32(main_hwnd_, &snapshot,
                                         kMaxTrackedPopups)) {
        if (debounce_.IsActive()) {
          debounce_.Reset();
          ReleasePopupsAndCanvas();
          out.active = false;
          out.transitioned_to_idle = true;
          out.next_poll = now + std::chrono::milliseconds(40);
          return out;
        }
        out.next_poll = now + std::chrono::milliseconds(40);
        return out;
      }

      last_main_ext_ = snapshot.main_ext;
      last_main_raw_ = snapshot.main_raw;
      last_virtual_desktop_ = snapshot.virtual_desktop;

      WgcPixelRect live_canvas{};
      const bool has_live_popups = !snapshot.popups.empty();
      if (has_live_popups) {
        std::vector<WgcPixelRect> popup_exts;
        popup_exts.reserve(snapshot.popups.size());
        for (const auto& p : snapshot.popups) {
          popup_exts.push_back(p.ext_rect);
        }
        live_canvas = ComputeCompositeCanvasBounds(
            snapshot.main_ext, popup_exts, snapshot.virtual_desktop,
            kMaxCompositeCanvasDim);
      }

      const int64_t now_ms =
          std::chrono::duration_cast<std::chrono::milliseconds>(
              now.time_since_epoch())
              .count();
      const auto step = debounce_.Update(
          has_live_popups && live_canvas.valid(), snapshot.main_ext,
          live_canvas, now_ms);

      if (step.transitioned_to_idle) {
        // Keep main_snapshot_bgra_ intact for the caller to optionally emit a
        // crisp single-window recovery frame before calling ResetMainSnapshot().
        ReleasePopupsAndCanvas();
        out.active = false;
        out.transitioned_to_idle = true;
        out.main_ext = last_main_ext_;
        out.main_raw = last_main_raw_;
        out.next_poll = now + std::chrono::milliseconds(40);
        return out;
      }

      if (!step.composite_active) {
        out.active = false;
        out.main_ext = last_main_ext_;
        out.main_raw = last_main_raw_;
        out.next_poll = now + std::chrono::milliseconds(40);
        return out;
      }

      if (step.transitioned_to_active || step.canvas_rect != last_canvas_rect_ ||
          PopupLayoutChanged(last_popups_, snapshot.popups)) {
        topology_changed = true;
      }
      last_canvas_rect_ = step.canvas_rect;
      last_popups_ = std::move(snapshot.popups);
      out.transitioned_to_active = step.transitioned_to_active;

      if (step.in_cooldown) {
        const auto cooldown_wake =
            now + std::chrono::milliseconds(
                      step.remaining_cooldown_ms > 1
                          ? step.remaining_cooldown_ms
                          : 1);
        out.next_poll = cooldown_wake < next_family_scan_ ? cooldown_wake
                                                          : next_family_scan_;
      } else {
        out.next_poll = next_family_scan_;
      }
    } else {
      out.next_poll = next_family_scan_;
    }

    if (!debounce_.IsActive()) {
      out.active = false;
      out.main_ext = last_main_ext_;
      out.main_raw = last_main_raw_;
      return out;
    }

    out.active = true;
    out.main_ext = last_main_ext_;
    out.main_raw = last_main_raw_;
    out.canvas_rect = last_canvas_rect_;

    const bool entries_updated =
        SyncAndPumpPopupEntries(context, now, pointer_changed);
    out.dirty = topology_changed || entries_updated ||
                out.transitioned_to_active;

    // If any active popup relies on PrintWindow polling, wake slightly sooner
    // to maintain responsive ~30fps menu/tooltip updates.
    for (const auto& popup : last_popups_) {
      const auto it = popup_entries_.find(popup.hwnd);
      if (it == popup_entries_.end()) continue;
      const auto& entry = *it->second;
      if ((entry.print_window_only || !entry.has_wgc_frame) &&
          entry.next_print_refresh != Clock::time_point{} &&
          entry.next_print_refresh < out.next_poll) {
        out.next_poll = entry.next_print_refresh;
      }
    }
    return out;
  }

  // Composites main_snapshot_bgra_ and all visible popups in strict bottom-to-top
  // Z-order into composite_bgra_ (B8G8R8A8_UNORM).
  bool Composite(ID3D11DeviceContext* context,
                 ID3D11Texture2D** out_texture,
                 WgcPixelRect* out_canvas_rect) {
    if (!device_ || !context || !out_texture || !out_canvas_rect) return false;
    if (!debounce_.IsActive() || !last_canvas_rect_.valid() ||
        !HasMainSnapshot()) {
      return false;
    }
    if (!EnsurePipeline()) return false;
    const UINT canvas_w = static_cast<UINT>(last_canvas_rect_.width);
    const UINT canvas_h = static_cast<UINT>(last_canvas_rect_.height);
    if (!EnsureCompositeTarget(canvas_w, canvas_h)) return false;

    constexpr float kClearColor[4] = {0.12f, 0.12f, 0.12f, 1.0f};
    context->ClearRenderTargetView(composite_rtv_.Get(), kClearColor);

    const D3D11_VIEWPORT viewport{0.0f, 0.0f, static_cast<float>(canvas_w),
                                  static_cast<float>(canvas_h), 0.0f, 1.0f};
    context->IASetInputLayout(nullptr);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    context->VSSetShader(vertex_shader_.Get(), nullptr, 0);
    context->GSSetShader(nullptr, nullptr, 0);
    context->PSSetShader(pixel_shader_.Get(), nullptr, 0);
    context->RSSetState(rasterizer_state_.Get());
    context->RSSetViewports(1, &viewport);
    context->OMSetDepthStencilState(nullptr, 0);
    ID3D11RenderTargetView* rtv = composite_rtv_.Get();
    context->OMSetRenderTargets(1, &rtv, nullptr);

    // 1. Draw main window at the bottom of the Z-stack.
    DrawLayer(context, main_snapshot_srv_.Get(),
              static_cast<int32_t>(main_snapshot_width_),
              static_cast<int32_t>(main_snapshot_height_), last_main_raw_,
              last_main_ext_, last_canvas_rect_, main_snapshot_force_opaque_);

    // 2. Draw associated popups in strict bottom-to-top Z-order.
    for (const auto& popup : last_popups_) {
      const auto it = popup_entries_.find(popup.hwnd);
      if (it == popup_entries_.end()) continue;
      const auto& entry = *it->second;
      if (!entry.srv || entry.tex_width == 0 || entry.tex_height == 0) {
        continue;
      }
      DrawLayer(context, entry.srv.Get(), static_cast<int32_t>(entry.tex_width),
                static_cast<int32_t>(entry.tex_height), popup.raw_rect,
                popup.ext_rect, last_canvas_rect_, entry.force_opaque);
    }

    // Cleanly unbind pipeline resources before handing composite_bgra_ to
    // WgcNv12Frames::Convert or staging readback.
    ID3D11ShaderResourceView* null_srv = nullptr;
    ID3D11Buffer* null_cb = nullptr;
    ID3D11SamplerState* null_sampler = nullptr;
    context->PSSetShaderResources(0, 1, &null_srv);
    context->PSSetSamplers(0, 1, &null_sampler);
    context->VSSetConstantBuffers(0, 1, &null_cb);
    context->PSSetConstantBuffers(0, 1, &null_cb);
    context->OMSetRenderTargets(0, nullptr, nullptr);
    context->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFFu);
    context->RSSetState(nullptr);

    *out_texture = composite_bgra_.Get();
    *out_canvas_rect = last_canvas_rect_;
    return true;
  }

 private:
  struct CompositeQuadConstants {
    float dst_ndc_rect[4];
    float src_uv_rect[4];
    float flags[4];
  };

  struct PopupMailbox {
    void Pause() {
      winrt::Windows::Graphics::Capture::Direct3D11CaptureFrame discarded{
          nullptr};
      std::lock_guard<std::mutex> lock(mutex);
      paused = true;
      std::swap(frame, discarded);
    }
    std::mutex mutex;
    winrt::Windows::Graphics::Capture::Direct3D11CaptureFrame frame{nullptr};
    bool closed = false;
    bool paused = false;
  };

  struct PopupEntry {
    HWND hwnd = nullptr;
    bool print_window_only = false;
    bool has_wgc_frame = false;
    bool force_opaque = true;
    winrt::Windows::Graphics::Capture::GraphicsCaptureItem item{nullptr};
    winrt::Windows::Graphics::Capture::Direct3D11CaptureFramePool frame_pool{
        nullptr};
    winrt::Windows::Graphics::Capture::GraphicsCaptureSession session{nullptr};
    winrt::Windows::Graphics::SizeInt32 pool_size{};
    std::shared_ptr<PopupMailbox> mailbox;
    winrt::Windows::Graphics::Capture::Direct3D11CaptureFramePool::
        FrameArrived_revoker frame_arrived_revoker;
    winrt::Windows::Graphics::Capture::GraphicsCaptureItem::Closed_revoker
        closed_revoker;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srv;
    UINT tex_width = 0;
    UINT tex_height = 0;
    Clock::time_point next_print_refresh{};
  };

  static bool PopupLayoutChanged(
      const std::vector<WgcFamilyPopupWindow>& a,
      const std::vector<WgcFamilyPopupWindow>& b) {
    if (a.size() != b.size()) return true;
    for (std::size_t i = 0; i < a.size(); ++i) {
      if (a[i].hwnd != b[i].hwnd || a[i].ext_rect != b[i].ext_rect ||
          a[i].raw_rect != b[i].raw_rect) {
        return true;
      }
    }
    return false;
  }

  bool HasClosedPopupWgcEntry() const {
    for (const auto& kv : popup_entries_) {
      const auto& mailbox = kv.second->mailbox;
      if (!mailbox) continue;
      std::lock_guard<std::mutex> lock(mailbox->mutex);
      if (mailbox->closed) return true;
    }
    return false;
  }

  static void ClosePopupWgcOnly(PopupEntry& entry) {
    if (entry.mailbox) entry.mailbox->Pause();
    entry.mailbox.reset();
    if (entry.frame_arrived_revoker) entry.frame_arrived_revoker.revoke();
    if (entry.closed_revoker) entry.closed_revoker.revoke();
    if (entry.session) {
      try {
        entry.session.Close();
      } catch (...) {
      }
      entry.session = nullptr;
    }
    if (entry.frame_pool) {
      try {
        entry.frame_pool.Close();
      } catch (...) {
      }
      entry.frame_pool = nullptr;
    }
    entry.item = nullptr;
    entry.pool_size = {};
  }

  static void ClosePopupEntry(PopupEntry& entry) {
    ClosePopupWgcOnly(entry);
    entry.srv.Reset();
    entry.texture.Reset();
    entry.tex_width = 0;
    entry.tex_height = 0;
  }

  bool TryStartPopupWgc(PopupEntry& entry) {
    if (!direct_device_ || !entry.hwnd || !IsWindow(entry.hwnd)) return false;
    try {
      auto activation_factory = winrt::get_activation_factory<
          winrt::Windows::Graphics::Capture::GraphicsCaptureItem>();
      auto interop_factory =
          activation_factory.as<IGraphicsCaptureItemInterop>();
      winrt::Windows::Graphics::Capture::GraphicsCaptureItem item{nullptr};
      const HRESULT hr = interop_factory->CreateForWindow(
          entry.hwnd,
          winrt::guid_of<
              ABI::Windows::Graphics::Capture::IGraphicsCaptureItem>(),
          reinterpret_cast<void**>(winrt::put_abi(item)));
      if (FAILED(hr) || !item) return false;

      auto size = item.Size();
      if (size.Width < 2) size.Width = 2;
      if (size.Height < 2) size.Height = 2;

      auto pool =
          winrt::Windows::Graphics::Capture::Direct3D11CaptureFramePool::
              CreateFreeThreaded(
                  direct_device_,
                  winrt::Windows::Graphics::DirectX::DirectXPixelFormat::
                      B8G8R8A8UIntNormalized,
                  2, size);
      auto session = pool.CreateCaptureSession(item);
      detail::ApplyPopupBorderPreference(session);
      session.IsCursorCaptureEnabled(false);

      auto mailbox = std::make_shared<PopupMailbox>();
      auto frame_arrived = pool.FrameArrived(
          winrt::auto_revoke,
          [box = mailbox, event = frame_event_](auto const& fp, auto const&) {
            try {
              auto frame = fp.TryGetNextFrame();
              if (!frame) return;
              bool wake = false;
              {
                std::lock_guard<std::mutex> lock(box->mutex);
                if (box->paused) return;
                wake = !box->frame;
                std::swap(box->frame, frame);
              }
              if (wake && event && *event) SetEvent(event->get());
            } catch (...) {
            }
          });
      auto closed = item.Closed(
          winrt::auto_revoke,
          [box = mailbox, event = frame_event_](auto const&, auto const&) {
            {
              std::lock_guard<std::mutex> lock(box->mutex);
              box->closed = true;
            }
            if (event && *event) SetEvent(event->get());
          });

      session.StartCapture();
      entry.item = std::move(item);
      entry.frame_pool = std::move(pool);
      entry.session = std::move(session);
      entry.pool_size = size;
      entry.mailbox = std::move(mailbox);
      entry.frame_arrived_revoker = std::move(frame_arrived);
      entry.closed_revoker = std::move(closed);
      return true;
    } catch (...) {
      ClosePopupWgcOnly(entry);
      return false;
    }
  }

  bool SyncAndPumpPopupEntries(ID3D11DeviceContext* context,
                               Clock::time_point now, bool pointer_changed) {
    bool updated = false;

    // 1. Remove entries for windows no longer in last_popups_.
    for (auto it = popup_entries_.begin(); it != popup_entries_.end();) {
      bool still_present = false;
      for (const auto& p : last_popups_) {
        if (p.hwnd == it->first) {
          still_present = true;
          break;
        }
      }
      if (!still_present) {
        ClosePopupEntry(*it->second);
        it = popup_entries_.erase(it);
        updated = true;
      } else {
        ++it;
      }
    }

    // 2. Ensure entries exist and pump WGC or PrintWindow frames.
    for (const auto& popup : last_popups_) {
      auto it = popup_entries_.find(popup.hwnd);
      if (it == popup_entries_.end()) {
        auto new_entry = std::make_unique<PopupEntry>();
        new_entry->hwnd = popup.hwnd;
        new_entry->print_window_only = popup.prefer_print_window;
        if (!new_entry->print_window_only) {
          if (!TryStartPopupWgc(*new_entry)) {
            new_entry->print_window_only = true;
          }
        }
        // Zero cold-start latency: immediately warm up the popup texture via
        // PrintWindow before the first WGC frame arrives (16-40ms window).
        if (CaptureWindowWithPrintWindow(
                context, popup.hwnd, popup.is_layered, new_entry->texture,
                new_entry->srv, new_entry->tex_width, new_entry->tex_height,
                new_entry->force_opaque)) {
          updated = true;
        }
        new_entry->next_print_refresh = now + std::chrono::milliseconds(33);
        it = popup_entries_.emplace(popup.hwnd, std::move(new_entry)).first;
      }

      PopupEntry& entry = *it->second;
      if (!entry.print_window_only && entry.mailbox) {
        winrt::Windows::Graphics::Capture::Direct3D11CaptureFrame frame{
            nullptr};
        bool closed = false;
        {
          std::lock_guard<std::mutex> lock(entry.mailbox->mutex);
          std::swap(entry.mailbox->frame, frame);
          closed = entry.mailbox->closed;
        }
        if (closed) {
          frame = nullptr;
          ClosePopupWgcOnly(entry);
          entry.print_window_only = true;
          next_family_scan_ = now;
        } else if (frame) {
          if (ConsumePopupWgcFrame(context, entry, frame)) {
            updated = true;
          }
        }
      }

      // PrintWindow track: active for classic menus/tooltips, CreateForWindow
      // fallbacks, and until the first WGC frame arrives.
      if (entry.print_window_only || !entry.has_wgc_frame) {
        const auto refresh_period = pointer_changed
                                        ? std::chrono::milliseconds(16)
                                        : std::chrono::milliseconds(33);
        if (entry.next_print_refresh == Clock::time_point{} ||
            now >= entry.next_print_refresh ||
            (pointer_changed &&
             now + std::chrono::milliseconds(16) >= entry.next_print_refresh)) {
          entry.next_print_refresh = now + refresh_period;
          if (CaptureWindowWithPrintWindow(
                  context, popup.hwnd, popup.is_layered, entry.texture,
                  entry.srv, entry.tex_width, entry.tex_height,
                  entry.force_opaque)) {
            updated = true;
          }
        }
      }
    }
    return updated;
  }

  bool ConsumePopupWgcFrame(
      ID3D11DeviceContext* context, PopupEntry& entry,
      const winrt::Windows::Graphics::Capture::Direct3D11CaptureFrame& frame) {
    try {
      const auto size = frame.ContentSize();
      if (size.Width < 2 || size.Height < 2) {
        frame.Close();
        return false;
      }
      if (size.Width != entry.pool_size.Width ||
          size.Height != entry.pool_size.Height) {
        frame.Close();
        if (entry.frame_pool && direct_device_) {
          entry.frame_pool.Recreate(
              direct_device_,
              winrt::Windows::Graphics::DirectX::DirectXPixelFormat::
                  B8G8R8A8UIntNormalized,
              2, size);
          entry.pool_size = size;
        }
        return false;
      }
      auto surface_tex = detail::GetD3D11TextureFromWgcSurface(frame.Surface());
      D3D11_TEXTURE2D_DESC desc{};
      surface_tex->GetDesc(&desc);
      if (desc.Width != static_cast<UINT>(size.Width) ||
          desc.Height != static_cast<UINT>(size.Height) ||
          desc.Format != DXGI_FORMAT_B8G8R8A8_UNORM) {
        frame.Close();
        return false;
      }
      if (!EnsureShaderResourceTexture(entry.texture, entry.srv,
                                       entry.tex_width, entry.tex_height,
                                       desc.Width, desc.Height)) {
        frame.Close();
        return false;
      }
      context->CopyResource(entry.texture.Get(), surface_tex.get());
      frame.Close();
      entry.has_wgc_frame = true;
      entry.force_opaque = false;  // WGC surfaces carry valid premultiplied alpha.
      return true;
    } catch (...) {
      try {
        frame.Close();
      } catch (...) {
      }
      return false;
    }
  }

  bool CaptureWindowWithPrintWindow(
      ID3D11DeviceContext* context, HWND hwnd, bool is_layered,
      Microsoft::WRL::ComPtr<ID3D11Texture2D>& out_tex,
      Microsoft::WRL::ComPtr<ID3D11ShaderResourceView>& out_srv,
      UINT& out_width, UINT& out_height, bool& out_force_opaque) {
    if (!device_ || !context || !hwnd || !IsWindow(hwnd)) return false;
    const auto& gdi = detail::GetWgcDynamicGdiApi();
    if (!gdi.ready()) return false;

    ScopedWindowsPhysicalCoordinates physical_coords;
    RECT rect{};
    if (GetWindowRect(hwnd, &rect) == FALSE) return false;
    const int64_t raw_w =
        static_cast<int64_t>(rect.right) - static_cast<int64_t>(rect.left);
    const int64_t raw_h =
        static_cast<int64_t>(rect.bottom) - static_cast<int64_t>(rect.top);
    if (raw_w < kMinWindowDimPx || raw_h < kMinWindowDimPx ||
        raw_w > kMaxCompositeCanvasDim || raw_h > kMaxCompositeCanvasDim) {
      return false;
    }
    const UINT w = static_cast<UINT>(raw_w);
    const UINT h = static_cast<UINT>(raw_h);

    HDC mem_dc = gdi.create_compatible_dc(nullptr);
    if (!mem_dc) return false;

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = static_cast<LONG>(w);
    bmi.bmiHeader.biHeight = -static_cast<LONG>(h);  // Top-down BGRA.
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* bits = nullptr;
    HBITMAP dib =
        gdi.create_dib_section(mem_dc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!dib || !bits) {
      if (dib) gdi.delete_object(dib);
      gdi.delete_dc(mem_dc);
      return false;
    }

    HGDIOBJ old_obj = gdi.select_object(mem_dc, dib);
    const std::size_t pixel_count =
        static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
    const std::size_t byte_count = pixel_count * 4u;
    std::memset(bits, 0, byte_count);

    auto inspect_pixels = [](const uint32_t* data, std::size_t count,
                             bool* out_any_rgb, bool* out_any_alpha,
                             bool* out_has_zero_alpha_rgb) {
      bool found_rgb = false;
      bool found_alpha = false;
      bool found_zero_alpha_rgb = false;
      for (std::size_t i = 0; i < count; ++i) {
        const uint32_t px = data[i];
        if (px == 0u) continue;
        const bool rgb = (px & 0x00FFFFFFu) != 0u;
        const bool alpha = (px & 0xFF000000u) != 0u;
        if (rgb) found_rgb = true;
        if (alpha) found_alpha = true;
        if (rgb && !alpha) found_zero_alpha_rgb = true;
      }
      *out_any_rgb = found_rgb;
      *out_any_alpha = found_alpha;
      *out_has_zero_alpha_rgb = found_zero_alpha_rgb;
    };

    BOOL printed = PrintWindow(hwnd, mem_dc, PW_RENDERFULLCONTENT);
    if (gdi.gdi_flush) gdi.gdi_flush();

    uint32_t* pixel_buf = static_cast<uint32_t*>(bits);
    bool any_rgb = false;
    bool any_alpha = false;
    bool zero_alpha_rgb = false;
    if (printed != FALSE) {
      inspect_pixels(pixel_buf, pixel_count, &any_rgb, &any_alpha,
                     &zero_alpha_rgb);
    }

    // Fallback to flags=0 when PW_RENDERFULLCONTENT returns a blank/transparent
    // surface (common on classic GDI #32768 menus and ComboLBox controls).
    if (printed == FALSE || (!any_rgb && !any_alpha)) {
      std::memset(bits, 0, byte_count);
      printed = PrintWindow(hwnd, mem_dc, 0u);
      if (gdi.gdi_flush) gdi.gdi_flush();
      if (printed != FALSE) {
        inspect_pixels(pixel_buf, pixel_count, &any_rgb, &any_alpha,
                       &zero_alpha_rgb);
      }
    }

    bool ok = false;
    if (printed != FALSE && (any_rgb || any_alpha)) {
      // Non-layered Win32 windows drawn by PrintWindow commonly leave alpha=0
      // on GDI-rendered text/controls; force opaque rendering in the shader so
      // menus and dialogs never vanish or turn black.
      const bool force_opaque = !is_layered || !any_alpha;
      if (!force_opaque && zero_alpha_rgb) {
        for (std::size_t i = 0; i < pixel_count; ++i) {
          const uint32_t px = pixel_buf[i];
          if ((px & 0x00FFFFFFu) != 0u && (px & 0xFF000000u) == 0u) {
            pixel_buf[i] = px | 0xFF000000u;
          }
        }
      }
      if (EnsureShaderResourceTexture(out_tex, out_srv, out_width, out_height,
                                      w, h)) {
        context->UpdateSubresource(out_tex.Get(), 0, nullptr, bits, w * 4u, 0);
        out_force_opaque = force_opaque;
        ok = true;
      }
    }

    gdi.select_object(mem_dc, old_obj);
    gdi.delete_object(dib);
    gdi.delete_dc(mem_dc);
    return ok;
  }

  bool EnsureShaderResourceTexture(
      Microsoft::WRL::ComPtr<ID3D11Texture2D>& texture,
      Microsoft::WRL::ComPtr<ID3D11ShaderResourceView>& srv, UINT& cur_width,
      UINT& cur_height, UINT width, UINT height) {
    if (texture && srv && cur_width == width && cur_height == height) {
      return true;
    }
    srv.Reset();
    texture.Reset();
    cur_width = 0;
    cur_height = 0;

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> new_tex;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> new_srv;
    if (FAILED(device_->CreateTexture2D(&desc, nullptr,
                                        new_tex.GetAddressOf())) ||
        FAILED(device_->CreateShaderResourceView(new_tex.Get(), nullptr,
                                                 new_srv.GetAddressOf()))) {
      return false;
    }
    texture = std::move(new_tex);
    srv = std::move(new_srv);
    cur_width = width;
    cur_height = height;
    return true;
  }

  bool EnsureCompositeTarget(UINT width, UINT height) {
    if (composite_bgra_ && composite_rtv_ && composite_width_ == width &&
        composite_height_ == height) {
      return true;
    }
    composite_rtv_.Reset();
    composite_bgra_.Reset();
    composite_width_ = 0;
    composite_height_ = 0;

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> new_tex;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> new_rtv;
    if (FAILED(device_->CreateTexture2D(&desc, nullptr,
                                        new_tex.GetAddressOf())) ||
        FAILED(device_->CreateRenderTargetView(new_tex.Get(), nullptr,
                                               new_rtv.GetAddressOf()))) {
      return false;
    }
    composite_bgra_ = std::move(new_tex);
    composite_rtv_ = std::move(new_rtv);
    composite_width_ = width;
    composite_height_ = height;
    return true;
  }

  bool EnsurePipeline() {
    if (pipeline_ready_) return true;
    if (pipeline_failed_ || !device_) return false;

    Microsoft::WRL::ComPtr<ID3DBlob> vs_blob;
    Microsoft::WRL::ComPtr<ID3DBlob> ps_blob;
    if (FAILED(D3DCompile(detail::kWgcCompositeShader,
                          sizeof(detail::kWgcCompositeShader) - 1, nullptr,
                          nullptr, nullptr, "CompositeVS", "vs_4_0", 0, 0,
                          vs_blob.GetAddressOf(), nullptr)) ||
        FAILED(D3DCompile(detail::kWgcCompositeShader,
                          sizeof(detail::kWgcCompositeShader) - 1, nullptr,
                          nullptr, nullptr, "CompositePS", "ps_4_0", 0, 0,
                          ps_blob.GetAddressOf(), nullptr))) {
      pipeline_failed_ = true;
      LOG_WARN("WGC: failed to compile multi-window composite shaders");
      return false;
    }

    if (FAILED(device_->CreateVertexShader(vs_blob->GetBufferPointer(),
                                           vs_blob->GetBufferSize(), nullptr,
                                           vertex_shader_.GetAddressOf())) ||
        FAILED(device_->CreatePixelShader(ps_blob->GetBufferPointer(),
                                          ps_blob->GetBufferSize(), nullptr,
                                          pixel_shader_.GetAddressOf()))) {
      pipeline_failed_ = true;
      return false;
    }

    D3D11_BUFFER_DESC cb_desc{};
    cb_desc.ByteWidth = static_cast<UINT>(sizeof(CompositeQuadConstants));
    cb_desc.Usage = D3D11_USAGE_DEFAULT;
    cb_desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    if (FAILED(device_->CreateBuffer(&cb_desc, nullptr,
                                     quad_constants_.GetAddressOf()))) {
      pipeline_failed_ = true;
      return false;
    }

    D3D11_BLEND_DESC premul_desc{};
    premul_desc.RenderTarget[0].BlendEnable = TRUE;
    premul_desc.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;
    premul_desc.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    premul_desc.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    premul_desc.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
    premul_desc.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
    premul_desc.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    premul_desc.RenderTarget[0].RenderTargetWriteMask =
        D3D11_COLOR_WRITE_ENABLE_ALL;
    if (FAILED(device_->CreateBlendState(&premul_desc,
                                         premul_blend_state_.GetAddressOf()))) {
      pipeline_failed_ = true;
      return false;
    }

    D3D11_BLEND_DESC opaque_desc{};
    opaque_desc.RenderTarget[0].BlendEnable = FALSE;
    opaque_desc.RenderTarget[0].RenderTargetWriteMask =
        D3D11_COLOR_WRITE_ENABLE_ALL;
    if (FAILED(device_->CreateBlendState(&opaque_desc,
                                         opaque_blend_state_.GetAddressOf()))) {
      pipeline_failed_ = true;
      return false;
    }

    D3D11_RASTERIZER_DESC rs_desc{};
    rs_desc.FillMode = D3D11_FILL_SOLID;
    rs_desc.CullMode = D3D11_CULL_NONE;
    rs_desc.DepthClipEnable = TRUE;
    if (FAILED(device_->CreateRasterizerState(
            &rs_desc, rasterizer_state_.GetAddressOf()))) {
      pipeline_failed_ = true;
      return false;
    }

    D3D11_SAMPLER_DESC point_desc{};
    point_desc.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    point_desc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    point_desc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    point_desc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    point_desc.MaxLOD = D3D11_FLOAT32_MAX;
    if (FAILED(device_->CreateSamplerState(&point_desc,
                                           point_sampler_.GetAddressOf()))) {
      pipeline_failed_ = true;
      return false;
    }

    D3D11_SAMPLER_DESC linear_desc = point_desc;
    linear_desc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    if (FAILED(device_->CreateSamplerState(&linear_desc,
                                           linear_sampler_.GetAddressOf()))) {
      pipeline_failed_ = true;
      return false;
    }

    pipeline_ready_ = true;
    return true;
  }

  void DrawLayer(ID3D11DeviceContext* context, ID3D11ShaderResourceView* srv,
                 int32_t tex_width, int32_t tex_height,
                 const WgcPixelRect& raw_rect, const WgcPixelRect& ext_rect,
                 const WgcPixelRect& canvas_rect, bool force_opaque) {
    if (!srv || tex_width <= 0 || tex_height <= 0 || !ext_rect.valid() ||
        !canvas_rect.valid()) {
      return;
    }
    const WgcPixelRect crop =
        ComputeDwmSourceCrop(tex_width, tex_height, raw_rect, ext_rect);
    if (!crop.valid()) return;

    const float cw = static_cast<float>(canvas_rect.width);
    const float ch = static_cast<float>(canvas_rect.height);
    const float tw = static_cast<float>(tex_width);
    const float th = static_cast<float>(tex_height);

    const float dst_left =
        static_cast<float>(static_cast<int64_t>(ext_rect.left) -
                           static_cast<int64_t>(canvas_rect.left));
    const float dst_top =
        static_cast<float>(static_cast<int64_t>(ext_rect.top) -
                           static_cast<int64_t>(canvas_rect.top));
    const float dst_right = dst_left + static_cast<float>(ext_rect.width);
    const float dst_bottom = dst_top + static_cast<float>(ext_rect.height);

    CompositeQuadConstants constants{};
    constants.dst_ndc_rect[0] = (2.0f * dst_left / cw) - 1.0f;
    constants.dst_ndc_rect[1] = 1.0f - (2.0f * dst_top / ch);
    constants.dst_ndc_rect[2] = (2.0f * dst_right / cw) - 1.0f;
    constants.dst_ndc_rect[3] = 1.0f - (2.0f * dst_bottom / ch);
    constants.src_uv_rect[0] = static_cast<float>(crop.left) / tw;
    constants.src_uv_rect[1] = static_cast<float>(crop.top) / th;
    constants.src_uv_rect[2] = static_cast<float>(crop.right()) / tw;
    constants.src_uv_rect[3] = static_cast<float>(crop.bottom()) / th;
    constants.flags[0] = force_opaque ? 1.0f : 0.0f;
    constants.flags[1] = 0.0f;
    constants.flags[2] = 0.0f;
    constants.flags[3] = 0.0f;

    context->UpdateSubresource(quad_constants_.Get(), 0, nullptr, &constants, 0,
                               0);
    ID3D11Buffer* cb = quad_constants_.Get();
    context->VSSetConstantBuffers(0, 1, &cb);
    context->PSSetConstantBuffers(0, 1, &cb);

    ID3D11BlendState* blend = force_opaque ? opaque_blend_state_.Get()
                                           : premul_blend_state_.Get();
    context->OMSetBlendState(blend, nullptr, 0xFFFFFFFFu);

    const bool exact_pixel_match =
        (crop.width == ext_rect.width && crop.height == ext_rect.height);
    ID3D11SamplerState* sampler =
        exact_pixel_match ? point_sampler_.Get() : linear_sampler_.Get();
    context->PSSetSamplers(0, 1, &sampler);
    context->PSSetShaderResources(0, 1, &srv);
    context->Draw(4, 0);
  }

  HWND main_hwnd_ = nullptr;
  Microsoft::WRL::ComPtr<ID3D11Device> device_;
  winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice
      direct_device_{nullptr};
  std::shared_ptr<winrt::handle> frame_event_;

  PopupCompositeDebounceState debounce_{kPopupExitCooldownMs};
  Clock::time_point next_family_scan_{};
  WgcPixelRect last_main_ext_{};
  WgcPixelRect last_main_raw_{};
  WgcPixelRect last_virtual_desktop_{};
  WgcPixelRect last_canvas_rect_{};
  std::vector<WgcFamilyPopupWindow> last_popups_;
  std::unordered_map<HWND, std::unique_ptr<PopupEntry>> popup_entries_;

  Microsoft::WRL::ComPtr<ID3D11Texture2D> main_snapshot_bgra_;
  Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> main_snapshot_srv_;
  UINT main_snapshot_width_ = 0;
  UINT main_snapshot_height_ = 0;
  bool main_snapshot_force_opaque_ = false;

  Microsoft::WRL::ComPtr<ID3D11Texture2D> composite_bgra_;
  Microsoft::WRL::ComPtr<ID3D11RenderTargetView> composite_rtv_;
  UINT composite_width_ = 0;
  UINT composite_height_ = 0;

  bool pipeline_ready_ = false;
  bool pipeline_failed_ = false;
  Microsoft::WRL::ComPtr<ID3D11VertexShader> vertex_shader_;
  Microsoft::WRL::ComPtr<ID3D11PixelShader> pixel_shader_;
  Microsoft::WRL::ComPtr<ID3D11Buffer> quad_constants_;
  Microsoft::WRL::ComPtr<ID3D11BlendState> premul_blend_state_;
  Microsoft::WRL::ComPtr<ID3D11BlendState> opaque_blend_state_;
  Microsoft::WRL::ComPtr<ID3D11RasterizerState> rasterizer_state_;
  Microsoft::WRL::ComPtr<ID3D11SamplerState> point_sampler_;
  Microsoft::WRL::ComPtr<ID3D11SamplerState> linear_sampler_;
};

}  // namespace crossdesk

#endif  // _WGC_WINDOW_COMPOSITOR_H_
