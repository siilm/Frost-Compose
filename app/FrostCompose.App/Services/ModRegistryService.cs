using System.IO;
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
    public int LoadOrder { get; set; } = -1;
    public bool HasSemanticConflict { get; set; }
    public string DiagnosticSummary { get; set; } = "";
    public ModManifestDto? Manifest { get; set; }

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
}

internal sealed class ModUiPluginLoadContext : AssemblyLoadContext
{
    private readonly AssemblyDependencyResolver _resolver;

    public ModUiPluginLoadContext(string pluginDllPath)
        : base(name: $"ModUI_{Path.GetFileNameWithoutExtension(pluginDllPath)}", isCollectible: false)
    {
        _resolver = new AssemblyDependencyResolver(pluginDllPath);
    }

    protected override Assembly? Load(AssemblyName assemblyName)
    {
        // Always share the host's contract & WPF framework assemblies for exact type identity
        if (string.Equals(assemblyName.Name, "FrostCompose.ModUI.Contracts", StringComparison.OrdinalIgnoreCase))
        {
            return typeof(IModConfigProvider).Assembly;
        }
        string? path = _resolver.ResolveAssemblyToPath(assemblyName);
        return path is not null ? LoadFromAssemblyPath(path) : null;
    }
}

public sealed class ModRegistryService
{
    private readonly string _repoRoot;
    private readonly string _modsDir;
    private readonly string _enabledFile;
    private readonly Dictionary<string, Assembly> _loadedUiAssemblies = new(StringComparer.OrdinalIgnoreCase);

    private static readonly JsonSerializerOptions JsonOpts = new()
    {
        PropertyNameCaseInsensitive = true,
        WriteIndented = true
    };

    public ModRegistryService(string repoRoot)
    {
        _repoRoot = repoRoot;
        _modsDir = Path.Combine(_repoRoot, "mods");
        _enabledFile = Path.Combine(_modsDir, "enabled_mods.json");
    }

    public string ModsDirectory => _modsDir;

    public HashSet<string> ReadEnabledModIds(out bool fileExists)
    {
        var set = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
        fileExists = File.Exists(_enabledFile);
        if (!fileExists) return set;

        try
        {
            var list = JsonSerializer.Deserialize<List<string>>(File.ReadAllText(_enabledFile), JsonOpts);
            if (list is not null)
            {
                foreach (string id in list)
                {
                    if (!string.IsNullOrWhiteSpace(id)) set.Add(id.Trim());
                }
            }
        }
        catch { /* treat corrupt file as empty */ }
        return set;
    }

    public void SaveEnabledModIds(IEnumerable<string> modIds)
    {
        Directory.CreateDirectory(_modsDir);
        var sorted = modIds
            .Where(s => !string.IsNullOrWhiteSpace(s))
            .Distinct(StringComparer.OrdinalIgnoreCase)
            .OrderBy(s => s, StringComparer.OrdinalIgnoreCase)
            .ToList();
        File.WriteAllText(_enabledFile, JsonSerializer.Serialize(sorted, JsonOpts));
    }

    public List<ModPackageItem> DiscoverAllMods(IReadOnlyCollection<LoadedModDto> runtimeLoadedMods)
        => DiscoverAllModsWithResolution(runtimeLoadedMods, forceLaunch: false).Mods;

    public (List<ModPackageItem> Mods, ModResolutionResult Resolution) DiscoverAllModsWithResolution(
        IReadOnlyCollection<LoadedModDto> runtimeLoadedMods,
        bool forceLaunch = false)
    {
        var result = new List<ModPackageItem>();
        var loadedByName = new Dictionary<string, LoadedModDto>(StringComparer.OrdinalIgnoreCase);
        foreach (var m in runtimeLoadedMods)
        {
            loadedByName[m.Name] = m;
        }

        var enabledSet = ReadEnabledModIds(out bool hasEnabledFile);
        var claimedDllNames = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
        var solverInputs = new List<SolverModInput>();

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
                    if (manifest is null) continue;

                    string id = string.IsNullOrWhiteSpace(manifest.Id) ? Path.GetFileName(dir) : manifest.Id.Trim();
                    manifest.Id = id;
                    if (string.IsNullOrWhiteSpace(manifest.Name)) manifest.Name = id;

                    string dllPath = string.IsNullOrWhiteSpace(manifest.RuntimeDll)
                        ? ""
                        : Path.GetFullPath(Path.Combine(dir, manifest.RuntimeDll));
                    string dllName = string.IsNullOrEmpty(dllPath) ? "" : Path.GetFileName(dllPath);
                    bool isLoaded = !string.IsNullOrEmpty(dllName) && loadedByName.ContainsKey(dllName);
                    if (!string.IsNullOrEmpty(dllName)) claimedDllNames.Add(dllName);

                    bool isEnabled = hasEnabledFile ? enabledSet.Contains(id) : manifest.EnabledByDefault;
                    solverInputs.Add(SolverModInput.FromManifest(manifest, isEnabled));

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
                catch { /* ignore malformed manifest */ }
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

        // 3. Standalone local experimental DLLs under tools/local/local_mods/
        string localDir = Path.Combine(_repoRoot, "tools", "local", "local_mods");
        if (Directory.Exists(localDir))
        {
            foreach (string dll in Directory.EnumerateFiles(localDir, "*.dll", SearchOption.TopDirectoryOnly)
                         .OrderBy(p => p, StringComparer.OrdinalIgnoreCase))
            {
                string name = Path.GetFileName(dll);
                if (claimedDllNames.Contains(name)) continue;
                claimedDllNames.Add(name);
                result.Add(new ModPackageItem
                {
                    Id = Path.GetFileNameWithoutExtension(name),
                    Name = name,
                    Version = "local",
                    ModDirectory = localDir,
                    RuntimeDllPath = dll,
                    RuntimeDllName = name,
                    LoadStage = "runtime",
                    IsManifestPackage = false,
                    IsEnabled = false,
                    IsLoaded = false
                });
            }
        }

        // 4. Generic 4-in-1 ResourceClaim conflict & topological resolution (zero hardcoded mod IDs)
        var resolution = ModConflictSolver.Solve(solverInputs, forceLaunch);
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
            item.LoadOrder = st.LoadOrder;
            item.IsAutoYielded = (st.State == ModLifecycleState.Yielded);
            item.YieldedToModId = st.YieldedTo;
            item.HasSemanticConflict = conflictModIds.Contains(item.Id);
            item.DiagnosticSummary = st.Reason;
        }

        return (result, resolution);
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
                if (!_loadedUiAssemblies.TryGetValue(asmPath, out var asm))
                {
                    var ctx = new ModUiPluginLoadContext(asmPath);
                    asm = ctx.LoadFromAssemblyPath(asmPath);
                    _loadedUiAssemblies[asmPath] = asm;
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
}
