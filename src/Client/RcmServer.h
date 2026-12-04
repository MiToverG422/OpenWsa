#pragma once

#include "AppsSyncHost.h"
#include "AudioInHost.h"
#include "AudioOutHost.h"
#include "CameraHost.h"
#include "NotificationHost.h"
#include "../Common/IDisplaySink.h"

#include <WinSock2.h>
#include <Windows.h>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace openwsa::client {

class VirtioGpuDevice;

inline constexpr uint32_t kGuestGskControlPort   = 0x57C5u; // 22469
inline constexpr uint32_t kGuestGskGpuPort       = 0x57C6u; // 22470
inline constexpr uint32_t kGuestRcmDefaultPort   = 0x88BAu; // 35002
inline constexpr uint32_t kGuestRcmSecondaryPort = 0x88DAu; // 35034

// Host-side HvSocket server for RCM (35002/35034) and GSK (22469/22470).
class RcmServer final {
public:
    RcmServer() = default;
    ~RcmServer();

    RcmServer(const RcmServer&) = delete;
    RcmServer& operator=(const RcmServer&) = delete;

    void SetSerialInput(std::function<bool(const std::vector<uint8_t>&)> send) { serialInput_ = std::move(send); }
    void SetGraphicsBackends(VirtioGpuDevice* gpu, IDisplaySink* display) noexcept;
    void SetNetworkInfo(
        const std::wstring& guestIp,
        const std::wstring& hostIp,
        uint32_t prefixLength = 20,
        bool isVirtio = false) noexcept;
    void SetSharedTempPath(const std::wstring& sharedTempPath) noexcept;
    void SetWindowsUserPath(const std::wstring& windowsUserPath) noexcept;
    void SetDisplayConfig(
        uint32_t width,
        uint32_t height,
        uint32_t androidDpi,
        int32_t workLeft,
        int32_t workTop,
        int32_t workRight,
        int32_t workBottom,
        uint32_t refreshRateHz = 60) noexcept;

    bool Start(const GUID& vmId) noexcept;
    void Stop() noexcept;

    bool IsSysPrepDone() const noexcept { return sysPrepDone_.load(std::memory_order_acquire); }
    bool IsIntentsConnected() const noexcept { return intentsConnected_.load(std::memory_order_acquire); }
    uint64_t AudioPacketsPlayed() const noexcept { return audioOut_.PacketsPlayed(); }

    void QueueLaunchUri(const std::wstring& uriOrPkg) noexcept;
    void CancelPendingLaunches() noexcept;
    bool ApplyDeveloperMode(bool enabled) noexcept;

    bool SendMouseInput(
        int32_t taskId,
        uint64_t wsaDisplayId,
        uint32_t action,
        float x,
        float y,
        uint32_t button,
        uint32_t buttonsMask,
        float vScroll,
        float hScroll) noexcept;
    bool SendTouchFrame(const TouchFrame& frame) noexcept;
    bool SendKeyboardInput(int32_t taskId, uint32_t vk, bool down, uint32_t scanCode) noexcept;

    bool SendUpdateAndroidWindow(
        int32_t taskId,
        uint64_t wsaDisplayId,
        int32_t left,
        int32_t top,
        int32_t right,
        int32_t bottom) noexcept;
    bool SendWindowFocus(int32_t taskId, bool focused) noexcept;
    bool SendRemoveWindow(int32_t taskId, bool force = false) noexcept;
    bool SendWindowMinimized(int32_t taskId, bool minimized) noexcept;
    bool SendDisplayHotplugAndInfo(
        uint32_t monitorWidth,
        uint32_t monitorHeight,
        uint32_t androidDpi,
        int32_t workLeft,
        int32_t workTop,
        int32_t workRight,
        int32_t workBottom) noexcept;
    bool SendHotplugDisplay(
        uint64_t displayId,
        uint32_t width,
        uint32_t height,
        uint32_t androidDpi,
        bool connected) noexcept;
    bool SendUpdateAndroidDisplayInfo(
        uint64_t wsaDisplayId,
        uint32_t androidDpi,
        int32_t workLeft,
        int32_t workTop,
        int32_t workRight,
        int32_t workBottom) noexcept;
    uint64_t PrimaryWsaDisplayId() const noexcept { return primaryWsaDisplayId_.load(std::memory_order_acquire); }
    void SetPrimaryWsaDisplayId(uint64_t id) noexcept { primaryWsaDisplayId_.store(id, std::memory_order_release); }

