using System.Windows;
using System.Windows.Controls;
using System.Windows.Input;
using System.Windows.Media;
using FrostCompose.App.Services;
using FrostCompose.ModUI.Contracts;

namespace FrostCompose.App.Views;

public partial class ModConfigWindow : Window
{
    private readonly IModConfigProvider _provider;
    private readonly ModConfigContext _context;

    public ModConfigWindow(ModPackageItem mod, IModConfigProvider provider, ModConfigContext context)
    {
        InitializeComponent();
        _provider = provider;
        _context = context;

        ThemeService.SyncWindowChrome(this);
        SourceInitialized += (_, _) => ThemeService.SyncWindowChrome(this);

        Title = string.IsNullOrWhiteSpace(provider.DisplayTitle) ? $"{mod.Name} — 配置" : provider.DisplayTitle;
        TitleText.Text = Title;
        ModeBadgeText.Text = mod.ConfigModeBadge;
        SubtitleText.Text = $"v{mod.Version}" +
                            (string.IsNullOrWhiteSpace(mod.Author) ? "" : $"  ·  {mod.Author}");

        FrameworkElement view = provider.CreateView(context);
        ModUiThemeAdapter.Adapt(view);
        view.Loaded += (_, _) => ModUiThemeAdapter.Adapt(view);

        if (ManagesOwnScrolling(view))
        {
            if (view is ScrollViewer sv && sv.Background is null)
            {
                sv.Background = Brushes.Transparent;
            }
            ModViewHost.Content = view;
        }
        else
        {
            ModViewHost.Content = new ScrollViewer
            {
                VerticalScrollBarVisibility = ScrollBarVisibility.Auto,
                HorizontalScrollBarVisibility = ScrollBarVisibility.Disabled,
                Background = Brushes.Transparent,
                Content = view
            };
        }
    }

    private static bool ManagesOwnScrolling(DependencyObject root)
    {
        if (root is ScrollViewer or TabControl) return true;
        if (root is ContentPresenter cp && cp.Content is DependencyObject cpDep && ManagesOwnScrolling(cpDep))
        {
            return true;
        }
        foreach (object? child in LogicalTreeHelper.GetChildren(root))
        {
            if (child is DependencyObject dep && ManagesOwnScrolling(dep))
            {
                return true;
            }
        }
        return false;
    }

    private void Window_PreviewMouseWheel(object sender, MouseWheelEventArgs e)
    {
        WheelScrollRouter.HandlePreviewMouseWheel(e);
    }

    private async void Save_Click(object sender, RoutedEventArgs e)
    {
        SaveButton.IsEnabled = false;
        StatusText.Foreground = TryFindResource("AccentBrush") as Brush ?? new SolidColorBrush(Color.FromRgb(0x72, 0xCE, 0xFF));
        StatusText.Text = "正在保存...";
        try
        {
            var res = await _provider.SaveAsync();
            StatusText.Foreground = res.Ok
                ? (TryFindResource("SuccessBrush") as Brush ?? new SolidColorBrush(Color.FromRgb(0x5C, 0xD6, 0x7A)))
                : (TryFindResource("DangerBrush") as Brush ?? new SolidColorBrush(Color.FromRgb(0xFF, 0x6B, 0x78)));
            StatusText.Text = res.Message;
            _context.Log(res.Ok ? "OK" : "ERR", $"[{_context.ModId}] {res.Message}");
            if (res.Ok)
            {
                if (_context.IsRuntimeConnected())
                {
                    string? warning = null;
                    try
                    {
                        var refresh = await _context.RefreshConfigSnapshotAsync();
                        if (!refresh.Ok) warning = refresh.Error;
                    }
                    catch (Exception ex) { warning = ex.Message; }
                    if (warning is not null)
                    {
                        _context.Log("WARN", $"[{_context.ModId}] {warning}");
                        MessageBox.Show(this, $"配置已保存，但运行时快照刷新失败：{warning}。请重启游戏后再联机。",
                            "模组配置", MessageBoxButton.OK, MessageBoxImage.Warning);
                    }
                }
                DialogResult = true;
                Close();
            }
        }
        catch (Exception ex)
        {
            StatusText.Foreground = TryFindResource("DangerBrush") as Brush ?? new SolidColorBrush(Color.FromRgb(0xFF, 0x6B, 0x78));
            StatusText.Text = $"保存失败：{ex.Message}";
            _context.Log("ERR", $"[{_context.ModId}] 保存失败：{ex.Message}");
        }
        finally
        {
            SaveButton.IsEnabled = true;
        }
    }

    private void ResetDefaults_Click(object sender, RoutedEventArgs e)
    {
        _provider.ResetDefaults();
        StatusText.Foreground = TryFindResource("WarningBrush") as Brush ?? new SolidColorBrush(Color.FromRgb(0xF5, 0xBC, 0x4A));
        StatusText.Text = "已恢复默认，点击“保存并关闭”生效";
    }

    private void Close_Click(object sender, RoutedEventArgs e)
    {
        Close();
    }
}
