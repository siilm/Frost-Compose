using System.Collections.ObjectModel;
using System.Diagnostics;
using System.Globalization;
using System.IO;
using System.Text;
using System.Text.Json;
using System.Windows;
using System.Windows.Threading;
using FrostCompose.App.Models;
using FrostCompose.App.Services;
using FrostCompose.ModUI.Contracts;

namespace FrostCompose.App.ViewModels;

public enum AppPage
{
    Home,
    Dedicated,
    Mods,
    Logs,
    Tools,
    Theme,
    Advanced
}

public sealed record LogDisplayRow(string Timestamp, string LevelTag, string Tone, string Message)
{
    public string FormatLine() => string.IsNullOrEmpty(Timestamp)
        ? Message
        : $"[{Timestamp}] [{LevelTag}] {Message}";
}

public sealed record ModRuntimeTarget(string Key, string Label, bool IsDedicated, int Pid, string PipeName)
{
    public override string ToString() => Label;
}

public sealed class ModIpcTargetSession
{
    private readonly Func<IReadOnlyList<ModRuntimeTarget>> _getTargets;
    private readonly Func<bool> _isStandardConnected;
    private readonly Func<bool> _isDedicatedActive;
    private readonly Func<string, object?, Task<IpcCallResult>> _callStandard;
    private readonly Func<string, object?, Task<IpcCallResult>> _callDedicated;

    private string? _selectedKey;

    public ModIpcTargetSession(
        Func<IReadOnlyList<ModRuntimeTarget>> getTargets,
        Func<bool> isStandardConnected,
        Func<bool> isDedicatedActive,
        Func<string, object?, Task<IpcCallResult>> callStandard,
        Func<string, object?, Task<IpcCallResult>> callDedicated,
        string? initialKey = null)
    {
        _getTargets = getTargets;
        _isStandardConnected = isStandardConnected;
        _isDedicatedActive = isDedicatedActive;
        _callStandard = callStandard;
        _callDedicated = callDedicated;
        _selectedKey = initialKey;
    }

    public IReadOnlyList<ModRuntimeTarget> GetTargets() => _getTargets();

    public string? SelectedKey
    {
        get => ResolveEffectiveKey();
        set => _selectedKey = value;
    }

    public string? ResolveEffectiveKey()
    {
        bool std = _isStandardConnected();
        bool ded = _isDedicatedActive();
        if (_selectedKey == "dedicated" && ded) return "dedicated";
        if (_selectedKey == "standard" && std) return "standard";
        if (ded && !std) return "dedicated";
        if (std) return "standard";
        if (ded) return "dedicated";
        return null;
    }

    public bool IsConnected() => ResolveEffectiveKey() is not null;

    public async Task<(bool Ok, string RawJson, string Error)> SendAsync(string method, object? parameters)
    {
        string? key = ResolveEffectiveKey();
        if (key == "dedicated")
        {
            var r = await _callDedicated(method, parameters);
            return (r.Ok, r.RawJson, r.ErrorMessage);
        }
        if (key == "standard")
        {
            var r = await _callStandard(method, parameters);
            return (r.Ok, r.RawJson, r.ErrorMessage);
        }
        return (false, "", "Runtime IPC 未连接（请先启动标准游戏实例或 BF1 Dedicated 专用服实例）");
    }
}

public sealed class MainViewModel : ObservableObject, IDisposable
{
    private readonly FrostIpcClient _ipc = new();
    private readonly LauncherService _launcher;
    private readonly ModRegistryService _modRegistry;
    private readonly OfflineEnvironmentService _envService;
    private readonly DispatcherTimer _pollTimer;
    private readonly DispatcherTimer _logSearchDebounceTimer;
    private readonly List<LogDisplayRow> _launcherLogs = [];
    private readonly List<LogDisplayRow> _runtimeLogs = [];
    private readonly List<LoadedModDto> _runtimeLoadedMods = [];

    private bool _disposed;
    private bool _polling;
    private int _targetGamePid;
    private DateTime _lastOfflineLaunchUtc = DateTime.MinValue;
    private bool _earlyExitChecked;
    private bool _suppressSettingsSave;
    private long _lastRuntimeLogSize = -1;
    private bool _lastRuntimeLogTruncated;

    public event Action? RequestBrowseGameDirectory;
    public event Action? RequestImportDatapack;
    public event Action? LogsUpdated;

    public bool IsDevMode { get; }
    public DedicatedInstanceViewModel Dedicated { get; }
    public string ActiveModDataRoot => _modRegistry.ModDataRoot;
    public string ActiveSharedAssetsRoot => StateMigrationService.ResolveStore(_launcher.RepoRoot, _envService.LoadSettings());
    private string VerificationCacheRoot => ModStateService.DefaultVerificationCacheRoot(ActiveModDataRoot);

    private bool CanMaintainMods()
    {
        if (IsBusy || IsGameRunning || Dedicated.IsRunning || Dedicated.IsBusy)
        {
            SetFeedback("请先停止游戏和专服并等待当前操作完成", "warning");
            return false;
        }
        try
        {
            StateMigrationService.ValidateRoots(_modRegistry, ActiveSharedAssetsRoot, GameDirectory, _envService.DatapackDir);
            return true;
        }
        catch (Exception ex) { SetFeedback(ex.Message, "error"); return false; }
    }

    public async Task ManageStateAsync(string operation, string? modId = null)
    {
        if (!CanMaintainMods()) return;
        IsBusy = true;
        try
        {
            var store = ActiveSharedAssetsRoot;
            var service = new StateMigrationService(_launcher, _modRegistry.ModsDirectory, store);
            var owner = Application.Current.MainWindow;
            if (operation == "backup")
            {
                string destination = Path.Combine(_launcher.RepoRoot, "backups", $"mods-data-{DateTime.Now:yyyyMMdd-HHmmss-fff}");
                if (!ModStateService.ValidateStateDirNotProtected(destination, [GameDirectory, _envService.DatapackDir], out var error))
                    throw new IOException(error);
                await service.BackupUserState(destination);
                MessageBox.Show(owner, destination, "备份已保存");
                return;
            }
            if (operation == "reset" && modId != null)
            {
                if (MessageBox.Show(owner, $"删除 {modId} 的配置、方案和所有运行数据？建议先备份。\n安装文件和启用状态会保留。",
                    "重置模组数据", MessageBoxButton.YesNo, MessageBoxImage.Warning, MessageBoxResult.No) != MessageBoxResult.Yes) return;
                await service.ResetModUserState(modId);
            }
            else return;
            await RefreshModCatalogInBackgroundAsync();
            SetFeedback("模组数据已更新", "success");
        }
        catch (Exception ex) { AddLog("ERR", ex.Message); SetFeedback(ex.Message, "error"); }
        finally { IsBusy = false; }
    }

    public MainViewModel() : this(App.IsDevMode)
    {
    }

    public MainViewModel(bool devMode)
    {
        IsDevMode = devMode;
        _launcher = new LauncherService();
        _modRegistry = new ModRegistryService(_launcher.RepoRoot);
        _envService = new OfflineEnvironmentService(_launcher.RepoRoot, devMode: devMode);
        Dedicated = new DedicatedInstanceViewModel(
            _launcher,
            _envService,
            _modRegistry,
            () => GameDirectory,
            () => EnvironmentSnapshot,
            devMode,
            AddLog);

        LoadPersistedSettings();
        ThemeService.ApplyThemeAndAccent(_themePreference, _accentColorHex);
        _isOobeVisible = !_oobeCompleted;

        ToggleThemeCommand = new RelayCommand(ToggleTheme);
        SelectAccentPresetCommand = new RelayCommand(p =>
        {
            if (p is string hex) AccentColorHex = hex;
        });
        OobeNextCommand = new RelayCommand(() =>
        {
            if (OobeStep < 2) OobeStep++;
            else CompleteOobe();
        });
        OobeBackCommand = new RelayCommand(() =>
        {
            if (OobeStep > 0) OobeStep--;
        });
        CompleteOobeCommand = new RelayCommand(CompleteOobe);
        ReplayOobeCommand = new RelayCommand(() =>
        {
            OobeStep = 0;
            OobeDatapackFeedback = "";
            IsOobeVisible = true;
        });
        RefreshInstancesCommand = new AsyncRelayCommand(RefreshInstancesAsync, () => !IsBusy);
        StopInstanceCommand = new AsyncRelayCommand(StopInstanceAsync, () => !IsBusy && SelectedInstance is not null);
        PrimaryActionCommand = new AsyncRelayCommand(ExecutePrimaryActionAsync, () => CanExecutePrimaryAction);
        ForceLaunchCommand = new AsyncRelayCommand(() => LaunchOfflineAsync(forceLaunch: true), () => CanForceLaunch);
        SwitchToVanillaCommand = new AsyncRelayCommand(SwitchToVanillaAsync, () => ShowSwitchToVanilla && !IsBusy && !IsGameRunning);
        AutoDetectGameDirCommand = new RelayCommand(AutoDetectGameDirectory, () => !IsBusy);
        QuarantineForeignFilesCommand = new AsyncRelayCommand(QuarantineForeignFilesAsync, () => HasForeignFiles && !IsBusy && !IsGameRunning);
        DismissFeedbackCommand = new RelayCommand(() => FeedbackMessage = "");

        RefreshModsCommand = new AsyncRelayCommand(RefreshModsAsync, () => !IsBusy);
        OpenModsFolderCommand = new RelayCommand(OpenModsFolder);

        ClearCurrentLogsCommand = new AsyncRelayCommand(ClearCurrentLogsAsync, () => !IsBusy);
        RefreshRuntimeLogsCommand = new AsyncRelayCommand(LoadRuntimeLogsAsync, () => !IsBusy);

        AttachRuntimeCommand = new AsyncRelayCommand(AttachRuntimeAsync, () => !IsBusy);
        EjectRuntimeCommand = new AsyncRelayCommand(EjectRuntimeAsync, () => !IsBusy && IsRuntimeConnected);
        RefreshAllCommand = new AsyncRelayCommand(RefreshAllAsync, () => !IsBusy);

        RunRaycastCommand = new AsyncRelayCommand(RunRaycastAsync, () => IsRuntimeConnected && !IsBusy);
        RestoreWorldCommand = new AsyncRelayCommand(RestoreWorldAsync, () => IsRuntimeConnected && !IsBusy);
        ProbeRttiCommand = new AsyncRelayCommand(ProbeRttiAsync, () => IsRuntimeConnected && !IsBusy);
        DumpTypeInfoCommand = new AsyncRelayCommand(DumpTypeInfoAsync, () => IsRuntimeConnected && !IsBusy);
        OpenDumpsFolderCommand = new RelayCommand(OpenDumpsFolder);
        FetchModDiagnosticsCommand = new AsyncRelayCommand(FetchModDiagnosticsAsync, () => IsRuntimeConnected && !IsBusy);
        SendRawIpcCommand = new AsyncRelayCommand(SendRawIpcAsync, () => IsRuntimeConnected && !IsBusy);

        _logSearchDebounceTimer = new DispatcherTimer { Interval = TimeSpan.FromMilliseconds(90) };
        _logSearchDebounceTimer.Tick += (_, _) =>
        {
            _logSearchDebounceTimer.Stop();
            RebuildFilteredLogs();
        };

        _pollTimer = new DispatcherTimer { Interval = TimeSpan.FromMilliseconds(1500) };
        _pollTimer.Tick += async (_, _) =>
        {
            if (!IsBusy) await PollRuntimeStatusAsync();
            await Dedicated.PollAsync();
        };
    }

