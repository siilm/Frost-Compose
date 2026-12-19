# Frost Compose — 模组框架设计架构（BF1）

> **状态**：核心底座（M0–M3 + 桌面控制台）已就绪，现进入统一模组形态与冲突检测架构定型阶段  
> **目标游戏**：Battlefield 1（《战地 1》，Windows x64，寒霜 3 引擎）  
> **核心理念**：面向 BF1 的通用组合式（Composable）模组框架，严格保持框架与具体 Mod 的仓库解耦，不背负既有模组的历史包袱。

---

## 1. 定位、目标与边界

### 启动与回滚边界

CLI 和 Runtime 共用 `resolve_installed_mods`，每个 Runtime 只发布一次解析计划。启动时固定载荷和共享资产身份，保存参数后只更新同步配置摘要。声明式规则、硬依赖和原生代码作为同一启动集合处理，不支持绕过清单的单 DLL 热插拔。

逻辑和渲染回调、IPC 与队列任务使用逐 DLL 所有权门禁。原生 Hook 的调用签名不透明，撤销入口不等价于在途调用结束。发布过模组原生 Hook 的实例拒绝调试热卸载；失败回滚时撤销入口，保留潜在在途代码至进程退出，模组需自行保证私有状态的生命周期。没有相应 Hook 的实例仍可请求受控调试卸载。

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

### 1.4 宿主指纹证据（非可信目录）

2026-12-14，在 `9ee278c` 基线上使用 [只读检查脚本](../scripts/inspect_bf1_host.ps1) 对照本机 Steam 安装和第三方 Alpha 0.4 样本。使用 Windows x64 PowerShell 7.4+ 执行 `./scripts/inspect_bf1_host.ps1 -GameDir <游戏目录> -CandidateExe <对照文件>`。脚本读取安装目录的 `version.json`、PE 头、全文件 SHA-256 和 Windows 签名状态，不执行待检文件。`-ProcessId` 仅采样路径匹配的已运行实例，不证明实际内存内容、完整模块历史或已到主菜单。

安装目录资产构建为 `5161504`。两文件均为 61,269,352 字节，PE `TimeDateStamp` 均为 `0x6B04315C`：

| 来源 | SHA-256 | Authenticode |
|---|---|---|
| Steam `bf1.exe` | `5fa39cf7c3191af8a8858c364714441ed5b2b3d3590b72b179c82019c06e67be` | `Valid` |
| 第三方 `bf1_no_drm.exe`（仅本地开发对照） | `9191665b7e8221e9ffd759a5474ab75f68d5e421c8ad3f7a03b574e92cee3373` | `HashMismatch` |

相同大小与时间戳不能证明二进制等价。样本旁存在 `dinput8.dll`、`2042LSX.dll`，不能据此推断实际加载。上述记录不授权启动、分发或复用宿主兼容性标识。隔离环境中宿主自身与 FC 服务的无模组冷启动、主菜单、退出及重开须分组验证，分别记录指纹、模块、身份是否就绪、写入范围和失败阶段。FC 的 `handler` 日志仅表示所选处理分支；`unknown` 或未见日志不能证明平台依赖已消失。再分发条件另行核实。

---

**本地开发验证补充（2026-12-14）**：经用户确认，仅对上表第三方样本原指纹做本机对照，不据此签发正式目录（运行可行不等于发行与再分发许可）。
- **根因定位**：`bf1_no_drm.exe`（`5161504`）在 `RVA 0x133A6E0` 新增发行平台父进程签名校验（通过 `CreateToolhelp32Snapshot` + `QueryFullProcessImageNameW` + `CertGetNameStringW` 验证父进程组织名哈希 `0x05DEE01F` 即 `"Electronic Arts, Inc."`，失败则弹窗并退出 `0x32`）；另在主菜单启动时通过 `LoadLibraryW` 动态加载 `Extension.Twinkle.JavaScriptCore_Win64_retail.dll` 与 `EAWebKit64.dll`（缺少时仅渲染黑屏与右上角转圈）。
- **初版实验（零模组，使用原版目录作为 CWD 的路径已退场）**：在 Stage 0 加入唯一 AOB + 字符串 xref + 12 字节序言校验的可逆内联 Hook，并以原版游戏目录作为子进程工作目录与 `PATH` 尾部回退后，单实例与双开均稳定进入主菜单 `Levels/Frontend/Frontend`（`Extension.Twinkle.JavaScriptCore_Win64_retail.dll`、`EAWebKit64.dll` 加载正常，3D 主菜单与离线阻塞界面完整渲染，双实例 PID / IPC 管道 / LSX 端口 / PersonaId 均独立，`stop --pipe` 优雅退出）。全程记录 1 次 LSX 连接、10 次请求（`GetConfig` / `GetProfile`×2 / `GetSetting`×3 / `GetGameInfo`×2 / `GetAllGameInfo` / `IsProgressiveInstallationAvailable`），零 `RequestLicense`、零 `dbdata.dll`、零 `2042LSX.dll`。据此已在 Phase 1A 成组退场旧 Denuvo 授权与 EA 凭据路径（不删除既有用户文件）。

