# Frost Compose 模组与插件开发指南

> 本文档面向 **Frost Compose** 模组与 UI 插件开发者，完整覆盖原生 `.fcmod` 包格式、`mod.json` 清单契约、C11 ABI (`fc_sdk.h`)、声明式世界/资产规则（`rules/*.json`）以及 Tier-1 / Tier-2 桌面配置界面开发规范。
> **分章节详细文档与配套源码级 API 已整理至 [`docs/dev/`](./dev/README.md)**（含可直接复制使用的 `fc_sdk.h` 与 `FrostCompose.ModUI.Contracts`）。

---

## 1. 设计原则与核心边界

1. **纯 Frost Compose 原生形态**：所有模组以开放目录 `mods/<mod-id>/` 或标准 Zip 归档 `<mod-id>.fcmod` 分发；**核心框架与模组代码完全解耦**（不依赖 `dinput8.dll` 代理，也不依赖任何第三方模组格式）。
2. **仅通过稳定边界交互**：
   - 原生模组 DLL 仅包含 `runtime/sdk/fc_sdk.h`（纯 C11 头文件，零 C++ STL / 内部引擎头文件耦合）。
   - Tier-2 自定义 WPF 配置界面仅引用 `app/FrostCompose.ModUI.Contracts/FrostCompose.ModUI.Contracts.csproj`。
3. **非破坏性与可逆性**：严禁修改游戏磁盘原始文件。所有 Hook、资源占领与配置变更必须可在 `fc_mod_shutdown()` 时干净卸载/释放。
4. **零外部运行时依赖**：原生 C/C++ 模组 DLL 必须静态链接运行库（`-static-libgcc -static-libstdc++ -Wl,-Bstatic -lstdc++ -lwinpthread` 或 `-mcrtdll=ucrtbase`），导入表禁止出现 `libstdc++-6.dll`、`libgcc_s_*.dll`、`libwinpthread-1.dll` 等 MSYS2 DLL。

---

## 2. `.fcmod` 包目录结构

`.fcmod` 本质上是标准 Zip 压缩包（支持根目录直接放 `mod.json`，或包内包含单层顶层目录），由桌面控制台「安装 `.fcmod`...」按钮解压至 `mods/<id>/`（内建 Zip-Slip 路径越界防护）。

典型目录布局如下：

```text
my-mod.fcmod (或只读的 mods/my-mod/)
├── mod.json                             # 必需：模组清单、宿主适配与冲突契约 (schema_version = 4)
├── defaults/                            # 可选：只读默认配置（永不运行时写入）
│   └── config.json
├── runtime/my_mod.dll                   # 可选（代码模组必需）：x64 C-ABI v4 动态库
├── rules/                               # 可选：声明式世界/资产规则（随清单自动加载）
│   └── world_patches.json
├── assets/                              # 可选：原生资产覆盖载荷
│   └── ...
└── ui/                                  # 可选（Tier-2 自定义界面）：.NET 10 WPF 插件
    ├── FrostCompose.Mod.MyMod.UI.dll
    └── FrostCompose.Mod.MyMod.UI.deps.json
```

> **不可变载荷与外置用户数据**：`mods/<id>/` 全树（包括 `defaults/`）在运行时不可写。用户配置覆盖、日志、缓存与实例工作区统一存储在 `<launcher>/mods-data/<id>/` 下；升级或卸载模组默认保留用户外置数据。大体积外部资产通过 `.fcasset` 独立安装到 `<launcher>/shared_assets/<asset_id>/<sha256>/`。

---

## 3. `mod.json` 清单与冲突契约

所有字段定义对齐 `app/FrostCompose.ModUI.Contracts/ModManifest.cs` 与 `runtime/core/conflict_solver.{hpp,cpp}`。

### 3.1 完整字段说明

