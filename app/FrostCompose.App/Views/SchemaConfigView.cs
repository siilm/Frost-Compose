using System.Globalization;
using System.IO;
using System.Text.Json;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Media;
using FrostCompose.App.Services;
using FrostCompose.ModUI.Contracts;

namespace FrostCompose.App.Views;

/// <summary>
/// Tier-1 zero-code configuration renderer: turns declarative ConfigSchemaSectionDto entries from mod.json
/// into a cohesive native dark Fluent WPF form and persists values to the mod's JSON config file.
/// </summary>
public sealed class SchemaConfigProvider : IModConfigProvider
{
    private readonly ModManifestDto _manifest;
    private readonly Dictionary<string, Func<object?>> _getters = new(StringComparer.OrdinalIgnoreCase);
    private readonly Dictionary<string, Action<JsonElement?>> _setters = new(StringComparer.OrdinalIgnoreCase);
    private readonly Dictionary<string, JsonElement?> _defaults = new(StringComparer.OrdinalIgnoreCase);
    private ModConfigContext? _context;
    private string _modDataRoot = ModStateService.DefaultModDataRoot;
    private ulong _loadedRevision;
    private string _loadedOverrideSha256 = "";
    private Dictionary<string, JsonElement> _overrides = new();
    private readonly Dictionary<string, object?> _initial = new(StringComparer.OrdinalIgnoreCase);

    private static readonly JsonSerializerOptions PrettyJson = new() { WriteIndented = true };

    public SchemaConfigProvider(ModManifestDto manifest)
    {
        _manifest = manifest;
    }

    public string DisplayTitle => $"{_manifest.Name} — 参数配置";

    public FrameworkElement CreateView(ModConfigContext context)
    {
        _context = context;
        if (!string.IsNullOrWhiteSpace(context.ModDataDirectory))
        {
            string? parent = Path.GetDirectoryName(context.ModDataDirectory.TrimEnd(Path.DirectorySeparatorChar, Path.AltDirectorySeparatorChar));
            if (!string.IsNullOrWhiteSpace(parent)) _modDataRoot = parent;
        }

        var loaded = ModStateService.LoadConfigState(context.ModDirectory, _modDataRoot, context.ModId, _manifest.ConfigFile);
        if (!loaded.Ok)
        {
            _context = null;
            return new TextBlock { Text = $"配置读取失败，已禁止覆盖：{loaded.Error}", TextWrapping = TextWrapping.Wrap };
        }
        _overrides = JsonSerializer.Deserialize<Dictionary<string, JsonElement>>(loaded.OverrideJson)!;
        _loadedRevision = loaded.Revision;
        _loadedOverrideSha256 = loaded.OverrideSha256;
        Dictionary<string, JsonElement> existing = ParseObjectDict(loaded.EffectiveJson);

        var rootStack = new StackPanel { Margin = new Thickness(4, 2, 10, 8) };
        var sections = _manifest.ConfigSchema ?? [];

        foreach (var sec in sections)
        {
            var card = new Border
            {
                BorderThickness = new Thickness(1),
                CornerRadius = new CornerRadius(8),
                Padding = new Thickness(18, 16, 18, 12),
                Margin = new Thickness(0, 0, 0, 12)
            };
            BindThemeBrush(card, Border.BackgroundProperty, "SurfaceCardBrush", Color.FromRgb(0x1F, 0x25, 0x32));
            BindThemeBrush(card, Border.BorderBrushProperty, "StrokeSubtleBrush", Color.FromRgb(0x2D, 0x36, 0x48));

            var secPanel = new StackPanel();
            var secTitle = new TextBlock
            {
                Text = sec.Title,
                FontSize = 14.5,
                FontWeight = FontWeights.SemiBold,
                Margin = new Thickness(0, 0, 0, string.IsNullOrWhiteSpace(sec.Description) ? 12 : 4)
            };
            BindThemeBrush(secTitle, TextBlock.ForegroundProperty, "TextPrimaryBrush", Color.FromRgb(0xF0, 0xF5, 0xFA));
            secPanel.Children.Add(secTitle);

            if (!string.IsNullOrWhiteSpace(sec.Description))
            {
                var secDesc = new TextBlock
                {
                    Text = sec.Description,
                    FontSize = 12,
                    TextWrapping = TextWrapping.Wrap,
                    Margin = new Thickness(0, 0, 0, 12)
                };
                BindThemeBrush(secDesc, TextBlock.ForegroundProperty, "TextSecondaryBrush", Color.FromRgb(0x9A, 0xA9, 0xC0));
                secPanel.Children.Add(secDesc);
            }

            foreach (var field in sec.Fields)
            {
                if (string.IsNullOrWhiteSpace(field.Key)) continue;
                _defaults[field.Key] = field.DefaultValue;

                JsonElement? current = existing.TryGetValue(field.Key, out var val) ? val : field.DefaultValue;
                secPanel.Children.Add(BuildFieldRow(field, current));
                if (_getters.TryGetValue(field.Key, out var get)) _initial[field.Key] = get();
            }

            card.Child = secPanel;
            rootStack.Children.Add(card);
        }

        return new ScrollViewer
        {
            VerticalScrollBarVisibility = ScrollBarVisibility.Auto,
            HorizontalScrollBarVisibility = ScrollBarVisibility.Disabled,
            Background = Brushes.Transparent,
            Content = rootStack
        };
    }

