using System.Buffers.Binary;
using System.Globalization;
using System.IO;
using System.Text;
using System.Text.Json;
using System.Text.Json.Serialization;

namespace FrostCompose.Mod.Bf1Robot.UI;

public sealed class BaselineRowDto
{
    [JsonPropertyName("rva")] public string Rva { get; set; } = "";
    [JsonPropertyName("expect")] public string Expect { get; set; } = "";
    [JsonPropertyName("bytes")] public string Bytes { get; set; } = "";
    [JsonPropertyName("why")] public string Why { get; set; } = "";
    [JsonPropertyName("module")] public string Module { get; set; } = "";
}

public sealed class BaselineSnapshotDto
{
    [JsonPropertyName("version")] public string Version { get; set; } = "";
    [JsonPropertyName("modules")] public Dictionary<string, int> Modules { get; set; } = [];
    [JsonPropertyName("text_layout")] public Dictionary<string, List<string>> TextLayout { get; set; } = [];
    [JsonPropertyName("patches")] public List<BaselineRowDto> Patches { get; set; } = [];
}

public sealed class WeaponCatalogItem
{
    public string Id { get; set; } = "";
    public string NameCn { get; set; } = "";
    public string ShortName { get; set; } = "";
    public string Category { get; set; } = "";
    public bool IsDisabled { get; set; }
}

public sealed class PresetSummary
{
    public string Id { get; set; } = "";
    public string Name { get; set; } = "";
    public string Description { get; set; } = "";
    public string FilePath { get; set; } = "";
    public bool IsUser { get; set; }
    public override string ToString() => IsUser ? $"[自定义] {Name}" : Name;
}

public sealed class DirectorConfigState
{
    // ---- Module enabled flags & parameters (compile into bf1bot_patches.txt) ----
    public Dictionary<string, Dictionary<string, object>> Modules { get; set; } = CreateDefaultModules();

    // ---- bf1bot_spot.ini ----
    public Dictionary<string, object> Spot { get; set; } = CreateDefaultSpot();

    // ---- bf1bot_tweaks.ini ----
    public Dictionary<string, object> Tweaks { get; set; } = CreateDefaultTweaks();

    // ---- [weapons] disabled= in bf1bot_tweaks.ini ----
    public HashSet<string> DisabledWeapons { get; set; } = new(StringComparer.OrdinalIgnoreCase);

    // ---- config.txt overrides (null/empty = keep existing line) ----
    public string? ConfigTxtBots { get; set; }
    public string? ConfigTxtMode { get; set; }
    public Dictionary<string, bool?> ConfigTxtSwitches { get; set; } = new(StringComparer.OrdinalIgnoreCase)
    {
        ["Grenades"] = null,
        ["Support"] = null,
        ["Vehicles"] = null,
        ["Aircraft"] = null,
        ["Behemoths"] = null
    };
    public bool? ConfigTxtEnableBayonet { get; set; }
    public string? ConfigTxtOpsInitialTickets { get; set; }
    public string? ConfigTxtOpsSectorRefill { get; set; }
    public string? ConfigTxtOpsRetreatKillRefill { get; set; }

    public static Dictionary<string, Dictionary<string, object>> CreateDefaultModules() => new(StringComparer.Ordinal)
    {
        ["grenades"] = new()
        {
            ["enabled"] = true, ["max_distance_m"] = 40, ["contact_mode"] = "fast",
            ["min_targets"] = 1, ["cooldown_ticks"] = 20
        },
        ["support"] = new()
        {
            ["enabled"] = true, ["heal_health_threshold"] = 95.0, ["search_radius_m"] = 15.0,
            ["max_vertical_diff_m"] = 4.0, ["ammo_reserve_threshold"] = 40,
            ["cooldown_ticks"] = 360, ["remove_heal_score_bias"] = true
        },
        ["vehicle_crew"] = new() { ["enabled"] = true, ["max_seat_limit"] = 8 },
        ["autoboard"] = new()
        {
            ["enabled"] = true, ["max_horizontal_m"] = 5.0, ["max_altitude_m"] = 3.0, ["team_vehicle_cap"] = 14
        },
        ["mortar_nerf"] = new()
        {
            ["enabled"] = true, ["team_limit"] = 1, ["disable_auto_refill"] = true,
            ["dismount_cooldown_ticks"] = 1350, ["failed_deploy_cooldown_ticks"] = 1350,
            ["poll_interval_ticks"] = 90, ["post_shot_ticks"] = 120, ["no_discharge_retry_ticks"] = 120
        },
        ["aircraft_anti_aa"] = new()
        {
            ["enabled"] = true, ["aa_acquisition_range_m"] = 1250.0, ["aa_priority_bonus"] = 500.0
        },
        ["dynamic_deploy"] = new()
        {
            ["enabled"] = true, ["near_best_ratio"] = 0.75, ["crowding_weight"] = 2.0, ["crowding_cap"] = 40.0
        },
        ["fixed_weapons"] = new()
        {
            ["enabled"] = true, ["allow_heavy_mg"] = true, ["no_target_approach_m"] = 15.0,
            ["standby_hold_m"] = 18.0, ["max_height_diff_m"] = 6.0
        },
        ["frontline_fix"] = new() { ["enabled"] = true },
        ["stuck_recovery"] = new()
        {
            ["enabled"] = true, ["sample_seconds"] = 0.65, ["min_progress_m"] = 0.25,
            ["total_stall_seconds"] = 1.80, ["obstruction_retry_ticks"] = 8,
            ["vault_fail_repath_ticks"] = 12, ["prefer_lateral_detour"] = true
        },
        ["vault_optimization"] = new()
        {
            ["enabled"] = true, ["low_motion_trigger_seconds"] = 0.33, ["low_probe_height_m"] = 0.42,
            ["low_motion_step_m"] = 0.02, ["candidate_min_height_m"] = 0.28,
            ["candidate_max_height_m"] = 2.85, ["success_cooldown_ticks"] = 39, ["probe_retry_ticks"] = 8
        },
        ["grenade_tempo"] = new() { ["enabled"] = true },
        ["driver_abandon_cooldown"] = new() { ["enabled"] = true }
    };

