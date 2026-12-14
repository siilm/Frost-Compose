#pragma once

#include "bf1/assets/asset_composer.hpp"
#include "bf1/camera/camera_controller.hpp"
#include "bf1/factory/world_composer.hpp"
#include "bf1/lsx/offline_bootstrap.hpp"
#include "bf1/settings/settings_service.hpp"
#include "bf1/tick/engine_tick_pump.hpp"
#include "bf1/typeinfo/typeinfo_scanner.hpp"
#include "bf1/world/world_service.hpp"
#include "core/conflict_solver.hpp"
#include "core/hook_hub.hpp"
#include "core/inline_hook.hpp"
#include "core/ipc_server.hpp"
#include "core/mod_audit.hpp"
#include "core/pe_info.hpp"
#include "core/resource_registry.hpp"
#include "sdk/fc_sdk.h"

#include <windows.h>

#include <atomic>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace fc {

struct LoadedMod {
    std::string     name;
    std::string     manifest_id;
    std::wstring    path;
    HMODULE         handle = nullptr;
    FcModShutdownFn shutdown_fn = nullptr;
};

class RuntimeHost {
public:
    static RuntimeHost& instance();

    void on_dll_attach(HMODULE self_module);
    void on_dll_detach();

    FcResult get_runtime_info(FcRuntimeInfo* out_info);
    FcResult request_async_unload();

    fc::bf1::camera::CameraController& camera_controller() noexcept { return camera_controller_; }
    fc::bf1::tick::EngineTickPump&     engine_tick_pump() noexcept { return engine_tick_pump_; }
    fc::bf1::world::WorldService&      world_service() noexcept { return world_service_; }
    fc::bf1::settings::SettingsService& settings_service() noexcept { return settings_service_; }
    fc::core::ResourceRegistry&        resource_registry() noexcept { return resource_registry_; }
    fc::ipc::PipeServer&               ipc_server() noexcept { return ipc_server_; }
    bool                               get_local_player_pos_on_engine_thread(float out_pos[3]);
    bool                               is_mod_enabled_query(const std::string& mod_id);

    /* ABI v3 host service implementations */
    FcResult get_loaded_mods_manifest_abi(FcModAuditRecord* out_records, size_t capacity, size_t* out_count);
    FcResult find_type_info_abi(const char* type_name, FcTypeInfoView* out_view);
    FcResult find_type_field_abi(const char* type_name, const char* field_name, FcFieldInfoView* out_field);
    FcResult get_settings_object_abi(const char* settings_type_name, void** out_instance);
    FcResult enqueue_engine_task_abi(FcEngineTaskCallback fn, void* user_data,
                                     uint32_t wait_for_completion, uint32_t timeout_ms);

private:
    RuntimeHost() : resource_registry_(&inline_hooks_) {}
    ~RuntimeHost() = default;

    static DWORD WINAPI init_thread_proc(LPVOID param);
    static DWORD WINAPI unload_thread_proc(LPVOID param);

    void initialize_worker();
    void shutdown_internal();
    void register_ipc_methods();
    void init_host_api();
    bool ensure_rtti_catalog(bool force_refresh = false);
    std::string current_lifecycle_stage() const;

    bool load_mod(const std::wstring& path, std::string& out_name, std::string& out_err,
                  const std::string& manifest_mod_id = "", FcResult* out_init_rc = nullptr);
    bool unload_mod(const std::string& name, std::string& out_err);
    fc::conflict::ResolutionResult build_merged_diagnostics_snapshot();
    void ensure_mod_resolution_plan();
    void load_manifest_mods_for_stage(const std::string& target_stage);
    void load_manifest_rules_if_present();

    std::wstring resolve_runtime_dir() const;

    HMODULE                          self_module_ = nullptr;
    std::wstring                     runtime_dir_;
    std::string                      instance_id_;
    std::string                      host_profile_, host_build_, datapack_version_, runtime_profile_;
    std::wstring                     ipc_pipe_name_;
    std::atomic<bool>                initialized_{false};
    std::atomic<bool>                shutting_down_{false};
    std::atomic<bool>                unload_requested_{false};
    std::atomic<int64_t>             stage0_ready_qpc_{0};
    std::atomic<int64_t>             reflection_ready_qpc_{0};
    std::atomic<int64_t>             engine_ready_qpc_{0};
    std::atomic<int64_t>             mods_ready_qpc_{0};
    std::atomic<int64_t>             render_ready_qpc_{0};
    std::atomic<bool>                runtime_mods_loaded_{false};

    fc::bf1::lsx::OfflineBootstrap   offline_bootstrap_;

    mutable std::mutex               state_mu_;
    fc::pe::ModuleFingerprint        host_fingerprint_;
    fc::bf1::rtti::TypeInfoCatalog   rtti_catalog_;
    bool                             rtti_probed_ = false;

    mutable std::mutex                             mods_mu_;
    std::vector<LoadedMod>                         loaded_mods_;
    fc::conflict::ResolutionResult                                   mod_resolution_;
    std::unordered_map<std::string, fc::audit::ModFingerprintResult> manifest_fingerprints_;
    std::unordered_map<std::string, std::wstring>                    manifest_dll_paths_;
    std::unordered_map<std::string, std::vector<std::wstring>>       manifest_rule_paths_;
    bool                                                             mod_plan_resolved_ = false;
    std::string                                    mod_stage_completed_ = "none";
    FcHostApi                                      host_api_{};

    fc::hook::HookHub                 hook_hub_;
    fc::core::InlineHookManager       inline_hooks_;
    fc::core::ResourceRegistry        resource_registry_;
    fc::ipc::PipeServer               ipc_server_;
    fc::bf1::world::WorldService       world_service_;
    fc::bf1::settings::SettingsService settings_service_;
    fc::bf1::factory::WorldComposer    world_composer_;
    fc::bf1::assets::AssetComposer    asset_composer_;
    fc::bf1::tick::EngineTickPump     engine_tick_pump_;
    fc::bf1::camera::CameraController camera_controller_;
    uint64_t                          composer_tick_cb_id_ = 0;
    std::atomic<uint64_t>             last_composer_check_ms_{0};
};

} // namespace fc
