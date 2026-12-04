#include "WsaServiceCom.h"
#include "VirtualBootloader.h"
#include "VmConfigBuilder.h"
#include "../Common/OpenWsaGuestImage.h"
#include "VmEventServer.h"

#include <ObjIdl.h>
#include <cstdarg>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <ShlObj.h>
#include <mutex>
#pragma comment(lib, "shell32.lib")

namespace openwsa::service {

namespace {

std::mutex g_logMutex;
std::atomic<void (*)()> g_stopCallback{nullptr};
std::atomic<VmEventServer*> g_vmEventServer{nullptr};

void AddRefServerProcess() noexcept {
    CoAddRefServerProcess();
}

void ReleaseServerProcess() noexcept {
    if (CoReleaseServerProcess() == 0) {
        if (auto cb = g_stopCallback.load(std::memory_order_acquire)) {
            cb();
        }
    }
}

std::wstring GetServiceLogPath() {
    wchar_t programData[MAX_PATH]{};
    const DWORD n = GetEnvironmentVariableW(L"ProgramData", programData, MAX_PATH);
    std::filesystem::path dir = (n > 0 && n < MAX_PATH)
        ? (std::filesystem::path(programData) / L"OpenWsaService")
        : std::filesystem::path(L"C:\\ProgramData\\OpenWsaService");
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    return (dir / L"OpenWsaService.log").wstring();
}

HRESULT RegisterCallbackInGit(IVirtualMachineCallbacks* callbacks, DWORD& outCookie) {
    outCookie = 0;
    if (!callbacks) {
        return S_OK;
    }
    IGlobalInterfaceTable* git = nullptr;
    HRESULT hr = CoCreateInstance(
        CLSID_StdGlobalInterfaceTable,
        nullptr,
        CLSCTX_INPROC_SERVER,
        IID_IGlobalInterfaceTable,
        reinterpret_cast<void**>(&git));
    if (FAILED(hr) || !git) {
        return FAILED(hr) ? hr : E_FAIL;
    }
    hr = git->RegisterInterfaceInGlobal(callbacks, kIidIVirtualMachineCallbacks, &outCookie);
    git->Release();
    return hr;
}

void RevokeCallbackFromGit(DWORD cookie) {
    if (cookie == 0) {
        return;
    }
    IGlobalInterfaceTable* git = nullptr;
    if (SUCCEEDED(CoCreateInstance(
            CLSID_StdGlobalInterfaceTable,
            nullptr,
            CLSCTX_INPROC_SERVER,
            IID_IGlobalInterfaceTable,
            reinterpret_cast<void**>(&git))) &&
        git) {
        git->RevokeInterfaceFromGlobal(cookie);
        git->Release();
    }
}

struct CoRevertGuard {
    bool active = false;
    ~CoRevertGuard() {
        if (active) {
            CoRevertToSelf();
        }
    }
};

struct HandleCloser {
    HANDLE handle = nullptr;
    ~HandleCloser() {
        if (handle && handle != INVALID_HANDLE_VALUE) {
            CloseHandle(handle);
        }
    }
};

} // namespace

void SetServiceStopCallback(void (*callback)()) noexcept {
    g_stopCallback.store(callback, std::memory_order_release);
}

void AddRefServiceProcess() noexcept {
    AddRefServerProcess();
}

void ReleaseServiceProcess() noexcept {
    ReleaseServerProcess();
}

void SetVmEventServer(VmEventServer* server) noexcept {
    g_vmEventServer.store(server, std::memory_order_release);
}

void LogServiceMessage(const wchar_t* format, ...) {
    wchar_t body[1024]{};
    va_list args;
    va_start(args, format);
    _vsnwprintf_s(body, _TRUNCATE, format, args);
    va_end(args);

    SYSTEMTIME st{};
    GetLocalTime(&st);
    wchar_t line[1152]{};
    _snwprintf_s(
        line,
        _TRUNCATE,
        L"[%04u-%02u-%02u %02u:%02u:%02u.%03u][tid=%lu] %ls\r\n",
        st.wYear, st.wMonth, st.wDay,
        st.wHour, st.wMinute, st.wSecond, st.wMilliseconds,
        GetCurrentThreadId(),
        body);

    OutputDebugStringW(line);

    std::lock_guard<std::mutex> lock(g_logMutex);
    const std::wstring path = GetServiceLogPath();
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"ab") == 0 && f) {
        const int utf8Len = WideCharToMultiByte(CP_UTF8, 0, line, -1, nullptr, 0, nullptr, nullptr);
        if (utf8Len > 1) {
            std::string utf8(static_cast<size_t>(utf8Len - 1), '\0');
            WideCharToMultiByte(CP_UTF8, 0, line, -1, utf8.data(), utf8Len, nullptr, nullptr);
            fwrite(utf8.data(), 1, utf8.size(), f);
        }
        fclose(f);
    }
}

