// SPDX-License-Identifier: GPL-3.0-only
using System.Globalization;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Automation;
using Microsoft.UI.Xaml.Automation.Peers;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Shapes;

namespace VnUpscaler.WinUI;

public sealed partial class MainWindow
{
    // Match the engine's persistent effect IDs.
    private static readonly (int Id, string Name)[] PictureEffects =
        [(12, "Anime4K"), (0, "CuNNy"), (9, "RAVU Lite"), (11, "Pixel Coverage")];
    private const string PrivacySettings = "ms-settings:privacy-graphicsCaptureProgrammatic";
    private const string ObsDisplayCaptureGuide = "https://obsproject.com/kb/display-capture-sources";
    private string? _pendingAnchor;
    private bool CanEdit => _ready && !_working;
    private string[] Choices(string family, int count) => Enumerable.Range(0, count).Select(index => T($"{family}.{index}")).ToArray();

    // One state drives the home hero, the primary action and the title bar indicator.
    private string HeroState()
    {
        if (_host is null) return _working || _recoveryPending || !_connectAttempted ? "connecting" : "unavailable";
        if (!_ready) return "connecting";
        if (_requestingCapture || _runtime.State == "permission") return "permission";
        return _runtime.State is "countdown" or "starting" or "active" ? _runtime.State : "idle";
    }

    private FrameworkElement BuildHome()
    {
        var page = Page(null);
        page.Children.Add(BuildHero());
        page.Children.Add(GroupHeader("home.options"));
        page.Children.Add(Group(QualityRow(), PictureSizeRow()));
        page.Children.Add(GroupHeader("home.more"));
        page.Children.Add(Tiles(
            LinkCard("\uE722", "link.screenshots.title", "link.screenshots.body", "\uE8A7", "link.screenshots", OpenScreenshots),
            LinkCard("\uE714", "link.obs.title", "link.obs.body", "\uE76C", "link.obs", () => { OpenHelp("obs"); return Task.CompletedTask; }),
            LinkCard("\uEC7A", "link.help.title", "link.help.body", "\uE76C", "link.help", () => { OpenHelp("troubleshooting"); return Task.CompletedTask; })));
        return page;
    }

