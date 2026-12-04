#include "CliDispatch.h"

#include <Windows.h>
#include <shellapi.h>
#include <cstdlib>
#include <cwchar>

namespace openwsa::client {

ParsedCli ParseClientCommandLine(const wchar_t* cmdLine) {
    if (!cmdLine || !*cmdLine) {
        return {};
    }
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(cmdLine, &argc);
    if (!argv) {
        ParsedCli res;
        res.ok = false;
        res.error = L"CommandLineToArgvW failed";
        return res;
    }
    std::vector<std::wstring> args;
    args.reserve(static_cast<size_t>(argc));
    for (int i = 0; i < argc; ++i) {
        args.emplace_back(argv[i]);
    }
    LocalFree(argv);
    return ParseClientArgv(args);
}

ParsedCli ParseClientArgv(const std::vector<std::wstring>& args) {
    ParsedCli res;
    if (args.empty()) {
        return res;
    }

    for (size_t i = 0; i < args.size(); ++i) {
        const std::wstring& a = args[i];
        if (i == 0 && (a.empty() || a[0] != L'/' && a[0] != L'-')) {
            // Executable path when parsed from GetCommandLineW()
            continue;
        }

        if (_wcsicmp(a.c_str(), L"--self-test") == 0) {
            res.action = CliAction::SelfTest;
            return res;
        }
        if (_wcsicmp(a.c_str(), L"--test-bridges") == 0) {
            res.action = CliAction::TestBridges;
            return res;
        }
        if (_wcsicmp(a.c_str(), L"--stress-bridges") == 0) {
            res.action = CliAction::StressBridges;
            return res;
        }
        if (_wcsicmp(a.c_str(), L"/preview-splash") == 0 || _wcsicmp(a.c_str(), L"--preview-splash") == 0) {
            res.action = CliAction::PreviewSplash;
            if (i + 1 < args.size() && args[i + 1][0] != L'-' && args[i + 1][0] != L'/') {
                res.durationSec = static_cast<uint32_t>(_wtoi(args[++i].c_str()));
            }
            return res;
        }
        if (_wcsicmp(a.c_str(), L"--a17-preview") == 0) {
            res.action = CliAction::A17Preview;
            return res;
        }
        if (_wcsicmp(a.c_str(), L"--a17-display") == 0) {
            res.action = CliAction::A17Display;
            if (i + 1 < args.size()) res.argument = args[i + 1];
            return res;
        }
        if (_wcsicmp(a.c_str(), L"--headless-smoke") == 0) {
            res.action = CliAction::HeadlessSmoke;
            if (i + 1 < args.size() && args[i + 1][0] != L'-' && args[i + 1][0] != L'/') {
                res.durationSec = static_cast<uint32_t>(_wtoi(args[++i].c_str()));
            }
            continue;
        }
        if (_wcsicmp(a.c_str(), L"--duration-sec") == 0 && i + 1 < args.size()) {
            res.durationSec = static_cast<uint32_t>(_wtoi(args[++i].c_str()));
            continue;
        }
        if (_wcsicmp(a.c_str(), L"-Embedding") == 0 || _wcsicmp(a.c_str(), L"/Embedding") == 0) {
            res.action = CliAction::Embedding;
            return res;
        }
        if (_wcsicmp(a.c_str(), L"/shutdown") == 0) {
            res.action = CliAction::Shutdown;
            return res;
        }
        if (_wcsicmp(a.c_str(), L"/restart") == 0) {
            res.action = CliAction::Restart;
            return res;
        }
        if (_wcsicmp(a.c_str(), L"/partiallyrunning") == 0) {
            res.action = CliAction::PartiallyRunning;
            return res;
        }
        if (_wcsicmp(a.c_str(), L"/launch") == 0) {
            res.action = CliAction::Launch;
            if (i + 1 < args.size()) {
                res.argument = args[i + 1];
            }
            return res;
        }
        if (_wcsicmp(a.c_str(), L"/uninstall") == 0) {
            res.action = CliAction::Uninstall;
            if (i + 1 < args.size()) {
                res.argument = args[i + 1];
            }
            return res;
        }
        if (_wcsicmp(a.c_str(), L"/appuri") == 0) {
            res.action = CliAction::AppUri;
            if (i + 1 < args.size()) {
                res.argument = args[i + 1];
            }
            return res;
        }
    }
    return res;
}

} // namespace openwsa::client
