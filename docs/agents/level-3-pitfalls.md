# Level 3 — Diagnostic notes

Use this index for difficult failures, not for current feature support or release policy. Follow [Level 1](../../AGENTS.md) and [Level 2](./level-2-architecture.md) for engineering rules. The entries below preserve failure mechanisms, not reusable addresses, toolchain versions or live ABI definitions.

- **General** — a transferable diagnostic principle; confirm it applies to the active toolchain or execution path.
- **Host-dependent** — a historical observation, not a universal BF1 layout or API. Revalidate against the actual binary and operation before use. Keep concrete values, fingerprint and reproduction evidence with the relevant tracked test or subsystem note.
- **Superseded** — explains an old failure; do not restore the retired implementation.

Add only confirmed, non-obvious lessons in `Symptom → Root cause → Fix / Rule` form. Keep unverified hypotheses out of this index. Keep mod-specific implementation details in the owning project. Use repository history for original incident details, not as proof of compatibility.

## 1. General — A successful native build can still depend on the developer shell

- **Symptom:** A DLL builds and loads locally but fails to load outside the toolchain environment.
- **Root cause:** Linker mode switched back to dynamic before the compiler driver appended implicit runtime libraries. Static flags alone did not describe the final imports.
- **Fix / Rule:** Check the delivered import table and load in a clean environment. Preserve the link-order and import checks in the [native build](../../scripts/build.py).

## 2. Host-dependent — Anonymous array descriptors can truncate reflection walks

- **Symptom:** Type enumeration stops early, or a relaxed backward scan walks past the true head.
- **Root cause:** A valid anonymous array may have an empty name. Treating every empty name as valid also accepts unrelated neighboring data.
- **Fix / Rule:** Validate the array kind, size and element metadata together; distinguish an empty string from an invalid pointer. Test both traversal directions.

## 3. Host-dependent — Valid type pointers can yield no class fields

- **Symptom:** The catalog is populated but classes are misidentified and fields are missing.
- **Root cause:** Type tags, member widths and layout assumptions came from another engine build.
- **Fix / Rule:** Check representative known types and fields against the current host. Verify field widths, structure size and alignment together; do not transplant layouts across games.

## 4. Host-dependent — A transform query overwrote its output buffer

- **Symptom:** An otherwise valid entity query corrupts the stack.
- **Root cause:** The selected method produced an aligned transform plus bounding box, not just a matrix.
- **Fix / Rule:** Verify method identity, full output type, alignment and size before calling. Use guarded buffers in validation; padding alone is not proof of a correct signature.

## 5. Host-dependent — Camera-relative and world-space poses differ

- **Symptom:** A plausible first-person pose produces world queries far from the visible scene.
- **Root cause:** The sampled transform was relative to the view origin, not the world.
- **Fix / Rule:** Compare against a known world point while moving. Verify coordinate space and dependent matrices for each supported view.

## 6. Host-dependent — HUD and rendered scene can follow different views

- **Symptom:** Projected markers move while the scene stays attached to the original view.
- **Root cause:** UI and scene rendering consumed different snapshots of a buffered view.
- **Fix / Rule:** Trace both consumers and their copy timing. Verify that applying and clearing the override restores both views.

## 7. Host-dependent — Restoring a visual transform may not restore collision

- **Symptom:** A restored static object remains non-collidable.
- **Root cause:** Physics registration happened outside the valid world bounds; a later transform change did not rebuild the static body.
- **Fix / Rule:** Avoid hiding objects by moving them out of bounds. Restore valid state before re-enabling registration, then test collision as well as rendering.

## 8. Host-dependent — Local prediction and authoritative physics can disagree

- **Symptom:** Local queries see an opening but movement snaps back, even in a local session.
- **Root cause:** The predicted and authoritative worlds held separate collision state.
- **Fix / Rule:** Identify the authoritative world and validate the correspondence and lifetime of both objects. Test actual movement and reversal, not just a client-side query.

## 9. Host-dependent — A valid reflection descriptor need not be iterable

- **Symptom:** Entity enumeration fails for a component type despite a valid descriptor.
- **Root cause:** Only entity subclasses provided the additional list metadata the iterator expected.
- **Fix / Rule:** Check ancestry before iteration and the narrower spatial contract before spatial queries. Reject incompatible types before dereferencing them.

## 10. Host-dependent — Bundle completion can depend on render progress

- **Symptom:** A mount looks unsuccessful, a load stalls, or the active level exits during an additional load.
- **Root cause:** A return value was mistaken for completion, blocking work waited on its own render path, or a second root bundle duplicated level-wide state.
- **Fix / Rule:** Confirm mount state and ticket completion independently. Use a verified non-render execution context with a bounded wait. A historical IPC call site is not a general threading rule. Distinguish standalone assets from level roots and reject unsafe combinations.