    public static Dictionary<string, object> CreateDefaultSpot() => new(StringComparer.Ordinal)
    {
        ["enable_auto_spot"] = true,
        ["spot_infantry_range_m"] = 175,
        ["spot_vehicle_range_m"] = 425,
        ["spot_aa_range_m"] = 500,
        ["spot_bot_cooldown_ms"] = 6000,
        ["spot_target_cooldown_ms"] = 7500
    };

    public static Dictionary<string, object> CreateDefaultTweaks() => new(StringComparer.Ordinal)
    {
        ["base_cooldown_pct"] = 55,
        ["dense_contact_ms"] = 220,
        ["enable_passenger_approach"] = true,
        ["enable_driver_takeover"] = true,
        ["driver_takeover_delay_ms"] = 2500,
        ["enable_vehicle_unstuck"] = true,
        ["enable_ops_frontline_fix"] = true,
        ["enable_kit_balance"] = true,
        ["kit_assault_pct"] = 25,
        ["kit_medic_pct"] = 25,
        ["kit_support_pct"] = 25,
        ["kit_scout_pct"] = 25,
        ["kit_tolerance_pct"] = 15,
        ["enable_two_stage_revive"] = true,
        ["enable_squad_revive_priority"] = true,
        ["enable_at_grenade_priority"] = true,
        ["enable_defender_balance"] = true,
        ["attacker_aggression_pct"] = 50,
        ["enable_charge_waves"] = true,
        ["charge_wave_duration_s"] = 240,
        ["charge_wave_cooldown_s"] = 600,
        ["enable_contextual_throwables"] = true,
        ["enable_squad_delayed_info"] = true,
        ["squad_info_max_delay_ms"] = 5000,
        ["enable_squad_vibe"] = true,
        ["squad_rookie_pct"] = 35,
        ["squad_veteran_pct"] = 20,
        ["rookie_acc_factor_pct"] = 75,
        ["regular_acc_factor_pct"] = 100,
        ["veteran_acc_factor_pct"] = 115,
        ["rookie_panic_duration_s"] = 10,
        ["rookie_panic_cooldown_s"] = 30,
        ["panic_fire_chance_pct"] = 8,
        ["enable_player_commands"] = true,
        ["enable_combat_realism"] = true,
        ["enable_smoke_accuracy"] = true,
        ["smoke_hold_fire_m"] = 6,
        ["smoke_accuracy_factor_pct"] = 100,
        ["enable_lifecycle_accuracy"] = true,
        ["acc_assault_pct"] = 20,
        ["acc_medic_pct"] = 35,
        ["acc_support_pct"] = 25,
        ["acc_scout_pct"] = 50,
        ["shock_time_min_ms"] = 400,
        ["shock_time_max_ms"] = 800,
        ["max_turn_deg_per_tick"] = 10
    };

    public bool GetBool(Dictionary<string, object> bag, string key, bool fallback = false)
        => bag.TryGetValue(key, out var v) ? Convert.ToBoolean(v, CultureInfo.InvariantCulture) : fallback;

    public int GetInt(Dictionary<string, object> bag, string key, int fallback = 0)
        => bag.TryGetValue(key, out var v) ? Convert.ToInt32(v, CultureInfo.InvariantCulture) : fallback;

    public double GetDouble(Dictionary<string, object> bag, string key, double fallback = 0.0)
        => bag.TryGetValue(key, out var v) ? Convert.ToDouble(v, CultureInfo.InvariantCulture) : fallback;

    public string GetString(Dictionary<string, object> bag, string key, string fallback = "")
        => bag.TryGetValue(key, out var v) ? (v?.ToString() ?? fallback) : fallback;
}

/// <summary>
/// Pure .NET 10 port of Battlefield-Director's v3.5 patch compiler, INI serializer, preset loader,
/// and config.txt reader/writer (zero Python dependencies).
/// </summary>
public sealed class DirectorConfigEngine
{
    private readonly record struct OperandSpec(uint Rva, int Offset, string Format, bool Squared = false);

