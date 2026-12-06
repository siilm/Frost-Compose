using System.Collections.ObjectModel;
using System.Globalization;
using System.IO;
using System.Text.Json;
using System.Windows;
using System.Windows.Threading;
using FrostCompose.App.Models;
using FrostCompose.App.Services;
using FrostCompose.App.Views;
using FrostCompose.ModUI.Contracts;

namespace FrostCompose.App.ViewModels;

public sealed class MainViewModel : ObservableObject, IDisposable
{
    private readonly FrostIpcClient _ipc = new();
    private readonly LauncherService _launcher = new();
    private readonly ModRegistryService _modRegistry;
    private readonly OfflineEnvironmentService _envService;
    private readonly DispatcherTimer _pollTimer;
    private bool _pollInFlight;
    private bool _launchInFlight;
    private bool _envBusy;
    private bool _wasConnected;
    private int _lastConnectedPid;
    private int _lastLoadedModsCount = -1;

    private static readonly JsonSerializerOptions PrettyJson = new() { WriteIndented = true };

    public MainViewModel()
    {
        _modRegistry = new ModRegistryService(_launcher.RepoRoot);
        _envService = new OfflineEnvironmentService(_launcher.RepoRoot);

        var saved = _envService.LoadSettings();
        _launchArgs = saved.LaunchArgs;
        _launchDelayMs = saved.LaunchDelayMs > 0 ? saved.LaunchDelayMs : 4000;
        _launchEarlyInject = saved.LaunchEarlyInject;

        string initialDir = !string.IsNullOrWhiteSpace(saved.GameDirectory) && Directory.Exists(saved.GameDirectory)
            ? saved.GameDirectory
            : LauncherService.DetectGameDirectory();
        if (!string.IsNullOrEmpty(initialDir))
        {
            _gameDirectory = initialDir;
            string offlineExe = Path.Combine(initialDir, OfflineEnvironmentService.OfflineExeName);
            _gameExePath = offlineExe;
        }

        // Default selections
        AvailableEntityClasses =
        [
            "ClientSoldierEntity",
            "ClientVehicleEntity",
            "ClientSoldierWeapon",
            "ClientStaticModelEntity",
            "ClientBreakableModelEntity",
            "ClientPickupEntity"
        ];
        SelectedEntityClass = AvailableEntityClasses[0];

        AvailableWorldActions = ["delete", "disable_collision", "move", "replace_mesh"];
        SelectedWorldAction = "delete";

        AvailableWeaponViews = ["both", "1p", "3p"];
        SelectedWeaponView = "both";

        AvailableIpcMethods =
        [
            "ping", "status", "world_status", "probe_rtti", "dump_typeinfo",
            "list_entities", "raycast", "inspect_nearby", "list_loaded_meshes",
            "world_rule_list", "world_rule_add", "world_apply_rules", "world_restore",
            "camera_status", "camera_override", "camera_clear",
            "list_mods", "load_mod", "unload_mod",
            "asset_inspect_soldier", "asset_list_meshes", "asset_replace_weapon",
            "asset_replace_soldier_part", "asset_add_soldier_part", "asset_restore",
            "asset_list_superbundles", "asset_list_mounted_superbundles",
            "asset_mount_superbundle", "asset_load_bundle",
            "asset_rule_list", "asset_rule_add", "asset_rule_clear", "asset_apply_rules"
        ];
        SelectedIpcMethod = "world_status";

        BundlePresets =
        [
            "weapons/gewehr98_1p_bpb",
            "weapons/mosinnagant1891_1p_bpb",
            "weapons/tankgewehr_1p_bpb"
        ];
        BundlePathInput = BundlePresets[0];

        // Commands
        SelectNavCommand = new RelayCommand(p => { if (p is string s && int.TryParse(s, out int idx)) ActiveNavIndex = idx; });
        RefreshNowCommand = new AsyncRelayCommand(RefreshAllLiveAsync);
        AttachCommand = new AsyncRelayCommand(AttachAsync);
        EjectCommand = new AsyncRelayCommand(EjectAsync);
        LaunchAndInjectCommand = new AsyncRelayCommand(LaunchAndInjectAsync);
        AutoDetectGameDirCommand = new RelayCommand(AutoDetectGameDirectory);
        RefreshEnvironmentCommand = new RelayCommand(() => RefreshEnvironmentStatus(logResult: true));
        SwitchToOfflineCommand = new AsyncRelayCommand(SwitchToOfflineAsync);
        SwitchToVanillaCommand = new AsyncRelayCommand(SwitchToVanillaAsync);
        QuarantineForeignFilesCommand = new RelayCommand(QuarantineForeignFiles);
        ProbeRttiCommand = new AsyncRelayCommand(ProbeRttiAsync);
        DumpTypeInfoCommand = new AsyncRelayCommand(DumpTypeInfoAsync);
        RaycastCommand = new AsyncRelayCommand(RaycastAsync);

        // Mods
        RefreshModsCommand = new AsyncRelayCommand(RefreshModsAsync);
        LoadModFromPathCommand = new AsyncRelayCommand(() => LoadModByPathAsync(ModPathInput));
        LoadSelectedModCommand = new AsyncRelayCommand(async () =>
        {
            if (SelectedMod is not null && !SelectedMod.IsLoaded && !string.IsNullOrWhiteSpace(SelectedMod.RuntimeDllPath))
                await LoadModByPathAsync(SelectedMod.RuntimeDllPath);
        });
        UnloadSelectedModCommand = new AsyncRelayCommand(async () =>
        {
            if (SelectedMod is not null && SelectedMod.IsLoaded && !string.IsNullOrWhiteSpace(SelectedMod.RuntimeDllName))
                await UnloadModByNameAsync(SelectedMod.RuntimeDllName);
        });
        ToggleSelectedModEnabledCommand = new RelayCommand(ToggleSelectedModEnabled);
        DisableLegacyDinput8Command = new RelayCommand(DisableLegacyDinput8);

        // World Composer
        InspectNearbyCommand = new AsyncRelayCommand(InspectNearbyAsync);
        RefreshWorldRulesCommand = new AsyncRelayCommand(RefreshWorldRulesAsync);
        RefreshWorldMeshesCommand = new AsyncRelayCommand(RefreshWorldMeshesAsync);
        AddWorldRuleCommand = new AsyncRelayCommand(AddWorldRuleAsync);
        ApplyWorldRulesCommand = new AsyncRelayCommand(ApplyWorldRulesAsync);
        RestoreWorldCommand = new AsyncRelayCommand(() => RestoreWorldAsync(clearRules: false));
        RestoreAndClearWorldCommand = new AsyncRelayCommand(() => RestoreWorldAsync(clearRules: true));
        QuickDeleteSelectedNearbyCommand = new AsyncRelayCommand(() => QuickNearbyActionAsync("delete"));
        QuickDisableCollisionSelectedNearbyCommand = new AsyncRelayCommand(() => QuickNearbyActionAsync("disable_collision"));

        // Asset Composer (L1 & L2)
        InspectSoldierCommand = new AsyncRelayCommand(InspectSoldierAsync);
        SearchAssetMeshesCommand = new AsyncRelayCommand(SearchAssetMeshesAsync);
        ReplaceWeaponCommand = new AsyncRelayCommand(ReplaceWeaponAsync);
        ReplaceSoldierPartCommand = new AsyncRelayCommand(ReplaceSoldierPartAsync);
        RestoreAssetsCommand = new AsyncRelayCommand(RestoreAssetsAsync);
        RefreshSuperBundlesCommand = new AsyncRelayCommand(RefreshSuperBundlesAsync);
        MountSelectedSuperBundleCommand = new AsyncRelayCommand(MountSelectedSuperBundleAsync);
        LoadBundleCommand = new AsyncRelayCommand(LoadBundleAsync);
        ApplyBundlePresetCommand = new RelayCommand(p => { if (p is string s) BundlePathInput = s; });
        UseSelectedAssetMeshCommand = new RelayCommand(() =>
        {
            if (SelectedAssetMesh is not null)
            {
                AssetTargetMeshInput = SelectedAssetMesh.Name;
                AddLog("INFO", $"已填入目标模型: {SelectedAssetMesh.ShortName}");
            }
        });

        // Entities & Camera
        RefreshEntitiesCommand = new AsyncRelayCommand(RefreshEntitiesAsync);
        SyncCameraFieldsFromLiveCommand = new RelayCommand(SyncCameraFieldsFromLive);
        ApplyCameraOverrideCommand = new AsyncRelayCommand(ApplyCameraOverrideAsync);
        ClearCameraOverrideCommand = new AsyncRelayCommand(ClearCameraOverrideAsync);

        // Diagnostics
        SendRawIpcCommand = new AsyncRelayCommand(SendRawIpcAsync);
        RefreshLogCommand = new RelayCommand(RefreshRuntimeLog);
        ClearActivityLogCommand = new RelayCommand(() => ActivityLogs.Clear());

        RepoRootDisplay = _launcher.RepoRoot;
        RuntimeDllDisplay = _launcher.RuntimeDllPath;
        RefreshEnvironmentStatus(logResult: false);
        RefreshLocalModListOnly();
        RefreshRuntimeLog();
        AddLog("INFO", $"Frost Compose 桌面控制台已就绪（运行根目录: {_launcher.RepoRoot}）");

        _pollTimer = new DispatcherTimer { Interval = TimeSpan.FromMilliseconds(1500) };
        _pollTimer.Tick += async (_, _) => await PollTickAsync();
        _pollTimer.Start();
        _ = PollTickAsync();
    }

    // ---- Navigation ----
    private int _activeNavIndex;
    public int ActiveNavIndex
    {
        get => _activeNavIndex;
        set => SetProperty(ref _activeNavIndex, value);
    }

