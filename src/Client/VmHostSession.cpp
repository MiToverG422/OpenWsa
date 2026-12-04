#include "VmHostSession.h"
#include "../Common/HostTimeZone.h"
#include "../Common/OpenWsaPackagePaths.h"
#ifdef OPENWSA_A17_NATIVE
#include "../Common/A17SerialPorts.h"
#include <roapi.h>
#include <winrt/Windows.Data.Json.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <charconv>
#include <cmath>
#include <limits>
#include <unordered_map>
#pragma comment(lib, "windowsapp.lib")
#endif

#include <ShlObj.h>
#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <filesystem>
#include <share.h>

namespace openwsa::client {

namespace {

constexpr const wchar_t* kWsaRegSubkey = L"Software\\Microsoft\\WSA";

struct HostDisplayMetrics {
    uint32_t width = 1920;
    uint32_t height = 1080;
    uint32_t winDpi = 96;
    uint32_t androidDpi = 160;
    uint32_t refreshRateHz = 60;
    int32_t workLeft = 0;
    int32_t workTop = 0;
    int32_t workRight = 1920;
    int32_t workBottom = 1040;
};

HostDisplayMetrics QueryPrimaryDisplayMetrics() noexcept {
    HostDisplayMetrics m{};
    const int sx = GetSystemMetrics(SM_CXSCREEN);
    const int sy = GetSystemMetrics(SM_CYSCREEN);
    if (sx >= 640 && sy >= 480) {
        m.width = static_cast<uint32_t>(sx);
        m.height = static_cast<uint32_t>(sy);
    }

    DEVMODEW dm{};
    dm.dmSize = sizeof(dm);
    if (EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &dm) && dm.dmDisplayFrequency >= 60) {
        m.refreshRateHz = static_cast<uint32_t>((std::clamp)(static_cast<uint32_t>(dm.dmDisplayFrequency), 60u, 240u));
    }

    using GetDpiForSystemFn = UINT(WINAPI*)();
    static auto dpiFn = reinterpret_cast<GetDpiForSystemFn>(
        GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetDpiForSystem"));
    if (dpiFn) {
        const UINT d = dpiFn();
        if (d > 0) m.winDpi = d;
    }
    m.androidDpi = static_cast<uint32_t>((std::clamp)(MulDiv(static_cast<int>(m.winDpi), 160, 96), 120, 640));

    RECT work{};
    if (SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0) &&
        work.right > work.left && work.bottom > work.top) {
        m.workLeft = (std::max)(0L, work.left);
        m.workTop = (std::max)(0L, work.top);
        m.workRight = (std::min)(static_cast<LONG>(m.width), work.right);
        m.workBottom = (std::min)(static_cast<LONG>(m.height), work.bottom);
    } else {
        m.workLeft = 0;
        m.workTop = 0;
        m.workRight = static_cast<int32_t>(m.width);
        m.workBottom = static_cast<int32_t>(m.height);
    }
    return m;
}

struct ScopedBstr final {
    BSTR value = nullptr;
    explicit ScopedBstr(const std::wstring& s) noexcept : value(SysAllocString(s.c_str())) {}
    ~ScopedBstr() {
        if (value) {
            SysFreeString(value);
        }
    }
    ScopedBstr(const ScopedBstr&) = delete;
    ScopedBstr& operator=(const ScopedBstr&) = delete;
    operator const wchar_t*() const noexcept { return value; }
};

bool QueryWsaBridgeLine(uint16_t port, const std::string& command, std::string& outLine,
                        uint32_t timeoutMs = 2000u, size_t maxResponse = 4096u) noexcept {
    outLine.clear();
    if (command.empty()) {
        return false;
    }
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) {
        return false;
    }
    const DWORD tv = (timeoutMs > 0u) ? static_cast<DWORD>(timeoutMs) : 2000u;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv));
    const BOOL nodelay = TRUE;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(port);
    if (connect(s, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
        closesocket(s);
        return false;
    }

    const std::string req = command + "\nQUIT\n";
    size_t sent = 0;
    while (sent < req.size()) {
        const int n = send(s, req.data() + sent, static_cast<int>(req.size() - sent), 0);
        if (n <= 0) {
            closesocket(s);
            return false;
        }
        sent += static_cast<size_t>(n);
    }

    char chunk[4096];
    bool complete = false;
    while (!complete && outLine.size() <= maxResponse) {
        const int n = recv(s, chunk, sizeof(chunk), 0);
        if (n <= 0) break;
        const char* newline = std::find(chunk, chunk + n, '\n');
        outLine.append(chunk, static_cast<size_t>(newline - chunk));
        complete = newline != chunk + n;
    }
    closesocket(s);
    if (!outLine.empty() && outLine.back() == '\r') outLine.pop_back();
    return complete && !outLine.empty() && outLine.size() <= maxResponse;
}

DWORD ReadRegDwordOrDefault(const wchar_t* name, DWORD fallback) noexcept {
    DWORD val = fallback;
    DWORD size = sizeof(val);
    DWORD type = 0;
    if (RegGetValueW(HKEY_CURRENT_USER, kWsaRegSubkey, name, RRF_RT_REG_DWORD, &type, &val, &size) == ERROR_SUCCESS) {
        return val;
    }
    return fallback;
}

uint64_t ReadRegQwordOrDefault(const wchar_t* name, uint64_t fallback) noexcept {
    uint64_t val = fallback;
    DWORD size = sizeof(val);
    DWORD type = 0;
    if (RegGetValueW(HKEY_CURRENT_USER, kWsaRegSubkey, name, RRF_RT_REG_QWORD, &type, &val, &size) == ERROR_SUCCESS) {
        return val;
    }
    DWORD dwVal = 0;
    DWORD dwSize = sizeof(dwVal);
    if (RegGetValueW(HKEY_CURRENT_USER, kWsaRegSubkey, name, RRF_RT_REG_DWORD, &type, &dwVal, &dwSize) == ERROR_SUCCESS) {
        return static_cast<uint64_t>(dwVal);
    }
    return fallback;
}

std::wstring ReadRegStringOrDefault(const wchar_t* name, const std::wstring& fallback) {
    wchar_t buf[MAX_PATH]{};
    DWORD size = sizeof(buf);
    DWORD type = 0;
    if (RegGetValueW(HKEY_CURRENT_USER, kWsaRegSubkey, name, RRF_RT_REG_SZ, &type, buf, &size) == ERROR_SUCCESS && buf[0]) {
        return std::wstring(buf);
    }
    return fallback;
}

std::wstring GetEnvVarOrDefault(const wchar_t* name, const wchar_t* fallback) {
    wchar_t buf[MAX_PATH]{};
    const DWORD n = GetEnvironmentVariableW(name, buf, MAX_PATH);
    if (n > 0 && n < MAX_PATH) {
        return std::wstring(buf, n);
    }
    return fallback ? std::wstring(fallback) : std::wstring();
}

std::wstring ResolvePackageDataRoot() {
    return openwsa::common::ResolvePackageRootDataDir().wstring();
}

} // namespace

class VmHostSession::MachineCallbacks final : public openwsa::service::IVirtualMachineCallbacks {
public:
    explicit MachineCallbacks(VmHostSession* owner) noexcept : owner_(owner) {}

    void Detach() noexcept {
        std::lock_guard lock(ownerMutex_);
        owner_ = nullptr;
    }

    HRESULT __stdcall QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) {
            return E_POINTER;
        }
        *ppv = nullptr;
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, openwsa::service::kIidIVirtualMachineCallbacks)) {
            *ppv = static_cast<openwsa::service::IVirtualMachineCallbacks*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }

    ULONG __stdcall AddRef() override {
        return refCount_.fetch_add(1, std::memory_order_relaxed) + 1;
    }

    ULONG __stdcall Release() override {
        const ULONG next = refCount_.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (next == 0) {
            delete this;
        }
        return next;
    }

    HRESULT __stdcall OnMachineEvent() override {
        VmHostSession* owner = nullptr;
        {
            std::lock_guard lock(ownerMutex_);
            owner = owner_;
        }
        if (owner) {
            owner->HandleMachineExited();
        }
        return S_OK;
    }

private:
    std::atomic<ULONG> refCount_{1};
    std::mutex ownerMutex_;
    VmHostSession* owner_ = nullptr;
};

VmHostSession::~VmHostSession() {
    Shutdown();
}

