#include "VirtioGpuDevice.h"
#include "../Common/ClientLog.h"

#include <Objbase.h>
#include <dxgi1_6.h>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <filesystem>
#include <vector>

namespace openwsa::client {

namespace {

std::atomic<VirtioGpuDevice*> g_activeGpuDevice{nullptr};

struct StreamRendererParam {
    uint64_t key;
    uint64_t value;
};

struct StreamRendererCreateArgs {
    uint32_t handle;
    uint32_t target;
    uint32_t format;
    uint32_t bind;
    uint32_t width;
    uint32_t height;
    uint32_t depth;
    uint32_t arraySize;
    uint32_t lastLevel;
    uint32_t nrSamples;
    uint32_t flags;
};

struct StreamRendererCreateBlobArgs {
    uint32_t blobMem;
    uint32_t blobFlags;
    uint64_t size;
    uint64_t blobId;
};

struct StreamRendererCommand {
    uint32_t ctxId;
    uint32_t cmdSize;
    const void* cmd;
};

struct IoVec {
    void* iovBase;
    size_t iovLen;
};

struct LatteOperations {
    void*(__cdecl* hostmem_register)(uint64_t size);
    void(__cdecl* hostmem_unregister)(void* ptr);
    void(__cdecl* do_map)(uint64_t grallocId, uint64_t size, HANDLE* outHandle);
};

// Virtio GPU wire constants (matches Linux virtio_gpu.h & WsaClient!0x14014a5b0)
constexpr uint32_t kVirtioGpuCmdGetDisplayInfo = 0x0100;
constexpr uint32_t kVirtioGpuCmdResourceUnref = 0x0102;
constexpr uint32_t kVirtioGpuCmdResourceAttachBacking = 0x0106;
constexpr uint32_t kVirtioGpuCmdResourceDetachBacking = 0x0107;
constexpr uint32_t kVirtioGpuCmdGetCapsetInfo = 0x0108;
constexpr uint32_t kVirtioGpuCmdGetCapset = 0x0109;
constexpr uint32_t kVirtioGpuCmdResourceCreateBlob = 0x010C;

constexpr uint32_t kVirtioGpuCmdCtxDestroy = 0x0201;
constexpr uint32_t kVirtioGpuCmdCtxAttachResource = 0x0202;
constexpr uint32_t kVirtioGpuCmdCtxDetachResource = 0x0203;
constexpr uint32_t kVirtioGpuCmdResourceCreate3D = 0x0204;
constexpr uint32_t kVirtioGpuCmdTransferToHost3D = 0x0205;
constexpr uint32_t kVirtioGpuCmdTransferFromHost3D = 0x0206;
constexpr uint32_t kVirtioGpuCmdSubmit3D = 0x0207;
constexpr uint32_t kVirtioGpuCmdResourceMapBlob = 0x0208;
constexpr uint32_t kVirtioGpuCmdResourceUnmapBlob = 0x0209;

constexpr uint32_t kVirtioGpuRespOkNodata = 0x1100;
constexpr uint32_t kVirtioGpuRespOkDisplayInfo = 0x1101;
constexpr uint32_t kVirtioGpuRespOkCapsetInfo = 0x1102;
constexpr uint32_t kVirtioGpuRespOkCapset = 0x1103;
constexpr uint32_t kVirtioGpuRespOkMapInfo = 0x1106;

constexpr uint32_t kVirtioGpuRespErrUnspec = 0x1200;
constexpr uint32_t kVirtioGpuRespErrOutOfMemory = 0x1201;
constexpr uint32_t kVirtioGpuRespErrInvalidParameter = 0x1204;
constexpr uint32_t kVirtioGpuRespErrInvalidContextId = 0x1205;

template <typename Fn>
bool ResolveProc(HMODULE mod, const char* name, Fn& out) noexcept {
    out = reinterpret_cast<Fn>(GetProcAddress(mod, name));
    return out != nullptr;
}

std::wstring ResolveWsaPackageRoot() {
    wchar_t envBuf[MAX_PATH]{};
    const DWORD envLen = GetEnvironmentVariableW(L"WSA_PACKAGE_ROOT", envBuf, MAX_PATH);
    if (envLen > 0 && envLen < MAX_PATH && std::filesystem::exists(std::filesystem::path(envBuf) / L"gfxstream_backend.dll")) {
        return std::wstring(envBuf, envLen);
    }

    wchar_t exePath[MAX_PATH]{};
    if (GetModuleFileNameW(nullptr, exePath, MAX_PATH) > 0) {
        std::filesystem::path p(exePath);
        auto dir = p.parent_path();
        if (std::filesystem::exists(dir / L"gfxstream_backend.dll")) {
            return dir.wstring();
        }
        if (std::filesystem::exists(dir.parent_path() / L"gfxstream_backend.dll")) {
            return dir.parent_path().wstring();
        }
    }

    const std::wstring defaultRoot = L"D:\\WSABuilds\\WSA";
    if (std::filesystem::exists(std::filesystem::path(defaultRoot) / L"gfxstream_backend.dll")) {
        return defaultRoot;
    }
    return {};
}

std::wstring EnsureHostMemTempDir() {
    wchar_t tempBuf[MAX_PATH]{};
    DWORD n = GetTempPathW(MAX_PATH, tempBuf);
    std::filesystem::path base = (n > 0 && n < MAX_PATH) ? std::filesystem::path(tempBuf) : std::filesystem::path(L"C:\\Windows\\Temp");
    std::filesystem::path dir = base / L"OpenWsaHostMem";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    return dir.wstring();
}

uint32_t ReadU32(const uint8_t* p) noexcept {
    uint32_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

uint64_t ReadU64(const uint8_t* p) noexcept {
    uint64_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

void WriteU32(uint8_t* p, uint32_t v) noexcept {
    std::memcpy(p, &v, sizeof(v));
}

void WriteU64(uint8_t* p, uint64_t v) noexcept {
    std::memcpy(p, &v, sizeof(v));
}

} // namespace

VirtioGpuDevice::~VirtioGpuDevice() {
    Stop();
}

bool VirtioGpuDevice::InitD3D11() noexcept {
    const D3D_FEATURE_LEVEL levels[] = {
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0,
    };
    const UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;

    // Honor OpenWsaSettings GraphicsPreference (0=HighPerformance, 1=PowerSaving, 2=SpecificGpu) + GpuName.
    DWORD gpuPref = 0;
    DWORD gpuPrefSize = sizeof(gpuPref);
    RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\WSA", L"GraphicsPreference",
        RRF_RT_REG_DWORD, nullptr, &gpuPref, &gpuPrefSize);

    wchar_t gpuNameBuf[256]{};
    DWORD gpuNameSize = sizeof(gpuNameBuf);
    std::wstring preferredGpuName;
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\WSA", L"GpuName",
            RRF_RT_REG_SZ, nullptr, gpuNameBuf, &gpuNameSize) == ERROR_SUCCESS && gpuNameBuf[0]) {
        preferredGpuName = gpuNameBuf;
    }

