#include "A17Preview.h"
#include "AppsSyncHost.h"
#include "BootSplashWindow.h"
#include "CliDispatch.h"
#include "ClientSysUiBridge.h"
#include "DeviceHostIpcClient.h"
#include "DisplayHost.h"
#include "WsaClientComServer.h"
#include "WsaClientInterfaces.h"
#include "../Common/ClientLog.h"
#include "../Common/OpenWsaI18n.h"

#include <Windows.h>
#include <appmodel.h>
#include <sddl.h>
#include <shellapi.h>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <thread>

#pragma comment(lib, "shell32.lib")

using namespace openwsa::client;

namespace {

constexpr const wchar_t* kClientIpcPipeName = L"\\\\.\\pipe\\OpenWsaClientIpc";
constexpr const wchar_t* kServiceCtrlPipeName = L"\\\\.\\pipe\\OpenWsaServiceCtrl";

HANDLE g_stopEvent = nullptr;
std::atomic<bool> g_explicitShutdown{false};
std::atomic<int> g_pendingRecoveryChoice{0}; // 1=bootloader, 2=recovery
std::atomic<int> g_lifeCycleMode{1};         // 0=Continuous, 1=OnDemand, 2=PartiallyRunning
std::atomic<bool> g_vmPaused{false};
std::atomic<uint64_t> g_lastWakeActivityTickMs{0};

DWORD ReadWsaClientRegDword(const wchar_t* name, DWORD fallback) noexcept {
    DWORD val = fallback;
    DWORD sz = sizeof(val);
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\WSA", name,
            RRF_RT_REG_DWORD, nullptr, &val, &sz) == ERROR_SUCCESS) {
        return val;
    }
    return fallback;
}

bool SendServiceCtrlCommand(const char* cmd, std::string* outResp = nullptr) noexcept {
    if (!cmd || !*cmd) {
        return false;
    }
    if (!WaitNamedPipeW(kServiceCtrlPipeName, 800)) {
        return false;
    }
    HANDLE hPipe = CreateFileW(
        kServiceCtrlPipeName,
        GENERIC_READ | GENERIC_WRITE,
        0,
        nullptr,
        OPEN_EXISTING,
        0,
        nullptr);
    if (hPipe == INVALID_HANDLE_VALUE) {
        return false;
    }
    DWORD wr = 0;
    const BOOL okW = WriteFile(hPipe, cmd, static_cast<DWORD>(std::strlen(cmd)), &wr, nullptr);
    char resp[128]{};
    DWORD rd = 0;
    if (okW) {
        ReadFile(hPipe, resp, sizeof(resp) - 1, &rd, nullptr);
    }
    CloseHandle(hPipe);
    std::string r(resp, rd);
    while (!r.empty() && (r.back() == '\r' || r.back() == '\n' || r.back() == ' ')) {
        r.pop_back();
    }
    if (outResp) {
        *outResp = r;
    }
    return okW != FALSE && !r.empty();
}

void EnsureVmResumedIfPaused(const wchar_t* reason) noexcept {
    g_lastWakeActivityTickMs.store(GetTickCount64(), std::memory_order_release);
    if (!g_vmPaused.load(std::memory_order_acquire)) {
        return;
    }
    const ULONGLONG t0 = GetTickCount64();
    std::string resp;
    if (SendServiceCtrlCommand("RESUME", &resp) && resp == "OK") {
        g_vmPaused.store(false, std::memory_order_release);
        LogClientMessage(L"ClientMain: resumed paused VM in %llums (reason=%ls)",
            static_cast<unsigned long long>(GetTickCount64() - t0), reason ? reason : L"wake");
    } else {
        if (SendServiceCtrlCommand("STATE", &resp) && resp != "PAUSED") {
            g_vmPaused.store(false, std::memory_order_release);
        }
        LogClientMessage(L"ClientMain: EnsureVmResumedIfPaused(%ls) resp='%hs'",
            reason ? reason : L"wake", resp.c_str());
    }
}

void LaunchOpenWsaRecoveryFromClient(const wchar_t* modeArgs) noexcept {
    std::wstring exe = L"D:\\WSABuilds\\WSA\\OpenWsaRecovery.exe";
    wchar_t selfPath[MAX_PATH]{};
    if (GetModuleFileNameW(nullptr, selfPath, MAX_PATH) > 0) {
        std::filesystem::path p(selfPath);
        const auto cand1 = p.parent_path().parent_path() / L"OpenWsaRecovery.exe";
        const auto cand2 = p.parent_path() / L"OpenWsaRecovery.exe";
        if (std::filesystem::exists(cand1)) exe = cand1.wstring();
        else if (std::filesystem::exists(cand2)) exe = cand2.wstring();
    }
    AllowSetForegroundWindow(ASFW_ANY);
    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof(sei);
    sei.fMask = SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
    sei.lpVerb = L"open";
    sei.lpFile = exe.c_str();
    sei.lpParameters = modeArgs;
    sei.nShow = SW_SHOWNORMAL;
    ShellExecuteExW(&sei);
}

std::string WideToUtf8Client(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), out.data(), n, nullptr, nullptr);
    return out;
}

