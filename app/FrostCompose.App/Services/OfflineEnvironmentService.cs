using System.Diagnostics;
using System.IO;
using System.IO.Compression;
using System.Net.Http;
using System.Security.Cryptography;
using System.Text;
using System.Text.Json;
using System.Text.Json.Serialization;
using Microsoft.Win32;

namespace FrostCompose.App.Services;

public enum GameEnvironmentMode
{
    NotConfigured,
    InvalidDirectory,
    Vanilla,
    OfflineReady,
    MixedOrIncomplete
}

public sealed class DatapackFileEntry
{
    [JsonPropertyName("path")]
    public string Path { get; set; } = "";

    [JsonPropertyName("role")]
    public string Role { get; set; } = "";

    [JsonPropertyName("size")]
    public long Size { get; set; }

    [JsonPropertyName("sha256")]
    public string Sha256 { get; set; } = "";
}

public sealed class DatapackManifest
{
    [JsonPropertyName("schema_version")]
    public int SchemaVersion { get; set; }

    [JsonPropertyName("target_game_build")]
    public string TargetGameBuild { get; set; } = "";
    [JsonPropertyName("host_profile")]
    public string HostProfile { get; set; } = "";
    [JsonPropertyName("host_exe")]
    public string HostExe { get; set; } = "";

    [JsonPropertyName("format")]
    public string Format { get; set; } = "";

    [JsonPropertyName("id")]
    public string Id { get; set; } = "";

    [JsonPropertyName("name")]
    public string Name { get; set; } = "";

    [JsonPropertyName("version")]
    public string Version { get; set; } = "";

    [JsonPropertyName("target_game")]
    public string TargetGame { get; set; } = "";

    [JsonPropertyName("min_framework_version")]
    public string MinFrameworkVersion { get; set; } = "";

    [JsonPropertyName("files")]
    public List<DatapackFileEntry> Files { get; set; } = [];
}

public sealed class LauncherSettings
{
    [JsonPropertyName("game_directory")]
    public string GameDirectory { get; set; } = "";

    [JsonPropertyName("selected_launch_profile")]
    public string SelectedLaunchProfile { get; set; } = "vanilla"; // "vanilla" | "offline"

    [JsonPropertyName("player_name")]
    public string PlayerName { get; set; } = "FrostPlayer";

    [JsonPropertyName("launch_args")]
    public string LaunchArgs { get; set; } = "";

    [JsonPropertyName("theme")]
    public string Theme { get; set; } = "Dark";

    [JsonPropertyName("accent_color")]
    public string AccentColor { get; set; } = "#60CDFF";

    [JsonPropertyName("oobe_completed")]
    public bool OobeCompleted { get; set; }

    [JsonPropertyName("shared_assets_directory")]
    public string SharedAssetsDirectory { get; set; } = "";
}

public sealed record EnvOperationResult(bool Ok, string Message, IReadOnlyList<string>? Warnings = null)
{
    public IReadOnlyList<string> WarningList => Warnings ?? [];
}

public sealed class Bf1EnvironmentSnapshot
{
    public string GameDirectory { get; set; } = "";
    public bool IsValidBf1Directory { get; set; }
    public string Storefront { get; set; } = "未知";
    public GameEnvironmentMode Mode { get; set; } = GameEnvironmentMode.NotConfigured;
    public bool HasOfflineExe { get; set; }
    public bool HasLsxDll { get; set; } // Built-in local NativeLsxServer
    public bool HasConfigTxt { get; set; }
    public string ConfiguredPlayerName { get; set; } = "FrostPlayer";
    public bool IsDatapackImported { get; set; }
    public string DatapackDisplayName { get; set; } = "未导入";
    public bool HasVanillaBackup { get; set; }
    public string VanillaBackupSummary { get; set; } = "只读挂载游戏目录，无需备份";
    public string CurrentOriginClientPath { get; set; } = "";
    public bool IsOriginRedirectedForOffline { get; set; }
    public List<string> ForeignFiles { get; set; } = [];
    public string StatusSummary { get; set; } = "";
    public string NextStepHint { get; set; } = "";

