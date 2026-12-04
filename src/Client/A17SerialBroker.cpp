#include "A17SerialBroker.h"
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <algorithm>
#include <charconv>
#include <map>
#include <vector>

namespace openwsa::client {
namespace {
constexpr size_t kMaxLine = 8 * 1024 * 1024;

struct Client {
    std::string rx, tx;
    size_t sent = 0;
    bool subscribed = false, closing = false, failed = false;
    unsigned outstanding = 0;

    void Reply(std::string_view line) {
        if (sent) { tx.erase(0, sent); sent = 0; }
        if (line.size() > kMaxLine || tx.size() + line.size() > 2 * kMaxLine + 1024) {
            failed = true;
            return;
        }
        tx.append(line).push_back('\n');
    }
};

struct Pending {
    SOCKET socket;
    ULONGLONG deadline;
};

bool UserAndSession(HANDLE process, std::vector<BYTE>& user, DWORD& session) {
    HANDLE token = nullptr;
    if (!OpenProcessToken(process, TOKEN_QUERY, &token)) return false;
    DWORD bytes = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &bytes);
    user.resize(bytes);
    bool ok = bytes && GetTokenInformation(token, TokenUser, user.data(), bytes, &bytes)
        && GetTokenInformation(token, TokenSessionId, &session, sizeof(session), &bytes);
    CloseHandle(token);
    return ok;
}

bool OwnSessionClient(SOCKET s) {
    sockaddr_in peer{}, local{};
    int n = sizeof(peer);
    if (getpeername(s, reinterpret_cast<sockaddr*>(&peer), &n) || peer.sin_addr.s_addr != htonl(INADDR_LOOPBACK)) return false;
    n = sizeof(local);
    if (getsockname(s, reinterpret_cast<sockaddr*>(&local), &n)) return false;
    DWORD bytes = 0;
    if (GetExtendedTcpTable(nullptr, &bytes, FALSE, AF_INET, TCP_TABLE_OWNER_PID_CONNECTIONS, 0) != ERROR_INSUFFICIENT_BUFFER) return false;
    std::vector<BYTE> storage(bytes);
    if (GetExtendedTcpTable(storage.data(), &bytes, FALSE, AF_INET, TCP_TABLE_OWNER_PID_CONNECTIONS, 0) != NO_ERROR) return false;
    auto* table = reinterpret_cast<PMIB_TCPTABLE_OWNER_PID>(storage.data());
    for (DWORD i = 0; i < table->dwNumEntries; ++i) {
        const auto& row = table->table[i];
        if (row.dwState != MIB_TCP_STATE_ESTAB || row.dwLocalAddr != peer.sin_addr.s_addr
                || row.dwLocalPort != peer.sin_port || row.dwRemoteAddr != local.sin_addr.s_addr
                || row.dwRemotePort != local.sin_port) continue;
        HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, row.dwOwningPid);
        if (!proc) return false;
        std::vector<BYTE> self, other;
        DWORD selfSession = 0, otherSession = 0;
        bool ok = UserAndSession(GetCurrentProcess(), self, selfSession) && UserAndSession(proc, other, otherSession)
            && selfSession == otherSession && EqualSid(reinterpret_cast<TOKEN_USER*>(self.data())->User.Sid,
                                                      reinterpret_cast<TOKEN_USER*>(other.data())->User.Sid);
        CloseHandle(proc);
        return ok;
    }
    return false;
}

HANDLE OpenPort(const std::wstring& path) {
    return CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                       FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
}

bool Transfer(HANDLE h, HANDLE stop, char* data, DWORD bytes, DWORD& count, bool write) {
    OVERLAPPED ov{};
    ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!ov.hEvent) return false;
    BOOL ok = write ? WriteFile(h, data, bytes, &count, &ov) : ReadFile(h, data, bytes, &count, &ov);
    if (!ok && GetLastError() == ERROR_IO_PENDING) {
        HANDLE waits[] = {stop, ov.hEvent};
        if (WaitForMultipleObjects(2, waits, FALSE, 2000) != WAIT_OBJECT_0 + 1) CancelIoEx(h, &ov);
        ok = GetOverlappedResult(h, &ov, &count, TRUE);
    }
    CloseHandle(ov.hEvent);
    return ok && count > 0;
}

bool WriteBytes(HANDLE h, HANDLE stop, const char* data, size_t bytes) {
    while (bytes) {
        DWORD n = 0;
        if (!Transfer(h, stop, const_cast<char*>(data), static_cast<DWORD>(bytes), n, true)) return false;
        bytes -= n;
        data += n;
    }
    return true;
}
}

A17SerialBroker::~A17SerialBroker() { Stop(); }

