# Frost Compose — 统一 Mod 形态与冲突检测架构契约

> **状态**：已确认架构契约（施工前基准规范）  
> **适用范围**：`app/`（.NET 10 WPF 控制台 & `ModUI.Contracts`）、`launcher/`、`runtime/core/`、`runtime/sdk/fc_sdk.h` 及所有外部 Mod 包（`mods/`，核心仓库 `.gitignore` 隔离）。  
> **核心目标**：
> 1. 统一代码型、声明式规则型、原生资产覆写型与混合型 Mod 的纯 Frost Compose 原生包形态（目录 / `.fcmod`）；
> 2. 避免粗粒度“独占标签”造成的误判（不扼杀模组多样性，尊重显式兼容适配）；
> 3. **已知冲突启动前暴露，未知/未声明冲突最晚在游戏启动初始化阶段确定性捕获**；
> 4. 严格区分物理级硬冲突（强制拦截回滚）与语义级独占冲突（清晰提示，**允许用户自行选择强制启动**）。

---

## 1. 统一 Mod 包形态（Directory / `.fcmod`）

### 1.1 纯 Frost Compose 原生包设计（不兼容 `.fbmod`）
- Frost Compose **明确不兼容 Frosty `.fbmod`**，避免引入第三方工具链的私有二进制差量格式、版本碎片化与 `ModData`/`.cas` 重打包包袱；未来如有跨格式迁移需求，仅通过外部离线转换脚本转为原生 `.fcmod`。
- Frost Compose 唯一标准包形态为：**开放目录（`mods/<mod-id>/`）** 与同构标准 Zip 归档（**`.fcmod`**，根目录即 `mod.json`），WPF 控制台内置原生 `.fcmod` 安装器（纯 .NET 标准库 `ZipFile`，自动防路径穿越并校验 `mod.json`）。

### 1.2 标准目录布局与 4 类可组合载荷
任何 Frost Compose Mod 均可自由包含以下 1~4 类载荷，由根目录唯一的 `mod.json` 统管：

```text
mods/<mod-id>/  (打包为标准 Zip 即 <mod-id>.fcmod)
├── mod.json              # [必需] 唯一自描述清单（元数据、依赖/冲突/兼容豁免、能力声明、载荷索引、Tier-1 Schema）
├── config.json           # [可选] 用户持久化配置（Tier-1 Schema 或自定义配置）
├── runtime/ (或 *.dll)   # [载荷 1: Code]   C-ABI 原生插件 DLL（仅依赖 runtime/sdk/fc_sdk.h）
├── rules/                # [载荷 2: Rules]  零代码声明式规则 JSON（自动装载到 WorldComposer / AssetComposer）
├── assets/               # [载荷 3: Assets] Frost Compose 原生静态/VFS 覆写资源（如本地化 JSON、字体、原生覆盖资产）
└── ui/                   # [载荷 4: UI]     可选 Tier-2 .NET 10 WPF 配置面板 DLL（实现 IModConfigProvider）
```

> **仓库解耦铁律**：核心框架仓库绝不提交具体 `mods/`；核心解决方案、构建脚本与单测必须在不依赖任何本地 `mods/` 目录的前提下完整编译并通过。

---

## 2. `mod.json` v2 契约规范（向下兼容 v1）

所有新增字段均可选；既有 v1 `mod.json` 无需修改即可正常解析。

### 2.1 字段定义

