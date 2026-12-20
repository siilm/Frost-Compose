using System.Buffers.Binary;
using System.IO;
using System.IO.Compression;
using System.Runtime.InteropServices;
using System.Security.Cryptography;
using System.Text;
using System.Text.Json;
using System.Text.Json.Serialization;
using System.Text.RegularExpressions;
using FrostCompose.ModUI.Contracts;
using Microsoft.Win32.SafeHandles;

namespace FrostCompose.App.Services;

public sealed class ExternalAssetFileEntryDto
{
    [JsonPropertyName("file")] public string File { get; set; } = "";
    [JsonPropertyName("size")] public ulong Size { get; set; }
    [JsonPropertyName("sha256")] public string Sha256 { get; set; } = "";
}

public sealed class ExternalAssetManifestDto
{
    [JsonPropertyName("schema_version")] public int SchemaVersion { get; set; }
    [JsonPropertyName("format")] public string Format { get; set; } = "";
    [JsonPropertyName("asset_id")] public string AssetId { get; set; } = "";
    [JsonPropertyName("version")] public string Version { get; set; } = "";
    [JsonPropertyName("target_host_build")] public string TargetHostBuild { get; set; } = "";
    [JsonPropertyName("payload_file")] public string PayloadFile { get; set; } = "";
    [JsonPropertyName("size")] public ulong Size { get; set; }
    [JsonPropertyName("sha256")] public string Sha256 { get; set; } = "";
    [JsonPropertyName("files")]
    [JsonIgnore(Condition = JsonIgnoreCondition.WhenWritingNull)]
    public List<ExternalAssetFileEntryDto>? Files { get; set; }
}

public sealed class ExternalAssetImportResult
{
    public bool Ok { get; set; }
    public bool AlreadyInstalled { get; set; }
    public ulong PayloadBytesRead { get; set; }
    public string InstalledDirectory { get; set; } = "";
    public string PayloadPath { get; set; } = "";
    public ExternalAssetManifestDto? Manifest { get; set; }
    public string Error { get; set; } = "";
}

public enum ExternalAssetVerifyStatus
{
    Ok = 0,
    Missing = 1,
    IntegrityFailed = 2,
    InvalidMetadata = 3,
    IoError = 4
}

public sealed class ExternalAssetVerifyResult
{
    public ExternalAssetVerifyStatus Status { get; set; } = ExternalAssetVerifyStatus.Missing;
    public bool ReusedTrustRecord { get; set; }
    public bool Rehashed { get; set; }
    public bool Tampered { get; set; }
    public bool TrustCacheWritten { get; set; }
    public ulong PayloadBytesRead { get; set; }
    public string InstalledDirectory { get; set; } = "";
    public string PayloadPath { get; set; } = "";
    public ExternalAssetManifestDto? Manifest { get; set; }
    public string Error { get; set; } = "";
}

public sealed class InstalledExternalAssetSummary
{
    public required ExternalAssetManifestDto Manifest { get; init; }
    public required string InstalledDirectory { get; init; }
    public required string PayloadPath { get; init; }
    public bool TrustRecordPresent { get; init; }
}

public sealed class ExternalAssetGcResult
{
    public bool Ok { get; set; }
    public int RemovedVersions { get; set; }
    public int RemovedStagingDirs { get; set; }
    public int RetainedUnprovenVersions { get; set; }
    public ulong ReclaimedBytes { get; set; }
    public List<string> RemovedEntries { get; set; } = [];
    public List<string> Warnings { get; set; } = [];
    public string Error { get; set; } = "";
}

/// <summary>
/// Independent .fcasset external asset store (&lt;launcher&gt;/shared_assets/&lt;asset_id&gt;/&lt;sha256&gt;/).
/// Interoperable byte-for-byte with runtime/core/external_asset.cpp (ZIP64 Store, out-of-tree NTFS FileId + USN trust records).
/// </summary>
public static class ExternalAssetService
{
    private const int StreamChunkBytes = 1024 * 1024;
    private const long MaxManifestBytes = 256 * 1024;
    private static readonly Regex Sha256Regex = new(@"\A[0-9a-f]{64}\z", RegexOptions.Compiled);
    private static readonly Regex SemverRegex = new(@"\A[0-9]{1,6}\.[0-9]{1,6}\.[0-9]{1,6}\z", RegexOptions.Compiled);

    public static string DefaultSharedAssetsRoot =>
        DefaultSharedAssetsRootFor(LauncherService.DiscoverRepoRoot(AppContext.BaseDirectory));

    public static string DefaultSharedAssetsRootFor(string installRoot) =>
        Path.Combine(Path.TrimEndingDirectorySeparator(Path.GetFullPath(installRoot)), "shared_assets");