ClientVmConfig VmHostSession::LoadConfigFromEnvironment() {
    ClientVmConfig cfg;
    const std::filesystem::path pkgRoot(ResolvePackageDataRoot());
    const std::filesystem::path localCache = pkgRoot / L"LocalCache";
    const std::filesystem::path localState = pkgRoot / L"LocalState";
    const std::filesystem::path sharedTemp = localCache / L"SharedTemp";
    const std::filesystem::path diagDir = localState / L"diagnostics";
    const std::filesystem::path anrDir = diagDir / L"anr_staging";
    const std::filesystem::path tombDir = diagDir / L"tombstones_staging";

    std::error_code ec;
    std::filesystem::create_directories(sharedTemp, ec);
    std::filesystem::create_directories(diagDir, ec);
    std::filesystem::create_directories(anrDir, ec);
    std::filesystem::create_directories(tombDir, ec);

    const std::filesystem::path userCanonical = localCache / L"userdata.vhdx";
    const std::filesystem::path metaCanonical = localCache / L"metadata.vhdx";
    const std::filesystem::path userLegacyV2 = localCache / L"userdata.2.vhdx";
    const std::filesystem::path metaLegacyV2 = localCache / L"metadata.2.vhdx";

    auto migrateLegacyDisk = [&](const std::filesystem::path& legacyPath,
                                 const std::filesystem::path& canonicalPath,
                                 const wchar_t* label) -> std::wstring {
        std::error_code localEc;
        const bool hasCanonical = std::filesystem::exists(canonicalPath, localEc);
        const bool hasLegacy = std::filesystem::exists(legacyPath, localEc);
        if (!hasCanonical && hasLegacy) {
            if (MoveFileExW(legacyPath.c_str(), canonicalPath.c_str(), 0) != FALSE) {
                LogClientMessage(L"Storage migration: renamed legacy %ls -> %ls",
                    legacyPath.filename().c_str(), canonicalPath.filename().c_str());
                return canonicalPath.wstring();
            }
            LogClientMessage(L"Storage migration: %ls busy/locked (err=%lu), using legacy path for this boot",
                label, GetLastError());
            return legacyPath.wstring();
        }
        return canonicalPath.wstring();
    };

    // Android 15 unconditionally uses fstab.2.windows regardless of the clean .vhdx filename.
    cfg.fstabVersion = 2;
    cfg.userdataVhdxPath = migrateLegacyDisk(userLegacyV2, userCanonical, L"userdata.2.vhdx");
    cfg.metadataVhdxPath = migrateLegacyDisk(metaLegacyV2, metaCanonical, L"metadata.2.vhdx");

    // Seed clean disks from templates if LocalCache is brand new / empty.
    auto seedDiskIfMissing = [&](const std::wstring& targetPath, const wchar_t* tplName) {
        std::error_code localEc;
        if (std::filesystem::exists(targetPath, localEc)) {
            return;
        }
        const std::filesystem::path tplPath =
            std::filesystem::path(L"C:\\ProgramData\\OpenWsaService\\templates") / tplName;
        if (std::filesystem::exists(tplPath, localEc)) {
            if (CopyFileW(tplPath.c_str(), targetPath.c_str(), TRUE) != FALSE) {
                LogClientMessage(L"Storage seed: initialized missing %ls from %ls",
                    std::filesystem::path(targetPath).filename().c_str(), tplPath.c_str());
            }
        }
    };
    seedDiskIfMissing(cfg.userdataVhdxPath, L"userdata.empty.vhdx");
    seedDiskIfMissing(cfg.metadataVhdxPath, L"metadata.empty.vhdx");

    cfg.diagnosticsPath = diagDir.wstring();
    cfg.sharedAnrPath = anrDir.wstring();
    cfg.sharedTombstonePath = tombDir.wstring();
    cfg.sharedTmpPath = sharedTemp.wstring();
    const bool userFolderSharing = ReadRegDwordOrDefault(L"UserFolderSharingEnabled", 0) != 0;
    if (userFolderSharing) {
        cfg.windowsUserPath = ReadRegStringOrDefault(
            L"CustomSharedUserFolderPath",
            GetEnvVarOrDefault(L"USERPROFILE", L"C:\\Users"));
    } else {
        cfg.windowsUserPath.clear();
    }

    // Honor OpenWsaSettings VMMemoryAllocation (REG_QWORD in bytes); fall back to legacy VMMemorySizeGB.
    const uint64_t memAllocBytes = ReadRegQwordOrDefault(L"VMMemoryAllocation", 0);
    if (memAllocBytes >= (1024ULL * 1024ULL * 1024ULL)) {
        cfg.memorySizeBytes = memAllocBytes;
    } else {
        const DWORD memGb = ReadRegDwordOrDefault(L"VMMemorySizeGB", 0);
        if (memGb > 0) {
            cfg.memorySizeBytes = static_cast<uint64_t>(memGb) * 1024ULL * 1024ULL * 1024ULL;
        }
    }
    LogClientMessage(
        L"VmHostSession: loaded config memory=%llu MiB (VMMemoryAllocation=%llu) userFolderSharing=%u path='%ls'",
        static_cast<unsigned long long>(cfg.memorySizeBytes / (1024ULL * 1024ULL)),
        static_cast<unsigned long long>(memAllocBytes),
        userFolderSharing ? 1u : 0u,
        cfg.windowsUserPath.c_str());
    cfg.developerModeEnabled = ReadRegDwordOrDefault(L"DeveloperModeEnabled", 1) != 0;
    cfg.localNetworkAccessEnabled = ReadRegDwordOrDefault(L"LocalNetworkAccessEnabled", 0) != 0;
    cfg.fixedFocusMode = ReadRegDwordOrDefault(L"FixedFocusModeEnabled", 0) != 0;
    cfg.optionalDiagnosticDataEnabled = ReadRegDwordOrDefault(L"OptionalDiagnosticDataEnabled", 0) != 0;
    cfg.saveOptionalDiagnosticData = cfg.optionalDiagnosticDataEnabled;
    const DWORD port = ReadRegDwordOrDefault(L"AdbPort", kDefaultHostAdbPort);
    if (port > 0 && port <= 65535) {
        cfg.adbPort = static_cast<uint16_t>(port);
    }
    const HostDisplayMetrics metrics = QueryPrimaryDisplayMetrics();
    cfg.lcdDensity = metrics.androidDpi;
    return cfg;
}

