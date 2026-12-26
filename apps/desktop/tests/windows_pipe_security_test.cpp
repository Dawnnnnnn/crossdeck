#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <string_view>

#include "platform/windows/service/pipe_security.h"
#include "platform/windows/unlock/windows_unlock.h"
#include "platform/windows/virtual_display/adaptive_display_matcher.h"

#define CROSSDESK_PIN_UNLOCK_POLICY_ONLY
#include "platform/windows/service/session_helper_main.cpp"
#undef CROSSDESK_PIN_UNLOCK_POLICY_ONLY

namespace {

std::filesystem::path FindRepoRoot() {
  std::filesystem::path current = std::filesystem::current_path();
  while (!current.empty()) {
    if (std::filesystem::exists(current / "xmake.lua") &&
        std::filesystem::exists(
            current /
            "apps/desktop/src/platform/windows/service/service_host.cpp")) {
      return current;
    }
    const auto parent = current.parent_path();
    if (parent == current) break;
    current = parent;
  }
  return {};
}

std::string ReadFile(const std::filesystem::path& path) {
  std::ifstream file(path, std::ios::binary);
  if (!file) {
    return {};
  }
  std::ostringstream stream;
  stream << file.rdbuf();
  std::string contents = stream.str();
  contents.erase(std::remove(contents.begin(), contents.end(), '\r'),
                 contents.end());
  return contents;
}

bool ExpectTrue(const char* name, bool value) {
  if (value) {
    return true;
  }
  std::cerr << "FAIL: " << name << "\n";
  return false;
}

bool ExpectContains(const char* file, const std::string& content,
                    const std::string& expected) {
  if (content.find(expected) != std::string::npos) {
    return true;
  }
  std::cerr << "FAIL: " << file << " missing expected text: " << expected
            << "\n";
  return false;
}

bool ExpectNotContains(const char* file, const std::string& content,
                       const std::string& unexpected) {
  if (content.find(unexpected) == std::string::npos) {
    return true;
  }
  std::cerr << "FAIL: " << file << " contains unexpected text: " << unexpected
            << "\n";
  return false;
}

// Verify every CreateNamedPipeW call site in a file specifies
// PIPE_REJECT_REMOTE_CLIENTS within its call expression.
bool ExpectEveryCreateNamedPipeRejectsRemoteClients(const char* file,
                                                    const std::string& content) {
  size_t pos = 0;
  size_t count = 0;
  while ((pos = content.find("CreateNamedPipeW(", pos)) != std::string::npos) {
    ++count;
    const size_t end = content.find(");", pos);
    if (end == std::string::npos) {
      std::cerr << "FAIL: " << file
                << " unterminated CreateNamedPipeW call\n";
      return false;
    }
    const std::string call = content.substr(pos, end - pos);
    if (call.find("PIPE_REJECT_REMOTE_CLIENTS") == std::string::npos) {
      std::cerr << "FAIL: " << file
                << " has CreateNamedPipeW without PIPE_REJECT_REMOTE_CLIENTS\n";
      return false;
    }
    pos = end + 2;
  }
  if (count == 0) {
    std::cerr << "FAIL: " << file << " expected at least one CreateNamedPipeW\n";
    return false;
  }
  return true;
}

std::string MakeNestedArrays(size_t depth) {
  return std::string(depth, '[') + std::string(depth, ']');
}

std::string MakeNestedObjects(size_t depth) {
  std::string out;
  for (size_t i = 0; i < depth; ++i) {
    out += "{\"a\":";
  }
  out += "1";
  out.append(depth, '}');
  return out;
}

bool TestAdaptiveDisplayMatcherPrivacyMode() {
  using namespace crossdesk;
  bool ok = true;

  // Scenario 1: Privacy display active with isolated DISPLAY25 (1920x1080)
  // supporting 2560x1440 & 3840x2160.
  {
    bool privacy_active = true;
    int live_w = 1920;
    int live_h = 1080;
    bool display25_present = true;
    int apply_calls = 0;
    int provision_calls = 0;
    int restore_calls = 0;

    AdaptiveDisplayBackend backend;
    backend.is_user_desktop_active = [] { return true; };
    backend.is_privacy_display_active = [&] { return privacy_active; };
    backend.resolve_physical_target = [&](int, const std::string&,
                                          AdaptivePhysicalTarget* out) {
      if (!display25_present) return false;
      out->device_name = "\\\\.\\DISPLAY25";
      out->display_key = "\\\\.\\DISPLAY25|USBMMIDD_PRIVACY";
      out->current_width = live_w;
      out->current_height = live_h;
      out->supported_modes = {{1920, 1080}, {2560, 1440}, {3840, 2160}};
      out->is_privacy_isolated = privacy_active;
      const int orig_w = live_w;
      const int orig_h = live_h;
      out->capture_restore_fn = [&, orig_w, orig_h]() {
        ++restore_calls;
        if (!display25_present) return false;
        live_w = orig_w;
        live_h = orig_h;
        return true;
      };
      return true;
    };
    backend.apply_physical_mode = [&](const std::string&, const std::string&,
                                      int w, int h, std::string*) {
      ++apply_calls;
      live_w = w;
      live_h = h;
      return true;
    };
    backend.query_virtual_driver_status = [] {
      return AdaptiveVirtualDriverStatus{true, true, true, 1};
    };
    backend.provision_virtual_display =
        [&](int, int, bool, AdaptiveVirtualProvisionOutput*, std::string*) {
          ++provision_calls;
          return true;
        };
    backend.release_virtual_display = [](const std::shared_ptr<void>&, bool*,
                                         std::string*) { return true; };

    AdaptiveDisplayMatcher matcher(backend);

    // 1a. Already at target resolution under privacy -> kAlreadyMatched.
    AdaptiveMatchRequest req{};
    req.target_width = 1920;
    req.target_height = 1080;
    auto res = matcher.Match(req);
    ok &= ExpectTrue("privacy Step 1 already matched",
                     res.status == AdaptiveMatchStatus::kAlreadyMatched &&
                         res.Succeeded() && res.applied_width == 1920 &&
                         res.applied_height == 1080 && apply_calls == 0 &&
                         provision_calls == 0);

    // 1b. Supported resolution (2560x1440) under privacy -> Step 1 switch,
    // no usbmmidd plug/unplug touched.
    req.target_width = 2560;
    req.target_height = 1440;
    res = matcher.Match(req);
    ok &= ExpectTrue("privacy Step 1 switches DISPLAY25 to 2560x1440",
                     res.status == AdaptiveMatchStatus::kMatchedPhysical &&
                         res.Succeeded() &&
                         res.active_mode == AdaptiveMatchMode::kPhysicalSwitched &&
                         res.applied_width == 2560 &&
                         res.applied_height == 1440 && live_w == 2560 &&
                         live_h == 1440 && apply_calls == 1 &&
                         provision_calls == 0);

    // 1c. Repeating 2560x1440 under privacy -> kAlreadyMatched.
    res = matcher.Match(req);
    ok &= ExpectTrue("privacy Step 1 repeat returns kAlreadyMatched",
                     res.status == AdaptiveMatchStatus::kAlreadyMatched &&
                         res.applied_width == 2560 &&
                         res.applied_height == 1440 && apply_calls == 1);

    // 1d. Unsupported resolution (1728x1117) requiring Step 2 -> STILL blocked
    // by privacy without touching usbmmidd provisioner.
    req.target_width = 1728;
    req.target_height = 1117;
    req.allow_virtual_display = true;
    res = matcher.Match(req);
    ok &= ExpectTrue("privacy Step 2 still blocked with kBlockedByPrivacy",
                     res.status == AdaptiveMatchStatus::kBlockedByPrivacy &&
                         !res.Succeeded() &&
                         res.reason == "privacy_display_active" &&
                         provision_calls == 0);

    // 1e. Unsupported resolution with allow_virtual_display=false ->
    // kPhysicalUnsupported.
    req.allow_virtual_display = false;
    res = matcher.Match(req);
    ok &= ExpectTrue("privacy Step 1 unsupported without virtual fallback",
                     res.status == AdaptiveMatchStatus::kPhysicalUnsupported &&
                         res.reason == "physical_mode_unsupported");

    // 1f. Restore while privacy is still active restores DISPLAY25 cleanly.
    auto restored = matcher.Restore();
    ok &= ExpectTrue("restore while privacy active restores DISPLAY25",
                     restored.restored && !restored.deferred &&
                         live_w == 1920 && live_h == 1080 &&
                         matcher.Mode() == AdaptiveMatchMode::kInactive);

    // 1g. Switch to 2560x1440 during privacy, then privacy ends & DISPLAY25 is
    // unplugged -> Restore() succeeds safely with no error!
    req.target_width = 2560;
    req.target_height = 1440;
    req.allow_virtual_display = true;
    res = matcher.Match(req);
    ok &= ExpectTrue("re-switch DISPLAY25 under privacy",
                     res.status == AdaptiveMatchStatus::kMatchedPhysical);

    privacy_active = false;
    display25_present = false;
    restored = matcher.Restore();
    ok &= ExpectTrue("Restore() after privacy ends & DISPLAY25 unplugged succeeds",
                     restored.restored && !restored.deferred &&
                         restored.reason.empty() &&
                         matcher.Mode() == AdaptiveMatchMode::kInactive &&
                         !matcher.HasPendingRestore());

    // 1h. If privacy is STILL active and capture_restore_fn fails, do NOT mask
    // genuine restore failure.
    privacy_active = true;
    display25_present = true;
    live_w = 1920;
    live_h = 1080;
    res = matcher.Match(req);
    ok &= ExpectTrue("switch DISPLAY25 before active-privacy restore failure test",
                     res.status == AdaptiveMatchStatus::kMatchedPhysical);
    display25_present = false;  // simulate restore error while privacy still on
    restored = matcher.Restore();
    ok &= ExpectTrue("restore failure while privacy still active is reported",
                     !restored.restored &&
                         restored.reason == "physical_restore_failed");
    // Once privacy ends, subsequent Restore() clears safely.
    privacy_active = false;
    restored = matcher.Restore();
    ok &= ExpectTrue("subsequent Restore() after privacy ends clears state",
                     restored.restored &&
                         matcher.Mode() == AdaptiveMatchMode::kInactive);
  }

  // Scenario 2: Privacy transitioning (resolve_physical_target returns false)
  // -> returns kBlockedByPrivacy regardless of allow_virtual_display.
  {
    AdaptiveDisplayBackend backend;
    backend.is_user_desktop_active = [] { return true; };
    backend.is_privacy_display_active = [] { return true; };
    backend.resolve_physical_target = [](int, const std::string&,
                                         AdaptivePhysicalTarget*) {
      return false;
    };
    AdaptiveDisplayMatcher matcher(backend);
    AdaptiveMatchRequest req{};
    req.target_width = 2560;
    req.target_height = 1440;
    req.allow_virtual_display = false;
    auto res = matcher.Match(req);
    ok &= ExpectTrue("privacy transition without target returns kBlockedByPrivacy",
                     res.status == AdaptiveMatchStatus::kBlockedByPrivacy &&
                         res.reason == "privacy_display_active");
  }

  // Scenario 3: Privacy ends & controller immediately matches physical DISPLAY1.
  {
    bool privacy_active = true;
    std::string active_dev = "\\\\.\\DISPLAY25";
    std::string active_key = "PRIVACY_KEY";
    int cur_w = 1920;
    int cur_h = 1080;
    AdaptiveDisplayBackend backend;
    backend.is_user_desktop_active = [] { return true; };
    backend.is_privacy_display_active = [&] { return privacy_active; };
    backend.resolve_physical_target = [&](int, const std::string&,
                                          AdaptivePhysicalTarget* out) {
      out->device_name = active_dev;
      out->display_key = active_key;
      out->current_width = cur_w;
      out->current_height = cur_h;
      out->supported_modes = {{1920, 1080}, {2560, 1440}, {3840, 2160}};
      out->is_privacy_isolated = privacy_active;
      const std::string saved_key = active_key;
      out->capture_restore_fn = [&, saved_key]() {
        return active_key == saved_key;
      };
      return true;
    };
    backend.apply_physical_mode = [&](const std::string&, const std::string&,
                                      int w, int h, std::string*) {
      cur_w = w;
      cur_h = h;
      return true;
    };
    AdaptiveDisplayMatcher matcher(backend);
    AdaptiveMatchRequest req{};
    req.target_width = 2560;
    req.target_height = 1440;
    auto r1 = matcher.Match(req);
    ok &= ExpectTrue("match DISPLAY25 under privacy",
                     r1.status == AdaptiveMatchStatus::kMatchedPhysical);

    // Privacy ends, physical DISPLAY1 returns at 1920x1080.
    privacy_active = false;
    active_dev = "\\\\.\\DISPLAY1";
    active_key = "PHYSICAL_KEY";
    cur_w = 1920;
    cur_h = 1080;
    req.target_width = 3840;
    req.target_height = 2160;
    auto r2 = matcher.Match(req);
    ok &= ExpectTrue("after privacy ends, matching DISPLAY1 replaces stale privacy baseline",
                     r2.status == AdaptiveMatchStatus::kMatchedPhysical &&
                         r2.applied_width == 3840 && r2.applied_height == 2160);
  }

  // Scenario 4: Privacy DISPLAY25 switched to 2560x1440 -> transitioning defers
  // cleanly without racing unplug -> privacy ends (even while locked) ->
  // Restore() clears immediately without leaking zombie mode=1.
  {
    bool user_desktop_active = true;
    bool privacy_active = true;
    bool privacy_transitioning = false;
    int live_w = 1920;
    int live_h = 1080;
    int restore_calls = 0;

    AdaptiveDisplayBackend backend;
    backend.is_user_desktop_active = [&] { return user_desktop_active; };
    backend.is_privacy_display_active = [&] { return privacy_active; };
    backend.is_privacy_display_transitioning = [&] {
      return privacy_transitioning;
    };
    backend.resolve_physical_target = [&](int, const std::string&,
                                          AdaptivePhysicalTarget* out) {
      out->device_name = "\\\\.\\DISPLAY25";
      out->display_key = "\\\\.\\DISPLAY25|USBMMIDD_PRIVACY";
      out->current_width = live_w;
      out->current_height = live_h;
      out->supported_modes = {{1920, 1080}, {2560, 1440}};
      out->is_privacy_isolated = true;
      out->capture_restore_fn = [&]() {
        ++restore_calls;
        return false;
      };
      return true;
    };
    backend.apply_physical_mode = [&](const std::string&, const std::string&,
                                      int w, int h, std::string*) {
      live_w = w;
      live_h = h;
      return true;
    };

    AdaptiveDisplayMatcher matcher(backend);
    AdaptiveMatchRequest req{};
    req.target_width = 2560;
    req.target_height = 1440;
    auto res = matcher.Match(req);
    ok &= ExpectTrue("scenario 4: privacy DISPLAY25 switched to 2560x1440",
                     res.status == AdaptiveMatchStatus::kMatchedPhysical &&
                         matcher.Mode() == AdaptiveMatchMode::kPhysicalSwitched);

    // Privacy begins tearing down (transitioning) while desktop is still active:
    // must defer instead of racing capture_restore_fn against unplug.
    privacy_transitioning = true;
    auto during_transition = matcher.Restore();
    ok &= ExpectTrue("scenario 4: Restore() during privacy transitioning defers cleanly",
                     !during_transition.restored && during_transition.deferred &&
                         during_transition.reason == "privacy_display_transitioning" &&
                         matcher.Mode() == AdaptiveMatchMode::kPhysicalSwitched &&
                         matcher.HasPendingRestore() && restore_calls == 0);

    // Controller disconnects, host locks screen, privacy finishes tearing down & unplugs DISPLAY25.
    user_desktop_active = false;
    privacy_transitioning = false;
    privacy_active = false;
    auto restored = matcher.Restore();
    ok &= ExpectTrue("scenario 4: Restore() on lock screen after privacy end clears zombie mode=1",
                     restored.restored && !restored.deferred &&
                         restored.reason.empty() &&
                         matcher.Mode() == AdaptiveMatchMode::kInactive &&
                         !matcher.HasPendingRestore() && restore_calls == 0);
  }

  // Scenario 5: Privacy transitioning reports precise transient reason
  // ("privacy_display_transitioning") and succeeds once settled into isolated.
  {
    bool privacy_active = true;
    bool privacy_transitioning = true;
    int live_w = 1920;
    int live_h = 1080;

    AdaptiveDisplayBackend backend;
    backend.is_user_desktop_active = [] { return true; };
    backend.is_privacy_display_active = [&] { return privacy_active; };
    backend.is_privacy_display_transitioning = [&] {
      return privacy_transitioning;
    };
    backend.resolve_physical_target = [&](int, const std::string&,
                                          AdaptivePhysicalTarget* out) {
      if (privacy_transitioning) return false;
      out->device_name = "\\\\.\\DISPLAY25";
      out->display_key = "\\\\.\\DISPLAY25|USBMMIDD_PRIVACY";
      out->current_width = live_w;
      out->current_height = live_h;
      out->supported_modes = {{1920, 1080}, {2560, 1440}};
      out->is_privacy_isolated = true;
      out->capture_restore_fn = [&]() {
        live_w = 1920;
        live_h = 1080;
        return true;
      };
      return true;
    };
    backend.apply_physical_mode = [&](const std::string&, const std::string&,
                                      int w, int h, std::string*) {
      live_w = w;
      live_h = h;
      return true;
    };

    AdaptiveDisplayMatcher matcher(backend);
    AdaptiveMatchRequest req{};
    req.target_width = 2560;
    req.target_height = 1440;
    req.allow_virtual_display = true;
    auto res = matcher.Match(req);
    ok &= ExpectTrue("scenario 5: transitioning reports privacy_display_transitioning",
                     res.status == AdaptiveMatchStatus::kBlockedByPrivacy &&
                         res.reason == "privacy_display_transitioning");

    req.allow_virtual_display = false;
    res = matcher.Match(req);
    ok &= ExpectTrue("scenario 5: transitioning without virtual fallback still reports privacy_display_transitioning",
                     res.status == AdaptiveMatchStatus::kBlockedByPrivacy &&
                         res.reason == "privacy_display_transitioning");

    // Privacy settles into isolated -> Step 1 switches immediately.
    privacy_transitioning = false;
    req.allow_virtual_display = true;
    res = matcher.Match(req);
    ok &= ExpectTrue("scenario 5: settled isolated privacy succeeds Step 1 immediately",
                     res.status == AdaptiveMatchStatus::kMatchedPhysical &&
                         res.applied_width == 2560 &&
                         res.applied_height == 1440 && live_w == 2560 &&
                         live_h == 1440);
  }

  // Scenario 6: Regular physical display mode switch -> lock screen defers
  // Restore() -> unlock restores original resolution cleanly.
  {
    bool user_desktop_active = true;
    int live_w = 1920;
    int live_h = 1080;
    int restore_calls = 0;

    AdaptiveDisplayBackend backend;
    backend.is_user_desktop_active = [&] { return user_desktop_active; };
    backend.is_privacy_display_active = [] { return false; };
    backend.is_privacy_display_transitioning = [] { return false; };
    backend.resolve_physical_target = [&](int, const std::string&,
                                          AdaptivePhysicalTarget* out) {
      out->device_name = "\\\\.\\DISPLAY1";
      out->display_key = "\\\\.\\DISPLAY1|PHYSICAL";
      out->current_width = live_w;
      out->current_height = live_h;
      out->supported_modes = {{1920, 1080}, {2560, 1440}};
      out->is_privacy_isolated = false;
      const int orig_w = live_w;
      const int orig_h = live_h;
      out->capture_restore_fn = [&, orig_w, orig_h]() {
        ++restore_calls;
        live_w = orig_w;
        live_h = orig_h;
        return true;
      };
      return true;
    };
    backend.apply_physical_mode = [&](const std::string&, const std::string&,
                                      int w, int h, std::string*) {
      live_w = w;
      live_h = h;
      return true;
    };

    AdaptiveDisplayMatcher matcher(backend);
    AdaptiveMatchRequest req{};
    req.target_width = 2560;
    req.target_height = 1440;
    auto res = matcher.Match(req);
    ok &= ExpectTrue("scenario 6: regular physical display switched to 2560x1440",
                     res.status == AdaptiveMatchStatus::kMatchedPhysical &&
                         matcher.Mode() == AdaptiveMatchMode::kPhysicalSwitched);

    user_desktop_active = false;
    auto deferred = matcher.Restore();
    ok &= ExpectTrue("scenario 6: regular physical display defers Restore() while locked",
                     !deferred.restored && deferred.deferred &&
                         deferred.reason == "user_desktop_inactive" &&
                         matcher.Mode() == AdaptiveMatchMode::kPhysicalSwitched &&
                         matcher.HasPendingRestore() && restore_calls == 0);

    user_desktop_active = true;
    auto restored = matcher.Restore();
    ok &= ExpectTrue("scenario 6: unlock completes regular physical Restore()",
                     restored.restored && !restored.deferred &&
                         live_w == 1920 && live_h == 1080 &&
                         restore_calls == 1 &&
                         matcher.Mode() == AdaptiveMatchMode::kInactive &&
                         !matcher.HasPendingRestore());
  }

  return ok;
}

bool TestWindowsPinUnlockPolicyAndBackoff() {
  using namespace crossdesk::windows_unlock;
  using namespace std::chrono_literals;
  bool ok = true;

  // 1. NGC CLSID detection (case-insensitive, trimmed, braced or bare).
  ok &= ExpectTrue(
      "exact uppercase NGC CLSID selects pin",
      IsWindowsHelloNgcProviderClsid("{D6886603-9D2F-4EB2-B667-1971041FA96B}") &&
          DefaultUnlockModeForProviderClsid(
              "{D6886603-9D2F-4EB2-B667-1971041FA96B}") == UnlockMode::pin);
  ok &= ExpectTrue(
      "lowercase + whitespace NGC CLSID selects pin",
      DefaultUnlockModeForProviderClsid(
          "  {d6886603-9d2f-4eb2-b667-1971041fa96b}\t\r\n ") ==
          UnlockMode::pin);
  ok &= ExpectTrue(
      "bare NGC GUID selects pin",
      DefaultUnlockModeForProviderClsid("D6886603-9d2f-4eb2-b667-1971041fa96b") ==
          UnlockMode::pin);
  ok &= ExpectTrue(
      "standard Windows PasswordProvider selects password",
      !IsWindowsHelloNgcProviderClsid(kWindowsPasswordProviderClsid) &&
          DefaultUnlockModeForProviderClsid(kWindowsPasswordProviderClsid) ==
              UnlockMode::password);
  ok &= ExpectTrue(
      "empty, unknown, or malformed CLSID defaults to password",
      DefaultUnlockModeForProviderClsid("") == UnlockMode::password &&
          DefaultUnlockModeForProviderClsid(
              "{D6886603-9D2F-4EB2-B667-1971041FA96B") ==
              UnlockMode::password &&
          DefaultUnlockModeForProviderClsid(
              "{00000000-0000-0000-0000-000000000000}") ==
              UnlockMode::password);

  // 2. UnlockMode parsing & effective default resolution.
  UnlockMode parsed = UnlockMode::password;
  ok &= ExpectTrue("TryParseUnlockMode parses pin case-insensitively",
                   TryParseUnlockMode(" PIN ", &parsed) &&
                       parsed == UnlockMode::pin &&
                       std::string(UnlockModeToString(parsed)) == "pin");
  ok &= ExpectTrue("TryParseUnlockMode parses password",
                   TryParseUnlockMode("Password", &parsed) &&
                       parsed == UnlockMode::password &&
                       std::string(UnlockModeToString(parsed)) == "password");
  ok &= ExpectTrue("TryParseUnlockMode rejects unknown mode",
                   !TryParseUnlockMode("biometric", &parsed) &&
                       ParseUnlockModeOrDefault("biometric") ==
                           UnlockMode::password);
  ok &= ExpectTrue("ResolveEffectiveDefaultUnlockMode falls back when needed",
                   ResolveEffectiveDefaultUnlockMode(UnlockMode::pin, true, true) ==
                       UnlockMode::pin &&
                       ResolveEffectiveDefaultUnlockMode(UnlockMode::pin, true, false) ==
                           UnlockMode::password &&
                       ResolveEffectiveDefaultUnlockMode(UnlockMode::password, false, true) ==
                           UnlockMode::pin &&
                       ResolveEffectiveDefaultUnlockMode(UnlockMode::password, true, true) ==
                           UnlockMode::password);

  // 3. PIN input validation (blocks empty, oversized, and control chars).
  ok &= ExpectTrue("IsValidPinInput accepts numeric and complex UTF-8 PINs",
                   IsValidPinInput("123456") &&
                       IsValidPinInput("Abc!@# 987") &&
                       IsValidPinInput("PIN-\xE6\xB5\x8B\xE8\xAF\x95") &&
                       IsValidPinInput(std::string(kMaxPinBytes, '9')));
  ok &= ExpectTrue("IsValidPinInput rejects empty, oversized, and control chars",
                   !IsValidPinInput("") &&
                       !IsValidPinInput(std::string(kMaxPinBytes + 1, '1')) &&
                       !IsValidPinInput(std::string("12\0" "34", 5)) &&
                       !IsValidPinInput("1234\n") &&
                       !IsValidPinInput("1234\r") &&
                       !IsValidPinInput("1234\t") &&
                       !IsValidPinInput("1234\x1b") &&
                       !IsValidPinInput("1234\x7f"));

  // 4. Escalating anti-lockout PinUnlockFailureBackoff: 15s -> 60s -> 300s.
  {
    PinUnlockFailureBackoff backoff;
    const auto t0 = PinUnlockFailureBackoff::Clock::now();
    ok &= ExpectTrue("fresh backoff is not cooling down",
                     !backoff.IsCoolingDown(t0) &&
                         backoff.RemainingCooldownMs(t0) == 0 &&
                         backoff.ConsecutiveFailures() == 0);

    // 1st failure -> 15s cooldown.
    const auto d1 = backoff.RecordFailure(t0);
    ok &= ExpectTrue("1st failure triggers 15s cooldown",
                     d1 == 15s && backoff.ConsecutiveFailures() == 1 &&
                         backoff.IsCoolingDown(t0 + 14999ms) &&
                         backoff.RemainingCooldownMs(t0 + 14000ms) == 1000 &&
                         !backoff.IsCoolingDown(t0 + 15000ms));

    // 2nd consecutive failure -> 60s cooldown.
    const auto t1 = t0 + 20s;
    const auto d2 = backoff.RecordFailure(t1);
    ok &= ExpectTrue("2nd failure triggers 60s cooldown",
                     d2 == 60s && backoff.ConsecutiveFailures() == 2 &&
                         backoff.IsCoolingDown(t1 + 59s) &&
                         !backoff.IsCoolingDown(t1 + 60s));

    // 3rd consecutive failure -> 300s cooldown.
    const auto t2 = t1 + 65s;
    const auto d3 = backoff.RecordFailure(t2);
    ok &= ExpectTrue("3rd failure triggers 300s cooldown",
                     d3 == 300s && backoff.ConsecutiveFailures() == 3 &&
                         backoff.IsCoolingDown(t2 + 299s) &&
                         !backoff.IsCoolingDown(t2 + 300s));

    // 4th consecutive failure stays capped at 300s.
    const auto t3 = t2 + 310s;
    const auto d4 = backoff.RecordFailure(t3);
    ok &= ExpectTrue("4th failure stays capped at 300s",
                     d4 == 300s && backoff.ConsecutiveFailures() == 3 &&
                         backoff.IsCoolingDown(t3 + 299s));

    // Successful unlock clears cooldown and resets schedule immediately.
    backoff.RecordSuccess();
    ok &= ExpectTrue("RecordSuccess clears cooldown and failure counter",
                     !backoff.IsCoolingDown(t3 + 1s) &&
                         backoff.RemainingCooldownMs(t3 + 1s) == 0 &&
                         backoff.ConsecutiveFailures() == 0);
    ok &= ExpectTrue("next failure after success restarts at 15s",
                     backoff.RecordFailure(t3 + 2s) == 15s &&
                         backoff.ConsecutiveFailures() == 1);
  }

  // 5. Dependency-free flat JSON builders/extractors used by windows_unlock.cpp.
  {
    std::string encoded;
    detail::AppendJsonEscapedString(encoded, "p\"\\n123");
    ok &= ExpectTrue("AppendJsonEscapedString escapes quotes and backslashes",
                     encoded == "\"p\\\"\\\\n123\"");
    const std::string sample =
        R"({"ok":true,"note":"{\"status\":\"accepted\"}","status":"rejected","job_id":42,"cooldown_remaining_ms":15000,"reason":"pin_rejected"})";
    ok &= ExpectTrue(
        "flat JSON extractor ignores embedded keys inside string values",
        detail::ExtractFlatJsonBool(sample, "ok", false) &&
            detail::ExtractFlatJsonString(sample, "status") == "rejected" &&
            detail::ExtractFlatJsonUint64(sample, "job_id", 0) == 42 &&
            detail::ExtractFlatJsonUint64(sample, "cooldown_remaining_ms", 0) ==
                15000 &&
            detail::ExtractFlatJsonString(sample, "reason") == "pin_rejected" &&
            detail::ExtractFlatJsonString(sample, "missing").empty());
  }

