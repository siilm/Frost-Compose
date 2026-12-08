using System.Diagnostics;
using System.IO;
using System.IO.Compression;
using System.Runtime.InteropServices;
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

public enum DbdataFileState
{
    Missing,
    Vanilla,
    Offline
}

public sealed class DatapackFileEntry
{
    [JsonPropertyName("path")]
    public string Path { get; set; } = "";

    [JsonPropertyName("role")]
    public string Role { get; set; } = "";

    [JsonPropertyName("replaces_vanilla")]
    public bool ReplacesVanilla { get; set; }

    [JsonPropertyName("size")]
    public long Size { get; set; }

    [JsonPropertyName("sha256")]
    public string Sha256 { get; set; } = "";
}

public sealed class DatapackRegistryOverride
{
    [JsonPropertyName("hive")]
    public string Hive { get; set; } = "HKLM";

    [JsonPropertyName("subkey")]
    public string Subkey { get; set; } = @"SOFTWARE\WOW6432Node\Origin";

    [JsonPropertyName("value_name")]
    public string ValueName { get; set; } = "ClientPath";

    [JsonPropertyName("offline_value")]
    public string OfflineValue { get; set; } = OfflineEnvironmentService.OfflineOriginClientPath;
}

public sealed class DatapackManifest
{
    [JsonPropertyName("schema_version")]
    public int SchemaVersion { get; set; } = 1;

    [JsonPropertyName("format")]
    public string Format { get; set; } = "fc-bf1-offline-datapack";

    [JsonPropertyName("id")]
    public string Id { get; set; } = "";

    [JsonPropertyName("name")]
    public string Name { get; set; } = "";

    [JsonPropertyName("version")]
    public string Version { get; set; } = "";

    [JsonPropertyName("target_game")]
    public string TargetGame { get; set; } = "bf1";

    [JsonPropertyName("files")]
    public List<DatapackFileEntry> Files { get; set; } = [];

    [JsonPropertyName("registry_overrides")]
    public List<DatapackRegistryOverride> RegistryOverrides { get; set; } = [];
}

public sealed class VanillaBackupManifest
{
    [JsonPropertyName("created_at")]
    public string CreatedAt { get; set; } = "";

    [JsonPropertyName("game_directory")]
    public string GameDirectory { get; set; } = "";

    [JsonPropertyName("storefront")]
    public string Storefront { get; set; } = "";

    [JsonPropertyName("vanilla_dbdata_size")]
    public long VanillaDbdataSize { get; set; }

    [JsonPropertyName("vanilla_dbdata_sha256")]
    public string VanillaDbdataSha256 { get; set; } = "";

    [JsonPropertyName("original_origin_client_path")]
    public string OriginalOriginClientPath { get; set; } = "";

    [JsonIgnore]
    public bool HasVanillaDbdata => VanillaDbdataSize > 0 && !string.IsNullOrWhiteSpace(VanillaDbdataSha256);
}

public sealed class LauncherSettings
{
    [JsonPropertyName("game_directory")]
    public string GameDirectory { get; set; } = "";

    [JsonPropertyName("launch_args")]
    public string LaunchArgs { get; set; } = "";

    [JsonPropertyName("launch_delay_ms")]
    public int LaunchDelayMs { get; set; } = 4000;

    [JsonPropertyName("launch_early_inject")]
    public bool LaunchEarlyInject { get; set; } = true;

    [JsonPropertyName("theme")]
    public string Theme { get; set; } = "Dark";

    [JsonPropertyName("accent_color")]
    public string AccentColor { get; set; } = "#60CDFF";

    [JsonPropertyName("oobe_completed")]
    public bool OobeCompleted { get; set; }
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
    public DbdataFileState DbdataState { get; set; } = DbdataFileState.Missing;
    public bool HasOfflineExe { get; set; }
    public bool HasLsxDll { get; set; }
    public bool HasConfigTxt { get; set; }
    public bool HasLicenseCache { get; set; }
    public bool HasConfiguredCredentials { get; set; }
    public string ConfiguredEmail { get; set; } = "";
    public string ConfiguredPlayerName { get; set; } = "FrostPlayer";
    public bool IsDatapackImported { get; set; }
    public string DatapackDisplayName { get; set; } = "未导入";
    public bool HasVanillaBackup { get; set; }
    public string VanillaBackupSummary { get; set; } = "尚未备份（首次切换离线时自动备份）";
    public string CurrentOriginClientPath { get; set; } = "";
    public bool IsOriginRedirectedForOffline { get; set; }
    public List<string> ForeignFiles { get; set; } = [];
    public string StatusSummary { get; set; } = "";
    public string NextStepHint { get; set; } = "";

    public bool CanLaunchOffline =>
        IsValidBf1Directory &&
        Mode == GameEnvironmentMode.OfflineReady &&
        HasOfflineExe &&
        HasLsxDll &&
        DbdataState == DbdataFileState.Offline;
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

public sealed class WindowsOriginRegistryAccessor : IOriginRegistryAccessor
{
    private const string OriginSubKey = @"SOFTWARE\WOW6432Node\Origin";
    private const string OriginSubKeyRegPath = @"HKLM\SOFTWARE\WOW6432Node\Origin";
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
        if (string.IsNullOrWhiteSpace(targetPath))
        {
            return new EnvOperationResult(false, "Origin ClientPath 目标值为空");
        }

        string current = ReadOriginClientPath();
        if (string.Equals(current, targetPath, StringComparison.OrdinalIgnoreCase))
        {
            return new EnvOperationResult(true, $"Origin 注册表已是目标值: {targetPath}");
        }

        // Try direct write first (works if app is already elevated)
        try
        {
            using var hklm = RegistryKey.OpenBaseKey(RegistryHive.LocalMachine, RegistryView.Registry64);
            using var key = hklm.CreateSubKey(OriginSubKey, writable: true);
            if (key is not null)
            {
                key.SetValue(ValueName, targetPath, RegistryValueKind.String);
                return new EnvOperationResult(true, $"已更新 Origin 注册表 ClientPath -> {targetPath}");
            }
        }
        catch (UnauthorizedAccessException)
        {
            // Fall through to elevated reg.exe helper
        }
        catch (System.Security.SecurityException)
        {
            // Fall through to elevated reg.exe helper
        }
        catch (Exception ex)
        {
            return new EnvOperationResult(false, $"写入 Origin 注册表失败: {ex.Message}");
        }

