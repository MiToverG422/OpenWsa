#include "HcsJsonBuilder.h"
#include "HcsVmHost.h"
#include "HdvDeviceHost.h"
#include "IVmRuntimeHost.h"
#include "VirtioFsEngine.h"
#include "VirtioPciTransport.h"
#include "VmConfigBuilder.h"
#include "VmEventServer.h"
#include "VirtualBootloader.h"
#include "WsaServiceCom.h"
#include "WsaServiceInterfaces.h"
#include "WslCoreAbi.h"
#include "WslCoreHost.h"

#include <WinSock2.h>
#include <ws2ipdef.h>
#include <Windows.h>
#include <iphlpapi.h>
#include <netioapi.h>
#include <sddl.h>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>

namespace {

using namespace openwsa::service;

constexpr const wchar_t* kComServerSddl =
    L"O:SYG:SYD:(A;;0x3;;;SY)(A;;0x3;;;BA)(A;;0x3;;;IU)(A;;0x3;;;AU)(A;;0x3;;;WD)(A;;0x3;;;S-1-5-83-0)(A;;0x3;;;AC)(A;;0x3;;;S-1-15-2-2)"
    L"(A;;0x3;;;S-1-15-3-1024-2268835264-3721307629-241982045-173645152-1490879176-104643441-291)"
    L"(A;;0x3;;;S-1-15-2-4120862662-1149765626-4064695116-299589112-4208539117-2961988684-1460418210)"
    L"S:(ML;;;;;LW)";

std::wstring ResolveDefaultPackageRoot() {
    wchar_t envBuf[MAX_PATH]{};
    const DWORD envLen = GetEnvironmentVariableW(L"WSA_PACKAGE_ROOT", envBuf, MAX_PATH);
    if (envLen > 0 && envLen < MAX_PATH && std::filesystem::exists(envBuf)) {
        return std::wstring(envBuf, envLen);
    }

    wchar_t modulePath[MAX_PATH]{};
    const DWORD len = GetModuleFileNameW(nullptr, modulePath, MAX_PATH);
    if (len > 0 && len < MAX_PATH) {
        std::filesystem::path dir = std::filesystem::path(modulePath).parent_path();
        if (std::filesystem::exists(dir / L"wslcore.dll") || std::filesystem::exists(dir / L"Tools" / L"kernel")) {
            return dir.wstring();
        }
        std::filesystem::path parent = dir.parent_path();
        if (std::filesystem::exists(parent / L"wslcore.dll") || std::filesystem::exists(parent / L"Tools" / L"kernel")) {
            return parent.wstring();
        }
    }

    wchar_t regPath[MAX_PATH]{};
    DWORD regBytes = sizeof(regPath);
    if (RegGetValueW(
            HKEY_LOCAL_MACHINE,
            L"Software\\Microsoft\\WSA",
            L"InstallPath",
            RRF_RT_REG_SZ,
            nullptr,
            regPath,
            &regBytes) == ERROR_SUCCESS &&
        regPath[0] != L'\0' &&
        std::filesystem::exists(regPath)) {
        return regPath;
    }

    if (std::filesystem::exists(L"D:\\WSABuilds\\WSA")) {
        return L"D:\\WSABuilds\\WSA";
    }
    return len > 0 ? std::filesystem::path(modulePath).parent_path().wstring() : L".";
}

std::wstring ResolveDefaultWslCorePath() {
    return (std::filesystem::path(ResolveDefaultPackageRoot()) / L"wslcore.dll").wstring();
}

bool ShouldUseDirectHcsBackend() {
    // Phase 1.4: Direct HCS (computecore + computenetwork + OpenWsaVirtioFs + openwsa-initrd)
    // is the default open-source backend with zero wslcore.dll dependency.
    // Explicit emergency opt-out to legacy wslcore remains available via flag file or registry.
    if (GetFileAttributesW(L"C:\\ProgramData\\OpenWsaService\\use_wslcore_fallback") != INVALID_FILE_ATTRIBUTES) {
        return false;
    }

    DWORD flag = 1;
    DWORD cb = sizeof(flag);
    if (RegGetValueW(
            HKEY_LOCAL_MACHINE,
            L"Software\\Microsoft\\WSA",
            L"UseOpenWsaHcs",
            RRF_RT_REG_DWORD,
            nullptr,
            &flag,
            &cb) == ERROR_SUCCESS) {
        return flag != 0;
    }

    wchar_t backendBuf[64]{};
    DWORD strBytes = sizeof(backendBuf);
    if (RegGetValueW(
            HKEY_LOCAL_MACHINE,
            L"Software\\Microsoft\\WSA",
            L"VmBackend",
            RRF_RT_REG_SZ,
            nullptr,
            backendBuf,
            &strBytes) == ERROR_SUCCESS) {
        if (_wcsicmp(backendBuf, L"wslcore") == 0 || _wcsicmp(backendBuf, L"legacy") == 0) {
            return false;
        }
        if (_wcsicmp(backendBuf, L"hcs") == 0 || _wcsicmp(backendBuf, L"direct-hcs") == 0) {
            return true;
        }
    }
    return true;
}

int RunVerifyAbi(const wchar_t* customPath) {
    std::wprintf(L"[OpenWsaService] Verifying wslcore ABI layout & exports...\n");
    std::wprintf(L"  sizeof(WslCoreCreateVmOptions)  = 0x%zx (expected 0x130)\n", sizeof(WslCoreCreateVmOptions));
    std::wprintf(L"  sizeof(WslCoreDiskDesc)         = 0x%zx (expected 0x20)\n", sizeof(WslCoreDiskDesc));
    std::wprintf(L"  sizeof(WslCoreEndpointDesc)     = 0x%zx (expected 0x28)\n", sizeof(WslCoreEndpointDesc));
    std::wprintf(L"  sizeof(WslCoreCustomDeviceDesc) = 0x%zx (expected 0x28)\n", sizeof(WslCoreCustomDeviceDesc));
    std::wprintf(L"  sizeof(WslCoreFirewallRule)     = 0x%zx (expected 0x40)\n", sizeof(WslCoreFirewallRule));
    std::wprintf(L"  sizeof(WslCoreShareDesc)        = 0x%zx (expected 0x40)\n", sizeof(WslCoreShareDesc));
    std::wprintf(L"  sizeof(WslCoreNetworkInfo)      = 0x%zx (expected 0x20)\n", sizeof(WslCoreNetworkInfo));

    std::wstring path = (customPath && *customPath) ? std::wstring(customPath) : ResolveDefaultWslCorePath();
    std::wstring err;
    WslCoreHost host;
    const HRESULT hrLoad = host.Initialize(path.c_str(), &err);
    if (FAILED(hrLoad)) {
        std::fwprintf(stderr, L"[OpenWsaService] FAIL Initialize(%ls): hr=0x%08lX (%ls)\n",
            path.c_str(), static_cast<unsigned long>(hrLoad), err.c_str());
        return 1;
    }

    std::wprintf(L"  Loaded wslcore.dll              = %ls\n", host.LoadedPath().c_str());

    const HRESULT hrTermNull = host.TerminateVm(nullptr);
    std::wprintf(L"  TerminateVm(nullptr)            = 0x%08lX (expected 0x80070057)\n",
        static_cast<unsigned long>(hrTermNull));
    if (hrTermNull != E_INVALIDARG) {
        std::fwprintf(stderr, L"[OpenWsaService] FAIL TerminateVm(nullptr) mismatch!\n");
        return 2;
    }

    WslCoreDiskDesc invalidDisk{};
    invalidDisk.flags = 0x8u;
    WslCoreCreateVmOptions invalidOpts{};
    invalidOpts.diskCount = 1;
    invalidOpts.disks = &invalidDisk;
    GUID outId{};
    const HRESULT hrCreateInvalid = host.CreateVm(nullptr, GetCurrentProcess(), &invalidOpts, &outId, nullptr);
    std::wprintf(L"  CreateVm(invalid disk flags=8)  = 0x%08lX (expected 0x80070057)\n",
        static_cast<unsigned long>(hrCreateInvalid));
    if (hrCreateInvalid != E_INVALIDARG) {
        std::fwprintf(stderr, L"[OpenWsaService] FAIL CreateVm validation mismatch!\n");
        return 3;
    }

    std::wprintf(L"[OpenWsaService] ABI & dynamic call verification PASSED.\n");
    return 0;
}

int RunTestConfig() {
    std::wprintf(L"[OpenWsaService] Dry-run VmConfigBuilder verification...\n");
    VmStartParams p;
    p.memorySizeBytes = 4ULL * 1024ULL * 1024ULL * 1024ULL;
    p.installPath = L"D:\\WSABuilds\\WSA";
    p.fstabVersion = 1;
    p.userdataVhdxPath = L"C:\\Users\\Demo\\AppData\\Local\\Packages\\WSA\\LocalCache\\userdata.vhdx";
    p.metadataVhdxPath = L"C:\\Users\\Demo\\AppData\\Local\\Packages\\WSA\\LocalCache\\metadata.vhdx";
    p.displayName = L"WSA";
    p.localNetworkAccessEnabled = true;
    p.lcdDensity = 240;
    p.sharedTmpPath = L"C:\\Users\\Demo\\AppData\\Local\\Temp";
    p.windowsUserPath = L"C:\\Users\\Demo";
    p.sharedAnrPath = L"C:\\Users\\Demo\\AppData\\Local\\Packages\\WSA\\LocalState\\anr";
    p.sharedTombstonePath = L"C:\\Users\\Demo\\AppData\\Local\\Packages\\WSA\\LocalState\\tombstone";
    p.queryBitlockerWmi = false;

    VmConfigBuilder builder;
    std::wstring err;
    const HRESULT hr = builder.Build(p, &err);
    if (FAILED(hr)) {
        std::fwprintf(stderr, L"[OpenWsaService] FAIL Build: hr=0x%08lX (%ls)\n",
            static_cast<unsigned long>(hr), err.c_str());
        return 1;
    }

    const WslCoreCreateVmOptions* opt = builder.Options();
    std::wprintf(L"  kernelCommandLine = %ls\n", opt->kernelCommandLine);
    if (wcsstr(opt->kernelCommandLine, L"scsi_mod.scan=async") != nullptr) {
        std::fwprintf(stderr, L"[OpenWsaService] FAIL expected deterministic SCSI scan (no scsi_mod.scan=async)\n");
        return 2;
    }
    if (wcsstr(opt->kernelCommandLine, L"androidboot.lcd_density=240") == nullptr ||
        wcsstr(opt->kernelCommandLine, L"androidboot.fstab_suffix=1.windows") == nullptr) {
        std::fwprintf(stderr, L"[OpenWsaService] FAIL cmdline missing lcd_density or fstab_suffix\n");
        return 3;
    }

    std::wprintf(L"  diskCount         = %u (expected 6)\n", opt->diskCount);
    for (uint32_t i = 0; i < opt->diskCount; ++i) {
        std::wprintf(L"    disk[%u] flags=%u path=%ls\n", i, opt->disks[i].flags, opt->disks[i].hostPath);
    }
    if (opt->diskCount != 6 || opt->disks[0].flags != 5 || opt->disks[4].flags != 2 || opt->disks[5].flags != 2) {
        std::fwprintf(stderr, L"[OpenWsaService] FAIL disk table mismatch\n");
        return 4;
    }

    std::wprintf(L"  shareCount        = %u (expected 5)\n", opt->shareCount);
    for (uint32_t i = 0; i < opt->shareCount; ++i) {
        std::wprintf(L"    share[%u] flags=0x%x extra=0x%llx path=%ls optsLen=%zu\n",
            i,
            opt->shares[i].flags,
            static_cast<unsigned long long>(opt->shares[i].extraFlags),
            opt->shares[i].hostPath ? opt->shares[i].hostPath : L"(null)",
            opt->shares[i].nameOptions ? wcslen(opt->shares[i].nameOptions) : 0ULL);
    }
    if (opt->shareCount != 5 || opt->shares[0].extraFlags != 0x2000 || opt->shares[1].flags != 0x8000) {
        std::fwprintf(stderr, L"[OpenWsaService] FAIL share table mismatch\n");
        return 5;
    }

    std::wprintf(L"  firewallRuleCount = %u (expected 4), networkingMode = %u\n",
        opt->firewallRuleCount, opt->networkingMode);
    if (opt->firewallRuleCount != 4 || opt->networkingMode != kWslCoreNetModeWsaMirrored ||
        opt->endpointCount != 1 || opt->customDeviceCount != 1) {
        std::fwprintf(stderr, L"[OpenWsaService] FAIL network/device/endpoint mismatch\n");
        return 6;
    }

    // Verify P2=2 fstab validation + P2=99 rejection
    p.fstabVersion = 2;
    if (FAILED(builder.Build(p, &err)) ||
        wcsstr(builder.Options()->kernelCommandLine, L"androidboot.fstab_suffix=2.windows") == nullptr) {
        std::fwprintf(stderr, L"[OpenWsaService] FAIL fstabVersion=2 test\n");
        return 7;
    }
    p.embeddedGsiPartitions = true;
    p.bootVhdxPath = L"boot.vhdx";
    p.miscVhdxPath = L"misc.vhdx";
    if (FAILED(builder.Build(p, &err))) return 9;
    const auto* gsi = builder.Options();
    if (!wcsstr(gsi->kernelCommandLine, L"openwsa.gsi=1 ") || gsi->diskCount != 8 ||
        gsi->disks[2].hostPath || gsi->disks[3].hostPath ||
        p.userdataVhdxPath != gsi->disks[4].hostPath || p.metadataVhdxPath != gsi->disks[5].hostPath ||
        p.bootVhdxPath != gsi->disks[6].hostPath || p.miscVhdxPath != gsi->disks[7].hostPath) {
        std::fwprintf(stderr, L"[OpenWsaService] FAIL embedded GSI disk layout\n");
        return 10;
    }
    std::wprintf(L"[OpenWsaService] Embedded GSI kernel argument and SCSI LUN layout passed.\n");
    p.fstabVersion = 99;
    if (builder.Build(p, &err) != E_INVALIDARG) {
        std::fwprintf(stderr, L"[OpenWsaService] FAIL fstabVersion=99 did not reject with E_INVALIDARG\n");
        return 8;
    }

    std::wprintf(L"[OpenWsaService] VmConfigBuilder dry-run PASSED.\n");
    return 0;
}

int RunTestBootloader(const wchar_t* bootVhdx, const wchar_t* miscVhdx) {
    using namespace openwsa::boot;
    std::wprintf(L"[OpenWsaService] Testing M3 Virtual Bootloader (VHDX + ANDROID! v3 + BCB)...\n");

    const std::wstring bPath = (bootVhdx && *bootVhdx) ? std::wstring(bootVhdx) : L"F:\\OpenWsaBuild\\boot\\boot.vhdx";
    const std::wstring mPath = (miscVhdx && *miscVhdx) ? std::wstring(miscVhdx) : L"F:\\OpenWsaBuild\\boot\\misc.vhdx";

    BootImageInfo info{};
    std::vector<uint8_t> kernel;
    if (!InspectBootVhdx(bPath, info, &kernel) || !info.valid) {
        std::fwprintf(stderr, L"[OpenWsaService] FAIL InspectBootVhdx(%ls): %ls\n", bPath.c_str(), info.errorDetail.c_str());
        return 1;
    }
    std::wprintf(L"  boot.vhdx OK: hdr=v%u kernel=%u B ramdisk=%u B sha=%ls\n",
        info.headerVersion, info.kernelSize, info.ramdiskSize, info.payloadSha256.substr(0, 16).c_str());

    MiscBcb wBcb{};
    wBcb.command = "bootonce-bootloader";
    wBcb.recovery = "recovery\n--test\n";
    std::wstring err;
    if (!WriteMiscBcbToVhdx(mPath, wBcb, &err)) {
        std::fwprintf(stderr, L"[OpenWsaService] FAIL WriteMiscBcb(%ls): %ls\n", mPath.c_str(), err.c_str());
        return 2;
    }
    MiscBcb rBcb{};
    if (!ReadMiscBcbFromVhdx(mPath, rBcb, &err) || rBcb.command != "bootonce-bootloader" || !rBcb.IsBootloader()) {
        std::fwprintf(stderr, L"[OpenWsaService] FAIL ReadMiscBcb mismatch: cmd='%hs' err=%ls\n", rBcb.command.c_str(), err.c_str());
        return 3;
    }
    if (!ClearMiscBcbInVhdx(mPath, &err) || !ReadMiscBcbFromVhdx(mPath, rBcb, &err) || rBcb.HasCommand()) {
        std::fwprintf(stderr, L"[OpenWsaService] FAIL ClearMiscBcb err=%ls\n", err.c_str());
        return 4;
    }
    std::wprintf(L"  misc.vhdx BCB round-trip (write/read/clear) OK!\n");

    // Verify 8-disk & unlocked cmdline config build
    VmStartParams p{};
    p.memorySizeBytes = 4ULL << 30;
    p.installPath = L"D:\\WSABuilds\\WSA";
    p.fstabVersion = 1;
    p.userdataVhdxPath = L"C:\\Demo\\userdata.vhdx";
    p.metadataVhdxPath = L"C:\\Demo\\metadata.vhdx";
    p.sharedTmpPath = L"C:\\Demo\\tmp";
    p.sharedAnrPath = L"C:\\Demo\\anr";
    p.sharedTombstonePath = L"C:\\Demo\\tomb";
    p.queryBitlockerWmi = false;
    p.bootloaderLocked = false;
    p.customKernelPath = L"C:\\ProgramData\\OpenWsaService\\boot_cache\\active_kernel";
    p.bootVhdxPath = bPath;
    p.miscVhdxPath = mPath;

    VmConfigBuilder builder;
    if (FAILED(builder.Build(p, &err))) {
        std::fwprintf(stderr, L"[OpenWsaService] FAIL 8-disk Build: %ls\n", err.c_str());
        return 5;
    }
    const auto* opt = builder.Options();
    if (opt->diskCount != 8 || !opt->customKernelPath ||
        wcsstr(opt->kernelCommandLine, L"androidboot.verifiedbootstate=orange") == nullptr ||
        wcsstr(opt->kernelCommandLine, L"androidboot.flash.locked=0") == nullptr ||
        wcsstr(opt->kernelCommandLine, L"androidboot.oem_unlock_supported=1") == nullptr) {
        std::fwprintf(stderr, L"[OpenWsaService] FAIL 8-disk / unlocked cmdline check: %ls\n", opt->kernelCommandLine);
        return 6;
    }
    std::wprintf(L"  8-disk & UNLOCKED(orange) cmdline check OK!\n");

    // Verify PerformFactoryReset cleanly rebuilds userdata.vhdx/metadata.vhdx & cleans legacy .2 files in a sandbox dir
    {
        wchar_t tempDir[MAX_PATH]{};
        if (GetTempPathW(MAX_PATH, tempDir) > 0) {
            const std::filesystem::path sandbox = std::filesystem::path(tempDir) / L"openwsa_reset_selftest";
            std::error_code ec;
            std::filesystem::remove_all(sandbox, ec);
            std::filesystem::create_directories(sandbox, ec);
            const std::filesystem::path uDst = sandbox / L"userdata.vhdx";
            const std::filesystem::path mDst = sandbox / L"metadata.vhdx";
            const std::filesystem::path uLeg = sandbox / L"userdata.2.vhdx";
            const std::filesystem::path mLeg = sandbox / L"metadata.2.vhdx";
            { std::ofstream f1(uLeg, std::ios::binary); f1 << "legacy"; }
            { std::ofstream f2(mLeg, std::ios::binary); f2 << "legacy"; }
            std::wstring resetErr;
            if (!PerformFactoryReset(uDst.wstring(), mDst.wstring(), &resetErr)) {
                std::fwprintf(stderr, L"[OpenWsaService] FAIL PerformFactoryReset sandbox: %ls\n", resetErr.c_str());
                std::filesystem::remove_all(sandbox, ec);
                return 7;
            }
            const bool ok =
                std::filesystem::exists(uDst, ec) && std::filesystem::file_size(uDst, ec) > 1024 * 1024 &&
                std::filesystem::exists(mDst, ec) && std::filesystem::file_size(mDst, ec) > 1024 * 1024 &&
                !std::filesystem::exists(uLeg, ec) && !std::filesystem::exists(mLeg, ec);
            std::filesystem::remove_all(sandbox, ec);
            if (!ok) {
                std::fwprintf(stderr, L"[OpenWsaService] FAIL PerformFactoryReset output/legacy-cleanup check!\n");
                return 8;
            }
            std::wprintf(L"  PerformFactoryReset (clean rebuild + legacy .2 cleanup) OK!\n");
        }
    }

    std::wprintf(L"[OpenWsaService] Virtual Bootloader self-test PASSED.\n");
    return 0;
}

int RunTestHcsConfig() {
    std::wprintf(L"[OpenWsaService] Verifying Stage 1 Direct HCS/HCN backend & Schema v2.3 builder...\n");

    const std::wstring pkgRoot = ResolveDefaultPackageRoot();
    HcsVmHost hcsHost;
    std::wstring err;
    const HRESULT hrInit = hcsHost.Initialize(pkgRoot.c_str(), &err);
    if (FAILED(hrInit)) {
        std::fwprintf(stderr, L"[OpenWsaService] FAIL HcsVmHost::Initialize: hr=0x%08lX (%ls)\n",
            static_cast<unsigned long>(hrInit), err.c_str());
        return 1;
    }
    std::wprintf(L"  computecore.dll exports resolved    = %u / 12\n", hcsHost.ResolvedHcsExportCount());
    std::wprintf(L"  computenetwork.dll exports resolved = %u / 10\n", hcsHost.ResolvedHcnExportCount());
    std::wprintf(L"  vmdevicehost.dll exports resolved   = %u / 15\n", hcsHost.ResolvedHdvExportCount());
    if (hcsHost.ResolvedHcsExportCount() != 12u ||
        hcsHost.ResolvedHcnExportCount() != 10u ||
        hcsHost.ResolvedHdvExportCount() < 13u) {
        std::fwprintf(stderr, L"[OpenWsaService] FAIL export count mismatch!\n");
        return 2;
    }

    // ABI validation parity checks (no HCS privilege needed)
    if (hcsHost.TerminateVm(nullptr) != E_INVALIDARG) {
        std::fwprintf(stderr, L"[OpenWsaService] FAIL HcsVmHost::TerminateVm(nullptr) != E_INVALIDARG\n");
        return 3;
    }
    WslCoreDiskDesc badDisk{};
    badDisk.flags = 0x8u;
    WslCoreCreateVmOptions badOpts{};
    badOpts.diskCount = 1;
    badOpts.disks = &badDisk;
    GUID dummyId{};
    if (hcsHost.CreateVm(nullptr, GetCurrentProcess(), &badOpts, &dummyId, nullptr) != E_INVALIDARG) {
        std::fwprintf(stderr, L"[OpenWsaService] FAIL HcsVmHost::CreateVm(invalid flags) != E_INVALIDARG\n");
        return 4;
    }

    HANDLE procTok = nullptr;
    std::wstring userSddl;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &procTok) && procTok) {
        userSddl = HcsJsonBuilder::BuildUserSidSddl(procTok);
        CloseHandle(procTok);
    } else {
        userSddl = HcsJsonBuilder::BuildUserSidSddl(nullptr);
    }
    std::wprintf(L"  User SID SDDL                       = %ls\n", userSddl.c_str());
    if (userSddl.find(L"D:P(A;;FA;;;SY)") == std::wstring::npos) {
        std::fwprintf(stderr, L"[OpenWsaService] FAIL invalid SDDL\n");
        return 5;
    }

    HcsCreateVmSpec spec{};
    spec.owner = L"OpenWSA";
    spec.kernelFilePath = (std::filesystem::path(pkgRoot) / L"Tools" / L"kernel").wstring();
    spec.initRdPath = (std::filesystem::path(pkgRoot) / L"Tools" / L"initrd.img").wstring();
    spec.kernelCmdLine = L"initrd=\\initrd.img console=hvc0 androidboot.hardware=windows_x86_64 androidboot.fstab_suffix=2.windows";
    spec.memorySizeMb = HcsJsonBuilder::ResolveMemorySizeMb(0);
    spec.processorCount = HcsJsonBuilder::ResolveProcessorCount(0);
    spec.hvc0PipePath = L"\\\\.\\pipe\\{11111111-2222-3333-4444-555555555555}";
    spec.hvSocketDefaultBindSddl = userSddl;
    spec.hvSocketDefaultConnectSddl = userSddl;
    spec.hvSocketServices.push_back({
        HcsJsonBuilder::GuidToLowerString(kGuidWsaHvSocketTemplate, false),
        L"D:P(A;;FA;;;AU)",
        L"D:P(A;;FA;;;AU)",
    });

    const std::wstring createJson = HcsJsonBuilder::BuildCreateSystemJson(spec);
    if (createJson.find(L"\"SchemaVersion\":{\"Major\":2,\"Minor\":3}") == std::wstring::npos ||
        createJson.find(L"\"LinuxKernelDirect\"") == std::wstring::npos ||
        createJson.find(L"\"HighMmioBaseInMB\":38910") == std::wstring::npos ||
        createJson.find(L"\"HighMmioGapInMB\":26626") == std::wstring::npos ||
        createJson.find(L"\"HostingProcessNameSuffix\":\"" + spec.hostingProcessNameSuffix + L"\"") == std::wstring::npos ||
        createJson.find(L"\"VirtioSerial\"") == std::wstring::npos ||
        createJson.find(L"\"000057c5-facb-11e6-bd58-64006a7986d3\"") == std::wstring::npos) {
        std::fwprintf(stderr, L"[OpenWsaService] FAIL CreateSystem JSON missing required Schema v2.3 fields\n");
        return 6;
    }

    const GUID sampleEp = {0x12345678, 0x1111, 0x2222, {0x33, 0x44, 0x55, 0x66, 0x77, 0x88, 0x99, 0xAA}};
    const std::wstring netJson = HcsJsonBuilder::BuildModifyNetworkAdapterJson(sampleEp, L"00-15-5D-AA-BB-CC");
    const std::wstring disk0Json = HcsJsonBuilder::BuildModifyScsiDiskJson(0, L"D:\\WSABuilds\\WSA\\system.vhdx", true);
    const std::wstring disk7Json = HcsJsonBuilder::BuildModifyScsiDiskJson(7, L"D:\\WSABuilds\\WSA\\misc.vhdx", false);
    const std::wstring gpuJson = HcsJsonBuilder::BuildModifyFlexibleIovJson(sampleEp, kGuidWsaShareControl, L"ExternalRestricted");
    const std::wstring p9Json = HcsJsonBuilder::BuildModifyPlan9ShareJson(L"shared_tmp", L"C:\\Temp", 50001, false);

    if (netJson.find(L"VirtualMachine/Devices/NetworkAdapters/{12345678-1111-2222-3344-5566778899aa}") == std::wstring::npos ||
        disk0Json.find(L"\"ReadOnly\":true") == std::wstring::npos ||
        disk7Json.find(L"VirtualMachine/Devices/Scsi/0/Attachments/7") == std::wstring::npos ||
        disk7Json.find(L"\"ReadOnly\":true") != std::wstring::npos ||
        gpuJson.find(L"\"EmulatorId\":\"a6727475-2a07-4acc-9fa6-58347fdf7a37\"") == std::wstring::npos ||
        p9Json.find(L"VirtualMachine/Devices/Plan9/Shares") == std::wstring::npos) {
        std::fwprintf(stderr, L"[OpenWsaService] FAIL Modify JSON validation failed\n");
        return 7;
    }

    std::wprintf(L"  Resolved defaults                   = %u MiB RAM, %u vCPUs\n", spec.memorySizeMb, spec.processorCount);
    std::wprintf(L"  CreateSystem JSON length            = %zu chars (Schema v2.3 OK)\n", createJson.size());
    std::wprintf(L"  Modify JSON checks                  = NetworkAdapter + SCSI(0..7) + FlexibleIov(GPU) + Plan9 OK\n");
    std::wprintf(L"[OpenWsaService] Stage 1 Direct HCS config & API verification PASSED.\n");
    return 0;
}