    public bool CanLaunchOffline =>
        IsValidBf1Directory &&
        Mode == GameEnvironmentMode.OfflineReady &&
        IsDatapackImported &&
        HasOfflineExe;
}

public interface IOriginRegistryAccessor
{
    string ReadOriginClientPath();
    EnvOperationResult WriteOriginClientPath(string targetPath);
}

public interface IGameProcessChecker
{
    bool IsAnyBf1ProcessRunning(out string runningProcessName);
}

public interface ITrustedDatapackCatalog
{
    TrustedDatapackRelease? FindByArchiveSha256(string archiveSha256Lower);
    string ReleasePageUrl { get; }
}

public sealed class DefaultTrustedDatapackCatalog : ITrustedDatapackCatalog
{
    private readonly Dictionary<string, TrustedDatapackRelease> _bySha;

    public string ReleasePageUrl { get; }
    public int Count => _bySha.Count;

    public DefaultTrustedDatapackCatalog(
        IEnumerable<TrustedDatapackRelease>? releases = null,
        string releasePageUrl = OfflineEnvironmentService.OfficialDatapackReleasePageUrl)
    {
        ReleasePageUrl = releasePageUrl;
        _bySha = new Dictionary<string, TrustedDatapackRelease>(StringComparer.OrdinalIgnoreCase);
        if (releases is not null)
        {
            foreach (var r in releases)
            {
                if (r is null || !IsValidSha256Hex(r.ArchiveSha256) || !IsValidSha256Hex(r.ManifestSha256) ||
                    !_bySha.TryAdd(r.ArchiveSha256, r)) throw new InvalidDataException("发布记录摘要无效或重复");
            }
        }
    }

    public static bool IsValidSha256Hex(string? value)
    {
        return value is { Length: 64 } && value.All(c => c is >= '0' and <= '9' or >= 'a' and <= 'f');
    }

    public static bool TryParseReleasesJson(string json, out List<TrustedDatapackRelease> releases)
    {
        releases = [];
        if (string.IsNullOrWhiteSpace(json)) return false;
        try
        {
            var items = JsonSerializer.Deserialize<List<TrustedDatapackRelease>>(json, OfflineEnvironmentService.StrictJson);
            if (items is not { Count: > 0 and <= 1024 }) return false;
            _ = new DefaultTrustedDatapackCatalog(items);
            releases = items;
            return true;
        }
        catch
        {
            return false;
        }
    }

    public static DefaultTrustedDatapackCatalog LoadFromFileOrDefault(string catalogFilePath)
    {
        try
        {
            if (File.Exists(catalogFilePath))
            {
                string raw = File.ReadAllText(catalogFilePath, Encoding.UTF8);
                if (TryParseReleasesJson(raw, out var items))
                {
                    return new DefaultTrustedDatapackCatalog(items);
                }
            }
        }
        catch
        {
            // Malformed local catalog falls back to empty (fail-closed)
        }
        return new DefaultTrustedDatapackCatalog();
    }

    public TrustedDatapackRelease? FindByArchiveSha256(string archiveSha256Lower)
    {
        if (string.IsNullOrWhiteSpace(archiveSha256Lower)) return null;
        return _bySha.TryGetValue(archiveSha256Lower.Trim().ToLowerInvariant(), out var rec) ? rec : null;
    }
}

public sealed class WindowsOriginRegistryAccessor : IOriginRegistryAccessor
{
    private const string OriginSubKey = @"SOFTWARE\WOW6432Node\Origin";
    private const string ValueName = "ClientPath";

    public string ReadOriginClientPath()
    {
        try
        {
            using var hklm = RegistryKey.OpenBaseKey(RegistryHive.LocalMachine, RegistryView.Registry64);
            using var key = hklm.OpenSubKey(OriginSubKey, writable: false);
            return (key?.GetValue(ValueName) as string)?.Trim() ?? "";
        }
        catch
        {
            return "";
        }
    }

