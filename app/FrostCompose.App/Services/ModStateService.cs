using System.Globalization;
using System.IO;
using System.Security.Cryptography;
using System.Text;
using System.Text.Json;
using System.Text.Json.Nodes;
using System.Text.RegularExpressions;

namespace FrostCompose.App.Services;

public enum ModDataKind
{
    Root = 0,
    Config = 1,
    Logs = 2,
    Cache = 3,
    Workspace = 4
}

public enum ConfigSaveStatus
{
    Ok = 0,
    InvalidArg = 1,
    Conflict = 2,
    IoError = 3,
    ParseError = 4
}

public sealed class LoadedModConfigState
{
    public bool Ok { get; set; }
    public bool HasDefaults { get; set; }
    public bool HasOverride { get; set; }
    public ulong Revision { get; set; }
    public string OverrideSha256 { get; set; } = "";
    public string EffectiveJson { get; set; } = "{}";
    public string OverrideJson { get; set; } = "{}";
    public string Error { get; set; } = "";
}

public sealed class ModConfigSaveOutcome
{
    public ConfigSaveStatus Status { get; set; } = ConfigSaveStatus.IoError;
    public ulong Revision { get; set; }
    public string OverrideSha256 { get; set; } = "";
    public string Error { get; set; } = "";
}

/// <summary>
/// Externalized writable per-mod state manager (&lt;launcher&gt;/mods-data/&lt;id&gt;/).
/// Mirrors runtime/core/mod_state.cpp verbatim for canonical JSON merging, GameplayConfigHash,
/// atomic replacement, concurrent revision conflict detection, and read-only payload protection.
/// </summary>
public static class ModStateService
{
    private static readonly Regex TokenRegex = new(@"\A[A-Za-z0-9][A-Za-z0-9._-]{0,95}\z", RegexOptions.Compiled);
    private static readonly Regex DosReservedRegex = new(@"\A(CON|PRN|AUX|NUL|COM[0-9]|LPT[0-9])\z", RegexOptions.IgnoreCase | RegexOptions.Compiled);

    public static string DefaultModDataRoot =>
        DefaultModDataRootFor(LauncherService.DiscoverRepoRoot(AppContext.BaseDirectory));

    public static string DefaultModDataRootFor(string installRoot) =>
        Path.Combine(Path.TrimEndingDirectorySeparator(Path.GetFullPath(installRoot)), "mods-data");

    public static string FcStateDir(string modDataRoot) =>
        Path.Combine(modDataRoot, "@fc");

    public static string DefaultVerificationCacheRoot(string modDataRoot) =>
        Path.Combine(FcStateDir(modDataRoot), "asset-verification");

    public static string NormalizePathKey(string? path)
    {
        if (string.IsNullOrWhiteSpace(path)) return "";
        try
        {
            string absolute = Path.GetFullPath(path.Trim());
            string full = Path.GetPathRoot(absolute)!;
            foreach (var part in absolute[full.Length..].Split(Path.DirectorySeparatorChar, StringSplitOptions.RemoveEmptyEntries))
            {
                full = Path.Combine(full, part);
                if (!HasReparsePoint(full)) continue;
                FileSystemInfo entry = Directory.Exists(full) ? new DirectoryInfo(full) : new FileInfo(full);
                full = entry.ResolveLinkTarget(true)?.FullName ?? throw new IOException("无法解析链接");
            }
            // Match the native key byte-for-byte, including non-ASCII path components.
            string norm = string.Concat(full.Replace('\\', '/').Select(c => c is >= 'A' and <= 'Z' ? char.ToLowerInvariant(c) : c));
            while (norm.Length > 1 && norm.EndsWith('/'))
            {
                if (norm.Length == 3 && norm[1] == ':') break;
                norm = norm[..^1];
            }
            return norm;
        }
        catch
        {
            return "";
        }
    }

    public static bool PathsOverlap(string a, string b)
    {
        string ka = NormalizePathKey(a);
        string kb = NormalizePathKey(b);
        if (string.IsNullOrEmpty(ka) || string.IsNullOrEmpty(kb)) return false;
        if (ka == kb) return true;
        static bool IsInside(string parent, string child) =>
            child.Length > parent.Length &&
            child.StartsWith(parent, StringComparison.Ordinal) &&
            (parent.EndsWith('/') || child[parent.Length] == '/');
        return IsInside(ka, kb) || IsInside(kb, ka);
    }

