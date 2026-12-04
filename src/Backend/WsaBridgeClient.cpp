#include "pch.h"
#include "WsaBridgeClient.h"
#include "../Common/WsaVmStateShared.h"

#include <winsvc.h>
#include <winrt/Windows.Data.Json.h>

#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "advapi32.lib")

#include <chrono>
#include <cstring>
#include <sstream>

using namespace winrt::Windows::Data::Json;

namespace OpenWsaSettings::Backend
{
    namespace
    {
        constexpr uint16_t kTcpPort = 58528;
        constexpr uint16_t kLocalTunnelPort = 58530;

        struct WsaInit
        {
            WsaInit()
            {
                WSADATA wsa{};
                WSAStartup(MAKEWORD(2, 2), &wsa);
            }
        };

        void EnsureWsaStartup()
        {
            static WsaInit init;
        }

        std::string WideToUtf8(std::wstring const& s)
        {
            return std::string(winrt::to_string(s));
        }

        std::wstring Utf8ToWide(std::string const& s)
        {
            return std::wstring(winrt::to_hstring(s).c_str());
        }

        bool ParseStateLine(std::string const& line, bool& outAdb, bool& outDev)
        {
            if (line.rfind("STATE ", 0) != 0)
                return false;
            auto adbPos = line.find("ADB=");
            auto devPos = line.find("DEV=");
            if (adbPos == std::string::npos || devPos == std::string::npos)
                return false;
            outAdb = (line[adbPos + 4] == '1');
            outDev = (line[devPos + 4] == '1');
            return true;
        }

        bool IsValidPacket(openwsa::shared::VmStatePacket const& pkt) noexcept
        {
            return pkt.magic == openwsa::shared::kVmEventMagic &&
                   pkt.version == openwsa::shared::kVmEventVersion;
        }

        std::string ExtractPacketGuestIp(openwsa::shared::VmStatePacket const& pkt)
        {
            size_t len = strnlen(pkt.guestIp, sizeof(pkt.guestIp));
            return std::string(pkt.guestIp, len);
        }

        struct ScmCloser
        {
            SC_HANDLE h = nullptr;
            ~ScmCloser()
            {
                if (h) CloseServiceHandle(h);
            }
        };

        void CALLBACK ServiceNotifyApc(PVOID param)
        {
            auto* notify = static_cast<SERVICE_NOTIFYW*>(param);
            if (notify && notify->pContext)
                *static_cast<bool*>(notify->pContext) = true;
        }

