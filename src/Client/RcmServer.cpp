#include "RcmServer.h"
#include "../Common/ClientLog.h"
#include "../Common/HostTimeZone.h"
#include "HvSocketProxy.h"
#include "VirtioGpuDevice.h"

#include <hvsocket.h>
#include <shellapi.h>
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>

namespace openwsa::client {

namespace {

std::string FormatHex(const uint8_t* data, size_t len, size_t maxBytes = 64) {
    std::string out;
    const size_t n = std::min(len, maxBytes);
    char buf[4]{};
    for (size_t i = 0; i < n; ++i) {
        std::snprintf(buf, sizeof(buf), "%02X", data[i]);
        if (i > 0) out.push_back(' ');
        out += buf;
    }
    if (len > n) {
        out += " ...";
    }
    return out;
}

void AppendVarint(std::vector<uint8_t>& out, uint64_t v) {
    while (v >= 0x80) {
        out.push_back(static_cast<uint8_t>((v & 0x7Fu) | 0x80u));
        v >>= 7;
    }
    out.push_back(static_cast<uint8_t>(v));
}

void AppendTagVarint(std::vector<uint8_t>& out, uint32_t field, uint64_t val) {
    AppendVarint(out, (static_cast<uint64_t>(field) << 3) | 0u);
    AppendVarint(out, val);
}

void AppendTagBytes(std::vector<uint8_t>& out, uint32_t field, const std::vector<uint8_t>& bytes) {
    AppendVarint(out, (static_cast<uint64_t>(field) << 3) | 2u);
    AppendVarint(out, bytes.size());
    out.insert(out.end(), bytes.begin(), bytes.end());
}

void AppendTagString(std::vector<uint8_t>& out, uint32_t field, const std::string& s) {
    AppendVarint(out, (static_cast<uint64_t>(field) << 3) | 2u);
    AppendVarint(out, s.size());
    out.insert(out.end(), s.begin(), s.end());
}

void AppendTagFloat(std::vector<uint8_t>& out, uint32_t field, float val) {
    AppendVarint(out, (static_cast<uint64_t>(field) << 3) | 5u);
    uint32_t bits = 0;
    std::memcpy(&bits, &val, sizeof(bits));
    out.push_back(static_cast<uint8_t>(bits & 0xFFu));
    out.push_back(static_cast<uint8_t>((bits >> 8) & 0xFFu));
    out.push_back(static_cast<uint8_t>((bits >> 16) & 0xFFu));
    out.push_back(static_cast<uint8_t>((bits >> 24) & 0xFFu));
}

std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string s(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

bool SendExact(SOCKET s, const void* buf, size_t len) noexcept;

bool SendFramed(SOCKET s, const std::vector<uint8_t>& payload) noexcept {
    const uint32_t len = static_cast<uint32_t>(payload.size());
    std::vector<uint8_t> pkt(sizeof(len) + payload.size());
    std::memcpy(pkt.data(), &len, sizeof(len));
    if (!payload.empty()) {
        std::memcpy(pkt.data() + sizeof(len), payload.data(), payload.size());
    }
    return SendExact(s, pkt.data(), pkt.size());
}

bool SendFramedReusable(SOCKET s, const std::vector<uint8_t>& payload, std::vector<uint8_t>& pkt,
                        const std::function<bool(const std::vector<uint8_t>&)>& serial = {}) noexcept {
    const uint32_t len = static_cast<uint32_t>(payload.size());
    pkt.resize(sizeof(len) + payload.size());
    std::memcpy(pkt.data(), &len, sizeof(len));
    if (!payload.empty()) {
        std::memcpy(pkt.data() + sizeof(len), payload.data(), payload.size());
    }
    return serial ? serial(pkt) : SendExact(s, pkt.data(), pkt.size());
}

using AvSetMmThreadCharacteristicsWFn = HANDLE(WINAPI*)(LPCWSTR, LPDWORD);
using AvRevertMmThreadCharacteristicsFn = BOOL(WINAPI*)(HANDLE);

HANDLE BoostInputThreadMmcss(const wchar_t* taskName, DWORD& outTaskIndex) noexcept {
    static HMODULE avrt = LoadLibraryW(L"avrt.dll");
    static auto fnSet = avrt ? reinterpret_cast<AvSetMmThreadCharacteristicsWFn>(
        GetProcAddress(avrt, "AvSetMmThreadCharacteristicsW")) : nullptr;
    if (fnSet) {
        outTaskIndex = 0;
        return fnSet(taskName, &outTaskIndex);
    }
    return nullptr;
}

void RevertInputThreadMmcss(HANDLE hAvrt) noexcept {
    if (!hAvrt) return;
    static HMODULE avrt = GetModuleHandleW(L"avrt.dll");
    static auto fnRev = avrt ? reinterpret_cast<AvRevertMmThreadCharacteristicsFn>(
        GetProcAddress(avrt, "AvRevertMmThreadCharacteristics")) : nullptr;
    if (fnRev) {
        fnRev(hAvrt);
    }
}

int64_t NowQpc() noexcept {
    LARGE_INTEGER li{};
    QueryPerformanceCounter(&li);
    return li.QuadPart;
}

struct ParsedApiHeader {
    uint64_t callId = 0;
    bool isReply = false;
    uint32_t returnCode = 0;
    std::vector<uint8_t> payload;
};

bool ParseVarint(const uint8_t* data, size_t len, size_t& pos, uint64_t& val) noexcept {
    val = 0;
    int shift = 0;
    while (pos < len && shift < 64) {
        const uint8_t b = data[pos++];
        val |= static_cast<uint64_t>(b & 0x7Fu) << shift;
        if ((b & 0x80u) == 0) {
            return true;
        }
        shift += 7;
    }
    return false;
}

bool SkipProtoField(const uint8_t* data, size_t len, size_t& pos, uint32_t wireType) noexcept {
    uint64_t v = 0;
    switch (wireType) {
    case 0: return ParseVarint(data, len, pos, v);
    case 1: if (pos + 8 > len) return false; pos += 8; return true;
    case 2:
        if (!ParseVarint(data, len, pos, v) || v > len - pos) return false;
        pos += static_cast<size_t>(v);
        return true;
    case 5: if (pos + 4 > len) return false; pos += 4; return true;
    default: return false;
    }
}

bool ParseApiMessageHeader(const uint8_t* data, size_t len, ParsedApiHeader& out) {
    size_t pos = 0;
    while (pos < len) {
        uint64_t tag = 0;
        if (!ParseVarint(data, len, pos, tag)) return false;
        const uint32_t field = static_cast<uint32_t>(tag >> 3);
        const uint32_t wire = static_cast<uint32_t>(tag & 7u);
        if (field == 1 && wire == 0) {
            if (!ParseVarint(data, len, pos, out.callId)) return false;
        } else if (field == 2 && wire == 0) {
            uint64_t b = 0;
            if (!ParseVarint(data, len, pos, b)) return false;
            out.isReply = (b != 0);
        } else if (field == 3 && wire == 0) {
            uint64_t rc = 0;
            if (!ParseVarint(data, len, pos, rc)) return false;
            out.returnCode = static_cast<uint32_t>(rc);
        } else if (field == 4 && wire == 2) {
            uint64_t n = 0;
            if (!ParseVarint(data, len, pos, n) || n > len - pos) return false;
            out.payload.assign(data + pos, data + pos + static_cast<size_t>(n));
            pos += static_cast<size_t>(n);
        } else {
            if (!SkipProtoField(data, len, pos, wire)) return false;
        }
    }
    return true;
}

uint32_t ReadProtoFirstEnum(const std::vector<uint8_t>& buf) noexcept {
    size_t pos = 0;
    while (pos < buf.size()) {
        uint64_t tag = 0;
        if (!ParseVarint(buf.data(), buf.size(), pos, tag)) break;
        const uint32_t field = static_cast<uint32_t>(tag >> 3);
        const uint32_t wire = static_cast<uint32_t>(tag & 7u);
        if (field == 1 && wire == 0) {
            uint64_t v = 0;
            if (ParseVarint(buf.data(), buf.size(), pos, v)) return static_cast<uint32_t>(v);
            break;
        }
        if (!SkipProtoField(buf.data(), buf.size(), pos, wire)) break;
    }
    return 0;
}

void BuildApiCallInto(std::vector<uint8_t>& msg, uint64_t callId, const std::vector<uint8_t>& payload) {
    msg.clear();
    AppendTagVarint(msg, 1, callId);
    AppendTagVarint(msg, 2, 0);
    AppendTagVarint(msg, 3, 0);
    if (!payload.empty()) {
        AppendTagBytes(msg, 4, payload);
    }
}

std::vector<uint8_t> BuildApiCall(uint64_t callId, const std::vector<uint8_t>& payload) {
    std::vector<uint8_t> msg;
    BuildApiCallInto(msg, callId, payload);
    return msg;
}

std::vector<uint8_t> BuildApiReply(uint64_t callId, uint32_t returnCode, const std::vector<uint8_t>& payload) {
    std::vector<uint8_t> msg;
    AppendTagVarint(msg, 1, callId);
    AppendTagVarint(msg, 2, 1);
    AppendTagVarint(msg, 3, returnCode);
    if (!payload.empty()) {
        AppendTagBytes(msg, 4, payload);
    }
    return msg;
}

// Snapshot modifier key state on the Win32 UI thread (where GetKeyState is accurate)
// into a compact 7-bit mask so worker send threads never call thread-affine GetKeyState().
uint8_t SnapshotModifierMask() noexcept {
    uint8_t m = 0;
    if (GetKeyState(VK_CONTROL) & 0x8000) m |= (1u << 0);
    if (GetKeyState(VK_SHIFT) & 0x8000)   m |= (1u << 1);
    if (GetKeyState(VK_MENU) & 0x8000)    m |= (1u << 2);
    if (GetKeyState(VK_CAPITAL) & 0x0001) m |= (1u << 3);
    if (GetKeyState(VK_NUMLOCK) & 0x0001) m |= (1u << 4);
    if (GetKeyState(VK_SCROLL) & 0x0001)  m |= (1u << 5);
    if ((GetKeyState(VK_LWIN) & 0x8000) || (GetKeyState(VK_RWIN) & 0x8000)) m |= (1u << 6);
    return m;
}

void AppendModifierKeysFromMask(std::vector<uint8_t>& mk, uint8_t mask) {
    mk.clear();
    AppendTagVarint(mk, 1, (mask & (1u << 0)) ? 1u : 0u);
    AppendTagVarint(mk, 2, (mask & (1u << 1)) ? 1u : 0u);
    AppendTagVarint(mk, 3, (mask & (1u << 2)) ? 1u : 0u);
    AppendTagVarint(mk, 4, (mask & (1u << 3)) ? 1u : 0u);
    AppendTagVarint(mk, 5, (mask & (1u << 4)) ? 1u : 0u);
    AppendTagVarint(mk, 6, (mask & (1u << 5)) ? 1u : 0u);
    AppendTagVarint(mk, 7, (mask & (1u << 6)) ? 1u : 0u);
}

bool ReadHostDarkModePreference() noexcept {
    DWORD val = 0;
    DWORD size = sizeof(val);
    DWORD type = 0;
    if (RegGetValueW(
            HKEY_CURRENT_USER,
            L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
            L"AppsUseLightTheme",
            RRF_RT_REG_DWORD,
            &type,
            &val,
            &size) == ERROR_SUCCESS) {
        return val == 0;
    }
    return true;
}

bool RecvExact(SOCKET s, void* buf, size_t len) noexcept {
    auto* p = static_cast<char*>(buf);
    size_t got = 0;
    while (got < len) {
        const int n = recv(s, p + got, static_cast<int>(len - got), 0);
        if (n <= 0) {
            return false;
        }
        got += static_cast<size_t>(n);
    }
    return true;
}

bool SendExact(SOCKET s, const void* buf, size_t len) noexcept {
    const auto* p = static_cast<const char*>(buf);
    size_t sent = 0;
    while (sent < len) {
        const int n = send(s, p + sent, static_cast<int>(len - sent), 0);
        if (n <= 0) {
            return false;
        }
        sent += static_cast<size_t>(n);
    }
    return true;
}

SOCKET ConnectGuestVsock(const GUID& vmId, uint32_t port) noexcept {
    SOCKET s = socket(AF_HYPERV, SOCK_STREAM, HV_PROTOCOL_RAW);
    if (s == INVALID_SOCKET) {
        return INVALID_SOCKET;
    }
    SOCKADDR_HV addr{};
    addr.Family = AF_HYPERV;
    addr.Reserved = 0;
    addr.VmId = vmId;
    addr.ServiceId = MakeVsockServiceId(port);
    if (connect(s, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR) {
        closesocket(s);
        return INVALID_SOCKET;
    }
    return s;
}

void CloseSocketSafe(SOCKET& s) noexcept {
    if (s != INVALID_SOCKET) {
        closesocket(s);
        s = INVALID_SOCKET;
    }
}

} // namespace

RcmServer::~RcmServer() {
    Stop();
}

void RcmServer::SetGraphicsBackends(VirtioGpuDevice* gpu, IDisplaySink* display) noexcept {
    gpu_ = gpu;
    display_ = display;
}

void RcmServer::SetNetworkInfo(
    const std::wstring& guestIp,
    const std::wstring& hostIp,
    uint32_t prefixLength,
    bool isVirtio) noexcept {
    std::lock_guard lock(channelMutex_);
    guestIp_ = WideToUtf8(guestIp);
    hostIp_ = WideToUtf8(hostIp);
    networkPrefixLength_ = (prefixLength > 0 && prefixLength <= 32) ? prefixLength : 20u;
    isVirtioNetwork_ = isVirtio;
}

void RcmServer::SetSharedTempPath(const std::wstring& sharedTempPath) noexcept {
    std::lock_guard lock(clipboardShmMutex_);
    sharedTempPath_ = sharedTempPath;
}

void RcmServer::SetWindowsUserPath(const std::wstring& windowsUserPath) noexcept {
    std::lock_guard lock(clipboardShmMutex_);
    windowsUserPath_ = windowsUserPath;
}

void RcmServer::SetDisplayConfig(
    uint32_t width,
    uint32_t height,
    uint32_t androidDpi,
    int32_t workLeft,
    int32_t workTop,
    int32_t workRight,
    int32_t workBottom,
    uint32_t refreshRateHz) noexcept {
    std::lock_guard lock(channelMutex_);
    if (width >= 640) displayWidth_ = width;
    if (height >= 480) displayHeight_ = height;
    if (androidDpi >= 120 && androidDpi <= 640) androidDpi_ = androidDpi;
    if (refreshRateHz >= 60 && refreshRateHz <= 240) refreshRateHz_ = refreshRateHz;
    workLeft_ = workLeft;
    workTop_ = workTop;
    workRight_ = workRight > workLeft ? workRight : static_cast<int32_t>(displayWidth_);
    workBottom_ = workBottom > workTop ? workBottom : static_cast<int32_t>(displayHeight_);
}

std::vector<uint8_t> RcmServer::BuildWsaDisplayConfigBytes() const {
    const uint32_t hz = (refreshRateHz_ >= 60 && refreshRateHz_ <= 240) ? refreshRateHz_ : 60u;
    const uint64_t vsyncPeriodNs = (1000000000ULL + hz / 2u) / hz;
    std::vector<uint8_t> cfg;
    AppendTagVarint(cfg, 1, 0);               // id = 0 (primary display)
    AppendTagVarint(cfg, 2, displayWidth_);   // width
    AppendTagVarint(cfg, 3, displayHeight_);  // height
    AppendTagVarint(cfg, 4, vsyncPeriodNs);   // vsync period in ns (matched to host monitor Hz)
    AppendTagVarint(cfg, 5, androidDpi_);     // dpi-x
    AppendTagVarint(cfg, 6, androidDpi_);     // dpi-y
    AppendTagVarint(cfg, 7, 1);               // connected = true
    return cfg;
}

std::vector<uint8_t> RcmServer::BuildCompositionDisplayConfigsPayload() const {
    std::vector<uint8_t> cfg;
    {
        std::lock_guard lock(channelMutex_);
        cfg = BuildWsaDisplayConfigBytes();
    }
    std::vector<uint8_t> gdc;
    AppendTagBytes(gdc, 1, cfg);

    std::vector<uint8_t> comp;
    AppendTagVarint(comp, 1, 1); // GetDisplayConfigs
    AppendTagBytes(comp, 2, gdc);
    return comp;
}

bool RcmServer::BindHvListener(uint32_t vsockPort, SOCKET& outSock) noexcept {
    outSock = socket(AF_HYPERV, SOCK_STREAM, HV_PROTOCOL_RAW);
    if (outSock == INVALID_SOCKET) {
        return false;
    }

    SOCKADDR_HV addr{};
    addr.Family = AF_HYPERV;
    addr.Reserved = 0;
    addr.VmId = vmId_;
    addr.ServiceId = MakeVsockServiceId(vsockPort);

    if (bind(outSock, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR ||
        listen(outSock, 16) == SOCKET_ERROR) {
        const int err = WSAGetLastError();
        LogClientMessage(L"RcmServer bind/listen failed port=0x%X err=%d", vsockPort, err);
        CloseSocketSafe(outSock);
        return false;
    }
    return true;
}

bool RcmServer::Start(const GUID& vmId) noexcept {
    Stop();
    vmId_ = vmId;
    {
        std::wstring shmRoot;
        {
            std::lock_guard lock(clipboardShmMutex_);
            shmRoot = sharedTempPath_;
        }
        cameraHost_.Configure(vmId_, shmRoot, [this](const HostCameraSample& sample) {
            SendCameraSampleCallback(sample);
        });
    }
    stop_.store(false, std::memory_order_release);
    // OpenWSA M1B removes Microsoft's closed-source sysprep_service pause gate:
    // default sysPrepDone_=true so VmHostSession never blocks waiting for legacy SysPrepChannel
    // (HandleSysPrepChannel still responds cleanly if an older vendor.vhdx connects).
    sysPrepDone_.store(true, std::memory_order_release);
    shellConnCount_.store(0, std::memory_order_release);
    compositionConnCount_.store(0, std::memory_order_release);
    lastShellCompGen_.store(0, std::memory_order_release);
    nativeInputConnCount_.store(0, std::memory_order_release);
    nativeTouchscreenReady_.store(false, std::memory_order_release);
    pendingAutoRelaunch_.store(false, std::memory_order_release);
    displayInfoSynced_.store(false, std::memory_order_release);
    primaryWsaDisplayId_.store(0, std::memory_order_release);
    activeTaskId_.store(0, std::memory_order_release);
    leftTouchActive_ = false;
    lastSentMouseStream_ = false;
    lastTouchDispId_ = 0;
    LARGE_INTEGER freq{};
    QueryPerformanceFrequency(&freq);
    qpcFreq_ = (freq.QuadPart > 0) ? freq.QuadPart : 10000000LL;
    {
        std::lock_guard rLock(rttMutex_);
        pendingRtts_.clear();
        nativeRttWindow_.clear();
        nativeRttWindow_.reserve(256);
        legacyRttWindow_.clear();
        legacyRttWindow_.reserve(256);
        nativeRttCount_ = 0;
        nativeRttTotalUs_ = 0;
        nativeRttMinUs_ = UINT64_MAX;
        nativeRttMaxUs_ = 0;
        legacyRttCount_ = 0;
        legacyRttTotalUs_ = 0;
        legacyRttMinUs_ = UINT64_MAX;
        legacyRttMaxUs_ = 0;
    }
    stopEvent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!stopEvent_) {
        return false;
    }

    if (!BindHvListener(kGuestRcmDefaultPort, rcmListener_) && !serialInput_) {
        Stop();
        return false;
    }
    BindHvListener(kGuestRcmSecondaryPort, rcmSecondaryListener_);
    BindHvListener(kGuestGskControlPort, gskListener_);
    BindHvListener(kGuestGskGpuPort, gskGpuListener_);

    if (rcmListener_ != INVALID_SOCKET) {
        rcmThread_ = std::thread([this]() { RcmAcceptLoop(rcmListener_, "RCM_35002"); });
    }
    if (rcmSecondaryListener_ != INVALID_SOCKET) {
        rcmSecondaryThread_ = std::thread([this]() { RcmAcceptLoop(rcmSecondaryListener_, "RCM_35034"); });
    }
    if (gskListener_ != INVALID_SOCKET) {
        gskThread_ = std::thread([this]() { GskAcceptLoop(gskListener_, "GSK_CTRL"); });
    }
    if (gskGpuListener_ != INVALID_SOCKET) {
        gskGpuThread_ = std::thread([this]() { GskAcceptLoop(gskGpuListener_, "GSK_GPU"); });
    }
    inputThread_ = std::thread([this]() { InputSendLoop(); });
    nativeInputThread_ = std::thread([this]() { NativeInputSendLoop(); });
    return true;
}

void RcmServer::Stop() noexcept {
    stop_.store(true, std::memory_order_release);
    if (stopEvent_) {
        SetEvent(stopEvent_);
    }
    {
        std::lock_guard lock(inputQueueMutex_);
        inputQueue_.clear();
    }
    inputQueueCv_.notify_all();
    {
        std::lock_guard lock(nativeInputQueueMutex_);
        nativeInputQueue_.clear();
    }
    nativeInputQueueCv_.notify_all();
    if (inputThread_.joinable()) {
        inputThread_.join();
    }
    if (nativeInputThread_.joinable()) {
        nativeInputThread_.join();
    }
    CloseSocketSafe(rcmListener_);
    CloseSocketSafe(rcmSecondaryListener_);
    CloseSocketSafe(gskListener_);
    CloseSocketSafe(gskGpuListener_);

    {
        std::lock_guard lock(sockMutex_);
        for (SOCKET s : openSockets_) {
            if (s != INVALID_SOCKET) {
                shutdown(s, SD_BOTH);
                closesocket(s);
            }
        }
        openSockets_.clear();
    }

    if (rcmThread_.joinable()) rcmThread_.join();
    if (rcmSecondaryThread_.joinable()) rcmSecondaryThread_.join();
    if (gskThread_.joinable()) gskThread_.join();
    if (gskGpuThread_.joinable()) gskGpuThread_.join();

    {
        std::lock_guard lock(channelMutex_);
        userInputSock_ = INVALID_SOCKET;
        userInputNativeSock_ = INVALID_SOCKET;
        userInputSockAtomic_.store(INVALID_SOCKET, std::memory_order_release);
        userInputNativeSockAtomic_.store(INVALID_SOCKET, std::memory_order_release);
        intentsSock_ = INVALID_SOCKET;
        settingsSock_ = INVALID_SOCKET;
        shellSock_ = INVALID_SOCKET;
        compositionSock_ = INVALID_SOCKET;
        clipboardSock_ = INVALID_SOCKET;
        tsfSock_ = INVALID_SOCKET;
        fileSystemSock_ = INVALID_SOCKET;
        cameraSock_ = INVALID_SOCKET;
    }
    {
        std::lock_guard lock(fileTransferMutex_);
        activeFileTransfers_.clear();
    }
    {
        std::lock_guard lock(clipboardShmMutex_);
        CloseClipboardShmLocked(clientClipShm_);
        CloseClipboardShmLocked(serverClipShm_);
        lastClipTextFromGuest_.clear();
    }
    tsfControlId_.store(0, std::memory_order_release);
    tsfSelBegin_.store(0, std::memory_order_release);
    tsfSelEnd_.store(0, std::memory_order_release);
    tsfFocused_.store(false, std::memory_order_release);
    primaryWsaDisplayId_.store(0, std::memory_order_release);
    displayInfoSynced_.store(false, std::memory_order_release);

    {
        std::unique_lock<std::mutex> lk(workersMutex_);
        workersCv_.wait_for(lk, std::chrono::milliseconds(2000), [this]() { return activeWorkers_ == 0; });
    }

    audioOut_.Stop();
    audioIn_.Stop();
    cameraHost_.Stop();

    if (stopEvent_) {
        CloseHandle(stopEvent_);
        stopEvent_ = nullptr;
    }
}

void RcmServer::TrackSocket(SOCKET s) noexcept {
    std::lock_guard lock(sockMutex_);
    openSockets_.push_back(s);
}

void RcmServer::BeginWorker() noexcept {
    std::lock_guard lock(workersMutex_);
    ++activeWorkers_;
}

void RcmServer::EndWorker() noexcept {
    std::lock_guard lock(workersMutex_);
    if (activeWorkers_ > 0) {
        --activeWorkers_;
    }
    if (activeWorkers_ == 0) {
        workersCv_.notify_all();
    }
}

void RcmServer::RcmAcceptLoop(SOCKET listener, const char* label) noexcept {
    WSAEVENT acceptEvt = WSACreateEvent();
    if (acceptEvt == WSA_INVALID_EVENT) {
        return;
    }
    WSAEventSelect(listener, acceptEvt, FD_ACCEPT);
    HANDLE waits[2] = {stopEvent_, acceptEvt};

    while (!stop_.load(std::memory_order_acquire)) {
        const DWORD rc = WaitForMultipleObjects(2, waits, FALSE, INFINITE);
        if (rc == WAIT_OBJECT_0 || rc == WAIT_FAILED) {
            break;
        }
        WSANETWORKEVENTS nev{};
        WSAEnumNetworkEvents(listener, acceptEvt, &nev);
        for (;;) {
            SOCKET client = accept(listener, nullptr, nullptr);
            if (client == INVALID_SOCKET) {
                break;
            }
            u_long blocking = 0;
            WSAEventSelect(client, nullptr, 0);
            ioctlsocket(client, FIONBIO, &blocking);
            TrackSocket(client);
            LogClientMessage(L"RcmServer accepted %hs control connection", label);
            BeginWorker();
            std::thread([this, client, label]() {
                HandleRcmClient(client, label);
                EndWorker();
            }).detach();
        }
    }
    WSACloseEvent(acceptEvt);
}

void RcmServer::GskAcceptLoop(SOCKET listener, const char* label) noexcept {
    WSAEVENT acceptEvt = WSACreateEvent();
    if (acceptEvt == WSA_INVALID_EVENT) {
        return;
    }
    WSAEventSelect(listener, acceptEvt, FD_ACCEPT);
    HANDLE waits[2] = {stopEvent_, acceptEvt};

    while (!stop_.load(std::memory_order_acquire)) {
        const DWORD rc = WaitForMultipleObjects(2, waits, FALSE, INFINITE);
        if (rc == WAIT_OBJECT_0 || rc == WAIT_FAILED) {
            break;
        }
        WSANETWORKEVENTS nev{};
        WSAEnumNetworkEvents(listener, acceptEvt, &nev);
        for (;;) {
            SOCKET client = accept(listener, nullptr, nullptr);
            if (client == INVALID_SOCKET) {
                break;
            }
            u_long blocking = 0;
            WSAEventSelect(client, nullptr, 0);
            ioctlsocket(client, FIONBIO, &blocking);
            TrackSocket(client);
            LogClientMessage(L"RcmServer accepted %hs stream connection", label);
            BeginWorker();
            std::thread([this, client, label]() {
                HandleGskClient(client, label);
                EndWorker();
            }).detach();
        }
    }
    WSACloseEvent(acceptEvt);
}

void RcmServer::HandleGskClient(SOCKET client, const char* label) noexcept {
    int channelId = gpu_ ? gpu_->CreateGskChannel() : -1;
    if (channelId < 0) {
        LogClientMessage(L"GSK[%hs] rejected: gfxstream backend not ready", label);
        closesocket(client);
        return;
    }

    uint8_t packet[0x30]{};
    uint64_t ops = 0;
    while (!stop_.load(std::memory_order_acquire)) {
        if (!RecvExact(client, packet, sizeof(packet))) {
            break;
        }
        gpu_->ProcessGskChannelOp(channelId, packet, static_cast<uint32_t>(sizeof(packet)));
        ++ops;
        if (ops <= 3) {
            LogClientMessage(L"GSK[%hs] chan=%d op #%llu", label, channelId, static_cast<unsigned long long>(ops));
        }
        if (!SendExact(client, packet, sizeof(packet))) {
            break;
        }
    }

    gpu_->CloseGskChannel(channelId);
    closesocket(client);
}

void RcmServer::HandleRcmClient(SOCKET client, const char* label) noexcept {
    // Packet layout observed from librcm.so!createSocketClientForChannel:
    //   uint32_t totalSize; uint32_t msgType; uint32_t res0; uint32_t vsockPort;
    //   uint32_t nameLen; uint32_t res1; char channelName[nameLen + 1];
    while (!stop_.load(std::memory_order_acquire)) {
        uint32_t hdr[6]{};
        if (!RecvExact(client, hdr, sizeof(hdr))) {
            break;
        }
        const uint32_t totalSize = hdr[0];
        const uint32_t msgType = hdr[1];
        const uint32_t vsockPort = hdr[3];
        const uint32_t nameLen = hdr[4];

        if (totalSize == 0x2D2D2D2Du) {
            // Secondary port 35034 carries text logcat stream ("----...")
            wchar_t dumpPath[MAX_PATH]{};
            HANDLE hLog = INVALID_HANDLE_VALUE;
            if (GetEnvironmentVariableW(L"OPENWSA_DUMP_LOGCAT", dumpPath, MAX_PATH) > 0 && dumpPath[0] != L'\0') {
                hLog = CreateFileW(dumpPath, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                   nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
                if (hLog != INVALID_HANDLE_VALUE) {
                    DWORD w = 0;
                    WriteFile(hLog, hdr, static_cast<DWORD>(sizeof(hdr)), &w, nullptr);
                }
            }
            char drain[1024];
            int n = 0;
            while (!stop_.load(std::memory_order_acquire) && (n = recv(client, drain, sizeof(drain), 0)) > 0) {
                if (hLog != INVALID_HANDLE_VALUE) {
                    DWORD w = 0;
                    WriteFile(hLog, drain, static_cast<DWORD>(n), &w, nullptr);
                }
            }
            if (hLog != INVALID_HANDLE_VALUE) CloseHandle(hLog);
            break;
        }
        if (totalSize < sizeof(hdr) || totalSize > 4096) {
            const std::string hex = FormatHex(reinterpret_cast<const uint8_t*>(hdr), sizeof(hdr));
            LogClientMessage(L"RCM[%hs] non-standard header hex=[%hs]", label, hex.c_str());
            break;
        }
        const size_t bodyBytes = static_cast<size_t>(totalSize) - sizeof(hdr);
        std::string body(bodyBytes, '\0');
        if (bodyBytes > 0 && !RecvExact(client, body.data(), bodyBytes)) {
            break;
        }
        const size_t cleanLen = std::min<size_t>(nameLen, body.size());
        std::string channelName(body.data(), cleanLen);

        LogClientMessage(
            L"RCM[%hs] createChannel type=%u port=0x%08X name=%hs",
            label,
            msgType,
            vsockPort,
            channelName.c_str());

        if (msgType == 1 && vsockPort != 0) {
            SOCKET ch = ConnectGuestVsock(vmId_, vsockPort);
            if (ch != INVALID_SOCKET) {
                TrackSocket(ch);
                if (channelName == "SysPrepChannel" || channelName == "SysPrep") {
                    BeginWorker();
                    std::thread([this, ch]() {
                        HandleSysPrepChannel(ch);
                        EndWorker();
                    }).detach();
                } else {
                    BeginWorker();
                    std::thread([this, ch, channelName]() {
                        HandleApiChannelMonitor(ch, channelName);
                        EndWorker();
                    }).detach();
                }
            } else {
                LogClientMessage(
                    L"RCM ConnectGuestVsock failed port=0x%08X err=%d",
                    vsockPort,
                    WSAGetLastError());
            }
        }
    }
}

void RcmServer::HandleSysPrepChannel(SOCKET ch) noexcept {
    // Guest init starts sysprep_service at current_phase=0 and waits for Host to send SysPrepMessage(2)
    // FIRST so init advances vendor.sysprep.start_phase=1 -> current_phase=1 (then guest replies 3).
    const uint8_t frame[] = {
        0x0A, 0x00, 0x00, 0x00, // uint32 length = 10
        0x08, 0x01,             // ApiMessageHeader.callId = 1
        0x10, 0x00,             // ApiMessageHeader.isReply = false
        0x18, 0x00,             // ApiMessageHeader.returnCode = 0
        0x22, 0x02, 0x08, 0x02  // ApiMessageHeader.payload (field 4) = SysPrepMessage{ type = 2 }
    };
    if (SendExact(ch, frame, sizeof(frame))) {
        sysPrepDone_.store(true, std::memory_order_release);
        LogClientMessage(L"SysPrep start_phase=1 sent cleanly!");
    } else {
        LogClientMessage(L"SysPrep SendExact failed err=%d", WSAGetLastError());
        return;
    }

    // Drain & acknowledge subsequent SysPrep messages until stop.
    while (!stop_.load(std::memory_order_acquire)) {
        uint32_t inLen = 0;
        if (!RecvExact(ch, &inLen, sizeof(inLen)) || inLen == 0 || inLen > 4096) {
            break;
        }
        std::vector<uint8_t> inBuf(inLen);
        if (!RecvExact(ch, inBuf.data(), inLen)) {
            break;
        }
        const std::string hex = FormatHex(inBuf.data(), inLen);
        LogClientMessage(L"SysPrep rx len=%u hex=[%hs]", inLen, hex.c_str());

        ParsedApiHeader hdr;
        if (ParseApiMessageHeader(inBuf.data(), inBuf.size(), hdr) && !hdr.isReply) {
            SendFramed(ch, BuildApiReply(hdr.callId, 0, hdr.payload));
        }
    }
}

void RcmServer::HandleApiChannelMonitor(SOCKET ch, std::string channelName) noexcept {
    bool resetDisplayForSoftReboot = false;
    bool clearD3dCachesOnly = false;
    bool syncHostClipboard = false;
    {
        std::lock_guard lock(channelMutex_);
        if (channelName == "UserInput") {
            userInputSock_ = ch;
            userInputSockAtomic_.store(ch, std::memory_order_release);
        } else if (channelName == "UserInputNative") {
            userInputNativeSock_ = ch;
            userInputNativeSockAtomic_.store(ch, std::memory_order_release);
            const uint32_t gen = nativeInputConnCount_.fetch_add(1, std::memory_order_acq_rel) + 1;
            SendCreateDefaultTouchscreenLocked(ch, displayWidth_, displayHeight_);
            nativeTouchscreenReady_.store(true, std::memory_order_release);
            LogClientMessage(L"UserInputNative: connected (#%u) — created /dev/uinput virtual touchscreen %ux%u",
                gen, displayWidth_, displayHeight_);
        } else if (channelName == "AudioControl") {
            audioControlConnCount_.fetch_add(1, std::memory_order_acq_rel);
        } else if (channelName == "Shell") {
            shellSock_ = ch;
            const uint32_t gen = shellConnCount_.fetch_add(1, std::memory_order_acq_rel) + 1;
            const uint32_t compGen = compositionConnCount_.load(std::memory_order_acquire);
            const uint32_t prevCompGen = lastShellCompGen_.exchange(compGen, std::memory_order_acq_rel);
            const uint32_t audioGen = audioControlConnCount_.load(std::memory_order_acquire);
            const uint32_t prevAudioGen = lastShellAudioGen_.exchange(audioGen, std::memory_order_acq_rel);
            const bool userInputDropped = (userInputSock_ == INVALID_SOCKET);
            if (gen > 1) {
                displayInfoSynced_.store(false, std::memory_order_release);
                if (compGen > prevCompGen || audioGen > prevAudioGen || userInputDropped) {
                    // True Android framework / SurfaceFlinger soft-reboot (SurfaceFlinger crashes restart
                    // zygote + system_server + audioserver + WsaUserApp while hwcomposer stays alive!).
                    // Wipe stale zombie windows & D3D texture handles and auto-relaunch the active app.
                    primaryWsaDisplayId_.store(0, std::memory_order_release);
                    activeTaskId_.store(0, std::memory_order_release);
                    if (!lastLaunchedUri_.empty()) {
                        pendingAutoRelaunch_.store(true, std::memory_order_release);
                    }
                    resetDisplayForSoftReboot = true;
                    LogClientMessage(
                        L"RcmServer: Android framework/SurfaceFlinger soft-reboot detected (Shell #%u, Comp %u->%u, Audio %u->%u, inputDrop=%d) — resetting zombie windows",
                        gen, prevCompGen, compGen, prevAudioGen, audioGen, userInputDropped ? 1 : 0);
                } else {
                    // SystemUI-only crash/restart (e.g. NotificationRedirectionHandler NPE) while SurfaceFlinger,
                    // audioserver, WsaUserApp, and Android app tasks stayed alive: preserve live Windows HWNDs!
                    LogClientMessage(L"RcmServer: SystemUI Shell reconnected (#%u, Composition #%u, Audio #%u unchanged) — preserving live windows", gen, compGen, audioGen);
                }
            }
        } else if (channelName == "Composition") {
            compositionSock_ = ch;
            const uint32_t gen = compositionConnCount_.fetch_add(1, std::memory_order_acq_rel) + 1;
            if (gen > 1) {
                clearD3dCachesOnly = true;
                LogClientMessage(L"RcmServer: Composition channel reconnected (#%u) — clearing stale D3D texture caches", gen);
            }
        } else if (channelName == "Clipboard") {
            clipboardSock_ = ch;
            syncHostClipboard = true;
            LogClientMessage(L"Clipboard: bidirectional sync channel connected");
        } else if (channelName == "TSF") {
            SOCKET staleTsf = tsfSock_;
            tsfSock_ = ch;
            tsfControlId_.store(0, std::memory_order_release);
            tsfSelBegin_.store(0, std::memory_order_release);
            tsfSelEnd_.store(0, std::memory_order_release);
            tsfFocused_.store(false, std::memory_order_release);
            if (staleTsf != INVALID_SOCKET && staleTsf != ch) {
                shutdown(staleTsf, SD_BOTH);
            }
            LogClientMessage(L"TSF: Windows IME channel connected (replacedStale=%d)", staleTsf != INVALID_SOCKET ? 1 : 0);
        } else if (channelName == "FileSystem") {
            fileSystemSock_ = ch;
            LogClientMessage(L"FileSystem: host folder sharing channel connected");
        } else if (channelName == "Camera") {
            cameraSock_ = ch;
            LogClientMessage(L"Camera: Windows Media Foundation camera channel connected");
        } else if (channelName == "Intents") {
            intentsSock_ = ch;
            intentsConnected_.store(true, std::memory_order_release);
            // SystemApp initialization is now complete; notify Android that host network is online.
            if (settingsSock_ != INVALID_SOCKET) {
                SendNetworkConfigLocked(settingsSock_, true);
            }
            if (pendingAutoRelaunch_.exchange(false, std::memory_order_acq_rel) &&
                pendingLaunches_.empty() && !lastLaunchedUri_.empty()) {
                LogClientMessage(L"RcmServer: auto-relaunching '%ls' after Android framework soft-reboot",
                    lastLaunchedUri_.c_str());
                pendingLaunches_.push_back(lastLaunchedUri_);
            }
            DispatchPendingLaunchesLocked();
        } else if (channelName == "Settings") {
            settingsSock_ = ch;
            const uint64_t cid = nextCallId_.fetch_add(1, std::memory_order_relaxed);
            std::vector<uint8_t> actId;
            AppendTagString(actId, 1, "openwsa-syncall-" + std::to_string(cid));
            const std::string hostLocale = openwsa::common::QueryHostLocaleUtf8();
            const std::string hostTz = openwsa::common::QueryHostIanaTimeZoneUtf8();
            std::vector<uint8_t> lang;
            AppendTagString(lang, 1, hostLocale);
            if (_stricmp(hostLocale.c_str(), "en-US") != 0) {
                AppendTagString(lang, 1, "en-US");
            }
            AppendTagVarint(lang, 2, 0);
            std::vector<uint8_t> dt;
            AppendTagVarint(dt, 1, 1);
            AppendTagVarint(dt, 2, static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::system_clock::now().time_since_epoch()).count()));
            AppendTagString(dt, 3, hostTz);
            LogClientMessage(L"Settings: preparing SyncAll(locale=%hs, tz=%hs)",
                hostLocale.c_str(), hostTz.c_str());
            std::vector<uint8_t> bTrue;
            AppendTagVarint(bTrue, 1, 1);
            std::vector<uint8_t> bFalse;
            AppendTagVarint(bFalse, 1, 0);

            // Start with is_connected=false during SyncAll so SystemApp's waitForNetworkReady()
            // returns immediately (avoiding the 30-second captive-portal validation timeout).
            // Once Intents connects (~1-2s later), we push NetworkConfiguration(is_connected=true).
            std::vector<uint8_t> net;
            AppendTagVarint(net, 1, 0); // is_connected = false initially
            AppendTagVarint(net, 2, 0); // is_metered = false
            AppendTagVarint(net, 3, isVirtioNetwork_ ? 1u : 0u); // is_virtio (0=NAT static IP, 1=VirtIO/Mirrored DHCP)
            AppendTagVarint(net, 4, 0); // is_roaming = false
            if (!guestIp_.empty()) {
                AppendTagString(net, 5, guestIp_);
            }
            if (!hostIp_.empty()) {
                AppendTagString(net, 6, hostIp_);
            }
            if (!guestIp_.empty()) {
                AppendTagVarint(net, 7, networkPrefixLength_);
            }

            std::vector<uint8_t> textScale;
            AppendTagFloat(textScale, 1, 1.0f);
            std::vector<uint8_t> notifDur;
            AppendTagVarint(notifDur, 1, 5000);
            std::vector<uint8_t> captions;
            AppendTagVarint(captions, 1, 0);
            AppendTagFloat(captions, 2, 1.0f);
            AppendTagVarint(captions, 3, 0xFFFFFFFFu);
            AppendTagVarint(captions, 4, 0xFF000000u);
            AppendTagVarint(captions, 5, 0xFF000000u);
            AppendTagVarint(captions, 6, 0);
            AppendTagVarint(captions, 7, 0);

            const bool hostDark = ReadHostDarkModePreference();
            std::vector<uint8_t> syncAll;
            AppendTagVarint(syncAll, 1, 0); // SyncAll
            AppendTagBytes(syncAll, 2, actId);
            AppendTagBytes(syncAll, 4, lang);
            AppendTagBytes(syncAll, 5, dt);
            AppendTagBytes(syncAll, 6, hostDark ? bTrue : bFalse); // DarkMode
            AppendTagBytes(syncAll, 7, textScale);
            AppendTagBytes(syncAll, 8, bTrue); // Animations
            AppendTagBytes(syncAll, 9, notifDur);
            AppendTagBytes(syncAll, 10, bFalse); // HighContrast
            AppendTagBytes(syncAll, 11, captions);
            AppendTagBytes(syncAll, 12, bFalse); // ScreenReader
            AppendTagBytes(syncAll, 13, devMode_.load(std::memory_order_acquire) ? bTrue : bFalse);
            AppendTagBytes(syncAll, 14, bFalse); // BatterySaver
            AppendTagBytes(syncAll, 15, bFalse); // LocationAccess = Allowed(0)
            AppendTagBytes(syncAll, 19, bFalse); // UiaBridge
            AppendTagBytes(syncAll, 21, net);
            AppendTagBytes(syncAll, 22, bFalse); // CameraAccess = Allowed(0)
            AppendTagBytes(syncAll, 23, bFalse); // MicrophoneAccess = Allowed(0)
            AppendTagBytes(syncAll, 24, bTrue);  // StayAwake
            SendFramed(ch, BuildApiCall(cid, syncAll));
        } else if (channelName == "Apps") {
            const uint64_t cid = nextCallId_.fetch_add(1, std::memory_order_relaxed);
            std::vector<uint8_t> actId;
            AppendTagString(actId, 1, "openwsa-shims-" + std::to_string(cid));
            std::vector<uint8_t> shims;
            std::vector<uint8_t> appsMsg;
            AppendTagVarint(appsMsg, 1, 5); // SyncCompatShims
            AppendTagBytes(appsMsg, 2, actId);
            AppendTagBytes(appsMsg, 8, shims);
            SendFramed(ch, BuildApiCall(cid, appsMsg));

            // Immediately request installed Android app list + PNG icons to sync Start Menu shortcuts
            const uint64_t listCid = nextCallId_.fetch_add(1, std::memory_order_relaxed);
            std::vector<uint8_t> listActId;
            AppendTagString(listActId, 1, "openwsa-apps-list-" + std::to_string(listCid));
            std::vector<uint8_t> listMsg;
            AppendTagVarint(listMsg, 1, 1); // GetList
            AppendTagBytes(listMsg, 2, listActId);
            SendFramed(ch, BuildApiCall(listCid, listMsg));
            LogClientMessage(L"Apps: sent SyncCompatShims + GetList (callId=%llu)", static_cast<unsigned long long>(listCid));
        }
    }

    if (resetDisplayForSoftReboot) {
        GuestRestartCallback restartCb;
        {
            std::lock_guard obsLock(shellObserverMutex_);
            restartCb = onGuestRestart_;
        }
        if (restartCb) {
            restartCb();
        }
        if (display_) {
            display_->ResetForGuestRestart();
        }
    } else if (clearD3dCachesOnly && display_) {
        display_->ClearLayerCaches();
    }
    if (syncHostClipboard) {
        {
            std::lock_guard lock(clipboardShmMutex_);
            lastClipTextFromGuest_.clear();
        }
        if (display_) {
            display_->SyncHostClipboardNow();
        }
    }

    const uint32_t maxMsgLen = (channelName == "Apps")
        ? (16u * 1024u * 1024u)
        : ((channelName == "Notification") ? (4u * 1024u * 1024u) : 65536u);
    int logged = 0;
    while (!stop_.load(std::memory_order_acquire)) {
        uint32_t inLen = 0;
        if (!RecvExact(ch, &inLen, sizeof(inLen)) || inLen == 0 || inLen > maxMsgLen) {
            break;
        }
        std::vector<uint8_t> inBuf(inLen);
        if (!RecvExact(ch, inBuf.data(), inLen)) {
            break;
        }
        if (logged < 8) {
            ++logged;
            const std::string hex = FormatHex(inBuf.data(), inLen);
            LogClientMessage(L"API[%hs] rx #%d len=%u hex=[%hs]", channelName.c_str(), logged, inLen, hex.c_str());
        }

        if (channelName == "Composition") {
            ParsedApiHeader hdr;
            if (ParseApiMessageHeader(inBuf.data(), inBuf.size(), hdr) && !hdr.isReply) {
                const uint32_t msgType = ReadProtoFirstEnum(hdr.payload);
                if (msgType == 1) {
                    const auto reply = BuildApiReply(hdr.callId, 0, BuildCompositionDisplayConfigsPayload());
                    uint32_t w = 0, h = 0, dpi = 0, hz = 60;
                    {
                        std::lock_guard lock(channelMutex_);
                        w = displayWidth_;
                        h = displayHeight_;
                        dpi = androidDpi_;
                        hz = refreshRateHz_;
                    }
                    {
                        std::lock_guard sendLock(compositionSendMutex_);
                        SendFramed(ch, reply);
                    }
                    LogClientMessage(L"Composition GetDisplayConfigs replied (%ux%u@%uHz dpi=%u)", w, h, hz, dpi);
                } else {
                    if (msgType == 2 && display_) {
                        HandleCompositionPresent(hdr.payload);
                    } else if (msgType == 4 && display_) {
                        HandleCompositionDestroyLayer(hdr.payload);
                    }
                    std::vector<uint8_t> comp;
                    AppendTagVarint(comp, 1, msgType);
                    std::lock_guard sendLock(compositionSendMutex_);
                    SendFramed(ch, BuildApiReply(hdr.callId, 0, comp));
                }
            }
        } else if (channelName == "Shell") {
            ParsedApiHeader hdr;
            if (ParseApiMessageHeader(inBuf.data(), inBuf.size(), hdr)) {
                HandleShellMessage(ch, hdr.callId, hdr.isReply, hdr.payload);
            }
        } else if (channelName == "Clipboard") {
            ParsedApiHeader hdr;
            if (ParseApiMessageHeader(inBuf.data(), inBuf.size(), hdr)) {
                HandleClipboardMessage(ch, hdr.callId, hdr.isReply, hdr.payload);
            }
        } else if (channelName == "TSF") {
            ParsedApiHeader hdr;
            if (ParseApiMessageHeader(inBuf.data(), inBuf.size(), hdr)) {
                HandleTsfMessage(ch, hdr.callId, hdr.isReply, hdr.payload);
            }
        } else if (channelName == "FileSystem") {
            ParsedApiHeader hdr;
            if (ParseApiMessageHeader(inBuf.data(), inBuf.size(), hdr)) {
                HandleFileSystemMessage(ch, hdr.callId, hdr.isReply, hdr.payload);
            }
        } else if (channelName == "Apps") {
            ParsedApiHeader hdr;
            if (ParseApiMessageHeader(inBuf.data(), inBuf.size(), hdr)) {
                HandleAppsMessage(ch, hdr.callId, hdr.isReply, hdr.payload);
            }
        } else if (channelName == "Notification") {
            ParsedApiHeader hdr;
            if (ParseApiMessageHeader(inBuf.data(), inBuf.size(), hdr)) {
                HandleNotificationMessage(ch, hdr.callId, hdr.isReply, hdr.payload);
            }
        } else if (channelName == "Camera") {
            ParsedApiHeader hdr;
            if (ParseApiMessageHeader(inBuf.data(), inBuf.size(), hdr)) {
                HandleCameraMessage(ch, hdr.callId, hdr.isReply, hdr.payload);
            }
        } else if (channelName == "AudioOut") {
            audioOut_.SubmitPacket(inBuf.data(), inBuf.size());
        } else if (channelName == "AudioIn") {
            HandleAudioInRequest(ch, inBuf);
        } else if (channelName == "AudioControl") {
            // AudioControlMessage { 1: type(1=req,2=resp), 2: id, 3: request { 1: code, 2: param }, 4: response { 1: code, 2: result, 3: value } }
            size_t pos = 0;
            uint64_t type = 0, id = 0, code = 0;
            while (pos < inBuf.size()) {
                uint64_t tag = 0;
                if (!ParseVarint(inBuf.data(), inBuf.size(), pos, tag)) break;
                const uint32_t f = static_cast<uint32_t>(tag >> 3);
                const uint32_t w = static_cast<uint32_t>(tag & 7u);
                if (f == 1 && w == 0) ParseVarint(inBuf.data(), inBuf.size(), pos, type);
                else if (f == 2 && w == 0) ParseVarint(inBuf.data(), inBuf.size(), pos, id);
                else if (f == 3 && w == 2) {
                    uint64_t subLen = 0;
                    if (!ParseVarint(inBuf.data(), inBuf.size(), pos, subLen) || subLen > inBuf.size() - pos) break;
                    code = ReadProtoFirstEnum(std::vector<uint8_t>(inBuf.begin() + pos, inBuf.begin() + pos + static_cast<size_t>(subLen)));
                    pos += static_cast<size_t>(subLen);
                } else {
                    if (!SkipProtoField(inBuf.data(), inBuf.size(), pos, w)) break;
                }
            }
            if (type == 1) {
                uint32_t val = 0;
                switch (code) {
                case 5:  val = 48000; break; // GetSampleRate
                case 7:  val = 0x3;   break; // GetChannelMask (AUDIO_CHANNEL_OUT_STEREO)
                case 8:  val = 1;     break; // GetFormat (AUDIO_FORMAT_PCM_16_BIT)
                case 9:  val = 20;    break; // GetLatency (ms)
                case 11: val = 48000; break; // GetInputSampleRate
                case 12: val = 1024;  break; // GetInputBufferSize (frames = 4096 bytes @ 2ch 16-bit)
                case 13: val = 0xC;   break; // GetInputChannelMask (AUDIO_CHANNEL_IN_STEREO)
                case 14: val = 1;     break; // GetInputFormat (AUDIO_FORMAT_PCM_16_BIT)
                case 15: // StartInputCapture
                    audioIn_.Start();
                    val = 0;
                    break;
                case 16: // StopInputCapture
                    audioIn_.Stop();
                    val = 0;
                    break;
                default: val = 0;     break;
                }
                std::vector<uint8_t> resp;
                AppendTagVarint(resp, 1, code);
                AppendTagVarint(resp, 2, 0);   // error_code = 0 (S_OK)
                AppendTagVarint(resp, 3, val);
                std::vector<uint8_t> msg;
                AppendTagVarint(msg, 1, 2); // Response
                AppendTagVarint(msg, 2, id);
                AppendTagBytes(msg, 4, resp);
                SendFramed(ch, msg);
            }
        } else if (channelName == "UserInput") {
            ParsedApiHeader hdr;
            if (ParseApiMessageHeader(inBuf.data(), inBuf.size(), hdr) && hdr.isReply) {
                RecordInputCallReply(hdr.callId, false);
            }
        } else if (channelName == "UserInputNative") {
            ParsedApiHeader hdr;
            if (ParseApiMessageHeader(inBuf.data(), inBuf.size(), hdr) && hdr.isReply) {
                RecordInputCallReply(hdr.callId, true);
            }
        } else {
            ParsedApiHeader hdr;
            if (ParseApiMessageHeader(inBuf.data(), inBuf.size(), hdr) && !hdr.isReply) {
                const uint32_t msgType = ReadProtoFirstEnum(hdr.payload);
                std::vector<uint8_t> replyMsg;
                AppendTagVarint(replyMsg, 1, msgType);
                if (channelName == "Settings" || channelName == "Clipboard" || channelName == "Apps" ||
                    channelName == "FileSystem" || channelName == "Wns") {
                    std::vector<uint8_t> actId;
                    AppendTagString(actId, 1, "00000000-0000-0000-0000-000000000000");
                    std::vector<uint8_t> okRes;
                    AppendTagVarint(okRes, 1, 1);
                    AppendTagBytes(replyMsg, 2, actId);
                    if (channelName == "Settings" || channelName == "Clipboard") {
                        AppendTagBytes(replyMsg, 3, okRes);
                    } else if (channelName == "Apps") {
                        AppendTagBytes(replyMsg, 5, okRes);
                    }
                }
                std::lock_guard lock(channelMutex_);
                SendFramed(ch, BuildApiReply(hdr.callId, 0, replyMsg));
            }
        }
    }

    std::lock_guard lock(channelMutex_);
    if (userInputSock_ == ch) {
        userInputSock_ = INVALID_SOCKET;
        userInputSockAtomic_.store(INVALID_SOCKET, std::memory_order_release);
    }
    if (userInputNativeSock_ == ch) {
        userInputNativeSock_ = INVALID_SOCKET;
        userInputNativeSockAtomic_.store(INVALID_SOCKET, std::memory_order_release);
        nativeTouchscreenReady_.store(false, std::memory_order_release);
    }
    if (intentsSock_ == ch) {
        intentsSock_ = INVALID_SOCKET;
        intentsConnected_.store(false, std::memory_order_release);
    }
    if (settingsSock_ == ch) settingsSock_ = INVALID_SOCKET;
    if (shellSock_ == ch) shellSock_ = INVALID_SOCKET;
    if (compositionSock_ == ch) compositionSock_ = INVALID_SOCKET;
    if (clipboardSock_ == ch) clipboardSock_ = INVALID_SOCKET;
    if (tsfSock_ == ch) {
        tsfSock_ = INVALID_SOCKET;
        tsfFocused_.store(false, std::memory_order_release);
    }
}

void RcmServer::QueueLaunchUri(const std::wstring& uriOrPkg) noexcept {
    if (uriOrPkg.empty()) {
        return;
    }
    std::lock_guard lock(channelMutex_);
    lastLaunchedUri_ = uriOrPkg;
    if (intentsSock_ != INVALID_SOCKET && !stop_.load(std::memory_order_acquire)) {
        SendLaunchIntentLocked(intentsSock_, uriOrPkg);
    } else {
        pendingLaunches_.push_back(uriOrPkg);
    }
}

void RcmServer::CancelPendingLaunches() noexcept {
    std::lock_guard lock(channelMutex_);
    const size_t dropped = pendingLaunches_.size();
    pendingLaunches_.clear();
    lastLaunchedUri_.clear();
    LogClientMessage(L"RcmServer: cancelled pending app launches (dropped=%zu)", dropped);
}

bool RcmServer::ApplyDeveloperMode(bool enabled) noexcept {
    devMode_.store(enabled, std::memory_order_release);
    std::lock_guard lock(channelMutex_);
    if (settingsSock_ != INVALID_SOCKET && !stop_.load(std::memory_order_acquire)) {
        SendSettingsToggle(settingsSock_, 10, 13, enabled);
    }
    return true;
}

void RcmServer::SendSettingsToggle(SOCKET s, uint32_t messageType, uint32_t fieldNum, bool enabled) noexcept {
    if (s == INVALID_SOCKET) {
        return;
    }
    const uint64_t cid = nextCallId_.fetch_add(1, std::memory_order_relaxed);
    std::vector<uint8_t> actId;
    AppendTagString(actId, 1, "openwsa-setting-" + std::to_string(cid));
    std::vector<uint8_t> toggle;
    AppendTagVarint(toggle, 1, enabled ? 1u : 0u);

    std::vector<uint8_t> msg;
    AppendTagVarint(msg, 1, messageType);
    AppendTagBytes(msg, 2, actId);
    AppendTagBytes(msg, fieldNum, toggle);
    SendFramed(s, BuildApiCall(cid, msg));
}

void RcmServer::SendNetworkConfigLocked(SOCKET s, bool isConnected) noexcept {
    if (s == INVALID_SOCKET) {
        return;
    }
    const uint64_t cid = nextCallId_.fetch_add(1, std::memory_order_relaxed);
    std::vector<uint8_t> actId;
    AppendTagString(actId, 1, "openwsa-net-" + std::to_string(cid));
    std::vector<uint8_t> net;
    AppendTagVarint(net, 1, isConnected ? 1u : 0u);
    AppendTagVarint(net, 2, 0); // is_metered = false
    AppendTagVarint(net, 3, isVirtioNetwork_ ? 1u : 0u); // is_virtio (0=NAT static IP, 1=VirtIO/Mirrored DHCP)
    AppendTagVarint(net, 4, 0); // is_roaming = false
    if (!guestIp_.empty()) {
        AppendTagString(net, 5, guestIp_);
    }
    if (!hostIp_.empty()) {
        AppendTagString(net, 6, hostIp_);
    }
    if (!guestIp_.empty()) {
        AppendTagVarint(net, 7, networkPrefixLength_);
    }

    std::vector<uint8_t> msg;
    AppendTagVarint(msg, 1, 18); // NetworkConfiguration
    AppendTagBytes(msg, 2, actId);
    AppendTagBytes(msg, 21, net);
    const bool ok = SendFramed(s, BuildApiCall(cid, msg));
    LogClientMessage(L"Settings: sent NetworkConfiguration(connected=%u virtio=%u guest=%hs/%u host=%hs) ok=%d",
        isConnected ? 1u : 0u, isVirtioNetwork_ ? 1u : 0u, guestIp_.c_str(), networkPrefixLength_, hostIp_.c_str(), ok ? 1 : 0);
}

void RcmServer::SendUpdateAndroidDisplayInfoLocked(SOCKET s, uint64_t wsaDisplayId) noexcept {
    if (s == INVALID_SOCKET || wsaDisplayId == 0) {
        return;
    }
    std::vector<uint8_t> bounds;
    AppendTagVarint(bounds, 1, static_cast<uint64_t>((std::max)(0, workLeft_)));
    AppendTagVarint(bounds, 2, static_cast<uint64_t>((std::max)(0, workTop_)));
    AppendTagVarint(bounds, 3, static_cast<uint64_t>((std::max)(1, workRight_)));
    AppendTagVarint(bounds, 4, static_cast<uint64_t>((std::max)(1, workBottom_)));

    std::vector<uint8_t> params;
    AppendTagVarint(params, 1, wsaDisplayId);
    AppendTagVarint(params, 2, androidDpi_);
    AppendTagBytes(params, 3, bounds); // stable_bounds
    AppendTagBytes(params, 4, bounds); // maximized_bounds

    std::vector<uint8_t> info;
    AppendTagBytes(info, 1, params);

    std::vector<uint8_t> shellMsg;
    AppendTagVarint(shellMsg, 1, 8); // UpdateAndroidDisplayInfo
    AppendTagBytes(shellMsg, 9, info);
    const uint64_t cid = nextCallId_.fetch_add(1, std::memory_order_relaxed);
    bool ok = false;
    {
        std::lock_guard sendLock(shellSendMutex_);
        ok = SendFramed(s, BuildApiCall(cid, shellMsg));
    }
    LogClientMessage(
        L"Shell: sent UpdateAndroidDisplayInfo displayId=%llu dpi=%u work=[%d,%d,%d,%d] ok=%d",
        static_cast<unsigned long long>(wsaDisplayId), androidDpi_,
        workLeft_, workTop_, workRight_, workBottom_, ok ? 1 : 0);
}

void RcmServer::DispatchPendingLaunchesLocked() noexcept {
    if (intentsSock_ == INVALID_SOCKET) {
        return;
    }
    for (const auto& uri : pendingLaunches_) {
        SendLaunchIntentLocked(intentsSock_, uri);
    }
    pendingLaunches_.clear();
}

bool RcmServer::SendLaunchIntentLocked(SOCKET s, const std::wstring& uriOrPkg) noexcept {
    if (s == INVALID_SOCKET || uriOrPkg.empty()) {
        return false;
    }

    std::string raw = WideToUtf8(uriOrPkg);
    while (!raw.empty() && raw.back() == '/') {
        raw.pop_back();
    }
    std::string pkg = raw;
    constexpr const char* kPrefix = "wsa://";
    if (pkg.rfind(kPrefix, 0) == 0) {
        pkg.erase(0, 6);
    }

    const uint64_t cid = nextCallId_.fetch_add(1, std::memory_order_relaxed);
    std::vector<uint8_t> actId;
    AppendTagString(actId, 1, "openwsa-intent-" + std::to_string(cid));

    std::vector<uint8_t> intent;
    if (raw.find("://") != std::string::npos && raw.rfind(kPrefix, 0) != 0) {
        std::vector<uint8_t> launchUri;
        AppendTagString(launchUri, 1, raw);
        AppendTagVarint(intent, 1, 1); // LaunchUri
        AppendTagBytes(intent, 2, actId);
        AppendTagBytes(intent, 4, launchUri);
    } else {
        std::vector<uint8_t> launchPkg;
        AppendTagString(launchPkg, 1, pkg);
        AppendTagVarint(launchPkg, 2, 0); // MainLaunch
        AppendTagVarint(intent, 1, 2); // LaunchPackage
        AppendTagBytes(intent, 2, actId);
        AppendTagBytes(intent, 5, launchPkg);
    }

    const bool ok = SendFramed(s, BuildApiCall(cid, intent));
    LogClientMessage(L"Intents: queued launch target='%ls' sent=%d", uriOrPkg.c_str(), ok ? 1 : 0);
    return ok;
}

void RcmServer::HandleShellMessage(SOCKET ch, uint64_t callId, bool isReply, const std::vector<uint8_t>& payload) noexcept {
    if (isReply) {
        return;
    }
    const uint32_t msgType = ReadProtoFirstEnum(payload);

    // Parse WindowInfo from CreateTopLevelWindow(field 2), UpdateAndroidWindow(field 3), UpdateClientWindow(field 7)
    // and task_id from SetFocusedWindow(field 4), RemoveWindow(field 6).
    size_t pos = 0;
    while (pos < payload.size()) {
        uint64_t tag = 0;
        if (!ParseVarint(payload.data(), payload.size(), pos, tag)) break;
        const uint32_t fn = static_cast<uint32_t>(tag >> 3);
        const uint32_t wt = static_cast<uint32_t>(tag & 7u);
        if ((fn == 2 || fn == 3 || fn == 7) && wt == 2) {
            uint64_t subLen = 0;
            if (!ParseVarint(payload.data(), payload.size(), pos, subLen) || subLen > payload.size() - pos) break;
            const uint8_t* sub = payload.data() + pos;
            const size_t sLen = static_cast<size_t>(subLen);
            pos += sLen;

            // Wrapper { 1: WindowInfo }
            size_t sp = 0;
            while (sp < sLen) {
                uint64_t stag = 0;
                if (!ParseVarint(sub, sLen, sp, stag)) break;
                if ((stag >> 3) == 1 && (stag & 7u) == 2) {
                    uint64_t wl = 0;
                    if (!ParseVarint(sub, sLen, sp, wl) || wl > sLen - sp) break;
                    const uint8_t* w = sub + sp;
                    const size_t wLen = static_cast<size_t>(wl);
                    sp += wLen;

                    int32_t tid = 0;
                    uint64_t wsaDisplayId = 0;
                    int32_t bLeft = 0, bTop = 0, bRight = 0, bBottom = 0;
                    bool visible = true;
                    std::string pkg, label;
                    size_t wp = 0;
                    while (wp < wLen) {
                        uint64_t wtag = 0;
                        if (!ParseVarint(w, wLen, wp, wtag)) break;
                        const uint32_t wfn = static_cast<uint32_t>(wtag >> 3);
                        const uint32_t wwt = static_cast<uint32_t>(wtag & 7u);
                        if (wfn == 1 && wwt == 0) {
                            uint64_t v = 0;
                            if (ParseVarint(w, wLen, wp, v)) tid = static_cast<int32_t>(v);
                        } else if ((wfn == 2 || wfn == 5) && wwt == 2) {
                            uint64_t sl = 0;
                            if (!ParseVarint(w, wLen, wp, sl) || sl > wLen - wp) break;
                            std::string s(reinterpret_cast<const char*>(w + wp), static_cast<size_t>(sl));
                            wp += static_cast<size_t>(sl);
                            if (wfn == 2) pkg = std::move(s);
                            else label = std::move(s);
                        } else if (wfn == 3 && wwt == 2) { // Bounds { 1:left, 2:top, 3:right, 4:bottom }
                            uint64_t bl = 0;
                            if (!ParseVarint(w, wLen, wp, bl) || bl > wLen - wp) break;
                            const uint8_t* b = w + wp;
                            const size_t bLen = static_cast<size_t>(bl);
                            wp += bLen;
                            size_t bp = 0;
                            while (bp < bLen) {
                                uint64_t btag = 0;
                                if (!ParseVarint(b, bLen, bp, btag)) break;
                                const uint32_t bfn = static_cast<uint32_t>(btag >> 3);
                                const uint32_t bwt = static_cast<uint32_t>(btag & 7u);
                                uint64_t bv = 0;
                                if (bwt == 0 && ParseVarint(b, bLen, bp, bv)) {
                                    const int32_t iv = static_cast<int32_t>(static_cast<uint32_t>(bv));
                                    if (bfn == 1) bLeft = iv;
                                    else if (bfn == 2) bTop = iv;
                                    else if (bfn == 3) bRight = iv;
                                    else if (bfn == 4) bBottom = iv;
                                } else if (!SkipProtoField(b, bLen, bp, bwt)) {
                                    break;
                                }
                            }
                        } else if (wfn == 4 && wwt == 0) { // wsa_display_id
                            ParseVarint(w, wLen, wp, wsaDisplayId);
                        } else if (wfn == 7 && wwt == 0) { // visible
                            uint64_t v = 1;
                            if (ParseVarint(w, wLen, wp, v)) visible = (v != 0);
                        } else if (!SkipProtoField(w, wLen, wp, wwt)) {
                            break;
                        }
                    }

                    if (wsaDisplayId != 0) {
                        uint64_t expectedPrimary = 0;
                        if (primaryWsaDisplayId_.compare_exchange_strong(
                                expectedPrimary, wsaDisplayId, std::memory_order_acq_rel)) {
                            if (!displayInfoSynced_.exchange(true, std::memory_order_acq_rel)) {
                                std::lock_guard lock(channelMutex_);
                                SendUpdateAndroidDisplayInfoLocked(ch, wsaDisplayId);
                            }
                        }
                    }

                    if (tid > 2) {
                        activeTaskId_.store(tid, std::memory_order_release);
                        const std::wstring title = !label.empty() ? Utf8ToWide(label) : Utf8ToWide(pkg);
                        if (msgType == 1 || msgType == 2) {
                            LogClientMessage(
                                L"Shell rx type=%u task=%d displayId=%llu bounds=[%d,%d,%d,%d] visible=%u pkg=%hs",
                                msgType, tid, static_cast<unsigned long long>(wsaDisplayId),
                                bLeft, bTop, bRight, bBottom, visible ? 1u : 0u, pkg.c_str());
                        }
                        bool suppressDisplayUpdate = false;
                        {
                            ShellTaskEventCallback cb;
                            {
                                std::lock_guard obsLock(shellObserverMutex_);
                                cb = onShellTaskEvent_;
                            }
                            if (cb) {
                                suppressDisplayUpdate = cb(tid, wsaDisplayId, bLeft, bTop, bRight, bBottom, title, pkg, visible);
                            }
                        }
                        if (display_ && !suppressDisplayUpdate) {
                            display_->CreateOrUpdateTaskWindow(
                                tid, wsaDisplayId, bLeft, bTop, bRight, bBottom, title, pkg, visible);
                        }
                    }
                } else if (!SkipProtoField(sub, sLen, sp, static_cast<uint32_t>(stag & 7u))) {
                    break;
                }
            }
        } else if (fn == 4 && wt == 2) { // SetFocusedWindow { 1: task_id }
            uint64_t subLen = 0;
            if (!ParseVarint(payload.data(), payload.size(), pos, subLen) || subLen > payload.size() - pos) break;
            const int32_t tid = static_cast<int32_t>(ReadProtoFirstEnum(std::vector<uint8_t>(
                payload.begin() + pos, payload.begin() + pos + static_cast<size_t>(subLen))));
            if (tid > 2) {
                activeTaskId_.store(tid, std::memory_order_release);
                if (display_) {
                    display_->FocusTaskWindow(tid);
                }
            }
            pos += static_cast<size_t>(subLen);
        } else if (fn == 6 && wt == 2) { // RemoveWindow { 1: task_id }
            uint64_t subLen = 0;
            if (!ParseVarint(payload.data(), payload.size(), pos, subLen) || subLen > payload.size() - pos) break;
            const int32_t tid = static_cast<int32_t>(ReadProtoFirstEnum(std::vector<uint8_t>(
                payload.begin() + pos, payload.begin() + pos + static_cast<size_t>(subLen))));
            if (tid > 2) {
                ShellTaskRemovedCallback rmCb;
                {
                    std::lock_guard obsLock(shellObserverMutex_);
                    rmCb = onShellTaskRemoved_;
                }
                if (rmCb) {
                    rmCb(tid);
                }
                if (display_) {
                    display_->DestroyTaskWindow(tid);
                }
            }
            pos += static_cast<size_t>(subLen);
        } else if (!SkipProtoField(payload.data(), payload.size(), pos, wt)) {
            break;
        }
    }

    std::vector<uint8_t> replyMsg;
    AppendTagVarint(replyMsg, 1, msgType);
    std::lock_guard sendLock(shellSendMutex_);
    SendFramed(ch, BuildApiReply(callId, 0, replyMsg));
}

bool RcmServer::SendUpdateAndroidWindow(
    int32_t taskId,
    uint64_t wsaDisplayId,
    int32_t left,
    int32_t top,
    int32_t right,
    int32_t bottom) noexcept {
    SOCKET s = INVALID_SOCKET;
    {
        std::lock_guard lock(channelMutex_);
        s = shellSock_;
    }
    if (s == INVALID_SOCKET || stop_.load(std::memory_order_acquire) || taskId <= 2) {
        return false;
    }
    const uint64_t dispId = wsaDisplayId != 0 ? wsaDisplayId : primaryWsaDisplayId_.load(std::memory_order_acquire);

    std::vector<uint8_t> bounds;
    AppendTagVarint(bounds, 1, static_cast<uint64_t>((std::max)(0, left)));
    AppendTagVarint(bounds, 2, static_cast<uint64_t>((std::max)(0, top)));
    AppendTagVarint(bounds, 3, static_cast<uint64_t>((std::max)(1, right)));
    AppendTagVarint(bounds, 4, static_cast<uint64_t>((std::max)(1, bottom)));

    std::vector<uint8_t> winInfo;
    AppendTagVarint(winInfo, 1, static_cast<uint64_t>(taskId));
    AppendTagBytes(winInfo, 3, bounds);
    if (dispId != 0) {
        AppendTagVarint(winInfo, 4, dispId);
    }
    AppendTagVarint(winInfo, 7, 1);  // visible = true
    AppendTagVarint(winInfo, 9, 0);  // user_resize = false (committed size; keeping 1 traps Android in isDragResizing=true!)
    AppendTagVarint(winInfo, 10, 1); // WindowMode::Freeform = 1

    std::vector<uint8_t> upd;
    AppendTagBytes(upd, 1, winInfo);

    std::vector<uint8_t> shellMsg;
    AppendTagVarint(shellMsg, 1, 2); // UpdateAndroidWindow
    AppendTagBytes(shellMsg, 3, upd);
    const uint64_t cid = nextCallId_.fetch_add(1, std::memory_order_relaxed);
    bool ok = false;
    {
        std::lock_guard sendLock(shellSendMutex_);
        ok = SendFramed(s, BuildApiCall(cid, shellMsg));
    }
    LogClientMessage(L"Shell: sent UpdateAndroidWindow task=%d bounds=[%d,%d,%d,%d] ok=%d",
        taskId, left, top, right, bottom, ok ? 1 : 0);
    return ok;
}

bool RcmServer::SendWindowFocus(int32_t taskId, bool focused) noexcept {
    SOCKET s = INVALID_SOCKET;
    {
        std::lock_guard lock(channelMutex_);
        s = shellSock_;
    }
    if (s == INVALID_SOCKET || stop_.load(std::memory_order_acquire) || taskId <= 2) {
        return false;
    }
    std::vector<uint8_t> shellMsg;
    if (focused) {
        activeTaskId_.store(taskId, std::memory_order_release);
        std::vector<uint8_t> sf;
        AppendTagVarint(sf, 1, static_cast<uint64_t>(taskId));
        AppendTagVarint(sf, 2, 1); // set_foreground = true
        AppendTagVarint(shellMsg, 1, 3); // SetFocusedWindow
        AppendTagBytes(shellMsg, 4, sf);
    } else {
        std::vector<uint8_t> cf;
        AppendTagVarint(cf, 1, static_cast<uint64_t>(taskId));
        AppendTagVarint(shellMsg, 1, 4); // ClearFocusedWindow
        AppendTagBytes(shellMsg, 5, cf);
    }
    const uint64_t cid = nextCallId_.fetch_add(1, std::memory_order_relaxed);
    std::lock_guard sendLock(shellSendMutex_);
    return SendFramed(s, BuildApiCall(cid, shellMsg));
}

bool RcmServer::SendRemoveWindow(int32_t taskId, bool force) noexcept {
    SOCKET s = INVALID_SOCKET;
    {
        std::lock_guard lock(channelMutex_);
        s = shellSock_;
    }
    if (s == INVALID_SOCKET || stop_.load(std::memory_order_acquire) || taskId <= 2) {
        return false;
    }
    std::vector<uint8_t> rm;
    AppendTagVarint(rm, 1, static_cast<uint64_t>(taskId));
    AppendTagVarint(rm, 2, force ? 1u : 0u);

    std::vector<uint8_t> shellMsg;
    AppendTagVarint(shellMsg, 1, 5); // RemoveWindow
    AppendTagBytes(shellMsg, 6, rm);
    const uint64_t cid = nextCallId_.fetch_add(1, std::memory_order_relaxed);
    bool ok = false;
    {
        std::lock_guard sendLock(shellSendMutex_);
        ok = SendFramed(s, BuildApiCall(cid, shellMsg));
    }
    LogClientMessage(L"Shell: sent RemoveWindow task=%d ok=%d", taskId, ok ? 1 : 0);
    return ok;
}

bool RcmServer::SendWindowMinimized(int32_t taskId, bool minimized) noexcept {
    SOCKET s = INVALID_SOCKET;
    {
        std::lock_guard lock(channelMutex_);
        s = shellSock_;
    }
    if (s == INVALID_SOCKET || stop_.load(std::memory_order_acquire) || taskId <= 2) {
        return false;
    }
    std::vector<uint8_t> mm;
    AppendTagVarint(mm, 1, static_cast<uint64_t>(taskId));
    AppendTagVarint(mm, 2, minimized ? 1u : 0u);

    std::vector<uint8_t> shellMsg;
    AppendTagVarint(shellMsg, 1, 7); // OnWindowMinimized
    AppendTagBytes(shellMsg, 8, mm);
    const uint64_t cid = nextCallId_.fetch_add(1, std::memory_order_relaxed);
    std::lock_guard sendLock(shellSendMutex_);
    return SendFramed(s, BuildApiCall(cid, shellMsg));
}

bool RcmServer::SendDisplayHotplugAndInfo(
    uint32_t monitorWidth,
    uint32_t monitorHeight,
    uint32_t androidDpi,
    int32_t workLeft,
    int32_t workTop,
    int32_t workRight,
    int32_t workBottom) noexcept {
    if (stop_.load(std::memory_order_acquire)) {
        return false;
    }
    SOCKET compSock = INVALID_SOCKET;
    SOCKET shSock = INVALID_SOCKET;
    std::vector<uint8_t> cfg;
    uint32_t dispW = 0, dispH = 0, dpi = 0;
    {
        std::lock_guard lock(channelMutex_);
        if (monitorWidth >= 640) displayWidth_ = monitorWidth;
        if (monitorHeight >= 480) displayHeight_ = monitorHeight;
        if (androidDpi >= 120 && androidDpi <= 640) androidDpi_ = androidDpi;
        workLeft_ = workLeft;
        workTop_ = workTop;
        workRight_ = workRight > workLeft ? workRight : static_cast<int32_t>(displayWidth_);
        workBottom_ = workBottom > workTop ? workBottom : static_cast<int32_t>(displayHeight_);
        compSock = compositionSock_;
        shSock = shellSock_;
        cfg = BuildWsaDisplayConfigBytes();
        dispW = displayWidth_;
        dispH = displayHeight_;
        dpi = androidDpi_;
    }

    bool ok = false;
    if (compSock != INVALID_SOCKET) {
        std::vector<uint8_t> hotplug;
        AppendTagBytes(hotplug, 1, cfg);
        std::vector<uint8_t> comp;
        AppendTagVarint(comp, 1, 3); // DisplayHotplug
        AppendTagBytes(comp, 4, hotplug);
        const uint64_t cid = nextCallId_.fetch_add(1, std::memory_order_relaxed);
        {
            std::lock_guard sendLock(compositionSendMutex_);
            ok = SendFramed(compSock, BuildApiCall(cid, comp));
        }
        LogClientMessage(L"Composition: sent DisplayHotplug (%ux%u dpi=%u) ok=%d",
            dispW, dispH, dpi, ok ? 1 : 0);
    }

    const uint64_t dispId = primaryWsaDisplayId_.load(std::memory_order_acquire);
    if (shSock != INVALID_SOCKET && dispId != 0) {
        std::lock_guard lock(channelMutex_);
        SendUpdateAndroidDisplayInfoLocked(shSock, dispId);
    }
    {
        std::lock_guard lock(channelMutex_);
        if (userInputNativeSock_ != INVALID_SOCKET) {
            SendCreateDefaultTouchscreenLocked(userInputNativeSock_, dispW, dispH);
        }
    }
    return ok;
}

bool RcmServer::SendHotplugDisplay(
    uint64_t displayId,
    uint32_t width,
    uint32_t height,
    uint32_t androidDpi,
    bool connected) noexcept {
    if (stop_.load(std::memory_order_acquire)) {
        return false;
    }
    SOCKET compSock = INVALID_SOCKET;
    uint32_t hz = 60u;
    uint32_t defDpi = 160u;
    {
        std::lock_guard lock(channelMutex_);
        compSock = compositionSock_;
        hz = (refreshRateHz_ >= 60 && refreshRateHz_ <= 240) ? refreshRateHz_ : 60u;
        defDpi = androidDpi_;
    }
    if (compSock == INVALID_SOCKET) {
        LogClientMessage(L"Composition: SendHotplugDisplay(id=%llu) skipped (compositionSock invalid)",
            static_cast<unsigned long long>(displayId));
        return false;
    }

    const uint32_t useW = (width >= 200u) ? width : 790u;
    const uint32_t useH = (height >= 200u) ? height : 780u;
    const uint32_t useDpi = (androidDpi >= 120u && androidDpi <= 640u) ? androidDpi : defDpi;
    const uint64_t vsyncPeriodNs = (1000000000ULL + hz / 2u) / hz;

    std::vector<uint8_t> cfg;
    AppendTagVarint(cfg, 1, displayId);
    AppendTagVarint(cfg, 2, useW);
    AppendTagVarint(cfg, 3, useH);
    AppendTagVarint(cfg, 4, vsyncPeriodNs);
    AppendTagVarint(cfg, 5, useDpi);
    AppendTagVarint(cfg, 6, useDpi);
    AppendTagVarint(cfg, 7, connected ? 1ULL : 0ULL);

    std::vector<uint8_t> hotplug;
    AppendTagBytes(hotplug, 1, cfg);
    std::vector<uint8_t> comp;
    AppendTagVarint(comp, 1, 3); // DisplayHotplug
    AppendTagBytes(comp, 4, hotplug);
    const uint64_t cid = nextCallId_.fetch_add(1, std::memory_order_relaxed);
    bool ok = false;
    {
        std::lock_guard sendLock(compositionSendMutex_);
        ok = SendFramed(compSock, BuildApiCall(cid, comp));
    }
    LogClientMessage(
        L"Composition: sent SendHotplugDisplay(id=%llu %ux%u dpi=%u conn=%u) ok=%d",
        static_cast<unsigned long long>(displayId),
        useW, useH, useDpi, connected ? 1u : 0u, ok ? 1 : 0);
    return ok;
}

void RcmServer::SetShellTaskObserver(
    ShellTaskEventCallback onTaskEvent,
    ShellTaskRemovedCallback onTaskRemoved,
    GuestRestartCallback onGuestRestart) noexcept {
    std::lock_guard lock(shellObserverMutex_);
    onShellTaskEvent_ = std::move(onTaskEvent);
    onShellTaskRemoved_ = std::move(onTaskRemoved);
    onGuestRestart_ = std::move(onGuestRestart);
}

void RcmServer::SetHwcDisplayTaskResolver(HwcDisplayTaskResolver resolver) noexcept {
    std::lock_guard lock(shellObserverMutex_);
    hwcDisplayTaskResolver_ = std::move(resolver);
}

bool RcmServer::SendUpdateAndroidDisplayInfo(
    uint64_t wsaDisplayId,
    uint32_t androidDpi,
    int32_t workLeft,
    int32_t workTop,
    int32_t workRight,
    int32_t workBottom) noexcept {
    if (stop_.load(std::memory_order_acquire) || wsaDisplayId == 0) {
        return false;
    }
    SOCKET shSock = INVALID_SOCKET;
    uint32_t defDpi = 160u;
    {
        std::lock_guard lock(channelMutex_);
        shSock = shellSock_;
        defDpi = androidDpi_;
    }
    if (shSock == INVALID_SOCKET) {
        return false;
    }
    const uint32_t useDpi = (androidDpi >= 120u && androidDpi <= 640u) ? androidDpi : defDpi;

    std::vector<uint8_t> bounds;
    AppendTagVarint(bounds, 1, static_cast<uint64_t>((std::max)(0, workLeft)));
    AppendTagVarint(bounds, 2, static_cast<uint64_t>((std::max)(0, workTop)));
    AppendTagVarint(bounds, 3, static_cast<uint64_t>((std::max)(1, workRight)));
    AppendTagVarint(bounds, 4, static_cast<uint64_t>((std::max)(1, workBottom)));

    std::vector<uint8_t> params;
    AppendTagVarint(params, 1, wsaDisplayId);
    AppendTagVarint(params, 2, useDpi);
    AppendTagBytes(params, 3, bounds); // stable_bounds
    AppendTagBytes(params, 4, bounds); // maximized_bounds

    std::vector<uint8_t> info;
    AppendTagBytes(info, 1, params);

    std::vector<uint8_t> shellMsg;
    AppendTagVarint(shellMsg, 1, 8); // UpdateAndroidDisplayInfo
    AppendTagBytes(shellMsg, 9, info);
    const uint64_t cid = nextCallId_.fetch_add(1, std::memory_order_relaxed);
    bool ok = false;
    {
        std::lock_guard sendLock(shellSendMutex_);
        ok = SendFramed(shSock, BuildApiCall(cid, shellMsg));
    }
    LogClientMessage(
        L"Shell: sent UpdateAndroidDisplayInfo displayId=%llu dpi=%u work=[%d,%d,%d,%d] ok=%d",
        static_cast<unsigned long long>(wsaDisplayId), useDpi,
        workLeft, workTop, workRight, workBottom, ok ? 1 : 0);
    return ok;
}

void RcmServer::InputSendLoop() noexcept {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    DWORD mmcssIdx = 0;
    HANDLE hMmcss = BoostInputThreadMmcss(L"Games", mmcssIdx);
    const int64_t freq = (qpcFreq_ > 0) ? qpcFreq_ : 10000000LL;
    // 250Hz hover cap (4000us) via QPC (no 15.6ms GetTickCount64 quantization);
    // clicks (Down/Up), DragMove, Scroll, and Keys fire with ZERO artificial delay.
    const int64_t hoverIntervalTicks = (freq * 4000LL) / 1000000LL;
    int64_t lastHoverSentQpc = 0;

    for (;;) {
        QueuedInputEvent ev{};
        {
            std::unique_lock<std::mutex> lk(inputQueueMutex_);
            for (;;) {
                inputQueueCv_.wait(lk, [this]() {
                    return stop_.load(std::memory_order_acquire) || !inputQueue_.empty();
                });
                if (stop_.load(std::memory_order_acquire)) {
                    RevertInputThreadMmcss(hMmcss);
                    return;
                }
                const auto& front = inputQueue_.front();
                const bool isHoverOnly = (!front.isKey && !front.isTouch && front.action == 3u);
                if (!isHoverOnly) {
                    ev = front;
                    inputQueue_.pop_front();
                    // Batch-coalesce any consecutive same-task DragMove queued behind this one
                    // so 1000Hz polling bursts never build stale motion lag.
                    if (!ev.isKey && !ev.isTouch && ev.action == 2u) {
                        while (!inputQueue_.empty()) {
                            const auto& nxt = inputQueue_.front();
                            if (!nxt.isKey && !nxt.isTouch && nxt.action == 2u &&
                                nxt.taskId == ev.taskId && nxt.buttonsMask == ev.buttonsMask) {
                                ev.x = nxt.x;
                                ev.y = nxt.y;
                                ev.modMask = nxt.modMask;
                                inputQueue_.pop_front();
                            } else {
                                break;
                            }
                        }
                    } else if (ev.isTouch && ev.touchFrame.touchAction == 4u) {
                        while (!inputQueue_.empty()) {
                            const auto& nxt = inputQueue_.front();
                            if (nxt.isTouch && nxt.touchFrame.touchAction == 4u &&
                                nxt.touchFrame.taskId == ev.touchFrame.taskId &&
                                nxt.touchFrame.pointerCount == ev.touchFrame.pointerCount) {
                                ev.touchFrame = nxt.touchFrame;
                                inputQueue_.pop_front();
                            } else {
                                break;
                            }
                        }
                    }
                    break;
                }
                const int64_t nowQpc = NowQpc();
                if (lastHoverSentQpc == 0 || (nowQpc - lastHoverSentQpc) >= hoverIntervalTicks) {
                    ev = front;
                    inputQueue_.pop_front();
                    while (!inputQueue_.empty()) {
                        const auto& nxt = inputQueue_.front();
                        if (!nxt.isKey && !nxt.isTouch && nxt.action == 3u &&
                            nxt.taskId == ev.taskId && nxt.buttonsMask == ev.buttonsMask) {
                            ev.x = nxt.x;
                            ev.y = nxt.y;
                            ev.modMask = nxt.modMask;
                            inputQueue_.pop_front();
                        } else {
                            break;
                        }
                    }
                    lastHoverSentQpc = nowQpc;
                    break;
                }
                const int64_t remTicks = hoverIntervalTicks - (nowQpc - lastHoverSentQpc);
                const int64_t waitUs = (std::max)(250LL, (remTicks * 1000000LL) / freq);
                inputQueueCv_.wait_for(lk, std::chrono::microseconds(waitUs));
            }
        }
        if (ev.isKey) {
            SendKeyboardInputDirect(ev.taskId, ev.vk, ev.keyDown, ev.scanCode, ev.modMask);
        } else if (ev.isTouch) {
            SendTouchFrameDirect(ev.touchFrame);
        } else {
            SendMouseInputDirect(
                ev.taskId, ev.wsaDisplayId, ev.action,
                ev.x, ev.y, ev.button, ev.buttonsMask,
                ev.vScroll, ev.hScroll, ev.modMask);
        }
    }
}

void RcmServer::RecordInputCallStart(uint64_t callId, bool isNative) noexcept {
    const int64_t nowQpc = NowQpc();
    std::lock_guard lock(rttMutex_);
    if (pendingRtts_.size() >= 256) {
        pendingRtts_.pop_front();
    }
    pendingRtts_.push_back({callId, nowQpc, isNative});
}

void RcmServer::RecordInputCallReply(uint64_t callId, bool isNative) noexcept {
    const int64_t nowQpc = NowQpc();
    const int64_t freq = (qpcFreq_ > 0) ? qpcFreq_ : 10000000LL;

    uint64_t rttUs = 0;
    bool found = false;
    uint64_t logCount = 0;
    uint64_t logAvg = 0;
    uint64_t logMin = 0;
    uint64_t logMax = 0;
    uint64_t logP50 = 0;
    uint64_t logP95 = 0;
    uint64_t logP99 = 0;
    {
        std::lock_guard lock(rttMutex_);
        for (auto it = pendingRtts_.begin(); it != pendingRtts_.end(); ++it) {
            if (it->callId == callId) {
                const int64_t delta = (nowQpc > it->qpcStart) ? (nowQpc - it->qpcStart) : 0;
                rttUs = static_cast<uint64_t>((delta * 1000000LL) / freq);
                pendingRtts_.erase(it);
                found = true;
                break;
            }
        }
        if (!found) {
            return;
        }
        auto pushWindow = [](std::vector<uint64_t>& w, uint64_t sample) {
            if (w.size() >= 256) {
                w.erase(w.begin());
            }
            w.push_back(sample);
        };
        auto computePercentiles = [](const std::vector<uint64_t>& w, uint64_t& p50, uint64_t& p95, uint64_t& p99) {
            if (w.empty()) {
                p50 = p95 = p99 = 0;
                return;
            }
            std::vector<uint64_t> sorted = w;
            std::sort(sorted.begin(), sorted.end());
            const size_t n = sorted.size();
            p50 = sorted[(n - 1) * 50 / 100];
            p95 = sorted[(n - 1) * 95 / 100];
            p99 = sorted[(n - 1) * 99 / 100];
        };
        if (isNative) {
            ++nativeRttCount_;
            nativeRttTotalUs_ += rttUs;
            if (rttUs < nativeRttMinUs_) nativeRttMinUs_ = rttUs;
            if (rttUs > nativeRttMaxUs_) nativeRttMaxUs_ = rttUs;
            pushWindow(nativeRttWindow_, rttUs);
            if (nativeRttCount_ == 1 || nativeRttCount_ == 10 || (nativeRttCount_ % 50) == 0) {
                logCount = nativeRttCount_;
                logAvg = nativeRttTotalUs_ / nativeRttCount_;
                logMin = nativeRttMinUs_;
                logMax = nativeRttMaxUs_;
                computePercentiles(nativeRttWindow_, logP50, logP95, logP99);
            }
        } else {
            ++legacyRttCount_;
            legacyRttTotalUs_ += rttUs;
            if (rttUs < legacyRttMinUs_) legacyRttMinUs_ = rttUs;
            if (rttUs > legacyRttMaxUs_) legacyRttMaxUs_ = rttUs;
            pushWindow(legacyRttWindow_, rttUs);
            if (legacyRttCount_ == 1 || legacyRttCount_ == 10 || (legacyRttCount_ % 50) == 0) {
                logCount = legacyRttCount_;
                logAvg = legacyRttTotalUs_ / legacyRttCount_;
                logMin = legacyRttMinUs_;
                logMax = legacyRttMaxUs_;
                computePercentiles(legacyRttWindow_, logP50, logP95, logP99);
            }
        }
    }
    if (logCount > 0) {
        LogClientMessage(
            L"InputRTT[%hs] n=%llu avg=%lluus (%.2fms) p50=%lluus p95=%lluus p99=%lluus min=%lluus max=%lluus last=%lluus",
            isNative ? "UserInputNative/uinput" : "UserInput/Java",
            static_cast<unsigned long long>(logCount),
            static_cast<unsigned long long>(logAvg),
            static_cast<double>(logAvg) / 1000.0,
            static_cast<unsigned long long>(logP50),
            static_cast<unsigned long long>(logP95),
            static_cast<unsigned long long>(logP99),
            static_cast<unsigned long long>(logMin),
            static_cast<unsigned long long>(logMax),
            static_cast<unsigned long long>(rttUs));
    }
}

void RcmServer::SendCreateDefaultTouchscreenLocked(SOCKET s, uint32_t width, uint32_t height) noexcept {
    if (s == INVALID_SOCKET || width == 0 || height == 0) {
        return;
    }
    // CreateDefaultTouchscreen { 1: uint32 width, 2: uint32 height }
    std::vector<uint8_t> createTs;
    AppendTagVarint(createTs, 1, width);
    AppendTagVarint(createTs, 2, height);

    // NativeUserInputMessage { 1: message_type = CreateDefaultTouchscreen(1), 2: create_default_touchscreen }
    std::vector<uint8_t> nativeMsg;
    AppendTagVarint(nativeMsg, 1, 1);
    AppendTagBytes(nativeMsg, 2, createTs);

    const uint64_t cid = nextCallId_.fetch_add(1, std::memory_order_relaxed);
    std::lock_guard sendLock(userInputNativeSendMutex_);
    SendFramed(s, BuildApiCall(cid, nativeMsg));
}

void RcmServer::NativeInputSendLoop() noexcept {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    DWORD mmcssIdx = 0;
    HANDLE hMmcss = BoostInputThreadMmcss(L"Games", mmcssIdx);
    for (;;) {
        QueuedNativeInputEvent ev{};
        {
            std::unique_lock<std::mutex> lk(nativeInputQueueMutex_);
            nativeInputQueueCv_.wait(lk, [this]() {
                return stop_.load(std::memory_order_acquire) || !nativeInputQueue_.empty();
            });
            if (stop_.load(std::memory_order_acquire)) {
                RevertInputThreadMmcss(hMmcss);
                return;
            }
            ev = nativeInputQueue_.front();
            nativeInputQueue_.pop_front();
        }
        if (ev.isKey) {
            if (!SendNativeKeyboardDirect(ev.taskId, ev.vk, ev.keyDown, ev.scanCode, ev.modMask)) {
                SendKeyboardInputDirect(ev.taskId, ev.vk, ev.keyDown, ev.scanCode, ev.modMask);
            }
        } else {
            SendNativeTouchDirect(ev.taskId, ev.wsaDisplayId, ev.touchAction, ev.x, ev.y, ev.pressure);
        }
    }
}

bool RcmServer::SendNativeTouchDirect(
    int32_t taskId,
    uint64_t wsaDisplayId,
    uint32_t touchAction,
    float x,
    float y,
    float pressure) noexcept {
    const SOCKET s = userInputNativeSockAtomic_.load(std::memory_order_acquire);
    if (s == INVALID_SOCKET || stop_.load(std::memory_order_acquire)) {
        return false;
    }

    const uint64_t dispId = (wsaDisplayId != 0) ? wsaDisplayId : primaryWsaDisplayId_.load(std::memory_order_acquire);
    const int32_t tid = (taskId > 0) ? taskId : activeTaskId_.load(std::memory_order_acquire);

    thread_local std::vector<uint8_t> ptr;
    thread_local std::vector<uint8_t> touch;
    thread_local std::vector<uint8_t> nativeMsg;
    thread_local std::vector<uint8_t> callBuf;
    thread_local std::vector<uint8_t> pktBuf;
    ptr.clear();
    touch.clear();
    nativeMsg.clear();

    // TouchPointer { 1: pointer_id=1, 2: x_position, 3: y_position, 4: tool_type=Finger(0), 6: pressure }
    AppendTagVarint(ptr, 1, 1);
    AppendTagFloat(ptr, 2, x);
    AppendTagFloat(ptr, 3, y);
    AppendTagVarint(ptr, 4, 0); // ToolType::Finger
    AppendTagFloat(ptr, 6, pressure);

    // TouchMessage { 1: display_id, 2: touch_action, 3: repeated touch_pointers, 4: action_pointer_index=0, 6: target_task_id }
    AppendTagVarint(touch, 1, dispId);
    AppendTagVarint(touch, 2, touchAction); // 0=InitialDown, 1=FinalUp, 4=Move
    AppendTagBytes(touch, 3, ptr);
    AppendTagVarint(touch, 4, 0);
    if (tid > 0) {
        AppendTagVarint(touch, 6, static_cast<uint64_t>(tid));
    }

    // NativeUserInputMessage { 1: message_type = TouchMessage(2), 3: touch_message }
    AppendTagVarint(nativeMsg, 1, 2);
    AppendTagBytes(nativeMsg, 3, touch);

    const uint64_t cid = nextCallId_.fetch_add(1, std::memory_order_relaxed);
    BuildApiCallInto(callBuf, cid, nativeMsg);
    RecordInputCallStart(cid, true);
    std::lock_guard sendLock(userInputNativeSendMutex_);
    return SendFramedReusable(s, callBuf, pktBuf);
}

bool RcmServer::SendNativeKeyboardDirect(
    int32_t taskId,
    uint32_t vk,
    bool down,
    uint32_t scanCode,
    uint8_t modMask) noexcept {
    const SOCKET s = userInputNativeSockAtomic_.load(std::memory_order_acquire);
    if (s == INVALID_SOCKET || stop_.load(std::memory_order_acquire)) {
        return false;
    }

    const int32_t tid = (taskId > 0) ? taskId : activeTaskId_.load(std::memory_order_acquire);

    thread_local std::vector<uint8_t> modKeys;
    thread_local std::vector<uint8_t> key;
    thread_local std::vector<uint8_t> nativeMsg;
    thread_local std::vector<uint8_t> callBuf;
    thread_local std::vector<uint8_t> pktBuf;
    AppendModifierKeysFromMask(modKeys, modMask);
    key.clear();
    nativeMsg.clear();

    // KeyboardMessage { 1: virtual_key_code, 2: key_down, 3: modifier_keys, 4: repeat_count, 5: scan_code, 6: target_task_id }
    AppendTagVarint(key, 1, vk);
    AppendTagVarint(key, 2, down ? 1u : 0u);
    AppendTagBytes(key, 3, modKeys);
    AppendTagVarint(key, 4, 1);
    AppendTagVarint(key, 5, scanCode);
    if (tid > 0) {
        AppendTagVarint(key, 6, static_cast<uint64_t>(tid));
    }

    // NativeUserInputMessage { 1: message_type = KeyboardMessage(3), 4: keyboard_message }
    AppendTagVarint(nativeMsg, 1, 3);
    AppendTagBytes(nativeMsg, 4, key);

    const uint64_t cid = nextCallId_.fetch_add(1, std::memory_order_relaxed);
    BuildApiCallInto(callBuf, cid, nativeMsg);
    RecordInputCallStart(cid, true);
    std::lock_guard sendLock(userInputNativeSendMutex_);
    return SendFramedReusable(s, callBuf, pktBuf);
}

bool RcmServer::SendMouseInput(
    int32_t taskId,
    uint64_t wsaDisplayId,
    uint32_t action,
    float x,
    float y,
    uint32_t button,
    uint32_t buttonsMask,
    float vScroll,
    float hScroll) noexcept {
    if (stop_.load(std::memory_order_acquire)) {
        return false;
    }
    const uint8_t modMask = SnapshotModifierMask();

    // Mouse clicks, drags, wheel scrolls, and hover route through the dedicated high-priority
    // UserInput channel (~0.5ms one-way) so display_id matches Android 14 GSI's live SurfaceFlinger
    // display. Keyboard events route through UserInputNative (/dev/uinput virtual_keyboard, ~0.4ms RTT).
    {
        std::lock_guard lock(inputQueueMutex_);
        if (action == 0u || action == 1u || action == 4u) {
            // Priority preemption: drop stale queued HoverMove events ahead of clicks/scrolls
            // so clicks and wheel scrolls hit Android immediately (<1-2ms).
            for (auto it = inputQueue_.begin(); it != inputQueue_.end(); ) {
                if (!it->isKey && !it->isTouch && it->action == 3u) {
                    it = inputQueue_.erase(it);
                } else {
                    ++it;
                }
            }
        }
        if (!inputQueue_.empty()) {
            auto& back = inputQueue_.back();
            if (!back.isKey && !back.isTouch && back.taskId == taskId && back.action == action) {
                if ((action == 2u || action == 3u) && back.buttonsMask == buttonsMask) {
                    back.x = x;
                    back.y = y;
                    back.modMask = modMask;
                    return true;
                }
                if (action == 4u) {
                    back.x = x;
                    back.y = y;
                    back.vScroll += vScroll;
                    back.hScroll += hScroll;
                    back.modMask = modMask;
                    return true;
                }
            }
        }
        if (inputQueue_.size() >= 128) {
            for (auto it = inputQueue_.begin(); it != inputQueue_.end(); ++it) {
                if (!it->isKey && !it->isTouch && it->action == 3u) {
                    inputQueue_.erase(it);
                    break;
                }
            }
        }
        QueuedInputEvent ev{};
        ev.isKey = false;
        ev.isTouch = false;
        ev.taskId = taskId;
        ev.wsaDisplayId = wsaDisplayId;
        ev.action = action;
        ev.x = x;
        ev.y = y;
        ev.button = button;
        ev.buttonsMask = buttonsMask;
        ev.vScroll = vScroll;
        ev.hScroll = hScroll;
        ev.modMask = modMask;
        inputQueue_.push_back(ev);
    }
    inputQueueCv_.notify_one();
    return true;
}

bool RcmServer::SendTouchFrame(const TouchFrame& frame) noexcept {
    if (stop_.load(std::memory_order_acquire) || frame.pointerCount == 0u) {
        return false;
    }
    {
        std::lock_guard lock(inputQueueMutex_);
        if (frame.touchAction != 4u) {
            // Preempt queued mouse hover ahead of real touch Down/Up/Cancel transitions.
            for (auto it = inputQueue_.begin(); it != inputQueue_.end(); ) {
                if (!it->isKey && !it->isTouch && it->action == 3u) {
                    it = inputQueue_.erase(it);
                } else {
                    ++it;
                }
            }
        }
        if (frame.touchAction == 4u && !inputQueue_.empty()) {
            auto& back = inputQueue_.back();
            if (back.isTouch && back.touchFrame.touchAction == 4u &&
                back.touchFrame.taskId == frame.taskId &&
                back.touchFrame.pointerCount == frame.pointerCount) {
                back.touchFrame = frame;
                return true;
            }
        }
        QueuedInputEvent ev{};
        ev.isKey = false;
        ev.isTouch = true;
        ev.taskId = frame.taskId;
        ev.wsaDisplayId = frame.wsaDisplayId;
        ev.touchFrame = frame;
        if (ev.touchFrame.pointerCount > TouchFrame::kMaxPointers) {
            ev.touchFrame.pointerCount = TouchFrame::kMaxPointers;
        }
        inputQueue_.push_back(ev);
    }
    inputQueueCv_.notify_one();
    return true;
}

bool RcmServer::SendKeyboardInput(int32_t taskId, uint32_t vk, bool down, uint32_t scanCode) noexcept {
    if (stop_.load(std::memory_order_acquire)) {
        return false;
    }
    const uint8_t modMask = SnapshotModifierMask();
    // Route keyboard events through Android's native C++ /dev/uinput channel when ready.
    if (!serialInput_ && nativeTouchscreenReady_.load(std::memory_order_acquire)) {
        {
            std::lock_guard lock(nativeInputQueueMutex_);
            QueuedNativeInputEvent nev{};
            nev.isKey = true;
            nev.taskId = taskId;
            nev.vk = vk;
            nev.keyDown = down;
            nev.scanCode = scanCode;
            nev.modMask = modMask;
            nativeInputQueue_.push_back(nev);
        }
        nativeInputQueueCv_.notify_one();
        return true;
    }
    {
        std::lock_guard lock(inputQueueMutex_);
        QueuedInputEvent ev{};
        ev.isKey = true;
        ev.taskId = taskId;
        ev.vk = vk;
        ev.keyDown = down;
        ev.scanCode = scanCode;
        ev.modMask = modMask;
        inputQueue_.push_back(ev);
    }
    inputQueueCv_.notify_one();
    return true;
}

bool RcmServer::SendTouchInputDirect(
    uint64_t dispId,
    uint32_t touchAction,
    float x,
    float y,
    float pressure) noexcept {
    const SOCKET s = userInputSockAtomic_.load(std::memory_order_acquire);
    if ((!serialInput_ && s == INVALID_SOCKET) || stop_.load(std::memory_order_acquire)) {
        return false;
    }

    thread_local std::vector<uint8_t> ptrBuf;
    thread_local std::vector<uint8_t> touchBuf;
    thread_local std::vector<uint8_t> uiMsg;
    thread_local std::vector<uint8_t> callBuf;
    thread_local std::vector<uint8_t> pktBuf;
    ptrBuf.clear();
    touchBuf.clear();
    uiMsg.clear();

    // UserInput$TouchMessage$TouchPointer:
    //   1: pointer_id = 0, 2: x_position, 3: y_position, 4: tool_type = 0 (Finger), 6: pressure
    AppendTagVarint(ptrBuf, 1, 0u);
    AppendTagFloat(ptrBuf, 2, x);
    AppendTagFloat(ptrBuf, 3, y);
    AppendTagVarint(ptrBuf, 4, 0u); // ToolType::Finger -> TOOL_TYPE_FINGER
    AppendTagFloat(ptrBuf, 6, pressure);

    // UserInput$TouchMessage:
    //   1: display_id, 2: touch_action (0=InitialDown, 1=FinalUp, 4=Move, 5=Cancel),
    //   3: touch_pointers, 4: action_pointer_index = 0
    AppendTagVarint(touchBuf, 1, dispId);
    AppendTagVarint(touchBuf, 2, touchAction);
    AppendTagBytes(touchBuf, 3, ptrBuf);
    AppendTagVarint(touchBuf, 4, 0u);

    // UserInput$UserInputMessage: 1: message_type = 2 (TouchMessage), 3: touch_message
    AppendTagVarint(uiMsg, 1, 2u);
    AppendTagBytes(uiMsg, 3, touchBuf);

    const uint64_t cid = nextCallId_.fetch_add(1, std::memory_order_relaxed);
    BuildApiCallInto(callBuf, cid, uiMsg);
    if (!serialInput_) RecordInputCallStart(cid, false);
    std::lock_guard sendLock(userInputSendMutex_);
    return SendFramedReusable(s, callBuf, pktBuf, serialInput_);
}

bool RcmServer::SendTouchFrameDirect(const TouchFrame& frame) noexcept {
    const SOCKET s = userInputSockAtomic_.load(std::memory_order_acquire);
    if ((!serialInput_ && s == INVALID_SOCKET) || stop_.load(std::memory_order_acquire) || frame.pointerCount == 0u) {
        return false;
    }

    const uint64_t dispId = (frame.wsaDisplayId != 0)
        ? frame.wsaDisplayId
        : primaryWsaDisplayId_.load(std::memory_order_acquire);
    const uint32_t count = (frame.pointerCount <= TouchFrame::kMaxPointers)
        ? frame.pointerCount
        : TouchFrame::kMaxPointers;

    // If a mouse-emulated left-button touch stream was left open, close it cleanly before a native touch down.
    if (leftTouchActive_ && frame.touchAction == 0u) {
        SendTouchInputDirect(
            lastTouchDispId_ ? lastTouchDispId_ : dispId,
            1u /* FinalUp */,
            frame.pointers[0].x,
            frame.pointers[0].y,
            0.0f);
        leftTouchActive_ = false;
        lastTouchDispId_ = 0;
    }
    lastSentMouseStream_ = false;

    thread_local std::vector<uint8_t> ptrBuf;
    thread_local std::vector<uint8_t> touchBuf;
    thread_local std::vector<uint8_t> uiMsg;
    thread_local std::vector<uint8_t> callBuf;
    thread_local std::vector<uint8_t> pktBuf;
    touchBuf.clear();
    uiMsg.clear();

    // UserInput$TouchMessage:
    //   1: display_id
    //   2: touch_action (0=InitialDown, 1=FinalUp, 2=IntermediateDown, 3=IntermediateUp, 4=Move, 5=Cancel)
    //   3: repeated touch_pointers
    //   4: action_pointer_index
    AppendTagVarint(touchBuf, 1, dispId);
    AppendTagVarint(touchBuf, 2, frame.touchAction);
    for (uint32_t i = 0; i < count; ++i) {
        const auto& c = frame.pointers[i];
        ptrBuf.clear();
        AppendTagVarint(ptrBuf, 1, static_cast<uint64_t>(c.pointerId >= 0 ? c.pointerId : 0));
        AppendTagFloat(ptrBuf, 2, c.x);
        AppendTagFloat(ptrBuf, 3, c.y);
        AppendTagVarint(ptrBuf, 4, static_cast<uint64_t>(c.toolType <= 2u ? c.toolType : 0u));
        if (c.penButtonDown != 0u) {
            AppendTagVarint(ptrBuf, 5, 1u);
        }
        AppendTagFloat(ptrBuf, 6, c.pressure);
        AppendTagBytes(touchBuf, 3, ptrBuf);
    }
    const uint32_t actIdx = (frame.actionPointerIndex < count) ? frame.actionPointerIndex : 0u;
    AppendTagVarint(touchBuf, 4, actIdx);

    // UserInput$UserInputMessage: 1: message_type = 2 (TouchMessage), 3: touch_message
    AppendTagVarint(uiMsg, 1, 2u);
    AppendTagBytes(uiMsg, 3, touchBuf);

    const uint64_t cid = nextCallId_.fetch_add(1, std::memory_order_relaxed);
    BuildApiCallInto(callBuf, cid, uiMsg);
    if (!serialInput_) RecordInputCallStart(cid, false);
    std::lock_guard sendLock(userInputSendMutex_);
    return SendFramedReusable(s, callBuf, pktBuf, serialInput_);
}

bool RcmServer::SendMouseInputDirect(
    int32_t taskId,
    uint64_t wsaDisplayId,
    uint32_t action,
    float x,
    float y,
    uint32_t button,
    uint32_t buttonsMask,
    float vScroll,
    float hScroll,
    uint8_t modMask) noexcept {
    const SOCKET s = userInputSockAtomic_.load(std::memory_order_acquire);
    if ((!serialInput_ && s == INVALID_SOCKET) || stop_.load(std::memory_order_acquire)) {
        return false;
    }

    const uint64_t dispId = (wsaDisplayId != 0) ? wsaDisplayId : primaryWsaDisplayId_.load(std::memory_order_acquire);
    (void)taskId;

    // Route pure Left-button Down / Drag / Up through clean UserInput$TouchMessage (SOURCE_TOUCHSCREEN,
    // TOOL_TYPE_FINGER, buttonState=0, no illegal ACTION_BUTTON_PRESS/RELEASE on touchscreen).
    // This restores native finger-swipe gestures in touch-first mobile pages/apps (Chrome m.youtube.com/shorts,
    // TikTok, Bilibili, ViewPager2, pull-to-refresh) while keeping Hover, Wheel Scroll, and Right/Middle clicks
    // on native SOURCE_MOUSE.
    // When transitioning from an active SOURCE_MOUSE hover/scroll stream on deviceId=-1 to SOURCE_TOUCHSCREEN,
    // emit a single Cancel transition packet first so Android 15 InputDispatcher cleanly closes the old MOUSE
    // stream instead of dropping the real InitialDown click!
    if (action == 0u && button == 1u && buttonsMask == 1u) {
        if (leftTouchActive_) {
            SendTouchInputDirect(lastTouchDispId_ ? lastTouchDispId_ : dispId, 1u /* FinalUp */, x, y, 0.0f);
            leftTouchActive_ = false;
        }
        // Do NOT emit a duplicate priming InitialDown when transitioning from MOUSE hover:
        // Android 15 InputDispatcher/InputVerifier accepts a single clean TOUCHSCREEN InitialDown
        // directly after HOVER_MOVE, whereas two back-to-back InitialDown packets trigger
        // "Invalid DOWN event - pointers already down for device DeviceId(-1)" and fail injection!
        lastSentMouseStream_ = false;
        leftTouchActive_ = true;
        lastTouchDispId_ = dispId;
        return SendTouchInputDirect(dispId, 0u /* InitialDown */, x, y, 1.0f);
    }
    if (action == 2u && leftTouchActive_) {
        return SendTouchInputDirect(lastTouchDispId_ ? lastTouchDispId_ : dispId, 4u /* Move */, x, y, 1.0f);
    }
    if (action == 1u && button == 1u && leftTouchActive_) {
        const uint64_t tDisp = lastTouchDispId_ ? lastTouchDispId_ : dispId;
        leftTouchActive_ = false;
        lastTouchDispId_ = 0;
        lastSentMouseStream_ = false;
        return SendTouchInputDirect(tDisp, 1u /* FinalUp */, x, y, 0.0f);
    }
    if (leftTouchActive_ && action == 3u && buttonsMask == 0u) {
        const uint64_t tDisp = lastTouchDispId_ ? lastTouchDispId_ : dispId;
        leftTouchActive_ = false;
        lastTouchDispId_ = 0;
        SendTouchInputDirect(tDisp, 1u /* FinalUp */, x, y, 0.0f);
    }

    thread_local std::vector<uint8_t> btnState;
    thread_local std::vector<uint8_t> modKeys;
    thread_local std::vector<uint8_t> mouse;
    thread_local std::vector<uint8_t> uiMsg;
    thread_local std::vector<uint8_t> callBuf;
    thread_local std::vector<uint8_t> pktBuf;
    btnState.clear();
    mouse.clear();
    uiMsg.clear();

    AppendTagVarint(btnState, 1, (buttonsMask & 1u) ? 1u : 0u);
    AppendTagVarint(btnState, 2, (buttonsMask & 2u) ? 1u : 0u);
    AppendTagVarint(btnState, 3, (buttonsMask & 4u) ? 1u : 0u);
    AppendModifierKeysFromMask(modKeys, modMask);

    constexpr bool emulateTouch = false;

    AppendTagVarint(mouse, 1, dispId);                 // display_id (matches Shell::WindowInfo.wsa_display_id)
    AppendTagVarint(mouse, 2, emulateTouch ? 1u : 0u); // emulate_touch = 0 (native SOURCE_MOUSE for hover/scroll/right/middle)
    AppendTagVarint(mouse, 3, action);                 // 0=Down,1=Up,2=Drag,3=Hover,4=Scroll
    AppendTagFloat(mouse, 4, x);
    AppendTagFloat(mouse, 5, y);
    AppendTagVarint(mouse, 6, button);     // 0=None,1=Left,2=Right,3=Middle
    AppendTagBytes(mouse, 7, btnState);
    AppendTagBytes(mouse, 8, modKeys);
    if (action == 4) {
        // Original WsaClient (0x14016d38b..0x14016d39c) populates BOTH vertical & horizontal scroll fields.
        AppendTagFloat(mouse, 9, vScroll);
        AppendTagFloat(mouse, 10, hScroll);
    }
    // Intentionally omit field 11 (target_task_id, default -1) on MouseMessage:
    // Shell::SetFocusedWindow (on WM_ACTIVATE) already brings the task to front.
    // Sending target_task_id on every click makes UserInputRedirectionHandler call
    // ActivityManager.moveTaskToFront(tid) synchronously (~50-400ms stall) and momentarily
    // steals focus from child-UID activities (e.g. com.android.settings.intelligence),
    // causing Android 14 ClipboardService to deny right-click paste!

    AppendTagVarint(uiMsg, 1, 1); // MouseMessage
    AppendTagBytes(uiMsg, 2, mouse);
    const uint64_t cid = nextCallId_.fetch_add(1, std::memory_order_relaxed);
    BuildApiCallInto(callBuf, cid, uiMsg);
    if (!serialInput_) RecordInputCallStart(cid, false);
    lastSentMouseStream_ = true;
    std::lock_guard sendLock(userInputSendMutex_);
    return SendFramedReusable(s, callBuf, pktBuf, serialInput_);
}

bool RcmServer::SendKeyboardInputDirect(
    int32_t taskId,
    uint32_t vk,
    bool down,
    uint32_t scanCode,
    uint8_t modMask) noexcept {
    const SOCKET s = userInputSockAtomic_.load(std::memory_order_acquire);
    if ((!serialInput_ && s == INVALID_SOCKET) || stop_.load(std::memory_order_acquire)) {
        return false;
    }

    thread_local std::vector<uint8_t> modKeys;
    thread_local std::vector<uint8_t> key;
    thread_local std::vector<uint8_t> uiMsg;
    thread_local std::vector<uint8_t> callBuf;
    thread_local std::vector<uint8_t> pktBuf;
    AppendModifierKeysFromMask(modKeys, modMask);
    key.clear();
    uiMsg.clear();

    AppendTagVarint(key, 1, vk);
    AppendTagVarint(key, 2, down ? 1u : 0u);
    AppendTagBytes(key, 3, modKeys);
    AppendTagVarint(key, 4, 1); // repeat_count = 1
    AppendTagVarint(key, 5, scanCode);
    if (serialInput_) {
        if (taskId <= 2) return false;
        AppendTagVarint(key, 6, static_cast<uint32_t>(taskId));
    }

    AppendTagVarint(uiMsg, 1, 3); // KeyboardMessage
    AppendTagBytes(uiMsg, 4, key);
    const uint64_t cid = nextCallId_.fetch_add(1, std::memory_order_relaxed);
    BuildApiCallInto(callBuf, cid, uiMsg);
    if (!serialInput_) RecordInputCallStart(cid, false);
    std::lock_guard sendLock(userInputSendMutex_);
    return SendFramedReusable(s, callBuf, pktBuf, serialInput_);
}

bool RcmServer::SelfTestInputPath() noexcept {
    // 1. Verify modifier mask encoding (7 fields: Ctrl, Shift, Alt, Caps, Num, Scroll, Win)
    std::vector<uint8_t> mk;
    AppendModifierKeysFromMask(mk, 0x55u); // bits 0(Ctrl),2(Alt),4(Num),6(Win)
    if (mk.size() != 14u || mk[0] != 0x08u || mk[1] != 1u ||
        mk[2] != 0x10u || mk[3] != 0u ||
        mk[4] != 0x18u || mk[5] != 1u ||
        mk[12] != 0x38u || mk[13] != 1u) {
        return false;
    }

    // 2. Verify high-polling mouse coalescing (10,000 hover moves + click preemption + scroll accumulation)
    RcmServer srv;
    srv.stop_.store(false, std::memory_order_release);
    for (int i = 0; i < 10000; ++i) {
        srv.SendMouseInput(10, 100, 3u, static_cast<float>(i), static_cast<float>(i * 2), 0u, 0u, 0.0f, 0.0f);
    }
    {
        std::lock_guard lock(srv.inputQueueMutex_);
        if (srv.inputQueue_.size() != 1u || srv.inputQueue_.front().x != 9999.0f) {
            return false;
        }
    }
    // Click must preempt queued hover!
    srv.SendMouseInput(10, 100, 0u, 500.0f, 300.0f, 1u, 1u, 0.0f, 0.0f);
    {
        std::lock_guard lock(srv.inputQueueMutex_);
        if (srv.inputQueue_.size() != 1u || srv.inputQueue_.front().action != 0u) {
            return false;
        }
    }
    // Consecutive scrolls must accumulate delta cleanly!
    srv.SendMouseInput(10, 100, 4u, 500.0f, 300.0f, 0u, 0u, 1.0f, 0.0f);
    srv.SendMouseInput(10, 100, 4u, 500.0f, 300.0f, 0u, 0u, 1.0f, -0.5f);
    {
        std::lock_guard lock(srv.inputQueueMutex_);
        if (srv.inputQueue_.size() != 2u ||
            srv.inputQueue_.back().action != 4u ||
            srv.inputQueue_.back().vScroll != 2.0f ||
            srv.inputQueue_.back().hScroll != -0.5f) {
            return false;
        }
    }

    // 3. Verify native multi-touch queuing: Down/IntermediateDown never coalesce; consecutive 2-finger Moves coalesce!
    TouchFrame tf{};
    tf.taskId = 10;
    tf.wsaDisplayId = 100;
    tf.touchAction = 0u; // InitialDown
    tf.actionPointerIndex = 0u;
    tf.pointerCount = 1u;
    tf.pointers[0] = {0, 100.0f, 200.0f, 1.0f, 0u, 0u, {}};
    srv.SendTouchFrame(tf);

    tf.touchAction = 2u; // IntermediateDown (2nd finger)
    tf.actionPointerIndex = 1u;
    tf.pointerCount = 2u;
    tf.pointers[1] = {1, 300.0f, 400.0f, 0.8f, 0u, 0u, {}};
    srv.SendTouchFrame(tf);

    tf.touchAction = 4u; // Move (2 fingers) x 50 bursts -> must coalesce to 1 Move
    tf.actionPointerIndex = 0u;
    for (int i = 0; i < 50; ++i) {
        tf.pointers[0].x = 100.0f + static_cast<float>(i);
        tf.pointers[1].x = 300.0f - static_cast<float>(i);
        srv.SendTouchFrame(tf);
    }
    {
        std::lock_guard lock(srv.inputQueueMutex_);
        // 2 prior mouse/scroll + InitialDown + IntermediateDown + 1 coalesced Move = 5
        if (srv.inputQueue_.size() != 5u ||
            !srv.inputQueue_.back().isTouch ||
            srv.inputQueue_.back().touchFrame.touchAction != 4u ||
            srv.inputQueue_.back().touchFrame.pointerCount != 2u ||
            srv.inputQueue_.back().touchFrame.pointers[0].x != 149.0f) {
            return false;
        }
    }
    return true;
}

void RcmServer::HandleCompositionDestroyLayer(const std::vector<uint8_t>& compMsg) noexcept {
    if (!display_ || compMsg.empty()) {
        return;
    }
    // CompositionMessage { 1: message_type=4, 5: DestroyLayer { 1: uint64 layer_id } }
    size_t pos = 0;
    while (pos < compMsg.size()) {
        uint64_t tag = 0;
        if (!ParseVarint(compMsg.data(), compMsg.size(), pos, tag)) break;
        const uint32_t fn = static_cast<uint32_t>(tag >> 3);
        const uint32_t wt = static_cast<uint32_t>(tag & 7u);
        if (fn == 5 && wt == 2) {
            uint64_t subLen = 0;
            if (!ParseVarint(compMsg.data(), compMsg.size(), pos, subLen) || subLen > compMsg.size() - pos) break;
            const uint8_t* sub = compMsg.data() + pos;
            const size_t sLen = static_cast<size_t>(subLen);
            pos += sLen;
            size_t sp = 0;
            while (sp < sLen) {
                uint64_t stag = 0;
                if (!ParseVarint(sub, sLen, sp, stag)) break;
                const uint32_t sfn = static_cast<uint32_t>(stag >> 3);
                const uint32_t swt = static_cast<uint32_t>(stag & 7u);
                if (sfn == 1 && swt == 0) {
                    uint64_t layerId = 0;
                    if (ParseVarint(sub, sLen, sp, layerId) && layerId != 0) {
                        display_->DestroyLayer(layerId);
                    }
                } else if (!SkipProtoField(sub, sLen, sp, swt)) {
                    break;
                }
            }
        } else if (!SkipProtoField(compMsg.data(), compMsg.size(), pos, wt)) {
            break;
        }
    }
}

void RcmServer::HandleCompositionPresent(const std::vector<uint8_t>& compMsg) noexcept {
    if (!display_ || compMsg.empty()) {
        return;
    }

    struct ParsedLayer {
        uint64_t renderer = 0;
        GskLayerDesc gsk{};
        int32_t pxW = 0;
        int32_t pxH = 0;
        int32_t pxFmt = 0;
        int32_t pxStride = 0;
        std::vector<uint8_t> pxBytes;
    };

    auto parseLayerState = [](const uint8_t* layerData, size_t layerLen) -> ParsedLayer {
        ParsedLayer out{};
        size_t pos = 0;
        while (pos < layerLen) {
            uint64_t tag = 0;
            if (!ParseVarint(layerData, layerLen, pos, tag)) break;
            const uint32_t fn = static_cast<uint32_t>(tag >> 3);
            const uint32_t wt = static_cast<uint32_t>(tag & 7u);
            if (fn == 1 && wt == 2) { // LayerState.buffer (BufferState)
                uint64_t bufLen = 0;
                if (!ParseVarint(layerData, layerLen, pos, bufLen) || bufLen > layerLen - pos) break;
                const uint8_t* bs = layerData + pos;
                const size_t bsLen = static_cast<size_t>(bufLen);
                pos += bsLen;

                size_t bp = 0;
                while (bp < bsLen) {
                    uint64_t btag = 0;
                    if (!ParseVarint(bs, bsLen, bp, btag)) break;
                    const uint32_t bfn = static_cast<uint32_t>(btag >> 3);
                    const uint32_t bwt = static_cast<uint32_t>(btag & 7u);
                    if (bfn == 1 && bwt == 0) {
                        ParseVarint(bs, bsLen, bp, out.renderer);
                    } else if (bfn == 3 && bwt == 2) { // update_buffer_handle_gsk
                        uint64_t gl = 0;
                        if (!ParseVarint(bs, bsLen, bp, gl) || gl > bsLen - bp) break;
                        const uint8_t* g = bs + bp;
                        const size_t gLen = static_cast<size_t>(gl);
                        bp += gLen;
                        size_t gp = 0;
                        while (gp < gLen) {
                            uint64_t gtag = 0;
                            if (!ParseVarint(g, gLen, gp, gtag)) break;
                            const uint32_t gfn = static_cast<uint32_t>(gtag >> 3);
                            const uint32_t gwt = static_cast<uint32_t>(gtag & 7u);
                            if (gfn == 1 && gwt == 0) ParseVarint(g, gLen, gp, out.gsk.textureHandle);
                            else if (gfn == 2 && gwt == 0) ParseVarint(g, gLen, gp, out.gsk.fenceHandle);
                            else if (gfn == 3 && gwt == 0) ParseVarint(g, gLen, gp, out.gsk.fenceValue);
                            else if (!SkipProtoField(g, gLen, gp, gwt)) break;
                        }
                    } else if (bfn == 2 && bwt == 2) { // update_buffer_pixels
                        uint64_t pl = 0;
                        if (!ParseVarint(bs, bsLen, bp, pl) || pl > bsLen - bp) break;
                        const uint8_t* p = bs + bp;
                        const size_t pLen = static_cast<size_t>(pl);
                        bp += pLen;
                        size_t pp = 0;
                        while (pp < pLen) {
                            uint64_t ptag = 0;
                            if (!ParseVarint(p, pLen, pp, ptag)) break;
                            const uint32_t pfn = static_cast<uint32_t>(ptag >> 3);
                            const uint32_t pwt = static_cast<uint32_t>(ptag & 7u);
                            uint64_t v = 0;
                            if (pfn == 1 && pwt == 0) { ParseVarint(p, pLen, pp, v); out.pxW = static_cast<int32_t>(v); }
                            else if (pfn == 2 && pwt == 0) { ParseVarint(p, pLen, pp, v); out.pxH = static_cast<int32_t>(v); }
                            else if (pfn == 3 && pwt == 0) { ParseVarint(p, pLen, pp, v); out.pxFmt = static_cast<int32_t>(v); }
                            else if (pfn == 4 && pwt == 0) { ParseVarint(p, pLen, pp, v); out.pxStride = static_cast<int32_t>(v); }
                            else if (pfn == 6 && pwt == 2) {
                                uint64_t bl = 0;
                                if (!ParseVarint(p, pLen, pp, bl) || bl > pLen - pp) break;
                                out.pxBytes.assign(p + pp, p + pp + static_cast<size_t>(bl));
                                pp += static_cast<size_t>(bl);
                            } else if (!SkipProtoField(p, pLen, pp, pwt)) break;
                        }
                    } else if (!SkipProtoField(bs, bsLen, bp, bwt)) {
                        break;
                    }
                }
            } else if (fn == 2 && wt == 0) { // LayerState.task_id
                uint64_t tid = 0;
                if (ParseVarint(layerData, layerLen, pos, tid)) {
                    out.gsk.taskId = static_cast<int32_t>(tid);
                }
            } else if (fn == 3 && wt == 2) { // LayerState.display_frame (Rect { 3:left, 4:top, 5:right, 6:bottom })
                uint64_t rl = 0;
                if (!ParseVarint(layerData, layerLen, pos, rl) || rl > layerLen - pos) break;
                const uint8_t* r = layerData + pos;
                const size_t rLen = static_cast<size_t>(rl);
                pos += rLen;
                size_t rp = 0;
                while (rp < rLen) {
                    uint64_t rtag = 0;
                    if (!ParseVarint(r, rLen, rp, rtag)) break;
                    const uint32_t rfn = static_cast<uint32_t>(rtag >> 3);
                    const uint32_t rwt = static_cast<uint32_t>(rtag & 7u);
                    uint64_t rv = 0;
                    if (rwt == 0 && ParseVarint(r, rLen, rp, rv)) {
                        const int32_t iv = static_cast<int32_t>(static_cast<uint32_t>(rv));
                        if (rfn == 3) out.gsk.left = iv;
                        else if (rfn == 4) out.gsk.top = iv;
                        else if (rfn == 5) out.gsk.right = iv;
                        else if (rfn == 6) out.gsk.bottom = iv;
                    } else if (!SkipProtoField(r, rLen, rp, rwt)) {
                        break;
                    }
                }
            } else if (fn == 4 && wt == 2) { // LayerState.source_crop (FRect { 3:left, 4:top, 5:right, 6:bottom })
                uint64_t fl = 0;
                if (!ParseVarint(layerData, layerLen, pos, fl) || fl > layerLen - pos) break;
                const uint8_t* f = layerData + pos;
                const size_t fLen = static_cast<size_t>(fl);
                pos += fLen;
                size_t fp = 0;
                while (fp < fLen) {
                    uint64_t ftag = 0;
                    if (!ParseVarint(f, fLen, fp, ftag)) break;
                    const uint32_t ffn = static_cast<uint32_t>(ftag >> 3);
                    const uint32_t fwt = static_cast<uint32_t>(ftag & 7u);
                    if (fwt == 5 && fp + 4 <= fLen) {
                        float fv = 0.0f;
                        std::memcpy(&fv, f + fp, sizeof(fv));
                        fp += 4;
                        out.gsk.hasCrop = true;
                        if (ffn == 3) out.gsk.cropLeft = fv;
                        else if (ffn == 4) out.gsk.cropTop = fv;
                        else if (ffn == 5) out.gsk.cropRight = fv;
                        else if (ffn == 6) out.gsk.cropBottom = fv;
                    } else if (!SkipProtoField(f, fLen, fp, fwt)) {
                        break;
                    }
                }
            } else if (fn == 6 && wt == 0) { // LayerState.layer_id
                ParseVarint(layerData, layerLen, pos, out.gsk.layerId);
            } else if (!SkipProtoField(layerData, layerLen, pos, wt)) {
                break;
            }
        }
        return out;
    };

    // CompositionMessage { 1: message_type, 3: Present present }
    size_t pos = 0;
    while (pos < compMsg.size()) {
        uint64_t tag = 0;
        if (!ParseVarint(compMsg.data(), compMsg.size(), pos, tag)) break;
        const uint32_t fn = static_cast<uint32_t>(tag >> 3);
        const uint32_t wt = static_cast<uint32_t>(tag & 7u);
        if (fn == 3 && wt == 2) {
            uint64_t pLen = 0;
            if (!ParseVarint(compMsg.data(), compMsg.size(), pos, pLen) || pLen > compMsg.size() - pos) break;
            const uint8_t* pData = compMsg.data() + pos;
            const size_t pSize = static_cast<size_t>(pLen);
            pos += pSize;

            // Present { 1: display_id, 2: repeated device_layers, 3: repeated client_layers, 4: optional client_target }
            uint64_t presentDisplayId = 0;
            std::vector<ParsedLayer> deviceLayers;
            std::vector<ParsedLayer> clientLayers;
            ParsedLayer clientTarget{};
            bool hasClientTarget = false;
            size_t pp = 0;
            while (pp < pSize) {
                uint64_t ptag = 0;
                if (!ParseVarint(pData, pSize, pp, ptag)) break;
                const uint32_t pfn = static_cast<uint32_t>(ptag >> 3);
                const uint32_t pwt = static_cast<uint32_t>(ptag & 7u);
                if (pfn == 1 && pwt == 0) {
                    ParseVarint(pData, pSize, pp, presentDisplayId);
                } else if ((pfn == 2 || pfn == 3 || pfn == 4) && pwt == 2) {
                    uint64_t ll = 0;
                    if (!ParseVarint(pData, pSize, pp, ll) || ll > pSize - pp) break;
                    ParsedLayer parsed = parseLayerState(pData + pp, static_cast<size_t>(ll));
                    parsed.gsk.displayId = presentDisplayId;
                    pp += static_cast<size_t>(ll);
                    if (pfn == 2) {
                        deviceLayers.push_back(std::move(parsed));
                    } else if (pfn == 3) {
                        clientLayers.push_back(std::move(parsed));
                    } else {
                        clientTarget = std::move(parsed);
                        hasClientTarget = true;
                    }
                } else if (!SkipProtoField(pData, pSize, pp, pwt)) {
                    break;
                }
            }
            if (presentDisplayId != 0) {
                int32_t boundTaskId = 0;
                {
                    HwcDisplayTaskResolver resolver;
                    {
                        std::lock_guard obsLock(shellObserverMutex_);
                        resolver = hwcDisplayTaskResolver_;
                    }
                    if (resolver) {
                        boundTaskId = resolver(presentDisplayId);
                    }
                }
                for (auto& d : deviceLayers) {
                    d.gsk.displayId = presentDisplayId;
                    if (boundTaskId > 2 && d.gsk.taskId <= 0) {
                        d.gsk.taskId = boundTaskId;
                    }
                }
                for (auto& c : clientLayers) {
                    c.gsk.displayId = presentDisplayId;
                    if (boundTaskId > 2 && c.gsk.taskId <= 0) {
                        c.gsk.taskId = boundTaskId;
                    }
                }
                if (hasClientTarget) clientTarget.gsk.displayId = presentDisplayId;
                static std::atomic<uint32_t> s_secDispLogs{0};
                if (s_secDispLogs.fetch_add(1, std::memory_order_relaxed) < 12) {
                    LogClientMessage(
                        L"Composition Present SECONDARY displayId=%llu boundTask=%d dev=%zu cli=%zu hasClientTarget=%u",
                        static_cast<unsigned long long>(presentDisplayId),
                        boundTaskId,
                        deviceLayers.size(),
                        clientLayers.size(),
                        hasClientTarget ? 1u : 0u);
                }
            }

            std::vector<GskLayerDesc> gskLayers;
            const ParsedLayer* pixelFallback = nullptr;
            bool hasInterestingLayer = !clientLayers.empty() || deviceLayers.size() > 1;
            bool hasAppDeviceLayer = false;
            for (const auto& lyr : deviceLayers) {
                if (lyr.gsk.taskId > 2) {
                    hasInterestingLayer = true;
                    hasAppDeviceLayer = true;
                }
                if (lyr.renderer == 1 && !lyr.pxBytes.empty()) {
                    pixelFallback = &lyr;
                } else if (lyr.gsk.textureHandle != 0 || lyr.gsk.layerId != 0) {
                    // Forward all active AND retained device_layers (including SurfaceView child layers
                    // whose task_id may be 0/-1) so DisplayHost can attribute & GPU-alpha-composite them!
                    gskLayers.push_back(lyr.gsk);
                }
            }

            // Client-composited layers (e.g. Android 13 two-pane Activity Embedding, animations,
            // rounded corners, split panes, AND GPU-converted YV12/YUV video SurfaceViews with taskId=0)
            // have renderer=0 / gsk=0 and are already composited by SurfaceFlinger into client_target
            // at each client_layer's display_frame coordinates!
            if (hasClientTarget && clientTarget.gsk.textureHandle != 0) {
                bool mappedAnyClientLayer = false;
                for (const auto& clyr : clientLayers) {
                    const bool hasValidRect = (clyr.gsk.right > clyr.gsk.left && clyr.gsk.bottom > clyr.gsk.top);
                    const bool isOrphanVideoOnActiveDisplay = (clyr.gsk.taskId <= 2 && (presentDisplayId != 0 || hasAppDeviceLayer));
                    if (hasValidRect && (clyr.gsk.taskId > 2 || isOrphanVideoOnActiveDisplay)) {
                        GskLayerDesc mapped = clyr.gsk;
                        mapped.textureHandle = clientTarget.gsk.textureHandle;
                        mapped.fenceHandle = clientTarget.gsk.fenceHandle;
                        mapped.fenceValue = clientTarget.gsk.fenceValue;
                        mapped.isClientLayer = true;
                        mapped.hasCrop = true;
                        mapped.cropLeft = static_cast<float>(mapped.left);
                        mapped.cropTop = static_cast<float>(mapped.top);
                        mapped.cropRight = static_cast<float>(mapped.right);
                        mapped.cropBottom = static_cast<float>(mapped.bottom);
                        gskLayers.push_back(mapped);
                        mappedAnyClientLayer = true;
                    }
                }
                if (!mappedAnyClientLayer) {
                    // Forward drain-only entry so DisplayHost ALWAYS returns client_target's KeyedMutex
                    // to Key 0 even when no visible app task used it (prevents 100ms gfxstream stall!).
                    GskLayerDesc drain = clientTarget.gsk;
                    drain.taskId = 0;
                    drain.isClientLayer = true;
                    gskLayers.push_back(drain);
                }
            }

            if (hasInterestingLayer) {
                static std::atomic<uint32_t> s_multiLogs{0};
                static std::atomic<uint32_t> s_stackedLogs{0};
                const bool logBoot = (s_multiLogs.load(std::memory_order_relaxed) < 8);
                const bool logStacked = (deviceLayers.size() >= 3 && s_stackedLogs.load(std::memory_order_relaxed) < 6);
                if (logBoot || logStacked) {
                    if (logBoot) s_multiLogs.fetch_add(1, std::memory_order_relaxed);
                    if (logStacked) s_stackedLogs.fetch_add(1, std::memory_order_relaxed);
                    for (size_t i = 0; i < deviceLayers.size(); ++i) {
                        const auto& l = deviceLayers[i];
                        LogClientMessage(
                            L"Composition Present dev[%zu/%zu]: renderer=%llu layer=%llu task=%d rect=[%d,%d,%d,%d] crop=[%.0f,%.0f,%.0f,%.0f](%d) gsk=0x%llX",
                            i, deviceLayers.size(),
                            static_cast<unsigned long long>(l.renderer),
                            static_cast<unsigned long long>(l.gsk.layerId),
                            l.gsk.taskId,
                            l.gsk.left, l.gsk.top, l.gsk.right, l.gsk.bottom,
                            l.gsk.cropLeft, l.gsk.cropTop, l.gsk.cropRight, l.gsk.cropBottom,
                            l.gsk.hasCrop ? 1 : 0,
                            static_cast<unsigned long long>(l.gsk.textureHandle));
                    }
                    for (size_t i = 0; i < clientLayers.size(); ++i) {
                        const auto& l = clientLayers[i];
                        LogClientMessage(L"Composition Present cli[%zu/%zu]: task=%d rect=[%d,%d,%d,%d] -> target=0x%llX",
                            i, clientLayers.size(),
                            l.gsk.taskId, l.gsk.left, l.gsk.top, l.gsk.right, l.gsk.bottom,
                            static_cast<unsigned long long>(hasClientTarget ? clientTarget.gsk.textureHandle : 0ULL));
                    }
                }
            }

            if (!gskLayers.empty()) {
                display_->PresentGskLayers(gskLayers);
                return;
            }
            if (pixelFallback) {
                display_->PresentPixels(
                    pixelFallback->gsk.taskId,
                    pixelFallback->pxW, pixelFallback->pxH, pixelFallback->pxFmt,
                    pixelFallback->pxStride, pixelFallback->pxBytes.data(), pixelFallback->pxBytes.size());
                return;
            }
        } else if (!SkipProtoField(compMsg.data(), compMsg.size(), pos, wt)) {
            break;
        }
    }
}

std::wstring RcmServer::FormatVmIdUpperNoBraces() const {
    wchar_t buf[64]{};
    _snwprintf_s(
        buf,
        _TRUNCATE,
        L"%08lX-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X",
        vmId_.Data1, vmId_.Data2, vmId_.Data3,
        vmId_.Data4[0], vmId_.Data4[1], vmId_.Data4[2], vmId_.Data4[3],
        vmId_.Data4[4], vmId_.Data4[5], vmId_.Data4[6], vmId_.Data4[7]);
    return buf;
}

void RcmServer::CloseClipboardShmLocked(ClipboardShm& shm) noexcept {
    if (shm.view) {
        UnmapViewOfFile(shm.view);
        shm.view = nullptr;
    }
    if (shm.mapHandle) {
        CloseHandle(shm.mapHandle);
        shm.mapHandle = nullptr;
    }
    if (shm.fileHandle != INVALID_HANDLE_VALUE) {
        CloseHandle(shm.fileHandle);
        shm.fileHandle = INVALID_HANDLE_VALUE;
    }
    shm.size = 0;
    shm.sectionName.clear();
}

bool RcmServer::EnsureClipboardShmLocked(ClipboardShm& shm, const std::string& sectionName, uint32_t minSize) noexcept {
    if (sectionName.empty()) {
        return false;
    }
    constexpr uint32_t kMinAlloc = 1024u * 1024u;
    constexpr uint32_t kMaxAlloc = 16u * 1024u * 1024u;
    const uint32_t desired = (std::min)(kMaxAlloc, (std::max)(kMinAlloc, (minSize + 4095u) & ~4095u));

    if (shm.view && shm.mapHandle && shm.size >= desired &&
        (shm.sectionName == sectionName || shm.sectionName.rfind(sectionName + "_", 0) == 0)) {
        return true;
    }
    CloseClipboardShmLocked(shm);

    std::wstring baseDir = sharedTempPath_;
    if (baseDir.empty()) {
        wchar_t tmp[MAX_PATH]{};
        const DWORD n = GetTempPathW(MAX_PATH, tmp);
        baseDir = (n > 0 && n < MAX_PATH) ? std::wstring(tmp, n) : L"C:\\Windows\\Temp";
    }
    std::filesystem::path shmDir = std::filesystem::path(baseDir) / L"SharedMemory";
    std::error_code ec;
    std::filesystem::create_directories(shmDir, ec);

    static std::atomic<uint32_t> s_clipShmGen{0};
    const std::wstring vmStr = FormatVmIdUpperNoBraces();

    for (int attempt = 0; attempt < 4; ++attempt) {
        const std::string activeSec = (attempt == 0 && shm.sectionName.empty())
            ? sectionName
            : (sectionName + "_" + std::to_string(s_clipShmGen.fetch_add(1, std::memory_order_relaxed) + 1u));
        const std::wstring wSec = Utf8ToWide(activeSec);
        const std::wstring filePath = (shmDir / wSec).wstring();
        HANDLE hFile = CreateFileW(
            filePath.c_str(),
            GENERIC_READ | GENERIC_WRITE | DELETE,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr,
            CREATE_ALWAYS,
            FILE_ATTRIBUTE_TEMPORARY | FILE_ATTRIBUTE_HIDDEN | FILE_FLAG_DELETE_ON_CLOSE,
            nullptr);
        if (hFile == INVALID_HANDLE_VALUE) {
            LogClientMessage(L"Clipboard: CreateFileW(%ls) failed err=%lu", filePath.c_str(), GetLastError());
            continue;
        }

        LARGE_INTEGER li{};
        li.QuadPart = static_cast<LONGLONG>(desired);
        if (!SetFilePointerEx(hFile, li, nullptr, FILE_BEGIN) || !SetEndOfFile(hFile)) {
            LogClientMessage(L"Clipboard: SetEndOfFile(%u) failed err=%lu", desired, GetLastError());
            CloseHandle(hFile);
            continue;
        }

        const std::wstring mapName = L"WSL\\" + vmStr + L"\\latte\\" + wSec;
        HANDLE hMap = CreateFileMappingW(hFile, nullptr, PAGE_READWRITE, 0, desired, mapName.c_str());
        const DWORD mapErr = GetLastError();
        if (!hMap) {
            LogClientMessage(L"Clipboard: CreateFileMappingW(%ls, %u) failed err=%lu",
                mapName.c_str(), desired, mapErr);
            CloseHandle(hFile);
            continue;
        }

        void* view = MapViewOfFile(hMap, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, 0);
        if (!view) {
            LogClientMessage(L"Clipboard: MapViewOfFile(%ls) failed err=%lu", mapName.c_str(), GetLastError());
            CloseHandle(hMap);
            CloseHandle(hFile);
            continue;
        }

        MEMORY_BASIC_INFORMATION mbi{};
        const SIZE_T actualRegion = (VirtualQuery(view, &mbi, sizeof(mbi)) == sizeof(mbi)) ? mbi.RegionSize : 0u;
        if (actualRegion < desired) {
            LogClientMessage(L"Clipboard: mapped section %ls smaller than requested (%zu < %u, err=%lu); retrying with fresh name",
                mapName.c_str(), static_cast<size_t>(actualRegion), desired, mapErr);
            UnmapViewOfFile(view);
            CloseHandle(hMap);
            CloseHandle(hFile);
            continue;
        }

        shm.sectionName = activeSec;
        shm.fileHandle = hFile;
        shm.mapHandle = hMap;
        shm.view = view;
        shm.size = static_cast<uint32_t>((std::min<SIZE_T>)(actualRegion, kMaxAlloc));
        return true;
    }
    return false;
}

bool RcmServer::SendClipboardTextToGuest(const std::wstring& text) noexcept {
    if (stop_.load(std::memory_order_acquire) || text.empty()) {
        return false;
    }
    SOCKET s = INVALID_SOCKET;
    {
        std::lock_guard lock(channelMutex_);
        s = clipboardSock_;
    }
    if (s == INVALID_SOCKET) {
        return false;
    }

    const std::string utf8 = WideToUtf8(text);
    if (utf8.empty() || utf8.size() > (15u * 1024u * 1024u)) {
        return false;
    }

    uint32_t shmSize = 0;
    std::string shmSecName;
    {
        std::lock_guard lock(clipboardShmMutex_);
        if (utf8 == lastClipTextFromGuest_) {
            return true;
        }
        if (!EnsureClipboardShmLocked(clientClipShm_, "client_clipboard", static_cast<uint32_t>(utf8.size() + 1))) {
            return false;
        }
        if (!clientClipShm_.view || clientClipShm_.size < utf8.size() + 1) {
            return false;
        }
        std::memcpy(clientClipShm_.view, utf8.data(), utf8.size());
        static_cast<uint8_t*>(clientClipShm_.view)[utf8.size()] = 0;
        shmSize = clientClipShm_.size;
        shmSecName = clientClipShm_.sectionName;
    }

    const uint64_t cid = nextCallId_.fetch_add(1, std::memory_order_relaxed);
    std::vector<uint8_t> actId;
    AppendTagString(actId, 1, "openwsa-clip-" + std::to_string(cid));

    // SharedMemory { 1: section_name, 2: size }
    std::vector<uint8_t> shmProto;
    AppendTagString(shmProto, 1, shmSecName);
    AppendTagVarint(shmProto, 2, shmSize);

    // ClipboardContentItem { 1: size, 2: offset=0, 3: content_item_type=Text(1) }
    std::vector<uint8_t> item;
    AppendTagVarint(item, 1, static_cast<uint64_t>(utf8.size()));
    AppendTagVarint(item, 2, 0);
    AppendTagVarint(item, 3, 1); // ContentItemType::Text

    // ClipboardData { 1: repeated clipboard_content }
    std::vector<uint8_t> clipData;
    AppendTagBytes(clipData, 1, item);

    // SetClipboardContent { 1: clipboard_shared_memory, 2: clipboard_data }
    std::vector<uint8_t> setContent;
    AppendTagBytes(setContent, 1, shmProto);
    AppendTagBytes(setContent, 2, clipData);

    // ClipboardMessage { 1: SetServerClipboardContent(1), 2: activity_id, 5: set_clipboard_content }
    std::vector<uint8_t> msg;
    AppendTagVarint(msg, 1, 1);
    AppendTagBytes(msg, 2, actId);
    AppendTagBytes(msg, 5, setContent);

    bool ok = false;
    {
        std::lock_guard sendLock(clipboardSendMutex_);
        ok = SendFramed(s, BuildApiCall(cid, msg));
    }
    LogClientMessage(L"Clipboard[Win->Android]: sent %zu UTF-8 bytes ok=%d", utf8.size(), ok ? 1 : 0);
    return ok;
}

void RcmServer::HandleClipboardMessage(SOCKET ch, uint64_t callId, bool isReply, const std::vector<uint8_t>& payload) noexcept {
    if (isReply) {
        return;
    }

    uint32_t msgType = 0;
    std::string actIdStr = "00000000-0000-0000-0000-000000000000";
    std::string shmName;
    uint32_t shmReqSize = 0;

    struct ClipItem {
        uint32_t size = 0;
        uint32_t offset = 0;
        uint32_t type = 0;
    };
    std::vector<ClipItem> items;

    auto parseSharedMem = [&](const uint8_t* d, size_t len) {
        size_t p = 0;
        while (p < len) {
            uint64_t tag = 0;
            if (!ParseVarint(d, len, p, tag)) break;
            const uint32_t fn = static_cast<uint32_t>(tag >> 3);
            const uint32_t wt = static_cast<uint32_t>(tag & 7u);
            if (fn == 1 && wt == 2) {
                uint64_t sl = 0;
                if (!ParseVarint(d, len, p, sl) || sl > len - p) break;
                shmName.assign(reinterpret_cast<const char*>(d + p), static_cast<size_t>(sl));
                p += static_cast<size_t>(sl);
            } else if (fn == 2 && wt == 0) {
                uint64_t v = 0;
                if (ParseVarint(d, len, p, v)) shmReqSize = static_cast<uint32_t>(v);
            } else if (!SkipProtoField(d, len, p, wt)) {
                break;
            }
        }
    };

    size_t pos = 0;
    while (pos < payload.size()) {
        uint64_t tag = 0;
        if (!ParseVarint(payload.data(), payload.size(), pos, tag)) break;
        const uint32_t fn = static_cast<uint32_t>(tag >> 3);
        const uint32_t wt = static_cast<uint32_t>(tag & 7u);
        if (fn == 1 && wt == 0) {
            uint64_t v = 0;
            if (ParseVarint(payload.data(), payload.size(), pos, v)) msgType = static_cast<uint32_t>(v);
        } else if (fn == 2 && wt == 2) { // ActivityId { 1: value }
            uint64_t subLen = 0;
            if (!ParseVarint(payload.data(), payload.size(), pos, subLen) || subLen > payload.size() - pos) break;
            const uint8_t* sub = payload.data() + pos;
            size_t sp = 0;
            while (sp < subLen) {
                uint64_t stag = 0;
                if (!ParseVarint(sub, static_cast<size_t>(subLen), sp, stag)) break;
                if ((stag >> 3) == 1 && (stag & 7u) == 2) {
                    uint64_t sl = 0;
                    if (!ParseVarint(sub, static_cast<size_t>(subLen), sp, sl) || sl > subLen - sp) break;
                    actIdStr.assign(reinterpret_cast<const char*>(sub + sp), static_cast<size_t>(sl));
                    sp += static_cast<size_t>(sl);
                } else if (!SkipProtoField(sub, static_cast<size_t>(subLen), sp, static_cast<uint32_t>(stag & 7u))) {
                    break;
                }
            }
            pos += static_cast<size_t>(subLen);
        } else if (fn == 4 && wt == 2) { // RequestSharedMemory { 1: SharedMemory }
            uint64_t subLen = 0;
            if (!ParseVarint(payload.data(), payload.size(), pos, subLen) || subLen > payload.size() - pos) break;
            const uint8_t* sub = payload.data() + pos;
            size_t sp = 0;
            while (sp < subLen) {
                uint64_t stag = 0;
                if (!ParseVarint(sub, static_cast<size_t>(subLen), sp, stag)) break;
                if ((stag >> 3) == 1 && (stag & 7u) == 2) {
                    uint64_t ml = 0;
                    if (!ParseVarint(sub, static_cast<size_t>(subLen), sp, ml) || ml > subLen - sp) break;
                    parseSharedMem(sub + sp, static_cast<size_t>(ml));
                    sp += static_cast<size_t>(ml);
                } else if (!SkipProtoField(sub, static_cast<size_t>(subLen), sp, static_cast<uint32_t>(stag & 7u))) {
                    break;
                }
            }
            pos += static_cast<size_t>(subLen);
        } else if (fn == 5 && wt == 2) { // SetClipboardContent { 1: SharedMemory, 2: ClipboardData }
            uint64_t subLen = 0;
            if (!ParseVarint(payload.data(), payload.size(), pos, subLen) || subLen > payload.size() - pos) break;
            const uint8_t* sub = payload.data() + pos;
            size_t sp = 0;
            while (sp < subLen) {
                uint64_t stag = 0;
                if (!ParseVarint(sub, static_cast<size_t>(subLen), sp, stag)) break;
                const uint32_t sfn = static_cast<uint32_t>(stag >> 3);
                const uint32_t swt = static_cast<uint32_t>(stag & 7u);
                if (sfn == 1 && swt == 2) {
                    uint64_t ml = 0;
                    if (!ParseVarint(sub, static_cast<size_t>(subLen), sp, ml) || ml > subLen - sp) break;
                    parseSharedMem(sub + sp, static_cast<size_t>(ml));
                    sp += static_cast<size_t>(ml);
                } else if (sfn == 2 && swt == 2) { // ClipboardData { 1: repeated ClipboardContentItem }
                    uint64_t dl = 0;
                    if (!ParseVarint(sub, static_cast<size_t>(subLen), sp, dl) || dl > subLen - sp) break;
                    const uint8_t* cd = sub + sp;
                    size_t dp = 0;
                    while (dp < dl) {
                        uint64_t dtag = 0;
                        if (!ParseVarint(cd, static_cast<size_t>(dl), dp, dtag)) break;
                        if ((dtag >> 3) == 1 && (dtag & 7u) == 2) {
                            uint64_t il = 0;
                            if (!ParseVarint(cd, static_cast<size_t>(dl), dp, il) || il > dl - dp) break;
                            const uint8_t* it = cd + dp;
                            size_t ip = 0;
                            ClipItem ci{};
                            while (ip < il) {
                                uint64_t itag = 0;
                                if (!ParseVarint(it, static_cast<size_t>(il), ip, itag)) break;
                                const uint32_t ifn = static_cast<uint32_t>(itag >> 3);
                                const uint32_t iwt = static_cast<uint32_t>(itag & 7u);
                                uint64_t iv = 0;
                                if (iwt == 0 && ParseVarint(it, static_cast<size_t>(il), ip, iv)) {
                                    if (ifn == 1) ci.size = static_cast<uint32_t>(iv);
                                    else if (ifn == 2) ci.offset = static_cast<uint32_t>(iv);
                                    else if (ifn == 3) ci.type = static_cast<uint32_t>(iv);
                                } else if (!SkipProtoField(it, static_cast<size_t>(il), ip, iwt)) {
                                    break;
                                }
                            }
                            items.push_back(ci);
                            dp += static_cast<size_t>(il);
                        } else if (!SkipProtoField(cd, static_cast<size_t>(dl), dp, static_cast<uint32_t>(dtag & 7u))) {
                            break;
                        }
                    }
                    sp += static_cast<size_t>(dl);
                } else if (!SkipProtoField(sub, static_cast<size_t>(subLen), sp, swt)) {
                    break;
                }
            }
            pos += static_cast<size_t>(subLen);
        } else if (!SkipProtoField(payload.data(), payload.size(), pos, wt)) {
            break;
        }
    }

    bool succeeded = true;
    uint32_t replyShmSize = shmReqSize;
    std::string replyShmName = shmName.empty() ? "server_clipboard" : shmName;

    if (msgType == 3) { // RequestSharedMemory
        std::lock_guard lock(clipboardShmMutex_);
        succeeded = EnsureClipboardShmLocked(serverClipShm_, replyShmName, shmReqSize);
        if (succeeded) {
            replyShmSize = serverClipShm_.size;
            replyShmName = serverClipShm_.sectionName;
        }
        LogClientMessage(L"Clipboard[Android->Win]: RequestSharedMemory name=%hs req=%u alloc=%u ok=%d",
            replyShmName.c_str(), shmReqSize, replyShmSize, succeeded ? 1 : 0);
    } else if (msgType == 2) { // SetClientClipboardContent (Android -> Windows)
        std::wstring textToApply;
        {
            std::lock_guard lock(clipboardShmMutex_);
            if (serverClipShm_.view && serverClipShm_.size > 0) {
                const ClipItem* chosen = nullptr;
                for (const auto& ci : items) {
                    if (ci.type == 1 && ci.size > 0) { // ContentItemType::Text
                        chosen = &ci;
                        break;
                    }
                }
                if (!chosen) {
                    for (const auto& ci : items) {
                        if (ci.type == 2 && ci.size > 0) { // fallback Html
                            chosen = &ci;
                            break;
                        }
                    }
                }
                if (chosen && static_cast<uint64_t>(chosen->offset) + chosen->size <= serverClipShm_.size) {
                    const auto* raw = static_cast<const char*>(serverClipShm_.view) + chosen->offset;
                    size_t len = chosen->size;
                    while (len > 0 && raw[len - 1] == '\0') {
                        --len;
                    }
                    std::string utf8(raw, len);
                    lastClipTextFromGuest_ = utf8;
                    textToApply = Utf8ToWide(utf8);
                    LogClientMessage(L"Clipboard[Android->Win]: received %zu bytes (type=%u)",
                        utf8.size(), chosen->type);
                }
            }
        }
        if (!textToApply.empty() && display_) {
            display_->SetHostClipboardText(textToApply);
        }
    }

    std::vector<uint8_t> actId;
    AppendTagString(actId, 1, actIdStr);
    std::vector<uint8_t> res;
    AppendTagVarint(res, 1, succeeded ? 1u : 0u);

    std::vector<uint8_t> replyMsg;
    AppendTagVarint(replyMsg, 1, msgType);
    AppendTagBytes(replyMsg, 2, actId);
    AppendTagBytes(replyMsg, 3, res);
    if (msgType == 3 && succeeded) {
        std::vector<uint8_t> shmProto;
        AppendTagString(shmProto, 1, replyShmName);
        AppendTagVarint(shmProto, 2, replyShmSize);
        std::vector<uint8_t> reqShm;
        AppendTagBytes(reqShm, 1, shmProto);
        AppendTagBytes(replyMsg, 4, reqShm);
    }

    std::lock_guard sendLock(clipboardSendMutex_);
    SendFramed(ch, BuildApiReply(callId, 0, replyMsg));
}

void RcmServer::HandleTsfMessage(SOCKET ch, uint64_t callId, bool isReply, const std::vector<uint8_t>& payload) noexcept {
    if (isReply) {
        return;
    }

    auto parseTextRange = [](const uint8_t* d, size_t len, int32_t& outBegin, int32_t& outEnd) {
        size_t p = 0;
        bool hasEnd = false;
        while (p < len) {
            uint64_t tag = 0;
            if (!ParseVarint(d, len, p, tag)) break;
            const uint32_t fn = static_cast<uint32_t>(tag >> 3);
            const uint32_t wt = static_cast<uint32_t>(tag & 7u);
            uint64_t v = 0;
            if (wt == 0 && ParseVarint(d, len, p, v)) {
                const int32_t iv = static_cast<int32_t>(static_cast<uint32_t>(v));
                if (fn == 1) outBegin = iv;
                else if (fn == 2) { outEnd = iv; hasEnd = true; }
            } else if (!SkipProtoField(d, len, p, wt)) {
                break;
            }
        }
        if (!hasEnd) {
            outEnd = outBegin;
        }
    };

    auto parseClientTextReq = [&](const uint8_t* d, size_t len) {
        size_t p = 0;
        while (p < len) {
            uint64_t tag = 0;
            if (!ParseVarint(d, len, p, tag)) break;
            const uint32_t fn = static_cast<uint32_t>(tag >> 3);
            const uint32_t wt = static_cast<uint32_t>(tag & 7u);
            if (fn == 1 && wt == 0) {
                uint64_t v = 0;
                if (ParseVarint(d, len, p, v)) {
                    tsfControlId_.store(static_cast<uint32_t>(v), std::memory_order_release);
                }
            } else if (fn == 4 && wt == 2) { // selection_range
                uint64_t rl = 0;
                if (!ParseVarint(d, len, p, rl) || rl > len - p) break;
                int32_t sb = 0, se = 0;
                parseTextRange(d + p, static_cast<size_t>(rl), sb, se);
                tsfSelBegin_.store(sb, std::memory_order_release);
                tsfSelEnd_.store(se, std::memory_order_release);
                p += static_cast<size_t>(rl);
            } else if (!SkipProtoField(d, len, p, wt)) {
                break;
            }
        }
    };

    uint32_t msgType = 0;
    size_t pos = 0;
    while (pos < payload.size()) {
        uint64_t tag = 0;
        if (!ParseVarint(payload.data(), payload.size(), pos, tag)) break;
        const uint32_t fn = static_cast<uint32_t>(tag >> 3);
        const uint32_t wt = static_cast<uint32_t>(tag & 7u);
        if (fn == 1 && wt == 0) {
            uint64_t v = 0;
            if (ParseVarint(payload.data(), payload.size(), pos, v)) msgType = static_cast<uint32_t>(v);
        } else if (fn == 4 && wt == 2) { // SetClientSelectionRequest { 1: TextRange }
            uint64_t subLen = 0;
            if (!ParseVarint(payload.data(), payload.size(), pos, subLen) || subLen > payload.size() - pos) break;
            const uint8_t* sub = payload.data() + pos;
            size_t sp = 0;
            while (sp < subLen) {
                uint64_t stag = 0;
                if (!ParseVarint(sub, static_cast<size_t>(subLen), sp, stag)) break;
                if ((stag >> 3) == 1 && (stag & 7u) == 2) {
                    uint64_t rl = 0;
                    if (!ParseVarint(sub, static_cast<size_t>(subLen), sp, rl) || rl > subLen - sp) break;
                    int32_t sb = 0, se = 0;
                    parseTextRange(sub + sp, static_cast<size_t>(rl), sb, se);
                    tsfSelBegin_.store(sb, std::memory_order_release);
                    tsfSelEnd_.store(se, std::memory_order_release);
                    sp += static_cast<size_t>(rl);
                } else if (!SkipProtoField(sub, static_cast<size_t>(subLen), sp, static_cast<uint32_t>(stag & 7u))) {
                    break;
                }
            }
            pos += static_cast<size_t>(subLen);
        } else if (fn == 5 && wt == 2) { // SetClientFocusRequest { 3: set_client_text_request, 4: control_id }
            uint64_t subLen = 0;
            if (!ParseVarint(payload.data(), payload.size(), pos, subLen) || subLen > payload.size() - pos) break;
            const uint8_t* sub = payload.data() + pos;
            size_t sp = 0;
            uint32_t cid = 0;
            bool hasCid = false;
            while (sp < subLen) {
                uint64_t stag = 0;
                if (!ParseVarint(sub, static_cast<size_t>(subLen), sp, stag)) break;
                const uint32_t sfn = static_cast<uint32_t>(stag >> 3);
                const uint32_t swt = static_cast<uint32_t>(stag & 7u);
                if (sfn == 3 && swt == 2) {
                    uint64_t tl = 0;
                    if (!ParseVarint(sub, static_cast<size_t>(subLen), sp, tl) || tl > subLen - sp) break;
                    parseClientTextReq(sub + sp, static_cast<size_t>(tl));
                    sp += static_cast<size_t>(tl);
                } else if (sfn == 4 && swt == 0) {
                    uint64_t v = 0;
                    if (ParseVarint(sub, static_cast<size_t>(subLen), sp, v)) {
                        cid = static_cast<uint32_t>(v);
                        hasCid = true;
                    }
                } else if (!SkipProtoField(sub, static_cast<size_t>(subLen), sp, swt)) {
                    break;
                }
            }
            if (hasCid) {
                tsfControlId_.store(cid, std::memory_order_release);
            }
            const uint32_t effCid = tsfControlId_.load(std::memory_order_acquire);
            tsfFocused_.store(effCid != 0, std::memory_order_release);
            LogClientMessage(L"TSF: SetClientFocus control_id=%u sel=[%d,%d]",
                effCid,
                tsfSelBegin_.load(std::memory_order_acquire),
                tsfSelEnd_.load(std::memory_order_acquire));
            pos += static_cast<size_t>(subLen);
        } else if (fn == 7 && wt == 2) { // SetClientTextRequest
            uint64_t subLen = 0;
            if (!ParseVarint(payload.data(), payload.size(), pos, subLen) || subLen > payload.size() - pos) break;
            parseClientTextReq(payload.data() + pos, static_cast<size_t>(subLen));
            pos += static_cast<size_t>(subLen);
        } else if (fn == 9 && wt == 2) { // SetClientCursorLocationRequest { 1: float x, 2: float y, 3: uint64 wsaDisplayId }
            uint64_t subLen = 0;
            if (!ParseVarint(payload.data(), payload.size(), pos, subLen) || subLen > payload.size() - pos) break;
            const uint8_t* sub = payload.data() + pos;
            size_t sp = 0;
            float cx = 0.0f, cy = 0.0f;
            uint64_t wsaDispId = 0;
            while (sp < subLen) {
                uint64_t stag = 0;
                if (!ParseVarint(sub, static_cast<size_t>(subLen), sp, stag)) break;
                const uint32_t sfn = static_cast<uint32_t>(stag >> 3);
                const uint32_t swt = static_cast<uint32_t>(stag & 7u);
                if (swt == 5 && sp + 4 <= subLen) {
                    float fv = 0.0f;
                    std::memcpy(&fv, sub + sp, sizeof(fv));
                    sp += 4;
                    if (sfn == 1) cx = fv;
                    else if (sfn == 2) cy = fv;
                } else if (sfn == 3 && swt == 0) {
                    uint64_t dv = 0;
                    if (ParseVarint(sub, static_cast<size_t>(subLen), sp, dv)) {
                        wsaDispId = dv;
                    }
                } else if (!SkipProtoField(sub, static_cast<size_t>(subLen), sp, swt)) {
                    break;
                }
            }
            if (display_) {
                display_->UpdateImeCursorLocation(wsaDispId, cx, cy);
            }
            static std::atomic<uint32_t> sCursorLogSeq{0};
            const uint32_t seq = sCursorLogSeq.fetch_add(1, std::memory_order_relaxed);
            if (seq < 20u || (seq % 20u) == 0u) {
                LogClientMessage(L"TSF: SetClientCursorLocation # %u disp=%llu -> (%.1f, %.1f)",
                    seq + 1u, static_cast<unsigned long long>(wsaDispId), cx, cy);
            }
            pos += static_cast<size_t>(subLen);
        } else if (!SkipProtoField(payload.data(), payload.size(), pos, wt)) {
            break;
        }
    }

    std::vector<uint8_t> replyMsg;
    AppendTagVarint(replyMsg, 1, msgType);
    std::lock_guard sendLock(tsfSendMutex_);
    SendFramed(ch, BuildApiReply(callId, 0, replyMsg));
}

bool RcmServer::SendTsfCommitText(const std::wstring& text) noexcept {
    if (stop_.load(std::memory_order_acquire) || text.empty()) {
        return false;
    }
    SOCKET s = INVALID_SOCKET;
    {
        std::lock_guard lock(channelMutex_);
        s = tsfSock_;
    }
    if (s == INVALID_SOCKET) {
        return false;
    }

    const std::string utf8 = WideToUtf8(text);
    if (utf8.empty()) {
        return false;
    }

    const uint32_t controlId = tsfControlId_.load(std::memory_order_acquire);
    const int32_t selBegin = (std::max)(0, tsfSelBegin_.load(std::memory_order_acquire));
    const int32_t selEnd = (std::max)(selBegin, tsfSelEnd_.load(std::memory_order_acquire));
    const int32_t newCaret = selBegin + static_cast<int32_t>(text.size());

    // TextRange { 1: int32 text_begin, 2: int32 text_end }
    std::vector<uint8_t> repRange;
    AppendTagVarint(repRange, 1, static_cast<uint64_t>(static_cast<uint32_t>(selBegin)));
    AppendTagVarint(repRange, 2, static_cast<uint64_t>(static_cast<uint32_t>(selEnd)));

    std::vector<uint8_t> newSel;
    AppendTagVarint(newSel, 1, static_cast<uint64_t>(static_cast<uint32_t>(newCaret)));
    AppendTagVarint(newSel, 2, static_cast<uint64_t>(static_cast<uint32_t>(newCaret)));

    // SetRemoteTextRequest { 1: control_id, 2: replacement_range, 3: text, 4: selection_range }
    std::vector<uint8_t> req;
    AppendTagVarint(req, 1, controlId);
    AppendTagBytes(req, 2, repRange);
    AppendTagString(req, 3, utf8);
    AppendTagBytes(req, 4, newSel);

    // TSFMessage { 1: SetRemoteTextRequest(4), 6: set_remote_text_request }
    std::vector<uint8_t> msg;
    AppendTagVarint(msg, 1, 4);
    AppendTagBytes(msg, 6, req);

    const uint64_t cid = nextCallId_.fetch_add(1, std::memory_order_relaxed);
    bool ok = false;
    {
        std::lock_guard sendLock(tsfSendMutex_);
        ok = SendFramed(s, BuildApiCall(cid, msg));
    }
    if (ok) {
        tsfSelBegin_.store(newCaret, std::memory_order_release);
        tsfSelEnd_.store(newCaret, std::memory_order_release);
    }
    LogClientMessage(L"TSF[Win->Android]: committed %zu chars (ctrl=%u sel=[%d,%d]->%d) ok=%d",
        text.size(), controlId, selBegin, selEnd, newCaret, ok ? 1 : 0);
    return ok;
}

bool RcmServer::SendTsfComposingText(const std::wstring& text, int32_t cursorPos) noexcept {
    if (stop_.load(std::memory_order_acquire)) {
        return false;
    }
    SOCKET s = INVALID_SOCKET;
    {
        std::lock_guard lock(channelMutex_);
        s = tsfSock_;
    }
    if (s == INVALID_SOCKET) {
        return false;
    }

    const std::string utf8 = text.empty() ? std::string() : WideToUtf8(text);
    // SetRemoteComposingRequest { 1: string text, 2: int32 cursor_pos }
    std::vector<uint8_t> req;
    if (!utf8.empty()) {
        AppendTagString(req, 1, utf8);
    }
    AppendTagVarint(req, 2, static_cast<uint64_t>(static_cast<uint32_t>((std::max)(0, cursorPos))));

    // TSFMessage { 1: SetRemoteComposingRequest(8), 10: set_remote_composing_request }
    std::vector<uint8_t> msg;
    AppendTagVarint(msg, 1, 8);
    AppendTagBytes(msg, 10, req);

    const uint64_t cid = nextCallId_.fetch_add(1, std::memory_order_relaxed);
    std::lock_guard sendLock(tsfSendMutex_);
    return SendFramed(s, BuildApiCall(cid, msg));
}

bool RcmServer::SendTsfCompositionState(bool composing) noexcept {
    if (stop_.load(std::memory_order_acquire)) {
        return false;
    }
    SOCKET s = INVALID_SOCKET;
    {
        std::lock_guard lock(channelMutex_);
        s = tsfSock_;
    }
    if (s == INVALID_SOCKET) {
        return false;
    }

    const uint32_t controlId = tsfControlId_.load(std::memory_order_acquire);
    // SetRemoteCompositionStateRequest { 1: control_id, 2: composition_state (1=composing, 0=idle) }
    std::vector<uint8_t> req;
    AppendTagVarint(req, 1, controlId);
    AppendTagVarint(req, 2, composing ? 1u : 0u);

    // TSFMessage { 1: SetRemoteCompositionStateRequest(3), 8: set_remote_composition_state_request }
    std::vector<uint8_t> msg;
    AppendTagVarint(msg, 1, 3);
    AppendTagBytes(msg, 8, req);

    const uint64_t cid = nextCallId_.fetch_add(1, std::memory_order_relaxed);
    std::lock_guard sendLock(tsfSendMutex_);
    return SendFramed(s, BuildApiCall(cid, msg));
}

void RcmServer::HandleAudioInRequest(SOCKET ch, const std::vector<uint8_t>& inBuf) noexcept {
    // Matches WsaClient.exe!0x140102fa0:
    //   Request  [16 bytes]: uint32 msgType(1), uint32 kind(1), uint32 reqBytes, uint32 cookie
    //   Response [16 + reqBytes]: uint32 msgType(1), uint32 kind(2), uint32 pcmBytes, uint32 cookie, uint8 pcm[pcmBytes]
    if (inBuf.size() < 16) {
        return;
    }
    uint32_t msgType = 0;
    uint32_t kind = 0;
    uint32_t reqBytes = 0;
    uint32_t cookie = 0;
    std::memcpy(&msgType, inBuf.data() + 0, sizeof(msgType));
    std::memcpy(&kind, inBuf.data() + 4, sizeof(kind));
    std::memcpy(&reqBytes, inBuf.data() + 8, sizeof(reqBytes));
    std::memcpy(&cookie, inBuf.data() + 12, sizeof(cookie));

    if (msgType != 1 || kind != 1 || reqBytes == 0 || reqBytes > 262144) {
        return;
    }

    std::vector<uint8_t> resp(16 + static_cast<size_t>(reqBytes), 0);
    const uint32_t respType = 1;
    const uint32_t respKind = 2;
    std::memcpy(resp.data() + 0, &respType, sizeof(respType));
    std::memcpy(resp.data() + 4, &respKind, sizeof(respKind));
    std::memcpy(resp.data() + 8, &reqBytes, sizeof(reqBytes));
    std::memcpy(resp.data() + 12, &cookie, sizeof(cookie));

    audioIn_.ReadPcm(resp.data() + 16, reqBytes, 100);
    SendFramed(ch, resp);
}

void RcmServer::HandleFileSystemMessage(SOCKET ch, uint64_t callId, bool isReply, const std::vector<uint8_t>& payload) noexcept {
    if (isReply) {
        return;
    }

    auto resolveSafeSubpath = [](const std::wstring& rootDir, const std::string& relUtf8, std::filesystem::path& outFull) -> bool {
        if (rootDir.empty()) {
            return false;
        }
        std::wstring rel = Utf8ToWide(relUtf8);
        for (wchar_t& c : rel) {
            if (c == L'/') c = L'\\';
        }
        while (!rel.empty() && rel.front() == L'\\') {
            rel.erase(rel.begin());
        }
        std::error_code ec;
        const std::filesystem::path normRoot = std::filesystem::weakly_canonical(std::filesystem::path(rootDir), ec);
        if (ec || normRoot.empty()) {
            return false;
        }
        const std::filesystem::path candidate = std::filesystem::weakly_canonical(normRoot / rel, ec);
        if (ec || candidate.empty()) {
            return false;
        }
        const std::wstring rootStr = normRoot.wstring();
        const std::wstring candStr = candidate.wstring();
        if (candStr.size() < rootStr.size() ||
            _wcsnicmp(candStr.c_str(), rootStr.c_str(), rootStr.size()) != 0) {
            return false;
        }
        if (candStr.size() > rootStr.size() && candStr[rootStr.size()] != L'\\' && rootStr.back() != L'\\') {
            return false;
        }
        outFull = candidate;
        return true;
    };

    auto parseSharedFilePath = [](const uint8_t* d, size_t len, uint32_t& outFolder, std::string& outRel) {
        size_t p = 0;
        while (p < len) {
            uint64_t tag = 0;
            if (!ParseVarint(d, len, p, tag)) break;
            const uint32_t fn = static_cast<uint32_t>(tag >> 3);
            const uint32_t wt = static_cast<uint32_t>(tag & 7u);
            if (fn == 1 && wt == 0) {
                uint64_t v = 0;
                if (ParseVarint(d, len, p, v)) outFolder = static_cast<uint32_t>(v);
            } else if (fn == 2 && wt == 2) {
                uint64_t sl = 0;
                if (!ParseVarint(d, len, p, sl) || sl > len - p) break;
                outRel.assign(reinterpret_cast<const char*>(d + p), static_cast<size_t>(sl));
                p += static_cast<size_t>(sl);
            } else if (!SkipProtoField(d, len, p, wt)) {
                break;
            }
        }
    };

    std::wstring userRoot;
    std::wstring tempRoot;
    {
        std::lock_guard lock(clipboardShmMutex_);
        userRoot = windowsUserPath_;
        tempRoot = sharedTempPath_;
    }

    uint32_t msgType = 0;
    std::string actIdStr = "00000000-0000-0000-0000-000000000000";

    // Parsed request fields
    int64_t xferCookie = 0;
    std::string xferName;
    std::vector<uint8_t> xferData;
    int64_t xferOffset = 0;
    bool xferComplete = false;
    bool xferError = false;
    bool xferLaunch = false;

    uint32_t sharedFolder = 0;
    std::string sharedRelPath;
    bool openLaunch = false;
    std::string tempSubfolder;
    std::string tempFileName;
    int32_t verifyId = 0;
    std::string verifyPkg;

    size_t pos = 0;
    while (pos < payload.size()) {
        uint64_t tag = 0;
        if (!ParseVarint(payload.data(), payload.size(), pos, tag)) break;
        const uint32_t fn = static_cast<uint32_t>(tag >> 3);
        const uint32_t wt = static_cast<uint32_t>(tag & 7u);
        if (fn == 1 && wt == 0) {
            uint64_t v = 0;
            if (ParseVarint(payload.data(), payload.size(), pos, v)) msgType = static_cast<uint32_t>(v);
        } else if (fn == 2 && wt == 2) { // ActivityId
            uint64_t sl = 0;
            if (!ParseVarint(payload.data(), payload.size(), pos, sl) || sl > payload.size() - pos) break;
            const uint8_t* sub = payload.data() + pos;
            size_t sp = 0;
            while (sp < sl) {
                uint64_t stag = 0;
                if (!ParseVarint(sub, static_cast<size_t>(sl), sp, stag)) break;
                if ((stag >> 3) == 1 && (stag & 7u) == 2) {
                    uint64_t n = 0;
                    if (!ParseVarint(sub, static_cast<size_t>(sl), sp, n) || n > sl - sp) break;
                    actIdStr.assign(reinterpret_cast<const char*>(sub + sp), static_cast<size_t>(n));
                    sp += static_cast<size_t>(n);
                } else if (!SkipProtoField(sub, static_cast<size_t>(sl), sp, static_cast<uint32_t>(stag & 7u))) {
                    break;
                }
            }
            pos += static_cast<size_t>(sl);
        } else if (fn == 3 && wt == 2) { // FileTransferRequest
            uint64_t sl = 0;
            if (!ParseVarint(payload.data(), payload.size(), pos, sl) || sl > payload.size() - pos) break;
            const uint8_t* sub = payload.data() + pos;
            size_t sp = 0;
            while (sp < sl) {
                uint64_t stag = 0;
                if (!ParseVarint(sub, static_cast<size_t>(sl), sp, stag)) break;
                const uint32_t sfn = static_cast<uint32_t>(stag >> 3);
                const uint32_t swt = static_cast<uint32_t>(stag & 7u);
                if (swt == 0) {
                    uint64_t v = 0;
                    if (!ParseVarint(sub, static_cast<size_t>(sl), sp, v)) break;
                    if (sfn == 1) xferCookie = static_cast<int64_t>(v);
                    else if (sfn == 4) xferOffset = static_cast<int64_t>(v);
                    else if (sfn == 6) xferComplete = (v != 0);
                    else if (sfn == 7) xferError = (v != 0);
                    else if (sfn == 8) xferLaunch = (v != 0);
                } else if (swt == 2) {
                    uint64_t n = 0;
                    if (!ParseVarint(sub, static_cast<size_t>(sl), sp, n) || n > sl - sp) break;
                    if (sfn == 2) xferName.assign(reinterpret_cast<const char*>(sub + sp), static_cast<size_t>(n));
                    else if (sfn == 3) xferData.assign(sub + sp, sub + sp + static_cast<size_t>(n));
                    sp += static_cast<size_t>(n);
                } else if (!SkipProtoField(sub, static_cast<size_t>(sl), sp, swt)) {
                    break;
                }
            }
            pos += static_cast<size_t>(sl);
        } else if (fn == 5 && wt == 2) { // FolderSharingTestRequest { 1: SharedFilePath }
            uint64_t sl = 0;
            if (!ParseVarint(payload.data(), payload.size(), pos, sl) || sl > payload.size() - pos) break;
            const uint8_t* sub = payload.data() + pos;
            size_t sp = 0;
            while (sp < sl) {
                uint64_t stag = 0;
                if (!ParseVarint(sub, static_cast<size_t>(sl), sp, stag)) break;
                if ((stag >> 3) == 1 && (stag & 7u) == 2) {
                    uint64_t n = 0;
                    if (!ParseVarint(sub, static_cast<size_t>(sl), sp, n) || n > sl - sp) break;
                    parseSharedFilePath(sub + sp, static_cast<size_t>(n), sharedFolder, sharedRelPath);
                    sp += static_cast<size_t>(n);
                } else if (!SkipProtoField(sub, static_cast<size_t>(sl), sp, static_cast<uint32_t>(stag & 7u))) {
                    break;
                }
            }
            pos += static_cast<size_t>(sl);
        } else if (fn == 8 && wt == 2) { // OpenSharedFile { 1: file_path, 2: launch }
            uint64_t sl = 0;
            if (!ParseVarint(payload.data(), payload.size(), pos, sl) || sl > payload.size() - pos) break;
            const uint8_t* sub = payload.data() + pos;
            size_t sp = 0;
            while (sp < sl) {
                uint64_t stag = 0;
                if (!ParseVarint(sub, static_cast<size_t>(sl), sp, stag)) break;
                const uint32_t sfn = static_cast<uint32_t>(stag >> 3);
                const uint32_t swt = static_cast<uint32_t>(stag & 7u);
                if (sfn == 1 && swt == 2) {
                    uint64_t n = 0;
                    if (!ParseVarint(sub, static_cast<size_t>(sl), sp, n) || n > sl - sp) break;
                    parseSharedFilePath(sub + sp, static_cast<size_t>(n), sharedFolder, sharedRelPath);
                    sp += static_cast<size_t>(n);
                } else if (sfn == 2 && swt == 0) {
                    uint64_t v = 0;
                    if (ParseVarint(sub, static_cast<size_t>(sl), sp, v)) openLaunch = (v != 0);
                } else if (!SkipProtoField(sub, static_cast<size_t>(sl), sp, swt)) {
                    break;
                }
            }
            pos += static_cast<size_t>(sl);
        } else if (fn == 9 && wt == 2) { // CreateSharedTempFile { 1: subfolder_path, 2: temp_file_name }
            uint64_t sl = 0;
            if (!ParseVarint(payload.data(), payload.size(), pos, sl) || sl > payload.size() - pos) break;
            const uint8_t* sub = payload.data() + pos;
            size_t sp = 0;
            while (sp < sl) {
                uint64_t stag = 0;
                if (!ParseVarint(sub, static_cast<size_t>(sl), sp, stag)) break;
                const uint32_t sfn = static_cast<uint32_t>(stag >> 3);
                const uint32_t swt = static_cast<uint32_t>(stag & 7u);
                if (swt == 2) {
                    uint64_t n = 0;
                    if (!ParseVarint(sub, static_cast<size_t>(sl), sp, n) || n > sl - sp) break;
                    if (sfn == 1) tempSubfolder.assign(reinterpret_cast<const char*>(sub + sp), static_cast<size_t>(n));
                    else if (sfn == 2) tempFileName.assign(reinterpret_cast<const char*>(sub + sp), static_cast<size_t>(n));
                    sp += static_cast<size_t>(n);
                } else if (!SkipProtoField(sub, static_cast<size_t>(sl), sp, swt)) {
                    break;
                }
            }
            pos += static_cast<size_t>(sl);
        } else if (fn == 10 && wt == 2) { // PackageVerificationRequest
            uint64_t sl = 0;
            if (!ParseVarint(payload.data(), payload.size(), pos, sl) || sl > payload.size() - pos) break;
            const uint8_t* sub = payload.data() + pos;
            size_t sp = 0;
            while (sp < sl) {
                uint64_t stag = 0;
                if (!ParseVarint(sub, static_cast<size_t>(sl), sp, stag)) break;
                const uint32_t sfn = static_cast<uint32_t>(stag >> 3);
                const uint32_t swt = static_cast<uint32_t>(stag & 7u);
                if (sfn == 1 && swt == 0) {
                    uint64_t v = 0;
                    if (ParseVarint(sub, static_cast<size_t>(sl), sp, v)) verifyId = static_cast<int32_t>(v);
                } else if (sfn == 3 && swt == 2) {
                    uint64_t n = 0;
                    if (!ParseVarint(sub, static_cast<size_t>(sl), sp, n) || n > sl - sp) break;
                    verifyPkg.assign(reinterpret_cast<const char*>(sub + sp), static_cast<size_t>(n));
                    sp += static_cast<size_t>(n);
                } else if (!SkipProtoField(sub, static_cast<size_t>(sl), sp, swt)) {
                    break;
                }
            }
            pos += static_cast<size_t>(sl);
        } else if (!SkipProtoField(payload.data(), payload.size(), pos, wt)) {
            break;
        }
    }

    std::vector<uint8_t> actId;
    AppendTagString(actId, 1, actIdStr);
    std::vector<uint8_t> replyMsg;

    if (msgType == 1) { // FileTransferRequest -> FileTransferResult(2)
        bool ok = false;
        std::wstring dstPath;
        if (!xferError && !xferName.empty()) {
            const std::filesystem::path baseName = std::filesystem::path(Utf8ToWide(xferName)).filename();
            const std::filesystem::path baseDir = !userRoot.empty()
                ? (std::filesystem::path(userRoot) / L"Downloads")
                : (std::filesystem::path(tempRoot) / L"Transfers");
            std::error_code ec;
            std::filesystem::create_directories(baseDir, ec);
            if (!baseName.empty()) {
                dstPath = (baseDir / baseName).wstring();
                {
                    std::lock_guard lock(fileTransferMutex_);
                    auto it = activeFileTransfers_.find(xferCookie);
                    if (it != activeFileTransfers_.end()) {
                        dstPath = it->second;
                    } else {
                        activeFileTransfers_[xferCookie] = dstPath;
                    }
                }
                std::ios::openmode mode = std::ios::binary | std::ios::out;
                if (xferOffset > 0 && std::filesystem::exists(dstPath, ec)) {
                    mode |= std::ios::in;
                } else {
                    mode |= std::ios::trunc;
                }
                std::ofstream ofs(dstPath, mode);
                if (ofs.is_open()) {
                    if (xferOffset > 0) {
                        ofs.seekp(xferOffset);
                    }
                    if (!xferData.empty()) {
                        ofs.write(reinterpret_cast<const char*>(xferData.data()), static_cast<std::streamsize>(xferData.size()));
                    }
                    ok = ofs.good();
                    ofs.close();
                }
            }
        }
        if (xferComplete || xferError) {
            std::lock_guard lock(fileTransferMutex_);
            activeFileTransfers_.erase(xferCookie);
            if (ok && xferComplete && xferLaunch && !dstPath.empty()) {
                ShellExecuteW(nullptr, L"open", dstPath.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            }
        }
        std::vector<uint8_t> res;
        AppendTagVarint(res, 1, static_cast<uint64_t>(xferCookie));
        AppendTagVarint(res, 2, ok ? 1u : 0u);
        std::vector<uint8_t> asyncResult;
        AppendTagVarint(asyncResult, 1, 2); // FileTransferResult
        AppendTagBytes(asyncResult, 2, actId);
        AppendTagBytes(asyncResult, 4, res);
        LogClientMessage(L"FileSystem: FileTransfer cookie=%lld name='%hs' off=%lld bytes=%zu complete=%d ok=%d",
            static_cast<long long>(xferCookie), xferName.c_str(), static_cast<long long>(xferOffset),
            xferData.size(), xferComplete ? 1 : 0, ok ? 1 : 0);
        // Guest sendFile() sends FileTransferRequest via sendAsync and expects FileTransferResult
        // as an inbound Host->Guest API call into FileSystemRedirectionHandler.receive().
        std::lock_guard sendLock(fileSystemSendMutex_);
        SendFramed(ch, BuildApiReply(callId, 0, {}));
        const uint64_t resCallId = nextCallId_.fetch_add(1, std::memory_order_relaxed);
        SendFramed(ch, BuildApiCall(resCallId, asyncResult));
        return;
    } else if (msgType == 3) { // FolderSharingTestRequest -> FolderSharingTestResult(4)
        std::filesystem::path fullPath;
        bool exists = false;
        if (resolveSafeSubpath(userRoot, sharedRelPath, fullPath)) {
            std::error_code ec;
            exists = std::filesystem::exists(fullPath, ec);
        }
        std::vector<uint8_t> spProto;
        AppendTagVarint(spProto, 1, sharedFolder);
        AppendTagString(spProto, 2, sharedRelPath);
        std::vector<uint8_t> res;
        AppendTagBytes(res, 1, spProto);
        AppendTagVarint(res, 2, exists ? 1u : 0u);
        AppendTagVarint(replyMsg, 1, 4); // FolderSharingTestResult
        AppendTagBytes(replyMsg, 2, actId);
        AppendTagBytes(replyMsg, 6, res);
        LogClientMessage(L"FileSystem: FolderSharingTest rel='%hs' exists=%d", sharedRelPath.c_str(), exists ? 1 : 0);
    } else if (msgType == 7) { // OpenSharedFile
        std::filesystem::path fullPath;
        if (resolveSafeSubpath(userRoot, sharedRelPath, fullPath)) {
            std::error_code ec;
            if (std::filesystem::exists(fullPath, ec)) {
                if (openLaunch) {
                    ShellExecuteW(nullptr, L"open", fullPath.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                } else {
                    const std::wstring arg = L"/select,\"" + fullPath.wstring() + L"\"";
                    ShellExecuteW(nullptr, L"open", L"explorer.exe", arg.c_str(), nullptr, SW_SHOWNORMAL);
                }
            }
            LogClientMessage(L"FileSystem: OpenSharedFile path='%ls' launch=%d", fullPath.c_str(), openLaunch ? 1 : 0);
        }
        AppendTagVarint(replyMsg, 1, msgType);
        AppendTagBytes(replyMsg, 2, actId);
    } else if (msgType == 8) { // CreateSharedTempFile
        std::string createdName = tempFileName;
        if (createdName.empty()) {
            createdName = "openwsa-tmp-" + std::to_string(nextCallId_.fetch_add(1, std::memory_order_relaxed)) + ".tmp";
        }
        std::filesystem::path subDir;
        if (resolveSafeSubpath(tempRoot, tempSubfolder, subDir)) {
            std::error_code ec;
            std::filesystem::create_directories(subDir, ec);
            const std::filesystem::path safeFile = subDir / std::filesystem::path(Utf8ToWide(createdName)).filename();
            std::ofstream ofs(safeFile, std::ios::binary | std::ios::trunc);
            ofs.close();
            createdName = WideToUtf8(safeFile.filename().wstring());
            LogClientMessage(L"FileSystem: CreateSharedTempFile path='%ls'", safeFile.c_str());
        }
        std::vector<uint8_t> resp;
        AppendTagString(resp, 1, tempSubfolder);
        AppendTagString(resp, 2, createdName);
        AppendTagVarint(replyMsg, 1, 8);
        AppendTagBytes(replyMsg, 2, actId);
        AppendTagBytes(replyMsg, 9, resp);
    } else if (msgType == 9) { // PackageVerificationRequest -> PackageVerificationResult(10)
        std::vector<uint8_t> res;
        AppendTagVarint(res, 1, static_cast<uint64_t>(static_cast<uint32_t>(verifyId)));
        AppendTagVarint(res, 2, 1); // allow_install = true -> PackageManager.VERIFICATION_ALLOW (1)
        std::vector<uint8_t> asyncResult;
        AppendTagVarint(asyncResult, 1, 10); // PackageVerificationResult
        AppendTagBytes(asyncResult, 2, actId);
        AppendTagBytes(asyncResult, 11, res);
        LogClientMessage(L"FileSystem: PackageVerification id=%d pkg='%hs' -> allow (host call)", verifyId, verifyPkg.c_str());
        // Guest FileSystemRedirectionHandler.verifyPackage() sends PackageVerificationRequest via sync send()
        // (waiting for an Ok ApiReply) and then awaits PackageVerificationResult as a separate Host->Guest
        // ApiCall dispatched into FileSystemRedirectionHandler.receive() -> handlePackageVerificationResult().
        std::lock_guard sendLock(fileSystemSendMutex_);
        SendFramed(ch, BuildApiReply(callId, 0, {}));
        const uint64_t resCallId = nextCallId_.fetch_add(1, std::memory_order_relaxed);
        SendFramed(ch, BuildApiCall(resCallId, asyncResult));
        return;
    } else {
        AppendTagVarint(replyMsg, 1, msgType);
        AppendTagBytes(replyMsg, 2, actId);
    }

    std::lock_guard sendLock(fileSystemSendMutex_);
    SendFramed(ch, BuildApiReply(callId, 0, replyMsg));
}

void RcmServer::HandleCameraMessage(SOCKET ch, uint64_t callId, bool isReply, const std::vector<uint8_t>& payload) noexcept {
    if (isReply) {
        return;
    }

    auto appendMediaType = [](std::vector<uint8_t>& dst, const HostCameraMediaType& mt) {
        // MediaType { 1: height, 2: width, 3: subtype, 4: frame_rate, 5: min_frame_rate, 6: max_frame_rate }
        AppendTagVarint(dst, 1, static_cast<uint64_t>(static_cast<uint32_t>(mt.height)));
        AppendTagVarint(dst, 2, static_cast<uint64_t>(static_cast<uint32_t>(mt.width)));
        AppendTagVarint(dst, 3, mt.subtype);
        AppendTagVarint(dst, 4, static_cast<uint64_t>(static_cast<uint32_t>(mt.frameRate)));
        AppendTagVarint(dst, 5, static_cast<uint64_t>(static_cast<uint32_t>(mt.minFrameRate)));
        AppendTagVarint(dst, 6, static_cast<uint64_t>(static_cast<uint32_t>(mt.maxFrameRate)));
    };

    uint32_t msgType = 0;
    std::string reqSymlink;
    int32_t reqCamId = 0;
    uint32_t reqCategory = 0;
    int32_t reqWidth = 640;
    int32_t reqHeight = 480;
    uint32_t reqSubtype = 3;
    int32_t reqStreamMask = 0;
    std::string reqSection;
    uint32_t reqAndroidState = 0;

    size_t pos = 0;
    while (pos < payload.size()) {
        uint64_t tag = 0;
        if (!ParseVarint(payload.data(), payload.size(), pos, tag)) break;
        const uint32_t fn = static_cast<uint32_t>(tag >> 3);
        const uint32_t wt = static_cast<uint32_t>(tag & 7u);
        if (fn == 1 && wt == 0) {
            uint64_t v = 0;
            if (ParseVarint(payload.data(), payload.size(), pos, v)) msgType = static_cast<uint32_t>(v);
        } else if (fn == 3 && wt == 2) { // CreateHostCamera { 1: symlink, 2: camera_id }
            uint64_t sl = 0;
            if (!ParseVarint(payload.data(), payload.size(), pos, sl) || sl > payload.size() - pos) break;
            const uint8_t* sub = payload.data() + pos;
            size_t sp = 0;
            while (sp < sl) {
                uint64_t stag = 0;
                if (!ParseVarint(sub, static_cast<size_t>(sl), sp, stag)) break;
                const uint32_t sfn = static_cast<uint32_t>(stag >> 3);
                const uint32_t swt = static_cast<uint32_t>(stag & 7u);
                if (sfn == 1 && swt == 2) {
                    uint64_t n = 0;
                    if (!ParseVarint(sub, static_cast<size_t>(sl), sp, n) || n > sl - sp) break;
                    reqSymlink.assign(reinterpret_cast<const char*>(sub + sp), static_cast<size_t>(n));
                    sp += static_cast<size_t>(n);
                } else if (sfn == 2 && swt == 0) {
                    uint64_t v = 0;
                    if (ParseVarint(sub, static_cast<size_t>(sl), sp, v)) reqCamId = static_cast<int32_t>(v);
                } else if (!SkipProtoField(sub, static_cast<size_t>(sl), sp, swt)) {
                    break;
                }
            }
            pos += static_cast<size_t>(sl);
        } else if (fn == 5 && wt == 2) { // SetMediaType { 1: camera_id, 2: stream_category, 3: media_type }
            uint64_t sl = 0;
            if (!ParseVarint(payload.data(), payload.size(), pos, sl) || sl > payload.size() - pos) break;
            const uint8_t* sub = payload.data() + pos;
            size_t sp = 0;
            while (sp < sl) {
                uint64_t stag = 0;
                if (!ParseVarint(sub, static_cast<size_t>(sl), sp, stag)) break;
                const uint32_t sfn = static_cast<uint32_t>(stag >> 3);
                const uint32_t swt = static_cast<uint32_t>(stag & 7u);
                if (swt == 0) {
                    uint64_t v = 0;
                    if (!ParseVarint(sub, static_cast<size_t>(sl), sp, v)) break;
                    if (sfn == 1) reqCamId = static_cast<int32_t>(v);
                    else if (sfn == 2) reqCategory = static_cast<uint32_t>(v);
                } else if (sfn == 3 && swt == 2) {
                    uint64_t ml = 0;
                    if (!ParseVarint(sub, static_cast<size_t>(sl), sp, ml) || ml > sl - sp) break;
                    const uint8_t* mt = sub + sp;
                    size_t mp = 0;
                    while (mp < ml) {
                        uint64_t mtag = 0;
                        if (!ParseVarint(mt, static_cast<size_t>(ml), mp, mtag)) break;
                        const uint32_t mfn = static_cast<uint32_t>(mtag >> 3);
                        const uint32_t mwt = static_cast<uint32_t>(mtag & 7u);
                        uint64_t mv = 0;
                        if (mwt == 0 && ParseVarint(mt, static_cast<size_t>(ml), mp, mv)) {
                            if (mfn == 1) reqHeight = static_cast<int32_t>(mv);
                            else if (mfn == 2) reqWidth = static_cast<int32_t>(mv);
                            else if (mfn == 3) reqSubtype = static_cast<uint32_t>(mv);
                        } else if (!SkipProtoField(mt, static_cast<size_t>(ml), mp, mwt)) {
                            break;
                        }
                    }
                    sp += static_cast<size_t>(ml);
                } else if (!SkipProtoField(sub, static_cast<size_t>(sl), sp, swt)) {
                    break;
                }
            }
            pos += static_cast<size_t>(sl);
        } else if ((fn == 7 || fn == 8 || fn == 9 || fn == 11) && wt == 2) {
            uint64_t sl = 0;
            if (!ParseVarint(payload.data(), payload.size(), pos, sl) || sl > payload.size() - pos) break;
            const uint8_t* sub = payload.data() + pos;
            size_t sp = 0;
            while (sp < sl) {
                uint64_t stag = 0;
                if (!ParseVarint(sub, static_cast<size_t>(sl), sp, stag)) break;
                const uint32_t sfn = static_cast<uint32_t>(stag >> 3);
                const uint32_t swt = static_cast<uint32_t>(stag & 7u);
                if (swt == 0) {
                    uint64_t v = 0;
                    if (!ParseVarint(sub, static_cast<size_t>(sl), sp, v)) break;
                    if (sfn == 1) reqCamId = static_cast<int32_t>(v);
                    else if (sfn == 2) {
                        if (fn == 11) reqAndroidState = static_cast<uint32_t>(v);
                        else reqStreamMask = static_cast<int32_t>(v);
                    }
                } else if (fn == 8 && sfn == 3 && swt == 2) { // StartHostCameraStreaming.section
                    uint64_t n = 0;
                    if (!ParseVarint(sub, static_cast<size_t>(sl), sp, n) || n > sl - sp) break;
                    reqSection.assign(reinterpret_cast<const char*>(sub + sp), static_cast<size_t>(n));
                    sp += static_cast<size_t>(n);
                } else if (!SkipProtoField(sub, static_cast<size_t>(sl), sp, swt)) {
                    break;
                }
            }
            pos += static_cast<size_t>(sl);
        } else if (!SkipProtoField(payload.data(), payload.size(), pos, wt)) {
            break;
        }
    }

    std::vector<uint8_t> replyMsg;
    AppendTagVarint(replyMsg, 1, msgType);
    int32_t retCode = 0;

    if (msgType == 1) { // EnumerateDevices
        const auto devices = cameraHost_.EnumerateDevices();
        std::vector<uint8_t> enumBody;
        for (const auto& d : devices) {
            std::vector<uint8_t> ci;
            AppendTagVarint(ci, 1, static_cast<uint64_t>(d.cameraId));
            AppendTagString(ci, 2, d.symlink);
            AppendTagVarint(ci, 3, d.location);
            AppendTagString(ci, 4, d.friendlyName);
            AppendTagVarint(ci, 5, d.state);
            AppendTagBytes(enumBody, 1, ci);
        }
        AppendTagBytes(replyMsg, 2, enumBody);
        LogClientMessage(L"Camera: EnumerateDevices replied count=%zu", devices.size());
    } else if (msgType == 2) { // CreateHostCamera
        int32_t createdId = 0;
        std::vector<HostCameraMediaType> prevMt, recMt, imgMt;
        if (cameraHost_.CreateHostCamera(reqSymlink, createdId, prevMt, recMt, imgMt)) {
            std::vector<uint8_t> chc;
            AppendTagString(chc, 1, reqSymlink);
            AppendTagVarint(chc, 2, static_cast<uint64_t>(static_cast<uint32_t>(createdId)));
            AppendTagVarint(chc, 3, 100000ULL);     // min_exposure_time_nsecs
            AppendTagVarint(chc, 4, 100000000ULL);  // max_exposure_time_nsecs
            AppendTagVarint(chc, 5, 33333333ULL);   // default_exposure_time_nsecs
            AppendTagVarint(chc, 6, 100000ULL);     // exposure_step
            auto appendCat = [&](uint32_t cat, const std::vector<HostCameraMediaType>& list) {
                std::vector<uint8_t> sc;
                AppendTagVarint(sc, 1, cat);
                for (const auto& m : list) {
                    std::vector<uint8_t> mb;
                    appendMediaType(mb, m);
                    AppendTagBytes(sc, 2, mb);
                }
                AppendTagBytes(chc, 7, sc);
            };
            appendCat(0, prevMt);
            appendCat(1, recMt);
            appendCat(2, imgMt);
            AppendTagBytes(replyMsg, 3, chc);
        } else {
            retCode = -1;
        }
    } else if (msgType == 4) { // SetMediaType
        int32_t imageSize = 0;
        std::string secName;
        if (cameraHost_.SetMediaType(reqCamId, reqCategory, reqWidth, reqHeight, reqSubtype, imageSize, secName)) {
            std::vector<uint8_t> smt;
            AppendTagVarint(smt, 1, static_cast<uint64_t>(static_cast<uint32_t>(reqCamId)));
            AppendTagVarint(smt, 2, reqCategory);
            std::vector<uint8_t> mb;
            appendMediaType(mb, {reqWidth, reqHeight, reqSubtype, 30, 15, 30});
            AppendTagBytes(smt, 3, mb);
            AppendTagVarint(smt, 4, static_cast<uint64_t>(static_cast<uint32_t>(imageSize)));
            AppendTagString(smt, 5, secName);
            AppendTagBytes(replyMsg, 5, smt);
        } else {
            retCode = -1;
        }
    } else if (msgType == 6) { // TakePhoto
        if (!cameraHost_.TakePhoto(reqCamId)) {
            retCode = -1;
        }
    } else if (msgType == 7) { // StartHostCameraStreaming
        if (!cameraHost_.StartStreaming(reqCamId, reqStreamMask, reqSection)) {
            retCode = -1;
        }
    } else if (msgType == 8) { // StopHostCamera
        cameraHost_.StopStreaming(reqCamId, reqStreamMask);
    } else if (msgType == 10) { // AndroidStatus
        if (reqAndroidState == 4 || reqAndroidState == 5) { // Stop or Close
            cameraHost_.StopStreaming(reqCamId, 0);
        }
    }

    std::lock_guard sendLock(cameraSendMutex_);
    SendFramed(ch, BuildApiReply(callId, retCode, replyMsg));
}

void RcmServer::SendCameraSampleCallback(const HostCameraSample& sample) noexcept {
    if (stop_.load(std::memory_order_acquire)) {
        return;
    }
    SOCKET s = INVALID_SOCKET;
    {
        std::lock_guard lock(channelMutex_);
        s = cameraSock_;
    }
    if (s == INVALID_SOCKET) {
        return;
    }

    // SampleCallback { 1: camera_id, 2: subtype, 3: stream_category, 4: timestamp,
    //                  6: ystride, 7: width, 8: height, 9: buffer_size, 10: section_offset, 11: succeeded }
    std::vector<uint8_t> sc;
    AppendTagVarint(sc, 1, static_cast<uint64_t>(static_cast<uint32_t>(sample.cameraId)));
    AppendTagVarint(sc, 2, sample.subtype);
    AppendTagVarint(sc, 3, sample.streamCategory);
    AppendTagVarint(sc, 4, static_cast<uint64_t>(sample.timestampNs));
    AppendTagVarint(sc, 6, static_cast<uint64_t>(static_cast<uint32_t>(sample.yStride)));
    AppendTagVarint(sc, 7, static_cast<uint64_t>(static_cast<uint32_t>(sample.width)));
    AppendTagVarint(sc, 8, static_cast<uint64_t>(static_cast<uint32_t>(sample.height)));
    AppendTagVarint(sc, 9, static_cast<uint64_t>(sample.bufferSize));
    AppendTagVarint(sc, 10, static_cast<uint64_t>(sample.sectionOffset));
    AppendTagVarint(sc, 11, sample.succeeded ? 1u : 0u);

    std::vector<uint8_t> msg;
    AppendTagVarint(msg, 1, 3); // SampleCallback
    AppendTagBytes(msg, 4, sc);

    const uint64_t cid = nextCallId_.fetch_add(1, std::memory_order_relaxed);
    std::lock_guard sendLock(cameraSendMutex_);
    SendFramed(s, BuildApiCall(cid, msg));
}

void RcmServer::HandleAppsMessage(SOCKET ch, uint64_t callId, bool isReply, const std::vector<uint8_t>& payload) noexcept {
    auto parsePngBytes = [](const uint8_t* data, size_t len, std::vector<uint8_t>& outBytes) {
        // LatteApi.Common.PNG { 1: width, 2: height, 3: format, 4: bytes, 5: size }
        size_t p = 0;
        while (p < len) {
            uint64_t tag = 0;
            if (!ParseVarint(data, len, p, tag)) break;
            const uint32_t fn = static_cast<uint32_t>(tag >> 3);
            const uint32_t wt = static_cast<uint32_t>(tag & 7u);
            if (fn == 4 && wt == 2) {
                uint64_t bl = 0;
                if (!ParseVarint(data, len, p, bl) || bl > len - p) break;
                outBytes.assign(data + p, data + p + static_cast<size_t>(bl));
                p += static_cast<size_t>(bl);
            } else if (!SkipProtoField(data, len, p, wt)) {
                break;
            }
        }
    };

    auto parseApp = [&](const uint8_t* data, size_t len) -> HostAndroidApp {
        // LatteApi.Apps.App { 1: package_name, 2: display_name, 3: version_name, 5: icon(PNG), 6: is_launchable, 7: is_uninstallable }
        HostAndroidApp app{};
        size_t p = 0;
        while (p < len) {
            uint64_t tag = 0;
            if (!ParseVarint(data, len, p, tag)) break;
            const uint32_t fn = static_cast<uint32_t>(tag >> 3);
            const uint32_t wt = static_cast<uint32_t>(tag & 7u);
            if (wt == 2) {
                uint64_t sl = 0;
                if (!ParseVarint(data, len, p, sl) || sl > len - p) break;
                if (fn == 1) app.packageName.assign(reinterpret_cast<const char*>(data + p), static_cast<size_t>(sl));
                else if (fn == 2) app.displayName.assign(reinterpret_cast<const char*>(data + p), static_cast<size_t>(sl));
                else if (fn == 3) app.versionName.assign(reinterpret_cast<const char*>(data + p), static_cast<size_t>(sl));
                else if (fn == 5) parsePngBytes(data + p, static_cast<size_t>(sl), app.iconPng);
                p += static_cast<size_t>(sl);
            } else if (wt == 0) {
                uint64_t v = 0;
                if (!ParseVarint(data, len, p, v)) break;
                if (fn == 6) app.isLaunchable = (v != 0);
                else if (fn == 7) app.isUninstallable = (v != 0);
            } else if (!SkipProtoField(data, len, p, wt)) {
                break;
            }
        }
        return app;
    };

    uint32_t msgType = 0;
    std::string actIdStr = "00000000-0000-0000-0000-000000000000";
    std::vector<HostAndroidApp> fullList;
    HostAndroidApp statusApp{};
    uint32_t statusAction = 0;
    bool hasStatus = false;

    size_t pos = 0;
    while (pos < payload.size()) {
        uint64_t tag = 0;
        if (!ParseVarint(payload.data(), payload.size(), pos, tag)) break;
        const uint32_t fn = static_cast<uint32_t>(tag >> 3);
        const uint32_t wt = static_cast<uint32_t>(tag & 7u);
        if (fn == 1 && wt == 0) {
            uint64_t v = 0;
            if (ParseVarint(payload.data(), payload.size(), pos, v)) msgType = static_cast<uint32_t>(v);
        } else if (fn == 2 && wt == 2) {
            uint64_t sl = 0;
            if (!ParseVarint(payload.data(), payload.size(), pos, sl) || sl > payload.size() - pos) break;
            size_t sp = 0;
            const uint8_t* sub = payload.data() + pos;
            while (sp < sl) {
                uint64_t stag = 0;
                if (!ParseVarint(sub, static_cast<size_t>(sl), sp, stag)) break;
                const uint32_t sfn = static_cast<uint32_t>(stag >> 3);
                const uint32_t swt = static_cast<uint32_t>(stag & 7u);
                if (sfn == 1 && swt == 2) {
                    uint64_t n = 0;
                    if (!ParseVarint(sub, static_cast<size_t>(sl), sp, n) || n > sl - sp) break;
                    actIdStr.assign(reinterpret_cast<const char*>(sub + sp), static_cast<size_t>(n));
                    sp += static_cast<size_t>(n);
                } else if (!SkipProtoField(sub, static_cast<size_t>(sl), sp, swt)) {
                    break;
                }
            }
            pos += static_cast<size_t>(sl);
        } else if (fn == 3 && wt == 2) { // GetList { repeated App apps = 1; }
            uint64_t sl = 0;
            if (!ParseVarint(payload.data(), payload.size(), pos, sl) || sl > payload.size() - pos) break;
            const uint8_t* sub = payload.data() + pos;
            size_t sp = 0;
            while (sp < sl) {
                uint64_t stag = 0;
                if (!ParseVarint(sub, static_cast<size_t>(sl), sp, stag)) break;
                const uint32_t sfn = static_cast<uint32_t>(stag >> 3);
                const uint32_t swt = static_cast<uint32_t>(stag & 7u);
                if (sfn == 1 && swt == 2) {
                    uint64_t al = 0;
                    if (!ParseVarint(sub, static_cast<size_t>(sl), sp, al) || al > sl - sp) break;
                    fullList.push_back(parseApp(sub + sp, static_cast<size_t>(al)));
                    sp += static_cast<size_t>(al);
                } else if (!SkipProtoField(sub, static_cast<size_t>(sl), sp, swt)) {
                    break;
                }
            }
            pos += static_cast<size_t>(sl);
        } else if (fn == 4 && wt == 2) { // Status { 1: app, 2: action }
            uint64_t sl = 0;
            if (!ParseVarint(payload.data(), payload.size(), pos, sl) || sl > payload.size() - pos) break;
            const uint8_t* sub = payload.data() + pos;
            size_t sp = 0;
            while (sp < sl) {
                uint64_t stag = 0;
                if (!ParseVarint(sub, static_cast<size_t>(sl), sp, stag)) break;
                const uint32_t sfn = static_cast<uint32_t>(stag >> 3);
                const uint32_t swt = static_cast<uint32_t>(stag & 7u);
                if (sfn == 1 && swt == 2) {
                    uint64_t al = 0;
                    if (!ParseVarint(sub, static_cast<size_t>(sl), sp, al) || al > sl - sp) break;
                    statusApp = parseApp(sub + sp, static_cast<size_t>(al));
                    hasStatus = true;
                    sp += static_cast<size_t>(al);
                } else if (sfn == 2 && swt == 0) {
                    uint64_t v = 0;
                    if (ParseVarint(sub, static_cast<size_t>(sl), sp, v)) statusAction = static_cast<uint32_t>(v);
                } else if (!SkipProtoField(sub, static_cast<size_t>(sl), sp, swt)) {
                    break;
                }
            }
            pos += static_cast<size_t>(sl);
        } else if (!SkipProtoField(payload.data(), payload.size(), pos, wt)) {
            break;
        }
    }

    if (isReply) {
        if (msgType == 1 && !fullList.empty()) {
            appsSyncHost_.SyncFullList(fullList);
        }
        return;
    }

    if (msgType == 2 && hasStatus) {
        appsSyncHost_.ApplyStatusChange(statusApp, statusAction);
    }

    std::vector<uint8_t> actId;
    AppendTagString(actId, 1, actIdStr);
    std::vector<uint8_t> okRes;
    AppendTagVarint(okRes, 1, 1);
    std::vector<uint8_t> replyMsg;
    AppendTagVarint(replyMsg, 1, msgType);
    AppendTagBytes(replyMsg, 2, actId);
    AppendTagBytes(replyMsg, 5, okRes);
    std::lock_guard lock(channelMutex_);
    SendFramed(ch, BuildApiReply(callId, 0, replyMsg));
}

void RcmServer::HandleNotificationMessage(SOCKET ch, uint64_t callId, bool isReply, const std::vector<uint8_t>& payload) noexcept {
    if (isReply) {
        return;
    }

    uint32_t msgType = 0;
    std::string actIdStr = "00000000-0000-0000-0000-000000000000";
    HostNotificationInfo info{};

    size_t pos = 0;
    while (pos < payload.size()) {
        uint64_t tag = 0;
        if (!ParseVarint(payload.data(), payload.size(), pos, tag)) break;
        const uint32_t fn = static_cast<uint32_t>(tag >> 3);
        const uint32_t wt = static_cast<uint32_t>(tag & 7u);
        if (wt == 0) {
            uint64_t v = 0;
            if (!ParseVarint(payload.data(), payload.size(), pos, v)) break;
            if (fn == 1) msgType = static_cast<uint32_t>(v);
            else if (fn == 4) info.id = static_cast<int32_t>(v);
        } else if (wt == 2) {
            uint64_t sl = 0;
            if (!ParseVarint(payload.data(), payload.size(), pos, sl) || sl > payload.size() - pos) break;
            const uint8_t* sub = payload.data() + pos;
            if (fn == 2) {
                size_t sp = 0;
                while (sp < sl) {
                    uint64_t stag = 0;
                    if (!ParseVarint(sub, static_cast<size_t>(sl), sp, stag)) break;
                    const uint32_t sfn = static_cast<uint32_t>(stag >> 3);
                    const uint32_t swt = static_cast<uint32_t>(stag & 7u);
                    if (sfn == 1 && swt == 2) {
                        uint64_t n = 0;
                        if (!ParseVarint(sub, static_cast<size_t>(sl), sp, n) || n > sl - sp) break;
                        actIdStr.assign(reinterpret_cast<const char*>(sub + sp), static_cast<size_t>(n));
                        sp += static_cast<size_t>(n);
                    } else if (!SkipProtoField(sub, static_cast<size_t>(sl), sp, swt)) {
                        break;
                    }
                }
            } else if (fn == 3) {
                info.packageName.assign(reinterpret_cast<const char*>(sub), static_cast<size_t>(sl));
            } else if (fn == 6) { // NotificationDetail { 1: app_name, 2: title, 3: text }
                size_t sp = 0;
                while (sp < sl) {
                    uint64_t stag = 0;
                    if (!ParseVarint(sub, static_cast<size_t>(sl), sp, stag)) break;
                    const uint32_t sfn = static_cast<uint32_t>(stag >> 3);
                    const uint32_t swt = static_cast<uint32_t>(stag & 7u);
                    if (swt == 2) {
                        uint64_t n = 0;
                        if (!ParseVarint(sub, static_cast<size_t>(sl), sp, n) || n > sl - sp) break;
                        if (sfn == 1) info.appName.assign(reinterpret_cast<const char*>(sub + sp), static_cast<size_t>(n));
                        else if (sfn == 2) info.title.assign(reinterpret_cast<const char*>(sub + sp), static_cast<size_t>(n));
                        else if (sfn == 3) info.text.assign(reinterpret_cast<const char*>(sub + sp), static_cast<size_t>(n));
                        sp += static_cast<size_t>(n);
                    } else if (!SkipProtoField(sub, static_cast<size_t>(sl), sp, swt)) {
                        break;
                    }
                }
            } else if (fn == 10) { // NotificationImage { 1: icon(PNG), 2: image(PNG) }
                size_t sp = 0;
                while (sp < sl) {
                    uint64_t stag = 0;
                    if (!ParseVarint(sub, static_cast<size_t>(sl), sp, stag)) break;
                    const uint32_t sfn = static_cast<uint32_t>(stag >> 3);
                    const uint32_t swt = static_cast<uint32_t>(stag & 7u);
                    if (sfn == 1 && swt == 2) {
                        uint64_t pl = 0;
                        if (!ParseVarint(sub, static_cast<size_t>(sl), sp, pl) || pl > sl - sp) break;
                        const uint8_t* pngSub = sub + sp;
                        size_t pp = 0;
                        while (pp < pl) {
                            uint64_t ptag = 0;
                            if (!ParseVarint(pngSub, static_cast<size_t>(pl), pp, ptag)) break;
                            const uint32_t pfn = static_cast<uint32_t>(ptag >> 3);
                            const uint32_t pwt = static_cast<uint32_t>(ptag & 7u);
                            if (pfn == 4 && pwt == 2) {
                                uint64_t bl = 0;
                                if (!ParseVarint(pngSub, static_cast<size_t>(pl), pp, bl) || bl > pl - pp) break;
                                info.iconPng.assign(pngSub + pp, pngSub + pp + static_cast<size_t>(bl));
                                pp += static_cast<size_t>(bl);
                            } else if (!SkipProtoField(pngSub, static_cast<size_t>(pl), pp, pwt)) {
                                break;
                            }
                        }
                        sp += static_cast<size_t>(pl);
                    } else if (!SkipProtoField(sub, static_cast<size_t>(sl), sp, swt)) {
                        break;
                    }
                }
            } else if (fn == 11) {
                info.tag.assign(reinterpret_cast<const char*>(sub), static_cast<size_t>(sl));
            }
            pos += static_cast<size_t>(sl);
        } else if (!SkipProtoField(payload.data(), payload.size(), pos, wt)) {
            break;
        }
    }

    bool succeeded = true;
    if (msgType == 0 || msgType == 4) { // SendNotification or Toast
        succeeded = notificationHost_.ShowNotification(info);
    } else if (msgType == 1) { // CancelNotification
        notificationHost_.CancelNotification(info.packageName, info.id, info.tag);
    }

    std::vector<uint8_t> actId;
    AppendTagString(actId, 1, actIdStr);
    std::vector<uint8_t> res;
    AppendTagVarint(res, 1, succeeded ? 1u : 0u);
    std::vector<uint8_t> replyMsg;
    AppendTagVarint(replyMsg, 1, msgType);
    AppendTagBytes(replyMsg, 2, actId);
    AppendTagString(replyMsg, 3, info.packageName);
    AppendTagVarint(replyMsg, 4, static_cast<uint64_t>(static_cast<uint32_t>(info.id)));
    AppendTagBytes(replyMsg, 5, res);
    AppendTagString(replyMsg, 11, info.tag);

    std::lock_guard lock(channelMutex_);
    SendFramed(ch, BuildApiReply(callId, 0, replyMsg));
}

} // namespace openwsa::client