    public static bool ValidateStateDirNotProtected(string candidateDir, IEnumerable<string> protectedDirs, out string error)
    {
        error = "";
        if (string.IsNullOrWhiteSpace(candidateDir))
        {
            error = "state directory is empty";
            return false;
        }
        if (HasLinkedAncestor(candidateDir) || string.IsNullOrEmpty(NormalizePathKey(candidateDir)))
        {
            error = "state directory cannot be a reparse point";
            return false;
        }
        foreach (string prot in protectedDirs)
        {
            if (string.IsNullOrWhiteSpace(prot)) continue;
            if (PathsOverlap(candidateDir, prot))
            {
                error = "state directory overlaps a protected read-only tree";
                return false;
            }
        }
        return true;
    }

    public static bool TryResolveEnabledModsPath(
        string modsDir,
        string modDataRoot,
        string? defaultModsDir,
        out string resolvedPath,
        out string error,
        bool createParent = false)
    {
        resolvedPath = "";
        error = "";
        if (string.IsNullOrWhiteSpace(modDataRoot) || HasLinkedAncestor(modDataRoot))
        {
            error = "base moddata root is invalid or a reparse point";
            return false;
        }
        string modsKey = NormalizePathKey(modsDir);
        if (string.IsNullOrEmpty(modsKey))
        {
            error = "mods directory is empty";
            return false;
        }
        string effDefault = string.IsNullOrWhiteSpace(defaultModsDir)
            ? Path.Combine(Path.GetDirectoryName(Path.TrimEndingDirectorySeparator(Path.GetFullPath(modDataRoot))) ?? modDataRoot, "mods")
            : defaultModsDir;
        string defKey = NormalizePathKey(effDefault);
        bool isDefault = !string.IsNullOrEmpty(defKey) && modsKey == defKey;

        try
        {
            string cur = Path.GetFullPath(modDataRoot);
            if (createParent)
            {
                if (!Directory.Exists(cur)) Directory.CreateDirectory(cur);
                if (HasReparsePoint(cur) || !Directory.Exists(cur))
                {
                    error = "moddata root is not a valid writable directory";
                    return false;
                }
            }
            string fcDir = Path.Combine(cur, "@fc");
            if (HasReparsePoint(fcDir))
            {
                error = "@fc state directory cannot be a reparse point";
                return false;
            }
            if (createParent)
            {
                if (!Directory.Exists(fcDir)) Directory.CreateDirectory(fcDir);
                if (HasReparsePoint(fcDir) || !Directory.Exists(fcDir))
                {
                    error = "@fc state directory is not a valid directory";
                    return false;
                }
            }

            string target;
            if (isDefault)
            {
                target = Path.Combine(fcDir, "enabled_mods.json");
            }
            else
            {
                string selDir = Path.Combine(fcDir, "selections");
                if (HasReparsePoint(selDir))
                {
                    error = "selections directory cannot be a reparse point";
                    return false;
                }
                if (createParent)
                {
                    if (!Directory.Exists(selDir)) Directory.CreateDirectory(selDir);
                    if (HasReparsePoint(selDir) || !Directory.Exists(selDir))
                    {
                        error = "selections directory is not a valid directory";
                        return false;
                    }
                }
                string hash = Convert.ToHexString(SHA256.HashData(Encoding.UTF8.GetBytes(modsKey))).ToLowerInvariant()[..32];
                target = Path.Combine(selDir, $"{hash}.json");
            }

            if (HasReparsePoint(target))
            {
                error = "enabled_mods selection file cannot be a reparse point";
                return false;
            }
            resolvedPath = target;
            return true;
        }
        catch (Exception ex)
        {
            error = $"failed to resolve enabled_mods path: {ex.Message}";
            return false;
        }
    }

    internal static bool HasLinkedAncestor(string path)
    {
        for (string? p = Path.GetFullPath(path); p != null; p = Path.GetDirectoryName(p))
            if (HasReparsePoint(p)) return true;
        return false;
    }

    internal static FileStream AcquireStateLease(string root)
    {
        var path = Path.Combine(FcStateDir(root), "state.lock");
        if (HasLinkedAncestor(path)) throw new IOException("模组数据路径包含链接");
        Directory.CreateDirectory(FcStateDir(root));
        return new FileStream(path, FileMode.OpenOrCreate, FileAccess.Read, FileShare.Read);
    }

