# Level 2 — Architecture contracts and module rules

Read after [Level 1](../../AGENTS.md) when changing module boundaries, startup, storage, SDK, hooks, IPC, scheduling or conflict handling. These are design constraints. Confirm what the checkout actually implements before relying on a capability. Do not turn a migration plan or a prior host's implementation into a permanent requirement.

## 1. Ownership and sources of truth

| Area | Owner and boundary |
|---|---|
| `launcher/` | Windows process lifecycle, preflight, isolated launch environment and startup barrier. May use generic core services, never engine internals. |
| `runtime/core/` | Engine-independent IPC, memory primitives, hook and resource ownership, conflict resolution and mod audit. Must build and test without BF1 headers, binaries or mods. |
| `runtime/bf1/` | Host-specific platform and engine services. Depends on core, never the reverse. Keep raw Frostbite pointer interpretation here. |
| `runtime/runtime_host.cpp` | Coordinates services, readiness, SDK dispatch, mod loading, diagnostics and rollback. Do not place game-specific object layouts or mod policies here. |
| `runtime/sdk/` | Public C ABI only. No STL, compiler-specific C++ objects or private implementation headers. |
| `app/` | WPF, public UI contracts, configuration and orchestration. No references to concrete mod projects or direct engine access. |
| External mods | Consume the public SDK and UI contracts; declare inter-mod relationships. Never add their payloads or special cases to core. |

Look up values in the checkout instead of copying them into Agent instructions:

| Contract | Check together |
|---|---|
| Native ABI, layouts, results and callbacks | [`fc_sdk.h`](../../runtime/sdk/fc_sdk.h) (`FC_SDK_ABI_VERSION`) and [C consumer check](../../tests/sdk_c11_check.c) |
| Manifest compatibility and lifecycle | [`conflict_solver.hpp`](../../runtime/core/conflict_solver.hpp) (`kRequiredManifestSchemaVersion`, `LifecycleState`), [`ModManifest.cs`](../../app/FrostCompose.ModUI.Contracts/ModManifest.cs) (`RequiredSchemaVersion`) and [shared test vectors](../../tests/conflict_solver_vectors.json) |
| Payload identity and network classification | [Native audit](../../runtime/core/mod_audit.cpp) and [desktop audit](../../app/FrostCompose.App/Services/ModAuditService.cs) |
| Externalized mod state and config hashing | [Native state](../../runtime/core/mod_state.cpp) and [desktop state](../../app/FrostCompose.App/Services/ModStateService.cs) |
| Independent `.fcasset` external assets | [Native assets](../../runtime/core/external_asset.cpp), [desktop assets](../../app/FrostCompose.App/Services/ExternalAssetService.cs) and [launcher](../../launcher/main.cpp) |
| Datapack contract and host acceptance | [Desktop import](../../app/FrostCompose.App/Services/DatapackV3.cs), [catalog sources](../../app/FrostCompose.App/Services/OfflineEnvironmentService.cs), [native verification](../../runtime/core/datapack.cpp) and [launcher](../../launcher/main.cpp) |
| IPC framing, limits and errors | [Native server](../../runtime/core/ipc_server.hpp), [wire implementation](../../runtime/core/ipc_server.cpp) and [desktop client](../../app/FrostCompose.App/Services/FrostIpcClient.cs) |
| Startup, readiness and cleanup | [Runtime host](../../runtime/runtime_host.cpp), [DLL entry point](../../runtime/dllmain.cpp) and [launcher](../../launcher/main.cpp) |

If consumers disagree, reproduce the mismatch with a shared positive or negative case. Do not accept extra versions, invent a default protocol number or treat an unknown value as compatible. Framework release, package format, native ABI, asset build, host fingerprint and network protocol have different meanings.

## 2. Core runtime contracts

### 2.1 Host trust and startup