bool A17SerialBroker::Start(std::wstring controlPipe, std::wstring inputPipe, uint16_t port) {
    Stop();
    controlPipe_ = std::move(controlPipe);
    inputPipe_ = std::move(inputPipe);
    stop_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    listener_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    BOOL exclusive = TRUE;
    sockaddr_in local{};
    local.sin_family = AF_INET;
    local.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    local.sin_port = htons(port);
    u_long nonblocking = 1;
    if (!stop_ || listener_ == INVALID_SOCKET ||
        setsockopt(listener_, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&exclusive), sizeof(exclusive)) ||
        bind(listener_, reinterpret_cast<sockaddr*>(&local), sizeof(local)) || listen(listener_, SOMAXCONN) ||
        ioctlsocket(listener_, FIONBIO, &nonblocking)) {
        Stop();
        return false;
    }
    worker_ = std::thread(&A17SerialBroker::Run, this);
    return true;
}

void A17SerialBroker::Stop() noexcept {
    if (stop_) SetEvent(stop_);
    if (worker_.joinable()) worker_.join();
    if (listener_ != INVALID_SOCKET) { closesocket(listener_); listener_ = INVALID_SOCKET; }
    std::lock_guard guard(inputMutex_);
    if (input_ != INVALID_HANDLE_VALUE) { CloseHandle(input_); input_ = INVALID_HANDLE_VALUE; }
    if (stop_) { CloseHandle(stop_); stop_ = nullptr; }
}

bool A17SerialBroker::SendInput(const std::vector<uint8_t>& frame) noexcept {
    std::lock_guard guard(inputMutex_);
    if (!stop_ || WaitForSingleObject(stop_, 0) != WAIT_TIMEOUT) return false;
    if (input_ == INVALID_HANDLE_VALUE) input_ = OpenPort(inputPipe_);
    if (input_ == INVALID_HANDLE_VALUE) return false;
    // Android replies to each RCM call. Drain previous replies without waiting on
    // the current event, so a long drag cannot fill the guest-to-host pipe.
    char reply[4096];
    DWORD available = 0, got = 0;
    bool connected = PeekNamedPipe(input_, nullptr, 0, nullptr, &available, nullptr) != FALSE;
    while (connected && available) {
        connected = Transfer(input_, stop_, reply, (std::min)(available, static_cast<DWORD>(sizeof(reply))), got, false);
        if (connected) available -= got;
    }
    if (connected && WriteBytes(input_, stop_, reinterpret_cast<const char*>(frame.data()), frame.size())) return true;
    CloseHandle(input_);
    input_ = INVALID_HANDLE_VALUE;
    return false;
}

