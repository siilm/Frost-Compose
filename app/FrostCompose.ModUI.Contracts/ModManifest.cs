using System.Text.Json;
using System.Text.Json.Serialization;

namespace FrostCompose.ModUI.Contracts;

public sealed class ModManifestDto
{
    [JsonPropertyName("id")] public string Id { get; set; } = "";
    [JsonPropertyName("name")] public string Name { get; set; } = "";
    [JsonPropertyName("version")] public string Version { get; set; } = "1.0.0";
    [JsonPropertyName("author")] public string Author { get; set; } = "";
    [JsonPropertyName("description")] public string Description { get; set; } = "";
    [JsonPropertyName("runtime_dll")] public string RuntimeDll { get; set; } = "";
    [JsonPropertyName("load_stage")] public string LoadStage { get; set; } = "runtime";
    [JsonPropertyName("enabled_by_default")] public bool EnabledByDefault { get; set; }

    /// <summary>Tier 2: Optional relative path to a .NET 10 WPF assembly implementing IModConfigProvider.</summary>
    [JsonPropertyName("ui_assembly")] public string UiAssembly { get; set; } = "";

    /// <summary>Optional full type name inside ui_assembly implementing IModConfigProvider.</summary>
    [JsonPropertyName("ui_type")] public string UiType { get; set; } = "";

    /// <summary>Tier 1: Optional relative config JSON file path for schema-driven mods.</summary>
    [JsonPropertyName("config_file")] public string ConfigFile { get; set; } = "config.json";

    /// <summary>Tier 1: Optional declarative sections rendered automatically by Frost Compose Console.</summary>
    [JsonPropertyName("config_schema")] public List<ConfigSchemaSectionDto>? ConfigSchema { get; set; }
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