    public RelayCommand SelectNavCommand { get; }

    // ---- Global Status ----
    private bool _isGameRunning;
    public bool IsGameRunning { get => _isGameRunning; set { if (SetProperty(ref _isGameRunning, value)) OnPropertyChanged(nameof(GameProcessBadge)); } }

    private int _gamePid;
    public int GamePid { get => _gamePid; set { if (SetProperty(ref _gamePid, value)) OnPropertyChanged(nameof(GameProcessBadge)); } }

    public string GameProcessBadge => IsGameRunning ? $"BF1OFFLINE.exe (PID {GamePid})" : "BF1OFFLINE.exe 未运行";

    private bool _isIpcConnected;
    public bool IsIpcConnected { get => _isIpcConnected; set { if (SetProperty(ref _isIpcConnected, value)) OnPropertyChanged(nameof(IpcBadge)); } }

    public string IpcBadge => IsIpcConnected ? "Runtime IPC 已连接" : "Runtime IPC 未连接";

    private string _runtimeVersion = "-";
    public string RuntimeVersion { get => _runtimeVersion; set => SetProperty(ref _runtimeVersion, value); }

    private string _activeLevel = "-";
    public string ActiveLevel { get => _activeLevel; set => SetProperty(ref _activeLevel, value); }

    private string _screenResolution = "-";
    public string ScreenResolution { get => _screenResolution; set => SetProperty(ref _screenResolution, value); }

    private long _hookedFrames;
    public long HookedFrames { get => _hookedFrames; set => SetProperty(ref _hookedFrames, value); }

    private int _rttiTypeCount;
    public int RttiTypeCount { get => _rttiTypeCount; set => SetProperty(ref _rttiTypeCount, value); }

    private int _activeHookCount;
    public int ActiveHookCount { get => _activeHookCount; set => SetProperty(ref _activeHookCount, value); }

    private string _liveCameraSummary = "-";
    public string LiveCameraSummary { get => _liveCameraSummary; set => SetProperty(ref _liveCameraSummary, value); }

    private string _hostSha256Short = "-";
    public string HostSha256Short { get => _hostSha256Short; set => SetProperty(ref _hostSha256Short, value); }

    private string _hostImageBase = "-";
    public string HostImageBase { get => _hostImageBase; set => SetProperty(ref _hostImageBase, value); }

    private string _raycastSummary = "点击“射线检测”从当前相机视角执行 Havok PhysicsRayQuery";
    public string RaycastSummary { get => _raycastSummary; set => SetProperty(ref _raycastSummary, value); }

    private CameraPoseDto _lastLiveCamera = new();

    // ---- Launcher Paths & BF1 Environment Setup ----
    public string RepoRootDisplay { get; }
    public string RuntimeDllDisplay { get; }

    private string _gameDirectory = "";
    public string GameDirectory
    {
        get => _gameDirectory;
        set
        {
            string norm = (value ?? "").Trim().TrimEnd('\\', '/');
            if (SetProperty(ref _gameDirectory, norm))
            {
                if (!string.IsNullOrWhiteSpace(norm))
                {
                    GameExePath = Path.Combine(norm, OfflineEnvironmentService.OfflineExeName);
                }
                PersistSettings();
                RefreshEnvironmentStatus(logResult: false);
                RefreshLocalModListOnly();
            }
        }
    }

    private string _envStorefront = "未检测";
    public string EnvStorefront { get => _envStorefront; set => SetProperty(ref _envStorefront, value); }

    private string _envStatusBadge = "待配置";
    public string EnvStatusBadge { get => _envStatusBadge; set => SetProperty(ref _envStatusBadge, value); }

    private string _envTopPillText = "环境: 待配置";
    public string EnvTopPillText { get => _envTopPillText; set => SetProperty(ref _envTopPillText, value); }

    private bool _isEnvOfflineReady;
    public bool IsEnvOfflineReady { get => _isEnvOfflineReady; set => SetProperty(ref _isEnvOfflineReady, value); }

    private string _envNextStepHint = "";
    public string EnvNextStepHint { get => _envNextStepHint; set => SetProperty(ref _envNextStepHint, value); }

    private string _datapackBadge = "未导入";
    public string DatapackBadge { get => _datapackBadge; set => SetProperty(ref _datapackBadge, value); }

    private string _vanillaBackupBadge = "尚未备份";
    public string VanillaBackupBadge { get => _vanillaBackupBadge; set => SetProperty(ref _vanillaBackupBadge, value); }

    private string _originRegistryBadge = "-";
    public string OriginRegistryBadge { get => _originRegistryBadge; set => SetProperty(ref _originRegistryBadge, value); }

    private bool _hasForeignFiles;
    public bool HasForeignFiles { get => _hasForeignFiles; set => SetProperty(ref _hasForeignFiles, value); }

    private string _foreignFilesSummary = "";
    public string ForeignFilesSummary { get => _foreignFilesSummary; set => SetProperty(ref _foreignFilesSummary, value); }

    private string _eaEmailInput = "";
    public string EaEmailInput { get => _eaEmailInput; set => SetProperty(ref _eaEmailInput, value); }

    private string _offlinePlayerNameInput = "FrostPlayer";
    public string OfflinePlayerNameInput { get => _offlinePlayerNameInput; set => SetProperty(ref _offlinePlayerNameInput, value); }

    private string _credentialsStatusText = "未配置";
    public string CredentialsStatusText { get => _credentialsStatusText; set => SetProperty(ref _credentialsStatusText, value); }

    private bool _isEnvOperationBusy;
    public bool IsEnvOperationBusy { get => _isEnvOperationBusy; set => SetProperty(ref _isEnvOperationBusy, value); }

    private string _gameExePath = "";
    public string GameExePath { get => _gameExePath; set => SetProperty(ref _gameExePath, value); }

    private string _launchArgs = "";
    public string LaunchArgs { get => _launchArgs; set { if (SetProperty(ref _launchArgs, value)) PersistSettings(); } }

    private int _launchDelayMs = 4000;
    public int LaunchDelayMs { get => _launchDelayMs; set { if (SetProperty(ref _launchDelayMs, value)) PersistSettings(); } }

    private bool _launchEarlyInject = true;
    public bool LaunchEarlyInject { get => _launchEarlyInject; set { if (SetProperty(ref _launchEarlyInject, value)) PersistSettings(); } }

    // ---- Mods ----
    public ObservableCollection<ModPackageItem> Mods { get; } = [];
    private ModPackageItem? _selectedMod;
    public ModPackageItem? SelectedMod { get => _selectedMod; set => SetProperty(ref _selectedMod, value); }

    private string _modPathInput = "";
    public string ModPathInput { get => _modPathInput; set => SetProperty(ref _modPathInput, value); }

    private bool _hasLegacyDinput8;
    public bool HasLegacyDinput8 { get => _hasLegacyDinput8; set => SetProperty(ref _hasLegacyDinput8, value); }

    private string _legacyDinput8Path = "";
    public string LegacyDinput8Path { get => _legacyDinput8Path; set => SetProperty(ref _legacyDinput8Path, value); }

    // ---- Conflict & Diagnostic State ----
    public ObservableCollection<ConflictDiagnostic> ConflictDiagnostics { get; } = [];
    private readonly HashSet<string> _seenRuntimeConflictKeys = new(StringComparer.OrdinalIgnoreCase);

    private bool _hasModFatalErrors;
    public bool HasModFatalErrors
    {
        get => _hasModFatalErrors;
        set
        {
            if (SetProperty(ref _hasModFatalErrors, value))
            {
                OnPropertyChanged(nameof(HasModDiagnosticBanner));
            }
        }
    }

    private bool _hasModSemanticConflicts;
    public bool HasModSemanticConflicts
    {
        get => _hasModSemanticConflicts;
        set
        {
            if (SetProperty(ref _hasModSemanticConflicts, value))
            {
                OnPropertyChanged(nameof(HasModDiagnosticBanner));
            }
        }
    }

    public bool HasModDiagnosticBanner => HasModFatalErrors || HasModSemanticConflicts;

    private string _modConflictBannerTitle = "";
    public string ModConflictBannerTitle { get => _modConflictBannerTitle; set => SetProperty(ref _modConflictBannerTitle, value); }

    private string _modConflictBannerDetail = "";
    public string ModConflictBannerDetail { get => _modConflictBannerDetail; set => SetProperty(ref _modConflictBannerDetail, value); }

    private bool _allowForceLaunchOnConflict;
    public bool AllowForceLaunchOnConflict
    {
        get => _allowForceLaunchOnConflict;
        set => SetProperty(ref _allowForceLaunchOnConflict, value);
    }

    // ---- World Composer ----
    public ObservableCollection<NearbyObjectDto> NearbyObjects { get; } = [];
    public ObservableCollection<WorldRuleDto> WorldRules { get; } = [];
    public ObservableCollection<WorldMeshDto> WorldMeshes { get; } = [];
    public IReadOnlyList<string> AvailableWorldActions { get; }

    private NearbyObjectDto? _selectedNearby;
    public NearbyObjectDto? SelectedNearby
    {
        get => _selectedNearby;
        set
        {
            if (SetProperty(ref _selectedNearby, value) && value is not null)
            {
                RuleClassInput = string.IsNullOrWhiteSpace(value.EntityClass) ? "*" : value.EntityClass;
                RuleMatchAssetInput = value.Asset;
                if (value.Pos.Length >= 3)
                {
                    RuleCenterX = value.Pos[0].ToString("F2", CultureInfo.InvariantCulture);
                    RuleCenterY = value.Pos[1].ToString("F2", CultureInfo.InvariantCulture);
                    RuleCenterZ = value.Pos[2].ToString("F2", CultureInfo.InvariantCulture);
                    RuleUseBounds = true;
                }
            }
        }
    }

