// SPDX-License-Identifier: GPL-3.0-only
using System.Diagnostics;
using System.Globalization;
using System.Runtime.InteropServices;
using System.Text;
using System.Text.Json;
using Microsoft.Win32.SafeHandles;

namespace VnUpscaler.WinUI;

internal sealed record HostWindow(ulong Id = 0, string Title = "", string App = "", uint ProcessId = 0)
{
    public string Label => string.IsNullOrEmpty(App) ? Title : $"{Title}  [{App}]";
}

internal sealed record HostRuntime(ulong Revision = 0, string Status = "", string State = "idle",
    bool Publishing = false, int SecondsLeft = 0,
    bool WindowedShortcut = false, bool FullscreenShortcut = false, bool ComparisonShortcut = false,
    int WindowedShortcutKey = 0x79, int FullscreenShortcutKey = 0x78);

internal sealed record HostGpuAdapter(string Id = "", string Name = "");

internal sealed record HostSettings
{
    public int Effect { get; init; }
    public int GpuSelection { get; init; }
    public int Rate { get; init; }
    public bool Windowed { get; init; }
    public bool Partial { get; init; }
    public bool CanPartial { get; init; }
}

internal sealed record HostReply
{
    public bool Ok { get; init; }
    public bool SettingsWriteFailed { get; init; }
    public HostRuntime Runtime { get; init; } = new();
    public ulong Selected { get; init; }
    public HostWindow[] Windows { get; init; } = [];
    public HostGpuAdapter[] GpuAdapters { get; init; } = [];
    public int[] Rates { get; init; } = [];
    public HostSettings Settings { get; init; } = new();
}

internal sealed class HostSession : IAsyncDisposable
{
    internal const int ChangedVolumeEnvironment = 19;
    internal const int UnknownVolumeIsolation = 1005;
    internal const int UnsupportedWindows = 1150;
    private static readonly JsonSerializerOptions WireFormat = new(JsonSerializerDefaults.Web);
    private readonly Process _process;
    private readonly SemaphoreSlim _serial = new(1);
    private readonly CancellationTokenSource _lifetime = new();
    private readonly SafeFileHandle _inputPipe;
    private readonly SafeFileHandle? _workerJob;
    private readonly Lazy<Task> _shutdown;

    public static string PortableRoot { get; } = Path.TrimEndingDirectorySeparator(
        Path.GetFullPath(Path.Combine(AppContext.BaseDirectory, "..")));
    public static string EnginePath { get; } = Path.Combine(PortableRoot, "VnUpscaler.exe");
    public static string DataRoot => Windows.Storage.ApplicationData.Current.LocalFolder.Path;
    public uint ProcessId { get; }

    internal static int VerifyFileEnvironment()
    {
        try
        {
            var start = new ProcessStartInfo(EnginePath)
            {
                WorkingDirectory = PortableRoot,
                UseShellExecute = false,
                CreateNoWindow = true
            };
            start.ArgumentList.Add("--verify-file-environment");
            using var probe = Process.Start(start);
            if (probe is null) return UnknownVolumeIsolation;
            if (probe.WaitForExit(4000)) return probe.ExitCode;
            if (!probe.HasExited) probe.Kill();
        }
        catch (Exception error) when (error is InvalidOperationException or System.ComponentModel.Win32Exception) { }
        return UnknownVolumeIsolation;
    }

    internal static bool IsFileEnvironmentError(int status) =>
        status is ChangedVolumeEnvironment or UnknownVolumeIsolation or UnsupportedWindows;

    internal static string FileEnvironmentMessageKey(int status) => status switch
    {
        ChangedVolumeEnvironment => "status.changedVolumes",
        UnsupportedWindows => "status.unsupportedWindows",
        _ => "status.unknownVolumeIsolation"
    };

    public HostSession(string language, Action<HostSession, int>? hostExited = null)
    {
        var start = new ProcessStartInfo(EnginePath)
        {
            WorkingDirectory = PortableRoot,
            UseShellExecute = false,
            CreateNoWindow = true,
            RedirectStandardInput = true,
            RedirectStandardOutput = true,
            StandardInputEncoding = new UTF8Encoding(false, true),
            StandardOutputEncoding = new UTF8Encoding(false, true)
        };
        start.ArgumentList.Add("--ui-session");
        start.ArgumentList.Add(Environment.ProcessId.ToString(CultureInfo.InvariantCulture));
        start.ArgumentList.Add(language);
        _process = Process.Start(start) ?? throw new IOException("The scaling host did not start.");
        _workerJob = BindWorkerLifetime(_process);
        ProcessId = (uint)_process.Id;
        _inputPipe = ((FileStream)_process.StandardInput.BaseStream).SafeFileHandle;
        _shutdown = new(() => Task.Run(StopHost));
        if (hostExited is not null)
        {
            _process.Exited += (_, _) =>
            {
                int code;
                try { code = _process.ExitCode; }
                catch (InvalidOperationException) { return; }
                hostExited(this, code);
            };
            _process.EnableRaisingEvents = true;
        }
    }