    private static readonly Dictionary<string, Dictionary<string, OperandSpec[]>> Operands = new()
    {
        ["grenades"] = new()
        {
            ["min_targets"] = [new(0x11D2B4, 2, "i8")],
            ["cooldown_ticks"] = [new(0x11CFCE, 3, "i8"), new(0x11CC4B, 3, "i8"), new(0x11CF08, 3, "i8")]
        },
        ["support"] = new()
        {
            ["heal_health_threshold"] = [new(0x227800, 0, "f32")],
            ["search_radius_m"] = [new(0x227804, 0, "f32")],
            ["max_vertical_diff_m"] = [new(0x227808, 0, "f32")],
            ["ammo_reserve_threshold"] = [new(0x11F00B, 2, "i8")],
            ["cooldown_ticks"] = [new(0x11F70F, 1, "u32")]
        },
        ["vehicle_crew"] = new()
        {
            ["max_seat_limit"] = [new(0x7D4DC, 1, "u32"), new(0x7D4E1, 2, "i8"), new(0x7D565, 2, "i8"), new(0x7D568, 1, "u32")]
        },
        ["autoboard"] = new()
        {
            ["max_horizontal_m"] = [new(0x2274C0, 17, "f32", Squared: true)],
            ["max_altitude_m"] = [new(0x22778A, 0, "f32")],
            ["team_vehicle_cap"] = [new(0x227570, 4, "i8")]
        },
        ["mortar_nerf"] = new()
        {
            ["team_limit"] = [new(0x11DC02, 1, "u32"), new(0x11E25A, 1, "u32"), new(0x11E262, 2, "i8")],
            ["dismount_cooldown_ticks"] = [new(0x227B1D, 2, "u32")],
            ["failed_deploy_cooldown_ticks"] = [new(0x11DAF2, 2, "u32")],
            ["poll_interval_ticks"] = [new(0x11DB4F, 3, "i8")],
            ["post_shot_ticks"] = [new(0x8E715, 3, "i8")],
            ["no_discharge_retry_ticks"] = [new(0x8EDC9, 3, "i8")]
        },
        ["aircraft_anti_aa"] = new()
        {
            ["aa_acquisition_range_m"] = [new(0x227BDB, 0, "f32")],
            ["aa_priority_bonus"] = [new(0x227BDB, 4, "f32")]
        },
        ["dynamic_deploy"] = new()
        {
            ["near_best_ratio"] = [new(0x227A02, 0, "f32")],
            ["crowding_weight"] = [new(0x227A02, 4, "f32")],
            ["crowding_cap"] = [new(0x227A02, 8, "f32")]
        },
        ["fixed_weapons"] = new()
        {
            ["no_target_approach_m"] = [new(0x227A80, 18, "f32", Squared: true)],
            ["standby_hold_m"] = [new(0x227AA8, 17, "f32", Squared: true)],
            ["max_height_diff_m"] = [new(0x227ACF, 18, "f32")]
        },
        ["stuck_recovery"] = new()
        {
            ["sample_seconds"] = [new(0x227DF0, 32, "f32")],
            ["min_progress_m"] = [new(0x227DF0, 36, "f32")],
            ["total_stall_seconds"] = [new(0x227DF0, 40, "f32")],
            ["obstruction_retry_ticks"] = [new(0xE9492, 3, "i8")],
            ["vault_fail_repath_ticks"] = [new(0xF51C2, 1, "u32")]
        },
        ["vault_optimization"] = new()
        {
            ["low_motion_trigger_seconds"] = [new(0x227E7C, 0, "f32")],
            ["low_probe_height_m"] = [new(0x227E7C, 4, "f32")],
            ["low_motion_step_m"] = [new(0x227E7C, 8, "f32")],
            ["candidate_min_height_m"] = [new(0x227E7C, 12, "f32")],
            ["candidate_max_height_m"] = [new(0x227E7C, 16, "f32")],
            ["success_cooldown_ticks"] = [new(0xF5165, 1, "u32")],
            ["probe_retry_ticks"] = [new(0xF5AFD, 3, "i8")]
        }
    };

    private static readonly Dictionary<int, uint> GrenadeConstants = new()
    {
        [36] = 0x273570,
        [38] = 0x273574,
        [40] = 0x229158,
        [50] = 0x273588
    };

    private static readonly Dictionary<uint, byte[]> GrenadeDistanceOpcodes = new()
    {
        [0x11CF43] = [0x0F, 0x2F, 0x35],
        [0x11D219] = [0xF3, 0x44, 0x0F, 0x10, 0x0D]
    };

