using System.Globalization;
using System.Windows;
using System.Windows.Data;
using System.Windows.Media;

namespace FrostCompose.App.Converters;

public sealed class BoolToVisibilityConverter : IValueConverter
{
    public bool Invert { get; set; }

    public object Convert(object? value, Type targetType, object? parameter, CultureInfo culture)
    {
        bool flag = value is bool b && b;
        if (Invert) flag = !flag;
        return flag ? Visibility.Visible : Visibility.Collapsed;
    }

    public object ConvertBack(object? value, Type targetType, object? parameter, CultureInfo culture)
    {
        bool vis = value is Visibility v && v == Visibility.Visible;
        return Invert ? !vis : vis;
    }
}

public sealed class InverseBoolConverter : IValueConverter
{
    public object Convert(object? value, Type targetType, object? parameter, CultureInfo culture)
        => value is bool b ? !b : true;

    public object ConvertBack(object? value, Type targetType, object? parameter, CultureInfo culture)
        => value is bool b ? !b : false;
}

public sealed class StringNotEmptyToVisibilityConverter : IValueConverter
{
    public bool Invert { get; set; }

    public object Convert(object? value, Type targetType, object? parameter, CultureInfo culture)
    {
        bool hasText = value is string s && !string.IsNullOrWhiteSpace(s);
        if (Invert) hasText = !hasText;
        return hasText ? Visibility.Visible : Visibility.Collapsed;
    }

    public object ConvertBack(object? value, Type targetType, object? parameter, CultureInfo culture)
        => throw new NotSupportedException();
}

public sealed class CountToVisibilityConverter : IValueConverter
{
    public bool ShowWhenZero { get; set; }

    public object Convert(object? value, Type targetType, object? parameter, CultureInfo culture)
    {
        int count = value is int n ? n : 0;
        bool visible = ShowWhenZero ? count == 0 : count > 0;
        return visible ? Visibility.Visible : Visibility.Collapsed;
    }

    public object ConvertBack(object? value, Type targetType, object? parameter, CultureInfo culture)
        => throw new NotSupportedException();
}

public sealed class EnumEqualsConverter : IValueConverter
{
    public object Convert(object? value, Type targetType, object? parameter, CultureInfo culture)
    {
        if (value is null || parameter is null) return false;
        return string.Equals(value.ToString(), parameter.ToString(), StringComparison.OrdinalIgnoreCase);
    }

    public object ConvertBack(object? value, Type targetType, object? parameter, CultureInfo culture)
    {
        if (value is true && parameter is not null && targetType.IsEnum)
        {
            return Enum.Parse(targetType, parameter.ToString()!, ignoreCase: true);
        }
        return Binding.DoNothing;
    }
}

public sealed class EnumEqualsToVisibilityConverter : IValueConverter
{
    public object Convert(object? value, Type targetType, object? parameter, CultureInfo culture)
    {
        if (value is null || parameter is null) return Visibility.Collapsed;
        return string.Equals(value.ToString(), parameter.ToString(), StringComparison.OrdinalIgnoreCase)
            ? Visibility.Visible
            : Visibility.Collapsed;
    }

    public object ConvertBack(object? value, Type targetType, object? parameter, CultureInfo culture)
        => throw new NotSupportedException();
}

public sealed class StringEqualsMultiConverter : IMultiValueConverter
{
    public object Convert(object[] values, Type targetType, object parameter, CultureInfo culture)
    {
        if (values.Length < 2) return false;
        string a = values[0]?.ToString()?.Trim() ?? "";
        string b = values[1]?.ToString()?.Trim() ?? "";
        return string.Equals(a, b, StringComparison.OrdinalIgnoreCase);
    }

    public object[] ConvertBack(object value, Type[] targetTypes, object parameter, CultureInfo culture)
        => throw new NotSupportedException();
}

