#include "HcsVmHost.h"
#include "WsaServiceCom.h"
#include "../Common/VirtioFsPipeProtocol.h"

#include <Objbase.h>
#include <sddl.h>
#include <cstdio>
#include <filesystem>
#include <fstream>

namespace openwsa::service {

namespace {

constexpr const wchar_t* kHcsLogDir = L"C:\\ProgramData\\OpenWsaService";
constexpr const wchar_t* kHcsConfigDumpPath = L"C:\\ProgramData\\OpenWsaService\\hcs_openwsa_config.json";
constexpr const wchar_t* kHcsModifyLogPath = L"C:\\ProgramData\\OpenWsaService\\hcs_openwsa_modify.log";
constexpr const wchar_t* kHcsHvc0LogPath = L"C:\\ProgramData\\OpenWsaService\\hvc0_openwsa.log";

// CLSID_VirtioGpuDevice {A6727475-2A07-4ACC-9FA6-58347FDF7A37}
constexpr GUID kClsidVirtioGpu = {
    0xA6727475, 0x2A07, 0x4ACC, {0x9F, 0xA6, 0x58, 0x34, 0x7F, 0xDF, 0x7A, 0x37}
};

constexpr size_t kMaxConsoleCaptureBytes = 256 * 1024;

template <typename Fn>
bool ResolveHcsProc(HMODULE mod, const char* name, Fn& out, uint32_t& count) noexcept {
    out = reinterpret_cast<Fn>(GetProcAddress(mod, name));
    if (out != nullptr) {
        ++count;
        return true;
    }
    return false;
}

std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) {
        return {};
    }
    const int needed = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) {
        return {};
    }
    std::string out(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), out.data(), needed, nullptr, nullptr);
    return out;
}

std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) {
        return {};
    }
    const int needed = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    if (needed <= 0) {
        return {};
    }
    std::wstring out(static_cast<size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), out.data(), needed);
    return out;
}

void WriteUtf8TextFile(const wchar_t* path, const std::wstring& content, bool append) noexcept {
    try {
        std::error_code ec;
        std::filesystem::create_directories(kHcsLogDir, ec);
        std::ofstream out(
            path,
            std::ios::binary | (append ? std::ios::app : std::ios::trunc));
        if (!out.is_open()) {
            return;
        }
        const std::string utf8 = WideToUtf8(content);
        out.write(utf8.data(), static_cast<std::streamsize>(utf8.size()));
        if (append) {
            out.write("\r\n", 2);
        }
    } catch (...) {
    }
}

} // namespace

void HcsVmHost::FireExitCallbackOnce(ActiveHcsVm* vm) noexcept {
    if (!vm) {
        return;
    }
    if (!vm->exitFired.exchange(true, std::memory_order_acq_rel)) {
        if (vm->exitCallback) {
            vm->exitCallback(vm->exitCallbackContext);
        }
    }
}

HcsVmHost::~HcsVmHost() {
    Unload();
}

HRESULT HcsVmHost::Initialize(const wchar_t* packageRoot, std::wstring* errorDetail) {
    if (IsReady()) {
        return S_OK;
    }

    packageRoot_ = (packageRoot && *packageRoot)
        ? std::wstring(packageRoot)
        : std::wstring(L"D:\\WSABuilds\\WSA");

    HMODULE mod = LoadLibraryExW(L"computecore.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!mod) {
        mod = LoadLibraryW(L"computecore.dll");
    }
    if (!mod) {
        const DWORD err = GetLastError();
        if (errorDetail) {
            *errorDetail = L"Failed to load computecore.dll (err=" + std::to_wstring(err) + L")";
        }
        return HRESULT_FROM_WIN32(err);
    }

    HcsApiTable t{};
    uint32_t count = 0;
    const bool ok =
        ResolveHcsProc(mod, "HcsCreateOperation", t.CreateOperation, count) &&
        ResolveHcsProc(mod, "HcsCloseOperation", t.CloseOperation, count) &&
        ResolveHcsProc(mod, "HcsWaitForOperationResult", t.WaitForOperationResult, count) &&
        ResolveHcsProc(mod, "HcsCreateComputeSystem", t.CreateComputeSystem, count) &&
        ResolveHcsProc(mod, "HcsOpenComputeSystem", t.OpenComputeSystem, count) &&
        ResolveHcsProc(mod, "HcsCloseComputeSystem", t.CloseComputeSystem, count) &&
        ResolveHcsProc(mod, "HcsStartComputeSystem", t.StartComputeSystem, count) &&
        ResolveHcsProc(mod, "HcsTerminateComputeSystem", t.TerminateComputeSystem, count) &&
        ResolveHcsProc(mod, "HcsModifyComputeSystem", t.ModifyComputeSystem, count) &&
        ResolveHcsProc(mod, "HcsSetComputeSystemCallback", t.SetComputeSystemCallback, count) &&
        ResolveHcsProc(mod, "HcsGrantVmAccess", t.GrantVmAccess, count) &&
        ResolveHcsProc(mod, "HcsRevokeVmAccess", t.RevokeVmAccess, count);

    // Optional: HcsCreateComputeSystemInNamespace allows binding the VM worker to caller's UserToken
    // (required for FlexibleIov to activate per-user COM devices such as WsaClient's CLSID_VirtioGpuDevice).
    t.CreateComputeSystemInNamespace = reinterpret_cast<decltype(t.CreateComputeSystemInNamespace)>(
        GetProcAddress(mod, "HcsCreateComputeSystemInNamespace"));
    t.WaitForComputeSystemExit = reinterpret_cast<decltype(t.WaitForComputeSystemExit)>(
        GetProcAddress(mod, "HcsWaitForComputeSystemExit"));
    t.PauseComputeSystem = reinterpret_cast<decltype(t.PauseComputeSystem)>(
        GetProcAddress(mod, "HcsPauseComputeSystem"));
    t.ResumeComputeSystem = reinterpret_cast<decltype(t.ResumeComputeSystem)>(
        GetProcAddress(mod, "HcsResumeComputeSystem"));

    if (!ok) {
        FreeLibrary(mod);
        if (errorDetail) {
            *errorDetail = L"Missing required HCS exports in computecore.dll (resolved=" +
                std::to_wstring(count) + L"/12)";
        }
        return HRESULT_FROM_WIN32(ERROR_PROC_NOT_FOUND);
    }

    const HRESULT hrHcn = hcn_.Initialize(errorDetail);
    if (FAILED(hrHcn)) {
        FreeLibrary(mod);
        return hrHcn;
    }

    // Load vmdevicehost.dll (Stage 1C open-source VirtioFS + DAX transport).
    // Non-fatal warning if unavailable so offline hosts without Hyper-V still degrade gracefully.
    std::wstring hdvErr;
    const HRESULT hrHdv = hdv_.Initialize(&hdvErr);
    if (FAILED(hrHdv)) {
        LogServiceMessage(
            L"[HcsVmHost] vmdevicehost.dll warning hr=0x%08lX (%ls)",
            static_cast<unsigned long>(hrHdv),
            hdvErr.c_str());
    }

    hcsModule_ = mod;
    hcs_ = t;
    resolvedHcsCount_ = count;
    return S_OK;
}

void HcsVmHost::Unload() noexcept {
    std::vector<std::shared_ptr<ActiveHcsVm>> active;
    {
        std::lock_guard<std::mutex> lock(vmsMutex_);
        active.reserve(vms_.size());
        for (auto& kv : vms_) {
            active.push_back(kv.second);
        }
        vms_.clear();
    }
    for (const auto& vm : active) {
        CleanupVmInstance(vm, true);
    }

    hdv_.Unload();
    hcn_.Unload();
    hcs_ = HcsApiTable{};
    resolvedHcsCount_ = 0;
    if (hcsModule_) {
        FreeLibrary(hcsModule_);
        hcsModule_ = nullptr;
    }
}

HRESULT HcsVmHost::WaitOperation(
    HCS_OPERATION op,
    DWORD timeoutMs,
    std::wstring* resultDocOut) const noexcept {
    if (!op || !hcs_.WaitForOperationResult) {
        return E_INVALIDARG;
    }
    PWSTR resultDoc = nullptr;
    const HRESULT hr = hcs_.WaitForOperationResult(op, timeoutMs, &resultDoc);
    if (resultDoc) {
        if (resultDocOut) {
            try {
                *resultDocOut = resultDoc;
            } catch (...) {
            }
        }
        // Per Windows HCS API contract, HcsWaitForOperationResult allocates with LocalAlloc.
        LocalFree(resultDoc);
    }
    return hr;
}

HRESULT HcsVmHost::ModifySystemJson(
    HCS_SYSTEM sys,
    const std::wstring& json,
    DWORD timeoutMs,
    std::wstring* resultDocOut,
    HANDLE identity) const {
    WriteUtf8TextFile(kHcsModifyLogPath, json, true);

    HCS_OPERATION op = hcs_.CreateOperation(nullptr, nullptr);
    if (!op) {
        return E_OUTOFMEMORY;
    }
    HRESULT hr = hcs_.ModifyComputeSystem(sys, op, json.c_str(), identity);
    if (SUCCEEDED(hr)) {
        hr = WaitOperation(op, timeoutMs, resultDocOut);
    }
    hcs_.CloseOperation(op);
    return hr;
}