    private bool _initialized;
    private string _startupStatus = "正在检查游戏环境…";
    public string StartupStatus
    {
        get => _startupStatus;
        private set
        {
            if (SetProperty(ref _startupStatus, value)) OnPropertyChanged(nameof(IsStarting));
        }
    }
    public bool IsStarting => StartupStatus.Length > 0;

    public async Task InitializeAsync()
    {
        if (_initialized || _disposed) return;
        _initialized = true;
        try
        {
            await RefreshEnvironmentAsync();
            if (_disposed) return;
            StartupStatus = "正在检查模组与依赖…";
            await RefreshModCatalogInBackgroundAsync();
            if (_disposed) return;
            StartupStatus = "正在检测运行中的游戏…";
            await PollRuntimeStatusAsync();
            if (_disposed) return;
            AddLog("INFO", IsDevMode ? "启动器已就绪（--dev-mode：使用独立的开发数据包目录，仍须通过可信校验）" : "启动器已就绪");
            if (!IsDevMode) _ = SyncTrustedCatalogOnStartupAsync();
        }
        catch (Exception ex)
        {
            AddLog("ERR", $"初始化失败：{ex.Message}");
            SetFeedback("初始化失败，请查看日志。", "error");
        }
        finally
        {
            StartupStatus = "";
            IsBusy = false;
            if (!_disposed) _pollTimer.Start();
        }
    }

    private async Task SyncTrustedCatalogOnStartupAsync()
    {
        try
        {
            var res = await _envService.RefreshTrustedCatalogAsync();
            if (_disposed) return;
            if (res.Ok)
            {
                AddLog("INFO", res.Message);
                if (!IsBusy) await RefreshEnvironmentAsync();
            }
            else
            {
                AddLog("WARN", res.Message);
            }
        }
        catch (Exception ex)
        {
            if (!_disposed) AddLog("WARN", $"同步可信数据包记录失败：{ex.Message}");
        }
    }

    // ==================== Theme, Personalization & OOBE ====================

    public const string DatapackDownloadUrl = "https://pan.quark.cn/s/42bee841e273";
    public const string DatapackExtractCode = "暂无";
    public const string AuthorBilibiliUrl = "https://space.bilibili.com/519603070";

    public IReadOnlyList<AccentColorPreset> AccentPresets => ThemeService.Presets;

    private AppThemePreference _themePreference = AppThemePreference.Dark;
    public AppThemePreference ThemePreference
    {
        get => _themePreference;
        set
        {
            if (SetProperty(ref _themePreference, value))
            {
                ThemeService.ApplyThemeAndAccent(value, _accentColorHex);
                SavePersistedSettings();
                NotifyThemePropertiesChanged();
            }
        }
    }

    public bool IsDarkThemeSelected
    {
        get => ThemePreference == AppThemePreference.Dark;
        set { if (value) ThemePreference = AppThemePreference.Dark; }
    }

    public bool IsLightThemeSelected
    {
        get => ThemePreference == AppThemePreference.Light;
        set { if (value) ThemePreference = AppThemePreference.Light; }
    }

    public bool IsSystemThemeSelected
    {
        get => ThemePreference == AppThemePreference.System;
        set { if (value) ThemePreference = AppThemePreference.System; }
    }

    public bool IsLightTheme => ThemeService.IsLightTheme;

    private string _accentColorHex = ThemeService.DefaultAccentHex;
    public string AccentColorHex
    {
        get => _accentColorHex;
        set
        {
            string norm = ThemeService.NormalizeHex(value);
            if (SetProperty(ref _accentColorHex, norm))
            {
                _customAccentInput = norm;
                OnPropertyChanged(nameof(CustomAccentInput));
                ThemeService.ApplyThemeAndAccent(_themePreference, norm);
                SavePersistedSettings();
            }
        }
    }

    private string _customAccentInput = ThemeService.DefaultAccentHex;
    public string CustomAccentInput
    {
        get => _customAccentInput;
        set
        {
            if (SetProperty(ref _customAccentInput, value ?? ""))
            {
                if (ThemeService.TryParseHexColor(_customAccentInput, out _))
                {
                    string norm = ThemeService.NormalizeHex(_customAccentInput);
                    if (!string.Equals(_accentColorHex, norm, StringComparison.OrdinalIgnoreCase))
                    {
                        _accentColorHex = norm;
                        OnPropertyChanged(nameof(AccentColorHex));
                        ThemeService.ApplyThemeAndAccent(_themePreference, norm);
                        SavePersistedSettings();
                    }
                }
            }
        }
    }

    public string ThemeToggleGlyph => IsLightTheme ? "\uE708" : "\uE706";
    public string ThemeToggleLabel => IsLightTheme ? "深色" : "浅色";
    public string ThemeToggleTooltip => IsLightTheme ? "切换至深色外观" : "切换至浅色外观";

    private void ToggleTheme()
        => ThemePreference = IsLightTheme ? AppThemePreference.Dark : AppThemePreference.Light;

    private void NotifyThemePropertiesChanged()
    {
        OnPropertyChanged(nameof(IsLightTheme));
        OnPropertyChanged(nameof(IsDarkThemeSelected));
        OnPropertyChanged(nameof(IsLightThemeSelected));
        OnPropertyChanged(nameof(IsSystemThemeSelected));
        OnPropertyChanged(nameof(ThemeToggleGlyph));
        OnPropertyChanged(nameof(ThemeToggleLabel));
        OnPropertyChanged(nameof(ThemeToggleTooltip));
        OnPropertyChanged(nameof(IsGameRunning));
        OnPropertyChanged(nameof(FeedbackTone));
        RebuildFilteredLogs();
    }

    // OOBE (First-launch onboarding)
    private bool _oobeCompleted;
    private bool _isOobeVisible;
    public bool IsOobeVisible
    {
        get => _isOobeVisible;
        set => SetProperty(ref _isOobeVisible, value);
    }

    private int _oobeStep;
    public int OobeStep
    {
        get => _oobeStep;
        set
        {
            int clamped = Math.Clamp(value, 0, 2);
            if (SetProperty(ref _oobeStep, clamped))
            {
                OnPropertyChanged(nameof(IsOobeStep0));
                OnPropertyChanged(nameof(IsOobeStep1));
                OnPropertyChanged(nameof(IsOobeStep2));
            }
        }
    }

    public bool IsOobeStep0 => OobeStep == 0;
    public bool IsOobeStep1 => OobeStep == 1;
    public bool IsOobeStep2 => OobeStep == 2;

    private string _oobeDatapackFeedback = "";
    public string OobeDatapackFeedback
    {
        get => _oobeDatapackFeedback;
        set => SetProperty(ref _oobeDatapackFeedback, value);
    }

    private void CompleteOobe()
    {
        _oobeCompleted = true;
        SavePersistedSettings();
        IsOobeVisible = false;
    }

    public bool IsDatapackImported => EnvironmentSnapshot.IsDatapackImported;

    private AppPage _selectedPage = AppPage.Home;
    public AppPage SelectedPage
    {
        get => _selectedPage;
        set
        {
            if (SetProperty(ref _selectedPage, value))
            {
                if (value == AppPage.Tools && RefreshInstancesCommand.CanExecute(null))
                    RefreshInstancesCommand.Execute(null);
                if (value == AppPage.Logs && LogSourceIndex == 1)
                {
                    _ = LoadRuntimeLogsAsync();
                }
            }
        }
    }

    private bool _isBusy = true;
    public bool IsBusy
    {
        get => _isBusy;
        private set
        {
            if (SetProperty(ref _isBusy, value))
            {
                RaiseAllCanExecute();
            }
        }
    }

    // ==================== Unified Status Pill ====================

    private bool _isGameRunning;
    public bool IsGameRunning
    {
        get => _isGameRunning;
        private set
        {
            if (SetProperty(ref _isGameRunning, value))
            {
                OnPropertyChanged(nameof(PrimaryActionLabel));
                OnPropertyChanged(nameof(CanExecutePrimaryAction));
                OnPropertyChanged(nameof(CanForceLaunch));
                OnPropertyChanged(nameof(ShowForceLaunchAction));
                OnPropertyChanged(nameof(HeroSubtitle));
                OnPropertyChanged(nameof(RuntimeHoverSummary));
                OnPropertyChanged(nameof(RuntimeHoverDetail));
                RaiseAllCanExecute();
            }
        }
    }

    private string _gameProcessName = "";
    public string GameProcessName
    {
        get => _gameProcessName;
        private set
        {
            if (SetProperty(ref _gameProcessName, value))
            {
                OnPropertyChanged(nameof(RuntimeHoverDetail));
            }
        }
    }

    private int _gamePid;
    public int GamePid
    {
        get => _gamePid;
        private set
        {
            if (SetProperty(ref _gamePid, value))
            {
                OnPropertyChanged(nameof(RuntimeHoverSummary));
                OnPropertyChanged(nameof(RuntimeHoverDetail));
            }
        }
    }

    private bool _isRuntimeConnected;
    public bool IsRuntimeConnected
    {
        get => _isRuntimeConnected;
        private set
        {
            if (SetProperty(ref _isRuntimeConnected, value))
            {
                OnPropertyChanged(nameof(RuntimeHoverSummary));
                OnPropertyChanged(nameof(RuntimeHoverDetail));
                OnPropertyChanged(nameof(RuntimeInfoSummary));
                RaiseAllCanExecute();
            }
        }
    }

    private RuntimeStatusDto? _runtimeStatus;
    public RuntimeStatusDto? RuntimeStatus
    {
        get => _runtimeStatus;
        private set
        {
            if (SetProperty(ref _runtimeStatus, value))
            {
                OnPropertyChanged(nameof(RuntimeHoverSummary));
                OnPropertyChanged(nameof(RuntimeHoverDetail));
                OnPropertyChanged(nameof(RuntimeInfoSummary));
            }
        }
    }

    public string StatusModeText => EnvironmentSnapshot.Mode switch
    {
        GameEnvironmentMode.OfflineReady => "离线版",
        GameEnvironmentMode.Vanilla => "原版",
        GameEnvironmentMode.MixedOrIncomplete => "待修复",
        _ => "未配置"
    };

    public string RuntimeHoverSummary
    {
        get
        {
            if (IsRuntimeConnected && RuntimeStatus is not null)
            {
                return RuntimeStatus.LoadedMods > 0
                    ? $"Runtime 已连接 · {RuntimeStatus.LoadedMods} 个模组"
                    : $"Runtime 已连接 · PID {RuntimeStatus.Pid}";
            }
            return IsGameRunning ? "Runtime 未连接" : "Runtime 待机";
        }
    }

    public string RuntimeHoverDetail
    {
        get
        {
            var sb = new StringBuilder();
            sb.Append($"环境：{StatusModeText}");
            if (!string.IsNullOrEmpty(StorefrontTag)) sb.Append($" ({StorefrontTag})");
            sb.AppendLine();
            sb.AppendLine(IsGameRunning ? $"进程：{GameProcessName} (PID {GamePid})" : "进程：未运行");
            if (IsRuntimeConnected && RuntimeStatus is not null)
            {
                sb.Append($"Runtime：v{RuntimeStatus.Version} · Hook {RuntimeStatus.ActiveHooks} · 模组 {RuntimeStatus.LoadedMods}");
            }
            else
            {
                sb.Append("Runtime：未连接");
            }
            return sb.ToString();
        }
    }

