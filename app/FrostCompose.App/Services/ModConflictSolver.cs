using System.Text.Json;
using FrostCompose.ModUI.Contracts;

namespace FrostCompose.App.Services;

public enum ModAccessMode
{
    Observe = 0,
    Layer = 1,
    Lease = 2,
    Replace = 3
}

public enum ModLifecycleState
{
    Disabled = 0,
    Active = 1,
    Partial = 2,
    Yielded = 3,
    ConflictBlocked = 4,
    Failed = 5,
    OutdatedMod = 6,
    AuditBlocked = 7,
    IncompatibleHost = 8,
    ProfileSkipped = 9,
    AssetMissing = 10
}

public enum ConflictSeverity
{
    Info = 0,
    Warning = 1,
    Conflict = 2,
    Fatal = 3
}

public sealed class SolverModInput
{
    public int SchemaVersion { get; set; } = 1;
    public string Id { get; set; } = "";
    public string Version { get; set; } = "1.0.0";
    public string TargetHostBuild { get; set; } = "";
    public List<string> TargetHostProfiles { get; set; } = [];
    public List<string> RuntimeProfiles { get; set; } = ["standard"];
    public List<string> StartupSettings { get; set; } = [];
    public string RuntimeDll { get; set; } = "";
    public string LoadStage { get; set; } = "runtime";
    public int Priority { get; set; }
    public bool Enabled { get; set; }
    public NetworkManifestDto? Network { get; set; }
    public List<CapabilityClaimDto> Capabilities { get; set; } = [];
    public List<AssetEntryDto> Assets { get; set; } = [];
    public List<ExternalAssetDeclarationDto> ExternalAssets { get; set; } = [];
    public List<ModConstraintDto> Depends { get; set; } = [];
    public List<ModConstraintDto> Conflicts { get; set; } = [];
    public List<CompatWaiverDto> CompatibleWith { get; set; } = [];
    public List<string> LoadAfter { get; set; } = [];

    public static SolverModInput FromManifest(ModManifestDto manifest, bool enabled) => new()
    {
        SchemaVersion = manifest.SchemaVersion,
        Id = manifest.Id.Trim(),
        Version = string.IsNullOrWhiteSpace(manifest.Version) ? "1.0.0" : manifest.Version.Trim(),
        TargetHostBuild = (manifest.TargetHostBuild ?? "").Trim(),
        TargetHostProfiles = manifest.TargetHostProfiles ?? [],
        RuntimeProfiles = manifest.RuntimeProfiles is null
            ? ["standard"]
            : manifest.RuntimeProfiles.Select(p => (p ?? "").Trim().ToLowerInvariant()).ToList(),
        StartupSettings = manifest.StartupSettings,
        RuntimeDll = (manifest.RuntimeDll ?? "").Trim(),
        LoadStage = string.IsNullOrWhiteSpace(manifest.LoadStage) ? "runtime" : manifest.LoadStage.Trim().ToLowerInvariant(),
        Priority = manifest.Priority,
        Enabled = enabled,
        Network = manifest.Network,
        Capabilities = manifest.Capabilities ?? [],
        Assets = manifest.Assets ?? [],
        ExternalAssets = manifest.ExternalAssets ?? [],
        Depends = manifest.Depends ?? [],
        Conflicts = manifest.Conflicts ?? [],
        CompatibleWith = manifest.CompatibleWith ?? [],
        LoadAfter = manifest.LoadAfter ?? []
    };
}

public sealed class ModSolveOptions
{
    public const string DefaultHostBuild = "5161504";
    public const string DefaultHostProfile = "bf1_no_drm_5161504";
    public const string DefaultRuntimeProfile = "standard";

    public bool ForceLaunch { get; set; }
    public string HostBuild { get; set; } = DefaultHostBuild;
    public string HostProfile { get; set; } = DefaultHostProfile;
    public string RuntimeProfile { get; set; } = DefaultRuntimeProfile;
    public bool CheckExternalAssets { get; set; }
    public string SharedAssetsRoot { get; set; } = "";
    public string ModDataRoot { get; set; } = "";
    public string VerificationCacheRoot { get; set; } = "";
}

public sealed class ResolvedModState
{
    public string Id { get; set; } = "";
    public string Version { get; set; } = "1.0.0";
    public string LoadStage { get; set; } = "runtime";
    public int Priority { get; set; }
    public int LoadOrder { get; set; } = -1;
    public ModLifecycleState State { get; set; } = ModLifecycleState.Disabled;
    public ModNetworkTier NetworkTier { get; set; } = ModNetworkTier.GameplayShared;
    public string PackageSha256 { get; set; } = "";
    public bool HasGameplayConfig { get; set; }
    public string GameplayConfigSha256 { get; set; } = "";
    public bool HasSharedAssets { get; set; }
    public string SharedAssetsSha256 { get; set; } = "";
    public string YieldedTo { get; set; } = "";
    public string Reason { get; set; } = "";
    public List<string> ClaimedResources { get; set; } = [];
}

public sealed class ConflictDiagnostic
{
    public ConflictSeverity Severity { get; set; }
    public string Kind { get; set; } = "";
    public string ModA { get; set; } = "";
    public string ModB { get; set; } = "";
    public string Resource { get; set; } = "";
    public string ActionTaken { get; set; } = "";
    public string Message { get; set; } = "";

    public string SeverityLabel => Severity switch
    {
        ConflictSeverity.Fatal => "致命",
        ConflictSeverity.Conflict => "独占冲突",
        ConflictSeverity.Warning => "警告",
        _ => "提示"
    };
}

