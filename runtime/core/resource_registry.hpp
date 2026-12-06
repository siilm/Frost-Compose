#pragma once

#include "core/conflict_solver.hpp"
#include "core/inline_hook.hpp"
#include "sdk/fc_sdk.h"

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace fc::core {

struct RuntimeStateOverride {
    fc::conflict::LifecycleState state = fc::conflict::LifecycleState::Active;
    std::string                  reason;
};

/*
 * Engine-agnostic Startup Barrier & Runtime Resource/Hook Arbiter (runtime/core/).
 * - Unifies runtime resource claims (claim_resource) and native inline hooks (hook_inline)
 *   under the same 4-in-1 AccessMode & single-sided compatible_with waiver contract.
 * - Rejects unwaived EXCLUSIVE/Replace collisions synchronously with FC_ERR_CONFLICT and structured FcConflictInfo.
 * - Supports atomic per-mod rollback (releasing all claims & uninstalling all hooks) on failed init or unload.
 */
class ResourceRegistry {
public:
    explicit ResourceRegistry(InlineHookManager* hooks = nullptr);

    void set_host_image_bounds(uintptr_t image_base, size_t image_size);
    void seed_manifests(const std::vector<fc::conflict::ModManifest>& manifests);

    std::string format_hook_resource_key(uintptr_t target_va) const;

    FcResult claim_resource(
        const std::string& mod_id,
        const std::string& resource_key,
        uint32_t           access_mode,
        int32_t            priority,
        FcConflictInfo*    out_conflict);

    FcResult release_resource(
        const std::string& mod_id,
        const std::string& resource_key);

    FcResult hook_inline(
        const std::string& mod_id,
        uintptr_t          target_va,
        void*              detour_fn,
        void**             out_trampoline,
        const uint8_t*     expect_bytes,
        size_t             expect_len,
        uint32_t           access_mode,
        int32_t            priority,
        uint64_t*          out_hook_id,
        FcConflictInfo*    out_conflict);

    FcResult unhook_inline(uint64_t hook_id);

    /* Atomically uninstall all inline hooks and release all runtime resource claims owned by mod_id. */
    void rollback_mod(const std::string& mod_id);

    bool is_resource_claimed(const std::string& resource_key, std::string& out_owner) const;

    FcResult set_mod_runtime_state(const std::string& mod_id, uint32_t state, const std::string& reason);
    bool     get_mod_runtime_state(const std::string& mod_id, RuntimeStateOverride& out) const;

    /* Run External Byte Integrity Audit on all active managed inline hooks. */
    std::vector<fc::conflict::Diagnostic> audit_managed_hooks();

    std::vector<std::string>              claims_for_mod(const std::string& mod_id) const;
    std::vector<fc::conflict::Diagnostic> runtime_diagnostics() const;

    void clear();

private:
    struct ClaimEntry {
        std::string              owner_mod_id;
        fc::conflict::AccessMode mode = fc::conflict::AccessMode::Layer;
        int32_t                  priority = 0;
        bool                     is_hook = false;
        uint64_t                 hook_id = 0;
    };

    bool has_cooperate_waiver_locked(const std::string& mod_a, const std::string& mod_b, const std::string& resource_key) const;
    static void fill_conflict_info(
        FcConflictInfo*          out,
        const std::string&       existing_owner,
        const std::string&       resource_key,
        fc::conflict::AccessMode existing_mode,
        const std::string&       detail);

    InlineHookManager*                                             hooks_ = nullptr;
    mutable std::mutex                                             mu_;
    uintptr_t                                                      host_image_base_ = 0;
    size_t                                                         host_image_size_ = 0;
    std::unordered_map<std::string, fc::conflict::ModManifest>     manifests_by_lower_;
    std::unordered_map<std::string, std::vector<ClaimEntry>>       claims_by_key_;
    std::unordered_map<uint64_t, std::string>                      hook_id_to_key_;
    std::unordered_map<std::string, RuntimeStateOverride>          state_overrides_;
    std::vector<fc::conflict::Diagnostic>                          runtime_diags_;
};

} // namespace fc::core
