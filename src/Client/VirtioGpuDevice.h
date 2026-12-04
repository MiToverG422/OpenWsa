#pragma once

#include "../Service/VirtioPciTransport.h"

#include <Windows.h>
#include <d3d11_4.h>
#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace openwsa::client {

// 100% open-source Virtio-GPU 1.0 + Gfxstream PCIe device (Phase 2).
// Runs directly on top of openwsa::service::VirtioPciTransport + Windows vmdevicehost.dll
// with ZERO dependency on closed-source wsldevicehost.dll or DCOM CLSID activation.
class VirtioGpuDevice final : public openwsa::service::IVirtioDeviceBackend {
public:
    VirtioGpuDevice() = default;
    ~VirtioGpuDevice() override;

    VirtioGpuDevice(const VirtioGpuDevice&) = delete;
    VirtioGpuDevice& operator=(const VirtioGpuDevice&) = delete;

    // Initializes D3D11 + gfxstream_backend.dll (zero wsldevicehost.dll).
    bool Start(bool legacyUnused = false) noexcept;
    void Stop() noexcept;

    void SetVmId(const GUID& vmId) noexcept;
    void SetBar4SizeBytes(uint64_t bytes) noexcept {
        if (bytes >= (64ull << 20)) {
            bar4SizeBytes_ = bytes;
        }
    }
    void SetTransport(openwsa::service::VirtioPciTransport* transport) noexcept;

    bool IsRunning() const noexcept { return initialized_.load(std::memory_order_acquire); }
    bool IsComRegistered() const noexcept { return false; }
    ID3D11Device5* D3DDevice() const noexcept { return d3dDevice5_; }
    ID3D11DeviceContext4* D3DContext() const noexcept { return d3dContext4_; }

    // GSK stream socket bridge (ports 22469 / 22470)
    int CreateGskChannel() noexcept;
    void ProcessGskChannelOp(int channelId, uint8_t* buffer, uint32_t length) noexcept;
    void CloseGskChannel(int channelId) noexcept;

    // IVirtioDeviceBackend (Virtio-GPU 1.0 modern PCIe device: 0x1AF4 / 0x1050)
    uint16_t VirtioDeviceId() const noexcept override { return 16u; } // 0x10 -> PCI 0x1050
    uint8_t PciBaseClass() const noexcept override { return 0x03u; }   // Display Controller
    uint8_t PciSubClass() const noexcept override { return 0x80u; }    // Display Controller (Other)
    uint64_t DeviceFeatures() const noexcept override {
        // VIRTIO_F_VERSION_1 (bit 32) | VIRTIO_GPU_F_VIRGL (bit 0) | VIRTIO_GPU_F_RESOURCE_BLOB (bit 3)
        return (1ull << 32) | (1ull << 0) | (1ull << 3);
    }
    uint16_t QueueCount() const noexcept override { return 2u; } // controlq + cursorq
    uint16_t QueueMaxSize(uint16_t queueIndex) const noexcept override {
        return (queueIndex == 0u) ? 256u : 64u;
    }
    uint8_t SharedMemoryBar4Id() const noexcept override { return 1u; } // VIRTIO_GPU_SHM_ID_HOST_VISIBLE
    uint64_t SharedMemoryBar4SizeBytes() const noexcept override { return bar4SizeBytes_; }
    bool PreferHighPriorityWorker() const noexcept override { return true; }
    void ReadDeviceConfig(uint32_t offset, uint32_t length, uint8_t* outBuf) const noexcept override;
    uint32_t HandleQueueRequest(
        uint16_t queueIndex,
        const uint8_t* inData,
        uint32_t inSize,
        uint8_t* outData,
        uint32_t outCap) noexcept override;
    void OnReset() noexcept override;

private:
    struct MappedGuestSegment {
        void* hva = nullptr;
        void* apertureBase = nullptr;
        size_t size = 0;
    };

    struct AttachedResource {
        std::vector<MappedGuestSegment> segments;
    };

    struct HostMemEntry {
        std::vector<std::pair<uint64_t, uint64_t>> mappedSections; // (offsetInPages, pages)
        HANDLE sectionHandle = nullptr;
        uint64_t size = 0;
        void* mappedView = nullptr;
        HANDLE fileHandle = nullptr;
    };

    static void OnFenceCallback(void* cookie, uint32_t ringIdx, uint64_t fenceId) noexcept;

    static void* __cdecl OnHostMemRegister(uint64_t size) noexcept;
    static void __cdecl OnHostMemUnregister(void* mappedPtr) noexcept;
    static void __cdecl OnDoMapGralloc(uint64_t grallocId, uint64_t size, HANDLE* outHandle) noexcept;

    void* HostMemRegisterImpl(uint64_t size) noexcept;
    void HostMemUnregisterImpl(void* mappedPtr) noexcept;
    HANDLE DoMapGrallocImpl(uint64_t grallocId, uint64_t size) noexcept;

    HRESULT DispatchVirtioRequest(
        const uint8_t* req,
        size_t reqSize,
        uint8_t* resp,
        size_t respCap,
        uint32_t* outBytes) noexcept;

