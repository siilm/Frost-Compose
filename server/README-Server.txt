Frost Compose — Dedicated Server Package (Zero-WPF Native)
==========================================================

Layout:
  bin\fc_server.exe      Headless supervisor daemon (config, bounded crash restart, log rotation, control API)
  bin\fc_launcher.exe    Native launcher & CLI mod/asset manager
  bin\fc_runtime.dll     Frost Compose native runtime (ABI v4)
  datapacks-v3\          Place verified Build 5161504 Datapack v3 folder here
  mods\                  Installed .fcmod payloads (read-only at runtime)
  shared_assets\         Content-addressed .fcasset external asset store (read-only at runtime)
  mods-data\@fc\         Enabled mod selection (enabled_mods.json) and asset verification cache
  mods-data\<mod-id>\    Mod settings (config.json), logs, cache and per-instance workspaces
  logs\                  Rotating supervisor logs (outside game/datapack/mods trees)
  server.example.json    Copy to server.json and fill datapack_dir / game_assets_dir

Quick Start:
  1. Copy server.example.json -> server.json and configure datapack_dir & game_assets_dir.
  2. Manage mods without desktop UI:
       .\bin\fc_launcher.exe mod install --file <path.fcmod> --mods-dir .\mods
       .\bin\fc_launcher.exe mod list    --mods-dir .\mods --profile server
       .\bin\fc_launcher.exe mod verify  --mods-dir .\mods --profile server
  3. Validate config and start supervised dedicated server:
       .\bin\fc_server.exe validate --config .\server.json
       .\bin\fc_server.exe run      --config .\server.json
  4. Control running supervisor from another terminal:
       .\bin\fc_server.exe ctl status  --pipe \\.\pipe\FrostCompose_server_server-01
       .\bin\fc_server.exe ctl restart --pipe \\.\pipe\FrostCompose_server_server-01
       .\bin\fc_server.exe ctl stop    --pipe \\.\pipe\FrostCompose_server_server-01
       .\bin\fc_server.exe ctl ipc     --pipe \\.\pipe\FrostCompose_server_server-01 --method status --params "{}"

Note:
  - Remote TCP HTTP control API is disabled by default (control_api.tcp_enabled=false).
  - HTTP is status-only without authentication. A token also permits daemon.stop and daemon.restart.
  - Non-loopback TCP requires at least 16 token characters. Use a trusted network or TLS proxy.
  - runtime.ipc and daemon.reload_config are local pipe only. Never log or publish the token.
  - on_ready_ipc runs after mods_ready. Required failures stop the child; fix config then restart.
  - A requested child exit leaves the supervisor waiting_for_restart. Use ctl restart for a fresh process.
  - ctl stop shuts down the supervisor too. Open incoming ports manually for remote play.
