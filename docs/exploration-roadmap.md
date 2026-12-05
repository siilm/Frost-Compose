# Frost Compose — 探查与验证 Roadmap（实验阶段）

> **原则**：先打地基、先拿实证、后做封装。每一个里程碑都必须以**在真实 BF1 进程中可复现的实测结果**作为验收标准；**桌面 GUI、第一方正式 Mod、公开 Mod 开发文档**全部后置至地基（M0–M3）跑通后再启动。

---

## 总览

| 阶段 | 核心主题 | 验证的框架能力 | 状态 |
|---|---|---|---|
| **M0** | 仓库骨架、安全注入与 RTTI 反射 | 零冲突载入、日志/SEH 保护、`FirstTypeInfo` 全量导出 | 已完成（实机验证通过） |
| **M1** | 世界实体观测与相机接管 | 人物/载具位置与状态实时读取、FreeCam 矩阵与输入接管、射线拾取 | 已完成（局内实机验证通过） |
| **M2** | 地图组件删除与替换 | `WorldComposer` 声明式删改/位移/仅去碰撞/同关卡资产热替换、Client+Server 双物理世界同步 | 已完成（局内实机验收通过） |
| **M3** | 人物 / 枪械模型替换 | L1 实时武器/部位模型替换 + L2 运行期 SuperBundle 挂载与独立 `_bpb` 按需流式加载 | 已完成（局内实机验收通过） |
| **M4** | **工程化与生态建设** | `.NET 10 WPF` 桌面控制台（已完成）→ 插件框架文档与公开 SDK / 标准 Mod（下一步） | 进行中（UI 已完成） |

---

## M0：核心骨架、安全引导与 BF1 RTTI 探针

### 目标
在不修改任何游戏原始文件、不抢占 `dinput8.dll` 的前提下，把 `fc_runtime.dll` 稳定送入 BF1 进程，并拿回寒霜引擎最核心的地图——**运行时完整 `TypeInfo` 反射表**。

### 关键任务
1. **构建与仓库骨架**：建立 `runtime/core`、`runtime/bf1`、`runtime/sdk`、`launcher` 最小编译链路（C++20 x64）。
2. **独立引导器（`launcher/`）**：实现干净的 DLL 注入与卸载验证（支持附着已运行进程或拉起进程注入）。
3. **内核基建**：
   - 带掩码的 AOB 特征码扫描器；
   - 文件 + 控制台诊断日志；
   - SEH 异常安全读封装（防止探针误读导致整机闪退）；
   - 最小 Named Pipe 心跳（`ping` / `status`），为后续调试命令打通通道。
4. **首个逆向突破**：定位 `bf1.exe` 中的 `FirstTypeInfo`，遍历导出所有 `TypeInfo` / `ClassInfo` / `FieldInfo` 到本地 JSON，确认关键类名（`ClientSoldierEntity`、`ClientVehicleEntity`、`StaticModelGroupEntityData`、`SoldierWeaponUnlockAsset` 等）均可被动态索引。

### 验收标准（Exit Criteria）
- [x] `fc_runtime.dll` 注入 BF1 后游戏可正常进主菜单与进图，零崩溃；退出或卸载无残留。
- [x] 成功导出 BF1 完整 `TypeInfo` 反射清单（实测 14,473 个类型、6,012 个类、18,459 个字段），且 AOB 特征码扫描唯一命中（`FirstTypeInfo_Walk`, `match_count == 1`）。
- [x] 二进制指纹与已验证特征码全部登记至 [reverse-engineering-notes.md](./reverse-engineering-notes.md)。

---

## M1：运动实体观测与 FreeCam 底层探查

### 目标
证明框架能够**实时读懂战场动态状态**，并能**干净接管相机与输入**，同时为 M2 提供“飞过去指哪查哪”的场景探查利器。