HRESULT VmHostSession::Start(const ClientVmConfig& cfg, ExitCallback onExited) noexcept {
    std::lock_guard lock(mutex_);
    if (running_.load(std::memory_order_acquire)) {
        return S_OK;
    }

    struct StartingGuard {
        std::atomic<bool>& flag;
        ~StartingGuard() noexcept { flag.store(false, std::memory_order_release); }
    };
    starting_.store(true, std::memory_order_release);
    StartingGuard startingGuard{starting_};

    bridgeSubConfirmed_.store(false, std::memory_order_release);
    const bool splashActive = cfg.showBootSplash;
    if (splashActive) {
        // Stop any prior watcher thread without closing the already-live cold-boot splash
        // opened immediately by WsaClient (prevents splash flash: open -> close -> reopen).
        StopBootSplashWatcher(false);
    }

    exitCallback_ = std::move(onExited);
    adbPort_ = cfg.adbPort;
    developerMode_ = cfg.developerModeEnabled;

    const HostDisplayMetrics metrics = QueryPrimaryDisplayMetrics();
    const bool gpuOk = gpuDevice_.Start(true);
    bool displayOk = false;
    if (gpuOk && displaySink_) {
        if (onGpuReady_) {
            onGpuReady_(gpuDevice_.D3DDevice(), gpuDevice_.D3DContext(), metrics.width, metrics.height);
        }
        displaySink_->SetDisplayBounds(metrics.width, metrics.height);
        displaySink_->SetFixedFocusMode(cfg.fixedFocusMode);
        if (splashActive) {
            displaySink_->StartColdBootSplash(false);
        }
        DisplayCallbacks cbs{};
        cbs.onMouse = [this](
            int32_t taskId, uint64_t wsaDisplayId, uint32_t action,
            float x, float y, uint32_t button, uint32_t buttonsMask, float vScroll, float hScroll) {
            rcmServer_.SendMouseInput(taskId, wsaDisplayId, action, x, y, button, buttonsMask, vScroll, hScroll);
        };
        cbs.onTouch = [this](const TouchFrame& frame) {
            rcmServer_.SendTouchFrame(frame);
        };
        cbs.onKey = [this](int32_t taskId, uint32_t vk, bool down, uint32_t scanCode) {
            rcmServer_.SendKeyboardInput(taskId, vk, down, scanCode);
        };
        cbs.onFocus = [this](int32_t taskId, bool focused) {
#ifdef OPENWSA_A17_NATIVE
            if (focused) {
                std::string reply;
                QueryWsaBridgeLine(kDefaultHostBridgePort, "TASK_FOCUS " + std::to_string(taskId), reply, 500u);
            }
#else
            rcmServer_.SendWindowFocus(taskId, focused);
#endif
            if (focused) {
                virtualDisplays_.OnTaskFocused(taskId);
            }
        };
        cbs.onCloseTask = [this](int32_t taskId) {
#ifdef OPENWSA_A17_NATIVE
            std::string reply;
            if (!QueryWsaBridgeLine(kDefaultHostBridgePort, "TASK_CLOSE " + std::to_string(taskId), reply, 1000u)
                || reply.rfind("OK ", 0) != 0) return;
#else
            rcmServer_.SendRemoveWindow(taskId, false);
#endif
            virtualDisplays_.OnTaskClosed(taskId);
        };
        cbs.onResizeTask = [this](
            int32_t taskId, uint64_t wsaDisplayId,
            int32_t left, int32_t top, int32_t right, int32_t bottom) {
            if (!virtualDisplays_.OnTaskResizeRequested(taskId, left, top, right, bottom)) {
                rcmServer_.SendUpdateAndroidWindow(taskId, wsaDisplayId, left, top, right, bottom);
            }
        };
        cbs.onMinimizeTask = [this](int32_t taskId, bool minimized) {
            rcmServer_.SendWindowMinimized(taskId, minimized);
        };
        cbs.onDpiChanged = [this](
            uint32_t monitorW, uint32_t monitorH, uint32_t androidDpi,
            int32_t workL, int32_t workT, int32_t workR, int32_t workB) {
            rcmServer_.SendDisplayHotplugAndInfo(monitorW, monitorH, androidDpi, workL, workT, workR, workB);
            virtualDisplays_.OnDisplayMetricsChanged(monitorW, monitorH, androidDpi);
        };
        cbs.onClipboardChanged = [this](const std::wstring& text) {
            rcmServer_.SendClipboardTextToGuest(text);
        };
        cbs.onImeCommitText = [this](const std::wstring& committedText) {
            rcmServer_.SendTsfCommitText(committedText);
        };
        cbs.onImeComposingText = [this](const std::wstring& composingText, int32_t cursorPos) {
            rcmServer_.SendTsfComposingText(composingText, cursorPos);
        };
        cbs.onImeCompositionState = [this](bool composing) {
            rcmServer_.SendTsfCompositionState(composing);
        };
        cbs.onSplashUserClosed = [this](int32_t adoptedTaskId) {
            launchGeneration_.fetch_add(1, std::memory_order_acq_rel);
            hasPendingAppLaunch_.store(false, std::memory_order_release);
            splashWatchStop_.store(true, std::memory_order_release);
            rcmServer_.CancelPendingLaunches();
            if (adoptedTaskId > 0) {
                rcmServer_.SendRemoveWindow(adoptedTaskId, false);
            }
            LogClientMessage(
                L"VmHostSession: user closed boot splash -> cancelled pending launches (adoptedTask=%d)",
                adoptedTaskId);
        };
        cbs.onThemeChanged = [this](bool darkMode, uint8_t r, uint8_t g, uint8_t b) {
            QueueHostThemeSync(darkMode, r, g, b);
        };
        displaySink_->SetCallbacks(std::move(cbs));
        displayOk = true;
    }
    rcmServer_.SetSharedTempPath(cfg.sharedTmpPath);
    rcmServer_.SetWindowsUserPath(cfg.windowsUserPath);
    rcmServer_.SetDisplayConfig(
        metrics.width, metrics.height, metrics.androidDpi,
        metrics.workLeft, metrics.workTop, metrics.workRight, metrics.workBottom,
        metrics.refreshRateHz);
    rcmServer_.ApplyDeveloperMode(cfg.developerModeEnabled);
    rcmServer_.SetGraphicsBackends(gpuOk ? &gpuDevice_ : nullptr, displayOk ? displaySink_ : nullptr);
    const bool virtioHostOk = virtioFsHost_.Start(gpuOk ? &gpuDevice_ : nullptr);
    LogClientMessage(L"OpenWsaVirtioGpu pre-boot setup: gpu=%ls displaySink=%ls virtioHost=%ls (zero wsldevicehost.dll) screen=%ux%u@%uHz winDpi=%u androidDpi=%u",
        gpuOk ? L"OK" : L"FAIL",
        displayOk ? L"OK" : L"FAIL",
        virtioHostOk ? L"OK" : L"FAIL",
        metrics.width, metrics.height, metrics.refreshRateHz, metrics.winDpi, metrics.androidDpi);

    openwsa::service::IWsaService* svc = nullptr;
    HRESULT hr = CoCreateInstance(
        openwsa::service::kClsidWsaServer,
        nullptr,
        CLSCTX_LOCAL_SERVER,
        openwsa::service::kIidIWsaService,
        reinterpret_cast<void**>(&svc));
    if (FAILED(hr) || !svc) {
        LogClientMessage(L"CoCreateInstance(CLSID_WsaServer) failed hr=0x%08lX", static_cast<unsigned long>(hr));
        if (splashActive && displaySink_) {
            displaySink_->StopColdBootSplash();
        }
        rcmServer_.SetGraphicsBackends(nullptr, nullptr);
        if (onGpuStopping_) onGpuStopping_();
        virtioFsHost_.Stop();
        gpuDevice_.Stop();
        return FAILED(hr) ? hr : E_FAIL;
    }

    CoSetProxyBlanket(
        svc,
        RPC_C_AUTHN_DEFAULT,
        RPC_C_AUTHZ_NONE,
        COLE_DEFAULT_PRINCIPAL,
        RPC_C_AUTHN_LEVEL_DEFAULT,
        RPC_C_IMP_LEVEL_IMPERSONATE,
        nullptr,
        EOAC_NONE);

    svc->SetOptionalDiagnosticDataEnabled(cfg.optionalDiagnosticDataEnabled ? 1u : 0u);
    svc->SetSaveOptionalDiagnosticDataEnabled(cfg.saveOptionalDiagnosticData ? 1u : 0u);

    auto* cb = new (std::nothrow) MachineCallbacks(this);
    if (!cb) {
        if (splashActive && displaySink_) {
            displaySink_->StopColdBootSplash();
        }
        svc->Release();
        return E_OUTOFMEMORY;
    }

    ScopedBstr bDiag(cfg.diagnosticsPath);
    ScopedBstr bUserdata(cfg.userdataVhdxPath);
    ScopedBstr bMetadata(cfg.metadataVhdxPath);
    ScopedBstr bDisplay(cfg.displayName);
    ScopedBstr bTmp(cfg.sharedTmpPath);
    ScopedBstr bWinUser(cfg.windowsUserPath);
    ScopedBstr bAnr(cfg.sharedAnrPath);
    ScopedBstr bTomb(cfg.sharedTombstonePath);

    openwsa::service::IVirtualMachine* vm = nullptr;
    hr = svc->StartVirtualMachine(
        cfg.memorySizeBytes,
        bDiag,
        cfg.fstabVersion,
        bUserdata,
        bMetadata,
        bDisplay,
        cfg.optionalDiagnosticDataEnabled ? 1u : 0u,
        cfg.saveOptionalDiagnosticData ? 1u : 0u,
        cfg.localNetworkAccessEnabled ? 1u : 0u,
        cfg.lcdDensity,
        bTmp,
        bWinUser,
        bAnr,
        bTomb,
        0,
        0,
        0,
        cb,
        &vm);
    if (FAILED(hr) || !vm) {
        LogClientMessage(L"StartVirtualMachine failed hr=0x%08lX", static_cast<unsigned long>(hr));
        if (splashActive && displaySink_) {
            displaySink_->StopColdBootSplash();
        }
        cb->Detach();
        cb->Release();
        svc->Release();
        rcmServer_.SetGraphicsBackends(nullptr, nullptr);
        if (onGpuStopping_) onGpuStopping_();
        virtioFsHost_.Stop();
        gpuDevice_.Stop();
        return FAILED(hr) ? hr : E_FAIL;
    }

    GUID vmId{};
    vm->GetId(&vmId);

    BSTR bGuest = nullptr;
    if (SUCCEEDED(vm->GetGuestIpAddress(&bGuest)) && bGuest) {
        guestIp_ = bGuest;
        SysFreeString(bGuest);
    }
    BSTR bHost = nullptr;
    if (SUCCEEDED(vm->GetHostIpAddress(&bHost)) && bHost) {
        hostIp_ = bHost;
        SysFreeString(bHost);
    }
    LONG prefixRaw = 0;
    (void)vm->GetNetworkModeFlag(&prefixRaw); // WslCoreNetworkInfo+0x18 is the IPv4 subnet prefix length (e.g. 20 for NAT, 24 for Mirrored LAN)
    const uint32_t prefixLength = (prefixRaw > 0 && prefixRaw <= 32) ? static_cast<uint32_t>(prefixRaw) : 20u;
    prefixLength_ = prefixLength;
    localNetworkAccessEnabled_ = cfg.localNetworkAccessEnabled;
    // Direct HCS attaches a Hyper-V synthetic NIC on the HCN NAT subnet (172.x.x.x/20),
    // which requires static IP/gateway configuration (is_virtio=0) instead of Mirrored/Virtio DHCP.
    const bool isHcnNat = (prefixLength == 20u && hostIp_.rfind(L"172.", 0) == 0);
    const bool isVirtioNet = cfg.localNetworkAccessEnabled && !isHcnNat;

    wsaService_ = svc;
    vm_ = vm;
    callbacks_ = cb;
    vmId_ = vmId;
    gpuDevice_.SetVmId(vmId_);
    running_.store(true, std::memory_order_release);

    rcmServer_.SetNetworkInfo(guestIp_, hostIp_, prefixLength, isVirtioNet);
    {
        openwsa::devicehost::VirtualDisplayHostOps vdOps{};
        vdOps.sendHotplugDisplay = [this](uint64_t hwcId, uint32_t w, uint32_t h, uint32_t dpi, bool conn) {
            return rcmServer_.SendHotplugDisplay(hwcId, w, h, dpi, conn);
        };
        vdOps.sendUpdateDisplayInfo = [this](uint64_t wsaDispId, uint32_t dpi, int32_t l, int32_t t, int32_t r, int32_t b) {
            return rcmServer_.SendUpdateAndroidDisplayInfo(wsaDispId, dpi, l, t, r, b);
        };
        vdOps.sendUpdateWindow = [this](int32_t tid, uint64_t wsaDispId, int32_t l, int32_t t, int32_t r, int32_t b) {
            return rcmServer_.SendUpdateAndroidWindow(tid, wsaDispId, l, t, r, b);
        };
        vdOps.notifyTaskDisplayBound = [this](
            int32_t tid, uint64_t wsaDispId, int32_t l, int32_t t, int32_t r, int32_t b,
            const std::wstring& title, const std::string& pkg) {
            if (displaySink_) {
                displaySink_->CreateOrUpdateTaskWindow(tid, wsaDispId, l, t, r, b, title, pkg, true);
            }
        };
        vdOps.purgeDisplayCaches = [this](uint64_t hwcDispId) {
            if (displaySink_) {
                displaySink_->PurgeDisplayCaches(hwcDispId);
            }
        };
        vdOps.runGuestShell = [this](const std::string& cmd, std::string& outOutput) {
            return HvSocketProxy::RunGuestAdbShell(VmId(), cmd, outOutput, 2500u, kGuestAdbVsockPort);
        };
        vdOps.queryBridge = [](const std::string& cmd, std::string& outLine) {
            return QueryWsaBridgeLine(kDefaultHostBridgePort, cmd, outLine, 2000u);
        };
        vdOps.getPrimaryWsaDisplayId = [this]() {
            return rcmServer_.PrimaryWsaDisplayId();
        };
        virtualDisplays_.Start(std::move(vdOps), metrics.width, metrics.height, metrics.androidDpi);
        rcmServer_.SetShellTaskObserver(
            [this](int32_t tid, uint64_t wsaDispId, int32_t l, int32_t t, int32_t r, int32_t b,
                   const std::wstring& title, const std::string& pkg, bool visible) {
                return virtualDisplays_.OnShellTaskEvent(tid, wsaDispId, l, t, r, b, title, pkg, visible);
            },
            [this](int32_t tid) {
                virtualDisplays_.OnTaskClosed(tid);
            },
            [this]() {
                virtualDisplays_.ResetForGuestRestart();
            });
        rcmServer_.SetHwcDisplayTaskResolver(
            [this](uint64_t hwcDispId) {
                return virtualDisplays_.GetBoundTaskForHwcDisplay(hwcDispId);
            });
    }
#ifdef OPENWSA_A17_NATIVE
    const bool bridgeProxyOk = serialBroker_.Start(common::BuildA17SerialPipeName(vmId_, false),
        common::BuildA17SerialPipeName(vmId_, true), kDefaultHostBridgePort);
    rcmServer_.SetSerialInput([this](const std::vector<uint8_t>& packet) { return serialBroker_.SendInput(packet); });
#endif
    const bool rcmOk = rcmServer_.Start(vmId_);

    const HostNetworkBridgePolicy bridgePolicy = HostWifiBridge::LoadBridgePolicy();
    const bool btOk = bridgePolicy.bluetoothBridgeEnabled
        ? btBridge_.Start(vmId_, kGuestBluetoothBridgePort)
        : false;
    const bool wifiOk = bridgePolicy.mirrorHostWifiEnabled
        ? wifiBridge_.Start(vmId_, kGuestWifiBridgePort)
        : false;
    LogClientMessage(
        L"Host bridges: bluetooth=%ls(enabled=%u) wifi=%ls(enabled=%u) bidirLan=%u",
        btOk ? L"OK" : L"OFF",
        bridgePolicy.bluetoothBridgeEnabled ? 1u : 0u,
        wifiOk ? L"OK" : L"OFF",
        bridgePolicy.mirrorHostWifiEnabled ? 1u : 0u,
        bridgePolicy.bidirectionalLanBridgeEnabled ? 1u : 0u);
#ifndef OPENWSA_A17_NATIVE
    const bool bridgeProxyOk = bridgeProxy_.Start(
        vmId_, kDefaultHostBridgePort, kGuestBridgeVsockPort);
#endif
    if (developerMode_) {
        const bool proxyOk = adbProxy_.Start(vmId_, adbPort_, kGuestAdbVsockPort);
        LogClientMessage(
            L"VM started: guestIp=%ls/%u hostIp=%ls localNetCfg=%u isVirtio=%u rcm=%ls loopbackAdbProxy=%ls port=%u bridgeProxy=%ls bridgePort=%u",
            guestIp_.c_str(),
            prefixLength,
            hostIp_.c_str(),
            cfg.localNetworkAccessEnabled ? 1u : 0u,
            isVirtioNet ? 1u : 0u,
            rcmOk ? L"OK" : L"FAIL",
            proxyOk ? L"OK" : L"FAIL",
            adbPort_,
            bridgeProxyOk ? L"OK" : L"FAIL",
            kDefaultHostBridgePort);
    } else {
        LogClientMessage(
            L"VM started: guestIp=%ls/%u hostIp=%ls localNetCfg=%u isVirtio=%u rcm=%ls bridgeProxy=%ls bridgePort=%u (devMode=off)",
            guestIp_.c_str(),
            prefixLength,
            hostIp_.c_str(),
            cfg.localNetworkAccessEnabled ? 1u : 0u,
            isVirtioNet ? 1u : 0u,
            rcmOk ? L"OK" : L"FAIL",
            bridgeProxyOk ? L"OK" : L"FAIL",
            kDefaultHostBridgePort);
    }
    StartThemeSyncWorker();
    if (bridgeProxyOk) {
        StartBridgeAppsSync();
    }
    if (displaySink_ && displaySink_->IsColdBootSplashActive()) {
        StartBootSplashWatcher();
    }
    return S_OK;
}

