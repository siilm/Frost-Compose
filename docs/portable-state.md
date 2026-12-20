# 模组数据管理

安装根取自启动器所在目录。启动器位于 `bin` 或 `build` 时用其父目录。搬迁时先退出所有实例，再复制整套安装。外部指定的绝对路径需另行确认。

| 目录 | 用途 |
|---|---|
| `mods/` | 已安装的只读发行包。只有安装、升级和移除改变内容 |
| `shared_assets/` | 按资产 ID 和 SHA-256 存放独立的 asset.json 与大文件。包哈希包含声明，大文件独立验真 |
| `mods-data/@fc/` | 启用清单、状态锁、迁移记录和可重建的 asset-verification 缓存 |
| `mods-data/<id>/` | config.json 与 config.meta.json、个人数据、logs、cache、workspaces/实例ID |

默认集合用 `mods-data/@fc/enabled_mods.json`。首次未选择时按各清单默认值启用，显式空数组禁用所有模组。损坏的清单阻止启动。指定其他 `--mods-dir` 后使用独立的 `@fc/selections/` 文件，其键取规范路径 SHA-256 前 32 个十六进制字符。移动该集合后须重新选择。启用选择和用户状态不计入 PackageHash。仅声明同步的有效配置影响 GameplayConfigHash。

## 从旧版导入

在模组页打开「数据管理」。先停掉包括独立服务端在内的所有实例，再备份并检查冲突。以下命令从安装根执行。

```powershell
.\bin\fc_launcher.exe state inspect --json
.\bin\fc_launcher.exe state backup --out .\backups\before-import
.\bin\fc_launcher.exe state migrate
.\bin\fc_launcher.exe state migrate --import-assets
.\bin\fc_launcher.exe state reset example-mod
```

旧来源为 `config/<id>/`、原集合的 enabled_mods.json 和 `%LOCALAPPDATA%/FrostCompose/shared_assets`。可传 `--source-config-dir`、`--legacy-assets-dir`、`--mods-dir`、`--shared-assets-dir`。导入前请对照冲突路径，手动备份并移开确定要替换的目标后再重试。新安装没有用户数据时可直接检查。备份目标必须新建或为空。默认备份包含个人文件与各集合启用清单，排除日志、锁、缓存及工作区。reset 删除指定模组全部用户状态，保留包和启用选择。

迁移在目标卷暂存、校验并逐文件原子发布。失败时撤回本次新增的状态文件。异常断电后再次运行相同命令，内容相同的文件跳过，最后写入 `@fc/migration.json`。原件保留。大资产仅在明确选择时验真导入，已经成功发布的独立资产可在重试时复用。也可在桌面选择「沿用旧资产仓」，随后可切回便携仓。

## 验真和维护

运行与验证不改写安装树。复验记录按仓库、资产和摘要隔离。记录缺失、身份不匹配或无法获取 USN 时完整流式计算 SHA-256。缓存不可写时本次仍须通过完整校验。

多套安装共用仓库时，使用 `asset import` 指定对应 `--mods-dir` 登记各消费者。清理前用 `asset gc --dry-run`，重复传入所有使用该仓库的 `--mods-dir`，包括只读接入的集合。无法从只读运行发现未登记的离线安装。缺失登记表或已登记目录不可验证时保留版本。维护与使用同一仓库的运行实例互斥。改用其他仓库时，桌面、CLI 与专服配置 `shared_assets_dir` 要指向同一个位置。
