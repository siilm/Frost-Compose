using System.Windows;
using System.Windows.Controls;
using System.Windows.Controls.Primitives;
using System.Windows.Input;
using System.Windows.Media;

namespace FrostCompose.App.Services;

/// <summary>
/// Centralized, strict-ancestor-only mouse wheel router for Frost Compose windows.
/// Guarantees:
/// 1. Wheel events NEVER jump across sibling/unrelated scroll regions (no descendant fallback).
/// 2. Closed ComboBoxes never accidentally change selection on page scroll.
/// 3. Virtualized lists (CanContentScroll=True) keep native item-based scrolling instead of pixel jumps.
/// 4. Non-scrollable inner hosts (e.g. single-line TextBox PART_ContentHost) pass scroll cleanly to their real ancestor ScrollViewer.
/// </summary>
public static class WheelScrollRouter
{
    public static void HandlePreviewMouseWheel(MouseWheelEventArgs e)
    {
        if (e.Handled || e.Delta == 0) return;
        HandleOrigin(e.OriginalSource as DependencyObject, e.Delta, () => e.Handled = true);
    }

    public static bool HandleOrigin(DependencyObject? origin, int delta, Action markHandled)
    {
        if (origin is null || delta == 0) return false;

        // 1. Open dropdown / popup: always let WPF native popup scrolling handle it.
        if (FindAncestor<ComboBoxItem>(origin) is not null || FindAncestor<Popup>(origin) is not null)
        {
            return false;
        }

        // 2. Closed ComboBox: never let wheel silently change the selected item;
        //    route upward from the ComboBox's parent to scroll the enclosing page instead.
        var combo = FindAncestor<ComboBox>(origin);
        if (combo is not null && !combo.IsDropDownOpen)
        {
            ScrollViewer? outer = FindScrollableAncestor(GetParent(combo), delta);
            if (outer is not null)
            {
                ScrollByWheelDelta(outer, delta);
            }
            markHandled();
            return true;
        }

        // 3. Walk strictly up the visual/logical ancestor chain of the actual hit element.
        ScrollViewer? nearestSv = FindAncestor<ScrollViewer>(origin);
        if (nearestSv is null)
        {
            // Mouse is not inside any ScrollViewer (e.g., header, toolbar, or gap between columns).
            // Never hijack scroll to an unrelated sibling ScrollViewer.
            return false;
        }

        // 4. If the hit ScrollViewer itself can scroll in this direction:
        if (CanScrollInDirection(nearestSv, delta))
        {
            // Let native scrolling handle virtualized lists (ListBox/DataGrid) and multi-line editors
            // so item-based scrolling (CanContentScroll=True) & smooth trackpads work natively.
            if (nearestSv.CanContentScroll || IsNativeScrollOwner(nearestSv))
            {
                return false;
            }

            ScrollByWheelDelta(nearestSv, delta);
            markHandled();
            return true;
        }

        // 5. The nearest ScrollViewer cannot scroll in this direction (e.g. single-line TextBox
        //    PART_ContentHost, or an inner ScrollViewer already at top/bottom).
        //    Only propagate upward to a REAL enclosing ancestor ScrollViewer (never a sibling).
        ScrollViewer? parentSv = FindScrollableAncestor(GetParent(nearestSv), delta);
        if (parentSv is not null)
        {
            ScrollByWheelDelta(parentSv, delta);
            markHandled();
            return true;
        }

        // Already at the boundary of the outermost ScrollViewer under the cursor: stop cleanly.
        return false;
    }

    internal static void ScrollByWheelDelta(ScrollViewer sv, int delta)
    {
        if (sv.CanContentScroll)
        {
            int lines = Math.Max(1, SystemParameters.WheelScrollLines);
            for (int i = 0; i < lines; i++)
            {
                if (delta > 0) sv.LineUp();
                else sv.LineDown();
            }
            return;
        }

        double step = Math.Max(36, Math.Abs(delta) * 0.45);
        double next = delta > 0
            ? Math.Max(0, sv.VerticalOffset - step)
            : Math.Min(sv.ScrollableHeight, sv.VerticalOffset + step);
        sv.ScrollToVerticalOffset(next);
    }

    private static bool IsNativeScrollOwner(ScrollViewer sv)
    {
        DependencyObject? templatedParent = sv.TemplatedParent;
        return templatedParent is ListBox or ListView or DataGrid or TreeView or TextBoxBase;
    }

    private static DependencyObject? GetParent(DependencyObject? node)
    {
        if (node is null) return null;
        if (node is Visual || node is System.Windows.Media.Media3D.Visual3D)
        {
            DependencyObject? visualParent = VisualTreeHelper.GetParent(node);
            if (visualParent is not null) return visualParent;
        }
        return LogicalTreeHelper.GetParent(node);
    }

    private static T? FindAncestor<T>(DependencyObject? current) where T : DependencyObject
    {
        while (current is not null)
        {
            if (current is T match) return match;
            current = GetParent(current);
        }
        return null;
    }

    private static ScrollViewer? FindScrollableAncestor(DependencyObject? current, int delta)
    {
        while (current is not null)
        {
            if (current is ScrollViewer sv && CanScrollInDirection(sv, delta))
            {
                return sv;
            }
            current = GetParent(current);
        }
        return null;
    }

    private static bool CanScrollInDirection(ScrollViewer sv, int delta)
    {
        if (sv.ScrollableHeight <= 0.5) return false;
        return delta > 0 ? sv.VerticalOffset > 0.5 : sv.VerticalOffset < sv.ScrollableHeight - 0.5;
    }
}
