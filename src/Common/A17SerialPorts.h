#pragma once
#include <Windows.h>
#include <objbase.h>
#include <cwctype>
#include <string>

namespace openwsa::common {
inline std::wstring BuildA17SerialPipeName(const GUID& vmId, bool isInput) {
    wchar_t guid[40]{};
    if (StringFromGUID2(vmId, guid, 40) != 39) return {};
    std::wstring id(guid + 1, 36);
    for (auto& ch : id) ch = static_cast<wchar_t>(towlower(ch));
    return std::wstring(L"\\\\.\\pipe\\") + L"OpenWsaA17-" + id + (isInput ? L"-input" : L"-control");
}
}
