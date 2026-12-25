#ifndef _CROSSDESK_LINUX_DMABUF_UTILS_H_
#define _CROSSDESK_LINUX_DMABUF_UTILS_H_

#include <sys/ioctl.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <limits>

#if defined(__has_include)
#if __has_include(<linux/dma-buf.h>)
#include <linux/dma-buf.h>
#define CROSSDESK_HAS_LINUX_DMABUF_HEADER 1
#endif
#if __has_include(<drm/drm_fourcc.h>)
#include <drm/drm_fourcc.h>
#define CROSSDESK_HAS_DRM_FOURCC_HEADER 1
#elif __has_include(<libdrm/drm_fourcc.h>)
#include <libdrm/drm_fourcc.h>
#define CROSSDESK_HAS_DRM_FOURCC_HEADER 1
#endif
#if __has_include(<drm/drm.h>)
#include <drm/drm.h>
#define CROSSDESK_HAS_DRM_UAPI_HEADER 1
#elif __has_include(<libdrm/drm.h>)
#include <libdrm/drm.h>
#define CROSSDESK_HAS_DRM_UAPI_HEADER 1
#endif
#if __has_include(<drm/drm_mode.h>)
#include <drm/drm_mode.h>
#define CROSSDESK_HAS_DRM_MODE_UAPI_HEADER 1
#elif __has_include(<libdrm/drm_mode.h>)
#include <libdrm/drm_mode.h>
#define CROSSDESK_HAS_DRM_MODE_UAPI_HEADER 1
#endif
#endif

namespace crossdesk {
namespace linux_dmabuf {

#if !defined(CROSSDESK_HAS_LINUX_DMABUF_HEADER)
struct dma_buf_sync {
  uint64_t flags;
};
constexpr uint64_t kDmaBufSyncRead = 1ULL << 0;
constexpr uint64_t kDmaBufSyncWrite = 2ULL << 0;
constexpr uint64_t kDmaBufSyncStart = 0ULL << 2;
constexpr uint64_t kDmaBufSyncEnd = 1ULL << 2;
constexpr unsigned long kDmaBufIoctlSync =
    _IOW('b', 0, struct dma_buf_sync);
#else
using DmaBufSyncPayload = ::dma_buf_sync;
constexpr uint64_t kDmaBufSyncRead = DMA_BUF_SYNC_READ;
constexpr uint64_t kDmaBufSyncWrite = DMA_BUF_SYNC_WRITE;
constexpr uint64_t kDmaBufSyncStart = DMA_BUF_SYNC_START;
constexpr uint64_t kDmaBufSyncEnd = DMA_BUF_SYNC_END;
constexpr unsigned long kDmaBufIoctlSync = DMA_BUF_IOCTL_SYNC;
#endif

#if defined(DRM_FORMAT_MOD_LINEAR)
constexpr uint64_t kDrmFormatModLinear = DRM_FORMAT_MOD_LINEAR;
#else
constexpr uint64_t kDrmFormatModLinear = 0ULL;
#endif

#if defined(DRM_FORMAT_MOD_INVALID)
constexpr uint64_t kDrmFormatModInvalid = DRM_FORMAT_MOD_INVALID;
#else
constexpr uint64_t kDrmFormatModInvalid = 0x00ffffffffffffffULL;
#endif

#if defined(DRM_MODE_FB_MODIFIERS)
constexpr uint32_t kDrmModeFbModifiers = DRM_MODE_FB_MODIFIERS;
#else
constexpr uint32_t kDrmModeFbModifiers = 1u << 1;
#endif

constexpr uint32_t MakeFourcc(char a, char b, char c, char d) noexcept {
  return static_cast<uint32_t>(static_cast<uint8_t>(a)) |
         (static_cast<uint32_t>(static_cast<uint8_t>(b)) << 8u) |
         (static_cast<uint32_t>(static_cast<uint8_t>(c)) << 16u) |
         (static_cast<uint32_t>(static_cast<uint8_t>(d)) << 24u);
}

constexpr uint32_t kFourccXrgb8888 = MakeFourcc('X', 'R', '2', '4');
constexpr uint32_t kFourccArgb8888 = MakeFourcc('A', 'R', '2', '4');
constexpr uint32_t kFourccXbgr8888 = MakeFourcc('X', 'B', '2', '4');
constexpr uint32_t kFourccAbgr8888 = MakeFourcc('A', 'B', '2', '4');
constexpr uint32_t kFourccNv12 = MakeFourcc('N', 'V', '1', '2');

// Binary-compatible mirror of libdrm's struct _drmModeFB2 so callers can
// dynamically resolve drmModeGetFB2 / drmModeFreeFB2 even against older
// libdrm headers.
struct CrossDeskDrmModeFB2 {
  uint32_t fb_id;
  uint32_t width;
  uint32_t height;
  uint32_t pixel_format;
  uint64_t modifier;
  uint32_t flags;
  uint32_t handles[4];
  uint32_t pitches[4];
  uint32_t offsets[4];
};

inline bool IsLinearDmaBufModifier(uint64_t modifier) noexcept {
  return modifier == kDrmFormatModLinear;
}

inline bool IsValidDmaBufModifier(uint64_t modifier) noexcept {
  return modifier != kDrmFormatModInvalid;
}

inline bool IsCpuMappableDrmModifier(uint32_t fb_flags,
                                     uint64_t modifier) noexcept {
  if ((fb_flags & kDrmModeFbModifiers) == 0u) {
    return true;
  }
  return modifier == kDrmFormatModLinear || modifier == kDrmFormatModInvalid;
}

using DmaBufIoctlFn = int (*)(int fd, unsigned long request, void* arg);

inline int DefaultDmaBufIoctl(int fd, unsigned long request, void* arg) {
  return ::ioctl(fd, request, arg);
}

inline bool DmaBufSync(int fd, bool start, bool read, bool write,
                       DmaBufIoctlFn ioctl_fn = &DefaultDmaBufIoctl) noexcept {
  if (fd < 0 || (!read && !write) || !ioctl_fn) {
    errno = EINVAL;
    return false;
  }

#if defined(CROSSDESK_HAS_LINUX_DMABUF_HEADER)
  ::dma_buf_sync sync{};
#else
  dma_buf_sync sync{};
#endif
  sync.flags = (start ? kDmaBufSyncStart : kDmaBufSyncEnd) |
               (read ? kDmaBufSyncRead : 0ULL) |
               (write ? kDmaBufSyncWrite : 0ULL);

  constexpr int kMaxEintrRetries = 8;
  for (int attempt = 0; attempt < kMaxEintrRetries; ++attempt) {
    if (ioctl_fn(fd, kDmaBufIoctlSync, &sync) == 0) {
      return true;
    }
    if (errno != EINTR) {
      return false;
    }
  }
  return false;
}

// RAII bracket for CPU access to a mmap'd DMA-BUF via DMA_BUF_IOCTL_SYNC.
class ScopedDmaBufCpuAccess {
 public:
  ScopedDmaBufCpuAccess(int fd, bool read, bool write,
                        DmaBufIoctlFn ioctl_fn = &DefaultDmaBufIoctl) noexcept
      : fd_(fd), read_(read), write_(write), ioctl_fn_(ioctl_fn) {
    if (fd_ >= 0 && (read_ || write_)) {
      active_ = DmaBufSync(fd_, /*start=*/true, read_, write_, ioctl_fn_);
    }
  }

