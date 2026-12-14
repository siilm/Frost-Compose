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
    var target = new GameInstance(123, DateTime.UtcNow, @"C:\Test\BF1OFFLINE.exe");
    Assert(target.Matches(target), "valid offline instance");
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
    Assert(File.Exists(Path.Combine(root, "scripts", "build.ps1")), $"Could not locate repo root from {AppContext.BaseDirectory} (got {root})");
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
          "schema_version": 3,
          "id": "mod-offline-host",
          "name": "Offline Host",
          "version": "1.0.0",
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
          "schema_version": 3,
          "id": "mod-relaunch-host",
          "name": "Relaunch Host",
          "version": "1.0.0",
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
          "schema_version": 3,
          "id": "sample-schema-mod",
          "name": "Sample Schema",
          "version": "1.0.0",
          "runtime_dll": "sample.dll",
          "load_stage": "runtime",
          "enabled_by_default": false,
          "network": { "side": "client_only", "scope": "client_tool", "sync_config": false },
          "config_file": "config.json",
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
    Assert(vectors.GetArrayLength() == 14, $"Expected 14 shared vectors, got {vectors.GetArrayLength()}");

    var jsonOpts = new JsonSerializerOptions { PropertyNameCaseInsensitive = true };

    foreach (var vec in vectors.EnumerateArray())
    {
        string name = vec.GetProperty("name").GetString() ?? "";
        bool forceLaunch = vec.TryGetProperty("force_launch", out var fl) && fl.GetBoolean();

        var inputs = new List<SolverModInput>();
        foreach (var mEl in vec.GetProperty("mods").EnumerateArray())
        {
            var manifest = JsonSerializer.Deserialize<ModManifestDto>(mEl.GetRawText(), jsonOpts)!;
            bool enabled = mEl.TryGetProperty("enabled", out var en) && en.GetBoolean();
            inputs.Add(SolverModInput.FromManifest(manifest, enabled));
        }

        var res = ModConflictSolver.Solve(inputs, forceLaunch);
        var exp = vec.GetProperty("expect");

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
                  "schema_version": 3,
                  "id": "rule-mod-a",
                  "name": "Rule Mod A",
                  "version": "1.0.0",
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
                  "schema_version": 3,
                  "id": "rule-mod-b",
                  "name": "Rule Mod B",
                  "version": "1.0.0",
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
        byte[] vanillaDbBytes = "VANILLA_2025_DBDATA_BYTES"u8.ToArray();
        File.WriteAllBytes(Path.Combine(steamBf1, "dbdata.dll"), vanillaDbBytes);
        File.WriteAllText(Path.Combine(steamBf1, "steam_appid.txt"), "1238840");
        File.WriteAllText(Path.Combine(steamBf1, "EAStore.ini"), "[General]\nStoreName=Steam\n");
        File.WriteAllText(Path.Combine(steamBf1, "installScript.vdf"), "\"InstallScript\" {}");

        // Create mock vanilla EA App BF1 directory
        Directory.CreateDirectory(Path.Combine(eaBf1, "Data"));
        Directory.CreateDirectory(Path.Combine(eaBf1, "Patch"));
        Directory.CreateDirectory(Path.Combine(eaBf1, "Core"));
        File.WriteAllBytes(Path.Combine(eaBf1, "bf1.exe"), "VANILLA_BF1_EXE"u8.ToArray());
        File.WriteAllBytes(Path.Combine(eaBf1, "dbdata.dll"), vanillaDbBytes);

        string ShaOf(byte[] data) => Convert.ToHexString(System.Security.Cryptography.SHA256.HashData(data)).ToLowerInvariant();
        string vanillaDbSha = ShaOf(vanillaDbBytes);

        byte[] offExeBytes = "OFFLINE_3779779_EXE"u8.ToArray();
        byte[] offDbBytes = "OFFLINE_2018_DBDATA"u8.ToArray();
        string offExeSha = ShaOf(offExeBytes);
        string offDbSha = ShaOf(offDbBytes);

        string officialPackPath = Path.Combine(tmpRoot, "bf1-offline-base.fcdatapack");
        string officialZipPath = Path.Combine(tmpRoot, "bf1-offline-base.zip");
        string untrustedPackPath = Path.Combine(tmpRoot, "unofficial-self-hashed.fcdatapack");
        string untrustedZipPath = Path.Combine(tmpRoot, "unofficial-self-hashed.zip");
        string legacyV1PackPath = Path.Combine(tmpRoot, "legacy-v1.fcdatapack");
        string invalidFormatPackPath = Path.Combine(tmpRoot, "not-an-archive.rar");

        var dpManifest = new DatapackManifest
        {
            SchemaVersion = OfflineEnvironmentService.RequiredDatapackSchemaVersion,
            Format = "fc-bf1-offline-datapack",
            Id = "bf1-offline-base-3779779",
            Name = "BF1 Offline Base Datapack (Build 3779779)",
            Version = "2.0.0",
            TargetGame = "bf1",
            MinFrameworkVersion = "0.2.0",
            Files =
            [
                new DatapackFileEntry { Path = "BF1OFFLINE.exe", Role = "offline_executable", Size = offExeBytes.Length, Sha256 = offExeSha },
                new DatapackFileEntry { Path = "dbdata.dll", Role = "offline_dbdata", Size = offDbBytes.Length, Sha256 = offDbSha }
            ]
        };

        void CreatePack(string outPath, DatapackManifest mf, byte[] exeBytes, byte[] dbBytes, string? extraEntry = null)
        {
            using var z = ZipFile.Open(outPath, ZipArchiveMode.Create);
            using (var sw = new StreamWriter(z.CreateEntry("datapack.json").Open()))
                sw.Write(JsonSerializer.Serialize(mf));
            using (var s = z.CreateEntry("BF1OFFLINE.exe").Open()) s.Write(exeBytes);
            using (var s = z.CreateEntry("dbdata.dll").Open()) s.Write(dbBytes);
            if (!string.IsNullOrEmpty(extraEntry))
            {
                using var s = z.CreateEntry(extraEntry).Open();
                s.Write("FORBIDDEN_EXTRA"u8);
            }
        }

        CreatePack(officialPackPath, dpManifest, offExeBytes, offDbBytes);
        CreatePack(untrustedPackPath, dpManifest, "OTHER_EXE_BYTES"u8.ToArray(), offDbBytes);
        CreatePack(legacyV1PackPath, new DatapackManifest
        {
            SchemaVersion = 1,
            Format = "fc-bf1-offline-datapack",
            Id = "bf1-offline-base-3779779",
            Name = "Legacy v1",
            Version = "1.0.0",
            TargetGame = "bf1",
            Files = dpManifest.Files
        }, offExeBytes, offDbBytes, extraEntry: "2042LSX.dll");
        File.WriteAllBytes(officialZipPath, File.ReadAllBytes(officialPackPath));
        File.WriteAllBytes(untrustedZipPath, File.ReadAllBytes(untrustedPackPath));
        File.WriteAllBytes(invalidFormatPackPath, File.ReadAllBytes(officialPackPath));

        string officialArchiveSha = OfflineEnvironmentService.ComputeSha256(officialPackPath);
        var trustedCatalog = new DefaultTrustedDatapackCatalog([
            new TrustedDatapackRelease
            {
                ArchiveSha256 = officialArchiveSha,
                Id = "bf1-offline-base-3779779",
                Version = "2.0.0",
                HostBuild = "3779779",
                MinFrameworkVersion = "0.2.0",
                MaxFrameworkVersion = "0.2.99",
                OfflineExeSha256 = offExeSha,
                OfflineDbdataSha256 = offDbSha
            }
        ]);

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
        Assert(File.Exists(env.OfflineHostExePath) && File.Exists(env.OfflineDbdataPath),
            "BF1OFFLINE.exe and paired dbdata.dll must reside inside DatapackDir");

        // Switch Vanilla -> Offline (gameDir & HKLM stay unmodified)
        var toOff = env.SwitchToOffline(steamBf1);
        Assert(toOff.Ok, $"SwitchToOffline failed: {toOff.Message}");
        Assert(!File.Exists(Path.Combine(steamBf1, "BF1OFFLINE.exe")), "BF1OFFLINE.exe must stay outside game dir");
        Assert(!File.Exists(Path.Combine(steamBf1, "2042LSX.dll")), "2042LSX.dll must stay absent");
        Assert(OfflineEnvironmentService.ComputeSha256(Path.Combine(steamBf1, "dbdata.dll")) == vanillaDbSha,
            "Game dir dbdata.dll must remain untouched");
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

        // Save player name + DPAPI-encrypted EA credentials (must NOT create plaintext config.txt in gameDir!)
        env.LicenseCachePath = Path.Combine(tmpRoot, "state", "test_1026023.lic");
        var credRes = env.SaveOfflineCredentials(steamBf1, "pilot@example.com", "secret123", "AcePilot");
        Assert(credRes.Ok, $"SaveOfflineCredentials failed: {credRes.Message}");
        Assert(!File.Exists(Path.Combine(steamBf1, "config.txt")), "Must NEVER write plaintext config.txt into gameDir");
        Assert(File.Exists(env.EncryptedAuthPath), "DPAPI encrypted EA auth blob must be created under app state dir");
        Assert(!File.ReadAllText(env.EncryptedAuthPath).Contains("secret123", StringComparison.Ordinal),
            "Encrypted EA auth blob must NEVER contain plaintext password");
        Assert(env.InspectEnvironment(steamBf1).ConfiguredPlayerName == "AcePilot", "ConfiguredPlayerName must persist");

        // Direct read-only offline launch: importing datapack keeps Mode == OfflineReady without redundant profile toggle
        Assert(env.InspectEnvironment(steamBf1).Mode == GameEnvironmentMode.OfflineReady &&
               env.InspectEnvironment(steamBf1).CanLaunchOffline,
            "Imported datapack must remain directly launchable as OfflineReady");

        // Tampering with installed BF1OFFLINE.exe fails integrity check BEFORE launch
        File.WriteAllBytes(env.OfflineHostExePath, "TAMPERED_HOST"u8.ToArray());
        Assert(!env.VerifyInstalledDatapackIntegrity().Ok, "Tampered installed host must fail pre-launch integrity verification");
        Assert(!env.InspectEnvironment(steamBf1).CanLaunchOffline, "Tampered host must not be launchable");

        // Simulate legacy foreign files + safe quarantine
        File.WriteAllText(Path.Combine(steamBf1, "dinput8.dll"), "legacy");
        var qRes = env.QuarantineForeignFiles(steamBf1);
        Assert(qRes.Ok && !File.Exists(Path.Combine(steamBf1, "dinput8.dll")), "Quarantine must move foreign dinput8.dll out");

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
    string tmpDir = Path.Combine(Path.GetTempPath(), "fc_cs_fp_test_" + Guid.NewGuid().ToString("N")[..8]);
    try
    {
        Directory.CreateDirectory(Path.Combine(tmpDir, "assets"));
        Directory.CreateDirectory(Path.Combine(tmpDir, "runtime"));

        const string manifestJson = """{"schema_version":3,"id":"fp-mod","version":"1.0.0","network":{"side":"client_only","scope":"visual_only","sync_config":false}}""";
        File.WriteAllText(Path.Combine(tmpDir, "mod.json"), manifestJson, new UTF8Encoding(false));
        File.WriteAllText(Path.Combine(tmpDir, "assets", "skin.json"), """{"tint":"white"}""", new UTF8Encoding(false));
        File.WriteAllText(Path.Combine(tmpDir, "runtime", "debug.pdb"), "ignored pdb symbols", new UTF8Encoding(false));
        File.WriteAllText(Path.Combine(tmpDir, "config.json"), """{"hotkey":"F1"}""", new UTF8Encoding(false));

        var manifest = JsonSerializer.Deserialize<ModManifestDto>(manifestJson)!;
        var fp1 = ModAuditService.ComputeModFingerprint(tmpDir, manifest);
        Assert(fp1.Ok && fp1.PackageSha256Hex.Length == 64, "fp1 valid");
        Assert(fp1.HashedFileCount == 2, $"expected 2 hashed files, got {fp1.HashedFileCount}");
        Assert(!fp1.HasGameplayConfig, "personal config must not be hashed when sync_config=false");

        // Changing personal config.json & debug.pdb must NOT change PackageHash
        File.WriteAllText(Path.Combine(tmpDir, "config.json"), """{"hotkey":"F9"}""", new UTF8Encoding(false));
        File.WriteAllText(Path.Combine(tmpDir, "runtime", "debug.pdb"), "changed pdb bytes", new UTF8Encoding(false));
        var fp2 = ModAuditService.ComputeModFingerprint(tmpDir, manifest);
        Assert(fp2.PackageSha256Hex == fp1.PackageSha256Hex, "PackageHash must be immune to personal config & pdb");

        // Changing 1 payload file MUST change PackageHash
        File.WriteAllText(Path.Combine(tmpDir, "assets", "skin.json"), """{"tint":"black"}""", new UTF8Encoding(false));
        var fp3 = ModAuditService.ComputeModFingerprint(tmpDir, manifest);
        Assert(fp3.PackageSha256Hex != fp1.PackageSha256Hex, "PackageHash must detect 1-byte payload change");

        // Enabling sync_config=true hashes config.json into GameplayConfigSha256Hex
        manifest.Network!.SyncConfig = true;
        var fp4 = ModAuditService.ComputeModFingerprint(tmpDir, manifest);
        Assert(fp4.HasGameplayConfig && fp4.GameplayConfigSha256Hex.Length == 64, "GameplayConfigSha256Hex must populate");

        // Verify InvokeModIpcAsync routes to "mod:<mod_id>.<method>"
        string capturedMethod = "";
        var ctx = new ModConfigContext
        {
            ModId = "Demo-Mod",
            ModName = "Demo",
            ModDirectory = tmpDir,
            GameDirectory = tmpDir,
            RepoRoot = tmpDir,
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
        if (Directory.Exists(tmpDir)) Directory.Delete(tmpDir, recursive: true);
    }
});

