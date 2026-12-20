#include "bf1/dedicated/dedicated_bootstrap.hpp"

#include "core/log.hpp"
#include "core/memory.hpp"
#include "core/pattern_scanner.hpp"

#include <windows.h>

#include <cstdio>

namespace fc::bf1::dedicated {

std::atomic<DedicatedBootstrap*> DedicatedBootstrap::s_active_{nullptr};

namespace {

constexpr const char* kOwnerId = "__fc_dedicated__";

// All AOB signatures below are verified unique (match_count == 1) on:
// bf1_no_drm.exe (Build 5161504, TimeDateStamp=0x6B04315C,
// SHA256=9191665B7E8221E9FFD759A5474AB75F68D5E421C8AD3F7A03B574E92CEE3373).

// RVA 0x2ECC20: MainLoop::init — sets [rcx+0x00] = 1 (m_isDedicatedServer) before constructing fb::Main
constexpr const char* kMainLoopInitAob =
    "40 57 48 83 EC 60 48 C7 44 24 20 FE FF FF FF 48 89 5C 24 78 48 8B F9 E8 ? ? ? ? 80 3F 00 74";

// RVA 0x2ECD30: fb::Main::init — sets [rcx+0x20] = 1 (m_isDedicated) and initializes missing MemoryArena ptr
constexpr const char* kMainInitAob =
    "48 8B C4 55 57 41 54 41 56 41 57 48 8D 6C 24 A0 48 81 EC 60 01 00 00 48 C7 45 88 FE FF FF FF";

// RVA 0xCD5F60: Pre-Server settings init — ensures GameSettings.Platform (+0x18) == 1 (Win32)
constexpr const char* kPreServerSettingsInitAob =
    "48 89 5C 24 10 57 48 83 EC 20 48 89 11 48 8B DA 48 89 54 24 30 48 8B F9 48 8D 54 24 30 48 83 C1 08 E8";

// RVA 0x1501990: ServerBackendManager::init — calls resolveServerBackendType (0x141503480),
// writes the return value into OnlineSettings.Backend (+0x20), and instantiates createServerBackend(bt).
// We wrap it to preserve OnlineSettings.Backend (0 = Backend_Lan) across the call so BF1's native LAN
// license-bypass checks (RestrictionsManager::hasPlayerLevelLicense at 0x14157f64f and item license check
// at 0x1415ca0c6) behave identically to standard host instead of blocking DLC map deployment.
constexpr const char* kServerBackendInitAob =
    "48 89 5C 24 08 48 89 74 24 10 57 48 83 EC 20 0F B6 42 26 49 8B F0 48 8B FA 48 8B D9 88 41 08 84 C0 74 05";

// RVA 0x1503480: resolveServerBackendType(ServerSpawnInfo*) — returns 3 (Backend_Local) in dedicated mode
// so createServerBackend instantiates LocalServerBackend (slot 0 Backend_Lan is unregistered in retail exe).
constexpr const char* kServerReadinessCheckAob =
    "48 89 5C 24 08 57 48 83 EC 20 48 8B 41 18 48 8B D9 33 FF 48 8B 08 E8 ? ? ? ? 48 85 C0 74 0C";

// RVA 0x2E89D0: Crash dialog handler — suppresses blocking MessageBox in headless dedicated mode
constexpr const char* kCrashDialogHandlerAob =
    "48 8B C4 41 56 48 81 EC B0 08 00 00 48 C7 44 24 48 FE FF FF FF 48 89 58 10 48 89 70 18";

// RVA 0x337DC9: lea rax, [g_DefaultMemoryArena] (resolves to RVA 0x347A738)
constexpr const char* kDefaultMemoryArenaRefAob =
    "48 8D 05 ? ? ? ? 48 89 44 24 30 33 FF 8B C7 38 83 76 04 00 00 0F 95 C0 FF C0 89 44 24 38";

// RVA 0x8E4006: mov rbx, [g_ServerAllocPtr] (resolves to RVA 0x37C6F80)
constexpr const char* kGlobalAllocPtrRefAob =
    "48 8B 1D ? ? ? ? 48 8B 03 41 8B 96 B0 00 00 00 48 C1 E2 02 45 33 C9 4C 8D 05";

// RVA 0x2ED177: SettingsManager singleton reference (shared with SettingsService)
constexpr const char* kSettingsManagerRefAob =
    "48 8D 15 ? ? ? ? 48 8B 0D ? ? ? ? E8 ? ? ? ? 48 89 05 ? ? ? ? 80 B8 42 01 00 00 00";

// RVA 0x35B710: SettingsManager::getByName(SettingsManager*, const char* name)
constexpr const char* kSettingsGetByNameAob =
    "48 89 54 24 10 57 48 83 EC 50 48 C7 44 24 30 FE FF FF FF 48 89 5C 24 70 48 8B F9 48 8D 59 40";

constexpr uintptr_t kGameSettingsPlatformOffset = 0x18;
constexpr uint32_t  kGamePlatformWin32 = 1u;
constexpr uintptr_t kOnlineSettingsBackendOffset = 0x20;
constexpr uint32_t  kOnlineBackendLan = 0u;

template <typename T>
bool safe_write_data(uintptr_t addr, const T& val) noexcept {
    if (!fc::mem::is_canonical_user_ptr(addr)) return false;
    SIZE_T written = 0;
    return WriteProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(addr),
                              &val, sizeof(T), &written) != FALSE && written == sizeof(T);
}

std::string hex_va(uintptr_t v) {
    char buf[32]{};
    std::snprintf(buf, sizeof(buf), "0x%llX", static_cast<unsigned long long>(v));
    return std::string(buf);
}

} // namespace