HRESULT VmHostSession::StartSessionFromEnv(bool showBootSplash, void (*onExited)()) noexcept {
    ClientVmConfig cfg = LoadConfigFromEnvironment();
    cfg.showBootSplash = showBootSplash;
    return Start(cfg, onExited);
}

HRESULT VmHostSession::RestartSessionFromEnv(void (*onExited)()) noexcept {
    Shutdown();
    return StartSessionFromEnv(true, onExited);
}

HRESULT VmHostSession::Shutdown() noexcept {
    openwsa::service::IVirtualMachine* vm = nullptr;
    openwsa::service::IWsaService* svc = nullptr;
    MachineCallbacks* cb = nullptr;
    LogClientMessage(L"VmHostSession::Shutdown: stopping adbProxy & rcmServer...");
    StopBootSplashWatcher(true);
    hasPendingAppLaunch_.store(false, std::memory_order_release);
    bridgeSubConfirmed_.store(false, std::memory_order_release);
    StopThemeSyncWorker();
    StopBridgeAppsSync();
    rcmServer_.SetShellTaskObserver(nullptr, nullptr);
    virtualDisplays_.Stop();
    {
        std::lock_guard lock(mutex_);
        running_.store(false, std::memory_order_release);
        wifiBridge_.Stop();
        btBridge_.Stop();
        serialBroker_.Stop();
        bridgeProxy_.Stop();
        adbProxy_.Stop();
        rcmServer_.Stop();
        vm = vm_;
        vm_ = nullptr;
        svc = wsaService_;
        wsaService_ = nullptr;
        cb = callbacks_;
        callbacks_ = nullptr;
        vmId_ = {};
        guestIp_.clear();
        hostIp_.clear();
    }

    // Stop host presentation first so no new frames enter DisplayHost, then terminate
    // the VM while OpenWsaVirtioHost is still responsive to vmwp's CbStop/CbTeardown
    // RPCs (avoiding vmwp's 15s FlexibleIov disconnect timeout).
    LogClientMessage(L"VmHostSession::Shutdown: stopping displaySink (frames=%llu nonBlack=%u)...",
        static_cast<unsigned long long>(displaySink_ ? displaySink_->PresentedFrameCount() : 0ULL),
        (displaySink_ && displaySink_->HasNonBlackFrame()) ? 1u : 0u);
    rcmServer_.SetGraphicsBackends(nullptr, nullptr);
    if (onGpuStopping_) {
        onGpuStopping_();
    }

    HRESULT hr = S_OK;
    if (vm) {
        LogClientMessage(L"VmHostSession::Shutdown: calling vm->Terminate()...");
        hr = vm->Terminate();
        LogClientMessage(L"VmHostSession::Shutdown: vm->Terminate() hr=0x%08lX", static_cast<unsigned long>(hr));
        vm->Release();
    }

    LogClientMessage(L"VmHostSession::Shutdown: tearing down virtioHost & gpuDevice...");
    virtioFsHost_.Stop();
    gpuDevice_.Stop();
    if (cb) {
        cb->Detach();
        cb->Release();
    }
    if (svc) {
        svc->Release();
    }
    LogClientMessage(L"VmHostSession::Shutdown: complete");
    return hr;
}

