#include "VirtioFsHostClient.h"
#include "VmHostSession.h"
#include "WsaClientInterfaces.h"
#include "../Common/VirtioFsPipeProtocol.h"
#include "../Service/WslCoreAbi.h"

#include <Objbase.h>
#include <sddl.h>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

namespace openwsa::client {

namespace {

bool ReadExact(HANDLE pipe, void* dst, size_t bytes) noexcept {
    auto* p = static_cast<uint8_t*>(dst);
    size_t got = 0;
    while (got < bytes) {
        DWORD chunk = 0;
        const DWORD want = static_cast<DWORD>((bytes - got > 65536u) ? 65536u : (bytes - got));
        if (!ReadFile(pipe, p + got, want, &chunk, nullptr) || chunk == 0) {
            return false;
        }
        got += chunk;
    }
    return true;
}

bool WriteExact(HANDLE pipe, const void* src, size_t bytes) noexcept {
    const auto* p = static_cast<const uint8_t*>(src);
    size_t sent = 0;
    while (sent < bytes) {
        DWORD chunk = 0;
        const DWORD want = static_cast<DWORD>((bytes - sent > 65536u) ? 65536u : (bytes - sent));
        if (!WriteFile(pipe, p + sent, want, &chunk, nullptr) || chunk == 0) {
            return false;
        }
        sent += chunk;
    }
    return true;
}

std::wstring FormatGuidUpperNoBraces(const GUID& g) {
    wchar_t buf[64]{};
    swprintf_s(
        buf,
        L"%08X-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X",
        g.Data1, g.Data2, g.Data3,
        g.Data4[0], g.Data4[1], g.Data4[2], g.Data4[3],
        g.Data4[4], g.Data4[5], g.Data4[6], g.Data4[7]);
    return buf;
}

std::wstring FormatGuidLowerNoBraces(const GUID& g) {
    wchar_t buf[64]{};
    swprintf_s(
        buf,
        L"%08lx-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x",
        static_cast<unsigned long>(g.Data1), g.Data2, g.Data3,
        g.Data4[0], g.Data4[1], g.Data4[2], g.Data4[3],
        g.Data4[4], g.Data4[5], g.Data4[6], g.Data4[7]);
    return buf;
}

DWORD CurrentSessionId() noexcept {
    DWORD sid = 0;
    if (ProcessIdToSessionId(GetCurrentProcessId(), &sid)) {
        return sid;
    }
    return WTSGetActiveConsoleSessionId();
}

} // namespace

VirtioFsHostClient::~VirtioFsHostClient() {
    Stop();
}

bool VirtioFsHostClient::Start(VirtioGpuDevice* gpuDevice) noexcept {
    if (running_.load(std::memory_order_acquire)) {
        gpuDevice_ = gpuDevice;
        return true;
    }

    gpuDevice_ = gpuDevice;

    std::wstring hdvErr;
    const HRESULT hrHdv = hdv_.Initialize(&hdvErr);
    if (FAILED(hrHdv)) {
        LogClientMessage(L"OpenWsaVirtioHost: HdvDeviceHostApi init failed hr=0x%08lX (%ls)",
            static_cast<unsigned long>(hrHdv), hdvErr.c_str());
        return false;
    }

    stopEvent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!stopEvent_) {
        LogClientMessage(L"OpenWsaVirtioHost: CreateEvent failed err=%lu", GetLastError());
        return false;
    }

    running_.store(true, std::memory_order_release);
    serverThread_ = std::thread(&VirtioFsHostClient::ServerThreadMain, this);

    const std::wstring pipeName = openwsa::common::BuildVirtioHostPipeNameForSession(CurrentSessionId());
    const ULONGLONG deadline = GetTickCount64() + 1500ull;
    bool ready = false;
    while (GetTickCount64() < deadline) {
        if (WaitNamedPipeW(pipeName.c_str(), 50) || GetLastError() == ERROR_SEM_TIMEOUT) {
            ready = true;
            break;
        }
        Sleep(15);
    }
    LogClientMessage(L"OpenWsaVirtioHost: unified in-process host ready=%u pipe=%ls (gpu=%p, zero wsldevicehost.dll)",
        ready ? 1u : 0u, pipeName.c_str(), gpuDevice_);
    return ready;
}