  return ok;
}

bool TestPinLockCurtainWakeAndUiaFocusPolicy() {
  using namespace crossdesk::pin_unlock_policy;
  bool ok = true;

  // 1. Desktop classification (case-insensitive, requires active input desktop).
  ok &= ExpectTrue("ClassifyLockDesktop identifies active Default and Winlogon",
                   ClassifyLockDesktop(true, "Default") ==
                           LockDesktopKind::default_desktop &&
                       ClassifyLockDesktop(true, "default") ==
                           LockDesktopKind::default_desktop &&
                       ClassifyLockDesktop(true, "Winlogon") ==
                           LockDesktopKind::winlogon_desktop &&
                       ClassifyLockDesktop(true, "WINLOGON") ==
                           LockDesktopKind::winlogon_desktop &&
                       ClassifyLockDesktop(true, "Screen-saver") ==
                           LockDesktopKind::other &&
                       ClassifyLockDesktop(false, "Winlogon") ==
                           LockDesktopKind::other &&
                       ClassifyLockDesktop(false, "Default") ==
                           LockDesktopKind::other);

  // 2. Safe top-center lock curtain click point stays in upper-center blank area.
  {
    const auto p1080 = ComputeSafeLockCurtainClickPoint(1920, 1080);
    ok &= ExpectTrue("1080p safe curtain click is top-center (960, 129)",
                     p1080.x == 960 && p1080.y == 129);
    const auto p4k = ComputeSafeLockCurtainClickPoint(3840, 2160);
    ok &= ExpectTrue("4K safe curtain click is top-center (1920, 259)",
                     p4k.x == 1920 && p4k.y == 259);
    const auto p_invalid = ComputeSafeLockCurtainClickPoint(0, 1080);
    ok &= ExpectTrue("invalid display size returns (0, 0)",
                     p_invalid.x == 0 && p_invalid.y == 0);
  }

  // 3. UIA candidate scoring prioritizes visible, enabled, focusable IsPassword Edit.
  {
    UiaCandidateMetrics ideal{true, true, true, true, false, true};
    UiaCandidateMetrics password_unfocusable{true, true, true, true, false, false};
    UiaCandidateMetrics plain_edit_focusable{true, true, false, true, false, true};
    UiaCandidateMetrics offscreen_pw{true, true, true, true, true, true};
    UiaCandidateMetrics disabled_pw{true, true, true, false, false, true};
    UiaCandidateMetrics wrong_pid{false, true, true, true, false, true};
    UiaCandidateMetrics button{true, false, false, true, false, true};

    ok &= ExpectTrue(
        "UIA scoring ranks password+edit+focusable highest and rejects ineligible",
        ScorePinEditCandidate(ideal) >
                ScorePinEditCandidate(password_unfocusable) &&
            ScorePinEditCandidate(password_unfocusable) >
                ScorePinEditCandidate(plain_edit_focusable) &&
            ScorePinEditCandidate(plain_edit_focusable) > 0 &&
            ScorePinEditCandidate(offscreen_pw) == 0 &&
            ScorePinEditCandidate(disabled_pw) == 0 &&
            ScorePinEditCandidate(wrong_pid) == 0 &&
            ScorePinEditCandidate(button) == 0);
  }

  // 4. Fast path: already on Winlogon with confirmed PIN Edit -> zero-delay inject.
  {
    WakeLoopState state;
    WakeObservation obs{0, true, true, LockDesktopKind::winlogon_desktop,
                        FocusCheckState::confirmed_logon_edit};
    ok &= ExpectTrue("already focused Winlogon PIN edit proceeds immediately",
                     DecideNextWakeStep(obs, state) ==
                         WakeAction::ready_to_inject);
  }

  // 5. LockApp initial curtain on Default -> primary VK_SPACE -> switches to Winlogon.
  {
    WakeLoopState state;
    WakeObservation obs{0, true, true, LockDesktopKind::default_desktop,
                        FocusCheckState::none};
    ok &= ExpectTrue("t=0ms on Default triggers primary VK_SPACE wake",
                     DecideNextWakeStep(obs, state) ==
                         WakeAction::send_space_on_default);
    state.primary_space_sent = true;

    obs.elapsed_ms = 300;
    ok &= ExpectTrue("t=300ms on Default waits without spamming keys",
                     DecideNextWakeStep(obs, state) ==
                         WakeAction::wait_poll_step);

    // Transient mid-transition desktop (other) waits without injecting anything.
    obs.elapsed_ms = 400;
    obs.desktop = LockDesktopKind::other;
    ok &= ExpectTrue("transient desktop switch waits safely",
                     DecideNextWakeStep(obs, state) ==
                         WakeAction::wait_poll_step);

    // Switches to Winlogon with focus still on Hyperlink -> active UIA SetFocus.
    obs.elapsed_ms = 500;
    obs.desktop = LockDesktopKind::winlogon_desktop;
    obs.focus = FocusCheckState::non_edit_clickable;
    ok &= ExpectTrue("Winlogon with Hyperlink focus invokes UIA SetFocus",
                     DecideNextWakeStep(obs, state) ==
                         WakeAction::attempt_uia_focus_on_winlogon);
    state.has_attempted_uia_focus = true;
    state.uia_focus_attempts = 1;
    state.last_uia_focus_attempt_ms = 500;

    // After 100ms settle, focus is now confirmed_logon_edit -> inject!
    obs.elapsed_ms = 600;
    obs.focus = FocusCheckState::confirmed_logon_edit;
    ok &= ExpectTrue("confirmed focus after UIA SetFocus proceeds to inject",
                     DecideNextWakeStep(obs, state) ==
                         WakeAction::ready_to_inject);
  }

  // 6. Spotlight eats VK_SPACE on Default -> t=900ms ESC+SPACE -> t=1600ms top click.
  {
    WakeLoopState state;
    state.primary_space_sent = true;

    WakeObservation obs{800, true, true, LockDesktopKind::default_desktop,
                        FocusCheckState::none};
    ok &= ExpectTrue("t=800ms on Default still waits before secondary wake",
                     DecideNextWakeStep(obs, state) ==
                         WakeAction::wait_poll_step);

    obs.elapsed_ms = kLockCurtainSecondWakeMs;
    ok &= ExpectTrue("t=900ms on Default triggers VK_ESCAPE + VK_SPACE wake",
                     DecideNextWakeStep(obs, state) ==
                         WakeAction::send_escape_then_space_on_default);
    state.second_escape_space_sent = true;

    obs.elapsed_ms = 1200;
    ok &= ExpectTrue("t=1200ms on Default waits before fallback top click",
                     DecideNextWakeStep(obs, state) ==
                         WakeAction::wait_poll_step);

    obs.elapsed_ms = kLockCurtainThirdWakeClickMs;
    ok &= ExpectTrue("t=1600ms on Default triggers safe top-center click",
                     DecideNextWakeStep(obs, state) ==
                         WakeAction::click_safe_top_center_on_default);
    state.third_top_click_sent = true;

    obs.elapsed_ms = 2500;
    ok &= ExpectTrue("after all 3 wakes on Default, waits until budget",
                     DecideNextWakeStep(obs, state) ==
                         WakeAction::wait_poll_step);

    obs.elapsed_ms = kLockCurtainWakeBudgetMs;
    ok &= ExpectTrue("budget exhausted on Default aborts with desktop_not_winlogon",
                     DecideNextWakeStep(obs, state) ==
                         WakeAction::abort_timeout_desktop_not_winlogon);
  }

  // 7. Winlogon clickable non-edit (e.g. Sign-in options / Fingerprint): never
  //    sends VK_SPACE, bounds UIA retries with cooldown, aborts safely pre-inject.
  {
    WakeLoopState state;
    WakeObservation obs{0, true, true, LockDesktopKind::winlogon_desktop,
                        FocusCheckState::non_edit_clickable};
    for (int attempt = 1; attempt <= kUiaMaxSetFocusAttempts; ++attempt) {
      ok &= ExpectTrue("Winlogon non-edit triggers UIA focus attempt",
                       DecideNextWakeStep(obs, state) ==
                           WakeAction::attempt_uia_focus_on_winlogon);
      state.has_attempted_uia_focus = true;
      state.uia_focus_attempts = attempt;
      state.last_uia_focus_attempt_ms = obs.elapsed_ms;

      // Immediately after attempt, cooldown enforces waiting (never VK_SPACE).
      obs.elapsed_ms += kLockCurtainPollStepMs;
      ok &= ExpectTrue("cooldown after UIA attempt waits and never taps Space on clickable",
                       DecideNextWakeStep(obs, state) ==
                           WakeAction::wait_poll_step);
      obs.elapsed_ms =
          state.last_uia_focus_attempt_ms + kUiaSetFocusRetryCooldownMs;
    }

    // After max attempts exhausted, continues polling without blind injection.
    ok &= ExpectTrue("after max UIA attempts, polls safely until timeout",
                     DecideNextWakeStep(obs, state) ==
                         WakeAction::wait_poll_step);

    obs.elapsed_ms = kLockCurtainWakeBudgetMs;
    ok &= ExpectTrue("Winlogon non-edit timeout aborts with focus_not_edit",
                     DecideNextWakeStep(obs, state) ==
                         WakeAction::abort_timeout_focus_not_edit);
  }

  // 8. Winlogon-hosted container curtain (no prior Default wake): tries UIA
  //    first, then sends at most one VK_SPACE, never spams Space.
  {
    WakeLoopState state;
    WakeObservation obs{0, true, true, LockDesktopKind::winlogon_desktop,
                        FocusCheckState::non_edit_container};
    ok &= ExpectTrue("Winlogon container first attempts UIA focus",
                     DecideNextWakeStep(obs, state) ==
                         WakeAction::attempt_uia_focus_on_winlogon);
    state.has_attempted_uia_focus = true;
    state.uia_focus_attempts = 1;
    state.last_uia_focus_attempt_ms = 0;

    obs.elapsed_ms = 100;
    ok &= ExpectTrue("Winlogon container allows single Space wake when no Default wake occurred",
                     DecideNextWakeStep(obs, state) ==
                         WakeAction::send_space_on_winlogon_curtain);
    state.winlogon_space_sent = true;

    obs.elapsed_ms = 200;
    ok &= ExpectTrue("Winlogon container never sends a second Space",
                     DecideNextWakeStep(obs, state) ==
                         WakeAction::wait_poll_step);
  }

  // 9. Immediate aborts on unlock or LogonUI loss (even at budget boundary).
  {
    WakeLoopState state;
    WakeObservation unlocked_obs{kLockCurtainWakeBudgetMs, false, false,
                                 LockDesktopKind::default_desktop,
                                 FocusCheckState::none};
    ok &= ExpectTrue("already-unlocked session aborts immediately with unlocked",
                     DecideNextWakeStep(unlocked_obs, state) ==
                         WakeAction::abort_already_unlocked);

    WakeObservation lost_logon_obs{200, true, false,
                                   LockDesktopKind::winlogon_desktop,
                                   FocusCheckState::confirmed_logon_edit};
    ok &= ExpectTrue("LogonUI PID mismatch/exit aborts immediately",
                     DecideNextWakeStep(lost_logon_obs, state) ==
                         WakeAction::abort_logon_ui_lost);
  }

  // 10. Pre-injection failure policy never triggers backoff; mid-injection does.
  {
    const auto pre_inject =
        DecideHelperErrorPolicy("desktop_not_winlogon", false);
    const auto pre_focus =
        DecideHelperErrorPolicy("logon_ui_focus_not_edit", false);
    const auto already_unlocked =
        DecideHelperErrorPolicy("session_already_unlocked", false);
    const auto mid_inject =
        DecideHelperErrorPolicy("desktop_changed_during_pin_input", true);

    ok &= ExpectTrue(
        "pre-injection failures never record backoff; mid-injection does",
        !pre_inject.record_backoff_failure &&
            !pre_inject.clear_backoff_on_success &&
            std::string_view(pre_inject.job_status) == "expired" &&
            !pre_focus.record_backoff_failure &&
            !already_unlocked.record_backoff_failure &&
            already_unlocked.clear_backoff_on_success &&
            std::string_view(already_unlocked.job_status) == "accepted" &&
            mid_inject.record_backoff_failure &&
            std::string_view(mid_inject.job_status) == "expired");
  }

  // 11. Timeout hierarchy prevents premature pipe/worker expiration during wake.
  ok &= ExpectTrue(
      "timeout budgets accommodate 5.5s wake + typing + 0.7s auto-submit + 4s verify",
      kLockCurtainWakeBudgetMs == 5500 &&
          kServiceHelperPinPipeTimeoutMs >= 11500 &&
          kServiceHelperPinPipeTimeoutMs > kLockCurtainWakeBudgetMs + 2000 &&
          kUnlockWorkerPollBudgetMs >
              kServiceHelperPinPipeTimeoutMs + kServiceUnlockVerifyTimeoutMs &&
          kUnlockRequestLifetimeMs > kUnlockWorkerPollBudgetMs &&
          kPinAutoSubmitPollStepMs == 20 &&
          kPinAutoSubmitPollTicks * kPinAutoSubmitPollStepMs == 700 &&
          kServicePipeErrorRecheckBudgetMs == 500 &&
          kServicePipeErrorRecheckStepMs == 25 &&
          kPipeClientDrainTimeoutMs == 3000 &&
          kMaxServiceUpdateResultBytes == 65536);

  // 12. Post-pipe-error unlock recheck policy (service & client defense-in-depth).
  {
    // pipe_read_failed + unlocked -> accepted (backoff cleared, never penalized).
    const auto pipe_read_unlocked =
        DecideHelperErrorPolicyWithUnlockRecheck("pipe_read_failed", false, true);
    ok &= ExpectTrue(
        "pipe_read_failed + unlocked promotes to accepted",
        CanRecheckSessionUnlockAfterError("pipe_read_failed") &&
            std::string_view(pipe_read_unlocked.job_status) == "accepted" &&
            pipe_read_unlocked.clear_backoff_on_success &&
            !pipe_read_unlocked.record_backoff_failure);

    // Other pipe/response faults + unlocked -> accepted.
    const auto pipe_open_unlocked =
        DecideHelperErrorPolicyWithUnlockRecheck("pipe_open_failed", false, true);
    const auto invalid_resp_unlocked =
        DecideHelperErrorPolicyWithUnlockRecheck("invalid_helper_response",
                                                 false, true);
    const auto mid_inject_desktop_unlocked =
        DecideHelperErrorPolicyWithUnlockRecheck(
            "desktop_changed_during_pin_input", true, true);
    ok &= ExpectTrue(
        "pipe_open_failed, invalid_helper_response, and mid-inject desktop change "
        "+ unlocked promote to accepted",
        CanRecheckSessionUnlockAfterError("pipe_open_failed") &&
            CanRecheckSessionUnlockAfterError("invalid_helper_response") &&
            std::string_view(pipe_open_unlocked.job_status) == "accepted" &&
            pipe_open_unlocked.clear_backoff_on_success &&
            std::string_view(invalid_resp_unlocked.job_status) == "accepted" &&
            invalid_resp_unlocked.clear_backoff_on_success &&
            std::string_view(mid_inject_desktop_unlocked.job_status) ==
                "accepted" &&
            mid_inject_desktop_unlocked.clear_backoff_on_success &&
            !mid_inject_desktop_unlocked.record_backoff_failure);

    // pipe_read_failed + still locked -> remains expired (preserves backoff policy).
    const auto pipe_read_locked =
        DecideHelperErrorPolicyWithUnlockRecheck("pipe_read_failed", false, false);
    const auto pipe_read_locked_injected =
        DecideHelperErrorPolicyWithUnlockRecheck("pipe_read_failed", true, false);
    ok &= ExpectTrue(
        "pipe_read_failed + locked remains expired",
        std::string_view(pipe_read_locked.job_status) == "expired" &&
            !pipe_read_locked.clear_backoff_on_success &&
            !pipe_read_locked.record_backoff_failure &&
            std::string_view(pipe_read_locked_injected.job_status) ==
                "expired" &&
            !pipe_read_locked_injected.clear_backoff_on_success &&
            pipe_read_locked_injected.record_backoff_failure);

    // pin_rejected / rejected + unlocked -> NEVER exempted; stays rejected.
    const auto pin_rejected_unlocked =
        DecideHelperErrorPolicyWithUnlockRecheck("pin_rejected", false, true);
    const auto rejected_unlocked =
        DecideHelperErrorPolicyWithUnlockRecheck("REJECTED", true, true);
    const auto pw_rejected_unlocked =
        DecideHelperErrorPolicyWithUnlockRecheck("password_rejected", false, true);
    ok &= ExpectTrue(
        "pin_rejected/rejected + unlocked is never exempted",
        !CanRecheckSessionUnlockAfterError("pin_rejected") &&
            !CanRecheckSessionUnlockAfterError("rejected") &&
            !CanRecheckSessionUnlockAfterError("PIN_REJECTED") &&
            std::string_view(pin_rejected_unlocked.job_status) == "rejected" &&
            pin_rejected_unlocked.record_backoff_failure &&
            !pin_rejected_unlocked.clear_backoff_on_success &&
            std::string_view(rejected_unlocked.job_status) == "rejected" &&
            rejected_unlocked.record_backoff_failure &&
            !rejected_unlocked.clear_backoff_on_success &&
            std::string_view(pw_rejected_unlocked.job_status) == "rejected" &&
            pw_rejected_unlocked.record_backoff_failure);

    // cooldown / pin_unlock_cooldown + unlocked -> NEVER exempted; stays cooldown.
    const auto cooldown_unlocked =
        DecideHelperErrorPolicyWithUnlockRecheck("cooldown", false, true);
    const auto pin_cooldown_unlocked =
        DecideHelperErrorPolicyWithUnlockRecheck("pin_unlock_cooldown", false,
                                                 true);
    ok &= ExpectTrue(
        "cooldown/pin_unlock_cooldown + unlocked stays expired without clearing backoff",
        !CanRecheckSessionUnlockAfterError("cooldown") &&
            !CanRecheckSessionUnlockAfterError("pin_unlock_cooldown") &&
            std::string_view(cooldown_unlocked.job_status) == "expired" &&
            !cooldown_unlocked.clear_backoff_on_success &&
            !cooldown_unlocked.record_backoff_failure &&
            std::string_view(pin_cooldown_unlocked.job_status) == "expired" &&
            !pin_cooldown_unlocked.clear_backoff_on_success &&
            !pin_cooldown_unlocked.record_backoff_failure);

    // Client-side windows_unlock.cpp defense-in-depth recheck.
    ok &= ExpectTrue(
        "client expired + non-rejection + unlocked promotes to accepted",
        ShouldPromoteClientExpiredToAccepted("expired", "pipe_read_failed", 0,
                                             false) &&
            ShouldPromoteClientExpiredToAccepted("expired",
                                                 "invalid_helper_response", 0,
                                                 false) &&
            ShouldPromoteClientExpiredToAccepted("expired", "", 0, false));
    ok &= ExpectTrue(
        "client expired + locked remains expired",
        !ShouldPromoteClientExpiredToAccepted("expired", "pipe_read_failed", 0,
                                              true));
    ok &= ExpectTrue(
        "client never exempts rejected or cooldown statuses",
        !ShouldPromoteClientExpiredToAccepted("rejected", "pin_rejected", 0,
                                              false) &&
            !ShouldPromoteClientExpiredToAccepted("expired", "pin_rejected", 0,
                                                  false) &&
            !ShouldPromoteClientExpiredToAccepted("expired", "rejected", 0,
                                                  false) &&
            !ShouldPromoteClientExpiredToAccepted("expired", "cooldown", 0,
                                                  false) &&
            !ShouldPromoteClientExpiredToAccepted(
                "expired", "pin_unlock_cooldown", 0, false) &&
            !ShouldPromoteClientExpiredToAccepted("expired", "pipe_read_failed",
                                                  15000, false));
  }

  // 13. Startup last_service_update_result.json severity classification.
  {
    ok &= ExpectTrue(
        "successful service update result is not classified as failure",
        !IsLastServiceUpdateResultFailure("completed", "", 0) &&
            !IsLastServiceUpdateResultFailure("succeeded", "", 0));
    ok &= ExpectTrue(
        "non-zero exit_code, non-empty error, or failure stage marks failure",
        IsLastServiceUpdateResultFailure("completed", "", 1) &&
            IsLastServiceUpdateResultFailure("install", "wait_timeout", 0) &&
            IsLastServiceUpdateResultFailure("install_failed", "", 0) &&
            IsLastServiceUpdateResultFailure("error", "", 0));
  }

  return ok;
}

}  // namespace

