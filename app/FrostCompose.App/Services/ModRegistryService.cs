using System.IO;
using System.IO.Compression;
using System.Reflection;
using System.Runtime.Loader;
using System.Text.Json;
using FrostCompose.App.Models;
using FrostCompose.App.Views;
using FrostCompose.ModUI.Contracts;

namespace FrostCompose.App.Services;

public sealed class ModPackageItem
{
    public string Id { get; set; } = "";
    public string Name { get; set; } = "";
    public string Version { get; set; } = "-";
    public string Author { get; set; } = "";
    public string Description { get; set; } = "";
    public string ModDirectory { get; set; } = "";
    public string RuntimeDllPath { get; set; } = "";
    public string RuntimeDllName { get; set; } = "";
    public string LoadStage { get; set; } = "runtime";
    public bool IsManifestPackage { get; set; }
    public bool IsEnabled { get; set; }
    public bool IsLoaded { get; set; }
    public bool IsAutoYielded { get; set; }
    public string YieldedToModId { get; set; } = "";
    public ModLifecycleState LifecycleState { get; set; } = ModLifecycleState.Disabled;
    public ModNetworkTier NetworkTier { get; set; } = ModNetworkTier.GameplayShared;
    public string PackageSha256 { get; set; } = "";
    public bool HasGameplayConfig { get; set; }
    public string GameplayConfigSha256 { get; set; } = "";
    public bool HasSharedAssets { get; set; }
    public string SharedAssetsSha256 { get; set; } = "";
    public int LoadOrder { get; set; } = -1;
    public bool HasSemanticConflict { get; set; }
    public string DiagnosticSummary { get; set; } = "";
    public ModManifestDto? Manifest { get; set; }

    public string NetworkTierBadge => ModAuditService.NetworkTierDisplayLabel(NetworkTier);

    public bool HasConfigUi =>
        Manifest is not null &&
        (!string.IsNullOrWhiteSpace(Manifest.UiAssembly) ||
         (Manifest.ConfigSchema is { Count: > 0 }));

    public string ConfigModeBadge => Manifest is null
        ? "无"
        : !string.IsNullOrWhiteSpace(Manifest.UiAssembly)
            ? "自定义 UI"
            : (Manifest.ConfigSchema is { Count: > 0 } ? "Schema" : "无");

    public string StatusBadge => LifecycleState switch
    {
        ModLifecycleState.OutdatedMod => "⚠ 版本过旧 (需升级清单)",
        ModLifecycleState.AuditBlocked => "⛔ 清单审计未通过",
        ModLifecycleState.IncompatibleHost => "⛔ 宿主版本不兼容",
        ModLifecycleState.ProfileSkipped => "○ 当前运行形态跳过",
        ModLifecycleState.AssetMissing => "⛔ 缺少或损坏外置资产",
        ModLifecycleState.Yielded => string.IsNullOrWhiteSpace(YieldedToModId) ? "已退让" : $"已退让 ({YieldedToModId})",
        ModLifecycleState.ConflictBlocked => "⛔ 依赖/冲突阻断",
        ModLifecycleState.Failed => "✖ 加载失败",
        ModLifecycleState.Partial => IsLoaded ? "◐ 兼容运行" : "◐ 兼容模式",
        _ => HasSemanticConflict
            ? (IsLoaded ? "⚠ 运行中 (独占冲突)" : "⚠ 独占冲突")
            : (IsLoaded
                ? "● 运行中"
                : (IsManifestPackage
                    ? (IsEnabled ? (LoadOrder >= 0 ? $"已启用 (#{LoadOrder + 1})" : "已启用 (启动加载)") : "未启用")
                    : "本地实验 DLL"))
    };