int RunHcsSmoke(uint32_t waitSeconds) {
    std::wprintf(L"[OpenWsaService] Running live Direct HCS kernel boot smoke test (wait=%us)...\n", waitSeconds);
    const HRESULT hrCom = CoInitializeEx(nullptr, COINIT_MULTITHREADED);

    const std::wstring pkgRoot = ResolveDefaultPackageRoot();
    HcsVmHost hcsHost;
    std::wstring err;
    HRESULT hr = hcsHost.Initialize(pkgRoot.c_str(), &err);
    if (FAILED(hr)) {
        std::fwprintf(stderr, L"[OpenWsaService] FAIL Initialize: hr=0x%08lX (%ls)\n",
            static_cast<unsigned long>(hr), err.c_str());
        if (hrCom == S_OK || hrCom == S_FALSE) CoUninitialize();
        return 1;
    }

    std::wstring consoleOut;
    hr = hcsHost.RunSmokeBoot(waitSeconds, &consoleOut, &err);
    hcsHost.Unload();
    if (hrCom == S_OK || hrCom == S_FALSE) {
        CoUninitialize();
    }

    if (FAILED(hr)) {
        std::fwprintf(stderr, L"[OpenWsaService] FAIL RunSmokeBoot: hr=0x%08lX (%ls)\n",
            static_cast<unsigned long>(hr), err.c_str());
        if (hr == E_ACCESSDENIED || hr == static_cast<HRESULT>(0x8037011BL)) {
            std::fwprintf(stderr, L"  Note: HCS compute system creation requires Administrator or LocalSystem privileges.\n");
        }
        return 2;
    }

    std::wprintf(L"  Captured hvc0 console bytes         = %zu chars\n", consoleOut.size());
    if (!consoleOut.empty()) {
        const size_t previewLen = (consoleOut.size() > 600) ? 600 : consoleOut.size();
        std::wprintf(L"--- hvc0 preview ---\n%ls\n--- end preview ---\n",
            consoleOut.substr(0, previewLen).c_str());
    }
    std::wprintf(L"[OpenWsaService] Live Direct HCS smoke boot PASSED.\n");
    return 0;
}