    private static readonly (string Section, string[] Keys)[] TweaksLayout =
    [
        ("grenades", ["base_cooldown_pct", "dense_contact_ms"]),
        ("vehicles", ["enable_passenger_approach", "enable_driver_takeover", "driver_takeover_delay_ms", "enable_vehicle_unstuck"]),
        ("operations", ["enable_ops_frontline_fix"]),
        ("director",
        [
            "enable_kit_balance", "kit_assault_pct", "kit_medic_pct", "kit_support_pct", "kit_scout_pct", "kit_tolerance_pct",
            "enable_two_stage_revive", "enable_squad_revive_priority", "enable_at_grenade_priority",
            "enable_defender_balance", "attacker_aggression_pct",
            "enable_charge_waves", "charge_wave_duration_s", "charge_wave_cooldown_s",
            "enable_contextual_throwables", "enable_squad_delayed_info", "squad_info_max_delay_ms",
            "enable_squad_vibe", "squad_rookie_pct", "squad_veteran_pct",
            "rookie_acc_factor_pct", "regular_acc_factor_pct", "veteran_acc_factor_pct",
            "rookie_panic_duration_s", "rookie_panic_cooldown_s", "panic_fire_chance_pct",
            "enable_player_commands", "enable_combat_realism", "enable_smoke_accuracy",
            "smoke_hold_fire_m", "smoke_accuracy_factor_pct", "enable_lifecycle_accuracy",
            "acc_assault_pct", "acc_medic_pct", "acc_support_pct", "acc_scout_pct",
            "shock_time_min_ms", "shock_time_max_ms", "max_turn_deg_per_tick"
        ])
    ];

    private static readonly string[] SpotKeys =
    [
        "enable_auto_spot", "spot_infantry_range_m", "spot_vehicle_range_m",
        "spot_aa_range_m", "spot_bot_cooldown_ms", "spot_target_cooldown_ms"
    ];

    public string ModDirectory { get; }
    public string GameDirectory { get; }
    public string PatchesDir => Path.Combine(ModDirectory, "patches");
    public string PresetsDir => Path.Combine(ModDirectory, "presets");
    public string UserPresetsDir => Path.Combine(PresetsDir, "user");
    public string BaselinePath => Path.Combine(ModDirectory, "baseline_v35.json");
    public string EquipmentCatalogPath => Path.Combine(ModDirectory, "bf1_class_equipment.json");

    private BaselineSnapshotDto? _baseline;

    public DirectorConfigEngine(string modDirectory, string gameDirectory)
    {
        ModDirectory = modDirectory;
        GameDirectory = gameDirectory;
    }

    public BaselineSnapshotDto LoadBaseline()
    {
        if (_baseline is not null) return _baseline;
        string json = File.ReadAllText(BaselinePath, Encoding.UTF8);
        _baseline = JsonSerializer.Deserialize<BaselineSnapshotDto>(json)
                    ?? throw new InvalidDataException("无法解析 baseline_v35.json");
        return _baseline;
    }

    public DirectorConfigState LoadCurrentState()
    {
        var state = new DirectorConfigState();
        LoadTweaksIni(Path.Combine(PatchesDir, "bf1bot_tweaks.ini"), state);
        LoadSpotIni(Path.Combine(PatchesDir, "bf1bot_spot.ini"), state);

        string activePresetPath = Path.Combine(PatchesDir, "director_state.json");
        if (File.Exists(activePresetPath))
        {
            ApplyOverlayJson(state, File.ReadAllText(activePresetPath, Encoding.UTF8));
        }

        LoadConfigTxt(state);
        return state;
    }

    public (int PatchCount, string PatchesText) CompilePatchesTable(DirectorConfigState state)
    {
        var baseline = LoadBaseline();
        var sb = new StringBuilder();
        int count = 0;

        for (int i = 0; i < baseline.Patches.Count; ++i)
        {
            if (baseline.TextLayout.TryGetValue(i.ToString(CultureInfo.InvariantCulture), out var headerLines))
            {
                foreach (string h in headerLines) sb.AppendLine(h);
            }

            var row = baseline.Patches[i];
            if (!state.Modules.TryGetValue(row.Module, out var modBag)) continue;
            if (!state.GetBool(modBag, "enabled", true)) continue;

            uint rva = ParseRva(row.Rva);
            if (ShouldOmitRow(row.Module, rva, modBag, state)) continue;

            byte[] bytes = ParseHexBytes(row.Bytes);

            if (Operands.TryGetValue(row.Module, out var opMap))
            {
                foreach (var (paramKey, ops) in opMap)
                {
                    if (!modBag.TryGetValue(paramKey, out var rawVal)) continue;
                    foreach (var op in ops)
                    {
                        if (op.Rva != rva) continue;
                        WriteOperand(bytes, op, rawVal);
                    }
                }
            }

            if (row.Module == "grenades" && GrenadeDistanceOpcodes.TryGetValue(rva, out var opcode))
            {
                int dist = state.GetInt(modBag, "max_distance_m", 40);
                if (!GrenadeConstants.TryGetValue(dist, out uint target)) target = GrenadeConstants[40];
                int disp = unchecked((int)(target - (rva + (uint)opcode.Length + 4u)));
                bytes = new byte[opcode.Length + 4];
                Buffer.BlockCopy(opcode, 0, bytes, 0, opcode.Length);
                BinaryPrimitives.WriteInt32LittleEndian(bytes.AsSpan(opcode.Length, 4), disp);
            }

            sb.Append(row.Rva)
              .Append(" | ")
              .Append(row.Expect)
              .Append(" | ")
              .Append(FormatHexBytes(bytes))
              .Append(" | ")
              .AppendLine(row.Why);
            count++;
        }

        return (count, sb.ToString());
    }