    private WorldMeshDto? _selectedWorldMesh;
    public WorldMeshDto? SelectedWorldMesh
    {
        get => _selectedWorldMesh;
        set
        {
            if (SetProperty(ref _selectedWorldMesh, value) && value is not null)
            {
                RuleReplaceAssetInput = value.Asset;
            }
        }
    }

    private double _nearbyRadius = 25.0;
    public double NearbyRadius { get => _nearbyRadius; set => SetProperty(ref _nearbyRadius, value); }

    private bool _nearbyIncludeSmg = true;
    public bool NearbyIncludeSmg { get => _nearbyIncludeSmg; set => SetProperty(ref _nearbyIncludeSmg, value); }

    private string _worldMeshFilter = "";
    public string WorldMeshFilter { get => _worldMeshFilter; set => SetProperty(ref _worldMeshFilter, value); }

    private string _selectedWorldAction = "delete";
    public string SelectedWorldAction { get => _selectedWorldAction; set => SetProperty(ref _selectedWorldAction, value); }

    private string _ruleClassInput = "*";
    public string RuleClassInput { get => _ruleClassInput; set => SetProperty(ref _ruleClassInput, value); }

    private string _ruleMatchAssetInput = "";
    public string RuleMatchAssetInput { get => _ruleMatchAssetInput; set => SetProperty(ref _ruleMatchAssetInput, value); }

    private string _ruleReplaceAssetInput = "";
    public string RuleReplaceAssetInput { get => _ruleReplaceAssetInput; set => SetProperty(ref _ruleReplaceAssetInput, value); }

    private bool _ruleUseBounds;
    public bool RuleUseBounds { get => _ruleUseBounds; set => SetProperty(ref _ruleUseBounds, value); }

    private string _ruleCenterX = "0";
    public string RuleCenterX { get => _ruleCenterX; set => SetProperty(ref _ruleCenterX, value); }
    private string _ruleCenterY = "0";
    public string RuleCenterY { get => _ruleCenterY; set => SetProperty(ref _ruleCenterY, value); }
    private string _ruleCenterZ = "0";
    public string RuleCenterZ { get => _ruleCenterZ; set => SetProperty(ref _ruleCenterZ, value); }
    private string _ruleRadius = "5";
    public string RuleRadius { get => _ruleRadius; set => SetProperty(ref _ruleRadius, value); }

    private string _ruleDx = "0";
    public string RuleDx { get => _ruleDx; set => SetProperty(ref _ruleDx, value); }
    private string _ruleDy = "2";
    public string RuleDy { get => _ruleDy; set => SetProperty(ref _ruleDy, value); }
    private string _ruleDz = "0";
    public string RuleDz { get => _ruleDz; set => SetProperty(ref _ruleDz, value); }

    private int _worldMutatedCount;
    public int WorldMutatedCount { get => _worldMutatedCount; set => SetProperty(ref _worldMutatedCount, value); }

    // ---- Asset Composer (L1 & L2) ----
    public ObservableCollection<SoldierWeaponDto> SoldierWeapons { get; } = [];
    public ObservableCollection<SoldierPartDto> SoldierParts { get; } = [];
    public ObservableCollection<LoadedMeshDto> AssetMeshes { get; } = [];
    public ObservableCollection<SuperBundleRow> SuperBundles { get; } = [];
    public IReadOnlyList<string> AvailableWeaponViews { get; }
    public IReadOnlyList<string> BundlePresets { get; }

    private string _soldierSummary = "未检查士兵资产（请部署进入对局后点击“检查当前士兵”）";
    public string SoldierSummary { get => _soldierSummary; set => SetProperty(ref _soldierSummary, value); }

    private SoldierWeaponDto? _selectedWeapon;
    public SoldierWeaponDto? SelectedWeapon
    {
        get => _selectedWeapon;
        set
        {
            if (SetProperty(ref _selectedWeapon, value) && value is not null)
            {
                WeaponSelectorInput = value.Active ? "active" : value.Name;
            }
        }
    }

    private SoldierPartDto? _selectedSoldierPart;
    public SoldierPartDto? SelectedSoldierPart
    {
        get => _selectedSoldierPart;
        set
        {
            if (SetProperty(ref _selectedSoldierPart, value) && value is not null)
            {
                SoldierPartIndexInput = value.Index.ToString(CultureInfo.InvariantCulture);
            }
        }
    }

    private LoadedMeshDto? _selectedAssetMesh;
    public LoadedMeshDto? SelectedAssetMesh { get => _selectedAssetMesh; set => SetProperty(ref _selectedAssetMesh, value); }

    private SuperBundleRow? _selectedSuperBundle;
    public SuperBundleRow? SelectedSuperBundle { get => _selectedSuperBundle; set => SetProperty(ref _selectedSuperBundle, value); }

    private string _assetMeshFilter = "gewehr";
    public string AssetMeshFilter { get => _assetMeshFilter; set => SetProperty(ref _assetMeshFilter, value); }

    private string _weaponSelectorInput = "active";
    public string WeaponSelectorInput { get => _weaponSelectorInput; set => SetProperty(ref _weaponSelectorInput, value); }

    private string _selectedWeaponView = "both";
    public string SelectedWeaponView { get => _selectedWeaponView; set => SetProperty(ref _selectedWeaponView, value); }

    private string _assetTargetMeshInput = "";
    public string AssetTargetMeshInput { get => _assetTargetMeshInput; set => SetProperty(ref _assetTargetMeshInput, value); }

    private bool _assetAllowCrossType;
    public bool AssetAllowCrossType { get => _assetAllowCrossType; set => SetProperty(ref _assetAllowCrossType, value); }

    private string _soldierPartIndexInput = "0";
    public string SoldierPartIndexInput { get => _soldierPartIndexInput; set => SetProperty(ref _soldierPartIndexInput, value); }

    private string _superBundleFilter = "";
    public string SuperBundleFilter { get => _superBundleFilter; set => SetProperty(ref _superBundleFilter, value); }

    private string _bundlePathInput = "";
    public string BundlePathInput { get => _bundlePathInput; set => SetProperty(ref _bundlePathInput, value); }

    private int _bundleCompartment = 3;
    public int BundleCompartment { get => _bundleCompartment; set => SetProperty(ref _bundleCompartment, value); }

    private string _superBundleSummary = "点击“刷新 SuperBundle”查询引擎已注册与已挂载列表";
    public string SuperBundleSummary { get => _superBundleSummary; set => SetProperty(ref _superBundleSummary, value); }

    // ---- Entities & Camera ----
    public IReadOnlyList<string> AvailableEntityClasses { get; }
    public ObservableCollection<EntityItemDto> Entities { get; } = [];

    private string _selectedEntityClass = "ClientSoldierEntity";
    public string SelectedEntityClass { get => _selectedEntityClass; set => SetProperty(ref _selectedEntityClass, value); }

    private int _entityMaxCount = 128;
    public int EntityMaxCount { get => _entityMaxCount; set => SetProperty(ref _entityMaxCount, value); }

    private bool _cameraOverrideActive;
    public bool CameraOverrideActive { get => _cameraOverrideActive; set => SetProperty(ref _cameraOverrideActive, value); }

    private bool _cameraSuppressInput;
    public bool CameraSuppressInput { get => _cameraSuppressInput; set => SetProperty(ref _cameraSuppressInput, value); }

    private string _camX = "0";
    public string CamX { get => _camX; set => SetProperty(ref _camX, value); }
    private string _camY = "5";
    public string CamY { get => _camY; set => SetProperty(ref _camY, value); }
    private string _camZ = "0";
    public string CamZ { get => _camZ; set => SetProperty(ref _camZ, value); }
    private string _camYaw = "0";
    public string CamYaw { get => _camYaw; set => SetProperty(ref _camYaw, value); }
    private string _camPitch = "0";
    public string CamPitch { get => _camPitch; set => SetProperty(ref _camPitch, value); }
    private string _camFov = "70";
    public string CamFov { get => _camFov; set => SetProperty(ref _camFov, value); }

    // ---- Diagnostics & Logs ----
    public IReadOnlyList<string> AvailableIpcMethods { get; }
    private string _selectedIpcMethod = "world_status";
    public string SelectedIpcMethod { get => _selectedIpcMethod; set => SetProperty(ref _selectedIpcMethod, value); }

    private string _rawIpcParams = "{}";
    public string RawIpcParams { get => _rawIpcParams; set => SetProperty(ref _rawIpcParams, value); }

    private string _rawIpcOutput = "// 选择方法并点击“发送 IPC”执行任意 JSON-RPC 2.0 调试命令";
    public string RawIpcOutput { get => _rawIpcOutput; set => SetProperty(ref _rawIpcOutput, value); }

    private string _runtimeLogText = "";
    public string RuntimeLogText { get => _runtimeLogText; set => SetProperty(ref _runtimeLogText, value); }

    public ObservableCollection<ActivityLogEntry> ActivityLogs { get; } = [];

    // ---- Commands ----
    public AsyncRelayCommand RefreshNowCommand { get; }
    public AsyncRelayCommand AttachCommand { get; }
    public AsyncRelayCommand EjectCommand { get; }
    public AsyncRelayCommand LaunchAndInjectCommand { get; }
    public RelayCommand AutoDetectGameDirCommand { get; }
    public RelayCommand RefreshEnvironmentCommand { get; }
    public AsyncRelayCommand SwitchToOfflineCommand { get; }
    public AsyncRelayCommand SwitchToVanillaCommand { get; }
    public RelayCommand QuarantineForeignFilesCommand { get; }
    public AsyncRelayCommand ProbeRttiCommand { get; }
    public AsyncRelayCommand DumpTypeInfoCommand { get; }
    public AsyncRelayCommand RaycastCommand { get; }

