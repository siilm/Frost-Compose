using System.Diagnostics;
using System.IO;
using FrostCompose.App.Models;
using Microsoft.Win32;

namespace FrostCompose.App.Services;

public sealed record GameProcessInfo(bool IsRunning, int Pid, string ProcessName, string ExecutablePath);
public sealed record LauncherExecResult(bool Ok, int ExitCode, string Output);
public sealed record GameInstance(int Pid, DateTime StartedUtc, string ExecutablePath, string OfflinePath = "")
{
    public string Title => $"{Path.GetFileName(ExecutablePath)}  ·  PID {Pid}  ·  {StartedUtc.ToLocalTime():HH:mm:ss}";

    public bool Matches(GameInstance current) => IsGame && Pid == current.Pid && StartedUtc == current.StartedUtc &&
        string.Equals(ExecutablePath, current.ExecutablePath, StringComparison.OrdinalIgnoreCase);
    public bool IsGame => Pid > 0 && Path.IsPathFullyQualified(ExecutablePath) &&
        (string.Equals(Path.GetFileName(ExecutablePath), "bf1.exe", StringComparison.OrdinalIgnoreCase) ||
         string.Equals(ExecutablePath, OfflinePath, StringComparison.OrdinalIgnoreCase));
}
public sealed record RuntimeLogTailSnapshot(
    IReadOnlyList<string> Lines,
    long FileSizeBytes,
    bool WasTruncated,
    bool Exists,
    string Error);

public sealed class LauncherService
{
    public string RepoRoot { get; }
    public string LauncherExePath { get; }
    public string RuntimeDllPath { get; }
    public string RuntimeLogPath { get; }

    public LauncherService(string? repoRootOverride = null)
    {
        RepoRoot = repoRootOverride ?? DiscoverRepoRoot(AppContext.BaseDirectory);
        string portableBinLauncher = Path.Combine(RepoRoot, "bin", "fc_launcher.exe");
        string flatLauncher = Path.Combine(RepoRoot, "fc_launcher.exe");
        if (File.Exists(portableBinLauncher))
        {
            LauncherExePath = portableBinLauncher;
            RuntimeDllPath = Path.Combine(RepoRoot, "bin", "fc_runtime.dll");
            RuntimeLogPath = Path.Combine(RepoRoot, "logs", "fc_runtime.log");
        }
        else if (File.Exists(flatLauncher))
        {
            LauncherExePath = flatLauncher;
            RuntimeDllPath = Path.Combine(RepoRoot, "fc_runtime.dll");
            RuntimeLogPath = Path.Combine(RepoRoot, "logs", "fc_runtime.log");
        }
        else
        {
            LauncherExePath = Path.Combine(RepoRoot, "build", "fc_launcher.exe");
            RuntimeDllPath = Path.Combine(RepoRoot, "build", "fc_runtime.dll");
            RuntimeLogPath = Path.Combine(RepoRoot, "build", "logs", "fc_runtime.log");
        }
    }

    public static string DiscoverRepoRoot(string startDir)
    {
        var start = new DirectoryInfo(startDir);
        if (start.Parent != null && (start.Name.Equals("bin", StringComparison.OrdinalIgnoreCase) ||
            start.Name.Equals("build", StringComparison.OrdinalIgnoreCase)) && File.Exists(Path.Combine(startDir, "fc_launcher.exe")))
            return start.Parent.FullName;
        if (File.Exists(Path.Combine(startDir, "bin", "fc_launcher.exe")) ||
            File.Exists(Path.Combine(startDir, "fc_launcher.exe")))
        {
            return startDir.TrimEnd(Path.DirectorySeparatorChar, Path.AltDirectorySeparatorChar);
        }

        var cur = new DirectoryInfo(startDir);
        while (cur is not null)
        {
            if (File.Exists(Path.Combine(cur.FullName, "bin", "fc_launcher.exe")) ||
                File.Exists(Path.Combine(cur.FullName, "build", "fc_launcher.exe")) ||
                File.Exists(Path.Combine(cur.FullName, "scripts", "build.py")))
            {
                return cur.FullName;
            }
            cur = cur.Parent;
        }
        return startDir.TrimEnd(Path.DirectorySeparatorChar, Path.AltDirectorySeparatorChar);
    }

