/* Copyright (c) 2026 by DI JUNKUN, All Rights Reserved. */
#include "privacy_guard.h"

#include <X11/XKBlib.h>
#include <X11/Xatom.h>
#include <X11/extensions/XInput.h>
#include <X11/extensions/XInput2.h>
#include <X11/extensions/XTest.h>
#include <X11/extensions/Xfixes.h>
#include <X11/extensions/Xrandr.h>
#include <X11/keysym.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <tuple>
#include <type_traits>
#include <vector>

namespace crossdesk {
namespace {
using Clock = std::chrono::steady_clock;
using Gamma = std::unique_ptr<XRRCrtcGamma, decltype(&XRRFreeGamma)>;
using Resources =
    std::unique_ptr<XRRScreenResources, decltype(&XRRFreeScreenResources)>;
using CrtcInfo = std::unique_ptr<XRRCrtcInfo, decltype(&XRRFreeCrtcInfo)>;
volatile std::sig_atomic_t stopping = 0;
int x_error = 0;

void StopGuard(int) { stopping = 1; }
int OnXError(Display*, XErrorEvent* event) {
  x_error = event->error_code;
  return 0;
}

template <size_t N>
void SetText(char (&dest)[N], const std::string& text) {
  std::strncpy(dest, text.c_str(), N - 1);
  dest[N - 1] = '\0';
}

struct Output {
  Window root = 0;
  RRCrtc crtc = 0;
  RRMode mode = 0;
  int x = 0, y = 0;
  unsigned width = 0, height = 0;
  Rotation rotation = 0;
  std::vector<RROutput> connectors;
  Gamma saved{nullptr, XRRFreeGamma};

  bool SameLayout(const Output& other) const {
    return std::tie(root, crtc, mode, x, y, width, height, rotation,
                    connectors) == std::tie(other.root, other.crtc, other.mode,
                                            other.x, other.y, other.width,
                                            other.height, other.rotation,
                                            other.connectors);
  }
};

struct Device {
  int id = 0, use = 0, attachment = 0;
  bool keyboard = false, touch = false;
  std::string name;

  bool operator==(const Device& other) const {
    return std::tie(id, use, attachment, keyboard, touch, name) ==
           std::tie(other.id, other.use, other.attachment, other.keyboard,
                    other.touch, other.name);
  }
};

bool IsBlack(const XRRCrtcGamma* gamma) {
  if (!gamma || gamma->size <= 0) return false;
  for (int i = 0; i < gamma->size; ++i)
    if (gamma->red[i] || gamma->green[i] || gamma->blue[i]) return false;
  return true;
}

// This class lives only in the exec'd guard process. Its Xlib error handler is
// isolated from the GUI and capture threads' process-global error handlers.
class NativePrivacy {
 public:
  ~NativePrivacy() {
    Recover();
    if (display_) XCloseDisplay(display_);
  }

  void Query() {
    reply_.supported = reply_.input_supported = false;
    std::string error;
    if (!Initialize(error)) {
      SetText(reply_.capability_reason, error);
      return;
    }
    std::vector<Output> outputs;
    std::vector<Device> devices;
    if (!ReadOutputs(outputs, true, error) || !ReadDevices(devices, error)) {
      SetText(reply_.capability_reason, error);
      return;
    }
    const bool keyboard = std::any_of(devices.begin(), devices.end(),
                                      [](const auto& d) { return d.keyboard; });
    if (!keyboard) {
      SetText(reply_.capability_reason,
              "No local keyboard available for privacy recovery");
      return;
    }
    reply_.supported = true;
    // XIGrabDevice does not suppress XI 2.2 touch delivery. Do not advertise
    // input protection for touchscreens without a separate touch grab.
    reply_.input_supported = std::none_of(
        devices.begin(), devices.end(), [](const auto& d) { return d.touch; });
    SetText(reply_.capability_reason,
            reply_.input_supported
                ? "X11 privacy black screen available; local recovery: "
                  "Ctrl+Alt+Shift+F12"
                : "X11 privacy black screen available; touchscreen input "
                  "blocking is unavailable");
  }

  void SetLocalUnlockAllowed(bool allowed) { allow_local_unlock_ = allowed; }

  void Enable(bool block_input) {
    ++reply_.generation;
    reply_.failure[0] = '\0';
    reply_.emergency = false;
    if (!reply_.recovered) {
      Fail("Linux privacy resources are still in use");
      return;
    }
    Query();
    if (!reply_.supported || (block_input && !reply_.input_supported)) {
      Fail(reply_.capability_reason);
      return;
    }
    std::string error;
    keys_.clear();
    if (!Acquire(error) || !ReadOutputs(outputs_, true, error) ||
        !ReadDevices(devices_, error) || !ProtectInput(block_input, error)) {
      Fail(error);
      return;
    }
    x_error = 0;
    for (const auto& output : outputs_) {
      if (!Blank(output.crtc, output.saved->size)) {
        Fail("Cannot blank Linux display");
        return;
      }
    }
    for (int i = 0; i < ScreenCount(display_); ++i) {
      XFixesHideCursor(display_, RootWindow(display_, i));
      hidden_roots_.push_back(RootWindow(display_, i));
    }
    XSync(display_, False);
    if (x_error) {
      Fail("Cannot blank Linux displays or hide the local cursor");
      return;
    }
    // Active slave grabs temporarily detach devices. Snapshot after grabbing,
    // and monitor subsequent hardware/hierarchy changes during protection.
    if (!ReadDevices(devices_, error)) {
      Fail(error);
      return;
    }
    reply_.active = true;
    Check();
  }

  void Recover() {
    reply_.active = false;
    if (!display_) {
      reply_.recovered = true;
      return;
    }
    for (int id : grabbed_) XIUngrabDevice(display_, id, CurrentTime);
    grabbed_.clear();
    for (Window root : hidden_roots_) XFixesShowCursor(display_, root);
    hidden_roots_.clear();
    // Keep failed restorations for retry. Removed CRTCs no longer own a local
    // output; all still-present CRTCs must acknowledge the original ramp.
    for (auto it = outputs_.begin(); it != outputs_.end();) {
      x_error = 0;
      Resources resources(XRRGetScreenResourcesCurrent(display_, it->root),
                          XRRFreeScreenResources);
      if (!resources) {
        ++it;
        continue;
      }
      const bool exists =
          std::find(resources->crtcs, resources->crtcs + resources->ncrtc,
                    it->crtc) != resources->crtcs + resources->ncrtc;
      if (exists && it->saved) {
        if (!RestoreRamp(*it)) {
          ++it;
          continue;
        }
        XSync(display_, False);
        if (x_error) {
          ++it;
          continue;
        }
      }
      it = outputs_.erase(it);
    }
    keys_.clear();
    if (outputs_.empty() && owner_) {
      XDestroyWindow(display_, owner_);
      owner_ = 0;
    }
    XSync(display_, False);
    reply_.recovered = outputs_.empty() && !owner_;
  }

  void ResetLinearGamma() {
    reply_.active = false;
    reply_.emergency = false;
    std::string error;
    if (!Initialize(error)) {
      // No controllable local X11 display remains; mark recovered so the
      // controller does not spin forever after X server teardown.
      SetText(reply_.failure, error);
      reply_.recovered = true;
      return;
    }
    x_error = 0;
    for (int screen = 0; screen < ScreenCount(display_); ++screen) {
      const Window root = RootWindow(display_, screen);
      XFixesShowCursor(display_, root);
      Resources resources(XRRGetScreenResourcesCurrent(display_, root),
                          XRRFreeScreenResources);
      if (!resources) continue;
      for (int i = 0; i < resources->ncrtc; ++i) {
        const RRCrtc crtc = resources->crtcs[i];
        CrtcInfo info(XRRGetCrtcInfo(display_, resources.get(), crtc),
                      XRRFreeCrtcInfo);
        if (!info || !info->mode || !info->noutput) continue;
        Gamma current(XRRGetCrtcGamma(display_, crtc), XRRFreeGamma);
        if (current && !IsBlack(current.get())) continue;
        const int size = XRRGetCrtcGammaSize(display_, crtc);
        if (size <= 0) continue;
        Gamma linear(XRRAllocGamma(size), XRRFreeGamma);
        if (!linear) continue;
        for (int j = 0; j < size; ++j) {
          const unsigned short value =
              size > 1
                  ? static_cast<unsigned short>(
                        (static_cast<uint32_t>(j) * 65535u +
                         static_cast<uint32_t>(size - 1) / 2u) /
                        static_cast<uint32_t>(size - 1))
                  : static_cast<unsigned short>(65535u);
          linear->red[j] = value;
          linear->green[j] = value;
          linear->blue[j] = value;
        }
        XRRSetCrtcGamma(display_, crtc, linear.get());
      }
    }
    XSync(display_, False);
    if (x_error) {
      SetText(reply_.failure,
              "Cannot restore linear Linux display gamma after guard failure");
      reply_.recovered = false;
    } else {
      reply_.failure[0] = '\0';
      reply_.recovered = true;
    }
  }

  void Fail(const std::string& reason) {
    SetText(reply_.failure, reason);
    Recover();
  }

  void Poll() {
    if (!display_) return;
    bool display_event = false;
    while (XPending(display_)) {
      XEvent event{};
      XNextEvent(display_, &event);
      if (event.type == randr_event_base_ + RRScreenChangeNotify ||
          event.type == randr_event_base_ + RRNotify) {
        display_event = true;
        continue;
      }
      if (event.type != GenericEvent || event.xcookie.extension != xi_opcode_ ||
          !XGetEventData(display_, &event.xcookie))
        continue;
      if (reply_.active) {
        const int type = event.xcookie.evtype;
        if (type == XI_KeyPress || type == XI_KeyRelease) {
          const auto* key = static_cast<XIDeviceEvent*>(event.xcookie.data);
          Key(key->sourceid, key->detail, type == XI_KeyPress);
        } else if (!blocking_ &&
                   (type == XI_RawKeyPress || type == XI_RawKeyRelease)) {
          const auto* key = static_cast<XIRawEvent*>(event.xcookie.data);
          Key(key->sourceid, key->detail, type == XI_RawKeyPress);
        }
      }
      XFreeEventData(display_, &event.xcookie);
    }
    if (reply_.active &&
        (display_event || Clock::now() - checked_ >= std::chrono::milliseconds(100)))
      Check(display_event);
    if (!reply_.active && !reply_.recovered) Recover();
  }