### 关键任务
1. **世界入口与实体遍历（`runtime/bf1/world/`）**：
   - 通过特征码定位 `ClientGameContext`、`ClientPlayerManager`、`ClientLevel`、`GameWorld`；
   - 验证寒霜 `EntityIterator` 按 `ClassInfo*` 枚举场上全部 `ClientSoldierEntity` 与 `ClientVehicleEntity`；
   - 验证读取每个实体的世界矩阵（位置/朝向）、血量、阵营、存活状态与载具关联。
2. **相机接管与输入拦截（`runtime/bf1/camera/`）**：
   - 定位 `GameRenderer` / `RenderView` 相机更新链路，挂接 Hook Hub 实现视角矩阵与 FOV 覆写；
   - 挂接输入拦截点，验证开启 FreeCam 时键鼠仅控制镜头，角色不随之移动或误开火；
   - 验证切换进出 FreeCam、切图/结算重置后无视角卡死或崩溃。
3. **物理射线拾取**：
   - 定位并封装 `IPhysicsRayCaster::PhysicsRayQuery`，验证从相机中心发射射线能返回精确 3D 命中坐标与被命中实体指针/类型名。

### 验收标准（Exit Criteria）
- [x] 在局内可通过诊断命令或 IPC 实时拉取全部人物与载具的坐标、血量、状态与资产名（实测 `MP_Amiens` `ClientSoldierEntity` / `ClientVehicleEntity` / `ClientStaticModelEntity` 精确 3D 坐标与血量，零崩溃）。
- [x] 可随时快捷键（`Insert`）或 IPC 开关相机接管，自由飞行、调速、无边界 360° 视角与改 FOV（框架层仅保留 `RenderView::CopyToWorldView` `StubHook` + `FcHostApi` 相机/输入原语；实验 FreeCam 已抽离为独立 C-ABI 模组置于 gitignored 的 `tools/local/local_mods/`），退出后无缝回到角色视角。
- [x] 准星射线（`IPhysicsRayCaster::vtable[1]`）在引擎帧线程准确返回 3D 命中坐标、法线与距离（实测命中 2.56m 处德军装甲车）。

---

## M2：地图组件删除与替换探查（World Composer）

### 目标
证明框架无需重打包巨型地图文件，即可在加载期对地图组件执行**声明式删除与替换**，且**视觉与物理碰撞完全一致**。

### 关键任务
1. **场景组件结构摸底**：
   - 利用 M1 的射线拾取与实体检查能力，区分 BF1 地图中“独立实体（`SpatialEntity` / `ObjectBlueprint`）”与“批量静态组（`StaticModelGroupEntityData`）”的分布比例和数据结构。
2. **实例化拦截（`runtime/bf1/factory/`）**：
   - 定位 `EntityFactory` 或 `SubWorldData` 加载创建钩子，验证按规则（Blueprint 名 + 坐标包围盒）跳过指定独立实体创建；
   - 针对 `StaticModelGroupEntityData`，验证定位并修改/剔除指定实例的变换与对应 Havok 物理碰撞体。
3. **组件替换验证**：
   - 验证在指定坐标将组件 A 替换为组件 B（或改变其位置/旋转/缩放），并在局内实地走动/开火测试碰撞体积。

### 验收标准（Exit Criteria）
- [x] 在测试地图（`MP_Amiens`）中通过声明式规则删除可见掩体/废墟墙（`ClientStaticModelEntity` 路灯与 `ClientBreakableModelEntity` 废墟墙）：原生 `EventId_Disable` 同步移除渲染与 Havok 物理，实测 `PhysicsRayQuery` 射线无阻挡穿透（**零空气墙**），且 `world_restore` 精确恢复至原坐标。
- [x] 在测试地图中通过声明式规则热替换同关卡常驻资产（`wallplanks_01_b_Mesh` → `wf_streetlampbase_01_Mesh`）及位移（`dz=-2.0m`，新旧位置射线实测碰撞同步随动），重复应用与恢复稳定不崩。

---

## M3：人物 / 枪械模型替换探查（Asset Composer）

### 目标
打通人物与枪械模型的替换机制，优先跑通低风险的 **L1（游戏内资产重定向）**，再系统探查 **L2（外部自定义模型 VFS 挂载）**。

