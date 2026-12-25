#include "screen_capturer_drm.h"

#if defined(CROSSDESK_HAS_DRM) && CROSSDESK_HAS_DRM && \
    defined(__has_include) && __has_include(<xf86drm.h>) && \
    __has_include(<xf86drmMode.h>)
#define CROSSDESK_DRM_BUILD_ENABLED 1
#include <xf86drm.h>
#include <xf86drmMode.h>
#elif defined(CROSSDESK_HAS_DRM) && CROSSDESK_HAS_DRM && \
    defined(__has_include) && __has_include(<libdrm/xf86drm.h>) && \
    __has_include(<libdrm/xf86drmMode.h>)
#define CROSSDESK_DRM_BUILD_ENABLED 1
#include <libdrm/xf86drm.h>
#include <libdrm/xf86drmMode.h>
#else
#define CROSSDESK_DRM_BUILD_ENABLED 0
#endif

#if CROSSDESK_DRM_BUILD_ENABLED

#include <dlfcn.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <limits>
#include <mutex>
#include <thread>

#include <display_stream_id.h>
#include "libyuv.h"
#include "linux_dmabuf_utils.h"
#include "rd_log.h"

namespace crossdesk {

namespace {

constexpr int kMaxDrmCards = 16;

struct DrmFb2DynamicApi {
  using GetFb2Fn = linux_dmabuf::CrossDeskDrmModeFB2* (*)(int, uint32_t);
  using FreeFb2Fn = void (*)(linux_dmabuf::CrossDeskDrmModeFB2*);

