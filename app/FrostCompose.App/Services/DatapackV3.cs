using System.IO;
using System.IO.Compression;
using System.Security.Cryptography;
using System.Text.Json;
using System.Text.Json.Serialization;
using System.Text.RegularExpressions;

namespace FrostCompose.App.Services;

public sealed record TrustedDatapackRelease(
    [property: JsonPropertyName("archive_sha256")] string ArchiveSha256,
    [property: JsonPropertyName("manifest_sha256")] string ManifestSha256);

public sealed record InstalledDatapackRecord(
    [property: JsonPropertyName("archive_sha256")] string ArchiveSha256,
    [property: JsonPropertyName("generation")] string Generation);

public sealed partial class OfflineEnvironmentService
{
    public const string TargetGameBuild = "5161504";
    private const int ManifestLimit = 256 * 1024;
    private const long PayloadLimit = 8L << 30;
    internal static readonly JsonSerializerOptions StrictJson = new()
    {
        AllowDuplicateProperties = false, UnmappedMemberHandling = JsonUnmappedMemberHandling.Disallow,
        RespectNullableAnnotations = true, RespectRequiredConstructorParameters = true, MaxDepth = 8
    };

    private static bool IsToken(string s) => Regex.IsMatch(s, @"\A[A-Za-z0-9][A-Za-z0-9._-]{0,95}\z") && !s.EndsWith('.');
    private static bool IsPath(string path)
    {
        if (path.Length > 200) return false;
        string[] parts = path.Split('/');
        if (parts.Length > 8 || parts[0].ToLowerInvariant() is "core" or "data" or "patch" or "datapack.json") return false;
        return parts.All(p => IsToken(p) && !Regex.IsMatch(p.Split('.')[0].ToUpperInvariant(), @"\A(CON|PRN|AUX|NUL|COM[0-9]|LPT[0-9])\z"));
    }

    private static DatapackManifest ParseManifest(byte[] bytes, TrustedDatapackRelease release)
    {
        if (Convert.ToHexStringLower(SHA256.HashData(bytes)) != release.ManifestSha256)
            throw new InvalidDataException("清单摘要与可信记录不符");
        var m = JsonSerializer.Deserialize<DatapackManifest>(bytes, StrictJson) ?? throw new InvalidDataException("缺少清单");
        const string version = @"\A(0|[1-9][0-9]{0,5})\.(0|[1-9][0-9]{0,5})\.(0|[1-9][0-9]{0,5})\z";
        if (m.SchemaVersion != RequiredDatapackSchemaVersion || m.Format != RequiredDatapackFormat ||
            m.TargetGame != "bf1" || m.TargetGameBuild != TargetGameBuild || !IsToken(m.Id) || !IsToken(m.HostProfile) ||
            !Regex.IsMatch(m.Version, version) || !Regex.IsMatch(m.MinFrameworkVersion, version) ||
            Version.Parse(m.MinFrameworkVersion) > Version.Parse(CurrentFrameworkVersion) || m.Files.Count is < 1 or > 128 ||
            !m.HostExe.EndsWith(".exe", StringComparison.OrdinalIgnoreCase) || m.HostExe.Contains('/'))
            throw new InvalidDataException("数据包格式、版本或宿主不兼容");
        HashSet<string> paths = new(StringComparer.OrdinalIgnoreCase);
        long remaining = PayloadLimit;
        int hosts = 0;
        foreach (var f in m.Files)
        {
            if (f is null || !IsPath(f.Path) || !paths.Add(f.Path) || f.Size <= 0 || f.Size > remaining ||
                !DefaultTrustedDatapackCatalog.IsValidSha256Hex(f.Sha256) || !IsToken(f.Role))
                throw new InvalidDataException("文件路径、大小、角色或摘要无效");
            remaining -= f.Size;
            if (f.Role == "host_executable")
            {
                if (f.Path != m.HostExe) throw new InvalidDataException("宿主入口不一致");
                hosts++;
            }
        }
        if (hosts != 1) throw new InvalidDataException("必须声明唯一宿主入口");
        return m;
    }

    private static void CheckPath(string path)
    {
        if ((File.GetAttributes(path) & FileAttributes.ReparsePoint) != 0)
            throw new InvalidDataException("数据包路径包含重解析点");
    }

