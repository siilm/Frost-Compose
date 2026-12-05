# Frost Compose — BF1 寒霜 3 逆向笔记（Living Document）

> **纪律要求**：本文档是 Frost Compose 的核心技术账本。**严禁臆测或伪造任何偏移、特征码与函数签名**——所有未经在当前目标 `bf1.exe` 上实测验证的条目，必须显式标注 `[TBD]` 或 `[待实测验证]`；任何进入 `runtime/bf1/` 代码的偏移/AOB 必须先在此登记。

---

## 1. 目标二进制指纹（Target Binary Fingerprint）

> 每次 BF1 发生官方更新或切换可执行文件环境时，必须核对下表。

| 字段 | 记录值 | 备注 |
|---|---|---|
| 目标进程 | `bf1.exe`（Windows x64） | 离线/测试环境下验证，不依赖第三方闭源模组 DLL |
| 文件大小 / SHA-256 | `[TBD — M0 探针采集]` | 首次注入时自动输出至日志并回填 |
| PE `TimeDateStamp` | `[TBD — M0 探针采集]` | 用于快速区分构建版本 |
| 引擎世代 | Frostbite 3（BF1, 2016） | MSVC x64 ABI，DX11（推荐）/ DX12 |
| 偏移策略 | **AOB 特征码扫描优先** | 仅允许在日志中记录当次解析出的 RVA，代码逻辑不写死单版本 RVA |

---

## 2. 核心全局单例与入口登记表

| 符号 / 概念 | 用途 | AOB 特征码（Mask） | 解析方式 | 当前 RVA（参考） | 状态 |
|---|---|---|---|---|---|
| `FirstTypeInfo` | 寒霜 RTTI 反射链表头 | `[TBD]` | RIP-relative `mov/lea` | `[TBD]` | `[待实测验证]` |
| `ClientGameContext` | 客户端全局上下文根单例 | `[TBD]` | RIP-relative 指针 | `[TBD]` | `[待实测验证]` |
| `GameRenderer` | 渲染器单例（含 `RenderView`） | `[TBD]` | RIP-relative 指针 | `[TBD]` | `[待实测验证]` |
| `DxRenderer` | DX11 SwapChain / 渲染后端（可选调试覆盖） | `[TBD]` | RIP-relative 指针 | `[TBD]` | `[待实测验证]` |
| `EntityFactory` / `CreateEntity` | 关卡/蓝图实体实例化入口 | `[TBD]` | 函数入口 Hook | `[TBD]` | `[待实测验证]` |
| `ResourceManager` / VFS Hook | 资产与 SuperBundle/CAS 挂载入口 | `[TBD]` | 待 M3-L2 探查 | `[TBD]` | `[待实测验证]` |

---

## 3. 寒霜 3 RTTI 反射体系（`TypeInfo` / `ClassInfo` / `FieldInfo`）

### 3.1 引擎机制概览（BF1 寒霜 3 架构事实）
- 寒霜 3 在二进制中保留了近乎完整的运行时类型反射元数据，由全局指针 `FirstTypeInfo` 串联成单向链表（`TypeInfo::m_Next`）。
- 每个 `TypeInfo` 指向对应的 `MemberInfoData` / `TypeInfoData`（包含类型名 `m_Name`、类型标志位 `m_Flags`、实例字节大小 `m_TotalSize`、所属模块等）。
- 派生结构：
  - `ClassInfo`（继承自 `TypeInfo`）：包含父类指针 `m_Super`、默认实例指针 `m_DefaultInstance`、类 ID（`m_ClassId` / `m_LastSubClassId`）以及与 `GameWorld` 实体链表对应的元数据。
  - `FieldInfo`：描述类的成员字段名、偏移量（`m_FieldOffset`）与字段类型 `m_FieldTypePtr`。

### 3.2 待 M0 实测确认的结构体偏移
- `TypeInfo::m_InfoData` -> `[TBD]`
- `TypeInfo::m_Next` -> `[TBD]`
- `TypeInfoData::m_Name` / `m_Flags` / `m_TotalSize` -> `[TBD]`
- `ClassInfo::m_Super` / `m_DefaultInstance` / `m_ClassId` -> `[TBD]`

---

## 4. 世界、实体遍历与物理射线（M1 目标）

### 4.1 指针链概览（架构模式）
```text
ClientGameContext::GetInstance()
  ├── m_pLevel (ClientLevel)
  │     ├── m_pGameWorld (ClientGameWorld / GameWorld)
  │     │     └── EntityIterator(GameWorld*, ClassInfo*) -> 双向链表遍历指定类型实体
  │     └── m_pPhysicsManager (HavokPhysicsManager)
  │           └── IPhysicsRayCaster::PhysicsRayQuery(...)
  └── m_pPlayerManager (ClientPlayerManager)
        ├── m_pLocalPlayer (ClientPlayer)
        └── m_Players (ClientPlayer 列表 -> 关联 ClientSoldierEntity / ClientVehicleEntity)
```

### 4.2 重点观测目标类（待 M1 核验字段偏移）
1. **`ClientSoldierEntity`（步兵实体）**：
   - 世界变换 / 位置（`GetTransform` 虚函数或 `ClientSoldierPrediction` 位置字段） -> `[TBD]`
   - 血量组件（`HealthComponent`：`m_Health` / `m_MaxHealth`） -> `[TBD]`
   - 姿态（站/蹲/趴）、朝向（Yaw/Pitch）、速度矢量 -> `[TBD]`
   - 当前手持武器组件（`ClientSoldierWeaponsComponent`） -> `[TBD]`