    public EnvOperationResult WriteOriginClientPath(string targetPath)
    {
        return new EnvOperationResult(false, "已启用进程内虚拟化，禁止写入宿主机 HKLM 注册表");
    }
}

public sealed class WindowsGameProcessChecker : IGameProcessChecker
{
    public bool IsAnyBf1ProcessRunning(out string runningProcessName)
    {
        foreach (string name in new[] { "bf1_no_drm", "bf1", "bf1Trial" })
        {
            try
            {
                var procs = Process.GetProcessesByName(name);
                if (procs.Length > 0)
                {
                    foreach (var p in procs) p.Dispose();
                    runningProcessName = name + ".exe";
                    return true;
                }
            }
            catch
            {
                // Ignore transient query errors
            }
        }
        runningProcessName = "";
        return false;
    }
}

public sealed partial class OfflineEnvironmentService
{
    public const string CurrentFrameworkVersion = "0.3.0";
    public const int RequiredDatapackSchemaVersion = 3;
    public const string RequiredDatapackFormat = "fc-bf1-offline-datapack";
    public const string OfficialDatapackReleasePageUrl = "https://github.com/siilm/Frost-Compose";
    public const string OfficialDatapackCatalogUrl = "https://raw.githubusercontent.com/siilm/Frost-Compose/main/official_datapack_releases.json";
    public const string OfficialDatapackCatalogFallbackUrl = "https://gitee.com/siilm/frost-compose-release/raw/master/official_datapack_releases.json";

    public const string ManifestName = "datapack.json";

    public const string OfflineOriginClientPath = @"C:\Windows\System32\sdiagnhost.exe";
    public const string DefaultEaDesktopClientPath = @"C:\Program Files\Electronic Arts\EA Desktop\EA Desktop\EADesktop.exe";

    private static readonly HashSet<string> OfficialVanillaRootFiles = new(StringComparer.OrdinalIgnoreCase)
    {
        "amd_ags_x64.dll",
        "bf1.exe",
        "bf1Trial.exe",
        "EAAntiCheat.cfg",
        "EAAntiCheat.GameServiceLauncher.dll",
        "EAAntiCheat.GameServiceLauncher.exe",
        "EAAntiCheat.Installer.exe",
        "EAAntiCheat.splash.png",
        "EAappInstaller_installScript.vdf",
        "EAJavelinInstaller_installscript.vdf",
        "EAStore.ini",
        "EAWebKit64.dll",
        "Engine.BuildInfo_Win64_retail.dll",
        "Extension.Twinkle.Codec_Win64_retail.dll",
        "Extension.Twinkle.JavaScriptCore_Win64_retail.dll",
        "installScript.vdf",
        "preloader_l.dll",
        "steam_appid.txt",
        "user.cfg",
        "version.json"
    };

    private static readonly HashSet<string> ForeignScanExtensions = new(StringComparer.OrdinalIgnoreCase)
    {
        ".dll",
        ".bf1pack",
        ".db",
        ".ini",
        ".txt",
        ".log",
        ".legacy_disabled"
    };

    private static readonly JsonSerializerOptions JsonOpts = new()
    {
        PropertyNameCaseInsensitive = true,
        WriteIndented = true
    };

    private static readonly HttpClient SharedHttpClient = CreateHttpClient();

    private readonly IOriginRegistryAccessor _registry;
    private readonly IGameProcessChecker _processChecker;
    private readonly Func<string, CancellationToken, Task<string>>? _remoteCatalogFetcher;
    private readonly bool _allowRemoteRefresh;
    private readonly object _catalogLock = new();
    private ITrustedDatapackCatalog _trustedCatalog;