bool DedicatedBootstrap::start_stage0(const fc::pe::ModuleFingerprint& host_fp,
                                      fc::core::InlineHookManager& inline_hooks,
                                      std::string& out_error) {
    if (!shutdown()) { out_error = "Dedicated rollback pending"; return false; }
    if (host_fp.image_base == 0 || host_fp.size_of_image == 0) {
        out_error = "invalid host fingerprint";
        return false;
    }

    auto require_unique = [&](const char* label, const char* aob, uintptr_t& out_va) -> bool {
        const auto scan = fc::scan::scan_module_unique(host_fp, label, aob);
        if (!scan.ok) {
            out_error = std::string(label) + " AOB did not uniquely match (count=" +
                        std::to_string(scan.match_count) + ")";
            return false;
        }
        out_va = scan.address;
        return true;
    };

    uintptr_t main_loop_va = 0;
    uintptr_t main_init_va = 0;
    uintptr_t pre_settings_va = 0;
    uintptr_t backend_init_va = 0;
    uintptr_t readiness_va = 0;
    uintptr_t crash_dialog_va = 0;
    uintptr_t arena_ref_va = 0;
    uintptr_t alloc_ref_va = 0;
    uintptr_t sm_ref_va = 0;
    uintptr_t sm_get_by_name_va = 0;

    if (!require_unique("Dedicated_MainLoopInit", kMainLoopInitAob, main_loop_va) ||
        !require_unique("Dedicated_MainInit", kMainInitAob, main_init_va) ||
        !require_unique("Dedicated_PreServerSettingsInit", kPreServerSettingsInitAob, pre_settings_va) ||
        !require_unique("Dedicated_ServerBackendInit", kServerBackendInitAob, backend_init_va) ||
        !require_unique("Dedicated_ServerReadinessCheck", kServerReadinessCheckAob, readiness_va) ||
        !require_unique("Dedicated_CrashDialogHandler", kCrashDialogHandlerAob, crash_dialog_va) ||
        !require_unique("Dedicated_DefaultMemoryArenaRef", kDefaultMemoryArenaRefAob, arena_ref_va) ||
        !require_unique("Dedicated_GlobalAllocPtrRef", kGlobalAllocPtrRefAob, alloc_ref_va) ||
        !require_unique("Dedicated_SettingsManagerRef", kSettingsManagerRefAob, sm_ref_va) ||
        !require_unique("Dedicated_SettingsGetByName", kSettingsGetByNameAob, sm_get_by_name_va)) {
        return false;
    }

    uint8_t op_online_ptr[3]{};
    uint8_t op_online_ci[3]{};
    uint8_t op_get_settings = 0;
    uint8_t op_backend_store[3]{};
    if (!fc::mem::safe_read_bytes(backend_init_va + 0x32, op_online_ptr, sizeof(op_online_ptr)) ||
        op_online_ptr[0] != 0x48 || op_online_ptr[1] != 0x8B || op_online_ptr[2] != 0x05 ||
        !fc::mem::safe_read_bytes(backend_init_va + 0x45, op_online_ci, sizeof(op_online_ci)) ||
        op_online_ci[0] != 0x48 || op_online_ci[1] != 0x8D || op_online_ci[2] != 0x15 ||
        !fc::mem::safe_read(backend_init_va + 0x4C, op_get_settings) || op_get_settings != 0xE8 ||
        !fc::mem::safe_read_bytes(backend_init_va + 0x5F, op_backend_store, sizeof(op_backend_store)) ||
        op_backend_store[0] != 0x89 || op_backend_store[1] != 0x78 || op_backend_store[2] != 0x20) {
        out_error = "Dedicated_ServerBackendInit expected instruction layout mismatch";
        return false;
    }

    if (!fc::scan::resolve_rip_rel(arena_ref_va, 3, 7, default_memory_arena_va_) ||
        !fc::scan::resolve_rip_rel(alloc_ref_va, 3, 7, global_alloc_ptr_va_) ||
        !fc::scan::resolve_rip_rel(sm_ref_va + 7, 3, 7, settings_manager_global_va_) ||
        !fc::scan::resolve_rip_rel(backend_init_va + 0x32, 3, 7, online_settings_ptr_va_) ||
        !fc::scan::resolve_rip_rel(backend_init_va + 0x45, 3, 7, online_settings_ci_va_) ||
        !fc::scan::resolve_rip_rel(backend_init_va + 0x4C, 1, 5, settings_get_by_type_va_)) {
        out_error = "failed to resolve dedicated RIP-relative globals";
        return false;
    }
    settings_get_by_name_va_ = sm_get_by_name_va;

    DedicatedBootstrap* expected = nullptr;
    if (!s_active_.compare_exchange_strong(expected, this, std::memory_order_acq_rel)) {
        out_error = "DedicatedBootstrap already active";
        return false;
    }

    inline_hooks_ = &inline_hooks;

    auto install_one = [&](const char* label, uintptr_t target_va, void* detour_fn, void** out_tramp) -> bool {
        uint64_t hid = 0;
        std::string err;
        if (!inline_hooks_->install(kOwnerId, target_va, detour_fn, out_tramp, nullptr, 0,
                                    0, hid, err)) {
            out_error = std::string(label) + " hook install failed: " + err;
            return false;
        }
        hook_ids_.push_back(hid);
        return true;
    };

    if (!install_one("MainLoopInit", main_loop_va, reinterpret_cast<void*>(&detour_main_loop_init), &orig_main_loop_init_) ||
        !install_one("MainInit", main_init_va, reinterpret_cast<void*>(&detour_main_init), &orig_main_init_) ||
        !install_one("PreServerSettingsInit", pre_settings_va, reinterpret_cast<void*>(&detour_pre_server_settings_init), &orig_pre_server_settings_init_) ||
        !install_one("ServerBackendInit", backend_init_va, reinterpret_cast<void*>(&detour_server_backend_init), &orig_server_backend_init_) ||
        !install_one("ServerReadinessCheck", readiness_va, reinterpret_cast<void*>(&detour_server_readiness_check), &orig_server_readiness_check_) ||
        !install_one("CrashDialogHandler", crash_dialog_va, reinterpret_cast<void*>(&detour_crash_dialog_handler), &orig_crash_dialog_handler_)) {
        shutdown();
        return false;
    }

    active_.store(true, std::memory_order_release);
    fc::log::info("dedicated", "Native Frostbite Dedicated Server bootstrap armed in Stage 0", {
        {"main_loop_rva", hex_va(main_loop_va - host_fp.image_base)},
        {"main_init_rva", hex_va(main_init_va - host_fp.image_base)},
        {"pre_settings_rva", hex_va(pre_settings_va - host_fp.image_base)},
        {"backend_init_rva", hex_va(backend_init_va - host_fp.image_base)},
        {"readiness_rva", hex_va(readiness_va - host_fp.image_base)},
        {"crash_dialog_rva", hex_va(crash_dialog_va - host_fp.image_base)},
        {"arena_rva", hex_va(default_memory_arena_va_ - host_fp.image_base)},
        {"alloc_ptr_rva", hex_va(global_alloc_ptr_va_ - host_fp.image_base)},
        {"online_settings_rva", hex_va(online_settings_ptr_va_ - host_fp.image_base)}
    });
    return true;
}