    public string CleanStatusLabel => LifecycleState switch
    {
        ModLifecycleState.OutdatedMod => "版本过旧 · 需升级清单格式",
        ModLifecycleState.AuditBlocked => "清单审计未通过",
        ModLifecycleState.IncompatibleHost => "宿主构建或形态不兼容",
        ModLifecycleState.ProfileSkipped => "当前运行形态跳过",
        ModLifecycleState.AssetMissing => "缺少或损坏独立外部资产",
        ModLifecycleState.Yielded => string.IsNullOrWhiteSpace(YieldedToModId) ? "已退让" : $"已退让给 {YieldedToModId}",
        ModLifecycleState.ConflictBlocked => "依赖或冲突阻断",
        ModLifecycleState.Failed => "加载失败",
        ModLifecycleState.Partial => IsLoaded ? "兼容运行" : "兼容模式",
        _ => HasSemanticConflict
            ? (IsLoaded ? "运行中 · 有冲突" : "存在冲突")
            : (IsLoaded ? "运行中" : "")
    };

    public bool HasNotableStatus => !string.IsNullOrEmpty(CleanStatusLabel);

    public string StatusTone => LifecycleState switch
    {
        ModLifecycleState.ConflictBlocked or ModLifecycleState.Failed or ModLifecycleState.AuditBlocked
            or ModLifecycleState.IncompatibleHost or ModLifecycleState.AssetMissing => "error",
        ModLifecycleState.OutdatedMod => "warning",
        ModLifecycleState.Yielded or ModLifecycleState.ProfileSkipped => "muted",
        _ when HasSemanticConflict => "warning",
        _ when IsLoaded => "success",
        _ => "muted"
    };

    public string MetaLine => string.IsNullOrWhiteSpace(Author)
        ? $"v{Version}  ·  {NetworkTierBadge}"
        : $"v{Version}  ·  {Author}  ·  {NetworkTierBadge}";
}

internal sealed class ModUiPluginLoadContext : AssemblyLoadContext
{
    private readonly AssemblyDependencyResolver _resolver;

    public ModUiPluginLoadContext(string pluginDllPath)
        : base(name: $"ModUI_{Path.GetFileNameWithoutExtension(pluginDllPath)}_{Guid.NewGuid():N}", isCollectible: true)
    {
        _resolver = new AssemblyDependencyResolver(pluginDllPath);
    }

    public Assembly LoadPluginFromMemory(string pluginDllPath)
    {
        byte[] bytes = File.ReadAllBytes(pluginDllPath);
        using var ms = new MemoryStream(bytes, writable: false);
        return LoadFromStream(ms);
    }

    protected override Assembly? Load(AssemblyName assemblyName)
    {
        // Always share the host's contract & WPF framework assemblies for exact type identity
        if (string.Equals(assemblyName.Name, "FrostCompose.ModUI.Contracts", StringComparison.OrdinalIgnoreCase))
        {
            return typeof(IModConfigProvider).Assembly;
        }
        string? path = _resolver.ResolveAssemblyToPath(assemblyName);
        if (path is null || !File.Exists(path)) return null;
        byte[] bytes = File.ReadAllBytes(path);
        using var ms = new MemoryStream(bytes, writable: false);
        return LoadFromStream(ms);
    }
}

public enum EnabledSelectionStatus
{
    Missing = 0,
    Present = 1,
    Corrupt = 2
}

public sealed class ModRegistryService
{
    private sealed record CachedUiPlugin(DateTime LastWriteUtc, long Length, Assembly Assembly, ModUiPluginLoadContext Context);

    private readonly string _repoRoot;
    private readonly string _defaultModsDir;
    private readonly string _modsDir;
    private readonly string _modDataRoot;
    private readonly Dictionary<string, CachedUiPlugin> _loadedUiAssemblies = new(StringComparer.OrdinalIgnoreCase);

    private static readonly JsonSerializerOptions JsonOpts = new()
    {
        PropertyNameCaseInsensitive = true,
        WriteIndented = true
    };

    public ModRegistryService(string repoRoot, string? modsDirOverride = null, string? modDataRootOverride = null)
    {
        _repoRoot = Path.TrimEndingDirectorySeparator(Path.GetFullPath(repoRoot));
        _defaultModsDir = Path.Combine(_repoRoot, "mods");
        _modsDir = string.IsNullOrWhiteSpace(modsDirOverride)
            ? _defaultModsDir
            : Path.TrimEndingDirectorySeparator(Path.GetFullPath(modsDirOverride));
        _modDataRoot = string.IsNullOrWhiteSpace(modDataRootOverride)
            ? ModStateService.DefaultModDataRootFor(_repoRoot)
            : Path.TrimEndingDirectorySeparator(Path.GetFullPath(modDataRootOverride));
    }