void HcsVmHost::StartHvc0ConsoleReader(
    const std::shared_ptr<ActiveHcsVm>& vm,
    const std::wstring& logPath) const {
    if (!vm || vm->hvc0Pipe == INVALID_HANDLE_VALUE || !vm->hvc0StopEvent) {
        return;
    }

    vm->hvc0Thread = std::thread([vm, logPath]() {
        std::error_code ec;
        std::filesystem::create_directories(kHcsLogDir, ec);
        std::ofstream logFile(logPath, std::ios::binary | std::ios::trunc);

        HANDLE ioEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!ioEvent) {
            return;
        }

        OVERLAPPED ov{};
        ov.hEvent = ioEvent;
        BOOL connected = ConnectNamedPipe(vm->hvc0Pipe, &ov);
        if (!connected) {
            const DWORD err = GetLastError();
            if (err == ERROR_IO_PENDING) {
                HANDLE waits[2] = {vm->hvc0StopEvent, ioEvent};
                const DWORD w = WaitForMultipleObjects(2, waits, FALSE, INFINITE);
                if (w != WAIT_OBJECT_0 + 1) {
                    CancelIoEx(vm->hvc0Pipe, &ov);
                    CloseHandle(ioEvent);
                    return;
                }
                connected = TRUE;
            } else if (err == ERROR_PIPE_CONNECTED) {
                connected = TRUE;
            }
        }

        if (!connected) {
            CloseHandle(ioEvent);
            return;
        }

        char buf[4096];
        for (;;) {
            ResetEvent(ioEvent);
            OVERLAPPED readOv{};
            readOv.hEvent = ioEvent;
            DWORD bytesRead = 0;
            const BOOL ok = ReadFile(vm->hvc0Pipe, buf, sizeof(buf), &bytesRead, &readOv);
            if (!ok) {
                const DWORD err = GetLastError();
                if (err == ERROR_IO_PENDING) {
                    HANDLE waits[2] = {vm->hvc0StopEvent, ioEvent};
                    const DWORD w = WaitForMultipleObjects(2, waits, FALSE, INFINITE);
                    if (w != WAIT_OBJECT_0 + 1) {
                        CancelIoEx(vm->hvc0Pipe, &readOv);
                        break;
                    }
                    if (!GetOverlappedResult(vm->hvc0Pipe, &readOv, &bytesRead, FALSE)) {
                        break;
                    }
                } else {
                    break;
                }
            }

            if (bytesRead == 0) {
                break;
            }

            if (logFile.is_open()) {
                logFile.write(buf, static_cast<std::streamsize>(bytesRead));
                logFile.flush();
            }

            {
                std::lock_guard<std::mutex> lock(vm->consoleMutex);
                if (vm->consoleCapture.size() < kMaxConsoleCaptureBytes) {
                    const size_t avail = kMaxConsoleCaptureBytes - vm->consoleCapture.size();
                    const size_t toCopy = (bytesRead < avail) ? bytesRead : avail;
                    vm->consoleCapture.append(buf, toCopy);
                }
                if (!vm->sawKernelInit.load(std::memory_order_relaxed)) {
                    if (vm->consoleCapture.find("SMOKE_OK") != std::string::npos ||
                        vm->consoleCapture.find("Run /init as init process") != std::string::npos ||
                        vm->consoleCapture.find("Linux version ") != std::string::npos) {
                        vm->sawKernelInit.store(true, std::memory_order_release);
                    }
                }
            }
        }

        CloseHandle(ioEvent);
    });
}

void HcsVmHost::StopHvc0ConsoleReader(const std::shared_ptr<ActiveHcsVm>& vm) const noexcept {
    if (!vm) {
        return;
    }
    if (vm->hvc0StopEvent) {
        SetEvent(vm->hvc0StopEvent);
    }
    if (vm->hvc0Pipe != INVALID_HANDLE_VALUE) {
        CancelIoEx(vm->hvc0Pipe, nullptr);
    }
    if (vm->hvc0Thread.joinable()) {
        vm->hvc0Thread.join();
    }
    if (vm->hvc0Pipe != INVALID_HANDLE_VALUE) {
        DisconnectNamedPipe(vm->hvc0Pipe);
        CloseHandle(vm->hvc0Pipe);
        vm->hvc0Pipe = INVALID_HANDLE_VALUE;
    }
    if (vm->hvc0StopEvent) {
        CloseHandle(vm->hvc0StopEvent);
        vm->hvc0StopEvent = nullptr;
    }
}

HRESULT HcsVmHost::CleanupVmInstance(const std::shared_ptr<ActiveHcsVm>& vm, bool terminateSystem) const noexcept {
    if (!vm) {
        return E_POINTER;
    }
    HRESULT terminationResult = S_OK;

    // Stop host-process watchdog first (if not running on the watchdog thread itself).
    if (vm->hostWatchStopEvent) {
        SetEvent(vm->hostWatchStopEvent);
    }
    if (vm->hostWatchThread.joinable()) {
        if (vm->hostWatchThread.get_id() == std::this_thread::get_id()) {
            vm->hostWatchThread.detach();
        } else {
            vm->hostWatchThread.join();
        }
    }
    if (vm->hostWatchStopEvent) {
        CloseHandle(vm->hostWatchStopEvent);
        vm->hostWatchStopEvent = nullptr;
    }
    if (vm->hostProcessHandle) {
        CloseHandle(vm->hostProcessHandle);
        vm->hostProcessHandle = nullptr;
    }

    // Drop both ends of A17's serial transports before requesting HCS termination.
    // The VM worker may be waiting to finish a console write while the broker is already gone.
    vm->a17Control.Stop();
    vm->a17Input.Stop();

    // Terminate the HCS VM while OpenWsaDeviceHostProxy is still alive so vmwp's
    // FlexibleIov teardown RPCs (CbStop/UnregisterDoorbell/UnmapMmio) complete in milliseconds
    // instead of stalling 15s on dead COM references.
    if (vm->systemHandle) {
        if (terminateSystem && hcs_.TerminateComputeSystem && hcs_.CreateOperation && hcs_.CloseOperation) {
            HCS_OPERATION op = hcs_.CreateOperation(nullptr, nullptr);
            if (op) {
                HRESULT hrTerm = hcs_.TerminateComputeSystem(vm->systemHandle, op, nullptr);
                std::wstring result;
                if (SUCCEEDED(hrTerm)) {
                    hrTerm = WaitOperation(op, 15000, &result);
                }
                if (SUCCEEDED(hrTerm) && hcs_.WaitForComputeSystemExit)
                    hrTerm = hcs_.WaitForComputeSystemExit(vm->systemHandle, 15000, nullptr);
                terminationResult = hrTerm;
                if (FAILED(hrTerm))
                    LogServiceMessage(L"[HcsVmHost] HCS termination for %ls returned 0x%08lX %ls",
                        vm->vmIdStr.c_str(), hrTerm, result.c_str());
                hcs_.CloseOperation(op);
            } else { terminationResult = E_OUTOFMEMORY; }
        }
        if (hcs_.CloseComputeSystem) {
            // HcsCloseComputeSystem synchronizes with outstanding HCS event callbacks.
            hcs_.CloseComputeSystem(vm->systemHandle);
        }
        vm->systemHandle = nullptr;
    }

    // Detach any service-side VirtioFS devices & release OpenWsaDeviceHostProxy after VM exit
    for (auto& dev : vm->virtioFsDevices) {
        if (dev.transport) {
            dev.transport->Detach();
        }
        dev.engine.reset();
        dev.transport.reset();
    }
    vm->virtioFsDevices.clear();

    if (vm->gpuHostProxyDetach) {
        vm->gpuHostProxyDetach();
        vm->gpuHostProxyDetach = nullptr;
    }
    if (vm->gpuHostComObj) {
        vm->gpuHostComObj->Release();
        vm->gpuHostComObj = nullptr;
    }
    if (vm->gpuHostProxyObj) {
        vm->gpuHostProxyObj->Release();
        vm->gpuHostProxyObj = nullptr;
    }

    if (vm->hdvHost && hdv_.IsLoaded()) {
        (void)hdv_.TeardownDeviceHost(vm->hdvHost);
        vm->hdvHost = nullptr;
    }

    if (!vm->shmScratchDir.empty()) {
        std::error_code ec;
        std::filesystem::remove_all(vm->shmScratchDir, ec);
        vm->shmScratchDir.clear();
    }

    StopHvc0ConsoleReader(vm);

    if (hcs_.RevokeVmAccess && !vm->vmIdStr.empty()) {
        for (const auto& filePath : vm->grantedFiles) {
            hcs_.RevokeVmAccess(vm->vmIdStr.c_str(), filePath.c_str());
        }
    }
    vm->grantedFiles.clear();

    HcnNetworkManager::CloseGuestIsolationFirewall(vm->wfpFirewallHandle);

    if (vm->hasEndpoint) {
        hcn_.DeleteVmEndpoint(vm->endpointInfo.endpointId);
        vm->hasEndpoint = false;
    }
    return terminationResult;
}

void CALLBACK HcsVmHost::OnHcsSystemEvent(HCS_EVENT* event, void* context) {
    if (!event || !context) {
        return;
    }
    auto* vm = static_cast<ActiveHcsVm*>(context);
    if (event->Type == HcsEventSystemExited || event->Type == HcsEventSystemCrashInitiated) {
        LogServiceMessage(
            L"[HcsVmHost] HCS event=%u for vm=%ls data=%ls",
            static_cast<unsigned>(event->Type),
            vm->vmIdStr.c_str(),
            event->EventData ? event->EventData : L"(none)");
        FireExitCallbackOnce(vm);
    }
}