### 专服实例与守护边界

- `--profile server` 是 BF1 原生 Dedicated 实例，不创建本地玩家或窗口。`fc_launcher` 管进程和预检，`fc_runtime` 管引导、调度和模组生命周期。WPF 可直接监控专服；独立的 `fc_server` 为无 WPF 部署提供守护，两者不重复接管同一实例。房间、规则、地图与管理员权限由模组持有。
- 进程启动、管道可达、引导已安装、原生初始化完成和 `mods_ready` 是不同状态。`fc_server` 核对进程和实例，等待 `server` + `dedicated_mode:true` + `mods_ready`，不等渲染；60 秒内未就绪或出现 `activation_failed` 则停止本次实例并等待人工处理。`on_ready_ipc` 的必需调用失败同样阻止进入 `running`，可选失败仅记录。`running` 不代表具体房间已经可加入。
- `reload` 热更新健康检查间隔与重启策略；启动参数、强启选择、启动和停止指令成对在下次实例启动时取快照。停止经 `request_exit` 请求引擎退场，不向隐藏窗口投递消息。Dedicated 进程不能热卸载 Runtime。
- 本地命名管道保留配置重载及 `runtime.ipc`，HTTP 默认关闭；启用时无令牌仅限回环查询状态，配置令牌后还允许停止、重启。非回环必须配置令牌，明文 HTTP 仅限可信网络或受保护代理后端。`python scripts/package.py server` 生成独立原生包，不捆绑游戏数据。
- Dedicated 每个进程承载一个房间生命周期，进程内支持换图和重载。运行时 `request_exit` 与可选导出 `fc_runtime_request_exit` 共享退出请求，按 PID 和创建时间向当前守护器或桌面监视器标记退出意图。进程退出后守护器清空实例状态、进入 `waiting_for_restart`，通过 `ctl restart` 新建实例。未标记的退出适用有界重启策略。`ctl stop` 同时停止守护器。

### 构建与发行

Windows x64 使用 Python 3.11+、MSYS2 UCRT64 的 GCC 与 binutils、.NET 10 SDK。`FC_MSYS_BIN` 可指定工具目录。`python scripts/build.py` 构建并测试原生和桌面组件；`python scripts/build.py ci --clean` 还执行隔离与 SDK 校验、宿主检查、Datapack 冒烟和发布说明测试。宿主检查用 PowerShell 7.4+ 读取 Authenticode 及进程模块。

`python scripts/package.py desktop`、`full` 或 `server` 默认在 `dist` 输出 ZIP；用 `--out-dir` 额外保留全新目录，重复 `--bundle-mod <包路径>` 可制作本地组合包。正式发行先用 `python scripts/build.py ci --clean --version 0.3.0` 构建同版本，再执行 `python scripts/package.py release --version 0.3.0`，在空的 `dist/release` 生成三种框架包、ModSDK 和 SHA256SUMS。发布标签 `v0.3.0` 读取 [CHANGELOG.md](../CHANGELOG.md) 对应版本正文。

### 1.5 离线安装与预检（Datapack v3）

