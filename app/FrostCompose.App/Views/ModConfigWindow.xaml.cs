using System.Windows;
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

        Title = string.IsNullOrWhiteSpace(provider.DisplayTitle) ? $"{mod.Name} — 模组配置" : provider.DisplayTitle;
        TitleText.Text = Title;
        ModeBadgeText.Text = mod.ConfigModeBadge;
        SubtitleText.Text = $"{mod.Id}  v{mod.Version}" +
                            (string.IsNullOrWhiteSpace(mod.Author) ? "" : $"  ·  {mod.Author}") +
                            $"  ·  目录: {mod.ModDirectory}";

        ModViewHost.Content = provider.CreateView(context);
    }

    private async void Save_Click(object sender, RoutedEventArgs e)
    {
        SaveButton.IsEnabled = false;
        StatusText.Foreground = new SolidColorBrush(Color.FromRgb(0x60, 0xA5, 0xFA));
        StatusText.Text = "正在校验并保存配置...";
        try
        {
            var res = await _provider.SaveAsync();
            StatusText.Foreground = res.Ok
                ? new SolidColorBrush(Color.FromRgb(0x4A, 0xDE, 0x80))
                : new SolidColorBrush(Color.FromRgb(0xF8, 0x71, 0x71));
            StatusText.Text = res.Message;
            _context.Log(res.Ok ? "OK" : "ERR", $"[{_context.ModId}] {res.Message}");
        }
        catch (Exception ex)
        {
            StatusText.Foreground = new SolidColorBrush(Color.FromRgb(0xF8, 0x71, 0x71));
            StatusText.Text = $"保存异常: {ex.Message}";
            _context.Log("ERR", $"[{_context.ModId}] 保存异常: {ex.Message}");
        }
        finally
        {
            SaveButton.IsEnabled = true;
        }
    }

    private void ResetDefaults_Click(object sender, RoutedEventArgs e)
    {
        _provider.ResetDefaults();
        StatusText.Foreground = new SolidColorBrush(Color.FromRgb(0xFB, 0xBF, 0x24));
        StatusText.Text = "已恢复界面默认值（尚未保存，请点击“保存配置”落盘）";
    }

    private void Close_Click(object sender, RoutedEventArgs e)
    {
        Close();
    }
}