    public static bool IsValidToken(string? token)
    {
        if (string.IsNullOrEmpty(token) || token.EndsWith('.') || token.Contains("..", StringComparison.Ordinal))
            return false;
        if (!TokenRegex.IsMatch(token))
            return false;
        string stem = token.Split('.')[0];
        return !DosReservedRegex.IsMatch(stem);
    }

    private static bool HasReparsePoint(string path)
    {
        try
        {
            if (!File.Exists(path) && !Directory.Exists(path)) return false;
            return (File.GetAttributes(path) & FileAttributes.ReparsePoint) != 0;
        }
        catch
        {
            return false;
        }
    }

    public static bool TryResolveModDataDir(
        string modDataRoot,
        string modId,
        ModDataKind kind,
        string instanceId,
        out string resolvedDir,
        out string error,
        bool createIfMissing = true)
    {
        resolvedDir = "";
        error = "";
        string idNorm = (modId ?? "").Trim().ToLowerInvariant();
        if (!IsValidToken(idNorm))
        {
            error = "invalid mod_id for externalized state directory";
            return false;
        }
        if (string.IsNullOrWhiteSpace(modDataRoot) || HasLinkedAncestor(modDataRoot))
        {
            error = "base mod configuration root is invalid or a reparse point";
            return false;
        }

        var parts = new List<string> { idNorm };
        switch (kind)
        {
            case ModDataKind.Root:
            case ModDataKind.Config:
                break;
            case ModDataKind.Logs:
                parts.Add("logs");
                break;
            case ModDataKind.Cache:
                parts.Add("cache");
                break;
            case ModDataKind.Workspace:
                string inst = (instanceId ?? "").Trim();
                if (!IsValidToken(inst))
                {
                    error = "invalid instance_id for mod workspace directory";
                    return false;
                }
                parts.Add("workspaces");
                parts.Add(inst);
                break;
            default:
                error = "unknown ModDataKind";
                return false;
        }

        try
        {
            string cur = Path.GetFullPath(modDataRoot);
            if (createIfMissing)
            {
                if (!Directory.Exists(cur)) Directory.CreateDirectory(cur);
                if (HasReparsePoint(cur) || !Directory.Exists(cur))
                {
                    error = "mod configuration root is not a valid writable directory";
                    return false;
                }
            }
            foreach (string seg in parts)
            {
                cur = Path.Combine(cur, seg);
                if (HasReparsePoint(cur))
                {
                    error = "state path segment cannot be a reparse point";
                    return false;
                }
                if (createIfMissing)
                {
                    if (!Directory.Exists(cur)) Directory.CreateDirectory(cur);
                    if (HasReparsePoint(cur) || !Directory.Exists(cur))
                    {
                        error = "mod state path segment is not a valid directory";
                        return false;
                    }
                }
            }
            resolvedDir = cur;
            return true;
        }
        catch (Exception ex)
        {
            error = $"failed to resolve or create mod state directory: {ex.Message}";
            return false;
        }
    }

    public static string ResolveReadOnlyDefaultConfigPath(string modDirectory, string? configFile)
    {
        if (string.IsNullOrWhiteSpace(modDirectory) || !Directory.Exists(modDirectory)) return "";
        string root = Path.GetFullPath(modDirectory);
        string rootWithSep = root.EndsWith(Path.DirectorySeparatorChar) ? root : root + Path.DirectorySeparatorChar;

        string Check(string? relRaw)
        {
            string rel = (relRaw ?? "").Trim();
            if (string.IsNullOrEmpty(rel)) return "";
            string full = Path.GetFullPath(Path.Combine(root, rel));
            if (!full.StartsWith(rootWithSep, StringComparison.OrdinalIgnoreCase)) return "";
            if (HasReparsePoint(full) || !File.Exists(full)) return "";
            return full;
        }

        if (!string.IsNullOrWhiteSpace(configFile)) return Check(configFile);
        return Check("defaults/config.json");
    }

    public static bool IsNonSyncConfigKey(string key)
    {
        string k = (key ?? "").Trim().ToLowerInvariant();
        if (string.IsNullOrEmpty(k)) return true;
        if (k is "player_name" or "log_level" or "log_path" or "last_join_host" or "last_join_port"
            or "ui_theme" or "online_players" or "player_count" or "_meta" or "_revision")
            return true;
        if (k.StartsWith("window_", StringComparison.Ordinal) ||
            k.StartsWith("local_", StringComparison.Ordinal) ||
            k.StartsWith("ui_", StringComparison.Ordinal))
            return true;
        if (k.EndsWith("_path", StringComparison.Ordinal) ||
            k.EndsWith("_dir", StringComparison.Ordinal) ||
            k.EndsWith("_log", StringComparison.Ordinal))
            return true;
        return false;
    }

