#pragma once

#include "core/inline_hook.hpp"
#include "core/pe_info.hpp"

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

namespace fc::bf1::dedicated {

/*
 * Native Frostbite Dedicated Server bootstrap for BF1 Build 5161504 (bf1_no_drm.exe).
 * Installed during Stage 0 (while main thread is suspended, prior to WinMain) when
 * FC_RUNTIME_PROFILE == "server".
 *
 * Activates BF1's compiled-in Dedicated Server execution path (skipping Client,
 * GameRenderer, DX11/12, Audio, Input, and Twinkle/Sparta UI) using verified unique
 * AOB patterns and reversible W^X InlineHookManager hooks.
 */
class DedicatedBootstrap {
public:
    DedicatedBootstrap() = default;
    ~DedicatedBootstrap() { shutdown(); }

    DedicatedBootstrap(const DedicatedBootstrap&) = delete;
    DedicatedBootstrap& operator=(const DedicatedBootstrap&) = delete;

    bool start_stage0(const fc::pe::ModuleFingerprint& host_fp,
                      fc::core::InlineHookManager& inline_hooks,
                      std::string& out_error);

    bool shutdown();
    bool failed() const noexcept { return failed_.load(std::memory_order_acquire); }
    bool initialized() const noexcept { return active() && main_initialized() && loop_armed_.load() && !failed(); }

    bool active() const noexcept { return active_.load(std::memory_order_acquire); }
    bool main_initialized() const noexcept { return main_initialized_.load(std::memory_order_acquire); }

private:
    static uint8_t  __fastcall detour_main_loop_init(void* self, float a2, uint32_t a3, void* a4);
    static void     __fastcall detour_main_init(void* self, void* arg);
    static void*    __fastcall detour_pre_server_settings_init(void* self, void* arg);
    static void     __fastcall detour_server_backend_init(void* self, void* spawn_info, void* out_backend_handle);
    static uint32_t __fastcall detour_server_readiness_check(void* self);
    static uint32_t __fastcall detour_crash_dialog_handler(void* exc_info);

    static std::atomic<DedicatedBootstrap*> s_active_;

    fc::core::InlineHookManager* inline_hooks_ = nullptr;
    std::vector<uint64_t>        hook_ids_;

    std::atomic<bool> active_{false};
    std::atomic<bool> main_initialized_{false};
    std::atomic<bool> loop_armed_{false};
    std::atomic<bool> failed_{false};

    void* orig_main_loop_init_ = nullptr;
    void* orig_main_init_ = nullptr;
    void* orig_pre_server_settings_init_ = nullptr;
    void* orig_server_backend_init_ = nullptr;
    void* orig_server_readiness_check_ = nullptr;
    void* orig_crash_dialog_handler_ = nullptr;

    uintptr_t default_memory_arena_va_ = 0;
    uintptr_t global_alloc_ptr_va_ = 0;
    bool      wrote_global_alloc_ptr_ = false;
    uintptr_t prev_global_alloc_ptr_ = 0;

    uintptr_t settings_manager_global_va_ = 0;
    uintptr_t settings_get_by_name_va_ = 0;
    uintptr_t online_settings_ptr_va_ = 0;
    uintptr_t online_settings_ci_va_ = 0;
    uintptr_t settings_get_by_type_va_ = 0;
};

} // namespace fc::bf1::dedicated