    using ShellTaskEventCallback = std::function<bool(
        int32_t taskId,
        uint64_t wsaDisplayId,
        int32_t left,
        int32_t top,
        int32_t right,
        int32_t bottom,
        const std::wstring& title,
        const std::string& packageName,
        bool visible)>;
    using ShellTaskRemovedCallback = std::function<void(int32_t taskId)>;
    using GuestRestartCallback = std::function<void()>;
    using HwcDisplayTaskResolver = std::function<int32_t(uint64_t hwcDisplayId)>;
    void SetShellTaskObserver(
        ShellTaskEventCallback onTaskEvent,
        ShellTaskRemovedCallback onTaskRemoved,
        GuestRestartCallback onGuestRestart = nullptr) noexcept;
    void SetHwcDisplayTaskResolver(HwcDisplayTaskResolver resolver) noexcept;

    bool SendClipboardTextToGuest(const std::wstring& text) noexcept;
    bool SendTsfCommitText(const std::wstring& text) noexcept;
    bool SendTsfComposingText(const std::wstring& text, int32_t cursorPos) noexcept;
    bool SendTsfCompositionState(bool composing) noexcept;

    static bool SelfTestInputPath() noexcept;

private:
    bool BindHvListener(uint32_t vsockPort, SOCKET& outSock) noexcept;
    void RcmAcceptLoop(SOCKET listener, const char* label) noexcept;
    void HandleRcmClient(SOCKET client, const char* label) noexcept;
    void HandleSysPrepChannel(SOCKET ch) noexcept;
    void HandleApiChannelMonitor(SOCKET ch, std::string channelName) noexcept;
    void HandleCompositionPresent(const std::vector<uint8_t>& compMsg) noexcept;
    void HandleCompositionDestroyLayer(const std::vector<uint8_t>& compMsg) noexcept;
    void InputSendLoop() noexcept;
    void NativeInputSendLoop() noexcept;
    void SendCreateDefaultTouchscreenLocked(SOCKET s, uint32_t width, uint32_t height) noexcept;
    bool SendNativeTouchDirect(
        int32_t taskId,
        uint64_t wsaDisplayId,
        uint32_t touchAction,
        float x,
        float y,
        float pressure) noexcept;
    bool SendNativeKeyboardDirect(int32_t taskId, uint32_t vk, bool down, uint32_t scanCode, uint8_t modMask) noexcept;
    void RecordInputCallStart(uint64_t callId, bool isNative) noexcept;
    void RecordInputCallReply(uint64_t callId, bool isNative) noexcept;
    bool SendMouseInputDirect(
        int32_t taskId,
        uint64_t wsaDisplayId,
        uint32_t action,
        float x,
        float y,
        uint32_t button,
        uint32_t buttonsMask,
        float vScroll,
        float hScroll,
        uint8_t modMask) noexcept;
    bool SendTouchInputDirect(uint64_t dispId, uint32_t touchAction, float x, float y, float pressure) noexcept;
    bool SendTouchFrameDirect(const TouchFrame& frame) noexcept;
    bool SendKeyboardInputDirect(int32_t taskId, uint32_t vk, bool down, uint32_t scanCode, uint8_t modMask) noexcept;
    void GskAcceptLoop(SOCKET listener, const char* label) noexcept;
    void HandleGskClient(SOCKET client, const char* label) noexcept;
    void TrackSocket(SOCKET s) noexcept;
    void BeginWorker() noexcept;
    void EndWorker() noexcept;
    void SendSettingsToggle(SOCKET s, uint32_t messageType, uint32_t fieldNum, bool enabled) noexcept;
    void SendNetworkConfigLocked(SOCKET s, bool isConnected) noexcept;
    void SendUpdateAndroidDisplayInfoLocked(SOCKET s, uint64_t wsaDisplayId) noexcept;
    void DispatchPendingLaunchesLocked() noexcept;
    bool SendLaunchIntentLocked(SOCKET s, const std::wstring& uriOrPkg) noexcept;
    void HandleShellMessage(SOCKET ch, uint64_t callId, bool isReply, const std::vector<uint8_t>& payload) noexcept;
    void HandleClipboardMessage(SOCKET ch, uint64_t callId, bool isReply, const std::vector<uint8_t>& payload) noexcept;
    void HandleTsfMessage(SOCKET ch, uint64_t callId, bool isReply, const std::vector<uint8_t>& payload) noexcept;
    void HandleFileSystemMessage(SOCKET ch, uint64_t callId, bool isReply, const std::vector<uint8_t>& payload) noexcept;
    void HandleAppsMessage(SOCKET ch, uint64_t callId, bool isReply, const std::vector<uint8_t>& payload) noexcept;
    void HandleNotificationMessage(SOCKET ch, uint64_t callId, bool isReply, const std::vector<uint8_t>& payload) noexcept;
    void HandleCameraMessage(SOCKET ch, uint64_t callId, bool isReply, const std::vector<uint8_t>& payload) noexcept;
    void SendCameraSampleCallback(const HostCameraSample& sample) noexcept;
    void HandleAudioInRequest(SOCKET ch, const std::vector<uint8_t>& inBuf) noexcept;

