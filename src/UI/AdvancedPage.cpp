#include "pch.h"
#include "../Common/OpenWsaGuestImage.h"
#include "../Common/OpenWsaI18n.h"
#include "Pages.h"
#include "UiTheme.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace OpenWsaSettings::UI
{
    namespace
    {
        Controls::RadioButton MakeRadioWithDescription(
            winrt::hstring const& groupName,
            winrt::hstring const& title,
            winrt::hstring const& desc,
            bool isChecked = false,
            Controls::TextBlock* outDesc = nullptr)
        {
            Controls::RadioButton rb;
            rb.GroupName(groupName);
            rb.IsChecked(isChecked);
            rb.Margin(Xaml::Thickness{ 0, kSmallMargin, 0, 0 });

            Controls::StackPanel sp;
            sp.Children().Append(MakeTitleText(title));
            if (!desc.empty() || outDesc != nullptr)
            {
                auto descTb = MakeSubtitleText(desc);
                sp.Children().Append(descTb);
                if (outDesc) *outDesc = descTb;
            }

            rb.Content(sp);
            return rb;
        }

        std::wstring GetCurrentUserFolderPath()
        {
            wchar_t buf[MAX_PATH]{};
            DWORD n = GetEnvironmentVariableW(L"USERPROFILE", buf, MAX_PATH);
            if (n > 0 && n < MAX_PATH) return buf;
            return L"C:\\Users";
        }

        unsigned long long GetRecommendedMemoryGB(unsigned long long& outHighGB)
        {
            MEMORYSTATUSEX ms{};
            ms.dwLength = sizeof(ms);
            unsigned long long totalGB = 16;
            if (GlobalMemoryStatusEx(&ms))
            {
                totalGB = (ms.ullTotalPhys + (512ULL * 1024ULL * 1024ULL)) / (1024ULL * 1024ULL * 1024ULL);
                if (totalGB < 4) totalGB = 4;
            }
            outHighGB = (totalGB * 3) / 4;
            if (outHighGB < 4) outHighGB = 4;
            unsigned long long defGB = totalGB >= 16 ? 6 : (totalGB >= 8 ? 4 : 2);
            return defGB;
        }

        unsigned long long GetTotalPhysicalMemoryMB()
        {
            MEMORYSTATUSEX ms{};
            ms.dwLength = sizeof(ms);
            if (GlobalMemoryStatusEx(&ms))
            {
                unsigned long long mb = ms.ullTotalPhys / (1024ULL * 1024ULL);
                if (mb > 2048) return mb;
            }
            return 16384;
        }

        std::wstring FormatCompactNumber(double val)
        {
            wchar_t buf[64]{};
            std::swprintf(buf, 64, L"%.2f", val);
            std::wstring s(buf);
            auto dot = s.find(L'.');
            if (dot != std::wstring::npos)
            {
                while (!s.empty() && s.back() == L'0') s.pop_back();
                if (!s.empty() && s.back() == L'.') s.pop_back();
            }
            return s;
        }

        void AddAdvSearch(
            std::vector<SearchEntry>* outSearch,
            wchar_t const* title,
            wchar_t const* subtitle,
            wchar_t const* keywords,
            wchar_t const* glyph,
            Controls::Expander const& parentExp,
            Xaml::FrameworkElement const& target)
        {
            if (!outSearch) return;
            SearchEntry e{};
            e.tabId = L"advanced";
            e.tabTitle = openwsa::i18n::Tr(L"高级设置");
            e.title = title;
            e.subtitle = subtitle ? subtitle : L"";
            e.keywords = ToLowerCopy(std::wstring(title) + L" " + (subtitle ? subtitle : L"") + L" " + (keywords ? keywords : L""));
            e.glyph = glyph ? glyph : L"\uE713";
            e.parentExpander = parentExp;
            e.targetElement = target;
            outSearch->push_back(std::move(e));
        }
    }

    Xaml::UIElement BuildAdvancedPage(AdvancedPageControls* outControls, std::vector<SearchEntry>* outSearch)
    {
        Controls::StackPanel root;
        root.Children().Append(MakePageTitleHeader(openwsa::i18n::Tr(L"高级设置")));

        // ------------------------------------------------------------------
        // 1. 开发人员选项 (Expander, matching 内存和性能 / 图形首选项 / 窗口焦点)
        // ------------------------------------------------------------------
        {
            Controls::StackPanel expBody;

            Controls::StackPanel devMid;
            devMid.Children().Append(MakeTitleText(openwsa::i18n::Tr(L"开发人员模式")));

            auto devDisclaimer = MakeSubtitleText(
                openwsa::i18n::Tr(L"同一专用网络上的设备可以访问 OpenWsa。"));
            devMid.Children().Append(devDisclaimer);

            Controls::StackPanel linksRow;
            linksRow.Orientation(Controls::Orientation::Horizontal);

            auto manageDevLink = MakeCompactLink(openwsa::i18n::Tr(L"管理开发人员设置"), L"");
            linksRow.Children().Append(manageDevLink);

            Controls::TextBlock copyAdbSep = MakeSubtitleText(L"|");
            copyAdbSep.VerticalAlignment(Xaml::VerticalAlignment::Center);
            copyAdbSep.Margin(Xaml::Thickness{ 8.0, 0, 8.0, 0 });
            linksRow.Children().Append(copyAdbSep);

            auto copyAdbLink = MakeCompactLink(openwsa::i18n::Tr(L"复制 ADB 地址"), L"");
            linksRow.Children().Append(copyAdbLink);

            devMid.Children().Append(linksRow);

            Controls::ToggleSwitch devToggle{ nullptr };
            auto devToggleBox = MakeLeftLabelToggle(devToggle, false, true, kExpanderToggleRight);
            auto devRow = MakeSettingRow(nullptr, devMid, devToggleBox, false,
                                         Xaml::Thickness{ 0, kSmallMargin, 0, kSmallMargin });
            expBody.Children().Append(devRow);

            expBody.Children().Append(MakeDivider(-70.0));

            Controls::StackPanel adbMid;
            adbMid.Children().Append(MakeTitleText(openwsa::i18n::Tr(L"开启 ADB 调试")));
            adbMid.Children().Append(MakeSubtitleText(openwsa::i18n::Tr(L"允许通过 ADB 连接 OpenWsa")));

            Controls::ToggleSwitch adbToggle{ nullptr };
            auto adbToggleBox = MakeLeftLabelToggle(adbToggle, false, false, kExpanderToggleRight);
            auto adbRow = MakeSettingRow(nullptr, adbMid, adbToggleBox, false,
                                         Xaml::Thickness{ 0, kSmallMargin, 0, kSmallMargin });
            expBody.Children().Append(adbRow);

            Controls::TextBlock devSummary{ nullptr };
            auto devExp = MakeWsaExpander(L"\uEC7A", openwsa::i18n::Tr(L"开发人员选项"), expBody, false, openwsa::i18n::Tr(L"关"), &devSummary);
            root.Children().Append(devExp);
            AddAdvSearch(outSearch, openwsa::i18n::Tr(L"开发人员选项"), openwsa::i18n::Tr(L"折叠项：开发人员模式、管理开发人员设置与 ADB 调试"), L"developer dev mode adb 58526 调试 开发", L"\uEC7A", nullptr, devExp);
            AddAdvSearch(outSearch, openwsa::i18n::Tr(L"开发人员模式"), openwsa::i18n::Tr(L"开发人员选项 > 开启开发人员模式、管理开发人员设置与复制 ADB 地址"), L"developer dev mode adb 58526 调试 开发", L"\uEC7A", devExp, devRow);
            AddAdvSearch(outSearch, openwsa::i18n::Tr(L"开启 ADB 调试"), openwsa::i18n::Tr(L"开发人员选项 > 允许通过 ADB 连接 OpenWsa (127.0.0.1:58526)"), L"adb debug usb 调试 端口", L"\uEC7A", devExp, adbRow);

            if (outControls)
            {
                SetAutomation(devToggle, openwsa::i18n::Tr(L"开发人员模式"), L"DeveloperModeToggle");
                SetAutomation(adbToggle, openwsa::i18n::Tr(L"开启 ADB 调试"), L"AdbDebugToggle");
                outControls->DeveloperExpander = devExp;
                outControls->DeveloperSummaryText = devSummary;
                outControls->DeveloperModeToggle = devToggle;
                outControls->AdbDebugToggle = adbToggle;
                outControls->AdbDebugItem = adbRow;
                outControls->DeveloperDisclaimer = devDisclaimer;
                outControls->ManageDevLink = manageDevLink;
                outControls->CopyAdbLink = copyAdbLink;
                outControls->CopyAdbSep = copyAdbSep;
            }
        }

        // ------------------------------------------------------------------
        // 2. 内存和性能 (Expander, Content already has Padding=68,0,0,0)
        // ------------------------------------------------------------------
        {
            Controls::StackPanel expBody;
            expBody.Margin(Xaml::Thickness{ 0, kSmallMargin, 0, kSmallMargin });

            Controls::StackPanel vmResSection;
            vmResSection.Children().Append(MakeTitleText(openwsa::i18n::Tr(L"OpenWsa 资源")));
            auto asNeededRb = MakeRadioWithDescription(
                L"VMResources", openwsa::i18n::Tr(L"按需要"), openwsa::i18n::Tr(L"OpenWsa 在需要时启动，应用打开较慢"), true);
            auto partiallyRb = MakeRadioWithDescription(
                L"VMResources", openwsa::i18n::Tr(L"部分运行中"), openwsa::i18n::Tr(L"OpenWsa 以最少的资源运行，应用打开速度更快"), false);

            auto continuousRb = MakeRadioWithDescription(
                L"VMResources", openwsa::i18n::Tr(L"始终分配"), openwsa::i18n::Tr(L"OpenWsa 始终在运行并使用电脑资源，应用以最快速度打开"), false);
            continuousRb.Margin(Xaml::Thickness{ 0, kSmallMargin, 0, kSmallMargin });
            vmResSection.Children().Append(asNeededRb);
            vmResSection.Children().Append(partiallyRb);
            vmResSection.Children().Append(continuousRb);
            expBody.Children().Append(vmResSection);
            if (outControls)
            {
                SetAutomation(asNeededRb, openwsa::i18n::Tr(L"按需要"), L"VMResourcesAsNeeded");
                SetAutomation(partiallyRb, openwsa::i18n::Tr(L"部分运行中"), L"VMResourcesPartiallyRunning");
                SetAutomation(continuousRb, openwsa::i18n::Tr(L"始终分配"), L"VMResourcesContinuous");
                outControls->MemoryAsNeeded = asNeededRb;
                outControls->MemoryPartiallyRunning = partiallyRb;
                outControls->MemoryContinuous = continuousRb;
            }

            expBody.Children().Append(MakeDivider(-70.0));

            Controls::StackPanel memSection;
            memSection.Margin(Xaml::Thickness{ 0, kSmallMargin, 0, 0 });
            memSection.Children().Append(MakeTitleText(openwsa::i18n::Tr(L"内存分配")));

            unsigned long long highGB = 8;
            unsigned long long defGB = GetRecommendedMemoryGB(highGB);
            unsigned long long totalPhysMB = GetTotalPhysicalMemoryMB();

            const uint64_t lowBytes = 2ull * 1024ull * 1024ull * 1024ull;
            const uint64_t defaultBytes = defGB * 1024ull * 1024ull * 1024ull;
            const uint64_t highBytes = highGB * 1024ull * 1024ull * 1024ull;

            Controls::StackPanel comboRow;
            comboRow.Orientation(Controls::Orientation::Horizontal);
            comboRow.Margin(Xaml::Thickness{ 0, kSmallMargin, 0, 0 });

            Controls::ComboBox memCombo;
            memCombo.MinWidth(kButtonMinWidth);
            memCombo.MinHeight(kButtonMinHeight);
            memCombo.CornerRadius(Xaml::CornerRadius{ kControlCornerRadius, kControlCornerRadius, kControlCornerRadius, kControlCornerRadius });
            // Original WSA order: Low / Default / High / Custom.
            memCombo.Items().Append(winrt::box_value(openwsa::i18n::Tr(L"低(2 GB)")));
            memCombo.Items().Append(winrt::box_value(openwsa::i18n::Tr(L"默认(") + std::to_wstring(defGB) + L" GB)"));
            memCombo.Items().Append(winrt::box_value(openwsa::i18n::Tr(L"高(") + std::to_wstring(highGB) + L" GB)"));
            memCombo.Items().Append(winrt::box_value(openwsa::i18n::Tr(L"自定义")));
            memCombo.SelectedIndex(1);
            comboRow.Children().Append(memCombo);

            Controls::TextBox mbBox;
            mbBox.PlaceholderText(openwsa::i18n::Tr(L"输入数值"));
            mbBox.MinWidth(100.0);
            mbBox.Margin(Xaml::Thickness{ kSmallMargin, 0, 0, 0 });
            mbBox.Visibility(Xaml::Visibility::Collapsed);
            comboRow.Children().Append(mbBox);

            Controls::ComboBox unitCombo;
            unitCombo.MinWidth(76.0);
            unitCombo.MinHeight(kButtonMinHeight);
            unitCombo.CornerRadius(Xaml::CornerRadius{ kControlCornerRadius, kControlCornerRadius, kControlCornerRadius, kControlCornerRadius });
            unitCombo.Margin(Xaml::Thickness{ kSmallMargin, 0, 0, 0 });
            unitCombo.Items().Append(winrt::box_value(L"MB"));
            unitCombo.Items().Append(winrt::box_value(L"GB"));
            unitCombo.SelectedIndex(0);
            unitCombo.Visibility(Xaml::Visibility::Collapsed);
            comboRow.Children().Append(unitCombo);

            auto applyBtn = MakeWsaButton(openwsa::i18n::Tr(L"应用"), kSmallMargin, 0.0);
            applyBtn.Visibility(Xaml::Visibility::Collapsed);
            comboRow.Children().Append(applyBtn);

            memSection.Children().Append(comboRow);

            auto updateDescText = [totalPhysMB](int unitIdx) -> winrt::hstring
            {
                if (unitIdx == 1)
                {
                    double maxGb = std::floor((static_cast<double>(totalPhysMB) / 1024.0) * 10.0) / 10.0;
                    return winrt::hstring(openwsa::i18n::Tr(L"输入一个介于 2 和 ") + FormatCompactNumber(maxGb) + openwsa::i18n::Tr(L" GB 之间的值。内存越大，OpenWsa 性能可能越好。"));
                }
                return winrt::hstring(openwsa::i18n::Tr(L"输入一个介于 2048 和 ") + std::to_wstring(totalPhysMB) + openwsa::i18n::Tr(L" MB 之间的值。内存越大，OpenWsa 性能可能越好。"));
            };

            auto memDesc = MakeSubtitleText(updateDescText(0));
            memDesc.Margin(Xaml::Thickness{ 0, kSmallMargin, 0, 0 });
            memDesc.Visibility(Xaml::Visibility::Collapsed);
            memSection.Children().Append(memDesc);

            auto lastUnitIdx = std::make_shared<int>(0);
            unitCombo.SelectionChanged([unitCombo, mbBox, memDesc, updateDescText, lastUnitIdx](auto const&, auto const&)
            {
                int newUnit = unitCombo.SelectedIndex();
                if (newUnit < 0) newUnit = 0;
                if (newUnit != *lastUnitIdx)
                {
                    std::wstring raw(mbBox.Text().c_str());
                    if (!raw.empty())
                    {
                        wchar_t* endPtr = nullptr;
                        double val = std::wcstod(raw.c_str(), &endPtr);
                        if (endPtr != raw.c_str() && val > 0.0)
                        {
                            if (newUnit == 1 && *lastUnitIdx == 0)
                            {
                                mbBox.Text(winrt::hstring(FormatCompactNumber(val / 1024.0)));
                            }
                            else if (newUnit == 0 && *lastUnitIdx == 1)
                            {
                                long long mbVal = std::llround(val * 1024.0);
                                mbBox.Text(winrt::hstring(std::to_wstring(mbVal)));
                            }
                        }
                    }
                    *lastUnitIdx = newUnit;
                }
                memDesc.Text(updateDescText(newUnit));
            });

            memCombo.SelectionChanged([memCombo, mbBox, unitCombo, applyBtn, memDesc](auto const&, auto const&)
            {
                auto vis = memCombo.SelectedIndex() == 3 ? Xaml::Visibility::Visible : Xaml::Visibility::Collapsed;
                mbBox.Visibility(vis);
                unitCombo.Visibility(vis);
                applyBtn.Visibility(vis);
                memDesc.Visibility(vis);
            });

            Controls::StackPanel restartHint;
            restartHint.Orientation(Controls::Orientation::Horizontal);
            restartHint.Margin(Xaml::Thickness{ 0, kSmallMargin, 0, 0 });
            restartHint.Children().Append(MakeWsaIcon(L"\uE946", kMediumIconSize));
            auto restartTb = MakeSubtitleText(openwsa::i18n::Tr(L"在重新启动 OpenWsa 之前，更改可能不会生效。"));
            restartTb.Margin(Xaml::Thickness{ kSmallMargin, 0, 0, 0 });
            restartTb.VerticalAlignment(Xaml::VerticalAlignment::Center);
            restartHint.Children().Append(restartTb);
            memSection.Children().Append(restartHint);

            Controls::TextBlock memSummary{ nullptr };
            expBody.Children().Append(memSection);
            auto memExp = MakeWsaExpander(L"\uE9E9", openwsa::i18n::Tr(L"内存和性能"), expBody, false, L"", &memSummary);

            if (outControls)
            {
                SetAutomation(memCombo, openwsa::i18n::Tr(L"内存分配"), L"MemoryAllocationComboBox");
                SetAutomation(mbBox, openwsa::i18n::Tr(L"自定义内存分配数值"), L"CustomMemoryAllocationMB");
                SetAutomation(unitCombo, openwsa::i18n::Tr(L"自定义内存单位"), L"CustomMemoryAllocationUnit");
                SetAutomation(applyBtn, openwsa::i18n::Tr(L"应用"), L"CustomMemoryAllocationApply");
                outControls->MemoryCombo = memCombo;
                outControls->CustomMemoryBox = mbBox;
                outControls->CustomMemoryUnitCombo = unitCombo;
                outControls->CustomMemoryApply = applyBtn;
                outControls->CustomMemoryDesc = memDesc;
                outControls->MemoryExpander = memExp;
                outControls->MemorySummaryText = memSummary;
                outControls->TotalPhysicalMB = totalPhysMB;
                outControls->MemoryPresetBytes = { lowBytes, defaultBytes, highBytes, 0 };
            }

            root.Children().Append(memExp);
            AddAdvSearch(outSearch, openwsa::i18n::Tr(L"内存和性能"), openwsa::i18n::Tr(L"折叠项：OpenWsa 资源模式与内存分配"), L"memory ram performance vm 内存 性能", L"\uE9E9", nullptr, memExp);
            AddAdvSearch(outSearch, openwsa::i18n::Tr(L"OpenWsa 资源"), openwsa::i18n::Tr(L"内存和性能 > 按需要 / 部分运行中 / 始终分配"), L"vm resources ondemand partially continuous 资源 按需要 部分运行中 始终分配 性能 内存", L"\uE9E9", memExp, vmResSection);
            AddAdvSearch(outSearch, openwsa::i18n::Tr(L"内存分配"), openwsa::i18n::Tr(L"内存和性能 > 低 / 默认 / 高 / 自定义内存大小"), L"memory ram allocation custom mb gb 内存 分配 自定义 大小", L"\uE9E9", memExp, memSection);
        }

        // ------------------------------------------------------------------
        // 3. 图形首选项 (Expander, Col2 header summary = GraphicsPreferenceSelection)
        // ------------------------------------------------------------------
        {
            Controls::StackPanel expBody;
            expBody.Margin(Xaml::Thickness{ 0, kSmallMargin, 0, kSmallMargin });

            Controls::TextBlock gpuSummary{ nullptr };
            Controls::TextBlock hpDesc{ nullptr };
            Controls::TextBlock psDesc{ nullptr };
            auto highPerfRb = MakeRadioWithDescription(
                L"GraphicsPref", openwsa::i18n::Tr(L"高性能(默认)"), openwsa::i18n::Tr(L"对所有 Android™ 应用使用高性能 GPU。"), true, &hpDesc);
            highPerfRb.Margin(Xaml::Thickness{ 0, 0, 0, 0 });

            auto powerSaveRb = MakeRadioWithDescription(
                L"GraphicsPref", openwsa::i18n::Tr(L"节能"), openwsa::i18n::Tr(L"对所有 Android™ 应用使用节能 GPU。"), false, &psDesc);
            auto specificRb = MakeRadioWithDescription(
                L"GraphicsPref", openwsa::i18n::Tr(L"特定 GPU"), L"", false);

            Controls::ComboBox gpuCombo;
            gpuCombo.MinWidth(kButtonMinWidth);
            gpuCombo.MinHeight(kButtonMinHeight);
            gpuCombo.CornerRadius(Xaml::CornerRadius{ kControlCornerRadius, kControlCornerRadius, kControlCornerRadius, kControlCornerRadius });
            gpuCombo.Margin(Xaml::Thickness{ 28.0, 4.0, kExpanderContentRight, 0 });
            gpuCombo.IsEnabled(false);
            gpuCombo.Items().Append(winrt::box_value(openwsa::i18n::Tr(L"动态(自动选择)")));
            gpuCombo.SelectedIndex(0);

            expBody.Children().Append(highPerfRb);
            expBody.Children().Append(powerSaveRb);
            expBody.Children().Append(specificRb);
            expBody.Children().Append(gpuCombo);
            if (outControls)
            {
                SetAutomation(highPerfRb, openwsa::i18n::Tr(L"高性能(默认)"), L"GraphicsPreferenceHighPerformance");
                SetAutomation(powerSaveRb, openwsa::i18n::Tr(L"节能"), L"GraphicsPreferencePowerSaving");
                SetAutomation(specificRb, openwsa::i18n::Tr(L"特定 GPU"), L"GraphicsPreferenceSpecificGpu");
                SetAutomation(gpuCombo, openwsa::i18n::Tr(L"选择特定 GPU"), L"GpuSelectionDropdown");
                outControls->GraphicsHighPerformance = highPerfRb;
                outControls->GpuHighPerfDesc = hpDesc;
                outControls->GraphicsPowerSaving = powerSaveRb;
                outControls->GpuPowerSavingDesc = psDesc;
                outControls->GraphicsSpecificGpu = specificRb;
                outControls->GpuCombo = gpuCombo;
            }

            Controls::StackPanel restartHint;
            restartHint.Orientation(Controls::Orientation::Horizontal);
            restartHint.Margin(Xaml::Thickness{ 0, kSmallMargin, 0, 0 });
            restartHint.Children().Append(MakeWsaIcon(L"\uE946", kMediumIconSize));
            auto restartTb = MakeSubtitleText(openwsa::i18n::Tr(L"在重新启动 OpenWsa 之前，更改可能不会生效。"));
            restartTb.Margin(Xaml::Thickness{ kSmallMargin, 0, 0, 0 });
            restartTb.VerticalAlignment(Xaml::VerticalAlignment::Center);
            restartHint.Children().Append(restartTb);
            expBody.Children().Append(restartHint);

            auto exp = MakeWsaExpander(L"\uF211", openwsa::i18n::Tr(L"图形首选项"), expBody, false, openwsa::i18n::Tr(L"高性能(默认)"), &gpuSummary);
            highPerfRb.Checked([gpuSummary, gpuCombo](auto const&, auto const&)
            {
                gpuCombo.IsEnabled(false);
                if (gpuSummary) gpuSummary.Text(openwsa::i18n::Tr(L"高性能(默认)"));
            });
            powerSaveRb.Checked([gpuSummary, gpuCombo](auto const&, auto const&)
            {
                gpuCombo.IsEnabled(false);
                if (gpuSummary) gpuSummary.Text(openwsa::i18n::Tr(L"节能"));
            });
            specificRb.Checked([gpuSummary, gpuCombo](auto const&, auto const&)
            {
                gpuCombo.IsEnabled(true);
                if (gpuSummary) gpuSummary.Text(openwsa::i18n::Tr(L"特定 GPU"));
            });

            if (outControls) outControls->GraphicsExpander = exp;
            root.Children().Append(exp);
            AddAdvSearch(outSearch, openwsa::i18n::Tr(L"图形首选项"), openwsa::i18n::Tr(L"折叠项：高性能 GPU、节能 GPU 或特定 GPU"), L"gpu graphics display 显卡 图形", L"\uF211", nullptr, exp);
            AddAdvSearch(outSearch, openwsa::i18n::Tr(L"高性能 GPU（默认）"), openwsa::i18n::Tr(L"图形首选项 > 对所有 Android 应用使用高性能显卡"), L"gpu high performance 显卡 独显 高性能 图形", L"\uF211", exp, highPerfRb);
            AddAdvSearch(outSearch, openwsa::i18n::Tr(L"节能 GPU"), openwsa::i18n::Tr(L"图形首选项 > 对所有 Android 应用使用节能显卡"), L"gpu power saving 显卡 核显 节能 图形", L"\uF211", exp, powerSaveRb);
            AddAdvSearch(outSearch, openwsa::i18n::Tr(L"特定 GPU"), openwsa::i18n::Tr(L"图形首选项 > 手动指定运行所用显卡"), L"gpu specific adapter 特定 指定 显卡 图形", L"\uF211", exp, specificRb);
        }

        // ------------------------------------------------------------------
        // 4. 窗口焦点 (Expander, Col2 header summary = WindowFocusGroupSelection)
        // ------------------------------------------------------------------
        {
            Controls::StackPanel expBody;
            expBody.Margin(Xaml::Thickness{ 0, kSmallMargin, 0, kSmallMargin });

            Controls::TextBlock focusSummary{ nullptr };
            auto coopRb = MakeRadioWithDescription(
                L"WindowFocus",
                openwsa::i18n::Tr(L"协作(默认)"),
                openwsa::i18n::Tr(L"只有一个 Windows 应用或 Android™ 应用具有窗口焦点。切换到 Windows 应用时，使用的最后一个 Android™ 应用将失去焦点。"),
                true);
            coopRb.Margin(Xaml::Thickness{ 0, 0, kExpanderContentRight, 0 });

            auto indepRb = MakeRadioWithDescription(
                L"WindowFocus",
                openwsa::i18n::Tr(L"独立"),
                openwsa::i18n::Tr(L"窗口焦点由 Windows 和 OpenWsa 独立维护。这意味着 Android 应用和 Windows 应用可以同时处于焦点。"),
                false);
            indepRb.Margin(Xaml::Thickness{ 0, kSmallMargin, kExpanderContentRight, 0 });

            expBody.Children().Append(coopRb);
            expBody.Children().Append(indepRb);
            if (outControls)
            {
                SetAutomation(coopRb, openwsa::i18n::Tr(L"协作(默认)"), L"WindowFocusCooperative");
                SetAutomation(indepRb, openwsa::i18n::Tr(L"独立"), L"WindowFocusIndependent");
                outControls->FocusCooperative = coopRb;
                outControls->FocusIndependent = indepRb;
            }

            auto exp = MakeWsaExpander(L"\uE737", openwsa::i18n::Tr(L"窗口焦点"), expBody, false, openwsa::i18n::Tr(L"协作(默认)"), &focusSummary);
            coopRb.Checked([focusSummary](auto const&, auto const&) { if (focusSummary) focusSummary.Text(openwsa::i18n::Tr(L"协作(默认)")); });
            indepRb.Checked([focusSummary](auto const&, auto const&) { if (focusSummary) focusSummary.Text(openwsa::i18n::Tr(L"独立")); });
            if (outControls) outControls->FocusExpander = exp;
            root.Children().Append(exp);
            AddAdvSearch(outSearch, openwsa::i18n::Tr(L"窗口焦点"), openwsa::i18n::Tr(L"折叠项：在协作模式与独立模式间切换"), L"window focus 窗口 焦点", L"\uE737", nullptr, exp);
            AddAdvSearch(outSearch, openwsa::i18n::Tr(L"协作模式（窗口焦点）"), openwsa::i18n::Tr(L"窗口焦点 > 仅一个 Windows 或 Android 应用拥有焦点"), L"window focus cooperative 协作 窗口 焦点", L"\uE737", exp, coopRb);
            AddAdvSearch(outSearch, openwsa::i18n::Tr(L"独立模式（窗口焦点）"), openwsa::i18n::Tr(L"窗口焦点 > Windows 与 Android 应用可同时保持焦点"), L"window focus independent 独立 窗口 焦点", L"\uE737", exp, indepRb);
        }

        // ------------------------------------------------------------------
        // 5. OpenWsa 系统架构
        // ------------------------------------------------------------------
        {
            Controls::StackPanel mid;
            mid.Spacing(2.0);
            mid.Children().Append(MakeTitleText(openwsa::i18n::Tr(L"OpenWsa 开源运行时")));
            mid.Children().Append(MakeSubtitleText(openwsa::i18n::Tr(openwsa::guest::IsAndroid17Package() ? L"Android 17 (API 37) · Linux 6.18 LTS · 原版 Android 设置。" : L"Android 15 QPR2 (API 35) · Linux 6.6 LTS · 原版 Android 设置。")));

            auto row = MakeSettingRow(L"\uE950", mid, nullptr, false,
                                      Xaml::Thickness{ 0, kSmallMargin, 0, kSmallMargin });
            auto archCard = MakeCard(row);
            root.Children().Append(archCard);
            AddAdvSearch(outSearch, openwsa::i18n::Tr(L"OpenWsa 开源运行时"), openwsa::i18n::Tr(openwsa::guest::IsAndroid17Package() ? L"Android 17 · Linux 6.18 LTS 系统架构信息" : L"Android 15 QPR2 · Linux 6.6 LTS 系统架构信息"), L"runtime android linux kernel 架构 运行时 开源", L"\uE950", nullptr, archCard);
        }

        // ------------------------------------------------------------------
        // 6. 桥接与共享 (Expander — Host bridges auto-on, Clipboard always shared;
        //    Local Network Access remains toggleable as firewall isolation.)
        // ------------------------------------------------------------------
        {
            Controls::StackPanel expBody;

            Controls::Grid localNetRow{ nullptr };
            Controls::Grid vkRow{ nullptr };
            Controls::Grid sharedFolderRow{ nullptr };

            // 本地网络访问（防火墙隔离开关）
            {
                Controls::StackPanel mid;
                mid.Children().Append(MakeTitleText(openwsa::i18n::Tr(L"本地网络访问")));
                mid.Children().Append(MakeSubtitleText(
                    openwsa::i18n::Tr(L"开启后允许应用与同一局域网设备及宿主机互通；关闭则进入防火墙隔离模式（仅保留公网访问，阻断内外网互通）。更改将在重新启动 OpenWsa 后生效。")));
                Controls::ToggleSwitch localNetworkToggle{ nullptr };
                auto ts = MakeLeftLabelToggle(localNetworkToggle, true, true, kExpanderToggleRight);
                SetAutomation(localNetworkToggle, openwsa::i18n::Tr(L"本地网络访问"), L"LocalNetworkAccessToggle");
                if (outControls) outControls->LocalNetworkToggle = localNetworkToggle;
                localNetRow = MakeSettingRow(nullptr, mid, ts, false,
                                             Xaml::Thickness{ 0, kSmallMargin, 0, kSmallMargin });
                expBody.Children().Append(localNetRow);
            }

            expBody.Children().Append(MakeDivider(-70.0));

            // 同步 Windows 位置（默认关闭，实时生效）
            {
                Controls::StackPanel mid;
                mid.Children().Append(MakeTitleText(openwsa::i18n::Tr(L"同步 Windows 位置")));
                mid.Children().Append(MakeSubtitleText(
                    openwsa::i18n::Tr(L"默认关闭。开启后将 Windows 系统定位同步至 Android 子系统，关闭时不会调用 Windows 定位服务。更改立即生效。")));
                Controls::ToggleSwitch locationSyncToggle{ nullptr };
                auto ts = MakeLeftLabelToggle(locationSyncToggle, false, true, kExpanderToggleRight);
                SetAutomation(locationSyncToggle, openwsa::i18n::Tr(L"同步 Windows 位置"), L"LocationSyncToggle");
                if (outControls) outControls->LocationSyncToggle = locationSyncToggle;
                auto locRow = MakeSettingRow(nullptr, mid, ts, false,
                                             Xaml::Thickness{ 0, kSmallMargin, 0, kSmallMargin });
                expBody.Children().Append(locRow);
            }

            expBody.Children().Append(MakeDivider(-70.0));

            // Vulkan 驱动程序 (Margin=ExpanderContentToggleRightMargin 0,0,61,0)
            {
                Controls::StackPanel mid;
                mid.Children().Append(MakeTitleText(openwsa::i18n::Tr(L"Vulkan 驱动程序")));
                mid.Children().Append(MakeSubtitleText(openwsa::i18n::Tr(L"选择要为 Android™ 应用启用的 Vulkan 驱动程序（选「无」将仅使用 OpenGL ES 渲染；更改将在重新启动 OpenWsa 后生效）。")));

                Controls::ComboBox vkCombo;
                vkCombo.MinWidth(kButtonMinWidth);
                vkCombo.MinHeight(kButtonMinHeight);
                vkCombo.CornerRadius(Xaml::CornerRadius{ kControlCornerRadius, kControlCornerRadius, kControlCornerRadius, kControlCornerRadius });
                vkCombo.Margin(Xaml::Thickness{ kSmallMargin, 0, kExpanderToggleRight, 0 });
                vkCombo.Items().Append(winrt::box_value(openwsa::i18n::Tr(L"系统默认")));
                vkCombo.Items().Append(winrt::box_value(openwsa::i18n::Tr(L"无")));
                vkCombo.SelectedIndex(0);
                SetAutomation(vkCombo, openwsa::i18n::Tr(L"Vulkan 驱动程序"), L"VulkanDriverComboBox");
                if (outControls) outControls->VulkanCombo = vkCombo;

                vkRow = MakeSettingRow(nullptr, mid, vkCombo, false,
                                       Xaml::Thickness{ 0, kSmallMargin, 0, kSmallMargin });
                expBody.Children().Append(vkRow);
            }

            expBody.Children().Append(MakeDivider(-70.0));

            // 共享用户文件夹
            {
                Controls::StackPanel mid;
                mid.Children().Append(MakeTitleText(openwsa::i18n::Tr(L"共享用户文件夹")));
                mid.Children().Append(MakeSubtitleText(
                    openwsa::i18n::Tr(L"允许 OpenWsa 访问 Windows 用户文件夹，如文档和图片。更改将在你重新启动 OpenWsa 后生效。")));
                Controls::ToggleSwitch userFolderToggle{ nullptr };
                auto ts = MakeLeftLabelToggle(userFolderToggle, true, true, kExpanderToggleRight);
                if (outControls) outControls->UserFolderSharingToggle = userFolderToggle;
                sharedFolderRow = MakeSettingRow(nullptr, mid, ts, false,
                                                 Xaml::Thickness{ 0, kSmallMargin, 0, kSmallMargin });
                expBody.Children().Append(sharedFolderRow);

                Controls::HyperlinkButton pathLink;
                Controls::TextBlock pathTb = MakeTitleText(winrt::hstring{ GetCurrentUserFolderPath() });
                pathLink.Content(pathTb);
                pathLink.Padding(Xaml::Thickness{ 0, 0, 0, 0 });
                expBody.Children().Append(pathLink);
                if (outControls) outControls->SharedFolderLink = pathLink;
                if (outControls) outControls->SharedFolderPathText = pathTb;

                Controls::StackPanel btnRow;
                btnRow.Orientation(Controls::Orientation::Horizontal);
                btnRow.Margin(Xaml::Thickness{ 0, kSmallMargin, 0, kSmallMargin });
                auto changeBtn = MakeWsaButton(openwsa::i18n::Tr(L"更改文件夹"), 0.0, 0.0);
                auto resetBtn = MakeWsaButton(openwsa::i18n::Tr(L"还原默认值"), kSmallMargin, 0.0);
                btnRow.Children().Append(changeBtn);
                btnRow.Children().Append(resetBtn);
                expBody.Children().Append(btnRow);
                if (outControls)
                {
                    SetAutomation(userFolderToggle, openwsa::i18n::Tr(L"共享用户文件夹"), L"UserFolderSharingToggle");
                    SetAutomation(changeBtn, openwsa::i18n::Tr(L"更改文件夹"), L"EditSharedUserFolderPathButton");
                    SetAutomation(resetBtn, openwsa::i18n::Tr(L"还原默认值"), L"ResetSharedUserFolderPathButton");
                    outControls->ChangeFolderButton = changeBtn;
                    outControls->ResetFolderButton = resetBtn;
                }
            }

            auto expExp = MakeWsaExpander(L"\uF196", openwsa::i18n::Tr(L"桥接与共享"), expBody, false);
            if (outControls) outControls->ExperimentalExpander = expExp;
            root.Children().Append(expExp);

            AddAdvSearch(outSearch, openwsa::i18n::Tr(L"桥接与共享"), openwsa::i18n::Tr(L"折叠项：本地网络访问（防火墙隔离）、Vulkan 与共享文件夹"), L"experimental bridge network firewall labs 桥接 共享 网络 防火墙 实验性", L"\uF196", nullptr, expExp);
            AddAdvSearch(outSearch, openwsa::i18n::Tr(L"本地网络访问"), openwsa::i18n::Tr(L"桥接与共享 > 开启局域网互通，或关闭进入防火墙隔离模式"), L"lan network local firewall isolation 网络 局域网 防火墙 隔离", L"\uF196", expExp, localNetRow);
            AddAdvSearch(outSearch, openwsa::i18n::Tr(L"Vulkan 驱动程序"), openwsa::i18n::Tr(L"桥接与共享 > 选择 Android 应用的 Vulkan 驱动（系统默认 / 无）"), L"vulkan opengl gles gpu 驱动 图形", L"\uF196", expExp, vkRow);
            AddAdvSearch(outSearch, openwsa::i18n::Tr(L"共享用户文件夹"), openwsa::i18n::Tr(L"桥接与共享 > 共享 Windows 用户文件夹并更改共享目录"), L"shared folder documents pictures 共享 文件夹 目录", L"\uF196", expExp, sharedFolderRow);
        }

        return WrapScrollPage(root);
    }
}
