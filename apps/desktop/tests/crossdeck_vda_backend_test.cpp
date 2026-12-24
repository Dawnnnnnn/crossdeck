#include <array>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#define CROSSDESK_VDA_POLICY_ONLY 1
#include "platform/windows/virtual_display/crossdeck_vda_ioctl.h"
#include "platform/windows/virtual_display/crossdeck_vda_driver_installer.h"
#include "platform/windows/virtual_display/usbmmidd_policy.h"
#include "platform/windows/virtual_display/virtual_display_backend.h"

namespace {

bool Expect(bool condition, const char* message) {
  if (condition) return true;
  std::cerr << "FAIL: " << message << '\n';
  return false;
}

std::filesystem::path FindRepoRoot() {
  std::filesystem::path current = std::filesystem::current_path();
  while (!current.empty()) {
    if (std::filesystem::exists(current / "xmake.lua") &&
        std::filesystem::exists(
            current /
            "apps/desktop/src/platform/windows/virtual_display/crossdeck_vda_ioctl.h")) {
      return current;
    }
    const auto parent = current.parent_path();
    if (parent == current) break;
    current = parent;
  }
  return {};
}

std::string ReadText(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) return {};
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

std::string ToLowerAscii(std::string_view input) {
  std::string out;
  out.reserve(input.size());
  for (char c : input) {
    out.push_back(
        static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  }
  return out;
}

bool TestIoctlLayoutAndProtocol() {
  using namespace crossdesk::vda;
  bool ok = true;

  ok &= Expect(kIoctlAddVirtualDisplay == 0x00222000u,
               "IOCTL_ADD_VIRTUAL_DISPLAY code mismatch");
  ok &= Expect(kIoctlRemoveVirtualDisplay == 0x00222004u,
               "IOCTL_REMOVE_VIRTUAL_DISPLAY code mismatch");
  ok &= Expect(kIoctlSetRenderAdapter == 0x00222008u,
               "IOCTL_SET_RENDER_ADAPTER code mismatch");
  ok &= Expect(kIoctlGetWatchdog == 0x0022200Cu,
               "IOCTL_GET_WATCHDOG code mismatch");
  ok &= Expect(kIoctlDriverPing == 0x00222220u,
               "IOCTL_DRIVER_PING code mismatch");
  ok &= Expect(kIoctlGetProtocolVersion == 0x002223FCu,
               "IOCTL_GET_PROTOCOL_VERSION code mismatch");

  ok &= Expect(sizeof(VdaProtocolVersion) == 4u, "VdaProtocolVersion != 4B");
  ok &= Expect(sizeof(VdaAddParams) == 56u, "VdaAddParams != 56B");
  ok &= Expect(sizeof(VdaRemoveParams) == 16u, "VdaRemoveParams != 16B");
  ok &= Expect(sizeof(VdaAddOut) == 12u, "VdaAddOut != 12B");
  ok &= Expect(sizeof(VdaSetRenderAdapterParams) == 8u,
               "VdaSetRenderAdapterParams != 8B");
  ok &= Expect(sizeof(VdaGetWatchdogOut) == 8u, "VdaGetWatchdogOut != 8B");
  ok &= Expect(sizeof(VdaGetProtocolVersionOut) == 4u,
               "VdaGetProtocolVersionOut != 4B");

  ok &= Expect(kCrossDeckVdaProtocolVersion.Major == 1u &&
                   kCrossDeckVdaProtocolVersion.Minor == 0u &&
                   kCrossDeckVdaProtocolVersion.Incremental == 0u &&
                   !kCrossDeckVdaProtocolVersion.TestBuild,
               "protocol version must be {1, 0, 0, false}");
  ok &= Expect(IsProtocolVersionCompatible({1u, 0u, 0u, false}),
               "protocol 1.0.0 must be compatible");
  ok &= Expect(IsProtocolVersionCompatible({1u, 2u, 3u, false}),
               "protocol 1.2.3 must be compatible");
  ok &= Expect(!IsProtocolVersionCompatible({0u, 2u, 1u, true}),
               "legacy 0.2.1 protocol must be rejected");
  ok &= Expect(!IsProtocolVersionCompatible({2u, 0u, 0u, false}),
               "protocol 2.0.0 must be rejected");

  ok &= Expect(kCrossDeckVdaInterfaceGuid.Data1 == 0x08b2f5b3u &&
                   kCrossDeckVdaInterfaceGuid.Data2 == 0xb7bbu &&
                   kCrossDeckVdaInterfaceGuid.Data3 == 0x4410u &&
                   kCrossDeckVdaInterfaceGuid.Data4[0] == 0xa5u &&
                   kCrossDeckVdaInterfaceGuid.Data4[7] == 0x07u,
               "INTERFACE_GUID constant mismatch");
  ok &= Expect(kCrossDeckVdaClassGuid.Data1 == 0x4d36e968u &&
                   kCrossDeckVdaClassGuid.Data2 == 0xe325u &&
                   kCrossDeckVdaClassGuid.Data3 == 0x11ceu,
               "CLASS_GUID constant mismatch");

  const VdaAddParams clamped_low =
      BuildVdaAddParams(VdaMonitorRole::kExtended, 101, 99, 10);
  ok &= Expect(clamped_low.Width == 320u && clamped_low.Height == 240u &&
                   clamped_low.RefreshRate == 24u,
               "low bounds clamp failed");
  const VdaAddParams clamped_odd =
      BuildVdaAddParams(VdaMonitorRole::kAdaptive, 2561, 1441, 144);
  ok &= Expect(clamped_odd.Width == 2560u && clamped_odd.Height == 1440u &&
                   clamped_odd.RefreshRate == 144u,
               "odd resolution alignment / 144Hz failed");
  const VdaAddParams clamped_mhz =
      BuildVdaAddParams(VdaMonitorRole::kPrivacy, 3840, 2160, 240000);
  ok &= Expect(clamped_mhz.Width == 3840u && clamped_mhz.Height == 2160u &&
                   clamped_mhz.RefreshRate == 240000u,
               "millihertz refresh rate passthrough failed");
  ok &= Expect(clamped_mhz.DeviceName[13] == '\0' &&
                   clamped_mhz.SerialNumber[13] == '\0',
               "device name and serial number must be NUL-terminated");
  return ok;
}

bool TestCertificateSha1Verification() {
  using namespace crossdesk::vda;
  bool ok = true;

  ok &= Expect(
      VerifyCertSha1Thumbprint(kCrossDeckVdaCertSha1Bytes.data(),
                               kCrossDeckVdaCertSha1Bytes.size()),
      "pinned SHA-1 byte array must verify");
  ok &= Expect(VerifyCertSha1ThumbprintHex(
                   "06FAD5BE53F60335BD89396275110B73E7A782F2"),
               "uppercase pinned SHA-1 hex must verify");
  ok &= Expect(VerifyCertSha1ThumbprintHex(
                   "06fad5be53f60335bd89396275110b73e7a782f2"),
               "lowercase pinned SHA-1 hex must verify");
  ok &= Expect(VerifyCertSha1ThumbprintHex(
                   "06:FA:D5:BE:53:F6:03:35:BD:89:39:62:75:11:0B:73:E7:A7:82:F2"),
               "colon-separated pinned SHA-1 hex must verify");

  // Single-bit tamper must be rejected.
  auto tampered = kCrossDeckVdaCertSha1Bytes;
  tampered[19] ^= 0x01u;
  ok &= Expect(!VerifyCertSha1Thumbprint(tampered.data(), tampered.size()),
               "single-bit tampered SHA-1 must be rejected");
  ok &= Expect(!VerifyCertSha1Thumbprint(kCrossDeckVdaCertSha1Bytes.data(), 19u),
               "truncated SHA-1 must be rejected");
  ok &= Expect(!VerifyCertSha1Thumbprint(nullptr, 20u),
               "null SHA-1 buffer must be rejected");
  ok &= Expect(!VerifyCertSha1ThumbprintHex(
                   "06FAD5BE53F60335BD89396275110B73E7A782F3"),
               "tampered hex thumbprint must be rejected");
  ok &= Expect(!VerifyCertSha1ThumbprintHex("not-a-sha1"),
               "malformed thumbprint must be rejected");
  ok &= Expect(FormatSha1HexUpper(kCrossDeckVdaCertSha1Bytes.data(),
                                  kCrossDeckVdaCertSha1Bytes.size()) ==
                   kCrossDeckVdaCertThumbprintHex,
               "FormatSha1HexUpper mismatch");
  return ok;
}

bool TestPredicateIsolation() {
  using namespace crossdesk;
  bool ok = true;

  // CrossDeckVda adapter MUST match IsCrossDeckVdaAdapter &
  // IsManagedVirtualDisplayAdapter, and MUST NEVER match IsUsbmmiddAdapter!
  const std::wstring vda_desc = L"CrossDeck Virtual Display Adapter";
  const std::wstring vda_id = L"Root\\CrossDeck\\VDA";
  const std::wstring vda_path =
      L"\\\\?\\ROOT#CROSSDECK#VDA#0000#{08b2f5b3-b7bb-4410-a55f-cbd55a08c607}";

  ok &= Expect(!IsUsbmmiddAdapter(vda_desc, vda_id),
               "CRITICAL: IsUsbmmiddAdapter must NOT match CrossDeckVda");
  ok &= Expect(!IsUsbmmiddAdapter(vda_desc, vda_path),
               "CRITICAL: IsUsbmmiddAdapter must NOT match CrossDeckVda path");
  ok &= Expect(IsCrossDeckVdaAdapter(vda_desc, L""),
               "IsCrossDeckVdaAdapter must match description");
  ok &= Expect(IsCrossDeckVdaAdapter(L"", vda_id),
               "IsCrossDeckVdaAdapter must match hardware ID");
  ok &= Expect(IsCrossDeckVdaAdapter(L"", L"root\\crossdeck\\vda"),
               "IsCrossDeckVdaAdapter must be case-insensitive");
  ok &= Expect(IsCrossDeckVdaAdapterDevicePath(vda_path),
               "IsCrossDeckVdaAdapterDevicePath must match PNP interface path");
  ok &= Expect(IsManagedVirtualDisplayAdapter(vda_desc, vda_id),
               "IsManagedVirtualDisplayAdapter must match CrossDeckVda");

  // Real Windows DICD_GENERATE_ID root-enumerated display path uses
  // "\\?\ROOT#DISPLAY#0001#{...}" (without ROOT#CROSSDECK#VDA in the path);
  // SPDRP_HARDWAREID resolution MUST still identify CrossDeckVda cleanly and
  // reject usbmmidd / physical GPUs sharing the same path pattern.
  const std::wstring root_display_path =
      L"\\\\?\\ROOT#DISPLAY#0001#{e6f07b5f-ee97-4a90-b076-33f57bf4eaa7}";
  ok &= Expect(!IsCrossDeckVdaAdapterDevicePath(root_display_path),
               "DICD_GENERATE_ID ROOT#DISPLAY path alone must not match path token");
  ok &= Expect(IsCrossDeckVdaTargetByPathOrHardwareIds(
                   root_display_path, {L"Root\\CrossDeck\\VDA"}),
               "ROOT#DISPLAY path with SPDRP_HARDWAREID Root\\CrossDeck\\VDA "
               "must identify CrossDeckVda");
  ok &= Expect(IsCrossDeckVdaTargetByPathOrHardwareIds(
                   root_display_path, {L"root\\crossdeck\\vda"}),
               "SPDRP_HARDWAREID matching must be case-insensitive");
  ok &= Expect(!IsCrossDeckVdaTargetByPathOrHardwareIds(
                   root_display_path, {L"usbmmidd"}),
               "ROOT#DISPLAY path with usbmmidd hardware ID must NOT match VDA");
  ok &= Expect(!IsCrossDeckVdaTargetByPathOrHardwareIds(
                   root_display_path, {L"PCI\\VEN_10DE&DEV_2684"}),
               "physical GPU hardware ID must NOT match CrossDeckVda");

  // Amyuni usbmmidd MUST match IsUsbmmiddAdapter &
  // IsManagedVirtualDisplayAdapter, and MUST NEVER match IsCrossDeckVdaAdapter.
  const std::wstring usb_desc = L"USB Mobile Monitor Virtual Display";
  const std::wstring usb_id = L"ROOT\\DISPLAY\\usbmmidd";
  ok &= Expect(IsUsbmmiddAdapter(usb_desc, usb_id),
               "IsUsbmmiddAdapter must match usbmmidd");
  ok &= Expect(!IsCrossDeckVdaAdapter(usb_desc, usb_id),
               "IsCrossDeckVdaAdapter must NOT match usbmmidd");
  ok &= Expect(!IsCrossDeckVdaAdapterDevicePath(usb_id),
               "IsCrossDeckVdaAdapterDevicePath must NOT match usbmmidd");
  ok &= Expect(IsManagedVirtualDisplayAdapter(usb_desc, usb_id),
               "IsManagedVirtualDisplayAdapter must match usbmmidd");

  // Physical GPUs MUST NOT match any virtual display predicate.
  const std::wstring nv_desc = L"NVIDIA GeForce RTX 4090";
  const std::wstring nv_id = L"PCI\\VEN_10DE&DEV_2684&SUBSYS_00000000&REV_A1";
  ok &= Expect(!IsUsbmmiddAdapter(nv_desc, nv_id),
               "IsUsbmmiddAdapter must NOT match NVIDIA GPU");
  ok &= Expect(!IsCrossDeckVdaAdapter(nv_desc, nv_id),
               "IsCrossDeckVdaAdapter must NOT match NVIDIA GPU");
  ok &= Expect(!IsManagedVirtualDisplayAdapter(nv_desc, nv_id),
               "IsManagedVirtualDisplayAdapter must NOT match NVIDIA GPU");
  return ok;
}

bool TestDeterministicRoleUuidIsolation() {
  using namespace crossdesk::vda;
  bool ok = true;

  const std::array<VdaMonitorRole, 4> roles = {
      VdaMonitorRole::kHeadless, VdaMonitorRole::kExtended,
      VdaMonitorRole::kAdaptive, VdaMonitorRole::kPrivacy};
  std::array<VdaGuid, 4> guids{};
  for (size_t i = 0; i < roles.size(); ++i) {
    guids[i] = GetDeterministicMonitorGuid(roles[i]);
    ok &= Expect(VdaGuidEqual(guids[i], GetDeterministicMonitorGuid(roles[i])),
                 "role GUID must be deterministic");
    ok &= Expect(
        !VdaGuidEqual(guids[i], GetDeterministicMonitorGuid(roles[i], 1u)),
        "different slots within the same role must have distinct GUIDs");
  }
  for (size_t i = 0; i < guids.size(); ++i) {
    for (size_t j = i + 1; j < guids.size(); ++j) {
      ok &= Expect(!VdaGuidEqual(guids[i], guids[j]),
                   "all 4 entry roles must have mutually distinct GUIDs");
      ok &= Expect(std::string_view(GetRoleDeviceName(roles[i])) !=
                       std::string_view(GetRoleDeviceName(roles[j])),
                   "all 4 entry roles must have distinct EDID device names");
      ok &= Expect(std::string_view(GetRoleSerialPrefix(roles[i])) !=
                       std::string_view(GetRoleSerialPrefix(roles[j])),
                   "all 4 entry roles must have distinct EDID serial numbers");
    }
  }
  return ok;
}

bool TestBackendSelectionAndPolicyFallback() {
  using namespace crossdesk;
  using namespace crossdesk::vda;
  bool ok = true;

  // OS / architecture eligibility matrix.
  ok &= Expect(IsWindowsVersionEligibleForVda(10u, 0u, 18362u, true, true),
               "Win10 1903 x64 must be eligible");
  ok &= Expect(IsWindowsVersionEligibleForVda(10u, 0u, 22631u, true, true),
               "Win11 23H2 x64 must be eligible");
  ok &= Expect(IsWindowsVersionEligibleForVda(10u, 0u, 26100u, true, true),
               "Win11 24H2 x64 must be eligible");
  ok &= Expect(!IsWindowsVersionEligibleForVda(10u, 0u, 17763u, true, true),
               "Win10 1809 (< 1903) must fall back to usbmmidd");
  ok &= Expect(!IsWindowsVersionEligibleForVda(10u, 0u, 22631u, false, true),
               "x86 process on x64 OS must fall back to usbmmidd");
  ok &= Expect(!IsWindowsVersionEligibleForVda(10u, 0u, 22631u, false, false),
               "x86 OS must fall back to usbmmidd");

  // Backend selection precedence & seamless fallback.
  VirtualDisplayBackendSelectionInput in{};
  in.is_64bit_build = true;
  in.is_os_eligible_for_vda = true;
  in.vda_interface_ready = true;
  in.usbmmidd_package_available = true;
  in.usbmmidd_driver_installed = true;
  ok &= Expect(
      SelectVirtualDisplayBackend(in) == VirtualDisplayBackendKind::kCrossDeckVda,
      "x64 Win10 1903+ with VDA interface ready must prefer CrossDeckVda");

  in.vda_interface_ready = false;
  in.vda_package_available = true;
  ok &= Expect(
      SelectVirtualDisplayBackend(in) == VirtualDisplayBackendKind::kCrossDeckVda,
      "x64 Win10 1903+ with VDA package must prefer CrossDeckVda");

  in.vda_blocked_by_policy = true;
  ok &= Expect(
      SelectVirtualDisplayBackend(in) == VirtualDisplayBackendKind::kUsbmmidd,
      "WDAC/policy block must fall back seamlessly to usbmmidd");

  in.vda_blocked_by_policy = false;
  in.is_64bit_build = false;
  ok &= Expect(
      SelectVirtualDisplayBackend(in) == VirtualDisplayBackendKind::kUsbmmidd,
      "x86 build must fall back to usbmmidd");

  in.is_64bit_build = true;
  in.is_os_eligible_for_vda = false;
  ok &= Expect(
      SelectVirtualDisplayBackend(in) == VirtualDisplayBackendKind::kUsbmmidd,
      "Win10 < 1903 must fall back to usbmmidd");

  in.vda_package_available = false;
  in.usbmmidd_package_available = false;
  in.usbmmidd_driver_installed = false;
  ok &= Expect(
      SelectVirtualDisplayBackend(in) == VirtualDisplayBackendKind::kNone,
      "no available drivers must return kNone");

  // Fallback status classification.
  ok &= Expect(ShouldFallbackToUsbmmidd(CrossDeckVdaInstallStatus::kPackageMissing),
               "kPackageMissing must fall back");
  ok &= Expect(ShouldFallbackToUsbmmidd(
                   CrossDeckVdaInstallStatus::kUnsupportedOsOrArch),
               "kUnsupportedOsOrArch must fall back");
  ok &= Expect(
      ShouldFallbackToUsbmmidd(CrossDeckVdaInstallStatus::kBlockedByPolicy),
      "kBlockedByPolicy must fall back");
  ok &= Expect(ShouldFallbackToUsbmmidd(CrossDeckVdaInstallStatus::kFailed),
               "kFailed must fall back");
  ok &= Expect(!ShouldFallbackToUsbmmidd(CrossDeckVdaInstallStatus::kCertTampered),
               "kCertTampered must NOT silently fall back");
  ok &= Expect(!ShouldFallbackToUsbmmidd(CrossDeckVdaInstallStatus::kSuccess),
               "kSuccess must not fall back");

  // Policy-blocked error code & CM_PROB classifiers.
  ok &= Expect(IsPolicyBlockedInstallError(577u),
               "ERROR_INVALID_IMAGE_HASH(577) must classify as policy blocked");
  ok &= Expect(IsPolicyBlockedInstallError(1275u),
               "ERROR_DRIVER_BLOCKED(1275) must classify as policy blocked");
  ok &= Expect(IsPolicyBlockedInstallError(0x800B0109u),
               "CERT_E_UNTRUSTEDROOT must classify as policy blocked");
  ok &= Expect(IsPolicyBlockedInstallError(0x800B0004u),
               "TRUST_E_SUBJECT_NOT_TRUSTED must classify as policy blocked");
  ok &= Expect(IsPolicyBlockedInstallError(0xE0000246u),
               "ERROR_AUTHENTICODE_TRUST_NOT_ESTABLISHED must classify as blocked");
  ok &= Expect(!IsPolicyBlockedInstallError(0u),
               "ERROR_SUCCESS must not classify as policy blocked");
  ok &= Expect(!IsPolicyBlockedInstallError(2u),
               "ERROR_FILE_NOT_FOUND must not classify as policy blocked");

  ok &= Expect(IsPolicyBlockedProblemCode(52u),
               "CM_PROB_UNSIGNED_DRIVER(52) must classify as policy blocked");
  ok &= Expect(IsPolicyBlockedProblemCode(48u),
               "CM_PROB_DRIVER_BLOCKED(48) must classify as policy blocked");
  ok &= Expect(IsPolicyBlockedProblemCode(10u),
               "CM_PROB_FAILED_START(10) must classify as policy blocked");
  ok &= Expect(!IsPolicyBlockedProblemCode(0u),
               "problem 0 must not classify as policy blocked");

  // Circuit-breaker flag state.
  ClearCrossDeckVdaPolicyBlocked();
  ok &= Expect(!IsCrossDeckVdaPolicyBlocked(), "policy flag starts cleared");
  MarkCrossDeckVdaPolicyBlocked();
  ok &= Expect(IsCrossDeckVdaPolicyBlocked(), "policy flag latches on mark");
  ClearCrossDeckVdaPolicyBlocked();
  ok &= Expect(!IsCrossDeckVdaPolicyBlocked(), "policy flag clears cleanly");

  return ok;
}

bool TestInfVersionAndGpuSelection() {
  using namespace crossdesk::vda;
  bool ok = true;

  uint64_t v_old = 0u;
  uint64_t v_new = 0u;
  const std::string inf_sample =
      "; CrossDeck Virtual Display Adapter\r\n"
      "[Version]\r\n"
      "Signature=\"$Windows NT$\"\r\n"
      "DriverVer = 12/24/2026, 1.7.13.37 ; stamped\r\n";
  ok &= Expect(ParseInfDriverVersionString(inf_sample, &v_new),
               "INF DriverVer parsing failed");
  ok &= Expect(ParseDriverVersionQuad("1.7.13.36", &v_old),
               "quad version parsing failed");
  ok &= Expect(v_new > v_old, "1.7.13.37 must compare greater than 1.7.13.36");
  uint64_t v_same = 0u;
  ok &= Expect(ParseDriverVersionQuad("1.7.13.37", &v_same) && v_same == v_new,
               "equal driver version must trigger idempotent fast path");

  // Preferred hardware GPU selection must exclude WARP / Basic Render Driver.
  std::vector<GpuAdapterCandidate> gpus;
  GpuAdapterCandidate warp{};
  warp.vendor_id = 0x1414u;
  warp.dedicated_video_memory = 16ULL * 1024 * 1024 * 1024;
  warp.is_software = true;
  warp.luid = {1u, 0};
  gpus.push_back(warp);

  GpuAdapterCandidate igpu{};
  igpu.vendor_id = 0x8086u;
  igpu.dedicated_video_memory = 512ULL * 1024 * 1024;
  igpu.shared_system_memory = 8ULL * 1024 * 1024 * 1024;
  igpu.is_software = false;
  igpu.luid = {2u, 0};
  gpus.push_back(igpu);

  GpuAdapterCandidate dgpu{};
  dgpu.vendor_id = 0x10DEu;
  dgpu.dedicated_video_memory = 12ULL * 1024 * 1024 * 1024;
  dgpu.shared_system_memory = 8ULL * 1024 * 1024 * 1024;
  dgpu.is_software = false;
  dgpu.luid = {3u, 0};
  gpus.push_back(dgpu);

  ok &= Expect(SelectPreferredGpuIndex(gpus) == 2,
               "must choose highest-VRAM hardware GPU over WARP and iGPU");

  std::vector<GpuAdapterCandidate> software_only = {warp};
  ok &= Expect(SelectPreferredGpuIndex(software_only) == -1,
               "software-only adapter list must return -1");
  return ok;
}

bool TestSourceContracts() {
  const auto root = FindRepoRoot();
  if (root.empty()) {
    std::cerr << "FAIL: unable to locate repo root\n";
    return false;
  }
  bool ok = true;

  // 1. screen_capturer_dxgi.cpp MUST stay usbmmidd-only so CrossDeckVda stays
  // on native DXGI Desktop Duplication GPU zero-copy!
  const std::string dxgi_src = ReadText(
      root /
      "apps/desktop/src/platform/windows/screen_capturer/screen_capturer_dxgi.cpp");
  ok &= Expect(!dxgi_src.empty(), "failed to read screen_capturer_dxgi.cpp");
  ok &= Expect(dxgi_src.find("IsUsbmmiddDisplayDevice(output_desc.DeviceName)") !=
                   std::string::npos,
               "screen_capturer_dxgi.cpp must keep IsUsbmmiddDisplayDevice");
  ok &= Expect(dxgi_src.find("IsManagedVirtualDisplayDevice") ==
                       std::string::npos &&
                   dxgi_src.find("IsCrossDeckVda") == std::string::npos,
               "screen_capturer_dxgi.cpp must NOT include CrossDeckVda in "
               "software-cursor / WGC-WARP blacklist");

  // 2. crossdeck_vda_client.h MUST open device with GENERIC_READ | GENERIC_WRITE
  // and NEVER GENERIC_ALL.
  const std::string client_src = ReadText(
      root /
      "apps/desktop/src/platform/windows/virtual_display/crossdeck_vda_client.h");
  ok &= Expect(client_src.find("GENERIC_READ | GENERIC_WRITE") !=
                   std::string::npos,
               "crossdeck_vda_client.h must open with GENERIC_READ | GENERIC_WRITE");
  ok &= Expect(client_src.find("CreateFileW") != std::string::npos,
               "crossdeck_vda_client.h must use CreateFileW");
  ok &= Expect(client_src.find("GENERIC_ALL,") == std::string::npos,
               "crossdeck_vda_client.h must never pass GENERIC_ALL");

  // 3. Pure native Win32 installer/client contracts: dynamic System32 loading,
  // explicit WINAPI typedefs (zero auto*), no external installer subprocesses.
  const std::string installer_src = ReadText(
      root /
      "apps/desktop/src/platform/windows/virtual_display/crossdeck_vda_driver_installer.h");
  ok &= Expect(installer_src.find("LOAD_LIBRARY_SEARCH_SYSTEM32") !=
                       std::string::npos &&
                   installer_src.find("L\"Crypt32.dll\"") != std::string::npos &&
                   installer_src.find("L\"Newdev.dll\"") != std::string::npos &&
                   installer_src.find("L\"CfgMgr32.dll\"") != std::string::npos,
               "installer must dynamically load Crypt32/Newdev/CfgMgr32 from System32");
  ok &= Expect(installer_src.find("DiInstallDriverW") != std::string::npos &&
                   installer_src.find("UpdateDriverForPlugAndPlayDevicesW") !=
                       std::string::npos &&
                   installer_src.find("CM_Get_DevNode_Status") !=
                       std::string::npos &&
                   installer_src.find("CertAddEncodedCertificateToStore") !=
                       std::string::npos &&
                   installer_src.find("CertDeleteCertificateFromStore") !=
                       std::string::npos,
               "installer must use pure native Win32 setup & certificate APIs");
  ok &= Expect(installer_src.find("CreateProcess") == std::string::npos,
               "native Win32 VDA installer must not spawn external tools");
  ok &= Expect(installer_src.find("auto*") == std::string::npos &&
                   client_src.find("auto*") == std::string::npos,
               "VDA headers must never use auto* (explicit WINAPI typedefs only)");

  // 4. NSIS uninstall MUST invoke --uninstall-vda-driver BEFORE deleting
  // CrossDeck.exe and keep un.RemoveUsbmmiddDriver.
  const std::string nsi_src =
      ReadText(root / "apps/desktop/scripts/windows/nsis_script.nsi");
  const size_t pos_uninst_vda = nsi_src.find("--uninstall-vda-driver");
  const size_t pos_del_exe = nsi_src.find("Delete \"$INSTDIR\\CrossDeck.exe\"");
  const size_t pos_uninst_usb = nsi_src.find("Call un.RemoveUsbmmiddDriver");
  ok &= Expect(pos_uninst_vda != std::string::npos &&
                   pos_del_exe != std::string::npos &&
                   pos_uninst_vda < pos_del_exe,
               "NSIS must call --uninstall-vda-driver BEFORE deleting CrossDeck.exe");
  ok &= Expect(pos_uninst_usb != std::string::npos &&
                   pos_uninst_usb < pos_del_exe,
               "NSIS must retain un.RemoveUsbmmiddDriver");

  // 5. All 13 languages of WelcomeDrivers must use CrossDeck Virtual Display
  // and contain no hardcoded Amyuni name.
  const std::string lang_src =
      ReadText(root / "apps/desktop/scripts/windows/installer_languages.nsh");
  size_t welcome_count = 0u;
  size_t cursor = 0u;
  while ((cursor = lang_src.find("LangString WelcomeDrivers ", cursor)) !=
         std::string::npos) {
    size_t line_end = lang_src.find('\n', cursor);
    if (line_end == std::string::npos) line_end = lang_src.size();
    const std::string_view line(lang_src.data() + cursor, line_end - cursor);
    ok &= Expect(line.find("CrossDeck Virtual Display") != std::string_view::npos,
                 "WelcomeDrivers line missing CrossDeck Virtual Display");
    ok &= Expect(ToLowerAscii(line).find("amyuni") == std::string::npos,
                 "WelcomeDrivers line still contains Amyuni");
    ++welcome_count;
    cursor = line_end;
  }
  ok &= Expect(welcome_count == 13u,
               "expected 13 localized WelcomeDrivers entries");

  // 6. Verify canonical CrossDeckVda constants across packaging & client files.
  const std::string pkg_src =
      ReadText(root / "apps/desktop/scripts/windows/pkg.ps1");
  ok &= Expect(pkg_src.find("06FAD5BE53F60335BD89396275110B73E7A782F2") !=
                   std::string::npos,
               "pkg.ps1 must verify pinned CrossDeckVda SHA-1 thumbprint");
  ok &= Expect(pkg_src.find("CrossDeckVda.dll") != std::string::npos &&
                   pkg_src.find("CrossDeckVda.inf") != std::string::npos &&
                   pkg_src.find("CrossDeckVda.cat") != std::string::npos &&
                   pkg_src.find("CrossDeckVda.cer") != std::string::npos,
               "pkg.ps1 must validate all 4 CrossDeckVda package files");
  ok &= Expect(pkg_src.find("0x8664") != std::string::npos,
               "pkg.ps1 must verify x64 PE machine header on CrossDeckVda.dll");
  ok &= Expect(pkg_src.find("Get-AuthenticodeSignature") != std::string::npos,
               "pkg.ps1 must validate Authenticode signature on CrossDeckVda");

  // 7. Verify display_presence.h resolves SPDRP_HARDWAREID via SetupAPI (never
  // relying on adapterDevicePath string alone) and privacy_ddcci_win.h filters
  // both virtual drivers via IsManagedVirtualDisplay*.
  const std::string presence_src = ReadText(
      root /
      "apps/desktop/src/platform/windows/screen_capturer/display_presence.h");
  ok &= Expect(presence_src.find("SetupDiOpenDeviceInterfaceW") !=
                       std::string::npos &&
                   presence_src.find("SPDRP_HARDWAREID") != std::string::npos &&
                   presence_src.find("IsCrossDeckVdaTargetByPathOrHardwareIds") !=
                       std::string::npos,
               "display_presence.h must verify SPDRP_HARDWAREID via SetupAPI "
               "for ROOT#DISPLAY#000X paths");

  const std::string ddcci_src = ReadText(
      root / "apps/desktop/src/platform/windows/privacy/privacy_ddcci_win.h");
  ok &= Expect(ddcci_src.find("IsManagedVirtualDisplayTarget") !=
                       std::string::npos &&
                   ddcci_src.find("IsManagedVirtualDisplayDevice") !=
                       std::string::npos,
               "privacy_ddcci_win.h must use IsManagedVirtualDisplay*");
  ok &= Expect(ddcci_src.find("IsUsbmmiddDisplayTarget") ==
                       std::string::npos &&
                   ddcci_src.find("IsUsbmmiddDisplayDevice") ==
                       std::string::npos,
               "privacy_ddcci_win.h must not leave usbmmidd-only virtual filters");

  return ok;
}

}  // namespace

int main() {
  bool ok = true;
  ok &= TestIoctlLayoutAndProtocol();
  ok &= TestCertificateSha1Verification();
  ok &= TestPredicateIsolation();
  ok &= TestDeterministicRoleUuidIsolation();
  ok &= TestBackendSelectionAndPolicyFallback();
  ok &= TestInfVersionAndGpuSelection();
  ok &= TestSourceContracts();
  if (!ok) return 1;
  std::cout << "ALL crossdeck_vda_backend_test checks passed.\n";
  return 0;
}