    public string ModsDirectory => _modsDir;
    public string ModDataRoot => _modDataRoot;

    public string GetEnabledSelectionFilePath()
    {
        if (ModStateService.TryResolveEnabledModsPath(_modsDir, _modDataRoot, _defaultModsDir, out string path, out _, createParent: false))
            return path;
        throw new IOException("无法解析模组启用清单路径");
    }

    public (EnabledSelectionStatus Status, HashSet<string> Ids, string Error) ReadEnabledModIdsStrict()
    {
        var set = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
        if (!ModStateService.TryResolveEnabledModsPath(_modsDir, _modDataRoot, _defaultModsDir, out string enabledFile, out string pathErr, createParent: false))
        {
            return (EnabledSelectionStatus.Corrupt, set, pathErr);
        }
        if (!File.Exists(enabledFile))
        {
            if (Directory.Exists(enabledFile))
            {
                return (EnabledSelectionStatus.Corrupt, set, "enabled_mods.json path is a directory");
            }
            return (EnabledSelectionStatus.Missing, set, "");
        }

        try
        {
            string raw = File.ReadAllText(enabledFile);
            using var doc = JsonDocument.Parse(raw);
            if (doc.RootElement.ValueKind != JsonValueKind.Array)
            {
                return (EnabledSelectionStatus.Corrupt, set, "Invalid enabled_mods.json: expected JSON array");
            }
            foreach (var elem in doc.RootElement.EnumerateArray())
            {
                if (elem.ValueKind != JsonValueKind.String)
                {
                    return (EnabledSelectionStatus.Corrupt, set, "Invalid enabled_mods.json: expected string mod ID");
                }
                string id = (elem.GetString() ?? "").Trim();
                if (!ModStateService.IsValidToken(id))
                    return (EnabledSelectionStatus.Corrupt, set, "Invalid enabled_mods.json: invalid mod ID");
                set.Add(id);
            }
            return (EnabledSelectionStatus.Present, set, "");
        }
        catch (Exception ex)
        {
            return (EnabledSelectionStatus.Corrupt, set, $"Invalid enabled_mods.json: {ex.Message}");
        }
    }

    public HashSet<string> ReadEnabledModIds(out bool fileExists)
    {
        var (status, ids, _) = ReadEnabledModIdsStrict();
        fileExists = status == EnabledSelectionStatus.Present;
        return ids;
    }

    public void SaveEnabledModIds(IEnumerable<string> modIds)
    {
        if (!ModStateService.TryResolveEnabledModsPath(_modsDir, _modDataRoot, _defaultModsDir, out string enabledFile, out string pathErr, createParent: true))
        {
            throw new IOException(pathErr);
        }
        using var writer = ModStateService.AcquireStateLease(_modDataRoot);
        var previous = ReadEnabledModIdsStrict();
        if (previous.Status == EnabledSelectionStatus.Corrupt) throw new InvalidDataException(previous.Error);
        var sorted = modIds
            .Where(s => !string.IsNullOrWhiteSpace(s))
            .Select(s => s.Trim().ToLowerInvariant())
            .Distinct(StringComparer.OrdinalIgnoreCase)
            .OrderBy(s => s, StringComparer.OrdinalIgnoreCase)
            .ToList();
        if (sorted.Any(id => !ModStateService.IsValidToken(id))) throw new InvalidDataException("无效模组 ID");
        string json = JsonSerializer.Serialize(sorted, JsonOpts);
        string tmp = enabledFile + $".tmp.{Environment.ProcessId}.{Guid.NewGuid():N}";
        try
        {
            File.WriteAllText(tmp, json, new System.Text.UTF8Encoding(encoderShouldEmitUTF8Identifier: false));
            File.Move(tmp, enabledFile, overwrite: true);
        }
        catch
        {
            try { if (File.Exists(tmp)) File.Delete(tmp); } catch { }
            throw;
        }
    }