HRESULT HcsVmHost::CreateVm(
    HANDLE userToken,
    HANDLE hostProcess,
    const WslCoreCreateVmOptions* options,
    GUID* outVmId,
    WslCoreNetworkInfo* outNetworkInfo) const {
    if (!IsReady()) {
        return OLE_E_BLANK;
    }
    if (!options || !outVmId) {
        return E_INVALIDARG;
    }

    // Sweep any orphaned VM whose host process (OpenWsaDeviceHost) already died unexpectedly,
    // preventing ERROR_SHARING_VIOLATION (0x80070020) when attaching userdata.vhdx!
    {
        std::vector<std::shared_ptr<ActiveHcsVm>> deadVms;
        {
            std::lock_guard<std::mutex> lock(vmsMutex_);
            for (auto it = vms_.begin(); it != vms_.end(); ) {
                const auto& existing = it->second;
                if (existing && existing->hostProcessHandle &&
                    WaitForSingleObject(existing->hostProcessHandle, 0) == WAIT_OBJECT_0) {
                    deadVms.push_back(existing);
                    it = vms_.erase(it);
                } else {
                    ++it;
                }
            }
        }
        for (const auto& stale : deadVms) {
            LogServiceMessage(
                L"[HcsVmHost] Cleaning up orphaned VM %ls (dead host pid=%lu) before CreateVm",
                stale->vmIdStr.c_str(),
                static_cast<unsigned long>(stale->hostProcessPid));
            CleanupVmInstance(stale, true);
            FireExitCallbackOnce(stale.get());
        }
    }

    // Validate disks matching wslcore ABI contract
    uint32_t rootFsCount = 0;
    for (uint32_t i = 0; i < options->diskCount; ++i) {
        const uint32_t f = options->disks[i].flags;
        if ((f & ~0x7u) != 0) {
            return E_INVALIDARG;
        }
        if ((f & kWslCoreDiskFlagRootFs) != 0) {
            ++rootFsCount;
        }
    }
    if (rootFsCount > 1) {
        return E_INVALIDARG;
    }

    auto vm = std::make_shared<ActiveHcsVm>();
    HRESULT hr = CoCreateGuid(&vm->vmId);
    if (FAILED(hr)) {
        return hr;
    }
    vm->vmIdStr = HcsJsonBuilder::GuidToLowerString(vm->vmId, false);
    vm->exitCallback = options->exitCallback;
    vm->exitCallbackContext = options->exitCallbackContext;

    const std::filesystem::path pkgRoot(packageRoot_);
    std::wstring kernelPath = (options->customKernelPath && *options->customKernelPath)
        ? std::wstring(options->customKernelPath)
        : (pkgRoot / L"Tools" / L"kernel").wstring();

    // Prefer open-source openwsa-initrd.img when present, otherwise fall back to Tools\initrd.img
    std::wstring initRdPath;
    bool usingOpenWsaInitRd = false;
    const std::filesystem::path openWsaInitRd = pkgRoot / L"Tools" / L"openwsa-initrd.img";
    const std::filesystem::path defaultInitRd = pkgRoot / L"Tools" / L"initrd.img";
    if (std::filesystem::exists(openWsaInitRd)) {
        initRdPath = openWsaInitRd.wstring();
        usingOpenWsaInitRd = true;
    } else if (std::filesystem::exists(defaultInitRd)) {
        initRdPath = defaultInitRd.wstring();
    }

    // 1. Create HCN NAT endpoint before VM creation so IP/GW/DNS can be embedded in cmdline.
    //    When LocalNetworkAccessEnabled == 0 (enableFirewallAndLocalAccess == 0), attach Hyper-V
    //    vSwitch ACL firewall policies so Android keeps public internet access while remaining
    //    isolated from the Windows host and LAN devices.
    const bool allowLocalNetwork = (options->enableFirewallAndLocalAccess != 0);
    std::wstring hcnErr;
    hr = hcn_.CreateVmEndpoint(vm->vmId, vm->endpointInfo, &hcnErr, allowLocalNetwork);
    if (FAILED(hr)) {
        LogServiceMessage(
            L"[HcsVmHost] HcnCreateVmEndpoint failed hr=0x%08lX (%ls)",
            static_cast<unsigned long>(hr),
            hcnErr.c_str());
        return hr;
    }
    vm->hasEndpoint = true;
    std::wstring wfpErr;
    if (!allowLocalNetwork) {
        vm->wfpFirewallHandle = HcnNetworkManager::OpenGuestIsolationFirewall(
            vm->endpointInfo.guestIpAddress,
            vm->endpointInfo.hostGatewayIp,
            &wfpErr);
        vm->endpointInfo.firewallIsolated = (vm->wfpFirewallHandle != nullptr);
    } else {
        vm->endpointInfo.firewallIsolated = false;
    }
    LogServiceMessage(
        L"[HcsVmHost] HCN endpoint=%ls net='%ls' ip=%ls/%u gw=%ls mac=%ls localNet=%u firewall=%ls%ls%ls",
        HcsJsonBuilder::GuidToLowerString(vm->endpointInfo.endpointId, false).c_str(),
        vm->endpointInfo.networkName.c_str(),
        vm->endpointInfo.guestIpAddress.c_str(),
        static_cast<unsigned>(vm->endpointInfo.prefixLength),
        vm->endpointInfo.hostGatewayIp.c_str(),
        vm->endpointInfo.macAddress.c_str(),
        allowLocalNetwork ? 1u : 0u,
        vm->endpointInfo.firewallIsolated ? L"ISOLATED(WFP)" : L"OPEN",
        wfpErr.empty() ? L"" : L" wfpErr=",
        wfpErr.c_str());

    // 2. Auto-seed missing writable VHDX disks (userdata.vhdx / metadata.vhdx / misc.vhdx) from
    //    install directory on brand-new machines, then grant VM access ACLs for kernel, initrd & disks.
    std::filesystem::path installRootDir;
    if (!kernelPath.empty()) {
        const auto kDir = std::filesystem::path(kernelPath).parent_path();
        installRootDir = kDir.has_parent_path() ? kDir.parent_path() : kDir;
    }
    auto ensureSeedDiskIfMissing = [&](const std::wstring& diskPath) {
        if (diskPath.empty() || installRootDir.empty()) return;
        if (GetFileAttributesW(diskPath.c_str()) != INVALID_FILE_ATTRIBUTES) return;
        const std::filesystem::path dst(diskPath);
        const std::filesystem::path seed = installRootDir / dst.filename();
        std::error_code ec;
        if (!std::filesystem::exists(seed, ec)) return;
        if (dst.has_parent_path()) {
            std::filesystem::create_directories(dst.parent_path(), ec);
        }
        if (CopyFileW(seed.c_str(), dst.c_str(), TRUE)) {
            LogServiceMessage(
                L"[HcsVmHost] Auto-seeded missing disk %ls from %ls",
                dst.c_str(),
                seed.c_str());
        } else {
            LogServiceMessage(
                L"[HcsVmHost] Warning: failed to auto-seed %ls from %ls err=%lu",
                dst.c_str(),
                seed.c_str(),
                GetLastError());
        }
    };

    auto grantAccess = [&](const std::wstring& path) {
        if (path.empty()) return;
        const HRESULT hrGrant = hcs_.GrantVmAccess(vm->vmIdStr.c_str(), path.c_str());
        if (SUCCEEDED(hrGrant)) {
            vm->grantedFiles.push_back(path);
        } else {
            LogServiceMessage(
                L"[HcsVmHost] HcsGrantVmAccess(%ls) warning hr=0x%08lX",
                path.c_str(),
                static_cast<unsigned long>(hrGrant));
        }
    };
    grantAccess(kernelPath);
    grantAccess(initRdPath);
    for (uint32_t i = 0; i < options->diskCount; ++i) {
        if (options->disks[i].hostPath) {
            ensureSeedDiskIfMissing(options->disks[i].hostPath);
            grantAccess(options->disks[i].hostPath);
        }
    }

    // 3. Create hvc0 VirtioSerial named pipe with open VM worker SDDL before starting compute system
    GUID pipeGuid{};
    CoCreateGuid(&pipeGuid);
    const std::wstring pipePath = L"\\\\.\\pipe\\" + HcsJsonBuilder::GuidToLowerString(pipeGuid, true);
    vm->hvc0StopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    {
        PSECURITY_DESCRIPTOR pipeSd = nullptr;
        SECURITY_ATTRIBUTES pipeSa{};
        pipeSa.nLength = sizeof(pipeSa);
        pipeSa.bInheritHandle = FALSE;
        if (ConvertStringSecurityDescriptorToSecurityDescriptorW(
                L"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GA;;;AU)(A;;GA;;;WD)",
                SDDL_REVISION_1,
                &pipeSd,
                nullptr)) {
            pipeSa.lpSecurityDescriptor = pipeSd;
        }
        vm->hvc0Pipe = CreateNamedPipeW(
            pipePath.c_str(),
            PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
            PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
            1,
            65536,
            65536,
            0,
            pipeSd ? &pipeSa : nullptr);
        if (pipeSd) {
            LocalFree(pipeSd);
        }
    }
    if (vm->hvc0Pipe != INVALID_HANDLE_VALUE && vm->hvc0StopEvent) {
        StartHvc0ConsoleReader(vm, kHcsHvc0LogPath);
    } else {
        LogServiceMessage(L"[HcsVmHost] Warning: CreateNamedPipe(hvc0) failed err=%lu", GetLastError());
    }

    // 4. Build HCS Schema v2.3 configuration JSON
    const uint32_t memMb = HcsJsonBuilder::ResolveMemorySizeMb(options->memorySizeBytes);
    const uint32_t cpuCount = HcsJsonBuilder::ResolveProcessorCount(options->processorCount);

    std::wstring cmdline;
    if (!initRdPath.empty()) {
        cmdline += L"initrd=\\";
        cmdline += std::filesystem::path(initRdPath).filename().wstring();
        cmdline += L" ";
    }
    if (!usingOpenWsaInitRd) {
        cmdline += L"WSL_ROOT_INIT=1 ";
    } else {
        cmdline += L"openwsa.ip=" + vm->endpointInfo.guestIpAddress + L"/" +
                   std::to_wstring(vm->endpointInfo.prefixLength) +
                   L" openwsa.gw=" + vm->endpointInfo.hostGatewayIp +
                   L" openwsa.dns=" + vm->endpointInfo.dnsServer + L" ";
    }
    cmdline += L"panic=-1 nr_cpus=" + std::to_wstring(cpuCount) +
               L" bonding.max_bonds=0 dummy.numdummies=0 fb_tunnels=none console=hvc0 debug pty.legacy_count=0 ";
    if (options->kernelCommandLine && *options->kernelCommandLine) {
        cmdline += options->kernelCommandLine;
    }

    const std::wstring userSddl = HcsJsonBuilder::BuildUserSidSddl(userToken);

    HcsCreateVmSpec spec{};
    spec.owner = (options->displayName && *options->displayName)
        ? std::wstring(options->displayName)
        : std::wstring(L"OpenWSA");
    spec.kernelFilePath = kernelPath;
    spec.initRdPath = initRdPath;
    spec.kernelCmdLine = cmdline;
    spec.memorySizeMb = memMb;
    spec.processorCount = cpuCount;
    spec.hostingProcessNameSuffix = (options->instanceName && *options->instanceName)
        ? std::wstring(options->instanceName)
        : std::wstring(L"WSA");
    spec.hvc0PipePath = (vm->hvc0Pipe != INVALID_HANDLE_VALUE) ? pipePath : L"";
#ifdef OPENWSA_A17_NATIVE
    if (spec.hvc0PipePath.empty()) {
        CleanupVmInstance(vm, false);
        return E_FAIL;
    }
    HRESULT serialHr = vm->a17Control.Start(vm->vmId, userToken, false);
    if (SUCCEEDED(serialHr)) serialHr = vm->a17Input.Start(vm->vmId, userToken, true);
    if (FAILED(serialHr)) {
        LogServiceMessage(L"[HcsVmHost] A17 serial initialization failed hr=0x%08lX", serialHr);
        CleanupVmInstance(vm, false);
        return serialHr;
    }
    spec.a17ControlPipe = vm->a17Control.vmPath;
    spec.a17InputPipe = vm->a17Input.vmPath;
#endif
    spec.hvSocketDefaultBindSddl = userSddl;
    spec.hvSocketDefaultConnectSddl = userSddl;

    for (uint32_t i = 0; i < options->endpointCount; ++i) {
        const auto& ep = options->endpoints[i];
        HcsHvSocketServiceEntry svc{};
        svc.serviceId = HcsJsonBuilder::GuidToLowerString(ep.serviceTemplateGuid, false);
        svc.bindSddl = ep.sddl1 ? ep.sddl1 : userSddl;
        svc.connectSddl = ep.sddl2 ? ep.sddl2 : userSddl;
        spec.hvSocketServices.push_back(std::move(svc));
    }

    // 5. HcsCreateComputeSystem (securityDescriptor = nullptr, matching wslcore.dll;
    //    caller's userToken is passed via HcsModifyComputeSystem's `identity` param for FlexibleIov!)
    //    If Hyper-V rejects optional memory/MMIO hints with ERROR_HV_INVALID_PARAMETER (0xC0350005),
    //    automatically retry once using minimal universal compatibility JSON.
    auto tryCreateComputeSystem = [&](const HcsCreateVmSpec& s, std::wstring& outDoc) -> HRESULT {
        const std::wstring json = HcsJsonBuilder::BuildCreateSystemJson(s);
        WriteUtf8TextFile(kHcsConfigDumpPath, json, false);
        HCS_OPERATION op = hcs_.CreateOperation(nullptr, nullptr);
        if (!op) {
            return E_OUTOFMEMORY;
        }
        outDoc.clear();
        HRESULT h = hcs_.CreateComputeSystem(vm->vmIdStr.c_str(), json.c_str(), op, nullptr, &vm->systemHandle);
        if (SUCCEEDED(h)) {
            h = WaitOperation(op, 30000, &outDoc);
        }
        hcs_.CloseOperation(op);
        return h;
    };

    std::wstring opDoc;
    hr = tryCreateComputeSystem(spec, opDoc);
    if ((FAILED(hr) || !vm->systemHandle) &&
        (hr == static_cast<HRESULT>(0xC0350005L) || hr == E_INVALIDARG ||
         opDoc.find(L"0xC0350005") != std::wstring::npos ||
         opDoc.find(L"c0350005") != std::wstring::npos)) {
        LogServiceMessage(
            L"[HcsVmHost] HcsCreateComputeSystem rejected parameters (hr=0x%08lX); retrying in universal compatibility mode...",
            static_cast<unsigned long>(hr));
        if (vm->systemHandle) {
            hcs_.CloseComputeSystem(vm->systemHandle);
            vm->systemHandle = nullptr;
        }
        spec.minimalCompatibilityMode = true;
        spec.highMmioBaseMb = 0;
        spec.highMmioGapMb = 0;
        hr = tryCreateComputeSystem(spec, opDoc);
    }
    if (FAILED(hr) || !vm->systemHandle) {
        LogServiceMessage(
            L"[HcsVmHost] HcsCreateComputeSystem failed hr=0x%08lX doc=%ls",
            static_cast<unsigned long>(hr),
            opDoc.c_str());
        CleanupVmInstance(vm, false);
        return FAILED(hr) ? hr : E_FAIL;
    }

    // 6. Register exit/crash lifecycle callback
    {
        const HRESULT hrCb = hcs_.SetComputeSystemCallback(
            vm->systemHandle,
            HcsEventOptionNone,
            vm.get(),
            &HcsVmHost::OnHcsSystemEvent);
        if (FAILED(hrCb)) {
            LogServiceMessage(L"[HcsVmHost] HcsSetComputeSystemCallback warning hr=0x%08lX", static_cast<unsigned long>(hrCb));
        }
    }

    // 7. Start compute system FIRST (HCS Schema v2.3 hot-add ModifySystem requires running VM, matching wslcore.dll)
    {
        HCS_OPERATION startOp = hcs_.CreateOperation(nullptr, nullptr);
        if (!startOp) {
            CleanupVmInstance(vm, false);
            return E_OUTOFMEMORY;
        }
        std::wstring startDoc;
        hr = hcs_.StartComputeSystem(vm->systemHandle, startOp, nullptr);
        if (SUCCEEDED(hr)) {
            hr = WaitOperation(startOp, 30000, &startDoc);
        }
        hcs_.CloseOperation(startOp);
        if (FAILED(hr)) {
            LogServiceMessage(
                L"[HcsVmHost] HcsStartComputeSystem failed hr=0x%08lX doc=%ls",
                static_cast<unsigned long>(hr),
                startDoc.c_str());
            CleanupVmInstance(vm, true);
            return hr;
        }
    }

    // 8. Hot-attach NetworkAdapter, SCSI VHDX disks, and FlexibleIov GPU on running VM
    {
        std::wstring modDoc;
        const std::wstring netJson = HcsJsonBuilder::BuildModifyNetworkAdapterJson(
            vm->endpointInfo.endpointId,
            vm->endpointInfo.macAddress);
        const HRESULT hrNet = ModifySystemJson(vm->systemHandle, netJson, 15000, &modDoc);
        if (FAILED(hrNet)) {
            LogServiceMessage(
                L"[HcsVmHost] Attach NetworkAdapter failed hr=0x%08lX doc=%ls",
                static_cast<unsigned long>(hrNet),
                modDoc.c_str());
            CleanupVmInstance(vm, true);
            return hrNet;
        }
    }

    for (uint32_t lun = 0; lun < options->diskCount; ++lun) {
        const auto& d = options->disks[lun];
        if (!d.hostPath || !*d.hostPath) {
            continue;
        }
        const bool readOnly = (d.flags & kWslCoreDiskFlagReadOnly) != 0;
        const std::wstring diskJson = HcsJsonBuilder::BuildModifyScsiDiskJson(lun, d.hostPath, readOnly);
        std::wstring modDoc;
        const HRESULT hrDisk = ModifySystemJson(vm->systemHandle, diskJson, 15000, &modDoc);
        if (FAILED(hrDisk)) {
            LogServiceMessage(
                L"[HcsVmHost] Attach SCSI LUN %u (%ls) failed hr=0x%08lX doc=%ls",
                lun,
                d.hostPath,
                static_cast<unsigned long>(hrDisk),
                modDoc.c_str());
            CleanupVmInstance(vm, true);
            return hrDisk;
        }
    }

    // 9. Attach FlexibleIov devices (VirtioGpuDevice + OpenWsaVirtioFs) hosted in user-session WsaClient
    DWORD detectedHostPid = 0;
    {
        GUID gpuInstanceId{};
        CoCreateGuid(&gpuInstanceId);

        // Implement BOTH IHdvDeviceHostProxy (IID_E31AA49B, 4 methods) and IVmDeviceHostExt (IID_8434F839, 8 methods)
        // matching Windows Hyper-V vmprox.dll marshaling so unprivileged WsaClient (Interactive User) can attach
        // CLSID_VirtioGpuDevice AND all OpenWsaVirtioFs + DAX devices, mapping doorbells & MMIO sections into vmwp.exe.
        struct IHdvDeviceHostProxy : public IUnknown {
            virtual HRESULT STDMETHODCALLTYPE RegisterDeviceHost(
                IUnknown* callback,
                DWORD clientPid,
                IUnknown** outProxy) = 0;
        };

        struct IVmDeviceHostExt : public IUnknown {
            virtual HRESULT STDMETHODCALLTYPE Method3(const wchar_t* name, void* a, void* b, void* c) = 0;
            virtual HRESULT STDMETHODCALLTYPE RegisterDoorbell(
                const GUID* devInstId,
                uint8_t barIndex,
                uint64_t barOffset,
                uint64_t triggerValue,
                uint64_t flags,
                HANDLE eventHandle) = 0;
            virtual HRESULT STDMETHODCALLTYPE UnregisterDoorbell(
                const GUID* devInstId,
                uint8_t barIndex,
                uint64_t barOffset,
                uint64_t triggerValue,
                uint64_t flags) = 0;
            virtual HRESULT STDMETHODCALLTYPE CreateSectionBackedMmioRange(
                const GUID* devInstId,
                uint8_t barIndex,
                uint64_t offsetInPages,
                uint64_t lengthInPages,
                uint32_t mappingFlags,
                HANDLE sectionHandle,
                uint64_t sectionOffsetInPages) = 0;
            virtual HRESULT STDMETHODCALLTYPE DestroySectionBackedMmioRange(
                const GUID* devInstId,
                uint8_t barIndex,
                uint64_t offsetInPages) = 0;
        };

        class OpenWsaDeviceHostProxy final : public IHdvDeviceHostProxy, public IVmDeviceHostExt {
        public:
            OpenWsaDeviceHostProxy(const HdvDeviceHostApi* hdv, HCS_SYSTEM sys, const GUID& vmId) noexcept
                : hdv_(hdv), sys_(sys), vmId_(vmId) {}

            ~OpenWsaDeviceHostProxy() {
                Detach();
            }

            DWORD LastClientPid() const noexcept {
                return lastClientPid_.load(std::memory_order_acquire);
            }

            void Detach() noexcept {
                std::lock_guard<std::mutex> lock(mu_);
                sys_ = nullptr;
                for (auto& kv : devIfaces_) {
                    if (kv.second.mmioMgr) kv.second.mmioMgr->Release();
                    if (kv.second.doorbellMgr) kv.second.doorbellMgr->Release();
                }
                devIfaces_.clear();
                if (vmwpMgr_) { vmwpMgr_->Release(); vmwpMgr_ = nullptr; }
                if (vmwpCtrlMod_) { FreeLibrary(vmwpCtrlMod_); vmwpCtrlMod_ = nullptr; }
            }

            HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
                if (!ppv) return E_POINTER;
                *ppv = nullptr;
                constexpr GUID kIidProxy = {
                    0xE31AA49B, 0x0914, 0x465E, {0xB1, 0x45, 0x1B, 0x9B, 0xA1, 0x3E, 0xFB, 0x10}};
                constexpr GUID kIidExt = {
                    0x8434F839, 0xCA86, 0x495D, {0x8A, 0x75, 0x7E, 0xB3, 0x6D, 0x07, 0x3F, 0xFE}};
                if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, kIidProxy)) {
                    *ppv = static_cast<IHdvDeviceHostProxy*>(this);
                    AddRef();
                    return S_OK;
                }
                if (IsEqualIID(riid, kIidExt)) {
                    *ppv = static_cast<IVmDeviceHostExt*>(this);
                    AddRef();
                    return S_OK;
                }
                return E_NOINTERFACE;
            }
            ULONG STDMETHODCALLTYPE AddRef() override {
                return refs_.fetch_add(1, std::memory_order_relaxed) + 1;
            }
            ULONG STDMETHODCALLTYPE Release() override {
                const ULONG next = refs_.fetch_sub(1, std::memory_order_acq_rel) - 1;
                if (next == 0) delete this;
                return next;
            }
            HRESULT STDMETHODCALLTYPE RegisterDeviceHost(
                IUnknown* callback,
                DWORD clientPid,
                IUnknown** outProxy) override {
                if (!hdv_ || !sys_) return E_UNEXPECTED;
                if (clientPid != 0 && clientPid != GetCurrentProcessId()) {
                    lastClientPid_.store(clientPid, std::memory_order_release);
                }
                const HRESULT hr = hdv_->ProxyDeviceHost(sys_, callback, clientPid, outProxy);
                LogServiceMessage(
                    L"[HcsVmHost] OpenWsaDeviceHostProxy::RegisterDeviceHost(pid=%lu) -> hr=0x%08lX",
                    static_cast<unsigned long>(clientPid),
                    static_cast<unsigned long>(hr));
                return hr;
            }
            HRESULT STDMETHODCALLTYPE Method3(const wchar_t*, void*, void*, void*) override {
                LogServiceMessage(L"[HcsVmHost] OpenWsaDeviceHostProxy::Ext::Method3 called");
                return E_NOTIMPL;
            }
            HRESULT STDMETHODCALLTYPE RegisterDoorbell(
                const GUID* devInstId,
                uint8_t barIndex,
                uint64_t barOffset,
                uint64_t triggerValue,
                uint64_t flags,
                HANDLE eventHandle) override {
                std::lock_guard<std::mutex> lock(mu_);
                DeviceIfaces* ifaces = nullptr;
                const HRESULT hrInit = EnsureDeviceInterfacesLocked(devInstId, &ifaces);
                if (FAILED(hrInit) || !ifaces || !ifaces->doorbellMgr) {
                    LogServiceMessage(L"[HcsVmHost] Ext::RegisterDoorbell init failed hr=0x%08lX",
                        static_cast<unsigned long>(hrInit));
                    return FAILED(hrInit) ? hrInit : E_NOINTERFACE;
                }
                using Fn = HRESULT(STDMETHODCALLTYPE*)(IUnknown*, uint32_t, uint64_t, uint64_t, uint64_t, HANDLE);
                auto** vtbl = *reinterpret_cast<void***>(ifaces->doorbellMgr);
                const HRESULT hr = reinterpret_cast<Fn>(vtbl[3])(
                    ifaces->doorbellMgr, static_cast<uint32_t>(barIndex), barOffset, triggerValue, flags, eventHandle);
                if (FAILED(hr)) {
                    LogServiceMessage(L"[HcsVmHost] Ext::RegisterDoorbell(bar=%u off=0x%llx) -> hr=0x%08lX",
                        static_cast<unsigned>(barIndex),
                        static_cast<unsigned long long>(barOffset),
                        static_cast<unsigned long>(hr));
                }
                return hr;
            }
            HRESULT STDMETHODCALLTYPE UnregisterDoorbell(
                const GUID* devInstId,
                uint8_t barIndex,
                uint64_t barOffset,
                uint64_t triggerValue,
                uint64_t flags) override {
                std::lock_guard<std::mutex> lock(mu_);
                DeviceIfaces* ifaces = nullptr;
                const HRESULT hrInit = EnsureDeviceInterfacesLocked(devInstId, &ifaces);
                if (FAILED(hrInit) || !ifaces || !ifaces->doorbellMgr) {
                    return FAILED(hrInit) ? hrInit : E_NOINTERFACE;
                }
                using Fn = HRESULT(STDMETHODCALLTYPE*)(IUnknown*, uint32_t, uint64_t, uint64_t, uint64_t);
                auto** vtbl = *reinterpret_cast<void***>(ifaces->doorbellMgr);
                return reinterpret_cast<Fn>(vtbl[4])(
                    ifaces->doorbellMgr, static_cast<uint32_t>(barIndex), barOffset, triggerValue, flags);
            }
            HRESULT STDMETHODCALLTYPE CreateSectionBackedMmioRange(
                const GUID* devInstId,
                uint8_t barIndex,
                uint64_t offsetInPages,
                uint64_t lengthInPages,
                uint32_t mappingFlags,
                HANDLE sectionHandle,
                uint64_t sectionOffsetInPages) override {
                std::lock_guard<std::mutex> lock(mu_);
                DeviceIfaces* ifaces = nullptr;
                const HRESULT hrInit = EnsureDeviceInterfacesLocked(devInstId, &ifaces);
                if (FAILED(hrInit) || !ifaces || !ifaces->mmioMgr) {
                    LogServiceMessage(L"[HcsVmHost] Ext::CreateSectionBackedMmioRange init failed hr=0x%08lX",
                        static_cast<unsigned long>(hrInit));
                    return FAILED(hrInit) ? hrInit : E_NOINTERFACE;
                }
                using Fn = HRESULT(STDMETHODCALLTYPE*)(IUnknown*, uint32_t, uint64_t, uint64_t, uint32_t, HANDLE, uint64_t);
                auto** vtbl = *reinterpret_cast<void***>(ifaces->mmioMgr);
                const HRESULT hr = reinterpret_cast<Fn>(vtbl[3])(
                    ifaces->mmioMgr,
                    static_cast<uint32_t>(barIndex),
                    offsetInPages,
                    lengthInPages,
                    mappingFlags,
                    sectionHandle,
                    sectionOffsetInPages);
                if (FAILED(hr)) {
                    LogServiceMessage(
                        L"[HcsVmHost] Ext::CreateSectionBackedMmioRange(bar=%u off=%llu pages=%llu secOff=%llu flags=%u) -> hr=0x%08lX",
                        static_cast<unsigned>(barIndex),
                        static_cast<unsigned long long>(offsetInPages),
                        static_cast<unsigned long long>(lengthInPages),
                        static_cast<unsigned long long>(sectionOffsetInPages),
                        static_cast<unsigned>(mappingFlags),
                        static_cast<unsigned long>(hr));
                }
                return hr;
            }
            HRESULT STDMETHODCALLTYPE DestroySectionBackedMmioRange(
                const GUID* devInstId,
                uint8_t barIndex,
                uint64_t offsetInPages) override {
                std::lock_guard<std::mutex> lock(mu_);
                DeviceIfaces* ifaces = nullptr;
                const HRESULT hrInit = EnsureDeviceInterfacesLocked(devInstId, &ifaces);
                if (FAILED(hrInit) || !ifaces || !ifaces->mmioMgr) {
                    return FAILED(hrInit) ? hrInit : E_NOINTERFACE;
                }
                using Fn = HRESULT(STDMETHODCALLTYPE*)(IUnknown*, uint32_t, uint64_t);
                auto** vtbl = *reinterpret_cast<void***>(ifaces->mmioMgr);
                return reinterpret_cast<Fn>(vtbl[4])(ifaces->mmioMgr, static_cast<uint32_t>(barIndex), offsetInPages);
            }

        private:
            struct DeviceIfaces {
                IUnknown* doorbellMgr = nullptr;
                IUnknown* mmioMgr = nullptr;
            };

            HRESULT EnsureDeviceInterfacesLocked(const GUID* devInstId, DeviceIfaces** outIfaces) {
                if (!devInstId || !outIfaces) return E_INVALIDARG;
                const std::wstring key = HcsJsonBuilder::GuidToLowerString(*devInstId, false);
                auto it = devIfaces_.find(key);
                if (it != devIfaces_.end() && (it->second.doorbellMgr || it->second.mmioMgr)) {
                    *outIfaces = &it->second;
                    return S_OK;
                }
                if (!vmwpMgr_) {
                    if (!vmwpCtrlMod_) {
                        vmwpCtrlMod_ = LoadLibraryW(L"vmwpctrl.dll");
                    }
                    if (!vmwpCtrlMod_) return HRESULT_FROM_WIN32(GetLastError());
                    using GetVmWpFn = HRESULT(WINAPI*)(const GUID*, REFIID, void**);
                    auto fn = reinterpret_cast<GetVmWpFn>(GetProcAddress(vmwpCtrlMod_, "GetVmWorkerProcess"));
                    if (!fn) return HRESULT_FROM_WIN32(ERROR_PROC_NOT_FOUND);
                    constexpr GUID kIidVmWpDevMgr = {
                        0x3E57BD3C, 0x5A5D, 0x4BDC, {0xA0, 0xA6, 0x5B, 0x41, 0x93, 0xD4, 0xB7, 0x19}};
                    const HRESULT hrWp = fn(&vmId_, kIidVmWpDevMgr, reinterpret_cast<void**>(&vmwpMgr_));
                    if (FAILED(hrWp) || !vmwpMgr_) {
                        LogServiceMessage(L"[HcsVmHost] GetVmWorkerProcess(3E57BD3C) failed hr=0x%08lX",
                            static_cast<unsigned long>(hrWp));
                        return FAILED(hrWp) ? hrWp : E_NOINTERFACE;
                    }
                }
                constexpr GUID kClsidFlexIov = {
                    0xA8679153, 0x843F, 0x467F, {0xAD, 0x7E, 0xF4, 0x29, 0x32, 0x8F, 0x75, 0x68}};
                using FindDevFn = HRESULT(STDMETHODCALLTYPE*)(IUnknown*, const GUID*, const GUID*, IUnknown**);
                auto** vtbl = *reinterpret_cast<void***>(vmwpMgr_);
                IUnknown* devObj = nullptr;
                const HRESULT hrFind = reinterpret_cast<FindDevFn>(vtbl[4])(
                    vmwpMgr_, &kClsidFlexIov, devInstId, &devObj);
                if (FAILED(hrFind) || !devObj) {
                    LogServiceMessage(L"[HcsVmHost] vmwp FindDevice(FlexIov %ls) failed hr=0x%08lX",
                        key.c_str(), static_cast<unsigned long>(hrFind));
                    return FAILED(hrFind) ? hrFind : E_FAIL;
                }
                constexpr GUID kIidDoorbellMgr = {
                    0xF5DFBEC1, 0xB9F3, 0x4B26, {0xBF, 0x6F, 0xC2, 0x51, 0x44, 0x8B, 0xCF, 0x7A}};
                constexpr GUID kIidMmioMgr = {
                    0x9D416457, 0xABBC, 0x46CF, {0x8B, 0x93, 0x90, 0x1C, 0x68, 0xBE, 0xC6, 0x27}};
                DeviceIfaces entry{};
                (void)devObj->QueryInterface(kIidDoorbellMgr, reinterpret_cast<void**>(&entry.doorbellMgr));
                (void)devObj->QueryInterface(kIidMmioMgr, reinterpret_cast<void**>(&entry.mmioMgr));
                devObj->Release();
                if (!entry.doorbellMgr && !entry.mmioMgr) {
                    return E_NOINTERFACE;
                }
                auto [insIt, _] = devIfaces_.emplace(key, entry);
                *outIfaces = &insIt->second;
                return S_OK;
            }

            std::atomic<ULONG> refs_{1};
            std::atomic<DWORD> lastClientPid_{0};
            std::mutex mu_;
            const HdvDeviceHostApi* hdv_;
            HCS_SYSTEM sys_;
            GUID vmId_{};
            HMODULE vmwpCtrlMod_ = nullptr;
            IUnknown* vmwpMgr_ = nullptr;
            std::unordered_map<std::wstring, DeviceIfaces> devIfaces_;
        };

        auto* devHostProxy = new (std::nothrow) OpenWsaDeviceHostProxy(&hdv_, vm->systemHandle, vm->vmId);
        if (devHostProxy) {
            vm->gpuHostProxyObj = static_cast<IHdvDeviceHostProxy*>(devHostProxy);
            devHostProxy->AddRef();
            vm->gpuHostProxyDetach = [devHostProxy]() {
                devHostProxy->Detach();
                devHostProxy->Release();
            };
        }

        // 9. Attach BOTH OpenWsaVirtioGpu (0x1AF4/0x1050) AND all 5 OpenWsaVirtioFs + DAX shares
        // in a SINGLE unified handshake to in-process WsaClient (zero wsldevicehost.dll, zero DCOM CLSID,
        // zero --virtiofs-host child process)!
        if (devHostProxy) {
            DWORD targetSessionId = WTSGetActiveConsoleSessionId();
            if (userToken) {
                DWORD tokSid = 0;
                DWORD cb = 0;
                if (GetTokenInformation(userToken, TokenSessionId, &tokSid, sizeof(tokSid), &cb)) {
                    targetSessionId = tokSid;
                }
            }

            std::wstring vmIdUpper = vm->vmIdStr;
            for (auto& ch : vmIdUpper) ch = static_cast<wchar_t>(towupper(ch));

            // Pick a user-writable base directory for shared_mem scratch (under SharedTemp if present)
            std::wstring userScratchBase;
            for (uint32_t i = 0; i < options->shareCount; ++i) {
                const auto& s = options->shares[i];
                if (s.hostPath && *s.hostPath && s.nameOptions && wcsstr(s.nameOptions, L"shared_tmp")) {
                    userScratchBase = s.hostPath;
                    break;
                }
            }
            if (userScratchBase.empty()) {
                userScratchBase = std::wstring(kHcsLogDir) + L"\\shm";
            }

            std::vector<VirtioFsShareConfig> shares;
            for (uint32_t i = 0; i < options->customDeviceCount; ++i) {
                const auto& dev = options->devices[i];
                if (dev.name && _wcsicmp(dev.name, L"shared_mem") == 0) {
                    vm->shmScratchDir = userScratchBase + L"\\.openwsa_shm_" + vm->vmIdStr;
                    VirtioFsShareConfig shmCfg{};
                    shmCfg.tag = "shared_mem";
                    shmCfg.hostRootPath = vm->shmScratchDir;
                    shmCfg.vmIdUpperNoBraces = vmIdUpper;
                    shmCfg.sharedMemNamespace = (dev.tag && *dev.tag) ? std::wstring(dev.tag) : std::wstring(L"latte");
                    shmCfg.defaultUid = 1000u;
                    shmCfg.defaultGid = 1000u;
                    shmCfg.dirMode = 0777u;
                    shmCfg.fileMode = 0666u;
                    shmCfg.daxWindowBytes = (dev.param > 0 ? dev.param : 0x800ull) * (1024ull * 1024ull);
                    shares.push_back(std::move(shmCfg));
                }
            }
            for (uint32_t i = 0; i < options->shareCount; ++i) {
                const auto& s = options->shares[i];
                if (!s.hostPath || !*s.hostPath || !s.nameOptions || !*s.nameOptions) continue;
                VirtioFsShareConfig fsCfg = VirtioFsEngine::ParseWsaShareOptions(s.nameOptions, s.hostPath, vmIdUpper);
                if (!fsCfg.tag.empty()) {
                    shares.push_back(std::move(fsCfg));
                }
            }

            IStream* stream = nullptr;
            constexpr GUID kIidProxy = {
                0xE31AA49B, 0x0914, 0x465E, {0xB1, 0x45, 0x1B, 0x9B, 0xA1, 0x3E, 0xFB, 0x10}};
            if (SUCCEEDED(CreateStreamOnHGlobal(nullptr, TRUE, &stream)) && stream) {
                const HRESULT hrMar = CoMarshalInterface(
                    stream,
                    kIidProxy,
                    static_cast<IHdvDeviceHostProxy*>(devHostProxy),
                    MSHCTX_LOCAL,
                    nullptr,
                    MSHLFLAGS_NORMAL);
                if (SUCCEEDED(hrMar)) {
                    HGLOBAL hGlobal = nullptr;
                    ULARGE_INTEGER streamLen{};
                    LARGE_INTEGER zero{};
                    (void)stream->Seek(zero, STREAM_SEEK_CUR, &streamLen);
                    if (SUCCEEDED(GetHGlobalFromStream(stream, &hGlobal)) && hGlobal && streamLen.QuadPart > 0) {
                        const void* objrefPtr = GlobalLock(hGlobal);
                        const uint32_t objrefBytes = static_cast<uint32_t>(streamLen.QuadPart);
                        if (objrefPtr) {
                            const std::wstring pipeName = openwsa::common::BuildVirtioHostPipeNameForSession(targetSessionId);
                            HANDLE pipe = INVALID_HANDLE_VALUE;
                            for (int attempt = 0; attempt < 20; ++attempt) {
                                pipe = CreateFileW(
                                    pipeName.c_str(),
                                    GENERIC_READ | GENERIC_WRITE,
                                    0,
                                    nullptr,
                                    OPEN_EXISTING,
                                    0,
                                    nullptr);
                                if (pipe != INVALID_HANDLE_VALUE) {
                                    break;
                                }
                                Sleep(50);
                            }
                            if (pipe != INVALID_HANDLE_VALUE) {
                                auto writeExact = [&](const void* src, size_t n) -> bool {
                                    const auto* p = static_cast<const uint8_t*>(src);
                                    size_t sent = 0;
                                    while (sent < n) {
                                        DWORD chunk = 0;
                                        if (!WriteFile(pipe, p + sent, static_cast<DWORD>(n - sent), &chunk, nullptr) || chunk == 0) {
                                            return false;
                                        }
                                        sent += chunk;
                                    }
                                    return true;
                                };
                                auto readExact = [&](void* dst, size_t n) -> bool {
                                    auto* p = static_cast<uint8_t*>(dst);
                                    size_t got = 0;
                                    while (got < n) {
                                        DWORD chunk = 0;
                                        if (!ReadFile(pipe, p + got, static_cast<DWORD>(n - got), &chunk, nullptr) || chunk == 0) {
                                            return false;
                                        }
                                        got += chunk;
                                    }
                                    return true;
                                };

                                openwsa::common::VirtioFsAttachRequestHeader req{};
                                req.vmId = vm->vmId;
                                req.objrefBytes = objrefBytes;
                                req.shareCount = static_cast<uint32_t>(shares.size());
                                req.attachGpu = 1u;
                                req.gpuBar4Bytes = 4ull * 1024ull * 1024ull * 1024ull; // 4 GiB HOST_MEM BAR4
                                bool ok = writeExact(&req, sizeof(req)) && writeExact(objrefPtr, objrefBytes);
                                for (size_t i = 0; ok && i < shares.size(); ++i) {
                                    const auto& sh = shares[i];
                                    openwsa::common::VirtioFsShareWireEntryHeader wh{};
                                    wh.tagBytes = static_cast<uint32_t>(sh.tag.size());
                                    wh.rootPathChars = static_cast<uint32_t>(sh.hostRootPath.size());
                                    wh.shmNamespaceChars = static_cast<uint32_t>(sh.sharedMemNamespace.size());
                                    wh.defaultUid = sh.defaultUid;
                                    wh.defaultGid = sh.defaultGid;
                                    wh.dirMode = sh.dirMode;
                                    wh.fileMode = sh.fileMode;
                                    wh.daxWindowBytes = sh.daxWindowBytes;
                                    ok = writeExact(&wh, sizeof(wh));
                                    if (ok && wh.tagBytes > 0) ok = writeExact(sh.tag.data(), wh.tagBytes);
                                    if (ok && wh.rootPathChars > 0) ok = writeExact(sh.hostRootPath.data(), wh.rootPathChars * sizeof(wchar_t));
                                    if (ok && wh.shmNamespaceChars > 0) ok = writeExact(sh.sharedMemNamespace.data(), wh.shmNamespaceChars * sizeof(wchar_t));
                                }

                                openwsa::common::VirtioFsAttachResponseHeader resp{};
                                if (ok && readExact(&resp, sizeof(resp)) &&
                                    resp.magic == openwsa::common::kVirtioFsPipeMagic &&
                                    SUCCEEDED(resp.hr) &&
                                    resp.attachedCount <= 32) {
                                    LogServiceMessage(
                                        L"[HcsVmHost] Unified OpenWsaVirtioHost handshake OK (session=%lu gpu=%u fs=%u OptionC1[open=0x%08lX init=0x%08lX usedPublic=%u])",
                                        static_cast<unsigned long>(targetSessionId),
                                        resp.gpuAttached,
                                        resp.attachedCount,
                                        static_cast<unsigned long>(resp.optionC1OpenHr),
                                        static_cast<unsigned long>(resp.optionC1InitHr),
                                        resp.usedPublicHdvHost);

                                    std::vector<GUID> instIds(resp.attachedCount);
                                    const bool readFsOk = instIds.empty() || readExact(instIds.data(), instIds.size() * sizeof(GUID));

                                    // Attach OpenWsaVirtioGpu PCIe device via FlexibleIov
                                    if (resp.gpuAttached != 0) {
                                        const std::wstring gpuJson = HcsJsonBuilder::BuildModifyFlexibleIovJson(
                                            resp.gpuInstanceId, kClsidVirtioGpu, L"ExternalRestricted");
                                        std::wstring gpuDoc;
                                        const HRESULT hrGpu = ModifySystemJson(vm->systemHandle, gpuJson, 15000, &gpuDoc, nullptr);
                                        if (SUCCEEDED(hrGpu)) {
                                            LogServiceMessage(L"[HcsVmHost] FlexibleIov OpenWsaVirtioGpu attached cleanly (zero wsldevicehost.dll).");
                                        } else {
                                            LogServiceMessage(
                                                L"[HcsVmHost] FlexibleIov OpenWsaVirtioGpu warning hr=0x%08lX doc=%ls",
                                                static_cast<unsigned long>(hrGpu), gpuDoc.c_str());
                                        }
                                    }

                                    // Attach all OpenWsaVirtioFs + DAX PCIe devices via FlexibleIov
                                    if (readFsOk && !instIds.empty()) {
                                        uint32_t flexOk = 0;
                                        for (size_t i = 0; i < instIds.size(); ++i) {
                                            std::wstring fsDoc;
                                            const std::wstring fsJson = HcsJsonBuilder::BuildModifyFlexibleIovJson(
                                                instIds[i], kGuidWsaPlan9Share, L"ExternalRestricted");
                                            const HRESULT hrFs = ModifySystemJson(vm->systemHandle, fsJson, 15000, &fsDoc, nullptr);
                                            if (SUCCEEDED(hrFs)) {
                                                ++flexOk;
                                            } else {
                                                LogServiceMessage(
                                                    L"[HcsVmHost] FlexibleIov OpenWsaVirtioFs #%zu warning hr=0x%08lX doc=%ls",
                                                    i, static_cast<unsigned long>(hrFs), fsDoc.c_str());
                                            }
                                        }
                                        LogServiceMessage(
                                            L"[HcsVmHost] OpenWsaVirtioFs attached %u/%u share(s) in-process cleanly.",
                                            flexOk, resp.attachedCount);
                                    }
                                } else {
                                    LogServiceMessage(
                                        L"[HcsVmHost] Unified OpenWsaVirtioHost pipe handshake failed ok=%u hr=0x%08lX gpu=%u fs=%u",
                                        ok ? 1u : 0u, static_cast<unsigned long>(resp.hr), resp.gpuAttached, resp.attachedCount);
                                }
                                ULONG pipeSrvPid = 0;
                                if (GetNamedPipeServerProcessId(pipe, &pipeSrvPid) &&
                                    pipeSrvPid != 0 && pipeSrvPid != GetCurrentProcessId()) {
                                    detectedHostPid = pipeSrvPid;
                                }
                                CloseHandle(pipe);
                            } else {
                                LogServiceMessage(
                                    L"[HcsVmHost] Unified OpenWsaVirtioHost pipe %ls open failed err=%lu",
                                    pipeName.c_str(), GetLastError());
                            }
                            GlobalUnlock(hGlobal);
                        }
                    }
                } else {
                    LogServiceMessage(L"[HcsVmHost] CoMarshalInterface(E31AA49B) failed hr=0x%08lX",
                        static_cast<unsigned long>(hrMar));
                }
                stream->Release();
            }
            if (detectedHostPid == 0 && devHostProxy->LastClientPid() != 0 &&
                devHostProxy->LastClientPid() != GetCurrentProcessId()) {
                detectedHostPid = devHostProxy->LastClientPid();
            }
        }
    }

    // 10. Store active VM FIRST, then arm host-process crash watchdog so an abrupt
    //     OpenWsaDeviceHost crash immediately terminates the orphaned HCS VM and unlocks userdata.vhdx.
    {
        std::lock_guard<std::mutex> lock(vmsMutex_);
        vms_[vm->vmIdStr] = vm;
    }

    {
        HANDLE watchProc = nullptr;
        DWORD watchPid = 0;
        if (detectedHostPid != 0) {
            watchProc = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, detectedHostPid);
            if (watchProc) {
                watchPid = detectedHostPid;
            }
        }
        if (!watchProc && hostProcess && hostProcess != INVALID_HANDLE_VALUE) {
            const DWORD passedPid = GetProcessId(hostProcess);
            if (passedPid != 0 && passedPid != GetCurrentProcessId()) {
                if (DuplicateHandle(
                        GetCurrentProcess(),
                        hostProcess,
                        GetCurrentProcess(),
                        &watchProc,
                        SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION,
                        FALSE,
                        0)) {
                    watchPid = passedPid;
                }
            }
        }
        if (watchProc) {
            vm->hostProcessHandle = watchProc;
            vm->hostProcessPid = watchPid;
            vm->hostWatchStopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            if (vm->hostWatchStopEvent) {
                const HcsVmHost* selfHost = this;
                const HANDLE hProc = vm->hostProcessHandle;
                const HANDLE hStop = vm->hostWatchStopEvent;
                const DWORD pid = vm->hostProcessPid;
                const std::wstring vmKey = vm->vmIdStr;
                LogServiceMessage(
                    L"[HcsVmHost] Armed crash watchdog on host pid=%lu for vm=%ls",
                    static_cast<unsigned long>(pid),
                    vmKey.c_str());
                vm->hostWatchThread = std::thread([selfHost, hProc, hStop, pid, vmKey]() {
                    HANDLE waitHandles[2] = {hStop, hProc};
                    const DWORD wr = WaitForMultipleObjects(2, waitHandles, FALSE, INFINITE);
                    if (wr == WAIT_OBJECT_0 + 1) {
                        std::shared_ptr<ActiveHcsVm> target;
                        {
                            std::lock_guard<std::mutex> lock(selfHost->vmsMutex_);
                            auto it = selfHost->vms_.find(vmKey);
                            if (it != selfHost->vms_.end()) {
                                target = std::move(it->second);
                                selfHost->vms_.erase(it);
                            }
                        }
                        if (target) {
                            LogServiceMessage(
                                L"[HcsVmHost] Host process pid=%lu exited unexpectedly -> auto-terminating orphaned VM %ls",
                                static_cast<unsigned long>(pid),
                                vmKey.c_str());
                            selfHost->CleanupVmInstance(target, true);
                            FireExitCallbackOnce(target.get());
                        }
                    }
                });
            }
        }
    }

    *outVmId = vm->vmId;
    if (outNetworkInfo) {
        outNetworkInfo->guestIpAddress = AllocProcessHeapWString(vm->endpointInfo.guestIpAddress);
        outNetworkInfo->hostIpAddress = AllocProcessHeapWString(vm->endpointInfo.hostGatewayIp);
        outNetworkInfo->dnsOrMacString = AllocProcessHeapWString(vm->endpointInfo.macAddress);
        outNetworkInfo->networkModeFlag = vm->endpointInfo.prefixLength;
    }

    LogServiceMessage(
        L"[HcsVmHost] Direct HCS VM started: vmId=%ls mem=%uMiB cpus=%u disks=%u initrd=%ls",
        vm->vmIdStr.c_str(),
        memMb,
        cpuCount,
        options->diskCount,
        initRdPath.c_str());
    return S_OK;
}

