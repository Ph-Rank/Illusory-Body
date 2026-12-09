// SPDX-License-Identifier: GPL-3.0-only
using System.Runtime.InteropServices;

namespace VnUpscaler.WinUI;

internal sealed class TrayIcon(nint window, Func<string> openLabel, Func<string> exitLabel,
    Action open, Action exit) : IDisposable
{
    private const uint NotifyMessage = 0x8000 + 123;
    private const uint Add = 0, Modify = 1, Delete = 2, SetVersion = 4;
    private readonly uint _taskbarCreated = RegisterWindowMessage("TaskbarCreated");
    private bool _added;
    private nint _icon;
    private bool _dark = true;

    internal static string IconPath(bool dark) => Path.Combine(HostSession.PortableRoot, "Brand",
        dark ? "AppIcon.dark.ico" : "AppIcon.light.ico");

    internal void SetTheme(bool dark)
    {
        if (_icon != 0 && _dark == dark)
        {
            Show();
            return;
        }

        var icon = LoadImage(0, IconPath(dark), 1, GetSystemMetrics(49), GetSystemMetrics(50), 0x0010);
        if (icon == 0) return;
        var previous = _icon;
        _icon = icon;
        _dark = dark;
        if (_added)
        {
            var data = CreateData();
            _added = ShellNotifyIcon(Modify, in data);
        }
        if (previous != 0) DestroyIcon(previous);
        Show();
    }

    internal bool Show()
    {
        if (_added || _icon == 0) return _added;
        var data = CreateData();
        _added = ShellNotifyIcon(Add, in data);
        if (_added) ShellNotifyIcon(SetVersion, in data);
        return _added;
    }

    internal bool HandleMessage(uint message, nuint position, nint details)
    {
        if (message == _taskbarCreated)
        {
            _added = false;
            Show();
            return false;
        }
        if (message != NotifyMessage) return false;

        switch ((uint)details & 0xffff)
        {
            case 0x0400: // NIN_SELECT
            case 0x0401: // NIN_KEYSELECT
            case 0x0202: // WM_LBUTTONUP on older notification protocol
                open();
                break;
            case 0x007b: // WM_CONTEXTMENU
            case 0x0205: // WM_RBUTTONUP on older notification protocol
                OpenMenu(position);
                break;
        }
        return true;
    }

    private void OpenMenu(nuint position)
    {
        var menu = CreatePopupMenu();
        if (menu == 0) return;
        uint selection;
        try
        {
            AppendMenu(menu, 0, 1, openLabel());
            AppendMenu(menu, 0x0800, 0, null);
            AppendMenu(menu, 0, 2, exitLabel());
            var point = new Point { X = (short)position, Y = (short)(position >> 16) };
            if (position == 0 || (point.X == -1 && point.Y == -1)) GetCursorPos(out point);
            SetForegroundWindow(window);
            selection = TrackPopupMenuEx(menu, 0x0182, point.X, point.Y, window, 0);
            PostMessage(window, 0, 0, 0);
        }
        finally { DestroyMenu(menu); }
        if (selection == 1) open();
        else if (selection == 2) exit();
    }

    private IconData CreateData() => new()
    {
        Size = (uint)Marshal.SizeOf<IconData>(),
        Window = window,
        Id = 1,
        Flags = 0x0087, // NIF_MESSAGE | NIF_ICON | NIF_TIP | NIF_SHOWTIP
        Callback = NotifyMessage,
        Icon = _icon,
        Tip = "Illusory Body",
        Info = "",
        Version = 4,
        InfoTitle = ""
    };

    public void Dispose()
    {
        if (_added)
        {
            var data = CreateData();
            ShellNotifyIcon(Delete, in data);
            _added = false;
        }
        if (_icon != 0)
        {
            DestroyIcon(_icon);
            _icon = 0;
        }
    }

    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
    private struct IconData
    {
        public uint Size;
        public nint Window;
        public uint Id, Flags, Callback;
        public nint Icon;
        [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 128)] public string Tip;
        public uint State, StateMask;
        [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 256)] public string Info;
        public uint Version;
        [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 64)] public string InfoTitle;
        public uint InfoFlags;
        public Guid Guid;
        public nint BalloonIcon;
    }

    [StructLayout(LayoutKind.Sequential)]
    private struct Point { public int X, Y; }

    [DllImport("shell32.dll", EntryPoint = "Shell_NotifyIconW")]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static extern bool ShellNotifyIcon(uint message, in IconData data);

    [DllImport("user32.dll", EntryPoint = "RegisterWindowMessageW", CharSet = CharSet.Unicode, ExactSpelling = true)]
    private static extern uint RegisterWindowMessage(string name);

    [DllImport("user32.dll", EntryPoint = "LoadImageW", CharSet = CharSet.Unicode, ExactSpelling = true)]
    private static extern nint LoadImage(nint module, string file, uint type, int width, int height, uint flags);

    [DllImport("user32.dll")]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static extern bool DestroyIcon(nint icon);

    [DllImport("user32.dll")]
    private static extern int GetSystemMetrics(int index);

    [DllImport("user32.dll")]
    private static extern nint CreatePopupMenu();

    [DllImport("user32.dll", EntryPoint = "AppendMenuW", CharSet = CharSet.Unicode, ExactSpelling = true)]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static extern bool AppendMenu(nint menu, uint flags, nuint command, string? label);

    [DllImport("user32.dll")]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static extern bool GetCursorPos(out Point point);

    [DllImport("user32.dll")]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static extern bool SetForegroundWindow(nint owner);

    [DllImport("user32.dll")]
    private static extern uint TrackPopupMenuEx(nint menu, uint flags, int x, int y, nint owner, nint parameters);

    [DllImport("user32.dll")]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static extern bool DestroyMenu(nint menu);

    [DllImport("user32.dll", EntryPoint = "PostMessageW")]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static extern bool PostMessage(nint owner, uint message, nuint wParam, nint lParam);
}