  void* library = nullptr;
  GetFb2Fn get_fb2 = nullptr;
  FreeFb2Fn free_fb2 = nullptr;
};

const DrmFb2DynamicApi& GetDrmFb2Api() {
  static DrmFb2DynamicApi api;
  static std::once_flag once;
  std::call_once(once, []() {
    api.get_fb2 = reinterpret_cast<DrmFb2DynamicApi::GetFb2Fn>(
        dlsym(RTLD_DEFAULT, "drmModeGetFB2"));
    api.free_fb2 = reinterpret_cast<DrmFb2DynamicApi::FreeFb2Fn>(
        dlsym(RTLD_DEFAULT, "drmModeFreeFB2"));
    if (!api.get_fb2 || !api.free_fb2) {
      api.library = dlopen("libdrm.so.2", RTLD_LAZY | RTLD_LOCAL);
      if (api.library) {
        api.get_fb2 = reinterpret_cast<DrmFb2DynamicApi::GetFb2Fn>(
            dlsym(api.library, "drmModeGetFB2"));
        api.free_fb2 = reinterpret_cast<DrmFb2DynamicApi::FreeFb2Fn>(
            dlsym(api.library, "drmModeFreeFB2"));
      }
    }
  });
  return api;
}

int CloseDrmGemHandle(int fd, uint32_t handle, void* /*userdata*/) {
  drm_gem_close close_arg{};
  close_arg.handle = handle;
  return drmIoctl(fd, DRM_IOCTL_GEM_CLOSE, &close_arg);
}

bool QueryFramebuffer2(int fd, uint32_t fb_id,
                       linux_dmabuf::CrossDeskDrmModeFB2* out) {
  if (!out || fd < 0 || fb_id == 0u) {
    return false;
  }
  *out = {};
  const auto& api = GetDrmFb2Api();
  if (api.get_fb2 && api.free_fb2) {
    linux_dmabuf::CrossDeskDrmModeFB2* fb2 = api.get_fb2(fd, fb_id);
    if (fb2) {
      *out = *fb2;
      api.free_fb2(fb2);
      return true;
    }
  }
#if defined(DRM_IOCTL_MODE_GETFB2)
  drm_mode_fb_cmd2 cmd{};
  cmd.fb_id = fb_id;
  if (drmIoctl(fd, DRM_IOCTL_MODE_GETFB2, &cmd) == 0) {
    out->fb_id = cmd.fb_id;
    out->width = cmd.width;
    out->height = cmd.height;
    out->pixel_format = cmd.pixel_format;
    out->modifier = cmd.modifier[0];
    out->flags = cmd.flags;
    for (size_t i = 0; i < 4; ++i) {
      out->handles[i] = cmd.handles[i];
      out->pitches[i] = cmd.pitches[i];
      out->offsets[i] = cmd.offsets[i];
    }
    return true;
  }
#endif
  return false;
}

const char* ConnectorTypeName(uint32_t type) {
  switch (type) {
    case DRM_MODE_CONNECTOR_VGA:
      return "VGA";
    case DRM_MODE_CONNECTOR_DVII:
      return "DVI-I";
    case DRM_MODE_CONNECTOR_DVID:
      return "DVI-D";
    case DRM_MODE_CONNECTOR_DVIA:
      return "DVI-A";
    case DRM_MODE_CONNECTOR_HDMIA:
      return "HDMI-A";
    case DRM_MODE_CONNECTOR_HDMIB:
      return "HDMI-B";
    case DRM_MODE_CONNECTOR_DisplayPort:
      return "DP";
    case DRM_MODE_CONNECTOR_eDP:
      return "eDP";
    case DRM_MODE_CONNECTOR_LVDS:
      return "LVDS";
#ifdef DRM_MODE_CONNECTOR_VIRTUAL
    case DRM_MODE_CONNECTOR_VIRTUAL:
      return "Virtual";
#endif
    default:
      return "Display";
  }
}

}  // namespace

ScreenCapturerDrm::ScreenCapturerDrm() {}

ScreenCapturerDrm::~ScreenCapturerDrm() { Destroy(); }

int ScreenCapturerDrm::Init(const int fps, cb_desktop_data cb) {
  Destroy();

  if (!cb) {
    LOG_ERROR("DRM screen capturer callback is null");
    return -1;
  }

  fps_ = std::max(1, fps);
  callback_ = cb;
  monitor_index_ = 0;
  initial_monitor_index_ = 0;
  consecutive_failures_ = 0;
  display_info_list_.clear();
  outputs_.clear();
  nv12_.clear();

  if (!DiscoverOutputs()) {
    LOG_ERROR("DRM screen capturer could not find active outputs");
    callback_ = nullptr;
    CloseDevices();
    return -1;
  }

  return 0;
}

int ScreenCapturerDrm::Destroy() {
  Stop();
  callback_ = nullptr;
  display_info_list_.clear();
  outputs_.clear();
  nv12_.clear();
  CloseDevices();
  return 0;
}

int ScreenCapturerDrm::Start(bool show_cursor) {
  if (running_) {
    return 0;
  }

  if (outputs_.empty()) {
    LOG_ERROR("DRM screen capturer has no output to capture");
    return -1;
  }

  show_cursor_ = show_cursor;
  paused_ = false;

  int probe_index = monitor_index_.load();
  if (probe_index < 0 || probe_index >= static_cast<int>(outputs_.size())) {
    probe_index = 0;
  }

  if (!CaptureOutputFrame(outputs_[probe_index], false)) {
    LOG_ERROR("DRM start probe failed on output {}", outputs_[probe_index].name);
    return -1;
  }

  running_ = true;
  thread_ = std::thread([this]() { CaptureLoop(); });
  return 0;
}

int ScreenCapturerDrm::Stop() {
  if (!running_) {
    return 0;
  }

  running_ = false;
  if (thread_.joinable()) {
    thread_.join();
  }
  return 0;
}

int ScreenCapturerDrm::Pause([[maybe_unused]] int monitor_index) {
  paused_ = true;
  return 0;
}

int ScreenCapturerDrm::Resume([[maybe_unused]] int monitor_index) {
  paused_ = false;
  return 0;
}

int ScreenCapturerDrm::SwitchTo(int monitor_index) {
  if (monitor_index < 0 ||
      monitor_index >= static_cast<int>(display_info_list_.size())) {
    LOG_ERROR("Invalid DRM monitor index: {}", monitor_index);
    return -1;
  }

  monitor_index_ = monitor_index;
  return 0;
}

int ScreenCapturerDrm::ResetToInitialMonitor() {
  monitor_index_ = initial_monitor_index_;
  return 0;
}

std::vector<DisplayInfo> ScreenCapturerDrm::GetDisplayInfoList() {
  return display_info_list_;
}

bool ScreenCapturerDrm::RefreshIdleOutputs(
    const std::function<bool(const std::vector<DisplayInfo>&)>& accept) {
  if (running_) return false;
  ScreenCapturerDrm snapshot;
  if (!snapshot.DiscoverOutputs(true) || !accept(snapshot.display_info_list_)) return false;
  devices_.swap(snapshot.devices_);
  outputs_.swap(snapshot.outputs_);
  display_info_list_.swap(snapshot.display_info_list_);
  monitor_index_ = initial_monitor_index_ = 0;
  return true;
}

bool ScreenCapturerDrm::DiscoverOutputs(bool idle) {
  for (int card_index = 0; card_index < kMaxDrmCards; ++card_index) {
    const std::string card_path = "/dev/dri/card" + std::to_string(card_index);
    const int fd = open(card_path.c_str(), O_RDWR | O_CLOEXEC);
    if (fd < 0) {
      continue;
    }

    drmModeRes* resources = drmModeGetResources(fd);
    if (!resources) {
      close(fd);
      continue;
    }

    DrmDevice device;
    device.fd = fd;
    device.path = card_path;
    devices_.push_back(device);
    const int device_slot = static_cast<int>(devices_.size()) - 1;
    const size_t output_count_before = outputs_.size();

    for (int i = 0; i < resources->count_connectors; ++i) {
      drmModeConnector* connector =
          idle ? drmModeGetConnectorCurrent(fd, resources->connectors[i])
               : drmModeGetConnector(fd, resources->connectors[i]);
      if (!connector) {
        continue;
      }

      if (connector->connection != DRM_MODE_CONNECTED ||
          connector->count_modes <= 0) {
        drmModeFreeConnector(connector);
        continue;
      }

      uint32_t crtc_id = 0;
      if (connector->encoder_id != 0) {
        drmModeEncoder* encoder = drmModeGetEncoder(fd, connector->encoder_id);
        if (encoder) {
          crtc_id = encoder->crtc_id;
          drmModeFreeEncoder(encoder);
        }
      }

      if (crtc_id == 0) {
        for (int enc_idx = 0; enc_idx < connector->count_encoders; ++enc_idx) {
          drmModeEncoder* encoder =
              drmModeGetEncoder(fd, connector->encoders[enc_idx]);
          if (!encoder) {
            continue;
          }
          if (encoder->crtc_id != 0) {
            crtc_id = encoder->crtc_id;
            drmModeFreeEncoder(encoder);
            break;
          }
          drmModeFreeEncoder(encoder);
        }
      }

      if (crtc_id == 0) {
        drmModeFreeConnector(connector);
        continue;
      }

      drmModeCrtc* crtc = drmModeGetCrtc(fd, crtc_id);
      if (!crtc || !crtc->mode_valid || crtc->width <= 0 || crtc->height <= 0) {
        if (crtc) {
          drmModeFreeCrtc(crtc);
        }
        drmModeFreeConnector(connector);
        continue;
      }

      DrmOutput output;
      output.device_index = device_slot;
      output.connector_id = connector->connector_id;
      output.crtc_id = crtc_id;
      output.left = crtc->x;
      output.top = crtc->y;
      output.width = static_cast<int>(crtc->width);
      output.height = static_cast<int>(crtc->height);
      output.name = std::string(ConnectorTypeName(connector->connector_type)) +
                    std::to_string(connector->connector_type_id);
      output.stream_id = MakeDisplayStreamId(outputs_.size());

      outputs_.push_back(output);
      display_info_list_.push_back(
          DisplayInfo(output.name, output.left, output.top,
                      output.left + output.width, output.top + output.height));

      if (!idle) {
        LOG_INFO("DRM output found: {} on {}, {}x{} @ ({}, {})", output.name,
                 card_path, output.width, output.height, output.left, output.top);
      }

      drmModeFreeCrtc(crtc);
      drmModeFreeConnector(connector);
    }

    drmModeFreeResources(resources);

    if (outputs_.size() == output_count_before) {
      close(fd);
      devices_.pop_back();
    }
  }

  if (outputs_.empty()) {
    return false;
  }

  if (!idle) LOG_INFO("DRM screen capturer discovered {} output(s)", outputs_.size());
  return true;
}

void ScreenCapturerDrm::CloseDevices() {
  for (auto& device : devices_) {
    if (device.fd >= 0) {
      close(device.fd);
      device.fd = -1;
    }
  }
  devices_.clear();
}

void ScreenCapturerDrm::CaptureLoop() {
  using clock = std::chrono::steady_clock;
  auto deadline = clock::now();

  while (running_) {
    const auto frame_start = clock::now();
    if (!paused_) {
      int index = monitor_index_.load();
      if (index >= 0 && index < static_cast<int>(outputs_.size())) {
        const bool ok = CaptureOutputFrame(outputs_[index], true);
        if (!ok) {
          ++consecutive_failures_;
          if (consecutive_failures_ == 1 || consecutive_failures_ % 60 == 0) {
            LOG_WARN("DRM capture failed (consecutive={})",
                     consecutive_failures_);
          }
        } else {
          consecutive_failures_ = 0;
        }
      }
    }

    const auto interval = std::chrono::nanoseconds(1'000'000'000 / fps_.load());
    deadline = std::max(deadline + interval, frame_start + interval / 2);
    std::this_thread::sleep_until(deadline);
  }
}

bool ScreenCapturerDrm::CaptureOutputFrame(const DrmOutput& output,
                                           bool emit_callback) {
  if (output.device_index < 0 ||
      output.device_index >= static_cast<int>(devices_.size())) {
    return false;
  }

  const int fd = devices_[output.device_index].fd;
  if (fd < 0) {
    return false;
  }

  drmModeCrtc* crtc = drmModeGetCrtc(fd, output.crtc_id);
  if (!crtc) {
    return false;
  }

  const uint32_t fb_id = crtc->buffer_id;
  drmModeFreeCrtc(crtc);
  if (fb_id == 0) {
    return false;
  }

  // Prefer drmModeGetFB2 for FourCC/modifier/multi-plane metadata, with full
  // multi-plane deduplicated RAII GEM closing and clean fallback to drmModeGetFB.
  linux_dmabuf::CrossDeskDrmModeFB2 fb2{};
  if (QueryFramebuffer2(fd, fb_id, &fb2)) {
    const std::array<uint32_t, 4> handles = {fb2.handles[0], fb2.handles[1],
                                             fb2.handles[2], fb2.handles[3]};
    linux_dmabuf::ScopedDrmGemHandles gem_guard(fd, handles, &CloseDrmGemHandle,
                                                nullptr);

    const int src_width = static_cast<int>(fb2.width);
    const int src_height = static_cast<int>(fb2.height);
    if (fb2.handles[0] == 0u || fb2.pitches[0] == 0u ||
        fb2.pitches[0] >
            static_cast<uint32_t>(std::numeric_limits<int>::max()) ||
        src_width <= 1 || src_height <= 1) {
      return false;
    }

    if (!linux_dmabuf::IsCpuMappableDrmModifier(fb2.flags, fb2.modifier)) {
      if (consecutive_failures_ == 0 || consecutive_failures_ % 60 == 0) {
        LOG_WARN(
            "DRM FB2 uses non-linear modifier 0x{:x} (format=0x{:x}); skipping "
            "linear CPU mmap to avoid garbled capture",
            fb2.modifier, fb2.pixel_format);
      }
      return false;
    }

    int capture_width = std::min(src_width, output.width);
    int capture_height = std::min(src_height, output.height);
    if (capture_width <= 0 || capture_height <= 0) {
      capture_width = src_width;
      capture_height = src_height;
    }
    capture_width &= ~1;
    capture_height &= ~1;
    if (capture_width <= 1 || capture_height <= 1) {
      return false;
    }

    if (fb2.pixel_format == linux_dmabuf::kFourccNv12) {
      const uint32_t y_handle = fb2.handles[0];
      const uint32_t uv_handle =
          fb2.handles[1] != 0u ? fb2.handles[1] : fb2.handles[0];
      const uint32_t y_pitch = fb2.pitches[0];
      const uint32_t uv_pitch = fb2.pitches[1];
      const size_t y_offset = static_cast<size_t>(fb2.offsets[0]);
      const size_t uv_offset = static_cast<size_t>(fb2.offsets[1]);
      if (y_pitch < static_cast<uint32_t>(capture_width) ||
          uv_pitch < static_cast<uint32_t>(capture_width) ||
          uv_handle == 0u) {
        return false;
      }

      const size_t uv_height = static_cast<size_t>(capture_height / 2);
      if (static_cast<size_t>(y_pitch) >
              std::numeric_limits<size_t>::max() /
                  static_cast<size_t>(capture_height) ||
          static_cast<size_t>(uv_pitch) >
              std::numeric_limits<size_t>::max() / uv_height) {
        return false;
      }
      const size_t y_span =
          static_cast<size_t>(y_pitch) * static_cast<size_t>(capture_height);
      const size_t uv_span = static_cast<size_t>(uv_pitch) * uv_height;
      if (y_offset > std::numeric_limits<size_t>::max() - y_span ||
          uv_offset > std::numeric_limits<size_t>::max() - uv_span) {
        return false;
      }
      const size_t y_end = y_offset + y_span;
      const size_t uv_end = uv_offset + uv_span;

      uint8_t* y_map = nullptr;
      size_t y_map_size = 0;
      int y_prime_fd = -1;
      uint8_t* uv_map = nullptr;
      size_t uv_map_size = 0;
      int uv_prime_fd = -1;

      const bool shared_bo = (y_handle == uv_handle);
      const size_t first_map_len = shared_bo ? std::max(y_end, uv_end) : y_end;
      if (!MapFramebuffer(fd, y_handle, first_map_len, &y_map, &y_map_size,
                          &y_prime_fd)) {
        return false;
      }

      const uint8_t* uv_base = nullptr;
      if (shared_bo) {
        if (y_map_size < y_end || y_map_size < uv_end) {
          UnmapFramebuffer(y_map, y_map_size, y_prime_fd);
          return false;
        }
        uv_base = y_map + uv_offset;
      } else {
        if (y_map_size < y_end ||
            !MapFramebuffer(fd, uv_handle, uv_end, &uv_map, &uv_map_size,
                            &uv_prime_fd) ||
            uv_map_size < uv_end) {
          UnmapFramebuffer(uv_map, uv_map_size, uv_prime_fd);
          UnmapFramebuffer(y_map, y_map_size, y_prime_fd);
          return false;
        }
        uv_base = uv_map + uv_offset;
      }

      const size_t out_y_size =
          static_cast<size_t>(capture_width) * static_cast<size_t>(capture_height);
      nv12_.resize(out_y_size + out_y_size / 2);
      auto* dst_y = nv12_.data();
      auto* dst_uv = dst_y + out_y_size;
      {
        linux_dmabuf::ScopedDmaBufCpuAccess y_sync(y_prime_fd, /*read=*/true,
                                                   /*write=*/false);
        linux_dmabuf::ScopedDmaBufCpuAccess uv_sync(
            shared_bo ? -1 : uv_prime_fd, /*read=*/true, /*write=*/false);
        const uint8_t* src_y = y_map + y_offset;
        for (int row = 0; row < capture_height; ++row) {
          std::memcpy(dst_y + static_cast<size_t>(row) * capture_width,
                      src_y + static_cast<size_t>(row) * y_pitch,
                      static_cast<size_t>(capture_width));
        }
        for (size_t row = 0; row < uv_height; ++row) {
          std::memcpy(dst_uv + row * static_cast<size_t>(capture_width),
                      uv_base + row * uv_pitch,
                      static_cast<size_t>(capture_width));
        }
      }

      UnmapFramebuffer(uv_map, uv_map_size, uv_prime_fd);
      UnmapFramebuffer(y_map, y_map_size, y_prime_fd);

      if (emit_callback && callback_) {
        callback_(nv12_.data(), static_cast<int>(nv12_.size()), capture_width,
                  capture_height, output.stream_id.c_str(), nullptr);
      }
      return true;
    }

    decltype(&libyuv::ARGBToNV12) convert_fn = nullptr;
    switch (fb2.pixel_format) {
      case linux_dmabuf::kFourccXrgb8888:
      case linux_dmabuf::kFourccArgb8888:
        convert_fn = libyuv::ARGBToNV12;
        break;
      case linux_dmabuf::kFourccXbgr8888:
      case linux_dmabuf::kFourccAbgr8888:
        convert_fn = libyuv::ABGRToNV12;
        break;
      default:
        LOG_WARN("DRM FB2 unsupported pixel format: 0x{:x}", fb2.pixel_format);
        return false;
    }

    const uint32_t pitch = fb2.pitches[0];
    const size_t offset = static_cast<size_t>(fb2.offsets[0]);
    if (static_cast<size_t>(pitch) < static_cast<size_t>(capture_width) * 4u) {
      return false;
    }
    const size_t required_bytes =
        static_cast<size_t>(pitch) * static_cast<size_t>(capture_height - 1) +
        static_cast<size_t>(capture_width) * 4u;
    if (offset > std::numeric_limits<size_t>::max() - required_bytes) {
      return false;
    }
    const size_t map_size = offset + required_bytes;

    uint8_t* mapped_ptr = nullptr;
    size_t mapped_size = 0;
    int prime_fd = -1;
    if (!MapFramebuffer(fd, fb2.handles[0], map_size, &mapped_ptr, &mapped_size,
                        &prime_fd)) {
      return false;
    }
    if (mapped_size < map_size) {
      LOG_WARN(
          "DRM FB2 mapped framebuffer truncated: mapped={} required={} "
          "({}x{}, pitch={}, offset={})",
          mapped_size, map_size, capture_width, capture_height, pitch, offset);
      UnmapFramebuffer(mapped_ptr, mapped_size, prime_fd);
      return false;
    }

    const size_t y_size =
        static_cast<size_t>(capture_width) * static_cast<size_t>(capture_height);
    nv12_.resize(y_size + y_size / 2);
    auto* y = nv12_.data();
    auto* uv = y + y_size;

    int convert_ret = -1;
    {
      linux_dmabuf::ScopedDmaBufCpuAccess sync(prime_fd, /*read=*/true,
                                               /*write=*/false);
      convert_ret = convert_fn(mapped_ptr + offset, static_cast<int>(pitch), y,
                               capture_width, uv, capture_width, capture_width,
                               capture_height);
    }
    UnmapFramebuffer(mapped_ptr, mapped_size, prime_fd);
    if (convert_ret != 0) return false;

    if (emit_callback && callback_) {
      callback_(nv12_.data(), static_cast<int>(nv12_.size()), capture_width,
                capture_height, output.stream_id.c_str(), nullptr);
    }
    return true;
  }

  drmModeFB* fb = drmModeGetFB(fd, fb_id);
  if (!fb) {
    return false;
  }

  const uint32_t handle = fb->handle;
  const uint32_t pitch = fb->pitch;
  const int src_width = static_cast<int>(fb->width);
  const int src_height = static_cast<int>(fb->height);
  const int bpp = static_cast<int>(fb->bpp);
  drmModeFreeFB(fb);

  // drmModeGetFB allocates a new GEM handle on this drm_file. Close it on
  // every exit path so repeated captures never leak VRAM/handle table entries.
  linux_dmabuf::ScopedDrmGemHandles gem_guard(fd, handle, &CloseDrmGemHandle,
                                              nullptr);

  if (handle == 0 || pitch == 0 ||
      pitch > static_cast<uint32_t>(std::numeric_limits<int>::max()) ||
      src_width <= 1 || src_height <= 1) {
    return false;
  }

  if (bpp != 32) {
    LOG_WARN("DRM capture unsupported bpp: {}", bpp);
    return false;
  }

  if (static_cast<size_t>(pitch) >
      std::numeric_limits<size_t>::max() / static_cast<size_t>(src_height)) {
    return false;
  }

  const size_t map_size =
      static_cast<size_t>(pitch) * static_cast<size_t>(src_height);
  uint8_t* mapped_ptr = nullptr;
  size_t mapped_size = 0;
  int prime_fd = -1;
  if (!MapFramebuffer(fd, handle, map_size, &mapped_ptr, &mapped_size,
                      &prime_fd)) {
    return false;
  }

  int capture_width = std::min(src_width, output.width);
  int capture_height = std::min(src_height, output.height);
  if (capture_width <= 0 || capture_height <= 0) {
    capture_width = src_width;
    capture_height = src_height;
  }

  capture_width &= ~1;
  capture_height &= ~1;
  if (capture_width <= 1 || capture_height <= 1 ||
      static_cast<size_t>(pitch) < static_cast<size_t>(capture_width) * 4u) {
    UnmapFramebuffer(mapped_ptr, mapped_size, prime_fd);
    return false;
  }

  const size_t required_bytes =
      static_cast<size_t>(pitch) * static_cast<size_t>(capture_height - 1) +
      static_cast<size_t>(capture_width) * 4u;
  if (mapped_size < required_bytes) {
    LOG_WARN(
        "DRM mapped framebuffer truncated: mapped={} required={} ({}x{}, "
        "pitch={})",
        mapped_size, required_bytes, capture_width, capture_height, pitch);
    UnmapFramebuffer(mapped_ptr, mapped_size, prime_fd);
    return false;
  }

  const size_t y_size =
      static_cast<size_t>(capture_width) * static_cast<size_t>(capture_height);
  nv12_.resize(y_size + y_size / 2);
  auto* y = nv12_.data();
  auto* uv = y + y_size;

  int convert_ret = -1;
  {
    linux_dmabuf::ScopedDmaBufCpuAccess sync(prime_fd, /*read=*/true,
                                             /*write=*/false);
    convert_ret =
        libyuv::ARGBToNV12(mapped_ptr, static_cast<int>(pitch), y,
                           capture_width, uv, capture_width, capture_width,
                           capture_height);
  }

  UnmapFramebuffer(mapped_ptr, mapped_size, prime_fd);
  if (convert_ret != 0) return false;

  if (emit_callback && callback_) {
    callback_(nv12_.data(), static_cast<int>(nv12_.size()), capture_width,
              capture_height, output.stream_id.c_str(), nullptr);
  }
  return true;
}

bool ScreenCapturerDrm::MapFramebuffer(int fd, uint32_t handle, size_t map_size,
                                       uint8_t** mapped_ptr,
                                       size_t* mapped_size,
                                       int* prime_fd) const {
  if (!mapped_ptr || !mapped_size || !prime_fd || map_size == 0) {
    return false;
  }

  *mapped_ptr = nullptr;
  *mapped_size = 0;
  *prime_fd = -1;

  drm_mode_map_dumb map_arg{};
  map_arg.handle = handle;
  if (drmIoctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &map_arg) == 0) {
    void* mapped = mmap(nullptr, map_size, PROT_READ, MAP_SHARED, fd,
                        static_cast<off_t>(map_arg.offset));
    if (mapped != MAP_FAILED) {
      *mapped_ptr = static_cast<uint8_t*>(mapped);
      *mapped_size = map_size;
      return true;
    }
  }

  int dma_fd = -1;
  if (drmPrimeHandleToFD(fd, handle, DRM_CLOEXEC, &dma_fd) == 0) {
    size_t dma_map_size = map_size;
    const off_t fd_size = lseek(dma_fd, 0, SEEK_END);
    if (fd_size > 0) {
      dma_map_size = std::min(map_size, static_cast<size_t>(fd_size));
    }

    void* mapped =
        mmap(nullptr, dma_map_size, PROT_READ, MAP_SHARED, dma_fd, 0);
    if (mapped != MAP_FAILED) {
      *mapped_ptr = static_cast<uint8_t*>(mapped);
      *mapped_size = dma_map_size;
      *prime_fd = dma_fd;
      return true;
    }

    close(dma_fd);
  }

  return false;
}

void ScreenCapturerDrm::UnmapFramebuffer(uint8_t* mapped_ptr, size_t mapped_size,
                                         int prime_fd) const {
  if (mapped_ptr && mapped_size > 0) {
    munmap(mapped_ptr, mapped_size);
  }

  if (prime_fd >= 0) {
    close(prime_fd);
  }
}

}  // namespace crossdesk