    public string RenderTweaksIni(DirectorConfigState state)
    {
        var sb = new StringBuilder();
        sb.AppendLine("; Generated by Frost Compose Battlefield-Director Mod Config UI");
        foreach (var (section, keys) in TweaksLayout)
        {
            sb.Append('[').Append(section).AppendLine("]");
            foreach (string key in keys)
            {
                if (!state.Tweaks.TryGetValue(key, out var val)) continue;
                string formatted = val is bool b ? (b ? "1" : "0") : Convert.ToInt32(val, CultureInfo.InvariantCulture).ToString(CultureInfo.InvariantCulture);
                sb.Append(key).Append('=').AppendLine(formatted);
            }
            sb.AppendLine();
        }
        sb.AppendLine("[weapons]");
        var disabled = state.DisabledWeapons.Where(s => !string.IsNullOrWhiteSpace(s)).OrderBy(s => s, StringComparer.OrdinalIgnoreCase);
        sb.Append("disabled=").AppendLine(string.Join(",", disabled));
        return sb.ToString();
    }

    public string RenderSpotIni(DirectorConfigState state)
    {
        var sb = new StringBuilder();
        sb.AppendLine("[bf1bot]");
        foreach (string key in SpotKeys)
        {
            if (!state.Spot.TryGetValue(key, out var val)) continue;
            string formatted = val is bool b ? (b ? "1" : "0") : Convert.ToInt32(val, CultureInfo.InvariantCulture).ToString(CultureInfo.InvariantCulture);
            sb.Append(key).Append('=').AppendLine(formatted);
        }
        return sb.ToString();
    }

    public (bool Ok, string Message) SaveAndCompile(DirectorConfigState state)
    {
        Directory.CreateDirectory(PatchesDir);

        var (patchCount, patchesText) = CompilePatchesTable(state);
        string tweaksText = RenderTweaksIni(state);
        string spotText = RenderSpotIni(state);

        File.WriteAllText(Path.Combine(PatchesDir, "bf1bot_patches.txt"), patchesText, new UTF8Encoding(false));
        File.WriteAllText(Path.Combine(PatchesDir, "bf1bot_tweaks.ini"), tweaksText, new UTF8Encoding(false));
        File.WriteAllText(Path.Combine(PatchesDir, "bf1bot_spot.ini"), spotText, new UTF8Encoding(false));

        // Persist full structured state so module parameters round-trip cleanly
        var snapshot = new
        {
            modules = state.Modules,
            spot = state.Spot,
            tweaks = state.Tweaks,
            disabled_weapons = state.DisabledWeapons.OrderBy(s => s, StringComparer.OrdinalIgnoreCase).ToList()
        };
        File.WriteAllText(
            Path.Combine(PatchesDir, "director_state.json"),
            JsonSerializer.Serialize(snapshot, new JsonSerializerOptions { WriteIndented = true }),
            new UTF8Encoding(false));

        string configTxtNote = "";
        if (!string.IsNullOrWhiteSpace(GameDirectory) && Directory.Exists(GameDirectory))
        {
            string cfgPath = Path.Combine(GameDirectory, "config.txt");
            if (File.Exists(cfgPath))
            {
                SaveConfigTxt(cfgPath, state);
                configTxtNote = "，并已更新游戏目录 config.txt";
            }
        }

        return (true, $"已编译 {patchCount} 条热补丁并写入 patches/bf1bot_*.ini{configTxtNote}（下次启动游戏生效）");
    }

    public List<PresetSummary> ListPresets()
    {
        var list = new List<PresetSummary>();
        void Scan(string dir, bool isUser)
        {
            if (!Directory.Exists(dir)) return;
            foreach (string file in Directory.EnumerateFiles(dir, "*.json").OrderBy(f => f, StringComparer.OrdinalIgnoreCase))
            {
                try
                {
                    using var doc = JsonDocument.Parse(File.ReadAllText(file, Encoding.UTF8));
                    var root = doc.RootElement;
                    string name = root.TryGetProperty("name", out var n) ? (n.GetString() ?? Path.GetFileNameWithoutExtension(file)) : Path.GetFileNameWithoutExtension(file);
                    string desc = root.TryGetProperty("description", out var d) ? (d.GetString() ?? "") : "";
                    list.Add(new PresetSummary
                    {
                        Id = Path.GetFileNameWithoutExtension(file),
                        Name = name,
                        Description = desc,
                        FilePath = file,
                        IsUser = isUser
                    });
                }
                catch { /* ignore malformed preset */ }
            }
        }
        Scan(PresetsDir, isUser: false);
        Scan(UserPresetsDir, isUser: true);
        return list;
    }

    public DirectorConfigState LoadPreset(PresetSummary preset)
    {
        var state = new DirectorConfigState();
        if (File.Exists(preset.FilePath))
        {
            using var doc = JsonDocument.Parse(File.ReadAllText(preset.FilePath, Encoding.UTF8));
            if (doc.RootElement.TryGetProperty("config", out var cfg))
            {
                ApplyOverlayJson(state, cfg.GetRawText());
            }
        }
        LoadConfigTxt(state);
        return state;
    }