    private Border BuildHero()
    {
        var badge = new Ellipse { Width = 64, Height = 64 };
        var ring = new ProgressRing { Width = 64, Height = 64, Minimum = 0, Maximum = 100, IsActive = false };
        var glyph = new FontIcon { FontSize = 26, HorizontalAlignment = HorizontalAlignment.Center, VerticalAlignment = VerticalAlignment.Center };
        var count = new TextBlock { FontSize = 24, FontWeight = Microsoft.UI.Text.FontWeights.SemiBold,
            HorizontalAlignment = HorizontalAlignment.Center, VerticalAlignment = VerticalAlignment.Center };
        var visual = new Grid { Width = 64, Height = 64, VerticalAlignment = VerticalAlignment.Top, Children = { badge, ring, glyph, count } };
        AutomationProperties.SetAccessibilityView(visual, AccessibilityView.Raw);

        var title = Text("", "SubtitleTextBlockStyle");
        AutomationProperties.SetHeadingLevel(title, AutomationHeadingLevel.Level1);
        AutomationProperties.SetAutomationId(title, "hero.title");
        AutomationProperties.SetLiveSetting(title, AutomationLiveSetting.Polite);
        var body = Text("", "SecondaryLabelStyle");
        AutomationProperties.SetAutomationId(body, "hero.body");
        var detailIcon = new FontIcon { Glyph = "\uE946", FontSize = 12, Margin = new Thickness(0, 2, 8, 0),
            VerticalAlignment = VerticalAlignment.Top, Style = Resource<Style>("SecondaryGlyphStyle") };
        AutomationProperties.SetAccessibilityView(detailIcon, AccessibilityView.Raw);
        var detailText = Text("", "CaptionSecondaryStyle");
        AutomationProperties.SetAutomationId(detailText, "hero.detail");
        AutomationProperties.SetLiveSetting(detailText, AutomationLiveSetting.Polite);
        var detail = new Grid { Margin = new Thickness(0, 6, 0, 0) };
        detail.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
        detail.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
        Grid.SetColumn(detailText, 1);
        detail.Children.Add(detailIcon);
        detail.Children.Add(detailText);
        var texts = Stack(4, title, body, detail);
        texts.VerticalAlignment = VerticalAlignment.Center;

        const double launchButtonWidth = 184;
        const double actionSpacing = 8;
        var primaryIcon = new FontIcon { FontSize = 16 };
        var primaryText = new TextBlock { VerticalAlignment = VerticalAlignment.Center };

        Button LaunchButton(FontIcon icon, TextBlock label) => new()
        {
            Style = Resource<Style>("AccentButtonStyle"),
            Content = new StackPanel { Orientation = Orientation.Horizontal, Spacing = 10, Children = { icon, label } },
            Width = launchButtonWidth, MinHeight = 40, Padding = new Thickness(16, 8, 16, 8),
            HorizontalAlignment = HorizontalAlignment.Left, HorizontalContentAlignment = HorizontalAlignment.Center
        };

        var primary = LaunchButton(primaryIcon, primaryText);
        AutomationProperties.SetAutomationId(primary, "scale.toggle");
        primary.Click += async (_, _) =>
        {
            switch (HeroState())
            {
                case "unavailable": await ConnectAsync(); break;
                case "idle": await Perform("start", windowed: true); break;
                case "countdown" or "starting" or "active": await Perform("stop"); break;
            }
        };

        var fullscreen = LaunchButton(new FontIcon { Glyph = "\uE740", FontSize = 16 },
            new TextBlock { Text = T("action.startFull"), VerticalAlignment = VerticalAlignment.Center });
        Identify(fullscreen, "scale.fullscreen", T("action.startFull"));
        fullscreen.Click += async (_, _) => { if (HeroState() == "idle") await Perform("start", windowed: false); };

        var compare = IconButton("\uE8AB", "action.compareShort", "effect.compare", () => Perform("compare"));
        compare.MinHeight = 40;
        ToolTipService.SetToolTip(compare, T("action.compare"));
        AutomationProperties.SetHelpText(compare, T("action.compare"));
        var actions = new StackPanel { Orientation = Orientation.Horizontal, Spacing = actionSpacing,
            VerticalAlignment = VerticalAlignment.Center, HorizontalAlignment = HorizontalAlignment.Left,
            Children = { primary, fullscreen, compare } };

        var layout = new Grid { ColumnSpacing = 20 };
        layout.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
        layout.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
        layout.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
        layout.RowDefinitions.Add(new RowDefinition { Height = GridLength.Auto });
        layout.RowDefinitions.Add(new RowDefinition { Height = GridLength.Auto });
        Grid.SetColumn(texts, 1);
        Grid.SetColumn(actions, 2);
        layout.Children.Add(visual);
        layout.Children.Add(texts);
        layout.Children.Add(actions);
        // Actions sit beside the text only while the text keeps a comfortable reading width.
        void Relayout()
        {
            if (layout.ActualWidth <= 0 || actions.ActualWidth <= 0) return;
            var orientation = layout.ActualWidth < launchButtonWidth * 2 + actionSpacing ? Orientation.Vertical : Orientation.Horizontal;
            if (actions.Orientation != orientation) actions.Orientation = orientation;
            var narrow = layout.ActualWidth - visual.Width - 2 * layout.ColumnSpacing - actions.ActualWidth < 300;
            if (Grid.GetRow(actions) == (narrow ? 1 : 0) && Grid.GetColumn(actions) == (narrow ? 0 : 2)) return;
            Grid.SetRow(actions, narrow ? 1 : 0);
            Grid.SetColumn(actions, narrow ? 0 : 2);
            Grid.SetColumnSpan(actions, narrow ? 3 : 1);
            actions.Margin = narrow ? new Thickness(0, 18, 0, 0) : new Thickness(0);
        }
        layout.SizeChanged += (_, _) => Relayout();
        actions.SizeChanged += (_, _) => Relayout();

        _bindings.Add(() =>
        {
            var state = HeroState();
            var (badgeStyle, glyphStyle, symbol) = state switch
            {
                "unavailable" => ("BadgeCautionStyle", "GlyphCautionStyle", "\uE7BA"),
                "permission" => ("BadgeNeutralStyle", "GlyphNeutralStyle", "\uE72E"),
                "connecting" => ("BadgeNeutralStyle", "GlyphNeutralStyle", ""),
                "countdown" => ("BadgeAccentSoftStyle", "GlyphAccentStyle", ""),
                "active" => ("BadgeAccentStyle", "GlyphOnAccentStyle", "\uE740"),
                _ => ("BadgeAccentSoftStyle", "GlyphAccentStyle", "\uE740")
            };
            badge.Style = Resource<Style>(badgeStyle);
            glyph.Style = Resource<Style>(glyphStyle);
            glyph.Glyph = symbol;
            glyph.Visibility = symbol.Length > 0 ? Visibility.Visible : Visibility.Collapsed;
            var spinning = state is "connecting" or "starting";
            ring.IsIndeterminate = spinning;
            ring.IsActive = spinning || state == "countdown";
            ring.Visibility = ring.IsActive ? Visibility.Visible : Visibility.Collapsed;
            count.Visibility = state == "countdown" ? Visibility.Visible : Visibility.Collapsed;

            var game = _snapshot.Windows.FirstOrDefault(window => window.Id == _snapshot.Selected)?.Title;
            var status = _runtime.Status;
            title.Text = T($"hero.{state}.title");
            body.Text = state switch
            {
                "unavailable" => T(_noticeKey is "status.changedVolumes" or "status.unsupportedWindows" or "status.unknownVolumeIsolation"
                    ? _noticeKey : "hero.unavailable.body"),
                "connecting" => "",
                "idle" => T("hero.idle.body"),
                "permission" => T("status.capturePending"),
                "starting" => status,
                "active" => string.IsNullOrWhiteSpace(game) ? status : game,
                _ => body.Text
            };
            var note = state switch
            {
                "idle" when status != _readyStatus => status,
                "active" when !string.IsNullOrWhiteSpace(game) => status,
                _ => ""
            };
            detailText.Text = note;
            detail.Visibility = string.IsNullOrWhiteSpace(note) ? Visibility.Collapsed : Visibility.Visible;
            body.Visibility = string.IsNullOrWhiteSpace(body.Text) ? Visibility.Collapsed : Visibility.Visible;

            var (label, icon, accent) = state switch
            {
                "unavailable" => ("action.retry", "\uE72C", true),
                "countdown" => ("action.cancel", "\uE711", false),
                "starting" or "active" => (_runtime.Publishing ? "stream.stop" : "action.stop", "\uE71A", false),
                _ => ("action.startWindow", "\uE737", true)
            };
            primaryText.Text = T(label);
            primaryIcon.Glyph = icon;
            AutomationProperties.SetName(primary, T(label));
            primary.Style = Resource<Style>(accent ? "AccentButtonStyle" : "DefaultButtonStyle");
            primary.IsEnabled = state switch
            {
                "unavailable" => !_working,
                "idle" => !_working && !_requestingCapture,
                "countdown" or "starting" or "active" => !_working,
                _ => false
            };
            fullscreen.Visibility = state == "idle" ? Visibility.Visible : Visibility.Collapsed;
            fullscreen.IsEnabled = state == "idle" && primary.IsEnabled;
            compare.Visibility = state == "active" ? Visibility.Visible : Visibility.Collapsed;
            compare.IsEnabled = CanEdit;
        });
        _countdownBindings.Add(() =>
        {
            if (HeroState() != "countdown") return;
            var seconds = CountdownSeconds();
            ring.Value = CountdownFraction() * 100;
            var text = seconds.ToString(CultureInfo.CurrentCulture);
            if (count.Text != text) count.Text = text;
            var line = Format("hero.countdown.body", seconds);
            if (body.Text != line) body.Text = line;
            body.Visibility = Visibility.Visible;
        });

        return new Border { Style = Resource<Style>("HeroCardStyle"), Child = layout };
    }