        SOCKET ConnectTcpWithTimeout(std::string const& ip, uint16_t port, int timeoutMs)
        {
            EnsureWsaStartup();
            SOCKET sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            if (sock == INVALID_SOCKET)
                return INVALID_SOCKET;

            u_long nonblock = 1;
            ioctlsocket(sock, FIONBIO, &nonblock);

            sockaddr_in addr{};
            addr.sin_family = AF_INET;
            addr.sin_port = htons(port);
            if (inet_pton(AF_INET, ip.c_str(), &addr.sin_addr) != 1)
            {
                closesocket(sock);
                return INVALID_SOCKET;
            }

            int rc = connect(sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
            if (rc == SOCKET_ERROR)
            {
                int err = WSAGetLastError();
                if (err != WSAEWOULDBLOCK && err != WSAEINPROGRESS)
                {
                    closesocket(sock);
                    return INVALID_SOCKET;
                }

                fd_set wfds;
                FD_ZERO(&wfds);
                FD_SET(sock, &wfds);
                timeval tv{};
                tv.tv_sec = timeoutMs / 1000;
                tv.tv_usec = (timeoutMs % 1000) * 1000;
                if (select(0, nullptr, &wfds, nullptr, &tv) <= 0)
                {
                    closesocket(sock);
                    return INVALID_SOCKET;
                }

                int soErr = 0;
                int optLen = sizeof(soErr);
                getsockopt(sock, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&soErr), &optLen);
                if (soErr != 0)
                {
                    closesocket(sock);
                    return INVALID_SOCKET;
                }
            }

            nonblock = 0;
            ioctlsocket(sock, FIONBIO, &nonblock);
            BOOL nodelay = TRUE;
            setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<char const*>(&nodelay), sizeof(nodelay));
            DWORD tvRecv = static_cast<DWORD>(timeoutMs);
            setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<char const*>(&tvRecv), sizeof(tvRecv));
            setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<char const*>(&tvRecv), sizeof(tvRecv));
            return sock;
        }

        bool ReadLineFromSocket(SOCKET sock, std::string& outLine)
        {
            outLine.clear();
            char buf[16384];
            while (true)
            {
                int n = recv(sock, buf, static_cast<int>(sizeof(buf)), 0);
                if (n <= 0)
                    return !outLine.empty();
                for (int i = 0; i < n; ++i)
                {
                    char ch = buf[i];
                    if (ch == '\n')
                        return true;
                    if (ch != '\r')
                        outLine.push_back(ch);
                }
            }
        }

        bool SendAll(SOCKET sock, std::string const& data)
        {
            size_t sent = 0;
            while (sent < data.size())
            {
                int n = send(sock, data.data() + sent, static_cast<int>(data.size() - sent), 0);
                if (n <= 0)
                    return false;
                sent += static_cast<size_t>(n);
            }
            return true;
        }
    }

    WsaBridgeClient::WsaBridgeClient()
    {
        EnsureWsaStartup();
        m_stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    }

    WsaBridgeClient::~WsaBridgeClient()
    {
        StopSubscriber();
        if (m_stopEvent)
        {
            CloseHandle(static_cast<HANDLE>(m_stopEvent));
            m_stopEvent = nullptr;
        }
    }

    void WsaBridgeClient::StartSubscriber(
        StateCallback onStateChanged,
        AppsChangedCallback onAppsChanged,
        ConnectionCallback onConnectionChanged)
    {
        {
            std::lock_guard lock(m_cbMutex);
            m_stateCallback = std::move(onStateChanged);
            m_appsChangedCallback = std::move(onAppsChanged);
            m_connectionCallback = std::move(onConnectionChanged);
        }
        if (m_subThread.joinable())
            return;
        m_stop = false;
        if (m_stopEvent)
            ResetEvent(static_cast<HANDLE>(m_stopEvent));
        m_subThread = std::thread([this]() { SubscriberThreadMain(); });
    }

    void WsaBridgeClient::StopSubscriber()
    {
        m_stop = true;
        if (m_stopEvent)
            SetEvent(static_cast<HANDLE>(m_stopEvent));
        if (m_subThread.joinable())
            m_subThread.join();
    }

    bool WsaBridgeClient::TryReadServiceVmStateOnce(std::string& outIp, bool& outRunning) noexcept
    {
        outIp.clear();
        outRunning = false;

        HANDLE pipe = CreateFileW(
            openwsa::shared::kVmEventsPipeName,
            GENERIC_READ,
            0,
            nullptr,
            OPEN_EXISTING,
            0,
            nullptr);
        if (pipe == INVALID_HANDLE_VALUE && GetLastError() == ERROR_PIPE_BUSY)
        {
            if (WaitNamedPipeW(openwsa::shared::kVmEventsPipeName, 100))
            {
                pipe = CreateFileW(
                    openwsa::shared::kVmEventsPipeName,
                    GENERIC_READ,
                    0,
                    nullptr,
                    OPEN_EXISTING,
                    0,
                    nullptr);
            }
        }
        if (pipe == INVALID_HANDLE_VALUE)
            return false;

        DWORD mode = PIPE_READMODE_MESSAGE;
        SetNamedPipeHandleState(pipe, &mode, nullptr, nullptr);

        openwsa::shared::VmStatePacket pkt{};
        DWORD bytesRead = 0;
        const BOOL ok = ReadFile(pipe, &pkt, sizeof(pkt), &bytesRead, nullptr);
        CloseHandle(pipe);
        if (!ok || bytesRead != sizeof(pkt) || !IsValidPacket(pkt))
            return false;

        outRunning = (pkt.running != 0);
        outIp = ExtractPacketGuestIp(pkt);
        return true;
    }

    bool WsaBridgeClient::EnsureGuestIp(std::string& outIp)
    {
        {
            std::lock_guard lock(m_ipMutex);
            if (!m_cachedIp.empty())
            {
                outIp = m_cachedIp;
                return true;
            }
        }

        std::string serviceIp;
        bool running = false;
        if (!TryReadServiceVmStateOnce(serviceIp, running) || !running || serviceIp.empty())
            return false;

        {
            std::lock_guard lock(m_ipMutex);
            m_cachedIp = serviceIp;
        }
        outIp = std::move(serviceIp);
        return true;
    }

    bool WsaBridgeClient::SendCommand(std::string const& cmd, std::string& outLine, int timeoutMs)
    {
        auto tryTarget = [&](std::string const& host, uint16_t port, int connectTimeoutMs) -> bool
        {
            SOCKET s = ConnectTcpWithTimeout(host, port, connectTimeoutMs);
            if (s == INVALID_SOCKET)
                return false;
            std::string payload = cmd + "\nQUIT\n";
            bool ok = SendAll(s, payload) && ReadLineFromSocket(s, outLine);
            closesocket(s);
            return ok;
        };

        // Prefer OpenWsaClient's local HvSocket bridge tunnel on port 58530 (avoids Mirrored-mode 58528 collision).
        if (tryTarget("127.0.0.1", kLocalTunnelPort, (timeoutMs < 600) ? timeoutMs : 600))
            return true;

#ifndef OPENWSA_A17_NATIVE
        std::string ip;
        if (EnsureGuestIp(ip) && ip != "127.0.0.1")
        {
            if (tryTarget(ip, kTcpPort, timeoutMs))
                return true;
        }
#endif

        return false;
    }

    bool WsaBridgeClient::WaitForWsaServiceRunning() const noexcept
    {
        HANDLE stopEvt = static_cast<HANDLE>(m_stopEvent);
        while (!m_stop.load())
        {
            ScmCloser scm{ OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT) };
            if (!scm.h)
            {
                WaitForSingleObject(stopEvt, 1000);
                continue;
            }

            ScmCloser svc{ OpenServiceW(scm.h, L"WsaService", SERVICE_QUERY_STATUS) };
            if (!svc.h)
            {
                WaitForSingleObject(stopEvt, 1000);
                continue;
            }

            SERVICE_STATUS_PROCESS ssp{};
            DWORD needed = 0;
            if (QueryServiceStatusEx(
                    svc.h,
                    SC_STATUS_PROCESS_INFO,
                    reinterpret_cast<LPBYTE>(&ssp),
                    sizeof(ssp),
                    &needed) &&
                ssp.dwCurrentState == SERVICE_RUNNING)
            {
                return true;
            }

            bool notified = false;
            SERVICE_NOTIFYW notify{};
            notify.dwVersion = SERVICE_NOTIFY_STATUS_CHANGE;
            notify.pfnNotifyCallback = &ServiceNotifyApc;
            notify.pContext = &notified;

            const DWORD err = NotifyServiceStatusChangeW(svc.h, SERVICE_NOTIFY_RUNNING, &notify);
            if (err == ERROR_SUCCESS)
            {
                const DWORD rc = WaitForSingleObjectEx(stopEvt, 5000, TRUE);
                if (rc == WAIT_OBJECT_0)
                    return false;
                if (notified)
                    return true;
            }
            else
            {
                if (WaitForSingleObject(stopEvt, 500) == WAIT_OBJECT_0)
                    return false;
            }
        }
        return false;
    }

    void WsaBridgeClient::RunPipeSession()
    {
        HANDLE stopEvt = static_cast<HANDLE>(m_stopEvent);
        HANDLE pipe = INVALID_HANDLE_VALUE;
        while (!m_stop.load())
        {
            pipe = CreateFileW(
                openwsa::shared::kVmEventsPipeName,
                GENERIC_READ,
                0,
                nullptr,
                OPEN_EXISTING,
                FILE_FLAG_OVERLAPPED,
                nullptr);
            if (pipe != INVALID_HANDLE_VALUE)
                break;

            const DWORD err = GetLastError();
            if (err == ERROR_PIPE_BUSY)
            {
                WaitNamedPipeW(openwsa::shared::kVmEventsPipeName, 200);
                continue;
            }

            // Pipe server may still be spinning up or tearing down.
            if (WaitForSingleObject(stopEvt, 100) == WAIT_OBJECT_0)
                return;

            // If WsaService already stopped, return to SCM wait immediately.
            ScmCloser scm{ OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT) };
            ScmCloser svc{ scm.h ? OpenServiceW(scm.h, L"WsaService", SERVICE_QUERY_STATUS) : nullptr };
            SERVICE_STATUS_PROCESS ssp{};
            DWORD needed = 0;
            if (!svc.h ||
                !QueryServiceStatusEx(svc.h, SC_STATUS_PROCESS_INFO, reinterpret_cast<LPBYTE>(&ssp), sizeof(ssp), &needed) ||
                ssp.dwCurrentState != SERVICE_RUNNING)
            {
                return;
            }
        }
        if (pipe == INVALID_HANDLE_VALUE)
            return;

        DWORD mode = PIPE_READMODE_MESSAGE;
        SetNamedPipeHandleState(pipe, &mode, nullptr, nullptr);

        HANDLE pipeEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        WSAEVENT sockEvent = WSACreateEvent();
        if (!pipeEvent || sockEvent == WSA_INVALID_EVENT)
        {
            if (pipeEvent) CloseHandle(pipeEvent);
            if (sockEvent != WSA_INVALID_EVENT) WSACloseEvent(sockEvent);
            CloseHandle(pipe);
            return;
        }

        auto notifyConn = [this](bool state) {
            m_connected = state;
            ConnectionCallback connCb;
            {
                std::lock_guard lock(m_cbMutex);
                connCb = m_connectionCallback;
            }
            if (connCb) connCb(state);
        };

        auto parseAndDispatchLines = [this](std::string& buf) {
            size_t pos = 0;
            while ((pos = buf.find('\n')) != std::string::npos)
            {
                std::string line = buf.substr(0, pos);
                if (!line.empty() && line.back() == '\r')
                    line.pop_back();
                buf.erase(0, pos + 1);

                if (line == "PONG" || line == "OK SUB")
                    continue;

                if (line == "APPS_CHANGED")
                {
                    AppsChangedCallback appsCb;
                    {
                        std::lock_guard lock(m_cbMutex);
                        appsCb = m_appsChangedCallback;
                    }
                    if (appsCb) appsCb();
                    continue;
                }

                bool adb = false, dev = false;
                if (ParseStateLine(line, adb, dev))
                {
                    StateCallback cb;
                    {
                        std::lock_guard lock(m_cbMutex);
                        cb = m_stateCallback;
                    }
                    if (cb) cb(adb, dev);
                }
            }
        };

        bool vmRunning = false;
        std::string targetIp;
        std::string activeIp;
        SOCKET sock = INVALID_SOCKET;
        std::string sockBuf;

        auto dropSocket = [&](bool resetCachedIp) {
            if (sock != INVALID_SOCKET)
            {
                WSAEventSelect(sock, sockEvent, 0);
                closesocket(sock);
                sock = INVALID_SOCKET;
                WSAResetEvent(sockEvent);
            }
            sockBuf.clear();
            activeIp.clear();
            if (resetCachedIp)
            {
                std::lock_guard lock(m_ipMutex);
                m_cachedIp.clear();
            }
            if (m_connected.load())
                notifyConn(false);
        };

        openwsa::shared::VmStatePacket pkt{};
        OVERLAPPED pipeOv{};
        bool readPending = false;
        bool pipeOpen = true;

        auto issuePipeRead = [&]() -> bool {
            while (pipeOpen && !readPending)
            {
                ResetEvent(pipeEvent);
                pipeOv = {};
                pipeOv.hEvent = pipeEvent;
                DWORD bytesRead = 0;
                if (ReadFile(pipe, &pkt, sizeof(pkt), &bytesRead, &pipeOv))
                {
                    if (bytesRead == sizeof(pkt) && IsValidPacket(pkt))
                    {
                        vmRunning = (pkt.running != 0);
                        targetIp = vmRunning ? ExtractPacketGuestIp(pkt) : std::string();
                        std::lock_guard lock(m_ipMutex);
                        m_cachedIp = targetIp;
                    }
                    continue;
                }
                if (GetLastError() == ERROR_IO_PENDING)
                {
                    readPending = true;
                    return true;
                }
                pipeOpen = false;
                return false;
            }
            return pipeOpen;
        };

        while (pipeOpen && !m_stop.load())
        {
            if (!issuePipeRead())
                break;

            if (!vmRunning && sock != INVALID_SOCKET)
                dropSocket(true);
            else if (vmRunning && !targetIp.empty() && sock != INVALID_SOCKET && activeIp != "127.0.0.1" && targetIp != activeIp)
                dropSocket(false);

            if (vmRunning && sock == INVALID_SOCKET)
            {
                std::string connectIp = "127.0.0.1";
                SOCKET s = ConnectTcpWithTimeout(connectIp, kLocalTunnelPort, 300);
#ifndef OPENWSA_A17_NATIVE
                if (s == INVALID_SOCKET && !targetIp.empty() && targetIp != "127.0.0.1")
                {
                    connectIp = targetIp;
                    s = ConnectTcpWithTimeout(connectIp, kTcpPort, 400);
                }
#endif
                if (s != INVALID_SOCKET)
                {
                    if (SendAll(s, "SUB\n") &&
                        WSAEventSelect(s, sockEvent, FD_READ | FD_CLOSE) == 0)
                    {
                        sock = s;
                        activeIp = connectIp;
                        sockBuf.clear();
                        {
                            std::lock_guard lock(m_ipMutex);
                            m_cachedIp = connectIp;
                        }
                        notifyConn(true);
                    }
                    else
                    {
                        closesocket(s);
                    }
                }
            }

            HANDLE waits[3] = { stopEvt, pipeEvent, sockEvent };
            const DWORD waitCount = (sock != INVALID_SOCKET) ? 3u : 2u;
            const DWORD timeoutMs = (vmRunning && sock == INVALID_SOCKET) ? 400u : INFINITE;
            const DWORD rc = WaitForMultipleObjects(waitCount, waits, FALSE, timeoutMs);
            if (rc == WAIT_OBJECT_0)
                break;

            if (rc == WAIT_OBJECT_0 + 1 && readPending)
            {
                DWORD bytesRead = 0;
                if (GetOverlappedResult(pipe, &pipeOv, &bytesRead, FALSE))
                {
                    readPending = false;
                    if (bytesRead == sizeof(pkt) && IsValidPacket(pkt))
                    {
                        vmRunning = (pkt.running != 0);
                        targetIp = vmRunning ? ExtractPacketGuestIp(pkt) : std::string();
                        std::lock_guard lock(m_ipMutex);
                        m_cachedIp = targetIp;
                    }
                }
                else
                {
                    readPending = false;
                    pipeOpen = false;
                    break;
                }
            }

            if (sock != INVALID_SOCKET && WaitForSingleObject(sockEvent, 0) == WAIT_OBJECT_0)
            {
                WSANETWORKEVENTS netEvents{};
                WSAEnumNetworkEvents(sock, sockEvent, &netEvents);

                char chunk[512]{};
                bool closeSock = false;
                while (true)
                {
                    int n = recv(sock, chunk, sizeof(chunk), 0);
                    if (n > 0)
                    {
                        sockBuf.append(chunk, static_cast<size_t>(n));
                        parseAndDispatchLines(sockBuf);
                    }
                    else if (n == 0)
                    {
                        closeSock = true;
                        break;
                    }
                    else
                    {
                        if (WSAGetLastError() != WSAEWOULDBLOCK)
                            closeSock = true;
                        break;
                    }
                }

                if (closeSock || (netEvents.lNetworkEvents & FD_CLOSE))
                {
                    dropSocket(false);
                    if (WaitForSingleObject(stopEvt, 500) == WAIT_OBJECT_0)
                        break;
                }
            }
        }

        if (readPending)
            CancelIoEx(pipe, &pipeOv);
        dropSocket(true);
        CloseHandle(pipeEvent);
        WSACloseEvent(sockEvent);
        CloseHandle(pipe);
    }

    void WsaBridgeClient::SubscriberThreadMain()
    {
        while (!m_stop.load())
        {
            if (!WaitForWsaServiceRunning())
                break;
            RunPipeSession();
        }
        m_connected = false;
    }

    bool WsaBridgeClient::QueryState(bool& outAdb, bool& outDev)
    {
        std::string line;
        return SendCommand("GET", line, 2000) && ParseStateLine(line, outAdb, outDev);
    }

    bool WsaBridgeClient::SetAdb(bool enabled)
    {
        std::string line;
        return SendCommand(enabled ? "SET ADB 1" : "SET ADB 0", line, 2500) && line.rfind("OK ", 0) == 0;
    }

    bool WsaBridgeClient::SetDev(bool enabled)
    {
        std::string line;
        return SendCommand(enabled ? "SET DEV 1" : "SET DEV 0", line, 2500) && line.rfind("OK ", 0) == 0;
    }

    bool WsaBridgeClient::NetFix(std::wstring& outResult)
    {
        std::string line;
        bool ok = SendCommand("NETFIX", line, 8000);
        outResult = Utf8ToWide(line);
        return ok && line.rfind("OK NETFIX", 0) == 0;
    }

    bool WsaBridgeClient::ListApps(bool includeIcons, std::vector<InstalledAppInfo>& outApps)
    {
        outApps.clear();
        std::string line;
        if (!SendCommand(includeIcons ? "APPS" : "APPS NOICON", line, 8000))
            return false;
        if (line.rfind("APPS_JSON ", 0) != 0)
            return false;

        try
        {
            JsonArray arr = JsonArray::Parse(winrt::to_hstring(line.substr(10)));
            for (uint32_t i = 0; i < arr.Size(); ++i)
            {
                auto obj = arr.GetObjectAt(i);
                InstalledAppInfo info{};
                info.packageName = obj.GetNamedString(L"pkg", L"").c_str();
                info.label = obj.GetNamedString(L"label", L"").c_str();
                info.version = obj.GetNamedString(L"ver", L"").c_str();
                info.sizeBytes = static_cast<uint64_t>(obj.GetNamedNumber(L"bytes", 0.0));
                info.isSystem = obj.GetNamedBoolean(L"system", false);
                info.iconBase64 = obj.GetNamedString(L"icon", L"").c_str();
                if (!info.packageName.empty())
                    outApps.push_back(std::move(info));
            }
            return true;
        }
        catch (...)
        {
            return false;
        }
    }

    bool WsaBridgeClient::ForceStopApp(std::wstring const& packageName)
    {
        std::string line;
        return SendCommand("STOP " + WideToUtf8(packageName), line, 4000) && line.rfind("OK ", 0) == 0;
    }

    bool WsaBridgeClient::OpenAppSettings(std::wstring const& packageName)
    {
        std::string line;
        return SendCommand("SETTINGS " + WideToUtf8(packageName), line, 4000) && line.rfind("OK ", 0) == 0;
    }

    bool WsaBridgeClient::LaunchApp(std::wstring const& packageName)
    {
        std::string line;
        return SendCommand("LAUNCH " + WideToUtf8(packageName), line, 4000) && line.rfind("OK ", 0) == 0;
    }

    bool WsaBridgeClient::SendSysUiCommand(std::string const& cmd, std::string& outLine, int timeoutMs)
    {
        std::string ip;
        if (!EnsureGuestIp(ip) || ip.empty() || ip == "127.0.0.1")
            return false;

        SOCKET s = ConnectTcpWithTimeout(ip, 58532, timeoutMs);
        if (s == INVALID_SOCKET)
            return false;

        std::string payload = cmd + "\nQUIT\n";
        bool ok = SendAll(s, payload) && ReadLineFromSocket(s, outLine);
        closesocket(s);
        return ok;
    }

    bool WsaBridgeClient::OpenDevSettings()
    {
        std::string line;
        if (SendSysUiCommand("OPEN_DEV_SETTINGS", line, 4000) && line.rfind("OK ", 0) == 0)
            return true;
        return SendCommand("DEV_SETTINGS", line, 4000) && line.rfind("OK ", 0) == 0;
    }
}
