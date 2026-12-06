# AGENTS.md — Frost Compose (Level 1)

> **Project**: **Frost Compose** — a generic, composable modding framework dedicated to **Battlefield 1 (BF1, Windows x64, Frostbite 3)**.  
> **Stack**: C++20 (in-game runtime & launcher) + `.NET 10 (LTS, net10.0-windows)` WPF (desktop console).

---

## 1. Non-Negotiable Disciplines

1. **BF1-Only, Zero Historical Baggage**
   - Scope strictly to **Battlefield 1**. Do not over-abstract for other Frostbite titles.
   - Never couple to, import from, or assume the presence of `Battlefield-Director`, `bf1bot.dll`, or any third-party mod.
   - Do not hijack `dinput8.dll` as the default injection entry; keep bootstrap/injection independent so Frost Compose coexists cleanly with vanilla BF1 and existing proxy chains.

2. **Framework vs. Mods Separation (Zero Mod Pollution in Core Repo)**
   - The core framework repository (`launcher/`, `runtime/`, `app/`, `scripts/`, `tests/`, `docs/`) must remain 100% mod-agnostic.
   - **`mods/` is strictly `.gitignore`d and must NEVER be committed to the core repository.** Core builds (`scripts/build.ps1`, `app/FrostCompose.App.sln`) and test suites must compile and pass with an empty or absent `mods/` directory.
   - Never hardcode third-party or first-party mod IDs inside core conflict-resolution or loading logic; model all mod relationships generically through `mod.json` contracts (`capabilities`, `depends`, `conflicts`, `compatible_with`, `load_after`) and runtime `ResourceClaim` APIs.

3. **100% Reversibility, Startup-Latest Conflict Detection & User Autonomy**
   - **Never modify original BF1 game files on disk.** All runtime hooks and VFS overrides must be non-destructive and cleanly reversible on unload/exit.
   - Prefer **AOB pattern scanning** over hardcoded RVAs. Every detour or inline patch must verify expected prologue/bytes before writing and restore original bytes on detach.
   - Guard all raw game-memory traversals with address sanity checks and SEH protection so a stale pointer logs an error rather than crashing `bf1.exe`.
   - **Startup-Latest Conflict Detection**: Mod conflicts must be surfaced pre-launch (manifest/rules/assets) or at the latest during startup initialization (`fc_mod_init()` / startup barrier). Physical/fatal conflicts (unwaived exclusive native hook collisions, missing hard dependencies, ABI mismatch, external byte tampering) fail closed with automatic rollback; unwaived semantic `replace` conflicts warn prominently pre-launch while **always allowing explicit user-initiated Force Launch**.

4. **Strict Verification & Honesty**
   - **Never invent or guess** memory offsets, vtable indices, AOB signatures, or struct layouts. Mark unverified hypotheses `[TBD]` in `docs/reverse-engineering-notes.md`.
   - Every signature or offset promoted into `runtime/bf1/` must be verified against a fingerprinted `bf1.exe` (SHA-256 + `TimeDateStamp`) and documented first.
   - Always build and run verification checks before reporting completion; report exact results and failures verbatim.

5. **Shell & Environment**
   - Host OS is Windows (PowerShell 5.1 unless specified otherwise; do not use POSIX-only flags or `&&`/`||` in PowerShell 5.1).

---

## 2. Three-Level Agent Knowledge System

Follow strict progressive disclosure to keep context lean:

- **Level 1 (`AGENTS.md`, this file)**: Always read first. Core rules, scope guards, and document index.
- **Level 2 (`docs/agents/level-2-architecture.md`)**: Load **on demand** before creating a new module, changing directory boundaries, modifying the C ABI (`fc_sdk.h`), touching IPC framing, or refactoring engine/core layers.
- **Level 3 (`docs/agents/level-3-pitfalls.md`)**: Load **on demand** when debugging subtle crashes, ABI/toolchain mismatches, Frostbite threading/Havok traps, or VFS/bundle failures.
  - **Recording rule**: Log **only** deep, hard-to-diagnose pitfalls that cost significant debugging time. Do **not** record trivial typos, one-off syntax mistakes, or chronological journals. Keep every entry terse: `Symptom -> Root Cause -> Fix / Rule`.

---

## 3. Document Index

| Document | Audience / Language | Purpose & When to Read |
|---|---|---|
| [AGENTS.md](./AGENTS.md) | Agents (EN, Level 1) | Mandatory rules, scope boundaries, and index. |
| [docs/agents/level-2-architecture.md](./docs/agents/level-2-architecture.md) | Agents (EN, Level 2) | Module dependency DAG, C ABI contract, Hook/SEH/IPC contracts, and toolchain rules. Read when creating/refactoring modules. |
| [docs/agents/level-3-pitfalls.md](./docs/agents/level-3-pitfalls.md) | Agents (EN, Level 3) | High-signal index of deep runtime/RE/build pitfalls. Read when troubleshooting; append sparingly. |
| [docs/architecture.md](./docs/architecture.md) | Humans & Agents (ZH) | Overall framework architecture, dual-plane design (Runtime + Asset), unified mod morphology, and `.NET 10` / `C++20` stack rationale. |
| [docs/mod-architecture-and-conflicts.md](./docs/mod-architecture-and-conflicts.md) | Humans & Agents (ZH) | Authoritative contract for Unified Mod Packages (`mod.json` v2), 4-in-1 `ResourceClaim` conflict solver, `fc_sdk.h` v2 startup arbitration, IPC diagnostics, and Phase 1–3 plan. |
| [docs/mod-authoring-guide.md](./docs/mod-authoring-guide.md) | Humans & Agents (ZH) | Practical developer guide for creating `.fcmod` packages, `mod.json` v2 manifests, `fc_sdk.h` v2 C-ABI DLLs, declarative `rules/*.json`, and Tier-1 / Tier-2 UI plugins. |
| [docs/exploration-roadmap.md](./docs/exploration-roadmap.md) | Humans & Agents (ZH) | Phased `M0`–`M3` exploration milestones and exit criteria. |
| [docs/reverse-engineering-notes.md](./docs/reverse-engineering-notes.md) | Humans & Agents (ZH) | Living BF1 Frostbite 3 binary fingerprints, AOB patterns, `TypeInfo`/struct offsets, and RE verification checklist. |
