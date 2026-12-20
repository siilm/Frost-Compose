using System.ComponentModel;
using System.Windows;
using System.Windows.Media;
using System.Windows.Media.Animation;
using FrostCompose.App.ViewModels;

namespace FrostCompose.App;

public partial class MainWindow : Window
{
    private readonly MainViewModel _vm;

    public MainWindow()
    {
        InitializeComponent();
        _vm = new MainViewModel();
        DataContext = _vm;
        if (_vm.IsDevMode)
        {
            Title = "Frost Compose [Dev Mode]";
        }

        _vm.RequestBrowseGameDirectory += () => HomePageView.PromptBrowseGameDirectory();
        _vm.RequestImportDatapack += () => HomePageView.PromptImportDatapack();
        _vm.PropertyChanged += OnViewModelPropertyChanged;
        PreviewMouseWheel += (_, e) => Services.WheelScrollRouter.HandlePreviewMouseWheel(e);
        SourceInitialized += (_, _) => Services.ThemeService.SyncWindowChrome(this);
        ContentRendered += async (_, _) => await _vm.InitializeAsync();

        Closed += (_, _) =>
        {
            _vm.PropertyChanged -= OnViewModelPropertyChanged;
            _vm.Dispose();
        };
    }

    private void OnViewModelPropertyChanged(object? sender, PropertyChangedEventArgs e)
    {
        if (e.PropertyName == nameof(MainViewModel.SelectedPage))
        {
            AnimateActivePageEntrance(_vm.SelectedPage);
        }
        else if (e.PropertyName == nameof(MainViewModel.IsOobeVisible) && !_vm.IsOobeVisible)
        {
            AnimateActivePageEntrance(_vm.SelectedPage);
        }
    }

    private void AnimateActivePageEntrance(AppPage page)
    {
        UIElement target = page switch
        {
            AppPage.Home => HomePageView,
            AppPage.Dedicated => DedicatedPageView,
            AppPage.Mods => ModsPageView,
            AppPage.Logs => LogsPageView,
            AppPage.Tools => ToolsPageView,
            AppPage.Theme => ThemePageView,
            AppPage.Advanced => AdvancedPageView,
            _ => HomePageView
        };

        var ease = new CubicEase { EasingMode = EasingMode.EaseOut };

        var fadeIn = new DoubleAnimation
        {
            From = 0.0,
            To = 1.0,
            Duration = TimeSpan.FromMilliseconds(180),
            EasingFunction = ease
        };
        target.BeginAnimation(OpacityProperty, fadeIn);

        if (target.RenderTransform is TranslateTransform tt)
        {
            var slideUp = new DoubleAnimation
            {
                From = 14.0,
                To = 0.0,
                Duration = TimeSpan.FromMilliseconds(220),
                EasingFunction = ease
            };
            tt.BeginAnimation(TranslateTransform.YProperty, slideUp);
        }
    }
}