public sealed class ModResolutionResult
{
    public string NetworkSlots { get; set; } = "";
    public bool ForceLaunched { get; set; }
    public List<ResolvedModState> Mods { get; set; } = [];
    public List<string> LoadOrder { get; set; } = [];
    public List<ConflictDiagnostic> Diagnostics { get; set; } = [];

    public bool HasFatalErrors => Diagnostics.Any(d => d.Severity == ConflictSeverity.Fatal);
    public bool HasSemanticConflicts => Diagnostics.Any(d => d.Severity == ConflictSeverity.Conflict);
    public bool CanLaunchNormally => !HasFatalErrors && !HasSemanticConflicts;
    public bool CanForceLaunch => !HasFatalErrors;
}

/// <summary>
/// Isomorphic static 4-in-1 ResourceClaim conflict solver & deterministic topological sorter.
/// Mirrors runtime/core/conflict_solver.cpp verbatim (verified by tests/conflict_solver_vectors.json).
/// </summary>
public static class ModConflictSolver
{
    public static ModAccessMode ParseAccessMode(string? mode) => (mode ?? "").Trim().ToLowerInvariant() switch
    {
        "observe" => ModAccessMode.Observe,
        "layer" => ModAccessMode.Layer,
        "lease" => ModAccessMode.Lease,
        "replace" or "exclusive" => ModAccessMode.Replace,
        _ => ModAccessMode.Layer
    };

    public static string NormalizeResourceKey(string? raw)
    {
        string s = (raw ?? "").Trim().ToLowerInvariant();
        if (string.IsNullOrEmpty(s) || s == "*") return "*";
        return s.Contains(':') ? s : "cap:" + s;
    }

    public static string BuildAssetResourceKey(string? domain, string? target)
    {
        string t = (target ?? "").Trim().ToLowerInvariant();
        if (string.IsNullOrEmpty(t)) return "";
        string d = (domain ?? "").Trim().ToLowerInvariant();
        return string.IsNullOrEmpty(d) ? "vfs:" + t : $"vfs:{d}/{t}";
    }

    public static (int Major, int Minor, int Patch) ParseSemVer(string? version)
    {
        if (string.IsNullOrWhiteSpace(version)) return (0, 0, 0);
        string clean = version.Trim();
        int dash = clean.IndexOfAny(['-', '+']);
        if (dash >= 0) clean = clean[..dash];
        var parts = clean.Split('.', StringSplitOptions.RemoveEmptyEntries);
        int maj = parts.Length > 0 && int.TryParse(parts[0], out int a) ? a : 0;
        int min = parts.Length > 1 && int.TryParse(parts[1], out int b) ? b : 0;
        int pat = parts.Length > 2 && int.TryParse(parts[2], out int c) ? c : 0;
        return (maj, min, pat);
    }

    public static int CompareSemVer(string? a, string? b)
    {
        var va = ParseSemVer(a);
        var vb = ParseSemVer(b);
        int c = va.Major.CompareTo(vb.Major);
        if (c != 0) return c;
        c = va.Minor.CompareTo(vb.Minor);
        if (c != 0) return c;
        return va.Patch.CompareTo(vb.Patch);
    }

    public static bool MatchesVersionRange(string? actualVersion, string? constraint)
    {
        if (string.IsNullOrWhiteSpace(constraint)) return true;
        string trimmed = constraint.Trim();
        if (trimmed == "*") return true;

        var tokens = trimmed.Split([' ', '\t', ','], StringSplitOptions.RemoveEmptyEntries);
        foreach (string tok in tokens)
        {
            if (tok == "*") continue;
            string op;
            string ver;
            if (tok.StartsWith(">=", StringComparison.Ordinal)) { op = ">="; ver = tok[2..]; }
            else if (tok.StartsWith("<=", StringComparison.Ordinal)) { op = "<="; ver = tok[2..]; }
            else if (tok.StartsWith("!=", StringComparison.Ordinal)) { op = "!="; ver = tok[2..]; }
            else if (tok.StartsWith("==", StringComparison.Ordinal)) { op = "=="; ver = tok[2..]; }
            else if (tok.StartsWith('>')) { op = ">"; ver = tok[1..]; }
            else if (tok.StartsWith('<')) { op = "<"; ver = tok[1..]; }
            else if (tok.StartsWith('=')) { op = "=="; ver = tok[1..]; }
            else { op = "=="; ver = tok; }

            int cmp = CompareSemVer(actualVersion, ver);
            bool ok = op switch
            {
                ">=" => cmp >= 0,
                "<=" => cmp <= 0,
                ">" => cmp > 0,
                "<" => cmp < 0,
                "!=" => cmp != 0,
                _ => cmp == 0
            };
            if (!ok) return false;
        }
        return true;
    }

