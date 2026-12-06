# 声明式规则开发参考（`rules/*.json`）

对于只需清理地图遮挡物、移动/替换静态场景模型或替换武器/士兵网格的模组，无需编写 C/C++ 代码。只需在 `mod.json` 中声明 `"rules": ["rules/my_rules.json"]`，宿主 `RuntimeHost` 会在拓扑加载阶段自动解析并分别注入 `WorldComposer` 与 `AssetComposer`。

此外，冲突解决器会自动抽取静态规则键参与预检：
- 同一匹配目标出现多个 `replace` 语义冲突时，未豁免的情况下桌面启动器会弹出语义冲突警告（并允许用户按需强制启动）。

---

## 1. JSON 文件顶层结构

一个规则文件可同时包含 `world_rules` 与 `asset_rules` 两个数组（均可选）：

```json
{
  "world_rules": [ ... ],
  "asset_rules": [ ... ]
}
```

---

## 2. `world_rules`（场景实体与 Havok 碰撞同步规则）

`WorldComposer` 会在保障 Havok 物理碰撞一致性的前提下执行变换或隐藏（例如删除实体时同步移除对应碰撞体，避免出现隐形空气墙）；替换模型前会校验证实目标资产已在当前关卡 Bundle 中就绪。

### 字段说明

| 字段 | 类型 | 必填 | 默认值 | 说明 |
|---|---|---|---|---|
| `action` | `string` | 否 | `"delete"` | 支持：`"delete"`（别名 `hide`/`remove`）、`"replace_mesh"`（别名 `replace`/`swap_mesh`）、`"move"`（别名 `transform`）、`"disable_collision"`（别名 `no_collision`/`remove_collision`）。 |
| `entity_class` | `string` | 否 | `"*"` | 精确匹配的 Frostbite RTTI 类名（如 `"ClientStaticModelEntity"`、`"ClientBreakableModelEntity"`）；`"*"` 表示不限制类名。 |
| `match_asset` | `string` | 否 | `""` | 资产名子串（不区分大小写）或 `0x...` 实体 VA 地址；为空时仅依赖 `entity_class` 与空间球域。 |
| `replace_asset` | `string` | `replace_mesh` 必填 | `""` | 目标替换网格名（需存在于已加载关卡中）。 |
| `center` | `float[3]` | 否 | `null` | 空间过滤球心 `[x, y, z]`，需与 `radius > 0` 同时提供才生效。 |
| `radius` | `float` | 否 | `0` | 空间过滤半径（米）。 |
| `offset` | `float[3]` | 否 | `null` | 位移增量 `[dx, dy, dz]`（常用于 `move` 或叠加偏移）。 |
| `target_pos` | `float[3]` | 否 | `null` | 目标绝对世界坐标 `[x, y, z]`（用于 `move`）。 |

### 示例
```json
{
  "world_rules": [
    {
      "action": "delete",
      "entity_class": "ClientStaticModelEntity",
      "match_asset": "Props/Sandbag",
      "center": [120.5, 18.0, -45.2],
      "radius": 20.0
    },
    {
      "action": "replace_mesh",
      "entity_class": "*",
      "match_asset": "Fence_Wood",
      "replace_asset": "Fence_Iron",
      "offset": [0.0, 0.25, 0.0]
    },
    {
      "action": "disable_collision",
      "entity_class": "ClientBreakableModelEntity",
      "match_asset": "GlassPanel"
    }
  ]
}
```

---

## 3. `asset_rules`（武器与士兵部件网格覆写规则）

由 `AssetComposer` 在引擎线程安全执行，默认带骨骼/网格类型兼容性校验，防止出现崩溃或严重穿模。

### 字段说明

| 字段 | 类型 | 必填 | 默认值 | 说明 |
|---|---|---|---|---|
| `kind` | `string` | 是 | `"replace_weapon"` | 支持：`"replace_weapon"`、`"replace_soldier_part"`（别名 `"replace_part"`）、`"add_soldier_part"`（别名 `"add_part"`）。 |
| `match` | `string` | 视类型而定 | `""` | 目标匹配关键字（如武器名或士兵现有部件资产名子串）。 |
| `view` | `string` | 否 | `"both"` | 仅用于武器替换：`"1p"`、`"3p"` 或 `"both"`。 |
| `target` | `string` | **是** | — | 目标网格资产名（非空）。 |
| `index` | `int` | 否 | `-1` | 士兵部件定制槽位索引；`-1` 表示匹配对应关键字的全部槽位。 |
| `allow_cross_type` | `bool` | 否 | `false` | 是否允许跨 `MeshType`（Rigid / Skinned / Composite）强制替换，默认关闭以保证安全。 |

### 示例
```json
{
  "asset_rules": [
    {
      "kind": "replace_weapon",
      "match": "Hellriegel",
      "view": "both",
      "target": "Lewis",
      "allow_cross_type": false
    },
    {
      "kind": "replace_soldier_part",
      "match": "Helmet",
      "target": "Cap_Officer",
      "index": -1,
      "allow_cross_type": false
    }
  ]
}
```