struct VmExitContext {
    std::atomic<LONG> refCount{1};
    std::atomic<DWORD> gitCookie{0};
    std::atomic<bool> eventFired{false};
    GUID vmId{};
    std::wstring packageRoot;
    std::wstring miscVhdxPath;
    std::wstring userdataVhdxPath;
    std::wstring metadataVhdxPath;

    void Acquire() noexcept {
        refCount.fetch_add(1, std::memory_order_relaxed);
    }

    void Release() noexcept {
        if (refCount.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            const DWORD cookie = gitCookie.exchange(0, std::memory_order_acq_rel);
            if (cookie != 0) {
                const HRESULT hrCom = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
                RevokeCallbackFromGit(cookie);
                if (hrCom == S_OK || hrCom == S_FALSE) {
                    CoUninitialize();
                }
            }
            delete this;
        }
    }

    static void __stdcall OnWslCoreExit(void* rawContext) {
        auto* ctx = static_cast<VmExitContext*>(rawContext);
        if (!ctx) {
            return;
        }

        if (!ctx->eventFired.exchange(true, std::memory_order_acq_rel)) {
            if (auto* server = g_vmEventServer.load(std::memory_order_acquire)) {
                server->PublishVmStopped(ctx->vmId);
            }
            const DWORD cookie = ctx->gitCookie.exchange(0, std::memory_order_acq_rel);
            if (cookie != 0) {
                const HRESULT hrCom = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
                IGlobalInterfaceTable* git = nullptr;
                if (SUCCEEDED(CoCreateInstance(
                        CLSID_StdGlobalInterfaceTable,
                        nullptr,
                        CLSCTX_INPROC_SERVER,
                        IID_IGlobalInterfaceTable,
                        reinterpret_cast<void**>(&git))) &&
                    git) {
                    IVirtualMachineCallbacks* cb = nullptr;
                    if (SUCCEEDED(git->GetInterfaceFromGlobal(
                            cookie,
                            kIidIVirtualMachineCallbacks,
                            reinterpret_cast<void**>(&cb))) &&
                        cb) {
                        const HRESULT hrCb = cb->OnMachineEvent();
                        LogServiceMessage(L"IVirtualMachineCallbacks::OnMachineEvent -> 0x%08lX", static_cast<unsigned long>(hrCb));
                        cb->Release();
                    }
                    git->RevokeInterfaceFromGlobal(cookie);
                    git->Release();
                }
                if (hrCom == S_OK || hrCom == S_FALSE) {
                    CoUninitialize();
                }
            }
            if (!ctx->miscVhdxPath.empty()) {
                VirtualBootloader::HandlePostExitBcbAsync(
                    ctx->packageRoot,
                    ctx->miscVhdxPath,
                    ctx->userdataVhdxPath,
                    ctx->metadataVhdxPath);
            }
        }
        ctx->Release();
    }
};

// ============================================================================
// OpenWsaVirtualMachine
// ============================================================================

OpenWsaVirtualMachine::OpenWsaVirtualMachine(
    const IVmRuntimeHost* runtimeHost,
    const GUID& vmId,
    const WslCoreNetworkInfo& networkInfo,
    VmExitContext* exitContext) noexcept
    : runtimeHost_(runtimeHost),
      vmId_(vmId),
      networkInfo_(networkInfo),
      exitContext_(exitContext) {
    AddRefServerProcess();
    if (exitContext_) {
        exitContext_->Acquire();
    }
}