| 字段 | 类型 | 必填 | 说明 |
| :--- | :--- | :--- | :--- |
| `schema_version` | `int` | 否（默认 `1`） | 清单契约版本；使用新冲突/载荷字段时推荐置为 `2`。 |
| `id` | `string` | 是 | 全局唯一小写 ID（`a-z0-9-_`）。 |
| `name` / `version` / `author` / `description` | `string` | `name`/`version` 必填 | 基础展示信息，`version` 遵循 SemVer（`MAJOR.MINOR.PATCH`）。 |
| `load_stage` | `string` | 否（默认 `"runtime"`） | `"early"`（宿主解包后、引擎就绪前）或 `"runtime"`（`GameRenderer` 就绪后）。 |
| `priority` | `int` | 否（默认 `0`） | 同拓扑层内的加载与链式调度优先级，**数值越小越早执行**。 |
| `enabled_by_default` | `bool` | 否（默认 `false`） | 首次无 `enabled_mods.json` 时的默认启用状态。 |
| `runtime_dll` | `string` | 否 | Code 载荷相对路径（纯 Rules/Assets Mod 可留空）。 |
| `rules` | `string[]` | 否 | Rules 载荷相对路径列表（如 `["rules/world.json", "rules/assets.json"]`）。 |
| `assets` | `AssetEntry[]` | 否 | Assets 原生覆写载荷声明：`{ "path": "assets/...", "kind": "overlay", "target": "sparta/zh_cn" }`（自动生成 `vfs:<target>` 冲突键）。 |
| `capabilities` | `CapabilityClaim[]` | 否 | 语义能力声明：`{ "name": "bf1.xxx", "mode": "observe" \| "layer" \| "lease" \| "replace", "note": "..." }`。 |
| `depends` | `ModConstraint[]` | 否 | 硬依赖：`{ "mod": "<id>", "version": ">=1.0.0", "reason": "..." }`；缺失或不满足即判定为 **Fatal**。 |
| `conflicts` | `ModConstraint[]` | 否 | 显式已知硬冲突：`{ "mod": "<id>", "version": "*", "reason": "..." }`（除非被更高优先级的兼容补丁豁免）。 |
| `compatible_with` | `CompatWaiver[]` | 否 | **单边兼容豁免**（无需修改对方 Mod）：`{ "mod": "<id>", "version": ">=1.0.0 <2.0.0", "on": ["cap:bf1.offline_host"], "load_after": true, "mode": "cooperate" \| "yield", "note": "..." }`。 |
| `load_after` | `string[]` | 否 | 软排序约束：若目标 Mod 同时启用，则本 Mod 在其之后加载（不强制依赖对方存在）。 |
| `config_file` / `config_schema` / `ui_assembly` / `ui_type` | 沿用 v1 | 否 | Tier-1 Schema 与 Tier-2 WPF 自定义 UI 配置契约。 |

### 2.2 典型场景示例

#### 示例 A：可和平共存的相机类 Mod（`freecam` + `camrecord`）
```json
// freecam/mod.json（节选）
{
  "schema_version": 2,
  "id": "example-freecam",
  "version": "1.0.0",
  "capabilities": [
    { "name": "bf1.camera", "mode": "lease", "note": "热键激活时按需租借相机矩阵" },
    { "name": "bf1.input", "mode": "lease", "note": "自由镜头开启时临时抑制角色输入" }
  ]
}
```
```json
// camrecord/mod.json（节选）
{
  "schema_version": 2,
  "id": "example-camrecord",
  "version": "1.0.0",
  "capabilities": [
    { "name": "bf1.camera", "mode": "observe", "note": "录制模式只读相机姿态" },
    { "name": "bf1.camera", "mode": "lease", "note": "回放模式按需租借相机矩阵" }
  ]
}
```
> **求解结果**：`observe` 与 `lease` 均非 `replace`，零冲突、无误判，双方共同处于 `Active`。

#### 示例 B：显式单边兼容 / 退让（无需框架硬编码任何 Mod ID）
```json
// 离线基础底座（节选）
{
  "schema_version": 2,
  "id": "fcbase_offline-basic",
  "version": "1.0.0",
  "capabilities": [
    { "name": "bf1.offline_host", "mode": "replace" },
    { "name": "bf1.sparta.bridge", "mode": "layer" }
  ],
  "compatible_with": [
    {
      "mod": "bf1-robot",
      "version": ">=1.0.0",
      "on": ["cap:bf1.offline_host"],
      "mode": "yield",
      "note": "检测到 bf1-robot 时由其接管完整离线宿主与机器人对战"
    }
  ]
}
```
> **求解结果**：
> - 当 `bf1-robot` 未启用时，`fcbase_offline-basic` 正常 `Active`；
> - 当 `bf1-robot` 同时启用时，求解器命中 `compatible_with (mode: "yield")`，直接裁决 `fcbase_offline-basic` 为 **`Yielded`**（启动前 UI 明确展示「已退让给 bf1-robot」，`fc_runtime` 直接跳过加载其 DLL，彻底消灭“两者都显示已加载”的暧昧状态）；
> - 若未来新装一个未声明兼容的 `third-party-offline-host` 也声明了 `bf1.offline_host (replace)`，求解器在启动前立刻发现语义独占冲突并高亮提示，同时允许用户自行决定是否强制启动。

