using System.Buffers.Binary;
using System.IO;
using System.IO.Compression;
using System.IO.Pipes;
using System.Text;
using System.Text.Json;
using FrostCompose.App.Models;
using FrostCompose.App.Services;
using FrostCompose.App.Views;
using FrostCompose.ModUI.Contracts;

int passed = 0;
int failed = 0;

void Assert(bool condition, string message)
{
    if (!condition) throw new InvalidOperationException("Assertion failed: " + message);
}

async Task RunTestAsync(string name, Func<Task> body)
{
    try
    {
        await body();
        passed++;
        Console.WriteLine($"[PASS] {name}");
    }
    catch (Exception ex)
    {
        failed++;
        Console.WriteLine($"[FAIL] {name}: {ex.Message}");
    }
}

await RunTestAsync("BuildRequestJson_NoParams", () =>
{
    string json = FrostIpcClient.BuildRequestJson(7, "status");
    using var doc = JsonDocument.Parse(json);
    Assert(doc.RootElement.GetProperty("jsonrpc").GetString() == "2.0", "jsonrpc");
    Assert(doc.RootElement.GetProperty("id").GetInt32() == 7, "id");
    Assert(doc.RootElement.GetProperty("method").GetString() == "status", "method");
    Assert(!doc.RootElement.TryGetProperty("params", out _), "no params");
    return Task.CompletedTask;
});

await RunTestAsync("BuildRequestJson_ObjectAndRawJsonParams", () =>
{
    string j1 = FrostIpcClient.BuildRequestJson(1, "asset_load_bundle", new { bundle = "weapons/gewehr98_1p_bpb", compartment = 3 });
    using (var d1 = JsonDocument.Parse(j1))
    {
        var p = d1.RootElement.GetProperty("params");
        Assert(p.GetProperty("bundle").GetString() == "weapons/gewehr98_1p_bpb", "bundle param");
        Assert(p.GetProperty("compartment").GetInt32() == 3, "compartment param");
    }

    string j2 = FrostIpcClient.BuildRequestJson(2, "list_entities", "{\"class\":\"ClientSoldierEntity\",\"max\":16}");
    using (var d2 = JsonDocument.Parse(j2))
    {
        var p = d2.RootElement.GetProperty("params");
        Assert(p.GetProperty("class").GetString() == "ClientSoldierEntity", "raw json class");
        Assert(p.GetProperty("max").GetInt32() == 16, "raw json max");
    }
    return Task.CompletedTask;
});

await RunTestAsync("EncodeFrame_Exact4ByteLEPrefix", () =>
{
    string payload = "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"ping\"}";
    byte[] frame = FrostIpcClient.EncodeFrame(payload);
    byte[] expectedBody = Encoding.UTF8.GetBytes(payload);
    Assert(frame.Length == 4 + expectedBody.Length, "frame length");
    uint len = BinaryPrimitives.ReadUInt32LittleEndian(frame.AsSpan(0, 4));
    Assert(len == (uint)expectedBody.Length, "LE uint32 header");
    Assert(Encoding.UTF8.GetString(frame, 4, (int)len) == payload, "payload matches");
    return Task.CompletedTask;
});