bool DedicatedBootstrap::shutdown() {
    active_.store(false, std::memory_order_release);

    if (wrote_global_alloc_ptr_ && global_alloc_ptr_va_ != 0) {
        uintptr_t current = 0;
        if (!fc::mem::safe_read(global_alloc_ptr_va_, current) ||
            (current == default_memory_arena_va_ && !safe_write_data(global_alloc_ptr_va_, prev_global_alloc_ptr_)))
            return false;
        wrote_global_alloc_ptr_ = false;
        prev_global_alloc_ptr_ = 0;
    }

    if (inline_hooks_) {
        while (!hook_ids_.empty()) {
            if (!inline_hooks_->uninstall(hook_ids_.back())) return false;
            hook_ids_.pop_back();
        }
    }
    inline_hooks_ = nullptr;

    orig_main_loop_init_ = nullptr;
    orig_main_init_ = nullptr;
    orig_pre_server_settings_init_ = nullptr;
    orig_server_backend_init_ = nullptr;
    orig_server_readiness_check_ = nullptr;
    orig_crash_dialog_handler_ = nullptr;
    online_settings_ptr_va_ = 0;
    online_settings_ci_va_ = 0;
    settings_get_by_type_va_ = 0;
    main_initialized_.store(false, std::memory_order_release);

    DedicatedBootstrap* self = this;
    loop_armed_.store(false);
    failed_.store(false);
    s_active_.compare_exchange_strong(self, nullptr, std::memory_order_acq_rel);
    return true;
}

