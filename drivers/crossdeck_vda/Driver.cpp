/*++

CrossDeck Virtual Display Adapter Driver (CrossDeckVda)

Environment:
    User Mode, UMDF 2.25 / IddCx 1.10 (minimum required IddCx 1.4, Win10 1903+)

--*/

#include "Driver.h"

#include "AdapterOption.h"
#include "crossdeck_vda_ioctl.h"
#include "edid.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <list>
#include <mutex>
#include <new>
#include <queue>
#include <string>
#include <thread>
#include <vector>

using Microsoft::WRL::ComPtr;

struct FileObjectContext {
  bool closing;
  ULONGLONG lastActivityTickMs;
};

WDF_DECLARE_CONTEXT_TYPE(FileObjectContext);

namespace CrossDeckVda {

namespace {

struct EdidModeEntry {
  UINT connectorId = 0;
  std::array<uint8_t, kEdidSize> edid{};
  VirtualMonitorMode preferredMode{};
};

struct DepartingMonitor {
  IDDCX_MONITOR monitor = nullptr;
  UINT connectorId = 0;
};

struct PendingMonitorAdd {
  GUID guid{};
  WDFFILEOBJECT ownerFileObject = nullptr;
};

struct ImpersonatePrivilegeCheckContext {
  bool isPrivileged = false;
};

constexpr UINT kMaxAdapterSwitchRetries = 3;

std::mutex g_adapterMutex;
LUID g_preferredAdapterLuid{};
bool g_preferredAdapterChanged = false;
UINT g_adapterSwitchRetries = 0;
std::wstring g_configuredGpuName;

std::mutex g_monitorListMutex;
std::queue<UINT> g_freeConnectorSlots;
std::list<IndirectMonitorContext*> g_monitorCtxList;
std::vector<PendingMonitorAdd> g_pendingAdds;

// Strict leaf mutex: never held across any WDF or IddCx call so synchronous
// ParseMonitorDescription[2] callbacks during IddCxMonitorArrival cannot deadlock.
std::mutex g_edidLookupMutex;
std::vector<EdidModeEntry> g_edidModeTable;

std::atomic<bool> g_isHdrSupported{false};
std::atomic<bool> g_testMode{false};
std::atomic<DWORD> g_watchdogTimeout{kDefaultWatchdogTimeoutSec};
std::atomic<DWORD> g_watchdogCountdown{0};
std::atomic<bool> g_watchdogStop{false};
HANDLE g_watchdogStopEvent = nullptr;
std::thread g_watchdogThread;

DWORD g_maxVirtualMonitorCount = kDefaultMaxVirtualMonitors;
IDDCX_BITS_PER_COMPONENT g_sdrBits = IDDCX_BITS_PER_COMPONENT_8;
IDDCX_BITS_PER_COMPONENT g_hdrBits = IDDCX_BITS_PER_COMPONENT_10;

constexpr UINT kModeScaleFactors[] = {
    100u,
    50u,
    75u,
    125u,
    150u,
};

constexpr DWORD kStandardHighRefreshRatesMHz[] = {
    30000u,
    60000u,
    90000u,
    120000u,
    144000u,
    240000u,
    360000u,
};

constexpr VirtualMonitorMode kDefaultModes[] = {
    {800u, 600u, 30000u},
    {800u, 600u, 59940u},
    {800u, 600u, 60000u},
    {800u, 600u, 72000u},
    {800u, 600u, 90000u},
    {800u, 600u, 120000u},
    {800u, 600u, 144000u},
    {800u, 600u, 240000u},
    {800u, 600u, 360000u},
    {1280u, 720u, 30000u},
    {1280u, 720u, 59940u},
    {1280u, 720u, 60000u},
    {1280u, 720u, 72000u},
    {1280u, 720u, 90000u},
    {1280u, 720u, 120000u},
    {1280u, 720u, 144000u},
    {1280u, 720u, 240000u},
    {1280u, 720u, 360000u},
    {1366u, 768u, 30000u},
    {1366u, 768u, 59940u},
    {1366u, 768u, 60000u},
    {1366u, 768u, 72000u},
    {1366u, 768u, 90000u},
    {1366u, 768u, 120000u},
    {1366u, 768u, 144000u},
    {1366u, 768u, 240000u},
    {1366u, 768u, 360000u},
    {1920u, 1080u, 30000u},
    {1920u, 1080u, 59940u},
    {1920u, 1080u, 60000u},
    {1920u, 1080u, 72000u},
    {1920u, 1080u, 90000u},
    {1920u, 1080u, 120000u},
    {1920u, 1080u, 144000u},
    {1920u, 1080u, 240000u},
    {1920u, 1080u, 360000u},
    {2560u, 1440u, 30000u},
    {2560u, 1440u, 59940u},
    {2560u, 1440u, 60000u},
    {2560u, 1440u, 72000u},
    {2560u, 1440u, 90000u},
    {2560u, 1440u, 120000u},
    {2560u, 1440u, 144000u},
    {2560u, 1440u, 240000u},
    {2560u, 1440u, 360000u},
    {3840u, 2160u, 30000u},
    {3840u, 2160u, 59940u},
    {3840u, 2160u, 60000u},
    {3840u, 2160u, 72000u},
    {3840u, 2160u, 90000u},
    {3840u, 2160u, 120000u},
    {3840u, 2160u, 144000u},
    {3840u, 2160u, 240000u},
    {3840u, 2160u, 360000u},
};

inline bool AreGuidsEqual(const GUID& a, const GUID& b) {
  return std::memcmp(&a, &b, sizeof(GUID)) == 0;
}

inline bool AreLuidsEqual(const LUID& a, const LUID& b) {
  return a.LowPart == b.LowPart && a.HighPart == b.HighPart;
}

inline bool IsLuidValid(const LUID& luid) {
  return luid.LowPart != 0u || luid.HighPart != 0;
}

inline DWORD NormalizeDimension(DWORD value, DWORD minVal, DWORD maxVal) {
  DWORD clamped = std::clamp(value, minVal, maxVal);
  clamped &= ~1u;
  if (clamped < minVal) {
    clamped = minVal;
  }
  return clamped;
}

inline DWORD EffectiveVSyncKey(DWORD vsyncMHz, bool hdrSupported) {
  DWORD normalized = (vsyncMHz < 1000u) ? (vsyncMHz * 1000u) : vsyncMHz;
  normalized = std::clamp(normalized, static_cast<DWORD>(kMinRefreshMHz),
                          static_cast<DWORD>(kMaxRefreshMHz));
  if (hdrSupported) {
    return normalized;
  }
  DWORD hz = (normalized % 1000u > 500u) ? ((normalized / 1000u) + 1u)
                                         : (normalized / 1000u);
  if (hz < kMinRefreshHz) {
    hz = kMinRefreshHz;
  }
  return hz * 1000u;
}

size_t AppendUniqueMode(std::vector<VirtualMonitorMode>& modes,
                        DWORD width,
                        DWORD height,
                        DWORD vsyncMHz,
                        bool hdrSupported) {
  const DWORD clampedW = NormalizeDimension(width, kMinDisplayWidth, kMaxDisplayWidth);
  const DWORD clampedH = NormalizeDimension(height, kMinDisplayHeight, kMaxDisplayHeight);
  const DWORD normalizedVSync = std::clamp(
      (vsyncMHz < 1000u) ? (vsyncMHz * 1000u) : vsyncMHz,
      static_cast<DWORD>(kMinRefreshMHz),
      static_cast<DWORD>(kMaxRefreshMHz));
  const DWORD effectiveKey = EffectiveVSyncKey(normalizedVSync, hdrSupported);

  for (size_t i = 0; i < modes.size(); ++i) {
    if (modes[i].Width == clampedW && modes[i].Height == clampedH &&
        EffectiveVSyncKey(modes[i].VSync, hdrSupported) == effectiveKey) {
      return i;
    }
  }

  modes.push_back(VirtualMonitorMode{clampedW, clampedH, normalizedVSync});
  return modes.size() - 1;
}

void BuildMonitorModeList(const VirtualMonitorMode* pPreferredMode,
                          std::vector<VirtualMonitorMode>& outModes,
                          UINT& outPreferredIdx) {
  outModes.clear();
  outModes.reserve(std::size(kDefaultModes) + std::size(kModeScaleFactors) * 2 +
                   std::size(kStandardHighRefreshRatesMHz) + 2);

  const bool hdrSupported = g_isHdrSupported.load();
  double vsyncMultiplier = 1.0;

  if (pPreferredMode && pPreferredMode->VSync > 0u) {
    const DWORD prefVSyncRaw = (pPreferredMode->VSync < 1000u)
                                   ? (pPreferredMode->VSync * 1000u)
                                   : pPreferredMode->VSync;
    const double fVSync = static_cast<double>(prefVSyncRaw) / 1000.0;
    const double rounded = std::round(fVSync);
    if (rounded > 0.0) {
      const double ratio = fVSync / rounded;
      if (ratio > 0.99 && ratio < 1.0) {
        vsyncMultiplier = ratio;
      }
    }
  }

  for (const auto& defMode : kDefaultModes) {
    DWORD vsyncTarget = defMode.VSync;
    if (vsyncMultiplier < 1.0 && (vsyncTarget % 1000u) == 0u) {
      vsyncTarget = static_cast<DWORD>(std::llround(vsyncTarget * vsyncMultiplier));
    }
    AppendUniqueMode(outModes, defMode.Width, defMode.Height, vsyncTarget, hdrSupported);
  }

  if (pPreferredMode && pPreferredMode->Width > 0u &&
      pPreferredMode->Height > 0u && pPreferredMode->VSync > 0u) {
    const DWORD prefW =
        NormalizeDimension(pPreferredMode->Width, kMinDisplayWidth, kMaxDisplayWidth);
    const DWORD prefH =
        NormalizeDimension(pPreferredMode->Height, kMinDisplayHeight, kMaxDisplayHeight);
    const DWORD prefVSync = std::clamp(
        (pPreferredMode->VSync < 1000u) ? (pPreferredMode->VSync * 1000u)
                                        : pPreferredMode->VSync,
        static_cast<DWORD>(kMinRefreshMHz),
        static_cast<DWORD>(kMaxRefreshMHz));

    const size_t prefIdx =
        AppendUniqueMode(outModes, prefW, prefH, prefVSync, hdrSupported);
    outPreferredIdx = static_cast<UINT>(prefIdx);

    // Ensure standard refresh rates (30/60/90/120/144/240/360 Hz) are always
    // exposed for the requested custom resolution.
    for (DWORD stdRate : kStandardHighRefreshRatesMHz) {
      AppendUniqueMode(outModes, prefW, prefH, stdRate, hdrSupported);
    }

    for (UINT factor : kModeScaleFactors) {
      const DWORD scaledW = NormalizeDimension(
          static_cast<DWORD>((static_cast<uint64_t>(prefW) * factor) / 100u),
          kMinDisplayWidth, kMaxDisplayWidth);
      const DWORD scaledH = NormalizeDimension(
          static_cast<DWORD>((static_cast<uint64_t>(prefH) * factor) / 100u),
          kMinDisplayHeight, kMaxDisplayHeight);

      AppendUniqueMode(outModes, scaledW, scaledH, prefVSync, hdrSupported);
      if (prefVSync <= kMaxRefreshMHz / 2u) {
        AppendUniqueMode(outModes, scaledW, scaledH, prefVSync * 2u, hdrSupported);
      }
    }
  } else {
    outPreferredIdx = 0u;
    for (size_t i = 0; i < outModes.size(); ++i) {
      if (outModes[i].Width == 1920u && outModes[i].Height == 1080u &&
          EffectiveVSyncKey(outModes[i].VSync, hdrSupported) == 60000u) {
        outPreferredIdx = static_cast<UINT>(i);
        break;
      }
    }
  }
}

void FillSignalInfo(DISPLAYCONFIG_VIDEO_SIGNAL_INFO& mode,
                    DWORD width,
                    DWORD height,
                    DWORD vsync,
                    bool isMonitorMode) {
  mode.totalSize.cx = width;
  mode.activeSize.cx = width;
  mode.totalSize.cy = height;
  mode.activeSize.cy = height;

  mode.AdditionalSignalInfo.vSyncFreqDivider = isMonitorMode ? 0u : 1u;
  mode.AdditionalSignalInfo.videoStandard = 255u;

  DWORD normalizedVSync = (vsync < 1000u) ? (vsync * 1000u) : vsync;
  normalizedVSync = std::clamp(normalizedVSync,
                               static_cast<DWORD>(kMinRefreshMHz),
                               static_cast<DWORD>(kMaxRefreshMHz));

  DWORD numerator = normalizedVSync;
  DWORD denominator = 1000u;

  if (!g_isHdrSupported.load()) {
    numerator = (normalizedVSync % 1000u > 500u)
                    ? ((normalizedVSync / 1000u) + 1u)
                    : (normalizedVSync / 1000u);
    if (numerator < kMinRefreshHz) {
      numerator = kMinRefreshHz;
    }
    denominator = 1u;
  }

  mode.vSyncFreq.Numerator = numerator;
  mode.vSyncFreq.Denominator = denominator;
  mode.hSyncFreq.Numerator = numerator * height;
  mode.hSyncFreq.Denominator = denominator;

  mode.scanLineOrdering = DISPLAYCONFIG_SCANLINE_ORDERING_PROGRESSIVE;
  mode.pixelRate = (static_cast<UINT64>(numerator) * static_cast<UINT64>(width) *
                    static_cast<UINT64>(height)) /
                   static_cast<UINT64>(denominator);
}

IDDCX_MONITOR_MODE CreateIddCxMonitorMode(
    DWORD width,
    DWORD height,
    DWORD vsync,
    IDDCX_MONITOR_MODE_ORIGIN origin = IDDCX_MONITOR_MODE_ORIGIN_DRIVER) {
  IDDCX_MONITOR_MODE mode = {};
  mode.Size = sizeof(mode);
  mode.Origin = origin;
  FillSignalInfo(mode.MonitorVideoSignalInfo, width, height, vsync, true);
  return mode;
}

IDDCX_MONITOR_MODE2 CreateIddCxMonitorMode2(
    DWORD width,
    DWORD height,
    DWORD vsync,
    IDDCX_MONITOR_MODE_ORIGIN origin = IDDCX_MONITOR_MODE_ORIGIN_DRIVER) {
  IDDCX_MONITOR_MODE2 mode = {};
  mode.Size = sizeof(mode);
  mode.Origin = origin;
  mode.BitsPerComponent.Rgb = static_cast<IDDCX_BITS_PER_COMPONENT>(
      static_cast<UINT>(g_sdrBits) | static_cast<UINT>(g_hdrBits));
  FillSignalInfo(mode.MonitorVideoSignalInfo, width, height, vsync, true);
  return mode;
}

IDDCX_TARGET_MODE CreateIddCxTargetMode(DWORD width, DWORD height, DWORD vsync) {
  IDDCX_TARGET_MODE mode = {};
  mode.Size = sizeof(mode);
  FillSignalInfo(mode.TargetVideoSignalInfo.targetVideoSignalInfo, width, height,
                 vsync, false);
  return mode;
}

IDDCX_TARGET_MODE2 CreateIddCxTargetMode2(DWORD width, DWORD height, DWORD vsync) {
  IDDCX_TARGET_MODE2 mode = {};
  mode.Size = sizeof(mode);
  mode.BitsPerComponent.Rgb = static_cast<IDDCX_BITS_PER_COMPONENT>(
      static_cast<UINT>(g_sdrBits) | static_cast<UINT>(g_hdrBits));
  FillSignalInfo(mode.TargetVideoSignalInfo.targetVideoSignalInfo, width, height,
                 vsync, false);
  return mode;
}

void RegisterEdidLookup(UINT connectorId,
                        const uint8_t* edidData,
                        const VirtualMonitorMode& preferredMode) {
  if (!edidData) {
    return;
  }
  EdidModeEntry entry;
  entry.connectorId = connectorId;
  std::memcpy(entry.edid.data(), edidData, kEdidSize);
  entry.preferredMode = preferredMode;

  std::lock_guard<std::mutex> lock(g_edidLookupMutex);
  for (auto& existing : g_edidModeTable) {
    if (existing.connectorId == connectorId) {
      existing = entry;
      return;
    }
  }
  g_edidModeTable.push_back(entry);
}

void UpdateEdidPreferredMode(UINT connectorId,
                             const VirtualMonitorMode& preferredMode) {
  std::lock_guard<std::mutex> lock(g_edidLookupMutex);
  for (auto& existing : g_edidModeTable) {
    if (existing.connectorId == connectorId) {
      existing.preferredMode = preferredMode;
      return;
    }
  }
}

void UnregisterEdidLookup(UINT connectorId) {
  std::lock_guard<std::mutex> lock(g_edidLookupMutex);
  g_edidModeTable.erase(
      std::remove_if(g_edidModeTable.begin(), g_edidModeTable.end(),
                     [connectorId](const EdidModeEntry& entry) {
                       return entry.connectorId == connectorId;
                     }),
      g_edidModeTable.end());
}

bool LookupPreferredModeByEdid(const void* edidBytes,
                               size_t edidSize,
                               VirtualMonitorMode& outMode) {
  if (!edidBytes || edidSize != kEdidSize) {
    return false;
  }
  std::lock_guard<std::mutex> lock(g_edidLookupMutex);
  for (const auto& entry : g_edidModeTable) {
    if (std::memcmp(edidBytes, entry.edid.data(), kEdidSize) == 0) {
      if (entry.preferredMode.Width > 0u && entry.preferredMode.Height > 0u) {
        outMode = entry.preferredMode;
        return true;
      }
      return false;
    }
  }
  return false;
}

void DepartMonitorsAndRecycleSlots(const std::vector<DepartingMonitor>& departing) {
  if (departing.empty()) {
    return;
  }

  for (const auto& item : departing) {
    UnregisterEdidLookup(item.connectorId);
    if (item.monitor != nullptr) {
      IddCxMonitorDeparture(item.monitor);
    }
  }

  std::lock_guard<std::mutex> lock(g_monitorListMutex);
  for (const auto& item : departing) {
    g_freeConnectorSlots.push(item.connectorId);
  }
}

void DisconnectAllMonitors() {
  std::vector<DepartingMonitor> departing;
  {
    std::lock_guard<std::mutex> lock(g_monitorListMutex);
    if (g_monitorCtxList.empty()) {
      return;
    }
    departing.reserve(g_monitorCtxList.size());
    for (auto* ctx : g_monitorCtxList) {
      departing.push_back(DepartingMonitor{ctx->GetMonitor(), ctx->connectorId});
    }
    g_monitorCtxList.clear();
  }
  DepartMonitorsAndRecycleSlots(departing);
}

void DisconnectMonitorsByFileObject(WDFFILEOBJECT fileObject) {
  if (fileObject == nullptr) {
    return;
  }

  std::vector<DepartingMonitor> departing;
  {
    std::lock_guard<std::mutex> lock(g_monitorListMutex);
    for (auto it = g_monitorCtxList.begin(); it != g_monitorCtxList.end();) {
      auto* ctx = *it;
      if (ctx->ownerFileObject == fileObject) {
        departing.push_back(DepartingMonitor{ctx->GetMonitor(), ctx->connectorId});
        it = g_monitorCtxList.erase(it);
      } else {
        ++it;
      }
    }
  }
  DepartMonitorsAndRecycleSlots(departing);
}

bool HasActiveMonitors() {
  std::lock_guard<std::mutex> lock(g_monitorListMutex);
  return !g_monitorCtxList.empty();
}

void ErasePendingGuidLocked(const GUID& guid) {
  g_pendingAdds.erase(
      std::remove_if(g_pendingAdds.begin(), g_pendingAdds.end(),
                     [&guid](const PendingMonitorAdd& pending) {
                       return AreGuidsEqual(pending.guid, guid);
                     }),
      g_pendingAdds.end());
}

bool IsPendingGuidLocked(const GUID& guid) {
  for (const auto& pending : g_pendingAdds) {
    if (AreGuidsEqual(pending.guid, guid)) {
      return true;
    }
  }
  return false;
}

UINT CountMonitorsOwnedByFileObjectLocked(WDFFILEOBJECT fileObject) {
  if (fileObject == nullptr) {
    return 0u;
  }
  UINT count = 0u;
  for (const auto* ctx : g_monitorCtxList) {
    if (ctx != nullptr && ctx->ownerFileObject == fileObject) {
      ++count;
    }
  }
  for (const auto& pending : g_pendingAdds) {
    if (pending.ownerFileObject == fileObject) {
      ++count;
    }
  }
  return count;
}

bool HasMonitorsOwnedByOtherFileObjectLocked(WDFFILEOBJECT fileObject) {
  for (const auto* ctx : g_monitorCtxList) {
    if (ctx != nullptr && ctx->ownerFileObject != fileObject) {
      return true;
    }
  }
  for (const auto& pending : g_pendingAdds) {
    if (pending.ownerFileObject != fileObject) {
      return true;
    }
  }
  return false;
}

bool IsHardwareGpuLuid(const LUID& luid) {
  if (!IsLuidValid(luid)) {
    return false;
  }
  const std::vector<GpuInfo> gpus = EnumerateHardwareGpus();
  for (const auto& gpu : gpus) {
    if (AreLuidsEqual(gpu.desc.AdapterLuid, luid)) {
      return true;
    }
  }
  return false;
}

void ResolveInitialPreferredHardwareGpu() {
  std::wstring configuredName;
  {
    std::lock_guard<std::mutex> lock(g_adapterMutex);
    if (g_preferredAdapterChanged && IsLuidValid(g_preferredAdapterLuid)) {
      return;
    }
    configuredName = g_configuredGpuName;
  }

  AdapterOption adapterOpt;
  if (!configuredName.empty()) {
    adapterOpt.SelectGpuByNameOrBest(configuredName);
  } else {
    adapterOpt.SelectBestHardwareGpu();
  }

  if (adapterOpt.hasTargetAdapter && IsLuidValid(adapterOpt.adapterLuid)) {
    std::lock_guard<std::mutex> lock(g_adapterMutex);
    if (!g_preferredAdapterChanged) {
      g_preferredAdapterLuid = adapterOpt.adapterLuid;
      g_preferredAdapterChanged = true;
      g_adapterSwitchRetries = 0;
    }
  }
}

void LoadSettings() {
  HKEY hKey = nullptr;
  LONG lResult = RegOpenKeyExW(HKEY_LOCAL_MACHINE, kRegistrySettingsSubKeyW, 0,
                               KEY_READ | KEY_WOW64_64KEY, &hKey);
  if (lResult == ERROR_SUCCESS && hKey != nullptr) {
    wchar_t gpuName[128] = {};
    DWORD valueType = 0;
    DWORD bufferSize = sizeof(gpuName);
    lResult = RegQueryValueExW(hKey, L"gpuName", nullptr, &valueType,
                               reinterpret_cast<LPBYTE>(gpuName), &bufferSize);
    if (lResult == ERROR_SUCCESS && valueType == REG_SZ &&
        bufferSize >= sizeof(wchar_t)) {
      gpuName[ARRAYSIZE(gpuName) - 1] = L'\0';
      std::lock_guard<std::mutex> lock(g_adapterMutex);
      g_configuredGpuName = gpuName;
    }

    DWORD dwordValue = 0;
    bufferSize = sizeof(DWORD);
    lResult = RegQueryValueExW(hKey, L"testMode", nullptr, &valueType,
                               reinterpret_cast<LPBYTE>(&dwordValue), &bufferSize);
    if (lResult == ERROR_SUCCESS && valueType == REG_DWORD &&
        bufferSize == sizeof(DWORD)) {
      g_testMode.store(dwordValue != 0u);
    }

    bufferSize = sizeof(DWORD);
    lResult = RegQueryValueExW(hKey, L"watchdog", nullptr, &valueType,
                               reinterpret_cast<LPBYTE>(&dwordValue), &bufferSize);
    if (lResult == ERROR_SUCCESS && valueType == REG_DWORD &&
        bufferSize == sizeof(DWORD)) {
      g_watchdogTimeout.store(dwordValue);
    }

    bufferSize = sizeof(DWORD);
    lResult = RegQueryValueExW(hKey, L"maxMonitors", nullptr, &valueType,
                               reinterpret_cast<LPBYTE>(&dwordValue), &bufferSize);
    if (lResult == ERROR_SUCCESS && valueType == REG_DWORD &&
        bufferSize == sizeof(DWORD)) {
      g_maxVirtualMonitorCount = std::clamp(
          dwordValue, static_cast<DWORD>(1),
          static_cast<DWORD>(kMaxAllowedVirtualMonitors));
    }

    bufferSize = sizeof(DWORD);
    lResult = RegQueryValueExW(hKey, L"sdrBits", nullptr, &valueType,
                               reinterpret_cast<LPBYTE>(&dwordValue), &bufferSize);
    if (lResult == ERROR_SUCCESS && valueType == REG_DWORD &&
        bufferSize == sizeof(DWORD) && dwordValue == 10u) {
      g_sdrBits = IDDCX_BITS_PER_COMPONENT_10;
    }

    bufferSize = sizeof(DWORD);
    lResult = RegQueryValueExW(hKey, L"hdrBits", nullptr, &valueType,
                               reinterpret_cast<LPBYTE>(&dwordValue), &bufferSize);
    if (lResult == ERROR_SUCCESS && valueType == REG_DWORD &&
        bufferSize == sizeof(DWORD) && dwordValue == 12u) {
      g_hdrBits = IDDCX_BITS_PER_COMPONENT_12;
    }

    RegCloseKey(hKey);
  }

  ResolveInitialPreferredHardwareGpu();
}

void DisconnectExpiredOwnerMonitors(DWORD timeoutSeconds) {
  if (timeoutSeconds == 0u) {
    return;
  }
  const ULONGLONG nowTick = GetTickCount64();
  const ULONGLONG timeoutMs =
      static_cast<ULONGLONG>(timeoutSeconds) * 1000ULL;
  std::vector<DepartingMonitor> departing;
  {
    std::lock_guard<std::mutex> lock(g_monitorListMutex);
    for (auto it = g_monitorCtxList.begin(); it != g_monitorCtxList.end();) {
      auto* ctx = *it;
      if (ctx != nullptr && ctx->ownerFileObject != nullptr) {
        auto* fileCtx = WdfObjectGet_FileObjectContext(ctx->ownerFileObject);
        if (fileCtx != nullptr && fileCtx->lastActivityTickMs != 0ULL &&
            nowTick >= fileCtx->lastActivityTickMs &&
            (nowTick - fileCtx->lastActivityTickMs) >= timeoutMs) {
          departing.push_back(
              DepartingMonitor{ctx->GetMonitor(), ctx->connectorId});
          it = g_monitorCtxList.erase(it);
          continue;
        }
      }
      ++it;
    }
  }
  DepartMonitorsAndRecycleSlots(departing);
}

void StartWatchdog() {
  const DWORD timeout = g_watchdogTimeout.load();
  if (timeout == 0u) {
    return;
  }

  g_watchdogStop.store(false);
  g_watchdogCountdown.store(timeout);
  g_watchdogStopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);

