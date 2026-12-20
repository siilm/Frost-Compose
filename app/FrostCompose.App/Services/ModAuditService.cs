using System.Buffers.Binary;
using System.IO;
using System.Security.Cryptography;
using System.Text;
using FrostCompose.ModUI.Contracts;

namespace FrostCompose.App.Services;

public enum ModNetworkTier
{
    VerifiedVisual = 0,
    ServerOnly = 1,
    GameplayShared = 2,
    OpaqueCode = 3
}

public sealed class ModAuditResult
{
    public bool Ok { get; set; } = true;
    public bool Outdated { get; set; }
    public bool AuditViolation { get; set; }
    public ModNetworkTier NetworkTier { get; set; } = ModNetworkTier.GameplayShared;
    public string DiagnosticKind { get; set; } = "";
    public string Reason { get; set; } = "";
}

public sealed class ModFingerprintResult
{
    public bool Ok { get; set; }
    public string PackageSha256Hex { get; set; } = "";
    public bool HasGameplayConfig { get; set; }
    public string GameplayConfigSha256Hex { get; set; } = "";
    public bool HasSharedAssets { get; set; }
    public string SharedAssetsSha256Hex { get; set; } = "";
    public int HashedFileCount { get; set; }
}

/// <summary>
/// Objective payload auditor &amp; deterministic SHA-256 package fingerprinter (schema v4).
/// Mirrors runtime/core/mod_audit.cpp verbatim (SSOT verified by shared vectors).
/// </summary>
public static class ModAuditService
{
    public const int RequiredSchemaVersion = ModManifestDto.RequiredSchemaVersion;

    public static string NetworkTierToString(ModNetworkTier tier) => tier switch
    {
        ModNetworkTier.VerifiedVisual => "verified_visual",
        ModNetworkTier.ServerOnly => "server_only",
        ModNetworkTier.GameplayShared => "gameplay_shared",
        ModNetworkTier.OpaqueCode => "opaque_code",
        _ => "gameplay_shared"
    };

    public static string NetworkTierDisplayLabel(ModNetworkTier tier) => tier switch
    {
        ModNetworkTier.VerifiedVisual => "纯视觉",
        ModNetworkTier.ServerOnly => "仅主机",
        ModNetworkTier.GameplayShared => "双端共享",
        ModNetworkTier.OpaqueCode => "原生代码",
        _ => "双端共享"
    };

    public static bool IsValidNetworkSide(string? side) => (side ?? "").Trim().ToLowerInvariant() switch
    {
        "both" or "client_only" or "server_only" => true,
        _ => false
    };

    public static bool IsValidNetworkScope(string? scope) => (scope ?? "").Trim().ToLowerInvariant() switch
    {
        "visual_only" or "gameplay_shared" or "server_logic" or "client_tool" => true,
        _ => false
    };

    public static bool IsVisualSafeDomain(string? domain)
    {
        string d = (domain ?? "").Trim().ToLowerInvariant();
        if (string.IsNullOrEmpty(d)) return false;
        return d == "asset.material" || d.StartsWith("asset.material.", StringComparison.Ordinal) ||
               d == "asset.texture"  || d.StartsWith("asset.texture.", StringComparison.Ordinal) ||
               d == "asset.mesh"     || d.StartsWith("asset.mesh.", StringComparison.Ordinal) ||
               d == "asset.audio"    || d.StartsWith("asset.audio.", StringComparison.Ordinal) ||
               d == "ui"             || d.StartsWith("ui.", StringComparison.Ordinal) ||
               d == "locale"         || d.StartsWith("locale.", StringComparison.Ordinal);
    }

    public static bool IsVisualSafeCapability(CapabilityClaimDto claim)
    {
        string key = ModConflictSolver.NormalizeResourceKey(claim.Name);
        if (ModConflictSolver.ParseAccessMode(claim.Mode) == ModAccessMode.Observe)
        {
            return true;
        }
        if (key.StartsWith("rule:asset:", StringComparison.Ordinal))
        {
            return true;
        }
        if (key.StartsWith("cap:bf1.asset.visual", StringComparison.Ordinal) ||
            key.StartsWith("cap:bf1.ui.", StringComparison.Ordinal) || key == "cap:bf1.ui" ||
            key.StartsWith("cap:bf1.locale.", StringComparison.Ordinal) || key == "cap:bf1.locale")
        {
            return true;
        }
        return false;
    }

