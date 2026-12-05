# Frost Compose — BF1 寒霜 3 逆向笔记（Living Document）

> **纪律要求**：本文档是 Frost Compose 的核心技术账本。**严禁臆测或伪造任何偏移、特征码与函数签名**——所有未经在当前目标 `bf1.exe` 上实测验证的条目，必须显式标注 `[TBD]` 或 `[待实测验证]`；任何进入 `runtime/bf1/` 代码的偏移/AOB 必须先在此登记。

---

## 1. 目标二进制指纹（Target Binary Fingerprint）

> 每次 BF1 发生官方更新或切换可执行文件环境时，必须核对下表。

| 字段 | 记录值 | 备注 |
|---|---|---|
| 目标进程（实验/离线） | `BF1OFFLINE.exe`（Windows x64，无反作弊） | M0 实机验证目标；不依赖 `bf1bot.dll` / `dinput8.dll` |
| `BF1OFFLINE.exe` 大小 / SHA-256 | `208,568,744 bytes` / `60D78C35B790751205597F717C1A42D6358EE564A859E28EE920F253E63B4383` | `TimeDateStamp=0x5B92A7FA`，`ImageBase=0x140000000`，`SizeOfImage=0xCD77000`，`EntryPointRVA=0xCD76000`，`17` 节 |
| Steam 联机 `bf1.exe`（参考） | `344,590,632 bytes` / `9856E3274A9C2E9159AFBE22005B32151E1BEDEE9F4E0D0B4D1B3F13A6FBA35E` | `TimeDateStamp=0x67924D43`；含 EA Javelin Anti-Cheat，**禁止在联机环境注入** |
| 加壳 / 节区特征 | 磁盘代码节加密并重命名（`.link` / `.srdata` / `.xcode` / `.ooa`），运行期解包至内存 | **重要**：禁止按节名 `".text"` 扫描，必须按 PE 可执行标志位（`IMAGE_SCN_MEM_EXECUTE` / `IMAGE_SCN_CNT_CODE`）在运行期解包后扫描 |
| 引擎世代 | Frostbite 3（BF1, 2016） | MSVC x64 ABI，DX11（推荐）/ DX12 |
| 偏移策略 | **AOB 特征码扫描优先** | 仅允许在日志中记录当次解析出的 RVA，代码逻辑不写死单版本 RVA |

---

## 2. 核心全局单例与入口登记表

