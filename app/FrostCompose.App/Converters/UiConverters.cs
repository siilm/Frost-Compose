using System.Globalization;
using System.Windows;
using System.Windows.Data;
using System.Windows.Media;

namespace FrostCompose.App.Converters;

public sealed class IndexToVisibilityConverter : IValueConverter
{
    public object Convert(object? value, Type targetType, object? parameter, CultureInfo culture)
    {
        if (value is int idx && parameter is string s && int.TryParse(s, out int target))
        {
            return idx == target ? Visibility.Visible : Visibility.Collapsed;
        }
        return Visibility.Collapsed;
    }

    public object ConvertBack(object? value, Type targetType, object? parameter, CultureInfo culture)
        => Binding.DoNothing;
}

public sealed class IndexEqualsConverter : IValueConverter
{
    public object Convert(object? value, Type targetType, object? parameter, CultureInfo culture)
    {
        if (value is int idx && parameter is string s && int.TryParse(s, out int target))
        {
            return idx == target ? "Active" : "";
        }
        return "";
    }

    public object ConvertBack(object? value, Type targetType, object? parameter, CultureInfo culture)
        => Binding.DoNothing;
}

public sealed class BoolToStatusBrushConverter : IValueConverter
{
    private static readonly SolidColorBrush ActiveBrush = new(Color.FromRgb(0x22, 0xC5, 0x5E));
    private static readonly SolidColorBrush InactiveBrush = new(Color.FromRgb(0x64, 0x74, 0x8B));

    static BoolToStatusBrushConverter()
    {
        ActiveBrush.Freeze();
        InactiveBrush.Freeze();
    }

    public object Convert(object? value, Type targetType, object? parameter, CultureInfo culture)
        => value is true ? ActiveBrush : InactiveBrush;

    public object ConvertBack(object? value, Type targetType, object? parameter, CultureInfo culture)
        => Binding.DoNothing;
}

public sealed class LogLevelToBrushConverter : IValueConverter
{
    private static readonly SolidColorBrush OkBrush = new(Color.FromRgb(0x4A, 0xDE, 0x80));
    private static readonly SolidColorBrush WarnBrush = new(Color.FromRgb(0xFB, 0xBF, 0x24));
    private static readonly SolidColorBrush ErrBrush = new(Color.FromRgb(0xF8, 0x71, 0x71));
    private static readonly SolidColorBrush InfoBrush = new(Color.FromRgb(0x60, 0xA5, 0xFA));

    static LogLevelToBrushConverter()
    {
        OkBrush.Freeze();
        WarnBrush.Freeze();
        ErrBrush.Freeze();
        InfoBrush.Freeze();
    }

    public object Convert(object? value, Type targetType, object? parameter, CultureInfo culture)
    {
        return (value as string)?.ToUpperInvariant() switch
        {
            "OK" => OkBrush,
            "WARN" => WarnBrush,
            "ERR" => ErrBrush,
            _ => InfoBrush
        };
    }

    public object ConvertBack(object? value, Type targetType, object? parameter, CultureInfo culture)
        => Binding.DoNothing;
}