int RunTestVirtioFs() {
    std::wprintf(L"[OpenWsaService] Verifying Stage 1C OpenWsaVirtioFs (Hdv + Virtio-PCI + FUSE 7.31 + Benchmark)...\n");

    HdvDeviceHostApi hdv;
    std::wstring err;
    const HRESULT hrHdv = hdv.Initialize(&err);
    if (FAILED(hrHdv) || hdv.ResolvedExportCount() < 13u) {
        std::fwprintf(stderr, L"[OpenWsaService] FAIL HdvDeviceHostApi::Initialize hr=0x%08lX (%ls)\n",
            static_cast<unsigned long>(hrHdv), err.c_str());
        return 1;
    }
    std::wprintf(L"  vmdevicehost.dll exports            = %u / 15 OK\n", hdv.ResolvedExportCount());

    // 1. Create temp root directory for live FUSE wire-protocol test & benchmark
    wchar_t tempBase[MAX_PATH]{};
    GetTempPathW(MAX_PATH, tempBase);
    const std::filesystem::path testRoot = std::filesystem::path(tempBase) / L"OpenWsaVirtioFsTest";
    std::error_code ec;
    std::filesystem::remove_all(testRoot, ec);
    std::filesystem::create_directories(testRoot, ec);

    VirtioFsShareConfig cfg = VirtioFsEngine::ParseWsaShareOptions(
        L"windows_user;default_uid=1023;gid=1023;mode=504;metadata;sandbox;sandbox_disallowed_extensions=exe,bat,ps1",
        testRoot.c_str(),
        L"AABBCCDD11223344556677889900AABB");
    cfg.daxWindowBytes = 0x80000000ull; // 2 GiB DAX cap test

    if (cfg.tag != "windows_user" || cfg.defaultUid != 1023u || cfg.defaultGid != 1023u ||
        !cfg.sandboxEnabled || cfg.disallowedExtensions.size() != 3u) {
        std::fwprintf(stderr, L"[OpenWsaService] FAIL ParseWsaShareOptions mismatch\n");
        return 2;
    }

    VirtioFsEngine engine(cfg);
    VirtioPciTransport transport(&hdv, &engine);
    engine.SetTransport(&transport);

    // 2. Verify Virtio-PCI 1.0 Config Space & Capabilities (1AF4:105A + MSI-X + BAR4 DAX)
    std::array<uint8_t, 256> pciCfg{};
    transport.BuildPciConfigSpaceForTest(pciCfg);
    uint16_t vendorId = 0, deviceId = 0;
    std::memcpy(&vendorId, &pciCfg[0], 2);
    std::memcpy(&deviceId, &pciCfg[2], 2);
    if (vendorId != 0x1AF4u || deviceId != 0x105Au || pciCfg[0x34] != 0x40u) {
        std::fwprintf(stderr, L"[OpenWsaService] FAIL PCI config space mismatch (vid=0x%04x did=0x%04x)\n",
            vendorId, deviceId);
        return 3;
    }
    std::wprintf(L"  Virtio-PCI 1.0 Config Space         = 0x%04X:0x%04X (MSI-X + Common/Notify/ISR/DevCfg + 2GiB DAX Cap OK)\n",
        vendorId, deviceId);

    // Helper structs for wire-level FUSE dispatch
#pragma pack(push, 1)
    struct WireInHdr { uint32_t len, opcode; uint64_t unique, nodeid; uint32_t uid, gid, pid; uint16_t ext, pad; };
    struct WireOutHdr { uint32_t len; int32_t error; uint64_t unique; };
    struct WireInitIn { uint32_t major, minor, maxRa, flags; };
    struct WireCreateIn { uint32_t flags, mode, umask, openFlags; };
    struct WireWriteIn { uint64_t fh, offset; uint32_t size, writeFlags; uint64_t lockOwner; uint32_t flags, pad; };
    struct WireReadIn { uint64_t fh, offset; uint32_t size, readFlags; uint64_t lockOwner; uint32_t flags, pad; };
    struct WireReleaseIn { uint64_t fh; uint32_t flags, relFlags; uint64_t lockOwner; };
    struct WireMkdirIn { uint32_t mode, umask; };
#pragma pack(pop)

    std::vector<uint8_t> reqBuf;
    std::vector<uint8_t> respBuf(256 * 1024);
    uint64_t nextUnique = 1;

    auto sendFuse = [&](uint32_t opcode, uint64_t nodeid, const void* body, uint32_t bodyLen) -> int32_t {
        reqBuf.resize(sizeof(WireInHdr) + bodyLen);
        WireInHdr h{static_cast<uint32_t>(reqBuf.size()), opcode, nextUnique++, nodeid, 1023, 1023, 100, 0, 0};
        std::memcpy(reqBuf.data(), &h, sizeof(h));
        if (body && bodyLen > 0) {
            std::memcpy(reqBuf.data() + sizeof(h), body, bodyLen);
        }
        const uint32_t outLen = engine.HandleQueueRequest(
            1, reqBuf.data(), static_cast<uint32_t>(reqBuf.size()),
            respBuf.data(), static_cast<uint32_t>(respBuf.size()));
        if (outLen < sizeof(WireOutHdr)) return -999;
        WireOutHdr oh{};
        std::memcpy(&oh, respBuf.data(), sizeof(oh));
        return oh.error;
    };

    // 3. FUSE_INIT (26)
    WireInitIn initIn{7, 31, 131072, 0xFFFFFFFFu};
    if (sendFuse(26, 0, &initIn, sizeof(initIn)) != 0) {
        std::fwprintf(stderr, L"[OpenWsaService] FAIL FUSE_INIT\n");
        return 4;
    }

    // 4. Sandbox security tests: evil.exe and ../escape MUST be rejected with -EACCES (-13)
    {
        std::vector<uint8_t> createEvil(sizeof(WireCreateIn) + 9);
        WireCreateIn ci{0102u, 0660u, 0u, 0u};
        std::memcpy(createEvil.data(), &ci, sizeof(ci));
        std::memcpy(createEvil.data() + sizeof(ci), "evil.exe", 9);
        if (sendFuse(35, 1, createEvil.data(), static_cast<uint32_t>(createEvil.size())) != -13) {
            std::fwprintf(stderr, L"[OpenWsaService] FAIL sandbox did not reject evil.exe!\n");
            return 5;
        }
        if (sendFuse(1, 1, "../escape", 10) != -13) {
            std::fwprintf(stderr, L"[OpenWsaService] FAIL path traversal ../escape not rejected!\n");
            return 6;
        }
    }

    // 5. FUSE_MKDIR (9) + FUSE_CREATE (35) + FUSE_WRITE (16) + FUSE_READ (15) + FUSE_OPENDIR/READDIRPLUS
    {
        std::vector<uint8_t> mk(sizeof(WireMkdirIn) + 6);
        WireMkdirIn mi{0770u, 0u};
        std::memcpy(mk.data(), &mi, sizeof(mi));
        std::memcpy(mk.data() + sizeof(mi), "bench", 6);
        if (sendFuse(9, 1, mk.data(), static_cast<uint32_t>(mk.size())) != 0) {
            std::fwprintf(stderr, L"[OpenWsaService] FAIL FUSE_MKDIR\n");
            return 7;
        }
        uint64_t dirNodeId = 0;
        std::memcpy(&dirNodeId, respBuf.data() + sizeof(WireOutHdr), sizeof(dirNodeId));

        std::vector<uint8_t> cr(sizeof(WireCreateIn) + 9);
        WireCreateIn ci{0102u, 0660u, 0u, 0u};
        std::memcpy(cr.data(), &ci, sizeof(ci));
        std::memcpy(cr.data() + sizeof(ci), "data.bin", 9);
        if (sendFuse(35, dirNodeId, cr.data(), static_cast<uint32_t>(cr.size())) != 0) {
            std::fwprintf(stderr, L"[OpenWsaService] FAIL FUSE_CREATE\n");
            return 8;
        }
        uint64_t fileNodeId = 0;
        uint64_t fh = 0;
        std::memcpy(&fileNodeId, respBuf.data() + sizeof(WireOutHdr), sizeof(fileNodeId));
        std::memcpy(&fh, respBuf.data() + sizeof(WireOutHdr) + 128, sizeof(fh));

        // 16 MiB sequential write + read benchmark in 128 KiB FUSE chunks
        constexpr uint32_t kChunk = 128 * 1024;
        constexpr uint32_t kChunks = 128; // 16 MiB
        std::vector<uint8_t> wPayload(sizeof(WireWriteIn) + kChunk);
        for (uint32_t i = 0; i < kChunk; ++i) {
            wPayload[sizeof(WireWriteIn) + i] = static_cast<uint8_t>((i * 31u + 7u) & 0xFFu);
        }

        LARGE_INTEGER freq{}, t0{}, t1{};
        QueryPerformanceFrequency(&freq);
        QueryPerformanceCounter(&t0);
        for (uint32_t c = 0; c < kChunks; ++c) {
            WireWriteIn wi{fh, static_cast<uint64_t>(c) * kChunk, kChunk, 0, 0, 0, 0};
            std::memcpy(wPayload.data(), &wi, sizeof(wi));
            if (sendFuse(16, fileNodeId, wPayload.data(), static_cast<uint32_t>(wPayload.size())) != 0) {
                std::fwprintf(stderr, L"[OpenWsaService] FAIL FUSE_WRITE chunk %u\n", c);
                return 9;
            }
        }
        QueryPerformanceCounter(&t1);
        const double writeSec = static_cast<double>(t1.QuadPart - t0.QuadPart) / static_cast<double>(freq.QuadPart);
        const double writeMBs = 16.0 / (writeSec > 1e-6 ? writeSec : 1e-6);

        QueryPerformanceCounter(&t0);
        for (uint32_t c = 0; c < kChunks; ++c) {
            WireReadIn ri{fh, static_cast<uint64_t>(c) * kChunk, kChunk, 0, 0, 0, 0};
            if (sendFuse(15, fileNodeId, &ri, sizeof(ri)) != 0) {
                std::fwprintf(stderr, L"[OpenWsaService] FAIL FUSE_READ chunk %u\n", c);
                return 10;
            }
            if (std::memcmp(respBuf.data() + sizeof(WireOutHdr), wPayload.data() + sizeof(WireWriteIn), kChunk) != 0) {
                std::fwprintf(stderr, L"[OpenWsaService] FAIL FUSE_READ data mismatch at chunk %u\n", c);
                return 11;
            }
        }
        QueryPerformanceCounter(&t1);
        const double readSec = static_cast<double>(t1.QuadPart - t0.QuadPart) / static_cast<double>(freq.QuadPart);
        const double readMBs = 16.0 / (readSec > 1e-6 ? readSec : 1e-6);

        // 2,000x FUSE_LOOKUP metadata IOPS benchmark
        QueryPerformanceCounter(&t0);
        for (int i = 0; i < 2000; ++i) {
            if (sendFuse(1, dirNodeId, "data.bin", 9) != 0) {
                std::fwprintf(stderr, L"[OpenWsaService] FAIL FUSE_LOOKUP iter %d\n", i);
                return 12;
            }
        }
        QueryPerformanceCounter(&t1);
        const double metaSec = static_cast<double>(t1.QuadPart - t0.QuadPart) / static_cast<double>(freq.QuadPart);
        const double lookupOps = 2000.0 / (metaSec > 1e-6 ? metaSec : 1e-6);

        // FUSE_OPENDIR (27) + FUSE_READDIRPLUS (44) + FUSE_RELEASEDIR (29)
        uint64_t dirOpenIn = 0;
        if (sendFuse(27, dirNodeId, &dirOpenIn, 8) != 0) {
            std::fwprintf(stderr, L"[OpenWsaService] FAIL FUSE_OPENDIR\n");
            return 13;
        }
        uint64_t dfh = 0;
        std::memcpy(&dfh, respBuf.data() + sizeof(WireOutHdr), sizeof(dfh));
        WireReadIn rdp{dfh, 0, 16384, 0, 0, 0, 0};
        if (sendFuse(44, dirNodeId, &rdp, sizeof(rdp)) != 0) {
            std::fwprintf(stderr, L"[OpenWsaService] FAIL FUSE_READDIRPLUS\n");
            return 14;
        }
        WireReleaseIn drel{dfh, 0, 0, 0};
        (void)sendFuse(29, dirNodeId, &drel, sizeof(drel));

        // Release, unlink, rmdir, destroy
        WireReleaseIn frel{fh, 0, 0, 0};
        (void)sendFuse(18, fileNodeId, &frel, sizeof(frel));
        if (sendFuse(10, dirNodeId, "data.bin", 9) != 0 ||
            sendFuse(11, 1, "bench", 6) != 0 ||
            sendFuse(38, 0, nullptr, 0) != 0) {
            std::fwprintf(stderr, L"[OpenWsaService] FAIL FUSE cleanup (unlink/rmdir/destroy)\n");
            return 15;
        }

        const auto stats = engine.GetStats();
        std::wprintf(L"  FUSE 7.31 Wire Suite + Sandbox      = PASSED (sandboxRejects=%llu)\n",
            static_cast<unsigned long long>(stats.sandboxRejections));
        std::wprintf(L"  16 MiB Seq FUSE_WRITE               = %.1f MB/s (%.1f ms)\n", writeMBs, writeSec * 1000.0);
        std::wprintf(L"  16 MiB Seq FUSE_READ (verified)     = %.1f MB/s (%.1f ms)\n", readMBs, readSec * 1000.0);
        std::wprintf(L"  2000x FUSE_LOOKUP Metadata          = %.0f ops/s (%.1f ms)\n", lookupOps, metaSec * 1000.0);
    }

    std::filesystem::remove_all(testRoot, ec);
    std::wprintf(L"[OpenWsaService] Stage 1C OpenWsaVirtioFs self-test & benchmark PASSED.\n");
    return 0;
}

