// SPDX-License-Identifier: GPL-3.0-only
using System.ComponentModel;
using System.Diagnostics;
using System.Globalization;
using System.Runtime.InteropServices;
using System.Text.Json;
using Microsoft.UI;
using Microsoft.UI.Windowing;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Automation;
using Microsoft.UI.Xaml.Automation.Peers;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Media;
using Microsoft.Win32;
using Windows.UI.ViewManagement;
using Windows.Graphics;
using WinRT.Interop;

namespace VnUpscaler.WinUI;

public sealed partial class MainWindow : Window
{
    private static readonly TimeSpan CountdownLength = TimeSpan.FromSeconds(3);
    private readonly List<Action> _bindings = [];
    private readonly List<Action> _countdownBindings = [];
    private readonly Microsoft.UI.Dispatching.DispatcherQueueTimer _statusTimer;
    private readonly Microsoft.UI.Dispatching.DispatcherQueueTimer _countdownTimer;
    private readonly SubclassProcedure _statusSubclass;
    private readonly uint _runtimeChangedMessage;
    private readonly bool _subclassInstalled;
    private readonly TrayIcon? _tray;
    private readonly UISettings _systemColors = new();
    private readonly nint _hwnd;
    private readonly TaskbarProgress _taskbar;
    private Preferences _preferences = Preferences.Load();
    private Strings _strings;
    private HostSession? _host;
    private Task _hostShutdown = Task.CompletedTask;
    private HostReply _snapshot = new();
    private HostRuntime _runtime = new();
    private string _page = "home";
    private string? _noticeKey;
    private string _readyStatus = "";
    private DateTime? _countdownEnd;
    private bool _ready;
    private bool _applying;
    private bool _working;
    private bool _requestingCapture;
    private bool _requestedBorderlessCapture;
    private bool _polling;
    private bool _receivedRuntimeNotification;
    private bool _runtimeRefreshPending;
    private bool _runtimeRefreshQueued;
    private bool _recoveryPending;
    private bool _recoveryAttempted;
    private bool _connectAttempted;
    private bool _closed;
    private bool _homeActive = true;
    private bool _exitRequested;
    private bool _restoreAfterFailedStart;
    private bool? _shellDark;
    private string _lastScalingState = "idle";

    public MainWindow()
    {
        _strings = new Strings(_preferences.Language);
        InitializeComponent();
        Title = "Illusory Body";
        _hwnd = WindowNative.GetWindowHandle(this);
        AppMark.UriSource = new Uri(Path.Combine(HostSession.PortableRoot, "Brand", "Mark.png"));
        AutomationProperties.SetAccessibilityView(AppMark, AccessibilityView.Raw);
        _taskbar = new TaskbarProgress(_hwnd);
        ExtendsContentIntoTitleBar = true;
        SetTitleBar(AppTitleBar);
        if (AppWindowTitleBar.IsCustomizationSupported())
            AppWindow.TitleBar.PreferredHeightOption = TitleBarHeightOption.Tall;
        _countdownTimer = DispatcherQueue.CreateTimer();
        _countdownTimer.Interval = TimeSpan.FromMilliseconds(40);
        _countdownTimer.Tick += (_, _) => TickCountdown();
        ResizeToDisplay();
        Root.ActualThemeChanged += (_, _) => SetCaptionColors();
        PageScroll.SizeChanged += (_, args) =>
        {
            if (PageHost.Content is FrameworkElement page) ApplyPageMargins(page, args.NewSize.Width);
        };
        SetTheme();
        LocalizeNavigation();
        BuildPage();
        Navigation.SelectedItem = HomeItem;
        _statusTimer = DispatcherQueue.CreateTimer();
        _statusTimer.Interval = TimeSpan.FromMilliseconds(400);
        _statusTimer.Tick += async (_, _) => await RefreshRuntimeAsync();
        _runtimeChangedMessage = RegisterWindowMessageW("VNUpscaler.Player.RuntimeChanged");
        _statusSubclass = HandleWindowMessage;
        _subclassInstalled = SetWindowSubclass(_hwnd, _statusSubclass, 1, 0);
        if (_subclassInstalled)
        {
            _tray = new TrayIcon(_hwnd, () => T("tray.open"), () => T("tray.exit"),
                () => ShowMainWindow(), ExitFromTray);
        }
        _systemColors.ColorValuesChanged += OnSystemColorsChanged;
        Activated += async (_, args) =>
        {
            _homeActive = args.WindowActivationState != WindowActivationState.Deactivated;
            UpdateStatusInterval();
            if (_homeActive) await RefreshRuntimeAsync();
        };
        AppWindow.Closing += CloseAfterHostAsync;
        Closed += (_, _) => CloseSession();
        Root.Loaded += async (_, _) =>
        {
            RefreshShellAppearance();
            if (_host is null && !_working) await ConnectAsync();
            if (!_closed) _statusTimer.Start();
        };
    }

