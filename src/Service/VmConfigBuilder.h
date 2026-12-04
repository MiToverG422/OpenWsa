#pragma once

#include "WslCoreAbi.h"

#include <cstdint>
#include <deque>
#include <string>
#include <vector>

namespace openwsa::service {

struct VmStartParams {
    uint64_t memorySizeBytes = 0;
    std::wstring installPath;
    uint32_t fstabVersion = 1;
    bool embeddedGsiPartitions = false;
    std::wstring userdataVhdxPath;
    std::wstring metadataVhdxPath;
    std::wstring displayName;
    bool optionalDiagnosticDataEnabled = false;
    bool saveOptionalDiagnosticData = false;
    bool localNetworkAccessEnabled = true;
    uint32_t lcdDensity = 240;
    std::wstring sharedTmpPath;
    std::wstring windowsUserPath;
    std::wstring sharedAnrPath;
    std::wstring sharedTombstonePath;
    bool kgdbEnabled = false;
    uint32_t kgdbPort = 0;
    bool kgdbWaitEnabled = false;
    WslCoreVmExitCallback exitCallback = nullptr;
    void* exitCallbackContext = nullptr;

    // Fixes upstream WSA boot race where scsi_mod.scan=async swaps sde/sdf (userdata/metadata).
    // Ignored (keeps async scan) only if HKLM\Software\Microsoft\WSA\ForceAsyncScsiScan == 1.
    bool omitAsyncScsiScan = true;
    bool queryBitlockerWmi = true;

    // M3 Virtual Bootloader & BL Lock parameters
    bool bootloaderLocked = true;
    bool oemUnlockSupported = true;
    std::wstring customKernelPath;
    std::wstring bootVhdxPath;
    std::wstring miscVhdxPath;
};

class VmConfigBuilder {
public:
    HRESULT Build(const VmStartParams& params, std::wstring* errorDetail = nullptr);

    [[nodiscard]] const WslCoreCreateVmOptions* Options() const noexcept { return &options_; }
    [[nodiscard]] const std::wstring& KernelCommandLine() const noexcept { return kernelCmdline_; }
    [[nodiscard]] const std::vector<WslCoreDiskDesc>& Disks() const noexcept { return disks_; }
    [[nodiscard]] const std::vector<WslCoreShareDesc>& Shares() const noexcept { return shares_; }
    [[nodiscard]] const std::vector<WslCoreFirewallRule>& FirewallRules() const noexcept { return firewallRules_; }

private:
    const wchar_t* InternString(std::wstring value);
    void AddPlan9Share(
        const GUID& instanceGuid,
        const wchar_t* tag,
        int uidGidMode,
        bool enableSandbox,
        const wchar_t* hostPath);

    std::deque<std::wstring> ownedStrings_;
    std::wstring kernelCmdline_;

    std::vector<WslCoreDiskDesc> disks_;
    std::vector<WslCoreEndpointDesc> endpoints_;
    std::vector<WslCoreCustomDeviceDesc> devices_;
    std::vector<WslCoreShareDesc> shares_;
    std::vector<WslCoreFirewallRule> firewallRules_;
    std::vector<const wchar_t*> loopbackAddresses_;
    std::vector<const wchar_t*> icmpv6Types_;
    std::vector<const wchar_t*> icmpv4Types_;

    GUID activeDeviceGuid_{};
    GUID firewallConfigGuid_{};
    WslCoreCreateVmOptions options_{};
};

} // namespace openwsa::service