    private Border QualityRow() => SettingRow("\uEABC", "effect.title",
        () => _ready ? T($"effect.detail.{_snapshot.Settings.Effect}") : "",
        Choice("effect.title", "effect.select", "effect",
            () => PictureEffects.Select(effect => effect.Name).ToArray(),
            () => Array.FindIndex(PictureEffects, effect => effect.Id == _snapshot.Settings.Effect),
            valueForIndex: index => PictureEffects[index].Id));

    private Border PictureSizeRow() => SettingRow("\uE9E3", "size.title", () => T("size.description"),
        Choice("size.title", "size.select", "windowed", () => Choices("size", 2), () => _snapshot.Settings.Windowed ? 1 : 0,
            valueForIndex: index => index == 1));

    private FrameworkElement BuildSettings()
    {
        var page = Page("settings.title");
        page.Children.Add(GroupHeader("settings.upscaling", "settings.upscaling.description"));
        page.Children.Add(Group(QualityCard(), PictureSizeRow()));

        page.Children.Add(GroupHeader("settings.performance"));
        var partial = Toggle("partial.title", "partial.toggle", "partial", () => _snapshot.Settings.Partial, () => _snapshot.Settings.CanPartial);
        page.Children.Add(Group(
            SettingRow("\uE950", "gpu.title", () => T("gpu.description"),
                Choice("gpu.title", "gpu.select", "gpuDevice",
                    () => [T("gpu.0"), .. _snapshot.GpuAdapters.Select(adapter => adapter.Name)],
                    () => _snapshot.Settings.GpuSelection,
                    index => index == 0 ? "" : _snapshot.GpuAdapters[index - 1].Id)),
            SettingRow("\uEC4A", "rate.title", () => T("rate.description"),
                Choice("rate.title", "rate.select", "rate",
                    () => _snapshot.Rates.Select(value => value == 0 ? T("rate.unlimited") : $"{value} FPS").ToArray(),
                    () => _snapshot.Settings.Rate)),
            SettingRow("\uE8BE", "partial.title",
                () => _snapshot.Settings.CanPartial || !_ready ? T("partial.description") : T("partial.unavailable"), partial)));

        page.Children.Add(GroupHeader("settings.appearance"));
        string[] themes = ["system", "light", "dark"];
        var theme = PreferenceChoice("theme.title", "theme.select", themes.Select(value => T("theme." + value)).ToArray(),
            Array.IndexOf(themes, _preferences.Theme));
        theme.SelectionChanged += (_, _) =>
        {
            if (_applying || theme.SelectedIndex < 0) return;
            _preferences = _preferences with { Theme = themes[theme.SelectedIndex] };
            SetTheme();
            if (!_preferences.Save()) ShowNotice("status.cannotSave");
        };
        var languages = Strings.Languages;
        var language = PreferenceChoice("language.title", "language.select",
            languages.Select(option => option.Name ?? T("language.system")).ToArray(),
            Array.FindIndex(languages, option => option.Code == _preferences.Language));
        language.SelectionChanged += async (_, _) =>
        {
            if (_applying || language.SelectedIndex < 0) return;
            _preferences = _preferences with { Language = languages[language.SelectedIndex].Code };
            var saved = _preferences.Save();
            _strings = new Strings(_preferences.Language);
            LocalizeNavigation();
            BuildPage();
            await SendAsync(new { op = "language", value = _strings.Language });
            if (_runtime.State == "idle") _readyStatus = _runtime.Status;
            if (!saved) ShowNotice("status.cannotSave");
            RefreshView();
        };
        page.Children.Add(Group(
            SettingRow("\uE793", "theme.title", null, theme),
            SettingRow("\uF2B7", "language.title", null, language)));
        return page;
    }

