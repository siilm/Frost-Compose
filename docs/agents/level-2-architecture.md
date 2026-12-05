# Level 2 — Architecture Contracts & Module Rules

> **Load Condition**: Read this file whenever creating a new module, altering directory structure, touching `runtime/sdk/`, changing Hook/IPC contracts, or refactoring `runtime/core/` vs `runtime/bf1/`.

---

## 1. Repository Layout & Strict Dependency DAG

```text
launcher/       -> depends on Windows API only (loads runtime/fc_runtime.dll; never links bf1 internals)
runtime/core/   -> engine-agnostic kernel (zero BF1 headers, zero Frostbite structs)
runtime/bf1/    -> depends on runtime/core/ (BF1-specific RTTI, world, camera, factory, assets)
runtime/sdk/    -> pure C11/C ABI headers (fc_sdk.h); zero C++ STL, zero internal core/bf1 headers
mods/           -> [DEFERRED] depends ONLY on runtime/sdk/
app/            -> [DEFERRED] .NET 10 (net10.0-windows) WPF; communicates ONLY via Named Pipe IPC & compose manifests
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

### 2.2 Hook Hub, VTableHook & StubHook
- Engine hooks are owned centrally by `HookHub` or typed primitives (`VTableHook`, `StubHook`), never installed ad-hoc by multiple subsystems on the same target address.
- Installation must perform:
  1. Address & alignment validation (plus module-bounds validation for `VTableHook`);
  2. Prologue / expected-byte check (`EXPECT`) when patching inline call sites or `.link` `E9` stubs (`StubHook`);
  3. Atomic registration / slot swap (`InterlockedExchangePointer`) with in-flight `ScopedCall` reference counting.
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
- All engine objects crossing the boundary use opaque typed handles (`typedef struct FcEntityHandle* FcEntity;`) or plain POD structs (`FcRuntimeInfo`, `FcCameraPose`, `FcHostApi`)—never C++ classes, `std::string`, `std::vector`, or compiler-specific allocator ownership.
- Every function returns an explicit `FcResult` status enum (`FC_OK = 0`, negative error codes).
- External/local C-ABI mod DLLs export `fc_mod_init(const FcHostApi* host)` and `fc_mod_shutdown(void)`, loaded via `RuntimeHost` (`load_mod` / `unload_mod` / `list_mods`, plus optional auto-discovery from gitignored `tools/local/local_mods/*.dll`). On shutdown, `fc_mod_shutdown()` runs before engine hooks drain and before `FreeLibrary()`.
- Full public API surface, committed first-party `mods/`, and authoring docs remain **deferred** until `M0`–`M3` engine contracts stabilize.

---

## 5. Toolchain & Build Conventions

- **Runtime & Launcher**: C++20, Windows x64, Unicode (`UNICODE` / `_UNICODE`).
  - Target binary (`bf1.exe`) uses **MSVC x64 ABI**. When building with MinGW-w64 UCRT64 (`g++`), be explicit about calling conventions (`__fastcall` / standard Win64 ABI), struct packing (`#pragma pack` / `static_assert(sizeof(...))` & `offsetof(...)`), and **never** rely on compiler-specific C++ name mangling or MSVC-only RTTI layouts when interfacing with `bf1.exe`—use explicit vtable index wrappers and raw offset accessors.
  - Keep third-party dependencies minimal and vendored/pinned (e.g., MinHook or SafetyHook; optional lightweight JSON parser).
- **Desktop GUI (Deferred, M4)**: `.NET 10 (LTS)` targeting `net10.0-windows` with WPF native Fluent styling. Do not use EOL `.NET 8`/`.NET 9` or WebUI shells.

---

## 6. Change & Documentation Synchronization Rules

- Any newly discovered AOB pattern, binary fingerprint, or verified struct offset must be recorded in `docs/reverse-engineering-notes.md` in the same change set.
- Any structural change to module boundaries, IPC protocol, or `fc_sdk.h` ABI must update this file (`docs/agents/level-2-architecture.md`) and `docs/architecture.md`.
- Deep, hard-won debugging discoveries must be distilled into `docs/agents/level-3-pitfalls.md` using the terse `Symptom -> Root Cause -> Fix / Rule` format.