    public List<ModPackageItem> DiscoverAllMods(IReadOnlyCollection<LoadedModDto> runtimeLoadedMods)
        => DiscoverAllModsWithResolution(runtimeLoadedMods, forceLaunch: false).Mods;

    public (List<ModPackageItem> Mods, ModResolutionResult Resolution) DiscoverAllModsWithResolution(
        IReadOnlyCollection<LoadedModDto> runtimeLoadedMods,
        bool forceLaunch = false,
        string runtimeProfile = ModSolveOptions.DefaultRuntimeProfile,
        string? modDataRoot = null,
        string? sharedAssetsRoot = null)
    {
        var result = new List<ModPackageItem>();
        var loadedByName = new Dictionary<string, LoadedModDto>(StringComparer.OrdinalIgnoreCase);
        foreach (var m in runtimeLoadedMods)
        {
            loadedByName[m.Name] = m;
        }

        var (selectionStatus, enabledSet, selectionErr) = ReadEnabledModIdsStrict();
        bool hasEnabledFile = selectionStatus == EnabledSelectionStatus.Present;
        var claimedDllNames = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
        var solverInputs = new List<SolverModInput>();
        var errors = new List<ConflictDiagnostic>();
        if (selectionStatus == EnabledSelectionStatus.Corrupt)
        {
            errors.Add(new ConflictDiagnostic
            {
                Severity = ConflictSeverity.Fatal,
                Kind = "manifest_audit_violation",
                ModA = "",
                ActionTaken = "blocked",
                Message = string.IsNullOrWhiteSpace(selectionErr) ? "Invalid enabled_mods.json" : selectionErr
            });
        }

        // 1. Structured mod packages under mods/<mod-id>/mod.json
        if (Directory.Exists(_modsDir))
        {
            foreach (string dir in Directory.EnumerateDirectories(_modsDir).OrderBy(d => d, StringComparer.OrdinalIgnoreCase))
            {
                string manifestPath = Path.Combine(dir, "mod.json");
                if (!File.Exists(manifestPath)) continue;

                try
                {
                    var manifest = JsonSerializer.Deserialize<ModManifestDto>(File.ReadAllText(manifestPath), JsonOpts);
                    if (manifest is null || !ModStateService.IsValidToken(manifest.Id) ||
                        !string.Equals(manifest.Id, Path.GetFileName(dir), StringComparison.OrdinalIgnoreCase))
                        throw new InvalidDataException("Invalid or misplaced mod ID");
                    string id = manifest.Id;
                    if (string.IsNullOrWhiteSpace(manifest.Name)) manifest.Name = id;

                    string dllPath = string.IsNullOrWhiteSpace(manifest.RuntimeDll)
                        ? ""
                        : Path.GetFullPath(Path.Combine(dir, manifest.RuntimeDll));
                    string dllName = string.IsNullOrEmpty(dllPath) ? "" : Path.GetFileName(dllPath);
                    bool isLoaded = !string.IsNullOrEmpty(dllName) && loadedByName.ContainsKey(dllName);
                    if (!string.IsNullOrEmpty(dllName)) claimedDllNames.Add(dllName);

                    bool isEnabled = hasEnabledFile ? enabledSet.Contains(id) : manifest.EnabledByDefault;
                    var solverInput = SolverModInput.FromManifest(manifest, isEnabled);
                    if (manifest.Rules is { Count: > 0 })
                    {
                        var augmentedCaps = new List<CapabilityClaimDto>(solverInput.Capabilities);
                        foreach (string relRule in manifest.Rules)
                        {
                            if (string.IsNullOrWhiteSpace(relRule)) continue;
                            string rulePath = Path.GetFullPath(Path.Combine(dir, relRule));
                            if (File.Exists(rulePath))
                            {
                                try
                                {
                                    augmentedCaps.AddRange(ModConflictSolver.ExtractRuleClaimsFromJson(File.ReadAllText(rulePath)));
                                }
                                catch { /* ignore unreadable rule file */ }
                            }
                        }
                        solverInput.Capabilities = augmentedCaps;
                    }
                    solverInputs.Add(solverInput);

                    result.Add(new ModPackageItem
                    {
                        Id = id,
                        Name = manifest.Name,
                        Version = string.IsNullOrWhiteSpace(manifest.Version) ? "1.0.0" : manifest.Version,
                        Author = manifest.Author,
                        Description = manifest.Description,
                        ModDirectory = dir,
                        RuntimeDllPath = dllPath,
                        RuntimeDllName = dllName,
                        LoadStage = string.IsNullOrWhiteSpace(manifest.LoadStage) ? "runtime" : manifest.LoadStage,
                        IsManifestPackage = true,
                        IsEnabled = isEnabled,
                        IsLoaded = isLoaded,
                        Manifest = manifest
                    });
                }
                catch (Exception ex)
                {
                    errors.Add(new ConflictDiagnostic { Severity = ConflictSeverity.Fatal, Kind = "manifest_audit_violation",
                        ModA = Path.GetFileName(dir), ActionTaken = "blocked", Message = $"{dir}: {ex.Message}" });
                }
            }
        }

        // 2. Any other currently loaded runtime mods not in a manifest package
        foreach (var m in runtimeLoadedMods)
        {
            if (claimedDllNames.Contains(m.Name)) continue;
            claimedDllNames.Add(m.Name);
            result.Add(new ModPackageItem
            {
                Id = Path.GetFileNameWithoutExtension(m.Name),
                Name = m.Name,
                Version = "-",
                ModDirectory = Path.GetDirectoryName(m.Path) ?? "",
                RuntimeDllPath = m.Path,
                RuntimeDllName = m.Name,
                LoadStage = "runtime",
                IsManifestPackage = false,
                IsEnabled = true,
                IsLoaded = true
            });
        }

        // 3. Generic 4-in-1 ResourceClaim conflict & topological resolution (zero hardcoded mod IDs)
        string effModDataRoot = string.IsNullOrWhiteSpace(modDataRoot) ? _modDataRoot : modDataRoot;
        string effSharedAssetsRoot = string.IsNullOrWhiteSpace(sharedAssetsRoot)
            ? ExternalAssetService.DefaultSharedAssetsRootFor(_repoRoot)
            : sharedAssetsRoot;
        var solveOpts = new ModSolveOptions
        {
            ForceLaunch = forceLaunch,
            RuntimeProfile = runtimeProfile,
            CheckExternalAssets = true,
            SharedAssetsRoot = effSharedAssetsRoot,
            ModDataRoot = effModDataRoot,
            VerificationCacheRoot = ModStateService.DefaultVerificationCacheRoot(effModDataRoot)
        };
        var resolution = ModConflictSolver.Solve(solverInputs, solveOpts);
        resolution.Diagnostics.AddRange(errors);
        var resolvedById = resolution.Mods.ToDictionary(m => m.Id, StringComparer.OrdinalIgnoreCase);
        var conflictModIds = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
        foreach (var d in resolution.Diagnostics.Where(d => d.Severity == ConflictSeverity.Conflict))
        {
            if (!string.IsNullOrWhiteSpace(d.ModA)) conflictModIds.Add(d.ModA);
            if (!string.IsNullOrWhiteSpace(d.ModB)) conflictModIds.Add(d.ModB);
        }

        foreach (var item in result)
        {
            if (!item.IsManifestPackage) continue;
            if (!resolvedById.TryGetValue(item.Id, out var st)) continue;

            item.LifecycleState = st.State;
            item.NetworkTier = st.NetworkTier;
            item.LoadOrder = st.LoadOrder;
            item.IsAutoYielded = (st.State == ModLifecycleState.Yielded);
            item.YieldedToModId = st.YieldedTo;
            item.HasSemanticConflict = conflictModIds.Contains(item.Id);
            item.DiagnosticSummary = st.Reason;

            if (st.State == ModLifecycleState.Active && item.Manifest is not null && !string.IsNullOrWhiteSpace(item.ModDirectory))
            {
                ModFingerprintResult fp;
                try { fp = ModAuditService.ComputeModFingerprint(item.ModDirectory, item.Manifest, effModDataRoot); }
                catch (Exception ex) when (ex is IOException or UnauthorizedAccessException or ArgumentException)
                {
                    fp = new ModFingerprintResult();
                }
                if (fp.Ok)
                {
                    item.PackageSha256 = fp.PackageSha256Hex;
                    item.HasGameplayConfig = fp.HasGameplayConfig;
                    item.GameplayConfigSha256 = fp.GameplayConfigSha256Hex;
                    item.HasSharedAssets = fp.HasSharedAssets;
                    item.SharedAssetsSha256 = fp.SharedAssetsSha256Hex;
                    st.PackageSha256 = fp.PackageSha256Hex;
                    st.HasGameplayConfig = fp.HasGameplayConfig;
                    st.GameplayConfigSha256 = fp.GameplayConfigSha256Hex;
                    st.HasSharedAssets = fp.HasSharedAssets;
                    st.SharedAssetsSha256 = fp.SharedAssetsSha256Hex;
                }
                else
                {
                    item.LifecycleState = st.State = ModLifecycleState.AuditBlocked;
                    item.DiagnosticSummary = st.Reason = $"{item.Id} 的载荷或同步配置无法计算指纹";
                    resolution.Diagnostics.Add(new ConflictDiagnostic { Severity = ConflictSeverity.Fatal,
                        Kind = "manifest_audit_violation", ModA = item.Id, Message = st.Reason, ActionTaken = "blocked" });
                }
            }
        }

        return (result, resolution);
    }

