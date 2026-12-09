// SPDX-License-Identifier: GPL-3.0-only
using Microsoft.UI.Composition.SystemBackdrops;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Media;
using System.Security.Cryptography;
using System.Text;
using System.Runtime.InteropServices;

namespace VnUpscaler.WinUI;

public partial class App : Application
{
    private Window? _mainWindow;
    private Mutex? _instance;
    private EventWaitHandle? _showRequest;
    private RegisteredWaitHandle? _showWait;
    private readonly int _fileEnvironment;

    public App()
    {
        // Only the registered Windows player can initialize the UI or open application data.
        const int tokenIsAppContainer = 29, tokenIsAppSilo = 48, tokenUIAccess = 26;
        if (!IsPlayerToken(tokenIsAppContainer, true) || !IsPlayerToken(tokenIsAppSilo, true) ||
            !IsPlayerToken(tokenUIAccess, false) ||
            Windows.ApplicationModel.Package.Current.Id.FamilyName != "VNUpscaler.Player_mr0h90p6xb9sy")
            Environment.Exit(5);
        _fileEnvironment = HostSession.VerifyFileEnvironment();
        InitializeComponent();
    }

    private static bool IsPlayerToken(int info, bool expected) =>
        GetTokenInformation(new IntPtr(-4), info, out var enabled, sizeof(int), out _) && (enabled != 0) == expected;

    [LibraryImport("advapi32.dll")]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static partial bool GetTokenInformation(nint token, int info, out int value, int size, out int returned);

    [LibraryImport("user32.dll")]
    private static partial uint GetDpiForWindow(nint window);

    protected override void OnLaunched(LaunchActivatedEventArgs args)
    {
        if (_mainWindow is MainWindow existing)
        {
            existing.ShowMainWindow();
            return;
        }
        var path = Encoding.UTF8.GetBytes(HostSession.PortableRoot.ToUpperInvariant());
        var identity = Convert.ToHexString(SHA256.HashData(path))[..16];
        _instance = new Mutex(false, $@"Local\VN_Upscaler_WinUI_{identity}", out var first);
        _showRequest = new EventWaitHandle(false, EventResetMode.AutoReset, $@"Local\VN_Upscaler_Show_{identity}");
        if (!first)
        {
            _showRequest.Set();
            _showRequest.Dispose();
            _instance.Dispose();
            Exit();
            return;
        }
        _mainWindow = _fileEnvironment == 0 ? new MainWindow() : CreateFileEnvironmentWindow();
        var window = _mainWindow;
        _showWait = ThreadPool.RegisterWaitForSingleObject(_showRequest, (_, _) =>
            window.DispatcherQueue.TryEnqueue(() =>
            {
                if (window is MainWindow main) main.ShowMainWindow();
                else window.Activate();
            }), null, Timeout.Infinite, executeOnlyOnce: false);
        _mainWindow.Closed += (_, _) =>
        {
            _showWait.Unregister(null);
            _showRequest.Dispose();
            _instance.Dispose();
            if (_fileEnvironment != 0) Environment.Exit(_fileEnvironment);
        };
        _mainWindow.Activate();
    }

    private Window CreateFileEnvironmentWindow()
    {
        var preferences = Preferences.Load();
        var strings = new Strings(preferences.Language);
        var window = new Window
        {
            Title = "Illusory Body",
            SystemBackdrop = new MicaBackdrop { Kind = MicaKind.Base }
        };
        var status = new InfoBar
        {
            Title = strings["status.startupUnavailable"],
            Message = strings[HostSession.FileEnvironmentMessageKey(_fileEnvironment)],
            Severity = InfoBarSeverity.Error,
            IsOpen = true,
            IsClosable = false
        };
        var close = new Button { Content = strings["action.close"] };
        close.Click += (_, _) => window.Close();
        window.Content = new ScrollViewer
        {
            Language = strings.Language,
            RequestedTheme = preferences.Theme switch
            {
                "light" => ElementTheme.Light,
                "dark" => ElementTheme.Dark,
                _ => ElementTheme.Default
            },
            Content = new StackPanel { Padding = new Thickness(24), Spacing = 16, Children = { status, close } }
        };
        var dpi = GetDpiForWindow(WinRT.Interop.WindowNative.GetWindowHandle(window));
        var scale = dpi == 0 ? 1 : dpi / 96.0;
        window.AppWindow.Resize(new Windows.Graphics.SizeInt32((int)Math.Round(540 * scale), (int)Math.Round(240 * scale)));
        return window;
    }
}
