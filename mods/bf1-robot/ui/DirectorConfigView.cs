using System.Collections.ObjectModel;
using System.Globalization;
using System.IO;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Media;
using FrostCompose.ModUI.Contracts;

namespace FrostCompose.Mod.Bf1Robot.UI;

public sealed class DirectorModConfigProvider : IModConfigProvider
{
    private DirectorConfigView? _view;

    public string DisplayTitle => "Battlefield-Director (bf1-robot) — 离线人机配置";

    public FrameworkElement CreateView(ModConfigContext context)
    {
        _view = new DirectorConfigView(context);
        return _view;
    }

    public Task<ModConfigSaveResult> SaveAsync()
    {
        if (_view is null)
        {
            return Task.FromResult(new ModConfigSaveResult(false, "配置视图尚未初始化"));
        }
        return Task.FromResult(_view.SaveAndCompile());
    }

    public void ResetDefaults()
    {
        _view?.ResetToDefaults();
    }
}

public sealed class DirectorConfigView : UserControl
{
    private static readonly SolidColorBrush BgCard = Freeze(Color.FromRgb(0x17, 0x1C, 0x26));
    private static readonly SolidColorBrush BgAlt = Freeze(Color.FromRgb(0x1D, 0x24, 0x31));
    private static readonly SolidColorBrush BgInput = Freeze(Color.FromRgb(0x0E, 0x11, 0x17));
    private static readonly SolidColorBrush BorderSubtle = Freeze(Color.FromRgb(0x28, 0x30, 0x40));
    private static readonly SolidColorBrush AccentFrost = Freeze(Color.FromRgb(0x38, 0xBD, 0xF8));
    private static readonly SolidColorBrush AccentGreen = Freeze(Color.FromRgb(0x4A, 0xDE, 0x80));
    private static readonly SolidColorBrush AccentAmber = Freeze(Color.FromRgb(0xFB, 0xBF, 0x24));
    private static readonly SolidColorBrush TextPrimary = Freeze(Color.FromRgb(0xF1, 0xF5, 0xF9));
    private static readonly SolidColorBrush TextSecondary = Freeze(Color.FromRgb(0x94, 0xA3, 0xB8));
    private static readonly SolidColorBrush TextMuted = Freeze(Color.FromRgb(0x64, 0x74, 0x8B));

    private static SolidColorBrush Freeze(Color c)
    {
        var b = new SolidColorBrush(c);
        b.Freeze();
        return b;
    }

    private readonly ModConfigContext _context;
    private readonly DirectorConfigEngine _engine;
    private DirectorConfigState _state;

    private readonly ComboBox _presetCombo = new() { MinWidth = 220, VerticalAlignment = VerticalAlignment.Center };
    private readonly TextBox _newPresetName = new() { Width = 150, VerticalAlignment = VerticalAlignment.Center, ToolTip = "输入自定义预设名称" };
    private readonly TextBlock _presetStatus = new() { FontSize = 11.5, Foreground = TextSecondary, VerticalAlignment = VerticalAlignment.Center };
    private readonly TextBlock _kitSumBadge = new() { FontSize = 12, FontWeight = FontWeights.SemiBold, Foreground = AccentFrost, VerticalAlignment = VerticalAlignment.Center };
    private readonly TextBlock _weaponCountBadge = new() { FontSize = 12, Foreground = AccentAmber, VerticalAlignment = VerticalAlignment.Center };
    private readonly TextBox _weaponSearchBox = new() { Width = 220, VerticalAlignment = VerticalAlignment.Center };
    private readonly TextBox _rawConfigPreview = new()
    {
        IsReadOnly = true,
        FontFamily = new FontFamily("Consolas"),
        FontSize = 11.5,
        Background = BgInput,
        Foreground = TextSecondary,
        BorderBrush = BorderSubtle,
        Height = 160,
        VerticalScrollBarVisibility = ScrollBarVisibility.Auto,
        HorizontalScrollBarVisibility = ScrollBarVisibility.Auto
    };

    private readonly List<Action> _refreshBindings = [];
    private readonly List<WeaponCatalogItem> _allWeapons = [];
    private readonly ObservableCollection<WeaponCatalogItem> _filteredWeapons = [];

    public DirectorConfigView(ModConfigContext context)
    {
        _context = context;
        _engine = new DirectorConfigEngine(context.ModDirectory, context.GameDirectory);
        _state = _engine.LoadCurrentState();

        var root = new Grid();
        root.RowDefinitions.Add(new RowDefinition { Height = GridLength.Auto });
        root.RowDefinitions.Add(new RowDefinition { Height = new GridLength(1, GridUnitType.Star) });

        var topBar = BuildTopBar();
        Grid.SetRow(topBar, 0);
        root.Children.Add(topBar);

        var tabs = new TabControl
        {
            Background = Brushes.Transparent,
            BorderBrush = BorderSubtle,
            Margin = new Thickness(0, 10, 0, 0)
        };
        tabs.Items.Add(new TabItem { Header = "角色与素养", Content = WrapScroll(BuildRolesTab()) });
        tabs.Items.Add(new TabItem { Header = "可选装备与武器池", Content = BuildEquipmentTab() });
        tabs.Items.Add(new TabItem { Header = "道具与投掷", Content = WrapScroll(BuildGadgetsTab()) });
        tabs.Items.Add(new TabItem { Header = "氛围与自动标记", Content = WrapScroll(BuildAtmosphereTab()) });
        tabs.Items.Add(new TabItem { Header = "支援与载具协同", Content = WrapScroll(BuildSupportTab()) });
        tabs.Items.Add(new TabItem { Header = "脱困与 config.txt", Content = WrapScroll(BuildLocomotionAndConfigTab()) });

        Grid.SetRow(tabs, 1);
        root.Children.Add(tabs);

        Content = root;

        ReloadPresetList();
        ReloadWeaponCatalog();
        RefreshAllControlsFromState();
    }