    public bool DevMode { get; }
    public string AppRoot { get; }
    public string StateDir { get; }
    public string SettingsFilePath { get; }
    public string InstalledDatapackRecordPath { get; }
    public string TrustedCatalogFilePath { get; }
    public OfflineEnvironmentService(
        string appRoot,
        IOriginRegistryAccessor? registry = null,
        IGameProcessChecker? processChecker = null,
        ITrustedDatapackCatalog? trustedCatalog = null,
        bool devMode = false,
        Func<string, CancellationToken, Task<string>>? remoteCatalogFetcher = null)
    {
        DevMode = devMode;
        AppRoot = Path.TrimEndingDirectorySeparator(Path.GetFullPath(appRoot));
        StateDir = Path.Combine(AppRoot, "state", DevMode ? "v3-dev" : "v3");
        SettingsFilePath = Path.Combine(StateDir, "launcher_settings.json");
        InstalledDatapackRecordPath = Path.Combine(StateDir, "installed_datapack.json");
        TrustedCatalogFilePath = Path.Combine(StateDir, "official_datapack_releases_v3.json");

        _registry = registry ?? new WindowsOriginRegistryAccessor();
        _processChecker = processChecker ?? new WindowsGameProcessChecker();
        _remoteCatalogFetcher = remoteCatalogFetcher;
        // Fetch from GitHub, then Gitee by default, or whenever an explicit fetcher is injected;
        // preserve static custom test catalogs when no remote fetcher is supplied.
        _allowRemoteRefresh = remoteCatalogFetcher is not null || trustedCatalog is null;
        _trustedCatalog = trustedCatalog ?? DefaultTrustedDatapackCatalog.LoadFromFileOrDefault(TrustedCatalogFilePath);
    }

    private static HttpClient CreateHttpClient()
    {
        var client = new HttpClient { Timeout = TimeSpan.FromSeconds(10), MaxResponseContentBufferSize = 1048576 };
        client.DefaultRequestHeaders.UserAgent.ParseAdd("FrostCompose/0.3");
        return client;
    }

    private ITrustedDatapackCatalog CurrentCatalog
    {
        get { lock (_catalogLock) return _trustedCatalog; }
    }

    public async Task<EnvOperationResult> RefreshTrustedCatalogAsync(CancellationToken ct = default)
    {
        if (!_allowRemoteRefresh)
        {
            return new EnvOperationResult(true, "使用本地静态发布记录");
        }

        string[] urls = [OfficialDatapackCatalogUrl, OfficialDatapackCatalogFallbackUrl];
        string? lastError = null;
        foreach (string url in urls)
        {
            try
            {
                using var request = CancellationTokenSource.CreateLinkedTokenSource(ct);
                request.CancelAfter(TimeSpan.FromSeconds(10));
                string json = _remoteCatalogFetcher is not null
                    ? await _remoteCatalogFetcher(url, request.Token)
                    : await SharedHttpClient.GetStringAsync(url, request.Token);
                ct.ThrowIfCancellationRequested();
                if (!DefaultTrustedDatapackCatalog.TryParseReleasesJson(json, out var releases))
                {
                    lastError = "仓库返回的发布记录格式无效或为空";
                    continue;
                }

                var updated = new DefaultTrustedDatapackCatalog(releases, CurrentCatalog.ReleasePageUrl);
                Directory.CreateDirectory(StateDir);
                CheckPath(StateDir);
                string temp = TrustedCatalogFilePath + $".{Guid.NewGuid():N}.tmp";
                try
                {
                    File.WriteAllText(temp, json, new UTF8Encoding(false));
                    lock (_catalogLock)
                    {
                        File.Move(temp, TrustedCatalogFilePath, overwrite: true);
                        _trustedCatalog = updated;
                    }
                }
                finally { File.Delete(temp); }
                string source = url == OfficialDatapackCatalogFallbackUrl ? "Gitee" :
                    url == OfficialDatapackCatalogUrl ? "GitHub" : "自定义源";
                return new EnvOperationResult(true, $"已从 {source} 同步 {releases.Count} 条可信数据包记录");
            }
            catch (OperationCanceledException) when (!ct.IsCancellationRequested)
            {
                lastError = "请求超时（10 秒）";
            }
            catch (OperationCanceledException) { throw; }
            catch (Exception ex)
            {
                lastError = ex.Message;
            }
        }

        return new EnvOperationResult(false, $"无法同步可信数据包发布记录：{lastError}");
    }

