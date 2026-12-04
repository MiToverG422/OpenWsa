#pragma once
#include <windows.h>
#include <filesystem>

namespace openwsa::guest {
inline bool UsesEmbeddedGsi(const std::filesystem::path& root) {
    std::error_code error;
    return std::filesystem::is_regular_file(root / L"Tools" / L"openwsa-embedded-gsi", error);
}

inline bool IsAndroid17Package() {
    wchar_t exe[32768]{};
    if (!GetModuleFileNameW(nullptr, exe, 32768)) return false;
    auto root = std::filesystem::path(exe).parent_path();
    if (_wcsicmp(root.filename().c_str(), L"OpenWsaSettings") == 0) root = root.parent_path();
    return UsesEmbeddedGsi(root);
}
}
