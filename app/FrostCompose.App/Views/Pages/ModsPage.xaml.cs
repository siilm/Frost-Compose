using System.IO;
using System.Windows;
using System.Windows.Controls;
using FrostCompose.App.Services;
using FrostCompose.App.ViewModels;
using Microsoft.Win32;

namespace FrostCompose.App.Views.Pages;

public partial class ModsPage : UserControl
{
    public ModsPage()
    {
        InitializeComponent();
    }

    private MainViewModel? Vm => DataContext as MainViewModel;

    private async void InstallMod_Click(object sender, RoutedEventArgs e)
    {
        if (Vm is null) return;
        var dlg = new OpenFileDialog
        {
            Title = "安装模组",
            Filter = "Frost Compose 模组 (*.fcmod)|*.fcmod|所有文件 (*.*)|*.*",
            Multiselect = true
        };
        if (dlg.ShowDialog() == true && dlg.FileNames.Length > 0)
        {
            await Vm.InstallFcmodFilesAsync(dlg.FileNames);
        }
    }

    private void ModToggle_Click(object sender, RoutedEventArgs e)
    {
        if (Vm is null) return;
        if (sender is FrameworkElement { DataContext: ModPackageItem mod })
        {
            Vm.ToggleModEnabled(mod);
        }
    }

    private void OpenModConfig_Click(object sender, RoutedEventArgs e)
    {
        if (Vm is null) return;
        if (sender is not FrameworkElement { DataContext: ModPackageItem mod }) return;

        var (ok, provider, ctx, err) = Vm.PrepareModConfig(mod);
        if (!ok || provider is null || ctx is null)
        {
            MessageBox.Show(Window.GetWindow(this), err, "模组配置", MessageBoxButton.OK, MessageBoxImage.Warning);
            return;
        }

        var win = new ModConfigWindow(mod, provider, ctx)
        {
            Owner = Window.GetWindow(this)
        };
        win.ShowDialog();
    }

    private void UninstallMod_Click(object sender, RoutedEventArgs e)
    {
        if (Vm is null) return;
        if (sender is not FrameworkElement { DataContext: ModPackageItem mod }) return;

        var confirm = MessageBox.Show(
            Window.GetWindow(this),
            $"确定要移除模组“{mod.Name}”吗？此操作会删除该模组目录及其配置文件。",
            "移除模组",
            MessageBoxButton.YesNo,
            MessageBoxImage.Question);

        if (confirm == MessageBoxResult.Yes)
        {
            Vm.UninstallMod(mod);
        }
    }

    private void Page_DragEnter(object sender, DragEventArgs e)
    {
        if (HasFcmodDrop(e))
        {
            e.Effects = DragDropEffects.Copy;
            DropOverlay.Visibility = Visibility.Visible;
        }
        else
        {
            e.Effects = DragDropEffects.None;
        }
        e.Handled = true;
    }

    private void Page_DragLeave(object sender, DragEventArgs e)
    {
        DropOverlay.Visibility = Visibility.Collapsed;
    }

    private async void Page_Drop(object sender, DragEventArgs e)
    {
        DropOverlay.Visibility = Visibility.Collapsed;
        if (Vm is null || !e.Data.GetDataPresent(DataFormats.FileDrop)) return;

        if (e.Data.GetData(DataFormats.FileDrop) is string[] files)
        {
            var fcmods = files.Where(f => string.Equals(Path.GetExtension(f), ".fcmod", StringComparison.OrdinalIgnoreCase)).ToList();
            if (fcmods.Count > 0)
            {
                await Vm.InstallFcmodFilesAsync(fcmods);
            }
        }
    }

    private static bool HasFcmodDrop(DragEventArgs e)
    {
        if (!e.Data.GetDataPresent(DataFormats.FileDrop)) return false;
        if (e.Data.GetData(DataFormats.FileDrop) is not string[] files) return false;
        return files.Any(f => string.Equals(Path.GetExtension(f), ".fcmod", StringComparison.OrdinalIgnoreCase));
    }
}
