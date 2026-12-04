#include "A17SerialPort.h"
#include "../Common/A17SerialPorts.h"
#include <sddl.h>
#include <array>
#include <cstring>
#include <vector>

namespace openwsa::service {
namespace {
std::wstring CallerSid(HANDLE token) {
    DWORD bytes = 0;
    if (!token || GetTokenInformation(token, TokenUser, nullptr, 0, &bytes) || !bytes) return {};
    std::vector<BYTE> storage(bytes);
    if (!GetTokenInformation(token, TokenUser, storage.data(), bytes, &bytes)) return {};
    LPWSTR sid = nullptr;
    if (!ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER*>(storage.data())->User.Sid, &sid)) return {};
    std::wstring result(sid);
    LocalFree(sid);
    return result;
}

HANDLE MakePipe(const std::wstring& path, const std::wstring& peerSid) {
    const std::wstring acl = L"D:P(A;;GA;;;SY)(A;;GRGW;;;" + peerSid + L")";
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(acl.c_str(), SDDL_REVISION_1, &sd, nullptr))
        return INVALID_HANDLE_VALUE;
    SECURITY_ATTRIBUTES attributes{sizeof(SECURITY_ATTRIBUTES), sd, FALSE};
    HANDLE pipe = CreateNamedPipeW(path.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1, 65536, 65536, 0, &attributes);
    const DWORD error = GetLastError();
    LocalFree(sd);
    SetLastError(error);
    return pipe;
}

bool Finish(HANDLE pipe, BOOL immediate, OVERLAPPED& ov, DWORD& count, HANDLE stop, HANDLE broken) {
    if (immediate) return true;
    const DWORD error = GetLastError();
    if (error == ERROR_PIPE_CONNECTED) return true;
    if (error != ERROR_IO_PENDING) return false;
    HANDLE events[]{stop, broken, ov.hEvent};
    if (WaitForMultipleObjects(3, events, FALSE, INFINITE) != WAIT_OBJECT_0 + 2) {
        CancelIoEx(pipe, &ov);
        GetOverlappedResult(pipe, &ov, &count, TRUE);
        return false;
    }
    return GetOverlappedResult(pipe, &ov, &count, FALSE) != FALSE;
}

bool Accept(HANDLE pipe, HANDLE stop, HANDLE broken) {
    OVERLAPPED ov{};
    ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!ov.hEvent) return false;
    DWORD count = 0;
    const BOOL immediate = ConnectNamedPipe(pipe, &ov);
    const bool ok = Finish(pipe, immediate, ov, count, stop, broken);
    CloseHandle(ov.hEvent);
    return ok;
}

void Pump(HANDLE from, HANDLE to, HANDLE stop, HANDLE broken) {
    OVERLAPPED ov{};
    ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    std::array<BYTE, 16384> buf;
    while (ov.hEvent && WaitForSingleObject(stop, 0) == WAIT_TIMEOUT &&
           WaitForSingleObject(broken, 0) == WAIT_TIMEOUT) {
        DWORD n = 0;
        ResetEvent(ov.hEvent);
        const BOOL read = ReadFile(from, buf.data(), static_cast<DWORD>(buf.size()), &n, &ov);
        if (!Finish(from, read, ov, n, stop, broken) || !n) break;
        DWORD done = 0;
        while (done < n) {
            DWORD written = 0;
            ResetEvent(ov.hEvent);
            const BOOL write = WriteFile(to, buf.data() + done, n - done, &written, &ov);
            if (!Finish(to, write, ov, written, stop, broken) || !written) break;
            done += written;
        }
        if (done != n) break;
    }
    SetEvent(broken);
    if (ov.hEvent) CloseHandle(ov.hEvent);
}
}

HRESULT A17SerialPort::Start(const GUID& vmId, HANDLE userToken, bool input) {
    const std::wstring user = CallerSid(userToken);
    if (user.empty()) return E_ACCESSDENIED;
    DWORD parts[4]{};
    static_assert(sizeof(vmId) == sizeof(parts));
    std::memcpy(parts, &vmId, sizeof(parts));
    std::wstring vmSid = L"S-1-5-83-1";
    for (DWORD part : parts) vmSid += L"-" + std::to_wstring(part);
    const auto hostPath = openwsa::common::BuildA17SerialPipeName(vmId, input);
    vmPath = hostPath + L"-vm";
    stop_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!stop_) return HRESULT_FROM_WIN32(GetLastError());
    broken_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!broken_) return HRESULT_FROM_WIN32(GetLastError());
    host_ = MakePipe(hostPath, user);
    if (host_ == INVALID_HANDLE_VALUE) return HRESULT_FROM_WIN32(GetLastError());
    vm_ = MakePipe(vmPath, vmSid);
    if (vm_ == INVALID_HANDLE_VALUE) return HRESULT_FROM_WIN32(GetLastError());
    try { worker_ = std::thread(&A17SerialPort::Run, this); }
    catch (...) { return E_OUTOFMEMORY; }
    return S_OK;
}

void A17SerialPort::Run() noexcept {
    if (!Accept(vm_, stop_, broken_)) return;
    while (WaitForSingleObject(stop_, 0) == WAIT_TIMEOUT) {
        ResetEvent(broken_);
        if (!Accept(host_, stop_, broken_)) break;
        try {
            std::thread reverse([&] { Pump(vm_, host_, stop_, broken_); });
            Pump(host_, vm_, stop_, broken_);
            reverse.join();
        } catch (...) {
            break;
        }
        DisconnectNamedPipe(host_);
    }
}

A17SerialPort::~A17SerialPort() { Stop(); }

void A17SerialPort::Stop() noexcept {
    if (stop_) SetEvent(stop_);
    if (worker_.joinable()) worker_.join();
    for (auto* pipe : {&host_, &vm_}) {
        if (*pipe != INVALID_HANDLE_VALUE) {
            DisconnectNamedPipe(*pipe);
            CloseHandle(*pipe);
        }
        *pipe = INVALID_HANDLE_VALUE;
    }
    for (auto* event : {&stop_, &broken_}) {
        if (*event) CloseHandle(*event);
        *event = nullptr;
    }
}
}