await RunTestAsync("OfflineEnvironmentService_GitHubTimeoutGiteeImport", async () =>
{
    string root = Path.Combine(Path.GetTempPath(), "fc_sources_" + Guid.NewGuid().ToString("N"));
    string? previous = Environment.GetEnvironmentVariable("FC_DATAPACK_CATALOG_URL");
    Directory.CreateDirectory(root);
    try
    {
        Environment.SetEnvironmentVariable("FC_DATAPACK_CATALOG_URL", null);
        string? pack = Environment.GetEnvironmentVariable("FC_TEST_V2_PACK");
        var calls = new List<string>();
        using var client = new System.Net.Http.HttpClient();
        var env = new OfflineEnvironmentService(root, new MockOriginRegistry(""), new MockProcessChecker(),
            remoteCatalogFetcher: async (url, ct) =>
            {
                calls.Add(url);
                if (calls.Count == 1)
                {
                    if (pack != null) await Task.Delay(TimeSpan.FromSeconds(15), ct);
                    throw new TaskCanceledException("timeout");
                }
                if (pack != null) return await client.GetStringAsync(url, ct);
                return System.Text.Json.JsonSerializer.Serialize(new[] { new TrustedDatapackRelease
                {
                    Id = "test", Version = "2.0.0", ArchiveSha256 = new string('a', 64),
                    OfflineExeSha256 = new string('b', 64), OfflineDbdataSha256 = new string('c', 64)
                }});
            });
        Assert(DefaultTrustedDatapackCatalog.LoadFromFileOrDefault(env.TrustedCatalogFilePath).Count == 0, "No embedded catalog");
        var result = pack == null ? await env.RefreshTrustedCatalogAsync() : await env.ImportDatapackAsync(pack);
        Assert(result.Ok, result.Message);
        Assert(calls.Count == 2 && new Uri(calls[0]).Host == "raw.githubusercontent.com" && new Uri(calls[1]).Host == "gitee.com", "Wrong source order");
        Assert(DefaultTrustedDatapackCatalog.LoadFromFileOrDefault(env.TrustedCatalogFilePath).Count > 0, "Catalog missing on disk");
        if (pack != null) Assert(env.VerifyInstalledDatapackIntegrity().Ok, "Installed files failed validation");
        var unavailable = new OfflineEnvironmentService(root, new MockOriginRegistry(""), new MockProcessChecker(),
            remoteCatalogFetcher: (_, _) => throw new TaskCanceledException("timeout"));
        Assert(!(await unavailable.RefreshTrustedCatalogAsync()).Ok, "Both timeouts must return failure");
        Assert(File.Exists(env.TrustedCatalogFilePath), "Failed refresh deleted catalog");
    }
    finally
    {
        Environment.SetEnvironmentVariable("FC_DATAPACK_CATALOG_URL", previous);
        Directory.Delete(root, true);
    }
});