uint8_t __fastcall DedicatedBootstrap::detour_main_loop_init(void* self, float a2, uint32_t a3, void* a4) {
    auto* inst = s_active_.load(std::memory_order_acquire);
    if (inst && inst->active_.load(std::memory_order_acquire) && self) {
        const uint8_t one = 1;
        if (!safe_write_data(reinterpret_cast<uintptr_t>(self), one)) {
            inst->failed_.store(true);
            fc::log::error("dedicated", "MainLoop initialization failed");
            return 0;
        }
        inst->loop_armed_.store(true);
    }
    using OrigFn = uint8_t(__fastcall*)(void*, float, uint32_t, void*);
    auto orig = inst ? reinterpret_cast<OrigFn>(inst->orig_main_loop_init_) : nullptr;
    return orig ? orig(self, a2, a3, a4) : 0;
}

void __fastcall DedicatedBootstrap::detour_main_init(void* self, void* arg) {
    auto* inst = s_active_.load(std::memory_order_acquire);
    if (inst && inst->active_.load(std::memory_order_acquire) && self) {
        // Set fb::Main::m_isDedicated (+0x20) = 1 before original Main::init runs.
        const uint8_t one = 1;
        uintptr_t cur = 0;
        if (!safe_write_data(reinterpret_cast<uintptr_t>(self) + 0x20, one) ||
            !fc::mem::safe_read(inst->global_alloc_ptr_va_, cur) ||
            (!cur && !safe_write_data(inst->global_alloc_ptr_va_, inst->default_memory_arena_va_))) {
            inst->failed_.store(true);
            fc::log::error("dedicated", "Main or allocator initialization failed");
        } else if (!cur) {
            inst->prev_global_alloc_ptr_ = cur;
            inst->wrote_global_alloc_ptr_ = true;
        }
    }

    using OrigFn = void(__fastcall*)(void*, void*);
    auto orig = inst ? reinterpret_cast<OrigFn>(inst->orig_main_init_) : nullptr;
    if (orig) {
        orig(self, arg);
    }

    if (orig && inst && inst->active() && !inst->failed()) {
        inst->main_initialized_.store(true, std::memory_order_release);
        fc::log::info("dedicated", "fb::Main::init completed in native Dedicated Server mode");
    }
}