  const LinuxPrivacyReply& Reply() const { return reply_; }
  int Connection() const { return display_ ? ConnectionNumber(display_) : -1; }
  void AcknowledgeEmergency() { reply_.emergency = false; }

 private:
  bool Initialize(std::string& error) {
    if (initialized_) return true;
    const char* session = std::getenv("XDG_SESSION_TYPE");
    const char* wayland = std::getenv("WAYLAND_DISPLAY");
    if ((session && std::strcmp(session, "wayland") == 0) ||
        (wayland && *wayland)) {
      error =
          "Linux privacy screen requires an X11 session; Wayland is "
          "unsupported";
      return false;
    }
    const char* address = std::getenv("DISPLAY");
    if (!address ||
        (*address != ':' && std::strncmp(address, "unix:", 5) != 0)) {
      error = "Linux privacy screen requires a local X11 display";
      return false;
    }
    if (!display_) display_ = XOpenDisplay(nullptr);
    if (!display_) {
      error = "Cannot open the local X11 display";
      return false;
    }
    int event = 0, code = 0, opcode = 0;
    int major = 1, minor = 3;
    if (XQueryExtension(display_, "XWAYLAND", &opcode, &event, &code)) {
      error = "XWayland cannot protect native Wayland displays";
      return false;
    }
    if (!XRRQueryExtension(display_, &randr_event_base_, &code) ||
        !XRRQueryVersion(display_, &major, &minor) || major < 1 ||
        (major == 1 && minor < 3)) {
      error = "Linux privacy screen requires RandR 1.3 display gamma control";
      return false;
    }
    major = 4;
    minor = 0;
    if (!XFixesQueryExtension(display_, &event, &code) ||
        !XFixesQueryVersion(display_, &major, &minor) || major < 4) {
      error = "Linux privacy screen requires XFixes 4 cursor hiding";
      return false;
    }
    major = 2;
    minor = 2;
    if (!XQueryExtension(display_, "XInputExtension", &xi_opcode_, &event,
                         &code) ||
        XIQueryVersion(display_, &major, &minor) != Success || major < 2) {
      error = "Linux privacy screen requires XInput 2 local input monitoring";
      return false;
    }
    xtest_property_ = XInternAtom(display_, "XTEST Device", True);
    if (!xtest_property_ ||
        !XTestQueryExtension(display_, &event, &code, &major, &minor)) {
      error = "Cannot identify X11 remote input devices";
      return false;
    }
    selection_ = XInternAtom(display_, "_CROSSDECK_PRIVACY_GUARD", False);
    std::array<unsigned char, XIMaskLen(XI_LASTEVENT)> bits{};
    XISetMask(bits.data(), XI_RawKeyPress);
    XISetMask(bits.data(), XI_RawKeyRelease);
    XIEventMask mask{XIAllDevices, static_cast<int>(bits.size()), bits.data()};
    x_error = 0;
    for (int i = 0; i < ScreenCount(display_); ++i) {
      const auto root = RootWindow(display_, i);
      XISelectEvents(display_, root, &mask, 1);
      XRRSelectInput(display_, root, RRScreenChangeNotifyMask |
                     RRCrtcChangeNotifyMask | RROutputChangeNotifyMask);
    }
    XSync(display_, False);
    if (x_error) {
      error = "Cannot monitor the local privacy recovery shortcut";
      return false;
    }
    initialized_ = true;
    return true;
  }

  bool SaveRamp(Output& output, std::string& error) {
    output.saved.reset(XRRGetCrtcGamma(display_, output.crtc));
    if (output.saved && output.saved->size > 0 && !IsBlack(output.saved.get())) return true;
    error = "Display gamma control is unavailable or the display is already blank";
    return false;
  }

  bool Blank(RRCrtc crtc, int size) {
    if (size <= 0) return false;
    Gamma black(XRRAllocGamma(size), XRRFreeGamma);
    if (!black) return false;
    std::fill_n(black->red, size, 0);
    std::fill_n(black->green, size, 0);
    std::fill_n(black->blue, size, 0);
    XRRSetCrtcGamma(display_, crtc, black.get());
    return true;
  }

  bool RestoreRamp(const Output& output) {
    const int size = XRRGetCrtcGammaSize(display_, output.crtc);
    if (size <= 0) return false;
    if (size == output.saved->size) {
      XRRSetCrtcGamma(display_, output.crtc, output.saved.get());
      return true;
    }
    // A mode change can change the hardware LUT size. Preserve the saved
    // channel curves, including their endpoints, in the new table.
    Gamma scaled(XRRAllocGamma(size), XRRFreeGamma);
    if (!scaled) return false;
    for (int i = 0; i < size; ++i) {
      const double position = double(i) * (output.saved->size - 1) / std::max(1, size - 1);
      const int lo = static_cast<int>(position), hi = std::min(lo + 1, output.saved->size - 1);
      const auto sample = [&](const unsigned short* channel) {
        return static_cast<unsigned short>(channel[lo] + (position - lo) * (channel[hi] - channel[lo]));
      };
      scaled->red[i] = sample(output.saved->red);
      scaled->green[i] = sample(output.saved->green);
      scaled->blue[i] = sample(output.saved->blue);
    }
    XRRSetCrtcGamma(display_, output.crtc, scaled.get());
    return true;
  }

  bool ReadOutputs(std::vector<Output>& outputs, bool save,
                   std::string& error) {
    outputs.clear();
    x_error = 0;
    for (int screen = 0; screen < ScreenCount(display_); ++screen) {
      const Window root = RootWindow(display_, screen);
      Resources resources(XRRGetScreenResourcesCurrent(display_, root),
                          XRRFreeScreenResources);
      if (!resources) {
        error = "Cannot enumerate Linux display outputs";
        return false;
      }
      for (int i = 0; i < resources->ncrtc; ++i) {
        CrtcInfo info(
            XRRGetCrtcInfo(display_, resources.get(), resources->crtcs[i]),
            XRRFreeCrtcInfo);
        if (!info) {
          error = "Cannot inspect Linux display controller";
          return false;
        }
        if (!info->mode || !info->noutput) continue;
        Output output;
        output.root = root;
        output.crtc = resources->crtcs[i];
        output.mode = info->mode;
        output.x = info->x;
        output.y = info->y;
        output.width = info->width;
        output.height = info->height;
        output.rotation = info->rotation;
        output.connectors.assign(info->outputs, info->outputs + info->noutput);
        std::sort(output.connectors.begin(), output.connectors.end());
        if (save && !SaveRamp(output, error)) return false;
        outputs.push_back(std::move(output));
      }
    }
    XSync(display_, False);
    if (x_error || (save && outputs.empty())) {
      error = "No controllable Linux display outputs";
      return false;
    }
    return true;
  }

  bool ReadDevices(std::vector<Device>& devices, std::string& error) {
    devices.clear();
    x_error = 0;
    int count = 0;
    XIDeviceInfo* info = XIQueryDevice(display_, XIAllDevices, &count);
    if (!info) {
      error = "Cannot enumerate local X11 input devices";
      return false;
    }
    for (int i = 0; i < count; ++i) {
      const auto& d = info[i];
      if (!d.enabled || d.use == XIMasterPointer || d.use == XIMasterKeyboard)
        continue;
      Atom type = None;
      int format = 0;
      unsigned long items = 0, remaining = 0;
      unsigned char* value = nullptr;
      const int result =
          XIGetProperty(display_, d.deviceid, xtest_property_, 0, 1, False,
                        XA_INTEGER, &type, &format, &items, &remaining, &value);
      const bool injected = result == Success && type == XA_INTEGER &&
                            format == 8 && items == 1 && value && value[0] == 1;
      if (value) XFree(value);
      if (injected) continue;
      Device device;
      device.id = d.deviceid;
      device.use = d.use;
      device.attachment = d.attachment;
      device.name = d.name ? d.name : "";
      for (int c = 0; c < d.num_classes; ++c) {
        device.keyboard |= d.classes[c]->type == XIKeyClass;
        device.touch |= d.classes[c]->type == XITouchClass;
      }
      devices.push_back(std::move(device));
    }
    XIFreeDeviceInfo(info);
    XSync(display_, False);
    if (x_error) {
      error = "Cannot verify local X11 input devices";
      return false;
    }
    return true;
  }

  bool Acquire(std::string& error) {
    // A second instance must not save the first instance's black ramps as its
    // originals. Selection ownership and creation are atomic on this server.
    XGrabServer(display_);
    if (XGetSelectionOwner(display_, selection_) == None) {
      owner_ = XCreateSimpleWindow(display_, DefaultRootWindow(display_), 0, 0,
                                   1, 1, 0, 0, 0);
      XSetSelectionOwner(display_, selection_, owner_, CurrentTime);
    }
    XUngrabServer(display_);
    XSync(display_, False);
    if (!owner_ || XGetSelectionOwner(display_, selection_) != owner_) {
      error = "Another CrossDeck instance owns Linux privacy protection";
      return false;
    }
    reply_.recovered = false;
    return true;
  }