  g_watchdogThread = std::thread([] {
    for (;;) {
      if (g_watchdogStop.load()) {
        break;
      }

      if (g_watchdogStopEvent != nullptr) {
        const DWORD waitRes = WaitForSingleObject(g_watchdogStopEvent, 1000u);
        if (waitRes == WAIT_OBJECT_0) {
          break;
        }
      } else {
        Sleep(1000u);
      }

      if (g_watchdogStop.load()) {
        break;
      }

      const DWORD currentTimeout = g_watchdogTimeout.load();
      if (currentTimeout == 0u) {
        DisconnectAllMonitors();
        break;
      }

      if (!HasActiveMonitors()) {
        continue;
      }

      DisconnectExpiredOwnerMonitors(currentTimeout);

      DWORD prev = g_watchdogCountdown.load();
      while (prev > 0u &&
             !g_watchdogCountdown.compare_exchange_weak(prev, prev - 1u)) {
      }

      if (prev == 1u) {
        DisconnectAllMonitors();
      }
    }
  });
}

void StopWatchdog() {
  g_watchdogStop.store(true);
  if (g_watchdogStopEvent != nullptr) {
    SetEvent(g_watchdogStopEvent);
  }
  if (g_watchdogThread.joinable()) {
    g_watchdogThread.join();
  }
  if (g_watchdogStopEvent != nullptr) {
    CloseHandle(g_watchdogStopEvent);
    g_watchdogStopEvent = nullptr;
  }
}

void SetHighPriority() {
  SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS);
}

}  // namespace