HRESULT HcsVmHost::TerminateVm(const GUID* vmId) const {
    if (!IsReady()) {
        return OLE_E_BLANK;
    }
    if (!vmId) {
        return E_INVALIDARG;
    }

    const std::wstring key = HcsJsonBuilder::GuidToLowerString(*vmId, false);
    std::shared_ptr<ActiveHcsVm> vm;
    {
        std::lock_guard<std::mutex> lock(vmsMutex_);
        auto it = vms_.find(key);
        if (it == vms_.end()) {
            return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
        }
        vm = std::move(it->second);
        vms_.erase(it);
    }

    const HRESULT hr = CleanupVmInstance(vm, true);
    FireExitCallbackOnce(vm.get());
    if (FAILED(hr)) return hr;
    LogServiceMessage(L"[HcsVmHost] Direct HCS VM terminated: vmId=%ls", key.c_str());
    return S_OK;
}

HRESULT HcsVmHost::NotifyPreferredInterfaceStateUpdated() const {
    // OpenWSA's WsaBridge / CompatWsaBackend handles host NIC transitions directly.
    return S_OK;
}

HRESULT HcsVmHost::PauseActiveVm() const {
    if (!IsReady() || !hcs_.PauseComputeSystem) {
        return E_NOTIMPL;
    }
    std::shared_ptr<ActiveHcsVm> vm;
    {
        std::lock_guard<std::mutex> lock(vmsMutex_);
        if (vms_.empty()) {
            return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
        }
        vm = vms_.begin()->second;
    }
    if (!vm || !vm->systemHandle) {
        return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
    }
    if (vm->paused.load(std::memory_order_acquire)) {
        return S_OK;
    }
    HCS_OPERATION op = hcs_.CreateOperation(nullptr, nullptr);
    if (!op) {
        return E_OUTOFMEMORY;
    }
    const ULONGLONG t0 = GetTickCount64();
    std::wstring opDoc;
    HRESULT hr = hcs_.PauseComputeSystem(vm->systemHandle, op, nullptr);
    if (SUCCEEDED(hr)) {
        hr = WaitOperation(op, 10000, &opDoc);
    }
    hcs_.CloseOperation(op);
    if (SUCCEEDED(hr)) {
        vm->paused.store(true, std::memory_order_release);
        LogServiceMessage(L"[HcsVmHost] VM paused (vmId=%ls, %llums)",
            vm->vmIdStr.c_str(), static_cast<unsigned long long>(GetTickCount64() - t0));
    } else {
        LogServiceMessage(L"[HcsVmHost] HcsPauseComputeSystem failed hr=0x%08lX doc=%ls",
            static_cast<unsigned long>(hr), opDoc.c_str());
    }
    return hr;
}