std::wstring Utf8ToWideClient(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

bool TryForwardViaPipe(const std::string& cmd) noexcept {
    HANDLE hPipe = CreateFileW(
        kClientIpcPipeName,
        GENERIC_READ | GENERIC_WRITE,
        0,
        nullptr,
        OPEN_EXISTING,
        0,
        nullptr);
    if (hPipe == INVALID_HANDLE_VALUE && GetLastError() == ERROR_PIPE_BUSY) {
        if (WaitNamedPipeW(kClientIpcPipeName, 1500)) {
            hPipe = CreateFileW(
                kClientIpcPipeName,
                GENERIC_READ | GENERIC_WRITE,
                0,
                nullptr,
                OPEN_EXISTING,
                0,
                nullptr);
        }
    }
    if (hPipe == INVALID_HANDLE_VALUE) {
        return false;
    }

    ULONG serverPid = 0;
    if (GetNamedPipeServerProcessId(hPipe, &serverPid) && serverPid != 0) {
        AllowSetForegroundWindow(serverPid);
    } else {
        AllowSetForegroundWindow(ASFW_ANY);
    }

    DWORD wrote = 0;
    const BOOL okWrite = WriteFile(hPipe, cmd.data(), static_cast<DWORD>(cmd.size()), &wrote, nullptr);
    bool okResp = false;
    if (okWrite && wrote == cmd.size()) {
        char resp[32]{};
        DWORD readBytes = 0;
        if (ReadFile(hPipe, resp, sizeof(resp) - 1, &readBytes, nullptr) && readBytes >= 2) {
            okResp = (std::strncmp(resp, "OK", 2) == 0);
        }
    }
    CloseHandle(hPipe);
    return okResp;
}

bool IsRunningPackaged() noexcept {
    UINT32 len = 0;
    const LONG rc = GetCurrentPackageFullName(&len, nullptr);
    return rc != APPMODEL_ERROR_NO_PACKAGE;
}

bool TryRelaunchViaPackagedAlias(const ParsedCli& cli) noexcept {
    wchar_t localAppData[MAX_PATH]{};
    const DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", localAppData, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) {
        return false;
    }
    const std::filesystem::path alias = std::filesystem::path(localAppData) / L"Microsoft" / L"WindowsApps" / L"WsaClient.exe";
    if (GetFileAttributesW(alias.c_str()) == INVALID_FILE_ATTRIBUTES) {
        return false;
    }

    std::wstring args;
    if (cli.action == CliAction::Launch && !cli.argument.empty()) {
        args = L"/launch " + cli.argument;
    } else if (cli.action == CliAction::AppUri && !cli.argument.empty()) {
        args = L"/appuri " + cli.argument;
    } else if (cli.action == CliAction::PartiallyRunning) {
        args = L"/partiallyrunning";
    } else if (cli.action == CliAction::Restart) {
        args = L"/restart";
    } else {
        return false;
    }

    AllowSetForegroundWindow(ASFW_ANY);
    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof(sei);
    sei.fMask = SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
    sei.lpVerb = L"open";
    sei.lpFile = alias.c_str();
    sei.lpParameters = args.c_str();
    sei.nShow = SW_SHOWNORMAL;
    const BOOL ok = ShellExecuteExW(&sei);
    LogClientMessage(L"ClientMain: cold-start unpackaged -> delegated to MSIX alias (%ls) ok=%d", args.c_str(), ok ? 1 : 0);
    return ok != FALSE;
}

void SignalStop() noexcept {
    if (g_stopEvent) {
        SetEvent(g_stopEvent);
    }
}

void AttachParentConsoleForCli() noexcept {
    if (GetStdHandle(STD_OUTPUT_HANDLE) == nullptr && AttachConsole(ATTACH_PARENT_PROCESS)) {
        FILE* fp = nullptr;
        freopen_s(&fp, "CONOUT$", "w", stdout);
        freopen_s(&fp, "CONOUT$", "w", stderr);
    }
}

int RunSelfTest() {
    AttachParentConsoleForCli();
    std::wprintf(L"[OpenWsaClient] Running lightweight UI shell self-test...\n");

    const auto p1 = ParseClientArgv({L"OpenWsaClient.exe", L"/launch", L"wsa://com.android.settings"});
    if (p1.action != CliAction::Launch || p1.argument != L"wsa://com.android.settings") {
        std::fwprintf(stderr, L"[OpenWsaClient] FAIL /launch parse\n");
        return 1;
    }
    const auto p2 = ParseClientArgv({L"OpenWsaClient.exe", L"/shutdown"});
    const auto p3 = ParseClientArgv({L"OpenWsaClient.exe", L"/restart"});
    const auto p4 = ParseClientArgv({L"OpenWsaClient.exe", L"/uninstall", L"com.demo"});
    const auto p5 = ParseClientArgv({L"OpenWsaClient.exe", L"/appuri", L"https://example.com"});
    const auto p6 = ParseClientArgv({L"OpenWsaClient.exe", L"/partiallyrunning"});
    const auto p7 = ParseClientArgv({L"OpenWsaClient.exe", L"-Embedding"});
    if (p2.action != CliAction::Shutdown ||
        p3.action != CliAction::Restart ||
        p4.action != CliAction::Uninstall || p4.argument != L"com.demo" ||
        p5.action != CliAction::AppUri || p5.argument != L"https://example.com" ||
        p6.action != CliAction::PartiallyRunning ||
        p7.action != CliAction::Embedding) {
        std::fwprintf(stderr, L"[OpenWsaClient] FAIL CLI action table parse\n");
        return 2;
    }

    if (!IsEqualGUID(kIidIWsaClient, __uuidof(IWsaClient)) ||
        !IsEqualGUID(kIidIWsaSession, __uuidof(IWsaSession)) ||
        !IsEqualGUID(kIidIWsaTestHooks, __uuidof(IWsaTestHooks)) ||
        !IsEqualGUID(kIidIWslVirtioPluginHost, __uuidof(IWslVirtioPluginHost))) {
        std::fwprintf(stderr, L"[OpenWsaClient] FAIL COM IID consistency\n");
        return 3;
    }

    // Verify pure UI shell loads ZERO Virtio/gfxstream/wsldevicehost modules!
    if (GetModuleHandleW(L"wsldevicehost.dll") != nullptr ||
        GetModuleHandleW(L"gfxstream_backend.dll") != nullptr) {
        std::fwprintf(stderr, L"[OpenWsaClient] FAIL UI shell unexpectedly loaded GPU backend DLL!\n");
        return 4;
    }

    DisplayHost disp;
    if (!disp.StartStandalone(nullptr, 1920, 1080) || disp.ActiveWindowCount() != 0) {
        std::fwprintf(stderr, L"[OpenWsaClient] FAIL DisplayHost standalone Consumer D3D11 init\n");
        disp.Stop();
        return 5;
    }
    disp.CreateOrUpdateTaskWindow(99, 100, 0, 0, 640, 480, L"SelfTest", "com.test", false);
    Sleep(50);
    disp.DestroyTaskWindow(99);
    ID3D11Device5* dev = disp.ConsumerDevice();
    ID3D11DeviceContext4* ctx = disp.ConsumerContext();
    if (dev) dev->AddRef();
    if (ctx) ctx->AddRef();
    disp.Stop();

    const bool stressOk = (dev && ctx) ? DisplayHost::SelfTestMultiLayerStress(dev, ctx) : false;
    if (ctx) ctx->Release();
    if (dev) dev->Release();
    if (!stressOk) {
        std::fwprintf(stderr, L"[OpenWsaClient] FAIL DisplayHost MultiLayer SurfaceView stress test\n");
        return 6;
    }

    if (!AppsSyncHost::SelfTest()) {
        std::fwprintf(stderr, L"[OpenWsaClient] FAIL AppsSyncHost ICO/shortcut self-test\n");
        return 7;
    }

    std::wprintf(L"  CLI parser + COM IID surface    PASSED\n");
    std::wprintf(L"  Pure UI shell isolation         PASSED (zero gfxstream/wsldevicehost)\n");
    std::wprintf(L"  DisplayHost Consumer + 400f     PASSED\n");
    std::wprintf(L"  AppsSyncHost ICO/shortcut       PASSED\n");
    std::wprintf(L"[OpenWsaClient] Self-test PASSED.\n");
    std::fflush(stdout);
    return 0;
}

} // namespace