    public static ModAuditResult AuditManifest(SolverModInput mod)
    {
        var result = new ModAuditResult();

        if (mod.SchemaVersion != RequiredSchemaVersion)
        {
            result.Ok = false;
            result.Outdated = true;
            result.NetworkTier = ModNetworkTier.GameplayShared;
            result.DiagnosticKind = "outdated_mod";
            result.Reason = $"mod.json schema_version={mod.SchemaVersion} is unsupported; Frost Compose requires schema_version={RequiredSchemaVersion}";
            return result;
        }

        if (!ModStateService.IsValidToken(mod.Id) || mod.Id.Length > 63 || Encoding.UTF8.GetByteCount(mod.Version) > 31 ||
            mod.LoadStage is not ("early" or "runtime"))
        {
            result.Ok = false;
            result.AuditViolation = true;
            result.DiagnosticKind = "manifest_audit_violation";
            result.Reason = "Invalid mod id, version length or load_stage";
            return result;
        }
        string targetBuild = (mod.TargetHostBuild ?? "").Trim();
        if (!ModStateService.IsValidToken(targetBuild))
        {
            result.Ok = false;
            result.AuditViolation = true;
            result.NetworkTier = ModNetworkTier.GameplayShared;
            result.DiagnosticKind = "manifest_audit_violation";
            result.Reason = "mod.json v4 requires a valid target_host_build (e.g. \"5161504\")";
            return result;
        }

        bool hasCode = !string.IsNullOrWhiteSpace(mod.RuntimeDll);
        if (hasCode)
        {
            bool hasValidProfile = false;
            foreach (string hp in mod.TargetHostProfiles)
            {
                if (ModStateService.IsValidToken((hp ?? "").Trim()))
                {
                    hasValidProfile = true;
                }
                else
                {
                    result.Ok = false;
                    result.AuditViolation = true;
                    result.NetworkTier = ModNetworkTier.OpaqueCode;
                    result.DiagnosticKind = "manifest_audit_violation";
                    result.Reason = "mod.json v4 target_host_profiles contains an invalid profile token";
                    return result;
                }
            }
            if (!hasValidProfile)
            {
                result.Ok = false;
                result.AuditViolation = true;
                result.NetworkTier = ModNetworkTier.OpaqueCode;
                result.DiagnosticKind = "manifest_audit_violation";
                result.Reason = "native mods with runtime_dll must declare non-empty target_host_profiles[]";
                return result;
            }
        }

        if (mod.RuntimeProfiles.Count == 0)
        {
            result.Ok = false;
            result.AuditViolation = true;
            result.NetworkTier = ModNetworkTier.GameplayShared;
            result.DiagnosticKind = "manifest_audit_violation";
            result.Reason = "mod.json v4 runtime_profiles cannot be empty (allowed: standard, server)";
            return result;
        }
        foreach (string rp in mod.RuntimeProfiles)
        {
            if (!ModConflictSolver.IsValidRuntimeProfile(rp))
            {
                result.Ok = false;
                result.AuditViolation = true;
                result.NetworkTier = ModNetworkTier.GameplayShared;
                result.DiagnosticKind = "manifest_audit_violation";
                result.Reason = $"mod.json v4 runtime_profiles contains unsupported profile: {rp}";
                return result;
            }
        }

        string side = (mod.Network?.Side ?? "").Trim().ToLowerInvariant();
        string scope = (mod.Network?.Scope ?? "").Trim().ToLowerInvariant();
        if (mod.Network is null || !IsValidNetworkSide(side) || !IsValidNetworkScope(scope))
        {
            result.Ok = false;
            result.AuditViolation = true;
            result.NetworkTier = ModNetworkTier.GameplayShared;
            result.DiagnosticKind = "manifest_audit_violation";
            result.Reason = "mod.json v4 requires a valid network object (side: both|client_only|server_only, scope: visual_only|gameplay_shared|server_logic|client_tool)";
            return result;
        }

        if (mod.StartupSettings is null || (mod.StartupSettings.Count != 0 &&
            (!hasCode || side != "both" || scope != "gameplay_shared" ||
             mod.StartupSettings is not ["network_slots=70" or "network_slots=256"])))
        {
            result.Ok = false;
            result.AuditViolation = true;
            result.NetworkTier = ModNetworkTier.GameplayShared;
            result.DiagnosticKind = "manifest_audit_violation";
            result.Reason = "Invalid startup_settings or incompatible network declaration";
            return result;
        }

        var seenAssetIds = new HashSet<string>(StringComparer.Ordinal);
        bool hasSharedExternalAsset = false;
        bool hasHostOnlyExternalAsset = false;
        foreach (var ea in mod.ExternalAssets)
        {
            string aid = (ea.AssetId ?? "").Trim().ToLowerInvariant();
            string sha = (ea.Sha256 ?? "").Trim().ToLowerInvariant();
            string reqScope = (ea.RequiredScope ?? "").Trim().ToLowerInvariant();
            string syncPol = (ea.SyncPolicy ?? "").Trim().ToLowerInvariant();
            string hostB = (ea.TargetHostBuild ?? "").Trim();

            if (!ModStateService.IsValidToken(aid) || !seenAssetIds.Add(aid))
            {
                result.Ok = false;
                result.AuditViolation = true;
                result.DiagnosticKind = "manifest_audit_violation";
                result.Reason = "external_assets contains invalid or duplicate asset_id";
                return result;
            }
            if (!ExternalAssetService.IsValidSemver(ea.Version) || ea.Size == 0 ||
                !ExternalAssetService.IsValidSha256Hex(sha) ||
                !ModStateService.IsValidToken(hostB) ||
                !ExternalAssetService.IsValidRequiredScope(reqScope) ||
                !ExternalAssetService.IsValidSyncPolicy(syncPol) || (syncPol == "shared" && reqScope != "both"))
            {
                result.Ok = false;
                result.AuditViolation = true;
                result.DiagnosticKind = "manifest_audit_violation";
                result.Reason = $"external_assets[{aid}] has invalid version, 64-bit size, sha256, host build, required_scope, or sync_policy";
                return result;
            }
            if (syncPol == "host_only")
            {
                if (reqScope != "server_only" || string.IsNullOrWhiteSpace(ea.HostOnlyJustification))
                {
                    result.Ok = false;
                    result.AuditViolation = true;
                    result.DiagnosticKind = "manifest_audit_violation";
                    result.Reason = $"external_assets[{aid}] with sync_policy=host_only requires required_scope=server_only and non-empty host_only_justification";
                    return result;
                }
                hasHostOnlyExternalAsset = true;
            }
            else if (syncPol == "shared")
            {
                hasSharedExternalAsset = true;
            }
        }

        bool hasWorldRule = false;
        bool hasNonVisualDomain = false;
        bool hasGameplayCap = false;
        bool hasMissingAssetDomain = false;

        foreach (var cap in mod.Capabilities)
        {
            string key = ModConflictSolver.NormalizeResourceKey(cap.Name);
            if (key.StartsWith("rule:world:", StringComparison.Ordinal))
            {
                hasWorldRule = true;
            }
            if (!IsVisualSafeCapability(cap))
            {
                hasGameplayCap = true;
            }
        }

        foreach (var asset in mod.Assets)
        {
            string dom = (asset.Domain ?? "").Trim().ToLowerInvariant();
            if (string.IsNullOrEmpty(dom))
            {
                hasMissingAssetDomain = true;
                hasNonVisualDomain = true;
            }
            else if (!IsVisualSafeDomain(dom))
            {
                hasNonVisualDomain = true;
                if (dom.StartsWith("world.", StringComparison.Ordinal))
                {
                    hasWorldRule = true;
                }
            }
        }

        if (hasMissingAssetDomain)
        {
            result.Ok = false;
            result.AuditViolation = true;
            result.NetworkTier = ModNetworkTier.GameplayShared;
            result.DiagnosticKind = "manifest_audit_violation";
            result.Reason = "mod.json v4 requires explicit assets[].domain (e.g. asset.material.1p, ui.locale, gameplay.data)";
            return result;
        }

        if (scope == "visual_only")
        {
            if (hasCode)
            {
                result.Ok = false;
                result.AuditViolation = true;
                result.NetworkTier = ModNetworkTier.OpaqueCode;
                result.DiagnosticKind = "manifest_audit_violation";
                result.Reason = "declared network.scope=visual_only but mod contains native runtime_dll";
                return result;
            }
            if (hasWorldRule || hasNonVisualDomain || hasGameplayCap ||
                hasSharedExternalAsset || hasHostOnlyExternalAsset)
            {
                result.Ok = false;
                result.AuditViolation = true;
                result.NetworkTier = ModNetworkTier.GameplayShared;
                result.DiagnosticKind = "manifest_audit_violation";
                result.Reason = "declared network.scope=visual_only but payload touches world/physics/gameplay domain, capability, or synced external asset";
                return result;
            }
            if (side == "server_only")
            {
                result.Ok = false;
                result.AuditViolation = true;
                result.NetworkTier = ModNetworkTier.ServerOnly;
                result.DiagnosticKind = "manifest_audit_violation";
                result.Reason = "network.scope=visual_only cannot be combined with network.side=server_only";
                return result;
            }
            result.Ok = true;
            result.NetworkTier = ModNetworkTier.VerifiedVisual;
            return result;
        }

        if (side == "server_only")
        {
            if (hasWorldRule || hasNonVisualDomain || hasSharedExternalAsset)
            {
                result.Ok = false;
                result.AuditViolation = true;
                result.NetworkTier = ModNetworkTier.GameplayShared;
                result.DiagnosticKind = "manifest_audit_violation";
                result.Reason = "declared network.side=server_only but payload includes world/asset overlays or shared external assets requiring client sync";
                return result;
            }
            result.Ok = true;
            result.NetworkTier = ModNetworkTier.ServerOnly;
            return result;
        }

        if (scope == "client_tool")
        {
            if (hasWorldRule || hasNonVisualDomain || hasSharedExternalAsset || hasHostOnlyExternalAsset)
            {
                result.Ok = false;
                result.AuditViolation = true;
                result.NetworkTier = ModNetworkTier.GameplayShared;
                result.DiagnosticKind = "manifest_audit_violation";
                result.Reason = "declared network.scope=client_tool but payload touches world/gameplay assets";
                return result;
            }
            result.Ok = true;
            result.NetworkTier = hasCode ? ModNetworkTier.OpaqueCode : ModNetworkTier.VerifiedVisual;
            return result;
        }

        result.Ok = true;
        if (scope == "server_logic" && side == "server_only")
        {
            result.NetworkTier = ModNetworkTier.ServerOnly;
        }
        else if (scope == "gameplay_shared" || hasWorldRule || hasNonVisualDomain ||
                 hasGameplayCap || hasSharedExternalAsset)
        {
            result.NetworkTier = ModNetworkTier.GameplayShared;
        }
        else if (hasCode)
        {
            result.NetworkTier = ModNetworkTier.OpaqueCode;
        }
        else
        {
            result.NetworkTier = ModNetworkTier.GameplayShared;
        }
        return result;
    }

