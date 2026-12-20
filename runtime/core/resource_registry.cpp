#include "core/resource_registry.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <set>

namespace fc::core {

namespace {

fc::conflict::AccessMode to_access_mode(uint32_t raw) {
    switch (raw) {
        case FC_ACCESS_OBSERVE: return fc::conflict::AccessMode::Observe;
        case FC_ACCESS_LAYER:   return fc::conflict::AccessMode::Layer;
        case FC_ACCESS_LEASE:   return fc::conflict::AccessMode::Lease;
        case FC_ACCESS_REPLACE: return fc::conflict::AccessMode::Replace;
        default:                return fc::conflict::AccessMode::Layer;
    }
}

void copy_cstr(char* dst, size_t cap, const std::string& src) {
    if (!dst || cap == 0) return;
    const size_t n = std::min(cap - 1u, src.size());
    std::memcpy(dst, src.data(), n);
    dst[n] = '\0';
}

bool waiver_covers(const fc::conflict::CompatWaiver& w, const std::string& key) {
    if (w.on.empty()) return true;
    const std::string norm_target = fc::conflict::normalize_resource_key(key);
    for (const auto& raw : w.on) {
        const std::string norm = fc::conflict::normalize_resource_key(raw);
        if (norm == "*" || norm == norm_target) return true;
    }
    return false;
}

} // namespace

ResourceRegistry::ResourceRegistry(InlineHookManager* hooks)
    : hooks_(hooks) {}

void ResourceRegistry::set_host_image_bounds(uintptr_t image_base, size_t image_size) {
    std::lock_guard<std::mutex> lk(mu_);
    host_image_base_ = image_base;
    host_image_size_ = image_size;
}

void ResourceRegistry::seed_manifests(const std::vector<fc::conflict::ModManifest>& manifests) {
    std::lock_guard<std::mutex> lk(mu_);
    manifests_by_lower_.clear();
    for (const auto& m : manifests) {
        if (!m.id.empty()) {
            manifests_by_lower_[fc::conflict::to_lower_ascii(m.id)] = m;
        }
    }
}

std::string ResourceRegistry::format_hook_resource_key(uintptr_t target_va) const {
    char buf[64]{};
    if (host_image_base_ != 0 && host_image_size_ != 0 &&
        target_va >= host_image_base_ && target_va < host_image_base_ + host_image_size_) {
        const uintptr_t rva = target_va - host_image_base_;
        std::snprintf(buf, sizeof(buf), "hook:bf1.exe+0x%llx", static_cast<unsigned long long>(rva));
    } else {
        std::snprintf(buf, sizeof(buf), "hook:va:0x%llx", static_cast<unsigned long long>(target_va));
    }
    return buf;
}

bool ResourceRegistry::has_cooperate_waiver_locked(
    const std::string& mod_a,
    const std::string& mod_b,
    const std::string& resource_key) const {
    auto check_dir = [&](const std::string& self_id, const std::string& other_id) -> bool {
        auto it_self = manifests_by_lower_.find(fc::conflict::to_lower_ascii(self_id));
        if (it_self == manifests_by_lower_.end()) return false;
        std::string other_ver = "1.0.0";
        auto it_other = manifests_by_lower_.find(fc::conflict::to_lower_ascii(other_id));
        if (it_other != manifests_by_lower_.end()) {
            other_ver = it_other->second.version;
        }
        const std::string other_low = fc::conflict::to_lower_ascii(other_id);
        for (const auto& w : it_self->second.compatible_with) {
            std::string mode = fc::conflict::to_lower_ascii(w.mode);
            if (mode.empty()) mode = "cooperate";
            if (mode != "cooperate") continue;
            if (fc::conflict::to_lower_ascii(w.mod) != other_low) continue;
            if (!fc::conflict::matches_version_range(other_ver, w.version)) continue;
            if (waiver_covers(w, resource_key)) return true;
        }
        return false;
    };
    return check_dir(mod_a, mod_b) || check_dir(mod_b, mod_a);
}

void ResourceRegistry::fill_conflict_info(
    FcConflictInfo*          out,
    const std::string&       existing_owner,
    const std::string&       resource_key,
    fc::conflict::AccessMode existing_mode,
    const std::string&       detail) {
    if (!out) return;
    out->struct_size = sizeof(FcConflictInfo);
    out->abi_version = FC_SDK_ABI_VERSION;
    out->existing_mode = static_cast<uint32_t>(existing_mode);
    copy_cstr(out->existing_owner, sizeof(out->existing_owner), existing_owner);
    copy_cstr(out->resource_key, sizeof(out->resource_key), resource_key);
    copy_cstr(out->detail, sizeof(out->detail), detail);
}

FcResult ResourceRegistry::claim_resource(
    const std::string& mod_id,
    const std::string& resource_key,
    uint32_t           access_mode,
    int32_t            priority,
    FcConflictInfo*    out_conflict) {
    if (out_conflict && out_conflict->struct_size < sizeof(FcConflictInfo)) return FC_ERR_BUFFER_TOO_SMALL;
    if (out_conflict && out_conflict->abi_version != FC_SDK_ABI_VERSION) return FC_ERR_ABI_MISMATCH;
    if (mod_id.empty() || resource_key.empty() || access_mode > FC_ACCESS_REPLACE) {
        return FC_ERR_INVALID_ARG;
    }

    const std::string norm_key = fc::conflict::normalize_resource_key(resource_key);
    const std::string mod_low = fc::conflict::to_lower_ascii(mod_id);
    const auto req_mode = to_access_mode(access_mode);

    std::lock_guard<std::mutex> lk(mu_);
    auto& entries = claims_by_key_[norm_key];

    // Check against other owners
    for (const auto& existing : entries) {
        if (fc::conflict::to_lower_ascii(existing.owner_mod_id) == mod_low) continue;

        if (req_mode == fc::conflict::AccessMode::Observe ||
            existing.mode == fc::conflict::AccessMode::Observe) {
            continue;
        }

        if (req_mode == fc::conflict::AccessMode::Replace &&
            existing.mode == fc::conflict::AccessMode::Replace) {
            if (!has_cooperate_waiver_locked(mod_id, existing.owner_mod_id, norm_key)) {
                const std::string msg = mod_id + " attempted exclusive claim on " + norm_key +
                                        " already owned by " + existing.owner_mod_id;
                fill_conflict_info(out_conflict, existing.owner_mod_id, norm_key, existing.mode, msg);
                runtime_diags_.push_back(fc::conflict::Diagnostic{
                    fc::conflict::Severity::Fatal,
                    "runtime_resource_conflict",
                    existing.owner_mod_id,
                    mod_id,
                    norm_key,
                    "rejected_claim",
                    msg
                });
                return FC_ERR_CONFLICT;
            }
        }
    }

    // Update existing non-hook claim by same mod or append new claim
    for (auto& e : entries) {
        if (!e.is_hook && fc::conflict::to_lower_ascii(e.owner_mod_id) == mod_low) {
            e.mode = req_mode;
            e.priority = priority;
            return FC_OK;
        }
    }
    entries.push_back(ClaimEntry{mod_id, req_mode, priority, false, 0});
    return FC_OK;
}

FcResult ResourceRegistry::release_resource(const std::string& mod_id, const std::string& resource_key) {
    if (mod_id.empty() || resource_key.empty()) return FC_ERR_INVALID_ARG;
    const std::string norm_key = fc::conflict::normalize_resource_key(resource_key);
    const std::string mod_low = fc::conflict::to_lower_ascii(mod_id);

    std::lock_guard<std::mutex> lk(mu_);
    auto it = claims_by_key_.find(norm_key);
    if (it == claims_by_key_.end()) return FC_ERR_NOT_FOUND;

    auto& vec = it->second;
    const size_t before = vec.size();
    vec.erase(std::remove_if(vec.begin(), vec.end(), [&](const ClaimEntry& e) {
        return !e.is_hook && fc::conflict::to_lower_ascii(e.owner_mod_id) == mod_low;
    }), vec.end());
    const bool removed = vec.size() < before;
    if (vec.empty()) claims_by_key_.erase(it);
    return removed ? FC_OK : FC_ERR_NOT_FOUND;
}

FcResult ResourceRegistry::hook_inline(
    const std::string& mod_id,
    uintptr_t          target_va,
    void*              detour_fn,
    void**             out_trampoline,
    const uint8_t*     expect_bytes,
    size_t             expect_len,
    uint32_t           access_mode,
    int32_t            priority,
    uint64_t*          out_hook_id,
    FcConflictInfo*    out_conflict) {
    if (!hooks_) return FC_ERR_NOT_INITIALIZED;
    if (mod_id.empty() || target_va == 0 || !detour_fn || !out_trampoline) return FC_ERR_INVALID_ARG;
    if (out_conflict && out_conflict->struct_size < sizeof(FcConflictInfo)) return FC_ERR_BUFFER_TOO_SMALL;
    if (out_conflict && out_conflict->abi_version != FC_SDK_ABI_VERSION) return FC_ERR_ABI_MISMATCH;
    if (access_mode != FC_ACCESS_LAYER && access_mode != FC_ACCESS_REPLACE) return FC_ERR_INVALID_ARG;

    const auto req_mode = to_access_mode(access_mode);
    const std::string mod_low = fc::conflict::to_lower_ascii(mod_id);

    std::lock_guard<std::mutex> lk(mu_);
    const std::string norm_key = format_hook_resource_key(target_va);
    auto& entries = claims_by_key_[norm_key];

    // Native hook collision arbitration:
    // - FC_ACCESS_REPLACE (EXCLUSIVE) collides with ANY other non-waived hook on the same VA!
    // - FC_ACCESS_LAYER + FC_ACCESS_LAYER coexists via priority chain!
    for (const auto& existing : entries) {
        if (!existing.is_hook) continue;
        if (fc::conflict::to_lower_ascii(existing.owner_mod_id) == mod_low) continue;

        const bool exclusive_collision =
            (req_mode == fc::conflict::AccessMode::Replace) ||
            (existing.mode == fc::conflict::AccessMode::Replace);

        if (exclusive_collision && !has_cooperate_waiver_locked(mod_id, existing.owner_mod_id, norm_key)) {
            const std::string msg = mod_id + " attempted " + fc::conflict::access_mode_to_string(req_mode) +
                                    " hook at " + norm_key + " conflicting with " + existing.owner_mod_id +
                                    " (" + fc::conflict::access_mode_to_string(existing.mode) + ")";
            fill_conflict_info(out_conflict, existing.owner_mod_id, norm_key, existing.mode, msg);
            runtime_diags_.push_back(fc::conflict::Diagnostic{
                fc::conflict::Severity::Fatal,
                "hook_exclusive_collision",
                existing.owner_mod_id,
                mod_id,
                norm_key,
                "blocked_hook",
                msg
            });
            if (entries.empty()) claims_by_key_.erase(norm_key);
            return FC_ERR_CONFLICT;
        }
    }

    uint64_t hook_id = 0;
    std::string err;
    if (!hooks_->install(mod_id, target_va, detour_fn, out_trampoline,
                         expect_bytes, expect_len, priority, hook_id, err)) {
        if (entries.empty()) claims_by_key_.erase(norm_key);
        runtime_diags_.push_back(fc::conflict::Diagnostic{
            fc::conflict::Severity::Fatal,
            "hook_install_failed",
            mod_id,
            "",
            norm_key,
            "rejected_hook",
            mod_id + " failed to install inline hook at " + norm_key + ": " + err
        });
        return FC_ERR_INTERNAL;
    }

    entries.push_back(ClaimEntry{mod_id, req_mode, priority, true, hook_id});
    hook_id_to_key_[hook_id] = norm_key;
    if (out_hook_id) *out_hook_id = hook_id;
    return FC_OK;
}

FcResult ResourceRegistry::unhook_inline(uint64_t hook_id) {
    if (!hooks_) return FC_ERR_NOT_INITIALIZED;
    if (hook_id == 0) return FC_ERR_INVALID_ARG;

    std::lock_guard<std::mutex> lk(mu_);
    auto kit = hook_id_to_key_.find(hook_id);
    if (kit == hook_id_to_key_.end()) return FC_ERR_NOT_FOUND;

    if (!hooks_->uninstall(hook_id)) return FC_ERR_INTERNAL;
    const std::string key = kit->second;
    hook_id_to_key_.erase(kit);

    auto cit = claims_by_key_.find(key);
    if (cit != claims_by_key_.end()) {
        auto& vec = cit->second;
        vec.erase(std::remove_if(vec.begin(), vec.end(),
                                 [hook_id](const ClaimEntry& e) { return e.is_hook && e.hook_id == hook_id; }),
                  vec.end());
        if (vec.empty()) claims_by_key_.erase(cit);
    }

    return FC_OK;
}

bool ResourceRegistry::rollback_mod(const std::string& mod_id) {
    if (mod_id.empty()) return false;
    const std::string mod_low = fc::conflict::to_lower_ascii(mod_id);

    std::vector<uint64_t> hooks_to_remove;
    {
        std::lock_guard<std::mutex> lk(mu_);
        for (auto it = claims_by_key_.begin(); it != claims_by_key_.end(); ) {
            auto& vec = it->second;
            for (const auto& e : vec) {
                if (e.is_hook && fc::conflict::to_lower_ascii(e.owner_mod_id) == mod_low) {
                    hooks_to_remove.push_back(e.hook_id);
                }
            }
            vec.erase(std::remove_if(vec.begin(), vec.end(), [&](const ClaimEntry& e) {
                return !e.is_hook && fc::conflict::to_lower_ascii(e.owner_mod_id) == mod_low;
            }), vec.end());
            if (vec.empty()) {
                it = claims_by_key_.erase(it);
            } else {
                ++it;
            }
        }
    }

    bool ok = true;
    std::sort(hooks_to_remove.begin(), hooks_to_remove.end(), std::greater<uint64_t>());
    for (uint64_t hid : hooks_to_remove) {
        if (unhook_inline(hid) != FC_OK) ok = false;
    }
    return ok;
}

bool ResourceRegistry::is_resource_claimed(const std::string& resource_key, std::string& out_owner) const {
    out_owner.clear();
    if (resource_key.empty()) return false;
    const std::string norm_key = fc::conflict::normalize_resource_key(resource_key);
    std::lock_guard<std::mutex> lk(mu_);
    auto it = claims_by_key_.find(norm_key);
    if (it == claims_by_key_.end() || it->second.empty()) return false;
    out_owner = it->second.front().owner_mod_id;
    return true;
}

FcResult ResourceRegistry::set_mod_runtime_state(const std::string& mod_id, uint32_t state, const std::string& reason) {
    if (mod_id.empty() || state > FC_MOD_STATE_FAILED) return FC_ERR_INVALID_ARG;
    fc::conflict::LifecycleState st = fc::conflict::LifecycleState::Active;
    switch (state) {
        case FC_MOD_STATE_ACTIVE:           st = fc::conflict::LifecycleState::Active; break;
        case FC_MOD_STATE_PARTIAL:          st = fc::conflict::LifecycleState::Partial; break;
        case FC_MOD_STATE_YIELDED:          st = fc::conflict::LifecycleState::Yielded; break;
        case FC_MOD_STATE_CONFLICT_BLOCKED: st = fc::conflict::LifecycleState::ConflictBlocked; break;
        case FC_MOD_STATE_FAILED:           st = fc::conflict::LifecycleState::Failed; break;
        default: return FC_ERR_INVALID_ARG;
    }
    std::lock_guard<std::mutex> lk(mu_);
    state_overrides_[fc::conflict::to_lower_ascii(mod_id)] = RuntimeStateOverride{st, reason};
    return FC_OK;
}

bool ResourceRegistry::get_mod_runtime_state(const std::string& mod_id, RuntimeStateOverride& out) const {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = state_overrides_.find(fc::conflict::to_lower_ascii(mod_id));
    if (it == state_overrides_.end()) return false;
    out = it->second;
    return true;
}

std::vector<fc::conflict::Diagnostic> ResourceRegistry::audit_managed_hooks() {
    std::vector<fc::conflict::Diagnostic> found;
    if (!hooks_) return found;
    const auto failures = hooks_->verify_integrity();
    if (failures.empty()) return found;

    std::lock_guard<std::mutex> lk(mu_);
    for (const auto& f : failures) {
        fc::conflict::Diagnostic d{
            fc::conflict::Severity::Fatal,
            "external_memory_collision",
            f.primary_owner,
            "external_unmanaged_module",
            format_hook_resource_key(f.target_va),
            "audit_alert",
            f.detail
        };
        runtime_diags_.push_back(d);
        found.push_back(std::move(d));
    }
    return found;
}

std::vector<std::string> ResourceRegistry::claims_for_mod(const std::string& mod_id) const {
    const std::string mod_low = fc::conflict::to_lower_ascii(mod_id);
    std::set<std::string> keys;
    std::lock_guard<std::mutex> lk(mu_);
    for (const auto& [k, vec] : claims_by_key_) {
        for (const auto& e : vec) {
            if (fc::conflict::to_lower_ascii(e.owner_mod_id) == mod_low) {
                keys.insert(k);
            }
        }
    }
    return std::vector<std::string>(keys.begin(), keys.end());
}

std::vector<fc::conflict::Diagnostic> ResourceRegistry::runtime_diagnostics() const {
    std::lock_guard<std::mutex> lk(mu_);
    return runtime_diags_;
}

void ResourceRegistry::clear() {
    std::lock_guard<std::mutex> lk(mu_);
    claims_by_key_.clear();
    hook_id_to_key_.clear();
    state_overrides_.clear();
    runtime_diags_.clear();
    manifests_by_lower_.clear();
}

} // namespace fc::core
