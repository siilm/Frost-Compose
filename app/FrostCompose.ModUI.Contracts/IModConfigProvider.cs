using System.Windows;

namespace FrostCompose.ModUI.Contracts;

public sealed class ModConfigContext
{
    public required string ModId { get; init; }
    public required string ModName { get; init; }
    public required string ModDirectory { get; init; }
    public required string GameDirectory { get; init; }
    public required string RepoRoot { get; init; }
    public Func<bool> IsRuntimeConnected { get; init; } = () => false;
    public Func<string, object?, Task<(bool Ok, string RawJson, string Error)>> SendIpcAsync { get; init; }
        = (_, _) => Task.FromResult((false, "", "IPC unavailable"));
    public Action<string, string> Log { get; init; } = (_, _) => { };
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
