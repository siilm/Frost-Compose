using System;
using System.Linq;
using System.Windows;

namespace FrostCompose.App;

public partial class App : Application
{
    public static bool IsDevMode { get; private set; } = HasDevModeFlag(Environment.GetCommandLineArgs());

    protected override void OnStartup(StartupEventArgs e)
    {
        AppDomain.CurrentDomain.UnhandledException += (_, error) =>
        {
            if (!error.IsTerminating) return;
            MessageBox.Show("启动器遇到未处理的错误，已无法继续工作，即将退出。\n请重新打开 Frost Compose。若游戏仍在运行，请先确认游戏状态，不要重复启动。",
                "Frost Compose 启动器错误", MessageBoxButton.OK, MessageBoxImage.Error);
        };

        if (HasDevModeFlag(e.Args))
        {
            IsDevMode = true;
        }
        base.OnStartup(e);
    }

    public static bool HasDevModeFlag(string[]? args) =>
        args is not null && args.Any(a => string.Equals(a?.Trim(), "--dev-mode", StringComparison.OrdinalIgnoreCase));
}
