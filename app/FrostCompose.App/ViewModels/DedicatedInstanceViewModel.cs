using System.Collections.ObjectModel;
using System.Diagnostics;
using System.Globalization;
using System.IO;
using System.Text.Json;
using System.Windows;
using FrostCompose.App.Models;
using FrostCompose.App.Services;

namespace FrostCompose.App.ViewModels;

public sealed record DedicatedEventRow(string Timestamp, string Level, string Message)
{
    public string Formatted => $"[{Timestamp}] [{Level}] {Message}";
}

public sealed class DedicatedInstanceViewModel : ObservableObject, IDisposable
{
    private readonly LauncherService _launcher;
    private readonly OfflineEnvironmentService _envService;
    private readonly ModRegistryService _modRegistry;
    private readonly Func<string> _getGameDirectory;
    private readonly Func<Bf1EnvironmentSnapshot> _getEnvironmentSnapshot;
    private readonly bool _devMode;
    private readonly Action<string, string> _addMainLog;
    private readonly FrostIpcClient _ipc = new();

    private CancellationTokenSource? _exitWatchCts;
    private EventWaitHandle? _exitIntent;

    public static string ExitEventName(int pid, DateTime startUtc) =>
        FormattableString.Invariant($@"Local\FrostCompose_exit_{pid}_{startUtc.ToFileTimeUtc()}");
    private bool _disposed;
    private bool _polling;
    private int _runGeneration;
    private bool _exitReported;
    private volatile bool _stopRequested;

    private int _trackedPid;
    private DateTime _trackedStartUtc = DateTime.MinValue;
    private string _trackedExePath = "";
    private string _trackedPipeName = "";
    private string _trackedInstanceId = "";

    private TimeSpan _prevCpuTime = TimeSpan.Zero;
    private DateTime _prevSampleUtc = DateTime.MinValue;
    private long _prevTickCount = -1;
    private DateTime _prevTickSampleUtc = DateTime.MinValue;
    private double _peakPrivateMb;

    public DedicatedInstanceViewModel(
        LauncherService launcher,
        OfflineEnvironmentService envService,
        ModRegistryService modRegistry,
        Func<string> getGameDirectory,
        Func<Bf1EnvironmentSnapshot> getEnvironmentSnapshot,
        bool devMode,
        Action<string, string> addMainLog)
    {
        _launcher = launcher;
        _envService = envService;
        _modRegistry = modRegistry;
        _getGameDirectory = getGameDirectory;
        _getEnvironmentSnapshot = getEnvironmentSnapshot;
        _devMode = devMode;
        _addMainLog = addMainLog;

        StartDedicatedCommand = new AsyncRelayCommand(() => LaunchDedicatedAsync(forceLaunch: false), () => CanStartDedicated);
        ForceStartDedicatedCommand = new AsyncRelayCommand(() => LaunchDedicatedAsync(forceLaunch: true), () => CanForceStartDedicated);
        StopDedicatedCommand = new AsyncRelayCommand(StopDedicatedAsync, () => CanStopDedicated);
        ForceKillDedicatedCommand = new AsyncRelayCommand(ForceKillDedicatedAsync, () => CanStopDedicated);
        DismissAlertCommand = new RelayCommand(DismissAlert);
        ClearEventsCommand = new RelayCommand(() => Events.Clear());
        CopyPipeCommand = new RelayCommand(CopyPipeToClipboard, () => !string.IsNullOrWhiteSpace(PipeDisplay) && PipeDisplay != "-");
    }

    public ObservableCollection<DedicatedEventRow> Events { get; } = [];

    public AsyncRelayCommand StartDedicatedCommand { get; }
    public AsyncRelayCommand ForceStartDedicatedCommand { get; }
    public AsyncRelayCommand StopDedicatedCommand { get; }
    public AsyncRelayCommand ForceKillDedicatedCommand { get; }
    public RelayCommand DismissAlertCommand { get; }
    public RelayCommand ClearEventsCommand { get; }
    public RelayCommand CopyPipeCommand { get; }

    public int TrackedPid => _isRunning ? _trackedPid : 0;
    public string TrackedPipeName => _isRunning ? _trackedPipeName : "";

    public Task<IpcCallResult> CallRawIpcAsync(string method, object? parameters = null, CancellationToken ct = default)
    {
        if (!_isRunning || string.IsNullOrWhiteSpace(_trackedPipeName))
        {
            return Task.FromResult(new IpcCallResult(false, null, "", "BF1 Dedicated 实例未运行"));
        }
        return _ipc.CallRawAsync(method, parameters, ct: ct);
    }

    private bool _isBusy;
    public bool IsBusy
    {
        get => _isBusy;
        private set
        {
            if (SetProperty(ref _isBusy, value))
            {
                RaiseCommandStates();
            }
        }
    }

