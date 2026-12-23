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
  ok &= ExpectContains("windows_unlock.cpp", windows_unlock_cpp,
                       "LastLoggedOnProvider");
  ok &= ExpectContains("windows_unlock.cpp", windows_unlock_cpp,
                       "SecureZeroMemory");
  ok &= ExpectContains("virtual_display_provisioner.cpp", provisioner_cpp,
                       "PrivacyOutputState::isolated");
  ok &= ExpectContains("virtual_display_provisioner.cpp", provisioner_cpp,
                       "is_privacy_isolated");

  // 6. AdaptiveDisplayMatcher privacy display & PIN backoff/CLSID unit tests.
  ok &= TestAdaptiveDisplayMatcherPrivacyMode();
  ok &= TestWindowsPinUnlockPolicyAndBackoff();

  if (ok) {
    std::cout << "Windows named pipe, adaptive privacy display, and PIN unlock checks passed\n";
  }
  return ok ? 0 : 1;
}
