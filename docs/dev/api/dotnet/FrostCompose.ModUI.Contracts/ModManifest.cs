using System.Text.Json;
using System.Text.Json.Serialization;

namespace FrostCompose.ModUI.Contracts;

public sealed class ModManifestDto
{
    public const int RequiredSchemaVersion = 4;

    [JsonPropertyName("schema_version")] public int SchemaVersion { get; set; } = 1;
    [JsonPropertyName("id")] public string Id { get; set; } = "";
    [JsonPropertyName("name")] public string Name { get; set; } = "";
    [JsonPropertyName("version")] public string Version { get; set; } = "1.0.0";
    [JsonPropertyName("author")] public string Author { get; set; } = "";
    [JsonPropertyName("description")] public string Description { get; set; } = "";

    /// <summary>v4 Required host game build identifier (e.g. "5161504").</summary>
    [JsonPropertyName("target_host_build")] public string TargetHostBuild { get; set; } = "";

    /// <summary>v4 Required for native mods with runtime_dll: compatible host profiles (e.g. ["bf1_no_drm_5161504"]).</summary>
    [JsonPropertyName("target_host_profiles")] public List<string>? TargetHostProfiles { get; set; }

    /// <summary>v4 Supported runtime profiles ("standard", "server"). Defaults to ["standard"] when omitted.</summary>
    [JsonPropertyName("runtime_profiles")] public List<string>? RuntimeProfiles { get; set; }

    /// <summary>Audited BF1 process requirements shared by all participating peers.</summary>
    [JsonPropertyName("startup_settings")] public List<string> StartupSettings { get; set; } = [];

    [JsonPropertyName("runtime_dll")] public string RuntimeDll { get; set; } = "";
    [JsonPropertyName("load_stage")] public string LoadStage { get; set; } = "runtime";
    [JsonPropertyName("priority")] public int Priority { get; set; }
    [JsonPropertyName("enabled_by_default")] public bool EnabledByDefault { get; set; }

    /// <summary>Required multiplayer consistency metadata audited against actual payloads.</summary>
    [JsonPropertyName("network")] public NetworkManifestDto? Network { get; set; }

    /// <summary>Unified Package Payload 2: Optional relative paths to declarative World/Asset rule JSON files.</summary>
    [JsonPropertyName("rules")] public List<string>? Rules { get; set; }

    /// <summary>Unified Package Payload 3: Optional Frost Compose native asset overlay entries.</summary>
    [JsonPropertyName("assets")] public List<AssetEntryDto>? Assets { get; set; }

    /// <summary>v4 Independent external asset (.fcasset) declarations installed in the configured read-only store (default &lt;launcher&gt;/shared_assets/).</summary>
    [JsonPropertyName("external_assets")] public List<ExternalAssetDeclarationDto>? ExternalAssets { get; set; }

    /// <summary>Conflict Contract: Semantic capability claims (observe / layer / lease / replace).</summary>
    [JsonPropertyName("capabilities")] public List<CapabilityClaimDto>? Capabilities { get; set; }

    /// <summary>Conflict Contract: Hard dependencies (missing or version mismatch is Fatal).</summary>
    [JsonPropertyName("depends")] public List<ModConstraintDto>? Depends { get; set; }

    /// <summary>Conflict Contract: Explicit declared conflicts.</summary>
    [JsonPropertyName("conflicts")] public List<ModConstraintDto>? Conflicts { get; set; }

    /// <summary>Conflict Contract: Single-sided compatibility waivers (cooperate / yield).</summary>
    [JsonPropertyName("compatible_with")] public List<CompatWaiverDto>? CompatibleWith { get; set; }

    /// <summary>Conflict Contract: Soft ordering edges (load after target mod when both are active).</summary>
    [JsonPropertyName("load_after")] public List<string>? LoadAfter { get; set; }

    /// <summary>Tier 2: Optional relative path to a .NET 10 WPF assembly implementing IModConfigProvider.</summary>
    [JsonPropertyName("ui_assembly")] public string UiAssembly { get; set; } = "";

    /// <summary>Optional full type name inside ui_assembly implementing IModConfigProvider.</summary>
    [JsonPropertyName("ui_type")] public string UiType { get; set; } = "";

    /// <summary>Read-only default configuration relative path inside mods/&lt;id&gt;/ (never written at runtime).</summary>
    [JsonPropertyName("config_file")] public string ConfigFile { get; set; } = "";

    /// <summary>Tier 1: Optional declarative sections rendered automatically by Frost Compose Console.</summary>
    [JsonPropertyName("config_schema")] public List<ConfigSchemaSectionDto>? ConfigSchema { get; set; }
}