    private bool _isRunning;
    public bool IsRunning
    {
        get => _isRunning;
        private set
        {
            if (SetProperty(ref _isRunning, value))
            {
                OnPropertyChanged(nameof(TrackedPid));
                OnPropertyChanged(nameof(CanStartDedicated));
                OnPropertyChanged(nameof(CanForceStartDedicated));
                OnPropertyChanged(nameof(CanStopDedicated));
                OnPropertyChanged(nameof(CanEditLaunchOptions));
                RaiseCommandStates();
            }
        }
    }

    private bool _isRuntimeConnected;
    public bool IsRuntimeConnected
    {
        get => _isRuntimeConnected;
        private set => SetProperty(ref _isRuntimeConnected, value);
    }

    private bool _hasUnexpectedExit;
    public bool HasUnexpectedExit
    {
        get => _hasUnexpectedExit;
        private set => SetProperty(ref _hasUnexpectedExit, value);
    }

    private bool _showForceStartAction;
    public bool ShowForceStartAction
    {
        get => _showForceStartAction;
        private set
        {
            if (SetProperty(ref _showForceStartAction, value))
            {
                OnPropertyChanged(nameof(CanStartDedicated));
                OnPropertyChanged(nameof(CanForceStartDedicated));
                RaiseCommandStates();
            }
        }
    }

    private string _alertMessage = "";
    public string AlertMessage
    {
        get => _alertMessage;
        private set => SetProperty(ref _alertMessage, value);
    }

    private string _alertTone = "info";
    public string AlertTone
    {
        get => _alertTone;
        private set => SetProperty(ref _alertTone, value);
    }

    private string _statusBadgeText = "未运行";
    public string StatusBadgeText
    {
        get => _statusBadgeText;
        private set => SetProperty(ref _statusBadgeText, value);
    }

    private string _statusTone = "info";
    public string StatusTone
    {
        get => _statusTone;
        private set => SetProperty(ref _statusTone, value);
    }

    private string _pidDisplay = "-";
    public string PidDisplay
    {
        get => _pidDisplay;
        private set => SetProperty(ref _pidDisplay, value);
    }

    private string _uptimeDisplay = "未启动";
    public string UptimeDisplay
    {
        get => _uptimeDisplay;
        private set => SetProperty(ref _uptimeDisplay, value);
    }

    private string _stageDisplay = "未连接";
    public string StageDisplay
    {
        get => _stageDisplay;
        private set => SetProperty(ref _stageDisplay, value);
    }

    private string _profileDisplay = "server";
    public string ProfileDisplay
    {
        get => _profileDisplay;
        private set => SetProperty(ref _profileDisplay, value);
    }

    private string _tickRateDisplay = "-";
    public string TickRateDisplay
    {
        get => _tickRateDisplay;
        private set => SetProperty(ref _tickRateDisplay, value);
    }

    private string _tickDetailDisplay = "等待引擎 Tick 遥测";
    public string TickDetailDisplay
    {
        get => _tickDetailDisplay;
        private set => SetProperty(ref _tickDetailDisplay, value);
    }

    private string _memoryDisplay = "-";
    public string MemoryDisplay
    {
        get => _memoryDisplay;
        private set => SetProperty(ref _memoryDisplay, value);
    }

    private string _memoryDetailDisplay = "私有内存 / 工作集 / 峰值";
    public string MemoryDetailDisplay
    {
        get => _memoryDetailDisplay;
        private set => SetProperty(ref _memoryDetailDisplay, value);
    }

    private string _cpuDisplay = "-";
    public string CpuDisplay
    {
        get => _cpuDisplay;
        private set => SetProperty(ref _cpuDisplay, value);
    }

    private string _cpuDetailDisplay = "进程 CPU 占用与等效核心数";
    public string CpuDetailDisplay
    {
        get => _cpuDetailDisplay;
        private set => SetProperty(ref _cpuDetailDisplay, value);
    }

    private string _runtimeDetailDisplay = "-";
    public string RuntimeDetailDisplay
    {
        get => _runtimeDetailDisplay;
        private set => SetProperty(ref _runtimeDetailDisplay, value);
    }

    private string _threadHandleDisplay = "线程 / 句柄 / 活跃 Hook";
    public string ThreadHandleDisplay
    {
        get => _threadHandleDisplay;
        private set => SetProperty(ref _threadHandleDisplay, value);
    }

    private string _pipeDisplay = "-";
    public string PipeDisplay
    {
        get => _pipeDisplay;
        private set
        {
            if (SetProperty(ref _pipeDisplay, value))
            {
                CopyPipeCommand.RaiseCanExecuteChanged();
            }
        }
    }

    private string _targetTickFps = "60";
    public string TargetTickFps
    {
        get => _targetTickFps;
        set => SetProperty(ref _targetTickFps, value ?? "");
    }

