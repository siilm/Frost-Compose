# Frost Compose 模组开发套件与文档中心（`docs/dev/`）

> **适用版本**：Frost Compose 0.3.0（Battlefield 1 Build `5161504` / Windows x64 / Frostbite 3）· C11 ABI v4 + Manifest v4 + `.NET 10` WPF
> **配套 API 目录**：[`docs/dev/api/`](./api/)

本目录面向 **Frost Compose 外部模组开发者**，集中存放独立的模组开发技术文档与可分发配套 API（C/C++ 头文件与 `.NET 10` UI 契约项目），无需耦合 Frost Compose 内部源码或修改游戏原始文件即可构建完整模组包（`.fcmod` 或 `mods/<mod-id>/`）。

---

## 1. 目录结构

```text
docs/dev/
├── README.md                                  # 本总览与快速起步清单
├── manifest-v2.md                             # mod.json v4 清单格式、外置状态、独立资产与冲突仲裁契约
├── native-c-abi.md                            # 原生 C11 ABI（fc_sdk.h v4）开发与 Hook 手册
├── declarative-rules.md                       # 零代码声明式规则（rules/*.json）与资产覆写规范
├── ui-plugins.md                              # Tier-1 config_schema 与 Tier-2 WPF UI 插件（含深浅主题与滚轮规范）
├── ipc-reference.md                           # Named Pipe (\\.\pipe\FrostCompose) JSON-RPC 2.0 参考
├── analyze/                                   # BF1 (Frostbite 3) 实证逆向分析与底层机制速查
│   ├── README.md                              # 基线指纹、文档导航与通用开发避坑纪律
│   ├── 01-offline-bootstrap-and-lsx.md        # 离线数据包布局、三段启动时序与 Origin LSX v3 协议
│   ├── 02-engine-reflection-and-settings.md   # TypeInfo/SettingsManager 反射、核心设置与 CString 红线
│   ├── 03-client-state-machine-and-server-lifecycle.md # Client 状态机、建房/直连序列与服务端生命周期
│   └── 04-udp-socket-abi-and-ghost-bitstream.md        # MSVC x64 UDP Socket 虚表 ABI 与 Ghost 比特流约束
└── api/                                       # 配套开发 API（可直接复制到独立模组仓库使用）
    ├── native/
    │   └── fc_sdk.h                           # 与 runtime/sdk/fc_sdk.h 同步的纯 C11 ABI v4 头文件
    └── dotnet/
        └── FrostCompose.ModUI.Contracts/      # Tier-2 自定义配置界面 .NET 10 WPF 契约项目
            ├── FrostCompose.ModUI.Contracts.csproj
            ├── IModConfigProvider.cs
            └── ModManifest.cs
```

---

## 2. 配套 API 说明（`docs/dev/api/`）

| 配套 API | 路径 | 同步源（框架内部唯一真源） | 用途与集成方式 |
|---|---|---|---|
| **Native C11 SDK** | [`api/native/fc_sdk.h`](./api/native/fc_sdk.h) | [`runtime/sdk/fc_sdk.h`](../../runtime/sdk/fc_sdk.h) | 纯 C11 头文件（零 C++ STL / 引擎内部头依赖），复制到模组工程并 `#include "fc_sdk.h"`，导出 `fc_mod_init_v4` 与 `fc_mod_shutdown`。 |
| **WPF UI 契约库** | [`api/dotnet/FrostCompose.ModUI.Contracts/`](./api/dotnet/FrostCompose.ModUI.Contracts/) | [`app/FrostCompose.ModUI.Contracts/`](../../app/FrostCompose.ModUI.Contracts/) | `.NET 10 (net10.0-windows, x64)` 类库项目。模组 UI 插件通过 `<ProjectReference>` 引用并设置 `<Private>false</Private>` 与 `<ExcludeAssets>runtime</ExcludeAssets>`，由启动器宿主在运行时隔离加载。 |

> **同步约定**：`docs/dev/api/` 下的文件与框架内核源码保持字节级一致；框架内升级 ABI 或 UI Contracts 时应同步更新本目录。

---

## 3. `.fcmod` 原生包形态与四大载荷

Frost Compose **不使用** `.fbmod` 差分格式或 `dinput8.dll` 代理劫持，所有模组均采用统一的自描述包形态：

```text
<mod-id>.fcmod  （标准 Zip 归档，解压至只读的 mods/<mod-id>/）
├── mod.json                    # [必需] 唯一清单与冲突契约（schema_version = 4）
├── defaults/config.json        # [可选] 只读默认配置（用户覆盖写入 <launcher>/mods-data/<id>/）
├── runtime/<my_mod>.dll        # [载荷 1: Code]   原生 x64 C-ABI v4 动态库
├── rules/*.json                # [载荷 2: Rules]  零代码世界/资产规则
├── assets/...                  # [载荷 3: Assets] 原生资产覆盖载荷（与 mod.json assets[] 绑定）
└── ui/                         # [载荷 4: UI]     Tier-2 自定义 .NET 10 WPF 配置插件
    ├── MyMod.UI.dll
    └── MyMod.UI.deps.json
```

### 选型速查
- **仅修改场景物件 / 替换武器网格**：使用 `rules/*.json` + `mod.json`（零编译、可静态分析冲突）。参考 [declarative-rules.md](./declarative-rules.md)。
- **只需简单表单配置**：在 `mod.json` 中填写 `config_file` + `config_schema`（Tier-1）。参考 [ui-plugins.md](./ui-plugins.md)。
- **需要引擎级 Hook / 世界采样 / 帧回调 / 自定义行为**：编写 C/C++ DLL 接入 [`fc_sdk.h`](./api/native/fc_sdk.h)。参考 [native-c-abi.md](./native-c-abi.md)。
- **需要预设管理器 / 联动控件 / 独立弹窗 / 实时 IPC 调试**：实现 [`IModConfigProvider`](./api/dotnet/FrostCompose.ModUI.Contracts/IModConfigProvider.cs)（Tier-2）。参考 [ui-plugins.md](./ui-plugins.md) 与 [ipc-reference.md](./ipc-reference.md)。
- **需要查阅 BF1 底层状态机、反射布局、MSVC x64 虚表 ABI 或离线 LSX/UDP 联机避坑**：参考 [`analyze/README.md`](./analyze/README.md)。

---

## 4. 不可违背的开发约束

1. **禁止修改 BF1 原始磁盘文件**：所有逻辑、VFS 重定向、配置生成均不得破坏游戏本体目录原始文件，卸载/退出时必须 100% 可逆。
2. **禁止硬编码其他模组 ID 在框架内核中**：模组间协作、互斥或退让必须声明在各自的 `mod.json`（`depends` / `conflicts` / `compatible_with` / `load_after`）或运行期通过 `FcHostApi` 探测与仲裁。
3. **零外部运行时 DLL 泄漏**：MinGW-w64 UCRT64 编译出的原生 DLL 必须静态链接运行库（`-static-libgcc -static-libstdc++ -Wl,-Bstatic -lstdc++ -lwinpthread` 或 `-mcrtdll=ucrtbase`），使用 `objdump -p` 确认导入表不含 `libstdc++-6.dll`、`libgcc_s_*.dll`、`libwinpthread-1.dll`。
4. **启动期最晚暴露冲突**：逻辑资源与 Hook 键必须在 `fc_mod_init_v4()` 同步占领（`claim_resource` / `hook_inline`）；发生未豁免独占冲突应返回 `FC_ERR_CONFLICT`，由宿主自动回滚并展示给用户。

参阅[便携数据管理](../portable-state.md)了解显式迁移、共享仓与只读边界。