    public PresetSummary SaveUserPreset(string name, DirectorConfigState state)
    {
        Directory.CreateDirectory(UserPresetsDir);
        string slug = new string(name.ToLowerInvariant().Select(c => char.IsLetterOrDigit(c) ? c : '_').ToArray()).Trim('_');
        if (string.IsNullOrEmpty(slug)) slug = "preset_" + DateTime.Now.ToString("yyyyMMdd_HHmmss");
        string file = Path.Combine(UserPresetsDir, slug + ".json");
        var payload = new
        {
            name,
            description = $"保存于 {DateTime.Now:yyyy-MM-dd HH:mm}",
            config = new
            {
                modules = state.Modules,
                spot = state.Spot,
                tweaks = state.Tweaks,
                disabled_weapons = state.DisabledWeapons.OrderBy(s => s, StringComparer.OrdinalIgnoreCase).ToList()
            }
        };
        File.WriteAllText(file, JsonSerializer.Serialize(payload, new JsonSerializerOptions { WriteIndented = true }), new UTF8Encoding(false));
        return new PresetSummary { Id = slug, Name = name, FilePath = file, IsUser = true };
    }

    public List<WeaponCatalogItem> LoadWeaponCatalog(HashSet<string> disabledWeapons)
    {
        var list = new List<WeaponCatalogItem>();
        if (!File.Exists(EquipmentCatalogPath)) return list;
        var seen = new HashSet<string>(StringComparer.OrdinalIgnoreCase);

        void CollectArray(JsonElement arr, string category)
        {
            if (arr.ValueKind != JsonValueKind.Array) return;
            foreach (var item in arr.EnumerateArray())
            {
                if (!item.TryGetProperty("id", out var idEl)) continue;
                string id = idEl.GetString() ?? "";
                if (string.IsNullOrWhiteSpace(id) || !seen.Add(id)) continue;
                string nameCn = item.TryGetProperty("name_cn", out var cn) ? (cn.GetString() ?? id) : id;
                string shortName = item.TryGetProperty("short", out var sh) ? (sh.GetString() ?? "") : "";
                list.Add(new WeaponCatalogItem
                {
                    Id = id,
                    NameCn = nameCn,
                    ShortName = shortName,
                    Category = category,
                    IsDisabled = disabledWeapons.Contains(id)
                });
            }
        }

        try
        {
            using var doc = JsonDocument.Parse(File.ReadAllText(EquipmentCatalogPath, Encoding.UTF8));
            var root = doc.RootElement;
            if (root.TryGetProperty("shared", out var shared) && shared.ValueKind == JsonValueKind.Object)
            {
                foreach (var prop in shared.EnumerateObject())
                {
                    if (prop.Value.ValueKind == JsonValueKind.Array) CollectArray(prop.Value, $"通用 / {prop.Name}");
                }
            }
            if (root.TryGetProperty("classes", out var classes) && classes.ValueKind == JsonValueKind.Object)
            {
                foreach (var cls in classes.EnumerateObject())
                {
                    string clsLabel = cls.Value.TryGetProperty("name_cn", out var n) ? (n.GetString() ?? cls.Name) : cls.Name;
                    foreach (var prop in cls.Value.EnumerateObject())
                    {
                        if (prop.Value.ValueKind == JsonValueKind.Array) CollectArray(prop.Value, $"{clsLabel} / {prop.Name}");
                    }
                }
            }
        }
        catch { /* ignore malformed catalog */ }
        return list;
    }

    public string ReadRawConfigTxt()
    {
        if (string.IsNullOrWhiteSpace(GameDirectory)) return "(未检测到 BF1 游戏目录)";
        string path = Path.Combine(GameDirectory, "config.txt");
        return File.Exists(path) ? File.ReadAllText(path, Encoding.UTF8) : $"(未找到 {path})";
    }

    private void LoadConfigTxt(DirectorConfigState state)
    {
        if (string.IsNullOrWhiteSpace(GameDirectory)) return;
        string path = Path.Combine(GameDirectory, "config.txt");
        if (!File.Exists(path)) return;

        foreach (string raw in File.ReadAllLines(path, Encoding.UTF8))
        {
            string line = raw.Trim();
            if (string.IsNullOrEmpty(line) || line.StartsWith('#') || line.StartsWith(';')) continue;
            int eq = line.IndexOf('=');
            if (eq <= 0) continue;
            string k = line[..eq].Trim();
            string v = line[(eq + 1)..].Trim();

            if (k.Equals("Bots", StringComparison.OrdinalIgnoreCase)) state.ConfigTxtBots = v;
            else if (k.Equals("Mode", StringComparison.OrdinalIgnoreCase)) state.ConfigTxtMode = v;
            else if (k.Equals("EnableBayonet", StringComparison.OrdinalIgnoreCase)) state.ConfigTxtEnableBayonet = ParseBoolLoose(v);
            else if (k.Equals("OpsInitialTickets", StringComparison.OrdinalIgnoreCase)) state.ConfigTxtOpsInitialTickets = v;
            else if (k.Equals("OpsSectorRefill", StringComparison.OrdinalIgnoreCase)) state.ConfigTxtOpsSectorRefill = v;
            else if (k.Equals("OpsRetreatKillRefill", StringComparison.OrdinalIgnoreCase)) state.ConfigTxtOpsRetreatKillRefill = v;
            else if (state.ConfigTxtSwitches.ContainsKey(k)) state.ConfigTxtSwitches[k] = ParseBoolLoose(v);
        }
    }