---

## 3. 四合一 `ResourceClaim` 统一冲突模型

无论冲突来源于**语义能力、声明式规则、原生覆盖资产，还是原生代码 Hook**，框架内部全部降维为同一种原语：

```text
ResourceClaim = (ResourceKey, AccessMode, OwnerModId, Priority, CompatibleWith[])
```

### 3.1 `ResourceKey` 统一命名空间

| 前缀 | 来源 | 生成方式 | 示例 |
| :--- | :--- | :--- | :--- |
| `cap:` | `mod.json` 的 `capabilities` | 作者声明 | `cap:bf1.offline_host`, `cap:bf1.camera`, `cap:bf1.sparta.locale` |
| `rule:` | `rules/*.json`（World/Asset 规则） | **框架自动解析提取**（作者零手工标注） | `rule:asset:weapon:m1911:both`, `rule:world:clientstaticmodelentity:wallplanks_01` |
| `vfs:` | `assets/`（原生覆盖载荷） | **框架自动扫描清单提取** | `vfs:sparta/zh_cn`, `vfs:ui/fonts/cjk` |
| `hook:` | `fc_sdk.h` v2 `hook_inline` / `claim_resource` | **启动期同步注册** | `hook:bf1.exe+0x89c5ba0`, `hook:sparta:localestate` |

### 3.2 内置标准能力命名空间（推荐字典）

| 标准能力名 | 典型推荐模式 | 说明 |
| :--- | :--- | :--- |
| `bf1.bootstrap.relaunch` | `replace` | 模组在早期启动阶段自行重拉子进程并接管 Origin/LSX 引导（框架自动让出内置 LSX 引导与瞬态父进程 IPC） |
| `bf1.offline_host` | `replace` | 离线建房、LSX/Origin 引导、局域网/本地开房主控栈 |
| `bf1.sparta.locale` | `replace` / `layer` | Sparta 前端语言环境与字体覆写 |
| `bf1.sparta.server_browser` | `replace` / `layer` | Sparta 服务器浏览器目录与过滤器接管 |
| `bf1.sparta.bridge` | `layer` | `JSEvaluateScript` / JSC 桥接脚本注入（天然可链式共存） |
| `bf1.camera` | `observe` / `lease` / `layer` | 相机姿态读取、后处理叠加或按需接管 |
| `bf1.input` | `observe` / `lease` | 键鼠输入监听或按需抑制 |
| `bf1.unlocks` | `layer` / `replace` | 武器/装备/配件全解锁逻辑 |
| `bf1.world.rules` | `layer` | 地图组件删除与替换（具体冲突下沉至 `rule:world:*` 键） |
| `bf1.assets.rules` | `layer` | 模型引用重定向（具体冲突下沉至 `rule:asset:*` 键） |

### 3.3 访问模式与碰撞矩阵

| Mod A \ Mod B | `observe` | `layer` / `lease` | `replace`（或 Hook `EXCLUSIVE`） |
| :--- | :---: | :---: | :---: |
| **`observe`** | 无冲突 | 无冲突 | 无冲突 |
| **`layer` / `lease`** | 无冲突 | 共存（按 `priority` 排序，Info 提示） | 视资源类型提示 Warning（不强拦） |
| **`replace` / `EXCLUSIVE`** | 无冲突 | 视资源类型提示 Warning（不强拦） | **冲突**（除非命中 `compatible_with` 豁免） |