- 独立归档只包含 `datapack.json` 及其声明的文件。清单必填 `schema_version: 3`、`format: fc-bf1-offline-datapack`、`target_game: bf1`、`target_game_build: "5161504"`、`id`、`version`、`min_framework_version`、`host_profile`、`host_exe`、`files`。入口为根目录下唯一 `host_executable`。文件项为 `path`、`role`、`size`、`sha256`。相对路径使用 `/`，不占用挂载目录。
- `official_datapack_releases_v3.json` 是对象数组，每项包含 `archive_sha256` 与 `manifest_sha256`（小写十六进制）。前者固定归档原始字节，后者固定清单原始 UTF-8 字节及其声明的完整文件集合；不重新序列化后计算。GitHub 优先，超时 10 秒或失败再尝试 Gitee。旧目录不覆盖、不合并。当前信任边界包含本地状态目录；摘要不等于发布者签名。
- 桌面端在 `datapacks-v3/<generation>` 中完成解压和逐文件校验，最后原子替换 `state/v3/installed_datapack.json`。旧代不原地覆盖。开发模式分别使用 `datapacks-v3-dev/` 和 `state/v3-dev/`，不跳过校验。安装记录与清单均不是独立的信任来源。
- `fc_launcher preflight --datapack-dir <当前代目录> --game-assets-dir <资产根目录> --json` 只检查，不创建挂载或启动进程。将 `preflight` 换为 `launch` 启动；支持 `--profile standard`（默认）和 `--profile server`（原生 Dedicated，无本地 Client 或渲染窗口，不回退到隐藏客户端）。Runtime 在 Stage 0 对照进程路径、资产构建、宿主身份和版本复验。启动器在互斥锁保护下将声明载荷同步到按安装代固定的 `state/v3[-dev]/runtime/<generation>/`，在其旁映射 `Core/Data/Patch` 联接点，避免每次启动更换可执行路径触发 Windows 防火墙重复放行，同时保持 `datapacks-v3[-dev]/<generation>/` 不可变。启动前与 Runtime 初始化时均复验运行工作区文件摘要与挂载目标，不遍历挂载内容。路径映射本身不能防写。
- 工作区校验通过可并发复用。`runs/<generation>.lease` 以文件共享模式在启动器及宿主进程生命周期内保持读租约，进程退出由系统释放，不以文件是否存在判断占用。重建前必须独占，否则在 `PreLaunch` 拒绝，不能重挂正在使用的资产或覆盖运行文件。
- 每个实例在 `runs/cwd_<启动器 PID>_<tick>/` 下接收相对写入，子进程 `PATH` 仅含 Windows 系统目录和 Windows 目录。非系统辅助 DLL 由数据包在入口旁显式声明并校验，不依赖原版目录搜索。5161504 本地候选包需将 `Extension.Twinkle.JavaScriptCore_Win64_retail.dll` 与 `EAWebKit64.dll` 声明为 `host_library`；早期四文件候选包不足以验收菜单。该结论不授权再分发。
- LSX 只按请求的直接操作名精确分派。未知操作返回非零错误并记录 `handler=unknown`，不记录原始请求或对端提供的标签名。连接线程负责最终关套接字，停止时先结束接收、通知活动连接退出，再汇合；新连接到来时回收已结束线程。
- 普通离线前端的额外 TCP 监听：Build 5161504，PE `0x6B04315C`，SHA-256 `9191665B7E8221E9FFD759A5474AB75F68D5E421C8AD3F7A03B574E92CEE3373`。对照无模组和加载模组两次启动的进程 TCP 表与 `bind` 调用记录，返回 RVA `0x761D5B` 在主菜单前绑定本机网卡 IPv4 动态端口。此处仅将已核验宿主该调用的 IPv4 流套接字、端口 0 限定到 `127.0.0.1`；固定端口、UDP 和专服由各自的监听策略管理。Windows 防火墙通知仍由系统管理。
- **隔离回归（本地开发，5161504，零模组）**：六文件候选包 `3.0.1` 冷启动与同代重开均由 `ipc world_status` 确认 `Levels/Frontend/Frontend`，进程模块路径确认上述两库来自工作区。重开前后工作区根条目文件标识与修改时间一致。Phase 1B 已在 `bf1_no_drm.exe`（`5161504`）实机复验 `EngineTickPump`（`GameLoop_Tick` `RVA 0x2F4680`）、RTTI 稳定化（`14477` 类型）、Settings（`82` 项）、3D Frontend `PhysicsRayQuery` / `AssetComposer`、`RenderView::CopyToWorldView` 内联钩子（`world_view_hooked=true`）与 `eject` 可逆热卸载；并以自动化合成夹具（`fc_core_tests`）验证无相机就绪下的队列预算、切图失效、规则注册与回调注销等待（不据此宣称真正无渲染可用）。局内实体/武器替换、真实地图切换及跨机测试留待后续阶段实机复验。详细定位证据见 [逆向验证记录](./reverse-engineering-notes.md)。
- `status --pipe <管道>` 查询实例；`stop --pipe <管道>` 请求窗口正常关闭，等待最多 5 秒，失败不强杀。退出码：参数或系统错误 1、致命依赖 2、语义冲突 3、预检 4、启动屏障 5、IPC 6、关闭未完成 7。`ipc=ready` 不代表引擎或模组就绪。CLI 可用 `launch --observe-ms <0..60000>` 延长 IPC 握手后的进程观察期，默认 0，桌面端使用 2500 ms。观察到进程提前退出时 CLI 返回 8，即使宿主退出码为 0；真实退出码和最后阶段另记在 `state/v3[-dev]/runs/run_*.jsonl`。`elapsed_ms` 从创建进程前开始计时，到启动器观测事件时为止。
- [双实例测试](../tests/datapack_smoke.py) 仅使用本机构建的测试宿主，不产生正式发布记录。真实宿主的跨机与发行再分发条件仍须单独核实。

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
|  ├── typeinfo/   FirstTypeInfo 运行时 RTTI 反射与稳定化类型索引          |
|  ├── tick/       EngineTickPump（GameLoop 主线程逻辑 Tick 与队列排空）   |
|  ├── world/      ClientGameContext / EntityIterator / PhysicsRayQuery |
|  ├── camera/     可选 RenderReady：RenderView 覆写 / 输入拦截 / 渲染回调 |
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
- 对外只暴露 `extern "C"` 纯 C11 头文件（`fc_sdk.h`），采用 `struct_size` + `abi_version`（当前严格要求 `FC_SDK_ABI_VERSION = 4`），不跨 DLL 边界传递 C++ STL 对象。
- `FcRuntimeInfo` 暴露宿主构建号、兼容性配置、运行形态、实例 ID、渲染/引擎/模组就绪状态、Tick 来源与队列积压。
- `FcHostApi` 提供中央内联 Hook（`hook_inline`）、启动期同步资源认领（`claim_resource`）、Probe-then-Claim、模组私有 IPC、RTTI/Settings 反射、渲染解耦的逻辑 Tick 回调（`register_tick_callback`）、外置状态目录查询（`get_mod_data_dir`）、已声明外部资产只读路径解析（`resolve_declared_asset_path`）与配置快照刷新（`refresh_mod_config_snapshot`）。