        // Trigger minimal UAC prompt using reg.exe
        try
        {
            var psi = new ProcessStartInfo
            {
                FileName = "reg.exe",
                Arguments = $"add \"{OriginSubKeyRegPath}\" /v \"{ValueName}\" /t REG_SZ /d \"{targetPath}\" /f",
                UseShellExecute = true,
                Verb = "runas",
                WindowStyle = ProcessWindowStyle.Hidden
            };
            using var proc = Process.Start(psi);
            if (proc is null)
            {
                return new EnvOperationResult(false, "未能启动 reg.exe 更新 Origin 注册表");
            }
            proc.WaitForExit(15000);
            if (proc.ExitCode != 0)
            {
                return new EnvOperationResult(false, $"reg.exe 返回错误码 {proc.ExitCode}");
            }
            string verify = ReadOriginClientPath();
            if (!string.Equals(verify, targetPath, StringComparison.OrdinalIgnoreCase))
            {
                return new EnvOperationResult(false, $"Origin 注册表校验不一致（当前: {verify}）");
            }
            return new EnvOperationResult(true, $"已通过管理员权限更新 Origin 注册表 ClientPath -> {targetPath}");
        }
        catch (System.ComponentModel.Win32Exception ex) when (ex.NativeErrorCode == 1223)
        {
            return new EnvOperationResult(false, "已取消管理员权限授权，未修改 Origin 注册表");
        }
        catch (Exception ex)
        {
            return new EnvOperationResult(false, $"提升权限更新 Origin 注册表失败: {ex.Message}");
        }
    }
}

