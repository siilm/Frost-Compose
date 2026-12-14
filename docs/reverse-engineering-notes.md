# Battlefield 1 (`5161504`) 宿主逆向定位与实测验证记录

> 本文记录 Frost Compose `0.3.0`（Phase 1A / Phase 1B）在 **Battlefield 1 Build `5161504`** 无 Denuvo 离线宿主上已实测验证的二进制指纹、唯一 AOB 特征码、RVA、序言字节与线程归属证据。  
> 所有未实机验证的假设必须显式标注 `[TBD]`，不得直接进入生产逻辑。本记录仅作本机技术验证依据，不代表发行授权（Run-Go ≠ Release-Go）。

---

## 1. 已验证目标宿主指纹

| 字段 | 实测值 |
|---|---|
| 文件名 | `bf1_no_drm.exe` |
| 资产构建（`version.json`） | `5161504` |
| 文件大小 | `61,269,352` bytes |
| PE `TimeDateStamp` | `0x6B04315C` |
| 完整 `SHA-256` | `9191665B7E8221E9FFD759A5474AB75F68D5E421C8AD3F7A03B574E92CEE3373` |
| `ImageBase` / `SizeOfImage` | `0x140000000` / `0x40F8000` |
| 节表数量 | `13`（含 `.text`、`ctr`、`.rdata`、`.data`、`.pdata`、`.tls`、`typeinfo`、`fieldinf` 等；无 Denuvo 加壳区段，无 `dbdata.dll` 依赖） |
| 静态反汇编工具 | `C:\msys64\ucrt64\bin\objdump.exe` + 自定义 Python PE/AOB 探针 |
| 本机动态实测方式 | `fc_launcher launch --dev-mode` + `fc_runtime.dll` 进程内扫描/挂钩 + Named Pipe JSON-RPC IPC + `fc_launcher eject` 可逆卸载 |

---

## 2. 已验证定位点与钩子证据

### 2.1 Stage 0 离线启动平台校验（`runtime/bf1/lsx/offline_bootstrap.cpp`）

| 符号 / 作用 | 定位方法 | 实测 RVA | 序言 / 校验依据 | 验证级别 |
|---|---|---|---|---|
| 发行平台父进程签名检查 | 唯一 AOB + RIP 相对字符串 `"Please launch the game from your distribution platform."` 交叉引用 | `0x133A6E0` | 检查父进程签名组织 OID `2.5.4.10` Jenkins Hash `== 0x05DEE01F`（`"electronic arts, inc."`），不符则弹窗并 `TerminateProcess(..., 0x32)`；12 字节序言 EXPECT 校验后安装可逆内联钩子 | 本机实测通过（含双开隔离与热卸载恢复） |

### 2.2 非渲染引擎主循环与逻辑 Tick（`runtime/bf1/tick/engine_tick_pump.cpp`）

| 符号 / 作用 | 唯一 AOB | 实测 Site/Target RVA | 关键结构与线程实证 | 验证级别 |
|---|---|---|---|---|
| `GameLoop_Tick`（`GameLoop` 线程主循环单步） | `40 53 48 83 EC 20 48 8B D9 F0 FF 05 ? ? ? ? 48 8B 49 08 48 8B 01 FF 90 B8 00 00 00 84 C0 74` | `0x2F4680` | 9 字节无 RIP 相对序言：`40 53 48 83 EC 20 48 8B D9`。递增心跳计数 `[0x14347A080]` 后调用 `fb::Main::update`（`vtable+0xB8`，实测 `0x2F4620` -> 尾跳 `0x2F06F0`）。`0x1402F0795` 处显式判空 `g_GameRenderer`（`0x1439E3D08`），无渲染器时跳过渲染分支继续运行主循环 | 本机实测通过（标准模式实机稳定触发、`eject` 卸载可逆；无相机路径由合成夹具自动化验证） |

**线程归属实测结论（主菜单 Frontend 场景）**：
- 在 `bf1_no_drm.exe` 标准模式实机运行中，`EngineTickPump`（`GameLoop_Tick`）与 `CameraController`（`GameRenderer::Render` `vtable[8]`）记录到**完全一致的线程 ID**（例：同一次运行中均为 `TID=18144`），表明逻辑与渲染提交同属 `GameLoop` 引擎主线程。
- 生产 `fc_runtime.dll` 不保留任何环境变量测试开关；无相机就绪路径由自动化测试夹具验证。

### 2.3 RTTI 反射与稳定化（`runtime/bf1/typeinfo/typeinfo_scanner.cpp`）

| 符号 / 作用 | 唯一 AOB | 实测 Site RVA | 实测 Target RVA | 备注与实测结果 |
|---|---|---|---|---|
| `FirstTypeInfo_Walk` | `48 8B 35 ? ? ? ? 48 8B C6 48 85 F6 0F 84 ? ? ? ? 45 33 E4` | `0x366EC9` | `g_FirstTypeInfo = 0x3764488` | 唯一匹配；5161504 未加壳，CRT `_initterm` 静态构造仍在向 `g_FirstTypeInfo` 头插注册（`0x369E40`）。`probe_typeinfo_list_state` 双采样稳定等待（`count >= 4096` 且连续一致）后构建目录，实测稳定读取完整 **`14477`** 个 TypeInfo；未稳定则 Fail-Closed 不推进 |
| `FirstTypeInfo_Count` | `48 8B 0D ? ? ? ? 33 C0 48 85 C9 74 0D 66 90 48 8B 49 08 FF C0` | `0x367560` | `g_FirstTypeInfo = 0x3764488` | 5161504 `GetTypeInfoCount` 唯一匹配（已移除旧 3779779 条目） |

