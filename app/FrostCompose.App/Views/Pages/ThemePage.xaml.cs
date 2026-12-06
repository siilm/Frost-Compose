using System.Diagnostics;
using System.Windows.Controls;
using System.Windows.Navigation;

namespace FrostCompose.App.Views.Pages;

public partial class ThemePage : UserControl
{
    public ThemePage()
    {
        InitializeComponent();
    }

    private void Hyperlink_RequestNavigate(object sender, RequestNavigateEventArgs e)
    {
        try
        {
            Process.Start(new ProcessStartInfo(e.Uri.AbsoluteUri) { UseShellExecute = true });
        }
        catch { /* ignore shell launch errors */ }
        e.Handled = true;
    }
}