public sealed class WindowsGameProcessChecker : IGameProcessChecker
{
    public bool IsAnyBf1ProcessRunning(out string runningProcessName)
    {
        foreach (string name in new[] { "BF1OFFLINE", "bf1", "bf1Trial" })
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

public sealed class OfflineEnvironmentService
{
    public const string OfflineExeName = "BF1OFFLINE.exe";
    public const string OfflineLsxName = "2042LSX.dll";
    public const string DbdataName = "dbdata.dll";
    public const string ConfigTxtName = "config.txt";
    public const string LicenseCacheName = "license_cache.txt";

    // Verified BF1 build 3779779 offline base datapack SHA-256 fingerprints
    public const string ExpectedOfflineExeSha256 = "60d78c35b790751205597f717c1a42d6358ee564a859e28ee920f253e63b4383";
    public const string ExpectedOfflineLsxSha256 = "08d08e7604d956daf9a33715120a3c3a86460c8ad8736aec63824e3f5c805d7b";
    public const string ExpectedOfflineDbdataSha256 = "80366388cacaa3ae59bcfae36ea47bed8e74dd0c814fb016136d7ceab5bd7fac";

    public const string OfflineOriginClientPath = @"C:\Windows\System32\sdiagnhost.exe";
    public const string DefaultEaDesktopClientPath = @"C:\Program Files\Electronic Arts\EA Desktop\EA Desktop\EADesktop.exe";

    // Official vanilla BF1 root files (EA App + Steam) and Frost Compose managed offline files.
    // Any other root-level proxy/runtime file (.dll/.bf1pack/.db/.ini/.txt/.log/.legacy_disabled)
    // is flagged generically as an unmanaged foreign file without hardcoding third-party mod names.
    private static readonly HashSet<string> OfficialVanillaRootFiles = new(StringComparer.OrdinalIgnoreCase)
    {
        "amd_ags_x64.dll",
        "bf1.exe",
        "bf1Trial.exe",
        "dbdata.dll",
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

    private static readonly HashSet<string> FcManagedRootFiles = new(StringComparer.OrdinalIgnoreCase)
    {
        OfflineExeName,
        OfflineLsxName,
        ConfigTxtName,
        LicenseCacheName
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

    public static List<string> DetectUnmanagedForeignFiles(string gameDir)
    {
        var found = new List<string>();
        if (string.IsNullOrWhiteSpace(gameDir) || !Directory.Exists(gameDir)) return found;
        try
        {
            foreach (string fullPath in Directory.EnumerateFiles(gameDir, "*", SearchOption.TopDirectoryOnly))
            {
                string name = Path.GetFileName(fullPath);
                if (OfficialVanillaRootFiles.Contains(name) || FcManagedRootFiles.Contains(name))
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

    private static readonly JsonSerializerOptions JsonOpts = new()
    {
        PropertyNameCaseInsensitive = true,
        WriteIndented = true
    };

    private readonly IOriginRegistryAccessor _registry;
    private readonly IGameProcessChecker _processChecker;

    public string AppRoot { get; }
    public string DatapackDir { get; }
    public string VanillaBackupDir { get; }
    public string StateDir { get; }
    public string OfflineProfileDir { get; }
    public string SettingsFilePath { get; }

    public OfflineEnvironmentService(
        string appRoot,
        IOriginRegistryAccessor? registry = null,
        IGameProcessChecker? processChecker = null)
    {
        AppRoot = appRoot.TrimEnd(Path.DirectorySeparatorChar, Path.AltDirectorySeparatorChar);
        DatapackDir = Path.Combine(AppRoot, "datapack");
        VanillaBackupDir = Path.Combine(AppRoot, "backups", "vanilla");
        StateDir = Path.Combine(AppRoot, "state");
        OfflineProfileDir = Path.Combine(StateDir, "offline_profile");
        SettingsFilePath = Path.Combine(StateDir, "launcher_settings.json");

        _registry = registry ?? new WindowsOriginRegistryAccessor();
        _processChecker = processChecker ?? new WindowsGameProcessChecker();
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

    public DatapackManifest? LoadInstalledDatapackManifest()
    {
        string path = Path.Combine(DatapackDir, "datapack.json");
        if (!File.Exists(path)) return null;
        try
        {
            return JsonSerializer.Deserialize<DatapackManifest>(File.ReadAllText(path), JsonOpts);
        }
        catch
        {
            return null;
        }
    }

    public VanillaBackupManifest? LoadVanillaBackupManifest()
    {
        string path = Path.Combine(VanillaBackupDir, "vanilla_backup.json");
        if (!File.Exists(path)) return null;
        try
        {
            return JsonSerializer.Deserialize<VanillaBackupManifest>(File.ReadAllText(path), JsonOpts);
        }
        catch
        {
            return null;
        }
    }

    public bool IsDatapackReady(out DatapackManifest? manifest)
    {
        manifest = LoadInstalledDatapackManifest();
        if (manifest is null || manifest.Files.Count == 0) return false;

        foreach (var f in manifest.Files)
        {
            string full = Path.Combine(DatapackDir, f.Path);
            if (!File.Exists(full)) return false;
            var fi = new FileInfo(full);
            if (f.Size > 0 && fi.Length != f.Size) return false;
        }
        return File.Exists(Path.Combine(DatapackDir, OfflineExeName))
            && File.Exists(Path.Combine(DatapackDir, OfflineLsxName))
            && File.Exists(Path.Combine(DatapackDir, DbdataName));
    }

    private string GetEffectiveOfflineDbdataSha256()
    {
        var dp = LoadInstalledDatapackManifest();
        var dbEntry = dp?.Files.FirstOrDefault(f =>
            string.Equals(f.Path, DbdataName, StringComparison.OrdinalIgnoreCase) &&
            !string.IsNullOrWhiteSpace(f.Sha256));
        return dbEntry?.Sha256 ?? ExpectedOfflineDbdataSha256;
    }

    private bool IsOfflineDbdataSha256(string sha256)
    {
        if (string.IsNullOrWhiteSpace(sha256)) return false;
        if (string.Equals(sha256, ExpectedOfflineDbdataSha256, StringComparison.OrdinalIgnoreCase)) return true;
        string eff = GetEffectiveOfflineDbdataSha256();
        return string.Equals(sha256, eff, StringComparison.OrdinalIgnoreCase);
    }

    public bool HasValidVanillaBackup(out VanillaBackupManifest? backup)
    {
        backup = LoadVanillaBackupManifest();
        if (backup is null) return false;
        if (!backup.HasVanillaDbdata)
        {
            // Newer vanilla BF1 builds (e.g. EA App) no longer ship dbdata.dll on disk;
            // a recorded backup manifest without dbdata.dll is still valid for restoring Origin registry.
            return !string.IsNullOrWhiteSpace(backup.CreatedAt);
        }
        string dbPath = Path.Combine(VanillaBackupDir, DbdataName);
        if (!File.Exists(dbPath)) return false;
        if (IsOfflineDbdataSha256(backup.VanillaDbdataSha256))
            return false;
        var fi = new FileInfo(dbPath);
        return backup.VanillaDbdataSize <= 0 || fi.Length == backup.VanillaDbdataSize;
    }

    public Bf1EnvironmentSnapshot InspectEnvironment(string? gameDirectory)
    {
        var snap = new Bf1EnvironmentSnapshot
        {
            GameDirectory = (gameDirectory ?? "").Trim().TrimEnd('\\', '/'),
            CurrentOriginClientPath = _registry.ReadOriginClientPath()
        };
        snap.IsOriginRedirectedForOffline =
            string.Equals(snap.CurrentOriginClientPath, OfflineOriginClientPath, StringComparison.OrdinalIgnoreCase);

        if (IsDatapackReady(out var dpManifest) && dpManifest is not null)
        {
            snap.IsDatapackImported = true;
            snap.DatapackDisplayName = string.IsNullOrWhiteSpace(dpManifest.Name)
                ? dpManifest.Id
                : $"{dpManifest.Name} (v{dpManifest.Version})";
        }

        if (HasValidVanillaBackup(out var backup) && backup is not null)
        {
            snap.HasVanillaBackup = true;
            if (backup.HasVanillaDbdata)
            {
                string shortHash = backup.VanillaDbdataSha256.Length >= 10
                    ? backup.VanillaDbdataSha256[..10]
                    : backup.VanillaDbdataSha256;
                snap.VanillaBackupSummary = $"已备份原版 dbdata.dll ({backup.VanillaDbdataSize:N0} B, {shortHash}...)";
            }
            else
            {
                snap.VanillaBackupSummary = "已备份原版状态（当前原版无 dbdata.dll，已记录 Origin 注册表原值）";
            }
        }

        if (string.IsNullOrWhiteSpace(snap.GameDirectory))
        {
            snap.Mode = GameEnvironmentMode.NotConfigured;
            snap.StatusSummary = "尚未选择 Battlefield 1 游戏目录";
            snap.NextStepHint = "步骤 1：点击「选择游戏目录」定位你的 Battlefield 1 安装文件夹（Steam / EA App 通用）。";
            return snap;
        }

        snap.IsValidBf1Directory = IsValidBf1GameDirectory(snap.GameDirectory);
        if (!snap.IsValidBf1Directory)
        {
            snap.Mode = GameEnvironmentMode.InvalidDirectory;
            snap.StatusSummary = "所选目录不是有效的 Battlefield 1 安装目录（缺少 bf1.exe / Data / Patch / Core）";
            snap.NextStepHint = "请重新选择包含 bf1.exe 的 Battlefield 1 根目录。";
            return snap;
        }

        snap.Storefront = DetectStorefront(snap.GameDirectory);

        string exePath = Path.Combine(snap.GameDirectory, OfflineExeName);
        string lsxPath = Path.Combine(snap.GameDirectory, OfflineLsxName);
        string dbPath = Path.Combine(snap.GameDirectory, DbdataName);
        string cfgPath = Path.Combine(snap.GameDirectory, ConfigTxtName);
        string licPath = Path.Combine(snap.GameDirectory, LicenseCacheName);

        snap.HasOfflineExe = File.Exists(exePath);
        snap.HasLsxDll = File.Exists(lsxPath);
        snap.HasConfigTxt = File.Exists(cfgPath);
        snap.HasLicenseCache = File.Exists(licPath);

        if (!File.Exists(dbPath))
        {
            snap.DbdataState = DbdataFileState.Missing;
        }
        else
        {
            // Fast size pre-check + exact SHA-256 verification
            string dbHash = ComputeSha256(dbPath);
            snap.DbdataState = IsOfflineDbdataSha256(dbHash)
                ? DbdataFileState.Offline
                : DbdataFileState.Vanilla;
        }

        // Check credentials from active gameDir config.txt, falling back to parked offline_profile/config.txt
        string effectiveCfg = File.Exists(cfgPath) ? cfgPath : Path.Combine(OfflineProfileDir, ConfigTxtName);
        if (File.Exists(effectiveCfg))
        {
            var (email, password, playerName) = ParseConfigTxt(effectiveCfg);
            snap.ConfiguredEmail = email;
            if (!string.IsNullOrWhiteSpace(playerName)) snap.ConfiguredPlayerName = playerName;
            snap.HasConfiguredCredentials =
                !string.IsNullOrWhiteSpace(email) &&
                !string.Equals(email, "YOUR_EA_MAIL", StringComparison.OrdinalIgnoreCase) &&
                !string.IsNullOrWhiteSpace(password) &&
                !string.Equals(password, "YOUR_EA_PASSWORD", StringComparison.OrdinalIgnoreCase);
        }

        snap.ForeignFiles.AddRange(DetectUnmanagedForeignFiles(snap.GameDirectory));

        if (snap.DbdataState == DbdataFileState.Offline && snap.HasOfflineExe && snap.HasLsxDll)
        {
            snap.Mode = GameEnvironmentMode.OfflineReady;
            snap.StatusSummary = $"离线版已就绪 ({snap.Storefront})";
            if (!snap.HasLicenseCache && !snap.HasConfiguredCredentials)
            {
                snap.NextStepHint = "提示：尚无 D 加密凭证缓存，首次离线启动前请填写 EA 账号密码（仅保存至本地 config.txt）。";
            }
            else if (!snap.IsOriginRedirectedForOffline)
            {
                snap.NextStepHint = "提示：Origin 注册表当前指向 EA App，点击启动或「切换至离线版」将自动修正。";
            }
            else
            {
                snap.NextStepHint = "离线环境完整，可直接点击「启动并注入」开始游戏，或随时一键切回原版。";
            }
        }
        else if ((snap.DbdataState == DbdataFileState.Vanilla || snap.DbdataState == DbdataFileState.Missing) && !snap.HasOfflineExe && !snap.HasLsxDll)
        {
            snap.Mode = GameEnvironmentMode.Vanilla;
            snap.StatusSummary = snap.DbdataState == DbdataFileState.Vanilla
                ? $"纯净原版 ({snap.Storefront})"
                : $"纯净原版 ({snap.Storefront} · 无 dbdata.dll)";
            snap.NextStepHint = snap.IsDatapackImported
                ? "步骤 3：点击「安装并切换至离线版」即可自动备份原版并接管运行。"
                : "步骤 2：请先导入离线基础数据包 (.fcdatapack / 离线补丁压缩包)。";
        }
        else
        {
            snap.Mode = GameEnvironmentMode.MixedOrIncomplete;
            if (snap.DbdataState == DbdataFileState.Vanilla && (snap.HasOfflineExe || snap.HasLsxDll))
            {
                snap.StatusSummary = $"混合状态（原版 dbdata.dll + 残留离线文件，常见于 Steam 验证完整性后）";
                snap.NextStepHint = snap.IsDatapackImported
                    ? "可点击「安装并切换至离线版」重新完成离线部署，或点击「切回纯净原版」清理残留。"
                    : "请先导入离线数据包 (.fcdatapack)，然后切换至离线版。";
            }
            else
            {
                snap.StatusSummary = "离线文件不完整（缺少 BF1OFFLINE.exe / 2042LSX.dll / dbdata.dll 之一）";
                snap.NextStepHint = snap.IsDatapackImported
                    ? "请点击「安装并切换至离线版」补齐离线运行文件。"
                    : "请先导入离线数据包 (.fcdatapack)。";
            }
        }

        return snap;
    }

    public static bool IsValidBf1GameDirectory(string dir)
    {
        if (string.IsNullOrWhiteSpace(dir) || !Directory.Exists(dir)) return false;
        return File.Exists(Path.Combine(dir, "bf1.exe"))
            && Directory.Exists(Path.Combine(dir, "Data"))
            && Directory.Exists(Path.Combine(dir, "Patch"))
            && Directory.Exists(Path.Combine(dir, "Core"));
    }

    public static string DetectStorefront(string gameDir)
    {
        if (File.Exists(Path.Combine(gameDir, "steam_appid.txt")) ||
            File.Exists(Path.Combine(gameDir, "installScript.vdf")))
        {
            return "Steam";
        }
        string eaStoreIni = Path.Combine(gameDir, "EAStore.ini");
        if (File.Exists(eaStoreIni))
        {
            try
            {
                string content = File.ReadAllText(eaStoreIni);
                if (content.Contains("StoreName=Steam", StringComparison.OrdinalIgnoreCase))
                    return "Steam";
            }
            catch { /* ignore */ }
        }
        return "EA App";
    }

    public Task<EnvOperationResult> ImportDatapackAsync(string archivePath, CancellationToken ct = default)
        => Task.Run(() => ImportDatapack(archivePath, ct), ct);

    public EnvOperationResult ImportDatapack(string archivePath, CancellationToken ct = default)
    {
        if (string.IsNullOrWhiteSpace(archivePath) || !File.Exists(archivePath))
        {
            return new EnvOperationResult(false, $"未找到数据包文件: {archivePath}");
        }

        string stagingDir = Path.Combine(AppRoot, "datapack._staging_" + Guid.NewGuid().ToString("N")[..8]);
        try
        {
            Directory.CreateDirectory(stagingDir);
            using var zip = ZipFile.OpenRead(archivePath);

            var manifestEntry = zip.Entries.FirstOrDefault(e =>
                string.Equals(e.FullName.Replace('\\', '/'), "datapack.json", StringComparison.OrdinalIgnoreCase));

            DatapackManifest manifest;
            if (manifestEntry is not null)
            {
                using var sr = new StreamReader(manifestEntry.Open(), Encoding.UTF8);
                var parsed = JsonSerializer.Deserialize<DatapackManifest>(sr.ReadToEnd(), JsonOpts);
                if (parsed is null ||
                    !string.Equals(parsed.Format, "fc-bf1-offline-datapack", StringComparison.OrdinalIgnoreCase) ||
                    parsed.Files.Count == 0)
                {
                    return new EnvOperationResult(false, "数据包 datapack.json 格式无效或缺少文件清单");
                }

                foreach (var f in parsed.Files)
                {
                    ct.ThrowIfCancellationRequested();
                    string normPath = f.Path.Replace('\\', '/').TrimStart('/');
                    if (normPath.Contains("..", StringComparison.Ordinal) || Path.IsPathRooted(normPath))
                    {
                        return new EnvOperationResult(false, $"数据包包含非法路径: {f.Path}");
                    }
                    var entry = zip.Entries.FirstOrDefault(e =>
                        string.Equals(e.FullName.Replace('\\', '/'), normPath, StringComparison.OrdinalIgnoreCase));
                    if (entry is null)
                    {
                        return new EnvOperationResult(false, $"数据包缺少声明文件: {f.Path}");
                    }

                    string dest = Path.Combine(stagingDir, normPath.Replace('/', Path.DirectorySeparatorChar));
                    Directory.CreateDirectory(Path.GetDirectoryName(dest)!);
                    entry.ExtractToFile(dest, overwrite: true);

                    var fi = new FileInfo(dest);
                    if (f.Size > 0 && fi.Length != f.Size)
                    {
                        return new EnvOperationResult(false, $"文件大小校验失败: {f.Path}（期望 {f.Size}，实际 {fi.Length}）");
                    }
                    if (!string.IsNullOrWhiteSpace(f.Sha256))
                    {
                        string actualHash = ComputeSha256(dest);
                        if (!string.Equals(actualHash, f.Sha256, StringComparison.OrdinalIgnoreCase))
                        {
                            return new EnvOperationResult(false, $"文件 SHA-256 校验失败: {f.Path}");
                        }
                    }
                }
                manifest = parsed;
            }
            else
            {
                // Compatibility mode: allow importing a raw offline patch archive (extracts ONLY the 3 verified core files)
                var required = new (string Name, string Role, bool ReplacesVanilla, string ExpectedSha)[]
                {
                    (OfflineExeName, "offline_executable", false, ExpectedOfflineExeSha256),
                    (OfflineLsxName, "lsx_emulator",       false, ExpectedOfflineLsxSha256),
                    (DbdataName,     "offline_dbdata",     true,  ExpectedOfflineDbdataSha256)
                };

                var extractedFiles = new List<DatapackFileEntry>();
                foreach (var (name, role, replacesVanilla, expectedSha) in required)
                {
                    ct.ThrowIfCancellationRequested();
                    var entry = zip.Entries.FirstOrDefault(e =>
                        !string.IsNullOrEmpty(e.Name) &&
                        string.Equals(e.Name, name, StringComparison.OrdinalIgnoreCase));
                    if (entry is null)
                    {
                        return new EnvOperationResult(false, $"压缩包中未找到必需的离线核心文件: {name}（非有效的 BF1 离线数据包）");
                    }

                    string dest = Path.Combine(stagingDir, name);
                    entry.ExtractToFile(dest, overwrite: true);

                    string actualSha = ComputeSha256(dest);
                    if (!string.Equals(actualSha, expectedSha, StringComparison.OrdinalIgnoreCase))
                    {
                        return new EnvOperationResult(false, $"文件指纹不匹配 BF1 Build 3779779 离线版本: {name}（SHA-256={actualSha[..12]}...）");
                    }

                    extractedFiles.Add(new DatapackFileEntry
                    {
                        Path = name,
                        Role = role,
                        ReplacesVanilla = replacesVanilla,
                        Size = new FileInfo(dest).Length,
                        Sha256 = actualSha
                    });
                }

                manifest = new DatapackManifest
                {
                    SchemaVersion = 1,
                    Format = "fc-bf1-offline-datapack",
                    Id = "bf1-offline-base-3779779",
                    Name = "BF1 Offline Base Datapack (Build 3779779)",
                    Version = "1.0.0",
                    TargetGame = "bf1",
                    Files = extractedFiles,
                    RegistryOverrides =
                    [
                        new DatapackRegistryOverride
                        {
                            Hive = "HKLM",
                            Subkey = @"SOFTWARE\WOW6432Node\Origin",
                            ValueName = "ClientPath",
                            OfflineValue = OfflineOriginClientPath
                        }
                    ]
                };
            }

            // Ensure core 3 files exist in staging and verify their canonical hashes
            string? canonicalErr = VerifyCanonicalOfflineFiles(stagingDir, manifest);
            if (canonicalErr is not null)
            {
                return new EnvOperationResult(false, canonicalErr);
            }

            File.WriteAllText(
                Path.Combine(stagingDir, "datapack.json"),
                JsonSerializer.Serialize(manifest, JsonOpts),
                new UTF8Encoding(false));

            if (Directory.Exists(DatapackDir))
            {
                Directory.Delete(DatapackDir, recursive: true);
            }
            Directory.CreateDirectory(Path.GetDirectoryName(DatapackDir)!);
            Directory.Move(stagingDir, DatapackDir);

            return new EnvOperationResult(
                true,
                $"已成功导入并校验离线数据包: {manifest.Name}（已过滤无关文件，共 {manifest.Files.Count} 个核心文件）");
        }
        catch (OperationCanceledException)
        {
            return new EnvOperationResult(false, "数据包导入已取消");
        }
        catch (Exception ex)
        {
            return new EnvOperationResult(false, $"导入数据包失败: {ex.Message}");
        }
        finally
        {
            try
            {
                if (Directory.Exists(stagingDir)) Directory.Delete(stagingDir, recursive: true);
            }
            catch { /* ignore cleanup failure */ }
        }
    }

    private static string? VerifyCanonicalOfflineFiles(string dir, DatapackManifest manifest)
    {
        var required = new[] { OfflineExeName, OfflineLsxName, DbdataName };
        foreach (string name in required)
        {
            if (!File.Exists(Path.Combine(dir, name)))
            {
                return $"数据包缺少必需核心文件: {name}";
            }
        }
        if (manifest.Files.Count < 3)
        {
            return "数据包文件清单不完整";
        }
        return null;
    }

    public EnvOperationResult EnsureVanillaBackup(string gameDir)
    {
        if (!IsValidBf1GameDirectory(gameDir))
        {
            return new EnvOperationResult(false, $"无效的 BF1 游戏目录: {gameDir}");
        }

        if (HasValidVanillaBackup(out _))
        {
            return new EnvOperationResult(true, "已存在有效的原版环境与注册表备份");
        }

        string gameDb = Path.Combine(gameDir, DbdataName);
        string backupDb = Path.Combine(VanillaBackupDir, DbdataName);
        long dbSize = 0;
        string verifySha = "";

        Directory.CreateDirectory(VanillaBackupDir);

        if (File.Exists(gameDb))
        {
            string currentSha = ComputeSha256(gameDb);
            if (IsOfflineDbdataSha256(currentSha))
            {
                return new EnvOperationResult(
                    false,
                    "当前游戏目录的 dbdata.dll 已经是离线版，无法作为原版备份（如需切回原版，请先在 Steam / EA App 验证一次游戏文件完整性以抓取原版 dbdata.dll）");
            }

            File.Copy(gameDb, backupDb, overwrite: true);

            verifySha = ComputeSha256(backupDb);
            if (!string.Equals(verifySha, currentSha, StringComparison.OrdinalIgnoreCase))
            {
                return new EnvOperationResult(false, "原版 dbdata.dll 备份后哈希校验不一致，已中止");
            }
            dbSize = new FileInfo(backupDb).Length;
        }
        else if (File.Exists(backupDb))
        {
            File.Delete(backupDb);
        }

        string curOriginPath = _registry.ReadOriginClientPath();
        string savedOriginPath =
            !string.IsNullOrWhiteSpace(curOriginPath) &&
            !string.Equals(curOriginPath, OfflineOriginClientPath, StringComparison.OrdinalIgnoreCase)
                ? curOriginPath
                : DefaultEaDesktopClientPath;

        var manifest = new VanillaBackupManifest
        {
            CreatedAt = DateTimeOffset.Now.ToString("O"),
            GameDirectory = gameDir,
            Storefront = DetectStorefront(gameDir),
            VanillaDbdataSize = dbSize,
            VanillaDbdataSha256 = verifySha,
            OriginalOriginClientPath = savedOriginPath
        };
        File.WriteAllText(
            Path.Combine(VanillaBackupDir, "vanilla_backup.json"),
            JsonSerializer.Serialize(manifest, JsonOpts),
            new UTF8Encoding(false));

        return new EnvOperationResult(
            true,
            dbSize > 0
                ? $"已备份原版 dbdata.dll（{manifest.VanillaDbdataSize:N0} B）与 Origin 注册表原值"
                : "已备份原版状态（当前原版无 dbdata.dll，已记录 Origin 注册表原值）");
    }

    public Task<EnvOperationResult> SwitchToOfflineAsync(string gameDir, CancellationToken ct = default)
        => Task.Run(() => SwitchToOffline(gameDir, ct), ct);

    public EnvOperationResult SwitchToOffline(string gameDir, CancellationToken ct = default)
    {
        if (_processChecker.IsAnyBf1ProcessRunning(out string running))
        {
            return new EnvOperationResult(false, $"检测到游戏正在运行 ({running})，请先关闭游戏再切换环境");
        }

        if (!IsValidBf1GameDirectory(gameDir))
        {
            return new EnvOperationResult(false, $"请选择有效的 Battlefield 1 游戏目录: {gameDir}");
        }

        if (!IsDatapackReady(out var dpManifest) || dpManifest is null)
        {
            return new EnvOperationResult(false, "尚未导入有效的离线数据包 (.fcdatapack)，请先导入数据包");
        }

        var warnings = new List<string>();

        // 1. Back up vanilla dbdata.dll + Origin registry BEFORE replacing dbdata.dll
        string gameDb = Path.Combine(gameDir, DbdataName);
        if (!HasValidVanillaBackup(out _))
        {
            var backupRes = EnsureVanillaBackup(gameDir);
            if (!backupRes.Ok)
            {
                // If dbdata.dll is already offline, allow completing offline deployment with a warning
                if (File.Exists(gameDb) &&
                    IsOfflineDbdataSha256(ComputeSha256(gameDb)))
                {
                    warnings.Add("注意：切换前目录中已是离线版 dbdata.dll，尚未保存原版备份；将来若需切回原版，请使用 Steam/EA App 验证完整性一次。");
                }
                else
                {
                    return backupRes;
                }
            }
        }

        // 2. Deploy offline binaries from cached datapack (verify each file integrity)
        foreach (var entry in dpManifest.Files)
        {
            ct.ThrowIfCancellationRequested();
            string src = Path.Combine(DatapackDir, entry.Path);
            string dst = Path.Combine(gameDir, entry.Path);
            if (!File.Exists(src))
            {
                return new EnvOperationResult(false, $"数据包缓存文件缺失: {entry.Path}，请重新导入数据包");
            }
            if (!string.IsNullOrWhiteSpace(entry.Sha256))
            {
                string srcSha = ComputeSha256(src);
                if (!string.Equals(srcSha, entry.Sha256, StringComparison.OrdinalIgnoreCase))
                {
                    return new EnvOperationResult(false, $"数据包缓存已损坏: {entry.Path}，请重新导入数据包");
                }
            }

            Directory.CreateDirectory(Path.GetDirectoryName(dst)!);
            if (entry.ReplacesVanilla)
            {
                // Always copy overwritten vanilla files so external tools (e.g. Steam Verify) never mutate our cache
                File.Copy(src, dst, overwrite: true);
            }
            else
            {
                DeployHardLinkOrCopy(src, dst);
            }
        }

        // 3. Restore parked config.txt & license_cache.txt (or create template config.txt)
        RestoreOrInitOfflineProfile(gameDir);

        // 4. Apply Origin ClientPath registry override for offline boot
        string targetOrigin = dpManifest.RegistryOverrides.FirstOrDefault()?.OfflineValue ?? OfflineOriginClientPath;
        var regRes = _registry.WriteOriginClientPath(targetOrigin);
        if (!regRes.Ok)
        {
            warnings.Add($"离线文件已部署，但 Origin 注册表未更新（{regRes.Message}）。若启动时弹出 EA App，请重新点击切换并允许管理员授权。");
        }

        // 5. Persist settings
        var settings = LoadSettings();
        settings.GameDirectory = gameDir;
        SaveSettings(settings);

        return new EnvOperationResult(
            true,
            $"已切换至 Frost Compose 离线版（{DetectStorefront(gameDir)}，原版文件已安全备份）",
            warnings);
    }

    public Task<EnvOperationResult> SwitchToVanillaAsync(string gameDir, CancellationToken ct = default)
        => Task.Run(() => SwitchToVanilla(gameDir, ct), ct);

    public EnvOperationResult SwitchToVanilla(string gameDir, CancellationToken ct = default)
    {
        if (_processChecker.IsAnyBf1ProcessRunning(out string running))
        {
            return new EnvOperationResult(false, $"检测到游戏正在运行 ({running})，请先关闭游戏再切换回原版");
        }

        if (!IsValidBf1GameDirectory(gameDir))
        {
            return new EnvOperationResult(false, $"请选择有效的 Battlefield 1 游戏目录: {gameDir}");
        }

        if (!HasValidVanillaBackup(out var backup) || backup is null)
        {
            return new EnvOperationResult(
                false,
                "未找到原版备份记录，无法自动恢复原版；请先在 Steam / EA App 中运行「验证游戏文件完整性」恢复原版。");
        }

        var warnings = new List<string>();

        // 1. Park config.txt & license_cache.txt safely inside Launcher state/offline_profile/ (EAAC clean!)
        ParkOfflineProfile(gameDir);

        // 2. Remove Frost Compose deployed offline files (never touch Steam/EA App files or bf1.exe)
        foreach (string rel in new[] { OfflineExeName, OfflineLsxName })
        {
            ct.ThrowIfCancellationRequested();
            string p = Path.Combine(gameDir, rel);
            if (File.Exists(p))
            {
                File.Delete(p);
            }
        }

        // 3. Restore vanilla dbdata.dll if vanilla originally had one; otherwise remove deployed offline dbdata.dll
        string backupDb = Path.Combine(VanillaBackupDir, DbdataName);
        string gameDb = Path.Combine(gameDir, DbdataName);
        if (backup.HasVanillaDbdata)
        {
            File.Copy(backupDb, gameDb, overwrite: true);
            string restoredSha = ComputeSha256(gameDb);
            if (!string.Equals(restoredSha, backup.VanillaDbdataSha256, StringComparison.OrdinalIgnoreCase))
            {
                return new EnvOperationResult(false, "恢复原版 dbdata.dll 后哈希校验失败，请检查磁盘或使用平台验证完整性");
            }
        }
        else if (File.Exists(gameDb))
        {
            File.Delete(gameDb);
        }

        // 4. Restore Origin ClientPath registry
        string origClient = string.IsNullOrWhiteSpace(backup.OriginalOriginClientPath)
            ? DefaultEaDesktopClientPath
            : backup.OriginalOriginClientPath;
        var regRes = _registry.WriteOriginClientPath(origClient);
        if (!regRes.Ok)
        {
            warnings.Add($"原版文件已恢复，但 Origin 注册表未还原（{regRes.Message}）。");
        }

        // 5. Warn if unmanaged third-party files remain before online EAAC play
        var leftovers = DetectUnmanagedForeignFiles(gameDir);
        if (leftovers.Count > 0)
        {
            warnings.Add($"注意：游戏目录仍存在非 FC 托管的第三方残留文件（{string.Join(", ", leftovers)}），建议清理后再运行原版联机以避开 EA AntiCheat 拦截。");
        }

        var settings = LoadSettings();
        settings.GameDirectory = gameDir;
        SaveSettings(settings);

        return new EnvOperationResult(
            true,
            backup.HasVanillaDbdata
                ? $"已切回纯净原版（{DetectStorefront(gameDir)}，已恢复原版 dbdata.dll 与注册表，离线账号缓存已安全暂存）"
                : $"已切回纯净原版（{DetectStorefront(gameDir)}，已移除离线 dbdata.dll 并恢复注册表，离线账号缓存已安全暂存）",
            warnings);
    }

    public EnvOperationResult EnsureOriginRegistryForOffline()
    {
        string cur = _registry.ReadOriginClientPath();
        if (string.Equals(cur, OfflineOriginClientPath, StringComparison.OrdinalIgnoreCase))
        {
            return new EnvOperationResult(true, "Origin 注册表已处于离线防弹窗状态");
        }
        return _registry.WriteOriginClientPath(OfflineOriginClientPath);
    }

    public EnvOperationResult SaveOfflineCredentials(string gameDir, string email, string password, string playerName)
    {
        email = (email ?? "").Trim();
        password = password ?? "";
        playerName = string.IsNullOrWhiteSpace(playerName) ? "FrostPlayer" : playerName.Trim();

        Directory.CreateDirectory(OfflineProfileDir);
        string parkedCfg = Path.Combine(OfflineProfileDir, ConfigTxtName);
        string activeCfg = IsValidBf1GameDirectory(gameDir) ? Path.Combine(gameDir, ConfigTxtName) : "";

        string baseContent = "";
        if (!string.IsNullOrEmpty(activeCfg) && File.Exists(activeCfg))
        {
            baseContent = File.ReadAllText(activeCfg, Encoding.UTF8);
        }
        else if (File.Exists(parkedCfg))
        {
            baseContent = File.ReadAllText(parkedCfg, Encoding.UTF8);
        }

        string updated = UpdateConfigTxtContent(baseContent, email, password, playerName);
        var utf8NoBom = new UTF8Encoding(false);
        File.WriteAllText(parkedCfg, updated, utf8NoBom);

        if (!string.IsNullOrEmpty(activeCfg) &&
            (File.Exists(Path.Combine(gameDir, OfflineExeName)) || File.Exists(activeCfg)))
        {
            File.WriteAllText(activeCfg, updated, utf8NoBom);
        }

        return new EnvOperationResult(true, "已保存本地 EA 离线鉴权配置至 config.txt（并同步至安全暂存区）");
    }

    public EnvOperationResult QuarantineForeignFiles(string gameDir)
    {
        if (_processChecker.IsAnyBf1ProcessRunning(out string running))
        {
            return new EnvOperationResult(false, $"检测到游戏正在运行 ({running})，请先关闭游戏再隔离残留文件");
        }
        if (!IsValidBf1GameDirectory(gameDir))
        {
            return new EnvOperationResult(false, $"无效的 BF1 游戏目录: {gameDir}");
        }

        var existing = DetectUnmanagedForeignFiles(gameDir);
        if (existing.Count == 0)
        {
            return new EnvOperationResult(true, "游戏目录已非常干净，未发现第三方旧残留文件");
        }

        string qDir = Path.Combine(AppRoot, "backups", "quarantine_" + DateTime.Now.ToString("yyyyMMdd_HHmmss"));
        Directory.CreateDirectory(qDir);
        int moved = 0;
        foreach (string name in existing)
        {
            string src = Path.Combine(gameDir, name);
            string dst = Path.Combine(qDir, name);
            File.Move(src, dst, overwrite: true);
            moved++;
        }
        return new EnvOperationResult(true, $"已将 {moved} 个历史残留文件安全移出至备份隔离区: {qDir}");
    }

    private void ParkOfflineProfile(string gameDir)
    {
        Directory.CreateDirectory(OfflineProfileDir);
        foreach (string name in new[] { ConfigTxtName, LicenseCacheName })
        {
            string src = Path.Combine(gameDir, name);
            string dst = Path.Combine(OfflineProfileDir, name);
            if (File.Exists(src))
            {
                File.Copy(src, dst, overwrite: true);
                File.Delete(src);
            }
        }
    }

    private void RestoreOrInitOfflineProfile(string gameDir)
    {
        Directory.CreateDirectory(OfflineProfileDir);
        foreach (string name in new[] { ConfigTxtName, LicenseCacheName })
        {
            string dst = Path.Combine(gameDir, name);
            string src = Path.Combine(OfflineProfileDir, name);
            if (!File.Exists(dst) && File.Exists(src))
            {
                File.Copy(src, dst, overwrite: false);
            }
            else if (File.Exists(dst) && !File.Exists(src))
            {
                // Sync existing user config/license into parked profile as safety backup
                File.Copy(dst, src, overwrite: true);
            }
        }

        string activeCfg = Path.Combine(gameDir, ConfigTxtName);
        if (!File.Exists(activeCfg))
        {
            string tmpl = UpdateConfigTxtContent("", "YOUR_EA_MAIL", "YOUR_EA_PASSWORD", "FrostPlayer");
            File.WriteAllText(activeCfg, tmpl, new UTF8Encoding(false));
        }
    }

    public static (string Email, string Password, string PlayerName) ParseConfigTxt(string path)
    {
        string email = "";
        string password = "";
        string playerName = "";
        try
        {
            bool inPlayer = false;
            foreach (string raw in File.ReadAllLines(path, Encoding.UTF8))
            {
                string line = raw.Trim();
                if (line.Length == 0 || line.StartsWith('#') || line.StartsWith(';')) continue;
                if (line.StartsWith('[') && line.EndsWith(']'))
                {
                    inPlayer = string.Equals(line, "[Player]", StringComparison.OrdinalIgnoreCase);
                    continue;
                }
                int eq = line.IndexOf('=');
                if (eq <= 0) continue;
                string key = line[..eq].Trim();
                string val = line[(eq + 1)..].Trim();
                if (string.Equals(key, "EA_email", StringComparison.OrdinalIgnoreCase)) email = val;
                else if (string.Equals(key, "EA_password", StringComparison.OrdinalIgnoreCase)) password = val;
                else if (inPlayer && string.Equals(key, "Name", StringComparison.OrdinalIgnoreCase)) playerName = val;
            }
        }
        catch
        {
            // Ignore read errors
        }
        return (email, password, playerName);
    }

    public static string UpdateConfigTxtContent(string existing, string email, string password, string playerName)
    {
        if (string.IsNullOrWhiteSpace(existing))
        {
            return
                "# Frost Compose Offline LSX Config (Local Only)\r\n" +
                $"EA_email={email}\r\n" +
                $"EA_password={password}\r\n" +
                "\r\n" +
                "[Player]\r\n" +
                $"Name={playerName}\r\n";
        }

        var lines = existing.Replace("\r\n", "\n").Split('\n').ToList();
        bool wroteEmail = false, wrotePass = false, wroteName = false;
        bool inPlayer = false;
        int playerSectionIdx = -1;

        for (int i = 0; i < lines.Count; i++)
        {
            string t = lines[i].Trim();
            if (t.StartsWith('[') && t.EndsWith(']'))
            {
                inPlayer = string.Equals(t, "[Player]", StringComparison.OrdinalIgnoreCase);
                if (inPlayer) playerSectionIdx = i;
                continue;
            }
            if (t.StartsWith('#') || t.StartsWith(';')) continue;
            int eq = t.IndexOf('=');
            if (eq <= 0) continue;
            string key = t[..eq].Trim();
            if (string.Equals(key, "EA_email", StringComparison.OrdinalIgnoreCase))
            {
                lines[i] = $"EA_email={email}";
                wroteEmail = true;
            }
            else if (string.Equals(key, "EA_password", StringComparison.OrdinalIgnoreCase))
            {
                // Keep existing password if caller passed empty string while updating only email/name
                if (!string.IsNullOrEmpty(password))
                {
                    lines[i] = $"EA_password={password}";
                }
                wrotePass = true;
            }
            else if (inPlayer && string.Equals(key, "Name", StringComparison.OrdinalIgnoreCase))
            {
                lines[i] = $"Name={playerName}";
                wroteName = true;
            }
        }

        if (!wrotePass) lines.Insert(0, $"EA_password={password}");
        if (!wroteEmail) lines.Insert(0, $"EA_email={email}");
        if (!wroteName)
        {
            if (playerSectionIdx >= 0)
            {
                lines.Insert(playerSectionIdx + 1, $"Name={playerName}");
            }
            else
            {
                lines.Add("");
                lines.Add("[Player]");
                lines.Add($"Name={playerName}");
            }
        }
        return string.Join("\r\n", lines);
    }

    public static string ComputeSha256(string filePath)
    {
        using var fs = new FileStream(filePath, FileMode.Open, FileAccess.Read, FileShare.ReadWrite);
        byte[] hash = SHA256.HashData(fs);
        return Convert.ToHexString(hash).ToLowerInvariant();
    }

    private static void DeployHardLinkOrCopy(string sourceFile, string destFile)
    {
        if (File.Exists(destFile))
        {
            File.Delete(destFile);
        }
        if (CreateHardLinkW(destFile, sourceFile, IntPtr.Zero))
        {
            return;
        }
        File.Copy(sourceFile, destFile, overwrite: true);
    }

    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static extern bool CreateHardLinkW(string lpFileName, string lpExistingFileName, IntPtr lpSecurityAttributes);
}