  bool ProtectInput(bool block_input, std::string& error) {
    blocking_ = block_input;
    if (!block_input) return true;
    for (const auto& device : devices_) {
      if (device.touch) {
        error = "Touchscreen privacy input blocking is unavailable";
        return false;
      }
      if (device.keyboard) {
        // Preserve held local modifiers for the emergency chord independently
        // of the releases sent to the master keyboard below.
        XDevice* keyboard = XOpenDevice(display_, device.id);
        XDeviceState* state =
            keyboard ? XQueryDeviceState(display_, keyboard) : nullptr;
        if (!state) {
          if (keyboard) XCloseDevice(display_, keyboard);
          error = "Cannot inspect held local keyboard input";
          return false;
        }
        XInputClass* input = state->data;
        for (int i = 0; i < state->num_classes; ++i) {
          if (input->c_class == KeyClass) {
            const auto* keys = reinterpret_cast<XKeyState*>(input);
            for (int key = 0; key < 256; ++key)
              keys_[device.id][key] = keys->keys[key / 8] & (1 << (key % 8));
          }
          input = reinterpret_cast<XInputClass*>(
              reinterpret_cast<char*>(input) + input->length);
        }
        XFreeDeviceState(state);
        XCloseDevice(display_, keyboard);
      }
      std::array<unsigned char, XIMaskLen(XI_LASTEVENT)> bits{};
      for (int type : {XI_KeyPress, XI_KeyRelease, XI_ButtonPress,
                       XI_ButtonRelease, XI_Motion})
        XISetMask(bits.data(), type);
      XIEventMask mask{device.id, static_cast<int>(bits.size()), bits.data()};
      const int result = XIGrabDevice(
          display_, device.id, DefaultRootWindow(display_), CurrentTime, None,
          GrabModeAsync, GrabModeAsync, False, &mask);
      if (result != GrabSuccess) {
        error = "Cannot grab every local X11 input device";
        return false;
      }
      grabbed_.push_back(device.id);
    }
    return ReleaseHeldInput(error);
  }

  bool ReleaseHeldInput(std::string& error) {
    // Slave grabs float physical devices, but their previous presses can
    // remain on the master. Release them after all grabs are installed so a
    // held local Ctrl/button cannot alter the remote controller's next input.
    int original_pointer = 0, count = 0;
    XIGetClientPointer(display_, None, &original_pointer);
    XIDeviceInfo* masters = XIQueryDevice(display_, XIAllMasterDevices, &count);
    if (!masters) {
      error = "Cannot inspect held X11 input";
      return false;
    }
    x_error = 0;
    bool ok = true;
    for (int i = 0; i < count; ++i) {
      if (masters[i].use != XIMasterPointer || !masters[i].enabled) continue;
      XISetClientPointer(display_, None, masters[i].deviceid);
      char keys[32]{};
      XQueryKeymap(display_, keys);
      for (int key = 8; key < 256; ++key)
        if (keys[key / 8] & (1 << (key % 8)))
          ok &= XTestFakeKeyEvent(display_, key, False, CurrentTime) != 0;
      Window root = None, child = None;
      double root_x = 0, root_y = 0, win_x = 0, win_y = 0;
      XIButtonState buttons{};
      XIModifierState modifiers{};
      XIGroupState group{};
      XIQueryPointer(display_, masters[i].deviceid, DefaultRootWindow(display_),
                     &root, &child, &root_x, &root_y, &win_x, &win_y, &buttons,
                     &modifiers, &group);
      for (int button = 1; button < buttons.mask_len * 8; ++button)
        if (XIMaskIsSet(buttons.mask, button))
          ok &= XTestFakeButtonEvent(display_, button, False, CurrentTime) != 0;
      if (buttons.mask) XFree(buttons.mask);
      XSync(display_, False);
      XQueryKeymap(display_, keys);
      for (char pressed : keys) ok &= pressed == 0;
      buttons = {};
      XIQueryPointer(display_, masters[i].deviceid, DefaultRootWindow(display_),
                     &root, &child, &root_x, &root_y, &win_x, &win_y, &buttons,
                     &modifiers, &group);
      for (int byte = 0; byte < buttons.mask_len; ++byte)
        ok &= buttons.mask[byte] == 0;
      if (buttons.mask) XFree(buttons.mask);
    }
    XIFreeDeviceInfo(masters);
    if (original_pointer) XISetClientPointer(display_, None, original_pointer);
    XSync(display_, False);
    if (!ok || x_error) {
      error = "Cannot release held X11 input for privacy";
      return false;
    }
    return true;
  }

  void Key(int source, int keycode, bool down) {
    if (keycode < 0 || keycode >= 256 ||
        std::none_of(devices_.begin(), devices_.end(), [source](const auto& d) {
          return d.id == source && d.keyboard;
        }))
      return;
    keys_[source][keycode] = down;
    bool ctrl = false, alt = false, shift = false;
    for (const auto& [id, keys] : keys_) {
      for (int code = 0; code < 256; ++code) {
        if (!keys[code]) continue;
        const KeySym symbol = XkbKeycodeToKeysym(display_, code, 0, 0);
        ctrl |= symbol == XK_Control_L || symbol == XK_Control_R;
        alt |= symbol == XK_Alt_L || symbol == XK_Alt_R;
        shift |= symbol == XK_Shift_L || symbol == XK_Shift_R;
      }
    }
    if (allow_local_unlock_ && down && ctrl && alt && shift &&
        XkbKeycodeToKeysym(display_, keycode, 0, 0) == XK_F12) {
      reply_.emergency = true;
      Recover();
    }
  }

  void Check(bool display_event = false) {
    checked_ = Clock::now();
    std::string error;
    std::vector<Output> current;
    std::vector<Device> devices;
    if (!ReadOutputs(current, false, error) || !ReadDevices(devices, error)) {
      Fail(error);
      return;
    }
    if (devices != devices_) {
      Fail("Local input devices changed; Linux privacy has been turned off");
      return;
    }
    x_error = 0;
    const auto active_before = std::count_if(outputs_.begin(), outputs_.end(),
        [](const Output& old) { return old.mode != None; });
    const bool layout_changed = display_event || static_cast<size_t>(active_before) != current.size() ||
        std::any_of(current.begin(), current.end(), [&](const Output& output) {
          return std::none_of(outputs_.begin(), outputs_.end(),
                              [&](const Output& old) { return old.SameLayout(output); });
        });
    // A modeset can reset the LUT on other CRTCs as well. Reapply every
    // active ramp, retaining originals even while a CRTC is disconnected.
    if (layout_changed) {
      for (auto& old : outputs_) old.mode = None;
      for (auto& output : current) {
        const auto crtc = output.crtc;
        auto old = std::find_if(outputs_.begin(), outputs_.end(), [&](const Output& saved) {
          return saved.crtc == crtc && saved.root == output.root;
        });
        if (old == outputs_.end()) {
          if (!SaveRamp(output, error)) {
            Fail(error);
            return;
          }
          outputs_.push_back(std::move(output));
        } else {
          output.saved = std::move(old->saved);
          *old = std::move(output);
        }
        if (!Blank(crtc, XRRGetCrtcGammaSize(display_, crtc))) {
          Fail("Cannot protect a changed Linux display");
          return;
        }
      }
    }
    for (const auto& output : outputs_) {
      if (!output.mode) continue;
      Gamma ramp(XRRGetCrtcGamma(display_, output.crtc), XRRFreeGamma);
      if (!IsBlack(ramp.get())) {
        Fail(
            "Display gamma protection was changed; Linux privacy is "
            "unavailable");
        return;
      }
    }
    XSync(display_, False);
    if (x_error || XGetSelectionOwner(display_, selection_) != owner_)
      Fail("Cannot verify Linux privacy protection");
  }

  Display* display_ = nullptr;
  bool initialized_ = false;
  bool blocking_ = false;
  int xi_opcode_ = 0;
  int randr_event_base_ = 0;
  Atom xtest_property_ = None, selection_ = None;
  Window owner_ = 0;
  std::vector<Output> outputs_;
  std::vector<Device> devices_;
  std::vector<int> grabbed_;
  std::vector<Window> hidden_roots_;
  std::map<int, std::array<bool, 256>> keys_;
  LinuxPrivacyReply reply_;
  bool allow_local_unlock_ = true;
  Clock::time_point checked_{};
};

// Runtime-loaded Wayland client + DRM DPMS privacy engine for Wayland sessions.
// Uses dlopen() so Minimal (HAS_WAYLAND=0, HAS_DRM=0) builds stay dependency-free
// while Full Wayland sessions gain topmost fullscreen privacy covers + DPMS fallback.
bool IsWaylandSessionEnv() {
  const char* session = std::getenv("XDG_SESSION_TYPE");
  const char* wayland = std::getenv("WAYLAND_DISPLAY");
  return (session && std::strcmp(session, "wayland") == 0) ||
         (wayland && *wayland);
}

int CreateAnonymousShmFile(size_t size) {
  int fd = -1;
#if defined(SYS_memfd_create)
  constexpr unsigned int kMfdCloexec = 0x0001u;
  fd = static_cast<int>(syscall(SYS_memfd_create, "crossdeck-privacy", kMfdCloexec));
#endif
  if (fd < 0) {
    char tmpl[] = "/tmp/crossdeck-privacy-shm-XXXXXX";
    fd = mkstemp(tmpl);
    if (fd >= 0) {
      unlink(tmpl);
      fcntl(fd, F_SETFD, FD_CLOEXEC);
    }
  }
  if (fd < 0) return -1;
  if (ftruncate(fd, static_cast<off_t>(size)) != 0) {
    close(fd);
    return -1;
  }
  return fd;
}

// Binary-compatible subset of libwayland-client's wire ABI.
struct WlMessage {
  const char* name;
  const char* signature;
  const struct WlInterface** types;
};

struct WlInterface {
  const char* name;
  int version;
  int method_count;
  const WlMessage* methods;
  int event_count;
  const WlMessage* events;
};

struct WlArray {
  size_t size;
  size_t alloc;
  void* data;
};

struct WlDisplay;
struct WlProxy;

struct WlRegistryListener {
  void (*global)(void* data, WlProxy* registry, uint32_t name,
                 const char* interface, uint32_t version);
  void (*global_remove)(void* data, WlProxy* registry, uint32_t name);
};

struct WlKeyboardListener {
  void (*keymap)(void* data, WlProxy* keyboard, uint32_t format, int32_t fd,
                 uint32_t size);
  void (*enter)(void* data, WlProxy* keyboard, uint32_t serial,
                WlProxy* surface, WlArray* keys);
  void (*leave)(void* data, WlProxy* keyboard, uint32_t serial,
                WlProxy* surface);
  void (*key)(void* data, WlProxy* keyboard, uint32_t serial, uint32_t time,
              uint32_t key, uint32_t state);
  void (*modifiers)(void* data, WlProxy* keyboard, uint32_t serial,
                    uint32_t mods_depressed, uint32_t mods_latched,
                    uint32_t mods_locked, uint32_t group);
  void (*repeat_info)(void* data, WlProxy* keyboard, int32_t rate,
                      int32_t delay);
};

struct XdgWmBaseListener {
  void (*ping)(void* data, WlProxy* wm_base, uint32_t serial);
};

struct XdgSurfaceListener {
  void (*configure)(void* data, WlProxy* surface, uint32_t serial);
};

struct XdgToplevelListener {
  void (*configure)(void* data, WlProxy* toplevel, int32_t width,
                    int32_t height, WlArray* states);
  void (*close)(void* data, WlProxy* toplevel);
};

struct WlrLayerSurfaceListener {
  void (*configure)(void* data, WlProxy* layer_surface, uint32_t serial,
                    uint32_t width, uint32_t height);
  void (*closed)(void* data, WlProxy* layer_surface);
};

struct WaylandClientDynApi {
  void* library = nullptr;
  bool available = false;

