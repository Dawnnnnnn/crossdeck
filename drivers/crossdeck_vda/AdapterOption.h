#pragma once

#include <dxgi.h>
#include <wrl/client.h>

#include <algorithm>
#include <string>
#include <vector>

namespace CrossDeckVda {

inline constexpr UINT kMicrosoftSoftwareVendorId = 0x1414u;

struct GpuInfo {
  std::wstring name;
  Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
  DXGI_ADAPTER_DESC1 desc{};
};

inline bool IsSoftwareRenderAdapter(const DXGI_ADAPTER_DESC1& desc) {
  if ((desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0) {
    return true;
  }
  if (desc.VendorId == kMicrosoftSoftwareVendorId) {
    return true;
  }
  return false;
}

inline bool CompareHardwareGpus(const GpuInfo& a, const GpuInfo& b) {
  if (a.desc.DedicatedVideoMemory != b.desc.DedicatedVideoMemory) {
    return a.desc.DedicatedVideoMemory > b.desc.DedicatedVideoMemory;
  }
  if (a.desc.SharedSystemMemory != b.desc.SharedSystemMemory) {
    return a.desc.SharedSystemMemory > b.desc.SharedSystemMemory;
  }
  return a.desc.VendorId < b.desc.VendorId;
}

inline std::vector<GpuInfo> EnumerateHardwareGpus() {
  std::vector<GpuInfo> gpus;

  Microsoft::WRL::ComPtr<IDXGIFactory1> factory;
  if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) || !factory) {
    return gpus;
  }

  for (UINT idx = 0;; ++idx) {
    Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
    const HRESULT hr = factory->EnumAdapters1(idx, &adapter);
    if (FAILED(hr) || !adapter) {
      break;
    }

    DXGI_ADAPTER_DESC1 desc{};
    if (FAILED(adapter->GetDesc1(&desc))) {
      continue;
    }

    // Exclude Microsoft Basic Render Driver / WARP software adapters so
    // virtual displays render on a real hardware GPU (dGPU/iGPU) for
    // DXGI zero-copy capture and hardware encoding.
    if (IsSoftwareRenderAdapter(desc)) {
      continue;
    }

    GpuInfo info;
    info.name = desc.Description;
    info.adapter = adapter;
    info.desc = desc;
    gpus.push_back(std::move(info));
  }

  return gpus;
}

class AdapterOption {
 public:
  bool hasTargetAdapter = false;
  LUID adapterLuid{};
  std::wstring targetName;
  std::vector<GpuInfo> availableGpus;

  AdapterOption() { availableGpus = EnumerateHardwareGpus(); }

  void SelectBestHardwareGpu() {
    if (availableGpus.empty()) {
      hasTargetAdapter = false;
      adapterLuid = {};
      return;
    }

    std::sort(availableGpus.begin(), availableGpus.end(), CompareHardwareGpus);
    const GpuInfo& best = availableGpus.front();
    targetName = best.name;
    adapterLuid = best.desc.AdapterLuid;
    hasTargetAdapter = true;
  }

  LUID SelectGpuByNameOrBest(const std::wstring& adapterName) {
    if (adapterName.empty() || !FindAndSetHardwareAdapter(adapterName)) {
      SelectBestHardwareGpu();
    }
    return adapterLuid;
  }

 private:
  bool FindAndSetHardwareAdapter(const std::wstring& adapterName) {
    targetName = adapterName;
    for (const auto& gpu : availableGpus) {
      if (_wcsicmp(gpu.name.c_str(), adapterName.c_str()) == 0) {
        adapterLuid = gpu.desc.AdapterLuid;
        hasTargetAdapter = true;
        return true;
      }
    }

    adapterLuid = {};
    hasTargetAdapter = false;
    return false;
  }
};

}  // namespace CrossDeckVda