### 关键任务
1. **L1 — 游戏内资产引用重定向（优先验证）**：
   - 追踪枪械渲染模型链路（`SoldierWeaponUnlockAsset` → `SoldierWeaponBlueprint` → `WeaponEntityData` / `SkinnedMeshAsset`）与人物模型链路（`SoldierCustomizationAsset` / `CharacterSpawnTemplateData` → `SkinnedMeshAsset`）；
   - 验证在加载期/生成期重定向资产指针：将武器 A 替换为游戏内武器 B 的第一/第三人称模型，将兵种/阵营人物 A 替换为另一角色外观模型；
   - 检查骨骼绑定（Skeleton）、持枪手位与动画兼容性，记录哪些跨骨架替换会导致穿模或崩溃。
2. **L2 — 外部资产包 VFS 挂载探查（进阶）**：
   - 调研 BF1 启动期 `InitFS` / SuperBundle / CAS / `ModData` 读取钩子；
   - 验证框架能否在不修改原版磁盘文件的前提下，从独立目录挂载外部打包好的模型/贴图资产覆写（兼容社区现有寒霜资产格式，不自研 3D 资产编译器）。

### 验收标准（Exit Criteria）
- [x] **L1 达标**：通过 `runtime/bf1/assets/asset_composer.{hpp,cpp}`（AOB 解析 `g_MeshSetRegistry` 1,546+ 网格与 `g_MeshVariationManager` 12,477+ 材质变体），实机在 `MP_Amiens` 将突击兵武器热替换为狙击枪模型（`Gasser M1870 → mosinnagant1891_mesh3p_Mesh`、`Beretta M1918 → gewehr98_mesh3p_Mesh`），第一/第三人称实时可见且支持一键还原，游戏稳定运行。
- [x] **L2 结论明确**：通过 AOB 解析 `g_ResourceManager`、`SuperBundleManager::mountSuperBundle`、`ResourceManager::loadBundle` 与 `isTicketDone`，零磁盘修改实机跑通：
  1. 跨兵种原生 1P 武器蓝图包运行期热流式加载（`weapons/gewehr98_1p_bpb` 277ms、`weapons/mosinnagant1891_1p_bpb` 成功注入 `Comp[3]` 并注册至全局网格/材质表）；
  2. 跨 DLC SuperBundle 运行期热挂载（`xpack2/levels/mp/mp_tsaritsyn/mp_tsaritsyn` 挂载成功，`11 → 12`）；
  3. 明确跨关卡阵营模型（俄白军 `xpack2/characters/mp/rus/*` 烘焙在根关卡包内，含 `LevelData`/`Terrain`/`Enlighten` 冲突）与外部自定义模型的边界，并已登记 VFS 钩子入口（`SuperBundleManager::vtable[5]` `0x140380180`、`VirtualFileSystem` `0x140383830`、`initfs_` / `layout.toc` / `cas.cat`），为后续“轻量虚拟 `_bpb` 资产包 + 内存 VFS 挂载”奠定完整路径。

---

## M4：工程化与生态建设

1. [x] **桌面 GUI 设计与施工（`app/`）**：基于 **.NET 10 (LTS) WPF** 原生暗色 Fluent 主题构建桌面控制台（`app/FrostCompose.App`，支持一键引导注入/卸载、实时遥测、Mod 热加载管理、World Composer 声明式场景编辑、Asset Composer L1/L2 模型替换与流式加载、实时实体/相机接管、原始 JSON-RPC 2.0 控制台与 `fc_runtime.log` 查看，附带 `FrostCompose.App.Tests` 7/7 单元测试与 `scripts/build_app.ps1`）。
2. [ ] **Mod 编写文档与公开 SDK 参考**：沉淀 `fc_sdk.h` 完整 C-ABI 接口参考、插件生命周期与线程安全规范、示例插件模板与调试指南。
3. [ ] **第一方标准 Mod 拆分（`mods/`）**：将实验能力沉淀为可独立复用的公开示例插件。
