using System.Windows;
using System.Windows.Controls;
using FrostCompose.App.ViewModels;
using Microsoft.Win32;

namespace FrostCompose.App.Views.Pages;

public partial class LogsPage : UserControl
{
    private MainViewModel? _subscribedVm;

    public LogsPage()
    {
        InitializeComponent();
        DataContextChanged += OnDataContextChanged;
    }

    private MainViewModel? Vm => DataContext as MainViewModel;

    private void OnDataContextChanged(object sender, DependencyPropertyChangedEventArgs e)
    {
        if (_subscribedVm is not null)
        {
            _subscribedVm.LogsUpdated -= OnLogsUpdated;
            _subscribedVm = null;
        }

        if (Vm is not null)
        {
            _subscribedVm = Vm;
            _subscribedVm.LogsUpdated += OnLogsUpdated;
        }
    }

    private void OnLogsUpdated()
    {
        if (Vm is null || !Vm.AutoScrollLogs) return;
        if (LogListBox.Items.Count > 0)
        {
            LogListBox.ScrollIntoView(LogListBox.Items[^1]);
        }
    }

    private void ClearSearch_Click(object sender, RoutedEventArgs e)
    {
        if (Vm is not null) Vm.LogSearchText = "";
    }

    private void CopyLogs_Click(object sender, RoutedEventArgs e)
    {
        if (Vm is null) return;
        string text = Vm.GetVisibleLogsText();
        if (!string.IsNullOrEmpty(text))
        {
            Clipboard.SetText(text);
        }
    }

    private void ExportLogs_Click(object sender, RoutedEventArgs e)
    {
        if (Vm is null) return;
        string prefix = Vm.IsRuntimeLogSource ? "fc_runtime" : "fc_launcher";
        var dlg = new SaveFileDialog
        {
            Title = "导出日志",
            FileName = $"{prefix}_{DateTime.Now:yyyyMMdd_HHmmss}.log",
            Filter = "日志文件 (*.log)|*.log|文本文件 (*.txt)|*.txt|所有文件 (*.*)|*.*"
        };
        if (dlg.ShowDialog() == true && !string.IsNullOrWhiteSpace(dlg.FileName))
        {
            Vm.ExportLogsToFile(dlg.FileName);
        }
    }
}