    public async Task<HostReply> RequestAsync(object payload, TimeSpan? timeout = null)
    {
        using var deadline = CancellationTokenSource.CreateLinkedTokenSource(_lifetime.Token);
        deadline.CancelAfter(timeout ?? TimeSpan.FromSeconds(10));
        var cancellation = deadline.Token;
        await _serial.WaitAsync(cancellation).ConfigureAwait(false);
        var exchange = ExchangeAsync(payload, cancellation);
        try
        {
            // An anonymous pipe can still have a read in progress when cancellation fires.
            return await exchange.WaitAsync(cancellation).ConfigureAwait(false);
        }
        catch
        {
            // Once a request may have been written, a late reply cannot belong to a later request.
            _lifetime.Cancel();
            _ = exchange.ContinueWith(static task => { _ = task.Exception; }, CancellationToken.None,
                TaskContinuationOptions.OnlyOnFaulted | TaskContinuationOptions.ExecuteSynchronously, TaskScheduler.Default);
            throw;
        }
        finally { _serial.Release(); }
    }

    private async Task<HostReply> ExchangeAsync(object payload, CancellationToken cancellation)
    {
        await _process.StandardInput.WriteLineAsync(JsonSerializer.Serialize(payload, WireFormat).AsMemory(), cancellation).ConfigureAwait(false);
        await _process.StandardInput.FlushAsync(cancellation).ConfigureAwait(false);
        var reply = await _process.StandardOutput.ReadLineAsync(cancellation).ConfigureAwait(false);
        return reply is not null && reply.Length <= 1024 * 1024
            ? JsonSerializer.Deserialize<HostReply>(reply, WireFormat) ?? throw new IOException("Invalid scaling host response.")
            : throw new IOException("The scaling host closed its connection.");
    }

    public ValueTask DisposeAsync()
    {
        _lifetime.Cancel();
        return new(_shutdown.Value);
    }

    private void StopHost()
    {
        // Closing the pipe directly avoids flushing a command after the session was abandoned.
        _inputPipe.Dispose();
        try
        {
            if (_process.WaitForExit(1000)) return;
            try { _process.Kill(); }
            catch (InvalidOperationException) when (_process.HasExited) { }
            if (!_process.WaitForExit(1000)) throw new IOException("The scaling host did not exit.");
        }
        finally
        {
            _workerJob?.Dispose();
            _process.StandardOutput.Dispose();
            _process.Dispose();
        }
    }

    private static SafeFileHandle? BindWorkerLifetime(Process worker)
    {
        var job = CreateJobObjectW(0, 0);
        const uint killOnJobClose = 0x2000;
        const int extendedLimitInformation = 9;
        var limits = new JobLimits { Basic = new JobBasicLimits { Flags = killOnJobClose } };
        try
        {
            // The unnamed, non-inherited job contains only the worker we started.
            if (!job.IsInvalid &&
                SetInformationJobObject(job, extendedLimitInformation, in limits, (uint)Marshal.SizeOf<JobLimits>()) &&
                AssignProcessToJobObject(job, worker.SafeHandle)) return job;
            Debug.WriteLine($"Could not bind the scaling host to the interface lifetime ({Marshal.GetLastWin32Error()}).");
        }
        catch (Exception error) when (error is InvalidOperationException or System.ComponentModel.Win32Exception)
        {
            Debug.WriteLine(error);
        }
        job.Dispose();
        return null;
    }

    [StructLayout(LayoutKind.Sequential)]
    private struct JobBasicLimits
    {
        public long ProcessTime, JobTime;
        public uint Flags;
        public nuint MinimumWorkingSet, MaximumWorkingSet;
        public uint ActiveProcesses;
        public nuint Affinity;
        public uint PriorityClass, SchedulingClass;
    }

    [StructLayout(LayoutKind.Sequential)]
    private struct JobLimits
    {
        public JobBasicLimits Basic;
        public ulong ReadOperations, WriteOperations, OtherOperations, ReadBytes, WriteBytes, OtherBytes;
        public nuint ProcessMemory, JobMemory, PeakProcessMemory, PeakJobMemory;
    }

    [DllImport("kernel32.dll", ExactSpelling = true, SetLastError = true)]
    private static extern SafeFileHandle CreateJobObjectW(nint securityAttributes, nint name);

    [DllImport("kernel32.dll", ExactSpelling = true, SetLastError = true)]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static extern bool SetInformationJobObject(SafeFileHandle job, int informationClass, in JobLimits limits, uint size);

    [DllImport("kernel32.dll", ExactSpelling = true, SetLastError = true)]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static extern bool AssignProcessToJobObject(SafeFileHandle job, SafeProcessHandle process);
}