OpenWsaVirtualMachine::~OpenWsaVirtualMachine() {
    LogServiceMessage(L"~OpenWsaVirtualMachine()");
    FreeWslCoreNetworkInfo(networkInfo_);
    if (exitContext_) {
        exitContext_->Release();
        exitContext_ = nullptr;
    }
    ReleaseServerProcess();
}

HRESULT __stdcall OpenWsaVirtualMachine::QueryInterface(REFIID riid, void** ppv) {
    if (!ppv) {
        return E_POINTER;
    }
    *ppv = nullptr;
    if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, kIidIVirtualMachine)) {
        *ppv = static_cast<IVirtualMachine*>(this);
        AddRef();
        return S_OK;
    }
    return E_NOINTERFACE;
}

ULONG __stdcall OpenWsaVirtualMachine::AddRef() {
    return refCount_.fetch_add(1, std::memory_order_relaxed) + 1;
}

ULONG __stdcall OpenWsaVirtualMachine::Release() {
    const ULONG next = refCount_.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (next == 0) {
        delete this;
    }
    return next;
}

HRESULT __stdcall OpenWsaVirtualMachine::GetId(GUID* id) {
    if (!id) {
        return E_POINTER;
    }
    *id = vmId_;
    return S_OK;
}

HRESULT __stdcall OpenWsaVirtualMachine::GetGuestIpAddress(BSTR* ipAddress) {
    if (!ipAddress) {
        return E_POINTER;
    }
    const wchar_t* src = networkInfo_.guestIpAddress ? networkInfo_.guestIpAddress : L"";
    *ipAddress = SysAllocString(src);
    return *ipAddress ? S_OK : E_OUTOFMEMORY;
}

HRESULT __stdcall OpenWsaVirtualMachine::GetHostIpAddress(BSTR* ipAddress) {
    if (!ipAddress) {
        return E_POINTER;
    }
    const wchar_t* src = networkInfo_.hostIpAddress ? networkInfo_.hostIpAddress : L"";
    *ipAddress = SysAllocString(src);
    return *ipAddress ? S_OK : E_OUTOFMEMORY;
}

HRESULT __stdcall OpenWsaVirtualMachine::GetNetworkModeFlag(LONG* state) {
    if (!state) {
        return E_POINTER;
    }
    *state = static_cast<LONG>(networkInfo_.networkModeFlag);
    return S_OK;
}

HRESULT __stdcall OpenWsaVirtualMachine::Terminate() {
    if (!runtimeHost_ || !runtimeHost_->IsReady()) {
        return E_UNEXPECTED;
    }
    if (terminated_.exchange(true, std::memory_order_acq_rel)) {
        return S_OK;
    }
    const HRESULT hr = runtimeHost_->TerminateVm(&vmId_);
    if (SUCCEEDED(hr)) {
        if (auto* server = g_vmEventServer.load(std::memory_order_acquire)) {
            server->PublishVmStopped(vmId_);
        }
    }
    LogServiceMessage(L"TerminateVm (%ls) -> 0x%08lX", runtimeHost_->BackendName(), static_cast<unsigned long>(hr));
    return hr;
}

HRESULT __stdcall OpenWsaVirtualMachine::StopDiagnostics() {
    return S_OK;
}

HRESULT __stdcall OpenWsaVirtualMachine::GetDmesgFailureResult(LONG* result) {
    if (!result) {
        return E_POINTER;
    }
    *result = 0;
    return S_OK;
}

// ============================================================================
// OpenWsaServiceImpl
// ============================================================================

OpenWsaServiceImpl::OpenWsaServiceImpl(const IVmRuntimeHost* runtimeHost) noexcept
    : runtimeHost_(runtimeHost) {
    AddRefServerProcess();
}

OpenWsaServiceImpl::~OpenWsaServiceImpl() {
    ReleaseServerProcess();
}

