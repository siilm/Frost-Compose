using System.Diagnostics;
using System.IO;
using FrostCompose.App.Models;
using Microsoft.Win32;

namespace FrostCompose.App.Services;

public sealed record GameProcessInfo(bool IsRunning, int Pid, string ProcessName, string ExecutablePath);
public sealed record LauncherExecResult(bool Ok, int ExitCode, string Output);
public sealed record GameInstance(int Pid, DateTime StartedUtc, string ExecutablePath)
{
    public string Title => $"{Path.GetFileName(ExecutablePath)}  ·  PID {Pid}  ·  {StartedUtc.ToLocalTime():HH:mm:ss}";

    public bool Matches(GameInstance current) => IsGame && Pid == current.Pid && StartedUtc == current.StartedUtc &&
        string.Equals(ExecutablePath, current.ExecutablePath, StringComparison.OrdinalIgnoreCase);
    public bool IsGame => Pid > 0 && Path.IsPathFullyQualified(ExecutablePath) &&
        (string.Equals(Path.GetFileName(ExecutablePath), "bf1.exe", StringComparison.OrdinalIgnoreCase) ||
         string.Equals(Path.GetFileName(ExecutablePath), OfflineEnvironmentService.OfflineExeName, StringComparison.OrdinalIgnoreCase));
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
                File.Exists(Path.Combine(cur.FullName, "scripts", "build.ps1")))
            {
                return cur.FullName;
            }
            cur = cur.Parent;
        }
        return startDir.TrimEnd(Path.DirectorySeparatorChar, Path.AltDirectorySeparatorChar);
    }

    public static List<GameInstance> FindGameInstances()
    {
        var result = new List<GameInstance>();
        using var self = Process.GetCurrentProcess();
        foreach (var name in new[] { "BF1OFFLINE", "bf1" })
        {
            foreach (var process in Process.GetProcessesByName(name))
            {
                using (process)
                {
                    try
                    {
                        if (process.SessionId != self.SessionId) continue;
                        var game = ReadGameInstance(process);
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

    public static GameProcessInfo ProbeGameProcess(string processName = "BF1OFFLINE")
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

    public Task<LauncherExecResult> AttachAsync(string processName = "BF1OFFLINE.exe", CancellationToken ct = default)
        => RunLauncherAsync($"attach --process \"{processName}\" --dll \"{RuntimeDllPath}\"", ct);

    public Task<LauncherExecResult> EjectAsync(string processName = "BF1OFFLINE.exe", CancellationToken ct = default)
        => RunLauncherAsync($"eject --process \"{processName}\"", ct);

    public static string DetectGameDirectory(string currentGameExePath = "")
    {
        if (!string.IsNullOrWhiteSpace(currentGameExePath))
        {
            string? dir = Path.GetDirectoryName(currentGameExePath);
            if (!string.IsNullOrEmpty(dir) && Directory.Exists(dir)) return dir;
        }

        var proc = ProbeGameProcess("BF1OFFLINE");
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

    public static string BuildLaunchArguments(
        string exePath,
        string runtimeDllPath,
        string args = "",
        bool forceLaunch = false,
        string gameAssetsDir = "",
        string playerName = "",
        bool devMode = false,
        string expectExeSha256 = "",
        string expectDbdataSha256 = "",
        string eaAuthFile = "")
    {
        string assetsArg = string.IsNullOrWhiteSpace(gameAssetsDir) ? "" : $" --game-assets-dir \"{gameAssetsDir}\"";
        string extra = string.IsNullOrWhiteSpace(args) ? "" : $" --args \"{args}\"";
        string playerArg = string.IsNullOrWhiteSpace(playerName) ? "" : $" --player-name \"{playerName}\"";
        string expectExeArg = string.IsNullOrWhiteSpace(expectExeSha256) ? "" : $" --expect-exe-sha256 {expectExeSha256.Trim()}";
        string expectDbArg = string.IsNullOrWhiteSpace(expectDbdataSha256) ? "" : $" --expect-dbdata-sha256 {expectDbdataSha256.Trim()}";
        string eaAuthArg = string.IsNullOrWhiteSpace(eaAuthFile) ? "" : $" --ea-auth-file \"{eaAuthFile}\"";
        string forceFlag = forceLaunch ? " --force-launch" : "";
        string devFlag = devMode ? " --dev-mode" : "";
        return $"launch --exe \"{exePath}\"{assetsArg}{extra}{playerArg}{eaAuthArg} --dll \"{runtimeDllPath}\"{expectExeArg}{expectDbArg}{forceFlag}{devFlag}";
    }

    public Task<LauncherExecResult> LaunchAndInjectAsync(
        string exePath,
        string args = "",
        int delayMs = 0,
        bool earlyInject = true,
        bool forceLaunch = false,
        string gameAssetsDir = "",
        string playerName = "",
        bool devMode = false,
        string expectExeSha256 = "",
        string expectDbdataSha256 = "",
        string eaAuthFile = "",
        CancellationToken ct = default)
    {
        _ = delayMs;
        _ = earlyInject;
        return RunLauncherAsync(
            BuildLaunchArguments(exePath, RuntimeDllPath, args, forceLaunch, gameAssetsDir, playerName, devMode, expectExeSha256, expectDbdataSha256, eaAuthFile),
            ct);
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

    private async Task<LauncherExecResult> RunLauncherAsync(string arguments, CancellationToken ct)
    {
        if (!File.Exists(LauncherExePath))
        {
            return new LauncherExecResult(false, -1, $"未找到引导器: {LauncherExePath}（请先运行 scripts/build.ps1）");
        }

        var psi = new ProcessStartInfo
        {
            FileName = LauncherExePath,
            Arguments = arguments,
            WorkingDirectory = RepoRoot,
            UseShellExecute = false,
            RedirectStandardOutput = true,
            RedirectStandardError = true,
            CreateNoWindow = true
        };

        using var proc = new Process { StartInfo = psi };
        proc.Start();
        var stdOutTask = proc.StandardOutput.ReadToEndAsync(ct);
        var stdErrTask = proc.StandardError.ReadToEndAsync(ct);
        await proc.WaitForExitAsync(ct).ConfigureAwait(false);
        string output = (await stdOutTask.ConfigureAwait(false) + "\n" + await stdErrTask.ConfigureAwait(false)).Trim();
        return new LauncherExecResult(proc.ExitCode == 0, proc.ExitCode, output);
    }
}
