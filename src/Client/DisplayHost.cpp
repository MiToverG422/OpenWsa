#include "DisplayHost.h"
#include "../Common/AppWindowBoundsStore.h"
#include "../Common/ClientLog.h"
#include "../Common/OpenWsaBrandIcon.h"
#include "../Common/OpenWsaPackagePaths.h"
#include "AppsSyncHost.h"

#include <d2d1.h>
#include <d3dcompiler.h>
#include <dwmapi.h>
#include <dwrite.h>
#include <dxgi1_6.h>
#include <imm.h>
#include <mmsystem.h>
#include <propkey.h>
#include <propvarutil.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <uxtheme.h>
#include <windowsx.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <utility>
#include <vector>

#pragma comment(lib, "d2d1.lib")
#pragma comment(lib, "d3dcompiler.lib")
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "dwrite.lib")
#pragma comment(lib, "imm32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "propsys.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "uxtheme.lib")
#pragma comment(lib, "winmm.lib")

namespace openwsa::client {

namespace {

using AvSetMmThreadCharacteristicsWFn = HANDLE(WINAPI*)(LPCWSTR, LPDWORD);
using AvRevertMmThreadCharacteristicsFn = BOOL(WINAPI*)(HANDLE);

HANDLE BoostThreadWithMmcss(const wchar_t* taskName, DWORD& outTaskIndex) noexcept {
    static HMODULE avrt = LoadLibraryW(L"avrt.dll");
    static auto fnSet = avrt ? reinterpret_cast<AvSetMmThreadCharacteristicsWFn>(
        GetProcAddress(avrt, "AvSetMmThreadCharacteristicsW")) : nullptr;
    if (fnSet) {
        outTaskIndex = 0;
        return fnSet(taskName, &outTaskIndex);
    }
    return nullptr;
}

void RevertThreadMmcss(HANDLE hAvrt) noexcept {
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

constexpr const wchar_t* kMsgWindowClassName = L"OpenWsaDisplayHostMsgClass";
constexpr const wchar_t* kTaskWindowClassName = L"OpenWsaTaskWindowClass";
constexpr UINT kMsgDrainCommands = WM_APP + 10;
constexpr UINT_PTR kTimerFallbackShow = 1;
constexpr UINT_PTR kTimerHeightResizeSettle = 2;
constexpr UINT_PTR kTimerWheelHoverRefresh = 3;
constexpr UINT_PTR kTimerLiveDragResize = 4;
constexpr UINT_PTR kTimerLockBtnAnim = 101;

std::wstring Utf8ToWideSimple(const std::string& utf8) {
    if (utf8.empty()) {
        return {};
    }
    const int n = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (n <= 0) {
        return {};
    }
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), out.data(), n);
    return out;
}

std::wstring ResolveAppIconPath(const std::wstring& pkgW) noexcept {
    std::error_code ec;
    wchar_t localAppData[MAX_PATH]{};
    const DWORD ladLen = GetEnvironmentVariableW(L"LOCALAPPDATA", localAppData, MAX_PATH);
    if (!pkgW.empty() && ladLen > 0 && ladLen < MAX_PATH) {
        const std::filesystem::path iconsDir = std::filesystem::path(localAppData) / L"OpenWsa" / L"AppIcons";
        const std::filesystem::path icoPath = iconsDir / (pkgW + L".ico");
        if (std::filesystem::exists(icoPath, ec)) {
            AppsSyncHost::UpgradeLegacySingleFrameIco(icoPath.wstring());
            return icoPath.wstring();
        }
        // Fallback: convert cached LocalState\<pkg>.png into Vista+ PNG-in-ICO if present.
        const std::filesystem::path localStatePng =
            openwsa::common::ResolvePackageRootDataDir() / L"LocalState" / (pkgW + L".png");
        if (std::filesystem::exists(localStatePng, ec)) {
            std::ifstream in(localStatePng, std::ios::binary);
            if (in) {
                std::vector<uint8_t> png((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
                std::filesystem::create_directories(iconsDir, ec);
                if (AppsSyncHost::WritePngAsIco(icoPath.wstring(), png)) {
                    return icoPath.wstring();
                }
            }
        }
    }

    // No per-app icon found: caller will render the live theme-accent OpenWSA brand HICON.
    return {};
}

std::wstring ResolveBrandFallbackIcoPath() noexcept {
    std::error_code ec;
    wchar_t localAppData[MAX_PATH]{};
    const DWORD ladLen = GetEnvironmentVariableW(L"LOCALAPPDATA", localAppData, MAX_PATH);
    if (ladLen > 0 && ladLen < MAX_PATH) {
        const auto p = std::filesystem::path(localAppData) / L"OpenWsa" / L"OpenWsaBrand.ico";
        if (std::filesystem::exists(p, ec)) {
            return p.wstring();
        }
    }
    wchar_t exeBuf[MAX_PATH]{};
    if (GetModuleFileNameW(nullptr, exeBuf, MAX_PATH) > 0) {
        const std::filesystem::path pkgRoot = std::filesystem::path(exeBuf).parent_path().parent_path();
        const std::filesystem::path fallbackIco = pkgRoot / L"OpenWsaSettings" / L"Assets" / L"AppIcon.ico";
        if (std::filesystem::exists(fallbackIco, ec)) {
            return fallbackIco.wstring();
        }
    }
    return {};
}

void ApplyHideNativeCaptionAndIcon(HWND hwnd) noexcept {
    if (!hwnd) {
        return;
    }
    // Suppress DWM's default far-left small icon, system-menu icon, and caption text while
    // keeping 100% native Win11 frame, dark/light titlebar, rounded corners, Snap Layouts,
    // and [Min/Max/Close]. Must be applied BEFORE WS_OVERLAPPEDWINDOW/SWP_FRAMECHANGED/ShowWindow!
    WTA_OPTIONS wta{};
    wta.dwFlags = WTNCA_NODRAWCAPTION | WTNCA_NODRAWICON | WTNCA_NOSYSMENU;
    wta.dwMask = WTNCA_NODRAWCAPTION | WTNCA_NODRAWICON | WTNCA_NOSYSMENU;
    SetWindowThemeAttribute(hwnd, WTA_NONCLIENT, &wta, sizeof(wta));
}

void ApplyWindowIconAndTaskbarIdentity(
    HWND hwnd,
    int32_t taskId,
    const std::string& packageName,
    const std::wstring& title,
    UINT dpi,
    HICON& ioSmall,
    HICON& ioBig,
    bool* outUsesBrandIcon = nullptr) noexcept {
    if (!hwnd) {
        return;
    }

    const std::wstring pkgW = Utf8ToWideSimple(packageName);
    const std::wstring appIcoPath = ResolveAppIconPath(pkgW);
    const bool usingBrand = appIcoPath.empty();
    if (outUsesBrandIcon) {
        *outUsesBrandIcon = usingBrand;
    }

    // 1. Set titlebar (ICON_SMALL) & taskbar/Alt-Tab (ICON_BIG) icons directly on the HWND.
    HICON newSmall = nullptr;
    HICON newBig = nullptr;
    const int smSize = GetSystemMetricsForDpi(SM_CXSMICON, dpi);
    const int bgSize = GetSystemMetricsForDpi(SM_CXICON, dpi);
    if (!usingBrand) {
        newSmall = static_cast<HICON>(LoadImageW(nullptr, appIcoPath.c_str(), IMAGE_ICON, smSize, smSize, LR_LOADFROMFILE));
        newBig = static_cast<HICON>(LoadImageW(nullptr, appIcoPath.c_str(), IMAGE_ICON, bgSize, bgSize, LR_LOADFROMFILE));
        if (!newSmall) {
            newSmall = static_cast<HICON>(LoadImageW(nullptr, appIcoPath.c_str(), IMAGE_ICON, 0, 0, LR_LOADFROMFILE | LR_DEFAULTSIZE));
        }
        if (!newBig) {
            newBig = static_cast<HICON>(LoadImageW(nullptr, appIcoPath.c_str(), IMAGE_ICON, 0, 0, LR_LOADFROMFILE | LR_DEFAULTSIZE));
        }
    } else {
        const COLORREF acc = openwsa::brand::QueryWindowsAccentColor();
        newSmall = openwsa::brand::CreateBrandHIcon(smSize, acc);
        newBig = openwsa::brand::CreateBrandHIcon(bgSize, acc);
    }

    const std::wstring icoPath = usingBrand ? ResolveBrandFallbackIcoPath() : appIcoPath;

    if (newSmall) {
        SendMessageW(hwnd, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(newSmall));
        if (ioSmall) DestroyIcon(ioSmall);
        ioSmall = newSmall;
    }
    if (newBig) {
        SendMessageW(hwnd, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(newBig));
        if (ioBig) DestroyIcon(ioBig);
        ioBig = newBig;
    }

    // 2. Assign a per-Android-package AppUserModelID so Windows 11 Taskbar ungroups each Android app
    //    into its own taskbar button with its own icon instead of stacking all apps under one WSA icon!
    const std::wstring aumid = !pkgW.empty()
        ? (L"OpenWsa.App." + pkgW)
        : (L"OpenWsa.Task." + std::to_wstring(taskId));

    IPropertyStore* ps = nullptr;
    HRESULT hrPs = SHGetPropertyStoreForWindow(hwnd, IID_PPV_ARGS(&ps));
    if (SUCCEEDED(hrPs) && ps) {
        auto setProp = [&](const PROPERTYKEY& key, const std::wstring& val) {
            if (val.empty()) return;
            PROPVARIANT pv{};
            if (SUCCEEDED(InitPropVariantFromString(val.c_str(), &pv))) {
                ps->SetValue(key, pv);
                PropVariantClear(&pv);
            }
        };

        setProp(PKEY_AppUserModel_ID, aumid);
        if (!title.empty()) {
            setProp(PKEY_AppUserModel_RelaunchDisplayNameResource, title);
        }
        if (!pkgW.empty()) {
            wchar_t exeBuf[MAX_PATH]{};
            if (GetModuleFileNameW(nullptr, exeBuf, MAX_PATH) > 0) {
                const std::wstring cmd = std::wstring(L"\"") + exeBuf + L"\" /launch wsa://" + pkgW;
                setProp(PKEY_AppUserModel_RelaunchCommand, cmd);
            }
        }
        if (!icoPath.empty()) {
            setProp(PKEY_AppUserModel_RelaunchIconResource, icoPath + L",0");
        }
        hrPs = ps->Commit();
        ps->Release();
    }

    LogClientMessage(
        L"DisplayHost: applied app identity task=%d pkg='%hs' aumid='%ls' ico=%d small=%d big=%d aumidHr=0x%08lX",
        taskId,
        packageName.c_str(),
        aumid.c_str(),
        icoPath.empty() ? 0 : 1,
        ioSmall ? 1 : 0,
        ioBig ? 1 : 0,
        static_cast<unsigned long>(hrPs));
}

DXGI_FORMAT NormalizeSwapChainFormat(DXGI_FORMAT fmt) noexcept {
    switch (fmt) {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8X8_TYPELESS:
    case DXGI_FORMAT_B8G8R8X8_UNORM:
    default:
        return DXGI_FORMAT_B8G8R8A8_UNORM;
    }
}

uint32_t WindowsDpiToAndroidDensity(uint32_t winDpi) noexcept {
    if (winDpi == 0) {
        winDpi = 96;
    }
    const int scaled = MulDiv(static_cast<int>(winDpi), 160, 96);
    return static_cast<uint32_t>((std::clamp)(scaled, 120, 640));
}

void AdjustRectForDpiCompat(RECT& rc, DWORD style, DWORD exStyle, UINT dpi) noexcept {
    using AdjustWindowRectExForDpiFn = BOOL(WINAPI*)(LPRECT, DWORD, BOOL, DWORD, UINT);
    static auto fn = reinterpret_cast<AdjustWindowRectExForDpiFn>(
        GetProcAddress(GetModuleHandleW(L"user32.dll"), "AdjustWindowRectExForDpi"));
    if (fn && dpi > 0) {
        fn(&rc, style, FALSE, exStyle, dpi);
    } else {
        AdjustWindowRectEx(&rc, style, FALSE, exStyle);
    }
}

UINT GetDpiForWindowCompat(HWND hwnd) noexcept {
    using GetDpiForWindowFn = UINT(WINAPI*)(HWND);
    static auto fn = reinterpret_cast<GetDpiForWindowFn>(
        GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetDpiForWindow"));
    if (fn && hwnd) {
        const UINT d = fn(hwnd);
        if (d > 0) return d;
    }
    using GetDpiForSystemFn = UINT(WINAPI*)();
    static auto sysFn = reinterpret_cast<GetDpiForSystemFn>(
        GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetDpiForSystem"));
    if (sysFn) {
        const UINT d = sysFn();
        if (d > 0) return d;
    }
    return 96;
}

void SaveBitmapFromMapped(
    const wchar_t* fileName,
    const D3D11_MAPPED_SUBRESOURCE& mapped,
    uint32_t width,
    uint32_t height,
    bool isRgba) noexcept {
    wchar_t tempDir[MAX_PATH]{};
    if (GetTempPathW(MAX_PATH, tempDir) == 0) {
        return;
    }
    const std::wstring bmpPath = std::wstring(tempDir) + fileName;
    FILE* fp = nullptr;
    if (_wfopen_s(&fp, bmpPath.c_str(), L"wb") != 0 || !fp) {
        return;
    }
    const uint32_t rowStride = ((width * 3u + 3u) & ~3u);
    const uint32_t imgBytes = rowStride * height;
    BITMAPFILEHEADER bfh{};
    bfh.bfType = 0x4D42;
    bfh.bfOffBits = sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER);
    bfh.bfSize = bfh.bfOffBits + imgBytes;
    BITMAPINFOHEADER bih{};
    bih.biSize = sizeof(BITMAPINFOHEADER);
    bih.biWidth = static_cast<LONG>(width);
    bih.biHeight = -static_cast<LONG>(height); // top-down
    bih.biPlanes = 1;
    bih.biBitCount = 24;
    bih.biCompression = BI_RGB;
    bih.biSizeImage = imgBytes;
    fwrite(&bfh, sizeof(bfh), 1, fp);
    fwrite(&bih, sizeof(bih), 1, fp);

    std::vector<uint8_t> bgrRow(rowStride, 0);
    for (UINT r = 0; r < height; ++r) {
        const auto* row = static_cast<const uint8_t*>(mapped.pData) + r * mapped.RowPitch;
        for (UINT c = 0; c < width; ++c) {
            const uint8_t c0 = row[c * 4 + 0];
            const uint8_t c1 = row[c * 4 + 1];
            const uint8_t c2 = row[c * 4 + 2];
            if (isRgba) {
                bgrRow[c * 3 + 0] = c2;
                bgrRow[c * 3 + 1] = c1;
                bgrRow[c * 3 + 2] = c0;
            } else {
                bgrRow[c * 3 + 0] = c0;
                bgrRow[c * 3 + 1] = c1;
                bgrRow[c * 3 + 2] = c2;
            }
        }
        fwrite(bgrRow.data(), 1, rowStride, fp);
    }
    fclose(fp);
    LogClientMessage(L"DisplayHost: saved preview frame -> %ls (%ux%u)", bmpPath.c_str(), width, height);
}

} // namespace

DisplayHost::~DisplayHost() {
    Stop();
}

void DisplayHost::SetCallbacks(DisplayCallbacks callbacks) noexcept {
    std::lock_guard lock(callbackMutex_);
    callbacks_ = std::move(callbacks);
}

void DisplayHost::SetDisplayBounds(uint32_t displayWidth, uint32_t displayHeight) noexcept {
    if (displayWidth > 0) {
        displayWidth_.store(displayWidth, std::memory_order_release);
    }
    if (displayHeight > 0) {
        displayHeight_.store(displayHeight, std::memory_order_release);
    }
}

size_t DisplayHost::ActiveWindowCount() const noexcept {
    std::lock_guard lock(windowsMutex_);
    return windows_.size();
}

void DisplayHost::StartColdBootSplash(bool resumeFromColorTiles) noexcept {
    if (!running_.load(std::memory_order_acquire) || !msgHwnd_) {
        return;
    }
    splashActive_.store(true, std::memory_order_release);
    splashAdoptedTaskId_.store(0, std::memory_order_release);
    UiCommand cmd{};
    cmd.type = UiCmdType::StartSplash;
    cmd.resumeSplash = resumeFromColorTiles;
    PostUiCommand(std::move(cmd));
}

void DisplayHost::NotifyColdBootBareReady() noexcept {
    if (!running_.load(std::memory_order_acquire) || !msgHwnd_) {
        return;
    }
    UiCommand cmd{};
    cmd.type = UiCmdType::SplashBareReady;
    PostUiCommand(std::move(cmd));
}

void DisplayHost::StopColdBootSplash() noexcept {
    splashActive_.store(false, std::memory_order_release);
    if (!running_.load(std::memory_order_acquire) || !msgHwnd_) {
        return;
    }
    UiCommand cmd{};
    cmd.type = UiCmdType::StopSplash;
    PostUiCommand(std::move(cmd));
}

void DisplayHost::ClearSplashCancelSuppression() noexcept {
    splashCancelSuppressUntilQpc_.store(0, std::memory_order_release);
}

void DisplayHost::SetFixedFocusMode(bool independent) noexcept {
    const bool prev = fixedFocusMode_.exchange(independent, std::memory_order_acq_rel);
    if (prev != independent) {
        LogClientMessage(L"DisplayHost: window focus mode updated -> %ls",
            independent ? L"Independent (FixedFocus)" : L"Cooperative (Default)");
    }
}

bool DisplayHost::InitRevealShader() noexcept {
    if (revealVs_ && revealPs_ && revealCb_ && revealSampler_) {
        return true;
    }
    if (!device_) {
        return false;
    }

    static constexpr const char kRevealHlsl[] = R"HLSL(
cbuffer RevealCB : register(b0) {
    float4 bgColor;
    float4 waveParams; // x=easedProgress(0..1), y=rawTime(0..1), z=aspect(w/h), w=darkFlag(0 or 1)
};
Texture2D appTex : register(t0);
SamplerState linearSamp : register(s0);

struct VSOut {
    float4 pos : SV_POSITION;
    float2 uv  : TEXCOORD0;
};

VSOut VSMain(uint vid : SV_VertexID) {
    VSOut o;
    float2 uv = float2((vid << 1) & 2, vid & 2);
    o.uv = uv;
    o.pos = float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, 0.0, 1.0);
    return o;
}

float3 SampleGoogle4(float t) {
    float u = frac(t + 10.0) * 4.0;
    float3 gBlue   = float3(0.259, 0.522, 0.957); // #4285F4
    float3 gRed    = float3(0.918, 0.263, 0.208); // #EA4335
    float3 gYellow = float3(0.984, 0.737, 0.016); // #FBBC04
    float3 gGreen  = float3(0.204, 0.659, 0.325); // #34A853
    float seg = floor(u);
    float f = smoothstep(0.18, 0.82, frac(u));
    if (seg < 0.5) return lerp(gBlue,   gRed,    f);
    if (seg < 1.5) return lerp(gRed,    gYellow, f);
    if (seg < 2.5) return lerp(gYellow, gGreen,  f);
    return lerp(gGreen, gBlue, f);
}

float4 PSMain(VSOut inp) : SV_TARGET {
    float2 uv = inp.uv; // (0,0)=top-left, (1,1)=bottom-right
    float p = waveParams.x;
    float rawT = waveParams.y;
    float darkMode = waveParams.w;

    // Google four-color flowing liquid water wave rising gracefully from the bottom edge!
    // Center arches gently ahead while counter-traveling sine harmonics undulate layered crests.
    float cx = (uv.x - 0.5) * 2.0;
    float env = sin(rawT * 3.14159265); // fades cleanly to flat at start & top completion
    float centerArch = (1.0 - cx * cx) * 0.088 * env;
    float w1 = sin(uv.x * 6.4 - rawT * 9.5) * 0.026 * env;
    float w2 = sin(uv.x * 11.8 + rawT * 6.8) * 0.013 * env;
    float w3 = cos(uv.x * 3.8 - rawT * 4.8) * 0.016 * env;

    // Main waterline sweeps smoothly from y = 1.15 (below bottom edge) up to y = -0.20 (above top edge)
    float baseLine = lerp(1.15, -0.20, p);
    float waterY     = baseLine - centerArch + w1 + w2 + w3;
    float midWaterY  = waterY - 0.044 * env + 0.012 * cos(uv.x * 10.2 - rawT * 8.0) * env;
    float leadWaterY = waterY - 0.096 * env - 0.018 * sin(uv.x * 8.6 + rawT * 7.4) * env;

    // Signed height below each wave crest (> 0 means inside revealed/tinted liquid below that crest)
    float belowMain = uv.y - waterY;
    float belowMid  = uv.y - midWaterY;
    float belowLead = uv.y - leadWaterY;

    // Subtle liquid refraction ripple right beneath the main crest (settles to 0px distortion once wave passes!)
    float refractBand = exp(-pow((belowMain - 0.040) / 0.062, 2.0)) * env * step(0.0, belowMain);
    float2 refractUv = clamp(
        uv + float2(
            cos(uv.x * 11.0 - rawT * 10.5) * 0.0065 * refractBand,
            -0.016 * refractBand),
        float2(0.0, 0.0), float2(1.0, 1.0));
    float4 appCol = appTex.Sample(linearSamp, refractUv);
    appCol.a = 1.0;

    // Smooth liquid masks for the 3 layered water boundaries
    float mainMask = smoothstep(-0.012, 0.016, belowMain);
    float midMask  = smoothstep(-0.018, 0.018, belowMid);
    float leadMask = smoothstep(-0.026, 0.026, belowLead);

    // Sample flowing Google 4-color spectrum (Blue -> Red -> Yellow -> Green) with layered chromatic depth
    float waveBend = 0.035 * sin(uv.x * 6.0 - rawT * 5.0) * env;
    float3 mainGoogle = SampleGoogle4(uv.x * 0.88 - rawT * 0.20 + 0.05 + waveBend);
    float3 leadGoogle = SampleGoogle4(uv.x * 0.88 + rawT * 0.14 + 0.16 - waveBend);
    float3 brightGoogle = lerp(mainGoogle, float3(1.0, 1.0, 1.0), darkMode > 0.5 ? 0.28 : 0.22);

    // Layered translucent Google-color water ribbons above the main reveal waterline
    float outerBand = saturate(leadMask - mainMask);
    float innerBand = saturate(midMask  - mainMask);
    float outerAlpha = outerBand * (darkMode > 0.5 ? 0.42 : 0.34) * env;
    float innerAlpha = innerBand * (darkMode > 0.5 ? 0.78 : 0.72) * env;

    float3 surface = lerp(bgColor.rgb, leadGoogle, outerAlpha);
    surface = lerp(surface, mainGoogle, innerAlpha);

    // Reveal the real app page underneath the main waterline
    float3 col = lerp(surface, appCol.rgb, mainMask);

    // Luminous Google 4-color crest ribbon & subtle caustic sheen trailing beneath the main wave edge
    float crestLine = exp(-pow(belowMain / 0.014, 2.0)) * env;
    float subGlow   = exp(-pow((belowMain - 0.024) / 0.050, 2.0)) * env * step(0.0, belowMain);

    if (darkMode > 0.5) {
        col = lerp(col, mainGoogle, saturate(subGlow * 0.28));
        col += brightGoogle * crestLine * 0.68;
    } else {
        // On light backgrounds, alpha-blend vibrant Google hues so colors stay rich and jewel-like instead of blowing out to white
        col = lerp(col, mainGoogle, saturate(subGlow * 0.26));
        col = lerp(col, brightGoogle, saturate(crestLine * 0.72));
    }

    return float4(saturate(col), 1.0);
}
)HLSL";

    ID3DBlob* vsBlob = nullptr;
    ID3DBlob* psBlob = nullptr;
    ID3DBlob* errBlob = nullptr;
    HRESULT hr = D3DCompile(kRevealHlsl, sizeof(kRevealHlsl) - 1, nullptr, nullptr, nullptr,
        "VSMain", "vs_4_0", 0, 0, &vsBlob, &errBlob);
    if (errBlob) { errBlob->Release(); errBlob = nullptr; }
    if (FAILED(hr) || !vsBlob) {
        if (vsBlob) vsBlob->Release();
        return false;
    }
    hr = D3DCompile(kRevealHlsl, sizeof(kRevealHlsl) - 1, nullptr, nullptr, nullptr,
        "PSMain", "ps_4_0", 0, 0, &psBlob, &errBlob);
    if (errBlob) { errBlob->Release(); errBlob = nullptr; }
    if (FAILED(hr) || !psBlob) {
        vsBlob->Release();
        if (psBlob) psBlob->Release();
        return false;
    }

    const HRESULT hrVs = device_->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &revealVs_);
    const HRESULT hrPs = device_->CreatePixelShader(psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr, &revealPs_);
    vsBlob->Release();
    psBlob->Release();
    if (FAILED(hrVs) || FAILED(hrPs) || !revealVs_ || !revealPs_) {
        ReleaseRevealShader();
        return false;
    }

    D3D11_BUFFER_DESC cbDesc{};
    cbDesc.ByteWidth = 32; // two float4s
    cbDesc.Usage = D3D11_USAGE_DYNAMIC;
    cbDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(device_->CreateBuffer(&cbDesc, nullptr, &revealCb_)) || !revealCb_) {
        ReleaseRevealShader();
        return false;
    }

    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    if (FAILED(device_->CreateSamplerState(&sd, &revealSampler_)) || !revealSampler_) {
        ReleaseRevealShader();
        return false;
    }
    return true;
}

void DisplayHost::ReleaseRevealShader() noexcept {
    if (revealSampler_) { revealSampler_->Release(); revealSampler_ = nullptr; }
    if (revealCb_) { revealCb_->Release(); revealCb_ = nullptr; }
    if (revealPs_) { revealPs_->Release(); revealPs_ = nullptr; }
    if (revealVs_) { revealVs_->Release(); revealVs_ = nullptr; }
}

bool DisplayHost::InitCompositorPipeline() noexcept {
    if (!device_) {
        return false;
    }
    if (compVs_ && compPs_ && compCb_ && compSampler_ && compBlendOpaque_ && compBlendPremul_ && compRastScissor_) {
        return true;
    }
    ReleaseCompositorPipeline();

    static constexpr char kCompHlsl[] = R"HLSL(
cbuffer CompCB : register(b0) {
    float4 uvRect;    // (u0, v0, u1, v1)
    float4 compFlags; // x = forceOpaque (1.0 -> alpha=1), y = planeAlpha
};
Texture2D layerTex : register(t0);
SamplerState linearSamp : register(s0);

struct CompVSOut {
    float4 pos : SV_POSITION;
    float2 uv  : TEXCOORD0;
};

CompVSOut CompVSMain(uint vid : SV_VertexID) {
    CompVSOut o;
    float2 q = float2(vid & 1, (vid >> 1) & 1);
    o.pos = float4(q.x * 2.0 - 1.0, 1.0 - q.y * 2.0, 0.0, 1.0);
    o.uv  = float2(lerp(uvRect.x, uvRect.z, q.x), lerp(uvRect.y, uvRect.w, q.y));
    return o;
}

float4 CompPSMain(CompVSOut inp) : SV_TARGET {
    float4 c = layerTex.Sample(linearSamp, inp.uv);
    float pa = compFlags.y;
    if (compFlags.x > 0.5) {
        return float4(c.rgb * pa, pa);
    }
    // Android HWUI / SurfaceFlinger layers use Premultiplied Alpha (HWC2_BLEND_MODE_PREMULTIPLIED).
    return float4(c.rgb * pa, c.a * pa);
}
)HLSL";

    ID3DBlob* vsBlob = nullptr;
    ID3DBlob* psBlob = nullptr;
    ID3DBlob* errBlob = nullptr;
    HRESULT hr = D3DCompile(kCompHlsl, sizeof(kCompHlsl) - 1, nullptr, nullptr, nullptr,
        "CompVSMain", "vs_4_0", 0, 0, &vsBlob, &errBlob);
    if (errBlob) { errBlob->Release(); errBlob = nullptr; }
    if (FAILED(hr) || !vsBlob) {
        if (vsBlob) vsBlob->Release();
        return false;
    }
    hr = D3DCompile(kCompHlsl, sizeof(kCompHlsl) - 1, nullptr, nullptr, nullptr,
        "CompPSMain", "ps_4_0", 0, 0, &psBlob, &errBlob);
    if (errBlob) { errBlob->Release(); errBlob = nullptr; }
    if (FAILED(hr) || !psBlob) {
        vsBlob->Release();
        if (psBlob) psBlob->Release();
        return false;
    }

    const HRESULT hrVs = device_->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &compVs_);
    const HRESULT hrPs = device_->CreatePixelShader(psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr, &compPs_);
    vsBlob->Release();
    psBlob->Release();
    if (FAILED(hrVs) || FAILED(hrPs) || !compVs_ || !compPs_) {
        ReleaseCompositorPipeline();
        return false;
    }

    D3D11_BUFFER_DESC cbd{};
    cbd.ByteWidth = 32; // 2 x float4
    cbd.Usage = D3D11_USAGE_DYNAMIC;
    cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(device_->CreateBuffer(&cbd, nullptr, &compCb_)) || !compCb_) {
        ReleaseCompositorPipeline();
        return false;
    }

    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    if (FAILED(device_->CreateSamplerState(&sd, &compSampler_)) || !compSampler_) {
        ReleaseCompositorPipeline();
        return false;
    }

    D3D11_BLEND_DESC bdOpaque{};
    bdOpaque.RenderTarget[0].BlendEnable = FALSE;
    bdOpaque.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    if (FAILED(device_->CreateBlendState(&bdOpaque, &compBlendOpaque_)) || !compBlendOpaque_) {
        ReleaseCompositorPipeline();
        return false;
    }

    D3D11_BLEND_DESC bdPremul{};
    bdPremul.RenderTarget[0].BlendEnable = TRUE;
    bdPremul.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;
    bdPremul.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    bdPremul.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    bdPremul.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
    bdPremul.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
    bdPremul.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    bdPremul.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    if (FAILED(device_->CreateBlendState(&bdPremul, &compBlendPremul_)) || !compBlendPremul_) {
        ReleaseCompositorPipeline();
        return false;
    }

    D3D11_RASTERIZER_DESC rd{};
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.ScissorEnable = TRUE;
    rd.DepthClipEnable = FALSE;
    if (FAILED(device_->CreateRasterizerState(&rd, &compRastScissor_)) || !compRastScissor_) {
        ReleaseCompositorPipeline();
        return false;
    }
    return true;
}

void DisplayHost::ReleaseCompositorPipeline() noexcept {
    if (compRastScissor_) { compRastScissor_->Release(); compRastScissor_ = nullptr; }
    if (compBlendPremul_) { compBlendPremul_->Release(); compBlendPremul_ = nullptr; }
    if (compBlendOpaque_) { compBlendOpaque_->Release(); compBlendOpaque_ = nullptr; }
    if (compSampler_) { compSampler_->Release(); compSampler_ = nullptr; }
    if (compCb_) { compCb_->Release(); compCb_ = nullptr; }
    if (compPs_) { compPs_->Release(); compPs_ = nullptr; }
    if (compVs_) { compVs_->Release(); compVs_ = nullptr; }
}

void DisplayHost::ReleaseLayerSnapshot(RetainedLayerState& st) noexcept {
    if (st.snapshotSrv) {
        st.snapshotSrv->Release();
        st.snapshotSrv = nullptr;
    }
    if (st.snapshotTex) {
        st.snapshotTex->Release();
        st.snapshotTex = nullptr;
    }
    st.snapshotW = 0;
    st.snapshotH = 0;
    st.snapshotFmt = DXGI_FORMAT_UNKNOWN;
    st.hasSnapshot = false;
}

bool DisplayHost::UpdateLayerSnapshotLocked(
    RetainedLayerState& st,
    ID3D11Texture2D* srcTex,
    const D3D11_TEXTURE2D_DESC& srcDesc) noexcept {
    if (!device_ || !context_ || !srcTex || srcDesc.Width == 0 || srcDesc.Height == 0) {
        return false;
    }
    const DXGI_FORMAT fmt = NormalizeSwapChainFormat(srcDesc.Format);
    if (!st.snapshotTex || !st.snapshotSrv ||
        st.snapshotW != srcDesc.Width || st.snapshotH != srcDesc.Height || st.snapshotFmt != fmt) {
        ReleaseLayerSnapshot(st);

        D3D11_TEXTURE2D_DESC td{};
        td.Width = srcDesc.Width;
        td.Height = srcDesc.Height;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = fmt;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        td.CPUAccessFlags = 0;
        td.MiscFlags = 0;

        ID3D11Texture2D* tex = nullptr;
        if (FAILED(device_->CreateTexture2D(&td, nullptr, &tex)) || !tex) {
            return false;
        }
        ID3D11ShaderResourceView* srv = nullptr;
        if (FAILED(device_->CreateShaderResourceView(tex, nullptr, &srv)) || !srv) {
            tex->Release();
            return false;
        }
        st.snapshotTex = tex;
        st.snapshotSrv = srv;
        st.snapshotW = srcDesc.Width;
        st.snapshotH = srcDesc.Height;
        st.snapshotFmt = fmt;
    }

    {
        std::lock_guard ctxLock(d3dContextMutex_);
        if (srcDesc.Format == st.snapshotFmt) {
            context_->CopyResource(st.snapshotTex, srcTex);
        } else {
            D3D11_BOX box{0, 0, 0, srcDesc.Width, srcDesc.Height, 1};
            context_->CopySubresourceRegion(st.snapshotTex, 0, 0, 0, 0, srcTex, 0, &box);
        }
    }
    st.hasSnapshot = true;
    return true;
}

bool DisplayHost::DrawLayerToCanvasLocked(
    TaskWindow& win,
    ID3D11ShaderResourceView* srcSrv,
    float u0,
    float v0,
    float u1,
    float v1,
    int32_t dstX,
    int32_t dstY,
    int32_t dstW,
    int32_t dstH,
    uint32_t targetW,
    uint32_t targetH,
    bool forceOpaque) noexcept {
    if (!device_ || !context_ || !win.canvasRtv || !srcSrv || dstW <= 0 || dstH <= 0 || targetW == 0 || targetH == 0) {
        return false;
    }
    if (!InitCompositorPipeline()) {
        return false;
    }

    struct CompCbData {
        float uvRect[4];
        float compFlags[4];
    };
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(context_->Map(compCb_, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)) || !mapped.pData) {
        return false;
    }
    auto* cb = static_cast<CompCbData*>(mapped.pData);
    cb->uvRect[0] = u0;
    cb->uvRect[1] = v0;
    cb->uvRect[2] = u1;
    cb->uvRect[3] = v1;
    cb->compFlags[0] = forceOpaque ? 1.0f : 0.0f;
    cb->compFlags[1] = 1.0f;
    cb->compFlags[2] = 0.0f;
    cb->compFlags[3] = 0.0f;
    context_->Unmap(compCb_, 0);

    D3D11_VIEWPORT vp{};
    vp.TopLeftX = static_cast<float>(dstX);
    vp.TopLeftY = static_cast<float>(dstY);
    vp.Width = static_cast<float>(dstW);
    vp.Height = static_cast<float>(dstH);
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;

    const D3D11_RECT scissor{0, 0, static_cast<LONG>(targetW), static_cast<LONG>(targetH)};
    const float blendFactor[4] = {0.0f, 0.0f, 0.0f, 0.0f};

    context_->OMSetRenderTargets(1, &win.canvasRtv, nullptr);
    context_->OMSetBlendState(forceOpaque ? compBlendOpaque_ : compBlendPremul_, blendFactor, 0xFFFFFFFFu);
    context_->RSSetState(compRastScissor_);
    context_->RSSetViewports(1, &vp);
    context_->RSSetScissorRects(1, &scissor);
    context_->IASetInputLayout(nullptr);
    context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    context_->VSSetShader(compVs_, nullptr, 0);
    context_->VSSetConstantBuffers(0, 1, &compCb_);
    context_->PSSetShader(compPs_, nullptr, 0);
    context_->PSSetConstantBuffers(0, 1, &compCb_);
    ID3D11ShaderResourceView* srv = srcSrv;
    context_->PSSetShaderResources(0, 1, &srv);
    context_->PSSetSamplers(0, 1, &compSampler_);
    context_->Draw(4, 0);

    ID3D11ShaderResourceView* nullSrv = nullptr;
    ID3D11RenderTargetView* nullRtv = nullptr;
    context_->PSSetShaderResources(0, 1, &nullSrv);
    context_->OMSetRenderTargets(1, &nullRtv, nullptr);
    return true;
}

bool DisplayHost::BlitSrvToBackBufferLocked(
    ID3D11Texture2D* backBuf,
    ID3D11ShaderResourceView* srcSrv,
    uint32_t srcW,
    uint32_t srcH,
    uint32_t dstW,
    uint32_t dstH,
    bool darkTheme) noexcept {
    if (!device_ || !context_ || !backBuf || !srcSrv || dstW == 0 || dstH == 0) {
        return false;
    }
    if (!InitCompositorPipeline()) {
        return false;
    }
    ID3D11RenderTargetView* rtv = nullptr;
    if (FAILED(device_->CreateRenderTargetView(backBuf, nullptr, &rtv)) || !rtv) {
        return false;
    }

    // On Restore / Shrink (e.g. 1920x1049 -> 522x698), crop 1:1 top-left pixels edge-to-edge so
    // wide text is NEVER horizontally crushed into tiny strips.
    // On Maximize / Grow (e.g. 522x698 -> 1920x1049), NEVER leave a mini-screen sitting in the
    // top-left corner: fill the full window cleanly while resizeGate holds off half-baked Android
    // intermediate frames until the real full-window 1920x1049 layout is ready!
    (void)darkTheme;
    const bool cropShrinkOneToOne =
        (srcW > 0 && srcH > 0) &&
        (srcW >= dstW && srcH >= dstH) &&
        (srcW > dstW + 16 || srcH > dstH + 16);
    const uint32_t drawW = dstW;
    const uint32_t drawH = dstH;
    const float u1 = cropShrinkOneToOne ? (static_cast<float>(dstW) / static_cast<float>(srcW)) : 1.0f;
    const float v1 = cropShrinkOneToOne ? (static_cast<float>(dstH) / static_cast<float>(srcH)) : 1.0f;

    struct CompCbData {
        float uvRect[4];
        float compFlags[4];
    };
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(context_->Map(compCb_, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)) || !mapped.pData) {
        rtv->Release();
        return false;
    }
    auto* cb = static_cast<CompCbData*>(mapped.pData);
    cb->uvRect[0] = 0.0f;
    cb->uvRect[1] = 0.0f;
    cb->uvRect[2] = u1;
    cb->uvRect[3] = v1;
    cb->compFlags[0] = 1.0f; // forceOpaque
    cb->compFlags[1] = 1.0f;
    cb->compFlags[2] = 0.0f;
    cb->compFlags[3] = 0.0f;
    context_->Unmap(compCb_, 0);

    D3D11_VIEWPORT vp{};
    vp.TopLeftX = 0.0f;
    vp.TopLeftY = 0.0f;
    vp.Width = static_cast<float>(drawW);
    vp.Height = static_cast<float>(drawH);
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;

    const D3D11_RECT scissor{0, 0, static_cast<LONG>(drawW), static_cast<LONG>(drawH)};
    const float blendFactor[4] = {0.0f, 0.0f, 0.0f, 0.0f};

    context_->OMSetRenderTargets(1, &rtv, nullptr);
    context_->OMSetBlendState(compBlendOpaque_, blendFactor, 0xFFFFFFFFu);
    context_->RSSetState(compRastScissor_);
    context_->RSSetViewports(1, &vp);
    context_->RSSetScissorRects(1, &scissor);
    context_->IASetInputLayout(nullptr);
    context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    context_->VSSetShader(compVs_, nullptr, 0);
    context_->VSSetConstantBuffers(0, 1, &compCb_);
    context_->PSSetShader(compPs_, nullptr, 0);
    context_->PSSetConstantBuffers(0, 1, &compCb_);
    ID3D11ShaderResourceView* srv = srcSrv;
    context_->PSSetShaderResources(0, 1, &srv);
    context_->PSSetSamplers(0, 1, &compSampler_);
    context_->Draw(4, 0);

    ID3D11ShaderResourceView* nullSrv = nullptr;
    ID3D11RenderTargetView* nullRtv = nullptr;
    context_->PSSetShaderResources(0, 1, &nullSrv);
    context_->OMSetRenderTargets(1, &nullRtv, nullptr);
    rtv->Release();
    return true;
}

bool DisplayHost::PresentScaledCanvasForWindowSizeLocked(TaskWindow& win, uint32_t dstW, uint32_t dstH) noexcept {
    if (!win.hwnd || !win.canvasSrv || win.canvasW == 0 || win.canvasH == 0 || dstW == 0 || dstH == 0) {
        return false;
    }
    const DXGI_FORMAT fmt = (win.canvasFmt != DXGI_FORMAT_UNKNOWN)
        ? win.canvasFmt
        : (win.scFormat != DXGI_FORMAT_UNKNOWN ? win.scFormat : DXGI_FORMAT_R8G8B8A8_UNORM);
    if (!EnsureSwapChainLocked(win, dstW, dstH, fmt)) {
        return false;
    }
    ID3D11Texture2D* backBuf = nullptr;
    if (FAILED(win.swapChain->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&backBuf))) || !backBuf) {
        return false;
    }
    bool blitted = false;
    {
        std::lock_guard ctxLock(d3dContextMutex_);
        if (win.canvasTex && win.canvasW == dstW && win.canvasH == dstH &&
            NormalizeSwapChainFormat(win.canvasFmt) == win.scFormat) {
            const uint32_t cw = (std::min)(win.canvasW, win.allocatedScW > 0 ? win.allocatedScW : win.canvasW);
            const uint32_t ch = (std::min)(win.canvasH, win.allocatedScH > 0 ? win.allocatedScH : win.canvasH);
            D3D11_BOX box{0, 0, 0, cw, ch, 1};
            context_->CopySubresourceRegion(backBuf, 0, 0, 0, 0, win.canvasTex, 0, &box);
            blitted = true;
        } else {
            blitted = BlitSrvToBackBufferLocked(backBuf, win.canvasSrv, win.canvasW, win.canvasH, dstW, dstH, lastThemeDark_);
        }
    }
    backBuf->Release();
    if (!blitted) {
        return false;
    }
    const UINT presentFlags = win.allowTearing ? DXGI_PRESENT_ALLOW_TEARING : 0u;
    HRESULT hr = E_FAIL;
    {
        std::lock_guard ctxLock(d3dContextMutex_);
        hr = win.swapChain->Present(0, presentFlags);
        if (FAILED(hr) && presentFlags != 0u) {
            hr = win.swapChain->Present(0, 0);
        }
    }
    if (FAILED(hr)) {
        NoteDeviceRemovedIfNeeded(hr, L"PresentScaledCanvas");
    }
    return SUCCEEDED(hr);
}

bool DisplayHost::PresentRevealFrameLocked(TaskWindow& win, float progress) noexcept {
    if (!device_ || !context_ || !win.hwnd) {
        return false;
    }
    const uint32_t existingW = win.scWidth.load(std::memory_order_acquire);
    const uint32_t existingH = win.scHeight.load(std::memory_order_acquire);
    const uint32_t targetW = win.canvasW > 0 ? win.canvasW : (existingW > 0 ? existingW : 1280u);
    const uint32_t targetH = win.canvasH > 0 ? win.canvasH : (existingH > 0 ? existingH : 720u);
    const DXGI_FORMAT targetFmt = (win.canvasFmt != DXGI_FORMAT_UNKNOWN)
        ? win.canvasFmt
        : (win.scFormat != DXGI_FORMAT_UNKNOWN ? win.scFormat : DXGI_FORMAT_R8G8B8A8_UNORM);
    if (!EnsureSwapChainLocked(win, targetW, targetH, targetFmt)) {
        return false;
    }

    ID3D11Texture2D* backBuf = nullptr;
    if (FAILED(win.swapChain->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&backBuf))) || !backBuf) {
        return false;
    }

    ID3D11RenderTargetView* rtv = nullptr;
    const HRESULT hrRtv = device_->CreateRenderTargetView(backBuf, nullptr, &rtv);
    if (FAILED(hrRtv) || !rtv) {
        backBuf->Release();
        return false;
    }

    const float u = (std::clamp)(progress, 0.0f, 1.0f);
    // Graceful, unhurried water flow: blended EaseInOutSine + linear so the wave NEVER rushes past the middle!
    const float easeInOutSine = 0.5f - 0.5f * std::cos(u * 3.14159265f);
    const float easedWave = 0.55f * easeInOutSine + 0.45f * u;
    const float bgR = win.revealDarkTheme ? (20.0f / 255.0f) : 1.0f;
    const float bgG = win.revealDarkTheme ? (21.0f / 255.0f) : 1.0f;
    const float bgB = win.revealDarkTheme ? (24.0f / 255.0f) : 1.0f;

    bool rendered = false;
    {
        std::lock_guard ctxLock(d3dContextMutex_);
        if (win.canvasSrv && InitRevealShader()) {
            struct RevealCbData {
                float bg[4];
                float wave[4];
            };
            D3D11_MAPPED_SUBRESOURCE mapped{};
            if (SUCCEEDED(context_->Map(revealCb_, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)) && mapped.pData) {
                auto* cb = static_cast<RevealCbData*>(mapped.pData);
                cb->bg[0] = bgR;
                cb->bg[1] = bgG;
                cb->bg[2] = bgB;
                cb->bg[3] = 1.0f;
                cb->wave[0] = easedWave;
                cb->wave[1] = u;
                cb->wave[2] = static_cast<float>(targetW) / static_cast<float>((std::max)(1u, targetH));
                cb->wave[3] = win.revealDarkTheme ? 1.0f : 0.0f;
                context_->Unmap(revealCb_, 0);
            }

            D3D11_VIEWPORT vp{};
            vp.Width = static_cast<float>(targetW);
            vp.Height = static_cast<float>(targetH);
            vp.MinDepth = 0.0f;
            vp.MaxDepth = 1.0f;
            const float blendFactor[4] = {0.0f, 0.0f, 0.0f, 0.0f};
            context_->OMSetRenderTargets(1, &rtv, nullptr);
            context_->OMSetBlendState(nullptr, blendFactor, 0xFFFFFFFFu);
            context_->RSSetState(nullptr);
            context_->RSSetViewports(1, &vp);
            context_->IASetInputLayout(nullptr);
            context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            context_->VSSetShader(revealVs_, nullptr, 0);
            context_->PSSetShader(revealPs_, nullptr, 0);
            context_->PSSetConstantBuffers(0, 1, &revealCb_);
            context_->PSSetShaderResources(0, 1, &win.canvasSrv);
            context_->PSSetSamplers(0, 1, &revealSampler_);
            context_->Draw(3, 0);

            ID3D11ShaderResourceView* nullSrv = nullptr;
            ID3D11RenderTargetView* nullRtv = nullptr;
            context_->PSSetShaderResources(0, 1, &nullSrv);
            context_->OMSetRenderTargets(1, &nullRtv, nullptr);
            rendered = true;
        } else {
            const float clearCol[4] = {bgR, bgG, bgB, 1.0f};
            context_->ClearRenderTargetView(rtv, clearCol);
            if (u >= 0.99f && win.canvasTex) {
                const uint32_t cw = (std::min)(win.canvasW, win.allocatedScW > 0 ? win.allocatedScW : win.canvasW);
                const uint32_t ch = (std::min)(win.canvasH, win.allocatedScH > 0 ? win.allocatedScH : win.canvasH);
                D3D11_BOX box{0, 0, 0, cw, ch, 1};
                context_->CopySubresourceRegion(backBuf, 0, 0, 0, 0, win.canvasTex, 0, &box);
            }
            rendered = true;
        }
    }

    rtv->Release();
    backBuf->Release();
    if (!rendered) {
        return false;
    }

    const UINT presentFlags = win.allowTearing ? DXGI_PRESENT_ALLOW_TEARING : 0u;
    HRESULT hr = E_FAIL;
    {
        std::lock_guard ctxLock(d3dContextMutex_);
        hr = win.swapChain->Present(0, presentFlags);
        if (FAILED(hr) && presentFlags != 0u) {
            hr = win.swapChain->Present(0, 0);
        }
    }
    if (FAILED(hr)) {
        NoteDeviceRemovedIfNeeded(hr, L"PresentScaledCanvas");
    }
    return SUCCEEDED(hr);
}

HWND DisplayHost::FindTaskWindow(int32_t taskId) const noexcept {
    std::shared_ptr<TaskWindow> win;
    {
        std::lock_guard lock(windowsMutex_);
        const auto it = windows_.find(taskId);
        if (it != windows_.end()) {
            win = it->second;
        }
    }
    if (!win) {
        return nullptr;
    }
    std::lock_guard scLock(win->scMutex);
    return win->hwnd;
}

bool DisplayHost::InitDedicatedD3D11ByLuid(const LUID* preferredAdapterLuid) noexcept {
    IDXGIAdapter* adapter = nullptr;
    LUID selectedLuid{};
    std::wstring selectedName;
    if (preferredAdapterLuid && (preferredAdapterLuid->HighPart != 0 || preferredAdapterLuid->LowPart != 0)) {
        IDXGIFactory1* factory = nullptr;
        if (SUCCEEDED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory))) && factory) {
            for (UINT i = 0; ; ++i) {
                IDXGIAdapter1* cand = nullptr;
                if (factory->EnumAdapters1(i, &cand) == DXGI_ERROR_NOT_FOUND) {
                    break;
                }
                if (cand) {
                    DXGI_ADAPTER_DESC1 desc{};
                    if (SUCCEEDED(cand->GetDesc1(&desc)) &&
                        desc.AdapterLuid.HighPart == preferredAdapterLuid->HighPart &&
                        desc.AdapterLuid.LowPart == preferredAdapterLuid->LowPart) {
                        adapter = cand;
                        selectedLuid = desc.AdapterLuid;
                        selectedName = desc.Description;
                        break;
                    }
                    cand->Release();
                }
            }
            factory->Release();
        }
    }

    // When ServerHello hasn't provided an LUID yet (cold start), honor the exact same
    // GraphicsPreference + GpuName registry setting as VirtioGpuDevice so Producer & Consumer
    // D3D11 devices always land on the same adapter for zero-copy OpenSharedResource!
    if (!adapter) {
        DWORD gpuPref = 0;
        DWORD gpuPrefSize = sizeof(gpuPref);
        RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\WSA", L"GraphicsPreference",
            RRF_RT_REG_DWORD, nullptr, &gpuPref, &gpuPrefSize);

        wchar_t gpuNameBuf[256]{};
        DWORD gpuNameSize = sizeof(gpuNameBuf);
        std::wstring preferredGpuName;
        if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\WSA", L"GpuName",
                RRF_RT_REG_SZ, nullptr, gpuNameBuf, &gpuNameSize) == ERROR_SUCCESS && gpuNameBuf[0]) {
            preferredGpuName = gpuNameBuf;
        }

        IDXGIFactory6* factory6 = nullptr;
        if (SUCCEEDED(CreateDXGIFactory1(__uuidof(IDXGIFactory6), reinterpret_cast<void**>(&factory6))) && factory6) {
            if (gpuPref == 2u && !preferredGpuName.empty()) {
                for (UINT i = 0;; ++i) {
                    IDXGIAdapter1* cand = nullptr;
                    if (factory6->EnumAdapters1(i, &cand) == DXGI_ERROR_NOT_FOUND) break;
                    if (!cand) continue;
                    DXGI_ADAPTER_DESC1 desc{};
                    if (SUCCEEDED(cand->GetDesc1(&desc)) && (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) == 0 &&
                        _wcsicmp(desc.Description, preferredGpuName.c_str()) == 0) {
                        adapter = cand;
                        selectedLuid = desc.AdapterLuid;
                        selectedName = desc.Description;
                        break;
                    }
                    cand->Release();
                }
            }
            if (!adapter) {
                const DXGI_GPU_PREFERENCE dxgiPref = (gpuPref == 1u)
                    ? DXGI_GPU_PREFERENCE_MINIMUM_POWER
                    : DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE;
                for (UINT i = 0;; ++i) {
                    IDXGIAdapter1* cand = nullptr;
                    if (factory6->EnumAdapterByGpuPreference(i, dxgiPref, __uuidof(IDXGIAdapter1),
                            reinterpret_cast<void**>(&cand)) == DXGI_ERROR_NOT_FOUND) {
                        break;
                    }
                    if (!cand) continue;
                    DXGI_ADAPTER_DESC1 desc{};
                    if (SUCCEEDED(cand->GetDesc1(&desc)) && (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) == 0) {
                        adapter = cand;
                        selectedLuid = desc.AdapterLuid;
                        selectedName = desc.Description;
                        break;
                    }
                    cand->Release();
                }
            }
            factory6->Release();
        }
    }

    const D3D_FEATURE_LEVEL levels[] = {
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0,
    };
    ID3D11Device* rawDev = nullptr;
    ID3D11DeviceContext* rawCtx = nullptr;
    D3D_FEATURE_LEVEL chosen{};
    const HRESULT hr = D3D11CreateDevice(
        adapter,
        adapter ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE,
        nullptr,
        D3D11_CREATE_DEVICE_BGRA_SUPPORT,
        levels,
        ARRAYSIZE(levels),
        D3D11_SDK_VERSION,
        &rawDev,
        &chosen,
        &rawCtx);
    if (adapter) {
        adapter->Release();
    }
    if (FAILED(hr) || !rawDev || !rawCtx) {
        if (rawCtx) rawCtx->Release();
        if (rawDev) rawDev->Release();
        return false;
    }

    ID3D11Multithread* mt = nullptr;
    if (SUCCEEDED(rawDev->QueryInterface(__uuidof(ID3D11Multithread), reinterpret_cast<void**>(&mt))) && mt) {
        mt->SetMultithreadProtected(TRUE);
        mt->Release();
    }

    ID3D11Device5* dev5 = nullptr;
    ID3D11DeviceContext4* ctx4 = nullptr;
    const HRESULT hrDev = rawDev->QueryInterface(__uuidof(ID3D11Device5), reinterpret_cast<void**>(&dev5));
    const HRESULT hrCtx = rawCtx->QueryInterface(__uuidof(ID3D11DeviceContext4), reinterpret_cast<void**>(&ctx4));
    rawCtx->Release();
    rawDev->Release();
    if (FAILED(hrDev) || FAILED(hrCtx) || !dev5 || !ctx4) {
        if (ctx4) ctx4->Release();
        if (dev5) dev5->Release();
        return false;
    }

    device_ = dev5;
    context_ = ctx4;
    ownsDevice_ = true;

    IDXGIDevice1* dxgiDev1 = nullptr;
    if (SUCCEEDED(device_->QueryInterface(__uuidof(IDXGIDevice1), reinterpret_cast<void**>(&dxgiDev1))) && dxgiDev1) {
        dxgiDev1->SetMaximumFrameLatency(1);
        // Pre-warm IDCompositionDevice during startup so BootSplash -> Keyguard/App handoff pays 0ms DComp init!
        {
            std::lock_guard dlock(dcompMutex_);
            if (!dcompDevice_) {
                DCompositionCreateDevice(dxgiDev1, __uuidof(IDCompositionDevice), reinterpret_cast<void**>(&dcompDevice_));
            }
        }
        dxgiDev1->Release();
    }

    if (selectedLuid.HighPart != 0 || selectedLuid.LowPart != 0) {
        preferredLuid_ = selectedLuid;
    } else if (preferredAdapterLuid) {
        preferredLuid_ = *preferredAdapterLuid;
    }
    LogClientMessage(L"DisplayHost: initialized standalone Consumer D3D11 device (MaxFrameLatency=1, gpu='%ls', luid=%ld:%lu)",
        selectedName.empty() ? L"default" : selectedName.c_str(),
        preferredLuid_.HighPart,
        static_cast<unsigned long>(preferredLuid_.LowPart));
    return true;
}

void DisplayHost::NoteDeviceRemovedIfNeeded(HRESULT hr, const wchar_t* site) noexcept {
    if (hr != DXGI_ERROR_DEVICE_REMOVED &&
        hr != DXGI_ERROR_DEVICE_RESET &&
        hr != DXGI_ERROR_DRIVER_INTERNAL_ERROR) {
        return;
    }
    const bool firstTrigger = !deviceLost_.exchange(true, std::memory_order_acq_rel);
    if (firstTrigger) {
        HRESULT reason = hr;
        if (device_) {
            reason = device_->GetDeviceRemovedReason();
        }
        LogClientMessage(
            L"DisplayHost: D3D11 device lost at %ls (hr=0x%08lX reason=0x%08lX) -> scheduling automatic recovery",
            site ? site : L"unknown",
            static_cast<unsigned long>(hr),
            static_cast<unsigned long>(reason));
    }
}

bool DisplayHost::RecoverD3D11DeviceLocked(
    const std::unordered_map<int32_t, std::shared_ptr<TaskWindow>>& knownWindows) noexcept {
    deviceLost_.store(false, std::memory_order_release);
    if (!ownsDevice_) {
        return false;
    }
    LogClientMessage(L"DisplayHost: starting automatic D3D11 consumer device recovery...");
    for (const auto& kv : knownWindows) {
        if (kv.second) {
            std::lock_guard scLock(kv.second->scMutex);
            ReleaseSwapChainLocked(*kv.second);
            ReleaseCanvasLocked(*kv.second);
            kv.second->retainedTaskLayers.clear();
        }
    }
    for (auto& kv : layerCache_) {
        ReleaseLayerSnapshot(kv.second);
        for (auto& e : kv.second.pool) {
            if (e.srv) e.srv->Release();
            if (e.mutex) e.mutex->Release();
            if (e.tex) e.tex->Release();
        }
    }
    layerCache_.clear();
    for (auto& kv : clientTargetCacheByDisplay_) {
        for (auto& e : kv.second) {
            if (e.srv) e.srv->Release();
            if (e.mutex) e.mutex->Release();
            if (e.tex) e.tex->Release();
        }
    }
    clientTargetCacheByDisplay_.clear();
    for (auto& e : hiddenDrainCache_) {
        if (e.srv) e.srv->Release();
        if (e.mutex) e.mutex->Release();
        if (e.tex) e.tex->Release();
    }
    hiddenDrainCache_.clear();

    {
        std::lock_guard ctxLock(d3dContextMutex_);
        ReleaseCompositorPipeline();
        ReleaseRevealShader();
        if (context_) {
            context_->ClearState();
            context_->Flush();
            context_->Release();
            context_ = nullptr;
        }
        if (device_) {
            device_->Release();
            device_ = nullptr;
        }
        ownsDevice_ = false;
    }
    {
        std::lock_guard dlock(dcompMutex_);
        if (dcompDevice_) {
            dcompDevice_->Release();
            dcompDevice_ = nullptr;
        }
    }

    const LUID* luidPtr = (preferredLuid_.HighPart != 0 || preferredLuid_.LowPart != 0)
        ? &preferredLuid_
        : nullptr;
    if (!InitDedicatedD3D11ByLuid(luidPtr)) {
        LogClientMessage(L"DisplayHost: D3D11 consumer device recovery FAILED");
        return false;
    }
    {
        std::lock_guard ctxLock(d3dContextMutex_);
        InitRevealShader();
        InitCompositorPipeline();
    }
    LogClientMessage(L"DisplayHost: RECOVERED D3D11 consumer device cleanly after DeviceRemoved");
    return true;
}

bool DisplayHost::StartStandalone(
    const LUID* preferredAdapterLuid,
    uint32_t displayWidth,
    uint32_t displayHeight) noexcept {
    if (running_.load(std::memory_order_acquire)) {
        return true;
    }
    LARGE_INTEGER qf{};
    if (QueryPerformanceFrequency(&qf) && qf.QuadPart > 0) {
        qpcFreq_ = qf.QuadPart;
    }
    if (timeBeginPeriod(1) == TIMERR_NOERROR) {
        timerPeriodActive_ = true;
    }
    if (!InitDedicatedD3D11ByLuid(preferredAdapterLuid)) {
        if (timerPeriodActive_) {
            timeEndPeriod(1);
            timerPeriodActive_ = false;
        }
        return false;
    }
    {
        std::lock_guard ctxLock(d3dContextMutex_);
        InitRevealShader();
        InitCompositorPipeline();
    }
    // Pre-create IDCompositionDevice during startup so BootSplash -> Keyguard/App handoff has 0ms DComp init stall!
    {
        IDXGIDevice* dxgiDev = nullptr;
        if (device_ && SUCCEEDED(device_->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dxgiDev))) && dxgiDev) {
            std::lock_guard dlock(dcompMutex_);
            if (!dcompDevice_) {
                DCompositionCreateDevice(dxgiDev, __uuidof(IDCompositionDevice), reinterpret_cast<void**>(&dcompDevice_));
            }
            dxgiDev->Release();
        }
    }
    SetDisplayBounds(displayWidth, displayHeight);

    readyEvent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!readyEvent_) {
        Stop();
        return false;
    }
    running_.store(true, std::memory_order_release);
    shownWindowCount_.store(0, std::memory_order_release);
    windowThread_ = std::thread(&DisplayHost::WindowThreadMain, this);
    WaitForSingleObject(readyEvent_, 5000);
    CloseHandle(readyEvent_);
    readyEvent_ = nullptr;
    if (!msgHwnd_) {
        Stop();
        return false;
    }
    return true;
}

bool DisplayHost::InitDedicatedD3D11(ID3D11Device5* peerDevice) noexcept {
    if (!peerDevice) {
        return false;
    }
    IDXGIDevice* peerDxgi = nullptr;
    if (FAILED(peerDevice->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&peerDxgi))) || !peerDxgi) {
        return false;
    }
    IDXGIAdapter* adapter = nullptr;
    HRESULT hr = peerDxgi->GetAdapter(&adapter);
    peerDxgi->Release();
    if (FAILED(hr) || !adapter) {
        return false;
    }

    const D3D_FEATURE_LEVEL levels[] = {
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0,
    };
    ID3D11Device* rawDev = nullptr;
    ID3D11DeviceContext* rawCtx = nullptr;
    D3D_FEATURE_LEVEL chosen{};
    hr = D3D11CreateDevice(
        adapter,
        D3D_DRIVER_TYPE_UNKNOWN,
        nullptr,
        D3D11_CREATE_DEVICE_BGRA_SUPPORT,
        levels,
        ARRAYSIZE(levels),
        D3D11_SDK_VERSION,
        &rawDev,
        &chosen,
        &rawCtx);
    adapter->Release();
    if (FAILED(hr) || !rawDev || !rawCtx) {
        if (rawCtx) rawCtx->Release();
        if (rawDev) rawDev->Release();
        return false;
    }

    ID3D11Multithread* mt = nullptr;
    if (SUCCEEDED(rawDev->QueryInterface(__uuidof(ID3D11Multithread), reinterpret_cast<void**>(&mt))) && mt) {
        mt->SetMultithreadProtected(TRUE);
        mt->Release();
    }

    ID3D11Device5* dev5 = nullptr;
    ID3D11DeviceContext4* ctx4 = nullptr;
    const HRESULT hrDev = rawDev->QueryInterface(__uuidof(ID3D11Device5), reinterpret_cast<void**>(&dev5));
    const HRESULT hrCtx = rawCtx->QueryInterface(__uuidof(ID3D11DeviceContext4), reinterpret_cast<void**>(&ctx4));
    rawCtx->Release();
    rawDev->Release();
    if (FAILED(hrDev) || FAILED(hrCtx) || !dev5 || !ctx4) {
        if (ctx4) ctx4->Release();
        if (dev5) dev5->Release();
        return false;
    }

    device_ = dev5;
    context_ = ctx4;
    ownsDevice_ = true;

    // Limit D3D11/DXGI internal GPU command queue latency to 1 frame (esports low-latency mode).
    IDXGIDevice1* dxgiDev1 = nullptr;
    if (SUCCEEDED(device_->QueryInterface(__uuidof(IDXGIDevice1), reinterpret_cast<void**>(&dxgiDev1))) && dxgiDev1) {
        dxgiDev1->SetMaximumFrameLatency(1);
        // Pre-warm IDCompositionDevice during startup so BootSplash -> Keyguard/App handoff pays 0ms DComp init!
        {
            std::lock_guard dlock(dcompMutex_);
            if (!dcompDevice_) {
                DCompositionCreateDevice(dxgiDev1, __uuidof(IDCompositionDevice), reinterpret_cast<void**>(&dcompDevice_));
            }
        }
        dxgiDev1->Release();
    }

    LogClientMessage(L"DisplayHost: initialized dedicated adapter-matched D3D11 device (MaxFrameLatency=1, zero gfxstream contention)");
    return true;
}

bool DisplayHost::Start(
    ID3D11Device5* device,
    ID3D11DeviceContext4* context,
    uint32_t displayWidth,
    uint32_t displayHeight) noexcept {
    if (running_.load(std::memory_order_acquire)) {
        return true;
    }
    if (!device || !context) {
        return false;
    }

    LARGE_INTEGER qf{};
    if (QueryPerformanceFrequency(&qf) && qf.QuadPart > 0) {
        qpcFreq_ = qf.QuadPart;
    }
    if (timeBeginPeriod(1) == TIMERR_NOERROR) {
        timerPeriodActive_ = true;
    }

    // Create a dedicated D3D11 device on the same DXGI adapter so DisplayHost's immediate context
    // never contends with gfxstream_backend.dll's ANGLE/GL render thread and obeys strict
    // cross-device IDXGIKeyedMutex AcquireSync(1) -> ReleaseSync(0) semantics.
    if (!InitDedicatedD3D11(device)) {
        device_ = device;
        context_ = context;
        ownsDevice_ = false;
        LogClientMessage(L"DisplayHost: dedicated D3D11 init fell back to borrowed device");
    }
    // Pre-compile HLSL bottom-up reveal shader & GPU alpha compositor NOW (during VM startup) so handoff has 0.0ms stall!
    {
        std::lock_guard ctxLock(d3dContextMutex_);
        InitRevealShader();
        InitCompositorPipeline();
    }
    // Pre-create IDCompositionDevice during startup so BootSplash -> Keyguard/App handoff has 0ms DComp init stall!
    {
        IDXGIDevice* dxgiDev = nullptr;
        if (device_ && SUCCEEDED(device_->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dxgiDev))) && dxgiDev) {
            std::lock_guard dlock(dcompMutex_);
            if (!dcompDevice_) {
                DCompositionCreateDevice(dxgiDev, __uuidof(IDCompositionDevice), reinterpret_cast<void**>(&dcompDevice_));
            }
            dxgiDev->Release();
        }
    }
    SetDisplayBounds(displayWidth, displayHeight);

    readyEvent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!readyEvent_) {
        return false;
    }

    running_.store(true, std::memory_order_release);
    shownWindowCount_.store(0, std::memory_order_release);
    windowThread_ = std::thread(&DisplayHost::WindowThreadMain, this);
    WaitForSingleObject(readyEvent_, 5000);
    CloseHandle(readyEvent_);
    readyEvent_ = nullptr;

    if (!msgHwnd_) {
        Stop();
        return false;
    }
    return true;
}

void DisplayHost::UpdateVisualScaleLocked(TaskWindow& win) noexcept {
    if (!win.hwnd || !IsWindow(win.hwnd)) {
        return;
    }
    const uint32_t scW = win.scWidth.load(std::memory_order_acquire);
    const uint32_t scH = win.scHeight.load(std::memory_order_acquire);
    if (scW == 0 || scH == 0) {
        return;
    }
    RECT rc{};
    if (!GetAndroidContentRect(win.hwnd, win, rc)) {
        return;
    }
    const int cw = rc.right - rc.left;
    const int ch = rc.bottom - rc.top;
    if (cw <= 0 || ch <= 0) {
        return;
    }
    // Synchronize solely on dcompMutex_ (never blocks on scMutex / GPU Present!),
    // so live 144Hz border resizing stays completely stutter-free even under heavy 3D load.
    std::lock_guard dlock(dcompMutex_);
    if (!win.dcompVisual || !win.dcompScale || !dcompDevice_) {
        return;
    }
    win.dcompVisual->SetOffsetX(static_cast<float>(rc.left));
    win.dcompVisual->SetOffsetY(static_cast<float>(rc.top));
    // Optimal 1:1 Native Desktop Presentation (identical to Chrome/Edge/Official WSA):
    // NEVER rubber-stretch the Android surface during border drag or maximize!
    // SwapChain is allocated at full monitor ceiling (zero ResizeBuffers stalls), and hardware
    // DirectComposition SetClip cleanly crops strictly to [0, 0, min(cw, scW), min(ch, scH)] at 144Hz
    // while Android reflows live at 40-60 FPS via zero-hotplug Freeform UpdateAndroidWindow!
    win.dcompScale->SetScaleX(1.0f);
    win.dcompScale->SetScaleY(1.0f);
    const float clipW = static_cast<float>((std::min)(static_cast<uint32_t>(cw), scW));
    const float clipH = static_cast<float>((std::min)(static_cast<uint32_t>(ch), scH));
    const D2D_RECT_F clipRc{0.0f, 0.0f, clipW, clipH};
    win.dcompVisual->SetClip(clipRc);
    dcompDevice_->Commit();
}

void DisplayHost::ReleaseSwapChainLocked(TaskWindow& win) noexcept {
    if (win.frameLatencyWaitable) {
        CloseHandle(win.frameLatencyWaitable);
        win.frameLatencyWaitable = nullptr;
    }
    if (win.dcompTarget || win.dcompVisual || win.dcompScale || win.dcompEffect) {
        std::lock_guard dlock(dcompMutex_);
        if (win.dcompTarget) {
            win.dcompTarget->SetRoot(nullptr);
        }
        if (dcompDevice_) {
            dcompDevice_->Commit();
        }
        if (win.dcompEffect) {
            win.dcompEffect->Release();
            win.dcompEffect = nullptr;
        }
        if (win.dcompScale) {
            win.dcompScale->Release();
            win.dcompScale = nullptr;
        }
        if (win.dcompVisual) {
            win.dcompVisual->Release();
            win.dcompVisual = nullptr;
        }
        if (win.dcompTarget) {
            win.dcompTarget->Release();
            win.dcompTarget = nullptr;
        }
    }
    if (win.swapChain) {
        win.swapChain->Release();
        win.swapChain = nullptr;
    }
    win.scFlags = 0;
    win.allowTearing = false;
    win.scWidth.store(0, std::memory_order_release);
    win.scHeight.store(0, std::memory_order_release);
    win.allocatedScW = 0;
    win.allocatedScH = 0;
    win.scFormat = DXGI_FORMAT_UNKNOWN;
}

void DisplayHost::ReleaseCanvasLocked(TaskWindow& win) noexcept {
    if (win.canvasRtv) {
        win.canvasRtv->Release();
        win.canvasRtv = nullptr;
    }
    if (win.canvasSrv) {
        win.canvasSrv->Release();
        win.canvasSrv = nullptr;
    }
    if (win.canvasTex) {
        win.canvasTex->Release();
        win.canvasTex = nullptr;
    }
    win.canvasW = 0;
    win.canvasH = 0;
    win.canvasFmt = DXGI_FORMAT_UNKNOWN;
}

bool DisplayHost::EnsureCanvasLocked(TaskWindow& win, uint32_t width, uint32_t height, DXGI_FORMAT format) noexcept {
    if (!device_ || width == 0 || height == 0) {
        return false;
    }
    const DXGI_FORMAT targetFmt = NormalizeSwapChainFormat(format);
    if (win.canvasTex && win.canvasRtv && win.canvasW == width && win.canvasH == height && win.canvasFmt == targetFmt) {
        return true;
    }

    D3D11_TEXTURE2D_DESC td{};
    td.Width = width;
    td.Height = height;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = targetFmt;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    td.CPUAccessFlags = 0;
    td.MiscFlags = 0;

    ID3D11Texture2D* newCanvas = nullptr;
    if (FAILED(device_->CreateTexture2D(&td, nullptr, &newCanvas)) || !newCanvas) {
        return false;
    }
    ID3D11ShaderResourceView* newSrv = nullptr;
    device_->CreateShaderResourceView(newCanvas, nullptr, &newSrv);
    ID3D11RenderTargetView* newRtv = nullptr;
    device_->CreateRenderTargetView(newCanvas, nullptr, &newRtv);

    // Initialize new canvas cleanly to opaque theme background (never stamp stale smaller pre-resize
    // pixels into the top-left corner of a newly enlarged canvas!).
    if (newRtv) {
        const float bg = lastThemeDark_ ? (20.0f / 255.0f) : 1.0f;
        const float bgB = lastThemeDark_ ? (24.0f / 255.0f) : 1.0f;
        const float kBg[4] = {bg, bg, bgB, 1.0f};
        std::lock_guard ctxLock(d3dContextMutex_);
        context_->ClearRenderTargetView(newRtv, kBg);
    }

    if (win.canvasRtv) {
        win.canvasRtv->Release();
    }
    if (win.canvasSrv) {
        win.canvasSrv->Release();
    }
    if (win.canvasTex) {
        win.canvasTex->Release();
    }
    win.canvasTex = newCanvas;
    win.canvasSrv = newSrv;
    win.canvasRtv = newRtv;
    win.canvasW = width;
    win.canvasH = height;
    win.canvasFmt = targetFmt;
    return true;
}

void DisplayHost::ClearLayerCaches() noexcept {
    std::lock_guard lock(layerCacheMutex_);
    for (auto& kv : layerCache_) {
        ReleaseLayerSnapshot(kv.second);
        for (auto& e : kv.second.pool) {
            if (e.srv) e.srv->Release();
            if (e.mutex) e.mutex->Release();
            if (e.tex) e.tex->Release();
        }
    }
    layerCache_.clear();
    for (auto& kv : clientTargetCacheByDisplay_) {
        for (auto& e : kv.second) {
            if (e.srv) e.srv->Release();
            if (e.mutex) e.mutex->Release();
            if (e.tex) e.tex->Release();
        }
    }
    clientTargetCacheByDisplay_.clear();
    for (auto& e : hiddenDrainCache_) {
        if (e.srv) e.srv->Release();
        if (e.mutex) e.mutex->Release();
        if (e.tex) e.tex->Release();
    }
    hiddenDrainCache_.clear();
}

void DisplayHost::PurgeDisplayCaches(uint64_t displayId) noexcept {
    std::lock_guard lock(layerCacheMutex_);
    const uint64_t dispTag = displayId & 0xFFFFULL;
    for (auto it = layerCache_.begin(); it != layerCache_.end(); ) {
        if ((it->first >> 48) == dispTag) {
            ReleaseLayerSnapshot(it->second);
            for (auto& e : it->second.pool) {
                if (e.srv) e.srv->Release();
                if (e.mutex) e.mutex->Release();
                if (e.tex) e.tex->Release();
            }
            it = layerCache_.erase(it);
        } else {
            ++it;
        }
    }
    auto ctIt = clientTargetCacheByDisplay_.find(displayId);
    if (ctIt != clientTargetCacheByDisplay_.end()) {
        for (auto& e : ctIt->second) {
            if (e.srv) e.srv->Release();
            if (e.mutex) e.mutex->Release();
            if (e.tex) e.tex->Release();
        }
        clientTargetCacheByDisplay_.erase(ctIt);
    }
}

void DisplayHost::ResetForGuestRestart() noexcept {
    LogClientMessage(L"DisplayHost: resetting all windows & D3D caches for Android guest restart");
    ClearLayerCaches();
    primaryWsaDisplayId_.store(0, std::memory_order_release);
    nonBlackSeen_.store(false, std::memory_order_release);
    lastSavedW_.store(0, std::memory_order_release);
    lastSavedH_.store(0, std::memory_order_release);
    if (running_.load(std::memory_order_acquire) && msgHwnd_) {
        UiCommand cmd{};
        cmd.type = UiCmdType::ResetAll;
        PostUiCommand(std::move(cmd));
    }
}

void DisplayHost::DestroyLayer(uint64_t layerId) noexcept {
    if (layerId == 0) {
        return;
    }
    const uint64_t maskedId = layerId & 0x0000FFFFFFFFFFFFULL;
    {
        std::lock_guard lock(layerCacheMutex_);
        for (auto it = layerCache_.begin(); it != layerCache_.end(); ) {
            if ((it->first & 0x0000FFFFFFFFFFFFULL) == maskedId) {
                ReleaseLayerSnapshot(it->second);
                for (auto& e : it->second.pool) {
                    if (e.srv) e.srv->Release();
                    if (e.mutex) e.mutex->Release();
                    if (e.tex) e.tex->Release();
                }
                it = layerCache_.erase(it);
            } else {
                ++it;
            }
        }
        std::lock_guard wLock(windowsMutex_);
        for (auto& wkv : windows_) {
            if (wkv.second) {
                auto& rmap = wkv.second->retainedTaskLayers;
                for (auto rit = rmap.begin(); rit != rmap.end(); ) {
                    if ((rit->first & 0x0000FFFFFFFFFFFFULL) == maskedId) {
                        rit = rmap.erase(rit);
                    } else {
                        ++rit;
                    }
                }
            }
        }
    }
}

void DisplayHost::Stop() noexcept {
    const bool wasRunning = running_.exchange(false, std::memory_order_acq_rel);
    if (msgHwnd_) {
        UiCommand cmd{};
        cmd.type = UiCmdType::Shutdown;
        PostUiCommand(std::move(cmd));
    }
    if (windowThread_.joinable()) {
        windowThread_.join();
    }
    msgHwnd_ = nullptr;

    {
        std::lock_guard lock(windowsMutex_);
        for (auto& kv : windows_) {
            if (kv.second) {
                std::lock_guard scLock(kv.second->scMutex);
                ReleaseSwapChainLocked(*kv.second);
                ReleaseCanvasLocked(*kv.second);
                kv.second->hwnd = nullptr;
            }
        }
        windows_.clear();
    }
    ClearLayerCaches();
    ReleaseCompositorPipeline();
    ReleaseRevealShader();
    {
        std::lock_guard dlock(dcompMutex_);
        if (dcompDevice_) {
            dcompDevice_->Release();
            dcompDevice_ = nullptr;
        }
    }
    {
        std::lock_guard lock(cmdMutex_);
        cmdQueue_.clear();
    }

    if (ownsDevice_) {
        if (context_) {
            context_->Release();
        }
        if (device_) {
            device_->Release();
        }
        ownsDevice_ = false;
    }
    device_ = nullptr;
    context_ = nullptr;
    if (timerPeriodActive_) {
        timeEndPeriod(1);
        timerPeriodActive_ = false;
    }
    if (wasRunning) {
        LogClientMessage(L"DisplayHost: stopped cleanly (totalFrames=%llu)",
            static_cast<unsigned long long>(frameCount_.load(std::memory_order_acquire)));
    }
}

void DisplayHost::PostUiCommand(UiCommand cmd) noexcept {
    {
        std::lock_guard lock(cmdMutex_);
        cmdQueue_.push_back(std::move(cmd));
    }
    if (msgHwnd_) {
        PostMessageW(msgHwnd_, kMsgDrainCommands, 0, 0);
    }
}

void DisplayHost::CreateOrUpdateTaskWindow(
    int32_t taskId,
    uint64_t wsaDisplayId,
    int32_t left,
    int32_t top,
    int32_t right,
    int32_t bottom,
    const std::wstring& title,
    const std::string& packageName,
    bool allowShow) noexcept {
    if (taskId <= 2 || !running_.load(std::memory_order_acquire)) {
        return;
    }
    UiCommand cmd{};
    cmd.type = UiCmdType::CreateOrUpdate;
    cmd.taskId = taskId;
    cmd.wsaDisplayId = wsaDisplayId;
    cmd.left = left;
    cmd.top = top;
    cmd.right = right;
    cmd.bottom = bottom;
    cmd.allowShow = allowShow;
    cmd.title = title;
    cmd.packageName = packageName;
    PostUiCommand(std::move(cmd));
}

void DisplayHost::FocusTaskWindow(int32_t taskId) noexcept {
    if (taskId <= 2 || !running_.load(std::memory_order_acquire)) {
        return;
    }
    UiCommand cmd{};
    cmd.type = UiCmdType::Focus;
    cmd.taskId = taskId;
    PostUiCommand(std::move(cmd));
}

void DisplayHost::DestroyTaskWindow(int32_t taskId) noexcept {
    if (taskId <= 2) {
        return;
    }
    UiCommand cmd{};
    cmd.type = UiCmdType::Destroy;
    cmd.taskId = taskId;
    PostUiCommand(std::move(cmd));
}

void DisplayHost::RefreshAllWindowIcons() noexcept {
    if (!running_.load(std::memory_order_acquire) || !msgHwnd_) {
        return;
    }
    UiCommand cmd{};
    cmd.type = UiCmdType::RefreshIcons;
    PostUiCommand(std::move(cmd));
}

void DisplayHost::SetHostClipboardText(const std::wstring& text) noexcept {
    if (!running_.load(std::memory_order_acquire) || !msgHwnd_) {
        return;
    }
    UiCommand cmd{};
    cmd.type = UiCmdType::SetClipboard;
    cmd.title = text;
    PostUiCommand(std::move(cmd));
}

void DisplayHost::SyncHostClipboardNow() noexcept {
    if (!running_.load(std::memory_order_acquire) || !msgHwnd_) {
        return;
    }
    UiCommand cmd{};
    cmd.type = UiCmdType::SyncClipboard;
    PostUiCommand(std::move(cmd));
}

void DisplayHost::UpdateImeCursorLocation(uint64_t wsaDisplayId, float androidX, float androidY) noexcept {
    if (!running_.load(std::memory_order_acquire) || !msgHwnd_) {
        return;
    }
    UiCommand cmd{};
    cmd.type = UiCmdType::UpdateImePos;
    cmd.wsaDisplayId = wsaDisplayId;
    cmd.cursorX = androidX;
    cmd.cursorY = androidY;
    PostUiCommand(std::move(cmd));
}

void DisplayHost::WindowThreadMain() noexcept {
    const HRESULT hrCo = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (SUCCEEDED(hrCo)) {
        tsfMgr_.Init();
    }
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    DWORD mmcssIdx = 0;
    HANDLE hMmcss = BoostThreadWithMmcss(L"Games", mmcssIdx);

    const HINSTANCE hInst = GetModuleHandleW(nullptr);

    WNDCLASSEXW msgWc{};
    msgWc.cbSize = sizeof(msgWc);
    msgWc.lpfnWndProc = &DisplayHost::MsgWndProc;
    msgWc.hInstance = hInst;
    msgWc.lpszClassName = kMsgWindowClassName;
    RegisterClassExW(&msgWc);

    WNDCLASSEXW taskWc{};
    taskWc.cbSize = sizeof(taskWc);
    taskWc.lpfnWndProc = &DisplayHost::TaskWndProc;
    taskWc.hInstance = hInst;
    taskWc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    taskWc.hbrBackground = nullptr; // avoid white/black GDI erase flicker during resize
    taskWc.lpszClassName = kTaskWindowClassName;
    RegisterClassExW(&taskWc);

    // Hidden top-level tool window (NOT HWND_MESSAGE) so Windows broadcasts WM_SETTINGCHANGE
    // and WM_DWMCOLORIZATIONCOLORCHANGED directly to us even when all Android windows are minimized.
    msgHwnd_ = CreateWindowExW(
        WS_EX_TOOLWINDOW,
        kMsgWindowClassName,
        L"OpenWsaDisplayHostMsg",
        WS_OVERLAPPED,
        0, 0, 0, 0,
        nullptr,
        nullptr,
        hInst,
        this);

    if (msgHwnd_) {
        AddClipboardFormatListener(msgHwnd_);
        HandleHostThemeChanged(false);
    }

    // Register Windows Raw Input (mouse + keyboard) for foreground OpenWSA windows:
    // gives hardware-level mouse buttons/side-buttons/relative-deltas with zero acceleration lag.
    RAWINPUTDEVICE rids[2]{};
    rids[0].usUsagePage = 0x01; // HID_USAGE_PAGE_GENERIC
    rids[0].usUsage = 0x02;     // HID_USAGE_GENERIC_MOUSE
    rids[0].dwFlags = 0;
    rids[0].hwndTarget = nullptr;
    rids[1].usUsagePage = 0x01; // HID_USAGE_PAGE_GENERIC
    rids[1].usUsage = 0x06;     // HID_USAGE_GENERIC_KEYBOARD
    rids[1].dwFlags = 0;
    rids[1].hwndTarget = nullptr;
    rawInputRegistered_ = (RegisterRawInputDevices(rids, 2, sizeof(RAWINPUTDEVICE)) != FALSE);
    LogClientMessage(L"DisplayHost: UI thread boosted (MMCSS=%ls, RawInput=%ls, timerRes=1ms)",
        hMmcss ? L"Games" : L"Priority",
        rawInputRegistered_ ? L"ON" : L"OFF");

    if (readyEvent_) {
        SetEvent(readyEvent_);
    }
    if (!msgHwnd_) {
        RevertThreadMmcss(hMmcss);
        return;
    }

    int64_t lastTickQpc = NowQpc();
    MSG msg{};
    bool keepRunning = true;
    while (keepRunning) {
        if (splashSession_ || revealWin_ || kgHandoffHwnd_) {
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                if (msg.message == WM_QUIT) {
                    keepRunning = false;
                    break;
                }
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            if (!keepRunning) {
                break;
            }
            TickSplashAndRevealOnUiThread(lastTickQpc);
            if (splashSession_ || revealWin_ || kgHandoffHwnd_) {
                if (FAILED(DwmFlush())) {
                    Sleep(8);
                }
            }
        } else {
            const BOOL gm = GetMessageW(&msg, nullptr, 0, 0);
            if (gm <= 0) {
                break;
            }
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
            lastTickQpc = NowQpc();
        }
    }

    DestroyAllWindowsOnUiThread();
    tsfMgr_.Shutdown();
    if (msgHwnd_) {
        RemoveClipboardFormatListener(msgHwnd_);
        DestroyWindow(msgHwnd_);
        msgHwnd_ = nullptr;
    }
    RevertThreadMmcss(hMmcss);
    if (SUCCEEDED(hrCo)) {
        CoUninitialize();
    }
}

LRESULT CALLBACK DisplayHost::MsgWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        auto* self = static_cast<DisplayHost*>(cs ? cs->lpCreateParams : nullptr);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
    auto* self = reinterpret_cast<DisplayHost*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (self && msg == kMsgDrainCommands) {
        self->DrainUiCommands();
        return 0;
    }
    if (self && msg == WM_CLIPBOARDUPDATE) {
        self->HandleHostClipboardUpdate();
        return 0;
    }
    if (self && msg == WM_SETTINGCHANGE) {
        const auto* area = reinterpret_cast<const wchar_t*>(lParam);
        if (!area || _wcsicmp(area, L"ImmersiveColorSet") == 0) {
            self->HandleHostThemeChanged(false);
        }
        return 0;
    }
    if (self && msg == WM_DWMCOLORIZATIONCOLORCHANGED) {
        self->HandleHostThemeChanged(false);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void DisplayHost::DrainUiCommands() noexcept {
    std::deque<UiCommand> local;
    {
        std::lock_guard lock(cmdMutex_);
        local.swap(cmdQueue_);
    }
    for (const auto& cmd : local) {
        switch (cmd.type) {
        case UiCmdType::CreateOrUpdate:
            ExecuteCreateOrUpdate(cmd);
            break;
        case UiCmdType::Show:
            ExecuteShow(cmd.taskId);
            break;
        case UiCmdType::Focus:
            ExecuteFocus(cmd.taskId);
            break;
        case UiCmdType::RestoreAndFocus:
            ExecuteRestoreAndFocus(cmd.taskId);
            break;
        case UiCmdType::Destroy:
            ExecuteDestroy(cmd.taskId);
            break;
        case UiCmdType::SetClipboard:
            ExecuteSetClipboard(cmd.title);
            break;
        case UiCmdType::SyncClipboard:
            HandleHostClipboardUpdate(true);
            break;
        case UiCmdType::UpdateImePos:
            ExecuteUpdateImePos(cmd.wsaDisplayId, cmd.cursorX, cmd.cursorY);
            break;
        case UiCmdType::RefreshIcons:
            for (auto& kv : hwndMap_) {
                if (kv.first && kv.second) {
                    ApplyWindowIconAndTaskbarIdentity(
                        kv.first, kv.second->taskId, kv.second->packageName,
                        kv.second->title, kv.second->lastDpi,
                        kv.second->hIconSmall, kv.second->hIconBig,
                        &kv.second->usesBrandIcon);
                }
            }
            break;
        case UiCmdType::StartSplash:
            ExecuteStartSplash(cmd.resumeSplash);
            break;
        case UiCmdType::SplashAppReady:
            ExecuteSplashAppReady(cmd.taskId);
            break;
        case UiCmdType::SplashBareReady:
            ExecuteSplashBareReady();
            break;
        case UiCmdType::StopSplash:
            ExecuteStopSplash();
            break;
        case UiCmdType::KeyguardUnlockHandoff:
            ExecuteKeyguardUnlockHandoff(cmd.allowShow, cmd.packageName);
            break;
        case UiCmdType::StartupHelloResult:
            ExecuteStartupHelloResult(cmd.allowShow);
            break;
        case UiCmdType::InvokeCallback:
            if (cmd.callback) {
                cmd.callback();
            }
            break;
        case UiCmdType::ResetAll:
            DestroyAllWindowsOnUiThread();
            break;
        case UiCmdType::Shutdown:
            DestroyAllWindowsOnUiThread();
            PostQuitMessage(0);
            return;
        }
    }
}

void DisplayHost::ExecuteStartSplash(bool resumeFromColorTiles) noexcept {
    splashCancelSuppressUntilQpc_.store(0, std::memory_order_release);
    if (splashHwnd_ || splashSession_) {
        return;
    }
    const HINSTANCE hInst = GetModuleHandleW(nullptr);
    const POINT zeroPt{0, 0};
    const HMONITOR mon = MonitorFromPoint(zeroPt, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(mon, &mi);

    const UINT dpi = GetDpiForWindowCompat(nullptr);
    const int pxW = static_cast<int>(std::lround(680.0f * 0.82f * static_cast<float>(dpi) / 96.0f));
    const int pxH = static_cast<int>(std::lround(440.0f * 0.82f * static_cast<float>(dpi) / 96.0f));
    const int x = mi.rcWork.left + ((mi.rcWork.right - mi.rcWork.left) - pxW) / 2;
    const int y = mi.rcWork.top + ((mi.rcWork.bottom - mi.rcWork.top) - pxH) / 2;

    // Create hidden (NO WS_VISIBLE) with WS_THICKFRAME|WS_CAPTION + WM_NCCALCSIZE->0 so Windows 11 DWM
    // activates real hardware Acrylic frosted-glass backdrop on this borderless rounded splash card!
    creatingSplashHwnd_ = true;
    HWND hwnd = CreateWindowExW(
        WS_EX_APPWINDOW,
        kTaskWindowClassName,
        L"OpenWsa",
        WS_POPUP | WS_THICKFRAME | WS_CAPTION,
        x,
        y,
        pxW,
        pxH,
        nullptr,
        nullptr,
        hInst,
        this);
    creatingSplashHwnd_ = false;
    if (!hwnd) {
        splashActive_.store(false, std::memory_order_release);
        return;
    }
    // Disable Windows touch press-and-hold right-click delay, visual tap rings, and flick gestures
    // so native WM_POINTER multi-touch & stylus hit Android with zero latency.
    SetPropW(hwnd, L"MicrosoftTabletPenServiceProperty", reinterpret_cast<HANDLE>(static_cast<ULONG_PTR>(0x01098019u)));
    ApplyHideNativeCaptionAndIcon(hwnd);

    {
        const COLORREF acc = openwsa::brand::QueryWindowsAccentColor();
        const int bgSz = GetSystemMetricsForDpi(SM_CXICON, dpi);
        const int smSz = GetSystemMetricsForDpi(SM_CXSMICON, dpi);
        HICON hBig = openwsa::brand::CreateBrandHIcon(bgSz, acc);
        HICON hSmall = openwsa::brand::CreateBrandHIcon(smSz, acc);
        if (!hBig) hBig = LoadIconW(hInst, MAKEINTRESOURCEW(1));
        if (hBig) {
            SendMessageW(hwnd, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(hBig));
            if (splashIconBig_) DestroyIcon(splashIconBig_);
            splashIconBig_ = hBig;
        }
        if (hSmall) {
            SendMessageW(hwnd, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(hSmall));
            if (splashIconSmall_) DestroyIcon(splashIconSmall_);
            splashIconSmall_ = hSmall;
        }
    }

    // Assign splashHwnd_ BEFORE session->Attach(hwnd) so ApplyDwmStyle's SWP_FRAMECHANGED
    // triggers our WM_NCCALCSIZE -> 0 handler and keeps the full 558x361 borderless glass card!
    splashHwnd_ = hwnd;
    auto session = std::make_unique<ColdBootSplashSession>();
    if (!session->Attach(hwnd, resumeFromColorTiles)) {
        splashHwnd_ = nullptr;
        DestroyWindow(hwnd);
        splashActive_.store(false, std::memory_order_release);
        return;
    }

    splashSession_ = std::move(session);
    splashAdoptedNotified_ = false;
    splashAppReadyDueQpc_ = 0;
    splashAppReadyTaskId_ = 0;
    splashAdoptedTaskId_.store(0, std::memory_order_release);
    // Pre-render Frame 0 into Direct2D/DWM BEFORE ShowWindow so the very first visible pixel is clean!
    splashSession_->TickAndRender(0.001f);
    ShowWindow(hwnd, SW_SHOW);
    BringWindowToTop(hwnd);
    SetForegroundWindow(hwnd);
    LogClientMessage(L"DisplayHost: started Single-HWND cold-boot splash hwnd=0x%p (%dx%d resume=%u)",
        static_cast<void*>(hwnd), pxW, pxH, resumeFromColorTiles ? 1u : 0u);
}

void DisplayHost::ExecuteSplashAppReady(int32_t taskId) noexcept {
    if (!splashSession_ || splashAdoptedNotified_ || splashAppReadyDueQpc_ != 0) {
        return;
    }
    if (taskId != splashAdoptedTaskId_.load(std::memory_order_acquire)) {
        return;
    }
    // Give the Android app ~1.0s page-load grace buffer after its first non-black frame so its full UI/page
    // finishes rendering into win->canvasTex before the finale & water wave reveal begin!
    splashAppReadyTaskId_ = taskId;
    bool isKeyguard = false;
    {
        std::lock_guard lock(windowsMutex_);
        const auto it = windows_.find(taskId);
        if (it != windows_.end() && it->second && it->second->packageName == "com.android.systemui") {
            isKeyguard = true;
        }
    }
    const int64_t graceTicks = isKeyguard ? (qpcFreq_ * 15LL / 100LL) : qpcFreq_;
    splashAppReadyDueQpc_ = NowQpc() + graceTicks;
    LogClientMessage(
        L"DisplayHost: first non-black frame seen for task=%d -> buffering %dms for full page load before morph",
        taskId, isKeyguard ? 150 : 1000);
}

void DisplayHost::ExecuteSplashBareReady() noexcept {
    if (splashSession_ && !splashAdoptedNotified_) {
        splashSession_->NotifyBareSystemReady();
    }
}

void DisplayHost::BeginKeyguardUnlockHandoff(bool expectApp, const std::string& targetPackage) noexcept {
    if (!running_.load(std::memory_order_acquire) || !msgHwnd_) {
        return;
    }
    UiCommand cmd{};
    cmd.type = UiCmdType::KeyguardUnlockHandoff;
    cmd.allowShow = expectApp;
    cmd.packageName = targetPackage;
    PostUiCommand(std::move(cmd));
}

void DisplayHost::ExecuteKeyguardUnlockHandoff(bool expectApp, const std::string& targetPackage) noexcept {
    std::shared_ptr<TaskWindow> kgWin;
    int32_t kgTaskId = 0;
    {
        std::lock_guard lock(windowsMutex_);
        for (const auto& kv : windows_) {
            if (kv.second && kv.second->packageName == "com.android.systemui") {
                kgTaskId = kv.first;
                kgWin = kv.second;
                break;
            }
        }
        if (kgWin) {
            windows_.erase(kgTaskId);
        }
    }
    if (!kgWin) {
        return;
    }

    // Suppress stale Android WM Shell updates/resurrections for the finished Keyguard task!
    userClosedSuppressUntilQpc_[kgTaskId] = NowQpc() + 12LL * qpcFreq_;
    if (revealWin_ && revealWin_->taskId == kgTaskId) {
        revealWin_.reset();
    }

    HWND h = nullptr;
    {
        std::lock_guard scLock(kgWin->scMutex);
        h = kgWin->hwnd;
    }
    DestroyTitlebarLockButton(*kgWin);

    if (!expectApp || !h || !IsWindow(h)) {
        kgWin->minimized.store(true, std::memory_order_release);
        if (h) {
            hwndMap_.erase(h);
            if (IsWindow(h)) {
                DestroyWindow(h);
            }
        }
        {
            std::lock_guard scLock(kgWin->scMutex);
            kgWin->hwnd = nullptr;
            ReleaseSwapChainLocked(*kgWin);
            ReleaseCanvasLocked(*kgWin);
        }
        if (kgWin->hIconSmall) { DestroyIcon(kgWin->hIconSmall); kgWin->hIconSmall = nullptr; }
        if (kgWin->hIconBig) { DestroyIcon(kgWin->hIconBig); kgWin->hIconBig = nullptr; }
        LogClientMessage(L"DisplayHost: Keyguard unlocked (no pending app) -> closed task=%d immediately", kgTaskId);
        return;
    }

    // In-place Keyguard -> App handoff: keep this exact HWND alive and paint a clean opaque card surface
    // immediately so the pattern/PIN clears cleanly while smoothly morphing into the launched App + rainbow wave!
    if (kgHandoffHwnd_ && IsWindow(kgHandoffHwnd_) && kgHandoffHwnd_ != h) {
        DestroyWindow(kgHandoffHwnd_);
    }
    if (kgHandoffWin_ && kgHandoffWin_ != kgWin) {
        DestroyTitlebarLockButton(*kgHandoffWin_);
        std::lock_guard scLock(kgHandoffWin_->scMutex);
        ReleaseSwapChainLocked(*kgHandoffWin_);
        ReleaseCanvasLocked(*kgHandoffWin_);
        kgHandoffWin_->hwnd = nullptr;
    }

    // Compute target desktop app rect IMMEDIATELY using the target package's remembered bounds
    // (or our unified 1024x660 tablet desktop default) so Keyguard morphs ONCE straight to the
    // app's exact final position & size — ZERO expand-to-1296x759 -> shrink-back double jump!
    RECT workArea{0, 0, static_cast<LONG>(displayWidth_.load(std::memory_order_acquire)),
                  static_cast<LONG>(displayHeight_.load(std::memory_order_acquire))};
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    HMONITOR hMon = MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST);
    if (hMon && GetMonitorInfoW(hMon, &mi)) {
        workArea = mi.rcWork;
    } else {
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &workArea, 0);
    }
    const int workW = (std::max)(640, static_cast<int>(workArea.right - workArea.left));
    const int workH = (std::max)(480, static_cast<int>(workArea.bottom - workArea.top));
    const UINT handoffDpi = GetDpiForWindowCompat(h);

    openwsa::common::SavedAppWindowBounds savedHandoff{};
    const bool hasSavedHandoff = !targetPackage.empty() &&
        openwsa::common::LoadAppWindowBounds(targetPackage, savedHandoff);

    int targetW = 0;
    int targetH = 0;
    int targetX = 0;
    int targetY = 0;
    if (hasSavedHandoff && savedHandoff.maximized) {
        targetX = workArea.left;
        targetY = workArea.top;
        targetW = workW;
        targetH = workH;
    } else {
        const int defClientW = hasSavedHandoff
            ? (std::clamp)(savedHandoff.clientW, 320, (std::max)(320, workW - 16))
            : (std::min)(1024, (std::max)(320, workW - 32));
        const int defClientH = hasSavedHandoff
            ? (std::clamp)(savedHandoff.clientH, 240, (std::max)(240, workH - 40))
            : (std::min)(660, (std::max)(240, workH - 64));
        RECT adj{0, 0, defClientW, defClientH};
        AdjustRectForDpiCompat(adj, WS_OVERLAPPEDWINDOW, 0, handoffDpi);
        targetW = adj.right - adj.left;
        targetH = adj.bottom - adj.top;
        targetX = workArea.left + (std::max)(0, (workW - targetW) / 2);
        targetY = workArea.top + (std::max)(0, (workH - targetH) / 2);
        if (targetX + targetW > workArea.right) targetX = (std::max)(static_cast<int>(workArea.left), static_cast<int>(workArea.right) - targetW);
        if (targetY + targetH > workArea.bottom) targetY = (std::max)(static_cast<int>(workArea.top), static_cast<int>(workArea.bottom) - targetH);
        if (hasSavedHandoff && savedHandoff.hasPos) {
            RECT probe{savedHandoff.x, savedHandoff.y, savedHandoff.x + targetW, savedHandoff.y + targetH};
            RECT monWork = workArea;
            HMONITOR hSavedMon = MonitorFromRect(&probe, MONITOR_DEFAULTTONEAREST);
            MONITORINFO smi{};
            smi.cbSize = sizeof(smi);
            if (hSavedMon && GetMonitorInfoW(hSavedMon, &smi)) {
                monWork = smi.rcWork;
            }
            const int minX = static_cast<int>(monWork.left) - targetW + 120;
            const int maxX = static_cast<int>(monWork.right) - 120;
            const int minY = static_cast<int>(monWork.top);
            const int maxY = static_cast<int>(monWork.bottom) - 64;
            targetX = (std::clamp)(savedHandoff.x, (std::min)(minX, maxX), (std::max)(minX, maxX));
            targetY = (std::clamp)(savedHandoff.y, (std::min)(minY, maxY), (std::max)(minY, maxY));
        }
    }

    // Clear Keyguard identity so no stray KG_PTR/KG_KEY inputs fire while keeping hwndMap_[h] active
    // so WM_SIZE smoothly updates DirectComposition scale on every expand frame (zero black border!).
    kgWin->packageName.clear();
    {
        std::lock_guard scLock(kgWin->scMutex);
        // Drop Keyguard's PIN/pattern canvas immediately and flush BOTH flip-model swapchain backbuffers
        // with solid bgColor so zero residual Keyguard pixels can ever ghost/flash through during handoff!
        ReleaseCanvasLocked(*kgWin);
        kgWin->revealDarkTheme = lastThemeDark_;
        kgWin->revealActive.store(true, std::memory_order_release);
        PresentRevealFrameLocked(*kgWin, 0.0f);
        PresentRevealFrameLocked(*kgWin, 0.0f);
    }

    GetWindowRect(h, &kgHandoffStartRect_);
    kgHandoffTargetRect_ = RECT{targetX, targetY, targetX + targetW, targetY + targetH};
    kgHandoffHwnd_ = h;
    kgHandoffWin_ = kgWin;
    kgHandoffMorphActive_ = true;
    kgHandoffAppAdopted_ = false;
    kgHandoffFrameSnapped_ = false;
    kgHandoffMorphStartQpc_ = NowQpc();
    kgHandoffDeadlineQpc_ = kgHandoffMorphStartQpc_ + 10LL * qpcFreq_;
    hwndMap_[h] = kgWin;

    // Upgrade fixed-size Keyguard style -> full resizable WS_OVERLAPPEDWINDOW once up front (zero mid-morph style stall!).
    SetWindowLongPtrW(h, GWL_STYLE, WS_OVERLAPPEDWINDOW | WS_VISIBLE);
    SetWindowPos(h, nullptr, 0, 0, 0, 0,
        SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED | SWP_NOREDRAW);
    LogClientMessage(
        L"DisplayHost: Keyguard unlocked -> INSTANTLY morphing HWND=0x%p (%ldx%ld -> %dx%d) while target app boots",
        static_cast<void*>(h),
        kgHandoffStartRect_.right - kgHandoffStartRect_.left,
        kgHandoffStartRect_.bottom - kgHandoffStartRect_.top,
        targetW, targetH);
}

void DisplayHost::ExecuteStopSplash() noexcept {
    splashActive_.store(false, std::memory_order_release);
    if (splashSession_) {
        splashSession_->Detach();
        splashSession_.reset();
    }
    const int32_t adoptedId = splashAdoptedTaskId_.load(std::memory_order_acquire);
    if (splashHwnd_ && adoptedId == 0) {
        DestroyWindow(splashHwnd_);
    } else if (splashHwnd_ && adoptedId != 0) {
        TransitionAdoptedWindowToNativeReveal();
    }
    splashHwnd_ = nullptr;
    splashAdoptedNotified_ = false;
}

void DisplayHost::ExecuteCancelSplashByUser() noexcept {
    // Suppress any already-in-flight Android app task from popping up after user closed the loading window.
    // Cleared immediately if the user explicitly clicks another app icon (LaunchUri).
    splashCancelSuppressUntilQpc_.store(NowQpc() + 15LL * qpcFreq_, std::memory_order_release);
    splashActive_.store(false, std::memory_order_release);

    const int32_t adoptedId = splashAdoptedTaskId_.exchange(0, std::memory_order_acq_rel);
    splashAdoptedNotified_ = false;
    splashAppReadyDueQpc_ = 0;
    splashAppReadyTaskId_ = 0;

    if (splashSession_) {
        splashSession_->Detach();
        splashSession_.reset();
    }

    HWND h = splashHwnd_;
    splashHwnd_ = nullptr;
    if (adoptedId != 0) {
        ExecuteDestroy(adoptedId);
    } else if (h && IsWindow(h)) {
        const BOOL disableTrans = TRUE;
        DwmSetWindowAttribute(h, DWMWA_TRANSITIONS_FORCEDISABLED, &disableTrans, sizeof(disableTrans));
        ShowWindow(h, SW_HIDE);
        DestroyWindow(h);
    }

    LogClientMessage(L"DisplayHost: user closed cold-boot splash (adoptedTask=%d) -> aborting pending launch", adoptedId);

    decltype(DisplayCallbacks::onSplashUserClosed) cb;
    {
        std::lock_guard lock(callbackMutex_);
        cb = callbacks_.onSplashUserClosed;
    }
    if (cb) {
        cb(adoptedId);
    }
}

void DisplayHost::TransitionAdoptedWindowToNativeReveal() noexcept {
    HWND h = splashHwnd_;
    const int32_t tid = splashAdoptedTaskId_.load(std::memory_order_acquire);
    const bool darkTheme = splashSession_ ? splashSession_->IsDarkTheme() : false;

    // Hold splashSession_ alive across SetWindowLongPtrW + SetWindowPos(adoptedOuterRect_)
    // so DWM NEVER composites an unbacked oversized stageRc black rectangle during the handoff!
    auto retiringSplash = std::move(splashSession_);
    splashHwnd_ = nullptr;
    splashActive_.store(false, std::memory_order_release);

    if (!h || !IsWindow(h)) {
        if (retiringSplash) {
            retiringSplash->Detach();
            retiringSplash.reset();
        }
        return;
    }

    std::shared_ptr<TaskWindow> win;
    {
        std::lock_guard lock(windowsMutex_);
        const auto it = windows_.find(tid);
        if (it != windows_.end()) {
            win = it->second;
        }
    }
    if (!win) {
        if (retiringSplash) {
            retiringSplash->Detach();
            retiringSplash.reset();
        }
        DestroyWindow(h);
        return;
    }

    const int64_t tStart = NowQpc();
    // PHASE 1 (ZERO-FLASH OFF-SCREEN PREP):
    // While `retiringSplash` STILL covers 100% of `h` seamlessly with opaque bgColor (#141518 / #FFFFFF),
    // pre-create our DirectComposition SwapChain + Visual off-screen AND render + Present Frame 0 (solid
    // matching bgColor at progress=0.0f) BEFORE touching `h`'s Win32 style or detaching the splash target!
    // This eliminates the ~17.6ms (>1 VSync!) unbacked-HWND gap and unpresented-black-swapchain flash!
    bool precreatedSwapChain = false;
    {
        std::lock_guard scLock(win->scMutex);
        win->revealDarkTheme = darkTheme;
        win->revealActive.store(true, std::memory_order_release);
        const uint32_t targetW = win->canvasW > 0
            ? win->canvasW
            : static_cast<uint32_t>((std::max)(240L, adoptedClientRect_.right - adoptedClientRect_.left));
        const uint32_t targetH = win->canvasH > 0
            ? win->canvasH
            : static_cast<uint32_t>((std::max)(180L, adoptedClientRect_.bottom - adoptedClientRect_.top));
        const DXGI_FORMAT targetFmt = (win->canvasFmt != DXGI_FORMAT_UNKNOWN)
            ? win->canvasFmt
            : DXGI_FORMAT_R8G8B8A8_UNORM;
        if (PrecreateSwapChainForRevealLocked(*win, targetW, targetH, targetFmt)) {
            PresentRevealFrameLocked(*win, 0.0f);
            {
                std::lock_guard ctxLock(d3dContextMutex_);
                if (context_) {
                    context_->Flush();
                }
            }
            precreatedSwapChain = true;
        }
    }
    const int64_t tAfterPrecreate = NowQpc();

    // PHASE 2 (ATOMIC <1ms SINGLE-HWND HANDOFF):
    // Dress THIS EXACT SAME HWND in native Windows 11 WS_OVERLAPPEDWINDOW chrome (ZERO second window!).
    // Turn off DWM glass ({0,0,0,0}) BEFORE SWP_FRAMECHANGED so the native Win11 caption bar is created
    // opaque on the very first DWM frame (no transparent-glass titlebar flash!), and use SWP_NOCOPYBITS.
    const BOOL disableTrans = TRUE;
    DwmSetWindowAttribute(h, DWMWA_TRANSITIONS_FORCEDISABLED, &disableTrans, sizeof(disableTrans));

    const DWM_WINDOW_CORNER_PREFERENCE roundPref = DWMWCP_ROUND;
    DwmSetWindowAttribute(h, DWMWA_WINDOW_CORNER_PREFERENCE, &roundPref, sizeof(roundPref));
    const COLORREF defaultBorder = DWMWA_COLOR_DEFAULT;
    DwmSetWindowAttribute(h, DWMWA_BORDER_COLOR, &defaultBorder, sizeof(defaultBorder));
    const BOOL useDark = darkTheme ? TRUE : FALSE;
    DwmSetWindowAttribute(h, DWMWA_USE_IMMERSIVE_DARK_MODE, &useDark, sizeof(useDark));
    constexpr DWORD kDwmwaSystemBackdropType = 38;
    constexpr DWORD kDwmsbtNone = 1;
    DwmSetWindowAttribute(h, kDwmwaSystemBackdropType, &kDwmsbtNone, sizeof(kDwmsbtNone));
    ApplyHideNativeCaptionAndIcon(h);
    const MARGINS noGlass{0, 0, 0, 0};
    DwmExtendFrameIntoClientArea(h, &noGlass);

    const bool isKeyguardTarget = (win->packageName == "com.android.systemui");
    const DWORD nativeStyle = isKeyguardTarget
        ? (WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX)
        : WS_OVERLAPPEDWINDOW;
    win->lastDpi = GetDpiForWindowCompat(h);
    win->cachedDpi.store(win->lastDpi, std::memory_order_release);
    win->customTitlebar.store(!isKeyguardTarget, std::memory_order_release);
    win->pendingSplashMorph.store(false, std::memory_order_release);

    SetWindowLongPtrW(h, GWL_EXSTYLE, 0);
    SetWindowLongPtrW(h, GWL_STYLE, nativeStyle | WS_VISIBLE);
    SetWindowTextW(h, win->title.c_str());

    // Apply preloaded in-memory HICONs immediately (0 disk I/O!); defer COM taskbar AUMID until reveal finishes!
    if (win->hIconSmall) SendMessageW(h, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(win->hIconSmall));
    if (win->hIconBig) SendMessageW(h, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(win->hIconBig));

    const int outW = (std::max)(240, static_cast<int>(adoptedOuterRect_.right - adoptedOuterRect_.left));
    const int outH = (std::max)(180, static_cast<int>(adoptedOuterRect_.bottom - adoptedOuterRect_.top));
    SetWindowPos(
        h, nullptr,
        adoptedOuterRect_.left, adoptedOuterRect_.top, outW, outH,
        SWP_NOZORDER | SWP_FRAMECHANGED | SWP_SHOWWINDOW | SWP_NOREDRAW | SWP_NOCOPYBITS);
    const int64_t tAfterStyle = NowQpc();

    // Release ONLY the splash HWND DirectComposition target (<0.2ms) and IMMEDIATELY attach our
    // ALREADY-PRESENTED Frame 0 DComp visual on the very next line (<0.3ms total gap — zero missed VSync!).
    if (retiringSplash) {
        retiringSplash->DetachHwndOnly();
        std::thread([s = std::move(retiringSplash)]() mutable {
            s->Detach();
        }).detach();
    }

    {
        std::lock_guard scLock(win->scMutex);
        if (!precreatedSwapChain || !BindPrecreatedDCompTargetLocked(*win)) {
            ReleaseSwapChainLocked(*win);
            PresentRevealFrameLocked(*win, 0.0f);
        }
        win->revealStartQpc = NowQpc();
    }
    if (isKeyguardTarget) {
        ApplyHideNativeCaptionAndIcon(h);
        RedrawWindow(h, nullptr, nullptr, RDW_FRAME);
    }
    win->shown.store(true, std::memory_order_release);
    shownWindowCount_.fetch_add(1, std::memory_order_acq_rel);
    win->windowActive = true;
    SetForegroundWindow(h);
    if (!isKeyguardTarget) {
        // Synchronously paint our unified Single-HWND custom titlebar (<- [Icon] Title ... [Lock] - [] X)
        // directly onto Frame 0 (<0.4ms, ZERO external WS_POPUP windows!).
        InvalidateTitlebar(h, *win);
        UpdateWindow(h);
    }
    revealWin_ = win;

    const int64_t tAfterFrame0 = NowQpc();
    const BOOL enableTrans = FALSE;
    DwmSetWindowAttribute(h, DWMWA_TRANSITIONS_FORCEDISABLED, &enableTrans, sizeof(enableTrans));
    const uint64_t prepUs = qpcFreq_ > 0 ? static_cast<uint64_t>((tAfterPrecreate - tStart) * 1000000LL / qpcFreq_) : 0ULL;
    const uint64_t styleUs = qpcFreq_ > 0 ? static_cast<uint64_t>((tAfterStyle - tAfterPrecreate) * 1000000LL / qpcFreq_) : 0ULL;
    const uint64_t scUs = qpcFreq_ > 0 ? static_cast<uint64_t>((tAfterFrame0 - tAfterStyle) * 1000000LL / qpcFreq_) : 0ULL;
    LogClientMessage(
        L"DisplayHost: IN-PLACE morphed single HWND=0x%p to native Win11 '%ls' (%dx%d) prepUs=%llu styleUs=%llu dcompSwapUs=%llu",
        static_cast<void*>(h), win->title.c_str(), outW, outH,
        static_cast<unsigned long long>(prepUs),
        static_cast<unsigned long long>(styleUs),
        static_cast<unsigned long long>(scUs));

    decltype(DisplayCallbacks::onFocus) focusCb;
    {
        std::lock_guard lock(callbackMutex_);
        focusCb = callbacks_.onFocus;
    }
    if (focusCb && win->taskId > 0) {
        focusCb(win->taskId, true);
    }
    if (win->startMaximized) {
        win->startMaximized = false;
        ShowWindow(h, SW_SHOWMAXIMIZED);
    } else if (!isKeyguardTarget && win->taskId > 0) {
        // Guard against cold-boot locale-sync / Display-0->EMU_display_N migration leaving
        // Android's task at a stale default size (e.g. 1024x660) inside a 412x732 morphed HWND.
        RECT contentRc{};
        GetAndroidContentRect(h, *win, contentRc);
        const int32_t cw = contentRc.right - contentRc.left;
        const int32_t ch = contentRc.bottom - contentRc.top;
        if (cw >= 160 && ch >= 120) {
            SendResizeForWindow(win, cw, ch, true);
        }
    }
}

void DisplayHost::ConfigureStartupHelloGate(
    bool required,
    std::function<bool(HWND)> verifyFn,
    std::function<void()> onCanceled) noexcept {
    {
        std::lock_guard lock(helloMutex_);
        startupHelloVerifyFn_ = std::move(verifyFn);
        startupHelloCanceledFn_ = std::move(onCanceled);
    }
    startupHelloRequired_.store(required, std::memory_order_release);
    startupHelloUnlocked_.store(!required, std::memory_order_release);
    startupHelloPromptActive_.store(false, std::memory_order_release);
    LogClientMessage(L"DisplayHost: StartupHelloGate configured required=%d", required ? 1 : 0);
}

void DisplayHost::ConfigureSplashBootMenuCallback(std::function<void(SplashBootChoice)> cb) noexcept {
    std::lock_guard lock(helloMutex_);
    splashBootMenuCb_ = std::move(cb);
}

size_t DisplayHost::OpenAppWindowCount() const noexcept {
    std::lock_guard lock(windowsMutex_);
    size_t count = 0;
    for (const auto& kv : windows_) {
        if (kv.second && kv.second->packageName != "com.android.systemui") {
            ++count;
        }
    }
    return count;
}

void DisplayHost::ConfigureKeyguardWindowCallbacks(
    std::function<void()> onAllAppWindowsClosedFn,
    std::function<void()> onKeyguardClosedFn) noexcept {
    std::lock_guard lock(helloMutex_);
    onAllAppWindowsClosedFn_ = std::move(onAllAppWindowsClosedFn);
    onKeyguardClosedFn_ = std::move(onKeyguardClosedFn);
}

void DisplayHost::ConfigureKeyguardInputCallbacks(
    std::function<void(int, float, float)> onKeyguardPtrFn,
    std::function<void(uint32_t, uint32_t)> onKeyguardKeyFn) noexcept {
    std::lock_guard lock(helloMutex_);
    onKeyguardPtrFn_ = std::move(onKeyguardPtrFn);
    onKeyguardKeyFn_ = std::move(onKeyguardKeyFn);
}

void DisplayHost::ConfigureAppLockCallbacks(
    std::function<bool(const std::string&)> isLockedFn,
    std::function<void(const std::string&, bool)> onLockChangedFn,
    std::function<void(const std::string&)> onUnlockedMinimizeFn,
    std::function<void(const std::string&)> onWindowRestoredFn) noexcept {
    std::lock_guard lock(helloMutex_);
    appLockQueryFn_ = std::move(isLockedFn);
    appLockChangedFn_ = std::move(onLockChangedFn);
    appUnlockedMinimizeFn_ = std::move(onUnlockedMinimizeFn);
    appWindowRestoredFn_ = std::move(onWindowRestoredFn);
}

int DisplayHost::GetTitleBarHeight(HWND hwnd, const TaskWindow& win) noexcept {
    if (!win.customTitlebar.load(std::memory_order_acquire) ||
        win.pendingSplashMorph.load(std::memory_order_acquire)) {
        return 0;
    }
    const UINT cached = win.cachedDpi.load(std::memory_order_acquire);
    const UINT dpi = (cached > 0) ? cached : (hwnd ? GetDpiForWindowCompat(hwnd) : 96u);
    RECT adj{0, 0, 100, 100};
    AdjustRectForDpiCompat(adj, WS_OVERLAPPEDWINDOW, 0, dpi);
    return (std::max)(28, static_cast<int>(-adj.top));
}

bool DisplayHost::GetAndroidContentRect(HWND hwnd, const TaskWindow& win, RECT& outRc) noexcept {
    if (!hwnd || !GetClientRect(hwnd, &outRc)) {
        return false;
    }
    const int tbH = GetTitleBarHeight(hwnd, win);
    outRc.top = (std::min)(outRc.bottom, outRc.top + tbH);
    return true;
}

DisplayHost::TaskWindow::TitleBarBtn DisplayHost::HitTestTitleBarButton(
    int x, int y, int clientW, int titleBarH, UINT dpi) noexcept {
    if (y < 0 || y >= titleBarH || x < 0 || x >= clientW || clientW <= 0 || titleBarH <= 0) {
        return TaskWindow::TitleBarBtn::None;
    }
    const int btnW = MulDiv(46, static_cast<int>(dpi > 0 ? dpi : 96u), 96);
    if (x >= clientW - btnW) return TaskWindow::TitleBarBtn::Close;
    if (x >= clientW - btnW * 2) return TaskWindow::TitleBarBtn::Max;
    if (x >= clientW - btnW * 3) return TaskWindow::TitleBarBtn::Min;
    if (clientW >= btnW * 5) {
        if (x >= clientW - btnW * 4) return TaskWindow::TitleBarBtn::Lock;
        if (x < btnW) return TaskWindow::TitleBarBtn::Back;
    }
    return TaskWindow::TitleBarBtn::None;
}

void DisplayHost::InvalidateTitlebar(HWND hwnd, const TaskWindow& win) noexcept {
    if (!hwnd || !IsWindow(hwnd)) {
        return;
    }
    const int tbH = GetTitleBarHeight(hwnd, win);
    if (tbH <= 0) {
        return;
    }
    RECT rc{};
    if (GetClientRect(hwnd, &rc)) {
        rc.bottom = (std::min)(rc.bottom, static_cast<LONG>(tbH));
        InvalidateRect(hwnd, &rc, FALSE);
    }
}

void DisplayHost::DestroyTitlebarLockButton(TaskWindow& win) noexcept {
    win.lockAnimActive = false;
    win.tbHoveredBtn = TaskWindow::TitleBarBtn::None;
    win.tbPressedBtn = TaskWindow::TitleBarBtn::None;
    win.ncMouseTracked = false;
}

void DisplayHost::SyncTitlebarLockButton(const std::shared_ptr<TaskWindow>& win, bool /*forceRedraw*/) noexcept {
    if (!win || !win->customTitlebar.load(std::memory_order_acquire)) {
        return;
    }
    HWND h = nullptr;
    {
        std::lock_guard scLock(win->scMutex);
        h = win->hwnd;
    }
    if (h && IsWindow(h)) {
        InvalidateTitlebar(h, *win);
    }
}

void DisplayHost::PaintCustomTitlebar(
    HDC hdc,
    HWND hwnd,
    const std::shared_ptr<TaskWindow>& win,
    int w,
    int h) noexcept {
    if (!hdc || !hwnd || !win || w <= 0 || h <= 0) {
        return;
    }

    // Reuse UI-thread scratch DIB (chunked in 256px width steps) so 144Hz border dragging
    // pays ZERO GDI/D2D/DirectWrite object allocation overhead per WM_SIZE pixel!
    static HDC s_tbDc = nullptr;
    static HBITMAP s_tbBmp = nullptr;
    static uint32_t* s_tbPixels = nullptr;
    static int s_tbStride = 0;
    static int s_tbH = 0;

    if (!s_tbDc) {
        s_tbDc = CreateCompatibleDC(hdc);
    }
    if (!s_tbDc) {
        return;
    }
    if (!s_tbBmp || !s_tbPixels || w > s_tbStride || h != s_tbH) {
        const int allocW = ((w + 255) & ~255);
        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = allocW;
        bmi.bmiHeader.biHeight = -h; // top-down
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;

        uint32_t* newPixels = nullptr;
        HBITMAP newBmp = CreateDIBSection(hdc, &bmi, DIB_RGB_COLORS, reinterpret_cast<void**>(&newPixels), nullptr, 0);
        if (!newBmp || !newPixels) {
            if (newBmp) DeleteObject(newBmp);
            return;
        }
        HGDIOBJ prev = SelectObject(s_tbDc, newBmp);
        if (s_tbBmp && prev == s_tbBmp) {
            DeleteObject(s_tbBmp);
        } else if (s_tbBmp) {
            DeleteObject(s_tbBmp);
        }
        s_tbBmp = newBmp;
        s_tbPixels = newPixels;
        s_tbStride = allocW;
        s_tbH = h;
    }
    HDC memDc = s_tbDc;
    uint32_t* pixels = s_tbPixels;
    const int dibStride = s_tbStride;

    const UINT dpi = win->lastDpi > 0 ? win->lastDpi : GetDpiForWindowCompat(hwnd);
    const float s = static_cast<float>(dpi) / 96.0f;
    const bool dark = lastThemeDark_;
    const bool active = win->windowActive;
    const bool isMaximized = (IsZoomed(hwnd) != FALSE);

    // Exact Windows 11 Fluent titlebar surface (#202020 Dark / #F3F3F3 Light) + subtle 1px bottom hairline
    const float bgBaseR = dark ? (32.0f / 255.0f) : (243.0f / 255.0f);
    const float bgBaseG = dark ? (32.0f / 255.0f) : (243.0f / 255.0f);
    const float bgBaseB = dark ? (32.0f / 255.0f) : (243.0f / 255.0f);
    const uint32_t bgPacked = dark ? 0xFF202020u : 0xFFF3F3F3u;
    const uint32_t linePacked = dark ? 0xFF2B2B2Bu : 0xFFE3E3E3u;

    for (int y = 0; y < h; ++y) {
        const uint32_t fill = (y == h - 1) ? linePacked : bgPacked;
        uint32_t* row = pixels + static_cast<size_t>(y) * static_cast<size_t>(dibStride);
        for (int x = 0; x < w; ++x) {
            row[x] = fill;
        }
    }

    const int btnW = MulDiv(46, static_cast<int>(dpi), 96);
    const bool showExtraBtns = (w >= btnW * 5);

    auto sdRoundedBox = [](float px, float py, float bx, float by, float r) noexcept -> float {
        const float qx = std::fabs(px) - bx + r;
        const float qy = std::fabs(py) - by + r;
        const float ox = (std::max)(qx, 0.0f);
        const float oy = (std::max)(qy, 0.0f);
        return std::sqrt(ox * ox + oy * oy) + (std::min)((std::max)(qx, qy), 0.0f) - r;
    };
    auto sdSegment = [](float px, float py, float ax, float ay, float bx, float by) noexcept -> float {
        const float pax = px - ax;
        const float pay = py - ay;
        const float bax = bx - ax;
        const float bay = by - ay;
        const float denom = bax * bax + bay * bay;
        const float t = denom > 1e-6f ? (std::clamp)((pax * bax + pay * bay) / denom, 0.0f, 1.0f) : 0.0f;
        const float dx = pax - bax * t;
        const float dy = pay - bay * t;
        return std::sqrt(dx * dx + dy * dy);
    };
    auto covFromSdf = [](float d) noexcept -> float {
        return (std::clamp)(0.5f - d, 0.0f, 1.0f);
    };

    const float baseGlyphV = dark ? (active ? 0.96f : 0.58f) : (active ? 0.10f : 0.48f);
    const float strokeHalf = 0.55f * s;

    auto drawCell = [&](int x0, int x1, TaskWindow::TitleBarBtn which, auto&& glyphEval) noexcept {
        const int cx0 = (std::max)(0, x0);
        const int cx1 = (std::min)(w, x1);
        if (cx1 <= cx0) return;

        const bool hovered = (win->tbHoveredBtn == which);
        const bool pressed = (win->tbPressedBtn == which);
        const bool isClose = (which == TaskWindow::TitleBarBtn::Close);

        float washR = 0.0f, washG = 0.0f, washB = 0.0f, washA = 0.0f;
        if (hovered || pressed) {
            if (isClose) {
                washR = pressed ? (178.0f / 255.0f) : (196.0f / 255.0f);
                washG = pressed ? (40.0f / 255.0f)  : (43.0f / 255.0f);
                washB = pressed ? (26.0f / 255.0f)  : (28.0f / 255.0f);
                washA = 1.0f;
            } else {
                washR = dark ? 1.0f : 0.0f;
                washG = dark ? 1.0f : 0.0f;
                washB = dark ? 1.0f : 0.0f;
                washA = dark ? (pressed ? 0.14f : 0.085f) : (pressed ? 0.10f : 0.055f);
            }
        }

        const float cellCx = 0.5f * static_cast<float>(x0 + x1);
        const float cellCy = 0.5f * static_cast<float>(h - 1);
        const int maxY = (hovered || pressed) ? h : (h - 1);

        for (int y = 0; y < maxY; ++y) {
            const float py = static_cast<float>(y) + 0.5f;
            uint32_t* row = pixels + static_cast<size_t>(y) * static_cast<size_t>(dibStride);
            for (int x = cx0; x < cx1; ++x) {
                const float px = static_cast<float>(x) + 0.5f;
                float r = bgBaseR;
                float g = bgBaseG;
                float b = bgBaseB;
                if (washA > 0.0f) {
                    const float inv = 1.0f - washA;
                    r = washR * washA + r * inv;
                    g = washG * washA + g * inv;
                    b = washB * washA + b * inv;
                }
                float gr = baseGlyphV, gg = baseGlyphV, gb = baseGlyphV, ga = 0.0f;
                if (isClose && (hovered || pressed)) {
                    gr = gg = gb = 1.0f;
                }
                glyphEval(px - cellCx, py - cellCy, pressed, gr, gg, gb, ga);
                if (ga > 0.0f) {
                    const float inv = 1.0f - ga;
                    r = gr * ga + r * inv;
                    g = gg * ga + g * inv;
                    b = gb * ga + b * inv;
                }
                const uint8_t r8 = static_cast<uint8_t>((std::clamp)(std::lround(r * 255.0f), 0L, 255L));
                const uint8_t g8 = static_cast<uint8_t>((std::clamp)(std::lround(g * 255.0f), 0L, 255L));
                const uint8_t b8 = static_cast<uint8_t>((std::clamp)(std::lround(b * 255.0f), 0L, 255L));
                row[x] = 0xFF000000u | (static_cast<uint32_t>(r8) << 16) | (static_cast<uint32_t>(g8) << 8) | static_cast<uint32_t>(b8);
            }
        }
    };

    // 1. Far-left [<-] Android Back button
    if (showExtraBtns) {
        drawCell(0, btnW, TaskWindow::TitleBarBtn::Back,
            [&](float lx, float ly, bool pressed, float& /*gr*/, float& /*gg*/, float& /*gb*/, float& ga) noexcept {
                const float shiftX = pressed ? -1.0f * s : 0.0f;
                const float tipX = -5.6f * s + shiftX;
                const float tailX = 5.6f * s + shiftX;
                const float wingX = tipX + 4.7f * s;
                const float wingDy = 4.7f * s;
                const float dShaft = sdSegment(lx, ly, tipX + 0.35f * s, 0.0f, tailX, 0.0f) - strokeHalf;
                const float dUpper = sdSegment(lx, ly, tipX, 0.0f, wingX, -wingDy) - strokeHalf;
                const float dLower = sdSegment(lx, ly, tipX, 0.0f, wingX, wingDy) - strokeHalf;
                ga = covFromSdf((std::min)(dShaft, (std::min)(dUpper, dLower)));
            });
    }

    // 2. [Lock] Background keep-alive padlock button (immediately left of Minimize)
    if (showExtraBtns) {
        const float t = (std::clamp)(win->lockAnimT, 0.0f, 1.0f);
        const float accR = static_cast<float>((lastAccentRgb_ >> 16) & 0xFFu) / 255.0f;
        const float accG = static_cast<float>((lastAccentRgb_ >> 8) & 0xFFu) / 255.0f;
        const float accB = static_cast<float>(lastAccentRgb_ & 0xFFu) / 255.0f;
        const float lockR = dark ? (accR + (1.0f - accR) * 0.45f) : (accR * 0.88f);
        const float lockG = dark ? (accG + (1.0f - accG) * 0.45f) : (accG * 0.88f);
        const float lockB = dark ? (accB + (1.0f - accB) * 0.45f) : (accB * 0.88f);
        const float gR = baseGlyphV + (lockR - baseGlyphV) * t;
        const float gG = baseGlyphV + (lockG - baseGlyphV) * t;
        const float gB = baseGlyphV + (lockB - baseGlyphV) * t;

        // Wide-open, unmistakable unlocked padlock silhouette (5.0dp open air gap on the right shackle leg
        // when t=0, gliding smoothly down and snapping shut into the body when t=1!).
        const float bodyCy = 3.25f * s;
        const float bodyHx = 5.00f * s;
        const float bodyHy = 3.50f * s;
        const float bodyR = 1.45f * s;
        const float bodyTop = bodyCy - bodyHy;
        const float liftY = (1.0f - t) * 2.80f * s;
        const float archR = 2.75f * s;
        const float archCy = bodyTop - 2.20f * s - liftY;
        const float leftLegBot = bodyTop + 0.15f * s;
        const float rightLegBot = archCy + t * ((bodyTop + 0.15f * s) - archCy);

        drawCell(w - btnW * 4, w - btnW * 3, TaskWindow::TitleBarBtn::Lock,
            [&](float lx, float ly, bool /*pressed*/, float& gr, float& gg, float& gb, float& ga) noexcept {
                gr = gR; gg = gG; gb = gB;
                const float dBody = sdRoundedBox(lx, ly - bodyCy, bodyHx, bodyHy, bodyR);
                const float bodyCov = covFromSdf(std::fabs(dBody) - strokeHalf);
                const float dDot = std::sqrt(lx * lx + (ly - (bodyCy + 0.05f * s)) * (ly - (bodyCy + 0.05f * s))) - 0.85f * s;
                const float dotCov = covFromSdf(dDot);
                float dSh = 1e6f;
                if (ly <= archCy) {
                    const float dist = std::sqrt(lx * lx + (ly - archCy) * (ly - archCy));
                    dSh = std::fabs(dist - archR) - strokeHalf;
                } else {
                    const float dL = sdSegment(lx, ly, -archR, archCy, -archR, leftLegBot) - strokeHalf;
                    const float dR = (rightLegBot >= archCy)
                        ? (sdSegment(lx, ly, archR, archCy, archR, rightLegBot) - strokeHalf)
                        : 1e6f;
                    dSh = (std::min)(dL, dR);
                }
                const float insideBody = covFromSdf((bodyTop + 0.25f * s) - ly);
                const float shCov = covFromSdf(dSh) * (1.0f - insideBody);
                ga = (std::max)((std::max)(bodyCov, dotCov), shCov);
            });
    }

    // 3-5. System caption button backgrounds ([—], [□]/[❐], [×]); glyphs rendered below via native
    // Windows 11 `Segoe Fluent Icons` font (\uE921 / \uE922 / \uE923 / \uE8BB) so they are
    // 100% pixel-identical to Edge, Antigravity, and Windows 11 Explorer!
    auto noopGlyph = [](float, float, bool, float&, float&, float&, float& ga) noexcept { ga = 0.0f; };
    drawCell(w - btnW * 3, w - btnW * 2, TaskWindow::TitleBarBtn::Min, noopGlyph);
    drawCell(w - btnW * 2, w - btnW, TaskWindow::TitleBarBtn::Max, noopGlyph);
    drawCell(w - btnW, w, TaskWindow::TitleBarBtn::Close, noopGlyph);

    // 6. [AppIcon] + Title text + native `Segoe Fluent Icons` caption glyphs in ONE DirectWrite pass
    const int contentLeft = showExtraBtns ? (btnW + MulDiv(4, static_cast<int>(dpi), 96)) : MulDiv(10, static_cast<int>(dpi), 96);
    const int contentRight = (showExtraBtns ? (w - btnW * 4) : (w - btnW * 3)) - MulDiv(8, static_cast<int>(dpi), 96);
    int textStartX = contentLeft;

    if (win->hIconSmall && contentLeft + MulDiv(16, static_cast<int>(dpi), 96) < contentRight) {
        const int iconSz = MulDiv(16, static_cast<int>(dpi), 96);
        const int iconX = contentLeft + MulDiv(4, static_cast<int>(dpi), 96);
        const int iconY = (std::max)(0, ((h - 1) - iconSz) / 2);
        DrawIconEx(memDc, iconX, iconY, win->hIconSmall, iconSz, iconSz, 0, nullptr, DI_NORMAL);
        textStartX = iconX + iconSz + MulDiv(8, static_cast<int>(dpi), 96);
    }

    {
        static ID2D1Factory* s_d2d = nullptr;
        static IDWriteFactory* s_dw = nullptr;
        static ID2D1DCRenderTarget* s_rt = nullptr;
        static ID2D1SolidColorBrush* s_glyphBrush = nullptr;
        static ID2D1SolidColorBrush* s_whiteBrush = nullptr;
        static IDWriteTextFormat* s_titleFmt = nullptr;
        static IDWriteTextFormat* s_iconFmt = nullptr;
        static UINT s_cachedFmtDpi = 0;

        if (!s_d2d) {
            D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, &s_d2d);
        }
        if (!s_dw) {
            DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), reinterpret_cast<IUnknown**>(&s_dw));
        }
        if (s_d2d && !s_rt) {
            D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
                D2D1_RENDER_TARGET_TYPE_SOFTWARE,
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE),
                96.0f, 96.0f);
            if (SUCCEEDED(s_d2d->CreateDCRenderTarget(&props, &s_rt)) && s_rt) {
                s_rt->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f), &s_glyphBrush);
                s_rt->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f), &s_whiteBrush);
            }
        }
        if (s_dw && (s_cachedFmtDpi != dpi || !s_titleFmt || !s_iconFmt)) {
            if (s_titleFmt) { s_titleFmt->Release(); s_titleFmt = nullptr; }
            if (s_iconFmt) { s_iconFmt->Release(); s_iconFmt = nullptr; }
            const float fontSize = 12.0f * s;
            if (SUCCEEDED(s_dw->CreateTextFormat(
                    L"Segoe UI Variable Text", nullptr,
                    DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                    fontSize, L"", &s_titleFmt)) && s_titleFmt) {
                s_titleFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
                s_titleFmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                s_titleFmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
                IDWriteInlineObject* ellipsis = nullptr;
                if (SUCCEEDED(s_dw->CreateEllipsisTrimmingSign(s_titleFmt, &ellipsis)) && ellipsis) {
                    DWRITE_TRIMMING trim{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
                    s_titleFmt->SetTrimming(&trim, ellipsis);
                    ellipsis->Release();
                }
            }
            const float iconFontSize = 10.0f * s;
            if (SUCCEEDED(s_dw->CreateTextFormat(
                    L"Segoe Fluent Icons", nullptr,
                    DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                    iconFontSize, L"", &s_iconFmt)) && s_iconFmt) {
                s_iconFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                s_iconFmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                s_iconFmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            }
            s_cachedFmtDpi = dpi;
        }
        if (s_rt && s_glyphBrush) {
            const RECT bindRc{0, 0, w, h - 1};
            if (SUCCEEDED(s_rt->BindDC(memDc, &bindRc))) {
                s_glyphBrush->SetColor(D2D1::ColorF(baseGlyphV, baseGlyphV, baseGlyphV, 1.0f));
                s_rt->BeginDraw();
                s_rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);

                // Title text
                if (s_titleFmt && !win->title.empty() && textStartX + 12 < contentRight) {
                    const D2D1_RECT_F layout = D2D1::RectF(
                        static_cast<float>(textStartX), 0.0f,
                        static_cast<float>(contentRight), static_cast<float>(h - 1));
                    s_rt->DrawTextW(
                        win->title.c_str(),
                        static_cast<UINT32>(win->title.size()),
                        s_titleFmt, layout, s_glyphBrush, D2D1_DRAW_TEXT_OPTIONS_CLIP);
                }

                // Official Windows 11 Segoe Fluent Icons for [—], [□]/[❐], [×]
                if (s_iconFmt) {
                    const wchar_t minGlyph[2] = { L'\uE921', L'\0' };
                    const wchar_t maxGlyph[2] = { isMaximized ? L'\uE923' : L'\uE922', L'\0' };
                    const wchar_t closeGlyph[2] = { L'\uE8BB', L'\0' };

                    const D2D1_RECT_F minRc = D2D1::RectF(
                        static_cast<float>(w - btnW * 3), 0.0f,
                        static_cast<float>(w - btnW * 2), static_cast<float>(h - 1));
                    const D2D1_RECT_F maxRc = D2D1::RectF(
                        static_cast<float>(w - btnW * 2), 0.0f,
                        static_cast<float>(w - btnW), static_cast<float>(h - 1));
                    const D2D1_RECT_F closeRc = D2D1::RectF(
                        static_cast<float>(w - btnW), 0.0f,
                        static_cast<float>(w), static_cast<float>(h - 1));

                    s_rt->DrawTextW(minGlyph, 1, s_iconFmt, minRc, s_glyphBrush);
                    s_rt->DrawTextW(maxGlyph, 1, s_iconFmt, maxRc, s_glyphBrush);
                    const bool closeHot =
                        (win->tbHoveredBtn == TaskWindow::TitleBarBtn::Close ||
                         win->tbPressedBtn == TaskWindow::TitleBarBtn::Close);
                    s_rt->DrawTextW(closeGlyph, 1, s_iconFmt, closeRc, (closeHot && s_whiteBrush) ? s_whiteBrush : s_glyphBrush);
                }

                s_rt->EndDraw();
            }
        }
    }

    BitBlt(hdc, 0, 0, w, h, memDc, 0, 0, SRCCOPY);
}
void DisplayHost::PostUiCallback(std::function<void()> fn) noexcept {
    if (!fn || !running_.load(std::memory_order_acquire) || !msgHwnd_) {
        return;
    }
    UiCommand cmd{};
    cmd.type = UiCmdType::InvokeCallback;
    cmd.callback = std::move(fn);
    PostUiCommand(std::move(cmd));
}

HWND DisplayHost::GetActiveWindowForDialog() const noexcept {
    if (splashHwnd_ && IsWindow(splashHwnd_)) {
        return splashHwnd_;
    }
    HWND fg = GetForegroundWindow();
    if (fg) {
        DWORD fgPid = 0;
        GetWindowThreadProcessId(fg, &fgPid);
        if (fgPid == GetCurrentProcessId()) {
            return fg;
        }
    }
    {
        std::lock_guard lock(windowsMutex_);
        for (const auto& kv : windows_) {
            if (kv.second) {
                std::lock_guard scLock(kv.second->scMutex);
                if (kv.second->hwnd && IsWindow(kv.second->hwnd) && IsWindowVisible(kv.second->hwnd)) {
                    return kv.second->hwnd;
                }
            }
        }
    }
    return msgHwnd_;
}

void DisplayHost::TriggerStartupHelloPromptIfNeeded(HWND ownerHwnd) noexcept {
    if (!startupHelloRequired_.load(std::memory_order_acquire) ||
        startupHelloUnlocked_.load(std::memory_order_acquire)) {
        return;
    }
    if (startupHelloPromptActive_.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    std::function<bool(HWND)> fn;
    {
        std::lock_guard lock(helloMutex_);
        fn = startupHelloVerifyFn_;
    }
    LogClientMessage(L"DisplayHost: StartupHelloGate triggering Windows Hello prompt (owner=0x%p)",
        static_cast<void*>(ownerHwnd));
    std::thread([this, ownerHwnd, fn = std::move(fn)]() {
        const bool verified = fn ? fn(ownerHwnd) : true;
        UiCommand cmd{};
        cmd.type = UiCmdType::StartupHelloResult;
        cmd.allowShow = verified;
        PostUiCommand(std::move(cmd));
    }).detach();
}

void DisplayHost::ExecuteStartupHelloResult(bool verified) noexcept {
    startupHelloPromptActive_.store(false, std::memory_order_release);
    if (verified) {
        startupHelloUnlocked_.store(true, std::memory_order_release);
        LogClientMessage(L"DisplayHost: StartupHelloGate VERIFIED -> unlocking app reveal");
        // Reveal any non-splash task windows that were held back while awaiting Windows Hello.
        if (!splashSession_) {
            std::vector<int32_t> pendingIds;
            {
                std::lock_guard lock(windowsMutex_);
                for (const auto& kv : windows_) {
                    if (kv.second && kv.second->allowShow.load(std::memory_order_acquire) &&
                        !kv.second->shown.load(std::memory_order_acquire) &&
                        !kv.second->pendingSplashMorph.load(std::memory_order_acquire)) {
                        pendingIds.push_back(kv.first);
                    }
                }
            }
            for (int32_t tid : pendingIds) {
                ExecuteShow(tid);
            }
        }
        return;
    }

    LogClientMessage(L"DisplayHost: StartupHelloGate CANCELED/FAILED -> shutting down without revealing apps");
    if (splashSession_) {
        splashSession_->Detach();
        splashSession_.reset();
    }
    splashActive_.store(false, std::memory_order_release);
    if (splashHwnd_) {
        HWND h = splashHwnd_;
        splashHwnd_ = nullptr;
        ShowWindow(h, SW_HIDE);
        DestroyWindow(h);
    }
    std::function<void()> cancelFn;
    {
        std::lock_guard lock(helloMutex_);
        cancelFn = startupHelloCanceledFn_;
    }
    if (cancelFn) {
        cancelFn();
    }
}

void DisplayHost::TickSplashAndRevealOnUiThread(int64_t& lastTickQpc) noexcept {
    const int64_t nowQpc = NowQpc();
    float dt = (qpcFreq_ > 0) ? (static_cast<float>(nowQpc - lastTickQpc) / static_cast<float>(qpcFreq_)) : 0.016f;
    lastTickQpc = nowQpc;
    dt = (std::clamp)(dt, 0.001f, 0.05f);

    if (splashSession_) {
        if (!splashSession_->IsBootMenuActive() &&
            splashAppReadyDueQpc_ != 0 && !splashAdoptedNotified_ && nowQpc >= splashAppReadyDueQpc_) {
            if (startupHelloRequired_.load(std::memory_order_acquire) &&
                !startupHelloUnlocked_.load(std::memory_order_acquire)) {
                // Hold smoothly on the splash screen while Windows Hello authenticates the user!
                TriggerStartupHelloPromptIfNeeded(splashHwnd_);
                splashSession_->TickAndRender(dt);
                return;
            }
            const int32_t tid = splashAppReadyTaskId_;
            splashAppReadyDueQpc_ = 0;
            std::wstring title = L"OpenWsa App";
            {
                std::lock_guard lock(windowsMutex_);
                const auto it = windows_.find(tid);
                if (it != windows_.end() && it->second && !it->second->title.empty()) {
                    title = it->second->title;
                }
            }
            splashAdoptedNotified_ = true;
            // Morph the borderless splash card to the EXACT visible Win11 frame (`adoptedVisualRect_`,
            // excluding invisible 7px resize shadows on L/R/B) so switching to WS_OVERLAPPEDWINDOW has 0px inward snap!
            splashSession_->SetAdoptedTarget(adoptedVisualRect_, adoptedClientRect_, title);
            LogClientMessage(
                L"DisplayHost: 1000ms page-load grace complete -> starting Single-HWND morph for task=%d '%ls'",
                tid, title.c_str());
        }

        const SplashTickResult res = splashSession_->TickAndRender(dt);
        if (res == SplashTickResult::ReadyForAppReveal) {
            TransitionAdoptedWindowToNativeReveal();
        } else if (res == SplashTickResult::BootMenuBootloader ||
                   res == SplashTickResult::BootMenuRecovery ||
                   res == SplashTickResult::BootMenuPowerOff) {
            const SplashBootChoice choice =
                (res == SplashTickResult::BootMenuBootloader) ? SplashBootChoice::Bootloader :
                (res == SplashTickResult::BootMenuRecovery) ? SplashBootChoice::Recovery :
                                                              SplashBootChoice::PowerOff;
            splashCancelSuppressUntilQpc_.store(NowQpc() + 30LL * qpcFreq_, std::memory_order_release);
            splashSession_->Detach();
            splashSession_.reset();
            splashActive_.store(false, std::memory_order_release);
            splashAdoptedTaskId_.store(0, std::memory_order_release);
            if (splashHwnd_) {
                HWND h = splashHwnd_;
                splashHwnd_ = nullptr;
                const BOOL disableTrans = TRUE;
                DwmSetWindowAttribute(h, DWMWA_TRANSITIONS_FORCEDISABLED, &disableTrans, sizeof(disableTrans));
                ShowWindow(h, SW_HIDE);
                DestroyWindow(h);
            }
            std::function<void(SplashBootChoice)> bootCb;
            {
                std::lock_guard lock(helloMutex_);
                bootCb = splashBootMenuCb_;
            }
            if (bootCb) {
                bootCb(choice);
            }
        } else if (res == SplashTickResult::FinishedNoApp) {
            splashSession_->Detach();
            splashSession_.reset();
            splashActive_.store(false, std::memory_order_release);
            if (splashHwnd_) {
                HWND h = splashHwnd_;
                splashHwnd_ = nullptr;
                const BOOL disableTrans = TRUE;
                DwmSetWindowAttribute(h, DWMWA_TRANSITIONS_FORCEDISABLED, &disableTrans, sizeof(disableTrans));
                ShowWindow(h, SW_HIDE);
                DestroyWindow(h);
            }
        }
        return;
    }

    if (kgHandoffHwnd_) {
        if (!IsWindow(kgHandoffHwnd_)) {
            if (kgHandoffWin_) {
                std::lock_guard scLock(kgHandoffWin_->scMutex);
                ReleaseSwapChainLocked(*kgHandoffWin_);
                ReleaseCanvasLocked(*kgHandoffWin_);
                kgHandoffWin_->hwnd = nullptr;
            }
            kgHandoffWin_.reset();
            kgHandoffHwnd_ = nullptr;
            kgHandoffMorphActive_ = false;
            kgHandoffAppAdopted_ = false;
            kgHandoffFrameSnapped_ = false;
        } else if (!kgHandoffAppAdopted_ && nowQpc >= kgHandoffDeadlineQpc_) {
            HWND stale = kgHandoffHwnd_;
            kgHandoffHwnd_ = nullptr;
            hwndMap_.erase(stale);
            if (kgHandoffWin_) {
                std::lock_guard scLock(kgHandoffWin_->scMutex);
                ReleaseSwapChainLocked(*kgHandoffWin_);
                ReleaseCanvasLocked(*kgHandoffWin_);
                kgHandoffWin_->hwnd = nullptr;
            }
            kgHandoffWin_.reset();
            kgHandoffMorphActive_ = false;
            kgHandoffAppAdopted_ = false;
            kgHandoffFrameSnapped_ = false;
            DestroyWindow(stale);
            LogClientMessage(L"DisplayHost: Keyguard handoff timeout -> closed unused handoff HWND");
        } else if (kgHandoffWin_) {
            const float morphElapsed = (qpcFreq_ > 0)
                ? (static_cast<float>(nowQpc - kgHandoffMorphStartQpc_) / static_cast<float>(qpcFreq_))
                : 0.30f;
            constexpr float kMorphDurSec = 0.26f;
            const float rawU = (std::clamp)(morphElapsed / kMorphDurSec, 0.0f, 1.0f);
            // EaseOutCubic: immediate zero-lag takeoff on the very first frame after PIN verification!
            const float inv = 1.0f - rawU;
            const float easeU = 1.0f - inv * inv * inv;

            if (rawU < 1.0f) {
                const auto lerpInt = [](LONG a, LONG b, float t) noexcept -> int {
                    return static_cast<int>(std::lround(static_cast<float>(a) + static_cast<float>(b - a) * t));
                };
                const int curL = lerpInt(kgHandoffStartRect_.left, kgHandoffTargetRect_.left, easeU);
                const int curT = lerpInt(kgHandoffStartRect_.top, kgHandoffTargetRect_.top, easeU);
                const int curR = lerpInt(kgHandoffStartRect_.right, kgHandoffTargetRect_.right, easeU);
                const int curB = lerpInt(kgHandoffStartRect_.bottom, kgHandoffTargetRect_.bottom, easeU);
                const int curW = (std::max)(240, curR - curL);
                const int curH = (std::max)(180, curB - curT);
                SetWindowPos(
                    kgHandoffHwnd_, nullptr, curL, curT, curW, curH,
                    SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOREDRAW | SWP_NOCOPYBITS);
            } else if (!kgHandoffFrameSnapped_) {
                kgHandoffFrameSnapped_ = true;
                SetWindowPos(
                    kgHandoffHwnd_, nullptr,
                    kgHandoffTargetRect_.left, kgHandoffTargetRect_.top,
                    (std::max)(240, static_cast<int>(kgHandoffTargetRect_.right - kgHandoffTargetRect_.left)),
                    (std::max)(180, static_cast<int>(kgHandoffTargetRect_.bottom - kgHandoffTargetRect_.top)),
                    SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOREDRAW | SWP_NOCOPYBITS);
                RedrawWindow(kgHandoffHwnd_, nullptr, nullptr, RDW_FRAME | RDW_UPDATENOW);
            }

            if (kgHandoffAppAdopted_ && rawU >= 1.0f) {
                bool hasAppFrame = false;
                {
                    std::lock_guard scLock(kgHandoffWin_->scMutex);
                    const int32_t expW = kgHandoffWin_->shellRight.load(std::memory_order_acquire) -
                        kgHandoffWin_->shellLeft.load(std::memory_order_acquire);
                    const int32_t expH = kgHandoffWin_->shellBottom.load(std::memory_order_acquire) -
                        kgHandoffWin_->shellTop.load(std::memory_order_acquire);
                    hasAppFrame = (kgHandoffWin_->canvasSrv != nullptr &&
                        kgHandoffWin_->canvasW >= static_cast<uint32_t>((std::max)(160, expW - 16)) &&
                        kgHandoffWin_->canvasH >= static_cast<uint32_t>((std::max)(120, expH - 16)));
                }

                if (hasAppFrame || morphElapsed >= 1.80f) {
                    HWND targetHwnd = kgHandoffHwnd_;
                    std::shared_ptr<TaskWindow> appWin = kgHandoffWin_;
                    kgHandoffHwnd_ = nullptr;
                    kgHandoffWin_.reset();
                    kgHandoffMorphActive_ = false;
                    kgHandoffAppAdopted_ = false;
                    kgHandoffFrameSnapped_ = false;

                    appWin->windowActive = true;
                    appWin->shown.store(true, std::memory_order_release);
                    SetForegroundWindow(targetHwnd);
                    SyncTitlebarLockButton(appWin, true);
                    {
                        std::lock_guard scLock(appWin->scMutex);
                        appWin->revealDarkTheme = lastThemeDark_;
                        appWin->revealActive.store(true, std::memory_order_release);
                        PresentRevealFrameLocked(*appWin, 0.0f);
                        appWin->revealStartQpc = NowQpc();
                    }
                    revealWin_ = appWin;
                    LogClientMessage(
                        L"DisplayHost: Keyguard -> App morph done task=%d '%ls' (hasFrame=%d) -> starting Google 4-color rainbow wave reveal!",
                        appWin->taskId, appWin->title.c_str(), hasAppFrame ? 1 : 0);
                }
            }
        }
    }

    if (revealWin_) {
        std::shared_ptr<TaskWindow> win = revealWin_;
        bool finished = false;
        {
            std::lock_guard scLock(win->scMutex);
            const float elapsedSec = (qpcFreq_ > 0)
                ? (static_cast<float>(nowQpc - win->revealStartQpc) / static_cast<float>(qpcFreq_))
                : 1.50f;
            // Start the rainbow reveal wave immediately after window reaches full size (zero empty-black stall!).
            constexpr float kRevealDurationSec = 1.25f;
            const float progress = (std::clamp)(elapsedSec / kRevealDurationSec, 0.0f, 1.0f);
            PresentRevealFrameLocked(*win, progress);
            if (progress >= 1.0f) {
                // PresentRevealFrameLocked(*win, 1.0f) ALREADY rendered 100% pure live appTex via the
                // pixel shader (safe across all DXGI formats/dimensions) and presented it. Do NOT follow
                // up with a redundant CopyResource + second Present, which silently fails on format
                // mismatch and flips a blank black backbuffer right after the rainbow completes!
                win->revealActive.store(false, std::memory_order_release);
                finished = true;
            }
        }
        if (finished) {
            HWND h = nullptr;
            {
                std::lock_guard scLock(win->scMutex);
                h = win->hwnd;
            }
            if (h && IsWindow(h)) {
                // Now that animation is 100% finished, finalize COM taskbar AUMID cleanly with zero visual impact!
                ApplyWindowIconAndTaskbarIdentity(
                    h, win->taskId, win->packageName, win->title, win->lastDpi,
                    win->hIconSmall, win->hIconBig, &win->usesBrandIcon);
                // Re-sync titlebar overlay in case icon/bounds refined after reveal completed.
                SyncTitlebarLockButton(win, true);
                // Re-verify Android task bounds match the final Windows client area after reveal
                // (prevents any bottom black bar if locale-recreation happened mid-reveal).
                if (win->taskId > 0 && !win->resizing.load(std::memory_order_acquire)) {
                    RECT contentRc{};
                    GetAndroidContentRect(h, *win, contentRc);
                    const int32_t cw = contentRc.right - contentRc.left;
                    const int32_t ch = contentRc.bottom - contentRc.top;
                    const int32_t curW = win->androidRight.load(std::memory_order_acquire) - win->androidLeft.load(std::memory_order_acquire);
                    const int32_t curH = win->androidBottom.load(std::memory_order_acquire) - win->androidTop.load(std::memory_order_acquire);
                    if (cw >= 160 && ch >= 120 &&
                        (std::abs(cw - curW) > 4 || std::abs(ch - curH) > 4 ||
                         std::abs(cw - static_cast<int32_t>(win->scWidth.load(std::memory_order_acquire))) > 4 ||
                         std::abs(ch - static_cast<int32_t>(win->scHeight.load(std::memory_order_acquire))) > 4)) {
                        SendResizeForWindow(win, cw, ch, true);
                    }
                }
            }
            revealWin_.reset();
            LogClientMessage(L"DisplayHost: live HLSL bottom-up reveal completed cleanly -> directBlit active");
        }
    }
}

void DisplayHost::ExecuteSetClipboard(const std::wstring& text) noexcept {
    if (!msgHwnd_ || !OpenClipboard(msgHwnd_)) {
        return;
    }
    EmptyClipboard();
    const size_t bytes = (text.size() + 1) * sizeof(wchar_t);
    HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (hMem) {
        void* dst = GlobalLock(hMem);
        if (dst) {
            std::memcpy(dst, text.c_str(), bytes);
            GlobalUnlock(hMem);
            if (!SetClipboardData(CF_UNICODETEXT, hMem)) {
                GlobalFree(hMem);
            }
        } else {
            GlobalFree(hMem);
        }
    }
    CloseClipboard();
    // Record sequence number so WM_CLIPBOARDUPDATE triggered by our own write won't echo back.
    lastAppliedClipSeq_.store(GetClipboardSequenceNumber(), std::memory_order_release);
}

void DisplayHost::HandleHostClipboardUpdate(bool forceSync) noexcept {
    if (!forceSync) {
        const DWORD seq = GetClipboardSequenceNumber();
        if (seq != 0 && seq == lastAppliedClipSeq_.load(std::memory_order_acquire)) {
            return;
        }
    }
    if (!IsClipboardFormatAvailable(CF_UNICODETEXT) || !OpenClipboard(msgHwnd_)) {
        return;
    }
    std::wstring text;
    if (HANDLE hData = GetClipboardData(CF_UNICODETEXT)) {
        if (const auto* ptr = static_cast<const wchar_t*>(GlobalLock(hData))) {
            text = ptr;
            GlobalUnlock(hData);
        }
    }
    CloseClipboard();
    if (text.empty()) {
        return;
    }
    decltype(DisplayCallbacks::onClipboardChanged) cb;
    {
        std::lock_guard lock(callbackMutex_);
        cb = callbacks_.onClipboardChanged;
    }
    if (cb) {
        cb(text);
    }
}

void DisplayHost::HandleHostThemeChanged(bool forceNotify) noexcept {
    bool darkMode = false;
    {
        DWORD val = 1;
        DWORD sz = sizeof(val);
        DWORD type = 0;
        if (RegGetValueW(
                HKEY_CURRENT_USER,
                L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                L"AppsUseLightTheme",
                RRF_RT_REG_DWORD,
                &type,
                &val,
                &sz) == ERROR_SUCCESS) {
            darkMode = (val == 0);
        }
    }

    uint8_t r = 0, g = 120, b = 212; // Windows default Fluent Blue fallback
    {
        DWORD dwmAccent = 0;
        DWORD sz = sizeof(dwmAccent);
        DWORD type = 0;
        if (RegGetValueW(
                HKEY_CURRENT_USER,
                L"Software\\Microsoft\\Windows\\DWM",
                L"AccentColor",
                RRF_RT_REG_DWORD,
                &type,
                &dwmAccent,
                &sz) == ERROR_SUCCESS) {
            // DWM\AccentColor is ABGR (0xAABBGGRR)
            r = static_cast<uint8_t>(dwmAccent & 0xFFu);
            g = static_cast<uint8_t>((dwmAccent >> 8) & 0xFFu);
            b = static_cast<uint8_t>((dwmAccent >> 16) & 0xFFu);
        } else if (RegGetValueW(
                HKEY_CURRENT_USER,
                L"Software\\Microsoft\\Windows\\DWM",
                L"ColorizationColor",
                RRF_RT_REG_DWORD,
                &type,
                &dwmAccent,
                &sz) == ERROR_SUCCESS) {
            // DWM\ColorizationColor is ARGB (0xAARRGGBB)
            r = static_cast<uint8_t>((dwmAccent >> 16) & 0xFFu);
            g = static_cast<uint8_t>((dwmAccent >> 8) & 0xFFu);
            b = static_cast<uint8_t>(dwmAccent & 0xFFu);
        }
    }

    const uint32_t rgb = (static_cast<uint32_t>(r) << 16) | (static_cast<uint32_t>(g) << 8) | static_cast<uint32_t>(b);
    const bool firstInit = !themeBaselineInit_;
    const bool darkChanged = firstInit || (darkMode != lastThemeDark_);
    const bool colorChanged = firstInit || (rgb != lastAccentRgb_);
    themeBaselineInit_ = true;
    lastThemeDark_ = darkMode;
    lastAccentRgb_ = rgb;

    if (!forceNotify && !darkChanged && !colorChanged) {
        return;
    }

    if (splashSession_) {
        splashSession_->OnSystemThemeChanged();
    }

    // Immediately flip Win11 DWM Dark/Light titlebar on all live Android app HWNDs.
    if (darkChanged || forceNotify) {
        const BOOL useDark = darkMode ? TRUE : FALSE;
        for (const auto& kv : hwndMap_) {
            HWND h = kv.first;
            if (h && IsWindow(h)) {
                DwmSetWindowAttribute(h, DWMWA_USE_IMMERSIVE_DARK_MODE, &useDark, sizeof(useDark));
                RedrawWindow(h, nullptr, nullptr, RDW_FRAME | RDW_INVALIDATE | RDW_UPDATENOW);
            }
        }
    }
    for (const auto& kv : hwndMap_) {
        if (kv.second) {
            SyncTitlebarLockButton(kv.second, true);
        }
    }

    if (colorChanged || forceNotify) {
        const COLORREF brandAcc = openwsa::brand::NormalizeBrandAccent(r, g, b);
        if (splashHwnd_ && IsWindow(splashHwnd_)) {
            const UINT sDpi = GetDpiForWindowCompat(splashHwnd_);
            if (HICON ns = openwsa::brand::CreateBrandHIcon(GetSystemMetricsForDpi(SM_CXSMICON, sDpi), brandAcc)) {
                SendMessageW(splashHwnd_, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(ns));
                if (splashIconSmall_) DestroyIcon(splashIconSmall_);
                splashIconSmall_ = ns;
            }
            if (HICON nb = openwsa::brand::CreateBrandHIcon(GetSystemMetricsForDpi(SM_CXICON, sDpi), brandAcc)) {
                SendMessageW(splashHwnd_, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(nb));
                if (splashIconBig_) DestroyIcon(splashIconBig_);
                splashIconBig_ = nb;
            }
        }
        for (auto& kv : hwndMap_) {
            HWND h = kv.first;
            auto& w = kv.second;
            if (h && IsWindow(h) && w && w->usesBrandIcon) {
                const UINT wDpi = w->lastDpi ? w->lastDpi : GetDpiForWindowCompat(h);
                if (HICON ns = openwsa::brand::CreateBrandHIcon(GetSystemMetricsForDpi(SM_CXSMICON, wDpi), brandAcc)) {
                    SendMessageW(h, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(ns));
                    if (w->hIconSmall) DestroyIcon(w->hIconSmall);
                    w->hIconSmall = ns;
                }
                if (HICON nb = openwsa::brand::CreateBrandHIcon(GetSystemMetricsForDpi(SM_CXICON, wDpi), brandAcc)) {
                    SendMessageW(h, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(nb));
                    if (w->hIconBig) DestroyIcon(w->hIconBig);
                    w->hIconBig = nb;
                }
            }
        }
        openwsa::brand::SyncOnDiskBrandIconsAsync(
            openwsa::brand::ResolveOpenWsaRootFromModule(),
            brandAcc,
            !firstInit,
            false);
    }

    // Do not fire callback during initial hidden-window baseline init (DeviceHost runs initial boot sync).
    if (firstInit && !forceNotify) {
        return;
    }

    LogClientMessage(
        L"DisplayHost: host theme changed -> dark=%u accent=#%02X%02X%02X",
        darkMode ? 1u : 0u,
        static_cast<unsigned>(r), static_cast<unsigned>(g), static_cast<unsigned>(b));

    decltype(DisplayCallbacks::onThemeChanged) cb;
    {
        std::lock_guard lock(callbackMutex_);
        cb = callbacks_.onThemeChanged;
    }
    if (cb) {
        cb(darkMode, r, g, b);
    }
}

bool DisplayHost::ComputeImeCaretScreenRect(
    HWND hwnd, const std::shared_ptr<TaskWindow>& win, RECT& outScreenRect) noexcept {
    if (!hwnd || !win) {
        return false;
    }
    const float ax = win->imeCursorX;
    const float ay = win->imeCursorY;
    RECT rc{};
    if (!GetAndroidContentRect(hwnd, *win, rc)) {
        return false;
    }
    const int cw = (std::max)(1, static_cast<int>(rc.right - rc.left));
    const int ch = (std::max)(1, static_cast<int>(rc.bottom - rc.top));
    const int32_t aL = win->androidLeft.load(std::memory_order_acquire);
    const int32_t aT = win->androidTop.load(std::memory_order_acquire);
    const int32_t aR = win->androidRight.load(std::memory_order_acquire);
    const int32_t aB = win->androidBottom.load(std::memory_order_acquire);
    const int32_t aW = (aR > aL) ? (aR - aL) : cw;
    const int32_t aH = (aB > aT) ? (aB - aT) : ch;

    int cx = 0;
    int cy = 0;
    if (ax >= 0.0f && ay >= 0.0f) {
        cx = static_cast<int>((ax - static_cast<float>(aL)) * static_cast<float>(cw) / static_cast<float>(aW));
        cy = static_cast<int>((ay - static_cast<float>(aT)) * static_cast<float>(ch) / static_cast<float>(aH));
    } else if (win->leftDownX >= 0.0f && win->leftDownY >= 0.0f && (win->leftDownX > 0.5f || win->leftDownY > 0.5f)) {
        cx = static_cast<int>((win->leftDownX - static_cast<float>(aL)) * static_cast<float>(cw) / static_cast<float>(aW));
        cy = static_cast<int>((win->leftDownY - static_cast<float>(aT)) * static_cast<float>(ch) / static_cast<float>(aH));
    } else {
        cx = cw / 3;
        cy = ch / 4;
    }
    cx = rc.left + (std::clamp)(cx, 8, (std::max)(8, cw - 8));
    cy = rc.top + (std::clamp)(cy, 8, (std::max)(8, ch - 8));

    POINT topPt{cx, (std::max)(static_cast<int>(rc.top), cy - 22)};
    POINT botPt{cx + 2, cy + 4};
    ClientToScreen(hwnd, &topPt);
    ClientToScreen(hwnd, &botPt);
    outScreenRect.left = topPt.x;
    outScreenRect.top = topPt.y;
    outScreenRect.right = botPt.x;
    outScreenRect.bottom = botPt.y;
    return true;
}

void DisplayHost::AttachTsfToWindow(HWND hwnd, const std::shared_ptr<TaskWindow>& win) noexcept {
    if (!hwnd || !win || win->packageName == "com.android.systemui" || !tsfMgr_.IsReady()) {
        return;
    }
    if (win->tsfCtx) {
        tsfMgr_.DetachWindow(hwnd, win->tsfCtx);
        win->tsfCtx.reset();
    }
    std::weak_ptr<TaskWindow> weakWin = win;
    TsfCallbacks tcbs{};
    tcbs.getCaretScreenRect = [this, hwnd, weakWin](RECT& outRc) -> bool {
        auto w = weakWin.lock();
        return w ? ComputeImeCaretScreenRect(hwnd, w, outRc) : false;
    };
    tcbs.getWindowScreenRect = [hwnd](RECT& outRc) -> bool {
        RECT cr{};
        if (!GetClientRect(hwnd, &cr)) return false;
        POINT tl{cr.left, cr.top};
        POINT br{cr.right, cr.bottom};
        ClientToScreen(hwnd, &tl);
        ClientToScreen(hwnd, &br);
        outRc = {tl.x, tl.y, br.x, br.y};
        return true;
    };
    tcbs.onComposingText = [this](const std::wstring& compText, int32_t cursorPos) {
        decltype(DisplayCallbacks::onImeComposingText) cb;
        {
            std::lock_guard lock(callbackMutex_);
            cb = callbacks_.onImeComposingText;
        }
        if (cb) {
            cb(compText, cursorPos);
        }
    };
    tcbs.onCommitText = [this](const std::wstring& committed) {
        decltype(DisplayCallbacks::onImeCommitText) cb;
        {
            std::lock_guard lock(callbackMutex_);
            cb = callbacks_.onImeCommitText;
        }
        if (cb && !committed.empty()) {
            cb(committed);
        }
    };
    tcbs.onCompositionState = [this, weakWin](bool composing) {
        if (auto w = weakWin.lock()) {
            w->imeComposing = composing;
        }
        decltype(DisplayCallbacks::onImeCompositionState) cb;
        {
            std::lock_guard lock(callbackMutex_);
            cb = callbacks_.onImeCompositionState;
        }
        if (cb) {
            cb(composing);
        }
    };
    win->tsfCtx = tsfMgr_.AttachWindow(hwnd, std::move(tcbs));
    if (win->tsfCtx && GetForegroundWindow() == hwnd) {
        tsfMgr_.FocusWindow(win->tsfCtx);
    }
}

void DisplayHost::ApplyImeWindowPosition(HWND hwnd, const std::shared_ptr<TaskWindow>& win) noexcept {
    if (!hwnd || !win) {
        return;
    }
    const float ax = win->imeCursorX;
    const float ay = win->imeCursorY;
    RECT rc{};
    if (!GetAndroidContentRect(hwnd, *win, rc)) {
        return;
    }
    const int cw = (std::max)(1, static_cast<int>(rc.right - rc.left));
    const int ch = (std::max)(1, static_cast<int>(rc.bottom - rc.top));
    const int32_t aL = win->androidLeft.load(std::memory_order_acquire);
    const int32_t aT = win->androidTop.load(std::memory_order_acquire);
    const int32_t aR = win->androidRight.load(std::memory_order_acquire);
    const int32_t aB = win->androidBottom.load(std::memory_order_acquire);
    const int32_t aW = (aR > aL) ? (aR - aL) : cw;
    const int32_t aH = (aB > aT) ? (aB - aT) : ch;

    int cx = 0;
    int cy = 0;
    if (ax >= 0.0f && ay >= 0.0f) {
        cx = static_cast<int>((ax - static_cast<float>(aL)) * static_cast<float>(cw) / static_cast<float>(aW));
        cy = static_cast<int>((ay - static_cast<float>(aT)) * static_cast<float>(ch) / static_cast<float>(aH));
    } else if (win->leftDownX >= 0.0f && win->leftDownY >= 0.0f && (win->leftDownX > 0.5f || win->leftDownY > 0.5f)) {
        // Fallback when an app/WebView hasn't pushed CursorAnchorInfo yet: anchor below the last clicked input box!
        cx = static_cast<int>((win->leftDownX - static_cast<float>(aL)) * static_cast<float>(cw) / static_cast<float>(aW));
        cy = static_cast<int>((win->leftDownY - static_cast<float>(aT)) * static_cast<float>(ch) / static_cast<float>(aH));
    } else {
        cx = cw / 3;
        cy = ch / 4;
    }
    cx = rc.left + (std::clamp)(cx, 8, (std::max)(8, cw - 8));
    cy = rc.top + (std::clamp)(cy, 8, (std::max)(8, ch - 8));

    HIMC hImc = ImmGetContext(hwnd);
    if (!hImc) {
        return;
    }
    COMPOSITIONFORM cf{};
    cf.dwStyle = CFS_FORCE_POSITION;
    cf.ptCurrentPos.x = cx;
    cf.ptCurrentPos.y = cy;
    ImmSetCompositionWindow(hImc, &cf);

    CANDIDATEFORM cand{};
    cand.dwIndex = 0;
    cand.dwStyle = CFS_EXCLUDE;
    cand.ptCurrentPos.x = cx;
    cand.ptCurrentPos.y = cy + 4;
    cand.rcArea.left = cx;
    cand.rcArea.top = (std::max)(static_cast<int>(rc.top), cy - 22);
    cand.rcArea.right = cx + 2;
    cand.rcArea.bottom = cy + 4;
    ImmSetCandidateWindow(hImc, &cand);
    ImmReleaseContext(hwnd, hImc);
}

void DisplayHost::ExecuteUpdateImePos(uint64_t wsaDisplayId, float androidX, float androidY) noexcept {
    HWND targetHwnd = nullptr;
    std::shared_ptr<TaskWindow> targetWin;
    if (wsaDisplayId != 0) {
        for (const auto& kv : hwndMap_) {
            if (kv.first && kv.second && kv.second->wsaDisplayId.load(std::memory_order_acquire) == wsaDisplayId) {
                targetHwnd = kv.first;
                targetWin = kv.second;
                break;
            }
        }
    }
    if (!targetWin) {
        HWND fg = GetForegroundWindow();
        if (fg) {
            const auto it = hwndMap_.find(fg);
            if (it != hwndMap_.end() && it->second) {
                targetHwnd = fg;
                targetWin = it->second;
            }
        }
    }
    if (!targetHwnd || !targetWin) {
        return;
    }
    targetWin->imeCursorX = androidX;
    targetWin->imeCursorY = androidY;
    ApplyImeWindowPosition(targetHwnd, targetWin);
    if (targetWin->tsfCtx && targetWin->tsfCtx->store) {
        targetWin->tsfCtx->store->NotifyLayoutChange();
    }
}

void DisplayHost::ExecuteCreateOrUpdate(const UiCommand& cmd) noexcept {
    std::shared_ptr<TaskWindow> win;
    {
        std::lock_guard lock(windowsMutex_);
        const auto it = windows_.find(cmd.taskId);
        if (it != windows_.end()) {
            win = it->second;
        }
    }

    const bool isKeyguardCmd = (cmd.packageName == "com.android.systemui");
    const DWORD winStyle = isKeyguardCmd
        ? (WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX)
        : WS_OVERLAPPEDWINDOW;
    const int32_t reqW = isKeyguardCmd ? 640 : ((cmd.right > cmd.left) ? (cmd.right - cmd.left) : 1024);
    const int32_t reqH = isKeyguardCmd ? 460 : ((cmd.bottom > cmd.top) ? (cmd.bottom - cmd.top) : 640);
    int32_t clampedW = (std::max)(reqW, 240);
    int32_t clampedH = (std::max)(reqH, 180);

    // Latch primary Display 0 ID ONLY when an un-migrated Display-0 window reports it (never latch EMU_display_N!).
    if (cmd.wsaDisplayId == 4619827259835644672ULL) {
        primaryWsaDisplayId_.store(cmd.wsaDisplayId, std::memory_order_release);
    } else if (cmd.wsaDisplayId != 0 && primaryWsaDisplayId_.load(std::memory_order_acquire) == 0 &&
               (cmd.left > 0 || cmd.top > 0)) {
        uint64_t expectedPrimary = 0;
        primaryWsaDisplayId_.compare_exchange_strong(expectedPrimary, cmd.wsaDisplayId, std::memory_order_acq_rel);
    }

    if (win) {
        const uint64_t prevWsaDisp = win->wsaDisplayId.load(std::memory_order_acquire);
        const bool newlyVisible = cmd.allowShow && !win->allowShow.exchange(true, std::memory_order_acq_rel);
        if (newlyVisible && win->hwnd && !IsWindowVisible(win->hwnd)) {
            win->shown.store(false, std::memory_order_release);
            SetTimer(win->hwnd, kTimerFallbackShow, 500, nullptr);
        }
        const bool displayMigrated = (cmd.wsaDisplayId != 0 && prevWsaDisp != 0 && cmd.wsaDisplayId != prevWsaDisp);
        if (cmd.wsaDisplayId != 0) {
            win->wsaDisplayId.store(cmd.wsaDisplayId, std::memory_order_release);
        }
        const uint64_t now = GetTickCount64();
        const uint64_t lastUserResize = win->lastUserResizeTick.load(std::memory_order_acquire);
        const bool userResizeQuiet = (!win->resizing && (lastUserResize == 0 || (now - lastUserResize) > 1500));
        if (cmd.right > cmd.left && cmd.bottom > cmd.top && (userResizeQuiet || displayMigrated)) {
            win->shellLeft.store(cmd.left, std::memory_order_release);
            win->shellTop.store(cmd.top, std::memory_order_release);
            win->shellRight.store(cmd.right, std::memory_order_release);
            win->shellBottom.store(cmd.bottom, std::memory_order_release);
            win->androidLeft.store(cmd.left, std::memory_order_release);
            win->androidTop.store(cmd.top, std::memory_order_release);
            win->androidRight.store(cmd.right, std::memory_order_release);
            win->androidBottom.store(cmd.bottom, std::memory_order_release);
            win->lastSentW = clampedW;
            win->lastSentH = clampedH;
        }
        bool identityChanged = false;
        if (!cmd.title.empty() && cmd.title != win->title) {
            win->title = cmd.title;
            identityChanged = true;
            if (!win->pendingSplashMorph.load(std::memory_order_acquire)) {
                HWND h = nullptr;
                {
                    std::lock_guard scLock(win->scMutex);
                    h = win->hwnd;
                }
                if (h) {
                    SetWindowTextW(h, win->title.c_str());
                    SyncTitlebarLockButton(win, true);
                }
            }
        }
        if (!cmd.packageName.empty() && cmd.packageName != win->packageName) {
            win->packageName = cmd.packageName;
            identityChanged = true;
            std::function<bool(const std::string&)> qFn;
            {
                std::lock_guard lock(helloMutex_);
                qFn = appLockQueryFn_;
            }
            if (qFn) {
                win->bgLocked = qFn(win->packageName);
                win->lockAnimT = win->bgLocked ? 1.0f : 0.0f;
                win->lockAnimTargetT = win->lockAnimT;
                win->lockAnimActive = false;
                SyncTitlebarLockButton(win, true);
            }
        }
        if (identityChanged && !win->pendingSplashMorph.load(std::memory_order_acquire)) {
            HWND h = nullptr;
            {
                std::lock_guard scLock(win->scMutex);
                h = win->hwnd;
            }
            if (h) {
                ApplyWindowIconAndTaskbarIdentity(
                    h, win->taskId, win->packageName, win->title, win->lastDpi,
                    win->hIconSmall, win->hIconBig, &win->usesBrandIcon);
                SyncTitlebarLockButton(win, true);
            }
        }

        // Only resize the Win32 window from Android if user has never manually sized it,
        // is not actively resizing it, is not in cold-boot morph, AND the window is already
        // shown (never let a transient mid-migration 960x540 callback shrink a hidden 1280x720 window!).
        if (!win->pendingSplashMorph.load(std::memory_order_acquire) &&
            !win->revealActive.load(std::memory_order_acquire) &&
            win->shown.load(std::memory_order_acquire) &&
            !win->hasUserResized &&
            userResizeQuiet && !win->minimized &&
            cmd.right > cmd.left && cmd.bottom > cmd.top) {
            HWND h = nullptr;
            {
                std::lock_guard scLock(win->scMutex);
                h = win->hwnd;
            }
            if (h && !IsZoomed(h)) {
                RECT curClient{};
                GetAndroidContentRect(h, *win, curClient);
                const int curW = curClient.right - curClient.left;
                const int curH = curClient.bottom - curClient.top;
                if (std::abs(curW - clampedW) > 2 || std::abs(curH - clampedH) > 2) {
                    const UINT dpi = GetDpiForWindowCompat(h);
                    RECT rc{0, 0, clampedW, clampedH};
                    AdjustRectForDpiCompat(rc, WS_OVERLAPPEDWINDOW, 0, dpi);
                    SetWindowPos(
                        h, nullptr, 0, 0,
                        rc.right - rc.left, rc.bottom - rc.top,
                        SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
                }
            }
        }
        // If a crisp full-size EMU_display_N frame already landed in the SwapChain moments BEFORE
        // VirtualDisplayManager's BOUND notification arrived (common for static UIs like Settings
        // that don't repaint again once idle), reveal immediately instead of waiting for fallback timer!
        if ((displayMigrated || newlyVisible) &&
            !win->pendingSplashMorph.load(std::memory_order_acquire) &&
            win->allowShow.load(std::memory_order_acquire) &&
            !win->shown.load(std::memory_order_acquire)) {
            const uint32_t scW = win->scWidth.load(std::memory_order_acquire);
            const uint32_t scH = win->scHeight.load(std::memory_order_acquire);
            if (win->hwcDisplayId.load(std::memory_order_acquire) > 0 &&
                std::abs(static_cast<int32_t>(scW) - clampedW) <= 12 &&
                std::abs(static_cast<int32_t>(scH) - clampedH) <= 12 &&
                !win->shown.exchange(true, std::memory_order_acq_rel)) {
                ExecuteShow(win->taskId);
            }
        }
        return;
    }

    const int64_t nowCloseCheckQpc = NowQpc();
    if (auto closedIt = userClosedSuppressUntilQpc_.find(cmd.taskId); closedIt != userClosedSuppressUntilQpc_.end()) {
        if (nowCloseCheckQpc < closedIt->second) {
            LogClientMessage(
                L"DisplayHost: suppressed stale post-close resurrection for task=%d pkg='%hs'",
                cmd.taskId, cmd.packageName.c_str());
            return;
        }
        userClosedSuppressUntilQpc_.erase(closedIt);
    }

    const int64_t suppressUntil = splashCancelSuppressUntilQpc_.load(std::memory_order_acquire);
    if (suppressUntil != 0 && NowQpc() < suppressUntil && cmd.allowShow) {
        LogClientMessage(
            L"DisplayHost: suppressing in-flight task=%d '%ls' after user closed cold-boot splash",
            cmd.taskId, cmd.title.c_str());
        decltype(DisplayCallbacks::onCloseTask) closeCb;
        {
            std::lock_guard lock(callbackMutex_);
            closeCb = callbacks_.onCloseTask;
        }
        if (closeCb) {
            closeCb(cmd.taskId);
        }
        return;
    }

    win = std::make_shared<TaskWindow>();
    win->taskId = cmd.taskId;
    win->wsaDisplayId.store(cmd.wsaDisplayId, std::memory_order_release);
    win->shellLeft.store(cmd.left, std::memory_order_release);
    win->shellTop.store(cmd.top, std::memory_order_release);
    win->shellRight.store(cmd.left + clampedW, std::memory_order_release);
    win->shellBottom.store(cmd.top + clampedH, std::memory_order_release);
    win->androidLeft.store(cmd.left, std::memory_order_release);
    win->androidTop.store(cmd.top, std::memory_order_release);
    win->androidRight.store(cmd.left + clampedW, std::memory_order_release);
    win->androidBottom.store(cmd.top + clampedH, std::memory_order_release);
    win->allowShow.store(cmd.allowShow, std::memory_order_release);
    win->lastSentW = clampedW;
    win->lastSentH = clampedH;
    win->title = !cmd.title.empty() ? cmd.title : L"OpenWsa App";
    win->packageName = cmd.packageName;
    if (!win->packageName.empty()) {
        std::function<bool(const std::string&)> qFn;
        {
            std::lock_guard lock(helloMutex_);
            qFn = appLockQueryFn_;
        }
        if (qFn) {
            win->bgLocked = qFn(win->packageName);
            win->lockAnimT = win->bgLocked ? 1.0f : 0.0f;
            win->lockAnimTargetT = win->lockAnimT;
        }
    }

    const UINT sysDpi = GetDpiForWindowCompat(nullptr);
    win->lastDpi = sysDpi;

    RECT workArea{};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &workArea, 0);
    const int workW = (std::max)(static_cast<int>(workArea.right - workArea.left), 800);
    const int workH = (std::max)(static_cast<int>(workArea.bottom - workArea.top), 600);

    // Restore per-package remembered window size/position/maximized state (e.g. Chrome keeps its custom size).
    const bool isKeyguardPkgInit = (win->packageName == "com.android.systemui");
    const int32_t origCmdW = clampedW;
    const int32_t origCmdH = clampedH;
    openwsa::common::SavedAppWindowBounds savedBounds{};
    const bool hasSavedBounds = !isKeyguardPkgInit && openwsa::common::LoadAppWindowBounds(win->packageName, savedBounds);
    if (hasSavedBounds) {
        clampedW = (std::clamp)(savedBounds.clientW, 320, (std::max)(320, workW - 16));
        clampedH = (std::clamp)(savedBounds.clientH, 240, (std::max)(240, workH - 40));
        win->shellRight.store(cmd.left + clampedW, std::memory_order_release);
        win->shellBottom.store(cmd.top + clampedH, std::memory_order_release);
        win->androidRight.store(cmd.left + clampedW, std::memory_order_release);
        win->androidBottom.store(cmd.top + clampedH, std::memory_order_release);
        win->lastSentW = clampedW;
        win->lastSentH = clampedH;
        win->startMaximized = savedBounds.maximized;
        // Mark remembered bounds as user-owned so stale pre-resize standby callbacks (1280x720)
        // can NEVER bounce the reopened window back to default size!
        win->hasUserResized = true;
        win->lastUserResizeTick.store(GetTickCount64(), std::memory_order_release);
    }

    auto clampPosToNearestMonitor = [&](int reqX, int reqY, int oW, int oH, int& outX, int& outY) {
        RECT probe{reqX, reqY, reqX + oW, reqY + oH};
        RECT monWork = workArea;
        HMONITOR hMon = MonitorFromRect(&probe, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (hMon && GetMonitorInfoW(hMon, &mi)) {
            monWork = mi.rcWork;
        }
        const int minX = static_cast<int>(monWork.left) - oW + 120;
        const int maxX = static_cast<int>(monWork.right) - 120;
        const int minY = static_cast<int>(monWork.top);
        const int maxY = static_cast<int>(monWork.bottom) - 64;
        outX = (std::clamp)(reqX, (std::min)(minX, maxX), (std::max)(minX, maxX));
        outY = (std::clamp)(reqY, (std::min)(minY, maxY), (std::max)(minY, maxY));
    };

    RECT outer{0, 0, clampedW, clampedH};
    AdjustRectForDpiCompat(outer, winStyle, 0, sysDpi);
    const int outerW = outer.right - outer.left;
    const int outerH = outer.bottom - outer.top;

    // Place window nicely inside work area (prefer saved per-app position; otherwise center + cascade).
    const int cascadeOffset = static_cast<int>(hwndMap_.size() % 6) * 32;
    int posX = workArea.left + (std::max)(0, (workW - outerW) / 2) + cascadeOffset;
    int posY = workArea.top + (std::max)(0, (workH - outerH) / 2) + cascadeOffset;
    if (posX + outerW > workArea.right) posX = (std::max)(static_cast<int>(workArea.left), static_cast<int>(workArea.right) - outerW);
    if (posY + outerH > workArea.bottom) posY = (std::max)(static_cast<int>(workArea.top), static_cast<int>(workArea.bottom) - outerH);
    if (hasSavedBounds && savedBounds.hasPos) {
        clampPosToNearestMonitor(savedBounds.x, savedBounds.y, outerW, outerH, posX, posY);
    }

    // SINGLE-HWND IN-PLACE ADOPTION:
    // If our cold-boot splash HWND is active and unclaimed, ADOPT IT IN-PLACE instead of creating a second window!
    if (splashHwnd_ && IsWindow(splashHwnd_) && splashSession_ &&
        splashAdoptedTaskId_.load(std::memory_order_acquire) == 0 && cmd.allowShow) {
        const UINT adoptDpi = GetDpiForWindowCompat(splashHwnd_);
        win->lastDpi = adoptDpi;

        RECT adj{0, 0, clampedW, clampedH};
        AdjustRectForDpiCompat(adj, winStyle, 0, adoptDpi);
        const int aOuterW = adj.right - adj.left;
        const int aOuterH = adj.bottom - adj.top;
        int aPosX = workArea.left + (std::max)(0, (workW - aOuterW) / 2);
        int aPosY = workArea.top + (std::max)(0, (workH - aOuterH) / 2);
        if (aPosX + aOuterW > workArea.right) aPosX = (std::max)(static_cast<int>(workArea.left), static_cast<int>(workArea.right) - aOuterW);
        if (aPosY + aOuterH > workArea.bottom) aPosY = (std::max)(static_cast<int>(workArea.top), static_cast<int>(workArea.bottom) - aOuterH);
        if (hasSavedBounds && savedBounds.hasPos) {
            clampPosToNearestMonitor(savedBounds.x, savedBounds.y, aOuterW, aOuterH, aPosX, aPosY);
        }

        adoptedOuterRect_ = RECT{aPosX, aPosY, aPosX + aOuterW, aPosY + aOuterH};
        const LONG cLeft = aPosX - adj.left;
        const LONG cTop = aPosY - adj.top;
        adoptedClientRect_ = RECT{cLeft, cTop, cLeft + clampedW, cTop + clampedH};
        // Exact visible Win11 frame: matches native titlebar top and client L/R/B (excluding invisible 7px shadow border).
        adoptedVisualRect_ = RECT{cLeft, aPosY, cLeft + clampedW, cTop + clampedH};

        win->pendingSplashMorph.store(true, std::memory_order_release);
        // Preload app HICONs from disk right now (seconds before morph!) so transition has ZERO disk I/O!
        {
            const std::wstring pkgW = Utf8ToWideSimple(win->packageName);
            const std::wstring icoPath = ResolveAppIconPath(pkgW);
            const int smSize = GetSystemMetricsForDpi(SM_CXSMICON, adoptDpi);
            const int bgSize = GetSystemMetricsForDpi(SM_CXICON, adoptDpi);
            if (!icoPath.empty()) {
                win->usesBrandIcon = false;
                win->hIconSmall = static_cast<HICON>(LoadImageW(nullptr, icoPath.c_str(), IMAGE_ICON, smSize, smSize, LR_LOADFROMFILE));
                win->hIconBig = static_cast<HICON>(LoadImageW(nullptr, icoPath.c_str(), IMAGE_ICON, bgSize, bgSize, LR_LOADFROMFILE));
            } else {
                win->usesBrandIcon = true;
                const COLORREF acc = openwsa::brand::QueryWindowsAccentColor();
                win->hIconSmall = openwsa::brand::CreateBrandHIcon(smSize, acc);
                win->hIconBig = openwsa::brand::CreateBrandHIcon(bgSize, acc);
            }
        }
        {
            std::lock_guard scLock(win->scMutex);
            win->hwnd = splashHwnd_;
        }
        hwndMap_[splashHwnd_] = win;
        AttachTsfToWindow(splashHwnd_, win);
        {
            std::lock_guard lock(windowsMutex_);
            windows_[cmd.taskId] = win;
        }
        splashAdoptedTaskId_.store(cmd.taskId, std::memory_order_release);
        LogClientMessage(
            L"DisplayHost: ADOPTED single splash HWND=0x%p for task=%d '%ls' (target client=%dx%d outer=%ld,%ld-%ld,%ld saved=%d)",
            static_cast<void*>(splashHwnd_), cmd.taskId, win->title.c_str(), clampedW, clampedH,
            adoptedOuterRect_.left, adoptedOuterRect_.top, adoptedOuterRect_.right, adoptedOuterRect_.bottom,
            hasSavedBounds ? 1 : 0);
        if (hasSavedBounds && !savedBounds.maximized && (clampedW != origCmdW || clampedH != origCmdH)) {
            win->lastSentW = 0;
            win->lastSentH = 0;
            SendResizeForWindow(win, clampedW, clampedH, true);
        }
        return;
    }

    // SINGLE-HWND KEYGUARD -> APP IN-PLACE REPLACEMENT + RAINBOW WAVE REVEAL:
    // Reuse the just-unlocked Keyguard HWND (which ALREADY started expanding smoothly at t=0!) AND its
    // live SwapChain/DComp visual directly for the launched target App. Zero SetRoot(nullptr) flash,
    // zero synchronous COM AUMID stall (deferred until reveal completes), zero titlebar child-HWND thrash!
    if (kgHandoffHwnd_ && IsWindow(kgHandoffHwnd_) && !kgHandoffAppAdopted_ &&
        cmd.allowShow && cmd.packageName != "com.android.systemui") {
        HWND h = kgHandoffHwnd_;
        if (kgHandoffWin_) {
            // Ensure zero orphaned titlebar/back/lock overlay popups from the retiring Keyguard handoff window!
            DestroyTitlebarLockButton(*kgHandoffWin_);
        }
        {
            std::lock_guard dstLock(win->scMutex);
            win->hwnd = h;
            if (kgHandoffWin_) {
                std::lock_guard srcLock(kgHandoffWin_->scMutex);
                win->swapChain = kgHandoffWin_->swapChain; kgHandoffWin_->swapChain = nullptr;
                win->dcompTarget = kgHandoffWin_->dcompTarget; kgHandoffWin_->dcompTarget = nullptr;
                win->dcompVisual = kgHandoffWin_->dcompVisual; kgHandoffWin_->dcompVisual = nullptr;
                win->dcompScale = kgHandoffWin_->dcompScale; kgHandoffWin_->dcompScale = nullptr;
                win->dcompEffect = kgHandoffWin_->dcompEffect; kgHandoffWin_->dcompEffect = nullptr;
                win->frameLatencyWaitable = kgHandoffWin_->frameLatencyWaitable; kgHandoffWin_->frameLatencyWaitable = nullptr;
                win->scFlags = kgHandoffWin_->scFlags; kgHandoffWin_->scFlags = 0;
                win->allowTearing = kgHandoffWin_->allowTearing; kgHandoffWin_->allowTearing = false;
                win->scFormat = kgHandoffWin_->scFormat; kgHandoffWin_->scFormat = DXGI_FORMAT_UNKNOWN;
                win->allocatedScW = kgHandoffWin_->allocatedScW; kgHandoffWin_->allocatedScW = 0;
                win->allocatedScH = kgHandoffWin_->allocatedScH; kgHandoffWin_->allocatedScH = 0;
                win->scWidth.store(kgHandoffWin_->scWidth.exchange(0, std::memory_order_acq_rel), std::memory_order_release);
                win->scHeight.store(kgHandoffWin_->scHeight.exchange(0, std::memory_order_acq_rel), std::memory_order_release);
                ReleaseCanvasLocked(*kgHandoffWin_);
                kgHandoffWin_->hwnd = nullptr;
                if (kgHandoffWin_->hIconSmall) { DestroyIcon(kgHandoffWin_->hIconSmall); kgHandoffWin_->hIconSmall = nullptr; }
                if (kgHandoffWin_->hIconBig) { DestroyIcon(kgHandoffWin_->hIconBig); kgHandoffWin_->hIconBig = nullptr; }
            }
            win->revealDarkTheme = lastThemeDark_;
            win->revealActive.store(true, std::memory_order_release);
            if (!win->swapChain) {
                PresentRevealFrameLocked(*win, 0.0f);
            }
        }

        const UINT adoptDpi = GetDpiForWindowCompat(h);
        win->lastDpi = adoptDpi;
        RECT appRect{};
        if (hasSavedBounds && savedBounds.maximized) {
            appRect = RECT{workArea.left, workArea.top, workArea.left + workW, workArea.top + workH};
        } else {
            RECT adj{0, 0, clampedW, clampedH};
            AdjustRectForDpiCompat(adj, WS_OVERLAPPEDWINDOW, 0, adoptDpi);
            const int aOuterW = adj.right - adj.left;
            const int aOuterH = adj.bottom - adj.top;
            int aPosX = workArea.left + (std::max)(0, (workW - aOuterW) / 2);
            int aPosY = workArea.top + (std::max)(0, (workH - aOuterH) / 2);
            if (aPosX + aOuterW > workArea.right) aPosX = (std::max)(static_cast<int>(workArea.left), static_cast<int>(workArea.right) - aOuterW);
            if (aPosY + aOuterH > workArea.bottom) aPosY = (std::max)(static_cast<int>(workArea.top), static_cast<int>(workArea.bottom) - aOuterH);
            if (hasSavedBounds && savedBounds.hasPos) {
                clampPosToNearestMonitor(savedBounds.x, savedBounds.y, aOuterW, aOuterH, aPosX, aPosY);
            }
            appRect = RECT{aPosX, aPosY, aPosX + aOuterW, aPosY + aOuterH};
        }
        const int finalTargetW = static_cast<int>(appRect.right - appRect.left);
        const int finalTargetH = static_cast<int>(appRect.bottom - appRect.top);
        const bool retargeted =
            (appRect.left != kgHandoffTargetRect_.left || appRect.top != kgHandoffTargetRect_.top ||
             appRect.right != kgHandoffTargetRect_.right || appRect.bottom != kgHandoffTargetRect_.bottom);
        if (retargeted) {
            GetWindowRect(h, &kgHandoffStartRect_);
            kgHandoffTargetRect_ = appRect;
            kgHandoffMorphStartQpc_ = NowQpc();
            kgHandoffFrameSnapped_ = false;
        }

        win->shown.store(true, std::memory_order_release);
        win->windowActive = true;
        win->cachedDpi.store(adoptDpi, std::memory_order_release);
        win->customTitlebar.store(true, std::memory_order_release);
        hwndMap_[h] = win;
        AttachTsfToWindow(h, win);
        {
            std::lock_guard lock(windowsMutex_);
            windows_[cmd.taskId] = win;
        }
        kgHandoffWin_ = win;
        kgHandoffAppAdopted_ = true;

        SetWindowPos(
            h, nullptr, 0, 0, 0, 0,
            SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
        UpdateVisualScaleLocked(*win);
        // Zero-stall title update; COM AUMID + icon apply cleanly right when reveal lands!
        SetWindowTextW(h, win->title.c_str());
        InvalidateTitlebar(h, *win);
        LogClientMessage(
            L"DisplayHost: ADOPTED expanding Keyguard HWND=0x%p IN-PLACE (zero-stall DComp transfer) for task=%d '%ls' (target=%dx%d retarget=%d)",
            static_cast<void*>(h), cmd.taskId, win->title.c_str(), finalTargetW, finalTargetH, retargeted ? 1 : 0);
        return;
    }

    const HINSTANCE hInst = GetModuleHandleW(nullptr);
    // Keep window initially hidden; it will be shown on the very first presented GSK frame
    // (or after kTimerFallbackShow) so the user NEVER sees a blank black window.
    HWND hwnd = CreateWindowExW(
        0,
        kTaskWindowClassName,
        win->title.c_str(),
        winStyle,
        posX,
        posY,
        outerW,
        outerH,
        nullptr,
        nullptr,
        hInst,
        this);

    if (!hwnd) {
        LogClientMessage(L"DisplayHost: CreateWindowExW failed for task=%d err=%lu", cmd.taskId, GetLastError());
        return;
    }

    const bool isKeyguardCreate = (win->packageName == "com.android.systemui");
    {
        const DWM_WINDOW_CORNER_PREFERENCE roundPref = DWMWCP_ROUND;
        DwmSetWindowAttribute(hwnd, DWMWA_WINDOW_CORNER_PREFERENCE, &roundPref, sizeof(roundPref));
        const BOOL useDark = lastThemeDark_ ? TRUE : FALSE;
        DwmSetWindowAttribute(hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &useDark, sizeof(useDark));
        if (isKeyguardCreate) {
            ApplyHideNativeCaptionAndIcon(hwnd);
        }
    }
    // Disable Windows touch press-and-hold delay, visual feedback rings, and flick gestures
    // so native WM_POINTER multi-touch & stylus deliver instant raw contacts to Android.
    SetPropW(hwnd, L"MicrosoftTabletPenServiceProperty", reinterpret_cast<HANDLE>(static_cast<ULONG_PTR>(0x01098019u)));

    win->lastDpi = GetDpiForWindowCompat(hwnd);
    win->cachedDpi.store(win->lastDpi, std::memory_order_release);
    win->customTitlebar.store(!isKeyguardCreate, std::memory_order_release);
    {
        std::lock_guard scLock(win->scMutex);
        win->hwnd = hwnd;
    }
    hwndMap_[hwnd] = win;
    if (!isKeyguardCreate) {
        AttachTsfToWindow(hwnd, win);
    }
    {
        std::lock_guard lock(windowsMutex_);
        windows_[cmd.taskId] = win;
    }

    if (!isKeyguardCreate) {
        // Apply per-app titlebar icon (WM_SETICON) and per-app Windows 11 taskbar identity (AppUserModelID)
        // BEFORE the window is ever shown so taskbar ungroups each Android app cleanly with zero flicker.
        ApplyWindowIconAndTaskbarIdentity(
            hwnd, win->taskId, win->packageName, win->title, win->lastDpi,
            win->hIconSmall, win->hIconBig, &win->usesBrandIcon);
    } else {
        // Keyguard warm-lock open: defer COM SHGetPropertyStoreForWindow + disk ICO load off the hot open frame
        // so the PIN/Pattern screen opens with 0ms UI-thread COM stall!
        const int32_t kgTid = win->taskId;
        PostUiCallback([this, kgTid]() {
            std::shared_ptr<TaskWindow> kw;
            {
                std::lock_guard lock(windowsMutex_);
                const auto it = windows_.find(kgTid);
                if (it != windows_.end()) kw = it->second;
            }
            if (kw) {
                HWND kh = nullptr;
                {
                    std::lock_guard scLock(kw->scMutex);
                    kh = kw->hwnd;
                }
                if (kh && IsWindow(kh)) {
                    ApplyWindowIconAndTaskbarIdentity(
                        kh, kw->taskId, kw->packageName, kw->title, kw->lastDpi,
                        kw->hIconSmall, kw->hIconBig, &kw->usesBrandIcon);
                }
            }
        });
    }

    // Trigger WM_NCCALCSIZE now that hwndMap_ & customTitlebar are registered so Frame 0 uses our
    // integrated Single-HWND custom titlebar (or hidden native caption for Keyguard)!
    if (isKeyguardCreate) {
        ApplyHideNativeCaptionAndIcon(hwnd);
    }
    SetWindowPos(
        hwnd, nullptr, 0, 0, 0, 0,
        SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);

    // Re-adjust exact client area if monitor DPI differed from system DPI.
    if (win->lastDpi != sysDpi) {
        RECT dpiRect{0, 0, clampedW, clampedH};
        AdjustRectForDpiCompat(dpiRect, winStyle, 0, win->lastDpi);
        SetWindowPos(
            hwnd, nullptr, posX, posY,
            dpiRect.right - dpiRect.left, dpiRect.bottom - dpiRect.top,
            SWP_NOZORDER | SWP_NOACTIVATE);
    }

    if (hasSavedBounds && !savedBounds.maximized && (clampedW != origCmdW || clampedH != origCmdH)) {
        win->lastSentW = 0;
        win->lastSentH = 0;
        SendResizeForWindow(win, clampedW, clampedH, true);
    }

    if (cmd.allowShow) {
        // Safety fallback show timer (500ms): normal windows reveal in ~50-120ms right upon
        // BOUND + exact-size EMU_display_N frame; 500ms safety net guarantees zero stalls.
        SetTimer(hwnd, kTimerFallbackShow, 500, nullptr);
    }

    LogClientMessage(
        L"DisplayHost: created task window task=%d displayId=%llu client=%dx%d title='%ls' savedBounds=%d max=%d",
        cmd.taskId,
        static_cast<unsigned long long>(cmd.wsaDisplayId),
        clampedW, clampedH,
        win->title.c_str(),
        hasSavedBounds ? 1 : 0,
        win->startMaximized ? 1 : 0);
}

void DisplayHost::ExecuteShow(int32_t taskId) noexcept {
    std::shared_ptr<TaskWindow> win;
    {
        std::lock_guard lock(windowsMutex_);
        const auto it = windows_.find(taskId);
        if (it != windows_.end()) {
            win = it->second;
        }
    }
    if (!win || !win->allowShow.load(std::memory_order_acquire)) {
        return;
    }
    HWND h = nullptr;
    {
        std::lock_guard scLock(win->scMutex);
        h = win->hwnd;
    }
    if (!h) {
        return;
    }
    KillTimer(h, kTimerFallbackShow);
    if (win->pendingSplashMorph.load(std::memory_order_acquire)) {
        return; // Single HWND is already visible playing cold-boot splash; will morph in-place!
    }
    if (startupHelloRequired_.load(std::memory_order_acquire) &&
        !startupHelloUnlocked_.load(std::memory_order_acquire)) {
        TriggerStartupHelloPromptIfNeeded(splashHwnd_ ? splashHwnd_ : msgHwnd_);
        return; // Never reveal any Android window before Windows Hello unlocks!
    }
    if (!IsWindowVisible(h)) {
        win->windowActive = true;
        const bool showMax = win->startMaximized;
        win->startMaximized = false;
        ShowWindow(h, showMax ? SW_SHOWMAXIMIZED : SW_SHOW);
        BringWindowToTop(h);
        SetForegroundWindow(h);
        UpdateWindow(h);
        shownWindowCount_.fetch_add(1, std::memory_order_acq_rel);
        SyncTitlebarLockButton(win, true);
        LogClientMessage(L"DisplayHost: showed task window task=%d hwnd=0x%p max=%d",
            taskId, static_cast<void*>(h), showMax ? 1 : 0);
    }
}

void DisplayHost::ExecuteFocus(int32_t taskId) noexcept {
    std::shared_ptr<TaskWindow> win;
    {
        std::lock_guard lock(windowsMutex_);
        const auto it = windows_.find(taskId);
        if (it != windows_.end()) {
            win = it->second;
        }
    }
    if (!win) {
        return;
    }
    HWND h = nullptr;
    {
        std::lock_guard scLock(win->scMutex);
        h = win->hwnd;
    }
    if (h && IsWindowVisible(h)) {
        // Never allow Android's Shell::SetFocusedWindow bounce (especially on single-task
        // VirtualDisplays where no PlaceholderActivity exists) to pop a minimized window back up!
        if (win->minimized || IsIconic(h)) {
            return;
        }
        SetForegroundWindow(h);
    }
}

bool DisplayHost::RestoreAndFocusPackage(const std::string& packageName) noexcept {
    if (packageName.empty()) {
        return false;
    }
    int32_t matchedTaskId = 0;
    {
        std::lock_guard lock(windowsMutex_);
        for (const auto& kv : windows_) {
            const auto& win = kv.second;
            if (!win || win->packageName != packageName) {
                continue;
            }
            if (win->pendingSplashMorph.load(std::memory_order_acquire)) {
                matchedTaskId = kv.first;
                break;
            }
            HWND h = nullptr;
            {
                std::lock_guard scLock(win->scMutex);
                h = win->hwnd;
            }
            if (h && IsWindow(h)) {
                matchedTaskId = kv.first;
                break;
            }
        }
    }
    if (matchedTaskId <= 0) {
        return false;
    }
    UiCommand cmd{};
    cmd.type = UiCmdType::RestoreAndFocus;
    cmd.taskId = matchedTaskId;
    PostUiCommand(std::move(cmd));
    return true;
}

void DisplayHost::ExecuteRestoreAndFocus(int32_t taskId) noexcept {
    std::shared_ptr<TaskWindow> win;
    {
        std::lock_guard lock(windowsMutex_);
        const auto it = windows_.find(taskId);
        if (it != windows_.end()) {
            win = it->second;
        }
    }
    if (!win) {
        return;
    }
    HWND h = nullptr;
    {
        std::lock_guard scLock(win->scMutex);
        h = win->hwnd;
    }
    if (!h || !IsWindow(h)) {
        return;
    }
    if (win->pendingSplashMorph.load(std::memory_order_acquire)) {
        SetForegroundWindow(h);
        return;
    }
    KillTimer(h, kTimerFallbackShow);
    const bool wasMinimized = win->minimized || (IsIconic(h) != FALSE);
    if (wasMinimized) {
        win->minimized = false;
        ShowWindow(h, SW_RESTORE);
    } else if (!IsWindowVisible(h)) {
        ShowWindow(h, SW_SHOW);
        shownWindowCount_.fetch_add(1, std::memory_order_acq_rel);
    }
    BringWindowToTop(h);
    SetForegroundWindow(h);
    UpdateWindow(h);
    win->windowActive = true;
    SyncTitlebarLockButton(win, true);
    if (wasMinimized) {
        if (win->androidMinimized) {
            win->androidMinimized = false;
            decltype(DisplayCallbacks::onMinimizeTask) minCb;
            {
                std::lock_guard lock(callbackMutex_);
                minCb = callbacks_.onMinimizeTask;
            }
            if (minCb) {
                minCb(win->taskId, false);
            }
        }
    }
    LogClientMessage(
        L"DisplayHost: restored & focused existing task=%d pkg='%hs' wasMin=%d hwnd=0x%p",
        taskId, win->packageName.c_str(), wasMinimized ? 1 : 0, static_cast<void*>(h));
}

void DisplayHost::ExecuteDestroy(int32_t taskId) noexcept {
    std::shared_ptr<TaskWindow> win;
    size_t remainingAppWindows = 0;
    bool wasKeyguard = false;
    {
        std::lock_guard lock(windowsMutex_);
        const auto it = windows_.find(taskId);
        if (it != windows_.end()) {
            win = it->second;
            wasKeyguard = (win && win->packageName == "com.android.systemui");
            windows_.erase(it);
        }
        for (const auto& kv : windows_) {
            if (kv.second && kv.second->packageName != "com.android.systemui") {
                ++remainingAppWindows;
            }
        }
    }
    if (!win) {
        return;
    }
    if (revealWin_ && revealWin_->taskId == taskId) {
        revealWin_.reset();
    }
    if (kgHandoffWin_ && kgHandoffWin_->taskId == taskId) {
        kgHandoffWin_.reset();
        kgHandoffHwnd_ = nullptr;
        kgHandoffMorphActive_ = false;
        kgHandoffAppAdopted_ = false;
        kgHandoffFrameSnapped_ = false;
    }
    // Release FPS raw mouse capture and any held keyboard keys BEFORE destroying the HWND
    // so ClipCursor / ShowCursor(FALSE) and modifier keys never leak if an app exits itself!
    if (win->rawCaptureActive) {
        SetRawMouseCapture(win->hwnd, win, false);
    }
    if (!win->pressedKeys.empty()) {
        decltype(DisplayCallbacks::onKey) keyCb;
        {
            std::lock_guard lock(callbackMutex_);
            keyCb = callbacks_.onKey;
        }
        if (keyCb) {
            for (const auto& kv : win->pressedKeys) {
                keyCb(win->taskId, kv.first, false, kv.second);
            }
        }
        win->pressedKeys.clear();
    }
    // Freeze new SwapChain presents FIRST, then destroy the Win32 HWND WHILE DirectComposition
    // still holds the crisp last frame — this gives Windows 11 DWM a real frame for its native
    // smooth close fade-out animation and completely eliminates the 1-frame white flash on close!
    win->minimized.store(true, std::memory_order_release);
    DestroyTitlebarLockButton(*win);
    HWND h = nullptr;
    {
        std::lock_guard scLock(win->scMutex);
        h = win->hwnd;
        win->hwnd = nullptr;
    }
    if (h) {
        if (win->tsfCtx) {
            tsfMgr_.DetachWindow(h, win->tsfCtx);
            win->tsfCtx.reset();
        }
        hwndMap_.erase(h);
        if (IsWindow(h)) {
            DestroyWindow(h);
        }
    }
    {
        std::lock_guard scLock(win->scMutex);
        ReleaseSwapChainLocked(*win);
        ReleaseCanvasLocked(*win);
    }
    if (win->hIconSmall) {
        DestroyIcon(win->hIconSmall);
        win->hIconSmall = nullptr;
    }
    if (win->hIconBig) {
        DestroyIcon(win->hIconBig);
        win->hIconBig = nullptr;
    }
    LogClientMessage(L"DisplayHost: destroyed task window task=%d (keyguard=%d remainingApps=%zu)",
        taskId, wasKeyguard ? 1 : 0, remainingAppWindows);
    if (wasKeyguard) {
        std::function<void()> kgCb;
        {
            std::lock_guard lock(helloMutex_);
            kgCb = onKeyguardClosedFn_;
        }
        if (kgCb) {
            kgCb();
        }
    } else if (remainingAppWindows == 0) {
        std::function<void()> emptyCb;
        {
            std::lock_guard lock(helloMutex_);
            emptyCb = onAllAppWindowsClosedFn_;
        }
        if (emptyCb) {
            emptyCb();
        }
    }
}

void DisplayHost::DestroyAllWindowsOnUiThread() noexcept {
    revealWin_.reset();
    if (kgHandoffWin_) {
        DestroyTitlebarLockButton(*kgHandoffWin_);
        std::lock_guard scLock(kgHandoffWin_->scMutex);
        ReleaseSwapChainLocked(*kgHandoffWin_);
        ReleaseCanvasLocked(*kgHandoffWin_);
        kgHandoffWin_->hwnd = nullptr;
        kgHandoffWin_.reset();
    }
    if (kgHandoffHwnd_ && IsWindow(kgHandoffHwnd_)) {
        DestroyWindow(kgHandoffHwnd_);
    }
    kgHandoffHwnd_ = nullptr;
    kgHandoffMorphActive_ = false;
    kgHandoffAppAdopted_ = false;
    kgHandoffFrameSnapped_ = false;
    userClosedSuppressUntilQpc_.clear();
    if (splashSession_) {
        splashSession_->Detach();
        splashSession_.reset();
    }
    splashActive_.store(false, std::memory_order_release);
    splashAdoptedTaskId_.store(0, std::memory_order_release);
    splashAdoptedNotified_ = false;
    splashAppReadyDueQpc_ = 0;
    splashAppReadyTaskId_ = 0;
    HWND unownedSplash = splashHwnd_;
    splashHwnd_ = nullptr;
    if (splashIconSmall_) { DestroyIcon(splashIconSmall_); splashIconSmall_ = nullptr; }
    if (splashIconBig_) { DestroyIcon(splashIconBig_); splashIconBig_ = nullptr; }

    std::vector<std::shared_ptr<TaskWindow>> all;
    {
        std::lock_guard lock(windowsMutex_);
        for (auto& kv : windows_) {
            all.push_back(kv.second);
        }
        windows_.clear();
    }
    for (auto& win : all) {
        DestroyTitlebarLockButton(*win);
        HWND h = nullptr;
        {
            std::lock_guard scLock(win->scMutex);
            h = win->hwnd;
            win->hwnd = nullptr;
            ReleaseSwapChainLocked(*win);
            ReleaseCanvasLocked(*win);
        }
        if (h) {
            if (h == unownedSplash) {
                unownedSplash = nullptr;
            }
            hwndMap_.erase(h);
            DestroyWindow(h);
        }
        if (win->hIconSmall) {
            DestroyIcon(win->hIconSmall);
            win->hIconSmall = nullptr;
        }
        if (win->hIconBig) {
            DestroyIcon(win->hIconBig);
            win->hIconBig = nullptr;
        }
    }
    if (unownedSplash && IsWindow(unownedSplash)) {
        DestroyWindow(unownedSplash);
    }
    hwndMap_.clear();
}

void DisplayHost::SendResizeForWindow(const std::shared_ptr<TaskWindow>& win, int32_t clientW, int32_t clientH, bool force) noexcept {
    if (!win || clientW < 160 || clientH < 120) {
        return;
    }
    const int32_t dispW = static_cast<int32_t>(displayWidth_.load(std::memory_order_acquire));
    const int32_t dispH = static_cast<int32_t>(displayHeight_.load(std::memory_order_acquire));

    const int32_t clampedW = (dispW > 0) ? (std::min)(clientW, dispW) : clientW;
    const int32_t clampedH = (dispH > 0) ? (std::min)(clientH, dispH) : clientH;
    const int32_t prevSentW = win->lastSentW;
    const int32_t prevSentH = win->lastSentH;
    if (!force && clampedW == prevSentW && clampedH == prevSentH) {
        return;
    }
    win->hasUserResized = true;

    const uint64_t winWsaDisp = win->wsaDisplayId.load(std::memory_order_acquire);
    const uint64_t priWsaDisp = primaryWsaDisplayId_.load(std::memory_order_acquire);
    const bool isVirtualDisplay =
        (win->hwcDisplayId.load(std::memory_order_acquire) > 0) ||
        (winWsaDisp != 0 && priWsaDisp != 0 && winWsaDisp != priWsaDisp);

    int32_t left = isVirtualDisplay ? 0 : win->androidLeft.load(std::memory_order_acquire);
    int32_t top = isVirtualDisplay ? 0 : win->androidTop.load(std::memory_order_acquire);
    if (left < 0) left = 0;
    if (top < 0) top = 0;
    if (!isVirtualDisplay) {
        if (dispW > 0 && left + clampedW > dispW) {
            left = (std::max)(0, dispW - clampedW);
        }
        if (dispH > 0 && top + clampedH > dispH) {
            top = (std::max)(0, dispH - clampedH);
        }
    }
    const int32_t right = left + clampedW;
    const int32_t bottom = top + clampedH;

    win->shellLeft.store(left, std::memory_order_release);
    win->shellTop.store(top, std::memory_order_release);
    win->shellRight.store(right, std::memory_order_release);
    win->shellBottom.store(bottom, std::memory_order_release);
    win->androidLeft.store(left, std::memory_order_release);
    win->androidTop.store(top, std::memory_order_release);
    win->androidRight.store(right, std::memory_order_release);
    win->androidBottom.store(bottom, std::memory_order_release);
    win->lastSentW = clampedW;
    win->lastSentH = clampedH;
    win->lastUserResizeTick.store(GetTickCount64(), std::memory_order_release);

    HWND taskHwnd = nullptr;
    {
        std::lock_guard scLock(win->scMutex);
        taskHwnd = win->hwnd;
    }
    if (taskHwnd) {
        KillTimer(taskHwnd, kTimerHeightResizeSettle);
    }
    win->pendingHeightSettle = false;

    // Evict stale pre-resize layer snapshots immediately so a pre-resize 1160x732 Activity snapshot
    // can NEVER be resurrected on top of a new maximized 1920x1049 transition/client_target frame!
    if (prevSentW > 0 && prevSentH > 0 &&
        (std::abs(clampedW - prevSentW) > 8 || std::abs(clampedH - prevSentH) > 8)) {
        std::lock_guard cacheLock(layerCacheMutex_);
        win->retainedTaskLayers.clear();
    }

    // On primary Display 0 fallback only, nudge width by 1px on height changes to wake Chrome relayout.
    // On per-window VirtualDisplays, the display hotplug itself triggers a clean full relayout in one shot!
    const bool needsLayoutSettle =
        (!isVirtualDisplay && prevSentH > 0 && clampedH != prevSentH && clampedW > 162 && taskHwnd != nullptr);
    const int32_t sendRight = needsLayoutSettle ? (right - 1) : right;
    if (needsLayoutSettle) {
        win->pendingHeightSettle = true;
        win->settleLeft = left;
        win->settleTop = top;
        win->settleRight = right;
        win->settleBottom = bottom;
        SetTimer(taskHwnd, kTimerHeightResizeSettle, 100, nullptr);
    }

    std::function<void(int32_t, uint64_t, int32_t, int32_t, int32_t, int32_t)> cb;
    {
        std::lock_guard lock(callbackMutex_);
        cb = callbacks_.onResizeTask;
    }
    if (cb) {
        cb(win->taskId, win->wsaDisplayId.load(std::memory_order_acquire), left, top, sendRight, bottom);
    }
}

LRESULT CALLBACK DisplayHost::TaskWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        auto* self = static_cast<DisplayHost*>(cs ? cs->lpCreateParams : nullptr);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
    auto* self = reinterpret_cast<DisplayHost*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (self) {
        return self->HandleTaskMessage(hwnd, msg, wParam, lParam);
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void DisplayHost::SetRawMouseCapture(HWND hwnd, const std::shared_ptr<TaskWindow>& win, bool enable) noexcept {
    if (!hwnd || !win) return;
    if (win->rawCaptureActive == enable) return;
    win->rawCaptureActive = enable;
    if (enable) {
        RECT rc{};
        GetAndroidContentRect(hwnd, *win, rc);
        POINT tl{rc.left, rc.top};
        POINT br{rc.right, rc.bottom};
        ClientToScreen(hwnd, &tl);
        ClientToScreen(hwnd, &br);
        RECT clipRc{tl.x, tl.y, br.x, br.y};
        ClipCursor(&clipRc);
        ShowCursor(FALSE);
        const int32_t aL = win->androidLeft.load(std::memory_order_acquire);
        const int32_t aT = win->androidTop.load(std::memory_order_acquire);
        const int32_t aR = win->androidRight.load(std::memory_order_acquire);
        const int32_t aB = win->androidBottom.load(std::memory_order_acquire);
        win->rawVirtX = static_cast<float>(aL + (aR - aL) / 2);
        win->rawVirtY = static_cast<float>(aT + (aB - aT) / 2);
        LogClientMessage(L"DisplayHost: Raw FPS Mouse Capture ENABLED for task=%d (Ctrl+Alt+M or Esc to release)", win->taskId);
    } else {
        ClipCursor(nullptr);
        ShowCursor(TRUE);
        LogClientMessage(L"DisplayHost: Raw FPS Mouse Capture RELEASED for task=%d", win->taskId);
    }
}

void DisplayHost::HandleRawInput(HWND hwnd, const std::shared_ptr<TaskWindow>& win, HRAWINPUT hRawInput) noexcept {
    if (!hwnd || !win || !hRawInput) return;

    alignas(8) uint8_t stackBuf[128]{};
    UINT size = sizeof(stackBuf);
    if (GetRawInputData(hRawInput, RID_INPUT, stackBuf, &size, sizeof(RAWINPUTHEADER)) == static_cast<UINT>(-1)) {
        return;
    }
    const auto* raw = reinterpret_cast<const RAWINPUT*>(stackBuf);
    if (raw->header.dwType != RIM_TYPEMOUSE) {
        return;
    }

    const RAWMOUSE& rm = raw->data.mouse;
    const int64_t nowQpc = NowQpc();

    auto dispatchMouse = [this, &win](uint32_t action, float x, float y, uint32_t btn, float vScroll, float hScroll) {
        decltype(DisplayCallbacks::onMouse) cb;
        {
            std::lock_guard lock(callbackMutex_);
            cb = callbacks_.onMouse;
        }
        if (cb) {
            cb(win->taskId, win->wsaDisplayId.load(std::memory_order_acquire),
               action, x, y, btn, win->buttonsMask, vScroll, hScroll);
        }
    };

    // 1. Hardware side buttons (Mouse4 = Back, Mouse5 = Forward) during FPS Capture Mode ONLY!
    // In normal windowed mode, WM_XBUTTONDOWN/UP handle Mouse4/Mouse5 strictly once (fixes double-Back bug).
    if (win->rawCaptureActive &&
        (rm.usButtonFlags & (RI_MOUSE_BUTTON_4_DOWN | RI_MOUSE_BUTTON_4_UP |
                             RI_MOUSE_BUTTON_5_DOWN | RI_MOUSE_BUTTON_5_UP)) != 0) {
        decltype(DisplayCallbacks::onKey) keyCb;
        {
            std::lock_guard lock(callbackMutex_);
            keyCb = callbacks_.onKey;
        }
        if (keyCb) {
            if (rm.usButtonFlags & RI_MOUSE_BUTTON_4_DOWN) keyCb(win->taskId, VK_BROWSER_BACK, true, 0);
            if (rm.usButtonFlags & RI_MOUSE_BUTTON_4_UP)   keyCb(win->taskId, VK_BROWSER_BACK, false, 0);
            if (rm.usButtonFlags & RI_MOUSE_BUTTON_5_DOWN) keyCb(win->taskId, VK_BROWSER_FORWARD, true, 0);
            if (rm.usButtonFlags & RI_MOUSE_BUTTON_5_UP)   keyCb(win->taskId, VK_BROWSER_FORWARD, false, 0);
        }
    }

    // 2. Raw mouse button transitions ONLY during FPS Mouse Capture Mode.
    // In normal windowed mode, WM_L/R/MBUTTONDOWN/UP handle clicks strictly once (zero double-tap race!).
    const USHORT btnFlags = rm.usButtonFlags;
    if (win->rawCaptureActive &&
        (btnFlags & (RI_MOUSE_LEFT_BUTTON_DOWN | RI_MOUSE_LEFT_BUTTON_UP |
                     RI_MOUSE_RIGHT_BUTTON_DOWN | RI_MOUSE_RIGHT_BUTTON_UP |
                     RI_MOUSE_MIDDLE_BUTTON_DOWN | RI_MOUSE_MIDDLE_BUTTON_UP)) != 0) {
        const float x = win->rawVirtX;
        const float y = win->rawVirtY;
        auto handleBtn = [&](USHORT downFlag, USHORT upFlag, uint32_t maskBit, uint32_t btnNum) {
            if ((btnFlags & downFlag) && (win->buttonsMask & maskBit) == 0) {
                win->buttonsMask |= maskBit;
                win->lastRawMouseBtnQpc = nowQpc;
                dispatchMouse(0, x, y, btnNum, 0.0f, 0.0f);
            }
            if ((btnFlags & upFlag) && (win->buttonsMask & maskBit) != 0) {
                win->buttonsMask &= ~maskBit;
                win->lastRawMouseBtnQpc = nowQpc;
                dispatchMouse(1, x, y, btnNum, 0.0f, 0.0f);
            }
        };
        handleBtn(RI_MOUSE_LEFT_BUTTON_DOWN, RI_MOUSE_LEFT_BUTTON_UP, 1u, 1u);
        handleBtn(RI_MOUSE_RIGHT_BUTTON_DOWN, RI_MOUSE_RIGHT_BUTTON_UP, 2u, 2u);
        handleBtn(RI_MOUSE_MIDDLE_BUTTON_DOWN, RI_MOUSE_MIDDLE_BUTTON_UP, 4u, 3u);
    }

    // 3. Raw zero-acceleration relative delta when FPS Mouse Capture Mode is active
    if (win->rawCaptureActive && (rm.usFlags & MOUSE_MOVE_ABSOLUTE) == 0 && (rm.lLastX != 0 || rm.lLastY != 0)) {
        const int32_t aL = win->androidLeft.load(std::memory_order_acquire);
        const int32_t aT = win->androidTop.load(std::memory_order_acquire);
        const int32_t aR = win->androidRight.load(std::memory_order_acquire);
        const int32_t aB = win->androidBottom.load(std::memory_order_acquire);
        const float minX = static_cast<float>(aL);
        const float minY = static_cast<float>(aT);
        const float maxX = static_cast<float>((std::max)(aL + 1, aR - 1));
        const float maxY = static_cast<float>((std::max)(aT + 1, aB - 1));
        const float cx = minX + (maxX - minX) * 0.5f;
        const float cy = minY + (maxY - minY) * 0.5f;

        float nextX = win->rawVirtX + static_cast<float>(rm.lLastX);
        float nextY = win->rawVirtY + static_cast<float>(rm.lLastY);
        const bool hitEdge = (nextX <= minX + 6.0f || nextX >= maxX - 6.0f ||
                              nextY <= minY + 6.0f || nextY >= maxY - 6.0f);
        if (hitEdge && (maxX - minX) >= 64.0f && (maxY - minY) >= 64.0f) {
            // Seamless recenter at window midpoint so 360-degree FPS camera turning never hits a wall!
            if ((win->buttonsMask & 1u) != 0) {
                dispatchMouse(1u, win->rawVirtX, win->rawVirtY, 1u, 0.0f, 0.0f);
                win->rawVirtX = cx;
                win->rawVirtY = cy;
                dispatchMouse(0u, cx, cy, 1u, 0.0f, 0.0f);
                nextX = (std::clamp)(cx + static_cast<float>(rm.lLastX), minX, maxX);
                nextY = (std::clamp)(cy + static_cast<float>(rm.lLastY), minY, maxY);
            } else {
                nextX = (std::clamp)(cx + static_cast<float>(rm.lLastX), minX, maxX);
                nextY = (std::clamp)(cy + static_cast<float>(rm.lLastY), minY, maxY);
            }
        } else {
            nextX = (std::clamp)(nextX, minX, maxX);
            nextY = (std::clamp)(nextY, minY, maxY);
        }
        win->rawVirtX = nextX;
        win->rawVirtY = nextY;
        const int64_t elapsedUs = (qpcFreq_ > 0) ? ((nowQpc - win->lastDragSendQpc) * 1000000LL / qpcFreq_) : 10000LL;
        if (elapsedUs >= 1000) { // up to 1000Hz coalesced relative delta!
            win->lastDragSendQpc = nowQpc;
            dispatchMouse(win->buttonsMask != 0 ? 2u : 3u, win->rawVirtX, win->rawVirtY, 0, 0.0f, 0.0f);
        }
    }
}

LRESULT DisplayHost::HandleTaskMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) noexcept {
    // While the single HWND is being created or displaying the cold-boot splash/morph (before native Win11 dressing),
    // return 0 on WM_NCCALCSIZE so the DWM frame is 0px invisible while still enabling Windows 11 Acrylic frosted glass!
    if ((creatingSplashHwnd_ && hwndMap_.find(hwnd) == hwndMap_.end()) ||
        (hwnd == splashHwnd_ && !splashSession_)) {
        if (msg == WM_NCCALCSIZE) {
            return 0;
        }
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
    if (hwnd == splashHwnd_ && splashSession_) {
        switch (msg) {
        case WM_NCCALCSIZE:
            if (wParam == TRUE) {
                return 0;
            }
            return 0;
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT:
            ValidateRect(hwnd, nullptr);
            return 0;
        case WM_NCHITTEST: {
            if (splashSession_->IsMorphing()) {
                return HTTRANSPARENT;
            }
            POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            ScreenToClient(hwnd, &pt);
            return splashSession_->HitTestInteractive(pt.x, pt.y) ? HTCLIENT : HTCAPTION;
        }
        case WM_MOUSEMOVE:
            splashSession_->HandleMouseMove(GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
            return 0;
        case WM_LBUTTONDOWN:
            SetFocus(hwnd);
            splashSession_->HandleMouseClick(GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
            return 0;
        case WM_SETTINGCHANGE:
        case WM_DWMCOLORIZATIONCOLORCHANGED:
            HandleHostThemeChanged(false);
            return 0;
        case WM_KEYDOWN:
            if (splashSession_->HandleKeyDown(wParam)) {
                return 0;
            }
            if (wParam == VK_ESCAPE) {
                ExecuteCancelSplashByUser();
                return 0;
            }
            return 0;
        case WM_CLOSE:
            ExecuteCancelSplashByUser();
            return 0;
        case WM_ENTERSIZEMOVE:
            // Keep BootSplash fluid animation & WallpaperMica live at ~120fps inside Win32's modal drag loop!
            splashDragLastTickQpc_ = NowQpc();
            SetTimer(hwnd, 0x53504C54u /* kTimerSplashDragTick */, 8, nullptr);
            return 0;
        case WM_EXITSIZEMOVE:
            KillTimer(hwnd, 0x53504C54u);
            if (splashSession_) {
                if (splashDragLastTickQpc_ == 0) splashDragLastTickQpc_ = NowQpc();
                TickSplashAndRevealOnUiThread(splashDragLastTickQpc_);
            }
            return 0;
        case WM_MOVING:
        case WM_MOVE: {
            const LRESULT moveRes = DefWindowProcW(hwnd, msg, wParam, lParam);
            if (splashSession_) {
                if (splashDragLastTickQpc_ == 0) splashDragLastTickQpc_ = NowQpc();
                TickSplashAndRevealOnUiThread(splashDragLastTickQpc_);
            }
            return moveRes;
        }
        case WM_TIMER:
            if (wParam == 0x53504C54u) {
                if (splashSession_) {
                    if (splashDragLastTickQpc_ == 0) splashDragLastTickQpc_ = NowQpc();
                    TickSplashAndRevealOnUiThread(splashDragLastTickQpc_);
                }
                return 0;
            }
            return DefWindowProcW(hwnd, msg, wParam, lParam);
        default:
            return DefWindowProcW(hwnd, msg, wParam, lParam);
        }
    }

    const auto it = hwndMap_.find(hwnd);
    if (it == hwndMap_.end()) {
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
    const std::shared_ptr<TaskWindow> win = it->second;

    const bool isKeyguardWin = (win->packageName == "com.android.systemui");

    auto dispatchKeyguardPtr = [this, hwnd, isKeyguardWin](int action, LPARAM lp, bool screenCoords) -> bool {
        if (!isKeyguardWin) {
            return false;
        }
        std::function<void(int, float, float)> ptrCb;
        {
            std::lock_guard lock(helloMutex_);
            ptrCb = onKeyguardPtrFn_;
        }
        if (!ptrCb) {
            return false;
        }
        POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
        if (screenCoords) {
            ScreenToClient(hwnd, &pt);
        }
        RECT rc{};
        GetClientRect(hwnd, &rc);
        const int cw = (std::max)(static_cast<int>(rc.right - rc.left), 1);
        const int ch = (std::max)(static_cast<int>(rc.bottom - rc.top), 1);
        const float nx = (std::clamp)(static_cast<float>(pt.x) / static_cast<float>(cw), 0.0f, 1.0f);
        const float ny = (std::clamp)(static_cast<float>(pt.y) / static_cast<float>(ch), 0.0f, 1.0f);
        ptrCb(action, nx, ny);
        return true;
    };

    auto dispatchKeyguardKey = [this, isKeyguardWin](uint32_t vk, uint32_t codepoint) -> bool {
        if (!isKeyguardWin) {
            return false;
        }
        std::function<void(uint32_t, uint32_t)> keyCb;
        {
            std::lock_guard lock(helloMutex_);
            keyCb = onKeyguardKeyFn_;
        }
        if (!keyCb) {
            return false;
        }
        keyCb(vk, codepoint);
        return true;
    };

    auto mapPoint = [&win, hwnd](LPARAM lp, bool screenCoords, float& outX, float& outY) {
        POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
        if (screenCoords) {
            ScreenToClient(hwnd, &pt);
        }
        RECT rc{};
        if (!GetAndroidContentRect(hwnd, *win, rc)) {
            GetClientRect(hwnd, &rc);
        }
        const int cw = (std::max)(static_cast<int>(rc.right - rc.left), 1);
        const int ch = (std::max)(static_cast<int>(rc.bottom - rc.top), 1);
        const int32_t aLeft = win->androidLeft.load(std::memory_order_acquire);
        const int32_t aTop = win->androidTop.load(std::memory_order_acquire);
        const int32_t aRight = win->androidRight.load(std::memory_order_acquire);
        const int32_t aBottom = win->androidBottom.load(std::memory_order_acquire);
        const int32_t aW = aRight - aLeft;
        const int32_t aH = aBottom - aTop;
        const uint32_t texW = win->scWidth.load(std::memory_order_acquire);
        const uint32_t texH = win->scHeight.load(std::memory_order_acquire);
        const float targetW = aW > 0 ? static_cast<float>(aW) : (texW > 0 ? static_cast<float>(texW) : 1.0f);
        const float targetH = aH > 0 ? static_cast<float>(aH) : (texH > 0 ? static_cast<float>(texH) : 1.0f);

        // Map content-space pixel (below the integrated Single-HWND titlebar) into Android virtual display coordinates.
        const float rawLocalX = static_cast<float>(pt.x - rc.left) * targetW / static_cast<float>(cw);
        const float rawLocalY = static_cast<float>(pt.y - rc.top) * targetH / static_cast<float>(ch);
        const float maxX = (std::max)(0.0f, targetW - 1.0f);
        const float maxY = (std::max)(0.0f, targetH - 1.0f);
        const float localX = (std::clamp)(rawLocalX, 0.0f, maxX);
        const float localY = (std::clamp)(rawLocalY, 0.0f, maxY);
        outX = static_cast<float>(aLeft) + localX;
        outY = static_cast<float>(aTop) + localY;
    };

    auto dispatchMouse = [this, &win](uint32_t action, float x, float y, uint32_t btn, float vScroll, float hScroll) {
        decltype(DisplayCallbacks::onMouse) cb;
        {
            std::lock_guard lock(callbackMutex_);
            cb = callbacks_.onMouse;
        }
        if (cb) {
            cb(win->taskId, win->wsaDisplayId.load(std::memory_order_acquire),
               action, x, y, btn, win->buttonsMask, vScroll, hScroll);
        }
    };

    auto dispatchTouch = [this, &win](uint32_t touchAction, uint32_t actionPointerIndex) {
        if (win->activeTouches.empty()) {
            return;
        }
        TouchFrame f{};
        f.taskId = win->taskId;
        f.wsaDisplayId = win->wsaDisplayId.load(std::memory_order_acquire);
        f.touchAction = touchAction;
        const uint32_t count = static_cast<uint32_t>(
            (std::min)(win->activeTouches.size(), static_cast<size_t>(TouchFrame::kMaxPointers)));
        f.pointerCount = count;
        f.actionPointerIndex = (actionPointerIndex < count) ? actionPointerIndex : 0u;
        for (uint32_t i = 0; i < count; ++i) {
            const auto& c = win->activeTouches[i];
            f.pointers[i].pointerId = c.androidSlot;
            f.pointers[i].x = c.x;
            f.pointers[i].y = c.y;
            f.pointers[i].pressure = c.pressure;
            f.pointers[i].toolType = c.toolType;
            f.pointers[i].penButtonDown = c.penButtonDown;
        }
        decltype(DisplayCallbacks::onTouch) cb;
        {
            std::lock_guard lock(callbackMutex_);
            cb = callbacks_.onTouch;
        }
        if (cb) {
            cb(f);
        }
    };

    auto cancelActiveTouches = [&win, &dispatchTouch]() {
        if (win->activeTouches.empty()) {
            return;
        }
        for (auto& c : win->activeTouches) {
            c.pressure = 0.0f;
            c.penButtonDown = 0u;
        }
        dispatchTouch(5u /* Cancel */, 0u);
        win->activeTouches.clear();
    };

    auto isTouchPromotedMouse = [&win]() -> bool {
        if (!win->activeTouches.empty()) {
            return true;
        }
        const uint64_t extra = static_cast<uint64_t>(GetMessageExtraInfo());
        return (extra & 0xFFFFFF00ULL) == 0xFF515700ULL;
    };

    auto dispatchHoverPark = [&win, &dispatchMouse]() {
        const int32_t aLeft = win->androidLeft.load(std::memory_order_acquire);
        const int32_t aTop = win->androidTop.load(std::memory_order_acquire);
        const int32_t aRight = win->androidRight.load(std::memory_order_acquire);
        const int32_t aBottom = win->androidBottom.load(std::memory_order_acquire);
        const int32_t aW = aRight - aLeft;
        const int32_t aH = aBottom - aTop;
        const uint32_t texW = win->scWidth.load(std::memory_order_acquire);
        const uint32_t texH = win->scHeight.load(std::memory_order_acquire);
        const float targetW = aW > 0 ? static_cast<float>(aW) : (texW > 0 ? static_cast<float>(texW) : 1.0f);
        const float targetH = aH > 0 ? static_cast<float>(aH) : (texH > 0 ? static_cast<float>(texH) : 1.0f);
        const float maxX = (std::max)(0.0f, targetW - 1.0f);
        const float maxY = (std::max)(0.0f, targetH - 1.0f);
        const float blX = static_cast<float>(aLeft);
        const float blY = static_cast<float>(aTop) + maxY;
        float parkX = blX;
        float parkY = blY;
        // If the cursor was already hovering near the bottom-left corner, park at the
        // bottom-right corner instead so the hovered view still receives ACTION_HOVER_EXIT.
        if ((win->lastHoverX - blX) < 48.0f && (blY - win->lastHoverY) < 48.0f && maxX >= 64.0f) {
            parkX = static_cast<float>(aLeft) + maxX;
        }
        win->hoverActive = false;
        win->lastHoverX = parkX;
        win->lastHoverY = parkY;
        // Android 15 InputDispatcher silently ignores out-of-bounds (-1,-1) ACTION_HOVER_MOVE
        // without synthesizing ACTION_HOVER_EXIT (WSA UserInput protocol has no HoverExit enum).
        // Parking at an in-bounds neutral bottom-edge pixel guarantees delivery to ViewRootImpl
        // so ViewGroup dispatches ACTION_HOVER_EXIT to any hovered tab, tooltip, or button.
        dispatchMouse(3, parkX, parkY, 0, 0.0f, 0.0f);
    };

    const bool hasCustomTb = win->customTitlebar.load(std::memory_order_acquire) &&
                             !win->pendingSplashMorph.load(std::memory_order_acquire);
    const int customTbH = hasCustomTb ? GetTitleBarHeight(hwnd, *win) : 0;

    switch (msg) {
    case WM_NCCALCSIZE: {
        if (hasCustomTb && wParam == TRUE) {
            auto* params = reinterpret_cast<NCCALCSIZE_PARAMS*>(lParam);
            if (params) {
                const LONG origTop = params->rgrc[0].top;
                const int newW = params->rgrc[0].right - params->rgrc[0].left;
                const int newH = params->rgrc[0].bottom - params->rgrc[0].top;
                const int oldW = params->rgrc[1].right - params->rgrc[1].left;
                const int oldH = params->rgrc[1].bottom - params->rgrc[1].top;
                DefWindowProcW(hwnd, msg, wParam, lParam);
                // Keep DefWindowProcW's exact L/R/B invisible Win11 resize borders, while ALWAYS
                // removing the OS caption bar! When maximized, origTop is off-screen by frameY (~8px),
                // so inset top by ONLY frameY (NOT +SM_CYCAPTION) to sit flush at monitor y=0 with ZERO double titlebar!
                if (IsZoomed(hwnd)) {
                    const UINT dpi = win->lastDpi > 0 ? win->lastDpi : GetDpiForWindowCompat(hwnd);
                    const int frameY = GetSystemMetricsForDpi(SM_CYFRAME, dpi) +
                                       GetSystemMetricsForDpi(SM_CXPADDEDBORDER, dpi);
                    params->rgrc[0].top = origTop + frameY;
                } else {
                    params->rgrc[0].top = origTop;
                }
                // During live border-drag (win->resizing), return 0 so Windows NEVER invalidates
                // and GDI-repaints the entire client body on every mouse pixel! Only return WVR_REDRAW
                // on non-drag jumps (Maximize/Restore) so DWM never bit-blits stale pre-maximize bits.
                return (!win->resizing && (newW != oldW || newH != oldH)) ? WVR_REDRAW : 0;
            }
        }
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
    case WM_NCACTIVATE: {
        if (hasCustomTb && !IsIconic(hwnd)) {
            // Pass lParam=-1 (Chromium HWNDMessageHandler pattern) to update Win32 activation
            // state cleanly without letting DefWindowProc paint a legacy non-client caption bar!
            const LRESULT res = DefWindowProcW(hwnd, msg, wParam, static_cast<LPARAM>(-1));
            InvalidateTitlebar(hwnd, *win);
            return res;
        }
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
    case WM_NCHITTEST: {
        if (hasCustomTb) {
            const LRESULT defHit = DefWindowProcW(hwnd, msg, wParam, lParam);
            if (defHit == HTLEFT || defHit == HTRIGHT || defHit == HTBOTTOM ||
                defHit == HTBOTTOMLEFT || defHit == HTBOTTOMRIGHT) {
                return defHit;
            }
            POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            ScreenToClient(hwnd, &pt);
            RECT cRc{};
            GetClientRect(hwnd, &cRc);
            const int cw = cRc.right - cRc.left;
            const UINT dpi = win->lastDpi > 0 ? win->lastDpi : GetDpiForWindowCompat(hwnd);
            if (!IsZoomed(hwnd)) {
                const int topResizeH = MulDiv(5, static_cast<int>(dpi), 96);
                const int sideBorder = GetSystemMetricsForDpi(SM_CXFRAME, dpi) + GetSystemMetricsForDpi(SM_CXPADDEDBORDER, dpi);
                if (pt.y >= 0 && pt.y < topResizeH) {
                    if (pt.x < sideBorder) return HTTOPLEFT;
                    if (pt.x >= cw - sideBorder) return HTTOPRIGHT;
                    return HTTOP;
                }
            }
            if (pt.y >= 0 && pt.y < customTbH) {
                const auto btn = HitTestTitleBarButton(pt.x, pt.y, cw, customTbH, dpi);
                if (btn == TaskWindow::TitleBarBtn::Close) return HTCLOSE;
                if (btn == TaskWindow::TitleBarBtn::Max) return HTMAXBUTTON; // Native Win11 Snap Layouts flyout on hover!
                if (btn == TaskWindow::TitleBarBtn::Min) return HTMINBUTTON;
                if (btn == TaskWindow::TitleBarBtn::Back || btn == TaskWindow::TitleBarBtn::Lock) return HTCLIENT;
                return HTCAPTION;
            }
            return HTCLIENT;
        }
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
    case WM_NCLBUTTONDOWN: {
        if (hasCustomTb && (wParam == HTMINBUTTON || wParam == HTMAXBUTTON || wParam == HTCLOSE)) {
            const auto btn = (wParam == HTMINBUTTON) ? TaskWindow::TitleBarBtn::Min
                           : (wParam == HTMAXBUTTON) ? TaskWindow::TitleBarBtn::Max
                                                     : TaskWindow::TitleBarBtn::Close;
            win->tbPressedBtn = btn;
            win->tbHoveredBtn = btn;
            InvalidateTitlebar(hwnd, *win);
            return 0;
        }
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
    case WM_NCLBUTTONUP: {
        if (hasCustomTb && (wParam == HTMINBUTTON || wParam == HTMAXBUTTON || wParam == HTCLOSE)) {
            const auto btn = (wParam == HTMINBUTTON) ? TaskWindow::TitleBarBtn::Min
                           : (wParam == HTMAXBUTTON) ? TaskWindow::TitleBarBtn::Max
                                                     : TaskWindow::TitleBarBtn::Close;
            const bool fire = (win->tbPressedBtn == btn);
            win->tbPressedBtn = TaskWindow::TitleBarBtn::None;
            InvalidateTitlebar(hwnd, *win);
            if (fire) {
                if (btn == TaskWindow::TitleBarBtn::Min) {
                    PostMessageW(hwnd, WM_SYSCOMMAND, SC_MINIMIZE, 0);
                } else if (btn == TaskWindow::TitleBarBtn::Max) {
                    PostMessageW(hwnd, WM_SYSCOMMAND, IsZoomed(hwnd) ? SC_RESTORE : SC_MAXIMIZE, 0);
                } else if (btn == TaskWindow::TitleBarBtn::Close) {
                    PostMessageW(hwnd, WM_CLOSE, 0, 0);
                }
            }
            return 0;
        }
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
    case WM_NCRBUTTONUP: {
        if (hasCustomTb && wParam == HTCAPTION) {
            HMENU hMenu = GetSystemMenu(hwnd, FALSE);
            if (hMenu) {
                const bool zoomed = (IsZoomed(hwnd) != FALSE);
                EnableMenuItem(hMenu, SC_RESTORE, MF_BYCOMMAND | (zoomed ? MF_ENABLED : MF_GRAYED));
                EnableMenuItem(hMenu, SC_MOVE, MF_BYCOMMAND | (zoomed ? MF_GRAYED : MF_ENABLED));
                EnableMenuItem(hMenu, SC_SIZE, MF_BYCOMMAND | (zoomed ? MF_GRAYED : MF_ENABLED));
                EnableMenuItem(hMenu, SC_MINIMIZE, MF_BYCOMMAND | MF_ENABLED);
                EnableMenuItem(hMenu, SC_MAXIMIZE, MF_BYCOMMAND | (zoomed ? MF_GRAYED : MF_ENABLED));
                EnableMenuItem(hMenu, SC_CLOSE, MF_BYCOMMAND | MF_ENABLED);
                const POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
                const UINT cmd = TrackPopupMenu(
                    hMenu, TPM_RIGHTBUTTON | TPM_RETURNCMD, pt.x, pt.y, 0, hwnd, nullptr);
                if (cmd != 0) {
                    PostMessageW(hwnd, WM_SYSCOMMAND, static_cast<WPARAM>(cmd), 0);
                }
            }
            return 0;
        }
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
    case WM_NCMOUSELEAVE: {
        win->ncMouseTracked = false;
        if (hasCustomTb && (win->tbHoveredBtn == TaskWindow::TitleBarBtn::Min ||
                            win->tbHoveredBtn == TaskWindow::TitleBarBtn::Max ||
                            win->tbHoveredBtn == TaskWindow::TitleBarBtn::Close ||
                            win->tbPressedBtn == TaskWindow::TitleBarBtn::Min ||
                            win->tbPressedBtn == TaskWindow::TitleBarBtn::Max ||
                            win->tbPressedBtn == TaskWindow::TitleBarBtn::Close)) {
            win->tbHoveredBtn = TaskWindow::TitleBarBtn::None;
            win->tbPressedBtn = TaskWindow::TitleBarBtn::None;
            InvalidateTitlebar(hwnd, *win);
        }
        return 0;
    }
    case WM_ERASEBKGND:
        return 1; // Fully painted double-buffered in WM_PAINT (zero flicker!).
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC hdc = BeginPaint(hwnd, &ps);
        if (hdc && !IsRectEmpty(&ps.rcPaint)) {
            RECT cRc{};
            GetClientRect(hwnd, &cRc);
            const int cw = cRc.right - cRc.left;
            if (hasCustomTb && customTbH > 0 && cw > 0 && ps.rcPaint.top < customTbH) {
                PaintCustomTitlebar(hdc, hwnd, win, cw, customTbH);
            }
            if (ps.rcPaint.bottom > customTbH) {
                RECT bodyRc = ps.rcPaint;
                if (bodyRc.top < customTbH) {
                    bodyRc.top = customTbH;
                }
                static HBRUSH s_darkBodyBrush = CreateSolidBrush(RGB(20, 21, 24));
                static HBRUSH s_lightBodyBrush = CreateSolidBrush(RGB(255, 255, 255));
                HBRUSH br = lastThemeDark_ ? s_darkBodyBrush : s_lightBodyBrush;
                if (br) {
                    FillRect(hdc, &bodyRc, br);
                }
            }
        }
        EndPaint(hwnd, &ps);
        return 0;
    }

    case WM_INPUT:
        HandleRawInput(hwnd, win, reinterpret_cast<HRAWINPUT>(lParam));
        return DefWindowProcW(hwnd, msg, wParam, lParam);

    case WM_TIMER:
        if (wParam == kTimerFallbackShow) {
            KillTimer(hwnd, kTimerFallbackShow);
            if (startupHelloRequired_.load(std::memory_order_acquire) &&
                !startupHelloUnlocked_.load(std::memory_order_acquire)) {
                TriggerStartupHelloPromptIfNeeded(splashHwnd_ ? splashHwnd_ : msgHwnd_);
            } else if (!win->pendingSplashMorph.load(std::memory_order_acquire) &&
                win->allowShow.load(std::memory_order_acquire) &&
                !win->shown.exchange(true, std::memory_order_acq_rel)) {
                win->windowActive = true;
                ShowWindow(hwnd, SW_SHOW);
                SetForegroundWindow(hwnd);
                shownWindowCount_.fetch_add(1, std::memory_order_acq_rel);
                SyncTitlebarLockButton(win, true);
            }
        } else if (wParam == kTimerHeightResizeSettle) {
            KillTimer(hwnd, kTimerHeightResizeSettle);
            if (win->pendingHeightSettle && !win->resizing && !win->minimized) {
                win->pendingHeightSettle = false;
                std::function<void(int32_t, uint64_t, int32_t, int32_t, int32_t, int32_t)> cb;
                {
                    std::lock_guard lock(callbackMutex_);
                    cb = callbacks_.onResizeTask;
                }
                if (cb) {
                    cb(win->taskId, win->wsaDisplayId.load(std::memory_order_acquire),
                       win->settleLeft, win->settleTop, win->settleRight, win->settleBottom);
                }
            }
        } else if (wParam == kTimerLiveDragResize) {
            KillTimer(hwnd, kTimerLiveDragResize);
            if (win->resizing && !isKeyguardWin && win->liveDragPendingW >= 160 && win->liveDragPendingH >= 120) {
                const int32_t pw = win->liveDragPendingW;
                const int32_t ph = win->liveDragPendingH;
                if (pw != win->lastSentW || ph != win->lastSentH) {
                    win->lastLiveResizeSendTick = GetTickCount64();
                    SendResizeForWindow(win, pw, ph, false);
                }
            }
        } else if (wParam == kTimerLockBtnAnim) {
            if (win->lockAnimActive) {
                constexpr float kAnimDurSec = 0.16f;
                const float elapsed = (qpcFreq_ > 0)
                    ? (static_cast<float>(NowQpc() - win->lockAnimStartQpc) / static_cast<float>(qpcFreq_))
                    : kAnimDurSec;
                const float u = (std::clamp)(elapsed / kAnimDurSec, 0.0f, 1.0f);
                const float inv = 1.0f - u;
                const float ease = 1.0f - inv * inv * inv;
                win->lockAnimT = win->lockAnimStartT + (win->lockAnimTargetT - win->lockAnimStartT) * ease;
                if (u >= 1.0f) {
                    win->lockAnimT = win->lockAnimTargetT;
                    win->lockAnimActive = false;
                    KillTimer(hwnd, kTimerLockBtnAnim);
                }
                InvalidateTitlebar(hwnd, *win);
            } else {
                KillTimer(hwnd, kTimerLockBtnAnim);
            }
        } else if (wParam == kTimerWheelHoverRefresh) {
            KillTimer(hwnd, kTimerWheelHoverRefresh);
            if (!win->rawCaptureActive && win->buttonsMask == 0) {
                POINT pt{};
                if (GetCursorPos(&pt)) {
                    POINT clientPt = pt;
                    ScreenToClient(hwnd, &clientPt);
                    RECT rc{};
                    if (GetAndroidContentRect(hwnd, *win, rc) && PtInRect(&rc, clientPt)) {
                        float x = 0.0f, y = 0.0f;
                        mapPoint(MAKELPARAM(pt.x, pt.y), true, x, y);
                        // Toggle a 1px sub-offset so Android ViewRootImpl / Compose never deduplicates
                        // an identical-coordinate HOVER_MOVE after a wheel scroll moves items under cursor.
                        win->wheelHoverParity = !win->wheelHoverParity;
                        const float maxX = static_cast<float>((std::max)(1, win->androidRight.load(std::memory_order_acquire) - win->androidLeft.load(std::memory_order_acquire) - 1));
                        const float hx = (std::clamp)(x + (win->wheelHoverParity ? 1.0f : -1.0f), 0.0f, maxX);
                        win->hoverActive = true;
                        win->lastHoverX = hx;
                        win->lastHoverY = y;
                        dispatchMouse(3, hx, y, 0, 0.0f, 0.0f);
                        if (win->wheelHoverFollowup) {
                            win->wheelHoverFollowup = false;
                            SetTimer(hwnd, kTimerWheelHoverRefresh, 110, nullptr);
                        }
                    } else {
                        win->wheelHoverFollowup = false;
                        if (win->hoverActive) {
                            dispatchHoverPark();
                        }
                    }
                }
            } else {
                win->wheelHoverFollowup = false;
            }
        }
        return 0;

    case WM_POINTERDOWN:
    case WM_POINTERUPDATE:
    case WM_POINTERUP:
    case WM_POINTERCAPTURECHANGED:
    case WM_POINTERLEAVE: {
        const UINT32 ptrId = GET_POINTERID_WPARAM(wParam);
        POINTER_INPUT_TYPE ptType = PT_POINTER;
        if (!GetPointerType(ptrId, &ptType) || (ptType != PT_TOUCH && ptType != PT_PEN)) {
            return DefWindowProcW(hwnd, msg, wParam, lParam);
        }

        if (msg == WM_POINTERCAPTURECHANGED) {
            if (isKeyguardWin) {
                win->activeTouches.clear();
                dispatchKeyguardPtr(3, 0, false);
                return 0;
            }
            cancelActiveTouches();
            return 0;
        }

        const bool inContact = IS_POINTER_INCONTACT_WPARAM(wParam);
        auto findIdx = [&win](UINT32 id) -> int {
            for (size_t i = 0; i < win->activeTouches.size(); ++i) {
                if (win->activeTouches[i].winPointerId == id) {
                    return static_cast<int>(i);
                }
            }
            return -1;
        };

        int existingIdx = findIdx(ptrId);
        // Let hovering stylus above screen fall through to standard cursor/hover movement.
        if (ptType == PT_PEN && !inContact && existingIdx < 0 && msg != WM_POINTERDOWN) {
            return DefWindowProcW(hwnd, msg, wParam, lParam);
        }
        if (msg == WM_POINTERLEAVE && existingIdx < 0) {
            return DefWindowProcW(hwnd, msg, wParam, lParam);
        }

        POINT screenPt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        if (hasCustomTb && msg == WM_POINTERDOWN && existingIdx < 0) {
            POINT cPt = screenPt;
            ScreenToClient(hwnd, &cPt);
            if (cPt.y < customTbH) {
                return DefWindowProcW(hwnd, msg, wParam, lParam);
            }
        }
        float pressure = (msg == WM_POINTERUP || msg == WM_POINTERLEAVE) ? 0.0f : 1.0f;
        uint8_t toolType = (ptType == PT_PEN) ? 1u : 0u;
        uint8_t penButtonDown = 0u;
        if (ptType == PT_TOUCH) {
            POINTER_TOUCH_INFO ti{};
            if (GetPointerTouchInfo(ptrId, &ti)) {
                screenPt = ti.pointerInfo.ptPixelLocation;
                if ((ti.touchMask & TOUCH_MASK_PRESSURE) && ti.pressure > 0) {
                    pressure = (std::clamp)(static_cast<float>(ti.pressure) / 1024.0f, 0.01f, 1.0f);
                }
            }
        } else {
            POINTER_PEN_INFO pi{};
            if (GetPointerPenInfo(ptrId, &pi)) {
                screenPt = pi.pointerInfo.ptPixelLocation;
                if ((pi.penMask & PEN_MASK_PRESSURE) && pi.pressure > 0) {
                    pressure = (std::clamp)(static_cast<float>(pi.pressure) / 1024.0f, 0.01f, 1.0f);
                }
                if (pi.penFlags & PEN_FLAG_ERASER) {
                    toolType = 2u;
                }
                if (pi.penFlags & PEN_FLAG_BARREL) {
                    penButtonDown = 1u;
                }
            }
        }
        float ax = 0.0f, ay = 0.0f;
        mapPoint(MAKELPARAM(screenPt.x, screenPt.y), true, ax, ay);

        const bool isDownTransition = (msg == WM_POINTERDOWN) ||
            (msg == WM_POINTERUPDATE && ptType == PT_PEN && inContact && existingIdx < 0);
        const bool isUpTransition = (msg == WM_POINTERUP) || (msg == WM_POINTERLEAVE) ||
            (msg == WM_POINTERUPDATE && ptType == PT_PEN && !inContact && existingIdx >= 0);

        if (isDownTransition) {
            SetFocus(hwnd);
            KillTimer(hwnd, kTimerWheelHoverRefresh);
            win->wheelHoverFollowup = false;
            if (isKeyguardWin) {
                win->lastKgMoveSendQpc = NowQpc();
                dispatchKeyguardPtr(0, MAKELPARAM(screenPt.x, screenPt.y), true);
                return 0;
            }
            if (existingIdx >= 0) {
                auto& c = win->activeTouches[static_cast<size_t>(existingIdx)];
                c.x = ax;
                c.y = ay;
                c.pressure = pressure;
                c.toolType = toolType;
                c.penButtonDown = penButtonDown;
                dispatchTouch(4u /* Move */, 0u);
            } else if (win->activeTouches.size() < TouchFrame::kMaxPointers) {
                int32_t freeSlot = 0;
                for (; freeSlot < static_cast<int32_t>(TouchFrame::kMaxPointers); ++freeSlot) {
                    bool used = false;
                    for (const auto& c : win->activeTouches) {
                        if (c.androidSlot == freeSlot) {
                            used = true;
                            break;
                        }
                    }
                    if (!used) {
                        break;
                    }
                }
                TaskWindow::ActiveTouchContact contact{};
                contact.winPointerId = ptrId;
                contact.androidSlot = freeSlot;
                contact.x = ax;
                contact.y = ay;
                contact.pressure = (pressure > 0.0f) ? pressure : 1.0f;
                contact.toolType = toolType;
                contact.penButtonDown = penButtonDown;
                win->activeTouches.push_back(contact);
                const uint32_t newIdx = static_cast<uint32_t>(win->activeTouches.size() - 1u);
                dispatchTouch(win->activeTouches.size() == 1u ? 0u /* InitialDown */ : 2u /* IntermediateDown */, newIdx);
            }
            return 0;
        }

        if (isUpTransition) {
            if (isKeyguardWin) {
                dispatchKeyguardPtr(1, MAKELPARAM(screenPt.x, screenPt.y), true);
                return 0;
            }
            if (existingIdx >= 0) {
                auto& c = win->activeTouches[static_cast<size_t>(existingIdx)];
                c.x = ax;
                c.y = ay;
                c.pressure = 0.0f;
                c.penButtonDown = 0u;
                const uint32_t actIdx = static_cast<uint32_t>(existingIdx);
                const uint32_t action = (win->activeTouches.size() == 1u) ? 1u /* FinalUp */ : 3u /* IntermediateUp */;
                dispatchTouch(action, actIdx);
                win->activeTouches.erase(win->activeTouches.begin() + existingIdx);
            }
            return 0;
        }

        if (msg == WM_POINTERUPDATE && isKeyguardWin && inContact) {
            const int64_t nowQpc = NowQpc();
            const int64_t elapsedUs = (qpcFreq_ > 0) ? ((nowQpc - win->lastKgMoveSendQpc) * 1000000LL / qpcFreq_) : 10000LL;
            if (elapsedUs >= 8000) {
                win->lastKgMoveSendQpc = nowQpc;
                dispatchKeyguardPtr(2, MAKELPARAM(screenPt.x, screenPt.y), true);
            }
            return 0;
        }
        if (msg == WM_POINTERUPDATE && existingIdx >= 0) {
            auto& c = win->activeTouches[static_cast<size_t>(existingIdx)];
            c.x = ax;
            c.y = ay;
            c.pressure = (pressure > 0.0f) ? pressure : 1.0f;
            c.toolType = toolType;
            c.penButtonDown = penButtonDown;
            dispatchTouch(4u /* Move */, 0u);
        }
        return 0;
    }

    case WM_LBUTTONDOWN: {
        const POINT clickPt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        if (hasCustomTb && clickPt.y < customTbH) {
            RECT cRc{};
            GetClientRect(hwnd, &cRc);
            const UINT dpi = win->lastDpi > 0 ? win->lastDpi : GetDpiForWindowCompat(hwnd);
            const auto hit = HitTestTitleBarButton(clickPt.x, clickPt.y, cRc.right - cRc.left, customTbH, dpi);
            if (hit == TaskWindow::TitleBarBtn::Back || hit == TaskWindow::TitleBarBtn::Lock) {
                win->tbPressedBtn = hit;
                win->tbHoveredBtn = hit;
                SetCapture(hwnd);
                InvalidateTitlebar(hwnd, *win);
                return 0;
            }
            return 0;
        }
        if (isTouchPromotedMouse()) {
            return 0;
        }
        SetFocus(hwnd);
        KillTimer(hwnd, kTimerWheelHoverRefresh);
        win->wheelHoverFollowup = false;
        if (!win->rawCaptureActive && (win->buttonsMask & 1u) == 0) {
            if (win->buttonsMask == 0) {
                SetCapture(hwnd);
            }
            win->buttonsMask |= 1u;
            if (isKeyguardWin) {
                win->lastKgMoveSendQpc = NowQpc();
                dispatchKeyguardPtr(0, lParam, false);
                return 0;
            }
            float x = 0.0f, y = 0.0f;
            mapPoint(lParam, false, x, y);
            win->leftDownX = x;
            win->leftDownY = y;
            win->lastLeftDownQpc = NowQpc();
            win->leftDragUnlocked = false;
            // Clear stale caret so if the clicked widget lacks CursorAnchorInfo we cleanly fall back to click,
            // but DO NOT synchronously push NotifyLayoutChange here — wait for Android's real CursorAnchorInfo!
            win->imeCursorX = -1.0f;
            win->imeCursorY = -1.0f;
            dispatchMouse(0, x, y, 1, 0.0f, 0.0f);
        }
        return 0;
    }
    case WM_LBUTTONUP: {
        if (hasCustomTb && (win->tbPressedBtn == TaskWindow::TitleBarBtn::Back ||
                            win->tbPressedBtn == TaskWindow::TitleBarBtn::Lock)) {
            const auto pressed = win->tbPressedBtn;
            win->tbPressedBtn = TaskWindow::TitleBarBtn::None;
            if (GetCapture() == hwnd) {
                ReleaseCapture();
            }
            RECT cRc{};
            GetClientRect(hwnd, &cRc);
            const UINT dpi = win->lastDpi > 0 ? win->lastDpi : GetDpiForWindowCompat(hwnd);
            const POINT upPt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            const auto hit = HitTestTitleBarButton(upPt.x, upPt.y, cRc.right - cRc.left, customTbH, dpi);
            win->tbHoveredBtn = (hit == TaskWindow::TitleBarBtn::Back || hit == TaskWindow::TitleBarBtn::Lock)
                ? hit : TaskWindow::TitleBarBtn::None;
            InvalidateTitlebar(hwnd, *win);
            if (hit == pressed) {
                if (pressed == TaskWindow::TitleBarBtn::Back) {
                    if (!win->windowActive) {
                        SetForegroundWindow(hwnd);
                    }
                    decltype(DisplayCallbacks::onKey) keyCb;
                    {
                        std::lock_guard lock(callbackMutex_);
                        keyCb = callbacks_.onKey;
                    }
                    if (keyCb) {
                        keyCb(win->taskId, static_cast<uint32_t>(VK_BROWSER_BACK), true, 0u);
                        keyCb(win->taskId, static_cast<uint32_t>(VK_BROWSER_BACK), false, 0u);
                        LogClientMessage(L"DisplayHost: titlebar Back clicked -> sent VK_BROWSER_BACK to task=%d pkg='%hs'",
                            win->taskId, win->packageName.c_str());
                    }
                } else if (pressed == TaskWindow::TitleBarBtn::Lock) {
                    win->bgLocked = !win->bgLocked;
                    win->lockAnimStartT = win->lockAnimT;
                    win->lockAnimTargetT = win->bgLocked ? 1.0f : 0.0f;
                    win->lockAnimStartQpc = NowQpc();
                    win->lockAnimActive = true;
                    SetTimer(hwnd, kTimerLockBtnAnim, 15, nullptr);
                    InvalidateTitlebar(hwnd, *win);
                    LogClientMessage(L"DisplayHost: titlebar background lock toggled task=%d pkg='%hs' locked=%d",
                        win->taskId, win->packageName.c_str(), win->bgLocked ? 1 : 0);
                    std::function<void(const std::string&, bool)> cb;
                    {
                        std::lock_guard lock(helloMutex_);
                        cb = appLockChangedFn_;
                    }
                    if (cb && !win->packageName.empty()) {
                        cb(win->packageName, win->bgLocked);
                    }
                }
            }
            return 0;
        }
        if (isTouchPromotedMouse() && (win->buttonsMask & 1u) == 0) {
            return 0;
        }
        if (!win->rawCaptureActive && (win->buttonsMask & 1u) != 0) {
            win->buttonsMask &= ~1u;
            if (win->buttonsMask == 0 && GetCapture() == hwnd) {
                ReleaseCapture();
            }
            if (isKeyguardWin) {
                dispatchKeyguardPtr(1, lParam, false);
                return 0;
            }
            float x = 0.0f, y = 0.0f;
            mapPoint(lParam, false, x, y);
            dispatchMouse(1, x, y, 1, 0.0f, 0.0f);
            if (win->buttonsMask == 0) {
                win->hoverActive = true;
                win->lastHoverX = x;
                win->lastHoverY = y;
            }
        } else if (win->buttonsMask == 0 && GetCapture() == hwnd) {
            ReleaseCapture();
        }
        return 0;
    }
    case WM_RBUTTONDOWN: {
        if (hasCustomTb && GET_Y_LPARAM(lParam) < customTbH) {
            return 0; // Never leak titlebar Back/Lock right-clicks into Android top bar
        }
        if (isTouchPromotedMouse()) {
            return 0;
        }
        SetFocus(hwnd);
        if (!win->rawCaptureActive && (win->buttonsMask & 2u) == 0) {
            if (win->buttonsMask == 0) {
                SetCapture(hwnd);
            }
            win->buttonsMask |= 2u;
            float x = 0.0f, y = 0.0f;
            mapPoint(lParam, false, x, y);
            dispatchMouse(0, x, y, 2, 0.0f, 0.0f);
        }
        return 0;
    }
    case WM_RBUTTONUP: {
        if (hasCustomTb && GET_Y_LPARAM(lParam) < customTbH && (win->buttonsMask & 2u) == 0) {
            // Show native Win32 system menu when right-clicking on titlebar Back/Lock region.
            POINT scrPt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            ClientToScreen(hwnd, &scrPt);
            PostMessageW(hwnd, WM_NCRBUTTONUP, HTCAPTION, MAKELPARAM(scrPt.x, scrPt.y));
            return 0;
        }
        if (isTouchPromotedMouse() && (win->buttonsMask & 2u) == 0) {
            return 0;
        }
        if (!win->rawCaptureActive && (win->buttonsMask & 2u) != 0) {
            win->buttonsMask &= ~2u;
            if (win->buttonsMask == 0 && GetCapture() == hwnd) {
                ReleaseCapture();
            }
            float x = 0.0f, y = 0.0f;
            mapPoint(lParam, false, x, y);
            dispatchMouse(1, x, y, 2, 0.0f, 0.0f);
        } else if (win->buttonsMask == 0 && GetCapture() == hwnd) {
            ReleaseCapture();
        }
        return 0;
    }
    case WM_MBUTTONDOWN: {
        if (hasCustomTb && GET_Y_LPARAM(lParam) < customTbH) {
            return 0; // Never leak titlebar middle-clicks into Android
        }
        SetFocus(hwnd);
        if (!win->rawCaptureActive && (win->buttonsMask & 4u) == 0) {
            if (win->buttonsMask == 0) {
                SetCapture(hwnd);
            }
            win->buttonsMask |= 4u;
            float x = 0.0f, y = 0.0f;
            mapPoint(lParam, false, x, y);
            dispatchMouse(0, x, y, 3, 0.0f, 0.0f);
        }
        return 0;
    }
    case WM_MBUTTONUP: {
        if (hasCustomTb && GET_Y_LPARAM(lParam) < customTbH && (win->buttonsMask & 4u) == 0) {
            return 0;
        }
        if (!win->rawCaptureActive && (win->buttonsMask & 4u) != 0) {
            win->buttonsMask &= ~4u;
            if (win->buttonsMask == 0 && GetCapture() == hwnd) {
                ReleaseCapture();
            }
            float x = 0.0f, y = 0.0f;
            mapPoint(lParam, false, x, y);
            dispatchMouse(1, x, y, 3, 0.0f, 0.0f);
        } else if (win->buttonsMask == 0 && GetCapture() == hwnd) {
            ReleaseCapture();
        }
        return 0;
    }
    case WM_CAPTURECHANGED:
    case WM_CANCELMODE: {
        if (win->tbPressedBtn != TaskWindow::TitleBarBtn::None) {
            win->tbPressedBtn = TaskWindow::TitleBarBtn::None;
            InvalidateTitlebar(hwnd, *win);
        }
        cancelActiveTouches();
        if (!win->rawCaptureActive && win->buttonsMask != 0) {
            const uint32_t held = win->buttonsMask;
            if (isKeyguardWin) {
                win->buttonsMask = 0;
                if (held & 1u) {
                    dispatchKeyguardPtr(3, 0, false);
                }
                return DefWindowProcW(hwnd, msg, wParam, lParam);
            }
            POINT pt{};
            GetCursorPos(&pt);
            const LPARAM screenLp = MAKELPARAM(pt.x, pt.y);
            float x = 0.0f, y = 0.0f;
            mapPoint(screenLp, true, x, y);
            if (held & 1u) {
                win->buttonsMask &= ~1u;
                dispatchMouse(1, x, y, 1, 0.0f, 0.0f);
            }
            if (held & 2u) {
                win->buttonsMask &= ~2u;
                dispatchMouse(1, x, y, 2, 0.0f, 0.0f);
            }
            if (held & 4u) {
                win->buttonsMask &= ~4u;
                dispatchMouse(1, x, y, 3, 0.0f, 0.0f);
            }
        }
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
    case WM_MOUSEMOVE: {
        if (isTouchPromotedMouse()) {
            return 0;
        }
        if (win->rawCaptureActive) {
            return 0; // handled directly by zero-acceleration WM_INPUT relative deltas
        }
        if (hasCustomTb && win->buttonsMask == 0) {
            const POINT mvPt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            if (mvPt.y < customTbH || win->tbPressedBtn == TaskWindow::TitleBarBtn::Back ||
                win->tbPressedBtn == TaskWindow::TitleBarBtn::Lock) {
                if (!win->mouseTracked) {
                    TRACKMOUSEEVENT tme{};
                    tme.cbSize = sizeof(tme);
                    tme.dwFlags = TME_LEAVE;
                    tme.hwndTrack = hwnd;
                    if (TrackMouseEvent(&tme)) {
                        win->mouseTracked = true;
                    }
                }
                RECT cRc{};
                GetClientRect(hwnd, &cRc);
                const UINT dpi = win->lastDpi > 0 ? win->lastDpi : GetDpiForWindowCompat(hwnd);
                const auto hit = HitTestTitleBarButton(mvPt.x, mvPt.y, cRc.right - cRc.left, customTbH, dpi);
                const auto newHover = (hit == TaskWindow::TitleBarBtn::Back || hit == TaskWindow::TitleBarBtn::Lock)
                    ? hit : TaskWindow::TitleBarBtn::None;
                if (win->tbHoveredBtn != newHover) {
                    win->tbHoveredBtn = newHover;
                    InvalidateTitlebar(hwnd, *win);
                }
                if (win->hoverActive) {
                    KillTimer(hwnd, kTimerWheelHoverRefresh);
                    win->wheelHoverFollowup = false;
                    dispatchHoverPark();
                }
                return 0;
            }
            if (win->tbHoveredBtn != TaskWindow::TitleBarBtn::None) {
                win->tbHoveredBtn = TaskWindow::TitleBarBtn::None;
                InvalidateTitlebar(hwnd, *win);
            }
        }
        if (isKeyguardWin) {
            if ((win->buttonsMask & 1u) != 0) {
                const int64_t nowQpc = NowQpc();
                const int64_t elapsedUs = (qpcFreq_ > 0) ? ((nowQpc - win->lastKgMoveSendQpc) * 1000000LL / qpcFreq_) : 10000LL;
                if (elapsedUs >= 8000) {
                    win->lastKgMoveSendQpc = nowQpc;
                    dispatchKeyguardPtr(2, lParam, false);
                }
            }
            return 0;
        }
        if (!win->mouseTracked) {
            TRACKMOUSEEVENT tme{};
            tme.cbSize = sizeof(tme);
            tme.dwFlags = TME_LEAVE;
            tme.hwndTrack = hwnd;
            if (TrackMouseEvent(&tme)) {
                win->mouseTracked = true;
            }
        }
        if (win->wheelHoverFollowup) {
            KillTimer(hwnd, kTimerWheelHoverRefresh);
            win->wheelHoverFollowup = false;
        }
        const int64_t nowQpc = NowQpc();
        if (win->buttonsMask == 0) {
            // Microsecond QPC pacing (250Hz = 4000us) replacing 15.6ms GetTickCount64 quantization!
            const int64_t elapsedUs = (qpcFreq_ > 0) ? ((nowQpc - win->lastHoverSendQpc) * 1000000LL / qpcFreq_) : 10000LL;
            if (elapsedUs < 4000) {
                return 0;
            }
            win->lastHoverSendQpc = nowQpc;
        }
        float x = 0.0f, y = 0.0f;
        mapPoint(lParam, false, x, y);
        // Click-stability micro-jitter deadzone: suppress tiny <4px hand tremors within 180ms of
        // Left-button press so quick clicks on small icons (e.g. Back arrow) never degrade into drags.
        if (win->buttonsMask == 1u && !win->leftDragUnlocked) {
            const float dx = x - win->leftDownX;
            const float dy = y - win->leftDownY;
            const int64_t heldMs = (qpcFreq_ > 0) ? ((nowQpc - win->lastLeftDownQpc) * 1000LL / qpcFreq_) : 200LL;
            if ((dx * dx + dy * dy) < 16.0f && heldMs < 180LL) {
                return 0;
            }
            win->leftDragUnlocked = true;
        }
        if (win->buttonsMask == 0) {
            win->hoverActive = true;
            win->lastHoverX = x;
            win->lastHoverY = y;
        }
        dispatchMouse(win->buttonsMask != 0 ? 2u : 3u, x, y, 0, 0.0f, 0.0f);
        return 0;
    }
    case WM_MOUSELEAVE: {
        win->mouseTracked = false;
        if (hasCustomTb && (win->tbHoveredBtn == TaskWindow::TitleBarBtn::Back ||
                            win->tbHoveredBtn == TaskWindow::TitleBarBtn::Lock)) {
            win->tbHoveredBtn = TaskWindow::TitleBarBtn::None;
            InvalidateTitlebar(hwnd, *win);
        }
        KillTimer(hwnd, kTimerWheelHoverRefresh);
        win->wheelHoverFollowup = false;
        if (!win->rawCaptureActive && win->buttonsMask == 0 && win->hoverActive) {
            dispatchHoverPark();
        }
        return 0;
    }
    case WM_NCMOUSEMOVE: {
        if (!win->rawCaptureActive && win->buttonsMask == 0 && win->hoverActive) {
            KillTimer(hwnd, kTimerWheelHoverRefresh);
            win->wheelHoverFollowup = false;
            dispatchHoverPark();
        }
        if (hasCustomTb) {
            if (!win->ncMouseTracked) {
                TRACKMOUSEEVENT tme{};
                tme.cbSize = sizeof(tme);
                tme.dwFlags = TME_LEAVE | TME_NONCLIENT;
                tme.hwndTrack = hwnd;
                if (TrackMouseEvent(&tme)) {
                    win->ncMouseTracked = true;
                }
            }
            const auto newHover = (wParam == HTMINBUTTON) ? TaskWindow::TitleBarBtn::Min
                                : (wParam == HTMAXBUTTON) ? TaskWindow::TitleBarBtn::Max
                                : (wParam == HTCLOSE)     ? TaskWindow::TitleBarBtn::Close
                                                          : TaskWindow::TitleBarBtn::None;
            if (win->tbHoveredBtn != newHover) {
                win->tbHoveredBtn = newHover;
                InvalidateTitlebar(hwnd, *win);
            }
            if (newHover != TaskWindow::TitleBarBtn::None) {
                return 0;
            }
        }
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
    case WM_XBUTTONDOWN:
    case WM_XBUTTONUP: {
        if (win->rawCaptureActive) {
            return TRUE; // handled via RawInput
        }
        const bool down = (msg == WM_XBUTTONDOWN);
        if (down) {
            SetFocus(hwnd);
        }
        const WORD xbtn = GET_XBUTTON_WPARAM(wParam);
        const uint32_t vk = (xbtn == XBUTTON1) ? static_cast<uint32_t>(VK_BROWSER_BACK)
                          : (xbtn == XBUTTON2) ? static_cast<uint32_t>(VK_BROWSER_FORWARD)
                                               : 0u;
        if (vk != 0u) {
            decltype(DisplayCallbacks::onKey) keyCb;
            {
                std::lock_guard lock(callbackMutex_);
                keyCb = callbacks_.onKey;
            }
            if (keyCb) {
                keyCb(win->taskId, vk, down, 0u);
            }
        }
        return TRUE;
    }
    case WM_MOUSEWHEEL: {
        float x = 0.0f, y = 0.0f;
        mapPoint(lParam, true, x, y);
        const SHORT rawDelta = GET_WHEEL_DELTA_WPARAM(wParam);
        const bool shiftDown = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
        if (shiftDown) {
            // Matches WsaClient 0x14016d2a5: Shift+wheel scrolls horizontally with negated delta.
            const float hDelta = static_cast<float>(-rawDelta) / 120.0f;
            dispatchMouse(4, x, y, 0, 0.0f, hDelta);
        } else {
            const float vDelta = static_cast<float>(rawDelta) / 120.0f;
            dispatchMouse(4, x, y, 0, vDelta, 0.0f);
        }
        // Schedule hover hit-test refresh after Android scrolls items away from the stationary cursor,
        // so hover highlight boxes never stay stuck in place while scrolling.
        if (!win->rawCaptureActive && win->buttonsMask == 0) {
            win->wheelHoverFollowup = true;
            SetTimer(hwnd, kTimerWheelHoverRefresh, 40, nullptr);
        }
        return 0;
    }
    case WM_MOUSEHWHEEL: {
        float x = 0.0f, y = 0.0f;
        mapPoint(lParam, true, x, y);
        const float hDelta = static_cast<float>(GET_WHEEL_DELTA_WPARAM(wParam)) / 120.0f;
        dispatchMouse(4, x, y, 0, 0.0f, hDelta);
        if (!win->rawCaptureActive && win->buttonsMask == 0) {
            win->wheelHoverFollowup = true;
            SetTimer(hwnd, kTimerWheelHoverRefresh, 40, nullptr);
        }
        return 0;
    }
    case WM_IME_SETCONTEXT: {
        // Hide legacy IMM32 floating white composition box so inline TSF/IMM32 text renders
        // directly inside the Android input field while keeping the native Win11 candidate bar!
        if (!isKeyguardWin) {
            lParam &= ~ISC_SHOWUICOMPOSITIONWINDOW;
        }
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
    case WM_IME_STARTCOMPOSITION: {
        win->imeComposing = true;
        ApplyImeWindowPosition(hwnd, win);
        if (win->tsfCtx && win->tsfCtx->store && win->tsfCtx->store->IsInComposition()) {
            return 0;
        }
        decltype(DisplayCallbacks::onImeCompositionState) cb;
        {
            std::lock_guard lock(callbackMutex_);
            cb = callbacks_.onImeCompositionState;
        }
        if (cb) {
            cb(true);
        }
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
    case WM_IME_COMPOSITION: {
        ApplyImeWindowPosition(hwnd, win);
        const bool tsfOwnsComp = (win->tsfCtx && win->tsfCtx->store &&
            (win->tsfCtx->store->IsInComposition() ||
             (GetTickCount64() - win->tsfCtx->store->LastCommitTickMs()) < 80ULL));
        if (tsfOwnsComp) {
            return 0;
        }
        if ((lParam & GCS_RESULTSTR) != 0) {
            HIMC hImc = ImmGetContext(hwnd);
            if (hImc) {
                const LONG byteLen = ImmGetCompositionStringW(hImc, GCS_RESULTSTR, nullptr, 0);
                if (byteLen > 0) {
                    std::wstring committed(static_cast<size_t>(byteLen) / sizeof(wchar_t), L'\0');
                    const LONG got = ImmGetCompositionStringW(hImc, GCS_RESULTSTR, committed.data(), static_cast<DWORD>(byteLen));
                    if (got > 0) {
                        committed.resize(static_cast<size_t>(got) / sizeof(wchar_t));
                        if (isKeyguardWin) {
                            for (wchar_t ch : committed) {
                                if (ch >= 0x20 && ch != 0x7F) {
                                    dispatchKeyguardKey(0u, static_cast<uint32_t>(ch));
                                }
                            }
                        } else {
                            decltype(DisplayCallbacks::onImeCommitText) cb;
                            {
                                std::lock_guard lock(callbackMutex_);
                                cb = callbacks_.onImeCommitText;
                            }
                            if (cb && !committed.empty()) {
                                cb(committed);
                            }
                        }
                    }
                }
                ImmReleaseContext(hwnd, hImc);
            }
            if ((lParam & GCS_COMPSTR) == 0) {
                win->imeComposing = false;
                return 0;
            }
        }
        if (!isKeyguardWin && (lParam & GCS_COMPSTR) != 0) {
            HIMC hImc = ImmGetContext(hwnd);
            if (hImc) {
                const LONG byteLen = ImmGetCompositionStringW(hImc, GCS_COMPSTR, nullptr, 0);
                std::wstring compStr;
                if (byteLen > 0) {
                    compStr.resize(static_cast<size_t>(byteLen) / sizeof(wchar_t));
                    const LONG got = ImmGetCompositionStringW(hImc, GCS_COMPSTR, compStr.data(), static_cast<DWORD>(byteLen));
                    if (got > 0) {
                        compStr.resize(static_cast<size_t>(got) / sizeof(wchar_t));
                    } else {
                        compStr.clear();
                    }
                }
                const LONG cursorPos = ImmGetCompositionStringW(hImc, GCS_CURSORPOS, nullptr, 0);
                ImmReleaseContext(hwnd, hImc);
                decltype(DisplayCallbacks::onImeComposingText) cb;
                {
                    std::lock_guard lock(callbackMutex_);
                    cb = callbacks_.onImeComposingText;
                }
                if (cb) {
                    cb(compStr, cursorPos >= 0 ? static_cast<int32_t>(cursorPos) : static_cast<int32_t>(compStr.size()));
                }
            }
            return 0;
        }
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
    case WM_IME_ENDCOMPOSITION: {
        win->imeComposing = false;
        if (win->tsfCtx && win->tsfCtx->store &&
            (GetTickCount64() - win->tsfCtx->store->LastCommitTickMs()) < 80ULL) {
            return 0;
        }
        if (!isKeyguardWin) {
            decltype(DisplayCallbacks::onImeComposingText) compCb;
            {
                std::lock_guard lock(callbackMutex_);
                compCb = callbacks_.onImeComposingText;
            }
            if (compCb) {
                compCb(L"", 0);
            }
        }
        decltype(DisplayCallbacks::onImeCompositionState) cb;
        {
            std::lock_guard lock(callbackMutex_);
            cb = callbacks_.onImeCompositionState;
        }
        if (cb) {
            cb(false);
        }
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
    case WM_IME_NOTIFY: {
        if (wParam == IMN_OPENCANDIDATE || wParam == IMN_CHANGECANDIDATE || wParam == IMN_SETOPENSTATUS) {
            ApplyImeWindowPosition(hwnd, win);
        }
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
    case WM_CHAR: {
        const wchar_t ch = static_cast<wchar_t>(wParam);
        if (isKeyguardWin) {
            if (ch >= 0x20 && ch != 0x7F) {
                dispatchKeyguardKey(0u, static_cast<uint32_t>(ch));
            }
            return 0;
        }
        // Forward non-ASCII Unicode characters (e.g. full-width Chinese punctuation typed directly
        // without an IME composition window) via TSF commit text, deduplicated against recent TSF commits.
        const bool tsfRecentlyCommitted = (win->tsfCtx && win->tsfCtx->store &&
            (GetTickCount64() - win->tsfCtx->store->LastCommitTickMs()) < 80ULL);
        if (ch >= 0x80 && !win->imeComposing && !tsfRecentlyCommitted) {
            decltype(DisplayCallbacks::onImeCommitText) cb;
            {
                std::lock_guard lock(callbackMutex_);
                cb = callbacks_.onImeCommitText;
            }
            if (cb) {
                cb(std::wstring(1, ch));
            }
        }
        return 0;
    }
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN: {
        // Preserve native Windows Alt+F4 (close window) and Alt+Space (system menu) shortcuts!
        if (msg == WM_SYSKEYDOWN && ((lParam & (1 << 29)) != 0) &&
            (wParam == VK_F4 || wParam == VK_SPACE)) {
            return DefWindowProcW(hwnd, msg, wParam, lParam);
        }
        // Ctrl+Alt+M toggles Raw Relative Mouse FPS Capture Mode; Esc releases capture.
        if (wParam == 'M' && (GetKeyState(VK_CONTROL) & 0x8000) && (GetKeyState(VK_MENU) & 0x8000)) {
            if ((lParam & 0x40000000) == 0) {
                SetRawMouseCapture(hwnd, win, !win->rawCaptureActive);
            }
            return 0;
        }
        if (wParam == VK_ESCAPE && win->rawCaptureActive) {
            SetRawMouseCapture(hwnd, win, false);
            return 0;
        }
        if (wParam == VK_PROCESSKEY) {
            return DefWindowProcW(hwnd, msg, wParam, lParam);
        }
        if (win->imeComposing) {
            // If a real non-VK_PROCESSKEY control key (Backspace/Delete/Enter/Arrows/Esc/Tab)
            // reached WM_KEYDOWN, Windows IME did NOT consume it -> clear stale flag and forward!
            if (wParam == VK_BACK || wParam == VK_DELETE || wParam == VK_RETURN ||
                wParam == VK_ESCAPE || wParam == VK_TAB ||
                (wParam >= VK_LEFT && wParam <= VK_DOWN)) {
                win->imeComposing = false;
            } else {
                return DefWindowProcW(hwnd, msg, wParam, lParam);
            }
        }
        if (isKeyguardWin) {
            if (wParam == VK_BACK || wParam == VK_RETURN) {
                dispatchKeyguardKey(static_cast<uint32_t>(wParam), 0u);
            }
            return 0;
        }
        decltype(DisplayCallbacks::onKey) cb;
        {
            std::lock_guard lock(callbackMutex_);
            cb = callbacks_.onKey;
        }
        if (cb) {
            uint32_t outVk = static_cast<uint32_t>(wParam);
            uint32_t outScan = static_cast<uint32_t>((lParam >> 16) & 0xFF);
            // Windows only emits VK_NUMPAD0..9 / VK_DECIMAL when NumLock is ON.
            // Linux /dev/uinput starts with guest NumLock OFF, so Android would turn KEY_KP0..9 into nav arrows;
            // normalize Numpad digits & punctuation to main-row VKs + scancodes so Numpad works in every Android field!
            if (outVk >= VK_NUMPAD0 && outVk <= VK_NUMPAD9) {
                static constexpr uint32_t kDigitScans[10] = { 0x0B, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0A };
                const uint32_t d = outVk - VK_NUMPAD0;
                outVk = static_cast<uint32_t>('0') + d;
                outScan = kDigitScans[d];
            } else if (outVk == VK_DECIMAL) {
                outVk = VK_OEM_PERIOD;
                outScan = 0x34u;
            } else if (outVk == VK_SUBTRACT) {
                outVk = VK_OEM_MINUS;
                outScan = 0x0Cu;
            } else if (outVk == VK_DIVIDE) {
                outVk = VK_OEM_2;
                outScan = 0x35u;
            }
            win->pressedKeys[outVk] = outScan;
            cb(win->taskId, outVk, true, outScan);
        }
        return 0;
    }
    case WM_KEYUP:
    case WM_SYSKEYUP: {
        if (wParam == VK_PROCESSKEY) {
            return DefWindowProcW(hwnd, msg, wParam, lParam);
        }
        if (win->imeComposing) {
            // If a real non-VK_PROCESSKEY control key (Backspace/Delete/Enter/Arrows/Esc/Tab)
            // reached WM_KEYDOWN, Windows IME did NOT consume it -> clear stale flag and forward!
            if (wParam == VK_BACK || wParam == VK_DELETE || wParam == VK_RETURN ||
                wParam == VK_ESCAPE || wParam == VK_TAB ||
                (wParam >= VK_LEFT && wParam <= VK_DOWN)) {
                win->imeComposing = false;
            } else {
                return DefWindowProcW(hwnd, msg, wParam, lParam);
            }
        }
        if (isKeyguardWin) {
            return 0;
        }
        decltype(DisplayCallbacks::onKey) cb;
        {
            std::lock_guard lock(callbackMutex_);
            cb = callbacks_.onKey;
        }
        if (cb) {
            uint32_t outVk = static_cast<uint32_t>(wParam);
            uint32_t outScan = static_cast<uint32_t>((lParam >> 16) & 0xFF);
            if (outVk >= VK_NUMPAD0 && outVk <= VK_NUMPAD9) {
                static constexpr uint32_t kDigitScans[10] = { 0x0B, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0A };
                const uint32_t d = outVk - VK_NUMPAD0;
                outVk = static_cast<uint32_t>('0') + d;
                outScan = kDigitScans[d];
            } else if (outVk == VK_DECIMAL) {
                outVk = VK_OEM_PERIOD;
                outScan = 0x34u;
            } else if (outVk == VK_SUBTRACT) {
                outVk = VK_OEM_MINUS;
                outScan = 0x0Cu;
            } else if (outVk == VK_DIVIDE) {
                outVk = VK_OEM_2;
                outScan = 0x35u;
            }
            win->pressedKeys.erase(outVk);
            cb(win->taskId, outVk, false, outScan);
        }
        return 0;
    }
    case WM_SETFOCUS: {
        if (win->tsfCtx) {
            tsfMgr_.FocusWindow(win->tsfCtx);
        }
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
    case WM_ACTIVATE: {
        const bool active = (LOWORD(wParam) != WA_INACTIVE);
        win->windowActive = active;
        if (active && win->tsfCtx) {
            tsfMgr_.FocusWindow(win->tsfCtx);
        }
        if (!win->minimized.load(std::memory_order_acquire)) {
            SyncTitlebarLockButton(win, true);
        }
        if (!active && win->rawCaptureActive) {
            SetRawMouseCapture(hwnd, win, false);
        }
        if (!active && !win->pressedKeys.empty()) {
            // Release all held keyboard keys when focus leaves the Android window (prevents Alt+Tab stuck keys).
            decltype(DisplayCallbacks::onKey) keyCb;
            {
                std::lock_guard lock(callbackMutex_);
                keyCb = callbacks_.onKey;
            }
            if (keyCb) {
                for (const auto& kv : win->pressedKeys) {
                    keyCb(win->taskId, kv.first, false, kv.second);
                }
            }
            win->pressedKeys.clear();
        }
        if (!active && !win->rawCaptureActive && win->buttonsMask == 0 && win->hoverActive) {
            KillTimer(hwnd, kTimerWheelHoverRefresh);
            win->wheelHoverFollowup = false;
            dispatchHoverPark();
        }
        if (!active) {
            if (win->minimized.load(std::memory_order_acquire)) {
                return DefWindowProcW(hwnd, msg, wParam, lParam);
            }
            // Independent Focus Mode (FixedFocusModeEnabled): Windows & Android maintain independent
            // focus so Android apps/games never lose focus or auto-pause when user clicks a Windows app!
            if (fixedFocusMode_.load(std::memory_order_acquire)) {
                return DefWindowProcW(hwnd, msg, wParam, lParam);
            }
            // If switching directly to another OpenWSA task window, don't send ClearFocusedWindow
            // (avoids unnecessary PlaceholderActivity focus steal + occlusion flicker).
            HWND other = reinterpret_cast<HWND>(lParam);
            if (other && hwndMap_.find(other) != hwndMap_.end()) {
                return DefWindowProcW(hwnd, msg, wParam, lParam);
            }
        }
        decltype(DisplayCallbacks::onFocus) cb;
        {
            std::lock_guard lock(callbackMutex_);
            cb = callbacks_.onFocus;
        }
        if (cb) {
            cb(win->taskId, active);
        }
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
    case WM_GETMINMAXINFO: {
        auto* mmi = reinterpret_cast<MINMAXINFO*>(lParam);
        if (mmi) {
            const UINT dpi = GetDpiForWindowCompat(hwnd);
            const int minBaseW = isKeyguardWin ? 260 : 360;
            const int minBaseH = isKeyguardWin ? 300 : 360;
            RECT minRc{0, 0, MulDiv(minBaseW, static_cast<int>(dpi), 96), MulDiv(minBaseH, static_cast<int>(dpi), 96)};
            AdjustRectForDpiCompat(minRc, WS_OVERLAPPEDWINDOW, 0, dpi);
            mmi->ptMinTrackSize.x = minRc.right - minRc.left;
            mmi->ptMinTrackSize.y = minRc.bottom - minRc.top;

            if (hasCustomTb) {
                HMONITOR hMon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
                MONITORINFO mi{};
                mi.cbSize = sizeof(mi);
                if (hMon && GetMonitorInfoW(hMon, &mi)) {
                    const int frameX = GetSystemMetricsForDpi(SM_CXFRAME, dpi) + GetSystemMetricsForDpi(SM_CXPADDEDBORDER, dpi);
                    const int frameY = GetSystemMetricsForDpi(SM_CYFRAME, dpi) + GetSystemMetricsForDpi(SM_CXPADDEDBORDER, dpi);
                    RECT work = mi.rcWork;
                    // If taskbar is auto-hidden (rcWork == rcMonitor), leave 1px at bottom (standard
                    // Chromium/Edge pattern) so hovering bottom edge still reveals the taskbar and DWM
                    // never misclassifies the maximized window as exclusive fullscreen!
                    if (work.left == mi.rcMonitor.left && work.top == mi.rcMonitor.top &&
                        work.right == mi.rcMonitor.right && work.bottom == mi.rcMonitor.bottom) {
                        work.bottom -= 1;
                    }
                    mmi->ptMaxPosition.x = (work.left - mi.rcMonitor.left) - frameX;
                    mmi->ptMaxPosition.y = (work.top - mi.rcMonitor.top) - frameY;
                    mmi->ptMaxSize.x = (work.right - work.left) + frameX * 2;
                    mmi->ptMaxSize.y = (work.bottom - work.top) + frameY * 2;
                }
            }
        }
        return 0;
    }
    case WM_ENTERSIZEMOVE:
        win->resizing = true;
        win->liveDragPendingW = 0;
        win->liveDragPendingH = 0;
        win->lastLiveResizeSendTick = 0;
        win->resizeGateActive.store(false, std::memory_order_release);
        return 0;

    case WM_EXITSIZEMOVE: {
        win->resizing = false;
        KillTimer(hwnd, kTimerLiveDragResize);
        win->liveDragPendingW = 0;
        win->liveDragPendingH = 0;
        const bool inMorphOrReveal =
            win->pendingSplashMorph.load(std::memory_order_acquire) ||
            win->revealActive.load(std::memory_order_acquire) ||
            (kgHandoffMorphActive_ && kgHandoffWin_.get() == win.get());
        if (isKeyguardWin || inMorphOrReveal) {
            return 0;
        }
        RECT rc{};
        if (GetAndroidContentRect(hwnd, *win, rc)) {
            const int32_t cw = rc.right - rc.left;
            const int32_t ch = rc.bottom - rc.top;
            if (cw >= 160 && ch >= 120) {
                UpdateVisualScaleLocked(*win);
                // Commit exact final Freeform dimensions (zero display hotplug, instant <4ms).
                SendResizeForWindow(win, cw, ch, false);
            }
        }
        SaveTaskWindowBounds(hwnd, *win);
        InvalidateTitlebar(hwnd, *win);
        return 0;
    }
    case WM_SETTEXT:
    case WM_SETICON: {
        if (hasCustomTb) {
            const LRESULT res = DefWindowProcW(hwnd, msg, wParam, lParam);
            InvalidateTitlebar(hwnd, *win);
            return res;
        }
        // Keyguard fallback: ScopedRedrawLock to suppress legacy non-client caption redraw.
        const LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
        const bool wasVisible = (style & WS_VISIBLE) != 0;
        if (wasVisible) {
            SetWindowLongPtrW(hwnd, GWL_STYLE, style & ~WS_VISIBLE);
        }
        const LRESULT res = DefWindowProcW(hwnd, msg, wParam, lParam);
        if (wasVisible) {
            SetWindowLongPtrW(hwnd, GWL_STYLE, style);
        }
        return res;
    }
    case WM_THEMECHANGED:
    case WM_DWMCOMPOSITIONCHANGED: {
        const LRESULT res = DefWindowProcW(hwnd, msg, wParam, lParam);
        if (!hasCustomTb) {
            ApplyHideNativeCaptionAndIcon(hwnd);
        }
        InvalidateTitlebar(hwnd, *win);
        return res;
    }
    case WM_SYSCOMMAND: {
        const WPARAM sc = (wParam & 0xFFF0);
        if (sc == SC_MINIMIZE) {
            const int64_t tMin0 = NowQpc();
            win->minimized.store(true, std::memory_order_release);
            const LRESULT res = DefWindowProcW(hwnd, msg, wParam, lParam);
            const uint64_t minUs = qpcFreq_ > 0
                ? static_cast<uint64_t>((NowQpc() - tMin0) * 1000000LL / qpcFreq_)
                : 0ULL;
            LogClientMessage(L"DisplayHost: SC_MINIMIZE task=%d defProcUs=%llu",
                win->taskId, static_cast<unsigned long long>(minUs));
            return res;
        } else if (sc == SC_RESTORE) {
            win->minimized.store(false, std::memory_order_release);
        }
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
    case WM_MOVE:
    case WM_WINDOWPOSCHANGED:
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    case WM_SHOWWINDOW: {
        const LRESULT r = DefWindowProcW(hwnd, msg, wParam, lParam);
        if (wParam && hasCustomTb) {
            InvalidateTitlebar(hwnd, *win);
        }
        return r;
    }
    case WM_SIZE: {
        if (wParam == SIZE_MINIMIZED) {
            win->minimized.store(true, std::memory_order_release);
            if (!win->bgLocked && !win->packageName.empty()) {
                std::function<void(const std::string&)> minMemFn;
                {
                    std::lock_guard lock(helloMutex_);
                    minMemFn = appUnlockedMinimizeFn_;
                }
                if (minMemFn) {
                    minMemFn(win->packageName);
                }
            }
            if (win->bgLocked) {
                // Locked background keep-alive: keep Win32 window minimized (0 GPU present),
                // but do NOT tell Android to pause/moveTaskToBack so games, downloads, and media
                // stay 100% live and unpaused in the background!
                win->androidMinimized = false;
                LogClientMessage(L"DisplayHost: minimized LOCKED task=%d pkg='%hs' -> keeping Android activity live",
                    win->taskId, win->packageName.c_str());
                return 0;
            }
            win->androidMinimized = true;
            decltype(DisplayCallbacks::onMinimizeTask) cb;
            {
                std::lock_guard lock(callbackMutex_);
                cb = callbacks_.onMinimizeTask;
            }
            if (cb) {
                cb(win->taskId, true);
            }
            return 0;
        }
        if (win->minimized.exchange(false, std::memory_order_acq_rel)) {
            if (!win->packageName.empty()) {
                std::function<void(const std::string&)> restoreFn;
                {
                    std::lock_guard lock(helloMutex_);
                    restoreFn = appWindowRestoredFn_;
                }
                if (restoreFn) {
                    restoreFn(win->packageName);
                }
            }
            if (win->androidMinimized) {
                win->androidMinimized = false;
                decltype(DisplayCallbacks::onMinimizeTask) cb;
                {
                    std::lock_guard lock(callbackMutex_);
                    cb = callbacks_.onMinimizeTask;
                }
                if (cb) {
                    cb(win->taskId, false);
                }
            }
        }
        const bool inMorphOrReveal =
            win->pendingSplashMorph.load(std::memory_order_acquire) ||
            win->revealActive.load(std::memory_order_acquire) ||
            (kgHandoffMorphActive_ && kgHandoffWin_.get() == win.get());
        if (hasCustomTb) {
            InvalidateTitlebar(hwnd, *win);
        }
        const int32_t newW = static_cast<int32_t>(LOWORD(lParam));
        const int32_t rawH = static_cast<int32_t>(HIWORD(lParam));
        const int32_t newH = (std::max)(0, rawH - customTbH);
        if (newW >= 160 && newH >= 120 && !win->resizing && !isKeyguardWin && !inMorphOrReveal) {
            // Non-drag resize (Maximize / Restore / Win+Arrow Snap):
            // NEVER block the UI thread with ResizeBuffers or stretch the old frame; keep DComp
            // razor-sharp 1:1 while Android immediately reflows into the new bounds (~40-70ms)!
            const bool forceCommit = (wParam == SIZE_MAXIMIZED || wParam == SIZE_RESTORED);
            const uint32_t prevW = win->scWidth.load(std::memory_order_acquire);
            const uint32_t prevH = win->scHeight.load(std::memory_order_acquire);
            const bool bigJump =
                (prevW >= 160 && prevH >= 120) &&
                (std::abs(newW - static_cast<int32_t>(prevW)) > 32 ||
                 std::abs(newH - static_cast<int32_t>(prevH)) > 32);
            if (forceCommit && bigJump) {
                win->resizeGatePrevW.store(prevW, std::memory_order_release);
                win->resizeGatePrevH.store(prevH, std::memory_order_release);
                win->resizeGateTargetW.store(static_cast<uint32_t>(newW), std::memory_order_release);
                win->resizeGateTargetH.store(static_cast<uint32_t>(newH), std::memory_order_release);
                win->resizeGateStartTick.store(GetTickCount64(), std::memory_order_release);
                win->resizeGateActive.store(true, std::memory_order_release);
            }
            UpdateVisualScaleLocked(*win);
            SendResizeForWindow(win, newW, newH, forceCommit);
            if (forceCommit && IsWindowVisible(hwnd)) {
                SaveTaskWindowBounds(hwnd, *win);
            }
        } else if (newW > 0 && newH > 0) {
            // Live 144Hz border dragging: lock-free 1:1 hardware SetClip + 40Hz (25ms) pure
            // Freeform UpdateAndroidWindow reflow (ZERO display hotplug, ZERO ResizeBuffers!).
            UpdateVisualScaleLocked(*win);
            if (win->resizing && !isKeyguardWin && !inMorphOrReveal && newW >= 160 && newH >= 120) {
                win->liveDragPendingW = newW;
                win->liveDragPendingH = newH;
                const uint64_t nowTick = GetTickCount64();
                const bool deltaOk =
                    (std::abs(newW - win->lastSentW) >= 4 || std::abs(newH - win->lastSentH) >= 4);
                if (deltaOk && (win->lastLiveResizeSendTick == 0 || (nowTick - win->lastLiveResizeSendTick) >= 25ULL)) {
                    KillTimer(hwnd, kTimerLiveDragResize);
                    win->lastLiveResizeSendTick = nowTick;
                    SendResizeForWindow(win, newW, newH, false);
                } else if (deltaOk) {
                    SetTimer(hwnd, kTimerLiveDragResize, 25, nullptr);
                }
            }
        }
        return 0;
    }
    case WM_DPICHANGED: {
        const UINT newDpi = HIWORD(wParam);
        const auto* suggested = reinterpret_cast<const RECT*>(lParam);
        win->lastDpi = newDpi;
        win->cachedDpi.store(newDpi, std::memory_order_release);
        if (suggested) {
            SetWindowPos(
                hwnd,
                nullptr,
                suggested->left,
                suggested->top,
                suggested->right - suggested->left,
                suggested->bottom - suggested->top,
                SWP_NOZORDER | SWP_NOACTIVATE);
        }

        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        HMONITOR hMon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
        uint32_t monW = displayWidth_.load(std::memory_order_acquire);
        uint32_t monH = displayHeight_.load(std::memory_order_acquire);
        int32_t workL = 0, workT = 0, workR = static_cast<int32_t>(monW), workB = static_cast<int32_t>(monH);
        if (hMon && GetMonitorInfoW(hMon, &mi)) {
            monW = static_cast<uint32_t>((std::max)(static_cast<LONG>(640), mi.rcMonitor.right - mi.rcMonitor.left));
            monH = static_cast<uint32_t>((std::max)(static_cast<LONG>(480), mi.rcMonitor.bottom - mi.rcMonitor.top));
            workL = mi.rcWork.left - mi.rcMonitor.left;
            workT = mi.rcWork.top - mi.rcMonitor.top;
            workR = mi.rcWork.right - mi.rcMonitor.left;
            workB = mi.rcWork.bottom - mi.rcMonitor.top;
        }
        SetDisplayBounds(monW, monH);
        const uint32_t androidDpi = WindowsDpiToAndroidDensity(newDpi);

        LogClientMessage(
            L"DisplayHost: WM_DPICHANGED task=%d winDpi=%u -> androidDpi=%u mon=%ux%u",
            win->taskId, newDpi, androidDpi, monW, monH);

        decltype(DisplayCallbacks::onDpiChanged) dpiCb;
        {
            std::lock_guard lock(callbackMutex_);
            dpiCb = callbacks_.onDpiChanged;
        }
        if (dpiCb) {
            dpiCb(monW, monH, androidDpi, workL, workT, workR, workB);
        }

        const bool inMorphOrReveal =
            win->pendingSplashMorph.load(std::memory_order_acquire) ||
            win->revealActive.load(std::memory_order_acquire) ||
            (kgHandoffMorphActive_ && kgHandoffWin_.get() == win.get());
        RECT rc{};
        if (!inMorphOrReveal && GetAndroidContentRect(hwnd, *win, rc)) {
            win->lastSentW = 0;
            win->lastSentH = 0;
            SendResizeForWindow(win, rc.right - rc.left, rc.bottom - rc.top);
        }
        UpdateVisualScaleLocked(*win);
        InvalidateTitlebar(hwnd, *win);
        return 0;
    }
    case WM_SETTINGCHANGE: {
        const auto* area = reinterpret_cast<const wchar_t*>(lParam);
        if (!area || _wcsicmp(area, L"ImmersiveColorSet") == 0) {
            HandleHostThemeChanged(false);
        }
        return 0;
    }
    case WM_DWMCOLORIZATIONCOLORCHANGED:
        HandleHostThemeChanged(false);
        return 0;
    case WM_CLOSE: {
        const int32_t tid = win->taskId;
        if (!isKeyguardWin) {
            SaveTaskWindowBounds(hwnd, *win);
        }
        // Android task IDs are monotonically increasing and never reused while alive; suppress
        // any stale in-flight Shell UpdateWindow callbacks for this dying taskId for 2 seconds
        // so closing child/system activities (e.g. PlatLogoActivity) NEVER flashes back onto screen!
        if (tid > 2 && qpcFreq_ > 0) {
            userClosedSuppressUntilQpc_[tid] = NowQpc() + qpcFreq_ * 2;
        }
        decltype(DisplayCallbacks::onCloseTask) cb;
        {
            std::lock_guard lock(callbackMutex_);
            cb = callbacks_.onCloseTask;
        }
        ExecuteDestroy(tid);
        if (cb) {
            cb(tid);
        }
        return 0;
    }
    default:
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
}

void DisplayHost::SaveTaskWindowBounds(HWND hwnd, const TaskWindow& win) noexcept {
    if (!hwnd || !IsWindow(hwnd) || !IsWindowVisible(hwnd)) {
        return;
    }
    if (!openwsa::common::IsPersistableAppPackage(win.packageName)) {
        return;
    }
    if (win.pendingSplashMorph.load(std::memory_order_acquire) ||
        win.revealActive.load(std::memory_order_acquire) ||
        (kgHandoffMorphActive_ && kgHandoffWin_.get() == &win)) {
        return;
    }
    WINDOWPLACEMENT wp{};
    wp.length = sizeof(wp);
    if (!GetWindowPlacement(hwnd, &wp)) {
        return;
    }
    const UINT dpi = GetDpiForWindowCompat(hwnd);
    RECT frameDelta{0, 0, 0, 0};
    AdjustRectForDpiCompat(frameDelta, WS_OVERLAPPEDWINDOW, 0, dpi);
    const int frameW = frameDelta.right - frameDelta.left;
    const int frameH = frameDelta.bottom - frameDelta.top;
    const int normOuterW = wp.rcNormalPosition.right - wp.rcNormalPosition.left;
    const int normOuterH = wp.rcNormalPosition.bottom - wp.rcNormalPosition.top;
    const int normClientW = normOuterW - frameW;
    const int normClientH = normOuterH - frameH;
    if (normClientW < 320 || normClientH < 240) {
        return;
    }

    // Convert GetWindowPlacement workspace coordinates back to screen coordinates
    int screenX = wp.rcNormalPosition.left;
    int screenY = wp.rcNormalPosition.top;
    HMONITOR hMon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (hMon && GetMonitorInfoW(hMon, &mi)) {
        screenX += (mi.rcWork.left - mi.rcMonitor.left);
        screenY += (mi.rcWork.top - mi.rcMonitor.top);
    }

    openwsa::common::SavedAppWindowBounds saved{};
    saved.x = screenX;
    saved.y = screenY;
    saved.clientW = normClientW;
    saved.clientH = normClientH;
    saved.hasPos = true;
    saved.maximized = (wp.showCmd == SW_SHOWMAXIMIZED) || (IsZoomed(hwnd) != FALSE);
    openwsa::common::SaveAppWindowBounds(win.packageName, saved);
}

bool DisplayHost::EnsureSwapChainLocked(TaskWindow& win, uint32_t width, uint32_t height, DXGI_FORMAT format) noexcept {
    if (!device_ || !win.hwnd || width == 0 || height == 0) {
        return false;
    }
    const DXGI_FORMAT targetFmt = NormalizeSwapChainFormat(format);
    const uint32_t monW = (std::max)(640u, displayWidth_.load(std::memory_order_acquire));
    const uint32_t monH = (std::max)(480u, displayHeight_.load(std::memory_order_acquire));
    const uint32_t targetAllocW = (std::max)(monW, width);
    const uint32_t targetAllocH = (std::max)(monH, height);

    if (win.swapChain) {
        // Zero-ResizeBuffers Fast Path (DirectComposition):
        // SwapChain is allocated at full monitor ceiling (e.g. 1920x1080) and hardware-clipped
        // via IDCompositionVisual::SetClip(0, 0, min(cw, scW), min(ch, scH)) -> 0ms stalls on resize!
        const bool dcompFits = (win.dcompVisual != nullptr) &&
            (width <= win.allocatedScW && height <= win.allocatedScH && win.scFormat == targetFmt);
        const bool exactMatch = (win.allocatedScW == width && win.allocatedScH == height && win.scFormat == targetFmt);
        if (dcompFits || exactMatch) {
            if (win.scWidth.load(std::memory_order_acquire) != width ||
                win.scHeight.load(std::memory_order_acquire) != height) {
                win.scWidth.store(width, std::memory_order_release);
                win.scHeight.store(height, std::memory_order_release);
            }
            return true;
        }
        const uint32_t resizeW = win.dcompVisual ? (std::max)(targetAllocW, win.allocatedScW) : width;
        const uint32_t resizeH = win.dcompVisual ? (std::max)(targetAllocH, win.allocatedScH) : height;
        HRESULT hr = E_FAIL;
        {
            std::lock_guard ctxLock(d3dContextMutex_);
            if (context_) {
                context_->ClearState();
                context_->Flush();
            }
            hr = win.swapChain->ResizeBuffers(2, resizeW, resizeH, targetFmt, win.scFlags);
        }
        if (SUCCEEDED(hr)) {
            win.allocatedScW = resizeW;
            win.allocatedScH = resizeH;
            win.scFormat = targetFmt;
            win.scWidth.store(width, std::memory_order_release);
            win.scHeight.store(height, std::memory_order_release);
            UpdateVisualScaleLocked(win);
            return true;
        }
        NoteDeviceRemovedIfNeeded(hr, L"ResizeBuffers");
        ReleaseSwapChainLocked(win);
        if (deviceLost_.load(std::memory_order_acquire)) {
            return false;
        }
    }

    IDXGIDevice* dxgiDevice = nullptr;
    HRESULT hr = device_->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dxgiDevice));
    if (FAILED(hr) || !dxgiDevice) {
        return false;
    }

    IDXGIAdapter* adapter = nullptr;
    hr = dxgiDevice->GetAdapter(&adapter);
    if (FAILED(hr) || !adapter) {
        dxgiDevice->Release();
        return false;
    }

    IDXGIFactory2* factory = nullptr;
    hr = adapter->GetParent(__uuidof(IDXGIFactory2), reinterpret_cast<void**>(&factory));
    adapter->Release();
    if (FAILED(hr) || !factory) {
        dxgiDevice->Release();
        return false;
    }

    // Prefer DirectComposition (CreateSwapChainForComposition + IDCompositionVisual) over raw
    // CreateSwapChainForHwnd: DWM animates the IDCompositionVisual directly inside the scene graph,
    // eliminating the Windows 11 Hardware MPO-plane detach flash when minimizing over an empty desktop!
    BOOL allowTearing = FALSE;
    dxgiTearingSupported_ = false;
    uint32_t flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;

    DXGI_SWAP_CHAIN_DESC1 desc{};
    desc.Width = targetAllocW;
    desc.Height = targetAllocH;
    desc.Format = targetFmt;
    desc.SampleDesc.Count = 1;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = 2;
    desc.Scaling = DXGI_SCALING_STRETCH;
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    desc.Flags = flags;

    bool usingDComp = false;
    {
        std::lock_guard dlock(dcompMutex_);
        if (!dcompDevice_) {
            DCompositionCreateDevice(dxgiDevice, __uuidof(IDCompositionDevice), reinterpret_cast<void**>(&dcompDevice_));
        }
        if (dcompDevice_) {
            hr = factory->CreateSwapChainForComposition(device_, &desc, nullptr, &win.swapChain);
            if (FAILED(hr) || !win.swapChain) {
                flags = 0;
                desc.Flags = 0;
                hr = factory->CreateSwapChainForComposition(device_, &desc, nullptr, &win.swapChain);
            }
            if (SUCCEEDED(hr) && win.swapChain) {
                if (SUCCEEDED(dcompDevice_->CreateTargetForHwnd(win.hwnd, TRUE, &win.dcompTarget)) &&
                    SUCCEEDED(dcompDevice_->CreateVisual(&win.dcompVisual)) &&
                    SUCCEEDED(dcompDevice_->CreateScaleTransform(&win.dcompScale)) &&
                    SUCCEEDED(win.dcompVisual->SetContent(win.swapChain)) &&
                    SUCCEEDED(win.dcompVisual->SetTransform(win.dcompScale))) {
                    // Keep the visual in DWM's smooth Composed Flip scene graph (opacity=0.999f < 1.0f
                    // disqualifies Hardware DirectFlip/MPO promotion over an empty desktop while remaining
                    // 100% visually identical on 8-bit displays and preserving RGBX alpha=0 opacity!).
                    // Eliminates the ~150-250ms Windows 11 MPO-exit stall when clicking Minimize over empty desktop!
                    if (SUCCEEDED(dcompDevice_->CreateEffectGroup(&win.dcompEffect)) && win.dcompEffect) {
                        win.dcompEffect->SetOpacity(0.999f);
                        win.dcompVisual->SetEffect(win.dcompEffect);
                    }
                    if (SUCCEEDED(win.dcompTarget->SetRoot(win.dcompVisual)) &&
                        SUCCEEDED(dcompDevice_->Commit())) {
                        usingDComp = true;
                    }
                }
                if (!usingDComp) {
                    if (win.dcompTarget) { win.dcompTarget->SetRoot(nullptr); win.dcompTarget->Release(); win.dcompTarget = nullptr; }
                    if (win.dcompVisual) { win.dcompVisual->Release(); win.dcompVisual = nullptr; }
                    if (win.dcompScale) { win.dcompScale->Release(); win.dcompScale = nullptr; }
                    if (win.dcompEffect) { win.dcompEffect->Release(); win.dcompEffect = nullptr; }
                    win.swapChain->Release();
                    win.swapChain = nullptr;
                }
            }
        }
    }
    dxgiDevice->Release();

    if (!usingDComp) {
        flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
        desc.Width = width;
        desc.Height = height;
        desc.Flags = flags;
        hr = factory->CreateSwapChainForHwnd(device_, win.hwnd, &desc, nullptr, nullptr, &win.swapChain);
        if (FAILED(hr) || !win.swapChain) {
            flags = 0;
            desc.Flags = 0;
            desc.BufferCount = 3;
            hr = factory->CreateSwapChainForHwnd(device_, win.hwnd, &desc, nullptr, nullptr, &win.swapChain);
            if (FAILED(hr) || !win.swapChain) {
                desc.Scaling = DXGI_SCALING_NONE;
                hr = factory->CreateSwapChainForHwnd(device_, win.hwnd, &desc, nullptr, nullptr, &win.swapChain);
            }
        }
    }
    factory->MakeWindowAssociation(win.hwnd, DXGI_MWA_NO_ALT_ENTER);
    factory->Release();
    if (FAILED(hr) || !win.swapChain) {
        NoteDeviceRemovedIfNeeded(hr, L"CreateSwapChain");
        LogClientMessage(L"DisplayHost: SwapChain create(task=%d %ux%u fmt=%d) failed hr=0x%08lX",
            win.taskId, width, height, static_cast<int>(targetFmt), static_cast<unsigned long>(hr));
        return false;
    }

    if ((flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT) != 0) {
        IDXGISwapChain2* sc2 = nullptr;
        if (SUCCEEDED(win.swapChain->QueryInterface(__uuidof(IDXGISwapChain2), reinterpret_cast<void**>(&sc2))) && sc2) {
            sc2->SetMaximumFrameLatency(1);
            win.frameLatencyWaitable = sc2->GetFrameLatencyWaitableObject();
            sc2->Release();
        }
    }

    win.scFlags = flags;
    win.allowTearing = (allowTearing != FALSE);
    win.allocatedScW = usingDComp ? targetAllocW : width;
    win.allocatedScH = usingDComp ? targetAllocH : height;
    win.scWidth.store(width, std::memory_order_release);
    win.scHeight.store(height, std::memory_order_release);
    win.scFormat = targetFmt;
    if (usingDComp) {
        UpdateVisualScaleLocked(win);
    }
    LogClientMessage(L"DisplayHost: SwapChain ready task=%d %ux%u (alloc=%ux%u) bufs=%u mode=%ls tearing=%ls waitable=%ls",
        win.taskId, width, height, win.allocatedScW, win.allocatedScH, desc.BufferCount,
        usingDComp ? L"DirectComposition" : L"Hwnd",
        win.allowTearing ? L"ON" : L"OFF",
        win.frameLatencyWaitable ? L"ON(latency=1)" : L"OFF");
    return true;
}

bool DisplayHost::PrecreateSwapChainForRevealLocked(
    TaskWindow& win,
    uint32_t width,
    uint32_t height,
    DXGI_FORMAT format) noexcept {
    if (!device_ || width == 0 || height == 0) {
        return false;
    }
    if (win.swapChain) {
        ReleaseSwapChainLocked(win);
    }
    const DXGI_FORMAT targetFmt = NormalizeSwapChainFormat(format);

    IDXGIDevice* dxgiDevice = nullptr;
    if (FAILED(device_->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dxgiDevice))) || !dxgiDevice) {
        return false;
    }
    IDXGIAdapter* adapter = nullptr;
    HRESULT hr = dxgiDevice->GetAdapter(&adapter);
    if (FAILED(hr) || !adapter) {
        dxgiDevice->Release();
        return false;
    }
    IDXGIFactory2* factory = nullptr;
    hr = adapter->GetParent(__uuidof(IDXGIFactory2), reinterpret_cast<void**>(&factory));
    adapter->Release();
    if (FAILED(hr) || !factory) {
        dxgiDevice->Release();
        return false;
    }

    const uint32_t monW = (std::max)(640u, displayWidth_.load(std::memory_order_acquire));
    const uint32_t monH = (std::max)(480u, displayHeight_.load(std::memory_order_acquire));
    const uint32_t targetAllocW = (std::max)(monW, width);
    const uint32_t targetAllocH = (std::max)(monH, height);

    uint32_t flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
    DXGI_SWAP_CHAIN_DESC1 desc{};
    desc.Width = targetAllocW;
    desc.Height = targetAllocH;
    desc.Format = targetFmt;
    desc.SampleDesc.Count = 1;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = 2;
    desc.Scaling = DXGI_SCALING_STRETCH;
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    desc.Flags = flags;

    bool ok = false;
    {
        std::lock_guard dlock(dcompMutex_);
        if (!dcompDevice_) {
            DCompositionCreateDevice(dxgiDevice, __uuidof(IDCompositionDevice), reinterpret_cast<void**>(&dcompDevice_));
        }
        if (dcompDevice_) {
            hr = factory->CreateSwapChainForComposition(device_, &desc, nullptr, &win.swapChain);
            if (FAILED(hr) || !win.swapChain) {
                flags = 0;
                desc.Flags = 0;
                hr = factory->CreateSwapChainForComposition(device_, &desc, nullptr, &win.swapChain);
            }
            if (SUCCEEDED(hr) && win.swapChain) {
                if (SUCCEEDED(dcompDevice_->CreateVisual(&win.dcompVisual)) &&
                    SUCCEEDED(dcompDevice_->CreateScaleTransform(&win.dcompScale)) &&
                    SUCCEEDED(win.dcompVisual->SetContent(win.swapChain)) &&
                    SUCCEEDED(win.dcompVisual->SetTransform(win.dcompScale))) {
                    if (SUCCEEDED(dcompDevice_->CreateEffectGroup(&win.dcompEffect)) && win.dcompEffect) {
                        win.dcompEffect->SetOpacity(0.999f);
                        win.dcompVisual->SetEffect(win.dcompEffect);
                    }
                    ok = true;
                }
                if (!ok) {
                    if (win.dcompVisual) { win.dcompVisual->Release(); win.dcompVisual = nullptr; }
                    if (win.dcompScale) { win.dcompScale->Release(); win.dcompScale = nullptr; }
                    if (win.dcompEffect) { win.dcompEffect->Release(); win.dcompEffect = nullptr; }
                    win.swapChain->Release();
                    win.swapChain = nullptr;
                }
            }
        }
    }
    dxgiDevice->Release();
    if (win.hwnd) {
        factory->MakeWindowAssociation(win.hwnd, DXGI_MWA_NO_ALT_ENTER);
    }
    factory->Release();
    if (!ok || !win.swapChain) {
        return false;
    }

    if ((flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT) != 0) {
        IDXGISwapChain2* sc2 = nullptr;
        if (SUCCEEDED(win.swapChain->QueryInterface(__uuidof(IDXGISwapChain2), reinterpret_cast<void**>(&sc2))) && sc2) {
            sc2->SetMaximumFrameLatency(1);
            win.frameLatencyWaitable = sc2->GetFrameLatencyWaitableObject();
            sc2->Release();
        }
    }
    win.scFlags = flags;
    win.allowTearing = false;
    win.allocatedScW = targetAllocW;
    win.allocatedScH = targetAllocH;
    win.scWidth.store(width, std::memory_order_release);
    win.scHeight.store(height, std::memory_order_release);
    win.scFormat = targetFmt;
    return true;
}

bool DisplayHost::BindPrecreatedDCompTargetLocked(TaskWindow& win) noexcept {
    if (!win.hwnd || !IsWindow(win.hwnd) || !win.swapChain || !win.dcompVisual || !win.dcompScale) {
        return false;
    }
    RECT rc{};
    const uint32_t scW = win.scWidth.load(std::memory_order_acquire);
    const uint32_t scH = win.scHeight.load(std::memory_order_acquire);
    float offX = 0.0f;
    float offY = 0.0f;
    float clipW = static_cast<float>(scW);
    float clipH = static_cast<float>(scH);
    if (GetAndroidContentRect(win.hwnd, win, rc) && scW > 0 && scH > 0) {
        offX = static_cast<float>(rc.left);
        offY = static_cast<float>(rc.top);
        const int cw = rc.right - rc.left;
        const int ch = rc.bottom - rc.top;
        if (cw > 0 && ch > 0) {
            clipW = static_cast<float>((std::min)(static_cast<uint32_t>(cw), scW));
            clipH = static_cast<float>((std::min)(static_cast<uint32_t>(ch), scH));
        }
    }

    std::lock_guard dlock(dcompMutex_);
    if (!dcompDevice_) {
        return false;
    }
    if (win.dcompTarget) {
        win.dcompTarget->SetRoot(nullptr);
        win.dcompTarget->Release();
        win.dcompTarget = nullptr;
    }
    if (FAILED(dcompDevice_->CreateTargetForHwnd(win.hwnd, TRUE, &win.dcompTarget)) || !win.dcompTarget) {
        return false;
    }
    win.dcompVisual->SetOffsetX(offX);
    win.dcompVisual->SetOffsetY(offY);
    win.dcompScale->SetScaleX(1.0f);
    win.dcompScale->SetScaleY(1.0f);
    const D2D_RECT_F clipRc{0.0f, 0.0f, clipW, clipH};
    win.dcompVisual->SetClip(clipRc);
    if (FAILED(win.dcompTarget->SetRoot(win.dcompVisual)) || FAILED(dcompDevice_->Commit())) {
        win.dcompTarget->SetRoot(nullptr);
        win.dcompTarget->Release();
        win.dcompTarget = nullptr;
        return false;
    }
    LogClientMessage(L"DisplayHost: SwapChain ready task=%d %ux%u (alloc=%ux%u) bufs=2 mode=DirectComposition(ZeroFlashPrecreated) tearing=OFF waitable=%ls",
        win.taskId, scW, scH, win.allocatedScW, win.allocatedScH, win.frameLatencyWaitable ? L"ON(latency=1)" : L"OFF");
    return true;
}

DisplayHost::CachedTexEntry* DisplayHost::ResolveCachedTextureLocked(
    uint64_t displayId,
    uint64_t layerId,
    bool isClientLayer,
    uint64_t& inOutHandle) noexcept {
    if (!device_) {
        return nullptr;
    }

    std::vector<CachedTexEntry>* pool = nullptr;
    size_t maxPool = 4;
    if (isClientLayer || layerId == 0) {
        if (inOutHandle == 0) {
            return nullptr;
        }
        // Strictly isolate client-target handle pools per displayId so concurrent windows
        // (e.g. Play Store on EMU_display_1 + Settings on EMU_display_2) never thrash each
        // other's cache slots or cross-bleed recycled KMT shared handles!
        pool = &clientTargetCacheByDisplay_[displayId];
        maxPool = 6;
    } else {
        auto& st = layerCache_[layerId];
        if (inOutHandle == 0) {
            inOutHandle = st.lastHandle;
        } else {
            st.lastHandle = inOutHandle;
        }
        if (inOutHandle == 0) {
            return nullptr;
        }
        pool = &st.pool;
    }

    for (auto& entry : *pool) {
        if (entry.handle == inOutHandle && entry.tex) {
            return &entry;
        }
    }

    ID3D11Texture2D* srcTex = nullptr;
    const HRESULT hr = device_->OpenSharedResource(
        reinterpret_cast<HANDLE>(static_cast<uintptr_t>(inOutHandle)),
        __uuidof(ID3D11Texture2D),
        reinterpret_cast<void**>(&srcTex));
    if (FAILED(hr) || !srcTex) {
        NoteDeviceRemovedIfNeeded(hr, L"OpenSharedResource");
        static std::atomic<uint32_t> s_openFails{0};
        if (s_openFails.fetch_add(1, std::memory_order_relaxed) < 5) {
            LogClientMessage(L"DisplayHost: OpenSharedResource(handle=0x%llX disp=%llu layer=%llu) failed hr=0x%08lX",
                static_cast<unsigned long long>(inOutHandle),
                static_cast<unsigned long long>(displayId),
                static_cast<unsigned long long>(layerId),
                static_cast<unsigned long>(hr));
        }
        return nullptr;
    }

    CachedTexEntry fresh{};
    fresh.handle = inOutHandle;
    fresh.tex = srcTex;
    srcTex->GetDesc(&fresh.desc);
    srcTex->QueryInterface(__uuidof(IDXGIKeyedMutex), reinterpret_cast<void**>(&fresh.mutex));
    if ((fresh.desc.BindFlags & D3D11_BIND_SHADER_RESOURCE) != 0) {
        D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
        srvDesc.Format = NormalizeSwapChainFormat(fresh.desc.Format);
        srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        srvDesc.Texture2D.MostDetailedMip = 0;
        srvDesc.Texture2D.MipLevels = 1;
        if (FAILED(device_->CreateShaderResourceView(srcTex, &srvDesc, &fresh.srv))) {
            // Fallback to default SRV descriptor if texture format differs from normalized swapchain format.
            device_->CreateShaderResourceView(srcTex, nullptr, &fresh.srv);
        }
    }

    if (pool->size() >= maxPool) {
        auto& oldest = pool->front();
        if (oldest.srv) oldest.srv->Release();
        if (oldest.mutex) oldest.mutex->Release();
        if (oldest.tex) oldest.tex->Release();
        pool->erase(pool->begin());
    }
    pool->push_back(fresh);
    return &pool->back();
}

DisplayHost::CachedTexEntry* DisplayHost::ResolveDrainTextureLocked(uint64_t handle) noexcept {
    if (!device_ || handle == 0) {
        return nullptr;
    }
    for (auto& entry : hiddenDrainCache_) {
        if (entry.handle == handle && entry.tex) {
            return &entry;
        }
    }
    ID3D11Texture2D* srcTex = nullptr;
    if (FAILED(device_->OpenSharedResource(
            reinterpret_cast<HANDLE>(static_cast<uintptr_t>(handle)),
            __uuidof(ID3D11Texture2D),
            reinterpret_cast<void**>(&srcTex))) || !srcTex) {
        return nullptr;
    }
    CachedTexEntry fresh{};
    fresh.handle = handle;
    fresh.tex = srcTex;
    srcTex->GetDesc(&fresh.desc);
    srcTex->QueryInterface(__uuidof(IDXGIKeyedMutex), reinterpret_cast<void**>(&fresh.mutex));

    constexpr size_t kMaxHiddenPool = 8;
    if (hiddenDrainCache_.size() >= kMaxHiddenPool) {
        auto& oldest = hiddenDrainCache_.front();
        if (oldest.mutex) oldest.mutex->Release();
        if (oldest.tex) oldest.tex->Release();
        hiddenDrainCache_.erase(hiddenDrainCache_.begin());
    }
    hiddenDrainCache_.push_back(fresh);
    return &hiddenDrainCache_.back();
}

bool DisplayHost::IsGrowMarginPureBlackLocked(
    ID3D11Texture2D* tex,
    uint32_t texW,
    uint32_t texH,
    uint32_t prevW,
    uint32_t prevH) noexcept {
    if (!device_ || !context_ || !tex || texW == 0 || texH == 0) {
        return false;
    }
    const bool grewW = (prevW >= 160 && texW > prevW + 48);
    const bool grewH = (prevH >= 120 && texH > prevH + 48);
    if (!grewW && !grewH) {
        return false;
    }
    D3D11_TEXTURE2D_DESC srcDesc{};
    tex->GetDesc(&srcDesc);
    if (srcDesc.Width < texW || srcDesc.Height < texH) {
        return false;
    }

    D3D11_TEXTURE2D_DESC stDesc{};
    stDesc.Width = 1;
    stDesc.Height = 1;
    stDesc.MipLevels = 1;
    stDesc.ArraySize = 1;
    stDesc.Format = srcDesc.Format;
    stDesc.SampleDesc.Count = 1;
    stDesc.Usage = D3D11_USAGE_STAGING;
    stDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;

    ID3D11Texture2D* staging = nullptr;
    if (FAILED(device_->CreateTexture2D(&stDesc, nullptr, &staging)) || !staging) {
        return false;
    }

    struct ProbePt { uint32_t x; uint32_t y; };
    ProbePt pts[6]{};
    int nPts = 0;
    if (grewW) {
        const uint32_t midX = prevW + (texW - prevW) / 2u;
        const uint32_t farX = (texW > 32u) ? (texW - 24u) : (texW - 1u);
        pts[nPts++] = {midX, (std::min)(texH - 1u, texH / 4u)};
        pts[nPts++] = {farX, (std::min)(texH - 1u, texH / 2u)};
        pts[nPts++] = {farX, (std::min)(texH - 1u, (texH * 3u) / 4u)};
    }
    if (grewH) {
        const uint32_t midY = prevH + (texH - prevH) / 2u;
        const uint32_t farY = (texH > 32u) ? (texH - 24u) : (texH - 1u);
        pts[nPts++] = {(std::min)(texW - 1u, texW / 4u), midY};
        pts[nPts++] = {(std::min)(texW - 1u, texW / 2u), farY};
        pts[nPts++] = {(std::min)(texW - 1u, (texW * 3u) / 4u), farY};
    }

    auto readPx = [&](uint32_t x, uint32_t y, uint32_t& outRgb) -> bool {
        D3D11_BOX box{x, y, 0, x + 1u, y + 1u, 1};
        context_->CopySubresourceRegion(staging, 0, 0, 0, 0, tex, 0, &box);
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (SUCCEEDED(context_->Map(staging, 0, D3D11_MAP_READ, 0, &mapped)) && mapped.pData) {
            outRgb = (*reinterpret_cast<const uint32_t*>(mapped.pData)) & 0x00FFFFFFu;
            context_->Unmap(staging, 0);
            return true;
        }
        return false;
    };

    bool anyNonBlack = false;
    bool allUniformMargin = (nPts > 0);
    uint32_t firstMarginRgb = 0;
    for (int i = 0; i < nPts; ++i) {
        uint32_t rgb = 0;
        if (readPx(pts[i].x, pts[i].y, rgb)) {
            if (rgb != 0u) {
                anyNonBlack = true;
            }
            if (i == 0) {
                firstMarginRgb = rgb;
            } else if (rgb != firstMarginRgb) {
                allUniformMargin = false;
            }
        }
    }

    // Detect BOTH pure-black void AND uniform theme-colored void (e.g. #1C1B1F dark gray or #FFFFFF white)
    // surrounding an un-relayouted top-left mini-screen inside a newly maximized framebuffer!
    bool isMiniScreenVoid = !anyNonBlack;
    if (!isMiniScreenVoid && allUniformMargin && prevW >= 160 && prevH >= 120) {
        // Check if pixels just inside the old pre-maximize rect (prevW-8, prevH/2) differ from
        // the uniform outer margin just outside (prevW+8, prevH/2) -> confirms top-left mini-screen!
        uint32_t insideRgb = firstMarginRgb;
        uint32_t insideRgb2 = firstMarginRgb;
        const bool ok1 = readPx((prevW > 16u) ? (prevW - 16u) : 0u, (std::min)(texH - 1u, prevH / 2u), insideRgb);
        const bool ok2 = readPx((std::min)(texW - 1u, prevW / 2u), (prevH > 16u) ? (prevH - 16u) : 0u, insideRgb2);
        if ((ok1 && insideRgb != firstMarginRgb) || (ok2 && insideRgb2 != firstMarginRgb)) {
            isMiniScreenVoid = true;
        }
    }
    staging->Release();
    return isMiniScreenVoid;
}

void DisplayHost::SampleFrameNonBlack(
    ID3D11Texture2D* tex,
    uint32_t width,
    uint32_t height,
    bool forceSaveLast) noexcept {
    const bool needFirst = !nonBlackSeen_.load(std::memory_order_acquire);
    const bool sizeChanged = (lastSavedW_.load(std::memory_order_acquire) != width ||
                              lastSavedH_.load(std::memory_order_acquire) != height);
    if (!device_ || !context_ || !tex || width == 0 || height == 0) {
        return;
    }
    constexpr bool onDemandDump = false;
    if (!needFirst && !(forceSaveLast && sizeChanged)) {
        return;
    }

    D3D11_TEXTURE2D_DESC srcDesc{};
    tex->GetDesc(&srcDesc);

    D3D11_TEXTURE2D_DESC stDesc{};
    stDesc.Width = width;
    stDesc.Height = height;
    stDesc.MipLevels = 1;
    stDesc.ArraySize = 1;
    stDesc.Format = srcDesc.Format;
    stDesc.SampleDesc.Count = 1;
    stDesc.Usage = D3D11_USAGE_STAGING;
    stDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;

    ID3D11Texture2D* staging = nullptr;
    if (FAILED(device_->CreateTexture2D(&stDesc, nullptr, &staging)) || !staging) {
        return;
    }

    context_->CopyResource(staging, tex);
    context_->Flush();

    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (SUCCEEDED(context_->Map(staging, 0, D3D11_MAP_READ, 0, &mapped)) && mapped.pData) {
        uint64_t nonBlackCount = 0;
        uint32_t samplePixel = 0;
        const bool isRgba = (srcDesc.Format == DXGI_FORMAT_R8G8B8A8_UNORM ||
                             srcDesc.Format == DXGI_FORMAT_R8G8B8A8_TYPELESS ||
                             srcDesc.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB);

        for (UINT r = 0; r < height; r += 4) {
            const auto* row = reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(mapped.pData) + r * mapped.RowPitch);
            for (UINT c = 0; c < width; c += 4) {
                const uint32_t rgb = row[c] & 0x00FFFFFFu;
                if (rgb != 0) {
                    ++nonBlackCount;
                    if (samplePixel == 0) {
                        samplePixel = row[c];
                    }
                }
            }
        }

        if (nonBlackCount > 50) {
            if (needFirst) {
                nonBlackSeen_.store(true, std::memory_order_release);
                LogClientMessage(L"DisplayHost: verified NON-BLACK rendered frame (%ux%u fmt=%d sampledHits=%llu sample=0x%08X)",
                    width, height, static_cast<int>(srcDesc.Format),
                    static_cast<unsigned long long>(nonBlackCount), samplePixel);
            }
            if (needFirst || (forceSaveLast && sizeChanged)) {
                lastSavedW_.store(width, std::memory_order_release);
                lastSavedH_.store(height, std::memory_order_release);
                SaveBitmapFromMapped(L"OpenWsaFrame.bmp", mapped, width, height, isRgba);
            }
        }
        if (onDemandDump) {
            const auto sampleAt = [&](UINT y, UINT x) -> uint32_t {
                if (y >= height || x >= width) return 0;
                const auto* row = reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(mapped.pData) + y * mapped.RowPitch);
                return row[x];
            };
            LogClientMessage(
                L"DisplayHost: on-demand live host dump OpenWsaLiveHost.bmp (%ux%u fmt=%d nonBlack=%llu top=0x%08X mid=0x%08X bot=0x%08X)",
                width, height, static_cast<int>(srcDesc.Format),
                static_cast<unsigned long long>(nonBlackCount),
                sampleAt(height / 8, width / 2),
                sampleAt(height / 2, width / 2),
                sampleAt((height * 7) / 8, width / 2));
            SaveBitmapFromMapped(L"OpenWsaLiveHost.bmp", mapped, width, height, isRgba);
        }
        context_->Unmap(staging, 0);
    }
    staging->Release();
}

bool DisplayHost::PresentGskLayers(const std::vector<GskLayerDesc>& layers) noexcept {
    if (!running_.load(std::memory_order_acquire) || !device_ || !context_ || layers.empty()) {
        return false;
    }

    LARGE_INTEGER qpcFreq{}, qpcStart{};
    QueryPerformanceFrequency(&qpcFreq);
    QueryPerformanceCounter(&qpcStart);

    // Snapshot currently registered Shell task windows up front so we ONLY render
    // real top-level Shell windows (never spawning ghost windows for PlaceholderActivity).
    std::unordered_map<int32_t, std::shared_ptr<TaskWindow>> knownWindows;
    {
        std::lock_guard lock(windowsMutex_);
        knownWindows = windows_;
    }

    struct SyncedTex {
        CachedTexEntry* cached = nullptr;
        ID3D11Fence* fence = nullptr;
        uint64_t fenceVal = 0;
        bool mutexAcquired = false;
    };
    struct ResolvedLayer {
        SyncedTex* synced = nullptr;
        RetainedLayerState* snapshot = nullptr;
        GskLayerDesc meta{};
    };

    std::lock_guard cacheLock(layerCacheMutex_);
    if (deviceLost_.load(std::memory_order_acquire) ||
        (device_ && FAILED(device_->GetDeviceRemovedReason()))) {
        if (!RecoverD3D11DeviceLocked(knownWindows)) {
            return false;
        }
    }

    // Deduplicate synchronization per shared texture handle within this frame.
    std::unordered_map<uint64_t, SyncedTex> syncedPool;
    std::map<int32_t, std::vector<ResolvedLayer>> perTask;
    std::vector<uint64_t> hiddenDrainHandles;

    auto resolveAndSync = [&](const GskLayerDesc& lyr, bool isFreshExport) -> ResolvedLayer {
        ResolvedLayer out{};
        out.meta = lyr;
        uint64_t effHandle = lyr.textureHandle;
        const uint64_t layerKey = (lyr.layerId != 0) ? MakeLayerKey(lyr.displayId, lyr.layerId) : 0ULL;
        CachedTexEntry* entry = ResolveCachedTextureLocked(lyr.displayId, layerKey, lyr.isClientLayer, effHandle);
        if (!entry || !entry->tex) {
            return out;
        }
        out.meta.textureHandle = effHandle;

        auto sit = syncedPool.find(effHandle);
        if (sit == syncedPool.end()) {
            SyncedTex st{};
            st.cached = entry;
            if (lyr.fenceHandle != 0) {
                if (SUCCEEDED(device_->OpenSharedFence(
                        reinterpret_cast<HANDLE>(static_cast<uintptr_t>(lyr.fenceHandle)),
                        __uuidof(ID3D11Fence),
                        reinterpret_cast<void**>(&st.fence))) && st.fence) {
                    st.fenceVal = lyr.fenceValue;
                    std::lock_guard ctxLock(d3dContextMutex_);
                    context_->Wait(st.fence, lyr.fenceValue);
                }
            }
            if (!st.fence && entry->mutex) {
                // gfxstream_backend.dll ColorBufferGl calls ReleaseSync(1) on every export and
                // AcquireSync(0, 100ms) before reusing the buffer. Check == S_OK strictly
                // because SUCCEEDED(WAIT_TIMEOUT) evaluates to true!
                if (isFreshExport) {
                    if (entry->mutex->AcquireSync(1, 0) == S_OK) {
                        st.mutexAcquired = true;
                        ++perfKm1_;
                    } else if (entry->mutex->AcquireSync(1, 4) == S_OK) {
                        st.mutexAcquired = true;
                        ++perfKm1_;
                    } else if (entry->mutex->AcquireSync(0, 0) == S_OK) {
                        st.mutexAcquired = true;
                        ++perfKm0_;
                    } else {
                        ++perfKmMiss_;
                    }
                } else {
                    if (entry->mutex->AcquireSync(0, 0) == S_OK) {
                        st.mutexAcquired = true;
                        ++perfKm0_;
                    } else if (entry->mutex->AcquireSync(1, 0) == S_OK) {
                        st.mutexAcquired = true;
                        ++perfKm1_;
                    } else {
                        ++perfKmMiss_;
                    }
                }
            }
            sit = syncedPool.emplace(effHandle, st).first;
        }
        out.synced = &sit->second;
        return out;
    };

    const int32_t dispW = static_cast<int32_t>(displayWidth_.load(std::memory_order_acquire));
    const int32_t dispH = static_cast<int32_t>(displayHeight_.load(std::memory_order_acquire));
    const uint64_t batchDisplayId = layers.front().displayId;

    // Track which active app tasks explicitly reported a layer in this frame, and all live composite layer keys
    // in this incoming HWC batch (used to evict dead/recreated SurfaceViews immediately on resize/migration).
    std::vector<int32_t> explicitTasksInFrame;
    explicitTasksInFrame.reserve(4);
    std::vector<uint64_t> liveLayerKeysInFrame;
    liveLayerKeysInFrame.reserve(layers.size());
    for (const auto& lyr : layers) {
        if (lyr.layerId != 0) {
            liveLayerKeysInFrame.push_back(MakeLayerKey(lyr.displayId, lyr.layerId));
        }
        if (lyr.taskId > 2) {
            const auto wit = knownWindows.find(lyr.taskId);
            if (wit != knownWindows.end() && wit->second) {
                const uint64_t prevHwcDisp = wit->second->hwcDisplayId.exchange(lyr.displayId, std::memory_order_acq_rel);
                if (prevHwcDisp != lyr.displayId) {
                    // Task migrated between displays (e.g. Display 0 -> EMU_display_1): drop stale layers from old display!
                    wit->second->retainedTaskLayers.clear();
                }
                if (std::find(explicitTasksInFrame.begin(), explicitTasksInFrame.end(), lyr.taskId) == explicitTasksInFrame.end()) {
                    explicitTasksInFrame.push_back(lyr.taskId);
                }
            }
        }
    }

    int32_t singleActiveTaskOnThisDisplay = 0;
    size_t activeOnThisDisplayCount = 0;
    for (const auto& kv : knownWindows) {
        if (kv.first > 2 && kv.second && !kv.second->minimized &&
            kv.second->hwcDisplayId.load(std::memory_order_acquire) == batchDisplayId) {
            ++activeOnThisDisplayCount;
            singleActiveTaskOnThisDisplay = kv.first;
        }
    }
    if (activeOnThisDisplayCount != 1) {
        singleActiveTaskOnThisDisplay = 0;
    }

    auto resolveOwnerTaskId = [&](const GskLayerDesc& lyr) -> int32_t {
        if (lyr.taskId > 2 && knownWindows.find(lyr.taskId) != knownWindows.end()) {
            return lyr.taskId;
        }
        if (lyr.right <= lyr.left || lyr.bottom <= lyr.top) {
            return 0;
        }
        // Drain-only client_target entries (layerId == 0) are never displayed, whereas real orphan
        // CLIENT layers (e.g. GPU-composited YV12 video SurfaceViews with taskId == 0 and layerId != 0)
        // must fall through to per-display / geometric attribution so they composite under the app UI!
        if (lyr.isClientLayer && lyr.layerId == 0) {
            return 0;
        }
        // Never hijack FallbackHome (task=2 covering the entire virtual display).
        const bool isFullPrimaryDisplay = (lyr.displayId == 0 && dispW > 0 && dispH > 0 &&
            lyr.left <= 0 && lyr.top <= 0 && lyr.right >= dispW && lyr.bottom >= dispH);
        if (lyr.taskId == 2 && (isFullPrimaryDisplay || lyr.displayId > 0)) {
            return 0;
        }
        const uint64_t lyrKey = (lyr.layerId != 0) ? MakeLayerKey(lyr.displayId, lyr.layerId) : 0ULL;
        // If this orphan SurfaceView (displayId, layerId) already belongs to an active TaskWindow on THIS display,
        // keep it bound even while the user is shrinking/growing the window.
        if (lyrKey != 0) {
            for (const auto& kv : knownWindows) {
                if (kv.second &&
                    kv.second->hwcDisplayId.load(std::memory_order_acquire) == lyr.displayId &&
                    kv.second->retainedTaskLayers.find(lyrKey) != kv.second->retainedTaskLayers.end()) {
                    return kv.first;
                }
            }
        }
        // On a dedicated per-window VirtualDisplay (displayId > 0), only attribute orphan SurfaceViews
        // to the task actually living on THIS virtual display — NEVER bleed onto Display 0 or another display!
        if (lyr.displayId > 0) {
            if (explicitTasksInFrame.size() == 1) {
                return explicitTasksInFrame.front();
            }
            if (singleActiveTaskOnThisDisplay > 2) {
                return singleActiveTaskOnThisDisplay;
            }
            return 0;
        }
        // Primary Display 0 geometric matching (strictly restricted to windows on Display 0).
        int32_t bestTask = 0;
        int bestScore = -1;
        int64_t bestOverlap = 0;
        const int64_t lyrArea = static_cast<int64_t>(lyr.right - lyr.left) * static_cast<int64_t>(lyr.bottom - lyr.top);
        for (const auto& kv : knownWindows) {
            const auto& win = kv.second;
            if (!win || win->minimized || win->hwcDisplayId.load(std::memory_order_acquire) != lyr.displayId) {
                continue;
            }
            const int32_t sl = win->shellLeft.load(std::memory_order_acquire);
            const int32_t st = win->shellTop.load(std::memory_order_acquire);
            const int32_t sr = win->shellRight.load(std::memory_order_acquire);
            const int32_t sb = win->shellBottom.load(std::memory_order_acquire);
            if (sr <= sl || sb <= st) {
                continue;
            }
            const int32_t ix0 = (std::max)(lyr.left, sl);
            const int32_t iy0 = (std::max)(lyr.top, st);
            const int32_t ix1 = (std::min)(lyr.right, sr);
            const int32_t iy1 = (std::min)(lyr.bottom, sb);
            if (ix1 <= ix0 || iy1 <= iy0) {
                continue;
            }
            const int64_t overlap = static_cast<int64_t>(ix1 - ix0) * static_cast<int64_t>(iy1 - iy0);
            const int64_t winArea = static_cast<int64_t>(sr - sl) * static_cast<int64_t>(sb - st);
            // CRITICAL: Never attribute a fullscreen Display-0 orphan layer (origTask=0, e.g. 1920x1080
            // transition screenshot / root container) to a smaller freeform window (e.g. 1280x720 centered),
            // otherwise the 1920x1080 layer paints behind/around the app causing double-window + black borders!
            if (isFullPrimaryDisplay && lyr.taskId <= 0) {
                const int64_t dispArea = static_cast<int64_t>(dispW) * static_cast<int64_t>(dispH);
                if (dispArea > 0 && winArea * 100 < dispArea * 85) {
                    continue;
                }
            }
            const int64_t minArea = (std::min)(lyrArea, winArea);
            if (minArea <= 0 || overlap * 100 < minArea * 65) {
                continue; // Require at least 65% intersection so a launching sibling app on disp=0 never bleeds in
            }
            constexpr int32_t kTol = 8;
            const bool exactBounds =
                (std::abs(lyr.left - sl) <= kTol && std::abs(lyr.top - st) <= kTol &&
                 std::abs(lyr.right - sr) <= kTol && std::abs(lyr.bottom - sb) <= kTol);
            const bool contained =
                (lyr.left >= sl - kTol && lyr.top >= st - kTol &&
                 lyr.right <= sr + kTol && lyr.bottom <= sb + kTol);
            const bool inSameFrame =
                (std::find(explicitTasksInFrame.begin(), explicitTasksInFrame.end(), kv.first) != explicitTasksInFrame.end());
            const int score = (exactBounds ? 8 : 0) + (contained ? 4 : 0) + (inSameFrame ? 2 : 0) + 1;
            if (score > bestScore || (score == bestScore && overlap > bestOverlap)) {
                bestScore = score;
                bestOverlap = overlap;
                bestTask = kv.first;
            }
        }
        // Final safety net on Display 0 only: if exactly one active Display-0 app window is open and this
        // non-fullscreen orphan layer is actually bounded near that window (within 24px), keep it attached.
        if (bestTask == 0 && singleActiveTaskOnThisDisplay > 2 && !isFullPrimaryDisplay && lyr.taskId <= 0) {
            const auto swIt = knownWindows.find(singleActiveTaskOnThisDisplay);
            if (swIt != knownWindows.end() && swIt->second) {
                const int32_t sl = swIt->second->shellLeft.load(std::memory_order_acquire);
                const int32_t st = swIt->second->shellTop.load(std::memory_order_acquire);
                const int32_t sr = swIt->second->shellRight.load(std::memory_order_acquire);
                const int32_t sb = swIt->second->shellBottom.load(std::memory_order_acquire);
                if (sr > sl && sb > st &&
                    lyr.left >= sl - 24 && lyr.top >= st - 24 &&
                    lyr.right <= sr + 24 && lyr.bottom <= sb + 24) {
                    bestTask = singleActiveTaskOnThisDisplay;
                }
            }
        }
        if (bestTask > 2) {
            static std::atomic<uint32_t> s_orphanLogs{0};
            if (s_orphanLogs.fetch_add(1, std::memory_order_relaxed) < 12) {
                LogClientMessage(
                    L"DisplayHost: attributed orphan layer=%llu disp=%llu (origTask=%d rect=[%d,%d,%d,%d] gsk=0x%llX) -> task=%d",
                    static_cast<unsigned long long>(lyr.layerId),
                    static_cast<unsigned long long>(lyr.displayId),
                    lyr.taskId,
                    lyr.left, lyr.top, lyr.right, lyr.bottom,
                    static_cast<unsigned long long>(lyr.textureHandle),
                    bestTask);
            }
        }
        return bestTask;
    };

    for (size_t layerIdx = 0; layerIdx < layers.size(); ++layerIdx) {
        const auto& lyr = layers[layerIdx];
        const int32_t ownerTaskId = resolveOwnerTaskId(lyr);
        const auto winIt = (ownerTaskId > 2) ? knownWindows.find(ownerTaskId) : knownWindows.end();
        if (winIt == knownWindows.end() || !winIt->second) {
            // CRITICAL: Even for hidden / unmapped layers (e.g. task=2 Home, PlaceholderActivity,
            // or unused client_target), gfxstream_backend.dll has already called ReleaseSync(1).
            // We MUST drain Key 1 -> Key 0 or gfxstream's AcquireSync(0, 100ms) will stall the
            // ENTIRE Android render pipeline for 100ms on every single frame (~9 FPS cap)!
            if (lyr.textureHandle != 0 && lyr.fenceHandle == 0) {
                hiddenDrainHandles.push_back(lyr.textureHandle);
            }
            continue;
        }
        GskLayerDesc assigned = lyr;
        assigned.origTaskId = lyr.taskId;
        assigned.taskId = ownerTaskId;
        assigned.hwcOrder = static_cast<uint32_t>(layerIdx);
        ResolvedLayer resolved = resolveAndSync(assigned, assigned.textureHandle != 0);
        if (!resolved.synced) {
            continue;
        }
        if (!resolved.meta.isClientLayer && resolved.meta.layerId != 0) {
            const uint64_t lyrKey = MakeLayerKey(resolved.meta.displayId, resolved.meta.layerId);
            auto& layerSt = layerCache_[lyrKey];
            // Capture into private VRAM snapshot ONLY while we legitimately own the texture
            // (Key 1 acquired, fence waited, or no mutex). If a mutex ever misses, we keep the
            // previous valid snapshot untouched instead of sampling black!
            const bool ownsTex =
                resolved.synced->mutexAcquired ||
                resolved.synced->fence != nullptr ||
                (resolved.synced->cached && !resolved.synced->cached->mutex);
            if (ownsTex && resolved.synced->cached && resolved.synced->cached->tex) {
                UpdateLayerSnapshotLocked(layerSt, resolved.synced->cached->tex, resolved.synced->cached->desc);
            }
            if (layerSt.hasSnapshot) {
                resolved.snapshot = &layerSt;
            }
            // When a new orphan child SurfaceView (origTaskId <= 2) arrives for this task
            // (e.g. after a resize, tab switch, or SurfaceView recreation), evict ANY older stale
            // orphan SurfaceView that is NOT live in this HWC batch (even if its bounds changed!).
            if (resolved.meta.origTaskId <= 2) {
                auto& rmap = winIt->second->retainedTaskLayers;
                for (auto rit = rmap.begin(); rit != rmap.end(); ) {
                    const bool stillLiveInFrame =
                        (std::find(liveLayerKeysInFrame.begin(), liveLayerKeysInFrame.end(), rit->first) != liveLayerKeysInFrame.end());
                    if (rit->first != lyrKey &&
                        rit->second.origTaskId <= 2 &&
                        !stillLiveInFrame) {
                        rit = rmap.erase(rit);
                    } else {
                        ++rit;
                    }
                }
            }
            winIt->second->retainedTaskLayers[lyrKey] = resolved.meta;
        }
        perTask[ownerTaskId].push_back(resolved);
    }

    // Because hwcomposer.windows.so only sends dirty DEVICE layers per VSync, when a task has multiple
    // live layers (e.g. Chrome's SurfaceView#40 underneath Main#35 address bar) and only one updated
    // this VSync, pull unchanged sibling layers strictly from our PRIVATE VRAM snapshots (ZERO
    // IDXGIKeyedMutex Key-0 contention against gfxstream_backend.dll -> 0 kmMiss, 0 black flashes, 60 FPS!).
    for (auto& kv : perTask) {
        const int32_t taskId = kv.first;
        auto& taskLayers = kv.second;
        const auto winIt = knownWindows.find(taskId);
        if (winIt == knownWindows.end() || !winIt->second) {
            continue;
        }
        const auto& retained = winIt->second->retainedTaskLayers;
        bool hasClientInTask = false;
        for (const auto& item : taskLayers) {
            if (item.meta.isClientLayer) {
                hasClientInTask = true;
                break;
            }
        }
        if (hasClientInTask) {
            // Coalesce multiple CLIENT layers sharing the same client_target handle into one
            // union rect so translucent popup shadows/scrims are alpha-blended exactly once!
            std::vector<ResolvedLayer> deduped;
            deduped.reserve(taskLayers.size());
            bool mergedClient = false;
            bool clientIncludesActivity = false;
            ResolvedLayer clientUnion{};
            for (const auto& item : taskLayers) {
                if (!item.meta.isClientLayer) {
                    deduped.push_back(item);
                    continue;
                }
                if (item.meta.origTaskId > 2) {
                    clientIncludesActivity = true;
                }
                if (!mergedClient) {
                    clientUnion = item;
                    mergedClient = true;
                } else if (item.meta.textureHandle == clientUnion.meta.textureHandle) {
                    clientUnion.meta.left = (std::min)(clientUnion.meta.left, item.meta.left);
                    clientUnion.meta.top = (std::min)(clientUnion.meta.top, item.meta.top);
                    clientUnion.meta.right = (std::max)(clientUnion.meta.right, item.meta.right);
                    clientUnion.meta.bottom = (std::max)(clientUnion.meta.bottom, item.meta.bottom);
                    if (item.meta.origTaskId > 2) {
                        clientUnion.meta.origTaskId = item.meta.origTaskId;
                    }
                    clientUnion.meta.cropLeft = static_cast<float>(clientUnion.meta.left);
                    clientUnion.meta.cropTop = static_cast<float>(clientUnion.meta.top);
                    clientUnion.meta.cropRight = static_cast<float>(clientUnion.meta.right);
                    clientUnion.meta.cropBottom = static_cast<float>(clientUnion.meta.bottom);
                    clientUnion.meta.hasCrop = true;
                } else {
                    deduped.push_back(item);
                }
            }
            if (mergedClient) {
                const int32_t shL = winIt->second->shellLeft.load(std::memory_order_acquire);
                const int32_t shT = winIt->second->shellTop.load(std::memory_order_acquire);
                const int32_t shR = winIt->second->shellRight.load(std::memory_order_acquire);
                const int32_t shB = winIt->second->shellBottom.load(std::memory_order_acquire);
                if (shR > shL && shB > shT) {
                    // Clip merged client_target (which is in display screen coords) strictly to shellBounds
                    // so overhanging PopupWindow drop shadows never stretch or shift the window!
                    const int32_t cl = (std::max)(clientUnion.meta.left, shL);
                    const int32_t ct = (std::max)(clientUnion.meta.top, shT);
                    const int32_t cr = (std::min)(clientUnion.meta.right, shR);
                    const int32_t cb = (std::min)(clientUnion.meta.bottom, shB);
                    if (cr > cl && cb > ct) {
                        clientUnion.meta.left = cl;
                        clientUnion.meta.top = ct;
                        clientUnion.meta.right = cr;
                        clientUnion.meta.bottom = cb;
                        clientUnion.meta.cropLeft = static_cast<float>(cl);
                        clientUnion.meta.cropTop = static_cast<float>(ct);
                        clientUnion.meta.cropRight = static_cast<float>(cr);
                        clientUnion.meta.cropBottom = static_cast<float>(cb);
                        clientUnion.meta.hasCrop = true;
                    }
                }
                deduped.push_back(clientUnion);
            }
            taskLayers = std::move(deduped);

            const uint64_t lastUserResize = winIt->second->lastUserResizeTick.load(std::memory_order_acquire);
            const bool isRecentResize = (lastUserResize != 0 && (GetTickCount64() - lastUserResize) < 1500);
            const int32_t cuW = mergedClient ? (clientUnion.meta.right - clientUnion.meta.left) : 0;
            const int32_t cuH = mergedClient ? (clientUnion.meta.bottom - clientUnion.meta.top) : 0;

            // If SurfaceFlinger's CLIENT layer is a full-window resize/transition overlay (origTaskId <= 2)
            // during a recent resize while a stale pre-resize Activity layer (origTaskId > 2) is significantly
            // smaller than the CLIENT overlay, drop the stale smaller Activity layer so it NEVER stamps a
            // small old-size box on top of the full-window transition!
            if (isRecentResize && mergedClient && clientUnion.meta.origTaskId <= 2 && cuW >= 160 && cuH >= 120) {
                taskLayers.erase(
                    std::remove_if(taskLayers.begin(), taskLayers.end(),
                        [cuW, cuH](const ResolvedLayer& rl) {
                            if (rl.meta.isClientLayer || rl.meta.origTaskId <= 2) {
                                return false;
                            }
                            const int32_t rw = rl.meta.right - rl.meta.left;
                            const int32_t rh = rl.meta.bottom - rl.meta.top;
                            return (rw > 0 && rh > 0 && (rw < cuW - 16 || rh < cuH - 16));
                        }),
                    taskLayers.end());
            }

            // CRITICAL: Handle BOTH CLIENT-composition cases accurately:
            //  1) Popup/dialog forces Activity layers into CLIENT mode (clientIncludesActivity == true):
            //     Activity DEVICE layers are already inside client_target, so pull retained SurfaceViews
            //     (origTaskId <= 2) underneath client_target so video never turns black or flickers.
            //  2) YUV/YV12 video SurfaceView is in CLIENT mode while the Activity UI remains a DEVICE
            //     layer (clientIncludesActivity == false, e.g. Google Play Store PUBG trailer banner):
            //     On video-only VSyncs (20-30fps), the static Activity DEVICE layer is omitted from the
            //     dirty batch; pull the retained Activity DEVICE snapshot (origTaskId > 2) ONLY when its
            //     dimensions still match the current window (never resurrect a stale pre-resize snapshot!).
            for (const auto& rkv : retained) {
                if (clientIncludesActivity && rkv.second.origTaskId > 2) {
                    continue; // Activity DEVICE layers are already composited inside client_target
                }
                if (rkv.second.origTaskId > 2 && mergedClient && cuW >= 160 && cuH >= 120) {
                    const int32_t rW = rkv.second.right - rkv.second.left;
                    const int32_t rH = rkv.second.bottom - rkv.second.top;
                    if (isRecentResize && (rW < cuW - 16 || rH < cuH - 16)) {
                        continue; // Never overlay a stale smaller pre-resize Activity snapshot onto a full-size CLIENT frame!
                    }
                }
                const uint64_t rLayerKey = rkv.first;
                bool alreadyPresent = false;
                for (const auto& item : taskLayers) {
                    if (!item.meta.isClientLayer && MakeLayerKey(item.meta.displayId, item.meta.layerId) == rLayerKey) {
                        alreadyPresent = true;
                        break;
                    }
                }
                if (!alreadyPresent) {
                    const auto cacheIt = layerCache_.find(rLayerKey);
                    if (cacheIt != layerCache_.end() &&
                        cacheIt->second.hasSnapshot &&
                        cacheIt->second.snapshotSrv) {
                        ResolvedLayer rSib{};
                        rSib.synced = nullptr; // private VRAM snapshot -> zero KeyedMutex contention!
                        rSib.snapshot = &cacheIt->second;
                        rSib.meta = rkv.second;
                        // Only refit a retained SurfaceView to shellBounds if it was NOT an inline sub-rect
                        // (e.g. fullscreen Chrome video SurfaceView during resize, never an inline Play Store
                        // trailer card whose bounds sit strictly inside shellBounds!).
                        if (rSib.meta.origTaskId <= 2) {
                            const int32_t shL = winIt->second->shellLeft.load(std::memory_order_acquire);
                            const int32_t shT = winIt->second->shellTop.load(std::memory_order_acquire);
                            const int32_t shR = winIt->second->shellRight.load(std::memory_order_acquire);
                            const int32_t shB = winIt->second->shellBottom.load(std::memory_order_acquire);
                            if (shR > shL + 160 && shB > shT + 120) {
                                const int32_t cW = shR - shL;
                                const int32_t cH = shB - shT;
                                const int32_t sW = rSib.meta.right - rSib.meta.left;
                                const int32_t sH = rSib.meta.bottom - rSib.meta.top;
                                const bool strictlyInlineSubRect =
                                    (rSib.meta.left >= shL && rSib.meta.top >= shT &&
                                     rSib.meta.right <= shR && rSib.meta.bottom <= shB &&
                                     (rSib.meta.left > shL + 16 || rSib.meta.top > shT + 16 ||
                                      sW < cW - 32 || sH < cH - 32));
                                if (!strictlyInlineSubRect &&
                                    (std::abs(rSib.meta.left - shL) > 8 ||
                                     std::abs(rSib.meta.top - shT) > 8 ||
                                     std::abs(sW - cW) > 8 || std::abs(sH - cH) > 8)) {
                                    rSib.meta.left = shL;
                                    rSib.meta.top = shT;
                                    rSib.meta.right = shR;
                                    rSib.meta.bottom = shB;
                                }
                            }
                        }
                        taskLayers.push_back(rSib);
                    }
                }
            }
        } else if (retained.size() > 1) {
            // Compute live incoming layers' bounds so any retained sibling snapshot from before a
            // shrink OR grow stays cleanly aligned & fitted inside the live Activity rect instead of
            // staying tiny after maximize or overflowing/clipping after shrink.
            bool hasLiveBounds = false;
            int32_t liveMinLeft = 0, liveMinTop = 0, liveMaxRight = 0, liveMaxBottom = 0;
            for (const auto& item : taskLayers) {
                if (item.meta.right > item.meta.left && item.meta.bottom > item.meta.top) {
                    if (!hasLiveBounds) {
                        liveMinLeft = item.meta.left;
                        liveMinTop = item.meta.top;
                        liveMaxRight = item.meta.right;
                        liveMaxBottom = item.meta.bottom;
                        hasLiveBounds = true;
                    } else {
                        liveMinLeft = (std::min)(liveMinLeft, item.meta.left);
                        liveMinTop = (std::min)(liveMinTop, item.meta.top);
                        liveMaxRight = (std::max)(liveMaxRight, item.meta.right);
                        liveMaxBottom = (std::max)(liveMaxBottom, item.meta.bottom);
                    }
                }
            }
            for (const auto& rkv : retained) {
                const uint64_t rLayerKey = rkv.first;
                bool alreadyPresent = false;
                for (const auto& item : taskLayers) {
                    if (!item.meta.isClientLayer && MakeLayerKey(item.meta.displayId, item.meta.layerId) == rLayerKey) {
                        alreadyPresent = true;
                        break;
                    }
                }
                if (!alreadyPresent) {
                    const auto cacheIt = layerCache_.find(rLayerKey);
                    if (cacheIt != layerCache_.end() &&
                        cacheIt->second.hasSnapshot &&
                        cacheIt->second.snapshotSrv) {
                        ResolvedLayer rSib{};
                        rSib.synced = nullptr; // never touches shared KeyedMutex!
                        rSib.snapshot = &cacheIt->second;
                        rSib.meta = rkv.second;
                        if (hasLiveBounds && rSib.meta.right > rSib.meta.left && rSib.meta.bottom > rSib.meta.top) {
                            const int32_t liveW = liveMaxRight - liveMinLeft;
                            const int32_t liveH = liveMaxBottom - liveMinTop;
                            const int32_t sibW = rSib.meta.right - rSib.meta.left;
                            const int32_t sibH = rSib.meta.bottom - rSib.meta.top;
                            const bool strictlyInlineSubRect =
                                (rSib.meta.origTaskId <= 2 &&
                                 rSib.meta.left >= liveMinLeft && rSib.meta.top >= liveMinTop &&
                                 rSib.meta.right <= liveMaxRight && rSib.meta.bottom <= liveMaxBottom &&
                                 (rSib.meta.left > liveMinLeft + 16 || rSib.meta.top > liveMinTop + 16 ||
                                  sibW < liveW - 32 || sibH < liveH - 32));
                            if (!strictlyInlineSubRect) {
                                const int32_t dx = liveMinLeft - rSib.meta.left;
                                const int32_t dy = liveMinTop - rSib.meta.top;
                                if (std::abs(dx) > 8 || std::abs(dy) > 8) {
                                    rSib.meta.left += dx;
                                    rSib.meta.right += dx;
                                    rSib.meta.top += dy;
                                    rSib.meta.bottom += dy;
                                }
                                const int32_t shH = winIt->second->shellBottom.load(std::memory_order_acquire) -
                                                    winIt->second->shellTop.load(std::memory_order_acquire);
                                const bool liveIsFullWindow = (shH <= 0 || liveH * 2 >= shH);
                                if (rSib.meta.origTaskId <= 2 && liveW >= 160 && liveH >= 120 && liveIsFullWindow) {
                                    // Fit pre-resize retained fullscreen SurfaceView snapshot cleanly to the live Activity rect
                                    // on BOTH shrink (prevents clipping/bloating union) AND grow (prevents tiny stale video).
                                    if (std::abs(sibW - liveW) > 8 || std::abs(sibH - liveH) > 8) {
                                        rSib.meta.left = liveMinLeft;
                                        rSib.meta.top = liveMinTop;
                                        rSib.meta.right = liveMaxRight;
                                        rSib.meta.bottom = liveMaxBottom;
                                    }
                                }
                            }
                        }
                        taskLayers.push_back(rSib);
                    }
                }
            }
        }
        if (taskLayers.size() > 1) {
            std::stable_sort(taskLayers.begin(), taskLayers.end(),
                [](const ResolvedLayer& a, const ResolvedLayer& b) {
                    // Genuine DEVICE child SurfaceView layers (origTaskId <= 2, e.g. ChromeChildSurface#240)
                    // MUST ALWAYS composite UNDER their parent Activity View overlay (origTaskId > 2,
                    // e.g. Chrome Main#174 top toolbar/omnibox strip [0,0,810,97])!
                    // Only a larger CLIENT resize/transition overlay may sit above a smaller stale Activity.
                    const bool aOrphan = (a.meta.origTaskId <= 2);
                    const bool bOrphan = (b.meta.origTaskId <= 2);
                    if (aOrphan != bOrphan) {
                        const auto& orph = aOrphan ? a : b;
                        const auto& act  = aOrphan ? b : a;
                        const int32_t oW = orph.meta.right - orph.meta.left;
                        const int32_t oH = orph.meta.bottom - orph.meta.top;
                        const int32_t aW = act.meta.right - act.meta.left;
                        const int32_t aH = act.meta.bottom - act.meta.top;
                        const bool clientTransitionLarger =
                            orph.meta.isClientLayer && (oW > aW + 16 || oH > aH + 16);
                        if (!clientTransitionLarger) {
                            return aOrphan; // child SurfaceView strictly under parent Activity overlay
                        }
                    }
                    if (a.meta.hwcOrder != b.meta.hwcOrder) {
                        return a.meta.hwcOrder < b.meta.hwcOrder;
                    }
                    return a.meta.layerId < b.meta.layerId;
                });
        }
    }

    // Drain all hidden / unmapped exported handles not already owned by syncedPool.
    for (uint64_t h : hiddenDrainHandles) {
        if (syncedPool.find(h) != syncedPool.end()) {
            continue;
        }
        if (CachedTexEntry* drain = ResolveDrainTextureLocked(h); drain && drain->mutex) {
            if (drain->mutex->AcquireSync(1, 0) == S_OK) {
                drain->mutex->ReleaseSync(0);
                ++perfKmHidden_;
            }
        }
    }

    if (perTask.empty()) {
        for (auto& kv : syncedPool) {
            if (kv.second.fence) kv.second.fence->Release();
            if (kv.second.mutexAcquired && kv.second.cached && kv.second.cached->mutex) {
                kv.second.cached->mutex->ReleaseSync(0);
            }
        }
        return false;
    }

    struct PendingPresent {
        int32_t taskId = 0;
        std::shared_ptr<TaskWindow> win;
        uint32_t targetW = 0;
        uint32_t targetH = 0;
        DXGI_FORMAT targetFmt = DXGI_FORMAT_UNKNOWN;
        bool alreadyCopiedToBackBuf = false;
    };
    std::vector<PendingPresent> pendingPresents;
    pendingPresents.reserve(perTask.size());

    // Phase 1: Composite all incoming layers into each window's persistent GPU canvas (win->canvasTex).
    // Because canvasTex persists across frames in VRAM, a partial-pane update NEVER clears an
    // untouched pane (e.g. right pane of two-pane Settings) to black!
    for (auto& kv : perTask) {
        const int32_t taskId = kv.first;
        auto& taskLayers = kv.second;
        if (taskLayers.empty()) {
            continue;
        }

        const auto winIt = knownWindows.find(taskId);
        if (winIt == knownWindows.end() || !winIt->second) {
            continue;
        }
        const std::shared_ptr<TaskWindow>& win = winIt->second;

        const int32_t shLeft = win->shellLeft.load(std::memory_order_acquire);
        const int32_t shTop = win->shellTop.load(std::memory_order_acquire);
        const int32_t shRight = win->shellRight.load(std::memory_order_acquire);
        const int32_t shBottom = win->shellBottom.load(std::memory_order_acquire);
        const bool hasShellBounds = (shRight > shLeft && shBottom > shTop);

        bool hasUnion = false;
        int32_t unionLeft = 0, unionTop = 0, unionRight = 0, unionBottom = 0;
        for (const auto& item : taskLayers) {
            if (item.meta.right > item.meta.left && item.meta.bottom > item.meta.top) {
                if (!hasUnion) {
                    unionLeft = item.meta.left;
                    unionTop = item.meta.top;
                    unionRight = item.meta.right;
                    unionBottom = item.meta.bottom;
                    hasUnion = true;
                } else {
                    unionLeft = (std::min)(unionLeft, item.meta.left);
                    unionTop = (std::min)(unionTop, item.meta.top);
                    unionRight = (std::max)(unionRight, item.meta.right);
                    unionBottom = (std::max)(unionBottom, item.meta.bottom);
                }
            }
        }

        auto getLayerDims = [](const ResolvedLayer& rl, uint32_t& outW, uint32_t& outH, DXGI_FORMAT& outFmt) -> bool {
            if (rl.snapshot && rl.snapshot->hasSnapshot && rl.snapshot->snapshotW > 0 && rl.snapshot->snapshotH > 0) {
                outW = rl.snapshot->snapshotW;
                outH = rl.snapshot->snapshotH;
                outFmt = rl.snapshot->snapshotFmt;
                return true;
            }
            if (rl.synced && rl.synced->cached && rl.synced->cached->desc.Width > 0 && rl.synced->cached->desc.Height > 0) {
                outW = rl.synced->cached->desc.Width;
                outH = rl.synced->cached->desc.Height;
                outFmt = rl.synced->cached->desc.Format;
                return true;
            }
            return false;
        };

        const auto& primary = taskLayers.front();
        uint32_t primaryW = 0, primaryH = 0;
        DXGI_FORMAT primaryFmt = DXGI_FORMAT_R8G8B8A8_UNORM;
        if (!getLayerDims(primary, primaryW, primaryH, primaryFmt)) {
            continue;
        }
        int32_t canvasLeft = hasShellBounds ? shLeft : (hasUnion ? unionLeft : primary.meta.left);
        int32_t canvasTop = hasShellBounds ? shTop : (hasUnion ? unionTop : primary.meta.top);
        uint32_t targetW = primaryW;
        uint32_t targetH = primaryH;

        const uint32_t maxDispW = displayWidth_.load(std::memory_order_acquire);
        const uint32_t maxDispH = displayHeight_.load(std::memory_order_acquire);
        bool hasClientLayer = false;
        for (const auto& item : taskLayers) {
            if (item.meta.isClientLayer) {
                hasClientLayer = true;
                break;
            }
        }
        if (hasShellBounds) {
            uint32_t shW = static_cast<uint32_t>(shRight - shLeft);
            uint32_t shH = static_cast<uint32_t>(shBottom - shTop);
            if (maxDispW > 0) shW = (std::min)(shW, maxDispW);
            if (maxDispH > 0) shH = (std::min)(shH, maxDispH);

            // CRITICAL: When a PopupWindow / menu / hover card is active (hasClientLayer == true),
            // its drop shadow can overhang shellBounds by 10-30px on popup-redraw frames while
            // video-only frames remain at exact shellBounds. NEVER let popup shadows resize or shift
            // the canvas/SwapChain away from shellBounds, or DXGI_SCALING_STRETCH will squash/bounce
            // the entire window up and down on alternating frames!
            // HOWEVER, right after a user resize (during VirtualDisplayManager's 40-100ms mode-switch
            // window), Android's VirtualDisplay or Activity layer union may briefly still be at the OLD
            // smaller/larger dimensions! Track the active content rect so dcompScale smoothly stretches
            // it edge-to-edge instead of shrinking the Activity into the top-left corner + black border!
            const uint64_t lastUserResize = win->lastUserResizeTick.load(std::memory_order_acquire);
            const bool isRecentResize = (lastUserResize != 0 && (GetTickCount64() - lastUserResize) < 1500);
            if (!hasClientLayer && hasUnion) {
                const uint32_t uW = static_cast<uint32_t>(unionRight - unionLeft);
                const uint32_t uH = static_cast<uint32_t>(unionBottom - unionTop);
                const bool boundsDiffer =
                    (std::abs(unionLeft - shLeft) > 2 || std::abs(unionTop - shTop) > 2 ||
                     std::abs(static_cast<int32_t>(uW) - static_cast<int32_t>(shW)) > 2 ||
                     std::abs(static_cast<int32_t>(uH) - static_cast<int32_t>(shH)) > 2);
                if (boundsDiffer && uW >= 160 && uH >= 120) {
                    canvasLeft = unionLeft;
                    canvasTop = unionTop;
                    targetW = maxDispW > 0 ? (std::min)(uW, maxDispW) : uW;
                    targetH = maxDispH > 0 ? (std::min)(uH, maxDispH) : uH;
                } else {
                    targetW = shW;
                    targetH = shH;
                }
            } else if (hasClientLayer) {
                const uint32_t uW = hasUnion ? static_cast<uint32_t>(unionRight - unionLeft) : 0u;
                const uint32_t uH = hasUnion ? static_cast<uint32_t>(unionBottom - unionTop) : 0u;
                if (primaryW >= 160 && primaryH >= 120 && (primaryW < shW - 2 || primaryH < shH - 2)) {
                    // VirtualDisplay framebuffer is still at the pre-grow resolution: never pad with black!
                    targetW = (std::min)(shW, primaryW);
                    targetH = (std::min)(shH, primaryH);
                } else if (isRecentResize && hasUnion && uW >= 160 && uH >= 120 &&
                           (uW < shW - 4 || uH < shH - 4)) {
                    // VirtualDisplay already grew to shW x shH, while the Activity task itself hasn't
                    // finished relayouting out of its old smaller bounds yet -> crop to Activity union
                    // so dcompScale stretches edge-to-edge (ZERO top-left shrink-then-pop!).
                    canvasLeft = unionLeft;
                    canvasTop = unionTop;
                    targetW = (std::min)(shW, uW);
                    targetH = (std::min)(shH, uH);
                } else if (isRecentResize && hasUnion && uW >= 160 && uH >= 120 &&
                           (uW > shW + 4 || uH > shH + 4) &&
                           (primaryW > shW + 4 || primaryH > shH + 4)) {
                    // Only keep the old larger resolution on shrink if NO Activity layer has already shrunk
                    // to the new smaller shW x shH bounds (prevents drawing a shrunk Activity in the top-left
                    // of a larger canvas and double-downscaling it into a mini-screen!).
                    bool activityAlreadyShrank = false;
                    for (const auto& item : taskLayers) {
                        if (item.meta.origTaskId > 2 && item.meta.right > item.meta.left && item.meta.bottom > item.meta.top) {
                            const uint32_t iw = static_cast<uint32_t>(item.meta.right - item.meta.left);
                            const uint32_t ih = static_cast<uint32_t>(item.meta.bottom - item.meta.top);
                            if (iw <= shW + 8 && ih <= shH + 8) {
                                activityAlreadyShrank = true;
                                break;
                            }
                        }
                    }
                    if (activityAlreadyShrank) {
                        targetW = shW;
                        targetH = shH;
                    } else {
                        canvasLeft = unionLeft;
                        canvasTop = unionTop;
                        const uint32_t effW = (std::min)(uW, primaryW);
                        const uint32_t effH = (std::min)(uH, primaryH);
                        targetW = maxDispW > 0 ? (std::min)(effW, maxDispW) : effW;
                        targetH = maxDispH > 0 ? (std::min)(effH, maxDispH) : effH;
                    }
                } else {
                    targetW = shW;
                    targetH = shH;
                }
            } else {
                targetW = shW;
                targetH = shH;
            }
        } else if (hasUnion) {
            const uint32_t uW = static_cast<uint32_t>(unionRight - unionLeft);
            const uint32_t uH = static_cast<uint32_t>(unionBottom - unionTop);
            if (taskLayers.size() == 1) {
                targetW = (std::min)(uW, primaryW);
                targetH = (std::min)(uH, primaryH);
            } else {
                targetW = maxDispW > 0 ? (std::min)(uW, maxDispW) : uW;
                targetH = maxDispH > 0 ? (std::min)(uH, maxDispH) : uH;
            }
        }

        win->androidLeft.store(canvasLeft, std::memory_order_release);
        win->androidTop.store(canvasTop, std::memory_order_release);
        win->androidRight.store(canvasLeft + static_cast<int32_t>(targetW), std::memory_order_release);
        win->androidBottom.store(canvasTop + static_cast<int32_t>(targetH), std::memory_order_release);

        // Maximize / Restore Transition Gate:
        // Hold off presenting half-baked intermediate Android frames (e.g. old 522x698 Activity
        // stamped onto the top-left of a newly enlarged 1920x1048 black/stretched display before
        // UpdateAndroidWindow completes!) until Android delivers a genuine full-bounds frame.
        bool deferPresentForResizeGate = false;
        bool checkGrowMarginOnRelease = false;
        uint32_t gatePrevW = 0;
        uint32_t gatePrevH = 0;
        if (win->resizeGateActive.load(std::memory_order_acquire)) {
            const uint64_t gateAge = GetTickCount64() - win->resizeGateStartTick.load(std::memory_order_acquire);
            const uint32_t gTargetW = win->resizeGateTargetW.load(std::memory_order_acquire);
            const uint32_t gTargetH = win->resizeGateTargetH.load(std::memory_order_acquire);
            gatePrevW = win->resizeGatePrevW.load(std::memory_order_acquire);
            gatePrevH = win->resizeGatePrevH.load(std::memory_order_acquire);

            if (gateAge >= 750) {
                win->resizeGateActive.store(false, std::memory_order_release);
                UpdateVisualScaleLocked(*win);
            } else {
                const bool sizeMatchesTarget =
                    (std::abs(static_cast<int32_t>(targetW) - static_cast<int32_t>(gTargetW)) <= 16 &&
                     std::abs(static_cast<int32_t>(targetH) - static_cast<int32_t>(gTargetH)) <= 16);
                const bool isGrow = (gTargetW > gatePrevW + 32 || gTargetH > gatePrevH + 32);
                const bool isShrink = (gTargetW + 32 < gatePrevW || gTargetH + 32 < gatePrevH);
                const uint64_t minHoldMs = isGrow ? 60ULL : 40ULL;

                bool hasStaleActivityLayer = false;
                for (const auto& item : taskLayers) {
                    if (item.meta.origTaskId > 2 && item.meta.right > item.meta.left && item.meta.bottom > item.meta.top) {
                        const uint32_t iw = static_cast<uint32_t>(item.meta.right - item.meta.left);
                        const uint32_t ih = static_cast<uint32_t>(item.meta.bottom - item.meta.top);
                        uint32_t bufW = iw;
                        uint32_t bufH = ih;
                        if (item.synced && item.synced->cached && item.synced->cached->tex) {
                            bufW = item.synced->cached->desc.Width;
                            bufH = item.synced->cached->desc.Height;
                        }
                        if (isGrow && ((gTargetW > gatePrevW + 32 && (iw <= gatePrevW + 24 || bufW <= gatePrevW + 24)) ||
                                       (gTargetH > gatePrevH + 32 && (ih <= gatePrevH + 24 || bufH <= gatePrevH + 24)))) {
                            hasStaleActivityLayer = true;
                            break;
                        }
                        if (isShrink && ((gTargetW + 32 < gatePrevW && iw >= gatePrevW - 24) ||
                                         (gTargetH + 32 < gatePrevH && ih >= gatePrevH - 24))) {
                            hasStaleActivityLayer = true;
                            break;
                        }
                    }
                }

                if (gateAge < minHoldMs || !sizeMatchesTarget || hasStaleActivityLayer) {
                    deferPresentForResizeGate = true;
                } else if (isGrow) {
                    // Frame size matches new maximized bounds after relayout window:
                    // still verify SurfaceFlinger client_target right/bottom margin isn't pure black void!
                    checkGrowMarginOnRelease = true;
                } else {
                    win->resizeGateActive.store(false, std::memory_order_release);
                    UpdateVisualScaleLocked(*win);
                }
            }
        }
        if (deferPresentForResizeGate) {
            continue;
        }

        const DXGI_FORMAT targetFmt = primaryFmt;
        {
            std::lock_guard scLock(win->scMutex);
            if (!win->hwnd) {
                continue;
            }

            // Direct Zero-Intermediate-Copy GPU Fast Path:
            // Blit directly from sharedTex -> SwapChain backBuffer in 1 single GPU DMA op
            // instead of sharedTex -> canvasTex -> backBuffer (halves GPU copy latency & bandwidth)!
            // Applies to:
            //   (a) Single full-bounds device/client layer, OR
            //   (b) Multiple SurfaceFlinger client_layers sharing the same client_target texture
            //       whose union covers the full window bounds (e.g. two-pane Settings, dialogs).
            bool usedDirectFastPath = false;
            bool canDirectBlit = false;
            uint32_t directSrcX = 0;
            uint32_t directSrcY = 0;
            ID3D11Texture2D* directSrcTex = nullptr;

            if (taskLayers.size() == 1 && taskLayers[0].synced && taskLayers[0].synced->cached && taskLayers[0].synced->cached->tex) {
                const auto& item = taskLayers[0];
                const D3D11_TEXTURE2D_DESC& itemDesc = item.synced->cached->desc;
                const bool hasItemRect = (item.meta.right > item.meta.left && item.meta.bottom > item.meta.top);
                const int32_t relX = hasItemRect ? (item.meta.left - canvasLeft) : 0;
                const int32_t relY = hasItemRect ? (item.meta.top - canvasTop) : 0;
                const int32_t itemRectW = hasItemRect ? (item.meta.right - item.meta.left) : static_cast<int32_t>(targetW);
                const int32_t itemRectH = hasItemRect ? (item.meta.bottom - item.meta.top) : static_cast<int32_t>(targetH);
                const uint32_t srcX = (item.meta.hasCrop && item.meta.cropLeft > 0.0f)
                    ? (std::min)(static_cast<uint32_t>(item.meta.cropLeft), itemDesc.Width - 1u) : 0u;
                const uint32_t srcY = (item.meta.hasCrop && item.meta.cropTop > 0.0f)
                    ? (std::min)(static_cast<uint32_t>(item.meta.cropTop), itemDesc.Height - 1u) : 0u;
                const bool cropCovers = !item.meta.hasCrop ||
                    ((item.meta.cropRight - item.meta.cropLeft) >= static_cast<float>(targetW) - 1.0f &&
                     (item.meta.cropBottom - item.meta.cropTop) >= static_cast<float>(targetH) - 1.0f);
                if (relX == 0 && relY == 0 &&
                    itemDesc.Format == NormalizeSwapChainFormat(targetFmt) &&
                    itemRectW >= static_cast<int32_t>(targetW) && itemRectH >= static_cast<int32_t>(targetH) &&
                    cropCovers &&
                    (itemDesc.Width - srcX) >= targetW && (itemDesc.Height - srcY) >= targetH) {
                    canDirectBlit = true;
                    directSrcX = srcX;
                    directSrcY = srcY;
                    directSrcTex = item.synced->cached->tex;
                }
            } else if (hasUnion && !taskLayers.empty() && taskLayers[0].synced && taskLayers[0].synced->cached && taskLayers[0].synced->cached->tex) {
                bool allSameClientTarget = true;
                const uint64_t commonHandle = taskLayers[0].meta.textureHandle;
                for (const auto& item : taskLayers) {
                    if (!item.meta.isClientLayer || item.meta.textureHandle == 0 || item.meta.textureHandle != commonHandle) {
                        allSameClientTarget = false;
                        break;
                    }
                }
                if (allSameClientTarget &&
                    unionLeft == canvasLeft && unionTop == canvasTop &&
                    static_cast<uint32_t>(unionRight - unionLeft) == targetW &&
                    static_cast<uint32_t>(unionBottom - unionTop) == targetH &&
                    canvasLeft >= 0 && canvasTop >= 0) {
                    const D3D11_TEXTURE2D_DESC& itemDesc = taskLayers[0].synced->cached->desc;
                    const uint32_t sx = static_cast<uint32_t>(canvasLeft);
                    const uint32_t sy = static_cast<uint32_t>(canvasTop);
                    if (sx + targetW <= itemDesc.Width && sy + targetH <= itemDesc.Height) {
                        canDirectBlit = true;
                        directSrcX = sx;
                        directSrcY = sy;
                        directSrcTex = taskLayers[0].synced->cached->tex;
                    }
                }
            }

            const bool holdingForSplashOrReveal =
                win->pendingSplashMorph.load(std::memory_order_acquire) ||
                win->revealActive.load(std::memory_order_acquire) ||
                win->minimized.load(std::memory_order_acquire);

            // Keep SwapChain locked to the exact Win32 Android content rect (dcompScale == 1.0x!) when
            // not actively drag-resizing, so Maximize/Restore transitions NEVER have a 1-frame DComp scale
            // vs SwapChain buffer-size race (zero mini-screen flash on Grow OR Shrink!).
            uint32_t scTargetW = targetW;
            uint32_t scTargetH = targetH;
            if (!holdingForSplashOrReveal && !win->resizing && win->hwnd && IsWindow(win->hwnd)) {
                RECT contentRc{};
                if (GetAndroidContentRect(win->hwnd, *win, contentRc)) {
                    const int cw = contentRc.right - contentRc.left;
                    const int ch = contentRc.bottom - contentRc.top;
                    if (cw >= 160 && ch >= 120) {
                        scTargetW = static_cast<uint32_t>(cw);
                        scTargetH = static_cast<uint32_t>(ch);
                    }
                }
            }

            if (!holdingForSplashOrReveal && canDirectBlit && directSrcTex) {
                if (checkGrowMarginOnRelease) {
                    std::lock_guard ctxLock(d3dContextMutex_);
                    if (IsGrowMarginPureBlackLocked(directSrcTex, targetW, targetH, gatePrevW, gatePrevH)) {
                        continue; // Top-left mini-screen inside black framebuffer -> hold!
                    }
                    win->resizeGateActive.store(false, std::memory_order_release);
                }
                if (EnsureSwapChainLocked(*win, targetW, targetH, targetFmt)) {
                    if (win->frameLatencyWaitable) {
                        WaitForSingleObject(win->frameLatencyWaitable, 1);
                    }
                    ID3D11Texture2D* backBuf = nullptr;
                    if (SUCCEEDED(win->swapChain->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&backBuf))) && backBuf) {
                        D3D11_BOX box{directSrcX, directSrcY, 0, directSrcX + targetW, directSrcY + targetH, 1};
                        const bool keepCanvasFresh = EnsureCanvasLocked(*win, targetW, targetH, targetFmt);
                        {
                            std::lock_guard ctxLock(d3dContextMutex_);
                            context_->CopySubresourceRegion(backBuf, 0, 0, 0, 0, directSrcTex, 0, &box);
                            if (keepCanvasFresh && win->canvasTex) {
                                context_->CopySubresourceRegion(win->canvasTex, 0, 0, 0, 0, directSrcTex, 0, &box);
                            }
                            SampleFrameNonBlack(backBuf, targetW, targetH, false);
                        }
                        backBuf->Release();
                        usedDirectFastPath = true;
                        ++perfDirectBlitCount_;
                    }
                }
            }

            if (usedDirectFastPath) {
                pendingPresents.push_back({taskId, win, targetW, targetH, targetFmt, true});
                continue;
            }

            if (!EnsureCanvasLocked(*win, targetW, targetH, targetFmt)) {
                continue;
            }
            {
                std::lock_guard ctxLock(d3dContextMutex_);
                // Clear stale canvas pixels whenever incoming layers do NOT cover the full targetW x targetH
                // (prevents an old maximized 1920x1049 frame from ever ghosting behind a newly restored 1280x720 frame!).
                const bool unionCoversTarget =
                    hasUnion &&
                    unionLeft <= canvasLeft + 2 &&
                    unionTop <= canvasTop + 2 &&
                    (unionRight - canvasLeft) >= static_cast<int32_t>(targetW) - 2 &&
                    (unionBottom - canvasTop) >= static_cast<int32_t>(targetH) - 2;
                if (!unionCoversTarget && win->canvasRtv) {
                    const float kClear[4] = {0.0f, 0.0f, 0.0f, 1.0f};
                    context_->ClearRenderTargetView(win->canvasRtv, kClear);
                }
                // When compositing a partial-rect bottom SurfaceView underneath a full-window Activity layer,
                // clear canvasRtv to opaque black first so scrolling/shrinking an inline trailer card never
                // leaves ghost video frames behind transparent areas of the Activity layer!
                if (taskLayers.size() > 1 && win->canvasRtv && taskLayers.front().meta.origTaskId <= 2) {
                    const auto& topItem = taskLayers.back();
                    const bool topCoversFull =
                        (topItem.meta.origTaskId > 2 &&
                         topItem.meta.right > topItem.meta.left &&
                         topItem.meta.bottom > topItem.meta.top &&
                         (topItem.meta.right - topItem.meta.left) >= static_cast<int32_t>(targetW) - 8 &&
                         (topItem.meta.bottom - topItem.meta.top) >= static_cast<int32_t>(targetH) - 8);
                    if (topCoversFull) {
                        const float kBlack[4] = {0.0f, 0.0f, 0.0f, 1.0f};
                        context_->ClearRenderTargetView(win->canvasRtv, kBlack);
                    }
                }
                for (size_t i = 0; i < taskLayers.size(); ++i) {
                    const auto& item = taskLayers[i];
                    ID3D11ShaderResourceView* layerSrv = nullptr;
                    ID3D11Texture2D* layerTex = nullptr;
                    uint32_t texW = 0;
                    uint32_t texH = 0;
                    if (item.snapshot && item.snapshot->hasSnapshot && item.snapshot->snapshotSrv && item.snapshot->snapshotTex) {
                        layerSrv = item.snapshot->snapshotSrv;
                        layerTex = item.snapshot->snapshotTex;
                        texW = item.snapshot->snapshotW;
                        texH = item.snapshot->snapshotH;
                    } else if (item.synced && item.synced->cached && item.synced->cached->tex) {
                        layerSrv = item.synced->cached->srv;
                        layerTex = item.synced->cached->tex;
                        texW = item.synced->cached->desc.Width;
                        texH = item.synced->cached->desc.Height;
                    }
                    if (!layerTex || texW == 0 || texH == 0) {
                        continue;
                    }
                    const bool hasItemRect = (item.meta.right > item.meta.left && item.meta.bottom > item.meta.top);
                    const int32_t relX = hasItemRect ? (item.meta.left - canvasLeft) : 0;
                    const int32_t relY = hasItemRect ? (item.meta.top - canvasTop) : 0;
                    const int32_t dstW = hasItemRect ? (item.meta.right - item.meta.left) : static_cast<int32_t>(targetW);
                    const int32_t dstH = hasItemRect ? (item.meta.bottom - item.meta.top) : static_cast<int32_t>(targetH);
                    if (dstW <= 0 || dstH <= 0) {
                        continue;
                    }

                    const float cropL = (item.meta.hasCrop && item.meta.cropRight > item.meta.cropLeft)
                        ? (std::clamp)(item.meta.cropLeft, 0.0f, static_cast<float>(texW))
                        : 0.0f;
                    const float cropT = (item.meta.hasCrop && item.meta.cropBottom > item.meta.cropTop)
                        ? (std::clamp)(item.meta.cropTop, 0.0f, static_cast<float>(texH))
                        : 0.0f;
                    const float cropR = (item.meta.hasCrop && item.meta.cropRight > item.meta.cropLeft)
                        ? (std::clamp)(item.meta.cropRight, cropL, static_cast<float>(texW))
                        : static_cast<float>(texW);
                    const float cropB = (item.meta.hasCrop && item.meta.cropBottom > item.meta.cropTop)
                        ? (std::clamp)(item.meta.cropBottom, cropT, static_cast<float>(texH))
                        : static_cast<float>(texH);

                    const float invW = 1.0f / static_cast<float>(texW);
                    const float invH = 1.0f / static_cast<float>(texH);
                    const float u0 = cropL * invW;
                    const float v0 = cropT * invH;
                    const float u1 = cropR * invW;
                    const float v1 = cropB * invH;

                    // Full-canvas bottom layer (e.g. Chrome SurfaceView#40) renders opaque so stale pixels
                    // are cleared and RGBX buffers with alpha=0 display cleanly; all overlaid or partial
                    // layers (e.g. Chrome Main#35 address bar with transparent tab/content cutouts) blend
                    // via Premultiplied SRC_OVER (ONE / INV_SRC_ALPHA)!
                    const bool coversFullCanvas =
                        (relX <= 0 && relY <= 0 &&
                         relX + dstW >= static_cast<int32_t>(targetW) &&
                         relY + dstH >= static_cast<int32_t>(targetH));
                    const bool forceOpaque =
                        (i == 0 && (coversFullCanvas || item.meta.origTaskId <= 2)) ||
                        (item.meta.origTaskId <= 2 && coversFullCanvas);

                    if (layerSrv && DrawLayerToCanvasLocked(
                            *win, layerSrv,
                            u0, v0, u1, v1,
                            relX, relY, dstW, dstH,
                            targetW, targetH,
                            forceOpaque)) {
                        continue;
                    }

                    // Fallback if a shared texture lacks SRV bind support: direct subresource copy.
                    uint32_t srcX = static_cast<uint32_t>(cropL);
                    uint32_t srcY = static_cast<uint32_t>(cropT);
                    int32_t dstX = relX;
                    int32_t dstY = relY;
                    if (dstX < 0) {
                        srcX += static_cast<uint32_t>(-dstX);
                        dstX = 0;
                    }
                    if (dstY < 0) {
                        srcY += static_cast<uint32_t>(-dstY);
                        dstY = 0;
                    }
                    if (srcX >= texW || srcY >= texH ||
                        static_cast<uint32_t>(dstX) >= targetW || static_cast<uint32_t>(dstY) >= targetH) {
                        continue;
                    }
                    const uint32_t availSrcW = texW - srcX;
                    const uint32_t availSrcH = texH - srcY;
                    const uint32_t desiredW = (std::min)(static_cast<uint32_t>(dstW), availSrcW);
                    const uint32_t desiredH = (std::min)(static_cast<uint32_t>(dstH), availSrcH);
                    const uint32_t copyW = (std::min)(desiredW, targetW - static_cast<uint32_t>(dstX));
                    const uint32_t copyH = (std::min)(desiredH, targetH - static_cast<uint32_t>(dstY));
                    if (copyW > 0 && copyH > 0) {
                        D3D11_BOX box{srcX, srcY, 0, srcX + copyW, srcY + copyH, 1};
                        context_->CopySubresourceRegion(
                            win->canvasTex, 0,
                            static_cast<UINT>(dstX), static_cast<UINT>(dstY), 0,
                            layerTex, 0, &box);
                    }
                }
            }
            if (checkGrowMarginOnRelease && win->canvasTex) {
                std::lock_guard ctxLock(d3dContextMutex_);
                if (IsGrowMarginPureBlackLocked(win->canvasTex, targetW, targetH, gatePrevW, gatePrevH)) {
                    continue; // Top-left mini-screen inside black 1920x1048 canvas -> hold!
                }
                win->resizeGateActive.store(false, std::memory_order_release);
                UpdateVisualScaleLocked(*win);
            }
            pendingPresents.push_back({taskId, win, targetW, targetH, targetFmt, false});
        }
    }

    // Phase 2: Release ALL shared KeyedMutexes (Key 0) and signal fences IMMEDIATELY after
    // copying into our private VRAM canvasTex, BEFORE calling SwapChain::Present()!
    // This lets gfxstream_backend.dll immediately begin rendering the next frame in parallel.
    for (auto& kv : syncedPool) {
        auto& st = kv.second;
        if (st.fence) {
            std::lock_guard ctxLock(d3dContextMutex_);
            context_->Signal(st.fence, st.fenceVal + 1);
            st.fence->Release();
        }
        if (st.mutexAcquired && st.cached && st.cached->mutex) {
            st.cached->mutex->ReleaseSync(0);
        }
    }

    // Phase 3: Blit each complete persistent canvas to its triple-buffered SwapChain and Present(0, 0).
    bool anyOk = false;
    uint32_t lastPresentedW = 0;
    uint32_t lastPresentedH = 0;

    for (auto& pp : pendingPresents) {
        const std::shared_ptr<TaskWindow>& win = pp.win;
        bool taskOk = false;
        {
            std::lock_guard scLock(win->scMutex);
            if (win->pendingSplashMorph.load(std::memory_order_acquire)) {
                // Single-HWND splash/morph still owns the HWND via Direct2D: keep live Chrome frame
                // fresh in win->canvasTex and notify splash once a verified non-black frame arrives!
                if (win->canvasTex) {
                    {
                        std::lock_guard ctxLock(d3dContextMutex_);
                        SampleFrameNonBlack(win->canvasTex, pp.targetW, pp.targetH, false);
                    }
                    if (nonBlackSeen_.load(std::memory_order_acquire)) {
                        UiCommand readyCmd{};
                        readyCmd.type = UiCmdType::SplashAppReady;
                        readyCmd.taskId = pp.taskId;
                        PostUiCommand(std::move(readyCmd));
                    }
                }
                continue;
            }
            if (win->revealActive.load(std::memory_order_acquire)) {
                // Live HLSL bottom-up reveal shader on UI thread is actively sampling win->canvasTex at 120Hz!
                anyOk = true;
                lastPresentedW = pp.targetW;
                lastPresentedH = pp.targetH;
                continue;
            }
            if (win->minimized.load(std::memory_order_acquire) || (win->hwnd && IsIconic(win->hwnd))) {
                // Keep the last crisp SwapChain frame frozen during Windows 11's minimize animation
                // (Phase 2 already released all shared KeyedMutexes/fences so gfxstream never stalls).
                continue;
            }
            const UINT presentFlags = win->allowTearing ? DXGI_PRESENT_ALLOW_TEARING : 0u;
            if (pp.alreadyCopiedToBackBuf && win->swapChain) {
                HRESULT hr = E_FAIL;
                {
                    std::lock_guard ctxLock(d3dContextMutex_);
                    hr = win->swapChain->Present(0, presentFlags);
                    if (FAILED(hr) && presentFlags != 0u) {
                        hr = win->swapChain->Present(0, 0);
                    }
                }
                if (FAILED(hr)) {
                    NoteDeviceRemovedIfNeeded(hr, L"PresentDirect");
                }
                taskOk = SUCCEEDED(hr);
                if (taskOk) {
                    UpdateVisualScaleLocked(*win);
                }
            } else if (win->hwnd && win->canvasTex) {
                if (EnsureSwapChainLocked(*win, pp.targetW, pp.targetH, pp.targetFmt)) {
                    if (win->frameLatencyWaitable) {
                        WaitForSingleObject(win->frameLatencyWaitable, 1);
                    }
                    ID3D11Texture2D* backBuf = nullptr;
                    if (SUCCEEDED(win->swapChain->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&backBuf))) && backBuf) {
                        bool blitted = false;
                        {
                            std::lock_guard ctxLock(d3dContextMutex_);
                            if (NormalizeSwapChainFormat(win->canvasFmt) == win->scFormat &&
                                win->canvasW >= pp.targetW && win->canvasH >= pp.targetH &&
                                win->allocatedScW >= pp.targetW && win->allocatedScH >= pp.targetH) {
                                D3D11_BOX box{0, 0, 0, pp.targetW, pp.targetH, 1};
                                context_->CopySubresourceRegion(backBuf, 0, 0, 0, 0, win->canvasTex, 0, &box);
                                blitted = true;
                            } else if (win->canvasSrv) {
                                blitted = BlitSrvToBackBufferLocked(backBuf, win->canvasSrv, win->canvasW, win->canvasH, pp.targetW, pp.targetH, lastThemeDark_);
                            }
                            SampleFrameNonBlack(win->canvasTex, pp.targetW, pp.targetH, false);
                        }
                        backBuf->Release();
                        if (blitted) {
                            HRESULT hr = E_FAIL;
                            {
                                std::lock_guard ctxLock(d3dContextMutex_);
                                hr = win->swapChain->Present(0, presentFlags);
                                if (FAILED(hr) && presentFlags != 0u) {
                                    hr = win->swapChain->Present(0, 0);
                                }
                            }
                            if (FAILED(hr)) {
                                NoteDeviceRemovedIfNeeded(hr, L"PresentCanvas");
                            }
                            taskOk = SUCCEEDED(hr);
                            if (taskOk) {
                                UpdateVisualScaleLocked(*win);
                            }
                        }
                    }
                }
            }
        }
        if (taskOk) {
            anyOk = true;
            lastPresentedW = pp.targetW;
            lastPresentedH = pp.targetH;
            // Hold initial ShowWindow until VirtualDisplayManager has COMPLETELY finished BOUND
            // (wsaDisplayId switched off primary Display 0 onto EMU_display_N) AND the incoming
            // EMU_display_N frame matches the Win32 window's actual client dimensions (never
            // reveal a transient mid-migration 75% 960x540 freeform frame before `task resize` paints!).
            const uint64_t primWsa = primaryWsaDisplayId_.load(std::memory_order_acquire);
            const uint64_t winWsa = win->wsaDisplayId.load(std::memory_order_acquire);
            const bool boundOffPrimary = (primWsa == 0 || (winWsa != 0 && winWsa != primWsa));
            int32_t expectedW = win->shellRight.load(std::memory_order_acquire) - win->shellLeft.load(std::memory_order_acquire);
            int32_t expectedH = win->shellBottom.load(std::memory_order_acquire) - win->shellTop.load(std::memory_order_acquire);
            {
                std::lock_guard scLock(win->scMutex);
                if (win->hwnd && IsWindow(win->hwnd)) {
                    RECT cRc{};
                    if (GetAndroidContentRect(win->hwnd, *win, cRc) && (cRc.right - cRc.left) >= 160 && (cRc.bottom - cRc.top) >= 120) {
                        expectedW = (std::max)(expectedW, static_cast<int32_t>(cRc.right - cRc.left));
                        expectedH = (std::max)(expectedH, static_cast<int32_t>(cRc.bottom - cRc.top));
                    }
                }
            }
            const bool sizeSettled = (expectedW <= 0 || expectedH <= 0) ||
                (std::abs(static_cast<int32_t>(pp.targetW) - expectedW) <= 12 &&
                 std::abs(static_cast<int32_t>(pp.targetH) - expectedH) <= 12);
            const bool boundsSettled =
                (win->androidLeft.load(std::memory_order_acquire) == 0 &&
                 win->androidTop.load(std::memory_order_acquire) == 0 &&
                 boundOffPrimary &&
                 sizeSettled);
            if (win->hwcDisplayId.load(std::memory_order_acquire) > 0 &&
                boundsSettled &&
                win->allowShow.load(std::memory_order_acquire) &&
                !win->shown.exchange(true, std::memory_order_acq_rel)) {
                UiCommand showCmd{};
                showCmd.type = UiCmdType::Show;
                showCmd.taskId = pp.taskId;
                PostUiCommand(std::move(showCmd));
            }
        }
    }

    if (anyOk) {
        LARGE_INTEGER qpcEnd{};
        QueryPerformanceCounter(&qpcEnd);
        const uint64_t elapsedUs = qpcFreq.QuadPart > 0
            ? static_cast<uint64_t>((qpcEnd.QuadPart - qpcStart.QuadPart) * 1000000LL / qpcFreq.QuadPart)
            : 0ULL;
        const uint64_t nowTick = GetTickCount64();
        if (perfWindowStartTick_ == 0) {
            perfWindowStartTick_ = nowTick;
        }
        perfTotalPresentUs_ += elapsedUs;
        if (elapsedUs > perfMaxPresentUs_) perfMaxPresentUs_ = elapsedUs;
        ++perfFrameCount_;

        lastWidth_.store(lastPresentedW, std::memory_order_release);
        lastHeight_.store(lastPresentedH, std::memory_order_release);
        const uint64_t count = frameCount_.fetch_add(1, std::memory_order_acq_rel) + 1;
        if (count == 1 || (count % 120) == 0) {
            const uint64_t avgUs = perfFrameCount_ > 0 ? (perfTotalPresentUs_ / perfFrameCount_) : 0ULL;
            const uint64_t winMs = (std::max)(static_cast<uint64_t>(1), nowTick - perfWindowStartTick_);
            const double fps = static_cast<double>(perfFrameCount_) * 1000.0 / static_cast<double>(winMs);
            LogClientMessage(
                L"DisplayHost: presented GSK frame #%llu (tasks=%zu last=%ux%u avgPresentUs=%llu maxUs=%llu fps=%.1f directBlit=%u/%u tearing=%ls km1=%u km0=%u kmMiss=%u kmHidden=%u)",
                static_cast<unsigned long long>(count),
                perTask.size(),
                lastPresentedW,
                lastPresentedH,
                static_cast<unsigned long long>(avgUs),
                static_cast<unsigned long long>(perfMaxPresentUs_),
                fps,
                perfDirectBlitCount_,
                perfFrameCount_,
                dxgiTearingSupported_ ? L"ON" : L"OFF",
                perfKm1_,
                perfKm0_,
                perfKmMiss_,
                perfKmHidden_);
            perfWindowStartTick_ = nowTick;
            perfTotalPresentUs_ = 0;
            perfMaxPresentUs_ = 0;
            perfFrameCount_ = 0;
            perfDirectBlitCount_ = 0;
            perfKm1_ = 0;
            perfKm0_ = 0;
            perfKmMiss_ = 0;
            perfKmHidden_ = 0;
        }
    }
    return anyOk;
}

bool DisplayHost::PresentPixels(
    int32_t taskId,
    int32_t width,
    int32_t height,
    int32_t /*format*/,
    int32_t stride,
    const uint8_t* pixels,
    size_t size) noexcept {
    if (!running_.load(std::memory_order_acquire) || !device_ || !context_ || !pixels ||
        taskId <= 2 || width <= 0 || height <= 0 || stride <= 0) {
        return false;
    }

    const uint32_t uW = static_cast<uint32_t>(width);
    const uint32_t uH = static_cast<uint32_t>(height);
    const size_t rowBytes = static_cast<size_t>(stride) * 4u;
    if (size < rowBytes * uH) {
        return false;
    }

    std::shared_ptr<TaskWindow> win;
    {
        std::lock_guard lock(windowsMutex_);
        const auto it = windows_.find(taskId);
        if (it != windows_.end()) {
            win = it->second;
        }
    }
    if (!win) {
        return false;
    }

    bool ok = false;
    {
        std::lock_guard scLock(win->scMutex);
        if (win->hwnd && EnsureSwapChainLocked(*win, uW, uH, DXGI_FORMAT_R8G8B8A8_UNORM)) {
            ID3D11Texture2D* backBuf = nullptr;
            if (SUCCEEDED(win->swapChain->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&backBuf))) && backBuf) {
                D3D11_TEXTURE2D_DESC td{};
                td.Width = uW;
                td.Height = uH;
                td.MipLevels = 1;
                td.ArraySize = 1;
                td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                td.SampleDesc.Count = 1;
                td.Usage = D3D11_USAGE_DEFAULT;
                ID3D11Texture2D* uploadTex = nullptr;
                if (SUCCEEDED(device_->CreateTexture2D(&td, nullptr, &uploadTex)) && uploadTex) {
                    {
                        std::lock_guard ctxLock(d3dContextMutex_);
                        context_->UpdateSubresource(uploadTex, 0, nullptr, pixels, static_cast<UINT>(rowBytes), 0);
                        context_->CopySubresourceRegion(backBuf, 0, 0, 0, 0, uploadTex, 0, nullptr);
                        SampleFrameNonBlack(backBuf, uW, uH, false);
                    }
                    uploadTex->Release();
                    ok = SUCCEEDED(win->swapChain->Present(0, 0));
                }
                backBuf->Release();
            }
        }
    }

    if (ok) {
        lastWidth_.store(uW, std::memory_order_release);
        lastHeight_.store(uH, std::memory_order_release);
        frameCount_.fetch_add(1, std::memory_order_acq_rel);
        if (win->allowShow.load(std::memory_order_acquire) &&
            !win->shown.exchange(true, std::memory_order_acq_rel)) {
            UiCommand showCmd{};
            showCmd.type = UiCmdType::Show;
            showCmd.taskId = taskId;
            PostUiCommand(std::move(showCmd));
        }
    }
    return ok;
}

bool DisplayHost::SelfTestMultiLayerStress(ID3D11Device5* producerDevice, ID3D11DeviceContext4* producerCtx) noexcept {
    if (!producerDevice || !producerCtx) {
        return false;
    }

    constexpr uint32_t kW = 1280;
    constexpr uint32_t kH = 720;

    auto createSharedKeyedTex = [&](const std::vector<uint32_t>& initPixels,
                                    ID3D11Texture2D*& outTex,
                                    IDXGIKeyedMutex*& outKm,
                                    uint64_t& outHandle) -> bool {
        D3D11_TEXTURE2D_DESC td{};
        td.Width = kW;
        td.Height = kH;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        td.MiscFlags = D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;

        D3D11_SUBRESOURCE_DATA init{};
        init.pSysMem = initPixels.data();
        init.SysMemPitch = kW * 4u;
        if (FAILED(producerDevice->CreateTexture2D(&td, &init, &outTex)) || !outTex) {
            return false;
        }
        if (FAILED(outTex->QueryInterface(__uuidof(IDXGIKeyedMutex), reinterpret_cast<void**>(&outKm))) || !outKm) {
            outTex->Release();
            outTex = nullptr;
            return false;
        }
        IDXGIResource* res = nullptr;
        HANDLE sh = nullptr;
        if (FAILED(outTex->QueryInterface(__uuidof(IDXGIResource), reinterpret_cast<void**>(&res))) || !res ||
            FAILED(res->GetSharedHandle(&sh)) || !sh) {
            if (res) res->Release();
            outKm->Release();
            outTex->Release();
            outKm = nullptr;
            outTex = nullptr;
            return false;
        }
        res->Release();
        outHandle = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(sh));
        return true;
    };

    // Pack R8G8B8A8_UNORM pixel: byte0=R, byte1=G, byte2=B, byte3=A
    auto packRgba = [](uint8_t r, uint8_t g, uint8_t b, uint8_t a) -> uint32_t {
        return static_cast<uint32_t>(r) |
               (static_cast<uint32_t>(g) << 8) |
               (static_cast<uint32_t>(b) << 16) |
               (static_cast<uint32_t>(a) << 24);
    };

    // Layer 4 = Chrome SurfaceView(BLAST)#40 (y=0..40 Red Tab Bar, y=40..720 Green Webpage)
    std::vector<uint32_t> svPixels(kW * kH);
    for (uint32_t y = 0; y < kH; ++y) {
        const uint32_t c = (y < 40) ? packRgba(220, 40, 40, 255) : packRgba(30, 200, 60, 255);
        std::fill_n(svPixels.data() + y * kW, kW, c);
    }
    // Layer 2 = Chrome Main#35 (y=0..40 transparent cutout, y=40..98 White Address Bar, y=98..720 transparent)
    std::vector<uint32_t> mainPixels(kW * kH, packRgba(0, 0, 0, 0));
    for (uint32_t y = 40; y < 98; ++y) {
        std::fill_n(mainPixels.data() + y * kW, kW, packRgba(245, 245, 245, 255));
    }

    ID3D11Texture2D* svTex = nullptr;
    IDXGIKeyedMutex* svKm = nullptr;
    uint64_t svHandle = 0;
    ID3D11Texture2D* mainTex = nullptr;
    IDXGIKeyedMutex* mainKm = nullptr;
    uint64_t mainHandle = 0;

    if (!createSharedKeyedTex(svPixels, svTex, svKm, svHandle) ||
        !createSharedKeyedTex(mainPixels, mainTex, mainKm, mainHandle)) {
        if (svKm) svKm->Release();
        if (svTex) svTex->Release();
        if (mainKm) mainKm->Release();
        if (mainTex) mainTex->Release();
        return false;
    }

    // Producer (simulating gfxstream_backend.dll) holds Key 0 on both shared textures initially!
    if (svKm->AcquireSync(0, 1000) != S_OK || mainKm->AcquireSync(0, 1000) != S_OK) {
        svKm->Release(); svTex->Release();
        mainKm->Release(); mainTex->Release();
        return false;
    }
    producerCtx->Flush();

    DisplayHost disp;
    if (!disp.Start(producerDevice, producerCtx, 1920, 1080)) {
        svKm->ReleaseSync(0); mainKm->ReleaseSync(0);
        svKm->Release(); svTex->Release();
        mainKm->Release(); mainTex->Release();
        return false;
    }

    constexpr int32_t kTaskId = 104;
    disp.CreateOrUpdateTaskWindow(kTaskId, 100, 320, 180, 1600, 900, L"ChromeStress", "com.android.chrome", false);
    // Wait until UI thread creates the TaskWindow HWND
    for (int w = 0; w < 50 && !disp.FindTaskWindow(kTaskId); ++w) {
        Sleep(10);
    }

    GskLayerDesc svDesc{};
    svDesc.layerId = 4;
    svDesc.textureHandle = svHandle;
    svDesc.taskId = 0; // orphan child SurfaceView (WindowType=0)
    svDesc.left = 320; svDesc.top = 180; svDesc.right = 1600; svDesc.bottom = 900;
    svDesc.hasCrop = true;
    svDesc.cropLeft = 0.0f; svDesc.cropTop = 0.0f; svDesc.cropRight = 1280.0f; svDesc.cropBottom = 720.0f;

    GskLayerDesc mainDesc{};
    mainDesc.layerId = 2;
    mainDesc.textureHandle = mainHandle;
    mainDesc.taskId = kTaskId;
    mainDesc.left = 320; mainDesc.top = 180; mainDesc.right = 1600; mainDesc.bottom = 278;
    mainDesc.hasCrop = true;
    mainDesc.cropLeft = 0.0f; mainDesc.cropTop = 0.0f; mainDesc.cropRight = 1280.0f; mainDesc.cropBottom = 98.0f;

    D3D11_TEXTURE2D_DESC stDesc{};
    stDesc.Width = kW;
    stDesc.Height = kH;
    stDesc.MipLevels = 1;
    stDesc.ArraySize = 1;
    stDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    stDesc.SampleDesc.Count = 1;
    stDesc.Usage = D3D11_USAGE_STAGING;
    stDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D* readback = nullptr;
    disp.device_->CreateTexture2D(&stDesc, nullptr, &readback);

    auto verifyCanvasPixels = [&](int frameIdx) -> bool {
        if (!readback) return false;
        std::shared_ptr<TaskWindow> win;
        {
            std::lock_guard lock(disp.windowsMutex_);
            auto it = disp.windows_.find(kTaskId);
            if (it != disp.windows_.end()) win = it->second;
        }
        if (!win) return false;
        std::lock_guard scLock(win->scMutex);
        if (!win->canvasTex) return false;
        {
            std::lock_guard ctxLock(disp.d3dContextMutex_);
            disp.context_->CopyResource(readback, win->canvasTex);
            disp.context_->Flush();
            D3D11_MAPPED_SUBRESOURCE mapped{};
            if (FAILED(disp.context_->Map(readback, 0, D3D11_MAP_READ, 0, &mapped)) || !mapped.pData) {
                return false;
            }
            auto pixelAt = [&](uint32_t x, uint32_t y) -> uint32_t {
                const auto* row = reinterpret_cast<const uint32_t*>(
                    static_cast<const uint8_t*>(mapped.pData) + y * mapped.RowPitch);
                return row[x];
            };
            const uint32_t pTab = pixelAt(640, 20);   // Expect Red (220,40,40) from SurfaceView under Main cutout!
            const uint32_t pUrl = pixelAt(640, 70);   // Expect White (245,245,245) from Main#35 Address Bar!
            const uint32_t pWeb = pixelAt(640, 400);  // Expect Green (30,200,60) from SurfaceView Webpage!
            disp.context_->Unmap(readback, 0);

            auto r = [](uint32_t p) { return p & 0xFFu; };
            auto g = [](uint32_t p) { return (p >> 8) & 0xFFu; };
            auto b = [](uint32_t p) { return (p >> 16) & 0xFFu; };
            const bool tabOk = (r(pTab) > 200 && g(pTab) < 60 && b(pTab) < 60);
            const bool urlOk = (r(pUrl) > 230 && g(pUrl) > 230 && b(pUrl) > 230);
            const bool webOk = (r(pWeb) < 50 && g(pWeb) > 180 && b(pWeb) < 80);
            if (!tabOk || !urlOk || !webOk) {
                std::fwprintf(stderr,
                    L"[OpenWsaClient] FAIL MultiLayerStress frame=%d tab=0x%08X(%d) url=0x%08X(%d) web=0x%08X(%d)\n",
                    frameIdx, pTab, tabOk ? 1 : 0, pUrl, urlOk ? 1 : 0, pWeb, webOk ? 1 : 0);
                return false;
            }
        }
        return true;
    };

    bool passed = true;
    constexpr int kTotalFrames = 300;
    LARGE_INTEGER qf{}, t0{}, t1{};
    QueryPerformanceFrequency(&qf);
    QueryPerformanceCounter(&t0);

    for (int f = 0; f < kTotalFrames; ++f) {
        const bool sendBoth = (f == 0 || (f % 50) == 0);
        const bool sendMainOnly = (!sendBoth && (f % 2) == 0); // simulates rapid mouse hover on Address Bar!
        const bool sendSvOnly = (!sendBoth && (f % 2) == 1);   // simulates webpage scroll while Address Bar is idle!

        std::vector<GskLayerDesc> frame;
        if (sendBoth) {
            svKm->ReleaseSync(1);
            mainKm->ReleaseSync(1);
            frame.push_back(svDesc);
            frame.push_back(mainDesc);
        } else if (sendMainOnly) {
            // CRITICAL: producer KEEPS Key 0 LOCKED on svKm while only mainKm updates!
            mainKm->ReleaseSync(1);
            frame.push_back(mainDesc);
        } else {
            // CRITICAL: producer KEEPS Key 0 LOCKED on mainKm while only svKm updates!
            svKm->ReleaseSync(1);
            frame.push_back(svDesc);
        }

        if (!disp.PresentGskLayers(frame)) {
            std::fwprintf(stderr, L"[OpenWsaClient] FAIL MultiLayerStress PresentGskLayers returned false at frame=%d\n", f);
            passed = false;
            break;
        }

        // Verify producer IMMEDIATELY gets Key 0 back (no 100ms gfxstream stall!)
        if (sendBoth || sendSvOnly) {
            if (svKm->AcquireSync(0, 20) != S_OK) {
                std::fwprintf(stderr, L"[OpenWsaClient] FAIL MultiLayerStress svKm Key 0 stall at frame=%d\n", f);
                passed = false;
                break;
            }
        }
        if (sendBoth || sendMainOnly) {
            if (mainKm->AcquireSync(0, 20) != S_OK) {
                std::fwprintf(stderr, L"[OpenWsaClient] FAIL MultiLayerStress mainKm Key 0 stall at frame=%d\n", f);
                passed = false;
                break;
            }
        }

        if (f == 0 || f == 1 || f == 2 || (f % 15) == 0 || f == kTotalFrames - 1) {
            if (!verifyCanvasPixels(f)) {
                passed = false;
                break;
            }
        }
    }

    // Phase 2 of stress test: Right-click Context Menu Popup (mixed DEVICE SurfaceView + CLIENT client_target!)
    // Reproduces BOTH:
    //   - Paused video + right-click: ONLY client_target arrives (transparent everywhere except popup & URL bar)
    //     while producer holds Key 0 locked on SurfaceView -> must NOT turn black!
    //   - Playing video + right-click: alternates [client_target only] and [SurfaceView + client_target] for 100 frames
    //     -> must NOT flicker, 0 kmMiss!
    if (passed) {
        constexpr uint32_t kDispW = 1920;
        constexpr uint32_t kDispH = 1080;
        std::vector<uint32_t> clientPixels(kDispW * kDispH, packRgba(0, 0, 0, 0));
        // Inside task window [320,180..1600,900]:
        //   - Address bar at display y=220..278 (local y=40..98): White (245,245,245,255)
        //   - Right-click popup at display x=860..1060, y=430..530 (local x=540..740, y=250..350): Blue-gray (60,120,220,255)
        for (uint32_t y = 220; y < 278; ++y) {
            std::fill_n(clientPixels.data() + y * kDispW + 320, 1280, packRgba(245, 245, 245, 255));
        }
        for (uint32_t y = 430; y < 530; ++y) {
            std::fill_n(clientPixels.data() + y * kDispW + 860, 200, packRgba(60, 120, 220, 255));
        }

        D3D11_TEXTURE2D_DESC ctd{};
        ctd.Width = kDispW;
        ctd.Height = kDispH;
        ctd.MipLevels = 1;
        ctd.ArraySize = 1;
        ctd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        ctd.SampleDesc.Count = 1;
        ctd.Usage = D3D11_USAGE_DEFAULT;
        ctd.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        ctd.MiscFlags = D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;
        D3D11_SUBRESOURCE_DATA cinit{clientPixels.data(), kDispW * 4u, 0};

        ID3D11Texture2D* ctTex = nullptr;
        IDXGIKeyedMutex* ctKm = nullptr;
        IDXGIResource* ctRes = nullptr;
        HANDLE ctHandleRaw = nullptr;
        if (FAILED(producerDevice->CreateTexture2D(&ctd, &cinit, &ctTex)) || !ctTex ||
            FAILED(ctTex->QueryInterface(__uuidof(IDXGIKeyedMutex), reinterpret_cast<void**>(&ctKm))) || !ctKm ||
            FAILED(ctTex->QueryInterface(__uuidof(IDXGIResource), reinterpret_cast<void**>(&ctRes))) || !ctRes ||
            FAILED(ctRes->GetSharedHandle(&ctHandleRaw)) || !ctHandleRaw ||
            ctKm->AcquireSync(0, 1000) != S_OK) {
            if (ctRes) ctRes->Release();
            if (ctKm) ctKm->Release();
            if (ctTex) ctTex->Release();
            passed = false;
        } else {
            ctRes->Release();
            const uint64_t ctHandle = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ctHandleRaw));
            GskLayerDesc cliMain{};
            cliMain.textureHandle = ctHandle;
            cliMain.taskId = kTaskId;
            cliMain.isClientLayer = true;
            cliMain.left = 320; cliMain.top = 180; cliMain.right = 1600; cliMain.bottom = 900;
            cliMain.hasCrop = true;
            cliMain.cropLeft = 320.0f; cliMain.cropTop = 180.0f; cliMain.cropRight = 1600.0f; cliMain.cropBottom = 900.0f;

            GskLayerDesc cliPopup = cliMain;
            cliPopup.left = 860; cliPopup.top = 430; cliPopup.right = 1060; cliPopup.bottom = 530;
            cliPopup.cropLeft = 860.0f; cliPopup.cropTop = 430.0f; cliPopup.cropRight = 1060.0f; cliPopup.cropBottom = 530.0f;

            for (int f = 0; f < 100; ++f) {
                const bool playingTick = ((f % 2) == 1);
                std::vector<GskLayerDesc> frame;
                if (playingTick) {
                    svKm->ReleaseSync(1);
                    frame.push_back(svDesc);
                }
                ctKm->ReleaseSync(1);
                frame.push_back(cliMain);
                frame.push_back(cliPopup);

                if (!disp.PresentGskLayers(frame)) {
                    passed = false;
                    break;
                }
                if (playingTick && svKm->AcquireSync(0, 20) != S_OK) {
                    passed = false;
                    break;
                }
                if (ctKm->AcquireSync(0, 20) != S_OK) {
                    passed = false;
                    break;
                }
                if (f == 0 || f == 1 || f == 50 || f == 99) {
                    if (!verifyCanvasPixels(300 + f)) {
                        passed = false;
                        break;
                    }
                    // Also assert popup pixel at (640, 300) is Blue-gray (60,120,220) on top of green webpage!
                    std::shared_ptr<TaskWindow> win;
                    {
                        std::lock_guard lock(disp.windowsMutex_);
                        auto it = disp.windows_.find(kTaskId);
                        if (it != disp.windows_.end()) win = it->second;
                    }
                    if (!win || !readback) { passed = false; break; }
                    std::lock_guard scLock(win->scMutex);
                    std::lock_guard ctxLock(disp.d3dContextMutex_);
                    disp.context_->CopyResource(readback, win->canvasTex);
                    disp.context_->Flush();
                    D3D11_MAPPED_SUBRESOURCE mapped{};
                    if (FAILED(disp.context_->Map(readback, 0, D3D11_MAP_READ, 0, &mapped)) || !mapped.pData) {
                        passed = false;
                        break;
                    }
                    const auto* row = reinterpret_cast<const uint32_t*>(
                        static_cast<const uint8_t*>(mapped.pData) + 300u * mapped.RowPitch);
                    const uint32_t pPop = row[640];
                    disp.context_->Unmap(readback, 0);
                    const uint32_t pr = pPop & 0xFFu;
                    const uint32_t pg = (pPop >> 8) & 0xFFu;
                    const uint32_t pb = (pPop >> 16) & 0xFFu;
                    if (!(pr < 80 && pg > 100 && pg < 140 && pb > 200)) {
                        std::fwprintf(stderr, L"[OpenWsaClient] FAIL RightClickPopupStress frame=%d popup=0x%08X\n", f, pPop);
                        passed = false;
                        break;
                    }
                }
            }
            ctKm->ReleaseSync(0);
            ctKm->Release();
            ctTex->Release();
        }
    }

    QueryPerformanceCounter(&t1);
    const double totalMs = (qf.QuadPart > 0)
        ? (static_cast<double>(t1.QuadPart - t0.QuadPart) * 1000.0 / static_cast<double>(qf.QuadPart))
        : 0.0;
    const uint32_t misses = disp.perfKmMiss_;
    if (passed && misses != 0) {
        std::fwprintf(stderr, L"[OpenWsaClient] FAIL MultiLayerStress kmMiss=%u (expected 0)\n", misses);
        passed = false;
    }
    if (passed) {
        std::wprintf(L"  MultiLayer+RightClick stress    PASSED (400 frames, kmMiss=0, avg=%.2fms/frame)\n",
            totalMs / static_cast<double>(kTotalFrames + 100));
    }

    if (readback) readback->Release();
    disp.DestroyLayer(4);
    disp.DestroyLayer(2);
    disp.DestroyTaskWindow(kTaskId);
    disp.Stop();

    svKm->ReleaseSync(0);
    mainKm->ReleaseSync(0);
    svKm->Release();
    svTex->Release();
    mainKm->Release();
    mainTex->Release();
    return passed;
}

} // namespace openwsa::client