- The offline Datapack is an independently distributed, integrity-verified input. Do not construct it from an installed third-party patch. Enforce the current catalog, manifest and preflight requirements in both CLI and desktop flows. Replacing this document does not change which files or versions the application accepts.
- Check trusted identity, declared paths and actual content before activation. Reject path escapes and untrusted substitutions. Stage changes separately and preserve the last working installation on failure. A matching name, size, timestamp or game build alone does not establish binary equivalence or permission to redistribute.
- Keep vanilla and offline launches separate. Core owns deterministic suspended startup and the readiness barrier, local platform services, identity, registry virtualization and instance isolation. Initialize required services before releasing the host. A process existing, a pipe responding and an engine accepting work are different observations.
- Scope events, endpoints, logs and workspaces to the intended instance. Validate identity again before stopping a process. Release only resources the framework owns. Do not make a mod responsible for bringing up or relaunching the platform.

### 2.2 Memory, hooks and rollback

- Use checked, SEH-protected reads for untrusted memory. Validate bounds, alignment, type, ownership and lifetime. Never let exceptions escape across callbacks, hook boundaries or the C ABI.
- Require unique matches in the intended module and region. A match is a candidate, not proof of calling convention, object layout or thread safety. Verify the expected bytes and target against the actual fingerprint. Report zero or ambiguous matches; disable only genuinely optional dependents. Block startup when a required capability cannot be safely established.
- Use central hook ownership (`HookHub`, `InlineHookManager`, typed hook primitives) and `ResourceRegistry`. Claim resources before installation, honor exclusive ownership and deterministic chain order, publish callable state before enabling entry, and count in-flight calls. Audit managed bytes after each loading wave. External modifications are physical conflicts, not semantic waivers.
- On failure or explicit unload, stop accepting work, invalidate queued callbacks, quiesce active calls and unwind owned changes in reverse dependency order before freeing code or state. Do not wait for workers or perform blocking teardown under the Windows loader lock. Process termination is not an ordinary unload; do not depend on other threads still running in `DllMain`. Verify the actual shutdown path rather than assuming it already meets these requirements.

### 2.3 Payloads, state and diagnostics

- Keep installed manifests, defaults, code, rules, assets and UI immutable during use. Resolve writable state separately per mod and isolate temporary work per instance. A mount or junction is not a write barrier. Never recursively traverse a mounted game tree during cleanup. No logging override may write into protected trees.
- Keep installed payload identity separate from explicitly synchronized effective configuration. UI, CLI and runtime must agree on defaults, overrides and hashing. Preserve user state on update; do not silently relocate it or change hash semantics without migration and regression coverage.
- If content is external, verify its identity before use and include required shared content in consistency decisions. Never trust file size or a format marker alone. Bound I/O and memory; prefer verified snapshots over repeating full-file work on every join or frame. Invalidate or revalidate when the backing identity is uncertain.
- Log stage, instance, subsystem and actionable failure context. Redact secrets. Distinguish unsupported, unavailable, pending, partial and failed behavior using the actual API's representations; do not fabricate success.

### 2.4 IPC and execution contexts

Keep named-pipe framing, bounds, request correlation and diagnostics consistent across clients and server. Reject invalid lengths before allocation. Keep instance routing and mod-scoped handler ownership explicit; unregister handlers on rollback and unload. Early diagnostics must not imply gameplay readiness.

| Context | Responsibility |
|---|---|
| IPC / network I/O | Frame, validate, route, cancel and return serialized results. Never directly walk live world objects, invoke physics queries or assume engine thread affinity. |
| Engine logic | Execute stateful work only at a verified safe point for that operation. Bound queue work, preserve ordering and return value snapshots. |
| Render | Camera, presentation and render-affine callbacks. Never wait on work that requires this thread to make progress. |
| Resource work | Use an explicitly verified non-render context for blocking loads, with bounded waits and lifetime checks. An observed IPC-handler exception is not permission to run arbitrary engine calls on I/O threads. |

Trace each request through dispatch, execution, cancellation and completion. Avoid synchronous waits between mutually dependent threads. Give each queue a single active consumer; invalidate stale work on level change, owner removal or shutdown. Never move an operation to a generic worker merely because it blocks.

## 3. BF1 engine boundaries

### 3.1 Reflection and readiness