#pragma region Direct3DDevice

Direct3DDevice::Direct3DDevice(LUID adapterLuid) : AdapterLuid(adapterLuid) {}

Direct3DDevice::Direct3DDevice() : AdapterLuid{} {}

HRESULT Direct3DDevice::Init() {
  HRESULT hr = CreateDXGIFactory2(0, IID_PPV_ARGS(&DxgiFactory));
  if (FAILED(hr)) {
    return hr;
  }

  hr = DxgiFactory->EnumAdapterByLuid(AdapterLuid, IID_PPV_ARGS(&Adapter));
  if (FAILED(hr)) {
    return hr;
  }

  hr = D3D11CreateDevice(Adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                         D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0,
                         D3D11_SDK_VERSION, &Device, nullptr, &DeviceContext);
  if (FAILED(hr)) {
    return hr;
  }

  return S_OK;
}

#pragma endregion

#pragma region SwapChainProcessor

SwapChainProcessor::SwapChainProcessor(IDDCX_SWAPCHAIN hSwapChain,
                                       std::shared_ptr<Direct3DDevice> device,
                                       HANDLE newFrameEvent)
    : m_hSwapChain(hSwapChain),
      m_Device(std::move(device)),
      m_hAvailableBufferEvent(newFrameEvent) {
  m_hTerminateEvent.Attach(CreateEventW(nullptr, FALSE, FALSE, nullptr));
  m_hThread.Attach(CreateThread(nullptr, 0, RunThread, this, 0, nullptr));
}

SwapChainProcessor::~SwapChainProcessor() {
  if (m_hTerminateEvent.IsValid()) {
    SetEvent(m_hTerminateEvent.Get());
  }

  if (m_hThread.IsValid()) {
    WaitForSingleObject(m_hThread.Get(), INFINITE);
  }
}

DWORD CALLBACK SwapChainProcessor::RunThread(LPVOID argument) {
  reinterpret_cast<SwapChainProcessor*>(argument)->Run();
  return 0;
}

void SwapChainProcessor::Run() {
  DWORD avTask = 0;
  HANDLE avTaskHandle =
      AvSetMmThreadCharacteristicsW(L"DisplayPostProcessing", &avTask);

  RunCore();

  if (m_hSwapChain != nullptr) {
    WdfObjectDelete(reinterpret_cast<WDFOBJECT>(m_hSwapChain));
    m_hSwapChain = nullptr;
  }

  if (avTaskHandle != nullptr) {
    AvRevertMmThreadCharacteristics(avTaskHandle);
  }
}

void SwapChainProcessor::RunCore() {
  ComPtr<IDXGIDevice> dxgiDevice;
  HRESULT hr = m_Device->Device.As(&dxgiDevice);
  if (FAILED(hr)) {
    return;
  }

  IDARG_IN_SWAPCHAINSETDEVICE setDevice = {};
  setDevice.pDevice = dxgiDevice.Get();

  hr = IddCxSwapChainSetDevice(m_hSwapChain, &setDevice);
  if (FAILED(hr)) {
    return;
  }

  for (;;) {
    ComPtr<IDXGIResource> acquiredBuffer;
    IDXGIResource* pSurface = nullptr;

    if (IDD_IS_FUNCTION_AVAILABLE(IddCxSwapChainReleaseAndAcquireBuffer2)) {
      IDARG_IN_RELEASEANDACQUIREBUFFER2 bufferInArgs = {};
      bufferInArgs.Size = sizeof(bufferInArgs);
      IDARG_OUT_RELEASEANDACQUIREBUFFER2 buffer = {};
      buffer.MetaData.Size = sizeof(buffer.MetaData);
      hr = IddCxSwapChainReleaseAndAcquireBuffer2(m_hSwapChain, &bufferInArgs,
                                                  &buffer);
      pSurface = buffer.MetaData.pSurface;
    } else {
      IDARG_OUT_RELEASEANDACQUIREBUFFER buffer = {};
      buffer.MetaData.Size = sizeof(buffer.MetaData);
      hr = IddCxSwapChainReleaseAndAcquireBuffer(m_hSwapChain, &buffer);
      pSurface = buffer.MetaData.pSurface;
    }

    if (hr == E_PENDING) {
      HANDLE waitHandles[] = {
          m_hAvailableBufferEvent,
          m_hTerminateEvent.Get(),
      };
      const DWORD waitResult =
          WaitForMultipleObjects(ARRAYSIZE(waitHandles), waitHandles, FALSE, 16u);
      if (waitResult == WAIT_OBJECT_0 || waitResult == WAIT_TIMEOUT) {
        continue;
      }
      break;
    }

    if (SUCCEEDED(hr)) {
      acquiredBuffer.Attach(pSurface);
      acquiredBuffer.Reset();

      hr = IddCxSwapChainFinishedProcessingFrame(m_hSwapChain);
      if (FAILED(hr)) {
        break;
      }
    } else {
      break;
    }
  }
}

#pragma endregion

#pragma region IndirectMonitorContext

IndirectMonitorContext::IndirectMonitorContext(_In_ IDDCX_MONITOR monitor)
    : m_Monitor(monitor) {}

IndirectMonitorContext::~IndirectMonitorContext() {
  StopHardwareCursorConsumer();
  m_ProcessingThread.reset();
  {
    std::lock_guard<std::mutex> lock(g_monitorListMutex);
    auto it = std::find(g_monitorCtxList.begin(), g_monitorCtxList.end(), this);
    if (it != g_monitorCtxList.end()) {
      g_monitorCtxList.erase(it);
      g_freeConnectorSlots.push(connectorId);
    }
  }
  UnregisterEdidLookup(connectorId);
  if (pEdidData != nullptr) {
    std::free(pEdidData);
    pEdidData = nullptr;
  }
}

IDDCX_MONITOR IndirectMonitorContext::GetMonitor() const {
  return m_Monitor;
}

void IndirectMonitorContext::RecordCommittedMode(
    const CommittedMonitorMode& mode) {
  std::lock_guard<std::mutex> lock(m_modeMutex);
  committedMode = mode;
}

VirtualMonitorMode IndirectMonitorContext::GetPreferredMode() const {
  std::lock_guard<std::mutex> lock(m_modeMutex);
  return preferredMode;
}

void IndirectMonitorContext::SetPreferredMode(const VirtualMonitorMode& mode) {
  std::lock_guard<std::mutex> lock(m_modeMutex);
  preferredMode = mode;
}

NTSTATUS IndirectMonitorContext::UpdateDynamicTargetModes(
    const VirtualMonitorMode& newPreferredMode) {
  if (m_Monitor == nullptr) {
    return STATUS_DEVICE_NOT_READY;
  }

  std::vector<VirtualMonitorMode> modes;
  UINT preferredIdx = 0u;
  try {
    BuildMonitorModeList(&newPreferredMode, modes, preferredIdx);
  } catch (...) {
    return STATUS_INSUFFICIENT_RESOURCES;
  }
  if (modes.empty()) {
    return STATUS_INVALID_PARAMETER;
  }

  // Persist the updated preferred mode before notifying the OS so any
  // concurrent QueryTargetModes[2] callback sees the new mode table.
  SetPreferredMode(newPreferredMode);
  UpdateEdidPreferredMode(connectorId, newPreferredMode);

  if (g_isHdrSupported.load() &&
      IDD_IS_FUNCTION_AVAILABLE(IddCxMonitorUpdateModes2)) {
    std::vector<IDDCX_TARGET_MODE2> targetModes2;
    try {
      targetModes2.reserve(modes.size());
      for (const auto& m : modes) {
        targetModes2.push_back(
            CreateIddCxTargetMode2(m.Width, m.Height, m.VSync));
      }
    } catch (...) {
      return STATUS_INSUFFICIENT_RESOURCES;
    }

    IDARG_IN_UPDATEMODES2 updateArgs = {};
    updateArgs.Reason = IDDCX_UPDATE_REASON_OTHER;
    updateArgs.TargetModeCount = static_cast<UINT>(targetModes2.size());
    updateArgs.pTargetModes = targetModes2.data();
    return IddCxMonitorUpdateModes2(m_Monitor, &updateArgs);
  }

  std::vector<IDDCX_TARGET_MODE> targetModes;
  try {
    targetModes.reserve(modes.size());
    for (const auto& m : modes) {
      targetModes.push_back(CreateIddCxTargetMode(m.Width, m.Height, m.VSync));
    }
  } catch (...) {
    return STATUS_INSUFFICIENT_RESOURCES;
  }

  IDARG_IN_UPDATEMODES updateArgs = {};
  updateArgs.Reason = IDDCX_UPDATE_REASON_OTHER;
  updateArgs.TargetModeCount = static_cast<UINT>(targetModes.size());
  updateArgs.pTargetModes = targetModes.data();
  return IddCxMonitorUpdateModes(m_Monitor, &updateArgs);
}

void IndirectMonitorContext::StartHardwareCursorConsumer(
    IDDCX_MONITOR monitorObject) {
  StopHardwareCursorConsumer();

  HANDLE cursorEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  HANDLE terminateEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  if (cursorEvent == nullptr || terminateEvent == nullptr) {
    if (cursorEvent != nullptr) {
      CloseHandle(cursorEvent);
    }
    if (terminateEvent != nullptr) {
      CloseHandle(terminateEvent);
    }
    return;
  }
  m_hCursorEvent.Attach(cursorEvent);
  m_hCursorTerminateEvent.Attach(terminateEvent);

  // Negotiate high-DPI hardware cursor bounds (256x256 -> 128x128 -> 64x64)
  // with full alpha & XOR cursor support; HDR brightness is queried via
  // IddCxMonitorQueryHardwareCursor3 in the consumer thread.
  constexpr UINT kCursorSizes[] = {256u, 128u, 64u};
  NTSTATUS status = STATUS_UNSUCCESSFUL;
  for (UINT dim : kCursorSizes) {
    IDDCX_CURSOR_CAPS cursorInfo = {};
    cursorInfo.Size = sizeof(cursorInfo);
    cursorInfo.ColorXorCursorSupport = IDDCX_XOR_CURSOR_SUPPORT_FULL;
    cursorInfo.AlphaCursorSupport = TRUE;
    cursorInfo.MaxX = dim;
    cursorInfo.MaxY = dim;

    IDARG_IN_SETUP_HWCURSOR hwCursor = {};
    hwCursor.CursorInfo = cursorInfo;
    hwCursor.hNewCursorDataAvailable = m_hCursorEvent.Get();

    status = IddCxMonitorSetupHardwareCursor(monitorObject, &hwCursor);
    if (NT_SUCCESS(status)) {
      break;
    }
  }

  if (!NT_SUCCESS(status)) {
    m_hCursorEvent.Close();
    m_hCursorTerminateEvent.Close();
    return;
  }

  m_cursorStop.store(false, std::memory_order_release);
  try {
    m_cursorThread = std::thread(
        &IndirectMonitorContext::RunHardwareCursorLoop, this, monitorObject);
  } catch (...) {
    m_cursorStop.store(true, std::memory_order_release);
    m_hCursorEvent.Close();
    m_hCursorTerminateEvent.Close();
  }
}

