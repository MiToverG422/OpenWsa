#include "VirtualBootloader.h"
#include "WsaServiceCom.h"

#include <sddl.h>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <thread>
#include <vector>

namespace openwsa::service {

namespace {

std::atomic<bool> g_bcbShuttingDown{false};
std::mutex g_bcbThreadsMutex;
std::vector<std::thread> g_bcbThreads;

void GrantAuthenticatedUsersFullAccess(const std::wstring& path) {
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (ConvertStringSecurityDescriptorToSecurityDescriptorW(
            L"D:P(A;;FA;;;SY)(A;;FA;;;BA)(A;;FA;;;AU)", SDDL_REVISION_1, &sd, nullptr) && sd) {
        SetFileSecurityW(path.c_str(), DACL_SECURITY_INFORMATION, sd);
        LocalFree(sd);
    }
}

bool WriteBinaryFileAtomic(const std::wstring& path, const std::vector<uint8_t>& data) {
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(path).parent_path(), ec);
    const std::wstring tmp = path + L".tmp";
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out.is_open()) return false;
        out.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
        if (!out.good()) return false;
    }
    return MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != FALSE;
}

} // namespace

BootDecision VirtualBootloader::PrepareBoot(
    const std::wstring& packageRoot,
    const std::wstring& userdataVhdxPath,
    const std::wstring& metadataVhdxPath,
    const std::wstring& bootDiskDirectory) {
    using namespace openwsa::boot;

    BootDecision dec{};
    BootloaderState state{};
    const bool hadState = LoadBootloaderState(state);
    if (!hadState) {
        state.locked = true;
        state.oemUnlockAllowed = true;
    }

    const std::filesystem::path diskRoot = bootDiskDirectory.empty() ? packageRoot : bootDiskDirectory;
    const std::filesystem::path bootPath = diskRoot / L"boot.vhdx";
    const std::filesystem::path miscPath = diskRoot / L"misc.vhdx";

    const bool hasBoot = std::filesystem::exists(bootPath);
    const bool hasMisc = std::filesystem::exists(miscPath);

    // 1. Check explicit next_boot_mode or misc.vhdx AOSP BCB
    MiscBcb bcb{};
    if (hasMisc) {
        std::wstring bcbErr;
        if (ReadMiscBcbFromVhdx(miscPath.wstring(), bcb, &bcbErr)) {
            if (bcb.HasCommand()) {
                LogServiceMessage(L"[VirtualBootloader] Read misc.vhdx BCB command='%hs' recovery='%hs'",
                    bcb.command.c_str(), bcb.recovery.c_str());
            }
        } else {
            LogServiceMessage(L"[VirtualBootloader] ReadMiscBcb warning: %ls", bcbErr.c_str());
        }
    }

    if (bcb.IsWipeData()) {
        LogServiceMessage(L"[VirtualBootloader] Intercepted AOSP BCB --wipe_data -> launching visible Recovery auto-wipe");
        std::wstring uiErr;
        if (LaunchRecoveryUi(packageRoot, L"wipe-data", &uiErr)) {
            // Note: OpenWsaRecovery.exe clears misc.vhdx BCB itself ONLY AFTER PerformFactoryReset succeeds!
            dec.action = BootAction::LaunchRecovery;
            dec.bootloaderLocked = state.locked;
            dec.reason = L"Launching OpenWSA Recovery auto-wipe UI";
            return dec;
        }
        LogServiceMessage(L"[VirtualBootloader] LaunchRecoveryUi(wipe-data) fallback err=%ls -> running inline wipe", uiErr.c_str());
        std::wstring wipeErr;
        if (PerformFactoryReset(userdataVhdxPath, metadataVhdxPath, &wipeErr)) {
            std::wstring clearErr;
            ClearMiscBcbInVhdx(miscPath.wstring(), &clearErr);
            LogServiceMessage(L"[VirtualBootloader] Inline Factory Reset succeeded!");
        } else {
            LogServiceMessage(L"[VirtualBootloader] Inline Factory Reset failed: %ls", wipeErr.c_str());
        }
    } else if (bcb.IsRecovery() || state.nextBootMode == L"recovery") {
        if (hasMisc && bcb.HasCommand()) {
            ClearMiscBcbInVhdx(miscPath.wstring());
        }
        state.nextBootMode.clear();
        SaveBootloaderState(state);
        std::wstring uiErr;
        LaunchRecoveryUi(packageRoot, L"recovery", &uiErr);
        LogServiceMessage(L"[VirtualBootloader] Entering Recovery UI (err=%ls)", uiErr.c_str());
        dec.action = BootAction::LaunchRecovery;
        dec.bootloaderLocked = state.locked;
        dec.reason = L"Booting into OpenWSA Recovery UI";
        return dec;
    } else if (bcb.IsBootloader() || state.nextBootMode == L"bootloader") {
        if (hasMisc && bcb.HasCommand()) {
            ClearMiscBcbInVhdx(miscPath.wstring());
        }
        state.nextBootMode.clear();
        SaveBootloaderState(state);
        std::wstring uiErr;
        LaunchRecoveryUi(packageRoot, L"bootloader", &uiErr);
        LogServiceMessage(L"[VirtualBootloader] Entering Bootloader/Fastboot UI (err=%ls)", uiErr.c_str());
        dec.action = BootAction::LaunchBootloader;
        dec.bootloaderLocked = state.locked;
        dec.reason = L"Booting into OpenWSA Bootloader/Fastboot UI";
        return dec;
    }

    // 2. Inspect boot.vhdx (ANDROID! v3/v4), enforce BL Lock, and extract active kernel
    dec.bootloaderLocked = state.locked;
    dec.oemUnlockAllowed = state.oemUnlockAllowed;
    if (hasMisc) {
        dec.miscVhdxPath = miscPath.wstring();
    }

    if (hasBoot) {
        BootImageInfo info{};
        std::vector<uint8_t> kernelBytes;
        if (!InspectBootVhdx(bootPath.wstring(), info, &kernelBytes) || !info.valid) {
            state.lastBootError = L"boot.vhdx corrupt or invalid ANDROID! image: " + info.errorDetail;
            SaveBootloaderState(state);
            std::wstring uiErr;
            LaunchRecoveryUi(packageRoot, L"bl-error", &uiErr);
            LogServiceMessage(L"[VirtualBootloader] BLOCKED: %ls", state.lastBootError.c_str());
            dec.action = BootAction::BlockedByLock;
            dec.reason = state.lastBootError;
            return dec;
        }

        // First-time baseline enrollment of trusted stock boot.vhdx
        std::error_code ec;
        std::filesystem::create_directories(kBootCacheDir, ec);
        const std::wstring stockBackup = (std::filesystem::path(kBootCacheDir) / L"boot.stock.vhdx").wstring();
        const std::wstring lastGoodBackup = (std::filesystem::path(kBootCacheDir) / L"boot.last_good.vhdx").wstring();
        if (state.stockBootSha256.empty()) {
            state.stockBootSha256 = info.payloadSha256;
            CopyFileW(bootPath.c_str(), stockBackup.c_str(), FALSE);
            GrantAuthenticatedUsersFullAccess(stockBackup);
            CopyFileW(bootPath.c_str(), lastGoodBackup.c_str(), FALSE);
            GrantAuthenticatedUsersFullAccess(lastGoodBackup);
            state.stockBootBackupPath = stockBackup;
            state.lastGoodBootBackupPath = lastGoodBackup;
            LogServiceMessage(L"[VirtualBootloader] Enrolled stock boot.vhdx SHA-256=%ls",
                state.stockBootSha256.c_str());
        }

        // Enforce real Bootloader Lock!
        if (state.locked && info.payloadSha256 != state.stockBootSha256) {
            state.lastBootError =
                L"VERIFIED BOOT (AVB) FAILURE: Bootloader is LOCKED, but boot.vhdx was modified.\n"
                L"Expected stock SHA-256: " + state.stockBootSha256.substr(0, 16) + L"...\n"
                L"Actual boot.vhdx SHA-256: " + info.payloadSha256.substr(0, 16) + L"...\n"
                L"Unlock Bootloader in Fastboot or Restore Stock boot.img to continue.";
            state.activeBootSha256 = info.payloadSha256;
            SaveBootloaderState(state);
            LogServiceMessage(L"[VirtualBootloader] BLOCKED BY BL LOCK! expected=%ls actual=%ls",
                state.stockBootSha256.c_str(), info.payloadSha256.c_str());
            std::wstring uiErr;
            const bool uiOk = LaunchRecoveryUi(packageRoot, L"bl-error", &uiErr);
            LogServiceMessage(L"[VirtualBootloader] LaunchRecoveryUi(bl-error) -> ok=%u err=%ls",
                uiOk ? 1u : 0u, uiErr.c_str());
            dec.action = BootAction::BlockedByLock;
            dec.reason = state.lastBootError;
            return dec;
        }

        // Extract kernel from boot.vhdx directly into <packageRoot>\Tools\kernel if changed
        // (avoids wslcore!CreateVm customKernelPath ABI/ACL restrictions while guaranteeing
        // Hyper-V always boots the exact kernel stored inside boot.vhdx!)
        const std::wstring toolsKernel = (std::filesystem::path(packageRoot) / L"Tools" / L"kernel").wstring();
        const bool needExtract = !std::filesystem::exists(toolsKernel) ||
                                 state.activeKernelSha256 != info.kernelSha256 ||
                                 ComputeFileSha256Hex(toolsKernel) != info.kernelSha256;
        if (needExtract) {
            if (!WriteBinaryFileAtomic(toolsKernel, kernelBytes)) {
                LogServiceMessage(L"[VirtualBootloader] Failed syncing kernel to Tools\\kernel");
            } else {
                LogServiceMessage(L"[VirtualBootloader] Synced active kernel (%zu B, sha=%ls) from boot.vhdx -> Tools\\kernel",
                    kernelBytes.size(), info.kernelSha256.substr(0, 16).c_str());
            }
        }

        // Leave dec.customKernelPath empty so wslcore.dll loads synced Tools\kernel cleanly
        dec.bootVhdxPath = bootPath.wstring();

        state.activeBootSha256 = info.payloadSha256;
        state.activeKernelSha256 = info.kernelSha256;
        state.activeKernelPath = toolsKernel;
        state.bootHeaderVersion = info.headerVersion;
        state.bootKernelSize = info.kernelSize;
        state.bootRamdiskSize = info.ramdiskSize;
        state.hasMagiskRamdisk = (info.payloadSha256 != state.stockBootSha256);
        state.lastBootError.clear();
        SaveBootloaderState(state);

        LogServiceMessage(L"[VirtualBootloader] Boot VERIFIED: state=%ls hdr=v%u k=%u B rd=%u B patched=%u",
            state.locked ? L"LOCKED(green)" : L"UNLOCKED(orange)",
            info.headerVersion,
            info.kernelSize,
            info.ramdiskSize,
            state.hasMagiskRamdisk ? 1u : 0u);
    } else {
        SaveBootloaderState(state);
    }

    dec.action = BootAction::Proceed;
    return dec;
}