int main() {
  bool ok = true;

  // 1. SDDL hardening invariants.
  const std::wstring priv_sddl(crossdesk::kCrossDeskPrivilegedPipeSddl);
  ok &= ExpectTrue("privileged SDDL restricts exclusively to SY and BA",
                   priv_sddl == L"D:P(A;;GA;;;SY)(A;;GA;;;BA)");
  ok &= ExpectTrue("privileged SDDL contains no AU",
                   priv_sddl.find(L"AU") == std::wstring::npos);
  ok &= ExpectTrue("privileged SDDL contains no WD",
                   priv_sddl.find(L"WD") == std::wstring::npos);

  const std::wstring stop_sddl(crossdesk::kCrossDeskSessionHelperStopEventSddl);
  ok &= ExpectTrue("session helper stop event grants AU SYNCHRONIZE only",
                   stop_sddl.find(L"(A;;0x00100000;;;AU)") !=
                       std::wstring::npos);
  ok &= ExpectTrue("session helper stop event never grants GA to AU",
                   stop_sddl.find(L"GA;;;AU") == std::wstring::npos);
  ok &= ExpectTrue("session helper stop event never grants GRGW to AU",
                   stop_sddl.find(L"GRGW;;;AU") == std::wstring::npos);

  const std::wstring svc_sddl(crossdesk::kCrossDeskServicePipeSddl);
  ok &= ExpectTrue("service pipe uses protected DACL",
                   svc_sddl.rfind(L"D:P", 0) == 0);
  ok &= ExpectTrue("service pipe never grants GA to AU",
                   svc_sddl.find(L"GA;;;AU") == std::wstring::npos);

  // 2. Service command privilege classification (fail-closed allowlist).
  ok &= ExpectTrue("ping is read-only",
                   crossdesk::IsReadOnlyServiceIpcCommand("ping"));
  ok &= ExpectTrue("status is read-only",
                   crossdesk::IsReadOnlyServiceIpcCommand("status"));
  ok &= ExpectTrue("host-presence is read-only",
                   crossdesk::IsReadOnlyServiceIpcCommand("host-presence"));
  ok &= ExpectTrue("runtime-builds is read-only",
                   crossdesk::IsReadOnlyServiceIpcCommand("runtime-builds"));
  ok &= ExpectTrue("sas requires privilege",
                   !crossdesk::IsReadOnlyServiceIpcCommand("sas"));
  ok &= ExpectTrue("rdp-handoff requires privilege",
                   !crossdesk::IsReadOnlyServiceIpcCommand("rdp-handoff"));
  ok &= ExpectTrue(
      "secure-input-key requires privilege",
      !crossdesk::IsReadOnlyServiceIpcCommand("secure-input-key:65:1:30:0"));
  ok &= ExpectTrue(
      "secure-input-mouse requires privilege",
      !crossdesk::IsReadOnlyServiceIpcCommand("secure-input-mouse:0:0:0:1"));
  ok &= ExpectTrue(
      "secure-input-relative-mouse requires privilege",
      !crossdesk::IsReadOnlyServiceIpcCommand(
          "secure-input-relative-mouse:1:2:0:0"));
  ok &= ExpectTrue(
      "text input requires privilege",
      !crossdesk::IsReadOnlyServiceIpcCommand("text:secret"));
  ok &= ExpectTrue("unknown command fails closed",
                   !crossdesk::IsReadOnlyServiceIpcCommand("unlock"));
  ok &= ExpectTrue("unlock-provider-info requires privilege",
                   !crossdesk::IsReadOnlyServiceIpcCommand("unlock-provider-info"));
  ok &= ExpectTrue("pin-unlock requires privilege",
                   !crossdesk::IsReadOnlyServiceIpcCommand("pin-unlock:{\"pin\":\"1234\"}"));
  ok &= ExpectTrue("pin-unlock-status requires privilege",
                   !crossdesk::IsReadOnlyServiceIpcCommand("pin-unlock-status:1"));

  // 3. Bounded JSON nesting depth guard (depth <= 32).
  ok &= ExpectTrue("max JSON depth is 32",
                   crossdesk::kMaxLocalHostJsonDepth == 32);
  ok &= ExpectTrue("empty object passes",
                   crossdesk::IsJsonNestingWithinLimit("{}"));
  ok &= ExpectTrue("depth 32 nested arrays pass",
                   crossdesk::IsJsonNestingWithinLimit(MakeNestedArrays(32)));
  ok &= ExpectTrue("depth 33 nested arrays rejected",
                   !crossdesk::IsJsonNestingWithinLimit(MakeNestedArrays(33)));
  ok &= ExpectTrue("depth 32 nested objects pass",
                   crossdesk::IsJsonNestingWithinLimit(MakeNestedObjects(32)));
  ok &= ExpectTrue("depth 33 nested objects rejected",
                   !crossdesk::IsJsonNestingWithinLimit(MakeNestedObjects(33)));
  ok &= ExpectTrue(
      "64 KiB deeply nested JSON bomb rejected",
      !crossdesk::IsJsonNestingWithinLimit(MakeNestedArrays(32768)));
  ok &= ExpectTrue(
      "brackets inside JSON strings do not count toward nesting",
      crossdesk::IsJsonNestingWithinLimit(
          "{\"text\":\"" + std::string(64, '[') + std::string(64, ']') + "\"}"));
  ok &= ExpectTrue(
      "escaped quotes and backslashes inside strings handled accurately",
      crossdesk::IsJsonNestingWithinLimit(
          "{\"a\":\"\\\\\\\"[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[\",\"b\":\"\\\\\"}"));
  ok &= ExpectTrue("unbalanced closing bracket rejected",
                   !crossdesk::IsJsonNestingWithinLimit("{\"a\":1}}"));
  ok &= ExpectTrue("unclosed string rejected",
                   !crossdesk::IsJsonNestingWithinLimit("{\"a\":\"unterminated}"));
  ok &= ExpectTrue("unclosed container rejected",
                   !crossdesk::IsJsonNestingWithinLimit("{\"a\":[1,2"));

  // 4. Source-level hardening checks across Windows service/helper/host files.
  const std::filesystem::path repo_root = FindRepoRoot();
  ok &= ExpectTrue("locate repository root", !repo_root.empty());
  if (repo_root.empty()) {
    return 1;
  }

  const std::string service_host = ReadFile(
      repo_root / "apps/desktop/src/platform/windows/service/service_host.cpp");
  const std::string session_helper = ReadFile(
      repo_root /
      "apps/desktop/src/platform/windows/service/session_helper_main.cpp");
  const std::string pipe_deadline = ReadFile(
      repo_root /
      "apps/desktop/src/platform/windows/service/named_pipe_deadline.h");
  const std::string local_host_app = ReadFile(
      repo_root /
      "apps/desktop/src/platform/windows/gui/application/local_host_application.cpp");
  const std::string desktop_automation = ReadFile(
      repo_root / "apps/desktop/src/platform/windows/desktop_automation.cpp");

  ok &= ExpectEveryCreateNamedPipeRejectsRemoteClients("service_host.cpp",
                                                       service_host);
  ok &= ExpectNotContains("service_host.cpp", service_host, "GA;;;AU");
  ok &= ExpectNotContains("service_host.cpp", service_host,
                          "L\"D:(A;;GA;;;SY)(A;;GA;;;BA)(A;;GRGW;;;AU)\"");
  ok &= ExpectContains("service_host.cpp", service_host,
                       "VerifyPrivilegedPipeClient");
  ok &= ExpectContains("service_host.cpp", service_host,
                       "IsReadOnlyServiceIpcCommand");
  ok &= ExpectContains("service_host.cpp", service_host,
                       "kCrossDeskSessionHelperStopEventSddl");
  ok &= ExpectContains("service_host.cpp", service_host,
                       "kCrossDeskPrivilegedPipeSddl");

  ok &= ExpectEveryCreateNamedPipeRejectsRemoteClients("session_helper_main.cpp",
                                                       session_helper);
  ok &= ExpectNotContains("session_helper_main.cpp", session_helper, "GRGW;;;AU");
  ok &= ExpectNotContains("session_helper_main.cpp", session_helper, "GA;;;AU");
  ok &= ExpectNotContains("session_helper_main.cpp", session_helper,
                          "0x00100000;;;AU");
  ok &= ExpectContains("session_helper_main.cpp", session_helper,
                       "kCrossDeskPrivilegedPipeSddl");
  ok &= ExpectContains("session_helper_main.cpp", session_helper,
                       "VerifyPrivilegedPipeClient");

  ok &= ExpectContains("named_pipe_deadline.h", pipe_deadline,
                       "SECURITY_SQOS_PRESENT");
  ok &= ExpectContains("named_pipe_deadline.h", pipe_deadline,
                       "SECURITY_IDENTIFICATION");
  ok &= ExpectContains("named_pipe_deadline.h", pipe_deadline,
                       "IsProcessOwnedByLocalSystemForPipeAuth");
  ok &= ExpectContains("named_pipe_deadline.h", pipe_deadline,
                       "OWNER_SECURITY_INFORMATION");
  ok &= ExpectContains("named_pipe_deadline.h", pipe_deadline,
                       "READ_CONTROL");

  ok &= ExpectContains("local_host_application.cpp", local_host_app,
                       "IsJsonNestingWithinLimit");
  ok &= ExpectContains("local_host_application.cpp", local_host_app,
                       "kMaxLocalHostJsonDepth");
  ok &= ExpectContains("local_host_application.cpp", local_host_app,
                       "method == \"desktop\"");
  ok &= ExpectContains("local_host_application.cpp", local_host_app,
                       "IsAuthorizedController(id)");

  ok &= ExpectContains("desktop_automation.cpp", desktop_automation,
                       "IsRunningAsLocalSystem");

  // 5. PIN unlock hardening & zero-clipboard/zero-leak invariants.
  const std::string windows_unlock_cpp = ReadFile(
      repo_root / "apps/desktop/src/platform/windows/unlock/windows_unlock.cpp");
  const std::string provisioner_cpp = ReadFile(
      repo_root /
      "apps/desktop/src/platform/windows/virtual_display/virtual_display_provisioner.cpp");
  ok &= ExpectContains("service_host.cpp", service_host,
                       "kCrossDeskPinUnlockCommandPrefix");
  ok &= ExpectContains("service_host.cpp", service_host,
                       "kCrossDeskUnlockProviderInfoCommand");
  ok &= ExpectContains("service_host.cpp", service_host,
                       "kCrossDeskPinUnlockStatusCommandPrefix");
  ok &= ExpectContains("service_host.cpp", service_host,
                       "pin_unlock_backoff_");
  ok &= ExpectContains("service_host.cpp", service_host, "SecureZeroMemory");
  ok &= ExpectContains("session_helper_main.cpp", session_helper,
                       "ExecuteSecurePinUnlock");
  ok &= ExpectContains("session_helper_main.cpp", session_helper,
                       "VerifyLogonUiFocus");
  ok &= ExpectContains("session_helper_main.cpp", session_helper,
                       "TryFocusLogonPinEditViaDynamicUia");
  ok &= ExpectContains("session_helper_main.cpp", session_helper,
                       "SendSafeLockCurtainTopCenterClick");
  ok &= ExpectContains("session_helper_main.cpp", session_helper,
                       "IsWinlogonInputDesktopActive");
  ok &= ExpectContains("session_helper_main.cpp", session_helper,
                       "LoadLibraryW(L\"uiautomationcore.dll\")");
  ok &= ExpectContains("session_helper_main.cpp", session_helper,
                       "LoadLibraryW(L\"ole32.dll\")");
  ok &= ExpectContains("session_helper_main.cpp", session_helper,
                       "SecureZeroMemory");
  ok &= ExpectNotContains("session_helper_main.cpp", session_helper,
                          "OpenClipboard");
  ok &= ExpectNotContains("session_helper_main.cpp", session_helper,
                          "SetClipboardData");
  // Keep zero static OleAut32.lib link dependency and MSVC x86 WINAPI safety.
  ok &= ExpectNotContains("session_helper_main.cpp", session_helper,
                          "VariantInit(");
  ok &= ExpectNotContains("session_helper_main.cpp", session_helper,
                          "VariantClear(");
  ok &= ExpectNotContains("session_helper_main.cpp", session_helper,
                          "SysFreeString(");
  ok &= ExpectNotContains("session_helper_main.cpp", session_helper,
                          "auto* co_");
  const std::string service_host_h = ReadFile(
      repo_root / "apps/desktop/src/platform/windows/service/service_host.h");
  ok &= ExpectContains("service_host.h", service_host_h,
                       "pin_unlock_helper_in_use_");
  ok &= ExpectContains("service_host.cpp", service_host,
                       "pin_unlock_helper_in_use_");
  ok &= ExpectContains("service_host.cpp", service_host,
                       "CanRecheckSessionUnlockAfterError");
  ok &= ExpectContains("service_host.cpp", service_host,
                       "DecideHelperErrorPolicyWithUnlockRecheck");
  ok &= ExpectContains("service_host.cpp", service_host,
                       "LogAndConsumeLastServiceUpdateResult");
  ok &= ExpectContains("service_host.cpp", service_host,
                       "last_service_update_result.json");
  ok &= ExpectContains("service_host.cpp", service_host,
                       "FILE_ATTRIBUTE_REPARSE_POINT");
  ok &= ExpectContains("service_host.cpp", service_host,
                       "FILE_FLAG_OPEN_REPARSE_POINT");
  ok &= ExpectContains("service_host.cpp", service_host,
                       "DeleteFileW");
  ok &= ExpectContains("service_host.cpp", service_host,
                       "kPinUnlockHelperPipeTimeoutMs = 11500");
  ok &= ExpectContains("session_helper_main.cpp", session_helper,
                       "SetThreadExecutionState");
  ok &= ExpectContains("session_helper_main.cpp", session_helper,
                       "ActivePipeClientTracker");
  ok &= ExpectContains("session_helper_main.cpp", session_helper,
                       "WaitForDrain");
  ok &= ExpectContains("session_helper_main.cpp", session_helper,
                       "kPinAutoSubmitPollTicks");
  ok &= ExpectContains("session_helper_main.cpp", session_helper,
                       "kPinAutoSubmitPollStepMs");
  ok &= ExpectContains("windows_unlock.cpp", windows_unlock_cpp,
                       "ShouldPromoteClientExpiredToAccepted");
  ok &= ExpectContains("windows_unlock.cpp", windows_unlock_cpp,
                       "LastLoggedOnProvider");
  ok &= ExpectContains("windows_unlock.cpp", windows_unlock_cpp,
                       "SecureZeroMemory");
  ok &= ExpectContains("windows_unlock.cpp", windows_unlock_cpp,
                       "SetThreadExecutionState");
  ok &= ExpectContains("windows_unlock.cpp", windows_unlock_cpp,
                       "kPinWorkerPollBudgetMs = 20000");
  ok &= ExpectContains("windows_unlock.cpp", windows_unlock_cpp,
                       "kPinRequestLifetimeMs = 24000");
  ok &= ExpectContains("virtual_display_provisioner.cpp", provisioner_cpp,
                       "PrivacyOutputState::isolated");
  ok &= ExpectContains("virtual_display_provisioner.cpp", provisioner_cpp,
                       "is_privacy_isolated");

  // 6. AdaptiveDisplayMatcher privacy display & PIN backoff/CLSID/curtain tests.
  ok &= TestAdaptiveDisplayMatcherPrivacyMode();
  ok &= TestWindowsPinUnlockPolicyAndBackoff();
  ok &= TestPinLockCurtainWakeAndUiaFocusPolicy();

  if (ok) {
    std::cout << "Windows named pipe, adaptive privacy display, and PIN unlock checks passed\n";
  }
  return ok ? 0 : 1;
}