await RunTestAsync("OfflineEnvironmentService_GitHubCatalogFetchAndOfflineFallback", async () =>
{
    string tmpDir = Path.Combine(Path.GetTempPath(), "fc_catalog_test_" + Guid.NewGuid().ToString("N")[..8]);
    string? prevUrl = Environment.GetEnvironmentVariable("FC_DATAPACK_CATALOG_URL");
    try
    {
        string appRoot = Path.Combine(tmpDir, "Portable");
        Directory.CreateDirectory(appRoot);

        byte[] exeBytes = "REMOTE_TRUSTED_EXE"u8.ToArray();
        byte[] dbBytes = "REMOTE_TRUSTED_DB"u8.ToArray();
        string ShaOf(byte[] data) => Convert.ToHexString(System.Security.Cryptography.SHA256.HashData(data)).ToLowerInvariant();
        string exeSha = ShaOf(exeBytes);
        string dbSha = ShaOf(dbBytes);

        string zipPath = Path.Combine(tmpDir, "remote-trusted.zip");
        var manifest = new DatapackManifest
        {
            SchemaVersion = 2,
            Format = "fc-bf1-offline-datapack",
            Id = "bf1-remote-test",
            Name = "BF1 Remote Trusted Pack",
            Version = "2.1.0",
            TargetGame = "bf1",
            MinFrameworkVersion = "0.2.0",
            Files =
            [
                new DatapackFileEntry { Path = "BF1OFFLINE.exe", Role = "offline_executable", Size = exeBytes.Length, Sha256 = exeSha },
                new DatapackFileEntry { Path = "dbdata.dll", Role = "offline_dbdata", Size = dbBytes.Length, Sha256 = dbSha }
            ]
        };
        using (var z = ZipFile.Open(zipPath, ZipArchiveMode.Create))
        {
            using (var sw = new StreamWriter(z.CreateEntry("datapack.json").Open()))
                sw.Write(JsonSerializer.Serialize(manifest));
            using (var s = z.CreateEntry("BF1OFFLINE.exe").Open()) s.Write(exeBytes);
            using (var s = z.CreateEntry("dbdata.dll").Open()) s.Write(dbBytes);
        }

        string archiveSha = OfflineEnvironmentService.ComputeSha256(zipPath);
        string catalogJson = JsonSerializer.Serialize(new[]
        {
            new TrustedDatapackRelease
            {
                ArchiveSha256 = archiveSha,
                Id = "bf1-remote-test",
                Version = "2.1.0",
                HostBuild = "3779779",
                MinFrameworkVersion = "0.2.0",
                MaxFrameworkVersion = "0.9.99",
                OfflineExeSha256 = exeSha,
                OfflineDbdataSha256 = dbSha
            }
        });

        // Start a real loopback HTTP listener simulating raw.githubusercontent.com
        int port;
        using (var tcp = new System.Net.Sockets.TcpListener(System.Net.IPAddress.Loopback, 0))
        {
            tcp.Start();
            port = ((System.Net.IPEndPoint)tcp.LocalEndpoint).Port;
        }
        string baseUrl = $"http://127.0.0.1:{port}/official_datapack_releases.json";
        using var listener = new System.Net.HttpListener();
        listener.Prefixes.Add($"http://127.0.0.1:{port}/");
        listener.Start();

        bool serveInvalid = false;
        var cts = new CancellationTokenSource();
        var serverTask = Task.Run(async () =>
        {
            while (!cts.IsCancellationRequested)
            {
                try
                {
                    var ctx = await listener.GetContextAsync().WaitAsync(cts.Token);
                    byte[] body = Encoding.UTF8.GetBytes(serveInvalid ? "{invalid" : catalogJson);
                    ctx.Response.StatusCode = 200;
                    ctx.Response.ContentType = "application/json";
                    ctx.Response.ContentLength64 = body.Length;
                    await ctx.Response.OutputStream.WriteAsync(body, cts.Token);
                    ctx.Response.Close();
                }
                catch
                {
                    break;
                }
            }
        });

        try
        {
            Environment.SetEnvironmentVariable("FC_DATAPACK_CATALOG_URL", baseUrl);
            var env = new OfflineEnvironmentService(appRoot, new MockOriginRegistry(""), new MockProcessChecker());
            var imp = await env.ImportDatapackAsync(zipPath);
            Assert(imp.Ok, $"Remote-fetched GitHub catalog import should succeed: {imp.Message}");
            Assert(File.Exists(env.TrustedCatalogFilePath), "Fetched catalog must persist in state/official_datapack_releases.json");

            var (expExe, expDb) = env.GetExpectedInstalledHashes();
            Assert(expExe == exeSha && expDb == dbSha, "Expected hashes must come dynamically from fetched catalog");

            // Invalid remote response must fail closed and NOT overwrite valid local cache
            serveInvalid = true;
            var badRefresh = await env.RefreshTrustedCatalogAsync();
            Assert(!badRefresh.Ok, "Malformed remote JSON must fail closed");
            Assert(env.VerifyInstalledDatapackIntegrity().Ok, "Cached valid catalog must remain intact");
        }
        finally
        {
            cts.Cancel();
            listener.Stop();
            await Task.WhenAny(serverTask, Task.Delay(500));
        }

        // Offline fallback: unreachable remote URL still verifies against cached state/official_datapack_releases.json
        Environment.SetEnvironmentVariable("FC_DATAPACK_CATALOG_URL", "http://127.0.0.1:1/unreachable.json");
        var envOffline = new OfflineEnvironmentService(appRoot, new MockOriginRegistry(""), new MockProcessChecker());
        Assert(envOffline.VerifyInstalledDatapackIntegrity().Ok, "Cached catalog must verify installed pack offline");
    }
    finally
    {
        Environment.SetEnvironmentVariable("FC_DATAPACK_CATALOG_URL", prevUrl);
        if (Directory.Exists(tmpDir)) Directory.Delete(tmpDir, recursive: true);
    }
});

