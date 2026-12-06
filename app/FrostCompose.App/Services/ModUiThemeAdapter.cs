using System.Collections;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Controls.Primitives;
using System.Windows.Media;

namespace FrostCompose.App.Services;

/// <summary>
/// Generic, mod-agnostic host theme adapter for Tier-2 custom WPF mod UI plugins.
/// Plugins that use legacy hardcoded dark SolidColorBrushes are dynamically bound to Frost Compose's
/// active DynamicResource surface/text/stroke/accent tokens so they adapt seamlessly to Dark, Light,
/// System themes, and user-chosen Accent Colors while preserving vivid semantic buttons.
/// </summary>
public static class ModUiThemeAdapter
{
    private static readonly DependencyProperty IsItemsHookedProperty = DependencyProperty.RegisterAttached(
        "IsItemsHooked",
        typeof(bool),
        typeof(ModUiThemeAdapter),
        new PropertyMetadata(false));

    public static void Adapt(DependencyObject root)
    {
        if (root is null) return;
        var visited = new HashSet<DependencyObject>(ReferenceEqualityComparer.Instance);
        AdaptRecursive(root, visited, insideVividButton: false);
    }

    private static void AdaptVisualSubtree(DependencyObject root)
    {
        if (root is null) return;
        var visited = new HashSet<DependencyObject>(ReferenceEqualityComparer.Instance);
        AdaptVisualRecursive(root, visited, insideVividButton: false);
    }

    private static void AdaptVisualRecursive(DependencyObject node, HashSet<DependencyObject> visited, bool insideVividButton)
    {
        if (!visited.Add(node)) return;
        bool isVividSurface = insideVividButton || HasVividBackground(node);
        if (node is FrameworkElement fe)
        {
            AdaptElementBrushes(fe, isVividSurface);
        }
        int count = VisualTreeHelper.GetChildrenCount(node);
        for (int i = 0; i < count; i++)
        {
            DependencyObject child = VisualTreeHelper.GetChild(node, i);
            if (child is not null)
            {
                AdaptVisualRecursive(child, visited, isVividSurface);
            }
        }
    }

    private static void AdaptRecursive(DependencyObject node, HashSet<DependencyObject> visited, bool insideVividButton)
    {
        if (!visited.Add(node)) return;

        bool isVividSurface = insideVividButton || HasVividBackground(node);

        if (node is FrameworkElement fe)
        {
            AdaptElementBrushes(fe, isVividSurface);
        }

        // Traverse logical children (including non-visual TabItem contents, Expanders, etc.)
        if (node is Panel panel)
        {
            foreach (UIElement child in panel.Children)
            {
                if (child is not null) AdaptRecursive(child, visited, isVividSurface);
            }
        }
        else if (node is Decorator decorator && decorator.Child is not null)
        {
            AdaptRecursive(decorator.Child, visited, isVividSurface);
        }
        else if (node is ContentControl cc)
        {
            if (cc.Content is DependencyObject contentDep)
            {
                AdaptRecursive(contentDep, visited, isVividSurface);
            }
            if (cc is HeaderedContentControl hcc && hcc.Header is DependencyObject headerDep)
            {
                AdaptRecursive(headerDep, visited, isVividSurface);
            }
        }
        else if (node is ItemsControl ic)
        {
            AttachItemsControlVisualAdaptation(ic);
            foreach (object? item in ic.Items)
            {
                if (item is DependencyObject itemDep)
                {
                    AdaptRecursive(itemDep, visited, isVividSurface);
                }
            }
            if (ic is Visual)
            {
                AdaptVisualSubtree(ic);
            }
        }
        else if (node is ContentPresenter cp && cp.Content is DependencyObject cpDep)
        {
            AdaptRecursive(cpDep, visited, isVividSurface);
        }
        else
        {
            IEnumerable children = LogicalTreeHelper.GetChildren(node);
            foreach (object? child in children)
            {
                if (child is DependencyObject dep)
                {
                    AdaptRecursive(dep, visited, isVividSurface);
                }
            }
        }
    }

    private static void AttachItemsControlVisualAdaptation(ItemsControl ic)
    {
        if ((bool)ic.GetValue(IsItemsHookedProperty)) return;
        ic.SetValue(IsItemsHookedProperty, true);

        ic.ItemContainerGenerator.StatusChanged += (_, _) =>
        {
            if (ic.ItemContainerGenerator.Status == GeneratorStatus.ContainersGenerated)
            {
                ic.Dispatcher.BeginInvoke(() => AdaptVisualSubtree(ic));
            }
        };
        ic.AddHandler(ScrollViewer.ScrollChangedEvent, new ScrollChangedEventHandler((_, _) =>
        {
            AdaptVisualSubtree(ic);
        }));
    }