HRESULT HcsVmHost::ResumeActiveVm() const {
    if (!IsReady() || !hcs_.ResumeComputeSystem) {
        return E_NOTIMPL;
    }
    std::shared_ptr<ActiveHcsVm> vm;
    {
        std::lock_guard<std::mutex> lock(vmsMutex_);
        if (vms_.empty()) {
            return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
        }
        vm = vms_.begin()->second;
    }
    if (!vm || !vm->systemHandle) {
        return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
    }
    if (!vm->paused.load(std::memory_order_acquire)) {
        return S_OK;
    }
    HCS_OPERATION op = hcs_.CreateOperation(nullptr, nullptr);
    if (!op) {
        return E_OUTOFMEMORY;
    }
    const ULONGLONG t0 = GetTickCount64();
    std::wstring opDoc;
    HRESULT hr = hcs_.ResumeComputeSystem(vm->systemHandle, op, nullptr);
    if (SUCCEEDED(hr)) {
        hr = WaitOperation(op, 10000, &opDoc);
    }
    hcs_.CloseOperation(op);
    if (SUCCEEDED(hr)) {
        vm->paused.store(false, std::memory_order_release);
        LogServiceMessage(L"[HcsVmHost] VM resumed (vmId=%ls, %llums)",
            vm->vmIdStr.c_str(), static_cast<unsigned long long>(GetTickCount64() - t0));
    } else {
        LogServiceMessage(L"[HcsVmHost] HcsResumeComputeSystem failed hr=0x%08lX doc=%ls",
            static_cast<unsigned long>(hr), opDoc.c_str());
    }
    return hr;
}