void VirtioFsHostClient::Stop() noexcept {
    running_.store(false, std::memory_order_release);
    if (stopEvent_) {
        SetEvent(stopEvent_);
    }
    if (serverThread_.joinable()) {
        serverThread_.join();
    }
    if (stopEvent_) {
        CloseHandle(stopEvent_);
        stopEvent_ = nullptr;
    }
    std::lock_guard lock(mutex_);
    TeardownDevicesLocked();
}

void VirtioFsHostClient::TeardownDevicesLocked() noexcept {
    if (gpuTransport_) {
        LogClientMessage(
            L"OpenWsaVirtioHost: GPU OptionC2 telemetry publicDoorbellHr=0x%08lX publicMmioHr=0x%08lX",
            static_cast<unsigned long>(gpuTransport_->LastPublicDoorbellHr()),
            static_cast<unsigned long>(gpuTransport_->LastPublicMmioHr()));
        if (gpuDevice_) {
            gpuDevice_->SetTransport(nullptr);
        }
        gpuTransport_->Detach();
        gpuTransport_->SetDeviceHostExtProxy(nullptr);
        gpuTransport_.reset();
    }

    for (auto& d : devices_) {
        if (d.transport) {
            d.transport->Detach();
            d.transport->SetDeviceHostExtProxy(nullptr);
        }
        d.engine.reset();
        d.transport.reset();
    }
    devices_.clear();

    if (hdvHost_ && hdv_.IsLoaded()) {
        (void)hdv_.TeardownDeviceHost(hdvHost_);
        hdvHost_ = nullptr;
    }
    if (publicHcsSys_ && computeCoreMod_) {
        using FnClose = void(WINAPI*)(HCS_SYSTEM);
        if (auto fnClose = reinterpret_cast<FnClose>(GetProcAddress(computeCoreMod_, "HcsCloseComputeSystem"))) {
            fnClose(publicHcsSys_);
        }
        publicHcsSys_ = nullptr;
    }
    if (computeCoreMod_) {
        FreeLibrary(computeCoreMod_);
        computeCoreMod_ = nullptr;
    }
    if (devHostExtProxy_) {
        devHostExtProxy_->Release();
        devHostExtProxy_ = nullptr;
    }
    if (devHostProxy_) {
        devHostProxy_->Release();
        devHostProxy_ = nullptr;
    }
}

void VirtioFsHostClient::ServerThreadMain() noexcept {
    const HRESULT hrCom = CoInitializeEx(nullptr, COINIT_MULTITHREADED);

    const std::wstring pipeName = openwsa::common::BuildVirtioHostPipeNameForSession(CurrentSessionId());
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (ConvertStringSecurityDescriptorToSecurityDescriptorW(
            L"D:(A;;GA;;;SY)(A;;GA;;;BA)(A;;GA;;;OW)(A;;GA;;;AU)",
            SDDL_REVISION_1,
            &sd,
            nullptr)) {
        sa.lpSecurityDescriptor = sd;
    }

    while (running_.load(std::memory_order_acquire)) {
        if (stopEvent_ && WaitForSingleObject(stopEvent_, 0) == WAIT_OBJECT_0) {
            break;
        }

        HANDLE pipe = CreateNamedPipeW(
            pipeName.c_str(),
            PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
            PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
            1,
            64 * 1024,
            64 * 1024,
            0,
            sd ? &sa : nullptr);
        if (pipe == INVALID_HANDLE_VALUE) {
            LogClientMessage(L"OpenWsaVirtioHost: CreateNamedPipe(%ls) failed err=%lu", pipeName.c_str(), GetLastError());
            Sleep(100);
            continue;
        }

        OVERLAPPED ov{};
        ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        bool connected = false;
        if (ConnectNamedPipe(pipe, &ov)) {
            connected = true;
        } else {
            const DWORD err = GetLastError();
            if (err == ERROR_PIPE_CONNECTED) {
                connected = true;
            } else if (err == ERROR_IO_PENDING && ov.hEvent) {
                HANDLE waits[2] = {ov.hEvent, stopEvent_};
                const DWORD waitCount = stopEvent_ ? 2u : 1u;
                const DWORD w = WaitForMultipleObjects(waitCount, waits, FALSE, INFINITE);
                if (w == WAIT_OBJECT_0) {
                    DWORD dummy = 0;
                    connected = GetOverlappedResult(pipe, &ov, &dummy, FALSE) != FALSE;
                } else {
                    CancelIoEx(pipe, &ov);
                }
            }
        }
        if (ov.hEvent) {
            CloseHandle(ov.hEvent);
        }

        if (connected && running_.load(std::memory_order_acquire)) {
            HandlePipeClient(pipe);
            FlushFileBuffers(pipe);
            DisconnectNamedPipe(pipe);
        }
        CloseHandle(pipe);
    }

    if (sd) {
        LocalFree(sd);
    }
    if (SUCCEEDED(hrCom)) {
        CoUninitialize();
    }
}

