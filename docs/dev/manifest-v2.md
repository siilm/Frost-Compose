# `mod.json` v4 清单、外置状态、独立资产与冲突仲裁规范

> 对应数据模型：[`ModManifest.cs`](./api/dotnet/FrostCompose.ModUI.Contracts/ModManifest.cs) · [`conflict_solver.hpp`](../../runtime/core/conflict_solver.hpp)
> 开发者快速总览见：[mod-authoring-guide.md](../mod-authoring-guide.md) · [`docs/dev/README.md`](./README.md)

---

## 1. 清单字段全表

| 字段 | 类型 | 必填 | 默认值 | 说明 |
|---|---|---|---|---|
| `schema_version` | `int` | **是（必须为 `4`）** | `1` | Frost Compose `0.3.0` 强契约版本；非 `4` 的清单将标记为 `OutdatedMod`（Fatal，不可强启）。 |
| `target_host_build` | `string` | **是** | `""` | 目标 BF1 构建号（如 `"5161504"`）；与当前宿主不匹配时标记为 `IncompatibleHost`（Fatal，不可强启）。 |
| `target_host_profiles` | `string[]` | **原生模组必填** | `null` | 含 `runtime_dll` 的模组必须列明兼容宿主标识（如 `["bf1_no_drm_5161504"]`）；不匹配则 Fatal 阻断。 |
| `startup_settings` | `string[]` | 否 | `[]` | 原生 `both/gameplay_shared` 模组可声明一项 `network_slots=70` 或 `network_slots=256`。进程启动时同时设置 BF1 的 `Game.MaxPlayerCount`、`Network.MaxClientCount`、`Online.DirtySockMaxConnectionCount`，与每局可用人数分开。仅生效模组参与求解，同值合并，异值或与 `--args` 冲突时禁止强启。未声明时保留默认行为。更改需重启进程。 |
| `runtime_profiles` | `string[]` | 否 | `["standard"]` | 声明支持的运行形态（`"standard"`、`"server"`）。求解时**先按当前运行形态过滤再解析硬依赖**，被过滤的模组记为 `ProfileSkipped`。 |
| `network` | `NetworkManifestDto` | **是** | `null` | 必填联机语义声明：`{ "side": "both"\|"client_only"\|"server_only", "scope": "visual_only"\|"gameplay_shared"\|"server_logic"\|"client_tool", "sync_config": false, "sync_fields": [] }`。 |
| `id` | `string` | **是** | `""` | 模组全局唯一 ID（最长 63 字节，合法 token，禁止 `..`、`/`、`\`），需与 `mods/<id>/` 目录名一致。 |
| `name` | `string` | **是** | `""` | 控制台展示名称。 |
| `version` | `string` | **是** | `"1.0.0"` | SemVer 版本号（最长 31 字节，如 `"0.3.0"`、`"1.2.0-beta.1"`）。 |
| `author` | `string` | 否 | `""` | 作者名称。 |
| `description` | `string` | 否 | `""` | 模组简介与兼容说明。 |
| `runtime_dll` | `string` | 否 | `""` | 原生 C-ABI v4 DLL 相对路径（纯规则/资产模组留空）。 |
| `load_stage` | `string` | 否 | `"runtime"` | `"early"`（平台就绪后、引擎主循环前）或 `"runtime"`（`EngineReady` 后，不依赖相机就绪）。 |
| `priority` | `int` | 否 | `0` | 同一拓扑层内的加载顺序权重，**数值越小越早初始化**，同时决定链式 `FC_ACCESS_LAYER` Hook 顺序。 |
| `enabled_by_default` | `bool` | 否 | `false` | 尚未生成 `mods-data/@fc/enabled_mods.json` 时的默认启用状态。 |
| `rules` | `string[]` | 否 | `null` | 声明式规则 JSON 相对路径列表，随拓扑加载顺序自动注册到引擎。 |
| `assets` | `AssetEntryDto[]` | 否 | `null` | 包内原生资产覆写声明，必填正交资产域 `domain`（如 `asset.material.1p`、`ui.locale`、`gameplay.data`），映射为 `vfs:<domain>/<target>`。 |
| `external_assets` | `ExternalAssetDeclarationDto[]` | 否 | `null` | 独立 `.fcasset` 外部资产声明（存放于 `<launcher>/shared_assets/<asset_id>/<sha256>/`）。 |
| `capabilities` | `CapabilityClaimDto[]` | 否 | `null` | 语义能力声明，自动映射为 `cap:<name>` 资源键。 |
| `depends` | `ModConstraintDto[]` | 否 | `null` | 硬依赖清单；`early` 不可依赖 `runtime`；目标未安装/未启用/被运行形态过滤或版本不满足时判定为 **Fatal**。 |
| `conflicts` | `ModConstraintDto[]` | 否 | `null` | 显式声明互斥模组。 |
| `compatible_with` | `CompatWaiverDto[]` | 否 | `null` | 单边兼容豁免（`cooperate` 或 `yield`）。 |
| `load_after` | `string[]` | 否 | `null` | 软加载顺序约束（仅当目标同时活跃时生效）。 |
| `config_file` | `string` | 否 | `""` | 仅用于定位 `mods/<id>/` 下的**只读默认配置文件**（如 `"defaults/config.json"`），**永不写入此路径**。 |
| `config_schema` | `ConfigSchemaSectionDto[]` | 否 | `null` | Tier-1 声明式桌面配置表单（自动读写 `<launcher>/mods-data/<id>/config.json`）。 |
| `ui_assembly` | `string` | 否 | `""` | Tier-2 自定义 WPF 配置界面 DLL 相对路径。 |
| `ui_type` | `string` | 否 | `""` | Tier-2 实现 `IModConfigProvider` 的完整类名；留空则自动扫描导出类型。 |

---

## 2. 不可变载荷、外置状态与指纹规则

- `mods/<id>/` 全树（含 `defaults/`、`mod.json`、`runtime/`、`rules/`、`assets/`、`ui/`）为不可变发行载荷，任何运行期组件与配置界面均禁止写入。
- 用户持久覆盖配置、日志、缓存和实例隔离工作区统一位于 `<launcher>/mods-data/<id>/`：
  - `config.json` + `config.meta.json`（原子替换，带 `revision` 多实例并发修改冲突检测）
  - `logs/`
  - `cache/`
  - `workspaces/<instance_id>/`
- **双指纹分离**：
  - `PackageHash`：仅覆盖 `mods/<id>/` 内的不可变发行载荷（含 `defaults/`、声明的 `config_file` 默认值与 `mod.json` 中的 `external_assets` 声明）。修改用户覆盖配置不会改变 `PackageHash`。
  - 默认配置与用户覆盖各限 4 MiB。对象键按 UTF-8 字节序排列，浮点数按 17 位有效数字、小写指数、非本地化格式输出。保存时比较 revision 与覆盖内容摘要；快照刷新不重算已加载载荷。
  - `GameplayConfigHash`：仅当 `network.sync_config = true` 时，按相同规范合并只读默认值与 `mods-data/<id>/config.json`，提取 `network.sync_fields`（未显式列出时自动剔除个人偏好、日志、路径与运行时人数等非同步字段），对确定性规范化 JSON 计算 SHA-256。
  - `SharedAssetsHash`：汇总 `external_assets[]` 中 `sync_policy = "shared"` 的已验证内容身份摘要。

---

## 3. 子对象结构参考

### 3.1 `ExternalAssetDeclarationDto` (`external_assets[]`)
```json
{
  "asset_id": "nav-mesh-pack",
  "version": "1.0.0",
  "size": 2200000000,
  "sha256": "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef",
  "target_host_build": "5161504",
  "required_scope": "both",
  "sync_policy": "shared",
  "host_only_justification": ""
}
```
- `size` 为 64 位无符号整数（支持 `> 2 GiB` 大文件）。
- `required_scope`：`both` | `server_only` | `client_only` | `optional`。
- `sync_policy`：`shared` | `host_only` | `local_only`。`shared` 仅允许 `required_scope = "both"`，通过校验后才进入有效快照；`optional` 仅可使用 `local_only`。当 `sync_policy = "host_only"` 时，必须同时声明 `required_scope = "server_only"` 且填写非空 `host_only_justification` 说明客机不消费该资产的依据。

### 3.2 `CapabilityClaimDto` (`capabilities[]`)
| `mode` | 访问语义 | 多模组冲突判定规则 |
|---|---|---|
| `"observe"` | 只读观测 | **永不冲突**，与任意模式共存。 |
| `"layer"` | 优先级叠加层 | `layer + layer` 自动共存，按 `priority` 排序调度。 |
| `"lease"` | 运行时动态租约 | 允许多个 `lease` / `observe` 共存，运行时动态协调。 |
| `"replace"` | 全局常驻独占替换 | 未豁免时与其他 `replace` 冲突：仅纯语义冲突允许用户显式 **强制启动**；缺失依赖、旧清单、宿主不兼容、外置资产缺失/篡改或物理 Hook 碰撞一律阻断。 |

---

## 4. 完整 `mod.json` v4 示例

```json
{
  "schema_version": 4,
  "id": "example-tactical-hud",
  "name": "Example Tactical HUD",
  "version": "0.3.0",
  "author": "Author",
  "description": "演示 Frost Compose v4 契约、只读默认值与外置状态",
  "target_host_build": "5161504",
  "target_host_profiles": ["bf1_no_drm_5161504"],
  "runtime_profiles": ["standard"],
  "runtime_dll": "runtime/fc_mod_tactical_hud.dll",
  "load_stage": "runtime",
  "priority": 20,
  "enabled_by_default": false,
  "network": {
    "side": "client_only",
    "scope": "client_tool",
    "sync_config": false
  },
  "capabilities": [
    { "name": "bf1.world.telemetry", "mode": "observe", "note": "只读实体与相机坐标" }
  ],
  "config_file": "defaults/config.json",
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
