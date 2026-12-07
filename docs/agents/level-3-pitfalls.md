# Level 3 — Deep Pitfalls & Hard-Won Fixes

> Only record deep, hard-to-diagnose pitfalls in terse `Symptom -> Root Cause -> Fix / Rule` form.

## 1. MinGW-w64 `g++ -shared` silently keeps dynamic `libstdc++-6.dll` dependency
- **Symptom**: `fc_runtime.dll` builds cleanly with `-static -static-libgcc -static-libstdc++ -Wl,-Bstatic -lwinpthread -Wl,-Bdynamic`, yet `objdump -p` still lists `libstdc++-6.dll`, causing `LoadLibraryW` inside BF1 to fail when MSYS2 is not on the game process's `PATH`.
- **Root Cause**: Switching back to `-Wl,-Bdynamic` before GCC appends its implicit trailing `-lstdc++` overrides static binding for shared libraries.
- **Fix / Rule**: Pass `-static-libgcc -static-libstdc++ -Wl,-Bstatic -lstdc++ -lwinpthread -Wl,-Bdynamic` explicitly and keep the `objdump -p` import-table assertion in `scripts/build.ps1`.

## 2. BF1 anonymous `ArrayTypeInfo` nodes have empty `m_Name` (`""`)
- **Symptom**: Walking `FirstTypeInfo` stops prematurely at ~108 nodes when rejecting empty `m_Name`; conversely, blindly accepting any empty `m_Name` during reverse backtracking steps one slot past the true list head onto `g_FirstTypeInfo - 8`.
- **Root Cause**: Frostbite 3 BF1 represents anonymous array types with `m_Name` pointing to a NUL byte (`""`), `m_Flags == 0x0041` (`basic_type == 4`), `m_TotalSize == 8`, and element `TypeInfo*` at `TypeInfoData + 0x20`.
- **Fix / Rule**: Allow empty `m_Name` during list walks (resolving `<ElementType>[]` via `+0x20`), and during reverse backtracking accept empty-name nodes only when `flags == 0x0041 && total_size == 8`.