  ScopedDmaBufCpuAccess(const ScopedDmaBufCpuAccess&) = delete;
  ScopedDmaBufCpuAccess& operator=(const ScopedDmaBufCpuAccess&) = delete;

  ~ScopedDmaBufCpuAccess() { End(); }

  bool active() const noexcept { return active_; }

  bool End() noexcept {
    if (!active_) {
      return true;
    }
    active_ = false;
    return DmaBufSync(fd_, /*start=*/false, read_, write_, ioctl_fn_);
  }

 private:
  int fd_ = -1;
  bool read_ = false;
  bool write_ = false;
  DmaBufIoctlFn ioctl_fn_ = &DefaultDmaBufIoctl;
  bool active_ = false;
};

struct DmaBufMapPlan {
  size_t map_offset = 0;      // Page-aligned offset passed to mmap().
  size_t map_length = 0;      // Length passed to mmap().
  size_t pixel_offset = 0;    // Byte offset from mmap() base to pixel (0, 0).
  size_t required_bytes = 0;  // Minimum pixel bytes required for width x height.
};

// Overflow-safe validation of a linear 2D plane inside a DMA-BUF or MemFd.
// `fd_size == 0` means the caller could not query the backing fd length via
// lseek() and validation relies on `maxsize`.
inline bool ValidateDmaBufMapRegion(size_t map_offset, size_t chunk_offset,
                                    size_t chunk_size, size_t maxsize,
                                    size_t fd_size, int width, int height,
                                    int stride, size_t bpp_bytes,
                                    size_t page_size,
                                    DmaBufMapPlan* plan_out) noexcept {
  if (!plan_out || width <= 0 || height <= 0 || stride <= 0 ||
      bpp_bytes == 0 || page_size == 0) {
    return false;
  }
  *plan_out = {};

  const size_t w = static_cast<size_t>(width);
  const size_t h = static_cast<size_t>(height);
  const size_t s = static_cast<size_t>(stride);
  if (w > std::numeric_limits<size_t>::max() / bpp_bytes) {
    return false;
  }
  const size_t row_bytes = w * bpp_bytes;
  if (s < row_bytes) {
    return false;
  }
  if (h > 1 && s > (std::numeric_limits<size_t>::max() - row_bytes) / (h - 1)) {
    return false;
  }
  const size_t required = (h - 1) * s + row_bytes;

  // Validate chunk_offset and chunk_size against maxsize if maxsize > 0.
  if (chunk_size > 0 && chunk_size < required) {
    return false;
  }
  if (maxsize > 0) {
    if (chunk_offset > maxsize || maxsize - chunk_offset < required) {
      return false;
    }
  }

  if (map_offset > std::numeric_limits<size_t>::max() - chunk_offset) {
    return false;
  }
  const size_t total_offset = map_offset + chunk_offset;
  if (total_offset > std::numeric_limits<size_t>::max() - required) {
    return false;
  }
  const size_t needed_end = total_offset + required;

  // If backing fd size is known, the plane must fit completely inside it.
  if (fd_size > 0 && needed_end > fd_size) {
    return false;
  }
  // If neither maxsize nor fd_size was provided, reject unbounded mapping.
  if (maxsize == 0 && fd_size == 0) {
    return false;
  }

  const size_t aligned_offset = (total_offset / page_size) * page_size;
  const size_t delta = total_offset - aligned_offset;
  if (required > std::numeric_limits<size_t>::max() - delta) {
    return false;
  }
  const size_t map_length = delta + required;
  if (aligned_offset >
      static_cast<size_t>(std::numeric_limits<off_t>::max())) {
    return false;
  }

  plan_out->map_offset = aligned_offset;
  plan_out->map_length = map_length;
  plan_out->pixel_offset = delta;
  plan_out->required_bytes = required;
  return true;
}

using GemCloseFn = int (*)(int fd, uint32_t handle, void* userdata);

inline int DefaultGemClose(int fd, uint32_t handle, void* /*userdata*/) {
#if defined(DRM_IOCTL_GEM_CLOSE)
  ::drm_gem_close close_arg{};
  close_arg.handle = handle;
  return ::ioctl(fd, DRM_IOCTL_GEM_CLOSE, &close_arg);
#else
  (void)fd;
  (void)handle;
  return -1;
#endif
}

// Multi-plane RAII GEM handle closer for drmModeGetFB / drmModeGetFB2.
// Deduplicates identical non-zero handles across planes (common for single-BO
// planar formats like NV12) so DRM_IOCTL_GEM_CLOSE is never called twice on
// the same handle.
class ScopedDrmGemHandles {
 public:
  ScopedDrmGemHandles(int fd, const std::array<uint32_t, 4>& handles,
                      GemCloseFn close_fn = &DefaultGemClose,
                      void* userdata = nullptr) noexcept
      : fd_(fd),
        handles_(handles),
        close_fn_(close_fn),
        userdata_(userdata) {}