    // All four models stay visible with when-to-use guidance, so the choice needs no dropdown.
    private Border QualityCard()
    {
        var header = Heading("\uEABC", "effect.title", () => T("settings.quality.description"));
        header.Margin = new Thickness(16, 12, 16, 12);
        var options = new RadioButtons { Margin = new Thickness(56, 6, 16, 10) };
        Identify(options, "effect.options", T("effect.title"));
        foreach (var (id, name) in PictureEffects)
        {
            var option = new RadioButton
            {
                Content = Stack(1, Text(name, "BodyTextBlockStyle"), Text(T($"effect.detail.{id}"), "CaptionSecondaryStyle")),
                Margin = new Thickness(0, 1, 0, 1)
            };
            Identify(option, $"effect.option.{id}", name);
            AutomationProperties.SetHelpText(option, T($"effect.detail.{id}"));
            options.Items.Add(option);
        }
        _bindings.Add(() =>
        {
            options.SelectedIndex = _ready ? Array.FindIndex(PictureEffects, effect => effect.Id == _snapshot.Settings.Effect) : -1;
            options.IsEnabled = CanEdit;
        });
        options.SelectionChanged += async (_, _) =>
        {
            if (!_applying && options.SelectedIndex >= 0) await Edit("effect", PictureEffects[options.SelectedIndex].Id);
        };
        var divider = new Border { Style = Resource<Style>("DividerStyle") };
        return new Border
        {
            Style = Resource<Style>("SettingsCardStyle"), Padding = new Thickness(0),
            Child = Stack(0, header, divider, options)
        };
    }