### 3.4 消解与拓扑排序规则（SSOT）
1. **单边豁免生效条件**：对任意碰撞对 `(A, B)` 位于 `ResourceKey = K`，只要 A 或 B 任一方的 `compatible_with` 匹配对方 `id`、对方的 `version` 满足约束范围、且 `on` 包含 `K`（或通配 `"*"`）：
   - `mode == "yield"`：声明方（或被指定退让方）对整个 Mod（若其核心 `replace` 能力全部退让）置为 `Yielded`，不再参与后续碰撞与加载；
   - `mode == "cooperate"`：碰撞消解为 `Cooperating`，若设置 `load_after: true` 则向拓扑图加入有向边 `target -> self`。
2. **拓扑排序**：综合 `depends`、`load_after`、`compatible_with.load_after` 构建有向图，使用 Kahn 算法 + `(priority, id)` 最小堆确定唯一加载顺序；若检测到**循环依赖**，标记相关节点为 `Failed`（Fatal）。
3. **单一事实来源（SSOT）**：C#（WPF）与 C++（`runtime/core/`）实现完全一致的求解逻辑，并在 `tests/` 下维护**同一套 JSON 测试向量**同时驱动 C# 与 C++ 单元测试。

---

## 4. 统一 5 态生命周期与冲突裁决策略

### 4.1 统一状态机（取代二元 `IsLoaded`）

| 状态 | 含义 | 启动前是否可见 | 启动后是否可见 |
| :--- | :--- | :---: | :---: |
| **`Active`** | 正常启用并加载完成，所有声明能力生效 | 是（待启动） | 是 |
| **`Partial`** | 兼容模式运行：通过 Probe-then-Claim 仅启用了非冲突子功能 | 若静态可推导 | 是（附原因说明） |
| **`Yielded`** | 命中 `compatible_with(mode="yield")`，**运行时直接跳过加载其 DLL** | 是 | 是 |
| **`ConflictBlocked`** | 触发物理硬冲突或硬依赖缺失，已被框架拦截并回滚 | 是（硬依赖/显式冲突） | 是（运行时物理冲突） |
| **`Failed`** | 循环依赖、清单损坏、DLL 加载失败或 `fc_mod_init` 返回错误 | 是（清单/循环依赖） | 是 |

### 4.2 强制拦截 vs. 允许用户强制启动（已确认策略）

| 冲突类别 | 典型场景 | 策略 |
| :--- | :--- | :--- |
| **语义独占冲突（Semantic Conflict）** | 两个 Mod 在 `mod.json` 声明同一 `cap:* (replace)`、`rule:*` 或 `vfs:*` 冲突且无 `compatible_with` 豁免 | **启动前显著高亮警告，默认展示冲突双方与一键处理建议，但始终允许用户勾选「忽略独占冲突并强制启动」继续运行（用户自主决定）。** |
| **物理硬冲突 / 致命错误（Fatal）** | 运行时两个 Mod 对**同一内存地址/虚表槽位**申请无豁免 `EXCLUSIVE` Hook；缺少硬依赖 `depends`；循环依赖；ABI 不兼容；黑盒外部模块破坏已托管 Hook 字节 | **Fail-Closed**：启动期当场拒绝后加载者并自动回滚其已申请的 Hook/资源，标记 `ConflictBlocked`/`Failed`，通过 IPC 立刻在桌面端弹窗告警，防止游戏崩溃。 |
| **共享共存提示（Info / Warning）** | 多个 Mod 共享 `layer` / `lease` 能力或 `SHARED_CHAIN` Hook，或命中 `cooperate` 兼容模式 | 正常启动，仅在诊断视图展示生效顺序（`A -> B`）。 |

---

## 5. 启动期同步仲裁与 `fc_sdk.h` v2 C ABI 契约

为了保证**“未写静态声明的代码冲突最晚在游戏启动初始化阶段暴露”**，并让开发者“用框架 API 比自己写 Hook 更省事”，`runtime/core/` 与 `runtime/sdk/fc_sdk.h` 按以下契约演进：

### 5.1 向下兼容演进规则
- 保持 `FC_SDK_ABI_VERSION` 演进（v1 -> v2），所有新增函数指针严格**追加在 `FcHostApi` 结构体末尾**；
- `RuntimeHost` 填充完整的 `struct_size` 与 `abi_version = 2`；旧 v1 Mod 仅读取前段字段，100% 二进制兼容。