    private static void SaveConfigTxt(string path, DirectorConfigState state)
    {
        var lines = File.ReadAllLines(path, Encoding.UTF8).ToList();
        var updates = new Dictionary<string, string>(StringComparer.OrdinalIgnoreCase);

        if (!string.IsNullOrWhiteSpace(state.ConfigTxtBots)) updates["Bots"] = state.ConfigTxtBots.Trim();
        if (!string.IsNullOrWhiteSpace(state.ConfigTxtMode)) updates["Mode"] = state.ConfigTxtMode.Trim();
        if (state.ConfigTxtEnableBayonet.HasValue) updates["EnableBayonet"] = state.ConfigTxtEnableBayonet.Value ? "true" : "false";
        if (!string.IsNullOrWhiteSpace(state.ConfigTxtOpsInitialTickets)) updates["OpsInitialTickets"] = state.ConfigTxtOpsInitialTickets.Trim();
        if (!string.IsNullOrWhiteSpace(state.ConfigTxtOpsSectorRefill)) updates["OpsSectorRefill"] = state.ConfigTxtOpsSectorRefill.Trim();
        if (!string.IsNullOrWhiteSpace(state.ConfigTxtOpsRetreatKillRefill)) updates["OpsRetreatKillRefill"] = state.ConfigTxtOpsRetreatKillRefill.Trim();
        foreach (var (k, v) in state.ConfigTxtSwitches)
        {
            if (v.HasValue) updates[k] = v.Value ? "true" : "false";
        }

        var written = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
        for (int i = 0; i < lines.Count; ++i)
        {
            string trimmed = lines[i].Trim();
            if (string.IsNullOrEmpty(trimmed) || trimmed.StartsWith('#') || trimmed.StartsWith(';')) continue;
            int eq = trimmed.IndexOf('=');
            if (eq <= 0) continue;
            string k = trimmed[..eq].Trim();
            if (updates.TryGetValue(k, out string? newVal))
            {
                lines[i] = $"{k}={newVal}";
                written.Add(k);
            }
        }
        foreach (var (k, v) in updates)
        {
            if (!written.Contains(k)) lines.Add($"{k}={v}");
        }
        File.WriteAllLines(path, lines, new UTF8Encoding(false));
    }

    private static void LoadTweaksIni(string path, DirectorConfigState state)
    {
        if (!File.Exists(path)) return;
        string section = "";
        foreach (string raw in File.ReadAllLines(path, Encoding.UTF8))
        {
            string line = raw.Trim();
            if (string.IsNullOrEmpty(line) || line.StartsWith(';') || line.StartsWith('#')) continue;
            if (line.StartsWith('[') && line.EndsWith(']')) { section = line[1..^1].Trim().ToLowerInvariant(); continue; }
            int eq = line.IndexOf('=');
            if (eq <= 0) continue;
            string k = line[..eq].Trim();
            string v = line[(eq + 1)..].Trim();

            if (section == "weapons" && k.Equals("disabled", StringComparison.OrdinalIgnoreCase))
            {
                state.DisabledWeapons.Clear();
                foreach (string tok in v.Split(',', StringSplitOptions.RemoveEmptyEntries | StringSplitOptions.TrimEntries))
                {
                    state.DisabledWeapons.Add(tok);
                }
                continue;
            }

            if (state.Tweaks.TryGetValue(k, out var existing))
            {
                if (existing is bool) state.Tweaks[k] = ParseBoolLoose(v);
                else if (int.TryParse(v, NumberStyles.Integer, CultureInfo.InvariantCulture, out int n)) state.Tweaks[k] = n;
            }
        }
    }

    private static void LoadSpotIni(string path, DirectorConfigState state)
    {
        if (!File.Exists(path)) return;
        foreach (string raw in File.ReadAllLines(path, Encoding.UTF8))
        {
            string line = raw.Trim();
            if (string.IsNullOrEmpty(line) || line.StartsWith(';') || line.StartsWith('#') || line.StartsWith('[')) continue;
            int eq = line.IndexOf('=');
            if (eq <= 0) continue;
            string k = line[..eq].Trim();
            string v = line[(eq + 1)..].Trim();
            if (state.Spot.TryGetValue(k, out var existing))
            {
                if (existing is bool) state.Spot[k] = ParseBoolLoose(v);
                else if (int.TryParse(v, NumberStyles.Integer, CultureInfo.InvariantCulture, out int n)) state.Spot[k] = n;
            }
        }
    }

