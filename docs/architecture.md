# Frost Compose — 模组框架设计架构（BF1）

> **状态**：核心底座（M0–M3 + 桌面控制台）已就绪，现进入统一模组形态与冲突检测架构定型阶段  
> **目标游戏**：Battlefield 1（《战地 1》，Windows x64，寒霜 3 引擎）  
> **核心理念**：面向 BF1 的通用组合式（Composable）模组框架，严格保持框架与具体 Mod 的仓库解耦，不背负既有模组的历史包袱。

---

## 1. 定位、目标与边界

### 1.1 项目定位
**Frost Compose** 是一个专注于《战地 1》的通用模组框架，通过**运行期引擎抽象（Runtime Plane）**与**资产组合挂载（Asset Plane）**双平面协作，为上层 Mod 提供稳定、可组合、互不冲突的基础设施。

### 1.2 实验阶段核心验证目标（地基能力验收）
框架地基完成后，必须具备支撑以下 4 类核心场景的底层能力：
1. **运动实体观测**：动态获取游戏内人物、载具等运动实体的实时位置、姿态与运行状态。
2. **FreeCam 工具支撑**：可安全接管相机矩阵、截获/抑制键鼠输入，并结合射线拾取定位场景对象。
3. **地图组件删除与替换**：支持在关卡加载/实体实例化阶段，按声明式规则删除或替换地图组件（含物理碰撞同步处理）。
4. **人物 / 枪械模型替换**：支持游戏内已有模型资产的声明式重定向（L1），并预留外部编译资产包 / VFS 挂载能力（L2）。

### 1.3 非目标与显式仓库边界
- **不扩展到其他寒霜游戏**：只针对 BF1 优化，不为多游戏抽象付出不必要的复杂度代价。
- **不与既有模组耦合**：不依赖 `Battlefield-Director` 或 `bf1bot.dll`；核心框架绝不硬编码特定 Mod ID 作为冲突规则。
- **不重复造 Frosty Editor，且不兼容 `.fbmod`**：不自研 FBX/glTF → Frostbite Mesh/Shader 编译器，也**不引入 Frosty `.fbmod` 私有格式包袱**；所有模组统一采用 Frost Compose 原生开放目录 / `.fcmod`（标准 Zip）形态，未来外部资产如有转换需求交由独立离线工具完成，绝不污染框架核心。
- **核心仓库与 `mods/` 严格隔离**：`mods/` 目录属于运行期外部模组挂载区，在核心仓库中严格 `.gitignore`，绝不混入具体 Mod 源码或资产；核心 C++/WPF 构建与单测在 `mods/` 为空或不存在时必须 100% 通过。

---

## 2. 技术栈决策

### 2.1 游戏内核心 Runtime & 引导层：**C++20 (Windows x64)**
- **选择理由**：BF1 为原生 MSVC x64 C++ 寒霜引擎构建，虚表（vtable）、多重继承与 `TypeInfo`/`Entity` 内存布局与 C++ 1:1 对齐；Hook 库（MinHook/SafetyHook）、DX11 与社区逆向成果均为 C/C++，无跨语言 FFI 转写摩擦。
- **跨语言开放性**：插件接口层 `runtime/sdk/` 暴露**纯 C ABI**，未来上层 Mod 不受限于 C++（可用 C++、Rust、C# NativeAOT 等编写）。

### 2.2 桌面 GUI 与管理工具：**.NET 10 (LTS, `net10.0-windows` WPF)**
经对 .NET 生命周期与桌面生态核查（截至 2026 年 12 月）：
- `.NET 8` 与 `.NET 9` 已于 2026 年 11 月停止支持，不再选用。
- `.NET 10 (LTS)` 与 `.NET 11 (STS)` 的官方支持截止日期完全一致（均为 **2028 年 11 月 14 日**）。
- 选定 **`.NET 10 (LTS)` + WPF**：
  1. 相比刚发布不久的 .NET 11，.NET 10 经过一年沉淀，NuGet 与 WPF 生态稳定性更高，且支持周期不短一天；
  2. .NET 10 WPF 原生内置完整的 **Fluent UI 主题样式**，无需引入重型第三方外观库即可构建现代暗色桌面界面；
  3. 寒霜资产工具链（如 Frosty）同属 .NET 生态，后续在资产解析与打包管理上天然契合；
  4. 彻底告别 WebUI 端口与浏览器容器负担。

