#include "VirtualDisplayManager.h"
#include "../Common/AppWindowBoundsStore.h"
#include "../Common/ClientLog.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>

namespace openwsa::devicehost {

using namespace openwsa::client;

namespace {

bool ParseIntField(const std::string& block, const char* key, int64_t& outVal) noexcept {
    const size_t pos = block.find(key);
    if (pos == std::string::npos) {
        return false;
    }
    const char* start = block.c_str() + pos + std::strlen(key);
    char* end = nullptr;
    const long long v = std::strtoll(start, &end, 10);
    if (end == start) {
        return false;
    }
    outVal = static_cast<int64_t>(v);
    return true;
}

bool ParseUintField(const std::string& block, const char* key, uint64_t& outVal) noexcept {
    const size_t pos = block.find(key);
    if (pos == std::string::npos) {
        return false;
    }
    const char* start = block.c_str() + pos + std::strlen(key);
    char* end = nullptr;
    const unsigned long long v = std::strtoull(start, &end, 10);
    if (end == start) {
        return false;
    }
    outVal = static_cast<uint64_t>(v);
    return true;
}

bool NeedsBlinkScreenRefresh(const std::string& pkg) noexcept {
    // Only Chromium/WebView browsers & Google WebView hosts cache `window.screen` from Display 0
    // during migration; running a `wm size` pulse on pure native Android apps (Settings, Play Store,
    // Camera, etc.) causes a visible one-time stutter + mini-layout flicker right after opening!
    return pkg.find("chrome") != std::string::npos ||
           pkg.find("chromium") != std::string::npos ||
           pkg.find("edge") != std::string::npos ||
           pkg.find("browser") != std::string::npos ||
           pkg.find("webview") != std::string::npos ||
           pkg.find("googlequicksearchbox") != std::string::npos ||
           pkg.find("com.google.android.gms") != std::string::npos ||
           pkg.find("com.android.vending") != std::string::npos;
}

} // namespace

VirtualDisplayManager::~VirtualDisplayManager() {
    Stop();
}

void VirtualDisplayManager::Start(
    VirtualDisplayHostOps ops,
    uint32_t maxWidth,
    uint32_t maxHeight,
    uint32_t defaultDpi) noexcept {
    Stop();
    {
        std::lock_guard lock(mutex_);
        ops_ = std::move(ops);
        maxWidth_ = (maxWidth >= 640u) ? maxWidth : 1920u;
        maxHeight_ = (maxHeight >= 480u) ? maxHeight : 1080u;
        defaultDpi_ = (defaultDpi >= 120u && defaultDpi <= 640u) ? defaultDpi : 160u;
        queue_.clear();
        taskSlots_.clear();
        recentlyClosedTasks_.clear();
        ignoredTasks_.clear();
        hwcToTask_.clear();
        wsaToTask_.clear();
        standby_ = {};
        ++generation_;
        stop_ = false;
        running_ = true;
    }
    worker_ = std::thread(&VirtualDisplayManager::WorkerLoop, this);
    LogClientMessage(
        L"VirtualDisplayManager: started (Path A per-window virtual display, max=%ux%u dpi=%u)",
        maxWidth_, maxHeight_, defaultDpi_);
}

void VirtualDisplayManager::Stop() noexcept {
    {
        std::lock_guard lock(mutex_);
        if (!running_ && !worker_.joinable()) {
            return;
        }
        stop_ = true;
        running_ = false;
        ++generation_;
        queue_.clear();
    }
    cv_.notify_all();
    if (worker_.joinable()) {
        worker_.join();
    }
    StandbySlot leftoverStandby{};
    VirtualDisplayHostOps stopOps;
    {
        std::lock_guard lock(mutex_);
        taskSlots_.clear();
        recentlyClosedTasks_.clear();
        ignoredTasks_.clear();
        hwcToTask_.clear();
        wsaToTask_.clear();
        leftoverStandby = standby_;
        standby_ = {};
        stopOps = ops_;
    }
    if (leftoverStandby.valid && leftoverStandby.hwcDisplayId >= kMinVirtualDisplayId && stopOps.sendHotplugDisplay) {
        stopOps.sendHotplugDisplay(leftoverStandby.hwcDisplayId, 640, 480, 160, false);
    }
}

void VirtualDisplayManager::ResetForGuestRestart() noexcept {
    std::lock_guard lock(mutex_);
    ++generation_;
    queue_.clear();
    taskSlots_.clear();
    recentlyClosedTasks_.clear();
    ignoredTasks_.clear();
    hwcToTask_.clear();
    wsaToTask_.clear();
    standby_ = {};
    LogClientMessage(L"VirtualDisplayManager: reset all virtual display slots for guest restart");
}

bool VirtualDisplayManager::ShouldManagePackage(const std::string& pkg) noexcept {
    if (pkg.empty()) {
        return true;
    }
    if (pkg.find("Placeholder") != std::string::npos ||
        pkg.find("FallbackHome") != std::string::npos ||
        pkg == "com.microsoft.windows.redirection") {
        return false;
    }
    return true;
}

uint64_t VirtualDisplayManager::AllocateFreeHwcIdLocked() const noexcept {
    for (uint64_t id = kMinVirtualDisplayId; id <= kMaxVirtualDisplayId; ++id) {
        if (standby_.valid && standby_.hwcDisplayId == id) {
            continue;
        }
        if (hwcToTask_.find(id) == hwcToTask_.end()) {
            return id;
        }
    }
    return 0;
}

bool VirtualDisplayManager::ParseViewportForPort(
    const std::string& dumpsysOutput,
    uint64_t physicalPort,
    ParsedViewportInfo& outInfo) noexcept {
    outInfo = {};
    const std::string portToken = "physicalPort=" + std::to_string(physicalPort);
    size_t searchPos = 0;
    while (true) {
        const size_t start = dumpsysOutput.find("DisplayViewport{", searchPos);
        if (start == std::string::npos) {
            return false;
        }
        const size_t end = dumpsysOutput.find('}', start);
        if (end == std::string::npos) {
            return false;
        }
        const std::string block = dumpsysOutput.substr(start, end - start + 1);
        searchPos = end + 1;

        const size_t pPos = block.find(portToken);
        if (pPos == std::string::npos) {
            continue;
        }
        const char afterPort = block[pPos + portToken.size()];
        if (afterPort != ',' && afterPort != '}') {
            continue; // Avoid matching physicalPort=10 when looking for physicalPort=1!
        }
        if (block.find("valid=true") == std::string::npos ||
            block.find("isActive=true") == std::string::npos) {
            continue;
        }

        int64_t dispId = -1;
        uint64_t wsaId = 0;
        uint64_t devW = 0;
        uint64_t devH = 0;
        if (!ParseIntField(block, "displayId=", dispId) || dispId <= 0) {
            continue;
        }
        if (!ParseUintField(block, "uniqueId='local:", wsaId) || wsaId == 0) {
            continue;
        }
        (void)ParseUintField(block, "deviceWidth=", devW);
        (void)ParseUintField(block, "deviceHeight=", devH);

        outInfo.androidDisplayId = static_cast<int32_t>(dispId);
        outInfo.wsaDisplayId = wsaId;
        outInfo.deviceWidth = static_cast<uint32_t>(devW);
        outInfo.deviceHeight = static_cast<uint32_t>(devH);
        return true;
    }
}

bool VirtualDisplayManager::OnShellTaskEvent(
    int32_t taskId,
    uint64_t wsaDisplayId,
    int32_t left,
    int32_t top,
    int32_t right,
    int32_t bottom,
    const std::wstring& title,
    const std::string& packageName,
    bool visible) noexcept {
    if (taskId <= 2) {
        return false;
    }

    uint64_t primaryWsa = 0;
    bool suppressReturn = false;
    {
        std::lock_guard lock(mutex_);
        if (!running_) {
            return false;
        }
        if (ops_.getPrimaryWsaDisplayId) {
            primaryWsa = ops_.getPrimaryWsaDisplayId();
        }

        auto it = taskSlots_.find(taskId);
        if (it != taskSlots_.end()) {
            SlotState& slot = it->second;
            if (!title.empty()) slot.title = title;
            if (!packageName.empty()) slot.packageName = packageName;
            // Always allow updates belonging to this task's own bound virtual display FIRST
            // (never suppress a bound virtual display even if primaryWsa transiently matched it).
            if (slot.bound && slot.wsaDisplayId != 0 && wsaDisplayId == slot.wsaDisplayId) {
                const bool hasPendingResize = HasPendingResizeOrCloseLocked(taskId);
                if (hasPendingResize) {
                    // Suppress stale pre-resize Shell bounds (e.g. 1280x720 standby) while a ResizeTask
                    // to the user's remembered window size is queued or executing!
                    return true;
                }
                const bool boundsMismatch =
                    (left != 0 || top != 0 ||
                     std::abs((right - left) - static_cast<int32_t>(slot.width)) > 4 ||
                     std::abs((bottom - top) - static_cast<int32_t>(slot.height)) > 4);
                if (boundsMismatch) {
                    const uint64_t boundWsa = slot.wsaDisplayId;
                    const int32_t authW = static_cast<int32_t>(slot.width);
                    const int32_t authH = static_cast<int32_t>(slot.height);
                    const std::wstring curTitle = slot.title;
                    const std::string curPkg = slot.packageName;
                    auto updWin = ops_.sendUpdateWindow;
                    auto notifyBound = ops_.notifyTaskDisplayBound;
                    if (updWin) {
                        updWin(taskId, boundWsa, 0, 0, authW, authH);
                    }
                    if (notifyBound) {
                        notifyBound(taskId, boundWsa, 0, 0, authW, authH, curTitle, curPkg);
                    }
                    return true;
                }
                return false;
            }
            // Suppress stale Display-0 bounds callbacks while this task is migrating to or
            // already living on its dedicated virtual display!
            if (wsaDisplayId != 0 && primaryWsa != 0 && wsaDisplayId == primaryWsa) {
                return slot.migrating || slot.bound;
            }
            return false;
        }

        if (!packageName.empty() && !ShouldManagePackage(packageName)) {
            ignoredTasks_.insert(taskId);
            return false;
        }
        // A boot placeholder can be replaced by the real Activity in the same task.
        // Keep unlabelled updates ignored until Android supplies that new identity.
        if (packageName.empty() && ignoredTasks_.contains(taskId)) return false;
        if (!packageName.empty()) ignoredTasks_.erase(taskId);
        // Reject ghost resurrections: when a virtual display is unplugged on close, Android briefly
        // bounces the dying task back to Display 0 with empty packageName / 1920x1080 bounds.
        if (packageName.empty()) {
            return true;
        }
        const uint64_t nowTick = GetTickCount64();
        const auto closedIt = recentlyClosedTasks_.find(taskId);
        if (closedIt != recentlyClosedTasks_.end()) {
            if ((nowTick - closedIt->second) < 2500ULL) {
                return true;
            }
            recentlyClosedTasks_.erase(closedIt);
        }
        if (!visible) {
            return false;
        }

        // ZERO-MIGRATION DIRECT-DISPLAY ADOPTION:
        // If this task launched natively onto our pre-warmed standby EMU_display_N (via --display <id>),
        // immediately adopt the standby slot as ALREADY BOUND — ZERO hotplug, ZERO move-stack, ZERO rebuild!
        if (standby_.valid && wsaDisplayId != 0 && wsaDisplayId == standby_.wsaDisplayId &&
            hwcToTask_.find(standby_.hwcDisplayId) == hwcToTask_.end()) {
            SlotState slot{};
            slot.hwcDisplayId = standby_.hwcDisplayId;
            slot.androidDisplayId = standby_.androidDisplayId;
            slot.wsaDisplayId = standby_.wsaDisplayId;
            slot.taskId = taskId;
            slot.width = standby_.width;
            slot.height = standby_.height;
            slot.dpi = standby_.dpi;
            slot.bound = true;
            slot.migrating = false;
            slot.title = title;
            slot.packageName = packageName;
            taskSlots_[taskId] = slot;
            hwcToTask_[slot.hwcDisplayId] = taskId;
            wsaToTask_[slot.wsaDisplayId] = taskId;
            standby_ = {};

            const bool alreadyFull =
                (left == 0 && top == 0 &&
                 std::abs((right - left) - static_cast<int32_t>(slot.width)) <= 4 &&
                 std::abs((bottom - top) - static_cast<int32_t>(slot.height)) <= 4);
            LogClientMessage(
                L"VirtualDisplayManager: ZERO-MIGRATION adopted task=%d pkg='%hs' natively on EMU_display_%llu (androidDisplay=%d %ux%u full=%d)",
                taskId, packageName.c_str(),
                static_cast<unsigned long long>(slot.hwcDisplayId),
                slot.androidDisplayId, slot.width, slot.height, alreadyFull ? 1 : 0);

            // If this app has a saved per-package custom window size different from standby (1280x720),
            // immediately resize EMU_display_N to the saved size so Chrome/apps reopen at their remembered size!
            openwsa::common::SavedAppWindowBounds savedBounds{};
            if (openwsa::common::LoadAppWindowBounds(packageName, savedBounds) && !savedBounds.maximized) {
                const uint32_t savedW = static_cast<uint32_t>((std::clamp)(savedBounds.clientW, 360, static_cast<int32_t>(maxWidth_)));
                const uint32_t savedH = static_cast<uint32_t>((std::clamp)(savedBounds.clientH, 360, static_cast<int32_t>(maxHeight_)));
                if (savedW != slot.width || savedH != slot.height) {
                    Job resizeJob{};
                    resizeJob.type = JobType::ResizeTask;
                    resizeJob.taskId = taskId;
                    resizeJob.hwcDisplayId = slot.hwcDisplayId;
                    resizeJob.width = savedW;
                    resizeJob.height = savedH;
                    resizeJob.dpi = slot.dpi;
                    queue_.push_back(std::move(resizeJob));
                    cv_.notify_one();
                    if (ops_.notifyTaskDisplayBound) {
                        ops_.notifyTaskDisplayBound(
                            taskId, slot.wsaDisplayId, 0, 0,
                            static_cast<int32_t>(savedW), static_cast<int32_t>(savedH),
                            title, packageName);
                    }
                    LogClientMessage(
                        L"VirtualDisplayManager: restoring saved per-app bounds for task=%d pkg='%hs' -> %ux%u",
                        taskId, packageName.c_str(), savedW, savedH);
                    return true;
                }
            }

            if (!alreadyFull) {
                if (ops_.sendUpdateWindow) {
                    ops_.sendUpdateWindow(
                        taskId, slot.wsaDisplayId, 0, 0,
                        static_cast<int32_t>(slot.width), static_cast<int32_t>(slot.height));
                }
                if (ops_.notifyTaskDisplayBound) {
                    ops_.notifyTaskDisplayBound(
                        taskId, slot.wsaDisplayId, 0, 0,
                        static_cast<int32_t>(slot.width), static_cast<int32_t>(slot.height),
                        title, packageName);
                }
                // Suppress the stale smaller initial freeform bounds (e.g. 1024x576) from reaching
                // WsaClient, which otherwise created a 1024x576 window and bounced EMU_display_1 down!
                return true;
            }
            return false;
        }

        // If this task spawned on another task's existing VirtualDisplay (e.g. Chrome First-Run
        // task=21 on EMU_display_2 spawning main ChromeTabbedActivity task=22 on the same display,
        // or an app opening a child/OAuth/browser task), NEVER leave it untracked on the parent's
        // display: when the parent task closes moments later, unplugging EMU_display_2 would kick
        // this task back to Display 0 with a dead wsaDisplayId and break all touch/mouse input!
        // Instead, migrate it onto its own dedicated VirtualDisplay (inheriting parent size if same-pkg).
        uint32_t inheritedW = 0;
        uint32_t inheritedH = 0;
        bool spawnedOnOwnedVirtualDisplay = false;
        if (wsaDisplayId != 0 && primaryWsa != 0 && wsaDisplayId != primaryWsa) {
            const auto ownerIt = wsaToTask_.find(wsaDisplayId);
            if (ownerIt == wsaToTask_.end()) {
                return false; // Truly an external non-primary display we don't own
            }
            spawnedOnOwnedVirtualDisplay = true;
            const auto parentSlotIt = taskSlots_.find(ownerIt->second);
            if (parentSlotIt != taskSlots_.end() &&
                !packageName.empty() && parentSlotIt->second.packageName == packageName) {
                inheritedW = parentSlotIt->second.width;
                inheritedH = parentSlotIt->second.height;
            }
            LogClientMessage(
                L"VirtualDisplayManager: task=%d pkg='%hs' spawned on busy EMU display (owner task=%d) -> migrating to dedicated VirtualDisplay (inherit=%ux%u)",
                taskId, packageName.c_str(), ownerIt->second, inheritedW, inheritedH);
        }

        const bool isKeyguardPkg = (packageName == "com.android.systemui");
        openwsa::common::SavedAppWindowBounds savedBounds{};
        const bool hasSavedBounds = !isKeyguardPkg && inheritedW == 0 &&
            openwsa::common::LoadAppWindowBounds(packageName, savedBounds) && !savedBounds.maximized;
        const bool isAndroidPhoneDefault = (right > left && bottom > top &&
            (right - left) <= 440 && (bottom - top) >= 680);
        const int32_t rawW = isKeyguardPkg ? 640
            : (inheritedW > 0 ? static_cast<int32_t>(inheritedW)
            : (hasSavedBounds ? savedBounds.clientW
            : ((right > left && !isAndroidPhoneDefault) ? (right - left) : 1024)));
        const int32_t rawH = isKeyguardPkg ? 460
            : (inheritedH > 0 ? static_cast<int32_t>(inheritedH)
            : (hasSavedBounds ? savedBounds.clientH
            : ((bottom > top && !isAndroidPhoneDefault) ? (bottom - top) : 660)));
        const uint32_t initW = static_cast<uint32_t>((std::clamp)(rawW, 360, static_cast<int32_t>(maxWidth_)));
        const uint32_t initH = static_cast<uint32_t>((std::clamp)(rawH, 360, static_cast<int32_t>(maxHeight_)));
        const bool suppressInitialDisplay0 = isKeyguardPkg || spawnedOnOwnedVirtualDisplay;

        bool reusedStandby = false;
        StandbySlot claimedStandby{};
        uint64_t hwcId = 0;
        if (!isKeyguardPkg && standby_.valid && standby_.hwcDisplayId >= kMinVirtualDisplayId &&
            hwcToTask_.find(standby_.hwcDisplayId) == hwcToTask_.end()) {
            reusedStandby = true;
            claimedStandby = standby_;
            standby_ = {};
            hwcId = claimedStandby.hwcDisplayId;
        } else {
            hwcId = AllocateFreeHwcIdLocked();
        }
        if (hwcId == 0) {
            LogClientMessage(L"VirtualDisplayManager: all 15 virtual display slots busy; task=%d remains on Display 0", taskId);
            return false;
        }

        SlotState slot{};
        slot.hwcDisplayId = hwcId;
        slot.taskId = taskId;
        slot.width = initW;
        slot.height = initH;
        slot.dpi = defaultDpi_;
        slot.migrating = true;
        slot.title = title;
        slot.packageName = packageName;
        taskSlots_[taskId] = slot;
        hwcToTask_[hwcId] = taskId;

        Job job{};
        job.type = JobType::AttachTask;
        job.taskId = taskId;
        job.hwcDisplayId = hwcId;
        job.width = initW;
        job.height = initH;
        job.dpi = defaultDpi_;
        job.reusedStandby = reusedStandby;
        if (reusedStandby) {
            job.standbyAndroidDisplayId = claimedStandby.androidDisplayId;
            job.standbyWsaDisplayId = claimedStandby.wsaDisplayId;
            job.standbyWidth = claimedStandby.width;
            job.standbyHeight = claimedStandby.height;
            job.standbyDpi = claimedStandby.dpi;
        }
        job.title = title;
        job.packageName = packageName;
        queue_.push_back(std::move(job));
        suppressReturn = suppressInitialDisplay0;
    }
    cv_.notify_one();
    return suppressReturn;
}

bool VirtualDisplayManager::OnTaskResizeRequested(
    int32_t taskId,
    int32_t left,
    int32_t top,
    int32_t right,
    int32_t bottom) noexcept {
    if (taskId <= 2 || right <= left || bottom <= top) {
        return false;
    }

    {
        std::lock_guard lock(mutex_);
        if (!running_) {
            return false;
        }
        auto it = taskSlots_.find(taskId);
        if (it == taskSlots_.end()) {
            return false;
        }

        const uint32_t newW = static_cast<uint32_t>((std::clamp)(right - left, 240, static_cast<int32_t>(maxWidth_)));
        const uint32_t newH = static_cast<uint32_t>((std::clamp)(bottom - top, 240, static_cast<int32_t>(maxHeight_)));
        SlotState& slot = it->second;

        if (slot.migrating) {
            slot.pendingResizeW = newW;
            slot.pendingResizeH = newH;
            return true;
        }
        if (!slot.bound) {
            return false;
        }

        // Coalesce any queued ResizeTask for this same taskId so only the latest size executes!
        for (auto& existing : queue_) {
            if (existing.type == JobType::ResizeTask && existing.taskId == taskId) {
                existing.width = newW;
                existing.height = newH;
                cv_.notify_one();
                return true;
            }
        }

        // Ignore no-op resize requests that match the already-active virtual display size so
        // they never interrupt a pending post-attach or layout settle pulse!
        if (slot.width == newW && slot.height == newH) {
            return true;
        }

        Job job{};
        job.type = JobType::ResizeTask;
        job.taskId = taskId;
        job.hwcDisplayId = slot.hwcDisplayId;
        job.width = newW;
        job.height = newH;
        job.dpi = slot.dpi;
        queue_.push_back(std::move(job));
    }
    cv_.notify_one();
    return true;
}

void VirtualDisplayManager::OnTaskClosed(int32_t taskId) noexcept {
    if (taskId <= 2) {
        return;
    }
    {
        std::lock_guard lock(mutex_);
        if (!running_) {
            return;
        }
        recentlyClosedTasks_[taskId] = GetTickCount64();
        auto it = taskSlots_.find(taskId);
        if (it == taskSlots_.end()) {
            return;
        }
        const uint64_t hwcId = it->second.hwcDisplayId;
        const uint64_t wsaId = it->second.wsaDisplayId;
        const int32_t androidDispId = it->second.androidDisplayId;
        const bool wasBound = it->second.bound;
        const bool wasKeyguard = (it->second.packageName == "com.android.systemui");
        const uint32_t w = it->second.width;
        const uint32_t h = it->second.height;
        const uint32_t dpi = it->second.dpi;

        taskSlots_.erase(it);
        hwcToTask_.erase(hwcId);
        if (wsaId != 0) {
            wsaToTask_.erase(wsaId);
        }

        // Drop any pending attach/resize/refresh jobs for this closed task immediately.
        for (auto qit = queue_.begin(); qit != queue_.end(); ) {
            if (qit->taskId == taskId &&
                (qit->type == JobType::AttachTask || qit->type == JobType::ResizeTask || qit->type == JobType::RefreshScreen)) {
                qit = queue_.erase(qit);
            } else {
                ++qit;
            }
        }

        // Park EMU_display_1 in a pre-warmed standby slot instead of unplugging it.
        // Because EMU_display_1 stays fixed at full monitor resolution (maxWidth_ x maxHeight_),
        // zero display hotplug is needed when parking or reusing it!
        if (!wasKeyguard && keepStandbyDisplay_ && wasBound && hwcId == kMinVirtualDisplayId &&
            androidDispId > 0 && wsaId != 0 && !standby_.valid) {
            const uint32_t defW = (std::min)(1280u, maxWidth_);
            const uint32_t defH = (std::min)(720u, maxHeight_);
            if (ops_.purgeDisplayCaches) {
                ops_.purgeDisplayCaches(hwcId);
            }
            if (dpi == defaultDpi_) {
                standby_.hwcDisplayId = hwcId;
                standby_.androidDisplayId = androidDispId;
                standby_.wsaDisplayId = wsaId;
                standby_.width = maxWidth_ & ~1u;
                standby_.height = maxHeight_ & ~1u;
                standby_.dpi = dpi;
                standby_.valid = true;
                if (ops_.sendUpdateDisplayInfo) {
                    ops_.sendUpdateDisplayInfo(wsaId, dpi, 0, 0, static_cast<int32_t>(defW), static_cast<int32_t>(defH));
                }
                LogClientMessage(
                    L"VirtualDisplayManager: parked fixed-res EMU_display_%llu (androidDisplay=%d %ux%u) in standby pool after task=%d closed",
                    static_cast<unsigned long long>(hwcId), androidDispId, standby_.width, standby_.height, taskId);
                return;
            }
            // Only hotplug if monitor DPI changed since standby was created.
            Job resetJob{};
            resetJob.type = JobType::ResetStandby;
            resetJob.taskId = taskId;
            resetJob.hwcDisplayId = hwcId;
            resetJob.width = maxWidth_ & ~1u;
            resetJob.height = maxHeight_ & ~1u;
            resetJob.dpi = defaultDpi_;
            resetJob.standbyAndroidDisplayId = androidDispId;
            resetJob.standbyWsaDisplayId = wsaId;
            queue_.push_back(std::move(resetJob));
            cv_.notify_one();
            return;
        }

        Job job{};
        job.type = JobType::CloseTask;
        job.taskId = taskId;
        job.hwcDisplayId = hwcId;
        job.width = w;
        job.height = h;
        job.dpi = dpi;
        queue_.push_back(std::move(job));
    }
    cv_.notify_one();
}

void VirtualDisplayManager::OnTaskFocused(int32_t taskId) noexcept {
    if (taskId <= 2) {
        return;
    }
    {
        std::lock_guard lock(mutex_);
        if (!running_) {
            return;
        }
        auto it = taskSlots_.find(taskId);
        if (it == taskSlots_.end() || it->second.screenRefreshed) {
            return;
        }
        if (!NeedsBlinkScreenRefresh(it->second.packageName)) {
            it->second.screenRefreshed = true;
            return;
        }
        if (it->second.migrating || !it->second.bound) {
            it->second.pendingFocusRefresh = true;
            return;
        }
        it->second.screenRefreshed = true;
        Job job{};
        job.type = JobType::RefreshScreen;
        job.taskId = taskId;
        job.hwcDisplayId = it->second.hwcDisplayId;
        queue_.push_back(std::move(job));
    }
    cv_.notify_one();
}

void VirtualDisplayManager::OnDisplayMetricsChanged(
    uint32_t maxWidth,
    uint32_t maxHeight,
    uint32_t newDpi) noexcept {
    {
        std::lock_guard lock(mutex_);
        if (maxWidth >= 640u) maxWidth_ = maxWidth;
        if (maxHeight >= 480u) maxHeight_ = maxHeight;
        if (newDpi >= 120u && newDpi <= 640u) {
            defaultDpi_ = newDpi;
        }
        if (!running_ || taskSlots_.empty()) {
            return;
        }
        for (auto& existing : queue_) {
            if (existing.type == JobType::UpdateDpi) {
                existing.dpi = defaultDpi_;
                cv_.notify_one();
                return;
            }
        }
        Job job{};
        job.type = JobType::UpdateDpi;
        job.dpi = defaultDpi_;
        queue_.push_back(std::move(job));
    }
    cv_.notify_one();
}

uint64_t VirtualDisplayManager::GetTaskVirtualDisplayId(int32_t taskId) const noexcept {
    std::lock_guard lock(mutex_);
    const auto it = taskSlots_.find(taskId);
    return (it != taskSlots_.end() && it->second.bound) ? it->second.hwcDisplayId : 0u;
}

int32_t VirtualDisplayManager::GetBoundTaskForHwcDisplay(uint64_t hwcDisplayId) const noexcept {
    if (hwcDisplayId < kMinVirtualDisplayId) {
        return 0;
    }
    std::lock_guard lock(mutex_);
    const auto hit = hwcToTask_.find(hwcDisplayId);
    if (hit == hwcToTask_.end() || hit->second <= 2) {
        return 0;
    }
    const auto sit = taskSlots_.find(hit->second);
    if (sit == taskSlots_.end() || !sit->second.bound || sit->second.hwcDisplayId != hwcDisplayId) {
        return 0;
    }
    return sit->second.taskId;
}

int32_t VirtualDisplayManager::FindActiveTaskByPackage(const std::string& packageName) const noexcept {
    if (packageName.empty()) {
        return 0;
    }
    std::lock_guard lock(mutex_);
    for (const auto& kv : taskSlots_) {
        if (kv.second.packageName == packageName && kv.second.taskId > 0) {
            return kv.second.taskId;
        }
    }
    return 0;
}

bool VirtualDisplayManager::PeekStandbyDisplay(
    int32_t& outAndroidDisplayId,
    uint64_t& outWsaDisplayId,
    uint64_t& outHwcDisplayId) const noexcept {
    std::lock_guard lock(mutex_);
    if (!running_ || !standby_.valid || standby_.androidDisplayId <= 0 || standby_.wsaDisplayId == 0) {
        return false;
    }
    if (hwcToTask_.find(standby_.hwcDisplayId) != hwcToTask_.end()) {
        return false;
    }
    outAndroidDisplayId = standby_.androidDisplayId;
    outWsaDisplayId = standby_.wsaDisplayId;
    outHwcDisplayId = standby_.hwcDisplayId;
    return true;
}

void VirtualDisplayManager::PrepareStandbyForPackage(const std::string& packageName) noexcept {
    openwsa::common::SavedAppWindowBounds saved{};
    if (!openwsa::common::LoadAppWindowBounds(packageName, saved) || saved.maximized) {
        return;
    }
    uint64_t hwcId = 0;
    uint64_t wsaId = 0;
    uint32_t targetW = 0;
    uint32_t targetH = 0;
    uint32_t dpi = 160;
    VirtualDisplayHostOps opsCopy{};
    {
        std::lock_guard lock(mutex_);
        if (!running_ || !standby_.valid || standby_.androidDisplayId <= 0 || standby_.wsaDisplayId == 0) {
            return;
        }
        if (hwcToTask_.find(standby_.hwcDisplayId) != hwcToTask_.end()) {
            return;
        }
        targetW = static_cast<uint32_t>((std::clamp)(saved.clientW, 360, static_cast<int32_t>(maxWidth_)));
        targetH = static_cast<uint32_t>((std::clamp)(saved.clientH, 360, static_cast<int32_t>(maxHeight_)));
        if (standby_.width == targetW && standby_.height == targetH) {
            return;
        }
        hwcId = standby_.hwcDisplayId;
        wsaId = standby_.wsaDisplayId;
        dpi = standby_.dpi;
        opsCopy = ops_;
    }

    // Standby EMU_display_N stays fixed at full monitor resolution (maxWidth_ x maxHeight_);
    // just update WsaLaunchParamsModifier's target FREEFORM bounds (<1ms, zero display hotplug!).
    if (opsCopy.sendUpdateDisplayInfo) {
        opsCopy.sendUpdateDisplayInfo(wsaId, dpi, 0, 0, static_cast<int32_t>(targetW), static_cast<int32_t>(targetH));
    }
    LogClientMessage(
        L"VirtualDisplayManager: pre-set standby FREEFORM bounds on EMU_display_%llu for pkg='%hs' -> %ux%u BEFORE VD_LAUNCH",
        static_cast<unsigned long long>(hwcId), packageName.c_str(), targetW, targetH);
}

bool VirtualDisplayManager::HasPendingResizeOrCloseLocked(int32_t taskId) const noexcept {
    if (taskSlots_.find(taskId) == taskSlots_.end()) {
        return true;
    }
    for (const auto& q : queue_) {
        if (q.taskId == taskId && (q.type == JobType::ResizeTask || q.type == JobType::CloseTask)) {
            return true;
        }
    }
    return false;
}

bool VirtualDisplayManager::InterruptibleSleepMs(uint32_t ms) noexcept {
    std::unique_lock lock(mutex_);
    return !cv_.wait_for(lock, std::chrono::milliseconds(ms), [this]() { return stop_; });
}

bool VirtualDisplayManager::WaitForResizeSettleMs(uint32_t ms, int32_t taskId) noexcept {
    std::unique_lock lock(mutex_);
    const bool interrupted = cv_.wait_for(lock, std::chrono::milliseconds(ms), [this, taskId]() {
        return stop_ || HasPendingResizeOrCloseLocked(taskId);
    });
    return !interrupted;
}

void VirtualDisplayManager::WorkerLoop() noexcept {
    for (;;) {
        Job job{};
        {
            std::unique_lock lock(mutex_);
            cv_.wait(lock, [this]() { return stop_ || !queue_.empty(); });
            if (stop_) {
                return;
            }
            job = std::move(queue_.front());
            queue_.pop_front();
        }

        switch (job.type) {
        case JobType::AttachTask:
            HandleAttachJob(job);
            break;
        case JobType::ResizeTask:
            HandleResizeJob(job);
            break;
        case JobType::RefreshScreen:
            HandleRefreshScreenJob(job.taskId);
            break;
        case JobType::UpdateDpi:
            HandleUpdateDpiJob(job.dpi);
            break;
        case JobType::CloseTask:
            HandleCloseJob(job.taskId, job.hwcDisplayId);
            break;
        case JobType::ResetStandby:
            HandleResetStandbyJob(job);
            break;
        }
    }
}

void VirtualDisplayManager::HandleAttachJob(const Job& job) noexcept {
    VirtualDisplayHostOps ops;
    uint64_t startGen = 0;
    {
        std::lock_guard lock(mutex_);
        const auto it = taskSlots_.find(job.taskId);
        if (it == taskSlots_.end() || it->second.hwcDisplayId != job.hwcDisplayId) {
            return; // Task closed before attach started
        }
        ops = ops_;
        startGen = generation_;
    }

    if (!ops.sendHotplugDisplay || (!ops.queryBridge && !ops.runGuestShell)) {
        std::lock_guard lock(mutex_);
        taskSlots_.erase(job.taskId);
        hwcToTask_.erase(job.hwcDisplayId);
        return;
    }

    auto parseBridgeVdFind = [](const std::string& line, ParsedViewportInfo& outVp) -> bool {
        // Expected: "OK VD_FIND <androidDisplayId> <wsaDisplayId> <width> <height>"
        if (line.rfind("OK VD_FIND ", 0) != 0) {
            return false;
        }
        int dispId = -1;
        unsigned long long wsaId = 0;
        unsigned int w = 0, h = 0;
        if (sscanf_s(line.c_str() + 11, "%d %llu %u %u", &dispId, &wsaId, &w, &h) < 2 || dispId <= 0 || wsaId == 0) {
            return false;
        }
        outVp.androidDisplayId = static_cast<int32_t>(dispId);
        outVp.wsaDisplayId = static_cast<uint64_t>(wsaId);
        outVp.deviceWidth = w;
        outVp.deviceHeight = h;
        return true;
    };

    // Fixed full-monitor virtual display dimensions (allocated ONCE, never hotplugged on resize!).
    uint32_t dispMaxW = 1920u;
    uint32_t dispMaxH = 1080u;
    {
        std::lock_guard lock(mutex_);
        dispMaxW = (std::max)(640u, maxWidth_ & ~1u);
        dispMaxH = (std::max)(480u, maxHeight_ & ~1u);
    }

    ParsedViewportInfo vp{};
    bool foundViewport = false;
    if (job.reusedStandby && job.standbyAndroidDisplayId > 0 && job.standbyWsaDisplayId != 0) {
        // Fast Standby Path: EMU_display_1 is ALREADY hotplugged at fixed maxWidth_ x maxHeight_!
        vp.androidDisplayId = job.standbyAndroidDisplayId;
        vp.wsaDisplayId = job.standbyWsaDisplayId;
        vp.deviceWidth = dispMaxW;
        vp.deviceHeight = dispMaxH;
        foundViewport = true;

        LogClientMessage(
            L"VirtualDisplayManager: FAST-REUSE fixed-res standby EMU_display_%llu (androidDisplay=%d %ux%u) for task=%d pkg='%hs' bounds=%ux%u dpi=%u",
            static_cast<unsigned long long>(job.hwcDisplayId),
            vp.androidDisplayId,
            dispMaxW, dispMaxH,
            job.taskId, job.packageName.c_str(),
            job.width, job.height, job.dpi);

        if (job.standbyWidth != dispMaxW || job.standbyHeight != dispMaxH || job.dpi != job.standbyDpi) {
            ops.sendHotplugDisplay(job.hwcDisplayId, dispMaxW, dispMaxH, job.dpi, true);
        }
    } else {
        LogClientMessage(
            L"VirtualDisplayManager: attaching task=%d pkg='%hs' -> fixed-res EMU_display_%llu (%ux%u, initial freeform=%ux%u dpi=%u)",
            job.taskId, job.packageName.c_str(),
            static_cast<unsigned long long>(job.hwcDisplayId),
            dispMaxW, dispMaxH,
            job.width, job.height, job.dpi);

        if (!ops.sendHotplugDisplay(job.hwcDisplayId, dispMaxW, dispMaxH, job.dpi, true)) {
            LogClientMessage(L"VirtualDisplayManager: hotplug failed for task=%d; staying on Display 0", job.taskId);
            std::lock_guard lock(mutex_);
            taskSlots_.erase(job.taskId);
            hwcToTask_.erase(job.hwcDisplayId);
            return;
        }

        // Wait briefly for SurfaceFlinger + DisplayManagerService to publish the new DisplayViewport (~100-250ms).
        // Prefer in-process system_server WsaBridge (works 100% with ADB=0 / devMode=off / non-Root!),
        // falling back to guest ADB shell only if bridge is unavailable.
        const std::string findCmd = "VD_FIND " + std::to_string(job.hwcDisplayId);
        for (int attempt = 0; attempt < 120; ++attempt) {
            {
                std::lock_guard lock(mutex_);
                if (stop_ || generation_ != startGen || taskSlots_.find(job.taskId) == taskSlots_.end()) {
                    ops.sendHotplugDisplay(job.hwcDisplayId, job.width, job.height, job.dpi, false);
                    return;
                }
            }
            std::string bridgeReply;
            const bool bridgeAlive = ops.queryBridge && ops.queryBridge(findCmd, bridgeReply);
            if (bridgeAlive && parseBridgeVdFind(bridgeReply, vp)) {
                foundViewport = true;
                break;
            }
            // Only fall back to guest ADB shell if WsaBridge explicitly replied "ERR CMD" (legacy bridge).
            // Never fall through to vsock:5555 while WsaBridge is warming up on cold boot (would stall 30s when ADB=0!).
            if (bridgeAlive && bridgeReply == "ERR CMD" && ops.runGuestShell) {
                std::string dumpOut;
                if (ops.runGuestShell("dumpsys display | grep -F 'DisplayViewport{'", dumpOut) &&
                    ParseViewportForPort(dumpOut, job.hwcDisplayId, vp)) {
                    foundViewport = true;
                    break;
                }
            }
            if (!InterruptibleSleepMs(40)) {
                return;
            }
        }
    }

    if (!foundViewport) {
        LogClientMessage(
            L"VirtualDisplayManager: timed out waiting for EMU_display_%llu viewport (task=%d); rolling back to Display 0",
            static_cast<unsigned long long>(job.hwcDisplayId), job.taskId);
        ops.sendHotplugDisplay(job.hwcDisplayId, job.width, job.height, job.dpi, false);
        std::lock_guard lock(mutex_);
        taskSlots_.erase(job.taskId);
        hwcToTask_.erase(job.hwcDisplayId);
        return;
    }

    if (ops.sendUpdateDisplayInfo) {
        ops.sendUpdateDisplayInfo(
            vp.wsaDisplayId, job.dpi, 0, 0,
            static_cast<int32_t>(job.width), static_cast<int32_t>(job.height));
    }

    // Prefer in-process system_server WsaBridge VD_MOVE (<1ms, works with ADB=0 & devMode=off!);
    // fall back to `cmd activity` over vsock ADB shell if bridge doesn't support VD_MOVE yet.
    bool movedOk = false;
    bool bridgeHandledMove = false;
    if (ops.queryBridge) {
        const std::string bridgeMove =
            "VD_MOVE " + std::to_string(job.taskId) + " " + std::to_string(vp.androidDisplayId) +
            " " + std::to_string(job.width) + " " + std::to_string(job.height);
        std::string bridgeOut;
        if (ops.queryBridge(bridgeMove, bridgeOut) && bridgeOut != "ERR CMD") {
            bridgeHandledMove = true;
            movedOk = (bridgeOut.rfind("OK VD_MOVE", 0) == 0);
        }
    }
    if (!movedOk && !bridgeHandledMove && ops.runGuestShell) {
        const std::string moveCmd =
            "cmd activity display move-stack " + std::to_string(job.taskId) + " " + std::to_string(vp.androidDisplayId) +
            " && cmd activity task resize " + std::to_string(job.taskId) + " 0 0 " +
            std::to_string(job.width) + " " + std::to_string(job.height);
        std::string moveOut;
        movedOk = ops.runGuestShell(moveCmd, moveOut);
    }
    if (!movedOk) {
        LogClientMessage(
            L"VirtualDisplayManager: move-stack failed for task=%d -> disp=%d; rolling back to Display 0",
            job.taskId, vp.androidDisplayId);
        ops.sendHotplugDisplay(job.hwcDisplayId, job.width, job.height, job.dpi, false);
        std::lock_guard lock(mutex_);
        taskSlots_.erase(job.taskId);
        hwcToTask_.erase(job.hwcDisplayId);
        return;
    }

    if (ops.sendUpdateWindow) {
        ops.sendUpdateWindow(
            job.taskId, vp.wsaDisplayId, 0, 0,
            static_cast<int32_t>(job.width), static_cast<int32_t>(job.height));
    }

    uint32_t pendingW = 0;
    uint32_t pendingH = 0;
    bool needFocusRefresh = false;
    std::wstring finalTitle = job.title;
    std::string finalPkg = job.packageName;
    bool stillAlive = false;
    {
        std::lock_guard lock(mutex_);
        auto it = taskSlots_.find(job.taskId);
        if (it != taskSlots_.end() && it->second.hwcDisplayId == job.hwcDisplayId && generation_ == startGen) {
            it->second.androidDisplayId = vp.androidDisplayId;
            it->second.wsaDisplayId = vp.wsaDisplayId;
            it->second.bound = true;
            it->second.migrating = false;
            pendingW = it->second.pendingResizeW;
            pendingH = it->second.pendingResizeH;
            it->second.pendingResizeW = 0;
            it->second.pendingResizeH = 0;
            if (it->second.pendingFocusRefresh && !it->second.screenRefreshed) {
                it->second.pendingFocusRefresh = false;
                it->second.screenRefreshed = true;
                needFocusRefresh = true;
            }
            finalTitle = it->second.title;
            finalPkg = it->second.packageName;
            wsaToTask_[vp.wsaDisplayId] = job.taskId;
            stillAlive = true;
        }
    }

    if (!stillAlive) {
        ops.sendHotplugDisplay(job.hwcDisplayId, job.width, job.height, job.dpi, false);
        return;
    }

    if (ops.notifyTaskDisplayBound) {
        ops.notifyTaskDisplayBound(
            job.taskId, vp.wsaDisplayId, 0, 0,
            static_cast<int32_t>(job.width), static_cast<int32_t>(job.height),
            finalTitle, finalPkg);
    }

    LogClientMessage(
        L"VirtualDisplayManager: BOUND task=%d -> EMU_display_%llu (androidDisplay=%d wsaDisplay=%llu %ux%u dpi=%u)",
        job.taskId,
        static_cast<unsigned long long>(job.hwcDisplayId),
        vp.androidDisplayId,
        static_cast<unsigned long long>(vp.wsaDisplayId),
        job.width, job.height, job.dpi);

    if (pendingW >= 240u && pendingH >= 240u && (pendingW != job.width || pendingH != job.height)) {
        Job rj{};
        rj.type = JobType::ResizeTask;
        rj.taskId = job.taskId;
        rj.hwcDisplayId = job.hwcDisplayId;
        rj.width = pendingW;
        rj.height = pendingH;
        rj.dpi = job.dpi;
        HandleResizeJob(rj);
    } else if (needFocusRefresh) {
        HandleRefreshScreenJob(job.taskId);
    }
}

void VirtualDisplayManager::HandleRefreshScreenJob(int32_t taskId) noexcept {
    // Run IMMEDIATELY upon cold-boot morph focus (t + 50ms) so the tiny 2px/250ms DisplayManager
    // refresh completes at ~t + 400ms — a full 1.0s BEFORE the 1.43s HLSL water-wave reveal
    // finishes — eliminating any visible post-reveal screen jiggle while still refreshing
    // Chromium Blink's `window.screen` from Display 0 (1920x1080) to EMU_display_N!
    if (!WaitForResizeSettleMs(50, taskId)) {
        return;
    }

    VirtualDisplayHostOps ops;
    int32_t androidDisplayId = -1;
    uint32_t w = 0;
    uint32_t h = 0;
    {
        std::lock_guard lock(mutex_);
        ignoredTasks_.erase(taskId);
        const auto it = taskSlots_.find(taskId);
        if (it == taskSlots_.end() || !it->second.bound || HasPendingResizeOrCloseLocked(taskId)) {
            return;
        }
        androidDisplayId = it->second.androidDisplayId;
        w = it->second.width;
        h = it->second.height;
        ops = ops_;
    }

    if (androidDisplayId <= 0 || w <= 248u || h <= 248u || (!ops.queryBridge && !ops.runGuestShell)) {
        return;
    }

    bool ok = false;
    if (ops.queryBridge) {
        const std::string bridgePulse =
            "VD_PULSE " + std::to_string(androidDisplayId) + " " + std::to_string(w) + " " + std::to_string(h);
        std::string bOut;
        if (ops.queryBridge(bridgePulse, bOut) && bOut.rfind("OK VD_PULSE", 0) == 0) {
            ok = true;
        }
    }
    if (!ok && ops.runGuestShell) {
        const std::string pulseCmd =
            "wm size " + std::to_string(w - 2u) + "x" + std::to_string(h - 2u) +
            " -d " + std::to_string(androidDisplayId) +
            " && sleep 0.25 && wm size reset -d " + std::to_string(androidDisplayId);
        std::string pulseOut;
        ok = ops.runGuestShell(pulseCmd, pulseOut);
    }
    LogClientMessage(
        L"VirtualDisplayManager: focus-triggered screen refresh task=%d disp=%d (%ux%u) ok=%d",
        taskId, androidDisplayId, w, h, ok ? 1 : 0);
}

void VirtualDisplayManager::HandleResizeJob(const Job& job) noexcept {
    // Optimal Zero-Hotplug Live Freeform Resize:
    // EMU_display_N stays fixed at full monitor resolution (maxWidth_ x maxHeight_),
    // so resizing NEVER triggers SendHotplugDisplay, NEVER tears down SurfaceFlinger or
    // DisplayManagerService, and NEVER reallocates client_target KMT handles!
    // Coalesce any newer queued resize in-place and immediately apply exact FREEFORM bounds (<4ms).
    const uint32_t targetW = (std::max)(240u, job.width);
    const uint32_t targetH = (std::max)(240u, job.height);

    VirtualDisplayHostOps ops;
    uint64_t hwcId = 0;
    uint64_t wsaId = 0;
    uint32_t dpi = 160;
    {
        std::lock_guard lock(mutex_);
        auto it = taskSlots_.find(job.taskId);
        if (it == taskSlots_.end() || !it->second.bound) {
            return;
        }
        if (HasPendingResizeOrCloseLocked(job.taskId)) {
            return;
        }
        SlotState& slot = it->second;
        if (slot.width == targetW && slot.height == targetH) {
            return;
        }
        hwcId = slot.hwcDisplayId;
        wsaId = slot.wsaDisplayId;
        dpi = slot.dpi;
        slot.width = targetW;
        slot.height = targetH;
        slot.screenRefreshed = true;
        ops = ops_;
    }

    if (ops.sendUpdateWindow && wsaId != 0) {
        ops.sendUpdateWindow(
            job.taskId, wsaId, 0, 0,
            static_cast<int32_t>(targetW), static_cast<int32_t>(targetH));
    }
    if (ops.sendUpdateDisplayInfo && wsaId != 0) {
        ops.sendUpdateDisplayInfo(
            wsaId, dpi, 0, 0,
            static_cast<int32_t>(targetW), static_cast<int32_t>(targetH));
    }
}

void VirtualDisplayManager::HandleUpdateDpiJob(uint32_t newDpi) noexcept {
    VirtualDisplayHostOps ops;
    uint32_t dispMaxW = 1920u;
    uint32_t dispMaxH = 1080u;
    struct ActiveDisp {
        uint64_t hwcId = 0;
        uint64_t wsaId = 0;
        uint32_t w = 0;
        uint32_t h = 0;
    };
    std::vector<ActiveDisp> active;
    {
        std::lock_guard lock(mutex_);
        ops = ops_;
        dispMaxW = (std::max)(640u, maxWidth_ & ~1u);
        dispMaxH = (std::max)(480u, maxHeight_ & ~1u);
        for (auto& kv : taskSlots_) {
            if (kv.second.bound) {
                kv.second.dpi = newDpi;
                active.push_back({kv.second.hwcDisplayId, kv.second.wsaDisplayId, kv.second.width, kv.second.height});
            }
        }
    }
    for (const auto& d : active) {
        if (ops.sendHotplugDisplay) {
            ops.sendHotplugDisplay(d.hwcId, dispMaxW, dispMaxH, newDpi, true);
        }
        if (ops.sendUpdateDisplayInfo && d.wsaId != 0) {
            ops.sendUpdateDisplayInfo(d.wsaId, newDpi, 0, 0, static_cast<int32_t>(d.w), static_cast<int32_t>(d.h));
        }
    }
}

void VirtualDisplayManager::HandleCloseJob(int32_t taskId, uint64_t hwcId) noexcept {
    VirtualDisplayHostOps ops;
    {
        std::lock_guard lock(mutex_);
        ops = ops_;
    }
    if (hwcId >= kMinVirtualDisplayId && ops.sendHotplugDisplay) {
        ops.sendHotplugDisplay(hwcId, 640, 480, 160, false);
    }
    if (hwcId >= kMinVirtualDisplayId && ops.purgeDisplayCaches) {
        ops.purgeDisplayCaches(hwcId);
    }
    LogClientMessage(
        L"VirtualDisplayManager: UNPLUGGED EMU_display_%llu after task=%d closed",
        static_cast<unsigned long long>(hwcId), taskId);
}

void VirtualDisplayManager::HandleResetStandbyJob(const Job& job) noexcept {
    VirtualDisplayHostOps ops;
    uint64_t startGen = 0;
    {
        std::lock_guard lock(mutex_);
        if (stop_ || !running_ || hwcToTask_.find(job.hwcDisplayId) != hwcToTask_.end()) {
            return; // Another task already claimed this HWC slot
        }
        ops = ops_;
        startGen = generation_;
    }

    if (ops.sendHotplugDisplay) {
        ops.sendHotplugDisplay(job.hwcDisplayId, job.width, job.height, job.dpi, true);
    }
    if (ops.sendUpdateDisplayInfo && job.standbyWsaDisplayId != 0) {
        ops.sendUpdateDisplayInfo(
            job.standbyWsaDisplayId, job.dpi, 0, 0,
            static_cast<int32_t>(job.width), static_cast<int32_t>(job.height));
    }

    std::lock_guard lock(mutex_);
    if (stop_ || !running_ || generation_ != startGen ||
        hwcToTask_.find(job.hwcDisplayId) != hwcToTask_.end() || standby_.valid) {
        return;
    }
    standby_.hwcDisplayId = job.hwcDisplayId;
    standby_.androidDisplayId = job.standbyAndroidDisplayId;
    standby_.wsaDisplayId = job.standbyWsaDisplayId;
    standby_.width = job.width;
    standby_.height = job.height;
    standby_.dpi = job.dpi;
    standby_.valid = true;
    LogClientMessage(
        L"VirtualDisplayManager: reset & parked EMU_display_%llu (androidDisplay=%d %ux%u) in standby pool after task=%d closed",
        static_cast<unsigned long long>(job.hwcDisplayId),
        job.standbyAndroidDisplayId, job.width, job.height, job.taskId);
}

bool VirtualDisplayManager::SelfTest() noexcept {
    // 1. Verify DisplayViewport parser (including prefix collision guard physicalPort=1 vs 10)
    const std::string sampleDump =
        "  mViewports=[DisplayViewport{type=INTERNAL, valid=true, isActive=true, displayId=0, "
        "uniqueId='local:4619827259835644672', physicalPort=0, deviceWidth=1920, deviceHeight=1080}, "
        "DisplayViewport{type=INTERNAL, valid=true, isActive=true, displayId=11, "
        "uniqueId='local:4619827551948147210', physicalPort=10, deviceWidth=500, deviceHeight=500}, "
        "DisplayViewport{type=INTERNAL, valid=true, isActive=true, displayId=3, "
        "uniqueId='local:4619827551948147201', physicalPort=1, deviceWidth=790, deviceHeight=780}]";

    ParsedViewportInfo info{};
    if (!ParseViewportForPort(sampleDump, 1u, info) ||
        info.androidDisplayId != 3 ||
        info.wsaDisplayId != 4619827551948147201ULL ||
        info.deviceWidth != 790u ||
        info.deviceHeight != 780u) {
        return false;
    }

    // 2. Verify full async lifecycle: attach -> move-stack -> resize -> close -> unplug
    std::atomic<int> hotplugOnCount{0};
    std::atomic<int> hotplugOffCount{0};
    std::atomic<int> boundCount{0};
    std::atomic<uint32_t> lastResizeW{0};
    std::atomic<uint32_t> lastResizeH{0};

    VirtualDisplayHostOps ops{};
    ops.getPrimaryWsaDisplayId = []() { return 4619827259835644672ULL; };
    ops.sendHotplugDisplay = [&](uint64_t id, uint32_t w, uint32_t h, uint32_t /*dpi*/, bool conn) {
        if (id != 1u) return false;
        if (conn) {
            hotplugOnCount.fetch_add(1, std::memory_order_relaxed);
            lastResizeW.store(w, std::memory_order_release);
            lastResizeH.store(h, std::memory_order_release);
        } else {
            hotplugOffCount.fetch_add(1, std::memory_order_relaxed);
        }
        return true;
    };
    ops.sendUpdateDisplayInfo = [](uint64_t, uint32_t, int32_t, int32_t, int32_t, int32_t) { return true; };
    ops.sendUpdateWindow = [](int32_t, uint64_t, int32_t, int32_t, int32_t, int32_t) { return true; };
    ops.notifyTaskDisplayBound = [&](int32_t, uint64_t, int32_t, int32_t, int32_t, int32_t, const std::wstring&, const std::string&) {
        boundCount.fetch_add(1, std::memory_order_release);
    };
    ops.runGuestShell = [&](const std::string& cmd, std::string& out) {
        if (cmd.find("dumpsys display") != std::string::npos) {
            out = sampleDump;
        }
        return true;
    };

    VirtualDisplayManager mgr;
    mgr.Start(std::move(ops), 1920, 1080, 160);
    mgr.OnShellTaskEvent(10, 4619827259835644672ULL, 320, 180, 1600, 900, L"Chrome", "com.android.chrome", true);

    for (int i = 0; i < 40 && boundCount.load(std::memory_order_acquire) == 0; ++i) {
        Sleep(10);
    }
    if (boundCount.load(std::memory_order_acquire) != 1 || mgr.GetTaskVirtualDisplayId(10) != 1u) {
        mgr.Stop();
        return false;
    }

    mgr.OnTaskResizeRequested(10, 0, 0, 790, 780);
    for (int i = 0; i < 40 && lastResizeW.load(std::memory_order_acquire) != 790u; ++i) {
        Sleep(15);
    }
    if (lastResizeW.load(std::memory_order_acquire) != 790u || lastResizeH.load(std::memory_order_acquire) != 780u) {
        mgr.Stop();
        return false;
    }

    // Verify pure 1:1 resize: 360x487 maps directly to 360x487 (zero forced supersampling).
    mgr.OnTaskResizeRequested(10, 0, 0, 360, 487);
    for (int i = 0; i < 40 && lastResizeW.load(std::memory_order_acquire) != 360u; ++i) {
        Sleep(15);
    }
    if (lastResizeW.load(std::memory_order_acquire) != 360u || lastResizeH.load(std::memory_order_acquire) != 487u) {
        mgr.Stop();
        return false;
    }

    mgr.OnTaskClosed(10);
    // Task 10 closed at non-default 360x487 -> EMU_display_1 resets to 1280x720 and parks in standby pool!
    int32_t sbAndroid = -1;
    uint64_t sbWsa = 0;
    uint64_t sbHwc = 0;
    for (int i = 0; i < 40 && !mgr.PeekStandbyDisplay(sbAndroid, sbWsa, sbHwc); ++i) {
        Sleep(10);
    }
    if (!mgr.PeekStandbyDisplay(sbAndroid, sbWsa, sbHwc) || sbAndroid != 3 || sbHwc != 1u ||
        lastResizeW.load(std::memory_order_acquire) != 1280u || lastResizeH.load(std::memory_order_acquire) != 720u) {
        mgr.Stop();
        return false;
    }
    // Verify ZERO-MIGRATION direct-display native adoption when task 11 launches directly onto standby!
    const int hotplugBeforeDirect = hotplugOnCount.load(std::memory_order_acquire);
    mgr.OnShellTaskEvent(11, sbWsa, 0, 0, 1280, 720, L"Chrome", "com.android.chrome", true);
    if (mgr.GetTaskVirtualDisplayId(11) != 1u ||
        hotplugOnCount.load(std::memory_order_acquire) != hotplugBeforeDirect) {
        mgr.Stop();
        return false;
    }
    mgr.OnTaskClosed(11);
    // Also verify standby fallback reuse if task 12 spawns on Display 0 first
    const int hotplugBeforeReuse = hotplugOnCount.load(std::memory_order_acquire);
    mgr.OnShellTaskEvent(12, 4619827259835644672ULL, 0, 0, 1280, 720, L"Chrome", "com.android.chrome", true);
    for (int i = 0; i < 40 && boundCount.load(std::memory_order_acquire) < 2; ++i) {
        Sleep(10);
    }
    if (boundCount.load(std::memory_order_acquire) != 2 ||
        hotplugOnCount.load(std::memory_order_acquire) != hotplugBeforeReuse) {
        mgr.Stop();
        return false;
    }
    mgr.OnTaskClosed(12);
    mgr.Stop();
    return hotplugOnCount.load() >= 2 && hotplugOffCount.load() == 1;
}

} // namespace openwsa::devicehost