  WlDisplay* (*display_connect)(const char* name) = nullptr;
  void (*display_disconnect)(WlDisplay* display) = nullptr;
  int (*display_get_fd)(WlDisplay* display) = nullptr;
  int (*display_flush)(WlDisplay* display) = nullptr;
  int (*display_dispatch_pending)(WlDisplay* display) = nullptr;
  int (*display_prepare_read)(WlDisplay* display) = nullptr;
  int (*display_read_events)(WlDisplay* display) = nullptr;
  void (*display_cancel_read)(WlDisplay* display) = nullptr;
  int (*display_roundtrip)(WlDisplay* display) = nullptr;
  int (*display_get_error)(WlDisplay* display) = nullptr;

  void (*proxy_marshal)(WlProxy* proxy, uint32_t opcode, ...) = nullptr;
  WlProxy* (*proxy_marshal_constructor)(WlProxy* proxy, uint32_t opcode,
                                        const WlInterface* iface,
                                        ...) = nullptr;
  WlProxy* (*proxy_marshal_constructor_versioned)(WlProxy* proxy,
                                                  uint32_t opcode,
                                                  const WlInterface* iface,
                                                  uint32_t version,
                                                  ...) = nullptr;
  int (*proxy_add_listener)(WlProxy* proxy, void (**impl)(void),
                            void* data) = nullptr;
  void (*proxy_destroy)(WlProxy* proxy) = nullptr;

  const WlInterface* registry_iface = nullptr;
  const WlInterface* compositor_iface = nullptr;
  const WlInterface* shm_iface = nullptr;
  const WlInterface* shm_pool_iface = nullptr;
  const WlInterface* buffer_iface = nullptr;
  const WlInterface* surface_iface = nullptr;
  const WlInterface* output_iface = nullptr;
  const WlInterface* seat_iface = nullptr;
  const WlInterface* keyboard_iface = nullptr;

  // Protocol descriptors populated once against loaded core interfaces.
  WlInterface xdg_wm_base_iface{};
  WlInterface xdg_surface_iface{};
  WlInterface xdg_toplevel_iface{};
  WlInterface wlr_layer_shell_iface{};
  WlInterface wlr_layer_surface_iface{};

  bool Load() {
    if (available) return true;
    library = dlopen("libwayland-client.so.0", RTLD_LAZY | RTLD_LOCAL);
    if (!library) {
      library = dlopen("libwayland-client.so", RTLD_LAZY | RTLD_LOCAL);
    }
    if (!library) return false;

    auto sym = [this](auto& fn, const char* name) {
      fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(
          dlsym(library, name));
      return fn != nullptr;
    };

    const bool ok =
        sym(display_connect, "wl_display_connect") &&
        sym(display_disconnect, "wl_display_disconnect") &&
        sym(display_get_fd, "wl_display_get_fd") &&
        sym(display_flush, "wl_display_flush") &&
        sym(display_dispatch_pending, "wl_display_dispatch_pending") &&
        sym(display_prepare_read, "wl_display_prepare_read") &&
        sym(display_read_events, "wl_display_read_events") &&
        sym(display_cancel_read, "wl_display_cancel_read") &&
        sym(display_roundtrip, "wl_display_roundtrip") &&
        sym(display_get_error, "wl_display_get_error") &&
        sym(proxy_marshal, "wl_proxy_marshal") &&
        sym(proxy_marshal_constructor, "wl_proxy_marshal_constructor") &&
        sym(proxy_marshal_constructor_versioned,
            "wl_proxy_marshal_constructor_versioned") &&
        sym(proxy_add_listener, "wl_proxy_add_listener") &&
        sym(proxy_destroy, "wl_proxy_destroy") &&
        sym(registry_iface, "wl_registry_interface") &&
        sym(compositor_iface, "wl_compositor_interface") &&
        sym(shm_iface, "wl_shm_interface") &&
        sym(shm_pool_iface, "wl_shm_pool_interface") &&
        sym(buffer_iface, "wl_buffer_interface") &&
        sym(surface_iface, "wl_surface_interface") &&
        sym(output_iface, "wl_output_interface") &&
        sym(seat_iface, "wl_seat_interface") &&
        sym(keyboard_iface, "wl_keyboard_interface");
    if (!ok) {
      dlclose(library);
      library = nullptr;
      return false;
    }

    InitProtocolInterfaces();
    available = true;
    return true;
  }

  ~WaylandClientDynApi() {
    if (library) dlclose(library);
  }

 private:
  void InitProtocolInterfaces() {
    static const WlInterface* kNullTypes[4] = {nullptr, nullptr, nullptr,
                                               nullptr};
    static const WlInterface* xdg_get_surface_types[2];
    xdg_get_surface_types[0] = &xdg_surface_iface;
    xdg_get_surface_types[1] = surface_iface;

    static const WlInterface* xdg_get_toplevel_types[1];
    xdg_get_toplevel_types[0] = &xdg_toplevel_iface;

    static const WlInterface* xdg_set_parent_types[1];
    xdg_set_parent_types[0] = &xdg_toplevel_iface;

    static const WlInterface* xdg_set_fullscreen_types[1];
    xdg_set_fullscreen_types[0] = output_iface;

    static const WlInterface* xdg_seat_types[4];
    xdg_seat_types[0] = seat_iface;
    xdg_seat_types[1] = nullptr;
    xdg_seat_types[2] = nullptr;
    xdg_seat_types[3] = nullptr;

    static const WlMessage xdg_wm_base_methods[] = {
        {"destroy", "", kNullTypes},
        {"create_positioner", "n", kNullTypes},
        {"get_xdg_surface", "no", xdg_get_surface_types},
        {"pong", "u", kNullTypes},
    };
    static const WlMessage xdg_wm_base_events[] = {
        {"ping", "u", kNullTypes},
    };
    xdg_wm_base_iface = {"xdg_wm_base", 1, 4, xdg_wm_base_methods, 1,
                         xdg_wm_base_events};

    static const WlMessage xdg_surface_methods[] = {
        {"destroy", "", kNullTypes},
        {"get_toplevel", "n", xdg_get_toplevel_types},
        {"get_popup", "n?oo", kNullTypes},
        {"set_window_geometry", "iiii", kNullTypes},
        {"ack_configure", "u", kNullTypes},
    };
    static const WlMessage xdg_surface_events[] = {
        {"configure", "u", kNullTypes},
    };
    xdg_surface_iface = {"xdg_surface", 1, 5, xdg_surface_methods, 1,
                         xdg_surface_events};

    static const WlMessage xdg_toplevel_methods[] = {
        {"destroy", "", kNullTypes},
        {"set_parent", "?o", xdg_set_parent_types},
        {"set_title", "s", kNullTypes},
        {"set_app_id", "s", kNullTypes},
        {"show_window_menu", "ouii", xdg_seat_types},
        {"move", "ou", xdg_seat_types},
        {"resize", "ouu", xdg_seat_types},
        {"set_max_size", "ii", kNullTypes},
        {"set_min_size", "ii", kNullTypes},
        {"set_maximized", "", kNullTypes},
        {"unset_maximized", "", kNullTypes},
        {"set_fullscreen", "?o", xdg_set_fullscreen_types},
        {"unset_fullscreen", "", kNullTypes},
        {"set_minimized", "", kNullTypes},
    };
    static const WlMessage xdg_toplevel_events[] = {
        {"configure", "iia", kNullTypes},
        {"close", "", kNullTypes},
    };
    xdg_toplevel_iface = {"xdg_toplevel", 1, 14, xdg_toplevel_methods, 2,
                          xdg_toplevel_events};

    static const WlInterface* wlr_get_layer_surface_types[5];
    wlr_get_layer_surface_types[0] = &wlr_layer_surface_iface;
    wlr_get_layer_surface_types[1] = surface_iface;
    wlr_get_layer_surface_types[2] = output_iface;
    wlr_get_layer_surface_types[3] = nullptr;
    wlr_get_layer_surface_types[4] = nullptr;

    static const WlMessage wlr_layer_shell_methods[] = {
        {"get_layer_surface", "no?ous", wlr_get_layer_surface_types},
    };
    wlr_layer_shell_iface = {"zwlr_layer_shell_v1", 1, 1,
                             wlr_layer_shell_methods, 0, nullptr};

    static const WlMessage wlr_layer_surface_methods[] = {
        {"set_size", "uu", kNullTypes},
        {"set_anchor", "u", kNullTypes},
        {"set_exclusive_zone", "i", kNullTypes},
        {"set_margin", "iiii", kNullTypes},
        {"set_keyboard_interactivity", "u", kNullTypes},
        {"get_popup", "o", kNullTypes},
        {"ack_configure", "u", kNullTypes},
        {"destroy", "", kNullTypes},
    };
    static const WlMessage wlr_layer_surface_events[] = {
        {"configure", "uuu", kNullTypes},
        {"closed", "", kNullTypes},
    };
    wlr_layer_surface_iface = {"zwlr_layer_surface_v1", 1, 8,
                               wlr_layer_surface_methods, 2,
                               wlr_layer_surface_events};
  }
};

// Runtime-loaded DRM DPMS controller for optional display-off privacy and
// post-crash DPMS wake recovery.
class DrmDpmsController {
 public:
  ~DrmDpmsController() {
    RestoreAll();
    if (library_) dlclose(library_);
  }

