#pragma once

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace fc::core {

struct InlineHookAuditFailure {
    uintptr_t   target_va = 0;
    std::string primary_owner;
    std::string detail;
};

/*
 * Engine-agnostic W^X centralized x64 inline hook engine (runtime/core/).
 * - Private near-address (+-2 GiB) slab per install: immutable RX code and separate RW atomic pointer slots.
 * - Supports priority-ordered multi-mod chaining (lower priority runs earlier) via indirect FF 25 [rip+disp32]
 *   next-hop stubs (zero register/stack clobber, works for any Win64 calling convention & signature).
 * - Supports arbitrary-order uninstall; restores original stolen bytes when the last hook on a target is removed.
 * - Supports External Byte Integrity Audit to detect unmanaged/black-box DLLs overwriting managed hook entries.
 */
class InlineHookManager {
public:
    InlineHookManager() = default;
    ~InlineHookManager();

    InlineHookManager(const InlineHookManager&) = delete;
    InlineHookManager& operator=(const InlineHookManager&) = delete;

    /*
     * Install a detour on target_va.
     * - expect_bytes/expect_len: optional prologue verification (checked against original bytes).
     * - priority: lower runs earlier in the chain.
     * - out_trampoline: receives a callable next-hop stub pointer (calls next detour or original function).
     * - out_hook_id: receives a unique non-zero hook handle.
     */
    bool install(
        const std::string& owner_mod_id,
        uintptr_t          target_va,
        void*              detour_fn,
        void**             out_trampoline,
        const uint8_t*     expect_bytes,
        size_t             expect_len,
        int32_t            priority,
        uint64_t&          out_hook_id,
        std::string&       out_err);

    /* Remove a single hook by ID; restores original bytes when target has no remaining hooks. */
    bool uninstall(uint64_t hook_id);

    /* Remove all hooks owned by a specific mod (used on conflict rollback & mod unload). */
    size_t uninstall_by_owner(const std::string& owner_mod_id);

    /* Remove all managed hooks in reverse order and release allocated slabs. */
    bool shutdown();

    /* Verify every active managed target still has our exact E9 entry bytes (External Byte Audit). */
    std::vector<InlineHookAuditFailure> verify_integrity() const;

    size_t active_hook_count() const;
    size_t active_target_count() const;

private:
    struct ChainEntry {
        uint64_t    hook_id = 0;
        std::string owner_mod_id;
        int32_t     priority = 0;
        void*       detour_fn = nullptr;
        void*       next_stub = nullptr;  // Returned as *out_trampoline to this mod
        void**      next_slot = nullptr;  // RW atomic pointer slot read by next_stub
    };

    struct ManagedTarget {
        uintptr_t               target_va = 0;
        uint8_t                 orig_bytes[32]{};
        uint8_t                 patch_bytes[32]{};
        size_t                  stolen_len = 0;
        void*                   orig_trampoline = nullptr;
        void*                   entry_stub = nullptr;
        void**                  head_slot = nullptr;
        std::vector<ChainEntry> chain;
    };

    static void relink_target_locked(ManagedTarget& t);
    static bool restore_target_bytes(const ManagedTarget& t);

    mutable std::mutex                             mu_;
    std::vector<uint8_t*>                          slabs_;  // Sealed pages stay live until successful shutdown.
    std::unordered_map<uintptr_t, ManagedTarget>   targets_;
    std::unordered_map<uint64_t, uintptr_t>        hook_to_target_;
    uint64_t                                       next_hook_id_ = 1;
};

} // namespace fc::core
