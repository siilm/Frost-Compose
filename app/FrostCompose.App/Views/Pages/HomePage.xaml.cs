using System.Windows;
using System.Windows.Controls;
using FrostCompose.App.ViewModels;
using Microsoft.Win32;

namespace FrostCompose.App.Views.Pages;

public partial class HomePage : UserControl
{
    public HomePage()
    {
        InitializeComponent();
    }

    private MainViewModel? Vm => DataContext as MainViewModel;

    public void PromptBrowseGameDirectory()
    {
        if (Vm is null) return;
        var dlg = new OpenFolderDialog
        {
            Title = "选择《战地 1》安装目录",
            InitialDirectory = System.IO.Directory.Exists(Vm.GameDirectory) ? Vm.GameDirectory : ""
        };
        if (dlg.ShowDialog() == true && !string.IsNullOrWhiteSpace(dlg.FolderName))
        {
            Vm.GameDirectory = dlg.FolderName;
        }
    }

    public async void PromptImportDatapack()
    {
        if (Vm is null) return;
        var dlg = new OpenFileDialog
        {
            Title = "导入离线数据包",
            Filter = "离线数据包 (*.fcdatapack;*.zip)|*.fcdatapack;*.zip|所有文件 (*.*)|*.*",
            Multiselect = false
        };
        if (dlg.ShowDialog() == true && !string.IsNullOrWhiteSpace(dlg.FileName))
        {
            await Vm.ImportDatapackFromPathAsync(dlg.FileName);
        }
    }

    private void BrowseGameDir_Click(object sender, RoutedEventArgs e)
        => PromptBrowseGameDirectory();

    private void ImportDatapack_Click(object sender, RoutedEventArgs e)
        => PromptImportDatapack();

    private void SaveCredentials_Click(object sender, RoutedEventArgs e)
    {
        if (Vm is null) return;
        if (Vm.SaveCredentials(AuthPasswordBox.Password))
        {
            AuthPasswordBox.Clear();
        }
    }

    private void OpenModsPage_Click(object sender, RoutedEventArgs e)
    {
        if (Vm is not null)
        {
            Vm.SelectedPage = AppPage.Mods;
        }
    }
}
