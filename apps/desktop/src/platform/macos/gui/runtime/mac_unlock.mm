#include "mac_unlock.h"

#import <Foundation/Foundation.h>
#include <ApplicationServices/ApplicationServices.h>
#include <Carbon/Carbon.h>
#include <CoreGraphics/CoreGraphics.h>
#include <IOKit/hidsystem/IOHIDLib.h>
#include <IOKit/hidsystem/IOHIDParameter.h>
#include <IOKit/pwr_mgt/IOPMLib.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <openssl/crypto.h>
#include <pwd.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <limits>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "credential_store.h"
#include "platform/macos/input/mac_injected_event.h"
#include "rd_log.h"

namespace crossdesk::macos_unlock {

struct HostRequest {
  std::atomic<Outcome> outcome{Outcome::pending};
};

namespace {

using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

constexpr uint32_t kOdNodeTypeLocalNodes = 0x2200u;
constexpr auto kDisplayWakeTimeout = 2500ms;
constexpr auto kFocusSettleDelay = 350ms;
constexpr auto kUnlockConfirmTimeout = 3500ms;
constexpr auto kLayoutFetchTimeout = 500ms;

FailureBackoff& Backoff() {
  static FailureBackoff backoff;
  return backoff;
}

template <typename T>
class ScopedCF {
 public:
  explicit ScopedCF(T ref = nullptr) : ref_(ref) {}
  ~ScopedCF() { Reset(); }
  ScopedCF(const ScopedCF&) = delete;
  ScopedCF& operator=(const ScopedCF&) = delete;

  T get() const { return ref_; }
  explicit operator bool() const { return ref_ != nullptr; }

  void Reset(T ref = nullptr) {
    if (ref_) CFRelease(ref_);
    ref_ = ref;
  }

 private:
  T ref_ = nullptr;
};

class ScopedPowerAssertion {
 public:
  ScopedPowerAssertion() = default;
  ~ScopedPowerAssertion() { Reset(); }
  ScopedPowerAssertion(const ScopedPowerAssertion&) = delete;
  ScopedPowerAssertion& operator=(const ScopedPowerAssertion&) = delete;

  IOPMAssertionID* MutableId() { return &id_; }

  void Reset() {
    if (id_ != kIOPMNullAssertionID) {
      IOPMAssertionRelease(id_);
      id_ = kIOPMNullAssertionID;
    }
  }

 private:
  IOPMAssertionID id_ = kIOPMNullAssertionID;
};

class ScopedCleanseString {
 public:
  explicit ScopedCleanseString(std::string& value) : value_(value) {}
  ~ScopedCleanseString() { CleanseNow(); }
  ScopedCleanseString(const ScopedCleanseString&) = delete;
  ScopedCleanseString& operator=(const ScopedCleanseString&) = delete;

  void CleanseNow() {
    if (!value_.empty()) {
      OPENSSL_cleanse(value_.data(), value_.size());
      value_.clear();
    }
  }

 private:
  std::string& value_;
};

class ScopedCleanseUnits {
 public:
  explicit ScopedCleanseUnits(std::vector<UniChar>& value) : value_(value) {}
  ~ScopedCleanseUnits() { CleanseNow(); }
  ScopedCleanseUnits(const ScopedCleanseUnits&) = delete;
  ScopedCleanseUnits& operator=(const ScopedCleanseUnits&) = delete;

  void CleanseNow() {
    if (!value_.empty()) {
      OPENSSL_cleanse(value_.data(), value_.size() * sizeof(UniChar));
      value_.clear();
    }
  }