void A17SerialBroker::Run() {
    std::map<SOCKET, Client> clients;
    std::map<uint64_t, Pending> pending;
    HANDLE serial = INVALID_HANDLE_VALUE;
    uint64_t nextId = 2;
    ULONGLONG retryAt = 0;
    std::string serialRx;
    const auto dropSerial = [&] {
        if (serial != INVALID_HANDLE_VALUE) CloseHandle(serial);
        serial = INVALID_HANDLE_VALUE;
        retryAt = GetTickCount64() + 250;
        serialRx.clear();
        for (const auto& [id, entry] : pending) {
            auto& c = clients.at(entry.socket);
            --c.outstanding;
            c.Reply("ERR SERIAL_DISCONNECTED");
        }
        pending.clear();
    };
    const auto request = [&](SOCKET socket, const std::string& command) {
        auto& c = clients.at(socket);
        if (serial == INVALID_HANDLE_VALUE) { c.Reply("ERR SERIAL_UNAVAILABLE"); return; }
        if (c.outstanding >= 64) { c.failed = true; return; }
        const uint64_t id = nextId++;
        const auto msg = std::to_string(id) + " " + command + "\n";
        if (msg.size() - 1 > kMaxLine) { c.Reply("ERR COMMAND_TOO_LARGE"); return; }
        pending[id] = {socket, GetTickCount64() + 30000};
        ++c.outstanding;
        if (!WriteBytes(serial, stop_, msg.data(), msg.size())) dropSerial();
    };
    const auto receive = [&](std::string_view line) {
        const auto pos = line.find(' ');
        if (pos == std::string_view::npos) return;
        uint64_t id = 0;
        const auto parsed = std::from_chars(line.data(), line.data() + pos, id);
        if (parsed.ec != std::errc{} || parsed.ptr != line.data() + pos) return;
        auto payload = line.substr(pos + 1);
        if (!id) {
            for (auto& [socket, c] : clients) if (c.subscribed) c.Reply(payload);
        } else if (auto it = pending.find(id); it != pending.end()) {
            auto& c = clients.at(it->second.socket);
            --c.outstanding;
            c.Reply(payload);
            pending.erase(it);
        }
    };
    std::vector<char> buffer(64 * 1024);
    while (WaitForSingleObject(stop_, 0) == WAIT_TIMEOUT) {
        if (serial == INVALID_HANDLE_VALUE && GetTickCount64() >= retryAt) {
            serial = OpenPort(controlPipe_);
            retryAt = GetTickCount64() + 250;
            if (serial != INVALID_HANDLE_VALUE) {
                for (auto& [sock, c] : clients) if (c.subscribed) {
                    c.Reply("APPS_CHANGED"); c.Reply("TASKS_CHANGED"); request(sock, "GET");
                }
            }
        }
        const ULONGLONG now = GetTickCount64();
        for (auto it = pending.begin(); it != pending.end() && it->second.deadline <= now;) {
            auto& client = clients.at(it->second.socket);
            --client.outstanding;
            client.Reply("ERR SERIAL_TIMEOUT");
            it = pending.erase(it);
        }
        for (unsigned batch = 0; serial != INVALID_HANDLE_VALUE && batch < 64; ++batch) {
            DWORD available = 0, got = 0;
            if (!PeekNamedPipe(serial, nullptr, 0, nullptr, &available, nullptr)) { dropSerial(); break; }
            if (!available) break;
            if (!Transfer(serial, stop_, buffer.data(), (std::min)(available, static_cast<DWORD>(buffer.size())), got, false)) {
                dropSerial(); break;
            }
            serialRx.append(buffer.data(), got);
            size_t start = 0, end;
            while ((end = serialRx.find('\n', start)) != std::string::npos) {
                if (end - start > kMaxLine) { dropSerial(); break; }
                receive(std::string_view(serialRx).substr(start, end - start));
                start = end + 1;
            }
            if (serial == INVALID_HANDLE_VALUE) break;
            serialRx.erase(0, start);
            if (serialRx.size() > kMaxLine) dropSerial();
        }
        fd_set reads{}, writes{};
        FD_SET(listener_, &reads);
        for (auto& [s, c] : clients) {
            if (!c.closing) FD_SET(s, &reads);
            if (c.sent < c.tx.size()) FD_SET(s, &writes);
        }
        timeval interval{0, 12000};
        if (select(0, &reads, &writes, nullptr, &interval) == SOCKET_ERROR) break;
        if (FD_ISSET(listener_, &reads)) {
            SOCKET s = accept(listener_, nullptr, nullptr);
            if (s != INVALID_SOCKET) {
                if (clients.size() >= 32 || !OwnSessionClient(s)) closesocket(s);
                else clients.try_emplace(s);
            }
        }
        for (auto it = clients.begin(); it != clients.end();) {
            auto& [s, c] = *it;
            if (FD_ISSET(s, &reads)) {
                int n = recv(s, buffer.data(), static_cast<int>(buffer.size()), 0);
                if (!n) c.closing = true;
                if (n < 0 && WSAGetLastError() != WSAEWOULDBLOCK) c.failed = true;
                if (n > 0) c.rx.append(buffer.data(), n);
                size_t end;
                while (!c.closing && !c.failed && (end = c.rx.find('\n')) != std::string::npos) {
                    auto line = c.rx.substr(0, end);
                    c.rx.erase(0, end + 1);
                    if (!line.empty() && line.back() == '\r') line.pop_back();
                    if (line.empty()) continue;
                    if (line.size() > kMaxLine || line.find('\r') != std::string::npos ||
                            line.find('\0') != std::string::npos) { c.failed = true; break; }
                    if (line == "QUIT") c.closing = true;
                    else if (line == "SUB") {
                        c.subscribed = true;
                        c.Reply("OK SUB");
                        request(s, "GET");
                    } else request(s, line);
                }
                if (c.rx.size() > kMaxLine) c.failed = true;
            }
            if (FD_ISSET(s, &writes) && c.tx.size() > c.sent) {
                int n = send(s, c.tx.data() + c.sent, static_cast<int>(c.tx.size() - c.sent), 0);
                if (n > 0) c.sent += n;
                else if (!n || WSAGetLastError() != WSAEWOULDBLOCK) c.failed = true;
                if (c.sent == c.tx.size()) { c.tx.clear(); c.sent = 0; }
            }
            if (c.failed || (c.closing && !c.outstanding && c.tx.empty())) {
                std::erase_if(pending, [&](const auto& p) { return p.second.socket == s; });
                closesocket(s);
                it = clients.erase(it);
            } else ++it;
        }
    }
    for (const auto& [s, c] : clients) closesocket(s);
    if (serial != INVALID_HANDLE_VALUE) CloseHandle(serial);
}

} // namespace openwsa::client