| 字段 | 类型 | 必填 | 默认值 | 说明 |
|---|---|---|---|---|
| `schema_version` | `int` | **是** | `1` | 必须为 `4`（详见 [`docs/dev/manifest-v2.md`](./dev/manifest-v2.md)）。 |
| `target_host_build` | `string` | **是** | `""` | 目标游戏构建号（如 `"5161504"`）。 |
| `target_host_profiles` | `string[]` | 原生模组必填 | `null` | 原生模组必须声明兼容的宿主标识（如 `["bf1_no_drm_5161504"]`）。 |
| `runtime_profiles` | `string[]` | 否 | `["standard"]` | 支持的运行形态（`"standard"`、`"server"`）。 |
| `network` | `NetworkManifest` | **是** | `null` | 联机分类与 `sync_config`/`sync_fields` 声明。 |
| `id` | `string` | **是** | — | 模组唯一标识符（禁止路径非法字符如 `..`、`/`、`\` 等），需与 `mods/<id>/` 一致。 |
| `name` | `string` | **是** | — | 控制台展示名称。 |
| `version` | `string` | **是** | `"1.0.0"` | SemVer 版本号（如 `"0.3.5"`、`1.2.0-beta.1`）。 |
| `author` | `string` | 否 | `""` | 作者信息。 |
| `description` | `string` | 否 | `""` | 模组功能与兼容说明。 |
| `runtime_dll` | `string` | 否 | `""` | 原生 DLL 相对路径。纯声明式规则/资产包可留空。 |
| `load_stage` | `string` | 否 | `"runtime"` | 加载阶段：`"early"`（解包后、Frostbite 初始化前）或 `"runtime"`（引擎就绪后）。 |
| `priority` | `int` | 否 | `0` | 优先级权重；数值越小加载越靠前（同级拓扑排序与链式 Hook 顺序依据）。 |
| `enabled_by_default` | `bool` | 否 | `false` | 当 `mods-data/@fc/enabled_mods.json` 尚未初始化时的默认勾选状态。 |
| `rules` | `string[]` | 否 | `null` | 声明式规则 JSON 相对路径列表（如 `["rules/cleanup.json"]`）。 |
| `assets` | `AssetEntry[]` | 否 | `null` | 资产覆盖条目（`path`、`kind: "overlay"`、`target`），自动映射为 `vfs:<target>` 资源占领。 |
| `capabilities` | `Capability[]` | 否 | `null` | 模组语义能力声明，自动映射为 `cap:<name>` 资源占领。 |
| `depends` | `Constraint[]` | 否 | `null` | 硬依赖：`{ "mod": "<id>", "version": ">=1.0.0", "reason": "..." }`，缺失或版本不满足为 Fatal 阻断。 |
| `conflicts` | `Constraint[]` | 否 | `null` | 显式声明互斥模组（无有效豁免时为物理冲突阻断）。 |
| `compatible_with` | `Waiver[]` | 否 | `null` | 单边兼容豁免：`cooperate`（协同共存）或 `yield`（自动退让，自身不加载）。 |
| `load_after` | `string[]` | 否 | `null` | 软加载顺序：当目标模组同时启用时，保证本模组在其之后初始化。 |
| `config_file` | `string` | 否 | `""` | 只读默认配置文件相对路径（如 `"defaults/config.json"`，绝不写入该路径）。 |
| `external_assets` | `ExternalAsset[]` | 否 | `null` | 依赖的独立 `.fcasset` 外部资产声明列表。 |
| `config_schema` | `Section[]` | 否 | `null` | Tier-1 零代码表单配置声明。 |
| `ui_assembly` | `string` | 否 | `""` | Tier-2 自定义 WPF 插件 DLL 相对路径。 |
| `ui_type` | `string` | 否 | `""` | Tier-2 `IModConfigProvider` 实现类的完整类型名（留空则自动扫描导出类型）。 |

### 3.2 四合一资源访问模式（`capabilities[].mode` 与 `FcAccessMode`）

| 模式 (`mod.json` / C ABI) | 语义 | 多模组同时声明时的仲裁结果 |
|---|---|---|
| `observe` / `FC_ACCESS_OBSERVE` | 只读观测（例如遥测、视角读取、日志诊断） | **永不冲突**，可与任意模式共存。 |
| `layer` / `FC_ACCESS_LAYER` | 可叠加分层（例如链式 Hook、UI/装备叠层规则） | `layer + layer` **安全共存**（按优先级排序执行）。 |
| `lease` / `FC_ACCESS_LEASE` | 运行时动态租约（例如自由视角接管焦点栈） | 静态允许共存；运行时后占领者需协调或等待释放。 |
| `replace` / `FC_ACCESS_REPLACE` | 独占替换（例如接管完整离线宿主、独占 inline hook） | 无 `compatible_with` 豁免时产生冲突：若来自纯 `cap:*` 语义声明，桌面端允许用户勾选 **「强制启动」**；若涉及物理 Hook / 资源竞争或 `fc_mod_init_v4()` 失败，则 fail-closed 自动回滚。 |

### 3.3 示例 `mod.json` v4

```json
{
  "schema_version": 4,
  "id": "fc-my-cam",
  "name": "My Camera Tool",
  "version": "1.0.0",
  "author": "Author",
  "description": "使用自由视角租约与只读遥测的示例模组",
  "target_host_build": "5161504",
  "target_host_profiles": ["bf1_no_drm_5161504"],
  "runtime_profiles": ["standard"],
  "runtime_dll": "runtime/fc_mod_my_cam.dll",
  "load_stage": "runtime",
  "priority": 10,
  "enabled_by_default": false,
  "network": {
    "side": "client_only",
    "scope": "client_tool",
    "sync_config": false
  },
  "capabilities": [
    { "name": "bf1.camera", "mode": "lease", "note": "启用自由视角时动态租用相机控制权" },
    { "name": "bf1.world.telemetry", "mode": "observe", "note": "读取本地玩家坐标" }
  ],
  "config_file": "defaults/config.json",
  "config_schema": [
    {
      "id": "general",
      "title": "常规参数",
      "fields": [
        { "key": "hotkey", "label": "切换热键", "type": "enum", "default": "F6", "choices": ["F5", "F6", "F7", "F8"] },
        { "key": "speed", "label": "移动速度", "type": "float", "default": 12.0, "min": 1.0, "max": 100.0, "step": 0.5, "unit": "m/s" }
      ]
    }
  ]
}
```

---

## 4. 原生 C11 SDK (`runtime/sdk/fc_sdk.h` v4)

### 4.1 必须导出的入口函数

原生模组 DLL 需导出两个 C 符号（使用 `FC_MOD_EXPORT` 宏）：

```c
#include "sdk/fc_sdk.h"