bool VmHostSession::ApplyDeveloperMode(bool enabled) noexcept {
    std::lock_guard lock(mutex_);
    developerMode_ = enabled;
    rcmServer_.ApplyDeveloperMode(enabled);
    if (!running_.load(std::memory_order_acquire)) {
        return true;
    }
    if (enabled) {
        if (!adbProxy_.IsRunning()) {
            return adbProxy_.Start(vmId_, adbPort_, kGuestAdbVsockPort);
        }
        return true;
    }
    adbProxy_.Stop();
    return true;
}

void VmHostSession::SetFixedFocusMode(bool independent) noexcept {
    if (displaySink_) {
        displaySink_->SetFixedFocusMode(independent);
    }
}

void VmHostSession::LaunchUri(const std::wstring& uriOrPkg) noexcept {
    if (displaySink_) {
        displaySink_->ClearSplashCancelSuppression();
    }
    const uint64_t myLaunchGen = launchGeneration_.fetch_add(1, std::memory_order_acq_rel) + 1;
    if (!uriOrPkg.empty()) {
        hasPendingAppLaunch_.store(true, std::memory_order_release);
        // 2A Resume-Mode Splash: if user cancelled the initial boot splash while Android is still booting
        // and now re-launches an app, resume directly from the 4 colored tiles + Bugdroid peek (>=1 full peek)!
        // If Android has already finished booting, skip the splash and open the app window directly!
        const bool alreadyShowingApps =
            (displaySink_ && displaySink_->HasNonBlackFrame());
        const bool vmStillBooting =
            !alreadyShowingApps &&
            (running_.load(std::memory_order_acquire) || starting_.load(std::memory_order_acquire)) &&
            !(rcmServer_.IsSysPrepDone() && bridgeSubConfirmed_.load(std::memory_order_acquire));
        if (vmStillBooting && displaySink_ && !displaySink_->IsColdBootSplashActive()) {
            LogClientMessage(
                L"VmHostSession::LaunchUri: VM still booting after splash cancel -> resuming 2A color-tile splash for '%ls'",
                uriOrPkg.c_str());
            displaySink_->StartColdBootSplash(true);
            StartBootSplashWatcher();
        }
    }
    rcmServer_.QueueLaunchUri(uriOrPkg);

    // Extract Android package name from wsa://<pkg> or bare <pkg> and dispatch via WsaBridge
    // when legacy UserApp/SystemApp Intents RCM channel is not connected (e.g. Android 15).
    std::wstring pkg = uriOrPkg;
    if (pkg.rfind(L"wsa://", 0) == 0 || pkg.rfind(L"WSA://", 0) == 0) {
        pkg = pkg.substr(6);
    } else if (pkg.find(L"://") != std::wstring::npos) {
        return; // non-package deeplink (e.g. wsa-client://)
    }
    const size_t cut = pkg.find_first_of(L"/?#");
    if (cut != std::wstring::npos) {
        pkg.resize(cut);
    }
    if (pkg.empty() || pkg.find(L'.') == std::wstring::npos) {
        return;
    }
    std::string pkgUtf8;
    pkgUtf8.reserve(pkg.size());
    for (wchar_t ch : pkg) {
        if ((ch >= L'a' && ch <= L'z') || (ch >= L'A' && ch <= L'Z') ||
            (ch >= L'0' && ch <= L'9') || ch == L'.' || ch == L'_') {
            pkgUtf8.push_back(static_cast<char>(ch));
        } else {
            return;
        }
    }

    if (const int32_t existingTaskId = virtualDisplays_.FindActiveTaskByPackage(pkgUtf8); existingTaskId > 0) {
        LogClientMessage(
            L"VmHostSession::LaunchUri: pkg='%hs' already active in VirtualDisplay task=%d -> focusing instead of re-launching on Display 0",
            pkgUtf8.c_str(), existingTaskId);
        if (displaySink_) {
            displaySink_->FocusTaskWindow(existingTaskId);
        }
        return;
    }

    std::thread([this, pkgUtf8, myLaunchGen]() {
        // ZERO-MIGRATION DIRECT-DISPLAY FAST PATH:
        // If Android is already booted and a pre-warmed standby EMU_display_N is parked, launch the app
        // natively onto --display <androidDisplayId> --windowingMode 1 via direct vsock shell!
        // Skips Display-0 spawn, skips move-stack, skips Surface/EGL rebuild, and renders 1:1 on Frame 1!
        int32_t standbyAndroidDisp = -1;
        uint64_t standbyWsaDisp = 0;
        uint64_t standbyHwcId = 0;
        if (rcmServer_.IsSysPrepDone() &&
            virtualDisplays_.PeekStandbyDisplay(standbyAndroidDisp, standbyWsaDisp, standbyHwcId) &&
            standbyAndroidDisp > 0) {
            virtualDisplays_.PrepareStandbyForPackage(pkgUtf8);
            const ULONGLONG t0 = GetTickCount64();
            // Prefer in-process system_server WsaBridge VD_LAUNCH (<2ms, works even with ADB=0 / devMode=off!)
            std::string bReply;
            const std::string bCmd = "VD_LAUNCH " + pkgUtf8 + " " + std::to_string(standbyAndroidDisp);
            const bool bridgeOk = QueryWsaBridgeLine(kDefaultHostBridgePort, bCmd, bReply, 2500u);
            if (bridgeOk && bReply.rfind("OK VD_LAUNCH", 0) == 0) {
                LogClientMessage(
                    L"DirectLaunch: pkg='%hs' launched natively via WsaBridge on standby EMU_display_%llu (androidDisplay=%d) in %llums (ZERO migration!)",
                    pkgUtf8.c_str(),
                    static_cast<unsigned long long>(standbyHwcId),
                    standbyAndroidDisp,
                    static_cast<unsigned long long>(GetTickCount64() - t0));
                return;
            }
            std::string out;
            if (!bridgeOk || bReply == "ERR CMD") {
                const std::string cmd =
                    "c=$(cmd package resolve-activity --brief -a android.intent.action.MAIN -c android.intent.category.LAUNCHER " +
                    pkgUtf8 +
                    " | tail -n 1); [ -n \"$c\" ] && [ \"$c\" != \"No activity found\" ] && "
                    "cmd activity start-activity --display " + std::to_string(standbyAndroidDisp) +
                    " --windowingMode 1 -a android.intent.action.MAIN -c android.intent.category.LAUNCHER -f 0x10200000 -n \"$c\"";
                if (HvSocketProxy::RunGuestAdbShell(VmId(), cmd, out, 2500u, kGuestAdbVsockPort) &&
                    out.find("Starting:") != std::string::npos) {
                    LogClientMessage(
                        L"DirectLaunch: pkg='%hs' launched natively on standby EMU_display_%llu (androidDisplay=%d) in %llums (ZERO migration!)",
                        pkgUtf8.c_str(),
                        static_cast<unsigned long long>(standbyHwcId),
                        standbyAndroidDisp,
                        static_cast<unsigned long long>(GetTickCount64() - t0));
                    return;
                }
            }
            LogClientMessage(
                L"DirectLaunch: fallback to WsaBridge for pkg='%hs' (bridge='%hs' adb='%hs')",
                pkgUtf8.c_str(), bReply.c_str(), out.c_str());
        }

        // Retry up to 45s while Android 15 cold-boots & unlocks User 0; abort early if cancelled or Intents connects.
        bool loggedErr = false;
        for (int attempt = 0; attempt < 90; ++attempt) {
            if (launchGeneration_.load(std::memory_order_acquire) != myLaunchGen) {
                LogClientMessage(L"BridgeLaunch: cancelled pkg='%hs' (attempt=%d)", pkgUtf8.c_str(), attempt + 1);
                return;
            }
            if (rcmServer_.IsIntentsConnected()) {
                return;
            }
            SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            if (s != INVALID_SOCKET) {
                DWORD tvMs = 3000;
                setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tvMs), sizeof(tvMs));
                setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&tvMs), sizeof(tvMs));

                sockaddr_in addr{};
                addr.sin_family = AF_INET;
                addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
                addr.sin_port = htons(kDefaultHostBridgePort);

                if (connect(s, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == 0) {
                    if (launchGeneration_.load(std::memory_order_acquire) != myLaunchGen) {
                        closesocket(s);
                        LogClientMessage(L"BridgeLaunch: cancelled before send pkg='%hs'", pkgUtf8.c_str());
                        return;
                    }
                    const std::string req = "LAUNCH " + pkgUtf8 + "\nQUIT\n";
                    if (send(s, req.data(), static_cast<int>(req.size()), 0) > 0) {
                        char respBuf[256]{};
                        const int n = recv(s, respBuf, static_cast<int>(sizeof(respBuf) - 1), 0);
                        if (n > 0) {
                            std::string reply(respBuf, static_cast<size_t>(n));
                            while (!reply.empty() && (reply.back() == '\r' || reply.back() == '\n')) {
                                reply.pop_back();
                            }
                            closesocket(s);
                            if (reply.rfind("OK ", 0) == 0) {
                                LogClientMessage(L"BridgeLaunch: pkg='%hs' reply='%hs' (attempt=%d)",
                                    pkgUtf8.c_str(), reply.c_str(), attempt + 1);
                                return;
                            }
                            // Direct Boot race (ERR NO_LAUNCH_INTENT before User 0 unlock): keep retrying!
                            if (!loggedErr) {
                                loggedErr = true;
                                LogClientMessage(L"BridgeLaunch: pkg='%hs' transient reply='%hs' -> retrying until User 0 unlock...",
                                    pkgUtf8.c_str(), reply.c_str());
                            }
                            Sleep(500);
                            continue;
                        }
                    }
                }
                closesocket(s);
            }
            Sleep(500);
        }
        LogClientMessage(L"BridgeLaunch: timed out waiting for WsaBridge for pkg='%hs'", pkgUtf8.c_str());
    }).detach();
}