    public static ModFingerprintResult ComputeModFingerprint(
        string modDirectory,
        ModManifestDto manifest,
        string? modDataRoot = null)
    {
        var result = new ModFingerprintResult();
        if (string.IsNullOrWhiteSpace(modDirectory) || !Directory.Exists(modDirectory))
        {
            return result;
        }

        string root = Path.GetFullPath(modDirectory);
        string rootWithSep = root.EndsWith(Path.DirectorySeparatorChar) ? root : root + Path.DirectorySeparatorChar;
        var files = new SortedDictionary<string, string>(ModStateService.Utf8Order);

        bool complete = true;
        void TryAddFile(string candidatePath)
        {
            if (string.IsNullOrWhiteSpace(candidatePath)) return;
            string full = Path.GetFullPath(candidatePath);
            if (!full.StartsWith(rootWithSep, StringComparison.OrdinalIgnoreCase) || !File.Exists(full))
            {
                complete = false;
                return;
            }
            string rel = new string(Path.GetRelativePath(root, full).Replace('\\', '/').Select(c => char.IsAsciiLetterUpper(c) ? char.ToLowerInvariant(c) : c).ToArray());
            while (rel.StartsWith("./", StringComparison.Ordinal)) rel = rel[2..];
            if (string.IsNullOrEmpty(rel)) return;
            if (rel.EndsWith(".pdb", StringComparison.Ordinal) ||
                rel.EndsWith(".log", StringComparison.Ordinal) ||
                rel.EndsWith(".tmp", StringComparison.Ordinal))
            {
                return;
            }
            files[rel] = full;
        }

        TryAddFile(Path.Combine(root, "mod.json"));

        foreach (string sub in new[] { "defaults", "runtime", "rules", "assets", "ui" })
        {
            string subPath = Path.Combine(root, sub);
            if (!Directory.Exists(subPath)) continue;
            foreach (string f in Directory.EnumerateFiles(subPath, "*", SearchOption.AllDirectories))
            {
                TryAddFile(f);
            }
        }

        if (!string.IsNullOrWhiteSpace(manifest.RuntimeDll))
        {
            TryAddFile(Path.Combine(root, manifest.RuntimeDll.Trim()));
        }
        if (manifest.Rules is not null)
        {
            foreach (string r in manifest.Rules)
            {
                if (!string.IsNullOrWhiteSpace(r)) TryAddFile(Path.Combine(root, r.Trim()));
            }
        }
        if (manifest.Assets is not null)
        {
            foreach (var a in manifest.Assets)
            {
                if (!string.IsNullOrWhiteSpace(a.Path)) TryAddFile(Path.Combine(root, a.Path.Trim()));
            }
        }
        if (!string.IsNullOrWhiteSpace(manifest.ConfigFile))
        {
            TryAddFile(Path.Combine(root, manifest.ConfigFile.Trim()));
        }

        if (!complete || files.Count == 0) return result;

        using var hasher = IncrementalHash.CreateHash(HashAlgorithmName.SHA256);
        byte[] nul = [0];
        byte[] sizeLe = new byte[8];
        byte[] buf = new byte[65536];

        foreach (var kv in files)
        {
            byte[] pathBytes = Encoding.UTF8.GetBytes(kv.Key);
            var fi = new FileInfo(kv.Value);
            BinaryPrimitives.WriteUInt64LittleEndian(sizeLe, (ulong)fi.Length);

            hasher.AppendData(pathBytes);
            hasher.AppendData(nul);
            hasher.AppendData(sizeLe);

            using var fs = File.OpenRead(kv.Value);
            int n;
            while ((n = fs.Read(buf, 0, buf.Length)) > 0)
            {
                hasher.AppendData(buf, 0, n);
            }
        }

        result.PackageSha256Hex = Convert.ToHexString(hasher.GetHashAndReset()).ToLowerInvariant();
        result.HashedFileCount = files.Count;

        if (manifest.Network?.SyncConfig == true)
        {
            string effectiveModDataRoot = string.IsNullOrWhiteSpace(modDataRoot)
                ? ModStateService.DefaultModDataRoot
                : modDataRoot;
            if (!ModStateService.TryComputeEffectiveGameplayConfigHash(
                    root,
                    effectiveModDataRoot,
                    manifest.Id,
                    manifest.ConfigFile,
                    manifest.Network.SyncFields,
                    out bool hasCfg,
                    out string cfgHex,
                    out _))
            {
                return result;
            }
            result.HasGameplayConfig = hasCfg;
            result.GameplayConfigSha256Hex = cfgHex;
        }

        if (!ExternalAssetService.TryComputeSharedAssetsSnapshotHash(
                manifest.ExternalAssets,
                out bool hasShared,
                out string sharedHex))
        {
            return result;
        }
        result.HasSharedAssets = hasShared;
        result.SharedAssetsSha256Hex = sharedHex;

        result.Ok = true;
        return result;
    }
}
