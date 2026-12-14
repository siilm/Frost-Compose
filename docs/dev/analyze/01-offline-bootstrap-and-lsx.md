# 01. 离线宿主布局、三段确定性启动与 Origin LSX v3 协议分析

> 本篇总结 Frost Compose 离线运行平台（`launcher/` + `runtime/bf1/lsx/`）的实证逆向成果，说明如何在不修改原版游戏目录、`HKLM` 注册表或依赖外部黑盒 DLL 的前提下实现稳定离线启动与同机多开。

---

## 1. 旧版离线数据包（Datapack）零拷贝目录布局

> 本节仅记录旧宿主。当前实现使用[按安装代复用的宿主与独立实例工作目录](../../architecture.md#15-离线安装与预检datapack-v3)，不再把挂载点写入已安装的数据包。下文具体的授权和文件依赖不能直接外推到其他宿主。

通过对独立宿主目录与只读原版 BF1 目录跨盘符对照实测，确认 Windows 加载器与 Frostbite 3 的精确查找顺序：

1. **配对 `dbdata.dll` 加载顺序**：Windows 优先从 `BF1OFFLINE.exe` **同目录**加载 `dbdata.dll`（实测 `~2 ms`，优先于 `CWD`），无需任何 `LoadLibraryExW` 路径劫持。
2. **`Core/` 目录硬约束**：`Core/Activation64.dll` 内部调用 `GetModuleFileNameW(NULL)` 拼接 `"<exe_dir>\Core\ActivationUI.exe" /SMOID=...`；若 `<exe_dir>\Core` 缺失，激活模块会直接以退出码 `0x186A1 (100001)` 终止进程。
3. **`Data/` 与 `Patch/` 目录硬约束**：Frostbite 3 在引擎初始化阶段按 `<exe_dir>`（而非 `CWD`）查找 `Data\layout.toc`、`Data\initfs_Win32` 与 `Patch\`。
4. **最小合法布局（跨盘符零污染）**：

```text
<datapack_dir>/
├── BF1OFFLINE.exe        # SHA-256 校验通过的离线宿主（EA/DICE 原厂签名）
├── dbdata.dll            # SHA-256 校验通过的配对原件（EA/DICE 原厂签名）
├── datapack.json         # 数据包完整性清单
├── Core  ──[NTFS Junction]──▶ <GameAssetsDir>\Core   (免管理员目录联接，只读访问)
├── Data  ──[NTFS Junction]──▶ <GameAssetsDir>\Data
└── Patch ──[NTFS Junction]──▶ <GameAssetsDir>\Patch
```

- 启动进程时将 `CWD` 设为 `<GameAssetsDir>`，其余运行时辅助 DLL（如 `Extension.Twinkle.Codec_Win64_retail.dll`、`amd_ags_x64.dll`）自动从 `<GameAssetsDir>` 加载。
- 删除联接点务必使用 `cmd /c rmdir <junction>` 或 `RemoveDirectoryW`，**严禁**对联接点执行递归删除。

---

## 2. `dbdata.dll` 边界审计

| 审计维度 | 实测结论 |
|---|---|
| 导出表 | 仅 3 个无名序数导出（Ordinal `#1` `RVA 0x13B0`、`#2` `0xE450`、`#3` `0xE470`），专供 `BF1OFFLINE.exe` 激活校验调用 |
| 导入表 | 仅依赖 `KERNEL32.dll`、`ADVAPI32.dll`（仅 `RegOpenKeyExW` + `RegQueryValueExW`，无写操作）与 `WS2_32.dll`（`inet_pton` + 9 个 TCP 客户端序数） |
| 引擎耦合度 | **零** Frostbite 引擎、渲染、UDP 或第三方模块依赖 |
| 注册表访问 | 与 `BF1OFFLINE.exe` 均仅只读查询 `SOFTWARE\Wow6432Node\Origin` 下的 `ClientPath` |

**进程内注册表虚拟化**：挂接 `RegOpenKeyExW` / `RegQueryValueExW` 等读取入口，对 `Origin\ClientPath` 返回 `C:\Windows\System32\sdiagnhost.exe`，透传其他真实注册表读取，也不会拉起 Origin/EA App 客户端。

---

## 3. `CREATE_SUSPENDED` 三段确定性启动时序

为彻底消除“注入与游戏/激活抢跑”以及早期黑盒补丁的杀父拉子（relaunch）竞态，Frost Compose 采用三段确定性屏障：

| 阶段 | 触发时机 | 核心动作 | 典型实测耗时 |
|---|---|---|---|
| **Stage 0（Pre-Entry）** | `CreateProcessW(..., CREATE_SUSPENDED)` 后、`ResumeThread` 前 | 注入 `fc_runtime.dll` → 启动内核独占 Named Pipe（`FILE_FLAG_FIRST_PIPE_INSTANCE` 防止同管道名双服竞争；显式 `--instance-id` 走独立后缀，未指定且默认管道已被占用时回退 `FrostCompose_<inst_id>`，桌面端按启动输出 `pipe=` 与 `PID` 跟随）→ 绑定动态端口 `127.0.0.1:0` 启动 `NativeLsxServer` → 安装注册表虚拟化与 `WS2_32!connect(127.0.0.1:3216)` 端口重定向 Hook → 置位带启动唯一后缀的 `Stage0Ready` 命名事件 | 热启动 `~10–18 ms` |
| **Stage 1（Unpack Barrier）** | `ResumeThread` 后，等待 Denuvo 解包完成 | 轮询主模块 `.rdata` 出现明文 `ServerAuthoritativeBulletDamage` 后放行；此时 `dbdata.dll` 与 `BF1OFFLINE.exe` 先后连入本地动态 LSX 端口 | `~900–2000 ms` |
| **Stage 2（Engine & Mods）** | 解包完成后 | 解析引擎单例与 `TypeInfo`/`SettingsManager` → 拓扑顺序加载并初始化已启用的 C-ABI 模组与声明式规则 → 进入主菜单稳态（`ClientState = 12`） | 进主菜单总计 `~12–15 s` |

> **关键不变量**：`Stage0Ready < FirstUse(Origin\ClientPath, 127.0.0.1:3216)` 严格成立，从而确保同机多开实例间 LSX 端口、玩家身份（`PersonaId`/`UserId`/`PlayerName`）与 IPC 管道 100% 隔离。

---

## 4. Origin LSX v3 完整线协议与会话密钥推导

### 4.1 传输与分帧
- 纯 TCP（游戏侧固定尝试连接 `127.0.0.1:3216`，由 Stage 0 Hook 重定向至本实例动态端口 `127.0.0.1:<ephemeral_port>`）。
- 帧格式：以 NUL 字节 `\0` 结尾的字符串消息（**无** 4 字节长度头）。

### 4.2 握手与 AES-128-ECB 会话密钥算法
已在 `dbdata.dll`（`0x18005509A..0x18005510A`）及两条真实连接（`CONN#1` + `CONN#2`，共 49 帧）逐比特验证：

1. **固定握手密钥**：`k0 = { 0x00, 0x01, 0x02, ..., 0x0F }`（AES-128-ECB + PKCS#7 填充，输出小写 hex 字符串）。
2. **三步明文握手**：
   - Server → Client：`<Challenge build="release" key="<server_key_32hex>" version="10,5,30,15625" />\0`
   - Client → Server：`<ChallengeResponse response="hex(AES_k0(server_key))" key="<client_key_32hex>" version="3">...</ChallengeResponse>\0`
   - Server → Client：`<ChallengeAccepted response="hex(AES_k0(client_key))" />\0`
3. **会话密钥推导**（取 `ChallengeAccepted` 的 `response` 属性前 2 个 ASCII 字节）：
   ```cpp
   uint16_t raw_seed = (static_cast<uint8_t>(resp[0]) << 8) | static_cast<uint8_t>(resp[1]);
   uint32_t state = static_cast<uint32_t>(raw_seed) + 0x3Du;
   uint8_t session_key[16];
   for (int i = 0; i < 16; ++i) {
       state = state * 214013u + 2531011u; // 标准 MSVC LCG
       session_key[i] = static_cast<uint8_t>((state >> 16) & 0xFFu);
   }
   ```
4. **后续加密通信**：握手完成后，双向所有 XML 消息均编码为 `hex(AES_ECB_PKCS7(session_key, xml_utf8)) + '\0'`。

### 4.3 启动至主菜单完整请求清单（2 条连接、14 个请求）

- **`CONN#1`（`dbdata.dll` / `OriginSDK 10.6.1.1`）**：
  1. `GetConfig(version="3")` → `GetConfigResponse`
  2. `GetProfile(index="0")` → `GetProfileResponse`（下发参数化 `PersonaId`、`UserId`、`Persona` 玩家名）
  3. `GetSetting(SettingId="IS_IGO_ENABLED")` → `"false"`
  4. `RequestLicense(UserId, RequestTicket, TicketEngine="0")` → `RequestLicenseResponse(License="<2184 chars>")`
- **`CONN#2`（`BF1OFFLINE.exe` / `OriginSDK 9.12.2.7`）**：
  1. `GetConfig`、`GetProfile`、`GetSetting("IS_IGO_ENABLED")`
  2. `GetGameInfo("FREETRIAL")` → `"false"`
  3. `GetGameInfo("LANGUAGES")` → `"ar_SA,en_US,ko_KR,zh_CN,zh_TW,de_DE,es_ES,es_MX,fr_FR,it_IT,ja_JP,pl_PL,pt_BR,ru_RU"`
  4. `GetSetting("ENVIRONMENT")` → `"production"`、`GetSetting("IS_IGO_AVAILABLE")` → `"false"`
  5. `GetAllGameInfo` → `GetAllGameInfoResponse`（`DisplayName="Battlefield 1"`, `FullGamePurchased="true"`, `FreeTrial="false"` 等）
  6. `IsProgressiveInstallationAvailable` → `Available="false"`
  7. `GetInternetConnectedState` → `connected="1"`

### 4.4 机器绑定 `<GameToken>` 边界
- `RequestLicense` 所需的 2184 字符 `<GameToken>` 仅在本机私有用户数据目录中读取（绝不放入游戏目录或 `.fcdatapack`，绝不落盘明文账号密码）。
- 只要本机存在有效 `<GameToken>` 缓存，即可在完全断网环境下无限次离线启动与同机多开。