GUID VmHostSession::VmId() const noexcept {
    std::lock_guard lock(mutex_);
    return vmId_;
}

std::wstring VmHostSession::GuestIp() const noexcept {
    std::lock_guard lock(mutex_);
    return guestIp_;
}

std::wstring VmHostSession::HostIp() const noexcept {
    std::lock_guard lock(mutex_);
    return hostIp_;
}

void VmHostSession::StartBridgeAppsSync() noexcept {
    StopBridgeAppsSync();
    bridgeSyncStop_.store(false, std::memory_order_release);
    bridgeSyncThread_ = std::thread([this]() { BridgeAppsSyncThreadMain(); });
}

void VmHostSession::StopBridgeAppsSync() noexcept {
    bridgeSyncStop_.store(true, std::memory_order_release);
    if (bridgeSyncThread_.joinable()) {
        if (bridgeSyncThread_.get_id() == std::this_thread::get_id()) {
            bridgeSyncThread_.detach();
        } else {
            bridgeSyncThread_.join();
        }
    }
}

bool VmHostSession::RunSingleBridgeAppsSync() noexcept {
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) {
        return false;
    }
    DWORD tvMs = 10000;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tvMs), sizeof(tvMs));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&tvMs), sizeof(tvMs));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(kDefaultHostBridgePort);

    if (connect(s, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
        closesocket(s);
        return false;
    }

    static constexpr char kReq[] = "APPS\nQUIT\n";
    if (send(s, kReq, static_cast<int>(sizeof(kReq) - 1), 0) <= 0) {
        closesocket(s);
        return false;
    }

    std::string line;
    line.reserve(65536);
    char buf[16384];
    for (;;) {
        const int n = recv(s, buf, static_cast<int>(sizeof(buf)), 0);
        if (n <= 0) break;
        line.append(buf, static_cast<size_t>(n));
        const size_t nl = line.find('\n');
        if (nl != std::string::npos) {
            line.resize(nl);
            break;
        }
        if (line.size() > 16u * 1024u * 1024u) {
            break;
        }
    }
    closesocket(s);

    while (!line.empty() && line.back() == '\r') {
        line.pop_back();
    }
    if (line.rfind("APPS_JSON ", 0) != 0) {
        return false;
    }

    bool iconsChanged = false;
    const size_t count = appsSync_.SyncFromWsaBridgeJson(line.substr(10), &iconsChanged);
    if (count > 0 && iconsChanged && displaySink_) {
        displaySink_->RefreshAllWindowIcons();
    }
    return count > 0;
}

#ifdef OPENWSA_A17_NATIVE
namespace {
struct GuestWindowTask {
    std::string package;
    std::wstring title;
    int32_t display, left, top, right, bottom;
    uint64_t physicalDisplay;
    bool visible;
    bool operator==(const GuestWindowTask&) const = default;
};
using WindowTasks = std::unordered_map<int32_t, GuestWindowTask>;

bool ReadGuestWindowTasks(WindowTasks& tasks) noexcept {
    using namespace winrt::Windows::Data::Json;
    std::string reply;
    if (!QueryWsaBridgeLine(kDefaultHostBridgePort, "TASKS", reply, 2500, 256 * 1024) ||
        reply.rfind("TASKS ", 0) != 0) return false;
    try {
        const auto array = JsonArray::Parse(winrt::to_hstring(reply.substr(6)));
        WindowTasks parsed;
        for (const auto& value : array) {
            const auto obj = value.GetObject();
            auto integer = [&](const wchar_t* key) {
                const double n = obj.GetNamedNumber(key);
                if (!std::isfinite(n) || std::trunc(n) != n || n < INT32_MIN || n > INT32_MAX)
                    throw winrt::hresult_invalid_argument{};
                return static_cast<int32_t>(n);
            };
            GuestWindowTask row{};
            const int32_t id = integer(L"taskId");
            row.package = winrt::to_string(obj.GetNamedString(L"packageName"));
            row.title = obj.GetNamedString(L"title");
            row.display = integer(L"displayId");
            row.left = integer(L"left");
            row.top = integer(L"top");
            row.right = integer(L"right");
            row.bottom = integer(L"bottom");
            row.visible = obj.GetNamedBoolean(L"visible");
            const auto phys = winrt::to_string(obj.GetNamedString(L"physicalDisplayId"));
            const auto result = std::from_chars(phys.data(), phys.data() + phys.size(), row.physicalDisplay);
            if (id <= 0 || row.package.empty() || result.ec != std::errc{} ||
                result.ptr != phys.data() + phys.size() || !parsed.emplace(id, std::move(row)).second)
                return false;
        }
        tasks.swap(parsed);
        return true;
    } catch (...) {
        return false;
    }
}
} // namespace
#endif

