#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <string_view>

#include "platform/windows/service/pipe_security.h"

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

  if (ok) {
    std::cout << "Windows named pipe & local host security checks passed\n";
  }
  return ok ? 0 : 1;
}