    private static byte[] ReadSmall(string path, int limit)
    {
        CheckPath(path);
        using var stream = File.OpenRead(path);
        if (stream.Length > limit) throw new InvalidDataException("元数据过大");
        byte[] bytes = new byte[(int)stream.Length];
        stream.ReadExactly(bytes);
        return bytes;
    }

    public static bool HasSupportedAssets(string gameDir)
    {
        try
        {
            if (!IsValidBf1GameDirectory(gameDir)) return false;
            foreach (string name in new[] { "Core", "Data", "Patch", "bf1.exe" }) CheckPath(Path.Combine(gameDir, name));
            using var doc = JsonDocument.Parse(ReadSmall(Path.Combine(gameDir, "version.json"), 65536),
                new JsonDocumentOptions { AllowDuplicateProperties = false, MaxDepth = 8 });
            return doc.RootElement.GetProperty("build").GetString() == TargetGameBuild;
        }
        catch (Exception) { return false; }
    }

    private string StorageRoot => Path.Combine(AppRoot, DevMode ? "datapacks-v3-dev" : "datapacks-v3");
    public InstalledDatapackRecord? LoadInstalledDatapackRecord()
    {
        try
        {
            CheckPath(StateDir);
            var r = JsonSerializer.Deserialize<InstalledDatapackRecord>(ReadSmall(InstalledDatapackRecordPath, 4096), StrictJson);
            return r != null && Regex.IsMatch(r.Generation, @"\A[a-f0-9]{32}\z") &&
                DefaultTrustedDatapackCatalog.IsValidSha256Hex(r.ArchiveSha256) ? r : null;
        }
        catch (Exception) { return null; }
    }

    public string DatapackDir => Path.Combine(StorageRoot, LoadInstalledDatapackRecord()?.Generation ?? "uninstalled");
    public string OfflineHostExePath => LoadInstalledDatapackManifest() is { } m ? Path.Combine(DatapackDir, m.HostExe) : "";

    private (DatapackManifest Manifest, string Dir) ReadInstalled()
    {
        var r = LoadInstalledDatapackRecord() ?? throw new InvalidDataException("尚未导入有效的 v3 数据包");
        var release = CurrentCatalog.FindByArchiveSha256(r.ArchiveSha256) ?? throw new InvalidDataException("未找到可信发布记录");
        string dir = Path.Combine(StorageRoot, r.Generation);
        CheckPath(StorageRoot);
        CheckPath(dir);
        return (ParseManifest(ReadSmall(Path.Combine(dir, ManifestName), ManifestLimit), release), dir);
    }

    public DatapackManifest? LoadInstalledDatapackManifest()
    {
        try { return ReadInstalled().Manifest; }
        catch (Exception) { return null; }
    }

    public EnvOperationResult VerifyInstalledDatapackIntegrity()
    {
        try
        {
            var (m, dir) = ReadInstalled();
            var expected = m.Files.ToDictionary(f => f.Path, StringComparer.Ordinal);
            var pending = new Stack<string>();
            pending.Push(dir);
            while (pending.TryPop(out var parent))
            {
                foreach (string path in Directory.EnumerateFileSystemEntries(parent))
                {
                    CheckPath(path);
                    string key = Path.GetRelativePath(dir, path).Replace('\\', '/');
                    if (Directory.Exists(path))
                    {
                        if (!m.Files.Any(f => f.Path.StartsWith(key + "/", StringComparison.Ordinal)))
                            throw new InvalidDataException("存在未声明目录");
                        pending.Push(path);
                    }
                    else if (key != ManifestName && (!expected.Remove(key, out var f) ||
                        new FileInfo(path).Length != f.Size || ComputeSha256(path) != f.Sha256))
                        throw new InvalidDataException($"未声明文件或校验失败：{key}");
                }
            }
            if (expected.Count != 0) throw new InvalidDataException("数据包文件缺失");
            return new(true, $"数据包校验通过（{m.Id} v{m.Version}）");
        }
        catch (Exception ex) { return new(false, ex.Message); }
    }

    public EnvOperationResult ImportDatapack(string archivePath, CancellationToken ct = default)
        => ImportCoreAsync(archivePath, false, ct).GetAwaiter().GetResult();

    public Task<EnvOperationResult> ImportDatapackAsync(string archivePath, CancellationToken ct = default)
        => Task.Run(() => ImportCoreAsync(archivePath, true, ct), ct);