    public ModConfigSaveResult SaveAndCompile()
    {
        try
        {
            _state.DisabledWeapons.Clear();
            foreach (var w in _allWeapons.Where(w => w.IsDisabled))
            {
                _state.DisabledWeapons.Add(w.Id);
            }
            var (ok, msg) = _engine.SaveAndCompile(_state);
            _rawConfigPreview.Text = _engine.ReadRawConfigTxt();
            return new ModConfigSaveResult(ok, msg);
        }
        catch (Exception ex)
        {
            return new ModConfigSaveResult(false, $"编译/保存失败: {ex.Message}");
        }
    }

    public void ResetToDefaults()
    {
        _state = new DirectorConfigState();
        foreach (var w in _allWeapons) w.IsDisabled = false;
        RefreshAllControlsFromState();
        ApplyWeaponFilter();
    }

    private UIElement BuildTopBar()
    {
        var border = new Border
        {
            Background = BgCard,
            BorderBrush = BorderSubtle,
            BorderThickness = new Thickness(1),
            CornerRadius = new CornerRadius(10),
            Padding = new Thickness(14, 10, 14, 10)
        };

        var stack = new StackPanel();
        var row1 = new WrapPanel { VerticalAlignment = VerticalAlignment.Center };
        row1.Children.Add(MakeLabel("预设配置:"));
        _presetCombo.Margin = new Thickness(0, 0, 8, 0);
        row1.Children.Add(_presetCombo);

        var loadBtn = MakeButton("载入预设", primary: false);
        loadBtn.Margin = new Thickness(0, 0, 14, 0);
        loadBtn.Click += (_, _) =>
        {
            if (_presetCombo.SelectedItem is PresetSummary p)
            {
                _state = _engine.LoadPreset(p);
                foreach (var w in _allWeapons) w.IsDisabled = _state.DisabledWeapons.Contains(w.Id);
                RefreshAllControlsFromState();
                ApplyWeaponFilter();
                _presetStatus.Text = $"已载入预设: {p.Name}（点击底部“保存配置”编译落盘）";
            }
        };
        row1.Children.Add(loadBtn);

        row1.Children.Add(MakeLabel("另存为:"));
        _newPresetName.Margin = new Thickness(0, 0, 6, 0);
        row1.Children.Add(_newPresetName);

        var savePresetBtn = MakeButton("保存预设", primary: false);
        savePresetBtn.Margin = new Thickness(0, 0, 14, 0);
        savePresetBtn.Click += (_, _) =>
        {
            string name = _newPresetName.Text.Trim();
            if (string.IsNullOrEmpty(name))
            {
                _presetStatus.Text = "请先输入自定义预设名称";
                return;
            }
            _state.DisabledWeapons.Clear();
            foreach (var w in _allWeapons.Where(w => w.IsDisabled)) _state.DisabledWeapons.Add(w.Id);
            var saved = _engine.SaveUserPreset(name, _state);
            _newPresetName.Text = "";
            ReloadPresetList(selectId: saved.Id);
            _presetStatus.Text = $"已保存自定义预设: {saved.Name}";
        };
        row1.Children.Add(savePresetBtn);
        row1.Children.Add(_presetStatus);

        stack.Children.Add(row1);

        // Runtime asset status hint (pure modular awareness: never bundles closed-source bf1bot.dll)
        bool hasBotInMod = File.Exists(Path.Combine(_context.ModDirectory, "bf1bot.dll"));
        bool hasBotInGame = !string.IsNullOrEmpty(_context.GameDirectory) &&
                            File.Exists(Path.Combine(_context.GameDirectory, "bf1bot.dll"));
        string botStatus = hasBotInMod
            ? "● 已在模组目录检测到 bf1bot.dll（纯 FC 模组模式就绪）"
            : hasBotInGame
                ? $"● 已在游戏目录检测到 bf1bot.dll（{_context.GameDirectory}）"
                : "▲ 未检测到 bf1bot.dll：请将离线核心 bf1bot.dll 放入 mods/bf1-robot/ 或游戏目录后启用本模组";

        stack.Children.Add(new TextBlock
        {
            Text = botStatus,
            FontSize = 11.5,
            Foreground = (hasBotInMod || hasBotInGame) ? AccentGreen : AccentAmber,
            Margin = new Thickness(0, 6, 0, 0)
        });

        border.Child = stack;
        return border;
    }