    struct ClipboardShm {
        std::string sectionName;
        HANDLE fileHandle = INVALID_HANDLE_VALUE;
        HANDLE mapHandle = nullptr;
        void* view = nullptr;
        uint32_t size = 0;
    };
    bool EnsureClipboardShmLocked(ClipboardShm& shm, const std::string& sectionName, uint32_t minSize) noexcept;
    void CloseClipboardShmLocked(ClipboardShm& shm) noexcept;
    std::wstring FormatVmIdUpperNoBraces() const;
    std::vector<uint8_t> BuildCompositionDisplayConfigsPayload() const;
    std::vector<uint8_t> BuildWsaDisplayConfigBytes() const;

    VirtioGpuDevice* gpu_ = nullptr;
    IDisplaySink* display_ = nullptr;
    std::mutex shellObserverMutex_;
    ShellTaskEventCallback onShellTaskEvent_;
    ShellTaskRemovedCallback onShellTaskRemoved_;
    GuestRestartCallback onGuestRestart_;
    HwcDisplayTaskResolver hwcDisplayTaskResolver_;
    AudioOutHost audioOut_;
    AudioInHost audioIn_;
    CameraHost cameraHost_;
    AppsSyncHost appsSyncHost_;
    NotificationHost notificationHost_;
    GUID vmId_{};
    SOCKET rcmListener_ = INVALID_SOCKET;
    SOCKET rcmSecondaryListener_ = INVALID_SOCKET;
    SOCKET gskListener_ = INVALID_SOCKET;
    SOCKET gskGpuListener_ = INVALID_SOCKET;
    HANDLE stopEvent_ = nullptr;
    std::atomic<bool> stop_{false};
    std::atomic<bool> sysPrepDone_{false};
    std::thread rcmThread_;
    std::thread rcmSecondaryThread_;
    std::thread gskThread_;
    std::thread gskGpuThread_;
    std::mutex sockMutex_;
    std::vector<SOCKET> openSockets_;
    mutable std::mutex channelMutex_;
    std::function<bool(const std::vector<uint8_t>&)> serialInput_;
    std::mutex userInputSendMutex_;
    std::mutex userInputNativeSendMutex_;
    std::mutex compositionSendMutex_;
    std::mutex shellSendMutex_;
    std::mutex clipboardSendMutex_;
    std::mutex tsfSendMutex_;
    std::mutex fileSystemSendMutex_;
    std::mutex cameraSendMutex_;
    std::mutex fileTransferMutex_;
    std::unordered_map<int64_t, std::wstring> activeFileTransfers_;
    SOCKET userInputSock_ = INVALID_SOCKET;
    SOCKET userInputNativeSock_ = INVALID_SOCKET;
    std::atomic<SOCKET> userInputSockAtomic_{INVALID_SOCKET};
    std::atomic<SOCKET> userInputNativeSockAtomic_{INVALID_SOCKET};
    SOCKET intentsSock_ = INVALID_SOCKET;
    SOCKET settingsSock_ = INVALID_SOCKET;
    SOCKET shellSock_ = INVALID_SOCKET;
    SOCKET compositionSock_ = INVALID_SOCKET;
    SOCKET clipboardSock_ = INVALID_SOCKET;
    SOCKET tsfSock_ = INVALID_SOCKET;
    SOCKET fileSystemSock_ = INVALID_SOCKET;
    SOCKET cameraSock_ = INVALID_SOCKET;
    std::vector<std::wstring> pendingLaunches_;
    std::wstring lastLaunchedUri_;
    std::wstring sharedTempPath_;
    std::wstring windowsUserPath_;
    std::string guestIp_;
    std::string hostIp_;
    uint32_t networkPrefixLength_ = 20;
    bool isVirtioNetwork_ = false;
    std::mutex clipboardShmMutex_;
    ClipboardShm clientClipShm_;
    ClipboardShm serverClipShm_;
    std::string lastClipTextFromGuest_;
    std::atomic<uint32_t> tsfControlId_{0};
    std::atomic<int32_t> tsfSelBegin_{0};
    std::atomic<int32_t> tsfSelEnd_{0};
    std::atomic<bool> tsfFocused_{false};
    uint32_t displayWidth_ = 1920;
    uint32_t displayHeight_ = 1080;
    uint32_t androidDpi_ = 240;
    uint32_t refreshRateHz_ = 60;
    int32_t workLeft_ = 0;
    int32_t workTop_ = 0;
    int32_t workRight_ = 1920;
    int32_t workBottom_ = 1040;
    std::atomic<uint64_t> primaryWsaDisplayId_{0};
    std::atomic<bool> displayInfoSynced_{false};
    std::atomic<int32_t> activeTaskId_{0};
    std::atomic<uint64_t> nextCallId_{100};
    std::atomic<bool> devMode_{true};
    std::atomic<uint32_t> shellConnCount_{0};
    std::atomic<uint32_t> compositionConnCount_{0};
    std::atomic<uint32_t> audioControlConnCount_{0};
    std::atomic<uint32_t> lastShellCompGen_{0};
    std::atomic<uint32_t> lastShellAudioGen_{0};
    std::atomic<uint32_t> nativeInputConnCount_{0};
    std::atomic<bool> nativeTouchscreenReady_{false};
    std::atomic<bool> pendingAutoRelaunch_{false};
    std::mutex workersMutex_;
    std::condition_variable workersCv_;
    size_t activeWorkers_ = 0;