    public AsyncRelayCommand RefreshModsCommand { get; }
    public AsyncRelayCommand LoadModFromPathCommand { get; }
    public AsyncRelayCommand LoadSelectedModCommand { get; }
    public AsyncRelayCommand UnloadSelectedModCommand { get; }
    public RelayCommand ToggleSelectedModEnabledCommand { get; }
    public RelayCommand DisableLegacyDinput8Command { get; }

    public AsyncRelayCommand InspectNearbyCommand { get; }
    public AsyncRelayCommand RefreshWorldRulesCommand { get; }
    public AsyncRelayCommand RefreshWorldMeshesCommand { get; }
    public AsyncRelayCommand AddWorldRuleCommand { get; }
    public AsyncRelayCommand ApplyWorldRulesCommand { get; }
    public AsyncRelayCommand RestoreWorldCommand { get; }
    public AsyncRelayCommand RestoreAndClearWorldCommand { get; }
    public AsyncRelayCommand QuickDeleteSelectedNearbyCommand { get; }
    public AsyncRelayCommand QuickDisableCollisionSelectedNearbyCommand { get; }

    public AsyncRelayCommand InspectSoldierCommand { get; }
    public AsyncRelayCommand SearchAssetMeshesCommand { get; }
    public AsyncRelayCommand ReplaceWeaponCommand { get; }
    public AsyncRelayCommand ReplaceSoldierPartCommand { get; }
    public AsyncRelayCommand RestoreAssetsCommand { get; }
    public AsyncRelayCommand RefreshSuperBundlesCommand { get; }
    public AsyncRelayCommand MountSelectedSuperBundleCommand { get; }
    public AsyncRelayCommand LoadBundleCommand { get; }
    public RelayCommand ApplyBundlePresetCommand { get; }
    public RelayCommand UseSelectedAssetMeshCommand { get; }

    public AsyncRelayCommand RefreshEntitiesCommand { get; }
    public RelayCommand SyncCameraFieldsFromLiveCommand { get; }
    public AsyncRelayCommand ApplyCameraOverrideCommand { get; }
    public AsyncRelayCommand ClearCameraOverrideCommand { get; }

    public AsyncRelayCommand SendRawIpcCommand { get; }
    public RelayCommand RefreshLogCommand { get; }
    public RelayCommand ClearActivityLogCommand { get; }

    // ---- Core Polling ----
    private async Task PollTickAsync()
    {
        if (_pollInFlight || _launchInFlight) return;
        _pollInFlight = true;
        try
        {
            var proc = await Task.Run(() => LauncherService.ProbeGameProcess("BF1OFFLINE"));
            IsGameRunning = proc.IsRunning;
            GamePid = proc.Pid;
            if (proc.IsRunning && string.IsNullOrWhiteSpace(GameExePath) && !string.IsNullOrWhiteSpace(proc.ExecutablePath))
            {
                GameExePath = proc.ExecutablePath;
            }

            var statusRes = await _ipc.CallAsync<RuntimeStatusDto>("status", connectTimeoutMs: 250, ioTimeoutMs: 1500);
            if (!statusRes.Ok || statusRes.Value is null)
            {
                IsIpcConnected = false;
                if (_wasConnected)
                {
                    _wasConnected = false;
                    _lastConnectedPid = 0;
                    _lastLoadedModsCount = -1;
                    AddLog("WARN", "Runtime IPC 连接已断开");
                    ResetLiveTelemetry();
                    RefreshLocalModListOnly();
                }
                return;
            }

            var st = statusRes.Value;
            IsIpcConnected = true;
            if (!_wasConnected || st.Pid != _lastConnectedPid)
            {
                _wasConnected = true;
                _lastConnectedPid = st.Pid;
                _lastLoadedModsCount = st.LoadedMods;
                AddLog("OK", $"已连接到 fc_runtime.dll v{st.Version} (PID {st.Pid}, 已载入模组: {st.LoadedMods})");
                _ = RefreshModsAsync();
                _ = RefreshWorldRulesAsync();
            }
            else if (st.LoadedMods != _lastLoadedModsCount)
            {
                _lastLoadedModsCount = st.LoadedMods;
                AddLog("INFO", $"检测到运行期模组状态更新（当前已加载 {st.LoadedMods} 个模组），已同步模组列表");
                _ = RefreshModsAsync();
            }

            RuntimeVersion = string.IsNullOrWhiteSpace(st.Version) ? "-" : $"v{st.Version}";
            RttiTypeCount = st.RttiTypeCount;
            ActiveHookCount = st.ActiveHooks;
            HostImageBase = string.IsNullOrWhiteSpace(st.ImageBase) ? "-" : st.ImageBase;
            HostSha256Short = st.Sha256.Length >= 16 ? st.Sha256[..16] + "..." : (string.IsNullOrEmpty(st.Sha256) ? "-" : st.Sha256);

            var wsRes = await _ipc.CallAsync<WorldStatusDto>("world_status", connectTimeoutMs: 250, ioTimeoutMs: 1500);
            if (wsRes.Ok && wsRes.Value is not null)
            {
                var ws = wsRes.Value;
                ActiveLevel = string.IsNullOrWhiteSpace(ws.LevelName) ? "(主菜单 / 未加载关卡)" : ws.LevelName;
                ScreenResolution = ws.Screen.Length >= 2 ? $"{ws.Screen[0]} × {ws.Screen[1]}" : "-";
                HookedFrames = ws.HookedFrames;
                _lastLiveCamera = ws.Camera;
                if (ws.Camera.Valid && ws.Camera.Pos.Length >= 3)
                {
                    LiveCameraSummary = $"({ws.Camera.Pos[0]:F2}, {ws.Camera.Pos[1]:F2}, {ws.Camera.Pos[2]:F2})  FOV {ws.Camera.FovDeg:F1}°";
                }
                else
                {
                    LiveCameraSummary = "相机视角尚未激活";
                }
            }

            var camRes = await _ipc.CallAsync<CameraStatusDto>("camera_status", connectTimeoutMs: 250, ioTimeoutMs: 1500);
            if (camRes.Ok && camRes.Value is not null)
            {
                CameraOverrideActive = camRes.Value.OverrideActive;
            }
        }
        finally
        {
            _pollInFlight = false;
        }
    }

    private void ResetLiveTelemetry()
    {
        RuntimeVersion = "-";
        ActiveLevel = "-";
        ScreenResolution = "-";
        HookedFrames = 0;
        RttiTypeCount = 0;
        ActiveHookCount = 0;
        LiveCameraSummary = "-";
        HostSha256Short = "-";
        HostImageBase = "-";
        CameraOverrideActive = false;
    }

    private async Task RefreshAllLiveAsync()
    {
        await PollTickAsync();
        if (IsIpcConnected)
        {
            await RefreshModsAsync();
            await RefreshWorldRulesAsync();
        }
        RefreshRuntimeLog();
    }

    // ---- Dashboard / Launcher Actions ----
    private async Task AttachAsync()
    {
        AddLog("INFO", "正在将 fc_runtime.dll 注入到 BF1OFFLINE.exe ...");
        var res = await _launcher.AttachAsync("BF1OFFLINE.exe");
        AddLog(res.Ok ? "OK" : "ERR", $"Attach (exit={res.ExitCode}): {FirstLine(res.Output)}");
        await Task.Delay(400);
        await PollTickAsync();
    }

    private async Task EjectAsync()
    {
        AddLog("INFO", "正在从 BF1OFFLINE.exe 安全卸载 fc_runtime.dll ...");
        var res = await _launcher.EjectAsync("BF1OFFLINE.exe");
        AddLog(res.Ok ? "OK" : "ERR", $"Eject (exit={res.ExitCode}): {FirstLine(res.Output)}");
        await Task.Delay(400);
        await PollTickAsync();
    }

    private void PersistSettings()
    {
        try
        {
            _envService.SaveSettings(new LauncherSettings
            {
                GameDirectory = GameDirectory,
                LaunchArgs = LaunchArgs,
                LaunchDelayMs = LaunchDelayMs,
                LaunchEarlyInject = LaunchEarlyInject
            });
        }
        catch
        {
            // Non-fatal
        }
    }

    private void AutoDetectGameDirectory()
    {
        string detected = LauncherService.DetectGameDirectory();
        if (string.IsNullOrWhiteSpace(detected))
        {
            AddLog("WARN", "未能自动探测到 Battlefield 1 目录，请点击「选择游戏目录」手动指定");
            return;
        }
        GameDirectory = detected;
        AddLog("OK", $"已探测到 Battlefield 1 目录: {detected}");
    }