## 11. Host-dependent — Appending an asset is not the same as registering it

- **Symptom:** A new customization entry is present in memory but invisible.
- **Root cause:** The entry lacked a live scene registration; replacing an existing compatible entry retained its handle.
- **Fix / Rule:** Verify registration, lifetime and compatibility as well as asset pointers. Check visibility and restoration after transitions.

## 12. Superseded — Inferring platform readiness from a session variable

- **Symptom:** Startup hung before the application entry point.
- **Root cause:** A launcher-provided value was treated as proof that an external service already owned startup. The required service never started.
- **Fix / Rule:** Establish one startup owner and explicit readiness signals. Do not infer liveness from configuration or revive the old bootstrap path.

## 13. General — Platform entry points and callback publication can change independently

- **Symptom:** Installation rejects a valid entry point on some systems, or a concurrent callback sees an uninitialized original target.
- **Root cause:** Instruction support varied across platform builds; callable state was sometimes published after the entry became reachable.
- **Fix / Rule:** Validate supported instruction forms, reject unknown ones and publish complete callback state before enabling entry. Test concurrent installation and teardown separately.

## 14. Host-dependent — Working directory and executable directory are distinct

- **Symptom:** An isolated launch fails to find assets although its working directory is correct.
- **Root cause:** The host resolved some resources relative to the executable, not the working directory.
- **Fix / Rule:** Verify actual path resolution and the accepted isolated layout. Validate link targets and remove only owned links, never their contents. On Windows, a cross-volume junction and its target can compare unequal with `std::filesystem::equivalent` on some toolchains. Follow each directory with a handle and compare the volume and file ID, failing closed when identity cannot be established. A junction does not enforce read-only access.

## 15. Host-dependent — Local platform traffic and framework IPC use different framing

- **Symptom:** A local service accepts a connection and then stalls or disconnects.
- **Root cause:** Framing and session state from one protocol were applied to another.
- **Fix / Rule:** Validate each transport independently against its implementation and known-good test vectors. Separate framing, handshake and application readiness; never log credentials or raw session secrets.

## 16. Host-dependent — An additional instance exits after platform startup

- **Symptom:** A second process finishes its handshake but exits before creating a window.
- **Root cause:** A process-wide startup assumption relied on a shared named system object; separate IPC pipes alone did not isolate the instances.
- **Fix / Rule:** Check the lifecycle and ownership of each shared resource. Verify concurrent startup, independent shutdown and restart without changing system-wide state.

## 17. Host-dependent — A missing local object does not identify the session role

- **Symptom:** Leaving or cancelling a transition stalls, loops or crashes on return to the frontend.
- **Root cause:** Cleanup used a transition intended for a different owner. An absent local object can also be a transient initialization state.
- **Fix / Rule:** Track the initiating role and phase explicitly. Make cancellation idempotent, ignore stale completions and test both established and partially initialized sessions. Keep session-specific procedures outside core.

## 18. Host-dependent — A startup setting can affect later object allocation

- **Symptom:** A presentation change appears successful, but a later lifecycle event crashes.
- **Root cause:** A global startup setting also controlled allocation of state subsequently assumed to exist.
- **Fix / Rule:** Check initialization dependencies before changing global state. Scope reversible changes to the owner and verify the next lifecycle event, reset and shutdown, not just the immediate UI result.

## 19. General — Installing another hook can fault an existing trampoline

- **Symptom:** Intermittent execute access violation at an intact jump stub while hooks are being installed.
- **Root cause:** Reopening a shared RX page as RW to append code removes execute permission for every stub on it. The installer lock does not serialize callers.
- **Fix / Rule:** Build on private RW pages, seal code RX and flush the instruction cache before publication. Never reopen published code pages; relink through separate RW slots. Exercise live calls during both new-target and chained installs.

## 20. General — A stop hook can already have requested child exit

- **Symptom:** A successful stop hook is followed by an `ipc_unavailable` warning from the launcher while the child exits cleanly.
- **Root cause:** The supervisor sent a second stop request during pipe teardown. Checking that the process still exists does not establish that it accepts IPC.
- **Fix / Rule:** Keep the [per-process exit signal](../../runtime/core/exit_intent.hpp) alive through shutdown hooks. Check it again before sending a stop request, then wait for process termination. Test both restart and shutdown with a hook that requests exit.

## 21. General — Control acknowledgements and visible effects need separate checks

- **Symptom:** A successful command can coincide with an empty recipient list, or a message intended for one client appears on another.
- **Root cause:** Local queuing, broadcast attempts, receiver acknowledgements and rendering happen at different stages. A receiver can acknowledge before the display callback runs.
- **Fix / Rule:** Verify the sender, intended recipient and a non-target client. Include empty and disconnected cases. Use process or engine observations for lifecycle changes and client-side evidence for visible effects.
