using System.Windows;

namespace FrostCompose.ModUI.Contracts;

public sealed class ModConfigContext
{
    public required string ModId { get; init; }
    public required string ModName { get; init; }
    /// <summary>Read-only installed payload root (mods/&lt;id&gt;/). Never write to this tree.</summary>
    public required string ModDirectory { get; init; }
    public required string GameDirectory { get; init; }
    public required string RepoRoot { get; init; }

    /// <summary>Writable per-mod state root (%LOCALAPPDATA%/FrostCompose/moddata/&lt;id&gt;/).</summary>
    public string ModDataDirectory { get; init; } = "";
    /// <summary>Writable persistent config directory (.../moddata/&lt;id&gt;/config/).</summary>
    public string ConfigDirectory { get; init; } = "";
    /// <summary>Writable user override file path (.../moddata/&lt;id&gt;/config/config.json).</summary>
    public string OverrideConfigPath { get; init; } = "";
    /// <summary>Read-only default configuration file inside mods/&lt;id&gt;/ (empty if none).</summary>
    public string DefaultConfigPath { get; init; } = "";
    /// <summary>Writable per-mod logs directory (.../moddata/&lt;id&gt;/logs/).</summary>
    public string LogsDirectory { get; init; } = "";
    /// <summary>Writable per-mod cache directory (.../moddata/&lt;id&gt;/cache/).</summary>
    public string CacheDirectory { get; init; } = "";
    /// <summary>Shared external asset store (%LOCALAPPDATA%/FrostCompose/shared_assets/).</summary>
    public string SharedAssetsDirectory { get; init; } = "";

    public Func<bool> IsRuntimeConnected { get; init; } = () => false;
    public Func<string, object?, Task<(bool Ok, string RawJson, string Error)>> SendIpcAsync { get; init; }
        = (_, _) => Task.FromResult((false, "", "IPC unavailable"));
    public Action<string, string> Log { get; init; } = (_, _) => { };

    /// <summary>
    /// Invokes a mod-scoped Named Pipe JSON-RPC handler registered via FcHostApi::register_ipc_handler
    /// (automatically routed to "mod:&lt;mod_id&gt;.&lt;methodName&gt;").
    /// </summary>
    public Task<(bool Ok, string RawJson, string Error)> InvokeModIpcAsync(string methodName, object? parameters = null)
    {
        if (string.IsNullOrWhiteSpace(methodName))
        {
            return Task.FromResult((false, "", "methodName cannot be empty"));
        }
        string fullMethod = $"mod:{ModId.Trim().ToLowerInvariant()}.{methodName.Trim()}";
        return SendIpcAsync(fullMethod, parameters);
    }

    /// <summary>
    /// Notifies a connected runtime to recompute and publish the updated GameplayConfigHash snapshot.
    /// </summary>
    public Task<(bool Ok, string RawJson, string Error)> RefreshConfigSnapshotAsync()
    {
        if (!IsRuntimeConnected())
        {
            return Task.FromResult((false, "", "Runtime not connected"));
        }
        return SendIpcAsync("refresh_mod_config_snapshot", new { mod_id = ModId });
    }
}

public sealed record ModConfigSaveResult(bool Ok, string Message);

/// <summary>
/// Tier-2 custom WPF configuration UI contract implemented by mods that need bespoke interactive editors
/// (e.g. linked sliders, weapon matrices, preset compilers) embedded inside Frost Compose's Mod Config window.
/// </summary>
public interface IModConfigProvider
{
    string DisplayTitle { get; }
    FrameworkElement CreateView(ModConfigContext context);
    Task<ModConfigSaveResult> SaveAsync();
    void ResetDefaults();
}