int WINAPI wWinMain(HINSTANCE /*hInstance*/, HINSTANCE /*hPrevInstance*/, PWSTR /*pCmdLine*/, int /*nCmdShow*/) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    const ParsedCli cli = ParseClientCommandLine(GetCommandLineW());
    if (cli.action == CliAction::A17Preview) return StartA17Preview();
    if (cli.action == CliAction::A17Display) return ShowA17Display(cli.argument);
    openwsa::i18n::Initialize(GetCommandLineW());
    SetClientLogFileName(L"OpenWsaClient.log");

    const HRESULT hrCom = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (SUCCEEDED(hrCom)) {
        CoInitializeSecurity(
            nullptr,
            -1,
            nullptr,
            nullptr,
            RPC_C_AUTHN_LEVEL_DEFAULT,
            RPC_C_IMP_LEVEL_IMPERSONATE,
            nullptr,
            EOAC_NONE,
            nullptr);
    }
    g_stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);

    int exitCode = 0;

    if (cli.action == CliAction::SelfTest) {
        exitCode = RunSelfTest();
    } else if (cli.action == CliAction::PreviewSplash) {
        BootSplashWindow splash;
        const uint32_t simMs = (cli.durationSec > 0) ? (cli.durationSec * 1000u) : 6800u;
        exitCode = splash.RunModalPreview(simMs);
    } else if (cli.action == CliAction::Shutdown) {
        if (!TryForwardViaPipe("SHUTDOWN")) {
            // Even if UI shell was killed earlier, stop headless OpenWsaDeviceHost.exe cleanly!
            if (!DeviceHostIpcClient::SendOneShotShutdown()) {
                HANDLE existing = OpenMutexW(SYNCHRONIZE, FALSE, L"Local\\OpenWsaClientRunning_Mutex");
                if (existing) {
                    CloseHandle(existing);
                    IWsaClient* client = nullptr;
                    const HRESULT hr = CoCreateInstance(
                        kClsidWsaClientBindOnly,
                        nullptr,
                        CLSCTX_LOCAL_SERVER,
                        kIidIWsaClient,
                        reinterpret_cast<void**>(&client));
                    if (SUCCEEDED(hr) && client) {
                        client->TerminateVM();
                        client->Release();
                    }
                }
            }
        }
    } else {
        bool forwardedToExisting = false;
        if (cli.action == CliAction::Restart) {
            forwardedToExisting = TryForwardViaPipe("RESTART");
        } else if ((cli.action == CliAction::Launch || cli.action == CliAction::AppUri) && !cli.argument.empty()) {
            forwardedToExisting = TryForwardViaPipe("LAUNCH|" + WideToUtf8Client(cli.argument));
            if (!forwardedToExisting) {
                HANDLE existing = OpenMutexW(SYNCHRONIZE, FALSE, L"Local\\OpenWsaClientRunning_Mutex");
                if (existing) {
                    CloseHandle(existing);
                    IWsaClient* client = nullptr;
                    const HRESULT hr = CoCreateInstance(
                        kClsidWsaClientBindOnly,
                        nullptr,
                        CLSCTX_LOCAL_SERVER,
                        kIidIWsaClient,
                        reinterpret_cast<void**>(&client));
                    if (SUCCEEDED(hr) && client) {
                        AllowSetForegroundWindow(ASFW_ANY);
                        BSTR bstrUri = SysAllocString(cli.argument.c_str());
                        if (bstrUri) {
                            client->LaunchApplication(bstrUri);
                            SysFreeString(bstrUri);
                        }
                        client->Release();
                        forwardedToExisting = true;
                    }
                }
            }
        }

        if (!forwardedToExisting &&
            (cli.action == CliAction::Launch || cli.action == CliAction::AppUri ||
             cli.action == CliAction::PartiallyRunning || cli.action == CliAction::Restart) &&
            !IsRunningPackaged() &&
            !DeviceHostIpcClient::IsDeviceHostRunning()) {
            if (TryRelaunchViaPackagedAlias(cli)) {
                forwardedToExisting = true;
            }
        }

        if (!forwardedToExisting) {
            HANDLE instanceMutex = CreateMutexW(nullptr, TRUE, L"Local\\OpenWsaClientRunning_Mutex");
            if (instanceMutex && GetLastError() == ERROR_ALREADY_EXISTS) {
                // Another WsaClient.exe instance is ALREADY starting up or running!
                // NEVER spawn a second DisplayHost / second Cold-Boot Splash window;
                // instead wait briefly for the primary instance's IPC pipe and forward our command.
                CloseHandle(instanceMutex);
                instanceMutex = nullptr;
                std::string fwdCmd;
                if (cli.action == CliAction::Restart) {
                    fwdCmd = "RESTART";
                } else if ((cli.action == CliAction::Launch || cli.action == CliAction::AppUri) && !cli.argument.empty()) {
                    fwdCmd = "LAUNCH|" + WideToUtf8Client(cli.argument);
                }
                if (!fwdCmd.empty()) {
                    for (int retry = 0; retry < 100; ++retry) {
                        if (TryForwardViaPipe(fwdCmd)) {
                            LogClientMessage(L"ClientMain: secondary instance forwarded '%hs' after %dms (zero duplicate splash)",
                                fwdCmd.c_str(), retry * 40);
                            break;
                        }
                        Sleep(40);
                    }
                }
                forwardedToExisting = true;
            }
            if (!forwardedToExisting) {
            DeviceHostIpcClient deviceClient;
            ClientSysUiBridge sysUiBridge;
            deviceClient.SetThemeSink([&sysUiBridge](bool dark, uint8_t r, uint8_t g, uint8_t b) {
                sysUiBridge.NotifyTheme(dark, r, g, b);
            });
            ClientComServer comServer(&deviceClient, &SignalStop);
            g_lifeCycleMode.store(static_cast<int>(ReadWsaClientRegDword(L"VMLifeCycleMode", 1u)), std::memory_order_release);
            g_vmPaused.store(false, std::memory_order_release);

            auto applyLifeCycleMode = [&](int32_t newMode) {
                if (newMode < 0 || newMode > 2) newMode = 1;
                const int prev = g_lifeCycleMode.exchange(newMode, std::memory_order_acq_rel);
                LogClientMessage(L"ClientMain: VMLifeCycleMode updated %d -> %d (0=Continuous 1=OnDemand 2=PartiallyRunning)", prev, newMode);
                if (newMode != 2) {
                    EnsureVmResumedIfPaused(L"lifecycle_mode_change");
                }
            };
            comServer.SetLifeCycleCallback(applyLifeCycleMode);

            // Cross-MSIX / Win32 Named Pipe server for Start Menu shortcuts & OpenWsaSettings toggles.
            // Native Android Keyguard & All-Windows-Closed Screen-Timeout Gate
            std::mutex kgGateMutex;
            std::wstring pendingColdBootUri;
            std::wstring pendingUnlockUri;
            uint64_t allAppWindowsClosedTickMs = 0;

            auto dispatchUserLaunchUri = [&](const std::wstring& uri) {
                if (uri.empty()) {
                    return;
                }
                EnsureVmResumedIfPaused(L"launch_uri");
                const size_t openApps = deviceClient.Display().OpenAppWindowCount();
                if (openApps == 0) {
                    if (sysUiBridge.IsKeyguardLocked()) {
                        deviceClient.Display().ClearSplashCancelSuppression();
                        {
                            std::lock_guard lock(kgGateMutex);
                            pendingUnlockUri = uri;
                        }
                        if (deviceClient.Display().RestoreAndFocusPackage("com.android.systemui")) {
                            LogClientMessage(L"ClientMain: Android Keyguard already visible -> focused existing window & held '%ls'", uri.c_str());
                            return;
                        }
                        LogClientMessage(L"ClientMain: Android Keyguard is locked -> holding '%ls' and showing Keyguard", uri.c_str());
                        sysUiBridge.RequestShowKeyguard();
                        return;
                    }
                    uint64_t closedAt = 0;
                    {
                        std::lock_guard lock(kgGateMutex);
                        closedAt = allAppWindowsClosedTickMs;
                    }
                    if (sysUiBridge.IsKeyguardSecure() && closedAt != 0) {
                        const uint64_t nowMs = GetTickCount64();
                        const uint64_t elapsedMs = (nowMs >= closedAt) ? (nowMs - closedAt) : 0ULL;
                        const uint64_t timeoutMs = sysUiBridge.ScreenOffTimeoutMs();
                        if (elapsedMs >= timeoutMs) {
                            deviceClient.Display().ClearSplashCancelSuppression();
                            {
                                std::lock_guard lock(kgGateMutex);
                                pendingUnlockUri = uri;
                            }
                            LogClientMessage(
                                L"ClientMain: all app windows closed %llums >= screen_off_timeout %llums -> locking Keyguard before '%ls'",
                                static_cast<unsigned long long>(elapsedMs),
                                static_cast<unsigned long long>(timeoutMs),
                                uri.c_str());
                            sysUiBridge.RequestKeyguardLockAndShow();
                            return;
                        }
                        LogClientMessage(
                            L"ClientMain: reopened within screen_off_timeout (%llums < %llums) -> direct launch '%ls'",
                            static_cast<unsigned long long>(elapsedMs),
                            static_cast<unsigned long long>(timeoutMs),
                            uri.c_str());
                    }
                }
                {
                    std::lock_guard lock(kgGateMutex);
                    allAppWindowsClosedTickMs = 0;
                }
                deviceClient.LaunchUri(uri);
            };

            std::atomic<bool> pipeStop{false};
            std::thread pipeThread([&deviceClient, &pipeStop, &dispatchUserLaunchUri, &applyLifeCycleMode, &kgGateMutex, &allAppWindowsClosedTickMs]() {
                PSECURITY_DESCRIPTOR sd = nullptr;
                SECURITY_ATTRIBUTES sa{};
                sa.nLength = sizeof(sa);
                sa.bInheritHandle = FALSE;
                if (ConvertStringSecurityDescriptorToSecurityDescriptorW(
                        L"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GA;;;AU)",
                        SDDL_REVISION_1,
                        &sd,
                        nullptr)) {
                    sa.lpSecurityDescriptor = sd;
                }

                while (!pipeStop.load(std::memory_order_acquire)) {
                    HANDLE hPipe = CreateNamedPipeW(
                        kClientIpcPipeName,
                        PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
                        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
                        4,
                        4096,
                        4096,
                        0,
                        sd ? &sa : nullptr);
                    if (hPipe == INVALID_HANDLE_VALUE) {
                        Sleep(100);
                        continue;
                    }

                    OVERLAPPED ov{};
                    ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
                    BOOL connected = ConnectNamedPipe(hPipe, &ov);
                    if (!connected) {
                        const DWORD err = GetLastError();
                        if (err == ERROR_IO_PENDING && ov.hEvent) {
                            HANDLE waits[2] = {ov.hEvent, g_stopEvent};
                            const DWORD w = WaitForMultipleObjects(g_stopEvent ? 2u : 1u, waits, FALSE, INFINITE);
                            if (w == WAIT_OBJECT_0) {
                                DWORD dummy = 0;
                                connected = GetOverlappedResult(hPipe, &ov, &dummy, FALSE);
                            } else {
                                CancelIo(hPipe);
                            }
                        } else if (err == ERROR_PIPE_CONNECTED) {
                            connected = TRUE;
                        }
                    }
                    if (ov.hEvent) {
                        CloseHandle(ov.hEvent);
                    }

                    if (connected && !pipeStop.load(std::memory_order_acquire)) {
                        char buf[2048]{};
                        DWORD readBytes = 0;
                        if (ReadFile(hPipe, buf, sizeof(buf) - 1, &readBytes, nullptr) && readBytes > 0) {
                            const std::string cmd(buf, readBytes);
                            LogClientMessage(L"ClientIpc rx cmd='%hs'", cmd.c_str());
                            if (cmd == "SHUTDOWN") {
                                EnsureVmResumedIfPaused(L"ipc_shutdown");
                                g_explicitShutdown.store(true, std::memory_order_release);
                                const char ok[] = "OK\n";
                                DWORD wr = 0;
                                WriteFile(hPipe, ok, sizeof(ok) - 1, &wr, nullptr);
                                FlushFileBuffers(hPipe);
                                SignalStop();
                            } else if (cmd == "RESTART") {
                                EnsureVmResumedIfPaused(L"ipc_restart");
                                const HRESULT hrR = deviceClient.RestartSessionFromEnv(&SignalStop);
                                const char* resp = SUCCEEDED(hrR) ? "OK\n" : "ERR\n";
                                DWORD wr = 0;
                                WriteFile(hPipe, resp, static_cast<DWORD>(std::strlen(resp)), &wr, nullptr);
                                FlushFileBuffers(hPipe);
                            } else if (cmd.rfind("FOCUS|", 0) == 0) {
                                const bool indep = (cmd.size() > 6 && cmd[6] == '1');
                                deviceClient.SetFixedFocusMode(indep);
                                const char ok[] = "OK\n";
                                DWORD wr = 0;
                                WriteFile(hPipe, ok, sizeof(ok) - 1, &wr, nullptr);
                                FlushFileBuffers(hPipe);
                            } else if (cmd.rfind("LIFECYCLE|", 0) == 0) {
                                const int mode = (cmd.size() > 10) ? (cmd[10] - '0') : 1;
                                applyLifeCycleMode(mode);
                                const char ok[] = "OK\n";
                                DWORD wr = 0;
                                WriteFile(hPipe, ok, sizeof(ok) - 1, &wr, nullptr);
                                FlushFileBuffers(hPipe);
                            } else if (cmd == "STATE") {
                                uint64_t closedAt = 0;
                                {
                                    std::lock_guard lock(kgGateMutex);
                                    closedAt = allAppWindowsClosedTickMs;
                                }
                                const uint64_t nowMs = GetTickCount64();
                                const uint64_t idleMs = (closedAt != 0 && nowMs >= closedAt) ? (nowMs - closedAt) : 0ULL;
                                char resp[128]{};
                                const int n = snprintf(resp, sizeof(resp), "MODE=%d PAUSED=%d OPEN=%zu IDLE_MS=%llu\n",
                                    g_lifeCycleMode.load(std::memory_order_acquire),
                                    g_vmPaused.load(std::memory_order_acquire) ? 1 : 0,
                                    deviceClient.Display().OpenAppWindowCount(),
                                    static_cast<unsigned long long>(idleMs));
                                DWORD wr = 0;
                                if (n > 0) {
                                    WriteFile(hPipe, resp, static_cast<DWORD>(n), &wr, nullptr);
                                }
                                FlushFileBuffers(hPipe);
                            } else if (cmd.rfind("HOTPLUG|", 0) == 0) {
                                EnsureVmResumedIfPaused(L"ipc_hotplug");
                                unsigned long long id = 0;
                                unsigned w = 0, h = 0, dpi = 160, conn = 1;
                                if (sscanf_s(cmd.c_str() + 8, "%llu|%u|%u|%u|%u", &id, &w, &h, &dpi, &conn) >= 5) {
                                    deviceClient.HotplugDisplay(static_cast<uint64_t>(id), w, h, dpi, conn != 0);
                                }
                                const char ok[] = "OK\n";
                                DWORD wr = 0;
                                WriteFile(hPipe, ok, sizeof(ok) - 1, &wr, nullptr);
                                FlushFileBuffers(hPipe);
                            } else if (cmd.rfind("LAUNCH|", 0) == 0) {
                                EnsureVmResumedIfPaused(L"ipc_launch");
                                const std::wstring uri = Utf8ToWideClient(cmd.substr(7));
                                HRESULT hrL = S_OK;
                                if (!deviceClient.IsConnected()) {
                                    hrL = deviceClient.StartSessionFromEnv(true, &SignalStop);
                                }
                                if (SUCCEEDED(hrL) && !uri.empty()) {
                                    dispatchUserLaunchUri(uri);
                                }
                                const char* resp = SUCCEEDED(hrL) ? "OK\n" : "ERR\n";
                                DWORD wr = 0;
                                WriteFile(hPipe, resp, static_cast<DWORD>(std::strlen(resp)), &wr, nullptr);
                                FlushFileBuffers(hPipe);
                            }
                        }
                        DisconnectNamedPipe(hPipe);
                    }
                    CloseHandle(hPipe);
                }

                if (sd) {
                    LocalFree(sd);
                }
            });

            if (SUCCEEDED(comServer.RegisterAll())) {
                const bool hostAlreadyRunning = DeviceHostIpcClient::IsDeviceHostRunning();
                HRESULT hrStart = S_OK;

                // Wire native Android Keyguard state & all-windows-closed idle timeout callbacks
                sysUiBridge.SetKeyguardStateCallback([&](bool /*secure*/, bool locked, uint64_t /*timeoutMs*/) {
                    std::wstring toLaunchNow;
                    bool shouldShowKeyguard = false;
                    {
                        std::lock_guard lock(kgGateMutex);
                        if (!pendingColdBootUri.empty()) {
                            std::wstring coldUri = std::move(pendingColdBootUri);
                            pendingColdBootUri.clear();
                            if (locked) {
                                pendingUnlockUri = std::move(coldUri);
                                shouldShowKeyguard = true;
                            } else {
                                allAppWindowsClosedTickMs = 0;
                                toLaunchNow = std::move(coldUri);
                            }
                        } else if (!locked && !pendingUnlockUri.empty()) {
                            allAppWindowsClosedTickMs = 0;
                            toLaunchNow = std::move(pendingUnlockUri);
                            pendingUnlockUri.clear();
                        }
                    }
                    if (shouldShowKeyguard) {
                        LogClientMessage(L"ClientMain: cold boot locked -> showing Android Keyguard before target app");
                        sysUiBridge.RequestShowKeyguard();
                    } else if (!toLaunchNow.empty()) {
                        std::string targetPkg;
                        {
                            std::wstring raw = toLaunchNow;
                            const std::wstring prefix = L"wsa://";
                            if (raw.size() > prefix.size() && _wcsnicmp(raw.c_str(), prefix.c_str(), prefix.size()) == 0) {
                                raw = raw.substr(prefix.size());
                            }
                            const size_t cut = raw.find_first_of(L"/?#");
                            if (cut != std::wstring::npos) {
                                raw = raw.substr(0, cut);
                            }
                            if (!raw.empty()) {
                                const int n = WideCharToMultiByte(CP_UTF8, 0, raw.data(), static_cast<int>(raw.size()), nullptr, 0, nullptr, nullptr);
                                if (n > 0) {
                                    targetPkg.resize(static_cast<size_t>(n));
                                    WideCharToMultiByte(CP_UTF8, 0, raw.data(), static_cast<int>(raw.size()), targetPkg.data(), n, nullptr, nullptr);
                                }
                            }
                        }
                        LogClientMessage(L"ClientMain: Keyguard unlocked -> in-place handoff + launching held app '%ls' (pkg='%hs')",
                            toLaunchNow.c_str(), targetPkg.c_str());
                        deviceClient.Display().BeginKeyguardUnlockHandoff(true, targetPkg);
                        deviceClient.LaunchUri(toLaunchNow);
                    } else if (!locked) {
                        deviceClient.Display().BeginKeyguardUnlockHandoff(false);
                    }
                });

                deviceClient.Display().ConfigureKeyguardWindowCallbacks(
                    [&]() {
                        {
                            std::lock_guard lock(kgGateMutex);
                            allAppWindowsClosedTickMs = GetTickCount64();
                        }
                        LogClientMessage(L"ClientMain: all Android app windows closed -> starting screen_off_timeout idle lock timer");
                        sysUiBridge.RefreshKeyguardStatus();
                    },
                    [&]() {
                        if (sysUiBridge.IsKeyguardLocked()) {
                            std::lock_guard lock(kgGateMutex);
                            if (!pendingUnlockUri.empty()) {
                                LogClientMessage(L"ClientMain: Keyguard window closed while still locked -> cancelled held launch '%ls'",
                                    pendingUnlockUri.c_str());
                                pendingUnlockUri.clear();
                            }
                        }
                    });

                deviceClient.Display().ConfigureKeyguardInputCallbacks(
                    [&sysUiBridge](int action, float normX, float normY) {
                        sysUiBridge.SendKeyguardPointer(action, normX, normY);
                    },
                    [&sysUiBridge](uint32_t vk, uint32_t codepoint) {
                        sysUiBridge.SendKeyguardKey(vk, codepoint);
                    });

                // Persistent MSIX-packaged SystemUI bridge (Theme, Airplane, Wi-Fi, Screen Reader, Taskbar SMTC, Keyguard)
                // Stays alive for the entire OpenWSA session even when OpenWsaSettings.exe is closed!
                sysUiBridge.Start(
                    [&deviceClient]() -> HWND {
                        return deviceClient.Display().GetActiveWindowForDialog();
                    },
                    [&deviceClient](std::function<void()> fn) {
                        deviceClient.Display().PostUiCallback(std::move(fn));
                    });

                deviceClient.Display().ConfigureAppLockCallbacks(
                    [](const std::string& pkg) -> bool {
                        return ClientSysUiBridge::IsAppBackgroundLocked(pkg);
                    },
                    [&sysUiBridge](const std::string& pkg, bool locked) {
                        sysUiBridge.SetAppBackgroundLock(pkg, locked);
                    },
                    [&sysUiBridge](const std::string& pkg) {
                        sysUiBridge.NotifyWindowMinimized(pkg);
                    },
                    [&sysUiBridge](const std::string& pkg) {
                        sysUiBridge.NotifyWindowRestored(pkg);
                    });

                if (hostAlreadyRunning) {
                    // Hot-reconnect path: OpenWsaDeviceHost.exe + VM are ALREADY running!
                    LogClientMessage(L"ClientMain: OpenWsaDeviceHost already running -> hot-reconnecting UI shell");
                    if (!deviceClient.Connect(false, &SignalStop)) {
                        hrStart = E_FAIL;
                    } else if (!cli.argument.empty() && (cli.action == CliAction::Launch || cli.action == CliAction::AppUri)) {
                        dispatchUserLaunchUri(cli.argument);
                    }
                } else if (cli.action == CliAction::Launch || cli.action == CliAction::AppUri ||
                           cli.action == CliAction::PartiallyRunning || cli.action == CliAction::Restart) {
                    const bool showSplash = (cli.action != CliAction::PartiallyRunning);
                    // External Windows Hello startup gate disabled: OpenWSA uses native Android Keyguard (PIN/Password/Pattern).
                    deviceClient.Display().ConfigureStartupHelloGate(
                        false,
                        nullptr,
                        []() {
                            g_explicitShutdown.store(true, std::memory_order_release);
                            SignalStop();
                        });
                    deviceClient.Display().ConfigureSplashBootMenuCallback([](SplashBootChoice choice) {
                        LogClientMessage(L"ClientMain: Splash 4-tile Boot Menu selected choice=%d", static_cast<int>(choice));
                        if (choice == SplashBootChoice::Bootloader) {
                            g_pendingRecoveryChoice.store(1, std::memory_order_release);
                        } else if (choice == SplashBootChoice::Recovery) {
                            g_pendingRecoveryChoice.store(2, std::memory_order_release);
                        }
                        g_explicitShutdown.store(true, std::memory_order_release);
                        SignalStop();
                    });
                    // Start local Consumer D3D11 + Cold-Boot Splash immediately before DeviceHost spawns!
                    deviceClient.EnsureDisplayStarted();
                    if (showSplash) {
                        deviceClient.Display().StartColdBootSplash(false);
                    }
                    hrStart = deviceClient.StartSessionFromEnv(showSplash, &SignalStop);
                    if (SUCCEEDED(hrStart) && !g_explicitShutdown.load(std::memory_order_acquire) &&
                        !cli.argument.empty() &&
                        (cli.action == CliAction::Launch || cli.action == CliAction::AppUri)) {
                        // Hold initial app launch until OpenWsaSystemUI reports KEYGUARD state so
                        // locked boots smoothly morph BootSplash -> Keyguard -> target App with zero race!
                        if (sysUiBridge.HasKeyguardState()) {
                            dispatchUserLaunchUri(cli.argument);
                        } else {
                            {
                                std::lock_guard lock(kgGateMutex);
                                pendingColdBootUri = cli.argument;
                            }
                            // 25s safety fallback in case OpenWsaSystemUI bridge takes unusually long
                            std::thread([&kgGateMutex, &pendingColdBootUri, &deviceClient, &pipeStop]() {
                                for (int i = 0; i < 50 && !pipeStop.load(std::memory_order_acquire); ++i) {
                                    Sleep(500);
                                    std::lock_guard lock(kgGateMutex);
                                    if (pendingColdBootUri.empty()) {
                                        return;
                                    }
                                }
                                std::wstring fallbackUri;
                                {
                                    std::lock_guard lock(kgGateMutex);
                                    if (!pendingColdBootUri.empty()) {
                                        fallbackUri = std::move(pendingColdBootUri);
                                        pendingColdBootUri.clear();
                                    }
                                }
                                if (!fallbackUri.empty() && !pipeStop.load(std::memory_order_acquire)) {
                                    LogClientMessage(L"ClientMain: Keyguard status fallback timeout -> launching '%ls'", fallbackUri.c_str());
                                    deviceClient.LaunchUri(fallbackUri);
                                }
                            }).detach();
                        }
                    }
                }

                // VM Resource Lifecycle Watcher:
                //   0 = Continuous (always allocated, never auto-shutdown or pause)
                //   1 = OnDemand   (5 min idle after all app windows close -> auto-shutdown VM to free 100% RAM)
                //   2 = PartiallyRunning (60s idle after all app windows close -> reclaim guest RAM + HCS Pause VM -> 0% CPU, ms Resume on next launch)
                std::thread lifecycleThread;
                if (SUCCEEDED(hrStart) && g_stopEvent) {
                    const bool startedPartiallyRunning = (cli.action == CliAction::PartiallyRunning);
                    lifecycleThread = std::thread([&deviceClient, &sysUiBridge, &kgGateMutex, &allAppWindowsClosedTickMs, &pendingColdBootUri, &pendingUnlockUri, startedPartiallyRunning]() {
                        uint64_t idleStartMs = 0;
                        uint64_t lastSeenWakeTick = 0;
                        bool reclaimSent = false;
                        uint64_t reclaimSentTickMs = 0;
                        uint64_t pauseRetryNotBeforeMs = 0;

                        while (WaitForSingleObject(g_stopEvent, 1000) == WAIT_TIMEOUT) {
                            if (!deviceClient.IsRunning() || deviceClient.Display().IsColdBootSplashActive()) {
                                idleStartMs = 0;
                                reclaimSent = false;
                                continue;
                            }

                            const uint64_t nowMs = GetTickCount64();
                            const uint64_t wakeTick = g_lastWakeActivityTickMs.load(std::memory_order_acquire);
                            if (wakeTick != lastSeenWakeTick) {
                                lastSeenWakeTick = wakeTick;
                                idleStartMs = 0;
                                reclaimSent = false;
                            }

                            const size_t openApps = deviceClient.Display().OpenAppWindowCount();
                            bool hasPending = false;
                            uint64_t closedTick = 0;
                            {
                                std::lock_guard lock(kgGateMutex);
                                hasPending = !pendingColdBootUri.empty() || !pendingUnlockUri.empty();
                                closedTick = allAppWindowsClosedTickMs;
                            }

                            if (openApps > 0 || hasPending) {
                                idleStartMs = 0;
                                reclaimSent = false;
                                if (g_vmPaused.load(std::memory_order_acquire)) {
                                    EnsureVmResumedIfPaused(L"active_window");
                                }
                                continue;
                            }

                            // If a launch/wake happened AFTER the last window-close event, give Android
                            // a 20s launch-grace window so we NEVER re-pause mid-launch!
                            if (wakeTick != 0 && (closedTick == 0 || wakeTick >= closedTick)) {
                                if (nowMs >= wakeTick && (nowMs - wakeTick) < 20000ULL) {
                                    idleStartMs = 0;
                                    reclaimSent = false;
                                    continue;
                                }
                            }

                            if (idleStartMs == 0) {
                                if (closedTick != 0 && closedTick > wakeTick) {
                                    idleStartMs = closedTick;
                                } else if (startedPartiallyRunning && wakeTick == 0 && sysUiBridge.HasKeyguardState()) {
                                    // Background pre-warm boot completed with 0 windows open -> start idle countdown
                                    idleStartMs = nowMs;
                                } else if (wakeTick != 0 && nowMs >= wakeTick + 20000ULL) {
                                    // A wake/launch occurred >20s ago and still 0 windows -> start idle countdown now
                                    idleStartMs = nowMs;
                                } else {
                                    continue;
                                }
                            }

                            const int mode = g_lifeCycleMode.load(std::memory_order_acquire);
                            const uint64_t elapsedMs = (nowMs >= idleStartMs) ? (nowMs - idleStartMs) : 0ULL;
                            const DWORD overrideSec = ReadWsaClientRegDword(L"IdleTimeoutOverrideSec", 0u);

                            if (mode == 0) {
                                // Continuous: always keep VM awake & allocated
                                reclaimSent = false;
                                if (g_vmPaused.load(std::memory_order_acquire)) {
                                    EnsureVmResumedIfPaused(L"continuous_mode");
                                }
                                continue;
                            }

                            if (mode == 1) {
                                // OnDemand: auto-shutdown after 5 minutes (300s) idle when no locked apps / active media
                                if (g_vmPaused.load(std::memory_order_acquire)) {
                                    EnsureVmResumedIfPaused(L"ondemand_mode");
                                }
                                const uint64_t thresholdMs = (overrideSec > 0u)
                                    ? (static_cast<uint64_t>(overrideSec) * 1000ULL)
                                    : 300000ULL;
                                if (elapsedMs >= thresholdMs) {
                                    if (sysUiBridge.HasAnyLockedApps() || sysUiBridge.HasActiveMediaSession()) {
                                        continue;
                                    }
                                    LogClientMessage(
                                        L"ClientMain [Lifecycle]: OnDemand idle %llums >= %llums (0 windows) -> auto-shutting down VM to release RAM",
                                        static_cast<unsigned long long>(elapsedMs),
                                        static_cast<unsigned long long>(thresholdMs));
                                    g_explicitShutdown.store(true, std::memory_order_release);
                                    SignalStop();
                                    break;
                                }
                            } else if (mode == 2) {
                                // PartiallyRunning: reclaim guest caches + HCS Pause after 60s idle (0% CPU)
                                const uint64_t thresholdMs = (overrideSec > 0u)
                                    ? (static_cast<uint64_t>(overrideSec) * 1000ULL)
                                    : 60000ULL;
                                if (!g_vmPaused.load(std::memory_order_acquire) && elapsedMs >= thresholdMs) {
                                    if (sysUiBridge.HasAnyLockedApps() || sysUiBridge.HasActiveMediaSession()) {
                                        continue;
                                    }
                                    if (!reclaimSent) {
                                        sysUiBridge.RequestMemoryReclaim();
                                        reclaimSent = true;
                                        reclaimSentTickMs = nowMs;
                                        LogClientMessage(
                                            L"ClientMain [Lifecycle]: PartiallyRunning idle %llums >= %llums -> triggered Android memory reclaim before HCS Pause",
                                            static_cast<unsigned long long>(elapsedMs),
                                            static_cast<unsigned long long>(thresholdMs));
                                    } else if ((nowMs - reclaimSentTickMs) >= 2500ULL && nowMs >= pauseRetryNotBeforeMs) {
                                        std::string resp;
                                        if (SendServiceCtrlCommand("PAUSE", &resp) && resp == "OK") {
                                            g_vmPaused.store(true, std::memory_order_release);
                                            LogClientMessage(L"ClientMain [Lifecycle]: PartiallyRunning -> VM PAUSED via HCS (0%% CPU, instant Resume ready)");
                                        } else {
                                            LogClientMessage(L"ClientMain [Lifecycle]: PartiallyRunning PAUSE failed (resp='%hs'), retry in 15s", resp.c_str());
                                            pauseRetryNotBeforeMs = nowMs + 15000ULL;
                                        }
                                    }
                                }
                            }
                        }
                    });
                }

                if (FAILED(hrStart)) {
                    LogClientMessage(L"ClientMain: connect/start failed hr=0x%08lX; exiting cleanly", static_cast<unsigned long>(hrStart));
                    exitCode = 1;
                } else if (g_stopEvent) {
                    WaitForSingleObject(g_stopEvent, INFINITE);
                }

                if (lifecycleThread.joinable()) {
                    lifecycleThread.join();
                }
                EnsureVmResumedIfPaused(L"client_exit");
                sysUiBridge.Stop();
                pipeStop.store(true, std::memory_order_release);
                SignalStop();
                if (g_explicitShutdown.load(std::memory_order_acquire)) {
                    deviceClient.Shutdown();
                } else {
                    deviceClient.Disconnect();
                }
                const int recChoice = g_pendingRecoveryChoice.exchange(0, std::memory_order_acq_rel);
                if (recChoice == 1) {
                    LaunchOpenWsaRecoveryFromClient(L"--mode bootloader --reason key_combo");
                } else if (recChoice == 2) {
                    LaunchOpenWsaRecoveryFromClient(L"--mode recovery --reason key_combo");
                }
                comServer.RevokeAll();
            } else {
                pipeStop.store(true, std::memory_order_release);
                SignalStop();
                exitCode = 1;
            }
            if (pipeThread.joinable()) {
                pipeThread.join();
            }
            if (instanceMutex) {
                ReleaseMutex(instanceMutex);
                CloseHandle(instanceMutex);
            }
            }
        }
    }

    if (g_stopEvent) {
        CloseHandle(g_stopEvent);
        g_stopEvent = nullptr;
    }
    if (SUCCEEDED(hrCom)) {
        CoUninitialize();
    }
    return exitCode;
}
