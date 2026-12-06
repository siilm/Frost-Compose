# Level 2 — Architecture Contracts & Module Rules

> **Load Condition**: Read this file whenever creating a new module, altering directory structure, touching `runtime/sdk/`, changing Hook/IPC contracts, or refactoring `runtime/core/` vs `runtime/bf1/`.

---

## 1. Repository Layout & Strict Dependency DAG

```text
launcher/       -> depends on Windows API only (loads runtime/fc_runtime.dll; never links bf1 internals)
runtime/core/   -> engine-agnostic kernel (zero BF1 headers, zero Frostbite structs; owns HookHub, ResourceRegistry, ConflictSolver)
runtime/bf1/    -> depends on runtime/core/ (BF1-specific RTTI, world, camera, factory, assets)
runtime/sdk/    -> pure C11/C ABI headers (fc_sdk.h); zero C++ STL, zero internal core/bf1 headers
app/            -> .NET 10 (net10.0-windows) WPF console & ModUI.Contracts; communicates via Named Pipe IPC & mod.json manifests (zero csproj references to mods/)
mods/           -> [EXTERNAL / GITIGNORED] runtime mod packages (mods/<id>/ or .fcmod zip); depends ONLY on runtime/sdk/ & FrostCompose.ModUI.Contracts; NEVER committed to core repo
```

### Dependency Invariants
- `runtime/core/` must compile and unit-test cleanly without any BF1 binary or Frostbite headers.
- Circular dependencies between `runtime/bf1/` subsystems are prohibited:
  - `typeinfo/` is the leaf dependency (depends only on `core/`).
  - `world/`, `camera/`, `factory/`, and `assets/` may depend on `typeinfo/` and `core/`.
  - `factory/` and `camera/` may consume read-only services from `world/`, never vice versa.
- No module outside `runtime/bf1/` may dereference raw Frostbite pointers directly.

---

## 2. Core Runtime Contracts (`runtime/core/`)

### 2.1 Pattern Scanner
- Scan executable sections of the target module (`bf1.exe`) using IDA-style masked byte patterns (`48 8B 05 ? ? ? ?`).
- Require **unique match** (match count == 1) by default. Ambiguous matches (count > 1) or misses (count == 0) must fail closed, log the pattern name and count, and disable only the dependent subsystem rather than writing to an invalid address.