    private static void ApplyOverlayJson(DirectorConfigState state, string json)
    {
        try
        {
            using var doc = JsonDocument.Parse(json);
            var root = doc.RootElement;
            if (root.TryGetProperty("modules", out var mods) && mods.ValueKind == JsonValueKind.Object)
            {
                foreach (var mProp in mods.EnumerateObject())
                {
                    if (!state.Modules.TryGetValue(mProp.Name, out var bag) || mProp.Value.ValueKind != JsonValueKind.Object) continue;
                    foreach (var p in mProp.Value.EnumerateObject())
                    {
                        if (!bag.TryGetValue(p.Name, out var def)) continue;
                        bag[p.Name] = CoerceJsonElement(p.Value, def);
                    }
                }
            }
            if (root.TryGetProperty("spot", out var spot) && spot.ValueKind == JsonValueKind.Object)
            {
                foreach (var p in spot.EnumerateObject())
                {
                    if (state.Spot.TryGetValue(p.Name, out var def)) state.Spot[p.Name] = CoerceJsonElement(p.Value, def);
                }
            }
            if (root.TryGetProperty("tweaks", out var tweaks) && tweaks.ValueKind == JsonValueKind.Object)
            {
                foreach (var p in tweaks.EnumerateObject())
                {
                    if (state.Tweaks.TryGetValue(p.Name, out var def)) state.Tweaks[p.Name] = CoerceJsonElement(p.Value, def);
                }
            }
            if (root.TryGetProperty("disabled_weapons", out var dw) && dw.ValueKind == JsonValueKind.Array)
            {
                state.DisabledWeapons.Clear();
                foreach (var item in dw.EnumerateArray())
                {
                    string? s = item.GetString();
                    if (!string.IsNullOrWhiteSpace(s)) state.DisabledWeapons.Add(s);
                }
            }
        }
        catch { /* keep defaults on malformed json */ }
    }

    private static object CoerceJsonElement(JsonElement el, object template)
    {
        return template switch
        {
            bool => el.ValueKind == JsonValueKind.True || (el.ValueKind == JsonValueKind.Number && el.GetInt32() != 0),
            int => el.ValueKind == JsonValueKind.Number ? (int)Math.Round(el.GetDouble()) : template,
            double => el.ValueKind == JsonValueKind.Number ? el.GetDouble() : template,
            string => el.ValueKind == JsonValueKind.String ? (el.GetString() ?? "") : el.ToString(),
            _ => template
        };
    }

    private static bool ShouldOmitRow(string module, uint rva, Dictionary<string, object> bag, DirectorConfigState state) => module switch
    {
        "grenades" => state.GetString(bag, "contact_mode", "fast") != "fast" && (rva == 0x11D2D5 || rva == 0x11D2CB),
        "support" => !state.GetBool(bag, "remove_heal_score_bias", true) && rva == 0x11EFED,
        "mortar_nerf" => !state.GetBool(bag, "disable_auto_refill", true) && rva == 0x8E74A,
        "fixed_weapons" => !state.GetBool(bag, "allow_heavy_mg", true) && rva is 0x6C9D4 or 0x6CC15 or 0xD23BE or 0x83DC0,
        "stuck_recovery" => !state.GetBool(bag, "prefer_lateral_detour", true) && rva is 0x13DD3C or 0x13DD47,
        _ => false
    };

    private static void WriteOperand(byte[] bytes, OperandSpec op, object rawVal)
    {
        switch (op.Format)
        {
            case "i8":
                bytes[op.Offset] = unchecked((byte)(sbyte)Convert.ToInt32(rawVal, CultureInfo.InvariantCulture));
                break;
            case "u32":
                BinaryPrimitives.WriteUInt32LittleEndian(bytes.AsSpan(op.Offset, 4), Convert.ToUInt32(rawVal, CultureInfo.InvariantCulture));
                break;
            case "f32":
                double d = Convert.ToDouble(rawVal, CultureInfo.InvariantCulture);
                float f = (float)(op.Squared ? d * d : d);
                BinaryPrimitives.WriteSingleLittleEndian(bytes.AsSpan(op.Offset, 4), f);
                break;
        }
    }

    private static uint ParseRva(string s)
    {
        string clean = s.Trim();
        if (clean.StartsWith("0x", StringComparison.OrdinalIgnoreCase)) clean = clean[2..];
        return uint.Parse(clean, NumberStyles.HexNumber, CultureInfo.InvariantCulture);
    }

    private static byte[] ParseHexBytes(string hex)
    {
        string[] parts = hex.Split([' ', '\t', ','], StringSplitOptions.RemoveEmptyEntries);
        byte[] outBytes = new byte[parts.Length];
        for (int i = 0; i < parts.Length; ++i)
        {
            outBytes[i] = byte.Parse(parts[i], NumberStyles.HexNumber, CultureInfo.InvariantCulture);
        }
        return outBytes;
    }

    private static string FormatHexBytes(byte[] bytes)
        => string.Join(" ", bytes.Select(b => b.ToString("X2", CultureInfo.InvariantCulture)));

    private static bool ParseBoolLoose(string s)
        => s.Equals("1", StringComparison.Ordinal) || s.Equals("true", StringComparison.OrdinalIgnoreCase);
}