HRESULT __stdcall OpenWsaServiceImpl::QueryInterface(REFIID riid, void** ppv) {
    if (!ppv) {
        return E_POINTER;
    }
    *ppv = nullptr;
    if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, kIidIWsaService)) {
        *ppv = static_cast<IWsaService*>(this);
        AddRef();
        return S_OK;
    }
    return E_NOINTERFACE;
}

ULONG __stdcall OpenWsaServiceImpl::AddRef() {
    return refCount_.fetch_add(1, std::memory_order_relaxed) + 1;
}

ULONG __stdcall OpenWsaServiceImpl::Release() {
    const ULONG next = refCount_.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (next == 0) {
        delete this;
    }
    return next;
}

HRESULT __stdcall OpenWsaServiceImpl::StartVirtualMachine(
    uint64_t memorySizeBytes,
    const wchar_t* diagnosticsPath,
    uint32_t fstabVersion,
    const wchar_t* userdataVhdxPath,
    const wchar_t* metadataVhdxPath,
    const wchar_t* displayName,
    uint8_t optionalDiagnosticDataEnabled,
    uint8_t saveOptionalDiagnosticData,
    uint8_t localNetworkAccessEnabled,
    uint32_t lcdDensity,
    const wchar_t* sharedTmpPath,
    const wchar_t* windowsUserPath,
    const wchar_t* sharedAnrPath,
    const wchar_t* sharedTombstonePath,
    uint8_t kgdbEnabled,
    uint32_t kgdbPort,
    uint8_t kgdbWaitEnabled,
    IVirtualMachineCallbacks* callbacks,
    IVirtualMachine** vmOut) {
    if (!vmOut) {
        return E_POINTER;
    }
    *vmOut = nullptr;

    if (!runtimeHost_ || !runtimeHost_->IsReady()) {
        return E_UNEXPECTED;
    }
    if (!userdataVhdxPath || !metadataVhdxPath ||
        !sharedTmpPath || !sharedAnrPath || !sharedTombstonePath) {
        return E_INVALIDARG;
    }
    if (fstabVersion != 1 && fstabVersion != 2) {
        return E_INVALIDARG;
    }

    const std::wstring packageRoot = runtimeHost_->PackageRoot();

    HandleCloser userToken;
    {
        CoRevertGuard revertGuard;
        const HRESULT hrImp = CoImpersonateClient();
        if (SUCCEEDED(hrImp)) {
            revertGuard.active = true;
            if (!OpenThreadToken(
                    GetCurrentThread(),
                    TOKEN_QUERY | TOKEN_DUPLICATE | TOKEN_IMPERSONATE | TOKEN_ADJUST_PRIVILEGES,
                    TRUE,
                    &userToken.handle)) {
                const DWORD err = GetLastError();
                LogServiceMessage(L"OpenThreadToken failed err=%lu", err);
                return HRESULT_FROM_WIN32(err);
            }
        } else if (hrImp == RPC_E_CALL_COMPLETE) {
            if (!OpenProcessToken(
                    GetCurrentProcess(),
                    TOKEN_QUERY | TOKEN_DUPLICATE | TOKEN_IMPERSONATE,
                    &userToken.handle)) {
                return HRESULT_FROM_WIN32(GetLastError());
            }
        } else {
            LogServiceMessage(L"CoImpersonateClient failed hr=0x%08lX", static_cast<unsigned long>(hrImp));
            return hrImp;
        }
    }

    auto* exitCtx = new (std::nothrow) VmExitContext();
    if (!exitCtx) {
        return E_OUTOFMEMORY;
    }

    DWORD callbackCookie = 0;
    const HRESULT hrGit = RegisterCallbackInGit(callbacks, callbackCookie);
    if (FAILED(hrGit)) {
        delete exitCtx;
        LogServiceMessage(L"RegisterCallbackInGit failed hr=0x%08lX", static_cast<unsigned long>(hrGit));
        return hrGit;
    }
    exitCtx->gitCookie.store(callbackCookie, std::memory_order_release);

    std::wstring selectedData, selectedMetadata, bootDirectory;
    if (openwsa::guest::UsesEmbeddedGsi(packageRoot)) {
        std::error_code ec;
        const auto selector = std::filesystem::path(packageRoot) / L"Tools" / L"active-test-profile";
        if (std::filesystem::exists(selector, ec)) {
            std::ifstream file(selector, std::ios::binary);
            char profile[10]{};
            file.read(profile, sizeof(profile));
            const std::string id(profile, sizeof(profile));
            if (!file || file.peek() != std::char_traits<char>::eof() || id.compare(0,8,"profile-") != 0 ||
                id[8] < '0' || id[8] > '9' || id[9] < '0' || id[9] > '9') {
                exitCtx->Release();
                return E_INVALIDARG;
            }
            PWSTR local = nullptr;
            const HRESULT hrLocal = SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_DONT_VERIFY, userToken.handle, &local);
            if (FAILED(hrLocal)) { exitCtx->Release(); return hrLocal; }
            const auto userRoot = std::filesystem::path(local) / L"Packages" /
                L"OpenWsa.AndroidSubsystem.A17_17vbp758a3vdj" / L"LocalCache" / L"Profiles" / id;
            CoTaskMemFree(local);
            const auto bootRoot = std::filesystem::path(packageRoot) / L"Profiles" / id;
            selectedData = (userRoot / L"userdata.vhdx").wstring();
            selectedMetadata = (userRoot / L"metadata.vhdx").wstring();
            bootDirectory = bootRoot.wstring();
            for (const auto& path : { userRoot, bootRoot, std::filesystem::path(selectedData),
                    std::filesystem::path(selectedMetadata), bootRoot / L"boot.vhdx", bootRoot / L"misc.vhdx" }) {
                const DWORD attrs = GetFileAttributesW(path.c_str());
                if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_REPARSE_POINT)) {
                    exitCtx->Release();
                    return HRESULT_FROM_WIN32(ERROR_BAD_PATHNAME);
                }
            }
            // Validate the canonical path and write access under the caller's token. A
            // redirect inside a user-writable profile must not become a LocalSystem mount.
            HRESULT diskAccess = S_OK;
            if (!ImpersonateLoggedOnUser(userToken.handle)) diskAccess = HRESULT_FROM_WIN32(GetLastError());
            else {
                for (const auto* disk : {&selectedData, &selectedMetadata}) {
                    HANDLE f = CreateFileW(disk->c_str(), GENERIC_READ | GENERIC_WRITE,
                        FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
                    if (f == INVALID_HANDLE_VALUE) { diskAccess = HRESULT_FROM_WIN32(GetLastError()); break; }
                    wchar_t canonical[32768]{};
                    DWORD len = GetFinalPathNameByHandleW(f, canonical, ARRAYSIZE(canonical), FILE_NAME_NORMALIZED);
                    CloseHandle(f);
                    if (!len || len >= ARRAYSIZE(canonical) || _wcsicmp(canonical, (L"\\\\?\\" + *disk).c_str())) {
                        diskAccess = E_ACCESSDENIED;
                        break;
                    }
                }
                RevertToSelf();
            }
            if (FAILED(diskAccess)) { exitCtx->Release(); return diskAccess; }
            userdataVhdxPath = selectedData.c_str();
            metadataVhdxPath = selectedMetadata.c_str();
        }
    }
    // M3 Virtual Bootloader: check BCB (recovery/bootloader/wipe_data), enforce BL Lock, extract kernel from boot.vhdx
    const BootDecision bootDec = VirtualBootloader::PrepareBoot(
        packageRoot,
        userdataVhdxPath,
        metadataVhdxPath, bootDirectory);
    if (bootDec.action != BootAction::Proceed) {
        LogServiceMessage(L"VirtualBootloader halted normal VM start: %ls", bootDec.reason.c_str());
        exitCtx->Release();
        return HRESULT_FROM_WIN32(ERROR_CANCELLED);
    }

    exitCtx->packageRoot = packageRoot;
    exitCtx->miscVhdxPath = bootDec.miscVhdxPath;
    exitCtx->userdataVhdxPath = userdataVhdxPath;
    exitCtx->metadataVhdxPath = metadataVhdxPath;

    VmStartParams params;
    params.memorySizeBytes = memorySizeBytes;
    params.installPath = packageRoot;
    params.embeddedGsiPartitions = openwsa::guest::UsesEmbeddedGsi(packageRoot);
    params.fstabVersion = fstabVersion;
    params.userdataVhdxPath = userdataVhdxPath;
    params.metadataVhdxPath = metadataVhdxPath;
    params.displayName = displayName ? displayName : L"WSA";
    params.optionalDiagnosticDataEnabled =
        (optionalDiagnosticDataEnabled != 0) || optionalDiagEnabled_.load(std::memory_order_relaxed);
    params.saveOptionalDiagnosticData =
        (saveOptionalDiagnosticData != 0) || saveOptionalDiagEnabled_.load(std::memory_order_relaxed);
    params.localNetworkAccessEnabled = (localNetworkAccessEnabled != 0);
    params.lcdDensity = lcdDensity;
    params.sharedTmpPath = sharedTmpPath;
    params.windowsUserPath = windowsUserPath ? windowsUserPath : L"";
    params.sharedAnrPath = sharedAnrPath;
    params.sharedTombstonePath = sharedTombstonePath;
    params.kgdbEnabled = (kgdbEnabled != 0);
    params.kgdbPort = kgdbPort;
    params.kgdbWaitEnabled = (kgdbWaitEnabled != 0);
    params.exitCallback = &VmExitContext::OnWslCoreExit;
    params.exitCallbackContext = exitCtx;
    params.bootloaderLocked = bootDec.bootloaderLocked;
    params.oemUnlockSupported = bootDec.oemUnlockAllowed;
    params.customKernelPath = bootDec.customKernelPath;
    params.bootVhdxPath = bootDec.bootVhdxPath;
    params.miscVhdxPath = bootDec.miscVhdxPath;

    VmConfigBuilder builder;
    std::wstring buildErr;
    const HRESULT hrBuild = builder.Build(params, &buildErr);
    if (FAILED(hrBuild)) {
        LogServiceMessage(L"VmConfigBuilder::Build failed hr=0x%08lX (%ls)",
            static_cast<unsigned long>(hrBuild), buildErr.c_str());
        exitCtx->Release();
        return hrBuild;
    }

    LogServiceMessage(
        L"Starting VM: mem=%llu fstab=%u dpi=%u localNet=%u kgdb=(%u,%u,%u) disks=%u fw=%u shares=%u disp='%ls'",
        static_cast<unsigned long long>(params.memorySizeBytes),
        params.fstabVersion,
        params.lcdDensity,
        params.localNetworkAccessEnabled ? 1u : 0u,
        params.kgdbEnabled ? 1u : 0u,
        params.kgdbPort,
        params.kgdbWaitEnabled ? 1u : 0u,
        builder.Options()->diskCount,
        builder.Options()->firewallRuleCount,
        builder.Options()->shareCount,
        builder.Options()->displayName ? builder.Options()->displayName : L"(null)");
    LogServiceMessage(L"Cmdline: %ls", builder.KernelCommandLine().c_str());
    LogServiceMessage(L"Path[pkgRoot]=%ls | Path[diag]=%ls", params.installPath.c_str(), diagnosticsPath ? diagnosticsPath : L"");
    LogServiceMessage(L"Path[user]=%ls | Path[meta]=%ls", params.userdataVhdxPath.c_str(), params.metadataVhdxPath.c_str());
    LogServiceMessage(L"Path[tmp]=%ls | Path[winUser]=%ls", params.sharedTmpPath.c_str(), params.windowsUserPath.c_str());
    LogServiceMessage(L"Path[anr]=%ls | Path[tomb]=%ls", params.sharedAnrPath.c_str(), params.sharedTombstonePath.c_str());

    GUID vmId{};
    WslCoreNetworkInfo netInfo{};
    const HRESULT hrCreate = runtimeHost_->CreateVm(
        userToken.handle,
        GetCurrentProcess(),
        builder.Options(),
        &vmId,
        &netInfo);
    if (FAILED(hrCreate)) {
        LogServiceMessage(L"%ls CreateVm failed hr=0x%08lX",
            runtimeHost_->BackendName(), static_cast<unsigned long>(hrCreate));
        FreeWslCoreNetworkInfo(netInfo);
        exitCtx->Release();
        return hrCreate;
    }

    auto* vm = new (std::nothrow) OpenWsaVirtualMachine(runtimeHost_, vmId, netInfo, exitCtx);
    if (!vm) {
        FreeWslCoreNetworkInfo(netInfo);
        runtimeHost_->TerminateVm(&vmId);
        // Do NOT delete exitCtx here if backend may still invoke OnWslCoreExit for the created VM;
        // TerminateVm triggers exit callback which drops the remaining ref.
        return E_OUTOFMEMORY;
    }

    LogServiceMessage(
        L"VM created: guestIp=%ls hostIp=%ls extra=%ls netFlag=%u",
        netInfo.guestIpAddress ? netInfo.guestIpAddress : L"(null)",
        netInfo.hostIpAddress ? netInfo.hostIpAddress : L"(null)",
        netInfo.dnsOrMacString ? netInfo.dnsOrMacString : L"(null)",
        static_cast<unsigned>(netInfo.networkModeFlag));

    exitCtx->vmId = vmId;
    if (auto* server = g_vmEventServer.load(std::memory_order_acquire)) {
        server->PublishVmStarted(
            vmId,
            netInfo.guestIpAddress,
            netInfo.hostIpAddress,
            netInfo.networkModeFlag);
    }

    *vmOut = vm;
    return S_OK;
}