    public string RuntimeInfoSummary
    {
        get
        {
            if (!IsRuntimeConnected || RuntimeStatus is null)
            {
                return "当前未连接到游戏运行时";
            }
            string hashShort = RuntimeStatus.Sha256.Length >= 12
                ? RuntimeStatus.Sha256[..12]
                : RuntimeStatus.Sha256;
            return $"v{RuntimeStatus.Version}  ·  PID {RuntimeStatus.Pid}  ·  Hook {RuntimeStatus.ActiveHooks}  ·  已加载模组 {RuntimeStatus.LoadedMods}  ·  镜像 {hashShort}";
        }
    }

    // ==================== Home & Environment ====================

    private Bf1EnvironmentSnapshot _environmentSnapshot = new();
    public Bf1EnvironmentSnapshot EnvironmentSnapshot
    {
        get => _environmentSnapshot;
        private set
        {
            if (SetProperty(ref _environmentSnapshot, value))
            {
                OnPropertyChanged(nameof(StatusModeText));
                OnPropertyChanged(nameof(RuntimeHoverDetail));
                OnPropertyChanged(nameof(StorefrontTag));
                OnPropertyChanged(nameof(HeroSubtitle));
                OnPropertyChanged(nameof(PrimaryActionLabel));
                OnPropertyChanged(nameof(CanExecutePrimaryAction));
                OnPropertyChanged(nameof(ShowSwitchToVanilla));
                OnPropertyChanged(nameof(ShowForceLaunchAction));
                OnPropertyChanged(nameof(CanForceLaunch));
                OnPropertyChanged(nameof(DatapackStatusText));
                OnPropertyChanged(nameof(DatapackButtonLabel));
                OnPropertyChanged(nameof(IsDatapackImported));
                OnPropertyChanged(nameof(ShowBackupRow));
                OnPropertyChanged(nameof(VanillaBackupStatusText));
                OnPropertyChanged(nameof(HasForeignFiles));
                OnPropertyChanged(nameof(ForeignFilesSummary));
                RaiseAllCanExecute();
            }
        }
    }

    private string _gameDirectory = "";
    public string GameDirectory
    {
        get => _gameDirectory;
        set
        {
            string trimmed = (value ?? "").Trim();
            if (SetProperty(ref _gameDirectory, trimmed))
            {
                OnPropertyChanged(nameof(GameDirectoryDisplay));
                SavePersistedSettings();
                RefreshEnvironmentSnapshot(logErrors: false);
            }
        }
    }

    public string GameDirectoryDisplay =>
        string.IsNullOrWhiteSpace(GameDirectory) ? "未选择" : GameDirectory;

    public string StorefrontTag =>
        EnvironmentSnapshot.IsValidBf1Directory &&
        !string.IsNullOrWhiteSpace(EnvironmentSnapshot.Storefront) &&
        EnvironmentSnapshot.Storefront != "未知"
            ? EnvironmentSnapshot.Storefront
            : "";

    public string HeroSubtitle
    {
        get
        {
            if (IsGameRunning)
            {
                return IsRuntimeConnected ? "游戏运行中 · 模组运行时已连接" : "游戏运行中";
            }

            return EnvironmentSnapshot.Mode switch
            {
                GameEnvironmentMode.NotConfigured => "请选择《战地 1》游戏目录开始配置",
                GameEnvironmentMode.InvalidDirectory => "所选目录中未找到 bf1.exe",
                GameEnvironmentMode.Vanilla => "尚未导入离线数据包，导入后即可启动离线版",
                GameEnvironmentMode.MixedOrIncomplete => "离线数据包不完整，请重新导入",
                GameEnvironmentMode.OfflineReady => HasFatalModErrors
                    ? "存在模组依赖或冲突错误，请先在模组页处理"
                    : HasSemanticModConflicts
                        ? "存在模组冲突，可调整模组或强制启动"
                        : EnabledModCount > 0
                            ? $"离线版已就绪 · 已启用 {EnabledModCount} 个模组"
                            : "离线版已就绪",
                _ => ""
            };
        }
    }

    public string PrimaryActionLabel => EnvironmentSnapshot.Mode switch
    {
        GameEnvironmentMode.NotConfigured or GameEnvironmentMode.InvalidDirectory => "选择游戏目录",
        GameEnvironmentMode.Vanilla or GameEnvironmentMode.MixedOrIncomplete => "导入数据包",
        GameEnvironmentMode.OfflineReady => IsGameRunning ? "游戏运行中" : "启动离线版",
        _ => "开始配置"
    };

    public bool CanExecutePrimaryAction
    {
        get
        {
            if (IsBusy) return false;
            return EnvironmentSnapshot.Mode switch
            {
                GameEnvironmentMode.NotConfigured or GameEnvironmentMode.InvalidDirectory => true,
                GameEnvironmentMode.Vanilla => !IsGameRunning,
                GameEnvironmentMode.MixedOrIncomplete => !IsGameRunning,
                GameEnvironmentMode.OfflineReady => !IsGameRunning && !HasFatalModErrors && !HasSemanticModConflicts,
                _ => false
            };
        }
    }

    public bool ShowSwitchToVanilla => false;

    public bool ShowForceLaunchAction =>
        EnvironmentSnapshot.Mode == GameEnvironmentMode.OfflineReady &&
        !IsGameRunning &&
        !HasFatalModErrors &&
        HasSemanticModConflicts;

    public bool CanForceLaunch =>
        !IsBusy && ShowForceLaunchAction;

    public string DatapackStatusText => EnvironmentSnapshot.IsDatapackImported
        ? (string.IsNullOrWhiteSpace(EnvironmentSnapshot.DatapackDisplayName) || EnvironmentSnapshot.DatapackDisplayName == "未导入"
            ? "已导入"
            : EnvironmentSnapshot.DatapackDisplayName)
        : "未导入";

    public string DatapackButtonLabel => EnvironmentSnapshot.IsDatapackImported ? "重新导入" : "导入";

    public bool ShowBackupRow => EnvironmentSnapshot.IsValidBf1Directory && (EnvironmentSnapshot.HasVanillaBackup || EnvironmentSnapshot.IsDatapackImported);

    public string VanillaBackupStatusText => string.IsNullOrWhiteSpace(EnvironmentSnapshot.VanillaBackupSummary)
        ? "只读挂载（无需备份）"
        : EnvironmentSnapshot.VanillaBackupSummary;

    public bool HasForeignFiles => EnvironmentSnapshot.ForeignFiles.Count > 0;

    public string ForeignFilesSummary => EnvironmentSnapshot.ForeignFiles.Count == 0
        ? ""
        : $"检测到 {EnvironmentSnapshot.ForeignFiles.Count} 个非托管文件：{string.Join("、", EnvironmentSnapshot.ForeignFiles.Take(4))}" +
          (EnvironmentSnapshot.ForeignFiles.Count > 4 ? " 等" : "");

    // Offline player identity
    private string _credentialsPlayerName = "FrostPlayer";
    public string CredentialsPlayerName
    {
        get => _credentialsPlayerName;
        set => SetProperty(ref _credentialsPlayerName, value);
    }

    // Inline feedback banner
    private string _feedbackMessage = "";
    public string FeedbackMessage
    {
        get => _feedbackMessage;
        set => SetProperty(ref _feedbackMessage, value);
    }

    private string _feedbackTone = "muted";
    public string FeedbackTone
    {
        get => _feedbackTone;
        set => SetProperty(ref _feedbackTone, value);
    }

    // ==================== Mods (.fcmod only) ====================

    public ObservableCollection<ModPackageItem> Mods { get; } = [];
    public ObservableCollection<ConflictDiagnostic> ConflictAlerts { get; } = [];

    private bool _hasFatalModErrors;
    public bool HasFatalModErrors
    {
        get => _hasFatalModErrors;
        private set
        {
            if (SetProperty(ref _hasFatalModErrors, value))
            {
                OnPropertyChanged(nameof(HeroSubtitle));
                OnPropertyChanged(nameof(CanExecutePrimaryAction));
                OnPropertyChanged(nameof(ShowForceLaunchAction));
                OnPropertyChanged(nameof(CanForceLaunch));
                OnPropertyChanged(nameof(HasModAttention));
                RaiseAllCanExecute();
            }
        }
    }

    private bool _hasSemanticModConflicts;
    public bool HasSemanticModConflicts
    {
        get => _hasSemanticModConflicts;
        private set
        {
            if (SetProperty(ref _hasSemanticModConflicts, value))
            {
                OnPropertyChanged(nameof(HeroSubtitle));
                OnPropertyChanged(nameof(CanExecutePrimaryAction));
                OnPropertyChanged(nameof(ShowForceLaunchAction));
                OnPropertyChanged(nameof(CanForceLaunch));
                OnPropertyChanged(nameof(HasModAttention));
                RaiseAllCanExecute();
            }
        }
    }

    public bool HasModAttention => HasFatalModErrors || HasSemanticModConflicts;

    public int EnabledModCount => Mods.Count(m => m.IsEnabled && !m.IsAutoYielded);

    public string ModSummaryText => Mods.Count == 0
        ? "尚未安装模组"
        : $"共 {Mods.Count} 个 · 已启用 {EnabledModCount} 个";

    public string ModNavBadgeText => Mods.Count > 0 ? Mods.Count.ToString(CultureInfo.InvariantCulture) : "";

    // ==================== Logs ====================

    private IReadOnlyList<LogDisplayRow> _filteredLogs = [];
    public IReadOnlyList<LogDisplayRow> FilteredLogs
    {
        get => _filteredLogs;
        private set
        {
            if (SetProperty(ref _filteredLogs, value))
            {
                LogsUpdated?.Invoke();
            }
        }
    }

    private int _logSourceIndex;
    public int LogSourceIndex
    {
        get => _logSourceIndex;
        set
        {
            if (SetProperty(ref _logSourceIndex, value))
            {
                if (value == 1) _ = LoadRuntimeLogsAsync();
                else RebuildFilteredLogs();
                OnPropertyChanged(nameof(IsLauncherLogSource));
                OnPropertyChanged(nameof(IsRuntimeLogSource));
            }
        }
    }

    public bool IsLauncherLogSource
    {
        get => LogSourceIndex == 0;
        set { if (value) LogSourceIndex = 0; }
    }

    public bool IsRuntimeLogSource
    {
        get => LogSourceIndex == 1;
        set { if (value) LogSourceIndex = 1; }
    }

    private string _logSearchText = "";
    public string LogSearchText
    {
        get => _logSearchText;
        set
        {
            if (SetProperty(ref _logSearchText, value ?? ""))
            {
                _logSearchDebounceTimer.Stop();
                _logSearchDebounceTimer.Start();
            }
        }
    }

    private string _selectedLogLevel = "全部";
    public string SelectedLogLevel
    {
        get => _selectedLogLevel;
        set
        {
            if (SetProperty(ref _selectedLogLevel, value ?? "全部"))
            {
                RebuildFilteredLogs();
            }
        }
    }

    public IReadOnlyList<string> LogLevelOptions { get; } = ["全部", "信息", "警告", "错误"];

    private int _logRollingLimit = 500;
    public int LogRollingLimit
    {
        get => _logRollingLimit;
        set
        {
            if (SetProperty(ref _logRollingLimit, value))
            {
                TrimLauncherLogToLimit();
                if (LogSourceIndex == 1) _ = LoadRuntimeLogsAsync();
                else RebuildFilteredLogs();
            }
        }
    }

    public IReadOnlyList<int> LogRollingLimitOptions { get; } = [200, 500, 1000];

