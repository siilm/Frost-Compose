# 原生 C11 ABI（`fc_sdk.h` v4）开发指南

> 头文件：[`docs/dev/api/native/fc_sdk.h`](./api/native/fc_sdk.h)（同步自 [`runtime/sdk/fc_sdk.h`](../../runtime/sdk/fc_sdk.h)）
> 常量与结构体大小在构建测试中通过 [`tests/sdk_c11_check.c`](../../tests/sdk_c11_check.c) 进行编译期静态断言验证。

---

## 1. ABI 边界规则

- 纯 **C11 兼容**（可在 `.c` 或 `.cpp` 中包含，边界上严禁传递 `std::string`、`std::vector`、C++ 异常或跨模块堆指针）。
- 当前版本 **`FC_SDK_ABI_VERSION = 4u`**、**`FC_SDK_MANIFEST_SCHEMA_VERSION = 4u`**（Frost Compose `0.3.0` 要求严格匹配 ABI v4，不接受旧版本）。
- 所有带版本结构体均以 `uint32_t struct_size;` 和 `uint32_t abi_version;` 开头。
- 模组 DLL 导出以下两个 C 符号（使用 `FC_MOD_EXPORT` 宏）：

```c
#include "fc_sdk.h"

FC_MOD_EXPORT FcResult fc_mod_init_v4(const FcHostApi* host);
FC_MOD_EXPORT void     fc_mod_shutdown(void);
```

### 标准入口校验模板

```c
static const FcHostApi* g_host = NULL;

FC_MOD_EXPORT FcResult fc_mod_init_v4(const FcHostApi* host) {
    if (!host) return FC_ERR_INVALID_ARG;
    if (host->abi_version != FC_SDK_ABI_VERSION) return FC_ERR_ABI_MISMATCH;
    if (host->struct_size < sizeof(FcHostApi)) return FC_ERR_BUFFER_TOO_SMALL;
    g_host = host;
    /* 在此处同步占领资源、安装 Hook、注册逻辑 Tick 或渲染回调 */
    return FC_OK;
}
```

---

## 2. 状态码、模式与生命周期枚举

### 2.1 `FcResult`
| 枚举 | 值 | 含义 |
|---|---|---|
| `FC_OK` | `0` | 成功 |
| `FC_ERR_INVALID_ARG` | `-1` | 参数无效或空指针 |
| `FC_ERR_ABI_MISMATCH` | `-2` | `abi_version` 不匹配 |
| `FC_ERR_NOT_INITIALIZED` | `-3` | 宿主子系统尚未就绪 |
| `FC_ERR_NOT_FOUND` | `-4` | 目标地址/资源未找到 |
| `FC_ERR_AMBIGUOUS` | `-5` | 模式扫描匹配不唯一 |
| `FC_ERR_MEMORY_READ` | `-6` | 内存安全读取失败 |
| `FC_ERR_BUFFER_TOO_SMALL` | `-7` | `struct_size` 或缓冲区过小 |
| `FC_ERR_BUSY` | `-8` | 资源忙/锁定中 |
| `FC_ERR_CONFLICT` | `-9` | 未豁免资源或 Hook 冲突 |
| `FC_ERR_YIELDED` | `-10` | 探测后主动退让 |
| `FC_ERR_UNSUPPORTED` | `-11` | 当前运行形态或宿主不支持该能力 |
| `FC_ERR_IO` | `-12` | 外置状态目录或文件 I/O 失败（不回退写载荷树） |
| `FC_ERR_INTEGRITY` | `-13` | 资产或数据完整性校验失败 |
| `FC_ERR_INTERNAL` | `-99` | 内部异常 |

### 2.2 `FcAccessMode`、`FcModRuntimeState`、`FcModDataKind` 与 `FcTickSource`
- `FcAccessMode`：
  - `FC_ACCESS_OBSERVE = 0`
  - `FC_ACCESS_LAYER = 1`（可用于 `hook_inline` 优先级链式挂接）
  - `FC_ACCESS_LEASE = 2`
  - `FC_ACCESS_REPLACE = 3`（用于独占资源/独占 Hook）
