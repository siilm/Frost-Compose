using System.Text.Json.Serialization;

namespace FrostCompose.App.Models;

public sealed class EngineTickStatusDto
{
    [JsonPropertyName("active")] public bool Active { get; set; }
    [JsonPropertyName("hooked")] public bool Hooked { get; set; }
    [JsonPropertyName("tick_source")] public string TickSource { get; set; } = "";
    [JsonPropertyName("tick_count")] public long TickCount { get; set; }
    [JsonPropertyName("thread_id")] public int ThreadId { get; set; }
    [JsonPropertyName("last_dt_ms")] public double LastDtMs { get; set; }
    [JsonPropertyName("level_transitions")] public long LevelTransitions { get; set; }
    [JsonPropertyName("queue_pending")] public int QueuePending { get; set; }
}

public sealed class RuntimeStatusDto
{
    [JsonPropertyName("version")] public string Version { get; set; } = "";
    [JsonPropertyName("stage")] public string Stage { get; set; } = "";
    [JsonPropertyName("render_ready")] public bool RenderReady { get; set; }
    [JsonPropertyName("instance_id")] public string InstanceId { get; set; } = "";
    [JsonPropertyName("host_profile")] public string HostProfile { get; set; } = "";
    [JsonPropertyName("host_build")] public string HostBuild { get; set; } = "";
    [JsonPropertyName("datapack_version")] public string DatapackVersion { get; set; } = "";
    [JsonPropertyName("runtime_profile")] public string RuntimeProfile { get; set; } = "";
    [JsonPropertyName("dedicated_mode")] public bool DedicatedMode { get; set; }
    [JsonPropertyName("ipc_pipe")] public string IpcPipe { get; set; } = "";
    [JsonPropertyName("pid")] public int Pid { get; set; }
    [JsonPropertyName("module")] public string Module { get; set; } = "";
    [JsonPropertyName("module_path")] public string ModulePath { get; set; } = "";
    [JsonPropertyName("file_size")] public long FileSize { get; set; }
    [JsonPropertyName("sha256")] public string Sha256 { get; set; } = "";
    [JsonPropertyName("time_date_stamp")] public string TimeDateStamp { get; set; } = "";
    [JsonPropertyName("image_base")] public string ImageBase { get; set; } = "";
    [JsonPropertyName("size_of_image")] public string SizeOfImage { get; set; } = "";
    [JsonPropertyName("active_hooks")] public int ActiveHooks { get; set; }
    [JsonPropertyName("loaded_mods")] public int LoadedMods { get; set; }
    [JsonPropertyName("rtti_probed")] public bool RttiProbed { get; set; }
    [JsonPropertyName("rtti_type_count")] public int RttiTypeCount { get; set; }
    [JsonPropertyName("engine_tick")] public EngineTickStatusDto? EngineTick { get; set; }
    [JsonPropertyName("log_path")] public string LogPath { get; set; } = "";
}

public sealed class CameraPoseDto
{
    [JsonPropertyName("valid")] public bool Valid { get; set; }
    [JsonPropertyName("pos")] public double[] Pos { get; set; } = [0, 0, 0];
    [JsonPropertyName("forward")] public double[] Forward { get; set; } = [0, 0, -1];
    [JsonPropertyName("fov_deg")] public double FovDeg { get; set; }
}

public sealed class WorldStatusDto
{
    [JsonPropertyName("ready")] public bool Ready { get; set; }
    [JsonPropertyName("camera_hooked")] public bool CameraHooked { get; set; }
    [JsonPropertyName("world_view_hooked")] public bool WorldViewHooked { get; set; }
    [JsonPropertyName("hooked_frames")] public long HookedFrames { get; set; }
    [JsonPropertyName("level_name")] public string LevelName { get; set; } = "";
    [JsonPropertyName("screen")] public int[] Screen { get; set; } = [0, 0];
    [JsonPropertyName("client_game_context")] public string ClientGameContext { get; set; } = "";
    [JsonPropertyName("client_level")] public string ClientLevel { get; set; } = "";
    [JsonPropertyName("client_game_world")] public string ClientGameWorld { get; set; } = "";
    [JsonPropertyName("camera")] public CameraPoseDto Camera { get; set; } = new();
}