    public static List<string> DetectUnmanagedForeignFiles(string gameDir)
    {
        var found = new List<string>();
        if (string.IsNullOrWhiteSpace(gameDir) || !Directory.Exists(gameDir)) return found;
        try
        {
            foreach (string fullPath in Directory.EnumerateFiles(gameDir, "*", SearchOption.TopDirectoryOnly))
            {
                string name = Path.GetFileName(fullPath);
                if (OfficialVanillaRootFiles.Contains(name))
                    continue;
                string ext = Path.GetExtension(name);
                if (ForeignScanExtensions.Contains(ext))
                {
                    found.Add(name);
                }
            }
            found.Sort(StringComparer.OrdinalIgnoreCase);
        }
        catch
        {
            // Ignore enumeration errors
        }
        return found;
    }

    public LauncherSettings LoadSettings()
    {
        try
        {
            if (File.Exists(SettingsFilePath))
            {
                var loaded = JsonSerializer.Deserialize<LauncherSettings>(File.ReadAllText(SettingsFilePath), JsonOpts);
                if (loaded is not null) return loaded;
            }
        }
        catch
        {
            // Ignore malformed settings and return defaults
        }
        return new LauncherSettings();
    }

    public void SaveSettings(LauncherSettings settings)
    {
        Directory.CreateDirectory(StateDir);
        File.WriteAllText(SettingsFilePath, JsonSerializer.Serialize(settings, JsonOpts), new UTF8Encoding(false));
    }

    public static bool IsValidBf1GameDirectory(string gameDir)
    {
        if (string.IsNullOrWhiteSpace(gameDir) || !Directory.Exists(gameDir)) return false;
        return File.Exists(Path.Combine(gameDir, "bf1.exe")) &&
               Directory.Exists(Path.Combine(gameDir, "Data")) &&
               Directory.Exists(Path.Combine(gameDir, "Core")) &&
               Directory.Exists(Path.Combine(gameDir, "Patch"));
    }

    public static string DetectStorefront(string gameDir)
    {
        if (string.IsNullOrWhiteSpace(gameDir) || !Directory.Exists(gameDir)) return "未知";
        if (File.Exists(Path.Combine(gameDir, "steam_appid.txt")) ||
            gameDir.Contains("steamapps", StringComparison.OrdinalIgnoreCase))
        {
            return "Steam + EA App";
        }
        return "EA App";
    }

    public Bf1EnvironmentSnapshot InspectEnvironment(string gameDir)
    {
        var settings = LoadSettings();
        var snap = new Bf1EnvironmentSnapshot
        {
            GameDirectory = gameDir ?? "",
            ConfiguredPlayerName = string.IsNullOrWhiteSpace(settings.PlayerName) ? "FrostPlayer" : settings.PlayerName.Trim(),
            CurrentOriginClientPath = _registry.ReadOriginClientPath(),
            IsOriginRedirectedForOffline = true,
            HasLsxDll = true,
            HasVanillaBackup = true,
            VanillaBackupSummary = "只读挂载游戏目录，无需备份"
        };

        var manifest = LoadInstalledDatapackManifest();
        var dpCheck = VerifyInstalledDatapackIntegrity();
        if (dpCheck.Ok)
        {
            snap.IsDatapackImported = true;
            snap.DatapackDisplayName = manifest is not null
                ? $"{manifest.Name} (v{manifest.Version})"
                : "开发模式数据包";
            snap.HasOfflineExe = File.Exists(OfflineHostExePath);
        }
        else
        {
            snap.IsDatapackImported = false;
            snap.DatapackDisplayName = "未导入";
            snap.HasOfflineExe = false;
        }

        if (string.IsNullOrWhiteSpace(gameDir))
        {
            snap.Mode = GameEnvironmentMode.NotConfigured;
            snap.StatusSummary = "尚未配置 Battlefield 1 游戏资产目录";
            snap.NextStepHint = "请选择已安装的 Battlefield 1 根目录。";
            return snap;
        }

        snap.IsValidBf1Directory = IsValidBf1GameDirectory(gameDir);
        snap.Storefront = DetectStorefront(gameDir);
        if (!snap.IsValidBf1Directory)
        {
            snap.Mode = GameEnvironmentMode.InvalidDirectory;
            snap.StatusSummary = "目录无效：未检测到Battlefield 1 实例";
            snap.NextStepHint = "请选择完整的 Battlefield 1 安装目录。";
            return snap;
        }

        snap.ForeignFiles = DetectUnmanagedForeignFiles(gameDir);

        if (snap.IsDatapackImported && !HasSupportedAssets(gameDir))
        {
            snap.Mode = GameEnvironmentMode.MixedOrIncomplete;
            snap.StatusSummary = $"离线版需要 BF1 资产构建 {TargetGameBuild}（请检查 version.json）";
            snap.NextStepHint = "原版启动不受影响。";
        }
        else if (snap.IsDatapackImported)
        {
            snap.Mode = GameEnvironmentMode.OfflineReady;
            snap.StatusSummary = $"离线版已就绪（{snap.DatapackDisplayName}）";
            snap.NextStepHint = "可直接点击启动离线版。";
        }
        else
        {
            snap.Mode = GameEnvironmentMode.Vanilla;
            snap.StatusSummary = $"已识别游戏目录（{snap.Storefront}），尚未导入离线数据包";
            snap.NextStepHint = $"请导入离线数据包（发布页：{CurrentCatalog.ReleasePageUrl}）后启动离线版。";
        }

        return snap;
    }

