#pragma once
#include <Windows.h>
#include <string>
#include <thread>

namespace openwsa::service {
class A17SerialPort {
public:
    A17SerialPort() = default;
    A17SerialPort(const A17SerialPort&) = delete;
    A17SerialPort& operator=(const A17SerialPort&) = delete;
    ~A17SerialPort();
    HRESULT Start(const GUID& vmId, HANDLE userToken, bool input);
    void Stop() noexcept;
    std::wstring vmPath;
private:
    void Run() noexcept;
    HANDLE host_ = INVALID_HANDLE_VALUE, vm_ = INVALID_HANDLE_VALUE;
    HANDLE stop_ = nullptr, broken_ = nullptr;
    std::thread worker_;
};
}