    public void RefreshEnvironmentStatus(bool logResult = false)
    {
        var snap = _envService.InspectEnvironment(GameDirectory);
        EnvStorefront = snap.IsValidBf1Directory ? snap.Storefront : "未识别";
        EnvStatusBadge = snap.StatusSummary;
        IsEnvOfflineReady = snap.CanLaunchOffline;
        EnvTopPillText = snap.Mode switch
        {
            GameEnvironmentMode.OfflineReady => $"环境: 离线版 ({snap.Storefront})",
            GameEnvironmentMode.Vanilla => $"环境: 纯净原版 ({snap.Storefront})",
            GameEnvironmentMode.MixedOrIncomplete => "环境: 混合/不完整",
            GameEnvironmentMode.InvalidDirectory => "环境: 目录无效",
            _ => "环境: 待配置"
        };
        EnvNextStepHint = snap.NextStepHint;
        DatapackBadge = snap.IsDatapackImported ? $"已导入: {snap.DatapackDisplayName}" : "未导入（请先导入 .fcdatapack）";
        VanillaBackupBadge = snap.VanillaBackupSummary;
        OriginRegistryBadge = snap.IsOriginRedirectedForOffline
            ? "已防 EA App 弹窗 (sdiagnhost.exe)"
            : (string.IsNullOrWhiteSpace(snap.CurrentOriginClientPath)
                ? "未设置"
                : $"原版 ({Path.GetFileName(snap.CurrentOriginClientPath)})");

        HasForeignFiles = snap.ForeignFiles.Count > 0;
        ForeignFilesSummary = HasForeignFiles
            ? $"检测到 {snap.ForeignFiles.Count} 个非 FC 托管历史文件: {string.Join(", ", snap.ForeignFiles)}"
            : "";

        if (!string.IsNullOrWhiteSpace(snap.ConfiguredEmail) &&
            !string.Equals(snap.ConfiguredEmail, "YOUR_EA_MAIL", StringComparison.OrdinalIgnoreCase) &&
            string.IsNullOrWhiteSpace(EaEmailInput))
        {
            EaEmailInput = snap.ConfiguredEmail;
        }
        if (!string.IsNullOrWhiteSpace(snap.ConfiguredPlayerName) && OfflinePlayerNameInput == "FrostPlayer")
        {
            OfflinePlayerNameInput = snap.ConfiguredPlayerName;
        }

        CredentialsStatusText = snap.HasLicenseCache
            ? (snap.HasConfiguredCredentials ? "已缓存 Token (license_cache.txt) 且已保存账号" : "已缓存 Token (license_cache.txt)")
            : (snap.HasConfiguredCredentials ? "已配置本地 EA 账号（首次启动将联网拉取 Token）" : "未配置账号（首次离线激活需要填写 EA 账号密码）");

        if (snap.IsValidBf1Directory && string.IsNullOrWhiteSpace(GameExePath))
        {
            GameExePath = Path.Combine(snap.GameDirectory, OfflineEnvironmentService.OfflineExeName);
        }

        if (logResult)
        {
            AddLog("INFO", $"环境检测完成: {snap.StatusSummary} | Datapack={snap.IsDatapackImported} | VanillaBackup={snap.HasVanillaBackup}");
        }
    }

    public async Task ImportDatapackFromPathAsync(string archivePath)
    {
        if (_envBusy) return;
        _envBusy = true;
        IsEnvOperationBusy = true;
        AddLog("INFO", $"正在校验并导入离线数据包: {archivePath} ...");
        try
        {
            var res = await _envService.ImportDatapackAsync(archivePath);
            AddLog(res.Ok ? "OK" : "ERR", res.Message);
            RefreshEnvironmentStatus(logResult: false);
        }
        finally
        {
            _envBusy = false;
            IsEnvOperationBusy = false;
        }
    }

    private async Task SwitchToOfflineAsync()
    {
        if (_envBusy) return;
        _envBusy = true;
        IsEnvOperationBusy = true;
        AddLog("INFO", $"正在将 {GameDirectory} 切换至 Frost Compose 离线版 ...");
        try
        {
            var res = await _envService.SwitchToOfflineAsync(GameDirectory);
            AddLog(res.Ok ? "OK" : "ERR", res.Message);
            foreach (string w in res.WarningList) AddLog("WARN", w);
            RefreshEnvironmentStatus(logResult: false);
            RefreshLocalModListOnly();
        }
        finally
        {
            _envBusy = false;
            IsEnvOperationBusy = false;
        }
    }

    private async Task SwitchToVanillaAsync()
    {
        if (_envBusy) return;
        _envBusy = true;
        IsEnvOperationBusy = true;
        AddLog("INFO", $"正在将 {GameDirectory} 切回纯净原版（EAAC 联机洁净模式）...");
        try
        {
            var res = await _envService.SwitchToVanillaAsync(GameDirectory);
            AddLog(res.Ok ? "OK" : "ERR", res.Message);
            foreach (string w in res.WarningList) AddLog("WARN", w);
            RefreshEnvironmentStatus(logResult: false);
            RefreshLocalModListOnly();
        }
        finally
        {
            _envBusy = false;
            IsEnvOperationBusy = false;
        }
    }

    public void SaveOfflineCredentials(string password)
    {
        var res = _envService.SaveOfflineCredentials(GameDirectory, EaEmailInput, password, OfflinePlayerNameInput);
        AddLog(res.Ok ? "OK" : "ERR", res.Message);
        RefreshEnvironmentStatus(logResult: false);
    }

    private void QuarantineForeignFiles()
    {
        var res = _envService.QuarantineForeignFiles(GameDirectory);
        AddLog(res.Ok ? "OK" : "ERR", res.Message);
        RefreshEnvironmentStatus(logResult: false);
        RefreshLocalModListOnly();
    }

    private async Task LaunchAndInjectAsync()
    {
        // Validate BF1 offline environment readiness before launching
        string effectiveDir = !string.IsNullOrWhiteSpace(GameDirectory)
            ? GameDirectory
            : LauncherService.DetectGameDirectory(GameExePath);
        if (!string.IsNullOrWhiteSpace(effectiveDir))
        {
            var env = _envService.InspectEnvironment(effectiveDir);
            if (!env.IsValidBf1Directory)
            {
                AddLog("ERR", "请先在上方「BF1 游戏环境与离线安装」中选择有效的 Battlefield 1 游戏目录");
                return;
            }
            if (!env.CanLaunchOffline)
            {
                AddLog("ERR", $"当前游戏目录尚未就绪（{env.StatusSummary}）。{env.NextStepHint}");
                return;
            }
            if (!env.IsOriginRedirectedForOffline)
            {
                AddLog("INFO", "检测到 Origin 注册表已被 EA App 重置，正在自动切回离线防弹窗设置...");
                var regRes = _envService.EnsureOriginRegistryForOffline();
                AddLog(regRes.Ok ? "OK" : "WARN", regRes.Message);
                RefreshEnvironmentStatus(logResult: false);
            }
            if (string.IsNullOrWhiteSpace(GameExePath) || !File.Exists(GameExePath))
            {
                GameExePath = Path.Combine(effectiveDir, OfflineEnvironmentService.OfflineExeName);
            }
        }

        if (string.IsNullOrWhiteSpace(GameExePath) || !File.Exists(GameExePath))
        {
            AddLog("ERR", "请先选择有效的离线版 BF1OFFLINE.exe 路径（或完成上方离线环境安装）");
            return;
        }

        // Pre-launch deterministic conflict & dependency verification
        var (_, plan) = _modRegistry.DiscoverAllModsWithResolution([], AllowForceLaunchOnConflict);
        ApplyResolutionDiagnostics(plan);

        if (plan.HasFatalErrors)
        {
            string firstFatal = plan.Diagnostics.FirstOrDefault(d => d.Severity == ConflictSeverity.Fatal)?.Message ?? "存在缺失硬依赖或循环依赖";
            AddLog("ERR", $"启动已阻止（致命依赖错误）: {firstFatal}");
            return;
        }

        if (plan.HasSemanticConflicts && !AllowForceLaunchOnConflict)
        {
            string firstConflict = plan.Diagnostics.FirstOrDefault(d => d.Severity == ConflictSeverity.Conflict)?.Message ?? "检测到语义独占冲突";
            AddLog("WARN", $"检测到模组独占冲突: {firstConflict}。请禁用冲突方，或勾选「忽略独占冲突并强制启动」后再启动。");
            return;
        }

        string modeDesc = LaunchEarlyInject ? "早期注入 --early" : $"延迟 {LaunchDelayMs}ms";
        string forceDesc = (plan.HasSemanticConflicts && AllowForceLaunchOnConflict) ? ", 已强制启动" : "";
        string orderSummary = plan.LoadOrder.Count > 0 ? $"拓扑激活 {plan.LoadOrder.Count} 个模组: {string.Join(" -> ", plan.LoadOrder)}" : "无启用的清单元件模组";
        AddLog("INFO", $"正在启动并注入: {GameExePath} ({modeDesc}{forceDesc}; {orderSummary})");
        _launchInFlight = true;
        try
        {
            var res = await _launcher.LaunchAndInjectAsync(
                GameExePath, LaunchArgs, LaunchDelayMs, LaunchEarlyInject, AllowForceLaunchOnConflict);
            string lastLine = res.Output
                .Split(['\r', '\n'], StringSplitOptions.RemoveEmptyEntries)
                .LastOrDefault() ?? FirstLine(res.Output);
            AddLog(res.Ok ? "OK" : "ERR", $"Launch (exit={res.ExitCode}): {lastLine}");
        }
        finally
        {
            _launchInFlight = false;
        }
        await PollTickAsync();
    }

    private async Task ProbeRttiAsync()
    {
        var res = await _ipc.CallRawAsync("probe_rtti");
        if (!res.Ok)
        {
            AddLog("ERR", $"probe_rtti 失败: {res.ErrorMessage}");
            return;
        }
        AddLog("OK", $"RTTI 探测完成: {res.Result?.GetRawText()}");
        await PollTickAsync();
    }

    private async Task DumpTypeInfoAsync()
    {
        var res = await _ipc.CallRawAsync("dump_typeinfo", ioTimeoutMs: 20000);
        if (!res.Ok)
        {
            AddLog("ERR", $"dump_typeinfo 失败: {res.ErrorMessage}");
            return;
        }
        AddLog("OK", $"TypeInfo 导出成功: {res.Result?.GetRawText()}");
    }

