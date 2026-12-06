# 桌面配置界面插件开发规范（Tier-1 与 Tier-2）

> 配套 C# 契约项目：[`docs/dev/api/dotnet/FrostCompose.ModUI.Contracts/`](./api/dotnet/FrostCompose.ModUI.Contracts/)  
> 框架要求：`.NET 10 (net10.0-windows, x64)` WPF

Frost Compose 为模组提供两档配置界面接入能力，**深色 / 浅色双 Fluent 2 主题** 与 **窗口级滚轮路由** 均由启动器宿主统一承载。

---

## 1. Tier-1：零代码 `config_schema`

适合布尔开关、滑块、枚举与字符串参数，只需在 `mod.json` 中声明 `config_file` 与 `config_schema`，启动器内置的 `SchemaConfigProvider` 会自动完成界面渲染、复位默认及 JSON 读写。

### 支持的字段类型（`ConfigSchemaFieldDto.type`）

| `type` | 渲染控件 | 可用附加属性 |
|---|---|---|
| `"bool"` | 复选框（`CheckBox`） | `default`, `tooltip` |
| `"int"` | 整数输入 / 滑块联动 | `default`, `min`, `max`, `step`, `unit`, `tooltip` |
| `"float"` | 浮点数输入 / 滑块联动 | `default`, `min`, `max`, `step`, `unit`, `tooltip` |
| `"enum"` | 下拉选择框（`ComboBox`） | `default`, `choices` (`string[]`), `tooltip` |
| `"string"` | 文本输入框（`TextBox`） | `default`, `tooltip` |

---

## 2. Tier-2：自定义 WPF 插件（`IModConfigProvider`）

当模组需要自定义布局、多标签页、外部 INI/TXT 编译器、超长列表独立弹窗或通过 IPC 与运行中的游戏实时交互时，使用 Tier-2 插件。

### 2.1 `.csproj` 标准配置（必须禁止私有复制契约库）

```xml
<Project Sdk="Microsoft.NET.Sdk">
  <PropertyGroup>
    <TargetFramework>net10.0-windows</TargetFramework>
    <Nullable>enable</Nullable>
    <ImplicitUsings>enable</ImplicitUsings>
    <UseWPF>true</UseWPF>
    <PlatformTarget>x64</PlatformTarget>
    <Platforms>x64</Platforms>
    <AssemblyName>FrostCompose.Mod.MyMod.UI</AssemblyName>
  </PropertyGroup>

  <ItemGroup>
    <!-- 指向复制到自己仓库的 docs/dev/api/dotnet/FrostCompose.ModUI.Contracts -->
    <ProjectReference Include="..\sdk\FrostCompose.ModUI.Contracts\FrostCompose.ModUI.Contracts.csproj">
      <Private>false</Private>
      <ExcludeAssets>runtime</ExcludeAssets>
    </ProjectReference>
  </ItemGroup>
</Project>
```

> 关键点：`<Private>false</Private>` 与 `<ExcludeAssets>runtime</ExcludeAssets>` 确保插件包中不包含重复的 `FrostCompose.ModUI.Contracts.dll`，避免与宿主 `ModUiPluginLoadContext` 类型身份冲突。

### 2.2 契约接口（`IModConfigProvider` & `ModConfigContext`）

```csharp
public interface IModConfigProvider
{
    string DisplayTitle { get; }
    FrameworkElement CreateView(ModConfigContext context);
    Task<ModConfigSaveResult> SaveAsync();
    void ResetDefaults();
}
```

`ModConfigContext` 提供以下上下文属性与委托：
- `ModId` / `ModName` / `ModDirectory` / `GameDirectory` / `RepoRoot`
- `Func<bool> IsRuntimeConnected`：判断当前游戏运行时 IPC 是否在线
- `Func<string, object?, Task<(bool Ok, string RawJson, string Error)>> SendIpcAsync`：直接向游戏内 `fc_runtime.dll` 发起 JSON-RPC 调用
- `Action<string, string> Log`：写入启动器日志

`SaveAsync()` 返回 `new ModConfigSaveResult(ok, message)`；宿主配置窗口底部按钮为 **「保存并关闭」**，当 `ok == true` 时会自动关闭配置窗；推荐仅在本地数据确有变更时执行磁盘写入（脏标记判断）。