public sealed class RunningDotBrushConverter : IValueConverter
{
    private static readonly SolidColorBrush RunningFallback = CreateFrozen(0x5C, 0xD6, 0x7A);
    private static readonly SolidColorBrush IdleFallback = CreateFrozen(0x7D, 0x89, 0x9C);

    public object Convert(object? value, Type targetType, object? parameter, CultureInfo culture)
    {
        if (value is true)
        {
            return Application.Current?.TryFindResource("SuccessBrush") as Brush ?? RunningFallback;
        }
        return Application.Current?.TryFindResource("TextMutedBrush") as Brush ?? IdleFallback;
    }

    public object ConvertBack(object? value, Type targetType, object? parameter, CultureInfo culture)
        => throw new NotSupportedException();

    private static SolidColorBrush CreateFrozen(byte r, byte g, byte b)
    {
        var brush = new SolidColorBrush(Color.FromRgb(r, g, b));
        brush.Freeze();
        return brush;
    }
}

public sealed class StatusToneBrushConverter : IValueConverter
{
    private static readonly SolidColorBrush SuccessFg = Freeze(0x5C, 0xD6, 0x7A);
    private static readonly SolidColorBrush WarningFg = Freeze(0xF5, 0xBC, 0x4A);
    private static readonly SolidColorBrush ErrorFg = Freeze(0xFF, 0x6B, 0x78);
    private static readonly SolidColorBrush MutedFg = Freeze(0x9A, 0xA9, 0xC0);

    private static readonly SolidColorBrush SuccessBg = Freeze(0x1F, 0x5C, 0xD6, 0x7A);
    private static readonly SolidColorBrush WarningBg = Freeze(0x22, 0xF5, 0xBC, 0x4A);
    private static readonly SolidColorBrush ErrorBg = Freeze(0x24, 0xFF, 0x6B, 0x78);
    private static readonly SolidColorBrush MutedBg = Freeze(0x1E, 0x9A, 0xA9, 0xC0);

    public bool IsBackground { get; set; }

    public object Convert(object? value, Type targetType, object? parameter, CultureInfo culture)
    {
        string tone = (value as string ?? "").ToLowerInvariant();
        if (IsBackground)
        {
            string? key = tone switch
            {
                "success" or "ok" => "SuccessSubtleBrush",
                "warning" or "warn" or "conflict" => "WarningSubtleBrush",
                "error" or "err" or "fatal" => "DangerSubtleBrush",
                _ => null
            };
            if (key is not null && Application.Current?.TryFindResource(key) is Brush resBg)
            {
                return resBg;
            }
            return tone switch
            {
                "success" or "ok" => SuccessBg,
                "warning" or "warn" or "conflict" => WarningBg,
                "error" or "err" or "fatal" => ErrorBg,
                _ => MutedBg
            };
        }

        string fgKey = tone switch
        {
            "success" or "ok" => "SuccessBrush",
            "warning" or "warn" or "conflict" => "WarningBrush",
            "error" or "err" or "fatal" => "DangerBrush",
            _ => "TextSecondaryBrush"
        };
        if (Application.Current?.TryFindResource(fgKey) is Brush resFg)
        {
            return resFg;
        }
        return tone switch
        {
            "success" or "ok" => SuccessFg,
            "warning" or "warn" or "conflict" => WarningFg,
            "error" or "err" or "fatal" => ErrorFg,
            _ => MutedFg
        };
    }

    public object ConvertBack(object? value, Type targetType, object? parameter, CultureInfo culture)
        => throw new NotSupportedException();

    private static SolidColorBrush Freeze(byte r, byte g, byte b)
    {
        var br = new SolidColorBrush(Color.FromRgb(r, g, b));
        br.Freeze();
        return br;
    }

    private static SolidColorBrush Freeze(byte a, byte r, byte g, byte b)
    {
        var br = new SolidColorBrush(Color.FromArgb(a, r, g, b));
        br.Freeze();
        return br;
    }
}