    private async Task RaycastAsync()
    {
        var res = await _ipc.CallAsync<RayCastResultDto>("raycast", new { max_distance = 500.0 });
        if (!res.Ok || res.Value is null)
        {
            RaycastSummary = $"射线检测失败: {res.Error}";
            AddLog("ERR", RaycastSummary);
            return;
        }
        var r = res.Value;
        if (!r.Hit)
        {
            RaycastSummary = "未命中任何物理碰撞体（500m 内）";
        }
        else
        {
            RaycastSummary = $"命中 {r.EntityType} ({r.EntityData}) | 距离 {r.Distance:F2}m | 坐标 ({r.HitPos[0]:F2}, {r.HitPos[1]:F2}, {r.HitPos[2]:F2})";
        }
        AddLog("OK", RaycastSummary);
    }

    // ---- Mods Actions ----
    private void CheckLegacyDinput8()
    {
        string gameDir = LauncherService.DetectGameDirectory(GameExePath);
        if (!string.IsNullOrWhiteSpace(gameDir))
        {
            string diPath = Path.Combine(gameDir, "dinput8.dll");
            if (File.Exists(diPath))
            {
                LegacyDinput8Path = diPath;
                HasLegacyDinput8 = true;
                return;
            }
        }
        LegacyDinput8Path = "";
        HasLegacyDinput8 = false;
    }

    private void DisableLegacyDinput8()
    {
        CheckLegacyDinput8();
        if (!HasLegacyDinput8 || string.IsNullOrWhiteSpace(LegacyDinput8Path)) return;
        if (IsGameRunning)
        {
            AddLog("ERR", "游戏正在运行，请先关闭 BF1OFFLINE.exe 再移除旧版 dinput8.dll");
            return;
        }
        try
        {
            string bakPath = LegacyDinput8Path + ".legacy_disabled";
            File.Move(LegacyDinput8Path, bakPath, overwrite: true);
            CheckLegacyDinput8();
            AddLog("OK", $"已停用游戏目录旧版代理（已重命名为 {Path.GetFileName(bakPath)}），此后人机仅受 Frost Compose 模组开关控制");
        }
        catch (Exception ex)
        {
            AddLog("ERR", $"移除旧版 dinput8.dll 失败: {ex.Message}");
        }
    }

    private void ApplyResolutionDiagnostics(ModResolutionResult plan, ModDiagnosticsResponseDto? runtimeDiag = null)
    {
        var merged = new List<ConflictDiagnostic>(plan.Diagnostics);
        var seen = new HashSet<string>(
            plan.Diagnostics.Select(d => $"{d.Kind}|{d.ModA}|{d.ModB}|{d.Resource}"),
            StringComparer.OrdinalIgnoreCase);

        if (runtimeDiag is not null)
        {
            foreach (var rc in runtimeDiag.Conflicts)
            {
                string key = $"{rc.Kind}|{rc.ModA}|{rc.ModB}|{rc.Resource}";
                if (!seen.Add(key)) continue;

                var sev = rc.Severity.ToLowerInvariant() switch
                {
                    "fatal" => ConflictSeverity.Fatal,
                    "conflict" => ConflictSeverity.Conflict,
                    "warning" => ConflictSeverity.Warning,
                    _ => ConflictSeverity.Info
                };
                var diag = new ConflictDiagnostic
                {
                    Severity = sev,
                    Kind = rc.Kind,
                    ModA = rc.ModA,
                    ModB = rc.ModB,
                    Resource = rc.Resource,
                    ActionTaken = rc.ActionTaken,
                    Message = rc.Message
                };
                merged.Add(diag);

                if ((sev == ConflictSeverity.Fatal || sev == ConflictSeverity.Conflict) &&
                    _seenRuntimeConflictKeys.Add(key))
                {
                    AddLog(sev == ConflictSeverity.Fatal ? "ERR" : "WARN",
                        $"[启动期冲突] ({rc.Kind}) {rc.Message}");
                }
            }
        }
        else
        {
            _seenRuntimeConflictKeys.Clear();
        }

        ConflictDiagnostics.Clear();
        foreach (var d in merged)
        {
            ConflictDiagnostics.Add(d);
        }

        bool fatal = merged.Any(d => d.Severity == ConflictSeverity.Fatal) || (runtimeDiag?.HasFatalErrors == true);
        bool sem = merged.Any(d => d.Severity == ConflictSeverity.Conflict) || (runtimeDiag?.HasSemanticConflicts == true);
        HasModFatalErrors = fatal;
        HasModSemanticConflicts = sem;

        if (fatal)
        {
            var fatals = merged.Where(d => d.Severity == ConflictSeverity.Fatal).ToList();
            ModConflictBannerTitle = $"⛔ 检测到 {fatals.Count} 项致命依赖/启动期物理冲突";
            ModConflictBannerDetail = string.Join(" | ", fatals.Take(3).Select(d => d.Message));
        }
        else if (sem)
        {
            var sems = merged.Where(d => d.Severity == ConflictSeverity.Conflict).ToList();
            ModConflictBannerTitle = $"⚠ 检测到 {sems.Count} 项模组语义独占冲突（建议禁用冲突方，或勾选「忽略独占冲突并强制启动」）";
            ModConflictBannerDetail = string.Join(" | ", sems.Take(3).Select(d => d.Message));
        }
        else
        {
            ModConflictBannerTitle = "";
            ModConflictBannerDetail = "";
        }
    }

    private void RefreshLocalModListOnly()
    {
        CheckLegacyDinput8();
        var (items, plan) = _modRegistry.DiscoverAllModsWithResolution([], AllowForceLaunchOnConflict);
        Mods.Clear();
        foreach (var item in items) Mods.Add(item);
        ApplyResolutionDiagnostics(plan);
    }

    private async Task RefreshModsAsync()
    {
        CheckLegacyDinput8();
        var runtimeLoaded = new List<LoadedModDto>();
        ModDiagnosticsResponseDto? runtimeDiag = null;
        if (IsIpcConnected)
        {
            var res = await _ipc.CallAsync<ListModsResponseDto>("list_mods");
            if (res.Ok && res.Value is not null)
            {
                runtimeLoaded = res.Value.Mods;
            }
            var diagRes = await _ipc.CallAsync<ModDiagnosticsResponseDto>("get_mod_diagnostics");
            if (diagRes.Ok && diagRes.Value is not null)
            {
                runtimeDiag = diagRes.Value;
            }
        }

        string? prevId = SelectedMod?.Id;
        var (items, plan) = _modRegistry.DiscoverAllModsWithResolution(runtimeLoaded, AllowForceLaunchOnConflict);

        if (runtimeDiag is not null)
        {
            var rtById = runtimeDiag.Mods.ToDictionary(m => m.Id, StringComparer.OrdinalIgnoreCase);
            foreach (var item in items)
            {
                if (!item.IsManifestPackage || !rtById.TryGetValue(item.Id, out var rtm)) continue;
                item.LifecycleState = rtm.State.ToLowerInvariant() switch
                {
                    "active" => ModLifecycleState.Active,
                    "partial" => ModLifecycleState.Partial,
                    "yielded" => ModLifecycleState.Yielded,
                    "conflict_blocked" => ModLifecycleState.ConflictBlocked,
                    "failed" => ModLifecycleState.Failed,
                    _ => item.LifecycleState
                };
                if (!string.IsNullOrWhiteSpace(rtm.YieldedTo)) item.YieldedToModId = rtm.YieldedTo;
                if (!string.IsNullOrWhiteSpace(rtm.Reason)) item.DiagnosticSummary = rtm.Reason;
            }
        }

        Mods.Clear();
        foreach (var item in items) Mods.Add(item);
        ApplyResolutionDiagnostics(plan, runtimeDiag);

        if (!string.IsNullOrEmpty(prevId))
        {
            SelectedMod = Mods.FirstOrDefault(m => string.Equals(m.Id, prevId, StringComparison.OrdinalIgnoreCase));
        }
    }

    private void ToggleSelectedModEnabled()
    {
        if (SelectedMod is null || !SelectedMod.IsManifestPackage)
        {
            AddLog("WARN", "仅标准模组包（含 mod.json）支持启用/禁用启动清单持久化");
            return;
        }
        SelectedMod.IsEnabled = !SelectedMod.IsEnabled;
        PersistEnabledMods();
        AddLog("OK", $"{(SelectedMod.IsEnabled ? "已启用" : "已禁用")}模组 {SelectedMod.Name}（已保存至 mods/enabled_mods.json）");
        _ = RefreshModsAsync();
    }

    public void PersistEnabledMods()
    {
        var ids = Mods.Where(m => m.IsManifestPackage && m.IsEnabled).Select(m => m.Id);
        _modRegistry.SaveEnabledModIds(ids);
    }

    public void InstallFcmodPackage(string fcmodPath)
    {
        var (ok, modId, installedDir, err) = _modRegistry.InstallFcmodArchive(fcmodPath);
        if (!ok)
        {
            AddLog("ERR", err);
            return;
        }

        // Auto-enable newly installed .fcmod in mods/enabled_mods.json
        var enabled = _modRegistry.ReadEnabledModIds(out bool exists);
        if (!exists)
        {
            foreach (var m in Mods.Where(x => x.IsManifestPackage && x.IsEnabled)) enabled.Add(m.Id);
        }
        enabled.Add(modId);
        _modRegistry.SaveEnabledModIds(enabled);

        AddLog("OK", $"已安装并启用 .fcmod 模组 {modId} -> {installedDir}");
        _ = RefreshModsAsync();
    }