    private FrameworkElement BuildHelp()
    {
        var page = Page("help.title");
        var anchors = new Dictionary<string, FrameworkElement>();

        var obsHeader = GroupHeader("stream.obs");
        anchors["obs"] = obsHeader;
        page.Children.Add(obsHeader);
        var steps = Stack(14, Text(T("help.obs.intro"), "BodyTextBlockStyle"));
        var number = 0;
        foreach (var topic in new[] { "capture", "crop", "hotkeys" })
        {
            var badge = new Border { Style = Resource<Style>("StepBadgeStyle"), VerticalAlignment = VerticalAlignment.Top,
                Child = new TextBlock { Text = (++number).ToString(CultureInfo.CurrentCulture), Style = Resource<Style>("StepNumberStyle") } };
            AutomationProperties.SetAccessibilityView(badge, AccessibilityView.Raw);
            var heading = Text(T($"stream.obs.{topic}.title"), "BodyStrongTextBlockStyle");
            AutomationProperties.SetHeadingLevel(heading, AutomationHeadingLevel.Level3);
            var step = new Grid { ColumnSpacing = 14 };
            step.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
            step.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
            var text = Stack(2, heading, Text(T($"stream.obs.{topic}.body"), "SecondaryLabelStyle"));
            Grid.SetColumn(text, 1);
            step.Children.Add(badge);
            step.Children.Add(text);
            steps.Children.Add(step);
        }
        var note = new Grid { ColumnSpacing = 10, Margin = new Thickness(0, 2, 0, 0) };
        note.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
        note.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
        var noteIcon = new FontIcon { Glyph = "\uE946", FontSize = 14, VerticalAlignment = VerticalAlignment.Top, Margin = new Thickness(5, 2, 5, 0),
            Style = Resource<Style>("SecondaryGlyphStyle") };
        AutomationProperties.SetAccessibilityView(noteIcon, AccessibilityView.Raw);
        var noteText = Text(T("stream.obs.switching"), "CaptionSecondaryStyle");
        Grid.SetColumn(noteText, 1);
        note.Children.Add(noteIcon);
        note.Children.Add(noteText);
        steps.Children.Add(note);
        var guide = new HyperlinkButton
        {
            Content = new StackPanel { Orientation = Orientation.Horizontal, Spacing = 8, Children =
                { new TextBlock { Text = T("help.obs.link") }, new FontIcon { Glyph = "\uE8A7", FontSize = 12 } } },
            Margin = new Thickness(-11, -6, 0, -6)
        };
        Identify(guide, "help.obs.link", T("help.obs.link"));
        guide.Click += async (_, _) => await OpenUri(ObsDisplayCaptureGuide);
        steps.Children.Add(guide);
        page.Children.Add(new Border { Style = Resource<Style>("SettingsCardStyle"), Padding = new Thickness(20, 16, 20, 16), Child = steps });

        page.Children.Add(GroupHeader("settings.captures"));
        page.Children.Add(SettingRow("\uE722", "help.screenshots.title", () => T("help.screenshots.body"),
            IconButton("\uE838", "action.openFolder", "settings.screenshots", OpenScreenshots)));

        var shortcutHeader = GroupHeader("settings.shortcuts");
        var shortcutRows = new List<FrameworkElement>();
        foreach (var (key, shortcutKey, available) in new (string, Func<int>, Func<bool>)[]
        {
            ("windowed", () => _runtime.WindowedShortcutKey, () => _runtime.WindowedShortcut),
            ("fullscreen", () => _runtime.FullscreenShortcutKey, () => _runtime.FullscreenShortcut),
            ("compare", () => 0x77, () => _runtime.ComparisonShortcut)
        })
        {
            var keys = new StackPanel { Orientation = Orientation.Horizontal, Spacing = 4 };
            var row = SettingRow("\uE765", "shortcut." + key, null, keys);
            string current = "";
            _bindings.Add(() =>
            {
                var registered = available();
                row.Visibility = registered ? Visibility.Visible : Visibility.Collapsed;
                var gesture = $"F{shortcutKey() - 0x6f}";
                if (!registered || gesture == current) return;
                current = gesture;
                keys.Children.Clear();
                foreach (var cap in new[] { "Alt", "Shift", gesture }) keys.Children.Add(Keycap(cap));
                AutomationProperties.SetName(keys, $"Alt + Shift + {gesture}");
            });
            shortcutRows.Add(row);
        }
        var shortcutGroup = Group([.. shortcutRows]);
        _bindings.Add(() =>
        {
            var any = _runtime.WindowedShortcut || _runtime.FullscreenShortcut || _runtime.ComparisonShortcut;
            shortcutHeader.Visibility = shortcutGroup.Visibility = any ? Visibility.Visible : Visibility.Collapsed;
        });
        page.Children.Add(shortcutHeader);
        page.Children.Add(shortcutGroup);

        var troubleshooting = GroupHeader("settings.support");
        anchors["troubleshooting"] = troubleshooting;
        page.Children.Add(troubleshooting);
        page.Children.Add(Group(
            Question("\uE916", "fix.countdown"),
            Question("\uE72E", "fix.permission", IconButton("\uE8A7", "action.privacy", "fix.permission.open", () => OpenUri(PrivacySettings))),
            Question("\uEC4A", "fix.slow", IconButton("\uE713", "action.openSettings", "fix.slow.open", () => { Open("settings"); return Task.CompletedTask; })),
            Question("\uE8E9", "fix.text"),
            Question("\uF0E2", "fix.pixel"),
            SettingRow("\uE8A5", "help.log.title", () => T("help.log.body"),
                IconButton("\uE8A7", "settings.logs", "settings.logs", () => { OpenLog(); return Task.CompletedTask; }))));

        var version = Text(Format("help.version", AppVersion()), "CaptionSecondaryStyle");
        version.Margin = new Thickness(1, 24, 0, 0);
        AutomationProperties.SetAutomationId(version, "help.version");
        page.Children.Add(version);

        if (_pendingAnchor is { } anchor && anchors.TryGetValue(anchor, out var target))
        {
            _pendingAnchor = null;
            target.Loaded += (_, _) => DispatcherQueue.TryEnqueue(() =>
                target.StartBringIntoView(new BringIntoViewOptions { VerticalAlignmentRatio = 0, AnimationDesired = false,
                    VerticalOffset = -12 }));
        }
        return page;
    }