2. **`ClientVehicleEntity`（载具实体）**：
   - 世界变换与包围盒（`ComputeBoundingBox` / `GetTransform`） -> `[TBD]`
   - `VehicleEntityData`（载具资产名/类型）、血量、乘员/阵营 -> `[TBD]`
3. **`IPhysicsRayCaster::PhysicsRayQuery`**：
   - 调用约定（x64 `__fastcall`）、输入参数（起点 `Vec4`、终点 `Vec4`、输出 `RayCastHit`、碰撞过滤标志 `CheckDetailMesh` / `DontCheckWater` 等） -> `[TBD]`
   - 线程安全要求：**必须确认仅在游戏安全帧/主线程调用**，避免在外部 IPC 线程直接调用引发 Havok 锁死或崩溃。

---

## 5. 相机管线与输入控制（M1 目标）

### 5.1 相机覆写点调研方向
- `GameRenderer` → `m_pRenderView`（`RenderView`）：包含 `m_Transform`（相机世界矩阵）、`m_ViewMatrix`、`m_ProjectionMatrix`、`m_FovY` 等。
- **关键验证点**：直接改写内存中的 `RenderView::m_Transform` 往往会在下一帧被游戏相机更新函数覆盖，因此必须找到**相机更新结束、渲染提交之前**的精确 Hook 点（例如 `GameRenderer::Update` 或 `ClientCameraComponent` / `CameraManager` 更新末端）。

### 5.2 输入拦截调研方向
- FreeCam 开启时需同时解决两件事：
  1. 读取平滑的键盘/鼠标增量（可用 Raw Input / `WndProc` / 游戏 `BorderInputNode`）；
  2. 阻断这些输入继续流向 `ClientSoldierEntity`（屏蔽 `BorderInputNode` / `InputCache` 中的移动与射击通道，而非粗暴冻结整个窗口消息，保证 Alt+Tab 与 UI 交互正常）。

---

## 6. 地图组件与静态模型组（M2 目标）

### 6.1 寒霜关卡对象的两类形态
1. **独立空间实体**：`SubWorldData` / `SpatialPrefabBlueprint` 引用的 `ObjectBlueprint`、`StaticModelEntityData`、`BangerEntityData`（可破坏物）等，经由 `EntityFactory` 实例化，较适合在创建前按 `EntityData` + `Transform` 拦截跳过或替换。
2. **批量静态模型组（`StaticModelGroupEntityData`）**：
   - 寒霜为了减少 DrawCall，把地图中大量树木、岩石、废墟、矮墙打包进 `StaticModelGroupEntityData` 的成员数组（`MemberDatas`、`Transforms`、碰撞索引表）。
   - **高危坑预警**：
     - 视觉实例与 Havok 物理静态碰撞体通常共享索引映射；只隐藏渲染不处理物理碰撞会导致**看不见的空气墙**；数组长度不匹配会直接触发加载期崩溃。
     - 替换某组件为另一地图的资产时，若目标资产不在当前关卡已加载的 **Bundle** 中，直接引用空/未加载资产指针会导致崩溃——实验期应先验证**同关卡已加载资产间的替换**，再探索跨 Bundle 预加载。

---

## 7. 人物 / 枪械模型替换链路（M3 目标）

### 7.1 L1：引擎内资产引用重定向（低成本高收益）
- **枪械链路**：`SoldierWeaponUnlockAsset` → `SoldierWeaponBlueprint` → `SoldierWeaponData` → 1P/3P `MeshAsset` / `WeaponFiringData`。
- **人物链路**：`SoldierCustomizationAsset` / `VeniceSoldierCustomizationAsset` → `MeshVariationDatabase` / `SkinnedMeshAsset` + `SkeletonAsset`。
- **关键约束**：替换蒙皮网格（`SkinnedMeshAsset`）时，源模型与目标模型必须兼容骨架（`SkeletonAsset`），否则会出现骨骼拉丝、第一人称手臂错位或动画崩溃。

### 7.2 L2：外部自定义模型与 VFS 挂载
- 寒霜磁盘资产由 `.toc` / `.sb`（SuperBundle）+ `.cat` / `.cas`（EBX / RES / Chunk）组成。
- 外部 3D 模型需先经寒霜资产工具链（如 Frosty 生态）编译为标准寒霜资源格式；Frost Compose 的定位是研究并实现运行期/启动期 VFS 路径重定向（类似 `ModData` 覆写），不自研模型编译器。

---

## 8. 新发现登记与验收清单

每次逆向探针得到新结果时，必须满足以下全部条件后才可写入代码与本文档：
1. 记录目标 `bf1.exe` 的 SHA-256 与 `TimeDateStamp`；
2. 给出可唯一命中的 AOB 特征码（而不仅是单次会话地址）；
3. 连续 2 次冷启动进图验证均能稳定解析；
4. 若涉及结构体偏移，标注验证方式（`TypeInfo` 反射校验 / 内存转储对比 / 实机行为验证）；
5. 若排查过程中踩到耗时较久、隐蔽较深的坑，精炼提炼后记录至 [docs/agents/level-3-pitfalls.md](./agents/level-3-pitfalls.md)。