void VmHostSession::BridgeAppsSyncThreadMain() noexcept {
    auto configureNetwork = [this]() {
        std::string command;
        {
            std::lock_guard lock(mutex_);
            if (guestIp_.empty() || hostIp_.empty()) return false;
            // Both addresses come from the HCN endpoint and contain only ASCII digits and dots.
            auto ipv4 = [](const std::wstring& address) {
                std::string result;
                for (wchar_t ch : address) result.push_back(static_cast<char>(ch));
                return result;
            };
            command = "NETCFG " + ipv4(guestIp_) + " " + std::to_string(prefixLength_) +
                " " + ipv4(hostIp_) + (localNetworkAccessEnabled_ ? " 0" : " 1");
        }
        std::string reply;
        const bool received = QueryWsaBridgeLine(kDefaultHostBridgePort, command, reply, 3000u);
        LogClientMessage(L"BridgeAppsSync: %hs -> %hs", command.c_str(), reply.c_str());
        return received && reply.rfind("OK NETCFG ", 0) == 0;
    };
#ifdef OPENWSA_A17_NATIVE
    const HRESULT apartment = RoInitialize(RO_INIT_MULTITHREADED);
    WindowTasks knownTasks;
    ULONGLONG reconcileAt = 0;
    auto syncTasks = [&]() {
        WindowTasks tasks;
        if (!ReadGuestWindowTasks(tasks)) return false;
        bool pendingPrimary = false;
        for (const auto& [id, t] : tasks) {
            if (t.display == 0 && t.physicalDisplay) rcmServer_.SetPrimaryWsaDisplayId(t.physicalDisplay);
        }
        for (const auto& [id, t] : tasks) {
            auto prev = knownTasks.find(id);
            const bool needsDisplay = t.display == 0 && !virtualDisplays_.GetTaskVirtualDisplayId(id);
            pendingPrimary |= needsDisplay;
            if (prev != knownTasks.end() && prev->second == t && !(t.visible && needsDisplay)) continue;
            if (prev == knownTasks.end() || prev->second.visible != t.visible || prev->second.display != t.display)
                LogClientMessage(L"A17 task %d pkg=%hs visible=%d display=%d physical=%llu",
                    id, t.package.c_str(), t.visible, t.display, static_cast<unsigned long long>(t.physicalDisplay));
            const bool managed = virtualDisplays_.OnShellTaskEvent(id, t.physicalDisplay,
                t.left, t.top, t.right, t.bottom, t.title, t.package, t.visible);
            if (!managed && displaySink_) displaySink_->CreateOrUpdateTaskWindow(id, t.physicalDisplay,
                t.left, t.top, t.right, t.bottom, t.title, t.package, t.visible);
        }
        for (const auto& [id, t] : knownTasks) {
            if (tasks.contains(id)) continue;
            virtualDisplays_.OnTaskClosed(id);
            if (displaySink_) displaySink_->DestroyTaskWindow(id);
        }
        knownTasks.swap(tasks);
        // Stock keyguard can uncover an existing task without a stack-change callback.
        // Stop reconciliation as soon as the visible tasks have their dedicated displays.
        reconcileAt = pendingPrimary ? GetTickCount64() + 3000 : 0;
        return true;
    };
#endif
    // Give Android a moment to finish booting WsaBridge, then subscribe to SUB for zero-polling APPS_CHANGED events.
    while (!bridgeSyncStop_.load(std::memory_order_acquire) && running_.load(std::memory_order_acquire)) {
        SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (s == INVALID_SOCKET) {
            Sleep(1000);
            continue;
        }
        DWORD tvMs = 1000;
        setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tvMs), sizeof(tvMs));
        setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&tvMs), sizeof(tvMs));

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = htons(kDefaultHostBridgePort);

        if (connect(s, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
            closesocket(s);
            Sleep(1000);
            continue;
        }

        static constexpr char kSub[] = "SUB\n";
        if (send(s, kSub, static_cast<int>(sizeof(kSub) - 1), 0) <= 0) {
            closesocket(s);
            Sleep(1000);
            continue;
        }

        // Wait for OK SUB before running initial full OpenWsaApps sync
        std::string buf;
        char chunk[512];
        bool subConfirmed = false;
#ifdef OPENWSA_A17_NATIVE
        bool refreshTasks = false;
        unsigned networkAttempts = 0;
        ULONGLONG nextNetworkAttempt = 0;
#endif
        while (!bridgeSyncStop_.load(std::memory_order_acquire) && running_.load(std::memory_order_acquire)) {
#ifdef OPENWSA_A17_NATIVE
            if (subConfirmed && networkAttempts < 8 && GetTickCount64() >= nextNetworkAttempt) {
                ++networkAttempts;
                if (configureNetwork()) networkAttempts = 8;
                nextNetworkAttempt = GetTickCount64() + 1000ULL * networkAttempts;
            }
#endif
            const int n = recv(s, chunk, static_cast<int>(sizeof(chunk)), 0);
            if (n > 0) {
                buf.append(chunk, static_cast<size_t>(n));
                size_t nl = 0;
                while ((nl = buf.find('\n')) != std::string::npos) {
                    std::string line = buf.substr(0, nl);
                    buf.erase(0, nl + 1);
                    if (!line.empty() && line.back() == '\r') line.pop_back();
                    if (line == "OK SUB") {
                        subConfirmed = true;
                        bridgeSubConfirmed_.store(true, std::memory_order_release);
#ifdef OPENWSA_A17_NATIVE
                        refreshTasks = true;
#endif
                        // NOTE: Initial boot theme sync is already applied pre-launch (~t+14s, before any app opens)
                        // by WsaClient's ClientSysUiBridge -> OpenWsaSystemUI (FabricatedOverlay + UiModeManager).
                        // Skipping a redundant second VD_THEME push here (~t+34s) prevents post-boot UI flicker
                        // on already-open apps like Google Play Store; live Windows theme changes still sync via QueueHostThemeSync.
                        // Sync Windows host IANA timezone AND static HCN NAT IPv4 config immediately via WsaBridge.
                        // Pushing NETCFG through system_server's EthernetManager guarantees Android 15 eth0 gets
                        // its exact HCN-allocated IPv4/gateway/DNS on every boot (even right after Factory Reset).
                        std::thread([this, configureNetwork]() {
                            if (bridgeSyncStop_.load(std::memory_order_acquire) ||
                                !running_.load(std::memory_order_acquire)) {
                                return;
                            }
                            const std::string hostTz = openwsa::common::QueryHostIanaTimeZoneUtf8();
                            if (!hostTz.empty()) {
                                std::string tzReply;
                                const bool tzOk = QueryWsaBridgeLine(
                                    kDefaultHostBridgePort, "VD_TIMEZONE " + hostTz, tzReply, 2500u);
                                LogClientMessage(L"BridgeAppsSync: VD_TIMEZONE %hs -> ok=%u reply='%hs'",
                                    hostTz.c_str(), tzOk ? 1u : 0u, tzReply.c_str());
                            }
#ifndef OPENWSA_A17_NATIVE
                            configureNetwork();
#endif
                        }).detach();
                        // Defer initial Start Menu shortcut/icon bulk sync by 12s so it never competes
                        // with Android 15 + GMS cold-boot CPU burst while the user opens their first app!
                        std::thread([this]() {
                            for (int i = 0; i < 60 && !bridgeSyncStop_.load(std::memory_order_acquire) &&
                                            running_.load(std::memory_order_acquire); ++i) {
                                Sleep(200);
                            }
                            if (!bridgeSyncStop_.load(std::memory_order_acquire) &&
                                running_.load(std::memory_order_acquire)) {
                                RunSingleBridgeAppsSync();
                            }
                        }).detach();
#ifdef OPENWSA_A17_NATIVE
                    } else if (line == "TASKS_CHANGED" && subConfirmed) {
                        refreshTasks = true;
#endif
                    } else if (line == "APPS_CHANGED") {
                        LogClientMessage(L"BridgeAppsSync: received APPS_CHANGED, syncing OpenWsaApps & icons...");
                        RunSingleBridgeAppsSync();
                    }
                }
#ifdef OPENWSA_A17_NATIVE
                if (refreshTasks) refreshTasks = !syncTasks();
#endif
            } else if (n == 0) {
                break;
            } else {
                const int err = WSAGetLastError();
                if (err == WSAETIMEDOUT) {
#ifdef OPENWSA_A17_NATIVE
                    if (refreshTasks || (subConfirmed && reconcileAt && GetTickCount64() >= reconcileAt))
                        refreshTasks = !syncTasks();
#endif
                    continue; // periodic wake to check bridgeSyncStop_
                }
                break;
            }
        }

        closesocket(s);
        if (!bridgeSyncStop_.load(std::memory_order_acquire)) {
            Sleep(subConfirmed ? 1000 : 1500);
        }
    }
#ifdef OPENWSA_A17_NATIVE
    if (SUCCEEDED(apartment)) RoUninitialize();
#endif
}

void VmHostSession::StartBootSplashWatcher() noexcept {
    std::lock_guard watchLock(splashWatchMutex_);
    splashWatchStop_.store(true, std::memory_order_release);
    if (splashWatchThread_.joinable()) {
        splashWatchThread_.join();
    }
    splashWatchStop_.store(false, std::memory_order_release);
    splashWatchThread_ = std::thread([this]() {
        const ULONGLONG t0 = GetTickCount64();
        while (!splashWatchStop_.load(std::memory_order_acquire) &&
               (running_.load(std::memory_order_acquire) || starting_.load(std::memory_order_acquire)) &&
               displaySink_ && displaySink_->IsColdBootSplashActive()) {
            const ULONGLONG elapsed = GetTickCount64() - t0;
            const bool waitingForApp = hasPendingAppLaunch_.load(std::memory_order_acquire);
            const bool bareSystemReady =
                !waitingForApp &&
                rcmServer_.IsSysPrepDone() &&
                bridgeSubConfirmed_.load(std::memory_order_acquire);
            const ULONGLONG maxWaitMs = waitingForApp ? 60000ULL : 45000ULL;
            if (bareSystemReady || elapsed >= maxWaitMs) {
                LogClientMessage(
                    L"BootSplashWatcher: bare/fallback ready (waitingForApp=%u sysPrep=%u bridgeSub=%u elapsed=%llums) -> NotifyColdBootBareReady",
                    waitingForApp ? 1u : 0u,
                    rcmServer_.IsSysPrepDone() ? 1u : 0u,
                    bridgeSubConfirmed_.load(std::memory_order_acquire) ? 1u : 0u,
                    static_cast<unsigned long long>(elapsed));
                if (displaySink_) {
                    displaySink_->NotifyColdBootBareReady();
                }
                return;
            }
            Sleep(80);
        }
    });
}