### 2.3 跨进程通信（IPC）
- 采用 **Windows Named Pipe（`\\.\pipe\FrostCompose`）+ 长度前缀 UTF-8 JSON-RPC 2.0**。
- 通信读写运行在独立 I/O 线程，通过无锁/双缓冲命令队列与游戏主线程交互，确保绝不阻塞渲染与物理帧。

---

## 3. 总体分层架构

```text
+-----------------------------------------------------------------------+
|  桌面管理端 (app/ — .NET 10 WPF + ModUI.Contracts)                      |
|  统一清单与冲突求解 / 进程引导 / 实时实体与世界检查器 / 诊断告警         |
+----------------------------------┬------------------------------------+
                                   │ Named Pipe (JSON-RPC 2.0)
+----------------------------------▼------------------------------------+
|  Layer 0: 独立引导/注入层 (launcher/)                                  |
|  不抢占 dinput8.dll，支持干净原版与各类第三方离线补丁共存                 |
+----------------------------------┬------------------------------------+
                                   │ 加载 fc_runtime.dll
+----------------------------------▼------------------------------------+
|  Layer 1: 引擎无关内核 (runtime/core/)                                 |
|  Pattern Scanner | Hook Hub & Inline Hook | ResourceRegistry & Solver |
|  SEH 崩溃保护/日志 | Plugin Host(拓扑加载) | IPC(含冲突诊断)            |
+----------------------------------┬------------------------------------+
                                   │
+----------------------------------▼------------------------------------+
|  Layer 2: BF1 寒霜引擎抽象层 (runtime/bf1/)                            |
|  ├── typeinfo/   FirstTypeInfo 运行时 RTTI 反射与类型索引               |
|  ├── world/      ClientGameContext / EntityIterator / PhysicsRayQuery |
|  ├── camera/     RenderView 矩阵接管(Lease) / 键鼠输入拦截 / HUD控制    |
|  ├── factory/    EntityFactory / SubWorldData / StaticModelGroup 拦截  |
|  └── assets/     L1 资产引用重定向 + L2 原生 VFS 覆写挂载桥接            |
+----------------------------------┬------------------------------------+
                                   │ 稳定 C ABI (fc_sdk.h)
+----------------------------------▼------------------------------------+
|  Layer 3: 外部统一模组层 (mods/<id>/ 或 .fcmod，.gitignore 隔离)        |
|  一份 mod.json 统管 4 类可组合载荷：Code / Rules / Assets / UI          |
+-----------------------------------------------------------------------+
```

---

## 4. 核心子系统设计

### 4.1 独立引导与零冲突原则（`launcher/`）
- **铁律**：不默认占用游戏目录的 `dinput8.dll`，不修改游戏本体任何原始磁盘文件（100% 可逆）。
- 引导层支持独立进程启动/注入（Launch & Inject / Attach），在游戏主模块初始化早期（或在安全就绪窗口）载入 `fc_runtime.dll`，避免与现有 `dinput8.dll` 代理链发生文件覆写冲突。

### 4.2 引擎无关内核（`runtime/core/`）
1. **Pattern Scanner（特征码扫描器）**：在 `bf1.exe` 代码段按掩码扫描关键入口与单例子指针，避免脆弱的硬编码 RVA 依赖。
2. **Hook Hub（链式钩子调度器）**：
   - 所有底层引擎 Hook 均由内核统一安装并校验前导字节（EXPECT Check）；
   - 多个 Mod/子系统通过**优先级回调链**订阅同一引擎事件，彻底消除多 Mod 抢占同一 Hook 点导致的崩溃；
   - 卸载时按逆序恢复原始指令，支持干净退出。