    public static List<CapabilityClaimDto> ExtractRuleClaimsFromJson(string ruleJson)
    {
        var claims = new List<CapabilityClaimDto>();
        if (string.IsNullOrWhiteSpace(ruleJson)) return claims;
        try
        {
            using var doc = JsonDocument.Parse(ruleJson);
            var root = doc.RootElement;
            if (root.ValueKind != JsonValueKind.Object) return claims;

            if (root.TryGetProperty("world_rules", out var wArr) && wArr.ValueKind == JsonValueKind.Array)
            {
                foreach (var elem in wArr.EnumerateArray())
                {
                    if (elem.ValueKind != JsonValueKind.Object) continue;
                    string cls = elem.TryGetProperty("entity_class", out var cEl) && cEl.ValueKind == JsonValueKind.String
                        ? (cEl.GetString() ?? "*").Trim().ToLowerInvariant()
                        : "*";
                    string mat = elem.TryGetProperty("match_asset", out var mEl) && mEl.ValueKind == JsonValueKind.String
                        ? (mEl.GetString() ?? "*").Trim().ToLowerInvariant()
                        : "*";
                    if (string.IsNullOrEmpty(cls)) cls = "*";
                    if (string.IsNullOrEmpty(mat)) mat = "*";
                    claims.Add(new CapabilityClaimDto
                    {
                        Name = $"rule:world:{cls}:{mat}",
                        Mode = "replace",
                        Note = "auto-extracted world rule"
                    });
                }
            }

            if (root.TryGetProperty("asset_rules", out var aArr) && aArr.ValueKind == JsonValueKind.Array)
            {
                foreach (var elem in aArr.EnumerateArray())
                {
                    if (elem.ValueKind != JsonValueKind.Object) continue;
                    string kind = elem.TryGetProperty("kind", out var kEl) && kEl.ValueKind == JsonValueKind.String
                        ? (kEl.GetString() ?? "replace_weapon").Trim().ToLowerInvariant()
                        : "replace_weapon";
                    string match = elem.TryGetProperty("match", out var mEl) && mEl.ValueKind == JsonValueKind.String
                        ? (mEl.GetString() ?? "").Trim().ToLowerInvariant()
                        : "";
                    string view = elem.TryGetProperty("view", out var vEl) && vEl.ValueKind == JsonValueKind.String
                        ? (vEl.GetString() ?? "both").Trim().ToLowerInvariant()
                        : "both";
                    string target = elem.TryGetProperty("target", out var tEl) && tEl.ValueKind == JsonValueKind.String
                        ? (tEl.GetString() ?? "").Trim().ToLowerInvariant()
                        : "";
                    int idx = elem.TryGetProperty("index", out var iEl) && iEl.ValueKind == JsonValueKind.Number && iEl.TryGetInt32(out int parsedIdx)
                        ? parsedIdx
                        : -1;
                    if (string.IsNullOrEmpty(view)) view = "both";

                    if (kind == "replace_weapon")
                    {
                        if (string.IsNullOrEmpty(match)) match = "active";
                        claims.Add(new CapabilityClaimDto
                        {
                            Name = $"rule:asset:weapon:{match}:{view}",
                            Mode = "replace",
                            Note = "auto-extracted weapon rule"
                        });
                    }
                    else if (kind == "replace_soldier_part")
                    {
                        string key = idx >= 0
                            ? $"rule:asset:soldier_part:idx:{idx}"
                            : $"rule:asset:soldier_part:{(string.IsNullOrEmpty(match) ? "*" : match)}";
                        claims.Add(new CapabilityClaimDto
                        {
                            Name = key,
                            Mode = "replace",
                            Note = "auto-extracted soldier part replace rule"
                        });
                    }
                    else if (kind is "add_soldier_part" or "add_part")
                    {
                        claims.Add(new CapabilityClaimDto
                        {
                            Name = $"rule:asset:soldier_part_add:{(string.IsNullOrEmpty(target) ? "*" : target)}",
                            Mode = "layer",
                            Note = "auto-extracted soldier part add rule"
                        });
                    }
                }
            }
        }
        catch { /* ignore malformed rule JSON */ }
        return claims;
    }

    private static List<(string Key, ModAccessMode Mode)> ExtractClaims(SolverModInput mod)
    {
        var list = new List<(string Key, ModAccessMode Mode)>();
        foreach (var cap in mod.Capabilities)
        {
            if (string.IsNullOrWhiteSpace(cap.Name)) continue;
            list.Add((NormalizeResourceKey(cap.Name), ParseAccessMode(cap.Mode)));
        }
        foreach (var asset in mod.Assets)
        {
            string key = BuildAssetResourceKey(asset.Domain, asset.Target);
            if (string.IsNullOrEmpty(key)) continue;
            list.Add((key, ModAccessMode.Replace));
        }
        return list;
    }

    private static bool WaiverCoversKey(CompatWaiverDto waiver, string resourceKey)
    {
        if (waiver.On is null || waiver.On.Count == 0) return true;
        string normTarget = NormalizeResourceKey(resourceKey);
        foreach (string raw in waiver.On)
        {
            string norm = NormalizeResourceKey(raw);
            if (norm == "*" || string.Equals(norm, normTarget, StringComparison.OrdinalIgnoreCase))
            {
                return true;
            }
        }
        return false;
    }

    private static bool MatchesWaiverTarget(CompatWaiverDto waiver, SolverModInput other)
    {
        return string.Equals(waiver.Mod?.Trim(), other.Id, StringComparison.OrdinalIgnoreCase) &&
               MatchesVersionRange(other.Version, waiver.Version);
    }

    private static bool HasCooperateWaiver(SolverModInput a, SolverModInput b, string resourceKey)
    {
        bool CheckOne(SolverModInput self, SolverModInput other)
        {
            foreach (var w in self.CompatibleWith)
            {
                string mode = string.IsNullOrWhiteSpace(w.Mode) ? "cooperate" : w.Mode.Trim().ToLowerInvariant();
                if (mode != "cooperate") continue;
                if (!MatchesWaiverTarget(w, other)) continue;
                if (WaiverCoversKey(w, resourceKey)) return true;
                if (resourceKey.StartsWith("conflict:", StringComparison.OrdinalIgnoreCase) &&
                    WaiverCoversKey(w, "conflict:" + other.Id.ToLowerInvariant()))
                {
                    return true;
                }
            }
            return false;
        }
        return CheckOne(a, b) || CheckOne(b, a);
    }