    IDXGIAdapter1* selectedAdapter = nullptr;
    std::wstring selectedName;
    uint64_t selectedVramMb = 0;

    IDXGIFactory6* factory6 = nullptr;
    if (SUCCEEDED(CreateDXGIFactory1(__uuidof(IDXGIFactory6), reinterpret_cast<void**>(&factory6))) && factory6) {
        if (gpuPref == 2u && !preferredGpuName.empty()) {
            for (UINT i = 0;; ++i) {
                IDXGIAdapter1* cand = nullptr;
                if (factory6->EnumAdapters1(i, &cand) == DXGI_ERROR_NOT_FOUND) break;
                if (!cand) continue;
                DXGI_ADAPTER_DESC1 desc{};
                if (SUCCEEDED(cand->GetDesc1(&desc)) && (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) == 0 &&
                    _wcsicmp(desc.Description, preferredGpuName.c_str()) == 0) {
                    selectedAdapter = cand;
                    selectedName = desc.Description;
                    selectedVramMb = desc.DedicatedVideoMemory >> 20;
                    break;
                }
                cand->Release();
            }
        }
        if (!selectedAdapter) {
            const DXGI_GPU_PREFERENCE dxgiPref = (gpuPref == 1u)
                ? DXGI_GPU_PREFERENCE_MINIMUM_POWER
                : DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE;
            for (UINT i = 0;; ++i) {
                IDXGIAdapter1* cand = nullptr;
                if (factory6->EnumAdapterByGpuPreference(i, dxgiPref, __uuidof(IDXGIAdapter1),
                        reinterpret_cast<void**>(&cand)) == DXGI_ERROR_NOT_FOUND) {
                    break;
                }
                if (!cand) continue;
                DXGI_ADAPTER_DESC1 desc{};
                if (SUCCEEDED(cand->GetDesc1(&desc)) && (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) == 0) {
                    selectedAdapter = cand;
                    selectedName = desc.Description;
                    selectedVramMb = desc.DedicatedVideoMemory >> 20;
                    break;
                }
                cand->Release();
            }
        }
        factory6->Release();
    }

    D3D_FEATURE_LEVEL chosen{};
    HRESULT hr = E_FAIL;
    if (selectedAdapter) {
        hr = D3D11CreateDevice(
            selectedAdapter,
            D3D_DRIVER_TYPE_UNKNOWN,
            nullptr,
            flags,
            levels,
            ARRAYSIZE(levels),
            D3D11_SDK_VERSION,
            &d3dDevice_,
            &chosen,
            &d3dContext_);
        selectedAdapter->Release();
        selectedAdapter = nullptr;
        if (SUCCEEDED(hr)) {
            LogClientMessage(
                L"VirtioGpuDevice: selected GPU '%ls' (pref=%u, reqName='%ls', dedicatedVRAM=%llu MiB)",
                selectedName.c_str(), gpuPref, preferredGpuName.c_str(),
                static_cast<unsigned long long>(selectedVramMb));
        }
    }
    if (FAILED(hr)) {
        hr = D3D11CreateDevice(
            nullptr,
            D3D_DRIVER_TYPE_HARDWARE,
            nullptr,
            flags,
            levels,
            ARRAYSIZE(levels),
            D3D11_SDK_VERSION,
            &d3dDevice_,
            &chosen,
            &d3dContext_);
    }
    if (FAILED(hr)) {
        hr = D3D11CreateDevice(
            nullptr,
            D3D_DRIVER_TYPE_WARP,
            nullptr,
            flags,
            levels,
            ARRAYSIZE(levels),
            D3D11_SDK_VERSION,
            &d3dDevice_,
            &chosen,
            &d3dContext_);
    }
    if (FAILED(hr) || !d3dDevice_ || !d3dContext_) {
        LogClientMessage(L"VirtioGpuDevice: D3D11CreateDevice failed hr=0x%08lX", static_cast<unsigned long>(hr));
        return false;
    }

    ID3D11Multithread* mt = nullptr;
    if (SUCCEEDED(d3dDevice_->QueryInterface(__uuidof(ID3D11Multithread), reinterpret_cast<void**>(&mt))) && mt) {
        mt->SetMultithreadProtected(TRUE);
        mt->Release();
    }

    hr = d3dDevice_->QueryInterface(__uuidof(ID3D11Device5), reinterpret_cast<void**>(&d3dDevice5_));
    if (FAILED(hr)) {
        LogClientMessage(L"VirtioGpuDevice: QI ID3D11Device5 failed hr=0x%08lX", static_cast<unsigned long>(hr));
        return false;
    }
    hr = d3dContext_->QueryInterface(__uuidof(ID3D11DeviceContext4), reinterpret_cast<void**>(&d3dContext4_));
    if (FAILED(hr)) {
        LogClientMessage(L"VirtioGpuDevice: QI ID3D11DeviceContext4 failed hr=0x%08lX", static_cast<unsigned long>(hr));
        return false;
    }
    return true;
}