    private string _extraArgs = "";
    public string ExtraArgs
    {
        get => _extraArgs;
        set => SetProperty(ref _extraArgs, value ?? "");
    }

    public bool CanEditLaunchOptions => !IsRunning && !IsBusy;

    public bool IsEnvironmentReady => _getEnvironmentSnapshot().CanLaunchOffline;

    public string EnvironmentReadySummary => IsEnvironmentReady
        ? $"离线数据包就绪 · 游戏目录：{_getGameDirectory()}"
        : "离线数据包或游戏目录尚未就绪，请先在「主页」完成配置";

    public bool CanStartDedicated => !IsBusy && !IsRunning && IsEnvironmentReady && !ShowForceStartAction;
    public bool CanForceStartDedicated => !IsBusy && !IsRunning && IsEnvironmentReady && ShowForceStartAction;
    public bool CanStopDedicated => !IsBusy && IsRunning;

    public void NotifyEnvironmentChanged()
    {
        OnPropertyChanged(nameof(IsEnvironmentReady));
        OnPropertyChanged(nameof(EnvironmentReadySummary));
        OnPropertyChanged(nameof(CanStartDedicated));
        OnPropertyChanged(nameof(CanForceStartDedicated));
        RaiseCommandStates();
    }

    public static string BuildEffectiveDedicatedArgs(string targetTickFps, string extraArgs)
    {
        var parts = new List<string>();
        string trimmedExtra = (extraArgs ?? "").Trim();
        if (!string.IsNullOrEmpty(trimmedExtra))
        {
            parts.Add(trimmedExtra);
        }

        if (int.TryParse((targetTickFps ?? "").Trim(), NumberStyles.Integer, CultureInfo.InvariantCulture, out int fps) &&
            fps >= 15 && fps <= 240 && fps != 60)
        {
            if (!trimmedExtra.Contains("-GameTime.MaxVariableFps", StringComparison.OrdinalIgnoreCase))
            {
                parts.Add($"-GameTime.MaxVariableFps {fps}");
            }
            if (!trimmedExtra.Contains("-GameTime.MaxInactiveVariableFps", StringComparison.OrdinalIgnoreCase))
            {
                parts.Add($"-GameTime.MaxInactiveVariableFps {fps}");
            }
        }

        return string.Join(' ', parts);
    }

    public static bool TryParseLaunchResult(string output, out int pid, out string pipe, out string instanceId, out long stage0Ms, out string error)
    {
        pid = 0;
        pipe = "";
        instanceId = "";
        stage0Ms = 0;
        error = "";

        if (string.IsNullOrWhiteSpace(output)) return false;

        foreach (string rawLine in output.Split(['\r', '\n'], StringSplitOptions.RemoveEmptyEntries).Reverse())
        {
            string line = rawLine.Trim();
            if (!line.StartsWith('{') || !line.EndsWith('}')) continue;
            try
            {
                using var doc = JsonDocument.Parse(line);
                var root = doc.RootElement;
                bool ok = root.TryGetProperty("ok", out var okEl) && okEl.ValueKind == JsonValueKind.True;
                if (!ok)
                {
                    error = root.TryGetProperty("error", out var errEl) ? (errEl.GetString() ?? "launch_failed") : "launch_failed";
                    return false;
                }
                if (root.TryGetProperty("pid", out var pidEl) && pidEl.TryGetInt32(out int parsedPid)) pid = parsedPid;
                if (root.TryGetProperty("pipe", out var pipeEl)) pipe = pipeEl.GetString() ?? "";
                if (root.TryGetProperty("instance_id", out var idEl)) instanceId = idEl.GetString() ?? "";
                if (root.TryGetProperty("stage0_ms", out var s0El) && s0El.TryGetInt64(out long s0)) stage0Ms = s0;
                return pid > 0 && !string.IsNullOrWhiteSpace(pipe);
            }
            catch
            {
                // Ignore non-JSON lines
            }
        }
        return false;
    }