    private async Task<EnvOperationResult> ImportCoreAsync(string path, bool refresh, CancellationToken ct)
    {
        string? staging = null, temp = null;
        try
        {
            if (Path.GetExtension(path)?.ToLowerInvariant() is not (".zip" or ".fcdatapack")) return new(false, "请选择 .fcdatapack 或 .zip 文件");
            if (_processChecker.IsAnyBf1ProcessRunning(out var running)) return new(false, $"请先关闭游戏 ({running})");
            ct.ThrowIfCancellationRequested();
            using var stream = File.OpenRead(path);
            var sha = Convert.ToHexStringLower(await SHA256.HashDataAsync(stream, ct).ConfigureAwait(false));
            if (refresh && CurrentCatalog.FindByArchiveSha256(sha) is null)
            {
                var result = await RefreshTrustedCatalogAsync(ct).ConfigureAwait(false);
                if (!result.Ok) return result;
            }
            if (CurrentCatalog.FindByArchiveSha256(sha) is not { } release) return new(false, "归档不在可信发布记录中");
            stream.Position = 0;
            using var zip = new ZipArchive(stream, ZipArchiveMode.Read);
            if (zip.Entries.Count is < 2 or > 129) return new(false, "数据包条目数量无效");
            var entries = zip.Entries.ToDictionary(e => e.FullName, StringComparer.Ordinal);
            if (!entries.Remove(ManifestName, out var header) || header.Length > ManifestLimit) return new(false, "缺少有效的 datapack.json");
            using var content = new MemoryStream();
            Extract(header, content, header.Length, ct);
            byte[] raw = content.ToArray();
            var m = ParseManifest(raw, release);
            if (m.Files.Count != entries.Count) return new(false, "归档与声明文件集合不同");
            Directory.CreateDirectory(StateDir);
            CheckPath(StateDir);
            using var lease = File.Open(Path.Combine(StateDir, "import.lock"), FileMode.OpenOrCreate, FileAccess.ReadWrite, FileShare.None);
            Directory.CreateDirectory(StorageRoot);
            CheckPath(StorageRoot);
            var record = new InstalledDatapackRecord(sha, Guid.NewGuid().ToString("N"));
            staging = Path.Combine(StorageRoot, record.Generation);
            Directory.CreateDirectory(staging);
            File.WriteAllBytes(Path.Combine(staging, ManifestName), raw);
            foreach (var f in m.Files)
            {
                if (!entries.Remove(f.Path, out var entry) || entry.Length != f.Size) throw new InvalidDataException("归档文件缺失或大小错误");
                var dest = Path.Combine(staging, f.Path);
                Directory.CreateDirectory(Path.GetDirectoryName(dest)!);
                using var output = new FileStream(dest, FileMode.CreateNew, FileAccess.Write, FileShare.None);
                if (Extract(entry, output, f.Size, ct) != f.Sha256) throw new InvalidDataException($"摘要不匹配：{f.Path}");
                output.Flush(true);
            }
            temp = InstalledDatapackRecordPath + "." + record.Generation + ".tmp";
            File.WriteAllBytes(temp, JsonSerializer.SerializeToUtf8Bytes(record));
            ct.ThrowIfCancellationRequested();
            File.Move(temp, InstalledDatapackRecordPath, overwrite: true);
            staging = temp = null;
            return new(true, $"已导入 {m.Id} v{m.Version}");
        }
        catch (OperationCanceledException) { throw; }
        catch (Exception ex) { return new(false, $"数据包导入失败：{ex.Message}"); }
        finally
        {
            try { if (temp != null) File.Delete(temp); } catch (IOException) { }
            try { if (staging != null) Directory.Delete(staging, true); } catch (IOException) { }
        }
    }

    private static string Extract(ZipArchiveEntry entry, Stream dest, long remaining, CancellationToken ct)
    {
        using var source = entry.Open();
        using var hash = IncrementalHash.CreateHash(HashAlgorithmName.SHA256);
        byte[] buffer = new byte[65536];
        while (remaining > 0)
        {
            ct.ThrowIfCancellationRequested();
            int read = source.Read(buffer, 0, (int)Math.Min(remaining, buffer.Length));
            if (read == 0) throw new EndOfStreamException();
            hash.AppendData(buffer, 0, read);
            dest.Write(buffer, 0, read);
            remaining -= read;
        }
        if (source.ReadByte() != -1) throw new InvalidDataException("解压长度超出声明");
        return Convert.ToHexStringLower(hash.GetHashAndReset());
    }
}