void VmHostSession::StopBootSplashWatcher(bool closeSplash) noexcept {
    {
        std::lock_guard watchLock(splashWatchMutex_);
        splashWatchStop_.store(true, std::memory_order_release);
        if (splashWatchThread_.joinable()) {
            splashWatchThread_.join();
        }
    }
    if (closeSplash && displaySink_) {
        displaySink_->StopColdBootSplash();
    }
}

void VmHostSession::StartThemeSyncWorker() noexcept {
    StopThemeSyncWorker();
    {
        std::lock_guard lock(themeSyncMutex_);
        themeSyncStop_ = false;
        themeSyncPending_ = false;
    }
    themeSyncThread_ = std::thread(&VmHostSession::ThemeSyncThreadMain, this);
}

void VmHostSession::StopThemeSyncWorker() noexcept {
    {
        std::lock_guard lock(themeSyncMutex_);
        themeSyncStop_ = true;
        themeSyncPending_ = false;
    }
    themeSyncCv_.notify_all();
    if (themeSyncThread_.joinable()) {
        if (themeSyncThread_.get_id() == std::this_thread::get_id()) {
            themeSyncThread_.detach();
        } else {
            themeSyncThread_.join();
        }
    }
}

void VmHostSession::QueueHostThemeSync(bool darkMode, uint8_t accentR, uint8_t accentG, uint8_t accentB) noexcept {
    {
        std::lock_guard lock(themeSyncMutex_);
        if (themeSyncStop_) {
            return;
        }
        if (hasSyncedTheme_ &&
            lastSyncedThemeDark_ == darkMode &&
            lastSyncedAccentR_ == accentR &&
            lastSyncedAccentG_ == accentG &&
            lastSyncedAccentB_ == accentB) {
            return;
        }
        pendingThemeDark_ = darkMode;
        pendingAccentR_ = accentR;
        pendingAccentG_ = accentG;
        pendingAccentB_ = accentB;
        themeSyncPending_ = true;
    }
    themeSyncCv_.notify_one();
}

void VmHostSession::QueueInitialHostThemeSync() noexcept {
    bool darkMode = false;
    {
        DWORD val = 1;
        DWORD sz = sizeof(val);
        DWORD type = 0;
        if (RegGetValueW(
                HKEY_CURRENT_USER,
                L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                L"AppsUseLightTheme",
                RRF_RT_REG_DWORD,
                &type,
                &val,
                &sz) == ERROR_SUCCESS) {
            darkMode = (val == 0);
        }
    }
    uint8_t r = 0, g = 120, b = 212;
    {
        DWORD dwmAccent = 0;
        DWORD sz = sizeof(dwmAccent);
        DWORD type = 0;
        if (RegGetValueW(
                HKEY_CURRENT_USER,
                L"Software\\Microsoft\\Windows\\DWM",
                L"AccentColor",
                RRF_RT_REG_DWORD,
                &type,
                &dwmAccent,
                &sz) == ERROR_SUCCESS) {
            r = static_cast<uint8_t>(dwmAccent & 0xFFu);
            g = static_cast<uint8_t>((dwmAccent >> 8) & 0xFFu);
            b = static_cast<uint8_t>((dwmAccent >> 16) & 0xFFu);
        } else if (RegGetValueW(
                HKEY_CURRENT_USER,
                L"Software\\Microsoft\\Windows\\DWM",
                L"ColorizationColor",
                RRF_RT_REG_DWORD,
                &type,
                &dwmAccent,
                &sz) == ERROR_SUCCESS) {
            r = static_cast<uint8_t>((dwmAccent >> 16) & 0xFFu);
            g = static_cast<uint8_t>((dwmAccent >> 8) & 0xFFu);
            b = static_cast<uint8_t>(dwmAccent & 0xFFu);
        }
    }
    QueueHostThemeSync(darkMode, r, g, b);
}

void VmHostSession::ThemeSyncThreadMain() noexcept {
    for (;;) {
        bool darkMode = false;
        uint8_t r = 0, g = 120, b = 212;
        {
            std::unique_lock lock(themeSyncMutex_);
            themeSyncCv_.wait(lock, [this]() { return themeSyncStop_ || themeSyncPending_; });
            if (themeSyncStop_) {
                return;
            }
            // Brief 120ms coalesce window if user is dragging Windows color picker
            themeSyncPending_ = false;
            lock.unlock();
            {
                std::unique_lock wlock(themeSyncMutex_);
                themeSyncCv_.wait_for(wlock, std::chrono::milliseconds(120), [this]() { return themeSyncStop_; });
                if (themeSyncStop_) {
                    return;
                }
                darkMode = pendingThemeDark_;
                r = pendingAccentR_;
                g = pendingAccentG_;
                b = pendingAccentB_;
                themeSyncPending_ = false;
                if (hasSyncedTheme_ &&
                    lastSyncedThemeDark_ == darkMode &&
                    lastSyncedAccentR_ == r &&
                    lastSyncedAccentG_ == g &&
                    lastSyncedAccentB_ == b) {
                    continue;
                }
            }
        }

        if (!running_.load(std::memory_order_acquire)) {
            continue;
        }
        const GUID id = VmId();
        if (id == GUID_NULL) {
            continue;
        }

        char hexRgb[8]{};
        std::snprintf(hexRgb, sizeof(hexRgb), "%02X%02X%02X",
            static_cast<unsigned>(r), static_cast<unsigned>(g), static_cast<unsigned>(b));
        const auto nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();

        // Prefer in-process system_server WsaBridge VD_THEME (works 100% with ADB=0 / devMode=off!)
        bool ok = false;
        std::string bReply;
        const std::string bCmd = std::string("VD_THEME ") + (darkMode ? "1 " : "0 ") + hexRgb;
        if (QueryWsaBridgeLine(kDefaultHostBridgePort, bCmd, bReply, 2500u) &&
            bReply.rfind("OK VD_THEME", 0) == 0) {
            ok = true;
        } else {
            // Sync BOTH Android Dark/Light mode (UiModeManager) AND Android 15 Material You Monet
            // dynamic accent palette (VIBRANT style preserves true vivid Windows accent colors!).
            std::string cmd = "cmd uimode night ";
            cmd += darkMode ? "yes" : "no";
            cmd += " && settings put secure theme_customization_overlay_packages "
                   "'{\"android.theme.customization.color_source\":\"preset\","
                   "\"android.theme.customization.system_palette\":\"";
            cmd += hexRgb;
            cmd += "\",\"android.theme.customization.accent_color\":\"";
            cmd += hexRgb;
            cmd += "\",\"android.theme.customization.theme_style\":\"VIBRANT\","
                   "\"_applied_timestamp\":";
            cmd += std::to_string(nowMs);
            cmd += "}'";

            std::string out;
            ok = HvSocketProxy::RunGuestAdbShell(id, cmd, out, 3500u);
        }
        if (ok) {
            std::lock_guard lock(themeSyncMutex_);
            hasSyncedTheme_ = true;
            lastSyncedThemeDark_ = darkMode;
            lastSyncedAccentR_ = r;
            lastSyncedAccentG_ = g;
            lastSyncedAccentB_ = b;
        }
        LogClientMessage(
            L"VmHostSession: synced host theme -> Android (dark=%u accent=#%hs) ok=%u",
            darkMode ? 1u : 0u, hexRgb, ok ? 1u : 0u);
    }
}

void VmHostSession::HandleMachineExited() noexcept {
    launchGeneration_.fetch_add(1, std::memory_order_acq_rel);
    splashWatchStop_.store(true, std::memory_order_release);
    hasPendingAppLaunch_.store(false, std::memory_order_release);
    bridgeSubConfirmed_.store(false, std::memory_order_release);
    if (displaySink_) {
        displaySink_->StopColdBootSplash();
    }
    bridgeSyncStop_.store(true, std::memory_order_release);
    {
        std::lock_guard lock(themeSyncMutex_);
        themeSyncStop_ = true;
        themeSyncPending_ = false;
        hasSyncedTheme_ = false;
    }
    themeSyncCv_.notify_all();
    ExitCallback cb;
    {
        std::lock_guard lock(mutex_);
        running_.store(false, std::memory_order_release);
        wifiBridge_.Stop();
        btBridge_.Stop();
        serialBroker_.Stop();
        bridgeProxy_.Stop();
        adbProxy_.Stop();
        rcmServer_.Stop();
        rcmServer_.SetGraphicsBackends(nullptr, nullptr);
        if (onGpuStopping_) {
            onGpuStopping_();
        }
        gpuDevice_.Stop();
        virtioFsHost_.Stop();
        cb = exitCallback_;
    }
    LogClientMessage(L"OnMachineEvent: VM exited");
    if (cb) {
        cb();
    }
}

} // namespace openwsa::client
