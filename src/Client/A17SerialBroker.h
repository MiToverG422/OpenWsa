#pragma once

#include <WinSock2.h>
#include <Windows.h>
#include <atomic>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace openwsa::client {

class A17SerialBroker final {
public:
    ~A17SerialBroker();
    bool Start(std::wstring controlPipe, std::wstring inputPipe, uint16_t port);
    void Stop() noexcept;
    bool SendInput(const std::vector<uint8_t>& frame) noexcept;

private:
    void Run();
    SOCKET listener_ = INVALID_SOCKET;
    HANDLE stop_ = nullptr;
    std::thread worker_;
    std::wstring controlPipe_, inputPipe_;
    std::mutex inputMutex_;
    HANDLE input_ = INVALID_HANDLE_VALUE;
};

} // namespace openwsa::client