public sealed class CameraStatusDto
{
    [JsonPropertyName("render_hooked")] public bool RenderHooked { get; set; }
    [JsonPropertyName("world_view_hooked")] public bool WorldViewHooked { get; set; }
    [JsonPropertyName("override_active")] public bool OverrideActive { get; set; }
    [JsonPropertyName("input_suppressed")] public bool InputSuppressed { get; set; }
    [JsonPropertyName("hooked_frames")] public long HookedFrames { get; set; }
    [JsonPropertyName("override_pos")] public double[] OverridePos { get; set; } = [0, 0, 0];
    [JsonPropertyName("override_forward")] public double[] OverrideForward { get; set; } = [0, 0, -1];
    [JsonPropertyName("override_fov_deg")] public double OverrideFovDeg { get; set; }
}

public sealed class RayCastResultDto
{
    [JsonPropertyName("ok")] public bool Ok { get; set; }
    [JsonPropertyName("hit")] public bool Hit { get; set; }
    [JsonPropertyName("hit_pos")] public double[] HitPos { get; set; } = [0, 0, 0];
    [JsonPropertyName("hit_normal")] public double[] HitNormal { get; set; } = [0, 1, 0];
    [JsonPropertyName("distance")] public double Distance { get; set; }
    [JsonPropertyName("entity")] public string Entity { get; set; } = "";
    [JsonPropertyName("entity_type")] public string EntityType { get; set; } = "";
    [JsonPropertyName("entity_data")] public string EntityData { get; set; } = "";
}

public sealed class EntityItemDto
{
    [JsonPropertyName("va")] public string Va { get; set; } = "";
    [JsonPropertyName("type")] public string Type { get; set; } = "";
    [JsonPropertyName("data_type")] public string DataType { get; set; } = "";
    [JsonPropertyName("asset")] public string Asset { get; set; } = "";
    [JsonPropertyName("has_pos")] public bool HasPos { get; set; }
    [JsonPropertyName("pos")] public double[] Pos { get; set; } = [0, 0, 0];
    [JsonPropertyName("health")] public double Health { get; set; }
    [JsonPropertyName("max_health")] public double MaxHealth { get; set; }
    [JsonPropertyName("alive")] public bool Alive { get; set; }

    public string PosFormatted => Pos.Length >= 3 ? $"({Pos[0]:F2}, {Pos[1]:F2}, {Pos[2]:F2})" : "-";
    public string HealthFormatted => MaxHealth > 0 ? $"{Health:F0}/{MaxHealth:F0}" : "-";
}

public sealed class ListEntitiesResponseDto
{
    [JsonPropertyName("class")] public string ClassName { get; set; } = "";
    [JsonPropertyName("count")] public int Count { get; set; }
    [JsonPropertyName("entities")] public List<EntityItemDto> Entities { get; set; } = [];
}

public sealed class NearbyObjectDto
{
    [JsonPropertyName("va")] public string Va { get; set; } = "";
    [JsonPropertyName("class")] public string EntityClass { get; set; } = "";
    [JsonPropertyName("asset")] public string Asset { get; set; } = "";
    [JsonPropertyName("pos")] public double[] Pos { get; set; } = [0, 0, 0];
    [JsonPropertyName("distance")] public double Distance { get; set; }
    [JsonPropertyName("active")] public bool Active { get; set; }
    [JsonPropertyName("has_physics")] public bool HasPhysics { get; set; }
    [JsonPropertyName("physics_in_world")] public bool PhysicsInWorld { get; set; }
    [JsonPropertyName("mesh_model")] public string MeshModel { get; set; } = "";
    [JsonPropertyName("group_index")] public int GroupIndex { get; set; }

    public string PosFormatted => Pos.Length >= 3 ? $"({Pos[0]:F2}, {Pos[1]:F2}, {Pos[2]:F2})" : "-";
    public string PhysicsBadge => !HasPhysics ? "None" : (PhysicsInWorld ? "Active" : "Disabled");
    public string ShortAsset
    {
        get
        {
            if (string.IsNullOrEmpty(Asset)) return "-";
            int idx = Asset.LastIndexOf('/');
            return idx >= 0 && idx + 1 < Asset.Length ? Asset[(idx + 1)..] : Asset;
        }
    }
}

public sealed class InspectNearbyResponseDto
{
    [JsonPropertyName("count")] public int Count { get; set; }
    [JsonPropertyName("objects")] public List<NearbyObjectDto> Objects { get; set; } = [];
}

public sealed class WorldRuleDto
{
    [JsonPropertyName("id")] public long Id { get; set; }
    [JsonPropertyName("action")] public string Action { get; set; } = "";
    [JsonPropertyName("class")] public string EntityClass { get; set; } = "";
    [JsonPropertyName("match_asset")] public string MatchAsset { get; set; } = "";
    [JsonPropertyName("replace_asset")] public string ReplaceAsset { get; set; } = "";
    [JsonPropertyName("has_bounds")] public bool HasBounds { get; set; }
}