 private:
  std::vector<UniChar>& value_;
};

mach_port_t MainIoPort() {
#if defined(__MAC_OS_X_VERSION_MAX_ALLOWED) && __MAC_OS_X_VERSION_MAX_ALLOWED >= 120000
  return kIOMainPortDefault;
#else
  return kIOMasterPortDefault;
#endif
}

bool HasAccessibilityPermission() {
  @autoreleasepool {
    NSDictionary* options = @{(__bridge id)kAXTrustedCheckOptionPrompt : @NO};
    return AXIsProcessTrustedWithOptions((__bridge CFDictionaryRef)options);
  }
}

std::string LookupPosixUsername(uid_t uid) {
  long buf_size = sysconf(_SC_GETPW_R_SIZE_MAX);
  if (buf_size <= 0 || buf_size > 65536) buf_size = 4096;
  std::vector<char> buffer(static_cast<size_t>(buf_size));
  struct passwd pwd {};
  struct passwd* result = nullptr;
  if (getpwuid_r(uid, &pwd, buffer.data(), buffer.size(), &result) != 0 || !result ||
      !result->pw_name) {
    return {};
  }
  return result->pw_name;
}

std::string CopyCFStringUtf8(CFStringRef value) {
  if (!value || CFGetTypeID(value) != CFStringGetTypeID()) return {};
  const CFIndex length = CFStringGetLength(value);
  if (length <= 0 || length > 256) return {};
  const CFIndex max_size =
      CFStringGetMaximumSizeForEncoding(length, kCFStringEncodingUTF8);
  if (max_size <= 0 || max_size > 1024) return {};
  std::string out(static_cast<size_t>(max_size), '\0');
  CFIndex used = 0;
  const CFIndex converted = CFStringGetBytes(
      value, CFRangeMake(0, length), kCFStringEncodingUTF8, 0, false,
      reinterpret_cast<UInt8*>(out.data()), max_size, &used);
  if (converted != length || used <= 0) return {};
  out.resize(static_cast<size_t>(used));
  return out;
}

LockedConsole ReadConsole(bool want_locked) {
  const uid_t self_uid = getuid();
  if (self_uid == 0 || geteuid() != self_uid) return {};

  ScopedCF<CFDictionaryRef> session(CGSessionCopyCurrentDictionary());
  if (!session) return {};

  const void* on_console = CFDictionaryGetValue(session.get(), kCGSessionOnConsoleKey);
  if (on_console != kCFBooleanTrue) return {};

  const void* screen_locked =
      CFDictionaryGetValue(session.get(), CFSTR("CGSSessionScreenIsLocked"));
  const bool locked = (screen_locked == kCFBooleanTrue);
  if (locked != want_locked) return {};

  const void* uid_ref = CFDictionaryGetValue(session.get(), kCGSessionUserIDKey);
  int64_t uid_value = -1;
  if (!uid_ref || CFGetTypeID(uid_ref) != CFNumberGetTypeID() ||
      !CFNumberGetValue(static_cast<CFNumberRef>(uid_ref), kCFNumberSInt64Type, &uid_value) ||
      uid_value <= 0 || uid_value > std::numeric_limits<uint32_t>::max() ||
      static_cast<uid_t>(uid_value) != self_uid) {
    return {};
  }

  std::string username;
  const void* name_ref = CFDictionaryGetValue(session.get(), kCGSessionUserNameKey);
  if (name_ref) username = CopyCFStringUtf8(static_cast<CFStringRef>(name_ref));
  if (username.empty()) username = LookupPosixUsername(self_uid);

  const uint32_t uid = static_cast<uint32_t>(uid_value);
  std::string account = FormatAccount(uid, username);
  if (account.empty()) return {};
  return {uid, std::move(username), std::move(account)};
}

bool Matches(const LockedConsole& expected, bool want_locked) {
  if (expected.uid == 0 || expected.account.empty()) return false;
  const auto actual = ReadConsole(want_locked);
  return actual.uid == expected.uid && actual.account == expected.account;
}

enum class OpenDirectoryCheck {
  verified,
  invalid_password,
  account_locked,
  unavailable,
};

void* OpenDirectoryFramework() {
  static void* handle =
      dlopen("/System/Library/Frameworks/OpenDirectory.framework/OpenDirectory",
             RTLD_LAZY | RTLD_LOCAL);
  return handle;
}

NSString* ResolveOdRecordTypeUsers(void* handle) {
  if (handle) {
    const auto* symbol =
        reinterpret_cast<CFStringRef const*>(dlsym(handle, "kODRecordTypeUsers"));
    if (symbol && *symbol) return (__bridge NSString*)(*symbol);
  }
  return @"dsRecTypeStandard:Users";
}

NSString* ResolveOdErrorDomain(void* handle) {
  if (handle) {
    const auto* symbol =
        reinterpret_cast<CFStringRef const*>(dlsym(handle, "ODFrameworkErrorDomain"));
    if (symbol && *symbol) return (__bridge NSString*)(*symbol);
  }
  return @"com.apple.OpenDirectory";
}

OpenDirectoryCheck VerifyPasswordWithOpenDirectory(const std::string& username,
                                                   const std::string& password) {
  if (username.empty() || password.empty()) return OpenDirectoryCheck::invalid_password;

  void* handle = OpenDirectoryFramework();
  if (!handle) {
    LOG_WARN("macOS unlock: OpenDirectory.framework unavailable via dlopen");
    return OpenDirectoryCheck::unavailable;
  }

  Class session_cls = objc_getClass("ODSession");
  Class node_cls = objc_getClass("ODNode");
  SEL sel_default = sel_registerName("defaultSession");
  SEL sel_node = sel_registerName("nodeWithSession:type:error:");
  SEL sel_record = sel_registerName("recordWithRecordType:name:attributes:error:");
  SEL sel_verify = sel_registerName("verifyPassword:error:");
  if (!session_cls || !node_cls || !class_getClassMethod(session_cls, sel_default) ||
      !class_getClassMethod(node_cls, sel_node)) {
    LOG_WARN("macOS unlock: OpenDirectory runtime classes or selectors unavailable");
    return OpenDirectoryCheck::unavailable;
  }

  @autoreleasepool {
    @try {
      using DefaultSessionFn = id (*)(Class, SEL);
      using NodeWithSessionFn = id (*)(Class, SEL, id, uint32_t, NSError* __autoreleasing*);
      using RecordWithTypeFn =
          id (*)(id, SEL, NSString*, NSString*, id, NSError* __autoreleasing*);
      using VerifyPasswordFn = BOOL (*)(id, SEL, NSString*, NSError* __autoreleasing*);

      auto send_default = reinterpret_cast<DefaultSessionFn>(&objc_msgSend);
      auto send_node = reinterpret_cast<NodeWithSessionFn>(&objc_msgSend);
      auto send_record = reinterpret_cast<RecordWithTypeFn>(&objc_msgSend);
      auto send_verify = reinterpret_cast<VerifyPasswordFn>(&objc_msgSend);

      id session = send_default(session_cls, sel_default);
      if (!session) return OpenDirectoryCheck::unavailable;

      NSError* __autoreleasing error = nil;
      id node = send_node(node_cls, sel_node, session, kOdNodeTypeLocalNodes, &error);
      if (!node || ![node respondsToSelector:sel_record]) {
        return OpenDirectoryCheck::unavailable;
      }

      NSString* record_type = ResolveOdRecordTypeUsers(handle);
      NSString* user_str = [[NSString alloc] initWithBytes:username.data()
                                                    length:username.size()
                                                  encoding:NSUTF8StringEncoding];
      if (!user_str) return OpenDirectoryCheck::unavailable;

      error = nil;
      id record = send_record(node, sel_record, record_type, user_str, nil, &error);
      if (!record || ![record respondsToSelector:sel_verify]) {
        return OpenDirectoryCheck::unavailable;
      }

      BOOL verified = NO;
      long error_code = 0;
      bool has_od_error = false;
      NSString* od_domain = ResolveOdErrorDomain(handle);
      @autoreleasepool {
        NSString* password_str = [[NSString alloc] initWithBytes:password.data()
                                                          length:password.size()
                                                        encoding:NSUTF8StringEncoding];
        if (!password_str) return OpenDirectoryCheck::unavailable;
        NSError* __autoreleasing verify_error = nil;
        verified = send_verify(record, sel_verify, password_str, &verify_error);
        password_str = nil;
        if (!verified && verify_error && [verify_error.domain isEqualToString:od_domain]) {
          has_od_error = true;
          error_code = static_cast<long>(verify_error.code);
        }
      }
      if (verified) return OpenDirectoryCheck::verified;
      if (!has_od_error) return OpenDirectoryCheck::unavailable;

      switch (ClassifyOpenDirectoryError(error_code)) {
        case OpenDirectoryErrorKind::invalid_password:
          LOG_INFO("macOS unlock: OpenDirectory rejected credentials (code={})", error_code);
          return OpenDirectoryCheck::invalid_password;
        case OpenDirectoryErrorKind::account_locked:
          LOG_WARN("macOS unlock: OpenDirectory reported locked/disabled account (code={})",
                   error_code);
          return OpenDirectoryCheck::account_locked;
        case OpenDirectoryErrorKind::unavailable:
          LOG_WARN("macOS unlock: OpenDirectory verification unavailable (code={})", error_code);
          return OpenDirectoryCheck::unavailable;
      }
    } @catch (NSException*) {
      LOG_WARN("macOS unlock: OpenDirectory threw an Objective-C exception");
      return OpenDirectoryCheck::unavailable;
    }
  }
  return OpenDirectoryCheck::unavailable;
}

bool IsCapsLockActive() {
  if ((CGEventSourceFlagsState(kCGEventSourceStateHIDSystemState) &
       kCGEventFlagMaskAlphaShift) != 0) {
    return true;
  }
  io_service_t service =
      IOServiceGetMatchingService(MainIoPort(), IOServiceMatching(kIOHIDSystemClass));
  if (!service) return false;
  io_connect_t connect = IO_OBJECT_NULL;
  kern_return_t kr =
      IOServiceOpen(service, mach_task_self(), kIOHIDParamConnectType, &connect);
  IOObjectRelease(service);
  if (kr != KERN_SUCCESS || connect == IO_OBJECT_NULL) return false;
  bool locked = false;
  kr = IOHIDGetModifierLockState(connect, kIOHIDCapsLockState, &locked);
  IOServiceClose(connect);
  return kr == KERN_SUCCESS && locked;
}

void ResetCapsLockIfNeeded() {
  if (!IsCapsLockActive()) return;
  io_service_t service =
      IOServiceGetMatchingService(MainIoPort(), IOServiceMatching(kIOHIDSystemClass));
  if (!service) return;
  io_connect_t connect = IO_OBJECT_NULL;
  kern_return_t kr =
      IOServiceOpen(service, mach_task_self(), kIOHIDParamConnectType, &connect);
  IOObjectRelease(service);
  if (kr != KERN_SUCCESS || connect == IO_OBJECT_NULL) return;
  kr = IOHIDSetModifierLockState(connect, kIOHIDCapsLockState, false);
  IOServiceClose(connect);
  if (kr == KERN_SUCCESS) {
    std::this_thread::sleep_for(30ms);
  }
}

bool PostKeyEvent(CGEventSourceRef source, CGKeyCode key_code, bool down, CGEventFlags flags) {
  ScopedCF<CGEventRef> event(CGEventCreateKeyboardEvent(source, key_code, down));
  if (!event) return false;
  CGEventSetFlags(event.get(), flags);
  CGEventSetIntegerValueField(event.get(), kCGEventSourceUserData, kCrossDeskInjectedEvent);
  CGEventPost(kCGHIDEventTap, event.get());
  return true;
}

bool PostUnicodeUnits(CGEventSourceRef source, const UniChar* units, UniCharCount count) {
  if (!units || count == 0) return false;
  ScopedCF<CGEventRef> down(CGEventCreateKeyboardEvent(source, 0, true));
  ScopedCF<CGEventRef> up(CGEventCreateKeyboardEvent(source, 0, false));
  if (!down || !up) return false;
  for (CGEventRef ev : {down.get(), up.get()}) {
    CGEventSetFlags(ev, 0);
    CGEventKeyboardSetUnicodeString(ev, count, units);
    CGEventSetIntegerValueField(ev, kCGEventSourceUserData, kCrossDeskInjectedEvent);
    CGEventPost(kCGHIDEventTap, ev);
    std::this_thread::sleep_for(10ms);
  }
  return true;
}

struct KeyStroke {
  bool valid = false;
  CGKeyCode key_code = 0;
  CGEventFlags flags = 0;
};

struct LayoutSnapshot {
  std::vector<uint8_t> uchr_bytes;
  uint32_t keyboard_type = 0;
};

LayoutSnapshot CaptureAsciiLayoutSnapshot() {
  LayoutSnapshot snapshot;
  snapshot.keyboard_type = LMGetKbdType();
  ScopedCF<TISInputSourceRef> source(TISCopyCurrentASCIICapableKeyboardLayoutInputSource());
  if (!source) return snapshot;
  auto data = static_cast<CFDataRef>(
      TISGetInputSourceProperty(source.get(), kTISPropertyUnicodeKeyLayoutData));
  if (!data) return snapshot;
  const CFIndex length = CFDataGetLength(data);
  const UInt8* ptr = CFDataGetBytePtr(data);
  if (ptr && length > 0 && length <= 2 * 1024 * 1024) {
    snapshot.uchr_bytes.assign(ptr, ptr + length);
  }
  return snapshot;
}

LayoutSnapshot FetchAsciiLayoutSnapshot() {
  @autoreleasepool {
    if ([NSThread isMainThread]) return CaptureAsciiLayoutSnapshot();

    struct Shared {
      std::mutex mutex;
      std::condition_variable cv;
      bool done = false;
      LayoutSnapshot snapshot;
    };
    auto shared = std::make_shared<Shared>();
    dispatch_async(dispatch_get_main_queue(), ^{
      LayoutSnapshot result = CaptureAsciiLayoutSnapshot();
      {
        std::lock_guard lock(shared->mutex);
        shared->snapshot = std::move(result);
        shared->done = true;
      }
      shared->cv.notify_one();
    });

    std::unique_lock lock(shared->mutex);
    if (shared->cv.wait_for(lock, kLayoutFetchTimeout, [&] { return shared->done; })) {
      return std::move(shared->snapshot);
    }
  }
  return {};
}

std::array<KeyStroke, 128> BuildAsciiKeyMap() {
  std::array<KeyStroke, 128> table{};
  const LayoutSnapshot snapshot = FetchAsciiLayoutSnapshot();
  if (!snapshot.uchr_bytes.empty()) {
    const auto* layout =
        reinterpret_cast<const UCKeyboardLayout*>(snapshot.uchr_bytes.data());
    constexpr std::array<CGKeyCode, 51> kCandidateKeys = {
        kVK_ANSI_A,        kVK_ANSI_S,          kVK_ANSI_D,          kVK_ANSI_F,
        kVK_ANSI_H,        kVK_ANSI_G,          kVK_ANSI_Z,          kVK_ANSI_X,
        kVK_ANSI_C,        kVK_ANSI_V,          kVK_ISO_Section,     kVK_ANSI_B,
        kVK_ANSI_Q,        kVK_ANSI_W,          kVK_ANSI_E,          kVK_ANSI_R,
        kVK_ANSI_Y,        kVK_ANSI_T,          kVK_ANSI_1,          kVK_ANSI_2,
        kVK_ANSI_3,        kVK_ANSI_4,          kVK_ANSI_6,          kVK_ANSI_5,
        kVK_ANSI_Equal,    kVK_ANSI_9,          kVK_ANSI_7,          kVK_ANSI_Minus,
        kVK_ANSI_8,        kVK_ANSI_0,          kVK_ANSI_RightBracket, kVK_ANSI_O,
        kVK_ANSI_U,        kVK_ANSI_LeftBracket, kVK_ANSI_I,         kVK_ANSI_P,
        kVK_ANSI_L,        kVK_ANSI_J,          kVK_ANSI_Quote,      kVK_ANSI_K,
        kVK_ANSI_Semicolon, kVK_ANSI_Backslash, kVK_ANSI_Comma,      kVK_ANSI_Slash,
        kVK_ANSI_N,        kVK_ANSI_M,          kVK_ANSI_Period,     kVK_Space,
        kVK_ANSI_Grave,    kVK_JIS_Yen,         kVK_JIS_Underscore,
    };
    struct ModCombo {
      UInt32 carbon_mod;
      CGEventFlags cg_flags;
    };
    constexpr std::array<ModCombo, 4> kModifierCombos = {{
        {0u, 0u},
        {static_cast<UInt32>(shiftKey >> 8), kCGEventFlagMaskShift},
        {static_cast<UInt32>(optionKey >> 8), kCGEventFlagMaskAlternate},
        {static_cast<UInt32>((shiftKey | optionKey) >> 8),
         kCGEventFlagMaskShift | kCGEventFlagMaskAlternate},
    }};

    for (const auto& mod : kModifierCombos) {
      for (const CGKeyCode key : kCandidateKeys) {
        UInt32 dead_key_state = 0;
        UniChar chars[4]{};
        UniCharCount count = 0;
        // Pass optionBits = 0 so dead keys leave dead_key_state != 0 and are skipped.
        const OSStatus status =
            UCKeyTranslate(layout, key, kUCKeyActionDown, mod.carbon_mod,
                           snapshot.keyboard_type, 0, &dead_key_state, 4, &count, chars);
        if (status == noErr && dead_key_state == 0 && count == 1 && chars[0] >= 0x20 &&
            chars[0] <= 0x7E) {
          auto& slot = table[chars[0]];
          if (!slot.valid) {
            slot = {true, key, mod.cg_flags};
          }
        }
      }
    }
    return table;
  }

  // Fallback US-ANSI physical key map if TIS layout data was temporarily unavailable.
  auto bind = [&](char plain, char shifted, CGKeyCode key) {
    table[static_cast<unsigned char>(plain)] = {true, key, 0};
    table[static_cast<unsigned char>(shifted)] = {true, key, kCGEventFlagMaskShift};
  };
  bind('a', 'A', kVK_ANSI_A);
  bind('b', 'B', kVK_ANSI_B);
  bind('c', 'C', kVK_ANSI_C);
  bind('d', 'D', kVK_ANSI_D);
  bind('e', 'E', kVK_ANSI_E);
  bind('f', 'F', kVK_ANSI_F);
  bind('g', 'G', kVK_ANSI_G);
  bind('h', 'H', kVK_ANSI_H);
  bind('i', 'I', kVK_ANSI_I);
  bind('j', 'J', kVK_ANSI_J);
  bind('k', 'K', kVK_ANSI_K);
  bind('l', 'L', kVK_ANSI_L);
  bind('m', 'M', kVK_ANSI_M);
  bind('n', 'N', kVK_ANSI_N);
  bind('o', 'O', kVK_ANSI_O);
  bind('p', 'P', kVK_ANSI_P);
  bind('q', 'Q', kVK_ANSI_Q);
  bind('r', 'R', kVK_ANSI_R);
  bind('s', 'S', kVK_ANSI_S);
  bind('t', 'T', kVK_ANSI_T);
  bind('u', 'U', kVK_ANSI_U);
  bind('v', 'V', kVK_ANSI_V);
  bind('w', 'W', kVK_ANSI_W);
  bind('x', 'X', kVK_ANSI_X);
  bind('y', 'Y', kVK_ANSI_Y);
  bind('z', 'Z', kVK_ANSI_Z);
  bind('1', '!', kVK_ANSI_1);
  bind('2', '@', kVK_ANSI_2);
  bind('3', '#', kVK_ANSI_3);
  bind('4', '$', kVK_ANSI_4);
  bind('5', '%', kVK_ANSI_5);
  bind('6', '^', kVK_ANSI_6);
  bind('7', '&', kVK_ANSI_7);
  bind('8', '*', kVK_ANSI_8);
  bind('9', '(', kVK_ANSI_9);
  bind('0', ')', kVK_ANSI_0);
  bind('-', '_', kVK_ANSI_Minus);
  bind('=', '+', kVK_ANSI_Equal);
  bind('[', '{', kVK_ANSI_LeftBracket);
  bind(']', '}', kVK_ANSI_RightBracket);
  bind('\\', '|', kVK_ANSI_Backslash);
  bind(';', ':', kVK_ANSI_Semicolon);
  bind('\'', '"', kVK_ANSI_Quote);
  bind(',', '<', kVK_ANSI_Comma);
  bind('.', '>', kVK_ANSI_Period);
  bind('/', '?', kVK_ANSI_Slash);
  bind('`', '~', kVK_ANSI_Grave);
  table[static_cast<unsigned char>(' ')] = {true, kVK_Space, 0};
  return table;
}

bool SendPhysicalStroke(CGEventSourceRef source, const KeyStroke& stroke) {
  const bool need_shift = (stroke.flags & kCGEventFlagMaskShift) != 0;
  const bool need_option = (stroke.flags & kCGEventFlagMaskAlternate) != 0;
  bool ok = true;
  if (need_shift) {
    ok = PostKeyEvent(source, kVK_Shift, true, kCGEventFlagMaskShift);
    std::this_thread::sleep_for(5ms);
  }
  if (ok && need_option) {
    ok = PostKeyEvent(source, kVK_Option, true, stroke.flags);
    std::this_thread::sleep_for(5ms);
  }
  if (ok) {
    ok = PostKeyEvent(source, stroke.key_code, true, stroke.flags);
    std::this_thread::sleep_for(12ms);
    if (ok) ok = PostKeyEvent(source, stroke.key_code, false, stroke.flags);
    std::this_thread::sleep_for(5ms);
  }
  if (need_option) {
    PostKeyEvent(source, kVK_Option, false, need_shift ? kCGEventFlagMaskShift : 0);
  }
  if (need_shift) {
    PostKeyEvent(source, kVK_Shift, false, 0);
  }
  std::this_thread::sleep_for(15ms);
  return ok;
}

bool SleepCheckingAbort(Clock::duration duration, const std::weak_ptr<HostRequest>& request) {
  const auto deadline = Clock::now() + duration;
  while (Clock::now() < deadline) {
    if (request.expired()) return false;
    const auto remaining = deadline - Clock::now();
    std::this_thread::sleep_for(std::min<Clock::duration>(remaining, 50ms));
  }
  return !request.expired();
}

bool WakeDisplayAndFocusLockScreen(CGEventSourceRef source, const LockedConsole& console,
                                   const std::weak_ptr<HostRequest>& request,
                                   ScopedPowerAssertion& assertion) {
  const IOReturn kr = IOPMAssertionDeclareUserActivity(
      CFSTR("CrossDeck remote screen unlock"), kIOPMUserActiveRemote, assertion.MutableId());
  if (kr != kIOReturnSuccess) {
    LOG_WARN("macOS unlock: IOPMAssertionDeclareUserActivity failed: {}", kr);
  }

  const auto wake_deadline = Clock::now() + kDisplayWakeTimeout;
  while (CGDisplayIsAsleep(CGMainDisplayID()) && Clock::now() < wake_deadline) {
    if (request.expired() || !Matches(console, true)) return false;
    std::this_thread::sleep_for(50ms);
  }

  // Tap a harmless modifier key to reveal/focus the lock-screen password box.
  PostKeyEvent(source, kVK_Shift, true, kCGEventFlagMaskShift);
  std::this_thread::sleep_for(10ms);
  PostKeyEvent(source, kVK_Shift, false, 0);

  if (!SleepCheckingAbort(kFocusSettleDelay, request)) return false;
  if (!Matches(console, true)) return false;

  // Clear any stray characters already sitting in the password field.
  PostKeyEvent(source, kVK_Command, true, kCGEventFlagMaskCommand);
  std::this_thread::sleep_for(5ms);
  PostKeyEvent(source, kVK_ANSI_A, true, kCGEventFlagMaskCommand);
  std::this_thread::sleep_for(10ms);
  PostKeyEvent(source, kVK_ANSI_A, false, kCGEventFlagMaskCommand);
  PostKeyEvent(source, kVK_Command, false, 0);
  std::this_thread::sleep_for(20ms);
  PostKeyEvent(source, kVK_Delete, true, 0);
  std::this_thread::sleep_for(10ms);
  PostKeyEvent(source, kVK_Delete, false, 0);
  std::this_thread::sleep_for(40ms);
  return !request.expired() && Matches(console, true);
}

bool WaitForScreenUnlock(const LockedConsole& console,
                         const std::weak_ptr<HostRequest>& request) {
  struct WaitState {
    std::mutex mutex;
    std::condition_variable cv;
    bool notified = false;
  };
  auto state = std::make_shared<WaitState>();

  @autoreleasepool {
    NSOperationQueue* queue = [[NSOperationQueue alloc] init];
    queue.maxConcurrentOperationCount = 1;
    id observer = [[NSDistributedNotificationCenter defaultCenter]
        addObserverForName:@"com.apple.screenIsUnlocked"
                    object:nil
                     queue:queue
                usingBlock:^(NSNotification*) {
                  {
                    std::lock_guard lock(state->mutex);
                    state->notified = true;
                  }
                  state->cv.notify_one();
                }];

    struct ScopedObserver {
      id token = nil;
      explicit ScopedObserver(id t) : token(t) {}
      ~ScopedObserver() {
        if (token) {
          [[NSDistributedNotificationCenter defaultCenter] removeObserver:token];
        }
      }
    } guard(observer);

    const auto deadline = Clock::now() + kUnlockConfirmTimeout;
    while (!request.expired() && Clock::now() < deadline) {
      if (Matches(console, false)) return true;
      std::unique_lock lock(state->mutex);
      state->cv.wait_for(lock, 100ms, [&] { return state->notified; });
      state->notified = false;
    }
    return Matches(console, false);
  }
}

bool EncodeUtf16Units(const std::string& utf8, std::vector<UniChar>& units) {
  units.clear();
  if (utf8.empty()) return false;
  ScopedCF<CFStringRef> str(CFStringCreateWithBytes(
      kCFAllocatorDefault, reinterpret_cast<const UInt8*>(utf8.data()),
      static_cast<CFIndex>(utf8.size()), kCFStringEncodingUTF8, false));
  if (!str) return false;
  const CFIndex length = CFStringGetLength(str.get());
  if (length <= 0 || length > 2048) return false;
  units.resize(static_cast<size_t>(length));
  CFStringGetCharacters(str.get(), CFRangeMake(0, length), units.data());
  return true;
}

Outcome Authenticate(const LockedConsole& console, credential_store::Secret& password,
                     const std::weak_ptr<HostRequest>& request) {
  ScopedCleanseString cleanse_password(password.text);
  if (password.text.empty()) return Outcome::rejected;

  static std::mutex conversation;
  std::unique_lock lock(conversation, std::try_to_lock);
  if (!lock || request.expired() || !Matches(console, true)) return Outcome::expired;

  if (Backoff().IsCoolingDown(Clock::now())) {
    LOG_WARN("macOS unlock: skipping attempt while cooldown backoff is active");
    return Outcome::expired;
  }

  if (!HasAccessibilityPermission()) {
    LOG_WARN("macOS unlock: Accessibility permission is not granted; degrading to expired");
    return Outcome::expired;
  }

  // Pre-verify password with OpenDirectory so wrong passwords are rejected
  // cleanly without blindly typing into the lock screen.
  const auto od_result = VerifyPasswordWithOpenDirectory(console.username, password.text);
  if (od_result == OpenDirectoryCheck::invalid_password) {
    cleanse_password.CleanseNow();
    Backoff().RecordFailure(Clock::now());
    return Outcome::rejected;
  }
  if (od_result == OpenDirectoryCheck::account_locked) {
    cleanse_password.CleanseNow();
    Backoff().TriggerCooldown(Clock::now());
    return Outcome::expired;
  }

  std::vector<UniChar> units;
  ScopedCleanseUnits cleanse_units(units);
  if (!EncodeUtf16Units(password.text, units)) {
    cleanse_password.CleanseNow();
    return Outcome::expired;
  }
  // Plaintext UTF-8 buffer is no longer needed once UTF-16 units are prepared.
  cleanse_password.CleanseNow();

  ScopedCF<CGEventSourceRef> source(CGEventSourceCreate(kCGEventSourceStateHIDSystemState));
  if (!source) {
    LOG_WARN("macOS unlock: CGEventSourceCreate failed");
    return Outcome::expired;
  }

  ScopedPowerAssertion wake_assertion;
  if (!WakeDisplayAndFocusLockScreen(source.get(), console, request, wake_assertion)) {
    return Outcome::expired;
  }

  ResetCapsLockIfNeeded();
  const auto key_map = BuildAsciiKeyMap();

  for (size_t i = 0; i < units.size();) {
    if (request.expired() || !Matches(console, true)) return Outcome::expired;
    const UniChar ch = units[i];
    const size_t count = (CFStringIsSurrogateHighCharacter(ch) && i + 1 < units.size()) ? 2 : 1;
    bool sent = false;
    if (count == 1 && ch >= 0x20 && ch <= 0x7E && key_map[ch].valid) {
      sent = SendPhysicalStroke(source.get(), key_map[ch]);
    } else {
      sent = PostUnicodeUnits(source.get(), units.data() + i, static_cast<UniCharCount>(count));
    }
    if (!sent) return Outcome::expired;
    i += count;
  }

  // Scrub UTF-16 password units immediately before submitting Return.
  cleanse_units.CleanseNow();

  if (request.expired() || !Matches(console, true)) return Outcome::expired;
  std::this_thread::sleep_for(30ms);
  if (!PostKeyEvent(source.get(), kVK_Return, true, 0)) return Outcome::expired;
  std::this_thread::sleep_for(15ms);
  PostKeyEvent(source.get(), kVK_Return, false, 0);

  if (WaitForScreenUnlock(console, request)) {
    Backoff().RecordSuccess();
    return Outcome::accepted;
  }

  if (od_result == OpenDirectoryCheck::unavailable) {
    Backoff().RecordFailure(Clock::now());
  }
  LOG_WARN("macOS unlock: screen remained locked after keystroke injection");
  return Outcome::expired;
}

}  // namespace

LockedConsole CurrentLock() {
  if (Backoff().IsCoolingDown(Clock::now())) return {};
  if (!HasAccessibilityPermission()) return {};
  return ReadConsole(true);
}

bool StillLocked(const LockedConsole& console) { return Matches(console, true); }

std::shared_ptr<HostRequest> Request(const LockedConsole& console, std::string_view password) {
  auto request = std::make_shared<HostRequest>();
  if (password.empty()) {
    request->outcome.store(Outcome::rejected, std::memory_order_release);
    return request;
  }
  auto secret = std::make_shared<credential_store::Secret>();
  secret->text.assign(password);
  std::thread([console, secret, weak = std::weak_ptr(request)] {
    const auto outcome = Authenticate(console, *secret, weak);
    if (auto active = weak.lock()) active->outcome.store(outcome, std::memory_order_release);
  }).detach();
  return request;
}

Outcome Poll(const std::shared_ptr<HostRequest>& request) {
  return request ? request->outcome.load(std::memory_order_acquire) : Outcome::expired;
}

}  // namespace crossdesk::macos_unlock
