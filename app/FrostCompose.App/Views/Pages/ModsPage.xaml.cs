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

    private void DataMenu_Click(object sender, RoutedEventArgs e)
    {
        if (sender is Button { ContextMenu: { } menu } button)
        {
            menu.PlacementTarget = button;
            menu.Placement = System.Windows.Controls.Primitives.PlacementMode.Bottom;
            menu.IsOpen = true;
        }
    }

    private async void DataAction_Click(object sender, RoutedEventArgs e)
    {
        if (Vm is null || sender is not MenuItem { Tag: string action }) return;
        if (action == "open") Vm.OpenModsFolderCommand.Execute(null);
        else if (action == "verify_gc") await Vm.VerifyAndGcExternalAssetsAsync();
        else await Vm.ManageStateAsync(action);
    }

    private async void ResetData_Click(object sender, RoutedEventArgs e)
    {
        if (Vm != null && sender is FrameworkElement { DataContext: ModPackageItem mod })
            await Vm.ManageStateAsync("reset", mod.Id);
    }

    private async void InstallMod_Click(object sender, RoutedEventArgs e)
    {
        if (Vm is null) return;
        var dlg = new OpenFileDialog
        {
            Title = "安装模组或导入外部资产",
            Filter = "Frost Compose 模组与资产 (*.fcmod;*.fcasset)|*.fcmod;*.fcasset|模组 (*.fcmod)|*.fcmod|外部资产 (*.fcasset)|*.fcasset|所有文件 (*.*)|*.*",
            Multiselect = true
        };
        if (dlg.ShowDialog() == true && dlg.FileNames.Length > 0)
        {
            var fcmods = dlg.FileNames.Where(f => string.Equals(Path.GetExtension(f), ".fcmod", StringComparison.OrdinalIgnoreCase)).ToList();
            if (fcmods.Count > 0)
            {
                await Vm.InstallFcmodFilesAsync(fcmods);
            }
            var fcassets = dlg.FileNames.Where(f => string.Equals(Path.GetExtension(f), ".fcasset", StringComparison.OrdinalIgnoreCase)).ToList();
            if (fcassets.Count > 0)
            {
                await Vm.ImportExternalAssetFilesAsync(fcassets);
            }
        }
    }

    private async void ModToggle_Click(object sender, RoutedEventArgs e)
    {
        if (Vm is null) return;
        if (sender is FrameworkElement { DataContext: ModPackageItem mod })
        {
            await Vm.ToggleModEnabledAsync(mod);
        }
    }

    private async void OpenModConfig_Click(object sender, RoutedEventArgs e)
    {
        if (Vm is null) return;
        if (sender is not FrameworkElement { DataContext: ModPackageItem mod }) return;

        var (ok, provider, ctx, targetSession, err) = Vm.PrepareModConfig(mod);
        if (!ok || provider is null || ctx is null)
        {
            MessageBox.Show(Window.GetWindow(this), err, "模组配置", MessageBoxButton.OK, MessageBoxImage.Warning);
            return;
        }

        var win = new ModConfigWindow(mod, provider, ctx, targetSession)
        {
            Owner = Window.GetWindow(this)
        };
        if (win.ShowDialog() == true)
        {
            await Vm.RefreshModCatalogInBackgroundAsync();
        }
    }

    private async void UninstallMod_Click(object sender, RoutedEventArgs e)
    {
        if (Vm is null) return;
        if (sender is not FrameworkElement { DataContext: ModPackageItem mod }) return;

        var confirm = MessageBox.Show(
            Window.GetWindow(this),
            $"确定要移除模组“{mod.Name}”吗？此操作仅删除模组只读载荷目录，保留外置用户配置与运行数据。",
            "移除模组",
            MessageBoxButton.YesNo,
            MessageBoxImage.Question);

        if (confirm == MessageBoxResult.Yes)
        {
            await Vm.UninstallModAsync(mod);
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
            var fcassets = files.Where(f => string.Equals(Path.GetExtension(f), ".fcasset", StringComparison.OrdinalIgnoreCase)).ToList();
            if (fcassets.Count > 0)
            {
                await Vm.ImportExternalAssetFilesAsync(fcassets);
            }
        }
    }

    private static bool HasFcmodDrop(DragEventArgs e)
    {
        if (!e.Data.GetDataPresent(DataFormats.FileDrop)) return false;
        if (e.Data.GetData(DataFormats.FileDrop) is not string[] files) return false;
        return files.Any(f =>
            string.Equals(Path.GetExtension(f), ".fcmod", StringComparison.OrdinalIgnoreCase) ||
            string.Equals(Path.GetExtension(f), ".fcasset", StringComparison.OrdinalIgnoreCase));
    }
}