    /// <summary>
    /// Install a Frost Compose native .fcmod archive (standard Zip containing mod.json) into mods/&lt;id&gt;/.
    /// Stages and verifies before replacement. External user state is never part of the swap.
    /// </summary>
    public (bool Ok, string ModId, string InstalledDir, string Error) InstallFcmodArchive(string fcmodPath)
    {
        if (string.IsNullOrWhiteSpace(fcmodPath) || !File.Exists(fcmodPath))
        {
            return (false, "", "", $"未找到 .fcmod 包文件: {fcmodPath}");
        }

        try
        {
            using var archive = ZipFile.OpenRead(fcmodPath);

            // Locate mod.json at archive root or single top-level directory
            ZipArchiveEntry? manifestEntry = archive.Entries.FirstOrDefault(e =>
                string.Equals(e.FullName.Replace('\\', '/').TrimStart('/'), "mod.json", StringComparison.OrdinalIgnoreCase));
            string stripPrefix = "";
            if (manifestEntry is null)
            {
                manifestEntry = archive.Entries.FirstOrDefault(e =>
                {
                    string norm = e.FullName.Replace('\\', '/').TrimStart('/');
                    int slash = norm.IndexOf('/');
                    return slash > 0 && string.Equals(norm[(slash + 1)..], "mod.json", StringComparison.OrdinalIgnoreCase);
                });
                if (manifestEntry is not null)
                {
                    string norm = manifestEntry.FullName.Replace('\\', '/').TrimStart('/');
                    stripPrefix = norm[..(norm.IndexOf('/') + 1)];
                }
            }

            if (manifestEntry is null)
            {
                return (false, "", "", "无效的 .fcmod 包：压缩包根目录缺少 mod.json");
            }

            ModManifestDto? manifest;
            using (var reader = new StreamReader(manifestEntry.Open()))
            {
                manifest = JsonSerializer.Deserialize<ModManifestDto>(reader.ReadToEnd(), JsonOpts);
            }
            if (manifest is null || string.IsNullOrWhiteSpace(manifest.Id))
            {
                return (false, "", "", "无效的 .fcmod 包：mod.json 缺少有效的 id 字段");
            }

            string modId = manifest.Id;
            if (!ModStateService.IsValidToken(modId) || modId.Length > 63)
                return (false, "", "", $"非法的模组 ID: {modId}");
            var audit = ModAuditService.AuditManifest(SolverModInput.FromManifest(manifest, true));
            if (!audit.Ok) return (false, modId, "", audit.Reason);
            Directory.CreateDirectory(_modsDir);
            if ((File.GetAttributes(_modsDir) & FileAttributes.ReparsePoint) != 0)
                throw new IOException("模组目录不能为链接");
            string targetDir = Path.GetFullPath(Path.Combine(_modsDir, modId));
            if (Directory.Exists(targetDir) && (File.GetAttributes(targetDir) & FileAttributes.ReparsePoint) != 0)
                throw new IOException("模组安装目标不能为链接");
            string stage = Path.Combine(_repoRoot, $".fc-install-{Guid.NewGuid():N}");
            string stagePrefix = Path.GetFullPath(stage) + Path.DirectorySeparatorChar;
            var destinations = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
            // Validate every entry against Zip-Slip before writing anything
            var planned = new List<(ZipArchiveEntry Entry, string DestPath)>();
            foreach (var entry in archive.Entries)
            {
                string norm = entry.FullName.Replace('\\', '/').TrimStart('/');
                if (!string.IsNullOrEmpty(stripPrefix))
                {
                    if (!norm.StartsWith(stripPrefix, StringComparison.OrdinalIgnoreCase)) continue;
                    norm = norm[stripPrefix.Length..];
                }
                if (string.IsNullOrWhiteSpace(norm) || norm.EndsWith('/')) continue;

                string dest = Path.GetFullPath(Path.Combine(stage, norm.Replace('/', Path.DirectorySeparatorChar)));
                if (!dest.StartsWith(stagePrefix, StringComparison.OrdinalIgnoreCase) || !destinations.Add(dest))
                {
                    return (false, "", "", $"安全拦截：.fcmod 内包含越界路径 ({entry.FullName})");
                }
                planned.Add((entry, dest));
            }

            string backup = stage + ".previous";
            Directory.CreateDirectory(stage);
            try
            {
                foreach (var (entry, dest) in planned)
                {
                    Directory.CreateDirectory(Path.GetDirectoryName(dest)!);
                    entry.ExtractToFile(dest, overwrite: false);
                }
                if (!ModAuditService.ComputeModFingerprint(stage, manifest, Path.Combine(stage, ".empty-state")).Ok)
                    throw new InvalidDataException("模组载荷缺失或默认配置无效");
                EvictUiAssembliesUnder(targetDir);
                if (Directory.Exists(targetDir)) Directory.Move(targetDir, backup);
                try { Directory.Move(stage, targetDir); }
                catch
                {
                    if (Directory.Exists(backup)) Directory.Move(backup, targetDir);
                    throw;
                }
            }
            finally
            {
                if (Directory.Exists(stage)) Directory.Delete(stage, recursive: true);
            }
            if (Directory.Exists(backup)) Directory.Delete(backup, recursive: true);
            return (true, modId, targetDir, "");
        }
        catch (Exception ex)
        {
            return (false, "", "", $"安装 .fcmod 失败: {ex.Message}");
        }
    }