### 5.2 新增 C ABI 类型与接口草案（`runtime/sdk/fc_sdk.h` v2）

```c
/* 新增错误码（追加到 FcResult） */
FC_ERR_CONFLICT         = -9,   /* 目标资源或 Hook 存在无豁免独占冲突 */
FC_ERR_YIELDED          = -10,  /* Mod 主动宣告已退让（由 Host 记录为 Yielded） */

typedef enum FcAccessMode {
    FC_ACCESS_OBSERVE = 0,  /* 只读观测，永不冲突 */
    FC_ACCESS_LAYER   = 1,  /* 可叠加/链式共存（按 priority 排序） */
    FC_ACCESS_LEASE   = 2,  /* 运行时按需动态租借（焦点栈） */
    FC_ACCESS_REPLACE = 3   /* 常驻唯一替代 / 独占 Hook */
} FcAccessMode;

typedef enum FcModRuntimeState {
    FC_MOD_STATE_ACTIVE           = 0,
    FC_MOD_STATE_PARTIAL          = 1,
    FC_MOD_STATE_YIELDED          = 2,
    FC_MOD_STATE_CONFLICT_BLOCKED = 3,
    FC_MOD_STATE_FAILED           = 4
} FcModRuntimeState;

typedef struct FcConflictInfo {
    uint32_t struct_size;
    uint32_t abi_version;
    char     existing_owner[64];
    char     resource_key[128];
    uint32_t existing_mode; /* FcAccessMode */
    char     detail[256];
} FcConflictInfo;

/* 追加至 FcHostApi 末尾的 v2 服务表 */
FcResult (*claim_resource)(
    const char* mod_id,
    const char* resource_key,
    uint32_t    access_mode,     /* FcAccessMode */
    int32_t     priority,
    FcConflictInfo* out_conflict /* 可为 NULL */
);

FcResult (*release_resource)(
    const char* mod_id,
    const char* resource_key
);

/* 中央近址内联 Hook（runtime/core/HookHub 统一管理跳板、E9 链、冲突仲裁与卸载还原） */
FcResult (*hook_inline)(
    const char* mod_id,
    uint64_t    target_va,
    void*       detour_fn,
    void**      out_trampoline,
    const uint8_t* expect_bytes, /* 可为 NULL */
    size_t      expect_len,
    uint32_t    access_mode,     /* FC_ACCESS_LAYER(链式) 或 FC_ACCESS_REPLACE(独占) */
    int32_t     priority,
    uint64_t*   out_hook_id,
    FcConflictInfo* out_conflict
);

FcResult (*unhook_inline)(uint64_t hook_id);

/* 启动期 Probe-then-Claim 与状态上报 */
uint32_t (*is_mod_enabled)(const char* mod_id);
uint32_t (*is_resource_claimed)(const char* resource_key, char* out_owner_buf, size_t out_owner_cap);
FcResult (*set_mod_runtime_state)(const char* mod_id, uint32_t state, const char* reason);
```

### 5.3 启动同步屏障（Startup Barrier）与黑盒审计
1. **同步占位约定**：所有受管 Mod 必须在 `fc_mod_init()` **返回前同步调用** `claim_resource` / `hook_inline`（即使某个 Hook 需等待延迟加载 DLL 如 `JavaScriptCore.dll`，也必须在 `fc_mod_init()` 先占位其逻辑键如 `"hook:sparta:localeState"`）。
2. **失败自动回滚**：若 `fc_mod_init()` 返回 `FC_ERR_CONFLICT`（或中途注册冲突失败），`RuntimeHost` 自动释放该 Mod 在本次初始化中已申请的所有 Hook 与 Resource，记为 `ConflictBlocked`。
3. **外部黑盒字节审计（External Byte Integrity Audit）**：在 `early` 和 `runtime` 两轮 Mod 加载结束后，`HookHub` 校验所有托管 Hook 入口字节是否仍与预期跳转字节一致；若被不走 `FcHostApi` 的第三方/闭源 DLL 覆写，立刻记入 `conflicts[]`（`kind = "external_memory_collision"`）并上报 IPC。

---

## 6. IPC 诊断协议契约（`\\.\pipe\FrostCompose`）