    private static JsonObject ParseObjectOrEmpty(string? text)
    {
        if (string.IsNullOrWhiteSpace(text)) return new JsonObject();
        string cleaned = text.Trim();
        if (cleaned.Length > 0 && cleaned[0] == '\uFEFF') cleaned = cleaned[1..];
        if (string.IsNullOrWhiteSpace(cleaned)) return new JsonObject();

        using var doc = JsonDocument.Parse(cleaned, new JsonDocumentOptions { MaxDepth = 32 });
        if (doc.RootElement.ValueKind != JsonValueKind.Object)
            throw new InvalidDataException("config root must be a JSON object");
        return CloneAsNode(doc.RootElement) as JsonObject ?? new JsonObject();
    }

    private static JsonNode? CloneAsNode(JsonElement el) => el.ValueKind switch
    {
        JsonValueKind.Null or JsonValueKind.Undefined => null,
        JsonValueKind.True => JsonValue.Create(true),
        JsonValueKind.False => JsonValue.Create(false),
        JsonValueKind.String => JsonValue.Create(el.GetString()),
        JsonValueKind.Number => el.TryGetInt64(out long iv) ? JsonValue.Create(iv) : CanonicalNumberNode(el.GetDouble()),
        JsonValueKind.Array => new JsonArray(el.EnumerateArray().Select(CloneAsNode).ToArray()),
        JsonValueKind.Object => BuildObjectNode(el),
        _ => null
    };

    private static JsonNode CanonicalNumberNode(double dv)
    {
        if (!double.IsFinite(dv)) throw new InvalidDataException("non-finite JSON number");
        if (dv == 0.0) return JsonValue.Create(0L);
        double tr = Math.Truncate(dv);
        if (tr == dv && dv is >= -9007199254740991.0 and <= 9007199254740991.0)
            return JsonValue.Create((long)dv);
        return JsonValue.Create(dv);
    }

    private static JsonObject BuildObjectNode(JsonElement objEl)
    {
        var obj = new JsonObject();
        foreach (var prop in objEl.EnumerateObject())
        {
            obj[prop.Name] = CloneAsNode(prop.Value);
        }
        return obj;
    }

    private static void MergeObjectsInPlace(JsonObject target, JsonObject over)
    {
        foreach (var kv in over)
        {
            if (kv.Value is JsonObject overChild && target[kv.Key] is JsonObject baseChild)
            {
                MergeObjectsInPlace(baseChild, overChild);
            }
            else
            {
                target[kv.Key] = kv.Value?.DeepClone();
            }
        }
    }

    private static void WriteEscapedString(StringBuilder sb, string s)
    {
        sb.Append('"');
        foreach (char c in s)
        {
            switch (c)
            {
                case '"': sb.Append("\\\""); break;
                case '\\': sb.Append("\\\\"); break;
                case '\b': sb.Append("\\b"); break;
                case '\f': sb.Append("\\f"); break;
                case '\n': sb.Append("\\n"); break;
                case '\r': sb.Append("\\r"); break;
                case '\t': sb.Append("\\t"); break;
                default:
                    if (c < 0x20)
                    {
                        sb.Append($"\\u{(int)c:x4}");
                    }
                    else
                    {
                        sb.Append(c);
                    }
                    break;
            }
        }
        sb.Append('"');
    }

    internal static readonly IComparer<string> Utf8Order = Comparer<string>.Create((a, b) =>
        Encoding.UTF8.GetBytes(a).AsSpan().SequenceCompareTo(Encoding.UTF8.GetBytes(b)));