    /// <summary>
    /// Safely uninstalls an installed .fcmod package directory under mods/ and removes it from enabled_mods.json.
    /// </summary>
    public (bool Ok, string Error) UninstallMod(string modId)
    {
        if (string.IsNullOrWhiteSpace(modId))
        {
            return (false, "无效的模组标识。");
        }

        string cleanId = modId.Trim();
        if (!ModStateService.IsValidToken(cleanId) || cleanId.Length > 63)
        {
            return (false, $"非法的模组标识: {cleanId}");
        }

        try
        {
            string modsFull = Path.GetFullPath(_modsDir);
            string modsFullWithSep = modsFull.EndsWith(Path.DirectorySeparatorChar)
                ? modsFull
                : modsFull + Path.DirectorySeparatorChar;
            string targetDir = Path.GetFullPath(Path.Combine(modsFull, cleanId));

            if (!targetDir.StartsWith(modsFullWithSep, StringComparison.OrdinalIgnoreCase))
            {
                return (false, "安全拦截：目标路径超出模组目录范围。");
            }

            EvictUiAssembliesUnder(targetDir);
            if (Directory.Exists(targetDir))
            {
                Directory.Delete(targetDir, recursive: true);
            }

            var (st, enabled, _) = ReadEnabledModIdsStrict();
            if (st == EnabledSelectionStatus.Present && enabled.Remove(cleanId))
            {
                SaveEnabledModIds(enabled);
            }

            return (true, "");
        }
        catch (Exception ex)
        {
            return (false, $"移除模组失败: {ex.Message}");
        }
    }