- `FcModRuntimeState`：
  - `FC_MOD_STATE_ACTIVE = 0`
  - `FC_MOD_STATE_PARTIAL = 1`
  - `FC_MOD_STATE_YIELDED = 2`
  - `FC_MOD_STATE_CONFLICT_BLOCKED = 3`
  - `FC_MOD_STATE_FAILED = 4`
  - `FC_MOD_STATE_OUTDATED = 5`
  - `FC_MOD_STATE_AUDIT_BLOCKED = 6`
  - `FC_MOD_STATE_INCOMPATIBLE_HOST = 7`
  - `FC_MOD_STATE_PROFILE_SKIPPED = 8`
  - `FC_MOD_STATE_ASSET_MISSING = 9`
- `FcModDataKind`：`FC_MOD_DATA_ROOT = 0`、`FC_MOD_DATA_CONFIG = 1`、`FC_MOD_DATA_LOGS = 2`、`FC_MOD_DATA_CACHE = 3`、`FC_MOD_DATA_WORKSPACE = 4`。
- `FcTickSource`：`FC_TICK_SOURCE_NONE = 0`、`FC_TICK_SOURCE_ENGINE = 1`、`FC_TICK_SOURCE_SYNTHETIC = 2`。

---

## 3. `FcHostApi` 服务表详细参考

### 3.1 基础日志与视角控制（ABI v1+）
- `void log_info(const char* mod_name, const char* message)`  
  输出结构化日志到宿主日志系统（默认 `logs/fc_runtime.log`）。
- `FcResult get_camera_pose(FcCameraPose* out_pose)`  
  调用前须初始化 `out_pose->struct_size = sizeof(FcCameraPose); out_pose->abi_version = FC_SDK_ABI_VERSION;`。
- `FcResult set_camera_override(const FcCameraPose* pose)` / `FcResult clear_camera_override(void)` / `uint32_t is_camera_override_active(void)`  
  同时作用于游戏 UI/HUD 视图与 3D 渲染世界视图；模块卸载时应确保调用 `clear_camera_override()`。
- `FcResult set_input_suppressed(uint32_t suppressed)`  
  可逆地抑制游戏窗口玩家输入（例如激活自由视角漫游时设为 `1`，关闭时设回 `0`）。

### 3.2 引擎帧回调与世界查询（ABI v1+）
- `uint64_t register_frame_callback(FcFrameCallback fn, void* user_data)` / `FcResult unregister_frame_callback(uint64_t callback_id)`  
  可在 `fc_mod_init_v4` 注册。渲染服务就绪后，`GameRenderer` 每帧调用 `void fn(float dt_seconds, void* user_data)`；没有渲染回调时不要依靠它推进逻辑。返回值 `0` 表示注册失败。
- `FcResult get_local_player_pos(float out_pos[3])`  
  **必须在引擎帧回调线程内调用**。
- `FcResult raycast(const float from[3], const float to[3], int32_t flags, FcRayCastHit* out_hit)`  
  **必须在引擎帧回调线程内调用**（底层触发 Havok 物理射线检测）。调用前设置 `out_hit->struct_size` 与 `out_hit->abi_version`。
- `void* get_game_window(void)`  
  返回主游戏窗口 `HWND`（转换为 `HWND` 使用）。

### 3.3 启动仲裁、中心 Inline Hook 与 Probe-then-Claim（ABI v4）
使用前须先判断 `host->abi_version == FC_SDK_ABI_VERSION && host->struct_size >= sizeof(FcHostApi)`。

1. **资源占领与释放**
   ```c
   FcConflictInfo conflict = { sizeof(FcConflictInfo), FC_SDK_ABI_VERSION };
   FcResult rc = host->claim_resource("my-mod", "cap:bf1.offline_host",
                                      FC_ACCESS_REPLACE, -10, &conflict);
   if (rc == FC_ERR_CONFLICT) {
       host->log_info("my-mod", conflict.detail);
       return rc; // 宿主将自动回滚本模组已登记资源与 Hook
   }
   ```
   - 在 `fc_mod_shutdown()` 中调用 `host->release_resource("my-mod", ...)` 成对释放。
   - **重要原则**：即便某些底层 Hook 需等待延迟加载的系统/引擎 DLL（如在运行时触发点再挂载），也应在 `fc_mod_init_v4()` 阶段先用逻辑资源键同步占位。