    private void OpenHelp(string anchor)
    {
        _pendingAnchor = anchor;
        if (_page == "help") { _page = ""; }
        Open("help");
    }

    private Expander Question(string glyph, string key, FrameworkElement? action = null)
    {
        var header = new Grid { ColumnSpacing = 0, MinHeight = 44 };
        header.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
        header.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
        var icon = Glyph(glyph);
        var question = Text(T(key + ".q"), "BodyTextBlockStyle");
        question.VerticalAlignment = VerticalAlignment.Center;
        Grid.SetColumn(question, 1);
        header.Children.Add(icon);
        header.Children.Add(question);
        var answer = Stack(12, Text(T(key + ".a"), "SecondaryLabelStyle"));
        if (action is not null)
        {
            action.HorizontalAlignment = HorizontalAlignment.Left;
            answer.Children.Add(action);
        }
        answer.Margin = new Thickness(42, 0, 0, 0);
        var expander = new Expander
        {
            Header = header, Content = answer, IsExpanded = false,
            HorizontalAlignment = HorizontalAlignment.Stretch, HorizontalContentAlignment = HorizontalAlignment.Stretch
        };
        Identify(expander, key, T(key + ".q"));
        return expander;
    }

    private static Border Keycap(string key) => new()
    {
        Style = Resource<Style>("KeycapStyle"),
        Child = new TextBlock { Text = key, Style = Resource<Style>("CaptionTextBlockStyle"), FontWeight = Microsoft.UI.Text.FontWeights.SemiBold,
            HorizontalAlignment = HorizontalAlignment.Center }
    };

    private StackPanel Page(string? titleKey)
    {
        var panel = new StackPanel { MaxWidth = 1000, HorizontalAlignment = HorizontalAlignment.Stretch };
        if (titleKey is not null)
        {
            var title = Text(T(titleKey), "PageTitleStyle");
            AutomationProperties.SetHeadingLevel(title, AutomationHeadingLevel.Level1);
            Identify(title, "page." + _page, T(titleKey));
            title.Margin = new Thickness(0, 0, 0, 2);
            panel.Children.Add(title);
        }
        panel.Children.Add(NoticeBar(titleKey is null));
        ApplyPageMargins(panel, PageScroll.ActualWidth);
        return panel;
    }

    // Like Windows Settings, the content column is left-aligned and stops growing at 1000 px.
    private static void ApplyPageMargins(FrameworkElement page, double width)
    {
        if (width <= 0) width = 900;
        var margin = width < 640 ? new Thickness(16, 14, 16, 28) : new Thickness(36, 22, 36, 36);
        page.Margin = margin;
        page.HorizontalAlignment = HorizontalAlignment.Left;
        page.Width = Math.Clamp(width - margin.Left - margin.Right, 0, page.MaxWidth);
    }

