#ifndef CROSSDESK_MACOS_RAW_MOUSE_MAC_H_
#define CROSSDESK_MACOS_RAW_MOUSE_MAC_H_

#include <memory>

namespace crossdesk {

// Captures unaccelerated hardware mouse deltas via macOS IOHIDManager when
// Input Monitoring access is already granted (never triggers a TCC prompt).
class MacRawMouseCapture {
 public:
  MacRawMouseCapture();
  ~MacRawMouseCapture();

  MacRawMouseCapture(const MacRawMouseCapture&) = delete;
  MacRawMouseCapture& operator=(const MacRawMouseCapture&) = delete;

  bool Start();
  void Stop();

  // Returns true and atomically drains accumulated raw deltas only when a
  // hardware HID mouse report arrived within the recent activity window.
  bool TakeDelta(double& dx, double& dy);

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace crossdesk

#endif  // CROSSDESK_MACOS_RAW_MOUSE_MAC_H_