3. **SEH 安全读取与诊断日志**：
   - 所有对游戏裸指针的跨结构读取封装在结构化异常保护（SEH）与地址合法性校验内，防止单次野指针拖垮整个进程；
   - 统一输出带时间戳、模块名、级别的诊断日志。
4. **Plugin Loader**：按组合清单顺序加载外部 Mod DLL，校验 ABI 版本号，管理 `init` / `start` / `stop` / `shutdown` 生命周期。

### 4.3 BF1 寒霜引擎抽象层（`runtime/bf1/`）

#### A. RTTI 反射服务（`typeinfo/`）
- 启动阶段定位 `FirstTypeInfo` 链表头，遍历整张寒霜 `TypeInfo` / `ClassInfo` / `FieldInfo` 元数据树，在内存中建立按名称和哈希索引的只读字典。
- 作用：① 动态定位 `ClientSoldierEntity`、`ClientVehicleEntity`、`StaticModelEntity` 等类的 `ClassInfo*`；② 支持运行时导出完整类型定义 JSON，极大加速后续逆向验证。

#### B. 世界与实体服务（`world/`）
- 通过 `ClientGameContext` → `ClientLevel` → `GameWorld`，利用寒霜原生 `EntityIterator` 按 `TypeInfo` 高效遍历活动实体链表。
- 提供统一只读快照结构（世界变换矩阵 `Transform`、坐标、速度、血量、阵营、载具占用状态、蓝图名等），并在帧安全点采集数据供插件与 IPC 消费。
- 封装原生 Havok 物理射线查询（`IPhysicsRayCaster::PhysicsRayQuery`），为自由镜头准星拾取、世界物体检查和空间定位提供精确落点与命中实体。

#### C. 相机与输入服务（`camera/`）
- 在 `GameRenderer` / `RenderView` 更新阶段提供相机覆写钩子：支持位置、欧拉角/四元数、FOV 覆写。
- 提供输入抢占机制：激活相机接管时，消费键鼠输入驱动镜头，同时抑制原始角色移动/开火输入，避免镜头移动时人物原地乱跑或开枪。

#### D. 地图组件拦截器（`factory/` — World Composer）
- 针对寒霜地图加载链路（`SubWorldData`、`SpatialPrefabBlueprint`、`StaticModelGroupEntityData` 与 `EntityFactory`）：
  - **独立实体删除/替换**：在实体实例化前匹配规则（按 Blueprint 名称/GUID、世界坐标范围），返回跳过或替换目标 `EntityData` / `Transform`。
  - **批量静态模型组处理（`StaticModelGroupEntityData`）**：寒霜大量树木、掩体、碎石被打包在静态模型组的数组里，且渲染实例与 Havok 碰撞体索引绑定。删除时必须同步处理视觉实例与对应碰撞数据，杜绝“模型没了但空气墙还在”的问题。

#### E. 资产组合层（`assets/` — Asset Composer）
分两级渐进实现：
- **L1（运行期/加载期资产重定向）**：拦截 `SoldierWeaponUnlockAsset`、`SoldierCustomizationAsset`、`SkinnedMeshAsset` 等数据容器引用，将目标人物/枪械的模型引用重定向为游戏内另一套已加载资产。优点是零重打包、生效快、风险低。
- **L2（外部资产 VFS 挂载桥接）**：研究寒霜 `InitFS` / CAS / `ModData` 虚拟文件系统挂接点，允许以只读覆写方式挂载外部已编译模型资产包（兼容社区现有资产格式），不直接改动原版 `.cas/.cat` 文件。