    private InfoBar NoticeBar(bool home)
    {
        var bar = new InfoBar { IsClosable = true, IsOpen = false };
        AutomationProperties.SetAutomationId(bar, "notice");
        var privacy = IconButton("\uE8A7", "action.privacy", "notice.privacy", () => OpenUri(PrivacySettings));
        bar.CloseButtonClick += (_, _) => { _noticeKey = null; RefreshView(); };
        _bindings.Add(() =>
        {
            // The home hero already explains a stopped engine.
            var key = _noticeKey;
            var show = key is not null && !(home && HeroState() == "unavailable");
            if (show)
            {
                bar.Severity = key switch
                {
                    "status.failed" or "status.changedVolumes" or "status.unsupportedWindows" or "status.unknownVolumeIsolation" => InfoBarSeverity.Error,
                    "status.screenshotsUnavailable" or "status.logUnavailable" => InfoBarSeverity.Informational,
                    _ => InfoBarSeverity.Warning
                };
                bar.Message = T(key!);
                bar.ActionButton = key == "status.capturePermission" ? privacy : null;
            }
            bar.IsOpen = show;
            bar.Margin = show ? new Thickness(0, 12, 0, 4) : new Thickness(0);
        });
        return bar;
    }

    private FrameworkElement GroupHeader(string key, string? descriptionKey = null)
    {
        var header = Text(T(key), "GroupHeaderStyle");
        AutomationProperties.SetHeadingLevel(header, AutomationHeadingLevel.Level2);
        AutomationProperties.SetAutomationId(header, "group." + key);
        if (descriptionKey is null) return header;
        // The caption sits tight under its header and takes over the group spacing.
        var block = Stack(2, header, Text(T(descriptionKey), "CaptionSecondaryStyle"));
        block.Margin = header.Margin;
        header.Margin = new Thickness(0);
        return block;
    }

    private static StackPanel Group(params FrameworkElement[] rows) => Stack(4, rows);

    // Up to three link cards side by side, stacked as rows on narrow windows.
    private static Grid Tiles(params Button[] cards)
    {
        var grid = new Grid { ColumnSpacing = 4, RowSpacing = 4 };
        foreach (var card in cards) grid.Children.Add(card);
        var columns = -1;
        grid.SizeChanged += (_, args) =>
        {
            var next = args.NewSize.Width >= 720 ? cards.Length : 1;
            if (next == columns) return;
            columns = next;
            grid.ColumnDefinitions.Clear();
            grid.RowDefinitions.Clear();
            for (var i = 0; i < columns; i++) grid.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
            for (var i = 0; i < (cards.Length + columns - 1) / columns; i++) grid.RowDefinitions.Add(new RowDefinition { Height = GridLength.Auto });
            for (var i = 0; i < cards.Length; i++)
            {
                Grid.SetColumn(cards[i], i % columns);
                Grid.SetRow(cards[i], i / columns);
            }
        };
        return grid;
    }

    private Button LinkCard(string glyph, string title, string body, string trailing, string id, Func<Task> action)
    {
        var layout = new Grid();
        layout.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
        layout.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
        layout.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
        var text = Stack(1, Text(T(title), "BodyTextBlockStyle"), Text(T(body), "CaptionSecondaryStyle"));
        text.VerticalAlignment = VerticalAlignment.Center;
        Grid.SetColumn(text, 1);
        var arrow = new FontIcon { Glyph = trailing, FontSize = 12, Margin = new Thickness(14, 0, 2, 0), VerticalAlignment = VerticalAlignment.Center,
            Style = Resource<Style>("SecondaryGlyphStyle") };
        AutomationProperties.SetAccessibilityView(arrow, AccessibilityView.Raw);
        Grid.SetColumn(arrow, 2);
        layout.Children.Add(Glyph(glyph));
        layout.Children.Add(text);
        layout.Children.Add(arrow);
        var card = new Button { Style = Resource<Style>("CardButtonStyle"), Content = layout };
        Identify(card, id, T(title));
        AutomationProperties.SetHelpText(card, T(body));
        card.Click += async (_, _) => await action();
        return card;
    }

    private static FontIcon Glyph(string glyph)
    {
        var icon = new FontIcon { Glyph = glyph, FontSize = 20, Margin = new Thickness(2, 0, 20, 0),
            HorizontalAlignment = HorizontalAlignment.Center, VerticalAlignment = VerticalAlignment.Center, IsHitTestVisible = false };
        AutomationProperties.SetAccessibilityView(icon, AccessibilityView.Raw);
        return icon;
    }