| 符号 / 概念 | 用途 | AOB 特征码（Mask） | 解析方式 | 当前 RVA（参考） | 状态 |
|---|---|---|---|---|---|
| `FirstTypeInfo` | 寒霜 RTTI 反射链表头 | 主：`48 8B 35 ? ? ? ? 48 8B C6 48 85 F6 0F 84 ? ? ? ? 45 33 E4`（`FirstTypeInfo_Walk`, RVA `0x366229`）<br>备：`48 8B 0D ? ? ? ? 31 C0 48 85 C9 74 0D 66 90 48 8B 49 08 FF C0`（`FirstTypeInfo_Count`, RVA `0x48324E0`） | RIP-relative `disp_offset=3, instr_size=7`，解引用得头节点 | `0x3767488`（链头 `PartyEvent` @ `0x143F3F390`） | **已实测验证（唯一命中，14,473 类型）** |
| `ClientGameContext` | 客户端全局上下文根单例 | `48 8B 05 ? ? ? ? 48 85 C0 48 8D 48 08 75 03 49 8B CF E8`（RVA `0x2F0DDE`） | RIP-relative `disp=3, size=7` | `0x39C92E0` | **已实测验证（唯一命中）** |
| `ClientGameWorld` | 客户端世界 / 物理射线根单例 | `48 8B 0D ? ? ? ? E8 ? ? ? ? 4D 89 AE A0 03 00 00 41 C7 86 68 03`（RVA `0x675F8E`） | RIP-relative `disp=3, size=7` | `0x37F7740` | **已实测验证（唯一命中）** |
| `GameRenderer` | 渲染器单例（含 `RenderView`） | `48 8B 0D ? ? ? ? 48 8B 01 FF 90 A0 00 00 00 48 8D 98 60 04 00 00`（RVA `0x151FCF7`） | RIP-relative `disp=3, size=7` | `0x39E6D08` | **已实测验证（唯一命中）** |
| `DxRenderer` | DX11 SwapChain / 屏幕分辨率与渲染后端 | `4C 8B 0D ? ? ? ? 45 33 C0 49 8B 89 28 08 00 00 49 2B 89 20 08 00 00`（RVA `0xBEACEA`） | RIP-relative `disp=3, size=7` | `0x39E75F8` | **已实测验证（唯一命中）** |
| `EntityIterator::Next` | 原生实体迭代函数（自动解 `ObfuscationMgr`） | `48 89 4C 24 38 48 8D 4C 24 30 4C 89 64 24 48 48 89 44 24 40 44 88 64 24 50 E8 ? ? ? ? 48 8B F0 48 85 C0 0F 84 3C 01 00 00`（RVA `0x1662376`） | RIP-relative `CALL` `disp=26, size=30` | `0x1521300` | **已实测验证（唯一命中）** |
| `RenderView::CopyToWorldView` | 3D 世界主渲染线程双缓冲视口拷贝入口（FreeCam 真正 3D 接管点） | `00 00 48 81 C1 E0 00 00 00 48 8D 95 40 01 00 00 E8 ? ? ? ? 49 8B 04 24 49 8B 8C 06 70 31 00 00 48 81 C1`（RVA `0xAB8BB8`） | RIP-relative `CALL` `disp=17, size=21` 得 `.link` `E9` 跳转桩 | `0xF72590`（本体 `0x6966470`） | **已实测验证（唯一命中，每帧拦截 3D 视口拷贝）** |
| `g_MeshSetRegistry` | 全局已加载 `MeshSet` 排序向量容器单例 | `48 8B 05 ? ? ? ? 48 8B 48 10 48 89 4D D7 4D 8B 6C 24 28 49 63 44 24 30 48 C1 E0 04`（RVA `0xF55663`） | RIP-relative `disp=3, size=7`；`*(reg+0x10)` 指向 `{begin, end}`（步长 `0x18`） | `0x39E7080` | **已实测验证（唯一命中，枚举 1,546+ 网格）** |
| `g_MeshVariationManager` | 全局 `MeshMaterialVariation` 哈希表管理器单例 | `48 8B 0D ? ? ? ? 83 F8 07 41 0F 94 C4 48 85 C9 74 05 E8`（RVA `0xF5C537`） | RIP-relative `disp=3, size=7`；`+0x40 buckets`、`+0x48 nbuckets`（键 `(nameHash<<32)\|varHash`） | `0x39E6B90` | **已实测验证（唯一命中，12,477+ 材质变体）** |
| `g_ResourceManager` | 资源管理器全局单例（持有 `SuperBundleManager` 与 `Compartment[]`） | `4C 8B 3D ? ? ? ? 49 8D 9F 00 63 02 00 48 8B CB E8 ? ? ? ? 90 45 8B 87 A8`（RVA `0x365132`） | RIP-relative `disp=3, size=7`；`+0x08` 为 `Compartment[]`，`+0x26360` 为 `SuperBundleManager*` | `0x3767478` | **已实测验证（唯一命中，含全部 86 个 SuperBundle）** |
| `RM_loadBundle` / `RM_isTicketDone` | 运行期异步 Bundle 流式加载与完成状态轮询入口 | `48 83 E0 FC 48 89 45 30 33 D2 89 5C 24 30 89 5C 24 28 48 89 5C 24 20 44 8D 4A 01 4C 8D 45 30 48 8D 4C 24 50 E8 ? ? ? ? 8B 4C 24 50 E8 ? ? ? ? 84 C0 75 19`（RVA `0x2EF4A8`） | `+36` 处 `CALL` (`disp=1, size=5`) 与 `+45` 处 `CALL` (`disp=1, size=5`) | `0x362600` / `0x3631F0` | **已实测验证（唯一命中，277ms 热加载 1P 狙击枪包）** |

---

## 3. 寒霜 3 RTTI 反射体系（`TypeInfo` / `ClassInfo` / `FieldInfo`）

