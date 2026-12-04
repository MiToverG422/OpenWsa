#include "../../src/Client/VirtioGpuDevice.h"
#include "../../src/Common/ClientLog.h"
#include "../../src/Service/VirtioFsEngine.h"
#include "../../src/Service/WslCoreAbi.h"

#include "DesktopFrames.h"

#include <objbase.h>
#include <algorithm>
#include <cwctype>
#include <new>

namespace {

openwsa::service::HdvDeviceHostApi hdv;
openwsa::client::VirtioGpuDevice gpu;
openwsa::service::VirtioPciTransport transport(&hdv, &gpu);
std::unique_ptr<openwsa::service::VirtioFsEngine> sharedMem;
std::unique_ptr<openwsa::service::VirtioPciTransport> sharedMemTransport;
HDV_HOST host = nullptr;
ID3D11Device1* displayDevice = nullptr;
openwsa::lab::DesktopFrames desktopFrames;

HRESULT StartDisplayDevice() {
    IDXGIDevice* producer = nullptr;
    HRESULT hr = gpu.D3DDevice()->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&producer));
    if (FAILED(hr)) {
        return hr;
    }
    IDXGIAdapter* adapter = nullptr;
    hr = producer->GetAdapter(&adapter);
    producer->Release();
    if (FAILED(hr)) {
        return hr;
    }
    ID3D11Device* device = nullptr;
    hr = D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                           nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, nullptr);
    adapter->Release();
    if (FAILED(hr)) {
        return hr;
    }
    hr = device->QueryInterface(__uuidof(ID3D11Device1), reinterpret_cast<void**>(&displayDevice));
    device->Release();
    return hr;
}

} // namespace

extern "C" __declspec(dllexport) HRESULT WINAPI LabGpuStart() {
    openwsa::client::SetClientLogFileName(L"gfxstream.log");
    const HRESULT hr = hdv.Initialize(nullptr);
    if (FAILED(hr)) {
        return hr;
    }
    if (!gpu.Start()) {
        return E_FAIL;
    }
    return StartDisplayDevice();
}

extern "C" __declspec(dllexport) HRESULT WINAPI LabGpuAttach(
    HCS_SYSTEM system, const GUID* vmId, const wchar_t* sharedMemPath, GUID* gpuId, GUID* fsId) try {
    auto initialize = reinterpret_cast<decltype(&HdvInitializeDeviceHost)>(
        GetProcAddress(GetModuleHandleW(L"vmdevicehost.dll"), "HdvInitializeDeviceHost"));
    if (!initialize) {
        return HRESULT_FROM_WIN32(GetLastError());
    }
    HRESULT hr = initialize(system, &host);
    openwsa::client::LogClientMessage(L"HdvInitializeDeviceHost returned 0x%08lx", static_cast<unsigned long>(hr));
    if (FAILED(hr)) {
        return hr;
    }
    hr = CoCreateGuid(gpuId);
    if (FAILED(hr)) {
        return hr;
    }
    gpu.SetVmId(*vmId);
    gpu.SetTransport(&transport);
    hr = transport.Attach(host, openwsa::service::kGuidWsaShareControl, *gpuId);
    openwsa::client::LogClientMessage(L"HDV registered Virtio GPU with result 0x%08lx", static_cast<unsigned long>(hr));
    if (FAILED(hr)) {
        return hr;
    }
    hr = CoCreateGuid(fsId);
    if (FAILED(hr)) {
        return hr;
    }
    wchar_t vmIdString[39]{};
    if (StringFromGUID2(*vmId, vmIdString, 39) == 0) {
        return E_FAIL;
    }
    openwsa::service::VirtioFsShareConfig config{};
    config.tag = "shared_mem";
    config.hostRootPath = sharedMemPath;
    config.vmIdUpperNoBraces.assign(vmIdString + 1, 36);
    std::transform(config.vmIdUpperNoBraces.begin(), config.vmIdUpperNoBraces.end(),
                   config.vmIdUpperNoBraces.begin(), [](wchar_t ch) { return std::towupper(ch); });
    config.sharedMemNamespace = L"latte";
    config.dirMode = 0777u;
    config.fileMode = 0666u;
    config.daxWindowBytes = 2ull << 30;
    sharedMem = std::make_unique<openwsa::service::VirtioFsEngine>(std::move(config));
    sharedMemTransport = std::make_unique<openwsa::service::VirtioPciTransport>(&hdv, sharedMem.get());
    sharedMem->SetTransport(sharedMemTransport.get());
    hr = sharedMemTransport->Attach(host, openwsa::service::kGuidWsaPlan9Share, *fsId);
    openwsa::client::LogClientMessage(L"HDV registered shared_mem with result 0x%08lx", static_cast<unsigned long>(hr));
    return hr;
} catch (const std::bad_alloc&) {
    return E_OUTOFMEMORY;
}

extern "C" __declspec(dllexport) int WINAPI LabGpuOpenGsk() {
    return gpu.CreateGskChannel();
}

extern "C" __declspec(dllexport) void WINAPI LabGpuProcessGsk(
    int channel, uint8_t* data, uint32_t length) {
    gpu.ProcessGskChannelOp(channel, data, length);
}

extern "C" __declspec(dllexport) void WINAPI LabGpuCloseGsk(int channel) {
    gpu.CloseGskChannel(channel);
}

extern "C" __declspec(dllexport) void WINAPI LabGpuReleaseTexture(uint64_t sharedTexture) {
    ID3D11Texture2D* texture = nullptr;
    HANDLE handle = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(sharedTexture));
    HRESULT hr = displayDevice->OpenSharedResource(handle, __uuidof(ID3D11Texture2D),
                                                    reinterpret_cast<void**>(&texture));
    if (FAILED(hr)) {
        hr = displayDevice->OpenSharedResource1(handle, __uuidof(ID3D11Texture2D),
                                                reinterpret_cast<void**>(&texture));
    }
    if (FAILED(hr)) {
        static std::atomic_bool logged{false};
        if (!logged.exchange(true)) {
            openwsa::client::LogClientMessage(L"Opening shared display texture failed with 0x%08lx",
                                             static_cast<unsigned long>(hr));
        }
        return;
    }
    IDXGIKeyedMutex* mutex = nullptr;
    if (SUCCEEDED(texture->QueryInterface(__uuidof(IDXGIKeyedMutex), reinterpret_cast<void**>(&mutex)))) {
        // gfxstream exports with key 1 and acquires key 0 before reusing the texture.
        if (mutex->AcquireSync(1, 4) == S_OK) {
            mutex->ReleaseSync(0);
            static std::atomic_bool logged{false};
            if (!logged.exchange(true)) {
                openwsa::client::LogClientMessage(L"Released the first gfxstream display texture");
            }
        }
        mutex->Release();
    }
    texture->Release();
}

extern "C" __declspec(dllexport) BOOL WINAPI LabGpuCaptureFrame(
    const openwsa::lab::Layer* layers, unsigned count, unsigned* output) {
    return desktopFrames.compose(displayDevice, layers, count, output);
}

extern "C" __declspec(dllexport) void WINAPI LabGpuStop() {
    desktopFrames = {};
    if (displayDevice) {
        displayDevice->Release();
        displayDevice = nullptr;
    }
    if (sharedMemTransport) {
        sharedMemTransport->Detach();
        sharedMem->SetTransport(nullptr);
    }
    transport.Detach();
    gpu.SetTransport(nullptr);
    gpu.Stop();
    if (host) {
        hdv.TeardownDeviceHost(host);
        host = nullptr;
    }
    sharedMemTransport.reset();
    sharedMem.reset();
}