void* __fastcall DedicatedBootstrap::detour_pre_server_settings_init(void* self, void* arg) {
    auto* inst = s_active_.load(std::memory_order_acquire);
    if (inst && inst->active_.load(std::memory_order_acquire) &&
        inst->settings_manager_global_va_ != 0 && inst->settings_get_by_name_va_ != 0) {
        uintptr_t sm = 0;
        if (fc::mem::safe_read(inst->settings_manager_global_va_, sm) && fc::mem::is_canonical_user_ptr(sm)) {
            using GetByNameFn = void*(__fastcall*)(void*, const char*);
            auto get_by_name = reinterpret_cast<GetByNameFn>(inst->settings_get_by_name_va_);
            void* game_settings = get_by_name(reinterpret_cast<void*>(sm), "Game");
            if (!game_settings || !safe_write_data(
                    reinterpret_cast<uintptr_t>(game_settings) + kGameSettingsPlatformOffset, kGamePlatformWin32))
                inst->failed_.store(true);
        } else {
            inst->failed_.store(true);
        }
        if (inst->failed()) fc::log::error("dedicated", "Pre-server settings initialization failed");
    }

    using OrigFn = void*(__fastcall*)(void*, void*);
    auto orig = inst ? reinterpret_cast<OrigFn>(inst->orig_pre_server_settings_init_) : nullptr;
    return orig ? orig(self, arg) : self;
}

void __fastcall DedicatedBootstrap::detour_server_backend_init(void* self, void* spawn_info, void* out_backend_handle) {
    auto* inst = s_active_.load(std::memory_order_acquire);
    uintptr_t online_settings = 0;
    uint32_t prev_backend = kOnlineBackendLan;
    bool have_prev = false;

    if (inst && inst->active_.load(std::memory_order_acquire)) {
        if (inst->online_settings_ptr_va_ != 0 &&
            fc::mem::safe_read(inst->online_settings_ptr_va_, online_settings) &&
            fc::mem::is_canonical_user_ptr(online_settings)) {
            have_prev = fc::mem::safe_read(online_settings + kOnlineSettingsBackendOffset, prev_backend);
        } else if (inst->settings_manager_global_va_ != 0 &&
                   inst->online_settings_ci_va_ != 0 &&
                   inst->settings_get_by_type_va_ != 0) {
            uintptr_t sm = 0;
            if (fc::mem::safe_read(inst->settings_manager_global_va_, sm) &&
                fc::mem::is_canonical_user_ptr(sm)) {
                using GetSettingsFn = void*(__fastcall*)(void*, void*);
                auto get_settings = reinterpret_cast<GetSettingsFn>(inst->settings_get_by_type_va_);
                void* obj = get_settings(reinterpret_cast<void*>(sm),
                                         reinterpret_cast<void*>(inst->online_settings_ci_va_));
                if (obj) {
                    online_settings = reinterpret_cast<uintptr_t>(obj);
                    have_prev = fc::mem::safe_read(online_settings + kOnlineSettingsBackendOffset, prev_backend);
                }
            }
        }
    }

    using OrigFn = void(__fastcall*)(void*, void*, void*);
    auto orig = inst ? reinterpret_cast<OrigFn>(inst->orig_server_backend_init_) : nullptr;
    if (orig) {
        orig(self, spawn_info, out_backend_handle);
    }

    if (inst && inst->active_.load(std::memory_order_acquire) && inst->online_settings_ptr_va_ != 0) {
        uintptr_t post_online_settings = 0;
        if (fc::mem::safe_read(inst->online_settings_ptr_va_, post_online_settings) &&
            fc::mem::is_canonical_user_ptr(post_online_settings)) {
            online_settings = post_online_settings;
        }
        if (fc::mem::is_canonical_user_ptr(online_settings)) {
            const uint32_t target_backend = have_prev ? prev_backend : kOnlineBackendLan;
            uint32_t current_backend = 0u;
            if (fc::mem::safe_read(online_settings + kOnlineSettingsBackendOffset, current_backend) &&
                current_backend != target_backend) {
                if (safe_write_data(online_settings + kOnlineSettingsBackendOffset, target_backend)) {
                    fc::log::info("dedicated", "Preserved OnlineSettings.Backend across Dedicated ServerBackendManager::init", {
                        {"clobbered_backend", std::to_string(current_backend)},
                        {"restored_backend", std::to_string(target_backend)}
                    });
                } else {
                    fc::log::warn("dedicated", "Failed to restore OnlineSettings.Backend after ServerBackendManager::init");
                }
            }
        }
    }
}