### 3.1 引擎机制概览（BF1 寒霜 3 架构事实）
- 寒霜 3 在二进制中保留了近乎完整的运行时类型反射元数据，由全局指针 `FirstTypeInfo` 串联成单向链表（`TypeInfo::m_Next`）。
- 每个 `TypeInfo` 指向对应的 `MemberInfoData` / `TypeInfoData`（包含类型名 `m_Name`、类型标志位 `m_Flags`、实例字节大小 `m_TotalSize`、所属模块等）。
- 派生结构：
  - `ClassInfo`（继承自 `TypeInfo`）：包含父类指针 `m_Super`、默认实例指针 `m_DefaultInstance`、类 ID（`m_ClassId` / `m_LastSubClassId`）以及与 `GameWorld` 实体链表对应的元数据。
  - `FieldInfo`：描述类的成员字段名、偏移量（`m_FieldOffset`）与字段类型 `m_FieldTypePtr`。

### 3.2 已在 M0 实测确认的 BF1 结构体偏移（`BF1OFFLINE.exe`）
- `TypeInfo`（`0x18` 字节头）：
  - `+0x00`: `TypeInfoData* m_InfoData`
  - `+0x08`: `TypeInfo* m_Next`
  - `+0x10`: `uint16_t m_RuntimeId`
- `TypeInfoData`（`0x20` 字节基础头）：
  - `+0x00`: `const char* m_Name`（匿名数组类型合法指向空串 `""`）
  - `+0x08`: `uint16_t m_Flags` — `BasicType = (m_Flags >> 4) & 0x1F`（实测：`ValueType/Message = 2`、`Class = 3`、`Array = 4`）
  - `+0x0A`: `uint16_t m_TotalSize`
  - `+0x10`: `ModuleInfo* m_Module`
  - `+0x18`: `uint16_t m_Alignment`
  - `+0x1A`: `uint16_t m_FieldCount`
- `ArrayTypeInfoData`（`flags = 0x0041`, `total_size = 8`）：
  - `+0x20`: `TypeInfo* m_ElementType`
- `ClassInfoData`（`0x38` 字节）：
  - `+0x20`: `ClassInfo* m_SuperClass`
  - `+0x28`: `void* m_CreateFunc`
  - `+0x30`: `FieldInfoData* m_Fields`（步长 `0x18`：`+0x00 m_Name`、`+0x08 m_Flags`、`+0x0A m_FieldOffset`、`+0x10 m_FieldTypePtr`）
- `ClassInfo`（继承 `TypeInfo`）：
  - `+0x18`: `ClassInfo* m_Super`
  - `+0x20`: `void* m_DefaultInstance`
  - `+0x28`: `uint16_t m_ClassId`
  - `+0x2A`: `uint16_t m_LastSubClassId`
- **M0 实测导出统计**：总类型 `14,473`（链头 `PartyEvent` → 链尾 `DataContainer`），其中类 `6,012`、带字段类 `3,128`、解析字段 `18,459`；关键类实测核验：
  - `ClientSoldierEntity`（`ClassId=930`, `size=2528`, `super=ClientCharacterEntity`）
  - `ClientVehicleEntity`（`ClassId=931`, `size=1392`, `super=ClientControllableEntity`）
  - `StaticModelGroupEntityData`（`ClassId=3941`, `size=176`, 字段 `MemberDatas` @ `+0x90` 类型 `StaticModelGroupMemberData[]`）
  - `SoldierWeaponUnlockAsset`（`ClassId=2662`, `size=272`, 11 字段含 `WeaponBlueprintBundleReference` / `Weapon1pBlueprintBundleReference` / `Customization`）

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

### 4.2 已在 M1 主菜单实测确认的世界 / 物理 / 相机偏移
- `ClientGameContext`：`+0x28 GameTime*`、`+0x30 ClientLevel*`、`+0x68 ClientPlayerManager*`
- `ClientLevel`：`+0x28 const char* m_LevelName`（主菜单实测 `"Levels/Frontend/Frontend"`）、`+0xB8 HavokPhysicsManager*`、`+0xC0 WorldRenderModule*`
- `ClientGameWorld`：`+0x28 int32_t m_WorldId`（客户端为 `0`）、`+0x30 IPhysicsRayCaster` 子对象、`+0x50 HavokPhysicsManager*`
  - `GetEntityList(ClassInfo*, GameWorld*)` 实测公式：`ClassInfo + ((m_WorldId + 3) << 5)`（`m_WorldId=0` 时为 `ClassInfo + 0x60`）；BF1 实体链节点采用 `ObfuscationMgr`（Bit 63 标记加密指针），调用原生 `EntityIterator::Next` 可直接解密并遍历。