  bool CanControl() {
    if (!Load()) return false;
    const auto now = Clock::now();
    if (probe_cached_ &&
        now - last_probe_at_ < std::chrono::seconds(30)) {
      return cached_can_control_;
    }
    cached_can_control_ = !ProbeConnectors().empty();
    last_probe_at_ = now;
    probe_cached_ = true;
    return cached_can_control_;
  }

  bool SetAllOff() {
    if (!Load()) return false;
    RestoreAll();
    probe_cached_ = false;
    const auto targets = ProbeConnectors();
    if (targets.empty()) return false;
    bool any_off = false;
    for (const auto& target : targets) {
      const int fd = open(target.card_path.c_str(), O_RDWR | O_CLOEXEC);
      if (fd < 0) continue;
      if (set_prop_(fd, target.connector_id, target.dpms_prop_id,
                    kDpmsOff) == 0) {
        saved_.push_back(target);
        any_off = true;
      }
      close(fd);
    }
    return any_off;
  }

  void RestoreAll() {
    if (!available_) {
      saved_.clear();
      return;
    }
    for (const auto& target : saved_) {
      const int fd = open(target.card_path.c_str(), O_RDWR | O_CLOEXEC);
      if (fd < 0) continue;
      set_prop_(fd, target.connector_id, target.dpms_prop_id,
                target.saved_value);
      close(fd);
    }
    saved_.clear();
  }

  void ResetAllOn() {
    if (!Load()) return;
    probe_cached_ = false;
    for (const auto& target : ProbeConnectors()) {
      const int fd = open(target.card_path.c_str(), O_RDWR | O_CLOEXEC);
      if (fd < 0) continue;
      set_prop_(fd, target.connector_id, target.dpms_prop_id, kDpmsOn);
      close(fd);
    }
    saved_.clear();
  }

  bool Active() const { return !saved_.empty(); }

 private:
  static constexpr uint64_t kDpmsOn = 0;
  static constexpr uint64_t kDpmsOff = 3;
  static constexpr uint32_t kDrmModeConnected = 1;

  struct DrmModeResLite {
    int count_fbs;
    uint32_t* fbs;
    int count_crtcs;
    uint32_t* crtcs;
    int count_connectors;
    uint32_t* connectors;
    int count_encoders;
    uint32_t* encoders;
    uint32_t min_width, max_width;
    uint32_t min_height, max_height;
  };

  struct DrmModeConnectorLite {
    uint32_t connector_id;
    uint32_t encoder_id;
    uint32_t connector_type;
    uint32_t connector_type_id;
    int connection;
    uint32_t mmWidth, mmHeight;
    int subpixel;
    int count_modes;
    void* modes;
    int count_props;
    uint32_t* props;
    uint64_t* prop_values;
    int count_encoders;
    uint32_t* encoders;
  };

  struct DrmModePropertyLite {
    uint32_t prop_id;
    uint32_t flags;
    char name[32];
    int count_values;
    uint64_t* values;
    int count_enums;
    void* enums;
    int count_blobs;
    uint32_t* blob_ids;
  };

  struct SavedConnector {
    std::string card_path;
    uint32_t connector_id = 0;
    uint32_t dpms_prop_id = 0;
    uint64_t saved_value = kDpmsOn;
  };

  bool Load() {
    if (available_) return true;
    library_ = dlopen("libdrm.so.2", RTLD_LAZY | RTLD_LOCAL);
    if (!library_) library_ = dlopen("libdrm.so", RTLD_LAZY | RTLD_LOCAL);
    if (!library_) return false;
    auto sym = [this](auto& fn, const char* name) {
      fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(
          dlsym(library_, name));
      return fn != nullptr;
    };
    const bool ok =
        sym(get_resources_, "drmModeGetResources") &&
        sym(free_resources_, "drmModeFreeResources") &&
        sym(get_connector_, "drmModeGetConnector") &&
        sym(free_connector_, "drmModeFreeConnector") &&
        sym(get_property_, "drmModeGetProperty") &&
        sym(free_property_, "drmModeFreeProperty") &&
        sym(set_prop_, "drmModeConnectorSetProperty");
    if (!ok) {
      dlclose(library_);
      library_ = nullptr;
      return false;
    }
    // Optional lightweight connector query (avoids kernel DDC/EDID re-probe)
    // and DRM Master permission checks (present in libdrm >= 2.4.50 / 2.4.98).
    sym(get_connector_current_, "drmModeGetConnectorCurrent");
    sym(is_master_, "drmIsMaster");
    sym(auth_magic_, "drmAuthMagic");
    available_ = true;
    return true;
  }

  bool HasDrmMasterAccess(int fd) const {
    if (fd < 0) return false;
    if (is_master_) {
      return is_master_(fd) != 0;
    }
    if (auth_magic_) {
      const int rc = auth_magic_(fd, 0u);
      return rc == 0 || rc == -EINVAL;
    }
    return false;
  }

  std::vector<SavedConnector> ProbeConnectors() {
    std::vector<SavedConnector> result;
    if (!available_) return result;
    auto get_conn =
        get_connector_current_ ? get_connector_current_ : get_connector_;
    for (int i = 0; i < 16; ++i) {
      const std::string card_path = "/dev/dri/card" + std::to_string(i);
      const int fd = open(card_path.c_str(), O_RDWR | O_CLOEXEC);
      if (fd < 0) continue;
      // Setting DPMS requires DRM Master; skip cards owned by another
      // compositor so unprivileged processes never false-positive and hit
      // EACCES during SetAllOff().
      if (!HasDrmMasterAccess(fd)) {
        close(fd);
        continue;
      }
      DrmModeResLite* res = get_resources_(fd);
      if (res) {
        for (int c = 0; c < res->count_connectors; ++c) {
          DrmModeConnectorLite* conn = get_conn(fd, res->connectors[c]);
          if (!conn) continue;
          if (conn->connection == static_cast<int>(kDrmModeConnected)) {
            for (int p = 0; p < conn->count_props; ++p) {
              DrmModePropertyLite* prop = get_property_(fd, conn->props[p]);
              if (!prop) continue;
              if (std::strcmp(prop->name, "DPMS") == 0) {
                result.push_back(
                    {card_path, conn->connector_id, prop->prop_id,
                     conn->prop_values[p]});
                free_property_(prop);
                break;
              }
              free_property_(prop);
            }
          }
          free_connector_(conn);
        }
        free_resources_(res);
      }
      close(fd);
    }
    return result;
  }

  void* library_ = nullptr;
  bool available_ = false;
  bool probe_cached_ = false;
  bool cached_can_control_ = false;
  Clock::time_point last_probe_at_{};
  DrmModeResLite* (*get_resources_)(int) = nullptr;
  void (*free_resources_)(DrmModeResLite*) = nullptr;
  DrmModeConnectorLite* (*get_connector_)(int, uint32_t) = nullptr;
  DrmModeConnectorLite* (*get_connector_current_)(int, uint32_t) = nullptr;
  void (*free_connector_)(DrmModeConnectorLite*) = nullptr;
  DrmModePropertyLite* (*get_property_)(int, uint32_t) = nullptr;
  void (*free_property_)(DrmModePropertyLite*) = nullptr;
  int (*set_prop_)(int, uint32_t, uint32_t, uint64_t) = nullptr;
  int (*is_master_)(int) = nullptr;
  int (*auth_magic_)(int, uint32_t) = nullptr;
  std::vector<SavedConnector> saved_;
};

class WaylandPrivacy {
 public:
  ~WaylandPrivacy() {
    Recover();
    DisconnectDisplay();
  }

  void SetLocalUnlockAllowed(bool allowed) { allow_local_unlock_ = allowed; }
  void SetPreferDisplayOff(bool prefer) { prefer_display_off_ = prefer; }

  void Query() {
    reply_.supported = false;
    reply_.input_supported = false;

    const bool wayland_ready = EnsureConnected();
    const bool has_layer_shell = wayland_ready && wlr_layer_shell_ != nullptr;
    const bool has_xdg = wayland_ready && xdg_wm_base_ != nullptr;
    const bool has_overlay =
        wayland_ready && compositor_ != nullptr && shm_ != nullptr &&
        (has_layer_shell || has_xdg);

    if (prefer_display_off_) {
      if (dpms_.CanControl()) {
        reply_.supported = true;
        reply_.input_supported = false;
        SetText(reply_.capability_reason,
                "DRM DPMS display-off privacy available");
        return;
      }
      SetText(reply_.capability_reason,
              "DRM DPMS display-off privacy requires DRM master access");
      return;
    }

    if (has_overlay && has_layer_shell) {
      reply_.supported = true;
      reply_.input_supported = true;
      SetText(reply_.capability_reason,
              "Wayland privacy overlay available (layer-shell); local "
              "recovery: Ctrl+Alt+Shift+F12");
      return;
    }
    if (has_overlay && has_xdg) {
      reply_.supported = true;
      reply_.input_supported = false;
      SetText(reply_.capability_reason,
              "Wayland fullscreen privacy cover available (xdg-shell); local "
              "recovery: Ctrl+Alt+Shift+F12");
      return;
    }
    if (dpms_.CanControl()) {
      reply_.supported = true;
      reply_.input_supported = false;
      SetText(reply_.capability_reason,
              "DRM DPMS display-off privacy available");
      return;
    }
    SetText(reply_.capability_reason,
            "Wayland privacy screen requires a Wayland compositor "
            "(layer-shell or xdg-shell) or DRM DPMS access");
  }

