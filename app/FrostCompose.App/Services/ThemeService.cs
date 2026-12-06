using System.Globalization;
using System.Runtime.InteropServices;
using System.Windows;
using System.Windows.Interop;
using System.Windows.Media;
using Microsoft.Win32;

namespace FrostCompose.App.Services;

public enum AppThemePreference
{
    Dark,
    Light,
    System
}

public sealed record AccentColorPreset(string Name, string Hex)
{
    public SolidColorBrush SwatchBrush
    {
        get
        {
            var br = new SolidColorBrush(ThemeService.ParseHexColor(Hex, Color.FromRgb(0x60, 0xCD, 0xFF)));
            br.Freeze();
            return br;
        }
    }
}

public static class ThemeService
{
    private const string DarkUri = "Styles/ThemeDark.xaml";
    private const string LightUri = "Styles/ThemeLight.xaml";
    public const string DefaultAccentHex = "#60CDFF";

    public static IReadOnlyList<AccentColorPreset> Presets { get; } =
    [
        new("冰川蓝", "#60CDFF"),
        new("深海蓝", "#3B82F6"),
        new("极光青", "#2DD4BF"),
        new("星云紫", "#A78BFA"),
        new("霞光粉", "#F472B6"),
        new("琥珀金", "#F59E0B"),
        new("翡翠绿", "#34D399"),
        new("战地橙", "#F97316")
    ];

    public static AppThemePreference CurrentPreference { get; private set; } = AppThemePreference.Dark;
    public static bool IsLightTheme { get; private set; }
    public static string CurrentAccentHex { get; private set; } = DefaultAccentHex;

    public static AppThemePreference ParsePreference(string? raw) => (raw ?? "").Trim().ToLowerInvariant() switch
    {
        "light" => AppThemePreference.Light,
        "system" or "auto" => AppThemePreference.System,
        _ => AppThemePreference.Dark
    };

    public static bool DetectWindowsLightMode()
    {
        try
        {
            using var key = Registry.CurrentUser.OpenSubKey(@"SOFTWARE\Microsoft\Windows\CurrentVersion\Themes\Personalize");
            if (key?.GetValue("AppsUseLightTheme") is int v)
            {
                return v != 0;
            }
        }
        catch { /* fallback to dark */ }
        return false;
    }

    public static bool ResolveIsLight(AppThemePreference preference) => preference switch
    {
        AppThemePreference.Light => true,
        AppThemePreference.System => DetectWindowsLightMode(),
        _ => false
    };

    public static bool TryParseHexColor(string? hex, out Color color)
    {
        color = default;
        if (string.IsNullOrWhiteSpace(hex)) return false;
        string clean = hex.Trim().TrimStart('#');
        if (clean.Length != 6) return false;
        if (!byte.TryParse(clean.AsSpan(0, 2), NumberStyles.HexNumber, CultureInfo.InvariantCulture, out byte r)) return false;
        if (!byte.TryParse(clean.AsSpan(2, 2), NumberStyles.HexNumber, CultureInfo.InvariantCulture, out byte g)) return false;
        if (!byte.TryParse(clean.AsSpan(4, 2), NumberStyles.HexNumber, CultureInfo.InvariantCulture, out byte b)) return false;
        color = Color.FromRgb(r, g, b);
        return true;
    }

    public static Color ParseHexColor(string? hex, Color fallback)
        => TryParseHexColor(hex, out var c) ? c : fallback;

    public static string NormalizeHex(string? hex)
        => TryParseHexColor(hex, out var c) ? $"#{c.R:X2}{c.G:X2}{c.B:X2}" : DefaultAccentHex;

    public static void ApplyTheme(bool isLight)
        => ApplyThemeAndAccent(isLight ? AppThemePreference.Light : AppThemePreference.Dark, CurrentAccentHex);

    public static void ApplyThemeAndAccent(AppThemePreference preference, string? accentHex)
    {
        CurrentPreference = preference;
        bool isLight = ResolveIsLight(preference);
        IsLightTheme = isLight;
        string normalizedHex = NormalizeHex(accentHex);
        CurrentAccentHex = normalizedHex;

        var app = Application.Current;
        if (app is null) return;

        var merged = app.Resources.MergedDictionaries;
        var targetUri = new Uri(isLight ? LightUri : DarkUri, UriKind.Relative);

        int existingIndex = -1;
        for (int i = 0; i < merged.Count; i++)
        {
            string? src = merged[i].Source?.OriginalString;
            if (src is not null &&
                (src.EndsWith("ThemeDark.xaml", StringComparison.OrdinalIgnoreCase) ||
                 src.EndsWith("ThemeLight.xaml", StringComparison.OrdinalIgnoreCase)))
            {
                existingIndex = i;
                break;
            }
        }

        var newDict = new ResourceDictionary { Source = targetUri };
        if (existingIndex >= 0)
        {
            merged[existingIndex] = newDict;
        }
        else
        {
            merged.Insert(0, newDict);
        }

        // Override accent brush tokens dynamically with theme-adapted contrast
        Color baseColor = ParseHexColor(normalizedHex, Color.FromRgb(0x60, 0xCD, 0xFF));
        ApplyAccentOverrides(app.Resources, baseColor, isLight);

        // Sync .NET 10 WPF native Fluent chrome & scrollbars across all open windows
        app.ThemeMode = isLight ? ThemeMode.Light : ThemeMode.Dark;
        foreach (Window win in app.Windows)
        {
            SyncWindowChrome(win);
        }
    }

