using System.IO;
using System.Text.Json;

namespace FrostCompose.App.Services;

// All maintenance goes through the packaged CLI. There is one transaction, one lock and one recovery policy.
public sealed class StateMigrationService(LauncherService launcher, string modsDir, string sharedAssetsDir)
{
    public Task<JsonElement> InspectLegacyState() => Run("inspect");
    public Task<JsonElement> MigrateLegacyState(bool importAssets = false) =>
        importAssets ? Run("migrate", "--import-assets") : Run("migrate");
    public Task<JsonElement> BackupUserState(string destination) => Run("backup", "--out", destination);
    public Task<JsonElement> ResetModUserState(string id) =>
        ModStateService.IsValidToken(id) ? Run("reset", id) : throw new ArgumentException("无效模组 ID");

    private async Task<JsonElement> Run(string verb, params string[] extra)
    {
        var result = await launcher.RunLauncherAsync(
            ["state", verb, "--json", "--mods-dir", modsDir, "--shared-assets-dir", sharedAssetsDir, .. extra], default);
        JsonElement data;
        try { data = JsonSerializer.Deserialize<JsonElement>(result.Output); }
        catch (JsonException ex) { throw new IOException(result.Output, ex); }
        if (!result.Ok || !data.GetProperty("ok").GetBoolean())
            throw new IOException(data.GetProperty("error").GetString());
        return data;
    }

    public static string ResolveStore(string root, LauncherSettings settings) =>
        string.IsNullOrWhiteSpace(settings.SharedAssetsDirectory)
            ? ExternalAssetService.DefaultSharedAssetsRootFor(root)
            : Path.GetFullPath(settings.SharedAssetsDirectory, root);

    public static void ValidateRoots(ModRegistryService registry, string store, string game, string datapack)
    {
        if (!ModStateService.ValidateStateDirNotProtected(registry.ModDataRoot,
                [registry.ModsDirectory, store, game, datapack], out var error) ||
            !ModStateService.ValidateStateDirNotProtected(store,
                [registry.ModsDirectory, game, datapack], out error) ||
            !ModStateService.ValidateStateDirNotProtected(registry.ModsDirectory, [game, datapack], out error))
            throw new IOException(error);
    }
}
