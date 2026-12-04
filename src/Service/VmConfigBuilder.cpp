#include "VmConfigBuilder.h"

#include <OleAuto.h>
#include <WbemIdl.h>
#include <array>
#include <filesystem>
#include <fstream>
#include <algorithm>

namespace openwsa::service {

namespace {

constexpr const wchar_t* kWsaRegSubkey = L"Software\\Microsoft\\WSA";

constexpr const wchar_t* kBaseKernelCmdline =
    L"androidboot.hardware=windows_x86_64 androidboot.veritymode=enforcing "
    L"loglevel=7 transparent_hugepage=never swiotlb=noforce ";

constexpr const wchar_t* kHvSocketSddl =
    L"D:P(A;;FA;;;AU)(A;;FA;;;S-1-15-3-4120862662-1149765626-4064695116-299589112-4208539117-2961988684-1460418210)";

constexpr std::array<const wchar_t*, 128> kSandboxDisallowedExtensions = {
    L"ade", L"adp", L"app", L"appcontent-ms", L"application", L"appref-ms", L"appx", L"asp",
    L"aspx", L"asx", L"bas", L"bat", L"bgi", L"cab", L"cdxml", L"chm",
    L"cmd", L"cnt", L"com", L"cpl", L"crt", L"csh", L"der", L"diagcab",
    L"exe", L"fxp", L"gadget", L"grp", L"hlp", L"hpj", L"hta", L"htc",
    L"img", L"inf", L"ins", L"iso", L"isp", L"its", L"jar", L"jnlp",
    L"js", L"jse", L"ksh", L"lnk", L"mad", L"maf", L"mag", L"mam",
    L"maq", L"mar", L"mas", L"mat", L"mau", L"mav", L"maw", L"mcf",
    L"mda", L"mdb", L"mde", L"mdt", L"mdw", L"mdz", L"mht", L"mhtml",
    L"msc", L"msh", L"msh1", L"msh1xml", L"msh2", L"msh2xml", L"mshxml", L"msi",
    L"msp", L"mst", L"msu", L"ops", L"osd", L"pcd", L"pif", L"pl",
    L"plg", L"prf", L"prg", L"printerexport", L"ps1", L"ps1xml", L"ps2", L"ps2xml",
    L"psc1", L"psc2", L"psd1", L"psdm1", L"pssc", L"pst", L"py", L"pyc",
    L"pyo", L"pyw", L"pyz", L"pyzw", L"reg", L"scf", L"scr", L"sct",
    L"settingcontent-ms", L"shb", L"shs", L"theme", L"udl", L"url", L"vb", L"vbe",
    L"vbp", L"vbs", L"vsmacros", L"vhd", L"vhdx", L"vsw", L"webpnp", L"website",
    L"ws", L"wsb", L"wsc", L"wsf", L"wsh", L"xbap", L"xll", L"xnk"
};

bool ReadHklmDword(const wchar_t* subkey, const wchar_t* valueName, uint32_t& outVal) {
    DWORD data = 0;
    DWORD dataSize = sizeof(data);
    const LSTATUS st = RegGetValueW(
        HKEY_LOCAL_MACHINE,
        subkey,
        valueName,
        RRF_RT_REG_DWORD,
        nullptr,
        &data,
        &dataSize);
    if (st != ERROR_SUCCESS) {
        return false;
    }
    outVal = data;
    return true;
}

std::wstring ReadHklmString(const wchar_t* subkey, const wchar_t* valueName) {
    DWORD sizeBytes = 0;
    LSTATUS st = RegGetValueW(
        HKEY_LOCAL_MACHINE,
        subkey,
        valueName,
        RRF_RT_REG_SZ,
        nullptr,
        nullptr,
        &sizeBytes);
    if (st != ERROR_SUCCESS || sizeBytes < sizeof(wchar_t)) {
        return {};
    }
    std::wstring buf(sizeBytes / sizeof(wchar_t), L'\0');
    st = RegGetValueW(
        HKEY_LOCAL_MACHINE,
        subkey,
        valueName,
        RRF_RT_REG_SZ,
        nullptr,
        buf.data(),
        &sizeBytes);
    if (st != ERROR_SUCCESS) {
        return {};
    }
    while (!buf.empty() && buf.back() == L'\0') {
        buf.pop_back();
    }
    return buf;
}

bool IsNestedVirtualMachineHost() {
    const std::wstring product = ReadHklmString(
        L"SYSTEM\\CurrentControlSet\\Control\\SystemInformation",
        L"SystemProductName");
    return product == L"Virtual Machine";
}

bool IsBitlockerProtectedVolume(const std::wstring& path, bool queryWmi) {
    // Same UNC / drive guard as WsaService!0x14000b1b0 before checking override & WMI
    if (path.size() >= 2 &&
        ((path[0] >= L'A' && path[0] <= L'Z') || (path[0] >= L'a' && path[0] <= L'z')) &&
        path[1] == L':') {
        if (path.size() >= 3 && path[2] != L'\\' && path[2] != L'/') {
            return false;
        }
    } else {
        return false;
    }

    uint32_t overrideFlag = 0;
    if (ReadHklmDword(kWsaRegSubkey, L"BitlockerProtectedOverride", overrideFlag)) {
        return overrideFlag != 0;
    }
    if (!queryWmi) {
        return false;
    }

    wchar_t driveLetter[3]{static_cast<wchar_t>(towupper(path[0])), L':', L'\0'};

    const HRESULT hrCom = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool needUninit = (hrCom == S_OK || hrCom == S_FALSE);

    IWbemLocator* locator = nullptr;
    HRESULT hr = CoCreateInstance(
        CLSID_WbemLocator,
        nullptr,
        CLSCTX_INPROC_SERVER,
        IID_IWbemLocator,
        reinterpret_cast<void**>(&locator));
    if (FAILED(hr) || !locator) {
        if (needUninit) {
            CoUninitialize();
        }
        return false;
    }

    bool protectedResult = false;
    BSTR ns = SysAllocString(L"root\\cimv2\\Security\\MicrosoftVolumeEncryption");
    IWbemServices* services = nullptr;
    if (ns && SUCCEEDED(locator->ConnectServer(ns, nullptr, nullptr, nullptr, 0, nullptr, nullptr, &services)) && services) {
        CoSetProxyBlanket(
            services,
            RPC_C_AUTHN_WINNT,
            RPC_C_AUTHZ_NONE,
            nullptr,
            RPC_C_AUTHN_LEVEL_CALL,
            RPC_C_IMP_LEVEL_IMPERSONATE,
            nullptr,
            EOAC_NONE);

        BSTR className = SysAllocString(L"Win32_EncryptableVolume");
        IEnumWbemClassObject* enumerator = nullptr;
        if (className &&
            SUCCEEDED(services->CreateInstanceEnum(
                className,
                WBEM_FLAG_FORWARD_ONLY | WBEM_FLAG_RETURN_IMMEDIATELY,
                nullptr,
                &enumerator)) &&
            enumerator) {
            IWbemClassObject* obj = nullptr;
            ULONG returned = 0;
            while (enumerator->Next(WBEM_INFINITE, 1, &obj, &returned) == S_OK && returned == 1) {
                VARIANT vDrive{};
                VariantInit(&vDrive);
                if (SUCCEEDED(obj->Get(L"DriveLetter", 0, &vDrive, nullptr, nullptr)) &&
                    vDrive.vt == VT_BSTR && vDrive.bstrVal &&
                    _wcsicmp(vDrive.bstrVal, driveLetter) == 0) {
                    VARIANT vStatus{};
                    VariantInit(&vStatus);
                    if (SUCCEEDED(obj->Get(L"ProtectionStatus", 0, &vStatus, nullptr, nullptr)) &&
                        (vStatus.vt == VT_I4 || vStatus.vt == VT_UI4)) {
                        if (vStatus.ulVal == 1) {
                            protectedResult = true;
                        }
                    }
                    VariantClear(&vStatus);
                    VariantClear(&vDrive);
                    obj->Release();
                    break;
                }
                VariantClear(&vDrive);
                obj->Release();
            }
            enumerator->Release();
        }
        if (className) {
            SysFreeString(className);
        }
        services->Release();
    }
    if (ns) {
        SysFreeString(ns);
    }
    locator->Release();

    if (needUninit) {
        CoUninitialize();
    }
    return protectedResult;
}

std::wstring JoinChildPath(const std::wstring& dir, const wchar_t* fileName) {
    return (std::filesystem::path(dir) / fileName).wstring();
}

} // namespace

const wchar_t* VmConfigBuilder::InternString(std::wstring value) {
    ownedStrings_.push_back(std::move(value));
    return ownedStrings_.back().c_str();
}

void VmConfigBuilder::AddPlan9Share(
    const GUID& instanceGuid,
    const wchar_t* tag,
    int uidGidMode,
    bool enableSandbox,
    const wchar_t* hostPath) {
    std::wstring opts = tag;
    switch (uidGidMode) {
    case 0:
        opts += L";default_uid=2001;gid=2001";
        break;
    case 1:
        opts += L";default_uid=1023;gid=1023";
        break;
    case 2:
    default:
        opts += L";default_uid=1000;gid=1000";
        break;
    }
    opts += L";mode=504;metadata";
    if (enableSandbox) {
        opts += L";sandbox;sandbox_disallowed_extensions=";
        for (size_t i = 0; i < kSandboxDisallowedExtensions.size(); ++i) {
            if (i > 0) {
                opts += L",";
            }
            opts += kSandboxDisallowedExtensions[i];
        }
    }

    WslCoreShareDesc share{};
    share.shareGuid = kGuidWsaPlan9Share;
    share.shareInstanceGuid = instanceGuid;
    share.nameOptions = InternString(std::move(opts));
    share.hostPath = InternString(hostPath);
    share.flags = 0x8000u;
    share.extraFlags = 0u;
    shares_.push_back(share);
}

HRESULT VmConfigBuilder::Build(const VmStartParams& params, std::wstring* errorDetail) {
    ownedStrings_.clear();
    disks_.clear();
    endpoints_.clear();
    devices_.clear();
    shares_.clear();
    firewallRules_.clear();
    loopbackAddresses_.clear();
    icmpv6Types_.clear();
    icmpv4Types_.clear();
    kernelCmdline_.clear();
    options_ = WslCoreCreateVmOptions{};

    auto fail = [&](HRESULT hr, const wchar_t* msg) -> HRESULT {
        if (errorDetail) {
            *errorDetail = msg;
        }
        return hr;
    };

    if (params.installPath.empty() ||
        params.userdataVhdxPath.empty() ||
        params.metadataVhdxPath.empty() ||
        params.sharedTmpPath.empty() ||
        params.sharedAnrPath.empty() ||
        params.sharedTombstonePath.empty()) {
        return fail(E_INVALIDARG, L"Required VM image or share path is empty.");
    }
    if (params.fstabVersion != 1 && params.fstabVersion != 2) {
        return fail(E_INVALIDARG, L"fstabVersion must be 1 or 2.");
    }

    // 1. Kernel command line matching WsaService!0x14000c009..0x14000cc78 + M3 Bootloader state
    kernelCmdline_ = kBaseKernelCmdline;
    if (params.embeddedGsiPartitions) kernelCmdline_ += L"openwsa.gsi=1 ";
    if (params.bootloaderLocked) {
        kernelCmdline_ += L"androidboot.verifiedbootstate=green androidboot.flash.locked=1 androidboot.vbmeta.device_state=locked ";
    } else {
        kernelCmdline_ += L"androidboot.verifiedbootstate=orange androidboot.flash.locked=0 androidboot.vbmeta.device_state=unlocked ";
    }
    if (params.oemUnlockSupported) {
        kernelCmdline_ += L"androidboot.oem_unlock_supported=1 ";
    }
    kernelCmdline_ += L"androidboot.lcd_density=" + std::to_wstring(params.lcdDensity);

    if (IsNestedVirtualMachineHost()) {
        kernelCmdline_ += L" androidboot.hw_timeout_multiplier=50";
    }

    uint32_t adbAutoAuth = 0;
    if (ReadHklmDword(kWsaRegSubkey, L"AdbAutoAuthorizationEnabled", adbAutoAuth) && adbAutoAuth != 0) {
        kernelCmdline_ += L" androidboot.adb_auto_auth=1";
    }

    kernelCmdline_ += (params.fstabVersion == 1)
        ? L" androidboot.fstab_suffix=1.windows"
        : L" androidboot.fstab_suffix=2.windows";

    if (IsBitlockerProtectedVolume(params.userdataVhdxPath, params.queryBitlockerWmi)) {
        kernelCmdline_ += L" androidboot.bitlocker_protected=1";
    }

    uint32_t forceAsyncScsi = 0;
    const bool keepAsyncScsi = !params.omitAsyncScsiScan ||
        (ReadHklmDword(kWsaRegSubkey, L"ForceAsyncScsiScan", forceAsyncScsi) && forceAsyncScsi != 0);
    if (keepAsyncScsi) {
        kernelCmdline_ += L" scsi_mod.scan=async";
    }

    if (params.kgdbWaitEnabled) {
        kernelCmdline_ += L" kgdbwait ";
    }

    // 2. Six ordered VHDX disks
    std::wstring sysPath = JoinChildPath(params.installPath, L"system.vhdx");
    if (params.embeddedGsiPartitions) {
        const auto root = std::filesystem::path(params.installPath);
        const auto selector = root / L"Tools" / L"active-system.sha256";
        std::error_code ec;
        if (std::filesystem::exists(selector, ec)) {
            std::ifstream stream(selector, std::ios::binary);
            std::array<char, 64> hash{};
            stream.read(hash.data(), hash.size());
            const auto isHex = [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); };
            if (!stream || stream.peek() != std::char_traits<char>::eof() ||
                !std::all_of(hash.begin(), hash.end(), isHex)) {
                if (errorDetail) *errorDetail = L"Invalid A17 active system image identifier";
                return E_INVALIDARG;
            }
            const auto image = root / (L"system-" + std::wstring(hash.begin(), hash.end()) + L".vhdx");
            if (!std::filesystem::is_regular_file(image, ec)) {
                if (errorDetail) *errorDetail = L"Missing selected A17 system image";
                return HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);
            }
            sysPath = image.wstring();
        }
    }
    const std::wstring venPath = JoinChildPath(params.installPath, L"vendor.vhdx");
    const std::wstring sysExtPath = JoinChildPath(params.installPath, L"system_ext.vhdx");
    const std::wstring prodPath = JoinChildPath(params.installPath, L"product.vhdx");

    const wchar_t* ext4Str = InternString(L"ext4");
    const wchar_t* emptyStr = InternString(L"");
    disks_.push_back({InternString(sysPath), ext4Str, emptyStr, kWslCoreDiskFlagReadOnly | kWslCoreDiskFlagRootFs, 0});
    disks_.push_back({InternString(venPath), ext4Str, emptyStr, kWslCoreDiskFlagReadOnly, 0});
    // HCS indexes this table by SCSI LUN. GSI keeps product/system_ext on LUN 0.
    if (params.embeddedGsiPartitions) {
        disks_.resize(4);
    } else {
        disks_.push_back({InternString(sysExtPath), ext4Str, emptyStr, kWslCoreDiskFlagReadOnly, 0});
        disks_.push_back({InternString(prodPath), ext4Str, emptyStr, kWslCoreDiskFlagReadOnly, 0});
    }
    disks_.push_back({InternString(params.userdataVhdxPath), ext4Str, emptyStr, kWslCoreDiskFlagReadWrite, 0});
    disks_.push_back({InternString(params.metadataVhdxPath), ext4Str, emptyStr, kWslCoreDiskFlagReadWrite, 0});
    if (!params.bootVhdxPath.empty()) {
        disks_.push_back({InternString(params.bootVhdxPath), ext4Str, emptyStr, kWslCoreDiskFlagReadWrite, 0});
    }
    if (!params.miscVhdxPath.empty()) {
        if (params.embeddedGsiPartitions) disks_.resize(7);
        disks_.push_back({InternString(params.miscVhdxPath), ext4Str, emptyStr, kWslCoreDiskFlagReadWrite, 0});
    }

    // 3. HvSocket endpoint
    const wchar_t* sddl = InternString(kHvSocketSddl);
    WslCoreEndpointDesc ep{};
    ep.serviceTemplateGuid = kGuidWsaHvSocketTemplate;
    ep.sddl1 = sddl;
    ep.sddl2 = sddl;
    endpoints_.push_back(ep);

    // 4. Custom shared_mem ("latte") device
    activeDeviceGuid_ = (params.optionalDiagnosticDataEnabled || params.saveOptionalDiagnosticData)
        ? kGuidSharedMemDiagOn
        : kGuidSharedMemDiagOff;
    devices_.push_back({
        activeDeviceGuid_,
        InternString(L"shared_mem"),
        InternString(L"latte"),
        0x800ull,
    });

    // 5. Plan9 shares: control entry 0 + shared_tmp + optional windows_user + shared_anr + shared_tombstone
    WslCoreShareDesc controlShare{};
    controlShare.shareGuid = kGuidWsaShareControl;
    controlShare.shareInstanceGuid = kGuidWsaShareControl;
    controlShare.nameOptions = InternString(L"");
    controlShare.hostPath = nullptr;
    controlShare.flags = 0u;
    controlShare.extraFlags = 0x2000ull;
    shares_.push_back(controlShare);

    AddPlan9Share(activeDeviceGuid_, L"shared_tmp", 0, false, params.sharedTmpPath.c_str());
    if (!params.windowsUserPath.empty()) {
        AddPlan9Share(activeDeviceGuid_, L"windows_user", 1, true, params.windowsUserPath.c_str());
    }
    AddPlan9Share(activeDeviceGuid_, L"shared_anr", 2, true, params.sharedAnrPath.c_str());
    AddPlan9Share(activeDeviceGuid_, L"shared_tombstone", 2, true, params.sharedTombstonePath.c_str());

    // 6. Firewall rules (WsaService!0x14000d336 emits firewallConfigGuid + 4 rules unconditionally)
    {
        loopbackAddresses_ = {InternString(L"127.0.0.1/8")};
        icmpv6Types_ = {InternString(L"135"), InternString(L"136")};
        icmpv4Types_ = {InternString(L"3"), InternString(L"11")};

        WslCoreFirewallRule r1{};
        r1.name = InternString(L"WSA-Allow-Local-Subnet-1");
        r1.ruleScope = 2u;

        WslCoreFirewallRule r2{};
        r2.name = InternString(L"WSA-Allow-Loopback-V4-1");
        r2.description = InternString(L"Allow IPv4 Loopback traffic to WindowsSubsystemForAndroid");
        r2.remoteAddressesCount = static_cast<uint32_t>(loopbackAddresses_.size());
        r2.remoteAddresses = loopbackAddresses_.data();
        r2.ruleScope = 1u;

        WslCoreFirewallRule r3{};
        r3.name = InternString(L"WSA-Allow-Inbound-ICMPv6");
        r3.description = InternString(L"Allow Inbound ICMPv6 traffic to WindowsSubsystemForAndroid");
        r3.protocol = InternString(L"ICMPv6");
        r3.localPortsOrIcmpTypesCount = static_cast<uint32_t>(icmpv6Types_.size());
        r3.localPortsOrTypes = icmpv6Types_.data();
        r3.ruleScope = 1u;

        WslCoreFirewallRule r4{};
        r4.name = InternString(L"WSA-Allow-Inbound-ICMPv4");
        r4.description = InternString(L"Allow Inbound ICMPv4 traffic to WindowsSubsystemForAndroid");
        r4.protocol = InternString(L"ICMPv4");
        r4.localPortsOrIcmpTypesCount = static_cast<uint32_t>(icmpv4Types_.size());
        r4.localPortsOrTypes = icmpv4Types_.data();
        r4.ruleScope = 1u;

        firewallRules_ = {r1, r2, r3, r4};
        firewallConfigGuid_ = kGuidWsaFirewallConfig;
    }

    // 7. Populate WslCoreCreateVmOptions
    options_.kernelCommandLine = kernelCmdline_.c_str();
    options_.initPath = InternString(L"/init");
    options_.diskCount = static_cast<uint32_t>(disks_.size());
    options_.disks = disks_.data();
    if (!params.customKernelPath.empty()) {
        options_.customKernelPath = InternString(params.customKernelPath);
    }
    options_.memorySizeBytes = params.memorySizeBytes;
    options_.processorCount = 0u;
    options_.enableDebugConsole = 0u; // Must stay 0 (wsl2.debugConsole) so wslrelay.exe does not pop up
    options_.enableFirewallAndLocalAccess = params.localNetworkAccessEnabled ? 1u : 0u;
    options_.telemetryEnabled = params.optionalDiagnosticDataEnabled ? 1u : 0u;
    options_.enableNestedOrFeature44 = 1u;
    options_.flag47 = 1u;
    options_.bootTimeoutMs = 120000u;
    options_.exitCallback = params.exitCallback;
    options_.exitCallbackContext = params.exitCallbackContext;
    options_.endpointCount = static_cast<uint32_t>(endpoints_.size());
    options_.endpoints = endpoints_.data();
    options_.customDeviceCount = static_cast<uint32_t>(devices_.size());
    options_.devices = devices_.data();
    options_.displayName = !params.displayName.empty() ? InternString(params.displayName) : InternString(L"OpenWsa");
    options_.instanceName = InternString(L"WSA");
    options_.defaultInterfaceName = InternString(L"eth0");
    options_.dnsMode = 1u;
    options_.networkingMode = params.localNetworkAccessEnabled ? kWslCoreNetModeWsaMirrored : kWslCoreNetModeDefault;
    options_.firewallConfigGuid = &firewallConfigGuid_;
    options_.firewallRuleCount = static_cast<uint32_t>(firewallRules_.size());
    options_.firewallRules = firewallRules_.data();
    options_.shareCount = static_cast<uint32_t>(shares_.size());
    options_.shares = shares_.data();
    options_.firewallSubMode = 2u;

    return S_OK;
}

} // namespace openwsa::service
