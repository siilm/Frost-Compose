using System.Windows;
using System.Windows.Input;
using FrostCompose.App.ViewModels;
using Microsoft.Win32;

namespace FrostCompose.App;

public partial class MainWindow : Window
{
    private readonly MainViewModel _vm;

    public MainWindow()
    {
        InitializeComponent();
        _vm = new MainViewModel();
        DataContext = _vm;
        Closed += (_, _) => _vm.Dispose();
    }

    private void BrowseGameDir_Click(object sender, RoutedEventArgs e)
    {
        var dlg = new OpenFolderDialog
        {
            Title = "选择 Battlefield 1 游戏安装根目录（含 bf1.exe）"
        };
        if (!string.IsNullOrWhiteSpace(_vm.GameDirectory) && System.IO.Directory.Exists(_vm.GameDirectory))
        {
            dlg.InitialDirectory = _vm.GameDirectory;
        }
        if (dlg.ShowDialog(this) == true)
        {
            _vm.GameDirectory = dlg.FolderName;
        }
    }

    private async void ImportDatapack_Click(object sender, RoutedEventArgs e)
    {
        var dlg = new OpenFileDialog
        {
            Title = "导入 BF1 离线基础数据包 (.fcdatapack / .zip)",
            Filter = "Frost Compose 离线数据包 (*.fcdatapack;*.zip)|*.fcdatapack;*.zip|所有文件 (*.*)|*.*"
        };
        if (dlg.ShowDialog(this) == true)
        {
            await _vm.ImportDatapackFromPathAsync(dlg.FileName);
        }
    }

    private void SaveOfflineCredentials_Click(object sender, RoutedEventArgs e)
    {
        _vm.SaveOfflineCredentials(EaPasswordBox.Password);
    }

    private void BrowseGameExe_Click(object sender, RoutedEventArgs e)
    {
        var dlg = new OpenFileDialog
        {
            Title = "选择离线版 BF1OFFLINE.exe",
            Filter = "可执行文件 (*.exe)|*.exe|所有文件 (*.*)|*.*",
            FileName = "BF1OFFLINE.exe"
        };
        if (dlg.ShowDialog(this) == true)
        {
            _vm.GameExePath = dlg.FileName;
        }
    }

    private void BrowseModDll_Click(object sender, RoutedEventArgs e)
    {
        var dlg = new OpenFileDialog
        {
            Title = "选择 Frost Compose C-ABI Mod DLL",
            Filter = "动态链接库 (*.dll)|*.dll|所有文件 (*.*)|*.*"
        };
        if (dlg.ShowDialog(this) == true)
        {
            _vm.ModPathInput = dlg.FileName;
        }
    }

    private void AssetMeshesGrid_MouseDoubleClick(object sender, MouseButtonEventArgs e)
    {
        if (_vm.UseSelectedAssetMeshCommand.CanExecute(null))
        {
            _vm.UseSelectedAssetMeshCommand.Execute(null);
        }
    }

    private void OpenModConfig_Click(object sender, RoutedEventArgs e)
    {
        _vm.OpenSelectedModConfigWindow(this);
    }

    private void InstallFcmod_Click(object sender, RoutedEventArgs e)
    {
        var dlg = new OpenFileDialog
        {
            Title = "选择 Frost Compose 模组包 (.fcmod)",
            Filter = "Frost Compose 模组包 (*.fcmod;*.zip)|*.fcmod;*.zip|所有文件 (*.*)|*.*"
        };
        if (dlg.ShowDialog(this) == true)
        {
            _vm.InstallFcmodPackage(dlg.FileName);
        }
    }

    private void ModsGrid_MouseDoubleClick(object sender, MouseButtonEventArgs e)
    {
        if (_vm.SelectedMod is { HasConfigUi: true })
        {
            _vm.OpenSelectedModConfigWindow(this);
        }
    }
}