bool VirtioGpuDevice::LoadGraphicsModules() noexcept {
    const std::wstring pkgRoot = ResolveWsaPackageRoot();
    if (pkgRoot.empty()) {
        LogClientMessage(L"VirtioGpuDevice: failed to locate WSA package root containing gfxstream_backend.dll");
        return false;
    }

    const std::filesystem::path rootPath(pkgRoot);
    const std::wstring gfxPath = (rootPath / L"gfxstream_backend.dll").wstring();

    SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_DEFAULT_DIRS | LOAD_LIBRARY_SEARCH_USER_DIRS);
    AddDllDirectory(pkgRoot.c_str());

    gfxModule_ = LoadLibraryExW(gfxPath.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (!gfxModule_) {
        gfxModule_ = LoadLibraryW(gfxPath.c_str());
    }
    if (!gfxModule_) {
        LogClientMessage(L"VirtioGpuDevice: LoadLibrary(%ls) failed err=%lu", gfxPath.c_str(), GetLastError());
        return false;
    }

    const bool ok =
        ResolveProc(gfxModule_, "gfxstream_set_latte_operations", gfx_.set_latte_operations) &&
        ResolveProc(gfxModule_, "gfxstream_set_d3d_device", gfx_.set_d3d_device) &&
        ResolveProc(gfxModule_, "stream_renderer_init", gfx_.init) &&
        ResolveProc(gfxModule_, "stream_renderer_teardown", gfx_.teardown) &&
        ResolveProc(gfxModule_, "stream_renderer_resource_create", gfx_.resource_create) &&
        ResolveProc(gfxModule_, "stream_renderer_resource_unref", gfx_.resource_unref) &&
        ResolveProc(gfxModule_, "stream_renderer_resource_attach_iov", gfx_.resource_attach_iov) &&
        ResolveProc(gfxModule_, "stream_renderer_resource_detach_iov", gfx_.resource_detach_iov) &&
        ResolveProc(gfxModule_, "stream_renderer_create_blob", gfx_.create_blob) &&
        ResolveProc(gfxModule_, "stream_renderer_resource_map", gfx_.resource_map) &&
        ResolveProc(gfxModule_, "stream_renderer_resource_unmap", gfx_.resource_unmap) &&
        ResolveProc(gfxModule_, "stream_renderer_platform_resource_info", gfx_.platform_resource_info) &&
        ResolveProc(gfxModule_, "stream_renderer_get_cap_set", gfx_.get_cap_set) &&
        ResolveProc(gfxModule_, "stream_renderer_fill_caps", gfx_.fill_caps) &&
        ResolveProc(gfxModule_, "stream_renderer_context_create", gfx_.context_create) &&
        ResolveProc(gfxModule_, "stream_renderer_context_destroy", gfx_.context_destroy) &&
        ResolveProc(gfxModule_, "stream_renderer_ctx_attach_resource", gfx_.ctx_attach_resource) &&
        ResolveProc(gfxModule_, "stream_renderer_ctx_detach_resource", gfx_.ctx_detach_resource) &&
        ResolveProc(gfxModule_, "stream_renderer_submit_cmd", gfx_.submit_cmd) &&
        ResolveProc(gfxModule_, "stream_renderer_transfer_write_iov", gfx_.transfer_write_iov) &&
        ResolveProc(gfxModule_, "stream_renderer_transfer_read_iov", gfx_.transfer_read_iov) &&
        ResolveProc(gfxModule_, "gfxstream_backend_create_channel", gfx_.create_channel) &&
        ResolveProc(gfxModule_, "gfxstream_backend_channel_op", gfx_.channel_op) &&
        ResolveProc(gfxModule_, "gfxstream_backend_close_channel", gfx_.close_channel);

    if (!ok) {
        LogClientMessage(L"VirtioGpuDevice: failed resolving required exports from %ls", pkgRoot.c_str());
        return false;
    }
    return true;
}

bool VirtioGpuDevice::Start(bool /*legacyUnused*/) noexcept {
    if (initialized_.load(std::memory_order_acquire)) {
        return true;
    }

    if (!InitD3D11() || !LoadGraphicsModules()) {
        Stop();
        return false;
    }

    g_activeGpuDevice.store(this, std::memory_order_release);

    static constexpr LatteOperations kLatteOps = {
        &VirtioGpuDevice::OnHostMemRegister,
        &VirtioGpuDevice::OnHostMemUnregister,
        &VirtioGpuDevice::OnDoMapGralloc,
    };
    gfx_.set_latte_operations(&kLatteOps);
    gfx_.set_d3d_device(d3dDevice_);

    // Honor OpenWsaSettings VulkanDriver (0=None, 1=SystemDefault; legacy 2=D3D12 falls back to SystemDefault)
    DWORD vulkanPref = 1;
    DWORD vulkanPrefSize = sizeof(vulkanPref);
    RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\WSA", L"VulkanDriver",
        RRF_RT_REG_DWORD, nullptr, &vulkanPref, &vulkanPrefSize);
    const bool enableVulkan = (vulkanPref != 0u);
    // Param keys match WsaClient!0x1400a7177..0x1400a72ba (key=2 is STREAM_RENDERER_PARAM_RENDERER_FLAGS)
    // 0x01=USE_EGL_BIT | 0x10=USE_GLES_BIT | 0x20=USE_VK_BIT
    const uint64_t rendererFlags = enableVulkan ? 0x31ULL : 0x11ULL;
    LogClientMessage(L"VirtioGpuDevice: stream_renderer_init flags=0x%llX (vulkan=%ls, pref=%lu)",
        static_cast<unsigned long long>(rendererFlags),
        enableVulkan ? L"enabled" : L"disabled_gles_only",
        static_cast<unsigned long>(vulkanPref));
    const StreamRendererParam params[5] = {
        {2, rendererFlags},
        {1, 0},
        {3, reinterpret_cast<uint64_t>(&VirtioGpuDevice::OnFenceCallback)},
        {4, 1},
        {5, 1},
    };
    const int initRc = gfx_.init(params, 5);
    if (initRc != 0) {
        LogClientMessage(L"VirtioGpuDevice: stream_renderer_init returned %d", initRc);
        Stop();
        return false;
    }
    gfxInitialized_ = true;

    initialized_.store(true, std::memory_order_release);
    LogClientMessage(L"VirtioGpuDevice: OpenWsaVirtioGpu initialized (zero wsldevicehost.dll, bar4=%llu MiB)",
        static_cast<unsigned long long>(bar4SizeBytes_ >> 20));
    return true;
}

void VirtioGpuDevice::SetTransport(openwsa::service::VirtioPciTransport* transport) noexcept {
    if (!transport) {
        // Unmap all guest apertures & BAR4 sections while transport is still valid
        OnReset();
    }
    transport_.store(transport, std::memory_order_release);
}

void VirtioGpuDevice::OnReset() noexcept {
    std::lock_guard lock(stateMutex_);
    for (auto& kv : hostMemMap_) {
        if (kv.second) {
            UnmapHostMemSections(*kv.second);
        }
    }
    for (auto& kv : attachedResources_) {
        CleanupAttachedResource(std::move(kv.second));
    }
    attachedResources_.clear();
}

void VirtioGpuDevice::Stop() noexcept {
    initialized_.store(false, std::memory_order_release);

    if (gfxInitialized_ && gfx_.teardown) {
        gfx_.teardown();
        gfxInitialized_ = false;
    }

    {
        std::lock_guard lock(stateMutex_);
        for (auto& kv : hostMemMap_) {
            CleanupHostMemEntry(std::move(kv.second));
        }
        hostMemMap_.clear();
        for (auto& kv : attachedResources_) {
            CleanupAttachedResource(std::move(kv.second));
        }
        attachedResources_.clear();
    }

    transport_.store(nullptr, std::memory_order_release);

    if (d3dContext4_) {
        d3dContext4_->Release();
        d3dContext4_ = nullptr;
    }
    if (d3dContext_) {
        d3dContext_->Release();
        d3dContext_ = nullptr;
    }
    if (d3dDevice5_) {
        d3dDevice5_->Release();
        d3dDevice5_ = nullptr;
    }
    if (d3dDevice_) {
        d3dDevice_->Release();
        d3dDevice_ = nullptr;
    }

    VirtioGpuDevice* expected = this;
    g_activeGpuDevice.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel);
    LogClientMessage(L"VirtioGpuDevice: stopped cleanly");
}

