#pragma once

#include "../Common/A17PreviewLaunch.h"
#include <winrt/Windows.Data.Json.h>
#include <thread>

namespace openwsa::preview {

// The guest helper emits ASCII JSON (non-ASCII labels are JSON escapes).
inline std::wstring GuestApps(std::wstring const& component = {}) {
    auto path = ClientPath().parent_path().parent_path() / L"Tools" / L"A17" / L"preview_apps.py";
    auto command = L"python.exe -B \"" + path.wstring() + L"\"";
    if (!component.empty()) {
        if (component.find_first_not_of(L"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.$/") != std::wstring::npos)
            return {};
        command += L" " + component;
    }
    SECURITY_ATTRIBUTES security{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
    HANDLE read{}, write{};
    if (!CreatePipe(&read, &write, &security, 0)) return {};
    winrt::handle reader{read}, writer{write};
    if (!SetHandleInformation(read, HANDLE_FLAG_INHERIT, 0)) return {};
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdOutput = write;
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(nullptr, command.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process))
        return {};
    winrt::handle child{process.hProcess}, thread{process.hThread};
    writer.close();
    std::string result;
    char buffer[4096];
    DWORD count{};
    while (ReadFile(read, buffer, sizeof(buffer), &count, nullptr) && count)
        result.append(buffer, count);
    WaitForSingleObject(child.get(), INFINITE);
    DWORD code{};
    if (!GetExitCodeProcess(child.get(), &code) || code) return {};
    return {result.begin(), result.end()};
}

inline void ShowHome(winrt::Microsoft::UI::Xaml::Window const& window) {
    using namespace winrt;
    using namespace Microsoft::UI::Xaml;
    using namespace Microsoft::UI::Xaml::Controls;
    using namespace Windows::Data::Json;
    window.Title(L"OpenWsa · Android 17");
    StackPanel panel;
    panel.Padding({32, 28, 32, 28});
    panel.Spacing(12);
    TextBlock title, status;
    title.Text(L"OpenWsa · Android 17");
    title.FontSize(32);
    panel.Children().Append(title);
    panel.Children().Append(status);
    StackPanel actions;
    actions.Orientation(Orientation::Horizontal);
    actions.Spacing(8);
    Button open, refresh;
    open.Content(box_value(L"打开 Android 窗口"));
    open.Click([status](auto&&, auto&&) {
        if (!Launch()) status.Text(L"无法启动 Android 17。");
    });
    refresh.Content(box_value(L"刷新应用"));
    actions.Children().Append(open);
    actions.Children().Append(refresh);
    panel.Children().Append(actions);
    StackPanel rows;
    rows.Spacing(4);
    panel.Children().Append(rows);
    auto queue = window.DispatcherQueue();
    auto load = [queue, status, rows, refresh]() {
        refresh.IsEnabled(false);
        status.Text(L"正在读取 Android 17 应用…");
        rows.Children().Clear();
        std::thread([queue, status, rows, refresh]() {
            auto result = GuestApps();
            queue.TryEnqueue([result = std::move(result), queue, status, rows, refresh]() {
                refresh.IsEnabled(true);
                JsonObject inventory{nullptr};
                if (!JsonObject::TryParse(result, inventory)) {
                    status.Text(L"尚未连接到 Android 17。打开 Android 窗口后可刷新应用。");
                    return;
                }
                auto apps = inventory.GetNamedArray(L"apps");
                status.Text(L"Linux " + inventory.GetNamedString(L"kernel") + L"　·　" + to_hstring(apps.Size()) + L" 个可启动应用");
                for (auto value : apps) {
                    auto app = value.GetObject();
                    auto component = app.GetNamedString(L"component");
                    Button row;
                    row.HorizontalAlignment(HorizontalAlignment::Stretch);
                    row.HorizontalContentAlignment(HorizontalAlignment::Left);
                    row.Content(box_value(app.GetNamedString(L"name") + L"　 " + app.GetNamedString(L"version")));
                    row.Click([component, queue, status](auto&&, auto&&) {
                        std::thread([component, queue, status]() {
                            bool ok = !GuestApps(std::wstring(component)).empty();
                            queue.TryEnqueue([ok, status]() {
                                if (ok) Launch();
                                else status.Text(L"应用启动失败，请刷新 Android 17 的连接。");
                            });
                        }).detach();
                    });
                    rows.Children().Append(row);
                }
            });
        }).detach();
    };
    refresh.Click([load](auto&&, auto&&) { load(); });
    ScrollViewer scroll;
    scroll.Content(panel);
    window.Content(scroll);
    window.Activate();
    load();
}
}