    public static bool IsWorkspaceHost(string path, string installedHost, string stateDir)
    {
        if (string.IsNullOrEmpty(stateDir) || string.IsNullOrEmpty(installedHost) || !Path.IsPathFullyQualified(path)) return false;
        var run = Path.GetDirectoryName(path);
        var gen = Path.GetFileName(run);
        if (run is null || string.IsNullOrEmpty(gen)) return false;
        return string.Equals(Path.GetDirectoryName(run), Path.Combine(stateDir, "runtime"), StringComparison.OrdinalIgnoreCase) &&
            gen.Length == 32 && gen.All(c => c is >= '0' and <= '9' or >= 'a' and <= 'f') &&
            string.Equals(Path.GetFileName(path), Path.GetFileName(installedHost), StringComparison.OrdinalIgnoreCase);
    }

    public static List<GameInstance> FindGameInstances(string offlinePath = "", string stateDir = "")
    {
        var result = new List<GameInstance>();
        using var self = Process.GetCurrentProcess();
        foreach (var name in new[] { Path.GetFileNameWithoutExtension(offlinePath), "bf1" }.Where(x => x.Length > 0).Distinct(StringComparer.OrdinalIgnoreCase))
        {
            foreach (var process in Process.GetProcessesByName(name))
            {
                using (process)
                {
                    try
                    {
                        if (process.SessionId != self.SessionId) continue;
                        var game = ReadGameInstance(process);
                        if (IsWorkspaceHost(game.ExecutablePath, offlinePath, stateDir))
                            game = game with { OfflinePath = game.ExecutablePath };
                        if (game.IsGame && !process.HasExited) result.Add(game);
                    }
                    catch (Exception ex) when (ex is InvalidOperationException or System.ComponentModel.Win32Exception) { }
                }
            }
        }
        return result.OrderByDescending(p => p.StartedUtc).ToList();
    }

    private static GameInstance ReadGameInstance(Process p) =>
        new(p.Id, p.StartTime.ToUniversalTime(), p.MainModule?.FileName ?? "");

    public static async Task StopGameAsync(GameInstance target)
    {
        using var process = Process.GetProcessById(target.Pid);
        using var self = Process.GetCurrentProcess();
        // Keep the same process handle open from identity validation through termination.
        _ = process.SafeHandle;
        if (process.SessionId != self.SessionId || !target.Matches(ReadGameInstance(process)))
            throw new InvalidOperationException("实例已变化，请刷新后重新选择。");
        process.Kill(entireProcessTree: false);
        using var timeout = new CancellationTokenSource(TimeSpan.FromSeconds(5));
        await process.WaitForExitAsync(timeout.Token).ConfigureAwait(false);
    }

    public static GameProcessInfo ProbeGameProcess(string processName, int excludePid = 0)
    {
        string bare = processName.EndsWith(".exe", StringComparison.OrdinalIgnoreCase)
            ? processName[..^4]
            : processName;

        try
        {
            var procs = Process.GetProcessesByName(bare);
            if (procs.Length == 0)
            {
                return new GameProcessInfo(false, 0, bare + ".exe", "");
            }

            try
            {
                foreach (var p in procs)
                {
                    if (excludePid > 0 && p.Id == excludePid) continue;
                    string path = "";
                    try
                    {
                        if (p.HasExited) continue;
                        path = p.MainModule?.FileName ?? "";
                    }
                    catch (InvalidOperationException) { continue; }
                    catch (System.ComponentModel.Win32Exception) { /* visible but inaccessible */ }
                    return new GameProcessInfo(true, p.Id, bare + ".exe", path);
                }
                return new GameProcessInfo(false, 0, bare + ".exe", "");
            }
            finally { foreach (var proc in procs) proc.Dispose(); }
        }
        catch
        {
            return new GameProcessInfo(false, 0, bare + ".exe", "");
        }
    }