void VirtioGpuDevice::SetVmId(const GUID& vmId) noexcept {
    std::lock_guard lock(vmIdMutex_);
    vmId_ = vmId;
    hasVmId_ = true;
}

std::wstring VirtioGpuDevice::GetVmIdUpperNoBraces() const {
    GUID id{};
    {
        std::lock_guard lock(vmIdMutex_);
        if (!hasVmId_) {
            return {};
        }
        id = vmId_;
    }
    wchar_t buf[64]{};
    _snwprintf_s(
        buf,
        _TRUNCATE,
        L"%08X-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X",
        id.Data1,
        id.Data2,
        id.Data3,
        id.Data4[0], id.Data4[1],
        id.Data4[2], id.Data4[3], id.Data4[4], id.Data4[5], id.Data4[6], id.Data4[7]);
    return std::wstring(buf);
}

int VirtioGpuDevice::CreateGskChannel() noexcept {
    if (!initialized_.load(std::memory_order_acquire) || !gfx_.create_channel) {
        return -1;
    }
    return gfx_.create_channel();
}

void VirtioGpuDevice::ProcessGskChannelOp(int channelId, uint8_t* buffer, uint32_t length) noexcept {
    if (!initialized_.load(std::memory_order_acquire) || !gfx_.channel_op || !buffer) {
        return;
    }
    gfx_.channel_op(channelId, buffer, length);
}

void VirtioGpuDevice::CloseGskChannel(int channelId) noexcept {
    if (!gfx_.close_channel || channelId < 0) {
        return;
    }
    gfx_.close_channel(channelId);
}

void VirtioGpuDevice::OnFenceCallback(void* /*cookie*/, uint32_t /*ringIdx*/, uint64_t /*fenceId*/) noexcept {}

void VirtioGpuDevice::ReadDeviceConfig(uint32_t offset, uint32_t length, uint8_t* outBuf) const noexcept {
    if (!outBuf || length == 0) return;
    static constexpr uint32_t kGpuConfig[4] = {0u, 0u, 1u, 2u}; // events_read, events_clear, num_scanouts=1, num_capsets=2
    const auto* raw = reinterpret_cast<const uint8_t*>(kGpuConfig);
    std::memset(outBuf, 0, length);
    if (offset < sizeof(kGpuConfig)) {
        const size_t avail = sizeof(kGpuConfig) - offset;
        const size_t n = (length < avail) ? length : avail;
        std::memcpy(outBuf, raw + offset, n);
    }
}

uint32_t VirtioGpuDevice::HandleQueueRequest(
    uint16_t /*queueIndex*/,
    const uint8_t* inData,
    uint32_t inSize,
    uint8_t* outData,
    uint32_t outCap) noexcept {
    if (!inData || inSize < 0x18 || !outData || outCap < 0x18) {
        return 0;
    }
    uint32_t written = 0;
    static std::atomic<uint32_t> s_vqCalls{0};
    const uint32_t n = s_vqCalls.fetch_add(1, std::memory_order_relaxed) + 1;
    const uint32_t cmdTypePeek = ReadU32(inData);
    const HRESULT hr = DispatchVirtioRequest(inData, inSize, outData, outCap, &written);
    if (n <= 20 || FAILED(hr)) {
        LogClientMessage(L"OpenWsaVirtioGpu::HandleQueueRequest #%u cmd=0x%X req=%u respCap=%u written=%u hr=0x%08lX",
            n, cmdTypePeek, inSize, outCap, written, static_cast<unsigned long>(hr));
    }
    if (FAILED(hr) && outCap >= 0x18) {
        WriteU32(outData, (hr == E_OUTOFMEMORY) ? kVirtioGpuRespErrOutOfMemory
                        : (hr == E_INVALIDARG)  ? kVirtioGpuRespErrInvalidParameter
                                                : kVirtioGpuRespErrUnspec);
        return outCap;
    }
    return written;
}

void* __cdecl VirtioGpuDevice::OnHostMemRegister(uint64_t size) noexcept {
    auto* self = g_activeGpuDevice.load(std::memory_order_acquire);
    return self ? self->HostMemRegisterImpl(size) : nullptr;
}

void __cdecl VirtioGpuDevice::OnHostMemUnregister(void* mappedPtr) noexcept {
    if (auto* self = g_activeGpuDevice.load(std::memory_order_acquire)) {
        self->HostMemUnregisterImpl(mappedPtr);
    }
}

void __cdecl VirtioGpuDevice::OnDoMapGralloc(uint64_t grallocId, uint64_t size, HANDLE* outHandle) noexcept {
    if (outHandle) {
        *outHandle = nullptr;
    }
    auto* self = g_activeGpuDevice.load(std::memory_order_acquire);
    if (self && outHandle) {
        *outHandle = self->DoMapGrallocImpl(grallocId, size);
    }
}

bool VirtioGpuDevice::EnsureHostMemBacking(HostMemEntry& entry, uint64_t size) noexcept {
    if (entry.sectionHandle) {
        return (size == 0 || entry.size == size);
    }
    if (size == 0) {
        return false;
    }
    GUID fileGuid{};
    if (FAILED(CoCreateGuid(&fileGuid))) {
        return false;
    }
    wchar_t nameBuf[64]{};
    _snwprintf_s(
        nameBuf,
        _TRUNCATE,
        L"%08X-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X",
        fileGuid.Data1, fileGuid.Data2, fileGuid.Data3,
        fileGuid.Data4[0], fileGuid.Data4[1], fileGuid.Data4[2], fileGuid.Data4[3],
        fileGuid.Data4[4], fileGuid.Data4[5], fileGuid.Data4[6], fileGuid.Data4[7]);

    const std::wstring path = EnsureHostMemTempDir() + L"\\" + nameBuf;
    HANDLE hFile = CreateFileW(
        path.c_str(),
        GENERIC_READ | GENERIC_WRITE | DELETE,
        0,
        nullptr,
        CREATE_ALWAYS,
        FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE,
        nullptr);
    if (hFile == INVALID_HANDLE_VALUE) {
        LogClientMessage(L"VirtioGpuDevice: CreateFileW(%ls) failed err=%lu", path.c_str(), GetLastError());
        return false;
    }
    entry.fileHandle = hFile;

    LARGE_INTEGER li{};
    li.QuadPart = static_cast<LONGLONG>(size);
    if (!SetFilePointerEx(hFile, li, nullptr, FILE_BEGIN) || !SetEndOfFile(hFile)) {
        LogClientMessage(L"VirtioGpuDevice: SetEndOfFile(size=%llu) failed err=%lu",
            static_cast<unsigned long long>(size), GetLastError());
        return false;
    }

    const DWORD sizeHigh = static_cast<DWORD>(size >> 32);
    const DWORD sizeLow = static_cast<DWORD>(size & 0xFFFFFFFFu);
    HANDLE hMap = CreateFileMappingW(hFile, nullptr, PAGE_READWRITE, sizeHigh, sizeLow, nullptr);
    if (!hMap) {
        LogClientMessage(L"VirtioGpuDevice: CreateFileMappingW(size=%llu) failed err=%lu",
            static_cast<unsigned long long>(size), GetLastError());
        return false;
    }
    entry.sectionHandle = hMap;

    void* view = MapViewOfFile(hMap, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, 0);
    if (!view) {
        LogClientMessage(L"VirtioGpuDevice: MapViewOfFile(size=%llu) failed err=%lu",
            static_cast<unsigned long long>(size), GetLastError());
        return false;
    }
    entry.mappedView = view;
    entry.size = size;
    return true;
}