public sealed class WorldRuleListResponseDto
{
    [JsonPropertyName("count")] public int Count { get; set; }
    [JsonPropertyName("mutated_entities")] public int MutatedEntities { get; set; }
    [JsonPropertyName("rules")] public List<WorldRuleDto> Rules { get; set; } = [];
}

public sealed class LoadedModDto
{
    [JsonPropertyName("name")] public string Name { get; set; } = "";
    [JsonPropertyName("path")] public string Path { get; set; } = "";
    public string SourceTag { get; set; } = "Loaded";
    public bool IsLoaded { get; set; } = true;
}

public sealed class ListModsResponseDto
{
    [JsonPropertyName("count")] public int Count { get; set; }
    [JsonPropertyName("mods")] public List<LoadedModDto> Mods { get; set; } = [];
}

public sealed class LoadedMeshDto
{
    [JsonPropertyName("name")] public string Name { get; set; } = "";
    [JsonPropertyName("mesh_set")] public string MeshSet { get; set; } = "";
    [JsonPropertyName("variation")] public string Variation { get; set; } = "";
    [JsonPropertyName("hash")] public string Hash { get; set; } = "";
    [JsonPropertyName("mesh_type")] public string MeshType { get; set; } = "";
    [JsonPropertyName("bones")] public int Bones { get; set; }
    [JsonPropertyName("lods")] public int Lods { get; set; }

    public string ShortName
    {
        get
        {
            if (string.IsNullOrEmpty(Name)) return "-";
            int idx = Name.LastIndexOf('/');
            return idx >= 0 && idx + 1 < Name.Length ? Name[(idx + 1)..] : Name;
        }
    }
}

public sealed class AssetListMeshesResponseDto
{
    [JsonPropertyName("count")] public int Count { get; set; }
    [JsonPropertyName("meshes")] public List<LoadedMeshDto> Meshes { get; set; } = [];
}

public sealed class WeaponSlotDto
{
    [JsonPropertyName("mesh")] public string Mesh { get; set; } = "";
    [JsonPropertyName("mesh_set")] public string MeshSet { get; set; } = "";
    [JsonPropertyName("variation")] public string Variation { get; set; } = "";
    [JsonPropertyName("bones")] public int Bones { get; set; }
}

public sealed class SoldierWeaponDto
{
    [JsonPropertyName("va")] public string Va { get; set; } = "";
    [JsonPropertyName("active")] public bool Active { get; set; }
    [JsonPropertyName("name")] public string Name { get; set; } = "";
    [JsonPropertyName("blueprint")] public string Blueprint { get; set; } = "";
    [JsonPropertyName("slots_1p")] public List<WeaponSlotDto> Slots1P { get; set; } = [];
    [JsonPropertyName("slots_3p")] public List<WeaponSlotDto> Slots3P { get; set; } = [];

    public string ActiveBadge => Active ? "● 手持" : "";
    public string Primary1PMesh => Slots1P.Count > 0 ? ShortOf(Slots1P[0].Mesh) : "-";
    public string Primary3PMesh => Slots3P.Count > 0 ? ShortOf(Slots3P[0].Mesh) : "-";
    public int Bones1P => Slots1P.Count > 0 ? Slots1P[0].Bones : 0;

    private static string ShortOf(string s)
    {
        if (string.IsNullOrEmpty(s)) return "-";
        int idx = s.LastIndexOf('/');
        return idx >= 0 && idx + 1 < s.Length ? s[(idx + 1)..] : s;
    }
}

public sealed class SoldierPartDto
{
    [JsonPropertyName("index")] public int Index { get; set; }
    [JsonPropertyName("asset")] public string Asset { get; set; } = "";
    [JsonPropertyName("mesh")] public string Mesh { get; set; } = "";
    [JsonPropertyName("mesh_set")] public string MeshSet { get; set; } = "";
    [JsonPropertyName("variation")] public string Variation { get; set; } = "";
    [JsonPropertyName("mesh_type")] public string MeshType { get; set; } = "";
    [JsonPropertyName("bones")] public int Bones { get; set; }
    [JsonPropertyName("handle")] public long Handle { get; set; }

    public string ShortAsset => ShortOf(Asset);
    public string ShortMesh => ShortOf(Mesh);

    private static string ShortOf(string s)
    {
        if (string.IsNullOrEmpty(s)) return "-";
        int idx = s.LastIndexOf('/');
        return idx >= 0 && idx + 1 < s.Length ? s[(idx + 1)..] : s;
    }
}