### 4.4 稳定 C ABI 插件边界（`runtime/sdk/`）
- 对外只暴露 `extern "C"` 纯 C 头文件（`fc_sdk.h`），采用 `struct_size` + `abi_version` 前向兼容约定，不跨 DLL 边界传递 C++ STL 对象（如 `std::string`/`std::vector`）。
- v2 扩展通过末尾追加函数指针方式保持对 v1 Mod 的二进制兼容，提供中央内联 Hook（`hook_inline`）、启动期同步资源认领（`claim_resource`）与 Probe-then-Claim 兼容探测接口。

### 4.5 统一模组形态与四合一冲突检测体系
> 详细契约、JSON Schema、C ABI 结构与分阶段施工计划见：[`docs/mod-architecture-and-conflicts.md`](./mod-architecture-and-conflicts.md)。

- **统一模组形态**：采用 Frost Compose 100% 原生开放目录（`mods/<mod-id>/`，分发态即标准 Zip 打包的 `.fcmod`，不兼容 `.fbmod`），以单一 `mod.json` 统管 **Code（`runtime_dll`）/ Rules（`rules/` 零代码声明式规则）/ Assets（`assets/` 原生 VFS 覆写资产）/ UI（Tier-1 Schema 或 Tier-2 WPF 插件）** 4 类可自由组合的载荷。
- **四合一 `ResourceClaim` 冲突模型**：将语义能力（`cap:*`）、声明式规则（`rule:*`）、原生覆盖资产（`vfs:*`）与原生代码 Hook（`hook:*`）统一降维为 `(ResourceKey, AccessMode, OwnerMod, Priority, CompatibleWith)`：
  - 访问模式细分为 **`observe`（只读） / `layer`（叠加） / `lease`（动态租借） / `replace`（常驻唯一替代）**，从源头避免误杀可共存 Mod（如 `freecam` + `camrecord`）。
  - 支持做适配的一方单边声明带版本范围的 **`compatible_with`**（`cooperate` 或 `yield`），自动消解已知兼容组合并确定拓扑加载顺序。
  - **最晚启动期发现 + 策略分层**：物理级硬冲突（无豁免独占 Hook 碰撞、缺硬依赖、黑盒篡改已托管 Hook 字节）在启动期强制拦截并回滚，经 IPC 实时上报桌面端；启动前检测到的语义独占冲突显著提示冲突详情，但**允许用户自行勾选强制启动**。

---

## 5. 规划目录结构

```text
G:\Work\prjs\Frost-Compose\
├── AGENTS.md                            # Level 1 Agent 纪律、仓库隔离与文档索引（英文）
├── docs/
│   ├── architecture.md                  # 本文档：框架总体设计架构
│   ├── mod-architecture-and-conflicts.md # 统一 Mod 形态、mod.json v2 与四合一冲突检测契约
│   ├── exploration-roadmap.md           # 探查与分阶段验证 Roadmap
│   ├── reverse-engineering-notes.md     # BF1 寒霜 3 逆向笔记与偏移登记表
│   └── agents/
│       ├── level-2-architecture.md      # Level 2 按需加载的模块契约与规范（英文）
│       └── level-3-pitfalls.md          # Level 3 深度排坑记录（英文，遇坑按需追加）
├── launcher/                            # 独立启动与注入引导器 (C++20)
├── runtime/                             # 游戏内核心 DLL (C++20)
│   ├── core/                            #   Pattern Scanner, Hook Hub, ResourceRegistry, ConflictSolver, Log/SEH, IPC
│   ├── bf1/                             #   typeinfo, world, camera, factory, assets
│   └── sdk/                             #   纯 C ABI 头文件 (fc_sdk.h)
├── app/                                 # .NET 10 (LTS) WPF 桌面管理端与 ModUI.Contracts
├── tests/                               # 核心 C++ 单元测试与共享求解器测试向量
└── mods/                                # [外部 / .gitignore 隔离] 本地运行时 Mod 目录（绝不提交到核心仓库）
```