    private static void SerializeCanonical(JsonNode? node, StringBuilder sb)
    {
        if (node is null)
        {
            sb.Append("null");
            return;
        }
        if (node is JsonValue jv)
        {
            if (jv.TryGetValue<bool>(out bool b))
            {
                sb.Append(b ? "true" : "false");
                return;
            }
            if (jv.TryGetValue<long>(out long iv))
            {
                sb.Append(iv.ToString(CultureInfo.InvariantCulture));
                return;
            }
            if (jv.TryGetValue<int>(out int i32))
            {
                sb.Append(i32.ToString(CultureInfo.InvariantCulture));
                return;
            }
            if (jv.TryGetValue<double>(out double dv))
            {
                if (dv == 0.0)
                {
                    sb.Append('0');
                    return;
                }
                double tr = Math.Truncate(dv);
                if (tr == dv && dv is >= -9007199254740991.0 and <= 9007199254740991.0)
                {
                    sb.Append(((long)dv).ToString(CultureInfo.InvariantCulture));
                }
                else
                {
                    sb.Append(dv.ToString("g17", CultureInfo.InvariantCulture));
                }
                return;
            }
            if (jv.TryGetValue<string>(out string? s))
            {
                WriteEscapedString(sb, s ?? "");
                return;
            }
            sb.Append(jv.ToJsonString());
            return;
        }
        if (node is JsonArray arr)
        {
            sb.Append('[');
            for (int i = 0; i < arr.Count; i++)
            {
                if (i > 0) sb.Append(',');
                SerializeCanonical(arr[i], sb);
            }
            sb.Append(']');
            return;
        }
        if (node is JsonObject obj)
        {
            sb.Append('{');
            bool first = true;
            foreach (var kv in obj.OrderBy(p => p.Key, Utf8Order))
            {
                if (!first) sb.Append(',');
                first = false;
                WriteEscapedString(sb, kv.Key);
                sb.Append(':');
                SerializeCanonical(kv.Value, sb);
            }
            sb.Append('}');
        }
    }

    public static bool TryMergeConfigJson(string? defaultJson, string? overrideJson, out string mergedJson, out string error)
    {
        mergedJson = "{}";
        error = "";
        try
        {
            JsonObject baseObj = ParseObjectOrEmpty(defaultJson);
            JsonObject overObj = ParseObjectOrEmpty(overrideJson);
            MergeObjectsInPlace(baseObj, overObj);
            var sb = new StringBuilder();
            SerializeCanonical(baseObj, sb);
            mergedJson = sb.ToString();
            return true;
        }
        catch (Exception ex)
        {
            error = ex.Message;
            return false;
        }
    }

    public static bool TryCanonicalizeSyncConfigJson(
        string? effectiveJson,
        IReadOnlyList<string>? syncFields,
        out string canonicalJson,
        out string error)
    {
        canonicalJson = "{}";
        error = "";
        try
        {
            JsonObject root = ParseObjectOrEmpty(effectiveJson);
            var filtered = new JsonObject();
            if (syncFields is { Count: > 0 })
            {
                foreach (string rawKey in syncFields)
                {
                    string k = (rawKey ?? "").Trim();
                    if (string.IsNullOrEmpty(k)) continue;
                    if (root.TryGetPropertyValue(k, out JsonNode? val))
                    {
                        filtered[k] = val?.DeepClone();
                    }
                }
            }
            else
            {
                foreach (var kv in root)
                {
                    if (!IsNonSyncConfigKey(kv.Key))
                    {
                        filtered[kv.Key] = kv.Value?.DeepClone();
                    }
                }
            }
            var sb = new StringBuilder();
            SerializeCanonical(filtered, sb);
            canonicalJson = sb.ToString();
            return true;
        }
        catch (Exception ex)
        {
            error = ex.Message;
            return false;
        }
    }

    private static (ulong Revision, string ContentSha256) ReadMetaOrDefault(string configDir, string fallbackSha)
    {
        string metaPath = Path.Combine(configDir, "config.meta.json");
        if (HasReparsePoint(metaPath) || !File.Exists(metaPath)) return (0, fallbackSha);
        try
        {
            using var doc = JsonDocument.Parse(File.ReadAllText(metaPath, Encoding.UTF8));
            ulong rev = doc.RootElement.TryGetProperty("revision", out var rp) && rp.TryGetUInt64(out ulong v) ? v : 0;
            string sha = doc.RootElement.TryGetProperty("content_sha256", out var sp) && sp.ValueKind == JsonValueKind.String
                ? (sp.GetString() ?? fallbackSha).ToLowerInvariant()
                : fallbackSha;
            return (rev, sha);
        }
        catch
        {
            return (0, fallbackSha);
        }
    }

    private const int ConfigLimit = 4 * 1024 * 1024;
    private static string ReadConfig(string path)
    {
        if (HasReparsePoint(path) || new FileInfo(path).Length > ConfigLimit)
            throw new IOException("Invalid config or exceeds 4 MiB");
        return new UTF8Encoding(false, true).GetString(File.ReadAllBytes(path));
    }