    private async void CloseAfterHostAsync(AppWindow sender, AppWindowClosingEventArgs args)
    {
        if (_closed)
        {
            args.Cancel = !_hostShutdown.IsCompleted;
            return;
        }

        if (!_exitRequested && HideToTray())
        {
            _restoreAfterFailedStart = false;
            args.Cancel = true;
            return;
        }

        CloseSession();
        if (_hostShutdown.IsCompletedSuccessfully) return;

        args.Cancel = true;
        try { await _hostShutdown; }
        catch (Exception error) when (IsSessionError(error)) { Debug.WriteLine(error); }
        DispatcherQueue.TryEnqueue(Close);
    }

    private void CloseSession()
    {
        if (_closed) return;
        _closed = true;
        _statusTimer.Stop();
        _countdownTimer.Stop();
        _taskbar.Clear();
        _systemColors.ColorValuesChanged -= OnSystemColorsChanged;
        _tray?.Dispose();
        if (_subclassInstalled) RemoveWindowSubclass(_hwnd, _statusSubclass, 1);
        Disconnect();
    }

    private bool HideToTray()
    {
        if (_closed || _tray is null || !_tray.Show()) return false;
        AppWindow.Hide();
        AppWindow.IsShownInSwitchers = false;
        _homeActive = false;
        UpdateStatusInterval();
        return true;
    }

    internal void ShowMainWindow(bool activate = true)
    {
        if (_closed) return;
        _restoreAfterFailedStart = false;
        AppWindow.IsShownInSwitchers = true;
        AppWindow.Show(activate);
        if (AppWindow.Presenter is OverlappedPresenter { State: OverlappedPresenterState.Minimized } frame)
            frame.Restore(activate);
    }

    private async void ExitFromTray()
    {
        if (_exitRequested) return;
        _exitRequested = true;
        CloseSession();
        try { await _hostShutdown; }
        catch (Exception error) when (IsSessionError(error)) { Debug.WriteLine(error); }
        Close();
    }

    private void OnSystemColorsChanged(UISettings sender, object args) =>
        DispatcherQueue.TryEnqueue(RefreshShellAppearance);

    private void RefreshShellAppearance()
    {
        if (_closed) return;
        var dark = ShellUsesDarkTheme();
        if (_shellDark != dark)
        {
            _shellDark = dark;
            AppWindow.SetIcon(TrayIcon.IconPath(dark));
        }
        _tray?.SetTheme(dark);
    }

    private bool ShellUsesDarkTheme()
    {
        try
        {
            if (Registry.GetValue(@"HKEY_CURRENT_USER\Software\Microsoft\Windows\CurrentVersion\Themes\Personalize",
                "SystemUsesLightTheme", null) is int light) return light == 0;
        }
        catch (Exception error) when (error is UnauthorizedAccessException or System.Security.SecurityException)
        {
            Debug.WriteLine(error);
        }
        var background = _systemColors.GetColorValue(UIColorType.Background);
        return background.R + background.G + background.B < 384;
    }

    private string T(string key) => _strings[key];

    private string Format(string key, params object[] values) => string.Format(CultureInfo.CurrentCulture, T(key), values);

    private void ResizeToDisplay()
    {
        var display = DisplayArea.GetFromWindowId(AppWindow.Id, DisplayAreaFallback.Primary);
        var area = display.WorkArea;
        var dpi = GetDpiForWindow(_hwnd);
        var scale = dpi == 0 ? 1 : dpi / 96.0;
        var width = Math.Min(area.Width, (int)Math.Round(960 * scale));
        var height = Math.Min(area.Height, (int)Math.Round(720 * scale));
        AppWindow.MoveAndResize(new RectInt32(area.X + (area.Width - width) / 2, area.Y + (area.Height - height) / 2, width, height));
        if (AppWindow.Presenter is OverlappedPresenter frame)
        {
            frame.PreferredMinimumWidth = Math.Min(area.Width, (int)Math.Round(480 * scale));
            frame.PreferredMinimumHeight = Math.Min(area.Height, (int)Math.Round(420 * scale));
        }
    }