void* VirtioGpuDevice::HostMemRegisterImpl(uint64_t size) noexcept {
    auto entry = std::make_unique<HostMemEntry>();

    if (size > 0 && !EnsureHostMemBacking(*entry, size)) {
        CleanupHostMemEntry(std::move(entry));
        return nullptr;
    }

    void* const key = entry->mappedView;
    std::lock_guard lock(stateMutex_);
    if (hostMemMap_.find(key) != hostMemMap_.end()) {
        CleanupHostMemEntry(std::move(entry));
        return nullptr;
    }
    hostMemMap_.emplace(key, std::move(entry));
    return key;
}

void VirtioGpuDevice::HostMemUnregisterImpl(void* mappedPtr) noexcept {
    std::unique_ptr<HostMemEntry> toDestroy;
    {
        std::lock_guard lock(stateMutex_);
        auto it = hostMemMap_.find(mappedPtr);
        if (it == hostMemMap_.end()) {
            return;
        }
        toDestroy = std::move(it->second);
        hostMemMap_.erase(it);
    }
    CleanupHostMemEntry(std::move(toDestroy));
}

HANDLE VirtioGpuDevice::DoMapGrallocImpl(uint64_t grallocId, uint64_t size) noexcept {
    const std::wstring vmIdStr = GetVmIdUpperNoBraces();
    if (vmIdStr.empty()) {
        return nullptr;
    }
    wchar_t mapName[260]{};
    _snwprintf_s(
        mapName,
        _TRUNCATE,
        L"WSL\\%ls\\latte\\gralloc_%llu",
        vmIdStr.c_str(),
        static_cast<unsigned long long>(grallocId));

    HANDLE hMap = nullptr;
    if (size == 0) {
        hMap = OpenFileMappingW(FILE_MAP_WRITE | FILE_MAP_READ, FALSE, mapName);
    } else {
        const DWORD hi = static_cast<DWORD>(size >> 32);
        const DWORD lo = static_cast<DWORD>(size & 0xFFFFFFFFu);
        hMap = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, hi, lo, mapName);
    }
    if (!hMap) {
        LogClientMessage(L"DoMapGrallocImpl(%llu, size=%llu) name=%ls failed err=%lu",
            static_cast<unsigned long long>(grallocId),
            static_cast<unsigned long long>(size),
            mapName,
            GetLastError());
    } else {
        static std::atomic<uint32_t> s_grallocOk{0};
        const uint32_t gn = s_grallocOk.fetch_add(1, std::memory_order_relaxed) + 1;
        if (gn <= 5) {
            LogClientMessage(L"DoMapGrallocImpl #%u id=%llu size=%llu OK h=%p",
                gn, static_cast<unsigned long long>(grallocId), static_cast<unsigned long long>(size), hMap);
        }
    }
    return hMap;
}

void VirtioGpuDevice::UnmapHostMemSections(HostMemEntry& entry) noexcept {
    auto* tr = transport_.load(std::memory_order_acquire);
    if (!tr) {
        entry.mappedSections.clear();
        return;
    }
    for (const auto& sec : entry.mappedSections) {
        (void)tr->UnmapBar4Section(sec.first);
    }
    entry.mappedSections.clear();
}

void VirtioGpuDevice::CleanupHostMemEntry(std::unique_ptr<HostMemEntry> entry) noexcept {
    if (!entry) return;
    if (entry->mappedView) {
        UnmapViewOfFile(entry->mappedView);
        entry->mappedView = nullptr;
    }
    UnmapHostMemSections(*entry);
    if (entry->fileHandle && entry->fileHandle != INVALID_HANDLE_VALUE) {
        CloseHandle(entry->fileHandle);
        entry->fileHandle = nullptr;
    }
    if (entry->sectionHandle) {
        CloseHandle(entry->sectionHandle);
        entry->sectionHandle = nullptr;
    }
}

void VirtioGpuDevice::CleanupAttachedResource(std::unique_ptr<AttachedResource> res) noexcept {
    if (!res) return;
    auto* tr = transport_.load(std::memory_order_acquire);
    if (tr) {
        for (const auto& seg : res->segments) {
            if (seg.apertureBase) {
                tr->UnmapGuestMemoryAperture(seg.apertureBase);
            }
        }
    }
    res->segments.clear();
}

bool VirtioGpuDevice::MapSgIntoHostMemEntry(
    HostMemEntry& entry,
    const std::pair<uint64_t, uint32_t>* entries,
    size_t count,
    uint64_t totalSize) noexcept {
    auto* tr = transport_.load(std::memory_order_acquire);
    if (!tr) {
        return false;
    }
    if (!entry.sectionHandle && totalSize > 0) {
        if (!EnsureHostMemBacking(entry, totalSize)) {
            return false;
        }
    }
    if (!entry.sectionHandle) {
        return false;
    }
    UnmapHostMemSections(entry);
    uint64_t offset = 0;
    for (size_t i = 0; i < count; ++i) {
        const uint64_t barOffBytes = entries[i].first;
        const uint32_t len = entries[i].second;
        if (len == 0) continue;
        if ((len & 0xFFFu) != 0 || (barOffBytes & 0xFFFull) != 0) return false;
        if (offset + len > totalSize) return false;
        const uint64_t barOffPages = barOffBytes >> 12;
        const uint64_t secOffPages = offset >> 12;
        const uint64_t pages = static_cast<uint64_t>(len) >> 12;
        (void)tr->UnmapBar4Section(barOffPages);
        const HRESULT hr = tr->MapBar4Section(barOffPages, pages, entry.sectionHandle, secOffPages, true);
        if (FAILED(hr)) {
            LogClientMessage(L"OpenWsaVirtioGpu: MapBar4Section(barOffPages=%llu secOffPages=%llu pages=%llu) failed hr=0x%08lX",
                static_cast<unsigned long long>(barOffPages),
                static_cast<unsigned long long>(secOffPages),
                static_cast<unsigned long long>(pages),
                static_cast<unsigned long>(hr));
            UnmapHostMemSections(entry);
            return false;
        }
        entry.mappedSections.emplace_back(barOffPages, pages);
        offset += len;
    }
    return true;
}

