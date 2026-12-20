# Frost Compose Changelog

All notable changes to this project will be documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.0.0/),
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [0.3.0] - 2026-xx-xx

### 新增

- 基于 [Marne](https://marne.io/) 的 Dedicated Server，支持桌面多实例管理和独立的无界面守护程序，方便各类机器主持。
- 基础的命令行模组管理、服务端配置校验、状态查询、停止和重启。
- 加入了游戏内UI，你现在可用方便地管理武器限制、BOT武器限制（单独）、Admin、手动弹窗或全屏喊话。

### 升级说明

- 基于Msk大佬发行的Alpha 0.4补丁，加之EA方面去除了D加密，Datapack已升级，需使用 Build 5161504 对应的 Datapack v3 和适配 ABI v4、Manifest v4 的模组。
- 桌面轻量版需安装 .NET 10 Desktop Runtime x64；`-full` 包自带运行时（但更大）；`-server` 面向希望使用命令行主持的使用者，配置示例见 `server.example.json`。
- 其它性能优化。