int HcsVmHost::GetActiveVmPowerState() const noexcept {
    std::lock_guard<std::mutex> lock(vmsMutex_);
    if (vms_.empty()) {
        return 0; // Stopped
    }
    const auto& vm = vms_.begin()->second;
    if (!vm || !vm->systemHandle) {
        return 0;
    }
    return vm->paused.load(std::memory_order_acquire) ? 2 : 1;
}

HRESULT HcsVmHost::RunSmokeBoot(
    uint32_t maxWaitSeconds,
    std::wstring* capturedConsoleOut,
    std::wstring* errorDetail) const {
    if (!IsReady()) {
        if (errorDetail) *errorDetail = L"HcsVmHost is not initialized.";
        return OLE_E_BLANK;
    }

    const std::filesystem::path pkgRoot(packageRoot_);
    const std::wstring kernelPath = (pkgRoot / L"Tools" / L"kernel").wstring();
    if (!std::filesystem::exists(kernelPath)) {
        if (errorDetail) *errorDetail = L"Kernel not found: " + kernelPath;
        return HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);
    }

    std::wstring initRdPath;
    bool usingOpenWsaInitRd = false;
    const std::filesystem::path openWsaInitRd = pkgRoot / L"Tools" / L"openwsa-initrd.img";
    const std::filesystem::path cleanInitRd = pkgRoot / L"Tools" / L"initrd.img.clean";
    const std::filesystem::path mainInitRd = pkgRoot / L"Tools" / L"initrd.img";
    if (std::filesystem::exists(openWsaInitRd)) {
        initRdPath = openWsaInitRd.wstring();
        usingOpenWsaInitRd = true;
    } else if (std::filesystem::exists(cleanInitRd)) {
        initRdPath = cleanInitRd.wstring();
    } else if (std::filesystem::exists(mainInitRd)) {
        initRdPath = mainInitRd.wstring();
    }

    auto vm = std::make_shared<ActiveHcsVm>();
    HRESULT hr = CoCreateGuid(&vm->vmId);
    if (FAILED(hr)) return hr;
    vm->vmIdStr = HcsJsonBuilder::GuidToLowerString(vm->vmId, false);

    // Grant VM read access to kernel & initrd
    if (SUCCEEDED(hcs_.GrantVmAccess(vm->vmIdStr.c_str(), kernelPath.c_str()))) {
        vm->grantedFiles.push_back(kernelPath);
    }
    if (!initRdPath.empty() && SUCCEEDED(hcs_.GrantVmAccess(vm->vmIdStr.c_str(), initRdPath.c_str()))) {
        vm->grantedFiles.push_back(initRdPath);
    }

    GUID pipeGuid{};
    CoCreateGuid(&pipeGuid);
    const std::wstring pipePath = L"\\\\.\\pipe\\" + HcsJsonBuilder::GuidToLowerString(pipeGuid, true);
    vm->hvc0StopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    vm->hvc0Pipe = CreateNamedPipeW(
        pipePath.c_str(),
        PIPE_ACCESS_INBOUND | FILE_FLAG_OVERLAPPED,
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
        1,
        0,
        65536,
        0,
        nullptr);
    if (vm->hvc0Pipe != INVALID_HANDLE_VALUE && vm->hvc0StopEvent) {
        StartHvc0ConsoleReader(vm, L"C:\\ProgramData\\OpenWsaService\\hvc0_smoke.log");
    }

    HcsCreateVmSpec spec{};
    spec.owner = L"OpenWSA-HCS-Smoke";
    spec.kernelFilePath = kernelPath;
    spec.initRdPath = initRdPath;
    spec.kernelCmdLine = usingOpenWsaInitRd
        ? L"initrd=\\openwsa-initrd.img openwsa.smoke=1 panic=-1 nr_cpus=2 console=hvc0 earlyprintk=hvc0 debug loglevel=7"
        : L"panic=-1 nr_cpus=2 console=hvc0 earlyprintk=hvc0 debug loglevel=7";
    spec.memorySizeMb = 1024;
    spec.processorCount = 2;
    spec.hostingProcessNameSuffix = L"OpenWsaSmoke";
    spec.hvc0PipePath = (vm->hvc0Pipe != INVALID_HANDLE_VALUE) ? pipePath : L"";
    spec.hvSocketDefaultBindSddl = L"D:P(A;;FA;;;SY)(A;;FA;;;BA)";
    spec.hvSocketDefaultConnectSddl = L"D:P(A;;FA;;;SY)(A;;FA;;;BA)";
    spec.enablePlan9 = false;
    spec.enableBattery = false;

    const std::wstring createJson = HcsJsonBuilder::BuildCreateSystemJson(spec);
    HCS_OPERATION createOp = hcs_.CreateOperation(nullptr, nullptr);
    if (!createOp) {
        CleanupVmInstance(vm, false);
        return E_OUTOFMEMORY;
    }
    std::wstring opDoc;
    hr = hcs_.CreateComputeSystem(vm->vmIdStr.c_str(), createJson.c_str(), createOp, nullptr, &vm->systemHandle);
    if (SUCCEEDED(hr)) {
        hr = WaitOperation(createOp, 20000, &opDoc);
    }
    hcs_.CloseOperation(createOp);
    if (FAILED(hr) || !vm->systemHandle) {
        if (errorDetail) {
            *errorDetail = L"HcsCreateComputeSystem failed: " + opDoc;
        }
        CleanupVmInstance(vm, false);
        return FAILED(hr) ? hr : E_FAIL;
    }

    HCS_OPERATION startOp = hcs_.CreateOperation(nullptr, nullptr);
    if (!startOp) {
        CleanupVmInstance(vm, false);
        return E_OUTOFMEMORY;
    }
    std::wstring startDoc;
    hr = hcs_.StartComputeSystem(vm->systemHandle, startOp, nullptr);
    if (SUCCEEDED(hr)) {
        hr = WaitOperation(startOp, 20000, &startDoc);
    }
    hcs_.CloseOperation(startOp);
    if (FAILED(hr)) {
        if (errorDetail) {
            *errorDetail = L"HcsStartComputeSystem failed: " + startDoc;
        }
        CleanupVmInstance(vm, true);
        return hr;
    }

    // Wait until kernel banner/init arrives on hvc0 or timeout elapses
    const DWORD deadline = GetTickCount() + (maxWaitSeconds > 0 ? maxWaitSeconds : 5u) * 1000u;
    while (static_cast<LONG>(deadline - GetTickCount()) > 0) {
        if (vm->sawKernelInit.load(std::memory_order_acquire)) {
            Sleep(300);
            break;
        }
        Sleep(100);
    }

    std::string rawConsole;
    {
        std::lock_guard<std::mutex> lock(vm->consoleMutex);
        rawConsole = vm->consoleCapture;
    }

    CleanupVmInstance(vm, true);

    if (capturedConsoleOut) {
        *capturedConsoleOut = Utf8ToWide(rawConsole);
    }
    return S_OK;
}

} // namespace openwsa::service