    private bool _autoScrollLogs = true;
    public bool AutoScrollLogs
    {
        get => _autoScrollLogs;
        set => SetProperty(ref _autoScrollLogs, value);
    }

    private string _logCountSummary = "共 0 条";
    public string LogCountSummary
    {
        get => _logCountSummary;
        private set => SetProperty(ref _logCountSummary, value);
    }

    // ==================== Advanced & Developer ====================

    private string _launchArgs = "";
    public string LaunchArgs
    {
        get => _launchArgs;
        set
        {
            if (SetProperty(ref _launchArgs, value ?? ""))
            {
                SavePersistedSettings();
            }
        }
    }

    // Raycast
    private string _raycastMaxDistance = "500";
    public string RaycastMaxDistance
    {
        get => _raycastMaxDistance;
        set => SetProperty(ref _raycastMaxDistance, value);
    }

    private string _raycastFlags = "16";
    public string RaycastFlags
    {
        get => _raycastFlags;
        set => SetProperty(ref _raycastFlags, value);
    }

    private string _raycastResultText = "尚未执行检测";
    public string RaycastResultText
    {
        get => _raycastResultText;
        private set => SetProperty(ref _raycastResultText, value);
    }

    // World Restore
    private bool _restoreClearRules = true;
    public bool RestoreClearRules
    {
        get => _restoreClearRules;
        set => SetProperty(ref _restoreClearRules, value);
    }

    private string _worldRestoreResultText = "";
    public string WorldRestoreResultText
    {
        get => _worldRestoreResultText;
        private set => SetProperty(ref _worldRestoreResultText, value);
    }

    // RTTI
    private string _rttiSummaryText = "尚未扫描";
    public string RttiSummaryText
    {
        get => _rttiSummaryText;
        private set => SetProperty(ref _rttiSummaryText, value);
    }

    // Runtime Mod Diagnostics
    private string _runtimeDiagnosticsSummary = "尚未获取";
    public string RuntimeDiagnosticsSummary
    {
        get => _runtimeDiagnosticsSummary;
        private set => SetProperty(ref _runtimeDiagnosticsSummary, value);
    }

    public ObservableCollection<RuntimeModDiagnosticEntryDto> RuntimeDiagnosticMods { get; } = [];
    public ObservableCollection<RuntimeConflictEntryDto> RuntimeDiagnosticConflicts { get; } = [];

    // Raw IPC Console
    private string _rawIpcMethod = "status";
    public string RawIpcMethod
    {
        get => _rawIpcMethod;
        set => SetProperty(ref _rawIpcMethod, value);
    }

    private string _rawIpcParams = "{}";
    public string RawIpcParams
    {
        get => _rawIpcParams;
        set => SetProperty(ref _rawIpcParams, value);
    }

    private string _rawIpcResponse = "";
    public string RawIpcResponse
    {
        get => _rawIpcResponse;
        private set => SetProperty(ref _rawIpcResponse, value);
    }

    // ==================== Commands ====================

    public RelayCommand ToggleThemeCommand { get; }
    public RelayCommand SelectAccentPresetCommand { get; }
    public RelayCommand OobeNextCommand { get; }
    public RelayCommand OobeBackCommand { get; }
    public RelayCommand CompleteOobeCommand { get; }
    public RelayCommand ReplayOobeCommand { get; }
    public AsyncRelayCommand PrimaryActionCommand { get; }
    public AsyncRelayCommand ForceLaunchCommand { get; }
    public AsyncRelayCommand SwitchToVanillaCommand { get; }
    public RelayCommand AutoDetectGameDirCommand { get; }
    public AsyncRelayCommand QuarantineForeignFilesCommand { get; }
    public RelayCommand DismissFeedbackCommand { get; }

    public AsyncRelayCommand RefreshModsCommand { get; }
    public RelayCommand OpenModsFolderCommand { get; }

    public AsyncRelayCommand ClearCurrentLogsCommand { get; }
    public AsyncRelayCommand RefreshRuntimeLogsCommand { get; }

    public AsyncRelayCommand AttachRuntimeCommand { get; }
    public AsyncRelayCommand EjectRuntimeCommand { get; }
    public AsyncRelayCommand RefreshAllCommand { get; }

    public AsyncRelayCommand RunRaycastCommand { get; }
    public AsyncRelayCommand RestoreWorldCommand { get; }
    public AsyncRelayCommand ProbeRttiCommand { get; }
    public AsyncRelayCommand DumpTypeInfoCommand { get; }
    public RelayCommand OpenDumpsFolderCommand { get; }
    public AsyncRelayCommand FetchModDiagnosticsCommand { get; }
    public AsyncRelayCommand SendRawIpcCommand { get; }

    // ==================== Public Operations (called from Views) ====================

    private bool _isImportingDatapack;
    public bool IsImportingDatapack
    {
        get => _isImportingDatapack;
        private set => SetProperty(ref _isImportingDatapack, value);
    }

    public async Task ImportDatapackFromPathAsync(string archivePath)
    {
        if (IsBusy || IsImportingDatapack || string.IsNullOrWhiteSpace(archivePath)) return;
        IsBusy = true;
        IsImportingDatapack = true;
        try
        {
            AddLog("INFO", $"正在导入离线数据包：{Path.GetFileName(archivePath)}");
            var res = await _envService.ImportDatapackAsync(archivePath);
            if (res.Ok)
            {
                AddLog("OK", "离线数据包导入完成");
                SetFeedback("离线数据包已导入", "success");
                OobeDatapackFeedback = "离线数据包已成功导入";
            }
            else
            {
                AddLog("ERR", res.Message);
                SetFeedback(res.Message, "error");
                OobeDatapackFeedback = res.Message;
            }
            RefreshEnvironmentSnapshot(logErrors: false);
        }
        catch (Exception ex) when (ex is System.IO.IOException or UnauthorizedAccessException)
        {
            OobeDatapackFeedback = $"无法读取数据包：{ex.Message}";
            AddLog("ERR", OobeDatapackFeedback);
            SetFeedback(OobeDatapackFeedback, "error");
        }
        finally
        {
            IsImportingDatapack = false;
            IsBusy = false;
        }
    }

    public bool SaveOfflinePlayerName()
    {
        if (string.IsNullOrWhiteSpace(GameDirectory))
        {
            SetFeedback("请先选择游戏目录", "warning");
            return false;
        }

        var res = _envService.SaveOfflinePlayerName(GameDirectory, CredentialsPlayerName);
        if (res.Ok)
        {
            AddLog("OK", res.Message);
            SetFeedback(res.Message, "success");
            RefreshEnvironmentSnapshot(logErrors: false);
            return true;
        }

        AddLog("ERR", res.Message);
        SetFeedback(res.Message, "error");
        return false;
    }

    private bool _isImportingMod;
    public bool IsImportingMod
    {
        get => _isImportingMod;
        private set => SetProperty(ref _isImportingMod, value);
    }

    private string _modImportTitle = "正在安装模组";
    public string ModImportTitle
    {
        get => _modImportTitle;
        private set => SetProperty(ref _modImportTitle, value);
    }

    private double _modImportProgress;
    public double ModImportProgress
    {
        get => _modImportProgress;
        private set => SetProperty(ref _modImportProgress, value);
    }

    private bool _modImportIndeterminate = true;
    public bool ModImportIndeterminate
    {
        get => _modImportIndeterminate;
        private set => SetProperty(ref _modImportIndeterminate, value);
    }

    private string _modImportStatus = "";
    public string ModImportStatus
    {
        get => _modImportStatus;
        private set => SetProperty(ref _modImportStatus, value);
    }

    public async Task InstallFcmodFilesAsync(IEnumerable<string> paths)
    {
        var list = paths.Where(p => !string.IsNullOrWhiteSpace(p)).ToList();
        if (list.Count == 0 || IsBusy || IsImportingDatapack) return;
        if (!CanMaintainMods()) return;
        var prior = _modRegistry.ReadEnabledModIdsStrict();
        if (prior.Status == EnabledSelectionStatus.Corrupt) { SetFeedback(prior.Error, "error"); return; }

        IsBusy = true;
        ModImportTitle = "正在安装模组";
        ModImportIndeterminate = true;
        ModImportProgress = 0;
        IsImportingMod = true;
        int installedCount = 0;
        var newlyInstalledIds = new List<string>();
        try
        {
            for (int i = 0; i < list.Count; i++)
            {
                string file = list[i];
                ModImportStatus = $"正在安装模组（{i + 1}/{list.Count}）：{Path.GetFileName(file)}";
                AddLog("INFO", ModImportStatus);
                var (ok, modId, _, err) = await Task.Run(() => _modRegistry.InstallFcmodArchive(file));
                if (ok)
                {
                    installedCount++;
                    newlyInstalledIds.Add(modId);
                    AddLog("OK", $"已安装模组：{modId}");
                }
                else
                {
                    AddLog("ERR", err);
                    SetFeedback(err, "error");
                }
            }

            if (newlyInstalledIds.Count > 0)
            {
                var enabled = _modRegistry.ReadEnabledModIds(out bool hasFile);
                if (!hasFile)
                {
                    foreach (var m in Mods.Where(x => x.IsEnabled)) enabled.Add(m.Id);
                }
                foreach (string id in newlyInstalledIds) enabled.Add(id);
                _modRegistry.SaveEnabledModIds(enabled);
                SetFeedback(installedCount == 1 ? $"已安装模组 {newlyInstalledIds[0]}" : $"已安装 {installedCount} 个模组", "success");
            }

            ModImportStatus = "正在刷新模组列表";
            await RefreshModCatalogInBackgroundAsync();
        }
        finally
        {
            IsImportingMod = false;
            IsBusy = false;
        }
    }

    public async Task ToggleModEnabledAsync(ModPackageItem mod)
    {
        try
        {
            StateMigrationService.ValidateRoots(_modRegistry, ActiveSharedAssetsRoot, GameDirectory, _envService.DatapackDir);
            _modRegistry.SaveEnabledModIds(Mods.Where(m => m.IsEnabled).Select(m => m.Id));
            AddLog("INFO", $"{(mod.IsEnabled ? "已启用" : "已禁用")}模组：{mod.Name}");
        }
        catch (Exception ex) { SetFeedback(ex.Message, "error"); }
        await RefreshModCatalogInBackgroundAsync();
    }

