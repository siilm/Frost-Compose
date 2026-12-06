using System.Diagnostics;
using System.IO;
using FrostCompose.App.Models;
using Microsoft.Win32;

namespace FrostCompose.App.Services;

public sealed record GameProcessInfo(bool IsRunning, int Pid, string ProcessName, string ExecutablePath);
public sealed record LauncherExecResult(bool Ok, int ExitCode, string Output);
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

            var p = procs[0];
            string path = "";
            try { path = p.MainModule?.FileName ?? ""; } catch { /* access denied or exited */ }
            int pid = p.Id;
            foreach (var proc in procs) proc.Dispose();
            return new GameProcessInfo(true, pid, bare + ".exe", path);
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

    public Task<LauncherExecResult> LaunchAndInjectAsync(string exePath, string args = "", int delayMs = 4000, bool earlyInject = true, bool forceLaunch = false, CancellationToken ct = default)
    {
        string extra = string.IsNullOrWhiteSpace(args) ? "" : $" --args \"{args}\"";
        string earlyFlag = earlyInject ? " --early" : $" --delay-ms {delayMs}";
        string forceFlag = forceLaunch ? " --force-launch" : "";
        return RunLauncherAsync($"launch --exe \"{exePath}\"{extra} --dll \"{RuntimeDllPath}\"{earlyFlag}{forceFlag}", ct);
    }

    public long GetRuntimeLogFileSize()
    {
        try
        {
            return File.Exists(RuntimeLogPath) ? new FileInfo(RuntimeLogPath).Length : 0;
        }
        catch
        {
            return 0;
        }
    }

    /// <summary>
    /// Fast O(1) tail reader: seeks from the end of fc_runtime.log (at most maxTailBytes)
    /// so multi-hundred-MB logs never block or stutter the UI.
    /// </summary>
    public RuntimeLogTailSnapshot ReadRuntimeLogTailFast(int maxLines = 500, int maxTailBytes = 256 * 1024)
    {
        if (!File.Exists(RuntimeLogPath))
        {
            return new RuntimeLogTailSnapshot([], 0, false, false, "");
        }

        try
        {
            using var fs = new FileStream(RuntimeLogPath, FileMode.Open, FileAccess.Read, FileShare.ReadWrite | FileShare.Delete);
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