    private Grid Heading(string glyph, string title, Func<string>? description)
    {
        var grid = new Grid();
        grid.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
        grid.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
        grid.Children.Add(Glyph(glyph));
        var heading = Stack(1, Text(T(title), "BodyTextBlockStyle"));
        heading.VerticalAlignment = VerticalAlignment.Center;
        if (description is not null)
        {
            var detail = Text("", "CaptionSecondaryStyle");
            heading.Children.Add(detail);
            _bindings.Add(() =>
            {
                var text = description();
                detail.Text = text;
                detail.Visibility = string.IsNullOrEmpty(text) ? Visibility.Collapsed : Visibility.Visible;
            });
        }
        Grid.SetColumn(heading, 1);
        grid.Children.Add(heading);
        return grid;
    }

    // A Windows Settings style row: icon, title and description, with its control on the right.
    private Border SettingRow(string glyph, string title, Func<string>? description, FrameworkElement control)
    {
        var layout = Heading(glyph, title, description);
        layout.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
        layout.RowDefinitions.Add(new RowDefinition { Height = GridLength.Auto });
        layout.RowDefinitions.Add(new RowDefinition { Height = GridLength.Auto });
        Grid.SetColumn(control, 2);
        control.VerticalAlignment = VerticalAlignment.Center;
        control.HorizontalAlignment = HorizontalAlignment.Right;
        layout.Children.Add(control);
        layout.SizeChanged += (_, args) =>
        {
            var narrow = args.NewSize.Width < 460;
            Grid.SetColumn(control, narrow ? 1 : 2);
            Grid.SetRow(control, narrow ? 1 : 0);
            control.HorizontalAlignment = narrow ? HorizontalAlignment.Left : HorizontalAlignment.Right;
            control.Margin = narrow ? new Thickness(0, 10, 0, 2) : new Thickness(16, 0, 0, 0);
        };
        return new Border { Style = Resource<Style>("SettingsCardStyle"), Child = layout };
    }

    private ComboBox Choice(string label, string id, string field, Func<string[]> values, Func<int> index,
        Func<int, object>? valueForIndex = null)
    {
        var combo = new ComboBox { MinWidth = 200, HorizontalContentAlignment = HorizontalAlignment.Stretch };
        Identify(combo, id, T(label));
        string[] previous = [];
        _bindings.Add(() =>
        {
            var items = values();
            if (!items.SequenceEqual(previous))
            {
                previous = items;
                combo.ItemsSource = items;
            }
            var next = _ready ? index() : -1;
            combo.SelectedIndex = next >= 0 && next < items.Length ? next : -1;
            combo.IsEnabled = CanEdit && items.Length > 0;
        });
        combo.SelectionChanged += async (_, _) =>
        {
            if (!_applying && combo.SelectedIndex >= 0)
                await Edit(field, valueForIndex?.Invoke(combo.SelectedIndex) ?? combo.SelectedIndex);
        };
        return combo;
    }

    private ComboBox PreferenceChoice(string label, string id, string[] options, int selected)
    {
        var combo = new ComboBox { ItemsSource = options, SelectedIndex = Math.Max(0, selected), MinWidth = 200 };
        Identify(combo, id, T(label));
        _bindings.Add(() => combo.IsEnabled = !_working);
        return combo;
    }

    private ToggleSwitch Toggle(string label, string id, string field, Func<bool> selected, Func<bool> enabled)
    {
        var toggle = new ToggleSwitch { OnContent = "", OffContent = "", MinWidth = 0 };
        Identify(toggle, id, T(label));
        _bindings.Add(() =>
        {
            toggle.IsOn = selected();
            toggle.IsEnabled = CanEdit && enabled();
        });
        toggle.Toggled += async (_, _) => { if (!_applying) await Edit(field, toggle.IsOn); };
        return toggle;
    }

    private Button IconButton(string glyph, string label, string id, Func<Task> action)
    {
        var button = new Button
        {
            Content = new StackPanel { Orientation = Orientation.Horizontal, Spacing = 8, Children =
                { new FontIcon { Glyph = glyph, FontSize = 14 }, new TextBlock { Text = T(label) } } },
            MinWidth = 120
        };
        Identify(button, id, T(label));
        button.Click += async (_, _) => await action();
        return button;
    }

    private static StackPanel Stack(double spacing, params UIElement[] children)
    {
        var layout = new StackPanel { Spacing = spacing };
        foreach (var child in children) layout.Children.Add(child);
        return layout;
    }

    private static TextBlock Text(string text, string style) => new() { Text = text, TextWrapping = TextWrapping.Wrap, Style = Resource<Style>(style) };

    private static TResource Resource<TResource>(string key) => (TResource)Application.Current.Resources[key];

    private static void Identify(DependencyObject control, string id, string name)
    {
        AutomationProperties.SetAutomationId(control, id);
        AutomationProperties.SetName(control, name);
    }
}