    public async Task ImportExternalAssetFilesAsync(IEnumerable<string> paths)
    {
        var list = paths.Where(p => !string.IsNullOrWhiteSpace(p)).ToList();
        if (list.Count == 0 || IsBusy || IsImportingDatapack) return;
        if (!CanMaintainMods()) return;

        IsBusy = true;
        ModImportTitle = "正在导入外部资产";
        ModImportIndeterminate = true;
        ModImportProgress = 0;
        IsImportingMod = true;
        int imported = 0;
        string sharedRoot = ActiveSharedAssetsRoot;
        var dispatcher = Application.Current?.Dispatcher;
        try
        {
            for (int i = 0; i < list.Count; i++)
            {
                string path = list[i];
                string fileName = Path.GetFileName(path);
                ModImportIndeterminate = true;
                ModImportProgress = 0;
                ModImportStatus = $"正在校验并导入资产（{i + 1}/{list.Count}）：{fileName}";
                AddLog("INFO", ModImportStatus);

                int idx = i;
                int totalCount = list.Count;
                var res = await Task.Run(() => ExternalAssetService.ImportArchive(
                    path,
                    sharedRoot,
                    verificationCacheRoot: VerificationCacheRoot,
                    consumerModsDir: _modRegistry.ModsDirectory,
                    progressCallback: (readBytes, totalBytes) =>
                    {
                        if (totalBytes == 0) return;
                        double pct = Math.Clamp(readBytes * 100.0 / totalBytes, 0.0, 100.0);
                        string sizeText = totalBytes >= 1024UL * 1024UL * 1024UL
                            ? $"{readBytes / (1024.0 * 1024.0 * 1024.0):0.00} / {totalBytes / (1024.0 * 1024.0 * 1024.0):0.00} GB"
                            : $"{readBytes / (1024.0 * 1024.0):0.0} / {totalBytes / (1024.0 * 1024.0):0.0} MB";
                        string status = $"正在导入资产（{idx + 1}/{totalCount}）：{fileName} · {pct:0}% ({sizeText})";
                        void Apply()
                        {
                            ModImportIndeterminate = false;
                            ModImportProgress = pct;
                            ModImportStatus = status;
                        }
                        if (dispatcher is not null && !dispatcher.CheckAccess())
                            dispatcher.BeginInvoke(Apply);
                        else
                            Apply();
                    }));

                if (res.Ok && res.Manifest is not null)
                {
                    imported++;
                    string note = res.AlreadyInstalled ? "（已存在可信版本，未原地覆盖）" : "";
                    AddLog("OK", $"已导入外部资产：{res.Manifest.AssetId} v{res.Manifest.Version} ({res.Manifest.Sha256[..12]}){note}");
                }
                else
                {
                    AddLog("ERR", $"导入外部资产失败 ({fileName}): {res.Error}");
                }
            }

            if (imported > 0)
            {
                ModImportIndeterminate = true;
                ModImportStatus = "正在刷新模组状态";
                SetFeedback($"已导入 {imported} 个外部资产", "success");
                await RefreshModCatalogInBackgroundAsync();
            }
            else
            {
                SetFeedback("外部资产导入失败，请查看日志详情", "error");
            }
        }
        finally
        {
            IsImportingMod = false;
            ModImportIndeterminate = true;
            ModImportProgress = 0;
            IsBusy = false;
        }
    }

    public async Task VerifyAndGcExternalAssetsAsync()
    {
        if (!CanMaintainMods()) return;
        string sharedRoot = ActiveSharedAssetsRoot;
        var (verifiedCount, failedCount, gcResult) = await Task.Run(() =>
        {
            string[] consumers = [_modRegistry.ModsDirectory];
            var refs = ExternalAssetService.CollectStoreReferencedAssets(sharedRoot, consumers);
            if (!refs.Ok) return (0, 0, new ExternalAssetGcResult { Error = refs.Error });
            var installed = ExternalAssetService.ListInstalledAssets(sharedRoot, VerificationCacheRoot);
            int ok = 0, fail = 0;
            foreach (var item in installed)
            {
                var vr = ExternalAssetService.VerifyInstalledAsset(
                    sharedRoot, item.Manifest.AssetId, item.Manifest.Sha256,
                    item.Manifest.Size, item.Manifest.TargetHostBuild, forceRehash: true, verificationCacheRoot: VerificationCacheRoot);
                if (vr.Status == ExternalAssetVerifyStatus.Ok) ok++;
                else fail++;
            }

            var gc = ExternalAssetService.GcUnreferencedAssets(sharedRoot, refs.ReferencedPairs,
                retainAllDueToUnproven: refs.UnprovenConsumers.Count > 0, consumers: consumers);
            gc.Warnings.AddRange(refs.UnprovenConsumers);
            return (ok, fail, gc);
        });

        foreach (var warning in gcResult.Warnings) AddLog("WARN", warning);
        if (!gcResult.Ok)
        {
            AddLog("ERR", gcResult.Error);
            SetFeedback("外部资产维护未完成，请查看日志", "error");
            return;
        }
        AddLog(failedCount == 0 ? "OK" : "WARN",
            $"外部资产重验完成：通过 {verifiedCount}，异常 {failedCount}；安全清理未引用版本 {gcResult.RemovedVersions} 个、暂存目录 {gcResult.RemovedStagingDirs} 个");
        SetFeedback(
            failedCount == 0
                ? $"外部资产校验通过 ({verifiedCount})，已清理 {gcResult.RemovedVersions} 个未引用版本"
                : $"发现 {failedCount} 个外部资产完整性异常，请检查日志",
            failedCount == 0 ? "success" : "warning");
        await RefreshModCatalogInBackgroundAsync();
    }

    public async Task UninstallModAsync(ModPackageItem mod)
    {
        if (IsGameRunning || Dedicated.IsRunning || mod.IsLoaded)
        {
            SetFeedback("模组正在运行中，请先退出游戏或停止 Dedicated 实例后再移除", "warning");
            return;
        }

        var (ok, err) = _modRegistry.UninstallMod(mod.Id);
        if (ok)
        {
            AddLog("OK", $"已移除模组：{mod.Name}");
            SetFeedback($"已移除模组 {mod.Name}", "success");
            await RefreshModCatalogInBackgroundAsync();
        }
        else
        {
            AddLog("ERR", err);
            SetFeedback(err, "error");
        }
    }

    public IReadOnlyList<ModRuntimeTarget> GetAvailableModRuntimeTargets()
    {
        var list = new List<ModRuntimeTarget>(2);
        if (Dedicated.IsRunning && !string.IsNullOrWhiteSpace(Dedicated.TrackedPipeName))
        {
            list.Add(new ModRuntimeTarget(
                "dedicated",
                $"BF1 Dedicated (PID {Dedicated.TrackedPid})",
                IsDedicated: true,
                Dedicated.TrackedPid,
                Dedicated.TrackedPipeName));
        }
        if (IsRuntimeConnected)
        {
            list.Add(new ModRuntimeTarget(
                "standard",
                GamePid > 0 ? $"BF1 标准实例 (PID {GamePid})" : "BF1 标准实例",
                IsDedicated: false,
                GamePid,
                _ipc.PipeName));
        }
        return list;
    }

    public (bool Ok, IModConfigProvider? Provider, ModConfigContext? Context, ModIpcTargetSession? TargetSession, string Error) PrepareModConfig(ModPackageItem mod)
    {
        try { StateMigrationService.ValidateRoots(_modRegistry, ActiveSharedAssetsRoot, GameDirectory, _envService.DatapackDir); }
        catch (Exception ex) { return (false, null, null, null, ex.Message); }
        var (ok, provider, err) = _modRegistry.CreateConfigProvider(mod);
        if (!ok || provider is null)
        {
            AddLog("ERR", err);
            return (false, null, null, null, err);
        }

        if (!ModStateService.TryResolveModDataDir(ActiveModDataRoot, mod.Id, ModDataKind.Root, "", out var modDataDir, out err, false) ||
            !ModStateService.TryResolveModDataDir(ActiveModDataRoot, mod.Id, ModDataKind.Logs, "", out var logsDir, out err, false) ||
            !ModStateService.TryResolveModDataDir(ActiveModDataRoot, mod.Id, ModDataKind.Cache, "", out var cacheDir, out err, false))
            return (false, null, null, null, err);
        string cfgDir = modDataDir;
        string defaultCfgPath = ModStateService.ResolveReadOnlyDefaultConfigPath(mod.ModDirectory, mod.Manifest?.ConfigFile);

        var session = new ModIpcTargetSession(
            GetAvailableModRuntimeTargets,
            () => IsRuntimeConnected,
            () => Dedicated.IsRunning && !string.IsNullOrWhiteSpace(Dedicated.TrackedPipeName),
            (method, parameters) => _ipc.CallRawAsync(method, parameters),
            (method, parameters) => Dedicated.CallRawIpcAsync(method, parameters),
            initialKey: (Dedicated.IsRunning && !IsRuntimeConnected) ? "dedicated" : null);

        var ctx = new ModConfigContext
        {
            ModId = mod.Id,
            ModName = mod.Name,
            ModDirectory = mod.ModDirectory,
            GameDirectory = GameDirectory,
            RepoRoot = _launcher.RepoRoot,
            ModDataDirectory = modDataDir,
            ConfigDirectory = cfgDir,
            OverrideConfigPath = string.IsNullOrEmpty(cfgDir) ? "" : Path.Combine(cfgDir, "config.json"),
            DefaultConfigPath = defaultCfgPath,
            LogsDirectory = logsDir,
            CacheDirectory = cacheDir,
            SharedAssetsDirectory = ActiveSharedAssetsRoot,
            IsRuntimeConnected = () => session.IsConnected(),
            SendIpcAsync = (method, parameters) => session.SendAsync(method, parameters),
            Log = (level, message) => Application.Current?.Dispatcher.BeginInvoke(() => AddLog(level, message))
        };

        return (true, provider, ctx, session, "");
    }

    public void ExportLogsToFile(string filePath)
    {
        try
        {
            File.WriteAllText(filePath, GetVisibleLogsText(), new UTF8Encoding(encoderShouldEmitUTF8Identifier: true));
            AddLog("OK", $"日志已导出至 {filePath}");
        }
        catch (Exception ex)
        {
            AddLog("ERR", $"导出日志失败：{ex.Message}");
        }
    }

    public string GetVisibleLogsText()
    {
        var sb = new StringBuilder();
        foreach (var row in FilteredLogs)
        {
            sb.AppendLine(row.FormatLine());
        }
        return sb.ToString();
    }

    // ==================== Private Logic ====================

    private async Task ExecutePrimaryActionAsync()
    {
        switch (EnvironmentSnapshot.Mode)
        {
            case GameEnvironmentMode.NotConfigured:
            case GameEnvironmentMode.InvalidDirectory:
                RequestBrowseGameDirectory?.Invoke();
                return;

            case GameEnvironmentMode.Vanilla:
            case GameEnvironmentMode.MixedOrIncomplete:
                RequestImportDatapack?.Invoke();
                return;

            case GameEnvironmentMode.OfflineReady:
                await LaunchOfflineAsync(forceLaunch: false);
                return;
        }
    }

    private async Task SwitchToOfflineAsync()
    {
        if (string.IsNullOrWhiteSpace(GameDirectory)) return;
        IsBusy = true;
        try
        {
            AddLog("INFO", "正在切换至离线版...");
            var res = await _envService.SwitchToOfflineAsync(GameDirectory);
            if (res.Ok)
            {
                AddLog("OK", "已切换至离线版");
                SetFeedback("已切换至离线版", "success");
                foreach (string warn in res.WarningList) AddLog("WARN", warn);
            }
            else
            {
                AddLog("ERR", res.Message);
                SetFeedback(res.Message, "error");
            }
            RefreshEnvironmentSnapshot(logErrors: false);
        }
        finally
        {
            IsBusy = false;
        }
    }

    private async Task SwitchToVanillaAsync()
    {
        if (string.IsNullOrWhiteSpace(GameDirectory)) return;
        IsBusy = true;
        try
        {
            AddLog("INFO", "正在切回原版...");
            var res = await _envService.SwitchToVanillaAsync(GameDirectory);
            if (res.Ok)
            {
                AddLog("OK", "已切回原版");
                SetFeedback("已切回原版", "success");
                foreach (string warn in res.WarningList) AddLog("WARN", warn);
            }
            else
            {
                AddLog("ERR", res.Message);
                SetFeedback(res.Message, "error");
            }
            RefreshEnvironmentSnapshot(logErrors: false);
        }
        finally
        {
            IsBusy = false;
        }
    }