void IndirectMonitorContext::StopHardwareCursorConsumer() {
  m_cursorStop.store(true, std::memory_order_release);
  if (m_hCursorTerminateEvent.IsValid()) {
    SetEvent(m_hCursorTerminateEvent.Get());
  }
  if (m_cursorThread.joinable() &&
      m_cursorThread.get_id() != std::this_thread::get_id()) {
    m_cursorThread.join();
  }
  m_hCursorEvent.Close();
  m_hCursorTerminateEvent.Close();
}

void IndirectMonitorContext::RunHardwareCursorLoop(
    IDDCX_MONITOR monitorObject) {
  constexpr size_t kInitialCursorBufferBytes = 256u * 256u * 4u;
  constexpr size_t kMaxCursorBufferBytes = 512u * 512u * 4u;
  std::vector<BYTE> shapeBuffer;
  try {
    shapeBuffer.resize(kInitialCursorBufferBytes, 0u);
  } catch (...) {
    return;
  }

  DWORD lastShapeId = 0u;
  HANDLE waitHandles[2] = {
      m_hCursorTerminateEvent.Get(),
      m_hCursorEvent.Get(),
  };

  while (!m_cursorStop.load(std::memory_order_acquire)) {
    const DWORD waitResult =
        WaitForMultipleObjects(ARRAYSIZE(waitHandles), waitHandles, FALSE,
                               INFINITE);
    if (waitResult != WAIT_OBJECT_0 + 1u ||
        m_cursorStop.load(std::memory_order_acquire)) {
      break;
    }

    for (int attempt = 0; attempt < 2; ++attempt) {
      IDARG_IN_QUERY_HWCURSOR inArgs = {};
      inArgs.LastShapeId = lastShapeId;
      inArgs.ShapeBufferSizeInBytes = static_cast<UINT>(shapeBuffer.size());
      inArgs.pShapeBuffer = shapeBuffer.data();

      HRESULT hr = E_FAIL;
      HardwareCursorSnapshot snapshot{};
      bool shapeUpdated = false;
      UINT newShapeId = lastShapeId;

      if (IDD_IS_FUNCTION_AVAILABLE(IddCxMonitorQueryHardwareCursor3)) {
        IDARG_OUT_QUERY_HWCURSOR3 outArgs = {};
        outArgs.CursorShapeInfo.Size = sizeof(outArgs.CursorShapeInfo);
        hr = IddCxMonitorQueryHardwareCursor3(monitorObject, &inArgs, &outArgs);
        if (SUCCEEDED(hr)) {
          snapshot.Visible = outArgs.IsCursorVisible != FALSE;
          snapshot.PositionValid = outArgs.PositionValid != FALSE;
          snapshot.X = outArgs.X;
          snapshot.Y = outArgs.Y;
          snapshot.PositionId = outArgs.PositionId;
          snapshot.SdrWhiteLevel = outArgs.SdrWhiteLevel;
          shapeUpdated = outArgs.IsCursorShapeUpdated != FALSE;
          newShapeId = outArgs.CursorShapeInfo.ShapeId;
          snapshot.ShapeId = newShapeId;
          snapshot.Width = outArgs.CursorShapeInfo.Width;
          snapshot.Height = outArgs.CursorShapeInfo.Height;
        }
      } else if (IDD_IS_FUNCTION_AVAILABLE(IddCxMonitorQueryHardwareCursor2)) {
        IDARG_OUT_QUERY_HWCURSOR2 outArgs = {};
        outArgs.CursorShapeInfo.Size = sizeof(outArgs.CursorShapeInfo);
        hr = IddCxMonitorQueryHardwareCursor2(monitorObject, &inArgs, &outArgs);
        if (SUCCEEDED(hr)) {
          snapshot.Visible = outArgs.IsCursorVisible != FALSE;
          snapshot.PositionValid = outArgs.PositionValid != FALSE;
          snapshot.X = outArgs.X;
          snapshot.Y = outArgs.Y;
          snapshot.PositionId = outArgs.PositionId;
          shapeUpdated = outArgs.IsCursorShapeUpdated != FALSE;
          newShapeId = outArgs.CursorShapeInfo.ShapeId;
          snapshot.ShapeId = newShapeId;
          snapshot.Width = outArgs.CursorShapeInfo.Width;
          snapshot.Height = outArgs.CursorShapeInfo.Height;
        }
      } else {
        IDARG_OUT_QUERY_HWCURSOR outArgs = {};
        outArgs.CursorShapeInfo.Size = sizeof(outArgs.CursorShapeInfo);
        hr = IddCxMonitorQueryHardwareCursor(monitorObject, &inArgs, &outArgs);
        if (SUCCEEDED(hr)) {
          snapshot.Visible = outArgs.IsCursorVisible != FALSE;
          snapshot.PositionValid = snapshot.Visible;
          snapshot.X = outArgs.X;
          snapshot.Y = outArgs.Y;
          shapeUpdated = outArgs.IsCursorShapeUpdated != FALSE;
          newShapeId = outArgs.CursorShapeInfo.ShapeId;
          snapshot.ShapeId = newShapeId;
          snapshot.Width = outArgs.CursorShapeInfo.Width;
          snapshot.Height = outArgs.CursorShapeInfo.Height;
        }
      }

      if (SUCCEEDED(hr)) {
        if (shapeUpdated && newShapeId != 0u) {
          lastShapeId = newShapeId;
        }
        std::lock_guard<std::mutex> lock(m_cursorStateMutex);
        m_cursorState = snapshot;
        break;
      }

      const bool bufferTooSmall =
          (hr == static_cast<HRESULT>(STATUS_BUFFER_TOO_SMALL)) ||
          (hr == HRESULT_FROM_NT(STATUS_BUFFER_TOO_SMALL)) ||
          (hr == HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER));
      if (bufferTooSmall && shapeBuffer.size() < kMaxCursorBufferBytes) {
        try {
          shapeBuffer.resize(
              (std::min)(shapeBuffer.size() * 2u, kMaxCursorBufferBytes), 0u);
          continue;
        } catch (...) {
          return;
        }
      }

      if (hr == static_cast<HRESULT>(STATUS_GRAPHICS_PATH_NOT_IN_TOPOLOGY) ||
          hr == HRESULT_FROM_NT(STATUS_GRAPHICS_PATH_NOT_IN_TOPOLOGY)) {
        return;
      }
      break;
    }
  }
}

void IndirectMonitorContext::AssignSwapChain(IDDCX_MONITOR monitorObject,
                                             IDDCX_SWAPCHAIN swapChain,
                                             const LUID& renderAdapter,
                                             HANDLE newFrameEvent) {
  StopHardwareCursorConsumer();
  m_ProcessingThread.reset();

  auto device = std::make_shared<Direct3DDevice>(renderAdapter);
  if (FAILED(device->Init())) {
    WdfObjectDelete(swapChain);
    return;
  }

  m_ProcessingThread =
      std::make_unique<SwapChainProcessor>(swapChain, device, newFrameEvent);

  StartHardwareCursorConsumer(monitorObject);
}

void IndirectMonitorContext::UnassignSwapChain() {
  StopHardwareCursorConsumer();
  m_ProcessingThread.reset();
}

#pragma endregion

}  // namespace CrossDeckVda

struct IndirectDeviceContextWrapper {
  CrossDeckVda::IndirectDeviceContext* pContext = nullptr;

  void Cleanup() {
    delete pContext;
    pContext = nullptr;
  }
};

struct IndirectMonitorContextWrapper {
  CrossDeckVda::IndirectMonitorContext* pContext = nullptr;

  void Cleanup() {
    delete pContext;
    pContext = nullptr;
  }
};

WDF_DECLARE_CONTEXT_TYPE(IndirectDeviceContextWrapper);
WDF_DECLARE_CONTEXT_TYPE(IndirectMonitorContextWrapper);

extern "C" DRIVER_INITIALIZE DriverEntry;

EVT_WDF_DRIVER_UNLOAD CrossDeckVdaDriverUnload;
EVT_WDF_DRIVER_DEVICE_ADD CrossDeckVdaDeviceAdd;
EVT_WDF_DEVICE_D0_ENTRY CrossDeckVdaDeviceD0Entry;
EVT_WDF_FILE_CLOSE CrossDeckVdaFileClose;
EVT_WDF_FILE_CLEANUP CrossDeckVdaFileCleanup;
EVT_WDF_REQUEST_IMPERSONATE CrossDeckVdaCheckPrivilegedCallerCallback;

EVT_IDD_CX_DEVICE_IO_CONTROL CrossDeckVdaIoDeviceControl;
EVT_IDD_CX_ADAPTER_INIT_FINISHED CrossDeckVdaAdapterInitFinished;
EVT_IDD_CX_ADAPTER_COMMIT_MODES CrossDeckVdaAdapterCommitModes;

EVT_IDD_CX_PARSE_MONITOR_DESCRIPTION CrossDeckVdaParseMonitorDescription;
EVT_IDD_CX_MONITOR_GET_DEFAULT_DESCRIPTION_MODES CrossDeckVdaMonitorGetDefaultModes;
EVT_IDD_CX_MONITOR_QUERY_TARGET_MODES CrossDeckVdaMonitorQueryModes;

EVT_IDD_CX_MONITOR_ASSIGN_SWAPCHAIN CrossDeckVdaMonitorAssignSwapChain;
EVT_IDD_CX_MONITOR_UNASSIGN_SWAPCHAIN CrossDeckVdaMonitorUnassignSwapChain;

EVT_IDD_CX_ADAPTER_QUERY_TARGET_INFO CrossDeckVdaAdapterQueryTargetInfo;
EVT_IDD_CX_MONITOR_SET_DEFAULT_HDR_METADATA CrossDeckVdaMonitorSetDefaultHdrMetadata;
EVT_IDD_CX_PARSE_MONITOR_DESCRIPTION2 CrossDeckVdaParseMonitorDescription2;
EVT_IDD_CX_MONITOR_QUERY_TARGET_MODES2 CrossDeckVdaMonitorQueryModes2;
EVT_IDD_CX_ADAPTER_COMMIT_MODES2 CrossDeckVdaAdapterCommitModes2;
EVT_IDD_CX_MONITOR_SET_GAMMA_RAMP CrossDeckVdaMonitorSetGammaRamp;

namespace CrossDeckVda {

#pragma region IndirectDeviceContext

IndirectDeviceContext::IndirectDeviceContext(_In_ WDFDEVICE wdfDevice)
    : m_WdfDevice(wdfDevice), m_Adapter(nullptr) {
  std::lock_guard<std::mutex> lock(g_monitorListMutex);
  std::queue<UINT> emptyQueue;
  g_freeConnectorSlots.swap(emptyQueue);
  for (UINT i = 0; i < g_maxVirtualMonitorCount; ++i) {
    g_freeConnectorSlots.push(i);
  }
}

IndirectDeviceContext::~IndirectDeviceContext() {
  DisconnectAllMonitors();
}

bool IndirectDeviceContext::IsAdapterInitialized() const {
  return m_Adapter != nullptr;
}

void IndirectDeviceContext::InitAdapter() {
  if (m_Adapter != nullptr) {
    return;
  }

  IDDCX_ADAPTER_CAPS adapterCaps = {};
  adapterCaps.Size = sizeof(adapterCaps);

  if (IDD_IS_FUNCTION_AVAILABLE(IddCxSwapChainReleaseAndAcquireBuffer2)) {
    adapterCaps.Flags = IDDCX_ADAPTER_FLAGS_CAN_PROCESS_FP16;
  }

  adapterCaps.MaxMonitorsSupported = g_maxVirtualMonitorCount;
  adapterCaps.EndPointDiagnostics.Size = sizeof(adapterCaps.EndPointDiagnostics);
  adapterCaps.EndPointDiagnostics.GammaSupport = IDDCX_FEATURE_IMPLEMENTATION_NONE;
  adapterCaps.EndPointDiagnostics.TransmissionType =
      IDDCX_TRANSMISSION_TYPE_WIRED_OTHER;

  adapterCaps.EndPointDiagnostics.pEndPointFriendlyName =
      L"CrossDeck Virtual Display Adapter";
  adapterCaps.EndPointDiagnostics.pEndPointManufacturerName = L"CrossDeck";
  adapterCaps.EndPointDiagnostics.pEndPointModelName = L"CrossDeckVda";

  IDDCX_ENDPOINT_VERSION version = {};
  version.Size = sizeof(version);
  version.MajorVer = 1u;
  adapterCaps.EndPointDiagnostics.pFirmwareVersion = &version;
  adapterCaps.EndPointDiagnostics.pHardwareVersion = &version;

  WDF_OBJECT_ATTRIBUTES attr;
  WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, IndirectDeviceContextWrapper);

  IDARG_IN_ADAPTER_INIT adapterInit = {};
  adapterInit.WdfDevice = m_WdfDevice;
  adapterInit.pCaps = &adapterCaps;
  adapterInit.ObjectAttributes = &attr;

  IDARG_OUT_ADAPTER_INIT adapterInitOut = {};
  const NTSTATUS status = IddCxAdapterInitAsync(&adapterInit, &adapterInitOut);
  if (NT_SUCCESS(status)) {
    m_Adapter = adapterInitOut.AdapterObject;
    auto* pContext =
        WdfObjectGet_IndirectDeviceContextWrapper(adapterInitOut.AdapterObject);
    pContext->pContext = this;
  }
}