    public void OpenSelectedModConfigWindow(Window owner)
    {
        if (SelectedMod is null)
        {
            AddLog("WARN", "请先在模组列表中选择一个模组");
            return;
        }
        var (ok, provider, err) = _modRegistry.CreateConfigProvider(SelectedMod);
        if (!ok || provider is null)
        {
            AddLog("WARN", $"无法打开“{SelectedMod.Name}”的配置窗口: {err}");
            MessageBox.Show(owner, err, "模组配置不可用", MessageBoxButton.OK, MessageBoxImage.Information);
            return;
        }

        var ctx = new ModConfigContext
        {
            ModId = SelectedMod.Id,
            ModName = SelectedMod.Name,
            ModDirectory = SelectedMod.ModDirectory,
            GameDirectory = LauncherService.DetectGameDirectory(GameExePath),
            RepoRoot = _launcher.RepoRoot,
            IsRuntimeConnected = () => IsIpcConnected,
            SendIpcAsync = async (method, parameters) =>
            {
                var r = await _ipc.CallRawAsync(method, parameters);
                return (r.Ok, r.RawJson, r.ErrorMessage);
            },
            Log = AddLog
        };

        var win = new ModConfigWindow(SelectedMod, provider, ctx) { Owner = owner };
        win.ShowDialog();
    }

    private async Task LoadModByPathAsync(string path)
    {
        if (string.IsNullOrWhiteSpace(path))
        {
            AddLog("ERR", "请先指定或选择一个 Mod DLL 路径");
            return;
        }
        var res = await _ipc.CallRawAsync("load_mod", new { path });
        if (!res.Ok)
        {
            AddLog("ERR", $"加载 Mod 失败: {res.ErrorMessage}");
            return;
        }
        AddLog("OK", $"已加载 Mod: {Path.GetFileName(path)}");
        await RefreshModsAsync();
    }

    private async Task UnloadModByNameAsync(string name)
    {
        var res = await _ipc.CallRawAsync("unload_mod", new { name });
        if (!res.Ok)
        {
            AddLog("ERR", $"卸载 Mod 失败: {res.ErrorMessage}");
            return;
        }
        AddLog("OK", $"已卸载 Mod: {name}");
        await RefreshModsAsync();
    }

    // ---- World Composer Actions ----
    private async Task InspectNearbyAsync()
    {
        var res = await _ipc.CallAsync<InspectNearbyResponseDto>("inspect_nearby", new
        {
            radius = NearbyRadius,
            max = 96,
            include_smg = NearbyIncludeSmg
        });
        if (!res.Ok || res.Value is null)
        {
            AddLog("ERR", $"扫描附近物体失败: {res.Error}");
            return;
        }
        NearbyObjects.Clear();
        foreach (var o in res.Value.Objects) NearbyObjects.Add(o);
        AddLog("OK", $"附近 {NearbyRadius:F0}m 内扫描到 {NearbyObjects.Count} 个物体");
    }

    private async Task RefreshWorldRulesAsync()
    {
        var res = await _ipc.CallAsync<WorldRuleListResponseDto>("world_rule_list");
        if (!res.Ok || res.Value is null) return;
        WorldMutatedCount = res.Value.MutatedEntities;
        WorldRules.Clear();
        foreach (var r in res.Value.Rules) WorldRules.Add(r);
    }

    private async Task RefreshWorldMeshesAsync()
    {
        var res = await _ipc.CallAsync<WorldListMeshesResponseDto>("list_loaded_meshes", new
        {
            filter = WorldMeshFilter,
            max = 128
        });
        if (!res.Ok || res.Value is null)
        {
            AddLog("ERR", $"查询场景模型列表失败: {res.Error}");
            return;
        }
        WorldMeshes.Clear();
        foreach (var m in res.Value.Meshes) WorldMeshes.Add(m);
        AddLog("OK", $"列出 {WorldMeshes.Count} 个场景已加载 Mesh");
    }

    private async Task AddWorldRuleAsync()
    {
        var payload = new Dictionary<string, object>
        {
            ["action"] = SelectedWorldAction,
            ["class"] = string.IsNullOrWhiteSpace(RuleClassInput) ? "*" : RuleClassInput.Trim(),
            ["match_asset"] = RuleMatchAssetInput.Trim(),
            ["apply_now"] = true
        };

        if (SelectedWorldAction == "replace_mesh")
        {
            payload["replace_asset"] = RuleReplaceAssetInput.Trim();
        }
        if (RuleUseBounds &&
            TryParseDouble(RuleCenterX, out double cx) &&
            TryParseDouble(RuleCenterY, out double cy) &&
            TryParseDouble(RuleCenterZ, out double cz) &&
            TryParseDouble(RuleRadius, out double rad) && rad > 0)
        {
            payload["x"] = cx;
            payload["y"] = cy;
            payload["z"] = cz;
            payload["radius"] = rad;
        }
        if (SelectedWorldAction == "move")
        {
            if (TryParseDouble(RuleDx, out double dx)) payload["dx"] = dx;
            if (TryParseDouble(RuleDy, out double dy)) payload["dy"] = dy;
            if (TryParseDouble(RuleDz, out double dz)) payload["dz"] = dz;
        }

        var res = await _ipc.CallRawAsync("world_rule_add", payload);
        if (!res.Ok)
        {
            AddLog("ERR", $"添加世界规则失败: {res.ErrorMessage}");
            return;
        }
        AddLog("OK", $"已添加并应用世界规则 ({SelectedWorldAction}): {res.Result?.GetRawText()}");
        await RefreshWorldRulesAsync();
    }

    private async Task QuickNearbyActionAsync(string action)
    {
        if (SelectedNearby is null)
        {
            AddLog("WARN", "请先在“附近物体”列表中选择一个对象");
            return;
        }
        var payload = new Dictionary<string, object>
        {
            ["action"] = action,
            ["class"] = string.IsNullOrWhiteSpace(SelectedNearby.EntityClass) ? "*" : SelectedNearby.EntityClass,
            ["match_asset"] = SelectedNearby.Asset,
            ["apply_now"] = true
        };
        if (SelectedNearby.Pos.Length >= 3)
        {
            payload["x"] = SelectedNearby.Pos[0];
            payload["y"] = SelectedNearby.Pos[1];
            payload["z"] = SelectedNearby.Pos[2];
            payload["radius"] = 3.0;
        }
        var res = await _ipc.CallRawAsync("world_rule_add", payload);
        if (!res.Ok)
        {
            AddLog("ERR", $"快捷操作 {action} 失败: {res.ErrorMessage}");
            return;
        }
        AddLog("OK", $"快捷 {action} 成功 ({SelectedNearby.ShortAsset}): {res.Result?.GetRawText()}");
        await RefreshWorldRulesAsync();
        await InspectNearbyAsync();
    }

    private async Task ApplyWorldRulesAsync()
    {
        var res = await _ipc.CallRawAsync("world_apply_rules");
        if (!res.Ok)
        {
            AddLog("ERR", $"应用世界规则失败: {res.ErrorMessage}");
            return;
        }
        AddLog("OK", $"世界规则已重新应用: {res.Result?.GetRawText()}");
        await RefreshWorldRulesAsync();
    }

    private async Task RestoreWorldAsync(bool clearRules)
    {
        var res = await _ipc.CallRawAsync("world_restore", new { clear_rules = clearRules });
        if (!res.Ok)
        {
            AddLog("ERR", $"还原世界场景失败: {res.ErrorMessage}");
            return;
        }
        AddLog("OK", $"世界场景已还原 (clear_rules={clearRules}): {res.Result?.GetRawText()}");
        await RefreshWorldRulesAsync();
    }

    // ---- Asset Composer Actions (L1 & L2) ----
    private async Task InspectSoldierAsync()
    {
        var res = await _ipc.CallAsync<SoldierAssetsSnapshotDto>("asset_inspect_soldier");
        if (!res.Ok || res.Value is null)
        {
            SoldierSummary = $"检查士兵失败: {res.Error}";
            AddLog("ERR", SoldierSummary);
            return;
        }
        var s = res.Value;
        SoldierSummary = $"Soldier {s.Soldier} | 武器 {s.Weapons.Count} 把 | 部位 {s.PartCount}/{s.PartCapacity} | Customization {s.Customization}";
        SoldierWeapons.Clear();
        foreach (var w in s.Weapons) SoldierWeapons.Add(w);
        SoldierParts.Clear();
        foreach (var p in s.Parts) SoldierParts.Add(p);
        AddLog("OK", SoldierSummary);
    }

    private async Task SearchAssetMeshesAsync()
    {
        var res = await _ipc.CallAsync<AssetListMeshesResponseDto>("asset_list_meshes", new
        {
            filter = AssetMeshFilter.Trim(),
            max = 200
        });
        if (!res.Ok || res.Value is null)
        {
            AddLog("ERR", $"查询 MeshSet 注册表失败: {res.Error}");
            return;
        }
        AssetMeshes.Clear();
        foreach (var m in res.Value.Meshes) AssetMeshes.Add(m);
        AddLog("OK", $"从 g_MeshSetRegistry 检索到 {AssetMeshes.Count} 个匹配模型");
    }

    private async Task ReplaceWeaponAsync()
    {
        if (string.IsNullOrWhiteSpace(AssetTargetMeshInput))
        {
            AddLog("ERR", "请先填写或从 MeshSet 目录双击填入目标模型名称");
            return;
        }
        var res = await _ipc.CallRawAsync("asset_replace_weapon", new
        {
            weapon = string.IsNullOrWhiteSpace(WeaponSelectorInput) ? "active" : WeaponSelectorInput.Trim(),
            view = SelectedWeaponView,
            target = AssetTargetMeshInput.Trim(),
            allow_cross_type = AssetAllowCrossType
        });
        if (!res.Ok)
        {
            AddLog("ERR", $"替换武器模型失败: {res.ErrorMessage}");
            return;
        }
        AddLog("OK", $"武器模型替换成功: {res.Result?.GetRawText()}");
        await InspectSoldierAsync();
    }