public sealed class SoldierAssetsSnapshotDto
{
    [JsonPropertyName("soldier")] public string Soldier { get; set; } = "";
    [JsonPropertyName("active_weapon")] public string ActiveWeapon { get; set; } = "";
    [JsonPropertyName("customization")] public string Customization { get; set; } = "";
    [JsonPropertyName("part_count")] public int PartCount { get; set; }
    [JsonPropertyName("part_capacity")] public int PartCapacity { get; set; }
    [JsonPropertyName("parts")] public List<SoldierPartDto> Parts { get; set; } = [];
    [JsonPropertyName("weapons")] public List<SoldierWeaponDto> Weapons { get; set; } = [];
}

public sealed class SuperBundleListDto
{
    [JsonPropertyName("count")] public int Count { get; set; }
    [JsonPropertyName("superbundles")] public List<string> SuperBundles { get; set; } = [];
    [JsonPropertyName("mounted")] public List<string> Mounted { get; set; } = [];
}

public sealed class SuperBundleRow
{
    public string Name { get; set; } = "";
    public bool IsMounted { get; set; }
    public string StatusBadge => IsMounted ? "已挂载" : "未挂载";
}

public sealed class WorldMeshDto
{
    [JsonPropertyName("asset")] public string Asset { get; set; } = "";
    [JsonPropertyName("class")] public string EntityClass { get; set; } = "";
    [JsonPropertyName("mesh_model")] public string MeshModel { get; set; } = "";
    [JsonPropertyName("mesh_asset")] public string MeshAsset { get; set; } = "";
    [JsonPropertyName("instances")] public int Instances { get; set; }
}

public sealed class WorldListMeshesResponseDto
{
    [JsonPropertyName("count")] public int Count { get; set; }
    [JsonPropertyName("meshes")] public List<WorldMeshDto> Meshes { get; set; } = [];
}

public sealed record ActivityLogEntry(string Timestamp, string Level, string Message);

public sealed class RuntimeModDiagnosticEntryDto
{
    [JsonPropertyName("id")] public string Id { get; set; } = "";
    [JsonPropertyName("version")] public string Version { get; set; } = "";
    [JsonPropertyName("stage")] public string Stage { get; set; } = "";
    [JsonPropertyName("priority")] public int Priority { get; set; }
    [JsonPropertyName("load_order")] public int LoadOrder { get; set; } = -1;
    [JsonPropertyName("state")] public string State { get; set; } = "";
    [JsonPropertyName("network_tier")] public string NetworkTier { get; set; } = "";
    [JsonPropertyName("package_sha256")] public string PackageSha256 { get; set; } = "";
    [JsonPropertyName("has_gameplay_config")] public bool HasGameplayConfig { get; set; }
    [JsonPropertyName("gameplay_config_sha256")] public string GameplayConfigSha256 { get; set; } = "";
    [JsonPropertyName("yielded_to")] public string YieldedTo { get; set; } = "";
    [JsonPropertyName("reason")] public string Reason { get; set; } = "";
    [JsonPropertyName("claimed_resources")] public List<string> ClaimedResources { get; set; } = [];
}

public sealed class RuntimeConflictEntryDto
{
    [JsonPropertyName("severity")] public string Severity { get; set; } = "";
    [JsonPropertyName("kind")] public string Kind { get; set; } = "";
    [JsonPropertyName("mod_a")] public string ModA { get; set; } = "";
    [JsonPropertyName("mod_b")] public string ModB { get; set; } = "";
    [JsonPropertyName("resource")] public string Resource { get; set; } = "";
    [JsonPropertyName("action_taken")] public string ActionTaken { get; set; } = "";
    [JsonPropertyName("message")] public string Message { get; set; } = "";
}

public sealed class ModDiagnosticsResponseDto
{
    [JsonPropertyName("stage_completed")] public string StageCompleted { get; set; } = "none";
    [JsonPropertyName("force_launched")] public bool ForceLaunched { get; set; }
    [JsonPropertyName("has_fatal_errors")] public bool HasFatalErrors { get; set; }
    [JsonPropertyName("has_semantic_conflicts")] public bool HasSemanticConflicts { get; set; }
    [JsonPropertyName("mods")] public List<RuntimeModDiagnosticEntryDto> Mods { get; set; } = [];
    [JsonPropertyName("conflicts")] public List<RuntimeConflictEntryDto> Conflicts { get; set; } = [];
}