void IndirectDeviceContext::SetRenderAdapter(const LUID& adapterLuid) {
  if (m_Adapter == nullptr || !IsLuidValid(adapterLuid)) {
    return;
  }
  IDARG_IN_ADAPTERSETRENDERADAPTER inArgs{adapterLuid};
  IddCxAdapterSetRenderAdapter(m_Adapter, &inArgs);
}

NTSTATUS IndirectDeviceContext::CreateMonitor(
    IndirectMonitorContext*& pMonitorContext,
    uint8_t* edidData,
    const GUID& containerId,
    const VirtualMonitorMode& preferredMode,
    UINT connectorId,
    WDFFILEOBJECT ownerFileObject) {
  pMonitorContext = nullptr;

  if (m_Adapter == nullptr) {
    std::free(edidData);
    return STATUS_DEVICE_NOT_READY;
  }

  if (edidData == nullptr) {
    return STATUS_INSUFFICIENT_RESOURCES;
  }

  RegisterEdidLookup(connectorId, edidData, preferredMode);

  WDF_OBJECT_ATTRIBUTES attr;
  WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, IndirectMonitorContextWrapper);
  // Defer context deletion to EvtDestroyCallback so in-flight IOCTLs holding a
  // WdfObjectReference on the monitor object can never race with deletion.
  attr.EvtDestroyCallback = [](WDFOBJECT object) {
    auto* pWrapper = WdfObjectGet_IndirectMonitorContextWrapper(object);
    if (pWrapper != nullptr) {
      pWrapper->Cleanup();
    }
  };

  IDDCX_MONITOR_INFO monitorInfo = {};
  monitorInfo.Size = sizeof(monitorInfo);
  monitorInfo.MonitorType = DISPLAYCONFIG_OUTPUT_TECHNOLOGY_HDMI;
  monitorInfo.ConnectorIndex = connectorId;
  monitorInfo.MonitorDescription.Size = sizeof(monitorInfo.MonitorDescription);
  monitorInfo.MonitorDescription.Type = IDDCX_MONITOR_DESCRIPTION_TYPE_EDID;
  monitorInfo.MonitorDescription.DataSize = static_cast<UINT>(kEdidSize);
  monitorInfo.MonitorDescription.pData = edidData;
  monitorInfo.MonitorContainerId = containerId;

  IDARG_IN_MONITORCREATE monitorCreate = {};
  monitorCreate.ObjectAttributes = &attr;
  monitorCreate.pMonitorInfo = &monitorInfo;

  IDARG_OUT_MONITORCREATE monitorCreateOut = {};
  NTSTATUS status =
      IddCxMonitorCreate(m_Adapter, &monitorCreate, &monitorCreateOut);
  if (!NT_SUCCESS(status)) {
    UnregisterEdidLookup(connectorId);
    std::free(edidData);
    return status;
  }

  auto* pWrapper =
      WdfObjectGet_IndirectMonitorContextWrapper(monitorCreateOut.MonitorObject);
  pWrapper->pContext = nullptr;

  auto* createdContext =
      new (std::nothrow) IndirectMonitorContext(monitorCreateOut.MonitorObject);
  if (createdContext == nullptr) {
    UnregisterEdidLookup(connectorId);
    std::free(edidData);
    WdfObjectDelete(monitorCreateOut.MonitorObject);
    return STATUS_INSUFFICIENT_RESOURCES;
  }

  pWrapper->pContext = createdContext;
  createdContext->monitorGuid = containerId;
  createdContext->connectorId = connectorId;
  createdContext->ownerFileObject = ownerFileObject;
  createdContext->pEdidData = edidData;
  createdContext->preferredMode = preferredMode;
  createdContext->m_Adapter = m_Adapter;

  // Call IddCxMonitorArrival without holding g_monitorListMutex or
  // g_edidLookupMutex so synchronous ParseMonitorDescription[2] callbacks
  // cannot deadlock.
  IDARG_OUT_MONITORARRIVAL arrivalOut = {};
  status = IddCxMonitorArrival(monitorCreateOut.MonitorObject, &arrivalOut);
  if (!NT_SUCCESS(status)) {
    UnregisterEdidLookup(connectorId);
    WdfObjectDelete(monitorCreateOut.MonitorObject);
    return status;
  }

  createdContext->adapterLuid = arrivalOut.OsAdapterLuid;
  createdContext->targetId = arrivalOut.OsTargetId;
  pMonitorContext = createdContext;
  return STATUS_SUCCESS;
}

void IndirectDeviceContext::CreateTestMonitor() {
  UINT connectorId = 0;
  {
    std::lock_guard<std::mutex> lock(g_monitorListMutex);
    if (g_freeConnectorSlots.empty()) {
      return;
    }
    connectorId = g_freeConnectorSlots.front();
    g_freeConnectorSlots.pop();
  }

  const std::string idxStr = std::to_string(connectorId);
  const std::string serialStr = "CDKTST" + idxStr;
  const std::string dispName = "CrossDeck #" + idxStr;
  const GUID containerId = {0xCD202600u + connectorId,
                            0x4344u,
                            0x4B01u,
                            {0x91u, 0x01u, 0x02u, 0x03u, 0x04u, 0x05u, 0x06u,
                             static_cast<uint8_t>(connectorId)}};

  uint8_t* edidData =
      GenerateEdid(containerId.Data1, serialStr.c_str(), dispName.c_str());
  const VirtualMonitorMode mode{1920u, 1080u, 120000u};

  IndirectMonitorContext* pMonitorContext = nullptr;
  const NTSTATUS status = CreateMonitor(pMonitorContext, edidData, containerId,
                                        mode, connectorId, nullptr);
  if (NT_SUCCESS(status) && pMonitorContext != nullptr) {
    std::lock_guard<std::mutex> lock(g_monitorListMutex);
    g_monitorCtxList.push_back(pMonitorContext);
  } else {
    std::lock_guard<std::mutex> lock(g_monitorListMutex);
    g_freeConnectorSlots.push(connectorId);
  }
}

#pragma endregion

}  // namespace CrossDeckVda

extern "C" BOOL WINAPI DllMain(_In_ HINSTANCE hInstance,
                               _In_ DWORD dwReason,
                               _In_opt_ LPVOID lpReserved) {
  UNREFERENCED_PARAMETER(hInstance);
  UNREFERENCED_PARAMETER(dwReason);
  UNREFERENCED_PARAMETER(lpReserved);
  return TRUE;
}

_Use_decl_annotations_
extern "C" NTSTATUS DriverEntry(PDRIVER_OBJECT pDriverObject,
                                PUNICODE_STRING pRegistryPath) {
  CrossDeckVda::LoadSettings();

  WDF_DRIVER_CONFIG config;
  WDF_OBJECT_ATTRIBUTES attributes;
  WDF_OBJECT_ATTRIBUTES_INIT(&attributes);

  WDF_DRIVER_CONFIG_INIT(&config, CrossDeckVdaDeviceAdd);
  config.EvtDriverUnload = CrossDeckVdaDriverUnload;

  const NTSTATUS status =
      WdfDriverCreate(pDriverObject, pRegistryPath, &attributes, &config, WDF_NO_HANDLE);
  if (!NT_SUCCESS(status)) {
    return status;
  }

  CrossDeckVda::StartWatchdog();
  CrossDeckVda::SetHighPriority();
  return status;
}

_Use_decl_annotations_
VOID CrossDeckVdaDriverUnload(WDFDRIVER Driver) {
  UNREFERENCED_PARAMETER(Driver);
  CrossDeckVda::StopWatchdog();
  CrossDeckVda::DisconnectAllMonitors();
}

_Use_decl_annotations_
VOID CrossDeckVdaCheckPrivilegedCallerCallback(WDFREQUEST Request,
                                               PVOID Context) {
  UNREFERENCED_PARAMETER(Request);
  auto* checkCtx =
      static_cast<CrossDeckVda::ImpersonatePrivilegeCheckContext*>(Context);
  if (checkCtx == nullptr) {
    return;
  }
  checkCtx->isPrivileged = false;

  HANDLE hToken = nullptr;
  if (!OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &hToken) ||
      hToken == nullptr) {
    return;
  }

  try {
    BYTE sysSidBuf[SECURITY_MAX_SID_SIZE] = {};
    DWORD sysSidSize = static_cast<DWORD>(sizeof(sysSidBuf));
    const bool hasSysSid =
        CreateWellKnownSid(WinLocalSystemSid, nullptr, sysSidBuf, &sysSidSize) !=
        FALSE;

    if (hasSysSid) {
      DWORD needed = 0;
      GetTokenInformation(hToken, TokenUser, nullptr, 0, &needed);
      if (needed > 0u) {
        std::vector<BYTE> userBuf(needed);
        if (GetTokenInformation(hToken, TokenUser, userBuf.data(), needed,
                                &needed) != FALSE) {
          const auto* userInfo =
              reinterpret_cast<const TOKEN_USER*>(userBuf.data());
          if (userInfo->User.Sid != nullptr &&
              EqualSid(userInfo->User.Sid, sysSidBuf) != FALSE) {
            checkCtx->isPrivileged = true;
          }
        }
      }
    }

    if (!checkCtx->isPrivileged) {
      BYTE adminSidBuf[SECURITY_MAX_SID_SIZE] = {};
      DWORD adminSidSize = static_cast<DWORD>(sizeof(adminSidBuf));
      if (CreateWellKnownSid(WinBuiltinAdministratorsSid, nullptr, adminSidBuf,
                             &adminSidSize) != FALSE) {
        DWORD needed = 0;
        GetTokenInformation(hToken, TokenGroups, nullptr, 0, &needed);
        if (needed > 0u) {
          std::vector<BYTE> grpBuf(needed);
          if (GetTokenInformation(hToken, TokenGroups, grpBuf.data(), needed,
                                  &needed) != FALSE) {
            const auto* groups =
                reinterpret_cast<const TOKEN_GROUPS*>(grpBuf.data());
            for (DWORD i = 0; i < groups->GroupCount; ++i) {
              const SID_AND_ATTRIBUTES& entry = groups->Groups[i];
              const bool enabled =
                  (entry.Attributes & SE_GROUP_ENABLED) != 0u &&
                  (entry.Attributes & SE_GROUP_USE_FOR_DENY_ONLY) == 0u;
              if (enabled && entry.Sid != nullptr &&
                  EqualSid(entry.Sid, adminSidBuf) != FALSE) {
                checkCtx->isPrivileged = true;
                break;
              }
            }
          }
        }
      }
    }
  } catch (...) {
    checkCtx->isPrivileged = false;
  }

  CloseHandle(hToken);
}

static bool IsRequestFromSystemOrAdmin(WDFREQUEST Request) {
  CrossDeckVda::ImpersonatePrivilegeCheckContext ctx{};
  const NTSTATUS status = WdfRequestImpersonate(
      Request, SecurityIdentification,
      CrossDeckVdaCheckPrivilegedCallerCallback, &ctx);
  return NT_SUCCESS(status) && ctx.isPrivileged;
}

static void MarkFileObjectClosingAndDisconnect(WDFFILEOBJECT FileObject) {
  if (FileObject == nullptr) {
    return;
  }
  {
    std::lock_guard<std::mutex> lock(CrossDeckVda::g_monitorListMutex);
    auto* fileCtx = WdfObjectGet_FileObjectContext(FileObject);
    if (fileCtx != nullptr) {
      fileCtx->closing = true;
    }
  }
  CrossDeckVda::DisconnectMonitorsByFileObject(FileObject);
}

_Use_decl_annotations_
VOID CrossDeckVdaFileCleanup(WDFFILEOBJECT FileObject) {
  MarkFileObjectClosingAndDisconnect(FileObject);
}

_Use_decl_annotations_
VOID CrossDeckVdaFileClose(WDFFILEOBJECT FileObject) {
  MarkFileObjectClosingAndDisconnect(FileObject);
}