    private async Task ReplaceSoldierPartAsync()
    {
        if (string.IsNullOrWhiteSpace(AssetTargetMeshInput))
        {
            AddLog("ERR", "请先填写目标 Mesh 名称");
            return;
        }
        if (!int.TryParse(SoldierPartIndexInput, out int idx) || idx < 0)
        {
            AddLog("ERR", "请输入有效的非负士兵部位索引");
            return;
        }
        var res = await _ipc.CallRawAsync("asset_replace_soldier_part", new
        {
            index = idx,
            target = AssetTargetMeshInput.Trim(),
            allow_cross_type = AssetAllowCrossType
        });
        if (!res.Ok)
        {
            AddLog("ERR", $"替换士兵部位失败: {res.ErrorMessage}");
            return;
        }
        AddLog("OK", $"士兵部位 #{idx} 替换成功: {res.Result?.GetRawText()}");
        await InspectSoldierAsync();
    }

    private async Task RestoreAssetsAsync()
    {
        var res = await _ipc.CallRawAsync("asset_restore");
        if (!res.Ok)
        {
            AddLog("ERR", $"还原资产失败: {res.ErrorMessage}");
            return;
        }
        AddLog("OK", $"已还原所有武器/角色模型修改: {res.Result?.GetRawText()}");
        await InspectSoldierAsync();
    }

    private async Task RefreshSuperBundlesAsync()
    {
        var allRes = await _ipc.CallAsync<SuperBundleListDto>("asset_list_superbundles", new { filter = SuperBundleFilter.Trim() });
        var mountedRes = await _ipc.CallAsync<SuperBundleListDto>("asset_list_mounted_superbundles");
        if (!allRes.Ok || allRes.Value is null)
        {
            AddLog("ERR", $"查询 SuperBundle 失败: {allRes.Error}");
            return;
        }
        var mountedSet = new HashSet<string>(
            mountedRes.Ok && mountedRes.Value is not null ? mountedRes.Value.Mounted : [],
            StringComparer.OrdinalIgnoreCase);

        SuperBundles.Clear();
        foreach (string sb in allRes.Value.SuperBundles)
        {
            SuperBundles.Add(new SuperBundleRow { Name = sb, IsMounted = mountedSet.Contains(sb) });
        }
        SuperBundleSummary = $"共匹配 {SuperBundles.Count} 个 SuperBundle（当前已挂载 {mountedSet.Count} 个）";
        AddLog("OK", SuperBundleSummary);
    }

    private async Task MountSelectedSuperBundleAsync()
    {
        if (SelectedSuperBundle is null)
        {
            AddLog("WARN", "请先在列表中选择一个 SuperBundle");
            return;
        }
        AddLog("INFO", $"正在挂载 SuperBundle: {SelectedSuperBundle.Name} ...");
        var res = await _ipc.CallRawAsync("asset_mount_superbundle", new { name = SelectedSuperBundle.Name }, ioTimeoutMs: 20000);
        if (!res.Ok)
        {
            AddLog("ERR", $"挂载失败: {res.ErrorMessage}");
            return;
        }
        AddLog("OK", $"SuperBundle 挂载成功: {SelectedSuperBundle.Name}");
        await RefreshSuperBundlesAsync();
    }

    private async Task LoadBundleAsync()
    {
        if (string.IsNullOrWhiteSpace(BundlePathInput))
        {
            AddLog("ERR", "请输入要加载的独立 BlueprintBundle 路径（如 weapons/gewehr98_1p_bpb）");
            return;
        }
        AddLog("INFO", $"正在流式加载 Bundle: {BundlePathInput.Trim()} -> Comp[{BundleCompartment}] ...");
        var res = await _ipc.CallRawAsync("asset_load_bundle", new
        {
            bundle = BundlePathInput.Trim(),
            compartment = BundleCompartment,
            timeout_ms = 15000,
            allow_level_bundle = false
        }, ioTimeoutMs: 25000);

        if (!res.Ok)
        {
            AddLog("ERR", $"Bundle 加载失败: {res.ErrorMessage}");
            return;
        }
        AddLog("OK", $"Bundle 流式加载完成: {res.Result?.GetRawText()}");
    }

    // ---- Entities & Camera Actions ----
    private async Task RefreshEntitiesAsync()
    {
        var res = await _ipc.CallAsync<ListEntitiesResponseDto>("list_entities", new
        {
            @class = SelectedEntityClass,
            max = Math.Clamp(EntityMaxCount, 1, 1024)
        });
        if (!res.Ok || res.Value is null)
        {
            AddLog("ERR", $"枚举实体失败: {res.Error}");
            return;
        }
        Entities.Clear();
        foreach (var e in res.Value.Entities) Entities.Add(e);
        AddLog("OK", $"枚举到 {Entities.Count} 个 {res.Value.ClassName}");
    }

    private void SyncCameraFieldsFromLive()
    {
        if (!_lastLiveCamera.Valid || _lastLiveCamera.Pos.Length < 3 || _lastLiveCamera.Forward.Length < 3)
        {
            AddLog("WARN", "当前无有效实时相机姿态");
            return;
        }
        CamX = _lastLiveCamera.Pos[0].ToString("F2", CultureInfo.InvariantCulture);
        CamY = _lastLiveCamera.Pos[1].ToString("F2", CultureInfo.InvariantCulture);
        CamZ = _lastLiveCamera.Pos[2].ToString("F2", CultureInfo.InvariantCulture);
        double yaw = Math.Atan2(_lastLiveCamera.Forward[0], -_lastLiveCamera.Forward[2]);
        double pitch = Math.Asin(Math.Clamp(_lastLiveCamera.Forward[1], -0.999, 0.999));
        CamYaw = yaw.ToString("F3", CultureInfo.InvariantCulture);
        CamPitch = pitch.ToString("F3", CultureInfo.InvariantCulture);
        CamFov = (_lastLiveCamera.FovDeg > 1 ? _lastLiveCamera.FovDeg : 70.0).ToString("F1", CultureInfo.InvariantCulture);
        AddLog("INFO", "已同步当前相机位置与朝向到接管表单");
    }

    private async Task ApplyCameraOverrideAsync()
    {
        if (!TryParseDouble(CamX, out double x) ||
            !TryParseDouble(CamY, out double y) ||
            !TryParseDouble(CamZ, out double z) ||
            !TryParseDouble(CamYaw, out double yaw) ||
            !TryParseDouble(CamPitch, out double pitch) ||
            !TryParseDouble(CamFov, out double fov))
        {
            AddLog("ERR", "相机参数包含无效数字");
            return;
        }

        var res = await _ipc.CallRawAsync("camera_override", new
        {
            x, y, z, yaw, pitch, fov,
            suppress_input = CameraSuppressInput
        });
        if (!res.Ok)
        {
            AddLog("ERR", $"相机接管失败: {res.ErrorMessage}");
            return;
        }
        CameraOverrideActive = true;
        AddLog("OK", $"已接管游戏相机: ({x:F2}, {y:F2}, {z:F2}) FOV={fov:F1}°");
    }

    private async Task ClearCameraOverrideAsync()
    {
        var res = await _ipc.CallRawAsync("camera_clear");
        if (!res.Ok)
        {
            AddLog("ERR", $"释放相机失败: {res.ErrorMessage}");
            return;
        }
        CameraOverrideActive = false;
        AddLog("OK", "已释放相机接管，恢复默认游戏控制");
    }

    // ---- Diagnostics ----
    private async Task SendRawIpcAsync()
    {
        string method = SelectedIpcMethod.Trim();
        if (string.IsNullOrEmpty(method)) return;

        var res = await _ipc.CallRawAsync(method, RawIpcParams, ioTimeoutMs: 20000);
        if (!res.Ok)
        {
            RawIpcOutput = $"[ERROR] {res.ErrorMessage}\n{res.RawJson}";
            AddLog("ERR", $"IPC {method} 失败: {res.ErrorMessage}");
            return;
        }

        try
        {
            using var doc = JsonDocument.Parse(res.RawJson);
            RawIpcOutput = JsonSerializer.Serialize(doc.RootElement, PrettyJson);
        }
        catch
        {
            RawIpcOutput = res.RawJson;
        }
        AddLog("OK", $"IPC {method} 执行成功");
    }

    private void RefreshRuntimeLog()
    {
        RuntimeLogText = _launcher.ReadRuntimeLogTail(150);
    }

    // ---- Helpers ----
    public void AddLog(string level, string message)
    {
        void Append()
        {
            ActivityLogs.Insert(0, new ActivityLogEntry(DateTime.Now.ToString("HH:mm:ss"), level, message));
            while (ActivityLogs.Count > 100) ActivityLogs.RemoveAt(ActivityLogs.Count - 1);
        }

        var dispatcher = Application.Current?.Dispatcher;
        if (dispatcher is null || dispatcher.CheckAccess())
            Append();
        else
            dispatcher.Invoke(Append);
    }

    private static bool TryParseDouble(string text, out double val)
        => double.TryParse(text.Trim(), NumberStyles.Float, CultureInfo.InvariantCulture, out val);

    private static string FirstLine(string s)
    {
        if (string.IsNullOrWhiteSpace(s)) return "(无输出)";
        int idx = s.IndexOfAny(['\r', '\n']);
        return idx > 0 ? s[..idx] : s;
    }

    public void Dispose()
    {
        _pollTimer.Stop();
        _ipc.Dispose();
    }
}