- `IPhysicsRayCaster`（`ClientGameWorld + 0x30`）：
  - **`vtable[1]`（`+0x08`）** = `bool __fastcall PhysicsRayQuery(const char* id, const Vec4* from, const Vec4* to, RayCastHit* hit, int32_t flags, void* excluded)`（实测已在引擎帧钩子线程零崩溃执行；注意 `vtable[0]` 不是 `PhysicsRayQuery`）。
  - `RayCastHit`：`+0x00 position (Vec4)`、`+0x10 normal (Vec4)`、`+0x20 rigid_body`、`+0x28 material`、`+0x38 lambda`。
- `GameRenderer`：`+0x60 RenderView*`，`vtable[8]`（`+0x40`）为每帧渲染入口（实测已通过 `VTableHook` 零冲突挂接与卸载，1,813 帧无崩溃）；`RenderView`：`+0x00`/`+0x40 m_Transform`、`+0xE8 m_FovY (rad)`、`+0xEC m_NearPlane`、`+0xF0 m_FarPlane`、`+0x2A0 m_ViewMatrix`、`+0x2E0 m_ViewMatrixTranspose`、`+0x420 m_ProjMatrix`、`+0x460 m_ViewProj`。
- `Dx11Renderer`：`+0x820 Dx11Screen*`（`+0x258 uint32 width, height`、`+0x278 IDXGISwapChain*`）。

### 4.3 已在 M1 局内（`MP_Amiens`）实测核验的实体与相机偏移
- **`RenderView` 世界空间相机**：`+0x00` 在第一人称下为局部眼高偏移（如 `(-0.06, 1.56, -0.04)`），**`+0x40`（`kRvWorldTransform`）与 `+0x320`（`m_ViewMatrixInverse`）** 才是真实世界坐标矩阵（实测 `(223.705, 65.561, 123.830)`）。
- **`SpatialEntity` 通用空间接口**：
  - `+0x30`：`EntityData* m_pData`（实测 `SoldierEntityData` / `VehicleEntityData` / `StaticModelEntityData`）
  - **`vtable[25]`（`+0xC8`）**：`void __fastcall ComputeBoundingBox(TransformAABB* out)` — 使用 `movaps` 写入 **`0x60` 字节**（`+0x00..0x3F Mat4 transform`、`+0x40 Vec4 aabb_min`、`+0x50 Vec4 aabb_max`），调用方缓冲区必须 16 字节对齐且 `>= 0x60` 字节。
- **`ClientSoldierEntity`（步兵实体）**：
  - `+0x1D0`：`HealthComponent*`（`+0x20 float m_Health`，`+0x24 float m_MaxHealth`，实测 `100.0 / 100.0`）
  - `+0x960..0x99F`：内联 4x4 世界变换矩阵（`+0x990` / `+0x7E0` 为脚底世界坐标）
- **`ClientVehicleEntity`（载具实体）**：
  - `+0x1D0`：`HealthComponent*`（`+0x40 float m_VehicleHealth`，实测 `1000.0`）
  - `VehicleEntityData + 0x1D8`：`const char*` 载具资产路径（实测 `'Gameplay/Vehicles/GER_Ehrhardt_EV4/GER_Ehrhardt_EV4'`），`+0x2F8` 为本地化名 ID（`'ID_P_VNAME_EHRHARDT'`）
- **`IPhysicsRayCaster::PhysicsRayQuery`（`vtable[1]`）**：
  - 局内准星射线实测命中装甲车：`hit=true`, `distance=2.5566m`, `hit_pos=[221.2014, 65.5376, 123.2008]`, `hit_normal=[0.9775, 0.1853, 0.1006]`。
  - `RayCastHit` 实测布局：`+0x00 position (Vec4)`、`+0x10 normal (Vec4)`、`+0x20 MaterialDecl (u64)`、`+0x28 part (u32)` / `+0x2C bone (i32)`、`+0x30 float lambda`（`0.005113 * 500m = 2.5566m`）。
- **FreeCam 实机 3D 接管点**：BF1 `GameRenderer` 采用双缓冲视口（`GR + 0x60` 指向 `GR + 0x90` 用于 UI/HUD 投影，`GR + 0x7720` 指向 `GR + 0x7750` 用于 3D 世界渲染线程）。通过 `StubHook` 挂接 `RenderView::CopyToWorldView`（`.link` `E9` 桩 `0x140F72590`，由 `GameRenderer` 渲染循环 `0x14695EFCD` 每帧调用）并同步覆写 `GR + 0x60` 与 `GR + 0x7720`，实测每帧同时拦截 `0x40FB3C80 -> 0x40FBB340` 等全部 3D 世界视口拷贝。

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