FC_MOD_EXPORT FcResult fc_mod_init_v4(const FcHostApi* host);
FC_MOD_EXPORT void fc_mod_shutdown(void);
```

初始化守卫模板（同时校验 ABI 版本与结构体大小）：

```c
if (!host) return FC_ERR_INVALID_ARG;
if (host->abi_version != FC_SDK_ABI_VERSION) return FC_ERR_ABI_MISMATCH;
if (host->struct_size < sizeof(FcHostApi)) {
    return FC_ERR_BUFFER_TOO_SMALL;
}
```

### 4.2 `FcHostApi` 服务表速查

#### 基础与世界/相机原语（ABI v1+）
- `log_info(mod_name, message)`：写入宿主统一日志（`build/logs/fc_runtime.log`）。
- `get_camera_pose(FcCameraPose* out_pose)`：读取当前游戏渲染相机位姿。
- `set_camera_override(const FcCameraPose* pose)` / `clear_camera_override()` / `is_camera_override_active()`：相机覆写与可逆释放。
- `set_input_suppressed(uint32_t suppressed)`：临时抑制玩家游戏输入（例如自由视角激活时）。
- `register_frame_callback(FcFrameCallback fn, void* user_data)` / `unregister_frame_callback(uint64_t callback_id)`：在 `GameRenderer` 引擎线程每帧执行回调。**注意：`get_local_player_pos` 与 `raycast` 必须在引擎帧回调线程内调用。**
- `get_local_player_pos(float out_pos[3])` / `raycast(from, to, flags, FcRayCastHit* out_hit)` / `get_game_window()`。

#### 启动仲裁、中心 Hook 与状态同步（ABI v4，需检查 `host->abi_version == FC_SDK_ABI_VERSION`）
- `claim_resource(mod_id, resource_key, access_mode, priority, out_conflict)`
  在 `fc_mod_init_v4()` 安装 Hook 或加载负载前同步占位（例如 `"cap:bf1.offline_host"`、`"hook:0x..."`）。发生未豁免冲突时返回 `FC_ERR_CONFLICT`，并在 `FcConflictInfo` 中填充 `existing_owner`、`resource_key`、`existing_mode` 与 `detail`。
- `release_resource(mod_id, resource_key)`：释放已占位资源（建议在 `fc_mod_shutdown()` 与错误回滚路径中成对调用）。
- `hook_inline(mod_id, target_va, detour_fn, out_trampoline, expect_bytes, expect_len, access_mode, priority, out_hook_id, out_conflict)`
  由宿主为每次安装分配独立的近址双页跳板，发布后代码页保持 RX，链式调整只修改 RW 页中的指针槽：
  - 支持 `EXPECT` 前导字节校验；
  - `FC_ACCESS_LAYER` 模式下同地址按 `priority` 自动链式调度多个模组，允许非 LIFO 移除入口，模组仍须等待在途调用退出；
  - `FC_ACCESS_REPLACE` 为独占 Hook，冲突时返回 `FC_ERR_CONFLICT`。
- `unhook_inline(uint64_t hook_id)`：安全卸载对应 Hook。
- `is_mod_enabled(const char* mod_id)` / `is_resource_claimed(resource_key, out_owner_buf, cap)`：启动期探测其他模组或资源占用状态（Probe-then-Claim）。
- `set_mod_runtime_state(mod_id, FcModRuntimeState state, reason)`：向宿主汇报五态运行状态（`FC_MOD_STATE_ACTIVE` / `PARTIAL` / `YIELDED` / `CONFLICT_BLOCKED` / `FAILED`），实时同步至桌面端诊断徽章。

### 4.3 `fc_mod_init_v4()` 失败自动回滚

若 `fc_mod_init_v4()` 返回非 `FC_OK`（例如 `FC_ERR_CONFLICT` 或 `FC_ERR_YIELDED`）：
1. 宿主会自动通过 `ResourceRegistry::rollback_mod()` 回收该模组已登记的所有资源与 Hook。发布过原生 Hook 时不再允许调试热卸载，回滚时保留可能在途的代码至进程退出；
2. 模组状态在 `get_mod_diagnostics` 中准确标记为 `ConflictBlocked` / `Yielded` / `Failed`。只有不影响硬依赖的主动退让允许继续加载；其余初始化错误中止激活并逆序回滚。

---

## 5. 声明式规则包（`rules/*.json`）

对于只需清理/替换场景物件或调整武器网格的模组，**无需编写 C/C++ 代码或 DLL**：在 `mod.json` 中声明 `"rules": ["rules/my_rules.json"]` 即可由宿主按拓扑加载顺序自动注入 `WorldComposer` 与 `AssetComposer`。

冲突解决器还会静态抽取 `rules/*.json` 中的规则键（例如 `world:<entity_class>:<match_asset>`、`asset:<kind>:<match>`）参与静态冲突分析；同一目标仅当所有参与模组均为单边 `cooperate` 豁免或声明兼容时才静默放行，否则在桌面端给出语义冲突提示（支持强制启动）。

### 规则 JSON 格式示例

```json
{
  "world_rules": [
    {
      "action": "delete",
      "entity_class": "ClientStaticModelEntity",
      "match_asset": "Props/Sandbag",
      "center": [100.0, 20.0, -50.0],
      "radius": 25.0
    },
    {
      "action": "replace_mesh",
      "entity_class": "*",
      "match_asset": "Fence_Wood",
      "replace_asset": "Fence_Iron",
      "offset": [0.0, 0.5, 0.0]
    }
  ],
  "asset_rules": [
    {
      "kind": "replace_weapon",
      "match": "Hellriegel",
      "view": "both",
      "target": "Lewis",
      "index": -1,
      "allow_cross_type": false
    }
  ]
}
```

支持的 `world_rules[].action`：`delete`、`replace` / `replace_mesh`、`move`、`disable_collision`。
支持的 `asset_rules[].kind`：与 `AssetComposer::parse_rule_kind()` 一致（如 `replace_weapon`、`replace_part`、`hide_part` 等）。

---

## 6. 桌面配置界面开发（Tier-1 与 Tier-2）

### 6.1 Tier-1：零代码 `config_schema`

在 `mod.json` 中填写 `config_file` 与 `config_schema`，桌面控制台即可自动渲染深色主题配置表单、读取默认值，并将修改写回 `mods/<id>/<config_file>`。

`fields[].type` 支持以下 5 种类型（对齐 `SchemaConfigProvider`）：
- `"bool"`：复选框开关
- `"int"`：整数输入/滑块（配合 `min` / `max` / `step` / `unit`）
- `"float"`：浮点数输入/滑块
- `"enum"`：下拉选择框（配合 `"choices": [...]`）
- `"string"`：文本输入框

### 6.2 Tier-2：自定义 WPF UI 插件（`IModConfigProvider`）

当需要联动滑块、武器禁用矩阵、外部预设编译等复杂界面时：

1. 新建 `.NET 10 (net10.0-windows, x64)` 类库项目，启用 `<UseWPF>true</UseWPF>`，仅引用 `app/FrostCompose.ModUI.Contracts/FrostCompose.ModUI.Contracts.csproj`。
2. 实现 `FrostCompose.ModUI.Contracts.IModConfigProvider`：

```csharp
using System.Windows;
using FrostCompose.ModUI.Contracts;

namespace FrostCompose.Mod.MyMod.UI;

public sealed class MyModConfigProvider : IModConfigProvider
{
    public string DisplayTitle => "我的模组 — 配置";

    public FrameworkElement CreateView(ModConfigContext context)
    {
        // 可读取 context.ModDirectory / context.GameDirectory
        // 也可在 context.IsRuntimeConnected() 为 true 时通过 context.SendIpcAsync(...) 与游戏内交互
        return new MyConfigUserControl(context);
    }

    public Task<ModConfigSaveResult> SaveAsync()
        => Task.FromResult(new ModConfigSaveResult(true, "已保存配置"));

    public void ResetDefaults() { /* 恢复默认状态 */ }
}
```

3. 在 `mod.json` 中配置 `"ui_assembly"` 与 `"ui_type"`，并将编译生成的插件 DLL 与 `.deps.json` 一并打入 `.fcmod` 包即可（控制台通过 `ModUiPluginLoadContext` 隔离加载程序集）。

---

## 7. 构建与打包 `.fcmod`（MinGW-w64 UCRT64 + PowerShell 5.1）

最小构建检查清单：
1. **编译原生 DLL**：
   ```powershell
   g++ -std=c++20 -m64 -O2 -DNDEBUG -DUNICODE -D_UNICODE -Wall -Wextra -Werror `
       -shared -I..\..\runtime -I. src\fc_mod_main.cpp `
       -static-libgcc -static-libstdc++ -Wl,-Bstatic -lstdc++ -lwinpthread -Wl,-Bdynamic `
       -o fc_mod_main.dll
   ```
   （纯 C 模组可用 `gcc -O2 -shared -static -static-libgcc -mcrtdll=ucrtbase`。）
2. **校验导出与导入表**：
   - `objdump -p fc_mod_main.dll` 必须包含导出 `fc_mod_init_v4` 与 `fc_mod_shutdown`；
   - 导入表仅允许 Windows 系统 DLL / UCRT，不得包含 `libstdc++`、`libgcc`、`libwinpthread` 或 `msys-*`。
3. **打包 `.fcmod`**：使用 `System.IO.Compression.ZipFile`（PowerShell 5.1 需同时 `Add-Type -AssemblyName System.IO.Compression` 与 `System.IO.Compression.FileSystem`）仅打包运行所需文件（`mod.json`、DLL、配置、`rules/`、`assets/`、`ui/*.dll` & `*.deps.json`），勿将源码 `src/` 或中间构建物 `obj/` 打入分发包。

运行时以 get_mod_data_dir 和 resolve_declared_asset_path 为准。桌面提供者使用 ModConfigContext 传入的目录。参阅[便携数据管理](portable-state.md)。
