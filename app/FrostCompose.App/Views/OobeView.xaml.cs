using System.ComponentModel;
using System.Diagnostics;
using System.IO;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Media;
using System.Windows.Media.Animation;
using System.Windows.Navigation;
using FrostCompose.App.ViewModels;
using Microsoft.Win32;

namespace FrostCompose.App.Views;

public partial class OobeView : UserControl
{
    private MainViewModel? _subscribedVm;

    public OobeView()
    {
        InitializeComponent();
        DataContextChanged += OnDataContextChanged;
    }

    private MainViewModel? Vm => DataContext as MainViewModel;

    private void OnDataContextChanged(object sender, DependencyPropertyChangedEventArgs e)
    {
        if (_subscribedVm is not null)
        {
            _subscribedVm.PropertyChanged -= OnVmPropertyChanged;
            _subscribedVm = null;
        }
        if (Vm is not null)
        {
            _subscribedVm = Vm;
            _subscribedVm.PropertyChanged += OnVmPropertyChanged;
        }
    }

    private void OnVmPropertyChanged(object? sender, PropertyChangedEventArgs e)
    {
        if (e.PropertyName == nameof(MainViewModel.OobeStep) && Vm is not null)
        {
            AnimateStep(Vm.OobeStep);
        }
    }

    private void AnimateStep(int step)
    {
        UIElement panel = step switch
        {
            0 => Step0Panel,
            1 => Step1Panel,
            _ => Step2Panel
        };

        var ease = new CubicEase { EasingMode = EasingMode.EaseOut };
        panel.BeginAnimation(OpacityProperty, new DoubleAnimation
        {
            From = 0,
            To = 1,
            Duration = TimeSpan.FromMilliseconds(180),
            EasingFunction = ease
        });

        if (panel.RenderTransform is TranslateTransform tt)
        {
            tt.BeginAnimation(TranslateTransform.XProperty, new DoubleAnimation
            {
                From = 18,
                To = 0,
                Duration = TimeSpan.FromMilliseconds(220),
                EasingFunction = ease
            });
        }
    }

    private void Hyperlink_RequestNavigate(object sender, RequestNavigateEventArgs e)
    {
        OpenUrl(e.Uri.AbsoluteUri);
        e.Handled = true;
    }

    private void OpenDatapackDownload_Click(object sender, RoutedEventArgs e)
    {
        OpenUrl(MainViewModel.DatapackDownloadUrl);
    }

    private void CopyDatapackLink_Click(object sender, RoutedEventArgs e)
    {
        Clipboard.SetText($"{MainViewModel.DatapackDownloadUrl}  提取码：{MainViewModel.DatapackExtractCode}");
        if (Vm is not null)
        {
            Vm.OobeDatapackFeedback = "已复制网盘链接与提取码";
        }
    }

    private async void ImportDatapack_Click(object sender, RoutedEventArgs e)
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

    private async void Oobe_Drop(object sender, DragEventArgs e)
    {
        if (Vm is null || !Vm.IsOobeStep2 || !e.Data.GetDataPresent(DataFormats.FileDrop)) return;
        if (e.Data.GetData(DataFormats.FileDrop) is string[] files)
        {
            string? pack = files.FirstOrDefault(f =>
                string.Equals(Path.GetExtension(f), ".fcdatapack", StringComparison.OrdinalIgnoreCase) ||
                string.Equals(Path.GetExtension(f), ".zip", StringComparison.OrdinalIgnoreCase));
            if (!string.IsNullOrEmpty(pack))
            {
                await Vm.ImportDatapackFromPathAsync(pack);
            }
        }
    }

    private static void OpenUrl(string url)
    {
        try
        {
            Process.Start(new ProcessStartInfo(url) { UseShellExecute = true });
        }
        catch { /* ignore shell launch failures */ }
    }
}