    HRESULT HandleResourceAttachBacking(const uint8_t* req, size_t reqSize, uint8_t* resp, size_t respCap) noexcept;
    HRESULT HandleResourceDetachBacking(const uint8_t* req, size_t reqSize, uint8_t* resp, size_t respCap) noexcept;
    HRESULT HandleCreateBlob(const uint8_t* req, size_t reqSize, uint8_t* resp, size_t respCap) noexcept;
    HRESULT HandleMapBlob(const uint8_t* req, size_t reqSize, uint8_t* resp, size_t respCap) noexcept;
    HRESULT HandleUnmapBlob(const uint8_t* req, size_t reqSize, uint8_t* resp, size_t respCap) noexcept;

    bool EnsureHostMemBacking(HostMemEntry& entry, uint64_t size) noexcept;
    bool MapSgIntoHostMemEntry(HostMemEntry& entry, const std::pair<uint64_t, uint32_t>* entries, size_t count, uint64_t totalSize) noexcept;
    void UnmapHostMemSections(HostMemEntry& entry) noexcept;
    void CleanupHostMemEntry(std::unique_ptr<HostMemEntry> entry) noexcept;
    void CleanupAttachedResource(std::unique_ptr<AttachedResource> res) noexcept;

    bool InitD3D11() noexcept;
    bool LoadGraphicsModules() noexcept;
    std::wstring GetVmIdUpperNoBraces() const;

    // Raw function pointers into open-source gfxstream_backend.dll (zero wsldevicehost.dll)
    struct GfxApi {
        void(__cdecl* set_latte_operations)(const void* ops) = nullptr;
        void(__cdecl* set_d3d_device)(ID3D11Device* device) = nullptr;
        int(__cdecl* init)(const void* params, size_t count) = nullptr;
        void(__cdecl* teardown)() = nullptr;
        int(__cdecl* resource_create)(const void* args, const void* iov, uint32_t numIovs) = nullptr;
        void(__cdecl* resource_unref)(uint32_t handle) = nullptr;
        int(__cdecl* resource_attach_iov)(uint32_t handle, const void* iov, int numIovs) = nullptr;
        void(__cdecl* resource_detach_iov)(uint32_t handle, void** iov, int* numIovs) = nullptr;
        int(__cdecl* create_blob)(uint32_t ctxId, uint32_t resHandle, const void* createBlob, const void* iovecs, uint32_t numIovecs, const void* handle) = nullptr;
        int(__cdecl* resource_map)(uint32_t resHandle, void** hvaOut, uint64_t* sizeOut) = nullptr;
        int(__cdecl* resource_unmap)(uint32_t resHandle) = nullptr;
        int(__cdecl* platform_resource_info)(uint32_t resHandle, uint32_t* outWidth, uint32_t* outHeight, uint32_t* outFormat) = nullptr;
        void(__cdecl* get_cap_set)(uint32_t capsetId, uint32_t* maxVersion, uint32_t* maxSize) = nullptr;
        void(__cdecl* fill_caps)(uint32_t capsetId, uint32_t version, void* caps) = nullptr;
        int(__cdecl* context_create)(uint32_t ctxId, uint32_t nlen, const char* name, uint32_t ctxInit) = nullptr;
        void(__cdecl* context_destroy)(uint32_t ctxId) = nullptr;
        void(__cdecl* ctx_attach_resource)(uint32_t ctxId, uint32_t resHandle) = nullptr;
        void(__cdecl* ctx_detach_resource)(uint32_t ctxId, uint32_t resHandle) = nullptr;
        int(__cdecl* submit_cmd)(const void* cmd) = nullptr;
        int(__cdecl* transfer_write_iov)(uint32_t handle, uint32_t ctxId, int level, uint32_t stride, uint32_t layerStride, const void* box, uint64_t offset, const void* iovec, unsigned int iovecCnt) = nullptr;
        int(__cdecl* transfer_read_iov)(uint32_t handle, uint32_t ctxId, int level, uint32_t stride, uint32_t layerStride, const void* box, uint64_t offset, const void* iovec, unsigned int iovecCnt) = nullptr;
        int(__cdecl* create_channel)() = nullptr;
        void(__cdecl* channel_op)(int channel, void* data, uint32_t len) = nullptr;
        void(__cdecl* close_channel)(int channel) = nullptr;
    };

    std::atomic<bool> initialized_{false};
    bool gfxInitialized_ = false;
    HMODULE gfxModule_ = nullptr;
    GfxApi gfx_{};

    ID3D11Device* d3dDevice_ = nullptr;
    ID3D11Device5* d3dDevice5_ = nullptr;
    ID3D11DeviceContext* d3dContext_ = nullptr;
    ID3D11DeviceContext4* d3dContext4_ = nullptr;

    std::atomic<openwsa::service::VirtioPciTransport*> transport_{nullptr};
    uint64_t bar4SizeBytes_ = 4ull * 1024ull * 1024ull * 1024ull; // 4 GiB HOST_MEM BAR4

    mutable std::mutex vmIdMutex_;
    GUID vmId_{};
    bool hasVmId_ = false;

    std::mutex stateMutex_;
    std::map<uint32_t, std::unique_ptr<AttachedResource>> attachedResources_;
    std::map<void*, std::unique_ptr<HostMemEntry>> hostMemMap_;
};

} // namespace openwsa::client