  void Enable(bool block_input) {
    ++reply_.generation;
    reply_.failure[0] = '\0';
    reply_.emergency = false;
    if (!reply_.recovered) {
      Fail("Linux privacy resources are still in use");
      return;
    }
    Query();
    if (!reply_.supported || (block_input && !reply_.input_supported)) {
      Fail(reply_.capability_reason);
      return;
    }

    bool engaged_any = false;
    if (prefer_display_off_ && dpms_.SetAllOff()) {
      engaged_any = true;
    }

    const bool can_overlay =
        display_ && compositor_ && shm_ && (wlr_layer_shell_ || xdg_wm_base_);
    if (can_overlay) {
      if (!CreateCoverSurfaces(block_input)) {
        if (!engaged_any) {
          Fail("Cannot create Wayland fullscreen privacy cover");
          return;
        }
      } else {
        engaged_any = true;
      }
    }

    if (!engaged_any) {
      Fail("Cannot engage Wayland privacy screen or DRM DPMS");
      return;
    }

    reply_.recovered = false;
    reply_.active = true;
  }

  void Recover() {
    reply_.active = false;
    DestroyCoverSurfaces();
    dpms_.RestoreAll();
    pressed_ctrl_ = false;
    pressed_alt_ = false;
    pressed_shift_ = false;
    emergency_requested_ = false;
    cover_closed_unexpectedly_ = false;
    if (display_ && wl_.available) {
      wl_.display_flush(display_);
      wl_.display_roundtrip(display_);
    }
    reply_.recovered = true;
  }

  void ResetLinearGamma() {
    reply_.active = false;
    reply_.emergency = false;
    DestroyCoverSurfaces();
    dpms_.ResetAllOn();
    reply_.failure[0] = '\0';
    reply_.recovered = true;
  }

  void Fail(const std::string& reason) {
    SetText(reply_.failure, reason);
    Recover();
  }

  void Poll() {
    if (!display_ || !wl_.available) return;
    if (wl_.display_dispatch_pending(display_) < 0) {
      if (reply_.active) {
        Fail("Wayland display disconnected during privacy protection");
      } else {
        DisconnectDisplay();
      }
      return;
    }
    const int fd = wl_.display_get_fd(display_);
    if (fd >= 0 && wl_.display_prepare_read(display_) == 0) {
      pollfd pfd{fd, POLLIN, 0};
      if (poll(&pfd, 1, 0) > 0 && (pfd.revents & POLLIN)) {
        if (wl_.display_read_events(display_) < 0) {
          if (reply_.active) {
            Fail("Wayland display connection error during privacy protection");
          } else {
            DisconnectDisplay();
          }
          return;
        }
      } else {
        wl_.display_cancel_read(display_);
      }
      if (wl_.display_dispatch_pending(display_) < 0) {
        if (reply_.active) {
          Fail("Wayland display disconnected during privacy protection");
        } else {
          DisconnectDisplay();
        }
        return;
      }
    }
    // Flush queued replies (xdg_wm_base.pong, ack_configure, deferred surface
    // commits) promptly so compositors never flag the cover unresponsive.
    if (wl_.display_flush(display_) < 0 && errno != EAGAIN) {
      if (reply_.active) {
        Fail("Wayland display flush failed during privacy protection");
      } else {
        DisconnectDisplay();
      }
      return;
    }
    if (wl_.display_get_error(display_) != 0) {
      if (reply_.active) {
        Fail("Wayland compositor protocol error; privacy screen turned off");
      } else {
        DisconnectDisplay();
      }
      return;
    }
    if (emergency_requested_) {
      emergency_requested_ = false;
      if (reply_.active && allow_local_unlock_) {
        reply_.emergency = true;
        Recover();
        return;
      }
    }
    if (cover_closed_unexpectedly_) {
      cover_closed_unexpectedly_ = false;
      if (reply_.active) {
        Fail("Wayland privacy cover was closed");
      }
    }
  }

  const LinuxPrivacyReply& Reply() const { return reply_; }
  int Connection() const {
    return (display_ && wl_.available) ? wl_.display_get_fd(display_) : -1;
  }
  void AcknowledgeEmergency() { reply_.emergency = false; }

 private:
  struct CoverSurface {
    WaylandPrivacy* owner = nullptr;
    WlProxy* surface = nullptr;
    WlProxy* layer_surface = nullptr;
    WlProxy* xdg_surface = nullptr;
    WlProxy* xdg_toplevel = nullptr;
    WlProxy* buffer = nullptr;
    int32_t width = 0;
    int32_t height = 0;
    bool configured = false;
    bool closed = false;
  };

  struct OutputEntry {
    uint32_t name = 0;
    WlProxy* proxy = nullptr;
  };

  static constexpr uint32_t kWlShmFormatXrgb8888 = 1u;
  static constexpr uint32_t kLayerOverlay = 3u;
  static constexpr uint32_t kAnchorAll = 1u | 2u | 4u | 8u;
  static constexpr uint32_t kKeyboardInteractivityNone = 0u;
  static constexpr uint32_t kKeyboardInteractivityExclusive = 1u;

  // Linux evdev keycodes (from <linux/input-event-codes.h>).
  static constexpr uint32_t kEvdevLeftCtrl = 29u;
  static constexpr uint32_t kEvdevRightCtrl = 97u;
  static constexpr uint32_t kEvdevLeftShift = 42u;
  static constexpr uint32_t kEvdevRightShift = 54u;
  static constexpr uint32_t kEvdevLeftAlt = 56u;
  static constexpr uint32_t kEvdevRightAlt = 100u;
  static constexpr uint32_t kEvdevF12 = 88u;

  bool EnsureConnected() {
    if (display_) {
      if (wl_.display_get_error(display_) == 0) {
        return true;
      }
      DisconnectDisplay();
    }
    if (!wl_.Load()) return false;
    display_ = wl_.display_connect(nullptr);
    if (!display_) return false;

    registry_ = wl_.proxy_marshal_constructor(
        reinterpret_cast<WlProxy*>(display_), 1u /* get_registry */,
        wl_.registry_iface, nullptr);
    if (!registry_) {
      DisconnectDisplay();
      return false;
    }

    static const WlRegistryListener kRegistryListener = {
        [](void* data, WlProxy* registry, uint32_t name, const char* iface,
           uint32_t version) {
          auto& self = *static_cast<WaylandPrivacy*>(data);
          self.OnRegistryGlobal(registry, name, iface, version);
        },
        [](void* data, WlProxy*, uint32_t name) {
          auto& self = *static_cast<WaylandPrivacy*>(data);
          for (auto it = self.outputs_.begin(); it != self.outputs_.end();
               ++it) {
            if (it->name == name) {
              if (it->proxy) self.wl_.proxy_destroy(it->proxy);
              self.outputs_.erase(it);
              break;
            }
          }
        }};
    wl_.proxy_add_listener(
        registry_,
        reinterpret_cast<void (**)(void)>(
            const_cast<WlRegistryListener*>(&kRegistryListener)),
        this);

    if (wl_.display_roundtrip(display_) < 0) {
      DisconnectDisplay();
      return false;
    }
    if (seat_ && !keyboard_) {
      BindKeyboard();
      wl_.display_roundtrip(display_);
    }
    return true;
  }

  void OnRegistryGlobal(WlProxy* registry, uint32_t name, const char* iface,
                        uint32_t version) {
    if (!iface) return;
    if (!compositor_ && std::strcmp(iface, "wl_compositor") == 0) {
      const uint32_t v = std::min(version, 4u);
      compositor_ = wl_.proxy_marshal_constructor_versioned(
          registry, 0u /* bind */, wl_.compositor_iface, v, name,
          wl_.compositor_iface->name, v, nullptr);
    } else if (!shm_ && std::strcmp(iface, "wl_shm") == 0) {
      shm_ = wl_.proxy_marshal_constructor_versioned(
          registry, 0u /* bind */, wl_.shm_iface, 1u, name,
          wl_.shm_iface->name, 1u, nullptr);
    } else if (!wlr_layer_shell_ &&
               std::strcmp(iface, "zwlr_layer_shell_v1") == 0) {
      wlr_layer_shell_ = wl_.proxy_marshal_constructor_versioned(
          registry, 0u /* bind */, &wl_.wlr_layer_shell_iface, 1u, name,
          wl_.wlr_layer_shell_iface.name, 1u, nullptr);
    } else if (!xdg_wm_base_ && std::strcmp(iface, "xdg_wm_base") == 0) {
      xdg_wm_base_ = wl_.proxy_marshal_constructor_versioned(
          registry, 0u /* bind */, &wl_.xdg_wm_base_iface, 1u, name,
          wl_.xdg_wm_base_iface.name, 1u, nullptr);
      if (xdg_wm_base_) {
        static const XdgWmBaseListener kWmListener = {
            [](void* data, WlProxy* wm_base, uint32_t serial) {
              auto& self = *static_cast<WaylandPrivacy*>(data);
              self.wl_.proxy_marshal(wm_base, 3u /* pong */, serial);
            }};
        wl_.proxy_add_listener(
            xdg_wm_base_,
            reinterpret_cast<void (**)(void)>(
                const_cast<XdgWmBaseListener*>(&kWmListener)),
            this);
      }
    } else if (!seat_ && std::strcmp(iface, "wl_seat") == 0) {
      seat_ = wl_.proxy_marshal_constructor_versioned(
          registry, 0u /* bind */, wl_.seat_iface, 1u, name,
          wl_.seat_iface->name, 1u, nullptr);
    } else if (std::strcmp(iface, "wl_output") == 0) {
      WlProxy* out = wl_.proxy_marshal_constructor_versioned(
          registry, 0u /* bind */, wl_.output_iface, 1u, name,
          wl_.output_iface->name, 1u, nullptr);
      if (out) {
        outputs_.push_back({name, out});
      }
    }
  }

