#include "pch.h"
#include "../Common/A17PreviewLaunch.h"
#include "../Common/OpenWsaI18n.h"
#include "Pages.h"
#include "UiTheme.h"

namespace OpenWsaSettings::UI
{
    namespace
    {
        void AddSearch(
            std::vector<SearchEntry>* outSearch,
            wchar_t const* tabId,
            wchar_t const* tabTitle,
            wchar_t const* title,
            wchar_t const* subtitle,
            wchar_t const* keywords,
            wchar_t const* glyph,
            Controls::Expander const& parentExp,
            Xaml::FrameworkElement const& target)
        {
            if (!outSearch) return;
            SearchEntry e{};
            e.tabId = tabId;
            e.tabTitle = tabTitle;
            e.title = title;
            e.subtitle = subtitle ? subtitle : L"";
            e.keywords = ToLowerCopy(std::wstring(title) + L" " + (subtitle ? subtitle : L"") + L" " + (keywords ? keywords : L""));
            e.glyph = glyph ? glyph : L"\uE713";
            e.parentExpander = parentExp;
            e.targetElement = target;
            outSearch->push_back(std::move(e));
        }
        // Bespoke custom-drawn Win11 Fluent vector icon for "重置外部设置":
        // Sleek uniform-stroke Fluent desktop window frame + clean circular reset arrow.
        Xaml::UIElement MakeResetExternalIcon()
        {
            constexpr wchar_t const* kIconXaml = LR"(
<Viewbox xmlns="http://schemas.microsoft.com/winfx/2006/xaml/presentation"
         Width="20" Height="20" Stretch="Uniform">
  <Canvas Width="24" Height="24">
    <!-- Clean Fluent desktop window frame (open at bottom-right for reset badge) -->
    <Path Stroke="{ThemeResource TextFillColorPrimaryBrush}"
          StrokeThickness="1.5"
          StrokeStartLineCap="Round" StrokeEndLineCap="Round" StrokeLineJoin="Round"
          Data="M 10.5,19.25 H 4.75 A 2.25,2.25 0 0 1 2.5,17 V 5.75 A 2.25,2.25 0 0 1 4.75,3.5 H 19.25 A 2.25,2.25 0 0 1 21.5,5.75 V 10.25" />
    <!-- Subtle window header bar divider -->
    <Path Stroke="{ThemeResource TextFillColorPrimaryBrush}"
          StrokeThickness="1.35"
          StrokeStartLineCap="Round" StrokeEndLineCap="Round"
          Data="M 2.75,8.0 H 21.25" />
    <!-- Minimalist window titlebar indicator pills -->
    <Ellipse Canvas.Left="5.2" Canvas.Top="5.1" Width="1.4" Height="1.4"
             Fill="{ThemeResource TextFillColorSecondaryBrush}" />
    <Ellipse Canvas.Left="7.8" Canvas.Top="5.1" Width="1.4" Height="1.4"
             Fill="{ThemeResource TextFillColorSecondaryBrush}" />
    <!-- Crisp circular Fluent reset arc + arrowhead in system accent -->
    <Path Stroke="{ThemeResource AccentTextFillColorPrimaryBrush}"
          StrokeThickness="1.65"
          StrokeStartLineCap="Round" StrokeEndLineCap="Round" StrokeLineJoin="Round"
          Data="M 21.0,16.75 A 4.25,4.25 0 1 1 19.65,13.45" />
    <Path Stroke="{ThemeResource AccentTextFillColorPrimaryBrush}"
          StrokeThickness="1.65"
          StrokeStartLineCap="Round" StrokeEndLineCap="Round" StrokeLineJoin="Round"
          Data="M 20.35,11.15 L 19.85,13.8 L 17.2,13.3" />
  </Canvas>
</Viewbox>)";
            try
            {
                return Xaml::Markup::XamlReader::Load(kIconXaml).as<Xaml::UIElement>();
            }
            catch (...)
            {
                return MakeFluentIcon(L"\uE777", kBaseIconSize);
            }
        }
    }

    Xaml::UIElement BuildSystemPage(SystemPageControls* outControls, std::vector<SearchEntry>* outSearch)
    {
        Controls::StackPanel root;
        root.Children().Append(MakePageTitleHeader(openwsa::i18n::Tr(L"系统")));

        if (!openwsa::preview::ClientPath().empty())
        {
            auto title = MakeTitleText(L"Android 17 Preview");
            auto start = MakeWsaButton(openwsa::i18n::Tr(L"启动 Android"), kSmallMargin, kSmallMargin);
            SetAutomation(start, L"Start Android 17 Preview", L"StartA17Preview");
            start.Click([](auto const&, auto const&) {
                if (!openwsa::preview::Launch())
                    ::MessageBoxW(nullptr, L"Could not launch the A17 preview client.", L"OpenWsa", MB_ICONERROR);
            });
            root.Children().Append(MakeCard(MakeSettingRow(L"\uE768", title, start, false,
                Xaml::Thickness{ 0, kSmallMargin, 0, kSmallMargin })));
        }

        // 1. 文件
        {
            auto title = MakeTitleText(openwsa::i18n::Tr(L"文件"));
            auto link = MakeExternalLinkButton(L"", kSmallMargin);
            SetAutomation(link, openwsa::i18n::Tr(L"打开 OpenWsa 文件文件夹"), L"FilesLink");
            if (outControls) outControls->FilesLink = link;
            auto row = MakeSettingRow(L"\uE838", title, link, false,
                                      Xaml::Thickness{ 0, kSmallMediumMargin, 0, kSmallMediumMargin });
            auto card = MakeCard(row);
            root.Children().Append(card);
            AddSearch(outSearch, L"system", openwsa::i18n::Tr(L"系统"), openwsa::i18n::Tr(L"文件"), openwsa::i18n::Tr(L"打开 OpenWsa Android 文件管理器"), L"files folder storage 存储 文件夹", L"\uE838", nullptr, card);
        }

        // 2. 显示语言 (Multi-language selector: Follow Windows + 8 languages)
        {
            Controls::StackPanel mid;
            mid.Spacing(2.0);
            mid.Children().Append(MakeTitleText(openwsa::i18n::Tr(L"显示语言")));
            mid.Children().Append(MakeSubtitleText(
                openwsa::i18n::Tr(L"选择 OpenWsa 设置与启动界面的显示语言（切换后将自动重启设置界面）")));

            Controls::ComboBox langCombo;
            langCombo.MinWidth(190.0);
            langCombo.Margin(Xaml::Thickness{ kSmallMargin, 0, kSmallMargin, 0 });
            const auto& opts = openwsa::i18n::GetLanguageOptions();
            const std::wstring currentCfg = openwsa::i18n::GetConfiguredLangCode();
            int selectedIdx = 0;
            for (size_t i = 0; i < opts.size(); ++i)
            {
                const wchar_t* label = opts[i].isAuto
                    ? openwsa::i18n::Tr(opts[i].nativeName)
                    : opts[i].nativeName;
                langCombo.Items().Append(winrt::box_value(label));
                if (_wcsicmp(currentCfg.c_str(), opts[i].code) == 0)
                    selectedIdx = static_cast<int>(i);
            }
            langCombo.SelectedIndex(selectedIdx);
            SetAutomation(langCombo, openwsa::i18n::Tr(L"显示语言"), L"DisplayLanguageComboBox");
            if (outControls) outControls->LanguageCombo = langCombo;

            auto row = MakeSettingRow(nullptr, mid, langCombo, false,
                                      Xaml::Thickness{ 0, kSmallMargin, 0, kSmallMargin });
            auto langIcon = MakeFluentIcon(L"\uE774", kBaseIconSize);
            langIcon.Margin(Xaml::Thickness{ kMediumMargin, 0, kMediumMargin, 0 });
            Controls::Grid::SetColumn(langIcon, 0);
            row.Children().Append(langIcon);
            auto card = MakeCard(row);
            root.Children().Append(card);
            AddSearch(outSearch, L"system", openwsa::i18n::Tr(L"系统"), openwsa::i18n::Tr(L"显示语言"), openwsa::i18n::Tr(L"选择 OpenWsa 界面显示语言（支持多语言与跟随系统）"), L"language locale i18n english chinese japanese korean german french spanish 语言 简体 繁体 英文 日语 韩语 德语 法语 西班牙语", L"\uE774", nullptr, card);
        }

        // 2. 关闭 OpenWsa
        {
            Controls::StackPanel mid;
            mid.Spacing(2.0);
            mid.Children().Append(MakeTitleText(openwsa::i18n::Tr(L"关闭 OpenWsa")));
            mid.Children().Append(MakeSubtitleText(openwsa::i18n::Tr(L"所有 Android 应用都将关闭，OpenWsa 将在下次打开应用时重新启动")));

            Controls::StackPanel shutdownNotice;
            shutdownNotice.Orientation(Controls::Orientation::Horizontal);
            shutdownNotice.Margin(Xaml::Thickness{ 0, kSmallMargin, 0, 0 });
            shutdownNotice.Visibility(Xaml::Visibility::Collapsed);
            shutdownNotice.Children().Append(MakeWsaIcon(L"\uE946", kMediumIconSize));
            auto statusTb = MakeSubtitleText(openwsa::i18n::Tr(L"OpenWsa 已关闭，不再运行"));
            statusTb.Margin(Xaml::Thickness{ kSmallMargin, 0, 0, 0 });
            statusTb.VerticalAlignment(Xaml::VerticalAlignment::Center);
            shutdownNotice.Children().Append(statusTb);
            mid.Children().Append(shutdownNotice);
            if (outControls) outControls->ShutdownNoticePanel = shutdownNotice;

            auto shutdownBtn = MakeWsaButton(openwsa::i18n::Tr(L"关闭"), kSmallMargin, kSmallMargin);
            SetAutomation(shutdownBtn, openwsa::i18n::Tr(L"关闭"), L"ShutdownAndroidButton");
            if (outControls) outControls->ShutdownButton = shutdownBtn;
            auto row = MakeSettingRow(L"\uE7E8", mid, shutdownBtn, false,
                                      Xaml::Thickness{ 0, kSmallMargin, 0, kSmallMargin });
            auto card = MakeCard(row);
            root.Children().Append(card);
            AddSearch(outSearch, L"system", openwsa::i18n::Tr(L"系统"), openwsa::i18n::Tr(L"关闭 OpenWsa"), openwsa::i18n::Tr(L"停止 Android 子系统虚拟机"), L"shutdown stop power vm 关机 停止 退出", L"\uE7E8", nullptr, card);
        }

        // 3. 重置外部设置
        {
            Controls::StackPanel mid;
            mid.Spacing(2.0);
            mid.Children().Append(MakeTitleText(openwsa::i18n::Tr(L"重置外部设置")));
            mid.Children().Append(MakeSubtitleText(
                openwsa::i18n::Tr(L"重置所有 Windows 端外部配置（含应用窗口大小与位置、标题栏后台锁、桌面小组件、标签顺序及高级选项），不清除安卓内部数据")));

            auto resetBtn = MakeWsaButton(openwsa::i18n::Tr(L"重置"), kSmallMargin, kSmallMargin);
            SetAutomation(resetBtn, openwsa::i18n::Tr(L"重置外部设置"), L"ResetExternalSettingsButton");
            if (outControls) outControls->ResetExternalButton = resetBtn;

            auto row = MakeSettingRow(nullptr, mid, resetBtn, false,
                                      Xaml::Thickness{ 0, kSmallMargin, 0, kSmallMargin });
            auto customIcon = MakeResetExternalIcon();
            if (auto fe = customIcon.try_as<Xaml::FrameworkElement>())
            {
                fe.Margin(Xaml::Thickness{ kMediumMargin, 0, kMediumMargin, 0 });
                fe.VerticalAlignment(Xaml::VerticalAlignment::Center);
                fe.HorizontalAlignment(Xaml::HorizontalAlignment::Center);
                Controls::Grid::SetColumn(fe, 0);
                row.Children().Append(fe);
            }
            auto card = MakeCard(row);
            root.Children().Append(card);
            AddSearch(outSearch, L"system", openwsa::i18n::Tr(L"系统"), openwsa::i18n::Tr(L"重置外部设置"), openwsa::i18n::Tr(L"重置所有窗口大小、后台锁与 Windows 端配置"), L"reset restore default window bounds lock 重置 恢复 外部 默认 窗口 大小 锁", L"\uE777", nullptr, card);
        }

        return WrapScrollPage(root);
    }

    // Dedicated "组件" (Desktop Widget) tab page preserving every existing widget control & native scrollbar!
    Xaml::UIElement BuildWidgetPage(WidgetPageControls* outControls, std::vector<SearchEntry>* outSearch)
    {
        Controls::StackPanel root;
        root.Children().Append(MakePageTitleHeader(openwsa::i18n::Tr(L"桌面小组件")));

        // 1. 开启桌面小组件
        {
            Controls::StackPanel mid;
            mid.Spacing(2.0);
            mid.Children().Append(MakeTitleText(openwsa::i18n::Tr(L"开启桌面小组件")));
            mid.Children().Append(MakeSubtitleText(
                openwsa::i18n::Tr(L"在桌面显示应用框或侧边悬浮球。支持拖入 APK、拖出图标到桌面创建快捷方式及自由排序。")));
            Controls::ToggleSwitch enableToggle{ nullptr };
            auto ts = MakeLeftLabelToggle(enableToggle, false, true, kSmallMargin);
            SetAutomation(enableToggle, openwsa::i18n::Tr(L"开启桌面小组件"), L"DesktopWidgetEnabledToggle");
            if (outControls) outControls->WidgetEnabledToggle = enableToggle;
            auto row = MakeSettingRow(nullptr, mid, ts, false,
                                      Xaml::Thickness{ 0, kSmallMargin, 0, kSmallMargin });
            auto widgetEnableIcon = MakeFluentIcon(L"\uE74C", kBaseIconSize);
            widgetEnableIcon.Margin(Xaml::Thickness{ kMediumMargin, 0, kMediumMargin, 0 });
            Controls::Grid::SetColumn(widgetEnableIcon, 0);
            row.Children().Append(widgetEnableIcon);
            auto card = MakeCard(row);
            root.Children().Append(card);
            AddSearch(outSearch, L"widget", openwsa::i18n::Tr(L"组件"), openwsa::i18n::Tr(L"开启桌面小组件"), openwsa::i18n::Tr(L"在桌面显示应用框或侧边悬浮球"), L"widget desktop 小组件 组件 桌面", L"\uE74C", nullptr, card);
        }

        // 2. 开机自动启动桌面小组件
        {
            Controls::StackPanel mid;
            mid.Spacing(2.0);
            mid.Children().Append(MakeTitleText(openwsa::i18n::Tr(L"开机自动启动桌面小组件")));
            mid.Children().Append(MakeSubtitleText(
                openwsa::i18n::Tr(L"Windows 开机后自动在后台启动桌面小组件（不弹出设置窗口，关闭设置主窗口时自动隐藏到系统托盘）")));
            Controls::ToggleSwitch autoStartToggle{ nullptr };
            auto ts = MakeLeftLabelToggle(autoStartToggle, false, true, kSmallMargin);
            SetAutomation(autoStartToggle, openwsa::i18n::Tr(L"开机自动启动桌面小组件"), L"DesktopWidgetAutoStartToggle");
            if (outControls) outControls->WidgetAutoStartToggle = autoStartToggle;
            auto row = MakeSettingRow(nullptr, mid, ts, false,
                                      Xaml::Thickness{ 0, kSmallMargin, 0, kSmallMargin });
            auto autoStartIcon = MakeFluentIcon(L"\uEC48", kBaseIconSize);
            autoStartIcon.Margin(Xaml::Thickness{ kMediumMargin, 0, kMediumMargin, 0 });
            Controls::Grid::SetColumn(autoStartIcon, 0);
            row.Children().Append(autoStartIcon);
            auto card = MakeCard(row);
            root.Children().Append(card);
            AddSearch(outSearch, L"widget", openwsa::i18n::Tr(L"组件"), openwsa::i18n::Tr(L"开机自动启动桌面小组件"), openwsa::i18n::Tr(L"登录 Windows 后静默后台启动小组件"), L"autostart boot startup 开机 自启 托盘", L"\uEC48", nullptr, card);
        }

        // 3. 小组件形态（应用框 / 侧边悬浮球）
        {
            Controls::StackPanel mid;
            mid.Spacing(2.0);
            mid.Children().Append(MakeTitleText(openwsa::i18n::Tr(L"小组件形态")));
            mid.Children().Append(MakeSubtitleText(openwsa::i18n::Tr(L"在桌面应用框与侧边悬浮球之间切换")));
            Controls::ComboBox modeCombo;
            modeCombo.MinWidth(180.0);
            modeCombo.Margin(Xaml::Thickness{ kSmallMargin, 0, kSmallMargin, 0 });
            modeCombo.Items().Append(winrt::box_value(openwsa::i18n::Tr(L"桌面应用框")));
            modeCombo.Items().Append(winrt::box_value(openwsa::i18n::Tr(L"侧边悬浮球")));
            modeCombo.SelectedIndex(0);
            if (outControls) outControls->WidgetModeCombo = modeCombo;
            auto row = MakeSettingRow(nullptr, mid, modeCombo, false,
                                      Xaml::Thickness{ 0, kSmallMargin, 0, kSmallMargin });
            auto modeIcon = MakeFluentIcon(L"\uE8A9", kBaseIconSize);
            modeIcon.Margin(Xaml::Thickness{ kMediumMargin, 0, kMediumMargin, 0 });
            Controls::Grid::SetColumn(modeIcon, 0);
            row.Children().Append(modeIcon);
            auto card = MakeCard(row);
            root.Children().Append(card);
            AddSearch(outSearch, L"widget", openwsa::i18n::Tr(L"组件"), openwsa::i18n::Tr(L"小组件形态"), openwsa::i18n::Tr(L"切换桌面应用框与侧边悬浮球"), L"mode orb folder 形态 悬浮球 应用框 文件夹", L"\uE8A9", nullptr, card);
        }

        // 4. 背景模糊程度（0% 完全透明 ~ 100% 浓郁磨砂）
        {
            Controls::StackPanel mid;
            mid.Spacing(2.0);
            mid.Children().Append(MakeTitleText(openwsa::i18n::Tr(L"背景模糊程度")));
            mid.Children().Append(MakeSubtitleText(openwsa::i18n::Tr(L"0% 为完全透明，向右滑动从极轻薄雾无级平滑过渡到浓郁磨砂模糊")));

            Controls::StackPanel sliderBox;
            sliderBox.Orientation(Controls::Orientation::Horizontal);
            sliderBox.Spacing(10.0);
            sliderBox.VerticalAlignment(Xaml::VerticalAlignment::Center);
            sliderBox.Margin(Xaml::Thickness{ kSmallMargin, 0, kSmallMargin, 0 });

            Controls::Slider blurSlider;
            blurSlider.Minimum(0.0);
            blurSlider.Maximum(100.0);
            blurSlider.StepFrequency(1.0);
            blurSlider.Value(65.0);
            blurSlider.Width(170.0);
            blurSlider.VerticalAlignment(Xaml::VerticalAlignment::Center);

            auto valTb = MakeSubtitleText(L"65%");
            valTb.MinWidth(38.0);
            valTb.VerticalAlignment(Xaml::VerticalAlignment::Center);

            sliderBox.Children().Append(blurSlider);
            sliderBox.Children().Append(valTb);
            if (outControls)
            {
                outControls->WidgetBlurSlider = blurSlider;
                outControls->WidgetBlurValueText = valTb;
            }
            auto row = MakeSettingRow(nullptr, mid, sliderBox, false,
                                      Xaml::Thickness{ 0, kSmallMargin, 0, kSmallMargin });
            auto blurIcon = MakeFluentIcon(L"\uE790", kBaseIconSize);
            blurIcon.Margin(Xaml::Thickness{ kMediumMargin, 0, kMediumMargin, 0 });
            Controls::Grid::SetColumn(blurIcon, 0);
            row.Children().Append(blurIcon);
            auto card = MakeCard(row);
            root.Children().Append(card);
            AddSearch(outSearch, L"widget", openwsa::i18n::Tr(L"组件"), openwsa::i18n::Tr(L"背景模糊程度"), openwsa::i18n::Tr(L"调节桌面小组件 0%~100% 透明与实时高斯模糊"), L"blur transparent acrylic opacity 模糊 透明 磨砂 背景", L"\uE790", nullptr, card);
        }

        // 5. 默认单位格（列 × 行）
        {
            Controls::StackPanel mid;
            mid.Spacing(2.0);
            mid.Children().Append(MakeTitleText(openwsa::i18n::Tr(L"默认单位格（列 × 行）")));
            auto gridDescTb = MakeSubtitleText(openwsa::i18n::Tr(L"自动识别当前屏幕桌面网格，支持从 2×2 到当前屏幕最大行列自由调节"));
            mid.Children().Append(gridDescTb);

            Controls::StackPanel gridPickers;
            gridPickers.Orientation(Controls::Orientation::Horizontal);
            gridPickers.Spacing(6.0);
            gridPickers.VerticalAlignment(Xaml::VerticalAlignment::Center);
            gridPickers.Margin(Xaml::Thickness{ kSmallMargin, 0, kSmallMargin, 0 });

            Controls::ComboBox colsCombo;
            colsCombo.MinWidth(74.0);
            Controls::ComboBox rowsCombo;
            rowsCombo.MinWidth(74.0);
            for (int n = 2; n <= 10; ++n)
            {
                colsCombo.Items().Append(winrt::box_value(std::to_wstring(n) + openwsa::i18n::Tr(L" 列")));
                rowsCombo.Items().Append(winrt::box_value(std::to_wstring(n) + openwsa::i18n::Tr(L" 行")));
            }
            colsCombo.SelectedIndex(1);
            rowsCombo.SelectedIndex(1);
            if (outControls)
            {
                outControls->WidgetColsCombo = colsCombo;
                outControls->WidgetRowsCombo = rowsCombo;
                outControls->WidgetGridDescText = gridDescTb;
            }

            auto mulTb = MakeSubtitleText(L"×");
            mulTb.VerticalAlignment(Xaml::VerticalAlignment::Center);
            gridPickers.Children().Append(colsCombo);
            gridPickers.Children().Append(mulTb);
            gridPickers.Children().Append(rowsCombo);

            auto row = MakeSettingRow(nullptr, mid, gridPickers, false,
                                      Xaml::Thickness{ 0, kSmallMargin, 0, kSmallMargin });
            auto gridIcon = MakeFluentIcon(L"\uE80A", kBaseIconSize);
            gridIcon.Margin(Xaml::Thickness{ kMediumMargin, 0, kMediumMargin, 0 });
            Controls::Grid::SetColumn(gridIcon, 0);
            row.Children().Append(gridIcon);
            auto card = MakeCard(row);
            root.Children().Append(card);
            AddSearch(outSearch, L"widget", openwsa::i18n::Tr(L"组件"), openwsa::i18n::Tr(L"默认单位格（列 × 行）"), openwsa::i18n::Tr(L"设置桌面应用框默认列数与行数"), L"grid cols rows size 网格 单位格 列 行 尺寸", L"\uE80A", nullptr, card);
        }

        return WrapScrollPage(root);
    }
}