### 2.4 系统设置、世界与物理查询（`runtime/bf1/settings/`、`runtime/bf1/world/`）

| 符号 / 作用 | 实测 Site RVA | 实测 Target RVA | 本机实测观测 |
|---|---|---|---|
| `SettingsManager_GetSettings` | `0x2ED177` | `g_SettingsManager = 0x3764408`, `getSettings = 0x35B860` | `list_settings` 枚举全部 `82` 项系统设置对象 |
| `ClientGameContext` | `0x2F10FE` | `0x39C62E0` | 主菜单读出有效实例指针、`ClientLevel`（`Levels/Frontend/Frontend`）、`ClientPlayerManager` |
| `ClientGameWorld` | `0x67760E` | `0x37F4740` | 3D Frontend 就绪后读出有效 `ClientGameWorld` 与 `IPhysicsRayCaster`（`+0x30`） |
| `GameRenderer` | `0x1523FF7` | `0x39E3D08` | 有效实例，`vtable[8]` 原始函数 `0x140F69930` |
| `DxRenderer` | `0xBEE98A` | `0x39E45F8` | 读出窗口分辨率 `[1280, 720]` |
| `EntityIterator_Next` | `0x16629A6` | `0x1525600` | `list_entities` 经 `EngineTickPump` 正常执行无异常 |
| `IPhysicsRayCaster::PhysicsRayQuery` | `ClientGameWorld + 0x30` (`vtable[1]`) | — | 3D Frontend 场景显式坐标与相机射线查询均返回 `ok=true` |

### 2.5 相机与渲染钩子（`runtime/bf1/camera/camera_controller.cpp`）

| 符号 / 作用 | 实测 RVA | 变化与适配说明 | 本机实测观测 |
|---|---|---|---|
| `GameRenderer::Render` | `vtable[8]` (`orig=0x140F69930`) | 仅负责渲染帧回调、相机覆写与输入抑制，不再排空 `EngineCommandQueue` | `render_hooked=true`，`eject` 后恢复原槽位 |
| `RenderView::CopyToWorldView` | Callsite `0xABC3A8` -> Target `0xF75600` | `0x140F75600` 直接为函数本体，前 10 字节序言 `48 89 5C 24 08 57 48 83 EC 20`（`mov [rsp+8], rbx; push rdi; sub rsp, 0x20`）；单一路径通过 `InlineHookManager` 安装带 10 字节 EXPECT 校验的可逆内联钩子（已彻底移除旧 `StubHook`） | `world_view_hooked=true`，`camera_override` / `camera_status` / `camera_clear` 均通过，`eject` 后原字节恢复 |

### 2.6 资产与场景组合（`runtime/bf1/assets/`、`runtime/bf1/factory/`）

| 符号 / 作用 | 实测 Site RVA | 实测 Target RVA | 本机实测观测 |
|---|---|---|---|
| `g_MeshSetRegistry` | `0xF585F3` | `0x39E4080` | 3D Frontend 就绪后 `asset_list_meshes` 正常返回驻留 `MeshSet` 与 `MeshVariation` |
| `g_MeshVariationManager` | `0xF5F4C7` | `0x39E3B90` | 同上 |
| `g_ResourceManager` | `0x365D82` | `0x3764478` | `asset_list_superbundles` 枚举 `86` 个 SuperBundle |
| `RM::loadBundle` / `isTicketDone` | `0x2EF7C8` | `0x363250` / `0x363E40` | 唯一匹配解析成功（实际局内按需加载留待 2A 复验） |

---

## 3. 验证状态分级与未验证边界（诚实声明）

| 项目 | 当前结论 | 证据来源 |
|---|---|---|
| `EngineCommandQueue` 单消费者、任务/时间预算、过期跳过、切图代际失效、队列满/关闭 | **自动化测试通过** | `tests/core_tests.cpp` (`engine_command_queue_budget_expiry_and_generation`) |
| `EngineTickPump` 无相机合成夹具（任务排空、规则注册、切图失效、跨线程注销等待在途、可逆关闭） | **自动化测试通过** | `tests/core_tests.cpp` (`engine_tick_pump_synthetic_no_camera_and_unregister`)（**不据此宣称真正无渲染 Headless 可用**） |
| 5161504 标准模式冷启动、RTTI `14477`、Settings `82`、3D Frontend 世界/射线/Mesh/SuperBundle、相机覆写、带合成模组加载与 `eject` 热卸载可逆 | **本机实测通过** | `bf1_no_drm.exe` 实机运行 + 日志 + 卸载后进程存活验证 |
| 局内实机场景（进图、士兵部署后的 `WorldComposer` 删/换/移实体与 Havok 同步、`AssetComposer` 武器/角色部件替换、真实对局切图与窗口最小化持续 Tick） | **待验证（留作 Phase 2A 前置复验）** | 纯 FC 不含进房能力，须在 Phase 2A 接入 LAN 联机进图后逐项实机复验 |
| 跨机 / 公网验证与正式发行授权 | **未验证 / 未授权** | 独立发布审查与跨机拓扑测试尚未执行 |