_Use_decl_annotations_
NTSTATUS CrossDeckVdaDeviceAdd(WDFDRIVER Driver, PWDFDEVICE_INIT pDeviceInit) {
  UNREFERENCED_PARAMETER(Driver);

  WDF_PNPPOWER_EVENT_CALLBACKS pnpPowerCallbacks;
  WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnpPowerCallbacks);
  pnpPowerCallbacks.EvtDeviceD0Entry = CrossDeckVdaDeviceD0Entry;
  WdfDeviceInitSetPnpPowerEventCallbacks(pDeviceInit, &pnpPowerCallbacks);

  IDD_CX_CLIENT_CONFIG iddConfig;
  IDD_CX_CLIENT_CONFIG_INIT(&iddConfig);

  iddConfig.EvtIddCxDeviceIoControl = CrossDeckVdaIoDeviceControl;
  iddConfig.EvtIddCxAdapterInitFinished = CrossDeckVdaAdapterInitFinished;
  iddConfig.EvtIddCxMonitorGetDefaultDescriptionModes =
      CrossDeckVdaMonitorGetDefaultModes;
  iddConfig.EvtIddCxMonitorAssignSwapChain = CrossDeckVdaMonitorAssignSwapChain;
  iddConfig.EvtIddCxMonitorUnassignSwapChain = CrossDeckVdaMonitorUnassignSwapChain;

  if (IDD_IS_FIELD_AVAILABLE(IDD_CX_CLIENT_CONFIG,
                             EvtIddCxAdapterQueryTargetInfo)) {
    CrossDeckVda::g_isHdrSupported.store(true);
    iddConfig.EvtIddCxAdapterQueryTargetInfo = CrossDeckVdaAdapterQueryTargetInfo;
    iddConfig.EvtIddCxMonitorSetDefaultHdrMetaData =
        CrossDeckVdaMonitorSetDefaultHdrMetadata;
    iddConfig.EvtIddCxParseMonitorDescription2 =
        CrossDeckVdaParseMonitorDescription2;
    iddConfig.EvtIddCxMonitorQueryTargetModes2 = CrossDeckVdaMonitorQueryModes2;
    iddConfig.EvtIddCxAdapterCommitModes2 = CrossDeckVdaAdapterCommitModes2;
    iddConfig.EvtIddCxMonitorSetGammaRamp = CrossDeckVdaMonitorSetGammaRamp;
  } else {
    CrossDeckVda::g_isHdrSupported.store(false);
    iddConfig.EvtIddCxParseMonitorDescription =
        CrossDeckVdaParseMonitorDescription;
    iddConfig.EvtIddCxMonitorQueryTargetModes = CrossDeckVdaMonitorQueryModes;
    iddConfig.EvtIddCxAdapterCommitModes = CrossDeckVdaAdapterCommitModes;
  }

  NTSTATUS status = IddCxDeviceInitConfig(pDeviceInit, &iddConfig);
  if (!NT_SUCCESS(status)) {
    return status;
  }

  WDF_OBJECT_ATTRIBUTES fileObjAttr;
  WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&fileObjAttr, FileObjectContext);

  WDF_FILEOBJECT_CONFIG fileConfig;
  WDF_FILEOBJECT_CONFIG_INIT(&fileConfig, WDF_NO_EVENT_CALLBACK,
                             CrossDeckVdaFileClose, CrossDeckVdaFileCleanup);
  fileConfig.FileObjectClass = static_cast<WDF_FILEOBJECT_CLASS>(
      static_cast<ULONG>(WdfFileObjectWdfCannotUseFsContexts) |
      static_cast<ULONG>(WdfFileObjectCanBeOptional));
  WdfDeviceInitSetFileObjectConfig(pDeviceInit, &fileConfig, &fileObjAttr);

  WDF_OBJECT_ATTRIBUTES attr;
  WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, IndirectDeviceContextWrapper);
  attr.EvtCleanupCallback = [](WDFOBJECT object) {
    auto* pWrapper = WdfObjectGet_IndirectDeviceContextWrapper(object);
    if (pWrapper != nullptr) {
      pWrapper->Cleanup();
    }
  };

  WDFDEVICE device = nullptr;
  status = WdfDeviceCreate(&pDeviceInit, &attr, &device);
  if (!NT_SUCCESS(status)) {
    return status;
  }

  auto* pWrapper = WdfObjectGet_IndirectDeviceContextWrapper(device);
  pWrapper->pContext = nullptr;

  status = WdfDeviceCreateDeviceInterface(
      device, &CrossDeckVda::kInterfaceGuid, nullptr);
  if (!NT_SUCCESS(status)) {
    return status;
  }

  status = IddCxDeviceInitialize(device);
  if (!NT_SUCCESS(status)) {
    return status;
  }

  pWrapper->pContext = new (std::nothrow) CrossDeckVda::IndirectDeviceContext(device);
  if (pWrapper->pContext == nullptr) {
    return STATUS_INSUFFICIENT_RESOURCES;
  }

  return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS CrossDeckVdaDeviceD0Entry(WDFDEVICE Device,
                                   WDF_POWER_DEVICE_STATE PreviousState) {
  UNREFERENCED_PARAMETER(PreviousState);

  auto* pWrapper = WdfObjectGet_IndirectDeviceContextWrapper(Device);
  if (pWrapper != nullptr && pWrapper->pContext != nullptr) {
    pWrapper->pContext->InitAdapter();
  }
  return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS CrossDeckVdaAdapterInitFinished(
    IDDCX_ADAPTER AdapterObject,
    const IDARG_IN_ADAPTER_INIT_FINISHED* pInArgs) {
  if (NT_SUCCESS(pInArgs->AdapterInitStatus)) {
    CrossDeckVda::ResolveInitialPreferredHardwareGpu();

    LUID targetLuid{};
    bool shouldApply = false;
    {
      std::lock_guard<std::mutex> lock(CrossDeckVda::g_adapterMutex);
      if (CrossDeckVda::g_preferredAdapterChanged &&
          CrossDeckVda::IsLuidValid(CrossDeckVda::g_preferredAdapterLuid)) {
        targetLuid = CrossDeckVda::g_preferredAdapterLuid;
        shouldApply = true;
      }
    }

    if (shouldApply) {
      IDARG_IN_ADAPTERSETRENDERADAPTER inArgs{targetLuid};
      IddCxAdapterSetRenderAdapter(AdapterObject, &inArgs);
    }

    if (CrossDeckVda::g_testMode.load()) {
      auto* pDeviceContextWrapper =
          WdfObjectGet_IndirectDeviceContextWrapper(AdapterObject);
      if (pDeviceContextWrapper != nullptr &&
          pDeviceContextWrapper->pContext != nullptr) {
        pDeviceContextWrapper->pContext->CreateTestMonitor();
      }
    }
  }

  return pInArgs->AdapterInitStatus;
}

_Use_decl_annotations_
NTSTATUS CrossDeckVdaAdapterCommitModes(IDDCX_ADAPTER AdapterObject,
                                        const IDARG_IN_COMMITMODES* pInArgs) {
  UNREFERENCED_PARAMETER(AdapterObject);
  if (pInArgs != nullptr && pInArgs->pPaths != nullptr) {
    for (UINT i = 0; i < pInArgs->PathCount; ++i) {
      const IDDCX_PATH& path = pInArgs->pPaths[i];
      if (path.MonitorObject == nullptr) {
        continue;
      }
      auto* pWrapper =
          WdfObjectGet_IndirectMonitorContextWrapper(path.MonitorObject);
      if (pWrapper == nullptr || pWrapper->pContext == nullptr) {
        continue;
      }
      CrossDeckVda::CommittedMonitorMode committed{};
      committed.Active =
          (static_cast<UINT>(path.Flags) &
           static_cast<UINT>(IDDCX_PATH_FLAGS_ACTIVE)) != 0u;
      committed.Width = path.TargetVideoSignalInfo.activeSize.cx;
      committed.Height = path.TargetVideoSignalInfo.activeSize.cy;
      committed.VSyncNumerator = path.TargetVideoSignalInfo.vSyncFreq.Numerator;
      committed.VSyncDenominator =
          path.TargetVideoSignalInfo.vSyncFreq.Denominator;
      pWrapper->pContext->RecordCommittedMode(committed);
    }
  }
  return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS CrossDeckVdaAdapterCommitModes2(IDDCX_ADAPTER AdapterObject,
                                         const IDARG_IN_COMMITMODES2* pInArgs) {
  UNREFERENCED_PARAMETER(AdapterObject);
  if (pInArgs != nullptr && pInArgs->pPaths != nullptr) {
    for (UINT i = 0; i < pInArgs->PathCount; ++i) {
      const IDDCX_PATH2& path = pInArgs->pPaths[i];
      if (path.MonitorObject == nullptr) {
        continue;
      }
      auto* pWrapper =
          WdfObjectGet_IndirectMonitorContextWrapper(path.MonitorObject);
      if (pWrapper == nullptr || pWrapper->pContext == nullptr) {
        continue;
      }
      CrossDeckVda::CommittedMonitorMode committed{};
      committed.Active =
          (static_cast<UINT>(path.Flags) &
           static_cast<UINT>(IDDCX_PATH_FLAGS_ACTIVE)) != 0u;
      committed.Width = path.TargetVideoSignalInfo.activeSize.cx;
      committed.Height = path.TargetVideoSignalInfo.activeSize.cy;
      committed.VSyncNumerator = path.TargetVideoSignalInfo.vSyncFreq.Numerator;
      committed.VSyncDenominator =
          path.TargetVideoSignalInfo.vSyncFreq.Denominator;
      committed.WireColorSpace =
          static_cast<UINT>(path.WireFormatInfo.ColorSpace);
      committed.WireBitsPerComponent =
          static_cast<UINT>(path.WireFormatInfo.BitsPerComponent.Rgb);
      pWrapper->pContext->RecordCommittedMode(committed);
    }
  }
  return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS CrossDeckVdaParseMonitorDescription(
    const IDARG_IN_PARSEMONITORDESCRIPTION* pInArgs,
    IDARG_OUT_PARSEMONITORDESCRIPTION* pOutArgs) {
  if (pInArgs->MonitorDescription.DataSize != CrossDeckVda::kEdidSize) {
    return STATUS_INVALID_PARAMETER;
  }

  CrossDeckVda::VirtualMonitorMode preferredMode{};
  const bool hasPreferred = CrossDeckVda::LookupPreferredModeByEdid(
      pInArgs->MonitorDescription.pData, pInArgs->MonitorDescription.DataSize,
      preferredMode);

  std::vector<CrossDeckVda::VirtualMonitorMode> modes;
  UINT preferredIdx = 0u;
  try {
    CrossDeckVda::BuildMonitorModeList(
        hasPreferred ? &preferredMode : nullptr, modes, preferredIdx);
  } catch (...) {
    return STATUS_INSUFFICIENT_RESOURCES;
  }

  pOutArgs->MonitorModeBufferOutputCount = static_cast<UINT>(modes.size());
  pOutArgs->PreferredMonitorModeIdx = preferredIdx;

  if (pInArgs->MonitorModeBufferInputCount < pOutArgs->MonitorModeBufferOutputCount) {
    return (pInArgs->MonitorModeBufferInputCount > 0u) ? STATUS_BUFFER_TOO_SMALL
                                                       : STATUS_SUCCESS;
  }

  for (size_t i = 0; i < modes.size(); ++i) {
    pInArgs->pMonitorModes[i] = CrossDeckVda::CreateIddCxMonitorMode(
        modes[i].Width, modes[i].Height, modes[i].VSync,
        IDDCX_MONITOR_MODE_ORIGIN_MONITORDESCRIPTOR);
  }

  return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS CrossDeckVdaParseMonitorDescription2(
    const IDARG_IN_PARSEMONITORDESCRIPTION2* pInArgs,
    IDARG_OUT_PARSEMONITORDESCRIPTION* pOutArgs) {
  if (pInArgs->MonitorDescription.DataSize != CrossDeckVda::kEdidSize) {
    return STATUS_INVALID_PARAMETER;
  }

  CrossDeckVda::VirtualMonitorMode preferredMode{};
  const bool hasPreferred = CrossDeckVda::LookupPreferredModeByEdid(
      pInArgs->MonitorDescription.pData, pInArgs->MonitorDescription.DataSize,
      preferredMode);

  std::vector<CrossDeckVda::VirtualMonitorMode> modes;
  UINT preferredIdx = 0u;
  try {
    CrossDeckVda::BuildMonitorModeList(
        hasPreferred ? &preferredMode : nullptr, modes, preferredIdx);
  } catch (...) {
    return STATUS_INSUFFICIENT_RESOURCES;
  }

  pOutArgs->MonitorModeBufferOutputCount = static_cast<UINT>(modes.size());
  pOutArgs->PreferredMonitorModeIdx = preferredIdx;

  if (pInArgs->MonitorModeBufferInputCount < pOutArgs->MonitorModeBufferOutputCount) {
    return (pInArgs->MonitorModeBufferInputCount > 0u) ? STATUS_BUFFER_TOO_SMALL
                                                       : STATUS_SUCCESS;
  }

  for (size_t i = 0; i < modes.size(); ++i) {
    pInArgs->pMonitorModes[i] = CrossDeckVda::CreateIddCxMonitorMode2(
        modes[i].Width, modes[i].Height, modes[i].VSync,
        IDDCX_MONITOR_MODE_ORIGIN_MONITORDESCRIPTOR);
  }

  return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS CrossDeckVdaMonitorGetDefaultModes(
    IDDCX_MONITOR MonitorObject,
    const IDARG_IN_GETDEFAULTDESCRIPTIONMODES* pInArgs,
    IDARG_OUT_GETDEFAULTDESCRIPTIONMODES* pOutArgs) {
  UNREFERENCED_PARAMETER(MonitorObject);

  std::vector<CrossDeckVda::VirtualMonitorMode> modes;
  UINT preferredIdx = 0u;
  try {
    CrossDeckVda::BuildMonitorModeList(nullptr, modes, preferredIdx);
  } catch (...) {
    return STATUS_INSUFFICIENT_RESOURCES;
  }

  pOutArgs->DefaultMonitorModeBufferOutputCount = static_cast<UINT>(modes.size());
  pOutArgs->PreferredMonitorModeIdx = preferredIdx;

  if (pInArgs->DefaultMonitorModeBufferInputCount == 0u) {
    return STATUS_SUCCESS;
  }
  if (pInArgs->DefaultMonitorModeBufferInputCount <
      pOutArgs->DefaultMonitorModeBufferOutputCount) {
    return STATUS_BUFFER_TOO_SMALL;
  }

  for (size_t i = 0; i < modes.size(); ++i) {
    pInArgs->pDefaultMonitorModes[i] = CrossDeckVda::CreateIddCxMonitorMode(
        modes[i].Width, modes[i].Height, modes[i].VSync,
        IDDCX_MONITOR_MODE_ORIGIN_DRIVER);
  }

  return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS CrossDeckVdaMonitorQueryModes(IDDCX_MONITOR MonitorObject,
                                       const IDARG_IN_QUERYTARGETMODES* pInArgs,
                                       IDARG_OUT_QUERYTARGETMODES* pOutArgs) {
  auto* pWrapper = WdfObjectGet_IndirectMonitorContextWrapper(MonitorObject);
  CrossDeckVda::VirtualMonitorMode preferredCopy{};
  const CrossDeckVda::VirtualMonitorMode* pPreferred = nullptr;
  if (pWrapper != nullptr && pWrapper->pContext != nullptr) {
    preferredCopy = pWrapper->pContext->GetPreferredMode();
    if (preferredCopy.Width > 0u) {
      pPreferred = &preferredCopy;
    }
  }

  std::vector<CrossDeckVda::VirtualMonitorMode> modes;
  UINT preferredIdx = 0u;
  try {
    CrossDeckVda::BuildMonitorModeList(pPreferred, modes, preferredIdx);
  } catch (...) {
    return STATUS_INSUFFICIENT_RESOURCES;
  }

  pOutArgs->TargetModeBufferOutputCount = static_cast<UINT>(modes.size());
  if (pInArgs->TargetModeBufferInputCount < pOutArgs->TargetModeBufferOutputCount) {
    return (pInArgs->TargetModeBufferInputCount > 0u) ? STATUS_BUFFER_TOO_SMALL
                                                      : STATUS_SUCCESS;
  }

  for (size_t i = 0; i < modes.size(); ++i) {
    pInArgs->pTargetModes[i] = CrossDeckVda::CreateIddCxTargetMode(
        modes[i].Width, modes[i].Height, modes[i].VSync);
  }

  return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS CrossDeckVdaMonitorQueryModes2(
    IDDCX_MONITOR MonitorObject,
    const IDARG_IN_QUERYTARGETMODES2* pInArgs,
    IDARG_OUT_QUERYTARGETMODES* pOutArgs) {
  auto* pWrapper = WdfObjectGet_IndirectMonitorContextWrapper(MonitorObject);
  CrossDeckVda::VirtualMonitorMode preferredCopy{};
  const CrossDeckVda::VirtualMonitorMode* pPreferred = nullptr;
  if (pWrapper != nullptr && pWrapper->pContext != nullptr) {
    preferredCopy = pWrapper->pContext->GetPreferredMode();
    if (preferredCopy.Width > 0u) {
      pPreferred = &preferredCopy;
    }
  }

  std::vector<CrossDeckVda::VirtualMonitorMode> modes;
  UINT preferredIdx = 0u;
  try {
    CrossDeckVda::BuildMonitorModeList(pPreferred, modes, preferredIdx);
  } catch (...) {
    return STATUS_INSUFFICIENT_RESOURCES;
  }

  pOutArgs->TargetModeBufferOutputCount = static_cast<UINT>(modes.size());
  if (pInArgs->TargetModeBufferInputCount < pOutArgs->TargetModeBufferOutputCount) {
    return (pInArgs->TargetModeBufferInputCount > 0u) ? STATUS_BUFFER_TOO_SMALL
                                                      : STATUS_SUCCESS;
  }

  for (size_t i = 0; i < modes.size(); ++i) {
    pInArgs->pTargetModes[i] = CrossDeckVda::CreateIddCxTargetMode2(
        modes[i].Width, modes[i].Height, modes[i].VSync);
  }

  return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS CrossDeckVdaMonitorAssignSwapChain(IDDCX_MONITOR MonitorObject,
                                            const IDARG_IN_SETSWAPCHAIN* pInArgs) {
  auto* pWrapper = WdfObjectGet_IndirectMonitorContextWrapper(MonitorObject);
  if (pWrapper == nullptr || pWrapper->pContext == nullptr) {
    return STATUS_INVALID_DEVICE_STATE;
  }

  LUID targetLuid{};
  bool shouldAbandonForSwitch = false;
  {
    std::lock_guard<std::mutex> lock(CrossDeckVda::g_adapterMutex);
    if (CrossDeckVda::g_preferredAdapterChanged &&
        CrossDeckVda::IsLuidValid(CrossDeckVda::g_preferredAdapterLuid)) {
      if (!CrossDeckVda::AreLuidsEqual(pInArgs->RenderAdapterLuid,
                                       CrossDeckVda::g_preferredAdapterLuid)) {
        if (CrossDeckVda::g_adapterSwitchRetries <
            CrossDeckVda::kMaxAdapterSwitchRetries) {
          ++CrossDeckVda::g_adapterSwitchRetries;
          targetLuid = CrossDeckVda::g_preferredAdapterLuid;
          shouldAbandonForSwitch = true;
        } else {
          // Avoid infinite abandon loop if requested GPU is unavailable.
          CrossDeckVda::g_preferredAdapterChanged = false;
        }
      } else {
        CrossDeckVda::g_preferredAdapterChanged = false;
        CrossDeckVda::g_adapterSwitchRetries = 0;
      }
    }
  }

  if (shouldAbandonForSwitch) {
    IDARG_IN_ADAPTERSETRENDERADAPTER inArgs{targetLuid};
    IddCxAdapterSetRenderAdapter(pWrapper->pContext->m_Adapter, &inArgs);
    return STATUS_GRAPHICS_INDIRECT_DISPLAY_ABANDON_SWAPCHAIN;
  }

  pWrapper->pContext->AssignSwapChain(MonitorObject, pInArgs->hSwapChain,
                                      pInArgs->RenderAdapterLuid,
                                      pInArgs->hNextSurfaceAvailable);
  return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS CrossDeckVdaMonitorUnassignSwapChain(IDDCX_MONITOR MonitorObject) {
  auto* pWrapper = WdfObjectGet_IndirectMonitorContextWrapper(MonitorObject);
  if (pWrapper != nullptr && pWrapper->pContext != nullptr) {
    pWrapper->pContext->UnassignSwapChain();
  }
  return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS CrossDeckVdaAdapterQueryTargetInfo(
    IDDCX_ADAPTER AdapterObject,
    IDARG_IN_QUERYTARGET_INFO* pInArgs,
    IDARG_OUT_QUERYTARGET_INFO* pOutArgs) {
  UNREFERENCED_PARAMETER(AdapterObject);
  UNREFERENCED_PARAMETER(pInArgs);

  pOutArgs->TargetCaps = static_cast<IDDCX_TARGET_CAPS>(
      static_cast<UINT>(IDDCX_TARGET_CAPS_HIGH_COLOR_SPACE) |
      static_cast<UINT>(IDDCX_TARGET_CAPS_WIDE_COLOR_SPACE));
  pOutArgs->DitheringSupport.Rgb = CrossDeckVda::g_hdrBits;
  return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS CrossDeckVdaMonitorSetDefaultHdrMetadata(
    IDDCX_MONITOR MonitorObject,
    const IDARG_IN_MONITOR_SET_DEFAULT_HDR_METADATA* pInArgs) {
  UNREFERENCED_PARAMETER(MonitorObject);
  UNREFERENCED_PARAMETER(pInArgs);
  return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS CrossDeckVdaMonitorSetGammaRamp(IDDCX_MONITOR MonitorObject,
                                         const IDARG_IN_SET_GAMMARAMP* pInArgs) {
  UNREFERENCED_PARAMETER(MonitorObject);
  UNREFERENCED_PARAMETER(pInArgs);
  return STATUS_SUCCESS;
}

_Use_decl_annotations_
VOID CrossDeckVdaIoDeviceControl(WDFDEVICE Device,
                                 WDFREQUEST Request,
                                 size_t OutputBufferLength,
                                 size_t InputBufferLength,
                                 ULONG IoControlCode) {
  if (IoControlCode != IOCTL_GET_WATCHDOG) {
    CrossDeckVda::g_watchdogCountdown.store(
        CrossDeckVda::g_watchdogTimeout.load());
    WDFFILEOBJECT activityFileObject = WdfRequestGetFileObject(Request);
    if (activityFileObject != nullptr) {
      std::lock_guard<std::mutex> lock(CrossDeckVda::g_monitorListMutex);
      auto* fileCtx = WdfObjectGet_FileObjectContext(activityFileObject);
      if (fileCtx != nullptr) {
        fileCtx->lastActivityTickMs = GetTickCount64();
      }
    }
  }

  NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
  size_t bytesReturned = 0;

  switch (IoControlCode) {
    case IOCTL_ADD_VIRTUAL_DISPLAY: {
      if (InputBufferLength < sizeof(CrossDeckVda::VIRTUAL_DISPLAY_ADD_PARAMS) ||
          OutputBufferLength < sizeof(CrossDeckVda::VIRTUAL_DISPLAY_ADD_OUT)) {
        status = STATUS_BUFFER_TOO_SMALL;
        break;
      }

      CrossDeckVda::PVIRTUAL_DISPLAY_ADD_PARAMS params = nullptr;
      CrossDeckVda::PVIRTUAL_DISPLAY_ADD_OUT output = nullptr;
      status = WdfRequestRetrieveInputBuffer(
          Request, sizeof(CrossDeckVda::VIRTUAL_DISPLAY_ADD_PARAMS),
          reinterpret_cast<PVOID*>(&params), nullptr);
      if (!NT_SUCCESS(status)) {
        break;
      }

      status = WdfRequestRetrieveOutputBuffer(
          Request, sizeof(CrossDeckVda::VIRTUAL_DISPLAY_ADD_OUT),
          reinterpret_cast<PVOID*>(&output), nullptr);
      if (!NT_SUCCESS(status)) {
        break;
      }

      uint32_t refreshMHz = 0;
      if (!CrossDeckVda::ValidateVirtualDisplayParams(
              params->Width, params->Height, params->RefreshRate, refreshMHz)) {
        status = STATUS_INVALID_PARAMETER;
        break;
      }

      auto* pDeviceContextWrapper =
          WdfObjectGet_IndirectDeviceContextWrapper(Device);
      if (pDeviceContextWrapper == nullptr ||
          pDeviceContextWrapper->pContext == nullptr ||
          !pDeviceContextWrapper->pContext->IsAdapterInitialized()) {
        status = STATUS_DEVICE_NOT_READY;
        break;
      }

      WDFFILEOBJECT ownerFileObject = WdfRequestGetFileObject(Request);
      UINT reservedConnectorId = 0;
      bool alreadyExistsOwned = false;
      bool guidCollision = false;
      bool inProgressDuplicate = false;
      bool fileClosing = false;
      bool quotaExceeded = false;
      bool noFreeSlots = false;

      {
        std::lock_guard<std::mutex> lock(CrossDeckVda::g_monitorListMutex);
        if (ownerFileObject != nullptr) {
          auto* fileCtx = WdfObjectGet_FileObjectContext(ownerFileObject);
          if (fileCtx != nullptr && fileCtx->closing) {
            fileClosing = true;
          }
        }

        if (!fileClosing) {
          for (auto* ctx : CrossDeckVda::g_monitorCtxList) {
            if (CrossDeckVda::AreGuidsEqual(ctx->monitorGuid,
                                            params->MonitorGuid)) {
              if (ownerFileObject != nullptr &&
                  ctx->ownerFileObject == ownerFileObject) {
                output->AdapterLuid = ctx->adapterLuid;
                output->TargetId = ctx->targetId;
                bytesReturned = sizeof(CrossDeckVda::VIRTUAL_DISPLAY_ADD_OUT);
                alreadyExistsOwned = true;
              } else {
                guidCollision = true;
              }
              break;
            }
          }
        }

        if (!fileClosing && !alreadyExistsOwned && !guidCollision) {
          if (CrossDeckVda::IsPendingGuidLocked(params->MonitorGuid)) {
            inProgressDuplicate = true;
          } else if (ownerFileObject != nullptr &&
                     CrossDeckVda::CountMonitorsOwnedByFileObjectLocked(
                         ownerFileObject) >=
                         CrossDeckVda::kMaxMonitorsPerFileObject) {
            quotaExceeded = true;
          } else if (CrossDeckVda::g_freeConnectorSlots.empty()) {
            noFreeSlots = true;
          } else {
            reservedConnectorId = CrossDeckVda::g_freeConnectorSlots.front();
            CrossDeckVda::g_freeConnectorSlots.pop();
            CrossDeckVda::g_pendingAdds.push_back(
                CrossDeckVda::PendingMonitorAdd{params->MonitorGuid,
                                                ownerFileObject});
          }
        }
      }

      if (fileClosing) {
        status = STATUS_CANCELLED;
        break;
      }
      if (alreadyExistsOwned) {
        status = STATUS_SUCCESS;
        break;
      }
      if (guidCollision) {
        status = STATUS_OBJECT_NAME_COLLISION;
        break;
      }
      if (inProgressDuplicate) {
        status = STATUS_DEVICE_BUSY;
        break;
      }
      if (quotaExceeded || noFreeSlots) {
        status = STATUS_TOO_MANY_NODES;
        break;
      }

      uint8_t* edidData = CrossDeckVda::GenerateEdid(
          params->MonitorGuid.Data1, params->SerialNumber, params->DeviceName,
          params->Width, params->Height, refreshMHz);
      const CrossDeckVda::VirtualMonitorMode preferredMode{
          params->Width, params->Height, refreshMHz};

      CrossDeckVda::IndirectMonitorContext* pMonitorContext = nullptr;
      status = pDeviceContextWrapper->pContext->CreateMonitor(
          pMonitorContext, edidData, params->MonitorGuid, preferredMode,
          reservedConnectorId, ownerFileObject);

      std::vector<CrossDeckVda::DepartingMonitor> orphanDeparting;
      {
        std::lock_guard<std::mutex> lock(CrossDeckVda::g_monitorListMutex);
        CrossDeckVda::ErasePendingGuidLocked(params->MonitorGuid);
        bool closedDuringCreate = false;
        if (ownerFileObject != nullptr) {
          auto* fileCtx = WdfObjectGet_FileObjectContext(ownerFileObject);
          if (fileCtx != nullptr && fileCtx->closing) {
            closedDuringCreate = true;
          }
        }

        if (NT_SUCCESS(status) && pMonitorContext != nullptr) {
          if (closedDuringCreate) {
            orphanDeparting.push_back(CrossDeckVda::DepartingMonitor{
                pMonitorContext->GetMonitor(), reservedConnectorId});
            status = STATUS_CANCELLED;
          } else {
            if (ownerFileObject != nullptr) {
              auto* fileCtx = WdfObjectGet_FileObjectContext(ownerFileObject);
              if (fileCtx != nullptr) {
                fileCtx->lastActivityTickMs = GetTickCount64();
              }
            }
            CrossDeckVda::g_monitorCtxList.push_back(pMonitorContext);
            output->AdapterLuid = pMonitorContext->adapterLuid;
            output->TargetId = pMonitorContext->targetId;
            bytesReturned = sizeof(CrossDeckVda::VIRTUAL_DISPLAY_ADD_OUT);
          }
        } else {
          CrossDeckVda::g_freeConnectorSlots.push(reservedConnectorId);
        }
      }

      if (!orphanDeparting.empty()) {
        CrossDeckVda::DepartMonitorsAndRecycleSlots(orphanDeparting);
      }

      break;
    }

    case IOCTL_REMOVE_VIRTUAL_DISPLAY: {
      if (InputBufferLength < sizeof(CrossDeckVda::VIRTUAL_DISPLAY_REMOVE_PARAMS)) {
        status = STATUS_BUFFER_TOO_SMALL;
        break;
      }

      CrossDeckVda::PVIRTUAL_DISPLAY_REMOVE_PARAMS params = nullptr;
      status = WdfRequestRetrieveInputBuffer(
          Request, sizeof(CrossDeckVda::VIRTUAL_DISPLAY_REMOVE_PARAMS),
          reinterpret_cast<PVOID*>(&params), nullptr);
      if (!NT_SUCCESS(status)) {
        break;
      }

      WDFFILEOBJECT requesterFileObject = WdfRequestGetFileObject(Request);
      std::vector<CrossDeckVda::DepartingMonitor> departing;
      bool found = false;
      bool needsPrivilegeCheck = false;

      {
        std::lock_guard<std::mutex> lock(CrossDeckVda::g_monitorListMutex);
        for (auto it = CrossDeckVda::g_monitorCtxList.begin();
             it != CrossDeckVda::g_monitorCtxList.end(); ++it) {
          auto* ctx = *it;
          if (CrossDeckVda::AreGuidsEqual(ctx->monitorGuid, params->MonitorGuid)) {
            found = true;
            if (requesterFileObject != nullptr &&
                ctx->ownerFileObject == requesterFileObject) {
              departing.push_back(CrossDeckVda::DepartingMonitor{
                  ctx->GetMonitor(), ctx->connectorId});
              CrossDeckVda::g_monitorCtxList.erase(it);
            } else {
              needsPrivilegeCheck = true;
            }
            break;
          }
        }
      }

      if (!found) {
        status = STATUS_NOT_FOUND;
        break;
      }

      if (needsPrivilegeCheck) {
        if (!IsRequestFromSystemOrAdmin(Request)) {
          status = STATUS_ACCESS_DENIED;
          break;
        }
        std::lock_guard<std::mutex> lock(CrossDeckVda::g_monitorListMutex);
        for (auto it = CrossDeckVda::g_monitorCtxList.begin();
             it != CrossDeckVda::g_monitorCtxList.end(); ++it) {
          auto* ctx = *it;
          if (CrossDeckVda::AreGuidsEqual(ctx->monitorGuid, params->MonitorGuid)) {
            departing.push_back(CrossDeckVda::DepartingMonitor{
                ctx->GetMonitor(), ctx->connectorId});
            CrossDeckVda::g_monitorCtxList.erase(it);
            break;
          }
        }
      }

      if (departing.empty()) {
        status = STATUS_NOT_FOUND;
      } else {
        CrossDeckVda::DepartMonitorsAndRecycleSlots(departing);
        status = STATUS_SUCCESS;
      }
      break;
    }

    case IOCTL_SET_RENDER_ADAPTER: {
      if (InputBufferLength <
          sizeof(CrossDeckVda::VIRTUAL_DISPLAY_SET_RENDER_ADAPTER_PARAMS)) {
        status = STATUS_BUFFER_TOO_SMALL;
        break;
      }

      CrossDeckVda::PVIRTUAL_DISPLAY_SET_RENDER_ADAPTER_PARAMS params = nullptr;
      status = WdfRequestRetrieveInputBuffer(
          Request, sizeof(CrossDeckVda::VIRTUAL_DISPLAY_SET_RENDER_ADAPTER_PARAMS),
          reinterpret_cast<PVOID*>(&params), nullptr);
      if (!NT_SUCCESS(status)) {
        break;
      }

      if (!CrossDeckVda::IsHardwareGpuLuid(params->AdapterLuid)) {
        status = STATUS_INVALID_PARAMETER;
        break;
      }

      bool alreadyPreferred = false;
      {
        std::lock_guard<std::mutex> lock(CrossDeckVda::g_adapterMutex);
        if (CrossDeckVda::IsLuidValid(CrossDeckVda::g_preferredAdapterLuid) &&
            CrossDeckVda::AreLuidsEqual(CrossDeckVda::g_preferredAdapterLuid,
                                        params->AdapterLuid)) {
          alreadyPreferred = true;
        }
      }
      if (alreadyPreferred) {
        status = STATUS_SUCCESS;
        break;
      }

      WDFFILEOBJECT requesterFileObject = WdfRequestGetFileObject(Request);
      bool hasOtherOwners = false;
      {
        std::lock_guard<std::mutex> lock(CrossDeckVda::g_monitorListMutex);
        hasOtherOwners = CrossDeckVda::HasMonitorsOwnedByOtherFileObjectLocked(
            requesterFileObject);
      }
      if (hasOtherOwners && !IsRequestFromSystemOrAdmin(Request)) {
        status = STATUS_ACCESS_DENIED;
        break;
      }

      {
        std::lock_guard<std::mutex> lock(CrossDeckVda::g_adapterMutex);
        CrossDeckVda::g_preferredAdapterLuid = params->AdapterLuid;
        CrossDeckVda::g_preferredAdapterChanged = true;
        CrossDeckVda::g_adapterSwitchRetries = 0;
      }

      auto* pDeviceContextWrapper =
          WdfObjectGet_IndirectDeviceContextWrapper(Device);
      if (pDeviceContextWrapper != nullptr &&
          pDeviceContextWrapper->pContext != nullptr) {
        pDeviceContextWrapper->pContext->SetRenderAdapter(params->AdapterLuid);
      }

      status = STATUS_SUCCESS;
      break;
    }

    case IOCTL_UPDATE_VIRTUAL_DISPLAY_MODES: {
      if (InputBufferLength <
          sizeof(CrossDeckVda::VIRTUAL_DISPLAY_UPDATE_MODES_PARAMS)) {
        status = STATUS_BUFFER_TOO_SMALL;
        break;
      }

      CrossDeckVda::PVIRTUAL_DISPLAY_UPDATE_MODES_PARAMS params = nullptr;
      status = WdfRequestRetrieveInputBuffer(
          Request, sizeof(CrossDeckVda::VIRTUAL_DISPLAY_UPDATE_MODES_PARAMS),
          reinterpret_cast<PVOID*>(&params), nullptr);
      if (!NT_SUCCESS(status)) {
        break;
      }

      if (params->Flags != 0u) {
        status = STATUS_INVALID_PARAMETER;
        break;
      }

      uint32_t refreshMHz = 0;
      if (!CrossDeckVda::ValidateVirtualDisplayParams(
              params->Width, params->Height, params->RefreshRate, refreshMHz)) {
        status = STATUS_INVALID_PARAMETER;
        break;
      }

      WDFFILEOBJECT requesterFileObject = WdfRequestGetFileObject(Request);
      IDDCX_MONITOR targetMonitor = nullptr;
      CrossDeckVda::IndirectMonitorContext* targetCtx = nullptr;
      bool found = false;
      bool needsPrivilegeCheck = false;

      {
        std::lock_guard<std::mutex> lock(CrossDeckVda::g_monitorListMutex);
        for (auto* ctx : CrossDeckVda::g_monitorCtxList) {
          if (ctx != nullptr &&
              CrossDeckVda::AreGuidsEqual(ctx->monitorGuid,
                                          params->MonitorGuid)) {
            found = true;
            if (requesterFileObject != nullptr &&
                ctx->ownerFileObject == requesterFileObject) {
              targetMonitor = ctx->GetMonitor();
              targetCtx = ctx;
              if (targetMonitor != nullptr) {
                WdfObjectReference(reinterpret_cast<WDFOBJECT>(targetMonitor));
              }
            } else {
              needsPrivilegeCheck = true;
            }
            break;
          }
        }
      }

      if (!found) {
        status = STATUS_NOT_FOUND;
        break;
      }

      if (needsPrivilegeCheck) {
        if (!IsRequestFromSystemOrAdmin(Request)) {
          status = STATUS_ACCESS_DENIED;
          break;
        }
        std::lock_guard<std::mutex> lock(CrossDeckVda::g_monitorListMutex);
        for (auto* ctx : CrossDeckVda::g_monitorCtxList) {
          if (ctx != nullptr &&
              CrossDeckVda::AreGuidsEqual(ctx->monitorGuid,
                                          params->MonitorGuid)) {
            targetMonitor = ctx->GetMonitor();
            targetCtx = ctx;
            if (targetMonitor != nullptr) {
              WdfObjectReference(reinterpret_cast<WDFOBJECT>(targetMonitor));
            }
            break;
          }
        }
      }

      if (targetMonitor == nullptr || targetCtx == nullptr) {
        if (targetMonitor != nullptr) {
          WdfObjectDereference(reinterpret_cast<WDFOBJECT>(targetMonitor));
        }
        status = STATUS_NOT_FOUND;
        break;
      }

      const CrossDeckVda::VirtualMonitorMode updatedMode{
          params->Width, params->Height, refreshMHz};
      status = targetCtx->UpdateDynamicTargetModes(updatedMode);
      WdfObjectDereference(reinterpret_cast<WDFOBJECT>(targetMonitor));
      bytesReturned = 0;
      break;
    }

    case IOCTL_GET_WATCHDOG: {
      if (OutputBufferLength < sizeof(CrossDeckVda::VIRTUAL_DISPLAY_GET_WATCHDOG_OUT)) {
        status = STATUS_BUFFER_TOO_SMALL;
        break;
      }

      CrossDeckVda::PVIRTUAL_DISPLAY_GET_WATCHDOG_OUT output = nullptr;
      status = WdfRequestRetrieveOutputBuffer(
          Request, sizeof(CrossDeckVda::VIRTUAL_DISPLAY_GET_WATCHDOG_OUT),
          reinterpret_cast<PVOID*>(&output), nullptr);
      if (!NT_SUCCESS(status)) {
        break;
      }

      output->Timeout = CrossDeckVda::g_watchdogTimeout.load();
      output->Countdown = CrossDeckVda::g_watchdogCountdown.load();
      bytesReturned = sizeof(CrossDeckVda::VIRTUAL_DISPLAY_GET_WATCHDOG_OUT);
      status = STATUS_SUCCESS;
      break;
    }

    case IOCTL_DRIVER_PING: {
      status = STATUS_SUCCESS;
      bytesReturned = 0;
      break;
    }

    case IOCTL_GET_PROTOCOL_VERSION: {
      if (OutputBufferLength <
          sizeof(CrossDeckVda::VIRTUAL_DISPLAY_GET_PROTOCOL_VERSION_OUT)) {
        status = STATUS_BUFFER_TOO_SMALL;
        break;
      }

      CrossDeckVda::PVIRTUAL_DISPLAY_GET_PROTOCOL_VERSION_OUT output = nullptr;
      status = WdfRequestRetrieveOutputBuffer(
          Request, sizeof(CrossDeckVda::VIRTUAL_DISPLAY_GET_PROTOCOL_VERSION_OUT),
          reinterpret_cast<PVOID*>(&output), nullptr);
      if (!NT_SUCCESS(status)) {
        break;
      }

      output->Version = CrossDeckVda::kProtocolVersion;
      bytesReturned =
          sizeof(CrossDeckVda::VIRTUAL_DISPLAY_GET_PROTOCOL_VERSION_OUT);
      status = STATUS_SUCCESS;
      break;
    }

    default:
      status = STATUS_INVALID_DEVICE_REQUEST;
      break;
  }

  WdfRequestCompleteWithInformation(Request, status, bytesReturned);
}
