#pragma once

#include "HcnNetworkManager.h"
#include "HcsJsonBuilder.h"
#include "A17SerialPort.h"
#include "HdvDeviceHost.h"
#include "IVmRuntimeHost.h"
#include "VirtioFsEngine.h"
#include "VirtioPciTransport.h"

#include <Windows.h>
#include <unknwn.h>
#include <computecore.h>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace openwsa::service {

class HcsVmHost final : public IVmRuntimeHost {
public:
    HcsVmHost() = default;
    ~HcsVmHost() override;

    HcsVmHost(const HcsVmHost&) = delete;
    HcsVmHost& operator=(const HcsVmHost&) = delete;

    HRESULT Initialize(const wchar_t* packageRoot, std::wstring* errorDetail = nullptr);
    void Unload() noexcept;

    uint32_t ResolvedHcsExportCount() const noexcept { return resolvedHcsCount_; }
    uint32_t ResolvedHcnExportCount() const noexcept { return hcn_.ResolvedExportCount(); }
    uint32_t ResolvedHdvExportCount() const noexcept { return hdv_.ResolvedExportCount(); }

    // IVmRuntimeHost
    VmBackendKind BackendKind() const noexcept override { return VmBackendKind::DirectHcs; }
    const wchar_t* BackendName() const noexcept override { return L"DirectHCS (computecore+computenetwork)"; }
    bool IsReady() const noexcept override { return hcsModule_ != nullptr && hcn_.IsLoaded(); }
    std::wstring PackageRoot() const override { return packageRoot_; }

    HRESULT CreateVm(
        HANDLE userToken,
        HANDLE hostProcess,
        const WslCoreCreateVmOptions* options,
        GUID* outVmId,
        WslCoreNetworkInfo* outNetworkInfo) const override;

    HRESULT TerminateVm(const GUID* vmId) const override;
    HRESULT NotifyPreferredInterfaceStateUpdated() const override;

    // Lifecycle power management for PartiallyRunning mode (0=Stopped, 1=Running, 2=Paused).
    HRESULT PauseActiveVm() const;
    HRESULT ResumeActiveVm() const;
    int GetActiveVmPowerState() const noexcept;

    // Standalone elevated/LocalSystem live boot smoke test: boots Tools\kernel + initrd
    // directly via HCS without touching wslcore.dll or mutating userdata/metadata VHDX,
    // captures real-time hvc0 serial console output, and tears down cleanly.
    HRESULT RunSmokeBoot(
        uint32_t maxWaitSeconds,
        std::wstring* capturedConsoleOut,
        std::wstring* errorDetail) const;

private:
    struct MountedVirtioFs {
        std::unique_ptr<VirtioFsEngine> engine;
        std::unique_ptr<VirtioPciTransport> transport;
    };

    struct ActiveHcsVm {
        GUID vmId{};
        std::wstring vmIdStr;
        HCS_SYSTEM systemHandle = nullptr;
        HDV_HOST hdvHost = nullptr;
        IUnknown* gpuHostComObj = nullptr;
        IUnknown* gpuHostProxyObj = nullptr;
        std::function<void()> gpuHostProxyDetach;
        std::vector<MountedVirtioFs> virtioFsDevices;
        std::wstring shmScratchDir;
        HcnEndpointInfo endpointInfo{};
        HANDLE wfpFirewallHandle = nullptr;
        bool hasEndpoint = false;
        std::vector<std::wstring> grantedFiles;
        HANDLE hvc0Pipe = INVALID_HANDLE_VALUE;
        A17SerialPort a17Control, a17Input;
        HANDLE hvc0StopEvent = nullptr;
        std::thread hvc0Thread;
        HANDLE hostProcessHandle = nullptr;
        HANDLE hostWatchStopEvent = nullptr;
        DWORD hostProcessPid = 0;
        std::thread hostWatchThread;
        std::mutex consoleMutex;
        std::string consoleCapture;
        std::atomic<bool> sawKernelInit{false};
        WslCoreVmExitCallback exitCallback = nullptr;
        void* exitCallbackContext = nullptr;
        std::atomic<bool> exitFired{false};
        std::atomic<bool> paused{false};
    };

    struct HcsApiTable {
        decltype(&HcsCreateOperation) CreateOperation = nullptr;
        decltype(&HcsCloseOperation) CloseOperation = nullptr;
        decltype(&HcsWaitForOperationResult) WaitForOperationResult = nullptr;
        decltype(&HcsCreateComputeSystem) CreateComputeSystem = nullptr;
        decltype(&HcsCreateComputeSystemInNamespace) CreateComputeSystemInNamespace = nullptr;
        decltype(&HcsOpenComputeSystem) OpenComputeSystem = nullptr;
        decltype(&HcsCloseComputeSystem) CloseComputeSystem = nullptr;
        decltype(&HcsStartComputeSystem) StartComputeSystem = nullptr;
        decltype(&HcsPauseComputeSystem) PauseComputeSystem = nullptr;
        decltype(&HcsResumeComputeSystem) ResumeComputeSystem = nullptr;
        decltype(&HcsTerminateComputeSystem) TerminateComputeSystem = nullptr;
        decltype(&HcsWaitForComputeSystemExit) WaitForComputeSystemExit = nullptr;
        decltype(&HcsModifyComputeSystem) ModifyComputeSystem = nullptr;
        decltype(&HcsSetComputeSystemCallback) SetComputeSystemCallback = nullptr;
        decltype(&HcsGrantVmAccess) GrantVmAccess = nullptr;
        decltype(&HcsRevokeVmAccess) RevokeVmAccess = nullptr;
    };

    HRESULT WaitOperation(
        HCS_OPERATION op,
        DWORD timeoutMs,
        std::wstring* resultDocOut = nullptr) const noexcept;

    HRESULT ModifySystemJson(
        HCS_SYSTEM sys,
        const std::wstring& json,
        DWORD timeoutMs,
        std::wstring* resultDocOut = nullptr,
        HANDLE identity = nullptr) const;

    HRESULT CleanupVmInstance(const std::shared_ptr<ActiveHcsVm>& vm, bool terminateSystem) const noexcept;
    void StartHvc0ConsoleReader(const std::shared_ptr<ActiveHcsVm>& vm, const std::wstring& logPath) const;
    void StopHvc0ConsoleReader(const std::shared_ptr<ActiveHcsVm>& vm) const noexcept;

    static void CALLBACK OnHcsSystemEvent(HCS_EVENT* event, void* context);
    static void FireExitCallbackOnce(ActiveHcsVm* vm) noexcept;

    HMODULE hcsModule_ = nullptr;
    HcsApiTable hcs_{};
    uint32_t resolvedHcsCount_ = 0;
    HcnNetworkManager hcn_{};
    HdvDeviceHostApi hdv_{};
    std::wstring packageRoot_;

    mutable std::mutex vmsMutex_;
    mutable std::unordered_map<std::wstring, std::shared_ptr<ActiveHcsVm>> vms_;
};

} // namespace openwsa::service