    public async Task<ModConfigSaveResult> SaveAsync()
    {
        if (_context is null)
        {
            return new ModConfigSaveResult(false, "配置上下文尚未初始化。");
        }

        try
        {
            var dict = new Dictionary<string, JsonElement>(_overrides, StringComparer.Ordinal);
            foreach (var (key, get) in _getters)
            {
                var value = get();
                if (!Equals(value, _initial[key])) dict[key] = JsonSerializer.SerializeToElement(value);
            }
            string overrideJson = JsonSerializer.Serialize(dict, PrettyJson);
            var outcome = await Task.Run(() => ModStateService.SaveConfigOverrideAtomic(
                _modDataRoot, _context.ModId, overrideJson, _loadedRevision, _loadedOverrideSha256));

            if (outcome.Status != ConfigSaveStatus.Ok)
            {
                return new ModConfigSaveResult(false, outcome.Error);
            }

            _loadedRevision = outcome.Revision;
            _loadedOverrideSha256 = outcome.OverrideSha256;

            _overrides = dict;
            foreach (var (key, get) in _getters) _initial[key] = get();
            return new ModConfigSaveResult(true, $"已原子保存配置到外置状态目录 (版本 #{outcome.Revision})");
        }
        catch (Exception ex)
        {
            return new ModConfigSaveResult(false, $"保存失败: {ex.Message}");
        }
    }

    private static Dictionary<string, JsonElement> ParseObjectDict(string json)
    {
        var dict = new Dictionary<string, JsonElement>(StringComparer.OrdinalIgnoreCase);
        try
        {
            using var doc = JsonDocument.Parse(string.IsNullOrWhiteSpace(json) ? "{}" : json);
            if (doc.RootElement.ValueKind == JsonValueKind.Object)
            {
                foreach (var prop in doc.RootElement.EnumerateObject())
                {
                    dict[prop.Name] = prop.Value.Clone();
                }
            }
        }
        catch { }
        return dict;
    }

    public void ResetDefaults()
    {
        foreach (var kv in _setters)
        {
            _defaults.TryGetValue(kv.Key, out var def);
            kv.Value(def);
        }
    }