Keep dependencies acyclic. Type information may depend on core, not higher-level engine services. Settings, world, camera, factory and asset services may consume reflection. Camera and factory can observe world state; world must not depend on them.

Engine logic scheduling (`EngineTickPump`) is decoupled from optional rendering (`CameraController` / `RenderReady`). Do not re-introduce a render-frame dependency for engine tasks, rule registration, or mod activation. When changing scheduling, check queue draining, rule and mod activation, world/asset transitions, readiness reporting and shutdown together. Test missing or delayed rendering without treating a simulation fixture as proof of a supported headless host mode.

### 3.2 World and physics

Validate type ancestry and object lifetime. Reacquire level-scoped objects after transitions. Return snapshots rather than live pointers to asynchronous consumers. Keep simulation cadence, frame rate and network delivery separate in measurements.

### 3.3 Camera and input

Keep overrides scoped, restore input on transitions and unload, and avoid embedding keybindings or mod behavior in the framework. A presentation callback is not a guaranteed simulation clock.

### 3.4 World composition

Preserve visual and physics consistency. Do not leave invisible collision bodies after removing scene objects. Validate replacement resources against the active level and verify that rollback restores both rendering and collision.

### 3.5 Asset composition

Verify target assets and skeleton compatibility in the active bundle. Use reversible overlays, never modify original files. Unavailable optional replacements must not invalidate the original scene.

## 4. SDK and mod lifecycle

- Follow the exact public header for structure sizes, ABI markers, return types, callback signatures, buffer capacities and ownership. Do not assume every function returns a status code. Use C-compatible values, opaque handles and explicit lifetimes; never transfer compiler-specific ownership.
- Validate manifest, dependencies and compatibility before loading code wherever possible. Load deterministically in dependency order. During the SDK's versioned initialization entry point, synchronously declare logical claims even when a physical resource appears later. Probe before claiming shared resources. Report partial activation explicitly; do not execute yielded or blocked code.
- Track the owner of each claim, callback and handler. Reverse initialization on failure and shut down dependents before providers. Ensure callbacks cannot re-enter unloaded code. Use the lifecycle enum and its actual mappings, not a fixed count or inferred numeric order.

## 5. Composition and conflict policy

- A manifest coordinates native code, declarative rules, assets and optional schema-driven or custom UI. Model dependencies, capabilities, conflicts, ordering and compatibility through declared contracts, never package names.
- Resolve capabilities, rules, asset paths and hooks through resource claims. Observation does not replace ownership. Layering and leases require compatible arbitration; a semantic declaration cannot waive a physical collision.
- Honor scoped, version-matched `compatible_with` declarations and cooperative or yielding behavior. Detect conflicts before launch or, for dynamic claims, during startup. Fail closed and roll back for missing hard dependencies, incompatible contracts, unsafe native collisions or integrity failures. Explicit Force Launch remains available for warned semantic replacement conflicts only.
- Keep native and managed diagnostics consistent. Exercise matching, mismatching, unavailable and rollback paths; do not hide a disagreement by loosening one consumer.

## 6. Build and documentation checks

- Target Windows x64 and the host calling convention. Use the [native build](../../scripts/build.ps1), [desktop build](../../scripts/build_app.ps1), project files and CI for toolchain settings. Preserve Unicode, layout checks, public C compatibility and the WPF desktop boundary. Keep dependencies minimal and pinned; do not introduce a new UI stack or package dependency by default.
- Build and run the affected tests without relying on installed mods. For public contract changes update native and managed consumers, tests, examples and the matching `docs/dev/api/` mirrors in the same change. Run [CI gates](../../scripts/verify_ci_gates.ps1) for isolation, mirror parity and companion SDK checks.
- Keep [architecture](../architecture.md), [authoring guidance](../mod-authoring-guide.md) and [developer references](../dev/README.md) aligned. Record host-specific evidence in tracked tests or technical notes before adopting it. Do not require a private archive to understand or reproduce a contract.
- Change Agent guidance when an enduring rule, verification source or ownership boundary changes, not for routine releases. Keep confirmed diagnostic lessons in [Level 3](./level-3-pitfalls.md), not a roadmap or work log.
