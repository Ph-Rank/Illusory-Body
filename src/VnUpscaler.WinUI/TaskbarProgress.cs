// SPDX-License-Identifier: GPL-3.0-only
using System.Runtime.InteropServices;

namespace VnUpscaler.WinUI;

// Shows the start countdown on the taskbar button while the window is minimized for the game.
internal sealed class TaskbarProgress(nint window)
{
    private const int NoProgress = 0, Indeterminate = 1, Normal = 2;
    private const ulong Scale = 1000;
    private ITaskbarList3? _taskbar;
    private bool _unavailable;
    private int _state = NoProgress;
    private ulong _value = ulong.MaxValue;

    public void SetProgress(double fraction)
    {
        var value = (ulong)Math.Round(Math.Clamp(fraction, 0, 1) * Scale);
        Apply(Normal, value);
    }

    public void SetIndeterminate() => Apply(Indeterminate, 0);

    public void Clear() => Apply(NoProgress, 0);

    private void Apply(int state, ulong value)
    {
        if (state == _state && (state != Normal || value == _value)) return;
        var taskbar = Taskbar();
        if (taskbar is null) return;
        try
        {
            if (state != _state) taskbar.SetProgressState(window, state);
            if (state == Normal) taskbar.SetProgressValue(window, value, Scale);
            _state = state;
            _value = value;
        }
        catch (Exception error) when (error is COMException or InvalidCastException or UnauthorizedAccessException)
        {
            _unavailable = true;
            _taskbar = null;
        }
    }

    private ITaskbarList3? Taskbar()
    {
        if (_taskbar is not null || _unavailable) return _taskbar;
        try
        {
            var taskbar = (ITaskbarList3)new TaskbarList();
            taskbar.HrInit();
            _taskbar = taskbar;
        }
        catch (Exception error) when (error is COMException or InvalidCastException or UnauthorizedAccessException
            or PlatformNotSupportedException or NotSupportedException)
        {
            _unavailable = true;
        }
        return _taskbar;
    }

    [ComImport, Guid("56FDF344-FD6D-11d0-958A-006097C9A090"), ClassInterface(ClassInterfaceType.None)]
    private class TaskbarList;

    [ComImport, Guid("ea1afb91-9e28-4b86-90e9-9e9f8a5eefaf"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
    private interface ITaskbarList3
    {
        void HrInit();
        void AddTab(nint window);
        void DeleteTab(nint window);
        void ActivateTab(nint window);
        void SetActiveAlt(nint window);
        void MarkFullscreenWindow(nint window, [MarshalAs(UnmanagedType.Bool)] bool fullscreen);
        void SetProgressValue(nint window, ulong completed, ulong total);
        void SetProgressState(nint window, int state);
    }
}