    private UIElement BuildFieldRow(ConfigSchemaFieldDto f, JsonElement? initial)
    {
        var grid = new Grid { Margin = new Thickness(0, 0, 0, 10) };
        grid.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(220) });
        grid.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });

        var label = new TextBlock
        {
            Text = string.IsNullOrWhiteSpace(f.Label) ? f.Key : f.Label,
            FontSize = 13,
            VerticalAlignment = VerticalAlignment.Center,
            ToolTip = string.IsNullOrWhiteSpace(f.Tooltip) ? null : f.Tooltip
        };
        BindThemeBrush(label, TextBlock.ForegroundProperty, "TextPrimaryBrush", Color.FromRgb(0xE2, 0xE8, 0xF0));
        Grid.SetColumn(label, 0);
        grid.Children.Add(label);

        string kind = (f.Type ?? "string").Trim().ToLowerInvariant();
        UIElement editor;

        if (kind == "bool")
        {
            var cb = new CheckBox
            {
                IsChecked = ReadBool(initial, false),
                VerticalAlignment = VerticalAlignment.Center,
                HorizontalAlignment = HorizontalAlignment.Left,
                ToolTip = string.IsNullOrWhiteSpace(f.Tooltip) ? null : f.Tooltip
            };
            if (Application.Current?.TryFindResource("FluentToggleSwitch") is Style toggleStyle)
            {
                cb.Style = toggleStyle;
            }
            _getters[f.Key] = () => cb.IsChecked == true;
            _setters[f.Key] = e => cb.IsChecked = ReadBool(e, false);
            editor = cb;
        }
        else if (kind is "int" or "float")
        {
            bool isInt = kind == "int";
            double min = f.Min ?? 0;
            double max = f.Max ?? 100;
            double step = f.Step ?? (isInt ? 1 : 0.1);
            double initVal = Math.Clamp(ReadDouble(initial, min), min, max);

            var panel = new DockPanel();
            var valueText = new TextBlock
            {
                Width = 84,
                TextAlignment = TextAlignment.Right,
                VerticalAlignment = VerticalAlignment.Center,
                FontFamily = new FontFamily("Cascadia Mono, Consolas"),
                Margin = new Thickness(10, 0, 0, 0)
            };
            BindThemeBrush(valueText, TextBlock.ForegroundProperty, "AccentBrush", Color.FromRgb(0x72, 0xCE, 0xFF));
            DockPanel.SetDock(valueText, Dock.Right);

            var slider = new Slider
            {
                Minimum = min,
                Maximum = max,
                SmallChange = step,
                LargeChange = step * 5,
                TickFrequency = step,
                IsSnapToTickEnabled = true,
                Value = initVal,
                VerticalAlignment = VerticalAlignment.Center
            };

            void UpdateReadout()
            {
                string num = isInt
                    ? ((int)Math.Round(slider.Value)).ToString(CultureInfo.InvariantCulture)
                    : slider.Value.ToString("F2", CultureInfo.InvariantCulture);
                valueText.Text = string.IsNullOrEmpty(f.Unit) ? num : $"{num} {f.Unit}";
            }

            slider.ValueChanged += (_, _) => UpdateReadout();
            UpdateReadout();

            panel.Children.Add(valueText);
            panel.Children.Add(slider);

            _getters[f.Key] = () => isInt ? (object)(int)Math.Round(slider.Value) : Math.Round(slider.Value, 4);
            _setters[f.Key] = e => slider.Value = Math.Clamp(ReadDouble(e, min), min, max);
            editor = panel;
        }
        else if (kind == "enum" && f.Choices is { Count: > 0 })
        {
            var combo = new ComboBox
            {
                ItemsSource = f.Choices,
                SelectedItem = ReadString(initial, f.Choices[0]),
                MinWidth = 180,
                HorizontalAlignment = HorizontalAlignment.Stretch
            };
            if (combo.SelectedIndex < 0) combo.SelectedIndex = 0;
            _getters[f.Key] = () => combo.SelectedItem?.ToString() ?? f.Choices[0];
            _setters[f.Key] = e =>
            {
                string s = ReadString(e, f.Choices[0]);
                combo.SelectedItem = f.Choices.Contains(s) ? s : f.Choices[0];
            };
            editor = combo;
        }
        else
        {
            var tb = new TextBox
            {
                Text = ReadString(initial, ""),
                VerticalAlignment = VerticalAlignment.Center
            };
            if (Application.Current?.TryFindResource("FluentTextBox") is Style tbStyle)
            {
                tb.Style = tbStyle;
            }
            _getters[f.Key] = () => tb.Text;
            _setters[f.Key] = e => tb.Text = ReadString(e, "");
            editor = tb;
        }

        Grid.SetColumn(editor, 1);
        grid.Children.Add(editor);
        return grid;
    }

    private static void BindThemeBrush(FrameworkElement el, DependencyProperty prop, string resourceKey, Color fallback)
    {
        if (Application.Current is not null)
        {
            el.SetResourceReference(prop, resourceKey);
        }
        else
        {
            el.SetValue(prop, new SolidColorBrush(fallback));
        }
    }

    private static bool ReadBool(JsonElement? el, bool fallback)
    {
        if (el is null) return fallback;
        return el.Value.ValueKind switch
        {
            JsonValueKind.True => true,
            JsonValueKind.False => false,
            JsonValueKind.Number => el.Value.TryGetInt32(out int n) && n != 0,
            JsonValueKind.String => bool.TryParse(el.Value.GetString(), out bool b) ? b : fallback,
            _ => fallback
        };
    }

    private static double ReadDouble(JsonElement? el, double fallback)
    {
        if (el is null) return fallback;
        if (el.Value.ValueKind == JsonValueKind.Number && el.Value.TryGetDouble(out double d)) return d;
        if (el.Value.ValueKind == JsonValueKind.String &&
            double.TryParse(el.Value.GetString(), NumberStyles.Float, CultureInfo.InvariantCulture, out double ds))
            return ds;
        return fallback;
    }

    private static string ReadString(JsonElement? el, string fallback)
    {
        if (el is null) return fallback;
        return el.Value.ValueKind == JsonValueKind.String ? (el.Value.GetString() ?? fallback) : el.Value.ToString();
    }
}