    private async Task LaunchDedicatedAsync(bool forceLaunch)
    {
        if (IsBusy || IsRunning || _disposed) return;

        var env = _getEnvironmentSnapshot();
        string gameDir = _getGameDirectory();
        if (!env.CanLaunchOffline || string.IsNullOrWhiteSpace(gameDir))
        {
            SetAlert("离线环境或游戏目录尚未就绪，请先在「主页」完成配置。", "warning");
            return;
        }

        IsBusy = true;
        HasUnexpectedExit = false;
        ShowForceStartAction = false;
        StatusBadgeText = "正在启动…";
        StatusTone = "info";
        SetAlert("", "info");

        try
        {
            var dpCheck = await Task.Run(_envService.VerifyInstalledDatapackIntegrity);
            if (!dpCheck.Ok)
            {
                string msg = $"离线数据包完整性校验失败：{dpCheck.Message}";
                RecordEvent("ERR", msg);
                SetAlert(msg, "error");
                StatusBadgeText = "启动失败";
                StatusTone = "error";
                return;
            }

            var store = StateMigrationService.ResolveStore(_launcher.RepoRoot, _envService.LoadSettings());
            StateMigrationService.ValidateRoots(_modRegistry, store, gameDir, _envService.DatapackDir);
            var (_, resolution) = await Task.Run(() =>
                _modRegistry.DiscoverAllModsWithResolution([], forceLaunch: false, runtimeProfile: "server",
                    modDataRoot: _modRegistry.ModDataRoot, sharedAssetsRoot: store));

            if (resolution.HasFatalErrors)
            {
                string msg = "存在 server 配置下的模组致命冲突或依赖错误，无法启动专服实例。";
                RecordEvent("ERR", msg);
                SetAlert(msg, "error");
                StatusBadgeText = "被冲突阻止";
                StatusTone = "error";
                return;
            }

            if (resolution.HasSemanticConflicts && !forceLaunch)
            {
                ShowForceStartAction = true;
                string msg = "检测到未豁免的模组语义冲突（server 配置），请检查模组页或点击「强制启动」。";
                RecordEvent("WARN", msg);
                SetAlert(msg, "warning");
                StatusBadgeText = "等待确认";
                StatusTone = "warning";
                return;
            }

            string stamp = DateTime.UtcNow.ToString("yyyyMMdd_HHmmss", CultureInfo.InvariantCulture);
            string instanceId = $"dedicated_{stamp}";
            string pipeName = $@"\\.\pipe\FrostCompose_{instanceId}";
            string effectiveArgs = BuildEffectiveDedicatedArgs(TargetTickFps, ExtraArgs);

            RecordEvent("INFO", $"正在以 --profile server（原生 Dedicated 模式）启动 BF1（instance={instanceId}）…");

            var res = await _launcher.LaunchDedicatedAsync(
                _envService.DatapackDir,
                gameDir,
                env.ConfiguredPlayerName,
                effectiveArgs,
                instanceId,
                pipeName,
                forceLaunch,
                _devMode, modsDir: _modRegistry.ModsDirectory, sharedAssetsDir: store);

            bool parsed = TryParseLaunchResult(res.Output, out int pid, out string actualPipe, out string actualId, out long stage0Ms, out string parsedErr);
            if ((!res.Ok || !parsed) && OfflineEnvironmentService.IsWorkspaceMountFailure(res.ExitCode, res.Output))
            {
                string detailPreview = !string.IsNullOrWhiteSpace(parsedErr) ? parsedErr : (res.Output ?? $"退出码 {res.ExitCode}");
                var owner = Application.Current?.MainWindow;
                var choice = MessageBox.Show(
                    owner,
                    $"Dedicated 运行工作区（state\\...\\runtime）挂载或校验失败：\n{detailPreview}\n\n" +
                    "是否安全清理该隔离运行目录并自动重新挂载启动？\n（仅解除目录挂载点并清理缓存文件，绝不会删除游戏本体文件）",
                    "运行工作区挂载失败",
                    MessageBoxButton.YesNo,
                    MessageBoxImage.Warning,
                    MessageBoxResult.Yes);
                if (choice == MessageBoxResult.Yes)
                {
                    var clean = await Task.Run(() => _envService.SafeCleanRuntimeWorkspace(gameDir));
                    RecordEvent(clean.Ok ? "OK" : "ERR", clean.Message);
                    if (clean.Ok)
                    {
                        RecordEvent("INFO", "正在重新挂载并启动 BF1 Dedicated…");
                        res = await _launcher.LaunchDedicatedAsync(
                            _envService.DatapackDir,
                            gameDir,
                            env.ConfiguredPlayerName,
                            effectiveArgs,
                            instanceId,
                            pipeName,
                            forceLaunch,
                            _devMode, modsDir: _modRegistry.ModsDirectory, sharedAssetsDir: store);
                        parsed = TryParseLaunchResult(res.Output, out pid, out actualPipe, out actualId, out stage0Ms, out parsedErr);
                    }
                    else
                    {
                        SetAlert(clean.Message, "error");
                        StatusBadgeText = "启动失败";
                        StatusTone = "error";
                        return;
                    }
                }
            }
            if (!res.Ok || !parsed)
            {
                string detail = !string.IsNullOrWhiteSpace(parsedErr)
                    ? parsedErr
                    : (string.IsNullOrWhiteSpace(res.Output) ? $"退出码 {res.ExitCode}" : res.Output);
                string msg = $"BF1 Dedicated 启动失败：{detail}";
                RecordEvent("ERR", msg);
                SetAlert(msg, "error");
                StatusBadgeText = "启动失败";
                StatusTone = "error";
                return;
            }

            DateTime procStartUtc = DateTime.UtcNow;
            string procExePath = "";
            try
            {
                using var p = Process.GetProcessById(pid);
                procStartUtc = p.StartTime.ToUniversalTime();
                procExePath = p.MainModule?.FileName ?? "";
            }
            catch
            {
                // Process may have exited immediately; exit watcher & poll will catch it.
            }

            int gen = ++_runGeneration;
            _exitIntent?.Dispose();
            _exitIntent = null;
            try
            {
                _exitIntent = new EventWaitHandle(false, EventResetMode.ManualReset, ExitEventName(pid, procStartUtc));
            }
            catch (Exception ex) when (ex is IOException or UnauthorizedAccessException or WaitHandleCannotBeOpenedException)
            {
                RecordEvent("WARN", $"无法跟踪专服主动退出信号：{ex.Message}");
            }
            _exitReported = false;
            _stopRequested = false;
            _trackedPid = pid;
            _trackedStartUtc = procStartUtc;
            _trackedExePath = procExePath;
            _trackedPipeName = actualPipe;
            _trackedInstanceId = string.IsNullOrWhiteSpace(actualId) ? instanceId : actualId;

            _prevCpuTime = TimeSpan.Zero;
            _prevSampleUtc = DateTime.MinValue;
            _prevTickCount = -1;
            _prevTickSampleUtc = DateTime.MinValue;
            _peakPrivateMb = 0;

            _ipc.SetTarget(_trackedPipeName);
            PipeDisplay = _trackedPipeName;
            PidDisplay = $"PID {pid}";
            UptimeDisplay = "00:00:00";
            StageDisplay = "platform_ready";
            ProfileDisplay = "server";
            StatusBadgeText = "等待专服初始化";
            StatusTone = "info";
            IsRunning = true;

            RecordEvent("OK", $"专用服实例已启动（PID {pid}，Stage0 {stage0Ms} ms，Pipe {_trackedPipeName}）");
            SetAlert($"BF1 进程已启动（PID {pid}），正在监控", "info");

            StartExitWatcher(pid, procStartUtc, gen);
            await PollAsync();
        }
        catch (Exception ex)
        {
            string msg = $"启动 BF1 Dedicated 时出现异常：{ex.Message}";
            RecordEvent("ERR", msg);
            SetAlert(msg, "error");
            StatusBadgeText = "启动失败";
            StatusTone = "error";
        }
        finally
        {
            IsBusy = false;
            OnPropertyChanged(nameof(CanEditLaunchOptions));
        }
    }