### 6.2 已在 M2 局内（`MP_Amiens`）实测核验的地图组件、网格与物理链路
- **`SpatialEntity` / `ClientGameComponentEntity` 统一控制接口**（`ClientStaticModelEntity`、`ClientBreakableModelEntity`、`ClientStaticModelGroupEntity` 共享）：
  - `+0x18 uint32_t flags`：`bit 23` = 激活/可见，`bit 21 (0x200000)` = 物理激活
  - `+0x30 EntityData*`、`+0x80 ClientPhysicsComponent*`
  - `vtable[6] (+0x30)` = `onEvent(const EntityEvent*)`（`0x14612FD40`）：
    - `event_id = 0xF90216B1`（`EventId_Disable`）：调用 `vtable[47] (+0x178)` 原生同步移除 `WorldRenderScene` 渲染句柄与 Havok 物理刚体（局内 `PhysicsRayQuery` 实测零空气墙）。
    - `event_id = 0x8BA423E4`（`EventId_Enable`）：调用 `vtable[37] (+0x128)` → `vtable[46] (+0x170)` 原生按当前变换与 `MeshModel*` 重建渲染与 Havok 物理刚体（实测恢复坐标精度至小数点后 4 位）。
  - `vtable[26] (+0xD0)` = `GetTransform(Mat4*)`（`0x146133890`）
  - `vtable[27] (+0xD8)` = `SetTransform(const Mat4*)`（`0x146142860`）；配合 `Disable → SetTransform → Enable` 可对静态物体实现视觉与 Havok 物理同步位移（实测路灯 `dz=-2.0m` 后旧位置射线穿透、新位置精确命中）。
- **独立静态与可破坏模型**：
  - `ClientStaticModelEntity`：`StaticModelEntityData + 0x98 = MeshAsset*`（`Asset + 0x10 = const char* Name`）；运行时 **`+0x168 = MeshModel*`**（`+0x00 MeshAsset*`、`+0x08 MeshSet*`、`+0x10 Params`），`+0x1C4 = uint32_t render_handle`（注册至 `g_WorldRenderScene [0x1439E69C0]` 的 `vt[1]` / `vt[2]`）。在 `Disable` 状态下替换 `+0x168 MeshModel*` 为同关卡常驻资产再 `Enable`，可实现局内热替换 3D 模型（实测 `wallplanks_01_b_Mesh` 热替换为 `wf_streetlampbase_01_Mesh`，零崩溃）。
  - `ClientBreakableModelEntity`：`BreakableModelEntityData + 0xA0 = MeshAsset*`；运行时 **`+0xD0 = MeshModel*`**（`+0x00 CompositeMeshAsset*`、`+0x08 MeshSet*`）。实测对 `ruinhousecornersmall_01_a_Mesh` 执行 `Disable` / `Enable` 可无损删除与恢复废墟墙体及碰撞。
- **批量静态模型组（`ClientStaticModelGroupEntity`）**：
  - `StaticModelGroupEntityData + 0x90 = MemberDatas[]`（步长 `0x70`，`+0x30 StaticModelEntityData*`、`+0x38 MeshAsset*`）。
  - `ClientStaticModelGroupPhysicsComponent (+0x80)`：`+0x30 uint32_t* body_handles`、`+0x58 PhysicsManager*`、`+0x60 uint16_t body_count`、`+0x68..+0x70` 为组内全部 `RigidMeshEntity*` / `CompositeMeshEntity*` 实例指针数组（`MP_Amiens` 共 277 组、22,367 个实例；单个 `RigidMeshEntity` 步长 `0xA0`，`+0x10..0x4F` 为世界变换、`+0x60` 为 `MeshModel*`，其中 `+0x00 MeshSet*`、`+0x10 MeshAsset*`）。
  - `ClientPhysicsComponent::vtable[30]` = `isInPhysicsWorld()`。