    private static string Sha256Utf8Hex(string text)
    {
        byte[] bytes = Encoding.UTF8.GetBytes(text);
        return Convert.ToHexString(SHA256.HashData(bytes)).ToLowerInvariant();
    }

    public static LoadedModConfigState LoadConfigState(
        string modDirectory,
        string modDataRoot,
        string modId,
        string? configFile)
    {
        var state = new LoadedModConfigState();
        string defaultRaw = "";
        string defPath = ResolveReadOnlyDefaultConfigPath(modDirectory, configFile);
        if (string.IsNullOrEmpty(defPath) && !string.IsNullOrWhiteSpace(configFile))
        {
            state.Error = "Declared default config unavailable";
            return state;
        }
        if (!string.IsNullOrEmpty(defPath))
        {
            try
            {
                defaultRaw = ReadConfig(defPath);
                state.HasDefaults = true;
            }
            catch (Exception ex)
            {
                state.Error = $"failed reading read-only default config: {ex.Message}";
                return state;
            }
        }

        if (!TryResolveModDataDir(modDataRoot, modId, ModDataKind.Config, "", out string cfgDir, out string dirErr, createIfMissing: false))
        {
            state.Error = dirErr;
            return state;
        }

        string overrideRaw = "";
        string overridePath = Path.Combine(cfgDir, "config.json");
        if (File.Exists(overridePath) || Directory.Exists(overridePath))
        {
            try
            {
                overrideRaw = ReadConfig(overridePath);
                state.HasOverride = true;
            }
            catch (Exception ex)
            {
                state.Error = $"failed reading user override config: {ex.Message}";
                return state;
            }
        }

        string curSha = Sha256Utf8Hex(overrideRaw);
        var meta = ReadMetaOrDefault(cfgDir, curSha);
        state.Revision = meta.Revision;
        state.OverrideSha256 = curSha;

        try
        {
            JsonObject overObj = ParseObjectOrEmpty(overrideRaw);
            var sbOver = new StringBuilder();
            SerializeCanonical(overObj, sbOver);
            state.OverrideJson = sbOver.ToString();
        }
        catch (Exception ex)
        {
            state.Error = ex.Message;
            return state;
        }

        if (!TryMergeConfigJson(defaultRaw, overrideRaw, out string merged, out string mergeErr))
        {
            state.Error = mergeErr;
            return state;
        }

        state.EffectiveJson = merged;
        state.Ok = true;
        return state;
    }

    public static bool TryComputeEffectiveGameplayConfigHash(
        string modDirectory,
        string modDataRoot,
        string modId,
        string? configFile,
        IReadOnlyList<string>? syncFields,
        out bool hasConfig,
        out string sha256Hex,
        out string error)
    {
        hasConfig = false;
        sha256Hex = "";
        error = "";

        var loaded = LoadConfigState(modDirectory, modDataRoot, modId, configFile);
        if (!loaded.Ok)
        {
            error = loaded.Error;
            return false;
        }
        if (!loaded.HasDefaults && !loaded.HasOverride && (syncFields is null || syncFields.Count == 0))
        {
            return true;
        }

        if (!TryCanonicalizeSyncConfigJson(loaded.EffectiveJson, syncFields, out string canonical, out error))
        {
            return false;
        }

        sha256Hex = Sha256Utf8Hex(canonical);
        hasConfig = true;
        return true;
    }

    private static long _tmpSeq;

    private static void WriteFileAtomic(string targetPath, string contentUtf8)
    {
        string dir = Path.GetDirectoryName(targetPath) ?? throw new IOException("missing parent directory");
        if (HasReparsePoint(dir) || HasReparsePoint(targetPath))
            throw new IOException("refusing to write through reparse point");

        long seq = Interlocked.Increment(ref _tmpSeq);
        string tmpPath = Path.Combine(
            dir,
            $"{Path.GetFileName(targetPath)}.tmp.{Environment.ProcessId}.{Environment.CurrentManagedThreadId}.{seq}");
        try
        {
            byte[] bytes = Encoding.UTF8.GetBytes(contentUtf8);
            using (var fs = new FileStream(tmpPath, FileMode.Create, FileAccess.Write, FileShare.None, 65536, FileOptions.WriteThrough))
            {
                fs.Write(bytes, 0, bytes.Length);
                fs.Flush(flushToDisk: true);
            }
            File.Move(tmpPath, targetPath, overwrite: true);
        }
        catch
        {
            try { if (File.Exists(tmpPath)) File.Delete(tmpPath); } catch { }
            throw;
        }
    }