    public (bool Ok, IModConfigProvider? Provider, string Error) CreateConfigProvider(ModPackageItem mod)
    {
        if (mod.Manifest is null)
        {
            return (false, null, "该模组未提供 mod.json 配置声明。");
        }

        // Tier 2: Custom WPF UI plugin assembly
        if (!string.IsNullOrWhiteSpace(mod.Manifest.UiAssembly))
        {
            string asmPath = Path.GetFullPath(Path.Combine(mod.ModDirectory, mod.Manifest.UiAssembly));
            if (!File.Exists(asmPath))
            {
                return (false, null, $"未找到模组自定义配置界面程序集: {asmPath}（请先编译该模组）");
            }
            try
            {
                var fi = new FileInfo(asmPath);
                Assembly asm;
                if (_loadedUiAssemblies.TryGetValue(asmPath, out var cached) &&
                    cached.LastWriteUtc == fi.LastWriteTimeUtc &&
                    cached.Length == fi.Length)
                {
                    asm = cached.Assembly;
                }
                else
                {
                    if (cached is not null)
                    {
                        _loadedUiAssemblies.Remove(asmPath);
                        cached.Context.Unload();
                    }
                    var ctx = new ModUiPluginLoadContext(asmPath);
                    asm = ctx.LoadPluginFromMemory(asmPath);
                    _loadedUiAssemblies[asmPath] = new CachedUiPlugin(fi.LastWriteTimeUtc, fi.Length, asm, ctx);
                }

                Type? providerType = null;
                if (!string.IsNullOrWhiteSpace(mod.Manifest.UiType))
                {
                    providerType = asm.GetType(mod.Manifest.UiType, throwOnError: false);
                }
                providerType ??= asm.GetExportedTypes()
                    .FirstOrDefault(t => !t.IsAbstract && !t.IsInterface && typeof(IModConfigProvider).IsAssignableFrom(t));

                if (providerType is null)
                {
                    return (false, null, $"程序集 {Path.GetFileName(asmPath)} 中未找到实现 IModConfigProvider 的公开类。");
                }

                if (Activator.CreateInstance(providerType) is IModConfigProvider provider)
                {
                    return (true, provider, "");
                }
                return (false, null, $"无法实例化配置界面提供者: {providerType.FullName}");
            }
            catch (Exception ex)
            {
                return (false, null, $"加载模组配置 UI 失败: {ex.Message}");
            }
        }

        // Tier 1: Declarative JSON Schema auto-rendered form
        if (mod.Manifest.ConfigSchema is { Count: > 0 })
        {
            return (true, new SchemaConfigProvider(mod.Manifest), "");
        }

        return (false, null, "该模组未声明自定义配置 UI 或 config_schema。");
    }

    private void EvictUiAssembliesUnder(string modDir)
    {
        string prefix = Path.GetFullPath(modDir);
        if (!prefix.EndsWith(Path.DirectorySeparatorChar))
        {
            prefix += Path.DirectorySeparatorChar;
        }
        var staleKeys = _loadedUiAssemblies.Keys
            .Where(k => k.StartsWith(prefix, StringComparison.OrdinalIgnoreCase))
            .ToList();
        foreach (string key in staleKeys)
        {
            if (_loadedUiAssemblies.Remove(key, out var cached))
            {
                cached.Context.Unload();
            }
        }
    }
}