    private void SetTheme()
    {
        Root.RequestedTheme = _preferences.Theme switch
        {
            "light" => ElementTheme.Light,
            "dark" => ElementTheme.Dark,
            _ => ElementTheme.Default
        };
        SetCaptionColors();
    }

    private void SetCaptionColors()
    {
        var dark = Root.ActualTheme == ElementTheme.Dark;
        AppMark.Foreground = new SolidColorBrush(dark ? Colors.White : Colors.Black);
        if (!AppWindowTitleBar.IsCustomizationSupported()) return;
        var titleBar = AppWindow.TitleBar;
        titleBar.ButtonBackgroundColor = Colors.Transparent;
        titleBar.ButtonInactiveBackgroundColor = Colors.Transparent;
        titleBar.ButtonForegroundColor = dark ? Colors.White : Colors.Black;
        titleBar.ButtonInactiveForegroundColor = dark ? Colors.Silver : Colors.DimGray;
        titleBar.ButtonHoverBackgroundColor = dark ? Windows.UI.Color.FromArgb(0x0F, 0xFF, 0xFF, 0xFF) : Windows.UI.Color.FromArgb(0x09, 0, 0, 0);
        titleBar.ButtonPressedBackgroundColor = dark ? Windows.UI.Color.FromArgb(0x0A, 0xFF, 0xFF, 0xFF) : Windows.UI.Color.FromArgb(0x06, 0, 0, 0);
        titleBar.ButtonHoverForegroundColor = titleBar.ButtonPressedForegroundColor = titleBar.ButtonForegroundColor;
    }

    private void LocalizeNavigation()
    {
        Root.Language = _strings.Language;
        foreach (var (item, key) in new[] { (HomeItem, "home"), (HelpItem, "help"), (SettingsItem, "settings") })
        {
            item.Content = T("nav." + key);
            Identify(item, "nav." + key, T("nav." + key));
        }
    }

    private void OnNavigationInvoked(NavigationView sender, NavigationViewItemInvokedEventArgs args)
    {
        if (args.InvokedItemContainer is NavigationViewItem { Tag: string route }) Navigate(route);
    }

    private void Navigate(string route)
    {
        if (route == _page) return;
        _page = route;
        BuildPage();
        PageScroll.ChangeView(null, 0, null, disableAnimation: true);
    }

    // In-page links select the matching navigation item as well.
    private void Open(string route)
    {
        Navigate(route);
        Navigation.SelectedItem = route switch { "help" => HelpItem, "settings" => SettingsItem, _ => HomeItem };
    }

    private void BuildPage()
    {
        _bindings.Clear();
        _countdownBindings.Clear();
        PageHost.Content = _page switch
        {
            "settings" => BuildSettings(),
            "help" => BuildHelp(),
            _ => BuildHome()
        };
        RefreshView();
    }

    private void RefreshView()
    {
        var started = _runtime.State == "active" && _lastScalingState != "active";
        _lastScalingState = _runtime.State;
        if (started)
        {
            _restoreAfterFailedStart = false;
            HideToTray();
        }
        else if (_restoreAfterFailedStart && _runtime.State == "idle")
        {
            ShowMainWindow(activate: false);
        }
        TrackCountdown();
        _applying = true;
        try
        {
            foreach (var update in _bindings) update();
            foreach (var update in _countdownBindings) update();
            UpdateStatePill();
        }
        finally { _applying = false; }
    }

    // The engine reports whole seconds; a local clock keeps the ring and taskbar smooth.
    private void TrackCountdown()
    {
        if (_runtime.State == "countdown" && _ready)
        {
            var now = DateTime.UtcNow;
            var reported = now + TimeSpan.FromSeconds(Math.Max(0, _runtime.SecondsLeft));
            if (_countdownEnd is null || _countdownEnd > reported) _countdownEnd = reported;
            if (!_countdownTimer.IsRunning && !_closed) _countdownTimer.Start();
            _taskbar.SetProgress(CountdownFraction());
        }
        else
        {
            _countdownEnd = null;
            _countdownTimer.Stop();
            if (_runtime.State == "starting" && _ready) _taskbar.SetIndeterminate();
            else _taskbar.Clear();
        }
    }