  void BindKeyboard() {
    if (!seat_ || keyboard_) return;
    keyboard_ = wl_.proxy_marshal_constructor(
        seat_, 1u /* get_keyboard */, wl_.keyboard_iface, nullptr);
    if (!keyboard_) return;
    static const WlKeyboardListener kKeyboardListener = {
        [](void*, WlProxy*, uint32_t, int32_t fd, uint32_t) {
          if (fd >= 0) close(fd);
        },
        [](void*, WlProxy*, uint32_t, WlProxy*, WlArray*) {},
        [](void* data, WlProxy*, uint32_t, WlProxy*) {
          auto& self = *static_cast<WaylandPrivacy*>(data);
          self.pressed_ctrl_ = false;
          self.pressed_alt_ = false;
          self.pressed_shift_ = false;
        },
        [](void* data, WlProxy*, uint32_t, uint32_t, uint32_t key,
           uint32_t state) {
          auto& self = *static_cast<WaylandPrivacy*>(data);
          self.OnWaylandKey(key, state != 0u);
        },
        [](void*, WlProxy*, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) {},
        [](void*, WlProxy*, int32_t, int32_t) {}};
    wl_.proxy_add_listener(
        keyboard_,
        reinterpret_cast<void (**)(void)>(
            const_cast<WlKeyboardListener*>(&kKeyboardListener)),
        this);
  }

  void OnWaylandKey(uint32_t key, bool down) {
    if (key == kEvdevLeftCtrl || key == kEvdevRightCtrl) pressed_ctrl_ = down;
    if (key == kEvdevLeftAlt || key == kEvdevRightAlt) pressed_alt_ = down;
    if (key == kEvdevLeftShift || key == kEvdevRightShift) pressed_shift_ = down;
    if (reply_.active && allow_local_unlock_ && down && key == kEvdevF12 &&
        pressed_ctrl_ && pressed_alt_ && pressed_shift_) {
      emergency_requested_ = true;
    }
  }

  WlProxy* CreateBlackShmBuffer(int32_t width, int32_t height) {
    if (!shm_ || width <= 0 || height <= 0 || width > 16384 || height > 16384) {
      return nullptr;
    }
    const int32_t stride = width * 4;
    const size_t size =
        static_cast<size_t>(stride) * static_cast<size_t>(height);
    if (size > 0x7fffffffu) {
      return nullptr;
    }
    const int fd = CreateAnonymousShmFile(size);
    if (fd < 0) return nullptr;
    // Newly truncated memfd/temp file is zero-filled; in XRGB8888, all zeros
    // renders solid opaque black with zero alpha bleed-through.
    WlProxy* pool = wl_.proxy_marshal_constructor(
        shm_, 0u /* create_pool */, wl_.shm_pool_iface, nullptr, fd,
        static_cast<int32_t>(size));
    close(fd);
    if (!pool) return nullptr;
    WlProxy* buffer = wl_.proxy_marshal_constructor(
        pool, 0u /* create_buffer */, wl_.buffer_iface, nullptr, 0, width,
        height, stride, kWlShmFormatXrgb8888);
    wl_.proxy_marshal(pool, 1u /* destroy */);
    wl_.proxy_destroy(pool);
    return buffer;
  }

  void CommitCoverBuffer(CoverSurface& cover) {
    const int32_t w = cover.width > 0 ? cover.width : 1920;
    const int32_t h = cover.height > 0 ? cover.height : 1080;
    if (cover.buffer) {
      wl_.proxy_marshal(cover.buffer, 0u /* destroy */);
      wl_.proxy_destroy(cover.buffer);
      cover.buffer = nullptr;
    }
    cover.buffer = CreateBlackShmBuffer(w, h);
    if (!cover.buffer) return;
    wl_.proxy_marshal(cover.surface, 1u /* attach */, cover.buffer, 0, 0);
    wl_.proxy_marshal(cover.surface, 2u /* damage */, 0, 0, w, h);
    wl_.proxy_marshal(cover.surface, 6u /* commit */);
  }

  bool CreateCoverSurfaces(bool block_input) {
    DestroyCoverSurfaces();

    std::vector<WlProxy*> targets;
    for (const auto& entry : outputs_) {
      targets.push_back(entry.proxy);
    }
    if (targets.empty()) {
      targets.push_back(nullptr);
    }

    for (WlProxy* output : targets) {
      auto cover = std::make_unique<CoverSurface>();
      cover->owner = this;
      cover->surface = wl_.proxy_marshal_constructor(
          compositor_, 0u /* create_surface */, wl_.surface_iface, nullptr);
      if (!cover->surface) {
        DestroyCoverSurfaces();
        return false;
      }

      if (wlr_layer_shell_) {
        cover->layer_surface = wl_.proxy_marshal_constructor(
            wlr_layer_shell_, 0u /* get_layer_surface */,
            &wl_.wlr_layer_surface_iface, nullptr, cover->surface, output,
            kLayerOverlay, "crossdeck-privacy");
        if (!cover->layer_surface) {
          wl_.proxy_destroy(cover->surface);
          DestroyCoverSurfaces();
          return false;
        }
        static const WlrLayerSurfaceListener kLayerListener = {
            [](void* data, WlProxy* ls, uint32_t serial, uint32_t w,
               uint32_t h) {
              auto& c = *static_cast<CoverSurface*>(data);
              c.owner->wl_.proxy_marshal(ls, 6u /* ack_configure */, serial);
              c.width = w > 0 ? static_cast<int32_t>(w) : 1920;
              c.height = h > 0 ? static_cast<int32_t>(h) : 1080;
              c.configured = true;
              c.owner->CommitCoverBuffer(c);
            },
            [](void* data, WlProxy*) {
              auto& c = *static_cast<CoverSurface*>(data);
              c.closed = true;
              if (c.owner->reply_.active) {
                c.owner->cover_closed_unexpectedly_ = true;
              }
            }};
        wl_.proxy_add_listener(
            cover->layer_surface,
            reinterpret_cast<void (**)(void)>(
                const_cast<WlrLayerSurfaceListener*>(&kLayerListener)),
            cover.get());
        wl_.proxy_marshal(cover->layer_surface, 0u /* set_size */, 0u, 0u);
        wl_.proxy_marshal(cover->layer_surface, 1u /* set_anchor */,
                          kAnchorAll);
        wl_.proxy_marshal(cover->layer_surface, 2u /* set_exclusive_zone */,
                          -1);
        wl_.proxy_marshal(
            cover->layer_surface, 4u /* set_keyboard_interactivity */,
            (block_input || allow_local_unlock_)
                ? kKeyboardInteractivityExclusive
                : kKeyboardInteractivityNone);
        wl_.proxy_marshal(cover->surface, 6u /* commit */);
      } else if (xdg_wm_base_) {
        cover->xdg_surface = wl_.proxy_marshal_constructor(
            xdg_wm_base_, 2u /* get_xdg_surface */, &wl_.xdg_surface_iface,
            nullptr, cover->surface);
        if (!cover->xdg_surface) {
          wl_.proxy_destroy(cover->surface);
          DestroyCoverSurfaces();
          return false;
        }
        static const XdgSurfaceListener kXdgSurfaceListener = {
            [](void* data, WlProxy* xs, uint32_t serial) {
              auto& c = *static_cast<CoverSurface*>(data);
              c.owner->wl_.proxy_marshal(xs, 4u /* ack_configure */, serial);
              c.configured = true;
              c.owner->CommitCoverBuffer(c);
            }};
        wl_.proxy_add_listener(
            cover->xdg_surface,
            reinterpret_cast<void (**)(void)>(
                const_cast<XdgSurfaceListener*>(&kXdgSurfaceListener)),
            cover.get());

        cover->xdg_toplevel = wl_.proxy_marshal_constructor(
            cover->xdg_surface, 1u /* get_toplevel */, &wl_.xdg_toplevel_iface,
            nullptr);
        if (!cover->xdg_toplevel) {
          wl_.proxy_marshal(cover->xdg_surface, 0u /* destroy */);
          wl_.proxy_destroy(cover->xdg_surface);
          wl_.proxy_destroy(cover->surface);
          DestroyCoverSurfaces();
          return false;
        }
        static const XdgToplevelListener kToplevelListener = {
            [](void* data, WlProxy*, int32_t w, int32_t h, WlArray*) {
              auto& c = *static_cast<CoverSurface*>(data);
              if (w > 0 && h > 0) {
                c.width = w;
                c.height = h;
              }
            },
            [](void* data, WlProxy*) {
              auto& c = *static_cast<CoverSurface*>(data);
              c.closed = true;
              if (c.owner->reply_.active) {
                c.owner->cover_closed_unexpectedly_ = true;
              }
            }};
        wl_.proxy_add_listener(
            cover->xdg_toplevel,
            reinterpret_cast<void (**)(void)>(
                const_cast<XdgToplevelListener*>(&kToplevelListener)),
            cover.get());
        wl_.proxy_marshal(cover->xdg_toplevel, 2u /* set_title */,
                          "CrossDeck Privacy Screen");
        wl_.proxy_marshal(cover->xdg_toplevel, 3u /* set_app_id */,
                          "crossdeck-privacy");
        wl_.proxy_marshal(cover->xdg_toplevel, 11u /* set_fullscreen */,
                          output);
        wl_.proxy_marshal(cover->surface, 6u /* commit */);
      }
      covers_.push_back(std::move(cover));
    }

    if (wl_.display_roundtrip(display_) < 0) {
      DestroyCoverSurfaces();
      return false;
    }

    auto all_configured = [&]() {
      return !covers_.empty() &&
             std::all_of(covers_.begin(), covers_.end(),
                         [](const std::unique_ptr<CoverSurface>& c) {
                           return c && c->configured;
                         });
    };

    // Wait briefly for initial configure events; never commit a buffer before
    // configure/ack_configure (fatal xdg_surface / wlr_layer_surface protocol
    // violation). Any surface still awaiting configure will commit when its
    // configure event arrives during Poll().
    const int fd = wl_.display_get_fd(display_);
    const auto deadline = Clock::now() + std::chrono::milliseconds(200);
    while (!all_configured() && wl_.display_get_error(display_) == 0) {
      while (wl_.display_prepare_read(display_) != 0) {
        if (wl_.display_dispatch_pending(display_) < 0) {
          DestroyCoverSurfaces();
          return false;
        }
        if (all_configured()) break;
      }
      if (all_configured()) break;
      if (wl_.display_flush(display_) < 0 && errno != EAGAIN) {
        wl_.display_cancel_read(display_);
        DestroyCoverSurfaces();
        return false;
      }
      const auto remaining_ms =
          std::chrono::duration_cast<std::chrono::milliseconds>(
              deadline - Clock::now())
              .count();
      if (remaining_ms <= 0 || fd < 0) {
        wl_.display_cancel_read(display_);
        break;
      }
      pollfd pfd{fd, POLLIN, 0};
      const int pr = poll(&pfd, 1, static_cast<int>(remaining_ms));
      if (pr > 0 && (pfd.revents & POLLIN)) {
        if (wl_.display_read_events(display_) < 0 ||
            wl_.display_dispatch_pending(display_) < 0) {
          DestroyCoverSurfaces();
          return false;
        }
      } else {
        wl_.display_cancel_read(display_);
        if (pr == 0 || (pr < 0 && errno != EINTR) ||
            (pr > 0 && (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)))) {
          break;
        }
      }
    }

