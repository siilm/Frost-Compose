using System.Globalization;
using System.IO;
using System.Text.Json;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Media;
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
    private string _configFilePath = "";

    private static readonly JsonSerializerOptions PrettyJson = new() { WriteIndented = true };

    public SchemaConfigProvider(ModManifestDto manifest)
    {
        _manifest = manifest;
    }

    public string DisplayTitle => $"{_manifest.Name} — 参数配置";

    public FrameworkElement CreateView(ModConfigContext context)
    {
        string rel = string.IsNullOrWhiteSpace(_manifest.ConfigFile) ? "config.json" : _manifest.ConfigFile;
        _configFilePath = Path.Combine(context.ModDirectory, rel);

        Dictionary<string, JsonElement> existing = LoadExistingValues(_configFilePath);

        var rootStack = new StackPanel { Margin = new Thickness(4, 2, 10, 8) };
        var sections = _manifest.ConfigSchema ?? [];

        foreach (var sec in sections)
        {
            var card = new Border
            {
                Background = new SolidColorBrush(Color.FromRgb(0x17, 0x1C, 0x26)),
                BorderBrush = new SolidColorBrush(Color.FromRgb(0x28, 0x30, 0x40)),
                BorderThickness = new Thickness(1),
                CornerRadius = new CornerRadius(10),
                Padding = new Thickness(16),
                Margin = new Thickness(0, 0, 0, 12)
            };

            var secPanel = new StackPanel();
            secPanel.Children.Add(new TextBlock
            {
                Text = sec.Title,
                FontSize = 15,
                FontWeight = FontWeights.SemiBold,
                Foreground = new SolidColorBrush(Color.FromRgb(0xF1, 0xF5, 0xF9)),
                Margin = new Thickness(0, 0, 0, string.IsNullOrWhiteSpace(sec.Description) ? 10 : 4)
            });

            if (!string.IsNullOrWhiteSpace(sec.Description))
            {
                secPanel.Children.Add(new TextBlock
                {
                    Text = sec.Description,
                    FontSize = 12,
                    Foreground = new SolidColorBrush(Color.FromRgb(0x94, 0xA3, 0xB8)),
                    TextWrapping = TextWrapping.Wrap,
                    Margin = new Thickness(0, 0, 0, 10)
                });
            }

            foreach (var field in sec.Fields)
            {
                if (string.IsNullOrWhiteSpace(field.Key)) continue;
                _defaults[field.Key] = field.DefaultValue;

                JsonElement? current = existing.TryGetValue(field.Key, out var val) ? val : field.DefaultValue;
                secPanel.Children.Add(BuildFieldRow(field, current));
            }

            card.Child = secPanel;
            rootStack.Children.Add(card);
        }

        return new ScrollViewer
        {
            VerticalScrollBarVisibility = ScrollBarVisibility.Auto,
            Content = rootStack
        };
    }

    public async Task<ModConfigSaveResult> SaveAsync()
    {
        try
        {
            var dict = new Dictionary<string, object?>(StringComparer.Ordinal);
            foreach (var kv in _getters)
            {
                dict[kv.Key] = kv.Value();
            }

            string? dir = Path.GetDirectoryName(_configFilePath);
            if (!string.IsNullOrEmpty(dir)) Directory.CreateDirectory(dir);

            string json = JsonSerializer.Serialize(dict, PrettyJson);
            await File.WriteAllTextAsync(_configFilePath, json);
            return new ModConfigSaveResult(true, $"已保存配置到 {Path.GetFileName(_configFilePath)}");
        }
        catch (Exception ex)
        {
            return new ModConfigSaveResult(false, $"保存失败: {ex.Message}");
        }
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
            Foreground = new SolidColorBrush(Color.FromRgb(0xE2, 0xE8, 0xF0)),
            VerticalAlignment = VerticalAlignment.Center,
            ToolTip = string.IsNullOrWhiteSpace(f.Tooltip) ? null : f.Tooltip
        };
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
                ToolTip = string.IsNullOrWhiteSpace(f.Tooltip) ? null : f.Tooltip
            };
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
                FontFamily = new FontFamily("Consolas"),
                Foreground = new SolidColorBrush(Color.FromRgb(0x38, 0xBD, 0xF8)),
                Margin = new Thickness(10, 0, 0, 0)
            };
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
                MinWidth = 180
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
            _getters[f.Key] = () => tb.Text;
            _setters[f.Key] = e => tb.Text = ReadString(e, "");
            editor = tb;
        }

        Grid.SetColumn(editor, 1);
        grid.Children.Add(editor);
        return grid;
    }

    private static Dictionary<string, JsonElement> LoadExistingValues(string path)
    {
        var map = new Dictionary<string, JsonElement>(StringComparer.OrdinalIgnoreCase);
        if (!File.Exists(path)) return map;
        try
        {
            using var doc = JsonDocument.Parse(File.ReadAllText(path));
            if (doc.RootElement.ValueKind == JsonValueKind.Object)
            {
                foreach (var prop in doc.RootElement.EnumerateObject())
                {
                    map[prop.Name] = prop.Value.Clone();
                }
            }
        }
        catch { /* fall back to defaults */ }
        return map;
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
