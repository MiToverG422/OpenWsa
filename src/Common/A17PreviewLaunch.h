#pragma once
#include <windows.h>
#include <shellapi.h>
#include <filesystem>
#include <system_error>

namespace openwsa::preview {
inline std::filesystem::path ClientPath() {
    wchar_t exe[32768]{};
    if (!GetModuleFileNameW(nullptr, exe, 32768)) return {};
    auto root = std::filesystem::path(exe).parent_path();
    std::error_code error;
    if (_wcsicmp(root.filename().c_str(), L"OpenWsaSettings") == 0) root = root.parent_path();
    if (!std::filesystem::is_regular_file(root / L"Tools" / L"A17" / L"preview.json", error)) return {};
    auto client = root / L"WsaClient" / L"WsaClient.exe";
    return std::filesystem::is_regular_file(client, error) ? client : std::filesystem::path{};
}

inline bool Launch() {
    auto client = ClientPath();
    return !client.empty() && reinterpret_cast<INT_PTR>(
        ShellExecuteW(nullptr, L"open", client.c_str(), L"--a17-preview", nullptr, SW_SHOWNORMAL)) > 32;
}
}
