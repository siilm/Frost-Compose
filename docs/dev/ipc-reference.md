# Named Pipe IPC 协议参考（`\\.\pipe\FrostCompose`）

> 服务端实现：[`runtime/runtime_host.cpp`](../../runtime/runtime_host.cpp)  
> C# 客户端示例：[`app/FrostCompose.App/Services/FrostIpcClient.cs`](../../app/FrostCompose.App/Services/FrostIpcClient.cs)

桌面启动器、Tier-2 模组 UI 插件（通过 `ModConfigContext.SendIpcAsync`）或外部诊断工具均可通过 Named Pipe 与注入后的 `fc_runtime.dll` 实时通信。

---

## 1. 传输帧与线程约定

- **管道名称**：`\\.\pipe\FrostCompose`
- **消息帧格式**：`[4 字节小端 uint32 长度 N] + [N 字节 UTF-8 JSON-RPC 2.0 载荷]`
- **单条消息上限**：`4 MiB`（`4 * 1024 * 1024` 字节）
- **线程安全保证**：IPC I/O 运行在后台线程；所有涉及 `GameWorld`、实体遍历与 `PhysicsRayQuery` 的方法均会先进入引擎安全队列，等待 `GameRenderer` 帧钩子排空后返回结果，不会在 IPC 线程直接解引用引擎对象。
- **单次短连接设计**：建议每次 RPC 调用使用短连接并串行化，避免长期占死管道句柄导致 CLI 工具阻塞。

### 请求 / 响应示例
```json
// Request
{ "jsonrpc": "2.0", "id": 1, "method": "status", "params": {} }

// Success Response
{ "jsonrpc": "2.0", "id": 1, "result": { "version": "...", "pid": 12345 } }

// Error Response
{ "jsonrpc": "2.0", "id": 1, "error": { "code": -32000, "message": "..." } }
```

---

## 2. 已注册方法一览

### 2.1 宿主状态与模组生命周期
| 方法名 | 参数 (`params`) | 返回内容 |
|---|---|---|
| `ping` | `{}` | `{ pong, version, pid }` |
| `status` | `{}` | 宿主版本号、游戏模块路径/SHA256/`TimeDateStamp`、`image_base`、`active_hooks`、`loaded_mods`、`rtti_type_count`、`log_path` 等 |
| `get_mod_diagnostics` | `{}` | 每个模组的五态生命期（`active`/`partial`/`yielded`/`conflict_blocked`/`failed`）、已占领资源、加载顺序与 `conflicts[]` 快照 |
| `list_mods` | `{}` | 当前已加载原生 DLL 模组列表 `{ count, mods: [{ name, path }] }` |
| `refresh_mod_config_snapshot` | `{ mod_id }` | 只刷新同步配置摘要，不重新加载模组或替换载荷身份 |
| `request_exit` | `{}` | 仅 `server`，通过 GameLoop 请求退出；`exiting:true` 表示已接受，进程退出另行确认。`fc_server` 观察到主动退出后进入 `waiting_for_restart`，可用 `ctl restart` 拉起新实例 |
| `unload` | `{}` | 调试用。Dedicated 或曾发布模组原生 Hook 时拒绝卸载，应退出游戏 |

模组集合在启动时确定。安装、更新、移除及启用状态变更在下次启动生效，不提供按路径加载或单独卸载 DLL 的 IPC。

### 2.2 RTTI、世界观测与物理射线
| 方法名 | 参数 (`params`) | 说明 |
|---|---|---|
| `probe_rtti` | `{}` | 触发扫描 `FirstTypeInfo` 并汇总关键类型 |
| `dump_typeinfo` | `{ output? }` | 导出全量 RTTI 目录至 JSON（默认 `dumps/bf1_typeinfo.json`） |
| `world_status` | `{}` | 返回当前 `ClientGameContext` / `ClientLevel` / `GameWorld` 状态与相机 FOV/位姿 |
| `list_entities` | `{ class?, max? }` | 枚举指定 Frostbite RTTI 类的实体列表（默认 `class="ClientSoldierEntity"`, `max=128`，上限 `1024`） |
| `raycast` | `{ from_x, from_y, from_z, to_x, to_y, to_z, flags? }` 或 `{ max_distance?, flags? }` | 未传显式端点时从当前相机位置向前方执行 Havok `PhysicsRayQuery` |
| `inspect_nearby` | `{ x?, y?, z?, radius?, max?, include_smg? }` | 检视原点附近实体与 `StaticModelGroup` 构件（默认 `radius=25`, `max=48`, `include_smg=true`） |
| `list_loaded_meshes` | `{ filter?, max? }` | 列出当前世界已加载的场景网格（`max` 上限 `512`） |

### 2.3 相机与世界/资产动态规则
| 方法名 | 参数 (`params`) | 说明 |
|---|---|---|
| `camera_status` | `{}` | 返回相机覆写与输入抑制当前状态 |
| `camera_override` | `{ x?, y?, z?, yaw?, pitch?, fov?, suppress_input? }` | 覆写游戏相机位姿（未传分量保留当前值） |
| `camera_clear` | `{}` | 清除相机覆写并自动恢复输入 |
| `world_rule_add` | `{ action, class?, match_asset?, replace_asset?, x?, y?, z?, radius?, dx?, dy?, dz?, to_x?, to_y?, to_z?, apply_now? }` | 动态追加世界规则并可立即应用 |
| `world_rule_list` / `world_apply_rules` / `world_restore` | `world_restore` 支持 `{ clear_rules? }` | 列举、应用与还原世界改动 |
| `asset_list_meshes` | `{ filter?, ... }` | 列举游戏内可用网格资产 |
| `asset_inspect_soldier` | `{}` | 检视当前本地士兵武器与部件定制信息 |
| `asset_replace_weapon` | `{ weapon?, view?, target, allow_cross_type? }` | 运行时替换武器网格 |
| `asset_replace_soldier_part` | `{ match?, index?, target, allow_cross_type? }` | 运行时替换士兵部位网格 |
| `asset_add_soldier_part` | `{ target, allow_cross_type? }` | 运行时附加士兵部件网格 |
| `asset_restore` | `{}` | 还原全部资产覆写 |
| `asset_list_superbundles` / `asset_list_mounted_superbundles` / `asset_mount_superbundle` / `asset_load_bundle` | `{ filter? }` / `{ name }` / `{ bundle, allow_level_bundle? }` | SuperBundle / Bundle 只读状态查询与按需装载 |
| `asset_rule_add` / `asset_rule_list` / `asset_rule_clear` / `asset_apply_rules` | `{ kind, match?, view?, target, index?, allow_cross_type?, apply_now? }` | 动态管理并应用 `asset_rules` |
| `list_settings` | `{ filter? }` | 列举 `g_SettingsManager` 中全部活跃 `SystemSettings` 实时实例与字段数（v0.2） |
| `inspect_settings` | `{ name }` | 通过 `TypeInfo` 反射只读导出指定 `SystemSettings` 实时字段值（v0.2） |
| `mod:<mod_id>.<method>` | 任意 JSON 对象 | 路由至模组通过 `FcHostApi::register_ipc_handler` 注册的私有处理器（v0.2） |