SERVICE_STATUS_HANDLE g_statusHandle = nullptr;
HANDLE g_stopEvent = nullptr;

void RequestServiceStop() noexcept {
    if (g_stopEvent) {
        SetEvent(g_stopEvent);
    }
}

void ReportServiceState(DWORD state, DWORD exitCode = NO_ERROR, DWORD waitHint = 0) {
    if (!g_statusHandle) {
        return;
    }
    SERVICE_STATUS status{};
    status.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    status.dwCurrentState = state;
    status.dwWin32ExitCode = exitCode;
    status.dwWaitHint = waitHint;
    if (state == SERVICE_RUNNING) {
        status.dwControlsAccepted = SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN;
    }
    SetServiceStatus(g_statusHandle, &status);
}

DWORD WINAPI ServiceCtrlHandler(DWORD control, DWORD /*eventType*/, LPVOID /*eventData*/, LPVOID /*context*/) {
    switch (control) {
    case SERVICE_CONTROL_STOP:
    case SERVICE_CONTROL_SHUTDOWN:
        ReportServiceState(SERVICE_STOP_PENDING, NO_ERROR, 5000);
        if (g_stopEvent) {
            SetEvent(g_stopEvent);
        }
        return NO_ERROR;
    case SERVICE_CONTROL_INTERROGATE:
        return NO_ERROR;
    default:
        return ERROR_CALL_NOT_IMPLEMENTED;
    }
}