HRESULT VirtioGpuDevice::DispatchVirtioRequest(
    const uint8_t* req,
    size_t reqSize,
    uint8_t* resp,
    size_t respCap,
    uint32_t* outBytes) noexcept {
    if (!req || reqSize < 0x18 || !resp || respCap < 0x18 || !outBytes) {
        return E_INVALIDARG;
    }

    std::memset(resp, 0, 0x18);
    if ((ReadU32(req + 4) & 1u) != 0) {
        WriteU32(resp + 4, 1);
        WriteU64(resp + 8, ReadU64(req + 8));
        WriteU32(resp + 16, ReadU32(req + 16));
    }

    const uint32_t cmdType = ReadU32(req);
    const uint32_t ctxId = ReadU32(req + 16);

    switch (cmdType) {
    case kVirtioGpuCmdGetDisplayInfo: {
        if (respCap < 0x198) return E_INVALIDARG;
        std::memset(resp + 0x18, 0, 0x180);
        WriteU32(resp, kVirtioGpuRespOkDisplayInfo);
        WriteU32(resp + 0x18 + 0x08, 1024); // width
        WriteU32(resp + 0x18 + 0x0C, 768);  // height
        WriteU32(resp + 0x18 + 0x10, 1);    // enabled
        *outBytes = 0x198;
        return S_OK;
    }

    case kVirtioGpuCmdResourceUnref: {
        if (reqSize < 0x20) return E_INVALIDARG;
        const uint32_t resHandle = ReadU32(req + 0x18);
        gfx_.resource_unref(resHandle);
        std::unique_ptr<AttachedResource> old;
        {
            std::lock_guard lock(stateMutex_);
            auto it = attachedResources_.find(resHandle);
            if (it != attachedResources_.end()) {
                old = std::move(it->second);
                attachedResources_.erase(it);
            }
        }
        CleanupAttachedResource(std::move(old));
        WriteU32(resp, kVirtioGpuRespOkNodata);
        *outBytes = 0x18;
        return S_OK;
    }

    case kVirtioGpuCmdResourceAttachBacking:
        *outBytes = 0x18;
        return HandleResourceAttachBacking(req, reqSize, resp, respCap);

    case kVirtioGpuCmdResourceDetachBacking:
        *outBytes = 0x18;
        return HandleResourceDetachBacking(req, reqSize, resp, respCap);

    case kVirtioGpuCmdGetCapsetInfo: {
        if (reqSize < 0x20 || respCap < 0x28) return E_INVALIDARG;
        const uint32_t capIndex = ReadU32(req + 0x18);
        if (capIndex > 2) return E_INVALIDARG;
        uint32_t maxVer = 0;
        uint32_t maxSz = 0;
        gfx_.get_cap_set(capIndex, &maxVer, &maxSz);
        WriteU32(resp, kVirtioGpuRespOkCapsetInfo);
        WriteU32(resp + 0x18, 3);      // capset_id = VIRTIO_GPU_CAPSET_GFXSTREAM
        WriteU32(resp + 0x1C, maxVer);
        WriteU32(resp + 0x20, maxSz);
        WriteU32(resp + 0x24, 0);
        *outBytes = 0x28;
        return S_OK;
    }

    case kVirtioGpuCmdGetCapset: {
        if (reqSize < 0x20 || respCap < 0x20) return E_INVALIDARG;
        const uint32_t capsetId = ReadU32(req + 0x18);
        const uint32_t capVer = ReadU32(req + 0x1C);
        if (capsetId != 3) return E_INVALIDARG;
        uint8_t tmpCaps[0x80]{};
        gfx_.fill_caps(capsetId, capVer, tmpCaps);
        const size_t copyBytes = (std::min)(respCap - 0x18, size_t{0x54});
        std::memcpy(resp + 0x18, tmpCaps, copyBytes);
        WriteU32(resp, kVirtioGpuRespOkCapset);
        *outBytes = (respCap >= 0x18 + 0x54) ? static_cast<uint32_t>(0x18 + 0x54) : 0x20u;
        return S_OK;
    }

    case kVirtioGpuCmdResourceCreateBlob:
        *outBytes = 0x18;
        return HandleCreateBlob(req, reqSize, resp, respCap);

    case kVirtioGpuCmdCtxDestroy: {
        gfx_.context_destroy(ctxId);
        WriteU32(resp, kVirtioGpuRespOkNodata);
        *outBytes = 0x18;
        return S_OK;
    }

    case kVirtioGpuCmdCtxAttachResource: {
        if (reqSize < 0x20) return E_INVALIDARG;
        gfx_.ctx_attach_resource(ctxId, ReadU32(req + 0x18));
        WriteU32(resp, kVirtioGpuRespOkNodata);
        *outBytes = 0x18;
        return S_OK;
    }

    case kVirtioGpuCmdCtxDetachResource: {
        if (reqSize < 0x20) return E_INVALIDARG;
        gfx_.ctx_detach_resource(ctxId, ReadU32(req + 0x18));
        WriteU32(resp, kVirtioGpuRespOkNodata);
        *outBytes = 0x18;
        return S_OK;
    }

    case kVirtioGpuCmdResourceCreate3D: {
        if (reqSize < 0x48) return E_INVALIDARG;
        StreamRendererCreateArgs args{};
        std::memcpy(&args, req + 0x18, sizeof(args));
        const int rc = gfx_.resource_create(&args, nullptr, 0);
        WriteU32(resp, rc == 0 ? kVirtioGpuRespOkNodata : kVirtioGpuRespErrInvalidParameter);
        *outBytes = 0x18;
        return S_OK;
    }

    case kVirtioGpuCmdTransferToHost3D: {
        if (reqSize < 0x48) return E_INVALIDARG;
        const uint64_t offset = ReadU64(req + 0x30);
        const uint32_t resHandle = ReadU32(req + 0x38);
        const uint32_t level = ReadU32(req + 0x3C);
        const uint32_t stride = ReadU32(req + 0x40);
        const uint32_t layerStride = ReadU32(req + 0x44);
        const int rc = gfx_.transfer_write_iov(resHandle, ctxId, static_cast<int>(level), stride, layerStride, req + 0x18, offset, nullptr, 0);
        WriteU32(resp, rc == 0 ? kVirtioGpuRespOkNodata : kVirtioGpuRespErrInvalidParameter);
        *outBytes = 0x18;
        return S_OK;
    }

    case kVirtioGpuCmdTransferFromHost3D: {
        if (reqSize < 0x48) return E_INVALIDARG;
        const uint64_t offset = ReadU64(req + 0x30);
        const uint32_t resHandle = ReadU32(req + 0x38);
        const uint32_t level = ReadU32(req + 0x3C);
        const uint32_t stride = ReadU32(req + 0x40);
        const uint32_t layerStride = ReadU32(req + 0x44);
        const int rc = gfx_.transfer_read_iov(resHandle, ctxId, level, stride, layerStride, req + 0x18, offset, nullptr, 0);
        WriteU32(resp, rc == 0 ? kVirtioGpuRespOkNodata : kVirtioGpuRespErrInvalidParameter);
        *outBytes = 0x18;
        return S_OK;
    }

    case kVirtioGpuCmdSubmit3D: {
        if (reqSize < 0x20) return E_INVALIDARG;
        const uint32_t cmdSize = ReadU32(req + 0x18);
        if (reqSize - 0x20 < cmdSize) return E_INVALIDARG;
        StreamRendererCommand cmd{};
        cmd.ctxId = ctxId;
        cmd.cmdSize = cmdSize;
        cmd.cmd = req + 0x20;
        const int rc = gfx_.submit_cmd(&cmd);
        WriteU32(resp, rc == 0 ? kVirtioGpuRespOkNodata : kVirtioGpuRespErrInvalidContextId);
        *outBytes = 0x18;
        return S_OK;
    }

    case kVirtioGpuCmdResourceMapBlob: {
        if (respCap < 0x20) return E_INVALIDARG;
        *outBytes = 0x20;
        return HandleMapBlob(req, reqSize, resp, respCap);
    }

    case kVirtioGpuCmdResourceUnmapBlob:
        *outBytes = 0x18;
        return HandleUnmapBlob(req, reqSize, resp, respCap);

    case 0x0200: { // CTX_CREATE (note cmdType 0x200 in WsaClient Switch1/2 boundary!)
        if (reqSize < 0x60) return E_INVALIDARG;
        const uint32_t nlen = ReadU32(req + 0x18);
        const uint32_t ctxInit = ReadU32(req + 0x1C);
        const char* name = reinterpret_cast<const char*>(req + 0x20);
        const int rc = gfx_.context_create(ctxId, nlen, name, ctxInit);
        WriteU32(resp, rc == 0 ? kVirtioGpuRespOkNodata : kVirtioGpuRespErrUnspec);
        *outBytes = 0x18;
        return S_OK;
    }

    default:
        LogClientMessage(L"VirtioGpuDevice: unhandled cmdType=0x%X reqSize=%zu", cmdType, reqSize);
        return E_NOTIMPL;
    }
}

