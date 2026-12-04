#pragma once

#include "../Common/BootloaderState.h"

#include <string>

namespace openwsa::service {

enum class BootAction {
    Proceed,
    LaunchRecovery,
    LaunchBootloader,
    BlockedByLock,
};

struct BootDecision {
    BootAction action = BootAction::Proceed;
    bool bootloaderLocked = true;
    bool oemUnlockAllowed = true;
    std::wstring customKernelPath;
    std::wstring bootVhdxPath;
    std::wstring miscVhdxPath;
    std::wstring reason;
};

class VirtualBootloader {
public:
    static BootDecision PrepareBoot(
        const std::wstring& packageRoot,
        const std::wstring& userdataVhdxPath,
        const std::wstring& metadataVhdxPath,
        const std::wstring& bootDiskDirectory = {});

    static void HandlePostExitBcbAsync(
        std::wstring packageRoot,
        std::wstring miscVhdxPath,
        std::wstring userdataVhdxPath,
        std::wstring metadataVhdxPath);

    static void ResetShutdownFlag() noexcept;
    static void CancelAndWaitPostExitTasks() noexcept;
};

} // namespace openwsa::service