- **M3 前置发现（人物与枪械共享 `MeshSet` / `MeshAsset` 模型架构）**：
  - `ClientSoldierEntity`：`+0x698 ClientSoldierWeaponsComponent*`、`+0x6A0 ClientSoldierBodyComponent*`、`+0x6C0` 当前激活 `ClientSoldierWeapon*`、`+0x748 ClientSoldierCustomizationComponent*`。
  - `ClientSoldierCustomizationComponent + 0x58` 指向步长 **`0x38`** 的角色部件 `MeshModel` 数组（`+0x00 SkinnedMeshAsset*`、`+0x08 MeshSet*`，实测读出 `ger_base_helmet_Mesh`、`ger_base_torso_Mesh`、`ger_base_legs_Mesh`、`gloves1p_Mesh` 等全部第一/第三人称部件）。

---

## 7. 人物 / 枪械模型替换链路（M3 实测落地）

### 7.1 L1：引擎内资产注册表与运行期替换（已实测验证）
- **全局 `MeshSet` 注册表（`g_MeshSetRegistry` @ `RVA 0x39E7080`）**：
  - `*(reg + 0x10)` 指向 `{ MeshSetEntry* begin, MeshSetEntry* end }`，条目步长 `0x18`：`+0x00 uint32_t nameHash`、`+0x04 uint32_t handleId`、`+0x08 MeshSet*`。
  - `MeshSet`（`vtable = 0x142BD24D8`）`+0x20` → `MeshSetLayout*`：`+0x20 MeshSetLod* lod0`（`lod0 + 0xA4 = uint32_t boneCount/partCount`）、`+0x58 const char* fullName`、`+0x60 const char* shortName`、`+0x68 uint32_t nameHash`、`+0x6C uint32_t meshType`（`0=Rigid`、`1=Skinned`、`2=Composite`）、`+0x88` 高字含 `lodCount`。
- **全局材质变体库（`g_MeshVariationManager` @ `RVA 0x39E6B90`）**：
  - `+0x40 buckets`、`+0x48 uint32_t nbuckets`（`15,173`）、`+0x4C uint32_t nelems`（`12,477`）。
  - 链式节点步长 `0x20`：`+0x00 uint64_t key = (uint64_t(nameHash) << 32) | variationHash`、`+0x08 MeshMaterialVariation*`（`vtable = 0x142BD24F0`）、`+0x18 Node* next`。哈希函数对低 32 位 `variationHash` 取模，因此 `buckets[0]` 包含全部默认材质变体（`variationHash == 0`）。
- **枪械 1P/3P 实时渲染槽（`ClientSoldierWeapon`）**：
  - `ClientSoldierEntity + 0x6C0` = 当前激活 `ClientSoldierWeapon*`；`+0x30 SoldierWeaponData*`（`+0x180 DamageGiverName`、`+0x1D0 SoldierWeaponBlueprint*`）。
  - `+0x90..+0x98`（1P 向量）与 `+0xB0..+0xB8`（3P 向量），条目步长 **`0x58`**：`+0x28/+0x30 MeshMaterialVariation*`、`+0x38/+0x40 MeshSet*`、`+0x48/+0x4C uint32_t mesh_handle`。
  - **实机验证（`MP_Amiens`）**：在引擎线程将突击兵副武器 `Gasser M1870` 替换为 `mosinnagant1891_mesh3p_Mesh`、主武器 `Beretta M1918` 替换为 `gewehr98_mesh3p_Mesh`，画面即时生效且零崩溃（跨枪型存在预期内的骨架/枢轴错位）。
- **角色外观部件数组（`ClientSoldierCustomizationComponent`）**：
  - `ClientSoldierEntity + 0x748` → `+0x58` 指向步长 **`0x38`** 数组、`+0x60 cap (64)`、`+0x64 count (11)`；条目：`+0x00 SkinnedMeshAsset*`、`+0x08 MeshSet*`、`+0x10 MeshMaterialVariation*`、`+0x30 uint32_t mesh_handle`。
  - **实测边界**：原地替换已有槽位 `[0..10]` 的 `MeshSet*`/`Variation*` 可直接复用已注册 `mesh_handle`；仅递增 `count` 并写入 `mesh_handle = 0xFFFFFFFF` 不会自动向 `WorldRenderScene` 注册新渲染句柄。

