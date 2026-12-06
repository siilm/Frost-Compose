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
        if (e.Handled || e.Delta == 0) return;

        // If hovering inside an open ComboBox popup, let it scroll naturally
        var origin = e.OriginalSource as DependencyObject;
        if (FindAncestor<ComboBoxItem>(origin) is not null) return;

        // Walk up the visual tree to find the nearest ScrollViewer that can actually scroll
        // in the wheel direction; prevents non-scrollable inner controls from swallowing wheel events.
        ScrollViewer? target = FindScrollableAncestor(origin, e.Delta);
        if (target is null)
        {
            target = FindFirstScrollableDescendant(ModViewHost, e.Delta);
        }

        if (target is not null)
        {
            double step = Math.Max(36, Math.Abs(e.Delta) * 0.45);
            double next = e.Delta > 0
                ? Math.Max(0, target.VerticalOffset - step)
                : Math.Min(target.ScrollableHeight, target.VerticalOffset + step);
            target.ScrollToVerticalOffset(next);
            e.Handled = true;
        }
    }

    private static T? FindAncestor<T>(DependencyObject? current) where T : DependencyObject
    {
        while (current is not null)
        {
            if (current is T match) return match;
            current = current is Visual
                ? VisualTreeHelper.GetParent(current)
                : LogicalTreeHelper.GetParent(current);
        }
        return null;
    }

    private static ScrollViewer? FindScrollableAncestor(DependencyObject? current, int delta)
    {
        while (current is not null)
        {
            if (current is ScrollViewer sv && CanScrollInDirection(sv, delta))
            {
                return sv;
            }
            current = current is Visual
                ? VisualTreeHelper.GetParent(current)
                : LogicalTreeHelper.GetParent(current);
        }
        return null;
    }

    private static ScrollViewer? FindFirstScrollableDescendant(DependencyObject root, int delta)
    {
        int count = VisualTreeHelper.GetChildrenCount(root);
        for (int i = 0; i < count; i++)
        {
            var child = VisualTreeHelper.GetChild(root, i);
            if (child is ScrollViewer sv && sv.IsVisible && CanScrollInDirection(sv, delta))
            {
                return sv;
            }
            var deeper = FindFirstScrollableDescendant(child, delta);
            if (deeper is not null) return deeper;
        }
        return null;
    }

    private static bool CanScrollInDirection(ScrollViewer sv, int delta)
    {
        if (sv.ScrollableHeight <= 0.5) return false;
        return delta > 0 ? sv.VerticalOffset > 0.5 : sv.VerticalOffset < sv.ScrollableHeight - 0.5;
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
        StatusText.Text = "已恢复默认，点击保存生效";
    }

    private void Close_Click(object sender, RoutedEventArgs e)
    {
        Close();
    }
}