void VirtioFsHostClient::HandlePipeClient(HANDLE pipe) noexcept {
    openwsa::common::VirtioFsAttachResponseHeader resp{};
    std::vector<GUID> attachedInstIds;

    openwsa::common::VirtioFsAttachRequestHeader req{};
    if (!ReadExact(pipe, &req, sizeof(req)) ||
        req.magic != openwsa::common::kVirtioFsPipeMagic ||
        req.version != openwsa::common::kVirtioFsPipeVersion ||
        req.objrefBytes == 0 || req.objrefBytes > 256 * 1024 ||
        req.shareCount > 32) {
        resp.hr = E_INVALIDARG;
        (void)WriteExact(pipe, &resp, sizeof(resp));
        return;
    }

    std::vector<uint8_t> objref(req.objrefBytes);
    if (!ReadExact(pipe, objref.data(), objref.size())) {
        resp.hr = E_FAIL;
        (void)WriteExact(pipe, &resp, sizeof(resp));
        return;
    }

    const std::wstring vmIdUpper = FormatGuidUpperNoBraces(req.vmId);
    const std::wstring vmIdLower = FormatGuidLowerNoBraces(req.vmId);

    std::vector<openwsa::service::VirtioFsShareConfig> shares;
    shares.reserve(req.shareCount);
    for (uint32_t i = 0; i < req.shareCount; ++i) {
        openwsa::common::VirtioFsShareWireEntryHeader sh{};
        if (!ReadExact(pipe, &sh, sizeof(sh)) ||
            sh.tagBytes > 256 || sh.rootPathChars > 4096 || sh.shmNamespaceChars > 256) {
            resp.hr = E_INVALIDARG;
            (void)WriteExact(pipe, &resp, sizeof(resp));
            return;
        }
        openwsa::service::VirtioFsShareConfig cfg{};
        cfg.vmIdUpperNoBraces = vmIdUpper;
        cfg.defaultUid = sh.defaultUid;
        cfg.defaultGid = sh.defaultGid;
        cfg.dirMode = sh.dirMode;
        cfg.fileMode = sh.fileMode;
        cfg.daxWindowBytes = sh.daxWindowBytes;
        if (sh.tagBytes > 0) {
            cfg.tag.resize(sh.tagBytes);
            if (!ReadExact(pipe, cfg.tag.data(), sh.tagBytes)) {
                resp.hr = E_FAIL;
                (void)WriteExact(pipe, &resp, sizeof(resp));
                return;
            }
        }
        if (sh.rootPathChars > 0) {
            cfg.hostRootPath.resize(sh.rootPathChars);
            if (!ReadExact(pipe, cfg.hostRootPath.data(), sh.rootPathChars * sizeof(wchar_t))) {
                resp.hr = E_FAIL;
                (void)WriteExact(pipe, &resp, sizeof(resp));
                return;
            }
        }
        if (sh.shmNamespaceChars > 0) {
            cfg.sharedMemNamespace.resize(sh.shmNamespaceChars);
            if (!ReadExact(pipe, cfg.sharedMemNamespace.data(), sh.shmNamespaceChars * sizeof(wchar_t))) {
                resp.hr = E_FAIL;
                (void)WriteExact(pipe, &resp, sizeof(resp));
                return;
            }
        }
        shares.push_back(std::move(cfg));
    }

    // Unmarshal OpenWsaDeviceHostProxy from WsaService
    HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, objref.size());
    if (!hMem) {
        resp.hr = E_OUTOFMEMORY;
        (void)WriteExact(pipe, &resp, sizeof(resp));
        return;
    }
    void* pMem = GlobalLock(hMem);
    if (pMem) {
        std::memcpy(pMem, objref.data(), objref.size());
        GlobalUnlock(hMem);
    }

    IStream* stream = nullptr;
    HRESULT hr = CreateStreamOnHGlobal(hMem, TRUE, &stream);
    if (FAILED(hr) || !stream) {
        GlobalFree(hMem);
        resp.hr = FAILED(hr) ? hr : E_FAIL;
        (void)WriteExact(pipe, &resp, sizeof(resp));
        return;
    }

    constexpr GUID kIidProxy = {
        0xE31AA49B, 0x0914, 0x465E, {0xB1, 0x45, 0x1B, 0x9B, 0xA1, 0x3E, 0xFB, 0x10}};
    constexpr GUID kIidExt = {
        0x8434F839, 0xCA86, 0x495D, {0x8A, 0x75, 0x7E, 0xB3, 0x6D, 0x07, 0x3F, 0xFE}};
    IUnknown* proxy = nullptr;
    hr = CoUnmarshalInterface(stream, kIidProxy, reinterpret_cast<void**>(&proxy));
    stream->Release();
    if (FAILED(hr) || !proxy) {
        LogClientMessage(L"OpenWsaVirtioHost: CoUnmarshalInterface(E31AA49B) failed hr=0x%08lX",
            static_cast<unsigned long>(hr));
        resp.hr = FAILED(hr) ? hr : E_FAIL;
        (void)WriteExact(pipe, &resp, sizeof(resp));
        return;
    }

    IUnknown* extProxy = nullptr;
    (void)proxy->QueryInterface(kIidExt, reinterpret_cast<void**>(&extProxy));

    // =========================================================================
    // Option C1 Probe: test whether unprivileged user-session WsaClient can use
    // 100% public HcsOpenComputeSystem + HdvInitializeDeviceHost without proxy!
    // =========================================================================
    HDV_HOST newHost = nullptr;
    HCS_SYSTEM probeSys = nullptr;
    HMODULE ccMod = LoadLibraryExW(L"computecore.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    HRESULT c1OpenHr = E_NOTIMPL;
    HRESULT c1InitHr = E_NOTIMPL;
    bool usedPublicHost = false;

    if (ccMod) {
        using FnOpen = HRESULT(WINAPI*)(PCWSTR, DWORD, HCS_SYSTEM*);
        using FnClose = void(WINAPI*)(HCS_SYSTEM);
        auto fnOpen = reinterpret_cast<FnOpen>(GetProcAddress(ccMod, "HcsOpenComputeSystem"));
        auto fnClose = reinterpret_cast<FnClose>(GetProcAddress(ccMod, "HcsCloseComputeSystem"));
        if (fnOpen) {
            c1OpenHr = fnOpen(vmIdLower.c_str(), GENERIC_ALL, &probeSys);
            if (SUCCEEDED(c1OpenHr) && probeSys) {
                c1InitHr = hdv_.InitializeDeviceHost(probeSys, &newHost);
                if (SUCCEEDED(c1InitHr) && newHost) {
                    usedPublicHost = true;
                } else {
                    if (fnClose) fnClose(probeSys);
                    probeSys = nullptr;
                    newHost = nullptr;
                }
            }
        }
        if (!usedPublicHost) {
            FreeLibrary(ccMod);
            ccMod = nullptr;
        }
    }
    resp.optionC1OpenHr = c1OpenHr;
    resp.optionC1InitHr = c1InitHr;
    resp.usedPublicHdvHost = usedPublicHost ? 1u : 0u;
    LogClientMessage(
        L"OpenWsaVirtioHost[OptionC1 Probe]: HcsOpenComputeSystem=0x%08lX HdvInitializeDeviceHost=0x%08lX -> usedPublic=%u",
        static_cast<unsigned long>(c1OpenHr),
        static_cast<unsigned long>(c1InitHr),
        resp.usedPublicHdvHost);

    if (!usedPublicHost) {
        hr = hdv_.InitializeDeviceHostForProxy(&req.vmId, proxy, &newHost);
        LogClientMessage(
            L"OpenWsaVirtioHost[pid=%lu]: HdvInitializeDeviceHostForProxy -> hr=0x%08lX host=%p extProxy=%p",
            static_cast<unsigned long>(GetCurrentProcessId()),
            static_cast<unsigned long>(hr), newHost, extProxy);
        if (FAILED(hr) || !newHost) {
            if (extProxy) extProxy->Release();
            proxy->Release();
            resp.hr = FAILED(hr) ? hr : E_FAIL;
            (void)WriteExact(pipe, &resp, sizeof(resp));
            return;
        }
    }

    {
        std::lock_guard lock(mutex_);
        TeardownDevicesLocked();
        publicHcsSys_ = probeSys;
        computeCoreMod_ = ccMod;
        hdvHost_ = newHost;
        devHostProxy_ = proxy;
        devHostExtProxy_ = extProxy;

        // 1. Attach OpenWsaVirtioGpu (100% open-source Virtio-GPU 1.0 + Gfxstream, zero wsldevicehost.dll!)
        if (req.attachGpu != 0 && gpuDevice_ && gpuDevice_->IsRunning()) {
            gpuDevice_->SetVmId(req.vmId);
            if (req.gpuBar4Bytes >= (64ull << 20)) {
                gpuDevice_->SetBar4SizeBytes(req.gpuBar4Bytes);
            }
            GUID gpuInstId{};
            CoCreateGuid(&gpuInstId);
            auto gpuTr = std::make_unique<openwsa::service::VirtioPciTransport>(&hdv_, gpuDevice_);
            if (!usedPublicHost && devHostExtProxy_) {
                gpuTr->SetDeviceHostExtProxy(devHostExtProxy_);
            }
            gpuDevice_->SetTransport(gpuTr.get());
            const HRESULT hrGpu = gpuTr->Attach(hdvHost_, kClsidVirtioGpuDevice, gpuInstId);
            if (SUCCEEDED(hrGpu)) {
                gpuTransport_ = std::move(gpuTr);
                resp.gpuAttached = 1u;
                resp.gpuInstanceId = gpuInstId;
                LogClientMessage(
                    L"OpenWsaVirtioHost: attached OpenWsaVirtioGpu (0x1AF4/0x1050, BAR4=%llu MiB, ZERO wsldevicehost.dll) OK",
                    static_cast<unsigned long long>(gpuDevice_->SharedMemoryBar4SizeBytes() >> 20));
            } else {
                gpuDevice_->SetTransport(nullptr);
                LogClientMessage(L"OpenWsaVirtioHost: OpenWsaVirtioGpu Attach failed hr=0x%08lX",
                    static_cast<unsigned long>(hrGpu));
            }
        }

        // 2. Attach all 5 OpenWsaVirtioFs + DAX shares on the EXACT SAME HDV_HOST!
        for (auto& cfg : shares) {
            if (!cfg.hostRootPath.empty()) {
                std::error_code ec;
                std::filesystem::create_directories(cfg.hostRootPath, ec);
            }
            GUID instId{};
            CoCreateGuid(&instId);
            const std::string tagCopy = cfg.tag;
            auto engine = std::make_unique<openwsa::service::VirtioFsEngine>(std::move(cfg));
            auto transport = std::make_unique<openwsa::service::VirtioPciTransport>(&hdv_, engine.get());
            if (!usedPublicHost && devHostExtProxy_) {
                transport->SetDeviceHostExtProxy(devHostExtProxy_);
            }
            engine->SetTransport(transport.get());
            const HRESULT hrAttach = transport->Attach(hdvHost_, openwsa::service::kGuidWsaPlan9Share, instId);
            if (SUCCEEDED(hrAttach)) {
                devices_.push_back({std::move(engine), std::move(transport)});
                attachedInstIds.push_back(instId);
                LogClientMessage(L"OpenWsaVirtioHost: attached OpenWsaVirtioFs tag='%S' OK", tagCopy.c_str());
            } else {
                LogClientMessage(L"OpenWsaVirtioHost: attach tag='%S' failed hr=0x%08lX",
                    tagCopy.c_str(), static_cast<unsigned long>(hrAttach));
            }
        }
    }

    resp.hr = (resp.gpuAttached || !attachedInstIds.empty()) ? S_OK : E_FAIL;
    resp.attachedCount = static_cast<uint32_t>(attachedInstIds.size());
    if (WriteExact(pipe, &resp, sizeof(resp)) && !attachedInstIds.empty()) {
        (void)WriteExact(pipe, attachedInstIds.data(), attachedInstIds.size() * sizeof(GUID));
    }
}

} // namespace openwsa::client
