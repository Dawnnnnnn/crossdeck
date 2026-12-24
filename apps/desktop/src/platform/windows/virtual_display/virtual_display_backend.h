/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-24
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef CROSSDESK_VIRTUAL_DISPLAY_BACKEND_H_
#define CROSSDESK_VIRTUAL_DISPLAY_BACKEND_H_

#include <atomic>
#include <string>

#include "crossdeck_vda_driver_installer.h"
#include "crossdeck_vda_ioctl.h"

namespace crossdesk {

enum class VirtualDisplayBackendKind {
  kNone = 0,
  kCrossDeckVda = 1,
  kUsbmmidd = 2,
};

inline const char* VirtualDisplayBackendName(VirtualDisplayBackendKind kind) {
  switch (kind) {
    case VirtualDisplayBackendKind::kCrossDeckVda:
      return "crossdeck_vda";
    case VirtualDisplayBackendKind::kUsbmmidd:
      return "usbmmidd";
    case VirtualDisplayBackendKind::kNone:
      return "none";
  }
  return "none";
}

// Pure backend selection policy (unit-tested on all platforms).
struct VirtualDisplayBackendSelectionInput {
  bool is_64bit_build = false;
  bool is_os_eligible_for_vda = false;
  bool vda_interface_ready = false;
  bool vda_package_available = false;
  bool vda_blocked_by_policy = false;
  bool usbmmidd_package_available = false;
  bool usbmmidd_driver_installed = false;
};

inline VirtualDisplayBackendKind SelectVirtualDisplayBackend(
    const VirtualDisplayBackendSelectionInput& in) {
  if (in.is_64bit_build && in.is_os_eligible_for_vda &&
      !in.vda_blocked_by_policy &&
      (in.vda_interface_ready || in.vda_package_available)) {
    return VirtualDisplayBackendKind::kCrossDeckVda;
  }
  if (in.usbmmidd_package_available || in.usbmmidd_driver_installed) {
    return VirtualDisplayBackendKind::kUsbmmidd;
  }
  return VirtualDisplayBackendKind::kNone;
}

namespace vda_backend_detail {
inline std::atomic<bool>& PolicyBlockedFlag() {
  static std::atomic<bool> blocked{false};
  return blocked;
}
}  // namespace vda_backend_detail

inline void MarkCrossDeckVdaPolicyBlocked() {
  vda_backend_detail::PolicyBlockedFlag().store(true,
                                                std::memory_order_release);
}

inline void ClearCrossDeckVdaPolicyBlocked() {
  vda_backend_detail::PolicyBlockedFlag().store(false,
                                                std::memory_order_release);
}

inline bool IsCrossDeckVdaPolicyBlocked() {
  return vda_backend_detail::PolicyBlockedFlag().load(
      std::memory_order_acquire);
}

#if defined(_WIN32) && !defined(CROSSDESK_VDA_POLICY_ONLY)

inline bool IsCrossDeckVdaReadyForUse() {
  if (IsCrossDeckVdaPolicyBlocked() ||
      !vda::IsCurrentSystemEligibleForCrossDeckVda()) {
    return false;
  }
  return vda::ProbeCrossDeckVdaInterface();
}

#endif  // defined(_WIN32) && !defined(CROSSDESK_VDA_POLICY_ONLY)

}  // namespace crossdesk

#endif  // CROSSDESK_VIRTUAL_DISPLAY_BACKEND_H_