### 2.2 Hook Hub, Inline Hook Engine, ResourceRegistry & Byte Audit
- Engine and mod hooks are owned centrally by `HookHub` (`runtime/core/`) or typed primitives (`VTableHook`, `StubHook`), never installed ad-hoc by multiple subsystems on the same target address.
- The near-address inline hook / trampoline engine lives in `runtime/core/` and is exposed to mods through `FcHostApi::hook_inline` (supporting `EXCLUSIVE` and `SHARED_CHAIN` modes with deterministic priority ordering), eliminating duplicated per-mod hook allocators.
- Installation must perform:
  1. Address & alignment validation (plus module-bounds validation for `VTableHook`);
  2. Prologue / expected-byte check (`EXPECT`) when patching inline call sites or `.link` `E9` stubs (`StubHook`);
  3. Conflict arbitration against `ResourceRegistry` (rejecting unwaived `EXCLUSIVE` collisions with `FC_ERR_CONFLICT` and automatic rollback of the failing mod's claims);
  4. Atomic registration / slot swap (`InterlockedExchangePointer`) with in-flight `ScopedCall` reference counting.
- **External Byte Integrity Audit**: After each mod-loading wave (`early` and `runtime`), `fc_runtime` verifies managed hook entry bytes against expected snapshots to detect unmanaged/closed-source modules overwriting managed hooks and immediately surfaces an `ExternalMemoryCollision` diagnostic.
- Every hook must support clean uninstallation in reverse order during `DLL_PROCESS_DETACH` / manual unload, waiting for in-flight hook invocations to drain before freeing trampolines or unloading external mod DLLs.

### 2.3 Memory Safety & Logging
- Wrap untrusted game pointer reads in a dedicated SEH helper (`fc::mem::safe_read<T>`) that validates canonical user-mode x64 address bounds before dereferencing.
- Never throw C++ exceptions across engine callbacks, Hook trampolines, or C ABI boundaries.
- Structured log format: `[ISO-8601 UTC] [LEVEL] [subsystem] message | key=value ...` written to a dedicated runtime log file (never inside BF1's protected install folders unless explicitly configured; default next to Frost Compose runtime directory).

### 2.4 Named Pipe IPC (`\\.\pipe\FrostCompose`)
- Framing: 4-byte little-endian unsigned length prefix + UTF-8 JSON-RPC 2.0 payload (cap max message size at 4 MiB).
- Threading invariant:
  - Pipe I/O runs exclusively on a dedicated background worker thread.
  - Commands that touch Frostbite engine state (`GameWorld`, `EntityIterator`, `PhysicsRayQuery`, `RenderView`) **must** enqueue into a thread-safe command queue drained on a known safe engine tick/render hook, then return serialized snapshots to the I/O thread.
  - Never invoke Havok raycasts or Frostbite virtual methods directly from the IPC worker thread.
- **Diagnostics IPC Contract**: `fc_runtime` starts the Named Pipe server *before* loading `early` and `runtime` mods and exposes `get_mod_diagnostics` (and enriched `list_mods`) returning per-mod 5-state lifecycle (`active`, `partial`, `yielded`, `conflict_blocked`, `failed`), effective claimed resources, load order, and structured `conflicts[]` so WPF displays startup conflicts immediately during game boot.

---

## 3. BF1 Engine Layer Contracts (`runtime/bf1/`)

1. **`typeinfo/` (RTTI Foundation)**
   - Discovers `FirstTypeInfo` via AOB scan, walks the linked list once on attach, and builds an immutable lookup table (`name -> TypeInfo*`, `class_id -> ClassInfo*`).
   - Supports dumping the full catalog to JSON for offline inspection and regression diffs.
2. **`world/` (Entity & Physics Observation)**
   - Resolves `ClientGameContext` -> `ClientLevel` -> `GameWorld` dynamically on each tick; gracefully handles null pointers during menus, map transitions, and round resets.
   - Exposes value-type snapshots (`FcEntitySnapshot`: id, type name, team, health, world transform 4x4, velocity, flags) so consumers never hold raw `Entity*` across frames.
   - Wraps `IPhysicsRayCaster::PhysicsRayQuery` strictly for game-thread callers.
3. **`camera/` (Camera Override, Frame-Tick & Input Suppression Primitives)**
   - Exposes pure framework primitives ONLY (zero mod-specific keybinds or flight controls): `get_current_camera_pose`, `set_camera_override`, `clear_camera_override`, `set_input_suppressed`, and engine-thread `register_frame_callback`.
   - Hooks `GameRenderer::vtable[8]` (draining `EngineCommandQueue` & mod frame callbacks) and `RenderView::CopyToWorldView` (`StubHook`) so overrides apply uniformly to both UI/HUD (`GR+0x60`) and 3D World GPU views (`GR+0x7720`).
   - Input suppression (`WndProc` subclassing) is scoped and reversible (auto-released on level transition, mod unload, or runtime detach).
   - Experimental/local mods (such as local FreeCam) live outside the tracked framework in gitignored `tools/local/local_mods/` and consume `FcHostApi` exclusively through `runtime/sdk/fc_sdk.h`.
4. **`factory/` (World Composition / Entity Interception)**
   - Intercepts entity creation (`EntityFactory` / `SubWorldData`) and `StaticModelGroupEntityData` instance loading against declarative match rules (blueprint/type name + spatial bounds).
   - **Physics parity rule**: Deleting a map component must suppress or remove its corresponding Havok collision body/instance as well as its visual mesh; never leave invisible collision walls.
   - **Bundle safety rule**: Replacements must verify the target asset/blueprint is loaded in the active level bundle before substituting pointers.
5. **`assets/` (Asset Composition)**
   - **L1 (Runtime Redirection)**: Swaps asset references (`SkinnedMeshAsset`, weapon/soldier customization containers) with skeleton-compatibility validation and fallback to stock asset on mismatch.
   - **L2 (VFS Bridge)**: Read-only overlay mounting for externally compiled Frostbite asset bundles; never mutates original `.cas`/`.cat`/`.toc`/`.sb` files on disk.

---

## 4. C ABI Plugin Boundary (`runtime/sdk/fc_sdk.h`)

- Pure C11 compatible (`#ifdef __cplusplus extern "C" { #endif`).
- Every exported table and struct begins with `uint32_t struct_size;` and `uint32_t abi_version;`.
- **Backward-Compatible Evolution**: New `FcHostApi` members are appended strictly at the end of the struct; callers check `abi_version` / `struct_size` before invoking v2+ slots so v1 mod DLLs remain ABI-safe.
- All engine objects crossing the boundary use opaque typed handles (`typedef struct FcEntityHandle* FcEntity;`) or plain POD structs (`FcRuntimeInfo`, `FcCameraPose`, `FcHostApi`, `FcConflictInfo`)—never C++ classes, `std::string`, `std::vector`, or compiler-specific allocator ownership.
- Every function returns an explicit `FcResult` status enum (`FC_OK = 0`, negative error codes, including `FC_ERR_CONFLICT = -9`).
- External/local C-ABI mod DLLs export `fc_mod_init(const FcHostApi* host)` and `fc_mod_shutdown(void)`, loaded via `RuntimeHost` in **deterministic topological order** (never filesystem alphabetical order). On shutdown, `fc_mod_shutdown()` runs in reverse load order before engine hooks drain and before `FreeLibrary()`.
- **Startup Synchronous Claim & Probe-then-Claim Contract (v2)**:
  - Mods must claim all logical resources / hooks synchronously inside `fc_mod_init()` via `claim_resource` / `hook_inline` (even if a late native hook attaches once a delayed DLL like `JavaScriptCore.dll` loads, its logical resource key must be claimed during `fc_mod_init()`).
  - Mods adapting to another mod may probe via `is_mod_enabled` / `is_resource_claimed` during `fc_mod_init()`, claim only non-conflicting resources, and report `partial` state explicitly via `set_mod_runtime_state`.

---

## 5. Unified Mod Morphology & Conflict Detection Contract

> Full Chinese specification & schemas: [`docs/mod-architecture-and-conflicts.md`](../mod-architecture-and-conflicts.md).

1. **Unified Package Morphology (`mods/<mod-id>/` & `.fcmod` zip)**
   - A single `mod.json` (v2, backward-compatible with v1) governs up to 4 composable payloads:
     1. **Code** (`runtime_dll`): C-ABI native DLL using `fc_sdk.h`.
     2. **Rules** (`rules/`): Zero-code declarative JSON rules consumed directly by `WorldComposer` and `AssetComposer`.
     3. **Assets** (`assets/`): Frost Compose native static asset overlays and future native VFS overlays (Frost Compose is strictly `.fcmod`-native and does **not** support Frosty `.fbmod` formats in core).
     4. **UI** (`config_schema` Tier-1 or `ui_assembly` Tier-2): Declarative or `.NET 10` WPF config plugin.
2. **Four-in-One `ResourceClaim` Conflict Model**
   - Every conflict source—semantic capabilities (`cap:*`), auto-extracted declarative rules (`rule:*`), native asset overlay paths (`vfs:*`), and native runtime hooks (`hook:*`)—lowers into one tuple: `(ResourceKey, AccessMode, OwnerMod, Priority, CompatibleWith)`.
   - **Access Modes** prevent false positives:
     - `observe` (read-only): never conflicts.
     - `layer` / `lease` (priority-chained or dynamic focus-stack rental, e.g., `freecam` + `camrecord` camera usage): never hard-blocked.
     - `replace` (resident global replacement, e.g., offline host stack): triggers default conflict unless waived.
   - **Single-Sided `compatible_with` Waiver**: An adapting mod declares `{ "mod", "version", "on": [...], "load_after", "mode": "cooperate" | "yield" }` without modifying the target mod; version mismatch expires the waiver automatically.
3. **5-State Mod Lifecycle & Enforcement Policy**
   - States: `Active`, `Partial`, `Yielded` (pre-launch resolved `yield` skips loading the yielded DLL cleanly), `ConflictBlocked`, `Failed`.
   - **Physical/Fatal conflicts** (unwaived `EXCLUSIVE` native hook collision, missing hard `depends`, ABI mismatch, external byte tampering) fail closed at startup with automatic rollback.
   - **Semantic `replace` conflicts** (unwaived) are highlighted prominently pre-launch while **always permitting explicit user-initiated Force Launch**.
   - **SSOT**: Static resolution rules are identical across C# (WPF) and C++ (`fc_runtime`), verified by shared JSON test vectors.

---

## 6. Toolchain & Build Conventions

- **Runtime & Launcher**: C++20, Windows x64, Unicode (`UNICODE` / `_UNICODE`).
  - Target binary (`bf1.exe`) uses **MSVC x64 ABI**. When building with MinGW-w64 UCRT64 (`g++`), be explicit about calling conventions (`__fastcall` / standard Win64 ABI), struct packing (`#pragma pack` / `static_assert(sizeof(...))` & `offsetof(...)`), and **never** rely on compiler-specific C++ name mangling or MSVC-only RTTI layouts when interfacing with `bf1.exe`—use explicit vtable index wrappers and raw offset accessors.
  - Keep third-party dependencies minimal and vendored/pinned (e.g., MinHook or SafetyHook; optional lightweight JSON parser).
- **Desktop GUI**: `.NET 10 (LTS)` targeting `net10.0-windows` with WPF native Fluent styling (`TreatWarningsAsErrors=true`, zero third-party NuGet). Do not use EOL `.NET 8`/`.NET 9` or WebUI shells.

---

## 7. Change & Documentation Synchronization Rules

- Any newly discovered AOB pattern, binary fingerprint, or verified struct offset must be recorded in `docs/reverse-engineering-notes.md` in the same change set.
- Any structural change to module boundaries, IPC protocol, or `fc_sdk.h` ABI must update this file (`docs/agents/level-2-architecture.md`) and `docs/architecture.md`.
- Deep, hard-won debugging discoveries must be distilled into `docs/agents/level-3-pitfalls.md` using the terse `Symptom -> Root Cause -> Fix / Rule` format.