HRESULT __stdcall OpenWsaServiceImpl::SetOptionalDiagnosticDataEnabled(uint8_t enabled) {
    optionalDiagEnabled_.store(enabled != 0, std::memory_order_relaxed);
    return S_OK;
}

HRESULT __stdcall OpenWsaServiceImpl::SetSaveOptionalDiagnosticDataEnabled(uint8_t enabled) {
    saveOptionalDiagEnabled_.store(enabled != 0, std::memory_order_relaxed);
    return S_OK;
}

HRESULT __stdcall OpenWsaServiceImpl::FlushDiagnostics() {
    return S_OK;
}

// ============================================================================
// WsaServiceClassFactory
// ============================================================================

WsaServiceClassFactory::WsaServiceClassFactory(const IVmRuntimeHost* runtimeHost) noexcept
    : runtimeHost_(runtimeHost) {}

HRESULT __stdcall WsaServiceClassFactory::QueryInterface(REFIID riid, void** ppv) {
    if (!ppv) {
        return E_POINTER;
    }
    *ppv = nullptr;
    if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_IClassFactory)) {
        *ppv = static_cast<IClassFactory*>(this);
        AddRef();
        return S_OK;
    }
    return E_NOINTERFACE;
}

ULONG __stdcall WsaServiceClassFactory::AddRef() {
    return refCount_.fetch_add(1, std::memory_order_relaxed) + 1;
}

ULONG __stdcall WsaServiceClassFactory::Release() {
    const ULONG next = refCount_.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (next == 0) {
        delete this;
    }
    return next;
}

HRESULT __stdcall WsaServiceClassFactory::CreateInstance(IUnknown* pUnkOuter, REFIID riid, void** ppv) {
    if (!ppv) {
        return E_POINTER;
    }
    *ppv = nullptr;
    if (pUnkOuter) {
        return CLASS_E_NOAGGREGATION;
    }
    auto* svc = new (std::nothrow) OpenWsaServiceImpl(runtimeHost_);
    if (!svc) {
        return E_OUTOFMEMORY;
    }
    const HRESULT hr = svc->QueryInterface(riid, ppv);
    svc->Release();
    return hr;
}

HRESULT __stdcall WsaServiceClassFactory::LockServer(BOOL fLock) {
    if (fLock) {
        AddRefServerProcess();
    } else {
        ReleaseServerProcess();
    }
    return S_OK;
}

} // namespace openwsa::service