  ScopedDrmGemHandles(int fd, uint32_t single_handle,
                      GemCloseFn close_fn = &DefaultGemClose,
                      void* userdata = nullptr) noexcept
      : ScopedDrmGemHandles(fd, {single_handle, 0u, 0u, 0u}, close_fn,
                            userdata) {}

  ScopedDrmGemHandles(const ScopedDrmGemHandles&) = delete;
  ScopedDrmGemHandles& operator=(const ScopedDrmGemHandles&) = delete;

  ~ScopedDrmGemHandles() { CloseAll(); }

  void CloseAll() noexcept {
    if (closed_ || fd_ < 0 || !close_fn_) {
      closed_ = true;
      return;
    }
    closed_ = true;
    std::array<uint32_t, 4> closed_handles{};
    size_t closed_count = 0;
    for (uint32_t h : handles_) {
      if (h == 0u) {
        continue;
      }
      bool already_closed = false;
      for (size_t i = 0; i < closed_count; ++i) {
        if (closed_handles[i] == h) {
          already_closed = true;
          break;
        }
      }
      if (already_closed) {
        continue;
      }
      closed_handles[closed_count++] = h;
      close_fn_(fd_, h, userdata_);
    }
  }

  void Release() noexcept { closed_ = true; }

 private:
  int fd_ = -1;
  std::array<uint32_t, 4> handles_{};
  GemCloseFn close_fn_ = &DefaultGemClose;
  void* userdata_ = nullptr;
  bool closed_ = false;
};

}  // namespace linux_dmabuf
}  // namespace crossdesk

#endif  // _CROSSDESK_LINUX_DMABUF_UTILS_H_