    public static ModConfigSaveOutcome SaveConfigOverrideAtomic(
        string modDataRoot,
        string modId,
        string overrideJson,
        ulong expectedRevision,
        string? expectedOverrideSha256 = null)
    {
        var outcome = new ModConfigSaveOutcome();
        string canonicalOverride;
        try
        {
            JsonObject parsed = ParseObjectOrEmpty(overrideJson);
            var sb = new StringBuilder();
            SerializeCanonical(parsed, sb);
            canonicalOverride = sb.ToString();
        }
        catch (Exception ex)
        {
            outcome.Status = ConfigSaveStatus.ParseError;
            outcome.Error = ex.Message;
            return outcome;
        }

        if (!TryResolveModDataDir(modDataRoot, modId, ModDataKind.Config, "", out string cfgDir, out string dirErr, createIfMissing: true))
        {
            outcome.Status = ConfigSaveStatus.IoError;
            outcome.Error = dirErr;
            return outcome;
        }

        string lockPath = Path.Combine(cfgDir, "config.lock");
        FileStream? lockStream = null;
        try
        {
            using var stateLease = AcquireStateLease(modDataRoot);
            if (HasReparsePoint(lockPath)) throw new IOException("配置锁文件无效");
            long deadline = Environment.TickCount64 + 2000;
            while (true)
            {
                try
                {
                    lockStream = new FileStream(lockPath, FileMode.Create, FileAccess.ReadWrite, FileShare.None, 4096, FileOptions.DeleteOnClose);
                    break;
                }
                catch (IOException) when (Environment.TickCount64 < deadline)
                {
                    Thread.Sleep(15);
                }
            }

            string cfgFile = Path.Combine(cfgDir, "config.json");
            bool existed = File.Exists(cfgFile);
            string existingRaw = existed ? ReadConfig(cfgFile) : "";
            if (Encoding.UTF8.GetByteCount(canonicalOverride) > ConfigLimit) throw new IOException("配置超过 4 MiB");
            string curSha = Sha256Utf8Hex(existingRaw);
            var meta = ReadMetaOrDefault(cfgDir, curSha);

            if (meta.Revision != expectedRevision)
            {
                outcome.Status = ConfigSaveStatus.Conflict;
                outcome.Revision = meta.Revision;
                outcome.OverrideSha256 = curSha;
                outcome.Error = $"检测到多实例并发配置修改冲突（期望版本 {expectedRevision}，磁盘当前版本 {meta.Revision}），已中止写入以避免覆盖。";
                return outcome;
            }
            if (!string.IsNullOrWhiteSpace(expectedOverrideSha256) &&
                !string.Equals(expectedOverrideSha256.Trim(), curSha, StringComparison.OrdinalIgnoreCase))
            {
                outcome.Status = ConfigSaveStatus.Conflict;
                outcome.Revision = meta.Revision;
                outcome.OverrideSha256 = curSha;
                outcome.Error = "检测到配置文件内容已被其他实例修改，已中止写入以避免覆盖。";
                return outcome;
            }

            WriteFileAtomic(cfgFile, canonicalOverride);
            string newSha = Sha256Utf8Hex(canonicalOverride);
            ulong nextRev = meta.Revision + 1;
            string metaJson = $"{{\"revision\":{nextRev},\"content_sha256\":\"{newSha}\"}}\n";
            try { WriteFileAtomic(Path.Combine(cfgDir, "config.meta.json"), metaJson); }
            catch
            {
                if (existed) WriteFileAtomic(cfgFile, existingRaw);
                else File.Delete(cfgFile);
                throw;
            }

            outcome.Status = ConfigSaveStatus.Ok;
            outcome.Revision = nextRev;
            outcome.OverrideSha256 = newSha;
            return outcome;
        }
        catch (Exception ex)
        {
            outcome.Status = ConfigSaveStatus.IoError;
            outcome.Error = $"无法写入外置配置目录（不会回退写入只读载荷或游戏目录）：{ex.Message}";
            return outcome;
        }
        finally
        {
            lockStream?.Dispose();
        }
    }
}