    private static int CompareModPriorityId(SolverModInput a, SolverModInput b)
    {
        int p = a.Priority.CompareTo(b.Priority);
        if (p != 0) return p;
        return string.Compare(a.Id, b.Id, StringComparison.OrdinalIgnoreCase);
    }

    public static bool IsValidRuntimeProfile(string? profile) =>
        (profile ?? "").Trim().ToLowerInvariant() is "standard" or "server";

    public static ModResolutionResult Solve(IReadOnlyList<SolverModInput> inputs, bool forceLaunch = false) =>
        Solve(inputs, new ModSolveOptions { ForceLaunch = forceLaunch });

    public static ModResolutionResult Solve(IReadOnlyList<SolverModInput> inputs, ModSolveOptions options)
    {
        bool forceLaunch = options.ForceLaunch;
        string activeHostBuild = string.IsNullOrWhiteSpace(options.HostBuild)
            ? ModSolveOptions.DefaultHostBuild : options.HostBuild.Trim();
        string activeHostProfile = string.IsNullOrWhiteSpace(options.HostProfile)
            ? ModSolveOptions.DefaultHostProfile : options.HostProfile.Trim().ToLowerInvariant();
        string activeRuntimeProfile = string.IsNullOrWhiteSpace(options.RuntimeProfile)
            ? ModSolveOptions.DefaultRuntimeProfile : options.RuntimeProfile.Trim().ToLowerInvariant();

        var result = new ModResolutionResult { ForceLaunched = forceLaunch };
        if (!IsValidRuntimeProfile(activeRuntimeProfile))
        {
            result.Diagnostics.Add(new ConflictDiagnostic
            {
                Severity = ConflictSeverity.Fatal,
                Kind = "unsupported_runtime_profile",
                Resource = "profile:" + activeRuntimeProfile,
                ActionTaken = "blocked",
                Message = $"unsupported runtime profile: {activeRuntimeProfile} (allowed: standard, server)"
            });
            return result;
        }

        bool AssetRequiredForProfile(ExternalAssetDeclarationDto ea) => (ea.RequiredScope ?? "").Trim().ToLowerInvariant() switch
        {
            "both" => true,
            "server_only" => activeRuntimeProfile == "server",
            "client_only" => activeRuntimeProfile == "standard",
            _ => false
        };

        var byLowerId = new Dictionary<string, SolverModInput>(StringComparer.OrdinalIgnoreCase);
        var stateByLowerId = new Dictionary<string, ResolvedModState>(StringComparer.OrdinalIgnoreCase);

        // Sort deterministically by lowercase ID
        var sortedInputs = inputs
            .Where(m => !string.IsNullOrWhiteSpace(m.Id))
            .OrderBy(m => m.Id, StringComparer.OrdinalIgnoreCase)
            .ToList();

        foreach (var m in sortedInputs)
        {
            string key = m.Id.ToLowerInvariant();
            if (byLowerId.ContainsKey(key))
            {
                result.Diagnostics.Add(new ConflictDiagnostic { Severity = ConflictSeverity.Fatal,
                    Kind = "duplicate_mod_id", ModA = m.Id, ActionTaken = "blocked", Message = $"Duplicate mod ID: {m.Id}" });
                return result;
            }
            byLowerId[key] = m;

            var audit = ModAuditService.AuditManifest(m);
            var st = new ResolvedModState
            {
                Id = m.Id,
                Version = string.IsNullOrWhiteSpace(m.Version) ? "1.0.0" : m.Version,
                LoadStage = string.IsNullOrWhiteSpace(m.LoadStage) ? "runtime" : m.LoadStage.ToLowerInvariant(),
                Priority = m.Priority,
                LoadOrder = -1,
                State = m.Enabled ? ModLifecycleState.Active : ModLifecycleState.Disabled,
                NetworkTier = audit.NetworkTier
            };

            if (m.Enabled)
            {
                if (audit.Outdated)
                {
                    st.State = ModLifecycleState.OutdatedMod;
                    st.Reason = audit.Reason;
                    result.Diagnostics.Add(new ConflictDiagnostic
                    {
                        Severity = ConflictSeverity.Fatal,
                        Kind = "outdated_mod",
                        ModA = m.Id,
                        Resource = "schema:v4",
                        ActionTaken = "blocked",
                        Message = $"{m.Id}: {audit.Reason}"
                    });
                }
                else if (audit.AuditViolation)
                {
                    st.State = ModLifecycleState.AuditBlocked;
                    st.Reason = audit.Reason;
                    result.Diagnostics.Add(new ConflictDiagnostic
                    {
                        Severity = ConflictSeverity.Fatal,
                        Kind = "manifest_audit_violation",
                        ModA = m.Id,
                        Resource = "audit:payload",
                        ActionTaken = "blocked",
                        Message = $"{m.Id}: {audit.Reason}"
                    });
                }
                else
                {
                    bool hostOk = string.Equals((m.TargetHostBuild ?? "").Trim(), activeHostBuild, StringComparison.Ordinal);
                    string hostErr = "";
                    if (!hostOk)
                    {
                        hostErr = $"target_host_build={(m.TargetHostBuild ?? "").Trim()} does not match active host build {activeHostBuild}";
                    }
                    else if (!string.IsNullOrWhiteSpace(m.RuntimeDll) || m.TargetHostProfiles.Count > 0)
                    {
                        bool profMatch = m.TargetHostProfiles.Any(hp =>
                            string.Equals((hp ?? "").Trim(), activeHostProfile, StringComparison.OrdinalIgnoreCase));
                        if (!profMatch)
                        {
                            hostOk = false;
                            hostErr = $"target_host_profiles does not include active host profile {activeHostProfile}";
                        }
                    }

                    if (!hostOk)
                    {
                        st.State = ModLifecycleState.IncompatibleHost;
                        st.Reason = hostErr;
                        result.Diagnostics.Add(new ConflictDiagnostic
                        {
                            Severity = ConflictSeverity.Fatal,
                            Kind = "incompatible_host",
                            ModA = m.Id,
                            Resource = $"host:{activeHostBuild}/{activeHostProfile}",
                            ActionTaken = "blocked",
                            Message = $"{m.Id}: {hostErr}"
                        });
                    }
                    else
                    {
                        bool supportsProfile = m.RuntimeProfiles.Any(rp =>
                            string.Equals((rp ?? "").Trim(), activeRuntimeProfile, StringComparison.OrdinalIgnoreCase));
                        if (!supportsProfile)
                        {
                            st.State = ModLifecycleState.ProfileSkipped;
                            st.Reason = $"skipped under runtime profile \"{activeRuntimeProfile}\"";
                            result.Diagnostics.Add(new ConflictDiagnostic
                            {
                                Severity = ConflictSeverity.Info,
                                Kind = "profile_skipped",
                                ModA = m.Id,
                                Resource = "profile:" + activeRuntimeProfile,
                                ActionTaken = "skipped_loading",
                                Message = $"{m.Id} does not declare runtime_profiles containing \"{activeRuntimeProfile}\""
                            });
                        }
                        else
                        {
                            bool assetBlocked = false;
                            if (options.CheckExternalAssets && m.ExternalAssets.Count > 0)
                            {
                                string assetsRoot = string.IsNullOrWhiteSpace(options.SharedAssetsRoot)
                                    ? ExternalAssetService.DefaultSharedAssetsRoot
                                    : options.SharedAssetsRoot;
                                string cacheRoot = !string.IsNullOrWhiteSpace(options.VerificationCacheRoot)
                                    ? options.VerificationCacheRoot
                                    : (!string.IsNullOrWhiteSpace(options.ModDataRoot)
                                        ? ModStateService.DefaultVerificationCacheRoot(options.ModDataRoot)
                                        : "");
                                foreach (var ea in m.ExternalAssets)
                                {
                                    if (!AssetRequiredForProfile(ea)) continue;
                                    if (!string.Equals((ea.TargetHostBuild ?? "").Trim(), activeHostBuild, StringComparison.Ordinal))
                                    {
                                        st.State = ModLifecycleState.IncompatibleHost;
                                        st.Reason = $"external asset {ea.AssetId} targets host build {ea.TargetHostBuild} (active: {activeHostBuild})";
                                        result.Diagnostics.Add(new ConflictDiagnostic
                                        {
                                            Severity = ConflictSeverity.Fatal,
                                            Kind = "incompatible_host",
                                            ModA = m.Id,
                                            Resource = "asset:" + ea.AssetId,
                                            ActionTaken = "blocked",
                                            Message = $"{m.Id}: {st.Reason}"
                                        });
                                        assetBlocked = true;
                                        break;
                                    }
                                    var vr = ExternalAssetService.VerifyInstalledAsset(
                                        assetsRoot, ea.AssetId, ea.Sha256, ea.Size, activeHostBuild,
                                        forceRehash: false, verificationCacheRoot: cacheRoot);
                                    if (vr.Status != ExternalAssetVerifyStatus.Ok)
                                    {
                                        st.State = ModLifecycleState.AssetMissing;
                                        st.Reason = string.IsNullOrWhiteSpace(vr.Error)
                                            ? $"missing or invalid external asset: {ea.AssetId}"
                                            : vr.Error;
                                        result.Diagnostics.Add(new ConflictDiagnostic
                                        {
                                            Severity = ConflictSeverity.Fatal,
                                            Kind = vr.Tampered ? "external_asset_tampered" : "external_asset_missing",
                                            ModA = m.Id,
                                            Resource = "asset:" + ea.AssetId,
                                            ActionTaken = "blocked",
                                            Message = $"{m.Id}: {st.Reason}"
                                        });
                                        assetBlocked = true;
                                        break;
                                    }
                                }
                            }
                            if (!assetBlocked)
                            {
                                var claims = ExtractClaims(m);
                                st.ClaimedResources = claims
                                    .Select(c => c.Key)
                                    .Distinct(StringComparer.OrdinalIgnoreCase)
                                    .OrderBy(x => x, StringComparer.OrdinalIgnoreCase)
                                    .ToList();
                            }
                        }
                    }
                }
            }
            else if (audit.Outdated || audit.AuditViolation)
            {
                st.Reason = audit.Reason;
            }

            if (st.State == ModLifecycleState.Active && options.CheckExternalAssets)
            {
                if (!ExternalAssetService.TryComputeSharedAssetsSnapshotHash(m.ExternalAssets, out bool hasShared, out string sharedHex))
                {
                    st.State = ModLifecycleState.AuditBlocked;
                    st.Reason = "Shared asset fingerprint failed";
                    result.Diagnostics.Add(new ConflictDiagnostic { Severity = ConflictSeverity.Fatal,
                        Kind = "fingerprint_failed", ModA = m.Id, ActionTaken = "blocked", Message = st.Reason });
                }
                else
                {
                    st.HasSharedAssets = hasShared;
                    st.SharedAssetsSha256 = sharedHex;
                }
            }
            stateByLowerId[key] = st;
            result.Mods.Add(st);
        }

        // Pass 1: Yield resolution (compatible_with mode == "yield")
        var yieldTargets = new Dictionary<string, (SolverModInput Target, CompatWaiverDto Waiver)>(StringComparer.OrdinalIgnoreCase);
        foreach (var mod in sortedInputs
            .Where(m => m.Enabled && stateByLowerId.TryGetValue(m.Id.ToLowerInvariant(), out var curSt) && curSt.State == ModLifecycleState.Active)
            .OrderBy(m => m, Comparer<SolverModInput>.Create(CompareModPriorityId)))
        {
            var replaceKeys = ExtractClaims(mod)
                .Where(c => c.Mode == ModAccessMode.Replace)
                .Select(c => c.Key)
                .Distinct(StringComparer.OrdinalIgnoreCase)
                .ToList();

            foreach (var w in mod.CompatibleWith)
            {
                if (!string.Equals(w.Mode?.Trim(), "yield", StringComparison.OrdinalIgnoreCase)) continue;
                string targetKey = (w.Mod ?? "").Trim().ToLowerInvariant();
                if (!byLowerId.TryGetValue(targetKey, out var targetMod) || !targetMod.Enabled) continue;
                if (!stateByLowerId.TryGetValue(targetKey, out var targetSt) || targetSt.State != ModLifecycleState.Active) continue;
                if (string.Equals(targetMod.Id, mod.Id, StringComparison.OrdinalIgnoreCase)) continue;
                if (!MatchesVersionRange(targetMod.Version, w.Version)) continue;

                bool coversAllReplace = replaceKeys.Count == 0 || replaceKeys.All(rk => WaiverCoversKey(w, rk));
                if (!coversAllReplace) continue;

                yieldTargets[mod.Id.ToLowerInvariant()] = (targetMod, w);
                break;
            }
        }

        // Apply yields with deterministic mutual-yield tie-breaking (higher (priority, id) yields first)
        foreach (var mod in sortedInputs.Where(m => m.Enabled)
                     .OrderByDescending(m => m, Comparer<SolverModInput>.Create(CompareModPriorityId)))
        {
            string modKey = mod.Id.ToLowerInvariant();
            if (!yieldTargets.TryGetValue(modKey, out var info)) continue;
            string targetKey = info.Target.Id.ToLowerInvariant();
            if (stateByLowerId[targetKey].State != ModLifecycleState.Active) continue;

            var st = stateByLowerId[modKey];
            st.State = ModLifecycleState.Yielded;
            st.YieldedTo = info.Target.Id;
            string resStr = (info.Waiver.On is { Count: > 0 })
                ? string.Join(", ", info.Waiver.On.Select(NormalizeResourceKey))
                : "*";
            st.Reason = !string.IsNullOrWhiteSpace(info.Waiver.Note)
                ? info.Waiver.Note.Trim()
                : $"yielded to {info.Target.Id} on {resStr}";
            st.ClaimedResources.Clear();

            result.Diagnostics.Add(new ConflictDiagnostic
            {
                Severity = ConflictSeverity.Info,
                Kind = "yielded",
                ModA = mod.Id,
                ModB = info.Target.Id,
                Resource = resStr,
                ActionTaken = "skipped_loading",
                Message = $"{mod.Id} yielded to {info.Target.Id}: {st.Reason}"
            });
        }

        // Pass 2: Hard dependencies (transitive fixed point)
        bool changed = true;
        while (changed)
        {
            changed = false;
            foreach (var mod in sortedInputs)
            {
                var st = stateByLowerId[mod.Id.ToLowerInvariant()];
                if (st.State != ModLifecycleState.Active) continue;

                foreach (var dep in mod.Depends)
                {
                    string depId = (dep.Mod ?? "").Trim();
                    if (string.IsNullOrEmpty(depId)) continue;
                    string depKey = depId.ToLowerInvariant();

                    if (!byLowerId.TryGetValue(depKey, out var depMod) ||
                        stateByLowerId[depKey].State != ModLifecycleState.Active)
                    {
                        st.State = ModLifecycleState.ConflictBlocked;
                        st.Reason = !string.IsNullOrWhiteSpace(dep.Reason)
                            ? dep.Reason.Trim()
                            : $"missing dependency: {depId}";
                        result.Diagnostics.Add(new ConflictDiagnostic
                        {
                            Severity = ConflictSeverity.Fatal,
                            Kind = "missing_dependency",
                            ModA = mod.Id,
                            ModB = depId,
                            Resource = "dep:" + depKey,
                            ActionTaken = "blocked",
                            Message = $"{mod.Id} requires active mod {depId} ({dep.Version})"
                        });
                        changed = true;
                        break;
                    }

                    if (st.LoadStage == "early" && stateByLowerId[depKey].LoadStage != "early")
                    {
                        st.State = ModLifecycleState.ConflictBlocked;
                        st.Reason = $"Early mod requires runtime provider: {depId}";
                        result.Diagnostics.Add(new ConflictDiagnostic { Severity = ConflictSeverity.Fatal,
                            Kind = "dependency_stage_mismatch", ModA = mod.Id, ModB = depId,
                            Resource = "dep:" + depKey, ActionTaken = "blocked", Message = st.Reason });
                        changed = true;
                        break;
                    }
                    if (!MatchesVersionRange(depMod.Version, dep.Version))
                    {
                        st.State = ModLifecycleState.ConflictBlocked;
                        st.Reason = $"dependency version mismatch: {depMod.Id} {depMod.Version} (requires {dep.Version})";
                        result.Diagnostics.Add(new ConflictDiagnostic
                        {
                            Severity = ConflictSeverity.Fatal,
                            Kind = "dependency_version_mismatch",
                            ModA = mod.Id,
                            ModB = depMod.Id,
                            Resource = "dep:" + depKey,
                            ActionTaken = "blocked",
                            Message = $"{mod.Id} requires {depMod.Id} {dep.Version}, found {depMod.Version}"
                        });
                        changed = true;
                        break;
                    }
                }
            }
        }

        var activeMods = sortedInputs
            .Where(m => stateByLowerId[m.Id.ToLowerInvariant()].State == ModLifecycleState.Active)
            .ToList();

        string slotOwner = "";
        foreach (var mod in activeMods)
        {
            if (mod.StartupSettings.Count == 0) continue;
            string slots = mod.StartupSettings[0]["network_slots=".Length..];
            if (result.NetworkSlots.Length == 0)
            {
                result.NetworkSlots = slots;
                slotOwner = mod.Id;
            }
            else if (result.NetworkSlots != slots)
            {
                result.Diagnostics.Add(new ConflictDiagnostic
                {
                    Severity = ConflictSeverity.Fatal,
                    Kind = "startup_setting_conflict",
                    ModA = slotOwner, ModB = mod.Id, Resource = "startup:network_slots",
                    ActionTaken = "blocked",
                    Message = $"{slotOwner} and {mod.Id} require different network slot counts"
                });
            }
        }

        // Pass 3: Explicit conflicts
        for (int i = 0; i < activeMods.Count; ++i)
        {
            for (int j = i + 1; j < activeMods.Count; ++j)
            {
                var a = activeMods[i];
                var b = activeMods[j];

                ModConstraintDto? hit = a.Conflicts.FirstOrDefault(c =>
                    string.Equals(c.Mod?.Trim(), b.Id, StringComparison.OrdinalIgnoreCase) &&
                    MatchesVersionRange(b.Version, c.Version));
                hit ??= b.Conflicts.FirstOrDefault(c =>
                    string.Equals(c.Mod?.Trim(), a.Id, StringComparison.OrdinalIgnoreCase) &&
                    MatchesVersionRange(a.Version, c.Version));

                if (hit is null) continue;
                string resKey = $"conflict:{a.Id.ToLowerInvariant()}:{b.Id.ToLowerInvariant()}";
                if (HasCooperateWaiver(a, b, resKey))
                {
                    result.Diagnostics.Add(new ConflictDiagnostic
                    {
                        Severity = ConflictSeverity.Info,
                        Kind = "cooperating",
                        ModA = a.Id,
                        ModB = b.Id,
                        Resource = resKey,
                        ActionTaken = "waived",
                        Message = $"{a.Id} and {b.Id} waived explicit conflict via compatible_with"
                    });
                }
                else
                {
                    result.Diagnostics.Add(new ConflictDiagnostic
                    {
                        Severity = ConflictSeverity.Conflict,
                        Kind = "explicit_conflict",
                        ModA = a.Id,
                        ModB = b.Id,
                        Resource = resKey,
                        ActionTaken = forceLaunch ? "force_launched" : "requires_force_launch",
                        Message = !string.IsNullOrWhiteSpace(hit.Reason)
                            ? $"{a.Id} conflicts with {b.Id}: {hit.Reason.Trim()}"
                            : $"{a.Id} declares conflict with {b.Id}"
                    });
                }
            }
        }

        // Pass 4: 4-in-1 ResourceClaim collision matrix (cap:* / rule:* / vfs:*)
        var claimsByResource = new SortedDictionary<string, Dictionary<string, ModAccessMode>>(StringComparer.OrdinalIgnoreCase);
        foreach (var mod in activeMods)
        {
            string modKey = mod.Id.ToLowerInvariant();
            foreach (var (resKey, mode) in ExtractClaims(mod))
            {
                if (!claimsByResource.TryGetValue(resKey, out var owners))
                {
                    owners = new Dictionary<string, ModAccessMode>(StringComparer.OrdinalIgnoreCase);
                    claimsByResource[resKey] = owners;
                }
                if (!owners.TryGetValue(modKey, out var existing) || mode > existing)
                {
                    owners[modKey] = mode;
                }
            }
        }

        foreach (var (resKey, owners) in claimsByResource)
        {
            if (owners.Count < 2) continue;
            var ownerKeys = owners.Keys.OrderBy(k => k, StringComparer.OrdinalIgnoreCase).ToList();
            for (int i = 0; i < ownerKeys.Count; ++i)
            {
                for (int j = i + 1; j < ownerKeys.Count; ++j)
                {
                    var a = byLowerId[ownerKeys[i]];
                    var b = byLowerId[ownerKeys[j]];
                    var modeA = owners[ownerKeys[i]];
                    var modeB = owners[ownerKeys[j]];

                    if (modeA == ModAccessMode.Observe || modeB == ModAccessMode.Observe)
                    {
                        continue;
                    }

                    if (modeA != ModAccessMode.Replace && modeB != ModAccessMode.Replace)
                    {
                        result.Diagnostics.Add(new ConflictDiagnostic
                        {
                            Severity = ConflictSeverity.Info,
                            Kind = "shared_resource",
                            ModA = a.Id,
                            ModB = b.Id,
                            Resource = resKey,
                            ActionTaken = "coexisting",
                            Message = $"{a.Id} and {b.Id} share {resKey} ({modeA.ToString().ToLowerInvariant()}/{modeB.ToString().ToLowerInvariant()})"
                        });
                        continue;
                    }

                    if (modeA == ModAccessMode.Replace && modeB == ModAccessMode.Replace)
                    {
                        if (HasCooperateWaiver(a, b, resKey))
                        {
                            result.Diagnostics.Add(new ConflictDiagnostic
                            {
                                Severity = ConflictSeverity.Info,
                                Kind = "cooperating",
                                ModA = a.Id,
                                ModB = b.Id,
                                Resource = resKey,
                                ActionTaken = "waived",
                                Message = $"{a.Id} and {b.Id} cooperate on {resKey} via compatible_with"
                            });
                        }
                        else
                        {
                            result.Diagnostics.Add(new ConflictDiagnostic
                            {
                                Severity = ConflictSeverity.Conflict,
                                Kind = "semantic_replace_conflict",
                                ModA = a.Id,
                                ModB = b.Id,
                                Resource = resKey,
                                ActionTaken = forceLaunch ? "force_launched" : "requires_force_launch",
                                Message = $"{a.Id} and {b.Id} both claim exclusive replace on {resKey}"
                            });
                        }
                        continue;
                    }

                    // One is Replace, the other is Layer/Lease
                    if (HasCooperateWaiver(a, b, resKey))
                    {
                        result.Diagnostics.Add(new ConflictDiagnostic
                        {
                            Severity = ConflictSeverity.Info,
                            Kind = "cooperating",
                            ModA = a.Id,
                            ModB = b.Id,
                            Resource = resKey,
                            ActionTaken = "waived",
                            Message = $"{a.Id} and {b.Id} cooperate on {resKey} via compatible_with"
                        });
                    }
                    else
                    {
                        result.Diagnostics.Add(new ConflictDiagnostic
                        {
                            Severity = ConflictSeverity.Warning,
                            Kind = "layer_on_replace",
                            ModA = a.Id,
                            ModB = b.Id,
                            Resource = resKey,
                            ActionTaken = "warned",
                            Message = $"{a.Id} ({modeA.ToString().ToLowerInvariant()}) overlaps with {b.Id} ({modeB.ToString().ToLowerInvariant()}) on {resKey}"
                        });
                    }
                }
            }
        }

        // Pass 5: Deterministic Topological Sort (Kahn's algorithm + (priority, id) min-heap)
        var activeSet = new HashSet<string>(activeMods.Select(m => m.Id.ToLowerInvariant()), StringComparer.OrdinalIgnoreCase);
        var adj = new Dictionary<string, HashSet<string>>(StringComparer.OrdinalIgnoreCase);
        var inDegree = new Dictionary<string, int>(StringComparer.OrdinalIgnoreCase);
        foreach (string k in activeSet)
        {
            adj[k] = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
            inDegree[k] = 0;
        }

        void AddEdge(string fromKey, string toKey)
        {
            if (string.Equals(fromKey, toKey, StringComparison.OrdinalIgnoreCase)) return;
            if (!activeSet.Contains(fromKey) || !activeSet.Contains(toKey)) return;
            if (adj[fromKey].Add(toKey))
            {
                inDegree[toKey]++;
            }
        }

        foreach (var mod in activeMods)
        {
            string selfKey = mod.Id.ToLowerInvariant();
            foreach (var dep in mod.Depends)
            {
                if (!string.IsNullOrWhiteSpace(dep.Mod)) AddEdge(dep.Mod.Trim().ToLowerInvariant(), selfKey);
            }
            foreach (string after in mod.LoadAfter)
            {
                if (!string.IsNullOrWhiteSpace(after)) AddEdge(after.Trim().ToLowerInvariant(), selfKey);
            }
            foreach (var w in mod.CompatibleWith)
            {
                if (!w.LoadAfter || string.IsNullOrWhiteSpace(w.Mod)) continue;
                string targetKey = w.Mod.Trim().ToLowerInvariant();
                if (byLowerId.TryGetValue(targetKey, out var targetMod) && MatchesVersionRange(targetMod.Version, w.Version))
                {
                    AddEdge(targetKey, selfKey);
                }
            }
        }

        var ready = new List<SolverModInput>();
        foreach (string k in activeSet)
        {
            if (inDegree[k] == 0) ready.Add(byLowerId[k]);
        }

        int orderIdx = 0;
        while (ready.Count > 0)
        {
            ready.Sort(CompareModPriorityId);
            var cur = ready[0];
            ready.RemoveAt(0);
            string curKey = cur.Id.ToLowerInvariant();

            stateByLowerId[curKey].LoadOrder = orderIdx++;
            result.LoadOrder.Add(cur.Id);

            foreach (string nextKey in adj[curKey])
            {
                inDegree[nextKey]--;
                if (inDegree[nextKey] == 0)
                {
                    ready.Add(byLowerId[nextKey]);
                }
            }
        }

        // Any remaining active mods with inDegree > 0 are in/blocked by a cycle
        foreach (var mod in activeMods)
        {
            string k = mod.Id.ToLowerInvariant();
            if (inDegree[k] > 0)
            {
                var st = stateByLowerId[k];
                st.State = ModLifecycleState.Failed;
                st.LoadOrder = -1;
                st.Reason = "cyclic load order dependency";
                result.Diagnostics.Add(new ConflictDiagnostic
                {
                    Severity = ConflictSeverity.Fatal,
                    Kind = "cyclic_dependency",
                    ModA = mod.Id,
                    ModB = "",
                    Resource = "order:cycle",
                    ActionTaken = "blocked",
                    Message = $"{mod.Id} is involved in a cyclic depends/load_after graph"
                });
            }
        }

        return result;
    }
}