HRESULT VirtioGpuDevice::HandleResourceAttachBacking(
    const uint8_t* req,
    size_t reqSize,
    uint8_t* resp,
    size_t /*respCap*/) noexcept {
    if (reqSize < 0x20) return E_INVALIDARG;
    const uint32_t resHandle = ReadU32(req + 0x18);
    const uint32_t nrEntries = ReadU32(req + 0x1C);
    if (reqSize - 0x20 < static_cast<size_t>(nrEntries) * 16) return E_INVALIDARG;

    uint32_t w = 0, h = 0, fmt = 0;
    if (gfx_.platform_resource_info(resHandle, &w, &h, &fmt) == 0) {
        WriteU32(resp, kVirtioGpuRespOkNodata);
        return S_OK;
    }

    auto* tr = transport_.load(std::memory_order_acquire);
    if (!tr) {
        return E_FAIL;
    }

    auto res = std::make_unique<AttachedResource>();

    // Coalesce contiguous GPA scatter-gather runs before calling MapGuestMemoryAperture so
    // large GPU buffers consume far fewer Hyper-V HdvCreateGuestMemoryAperture quota slots!
    struct CoalescedRun {
        uint64_t gpa = 0;
        uint32_t len = 0;
    };
    std::vector<CoalescedRun> runs;
    runs.reserve(nrEntries);
    const uint8_t* entryPtr = req + 0x20;
    for (uint32_t i = 0; i < nrEntries; ++i, entryPtr += 16) {
        const uint64_t gpa = ReadU64(entryPtr);
        const uint32_t len = ReadU32(entryPtr + 8);
        if (len == 0) {
            continue;
        }
        constexpr uint64_t kMaxRunBytes = 4ULL * 1024ULL * 1024ULL;
        if (!runs.empty() &&
            runs.back().gpa + runs.back().len == gpa &&
            static_cast<uint64_t>(runs.back().len) + len <= kMaxRunBytes) {
            runs.back().len += len;
        } else {
            runs.push_back({gpa, len});
        }
    }

    std::vector<IoVec> iovs;
    iovs.reserve(runs.size());
    for (const auto& run : runs) {
        void* hva = nullptr;
        void* apertureBase = nullptr;
        const HRESULT hr = tr->MapGuestMemoryAperture(run.gpa, run.len, false, &hva, &apertureBase);
        if (FAILED(hr)) {
            CleanupAttachedResource(std::move(res));
            return hr;
        }
        res->segments.push_back({hva, apertureBase, run.len});
        iovs.push_back({hva, run.len});
    }

    const int rc = gfx_.resource_attach_iov(resHandle, iovs.data(), static_cast<int>(iovs.size()));
    if (rc != 0) {
        CleanupAttachedResource(std::move(res));
        WriteU32(resp, kVirtioGpuRespErrInvalidParameter);
        return S_OK;
    }

    std::unique_ptr<AttachedResource> previous;
    {
        std::lock_guard lock(stateMutex_);
        auto it = attachedResources_.find(resHandle);
        if (it != attachedResources_.end()) {
            previous = std::move(it->second);
            it->second = std::move(res);
        } else {
            attachedResources_.emplace(resHandle, std::move(res));
        }
    }
    CleanupAttachedResource(std::move(previous));
    WriteU32(resp, kVirtioGpuRespOkNodata);
    return S_OK;
}