uint32_t __fastcall DedicatedBootstrap::detour_server_readiness_check(void* self) {
    auto* inst = s_active_.load(std::memory_order_acquire);
    if (inst && inst->active_.load(std::memory_order_acquire)) {
        return 3u;
    }
    using OrigFn = uint32_t(__fastcall*)(void*);
    auto orig = inst ? reinterpret_cast<OrigFn>(inst->orig_server_readiness_check_) : nullptr;
    return orig ? orig(self) : 0u;
}

uint32_t __fastcall DedicatedBootstrap::detour_crash_dialog_handler(void* exc_info) {
    auto* inst = s_active_.load(std::memory_order_acquire);
    if (inst && inst->active_.load(std::memory_order_acquire)) {
        std::string code_hex = "unknown";
        std::string rip_hex = "unknown";
        std::string rva_hex = "unknown";
        std::string fault_hex = "unknown";
        if (exc_info) {
            auto* ep = reinterpret_cast<EXCEPTION_POINTERS*>(exc_info);
            EXCEPTION_RECORD* er = nullptr;
            if (fc::mem::safe_read(reinterpret_cast<uintptr_t>(&ep->ExceptionRecord), er) && er) {
                EXCEPTION_RECORD rec{};
                if (fc::mem::safe_read(reinterpret_cast<uintptr_t>(er), rec)) {
                    char buf[32]{};
                    std::snprintf(buf, sizeof(buf), "0x%08lX", static_cast<unsigned long>(rec.ExceptionCode));
                    code_hex = buf;
                    const uintptr_t rip = reinterpret_cast<uintptr_t>(rec.ExceptionAddress);
                    rip_hex = hex_va(rip);
                    const uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
                    if (base != 0 && rip >= base) {
                        rva_hex = hex_va(rip - base);
                    }
                    if (rec.NumberParameters >= 2) {
                        fault_hex = hex_va(static_cast<uintptr_t>(rec.ExceptionInformation[1]));
                    }
                }
            }
        }
        fc::log::error("dedicated", "Host unhandled exception caught in dedicated mode; suppressing blocking crash dialog", {
            {"code", code_hex},
            {"rip", rip_hex},
            {"rva", rva_hex},
            {"fault_addr", fault_hex}
        });
        return 0u;
    }
    using OrigFn = uint32_t(__fastcall*)(void*);
    auto orig = inst ? reinterpret_cast<OrigFn>(inst->orig_crash_dialog_handler_) : nullptr;
    return orig ? orig(exc_info) : 0u;
}

} // namespace fc::bf1::dedicated