    private void StartExitWatcher(int pid, DateTime expectedStartUtc, int generation)
    {
        _exitWatchCts?.Cancel();
        _exitWatchCts?.Dispose();
        var cts = new CancellationTokenSource();
        _exitWatchCts = cts;

        _ = Task.Run(async () =>
        {
            int? exitCode = null;
            TimeSpan? uptime = null;
            try
            {
                using var proc = Process.GetProcessById(pid);
                _ = proc.SafeHandle;
                if (Math.Abs((proc.StartTime.ToUniversalTime() - expectedStartUtc).TotalSeconds) > 5)
                {
                    return;
                }
                await proc.WaitForExitAsync(cts.Token).ConfigureAwait(false);
                try { exitCode = proc.ExitCode; } catch { }
                try { uptime = proc.ExitTime.ToUniversalTime() - proc.StartTime.ToUniversalTime(); } catch { }
            }
            catch (OperationCanceledException)
            {
                return;
            }
            catch (Exception ex) when (ex is ArgumentException or InvalidOperationException)
            {
                uptime = DateTime.UtcNow - expectedStartUtc;
            }
            catch
            {
                return;
            }

            if (_disposed || cts.IsCancellationRequested) return;
            await HandleProcessEndedAsync(generation, pid, exitCode, uptime).ConfigureAwait(false);
        });
    }

    private async Task HandleProcessEndedAsync(int generation, int pid, int? exitCode, TimeSpan? uptime)
    {
        var dispatcher = Application.Current?.Dispatcher;
        if (dispatcher is not null && !dispatcher.CheckAccess())
        {
            await dispatcher.InvokeAsync(() => ApplyProcessEnded(generation, pid, exitCode, uptime));
            return;
        }
        ApplyProcessEnded(generation, pid, exitCode, uptime);
    }