await RunTestAsync("OfflineEnvironmentService_DevModeImportAndLaunchFlags", () =>
{
    string tmpDir = Path.Combine(Path.GetTempPath(), "fc_devmode_test_" + Guid.NewGuid().ToString("N")[..8]);
    try
    {
        Assert(FrostCompose.App.App.HasDevModeFlag(["--dev-mode"]), "HasDevModeFlag recognizes --dev-mode");
        Assert(!FrostCompose.App.App.HasDevModeFlag(["--force-launch"]), "HasDevModeFlag false without --dev-mode");

        string appRoot = Path.Combine(tmpDir, "Portable");
        Directory.CreateDirectory(appRoot);

        // Minimal dev zip with NO datapack.json and unsigned/untrusted dummy binaries
        string devZipPath = Path.Combine(tmpDir, "custom-dev-build.zip");
        using (var z = ZipFile.Open(devZipPath, ZipArchiveMode.Create))
        {
            using (var s = z.CreateEntry("BF1OFFLINE.exe").Open()) s.Write("DEV_EXE_BYTES"u8);
            using (var s = z.CreateEntry("dbdata.dll").Open()) s.Write("DEV_DB_BYTES"u8);
        }

        // Normal (strict) mode MUST reject untrusted dev zip
        var strictEnv = new OfflineEnvironmentService(
            appRoot,
            new MockOriginRegistry(""),
            new MockProcessChecker(),
            new DefaultTrustedDatapackCatalog());
        Assert(!strictEnv.ImportDatapack(devZipPath).Ok, "Strict mode must reject untrusted dev package");

        // --dev-mode MUST allow importing and verifying without trusted catalog or manifest
        var devEnv = new OfflineEnvironmentService(
            appRoot,
            new MockOriginRegistry(""),
            new MockProcessChecker(),
            devMode: true);
        var devImp = devEnv.ImportDatapack(devZipPath);
        Assert(devImp.Ok, $"--dev-mode import should succeed: {devImp.Message}");
        Assert(devEnv.VerifyInstalledDatapackIntegrity().Ok, "--dev-mode must pass integrity check without trusted record");
        Assert(File.Exists(devEnv.OfflineHostExePath) && File.Exists(devEnv.OfflineDbdataPath),
            "Dev binaries must be installed into DatapackDir");

        // Strict mode must still reject launching a dev-imported unverified package
        Assert(!strictEnv.VerifyInstalledDatapackIntegrity().Ok, "Strict mode must reject unverified dev-imported package");

        string devCmd = LauncherService.BuildLaunchArguments(
            devEnv.OfflineHostExePath, "fc_runtime.dll", "", false, tmpDir, "DevPlayer", devMode: true);
        Assert(devCmd.Contains("--dev-mode"), $"Expected --dev-mode in launcher CLI: {devCmd}");

        string strictCmd = LauncherService.BuildLaunchArguments(
            devEnv.OfflineHostExePath, "fc_runtime.dll", "", false, tmpDir, "Player", devMode: false,
            expectExeSha256: "aaaa", expectDbdataSha256: "bbbb");
        Assert(!strictCmd.Contains("--dev-mode") &&
               strictCmd.Contains("--expect-exe-sha256 aaaa") &&
               strictCmd.Contains("--expect-dbdata-sha256 bbbb"),
            $"Expected strict hash flags in launcher CLI: {strictCmd}");
    }
    finally
    {
        if (Directory.Exists(tmpDir)) Directory.Delete(tmpDir, recursive: true);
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