    private void TickCountdown()
    {
        if (_countdownEnd is null || _closed) { _countdownTimer.Stop(); return; }
        _taskbar.SetProgress(CountdownFraction());
        foreach (var update in _countdownBindings) update();
        UpdateStatePill();
    }

    // Remaining share of the countdown, from 1 down to 0.
    private double CountdownFraction() => _countdownEnd is { } end
        ? Math.Clamp((end - DateTime.UtcNow).TotalMilliseconds / CountdownLength.TotalMilliseconds, 0, 1) : 0;

    private int CountdownSeconds() => _countdownEnd is { } end
        ? Math.Max(1, (int)Math.Ceiling((end - DateTime.UtcNow).TotalSeconds)) : Math.Max(1, _runtime.SecondsLeft);

    private void UpdateStatePill()
    {
        var state = HeroState();
        var (key, dot) = state switch
        {
            "countdown" => ("pill.countdown", "DotCautionStyle"),
            "starting" => ("pill.starting", "DotAccentStyle"),
            "active" => ("pill.active", "DotSuccessStyle"),
            "unavailable" => ("pill.unavailable", "DotCautionStyle"),
            _ => (null, null)
        };
        StatePill.Visibility = key is null ? Visibility.Collapsed : Visibility.Visible;
        if (key is null) return;
        var text = key == "pill.countdown" ? Format(key, CountdownSeconds()) : T(key);
        if (StateText.Text != text) StateText.Text = text;
        StateDot.Style = Resource<Style>(dot!);
        AutomationProperties.SetName(StatePill, text);
    }

    private async Task ConnectAsync()
    {
        if (_working || _closed) return;
        _connectAttempted = true;
        _recoveryPending = false;
        _working = true;
        _noticeKey = null;
        RefreshView();
        HostSession? connecting = null;
        try
        {
            await _hostShutdown;
            if (_closed) return;
            _host = connecting = new HostSession(_strings.Language, (host, code) =>
                DispatcherQueue.TryEnqueue(() => OnHostExited(host, code)));
            var response = await connecting.RequestAsync(new
            {
                op = "connect",
                window = (ulong)_hwnd,
                dark = Root.ActualTheme == ElementTheme.Dark,
                runtimeNotifications = _subclassInstalled && _runtimeChangedMessage != 0
            }, TimeSpan.FromSeconds(10));
            if (!response.Ok) throw new IOException("The host did not accept the interface window.");
            if (!_closed && _host == connecting)
            {
                ApplySnapshot(response);
                if (response.Runtime.State == "idle") _readyStatus = response.Runtime.Status;
            }
        }
        catch (Exception error) when (IsSessionError(error))
        {
            if (!_closed && (connecting is null || _host == connecting)) MarkDisconnected();
        }
        finally
        {
            _working = false;
            if (!_closed) RefreshView();
            QueueRuntimeRefresh();
        }
    }

    private void OnHostExited(HostSession host, int status)
    {
        if (_closed || (_host is not null && _host != host)) return;
        if (HostSession.IsFileEnvironmentError(status))
        {
            _recoveryPending = false;
            Disconnect();
            _runtime = new HostRuntime();
            ShowNotice(HostSession.FileEnvironmentMessageKey(status));
        }
        else if (_host == host)
        {
            MarkDisconnected();
            RefreshView();
            QueueRuntimeRefresh();
        }
    }

    private async Task SendAsync(object payload)
    {
        var host = _host;
        if (host is null || _working || _closed) return;
        _working = true;
        _noticeKey = null;
        RefreshView();
        try
        {
            var response = await host.RequestAsync(payload);
            if (_closed || _host != host) return;
            ApplySnapshot(response);
            if (!response.Ok) _noticeKey = response.SettingsWriteFailed ? "status.cannotSave" : "status.invalid";
        }
        catch (Exception error) when (IsSessionError(error)) { if (!_closed && _host == host) MarkDisconnected(); }
        finally
        {
            _working = false;
            if (!_closed) RefreshView();
            QueueRuntimeRefresh();
        }
    }