    private async Task LaunchOfflineAsync(bool forceLaunch)
    {
        if (IsBusy || IsGameRunning || _disposed) return;
        IsBusy = true;
        StartupStatus = "正在校验游戏环境与离线数据包…";
        try
        {
            await RefreshEnvironmentAsync();
            if (_disposed || IsGameRunning) return;
            StartupStatus = "正在核对模组与冲突…";
            await RefreshModCatalogInBackgroundAsync();
            if (_disposed || IsGameRunning) return;
            await StartCheckedGameAsync(forceLaunch);
        }
        catch (Exception ex)
        {
            AddLog("ERR", $"启动失败：{ex.Message}");
            SetFeedback("启动失败，请查看日志了解详情", "error");
        }
        finally
        {
            StartupStatus = "";
            IsBusy = false;
        }
    }

    private async Task StartCheckedGameAsync(bool forceLaunch)
    {

        if (!EnvironmentSnapshot.CanLaunchOffline)
        {
            SetFeedback("离线环境尚未就绪", "warning");
            return;
        }

        if (HasFatalModErrors)
        {
            SetFeedback("存在模组依赖或致命冲突，无法启动", "error");
            return;
        }

        if (HasSemanticModConflicts && !forceLaunch)
        {
            SetFeedback("检测到模组冲突，请调整模组或选择强制启动", "warning");
            return;
        }

        StartupStatus = "正在校验离线启动文件…";
        var dpCheck = await Task.Run(_envService.VerifyInstalledDatapackIntegrity);
        if (!dpCheck.Ok)
        {
            AddLog("ERR", dpCheck.Message);
            SetFeedback("数据包完整性校验失败，无法进入离线启动", "error");
            return;
        }
        if (_disposed || IsGameRunning) return;
        if (Dedicated.IsRunning && MessageBox.Show(Application.Current.MainWindow,
            "你正在运行 Dedicated 服务端，同时启动标准离线实例可能导致配置冲突或控制目标混淆。\n\n多实例混用暂不受支持，请勿反馈由此引起的问题。是否仍要启动标准实例？",
            "确认同时运行两个实例", MessageBoxButton.YesNo, MessageBoxImage.Warning, MessageBoxResult.No) != MessageBoxResult.Yes) return;
        StartupStatus = "正在启动 Battlefield 1…";
        {
            AddLog("INFO", forceLaunch ? "正在强制启动离线版（数据包隔离模式）..." : "正在启动离线版（数据包隔离模式）...");
            _earlyExitChecked = true;
            _targetGamePid = 0;
            var res = await _launcher.LaunchAndInjectAsync(_envService.DatapackDir, GameDirectory,
                EnvironmentSnapshot.ConfiguredPlayerName, LaunchArgs, forceLaunch, IsDevMode,
                modsDir: _modRegistry.ModsDirectory, sharedAssetsDir: ActiveSharedAssetsRoot);

            if (!res.Ok && OfflineEnvironmentService.IsWorkspaceMountFailure(res.ExitCode, res.Output))
            {
                string detailPreview = string.IsNullOrWhiteSpace(res.Output) ? $"退出码 {res.ExitCode}" : res.Output;
                var owner = Application.Current?.MainWindow;
                var choice = MessageBox.Show(
                    owner,
                    $"离线运行工作区（state\\...\\runtime）挂载或校验失败：\n{detailPreview}\n\n" +
                    "是否安全清理该隔离运行目录并自动重新挂载启动？\n（仅解除目录挂载点并清理缓存文件，绝不会删除游戏本体文件）",
                    "运行工作区挂载失败",
                    MessageBoxButton.YesNo,
                    MessageBoxImage.Warning,
                    MessageBoxResult.Yes);
                if (choice == MessageBoxResult.Yes)
                {
                    var clean = await Task.Run(() => _envService.SafeCleanRuntimeWorkspace(GameDirectory));
                    AddLog(clean.Ok ? "OK" : "ERR", clean.Message);
                    if (clean.Ok)
                    {
                        AddLog("INFO", "正在重新挂载并启动离线版…");
                        res = await _launcher.LaunchAndInjectAsync(_envService.DatapackDir, GameDirectory,
                            EnvironmentSnapshot.ConfiguredPlayerName, LaunchArgs, forceLaunch, IsDevMode,
                            modsDir: _modRegistry.ModsDirectory, sharedAssetsDir: ActiveSharedAssetsRoot);
                    }
                    else
                    {
                        SetFeedback(clean.Message, "error");
                        return;
                    }
                }
            }

            if (res.Ok)
            {
                var pidMatch = System.Text.RegularExpressions.Regex.Match(res.Output ?? "", @"\bPID\s+(\d+)\b");
                if (pidMatch.Success && int.TryParse(pidMatch.Groups[1].Value, out int parsedPid))
                {
                    _targetGamePid = parsedPid;
                }
                var pipeMatch = System.Text.RegularExpressions.Regex.Match(res.Output ?? "", @"\bpipe=(\S+)");
                if (pipeMatch.Success)
                {
                    _ipc.SetTarget(pipeMatch.Groups[1].Value);
                }
                _lastOfflineLaunchUtc = DateTime.UtcNow;
                _earlyExitChecked = false;
                AddLog("OK", $"离线进程已启动（PID {_targetGamePid}），等待游戏初始化");
                SetFeedback("离线进程已启动，等待游戏初始化", "success");
                _ = ObserveHostExitAsync(_targetGamePid, _lastOfflineLaunchUtc);
            }
            else
            {
                AddLog("ERR", string.IsNullOrWhiteSpace(res.Output) ? $"启动失败 (退出码 {res.ExitCode})" : res.Output);
                SetFeedback(res.ExitCode == 8 ? $"BF1 提前退出：{res.Output}" : "启动失败，请查看日志了解详情", "error");
            }

            if (res.Ok) StartupStatus = "正在确认游戏进程与运行时连接…";
            await PollRuntimeStatusAsync();
        }
    }

    private async Task QuarantineForeignFilesAsync()
    {
        if (string.IsNullOrWhiteSpace(GameDirectory)) return;
        IsBusy = true;
        try
        {
            var res = await Task.Run(() => _envService.QuarantineForeignFiles(GameDirectory));
            if (res.Ok)
            {
                AddLog("OK", res.Message);
                SetFeedback("已清理游戏目录中的非托管文件", "success");
            }
            else
            {
                AddLog("ERR", res.Message);
                SetFeedback(res.Message, "error");
            }
            RefreshEnvironmentSnapshot(logErrors: false);
        }
        finally
        {
            IsBusy = false;
        }
    }

    private void AutoDetectGameDirectory()
    {
        string detected = LauncherService.DetectGameDirectory("");
        if (!string.IsNullOrWhiteSpace(detected))
        {
            GameDirectory = detected;
            AddLog("OK", $"已自动定位游戏目录：{detected}");
            SetFeedback("已找到游戏目录", "success");
        }
        else
        {
            AddLog("WARN", "未能自动检测到游戏目录，请手动选择");
            SetFeedback("未自动找到游戏目录，请点击浏览手动选择", "warning");
        }
    }

    private async Task ObserveHostExitAsync(int pid, DateTime launch)
    {
        string? detail = null;
        try
        {
            using var process = Process.GetProcessById(pid);
            _ = process.SafeHandle;
            if (process.StartTime.ToUniversalTime() > launch) return;
            using var timeout = new CancellationTokenSource(TimeSpan.FromSeconds(45));
            await process.WaitForExitAsync(timeout.Token);
            detail = $"退出码 0x{process.ExitCode:X8}，运行 {(process.ExitTime - process.StartTime).TotalSeconds:F2} 秒";
        }
        catch (OperationCanceledException) { return; }
        catch (Exception ex) when (ex is ArgumentException or InvalidOperationException or System.ComponentModel.Win32Exception)
        {
            if (ex is System.ComponentModel.Win32Exception) return;
            detail = "进程已结束，未能取得退出码";
        }
        if (_disposed || launch != _lastOfflineLaunchUtc || _earlyExitChecked) return;
        _earlyExitChecked = true;
        string message = $"BF1 启动后提前退出（PID {pid}，{detail}）";
        AddLog("WARN", message);
        SetFeedback(message, "warning");
    }

    private async Task RefreshEnvironmentAsync()
    {
        var directory = GameDirectory;
        var snapshot = await Task.Run(() => _envService.InspectEnvironment(directory));
        if (!_disposed && directory == GameDirectory) ApplyEnvironment(snapshot, false);
    }

    private void RefreshEnvironmentSnapshot(bool logErrors) =>
        ApplyEnvironment(_envService.InspectEnvironment(GameDirectory), logErrors);

    private void ApplyEnvironment(Bf1EnvironmentSnapshot snap, bool logErrors)
    {
        EnvironmentSnapshot = snap;
        Dedicated.NotifyEnvironmentChanged();

        if (!string.IsNullOrWhiteSpace(snap.ConfiguredPlayerName))
        {
            CredentialsPlayerName = snap.ConfiguredPlayerName;
        }

        if (logErrors && snap.Mode == GameEnvironmentMode.InvalidDirectory)
        {
            AddLog("WARN", "所选游戏目录无效");
        }
    }

    private int _catalogRequest;

    public async Task RefreshModCatalogInBackgroundAsync()
    {
        int request = ++_catalogRequest;
        var runtimeMods = _runtimeLoadedMods.ToList();
        string store;
        try
        {
            store = ActiveSharedAssetsRoot;
            StateMigrationService.ValidateRoots(_modRegistry, store, GameDirectory, _envService.DatapackDir);
        }
        catch (Exception ex)
        {
            var failure = new ModResolutionResult();
            failure.Diagnostics.Add(new ConflictDiagnostic { Severity = ConflictSeverity.Fatal, Message = ex.Message });
            ApplyModCatalog([], failure);
            return;
        }
        var (allMods, resolution) = await Task.Run(
            () => _modRegistry.DiscoverAllModsWithResolution(runtimeMods, forceLaunch: false,
                modDataRoot: ActiveModDataRoot, sharedAssetsRoot: store));
        if (request == _catalogRequest) ApplyModCatalog(allMods, resolution);
    }

    private void ApplyModCatalog(List<ModPackageItem> allMods, ModResolutionResult resolution)
    {
        Mods.Clear();
        foreach (var m in allMods.Where(x => x.IsManifestPackage))
        {
            Mods.Add(m);
        }

        ConflictAlerts.Clear();
        foreach (var d in resolution.Diagnostics.Where(d => d.Severity >= ConflictSeverity.Warning))
        {
            ConflictAlerts.Add(d);
        }

        HasFatalModErrors = resolution.HasFatalErrors;
        HasSemanticModConflicts = resolution.HasSemanticConflicts;

        OnPropertyChanged(nameof(EnabledModCount));
        OnPropertyChanged(nameof(ModSummaryText));
        OnPropertyChanged(nameof(ModNavBadgeText));
        OnPropertyChanged(nameof(HeroSubtitle));
        OnPropertyChanged(nameof(CanExecutePrimaryAction));
        OnPropertyChanged(nameof(ShowForceLaunchAction));
        OnPropertyChanged(nameof(CanForceLaunch));
        RaiseAllCanExecute();
    }

    private async Task RefreshModsAsync()
    {
        if (IsRuntimeConnected)
        {
            var r = await _ipc.CallAsync<ListModsResponseDto>("list_mods");
            _runtimeLoadedMods.Clear();
            if (r.Ok && r.Value is not null)
            {
                _runtimeLoadedMods.AddRange(r.Value.Mods);
            }
        }
        else
        {
            _runtimeLoadedMods.Clear();
        }
        await RefreshModCatalogInBackgroundAsync();
    }