2. **中心 W^X 近址 Inline Hook (`hook_inline` / `unhook_inline`)**
   ```c
   FcResult hook_inline(
       const char*     mod_id,
       uint64_t        target_va,
       void*           detour_fn,
       void**          out_trampoline,
       const uint8_t*  expect_bytes, // 可为 NULL；建议提供前导字节做 EXPECT 校验
       size_t          expect_len,
       uint32_t        access_mode,  // FC_ACCESS_LAYER (可链式共存) 或 FC_ACCESS_REPLACE (独占)
       int32_t         priority,     // 仅 FC_ACCESS_LAYER 下决定链式调度次序，数值越小越靠外层/先执行
       uint64_t*       out_hook_id,
       FcConflictInfo* out_conflict
   );
   ```
   - 宿主为每次安装（含链式追加）分配独立的近址双页跳板。代码页在发布前一次性从 RW 切换为 RX 并刷新指令缓存，后续仅更新独立 RW 页中的指针槽。宿主负责外部字节完整性审计。
   - 使用 `FC_ACCESS_LAYER` 在同一函数地址安装多层 Hook 时，允许非 LIFO 移除入口，但不保证在途调用已返回。

3. **启动探测与状态报告**
   - `uint32_t is_mod_enabled(const char* mod_id)`：探测另一模组是否启用。
   - `uint32_t is_resource_claimed(const char* resource_key, char* out_owner_buf, size_t out_owner_cap)`：探测资源当前是否已被在先模组占位。
   - `FcResult set_mod_runtime_state(const char* mod_id, FcModRuntimeState state, const char* reason)`：当探测到可退让或部分降级场景时显式汇报 `FC_MOD_STATE_PARTIAL` 或 `FC_MOD_STATE_YIELDED`。

### 3.4 平台通用原语（ABI v4）

1. **模组私有 IPC 路由（`register_ipc_handler` / `unregister_ipc_handler`）**
   - 注册到命名空间 `mod:<mod_id>.<method_name>`，桌面端 Tier-2 WPF UI 可直接通过 `ModConfigContext.InvokeModIpcAsync(methodName, params)` 实时双向通信。
   - 模组卸载或 `fc_mod_init_v4()` 失败回滚时，宿主自动清空该模组注册的全部 IPC 路由。
2. **客观审计清单与确定性 SHA-256 指纹（`get_loaded_mods_manifest`）**
   - `get_loaded_mods_manifest(records, capacity, sizeof(FcModAuditRecord), &count)`；只查询数量时传 `NULL, 0`，仍须传入正确记录尺寸。
   - 返回每个已启用模组的 `FcModAuditRecord`（含 `FcNetworkTier`、`package_sha256[32]`、`gameplay_config_sha256[32]` 以及 ABI v4 共享外部资产摘要 `shared_assets_sha256[32]`）。
3. **通用 RTTI 与 `SettingsManager` 反射查询**
   - `find_type_info(type_name, &FcTypeInfoView)` / `find_type_field(type_name, field_name, &FcFieldInfoView)`
   - `get_settings_object(settings_type_name, &void*)`（基于 SEH 遍历 `g_SettingsManager`，获取任意活跃 `SystemSettings` 实时实例指针）。
4. **安全引擎线程短任务派发（`enqueue_engine_task`）**
   - 从 IPC 或后台线程向 GameLoop 派发短任务，不能在 GameLoop 内同步等待自身。异步返回 `FC_OK` 仅表示接受任务，切图或卸载可能取消未执行的任务。
   - 同步调用的超时限制等待开始执行的时间；已开始的回调需返回后才能释放 `user_data`。回调须位于注册的模组 DLL 中。

### 3.5 渲染解耦 Tick、外置状态与已声明资产（ABI v4 / Frost Compose `0.3.0`）

1. **引擎逻辑周期回调（`register_tick_callback` / `unregister_tick_callback`）**
   - 由 `EngineTickPump` 在引擎主逻辑循环中驱动，不依赖相机或 `RenderReady`；`register_frame_callback` 仅用于渲染相关回调。
   - 模组卸载或回滚时自动注销该 DLL 所属的逻辑回调并等待在途调用退出。