    private async Task RefreshRuntimeAsync()
    {
        var host = _host;
        if (host is null || _working || _polling || _closed) return;
        _polling = true;
        _runtimeRefreshPending = false;
        try
        {
            var response = await host.RequestAsync(new { op = "status", dark = Root.ActualTheme == ElementTheme.Dark });
            if (_working || _closed || _host != host) return;
            if (response.Runtime.Revision != _snapshot.Runtime.Revision)
            {
                var latest = await host.RequestAsync(new { op = "snapshot" });
                if (_working || _closed || _host != host) return;
                ApplySnapshot(latest);
                RefreshView();
            }
            else if (_runtime != response.Runtime)
            {
                _runtime = response.Runtime;
                UpdateStatusInterval();
                RefreshView();
            }
        }
        catch (Exception error) when (IsSessionError(error))
        {
            if (!_closed && _host == host) { MarkDisconnected(); RefreshView(); }
        }
        finally
        {
            _polling = false;
            QueueRuntimeRefresh();
        }
        if (_runtime.State == "permission" && !_requestingCapture && !_working && !_closed && _host == host)
            await CompleteShortcutCaptureAsync(host);
    }

    private nint HandleWindowMessage(nint window, uint message, nuint sender, nint detail, nuint id, nuint context)
    {
        const uint settingChanged = 0x001a, themeChanged = 0x031a;
        if (!_closed && message is settingChanged or themeChanged)
            DispatcherQueue.TryEnqueue(RefreshShellAppearance);
        if (_tray?.HandleMessage(message, sender, detail) == true) return 0;
        if (!_closed && _runtimeChangedMessage != 0 && message == _runtimeChangedMessage &&
            _host is { } host && sender == host.ProcessId)
        {
            if (!_receivedRuntimeNotification)
            {
                _receivedRuntimeNotification = true;
                UpdateStatusInterval();
            }
            _runtimeRefreshPending = true;
            QueueRuntimeRefresh();
            return 0;
        }
        return DefSubclassProc(window, message, sender, detail);
    }

    private void QueueRuntimeRefresh()
    {
        if (_closed || _working || _polling || _runtimeRefreshQueued ||
            (!_runtimeRefreshPending && !_recoveryPending)) return;
        _runtimeRefreshQueued = DispatcherQueue.TryEnqueue(async () =>
        {
            _runtimeRefreshQueued = false;
            if (_recoveryPending && !_polling) await ConnectAsync();
            else await RefreshRuntimeAsync();
        });
    }

    private void UpdateStatusInterval()
    {
        var interval = TimeSpan.FromMilliseconds(_runtime.State is "countdown" or "starting" ? 200 :
            _homeActive ? 400 : _receivedRuntimeNotification ? 2500 : 1500);
        if (_statusTimer.Interval != interval) _statusTimer.Interval = interval;
    }

    private void ApplySnapshot(HostReply snapshot)
    {
        _snapshot = snapshot;
        _runtime = snapshot.Runtime;
        UpdateStatusInterval();
        _ready = true;
    }

    private void Disconnect()
    {
        var host = _host;
        _host = null;
        _ready = false;
        _receivedRuntimeNotification = false;
        _runtimeRefreshPending = false;
        if (!_closed) UpdateStatusInterval();
        if (host is not null) _hostShutdown = host.DisposeAsync().AsTask();
    }

    private void MarkDisconnected()
    {
        // A previously working session gets one new renderer. Startup failures
        // and a later failure keep the existing Retry action available.
        _recoveryPending = _ready && !_recoveryAttempted;
        _recoveryAttempted |= _recoveryPending;
        Disconnect();
        _runtime = new HostRuntime();
        _noticeKey = _recoveryPending ? null : "status.failed";
    }

    private static bool IsSessionError(Exception error) => error is IOException or Win32Exception or JsonException
        or InvalidOperationException or OperationCanceledException or UnauthorizedAccessException;

    private async Task Perform(string command, bool? windowed = null)
    {
        if (command == "start" && !await RequestCaptureAsync()) return;
        await SendAsync(new { op = "action", value = command, windowed });
        // Reveal the game while the countdown still has time to select it.
        if (command == "start" && !_closed && _runtime.State == "countdown" && AppWindow.IsVisible && HideToTray())
            _restoreAfterFailedStart = true;
    }

    private async Task CompleteShortcutCaptureAsync(HostSession host)
    {
        try
        {
            var allowed = await RequestCaptureAsync(shortcut: true);
            if (allowed)
            {
                // Let the Windows consent dialog return focus before the worker checks the original window.
                await Task.Delay(180);
            }
            if (_closed || _host != host) return;
            await host.RequestAsync(new { op = "shortcutCapture", allowed });
            _runtimeRefreshPending = true;
        }
        catch (Exception error) when (IsSessionError(error))
        {
            if (!_closed && _host == host) MarkDisconnected();
        }
        finally
        {
            _requestingCapture = false;
            if (!_closed) RefreshView();
            QueueRuntimeRefresh();
        }
    }