    public Task<EnvOperationResult> SwitchToOfflineAsync(string gameDir, CancellationToken ct = default)
        => Task.Run(() => SwitchToOffline(gameDir, ct), ct);

    public EnvOperationResult SwitchToOffline(string gameDir, CancellationToken ct = default)
    {
        if (_processChecker.IsAnyBf1ProcessRunning(out string running))
        {
            return new EnvOperationResult(false, $"检测到游戏正在运行 ({running})，请先关闭游戏再切换启动配置");
        }

        if (!IsValidBf1GameDirectory(gameDir))
        {
            return new EnvOperationResult(false, "请选择有效的 Battlefield 1 游戏资产目录");
        }

        if (!HasSupportedAssets(gameDir)) return new(false, $"离线版需要 BF1 资产构建 {TargetGameBuild}");
        ct.ThrowIfCancellationRequested();

        var dpCheck = VerifyInstalledDatapackIntegrity();
        if (!dpCheck.Ok)
        {
            return new EnvOperationResult(false, $"无法启用离线配置：{dpCheck.Message}");
        }

        var settings = LoadSettings();
        settings.GameDirectory = gameDir;
        settings.SelectedLaunchProfile = "offline";
        SaveSettings(settings);

        return new EnvOperationResult(
            true,
            $"已切换至离线启动配置");
    }

    public Task<EnvOperationResult> SwitchToVanillaAsync(string gameDir, CancellationToken ct = default)
        => Task.Run(() => SwitchToVanilla(gameDir, ct), ct);

    public EnvOperationResult SwitchToVanilla(string gameDir, CancellationToken ct = default)
    {
        if (_processChecker.IsAnyBf1ProcessRunning(out string running))
        {
            return new EnvOperationResult(false, $"检测到游戏正在运行 ({running})，请先关闭游戏再切换启动配置");
        }

        ct.ThrowIfCancellationRequested();

        var settings = LoadSettings();
        if (!string.IsNullOrWhiteSpace(gameDir))
        {
            settings.GameDirectory = gameDir;
        }
        settings.SelectedLaunchProfile = "vanilla";
        SaveSettings(settings);

        var warnings = new List<string>();
        if (IsValidBf1GameDirectory(gameDir))
        {
            var leftovers = DetectUnmanagedForeignFiles(gameDir);
            if (leftovers.Count > 0)
            {
                warnings.Add($"提示：游戏目录中包含非官方第三方文件（{string.Join(", ", leftovers)}），建议清理后再运行原版以避开 EA AntiCheat 拦截。");
            }
        }

        return new EnvOperationResult(
            true,
            $"已切换至原版启动配置",
            warnings);
    }