await RunTestAsync("ParseResponse_SuccessErrorAndMalformed", () =>
{
    var ok = FrostIpcClient.ParseResponse("{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":{\"pong\":true}}");
    Assert(ok.Ok && ok.Result is not null && ok.Result.Value.GetProperty("pong").GetBoolean(), "ok response");

    var err = FrostIpcClient.ParseResponse("{\"jsonrpc\":\"2.0\",\"id\":1,\"error\":{\"code\":-32601,\"message\":\"Method not found\"}}");
    Assert(!err.Ok && err.ErrorMessage == "Method not found", "error response");

    var bad = FrostIpcClient.ParseResponse("not json");
    Assert(!bad.Ok && bad.ErrorMessage.Contains("JSON parse error"), "malformed json");
    return Task.CompletedTask;
});

await RunTestAsync("NamedPipeLoopback_RoundTripRuntimeStatus", async () =>
{
    string testPipe = $"FrostCompose_Test_{Guid.NewGuid():N}";
    var serverReady = new TaskCompletionSource(TaskCreationOptions.RunContinuationsAsynchronously);

    var serverTask = Task.Run(async () =>
    {
        using var server = new NamedPipeServerStream(testPipe, PipeDirection.InOut, 1, PipeTransmissionMode.Byte, PipeOptions.Asynchronous);
        serverReady.SetResult();
        await server.WaitForConnectionAsync();

        byte[] lenBuf = new byte[4];
        bool okLen = await FrostIpcClient.ReadExactAsync(server, lenBuf, 4, CancellationToken.None);
        Assert(okLen, "server read len");
        uint reqLen = BinaryPrimitives.ReadUInt32LittleEndian(lenBuf);
        byte[] bodyBuf = new byte[reqLen];
        bool okBody = await FrostIpcClient.ReadExactAsync(server, bodyBuf, (int)reqLen, CancellationToken.None);
        Assert(okBody, "server read body");

        using var reqDoc = JsonDocument.Parse(Encoding.UTF8.GetString(bodyBuf));
        Assert(reqDoc.RootElement.GetProperty("method").GetString() == "status", "server saw status");
        int reqId = reqDoc.RootElement.GetProperty("id").GetInt32();

        string respJson =
            $"{{\"jsonrpc\":\"2.0\",\"id\":{reqId},\"result\":{{" +
            "\"version\":\"0.5.0\",\"pid\":4321,\"module\":\"BF1OFFLINE.exe\"," +
            "\"sha256\":\"abcdef0123456789\",\"image_base\":\"0x140000000\"," +
            "\"active_hooks\":2,\"rtti_probed\":true,\"rtti_type_count\":14473}}";
        byte[] respFrame = FrostIpcClient.EncodeFrame(respJson);
        await server.WriteAsync(respFrame);
        await server.FlushAsync();
    });

    await serverReady.Task;
    using var client = new FrostIpcClient(testPipe);
    var res = await client.CallAsync<RuntimeStatusDto>("status", connectTimeoutMs: 2000, ioTimeoutMs: 3000);
    await serverTask;

    Assert(res.Ok && res.Value is not null, $"call failed: {res.Error}");
    Assert(res.Value!.Version == "0.5.0", "version");
    Assert(res.Value.Pid == 4321, "pid");
    Assert(res.Value.RttiTypeCount == 14473, "rtti_type_count");
    Assert(res.Value.ActiveHooks == 2, "active_hooks");
});

await RunTestAsync("DtoDeserialization_WorldAndAssetSnapshots", () =>
{
    var ws = JsonSerializer.Deserialize<WorldStatusDto>(
        "{\"ready\":true,\"camera_hooked\":true,\"hooked_frames\":1200,\"level_name\":\"Levels/MP/MP_Amiens/MP_Amiens\"," +
        "\"screen\":[2560,1440],\"camera\":{\"valid\":true,\"pos\":[1.5,2.5,3.5],\"forward\":[0,0,-1],\"fov_deg\":70.0}}");
    Assert(ws is not null && ws.Ready && ws.LevelName.Contains("MP_Amiens") && ws.Screen[0] == 2560, "WorldStatusDto");

    var snap = JsonSerializer.Deserialize<SoldierAssetsSnapshotDto>(
        "{\"soldier\":\"0x1234\",\"part_count\":5,\"part_capacity\":8," +
        "\"parts\":[{\"index\":0,\"asset\":\"Characters/Head\",\"mesh\":\"Characters/GermanHead_Mesh\",\"mesh_type\":\"Skinned\",\"bones\":197}]," +
        "\"weapons\":[{\"va\":\"0x5678\",\"active\":true,\"name\":\"MP18\",\"slots_1p\":[{\"mesh\":\"Weapons/MP18_1P\",\"bones\":12}]}]}");
    Assert(snap is not null && snap.Parts.Count == 1 && snap.Parts[0].ShortMesh == "GermanHead_Mesh", "SoldierPartDto");
    Assert(snap!.Weapons.Count == 1 && snap.Weapons[0].ActiveBadge.Contains("手持") && snap.Weapons[0].Primary1PMesh == "MP18_1P", "SoldierWeaponDto");
    return Task.CompletedTask;
});

await RunTestAsync("Tools_RequireExactGameInstance", async () =>
{
    var target = new GameInstance(123, DateTime.UtcNow, @"C:\Test\host.exe", @"C:\Test\host.exe");
    Assert(target.Matches(target), "valid offline instance");
    Assert(LauncherService.IsWorkspaceHost(@"C:\Test\state\v3\runtime\0123456789abcdef0123456789abcdef\host.exe", target.ExecutablePath, @"C:\Test\state\v3"), "staged host");
    Assert(!LauncherService.IsWorkspaceHost(@"C:\Test\other\0123456789abcdef0123456789abcdef\host.exe", target.ExecutablePath, @"C:\Test\state\v3"), "foreign workspace");
    var vanilla = target with { ExecutablePath = @"C:\Test\bf1.exe" };
    Assert(vanilla.Matches(vanilla), "valid vanilla instance");
    Assert(!target.Matches(vanilla), "changed executable");
    Assert(!target.Matches(target with { Pid = 124 }), "different PID");
    Assert(!target.Matches(target with { StartedUtc = target.StartedUtc.AddSeconds(1) }), "recycled PID");
    var other = target with { ExecutablePath = @"C:\Test\other.exe" };
    Assert(!other.Matches(other), "other apps excluded");
    var missing = target with { ExecutablePath = "" };
    Assert(!missing.Matches(missing), "reject missing path");
    Assert(LauncherService.FindGameInstances().All(g => g.Matches(g)), "enumeration filters unknown instances");
    try { await LauncherService.StopGameAsync(target with { Pid = int.MaxValue }); }
    catch (ArgumentException) { return; }
    throw new Exception("Expected unavailable process to be rejected");
});

await RunTestAsync("LauncherService_DiscoverRepoRoot", () =>
{
    string root = LauncherService.DiscoverRepoRoot(AppContext.BaseDirectory);
    Assert(File.Exists(Path.Combine(root, "scripts", "build.py")), $"Could not locate repo root from {AppContext.BaseDirectory} (got {root})");
    return Task.CompletedTask;
});

await RunTestAsync("ModRegistry_Tier1SchemaProvider", () =>
{
    string root = LauncherService.DiscoverRepoRoot(AppContext.BaseDirectory);
    var reg = new ModRegistryService(root);
    var fakeMod = new ModPackageItem
    {
        Id = "sample-schema",
        Name = "Sample Schema Mod",
        ModDirectory = Path.GetTempPath(),
        Manifest = new ModManifestDto
        {
            Id = "sample-schema",
            Name = "Sample Schema Mod",
            ConfigSchema =
            [
                new ConfigSchemaSectionDto
                {
                    Id = "general",
                    Title = "General",
                    Fields = [new ConfigSchemaFieldDto { Key = "speed", Label = "Speed", Type = "float", Min = 1, Max = 50 }]
                }
            ]
        }
    };
    var (ok, provider, err) = reg.CreateConfigProvider(fakeMod);
    Assert(ok && provider is SchemaConfigProvider, $"Expected SchemaConfigProvider, got error={err}");
    return Task.CompletedTask;
});

await RunTestAsync("ModRegistry_SelfContainedManifestDiscoveryAndYield", () =>
{
    // Pure framework unit test using an isolated temp workspace (zero dependency on repo mods/)
    string tmpRoot = Path.Combine(Path.GetTempPath(), "fc_reg_test_" + Guid.NewGuid().ToString("N")[..8]);
    try
    {
        string tmpMods = Path.Combine(tmpRoot, "mods");
        Directory.CreateDirectory(Path.Combine(tmpMods, "mod-offline-host"));
        Directory.CreateDirectory(Path.Combine(tmpMods, "mod-relaunch-host"));
        Directory.CreateDirectory(Path.Combine(tmpMods, "sample-schema-mod"));

        File.WriteAllText(Path.Combine(tmpMods, "mod-offline-host", "mod.json"), """
        {
          "schema_version": 4,
          "id": "mod-offline-host",
          "name": "Offline Host",
          "version": "1.0.0",
          "target_host_build": "5161504",
          "target_host_profiles": ["bf1_no_drm_5161504"],
          "runtime_dll": "fc_mod_offline_host.dll",
          "load_stage": "early",
          "enabled_by_default": true,
          "network": { "side": "both", "scope": "gameplay_shared", "sync_config": false },
          "capabilities": [
            { "name": "bf1.offline_host", "mode": "replace" }
          ],
          "compatible_with": [
            {
              "mod": "mod-relaunch-host",
              "version": ">=1.0.0",
              "on": ["cap:bf1.offline_host"],
              "mode": "yield",
              "note": "yielded to mod-relaunch-host"
            }
          ]
        }
        """);
        File.WriteAllText(Path.Combine(tmpMods, "mod-relaunch-host", "mod.json"), """
        {
          "schema_version": 4,
          "id": "mod-relaunch-host",
          "name": "Relaunch Host",
          "version": "1.0.0",
          "target_host_build": "5161504",
          "target_host_profiles": ["bf1_no_drm_5161504"],
          "runtime_dll": "fc_mod_relaunch_host.dll",
          "load_stage": "early",
          "enabled_by_default": false,
          "network": { "side": "both", "scope": "gameplay_shared", "sync_config": false },
          "capabilities": [
            { "name": "bf1.offline_host", "mode": "replace" }
          ]
        }
        """);
        File.WriteAllText(Path.Combine(tmpMods, "sample-schema-mod", "mod.json"), """
        {
          "schema_version": 4,
          "id": "sample-schema-mod",
          "name": "Sample Schema",
          "version": "1.0.0",
          "target_host_build": "5161504",
          "target_host_profiles": ["bf1_no_drm_5161504"],
          "runtime_dll": "sample.dll",
          "load_stage": "runtime",
          "enabled_by_default": false,
          "network": { "side": "client_only", "scope": "client_tool", "sync_config": false },
          "config_file": "defaults/config.json",
          "config_schema": [
            {
              "id": "general",
              "title": "General",
              "fields": [
                { "key": "enabled", "label": "Enabled", "type": "bool", "default": true }
              ]
            }
          ]
        }
        """);

        var tmpReg = new ModRegistryService(tmpRoot);
        var d1 = tmpReg.DiscoverAllMods([]);
        Assert(d1.Count == 3, $"Expected 3 synthetic mods, got {d1.Count}");

        var b1 = d1.First(m => m.Id == "mod-offline-host");
        Assert(b1.LoadStage == "early", $"expected early stage, got {b1.LoadStage}");
        Assert(b1.IsEnabled && !b1.IsAutoYielded, $"Expected active by default, badge={b1.StatusBadge}");

        var s1 = d1.First(m => m.Id == "sample-schema-mod");
        Assert(s1.ConfigModeBadge == "Schema", $"Expected Schema badge, got {s1.ConfigModeBadge}");
        var (sOk, sProv, sErr) = tmpReg.CreateConfigProvider(s1);
        Assert(sOk && sProv is SchemaConfigProvider, $"Schema provider failed: {sErr}");

        tmpReg.SaveEnabledModIds(["mod-offline-host", "mod-relaunch-host"]);
        var d2 = tmpReg.DiscoverAllMods([]);
        var b2 = d2.First(m => m.Id == "mod-offline-host");
        Assert(b2.IsAutoYielded && b2.StatusBadge.Contains("已退让"),
            $"Expected yield badge, got '{b2.StatusBadge}'");
    }
    finally
    {
        if (Directory.Exists(tmpRoot)) Directory.Delete(tmpRoot, recursive: true);
    }
    return Task.CompletedTask;
});

await RunTestAsync("ConflictSolver_SharedSsotVectorsParity", () =>
{
    string root = LauncherService.DiscoverRepoRoot(AppContext.BaseDirectory);
    string vecPath = Path.Combine(root, "tests", "conflict_solver_vectors.json");
    Assert(File.Exists(vecPath), $"Shared test vectors not found: {vecPath}");

    using var doc = JsonDocument.Parse(File.ReadAllText(vecPath));
    var vectors = doc.RootElement.GetProperty("vectors");
    Assert(vectors.GetArrayLength() == 32, $"Expected 32 shared vectors, got {vectors.GetArrayLength()}");

    var jsonOpts = new JsonSerializerOptions { PropertyNameCaseInsensitive = true };

    foreach (var vec in vectors.EnumerateArray())
    {
        string name = vec.GetProperty("name").GetString() ?? "";
        var solveOpts = new ModSolveOptions
        {
            ForceLaunch = vec.TryGetProperty("force_launch", out var fl) && fl.GetBoolean(),
            RuntimeProfile = vec.TryGetProperty("runtime_profile", out var rp) ? (rp.GetString() ?? ModSolveOptions.DefaultRuntimeProfile) : ModSolveOptions.DefaultRuntimeProfile,
            HostBuild = vec.TryGetProperty("host_build", out var hb) ? (hb.GetString() ?? ModSolveOptions.DefaultHostBuild) : ModSolveOptions.DefaultHostBuild,
            HostProfile = vec.TryGetProperty("host_profile", out var hp) ? (hp.GetString() ?? ModSolveOptions.DefaultHostProfile) : ModSolveOptions.DefaultHostProfile
        };

        var inputs = new List<SolverModInput>();
        foreach (var mEl in vec.GetProperty("mods").EnumerateArray())
        {
            var manifest = JsonSerializer.Deserialize<ModManifestDto>(mEl.GetRawText(), jsonOpts)!;
            bool enabled = mEl.TryGetProperty("enabled", out var en) && en.GetBoolean();
            inputs.Add(SolverModInput.FromManifest(manifest, enabled));
        }

        var res = ModConflictSolver.Solve(inputs, solveOpts);
        var exp = vec.GetProperty("expect");

        if (exp.TryGetProperty("network_slots", out var slots))
            Assert(res.NetworkSlots == slots.GetString(), $"[{name}] network_slots mismatch");
        Assert(res.HasFatalErrors == exp.GetProperty("has_fatal_errors").GetBoolean(), $"[{name}] has_fatal_errors mismatch");
        Assert(res.HasSemanticConflicts == exp.GetProperty("has_semantic_conflicts").GetBoolean(), $"[{name}] has_semantic_conflicts mismatch");
        Assert(res.CanLaunchNormally == exp.GetProperty("can_launch_normally").GetBoolean(), $"[{name}] can_launch_normally mismatch");
        Assert(res.CanForceLaunch == exp.GetProperty("can_force_launch").GetBoolean(), $"[{name}] can_force_launch mismatch");

        var expOrder = exp.GetProperty("load_order").EnumerateArray().Select(x => x.GetString()!).ToList();
        Assert(res.LoadOrder.SequenceEqual(expOrder, StringComparer.Ordinal),
            $"[{name}] load_order mismatch: got [{string.Join(",", res.LoadOrder)}], expected [{string.Join(",", expOrder)}]");

        var expStates = exp.GetProperty("states");
        foreach (var m in res.Mods)
        {
            if (expStates.TryGetProperty(m.Id, out var stEl))
            {
                string actualSt = m.State switch
                {
                    ModLifecycleState.Disabled => "disabled",
                    ModLifecycleState.Active => "active",
                    ModLifecycleState.Partial => "partial",
                    ModLifecycleState.Yielded => "yielded",
                    ModLifecycleState.ConflictBlocked => "conflict_blocked",
                    ModLifecycleState.OutdatedMod => "outdated_mod",
                    ModLifecycleState.AuditBlocked => "audit_blocked",
                    ModLifecycleState.IncompatibleHost => "incompatible_host",
                    ModLifecycleState.ProfileSkipped => "profile_skipped",
                    ModLifecycleState.AssetMissing => "asset_missing",
                    _ => "failed"
                };
                Assert(actualSt == stEl.GetString(), $"[{name}] state mismatch for {m.Id}: got {actualSt}, expected {stEl.GetString()}");
            }
        }

        if (exp.TryGetProperty("network_tiers", out var expTiers))
        {
            foreach (var m in res.Mods)
            {
                if (expTiers.TryGetProperty(m.Id, out var tierEl))
                {
                    string actualTier = ModAuditService.NetworkTierToString(m.NetworkTier);
                    Assert(actualTier == tierEl.GetString(), $"[{name}] network_tier mismatch for {m.Id}: got {actualTier}, expected {tierEl.GetString()}");
                }
            }
        }

        var expKinds = exp.GetProperty("diagnostic_kinds").EnumerateArray().Select(x => x.GetString()!).ToList();
        var actualKinds = res.Diagnostics.Select(d => d.Kind).ToList();
        Assert(actualKinds.SequenceEqual(expKinds, StringComparer.Ordinal),
            $"[{name}] diagnostic_kinds mismatch: got [{string.Join(",", actualKinds)}], expected [{string.Join(",", expKinds)}]");
    }
    return Task.CompletedTask;
});

await RunTestAsync("ModDiagnosticsDto_RuntimeConflictDeserialization", () =>
{
    const string json = """
    {
      "stage_completed": "early",
      "force_launched": true,
      "has_fatal_errors": true,
      "has_semantic_conflicts": false,
      "mods": [
        {
          "id": "mod-alpha",
          "stage": "early",
          "priority": 0,
          "load_order": 0,
          "state": "active",
          "yielded_to": "",
          "reason": "",
          "claimed_resources": ["hook:bf1.exe+0x89c5ba0"]
        },
        {
          "id": "mod-beta",
          "stage": "early",
          "priority": 10,
          "load_order": 1,
          "state": "conflict_blocked",
          "yielded_to": "",
          "reason": "startup conflict detected (FC_ERR_CONFLICT); rolled back all claims and hooks",
          "claimed_resources": []
        }
      ],
      "conflicts": [
        {
          "severity": "fatal",
          "kind": "hook_exclusive_collision",
          "mod_a": "mod-alpha",
          "mod_b": "mod-beta",
          "resource": "hook:bf1.exe+0x89c5ba0",
          "action_taken": "blocked_hook",
          "message": "mod-beta attempted exclusive hook already owned by mod-alpha"
        }
      ]
    }
    """;
    var dto = JsonSerializer.Deserialize<ModDiagnosticsResponseDto>(json);
    Assert(dto is not null, "deserialized null");
    Assert(dto!.StageCompleted == "early" && dto.ForceLaunched && dto.HasFatalErrors, "flags mismatch");
    Assert(dto.Mods.Count == 2 && dto.Mods[1].State == "conflict_blocked", "mod states mismatch");
    Assert(dto.Conflicts.Count == 1 && dto.Conflicts[0].Kind == "hook_exclusive_collision", "conflicts mismatch");
    return Task.CompletedTask;
});

await RunTestAsync("RulesAutoExtraction_And_FcmodArchiveInstall", () =>
{
    string tmpRoot = Path.Combine(Path.GetTempPath(), "fc_fcmod_test_" + Guid.NewGuid().ToString("N")[..8]);
    try
    {
        Directory.CreateDirectory(tmpRoot);
        var reg = new ModRegistryService(tmpRoot);

        // Build two synthetic .fcmod (Zip) packages with overlapping declarative rules/*.json
        string pkgA = Path.Combine(tmpRoot, "rule-mod-a.fcmod");
        using (var za = ZipFile.Open(pkgA, ZipArchiveMode.Create))
        {
            using (var sw = new StreamWriter(za.CreateEntry("mod.json").Open()))
            {
                sw.Write("""
                {
                  "schema_version": 4,
                  "id": "rule-mod-a",
                  "name": "Rule Mod A",
                  "version": "1.0.0",
                  "target_host_build": "5161504",
                  "enabled_by_default": true,
                  "network": { "side": "both", "scope": "gameplay_shared", "sync_config": false },
                  "rules": ["rules/main.json"]
                }
                """);
            }
            using (var sw = new StreamWriter(za.CreateEntry("rules/main.json").Open()))
            {
                sw.Write("""
                {
                  "world_rules": [
                    { "action": "delete", "entity_class": "ClientStaticModelEntity", "match_asset": "wallplanks_01" }
                  ],
                  "asset_rules": [
                    { "kind": "replace_weapon", "match": "M1911", "view": "both", "target": "peacekeeper_mesh" }
                  ]
                }
                """);
            }
        }

        string pkgB = Path.Combine(tmpRoot, "rule-mod-b.fcmod");
        using (var zb = ZipFile.Open(pkgB, ZipArchiveMode.Create))
        {
            using (var sw = new StreamWriter(zb.CreateEntry("mod.json").Open()))
            {
                sw.Write("""
                {
                  "schema_version": 4,
                  "id": "rule-mod-b",
                  "name": "Rule Mod B",
                  "version": "1.0.0",
                  "target_host_build": "5161504",
                  "enabled_by_default": true,
                  "network": { "side": "both", "scope": "gameplay_shared", "sync_config": false },
                  "rules": ["rules/main.json"]
                }
                """);
            }
            using (var sw = new StreamWriter(zb.CreateEntry("rules/main.json").Open()))
            {
                sw.Write("""
                {
                  "world_rules": [
                    { "action": "move", "entity_class": "ClientStaticModelEntity", "match_asset": "wallplanks_01" }
                  ],
                  "asset_rules": [
                    { "kind": "replace_weapon", "match": "M1911", "view": "both", "target": "kolibri_mesh" }
                  ]
                }
                """);
            }
        }

        var rA = reg.InstallFcmodArchive(pkgA);
        Assert(rA.Ok && rA.ModId == "rule-mod-a", $"Install A failed: {rA.Error}");
        string broken = Path.Combine(tmpRoot, "broken-update.fcmod");
        using (var zip = ZipFile.Open(broken, ZipArchiveMode.Create))
        {
            using var writer = new StreamWriter(zip.CreateEntry("mod.json").Open());
            writer.Write(File.ReadAllText(Path.Combine(rA.InstalledDir, "mod.json")));
        }
        Assert(!reg.InstallFcmodArchive(broken).Ok, "missing declared rule must fail at staging");
        Assert(File.Exists(Path.Combine(rA.InstalledDir, "rules", "main.json")), "failed update removed working package");
        Assert(!Directory.EnumerateDirectories(tmpRoot, ".fc-install-*").Any(), "stage leaked");
        var rB = reg.InstallFcmodArchive(pkgB);
        Assert(rB.Ok && rB.ModId == "rule-mod-b", $"Install B failed: {rB.Error}");

        var (mods, plan) = reg.DiscoverAllModsWithResolution([], forceLaunch: false);
        Assert(mods.Count == 2, $"Expected 2 installed mods, got {mods.Count}");
        Assert(!plan.HasFatalErrors && plan.HasSemanticConflicts && plan.CanForceLaunch,
            "Expected auto-extracted rule:* semantic conflict allowing force launch");
        Assert(plan.Diagnostics.Count(d => d.Kind == "semantic_replace_conflict") == 2,
            $"Expected 2 rule collisions (world+weapon), got {plan.Diagnostics.Count(d => d.Kind == "semantic_replace_conflict")}");

        // Verify UninstallMod safety & cleanup
        var badUninstall = reg.UninstallMod("..\\escape");
        Assert(!badUninstall.Ok, "UninstallMod must reject path traversal");
        reg.SaveEnabledModIds(["rule-mod-a", "rule-mod-b"]);
        var uRes = reg.UninstallMod("rule-mod-b");
        Assert(uRes.Ok, $"UninstallMod failed: {uRes.Error}");
        var (afterMods, afterPlan) = reg.DiscoverAllModsWithResolution([], forceLaunch: false);
        Assert(afterMods.Count == 1 && afterMods[0].Id == "rule-mod-a", "Only rule-mod-a should remain after uninstall");
        Assert(afterPlan.CanLaunchNormally, "Conflict must disappear after uninstalling rule-mod-b");
    }
    finally
    {
        if (Directory.Exists(tmpRoot)) Directory.Delete(tmpRoot, recursive: true);
    }
    return Task.CompletedTask;
});

// Test 13: Portable LauncherService path resolution (bin/ layout vs dev build/ layout)
await RunTestAsync("Portable LauncherService path resolution", () =>
{
    string tmpRoot = Path.Combine(Path.GetTempPath(), "fc_portable_test_" + Guid.NewGuid().ToString("N")[..8]);
    try
    {
        string binDir = Path.Combine(tmpRoot, "bin");
        Directory.CreateDirectory(binDir);
        File.WriteAllText(Path.Combine(binDir, "fc_launcher.exe"), "stub");
        File.WriteAllText(Path.Combine(binDir, "fc_runtime.dll"), "stub");

        string discovered = LauncherService.DiscoverRepoRoot(tmpRoot);
        Assert(string.Equals(discovered, tmpRoot, StringComparison.OrdinalIgnoreCase),
            $"Expected portable root {tmpRoot}, got {discovered}");

        var svc = new LauncherService(tmpRoot);
        Assert(svc.LauncherExePath.EndsWith(Path.Combine("bin", "fc_launcher.exe"), StringComparison.OrdinalIgnoreCase),
            $"Unexpected portable launcher path: {svc.LauncherExePath}");
        Assert(svc.RuntimeDllPath.EndsWith(Path.Combine("bin", "fc_runtime.dll"), StringComparison.OrdinalIgnoreCase),
            $"Unexpected portable runtime path: {svc.RuntimeDllPath}");
        Assert(svc.RuntimeLogPath.EndsWith(Path.Combine("logs", "fc_runtime.log"), StringComparison.OrdinalIgnoreCase),
            $"Unexpected portable log path: {svc.RuntimeLogPath}");

        // Verify fast O(1) tail reader & ClearRuntimeLog on a large log file
        Directory.CreateDirectory(Path.Combine(tmpRoot, "logs"));
        using (var sw = new StreamWriter(svc.RuntimeLogPath, false, Encoding.UTF8))
        {
            for (int i = 1; i <= 6000; i++)
            {
                sw.WriteLine($"[INFO] line-{i:D5} padding-payload-0123456789abcdef0123456789abcdef");
            }
        }
        var snap = svc.ReadRuntimeLogTailFast(maxLines: 50, maxTailBytes: 16 * 1024);
        Assert(snap.Exists && snap.WasTruncated && snap.Lines.Count == 50,
            $"Expected truncated 50-line tail, got count={snap.Lines.Count}, trunc={snap.WasTruncated}");
        Assert(snap.Lines[^1].Contains("line-06000"), $"Expected final line 6000, got {snap.Lines[^1]}");

        var clr = svc.ClearRuntimeLog();
        Assert(clr.Ok && svc.GetRuntimeLogFileSize() == 0, $"ClearRuntimeLog failed: {clr.Message}");
    }
    finally
    {
        if (Directory.Exists(tmpRoot)) Directory.Delete(tmpRoot, recursive: true);
    }
    return Task.CompletedTask;
});

// Test 14: OfflineEnvironmentService trusted datapack import (.fcdatapack/.zip), read-only game dir & profile switching
await RunTestAsync("OfflineEnvironmentService trusted datapack import & profile switching", () =>
{
    string tmpRoot = Path.Combine(Path.GetTempPath(), "fc_env_test_" + Guid.NewGuid().ToString("N")[..8]);
    try
    {
        string appRoot = Path.Combine(tmpRoot, "FrostComposePortable");
        string steamBf1 = Path.Combine(tmpRoot, "SteamBF1");
        string eaBf1 = Path.Combine(tmpRoot, "EaAppBF1");

        // Create mock vanilla Steam BF1 directory (read-only assets source)
        Directory.CreateDirectory(Path.Combine(steamBf1, "Data"));
        Directory.CreateDirectory(Path.Combine(steamBf1, "Patch"));
        Directory.CreateDirectory(Path.Combine(steamBf1, "Core"));
        File.WriteAllBytes(Path.Combine(steamBf1, "bf1.exe"), "VANILLA_BF1_EXE"u8.ToArray());
        byte[] vanillaExeBytes = "VANILLA_BF1_EXE"u8.ToArray();
        File.WriteAllText(Path.Combine(steamBf1, "steam_appid.txt"), "1238840");
        File.WriteAllText(Path.Combine(steamBf1, "EAStore.ini"), "[General]\nStoreName=Steam\n");
        File.WriteAllText(Path.Combine(steamBf1, "installScript.vdf"), "\"InstallScript\" {}");

        // Create mock vanilla EA App BF1 directory
        Directory.CreateDirectory(Path.Combine(eaBf1, "Data"));
        Directory.CreateDirectory(Path.Combine(eaBf1, "Patch"));
        Directory.CreateDirectory(Path.Combine(eaBf1, "Core"));
        File.WriteAllBytes(Path.Combine(eaBf1, "bf1.exe"), vanillaExeBytes);

        string ShaOf(byte[] data) => Convert.ToHexString(System.Security.Cryptography.SHA256.HashData(data)).ToLowerInvariant();
        string vanillaExeSha = ShaOf(vanillaExeBytes);

        File.WriteAllText(Path.Combine(steamBf1, "version.json"), """{"build":"5161504"}""");
        string officialPackPath = Path.Combine(tmpRoot, "official.fcdatapack");
        string officialZipPath = officialPackPath + ".zip";
        string untrustedPackPath = Path.Combine(tmpRoot, "unknown.fcdatapack");
        string untrustedZipPath = untrustedPackPath + ".zip";
        string invalidFormatPackPath = officialPackPath + ".rar";
        string legacyV1PackPath = Path.Combine(tmpRoot, "legacy.fcdatapack");
        var release = MakePack(officialPackPath);
        File.Copy(officialPackPath, officialZipPath);
        File.Copy(officialPackPath, invalidFormatPackPath);
        MakePack(untrustedPackPath, profile: "other");
        File.Copy(untrustedPackPath, untrustedZipPath);
        var legacy = MakePack(legacyV1PackPath, schema: 2);
        var trustedCatalog = new DefaultTrustedDatapackCatalog([release, legacy]);

        var mockReg = new MockOriginRegistry(OfflineEnvironmentService.DefaultEaDesktopClientPath);
        var mockProc = new MockProcessChecker();
        var env = new OfflineEnvironmentService(appRoot, mockReg, mockProc, trustedCatalog);

        // Without any datapack, Vanilla remains fully usable
        var eaSnap = env.InspectEnvironment(eaBf1);
        Assert(eaSnap.IsValidBf1Directory && eaSnap.Storefront == "EA App" && eaSnap.Mode == GameEnvironmentMode.Vanilla,
            $"Expected EA App Vanilla, got {eaSnap.Storefront}/{eaSnap.Mode}");

        var steamSnap = env.InspectEnvironment(steamBf1);
        Assert(steamSnap.IsValidBf1Directory && steamSnap.Storefront.Contains("Steam") && steamSnap.Mode == GameEnvironmentMode.Vanilla,
            $"Expected Steam Vanilla, got {steamSnap.Storefront}/{steamSnap.Mode}");
        Assert(!steamSnap.IsDatapackImported && !steamSnap.CanLaunchOffline, "Should require trusted datapack import first");

        // Reject untrusted / unsupported schema / untrusted .zip / unsupported extension / loose directory
        Assert(!env.ImportDatapack(untrustedPackPath).Ok, "Unofficial self-hashed pack not in trusted catalog must be rejected");
        Assert(!env.ImportDatapack(untrustedZipPath).Ok, "Untrusted .zip not in trusted catalog must be rejected");
        Assert(!env.ImportDatapack(legacyV1PackPath).Ok, "Unsupported schema pack must be rejected");
        Assert(!env.ImportDatapack(invalidFormatPackPath).Ok, "Unsupported extension (.rar) must be rejected");
        Assert(!env.ImportDatapack(steamBf1).Ok, "Loose directory must be rejected");

        // Import trusted datapack as .zip and .fcdatapack
        var zipImpRes = env.ImportDatapack(officialZipPath);
        Assert(zipImpRes.Ok, $"Trusted .zip datapack import failed: {zipImpRes.Message}");
        var impRes = env.ImportDatapack(officialPackPath);
        Assert(impRes.Ok, $"Trusted .fcdatapack import failed: {impRes.Message}");
        Assert(File.Exists(env.OfflineHostExePath) && Path.GetFileName(env.OfflineHostExePath) == "fixture.exe", "Declared host missing");
        Assert(!env.SwitchToOffline(eaBf1).Ok, "Missing build is not compatible with offline mode");

        // Switch Vanilla -> Offline (gameDir & HKLM stay unmodified)
        var toOff = env.SwitchToOffline(steamBf1);
        Assert(toOff.Ok, $"SwitchToOffline failed: {toOff.Message}");
        Assert(!File.Exists(Path.Combine(steamBf1, "fixture.exe")), "Offline host must stay outside game dir");
        Assert(!File.Exists(Path.Combine(steamBf1, "2042LSX.dll")), "2042LSX.dll must stay absent");
        Assert(OfflineEnvironmentService.ComputeSha256(Path.Combine(steamBf1, "bf1.exe")) == vanillaExeSha,
            "Game dir bf1.exe must remain untouched");
        Assert(mockReg.ClientPath == OfflineEnvironmentService.DefaultEaDesktopClientPath,
            "HKLM Origin ClientPath must remain unmodified");

        var offSnap = env.InspectEnvironment(steamBf1);
        Assert(offSnap.Mode == GameEnvironmentMode.OfflineReady && offSnap.CanLaunchOffline,
            $"Expected OfflineReady, got {offSnap.Mode}");

        // Failed re-import of invalid/tampered pack MUST preserve existing valid datapack & selected Offline profile
        Assert(!env.ImportDatapack(untrustedPackPath).Ok, "Invalid pack must fail");
        var afterFailedImport = env.InspectEnvironment(steamBf1);
        Assert(afterFailedImport.IsDatapackImported && afterFailedImport.Mode == GameEnvironmentMode.OfflineReady && afterFailedImport.CanLaunchOffline,
            "Failed import must preserve existing valid datapack and active Offline profile");

        // Save offline player name without writing into gameDir or creating legacy auth/license files
        var nameRes = env.SaveOfflinePlayerName(steamBf1, "AcePilot");
        Assert(nameRes.Ok, $"SaveOfflinePlayerName failed: {nameRes.Message}");
        Assert(!File.Exists(Path.Combine(steamBf1, "config.txt")), "Must NEVER write plaintext config.txt into gameDir");
        Assert(!File.Exists(Path.Combine(env.StateDir, "ea_auth.dpapi")), "Legacy DPAPI EA auth file must not be created");
        Assert(!File.Exists(Path.Combine(env.StateDir, "platform.lic")), "Legacy license cache must not be created");
        Assert(env.InspectEnvironment(steamBf1).ConfiguredPlayerName == "AcePilot", "ConfiguredPlayerName must persist");

        // Direct read-only offline launch: importing datapack keeps Mode == OfflineReady without redundant profile toggle
        Assert(env.InspectEnvironment(steamBf1).Mode == GameEnvironmentMode.OfflineReady &&
               env.InspectEnvironment(steamBf1).CanLaunchOffline,
            "Imported datapack must remain directly launchable as OfflineReady");

        // Tampering with installed host fails integrity check BEFORE launch
        File.WriteAllBytes(env.OfflineHostExePath, "TAMPERED_HOST"u8.ToArray());
        Assert(!env.VerifyInstalledDatapackIntegrity().Ok, "Tampered installed host must fail pre-launch integrity verification");
        Assert(!env.InspectEnvironment(steamBf1).CanLaunchOffline, "Tampered host must not be launchable");

        // Simulate legacy foreign files + safe quarantine
        File.WriteAllText(Path.Combine(steamBf1, "dinput8.dll"), "legacy");
        var qRes = env.QuarantineForeignFiles(steamBf1);
        Assert(!qRes.Ok && File.Exists(Path.Combine(steamBf1, "dinput8.dll")), "Do not move files out of a read-only game");

        // Verify UI settings update preserves SelectedLaunchProfile and PlayerName (regression for review #1)
        var preserved = env.LoadSettings();
        preserved.Theme = "System";
        preserved.AccentColor = "#3B82F6";
        preserved.OobeCompleted = true;
        env.SaveSettings(preserved);
        var loadedSettings = env.LoadSettings();
        Assert(loadedSettings.OobeCompleted && loadedSettings.Theme == "System" && loadedSettings.AccentColor == "#3B82F6" &&
               loadedSettings.SelectedLaunchProfile == "offline" && loadedSettings.PlayerName == "AcePilot",
            "OOBE/Theme/Accent settings must persist cleanly");
        Assert(ThemeService.ParsePreference("system") == AppThemePreference.System, "ParsePreference(system)");
        Assert(ThemeService.NormalizeHex("3b82f6") == "#3B82F6", "NormalizeHex valid");
        Assert(ThemeService.NormalizeHex("invalid") == ThemeService.DefaultAccentHex, "NormalizeHex fallback");

        // Verify ModUiThemeAdapter remaps hardcoded dark brushes to DynamicResource tokens while preserving vivid buttons
        Exception? staEx = null;
        var sta = new Thread(() =>
        {
            try
            {
                var card = new System.Windows.Controls.Border
                {
                    Background = new System.Windows.Media.SolidColorBrush(System.Windows.Media.Color.FromRgb(0x17, 0x1C, 0x26)),
                    BorderBrush = new System.Windows.Media.SolidColorBrush(System.Windows.Media.Color.FromRgb(0x28, 0x30, 0x40))
                };
                var header = new System.Windows.Controls.TextBlock
                {
                    Text = "Title",
                    Foreground = new System.Windows.Media.SolidColorBrush(System.Windows.Media.Color.FromRgb(0x38, 0xBD, 0xF8))
                };
                var body = new System.Windows.Controls.TextBlock
                {
                    Text = "Body",
                    Foreground = new System.Windows.Media.SolidColorBrush(System.Windows.Media.Color.FromRgb(0xF1, 0xF5, 0xF9))
                };
                var vividBtn = new System.Windows.Controls.Button
                {
                    Background = new System.Windows.Media.SolidColorBrush(System.Windows.Media.Color.FromRgb(0x25, 0x63, 0xEB)),
                    Foreground = System.Windows.Media.Brushes.White
                };
                var stack = new System.Windows.Controls.StackPanel();
                stack.Children.Add(header);
                stack.Children.Add(body);
                stack.Children.Add(vividBtn);
                card.Child = stack;

                ModUiThemeAdapter.Adapt(card);

                Assert(card.ReadLocalValue(System.Windows.Controls.Border.BackgroundProperty) is not System.Windows.Media.SolidColorBrush,
                    "Dark card background should be bound to DynamicResource");
                Assert(header.ReadLocalValue(System.Windows.Controls.TextBlock.ForegroundProperty) is not System.Windows.Media.SolidColorBrush,
                    "Cyan header foreground should be bound to AccentBrush DynamicResource");
                Assert(body.ReadLocalValue(System.Windows.Controls.TextBlock.ForegroundProperty) is not System.Windows.Media.SolidColorBrush,
                    "Light text foreground should be bound to TextPrimaryBrush DynamicResource");
                Assert(vividBtn.ReadLocalValue(System.Windows.Controls.Control.BackgroundProperty) is System.Windows.Media.SolidColorBrush,
                    "Vivid accent button background must be preserved");
                Assert(vividBtn.ReadLocalValue(System.Windows.Controls.Control.ForegroundProperty) is System.Windows.Media.SolidColorBrush,
                    "Vivid accent button white foreground must be preserved");
            }
            catch (Exception ex)
            {
                staEx = ex;
            }
        });
        sta.SetApartmentState(ApartmentState.STA);
        sta.Start();
        sta.Join();
        if (staEx is not null) throw staEx;
    }
    finally
    {
        if (Directory.Exists(tmpRoot)) Directory.Delete(tmpRoot, recursive: true);
    }
    return Task.CompletedTask;
});

await RunTestAsync("WheelScrollRouter_StrictAncestorOnly_NoSiblingCrossScroll", () =>
{
    Exception? staEx = null;
    var sta = new Thread(() =>
    {
        try
        {
            var root = new System.Windows.Controls.Grid { Width = 600, Height = 300 };
            root.RowDefinitions.Add(new System.Windows.Controls.RowDefinition { Height = new System.Windows.GridLength(50) });
            root.RowDefinitions.Add(new System.Windows.Controls.RowDefinition { Height = new System.Windows.GridLength(250) });

            var headerText = new System.Windows.Controls.TextBlock { Text = "Header" };
            System.Windows.Controls.Grid.SetRow(headerText, 0);
            root.Children.Add(headerText);

            var cols = new System.Windows.Controls.Grid();
            cols.ColumnDefinitions.Add(new System.Windows.Controls.ColumnDefinition { Width = new System.Windows.GridLength(300) });
            cols.ColumnDefinitions.Add(new System.Windows.Controls.ColumnDefinition { Width = new System.Windows.GridLength(300) });

            var leftContent = new System.Windows.Controls.StackPanel { Height = 800 };
            var closedCombo = new System.Windows.Controls.ComboBox { IsDropDownOpen = false };
            closedCombo.Items.Add("A");
            closedCombo.Items.Add("B");
            closedCombo.SelectedIndex = 0;
            leftContent.Children.Add(closedCombo);
            var leftSv = new System.Windows.Controls.ScrollViewer { Height = 250, Content = leftContent };
            System.Windows.Controls.Grid.SetColumn(leftSv, 0);
            cols.Children.Add(leftSv);

            var rightContent = new System.Windows.Controls.Border { Height = 900 };
            var rightSv = new System.Windows.Controls.ScrollViewer { Height = 250, Content = rightContent };
            System.Windows.Controls.Grid.SetColumn(rightSv, 1);
            cols.Children.Add(rightSv);

            System.Windows.Controls.Grid.SetRow(cols, 1);
            root.Children.Add(cols);

            root.Measure(new System.Windows.Size(600, 300));
            root.Arrange(new System.Windows.Rect(0, 0, 600, 300));
            root.UpdateLayout();

            Assert(leftSv.ScrollableHeight > 100 && rightSv.ScrollableHeight > 100, "Both panes should be scrollable");

            // 1. Wheel over non-scrollable header must NEVER scroll sibling rightSv or leftSv
            bool handledHeader = false;
            WheelScrollRouter.HandleOrigin(headerText, -120, () => handledHeader = true);
            leftSv.UpdateLayout();
            rightSv.UpdateLayout();
            Assert(!handledHeader, "Wheel outside ScrollViewer must not be hijacked");
            Assert(leftSv.VerticalOffset == 0 && rightSv.VerticalOffset == 0, "Neither sibling pane should scroll from header");

            // 2. Wheel over closed ComboBox inside leftSv must scroll leftSv and swallow event to protect selection
            bool handledCombo = false;
            WheelScrollRouter.HandleOrigin(closedCombo, -120, () => handledCombo = true);
            leftSv.UpdateLayout();
            rightSv.UpdateLayout();
            Assert(handledCombo, "Wheel over closed ComboBox must be marked handled to prevent accidental selection change");
            Assert(leftSv.VerticalOffset > 0, "Enclosing leftSv should scroll when wheeling over closed ComboBox");
            Assert(rightSv.VerticalOffset == 0, "Sibling rightSv must remain untouched");

            // 3. Wheel at bottom of leftSv must NEVER cross-scroll sibling rightSv
            leftSv.ScrollToEnd();
            leftSv.UpdateLayout();
            bool handledBottom = false;
            WheelScrollRouter.HandleOrigin(leftContent, -120, () => handledBottom = true);
            leftSv.UpdateLayout();
            rightSv.UpdateLayout();
            Assert(!handledBottom, "Wheel at boundary with no outer ScrollViewer should stop cleanly");
            Assert(rightSv.VerticalOffset == 0, "Sibling rightSv must NOT scroll when leftSv hits bottom");
        }
        catch (Exception ex)
        {
            staEx = ex;
        }
    });
    sta.SetApartmentState(ApartmentState.STA);
    sta.Start();
    sta.Join();
    if (staEx is not null) throw staEx;
    return Task.CompletedTask;
});

await RunTestAsync("ModAuditService_CrossValidationAndDeterministicSha256", async () =>
{
    string tmpRoot = Path.Combine(Path.GetTempPath(), "fc_cs_fp_test_" + Guid.NewGuid().ToString("N")[..8]);
    string modDir = Path.Combine(tmpRoot, "mods", "fp-mod");
    string modDataRoot = Path.Combine(tmpRoot, "config");
    try
    {
        Directory.CreateDirectory(Path.Combine(modDir, "assets"));
        Directory.CreateDirectory(Path.Combine(modDir, "defaults"));
        Directory.CreateDirectory(Path.Combine(modDir, "runtime"));
        Directory.CreateDirectory(modDataRoot);

        const string manifestJson = """
        {
          "schema_version": 4,
          "id": "fp-mod",
          "version": "1.0.0",
          "target_host_build": "5161504",
          "config_file": "defaults/config.json",
          "network": { "side": "both", "scope": "gameplay_shared", "sync_config": true, "sync_fields": ["damage_scale", "ticket_count"] },
          "external_assets": [
            {
              "asset_id": "shared-nav",
              "version": "1.0.0",
              "size": 2200000000,
              "sha256": "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef",
              "target_host_build": "5161504",
              "required_scope": "both",
              "sync_policy": "shared"
            }
          ]
        }
        """;
        File.WriteAllText(Path.Combine(modDir, "mod.json"), manifestJson, new UTF8Encoding(false));
        File.WriteAllText(Path.Combine(modDir, "defaults", "config.json"),
            """{"ticket_count": 1000, "damage_scale": 1.5, "player_name": "DefaultUser", "log_path": "C:/temp/a.log"}""",
            new UTF8Encoding(false));
        File.WriteAllText(Path.Combine(modDir, "assets", "skin.json"), """{"tint":"white"}""", new UTF8Encoding(false));
        File.WriteAllText(Path.Combine(modDir, "runtime", "debug.pdb"), "ignored pdb symbols", new UTF8Encoding(false));

        var manifest = JsonSerializer.Deserialize<ModManifestDto>(manifestJson)!;
        var fp0 = ModAuditService.ComputeModFingerprint(modDir, manifest, modDataRoot);
        Assert(fp0.Ok && fp0.PackageSha256Hex.Length == 64, "fp0 valid");
        Assert(fp0.HashedFileCount == 3, $"expected 3 hashed files (mod.json + defaults + assets), got {fp0.HashedFileCount}");
        Assert(fp0.HasGameplayConfig && fp0.GameplayConfigSha256Hex.Length == 64, "GameplayConfigSha256Hex must populate");
        Assert(fp0.HasSharedAssets && fp0.SharedAssetsSha256Hex.Length == 64, "SharedAssetsSha256Hex must populate");

        // Exact cross-language parity with C++ core_tests.cpp
        string expectedCanonSha = Convert.ToHexString(
            System.Security.Cryptography.SHA256.HashData(Encoding.UTF8.GetBytes("""{"damage_scale":1.5,"ticket_count":1000}"""))).ToLowerInvariant();
        Assert(fp0.GameplayConfigSha256Hex == expectedCanonSha, "C#/C++ GameplayConfigHash canonical parity");

        // Personal prefs / log_path / online_players in externalized config/ must change NEITHER PackageHash NOR GameplayConfigHash
        var save1 = ModStateService.SaveConfigOverrideAtomic(
            modDataRoot, "fp-mod",
            """{"player_name":"PersonalNick","log_path":"D:/other/run.log","online_players":64}""",
            0, "");
        Assert(save1.Status == ConfigSaveStatus.Ok && save1.Revision == 1, $"save1 failed: {save1.Error}");
        var fp1 = ModAuditService.ComputeModFingerprint(modDir, manifest, modDataRoot);
        Assert(fp1.PackageSha256Hex == fp0.PackageSha256Hex, "PackageHash H1 == H0 after personal config write");
        Assert(fp1.GameplayConfigSha256Hex == fp0.GameplayConfigSha256Hex, "Personal prefs must not alter GameplayConfigHash");

        // Changing synchronized gameplay field preserves PackageHash (H1 == H0) and changes GameplayConfigHash
        var save2 = ModStateService.SaveConfigOverrideAtomic(
            modDataRoot, "fp-mod",
            """{"player_name":"PersonalNick","damage_scale":2.0}""",
            save1.Revision, save1.OverrideSha256);
        Assert(save2.Status == ConfigSaveStatus.Ok && save2.Revision == 2, $"save2 failed: {save2.Error}");
        var fp2 = ModAuditService.ComputeModFingerprint(modDir, manifest, modDataRoot);
        Assert(fp2.PackageSha256Hex == fp0.PackageSha256Hex, "PackageHash immune to externalized gameplay override");
        Assert(fp2.GameplayConfigSha256Hex != fp0.GameplayConfigSha256Hex, "Synced gameplay field change must update GameplayConfigHash");

        // Changing 1 payload file MUST change PackageHash
        File.WriteAllText(Path.Combine(modDir, "assets", "skin.json"), """{"tint":"black"}""", new UTF8Encoding(false));
        var fp3 = ModAuditService.ComputeModFingerprint(modDir, manifest, modDataRoot);
        Assert(fp3.PackageSha256Hex != fp0.PackageSha256Hex, "PackageHash must detect 1-byte payload change");

        // Verify InvokeModIpcAsync routes to "mod:<mod_id>.<method>"
        string capturedMethod = "";
        var ctx = new ModConfigContext
        {
            ModId = "Demo-Mod",
            ModName = "Demo",
            ModDirectory = modDir,
            GameDirectory = modDir,
            RepoRoot = tmpRoot,
            SendIpcAsync = (m, _) =>
            {
                capturedMethod = m;
                return Task.FromResult((true, """{"ok":true}""", ""));
            }
        };
        var ipcRes = await ctx.InvokeModIpcAsync("host_status");
        Assert(ipcRes.Ok && capturedMethod == "mod:demo-mod.host_status", $"unexpected routed method: {capturedMethod}");
    }
    finally
    {
        if (Directory.Exists(tmpRoot)) Directory.Delete(tmpRoot, recursive: true);
    }
});

await RunTestAsync("ModStateService_ConcurrencyConflictAndReadOnlyNoFallback", () =>
{
    string tmpRoot = Path.Combine(Path.GetTempPath(), "fc_cs_state_test_" + Guid.NewGuid().ToString("N")[..8]);
    string modDir = Path.Combine(tmpRoot, "mods", "state-mod");
    string modDataRoot = Path.Combine(tmpRoot, "config");
    try
    {
        Directory.CreateDirectory(Path.Combine(modDir, "defaults"));
        Directory.CreateDirectory(modDataRoot);
        File.WriteAllText(Path.Combine(modDir, "defaults", "config.json"), """{"a":1,"b":2}""", new UTF8Encoding(false));

        Assert(ModStateService.TryCanonicalizeSyncConfigJson("""{"scale":0.00001}""", null, out var normalized, out _)
            && normalized == """{"scale":1.0000000000000001e-05}""", "native canonical exponent parity");
        Assert(ModStateService.DefaultModDataRoot == Path.Combine(LauncherService.DiscoverRepoRoot(AppContext.BaseDirectory), "mods-data"), "launcher state root");
        Assert(ModStateService.TryResolveModDataDir(modDataRoot, "State-Mod", ModDataKind.Config, "", out var flat, out _)
               && flat == Path.Combine(modDataRoot, "state-mod"), "direct config path");
        Assert(ModStateService.TryResolveModDataDir(modDataRoot, "state-mod", ModDataKind.Workspace, "A", out var workspace, out _)
               && workspace == Path.Combine(flat, "workspaces", "A"), "separate workspace");
        var s1 = ModStateService.LoadConfigState(modDir, modDataRoot, "state-mod", "defaults/config.json");
        var s2 = ModStateService.LoadConfigState(modDir, modDataRoot, "state-mod", "defaults/config.json");
        Assert(s1.Ok && s2.Ok && s1.Revision == 0 && s2.Revision == 0, "initial load");

        var r1 = ModStateService.SaveConfigOverrideAtomic(modDataRoot, "state-mod", """{"a":10}""", s1.Revision, s1.OverrideSha256);
        Assert(r1.Status == ConfigSaveStatus.Ok && r1.Revision == 1, "first save succeeds");

        var r2 = ModStateService.SaveConfigOverrideAtomic(modDataRoot, "state-mod", """{"a":999}""", s2.Revision, s2.OverrideSha256);
        Assert(r2.Status == ConfigSaveStatus.Conflict, $"expected Conflict, got {r2.Status}");

        var after = ModStateService.LoadConfigState(modDir, modDataRoot, "state-mod", "defaults/config.json");
        Assert(after.Ok && after.EffectiveJson == """{"a":10,"b":2}""", $"unexpected merged json: {after.EffectiveJson}");

        // Unwritable moddata target must fail with IoError and NEVER fall back to mods/<id>/
        string roModDir = Path.Combine(tmpRoot, "mods", "ro-mod");
        Directory.CreateDirectory(roModDir);
        File.WriteAllText(Path.Combine(modDataRoot, "ro-mod"), "blocker file");
        var roSave = ModStateService.SaveConfigOverrideAtomic(modDataRoot, "ro-mod", """{"x":1}""", 0, "");
        Assert(roSave.Status == ConfigSaveStatus.IoError, $"expected IoError, got {roSave.Status}");
        Assert(!File.Exists(Path.Combine(roModDir, "config.json")), "must never fall back to writing inside mods/<id>/");
    }
    finally
    {
        if (Directory.Exists(tmpRoot)) Directory.Delete(tmpRoot, recursive: true);
    }
    return Task.CompletedTask;
});

await RunTestAsync("PortableState_SelectionAndNativeMaintenance", async () =>
{
    string root = Directory.CreateTempSubdirectory("fc 中文 ").FullName;
    try
    {
        string mods = Directory.CreateDirectory(Path.Combine(root, "mods")).FullName;
        string custom = Directory.CreateDirectory(Path.Combine(root, "另一个 集合")).FullName;
        var standard = new ModRegistryService(root);
        var alternate = new ModRegistryService(root, custom);
        Assert(standard.ReadEnabledModIdsStrict().Status == EnabledSelectionStatus.Missing, "missing");
        standard.SaveEnabledModIds([]);
        Assert(standard.ReadEnabledModIdsStrict().Status == EnabledSelectionStatus.Present, "explicit []");
        Assert(alternate.ReadEnabledModIdsStrict().Status == EnabledSelectionStatus.Missing, "isolated");
        Assert(!Directory.EnumerateFileSystemEntries(mods).Any(), "selection outside payload");
        string selected = standard.GetEnabledSelectionFilePath();
        foreach (string invalid in new[] { "[12]", "[\"a\",]", "[\"../x\"]" })
        {
            File.WriteAllText(selected, invalid);
            Assert(standard.DiscoverAllModsWithResolution([]).Resolution.HasFatalErrors, "corrupt selection must block");
        }
        File.Delete(selected);
        string data = standard.ModDataRoot;
        Assert(!ModStateService.ValidateStateDirNotProtected(Path.Combine(mods, "sub"), [mods], out _), "protected");
        string native = new LauncherService().LauncherExePath;
        if (!File.Exists(native)) return; // Standalone app build. CI always builds native first.
        var bin = Directory.CreateDirectory(Path.Combine(root, "bin")).FullName;
        File.Copy(native, Path.Combine(bin, "fc_launcher.exe"));
        Assert(LauncherService.DiscoverRepoRoot(bin) == root, "bin root");
        var svc = new StateMigrationService(new LauncherService(root), custom, Path.Combine(root, "shared_assets"));
        string src = Directory.CreateDirectory(Path.Combine(root, "config", "sample")).FullName;
        File.WriteAllText(Path.Combine(custom, "enabled_mods.json"), "[\"sample\"]");
        File.WriteAllText(Path.Combine(src, "config.json"), "{}");
        File.WriteAllText(Path.Combine(src, "config.meta.json"), "{\"revision\":1}");
        File.WriteAllText(Path.Combine(Directory.CreateDirectory(Path.Combine(src, "logs")).FullName, "a.log"), "ignored");
        Assert((await svc.InspectLegacyState()).GetProperty("ready_count").GetInt32() == 3, "preview");
        Assert((await svc.MigrateLegacyState()).GetProperty("migrated_files").GetInt32() == 3, "migrate");
        Assert(alternate.ReadEnabledModIdsStrict().Ids.Contains("sample") && !File.Exists(selected), "native key parity");
        Assert((await svc.MigrateLegacyState()).GetProperty("skipped_identical").GetInt32() == 3, "idempotent");
        File.WriteAllText(Path.Combine(src, "config.json"), "{\"different\":true}");
        Assert((await svc.InspectLegacyState()).GetProperty("conflicts").GetArrayLength() == 1, "visible conflict");
        try { await svc.MigrateLegacyState(); throw new Exception("overwrite"); } catch (IOException) { }
        Assert((await svc.BackupUserState(Path.Combine(root, "backup"))).GetProperty("copied_files").GetInt32() == 3, "persistent backup");
        await svc.ResetModUserState("sample");
        Assert(!Directory.Exists(Path.Combine(data, "sample")) && File.Exists(Path.Combine(src, "config.json")), "reset isolated");
    }
    finally { Directory.Delete(root, true); }
});

await RunTestAsync("ExternalAssetService_StreamingTamperRecoveryAndGc", () =>
{
    string tmpRoot = Path.Combine(Path.GetTempPath(), "fc_cs_asset_test_" + Guid.NewGuid().ToString("N")[..8]);
    string sharedRoot = Path.Combine(tmpRoot, "shared_assets");
    try
    {
        Directory.CreateDirectory(tmpRoot);
        string srcPayload = Path.Combine(tmpRoot, "payload.bin");
        byte[] data = new byte[65536];
        Array.Fill(data, (byte)'A');
        data[1024] = (byte)'X';
        File.WriteAllBytes(srcPayload, data);

        var mf = new ExternalAssetManifestDto
        {
            SchemaVersion = 1,
            Format = "fcasset",
            AssetId = "cs-synth-asset",
            Version = "1.0.0",
            TargetHostBuild = "5161504",
            PayloadFile = "nav.bin"
        };
        string arcPath = Path.Combine(tmpRoot, "cs-synth-asset.fcasset");
        ExternalAssetService.CreateArchive(srcPayload, mf, arcPath);

        // Simulated interruption leaves staging without polluting active version
        var aborted = ExternalAssetService.ImportArchive(arcPath, sharedRoot, abortAfterBytes: 16384);
        Assert(!aborted.Ok, "interrupted import must fail");

        string localCache = Path.Combine(tmpRoot, "import-cache");
        var imp = ExternalAssetService.ImportArchive(arcPath, sharedRoot, verificationCacheRoot: localCache);
        Assert(imp.Ok && !imp.AlreadyInstalled && imp.Manifest is not null, $"import failed: {imp.Error}");
        Assert(imp.PayloadBytesRead == 65536UL, $"expected full streaming read, got {imp.PayloadBytesRead}");

        // Cold-start verify reuses trust record with 0 bytes read on NTFS USN
        var vrCold = ExternalAssetService.VerifyInstalledAsset(sharedRoot, "cs-synth-asset", imp.Manifest!.Sha256, 65536UL, "5161504", verificationCacheRoot: localCache);
        Assert(vrCold.Status == ExternalAssetVerifyStatus.Ok, $"cold verify failed: {vrCold.Error}");
        if (vrCold.ReusedTrustRecord) Assert(vrCold.PayloadBytesRead == 0UL, "trust reuse must read 0 payload bytes");

        string cache = Path.Combine(tmpRoot, "cache");
        var full = ExternalAssetService.VerifyInstalledAsset(sharedRoot, "cs-synth-asset", imp.Manifest.Sha256,
            verificationCacheRoot: cache, disableUsnFastPath: true);
        Assert(full.Rehashed && full.PayloadBytesRead == 65536, "no USN");
        var denied = ExternalAssetService.VerifyInstalledAsset(sharedRoot, "cs-synth-asset", imp.Manifest.Sha256,
            verificationCacheRoot: arcPath);
        Assert(denied.Rehashed && denied.Status == ExternalAssetVerifyStatus.Ok, "no cache fallback");
        string other = Path.Combine(tmpRoot, "other");
        string consumer = Directory.CreateDirectory(Path.Combine(tmpRoot, "second", "mods")).FullName;
        Assert(ExternalAssetService.ImportArchive(arcPath, other, verificationCacheRoot: cache, consumerModsDir: consumer).Ok, "other store");
        Assert(File.Exists(ExternalAssetService.ResolveVerificationRecordPath(cache, other, "cs-synth-asset", imp.Manifest.Sha256)), "outside trust");
        Assert(!Directory.EnumerateFiles(other, ".fcasset_trust.json", SearchOption.AllDirectories).Any(), "immutable versions");
        Directory.Delete(consumer);
        var gcSafe = ExternalAssetService.GcUnreferencedAssets(other, new HashSet<(string, string)>(), consumers: [tmpRoot]);
        Assert(gcSafe.Ok && gcSafe.RetainedUnprovenVersions == 1, "unreachable registered consumer");
        // Same-size 1-byte tamper with restored mtime MUST be caught via USN + forced rehash!
        DateTime origMtime = File.GetLastWriteTimeUtc(imp.PayloadPath);
        using (var fs = new FileStream(imp.PayloadPath, FileMode.Open, FileAccess.ReadWrite, FileShare.None))
        {
            fs.Position = 1024;
            fs.WriteByte((byte)'Z');
            fs.Flush(true);
        }
        File.SetLastWriteTimeUtc(imp.PayloadPath, origMtime);

        var vrTamper = ExternalAssetService.VerifyInstalledAsset(sharedRoot, "cs-synth-asset", imp.Manifest.Sha256, 65536UL, "5161504", verificationCacheRoot: localCache);
        Assert(vrTamper.Status == ExternalAssetVerifyStatus.IntegrityFailed && vrTamper.Tampered,
            $"same-size tamper was not detected! status={vrTamper.Status}");

        var repair = ExternalAssetService.ImportArchive(arcPath, sharedRoot, abortAfterBytes: 16384);
        Assert(!repair.Ok && File.Exists(imp.PayloadPath), "interrupted repair must preserve installed directory");
        using (File.Open(Path.Combine(sharedRoot, ".maintenance.lock"), FileMode.Open, FileAccess.Read, FileShare.Read))
        {
            Assert(!ExternalAssetService.GcUnreferencedAssets(sharedRoot, new HashSet<(string, string)>()).Ok,
                "GC must refuse active store");
            Assert(!ExternalAssetService.ImportArchive(arcPath, sharedRoot, verificationCacheRoot: localCache).Ok, "maintenance must refuse active store");
        }
        Assert(ExternalAssetService.ImportArchive(arcPath, sharedRoot, verificationCacheRoot: localCache).Ok, "repair after release");
        // GC cleans unreferenced version and stale .staging entries
        var gc = ExternalAssetService.GcUnreferencedAssets(sharedRoot, new HashSet<(string, string)>(), dryRun: false);
        Assert(gc.Ok && gc.RemovedVersions == 1 && gc.RemovedStagingDirs >= 1, "GC should reclaim unreferenced asset & staging");
    }
    finally
    {
        if (Directory.Exists(tmpRoot)) Directory.Delete(tmpRoot, recursive: true);
    }
    return Task.CompletedTask;
});

static TrustedDatapackRelease MakePack(string path, int schema = 3, string profile = "fixture",
    string host = "fixture.exe", string build = "5161504", string min = "0.3.0", string extra = "", bool corrupt = false)
{
    byte[] payload = "synthetic host"u8.ToArray();
    string Hash(byte[] data) => Convert.ToHexStringLower(System.Security.Cryptography.SHA256.HashData(data));
    var m = new DatapackManifest
    {
        SchemaVersion = schema, Format = "fc-bf1-offline-datapack", Id = "fixture", Name = "Fixture", Version = "3.0.0",
        TargetGame = "bf1", TargetGameBuild = build, MinFrameworkVersion = min, HostProfile = profile, HostExe = host,
        Files = [new() { Path = host, Role = "host_executable", Size = payload.Length, Sha256 = Hash(payload) }]
    };
    byte[] bytes = System.Text.Json.JsonSerializer.SerializeToUtf8Bytes(m);
    using (var zip = System.IO.Compression.ZipFile.Open(path, System.IO.Compression.ZipArchiveMode.Create))
    {
        using (var output = zip.CreateEntry("datapack.json").Open()) output.Write(bytes);
        if (corrupt) payload[0] ^= 1;
        using (var output = zip.CreateEntry(host).Open()) output.Write(payload);
        if (extra.Length != 0) zip.CreateEntry(extra);
    }
    return new(OfflineEnvironmentService.ComputeSha256(path), Hash(bytes));
}

await RunTestAsync("DatapackV3_SourcesIsolationAndRollback", async () =>
{
    string root = Directory.CreateTempSubdirectory("fc_v3_").FullName;
    try
    {
        string path = Path.Combine(root, "fixture.zip");
        var release = MakePack(path);
        string json = System.Text.Json.JsonSerializer.Serialize(new[] { release });
        List<string> urls = [];
        var env = new OfflineEnvironmentService(root, new MockOriginRegistry(""), new MockProcessChecker(),
            remoteCatalogFetcher: (url, _) =>
            {
                urls.Add(url);
                if (urls.Count == 1) throw new OperationCanceledException();
                return Task.FromResult(json);
            });
        var result = await env.ImportDatapackAsync(path);
        Assert(result.Ok && urls.SequenceEqual(new[] { OfflineEnvironmentService.OfficialDatapackCatalogUrl,
            OfflineEnvironmentService.OfficialDatapackCatalogFallbackUrl }), result.Message);
        var cached = new OfflineEnvironmentService(root, new MockOriginRegistry(""), new MockProcessChecker(),
            remoteCatalogFetcher: (_, _) => Task.FromResult("not-json"));
        Assert(!(await cached.RefreshTrustedCatalogAsync()).Ok && cached.VerifyInstalledDatapackIntegrity().Ok, "Bad refresh must preserve cache");
        var dev = new OfflineEnvironmentService(root, new MockOriginRegistry(""), new MockProcessChecker(), new DefaultTrustedDatapackCatalog(), true);
        Assert(!dev.ImportDatapack(path).Ok && dev.StateDir != env.StateDir && !dev.VerifyInstalledDatapackIntegrity().Ok, "Dev does not bypass trust");
        string generation = env.DatapackDir;
        string launcher = Path.Combine(LauncherService.DiscoverRepoRoot(AppContext.BaseDirectory), "build", "fc_launcher.exe");
        if (File.Exists(launcher))
        {
            string bin = Directory.CreateDirectory(Path.Combine(root, "bin")).FullName;
            string cli = Path.Combine(bin, "fc_launcher.exe");
            File.Copy(launcher, cli);
            string assets = Path.Combine(root, "test assets");
            foreach (string folder in new[] { "Core", "Data", "Patch" }) Directory.CreateDirectory(Path.Combine(assets, folder));
            File.WriteAllText(Path.Combine(assets, "bf1.exe"), "vanilla");
            string version = Path.Combine(assets, "version.json");
            async Task Preflight(bool ok)
            {
                var psi = new System.Diagnostics.ProcessStartInfo(cli) { UseShellExecute = false, RedirectStandardOutput = true,
                    ArgumentList = { "preflight", "--datapack-dir", generation, "--game-assets-dir", assets, "--json" } };
                using var proc = System.Diagnostics.Process.Start(psi)!;
                string response = await proc.StandardOutput.ReadToEndAsync();
                await proc.WaitForExitAsync();
                Assert(proc.ExitCode == (ok ? 0 : 4), $"preflight exit {proc.ExitCode}: {response}");
                using var doc = JsonDocument.Parse(response);
                Assert(doc.RootElement.GetProperty("ok").GetBoolean() == ok, response);
                Assert(env.InspectEnvironment(assets).CanLaunchOffline == ok, "WPF & native preflight mismatch");
            }
            File.WriteAllText(version, """{"sku":"origin","build":"5161504"}""");
            await Preflight(true);
            File.WriteAllText(version, """{"build":"3779779"}""");
            await Preflight(false);
            File.WriteAllText(version, """{"build":"5161504","build":"5161504"}""");
            await Preflight(false);
            File.WriteAllText(version, """{"build":"5161504"}""");
            byte[] original = File.ReadAllBytes(env.OfflineHostExePath);
            File.WriteAllBytes(env.OfflineHostExePath, new byte[original.Length]);
            await Preflight(false);
            File.WriteAllBytes(env.OfflineHostExePath, original);
            File.WriteAllText(Path.Combine(generation, "unexpected.dll"), "unexpected");
            await Preflight(false);
            File.Delete(Path.Combine(generation, "unexpected.dll"));
            await Preflight(true);
            Console.WriteLine("[PASS] Native and desktop Datapack v3 preflight parity");
        }
        else Console.WriteLine("[SKIP] Native preflight: run scripts/build.py first");
        var args = LauncherService.BuildLaunchArguments(generation, "runtime.dll", "assets", "user", "--dev-mode", false, false);
        Assert(args[1] == "--datapack-dir" && args[2] == generation && args[^2] == "--args" && args[^1] == "--dev-mode", "argument boundaries");
        foreach (var entry in new[] { "../escape.exe", "CON.exe", "c:bad.exe", "a\\b.exe", "bad.exe.", "host.exe:ads", "core/host.exe" })
        {
            var file = Path.Combine(root, Guid.NewGuid() + ".zip");
            var bad = MakePack(file, host: entry);
            var isolated = new OfflineEnvironmentService(root, new MockOriginRegistry(""), new MockProcessChecker(), new DefaultTrustedDatapackCatalog([bad]));
            Assert(!isolated.ImportDatapack(file).Ok, entry);
        }
        foreach (var kind in new[] { "build", "min", "extra", "duplicate", "corrupt", "manifest" })
        {
            var file = Path.Combine(root, kind + ".zip");
            var bad = MakePack(file, build: kind == "build" ? "3779779" : "5161504", min: kind == "min" ? "0.4.0" : "0.3.0",
                extra: kind == "extra" ? "other.dll" : kind == "duplicate" ? "fixture.exe" : "", corrupt: kind == "corrupt");
            if (kind == "manifest") bad = bad with { ManifestSha256 = new string('f', 64) };
            var isolated = new OfflineEnvironmentService(root, new MockOriginRegistry(""), new MockProcessChecker(), new DefaultTrustedDatapackCatalog([bad]));
            Assert(!isolated.ImportDatapack(file).Ok && env.DatapackDir == generation && env.VerifyInstalledDatapackIntegrity().Ok, kind);
        }
        using (File.Open(Path.Combine(env.StateDir, "import.lock"), FileMode.Open, FileAccess.Read, FileShare.None))
            Assert(!env.ImportDatapack(path).Ok && env.DatapackDir == generation, "Concurrent import");
        File.WriteAllText(Path.Combine(generation, "extra.dll"), "test");
        Assert(!env.VerifyInstalledDatapackIntegrity().Ok, "Undeclared payload");
        Assert(!DefaultTrustedDatapackCatalog.TryParseReleasesJson("[" + json[1..^1] + "," + json[1..^1] + "]", out _), "Duplicate archive");
    }
    finally { Directory.Delete(root, true); }
});

await RunTestAsync("HomePage_AndDedicatedPage_LoadWithApplicationResources", () =>
{
    Exception? failure = null;
    var sta = new Thread(() =>
    {
        var app = new FrostCompose.App.App();
        try
        {
            app.InitializeComponent();
            _ = new FrostCompose.App.Views.Pages.HomePage();
            _ = new FrostCompose.App.Views.Pages.DedicatedPage();
        }
        catch (Exception ex) { failure = ex; }
        finally { app.Shutdown(); }
    });
    sta.SetApartmentState(ApartmentState.STA);
    sta.Start();
    sta.Join();
    if (failure != null) throw new InvalidOperationException(failure.ToString(), failure);
    return Task.CompletedTask;
});

await RunTestAsync("DedicatedInstance_ExitIntent", () =>
{
    using var proc = System.Diagnostics.Process.GetCurrentProcess();
    DateTime birth = proc.StartTime.ToUniversalTime();
    string key = FrostCompose.App.ViewModels.DedicatedInstanceViewModel.ExitEventName(proc.Id, birth);
    using var observed = new EventWaitHandle(false, EventResetMode.ManualReset, key);
    Assert(!observed.WaitOne(0), "New process should start without stop intent");
    using var signal = EventWaitHandle.OpenExisting($@"Local\FrostCompose_exit_{proc.Id}_{birth.ToFileTimeUtc()}");
    signal.Set();
    Assert(observed.WaitOne(0), "Runtime stop intent reaches the dedicated monitor");
    Assert(key != FrostCompose.App.ViewModels.DedicatedInstanceViewModel.ExitEventName(proc.Id, birth.AddTicks(1)),
        "A reused PID must not inherit the signal");
    return Task.CompletedTask;
});

await RunTestAsync("DedicatedInstance_ArgsAndJsonParsing", () =>
{
    var args = LauncherService.BuildLaunchArguments(
        @"C:\dp", @"C:\bin\fc_runtime.dll", @"C:\bf1", "HostBot", "-GameTime.MaxVariableFps 30",
        forceLaunch: false, devMode: true, profile: "SERVER", instanceId: "dedicated_1",
        pipeName: @"\\.\pipe\FrostCompose_dedicated_1", jsonOutput: true);
    Assert(args.Contains("--profile") && args.Contains("server"), "Normalized server profile arg");
    Assert(args.Contains("--instance-id") && args.Contains("dedicated_1"), "Instance id arg");
    Assert(args.Contains("--pipe") && args.Contains(@"\\.\pipe\FrostCompose_dedicated_1"), "Pipe arg");
    Assert(args.Contains("--json"), "JSON output arg");
    Assert(args.Contains("--dev-mode"), "Dev mode arg");

    string defEff = FrostCompose.App.ViewModels.DedicatedInstanceViewModel.BuildEffectiveDedicatedArgs("60", "");
    Assert(defEff == "", "Default 60Hz emits empty override so launcher server defaults apply");

    string customEff = FrostCompose.App.ViewModels.DedicatedInstanceViewModel.BuildEffectiveDedicatedArgs("30", "-PerfOverlay.Enable 1");
    Assert(customEff.Contains("-GameTime.MaxVariableFps 30") &&
           customEff.Contains("-GameTime.MaxInactiveVariableFps 30") &&
           !customEff.Contains("-Window.Hidden") &&
           customEff.Contains("-PerfOverlay.Enable 1"), "Dedicated FPS + extra args without window overrides");

    string okOut = "{\"ok\":true,\"stage\":\"Stage0\",\"pid\":4321,\"instance_id\":\"dedicated_1\",\"pipe\":\"\\\\\\\\.\\\\pipe\\\\FrostCompose_dedicated_1\",\"profile\":\"server\",\"stage0_ms\":120}";
    Assert(FrostCompose.App.ViewModels.DedicatedInstanceViewModel.TryParseLaunchResult(
        okOut, out int pid, out string pipe, out string id, out long s0, out string err), "Parses launch JSON");
    Assert(pid == 4321 && pipe == @"\\.\pipe\FrostCompose_dedicated_1" && id == "dedicated_1" && s0 == 120 && err == "", "Parsed launch JSON values");

    string failOut = "{\"ok\":false,\"stage\":\"PreLaunch\",\"error\":\"Inactive installation\"}";
    Assert(!FrostCompose.App.ViewModels.DedicatedInstanceViewModel.TryParseLaunchResult(
        failOut, out _, out _, out _, out _, out string failErr) && failErr == "Inactive installation", "Parses error JSON");
    return Task.CompletedTask;
});

await RunTestAsync("ModIpcTargetSession_RoutesDedicatedAndStandardInstances", async () =>
{
    bool stdUp = false;
    bool dedUp = false;
    string lastRoute = "";
    var session = new FrostCompose.App.ViewModels.ModIpcTargetSession(
        () =>
        {
            var list = new List<FrostCompose.App.ViewModels.ModRuntimeTarget>();
            if (dedUp) list.Add(new("dedicated", "BF1 Dedicated", true, 1001, @"\\.\pipe\FrostCompose_dedicated_1"));
            if (stdUp) list.Add(new("standard", "BF1 Standard", false, 1002, "FrostCompose"));
            return list;
        },
        () => stdUp,
        () => dedUp,
        (m, _) => { lastRoute = "std:" + m; return Task.FromResult(new IpcCallResult(true, null, """{"ok":true}""", "")); },
        (m, _) => { lastRoute = "ded:" + m; return Task.FromResult(new IpcCallResult(true, null, """{"ok":true}""", "")); });

    // Neither connected -> disconnected
    Assert(!session.IsConnected(), "Disconnected when neither instance is active");
    var r0 = await session.SendAsync("mod:x.status", null);
    Assert(!r0.Ok, "SendAsync fails cleanly when neither instance is active");

    // Only Dedicated active -> auto-routes to Dedicated
    dedUp = true;
    Assert(session.IsConnected() && session.SelectedKey == "dedicated", "Auto-selects dedicated when only dedicated runs");
    var r1 = await session.SendAsync("mod:x.host", null);
    Assert(r1.Ok && lastRoute == "ded:mod:x.host", $"Expected dedicated route, got {lastRoute}");

    // Both active -> respects explicit switch between Dedicated and Standard
    stdUp = true;
    session.SelectedKey = "standard";
    var r2 = await session.SendAsync("mod:x.join", null);
    Assert(r2.Ok && lastRoute == "std:mod:x.join", $"Expected standard route, got {lastRoute}");

    session.SelectedKey = "dedicated";
    var r3 = await session.SendAsync("mod:x.change_level", null);
    Assert(r3.Ok && lastRoute == "ded:mod:x.change_level", $"Expected switched dedicated route, got {lastRoute}");

    // Dedicated stops -> automatically falls back to Standard
    dedUp = false;
    Assert(session.SelectedKey == "standard", "Falls back to standard when dedicated stops");
});

await RunTestAsync("SafeCleanRuntimeWorkspace_DetachesJunctionsAndPreservesGameFiles", () =>
{
    string tmp = Path.Combine(Path.GetTempPath(), "fc_ws_clean_" + Guid.NewGuid().ToString("N")[..8]);
    string appRoot = Path.Combine(tmp, "launcher");
    string gameDir = Path.Combine(tmp, "bf1_game");
    string gen = "3298d70f44924bf3a2a38354f8829373";
    try
    {
        foreach (string sub in new[] { "Core", "Data", "Patch" })
        {
            string gd = Path.Combine(gameDir, sub);
            Directory.CreateDirectory(gd);
            File.WriteAllText(Path.Combine(gd, "sentinel.txt"), "ORIGINAL_" + sub);
        }
        string stateDir = Path.Combine(appRoot, "state", "v3");
        Directory.CreateDirectory(stateDir);
        File.WriteAllText(Path.Combine(stateDir, "installed_datapack.json"),
            $$"""{"archive_sha256":"{{new string('a', 64)}}","generation":"{{gen}}"}""");

        string workDir = Path.Combine(stateDir, "runtime", gen);
        Directory.CreateDirectory(workDir);
        string stray = Path.Combine(workDir, "stray_readonly.tmp");
        File.WriteAllText(stray, "junk");
        File.SetAttributes(stray, FileAttributes.ReadOnly);
        string nestedDir = Path.Combine(workDir, "extra_dir");
        Directory.CreateDirectory(nestedDir);
        File.WriteAllText(Path.Combine(nestedDir, "nested.dat"), "junk2");

        // Create real NTFS directory junctions pointing to Core/Data/Patch in gameDir
        foreach (string sub in new[] { "Core", "Data", "Patch" })
        {
            var psi = new System.Diagnostics.ProcessStartInfo("cmd.exe", $"/c mklink /J \"{Path.Combine(workDir, sub)}\" \"{Path.Combine(gameDir, sub)}\"")
            {
                UseShellExecute = false,
                CreateNoWindow = true,
                RedirectStandardOutput = true,
                RedirectStandardError = true
            };
            using var p = System.Diagnostics.Process.Start(psi)!;
            p.WaitForExit();
            Assert(p.ExitCode == 0, $"mklink /J failed for {sub}");
        }

        Assert(OfflineEnvironmentService.IsWorkspaceMountFailure(4, "[ERROR] [Stage=PreLaunch] Workspace integrity check failed: Undeclared payload"), "Detects workspace failure");
        Assert(!OfflineEnvironmentService.IsWorkspaceMountFailure(0, "ok"), "Does not flag exit 0");

        var env = new OfflineEnvironmentService(appRoot, new MockOriginRegistry(""), new MockProcessChecker(), new DefaultTrustedDatapackCatalog());
        var cleanRes = env.SafeCleanRuntimeWorkspace(gameDir);
        Assert(cleanRes.Ok, $"Expected safe clean ok, got: {cleanRes.Message}");
        Assert(!Directory.Exists(workDir), "Workspace generation directory should be completely removed");

        // CRITICAL: Every original game file MUST remain 100% untouched!
        foreach (string sub in new[] { "Core", "Data", "Patch" })
        {
            string sentinel = Path.Combine(gameDir, sub, "sentinel.txt");
            Assert(File.Exists(sentinel) && File.ReadAllText(sentinel) == "ORIGINAL_" + sub,
                $"Game sentinel {sub} was modified or deleted!");
        }
    }
    finally
    {
        if (Directory.Exists(tmp)) Directory.Delete(tmp, true);
    }
    return Task.CompletedTask;
});

await RunTestAsync("ExternalAsset_MultiFileBundleImportVerifyAndTamper", () =>
{
    string tmp = Path.Combine(Path.GetTempPath(), $"fc_multifile_cs_{Guid.NewGuid():N}");
    try
    {
        string srcDir = Path.Combine(tmp, "src");
        Directory.CreateDirectory(srcDir);
        string f1 = Path.Combine(srcDir, "backend.dll");
        string f2 = Path.Combine(srcDir, "nav.pack");
        File.WriteAllText(f1, "CS_MULTI_BUNDLE_BACKEND_V1");
        File.WriteAllBytes(f2, Enumerable.Repeat((byte)0x5A, 32768).ToArray());

        string arc = Path.Combine(tmp, "sample-bundle.fcasset");
        var built = ExternalAssetService.CreateBundleArchive(
            [("backend.dll", f1), ("nav.pack", f2)],
            new ExternalAssetManifestDto
            {
                AssetId = "sample-bundle",
                Version = "1.0.0",
                TargetHostBuild = "5161504",
                PayloadFile = "nav.pack"
            },
            arc);

        Assert(built.Files is { Count: 2 }, "Expected 2 files in bundle manifest");
        Assert(built.Size == (ulong)(new FileInfo(f1).Length + new FileInfo(f2).Length), "Bundle total size mismatch");
        Assert(built.Sha256 == ExternalAssetService.ComputeBundleSha256(built.Files), "Bundle sha256 mismatch");

        string store = Path.Combine(tmp, "shared_assets");
        string cache = Path.Combine(tmp, "cache");
        var imp = ExternalAssetService.ImportArchive(arc, store, verificationCacheRoot: cache);
        Assert(imp.Ok, $"Bundle import failed: {imp.Error}");
        Assert(File.Exists(Path.Combine(imp.InstalledDirectory, "backend.dll")), "Missing backend.dll after import");
        Assert(File.Exists(Path.Combine(imp.InstalledDirectory, "nav.pack")), "Missing nav.pack after import");

        var warm = ExternalAssetService.VerifyInstalledAsset(store, built.AssetId, built.Sha256,
            built.Size, "5161504", forceRehash: false, verificationCacheRoot: cache);
        Assert(warm.Status == ExternalAssetVerifyStatus.Ok, $"Warm verify failed: {warm.Error}");

        // Tamper the secondary file (backend.dll) -> must trigger IntegrityFailed!
        string installedDll = Path.Combine(imp.InstalledDirectory, "backend.dll");
        byte[] bytes = File.ReadAllBytes(installedDll);
        bytes[0] ^= 0xFF;
        File.WriteAllBytes(installedDll, bytes);

        var tampered = ExternalAssetService.VerifyInstalledAsset(store, built.AssetId, built.Sha256,
            built.Size, "5161504", forceRehash: false, verificationCacheRoot: cache);
        Assert(tampered.Status == ExternalAssetVerifyStatus.IntegrityFailed && tampered.Tampered,
            $"Expected tamper detection, got {tampered.Status}");
    }
    finally
    {
        if (Directory.Exists(tmp)) Directory.Delete(tmp, true);
    }
    return Task.CompletedTask;
});

Console.WriteLine($"\nSummary: {passed} passed, {failed} failed.");
return failed == 0 ? 0 : 1;

sealed class MockOriginRegistry(string initialPath) : IOriginRegistryAccessor
{
    public string ClientPath { get; private set; } = initialPath;
    public string ReadOriginClientPath() => ClientPath;
    public EnvOperationResult WriteOriginClientPath(string targetPath)
    {
        ClientPath = targetPath;
        return new EnvOperationResult(true, "mock updated");
    }
}

sealed class MockProcessChecker : IGameProcessChecker
{
    public bool IsAnyBf1ProcessRunning(out string runningProcessName)
    {
        runningProcessName = "";
        return false;
    }
}