    private void ApplyProcessEnded(int generation, int pid, int? exitCode, TimeSpan? uptime)
    {
        if (_disposed || generation != _runGeneration || _exitReported) return;
        _exitReported = true;

        bool planned = _stopRequested || _exitIntent?.WaitOne(0) == true;
        _exitIntent?.Dispose();
        _exitIntent = null;
        IsRunning = false;
        IsRuntimeConnected = false;

        if (planned)
        {
            if (!_stopRequested)
            {
                RecordEvent("OK", $"专服已请求并完成退出（PID {pid}）。");
                SetAlert("专服已退出，再次开房请启动新实例。", "info");
            }
            StatusBadgeText = "已停止";
            StatusTone = "info";
            StageDisplay = "已停止";
            TickRateDisplay = "-";
            CpuDisplay = "-";
            MemoryDisplay = "-";
            RuntimeDetailDisplay = "-";
            return;
        }

        HasUnexpectedExit = true;
        StatusBadgeText = "意外退出";
        StatusTone = "error";
        StageDisplay = "进程已意外终止";
        TickRateDisplay = "-";
        CpuDisplay = "-";
        MemoryDisplay = "-";

        string codeStr = exitCode.HasValue
            ? $"0x{unchecked((uint)exitCode.Value):X8} ({exitCode.Value})"
            : "未知";
        string runStr = FormatDuration(uptime ?? (DateTime.UtcNow - _trackedStartUtc));
        string msg = $"BF1 Dedicated 实例意外退出（PID {pid}，退出码 {codeStr}，运行时长 {runStr}，时间 {DateTime.Now:HH:mm:ss}）。当前未启用进程守护，请检查日志后决定是否手动重启。";
        RecordEvent("ERR", msg);
        SetAlert(msg, "error");
    }

    private async Task StopDedicatedAsync()
    {
        if (IsBusy || !IsRunning || _disposed) return;
        IsBusy = true;
        _stopRequested = true;
        StatusBadgeText = "正在停止…";
        StatusTone = "info";
        int pid = _trackedPid;
        string pipe = _trackedPipeName;
        int gen = _runGeneration;

        try
        {
            RecordEvent("INFO", $"正在停止 BF1 Dedicated（PID {pid}）…");
            var res = await _launcher.StopPipeAsync(pipe);
            if (res.Ok)
            {
                ApplyProcessEnded(gen, pid, 0, DateTime.UtcNow - _trackedStartUtc);
                RecordEvent("OK", $"BF1 Dedicated 已停止（PID {pid}）。");
                SetAlert($"BF1 Dedicated（PID {pid}）已停止。", "info");
                return;
            }

            // Check if process already exited despite IPC/close race
            bool stillAlive = await Task.Run(() => IsTrackedProcessAlive(pid, _trackedStartUtc));
            if (!stillAlive)
            {
                ApplyProcessEnded(gen, pid, null, DateTime.UtcNow - _trackedStartUtc);
                RecordEvent("OK", $"BF1 Dedicated 进程已退出（PID {pid}）。");
                SetAlert($"BF1 Dedicated（PID {pid}）已退出。", "info");
                return;
            }

            _stopRequested = false;
            StatusBadgeText = "运行中";
            StatusTone = "warning";
            string msg = $"停止未在超时内结束（{res.Output}），可重试或点击「强制终止」。";
            RecordEvent("WARN", msg);
            SetAlert(msg, "warning");
        }
        catch (Exception ex)
        {
            _stopRequested = false;
            StatusBadgeText = "运行中";
            StatusTone = "warning";
            string msg = $"停止操作异常：{ex.Message}";
            RecordEvent("ERR", msg);
            SetAlert(msg, "error");
        }
        finally
        {
            IsBusy = false;
            OnPropertyChanged(nameof(CanEditLaunchOptions));
        }
    }

    private async Task ForceKillDedicatedAsync()
    {
        if (IsBusy || !IsRunning || _disposed) return;
        IsBusy = true;
        _stopRequested = true;
        int pid = _trackedPid;
        int gen = _runGeneration;
        var startUtc = _trackedStartUtc;
        string exePath = _trackedExePath;

        try
        {
            RecordEvent("WARN", $"正在强制终止 BF1 Dedicated（PID {pid}）…");
            if (!string.IsNullOrWhiteSpace(exePath))
            {
                var inst = new GameInstance(pid, startUtc, exePath, exePath);
                await Task.Run(() => LauncherService.StopGameAsync(inst));
            }
            else
            {
                await Task.Run(() =>
                {
                    using var p = Process.GetProcessById(pid);
                    if (Math.Abs((p.StartTime.ToUniversalTime() - startUtc).TotalSeconds) <= 5)
                    {
                        p.Kill(entireProcessTree: false);
                        p.WaitForExit(5000);
                    }
                });
            }
            ApplyProcessEnded(gen, pid, null, DateTime.UtcNow - startUtc);
            RecordEvent("INFO", $"已强制终止 BF1 Dedicated（PID {pid}）。");
            SetAlert($"已强制终止 BF1 Dedicated（PID {pid}）。", "warning");
        }
        catch (Exception ex)
        {
            bool stillAlive = await Task.Run(() => IsTrackedProcessAlive(pid, startUtc));
            if (!stillAlive)
            {
                ApplyProcessEnded(gen, pid, null, DateTime.UtcNow - startUtc);
            }
            else
            {
                _stopRequested = false;
                string msg = $"强制终止失败：{ex.Message}";
                RecordEvent("ERR", msg);
                SetAlert(msg, "error");
            }
        }
        finally
        {
            IsBusy = false;
            OnPropertyChanged(nameof(CanEditLaunchOptions));
        }
    }