### 7.2 L2：运行期 SuperBundle 挂载、按需 Bundle 流式加载与 VFS 技术边界（已实测验证）
- **`g_ResourceManager`（`RVA 0x3767478` → 静态实例 `0x1437675C0`）**：
  - `+0x08`: `ResourceCompartment* compartments[]`（`Comp[0] = "Static"` 静态小堆、`Comp[1] = "Frontend"`、`Comp[3] = "Game"` 主关卡大堆分配器 `0x143753260`，全部地图子关卡与 1P 武器 `_bpb` 均挂载于 `parent = Comp[3]`）。
  - `+0x26360`: `SuperBundleManager*`（`vtable = 0x1429D6C08`）：
    - `+0x30..+0x38`: `eastl::vector<const char*>` 注册表，包含全游戏 86 个 SuperBundle（含全部 DLC 如 `Win32/xpack2/levels/mp/mp_tsaritsyn/mp_tsaritsyn`）。
    - `+0xF8..+0x104`: 当前已挂载 SuperBundle 哈希表。
    - `vtable[1]`（`0x14037D2B0`）：`mountSuperBundle(sbm, relNameNoWin32, flags=0, optional=0)`，**返回 `0` 表示成功**，实测热挂载 `xpack2/levels/mp/mp_tsaritsyn/mp_tsaritsyn` 后已挂载数从 `11 -> 12`，零崩溃、零磁盘修改。
    - `vtable[5]`（`0x140380180`）：SuperBundle `.toc`/`.sb` 路径解析入口（访问 `"/patch/data/"`、`".toc"`、`".sb"`）。
  - `+0x26378`: `ResourceLoader*`（工作线程命令队列）。
- **按需 Bundle 流式加载（`RM_loadBundle` `0x140362600` + `RM_isTicketDone` `0x1403631F0`）**：
  - **实测验证**：在 IPC 工作线程（**严禁阻塞 DX11 渲染线程**）调用 `RM_loadBundle(&ticket, comp=3, &name, 1, nullptr, 0, 0)`：
    - `"weapons/gewehr98_1p_bpb"` 耗时 **277 ms** 将 `gewehr98_mesh1p_Mesh` 及完整材质变体流式注入 `MP_Amiens`；
    - `"weapons/mosinnagant1891_1p_bpb"` 成功将 `mosinnagant1891_mesh1p_Mesh`（`bones=20`）流式注入 `Comp[3]`，零崩溃。
- **跨关卡阵营模型（如 `Xpack2` 俄白军 `xpack2/characters/mp/rus/*`）与外部自定义模型的技术边界**：
  - 磁盘 `.sb` 扫描证实：BF1 各阵营士兵模型未拆分为独立 `_bpb` 蓝图包，而是直接烘焙在对应地图的**根关卡包**（如 `mp_tsaritsyn/mp_tsaritsyn`）内，与 `LevelData`、`Terrain`、`Enlighten` 单例捆绑。
  - 直接将第二个根关卡包加载进已激活关卡的 `Comp[3]` 会因 `LevelData`/关卡单例与重复 EBX 分区冲突触发引擎退出（`AssetComposer` 已内置 `is_root_level_bundle_path` 保护拦截）。
  - **后续标准演进路径（合成虚拟资产包 + VFS 钩子）**：利用已定位的 VFS 入口（`VirtualFileSystem::fileExists` `0x140383830`、`/native_data/Patch/initfs_` `0x1402EE112`、`layout.toc` `0x1446BCD00`、`SuperBundleManager::vtable[5]` `0x140380180`、`cas.cat` `0x14484FA29`），将目标阵营（或外部工具链编译好的自定义 3D 模型）的纯 `SkinnedMeshAsset` + `MeshSet` + `MeshVariationDatabase` + Chunk SHA1 引用打包为不含 `LevelData` 的轻量虚拟 `_bpb` SuperBundle，在内存 VFS 重定向后直接复用现有 `mount_superbundle` + `load_bundle(comp=3)` 流式加载，全程零篡改原版磁盘文件。

---

## 8. 新发现登记与验收清单

每次逆向探针得到新结果时，必须满足以下全部条件后才可写入代码与本文档：
1. 记录目标 `bf1.exe` 的 SHA-256 与 `TimeDateStamp`；
2. 给出可唯一命中的 AOB 特征码（而不仅是单次会话地址）；
3. 连续 2 次冷启动进图验证均能稳定解析；
4. 若涉及结构体偏移，标注验证方式（`TypeInfo` 反射校验 / 内存转储对比 / 实机行为验证）；
5. 若排查过程中踩到耗时较久、隐蔽较深的坑，精炼提炼后记录至 [docs/agents/level-3-pitfalls.md](./agents/level-3-pitfalls.md)。