### 4.5 统一模组形态、外置状态、独立资产与冲突检测体系
> 详细契约、JSON Schema 与 C ABI 结构见：[`docs/dev/manifest-v2.md`](./dev/manifest-v2.md) 与 [`docs/dev/native-c-abi.md`](./dev/native-c-abi.md)。

- **不可变发行载荷与外置状态**：`mods/<mod-id>/`（含 `defaults/`、`mod.json`、`runtime/`、`rules/`、`assets/`、`ui/`）在运行时全树只读；用户持久化配置、日志、缓存和实例隔离工作区统一外置到 `<launcher>/mods-data/<mod-id>/{config.json,config.meta.json,logs/,cache/,workspaces/<instance_id>/}`。写入失败直接报错，绝不回退写入 `mods/` 或游戏目录；卸载或升级模组默认保留外置用户数据。
- **独立外部资产（`.fcasset`）**：大体积外部资产经 `mod.json` 的 `external_assets[]` 声明（含 64 位大小、SHA-256、宿主构建、必需范围与同步策略），通过启动器或 `fc_launcher asset` 流式校验暂存后原子安装到 `<launcher>/shared_assets/<asset_id>/<sha256>/`，活动版本不原地覆盖，并基于可信记录与 NTFS FileId/USN 变更检测避免重复读盘且拦截同大小篡改。
- [便携数据管理](portable-state.md)说明启用清单、验真、跨安装维护和迁移。启动器传递三个根目录，运行时只预取当前配置所需的声明，持有文件只读句柄，按需解析其余声明。
- **双指纹分离**：`PackageHash` 仅覆盖不可变发行载荷（含 `defaults/` 与资产声明）；`GameplayConfigHash` 仅在 `network.sync_config=true` 时对默认与覆盖合并后的规范化同步字段计算；共享外部资产以已验证内容身份汇总为 `SharedAssetsHash`。
- **Schema v4 求解与冲突模型**：清单必填 `schema_version: 4`、`target_host_build`、`network`，原生模组必填 `target_host_profiles`，`runtime_profiles` 缺省为 `["standard"]`。求解时先校验版本/审计/宿主兼容，再按运行形态过滤 `runtime_profiles`，随后解析硬依赖与四合一 `ResourceClaim`（`observe` / `layer` / `lease` / `replace`）。仅未豁免的语义 `replace` 或显式冲突允许用户明确强制启动；旧清单、宿主不兼容、缺硬依赖、外部资产缺失/篡改、ABI 不匹配与物理 Hook 碰撞一律阻断。

---

## 5. 规划目录结构

```text
G:\Work\prjs\Frost-Compose\
├── AGENTS.md                            # Level 1 Agent 纪律、仓库隔离与文档索引（英文）
├── docs/                                # 架构与模组开发文档（含 docs/dev/ 配套 API）
├── launcher/                            # 独立启动与注入引导器 (C++20)
├── runtime/                             # 游戏内核心 DLL (C++20)
│   ├── core/                            #   Pattern Scanner, Hook Hub, ResourceRegistry, ConflictSolver, Log/SEH, IPC
│   ├── bf1/                             #   typeinfo, world, camera, factory, assets
│   └── sdk/                             #   纯 C ABI 头文件 (fc_sdk.h)
├── app/                                 # .NET 10 (LTS) WPF 桌面管理端与 ModUI.Contracts
├── tests/                               # 核心 C++ 单元测试与共享求解器测试向量
└── mods/                                # [外部 / .gitignore 隔离] 本地运行时 Mod 目录（绝不提交到核心仓库）
```