### 2.3 插件热重载与无锁安装生命周期
- 宿主使用 `AssemblyLoadContext(isCollectible: true)` + `LoadFromStream` 从内存加载 `ui/*.dll`，**不会锁定磁盘文件**。
- 当用户在启动器重新安装或升级同一 `.fcmod` 包时，宿主会自动驱逐旧缓存，下次打开配置窗口立即加载新版本 UI DLL。

---

## 3. Fluent 2 深/浅主题适配规范（重要）

启动器支持 **深色 / 浅色 / 跟随系统** 运行时切换。自定义 WPF 控件 **禁止硬编码黑白前景色/背景色作为主样式**，请优先使用 `SetResourceReference` 动态绑定宿主提供的资源键（并保留孤立运行时的 fallback 画刷）：

### 常用宿主画刷资源键
- 表面层：`SurfaceWindowBrush`、`SurfaceCanvasBrush`、`SurfaceCardBrush`、`SurfaceCardHoverBrush`、`SurfaceCardElevatedBrush`、`SurfaceControlBrush`、`SurfaceControlHoverBrush`、`SurfaceControlPressedBrush`、`SurfaceInputBrush`
- 边框与分割线：`StrokeSubtleBrush`、`StrokeStrongBrush`、`StrokeDividerBrush`
- 文本层：`TextPrimaryBrush`、`TextSecondaryBrush`、`TextMutedBrush`
- 强调色与状态色：`AccentBrush`、`AccentHoverBrush`、`AccentPressedBrush`、`AccentTextBrush`、`AccentSubtleBrush`、`AccentBorderBrush`、`SuccessBrush`、`SuccessSubtleBrush`、`WarningBrush`、`WarningSubtleBrush`、`DangerBrush`、`DangerSubtleBrush`
- 列表交互状态：`RowHoverBrush`、`RowSelectedBrush`

### 常用宿主控件样式键（`StyleProperty`）
- 按钮：`PrimaryButton`、`SecondaryButton`、`SubtleButton`、`DangerButton`
- 分段式标签页：`SegmentedTabItem`（搭配同一 `GroupName` 的 `RadioButton`）
- 输入与折叠：`FluentTextBox`、`FluentExpander`
- 隐式样式（自动生效）：`TabControl`、`TabItem`、`ListBox`、`ListBoxItem`、`ComboBox`、`CheckBox`、`Slider`、`ScrollViewer`

```csharp
private static void BindBrush(DependencyObject target, DependencyProperty prop, string resourceKey, Brush fallback)
{
    if (target is FrameworkElement fe)
    {
        if (Application.Current?.TryFindResource(resourceKey) is not null)
            fe.SetResourceReference(prop, resourceKey);
        else
            fe.SetValue(prop, fallback);
    }
    else if (target is FrameworkContentElement fce) // 适用于 Run / Hyperlink 等内联元素
    {
        if (Application.Current?.TryFindResource(resourceKey) is not null)
            fce.SetResourceReference(prop, resourceKey);
        else
            fce.SetValue(prop, fallback);
    }
}
```

### 3.1 `DataTemplate` 与独立弹窗实践
- 若插件内自建 `DataTemplate`（如 `ListBox` 行模板），模板内控件**必须绑定宿主动态键**（如 `{DynamicResource TextPrimaryBrush}` 或后台 `SetResourceReference`），宿主 `ModUiThemeAdapter` 会同时适配逻辑子树与虚拟化列表容器，确保深/浅模式对比度一致。
- 若模组拥有极长列表（例如上百项装备池/地图池），建议拆分为独立模态 `Window`（`Owner = Window.GetWindow(this)`），通过 `Window.Resources` 合并或继承 `Application.Current.Resources`，保持主配置标签页简洁单栏。

---

## 4. 交互与滚轮最佳实践

1. **避免非必要进度条（`Slider`）**：仅范围连续且具备细粒度意义的调节使用 `Slider`，**并在滑块旁配可编辑数值框（支持直接输入数字回车/失焦应用）**；小范围或离散选项优先使用微调框/数字输入或开关。
2. **禁止与宿主抢占/跨区拦截滚轮**：宿主 `WheelScrollRouter` 已采用**严格祖先链路由**，仅滚动鼠标指针下真正包含光标的可滚动容器，并保护未展开的 `ComboBox` 不被滚轮误改选项、虚拟化 `ListBox` 不发生整块跳变；插件内部一般无需自定义 `PreviewMouseWheel` 去越级转发兄弟容器滚动。