    private static void AdaptElementBrushes(FrameworkElement fe, bool isVividSurface)
    {
        if (fe is Border border)
        {
            if (!isVividSurface)
            {
                TryRemapBackground(border, Border.BackgroundProperty);
            }
            TryRemapBorderBrush(border, Border.BorderBrushProperty);
            return;
        }

        if (fe is Panel panel)
        {
            if (!isVividSurface)
            {
                TryRemapBackground(panel, Panel.BackgroundProperty);
            }
            return;
        }

        if (fe is TextBlock tb)
        {
            if (!isVividSurface)
            {
                TryRemapForeground(tb, TextBlock.ForegroundProperty);
            }
            return;
        }

        if (fe is Control ctrl)
        {
            if (!isVividSurface)
            {
                TryRemapBackground(ctrl, Control.BackgroundProperty);
                TryRemapForeground(ctrl, Control.ForegroundProperty);
            }
            TryRemapBorderBrush(ctrl, Control.BorderBrushProperty);
        }
    }

    private static bool HasVividBackground(DependencyObject node)
    {
        Brush? bg = node switch
        {
            Border b => b.ReadLocalValue(Border.BackgroundProperty) as Brush,
            Control c => c.ReadLocalValue(Control.BackgroundProperty) as Brush,
            Panel p => p.ReadLocalValue(Panel.BackgroundProperty) as Brush,
            _ => null
        };
        if (bg is not SolidColorBrush scb || scb.Color.A < 140) return false;
        GetHsl(scb.Color, out _, out double s, out double l);
        return s >= 0.45 && l is >= 0.22 and <= 0.78;
    }

    private static void TryRemapBackground(FrameworkElement fe, DependencyProperty prop)
    {
        if (fe.ReadLocalValue(prop) is not SolidColorBrush scb) return;
        Color c = scb.Color;
        if (c.A < 180) return;

        GetHsl(c, out _, out double s, out double l);
        if (s >= 0.45) return; // keep vivid semantic colors untouched

        if (l < 0.10)
        {
            fe.SetResourceReference(prop, "SurfaceInputBrush");
        }
        else if (l < 0.16)
        {
            fe.SetResourceReference(prop, "SurfaceCardBrush");
        }
        else if (l < 0.26)
        {
            fe.SetResourceReference(prop, "SurfaceControlBrush");
        }
    }

    private static void TryRemapBorderBrush(FrameworkElement fe, DependencyProperty prop)
    {
        if (fe.ReadLocalValue(prop) is not SolidColorBrush scb) return;
        Color c = scb.Color;
        if (c.A < 150) return;

        GetHsl(c, out _, out double s, out double l);
        if (s < 0.45 && l < 0.38)
        {
            fe.SetResourceReference(prop, "StrokeSubtleBrush");
        }
    }

    private static void TryRemapForeground(FrameworkElement fe, DependencyProperty prop)
    {
        if (fe.ReadLocalValue(prop) is not SolidColorBrush scb) return;
        Color c = scb.Color;
        if (c.A < 180) return;

        GetHsl(c, out double hDeg, out double s, out double l);

        // Near-white / light-gray text hardcoded for dark backgrounds
        if (s < 0.30)
        {
            if (l >= 0.76)
            {
                fe.SetResourceReference(prop, "TextPrimaryBrush");
            }
            else if (l >= 0.46)
            {
                fe.SetResourceReference(prop, "TextSecondaryBrush");
            }
            return;
        }

        // Bright cyan / sky-blue accent headers hardcoded for dark mode
        if (hDeg is >= 180 and <= 230 && l >= 0.50)
        {
            fe.SetResourceReference(prop, "AccentBrush");
            return;
        }

        // Pastel semantic green / amber / red text hardcoded for dark mode
        if (hDeg is >= 110 and <= 165 && l >= 0.52)
        {
            fe.SetResourceReference(prop, "SuccessBrush");
        }
        else if (hDeg is >= 32 and <= 58 && l >= 0.50)
        {
            fe.SetResourceReference(prop, "WarningBrush");
        }
        else if ((hDeg >= 340 || hDeg <= 15) && l >= 0.58)
        {
            fe.SetResourceReference(prop, "DangerBrush");
        }
    }

    private static void GetHsl(Color c, out double hDeg, out double s, out double l)
    {
        double r = c.R / 255.0;
        double g = c.G / 255.0;
        double b = c.B / 255.0;
        double max = Math.Max(r, Math.Max(g, b));
        double min = Math.Min(r, Math.Min(g, b));
        l = (max + min) / 2.0;

        if (Math.Abs(max - min) < 1e-6)
        {
            hDeg = 0;
            s = 0;
            return;
        }

        double d = max - min;
        s = l > 0.5 ? d / (2.0 - max - min) : d / (max + min);
        double h;
        if (Math.Abs(max - r) < 1e-6) h = ((g - b) / d) + (g < b ? 6 : 0);
        else if (Math.Abs(max - g) < 1e-6) h = ((b - r) / d) + 2;
        else h = ((r - g) / d) + 4;
        hDeg = (h / 6.0) * 360.0;
    }
}
