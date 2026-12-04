#include "pch.h"
#include "../Common/OpenWsaGuestImage.h"
#include "../Common/OpenWsaI18n.h"
#include "Pages.h"
#include "UiTheme.h"

#include <shellapi.h>

namespace OpenWsaSettings::UI
{
    namespace
    {
        constexpr wchar_t const* kGitHubRepoUrl = L"https://github.com/Chanyouhi/OpenWsa";
        constexpr wchar_t const* kGitHubIssuesUrl = L"https://github.com/Chanyouhi/OpenWsa/issues";

        void OpenUrlInDefaultBrowser(wchar_t const* url)
        {
            if (!url || !*url) return;
            ShellExecuteW(nullptr, L"open", url, nullptr, nullptr, SW_SHOWNORMAL);
        }
    }

    Xaml::UIElement BuildAboutPage(AboutPageControls* outControls, std::vector<SearchEntry>* outSearch)
    {
        Controls::StackPanel root;
        root.Children().Append(MakePageTitleHeader(openwsa::i18n::Tr(L"关于")));

        // 1. 关于 OpenWsa
        {
            Controls::StackPanel mid;
            mid.Spacing(4.0);
            mid.Children().Append(MakeTitleText(L"OpenWsa"));
            mid.Children().Append(MakeSubtitleText(
                openwsa::i18n::Tr(openwsa::guest::IsAndroid17Package() ? L"面向 Windows 的独立开源 Android 运行环境（Android 17 · Linux 6.18 LTS · OpenWsaService / OpenWsaClient / OpenWsaSettings）" : L"面向 Windows 的独立开源 Android 运行环境（Android 15 QPR2 · Linux 6.6 LTS · OpenWsaService / OpenWsaClient / OpenWsaSettings）")));

            Controls::Image brandImg;
            brandImg.Width(44.0);
            brandImg.Height(44.0);
            brandImg.Stretch(Media::Stretch::Uniform);
            brandImg.Margin(Xaml::Thickness{ 16.0, 0, 16.0, 0 });
            brandImg.VerticalAlignment(Xaml::VerticalAlignment::Center);
            if (outControls) outControls->BrandLogoImage = brandImg;

            auto row = MakeSettingRow(nullptr, mid, nullptr, false,
                                      Xaml::Thickness{ 0, kSmallMargin, kSmallMargin, kSmallMargin });
            Controls::Grid::SetColumn(brandImg, 0);
            row.Children().Append(brandImg);
            auto card = MakeCard(row);
            root.Children().Append(card);
            if (outSearch)
            {
                SearchEntry e{};
                e.tabId = L"about";
                e.tabTitle = openwsa::i18n::Tr(L"关于");
                e.title = openwsa::i18n::Tr(L"关于 OpenWsa 与版本信息");
                e.subtitle = openwsa::i18n::Tr(L"查看 OpenWsa 开源运行时版本与包信息");
                e.keywords = ToLowerCopy(L"about version openwsa 关于 版本 版权 android 15 linux");
                e.glyph = L"\uE946";
                e.targetElement = card;
                outSearch->push_back(std::move(e));
            }
        }

        // 2. GitHub 开源仓库 (Star & Source)
        {
            Controls::StackPanel mid;
            mid.Spacing(2.0);
            mid.Children().Append(MakeTitleText(openwsa::i18n::Tr(L"GitHub 开源仓库")));
            mid.Children().Append(MakeSubtitleText(
                openwsa::i18n::Tr(L"喜欢 OpenWsa 吗？欢迎前往 GitHub 点亮 Star 支持项目发展")));

            auto openRepoBtn = MakeWsaButton(openwsa::i18n::Tr(L"前往 GitHub"), kSmallMargin, kSmallMargin);
            SetAutomation(openRepoBtn, openwsa::i18n::Tr(L"打开 OpenWsa GitHub 仓库（Star 与源码）"), L"OpenGitHubRepoButton");
            openRepoBtn.Click([](auto const&, auto const&)
            {
                OpenUrlInDefaultBrowser(kGitHubRepoUrl);
            });

            auto row = MakeSettingRow(nullptr, mid, openRepoBtn, false,
                                      Xaml::Thickness{ 0, kSmallMargin, 0, kSmallMargin });
            auto starIcon = MakeFluentIcon(L"\uE734", kBaseIconSize);
            starIcon.Margin(Xaml::Thickness{ kMediumMargin, 0, kMediumMargin, 0 });
            Controls::Grid::SetColumn(starIcon, 0);
            row.Children().Append(starIcon);
            auto card = MakeCard(row);
            root.Children().Append(card);
            if (outSearch)
            {
                SearchEntry e{};
                e.tabId = L"about";
                e.tabTitle = openwsa::i18n::Tr(L"关于");
                e.title = openwsa::i18n::Tr(L"GitHub 开源仓库");
                e.subtitle = openwsa::i18n::Tr(L"打开 OpenWsa GitHub 仓库（Star 与源码）");
                e.keywords = ToLowerCopy(L"github star repo open source code chanyouhi openwsa 仓库 开源 源码 星标");
                e.glyph = L"\uE734";
                e.targetElement = card;
                outSearch->push_back(std::move(e));
            }
        }

        // 3. 欢迎参与开发与反馈 (Issues & PRs)
        {
            Controls::StackPanel mid;
            mid.Spacing(2.0);
            mid.Children().Append(MakeTitleText(openwsa::i18n::Tr(L"欢迎参与开发与反馈")));
            mid.Children().Append(MakeSubtitleText(
                openwsa::i18n::Tr(L"遇到问题、有功能建议或想提交 PR？欢迎在 GitHub 一起共建 OpenWsa")));

            auto issuesBtn = MakeWsaButton(openwsa::i18n::Tr(L"提交反馈 / PR"), kSmallMargin, kSmallMargin);
            SetAutomation(issuesBtn, openwsa::i18n::Tr(L"提交 Bug 反馈、功能建议或参与开源贡献"), L"OpenGitHubIssuesButton");
            issuesBtn.Click([](auto const&, auto const&)
            {
                OpenUrlInDefaultBrowser(kGitHubIssuesUrl);
            });

            auto row = MakeSettingRow(nullptr, mid, issuesBtn, false,
                                      Xaml::Thickness{ 0, kSmallMargin, 0, kSmallMargin });
            auto codeIcon = MakeFluentIcon(L"\uE943", kBaseIconSize);
            codeIcon.Margin(Xaml::Thickness{ kMediumMargin, 0, kMediumMargin, 0 });
            Controls::Grid::SetColumn(codeIcon, 0);
            row.Children().Append(codeIcon);
            auto card = MakeCard(row);
            root.Children().Append(card);
            if (outSearch)
            {
                SearchEntry e{};
                e.tabId = L"about";
                e.tabTitle = openwsa::i18n::Tr(L"关于");
                e.title = openwsa::i18n::Tr(L"欢迎参与开发与反馈");
                e.subtitle = openwsa::i18n::Tr(L"提交 Bug 反馈、功能建议或参与开源贡献");
                e.keywords = ToLowerCopy(L"github issues pr contribute feedback bug dev 反馈 贡献 开发 问题 建议");
                e.glyph = L"\uE943";
                e.targetElement = card;
                outSearch->push_back(std::move(e));
            }
        }

        // 4. 版权与版本信息
        {
            auto copyTb = MakeSubtitleText(openwsa::i18n::Tr(L"OpenWsa 开源项目 · 独立自研宿主栈"));
            copyTb.Margin(Xaml::Thickness{ 0, kMediumMargin, 0, kSmallMargin });
            root.Children().Append(copyTb);

            std::wstring verText = openwsa::guest::IsAndroid17Package() ? L"OpenWsa (Android 17 · WinUI 3 · Apache-2.0)" : L"OpenWsa v2.3.0 (Android 15 QPR2 API 35 · WinUI 3 · Apache-2.0)";
            try
            {
                auto ver = winrt::Windows::ApplicationModel::Package::Current().Id().Version();
                verText = L"OpenWsa v2.3.0 (Package " + std::to_wstring(ver.Major) + L"." + std::to_wstring(ver.Minor) +
                          L"." + std::to_wstring(ver.Build) + L"." + std::to_wstring(ver.Revision) +
                          L" · Apache-2.0)";
            }
            catch (...) {}
            root.Children().Append(MakeSubtitleText(winrt::hstring{ verText }));
            root.Children().Append(MakeSubtitleText(kGitHubRepoUrl));
        }

        return WrapScrollPage(root);
    }
}
