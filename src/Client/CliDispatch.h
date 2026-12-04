#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace openwsa::client {

enum class CliAction {
    None = 0,
    Embedding,
    Launch,
    Shutdown,
    Restart,
    Uninstall,
    AppUri,
    PartiallyRunning,
    SelfTest,
    HeadlessSmoke,
    TestBridges,
    StressBridges,
    PreviewSplash,
    A17Preview,
    A17Display,
};

struct ParsedCli {
    CliAction action = CliAction::None;
    std::wstring argument;
    uint32_t durationSec = 0;
    bool ok = true;
    std::wstring error;
};

ParsedCli ParseClientCommandLine(const wchar_t* cmdLine);
ParsedCli ParseClientArgv(const std::vector<std::wstring>& args);

} // namespace openwsa::client
