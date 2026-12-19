# Frost Compose — Level 1: engineering rules

Frost Compose is a composable modding framework for **Battlefield 1 on Windows x64**. Keep the native launcher, runtime, Dedicated supervisor, WPF desktop app and public mod contracts focused on that game. Do not generalize to other games or build a particular mod into the framework.

These instructions describe engineering constraints, not a release plan. Read the checked-out implementation and tests for current behavior. A roadmap describes intent, and a troubleshooting note records an observation; neither proves support. If they disagree, report the discrepancy and change contracts deliberately, not by silently choosing the most convenient interpretation.

## Boundaries that must hold

- **Core is mod-agnostic.** Never commit `mods/`, import a mod's implementation, assume a particular payload is installed, or special-case a mod ID. Core builds and tests must work with no installed mods. Use manifest dependencies, capabilities, compatibility declarations and resource claims for cooperation.
- **Protect the installation.** Never write original BF1 files or `HKLM`. Treat the game directory and mounted game assets as read-only, including through links. Keep offline launches isolated from vanilla. Do not make a proxy DLL, third-party patch, mod-driven relaunch or external bootstrap a prerequisite.
- **Keep installed content immutable at runtime.** Only explicit installation, update and removal operations may change managed payloads. Keep user state, activation choices, logs, verification caches and per-instance work outside game, Datapack, mod payload and installed asset trees. Never fall back to those trees on a write error. Check both native and desktop path resolution before describing a storage boundary as implemented.
- **Core owns launch and isolation.** Verify trusted offline content before launch, enforce the deterministic startup barrier and isolate process identity, platform services and IPC per instance. Do not infer trust from a filename, build label or environment variable. Never log secrets or put credentials in the game directory.
- **Separate host profiles from gameplay roles.** `standard` and `server` select how BF1 runs. Keep native Dedicated startup independent of a local player, window or render callback. The desktop or the standalone supervisor manages an instance. Mods own gameplay roles, role transitions and rules. Network compatibility alone does not authorize a mod to act in the current session.
- **Fail closed without removing user choice.** Enforce the declared ABI and manifest requirements strictly. Report conflicts before launch or at the latest during startup initialization. Fatal dependency, integrity, ABI and physical conflicts block activation and require rollback. Warn prominently about unwaived semantic `replace` conflicts and always allow explicit user-initiated Force Launch for those alone.
- **Make runtime changes reversible.** Prefer verified unique patterns over fixed addresses. Validate expected bytes before writing, protect memory access with bounds checks and SEH, track ownership, and restore original state on rollback or controlled unload. Do not disable checks to make a combination work.

## Evidence and verification

- Never guess an offset, signature, virtual slot or layout. Before relying on one, record the actual host SHA-256 and PE `TimeDateStamp`, the observation and the verification method in a tracked test or technical note alongside the affected subsystem. Label hypotheses `[TBD]`; never use them in production. Revalidate when the binary changes.
- Keep expensive checks away from frame, simulation and network hot paths. Measure cost before adding caches or relaxing work; a cached result must still identify the content in use.
- Build and test the affected components using the repository scripts. For documentation changes, check references, contracts and the relevant documentation gates. Record what ran, exact failures and what remains unverified. Distinguish source review, static analysis, automated tests, local runs and cross-machine tests.
- Use the shell and toolchain expected by the checked-in scripts and CI. Do not assume Bash syntax works in Windows PowerShell. Do not require untracked local archives, private paths or an installed game for core unit tests.

## Read on demand

| Document | When to use it |
|---|---|
| [Level 2: architecture contracts](./docs/agents/level-2-architecture.md) | Before changing modules, dependencies, host lifecycle, storage, SDK, hooks, IPC, threading or conflict rules. Includes the source-of-truth index. |
| [Level 3: diagnostic notes](./docs/agents/level-3-pitfalls.md) | When investigating subtle runtime, ABI, threading, asset or build failures. Record only confirmed, reusable lessons. |
| [Architecture](./docs/architecture.md) | Framework design and rationale. |
| [Mod authoring guide](./docs/mod-authoring-guide.md) | Package structure, manifests, native code, assets, rules and UI. |
| [Developer documentation](./docs/dev/README.md) | Public APIs and examples. Mirrors are not independent contract definitions. |