    public async Task PollAsync()
    {
        if (_disposed || _polling || !IsRunning || _trackedPid <= 0) return;
        _polling = true;
        int pid = _trackedPid;
        int gen = _runGeneration;
        DateTime startUtc = _trackedStartUtc;

        try
        {
            var procSample = await Task.Run(() => SampleProcess(pid, startUtc));
            if (_disposed || _exitReported || gen != _runGeneration) return;

            if (!procSample.Alive)
            {
                ApplyProcessEnded(gen, pid, procSample.ExitCode, DateTime.UtcNow - startUtc);
                return;
            }

            DateTime nowUtc = DateTime.UtcNow;
            UptimeDisplay = FormatDuration(nowUtc - startUtc);
            PidDisplay = $"PID {pid}";

            double privateMb = procSample.PrivateBytes / (1024.0 * 1024.0);
            double wsMb = procSample.WorkingSetBytes / (1024.0 * 1024.0);
            if (privateMb > _peakPrivateMb) _peakPrivateMb = privateMb;
            MemoryDisplay = $"{privateMb:F1} MB";
            MemoryDetailDisplay = $"工作集 {wsMb:F1} MB · 峰值 {_peakPrivateMb:F1} MB";

            if (_prevSampleUtc != DateTime.MinValue && nowUtc > _prevSampleUtc)
            {
                double wallMs = (nowUtc - _prevSampleUtc).TotalMilliseconds;
                double cpuMs = (procSample.TotalCpuTime - _prevCpuTime).TotalMilliseconds;
                if (wallMs > 50 && cpuMs >= 0)
                {
                    double cores = cpuMs / wallMs;
                    double pct = Environment.ProcessorCount > 0
                        ? Math.Clamp(cores / Environment.ProcessorCount * 100.0, 0.0, 100.0)
                        : 0.0;
                    CpuDisplay = $"{pct:F1}%";
                    CpuDetailDisplay = $"约 {cores:F2} 核（系统 {Environment.ProcessorCount} 线程）";
                }
            }
            _prevCpuTime = procSample.TotalCpuTime;
            _prevSampleUtc = nowUtc;

            var statusRes = await _ipc.CallAsync<RuntimeStatusDto>("status", connectTimeoutMs: 350, ioTimeoutMs: 1200);
            if (_disposed || _exitReported || gen != _runGeneration) return;

            if (statusRes.Ok && statusRes.Value is not null && statusRes.Value.Pid == pid)
            {
                var st = statusRes.Value;
                IsRuntimeConnected = true;
                StageDisplay = string.IsNullOrWhiteSpace(st.Stage) ? "-" : st.Stage;
                if (!IsBusy)
                {
                    bool ready = st.DedicatedMode && st.Stage == "mods_ready";
                    bool failed = st.Stage == "activation_failed";
                    StatusBadgeText = failed ? "初始化失败" : ready ? "专服已就绪" : "等待专服初始化";
                    StatusTone = failed ? "error" : ready ? "success" : "info";
                }
                ProfileDisplay = st.DedicatedMode
                    ? "server (原生 Dedicated · 无 Client)"
                    : (string.IsNullOrWhiteSpace(st.RuntimeProfile)
                        ? "server"
                        : $"{st.RuntimeProfile} ({(st.RenderReady ? "渲染已挂载" : "无头跳过渲染")})");
                RuntimeDetailDisplay = $"已加载 {st.LoadedMods} 模组 · {st.ActiveHooks} Hook";
                ThreadHandleDisplay = $"线程 {procSample.ThreadCount} · 句柄 {procSample.HandleCount} · RTTI {st.RttiTypeCount}";

                if (st.EngineTick is not null)
                {
                    long curTicks = st.EngineTick.TickCount;
                    if (_prevTickCount >= 0 && _prevTickSampleUtc != DateTime.MinValue && nowUtc > _prevTickSampleUtc && curTicks >= _prevTickCount)
                    {
                        double sec = (nowUtc - _prevTickSampleUtc).TotalSeconds;
                        if (sec > 0.2)
                        {
                            double tps = (curTicks - _prevTickCount) / sec;
                            TickRateDisplay = $"{tps:F1} /s";
                        }
                    }
                    else if (curTicks > 0)
                    {
                        TickRateDisplay = st.EngineTick.LastDtMs > 0.1
                            ? $"{(1000.0 / st.EngineTick.LastDtMs):F1} /s"
                            : "运行中";
                    }
                    _prevTickCount = curTicks;
                    _prevTickSampleUtc = nowUtc;
                    TickDetailDisplay = $"dt {st.EngineTick.LastDtMs:F2} ms · 累计 {curTicks:N0} · 切图 {st.EngineTick.LevelTransitions}";
                }
                else
                {
                    TickRateDisplay = "-";
                    TickDetailDisplay = "等待引擎 Tick 泵初始化";
                }
            }
            else
            {
                IsRuntimeConnected = false;
                if (!IsBusy) { StatusBadgeText = "IPC 暂不可达"; StatusTone = "warning"; }
                ThreadHandleDisplay = $"线程 {procSample.ThreadCount} · 句柄 {procSample.HandleCount} · IPC 暂不可达";
            }
        }
        catch
        {
            // Keep polling quiet on transient errors
        }
        finally
        {
            _polling = false;
        }
    }