    public static void SyncWindowChrome(Window window)
    {
        if (window is null) return;
        window.ThemeMode = IsLightTheme ? ThemeMode.Light : ThemeMode.Dark;

        var hwnd = new WindowInteropHelper(window).Handle;
        if (hwnd != IntPtr.Zero)
        {
            int useDark = IsLightTheme ? 0 : 1;
            const int DWMWA_USE_IMMERSIVE_DARK_MODE = 20;
            _ = DwmSetWindowAttribute(hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, ref useDark, sizeof(int));
        }
    }

    [DllImport("dwmapi.dll", PreserveSig = true)]
    private static extern int DwmSetWindowAttribute(IntPtr hwnd, int attr, ref int attrValue, int attrSize);

    private static void ApplyAccentOverrides(ResourceDictionary target, Color rawColor, bool isLight)
    {
        RgbToHsl(rawColor, out double h, out double s, out double l);

        // Ensure legible contrast against dark vs light surfaces
        double primaryL = isLight
            ? Math.Clamp(l * 0.72, 0.28, 0.44)
            : Math.Clamp(l < 0.56 ? l + 0.16 : l, 0.56, 0.76);
        double primaryS = Math.Clamp(s, 0.35, 0.95);

        Color primary = HslToRgb(h, primaryS, primaryL);
        Color hover = HslToRgb(h, primaryS, Math.Clamp(primaryL + (isLight ? 0.06 : 0.08), 0.18, 0.88));
        Color pressed = HslToRgb(h, primaryS, Math.Clamp(primaryL - 0.08, 0.14, 0.80));

        // WCAG luminance for crisp foreground text on primary accent buttons
        double relLum = (0.2126 * primary.R + 0.7152 * primary.G + 0.0722 * primary.B) / 255.0;
        Color accentText = relLum > 0.54 ? Color.FromRgb(0x07, 0x13, 0x1D) : Color.FromRgb(0xFF, 0xFF, 0xFF);

        target["AccentBrush"] = Freeze(primary);
        target["AccentHoverBrush"] = Freeze(hover);
        target["AccentPressedBrush"] = Freeze(pressed);
        target["AccentTextBrush"] = Freeze(accentText);
        target["AccentSubtleBrush"] = Freeze(Color.FromArgb(isLight ? (byte)0x1A : (byte)0x22, primary.R, primary.G, primary.B));
        target["AccentBorderBrush"] = Freeze(Color.FromArgb(isLight ? (byte)0x48 : (byte)0x56, primary.R, primary.G, primary.B));
        target["HeroCardBorderBrush"] = Freeze(Color.FromArgb(isLight ? (byte)0x3E : (byte)0x44, primary.R, primary.G, primary.B));
        target["RowSelectedBrush"] = Freeze(Color.FromArgb(isLight ? (byte)0x1E : (byte)0x26, primary.R, primary.G, primary.B));
    }

    private static SolidColorBrush Freeze(Color c)
    {
        var b = new SolidColorBrush(c);
        b.Freeze();
        return b;
    }

    private static void RgbToHsl(Color c, out double h, out double s, out double l)
    {
        double r = c.R / 255.0;
        double g = c.G / 255.0;
        double b = c.B / 255.0;
        double max = Math.Max(r, Math.Max(g, b));
        double min = Math.Min(r, Math.Min(g, b));
        l = (max + min) / 2.0;

        if (Math.Abs(max - min) < 1e-6)
        {
            h = 0;
            s = 0;
            return;
        }

        double d = max - min;
        s = l > 0.5 ? d / (2.0 - max - min) : d / (max + min);
        if (Math.Abs(max - r) < 1e-6) h = ((g - b) / d) + (g < b ? 6 : 0);
        else if (Math.Abs(max - g) < 1e-6) h = ((b - r) / d) + 2;
        else h = ((r - g) / d) + 4;
        h /= 6.0;
    }

    private static Color HslToRgb(double h, double s, double l)
    {
        double r, g, b;
        if (s <= 1e-6)
        {
            r = g = b = l;
        }
        else
        {
            double q = l < 0.5 ? l * (1 + s) : l + s - l * s;
            double p = 2 * l - q;
            r = HueToRgb(p, q, h + 1.0 / 3.0);
            g = HueToRgb(p, q, h);
            b = HueToRgb(p, q, h - 1.0 / 3.0);
        }
        return Color.FromRgb(
            (byte)Math.Clamp((int)Math.Round(r * 255), 0, 255),
            (byte)Math.Clamp((int)Math.Round(g * 255), 0, 255),
            (byte)Math.Clamp((int)Math.Round(b * 255), 0, 255));
    }

    private static double HueToRgb(double p, double q, double t)
    {
        if (t < 0) t += 1;
        if (t > 1) t -= 1;
        if (t < 1.0 / 6.0) return p + (q - p) * 6 * t;
        if (t < 0.5) return q;
        if (t < 2.0 / 3.0) return p + (q - p) * (2.0 / 3.0 - t) * 6;
        return p;
    }
}
