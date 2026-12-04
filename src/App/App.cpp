#include "pch.h"
#include "../Common/OpenWsaI18n.h"
#ifdef max
#undef max
#endif
#ifdef min
#undef min
#endif
#include "../Common/OpenWsaBrandIcon.h"
#include "../Common/OpenWsaPackagePaths.h"
#include "../UI/Pages.h"
#include "../UI/DesktopWidgetWindow.h"
#include "../UI/UiTheme.h"
#include "../Backend/CompatWsaBackend.h"
#include "../Backend/SystemUiHostBridge.h"
#include "../Backend/WsaAppsStore.h"
#include "../Backend/WsaSettingsStore.h"

#include <commctrl.h>
#include <dwmapi.h>
#include <microsoft.ui.xaml.window.h>
#include <shobjidl.h>
#include <shellapi.h>
#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "dwmapi.lib")
#include <winrt/Microsoft.UI.Composition.SystemBackdrops.h>
#include <winrt/Microsoft.UI.Input.h>
#include <winrt/Microsoft.UI.Windowing.h>
#include <winrt/Microsoft.UI.Xaml.Controls.Primitives.h>
#include <winrt/Microsoft.UI.Xaml.Input.h>
#include <winrt/Microsoft.UI.Xaml.Media.Imaging.h>
#include <winrt/Microsoft.UI.Xaml.Shapes.h>
#include <winrt/Microsoft.UI.Xaml.XamlTypeInfo.h>
#include <winrt/Windows.Data.Json.h>
#include <winrt/Windows.Graphics.h>
#include <winrt/Windows.Security.Credentials.UI.h>
#include <winrt/Windows.Security.Cryptography.h>
#include <winrt/Windows.Storage.Streams.h>
#include <winrt/Windows.System.h>
#include <winrt/Windows.UI.ViewManagement.h>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <cwctype>
#include <fstream>
#include <functional>
#include <memory>
#include <string>
#include <thread>

using namespace winrt;
using namespace Microsoft::UI::Xaml;
using namespace Microsoft::UI::Xaml::Controls;
using namespace Microsoft::UI::Xaml::Markup;
using namespace Microsoft::UI::Xaml::Media;
using namespace OpenWsaSettings::UI;
using namespace OpenWsaSettings::Backend;

namespace
{
    std::wstring g_cmdLine;

    std::wstring UserProfilePathForUi()
    {
        wchar_t buffer[MAX_PATH]{};
        DWORD n = GetEnvironmentVariableW(L"USERPROFILE", buffer, MAX_PATH);
        return (n > 0 && n < MAX_PATH) ? std::wstring(buffer) : std::wstring(L"C:\\Users");
    }

