using System.Diagnostics;
using System.IO;
using FrostCompose.App.Models;

namespace FrostCompose.App.Services;

public sealed record GameProcessInfo(bool IsRunning, int Pid, string ProcessName, string ExecutablePath);
public sealed record LauncherExecResult(bool Ok, int ExitCode, string Output);

public sealed class LauncherService
{
    public string RepoRoot { get; }
    public string LauncherExePath { get; }
    public string RuntimeDllPath { get; }
    public string RuntimeLogPath { get; }

    public LauncherService(string? repoRootOverride = null)
    {
        RepoRoot = repoRootOverride ?? DiscoverRepoRoot(AppContext.BaseDirectory);
        LauncherExePath = Path.Combine(RepoRoot, "build", "fc_launcher.exe");
        RuntimeDllPath = Path.Combine(RepoRoot, "build", "fc_runtime.dll");
        RuntimeLogPath = Path.Combine(RepoRoot, "build", "logs", "fc_runtime.log");
    }

    public static string DiscoverRepoRoot(string startDir)
    {
        var cur = new DirectoryInfo(startDir);
        while (cur is not null)
        {
            if (File.Exists(Path.Combine(cur.FullName, "build", "fc_launcher.exe")) ||
                File.Exists(Path.Combine(cur.FullName, "scripts", "build.ps1")))
            {
                return cur.FullName;
            }
            cur = cur.Parent;
        }
        return startDir;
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
            (Path.Combine(RepoRoot, "tools", "local", "local_mods"), "Local"),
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

    public Task<LauncherExecResult> LaunchAndInjectAsync(string exePath, string args = "", int delayMs = 4000, CancellationToken ct = default)
    {
        string extra = string.IsNullOrWhiteSpace(args) ? "" : $" --args \"{args}\"";
        return RunLauncherAsync($"launch --exe \"{exePath}\"{extra} --dll \"{RuntimeDllPath}\" --delay-ms {delayMs}", ct);
    }

    public string ReadRuntimeLogTail(int maxLines = 120)
    {
        if (!File.Exists(RuntimeLogPath))
        {
            return $"(日志文件尚未生成: {RuntimeLogPath})";
        }
        try
        {
            using var fs = new FileStream(RuntimeLogPath, FileMode.Open, FileAccess.Read, FileShare.ReadWrite);
            using var sr = new StreamReader(fs);
            var lines = new Queue<string>(maxLines + 1);
            string? line;
            while ((line = sr.ReadLine()) is not null)
            {
                lines.Enqueue(line);
                if (lines.Count > maxLines) lines.Dequeue();
            }
            return string.Join(Environment.NewLine, lines);
        }
        catch (Exception ex)
        {
            return $"读取日志失败: {ex.Message}";
        }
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
