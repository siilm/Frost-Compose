#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>

namespace fc::hook {

/*
 * Atomic, reversible x64 VTable slot hook (engine-agnostic, zero instruction relocation):
 * - Validates vtable & slot readability via safe_read.
 * - Optional EXPECT range check: ensures original slot lies within [expect_mod_base, expect_mod_base + expect_mod_size)
 *   to detect foreign hooks / conflicts cleanly (fail-closed if unexpected).
 * - Swaps slot atomically with InterlockedExchangePointer under temporary PAGE_READWRITE.
 * - Tracks in-flight calls via ScopedCall and drains before restoring original slot on uninstall().
 */
class VTableHook {
public:
    VTableHook() = default;
    ~VTableHook();

    VTableHook(const VTableHook&) = delete;
    VTableHook& operator=(const VTableHook&) = delete;

    bool install(const std::string& name,
                 uintptr_t vtable_addr,
                 size_t slot_index,
                 void* detour_fn,
                 uintptr_t expect_mod_base = 0,
                 size_t expect_mod_size = 0);

    void uninstall();

    bool is_installed() const noexcept { return installed_.load(std::memory_order_acquire); }
    void* original_raw() const noexcept { return original_fn_; }

    template <typename FnPtr>
    FnPtr original() const noexcept {
        return reinterpret_cast<FnPtr>(original_fn_);
    }

    struct ScopedCall {
        explicit ScopedCall(VTableHook& h) noexcept : hook_(h) {
            hook_.in_flight_.fetch_add(1, std::memory_order_acq_rel);
        }
        ~ScopedCall() noexcept {
            hook_.in_flight_.fetch_sub(1, std::memory_order_acq_rel);
        }
        ScopedCall(const ScopedCall&) = delete;
        ScopedCall& operator=(const ScopedCall&) = delete;
    private:
        VTableHook& hook_;
    };

private:
    std::string           name_;
    uintptr_t             slot_addr_ = 0;
    void*                 original_fn_ = nullptr;
    void*                 detour_fn_ = nullptr;
    std::atomic<bool>     installed_{false};
    std::atomic<uint32_t> in_flight_{0};
};

} // namespace fc::hook