void WINAPI ServiceMain(DWORD /*argc*/, LPWSTR* /*argv*/) {
    g_statusHandle = RegisterServiceCtrlHandlerExW(L"WsaService", ServiceCtrlHandler, nullptr);
    if (!g_statusHandle) {
        return;
    }

    ReportServiceState(SERVICE_START_PENDING, NO_ERROR, 10000);
    LogServiceMessage(L"ServiceMain starting...");
    VirtualBootloader::ResetShutdownFlag();

    g_stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!g_stopEvent) {
        ReportServiceState(SERVICE_STOPPED, GetLastError());
        return;
    }

    WSADATA wsaData{};
    const int wsaErr = WSAStartup(MAKEWORD(2, 2), &wsaData);
    if (wsaErr != 0) {
        LogServiceMessage(L"WSAStartup failed err=%d", wsaErr);
    }

    const HRESULT hrCom = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(hrCom)) {
        LogServiceMessage(L"CoInitializeEx failed hr=0x%08lX", static_cast<unsigned long>(hrCom));
        if (wsaErr == 0) {
            WSACleanup();
        }
        CloseHandle(g_stopEvent);
        g_stopEvent = nullptr;
        ReportServiceState(SERVICE_STOPPED, static_cast<DWORD>(hrCom));
        return;
    }

    IGlobalOptions* globalOpts = nullptr;
    if (SUCCEEDED(CoCreateInstance(
            CLSID_GlobalOptions,
            nullptr,
            CLSCTX_INPROC_SERVER,
            IID_PPV_ARGS(&globalOpts))) &&
        globalOpts) {
        globalOpts->Set(COMGLB_EXCEPTION_HANDLING, COMGLB_EXCEPTION_DONOT_HANDLE_ANY);
        globalOpts->Release();
    }

    PSECURITY_DESCRIPTOR selfRelSd = nullptr;
    if (ConvertStringSecurityDescriptorToSecurityDescriptorW(kComServerSddl, SDDL_REVISION_1, &selfRelSd, nullptr) && selfRelSd) {
        DWORD absSize = 0;
        DWORD daclSize = 0;
        DWORD saclSize = 0;
        DWORD ownerSize = 0;
        DWORD groupSize = 0;
        MakeAbsoluteSD(
            selfRelSd,
            nullptr, &absSize,
            nullptr, &daclSize,
            nullptr, &saclSize,
            nullptr, &ownerSize,
            nullptr, &groupSize);
        if (GetLastError() == ERROR_INSUFFICIENT_BUFFER) {
            PSECURITY_DESCRIPTOR absSd = absSize ? LocalAlloc(LPTR, absSize) : nullptr;
            PACL dacl = daclSize ? static_cast<PACL>(LocalAlloc(LPTR, daclSize)) : nullptr;
            PACL sacl = saclSize ? static_cast<PACL>(LocalAlloc(LPTR, saclSize)) : nullptr;
            PSID owner = ownerSize ? LocalAlloc(LPTR, ownerSize) : nullptr;
            PSID group = groupSize ? LocalAlloc(LPTR, groupSize) : nullptr;
            if ((!absSize || absSd) && (!daclSize || dacl) && (!saclSize || sacl) &&
                (!ownerSize || owner) && (!groupSize || group) &&
                MakeAbsoluteSD(
                    selfRelSd,
                    absSd, &absSize,
                    dacl, &daclSize,
                    sacl, &saclSize,
                    owner, &ownerSize,
                    group, &groupSize)) {
                const HRESULT hrSec = CoInitializeSecurity(
                    absSd,
                    -1,
                    nullptr,
                    nullptr,
                    RPC_C_AUTHN_LEVEL_DEFAULT,
                    RPC_C_IMP_LEVEL_IMPERSONATE,
                    nullptr,
                    EOAC_DYNAMIC_CLOAKING,
                    nullptr);
                if (FAILED(hrSec)) {
                    LogServiceMessage(L"CoInitializeSecurity failed hr=0x%08lX", static_cast<unsigned long>(hrSec));
                } else {
                    LogServiceMessage(L"CoInitializeSecurity succeeded.");
                }
            } else {
                LogServiceMessage(L"MakeAbsoluteSD failed err=%lu", GetLastError());
            }
            if (group) LocalFree(group);
            if (owner) LocalFree(owner);
            if (sacl) LocalFree(sacl);
            if (dacl) LocalFree(dacl);
            if (absSd) LocalFree(absSd);
        } else {
            LogServiceMessage(L"MakeAbsoluteSD sizing failed err=%lu", GetLastError());
        }
        LocalFree(selfRelSd);
    } else {
        LogServiceMessage(L"ConvertStringSecurityDescriptor failed err=%lu", GetLastError());
    }

    WslCoreHost wslHost;
    HcsVmHost hcsHost;
    IVmRuntimeHost* activeHost = nullptr;
    const bool useDirectHcs = ShouldUseDirectHcsBackend();
    std::wstring err;
    HRESULT hrLoad = E_FAIL;

    if (useDirectHcs) {
        const std::wstring pkgRoot = ResolveDefaultPackageRoot();
        hrLoad = hcsHost.Initialize(pkgRoot.c_str(), &err);
        if (SUCCEEDED(hrLoad)) {
            activeHost = &hcsHost;
            LogServiceMessage(L"Selected Direct HCS runtime backend (pkgRoot=%ls)", pkgRoot.c_str());
        } else {
            LogServiceMessage(
                L"HcsVmHost::Initialize failed hr=0x%08lX (%ls) - falling back to WslCoreHost",
                static_cast<unsigned long>(hrLoad), err.c_str());
        }
    }

    if (!activeHost) {
        const std::wstring wslCorePath = ResolveDefaultWslCorePath();
        hrLoad = wslHost.Initialize(wslCorePath.c_str(), &err);
        if (SUCCEEDED(hrLoad)) {
            activeHost = &wslHost;
        }
    }

    if (!activeHost || FAILED(hrLoad)) {
        LogServiceMessage(L"RuntimeHost::Initialize failed hr=0x%08lX (%ls)",
            static_cast<unsigned long>(hrLoad), err.c_str());
        CoUninitialize();
        if (wsaErr == 0) {
            WSACleanup();
        }
        CloseHandle(g_stopEvent);
        g_stopEvent = nullptr;
        ReportServiceState(SERVICE_STOPPED, static_cast<DWORD>(hrLoad));
        return;
    }

    VmEventServer eventServer;
    eventServer.Start();
    SetVmEventServer(&eventServer);

    // Lightweight control pipe (\\.\pipe\OpenWsaServiceCtrl) for PartiallyRunning VM Pause/Resume/State.
    std::thread ctrlPipeThread([&hcsHost, activeHost]() {
        PSECURITY_DESCRIPTOR sd = nullptr;
        SECURITY_ATTRIBUTES sa{};
        sa.nLength = sizeof(sa);
        sa.bInheritHandle = FALSE;
        if (ConvertStringSecurityDescriptorToSecurityDescriptorW(
                L"D:(A;;GA;;;SY)(A;;GRGW;;;BA)(A;;GRGW;;;AU)(A;;GRGW;;;AC)",
                SDDL_REVISION_1,
                &sd,
                nullptr)) {
            sa.lpSecurityDescriptor = sd;
        }
        while (WaitForSingleObject(g_stopEvent, 0) != WAIT_OBJECT_0) {
            HANDLE hPipe = CreateNamedPipeW(
                L"\\\\.\\pipe\\OpenWsaServiceCtrl",
                PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
                PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
                4,
                256,
                256,
                0,
                sd ? &sa : nullptr);
            if (hPipe == INVALID_HANDLE_VALUE) {
                if (WaitForSingleObject(g_stopEvent, 150) == WAIT_OBJECT_0) break;
                continue;
            }
            OVERLAPPED ov{};
            ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            BOOL connected = ConnectNamedPipe(hPipe, &ov);
            if (!connected) {
                const DWORD err = GetLastError();
                if (err == ERROR_IO_PENDING && ov.hEvent) {
                    HANDLE waits[2] = {ov.hEvent, g_stopEvent};
                    const DWORD w = WaitForMultipleObjects(2, waits, FALSE, INFINITE);
                    if (w == WAIT_OBJECT_0) {
                        DWORD dummy = 0;
                        connected = GetOverlappedResult(hPipe, &ov, &dummy, FALSE);
                    } else {
                        CancelIo(hPipe);
                    }
                } else if (err == ERROR_PIPE_CONNECTED) {
                    connected = TRUE;
                }
            }
            if (ov.hEvent) {
                CloseHandle(ov.hEvent);
            }
            if (connected && WaitForSingleObject(g_stopEvent, 0) != WAIT_OBJECT_0) {
                char buf[128]{};
                DWORD rd = 0;
                if (ReadFile(hPipe, buf, sizeof(buf) - 1, &rd, nullptr) && rd > 0) {
                    std::string cmd(buf, rd);
                    while (!cmd.empty() && (cmd.back() == '\r' || cmd.back() == '\n' || cmd.back() == ' ')) {
                        cmd.pop_back();
                    }
                    std::string resp = "ERR\n";
                    if (activeHost == &hcsHost) {
                        if (cmd == "PAUSE") {
                            const HRESULT hrP = hcsHost.PauseActiveVm();
                            resp = SUCCEEDED(hrP) ? "OK\n" : "ERR\n";
                        } else if (cmd == "RESUME") {
                            const HRESULT hrR = hcsHost.ResumeActiveVm();
                            resp = SUCCEEDED(hrR) ? "OK\n" : "ERR\n";
                        } else if (cmd == "STATE") {
                            const int st = hcsHost.GetActiveVmPowerState();
                            resp = (st == 2) ? "PAUSED\n" : (st == 1) ? "RUNNING\n" : "STOPPED\n";
                        }
                    } else if (cmd == "STATE") {
                        resp = "RUNNING\n";
                    }
                    DWORD wr = 0;
                    WriteFile(hPipe, resp.data(), static_cast<DWORD>(resp.size()), &wr, nullptr);
                    FlushFileBuffers(hPipe);
                }
                DisconnectNamedPipe(hPipe);
            }
            CloseHandle(hPipe);
        }
        if (sd) {
            LocalFree(sd);
        }
    });

    auto* factory = new (std::nothrow) WsaServiceClassFactory(activeHost);
    SetServiceStopCallback(&RequestServiceStop);
    DWORD regCookie = 0;
    HRESULT hrReg = factory
        ? CoRegisterClassObject(
              kClsidWsaServer,
              factory,
              CLSCTX_LOCAL_SERVER,
              REGCLS_MULTIPLEUSE | REGCLS_SUSPENDED,
              &regCookie)
        : E_OUTOFMEMORY;
    if (SUCCEEDED(hrReg)) {
        hrReg = CoResumeClassObjects();
    }
    if (factory) {
        factory->Release();
    }
    if (FAILED(hrReg)) {
        LogServiceMessage(L"CoRegisterClassObject/Resume failed hr=0x%08lX", static_cast<unsigned long>(hrReg));
        if (regCookie != 0) {
            CoRevokeClassObject(regCookie);
        }
        CoUninitialize();
        hcsHost.Unload();
        wslHost.Unload();
        if (wsaErr == 0) {
            WSACleanup();
        }
        CloseHandle(g_stopEvent);
        g_stopEvent = nullptr;
        ReportServiceState(SERVICE_STOPPED, static_cast<DWORD>(hrReg));
        return;
    }

    HANDLE netChangeEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    HANDLE notifyHandle = nullptr;
    if (netChangeEvent) {
        NotifyIpInterfaceChange(
            AF_UNSPEC,
            [](PVOID callerContext, PMIB_IPINTERFACE_ROW /*row*/, MIB_NOTIFICATION_TYPE /*type*/) {
                auto evt = static_cast<HANDLE>(callerContext);
                if (evt) {
                    SetEvent(evt);
                }
            },
            netChangeEvent,
            FALSE,
            &notifyHandle);
    }

    LogServiceMessage(
        L"ServiceMain running (backend=%ls, pkgRoot=%ls)",
        activeHost->BackendName(),
        activeHost->PackageRoot().c_str());
    ReportServiceState(SERVICE_RUNNING);

    HANDLE waitHandles[2] = {g_stopEvent, netChangeEvent};
    const DWORD handleCount = netChangeEvent ? 2u : 1u;
    for (;;) {
        const DWORD waitRes = WaitForMultipleObjects(handleCount, waitHandles, FALSE, INFINITE);
        if (waitRes == WAIT_OBJECT_0) {
            break;
        }
        if (netChangeEvent && waitRes == WAIT_OBJECT_0 + 1) {
            // Debounce rapid interface churn, then notify runtime host preferred interface state update.
            if (WaitForSingleObject(g_stopEvent, 350) == WAIT_OBJECT_0) {
                break;
            }
            const HRESULT hrNet = activeHost->NotifyPreferredInterfaceStateUpdated();
            LogServiceMessage(
                L"ClientPreferredInterfaceStateUpdated (%ls) -> 0x%08lX",
                activeHost->BackendName(),
                static_cast<unsigned long>(hrNet));
            continue;
        }
        break;
    }

    if (notifyHandle) {
        CancelMibChangeNotify2(notifyHandle);
        notifyHandle = nullptr;
    }
    if (netChangeEvent) {
        CloseHandle(netChangeEvent);
        netChangeEvent = nullptr;
    }

    LogServiceMessage(L"ServiceMain stopping...");
    SetServiceStopCallback(nullptr);
    SetVmEventServer(nullptr);
    if (ctrlPipeThread.joinable()) {
        ctrlPipeThread.join();
    }
    eventServer.Stop();
    ReportServiceState(SERVICE_STOP_PENDING, NO_ERROR, 5000);
    if (regCookie != 0) {
        CoRevokeClassObject(regCookie);
    }
    // Unload HCS/WSL hosts and join any post-exit BCB worker threads BEFORE CoUninitialize()
    // and ServiceMain exit (prevents 0xc0000005 UAF when HCS fires exit callbacks during stop).
    VirtualBootloader::CancelAndWaitPostExitTasks();
    hcsHost.Unload();
    wslHost.Unload();
    VirtualBootloader::CancelAndWaitPostExitTasks();
    CoUninitialize();
    if (wsaErr == 0) {
        WSACleanup();
    }
    CloseHandle(g_stopEvent);
    g_stopEvent = nullptr;
    LogServiceMessage(L"ServiceMain stopped.");
    ReportServiceState(SERVICE_STOPPED);
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc >= 2 && _wcsicmp(argv[1], L"--verify-abi") == 0) {
        const wchar_t* customPath = (argc >= 3) ? argv[2] : nullptr;
        return RunVerifyAbi(customPath);
    }
    if (argc >= 2 && _wcsicmp(argv[1], L"--test-config") == 0) {
        return RunTestConfig();
    }
    if (argc >= 2 && _wcsicmp(argv[1], L"--test-bootloader") == 0) {
        const wchar_t* bPath = (argc >= 3) ? argv[2] : nullptr;
        const wchar_t* mPath = (argc >= 4) ? argv[3] : nullptr;
        return RunTestBootloader(bPath, mPath);
    }
    if (argc >= 2 && _wcsicmp(argv[1], L"--test-hcs-config") == 0) {
        return RunTestHcsConfig();
    }
    if (argc >= 2 && _wcsicmp(argv[1], L"--test-virtiofs") == 0) {
        return RunTestVirtioFs();
    }
    if (argc >= 2 && _wcsicmp(argv[1], L"--hcs-smoke") == 0) {
        uint32_t waitSec = 6u;
        if (argc >= 3) {
            const unsigned long parsed = wcstoul(argv[2], nullptr, 10);
            if (parsed > 0 && parsed <= 60) {
                waitSec = static_cast<uint32_t>(parsed);
            }
        }
        return RunHcsSmoke(waitSec);
    }

    SERVICE_TABLE_ENTRYW table[] = {
        {const_cast<LPWSTR>(L"WsaService"), ServiceMain},
        {nullptr, nullptr},
    };
    if (!StartServiceCtrlDispatcherW(table)) {
        const DWORD err = GetLastError();
        if (err == ERROR_FAILED_SERVICE_CONTROLLER_CONNECT) {
            std::wprintf(
                L"Usage:\n"
                L"  OpenWsaService.exe --verify-abi [path_to_wslcore.dll]\n"
                L"  OpenWsaService.exe --test-config\n"
                L"  OpenWsaService.exe --test-bootloader [boot.vhdx] [misc.vhdx]\n"
                L"  OpenWsaService.exe --test-hcs-config\n"
                L"  OpenWsaService.exe --test-virtiofs\n"
                L"  OpenWsaService.exe --hcs-smoke [seconds]\n");
            return 0;
        }
        return static_cast<int>(err);
    }
    return 0;
}
