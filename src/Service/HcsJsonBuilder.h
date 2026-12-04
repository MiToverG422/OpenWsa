#pragma once

#include <Windows.h>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace openwsa::service {

struct HcsHvSocketServiceEntry {
    std::wstring serviceId; // lowercase GUID without braces
    std::wstring bindSddl;
    std::wstring connectSddl;
};

struct HcsCreateVmSpec {
    std::wstring owner = L"OpenWSA";
    std::wstring kernelFilePath;
    std::wstring initRdPath;
    std::wstring kernelCmdLine;
    uint32_t memorySizeMb = 4096;
    uint32_t processorCount = 4;
    uint64_t highMmioBaseMb = 38910;
    uint64_t highMmioGapMb = 26626;
    std::wstring hostingProcessNameSuffix = L"WSA";
    std::wstring hvc0PipePath;
    std::wstring a17ControlPipe, a17InputPipe;
    std::wstring hvSocketDefaultBindSddl;
    std::wstring hvSocketDefaultConnectSddl;
    std::vector<HcsHvSocketServiceEntry> hvSocketServices;
    bool enablePlan9 = true;
    bool enableBattery = true;
    bool enablePerfmon = false;
    bool minimalCompatibilityMode = false;
    bool stopOnReset = true;
    bool shouldTerminateOnLastHandleClosed = true;
};

class HcsJsonBuilder final {
public:
    static std::wstring EscapeJsonString(std::wstring_view text);
    static std::wstring GuidToLowerString(const GUID& guid, bool withBraces = false);
    static std::wstring BuildUserSidSddl(HANDLE userToken);

    // Resolves sensible defaults for RAM (50% host RAM clamped to [2048, 32768] MiB)
    // and logical CPU count when caller passes 0.
    static uint32_t ResolveMemorySizeMb(uint64_t requestedBytes) noexcept;
    static uint32_t ResolveProcessorCount(uint32_t requestedCount) noexcept;

    // HCS Schema v2.3 ComputeSystem creation document
    static std::wstring BuildCreateSystemJson(const HcsCreateVmSpec& spec);

    // HcsModifyComputeSystem documents
    static std::wstring BuildModifyNetworkAdapterJson(
        const GUID& endpointId,
        const std::wstring& macAddress);

    static std::wstring BuildModifyScsiDiskJson(
        uint32_t lun,
        const std::wstring& vhdxPath,
        bool readOnly);

    static std::wstring BuildModifyFlexibleIovJson(
        const GUID& deviceInstanceId,
        const GUID& emulatorClsid,
        const wchar_t* hostingModel = L"ExternalRestricted");

    static std::wstring BuildModifyPlan9ShareJson(
        const std::wstring& shareName,
        const std::wstring& hostPath,
        uint32_t port,
        bool readOnly);
};

} // namespace openwsa::service
