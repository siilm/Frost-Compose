# `mod.json` v2 清单与冲突仲裁开发规范

> 对应数据模型：[`ModManifest.cs`](./api/dotnet/FrostCompose.ModUI.Contracts/ModManifest.cs)  
> 开发者快速总览见：[mod-authoring-guide.md](../mod-authoring-guide.md) · [`docs/dev/README.md`](./README.md)

---

## 1. 清单字段全表

| 字段 | 类型 | 必填 | 默认值 | 说明 |
|---|---|---|---|---|
| `schema_version` | `int` | 建议 `2` | `1` | v2 清单契约版本；启用能力/依赖/规则/资产声明时设为 `2`。 |
| `id` | `string` | **是** | `""` | 模组全局唯一 ID（推荐小写 `a-z0-9-_`，严禁 `..`、`/`、`\`），需与 `mods/<id>/` 目录名一致。 |
| `name` | `string` | **是** | `""` | 控制台展示名称。 |
| `version` | `string` | **是** | `"1.0.0"` | SemVer 版本号（如 `"0.1.0"`、`"1.2.0-beta.1"`）。 |
| `author` | `string` | 否 | `""` | 作者名称。 |
| `description` | `string` | 否 | `""` | 模组简介与兼容说明。 |
| `runtime_dll` | `string` | 否 | `""` | 原生 C-ABI DLL 相对路径（纯规则/资产模组留空）。 |
| `load_stage` | `string` | 否 | `"runtime"` | `"early"`（解包后、Frostbite 初始化前加载）或 `"runtime"`（`GameRenderer` 帧钩子就绪后加载）。 |
| `priority` | `int` | 否 | `0` | 同一拓扑层内的加载顺序权重，**数值越小越早初始化**，同时决定链式 `FC_ACCESS_LAYER` Hook 顺序。 |
| `enabled_by_default` | `bool` | 否 | `false` | 尚未生成 `mods/enabled_mods.json` 时的默认启用状态。 |
| `rules` | `string[]` | 否 | `null` | 声明式规则 JSON 相对路径列表，随拓扑加载顺序自动注册到引擎。 |
| `assets` | `AssetEntryDto[]` | 否 | `null` | 原生资产覆写声明，自动映射为 `vfs:<target>` 资源键。 |
| `capabilities` | `CapabilityClaimDto[]` | 否 | `null` | 语义能力声明，自动映射为 `cap:<name>` 资源键。 |
| `depends` | `ModConstraintDto[]` | 否 | `null` | 硬依赖清单；目标未安装/未启用或版本不满足时判定为 **Fatal**。 |
| `conflicts` | `ModConstraintDto[]` | 否 | `null` | 显式声明硬互斥模组。 |
| `compatible_with` | `CompatWaiverDto[]` | 否 | `null` | 单边兼容豁免（`cooperate` 或 `yield`），无需修改对方模组包。 |
| `load_after` | `string[]` | 否 | `null` | 软加载顺序约束（仅当目标同时启用时生效，不构成硬依赖）。 |
| `config_file` | `string` | 否 | `"config.json"` | 配置文件相对路径；升级覆盖 `.fcmod` 时若本地已存在该文件则保留用户配置。 |
| `config_schema` | `ConfigSchemaSectionDto[]` | 否 | `null` | Tier-1 声明式桌面配置表单（详见 [ui-plugins.md](./ui-plugins.md)）。 |
| `ui_assembly` | `string` | 否 | `""` | Tier-2 自定义 WPF 配置界面 DLL 相对路径。 |
| `ui_type` | `string` | 否 | `""` | Tier-2 实现 `IModConfigProvider` 的完整类名；留空则自动扫描导出类型。 |

---

## 2. 子对象结构参考

### 2.1 `CapabilityClaimDto` (`capabilities[]`)
```json
{ "name": "bf1.camera", "mode": "lease", "note": "仅在开启自由镜头时按需租借相机覆写权" }
```
自动转换的资源键为 `cap:<name>`。

| `mode` | 访问语义 | 多模组冲突判定规则 |
|---|---|---|
| `"observe"` | 只读观测（遥测/状态读取） | **永不冲突**，与任意模式共存。 |
| `"layer"` | 优先级叠加层（规则/链式 Hook） | `layer + layer` 自动共存，按 `priority` 排序调度；与 `replace` 冲突除非有豁免。 |
| `"lease"` | 运行时动态租约（按需短暂接管） | 允许多个 `lease` / `observe` 共存，运行时动态争抢或移交。 |
| `"replace"` | 全局常驻独占替换 | 未豁免时与其他 `replace`/`layer`/`lease` 冲突：仅由 `cap:*` / `rule:*` / `vfs:*` 产生的语义 `replace` 冲突在启动器允许用户显式 **强制启动**；物理 Hook / 缺失硬依赖为硬阻断。 |

### 2.2 `ModConstraintDto` (`depends[]` / `conflicts[]`)
```json
{ "mod": "target-mod-id", "version": ">=1.0.0 <2.0.0", "reason": "需要底座 v1.x 提供的能力" }
```
支持 SemVer 版本表达式：`*`、`>=X.Y.Z`、`<=X.Y.Z`、`>X.Y.Z`、`<X.Y.Z`、`=X.Y.Z`、`~X.Y.Z`、`^X.Y.Z` 以及空格分隔的交集条件。

### 2.3 `CompatWaiverDto` (`compatible_with[]`)
```json
{
  "mod": "other-mod-id",
  "version": ">=0.1.0",
  "on": ["cap:bf1.offline_host"],
  "load_after": true,
  "mode": "cooperate",
  "note": "允许对方优先接管并在其之后协同"
}
```
- `on`：声明豁免的资源键列表（支持 `"*"` 通配或精确键如 `"cap:bf1.camera"`）。
- `load_after`：`true` 时自动添加软拓扑边，保证当前模组在目标之后加载。
- `mode`：
  - `"cooperate"`：双方协同共存。
  - `"yield"`：启动前求解阶段主动让位，当前模组状态记为 `Yielded` 并跳过加载其 `runtime_dll`（若存在），不产生报错弹窗。

### 2.4 `AssetEntryDto` (`assets[]`)
```json
{ "path": "assets/ui_override.json", "kind": "overlay", "target": "sparta/zh_cn" }
```
自动映射为 `vfs:<target>` 资源键参与静态冲突分析。

---

## 3. 完整 `mod.json` 示例

```json
{
  "schema_version": 2,
  "id": "example-tactical-hud",
  "name": "Example Tactical HUD",
  "version": "0.1.0",
  "author": "Author",
  "description": "演示纯原生模组声明、规则与 UI 契约",
  "runtime_dll": "fc_mod_tactical_hud.dll",
  "load_stage": "runtime",
  "priority": 20,
  "enabled_by_default": false,
  "rules": ["rules/clean_props.json"],
  "capabilities": [
    { "name": "bf1.world.telemetry", "mode": "observe", "note": "只读实体与相机坐标" }
  ],
  "config_file": "config.json",
  "config_schema": [
    {
      "id": "display",
      "title": "显示参数",
      "fields": [
        { "key": "enabled", "label": "启用增强显示", "type": "bool", "default": true },
        { "key": "range_m", "label": "扫描半径", "type": "int", "default": 150, "min": 20, "max": 500, "step": 10, "unit": "m" }
      ]
    }
  ]
}
```