    private void OpenModsFolder()
    {
        try
        {
            Directory.CreateDirectory(_modRegistry.ModsDirectory);
            Process.Start(new ProcessStartInfo("explorer.exe", _modRegistry.ModsDirectory) { UseShellExecute = true });
        }
        catch (Exception ex)
        {
            AddLog("ERR", $"打开模组目录失败：{ex.Message}");
        }
    }

    public AsyncRelayCommand RefreshInstancesCommand { get; }
    public AsyncRelayCommand StopInstanceCommand { get; }
    public ObservableCollection<GameInstance> GameInstances { get; } = [];
    private GameInstance? _selectedInstance;
    public GameInstance? SelectedInstance
    {
        get => _selectedInstance;
        set
        {
            if (SetProperty(ref _selectedInstance, value)) StopInstanceCommand.RaiseCanExecuteChanged();
        }
    }
    private string _toolsStatus = "";
    public string ToolsStatus { get => _toolsStatus; private set => SetProperty(ref _toolsStatus, value); }

    private async Task RefreshInstancesAsync()
    {
        IsBusy = true;
        try { await LoadInstancesAsync(); }
        catch (Exception ex) { ToolsStatus = $"无法刷新游戏实例：{ex.Message}"; }
        finally { IsBusy = false; }
    }

    private async Task LoadInstancesAsync(GameInstance? stopped = null)
    {
        var list = await Task.Run(() => LauncherService.FindGameInstances(_envService.OfflineHostExePath, _envService.StateDir));
        if (stopped is not null) list.RemoveAll(stopped.Matches);
        var previous = SelectedInstance;
        GameInstances.Clear();
        foreach (var game in list) GameInstances.Add(game);
        SelectedInstance = list.FirstOrDefault(p => p == previous) ?? (list.Count == 1 ? list[0] : null);
        ToolsStatus = list.Count switch
        {
            0 => "未检测到可操作的 Battlefield 1 实例。",
            1 => "已检测到 1 个实例。",
            _ => $"已检测到 {list.Count} 个实例，请核对 PID 后选择。"
        };
    }

    private async Task StopInstanceAsync()
    {
        var target = SelectedInstance;
        if (target is null || IsBusy) return;
        IsBusy = true;
        try
        {
            if (MessageBox.Show(Application.Current.MainWindow,
                $"强制停止以下游戏实例？\n\n{target.Title}\n{target.ExecutablePath}\n\n未保存的进度会丢失，主持的房间也会关闭。",
                "确认强制停止", MessageBoxButton.YesNo, MessageBoxImage.Warning, MessageBoxResult.No) != MessageBoxResult.Yes) return;
            ToolsStatus = "正在等待游戏进程退出…";
            await Task.Run(() => LauncherService.StopGameAsync(target));
            if (_targetGamePid == target.Pid)
            {
                _earlyExitChecked = true;
                _targetGamePid = 0;
                _ipc.SetTarget(FrostIpcClient.DefaultPipeName);
            }
            AddLog("INFO", $"已强制停止 {target.Title}");
            await LoadInstancesAsync(target);
            ToolsStatus = $"已停止 PID {target.Pid}。{ToolsStatus}";
            await PollRuntimeStatusAsync();
        }
        catch (Exception ex)
        {
            ToolsStatus = ex is OperationCanceledException ? "等待退出超时，请刷新确认。" : $"无法完成操作：{ex.Message} 请刷新实例列表。";
            AddLog("WARN", ToolsStatus);
        }
        finally { IsBusy = false; }
    }

    // ==================== Polling & Runtime Control ====================

    private async Task PollRuntimeStatusAsync()
    {
        if (_disposed || _polling) return;
        _polling = true;
        try
        {
            int minimalPid = Dedicated.TrackedPid;
            var proc = await Task.Run(() =>
            {
                var host = _envService.OfflineHostExePath;
                if (host.Length > 0)
                {
                    var off = LauncherService.ProbeGameProcess(Path.GetFileName(host), excludePid: minimalPid);
                    if (off.IsRunning && LauncherService.IsWorkspaceHost(off.ExecutablePath, host, _envService.StateDir)) return off;
                }
                return LauncherService.ProbeGameProcess("bf1", excludePid: minimalPid);
            });

            bool wasRunning = IsGameRunning;
            IsGameRunning = proc.IsRunning;
            GameProcessName = proc.IsRunning ? proc.ProcessName : "";
            GamePid = proc.IsRunning ? proc.Pid : 0;

            if (!proc.IsRunning)
            {
                if (IsRuntimeConnected || wasRunning)
                {
                    IsRuntimeConnected = false;
                    RuntimeStatus = null;
                    _targetGamePid = 0;
                    _ipc.SetTarget(FrostIpcClient.DefaultPipeName);
                    _runtimeLoadedMods.Clear();
                    await RefreshModCatalogInBackgroundAsync();
                }

                return;
            }

            var statusRes = await _ipc.CallAsync<RuntimeStatusDto>("status", connectTimeoutMs: 350, ioTimeoutMs: 1200);
            if (statusRes.Ok && statusRes.Value is not null &&
                (_targetGamePid <= 0 || statusRes.Value.Pid == _targetGamePid))
            {
                bool newlyConnected = !IsRuntimeConnected;
                RuntimeStatus = statusRes.Value;
                IsRuntimeConnected = true;
                if (newlyConnected)
                {
                    await RefreshModsAsync();
                }
            }
            else
            {
                if (IsRuntimeConnected)
                {
                    IsRuntimeConnected = false;
                    RuntimeStatus = null;
                    _runtimeLoadedMods.Clear();
                    await RefreshModCatalogInBackgroundAsync();
                }
            }
            if (SelectedPage == AppPage.Logs && LogSourceIndex == 1 && AutoScrollLogs)
            {
                long curSize = await Task.Run(() => _launcher.GetRuntimeLogFileSize());
                if (curSize != _lastRuntimeLogSize)
                {
                    await LoadRuntimeLogsAsync();
                }
            }
        }
        catch
        {
            // Keep polling quiet on transient IPC errors
        }
        finally
        {
            _polling = false;
        }
    }

    private async Task RefreshAllAsync()
    {
        RefreshEnvironmentSnapshot(logErrors: false);
        await PollRuntimeStatusAsync();
        await RefreshModsAsync();
        await LoadRuntimeLogsAsync();
        AddLog("INFO", "已刷新全部状态");
    }

    private async Task AttachRuntimeAsync()
    {
        IsBusy = true;
        try
        {
            if (string.IsNullOrWhiteSpace(GameProcessName)) return;
            string target = GameProcessName;
            AddLog("INFO", $"正在附加运行时至 {target}...");
            var res = await _launcher.AttachAsync(target);
            AddLog(res.Ok ? "OK" : "ERR", string.IsNullOrWhiteSpace(res.Output) ? (res.Ok ? "附加成功" : "附加失败") : res.Output);
            await PollRuntimeStatusAsync();
        }
        finally
        {
            IsBusy = false;
        }
    }

    private async Task EjectRuntimeAsync()
    {
        IsBusy = true;
        try
        {
            if (RuntimeStatus is not { Pid: > 0 } target) return;
            string pipe = _ipc.PipeName;
            if (MessageBox.Show(Application.Current.MainWindow,
                $"确定要从 {target.Module}（PID {target.Pid}）卸载 Frost Compose 运行时吗？\n\n" +
                "这会停止模组和离线服务，可能导致游戏崩溃、未保存的进度丢失，或弹出 EA 客户端。\n" +
                "如果只是想结束游戏，请取消并正常退出游戏。",
                "确认卸载运行时", MessageBoxButton.YesNo, MessageBoxImage.Warning, MessageBoxResult.No) != MessageBoxResult.Yes) return;

            AddLog("INFO", $"正在卸载运行时（PID {target.Pid}）...");
            var res = await _launcher.EjectAsync(target.Pid, pipe);
            AddLog(res.Ok ? "OK" : "ERR", string.IsNullOrWhiteSpace(res.Output) ? (res.Ok ? "卸载成功" : "卸载失败") : res.Output);
            await PollRuntimeStatusAsync();
        }
        finally
        {
            IsBusy = false;
        }
    }

    // ==================== Developer Tools ====================

    private async Task RunRaycastAsync()
    {
        IsBusy = true;
        try
        {
            double dist = double.TryParse(RaycastMaxDistance, NumberStyles.Float, CultureInfo.InvariantCulture, out double d) ? d : 500.0;
            int flags = int.TryParse(RaycastFlags, NumberStyles.Integer, CultureInfo.InvariantCulture, out int f) ? f : 16;

            var res = await _ipc.CallAsync<RayCastResultDto>("raycast", new { max_distance = dist, flags });
            if (!res.Ok || res.Value is null)
            {
                RaycastResultText = $"检测失败：{res.Error}";
                AddLog("ERR", RaycastResultText);
                return;
            }

            var rc = res.Value;
            if (!rc.Hit)
            {
                RaycastResultText = "未命中任何物理碰撞体";
                AddLog("INFO", "射线检测：未命中");
            }
            else
            {
                string pos = rc.HitPos.Length >= 3 ? $"({rc.HitPos[0]:F2}, {rc.HitPos[1]:F2}, {rc.HitPos[2]:F2})" : "-";
                string target = !string.IsNullOrWhiteSpace(rc.EntityType) ? rc.EntityType : rc.Entity;
                RaycastResultText = $"命中距离：{rc.Distance:F2} m\n命中坐标：{pos}\n实体：{target}";
                if (!string.IsNullOrWhiteSpace(rc.EntityData))
                {
                    RaycastResultText += $"\n数据：{rc.EntityData}";
                }
                AddLog("OK", $"射线检测命中：{target} ({rc.Distance:F2}m)");
            }
        }
        finally
        {
            IsBusy = false;
        }
    }

    private async Task RestoreWorldAsync()
    {
        IsBusy = true;
        try
        {
            var res = await _ipc.CallRawAsync("world_restore", new { clear_rules = RestoreClearRules });
            if (res.Ok && res.Result is JsonElement el)
            {
                int restored = el.TryGetProperty("restored", out var rEl) ? rEl.GetInt32() : 0;
                bool cleared = el.TryGetProperty("rules_cleared", out var cEl) && cEl.GetBoolean();
                WorldRestoreResultText = cleared
                    ? $"已还原 {restored} 个实体并清空规则"
                    : $"已还原 {restored} 个实体";
                AddLog("OK", WorldRestoreResultText);
            }
            else
            {
                WorldRestoreResultText = $"还原失败：{res.ErrorMessage}";
                AddLog("ERR", WorldRestoreResultText);
            }
        }
        finally
        {
            IsBusy = false;
        }
    }

    private async Task ProbeRttiAsync()
    {
        IsBusy = true;
        try
        {
            var res = await _ipc.CallRawAsync("probe_rtti", ioTimeoutMs: 15000);
            if (res.Ok && res.Result is JsonElement el)
            {
                int total = el.TryGetProperty("total_types", out var tEl) ? tEl.GetInt32() : 0;
                RttiSummaryText = $"已扫描 {total} 个引擎类型";
                AddLog("OK", $"RTTI 扫描完成：{total} 个类型");
                await PollRuntimeStatusAsync();
            }
            else
            {
                RttiSummaryText = $"扫描失败：{res.ErrorMessage}";
                AddLog("ERR", RttiSummaryText);
            }
        }
        finally
        {
            IsBusy = false;
        }
    }