    struct QueuedInputEvent {
        bool isKey = false;
        bool isTouch = false;
        int32_t taskId = 0;
        uint64_t wsaDisplayId = 0;
        uint32_t action = 0;
        float x = 0.0f;
        float y = 0.0f;
        uint32_t button = 0;
        uint32_t buttonsMask = 0;
        float vScroll = 0.0f;
        float hScroll = 0.0f;
        uint32_t vk = 0;
        bool keyDown = false;
        uint32_t scanCode = 0;
        uint8_t modMask = 0;
        TouchFrame touchFrame{};
    };
    std::mutex inputQueueMutex_;
    std::condition_variable inputQueueCv_;
    std::deque<QueuedInputEvent> inputQueue_;
    std::thread inputThread_;
    // Accessed only on inputThread_:
    bool leftTouchActive_ = false;
    bool lastSentMouseStream_ = false;
    uint64_t lastTouchDispId_ = 0;

    struct QueuedNativeInputEvent {
        bool isKey = false;
        int32_t taskId = 0;
        uint64_t wsaDisplayId = 0;
        uint32_t touchAction = 0; // 0=InitialDown, 1=FinalUp, 4=Move
        float x = 0.0f;
        float y = 0.0f;
        float pressure = 1.0f;
        uint32_t vk = 0;
        bool keyDown = false;
        uint32_t scanCode = 0;
        uint8_t modMask = 0;
    };
    std::mutex nativeInputQueueMutex_;
    std::condition_variable nativeInputQueueCv_;
    std::deque<QueuedNativeInputEvent> nativeInputQueue_;
    std::thread nativeInputThread_;

    struct InputRttEntry {
        uint64_t callId = 0;
        int64_t qpcStart = 0;
        bool isNative = false;
    };
    std::mutex rttMutex_;
    std::deque<InputRttEntry> pendingRtts_;
    std::vector<uint64_t> nativeRttWindow_;
    std::vector<uint64_t> legacyRttWindow_;
    uint64_t nativeRttCount_ = 0;
    uint64_t nativeRttTotalUs_ = 0;
    uint64_t nativeRttMinUs_ = UINT64_MAX;
    uint64_t nativeRttMaxUs_ = 0;
    uint64_t legacyRttCount_ = 0;
    uint64_t legacyRttTotalUs_ = 0;
    uint64_t legacyRttMinUs_ = UINT64_MAX;
    uint64_t legacyRttMaxUs_ = 0;
    std::atomic<bool> intentsConnected_{false};
    int64_t qpcFreq_ = 10000000;
};

} // namespace openwsa::client
