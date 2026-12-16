using System.Windows;
using System.Windows.Controls;
using FrostCompose.App.ViewModels;

namespace FrostCompose.App.Views.Pages;

public partial class DedicatedPage : UserControl
{
    public DedicatedPage()
    {
        InitializeComponent();
    }

    private void OpenHomePage_Click(object sender, RoutedEventArgs e)
    {
        if (DataContext is MainViewModel vm)
        {
            vm.SelectedPage = AppPage.Home;
        }
    }
}