    private sealed record ProcessTelemetrySample(
        bool Alive,
        int? ExitCode,
        long PrivateBytes,
        long WorkingSetBytes,
        TimeSpan TotalCpuTime,
        int ThreadCount,
        int HandleCount);

    private static ProcessTelemetrySample SampleProcess(int pid, DateTime expectedStartUtc)
    {
        try
        {
            using var p = Process.GetProcessById(pid);
            if (p.HasExited)
            {
                int? code = null;
                try { code = p.ExitCode; } catch { }
                return new ProcessTelemetrySample(false, code, 0, 0, TimeSpan.Zero, 0, 0);
            }
            if (Math.Abs((p.StartTime.ToUniversalTime() - expectedStartUtc).TotalSeconds) > 5)
            {
                return new ProcessTelemetrySample(false, null, 0, 0, TimeSpan.Zero, 0, 0);
            }
            p.Refresh();
            return new ProcessTelemetrySample(
                true,
                null,
                p.PrivateMemorySize64,
                p.WorkingSet64,
                p.TotalProcessorTime,
                p.Threads.Count,
                p.HandleCount);
        }
        catch (Exception ex) when (ex is ArgumentException or InvalidOperationException)
        {
            return new ProcessTelemetrySample(false, null, 0, 0, TimeSpan.Zero, 0, 0);
        }
        catch
        {
            return new ProcessTelemetrySample(true, null, 0, 0, TimeSpan.Zero, 0, 0);
        }
    }

    private static bool IsTrackedProcessAlive(int pid, DateTime expectedStartUtc)
    {
        try
        {
            using var p = Process.GetProcessById(pid);
            if (p.HasExited) return false;
            return Math.Abs((p.StartTime.ToUniversalTime() - expectedStartUtc).TotalSeconds) <= 5;
        }
        catch
        {
            return false;
        }
    }

    private void DismissAlert()
    {
        AlertMessage = "";
        HasUnexpectedExit = false;
        if (!IsRunning)
        {
            StatusBadgeText = "未运行";
            StatusTone = "info";
        }
    }

    private void CopyPipeToClipboard()
    {
        if (string.IsNullOrWhiteSpace(PipeDisplay) || PipeDisplay == "-") return;
        try
        {
            Clipboard.SetText(PipeDisplay);
            SetAlert($"已复制实例 IPC 管道路径：{PipeDisplay}", "info");
        }
        catch
        {
            // Ignore clipboard lock failures
        }
    }

    private void SetAlert(string message, string tone)
    {
        AlertTone = tone;
        AlertMessage = message;
    }

    private void RecordEvent(string level, string message)
    {
        string ts = DateTime.Now.ToString("HH:mm:ss", CultureInfo.InvariantCulture);
        Events.Insert(0, new DedicatedEventRow(ts, level, message));
        while (Events.Count > 80)
        {
            Events.RemoveAt(Events.Count - 1);
        }
        _addMainLog(level, $"[Dedicated] {message}");
    }

    private static string FormatDuration(TimeSpan span)
    {
        if (span < TimeSpan.Zero) span = TimeSpan.Zero;
        return span.TotalDays >= 1.0
            ? $"{(int)span.TotalDays}d {span.Hours:D2}:{span.Minutes:D2}:{span.Seconds:D2}"
            : $"{(int)span.TotalHours:D2}:{span.Minutes:D2}:{span.Seconds:D2}";
    }

    private void RaiseCommandStates()
    {
        StartDedicatedCommand.RaiseCanExecuteChanged();
        ForceStartDedicatedCommand.RaiseCanExecuteChanged();
        StopDedicatedCommand.RaiseCanExecuteChanged();
        ForceKillDedicatedCommand.RaiseCanExecuteChanged();
        CopyPipeCommand.RaiseCanExecuteChanged();
    }

    public void Dispose()
    {
        if (_disposed) return;
        _disposed = true;
        _exitWatchCts?.Cancel();
        _exitWatchCts?.Dispose();
        _exitIntent?.Dispose();
        _ipc.Dispose();
    }
}