    public static string LegacyLocalAppDataSharedAssetsRoot =>
        Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData), "FrostCompose", "shared_assets");

    public static string ComputeStoreIdentityKey(string sharedAssetsRoot)
    {
        string norm = ModStateService.NormalizePathKey(sharedAssetsRoot);
        if (string.IsNullOrEmpty(norm)) return "";
        return Convert.ToHexString(SHA256.HashData(Encoding.UTF8.GetBytes(norm))).ToLowerInvariant()[..32];
    }

    public static string ResolveVerificationRecordPath(string verificationCacheRoot, string sharedAssetsRoot, string assetId, string sha256)
    {
        string storeKey = ComputeStoreIdentityKey(sharedAssetsRoot);
        string idNorm = (assetId ?? "").Trim().ToLowerInvariant();
        string shaNorm = (sha256 ?? "").Trim().ToLowerInvariant();
        if (string.IsNullOrWhiteSpace(verificationCacheRoot) || string.IsNullOrEmpty(storeKey) ||
            !ModStateService.IsValidToken(idNorm) || !IsValidSha256Hex(shaNorm))
            return "";
        return Path.Combine(verificationCacheRoot, storeKey, idNorm, $"{shaNorm}.json");
    }

    private static string ResolveEffectiveCacheRoot(string? explicitCacheRoot) =>
        string.IsNullOrWhiteSpace(explicitCacheRoot)
            ? ModStateService.DefaultVerificationCacheRoot(ModStateService.DefaultModDataRoot)
            : explicitCacheRoot;

    public static bool IsValidSha256Hex(string? hex) => !string.IsNullOrEmpty(hex) && Sha256Regex.IsMatch(hex);
    public static bool IsValidSemver(string? ver) => !string.IsNullOrEmpty(ver) && SemverRegex.IsMatch(ver.Trim());
    public static bool IsValidRequiredScope(string? s) => (s ?? "").Trim().ToLowerInvariant() is "both" or "server_only" or "client_only" or "optional";
    public static bool IsValidSyncPolicy(string? p) => (p ?? "").Trim().ToLowerInvariant() is "shared" or "host_only" or "local_only";

    private static bool HasReparsePoint(string path)
    {
        try
        {
            if (!File.Exists(path) && !Directory.Exists(path)) return false;
            return (File.GetAttributes(path) & FileAttributes.ReparsePoint) != 0;
        }
        catch { return false; }
    }

    private sealed class TrustFileRecordDto
    {
        [JsonPropertyName("file")] public string File { get; set; } = "";
        [JsonPropertyName("size")] public ulong Size { get; set; }
        [JsonPropertyName("sha256")] public string Sha256 { get; set; } = "";
        [JsonPropertyName("volume_serial")] public string VolumeSerial { get; set; } = "0";
        [JsonPropertyName("file_id_hex")] public string FileIdHex { get; set; } = "";
        [JsonPropertyName("last_write_ft")] public string LastWriteFt { get; set; } = "0";
        [JsonPropertyName("usn_available")] public bool UsnAvailable { get; set; }
        [JsonPropertyName("usn")] public string Usn { get; set; } = "0";
    }

    private sealed class TrustRecordDto
    {
        [JsonPropertyName("schema_version")] public int SchemaVersion { get; set; } = 2;
        [JsonPropertyName("store_key")] public string StoreKey { get; set; } = "";
        [JsonPropertyName("asset_id")] public string AssetId { get; set; } = "";
        [JsonPropertyName("version")] public string Version { get; set; } = "";
        [JsonPropertyName("target_host_build")] public string TargetHostBuild { get; set; } = "";
        [JsonPropertyName("payload_file")] public string PayloadFile { get; set; } = "";
        [JsonPropertyName("size")] public ulong Size { get; set; }
        [JsonPropertyName("sha256")] public string Sha256 { get; set; } = "";
        [JsonPropertyName("volume_serial")] public string VolumeSerial { get; set; } = "0";
        [JsonPropertyName("file_id_hex")] public string FileIdHex { get; set; } = "";
        [JsonPropertyName("last_write_ft")] public string LastWriteFt { get; set; } = "0";
        [JsonPropertyName("usn_available")] public bool UsnAvailable { get; set; }
        [JsonPropertyName("usn")] public string Usn { get; set; } = "0";
        [JsonPropertyName("files")]
        [JsonIgnore(Condition = JsonIgnoreCondition.WhenWritingNull)]
        public List<TrustFileRecordDto>? Files { get; set; }
        [JsonPropertyName("record_sha256")] public string RecordSha256 { get; set; } = "";
    }

    private readonly record struct FileIdentitySnapshot(
        bool Ok,
        ulong VolumeSerial,
        string FileIdHex,
        ulong FileSize,
        ulong LastWriteFt,
        bool UsnAvailable,
        long Usn);

    #region Win32 FileIdInfo + FSCTL_READ_FILE_USN_DATA
    private const uint FILE_READ_ATTRIBUTES = 0x0080;
    private const uint SYNCHRONIZE = 0x00100000;
    private const uint FILE_FLAG_OPEN_REPARSE_POINT = 0x00200000;
    private const uint FSCTL_READ_FILE_USN_DATA = 0x000900EB;
    private const int FileIdInfoClass = 18;

    [StructLayout(LayoutKind.Sequential)]
    private struct FILETIME_WIN
    {
        public uint dwLowDateTime;
        public uint dwHighDateTime;
    }

    [StructLayout(LayoutKind.Sequential)]
    private struct BY_HANDLE_FILE_INFORMATION
    {
        public uint dwFileAttributes;
        public FILETIME_WIN ftCreationTime;
        public FILETIME_WIN ftLastAccessTime;
        public FILETIME_WIN ftLastWriteTime;
        public uint dwVolumeSerialNumber;
        public uint nFileSizeHigh;
        public uint nFileSizeLow;
        public uint nNumberOfLinks;
        public uint nFileIndexHigh;
        public uint nFileIndexLow;
    }

    [StructLayout(LayoutKind.Sequential)]
    private struct FILE_ID_INFO
    {
        public ulong VolumeSerialNumber;
        [MarshalAs(UnmanagedType.ByValArray, SizeConst = 16)]
        public byte[] FileId;
    }

    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    private static extern SafeFileHandle CreateFileW(
        string lpFileName,
        uint dwDesiredAccess,
        uint dwShareMode,
        IntPtr lpSecurityAttributes,
        uint dwCreationDisposition,
        uint dwFlagsAndAttributes,
        IntPtr hTemplateFile);

    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern bool GetFileInformationByHandle(
        SafeFileHandle hFile,
        out BY_HANDLE_FILE_INFORMATION lpFileInformation);

    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern bool GetFileInformationByHandleEx(
        SafeFileHandle hFile,
        int fileInformationClass,
        IntPtr lpFileInformation,
        uint dwBufferSize);

    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern bool DeviceIoControl(
        SafeFileHandle hDevice,
        uint dwIoControlCode,
        IntPtr lpInBuffer,
        uint nInBufferSize,
        byte[] lpOutBuffer,
        uint nOutBufferSize,
        out uint lpBytesReturned,
        IntPtr lpOverlapped);

    private static FileIdentitySnapshot CaptureFileIdentity(string filePath)
    {
        if (HasReparsePoint(filePath)) return default;
        using var handle = CreateFileW(
            filePath,
            FILE_READ_ATTRIBUTES | SYNCHRONIZE,
            0x00000007, // READ | WRITE | DELETE
            IntPtr.Zero,
            3, // OPEN_EXISTING
            FILE_FLAG_OPEN_REPARSE_POINT,
            IntPtr.Zero);
        if (handle.IsInvalid) return default;

        if (!GetFileInformationByHandle(handle, out var bhfi)) return default;
        if ((bhfi.dwFileAttributes & (uint)FileAttributes.ReparsePoint) != 0 ||
            (bhfi.dwFileAttributes & (uint)FileAttributes.Directory) != 0)
            return default;

        ulong fileSize = ((ulong)bhfi.nFileSizeHigh << 32) | bhfi.nFileSizeLow;
        ulong lastWriteFt = ((ulong)bhfi.ftLastWriteTime.dwHighDateTime << 32) | bhfi.ftLastWriteTime.dwLowDateTime;

        ulong volumeSerial;
        string fileIdHex;
        IntPtr mem = Marshal.AllocHGlobal(24);
        try
        {
            if (GetFileInformationByHandleEx(handle, FileIdInfoClass, mem, 24))
            {
                volumeSerial = (ulong)Marshal.ReadInt64(mem, 0);
                byte[] idBytes = new byte[16];
                Marshal.Copy(mem + 8, idBytes, 0, 16);
                fileIdHex = Convert.ToHexString(idBytes).ToLowerInvariant();
            }
            else
            {
                volumeSerial = bhfi.dwVolumeSerialNumber;
                byte[] fallback = new byte[16];
                BinaryPrimitives.WriteUInt32LittleEndian(fallback.AsSpan(0, 4), bhfi.nFileIndexLow);
                BinaryPrimitives.WriteUInt32LittleEndian(fallback.AsSpan(4, 4), bhfi.nFileIndexHigh);
                fileIdHex = Convert.ToHexString(fallback).ToLowerInvariant();
            }
        }
        finally
        {
            Marshal.FreeHGlobal(mem);
        }

        bool usnAvailable = false;
        long usn = 0;
        byte[] usnBuf = new byte[4096];
        if (DeviceIoControl(handle, FSCTL_READ_FILE_USN_DATA, IntPtr.Zero, 0, usnBuf, (uint)usnBuf.Length, out uint bytesRet, IntPtr.Zero) &&
            bytesRet >= 60)
        {
            ushort major = BinaryPrimitives.ReadUInt16LittleEndian(usnBuf.AsSpan(4, 2));
            if (major == 2)
            {
                usn = BinaryPrimitives.ReadInt64LittleEndian(usnBuf.AsSpan(24, 8));
                usnAvailable = true;
            }
            else if (major == 3 && bytesRet >= 76)
            {
                usn = BinaryPrimitives.ReadInt64LittleEndian(usnBuf.AsSpan(40, 8));
                usnAvailable = true;
            }
        }

        return new FileIdentitySnapshot(true, volumeSerial, fileIdHex, fileSize, lastWriteFt, usnAvailable, usn);
    }
    #endregion

    public static string ComputeBundleSha256(IReadOnlyList<ExternalAssetFileEntryDto>? files)
    {
        if (files is null || files.Count == 0) return "";
        var sorted = files
            .Select(f => new ExternalAssetFileEntryDto
            {
                File = f.File,
                Size = f.Size,
                Sha256 = (f.Sha256 ?? "").Trim().ToLowerInvariant()
            })
            .OrderBy(f => f.File, StringComparer.Ordinal)
            .ToList();
        var sb = new StringBuilder();
        sb.Append("fcasset-bundle-v1\n");
        foreach (var f in sorted)
        {
            if (!ModStateService.IsValidToken(f.File) || f.Size == 0 || !IsValidSha256Hex(f.Sha256)) return "";
            sb.Append(f.File).Append('|').Append(f.Size).Append('|').Append(f.Sha256).Append('\n');
        }
        return Convert.ToHexString(SHA256.HashData(Encoding.UTF8.GetBytes(sb.ToString()))).ToLowerInvariant();
    }

    private static List<ExternalAssetFileEntryDto> EffectiveManifestFiles(ExternalAssetManifestDto m)
    {
        if (m.Files is { Count: > 0 }) return m.Files;
        return [new ExternalAssetFileEntryDto { File = m.PayloadFile, Size = m.Size, Sha256 = m.Sha256 }];
    }

    private static string ComputeTrustDigest(TrustRecordDto tr)
    {
        string payload;
        if (tr.SchemaVersion == 3)
        {
            var sb = new StringBuilder();
            sb.Append($"fcasset-trust-v3|{tr.StoreKey}|{tr.AssetId}|{tr.Version}|{tr.TargetHostBuild}|{tr.PayloadFile}|{tr.Size}|{tr.Sha256}");
            foreach (var f in (tr.Files ?? []).OrderBy(x => x.File, StringComparer.Ordinal))
            {
                sb.Append($"|{f.File}|{f.Size}|{f.Sha256.ToLowerInvariant()}|{f.VolumeSerial}|{f.FileIdHex.ToLowerInvariant()}|{f.LastWriteFt}|{(f.UsnAvailable ? 1 : 0)}|{f.Usn}");
            }
            payload = sb.ToString();
        }
        else
        {
            payload = $"fcasset-trust-v2|{tr.StoreKey}|{tr.AssetId}|{tr.Version}|{tr.TargetHostBuild}|{tr.PayloadFile}|{tr.Size}|{tr.Sha256}|{tr.VolumeSerial}|{tr.FileIdHex}|{tr.LastWriteFt}|{(tr.UsnAvailable ? 1 : 0)}|{tr.Usn}";
        }
        return Convert.ToHexString(SHA256.HashData(Encoding.UTF8.GetBytes(payload))).ToLowerInvariant();
    }

    private static bool TryValidateManifest(ExternalAssetManifestDto? m, out string error)
    {
        error = "";
        if (m is null) { error = "missing fcasset.json"; return false; }
        if (m.SchemaVersion != 1) { error = "fcasset.json requires schema_version=1"; return false; }
        if (m.Format != "fcasset") { error = "fcasset.json requires format=\"fcasset\""; return false; }
        m.AssetId = (m.AssetId ?? "").Trim().ToLowerInvariant();
        m.Sha256 = (m.Sha256 ?? "").Trim().ToLowerInvariant();
        if (!ModStateService.IsValidToken(m.AssetId)) { error = "invalid asset_id"; return false; }
        if (!IsValidSemver(m.Version)) { error = "invalid version"; return false; }
        if (!ModStateService.IsValidToken(m.TargetHostBuild)) { error = "invalid target_host_build"; return false; }
        if (!ModStateService.IsValidToken(m.PayloadFile) ||
            string.Equals(m.PayloadFile, "fcasset.json", StringComparison.OrdinalIgnoreCase) ||
            string.Equals(m.PayloadFile, "asset.json", StringComparison.OrdinalIgnoreCase))
        {
            error = "invalid payload_file";
            return false;
        }
        if (m.Size == 0) { error = "size must be > 0"; return false; }
        if (!IsValidSha256Hex(m.Sha256)) { error = "invalid sha256"; return false; }
        if (m.Files is not null)
        {
            if (m.Files.Count == 0 || m.Files.Count > 15) { error = "fcasset.json files must contain 1..15 entries"; return false; }
            var seen = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
            bool hasPrimary = false;
            ulong totalSize = 0;
            foreach (var fe in m.Files)
            {
                if (!ModStateService.IsValidToken(fe.File) ||
                    string.Equals(fe.File, "fcasset.json", StringComparison.OrdinalIgnoreCase) ||
                    string.Equals(fe.File, "asset.json", StringComparison.OrdinalIgnoreCase) ||
                    !seen.Add(fe.File))
                {
                    error = "invalid or duplicate entry in fcasset.json files";
                    return false;
                }
                fe.Sha256 = (fe.Sha256 ?? "").Trim().ToLowerInvariant();
                if (fe.Size == 0 || !IsValidSha256Hex(fe.Sha256))
                {
                    error = "invalid file size or sha256 in fcasset.json files";
                    return false;
                }
                if (fe.File == m.PayloadFile) hasPrimary = true;
                if (fe.Size > ulong.MaxValue - totalSize) { error = "files total size overflow"; return false; }
                totalSize += fe.Size;
            }
            if (!hasPrimary) { error = "payload_file must exist in fcasset.json files"; return false; }
            if (totalSize != m.Size) { error = "fcasset.json size must equal sum of files sizes"; return false; }
            string expectedBundleSha = ComputeBundleSha256(m.Files);
            if (string.IsNullOrEmpty(expectedBundleSha) || expectedBundleSha != m.Sha256)
            {
                error = "fcasset.json sha256 does not match canonical bundle digest";
                return false;
            }
        }
        return true;
    }

    private static long _tmpSeq;

    private static void WriteTextAtomic(string targetPath, string content)
    {
        string dir = Path.GetDirectoryName(targetPath)!;
        long seq = Interlocked.Increment(ref _tmpSeq);
        string tmp = Path.Combine(dir, $"{Path.GetFileName(targetPath)}.tmp.{Environment.ProcessId}.{Environment.CurrentManagedThreadId}.{seq}");
        try
        {
            byte[] bytes = Encoding.UTF8.GetBytes(content);
            using (var fs = new FileStream(tmp, FileMode.Create, FileAccess.Write, FileShare.None, 65536, FileOptions.WriteThrough))
            {
                fs.Write(bytes, 0, bytes.Length);
                fs.Flush(true);
            }
            File.Move(tmp, targetPath, overwrite: true);
        }
        catch
        {
            try { if (File.Exists(tmp)) File.Delete(tmp); } catch { }
            throw;
        }
    }

    private static bool TryWriteTrustRecordOutOfTree(string verificationCacheRoot, string sharedAssetsRoot, string verDir, ExternalAssetManifestDto m)
    {
        try
        {
            if (string.IsNullOrWhiteSpace(verificationCacheRoot) || ModStateService.HasLinkedAncestor(verificationCacheRoot) ||
                ModStateService.PathsOverlap(verificationCacheRoot, sharedAssetsRoot)) return false;
            string storeKey = ComputeStoreIdentityKey(sharedAssetsRoot);
            if (string.IsNullOrEmpty(storeKey)) return false;

            var tr = new TrustRecordDto
            {
                StoreKey = storeKey,
                AssetId = m.AssetId,
                Version = m.Version,
                TargetHostBuild = m.TargetHostBuild,
                PayloadFile = m.PayloadFile,
                Size = m.Size,
                Sha256 = m.Sha256,
            };

            if (m.Files is not { Count: > 0 })
            {
                string payloadPath = Path.Combine(verDir, m.PayloadFile);
                var id = CaptureFileIdentity(payloadPath);
                if (!id.Ok || id.FileSize != m.Size) return false;
                tr.SchemaVersion = 2;
                tr.VolumeSerial = id.VolumeSerial.ToString();
                tr.FileIdHex = id.FileIdHex;
                tr.LastWriteFt = id.LastWriteFt.ToString();
                tr.UsnAvailable = id.UsnAvailable;
                tr.Usn = id.Usn.ToString();
            }
            else
            {
                tr.SchemaVersion = 3;
                tr.Files = new List<TrustFileRecordDto>(m.Files.Count);
                foreach (var fe in m.Files)
                {
                    var id = CaptureFileIdentity(Path.Combine(verDir, fe.File));
                    if (!id.Ok || id.FileSize != fe.Size) return false;
                    tr.Files.Add(new TrustFileRecordDto
                    {
                        File = fe.File,
                        Size = fe.Size,
                        Sha256 = fe.Sha256,
                        VolumeSerial = id.VolumeSerial.ToString(),
                        FileIdHex = id.FileIdHex,
                        LastWriteFt = id.LastWriteFt.ToString(),
                        UsnAvailable = id.UsnAvailable,
                        Usn = id.Usn.ToString()
                    });
                }
            }

            Directory.CreateDirectory(verificationCacheRoot);
            if (HasReparsePoint(verificationCacheRoot)) return false;
            string storeDir = Path.Combine(verificationCacheRoot, storeKey);
            if (HasReparsePoint(storeDir)) return false;
            Directory.CreateDirectory(storeDir);
            string assetDir = Path.Combine(storeDir, m.AssetId);
            if (HasReparsePoint(assetDir)) return false;
            Directory.CreateDirectory(assetDir);

            string targetPath = Path.Combine(assetDir, $"{m.Sha256}.json");
            if (HasReparsePoint(targetPath)) return false;

            tr.RecordSha256 = ComputeTrustDigest(tr);
            WriteTextAtomic(targetPath, JsonSerializer.Serialize(tr) + "\n");
            return true;
        }
        catch
        {
            return false;
        }
    }

    internal sealed class MaintenanceLockHandle : IDisposable
    {
        private readonly Mutex _mutex;
        private readonly FileStream _file;
        private bool _disposed;

        public MaintenanceLockHandle(Mutex mutex, FileStream file)
        {
            _mutex = mutex;
            _file = file;
        }

        public void Dispose()
        {
            if (_disposed) return;
            _disposed = true;
            try { _file.Dispose(); } catch { }
            try { _mutex.ReleaseMutex(); } catch { }
            try { _mutex.Dispose(); } catch { }
        }
    }

    internal static MaintenanceLockHandle BeginMaintenance(string root)
    {
        Directory.CreateDirectory(root);
        string path = Path.Combine(root, ".maintenance.lock");
        if (HasReparsePoint(root) || HasReparsePoint(path)) throw new IOException("Invalid linked asset store");

        string storeKey = ComputeStoreIdentityKey(root);
        var mtx = new Mutex(false, $"Local\\FC_AssetStoreMaint_{storeKey}");
        bool acquired = false;
        try
        {
            try { acquired = mtx.WaitOne(0); }
            catch (AbandonedMutexException) { acquired = true; }
            if (!acquired) throw new IOException("External asset store busy");

            var fs = new FileStream(path, FileMode.OpenOrCreate, FileAccess.ReadWrite, FileShare.None);
            return new MaintenanceLockHandle(mtx, fs);
        }
        catch
        {
            if (acquired) { try { mtx.ReleaseMutex(); } catch { } }
            mtx.Dispose();
            throw;
        }
    }

    private static void TryRegisterStoreConsumerLocked(string sharedAssetsRoot, string? consumerModsDir)
    {
        if (string.IsNullOrWhiteSpace(consumerModsDir) || HasReparsePoint(consumerModsDir)) return;
        string regPath = Path.Combine(sharedAssetsRoot, ".store_consumers.json");
        if (HasReparsePoint(regPath)) return;
        try
        {
            var byKey = new SortedDictionary<string, string>(StringComparer.Ordinal);
            if (File.Exists(regPath))
            {
                var existing = JsonSerializer.Deserialize<List<string>>(File.ReadAllText(regPath, Encoding.UTF8));
                if (existing is null) return; // do not overwrite corrupt consumer list
                foreach (string d in existing)
                {
                    string k = ModStateService.NormalizePathKey(d);
                    if (!string.IsNullOrEmpty(k)) byKey[k] = Path.GetFullPath(d);
                }
            }
            string ck = ModStateService.NormalizePathKey(consumerModsDir);
            if (!string.IsNullOrEmpty(ck)) byKey[ck] = Path.GetFullPath(consumerModsDir);
            WriteTextAtomic(regPath, JsonSerializer.Serialize(byKey.Values.ToList()) + "\n");
        }
        catch { /* non-fatal */ }
    }

    public static (bool Ok, HashSet<(string AssetId, string Sha256)> ReferencedPairs, List<string> UnprovenConsumers, string Error)
        CollectStoreReferencedAssets(string sharedAssetsRoot, IEnumerable<string> modsDirs)
    {
        var refs = new HashSet<(string AssetId, string Sha256)>();
        var unproven = new List<string>();
        var allDirs = new SortedDictionary<string, string>(StringComparer.Ordinal);
        foreach (string d in modsDirs)
        {
            if (string.IsNullOrWhiteSpace(d)) continue;
            string k = ModStateService.NormalizePathKey(d);
            if (!string.IsNullOrEmpty(k)) allDirs[k] = Path.GetFullPath(d);
        }

        string regPath = Path.Combine(sharedAssetsRoot, ".store_consumers.json");
        if (File.Exists(regPath))
        {
            if (HasReparsePoint(regPath))
            {
                unproven.Add(".store_consumers.json (reparse point)");
            }
            else
            {
                try
                {
                    var registered = JsonSerializer.Deserialize<List<string>>(File.ReadAllText(regPath, Encoding.UTF8));
                    if (registered is null) unproven.Add(".store_consumers.json (invalid)");
                    else
                    {
                        foreach (string d in registered)
                        {
                            string k = ModStateService.NormalizePathKey(d);
                            if (!string.IsNullOrEmpty(k)) allDirs[k] = Path.GetFullPath(d);
                        }
                    }
                }
                catch
                {
                    unproven.Add(".store_consumers.json (corrupt)");
                }
            }
        }

        if (allDirs.Count == 0)
        {
            return (false, refs, unproven, "No mods directory available to establish external asset references");
        }

        var jsonOpts = new JsonSerializerOptions { PropertyNameCaseInsensitive = true };
        foreach (var (key, modsDir) in allDirs)
        {
            if (HasReparsePoint(modsDir) || !Directory.Exists(modsDir))
            {
                unproven.Add($"{key} (missing, linked, or inaccessible)");
                continue;
            }
            try
            {
                bool ok = true;
                foreach (string dir in Directory.EnumerateDirectories(modsDir))
                {
                    if (HasReparsePoint(dir)) { ok = false; break; }
                    string mp = Path.Combine(dir, "mod.json");
                    if (!File.Exists(mp)) continue;
                    if (HasReparsePoint(mp)) { ok = false; break; }
                    var m = JsonSerializer.Deserialize<ModManifestDto>(File.ReadAllText(mp, Encoding.UTF8), jsonOpts);
                    if (m is null || !ModAuditService.AuditManifest(SolverModInput.FromManifest(m, true)).Ok)
                    {
                        ok = false;
                        break;
                    }
                    if (m.ExternalAssets is not null)
                    {
                        foreach (var ea in m.ExternalAssets)
                        {
                            refs.Add(((ea.AssetId ?? "").Trim().ToLowerInvariant(), (ea.Sha256 ?? "").Trim().ToLowerInvariant()));
                        }
                    }
                }
                if (!ok) unproven.Add($"{key} (invalid or unreadable mod manifest)");
            }
            catch
            {
                unproven.Add($"{key} (unreadable)");
            }
        }

        return (true, refs, unproven, "");
    }

    public static ExternalAssetImportResult ImportArchive(
        string archivePath,
        string sharedAssetsRoot,
        string? expectedAssetId = null,
        string? expectedSha256 = null,
        ulong expectedSize = 0,
        string? expectedHostBuild = null,
        ulong abortAfterBytes = 0,
        string? verificationCacheRoot = null,
        string? consumerModsDir = null,
        Action<ulong, ulong>? progressCallback = null)
    {
        var result = new ExternalAssetImportResult();
        if (string.IsNullOrWhiteSpace(sharedAssetsRoot) || HasReparsePoint(sharedAssetsRoot))
        {
            result.Error = "invalid shared_assets root";
            return result;
        }
        if (HasReparsePoint(archivePath) || !File.Exists(archivePath))
        {
            result.Error = "archive missing or is a reparse point";
            return result;
        }

        string stageDir = "";
        try
        {
            using var arcStream = new FileStream(archivePath, FileMode.Open, FileAccess.Read, FileShare.Read, StreamChunkBytes, FileOptions.SequentialScan);
            using var zip = new ZipArchive(arcStream, ZipArchiveMode.Read, leaveOpen: false);
            if (zip.Entries.Count < 2 || zip.Entries.Count > 16)
            {
                result.Error = ".fcasset must contain fcasset.json and 1..15 declared payload files";
                return result;
            }

            var manifestEntries = zip.Entries.Where(e => string.Equals(e.FullName, "fcasset.json", StringComparison.OrdinalIgnoreCase)).ToList();
            if (manifestEntries.Count != 1)
            {
                result.Error = "missing or duplicate fcasset.json";
                return result;
            }
            var manifestEntry = manifestEntries[0];
            if (manifestEntry.Length <= 0 || manifestEntry.Length > MaxManifestBytes)
            {
                result.Error = "missing or oversized fcasset.json";
                return result;
            }

            ExternalAssetManifestDto? manifest;
            using (var ms = manifestEntry.Open())
            {
                manifest = JsonSerializer.Deserialize<ExternalAssetManifestDto>(ms);
            }
            if (!TryValidateManifest(manifest, out string valErr) || manifest is null)
            {
                result.Error = valErr;
                return result;
            }
            var validManifest = manifest;

            if (!string.IsNullOrWhiteSpace(expectedAssetId) && !string.Equals(expectedAssetId.Trim(), validManifest.AssetId, StringComparison.OrdinalIgnoreCase))
            {
                result.Error = "asset_id mismatch";
                return result;
            }
            if (!string.IsNullOrWhiteSpace(expectedSha256) && !string.Equals(expectedSha256.Trim(), validManifest.Sha256, StringComparison.OrdinalIgnoreCase))
            {
                result.Error = "sha256 mismatch";
                return result;
            }
            if (expectedSize > 0 && expectedSize != validManifest.Size)
            {
                result.Error = "size mismatch";
                return result;
            }
            if (!string.IsNullOrWhiteSpace(expectedHostBuild) && !string.Equals(expectedHostBuild.Trim(), validManifest.TargetHostBuild, StringComparison.Ordinal))
            {
                result.Error = "target_host_build mismatch";
                return result;
            }

            var declaredFiles = EffectiveManifestFiles(validManifest);
            if (zip.Entries.Count != 1 + declaredFiles.Count)
            {
                result.Error = ".fcasset entry count does not match declared files";
                return result;
            }
            var payloadEntries = new List<ZipArchiveEntry>(declaredFiles.Count);
            foreach (var df in declaredFiles)
            {
                var entry = zip.Entries.FirstOrDefault(e => e != manifestEntry && e.FullName == df.File);
                if (entry is null)
                {
                    result.Error = $"declared payload file missing in archive: {df.File}";
                    return result;
                }
                if ((ulong)entry.Length != df.Size)
                {
                    result.Error = $"archive payload size mismatch for {df.File}";
                    return result;
                }
                payloadEntries.Add(entry);
            }

            using var maintenance = BeginMaintenance(sharedAssetsRoot);
            string cacheRoot = ResolveEffectiveCacheRoot(verificationCacheRoot);
            string finalParent = Path.Combine(sharedAssetsRoot, validManifest.AssetId);
            string finalDir = Path.Combine(finalParent, validManifest.Sha256);
            if (HasReparsePoint(finalParent) || HasReparsePoint(finalDir) || HasReparsePoint(Path.Combine(sharedAssetsRoot, ".staging")))
                throw new IOException("Invalid linked asset destination");
            if (Directory.Exists(finalDir))
            {
                var existing = VerifyInstalledAsset(sharedAssetsRoot, validManifest.AssetId, validManifest.Sha256,
                    validManifest.Size, validManifest.TargetHostBuild, forceRehash: false, verificationCacheRoot: cacheRoot);
                if (existing.Status == ExternalAssetVerifyStatus.Ok)
                {
                    TryRegisterStoreConsumerLocked(sharedAssetsRoot, consumerModsDir);
                    result.Ok = true;
                    result.AlreadyInstalled = true;
                    result.PayloadBytesRead = existing.PayloadBytesRead;
                    result.InstalledDirectory = finalDir;
                    result.PayloadPath = existing.PayloadPath;
                    result.Manifest = validManifest;
                    return result;
                }
                if (existing.Status == ExternalAssetVerifyStatus.IoError) throw new IOException(existing.Error);
            }

            string stagingRoot = Path.Combine(sharedAssetsRoot, ".staging");
            Directory.CreateDirectory(stagingRoot);
            stageDir = Path.Combine(stagingRoot, $"import_{Environment.ProcessId}_{Guid.NewGuid():N}");
            Directory.CreateDirectory(stageDir);

            byte[] buf = new byte[StreamChunkBytes];
            ulong grandTotalRead = 0;
            ulong lastReportedBytes = 0;
            const ulong reportStepBytes = 16UL * 1024UL * 1024UL;
            progressCallback?.Invoke(0, validManifest.Size);

            for (int fi = 0; fi < declaredFiles.Count; fi++)
            {
                var df = declaredFiles[fi];
                var pe = payloadEntries[fi];
                string stagedPayload = Path.Combine(stageDir, df.File);
                using var hasher = IncrementalHash.CreateHash(HashAlgorithmName.SHA256);
                ulong fileRead = 0;

                using (var src = pe.Open())
                using (var dst = new FileStream(stagedPayload, FileMode.Create, FileAccess.Write, FileShare.None, StreamChunkBytes, FileOptions.WriteThrough))
                {
                    int n;
                    while ((n = src.Read(buf, 0, buf.Length)) > 0)
                    {
                        fileRead += (ulong)n;
                        grandTotalRead += (ulong)n;
                        if (fileRead > df.Size) throw new InvalidDataException($"Payload exceeds declared size: {df.File}");
                        result.PayloadBytesRead = grandTotalRead;
                        if (abortAfterBytes > 0 && grandTotalRead >= abortAfterBytes)
                        {
                            result.Error = "import interrupted before completion";
                            return result;
                        }
                        hasher.AppendData(buf, 0, n);
                        dst.Write(buf, 0, n);
                        if (progressCallback is not null && grandTotalRead - lastReportedBytes >= reportStepBytes)
                        {
                            lastReportedBytes = grandTotalRead;
                            progressCallback(grandTotalRead, validManifest.Size);
                        }
                    }
                    dst.Flush(true);
                }

                string actualSha = Convert.ToHexString(hasher.GetHashAndReset()).ToLowerInvariant();
                if (fileRead != df.Size || actualSha != df.Sha256)
                {
                    Directory.Delete(stageDir, recursive: true);
                    result.Error = $"payload verification failed for {df.File} (expected {df.Sha256}, actual {actualSha})";
                    return result;
                }
            }
            progressCallback?.Invoke(validManifest.Size, validManifest.Size);

            WriteTextAtomic(Path.Combine(stageDir, "asset.json"), JsonSerializer.Serialize(validManifest) + "\n");
            Directory.CreateDirectory(finalParent);
            string backup = stageDir + ".previous";
            if (Directory.Exists(finalDir)) Directory.Move(finalDir, backup);
            try { Directory.Move(stageDir, finalDir); }
            catch
            {
                if (Directory.Exists(backup)) Directory.Move(backup, finalDir);
                throw;
            }
            stageDir = "";
            if (Directory.Exists(backup)) Directory.Delete(backup, recursive: true);
            TryRegisterStoreConsumerLocked(sharedAssetsRoot, consumerModsDir);
            TryWriteTrustRecordOutOfTree(cacheRoot, sharedAssetsRoot, finalDir, validManifest);

            result.Ok = true;
            result.InstalledDirectory = finalDir;
            result.PayloadPath = Path.Combine(finalDir, validManifest.PayloadFile);
            result.Manifest = validManifest;
            return result;
        }
        catch (Exception ex)
        {
            if (!string.IsNullOrEmpty(stageDir) && Directory.Exists(stageDir) && abortAfterBytes == 0)
            {
                try { Directory.Delete(stageDir, recursive: true); } catch { }
            }
            result.Error = ex.Message;
            return result;
        }
    }

    public static ExternalAssetVerifyResult VerifyInstalledAsset(
        string sharedAssetsRoot,
        string assetId,
        string expectedSha256,
        ulong expectedSize = 0,
        string? expectedHostBuild = null,
        bool forceRehash = false,
        string? verificationCacheRoot = null,
        bool disableUsnFastPath = false)
    {
        var result = new ExternalAssetVerifyResult();
        string idNorm = (assetId ?? "").Trim().ToLowerInvariant();
        string shaNorm = (expectedSha256 ?? "").Trim().ToLowerInvariant();
        if (!ModStateService.IsValidToken(idNorm) || !IsValidSha256Hex(shaNorm))
        {
            result.Status = ExternalAssetVerifyStatus.InvalidMetadata;
            result.Error = "invalid asset_id or sha256";
            return result;
        }
        if (string.IsNullOrWhiteSpace(sharedAssetsRoot) || HasReparsePoint(sharedAssetsRoot))
        {
            result.Status = ExternalAssetVerifyStatus.IoError;
            result.Error = "invalid shared_assets root";
            return result;
        }

        string idDir = Path.Combine(sharedAssetsRoot, idNorm);
        string verDir = Path.Combine(idDir, shaNorm);
        if (!Directory.Exists(verDir))
        {
            result.Status = ExternalAssetVerifyStatus.Missing;
            result.Error = $"external asset not installed: {idNorm}@{shaNorm[..12]}";
            return result;
        }
        if (HasReparsePoint(idDir) || HasReparsePoint(verDir))
        {
            result.Status = ExternalAssetVerifyStatus.IntegrityFailed;
            result.Tampered = true;
            result.Error = "reparse point detected inside shared_assets tree";
            return result;
        }

        string manifestPath = Path.Combine(verDir, "asset.json");
        if (HasReparsePoint(manifestPath) || !File.Exists(manifestPath))
        {
            result.Status = ExternalAssetVerifyStatus.InvalidMetadata;
            result.Error = "missing asset.json";
            return result;
        }

        ExternalAssetManifestDto? manifest;
        try
        {
            manifest = JsonSerializer.Deserialize<ExternalAssetManifestDto>(File.ReadAllText(manifestPath, Encoding.UTF8));
        }
        catch (Exception ex)
        {
            result.Status = ExternalAssetVerifyStatus.InvalidMetadata;
            result.Error = ex.Message;
            return result;
        }
        if (!TryValidateManifest(manifest, out string valErr) || manifest is null)
        {
            result.Status = ExternalAssetVerifyStatus.InvalidMetadata;
            result.Error = valErr;
            return result;
        }
        var validManifest = manifest;
        if (validManifest.AssetId != idNorm || validManifest.Sha256 != shaNorm)
        {
            result.Status = ExternalAssetVerifyStatus.IntegrityFailed;
            result.Tampered = true;
            result.Error = "asset.json identity does not match directory";
            return result;
        }
        if (expectedSize > 0 && validManifest.Size != expectedSize)
        {
            result.Status = ExternalAssetVerifyStatus.IntegrityFailed;
            result.Tampered = true;
            result.Error = "asset size mismatch";
            return result;
        }
        if (!string.IsNullOrWhiteSpace(expectedHostBuild) && validManifest.TargetHostBuild != expectedHostBuild.Trim())
        {
            result.Status = ExternalAssetVerifyStatus.InvalidMetadata;
            result.Error = "target_host_build mismatch";
            return result;
        }

        var declaredFiles = EffectiveManifestFiles(validManifest);
        foreach (var df in declaredFiles)
        {
            string fp = Path.Combine(verDir, df.File);
            if (HasReparsePoint(fp) || !File.Exists(fp))
            {
                result.Status = ExternalAssetVerifyStatus.Missing;
                result.Error = $"payload file missing: {df.File}";
                return result;
            }
        }
        string payloadPath = Path.Combine(verDir, validManifest.PayloadFile);

        result.InstalledDirectory = verDir;
        result.PayloadPath = payloadPath;
        result.Manifest = validManifest;

        string cacheRoot = ResolveEffectiveCacheRoot(verificationCacheRoot);
        string storeKey = ComputeStoreIdentityKey(sharedAssetsRoot);
        string trustPath = ResolveVerificationRecordPath(cacheRoot, sharedAssetsRoot, idNorm, shaNorm);

        if (!forceRehash && !disableUsnFastPath && !string.IsNullOrEmpty(trustPath))
        {
            if (!HasReparsePoint(trustPath) && File.Exists(trustPath))
            {
                try
                {
                    var tr = JsonSerializer.Deserialize<TrustRecordDto>(File.ReadAllText(trustPath, Encoding.UTF8));
                    if (tr is not null &&
                        tr.StoreKey.Equals(storeKey, StringComparison.OrdinalIgnoreCase) &&
                        tr.RecordSha256.Equals(ComputeTrustDigest(tr), StringComparison.OrdinalIgnoreCase) &&
                        tr.AssetId == validManifest.AssetId &&
                        tr.Version == validManifest.Version &&
                        tr.TargetHostBuild == validManifest.TargetHostBuild &&
                        tr.PayloadFile == validManifest.PayloadFile &&
                        tr.Size == validManifest.Size &&
                        tr.Sha256 == validManifest.Sha256)
                    {
                        if (validManifest.Files is not { Count: > 0 } && tr.SchemaVersion == 2)
                        {
                            var cur = CaptureFileIdentity(payloadPath);
                            if (cur.Ok && cur.UsnAvailable && tr.UsnAvailable &&
                                tr.VolumeSerial == cur.VolumeSerial.ToString() &&
                                tr.FileIdHex.Equals(cur.FileIdHex, StringComparison.OrdinalIgnoreCase) &&
                                tr.Size == cur.FileSize &&
                                tr.LastWriteFt == cur.LastWriteFt.ToString() &&
                                tr.Usn == cur.Usn.ToString())
                            {
                                result.Status = ExternalAssetVerifyStatus.Ok;
                                result.ReusedTrustRecord = true;
                                result.PayloadBytesRead = 0;
                                return result;
                            }
                        }
                        else if (validManifest.Files is { Count: > 0 } && tr.SchemaVersion == 3 &&
                                 tr.Files is not null && tr.Files.Count == validManifest.Files.Count)
                        {
                            bool allMatch = true;
                            foreach (var df in validManifest.Files)
                            {
                                var tf = tr.Files.FirstOrDefault(x => x.File == df.File);
                                var cur = CaptureFileIdentity(Path.Combine(verDir, df.File));
                                if (tf is null || !cur.Ok || !cur.UsnAvailable || !tf.UsnAvailable ||
                                    tf.Size != df.Size ||
                                    !tf.Sha256.Equals(df.Sha256, StringComparison.OrdinalIgnoreCase) ||
                                    tf.VolumeSerial != cur.VolumeSerial.ToString() ||
                                    !tf.FileIdHex.Equals(cur.FileIdHex, StringComparison.OrdinalIgnoreCase) ||
                                    tf.Size != cur.FileSize ||
                                    tf.LastWriteFt != cur.LastWriteFt.ToString() ||
                                    tf.Usn != cur.Usn.ToString())
                                {
                                    allMatch = false;
                                    break;
                                }
                            }
                            if (allMatch)
                            {
                                result.Status = ExternalAssetVerifyStatus.Ok;
                                result.ReusedTrustRecord = true;
                                result.PayloadBytesRead = 0;
                                return result;
                            }
                        }
                    }
                }
                catch { /* fall through to full rehash */ }
            }
        }

        try
        {
            byte[] buf = new byte[StreamChunkBytes];
            ulong totalBytesRead = 0;
            foreach (var df in declaredFiles)
            {
                string fp = Path.Combine(verDir, df.File);
                using var hasher = IncrementalHash.CreateHash(HashAlgorithmName.SHA256);
                ulong fileTotal = 0;
                using (var fs = new FileStream(fp, FileMode.Open, FileAccess.Read, FileShare.Read, StreamChunkBytes, FileOptions.SequentialScan))
                {
                    int n;
                    while ((n = fs.Read(buf, 0, buf.Length)) > 0)
                    {
                        hasher.AppendData(buf, 0, n);
                        fileTotal += (ulong)n;
                        totalBytesRead += (ulong)n;
                    }
                }
                string actualSha = Convert.ToHexString(hasher.GetHashAndReset()).ToLowerInvariant();
                if (fileTotal != df.Size || actualSha != df.Sha256)
                {
                    result.Rehashed = true;
                    result.PayloadBytesRead = totalBytesRead;
                    result.Status = ExternalAssetVerifyStatus.IntegrityFailed;
                    result.Tampered = true;
                    result.Error = $"external asset payload tampered or corrupted: {df.File}";
                    return result;
                }
            }
            result.Rehashed = true;
            result.PayloadBytesRead = totalBytesRead;

            if (!disableUsnFastPath)
            {
                result.TrustCacheWritten = TryWriteTrustRecordOutOfTree(cacheRoot, sharedAssetsRoot, verDir, validManifest);
            }
            result.Status = ExternalAssetVerifyStatus.Ok;
            return result;
        }
        catch (Exception ex)
        {
            result.Status = ExternalAssetVerifyStatus.IoError;
            result.Error = ex.Message;
            return result;
        }
    }

    public static List<InstalledExternalAssetSummary> ListInstalledAssets(string sharedAssetsRoot, string? verificationCacheRoot = null)
    {
        var list = new List<InstalledExternalAssetSummary>();
        if (string.IsNullOrWhiteSpace(sharedAssetsRoot) || !Directory.Exists(sharedAssetsRoot)) return list;
        string cacheRoot = ResolveEffectiveCacheRoot(verificationCacheRoot);

        foreach (string idDir in Directory.EnumerateDirectories(sharedAssetsRoot))
        {
            string idName = Path.GetFileName(idDir);
            if (string.IsNullOrEmpty(idName) || idName.StartsWith('.')) continue;
            foreach (string verDir in Directory.EnumerateDirectories(idDir))
            {
                string mp = Path.Combine(verDir, "asset.json");
                if (!File.Exists(mp)) continue;
                try
                {
                    var m = JsonSerializer.Deserialize<ExternalAssetManifestDto>(File.ReadAllText(mp, Encoding.UTF8));
                    if (!TryValidateManifest(m, out _)) continue;
                    string trustPath = ResolveVerificationRecordPath(cacheRoot, sharedAssetsRoot, m!.AssetId, m.Sha256);
                    list.Add(new InstalledExternalAssetSummary
                    {
                        Manifest = m!,
                        InstalledDirectory = verDir,
                        PayloadPath = Path.Combine(verDir, m!.PayloadFile),
                        TrustRecordPresent = !string.IsNullOrEmpty(trustPath) && File.Exists(trustPath)
                    });
                }
                catch { }
            }
        }
        return list.OrderBy(a => a.Manifest.AssetId, StringComparer.Ordinal)
                   .ThenBy(a => a.Manifest.Sha256, StringComparer.Ordinal)
                   .ToList();
    }

    public static ExternalAssetGcResult GcUnreferencedAssets(
        string sharedAssetsRoot,
        ISet<(string AssetId, string Sha256)> referencedPairs,
        bool dryRun = false,
        bool retainAllDueToUnproven = false, IEnumerable<string>? consumers = null)
    {
        var res = new ExternalAssetGcResult();
        if (string.IsNullOrWhiteSpace(sharedAssetsRoot) || !Directory.Exists(sharedAssetsRoot))
        {
            res.Ok = true;
            return res;
        }
        if (HasReparsePoint(sharedAssetsRoot))
        {
            res.Error = "shared_assets root is a reparse point";
            return res;
        }

        static ulong DirSize(string dir) =>
            (ulong)Directory.EnumerateFiles(dir, "*", SearchOption.AllDirectories).Sum(f => new FileInfo(f).Length);

        try
        {
            using var maintenance = BeginMaintenance(sharedAssetsRoot);
            if (consumers != null)
            {
                var scan = CollectStoreReferencedAssets(sharedAssetsRoot, consumers);
                if (!scan.Ok) return new ExternalAssetGcResult { Error = scan.Error };
                referencedPairs = new HashSet<(string, string)>(referencedPairs.Concat(scan.ReferencedPairs));
                retainAllDueToUnproven |= scan.UnprovenConsumers.Count > 0 ||
                    !File.Exists(Path.Combine(sharedAssetsRoot, ".store_consumers.json"));
            }
            string stagingRoot = Path.Combine(sharedAssetsRoot, ".staging");
            if (Directory.Exists(stagingRoot) && !HasReparsePoint(stagingRoot))
            {
                foreach (string entry in Directory.EnumerateFileSystemEntries(stagingRoot))
                {
                    if (HasReparsePoint(entry) || entry.EndsWith(".previous", StringComparison.OrdinalIgnoreCase)) continue;
                    ulong sz = Directory.Exists(entry) ? DirSize(entry) : (ulong)new FileInfo(entry).Length;
                    res.RemovedStagingDirs++;
                    res.ReclaimedBytes += sz;
                    res.RemovedEntries.Add(".staging/" + Path.GetFileName(entry));
                    if (!dryRun)
                    {
                        if (Directory.Exists(entry)) Directory.Delete(entry, recursive: true);
                        else File.Delete(entry);
                    }
                }
            }

            foreach (string idDir in Directory.EnumerateDirectories(sharedAssetsRoot))
            {
                if (HasReparsePoint(idDir)) continue;
                string idName = Path.GetFileName(idDir).ToLowerInvariant();
                if (string.IsNullOrEmpty(idName) || idName.StartsWith('.')) continue;

                int kept = 0;
                foreach (string verDir in Directory.EnumerateDirectories(idDir))
                {
                    if (HasReparsePoint(verDir)) continue;
                    string shaName = Path.GetFileName(verDir).ToLowerInvariant();
                    if (!ModStateService.IsValidToken(idName) || !IsValidSha256Hex(shaName) || referencedPairs.Contains((idName, shaName)))
                    {
                        kept++;
                        continue;
                    }
                    if (retainAllDueToUnproven)
                    {
                        kept++;
                        res.RetainedUnprovenVersions++;
                        res.Warnings.Add($"Retained {idName}/{shaName} because another consumer installation could not be verified");
                        continue;
                    }
                    ulong sz = DirSize(verDir);
                    if (!dryRun) Directory.Delete(verDir, recursive: true);
                    res.RemovedVersions++;
                    res.ReclaimedBytes += sz;
                    res.RemovedEntries.Add($"{idName}/{shaName}");
                }
                if (kept == 0 && !dryRun)
                {
                    try { Directory.Delete(idDir, recursive: false); } catch { }
                }
            }

            res.Ok = true;
            return res;
        }
        catch (Exception ex)
        {
            res.Error = ex.Message;
            return res;
        }
    }

    public static bool TryComputeSharedAssetsSnapshotHash(
        IReadOnlyList<ExternalAssetDeclarationDto>? declarations,
        out bool hasShared,
        out string sha256Hex)
    {
        hasShared = false;
        sha256Hex = "";
        if (declarations is null || declarations.Count == 0) return true;

        var shared = declarations
            .Where(d => string.Equals((d.SyncPolicy ?? "").Trim(), "shared", StringComparison.OrdinalIgnoreCase))
            .OrderBy(d => (d.AssetId ?? "").Trim().ToLowerInvariant(), StringComparer.Ordinal)
            .ThenBy(d => (d.Sha256 ?? "").Trim().ToLowerInvariant(), StringComparer.Ordinal)
            .ToList();
        if (shared.Count == 0) return true;

        using var hasher = IncrementalHash.CreateHash(HashAlgorithmName.SHA256);
        byte[] nul = [0];
        byte[] sizeLe = new byte[8];
        foreach (var d in shared)
        {
            string id = (d.AssetId ?? "").Trim().ToLowerInvariant();
            string ver = (d.Version ?? "").Trim();
            string sha = (d.Sha256 ?? "").Trim().ToLowerInvariant();
            if (!IsValidSha256Hex(sha)) return false;

            byte[] shaBytes = Convert.FromHexString(sha);
            BinaryPrimitives.WriteUInt64LittleEndian(sizeLe, d.Size);

            hasher.AppendData(Encoding.UTF8.GetBytes(id));
            hasher.AppendData(nul);
            hasher.AppendData(Encoding.UTF8.GetBytes(ver));
            hasher.AppendData(nul);
            hasher.AppendData(sizeLe);
            hasher.AppendData(shaBytes);
        }

        sha256Hex = Convert.ToHexString(hasher.GetHashAndReset()).ToLowerInvariant();
        hasShared = true;
        return true;
    }

    public static void CreateArchive(string payloadSourcePath, ExternalAssetManifestDto manifest, string outArchivePath)
    {
        manifest.AssetId = manifest.AssetId.Trim().ToLowerInvariant();
        var fi = new FileInfo(payloadSourcePath);
        if (manifest.Size == 0) manifest.Size = (ulong)fi.Length;
        if (string.IsNullOrWhiteSpace(manifest.Sha256))
        {
            using var fs = File.OpenRead(payloadSourcePath);
            manifest.Sha256 = Convert.ToHexString(SHA256.HashData(fs)).ToLowerInvariant();
        }
        else
        {
            manifest.Sha256 = manifest.Sha256.Trim().ToLowerInvariant();
        }

        string? parent = Path.GetDirectoryName(outArchivePath);
        if (!string.IsNullOrEmpty(parent)) Directory.CreateDirectory(parent);

        using var outFs = new FileStream(outArchivePath, FileMode.Create, FileAccess.Write, FileShare.None, StreamChunkBytes);
        using var zip = new ZipArchive(outFs, ZipArchiveMode.Create, leaveOpen: false);

        var mfEntry = zip.CreateEntry("fcasset.json", CompressionLevel.NoCompression);
        using (var w = new StreamWriter(mfEntry.Open(), new UTF8Encoding(false)))
        {
            w.Write(JsonSerializer.Serialize(manifest));
            w.Write('\n');
        }

        var payloadEntry = zip.CreateEntry(manifest.PayloadFile, CompressionLevel.NoCompression);
        using var src = new FileStream(payloadSourcePath, FileMode.Open, FileAccess.Read, FileShare.Read, StreamChunkBytes, FileOptions.SequentialScan);
        using var dst = payloadEntry.Open();
        src.CopyTo(dst, StreamChunkBytes);
    }

    public static ExternalAssetManifestDto CreateBundleArchive(
        IReadOnlyList<(string FileName, string SourcePath)> sources,
        ExternalAssetManifestDto manifest,
        string outArchivePath)
    {
        if (sources.Count == 0 || sources.Count > 15)
            throw new ArgumentException("Bundle requires 1..15 source files.", nameof(sources));

        manifest.SchemaVersion = 1;
        manifest.Format = "fcasset";
        manifest.AssetId = manifest.AssetId.Trim().ToLowerInvariant();
        var entries = new List<ExternalAssetFileEntryDto>(sources.Count);
        ulong totalSize = 0;
        foreach (var (name, srcPath) in sources)
        {
            var fi = new FileInfo(srcPath);
            using var fs = File.OpenRead(srcPath);
            string sha = Convert.ToHexString(SHA256.HashData(fs)).ToLowerInvariant();
            ulong sz = (ulong)fi.Length;
            totalSize += sz;
            entries.Add(new ExternalAssetFileEntryDto { File = name, Size = sz, Sha256 = sha });
        }

        if (string.IsNullOrWhiteSpace(manifest.PayloadFile))
            manifest.PayloadFile = entries[0].File;
        manifest.Files = entries;
        manifest.Size = totalSize;
        manifest.Sha256 = ComputeBundleSha256(entries);

        string? parent = Path.GetDirectoryName(outArchivePath);
        if (!string.IsNullOrEmpty(parent)) Directory.CreateDirectory(parent);

        using var outFs = new FileStream(outArchivePath, FileMode.Create, FileAccess.Write, FileShare.None, StreamChunkBytes);
        using var zip = new ZipArchive(outFs, ZipArchiveMode.Create, leaveOpen: false);

        var mfEntry = zip.CreateEntry("fcasset.json", CompressionLevel.NoCompression);
        using (var w = new StreamWriter(mfEntry.Open(), new UTF8Encoding(false)))
        {
            w.Write(JsonSerializer.Serialize(manifest));
            w.Write('\n');
        }

        foreach (var (name, srcPath) in sources)
        {
            var entry = zip.CreateEntry(name, CompressionLevel.NoCompression);
            using var src = new FileStream(srcPath, FileMode.Open, FileAccess.Read, FileShare.Read, StreamChunkBytes, FileOptions.SequentialScan);
            using var dst = entry.Open();
            src.CopyTo(dst, StreamChunkBytes);
        }
        return manifest;
    }
}