    private UIElement BuildRolesTab()
    {
        var panel = new StackPanel { Margin = new Thickness(4, 8, 8, 8) };

        // 1. Kit balance + per-class accuracy
        var kitCard = MakeCard("四大兵种配比与目标命中率", out var kitBody);
        var kitHeaderRow = new StackPanel { Orientation = Orientation.Horizontal, Margin = new Thickness(0, 0, 0, 8) };
        kitHeaderRow.Children.Add(_kitSumBadge);
        kitBody.Children.Add(kitHeaderRow);

        kitBody.Children.Add(BindTweakBool("enable_kit_balance", "启用全队四大兵种动态配平"));
        kitBody.Children.Add(BindTweakInt("kit_assault_pct", "突击兵目标占比", 0, 100, 1, "%", UpdateKitSum));
        kitBody.Children.Add(BindTweakInt("kit_medic_pct", "医疗兵目标占比", 0, 100, 1, "%", UpdateKitSum));
        kitBody.Children.Add(BindTweakInt("kit_support_pct", "支援兵目标占比", 0, 100, 1, "%", UpdateKitSum));
        kitBody.Children.Add(BindTweakInt("kit_scout_pct", "侦察兵目标占比", 0, 100, 1, "%", UpdateKitSum));
        kitBody.Children.Add(BindTweakInt("kit_tolerance_pct", "兵种占比允许浮动容差", 5, 35, 1, "±%"));

        kitBody.Children.Add(MakeDivider());
        kitBody.Children.Add(BindTweakBool("enable_lifecycle_accuracy", "按生命周期动态调节兵种命中率"));
        kitBody.Children.Add(BindTweakInt("acc_assault_pct", "突击兵目标命中率", 5, 85, 1, "%"));
        kitBody.Children.Add(BindTweakInt("acc_medic_pct", "医疗兵目标命中率", 5, 85, 1, "%"));
        kitBody.Children.Add(BindTweakInt("acc_support_pct", "支援兵目标命中率", 5, 85, 1, "%"));
        kitBody.Children.Add(BindTweakInt("acc_scout_pct", "侦察兵目标命中率", 5, 85, 1, "%"));
        panel.Children.Add(kitCard);

        // 2. Squad Vibe & Realism
        var vibeCard = MakeCard("兵力素养分层与战斗拟真（Squad Vibe & Combat Realism）", out var vibeBody);
        vibeBody.Children.Add(BindTweakBool("enable_squad_vibe", "启用老兵 / 常规 / 新兵素养分层与队长阵亡恐慌"));
        vibeBody.Children.Add(BindTweakInt("squad_rookie_pct", "新兵占比", 0, 100, 1, "%"));
        vibeBody.Children.Add(BindTweakInt("squad_veteran_pct", "老兵占比（队长恒为老兵）", 0, 100, 1, "%"));
        vibeBody.Children.Add(BindTweakInt("rookie_acc_factor_pct", "新兵命中系数", 20, 150, 5, "%"));
        vibeBody.Children.Add(BindTweakInt("regular_acc_factor_pct", "常规兵命中系数", 20, 150, 5, "%"));
        vibeBody.Children.Add(BindTweakInt("veteran_acc_factor_pct", "老兵命中系数", 20, 150, 5, "%"));
        vibeBody.Children.Add(BindTweakInt("rookie_panic_duration_s", "新兵恐慌持续时长", 3, 60, 1, "秒"));
        vibeBody.Children.Add(BindTweakInt("rookie_panic_cooldown_s", "新兵恐慌冷却", 0, 180, 5, "秒"));
        vibeBody.Children.Add(BindTweakInt("panic_fire_chance_pct", "恐慌盲射概率", 0, 50, 1, "%"));

        vibeBody.Children.Add(MakeDivider());
        vibeBody.Children.Add(BindTweakBool("enable_combat_realism", "启用战斗拟真总开关（烟雾压制 / 反应延迟 / 转向限位）"));
        vibeBody.Children.Add(BindTweakBool("enable_smoke_accuracy", "烟雾弹削弱 AI 命中率"));
        vibeBody.Children.Add(BindTweakInt("smoke_hold_fire_m", "烟雾停火距离门槛", 1, 10, 1, "m"));
        vibeBody.Children.Add(BindTweakInt("smoke_accuracy_factor_pct", "烟雾命中削弱系数", 20, 300, 10, "%"));
        vibeBody.Children.Add(BindTweakInt("shock_time_min_ms", "接敌反应下限（老兵端）", 100, 2000, 50, "ms"));
        vibeBody.Children.Add(BindTweakInt("shock_time_max_ms", "接敌反应上限（新兵端）", 100, 2500, 50, "ms"));
        vibeBody.Children.Add(BindTweakInt("max_turn_deg_per_tick", "准星单帧最大转向角", 2, 60, 1, "°/tick"));
        panel.Children.Add(vibeCard);

        return panel;
    }

