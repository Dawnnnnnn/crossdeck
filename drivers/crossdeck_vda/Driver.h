#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_NO_STATUS
#define WIN32_NO_STATUS
#endif
#include <windows.h>
#undef WIN32_NO_STATUS
#include <winioctl.h>
#include <ntstatus.h>
#include <bugcodes.h>
#include <wudfwdm.h>
#include <wdf.h>
#include <iddcx.h>

#include <avrt.h>
#include <d3d11_2.h>
#include <dxgi1_5.h>
#include <wrl.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace Microsoft {
namespace WRL {
namespace Wrappers {

typedef HandleT<HandleTraits::HANDLENullTraits> Thread;

}  // namespace Wrappers
}  // namespace WRL
}  // namespace Microsoft

namespace CrossDeckVda {

struct VirtualMonitorMode {
  DWORD Width = 0;
  DWORD Height = 0;
  DWORD VSync = 0;  // Refresh rate in millihertz (e.g. 60000 = 60 Hz)
};

struct CommittedMonitorMode {
  bool Active = false;
  DWORD Width = 0;
  DWORD Height = 0;
  DWORD VSyncNumerator = 0;
  DWORD VSyncDenominator = 1;
  UINT WireColorSpace = 0;
  UINT WireBitsPerComponent = 0;
};

struct HardwareCursorSnapshot {
  bool Visible = false;
  bool PositionValid = false;
  INT X = 0;
  INT Y = 0;
  UINT ShapeId = 0;
  UINT PositionId = 0;
  UINT SdrWhiteLevel = 0;
  UINT Width = 0;
  UINT Height = 0;
};

struct Direct3DDevice {
  explicit Direct3DDevice(LUID adapterLuid);
  Direct3DDevice();
  HRESULT Init();

  LUID AdapterLuid{};
  Microsoft::WRL::ComPtr<IDXGIFactory5> DxgiFactory;
  Microsoft::WRL::ComPtr<IDXGIAdapter1> Adapter;
  Microsoft::WRL::ComPtr<ID3D11Device> Device;
  Microsoft::WRL::ComPtr<ID3D11DeviceContext> DeviceContext;
};

class SwapChainProcessor {
 public:
  SwapChainProcessor(IDDCX_SWAPCHAIN hSwapChain,
                     std::shared_ptr<Direct3DDevice> device,
                     HANDLE newFrameEvent);
  ~SwapChainProcessor();

  SwapChainProcessor(const SwapChainProcessor&) = delete;
  SwapChainProcessor& operator=(const SwapChainProcessor&) = delete;

 private:
  static DWORD CALLBACK RunThread(LPVOID argument);

  void Run();
  void RunCore();

  IDDCX_SWAPCHAIN m_hSwapChain = nullptr;
  std::shared_ptr<Direct3DDevice> m_Device;
  HANDLE m_hAvailableBufferEvent = nullptr;
  Microsoft::WRL::Wrappers::Thread m_hThread;
  Microsoft::WRL::Wrappers::Event m_hTerminateEvent;
};

class IndirectMonitorContext {
 public:
  UINT connectorId = 0;
  LUID adapterLuid{};
  UINT targetId = 0;
  GUID monitorGuid{};
  WDFFILEOBJECT ownerFileObject = nullptr;

  uint8_t* pEdidData = nullptr;
  VirtualMonitorMode preferredMode{};
  CommittedMonitorMode committedMode{};
  IDDCX_ADAPTER m_Adapter = nullptr;
  mutable std::mutex m_modeMutex;

  explicit IndirectMonitorContext(_In_ IDDCX_MONITOR monitor);
  virtual ~IndirectMonitorContext();

  IndirectMonitorContext(const IndirectMonitorContext&) = delete;
  IndirectMonitorContext& operator=(const IndirectMonitorContext&) = delete;

  void AssignSwapChain(IDDCX_MONITOR monitorObject,
                       IDDCX_SWAPCHAIN swapChain,
                       const LUID& renderAdapter,
                       HANDLE newFrameEvent);
  void UnassignSwapChain();
  void RecordCommittedMode(const CommittedMonitorMode& mode);
  VirtualMonitorMode GetPreferredMode() const;
  void SetPreferredMode(const VirtualMonitorMode& mode);
  NTSTATUS UpdateDynamicTargetModes(const VirtualMonitorMode& newPreferredMode);

  IDDCX_MONITOR GetMonitor() const;

 private:
  void StartHardwareCursorConsumer(IDDCX_MONITOR monitorObject);
  void StopHardwareCursorConsumer();
  void RunHardwareCursorLoop(IDDCX_MONITOR monitorObject);

  IDDCX_MONITOR m_Monitor = nullptr;
  std::unique_ptr<SwapChainProcessor> m_ProcessingThread;
  Microsoft::WRL::Wrappers::Event m_hCursorEvent;
  Microsoft::WRL::Wrappers::Event m_hCursorTerminateEvent;
  std::atomic<bool> m_cursorStop{false};
  std::thread m_cursorThread;
  mutable std::mutex m_cursorStateMutex;
  HardwareCursorSnapshot m_cursorState{};
};

class IndirectDeviceContext {
 public:
  explicit IndirectDeviceContext(_In_ WDFDEVICE wdfDevice);
  virtual ~IndirectDeviceContext();

  IndirectDeviceContext(const IndirectDeviceContext&) = delete;
  IndirectDeviceContext& operator=(const IndirectDeviceContext&) = delete;

  void InitAdapter();
  void SetRenderAdapter(const LUID& adapterLuid);
  bool IsAdapterInitialized() const;

  void CreateTestMonitor();
  NTSTATUS CreateMonitor(IndirectMonitorContext*& pMonitorContext,
                         uint8_t* edidData,
                         const GUID& containerId,
                         const VirtualMonitorMode& preferredMode,
                         UINT connectorId,
                         WDFFILEOBJECT ownerFileObject);

 protected:
  WDFDEVICE m_WdfDevice = nullptr;
  IDDCX_ADAPTER m_Adapter = nullptr;
};

}  // namespace CrossDeckVda