public sealed class CapabilityClaimDto
{
    [JsonPropertyName("name")] public string Name { get; set; } = "";
    /// <summary>Supported: "observe", "layer", "lease", "replace".</summary>
    [JsonPropertyName("mode")] public string Mode { get; set; } = "layer";
    [JsonPropertyName("note")] public string Note { get; set; } = "";
}

public sealed class ModConstraintDto
{
    [JsonPropertyName("mod")] public string Mod { get; set; } = "";
    [JsonPropertyName("version")] public string Version { get; set; } = "*";
    [JsonPropertyName("reason")] public string Reason { get; set; } = "";
}

public sealed class CompatWaiverDto
{
    [JsonPropertyName("mod")] public string Mod { get; set; } = "";
    [JsonPropertyName("version")] public string Version { get; set; } = "*";
    [JsonPropertyName("on")] public List<string>? On { get; set; }
    [JsonPropertyName("load_after")] public bool LoadAfter { get; set; }
    /// <summary>Supported: "cooperate", "yield".</summary>
    [JsonPropertyName("mode")] public string Mode { get; set; } = "cooperate";
    [JsonPropertyName("note")] public string Note { get; set; } = "";
}

public sealed class NetworkManifestDto
{
    /// <summary>Supported: "both", "client_only", "server_only".</summary>
    [JsonPropertyName("side")] public string Side { get; set; } = "";
    /// <summary>Supported: "visual_only", "gameplay_shared", "server_logic", "client_tool".</summary>
    [JsonPropertyName("scope")] public string Scope { get; set; } = "";
    /// <summary>Whether effective synchronized config fields must be hashed into GameplayConfigHash.</summary>
    [JsonPropertyName("sync_config")] public bool SyncConfig { get; set; }
    /// <summary>Optional explicit list of top-level effective config keys included in GameplayConfigHash.</summary>
    [JsonPropertyName("sync_fields")] public List<string>? SyncFields { get; set; }
}

public sealed class AssetEntryDto
{
    [JsonPropertyName("path")] public string Path { get; set; } = "";
    /// <summary>Supported: "overlay" (maps to vfs:&lt;domain&gt;/&lt;target&gt;).</summary>
    [JsonPropertyName("kind")] public string Kind { get; set; } = "overlay";
    /// <summary>Required orthogonal asset domain (e.g. asset.material.1p, asset.audio.weapon, ui.locale, gameplay.data).</summary>
    [JsonPropertyName("domain")] public string Domain { get; set; } = "";
    [JsonPropertyName("target")] public string Target { get; set; } = "";
}

public sealed class ExternalAssetDeclarationDto
{
    [JsonPropertyName("asset_id")] public string AssetId { get; set; } = "";
    [JsonPropertyName("version")] public string Version { get; set; } = "";
    [JsonPropertyName("size")] public ulong Size { get; set; }
    [JsonPropertyName("sha256")] public string Sha256 { get; set; } = "";
    [JsonPropertyName("target_host_build")] public string TargetHostBuild { get; set; } = "";
    /// <summary>Supported: "both", "server_only", "client_only", "optional".</summary>
    [JsonPropertyName("required_scope")] public string RequiredScope { get; set; } = "both";
    /// <summary>Supported: "shared", "host_only", "local_only".</summary>
    [JsonPropertyName("sync_policy")] public string SyncPolicy { get; set; } = "shared";
    /// <summary>Required when sync_policy is "host_only": justification proving clients never consume this asset.</summary>
    [JsonPropertyName("host_only_justification")] public string HostOnlyJustification { get; set; } = "";
}

public sealed class ConfigSchemaSectionDto
{
    [JsonPropertyName("id")] public string Id { get; set; } = "";
    [JsonPropertyName("title")] public string Title { get; set; } = "";
    [JsonPropertyName("description")] public string Description { get; set; } = "";
    [JsonPropertyName("fields")] public List<ConfigSchemaFieldDto> Fields { get; set; } = [];
}

public sealed class ConfigSchemaFieldDto
{
    [JsonPropertyName("key")] public string Key { get; set; } = "";
    [JsonPropertyName("label")] public string Label { get; set; } = "";
    /// <summary>Supported: "bool", "int", "float", "enum", "string".</summary>
    [JsonPropertyName("type")] public string Type { get; set; } = "string";
    [JsonPropertyName("default")] public JsonElement? DefaultValue { get; set; }
    [JsonPropertyName("min")] public double? Min { get; set; }
    [JsonPropertyName("max")] public double? Max { get; set; }
    [JsonPropertyName("step")] public double? Step { get; set; }
    [JsonPropertyName("unit")] public string Unit { get; set; } = "";
    [JsonPropertyName("tooltip")] public string Tooltip { get; set; } = "";
    [JsonPropertyName("choices")] public List<string>? Choices { get; set; }
}