## 3. BF1 `Class` BasicType code & `ClassInfoData::m_Fields` layout differ from BF4
- **Symptom**: All classes report `is_class == false` and zero parsed fields despite valid `TypeInfo` pointers.
- **Root Cause**: In BF1 Frostbite 3, `(m_Flags >> 4) & 0x1F` encodes `Class = 3` (not BF4's `2`, which is `ValueType/Message`), `m_Alignment` (`+0x18`) and `m_FieldCount` (`+0x1A`) are `uint16_t`, `m_CreateFunc` sits at `+0x28`, and `FieldInfoData* m_Fields` sits at `+0x30`.
- **Fix / Rule**: Use `kBasicTypeClass = 3`, `RawTypeInfoData::field_count` (`uint16_t` at `+0x1A`), and `RawClassInfoData::fields_ptr` at `+0x30` (`sizeof == 0x38`).

## 4. `SpatialEntity::vtable[25]` (`+0xC8`) is `ComputeBoundingBox` (`0x60` bytes), not `0x40`-byte `GetTransform`
- **Symptom**: Calling `vtable[25](entity, &mat4)` with a 64-byte `Mat4` buffer causes an immediate stack corruption crash in BF1.
- **Root Cause**: `vtable[25]` copies `0x60` bytes (`Mat4 transform` + `Vec4 aabb_min` + `Vec4 aabb_max`) via aligned `movaps` stores (`[rdx+0x00..0x50]`), overflowing a 64-byte `Mat4` by 32 bytes.
- **Fix / Rule**: Always pass an `alignas(16)` `TransformAABB` buffer of at least `0x60` bytes (we allocate `0x80` bytes with a guard tail).

## 5. `RenderView + 0x00` is local 1P camera-relative transform, not world space
- **Symptom**: In first-person infantry gameplay, `RenderView + 0x00` reports eye-height local coordinates like `(-0.06, 1.56, -0.04)`, causing world raycasts to miss all geometry.
- **Root Cause**: BF1 stores the true world-space camera transform at `RenderView + 0x40` (and `m_ViewMatrixInverse` at `+0x320`), whereas `+0x00` is camera-origin-relative in 1P.
- **Fix / Rule**: Always read world-space camera pose from `RenderView + 0x40` (`kRvWorldTransform`), and update `+0x00`, `+0x40`, and `+0x320` together during FreeCam override.

## 6. Overriding only `GameRenderer + 0x60` moves HUD icons but leaves the 3D scene bound to the soldier
- **Symptom**: Enabling FreeCam moves 3D-to-2D HUD interaction icons (e.g., vehicle prompts), while the actual rendered 3D world remains locked to the first-person soldier view.
- **Root Cause**: `GameRenderer` double-buffers `RenderView` (`GR + 0x60` -> `GR + 0x90` feeds UI/HUD, while `GR + 0x7720` -> `GR + 0x7750` feeds the 3D world GPU render thread via `RenderView::CopyToWorldView` at `.link` stub `0x140F72590`).
- **Fix / Rule**: Hook `RenderView::CopyToWorldView` (`0x140F72590`) via `StubHook` and override both `GR + 0x60` and `GR + 0x7720` (`+0x00`, `+0x40`, zero `+0x80` origin, `+0x2A0`, `+0x2E0`, `+0x320`, `+0x460`).

## 7. Moving static entities out of Havok world AABB (`Y - 5000`) breaks `EventId_Enable` physics restoration
- **Symptom**: After deleting a `ClientStaticModelEntity` by burying its transform at `Y - 5000` and firing `EventId_Disable` (`0xF90216B1`), calling `EventId_Enable` (`0x8BA423E4`) before restoring its original transform leaves Havok collision permanently missing at the restored coordinates.
- **Root Cause**: `EventId_Disable` already removes both the `WorldRenderScene` visual handle and Havok physics bodies natively; calling `EventId_Enable` while the entity transform is outside Havok's broadphase bounds causes Havok to skip re-adding the body, and subsequent `SetTransform` (`vtable[27]`) does not teleport static bodies when `TeleportPhysicsOnTransformChanges == false`.
- **Fix / Rule**: Delete via native `EventId_Disable` (`0xF90216B1`) alone (zero underground teleport hack). For move or restore operations, always bracket mutations in `EventId_Disable -> mutate MeshModel / SetTransform -> EventId_Enable`.

## 8. Offline BF1 runs a local `ServerGameWorld` (`world_id=1`); removing only `Client*` collision causes soldier rubber-banding
- **Symptom**: Disabling Havok collision on a `ClientBreakableModelEntity` makes client `PhysicsRayQuery` pass straight through the wall and lets the player's camera push into the wall, yet the soldier is repeatedly snapped/blocked back outside.
- **Root Cause**: Even offline, `BF1OFFLINE.exe` hosts both `ClientGameWorld` (`world_id=0`, encrypted list at `ClassInfo + 0x60`) and a local authoritative `ServerGameWorld` (`world_id=1`, unencrypted list at `Server* ClassInfo + 0x80`). Client prediction enters the wall while the paired `Server*` Havok rigid body rejects movement.
- **Fix / Rule**: Pair every `Client*` collision/delete/move mutation with its matching `Server*` entity (same `EntityData*` at `+0x30` and matching transform) and call `PhysicsComponent::vt[32] (+0x100)` -> `vt[28] (+0xE0)` on both Client and Server physics components.

## 9. Passing a non-`Entity` class (e.g. `ClientMeshComponent`) to `EntityIterator` crashes BF1
- **Symptom**: Querying `list_entities` with a `Component` class crashes `BF1OFFLINE.exe` inside `EntityIterator::Next`.
- **Root Cause**: Non-`Entity` `ClassInfo` descriptors are only `0x50` bytes (`sizeof(RawClassInfo)`); only `Entity` subclasses allocate the extended `EntityClassInfo` linked-list heads at `+0x60` (`+ ((world_id + 3) << 5)`). Reading `+0x60` on a component reads neighboring static data as an encrypted list head.
- **Fix / Rule**: Always verify RTTI inheritance (`is_subclass_of(class, "Entity")`) before invoking `EntityIterator::Next`, and verify `is_subclass_of(class, "SpatialEntity")` before invoking `vtable[25]` (`ComputeBoundingBox`).

## 10. `SuperBundleManager::mountSuperBundle` (`vtable[1]`) returns `0` on success, and `RM_loadBundle` must never block the render thread or load a second root level bundle
- **Symptom**: Treating `sbm->vt[1]`'s `0` return as failure misreports a successful mount; loading a root level bundle (e.g. `xpack2/levels/mp/mp_tsaritsyn/mp_tsaritsyn`) into `Comp[0]` (`"Static"`) or an active level's `Comp[3]` (`"Game"`) exits BF1.
- **Root Cause**: `sbm->vt[1]` (`0x14037D2B0`) returns `0` (`S_OK` / `void`) while inserting into `sbm + 0xF8`; `ResourceLoader` synchronizes GPU resource creation with the DX11 render thread; and root level bundles contain `LevelData`/`Terrain`/`Enlighten` singletons and duplicate EBX partitions that conflict with the active map (unlike standalone `_bpb` bundles such as `weapons/gewehr98_1p_bpb` or `weapons/mosinnagant1891_1p_bpb`, which stream cleanly into `Comp[3]`).
- **Fix / Rule**: Verify mounts empirically against `sbm + 0xF8`, invoke `RM_loadBundle` + `RM_isTicketDone` on a non-render thread (IPC worker), default to `Comp[3]` (`"Game"`), and block root level bundle paths unless explicitly overridden.

## 11. Appending a new `ClientSoldierCustomizationComponent` entry with `mesh_handle = 0xFFFFFFFF` does not render
- **Symptom**: Incrementing `ClientSoldierCustomizationComponent + 0x64` (`count: 11 -> 12`) with a valid `MeshSet*`/`Variation*` and `mesh_handle = 0xFFFFFFFF` does not crash, yet the appended accessory does not appear in 3P.
- **Root Cause**: Replacing `(MeshSet*, MeshMaterialVariation*)` on an existing slot (`[0..10]`) reuses its already-registered `WorldRenderScene` handle (`+0x30`), whereas a newly appended slot with an unregistered handle is skipped by the renderer.
- **Fix / Rule**: Prefer in-place replacement of existing customization slots (`asset_replace_soldier_part`) unless registering a new `WorldRenderScene` handle.

## 12. Gating built-in offline LSX bootstrap on `OriginSessionKey` hangs `BF1OFFLINE.exe` before `WinMain`
- **Symptom**: `BF1OFFLINE.exe` launches, unpacks in memory, and `fc_runtime.dll` attaches cleanly, yet the game hangs indefinitely without a window and `FirstTypeInfo` stays empty (`typeinfo_hits=0`).
- **Root Cause**: In pure FC offline mode (`!has_relaunch_bootstrap`), `fc_launcher.exe` sets `OriginSessionKey` in the child environment before `CreateProcessW`. Gating `RuntimeHost::ensure_offline_lsx_bootstrap()` on `!is_bf1_bootstrapped_env()` (which checks `OriginSessionKey`) causes `fc_runtime.dll` to skip loading `2042LSX.dll` and redirecting `ws2_32!connect` (`3215/3216 -> 30721`), leaving `dbdata.dll` blocked waiting on an unbound LSX port.
- **Fix / Rule**: Gate `ensure_offline_lsx_bootstrap()` only on `GetModuleHandleW(L"2042LSX.dll") == nullptr && !has_external_lsx_bootstrap_env()` (`BF1_PORT_BOOTSTRAPPED`), never on `OriginSessionKey`.

## 13. Isolated mods under `mods/<id>/` fail `LoadLibraryExW("<mod_dir>\\2042LSX.dll", NULL, 0x1100)` (`error=126`) and abort Sparta online emulation
- **Symptom**: Pure offline mode works; enabling an isolated `cap:bf1.bootstrap.relaunch` `.fcmod` under `mods/<id>/` either stalls before `_initterm` (`typeinfo_hits=0`, no window) when `fc_runtime` skips built-in LSX, or reaches the main menu with BF1 stuck at `"online features will be unavailable"` even after `fc_runtime` loads `2042LSX.dll`.
- **Root Cause**: External offline DLLs residing in `mods/<id>/` compute `<self_dir>\2042LSX.dll` and call `LoadLibraryExW(..., NULL, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS)`, failing with `ERROR_MOD_NOT_FOUND (126)` because `2042LSX.dll` lives in `<game_dir>\`. On failure, the mod aborts its entire `runtime_init` (`frontend=0`, skipping Sparta JSC hooks) while lower-priority `cap:bf1.offline_host` mods already yielded.
- **Fix / Rule**: In the child `BF1OFFLINE.exe` process, run `ensure_offline_lsx_bootstrap(true)` via `InlineHookManager` *before* disk SHA-256 and `unpack_probe` (including a reversible `kernelbase!LoadLibraryExW` redirect mapping missing `*\2042LSX.dll` lookups to `<game_dir>\2042LSX.dll`, since `2042LSX!LSX_Init` is idempotent), and keep `load_manifest_mods_for_stage("early")` strictly *after* `unpack_probe` completes.

## 14. PowerShell `$env:TEMP` 8.3 short path vs `Get-ChildItem` long path corrupts zip relative paths
- **Symptom**: Self-contained release zips built on GitHub Actions (`windows-latest`) nest app binaries under a truncated 3-char folder like `4a8/` instead of the zip root.
- **Root Cause**: `$env:TEMP` uses an 8.3 short path (`C:\Users\RUNNER~1\...`) while `Get-ChildItem` returns the expanded long path (`C:\Users\runneradmin\...`, 3 chars longer), shifting `$_.FullName.Substring($AppBinDir.Length)` into the temp folder name.
- **Fix / Rule**: Stage `dotnet publish` under a repo-local directory, normalize the base path via `(Resolve-Path -LiteralPath ...).ProviderPath`, and assert `StartsWith($prefix)` before slicing relative paths.