#else

#include "rd_log.h"

namespace crossdesk {

ScreenCapturerDrm::ScreenCapturerDrm() {}

ScreenCapturerDrm::~ScreenCapturerDrm() { Destroy(); }

bool ScreenCapturerDrm::RefreshIdleOutputs(
    const std::function<bool(const std::vector<DisplayInfo>&)>&) { return false; }

int ScreenCapturerDrm::Init([[maybe_unused]] const int fps, cb_desktop_data cb) {
  Destroy();
  callback_ = cb;
  LOG_WARN("DRM screen capturer disabled: libdrm headers not available");
  return -1;
}

int ScreenCapturerDrm::Destroy() {
  Stop();
  callback_ = nullptr;
  display_info_list_.clear();
  outputs_.clear();
  return 0;
}

int ScreenCapturerDrm::Start([[maybe_unused]] bool show_cursor) { return -1; }

int ScreenCapturerDrm::Stop() {
  running_ = false;
  if (thread_.joinable()) {
    thread_.join();
  }
  return 0;
}

int ScreenCapturerDrm::Pause([[maybe_unused]] int monitor_index) { return 0; }

int ScreenCapturerDrm::Resume([[maybe_unused]] int monitor_index) { return 0; }

int ScreenCapturerDrm::SwitchTo([[maybe_unused]] int monitor_index) {
  return -1;
}

int ScreenCapturerDrm::ResetToInitialMonitor() { return 0; }

std::vector<DisplayInfo> ScreenCapturerDrm::GetDisplayInfoList() {
  return display_info_list_;
}

bool ScreenCapturerDrm::DiscoverOutputs(bool) { return false; }

void ScreenCapturerDrm::CloseDevices() {}

void ScreenCapturerDrm::CaptureLoop() {}

bool ScreenCapturerDrm::CaptureOutputFrame(
    [[maybe_unused]] const DrmOutput& output,
    [[maybe_unused]] bool emit_callback) {
  return false;
}

bool ScreenCapturerDrm::MapFramebuffer([[maybe_unused]] int fd,
                                       [[maybe_unused]] uint32_t handle,
                                       [[maybe_unused]] size_t map_size,
                                       [[maybe_unused]] uint8_t** mapped_ptr,
                                       [[maybe_unused]] size_t* mapped_size,
                                       [[maybe_unused]] int* prime_fd) const {
  return false;
}

void ScreenCapturerDrm::UnmapFramebuffer([[maybe_unused]] uint8_t* mapped_ptr,
                                         [[maybe_unused]] size_t mapped_size,
                                         [[maybe_unused]] int prime_fd) const {}

}  // namespace crossdesk

#endif