    private async Task DumpTypeInfoAsync()
    {
        IsBusy = true;
        try
        {
            var res = await _ipc.CallRawAsync("dump_typeinfo", ioTimeoutMs: 30000);
            if (res.Ok && res.Result is JsonElement el)
            {
                string path = el.TryGetProperty("output", out var oEl) ? (oEl.GetString() ?? "") : "";
                int count = el.TryGetProperty("type_count", out var cEl) ? cEl.GetInt32() : 0;
                RttiSummaryText = string.IsNullOrWhiteSpace(path)
                    ? $"已导出 {count} 个类型"
                    : $"已导出 {count} 个类型至 {path}";
                AddLog("OK", RttiSummaryText);
            }
            else
            {
                RttiSummaryText = $"导出失败：{res.ErrorMessage}";
                AddLog("ERR", RttiSummaryText);
            }
        }
        finally
        {
            IsBusy = false;
        }
    }

    private void OpenDumpsFolder()
    {
        try
        {
            string dumpsDir = Path.Combine(_launcher.RepoRoot, "dumps");
            if (!Directory.Exists(dumpsDir))
            {
                string buildDumps = Path.Combine(_launcher.RepoRoot, "build", "dumps");
                if (Directory.Exists(buildDumps)) dumpsDir = buildDumps;
                else Directory.CreateDirectory(dumpsDir);
            }
            Process.Start(new ProcessStartInfo("explorer.exe", dumpsDir) { UseShellExecute = true });
        }
        catch (Exception ex)
        {
            AddLog("ERR", $"打开导出目录失败：{ex.Message}");
        }
    }

    private async Task FetchModDiagnosticsAsync()
    {
        IsBusy = true;
        try
        {
            var res = await _ipc.CallAsync<ModDiagnosticsResponseDto>("get_mod_diagnostics");
            if (!res.Ok || res.Value is null)
            {
                RuntimeDiagnosticsSummary = $"获取失败：{res.Error}";
                AddLog("ERR", RuntimeDiagnosticsSummary);
                return;
            }

            var dto = res.Value;
            RuntimeDiagnosticMods.Clear();
            foreach (var m in dto.Mods) RuntimeDiagnosticMods.Add(m);

            RuntimeDiagnosticConflicts.Clear();
            foreach (var c in dto.Conflicts) RuntimeDiagnosticConflicts.Add(c);

            RuntimeDiagnosticsSummary = $"阶段：{dto.StageCompleted}  ·  模组 {dto.Mods.Count} 个  ·  记录 {dto.Conflicts.Count} 条";
            AddLog("INFO", $"已获取运行期模组诊断（{dto.Mods.Count} 个模组）");
        }
        finally
        {
            IsBusy = false;
        }
    }

    private async Task SendRawIpcAsync()
    {
        if (string.IsNullOrWhiteSpace(RawIpcMethod)) return;
        IsBusy = true;
        try
        {
            var res = await _ipc.CallRawAsync(RawIpcMethod.Trim(), RawIpcParams);
            if (!string.IsNullOrWhiteSpace(res.RawJson))
            {
                try
                {
                    using var doc = JsonDocument.Parse(res.RawJson);
                    RawIpcResponse = JsonSerializer.Serialize(doc.RootElement, new JsonSerializerOptions { WriteIndented = true });
                }
                catch
                {
                    RawIpcResponse = res.RawJson;
                }
            }
            else
            {
                RawIpcResponse = res.ErrorMessage;
            }
        }
        finally
        {
            IsBusy = false;
        }
    }

    // ==================== Logging ====================

    public void AddLog(string level, string message)
    {
        string norm = (level ?? "INFO").ToUpperInvariant();
        string tone = norm switch
        {
            "OK" => "success",
            "WARN" or "WARNING" => "warning",
            "ERR" or "ERROR" => "error",
            _ => "muted"
        };
        string tag = norm switch
        {
            "OK" => "OK",
            "WARN" or "WARNING" => "WARN",
            "ERR" or "ERROR" => "ERR",
            _ => "INFO"
        };

        var row = new LogDisplayRow(DateTime.Now.ToString("HH:mm:ss", CultureInfo.InvariantCulture), tag, tone, message);
        _launcherLogs.Add(row);
        TrimLauncherLogToLimit();

        if (LogSourceIndex == 0)
        {
            RebuildFilteredLogs();
        }
    }

    private void TrimLauncherLogToLimit()
    {
        int cap = Math.Max(50, LogRollingLimit);
        if (_launcherLogs.Count > cap)
        {
            _launcherLogs.RemoveRange(0, _launcherLogs.Count - cap);
        }
    }

    private async Task ClearCurrentLogsAsync()
    {
        if (LogSourceIndex == 0)
        {
            _launcherLogs.Clear();
            RebuildFilteredLogs();
            return;
        }

        var (ok, msg) = await Task.Run(() => _launcher.ClearRuntimeLog());
        if (ok)
        {
            _runtimeLogs.Clear();
            _lastRuntimeLogSize = 0;
            _lastRuntimeLogTruncated = false;
            RebuildFilteredLogs();
            AddLog("INFO", msg);
        }
        else
        {
            AddLog("ERR", msg);
        }
    }

    private async Task LoadRuntimeLogsAsync()
    {
        int limit = Math.Max(50, LogRollingLimit);
        var snap = await Task.Run(() => _launcher.ReadRuntimeLogTailFast(limit));
        if (_disposed) return;

        _lastRuntimeLogSize = snap.FileSizeBytes;
        _lastRuntimeLogTruncated = snap.WasTruncated;
        _runtimeLogs.Clear();

        if (!string.IsNullOrEmpty(snap.Error))
        {
            _runtimeLogs.Add(new LogDisplayRow("", "ERR", "error", snap.Error));
        }
        else if (!snap.Exists)
        {
            _runtimeLogs.Add(new LogDisplayRow("", "INFO", "muted", "尚未生成运行时日志"));
        }
        else
        {
            foreach (string line in snap.Lines)
            {
                string tone = "muted";
                string tag = "INFO";
                if (line.Contains("[ERROR]", StringComparison.OrdinalIgnoreCase) || line.Contains("[ERR]", StringComparison.OrdinalIgnoreCase))
                {
                    tone = "error";
                    tag = "ERR";
                }
                else if (line.Contains("[WARN]", StringComparison.OrdinalIgnoreCase))
                {
                    tone = "warning";
                    tag = "WARN";
                }
                _runtimeLogs.Add(new LogDisplayRow("", tag, tone, line));
            }
        }

        if (LogSourceIndex == 1)
        {
            RebuildFilteredLogs();
        }
    }

    private void RebuildFilteredLogs()
    {
        var source = LogSourceIndex == 0 ? _launcherLogs : _runtimeLogs;
        var next = new List<LogDisplayRow>(source.Count);
        foreach (var row in source)
        {
            if (MatchesLogFilter(row))
            {
                next.Add(row);
            }
        }
        FilteredLogs = next;
        UpdateLogCountSummary();
    }

    private bool MatchesLogFilter(LogDisplayRow row)
    {
        bool levelOk = SelectedLogLevel switch
        {
            "信息" => row.LevelTag is "INFO" or "OK",
            "警告" => row.LevelTag == "WARN",
            "错误" => row.LevelTag == "ERR",
            _ => true
        };
        if (!levelOk) return false;

        if (string.IsNullOrWhiteSpace(LogSearchText)) return true;
        return row.Message.Contains(LogSearchText, StringComparison.OrdinalIgnoreCase) ||
               row.Timestamp.Contains(LogSearchText, StringComparison.OrdinalIgnoreCase) ||
               row.LevelTag.Contains(LogSearchText, StringComparison.OrdinalIgnoreCase);
    }

    private void UpdateLogCountSummary()
    {
        int total = (LogSourceIndex == 0 ? _launcherLogs : _runtimeLogs).Count;
        string countText = FilteredLogs.Count == total
            ? $"共 {total} 条"
            : $"显示 {FilteredLogs.Count} / {total} 条";

        if (LogSourceIndex == 1 && _lastRuntimeLogSize > 0)
        {
            string sizeLabel = FormatByteSize(_lastRuntimeLogSize);
            countText += _lastRuntimeLogTruncated
                ? $"  ·  滚动尾部 ({sizeLabel})"
                : $"  ·  {sizeLabel}";
        }
        LogCountSummary = countText;
    }

    private static string FormatByteSize(long bytes)
    {
        if (bytes < 1024) return $"{bytes} B";
        if (bytes < 1024 * 1024) return $"{bytes / 1024.0:F1} KB";
        return $"{bytes / (1024.0 * 1024.0):F2} MB";
    }

    // ==================== Settings & Helpers ====================

    private void LoadPersistedSettings()
    {
        _suppressSettingsSave = true;
        try
        {
            var s = _envService.LoadSettings();
            _gameDirectory = !string.IsNullOrWhiteSpace(s.GameDirectory)
                ? s.GameDirectory
                : LauncherService.DetectGameDirectory("");
            _launchArgs = s.LaunchArgs ?? "";
            _themePreference = ThemeService.ParsePreference(s.Theme);
            _accentColorHex = ThemeService.NormalizeHex(s.AccentColor);
            _customAccentInput = _accentColorHex;
            _oobeCompleted = s.OobeCompleted;
        }
        finally
        {
            _suppressSettingsSave = false;
        }
    }

    private void SavePersistedSettings()
    {
        if (_suppressSettingsSave) return;
        var current = _envService.LoadSettings();
        current.GameDirectory = GameDirectory;
        current.LaunchArgs = LaunchArgs;
        current.Theme = ThemePreference.ToString();
        current.AccentColor = AccentColorHex;
        current.OobeCompleted = _oobeCompleted;
        _envService.SaveSettings(current);
    }

    private void SetFeedback(string message, string tone)
    {
        FeedbackTone = tone;
        FeedbackMessage = message;
    }

    private void RaiseAllCanExecute()
    {
        RefreshInstancesCommand.RaiseCanExecuteChanged();
        StopInstanceCommand.RaiseCanExecuteChanged();
        PrimaryActionCommand.RaiseCanExecuteChanged();
        ForceLaunchCommand.RaiseCanExecuteChanged();
        SwitchToVanillaCommand.RaiseCanExecuteChanged();
        AutoDetectGameDirCommand.RaiseCanExecuteChanged();
        QuarantineForeignFilesCommand.RaiseCanExecuteChanged();
        RefreshModsCommand.RaiseCanExecuteChanged();
        ClearCurrentLogsCommand.RaiseCanExecuteChanged();
        RefreshRuntimeLogsCommand.RaiseCanExecuteChanged();
        AttachRuntimeCommand.RaiseCanExecuteChanged();
        EjectRuntimeCommand.RaiseCanExecuteChanged();
        RefreshAllCommand.RaiseCanExecuteChanged();
        RunRaycastCommand.RaiseCanExecuteChanged();
        RestoreWorldCommand.RaiseCanExecuteChanged();
        ProbeRttiCommand.RaiseCanExecuteChanged();
        DumpTypeInfoCommand.RaiseCanExecuteChanged();
        FetchModDiagnosticsCommand.RaiseCanExecuteChanged();
        SendRawIpcCommand.RaiseCanExecuteChanged();
    }

    public void Dispose()
    {
        if (_disposed) return;
        _disposed = true;
        _logSearchDebounceTimer.Stop();
        _pollTimer.Stop();
        Dedicated.Dispose();
        _ipc.Dispose();
    }
}