    public List<LoadedModDto> DiscoverLocalModDlls()
    {
        var found = new List<LoadedModDto>();
        var dirs = new[]
        {
            (Path.Combine(RepoRoot, "mods"), "Mods")
        };

        foreach (var (dir, tag) in dirs)
        {
            if (!Directory.Exists(dir)) continue;
            foreach (string dll in Directory.EnumerateFiles(dir, "*.dll", SearchOption.TopDirectoryOnly))
            {
                found.Add(new LoadedModDto
                {
                    Name = Path.GetFileName(dll),
                    Path = dll,
                    SourceTag = tag,
                    IsLoaded = false
                });
            }
        }
        return found;
    }

    public Task<LauncherExecResult> AttachAsync(string processName, CancellationToken ct = default)
        => RunLauncherAsync(["attach", "--process", processName, "--dll", RuntimeDllPath], ct);

    public Task<LauncherExecResult> EjectAsync(int pid, string pipeName, CancellationToken ct = default)
        => RunLauncherAsync(["eject", "--pid", pid.ToString(), "--pipe", @"\\.\pipe\" + pipeName], ct);

    public static string DetectGameDirectory(string currentGameExePath = "")
    {
        if (!string.IsNullOrWhiteSpace(currentGameExePath))
        {
            string? dir = Path.GetDirectoryName(currentGameExePath);
            if (!string.IsNullOrEmpty(dir) && Directory.Exists(dir)) return dir;
        }

        var proc = ProbeGameProcess("bf1");
        if (proc.IsRunning && !string.IsNullOrWhiteSpace(proc.ExecutablePath))
        {
            string? dir = Path.GetDirectoryName(proc.ExecutablePath);
            if (!string.IsNullOrEmpty(dir) && Directory.Exists(dir)) return dir;
        }

        string[] regKeys =
        [
            @"SOFTWARE\EA Games\Battlefield 1",
            @"SOFTWARE\WOW6432Node\EA Games\Battlefield 1"
        ];
        foreach (var root in new[] { Registry.LocalMachine, Registry.CurrentUser })
        {
            foreach (var sub in regKeys)
            {
                try
                {
                    using var key = root.OpenSubKey(sub);
                    if (key?.GetValue("Install Dir") is string val && Directory.Exists(val))
                    {
                        return val.TrimEnd('\\', '/');
                    }
                }
                catch { /* ignore registry errors */ }
            }
        }

        string[] candidates =
        [
            @"C:\Program Files (x86)\Steam\steamapps\common\Battlefield 1",
            @"D:\SteamLibrary\steamapps\common\Battlefield 1",
            @"E:\SteamLibrary\steamapps\common\Battlefield 1",
            @"F:\SteamLibrary\steamapps\common\Battlefield 1",
            @"G:\SteamLibrary\steamapps\common\Battlefield 1"
        ];
        foreach (string c in candidates)
        {
            if (Directory.Exists(c)) return c;
        }
        return "";
    }

    public static IReadOnlyList<string> BuildLaunchArguments(string datapackDir, string runtimeDllPath,
        string gameAssetsDir, string playerName, string args, bool forceLaunch, bool devMode)
        => BuildLaunchArguments(datapackDir, runtimeDllPath, gameAssetsDir, playerName, args, forceLaunch, devMode,
            profile: "standard", instanceId: null, pipeName: null, jsonOutput: false, modsDir: null, sharedAssetsDir: null);

    public static IReadOnlyList<string> BuildLaunchArguments(string datapackDir, string runtimeDllPath,
        string gameAssetsDir, string playerName, string args, bool forceLaunch, bool devMode,
        string profile, string? instanceId = null, string? pipeName = null, bool jsonOutput = false,
        string? modsDir = null, string? sharedAssetsDir = null)
    {
        string normalizedProfile = string.IsNullOrWhiteSpace(profile) ? "standard" : profile.Trim().ToLowerInvariant();
        List<string> result = ["launch", "--datapack-dir", datapackDir, "--profile", normalizedProfile,
            "--game-assets-dir", gameAssetsDir, "--dll", runtimeDllPath, "--observe-ms", "2500"];
        if (!string.IsNullOrWhiteSpace(instanceId)) result.AddRange(["--instance-id", instanceId]);
        if (!string.IsNullOrWhiteSpace(pipeName)) result.AddRange(["--pipe", pipeName]);
        if (playerName.Length > 0) result.AddRange(["--player-name", playerName]);
        if (args.Length > 0) result.AddRange(["--args", args]);
        if (!string.IsNullOrWhiteSpace(modsDir)) result.AddRange(["--mods-dir", modsDir]);
        if (!string.IsNullOrWhiteSpace(sharedAssetsDir)) result.AddRange(["--shared-assets-dir", sharedAssetsDir]);
        if (forceLaunch) result.Add("--force-launch");
        if (devMode) result.Add("--dev-mode");
        if (jsonOutput) result.Add("--json");
        return result;
    }

    public Task<LauncherExecResult> LaunchAndInjectAsync(string datapackDir, string gameAssetsDir, string playerName,
        string args, bool forceLaunch, bool devMode, CancellationToken ct = default,
        string? modsDir = null, string? sharedAssetsDir = null)
        => RunLauncherAsync(BuildLaunchArguments(datapackDir, RuntimeDllPath, gameAssetsDir, playerName,
            args, forceLaunch, devMode, profile: "standard", modsDir: modsDir, sharedAssetsDir: sharedAssetsDir), ct);

    public Task<LauncherExecResult> LaunchDedicatedAsync(string datapackDir, string gameAssetsDir, string playerName,
        string args, string instanceId, string pipeName, bool forceLaunch, bool devMode, CancellationToken ct = default,
        string? modsDir = null, string? sharedAssetsDir = null)
        => RunLauncherAsync(BuildLaunchArguments(datapackDir, RuntimeDllPath, gameAssetsDir, playerName,
            args, forceLaunch, devMode, profile: "server", instanceId: instanceId, pipeName: pipeName, jsonOutput: true,
            modsDir: modsDir, sharedAssetsDir: sharedAssetsDir), ct);

    public Task<LauncherExecResult> StopPipeAsync(string pipeName, CancellationToken ct = default)
    {
        string fullPipe = pipeName.StartsWith(@"\\.\pipe\", StringComparison.OrdinalIgnoreCase)
            ? pipeName
            : @"\\.\pipe\" + pipeName;
        return RunLauncherAsync(["stop", "--pipe", fullPipe], ct);
    }

    public string ResolveLatestRuntimeLogPath()
    {
        try
        {
            string? dir = Path.GetDirectoryName(RuntimeLogPath);
            if (!string.IsNullOrWhiteSpace(dir) && Directory.Exists(dir))
            {
                string? newest = Directory.EnumerateFiles(dir, "fc_runtime*.log", SearchOption.TopDirectoryOnly)
                    .OrderByDescending(File.GetLastWriteTimeUtc)
                    .FirstOrDefault();
                if (!string.IsNullOrWhiteSpace(newest))
                {
                    return newest;
                }
            }
        }
        catch
        {
            // Fall back to default RuntimeLogPath
        }
        return RuntimeLogPath;
    }

    public long GetRuntimeLogFileSize()
    {
        try
        {
            string path = ResolveLatestRuntimeLogPath();
            return File.Exists(path) ? new FileInfo(path).Length : 0;
        }
        catch
        {
            return 0;
        }
    }

    /// <summary>
    /// Fast O(1) tail reader: seeks from the end of the latest fc_runtime*.log (at most maxTailBytes)
    /// so multi-hundred-MB logs never block or stutter the UI.
    /// </summary>
    public RuntimeLogTailSnapshot ReadRuntimeLogTailFast(int maxLines = 500, int maxTailBytes = 256 * 1024)
    {
        string logPath = ResolveLatestRuntimeLogPath();
        if (!File.Exists(logPath))
        {
            return new RuntimeLogTailSnapshot([], 0, false, false, "");
        }

        try
        {
            using var fs = new FileStream(logPath, FileMode.Open, FileAccess.Read, FileShare.ReadWrite | FileShare.Delete);
            long totalLen = fs.Length;
            if (totalLen == 0)
            {
                return new RuntimeLogTailSnapshot([], 0, false, true, "");
            }

            int bytesToRead = (int)Math.Min(totalLen, maxTailBytes);
            bool truncatedByBytes = totalLen > bytesToRead;
            fs.Seek(-bytesToRead, SeekOrigin.End);

            byte[] buffer = new byte[bytesToRead];
            int offset = 0;
            while (offset < bytesToRead)
            {
                int n = fs.Read(buffer, offset, bytesToRead - offset);
                if (n <= 0) break;
                offset += n;
            }

            string text = System.Text.Encoding.UTF8.GetString(buffer, 0, offset);
            if (truncatedByBytes)
            {
                int firstNl = text.IndexOf('\n');
                if (firstNl >= 0 && firstNl + 1 < text.Length)
                {
                    text = text[(firstNl + 1)..];
                }
            }

            string[] all = text.Split(["\r\n", "\n"], StringSplitOptions.RemoveEmptyEntries);
            bool truncatedByLines = all.Length > maxLines;
            IReadOnlyList<string> tail = truncatedByLines
                ? all[(all.Length - maxLines)..]
                : all;

            return new RuntimeLogTailSnapshot(tail, totalLen, truncatedByBytes || truncatedByLines, true, "");
        }
        catch (Exception ex)
        {
            return new RuntimeLogTailSnapshot([], 0, false, true, $"读取日志失败: {ex.Message}");
        }
    }

    public (bool Ok, string Message) ClearRuntimeLog()
    {
        if (!File.Exists(RuntimeLogPath))
        {
            return (true, "运行时日志已清空");
        }

        try
        {
            using var fs = new FileStream(RuntimeLogPath, FileMode.Open, FileAccess.Write, FileShare.ReadWrite | FileShare.Delete);
            fs.SetLength(0);
            fs.Flush();
            return (true, "运行时日志已清空");
        }
        catch (Exception ex)
        {
            return (false, $"清空运行时日志失败：{ex.Message}");
        }
    }

    public string ReadRuntimeLogTail(int maxLines = 120)
    {
        var snap = ReadRuntimeLogTailFast(maxLines);
        if (!snap.Exists)
        {
            return $"(日志文件尚未生成: {RuntimeLogPath})";
        }
        if (!string.IsNullOrEmpty(snap.Error))
        {
            return snap.Error;
        }
        return string.Join(Environment.NewLine, snap.Lines);
    }

    internal async Task<LauncherExecResult> RunLauncherAsync(IReadOnlyList<string> arguments, CancellationToken ct)
    {
        if (!File.Exists(LauncherExePath))
        {
            return new LauncherExecResult(false, -1, $"未找到引导器: {LauncherExePath}（请先运行 scripts/build.py）");
        }

        var psi = new ProcessStartInfo
        {
            FileName = LauncherExePath,
            WorkingDirectory = RepoRoot,
            UseShellExecute = false,
            RedirectStandardOutput = true,
            RedirectStandardError = true,
            StandardOutputEncoding = System.Text.Encoding.UTF8,
            StandardErrorEncoding = System.Text.Encoding.UTF8,
            CreateNoWindow = true
        };

        foreach (var arg in arguments) psi.ArgumentList.Add(arg);
        using var proc = new Process { StartInfo = psi };
        proc.Start();
        var stdOutTask = proc.StandardOutput.ReadToEndAsync(ct);
        var stdErrTask = proc.StandardError.ReadToEndAsync(ct);
        await proc.WaitForExitAsync(ct).ConfigureAwait(false);
        string output = (await stdOutTask.ConfigureAwait(false) + "\n" + await stdErrTask.ConfigureAwait(false)).Trim();
        return new LauncherExecResult(proc.ExitCode == 0, proc.ExitCode, output);
    }
}