    if (wl_.display_flush(display_) < 0 && errno != EAGAIN) {
      DestroyCoverSurfaces();
      return false;
    }
    return !covers_.empty() && wl_.display_get_error(display_) == 0;
  }

  void DestroyCoverSurfaces() {
    if (wl_.available) {
      for (auto& cover : covers_) {
        if (!cover) continue;
        if (cover->layer_surface) {
          wl_.proxy_marshal(cover->layer_surface, 7u /* destroy */);
          wl_.proxy_destroy(cover->layer_surface);
        }
        if (cover->xdg_toplevel) {
          wl_.proxy_marshal(cover->xdg_toplevel, 0u /* destroy */);
          wl_.proxy_destroy(cover->xdg_toplevel);
        }
        if (cover->xdg_surface) {
          wl_.proxy_marshal(cover->xdg_surface, 0u /* destroy */);
          wl_.proxy_destroy(cover->xdg_surface);
        }
        if (cover->buffer) {
          wl_.proxy_marshal(cover->buffer, 0u /* destroy */);
          wl_.proxy_destroy(cover->buffer);
        }
        if (cover->surface) {
          wl_.proxy_marshal(cover->surface, 0u /* destroy */);
          wl_.proxy_destroy(cover->surface);
        }
      }
    }
    covers_.clear();
  }

  void DisconnectDisplay() {
    DestroyCoverSurfaces();
    if (wl_.available) {
      if (keyboard_) wl_.proxy_destroy(keyboard_);
      if (seat_) wl_.proxy_destroy(seat_);
      for (auto& out : outputs_) {
        if (out.proxy) wl_.proxy_destroy(out.proxy);
      }
      if (wlr_layer_shell_) wl_.proxy_destroy(wlr_layer_shell_);
      if (xdg_wm_base_) {
        wl_.proxy_marshal(xdg_wm_base_, 0u /* destroy */);
        wl_.proxy_destroy(xdg_wm_base_);
      }
      if (shm_) wl_.proxy_destroy(shm_);
      if (compositor_) wl_.proxy_destroy(compositor_);
      if (registry_) wl_.proxy_destroy(registry_);
      if (display_) wl_.display_disconnect(display_);
    }
    outputs_.clear();
    keyboard_ = nullptr;
    seat_ = nullptr;
    wlr_layer_shell_ = nullptr;
    xdg_wm_base_ = nullptr;
    shm_ = nullptr;
    compositor_ = nullptr;
    registry_ = nullptr;
    display_ = nullptr;
  }

  WaylandClientDynApi wl_;
  DrmDpmsController dpms_;
  WlDisplay* display_ = nullptr;
  WlProxy* registry_ = nullptr;
  WlProxy* compositor_ = nullptr;
  WlProxy* shm_ = nullptr;
  WlProxy* wlr_layer_shell_ = nullptr;
  WlProxy* xdg_wm_base_ = nullptr;
  WlProxy* seat_ = nullptr;
  WlProxy* keyboard_ = nullptr;
  std::vector<OutputEntry> outputs_;
  std::vector<std::unique_ptr<CoverSurface>> covers_;
  bool allow_local_unlock_ = true;
  bool prefer_display_off_ = false;
  bool pressed_ctrl_ = false;
  bool pressed_alt_ = false;
  bool pressed_shift_ = false;
  bool emergency_requested_ = false;
  bool cover_closed_unexpectedly_ = false;
  LinuxPrivacyReply reply_;
};

template <typename PrivacyEngine>
int RunPrivacyGuardLoop(int socket, PrivacyEngine& privacy) {
  auto heartbeat = Clock::now();
  bool connected = true;
  bool dirty = false;
  while (connected && !stopping) {
    pollfd fds[] = {{socket, POLLIN, 0}, {privacy.Connection(), POLLIN, 0}};
    poll(fds, 2, privacy.Reply().active ? 25 : 250);
    if (fds[0].revents & (POLLERR | POLLHUP | POLLNVAL)) break;
    for (int i = 0; i < 64; ++i) {
      LinuxPrivacyCommand command;
      const auto bytes = recv(socket, &command, sizeof(command), 0);
      if (bytes < 0 &&
          (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR))
        break;
      if (bytes != sizeof(command)) {
        connected = false;
        break;
      }
      heartbeat = Clock::now();
      switch (command) {
        case LinuxPrivacyCommand::query:
          if (!privacy.Reply().active) privacy.Query();
          dirty = true;
          break;
        case LinuxPrivacyCommand::query_overlay:
          if constexpr (std::is_same_v<PrivacyEngine, WaylandPrivacy>) {
            privacy.SetPreferDisplayOff(false);
          }
          if (!privacy.Reply().active) privacy.Query();
          dirty = true;
          break;
        case LinuxPrivacyCommand::query_display_off:
          if constexpr (std::is_same_v<PrivacyEngine, WaylandPrivacy>) {
            privacy.SetPreferDisplayOff(true);
          }
          if (!privacy.Reply().active) privacy.Query();
          dirty = true;
          break;
        case LinuxPrivacyCommand::enable:
          privacy.Enable(false);
          dirty = true;
          break;
        case LinuxPrivacyCommand::enable_blocking:
          privacy.Enable(true);
          dirty = true;
          break;
        case LinuxPrivacyCommand::recover:
          privacy.Recover();
          dirty = true;
          break;
        case LinuxPrivacyCommand::allow_local_unlock:
          privacy.SetLocalUnlockAllowed(true);
          break;
        case LinuxPrivacyCommand::forbid_local_unlock:
          privacy.SetLocalUnlockAllowed(false);
          break;
        case LinuxPrivacyCommand::prefer_overlay:
          if constexpr (std::is_same_v<PrivacyEngine, WaylandPrivacy>) {
            privacy.SetPreferDisplayOff(false);
          }
          break;
        case LinuxPrivacyCommand::prefer_display_off:
          if constexpr (std::is_same_v<PrivacyEngine, WaylandPrivacy>) {
            privacy.SetPreferDisplayOff(true);
          }
          break;
        case LinuxPrivacyCommand::heartbeat:
          dirty = true;
          break;
        case LinuxPrivacyCommand::reset_linear_gamma:
          privacy.ResetLinearGamma();
          dirty = true;
          break;
        default:
          connected = false;
          break;
      }
    }
    if (!connected || stopping) break;
    const auto before = privacy.Reply();
    privacy.Poll();
    if (privacy.Reply().active &&
        Clock::now() - heartbeat > std::chrono::seconds(3))
      privacy.Fail(
          "Privacy controller stopped responding; local desktop and input "
          "restored");
    const auto& after = privacy.Reply();
    dirty |= before.active != after.active ||
             before.recovered != after.recovered ||
             before.emergency != after.emergency ||
             std::strcmp(before.failure, after.failure) != 0;
    if (dirty) {
      const auto& reply = privacy.Reply();
      if (send(socket, &reply, sizeof(reply), MSG_NOSIGNAL) == sizeof(reply)) {
        dirty = false;
        privacy.AcknowledgeEmergency();
      } else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
        break;
    }
  }
  do {
    privacy.Recover();
    if (!privacy.Reply().recovered) poll(nullptr, 0, 250);
  } while (!privacy.Reply().recovered);
  const auto& reply = privacy.Reply();
  const auto ignored = send(socket, &reply, sizeof(reply), MSG_NOSIGNAL);
  (void)ignored;
  close(socket);
  return 0;
}
}  // namespace

int RunLinuxPrivacyGuard() {
  const int socket = kLinuxPrivacyGuardSocket;
  int type = 0;
  socklen_t length = sizeof(type);
  if (getsockopt(socket, SOL_SOCKET, SO_TYPE, &type, &length) != 0 ||
      type != SOCK_SEQPACKET)
    return 1;
  fcntl(socket, F_SETFD, FD_CLOEXEC);
  fcntl(socket, F_SETFL, O_NONBLOCK);
  struct sigaction action {};
  action.sa_handler = StopGuard;
  sigemptyset(&action.sa_mask);
  sigaction(SIGTERM, &action, nullptr);
  sigaction(SIGINT, &action, nullptr);
  sigaction(SIGHUP, &action, nullptr);
  if (IsWaylandSessionEnv()) {
    WaylandPrivacy wayland_privacy;
    return RunPrivacyGuardLoop(socket, wayland_privacy);
  }
  XSetErrorHandler(OnXError);
  NativePrivacy privacy;
  return RunPrivacyGuardLoop(socket, privacy);
}
}  // namespace crossdesk