    private async Task<bool> RequestCaptureAsync(bool shortcut = false)
    {
        var host = _host;
        if (host is null || _closed || !_ready || _working || _requestingCapture ||
            (_runtime.State == "permission") != shortcut) return false;
        _requestingCapture = true;
        _noticeKey = null;
        RefreshView();
        try
        {
            var access = await Windows.Graphics.Capture.GraphicsCaptureAccess.RequestAccessAsync(
                Windows.Graphics.Capture.GraphicsCaptureAccessKind.Programmatic);
            if (!_closed && _host == host && access == Windows.Security.Authorization.AppCapabilityAccess.AppCapabilityAccessStatus.Allowed)
            {
                if (!_requestedBorderlessCapture)
                {
                    _requestedBorderlessCapture = true;
                    try
                    {
                        await Windows.Graphics.Capture.GraphicsCaptureAccess.RequestAccessAsync(
                            Windows.Graphics.Capture.GraphicsCaptureAccessKind.Borderless);
                    }
                    catch (Exception error) when (error is UnauthorizedAccessException or COMException)
                    {
                        Debug.WriteLine(error);
                    }
                }
                return !_closed && _host == host;
            }
        }
        catch (Exception error) when (error is UnauthorizedAccessException or COMException) { }
        finally
        {
            if (!shortcut) _requestingCapture = false;
            if (!_closed) RefreshView();
        }
        if (!shortcut && !_closed && _host == host) ShowNotice("status.capturePermission");
        return false;
    }

    private async Task Edit(string field, object value)
    {
        await SendAsync(new { op = "edit", field, value });
        // Saving settings is silent in the interface; the ready text stays the idle reference.
        if (_runtime.State == "idle" && _noticeKey is null) _readyStatus = _runtime.Status;
    }

    private void ShowNotice(string key)
    {
        _noticeKey = key;
        RefreshView();
    }

    private async Task OpenScreenshots()
    {
        try
        {
            var directory = await Windows.Storage.ApplicationData.Current.LocalFolder.CreateFolderAsync(
                "Screenshots", Windows.Storage.CreationCollisionOption.OpenIfExists);
            if (await Windows.System.Launcher.LaunchFolderAsync(directory)) return;
        }
        catch (Exception error) when (IsSessionError(error) || error is COMException) { Debug.WriteLine(error); }
        if (!_closed) ShowNotice("status.screenshotsUnavailable");
    }

    private async Task OpenUri(string uri)
    {
        try { await Windows.System.Launcher.LaunchUriAsync(new Uri(uri)); }
        catch (Exception error) when (error is COMException or UnauthorizedAccessException or InvalidOperationException)
        {
            Debug.WriteLine(error);
        }
    }

    private void OpenLog()
    {
        var path = Path.Combine(HostSession.DataRoot, "logs", "vn-upscaler.log");
        try
        {
            if (!File.Exists(path)) throw new FileNotFoundException();
            Process.Start(new ProcessStartInfo(path) { UseShellExecute = true });
        }
        catch (Exception error) when (IsSessionError(error)) { ShowNotice("status.logUnavailable"); }
    }

    private static string AppVersion()
    {
        try
        {
            var version = Windows.ApplicationModel.Package.Current.Id.Version;
            return $"{version.Major}.{version.Minor}.{version.Build}";
        }
        catch (InvalidOperationException)
        {
            return typeof(MainWindow).Assembly.GetName().Version?.ToString(3) ?? "";
        }
    }

    [DllImport("user32.dll")]
    private static extern uint GetDpiForWindow(nint window);

    [UnmanagedFunctionPointer(CallingConvention.Winapi)]
    private delegate nint SubclassProcedure(nint window, uint message, nuint wParam, nint lParam, nuint id, nuint context);

    [DllImport("user32.dll", CharSet = CharSet.Unicode, ExactSpelling = true)]
    private static extern uint RegisterWindowMessageW(string name);

    [DllImport("comctl32.dll")]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static extern bool SetWindowSubclass(nint window, SubclassProcedure callback, nuint id, nuint context);

    [DllImport("comctl32.dll")]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static extern bool RemoveWindowSubclass(nint window, SubclassProcedure callback, nuint id);

    [DllImport("comctl32.dll")]
    private static extern nint DefSubclassProc(nint window, uint message, nuint wParam, nint lParam);

}