void VirtualBootloader::ResetShutdownFlag() noexcept {
    g_bcbShuttingDown.store(false, std::memory_order_release);
}

void VirtualBootloader::CancelAndWaitPostExitTasks() noexcept {
    g_bcbShuttingDown.store(true, std::memory_order_release);
    std::vector<std::thread> toJoin;
    {
        std::lock_guard<std::mutex> lock(g_bcbThreadsMutex);
        toJoin.swap(g_bcbThreads);
    }
    for (auto& t : toJoin) {
        if (t.joinable()) {
            t.join();
        }
    }
}

void VirtualBootloader::HandlePostExitBcbAsync(
    std::wstring packageRoot,
    std::wstring miscVhdxPath,
    std::wstring userdataVhdxPath,
    std::wstring metadataVhdxPath) {
    if (g_bcbShuttingDown.load(std::memory_order_acquire)) {
        return;
    }
    if (miscVhdxPath.empty() || !std::filesystem::exists(miscVhdxPath)) {
        return;
    }

    // Track joinable background thread instead of detaching so ServiceMain can join cleanly
    // before COM/global teardown (prevents 0xc0000005 UAF on WsaService stop).
    AddRefServiceProcess();
    std::thread worker([packageRoot = std::move(packageRoot),
                        miscVhdxPath = std::move(miscVhdxPath),
                        userdataVhdxPath = std::move(userdataVhdxPath),
                        metadataVhdxPath = std::move(metadataVhdxPath)]() {
        struct ServiceRefGuard {
            ~ServiceRefGuard() { ReleaseServiceProcess(); }
        } refGuard;
        using namespace openwsa::boot;

        // Retry briefly while Hyper-V releases the VHDX handle after VM shutdown
        MiscBcb bcb{};
        bool readOk = false;
        std::wstring err;
        for (int attempt = 0; attempt < 12; ++attempt) {
            for (int step = 0; step < 8; ++step) {
                if (g_bcbShuttingDown.load(std::memory_order_acquire)) {
                    return;
                }
                Sleep(50);
            }
            if (ReadMiscBcbFromVhdx(miscVhdxPath, bcb, &err)) {
                readOk = true;
                break;
            }
        }
        if (g_bcbShuttingDown.load(std::memory_order_acquire)) {
            return;
        }
        LogServiceMessage(L"[VirtualBootloader] Post-exit BCB scan: readOk=%u hasCmd=%u cmd='%hs' err=%ls",
            readOk ? 1u : 0u,
            (readOk && bcb.HasCommand()) ? 1u : 0u,
            bcb.command.c_str(),
            err.c_str());
        if (!readOk || !bcb.HasCommand()) {
            return;
        }

        LogServiceMessage(L"[VirtualBootloader] Post-exit BCB detected: cmd='%hs' recovery='%hs'",
            bcb.command.c_str(), bcb.recovery.c_str());

        if (bcb.IsWipeData()) {
            // Wait briefly for HCS TerminateVm to release VHDX handles before launching Recovery / wiping.
            Sleep(600);
            std::wstring uiErr;
            if (LaunchRecoveryUi(packageRoot, L"wipe-data", &uiErr)) {
                // Note: OpenWsaRecovery.exe clears misc.vhdx BCB itself ONLY AFTER PerformFactoryReset succeeds!
                LogServiceMessage(L"[VirtualBootloader] Launched visible Recovery auto-wipe UI after VM exit");
            } else {
                LogServiceMessage(L"[VirtualBootloader] LaunchRecoveryUi(wipe-data) failed (%ls) -> running inline wipe", uiErr.c_str());
                std::wstring wipeErr;
                if (PerformFactoryReset(userdataVhdxPath, metadataVhdxPath, &wipeErr)) {
                    ClearMiscBcbInVhdx(miscVhdxPath);
                    LogServiceMessage(L"[VirtualBootloader] Inline Factory Reset after VM exit succeeded!");
                } else {
                    LogServiceMessage(L"[VirtualBootloader] Inline Factory Reset after VM exit failed: %ls", wipeErr.c_str());
                }
            }
        } else if (bcb.IsRecovery()) {
            std::wstring uiErr;
            const bool launched = LaunchRecoveryUi(packageRoot, L"recovery", &uiErr);
            if (launched) {
                ClearMiscBcbInVhdx(miscVhdxPath);
            }
            LogServiceMessage(L"[VirtualBootloader] Launched Recovery UI after VM exit (ok=%u err=%ls)", launched ? 1u : 0u, uiErr.c_str());
        } else if (bcb.IsBootloader()) {
            std::wstring uiErr;
            const bool launched = LaunchRecoveryUi(packageRoot, L"bootloader", &uiErr);
            if (launched) {
                ClearMiscBcbInVhdx(miscVhdxPath);
            }
            LogServiceMessage(L"[VirtualBootloader] Launched Bootloader UI after VM exit (ok=%u err=%ls)", launched ? 1u : 0u, uiErr.c_str());
        }
    });

    std::lock_guard<std::mutex> lock(g_bcbThreadsMutex);
    if (g_bcbShuttingDown.load(std::memory_order_acquire)) {
        // Race with ServiceMain stopping: join immediately outside lock below
        g_bcbThreads.push_back(std::move(worker));
    } else {
        g_bcbThreads.push_back(std::move(worker));
    }
}

} // namespace openwsa::service