    public EnvOperationResult EnsureOriginRegistryForOffline()
    {
        return new EnvOperationResult(true, "已启用进程内 Origin 注册表虚拟化");
    }

    public EnvOperationResult SaveOfflinePlayerName(string gameDir, string playerName)
    {
        playerName = string.IsNullOrWhiteSpace(playerName) ? "FrostPlayer" : playerName.Trim();

        var settings = LoadSettings();
        if (!string.IsNullOrWhiteSpace(gameDir))
        {
            settings.GameDirectory = gameDir;
        }
        settings.PlayerName = playerName;
        SaveSettings(settings);
        return new EnvOperationResult(true, $"已保存离线玩家名称（{playerName}）");
    }

    public EnvOperationResult QuarantineForeignFiles(string gameDir)
    {
        if (_processChecker.IsAnyBf1ProcessRunning(out string running))
        {
            return new EnvOperationResult(false, $"检测到游戏正在运行 ({running})，请先关闭游戏再隔离残留文件");
        }

        if (!IsValidBf1GameDirectory(gameDir))
        {
            return new EnvOperationResult(false, "游戏目录无效，无法扫描第三方残留文件");
        }

        var foreign = DetectUnmanagedForeignFiles(gameDir);
        if (foreign.Count == 0)
        {
            return new EnvOperationResult(true, "未检测到第三方残留文件");
        }

        return new(false, $"游戏目录只读，请自行确认以下残留文件：{string.Join(", ", foreign)}");
    }

    public static bool IsWorkspaceMountFailure(int exitCode, string? output)
    {
        if (exitCode != 4) return false;
        if (string.IsNullOrWhiteSpace(output)) return true;
        return output.Contains("workspace", StringComparison.OrdinalIgnoreCase) ||
               output.Contains("asset mount", StringComparison.OrdinalIgnoreCase) ||
               output.Contains("Undeclared payload", StringComparison.OrdinalIgnoreCase) ||
               output.Contains("reparse point", StringComparison.OrdinalIgnoreCase) ||
               output.Contains("Missing or redirected path", StringComparison.OrdinalIgnoreCase) ||
               output.Contains("junction", StringComparison.OrdinalIgnoreCase);
    }