新增 JSON-RPC 2.0 方法 **`get_mod_diagnostics`**（同时保持旧 `list_mods` 向下兼容）：

```json
{
  "stage_completed": "runtime",
  "force_launched": false,
  "mods": [
    {
      "id": "bf1-robot",
      "stage": "early",
      "load_order": 0,
      "state": "active",
      "reason": "",
      "claimed_resources": ["cap:bf1.offline_host"]
    },
    {
      "id": "fcbase_offline-basic",
      "stage": "early",
      "load_order": -1,
      "state": "yielded",
      "reason": "yielded to bf1-robot on cap:bf1.offline_host",
      "claimed_resources": []
    }
  ],
  "conflicts": [
    {
      "severity": "fatal",
      "kind": "hook_exclusive_collision",
      "mod_a": "mod-alpha",
      "mod_b": "mod-beta",
      "resource": "hook:bf1.exe+0x89C5BA0",
      "action_taken": "blocked_mod_b_and_rolled_back",
      "message": "mod-beta attempted exclusive hook already owned by mod-alpha"
    }
  ]
}
```

因为 `fc_runtime.dll` 在加载 `early` Mod 之前即启动 IPC，WPF 控制台在游戏启动过程中轮询 `get_mod_diagnostics` 即可毫秒级展示冲突告警与精准状态。

---

## 7. 三阶段实施路线图与验收标准

| 阶段 | 核心交付 | 验收标准（Exit Criteria） |
| :--- | :--- | :--- |
| **Phase 1：统一清单与启动前闭环** | 1. 扩展 `ModManifestDto`（v2 字段）；<br>2. 在 C# (`FrostCompose.App`) 与 C++ (`runtime/core/conflict_solver`) 实现同构静态求解器 + 拓扑排序加载；<br>3. 落地 5 态 UI 展示与「语义独占冲突允许强制启动」交互；<br>4. 共享 JSON 测试向量同时驱动 C#/C++ 单测。 | - `freecam` + `camrecord`（`observe`/`lease`）零误报；<br>- 单边 `compatible_with (cooperate / yield)` 正确消解并排序；<br>- 无豁免 `replace` 冲突启动前高亮提示，且支持用户强制启动；<br>- `Yielded` Mod 由 `fc_runtime` 跳过加载，UI 明确标示；<br>- 全部 C++/C# 测试在无 `mods/` 环境下 100% 通过。 |
| **Phase 2：启动期运行时仲裁与 `fc_sdk.h` v2** | 1. 将近址内联 Hook 引擎下沉到 `runtime/core/` 并接入 `HookHub`；<br>2. 实现 `ResourceRegistry`（含失败自动回滚与 Probe-then-Claim）；<br>3. 扩展 `fc_sdk.h` v2 与 IPC `get_mod_diagnostics`；<br>4. WPF 启动期实时展示运行期冲突告警。 | - 两个未写静态声明的测试 Mod 在启动期碰撞同一 `EXCLUSIVE` Hook 或资源时，后者同步返回 `FC_ERR_CONFLICT` 并自动回滚；<br>- 两个 `SHARED_CHAIN` Hook 按拓扑+优先级稳定链式执行，卸载干净还原；<br>- 旧 v1 Mod 保持二进制兼容。 |
| **Phase 3：声明式 `rules/` 自动装载 + `.fcmod` 原生包安装器** | 1. 启动时按拓扑顺序自动装载 `rules/*.json` 到 `WorldComposer`/`AssetComposer`，并由 C#/C++ 同构自动提取 `rule:*` 冲突键；<br>2. 彻底清理 `.fbmod` 残留，统一纯 `overlay` + `vfs:*`；<br>3. WPF 控制台内置标准 `.fcmod`（Zip）安装器，并产出首个正式 `.fcmod` 包（`fc-freecam`）。 | - 两个零代码 `rules/` Mod 修改同一武器/地图对象时，启动前自动报出 `rule:*` 冲突；<br>- 声明式规则在游戏启动后自动注入 `WorldComposer`/`AssetComposer`；<br>- `.fcmod` 可经 WPF 一键校验安装并通过全部单测。 |
