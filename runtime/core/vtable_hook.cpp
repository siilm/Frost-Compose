#include "core/vtable_hook.hpp"
#include "core/log.hpp"
#include "core/memory.hpp"

#include <windows.h>

#include <cstdio>
#include <cstring>

namespace fc::hook {

namespace {

std::string hex_va(uintptr_t v) {
    char buf[32]{};
    std::snprintf(buf, sizeof(buf), "0x%llX", static_cast<unsigned long long>(v));
    return std::string(buf);
}

bool atomic_write_slot(uintptr_t slot_addr, void* new_val, void** out_prev = nullptr) {
    DWORD old_prot = 0;
    if (!VirtualProtect(reinterpret_cast<LPVOID>(slot_addr), sizeof(void*), PAGE_READWRITE, &old_prot)) {
        return false;
    }
    void* prev = InterlockedExchangePointer(reinterpret_cast<PVOID volatile*>(slot_addr), new_val);
    DWORD dummy = 0;
    VirtualProtect(reinterpret_cast<LPVOID>(slot_addr), sizeof(void*), old_prot, &dummy);
    if (out_prev) *out_prev = prev;
    return true;
}

} // namespace

VTableHook::~VTableHook() {
    uninstall();
}

bool VTableHook::install(const std::string& name,
                         uintptr_t vtable_addr,
                         size_t slot_index,
                         void* detour_fn,
                         uintptr_t expect_mod_base,
                         size_t expect_mod_size) {
    if (installed_.load(std::memory_order_acquire)) {
        return true;
    }
    if (!fc::mem::is_canonical_user_ptr(vtable_addr) || !detour_fn) {
        fc::log::error("vtable_hook", "invalid arguments", {{"name", name}});
        return false;
    }

    const uintptr_t slot_addr = vtable_addr + slot_index * sizeof(uintptr_t);
    uintptr_t orig = 0;
    if (!fc::mem::safe_read(slot_addr, orig) || !fc::mem::is_canonical_user_ptr(orig)) {
        fc::log::error("vtable_hook", "failed to read vtable slot", {
            {"name", name},
            {"slot_addr", hex_va(slot_addr)}
        });
        return false;
    }

    if (expect_mod_base != 0 && expect_mod_size != 0) {
        if (orig < expect_mod_base || orig >= expect_mod_base + expect_mod_size) {
            fc::log::warn("vtable_hook", "EXPECT module range check failed (slot may already be hooked by another module)", {
                {"name", name},
                {"orig", hex_va(orig)},
                {"expect_base", hex_va(expect_mod_base)}
            });
            return false;
        }
    }

    name_ = name;
    slot_addr_ = slot_addr;
    original_fn_ = reinterpret_cast<void*>(orig);
    detour_fn_ = detour_fn;

    if (!atomic_write_slot(slot_addr_, detour_fn_)) {
        fc::log::error("vtable_hook", "VirtualProtect/write failed on vtable slot", {
            {"name", name_},
            {"slot_addr", hex_va(slot_addr_)},
            {"err", std::to_string(GetLastError())}
        });
        original_fn_ = nullptr;
        slot_addr_ = 0;
        return false;
    }

    installed_.store(true, std::memory_order_release);
    fc::log::info("vtable_hook", "installed vtable hook", {
        {"name", name_},
        {"slot_index", std::to_string(slot_index)},
        {"orig", hex_va(orig)},
        {"detour", hex_va(reinterpret_cast<uintptr_t>(detour_fn_))}
    });
    return true;
}

void VTableHook::uninstall() {
    if (!installed_.exchange(false, std::memory_order_acq_rel)) {
        return;
    }

    if (slot_addr_ != 0 && original_fn_ != nullptr) {
        atomic_write_slot(slot_addr_, original_fn_);
    }

    // Drain any in-flight hook invocations before caller/DLL detaches.
    while (in_flight_.load(std::memory_order_acquire) != 0) {
        Sleep(1);
    }

    fc::log::info("vtable_hook", "uninstalled vtable hook", {
        {"name", name_},
        {"slot_addr", hex_va(slot_addr_)}
    });
    slot_addr_ = 0;
    original_fn_ = nullptr;
    detour_fn_ = nullptr;
}

} // namespace fc::hook