    bool CopyTextToClipboard(std::wstring const& text)
    {
        if (!OpenClipboard(nullptr)) return false;
        EmptyClipboard();
        SIZE_T cb = (text.size() + 1) * sizeof(wchar_t);
        HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, cb);
        if (!hMem)
        {
            CloseClipboard();
            return false;
        }
        void* p = GlobalLock(hMem);
        if (!p)
        {
            GlobalFree(hMem);
            CloseClipboard();
            return false;
        }
        std::memcpy(p, text.c_str(), cb);
        GlobalUnlock(hMem);
        if (!SetClipboardData(CF_UNICODETEXT, hMem))
        {
            GlobalFree(hMem);
            CloseClipboard();
            return false;
        }
        CloseClipboard();
        return true;
    }

    std::wstring FormatMemorySizeLabel(uint64_t bytes)
    {
        const uint64_t mb = bytes / (1024ull * 1024ull);
        if (mb == 0) return L"";
        if (mb % 1024ull == 0)
        {
            return std::to_wstring(mb / 1024ull) + L" GB";
        }
        return std::to_wstring(mb) + L" MB";
    }

    bool PickFolderForWindow(Window const& window, std::wstring& outPath)
    {
        outPath.clear();
        HWND hwnd = nullptr;
        try
        {
            if (auto native = window.try_as<IWindowNative>())
                native->get_WindowHandle(&hwnd);
        }
        catch (...) {}

        winrt::com_ptr<IFileOpenDialog> dlg;
        HRESULT hr = CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
                                      IID_PPV_ARGS(dlg.put()));
        if (FAILED(hr) || !dlg) return false;

        DWORD opts = 0;
        if (SUCCEEDED(dlg->GetOptions(&opts)))
            dlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);

        if (FAILED(dlg->Show(hwnd))) return false;

        winrt::com_ptr<IShellItem> item;
        if (FAILED(dlg->GetResult(item.put())) || !item) return false;

        PWSTR pszPath = nullptr;
        if (FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &pszPath)) || !pszPath) return false;
        outPath = pszPath;
        CoTaskMemFree(pszPath);
        return !outPath.empty();
    }

    std::wstring WsaDiagnosticsFolderPath()
    {
        auto base = openwsa::common::ResolvePackageRootDataDir() / L"LocalState";
        auto diag = base / L"diagnostics";
        if (std::filesystem::exists(diag)) return diag.wstring();
        return base.wstring();
    }

    std::filesystem::path WidgetConfigJsonPath()
    {
        wchar_t localAppData[MAX_PATH]{};
        DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", localAppData, MAX_PATH);
        if (n == 0 || n >= MAX_PATH) return {};
        return std::filesystem::path(localAppData) / L"OpenWsa" / L"widget_config.json";
    }

    std::filesystem::path TabOrderJsonPath()
    {
        wchar_t localAppData[MAX_PATH]{};
        DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", localAppData, MAX_PATH);
        if (n == 0 || n >= MAX_PATH) return {};
        return std::filesystem::path(localAppData) / L"OpenWsa" / L"tab_order.json";
    }

    std::filesystem::path TabLayoutJsonPath()
    {
        wchar_t localAppData[MAX_PATH]{};
        DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", localAppData, MAX_PATH);
        if (n == 0 || n >= MAX_PATH) return {};
        return std::filesystem::path(localAppData) / L"OpenWsa" / L"tab_layout.json";
    }

    struct TabLayout
    {
        std::vector<std::wstring> topTabs;
        std::vector<std::wstring> dockedTabs;
    };

    TabLayout LoadSavedTabLayout()
    {
        const std::vector<std::wstring> validAll{ L"home", L"apps", L"widget", L"system", L"advanced", L"about" };
        const std::vector<std::wstring> defaultTop{ L"home", L"widget", L"system", L"advanced", L"about" };
        const std::vector<std::wstring> defaultDocked{ L"apps" };

        TabLayout layout{};
        auto contains = [](std::vector<std::wstring> const& vec, std::wstring const& val)
        {
            return std::find(vec.begin(), vec.end(), val) != vec.end();
        };

        auto lp = TabLayoutJsonPath();
        bool loadedNew = false;
        if (!lp.empty() && std::filesystem::exists(lp))
        {
            try
            {
                std::ifstream in(lp, std::ios::binary);
                std::string raw((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
                if (!raw.empty() && raw[0] != '\0')
                {
                    auto obj = winrt::Windows::Data::Json::JsonObject::Parse(winrt::to_hstring(raw));
                    if (obj.HasKey(L"topTabs"))
                    {
                        auto arr = obj.GetNamedArray(L"topTabs");
                        for (uint32_t i = 0; i < arr.Size(); ++i)
                        {
                            std::wstring id{ arr.GetStringAt(i).c_str() };
                            if (contains(validAll, id) && !contains(layout.topTabs, id))
                                layout.topTabs.push_back(std::move(id));
                        }
                    }
                    if (obj.HasKey(L"dockedTabs"))
                    {
                        auto arr = obj.GetNamedArray(L"dockedTabs");
                        for (uint32_t i = 0; i < arr.Size(); ++i)
                        {
                            std::wstring id{ arr.GetStringAt(i).c_str() };
                            if (id != L"home" && contains(validAll, id) &&
                                !contains(layout.topTabs, id) && !contains(layout.dockedTabs, id))
                            {
                                layout.dockedTabs.push_back(std::move(id));
                            }
                        }
                    }
                    loadedNew = true;
                }
            }
            catch (...) {}
        }

        if (!loadedNew)
        {
            // Backwards-compatible import from legacy tab_order.json
            auto op = TabOrderJsonPath();
            if (!op.empty() && std::filesystem::exists(op))
            {
                try
                {
                    std::ifstream in(op, std::ios::binary);
                    std::string raw((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
                    if (!raw.empty() && raw[0] != '\0')
                    {
                        auto arr = winrt::Windows::Data::Json::JsonArray::Parse(winrt::to_hstring(raw));
                        for (uint32_t i = 0; i < arr.Size(); ++i)
                        {
                            std::wstring id{ arr.GetStringAt(i).c_str() };
                            if (contains(defaultTop, id) && !contains(layout.topTabs, id))
                                layout.topTabs.push_back(std::move(id));
                        }
                    }
                }
                catch (...) {}
            }
            for (auto const& d : defaultDocked)
                if (!contains(layout.topTabs, d) && !contains(layout.dockedTabs, d))
                    layout.dockedTabs.push_back(d);
        }

        // Invariant: "home" is permanently in topTabs; every other valid page exists in exactly one list
        if (!contains(layout.topTabs, L"home"))
            layout.topTabs.insert(layout.topTabs.begin(), L"home");
        for (auto const& d : defaultTop)
        {
            if (!contains(layout.topTabs, d) && !contains(layout.dockedTabs, d))
                layout.topTabs.push_back(d);
        }
        if (!contains(layout.topTabs, L"apps") && !contains(layout.dockedTabs, L"apps"))
            layout.dockedTabs.push_back(L"apps");
        return layout;
    }

    void SaveTabLayout(TabLayout const& layout)
    {
        auto p = TabLayoutJsonPath();
        if (p.empty()) return;
        try
        {
            std::error_code ec;
            std::filesystem::create_directories(p.parent_path(), ec);
            winrt::Windows::Data::Json::JsonObject obj;
            winrt::Windows::Data::Json::JsonArray topArr;
            for (auto const& id : layout.topTabs)
                topArr.Append(winrt::Windows::Data::Json::JsonValue::CreateStringValue(winrt::hstring{ id }));
            winrt::Windows::Data::Json::JsonArray dockedArr;
            for (auto const& id : layout.dockedTabs)
                dockedArr.Append(winrt::Windows::Data::Json::JsonValue::CreateStringValue(winrt::hstring{ id }));
            obj.SetNamedValue(L"topTabs", topArr);
            obj.SetNamedValue(L"dockedTabs", dockedArr);

            std::string text = winrt::to_string(obj.Stringify());
            auto tmp = p;
            tmp += L".tmp";
            HANDLE hFile = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (hFile != INVALID_HANDLE_VALUE)
            {
                DWORD wr = 0;
                BOOL okW = WriteFile(hFile, text.data(), static_cast<DWORD>(text.size()), &wr, nullptr) && wr == text.size();
                if (okW) FlushFileBuffers(hFile);
                CloseHandle(hFile);
                if (okW)
                    MoveFileExW(tmp.c_str(), p.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
                else
                    DeleteFileW(tmp.c_str());
            }
        }
        catch (...) {}
    }

    WidgetConfig LoadWidgetConfig(WsaSettingsStore& store)
    {
        WidgetConfig cfg{};
        // 1) Primary: atomic local JSON (works identically in MSIX & unpackaged launches)
        auto jsonPath = WidgetConfigJsonPath();
        if (!jsonPath.empty() && std::filesystem::exists(jsonPath))
        {
            try
            {
                std::ifstream in(jsonPath, std::ios::binary);
                std::string raw((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
                if (raw.size() >= 3 &&
                    static_cast<unsigned char>(raw[0]) == 0xEF &&
                    static_cast<unsigned char>(raw[1]) == 0xBB &&
                    static_cast<unsigned char>(raw[2]) == 0xBF)
                {
                    raw.erase(0, 3);
                }
                if (!raw.empty() && raw[0] != '\0')
                {
                    auto obj = winrt::Windows::Data::Json::JsonObject::Parse(winrt::to_hstring(raw));
                    cfg.enabled = obj.GetNamedBoolean(L"enabled", false);
                    cfg.mode = static_cast<WidgetMode>(std::clamp<int32_t>(static_cast<int32_t>(obj.GetNamedNumber(L"mode", 0)), 0, 1));
                    int32_t rawBd = static_cast<int32_t>(obj.GetNamedNumber(L"backdrop", 0));
                    cfg.backdrop = WidgetBackdrop::Acrylic;
                    cfg.blurLevel = (rawBd == 3)
                        ? 0
                        : std::clamp<int32_t>(static_cast<int32_t>(obj.GetNamedNumber(L"blurLevel", 65)), 0, 100);
                    cfg.cols = std::clamp<int32_t>(static_cast<int32_t>(obj.GetNamedNumber(L"cols", 3)), 2, 64);
                    cfg.rows = std::clamp<int32_t>(static_cast<int32_t>(obj.GetNamedNumber(L"rows", 3)), 2, 40);
                    cfg.iconSize = WidgetIconSize::Medium;
                    cfg.alwaysOnTop = false;
                    cfg.posX = static_cast<int32_t>(obj.GetNamedNumber(L"posX", -99999));
                    cfg.posY = static_cast<int32_t>(obj.GetNamedNumber(L"posY", -99999));
                    cfg.orbSide = std::clamp<int32_t>(static_cast<int32_t>(obj.GetNamedNumber(L"orbSide", 0)), 0, 1);
                    cfg.orbY = static_cast<int32_t>(obj.GetNamedNumber(L"orbY", -1));
                    return cfg;
                }
            }
            catch (...) {}
        }

        // 2) Fallback: WsaSettingsStore LocalSettings
        if (!store.IsOpen()) store.Open();
        if (!store.IsOpen()) return cfg;
        cfg.enabled = store.GetBool(WsaSettingsStore::KeyDesktopWidgetEnabled, false);
        cfg.mode = static_cast<WidgetMode>(std::clamp(store.GetInt32(WsaSettingsStore::KeyDesktopWidgetMode, 0), 0, 1));
        int32_t rawBd = store.GetInt32(WsaSettingsStore::KeyDesktopWidgetBackdrop, 0);
        cfg.backdrop = (rawBd == 3 || rawBd == 1) ? WidgetBackdrop::PureTransparent : WidgetBackdrop::Acrylic;
        cfg.cols = std::clamp(store.GetInt32(WsaSettingsStore::KeyDesktopWidgetCols, 3), 2, 64);
        cfg.rows = std::clamp(store.GetInt32(WsaSettingsStore::KeyDesktopWidgetRows, 3), 2, 40);
        cfg.iconSize = WidgetIconSize::Medium;
        cfg.alwaysOnTop = false;
        cfg.posX = store.GetInt32(WsaSettingsStore::KeyDesktopWidgetPosX, -99999);
        cfg.posY = store.GetInt32(WsaSettingsStore::KeyDesktopWidgetPosY, -99999);
        cfg.orbSide = std::clamp(store.GetInt32(WsaSettingsStore::KeyDesktopWidgetOrbSide, 0), 0, 1);
        cfg.orbY = store.GetInt32(WsaSettingsStore::KeyDesktopWidgetOrbY, -1);
        return cfg;
    }

    void SaveWidgetConfig(WsaSettingsStore& store, WidgetConfig const& cfg)
    {
        // 1) Atomic local JSON save
        auto jsonPath = WidgetConfigJsonPath();
        if (!jsonPath.empty())
        {
            try
            {
                std::error_code ec;
                std::filesystem::create_directories(jsonPath.parent_path(), ec);
                winrt::Windows::Data::Json::JsonObject obj;
                obj.SetNamedValue(L"enabled", winrt::Windows::Data::Json::JsonValue::CreateBooleanValue(cfg.enabled));
                obj.SetNamedValue(L"mode", winrt::Windows::Data::Json::JsonValue::CreateNumberValue(static_cast<double>(cfg.mode)));
                obj.SetNamedValue(L"backdrop", winrt::Windows::Data::Json::JsonValue::CreateNumberValue(static_cast<double>(cfg.backdrop)));
                obj.SetNamedValue(L"blurLevel", winrt::Windows::Data::Json::JsonValue::CreateNumberValue(cfg.blurLevel));
                obj.SetNamedValue(L"cols", winrt::Windows::Data::Json::JsonValue::CreateNumberValue(cfg.cols));
                obj.SetNamedValue(L"rows", winrt::Windows::Data::Json::JsonValue::CreateNumberValue(cfg.rows));
                obj.SetNamedValue(L"iconSize", winrt::Windows::Data::Json::JsonValue::CreateNumberValue(static_cast<double>(cfg.iconSize)));
                obj.SetNamedValue(L"alwaysOnTop", winrt::Windows::Data::Json::JsonValue::CreateBooleanValue(cfg.alwaysOnTop));
                obj.SetNamedValue(L"posX", winrt::Windows::Data::Json::JsonValue::CreateNumberValue(cfg.posX));
                obj.SetNamedValue(L"posY", winrt::Windows::Data::Json::JsonValue::CreateNumberValue(cfg.posY));
                obj.SetNamedValue(L"orbSide", winrt::Windows::Data::Json::JsonValue::CreateNumberValue(cfg.orbSide));
                obj.SetNamedValue(L"orbY", winrt::Windows::Data::Json::JsonValue::CreateNumberValue(cfg.orbY));

                auto tmp = jsonPath;
                tmp += L".tmp";
                std::string text = winrt::to_string(obj.Stringify());
                HANDLE hFile = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
                if (hFile != INVALID_HANDLE_VALUE)
                {
                    DWORD written = 0;
                    BOOL okW = WriteFile(hFile, text.data(), static_cast<DWORD>(text.size()), &written, nullptr) && written == text.size();
                    if (okW) FlushFileBuffers(hFile);
                    CloseHandle(hFile);
                    if (okW)
                        MoveFileExW(tmp.c_str(), jsonPath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
                    else
                        DeleteFileW(tmp.c_str());
                }
            }
            catch (...) {}
        }

        // 2) Mirror into LocalSettings if open
        if (!store.IsOpen()) store.Open();
        if (!store.IsOpen()) return;
        store.SetBool(WsaSettingsStore::KeyDesktopWidgetEnabled, cfg.enabled);
        store.SetInt32(WsaSettingsStore::KeyDesktopWidgetMode, static_cast<int32_t>(cfg.mode));
        store.SetInt32(WsaSettingsStore::KeyDesktopWidgetBackdrop, static_cast<int32_t>(cfg.backdrop));
        store.SetInt32(WsaSettingsStore::KeyDesktopWidgetCols, cfg.cols);
        store.SetInt32(WsaSettingsStore::KeyDesktopWidgetRows, cfg.rows);
        store.SetInt32(WsaSettingsStore::KeyDesktopWidgetIconSize, static_cast<int32_t>(cfg.iconSize));
        store.SetBool(WsaSettingsStore::KeyDesktopWidgetTopMost, cfg.alwaysOnTop);
        store.SetInt32(WsaSettingsStore::KeyDesktopWidgetPosX, cfg.posX);
        store.SetInt32(WsaSettingsStore::KeyDesktopWidgetPosY, cfg.posY);
        store.SetInt32(WsaSettingsStore::KeyDesktopWidgetOrbSide, cfg.orbSide);
        store.SetInt32(WsaSettingsStore::KeyDesktopWidgetOrbY, cfg.orbY);
    }

    std::wstring FormatWidgetSummary(WidgetConfig const& cfg)
    {
        if (!cfg.enabled) return openwsa::i18n::Tr(L"关");
        std::wstring modeLabel = (cfg.mode == WidgetMode::FloatingOrb) ? openwsa::i18n::Tr(L"悬浮球") : openwsa::i18n::Tr(L"应用框");
        return modeLabel + L" · " + std::to_wstring(cfg.cols) + L"×" + std::to_wstring(cfg.rows);
    }

    constexpr wchar_t const* kWidgetRunKeyPath = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
    constexpr wchar_t const* kWidgetRunValueName = L"OpenWsaDesktopWidget";

    bool IsWidgetAutoStartEnabled()
    {
        HKEY hKey = nullptr;
        if (RegOpenKeyExW(HKEY_CURRENT_USER, kWidgetRunKeyPath, 0, KEY_QUERY_VALUE, &hKey) != ERROR_SUCCESS)
            return false;
        DWORD type = 0;
        DWORD cb = 0;
        bool exists = (RegQueryValueExW(hKey, kWidgetRunValueName, nullptr, &type, nullptr, &cb) == ERROR_SUCCESS) &&
                      (type == REG_SZ || type == REG_EXPAND_SZ) && cb > sizeof(wchar_t);
        RegCloseKey(hKey);
        return exists;
    }

    bool SetWidgetAutoStartEnabled(bool enable)
    {
        HKEY hKey = nullptr;
        if (RegCreateKeyExW(HKEY_CURRENT_USER, kWidgetRunKeyPath, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &hKey, nullptr) != ERROR_SUCCESS)
            return false;

        bool ok = false;
        if (enable)
        {
            wchar_t exePath[MAX_PATH]{};
            DWORD n = GetModuleFileNameW(nullptr, exePath, MAX_PATH);
            std::wstring cmd = (n > 0 && n < MAX_PATH)
                ? (L"\"" + std::wstring(exePath) + L"\" --widget-only")
                : L"\"D:\\WSABuilds\\WSA\\OpenWsaSettings\\OpenWsaSettings.exe\" --widget-only";
            ok = (RegSetValueExW(hKey, kWidgetRunValueName, 0, REG_SZ,
                                 reinterpret_cast<BYTE const*>(cmd.c_str()),
                                 static_cast<DWORD>((cmd.size() + 1) * sizeof(wchar_t))) == ERROR_SUCCESS);
        }
        else
        {
            LSTATUS st = RegDeleteValueW(hKey, kWidgetRunValueName);
            ok = (st == ERROR_SUCCESS || st == ERROR_FILE_NOT_FOUND);
        }
        RegCloseKey(hKey);
        return ok;
    }

    constexpr UINT kWmTrayIcon = WM_APP + 0x51;
    constexpr UINT kWmShowExistingMain = WM_APP + 0x52;
    constexpr wchar_t const* kSingleInstanceMutexName = L"Local\\OpenWsaSettings_SingleInstance_v1";
    constexpr wchar_t const* kSingleInstanceIpcClass = L"OpenWsaSettingsIpcHostWnd";
    constexpr UINT_PTR kMainTraySubclassId = 0x4F575342u;
    constexpr UINT kTrayCmdOpen = 1001;
    constexpr UINT kTrayCmdToggleWidget = 1002;
    constexpr UINT kTrayCmdExit = 1003;

    HANDLE g_singleInstanceMutex = nullptr;

    struct MainTrayContext
    {
        HWND hwnd{ nullptr };
        HWND ipcHwnd{ nullptr };
        HICON hIcon{ nullptr };
        HICON hWinSmall{ nullptr };
        HICON hWinBig{ nullptr };
        COLORREF lastIconAccent{ 0xFFFFFFFFu };
        bool iconAdded{ false };
        int topTabCount{ 5 };
        std::function<void()> onOpen;
        std::function<void()> onToggleWidget;
        std::function<void()> onExit;
        std::function<void()> onThemeChanged;

        void UpdateDynamicBrandIcons(COLORREF accentRgb)
        {
            if (lastIconAccent == accentRgb && hWinBig != nullptr && hWinSmall != nullptr && hIcon != nullptr)
                return;
            lastIconAccent = accentRgb;

            UINT dpi = 96;
            if (hwnd)
            {
                UINT d = GetDpiForWindow(hwnd);
                if (d > 0) dpi = d;
            }
            const int smSize = GetSystemMetricsForDpi(SM_CXSMICON, dpi);
            const int bgSize = GetSystemMetricsForDpi(SM_CXICON, dpi);

            if (HICON newTray = openwsa::brand::CreateBrandHIcon(smSize, accentRgb))
            {
                HICON oldTray = hIcon;
                hIcon = newTray;
                if (iconAdded && hwnd)
                {
                    NOTIFYICONDATAW nid{};
                    nid.cbSize = sizeof(nid);
                    nid.hWnd = hwnd;
                    nid.uID = 1;
                    nid.uFlags = NIF_ICON;
                    nid.hIcon = hIcon;
                    Shell_NotifyIconW(NIM_MODIFY, &nid);
                }
                if (oldTray) DestroyIcon(oldTray);
            }

            if (hwnd)
            {
                if (HICON newSmall = openwsa::brand::CreateBrandHIcon(smSize, accentRgb))
                {
                    SendMessageW(hwnd, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(newSmall));
                    if (hWinSmall) DestroyIcon(hWinSmall);
                    hWinSmall = newSmall;
                }
                if (HICON newBig = openwsa::brand::CreateBrandHIcon(bgSize, accentRgb))
                {
                    SendMessageW(hwnd, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(newBig));
                    if (hWinBig) DestroyIcon(hWinBig);
                    hWinBig = newBig;
                }
            }
        }

        void DestroyOwnedIcons()
        {
            if (hIcon) { DestroyIcon(hIcon); hIcon = nullptr; }
            if (hWinSmall) { DestroyIcon(hWinSmall); hWinSmall = nullptr; }
            if (hWinBig) { DestroyIcon(hWinBig); hWinBig = nullptr; }
            lastIconAccent = 0xFFFFFFFFu;
        }

        void EnsureTrayIcon()
        {
            if (iconAdded || !hwnd) return;
            if (!hIcon)
            {
                const COLORREF acc = (lastIconAccent != 0xFFFFFFFFu)
                    ? lastIconAccent
                    : openwsa::brand::QueryWindowsAccentColor();
                UINT dpi = hwnd ? GetDpiForWindow(hwnd) : 96;
                if (dpi == 0) dpi = 96;
                hIcon = openwsa::brand::CreateBrandHIcon(GetSystemMetricsForDpi(SM_CXSMICON, dpi), acc);
                if (!hIcon) hIcon = LoadIconW(nullptr, IDI_APPLICATION);
            }
            NOTIFYICONDATAW nid{};
            nid.cbSize = sizeof(nid);
            nid.hWnd = hwnd;
            nid.uID = 1;
            nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
            nid.uCallbackMessage = kWmTrayIcon;
            nid.hIcon = hIcon;
            wcscpy_s(nid.szTip, L"OpenWsa");
            if (Shell_NotifyIconW(NIM_ADD, &nid))
                iconAdded = true;
        }

        void RemoveTrayIcon()
        {
            if (iconAdded && hwnd)
            {
                NOTIFYICONDATAW nid{};
                nid.cbSize = sizeof(nid);
                nid.hWnd = hwnd;
                nid.uID = 1;
                Shell_NotifyIconW(NIM_DELETE, &nid);
                iconAdded = false;
            }
        }

        void DestroyIpcHost()
        {
            if (ipcHwnd)
            {
                DestroyWindow(ipcHwnd);
                ipcHwnd = nullptr;
            }
        }
    };

    LRESULT CALLBACK SingleInstanceIpcWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
    {
        if (msg == WM_NCCREATE)
        {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
            return TRUE;
        }
        if (msg == kWmShowExistingMain)
        {
            auto* ctx = reinterpret_cast<MainTrayContext*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
            if (ctx && ctx->onOpen && wParam != 0)
                ctx->onOpen();
            return 0;
        }
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    HWND CreateSingleInstanceIpcHost(MainTrayContext* ctx)
    {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = SingleInstanceIpcWndProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = kSingleInstanceIpcClass;
        RegisterClassExW(&wc);
        return CreateWindowExW(
            0, kSingleInstanceIpcClass, L"", 0,
            0, 0, 0, 0, HWND_MESSAGE, nullptr, GetModuleHandleW(nullptr), ctx);
    }

    LRESULT CALLBACK MainTraySubclassProc(
        HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam,
        UINT_PTR uIdSubclass, DWORD_PTR dwRefData)
    {
        if (uIdSubclass == kMainTraySubclassId && msg == WM_GETMINMAXINFO)
        {
            auto* mmi = reinterpret_cast<MINMAXINFO*>(lParam);
            if (mmi)
            {
                double scale = 1.0;
                UINT dpi = GetDpiForWindow(hwnd);
                if (dpi > 0) scale = static_cast<double>(dpi) / 96.0;
                int nTabs = 5;
                if (dwRefData != 0)
                {
                    auto* ctx = reinterpret_cast<MainTrayContext*>(dwRefData);
                    if (ctx && ctx->topTabCount >= 1 && ctx->topTabCount <= 6)
                        nTabs = ctx->topTabCount;
                }
                // Dynamic DPI-aware minimum bounds based on current top tab count:
                //  - Guarantees EVERY remaining top tab is >= 80px wide so 4-char "高级设置" never clips when expanded!
                //  - Guarantees 50% dead-center Search Pill & docked sub-box stay crisp!
                const double minW = (std::max)(500.0, static_cast<double>(nTabs) * 80.0 + 210.0);
                mmi->ptMinTrackSize.x = static_cast<LONG>(std::lround(minW * scale));
                mmi->ptMinTrackSize.y = static_cast<LONG>(std::lround(520.0 * scale));
            }
            return 0;
        }
        if (uIdSubclass == kMainTraySubclassId && dwRefData != 0 && msg == WM_ENDSESSION && wParam)
        {
            auto* ctx = reinterpret_cast<MainTrayContext*>(dwRefData);
            if (ctx && ctx->onExit) ctx->onExit();
            return 0;
        }
        if (uIdSubclass == kMainTraySubclassId && dwRefData != 0 &&
            (msg == WM_DWMCOLORIZATIONCOLORCHANGED ||
             (msg == WM_SETTINGCHANGE && (!lParam || _wcsicmp(reinterpret_cast<wchar_t const*>(lParam), L"ImmersiveColorSet") == 0))))
        {
            auto* ctx = reinterpret_cast<MainTrayContext*>(dwRefData);
            if (ctx && ctx->onThemeChanged) ctx->onThemeChanged();
        }
        if (uIdSubclass == kMainTraySubclassId && dwRefData != 0 && msg == kWmTrayIcon)
        {
            auto* ctx = reinterpret_cast<MainTrayContext*>(dwRefData);
            if (lParam == WM_LBUTTONUP || lParam == WM_LBUTTONDBLCLK)
            {
                if (ctx->onOpen) ctx->onOpen();
                return 0;
            }
            if (lParam == WM_RBUTTONUP)
            {
                HMENU menu = CreatePopupMenu();
                if (menu)
                {
                    AppendMenuW(menu, MF_STRING, kTrayCmdOpen, openwsa::i18n::Tr(L"打开 OpenWsa"));
                    AppendMenuW(menu, MF_STRING, kTrayCmdToggleWidget, openwsa::i18n::Tr(L"显示 / 隐藏桌面小组件"));
                    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
                    AppendMenuW(menu, MF_STRING, kTrayCmdExit, openwsa::i18n::Tr(L"退出 OpenWsa"));
                    POINT pt{};
                    GetCursorPos(&pt);
                    SetForegroundWindow(hwnd);
                    UINT cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON, pt.x, pt.y, 0, hwnd, nullptr);
                    DestroyMenu(menu);
                    if (cmd == kTrayCmdOpen && ctx->onOpen) ctx->onOpen();
                    else if (cmd == kTrayCmdToggleWidget && ctx->onToggleWidget) ctx->onToggleWidget();
                    else if (cmd == kTrayCmdExit && ctx->onExit) ctx->onExit();
                }
                return 0;
            }
        }
        return DefSubclassProc(hwnd, msg, wParam, lParam);
    }

    wchar_t const* VmStateName(OpenWsaSettings::Backend::VmState state)
    {
        using OpenWsaSettings::Backend::VmState;
        switch (state)
        {
        case VmState::Stopped: return L"Stopped";
        case VmState::Starting: return L"Starting";
        case VmState::Running: return L"Running";
        case VmState::Stopping: return L"Stopping";
        default: return L"Unknown";
        }
    }

    int RunBackendProbe(std::wstring const& cmdLine)
    {
        using namespace OpenWsaSettings::Backend;

        std::wstring text;
        auto line = [&](std::wstring const& value)
        {
            text += value;
            text += L"\r\n";
        };

        auto backend = CreateCompatWsaBackend();
        if (!backend)
        {
            line(L"ERROR: CreateCompatWsaBackend returned null");
        }
        else
        {
            line(std::wstring(L"vmState=") + VmStateName(backend->GetVmState()));
            line(std::wstring(L"developerMode=") + (backend->GetDeveloperMode() ? L"true" : L"false"));
            line(std::wstring(L"adbEnabled=") + (backend->GetAdbEnabled() ? L"true" : L"false"));

            auto options = backend->GetAdvancedOptions();
            line(L"lifeCycle=" + std::to_wstring(static_cast<int>(options.lifeCycle)));
            line(L"memoryAllocationBytes=" + std::to_wstring(options.memoryAllocationBytes));
            line(L"graphicsPreference=" + std::to_wstring(static_cast<int>(options.graphics)));
            line(L"gpuName=" + options.gpuName);
            line(L"windowFocus=" + std::to_wstring(static_cast<int>(options.windowFocus)));
            line(L"userFolderSharing=" + std::wstring(options.userFolderSharing ? L"true" : L"false"));
            line(L"customUserFolder=" + options.customUserFolder);
            line(L"packageVerification=" + std::wstring(options.packageVerification ? L"true" : L"false"));
            line(L"vulkanDriver=" + std::to_wstring(static_cast<int>(options.vulkan)));
            line(L"localNetworkAccess=" + std::wstring(options.localNetworkAccess ? L"true" : L"false"));
            line(L"bluetoothBridge=" + std::wstring(options.bluetoothBridge ? L"true" : L"false"));
            line(L"mirrorHostWifi=" + std::wstring(options.mirrorHostWifi ? L"true" : L"false"));
            line(L"bidirectionalLanBridge=" + std::wstring(options.bidirectionalLanBridge ? L"true" : L"false"));
            line(L"optionalDiagnosticData=" + std::wstring(options.optionalDiagnosticData ? L"true" : L"false"));
            line(L"screenReader=" + std::wstring(options.screenReader ? L"true" : L"false"));

            bool offlineBridgeOk = false;
            auto offlineApps = backend->GetInstalledApps(false, &offlineBridgeOk);
            line(L"apps.bridgeOk=" + std::wstring(offlineBridgeOk ? L"true" : L"false"));
            line(L"apps.count=" + std::to_wstring(offlineApps.size()));
            for (auto const& a : offlineApps)
            {
                line(L"app=" + a.packageName + L" | label=" + a.label +
                     L" | hasIcon=" + (a.iconBase64.empty() ? L"0" : L"1"));
            }

            for (auto const& adapter : backend->GetGraphicsAdapters())
            {
                line(L"gpu=" + adapter.name +
                     L" dedicated=" + std::to_wstring(adapter.dedicatedVideoMemory) +
                     (adapter.isSoftware ? L" software=true" : L" software=false"));
            }
            {
                auto [hpGpu, psGpu] = backend->GetPreferredGpuNames();
                line(L"preferredHighPerfGpu=" + hpGpu);
                line(L"preferredPowerSavingGpu=" + psGpu);
            }

            if (cmdLine.find(L"--backend-graphics-specific") != std::wstring::npos)
            {
                auto fixed = backend->GetAdvancedOptions();
                fixed.graphics = GraphicsPreference::SpecificGpu;
                for (auto const& gpu : backend->GetGraphicsAdapters())
                {
                    if (!gpu.isSoftware)
                    {
                        fixed.gpuName = gpu.name;
                        break;
                    }
                }
                backend->SetAdvancedOptions(fixed).get();
                line(L"setGraphicsSpecific=true");
                line(L"setGraphicsSpecific.readback=" + std::to_wstring(static_cast<int>(backend->GetAdvancedOptions().graphics)));
                line(L"setGraphicsSpecific.gpu=" + backend->GetAdvancedOptions().gpuName);
            }

            if (cmdLine.find(L"--backend-test-write") != std::wstring::npos)
            {
                auto original = options;
                auto test = original;
                test.lifeCycle = VmLifeCycleMode::Continuous;
                test.memoryAllocationBytes = 6ull * 1024ull * 1024ull * 1024ull;
                test.graphics = GraphicsPreference::PowerSaving;
                test.windowFocus = WindowFocusMode::Independent;
                test.userFolderSharing = true;
                wchar_t profile[MAX_PATH]{};
                if (GetEnvironmentVariableW(L"USERPROFILE", profile, MAX_PATH) > 0)
                {
                    test.customUserFolder = std::wstring(profile) + L"\\Documents";
                }
                test.packageVerification = false;
                test.vulkan = VulkanDriver::D3D12;
                test.localNetworkAccess = true;

                backend->SetAdvancedOptions(test).get();
                auto readback = backend->GetAdvancedOptions();
                line(L"writeTest.lifeCycle=" + std::to_wstring(static_cast<int>(readback.lifeCycle)));
                line(L"writeTest.memoryAllocationBytes=" + std::to_wstring(readback.memoryAllocationBytes));
                line(L"writeTest.graphicsPreference=" + std::to_wstring(static_cast<int>(readback.graphics)));
                line(L"writeTest.windowFocus=" + std::to_wstring(static_cast<int>(readback.windowFocus)));
                line(L"writeTest.userFolderSharing=" + std::wstring(readback.userFolderSharing ? L"true" : L"false"));
                line(L"writeTest.customUserFolder=" + readback.customUserFolder);
                line(L"writeTest.packageVerification=" + std::wstring(readback.packageVerification ? L"true" : L"false"));
                line(L"writeTest.vulkanDriver=" + std::to_wstring(static_cast<int>(readback.vulkan)));
                line(L"writeTest.localNetworkAccess=" + std::wstring(readback.localNetworkAccess ? L"true" : L"false"));

                backend->SetAdvancedOptions(original).get();
                auto restored = backend->GetAdvancedOptions();
                const bool ok =
                    restored.lifeCycle == original.lifeCycle &&
                    restored.memoryAllocationBytes == original.memoryAllocationBytes &&
                    restored.graphics == original.graphics &&
                    restored.windowFocus == original.windowFocus &&
                    restored.userFolderSharing == original.userFolderSharing &&
                    restored.customUserFolder == original.customUserFolder &&
                    restored.packageVerification == original.packageVerification &&
                    restored.vulkan == original.vulkan &&
                    restored.localNetworkAccess == original.localNetworkAccess;
                line(std::wstring(L"writeTest.restored=") + (ok ? L"true" : L"false"));
                line(L"writeTest.restored.lifeCycle=" + std::to_wstring(static_cast<int>(restored.lifeCycle)));
                line(L"writeTest.restored.memoryAllocationBytes=" + std::to_wstring(restored.memoryAllocationBytes));
                line(L"writeTest.restored.graphicsPreference=" + std::to_wstring(static_cast<int>(restored.graphics)));
                line(L"writeTest.restored.customUserFolder=" + restored.customUserFolder);
                line(L"writeTest.restored.packageVerification=" + std::wstring(restored.packageVerification ? L"true" : L"false"));
            }

            if (cmdLine.find(L"--backend-apps") != std::wstring::npos)
            {
                bool bridgeOk = false;
                auto apps = backend->GetInstalledApps(false, &bridgeOk);
                line(std::wstring(L"bridgeOk=") + (bridgeOk ? L"true" : L"false"));
                line(L"appsCount=" + std::to_wstring(apps.size()));
                for (auto const& a : apps)
                {
                    line(L"app=" + a.label + L" | pkg=" + a.packageName + L" | ver=" + a.version +
                         L" | bytes=" + std::to_wstring(a.sizeBytes) +
                         L" | iconLen=" + std::to_wstring(a.iconBase64.size()));
                }
            }

            if (cmdLine.find(L"--backend-start") != std::wstring::npos)
            {
                backend->StartVm().get();
                line(std::wstring(L"afterStart=") + VmStateName(backend->GetVmState()));
            }
            if (cmdLine.find(L"--backend-shutdown") != std::wstring::npos)
            {
                backend->ShutdownVm().get();
                line(std::wstring(L"afterShutdown=") + VmStateName(backend->GetVmState()));
            }
        }

        wchar_t temp[MAX_PATH]{};
        GetTempPathW(MAX_PATH, temp);
        std::wstring path = std::wstring(temp) + L"openwsa_backend_probe.txt";
        HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ,
            nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file != INVALID_HANDLE_VALUE)
        {
            std::string utf8 = winrt::to_string(text);
            DWORD written = 0;
            WriteFile(file, utf8.data(), static_cast<DWORD>(utf8.size()), &written, nullptr);
            CloseHandle(file);
        }
        return 0;
    }

    void WriteDiagLog(std::wstring const& msg)
    {
        wchar_t tmp[MAX_PATH]{};
        GetTempPathW(MAX_PATH, tmp);
        std::wstring path = std::wstring(tmp) + L"openwsa_diag.log";
        HANDLE h = CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                               nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h != INVALID_HANDLE_VALUE)
        {
            std::string u8 = winrt::to_string(msg);
            u8 += "\r\n";
            DWORD w = 0;
            WriteFile(h, u8.data(), static_cast<DWORD>(u8.size()), &w, nullptr);
            CloseHandle(h);
        }
    }

    std::wstring ToLower(std::wstring s)
    {
        for (auto& ch : s) ch = static_cast<wchar_t>(std::towlower(ch));
        return s;
    }

    struct App : ApplicationT<App, IXamlMetadataProvider>
    {
        App()
        {
            try
            {
                XamlTypeInfo::XamlControlsXamlMetaDataProvider::Initialize();
            }
            catch (...) {}

            UnhandledException([](IInspectable const&, UnhandledExceptionEventArgs const& args)
            {
                WriteDiagLog(std::wstring(L"[UnhandledException] hr=0x") +
                             std::to_wstring(static_cast<unsigned>(args.Exception().value)) +
                             L" msg=" + args.Message().c_str());
            });
        }

        IXamlType GetXamlType(Windows::UI::Xaml::Interop::TypeName const& type)
        {
            return m_provider.GetXamlType(type);
        }

        IXamlType GetXamlType(hstring const& fullName)
        {
            return m_provider.GetXamlType(fullName);
        }

        com_array<XmlnsDefinition> GetXmlnsDefinitions()
        {
            return m_provider.GetXmlnsDefinitions();
        }

        void OnLaunched(LaunchActivatedEventArgs const&)
        {
            try
            {
                Resources().MergedDictionaries().Append(XamlControlsResources());
                // Override ThemeDictionaries AFTER XamlControlsResources so ComboBox / MenuFlyout
                // dropdown popups ALWAYS use opaque Fluent surfaces (never transparent bleed-through)
                // and stay automatically synced across Dark / Light theme switches.
                try
                {
                    auto popupDict = winrt::Microsoft::UI::Xaml::Markup::XamlReader::Load(
                        L"<ResourceDictionary xmlns='http://schemas.microsoft.com/winfx/2006/xaml/presentation' "
                        L"xmlns:x='http://schemas.microsoft.com/winfx/2006/xaml'>"
                        L"<ResourceDictionary.ThemeDictionaries>"
                        L"<ResourceDictionary x:Key='Dark'>"
                        L"<SolidColorBrush x:Key='ComboBoxDropDownBackground' Color='#FF2C2E34'/>"
                        L"<SolidColorBrush x:Key='ComboBoxDropDownBorderBrush' Color='#FF484B54'/>"
                        L"<SolidColorBrush x:Key='MenuFlyoutPresenterBackground' Color='#FF2C2E34'/>"
                        L"<SolidColorBrush x:Key='MenuFlyoutPresenterBorderBrush' Color='#FF484B54'/>"
                        L"<SolidColorBrush x:Key='ToolTipBackground' Color='#FF2C2E34'/>"
                        L"<SolidColorBrush x:Key='ToolTipBorderBrush' Color='#FF4E525C'/>"
                        L"<SolidColorBrush x:Key='ToolTipForeground' Color='#FFF5F6FA'/>"
                        L"</ResourceDictionary>"
                        L"<ResourceDictionary x:Key='Light'>"
                        L"<SolidColorBrush x:Key='ComboBoxDropDownBackground' Color='#FFFFFFFF'/>"
                        L"<SolidColorBrush x:Key='ComboBoxDropDownBorderBrush' Color='#FFD8DCE4'/>"
                        L"<SolidColorBrush x:Key='MenuFlyoutPresenterBackground' Color='#FFFFFFFF'/>"
                        L"<SolidColorBrush x:Key='MenuFlyoutPresenterBorderBrush' Color='#FFD8DCE4'/>"
                        L"<SolidColorBrush x:Key='ToolTipBackground' Color='#FFFFFFFF'/>"
                        L"<SolidColorBrush x:Key='ToolTipBorderBrush' Color='#FFD0D5DF'/>"
                        L"<SolidColorBrush x:Key='ToolTipForeground' Color='#FF181A1F'/>"
                        L"</ResourceDictionary>"
                        L"</ResourceDictionary.ThemeDictionaries>"
                        L"<Style TargetType='ToolTip'>"
                        L"<Setter Property='Background' Value='{ThemeResource ComboBoxDropDownBackground}'/>"
                        L"<Setter Property='BorderBrush' Value='{ThemeResource ComboBoxDropDownBorderBrush}'/>"
                        L"<Setter Property='Foreground' Value='{ThemeResource ToolTipForeground}'/>"
                        L"<Setter Property='BorderThickness' Value='1'/>"
                        L"<Setter Property='CornerRadius' Value='6'/>"
                        L"</Style>"
                        L"</ResourceDictionary>").as<ResourceDictionary>();
                    Resources().MergedDictionaries().Append(popupDict);
                }
                catch (...) {}
                WriteDiagLog(L"[OnLaunched] XamlControlsResources appended OK");
            }
            catch (hresult_error const& e)
            {
                WriteDiagLog(std::wstring(L"[ResInitErr] ") + e.message().c_str());
            }

            try
            {
            Window window;
            window.Title(L"OpenWsa");

            try
            {
                wchar_t exeBuf[MAX_PATH]{};
                GetModuleFileNameW(nullptr, exeBuf, MAX_PATH);
                auto icoPath = std::filesystem::path(exeBuf).parent_path() / L"Assets" / L"AppIcon.ico";
                if (std::filesystem::exists(icoPath))
                    window.AppWindow().SetIcon(icoPath.wstring());
            }
            catch (...) {}

            // Use custom-tuned Windows 11 native MicaController (ALWAYS samples the desktop wallpaper directly,
            // NEVER bleeds through other app windows behind OpenWsa!) with reduced TintOpacity & LuminosityOpacity
            // so the wallpaper glows through much more vividly than default Mica, while staying synced Dark <-> Light!
            auto micaController = std::make_shared<winrt::Microsoft::UI::Composition::SystemBackdrops::MicaController>();
            auto backdropConfig = std::make_shared<winrt::Microsoft::UI::Composition::SystemBackdrops::SystemBackdropConfiguration>();
            auto mainThemeSettings = std::make_shared<winrt::Windows::UI::ViewManagement::UISettings>();
            auto mainHwndBox = std::make_shared<HWND>(nullptr);
            bool usingCustomMica = false;
            std::function<void(ElementTheme)> syncMicaTheme;
            try
            {
                if (winrt::Microsoft::UI::Composition::SystemBackdrops::MicaController::IsSupported())
                {
                    backdropConfig->IsInputActive(true);
                    syncMicaTheme = [micaController, backdropConfig, mainHwndBox](ElementTheme theme)
                    {
                        bool isLight = (theme == ElementTheme::Light);
                        if (theme == ElementTheme::Default)
                        {
                            try
                            {
                                winrt::Windows::UI::ViewManagement::UISettings us;
                                auto bg = us.GetColorValue(winrt::Windows::UI::ViewManagement::UIColorType::Background);
                                isLight = ((0.299 * bg.R + 0.587 * bg.G + 0.114 * bg.B) > 128.0);
                            }
                            catch (...) {}
                        }
                        backdropConfig->Theme(isLight
                            ? winrt::Microsoft::UI::Composition::SystemBackdrops::SystemBackdropTheme::Light
                            : winrt::Microsoft::UI::Composition::SystemBackdrops::SystemBackdropTheme::Dark);
                        micaController->Kind(winrt::Microsoft::UI::Composition::SystemBackdrops::MicaKind::BaseAlt);
                        micaController->TintColor(isLight
                            ? Windows::UI::Color{ 255, 248, 250, 254 }
                            : Windows::UI::Color{ 255, 20, 22, 28 });
                        micaController->FallbackColor(isLight
                            ? Windows::UI::Color{ 255, 244, 246, 250 }
                            : Windows::UI::Color{ 255, 28, 30, 34 });
                        // Ultra-transparent wallpaper-only Mica on top tab strip so top bar is noticeably clearer than page body!
                        micaController->TintOpacity(isLight ? 0.03f : 0.08f);
                        micaController->LuminosityOpacity(isLight ? 0.30f : 0.32f);
                        micaController->SetSystemBackdropConfiguration(*backdropConfig);
                        if (*mainHwndBox)
                        {
                            BOOL useDark = isLight ? FALSE : TRUE;
                            constexpr DWORD kDwmwaUseImmersiveDarkMode = 20;
                            DwmSetWindowAttribute(*mainHwndBox, kDwmwaUseImmersiveDarkMode, &useDark, sizeof(useDark));
                        }
                    };
                    syncMicaTheme(ElementTheme::Default);
                    micaController->AddSystemBackdropTarget(window.as<winrt::Microsoft::UI::Composition::ICompositionSupportsSystemBackdrop>());
                    window.Closed([micaController](auto const&, auto const&)
                    {
                        try { micaController->Close(); } catch (...) {}
                    });
                    usingCustomMica = true;
                }
            }
            catch (...) {}
            if (!usingCustomMica)
            {
                try { window.SystemBackdrop(MicaBackdrop()); } catch (...)
                {
                    try { window.SystemBackdrop(DesktopAcrylicBackdrop()); } catch (...) {}
                }
            }
            try { window.ExtendsContentIntoTitleBar(true); } catch (...) {}
            try
            {
                auto tb = window.AppWindow().TitleBar();
                tb.ExtendsContentIntoTitleBar(true);
                tb.ButtonBackgroundColor(Windows::UI::Color{ 0, 0, 0, 0 });
                tb.ButtonInactiveBackgroundColor(Windows::UI::Color{ 0, 0, 0, 0 });
            }
            catch (...) {}

            // Chrome-Style 2-Row Shell:
            //  Row 0 (42px): Top Chrome Tab Strip fused into custom TitleBar over wallpaper-glowing Mica
            //  Row 1 (*):    Active Page Content Surface seamlessly joined to the active Chrome tab's concave fillets
            Grid rootGrid;
            RowDefinition r0, r1;
            r0.Height(GridLength{ 42.0, GridUnitType::Pixel });
            r1.Height(GridLength{ 1.0, GridUnitType::Star });
            rootGrid.RowDefinitions().Append(r0);
            rootGrid.RowDefinitions().Append(r1);

            // Row 0..1 overlay tab strip (Height=76px, Background=nullptr so clicks below y=42px pass right through!)
            // Allows hovered narrow inactive tabs to physically expand their OWN Border seamlessly downward (35px -> 64px)
            // with ZERO sticker overlay and ZERO seam at y=42px!
            Grid tabBarGrid;
            tabBarGrid.Height(76.0);
            tabBarGrid.VerticalAlignment(VerticalAlignment::Top);
            Grid::SetRow(tabBarGrid, 0);
            Grid::SetRowSpan(tabBarGrid, 2);

            Canvas tabStripCanvas;
            tabStripCanvas.Height(76.0);
            tabStripCanvas.HorizontalAlignment(HorizontalAlignment::Stretch);
            tabStripCanvas.VerticalAlignment(VerticalAlignment::Top);
            tabBarGrid.Children().Append(tabStripCanvas);

            Border contentSurface;
            contentSurface.CornerRadius(CornerRadius{ 0, 0, 0, 0 });
            contentSurface.BorderThickness(Thickness{ 0.0, 0.0, 0.0, 0.0 });
            Grid contentHost;
            contentSurface.Child(contentHost);
            Grid::SetRow(contentSurface, 1);

            // Top-most non-interactive overlay canvas for tear-off floating tab ghost & neutral glass drop zone
            Canvas dragOverlayCanvas;
            dragOverlayCanvas.IsHitTestVisible(false);
            Grid::SetRow(dragOverlayCanvas, 0);
            Grid::SetRowSpan(dragOverlayCanvas, 2);

            // Clean neutral glass highlight matching the top titlebar / min-max-close button texture (ZERO text, ZERO blue border!)
            Border topBarDropHint;
            topBarDropHint.Height(35.0);
            topBarDropHint.CornerRadius(CornerRadius{ 8.0, 8.0, 8.0, 8.0 });
            topBarDropHint.BorderThickness(Thickness{ 1.0, 1.0, 1.0, 1.0 });
            topBarDropHint.IsHitTestVisible(false);
            topBarDropHint.Visibility(Visibility::Collapsed);
            Canvas::SetTop(topBarDropHint, 6.0);
            dragOverlayCanvas.Children().Append(topBarDropHint);

            // Clean Chrome-tab-shaped floating glass ghost: [icon + title] ONLY (ZERO hint text, ZERO blue border!)
            Border floatingDragGhost;
            floatingDragGhost.Height(35.0);
            floatingDragGhost.CornerRadius(CornerRadius{ 9.0, 9.0, 9.0, 9.0 });
            floatingDragGhost.BorderThickness(Thickness{ 1.0, 1.0, 1.0, 1.0 });
            floatingDragGhost.Padding(Thickness{ 12.0, 0.0, 14.0, 0.0 });
            floatingDragGhost.IsHitTestVisible(false);
            floatingDragGhost.Visibility(Visibility::Collapsed);
            StackPanel ghostRow;
            ghostRow.Orientation(Orientation::Horizontal);
            ghostRow.Spacing(7.0);
            ghostRow.VerticalAlignment(VerticalAlignment::Center);
            Grid ghostIconHost;
            ghostIconHost.Width(18.0);
            ghostIconHost.Height(18.0);
            ghostIconHost.VerticalAlignment(VerticalAlignment::Center);
            TextBlock ghostTitleText;
            ghostTitleText.FontSize(13.0);
            ghostTitleText.VerticalAlignment(VerticalAlignment::Center);
            ghostRow.Children().Append(ghostIconHost);
            ghostRow.Children().Append(ghostTitleText);
            floatingDragGhost.Child(ghostRow);
            dragOverlayCanvas.Children().Append(floatingDragGhost);

            rootGrid.Children().Append(contentSurface);
            rootGrid.Children().Append(tabBarGrid);
            rootGrid.Children().Append(dragOverlayCanvas);

            HomePageControls homeCtrls{};
            SystemPageControls sysCtrls{};
            WidgetPageControls widgetCtrls{};
            AppsPageControls appsCtrls{};
            AdvancedPageControls advCtrls{};
            AboutPageControls aboutCtrls{};
            auto searchEntries = std::make_shared<std::vector<SearchEntry>>();
            auto backend = std::shared_ptr<IWsaBackend>(CreateCompatWsaBackend().release());
            auto sysUiBridge = std::make_shared<SystemUiHostBridge>();

            auto pageHome = BuildHomePage(&homeCtrls);
            auto pageApps = BuildAppsPage(&appsCtrls);
            auto pageWidget = BuildWidgetPage(&widgetCtrls, searchEntries.get());
            auto pageSystem = BuildSystemPage(&sysCtrls, searchEntries.get());
            auto pageAdvanced = BuildAdvancedPage(&advCtrls, searchEntries.get());
            auto pageAbout = BuildAboutPage(&aboutCtrls, searchEntries.get());

            const AdvancedOptions advancedOptions = backend ? backend->GetAdvancedOptions() : AdvancedOptions{};

            if (backend)
            {
                auto [hpGpu, psGpu] = backend->GetPreferredGpuNames();
                if (advCtrls.GpuHighPerfDesc && !hpGpu.empty())
                    advCtrls.GpuHighPerfDesc.Text(hstring{ hpGpu });
                if (advCtrls.GpuPowerSavingDesc && !psGpu.empty())
                    advCtrls.GpuPowerSavingDesc.Text(hstring{ psGpu });
            }

            // Populate the GPU list from the same DXGI adapters the original page uses.
            if (advCtrls.GpuCombo)
            {
                advCtrls.GpuCombo.Items().Clear();
                advCtrls.GpuCombo.Items().Append(box_value(openwsa::i18n::Tr(L"动态(自动选择)")));
                if (backend)
                {
                    for (auto const& gpu : backend->GetGraphicsAdapters())
                    {
                        if (!gpu.isSoftware)
                        {
                            advCtrls.GpuCombo.Items().Append(box_value(hstring{ gpu.name }));
                        }
                    }
                }
                int gpuIndex = 0;
                if (advancedOptions.graphics == GraphicsPreference::SpecificGpu && !advancedOptions.gpuName.empty())
                {
                    for (uint32_t i = 0; i < advCtrls.GpuCombo.Items().Size(); ++i)
                    {
                        if (unbox_value<hstring>(advCtrls.GpuCombo.Items().GetAt(i)) == hstring{ advancedOptions.gpuName })
                        {
                            gpuIndex = static_cast<int>(i);
                            break;
                        }
                    }
                }
                advCtrls.GpuCombo.SelectedIndex(gpuIndex);
            }

            // Apply the real LocalSettings values to the UI before wiring events.
            uint64_t initialMemBytes = advancedOptions.memoryAllocationBytes != 0
                ? advancedOptions.memoryAllocationBytes
                : (advCtrls.MemoryPresetBytes.size() > 1 ? advCtrls.MemoryPresetBytes[1] : 4ull * 1024ull * 1024ull * 1024ull);
            auto currentMemBytes = std::make_shared<uint64_t>(initialMemBytes);
            auto syncMemorySummary = [advCtrls, currentMemBytes]()
            {
                if (!advCtrls.MemorySummaryText) return;
                std::wstring modeStr = openwsa::i18n::Tr(L"按需要");
                if (advCtrls.MemoryContinuous && advCtrls.MemoryContinuous.IsChecked().Value())
                {
                    modeStr = openwsa::i18n::Tr(L"始终分配");
                }
                else if (advCtrls.MemoryPartiallyRunning && advCtrls.MemoryPartiallyRunning.IsChecked().Value())
                {
                    modeStr = openwsa::i18n::Tr(L"部分运行中");
                }
                std::wstring sizeStr = FormatMemorySizeLabel(*currentMemBytes);
                advCtrls.MemorySummaryText.Text(winrt::hstring(sizeStr.empty() ? modeStr : (sizeStr + L" · " + modeStr)));
            };

            if (advCtrls.MemoryAsNeeded)
            {
                switch (advancedOptions.lifeCycle)
                {
                case VmLifeCycleMode::Continuous:
                    advCtrls.MemoryContinuous.IsChecked(true);
                    break;
                case VmLifeCycleMode::PartiallyRunning:
                    advCtrls.MemoryPartiallyRunning.IsChecked(true);
                    break;
                default:
                    advCtrls.MemoryAsNeeded.IsChecked(true);
                    break;
                }

                int memIndex = 1;
                if (advancedOptions.memoryAllocationBytes != 0)
                {
                    memIndex = 3;
                    for (size_t i = 0; i < advCtrls.MemoryPresetBytes.size() && i < 3; ++i)
                    {
                        if (advancedOptions.memoryAllocationBytes == advCtrls.MemoryPresetBytes[i])
                        {
                            memIndex = static_cast<int>(i);
                            break;
                        }
                    }
                }
                advCtrls.MemoryCombo.SelectedIndex(memIndex);
                if (memIndex >= 0 && memIndex < 3 && static_cast<size_t>(memIndex) < advCtrls.MemoryPresetBytes.size())
                {
                    *currentMemBytes = advCtrls.MemoryPresetBytes[memIndex];
                }
                if (memIndex == 3 && advancedOptions.memoryAllocationBytes != 0)
                {
                    const uint64_t mb = advancedOptions.memoryAllocationBytes / (1024ull * 1024ull);
                    if (mb % 1024ull == 0 && advCtrls.CustomMemoryUnitCombo)
                    {
                        advCtrls.CustomMemoryUnitCombo.SelectedIndex(1);
                        advCtrls.CustomMemoryBox.Text(to_hstring(mb / 1024ull));
                    }
                    else
                    {
                        if (advCtrls.CustomMemoryUnitCombo) advCtrls.CustomMemoryUnitCombo.SelectedIndex(0);
                        advCtrls.CustomMemoryBox.Text(to_hstring(mb));
                    }
                }
                syncMemorySummary();
            }

            if (advCtrls.GraphicsHighPerformance)
            {
                if (advancedOptions.graphics == GraphicsPreference::PowerSaving)
                {
                    advCtrls.GraphicsPowerSaving.IsChecked(true);
                }
                else if (advancedOptions.graphics == GraphicsPreference::SpecificGpu)
                {
                    advCtrls.GraphicsSpecificGpu.IsChecked(true);
                }
                else
                {
                    advCtrls.GraphicsHighPerformance.IsChecked(true);
                }
            }

            if (advCtrls.FocusCooperative)
            {
                if (advancedOptions.windowFocus == WindowFocusMode::Independent)
                {
                    advCtrls.FocusIndependent.IsChecked(true);
                }
                else
                {
                    advCtrls.FocusCooperative.IsChecked(true);
                }
            }

            if (advCtrls.LocalNetworkToggle)
            {
                advCtrls.LocalNetworkToggle.IsOn(advancedOptions.localNetworkAccess);
            }
            if (advCtrls.LocationSyncToggle)
            {
                advCtrls.LocationSyncToggle.IsOn(advancedOptions.locationSync);
            }
            if (advCtrls.UserFolderSharingToggle)
            {
                advCtrls.UserFolderSharingToggle.IsOn(advancedOptions.userFolderSharing);
            }
            if (advCtrls.VulkanCombo)
            {
                const int vulkanIndex = (advancedOptions.vulkan == VulkanDriver::None) ? 1 : 0;
                advCtrls.VulkanCombo.SelectedIndex(vulkanIndex);
            }
            if (advCtrls.SharedFolderPathText)
            {
                const std::wstring path = backend ? backend->GetOptions().sharedUserFolder : UserProfilePathForUi();
                advCtrls.SharedFolderPathText.Text(hstring{ path });
            }

            auto syncVmNotice = [sysCtrls](VmState state)
            {
                if (sysCtrls.ShutdownNoticePanel)
                {
                    sysCtrls.ShutdownNoticePanel.Visibility(
                        state == VmState::Stopped ? Visibility::Visible : Visibility::Collapsed);
                }
                if (sysCtrls.ShutdownButton)
                {
                    sysCtrls.ShutdownButton.IsEnabled(state != VmState::Stopping);
                }
            };
            if (backend)
            {
                syncVmNotice(backend->GetVmState());
            }

            // Developer mode and ADB.
            auto syncDevSummary = [advCtrls]()
            {
                if (!advCtrls.DeveloperSummaryText) return;
                const bool devOn = advCtrls.DeveloperModeToggle && advCtrls.DeveloperModeToggle.IsOn();
                const bool adbOn = devOn && advCtrls.AdbDebugToggle && advCtrls.AdbDebugToggle.IsOn();
                advCtrls.DeveloperSummaryText.Text(
                    adbOn ? openwsa::i18n::Tr(L"已开启 · ADB 已开启") : (devOn ? openwsa::i18n::Tr(L"已开启") : openwsa::i18n::Tr(L"关")));
            };
            auto syncDevUi = [advCtrls, syncDevSummary](bool devOn)
            {
                if (advCtrls.DeveloperDisclaimer)
                {
                    advCtrls.DeveloperDisclaimer.Text(devOn
                        ? openwsa::i18n::Tr(L"同一专用网络上的设备可以访问 OpenWsa。可以在 127.0.0.1:58526 上连接 ADB。")
                        : openwsa::i18n::Tr(L"同一专用网络上的设备可以访问 OpenWsa。"));
                }
                auto copyVis = devOn ? Visibility::Visible : Visibility::Collapsed;
                if (advCtrls.CopyAdbLink) advCtrls.CopyAdbLink.Visibility(copyVis);
                if (advCtrls.CopyAdbSep) advCtrls.CopyAdbSep.Visibility(copyVis);
                advCtrls.AdbDebugToggle.IsEnabled(devOn);
                if (advCtrls.AdbDebugItem)
                {
                    advCtrls.AdbDebugItem.Opacity(devOn ? 1.0 : 0.4);
                }
                if (!devOn)
                {
                    advCtrls.AdbDebugToggle.IsOn(false);
                }
                syncDevSummary();
            };

            if (advCtrls.ManageDevLink)
            {
                advCtrls.ManageDevLink.Click([backend](auto const&, auto const&)
                {
                    if (backend) backend->OpenDevSettings();
                });
            }
            if (advCtrls.CopyAdbLink)
            {
                auto uiDqCopy = Microsoft::UI::Dispatching::DispatcherQueue::GetForCurrentThread();
                auto copyGeneration = std::make_shared<int>(0);
                advCtrls.CopyAdbLink.Click([link = advCtrls.CopyAdbLink, uiDqCopy, copyGeneration](auto const&, auto const&)
                {
                    if (CopyTextToClipboard(L"127.0.0.1:58526"))
                    {
                        const int gen = ++(*copyGeneration);
                        if (auto tb = link.Content().try_as<TextBlock>())
                        {
                            tb.Text(openwsa::i18n::Tr(L"已复制 ADB 地址"));
                        }
                        std::thread([link, uiDqCopy, copyGeneration, gen]()
                        {
                            std::this_thread::sleep_for(std::chrono::milliseconds(1500));
                            if (uiDqCopy)
                            {
                                uiDqCopy.TryEnqueue([link, copyGeneration, gen]()
                                {
                                    if (*copyGeneration == gen)
                                    {
                                        if (auto tb = link.Content().try_as<TextBlock>())
                                        {
                                            tb.Text(openwsa::i18n::Tr(L"复制 ADB 地址"));
                                        }
                                    }
                                });
                            }
                        }).detach();
                    }
                });
            }
            if (advCtrls.DeveloperModeToggle && advCtrls.AdbDebugToggle)
            {
                auto isSyncingUi = std::make_shared<bool>(false);
                auto uiDq = Microsoft::UI::Dispatching::DispatcherQueue::GetForCurrentThread();

                *isSyncingUi = true;
                advCtrls.DeveloperModeToggle.IsOn(backend ? backend->GetDeveloperMode() : false);
                advCtrls.AdbDebugToggle.IsOn(backend ? backend->GetAdbEnabled() : false);
                syncDevUi(advCtrls.DeveloperModeToggle.IsOn());
                *isSyncingUi = false;

                advCtrls.DeveloperModeToggle.Toggled([backend, syncDevUi, isSyncingUi](auto const& sender, auto const&)
                {
                    if (*isSyncingUi || !backend)
                        return;
                    const bool devOn = sender.as<ToggleSwitch>().IsOn();
                    *isSyncingUi = true;
                    syncDevUi(devOn);
                    *isSyncingUi = false;
                    if (!devOn)
                        backend->SetAdbEnabled(false);
                    backend->SetDeveloperMode(devOn);
                });
                advCtrls.AdbDebugToggle.Toggled([backend, syncDevSummary, isSyncingUi](auto const& sender, auto const&)
                {
                    if (*isSyncingUi || !backend)
                        return;
                    syncDevSummary();
                    backend->SetAdbEnabled(sender.as<ToggleSwitch>().IsOn());
                });

                if (backend && uiDq)
                {
                    auto devTok = backend->OnDeveloperModeChanged([advCtrls, syncDevUi, isSyncingUi, uiDq](bool devOn)
                    {
                        uiDq.TryEnqueue([advCtrls, syncDevUi, isSyncingUi, devOn]()
                        {
                            if (*isSyncingUi) return;
                            *isSyncingUi = true;
                            advCtrls.DeveloperModeToggle.IsOn(devOn);
                            syncDevUi(devOn);
                            *isSyncingUi = false;
                        });
                    });
                    auto adbTok = backend->OnAdbStateChanged([advCtrls, syncDevSummary, isSyncingUi, uiDq](bool adbOn)
                    {
                        uiDq.TryEnqueue([advCtrls, syncDevSummary, isSyncingUi, adbOn]()
                        {
                            if (*isSyncingUi) return;
                            *isSyncingUi = true;
                            advCtrls.AdbDebugToggle.IsOn(adbOn);
                            syncDevSummary();
                            *isSyncingUi = false;
                        });
                    });
                    window.Closed([backend, devTok, adbTok](auto const&, auto const&)
                    {
                        backend->OffDeveloperModeChanged(devTok);
                        backend->OffAdbStateChanged(adbTok);
                    });
                }
            }

            // Memory lifecycle and allocation.
            if (advCtrls.MemoryAsNeeded)
            {
                advCtrls.MemoryAsNeeded.Checked([backend, syncMemorySummary](auto const&, auto const&) { if (backend) backend->SetLifeCycleMode(VmLifeCycleMode::OnDemand); syncMemorySummary(); });
                advCtrls.MemoryPartiallyRunning.Checked([backend, syncMemorySummary](auto const&, auto const&) { if (backend) backend->SetLifeCycleMode(VmLifeCycleMode::PartiallyRunning); syncMemorySummary(); });
                advCtrls.MemoryContinuous.Checked([backend, syncMemorySummary](auto const&, auto const&) { if (backend) backend->SetLifeCycleMode(VmLifeCycleMode::Continuous); syncMemorySummary(); });
            }
            if (advCtrls.MemoryCombo)
            {
                advCtrls.MemoryCombo.SelectionChanged([backend, advCtrls, currentMemBytes, syncMemorySummary](auto const& sender, auto const&)
                {
                    if (!backend)
                    {
                        return;
                    }
                    const int index = sender.as<ComboBox>().SelectedIndex();
                    if (index >= 0 && index < 3 && static_cast<size_t>(index) < advCtrls.MemoryPresetBytes.size())
                    {
                        *currentMemBytes = advCtrls.MemoryPresetBytes[index];
                        backend->SetMemoryAllocation(*currentMemBytes);
                        syncMemorySummary();
                    }
                });
            }
            if (advCtrls.CustomMemoryApply)
            {
                advCtrls.CustomMemoryApply.Click([backend, advCtrls, currentMemBytes, syncMemorySummary](auto const&, auto const&)
                {
                    if (!backend)
                    {
                        return;
                    }
                    std::wstring raw(advCtrls.CustomMemoryBox.Text().c_str());
                    wchar_t* endPtr = nullptr;
                    const double val = std::wcstod(raw.c_str(), &endPtr);
                    if (endPtr == raw.c_str() || val <= 0.0)
                    {
                        return;
                    }
                    const bool isGB = advCtrls.CustomMemoryUnitCombo && advCtrls.CustomMemoryUnitCombo.SelectedIndex() == 1;
                    long long mbSigned = std::llround(isGB ? (val * 1024.0) : val);
                    if (mbSigned < 2048) mbSigned = 2048;
                    uint64_t mb = static_cast<uint64_t>(mbSigned);
                    const uint64_t maxMb = advCtrls.TotalPhysicalMB >= 2048 ? advCtrls.TotalPhysicalMB : 16384ull;
                    bool clamped = false;
                    if (mb < 2048 || static_cast<long long>(val * (isGB ? 1024.0 : 1.0)) < 2048)
                    {
                        clamped = true;
                    }
                    if (mb > maxMb)
                    {
                        mb = maxMb;
                        clamped = true;
                    }
                    if (clamped)
                    {
                        if (isGB && mb % 1024ull == 0)
                        {
                            advCtrls.CustomMemoryBox.Text(to_hstring(mb / 1024ull));
                        }
                        else if (isGB)
                        {
                            if (advCtrls.CustomMemoryUnitCombo) advCtrls.CustomMemoryUnitCombo.SelectedIndex(0);
                            advCtrls.CustomMemoryBox.Text(to_hstring(mb));
                        }
                        else
                        {
                            advCtrls.CustomMemoryBox.Text(to_hstring(mb));
                        }
                    }
                    *currentMemBytes = mb * 1024ull * 1024ull;
                    backend->SetMemoryAllocation(*currentMemBytes);
                    syncMemorySummary();
                });
            }

            // Graphics preference.
            auto selectedGpuName = [advCtrls]() -> std::wstring
            {
                if (!advCtrls.GpuCombo)
                {
                    return L"";
                }
                const int index = advCtrls.GpuCombo.SelectedIndex();
                if (index <= 0)
                {
                    return L"";
                }
                return std::wstring{ unbox_value<hstring>(advCtrls.GpuCombo.Items().GetAt(index)).c_str() };
            };
            if (advCtrls.GraphicsHighPerformance)
            {
                advCtrls.GraphicsHighPerformance.Checked([backend, selectedGpuName](auto const&, auto const&) { if (backend) backend->SetGraphicsPreference(GraphicsPreference::HighPerformance, selectedGpuName()); });
                advCtrls.GraphicsPowerSaving.Checked([backend, selectedGpuName](auto const&, auto const&) { if (backend) backend->SetGraphicsPreference(GraphicsPreference::PowerSaving, selectedGpuName()); });
                advCtrls.GraphicsSpecificGpu.Checked([backend, selectedGpuName](auto const&, auto const&) { if (backend) backend->SetGraphicsPreference(GraphicsPreference::SpecificGpu, selectedGpuName()); });
            }
            if (advCtrls.GpuCombo)
            {
                advCtrls.GpuCombo.SelectionChanged([backend, advCtrls, selectedGpuName](auto const&, auto const&)
                {
                    auto checked = advCtrls.GraphicsSpecificGpu.IsChecked();
                    if (backend && checked && checked.Value())
                    {
                        backend->SetGraphicsPreference(GraphicsPreference::SpecificGpu, selectedGpuName());
                    }
                });
            }

            // Window focus.
            if (advCtrls.FocusCooperative)
            {
                advCtrls.FocusCooperative.Checked([backend](auto const&, auto const&) { if (backend) backend->SetWindowFocus(WindowFocusMode::Cooperative); });
                advCtrls.FocusIndependent.Checked([backend](auto const&, auto const&) { if (backend) backend->SetWindowFocus(WindowFocusMode::Independent); });
            }

            // Bridge & shared settings (Host bridges auto-on; only Local Network / Firewall isolation is toggleable).
            if (advCtrls.LocalNetworkToggle)
            {
                advCtrls.LocalNetworkToggle.Toggled([backend](auto const& sender, auto const&) { if (backend) backend->SetLocalNetworkAccess(sender.as<ToggleSwitch>().IsOn()); });
            }
            if (advCtrls.LocationSyncToggle)
            {
                advCtrls.LocationSyncToggle.Toggled([backend](auto const& sender, auto const&) { if (backend) backend->SetLocationSync(sender.as<ToggleSwitch>().IsOn()); });
            }
            if (advCtrls.VulkanCombo)
            {
                advCtrls.VulkanCombo.SelectionChanged([backend](auto const& sender, auto const&)
                {
                    if (!backend)
                    {
                        return;
                    }
                    const int index = sender.as<ComboBox>().SelectedIndex();
                    backend->SetVulkanDriver(index == 1 ? VulkanDriver::None : VulkanDriver::SystemDefault);
                });
            }
            if (advCtrls.UserFolderSharingToggle)
            {
                advCtrls.UserFolderSharingToggle.Toggled([backend, advCtrls](auto const& sender, auto const&)
                {
                    if (backend)
                    {
                        backend->SetSharedUserFolder(sender.as<ToggleSwitch>().IsOn(), std::wstring{ advCtrls.SharedFolderPathText.Text().c_str() });
                    }
                });
            }
            if (advCtrls.SharedFolderLink)
            {
                advCtrls.SharedFolderLink.Click([advCtrls](auto const&, auto const&)
                {
                    std::wstring dir = advCtrls.SharedFolderPathText
                        ? std::wstring{ advCtrls.SharedFolderPathText.Text().c_str() }
                        : UserProfilePathForUi();
                    if (!dir.empty())
                        ShellExecuteW(nullptr, L"open", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                });
            }
            if (advCtrls.ChangeFolderButton)
            {
                advCtrls.ChangeFolderButton.Click([window, backend, advCtrls](auto const&, auto const&)
                {
                    if (!backend) return;
                    std::wstring picked;
                    if (PickFolderForWindow(window, picked))
                    {
                        bool sharingOn = advCtrls.UserFolderSharingToggle ? advCtrls.UserFolderSharingToggle.IsOn() : true;
                        backend->SetSharedUserFolder(sharingOn, picked);
                        if (advCtrls.SharedFolderPathText)
                            advCtrls.SharedFolderPathText.Text(hstring{ backend->GetOptions().sharedUserFolder });
                    }
                });
            }
            if (advCtrls.ResetFolderButton)
            {
                advCtrls.ResetFolderButton.Click([backend, advCtrls](auto const&, auto const&)
                {
                    if (!backend)
                    {
                        return;
                    }
                    backend->SetSharedUserFolder(advCtrls.UserFolderSharingToggle.IsOn(), L"");
                    advCtrls.SharedFolderPathText.Text(hstring{ backend->GetOptions().sharedUserFolder });
                });
            }

            // System page: files and shutdown (lockscreen & factory reset live natively inside Android Settings).
            if (sysCtrls.FilesLink)
            {
                sysCtrls.FilesLink.Click([backend](auto const&, auto const&)
                {
                    if (backend) backend->OpenFilesApp();
                });
            }
            if (sysCtrls.ShutdownButton)
            {
                auto dq = Microsoft::UI::Dispatching::DispatcherQueue::GetForCurrentThread();
                sysCtrls.ShutdownButton.Click([backend, syncVmNotice, dq](auto const&, auto const&) -> fire_and_forget
                {
                    if (!backend) co_return;
                    syncVmNotice(VmState::Stopping);
                    co_await backend->ShutdownVm();
                    if (dq)
                    {
                        dq.TryEnqueue([backend, syncVmNotice]()
                        {
                            syncVmNotice(backend->GetVmState());
                        });
                    }
                });
            }

            // Desktop Widget controller + persisted configuration (System page controls + System Tray lifecycle)
            auto widgetStore = std::make_shared<WsaSettingsStore>();
            auto widgetCfg = std::make_shared<WidgetConfig>(LoadWidgetConfig(*widgetStore));
            auto widgetUiSyncing = std::make_shared<bool>(false);
            auto allowMainExit = std::make_shared<bool>(false);
            auto trayCtx = std::make_shared<MainTrayContext>();

            auto syncWidgetControlsFromCfg = [widgetCtrls, widgetCfg, widgetUiSyncing]()
            {
                *widgetUiSyncing = true;
                if (widgetCtrls.WidgetEnabledToggle)
                    widgetCtrls.WidgetEnabledToggle.IsOn(widgetCfg->enabled);
                if (widgetCtrls.WidgetAutoStartToggle)
                    widgetCtrls.WidgetAutoStartToggle.IsOn(IsWidgetAutoStartEnabled());
                if (widgetCtrls.WidgetModeCombo)
                    widgetCtrls.WidgetModeCombo.SelectedIndex(static_cast<int>(widgetCfg->mode));
                if (widgetCtrls.WidgetBlurSlider)
                {
                    widgetCtrls.WidgetBlurSlider.Value(static_cast<double>(widgetCfg->blurLevel));
                    widgetCtrls.WidgetBlurSlider.IsEnabled(true);
                }
                if (widgetCtrls.WidgetBlurValueText)
                    widgetCtrls.WidgetBlurValueText.Text(hstring{ std::to_wstring(widgetCfg->blurLevel) + L"%" });
                int32_t maxCols = 10, maxRows = 10;
                DesktopWidgetWindow::QueryDesktopMaxGrid(maxCols, maxRows);
                maxCols = (std::max)(2, maxCols);
                maxRows = (std::max)(2, maxRows);
                widgetCfg->cols = std::clamp<int32_t>(widgetCfg->cols, 2, maxCols);
                widgetCfg->rows = std::clamp<int32_t>(widgetCfg->rows, 2, maxRows);

                if (widgetCtrls.WidgetGridDescText)
                {
                    widgetCtrls.WidgetGridDescText.Text(hstring{
                        openwsa::i18n::Tr(L"已自动识别当前屏幕桌面网格（2×2 ~ ") +
                        std::to_wstring(maxCols) + L"×" + std::to_wstring(maxRows) +
                        openwsa::i18n::Tr(L"），也可直接拖拽应用框边框逐格缩放") });
                }
                if (widgetCtrls.WidgetColsCombo)
                {
                    const uint32_t wantCount = static_cast<uint32_t>(maxCols - 1);
                    if (widgetCtrls.WidgetColsCombo.Items().Size() != wantCount)
                    {
                        widgetCtrls.WidgetColsCombo.Items().Clear();
                        for (int32_t n = 2; n <= maxCols; ++n)
                            widgetCtrls.WidgetColsCombo.Items().Append(box_value(std::to_wstring(n) + openwsa::i18n::Tr(L" 列")));
                    }
                    widgetCtrls.WidgetColsCombo.SelectedIndex(std::clamp<int>(widgetCfg->cols - 2, 0, maxCols - 2));
                }
                if (widgetCtrls.WidgetRowsCombo)
                {
                    const uint32_t wantCount = static_cast<uint32_t>(maxRows - 1);
                    if (widgetCtrls.WidgetRowsCombo.Items().Size() != wantCount)
                    {
                        widgetCtrls.WidgetRowsCombo.Items().Clear();
                        for (int32_t n = 2; n <= maxRows; ++n)
                            widgetCtrls.WidgetRowsCombo.Items().Append(box_value(std::to_wstring(n) + openwsa::i18n::Tr(L" 行")));
                    }
                    widgetCtrls.WidgetRowsCombo.SelectedIndex(std::clamp<int>(widgetCfg->rows - 2, 0, maxRows - 2));
                }
                *widgetUiSyncing = false;
            };

            auto refreshApps = std::make_shared<std::function<void(bool)>>();
            std::weak_ptr<std::function<void(bool)>> weakRefresh = refreshApps;

            m_desktopWidget = std::make_shared<DesktopWidgetWindow>(
                backend,
                [widgetStore, widgetCfg, syncWidgetControlsFromCfg, trayCtx](WidgetConfig const& updated)
                {
                    *widgetCfg = updated;
                    SaveWidgetConfig(*widgetStore, *widgetCfg);
                    syncWidgetControlsFromCfg();
                    if (widgetCfg->enabled) trayCtx->EnsureTrayIcon();
                    else trayCtx->RemoveTrayIcon();
                },
                [weakRefresh]()
                {
                    if (auto fn = weakRefresh.lock())
                        (*fn)(true);
                });
            auto desktopWidget = m_desktopWidget;

            auto applyWidgetConfigFromUi = [widgetStore, widgetCfg, desktopWidget, syncWidgetControlsFromCfg, trayCtx]()
            {
                SaveWidgetConfig(*widgetStore, *widgetCfg);
                syncWidgetControlsFromCfg();
                if (desktopWidget)
                    desktopWidget->ApplyConfig(*widgetCfg);
                if (widgetCfg->enabled) trayCtx->EnsureTrayIcon();
                else trayCtx->RemoveTrayIcon();
            };

            syncWidgetControlsFromCfg();

            if (sysCtrls.LanguageCombo)
            {
                auto langInitialCode = std::make_shared<std::wstring>(openwsa::i18n::GetConfiguredLangCode());
                sysCtrls.LanguageCombo.SelectionChanged([window, desktopWidget, trayCtx, allowMainExit, langInitialCode](auto const& sender, auto const&)
                {
                    auto combo = sender.try_as<ComboBox>();
                    if (!combo) return;
                    const int idx = combo.SelectedIndex();
                    const auto& opts = openwsa::i18n::GetLanguageOptions();
                    if (idx < 0 || idx >= static_cast<int>(opts.size())) return;
                    const std::wstring newCode = opts[static_cast<size_t>(idx)].code;
                    if (_wcsicmp(newCode.c_str(), langInitialCode->c_str()) == 0)
                        return;

                    *langInitialCode = newCode;
                    openwsa::i18n::SetConfiguredLangCode(newCode);

                    if (desktopWidget)
                    {
                        WidgetConfig offCfg{};
                        offCfg.enabled = false;
                        desktopWidget->ApplyConfig(offCfg);
                    }
                    if (trayCtx) trayCtx->RemoveTrayIcon();
                    if (g_singleInstanceMutex)
                    {
                        CloseHandle(g_singleInstanceMutex);
                        g_singleInstanceMutex = nullptr;
                    }

                    wchar_t selfPath[MAX_PATH]{};
                    if (GetModuleFileNameW(nullptr, selfPath, MAX_PATH) > 0)
                    {
                        STARTUPINFOW si{};
                        si.cb = sizeof(si);
                        PROCESS_INFORMATION pi{};
                        std::wstring cmdLine = L"\"" + std::wstring(selfPath) + L"\" --relaunch --tab=system";
                        if (CreateProcessW(selfPath, cmdLine.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi))
                        {
                            CloseHandle(pi.hThread);
                            CloseHandle(pi.hProcess);
                        }
                    }

                    if (allowMainExit) *allowMainExit = true;
                    try { window.Close(); } catch (...) {}
                });
            }

            if (sysCtrls.ResetExternalButton)
            {
                sysCtrls.ResetExternalButton.Click([window, backend, sysUiBridge, desktopWidget, trayCtx, allowMainExit, sysCtrls](auto const&, auto const&) -> fire_and_forget
                {
                    auto xamlRoot = window.Content() ? window.Content().XamlRoot() : nullptr;
                    if (!xamlRoot) co_return;

                    ContentDialog dlg;
                    dlg.XamlRoot(xamlRoot);
                    dlg.Title(box_value(openwsa::i18n::Tr(L"确认重置外部设置？")));

                    StackPanel contentPanel;
                    contentPanel.Spacing(4.0);

                    auto makeLine = [](wchar_t const* text, double topMargin = 0.0) {
                        TextBlock tb;
                        tb.TextWrapping(TextWrapping::Wrap);
                        tb.Text(text);
                        if (topMargin > 0.0)
                            tb.Margin(Thickness{ 0, topMargin, 0, 0 });
                        return tb;
                    };

                    contentPanel.Children().Append(makeLine(openwsa::i18n::Tr(L"将把所有 Windows 端外部配置恢复为默认状态：")));
                    contentPanel.Children().Append(makeLine(openwsa::i18n::Tr(L"• 清除所有应用已记住的窗口弹出大小与位置")));

                    // Inline crisp Fluent vector padlock icon (no color emoji!) matching the titlebar lock silhouette
                    {
                        StackPanel lockRow;
                        lockRow.Orientation(Orientation::Horizontal);
                        lockRow.VerticalAlignment(VerticalAlignment::Center);

                        TextBlock lockPrefix;
                        lockPrefix.Text(openwsa::i18n::Tr(L"• 解除所有应用标题栏后台保活锁（"));
                        lockPrefix.VerticalAlignment(VerticalAlignment::Center);
                        lockRow.Children().Append(lockPrefix);

                        constexpr wchar_t const* kVectorLockXaml = LR"(
<Viewbox xmlns="http://schemas.microsoft.com/winfx/2006/xaml/presentation"
         Width="13" Height="13" Stretch="Uniform" Margin="1,0,1,0" VerticalAlignment="Center">
  <Canvas Width="16" Height="16">
    <Path Stroke="{ThemeResource TextFillColorPrimaryBrush}"
          StrokeThickness="1.45"
          StrokeStartLineCap="Round" StrokeEndLineCap="Round" StrokeLineJoin="Round"
          Data="M 5,7 V 5.2 A 3,3 0 0 1 11,5.2 V 7" />
    <Rectangle Canvas.Left="2.75" Canvas.Top="7" Width="10.5" Height="7.2"
               RadiusX="1.8" RadiusY="1.8"
               Stroke="{ThemeResource TextFillColorPrimaryBrush}"
               StrokeThickness="1.45" />
    <Ellipse Canvas.Left="7.0" Canvas.Top="9.6" Width="2.0" Height="2.0"
             Fill="{ThemeResource TextFillColorPrimaryBrush}" />
  </Canvas>
</Viewbox>)";
                        try
                        {
                            auto vecLock = Markup::XamlReader::Load(kVectorLockXaml).as<UIElement>();
                            lockRow.Children().Append(vecLock);
                        }
                        catch (...)
                        {
                            FontIcon fallbackLock;
                            fallbackLock.FontFamily(Media::FontFamily(L"Segoe Fluent Icons"));
                            fallbackLock.Glyph(L"\uE72E");
                            fallbackLock.FontSize(12.0);
                            fallbackLock.VerticalAlignment(VerticalAlignment::Center);
                            lockRow.Children().Append(fallbackLock);
                        }

                        TextBlock lockSuffix;
                        lockSuffix.Text(openwsa::i18n::Tr(L"）"));
                        lockSuffix.VerticalAlignment(VerticalAlignment::Center);
                        lockRow.Children().Append(lockSuffix);

                        contentPanel.Children().Append(lockRow);
                    }

                    contentPanel.Children().Append(makeLine(openwsa::i18n::Tr(L"• 重置内存、显卡、网络、共享文件夹与开发者模式等宿主机设置")));
                    contentPanel.Children().Append(makeLine(openwsa::i18n::Tr(L"• 重置桌面小组件配置与标签页布局")));
                    contentPanel.Children().Append(makeLine(
                        openwsa::i18n::Tr(L"此操作不会影响安卓系统内部的应用与数据。若虚拟机正在运行，将会先关闭并自动重启设置界面。"),
                        10.0));

                    dlg.Content(contentPanel);
                    dlg.PrimaryButtonText(openwsa::i18n::Tr(L"确认重置"));
                    dlg.CloseButtonText(openwsa::i18n::Tr(L"取消"));
                    dlg.DefaultButton(ContentDialogButton::Close);

                    ContentDialogResult res = ContentDialogResult::None;
                    try
                    {
                        res = co_await dlg.ShowAsync();
                    }
                    catch (...)
                    {
                        co_return;
                    }
                    if (res != ContentDialogResult::Primary)
                        co_return;

                    if (sysCtrls.ResetExternalButton)
                    {
                        sysCtrls.ResetExternalButton.IsEnabled(false);
                        sysCtrls.ResetExternalButton.Content(box_value(openwsa::i18n::Tr(L"正在重置...")));
                    }

                    // 1. Unlock live guest background locks & stop desktop widget + tray cleanly
                    if (sysUiBridge)
                    {
                        try { sysUiBridge->ClearAllBackgroundLocks(); } catch (...) {}
                    }
                    if (desktopWidget)
                    {
                        WidgetConfig offCfg{};
                        offCfg.enabled = false;
                        desktopWidget->ApplyConfig(offCfg);
                    }
                    if (trayCtx) trayCtx->RemoveTrayIcon();
                    SetWidgetAutoStartEnabled(false);

                    // 2. Disable startup tasks & shut down running VM so in-memory WsaClient/DisplayHost window bounds & locks are dropped
                    if (backend)
                    {
                        try { co_await backend->SetLifeCycleMode(VmLifeCycleMode::OnDemand); } catch (...) {}
                        try { co_await backend->ShutdownVm(); } catch (...) {}
                    }

                    // 3. Wipe all Windows host external settings (AppWindowBounds, LockedBackgroundPackages, registry, LocalSettings, UI JSONs)
                    try
                    {
                        RegDeleteTreeW(HKEY_CURRENT_USER, L"Software\\Microsoft\\WSA");
                    }
                    catch (...) {}

                    try
                    {
                        auto ls = Windows::Storage::ApplicationData::Current().LocalSettings();
                        if (ls) ls.Values().Clear();
                    }
                    catch (...)
                    {
                        try
                        {
                            auto ad = Windows::Management::Core::ApplicationDataManager::CreateForPackageFamily(WsaSettingsStore::ActivePackageFamilyName());
                            if (ad && ad.LocalSettings()) ad.LocalSettings().Values().Clear();
                        }
                        catch (...) {}
                    }

                    try
                    {
                        wchar_t localApp[MAX_PATH]{};
                        if (GetEnvironmentVariableW(L"LOCALAPPDATA", localApp, MAX_PATH) > 0)
                        {
                            std::filesystem::path dataDir = std::filesystem::path(localApp) / L"OpenWSA";
                            static constexpr wchar_t const* kResetFiles[] = {
                                L"tab_layout.json",
                                L"tab_order.json",
                                L"widget_config.json",
                                L"widget_order.json",
                                L"apps_cache.json",
                                L"pending_apks.json"
                            };
                            for (auto const* fn : kResetFiles)
                            {
                                std::error_code ec;
                                std::filesystem::remove(dataDir / fn, ec);
                            }
                        }
                    }
                    catch (...) {}

                    // 4. Relaunch a fresh OpenWsaSettings instance so every toggle, dropdown & layout reflects clean defaults
                    if (g_singleInstanceMutex)
                    {
                        CloseHandle(g_singleInstanceMutex);
                        g_singleInstanceMutex = nullptr;
                    }
                    wchar_t selfPath[MAX_PATH]{};
                    if (GetModuleFileNameW(nullptr, selfPath, MAX_PATH) > 0)
                    {
                        STARTUPINFOW si{};
                        si.cb = sizeof(si);
                        PROCESS_INFORMATION pi{};
                        std::wstring cmdLine = L"\"" + std::wstring(selfPath) + L"\" --relaunch --tab=system";
                        if (CreateProcessW(selfPath, cmdLine.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi))
                        {
                            CloseHandle(pi.hThread);
                            CloseHandle(pi.hProcess);
                        }
                    }

                    if (allowMainExit) *allowMainExit = true;
                    try { window.Close(); } catch (...) {}
                });
            }

            if (widgetCtrls.WidgetEnabledToggle)
            {
                widgetCtrls.WidgetEnabledToggle.Toggled([widgetCfg, widgetUiSyncing, applyWidgetConfigFromUi](auto const& sender, auto const&)
                {
                    if (*widgetUiSyncing) return;
                    widgetCfg->enabled = sender.as<ToggleSwitch>().IsOn();
                    applyWidgetConfigFromUi();
                });
            }
            if (widgetCtrls.WidgetAutoStartToggle)
            {
                widgetCtrls.WidgetAutoStartToggle.Toggled([widgetUiSyncing](auto const& sender, auto const&)
                {
                    if (*widgetUiSyncing) return;
                    SetWidgetAutoStartEnabled(sender.as<ToggleSwitch>().IsOn());
                });
            }
            if (widgetCtrls.WidgetModeCombo)
            {
                widgetCtrls.WidgetModeCombo.SelectionChanged([widgetCfg, widgetUiSyncing, applyWidgetConfigFromUi](auto const& sender, auto const&)
                {
                    if (*widgetUiSyncing) return;
                    int idx = sender.as<ComboBox>().SelectedIndex();
                    if (idx >= 0 && idx <= 1)
                    {
                        widgetCfg->mode = static_cast<WidgetMode>(idx);
                        applyWidgetConfigFromUi();
                    }
                });
            }
            if (widgetCtrls.WidgetBlurSlider)
            {
                widgetCtrls.WidgetBlurSlider.ValueChanged([widgetCfg, widgetUiSyncing, widgetCtrls, applyWidgetConfigFromUi](auto const&, auto const& args)
                {
                    if (*widgetUiSyncing) return;
                    int32_t lvl = std::clamp<int32_t>(static_cast<int32_t>(std::lround(args.NewValue())), 0, 100);
                    if (lvl != widgetCfg->blurLevel)
                    {
                        widgetCfg->backdrop = WidgetBackdrop::Acrylic;
                        widgetCfg->blurLevel = lvl;
                        if (widgetCtrls.WidgetBlurValueText)
                            widgetCtrls.WidgetBlurValueText.Text(hstring{ std::to_wstring(lvl) + L"%" });
                        applyWidgetConfigFromUi();
                    }
                });
            }
            if (widgetCtrls.WidgetColsCombo)
            {
                widgetCtrls.WidgetColsCombo.SelectionChanged([widgetCfg, widgetUiSyncing, applyWidgetConfigFromUi](auto const& sender, auto const&)
                {
                    if (*widgetUiSyncing) return;
                    auto cb = sender.as<ComboBox>();
                    int idx = cb.SelectedIndex();
                    if (idx >= 0 && idx < static_cast<int>(cb.Items().Size()))
                    {
                        widgetCfg->cols = idx + 2;
                        applyWidgetConfigFromUi();
                    }
                });
            }
            if (widgetCtrls.WidgetRowsCombo)
            {
                widgetCtrls.WidgetRowsCombo.SelectionChanged([widgetCfg, widgetUiSyncing, applyWidgetConfigFromUi](auto const& sender, auto const&)
                {
                    if (*widgetUiSyncing) return;
                    auto cb = sender.as<ComboBox>();
                    int idx = cb.SelectedIndex();
                    if (idx >= 0 && idx < static_cast<int>(cb.Items().Size()))
                    {
                        widgetCfg->rows = idx + 2;
                        applyWidgetConfigFromUi();
                    }
                });
            }

            // Apps page instant offline render + silent incremental diff sync via WsaBridgeClient
            auto appsDq = Microsoft::UI::Dispatching::DispatcherQueue::GetForCurrentThread();
            auto appsLoading = std::make_shared<bool>(false);
            auto appsPendingRefresh = std::make_shared<bool>(false);
            auto appsPendingForceIcons = std::make_shared<bool>(false);
            auto lastAppsSig = std::make_shared<std::wstring>();
            auto currentInstalledApps = std::make_shared<std::vector<InstalledAppInfo>>();
            auto makeAppsSig = [](std::vector<InstalledAppInfo> const& apps, bool bridgeOk) -> std::wstring
            {
                std::wstring sig = bridgeOk ? L"1|" : L"0|";
                sig += std::to_wstring(apps.size());
                for (auto const& a : apps)
                {
                    sig += L";";
                    sig += a.packageName;
                    sig += L"|";
                    sig += a.label;
                    sig += L"|";
                    sig += a.version;
                    sig += L"|";
                    sig += std::to_wstring(a.sizeBytes);
                    sig += L"|";
                    sig += std::to_wstring(std::hash<std::wstring>{}(a.iconBase64));
                }
                return sig;
            };

            *refreshApps = [backend, appsCtrls, desktopWidget, appsDq, appsLoading, appsPendingRefresh, appsPendingForceIcons, lastAppsSig, currentInstalledApps, makeAppsSig, weakRefresh](bool forceIcons)
            {
                if (!backend)
                    return;
                if (*appsLoading)
                {
                    *appsPendingRefresh = true;
                    if (forceIcons) *appsPendingForceIcons = true;
                    return;
                }
                *appsLoading = true;
                *appsPendingRefresh = false;
                *appsPendingForceIcons = false;

                std::thread([backend, appsCtrls, desktopWidget, appsDq, appsLoading, appsPendingRefresh, appsPendingForceIcons, lastAppsSig, currentInstalledApps, makeAppsSig, weakRefresh, forceIcons]()
                {
                    bool bridgeOk = false;
                    auto apps = backend->GetInstalledApps(forceIcons, &bridgeOk);
                    if (appsDq)
                    {
                        appsDq.TryEnqueue([backend, appsCtrls, desktopWidget, appsLoading, appsPendingRefresh, appsPendingForceIcons, lastAppsSig, currentInstalledApps, makeAppsSig, weakRefresh, apps = std::move(apps), bridgeOk]()
                        {
                            *currentInstalledApps = apps;
                            std::wstring sig = makeAppsSig(apps, bridgeOk);
                            if (sig != *lastAppsSig)
                            {
                                *lastAppsSig = sig;
                                PopulateAppsList(appsCtrls, apps, bridgeOk, backend);
                                if (desktopWidget)
                                    desktopWidget->SetInstalledApps(apps);
                            }
                            *appsLoading = false;
                            if (*appsPendingRefresh)
                            {
                                bool nextForce = *appsPendingForceIcons;
                                *appsPendingRefresh = false;
                                *appsPendingForceIcons = false;
                                if (auto fn = weakRefresh.lock())
                                    (*fn)(nextForce);
                            }
                        });
                    }
                    else
                    {
                        *appsLoading = false;
                    }
                }).detach();
            };

            if (appsCtrls.RefreshButton)
            {
                appsCtrls.RefreshButton.Click([refreshApps](auto const&, auto const&)
                {
                    (*refreshApps)(true);
                });
            }

            {
                auto offlineInitial = WsaAppsStore::LoadOfflineMerged();
                if (!offlineInitial.empty())
                {
                    *currentInstalledApps = offlineInitial;
                    *lastAppsSig = makeAppsSig(offlineInitial, false);
                    PopulateAppsList(appsCtrls, offlineInitial, false, backend);
                    if (desktopWidget)
                        desktopWidget->SetInstalledApps(offlineInitial);
                }
            }
            (*refreshApps)(false);

            if (backend && appsDq)
            {
                auto appsTok = backend->OnAppsChanged([appsDq, refreshApps]()
                {
                    appsDq.TryEnqueue([refreshApps]()
                    {
                        (*refreshApps)(true);
                    });
                });
                auto vmTok = backend->OnVmStateChanged([appsDq, syncVmNotice](VmState state)
                {
                    appsDq.TryEnqueue([syncVmNotice, state]()
                    {
                        syncVmNotice(state);
                    });
                });
                window.Closed([backend, appsTok, vmTok](auto const&, auto const&)
                {
                    backend->OffAppsChanged(appsTok);
                    backend->OffVmStateChanged(vmTok);
                });
            }

            // ==================================================================
            // Chrome Top Tab Strip + Bidirectional Tear-Off & Home Dock System
            //  - Any movable page (应用/组件/系统/高级设置/关于) can be dragged DOWN
            //    from the top Chrome tab strip to dock under OpenWsa on 主页
            //    (disappearing immediately from the top strip!)
            //  - Any docked page inside Home's Row 2 sub-box can be dragged UP
            //    (or clicked via ↑) to restore back into the top Chrome tab strip!
            // ==================================================================
            struct TabMeta { std::wstring id; std::wstring title; std::wstring glyph; };
            auto tabCatalog = std::make_shared<std::unordered_map<std::wstring, TabMeta>>(std::unordered_map<std::wstring, TabMeta>{
                { L"home",     { L"home",     openwsa::i18n::Tr(L"主页"),     L"\uE80F" } },
                { L"apps",     { L"apps",     openwsa::i18n::Tr(L"应用"),     L"\uE71D" } },
                { L"widget",   { L"widget",   openwsa::i18n::Tr(L"组件"),     L"\uE74C" } },
                { L"system",   { L"system",   openwsa::i18n::Tr(L"系统"),     L"\uE7F4" } },
                { L"advanced", { L"advanced", openwsa::i18n::Tr(L"高级设置"), L"\uE713" } },
                { L"about",    { L"about",    openwsa::i18n::Tr(L"关于"),     L"\uE946" } },
            });

            auto makeTabIcon = [tabCatalog](std::wstring const& id, double sizeOverride = 0.0) -> UIElement
            {
                if (id == L"home")
                    return MakeOpenWsaHomeIcon(sizeOverride > 0.0 ? sizeOverride : 17.5);
                std::wstring g = L"\uE713";
                if (auto it = tabCatalog->find(id); it != tabCatalog->end())
                    g = it->second.glyph;
                double sz = sizeOverride > 0.0 ? sizeOverride : (id == L"widget" ? 17.5 : 16.0);
                return UIElement{ MakeFluentIcon(g.c_str(), sz) };
            };

            auto getPageElement = [pageHome, pageApps, pageWidget, pageSystem, pageAdvanced, pageAbout](std::wstring const& id) -> UIElement
            {
                if (id == L"home") return pageHome;
                if (id == L"apps") return pageApps;
                if (id == L"widget") return pageWidget;
                if (id == L"system") return pageSystem;
                if (id == L"advanced") return pageAdvanced;
                if (id == L"about") return pageAbout;
                return pageHome;
            };

            auto detachPageSafely = [contentHost, homeCtrls](UIElement const& el)
            {
                if (!el) return;
                uint32_t idx = 0;
                if (contentHost && contentHost.Children().IndexOf(el, idx))
                    contentHost.Children().RemoveAt(idx);
                if (homeCtrls.DockedContentHost && homeCtrls.DockedContentHost.Children().IndexOf(el, idx))
                    homeCtrls.DockedContentHost.Children().RemoveAt(idx);
            };

            auto setPageCompactMode = [getPageElement, appsCtrls](std::wstring const& id, bool compact)
            {
                if (id == L"apps")
                {
                    if (appsCtrls.PageTitleText)
                        appsCtrls.PageTitleText.Visibility(compact ? Visibility::Collapsed : Visibility::Visible);
                    if (appsCtrls.HeaderGrid)
                        appsCtrls.HeaderGrid.Padding(compact ? Thickness{ 14.0, 6.0, 22.0, 6.0 } : Thickness{ kMediumMargin, 6.0, 28.0, 6.0 });
                    if (appsCtrls.ListPanel)
                        appsCtrls.ListPanel.Margin(compact ? Thickness{ 12.0, 4.0, 22.0, 12.0 } : Thickness{ kMediumMargin, 4.0, 28.0, kLargeMargin });
                    return;
                }
                auto el = getPageElement(id);
                if (auto sv = el.try_as<ScrollViewer>())
                {
                    sv.Margin(compact ? Thickness{ 0.0, 0.0, 0.0, 0.0 } : Thickness{ 0.0, kSmallMargin, 0.0, 0.0 });
                    if (auto sp = sv.Content().try_as<StackPanel>())
                    {
                        sp.Margin(compact ? Thickness{ 14.0, 8.0, 22.0, 14.0 } : Thickness{ kMediumMargin, 0.0, 28.0, kLargeMargin });
                        if (sp.Children().Size() > 0)
                        {
                            if (auto hdr = sp.Children().GetAt(0).try_as<FrameworkElement>())
                                hdr.Visibility(compact ? Visibility::Collapsed : Visibility::Visible);
                        }
                    }
                }
            };

            struct ChromeTabVisual
            {
                std::wstring id;
                std::wstring title;
                std::wstring glyph;
                Grid wrapper{ nullptr };
                Border body{ nullptr };
                Grid inner{ nullptr };
                Shapes::Path leftFillet{ nullptr };
                Shapes::Path rightFillet{ nullptr };
                Border rightSep{ nullptr };
                UIElement iconEl{ nullptr };
                TextBlock titleTb{ nullptr };
                TextBlock dropTitleTb{ nullptr };
                double measuredTextW{ 32.0 };
                bool hovered{ false };
            };

            auto tabLayout = std::make_shared<TabLayout>(LoadSavedTabLayout());
            trayCtx->topTabCount = static_cast<int>(tabLayout->topTabs.size());

            auto chromeTabs = std::make_shared<std::vector<ChromeTabVisual>>();
            auto dockedChromeTabs = std::make_shared<std::vector<ChromeTabVisual>>();
            auto activeTabId = std::make_shared<std::wstring>(L"home");
            auto activeDockedId = std::make_shared<std::wstring>(
                tabLayout->dockedTabs.empty() ? std::wstring{} : tabLayout->dockedTabs.front());
            auto chromeIsLight = std::make_shared<bool>(false);
            auto chromeAccentColor = std::make_shared<Windows::UI::Color>(Windows::UI::Color{ 255, 0, 120, 212 });
            auto tabSlotW = std::make_shared<double>(164.0);
            auto dockedSlotW = std::make_shared<double>(140.0);

            auto dragTabIdx = std::make_shared<int>(-1);
            auto dragStarted = std::make_shared<bool>(false);
            auto dragTearingOff = std::make_shared<bool>(false);
            auto dragOrigActiveTab = std::make_shared<std::wstring>(L"home");
            auto dragStartX = std::make_shared<double>(0.0);
            auto dragStartY = std::make_shared<double>(0.0);
            auto dragOrigLeft = std::make_shared<double>(0.0);
            auto dragCurrentLeft = std::make_shared<double>(0.0);

            auto dragDockedIdx = std::make_shared<int>(-1);
            auto dragDockedStarted = std::make_shared<bool>(false);
            auto dragDockedUndocking = std::make_shared<bool>(false);
            auto dragDockedStartX = std::make_shared<double>(0.0);
            auto dragDockedStartY = std::make_shared<double>(0.0);
            auto dragDockedOrigLeft = std::make_shared<double>(0.0);
            auto dragDockedCurrentLeft = std::make_shared<double>(0.0);
            auto dragDockedLastX = std::make_shared<double>(0.0);

            auto uiDqTabs = Microsoft::UI::Dispatching::DispatcherQueue::GetForCurrentThread();

            // Real seamless single-border downward expansion on narrow icon-only inactive tabs (after 750ms dwell!):
            struct DropExpandState
            {
                std::wstring hoveredId;
                std::wstring expandedId;
                double extraH{ 0.0 };
                double targetExtraH{ 0.0 };
                DispatcherTimer dwellTimer{ nullptr };
                DispatcherTimer animTimer{ nullptr };
            };
            auto dropState = std::make_shared<DropExpandState>();
            dropState->dwellTimer = DispatcherTimer();
            dropState->dwellTimer.Interval(std::chrono::milliseconds(750));
            dropState->animTimer = DispatcherTimer();
            dropState->animTimer.Interval(std::chrono::milliseconds(16));

            auto layoutChromeTabs = std::make_shared<std::function<void()>>();
            auto layoutDockedTabs = std::make_shared<std::function<void()>>();
            auto rebuildTopTabs = std::make_shared<std::function<void()>>();
            auto rebuildDockedTabs = std::make_shared<std::function<void()>>();
            auto selectDockedTab = std::make_shared<std::function<void(std::wstring const&, bool)>>();
            auto switchTo = std::make_shared<std::function<void(std::wstring const&, bool)>>();

            auto showFloatingGhost = [floatingDragGhost, ghostIconHost, ghostTitleText, chromeIsLight, tabCatalog, makeTabIcon](std::wstring const& id, double rootX, double rootY)
            {
                const bool isLight = *chromeIsLight;
                // Same calm frosted glass texture as the top titlebar & Chrome tabs (ZERO blue border, ZERO hint text!)
                floatingDragGhost.Background(SolidColorBrush(isLight
                    ? Windows::UI::Color{ 225, 248, 250, 254 }
                    : Windows::UI::Color{ 218, 36, 38, 46 }));
                floatingDragGhost.BorderBrush(SolidColorBrush(isLight
                    ? Windows::UI::Color{ 44, 0, 0, 0 }
                    : Windows::UI::Color{ 52, 255, 255, 255 }));

                const auto fgColor = isLight
                    ? Windows::UI::Color{ 242, 20, 22, 26 }
                    : Windows::UI::Color{ 245, 246, 248, 252 };

                ghostIconHost.Children().Clear();
                auto ic = makeTabIcon(id, 15.5);
                if (auto fi = ic.try_as<FontIcon>())
                    fi.Foreground(SolidColorBrush(fgColor));
                ghostIconHost.Children().Append(ic);

                std::wstring title = id;
                if (auto it = tabCatalog->find(id); it != tabCatalog->end())
                    title = it->second.title;
                ghostTitleText.Text(hstring{ title });
                ghostTitleText.Foreground(SolidColorBrush(fgColor));

                Canvas::SetLeft(floatingDragGhost, (std::max)(8.0, rootX - 48.0));
                Canvas::SetTop(floatingDragGhost, (std::max)(4.0, rootY - 17.0));
                floatingDragGhost.Visibility(Visibility::Visible);
            };

            auto hideDragVisuals = [floatingDragGhost, topBarDropHint, homeCtrls]()
            {
                floatingDragGhost.Visibility(Visibility::Collapsed);
                topBarDropHint.Visibility(Visibility::Collapsed);
                if (homeCtrls.DockDropOverlay)
                    homeCtrls.DockDropOverlay.Visibility(Visibility::Collapsed);
            };

            // Neutral translucent glass drop highlight matching top titlebar / min-max-close texture (ZERO blue border, ZERO text!)
            auto showHomeDropZone = [homeCtrls, chromeIsLight]()
            {
                if (!homeCtrls.DockDropOverlay) return;
                const bool isLight = *chromeIsLight;
                homeCtrls.DockDropOverlay.Background(SolidColorBrush(isLight
                    ? Windows::UI::Color{ 26, 0, 0, 0 }
                    : Windows::UI::Color{ 34, 255, 255, 255 }));
                homeCtrls.DockDropOverlay.BorderBrush(SolidColorBrush(isLight
                    ? Windows::UI::Color{ 42, 0, 0, 0 }
                    : Windows::UI::Color{ 52, 255, 255, 255 }));
                homeCtrls.DockDropOverlay.Visibility(Visibility::Visible);
            };

            auto showTopBarDropZone = [topBarDropHint, rootGrid, chromeIsLight, window, mainHwndBox]()
            {
                const bool isLight = *chromeIsLight;
                double rootW = rootGrid.ActualWidth();
                if (rootW <= 0.0) rootW = 1120.0;
                double dpiScale = 1.0;
                if (*mainHwndBox)
                {
                    UINT dpi = GetDpiForWindow(*mainHwndBox);
                    if (dpi > 0) dpiScale = static_cast<double>(dpi) / 96.0;
                }
                double captionW = 138.0;
                try
                {
                    double ri = static_cast<double>(window.AppWindow().TitleBar().RightInset()) / dpiScale;
                    if (ri >= 100.0 && ri <= 260.0) captionW = ri;
                }
                catch (...) {}
                topBarDropHint.Width((std::max)(220.0, rootW - captionW - 24.0));
                Canvas::SetLeft(topBarDropHint, 8.0);
                topBarDropHint.Background(SolidColorBrush(isLight
                    ? Windows::UI::Color{ 26, 0, 0, 0 }
                    : Windows::UI::Color{ 34, 255, 255, 255 }));
                topBarDropHint.BorderBrush(SolidColorBrush(isLight
                    ? Windows::UI::Color{ 42, 0, 0, 0 }
                    : Windows::UI::Color{ 52, 255, 255, 255 }));
                topBarDropHint.Visibility(Visibility::Visible);
            };

            dropState->animTimer.Tick([dropState, layoutChromeTabs](auto const&, auto const&)
            {
                const double diff = dropState->targetExtraH - dropState->extraH;
                if (std::abs(diff) < 0.6)
                {
                    dropState->extraH = dropState->targetExtraH;
                    if (dropState->extraH <= 0.1)
                        dropState->expandedId.clear();
                    dropState->animTimer.Stop();
                    if (*layoutChromeTabs) (*layoutChromeTabs)();
                    return;
                }
                dropState->extraH += diff * 0.30;
                if (*layoutChromeTabs) (*layoutChromeTabs)();
            });

            auto hideDropFlap = [dropState]()
            {
                dropState->dwellTimer.Stop();
                dropState->hoveredId.clear();
                dropState->targetExtraH = 0.0;
                if (dropState->extraH > 0.1)
                    dropState->animTimer.Start();
            };

            dropState->dwellTimer.Tick([dropState, chromeTabs, activeTabId, dragStarted](auto const&, auto const&)
            {
                dropState->dwellTimer.Stop();
                if (*dragStarted || dropState->hoveredId.empty()) return;
                if (dropState->hoveredId == *activeTabId) return;

                bool titleIsHidden = false;
                for (auto const& t : *chromeTabs)
                {
                    if (t.id == dropState->hoveredId)
                    {
                        titleIsHidden = (t.titleTb && t.titleTb.Visibility() == Visibility::Collapsed);
                        break;
                    }
                }
                if (!titleIsHidden) return;

                dropState->expandedId = dropState->hoveredId;
                dropState->targetExtraH = 29.0;
                dropState->animTimer.Start();
            });

            auto makeConcaveFillet = [](bool isLeft) -> Shapes::Path
            {
                wchar_t const* xaml = isLeft
                    ? L"<Path xmlns='http://schemas.microsoft.com/winfx/2006/xaml/presentation' Width='8' Height='8' Data='M 0,8 A 8,8 0 0 0 8,0 L 8,8 Z'/>"
                    : L"<Path xmlns='http://schemas.microsoft.com/winfx/2006/xaml/presentation' Width='8' Height='8' Data='M 0,0 A 8,8 0 0 0 8,8 L 0,8 Z'/>";
                try
                {
                    if (auto p = XamlReader::Load(xaml).try_as<Shapes::Path>())
                    {
                        p.HorizontalAlignment(isLeft ? HorizontalAlignment::Left : HorizontalAlignment::Right);
                        p.VerticalAlignment(VerticalAlignment::Bottom);
                        p.IsHitTestVisible(false);
                        return p;
                    }
                }
                catch (...) {}
                return nullptr;
            };

            auto updateTitlebarDragRects = [window, rootGrid, chromeTabs, tabSlotW, mainHwndBox]()
            {
                try
                {
                    double rootW = rootGrid.ActualWidth();
                    if (rootW <= 0.0) return;
                    double dpiScale = 1.0;
                    if (*mainHwndBox)
                    {
                        UINT dpi = GetDpiForWindow(*mainHwndBox);
                        if (dpi > 0) dpiScale = static_cast<double>(dpi) / 96.0;
                    }
                    auto tb = window.AppWindow().TitleBar();
                    double rightInsetDip = static_cast<double>(tb.RightInset()) / dpiScale;
                    if (rightInsetDip < 120.0) rightInsetDip = 138.0;

                    double tabsEndDip = 8.0 + static_cast<double>(chromeTabs->size()) * (*tabSlotW);
                    double dragStartDip = std::min(tabsEndDip + 4.0, std::max(0.0, rootW - rightInsetDip));
                    double dragWidthDip = std::max(0.0, rootW - rightInsetDip - dragStartDip);

                    winrt::Windows::Graphics::RectInt32 rect{};
                    rect.X = static_cast<int32_t>(std::lround(dragStartDip * dpiScale));
                    rect.Y = 0;
                    rect.Width = static_cast<int32_t>(std::lround(dragWidthDip * dpiScale));
                    rect.Height = static_cast<int32_t>(std::lround(42.0 * dpiScale));
                    if (rect.Width > 0)
                        tb.SetDragRectangles({ rect });
                    else
                        tb.SetDragRectangles({});
                }
                catch (...) {}
            };

            *layoutChromeTabs = [rootGrid, window, contentSurface, chromeTabs, activeTabId, chromeIsLight, chromeAccentColor, tabSlotW, dragTabIdx, dragStarted, dragTearingOff, dragCurrentLeft, mainHwndBox, updateTitlebarDragRects, dropState]()
            {
                const bool isLight = *chromeIsLight;
                const auto activeSurfaceColor = isLight
                    ? Windows::UI::Color{ 122, 252, 253, 255 }
                    : Windows::UI::Color{ 118, 28, 30, 36 };
                const auto hoverColor = isLight
                    ? Windows::UI::Color{ 36, 0, 0, 0 }
                    : Windows::UI::Color{ 44, 255, 255, 255 };
                const auto expandedSurfaceColor = isLight
                    ? Windows::UI::Color{ 238, 236, 240, 248 }
                    : Windows::UI::Color{ 238, 44, 46, 54 };
                const auto sepColor = isLight
                    ? Windows::UI::Color{ 48, 0, 0, 0 }
                    : Windows::UI::Color{ 56, 255, 255, 255 };
                const auto activeFg = isLight
                    ? Windows::UI::Color{ 245, 18, 20, 24 }
                    : Windows::UI::Color{ 248, 246, 248, 252 };
                const auto inactiveFg = isLight
                    ? Windows::UI::Color{ 195, 42, 46, 54 }
                    : Windows::UI::Color{ 198, 212, 216, 226 };
                auto accentFgBrush = SolidColorBrush(*chromeAccentColor);

                contentSurface.Background(SolidColorBrush(activeSurfaceColor));

                double rootW = rootGrid.ActualWidth();
                if (rootW <= 0.0) rootW = 1120.0;
                double dpiScale = 1.0;
                if (*mainHwndBox)
                {
                    UINT dpi = GetDpiForWindow(*mainHwndBox);
                    if (dpi > 0) dpiScale = static_cast<double>(dpi) / 96.0;
                }
                double captionW = 138.0;
                try
                {
                    double ri = static_cast<double>(window.AppWindow().TitleBar().RightInset()) / dpiScale;
                    if (ri >= 100.0 && ri <= 260.0) captionW = ri;
                }
                catch (...) {}

                const size_t n = chromeTabs->size();
                if (n == 0) return;
                // Always keep >= 140px clean draggable empty titlebar space on the right like Chrome/Edge!
                // Allow wider slots up to 184px so English/Japanese/European tab titles always display cleanly.
                const double availStripW = std::max(76.0 * static_cast<double>(n), rootW - captionW - 148.0);
                double maxMeasuredTextW = 24.0;
                for (auto const& item : *chromeTabs)
                    maxMeasuredTextW = std::max(maxMeasuredTextW, item.measuredTextW);
                const double idealSlotW = std::clamp(24.0 + 18.0 + 12.0 + maxMeasuredTextW, 138.0, 184.0);
                const double slotW = std::clamp(availStripW / static_cast<double>(n), 76.0, idealSlotW);
                *tabSlotW = slotW;

                const bool showAllInactiveTitles = (slotW >= 96.0);

                auto activeBrush = SolidColorBrush(activeSurfaceColor);
                auto hoverBrush = SolidColorBrush(hoverColor);
                auto clearBrush = SolidColorBrush(Windows::UI::Color{ 0, 0, 0, 0 });
                auto sepBrush = SolidColorBrush(sepColor);
                auto activeFgBrush = SolidColorBrush(activeFg);
                auto inactiveFgBrush = SolidColorBrush(inactiveFg);

                for (size_t i = 0; i < n; ++i)
                {
                    auto& t = (*chromeTabs)[i];
                    const bool isActive = (t.id == *activeTabId);
                    const bool isBeingDragged = (*dragTabIdx == static_cast<int>(i) && *dragStarted);
                    const bool isTearingThis = (isBeingDragged && *dragTearingOff);
                    const bool isExpanded = (!isActive && !dropState->expandedId.empty() && dropState->expandedId == t.id && dropState->extraH > 0.1);
                    const double tabH = 35.0 + (isExpanded ? dropState->extraH : 0.0);

                    t.wrapper.Width(slotW + 16.0);
                    t.wrapper.Height(tabH);
                    t.wrapper.Opacity(isTearingThis ? 0.28 : 1.0);
                    Canvas::SetTop(t.wrapper, 7.0);
                    if (isBeingDragged && !isTearingThis)
                    {
                        Canvas::SetLeft(t.wrapper, *dragCurrentLeft);
                        Canvas::SetZIndex(t.wrapper, 45);
                    }
                    else
                    {
                        Canvas::SetLeft(t.wrapper, 8.0 + static_cast<double>(i) * slotW - 8.0);
                        Canvas::SetZIndex(t.wrapper, isExpanded ? 40 : (isActive ? 15 : 2));
                    }

                    if (isActive && !isTearingThis)
                    {
                        t.body.Background(activeBrush);
                        t.body.CornerRadius(CornerRadius{ 9.0, 9.0, 0.0, 0.0 });
                        if (t.leftFillet)
                        {
                            t.leftFillet.Fill(activeBrush);
                            t.leftFillet.Visibility(Visibility::Visible);
                        }
                        if (t.rightFillet)
                        {
                            t.rightFillet.Fill(activeBrush);
                            t.rightFillet.Visibility(Visibility::Visible);
                        }
                    }
                    else
                    {
                        if (isExpanded)
                        {
                            const double u = std::clamp(dropState->extraH / 29.0, 0.0, 1.0);
                            auto lerpByte = [u](uint8_t a, uint8_t b) -> uint8_t
                            {
                                return static_cast<uint8_t>(std::clamp(std::lround(a + (b - a) * u), 0l, 255l));
                            };
                            Windows::UI::Color blended{
                                lerpByte(hoverColor.A, expandedSurfaceColor.A),
                                lerpByte(hoverColor.R, expandedSurfaceColor.R),
                                lerpByte(hoverColor.G, expandedSurfaceColor.G),
                                lerpByte(hoverColor.B, expandedSurfaceColor.B)
                            };
                            t.body.Background(SolidColorBrush(blended));
                        }
                        else
                        {
                            t.body.Background(t.hovered ? hoverBrush : clearBrush);
                        }
                        t.body.CornerRadius(CornerRadius{ 8.0, 8.0, 8.0, 8.0 });
                        if (t.leftFillet) t.leftFillet.Visibility(Visibility::Collapsed);
                        if (t.rightFillet) t.rightFillet.Visibility(Visibility::Collapsed);
                    }

                    bool showSep = false;
                    if (!isActive && !t.hovered && !isExpanded && i + 1 < n)
                    {
                        auto const& nxt = (*chromeTabs)[i + 1];
                        if (nxt.id != *activeTabId && !nxt.hovered)
                            showSep = true;
                    }
                    if (t.rightSep)
                    {
                        t.rightSep.Background(sepBrush);
                        t.rightSep.Visibility(showSep ? Visibility::Visible : Visibility::Collapsed);
                    }

                    if (auto fi = t.iconEl.try_as<FontIcon>())
                        fi.Foreground(isActive ? activeFgBrush : inactiveFgBrush);
                    else if (auto fe = t.iconEl.try_as<FrameworkElement>())
                        fe.Opacity(isActive ? 1.0 : 0.78);
                    t.titleTb.Foreground(isActive ? activeFgBrush : inactiveFgBrush);

                    t.body.Height(tabH);
                    if (t.inner)
                        t.inner.HorizontalAlignment(HorizontalAlignment::Stretch);
                    t.body.Padding(Thickness{ 12.0, 0.0, 8.0, 0.0 });

                    if (isActive)
                    {
                        t.titleTb.Visibility(Visibility::Collapsed);
                        if (t.dropTitleTb) t.dropTitleTb.Visibility(Visibility::Collapsed);
                        ToolTipService::SetToolTip(t.body, nullptr);
                    }
                    else
                    {
                        t.titleTb.Visibility(showAllInactiveTitles ? Visibility::Visible : Visibility::Collapsed);
                        if (t.dropTitleTb)
                        {
                            if (!showAllInactiveTitles && isExpanded && dropState->extraH > 6.0)
                            {
                                t.dropTitleTb.Foreground(accentFgBrush);
                                t.dropTitleTb.Opacity(std::clamp((dropState->extraH - 6.0) / 16.0, 0.0, 1.0));
                                t.dropTitleTb.Visibility(Visibility::Visible);
                            }
                            else
                            {
                                t.dropTitleTb.Visibility(Visibility::Collapsed);
                            }
                        }
                        ToolTipService::SetToolTip(t.body, nullptr);
                    }
                }

                updateTitlebarDragRects();
            };

            auto syncPageBeforeShow = [backend, syncVmNotice, syncWidgetControlsFromCfg, refreshApps](std::wstring const& id)
            {
                if (id == L"widget")
                    syncWidgetControlsFromCfg();
                else if (id == L"system")
                {
                    if (backend) syncVmNotice(backend->GetVmState());
                }
                else if (id == L"apps")
                    (*refreshApps)(false);
            };

            auto commitDockToHome = [tabLayout, trayCtx, activeDockedId, rebuildTopTabs, rebuildDockedTabs, switchTo, hideDragVisuals](std::wstring const& id)
            {
                hideDragVisuals();
                if (id == L"home") return;
                auto it = std::find(tabLayout->topTabs.begin(), tabLayout->topTabs.end(), id);
                if (it != tabLayout->topTabs.end())
                    tabLayout->topTabs.erase(it);
                if (std::find(tabLayout->dockedTabs.begin(), tabLayout->dockedTabs.end(), id) == tabLayout->dockedTabs.end())
                    tabLayout->dockedTabs.push_back(id);
                *activeDockedId = id;
                trayCtx->topTabCount = static_cast<int>(tabLayout->topTabs.size());
                SaveTabLayout(*tabLayout);
                if (*rebuildTopTabs) (*rebuildTopTabs)();
                if (*rebuildDockedTabs) (*rebuildDockedTabs)();
                if (*switchTo) (*switchTo)(L"home", false);
            };

            auto commitUndockToTop = [tabLayout, trayCtx, activeDockedId, rebuildTopTabs, rebuildDockedTabs, switchTo, hideDragVisuals](std::wstring const& id, int insertIdx)
            {
                hideDragVisuals();
                if (id == L"home") return;
                auto it = std::find(tabLayout->dockedTabs.begin(), tabLayout->dockedTabs.end(), id);
                if (it != tabLayout->dockedTabs.end())
                    tabLayout->dockedTabs.erase(it);
                if (std::find(tabLayout->topTabs.begin(), tabLayout->topTabs.end(), id) == tabLayout->topTabs.end())
                {
                    int clamped = std::clamp<int>(insertIdx, 0, static_cast<int>(tabLayout->topTabs.size()));
                    tabLayout->topTabs.insert(tabLayout->topTabs.begin() + clamped, id);
                }
                if (*activeDockedId == id)
                    *activeDockedId = tabLayout->dockedTabs.empty() ? std::wstring{} : tabLayout->dockedTabs.front();
                trayCtx->topTabCount = static_cast<int>(tabLayout->topTabs.size());
                SaveTabLayout(*tabLayout);
                if (*rebuildDockedTabs) (*rebuildDockedTabs)();
                if (*rebuildTopTabs) (*rebuildTopTabs)();
                if (*switchTo) (*switchTo)(id, false);
            };

            *layoutDockedTabs = [homeCtrls, dockedChromeTabs, activeDockedId, chromeIsLight, dockedSlotW, dragDockedIdx, dragDockedStarted, dragDockedUndocking, dragDockedCurrentLeft]()
            {
                if (!homeCtrls.DockedSubBox || !homeCtrls.DockedContentSurface) return;
                const size_t n = dockedChromeTabs->size();
                if (n == 0)
                {
                    homeCtrls.DockedSubBox.Visibility(Visibility::Collapsed);
                    return;
                }
                homeCtrls.DockedSubBox.Visibility(Visibility::Visible);

                const bool isLight = *chromeIsLight;
                // Calm translucent glass surface matching the top titlebar / Chrome tab aesthetic (ZERO blue borders!)
                const auto dockedSurfaceColor = isLight
                    ? Windows::UI::Color{ 142, 254, 254, 255 }
                    : Windows::UI::Color{ 112, 22, 24, 30 };
                const auto hoverColor = isLight
                    ? Windows::UI::Color{ 32, 0, 0, 0 }
                    : Windows::UI::Color{ 38, 255, 255, 255 };
                const auto sepColor = isLight
                    ? Windows::UI::Color{ 44, 0, 0, 0 }
                    : Windows::UI::Color{ 50, 255, 255, 255 };
                const auto activeFg = isLight
                    ? Windows::UI::Color{ 245, 18, 20, 24 }
                    : Windows::UI::Color{ 248, 246, 248, 252 };
                const auto inactiveFg = isLight
                    ? Windows::UI::Color{ 190, 48, 52, 60 }
                    : Windows::UI::Color{ 192, 208, 212, 222 };

                auto activeBrush = SolidColorBrush(dockedSurfaceColor);
                auto hoverBrush = SolidColorBrush(hoverColor);
                auto clearBrush = SolidColorBrush(Windows::UI::Color{ 0, 0, 0, 0 });
                auto sepBrush = SolidColorBrush(sepColor);
                auto activeFgBrush = SolidColorBrush(activeFg);
                auto inactiveFgBrush = SolidColorBrush(inactiveFg);

                homeCtrls.DockedContentSurface.Background(activeBrush);

                double boxW = homeCtrls.DockedSubBox.ActualWidth();
                if (boxW <= 0.0) boxW = 920.0;
                const double availW = (std::max)(120.0, boxW - 16.0);
                const double slotW = std::clamp(availW / static_cast<double>(n), 76.0, 156.0);
                *dockedSlotW = slotW;

                double maxMeasuredTextW = 24.0;
                for (auto const& item : *dockedChromeTabs)
                    maxMeasuredTextW = (std::max)(maxMeasuredTextW, item.measuredTextW);
                const bool showTitles = (slotW >= (22.0 + 16.0 + 7.0 + maxMeasuredTextW));

                bool firstIsActive = (!dockedChromeTabs->empty() && (*dockedChromeTabs)[0].id == *activeDockedId && !(*dragDockedIdx == 0 && *dragDockedUndocking));
                homeCtrls.DockedContentSurface.CornerRadius(firstIsActive
                    ? CornerRadius{ 0.0, 10.0, 10.0, 10.0 }
                    : CornerRadius{ 10.0, 10.0, 10.0, 10.0 });

                for (size_t i = 0; i < n; ++i)
                {
                    auto& t = (*dockedChromeTabs)[i];
                    const bool isActive = (t.id == *activeDockedId);
                    const bool isBeingDragged = (*dragDockedIdx == static_cast<int>(i) && *dragDockedStarted);
                    const bool isUndockingThis = (isBeingDragged && *dragDockedUndocking);

                    t.wrapper.Width(slotW + 16.0);
                    t.wrapper.Height(34.0);
                    t.wrapper.Opacity(isUndockingThis ? 0.28 : 1.0);
                    Canvas::SetTop(t.wrapper, 2.0);
                    if (isBeingDragged && !isUndockingThis)
                    {
                        Canvas::SetLeft(t.wrapper, *dragDockedCurrentLeft);
                        Canvas::SetZIndex(t.wrapper, 45);
                    }
                    else
                    {
                        Canvas::SetLeft(t.wrapper, static_cast<double>(i) * slotW - 8.0);
                        Canvas::SetZIndex(t.wrapper, isActive ? 15 : 2);
                    }

                    if (isActive && !isUndockingThis)
                    {
                        t.body.Background(activeBrush);
                        t.body.CornerRadius(CornerRadius{ 9.0, 9.0, 0.0, 0.0 });
                        if (t.leftFillet)
                        {
                            t.leftFillet.Fill(activeBrush);
                            // Flush left edge when active tab is at slot 0; smooth concave fillet otherwise!
                            t.leftFillet.Visibility((i == 0 && !isBeingDragged) ? Visibility::Collapsed : Visibility::Visible);
                        }
                        if (t.rightFillet)
                        {
                            t.rightFillet.Fill(activeBrush);
                            t.rightFillet.Visibility(Visibility::Visible);
                        }
                    }
                    else
                    {
                        t.body.Background(t.hovered ? hoverBrush : clearBrush);
                        t.body.CornerRadius(CornerRadius{ 8.0, 8.0, 8.0, 8.0 });
                        if (t.leftFillet) t.leftFillet.Visibility(Visibility::Collapsed);
                        if (t.rightFillet) t.rightFillet.Visibility(Visibility::Collapsed);
                    }

                    bool showSep = false;
                    if (!isActive && !t.hovered && i + 1 < n)
                    {
                        auto const& nxt = (*dockedChromeTabs)[i + 1];
                        if (nxt.id != *activeDockedId && !nxt.hovered)
                            showSep = true;
                    }
                    if (t.rightSep)
                    {
                        t.rightSep.Background(sepBrush);
                        t.rightSep.Visibility(showSep ? Visibility::Visible : Visibility::Collapsed);
                    }

                    if (auto fi = t.iconEl.try_as<FontIcon>())
                        fi.Foreground(isActive ? activeFgBrush : inactiveFgBrush);
                    else if (auto fe = t.iconEl.try_as<FrameworkElement>())
                        fe.Opacity(isActive ? 1.0 : 0.78);
                    t.titleTb.Foreground(isActive ? activeFgBrush : inactiveFgBrush);
                    t.titleTb.Visibility(showTitles ? Visibility::Visible : Visibility::Collapsed);
                    ToolTipService::SetToolTip(t.body, nullptr);
                }
            };

            *selectDockedTab = [tabLayout, activeDockedId, homeCtrls, advCtrls, detachPageSafely, getPageElement, setPageCompactMode, syncPageBeforeShow, layoutDockedTabs](std::wstring const& id, bool /*unused*/)
            {
                if (!homeCtrls.DockedSubBox || !homeCtrls.DockedContentHost) return;
                if (tabLayout->dockedTabs.empty())
                {
                    homeCtrls.DockedContentHost.Children().Clear();
                    homeCtrls.DockedSubBox.Visibility(Visibility::Collapsed);
                    return;
                }
                std::wstring chosen = id;
                if (chosen.empty() || std::find(tabLayout->dockedTabs.begin(), tabLayout->dockedTabs.end(), chosen) == tabLayout->dockedTabs.end())
                    chosen = tabLayout->dockedTabs.front();
                if (*activeDockedId == L"advanced" && chosen != L"advanced")
                {
                    if (advCtrls.DeveloperExpander) advCtrls.DeveloperExpander.IsExpanded(false);
                    if (advCtrls.MemoryExpander) advCtrls.MemoryExpander.IsExpanded(false);
                    if (advCtrls.GraphicsExpander) advCtrls.GraphicsExpander.IsExpanded(false);
                    if (advCtrls.FocusExpander) advCtrls.FocusExpander.IsExpanded(false);
                    if (advCtrls.ExperimentalExpander) advCtrls.ExperimentalExpander.IsExpanded(false);
                }
                *activeDockedId = chosen;

                homeCtrls.DockedSubBox.Visibility(Visibility::Visible);
                homeCtrls.DockedContentHost.Children().Clear();
                auto el = getPageElement(chosen);
                detachPageSafely(el);
                setPageCompactMode(chosen, true);
                syncPageBeforeShow(chosen);
                homeCtrls.DockedContentHost.Children().Append(el);
                // Update tab styles IN-PLACE (never clears/destroys live tab visuals on click!)
                if (*layoutDockedTabs) (*layoutDockedTabs)();
            };

            *rebuildDockedTabs = [tabLayout, dockedChromeTabs, activeDockedId, homeCtrls, tabCatalog, makeTabIcon, makeConcaveFillet, layoutDockedTabs, rootGrid, tabSlotW, dockedSlotW, dragDockedIdx, dragDockedStarted, dragDockedUndocking, dragDockedStartX, dragDockedStartY, dragDockedOrigLeft, dragDockedCurrentLeft, dragDockedLastX, showFloatingGhost, showTopBarDropZone, hideDragVisuals, commitUndockToTop, selectDockedTab, uiDqTabs]()
            {
                if (!homeCtrls.DockedSubBox || !homeCtrls.DockedTabCanvas) return;
                homeCtrls.DockedTabCanvas.Children().Clear();
                dockedChromeTabs->clear();
                *dragDockedIdx = -1;
                *dragDockedStarted = false;
                *dragDockedUndocking = false;

                if (tabLayout->dockedTabs.empty())
                {
                    if (homeCtrls.DockedContentHost) homeCtrls.DockedContentHost.Children().Clear();
                    homeCtrls.DockedSubBox.Visibility(Visibility::Collapsed);
                    return;
                }

                if (activeDockedId->empty() || std::find(tabLayout->dockedTabs.begin(), tabLayout->dockedTabs.end(), *activeDockedId) == tabLayout->dockedTabs.end())
                    *activeDockedId = tabLayout->dockedTabs.front();

                homeCtrls.DockedSubBox.Visibility(Visibility::Visible);

                for (auto const& id : tabLayout->dockedTabs)
                {
                    auto it = tabCatalog->find(id);
                    if (it == tabCatalog->end()) continue;
                    auto const& meta = it->second;

                    ChromeTabVisual tv{};
                    tv.id = meta.id;
                    tv.title = meta.title;
                    tv.glyph = meta.glyph;

                    Grid wrapper;
                    wrapper.Height(34.0);

                    Border body;
                    body.Height(34.0);
                    body.VerticalAlignment(VerticalAlignment::Top);
                    body.Margin(Thickness{ 8.0, 0.0, 8.0, 0.0 });
                    body.Padding(Thickness{ 11.0, 0.0, 8.0, 0.0 });

                    Grid inner;
                    inner.Height(34.0);
                    inner.HorizontalAlignment(HorizontalAlignment::Stretch);
                    inner.VerticalAlignment(VerticalAlignment::Center);
                    ColumnDefinition ic0, ic1;
                    ic0.Width(GridLength{ 16.0, GridUnitType::Pixel });
                    ic1.Width(GridLength{ 1.0, GridUnitType::Star });
                    inner.ColumnDefinitions().Append(ic0);
                    inner.ColumnDefinitions().Append(ic1);

                    UIElement iconEl = makeTabIcon(meta.id, 14.5);
                    Grid iconBox;
                    iconBox.Width(16.0);
                    iconBox.Height(16.0);
                    iconBox.HorizontalAlignment(HorizontalAlignment::Center);
                    iconBox.VerticalAlignment(VerticalAlignment::Center);
                    if (auto fe = iconEl.try_as<FrameworkElement>())
                    {
                        fe.HorizontalAlignment(HorizontalAlignment::Center);
                        fe.VerticalAlignment(VerticalAlignment::Center);
                    }
                    iconBox.Children().Append(iconEl);
                    Grid::SetColumn(iconBox, 0);
                    inner.Children().Append(iconBox);

                    TextBlock titleTb;
                    titleTb.Text(hstring{ meta.title });
                    titleTb.FontSize(12.5);
                    titleTb.Margin(Thickness{ 7.0, 0.0, 4.0, 0.0 });
                    titleTb.VerticalAlignment(VerticalAlignment::Center);
                    titleTb.TextWrapping(TextWrapping::NoWrap);
                    titleTb.Measure(Windows::Foundation::Size{ 1000.0f, 36.0f });
                    tv.measuredTextW = (std::max)(24.0, static_cast<double>(titleTb.DesiredSize().Width));
                    Grid::SetColumn(titleTb, 1);
                    inner.Children().Append(titleTb);

                    body.Child(inner);
                    wrapper.Children().Append(body);

                    auto leftFillet = makeConcaveFillet(true);
                    auto rightFillet = makeConcaveFillet(false);
                    if (leftFillet) wrapper.Children().Append(leftFillet);
                    if (rightFillet) wrapper.Children().Append(rightFillet);

                    Border rightSep;
                    rightSep.Width(1.0);
                    rightSep.Height(15.0);
                    rightSep.HorizontalAlignment(HorizontalAlignment::Right);
                    rightSep.VerticalAlignment(VerticalAlignment::Top);
                    rightSep.Margin(Thickness{ 0, 9.5, 7.0, 0 });
                    rightSep.IsHitTestVisible(false);
                    wrapper.Children().Append(rightSep);

                    tv.wrapper = wrapper;
                    tv.body = body;
                    tv.inner = inner;
                    tv.leftFillet = leftFillet;
                    tv.rightFillet = rightFillet;
                    tv.rightSep = rightSep;
                    tv.iconEl = iconEl;
                    tv.titleTb = titleTb;

                    std::wstring tabId = meta.id;

                    body.PointerEntered([tabId, dockedChromeTabs, layoutDockedTabs](auto const&, auto const&)
                    {
                        for (auto& item : *dockedChromeTabs)
                            if (item.id == tabId) item.hovered = true;
                        if (*layoutDockedTabs) (*layoutDockedTabs)();
                    });
                    body.PointerExited([tabId, dockedChromeTabs, layoutDockedTabs](auto const&, auto const&)
                    {
                        for (auto& item : *dockedChromeTabs)
                            if (item.id == tabId) item.hovered = false;
                        if (*layoutDockedTabs) (*layoutDockedTabs)();
                    });

                    // Identical physics to top Chrome tabs:
                    //  - Click switches immediately in-place (NEVER bounces back up!)
                    //  - Horizontal drag reorders left/right inside sub-box tab strip
                    //  - Deliberate UPWARD drag (dy < -44px) pops cleanly back up into the top Chrome tab strip!
                    body.PointerPressed([tabId, body, rootGrid, dockedChromeTabs, selectDockedTab, dragDockedIdx, dragDockedStarted, dragDockedUndocking, dragDockedStartX, dragDockedStartY, dragDockedOrigLeft, dragDockedCurrentLeft, dragDockedLastX, dockedSlotW](auto const&, Input::PointerRoutedEventArgs const& args)
                    {
                        auto pt = args.GetCurrentPoint(rootGrid);
                        if (!pt.Properties().IsLeftButtonPressed()) return;
                        if (*selectDockedTab) (*selectDockedTab)(tabId, false);

                        for (size_t idx = 0; idx < dockedChromeTabs->size(); ++idx)
                        {
                            if ((*dockedChromeTabs)[idx].id == tabId)
                            {
                                *dragDockedIdx = static_cast<int>(idx);
                                *dragDockedStarted = false;
                                *dragDockedUndocking = false;
                                *dragDockedStartX = pt.Position().X;
                                *dragDockedStartY = pt.Position().Y;
                                *dragDockedOrigLeft = static_cast<double>(idx) * (*dockedSlotW) - 8.0;
                                *dragDockedCurrentLeft = *dragDockedOrigLeft;
                                *dragDockedLastX = pt.Position().X;
                                try { body.CapturePointer(args.Pointer()); } catch (...) {}
                                break;
                            }
                        }
                        args.Handled(true);
                    });

                    body.PointerMoved([tabId, rootGrid, dockedChromeTabs, dragDockedIdx, dragDockedStarted, dragDockedUndocking, dragDockedStartX, dragDockedStartY, dragDockedOrigLeft, dragDockedCurrentLeft, dragDockedLastX, dockedSlotW, layoutDockedTabs, showFloatingGhost, showTopBarDropZone, hideDragVisuals](auto const&, Input::PointerRoutedEventArgs const& args)
                    {
                        if (*dragDockedIdx < 0 || static_cast<size_t>(*dragDockedIdx) >= dockedChromeTabs->size()) return;
                        if ((*dockedChromeTabs)[*dragDockedIdx].id != tabId) return;

                        auto pos = args.GetCurrentPoint(rootGrid).Position();
                        double dx = pos.X - (*dragDockedStartX);
                        double dy = pos.Y - (*dragDockedStartY);
                        *dragDockedLastX = pos.X;

                        if (!(*dragDockedStarted))
                        {
                            if (std::abs(dx) < 5.0 && std::abs(dy) < 5.0) return;
                            *dragDockedStarted = true;
                        }

                        // Deliberate upward drag (>44px) -> Undock back to top Chrome tab bar!
                        if (dy < -44.0)
                        {
                            *dragDockedUndocking = true;
                            showFloatingGhost(tabId, pos.X, pos.Y);
                            showTopBarDropZone();
                            if (*layoutDockedTabs) (*layoutDockedTabs)();
                            args.Handled(true);
                            return;
                        }

                        if (*dragDockedUndocking)
                        {
                            *dragDockedUndocking = false;
                            hideDragVisuals();
                        }

                        // Smooth horizontal reorder inside bottom Chrome tab strip!
                        const double slotW = *dockedSlotW;
                        const double maxLeft = static_cast<double>(dockedChromeTabs->size() - 1) * slotW - 8.0;
                        double newLeft = std::clamp((*dragDockedOrigLeft) + dx, -8.0, maxLeft);
                        *dragDockedCurrentLeft = newLeft;

                        double center = newLeft + 8.0 + slotW * 0.5;
                        int targetIdx = std::clamp<int>(static_cast<int>(std::floor(center / (std::max)(1.0, slotW))), 0, static_cast<int>(dockedChromeTabs->size()) - 1);
                        if (targetIdx != *dragDockedIdx)
                        {
                            std::swap((*dockedChromeTabs)[*dragDockedIdx], (*dockedChromeTabs)[targetIdx]);
                            *dragDockedIdx = targetIdx;
                        }

                        if (*layoutDockedTabs) (*layoutDockedTabs)();
                        args.Handled(true);
                    });

                    auto finishDockedDrag = [tabId, body, dockedChromeTabs, tabLayout, dragDockedIdx, dragDockedStarted, dragDockedUndocking, dragDockedLastX, tabSlotW, layoutDockedTabs, hideDragVisuals, commitUndockToTop, uiDqTabs]()
                    {
                        if (*dragDockedIdx < 0) return;
                        bool didDrag = *dragDockedStarted;
                        bool doUndock = *dragDockedUndocking;
                        double dropX = *dragDockedLastX;
                        *dragDockedIdx = -1;
                        *dragDockedStarted = false;
                        *dragDockedUndocking = false;
                        try { body.ReleasePointerCaptures(); } catch (...) {}
                        hideDragVisuals();

                        if (doUndock)
                        {
                            int insIdx = std::clamp<int>(
                                static_cast<int>(std::floor((dropX - 8.0) / (std::max)(1.0, *tabSlotW))),
                                0, static_cast<int>(tabLayout->topTabs.size()));
                            if (uiDqTabs)
                                uiDqTabs.TryEnqueue([commitUndockToTop, tabId, insIdx]() { commitUndockToTop(tabId, insIdx); });
                            else
                                commitUndockToTop(tabId, insIdx);
                            return;
                        }

                        if (didDrag)
                        {
                            tabLayout->dockedTabs.clear();
                            tabLayout->dockedTabs.reserve(dockedChromeTabs->size());
                            for (auto const& item : *dockedChromeTabs)
                                tabLayout->dockedTabs.push_back(item.id);
                            SaveTabLayout(*tabLayout);
                        }
                        if (*layoutDockedTabs) (*layoutDockedTabs)();
                    };

                    body.PointerReleased([finishDockedDrag](auto const&, Input::PointerRoutedEventArgs const& args)
                    {
                        finishDockedDrag();
                        args.Handled(true);
                    });
                    body.PointerCaptureLost([finishDockedDrag](auto const&, auto const&)
                    {
                        finishDockedDrag();
                    });

                    homeCtrls.DockedTabCanvas.Children().Append(wrapper);
                    dockedChromeTabs->push_back(std::move(tv));
                }

                if (*layoutDockedTabs) (*layoutDockedTabs)();
            };

            *switchTo = [contentHost, pageHome, tabLayout, activeTabId, activeDockedId, detachPageSafely, getPageElement, setPageCompactMode, syncPageBeforeShow, layoutChromeTabs, selectDockedTab, sysCtrls, advCtrls](std::wstring const& tag, bool collapseExpanders)
            {
                if (collapseExpanders)
                {
                    if (advCtrls.DeveloperExpander) advCtrls.DeveloperExpander.IsExpanded(false);
                    if (advCtrls.MemoryExpander) advCtrls.MemoryExpander.IsExpanded(false);
                    if (advCtrls.GraphicsExpander) advCtrls.GraphicsExpander.IsExpanded(false);
                    if (advCtrls.FocusExpander) advCtrls.FocusExpander.IsExpanded(false);
                    if (advCtrls.ExperimentalExpander) advCtrls.ExperimentalExpander.IsExpanded(false);
                }

                // If the requested page is currently docked under Home, activate Home + select it inside the Row 2 sub-box!
                const bool isDocked = (tag != L"home" &&
                    std::find(tabLayout->dockedTabs.begin(), tabLayout->dockedTabs.end(), tag) != tabLayout->dockedTabs.end());

                if (isDocked || tag == L"home" ||
                    std::find(tabLayout->topTabs.begin(), tabLayout->topTabs.end(), tag) == tabLayout->topTabs.end())
                {
                    *activeTabId = L"home";
                    contentHost.Children().Clear();
                    detachPageSafely(pageHome);
                    contentHost.Children().Append(pageHome);
                    if (*selectDockedTab)
                        (*selectDockedTab)(isDocked ? tag : *activeDockedId, true);
                }
                else
                {
                    *activeTabId = tag;
                    contentHost.Children().Clear();
                    auto el = getPageElement(tag);
                    detachPageSafely(el);
                    setPageCompactMode(tag, false);
                    syncPageBeforeShow(tag);
                    contentHost.Children().Append(el);
                }

                if (*layoutChromeTabs) (*layoutChromeTabs)();
            };

            *rebuildTopTabs = [tabStripCanvas, rootGrid, chromeTabs, tabLayout, tabCatalog, makeTabIcon, makeConcaveFillet, layoutChromeTabs, dropState, hideDropFlap, switchTo, dragTabIdx, dragStarted, dragTearingOff, dragOrigActiveTab, dragStartX, dragStartY, dragOrigLeft, dragCurrentLeft, tabSlotW, activeTabId, showFloatingGhost, showHomeDropZone, hideDragVisuals, commitDockToHome, uiDqTabs]()
            {
                tabStripCanvas.Children().Clear();
                chromeTabs->clear();
                *dragTabIdx = -1;
                *dragStarted = false;
                *dragTearingOff = false;

                for (auto const& id : tabLayout->topTabs)
                {
                    auto it = tabCatalog->find(id);
                    if (it == tabCatalog->end()) continue;
                    auto const& meta = it->second;

                    ChromeTabVisual tv{};
                    tv.id = meta.id;
                    tv.title = meta.title;
                    tv.glyph = meta.glyph;

                    Grid wrapper;
                    wrapper.Height(35.0);

                    Border body;
                    body.Height(35.0);
                    body.VerticalAlignment(VerticalAlignment::Top);
                    body.Margin(Thickness{ 8.0, 0.0, 8.0, 0.0 });
                    body.Padding(Thickness{ 12.0, 0.0, 8.0, 0.0 });

                    Grid bodyStack;
                    RowDefinition br0, br1;
                    br0.Height(GridLength{ 35.0, GridUnitType::Pixel });
                    br1.Height(GridLength{ 1.0, GridUnitType::Star });
                    bodyStack.RowDefinitions().Append(br0);
                    bodyStack.RowDefinitions().Append(br1);

                    Grid inner;
                    inner.Height(35.0);
                    inner.HorizontalAlignment(HorizontalAlignment::Stretch);
                    inner.VerticalAlignment(VerticalAlignment::Center);
                    ColumnDefinition ic0, ic1;
                    ic0.Width(GridLength{ 18.0, GridUnitType::Pixel });
                    ic1.Width(GridLength{ 1.0, GridUnitType::Star });
                    inner.ColumnDefinitions().Append(ic0);
                    inner.ColumnDefinitions().Append(ic1);

                    UIElement iconEl = makeTabIcon(meta.id, 0.0);
                    Grid iconBox;
                    iconBox.Width(18.0);
                    iconBox.Height(18.0);
                    iconBox.HorizontalAlignment(HorizontalAlignment::Center);
                    iconBox.VerticalAlignment(VerticalAlignment::Center);
                    if (auto fe = iconEl.try_as<FrameworkElement>())
                    {
                        fe.HorizontalAlignment(HorizontalAlignment::Center);
                        fe.VerticalAlignment(VerticalAlignment::Center);
                    }
                    iconBox.Children().Append(iconEl);
                    Grid::SetColumn(iconBox, 0);
                    inner.Children().Append(iconBox);

                    TextBlock titleTb;
                    titleTb.Text(hstring{ meta.title });
                    titleTb.FontSize(13.0);
                    titleTb.Margin(Thickness{ 7.0, 0.0, 4.0, 0.0 });
                    titleTb.VerticalAlignment(VerticalAlignment::Center);
                    titleTb.TextWrapping(TextWrapping::NoWrap);
                    titleTb.TextTrimming(TextTrimming::CharacterEllipsis);
                    titleTb.Measure(Windows::Foundation::Size{ 1000.0f, 40.0f });
                    tv.measuredTextW = std::max(24.0, static_cast<double>(titleTb.DesiredSize().Width));
                    Grid::SetColumn(titleTb, 1);
                    inner.Children().Append(titleTb);

                    Grid::SetRow(inner, 0);
                    bodyStack.Children().Append(inner);

                    TextBlock dropTitleTb;
                    dropTitleTb.Text(hstring{ meta.title });
                    dropTitleTb.FontSize(12.5);
                    dropTitleTb.FontWeight(winrt::Windows::UI::Text::FontWeights::SemiBold());
                    dropTitleTb.HorizontalAlignment(HorizontalAlignment::Left);
                    dropTitleTb.VerticalAlignment(VerticalAlignment::Center);
                    dropTitleTb.Margin(Thickness{ 0.0, 0.0, 0.0, 4.0 });
                    dropTitleTb.TextWrapping(TextWrapping::NoWrap);
                    dropTitleTb.Visibility(Visibility::Collapsed);
                    Grid::SetRow(dropTitleTb, 1);
                    bodyStack.Children().Append(dropTitleTb);

                    body.Child(bodyStack);
                    wrapper.Children().Append(body);

                    auto leftFillet = makeConcaveFillet(true);
                    auto rightFillet = makeConcaveFillet(false);
                    if (leftFillet) wrapper.Children().Append(leftFillet);
                    if (rightFillet) wrapper.Children().Append(rightFillet);

                    Border rightSep;
                    rightSep.Width(1.0);
                    rightSep.Height(16.0);
                    rightSep.HorizontalAlignment(HorizontalAlignment::Right);
                    rightSep.VerticalAlignment(VerticalAlignment::Top);
                    rightSep.Margin(Thickness{ 0, 9.5, 7.0, 0 });
                    rightSep.IsHitTestVisible(false);
                    wrapper.Children().Append(rightSep);

                    tv.wrapper = wrapper;
                    tv.body = body;
                    tv.inner = inner;
                    tv.leftFillet = leftFillet;
                    tv.rightFillet = rightFillet;
                    tv.rightSep = rightSep;
                    tv.iconEl = iconEl;
                    tv.titleTb = titleTb;
                    tv.dropTitleTb = dropTitleTb;

                    std::wstring tabId = meta.id;
                    std::wstring tabTitle = meta.title;

                    body.PointerEntered([tabId, chromeTabs, layoutChromeTabs, dropState](auto const&, auto const&)
                    {
                        for (auto& item : *chromeTabs)
                            if (item.id == tabId) item.hovered = true;
                        if (*layoutChromeTabs) (*layoutChromeTabs)();
                        dropState->hoveredId = tabId;
                        dropState->dwellTimer.Stop();
                        dropState->dwellTimer.Start();
                    });
                    body.PointerExited([tabId, chromeTabs, layoutChromeTabs, dropState, hideDropFlap](auto const&, auto const&)
                    {
                        for (auto& item : *chromeTabs)
                            if (item.id == tabId) item.hovered = false;
                        if (*layoutChromeTabs) (*layoutChromeTabs)();
                        if (dropState->hoveredId == tabId || dropState->expandedId == tabId)
                            hideDropFlap();
                    });

                    // Click selects tab; Horizontal drag reorders; Pull DOWN (>44px) tears off & docks under OpenWsa on 主页!
                    body.PointerPressed([tabId, body, rootGrid, chromeTabs, switchTo, dragTabIdx, dragStarted, dragTearingOff, dragOrigActiveTab, dragStartX, dragStartY, dragOrigLeft, dragCurrentLeft, tabSlotW, hideDropFlap](auto const&, Input::PointerRoutedEventArgs const& args)
                    {
                        auto pt = args.GetCurrentPoint(rootGrid);
                        if (!pt.Properties().IsLeftButtonPressed()) return;
                        hideDropFlap();
                        (*switchTo)(tabId, true);

                        for (size_t idx = 0; idx < chromeTabs->size(); ++idx)
                        {
                            if ((*chromeTabs)[idx].id == tabId)
                            {
                                *dragTabIdx = static_cast<int>(idx);
                                *dragStarted = false;
                                *dragTearingOff = false;
                                *dragOrigActiveTab = tabId;
                                *dragStartX = pt.Position().X;
                                *dragStartY = pt.Position().Y;
                                *dragOrigLeft = 8.0 + static_cast<double>(idx) * (*tabSlotW) - 8.0;
                                *dragCurrentLeft = *dragOrigLeft;
                                try { body.CapturePointer(args.Pointer()); } catch (...) {}
                                break;
                            }
                        }
                        args.Handled(true);
                    });

                    body.PointerMoved([tabId, tabTitle, rootGrid, chromeTabs, dragTabIdx, dragStarted, dragTearingOff, dragOrigActiveTab, dragStartX, dragStartY, dragOrigLeft, dragCurrentLeft, tabSlotW, layoutChromeTabs, hideDropFlap, switchTo, activeTabId, showFloatingGhost, showHomeDropZone, hideDragVisuals](auto const&, Input::PointerRoutedEventArgs const& args)
                    {
                        if (*dragTabIdx < 0 || static_cast<size_t>(*dragTabIdx) >= chromeTabs->size()) return;
                        if ((*chromeTabs)[*dragTabIdx].id != tabId) return;

                        auto pos = args.GetCurrentPoint(rootGrid).Position();
                        double dx = pos.X - (*dragStartX);
                        double dy = pos.Y - (*dragStartY);
                        if (!(*dragStarted))
                        {
                            if (std::abs(dx) < 5.0 && std::abs(dy) < 5.0) return;
                            *dragStarted = true;
                            hideDropFlap();
                        }

                        // Pull downward on any non-Home tab -> Tear-Off Dock Mode!
                        if (tabId != L"home" && dy > 44.0)
                        {
                            if (!(*dragTearingOff))
                            {
                                *dragTearingOff = true;
                                if (*activeTabId != L"home")
                                    (*switchTo)(L"home", false);
                            }
                            showFloatingGhost(tabId, pos.X, pos.Y);
                            showHomeDropZone();
                            if (*layoutChromeTabs) (*layoutChromeTabs)();
                            args.Handled(true);
                            return;
                        }

                        // Returned upward into top strip -> back to smooth horizontal Chrome tab reorder!
                        if (*dragTearingOff)
                        {
                            *dragTearingOff = false;
                            hideDragVisuals();
                            if (*activeTabId != *dragOrigActiveTab)
                                (*switchTo)(*dragOrigActiveTab, false);
                        }

                        const double slotW = *tabSlotW;
                        const double maxLeft = 8.0 + static_cast<double>(chromeTabs->size() - 1) * slotW - 8.0;
                        double newLeft = std::clamp((*dragOrigLeft) + dx, 0.0, maxLeft);
                        *dragCurrentLeft = newLeft;

                        double center = newLeft + 8.0 + slotW * 0.5;
                        int targetIdx = std::clamp<int>(static_cast<int>(std::floor((center - 8.0) / std::max(1.0, slotW))), 0, static_cast<int>(chromeTabs->size()) - 1);
                        if (targetIdx != *dragTabIdx)
                        {
                            std::swap((*chromeTabs)[*dragTabIdx], (*chromeTabs)[targetIdx]);
                            *dragTabIdx = targetIdx;
                        }

                        if (*layoutChromeTabs) (*layoutChromeTabs)();
                        args.Handled(true);
                    });

                    auto finishTabDrag = [tabId, body, chromeTabs, tabLayout, dragTabIdx, dragStarted, dragTearingOff, layoutChromeTabs, hideDragVisuals, commitDockToHome, uiDqTabs]()
                    {
                        if (*dragTabIdx < 0) return;
                        bool didDrag = *dragStarted;
                        bool doDock = (*dragTearingOff && tabId != L"home");
                        *dragTabIdx = -1;
                        *dragStarted = false;
                        *dragTearingOff = false;
                        try { body.ReleasePointerCaptures(); } catch (...) {}
                        hideDragVisuals();

                        if (doDock)
                        {
                            if (uiDqTabs)
                                uiDqTabs.TryEnqueue([commitDockToHome, tabId]() { commitDockToHome(tabId); });
                            else
                                commitDockToHome(tabId);
                            return;
                        }

                        if (didDrag)
                        {
                            tabLayout->topTabs.clear();
                            tabLayout->topTabs.reserve(chromeTabs->size());
                            for (auto const& item : *chromeTabs)
                                tabLayout->topTabs.push_back(item.id);
                            SaveTabLayout(*tabLayout);
                        }
                        if (*layoutChromeTabs) (*layoutChromeTabs)();
                    };

                    body.PointerReleased([finishTabDrag](auto const&, Input::PointerRoutedEventArgs const& args)
                    {
                        finishTabDrag();
                        args.Handled(true);
                    });
                    body.PointerCaptureLost([finishTabDrag](auto const&, auto const&)
                    {
                        finishTabDrag();
                    });

                    tabStripCanvas.Children().Append(wrapper);
                    chromeTabs->push_back(std::move(tv));
                }

                if (*layoutChromeTabs) (*layoutChromeTabs)();
            };

            (*rebuildTopTabs)();
            (*rebuildDockedTabs)();

            // ==================================================================
            // Home Global Search Box: Live Autocomplete + Auto-Scroll + Flash Highlight
            // ==================================================================
            struct SearchCandidate
            {
                bool isApp{ false };
                std::wstring pkgName;
                std::wstring appIconBase64;
                SearchEntry settingEntry{};
                std::wstring displayTitle;
                std::wstring displaySub;
                std::wstring badgeText;
                std::wstring glyph;
            };
            auto currentCandidates = std::make_shared<std::vector<SearchCandidate>>();

            auto executeCandidate = [homeCtrls, appsCtrls, switchTo](SearchCandidate const& cand)
            {
                if (homeCtrls.SearchResultsPopup)
                    homeCtrls.SearchResultsPopup.Visibility(Visibility::Collapsed);
                if (homeCtrls.FocusSink)
                {
                    try { homeCtrls.FocusSink.Focus(FocusState::Programmatic); } catch (...) {}
                }

                if (cand.isApp)
                {
                    // switchTo("apps") automatically handles BOTH cases:
                    //  - if "apps" is docked under OpenWsa -> switches to Home + activates "apps" inside the Row 2 sub-box!
                    //  - if "apps" was popped up into the top tab bar -> switches to the "apps" top tab!
                    (*switchTo)(L"apps", false);
                    if (appsCtrls.AppElementMap)
                    {
                        auto it = appsCtrls.AppElementMap->find(cand.pkgName);
                        if (it != appsCtrls.AppElementMap->end() && it->second)
                        {
                            auto targetEl = it->second;
                            auto timer = DispatcherTimer();
                            timer.Interval(std::chrono::milliseconds(110));
                            timer.Tick([timer, targetEl](auto const&, auto const&)
                            {
                                timer.Stop();
                                try
                                {
                                    targetEl.StartBringIntoView();
                                    FlashHighlightElement(targetEl);
                                }
                                catch (...) {}
                            });
                            timer.Start();
                        }
                    }
                }
                else
                {
                    (*switchTo)(cand.settingEntry.tabId, false);
                    if (cand.settingEntry.parentExpander)
                        cand.settingEntry.parentExpander.IsExpanded(true);
                    if (auto targetEl = cand.settingEntry.targetElement)
                    {
                        auto timer = DispatcherTimer();
                        timer.Interval(std::chrono::milliseconds(140));
                        timer.Tick([timer, targetEl](auto const&, auto const&)
                        {
                            timer.Stop();
                            try
                            {
                                targetEl.StartBringIntoView();
                                FlashHighlightElement(targetEl);
                            }
                            catch (...) {}
                        });
                        timer.Start();
                    }
                }
            };

            if (homeCtrls.SearchClearButton && homeCtrls.SearchBox)
            {
                homeCtrls.SearchClearButton.Click([homeCtrls](auto const&, auto const&)
                {
                    homeCtrls.SearchBox.Text(L"");
                    if (homeCtrls.SearchResultsPopup)
                        homeCtrls.SearchResultsPopup.Visibility(Visibility::Collapsed);
                });
            }

            if (homeCtrls.SearchBox && homeCtrls.SearchResultsList && homeCtrls.SearchResultsPopup)
            {
                auto updateSearchResults = [homeCtrls, currentInstalledApps, searchEntries, currentCandidates, executeCandidate]()
                {
                    std::wstring raw{ homeCtrls.SearchBox.Text().c_str() };
                    while (!raw.empty() && std::iswspace(raw.front())) raw.erase(raw.begin());
                    while (!raw.empty() && std::iswspace(raw.back())) raw.pop_back();

                    homeCtrls.SearchResultsList.Children().Clear();
                    currentCandidates->clear();

                    if (raw.empty())
                    {
                        homeCtrls.SearchResultsPopup.Visibility(Visibility::Collapsed);
                        return;
                    }

                    std::wstring q = ToLowerCopy(raw);
                    constexpr size_t kMaxResults = 12;

                    // 1) Match installed Android apps first
                    for (auto const& app : *currentInstalledApps)
                    {
                        if (currentCandidates->size() >= kMaxResults) break;
                        std::wstring label = app.label.empty() ? app.packageName : app.label;
                        std::wstring hay = ToLowerCopy(label + L" " + app.packageName);
                        if (hay.find(q) != std::wstring::npos)
                        {
                            SearchCandidate c{};
                            c.isApp = true;
                            c.pkgName = app.packageName;
                            c.appIconBase64 = app.iconBase64;
                            c.displayTitle = label;
                            c.displaySub = app.packageName;
                            c.badgeText = openwsa::i18n::Tr(L"应用");
                            c.glyph = L"\uE71D";
                            currentCandidates->push_back(std::move(c));
                        }
                    }

                    // 2) Match all settings/features (BOTH outer Expanders AND inner sub-options!)
                    for (auto const& se : *searchEntries)
                    {
                        if (currentCandidates->size() >= kMaxResults) break;
                        if (se.keywords.find(q) != std::wstring::npos)
                        {
                            SearchCandidate c{};
                            c.isApp = false;
                            c.settingEntry = se;
                            c.displayTitle = se.title;
                            c.displaySub = se.subtitle;
                            c.badgeText = se.tabTitle;
                            c.glyph = se.glyph;
                            currentCandidates->push_back(std::move(c));
                        }
                    }

                    if (currentCandidates->empty())
                    {
                        auto emptyTb = MakeSubtitleText(openwsa::i18n::Tr(L"未找到匹配的应用或功能"));
                        emptyTb.Margin(Thickness{ 12.0, 8.0, 12.0, 8.0 });
                        homeCtrls.SearchResultsList.Children().Append(emptyTb);
                    }
                    else
                    {
                        for (auto const& cand : *currentCandidates)
                        {
                            Button itemBtn;
                            ApplySubtleButtonStyle(itemBtn);
                            itemBtn.HorizontalAlignment(HorizontalAlignment::Stretch);
                            itemBtn.HorizontalContentAlignment(HorizontalAlignment::Stretch);
                            itemBtn.Padding(Thickness{ 10.0, 7.0, 10.0, 7.0 });
                            itemBtn.CornerRadius(CornerRadius{ 8.0, 8.0, 8.0, 8.0 });

                            Grid row;
                            ColumnDefinition rc0, rc1, rc2;
                            rc0.Width(GridLength{ 28.0, GridUnitType::Pixel });
                            rc1.Width(GridLength{ 1.0, GridUnitType::Star });
                            rc2.Width(GridLength{ 1.0, GridUnitType::Auto });
                            row.ColumnDefinitions().Append(rc0);
                            row.ColumnDefinitions().Append(rc1);
                            row.ColumnDefinitions().Append(rc2);

                            if (cand.isApp && !cand.appIconBase64.empty())
                            {
                                Image appImg;
                                appImg.Width(22.0);
                                appImg.Height(22.0);
                                appImg.Stretch(Stretch::Uniform);
                                appImg.VerticalAlignment(VerticalAlignment::Center);
                                Grid::SetColumn(appImg, 0);
                                row.Children().Append(appImg);

                                std::wstring b64 = cand.appIconBase64;
                                auto decodeSearchIcon = [](Image img, std::wstring iconB64) -> fire_and_forget
                                {
                                    try
                                    {
                                        auto buf = Windows::Security::Cryptography::CryptographicBuffer::DecodeFromBase64String(hstring{ iconB64 });
                                        Windows::Storage::Streams::InMemoryRandomAccessStream stream;
                                        co_await stream.WriteAsync(buf);
                                        stream.Seek(0);
                                        Media::Imaging::BitmapImage bmp;
                                        bmp.DecodePixelWidth(24);
                                        bmp.DecodePixelHeight(24);
                                        co_await bmp.SetSourceAsync(stream);
                                        img.Source(bmp);
                                    }
                                    catch (...) {}
                                };
                                decodeSearchIcon(appImg, std::move(b64));
                            }
                            else
                            {
                                auto ic = MakeFluentIcon(cand.glyph.c_str(), 15.0);
                                Grid::SetColumn(ic, 0);
                                row.Children().Append(ic);
                            }

                            StackPanel mid;
                            mid.Margin(Thickness{ 6.0, 0, 8.0, 0 });
                            mid.Children().Append(MakeTitleText(hstring{ cand.displayTitle }));
                            if (!cand.displaySub.empty())
                                mid.Children().Append(MakeSubtitleText(hstring{ cand.displaySub }));
                            Grid::SetColumn(mid, 1);
                            row.Children().Append(mid);

                            auto badge = MakeSubtitleText(hstring{ cand.badgeText });
                            badge.VerticalAlignment(VerticalAlignment::Center);
                            Grid::SetColumn(badge, 2);
                            row.Children().Append(badge);

                            itemBtn.Content(row);
                            itemBtn.Click([executeCandidate, cand](auto const&, auto const&)
                            {
                                executeCandidate(cand);
                            });
                            homeCtrls.SearchResultsList.Children().Append(itemBtn);
                        }
                    }

                    homeCtrls.SearchResultsPopup.Visibility(Visibility::Visible);
                };

                homeCtrls.SearchBox.TextChanged([updateSearchResults](auto const&, auto const&)
                {
                    updateSearchResults();
                });

                // Re-focusing the search box when it still contains query text immediately restores the results dropdown!
                homeCtrls.SearchBox.GotFocus([updateSearchResults](auto const&, auto const&)
                {
                    updateSearchResults();
                });

                homeCtrls.SearchBox.KeyDown([currentCandidates, executeCandidate, homeCtrls](auto const&, Input::KeyRoutedEventArgs const& args)
                {
                    if (args.Key() == Windows::System::VirtualKey::Enter && !currentCandidates->empty())
                    {
                        executeCandidate(currentCandidates->front());
                        args.Handled(true);
                    }
                    else if (args.Key() == Windows::System::VirtualKey::Escape)
                    {
                        homeCtrls.SearchResultsPopup.Visibility(Visibility::Collapsed);
                        if (homeCtrls.FocusSink)
                        {
                            try { homeCtrls.FocusSink.Focus(FocusState::Programmatic); } catch (...) {}
                        }
                        args.Handled(true);
                    }
                });
            }

            // Always start on "主页" (Chrome New Tab: 50% dead-center Search Pill + framed scrollable Apps sub-box!)
            auto lowerCmd = ToLower(g_cmdLine);
            if (lowerCmd.find(L"advanced") != std::wstring::npos)
                (*switchTo)(L"advanced", true);
            else if (lowerCmd.find(L"system") != std::wstring::npos)
                (*switchTo)(L"system", true);
            else if (lowerCmd.find(L"about") != std::wstring::npos)
                (*switchTo)(L"about", true);
            else if (lowerCmd.find(L"widget") != std::wstring::npos && lowerCmd.find(L"--widget-only") == std::wstring::npos)
                (*switchTo)(L"widget", true);
            else
                (*switchTo)(L"home", true);

            rootGrid.SizeChanged([layoutChromeTabs, layoutDockedTabs](auto const&, auto const&)
            {
                if (*layoutChromeTabs) (*layoutChromeTabs)();
                if (*layoutDockedTabs) (*layoutDockedTabs)();
            });
            if (homeCtrls.DockedSubBox)
            {
                homeCtrls.DockedSubBox.SizeChanged([layoutDockedTabs](auto const&, auto const&)
                {
                    if (*layoutDockedTabs) (*layoutDockedTabs)();
                });
            }

            window.Content(rootGrid);
            try { window.AppWindow().Resize({ 1120, 820 }); } catch (...) {}

            // Set up tray icon + main window close-to-tray behavior when Desktop Widget is enabled.
            HWND mainHwnd = nullptr;
            try
            {
                if (auto native = window.try_as<IWindowNative>())
                    native->get_WindowHandle(&mainHwnd);
            }
            catch (...) {}
            *mainHwndBox = mainHwnd;

            auto syncChromeAndMicaTheme = [usingCustomMica, syncMicaTheme, chromeIsLight, chromeAccentColor, layoutChromeTabs, layoutDockedTabs, window, homeCtrls, aboutCtrls, trayCtx, sysUiBridge](ElementTheme theme)
            {
                bool isLight = (theme == ElementTheme::Light);
                Windows::UI::Color brandAccent{ 255, 0, 120, 212 };
                Windows::UI::Color rawWinAccent{ 255, 0, 120, 212 };
                try
                {
                    winrt::Windows::UI::ViewManagement::UISettings us;
                    if (theme == ElementTheme::Default)
                    {
                        auto bg = us.GetColorValue(winrt::Windows::UI::ViewManagement::UIColorType::Background);
                        isLight = ((0.299 * bg.R + 0.587 * bg.G + 0.114 * bg.B) > 128.0);
                    }
                    auto accent = us.GetColorValue(winrt::Windows::UI::ViewManagement::UIColorType::Accent);
                    rawWinAccent = accent;
                    auto light1 = us.GetColorValue(winrt::Windows::UI::ViewManagement::UIColorType::AccentLight1);
                    auto light2 = us.GetColorValue(winrt::Windows::UI::ViewManagement::UIColorType::AccentLight2);
                    auto dark1 = us.GetColorValue(winrt::Windows::UI::ViewManagement::UIColorType::AccentDark1);
                    auto lum = [](Windows::UI::Color c) { return (0.299 * c.R + 0.587 * c.G + 0.114 * c.B) / 255.0; };
                    if (isLight)
                    {
                        brandAccent = (lum(accent) <= 0.62) ? accent : dark1;
                    }
                    else
                    {
                        brandAccent = (lum(accent) >= 0.45) ? accent : ((lum(light1) >= 0.48) ? light1 : light2);
                    }
                }
                catch (...) {}
                *chromeAccentColor = brandAccent;
                if (homeCtrls.BrandTitleText)
                {
                    homeCtrls.BrandTitleText.Foreground(SolidColorBrush(brandAccent));
                }

                // Live dynamic theme-accent OpenWSA brand icon — uses the exact same unified QueryWindowsAccentColor()
                // source of truth as WsaClient & OpenWsaRecovery so processes NEVER disagree or trigger redundant refreshes!
                const COLORREF iconAccent = openwsa::brand::QueryWindowsAccentColor();
                if (trayCtx)
                {
                    trayCtx->UpdateDynamicBrandIcons(iconAccent);
                    try
                    {
                        if (trayCtx->hWinBig)
                            window.AppWindow().SetIcon(winrt::Microsoft::UI::IconId{ reinterpret_cast<uint64_t>(trayCtx->hWinBig) });
                    }
                    catch (...) {}
                }
                if (aboutCtrls.BrandLogoImage)
                {
                    auto updateAboutLogo = [](Controls::Image img, COLORREF acc) -> fire_and_forget
                    {
                        try
                        {
                            std::vector<uint8_t> png;
                            if (openwsa::brand::RenderBrandPngBytes(128, acc, png) && !png.empty())
                            {
                                Windows::Storage::Streams::InMemoryRandomAccessStream stream;
                                Windows::Storage::Streams::DataWriter writer(stream);
                                writer.WriteBytes(winrt::array_view<uint8_t const>(png.data(), png.data() + png.size()));
                                co_await writer.StoreAsync();
                                writer.DetachStream();
                                stream.Seek(0);
                                Media::Imaging::BitmapImage bmp;
                                bmp.DecodePixelWidth(88);
                                bmp.DecodePixelHeight(88);
                                co_await bmp.SetSourceAsync(stream);
                                img.Source(bmp);
                            }
                        }
                        catch (...) {}
                    };
                    updateAboutLogo(aboutCtrls.BrandLogoImage, iconAccent);
                }
                openwsa::brand::SyncOnDiskBrandIconsAsync(
                    openwsa::brand::ResolveOpenWsaRootFromModule(),
                    iconAccent,
                    true,
                    false);

                *chromeIsLight = isLight;
                if (usingCustomMica && syncMicaTheme)
                    syncMicaTheme(theme);
                try
                {
                    auto tb = window.AppWindow().TitleBar();
                    tb.ButtonForegroundColor(isLight ? Windows::UI::Color{ 255, 24, 24, 24 } : Windows::UI::Color{ 255, 242, 242, 242 });
                    tb.ButtonHoverForegroundColor(isLight ? Windows::UI::Color{ 255, 0, 0, 0 } : Windows::UI::Color{ 255, 255, 255, 255 });
                    tb.ButtonHoverBackgroundColor(isLight ? Windows::UI::Color{ 22, 0, 0, 0 } : Windows::UI::Color{ 28, 255, 255, 255 });
                    tb.ButtonPressedBackgroundColor(isLight ? Windows::UI::Color{ 38, 0, 0, 0 } : Windows::UI::Color{ 44, 255, 255, 255 });
                    tb.ButtonInactiveForegroundColor(isLight ? Windows::UI::Color{ 140, 24, 24, 24 } : Windows::UI::Color{ 140, 242, 242, 242 });
                }
                catch (...) {}
                if (sysUiBridge)
                {
                    wchar_t hexBuf[16]{};
                    swprintf_s(hexBuf, L"%02X%02X%02X", rawWinAccent.R, rawWinAccent.G, rawWinAccent.B);
                    sysUiBridge->NotifyWindowsTheme(hexBuf, !isLight);
                }
                if (*layoutChromeTabs) (*layoutChromeTabs)();
                if (*layoutDockedTabs) (*layoutDockedTabs)();
            };

            trayCtx->hwnd = mainHwnd;
            trayCtx->onThemeChanged = [syncChromeAndMicaTheme, rootGrid]()
            {
                try { syncChromeAndMicaTheme(rootGrid.ActualTheme()); } catch (...) {}
            };
            syncChromeAndMicaTheme(rootGrid.ActualTheme());
            rootGrid.ActualThemeChanged([syncChromeAndMicaTheme](FrameworkElement const& fe, IInspectable const&)
            {
                try { syncChromeAndMicaTheme(fe.ActualTheme()); } catch (...) {}
            });
            {
                auto themeDq = Microsoft::UI::Dispatching::DispatcherQueue::GetForCurrentThread();
                auto colorTok = mainThemeSettings->ColorValuesChanged([syncChromeAndMicaTheme, rootGrid, themeDq](auto const&, auto const&)
                {
                    if (themeDq)
                    {
                        themeDq.TryEnqueue([syncChromeAndMicaTheme, rootGrid]()
                        {
                            try { syncChromeAndMicaTheme(rootGrid.ActualTheme()); } catch (...) {}
                        });
                    }
                });
                window.Closed([mainThemeSettings, colorTok, sysUiBridge](auto const&, auto const&)
                {
                    try { mainThemeSettings->ColorValuesChanged(colorTok); } catch (...) {}
                    if (sysUiBridge) sysUiBridge->Stop();
                });

                // Note: Persistent SystemUI bridge (Theme, Airplane, Wi-Fi, Screen Reader, Taskbar SMTC, Windows Hello)
                // now runs directly inside MSIX-packaged WsaClient.exe so it stays alive even when OpenWsaSettings is closed!
            }
            trayCtx->onOpen = [window, mainHwnd]()
            {
                try { window.AppWindow().Show(); } catch (...) {}
                if (mainHwnd)
                {
                    if (IsIconic(mainHwnd)) ShowWindow(mainHwnd, SW_RESTORE);
                    SetForegroundWindow(mainHwnd);
                }
            };
            trayCtx->onToggleWidget = [widgetCfg, applyWidgetConfigFromUi]()
            {
                widgetCfg->enabled = !widgetCfg->enabled;
                applyWidgetConfigFromUi();
            };
            trayCtx->onExit = [allowMainExit, desktopWidget, trayCtx, window]()
            {
                *allowMainExit = true;
                if (desktopWidget) desktopWidget->Destroy();
                trayCtx->RemoveTrayIcon();
                trayCtx->DestroyIpcHost();
                try { window.Close(); } catch (...) {}
            };
            if (mainHwnd)
            {
                SetWindowSubclass(mainHwnd, MainTraySubclassProc, kMainTraySubclassId, reinterpret_cast<DWORD_PTR>(trayCtx.get()));
            }
            trayCtx->ipcHwnd = CreateSingleInstanceIpcHost(trayCtx.get());
            m_trayCtx = trayCtx;

            window.AppWindow().Closing([allowMainExit, widgetCfg, desktopWidget, trayCtx, window](auto const&, Microsoft::UI::Windowing::AppWindowClosingEventArgs const& args)
            {
                if (!(*allowMainExit) && widgetCfg->enabled)
                {
                    args.Cancel(true);
                    trayCtx->EnsureTrayIcon();
                    try { window.AppWindow().Hide(); } catch (...) {}
                    return;
                }
                if (desktopWidget) desktopWidget->Destroy();
                trayCtx->RemoveTrayIcon();
                trayCtx->DestroyIpcHost();
            });
            window.Closed([trayCtx, mainHwnd](auto const&, auto const&)
            {
                trayCtx->RemoveTrayIcon();
                trayCtx->DestroyOwnedIcons();
                trayCtx->DestroyIpcHost();
                if (mainHwnd)
                    RemoveWindowSubclass(mainHwnd, MainTraySubclassProc, kMainTraySubclassId);
            });

            if (lowerCmd.find(L"--widget-only") == std::wstring::npos)
                window.Activate();
            else
                trayCtx->EnsureTrayIcon();

            if (widgetCfg->enabled && desktopWidget)
            {
                desktopWidget->ApplyConfig(*widgetCfg);
                trayCtx->EnsureTrayIcon();
            }

            m_window = window;
            WriteDiagLog(L"[OnLaunched] Window activated OK");
            }
            catch (hresult_error const& e)
            {
                WriteDiagLog(std::wstring(L"[OnLaunchedErr] hr=0x") +
                             std::to_wstring(static_cast<unsigned>(e.code().value)) +
                             L" msg=" + e.message().c_str());
            }
            catch (std::exception const& e)
            {
                WriteDiagLog(std::wstring(L"[OnLaunchedStdErr] ") + winrt::to_hstring(e.what()).c_str());
            }
        }

        XamlTypeInfo::XamlControlsXamlMetaDataProvider m_provider;
        Window m_window{ nullptr };
        std::shared_ptr<DesktopWidgetWindow> m_desktopWidget;
        std::shared_ptr<MainTrayContext> m_trayCtx;
    };
}

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR cmdLine, int)
{
    // A lab directory has no packaged service identity. The normal backend would
    // discover the installed WSA package and send launches to the user's A15 VM.
    wchar_t executable[32768]{};
    GetModuleFileNameW(nullptr, executable, 32768);
    auto root = std::filesystem::path(executable).parent_path();
    if (_wcsicmp(root.filename().c_str(), L"OpenWsaSettings") == 0) root = root.parent_path();
    std::error_code ec;
    if (std::filesystem::is_regular_file(root / L"Tools" / L"A17" / L"preview.json", ec)) {
        if (cmdLine && _wcsicmp(cmdLine, L"--a17-preview") == 0) {
            auto client = root / L"WsaClient" / L"WsaClient.exe";
            return reinterpret_cast<INT_PTR>(ShellExecuteW(nullptr, L"open", client.c_str(),
                L"--a17-preview", nullptr, SW_SHOWNORMAL)) > 32 ? 0 : 1;
        }
        MessageBoxW(nullptr, L"此目录是独立的 A17 图形测试环境。OpenWsa 主界面需要与 A17 原生服务一同安装。", L"OpenWsa", MB_OK);
        return 1;
    }
    g_cmdLine = cmdLine ? cmdLine : L"";
    openwsa::i18n::Initialize(g_cmdLine.c_str());

    if (g_cmdLine.find(L"--i18n-selftest") != std::wstring::npos)
    {
        auto res = openwsa::i18n::RunSelfTest();
        WriteDiagLog(L"[I18nSelfTest] " + res.summary +
                     L" sample_system=" + openwsa::i18n::Tr(L"系统") +
                     L" sample_lang=" + openwsa::i18n::Tr(L"显示语言") +
                     L" sample_boot=" + openwsa::i18n::Tr(L"启动 Android"));
        return (res.totalKeys > 0 && res.missingTranslations == 0) ? 0 : 1;
    }

    init_apartment(apartment_type::single_threaded);

    // Ensure custom WSAIcons font is registered even in unpackaged (--widget-only) startup launches
    {
        wchar_t exeBuf[MAX_PATH]{};
        DWORD n = GetModuleFileNameW(nullptr, exeBuf, MAX_PATH);
        if (n > 0 && n < MAX_PATH)
        {
            auto fontPath = std::filesystem::path(exeBuf).parent_path() / L"Assets" / L"Fonts" / L"WSAIcons.ttf";
            if (std::filesystem::exists(fontPath))
                AddFontResourceExW(fontPath.c_str(), FR_PRIVATE, nullptr);
        }
    }

    if (g_cmdLine.find(L"--backend-probe") != std::wstring::npos)
    {
        return RunBackendProbe(g_cmdLine);
    }

    // Strict Single-Instance Guard: prevents duplicate processes & duplicate Desktop Widget boxes!
    // If launched with --relaunch (language switch or external reset), wait briefly for previous instance to exit.
    const bool isRelaunch = (ToLower(g_cmdLine).find(L"--relaunch") != std::wstring::npos);
    const int maxAttempts = isRelaunch ? 60 : 1;
    for (int attempt = 0; attempt < maxAttempts; ++attempt)
    {
        g_singleInstanceMutex = CreateMutexW(nullptr, TRUE, kSingleInstanceMutexName);
        if (g_singleInstanceMutex && GetLastError() != ERROR_ALREADY_EXISTS)
            break;
        if (g_singleInstanceMutex)
        {
            CloseHandle(g_singleInstanceMutex);
            g_singleInstanceMutex = nullptr;
        }
        if (attempt + 1 < maxAttempts)
        {
            Sleep(50);
        }
        else
        {
            const bool isWidgetOnly = (ToLower(g_cmdLine).find(L"--widget-only") != std::wstring::npos);
            if (!isWidgetOnly)
            {
                if (HWND existingIpc = FindWindowExW(HWND_MESSAGE, nullptr, kSingleInstanceIpcClass, nullptr))
                {
                    PostMessageW(existingIpc, kWmShowExistingMain, 1, 0);
                }
            }
            return 0;
        }
    }

    Application::Start([](ApplicationInitializationCallbackParams const&)
    {
        make<App>();
    });

    if (g_singleInstanceMutex)
    {
        CloseHandle(g_singleInstanceMutex);
        g_singleInstanceMutex = nullptr;
    }
    return 0;
}