    /// <summary>
    /// Safely cleans ONLY Frost Compose's staged runtime workspace (<c>state/v3[-dev]/runtime/&lt;generation&gt;</c>)
    /// so the next launch can remount cleanly.
    /// Strictly detaches directory/file reparse points (junctions to Core/Data/Patch) without EVER descending into them,
    /// guaranteeing original Battlefield 1 game files are never modified or deleted.
    /// </summary>
    public EnvOperationResult SafeCleanRuntimeWorkspace(string? gameDir = null)
    {
        if (_processChecker.IsAnyBf1ProcessRunning(out string running))
        {
            return new EnvOperationResult(false, $"检测到游戏正在运行 ({running})，请先停止所有 BF1 / Dedicated 实例后再清理运行目录。");
        }

        var rec = LoadInstalledDatapackRecord();
        if (rec is null)
        {
            return new EnvOperationResult(false, "未找到已安装的 v3 数据包记录，无法定位运行工作区。");
        }

        string runtimeRoot = Path.GetFullPath(Path.Combine(StateDir, "runtime"));
        if (!Directory.Exists(runtimeRoot))
        {
            return new EnvOperationResult(true, "运行工作区目录不存在，无需清理。");
        }
        if ((File.GetAttributes(runtimeRoot) & FileAttributes.ReparsePoint) != 0)
        {
            return new EnvOperationResult(false, "安全拦截：runtime 目录本身为符号链接/重解析点，拒绝清理。");
        }

        string workDir = Path.GetFullPath(Path.Combine(runtimeRoot, rec.Generation));
        string runtimePrefix = runtimeRoot.TrimEnd(Path.DirectorySeparatorChar, Path.AltDirectorySeparatorChar) + Path.DirectorySeparatorChar;
        if (!workDir.StartsWith(runtimePrefix, StringComparison.OrdinalIgnoreCase))
        {
            return new EnvOperationResult(false, "安全拦截：工作区路径越界，拒绝清理。");
        }
        if (!string.IsNullOrWhiteSpace(gameDir))
        {
            string fullGame = Path.GetFullPath(gameDir).TrimEnd(Path.DirectorySeparatorChar, Path.AltDirectorySeparatorChar);
            string fullWork = workDir.TrimEnd(Path.DirectorySeparatorChar, Path.AltDirectorySeparatorChar);
            if (fullWork.Equals(fullGame, StringComparison.OrdinalIgnoreCase) ||
                fullWork.StartsWith(fullGame + Path.DirectorySeparatorChar, StringComparison.OrdinalIgnoreCase) ||
                fullGame.StartsWith(fullWork + Path.DirectorySeparatorChar, StringComparison.OrdinalIgnoreCase))
            {
                return new EnvOperationResult(false, "安全拦截：工作区与游戏本体目录重叠，拒绝清理。");
            }
        }

        if (!Directory.Exists(workDir))
        {
            return new EnvOperationResult(true, "当前版本的运行工作区已为空，可直接重试启动。");
        }
        if ((File.GetAttributes(workDir) & FileAttributes.ReparsePoint) != 0)
        {
            return new EnvOperationResult(false, "安全拦截：工作区根目录为重解析点，拒绝清理。");
        }

        try
        {
            int detachedLinks = 0;
            int deletedFiles = 0;
            int deletedDirs = 0;
            var toVisit = new Queue<string>();
            var dirsToDelete = new Stack<string>();
            toVisit.Enqueue(workDir);
            dirsToDelete.Push(workDir);

            while (toVisit.Count > 0)
            {
                string current = toVisit.Dequeue();
                foreach (string entry in Directory.EnumerateFileSystemEntries(current))
                {
                    FileAttributes attrs = File.GetAttributes(entry);
                    bool isDir = (attrs & FileAttributes.Directory) != 0;
                    bool isReparse = (attrs & FileAttributes.ReparsePoint) != 0;
                    if (isReparse)
                    {
                        // Detach ONLY the junction/symlink itself (non-recursive). NEVER descend into target!
                        if (isDir) Directory.Delete(entry, recursive: false);
                        else File.Delete(entry);
                        detachedLinks++;
                        continue;
                    }
                    if (isDir)
                    {
                        if ((attrs & FileAttributes.ReadOnly) != 0)
                            File.SetAttributes(entry, attrs & ~FileAttributes.ReadOnly);
                        toVisit.Enqueue(entry);
                        dirsToDelete.Push(entry);
                    }
                    else
                    {
                        if ((attrs & FileAttributes.ReadOnly) != 0)
                            File.SetAttributes(entry, attrs & ~FileAttributes.ReadOnly);
                        File.Delete(entry);
                        deletedFiles++;
                    }
                }
            }

            while (dirsToDelete.Count > 0)
            {
                string dir = dirsToDelete.Pop();
                if (Directory.Exists(dir))
                {
                    Directory.Delete(dir, recursive: false);
                    deletedDirs++;
                }
            }

            return new EnvOperationResult(true,
                $"已安全清理运行工作区（解除挂载点 {detachedLinks} 个、清理缓存文件 {deletedFiles} 个、移除子目录 {deletedDirs} 个；游戏本体未受影响）。");
        }
        catch (Exception ex)
        {
            return new EnvOperationResult(false, $"清理运行工作区失败：{ex.Message}");
        }
    }

    public static string ComputeSha256(string filePath)
    {
        using var fs = new FileStream(filePath, FileMode.Open, FileAccess.Read, FileShare.ReadWrite);
        byte[] hash = SHA256.HashData(fs);
        return Convert.ToHexString(hash).ToLowerInvariant();
    }
}