2. **外置可写目录解析（`get_mod_data_dir`）**
   - 按 `FcModDataKind` 返回 `<launcher>/mods-data/<mod_id>/` 下对应目录（`ROOT` 与 `CONFIG` 均指向该目录，另有 `logs` / `cache` / `workspaces/<instance_id>`）。
   - 目标不可写或创建失败时返回 `FC_ERR_IO`，绝不回退到只读的 `mods/<id>/` 或游戏目录。
3. **已声明外部资产只读路径解析（`resolve_declared_asset_path`）**
   - 按模组在 `mod.json` `external_assets[]` 中声明的 `asset_id` 查验 `shared_assets/<asset_id>/<sha256>/` 的可信记录与文件身份（异常或变更时自动全量重验），返回只读载荷路径；未声明或缺失返回 `FC_ERR_NOT_FOUND`，完整性校验失败返回 `FC_ERR_INTEGRITY`。
4. **刷新配置快照（`refresh_mod_config_snapshot`）**
   - 在配置覆盖更新后重新计算并发布该模组的有效 `GameplayConfigHash`（桌面端亦可经同名 IPC 方法触发）。
5. **扩展 `FcRuntimeInfo`**：`fc_runtime_get_info()` 返回 `host_build`、`host_profile`、`runtime_profile`、`instance_id`、`render_ready`、`engine_ready`、`mods_ready`、`tick_source` 与 `pending_engine_tasks`。

---

## 4. `fc_mod_init_v4()` 失败自动回滚与附加运行库 API

- 若 `fc_mod_init_v4()` 返回任何非 `FC_OK` 值：宿主自动回滚该模组通过 `claim_resource` 与 `hook_inline` 登记的所有条目，将诊断状态标为 `ConflictBlocked` / `Yielded` / `Failed` 。已发布过原生 Hook 时，相关代码保留至进程退出。
- 仅识别版本化初始化符号，旧导出不会进入初始化。DLL 入口不得执行模组业务逻辑。传入的 `FcConflictInfo` 必须初始化尺寸与 ABI。
- Tick / Frame 回调抛出 C++ 异常时会被禁用，IPC 返回错误。原生 Hook 不具备通用返回边界；移除入口后，模组负责等待在途调用并在退出时清理私有状态。注册过原生 Hook 的实例返回 `FC_ERR_UNSUPPORTED`，请退出游戏。
- 导出给进程内辅助查询的附加函数：
  - `fc_runtime_get_info(FcRuntimeInfo* out_info)`
  - `fc_runtime_request_exit(void)` 是独立的可选导出。用 `GetProcAddress` 探测；只在 `server` 请求由引擎循环退出进程，`FC_OK` 表示请求已受理，`standard` 返回 `FC_ERR_UNSUPPORTED`。受管子进程退出后守护器等待手动重启。
  - `fc_runtime_request_unload(void)` 请求异步卸载整个运行时，仅供调试。离线服务也会停止，不能保证游戏继续运行。正常结束会话请退出游戏；关闭启动器不等于卸载运行时。

---

## 5. 编译与产物自检（MinGW-w64 UCRT64）

```powershell
# C++20 模组编译示例
g++ -std=c++20 -m64 -O2 -DNDEBUG -DUNICODE -D_UNICODE -Wall -Wextra -Werror `
    -shared -Ipath\to\docs\dev\api\native src\mod_main.cpp `
    -static-libgcc -static-libstdc++ -Wl,-Bstatic -lstdc++ -lwinpthread -Wl,-Bdynamic `
    -o fc_mod_example.dll

# 检查导出符号与导入表（绝不允许出现 libstdc++ / libgcc / libwinpthread）
objdump -p fc_mod_example.dll | Select-String "DLL Name:|fc_mod_init_v4|fc_mod_shutdown"
```

> 纯 C11 模组可使用：`gcc -std=c11 -O2 -Wall -Wextra -Werror -shared -static -static-libgcc -mcrtdll=ucrtbase ...`。
