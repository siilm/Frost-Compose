using System.Buffers.Binary;
using System.IO;
using System.IO.Pipes;
using System.Text;
using System.Text.Json;
using FrostCompose.App.Models;
using FrostCompose.App.Services;
using FrostCompose.App.Views;
using FrostCompose.Mod.Bf1Robot.UI;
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

await RunTestAsync("LauncherService_DiscoverRepoRoot", () =>
{
    string root = LauncherService.DiscoverRepoRoot(AppContext.BaseDirectory);
    Assert(File.Exists(Path.Combine(root, "scripts", "build.ps1")), $"Could not locate repo root from {AppContext.BaseDirectory} (got {root})");
    return Task.CompletedTask;
});

await RunTestAsync("ModRegistry_DiscoverBf1RobotAndLoadTier2Plugin", () =>
{
    string root = LauncherService.DiscoverRepoRoot(AppContext.BaseDirectory);
    var reg = new ModRegistryService(root);
    var mods = reg.DiscoverAllMods([]);
    var bf1Robot = mods.FirstOrDefault(m => m.Id == "bf1-robot");
    Assert(bf1Robot is not null, "bf1-robot mod.json not discovered");
    Assert(bf1Robot!.LoadStage == "early", $"expected early stage, got {bf1Robot.LoadStage}");
    Assert(bf1Robot.ConfigModeBadge == "自定义 UI", $"expected 自定义 UI, got {bf1Robot.ConfigModeBadge}");

    var (ok, provider, err) = reg.CreateConfigProvider(bf1Robot);
    Assert(ok && provider is not null, $"Tier-2 dynamic plugin load failed: {err}");
    Assert(provider!.DisplayTitle.Contains("Battlefield-Director"), "provider title mismatch");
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

await RunTestAsync("DirectorConfigEngine_113PatchCompilationParity", () =>
{
    string root = LauncherService.DiscoverRepoRoot(AppContext.BaseDirectory);
    string modDir = Path.Combine(root, "mods", "bf1-robot");
    var engine = new DirectorConfigEngine(modDir, "");
    var baseline = engine.LoadBaseline();
    Assert(baseline.Patches.Count == 113, $"Expected 113 baseline rows, got {baseline.Patches.Count}");

    var defState = new DirectorConfigState();
    var (count, text) = engine.CompilePatchesTable(defState);
    Assert(count == 113, $"Default compile should emit 113 rows, got {count}");

    // Verify every compiled row reproduces baseline_v35.json bytes exactly
    var compiledLines = text.Split(['\r', '\n'], StringSplitOptions.RemoveEmptyEntries)
        .Where(l => !l.TrimStart().StartsWith('#'))
        .ToList();
    Assert(compiledLines.Count == 113, $"Expected 113 non-comment lines, got {compiledLines.Count}");
    for (int i = 0; i < 113; ++i)
    {
        var row = baseline.Patches[i];
        string expectedPrefix = $"{row.Rva} | {row.Expect} | {row.Bytes} |";
        Assert(compiledLines[i].StartsWith(expectedPrefix, StringComparison.Ordinal),
            $"Row {i} ({row.Rva}) mismatch:\n  expected: {expectedPrefix}\n  actual:   {compiledLines[i]}");
    }

    // Verify optional row omission (disabling heavy MG removes 4 rows -> 109)
    defState.Modules["fixed_weapons"]["allow_heavy_mg"] = false;
    var (countNoMg, _) = engine.CompilePatchesTable(defState);
    Assert(countNoMg == 109, $"Expected 109 rows with allow_heavy_mg=false, got {countNoMg}");

    // Verify weapon catalog & presets load cleanly
    var weapons = engine.LoadWeaponCatalog(defState.DisabledWeapons);
    Assert(weapons.Count > 50, $"Expected >50 weapons from bf1_class_equipment.json, got {weapons.Count}");
    var presets = engine.ListPresets();
    Assert(presets.Count >= 4, $"Expected >=4 builtin presets, got {presets.Count}");
    return Task.CompletedTask;
});

await RunTestAsync("ModRegistry_DiscoverBaseModAndYieldBadge", () =>
{
    string root = LauncherService.DiscoverRepoRoot(AppContext.BaseDirectory);
    var reg = new ModRegistryService(root);
    var mods = reg.DiscoverAllMods([]);
    var baseMod = mods.FirstOrDefault(m => m.Id == "fcbase_offline-basic");
    Assert(baseMod is not null, "fcbase_offline-basic mod.json not discovered");
    Assert(baseMod!.LoadStage == "early", $"expected early stage, got {baseMod.LoadStage}");
    Assert(baseMod.Manifest?.EnabledByDefault == true, "fcbase_offline-basic should have enabled_by_default=true");
    Assert(baseMod.ConfigModeBadge == "自定义 UI", $"expected 自定义 UI, got {baseMod.ConfigModeBadge}");

    var (ok, provider, err) = reg.CreateConfigProvider(baseMod);
    Assert(ok && provider is not null, $"BaseMod Tier-2 dynamic plugin load failed: {err}");
    Assert(provider!.DisplayTitle.Contains("BaseMod"), $"unexpected title: {provider.DisplayTitle}");

    var zhMod = mods.FirstOrDefault(m => m.Id == "fcbase_zh-hans");
    Assert(zhMod is not null, "fcbase_zh-hans mod.json not discovered");
    Assert(zhMod!.ConfigModeBadge == "Schema", $"expected Schema for fcbase_zh-hans, got {zhMod.ConfigModeBadge}");
    var (zhOk, zhProv, zhErr) = reg.CreateConfigProvider(zhMod);
    Assert(zhOk && zhProv is not null, $"fcbase_zh-hans Tier-1 schema provider failed: {zhErr}");

    // Verify bf1-robot whitelist auto-yield status badge using an isolated temp workspace
    string tmpRoot = Path.Combine(Path.GetTempPath(), "fc_yield_test_" + Guid.NewGuid().ToString("N")[..8]);
    try
    {
        string tmpMods = Path.Combine(tmpRoot, "mods");
        Directory.CreateDirectory(Path.Combine(tmpMods, "fcbase_offline-basic"));
        Directory.CreateDirectory(Path.Combine(tmpMods, "bf1-robot"));
        File.Copy(Path.Combine(root, "mods", "fcbase_offline-basic", "mod.json"), Path.Combine(tmpMods, "fcbase_offline-basic", "mod.json"));
        File.Copy(Path.Combine(root, "mods", "bf1-robot", "mod.json"), Path.Combine(tmpMods, "bf1-robot", "mod.json"));

        var tmpReg = new ModRegistryService(tmpRoot);
        // Case 1: No enabled_mods.json -> fcbase_offline-basic enabled by default, bf1-robot disabled -> NOT yielded
        var d1 = tmpReg.DiscoverAllMods([]);
        var b1 = d1.First(m => m.Id == "fcbase_offline-basic");
        Assert(b1.IsEnabled && !b1.IsAutoYielded, $"Expected fcbase_offline-basic active by default, badge={b1.StatusBadge}");

        // Case 2: Both enabled -> fcbase_offline-basic auto-yields to bf1-robot
        tmpReg.SaveEnabledModIds(["fcbase_offline-basic", "bf1-robot"]);
        var d2 = tmpReg.DiscoverAllMods([]);
        var b2 = d2.First(m => m.Id == "fcbase_offline-basic");
        Assert(b2.IsAutoYielded && b2.StatusBadge == "已自动退让 (bf1-robot)",
            $"Expected yield badge, got '{b2.StatusBadge}'");
    }
    finally
    {
        if (Directory.Exists(tmpRoot)) Directory.Delete(tmpRoot, recursive: true);
    }
    return Task.CompletedTask;
});

Console.WriteLine($"\nSummary: {passed} passed, {failed} failed.");
return failed == 0 ? 0 : 1;
