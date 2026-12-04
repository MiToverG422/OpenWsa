#pragma once
#include "A17SerialBroker.h"

#include "AppsSyncHost.h"
#include "HostBluetoothBridge.h"
#include "HostWifiBridge.h"
#include "HvSocketProxy.h"
#include "RcmServer.h"
#include "VirtioFsHostClient.h"
#include "VirtioGpuDevice.h"
#include "../Common/ClientLog.h"
#include "../Common/IDisplaySink.h"
#include "../Common/IVmSessionControl.h"
#include "../DeviceHost/VirtualDisplayManager.h"
#include "../Service/WsaServiceInterfaces.h"

#include <Windows.h>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

namespace openwsa::client {

struct ClientVmConfig {
    uint64_t memorySizeBytes = 0; // 0 => wslcore default (50% host RAM)
    uint32_t fstabVersion = 1;
    uint32_t lcdDensity = 240;
    uint16_t adbPort = kDefaultHostAdbPort;
    bool developerModeEnabled = true;
    bool localNetworkAccessEnabled = true;
    bool optionalDiagnosticDataEnabled = false;
    bool saveOptionalDiagnosticData = false;
    bool showBootSplash = true;
    bool fixedFocusMode = false;
    std::wstring displayName = L"OpenWsa";
    std::wstring diagnosticsPath;
    std::wstring userdataVhdxPath;
    std::wstring metadataVhdxPath;
    std::wstring sharedTmpPath;
    std::wstring windowsUserPath;
    std::wstring sharedAnrPath;
    std::wstring sharedTombstonePath;
};

class VmHostSession final : public IVmSessionControl {
public:
    using ExitCallback = std::function<void()>;
    using GpuReadyCallback = std::function<void(ID3D11Device5*, ID3D11DeviceContext4*, uint32_t, uint32_t)>;
    using GpuStoppingCallback = std::function<void()>;

    VmHostSession() = default;
    ~VmHostSession() override;

    VmHostSession(const VmHostSession&) = delete;
    VmHostSession& operator=(const VmHostSession&) = delete;

    static ClientVmConfig LoadConfigFromEnvironment();

    void SetDisplaySink(
        IDisplaySink* sink,
        GpuReadyCallback onGpuReady = nullptr,
        GpuStoppingCallback onGpuStopping = nullptr) noexcept {
        displaySink_ = sink;
        onGpuReady_ = std::move(onGpuReady);
        onGpuStopping_ = std::move(onGpuStopping);
    }

    HRESULT Start(const ClientVmConfig& cfg, ExitCallback onExited = nullptr) noexcept;
    HRESULT StartSessionFromEnv(bool showBootSplash, void (*onExited)()) noexcept override;
    HRESULT Shutdown() noexcept override;
    HRESULT RestartSessionFromEnv(void (*onExited)()) noexcept override;
    bool ApplyDeveloperMode(bool enabled) noexcept override;
    void SetFixedFocusMode(bool independent) noexcept override;
    void LaunchUri(const std::wstring& uriOrPkg) noexcept override;
    bool HotplugDisplay(uint64_t displayId, uint32_t width, uint32_t height, uint32_t androidDpi, bool connected) noexcept {
        return rcmServer_.SendHotplugDisplay(displayId, width, height, androidDpi, connected);
    }

    bool IsRunning() const noexcept override { return running_.load(std::memory_order_acquire); }
    bool IsStarting() const noexcept { return starting_.load(std::memory_order_acquire); }
    GUID VmId() const noexcept;
    std::wstring GuestIp() const noexcept;
    std::wstring HostIp() const noexcept;
    bool IsAdbProxyRunning() const noexcept { return adbProxy_.IsRunning(); }
    bool IsBluetoothBridgeRunning() const noexcept { return btBridge_.IsRunning(); }
    bool IsWifiBridgeRunning() const noexcept { return wifiBridge_.IsRunning(); }
    bool IsSysPrepDone() const noexcept { return rcmServer_.IsSysPrepDone(); }
    bool IsGpuInitialized() const noexcept { return gpuDevice_.IsRunning(); }
    uint64_t PresentedFrameCount() const noexcept { return displaySink_ ? displaySink_->PresentedFrameCount() : 0ULL; }
    bool HasNonBlackFrame() const noexcept { return displaySink_ ? displaySink_->HasNonBlackFrame() : false; }
    uint64_t AudioPacketsPlayed() const noexcept { return rcmServer_.AudioPacketsPlayed(); }

private:
    class MachineCallbacks;
    void HandleMachineExited() noexcept;
    void StartBridgeAppsSync() noexcept;
    void StopBridgeAppsSync() noexcept;
    void BridgeAppsSyncThreadMain() noexcept;
    bool RunSingleBridgeAppsSync() noexcept;
    void StartBootSplashWatcher() noexcept;
    void StopBootSplashWatcher(bool closeSplash) noexcept;
    void StartThemeSyncWorker() noexcept;
    void StopThemeSyncWorker() noexcept;
    void QueueHostThemeSync(bool darkMode, uint8_t accentR, uint8_t accentG, uint8_t accentB) noexcept;
    void QueueInitialHostThemeSync() noexcept;
    void ThemeSyncThreadMain() noexcept;

    mutable std::mutex mutex_;
    openwsa::service::IWsaService* wsaService_ = nullptr;
    openwsa::service::IVirtualMachine* vm_ = nullptr;
    MachineCallbacks* callbacks_ = nullptr;
    GUID vmId_{};
    std::wstring guestIp_;
    std::wstring hostIp_;
    uint32_t prefixLength_ = 20;
    bool localNetworkAccessEnabled_ = false;
    uint16_t adbPort_ = kDefaultHostAdbPort;
    bool developerMode_ = false;
    std::atomic<bool> running_{false};
    std::atomic<bool> starting_{false};
    ExitCallback exitCallback_;
    VirtioFsHostClient virtioFsHost_;
    VirtioGpuDevice gpuDevice_;
    IDisplaySink* displaySink_ = nullptr;
    GpuReadyCallback onGpuReady_;
    GpuStoppingCallback onGpuStopping_;
    A17SerialBroker serialBroker_;
    RcmServer rcmServer_;
    openwsa::devicehost::VirtualDisplayManager virtualDisplays_;
    HvSocketProxy adbProxy_;
    HvSocketProxy bridgeProxy_;
    AppsSyncHost appsSync_;
    std::atomic<bool> bridgeSyncStop_{false};
    std::thread bridgeSyncThread_;
    HostBluetoothBridge btBridge_;
    HostWifiBridge wifiBridge_;
    std::atomic<bool> splashWatchStop_{false};
    std::atomic<bool> hasPendingAppLaunch_{false};
    std::atomic<uint64_t> launchGeneration_{0};
    std::atomic<bool> bridgeSubConfirmed_{false};
    std::mutex splashWatchMutex_;
    std::thread splashWatchThread_;

    std::mutex themeSyncMutex_;
    std::condition_variable themeSyncCv_;
    std::thread themeSyncThread_;
    bool themeSyncStop_ = false;
    bool themeSyncPending_ = false;
    bool pendingThemeDark_ = false;
    uint8_t pendingAccentR_ = 0;
    uint8_t pendingAccentG_ = 120;
    uint8_t pendingAccentB_ = 212;
    bool hasSyncedTheme_ = false;
    bool lastSyncedThemeDark_ = false;
    uint8_t lastSyncedAccentR_ = 0;
    uint8_t lastSyncedAccentG_ = 120;
    uint8_t lastSyncedAccentB_ = 212;
};

} // namespace openwsa::client
