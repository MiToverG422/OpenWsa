#include "HcsJsonBuilder.h"

#include <sddl.h>
#include <algorithm>
#include <cstdio>
#include <vector>

namespace openwsa::service {

std::wstring HcsJsonBuilder::EscapeJsonString(std::wstring_view text) {
    std::wstring out;
    out.reserve(text.size() + 16);
    for (const wchar_t ch : text) {
        switch (ch) {
        case L'"':  out += L"\\\""; break;
        case L'\\': out += L"\\\\"; break;
        case L'\b': out += L"\\b"; break;
        case L'\f': out += L"\\f"; break;
        case L'\n': out += L"\\n"; break;
        case L'\r': out += L"\\r"; break;
        case L'\t': out += L"\\t"; break;
        default:
            if (static_cast<uint16_t>(ch) < 0x20u) {
                wchar_t hex[8]{};
                swprintf_s(hex, L"\\u%04x", static_cast<unsigned>(ch));
                out += hex;
            } else {
                out.push_back(ch);
            }
            break;
        }
    }
    return out;
}

std::wstring HcsJsonBuilder::GuidToLowerString(const GUID& guid, bool withBraces) {
    wchar_t buf[64]{};
    swprintf_s(
        buf,
        withBraces
            ? L"{%08lx-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x}"
            : L"%08lx-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x",
        static_cast<unsigned long>(guid.Data1),
        static_cast<unsigned>(guid.Data2),
        static_cast<unsigned>(guid.Data3),
        static_cast<unsigned>(guid.Data4[0]),
        static_cast<unsigned>(guid.Data4[1]),
        static_cast<unsigned>(guid.Data4[2]),
        static_cast<unsigned>(guid.Data4[3]),
        static_cast<unsigned>(guid.Data4[4]),
        static_cast<unsigned>(guid.Data4[5]),
        static_cast<unsigned>(guid.Data4[6]),
        static_cast<unsigned>(guid.Data4[7]));
    return buf;
}

std::wstring HcsJsonBuilder::BuildUserSidSddl(HANDLE userToken) {
    if (!userToken) {
        return L"D:P(A;;FA;;;SY)(A;;FA;;;BA)(A;;FA;;;AU)";
    }

    DWORD needed = 0;
    GetTokenInformation(userToken, TokenUser, nullptr, 0, &needed);
    if (needed == 0) {
        return L"D:P(A;;FA;;;SY)(A;;FA;;;BA)(A;;FA;;;AU)";
    }

    std::vector<uint8_t> buf(needed);
    if (!GetTokenInformation(userToken, TokenUser, buf.data(), needed, &needed)) {
        return L"D:P(A;;FA;;;SY)(A;;FA;;;BA)(A;;FA;;;AU)";
    }

    const auto* tu = reinterpret_cast<const TOKEN_USER*>(buf.data());
    LPWSTR sidStr = nullptr;
    if (!ConvertSidToStringSidW(tu->User.Sid, &sidStr) || !sidStr) {
        return L"D:P(A;;FA;;;SY)(A;;FA;;;BA)(A;;FA;;;AU)";
    }

    std::wstring sddl = L"D:P(A;;FA;;;SY)(A;;FA;;;";
    sddl += sidStr;
    sddl += L")";
    LocalFree(sidStr);
    return sddl;
}

uint32_t HcsJsonBuilder::ResolveMemorySizeMb(uint64_t requestedBytes) noexcept {
    // Hyper-V HCS requires Memory.SizeInMB to be 2 MiB aligned (odd values fail Construct with 0x80041008).
    if (requestedBytes > 0) {
        const uint64_t mb = requestedBytes / (1024ULL * 1024ULL);
        const uint32_t clamped = static_cast<uint32_t>(std::clamp<uint64_t>(mb, 1024ULL, 131072ULL));
        return clamped & ~1u;
    }

    MEMORYSTATUSEX mem{};
    mem.dwLength = sizeof(mem);
    if (GlobalMemoryStatusEx(&mem) && mem.ullTotalPhys > 0) {
        const uint64_t halfMb = (mem.ullTotalPhys / 2ULL) / (1024ULL * 1024ULL);
        const uint32_t clamped = static_cast<uint32_t>(std::clamp<uint64_t>(halfMb, 2048ULL, 32768ULL));
        return clamped & ~1u;
    }
    return 4096u;
}

uint32_t HcsJsonBuilder::ResolveProcessorCount(uint32_t requestedCount) noexcept {
    if (requestedCount > 0) {
        return std::clamp<uint32_t>(requestedCount, 1u, 64u);
    }
    SYSTEM_INFO si{};
    GetNativeSystemInfo(&si);
    const uint32_t cpus = si.dwNumberOfProcessors > 0 ? si.dwNumberOfProcessors : 4u;
    return std::clamp<uint32_t>(cpus, 1u, 64u);
}

std::wstring HcsJsonBuilder::BuildCreateSystemJson(const HcsCreateVmSpec& spec) {
    std::wstring j;
    j.reserve(2048);

    j += L"{\"Owner\":\"";
    j += EscapeJsonString(spec.owner);
    j += L"\",\"SchemaVersion\":{\"Major\":2,\"Minor\":3},\"VirtualMachine\":{";
    j += L"\"StopOnReset\":";
    j += spec.stopOnReset ? L"true" : L"false";

    // Chipset -> LinuxKernelDirect
    j += L",\"Chipset\":{\"UseUtc\":true,\"LinuxKernelDirect\":{";
    j += L"\"KernelFilePath\":\"";
    j += EscapeJsonString(spec.kernelFilePath);
    j += L"\"";
    if (!spec.initRdPath.empty()) {
        j += L",\"InitRdPath\":\"";
        j += EscapeJsonString(spec.initRdPath);
        j += L"\"";
    }
    j += L",\"KernelCmdLine\":\"";
    j += EscapeJsonString(spec.kernelCmdLine);
    j += L"\"}}";

    // ComputeTopology -> Memory & Processor
    j += L",\"ComputeTopology\":{\"Memory\":{";
    j += L"\"SizeInMB\":" + std::to_wstring(spec.memorySizeMb);
    j += L",\"AllowOvercommit\":true";
    j += L",\"BackingPageSize\":\"Small\"";
    if (!spec.minimalCompatibilityMode) {
        j += L",\"FaultClusterSizeShift\":4";
        j += L",\"DirectMapFaultClusterSizeShift\":4";
        j += L",\"EnableColdDiscardHint\":true";
        j += L",\"EnableDeferredCommit\":true";
    }
    if (spec.highMmioBaseMb > 0 && spec.highMmioGapMb > 0) {
        const uint64_t safeBaseMb = (std::max)(
            spec.highMmioBaseMb,
            static_cast<uint64_t>(spec.memorySizeMb) + 4096ULL);
        j += L",\"HighMmioBaseInMB\":" + std::to_wstring(safeBaseMb);
        j += L",\"HighMmioGapInMB\":" + std::to_wstring(spec.highMmioGapMb);
    }
    if (!spec.hostingProcessNameSuffix.empty()) {
        j += L",\"HostingProcessNameSuffix\":\"";
        j += EscapeJsonString(spec.hostingProcessNameSuffix);
        j += L"\"";
    }
    j += L"},\"Processor\":{";
    j += L"\"Count\":" + std::to_wstring(spec.processorCount);
    if (spec.enablePerfmon && !spec.minimalCompatibilityMode) {
        j += L",\"EnablePerfmonPmu\":true,\"EnablePerfmonLbr\":true";
    }
    j += L"}}";

    // Devices
    j += L",\"Devices\":{";
    bool needComma = false;

    if (!spec.hvc0PipePath.empty()) {
        j += L"\"VirtioSerial\":{\"Ports\":{\"0\":{\"NamedPipe\":\"";
        j += EscapeJsonString(spec.hvc0PipePath);
        j += L"\",\"Name\":\"hvc0\",\"ConsoleSupport\":true}";
        if (!spec.a17ControlPipe.empty() && !spec.a17InputPipe.empty()) {
            j += L",\"1\":{\"Name\":\"openwsa.a17.control\",\"ConsoleSupport\":false,\"NamedPipe\":\"" +
                 EscapeJsonString(spec.a17ControlPipe) + L"\"}";
            j += L",\"2\":{\"Name\":\"openwsa.a17.input\",\"ConsoleSupport\":false,\"NamedPipe\":\"" +
                 EscapeJsonString(spec.a17InputPipe) + L"\"}";
        }
        j += L"}}";
        needComma = true;
    }

    if (needComma) j += L",";
    j += L"\"Scsi\":{\"0\":{\"Attachments\":{}}}";
    needComma = true;

    if (!spec.hvSocketDefaultBindSddl.empty() || !spec.hvSocketServices.empty()) {
        j += L",\"HvSocket\":{\"HvSocketConfig\":{";
        bool hvComma = false;
        if (!spec.hvSocketDefaultBindSddl.empty()) {
            j += L"\"DefaultBindSecurityDescriptor\":\"";
            j += EscapeJsonString(spec.hvSocketDefaultBindSddl);
            j += L"\"";
            hvComma = true;
        }
        if (!spec.hvSocketDefaultConnectSddl.empty()) {
            if (hvComma) j += L",";
            j += L"\"DefaultConnectSecurityDescriptor\":\"";
            j += EscapeJsonString(spec.hvSocketDefaultConnectSddl);
            j += L"\"";
            hvComma = true;
        }
        if (!spec.hvSocketServices.empty()) {
            if (hvComma) j += L",";
            j += L"\"ServiceTable\":{";
            for (size_t i = 0; i < spec.hvSocketServices.size(); ++i) {
                if (i > 0) j += L",";
                const auto& svc = spec.hvSocketServices[i];
                j += L"\"";
                j += EscapeJsonString(svc.serviceId);
                j += L"\":{\"BindSecurityDescriptor\":\"";
                j += EscapeJsonString(svc.bindSddl);
                j += L"\",\"ConnectSecurityDescriptor\":\"";
                j += EscapeJsonString(svc.connectSddl);
                j += L"\"}";
            }
            j += L"}";
        }
        j += L"}}";
    }

    if (spec.enablePlan9) {
        j += L",\"Plan9\":{}";
    }
    if (spec.enableBattery) {
        j += L",\"Battery\":{}";
    }

    j += L"}}"; // close Devices and VirtualMachine
    j += L",\"ShouldTerminateOnLastHandleClosed\":";
    j += spec.shouldTerminateOnLastHandleClosed ? L"true" : L"false";
    j += L"}";
    return j;
}

std::wstring HcsJsonBuilder::BuildModifyNetworkAdapterJson(
    const GUID& endpointId,
    const std::wstring& macAddress) {
    const std::wstring idNoBraces = GuidToLowerString(endpointId, false);
    const std::wstring idWithBraces = GuidToLowerString(endpointId, true);

    std::wstring j;
    j.reserve(320);
    j += L"{\"ResourcePath\":\"VirtualMachine/Devices/NetworkAdapters/";
    j += idWithBraces;
    j += L"\",\"RequestType\":\"Add\",\"Settings\":{\"EndpointId\":\"";
    j += idNoBraces;
    if (!macAddress.empty()) {
        j += L"\",\"MacAddress\":\"";
        j += EscapeJsonString(macAddress);
    }
    j += L"\",\"InstanceId\":\"";
    j += idNoBraces;
    j += L"\"}}";
    return j;
}

std::wstring HcsJsonBuilder::BuildModifyScsiDiskJson(
    uint32_t lun,
    const std::wstring& vhdxPath,
    bool readOnly) {
    std::wstring j;
    j.reserve(320);
    j += L"{\"ResourcePath\":\"VirtualMachine/Devices/Scsi/0/Attachments/";
    j += std::to_wstring(lun);
    j += L"\",\"RequestType\":\"Add\",\"Settings\":{\"Type\":\"VirtualDisk\",\"Path\":\"";
    j += EscapeJsonString(vhdxPath);
    j += L"\"";
    if (readOnly) {
        j += L",\"ReadOnly\":true";
    }
    j += L",\"SupportCompressedVolumes\":true,\"AlwaysAllowSparseFiles\":true,\"SupportEncryptedFiles\":true}}";
    return j;
}

std::wstring HcsJsonBuilder::BuildModifyFlexibleIovJson(
    const GUID& deviceInstanceId,
    const GUID& emulatorClsid,
    const wchar_t* hostingModel) {
    std::wstring j;
    j.reserve(256);
    j += L"{\"ResourcePath\":\"VirtualMachine/Devices/FlexibleIov/";
    j += GuidToLowerString(deviceInstanceId, false);
    j += L"\",\"RequestType\":\"Add\",\"Settings\":{\"EmulatorId\":\"";
    j += GuidToLowerString(emulatorClsid, false);
    j += L"\",\"HostingModel\":\"";
    j += EscapeJsonString(hostingModel ? hostingModel : L"ExternalRestricted");
    j += L"\"}}";
    return j;
}

std::wstring HcsJsonBuilder::BuildModifyPlan9ShareJson(
    const std::wstring& shareName,
    const std::wstring& hostPath,
    uint32_t port,
    bool readOnly) {
    std::wstring j;
    j.reserve(320);
    j += L"{\"ResourcePath\":\"VirtualMachine/Devices/Plan9/Shares\",\"RequestType\":\"Add\",\"Settings\":{";
    j += L"\"Name\":\"";
    j += EscapeJsonString(shareName);
    j += L"\",\"AccessName\":\"";
    j += EscapeJsonString(shareName);
    j += L"\",\"Path\":\"";
    j += EscapeJsonString(hostPath);
    j += L"\",\"Port\":" + std::to_wstring(port);
    j += L",\"Flags\":";
    j += readOnly ? L"1" : L"0";
    j += L"}}";
    return j;
}

} // namespace openwsa::service