HRESULT VirtioGpuDevice::HandleResourceDetachBacking(
    const uint8_t* req,
    size_t reqSize,
    uint8_t* resp,
    size_t /*respCap*/) noexcept {
    if (reqSize < 0x20) return E_INVALIDARG;
    const uint32_t resHandle = ReadU32(req + 0x18);

    std::unique_ptr<AttachedResource> old;
    {
        std::lock_guard lock(stateMutex_);
        auto it = attachedResources_.find(resHandle);
        if (it != attachedResources_.end()) {
            old = std::move(it->second);
            attachedResources_.erase(it);
        }
    }
    if (old) {
        gfx_.resource_detach_iov(resHandle, nullptr, nullptr);
        CleanupAttachedResource(std::move(old));
    }
    WriteU32(resp, kVirtioGpuRespOkNodata);
    return S_OK;
}

HRESULT VirtioGpuDevice::HandleCreateBlob(
    const uint8_t* req,
    size_t reqSize,
    uint8_t* resp,
    size_t /*respCap*/) noexcept {
    if (reqSize < 0x38) return E_INVALIDARG;
    const uint32_t ctxId = ReadU32(req + 0x10);
    const uint32_t resHandle = ReadU32(req + 0x18);
    const uint32_t blobMem = ReadU32(req + 0x1C);
    if (blobMem != 2) {
        return E_INVALIDARG;
    }
    const uint32_t blobFlags = ReadU32(req + 0x20);
    const uint32_t nrEntries = ReadU32(req + 0x24);
    const uint64_t size = ReadU64(req + 0x28);
    const uint64_t blobId = ReadU64(req + 0x30);

    if (reqSize - 0x38 < static_cast<size_t>(nrEntries) * 16) return E_INVALIDARG;

    StreamRendererCreateBlobArgs args{};
    args.blobMem = blobMem;
    args.blobFlags = blobFlags;
    args.size = size;
    args.blobId = blobId;

    if (gfx_.create_blob(ctxId, resHandle, &args, nullptr, 0, nullptr) != 0) {
        return E_INVALIDARG;
    }

    if (nrEntries > 0) {
        void* hva = nullptr;
        uint64_t mapSize = 0;
        if (gfx_.resource_map(resHandle, &hva, &mapSize) != 0) {
            return E_INVALIDARG;
        }
        std::vector<std::pair<uint64_t, uint32_t>> sg;
        sg.reserve(nrEntries);
        uint64_t totalLen = 0;
        const uint8_t* p = req + 0x38;
        for (uint32_t i = 0; i < nrEntries; ++i, p += 16) {
            const uint64_t gpa = ReadU64(p);
            const uint32_t len = ReadU32(p + 8);
            sg.emplace_back(gpa, len);
            totalLen += len;
        }
        std::lock_guard lock(stateMutex_);
        auto it = hostMemMap_.find(hva);
        if (it == hostMemMap_.end() || !it->second) {
            return E_INVALIDARG;
        }
        if (!MapSgIntoHostMemEntry(*it->second, sg.data(), sg.size(), totalLen)) {
            return E_FAIL;
        }
    }

    WriteU32(resp, kVirtioGpuRespOkNodata);
    return S_OK;
}

HRESULT VirtioGpuDevice::HandleMapBlob(
    const uint8_t* req,
    size_t reqSize,
    uint8_t* resp,
    size_t /*respCap*/) noexcept {
    if (reqSize < 0x28) return E_INVALIDARG;
    const uint32_t resHandle = ReadU32(req + 0x18);
    const uint64_t gpaOffset = ReadU64(req + 0x20);

    void* hva = nullptr;
    uint64_t unused = 0;
    if (gfx_.resource_map(resHandle, &hva, &unused) != 0) {
        return E_INVALIDARG;
    }

    {
        std::lock_guard lock(stateMutex_);
        auto it = hostMemMap_.find(hva);
        if (it != hostMemMap_.end() && it->second && it->second->size > 0 && it->second->size <= 0xFFFFFFFFULL) {
            const std::pair<uint64_t, uint32_t> sg{gpaOffset, static_cast<uint32_t>(it->second->size)};
            if (!MapSgIntoHostMemEntry(*it->second, &sg, 1, it->second->size)) {
                LogClientMessage(L"VirtioGpuDevice: HandleMapBlob(res=%u gpa=0x%llX size=%llu) mapping failed",
                    resHandle,
                    static_cast<unsigned long long>(gpaOffset),
                    static_cast<unsigned long long>(it->second->size));
                return E_FAIL;
            }
            static std::atomic<uint32_t> s_mapHitLogs{0};
            const uint32_t hn = s_mapHitLogs.fetch_add(1, std::memory_order_relaxed) + 1;
            if (hn <= 8) {
                LogClientMessage(L"VirtioGpuDevice: HandleMapBlob HIT #%u (res=%u gpa=0x%llX size=%llu hva=%p)",
                    hn, resHandle, static_cast<unsigned long long>(gpaOffset),
                    static_cast<unsigned long long>(it->second->size), hva);
            }
        } else {
            static std::atomic<uint32_t> s_mapMissLogs{0};
            const uint32_t mn = s_mapMissLogs.fetch_add(1, std::memory_order_relaxed) + 1;
            if (mn <= 16) {
                LogClientMessage(L"VirtioGpuDevice: HandleMapBlob MISS #%u (res=%u gpa=0x%llX hva=%p) NOT in hostMemMap_!",
                    mn, resHandle, static_cast<unsigned long long>(gpaOffset), hva);
            }
        }
    }

    WriteU32(resp, kVirtioGpuRespOkMapInfo);
    WriteU32(resp + 0x18, 1); // map_info = VIRTIO_GPU_MAP_CACHE_CACHED
    return S_OK;
}

HRESULT VirtioGpuDevice::HandleUnmapBlob(
    const uint8_t* req,
    size_t reqSize,
    uint8_t* resp,
    size_t /*respCap*/) noexcept {
    if (reqSize < 0x20) return E_INVALIDARG;
    const uint32_t resHandle = ReadU32(req + 0x18);

    void* hva = nullptr;
    uint64_t unused = 0;
    if (gfx_.resource_map(resHandle, &hva, &unused) != 0) {
        return E_INVALIDARG;
    }
    if (gfx_.resource_unmap(resHandle) != 0) {
        return E_INVALIDARG;
    }

    {
        std::lock_guard lock(stateMutex_);
        auto it = hostMemMap_.find(hva);
        if (it != hostMemMap_.end() && it->second) {
            UnmapHostMemSections(*it->second);
        }
    }

    WriteU32(resp, kVirtioGpuRespOkNodata);
    return S_OK;
}

} // namespace openwsa::client