    private UIElement BuildEquipmentTab()
    {
        var grid = new Grid { Margin = new Thickness(4, 8, 4, 4) };
        grid.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1.05, GridUnitType.Star) });
        grid.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(12) });
        grid.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1.15, GridUnitType.Star) });

        // Left: Mortar, Fixed Weapons, Vehicles & Aircraft
        var leftStack = new StackPanel();

        var mortarCard = MakeCard("迫击炮限制（mortar_nerf）", out var mortarBody);
        mortarBody.Children.Add(BindModBool("mortar_nerf", "enabled", "启用迫击炮限制模块"));
        mortarBody.Children.Add(BindModInt("mortar_nerf", "team_limit", "单队迫击炮上限（0=禁用）", 0, 8, 1, "门"));
        mortarBody.Children.Add(BindModBool("mortar_nerf", "disable_auto_refill", "禁止自动补弹（打空后离座）"));
        mortarBody.Children.Add(BindModInt("mortar_nerf", "dismount_cooldown_ticks", "撤离冷却", 120, 3600, 30, "tick"));
        mortarBody.Children.Add(BindModInt("mortar_nerf", "failed_deploy_cooldown_ticks", "架设失败冷却", 150, 3600, 30, "tick"));
        mortarBody.Children.Add(BindModInt("mortar_nerf", "poll_interval_ticks", "状态轮询间隔", 24, 120, 6, "tick"));
        mortarBody.Children.Add(BindModInt("mortar_nerf", "post_shot_ticks", "射后等待", 60, 127, 1, "tick"));
        mortarBody.Children.Add(BindModInt("mortar_nerf", "no_discharge_retry_ticks", "未出弹重试", 60, 127, 1, "tick"));
        leftStack.Children.Add(mortarCard);

        var fixedCard = MakeCard("固定武器与载具 / 战机策略", out var fixedBody);
        fixedBody.Children.Add(BindModBool("fixed_weapons", "enabled", "启用定点武器策略"));
        fixedBody.Children.Add(BindModBool("fixed_weapons", "allow_heavy_mg", "允许操作重机枪"));
        fixedBody.Children.Add(BindModDouble("fixed_weapons", "no_target_approach_m", "无目标靠近距离", 5, 30, 0.5, "m"));
        fixedBody.Children.Add(BindModDouble("fixed_weapons", "standby_hold_m", "待机驻守距离", 8, 35, 0.5, "m"));
        fixedBody.Children.Add(BindModDouble("fixed_weapons", "max_height_diff_m", "最大高度差", 2, 12, 0.5, "m"));
        fixedBody.Children.Add(MakeDivider());
        fixedBody.Children.Add(BindModBool("vehicle_crew", "enabled", "启用载具多乘员编组"));
        fixedBody.Children.Add(BindModInt("vehicle_crew", "max_seat_limit", "单车最大扫描席位", 2, 8, 1, "人"));
        fixedBody.Children.Add(BindModBool("autoboard", "enabled", "启用存活人机自动登车"));
        fixedBody.Children.Add(BindModInt("autoboard", "team_vehicle_cap", "单队载具数量上限", 4, 32, 1, "辆"));
        fixedBody.Children.Add(BindModDouble("autoboard", "max_horizontal_m", "登车水平距离", 2, 15, 0.5, "m"));
        fixedBody.Children.Add(BindModDouble("autoboard", "max_altitude_m", "登车高度差", 1, 10, 0.5, "m"));
        fixedBody.Children.Add(MakeDivider());
        fixedBody.Children.Add(BindModBool("aircraft_anti_aa", "enabled", "战机优先攻击有人防空炮"));
        fixedBody.Children.Add(BindModDouble("aircraft_anti_aa", "aa_acquisition_range_m", "防空炮索敌距离", 400, 2000, 50, "m"));
        fixedBody.Children.Add(BindModDouble("aircraft_anti_aa", "aa_priority_bonus", "防空炮目标评分加成", 0, 1500, 50, ""));
        leftStack.Children.Add(fixedCard);

        var leftScroll = WrapScroll(leftStack);
        Grid.SetColumn(leftScroll, 0);
        grid.Children.Add(leftScroll);

        // Right: Weapon Disable Pool
        var weaponCard = new Border
        {
            Background = BgCard,
            BorderBrush = BorderSubtle,
            BorderThickness = new Thickness(1),
            CornerRadius = new CornerRadius(10),
            Padding = new Thickness(14)
        };
        var dock = new DockPanel();
        var topStack = new StackPanel { Margin = new Thickness(0, 0, 0, 8) };
        topStack.Children.Add(new TextBlock
        {
            Text = "AI 武器禁用池（勾选表示禁止 AI 装备，写入 [weapons] disabled）",
            FontSize = 14,
            FontWeight = FontWeights.SemiBold,
            Foreground = TextPrimary,
            Margin = new Thickness(0, 0, 0, 8)
        });

        var searchRow = new StackPanel { Orientation = Orientation.Horizontal };
        searchRow.Children.Add(MakeLabel("搜索:"));
        _weaponSearchBox.Margin = new Thickness(0, 0, 8, 0);
        _weaponSearchBox.TextChanged += (_, _) => ApplyWeaponFilter();
        searchRow.Children.Add(_weaponSearchBox);

        var clearBtn = MakeButton("清空全部禁用", primary: false);
        clearBtn.Margin = new Thickness(0, 0, 10, 0);
        clearBtn.Click += (_, _) =>
        {
            foreach (var w in _allWeapons) w.IsDisabled = false;
            ApplyWeaponFilter();
        };
        searchRow.Children.Add(clearBtn);
        searchRow.Children.Add(_weaponCountBadge);
        topStack.Children.Add(searchRow);
        DockPanel.SetDock(topStack, Dock.Top);
        dock.Children.Add(topStack);

        var listBox = new ListBox
        {
            ItemsSource = _filteredWeapons,
            Background = BgInput,
            BorderBrush = BorderSubtle,
            BorderThickness = new Thickness(1)
        };
        var tpl = new DataTemplate(typeof(WeaponCatalogItem));
        var rowFactory = new FrameworkElementFactory(typeof(StackPanel));
        rowFactory.SetValue(StackPanel.OrientationProperty, Orientation.Horizontal);
        rowFactory.SetValue(FrameworkElement.MarginProperty, new Thickness(2, 2, 2, 2));

        var cbFactory = new FrameworkElementFactory(typeof(CheckBox));
        cbFactory.SetBinding(CheckBox.IsCheckedProperty, new System.Windows.Data.Binding(nameof(WeaponCatalogItem.IsDisabled))
        {
            Mode = System.Windows.Data.BindingMode.TwoWay,
            UpdateSourceTrigger = System.Windows.Data.UpdateSourceTrigger.PropertyChanged
        });
        cbFactory.AddHandler(CheckBox.ClickEvent, new RoutedEventHandler((_, _) => UpdateWeaponCountBadge()));
        cbFactory.SetValue(FrameworkElement.MarginProperty, new Thickness(0, 0, 8, 0));

        var nameFactory = new FrameworkElementFactory(typeof(TextBlock));
        nameFactory.SetBinding(TextBlock.TextProperty, new System.Windows.Data.Binding(nameof(WeaponCatalogItem.NameCn)));
        nameFactory.SetValue(TextBlock.ForegroundProperty, TextPrimary);
        nameFactory.SetValue(FrameworkElement.WidthProperty, 190.0);

        var catFactory = new FrameworkElementFactory(typeof(TextBlock));
        catFactory.SetBinding(TextBlock.TextProperty, new System.Windows.Data.Binding(nameof(WeaponCatalogItem.Category)));
        catFactory.SetValue(TextBlock.ForegroundProperty, AccentFrost);
        catFactory.SetValue(FrameworkElement.WidthProperty, 130.0);

        var idFactory = new FrameworkElementFactory(typeof(TextBlock));
        idFactory.SetBinding(TextBlock.TextProperty, new System.Windows.Data.Binding(nameof(WeaponCatalogItem.Id)));
        idFactory.SetValue(TextBlock.ForegroundProperty, TextMuted);
        idFactory.SetValue(TextBlock.FontFamilyProperty, new FontFamily("Consolas"));

        rowFactory.AppendChild(cbFactory);
        rowFactory.AppendChild(nameFactory);
        rowFactory.AppendChild(catFactory);
        rowFactory.AppendChild(idFactory);
        tpl.VisualTree = rowFactory;
        listBox.ItemTemplate = tpl;

        dock.Children.Add(listBox);
        weaponCard.Child = dock;
        Grid.SetColumn(weaponCard, 2);
        grid.Children.Add(weaponCard);
        return grid;
    }

    private UIElement BuildGadgetsTab()
    {
        var panel = new StackPanel { Margin = new Thickness(4, 8, 8, 8) };

        var c1 = MakeCard("投掷物决策与情境战术", out var b1);
        b1.Children.Add(BindTweakBool("enable_contextual_throwables", "按战况自动切换烟雾 / 破片 / 毒气（情境化投掷物）"));
        b1.Children.Add(BindTweakBool("enable_at_grenade_priority", "反坦克雷优先载具，抑制破片雷对坦克乱丢"));
        b1.Children.Add(BindModBool("grenades", "enabled", "启用手雷投掷热补丁模块"));
        b1.Children.Add(BindModBool("grenade_tempo", "enabled", "启用 v3.5 进点投掷节奏控制"));
        panel.Children.Add(c1);

        var c2 = MakeCard("投掷距离、判定与冷却", out var b2);
        b2.Children.Add(BindModIntChoices("grenades", "max_distance_m", "最远投掷距离 (m)", [36, 38, 40, 50]));
        b2.Children.Add(BindModStringChoices("grenades", "contact_mode", "接敌判定模式", ["fast", "stock"]));
        b2.Children.Add(BindModInt("grenades", "min_targets", "最少目标数门槛", 1, 4, 1, "人"));
        b2.Children.Add(BindModInt("grenades", "cooldown_ticks", "手雷基础冷却", 10, 120, 2, "tick"));
        b2.Children.Add(BindTweakInt("base_cooldown_pct", "投掷后冷却倍率（100=v3.4.2 原节奏）", 25, 200, 5, "%"));
        b2.Children.Add(BindTweakInt("dense_contact_ms", "集群敌情最小接触延迟", 100, 1500, 20, "ms"));
        panel.Children.Add(c2);

        return panel;
    }

    private UIElement BuildAtmosphereTab()
    {
        var panel = new StackPanel { Margin = new Thickness(4, 8, 8, 8) };

        var c1 = MakeCard("进攻节奏、冲锋波次与战线推进", out var b1);
        b1.Children.Add(BindTweakBool("enable_defender_balance", "启用攻防平衡（维持防守方纵深与进攻方节奏）"));
        b1.Children.Add(BindTweakInt("attacker_aggression_pct", "进攻方进攻欲望", 10, 150, 5, "%"));
        b1.Children.Add(BindTweakBool("enable_charge_waves", "启用阶段性冲锋波次"));
        b1.Children.Add(BindTweakInt("charge_wave_duration_s", "单次冲锋持续时长", 60, 360, 10, "秒"));
        b1.Children.Add(BindTweakInt("charge_wave_cooldown_s", "冲锋波次冷却间隔", 120, 900, 30, "秒"));
        b1.Children.Add(BindTweakBool("enable_ops_frontline_fix", "行动模式受阻进攻走廊释放"));
        b1.Children.Add(BindModBool("frontline_fix", "enabled", "防线防僵持热补丁（frontline_fix）"));
        b1.Children.Add(MakeDivider());
        b1.Children.Add(BindTweakBool("enable_squad_delayed_info", "启用小队内延迟情报共享"));
        b1.Children.Add(BindTweakInt("squad_info_max_delay_ms", "小队情报最大延迟", 1000, 15000, 500, "ms"));
        panel.Children.Add(c1);

        var c2 = MakeCard("战场原生自动标记（bf1bot_spot.ini）", out var b2);
        b2.Children.Add(BindSpotBool("enable_auto_spot", "启用 AI 主动标记（Auto Spot）"));
        b2.Children.Add(BindSpotInt("spot_infantry_range_m", "步兵标记距离", 30, 350, 5, "m"));
        b2.Children.Add(BindSpotInt("spot_vehicle_range_m", "地面载具标记距离", 50, 800, 25, "m"));
        b2.Children.Add(BindSpotInt("spot_aa_range_m", "防空炮标记距离", 50, 1000, 25, "m"));
        b2.Children.Add(BindSpotInt("spot_bot_cooldown_ms", "同一人机标记冷却", 1000, 30000, 500, "ms"));
        b2.Children.Add(BindSpotInt("spot_target_cooldown_ms", "同目标重复标记冷却", 1000, 30000, 500, "ms"));
        panel.Children.Add(c2);

        var c3 = MakeCard("动态分散部署（dynamic_deploy）", out var b3);
        b3.Children.Add(BindModBool("dynamic_deploy", "enabled", "启用动态分散重生（避免 AI 扎堆）"));
        b3.Children.Add(BindModDouble("dynamic_deploy", "near_best_ratio", "候选点评分比例下限", 0.4, 1.0, 0.05, ""));
        b3.Children.Add(BindModDouble("dynamic_deploy", "crowding_weight", "拥挤惩罚权重", 0.5, 5.0, 0.1, ""));
        b3.Children.Add(BindModDouble("dynamic_deploy", "crowding_cap", "拥挤惩罚上限", 10, 100, 5, ""));
        panel.Children.Add(c3);

        return panel;
    }

    private UIElement BuildSupportTab()
    {
        var panel = new StackPanel { Margin = new Thickness(4, 8, 8, 8) };

        var c1 = MakeCard("玩家指令与战场急救", out var b1);
        b1.Children.Add(BindTweakBool("enable_player_commands", "响应游戏内 Commo Rose 快捷指令与聊天指令"));
        b1.Children.Add(BindTweakBool("enable_two_stage_revive", "医疗兵两阶段急救（先封烟后救人）"));
        b1.Children.Add(BindTweakBool("enable_squad_revive_priority", "优先救助本小队倒地队友"));
        panel.Children.Add(c1);

        var c2 = MakeCard("医疗与弹药主动补给（support）", out var b2);
        b2.Children.Add(BindModBool("support", "enabled", "启用主动补给热补丁"));
        b2.Children.Add(BindModDouble("support", "heal_health_threshold", "医疗触发血量阈值", 50, 99, 1, "%"));
        b2.Children.Add(BindModInt("support", "ammo_reserve_threshold", "补弹触发备弹阈值", 10, 100, 5, "%"));
        b2.Children.Add(BindModDouble("support", "search_radius_m", "搜寻队友半径", 6, 25, 0.5, "m"));
        b2.Children.Add(BindModDouble("support", "max_vertical_diff_m", "最大高度差", 1.5, 10, 0.5, "m"));
        b2.Children.Add(BindModInt("support", "cooldown_ticks", "补给冷却", 120, 1200, 30, "tick"));
        b2.Children.Add(BindModBool("support", "remove_heal_score_bias", "移除医疗评分偏置（平衡医疗与弹药）"));
        panel.Children.Add(c2);

        var c3 = MakeCard("载具协同与驾驶接管", out var b3);
        b3.Children.Add(BindTweakBool("enable_passenger_approach", "队友步兵主动靠近并登上慢速友军载具"));
        b3.Children.Add(BindTweakBool("enable_driver_takeover", "驾驶位空出时由乘员自动接管"));
        b3.Children.Add(BindTweakInt("driver_takeover_delay_ms", "驾驶接管宽限等待时间", 1500, 7000, 250, "ms"));
        b3.Children.Add(BindModBool("driver_abandon_cooldown", "enabled", "启用 v3.5-r2 防止无路径进展频繁弃车"));
        panel.Children.Add(c3);

        return panel;
    }

    private UIElement BuildLocomotionAndConfigTab()
    {
        var panel = new StackPanel { Margin = new Thickness(4, 8, 8, 8) };

        var c1 = MakeCard("步兵 / 载具卡死脱困与翻越优化", out var b1);
        b1.Children.Add(BindTweakBool("enable_vehicle_unstuck", "地面载具撞墙卡死时自动倒车转向脱困"));
        b1.Children.Add(BindModBool("stuck_recovery", "enabled", "启用步兵卡死脱困与侧向绕障"));
        b1.Children.Add(BindModDouble("stuck_recovery", "sample_seconds", "卡死采样周期", 0.3, 1.5, 0.05, "秒"));
        b1.Children.Add(BindModDouble("stuck_recovery", "min_progress_m", "最小前进位移", 0.1, 0.6, 0.05, "m"));
        b1.Children.Add(BindModDouble("stuck_recovery", "total_stall_seconds", "判定卡死时长", 0.8, 4.0, 0.1, "秒"));
        b1.Children.Add(BindModInt("stuck_recovery", "obstruction_retry_ticks", "受阻重试间隔", 4, 30, 1, "tick"));
        b1.Children.Add(BindModInt("stuck_recovery", "vault_fail_repath_ticks", "翻越失败重寻路间隔", 4, 45, 1, "tick"));
        b1.Children.Add(BindModBool("stuck_recovery", "prefer_lateral_detour", "优先尝试侧向绕行"));
        b1.Children.Add(MakeDivider());
        b1.Children.Add(BindModBool("vault_optimization", "enabled", "启用翻越障碍阈值优化"));
        b1.Children.Add(BindModDouble("vault_optimization", "low_motion_trigger_seconds", "低速触发低探测线时长", 0.15, 1.2, 0.03, "秒"));
        b1.Children.Add(BindModDouble("vault_optimization", "low_probe_height_m", "低探测线高度", 0.25, 0.65, 0.01, "m"));
        b1.Children.Add(BindModDouble("vault_optimization", "candidate_min_height_m", "最小翻越高度", 0.15, 0.5, 0.01, "m"));
        b1.Children.Add(BindModDouble("vault_optimization", "candidate_max_height_m", "最大翻越高度", 1.8, 3.5, 0.05, "m"));
        b1.Children.Add(BindModInt("vault_optimization", "success_cooldown_ticks", "翻越成功冷却", 15, 90, 3, "tick"));
        b1.Children.Add(BindModInt("vault_optimization", "probe_retry_ticks", "探测重试冷却", 4, 30, 1, "tick"));
        panel.Children.Add(c1);

        var c2 = MakeCard("离线核心 config.txt 快捷项（仅当游戏目录存在 config.txt 时同步更新）", out var b2);
        b2.Children.Add(BindTextGetterSetter("Bot 数量 (Bots，留空保持原值)", () => _state.ConfigTxtBots ?? "", v => _state.ConfigTxtBots = string.IsNullOrWhiteSpace(v) ? null : v.Trim()));
        b2.Children.Add(BindTextGetterSetter("默认模式 (Mode，如 Conquest0 / Breakthrough0)", () => _state.ConfigTxtMode ?? "", v => _state.ConfigTxtMode = string.IsNullOrWhiteSpace(v) ? null : v.Trim()));
        b2.Children.Add(BindTextGetterSetter("行动模式初始兵力 (OpsInitialTickets)", () => _state.ConfigTxtOpsInitialTickets ?? "", v => _state.ConfigTxtOpsInitialTickets = string.IsNullOrWhiteSpace(v) ? null : v.Trim()));
        b2.Children.Add(BindTextGetterSetter("行动模式区域补给 (OpsSectorRefill)", () => _state.ConfigTxtOpsSectorRefill ?? "", v => _state.ConfigTxtOpsSectorRefill = string.IsNullOrWhiteSpace(v) ? null : v.Trim()));
        b2.Children.Add(BindTextGetterSetter("行动模式撤退击杀补给 (OpsRetreatKillRefill)", () => _state.ConfigTxtOpsRetreatKillRefill ?? "", v => _state.ConfigTxtOpsRetreatKillRefill = string.IsNullOrWhiteSpace(v) ? null : v.Trim()));

        var swRow = new WrapPanel { Margin = new Thickness(0, 4, 0, 8) };
        foreach (string key in new[] { "Grenades", "Support", "Vehicles", "Aircraft", "Behemoths" })
        {
            string k = key;
            var cb = new CheckBox
            {
                Content = k,
                IsThreeState = true,
                Margin = new Thickness(0, 0, 16, 4),
                ToolTip = "半选 = 保持 config.txt 原值；勾选 = true；取消 = false"
            };
            cb.Click += (_, _) => _state.ConfigTxtSwitches[k] = cb.IsChecked;
            _refreshBindings.Add(() => cb.IsChecked = _state.ConfigTxtSwitches.GetValueOrDefault(k));
            swRow.Children.Add(cb);
        }
        var bayonetCb = new CheckBox
        {
            Content = "EnableBayonet (AI 刺刀)",
            IsThreeState = true,
            Margin = new Thickness(0, 0, 16, 4)
        };
        bayonetCb.Click += (_, _) => _state.ConfigTxtEnableBayonet = bayonetCb.IsChecked;
        _refreshBindings.Add(() => bayonetCb.IsChecked = _state.ConfigTxtEnableBayonet);
        swRow.Children.Add(bayonetCb);
        b2.Children.Add(swRow);

        b2.Children.Add(new TextBlock
        {
            Text = "当前游戏目录 config.txt 预览：",
            FontSize = 12,
            Foreground = TextMuted,
            Margin = new Thickness(0, 4, 0, 4)
        });
        b2.Children.Add(_rawConfigPreview);
        panel.Children.Add(c2);

        return panel;
    }

    // ---- Binding Helpers ----
    private UIElement BindTweakBool(string key, string label)
        => BindBagBool(() => _state.Tweaks, key, label);

    private UIElement BindSpotBool(string key, string label)
        => BindBagBool(() => _state.Spot, key, label);

    private UIElement BindModBool(string mod, string key, string label)
        => BindBagBool(() => _state.Modules[mod], key, label);

    private UIElement BindBagBool(Func<Dictionary<string, object>> bagFn, string key, string label)
    {
        var cb = new CheckBox
        {
            Content = label,
            Foreground = TextPrimary,
            Margin = new Thickness(0, 0, 0, 8)
        };
        cb.Click += (_, _) => bagFn()[key] = cb.IsChecked == true;
        _refreshBindings.Add(() => cb.IsChecked = _state.GetBool(bagFn(), key, false));
        return cb;
    }

    private UIElement BindTweakInt(string key, string label, int min, int max, int step, string unit, Action? onChanged = null)
        => BindBagSlider(() => _state.Tweaks, key, label, min, max, step, unit, isInt: true, onChanged);

    private UIElement BindSpotInt(string key, string label, int min, int max, int step, string unit)
        => BindBagSlider(() => _state.Spot, key, label, min, max, step, unit, isInt: true, null);

    private UIElement BindModInt(string mod, string key, string label, int min, int max, int step, string unit)
        => BindBagSlider(() => _state.Modules[mod], key, label, min, max, step, unit, isInt: true, null);

    private UIElement BindModDouble(string mod, string key, string label, double min, double max, double step, string unit)
        => BindBagSlider(() => _state.Modules[mod], key, label, min, max, step, unit, isInt: false, null);

    private UIElement BindBagSlider(Func<Dictionary<string, object>> bagFn, string key, string label,
        double min, double max, double step, string unit, bool isInt, Action? onChanged)
    {
        var grid = new Grid { Margin = new Thickness(0, 0, 0, 8) };
        grid.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(240) });
        grid.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
        grid.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(88) });

        var lbl = new TextBlock { Text = label, Foreground = TextSecondary, FontSize = 12.5, VerticalAlignment = VerticalAlignment.Center };
        var valTxt = new TextBlock
        {
            TextAlignment = TextAlignment.Right,
            FontFamily = new FontFamily("Consolas"),
            Foreground = AccentFrost,
            FontSize = 12.5,
            VerticalAlignment = VerticalAlignment.Center
        };
        var slider = new Slider
        {
            Minimum = min,
            Maximum = max,
            SmallChange = step,
            LargeChange = step * 5,
            TickFrequency = step,
            IsSnapToTickEnabled = true,
            VerticalAlignment = VerticalAlignment.Center,
            Margin = new Thickness(8, 0, 8, 0)
        };

        bool suppress = false;
        void UpdateReadout()
        {
            string s = isInt
                ? ((int)Math.Round(slider.Value)).ToString(CultureInfo.InvariantCulture)
                : slider.Value.ToString("F2", CultureInfo.InvariantCulture);
            valTxt.Text = string.IsNullOrEmpty(unit) ? s : $"{s} {unit}";
        }

        slider.ValueChanged += (_, _) =>
        {
            UpdateReadout();
            if (suppress) return;
            bagFn()[key] = isInt ? (int)Math.Round(slider.Value) : Math.Round(slider.Value, 4);
            onChanged?.Invoke();
        };

        _refreshBindings.Add(() =>
        {
            suppress = true;
            double v = _state.GetDouble(bagFn(), key, min);
            slider.Value = Math.Clamp(v, min, max);
            UpdateReadout();
            suppress = false;
        });

        Grid.SetColumn(lbl, 0);
        Grid.SetColumn(slider, 1);
        Grid.SetColumn(valTxt, 2);
        grid.Children.Add(lbl);
        grid.Children.Add(slider);
        grid.Children.Add(valTxt);
        return grid;
    }

    private UIElement BindModIntChoices(string mod, string key, string label, int[] choices)
    {
        var grid = new Grid { Margin = new Thickness(0, 0, 0, 8) };
        grid.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(240) });
        grid.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(180) });
        var lbl = new TextBlock { Text = label, Foreground = TextSecondary, FontSize = 12.5, VerticalAlignment = VerticalAlignment.Center };
        var combo = new ComboBox { ItemsSource = choices };
        combo.SelectionChanged += (_, _) =>
        {
            if (combo.SelectedItem is int v) _state.Modules[mod][key] = v;
        };
        _refreshBindings.Add(() => combo.SelectedItem = _state.GetInt(_state.Modules[mod], key, choices[0]));
        Grid.SetColumn(lbl, 0);
        Grid.SetColumn(combo, 1);
        grid.Children.Add(lbl);
        grid.Children.Add(combo);
        return grid;
    }

    private UIElement BindModStringChoices(string mod, string key, string label, string[] choices)
    {
        var grid = new Grid { Margin = new Thickness(0, 0, 0, 8) };
        grid.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(240) });
        grid.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(180) });
        var lbl = new TextBlock { Text = label, Foreground = TextSecondary, FontSize = 12.5, VerticalAlignment = VerticalAlignment.Center };
        var combo = new ComboBox { ItemsSource = choices };
        combo.SelectionChanged += (_, _) =>
        {
            if (combo.SelectedItem is string v) _state.Modules[mod][key] = v;
        };
        _refreshBindings.Add(() => combo.SelectedItem = _state.GetString(_state.Modules[mod], key, choices[0]));
        Grid.SetColumn(lbl, 0);
        Grid.SetColumn(combo, 1);
        grid.Children.Add(lbl);
        grid.Children.Add(combo);
        return grid;
    }

    private UIElement BindTextGetterSetter(string label, Func<string> getter, Action<string> setter)
    {
        var grid = new Grid { Margin = new Thickness(0, 0, 0, 8) };
        grid.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(280) });
        grid.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(220) });
        var lbl = new TextBlock { Text = label, Foreground = TextSecondary, FontSize = 12.5, VerticalAlignment = VerticalAlignment.Center };
        var tb = new TextBox { VerticalAlignment = VerticalAlignment.Center };
        tb.TextChanged += (_, _) => setter(tb.Text);
        _refreshBindings.Add(() => tb.Text = getter());
        Grid.SetColumn(lbl, 0);
        Grid.SetColumn(tb, 1);
        grid.Children.Add(lbl);
        grid.Children.Add(tb);
        return grid;
    }

    // ---- Helpers ----
    private void RefreshAllControlsFromState()
    {
        foreach (var act in _refreshBindings) act();
        UpdateKitSum();
        UpdateWeaponCountBadge();
        _rawConfigPreview.Text = _engine.ReadRawConfigTxt();
    }

    private void UpdateKitSum()
    {
        int sum = _state.GetInt(_state.Tweaks, "kit_assault_pct", 25)
                + _state.GetInt(_state.Tweaks, "kit_medic_pct", 25)
                + _state.GetInt(_state.Tweaks, "kit_support_pct", 25)
                + _state.GetInt(_state.Tweaks, "kit_scout_pct", 25);
        _kitSumBadge.Text = $"当前四兵种权重总和：{sum}%（推荐总和 = 100%，引擎会按比例归一化）";
        _kitSumBadge.Foreground = sum == 100 ? AccentGreen : AccentAmber;
    }

    private void ReloadPresetList(string? selectId = null)
    {
        var presets = _engine.ListPresets();
        _presetCombo.ItemsSource = presets;
        if (!string.IsNullOrEmpty(selectId))
        {
            _presetCombo.SelectedItem = presets.FirstOrDefault(p => p.Id.Equals(selectId, StringComparison.OrdinalIgnoreCase));
        }
        if (_presetCombo.SelectedIndex < 0 && presets.Count > 0)
        {
            _presetCombo.SelectedItem = presets.FirstOrDefault(p => p.Id == "v34_default") ?? presets[0];
        }
    }

    private void ReloadWeaponCatalog()
    {
        _allWeapons.Clear();
        _allWeapons.AddRange(_engine.LoadWeaponCatalog(_state.DisabledWeapons));
        ApplyWeaponFilter();
    }

    private void ApplyWeaponFilter()
    {
        string q = _weaponSearchBox.Text.Trim();
        _filteredWeapons.Clear();
        foreach (var w in _allWeapons)
        {
            if (string.IsNullOrEmpty(q) ||
                w.NameCn.Contains(q, StringComparison.OrdinalIgnoreCase) ||
                w.Id.Contains(q, StringComparison.OrdinalIgnoreCase) ||
                w.Category.Contains(q, StringComparison.OrdinalIgnoreCase))
            {
                _filteredWeapons.Add(w);
            }
        }
        UpdateWeaponCountBadge();
    }

    private void UpdateWeaponCountBadge()
    {
        int disabled = _allWeapons.Count(w => w.IsDisabled);
        _weaponCountBadge.Text = $"已禁用 {disabled} / {_allWeapons.Count} 件武器";
    }

    private static ScrollViewer WrapScroll(UIElement content) => new()
    {
        VerticalScrollBarVisibility = ScrollBarVisibility.Auto,
        Content = content
    };

    private static Border MakeCard(string title, out StackPanel body)
    {
        body = new StackPanel();
        body.Children.Add(new TextBlock
        {
            Text = title,
            FontSize = 14.5,
            FontWeight = FontWeights.SemiBold,
            Foreground = TextPrimary,
            Margin = new Thickness(0, 0, 0, 10)
        });
        return new Border
        {
            Background = BgCard,
            BorderBrush = BorderSubtle,
            BorderThickness = new Thickness(1),
            CornerRadius = new CornerRadius(10),
            Padding = new Thickness(16),
            Margin = new Thickness(0, 0, 0, 12),
            Child = body
        };
    }

    private static Border MakeDivider() => new()
    {
        Height = 1,
        Background = BorderSubtle,
        Margin = new Thickness(0, 6, 0, 10)
    };

    private static TextBlock MakeLabel(string text) => new()
    {
        Text = text,
        FontSize = 12,
        Foreground = TextSecondary,
        VerticalAlignment = VerticalAlignment.Center,
        Margin = new Thickness(0, 0, 8, 0)
    };

    private static Button MakeButton(string text, bool primary) => new()
    {
        Content = text,
        Background = primary ? new SolidColorBrush(Color.FromRgb(0x25, 0x63, 0xEB)) : BgAlt,
        Foreground = TextPrimary,
        BorderBrush = BorderSubtle,
        Padding = new Thickness(12, 5, 12, 5),
        Cursor = System.Windows.Input.Cursors.Hand
    };
}
